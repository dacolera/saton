/* Motorola 68000 interpreter.
 *
 * Simplifications: no address error exception (odd addresses are simply
 * used), no trace mode, and timing is approximated as four cycles per bus
 * access plus a few extra for multiplies, divides and shifts. */
#include "m68k.h"

#include <string.h>

/* ---- bus ------------------------------------------------------------------ */

static u32 rd8(m68k_t *c, u32 a)  { c->cycles += 4; return c->bus.read(c->bus.ctx, a & 0xFFFFFF, 1) & 0xFF; }
static u32 rd16(m68k_t *c, u32 a) { c->cycles += 4; return c->bus.read(c->bus.ctx, a & 0xFFFFFF, 2) & 0xFFFF; }
static u32 rd32(m68k_t *c, u32 a) { u32 h = rd16(c, a); return (h << 16) | rd16(c, a + 2); }
static void wr8(m68k_t *c, u32 a, u32 v)  { c->cycles += 4; c->bus.write(c->bus.ctx, a & 0xFFFFFF, v & 0xFF, 1); }
static void wr16(m68k_t *c, u32 a, u32 v) { c->cycles += 4; c->bus.write(c->bus.ctx, a & 0xFFFFFF, v & 0xFFFF, 2); }
static void wr32(m68k_t *c, u32 a, u32 v) { wr16(c, a, v >> 16); wr16(c, a + 2, v); }

static u32 rd(m68k_t *c, u32 a, int size)
{
    return size == 1 ? rd8(c, a) : size == 2 ? rd16(c, a) : rd32(c, a);
}

static void wr(m68k_t *c, u32 a, u32 v, int size)
{
    if (size == 1) wr8(c, a, v);
    else if (size == 2) wr16(c, a, v);
    else wr32(c, a, v);
}

static u32 fetch16(m68k_t *c) { u32 v = rd16(c, c->pc); c->pc += 2; return v; }
static u32 fetch32(m68k_t *c) { u32 h = fetch16(c); return (h << 16) | fetch16(c); }

static void push16(m68k_t *c, u32 v) { c->a[7] -= 2; wr16(c, c->a[7], v); }
static void push32(m68k_t *c, u32 v) { c->a[7] -= 4; wr32(c, c->a[7], v); }
static u32  pop16(m68k_t *c) { u32 v = rd16(c, c->a[7]); c->a[7] += 2; return v; }
static u32  pop32(m68k_t *c) { u32 v = rd32(c, c->a[7]); c->a[7] += 4; return v; }

/* ---- helpers --------------------------------------------------------------- */

static u32 mask_of(int size) { return size == 1 ? 0xFFu : size == 2 ? 0xFFFFu : 0xFFFFFFFFu; }
static u32 msb_of(int size)  { return size == 1 ? 0x80u : size == 2 ? 0x8000u : 0x80000000u; }
static u32 sext(u32 v, int size)
{
    return size == 1 ? (u32)(s32)(s8)v : size == 2 ? (u32)(s32)(s16)v : v;
}

static void set_sr(m68k_t *c, u32 v)
{
    v &= 0xA71F;
    if ((c->sr ^ v) & M68K_S) {
        if (c->sr & M68K_S) { c->ssp = c->a[7]; c->a[7] = c->usp; }
        else                { c->usp = c->a[7]; c->a[7] = c->ssp; }
    }
    c->sr = (u16)v;
}

static void set_ccr(m68k_t *c, u32 v) { c->sr = (u16)((c->sr & 0xFF00) | (v & 0x1F)); }

static void exception(m68k_t *c, int vector, u32 return_pc)
{
    u16 old = c->sr;

    set_sr(c, (old | M68K_S) & ~(u32)M68K_T);
    push32(c, return_pc);
    push16(c, old);
    c->pc = rd32(c, (u32)vector * 4);
    c->cycles += 10;
}

static void set_nz(m68k_t *c, u32 v, int size)
{
    c->sr &= (u16)~(M68K_N | M68K_Z);
    if (!(v & mask_of(size))) c->sr |= M68K_Z;
    if (v & msb_of(size))     c->sr |= M68K_N;
}

/* N and Z from the value, V and C cleared: MOVE, logic, TST and friends */
static void set_logic(m68k_t *c, u32 v, int size)
{
    c->sr &= (u16)~(M68K_V | M68K_C);
    set_nz(c, v, size);
}

/* dst + src + carry in. With_x: ADDX rules (X as carry in, Z only cleared). */
static u32 do_add(m68k_t *c, u32 d, u32 s, int size, bool with_x, bool set_x)
{
    u32 m = mask_of(size), top = msb_of(size);
    u32 x = with_x && (c->sr & M68K_X) ? 1 : 0;
    u64 wide = (u64)(d & m) + (s & m) + x;
    u32 r = (u32)wide & m;
    u16 f = c->sr & (with_x ? 0xFFF4 : 0xFFF0);

    if (!set_x) f = (u16)((f & ~M68K_X) | (c->sr & M68K_X));
    if (wide > m) f |= set_x ? (M68K_C | M68K_X) : M68K_C;
    else if (set_x) f &= (u16)~M68K_X;
    if (~(d ^ s) & (d ^ r) & top) f |= M68K_V;
    if (r & top) f |= M68K_N;
    if (with_x) { if (r) f &= (u16)~M68K_Z; }
    else if (!r) f |= M68K_Z;
    c->sr = f;
    return r;
}

/* dst - src - borrow in. set_x false gives CMP. */
static u32 do_sub(m68k_t *c, u32 d, u32 s, int size, bool with_x, bool set_x)
{
    u32 m = mask_of(size), top = msb_of(size);
    u32 x = with_x && (c->sr & M68K_X) ? 1 : 0;
    u64 wide = (u64)(d & m) - (s & m) - x;
    u32 r = (u32)wide & m;
    u16 f = c->sr & (with_x ? 0xFFF4 : 0xFFF0);

    if (!set_x) f = (u16)((f & ~M68K_X) | (c->sr & M68K_X));
    if (wide >> 63) f |= set_x ? (M68K_C | M68K_X) : M68K_C;
    else if (set_x) f &= (u16)~M68K_X;
    if ((d ^ s) & (d ^ r) & top) f |= M68K_V;
    if (r & top) f |= M68K_N;
    if (with_x) { if (r) f &= (u16)~M68K_Z; }
    else if (!r) f |= M68K_Z;
    c->sr = f;
    return r;
}

static bool cond(const m68k_t *c, int cc)
{
    bool C = c->sr & M68K_C, V = c->sr & M68K_V, Z = c->sr & M68K_Z, N = c->sr & M68K_N;

    switch (cc) {
    case 0:  return true;
    case 1:  return false;
    case 2:  return !C && !Z;   /* HI */
    case 3:  return C || Z;     /* LS */
    case 4:  return !C;         /* CC */
    case 5:  return C;          /* CS */
    case 6:  return !Z;         /* NE */
    case 7:  return Z;          /* EQ */
    case 8:  return !V;         /* VC */
    case 9:  return V;          /* VS */
    case 10: return !N;         /* PL */
    case 11: return N;          /* MI */
    case 12: return N == V;     /* GE */
    case 13: return N != V;     /* LT */
    case 14: return !Z && N == V; /* GT */
    default: return Z || N != V;  /* LE */
    }
}

/* ---- effective addresses ------------------------------------------------------ */

typedef struct { int kind; int reg; u32 addr; } ea_t; /* kind: 0 Dn, 1 An, 2 memory, 3 immediate, -1 invalid */

static u32 index_ext(m68k_t *c, u32 base)
{
    u32 ext = fetch16(c);
    u32 idx = ext & 0x8000 ? c->a[(ext >> 12) & 7] : c->d[(ext >> 12) & 7];

    if (!(ext & 0x0800)) idx = (u32)(s32)(s16)idx;
    c->cycles += 2;
    return base + idx + (u32)(s32)(s8)ext;
}

static ea_t ea_resolve(m68k_t *c, int mode, int reg, int size)
{
    ea_t e = { 2, reg, 0 };
    u32 step = (size == 1 && reg == 7) ? 2 : (u32)size; /* the stack stays even */
    u32 base;

    switch (mode) {
    case 0: e.kind = 0; break;
    case 1: e.kind = 1; break;
    case 2: e.addr = c->a[reg]; break;
    case 3: e.addr = c->a[reg]; c->a[reg] += step; break;
    case 4: c->a[reg] -= step; e.addr = c->a[reg]; c->cycles += 2; break;
    case 5: e.addr = c->a[reg] + (u32)(s32)(s16)fetch16(c); break;
    case 6: e.addr = index_ext(c, c->a[reg]); break;
    default:
        switch (reg) {
        case 0: e.addr = (u32)(s32)(s16)fetch16(c); break;
        case 1: e.addr = fetch32(c); break;
        case 2: base = c->pc; e.addr = base + (u32)(s32)(s16)fetch16(c); break;
        case 3: base = c->pc; e.addr = index_ext(c, base); break;
        case 4:
            e.kind = 3;
            e.addr = size == 4 ? fetch32(c) : fetch16(c) & mask_of(size);
            break;
        default: e.kind = -1; break;
        }
    }
    return e;
}

static u32 ea_get(m68k_t *c, const ea_t *e, int size)
{
    switch (e->kind) {
    case 0:  return c->d[e->reg] & mask_of(size);
    case 1:  return c->a[e->reg] & mask_of(size);
    case 2:  return rd(c, e->addr, size);
    default: return e->addr;
    }
}

static void ea_put(m68k_t *c, const ea_t *e, u32 v, int size)
{
    u32 m = mask_of(size);

    if (e->kind == 0)      c->d[e->reg] = (c->d[e->reg] & ~m) | (v & m);
    else if (e->kind == 1) c->a[e->reg] = sext(v, size);
    else if (e->kind == 2) wr(c, e->addr, v, size);
}

/* Addressing category checks: an opcode with a mode outside the allowed
 * set is an illegal instruction. */
static bool ea_valid(int mode, int reg) { return mode < 7 || reg <= 4; }
static bool ea_is_data(int mode, int reg) { return mode != 1 && ea_valid(mode, reg); }
static bool ea_is_alterable(int mode, int reg) { return mode < 7 || reg <= 1; }
static bool ea_is_data_alt(int mode, int reg) { return mode != 1 && ea_is_alterable(mode, reg); }
static bool ea_is_mem_alt(int mode, int reg) { return mode >= 2 && ea_is_alterable(mode, reg); }
static bool ea_is_control(int mode, int reg)
{
    return mode == 2 || mode == 5 || mode == 6 || (mode == 7 && reg <= 3);
}

/* ---- instruction groups ----------------------------------------------------- */

/* An instruction the 68000 does not have: illegal instruction, or the
 * line A and line F traps. None of them is expected from a sound driver;
 * they are counted for whoever watches. */
static void illegal(m68k_t *c, u32 op, int vector)
{
    c->illegal++;
    c->illegal_pc = c->op_pc;
    c->illegal_op = (u16)op;
    exception(c, vector, c->op_pc);
}

#define ILLEGAL() do { illegal(c, op, 4); return; } while (0)
#define PRIVILEGED() do { if (!(c->sr & M68K_S)) { exception(c, 8, c->op_pc); return; } } while (0)

static const int size_tab[4] = { 1, 2, 4, 0 };

static u32 bcd_add(m68k_t *c, u32 d, u32 s)
{
    int lo = (int)(d & 15) + (int)(s & 15) + (c->sr & M68K_X ? 1 : 0);
    int hi = (int)((d >> 4) & 15) + (int)((s >> 4) & 15);
    bool carry = false;
    u32 r;

    if (lo > 9) { lo -= 10; hi++; }
    if (hi > 9) { hi -= 10; carry = true; }
    r = (u32)(((hi & 15) << 4) | (lo & 15));
    c->sr &= (u16)~(M68K_C | M68K_X);
    if (carry) c->sr |= M68K_C | M68K_X;
    if (r) c->sr &= (u16)~M68K_Z;
    return r;
}

static u32 bcd_sub(m68k_t *c, u32 d, u32 s)
{
    int lo = (int)(d & 15) - (int)(s & 15) - (c->sr & M68K_X ? 1 : 0);
    int hi = (int)((d >> 4) & 15) - (int)((s >> 4) & 15);
    bool borrow = false;
    u32 r;

    if (lo < 0) { lo += 10; hi--; }
    if (hi < 0) { hi += 10; borrow = true; }
    r = (u32)(((hi & 15) << 4) | (lo & 15));
    c->sr &= (u16)~(M68K_C | M68K_X);
    if (borrow) c->sr |= M68K_C | M68K_X;
    if (r) c->sr &= (u16)~M68K_Z;
    return r;
}

/* Line 0: immediates, bit operations, MOVEP */
static void line0(m68k_t *c, u32 op)
{
    int mode = (op >> 3) & 7, reg = op & 7;

    if (op & 0x0100) {
        if (mode == 1) { /* MOVEP */
            u32 addr = c->a[reg] + (u32)(s32)(s16)fetch16(c);
            int dn = (op >> 9) & 7, n = op & 0x40 ? 4 : 2;
            if (op & 0x80) {
                for (int i = 0; i < n; i++)
                    wr8(c, addr + (u32)i * 2, c->d[dn] >> ((n - 1 - i) * 8));
            } else {
                u32 v = 0;
                for (int i = 0; i < n; i++)
                    v = (v << 8) | rd8(c, addr + (u32)i * 2);
                if (n == 4) c->d[dn] = v;
                else c->d[dn] = (c->d[dn] & 0xFFFF0000) | v;
            }
            return;
        }
    } else if (((op >> 9) & 7) != 4) {
        /* ORI ANDI SUBI ADDI . EORI CMPI */
        int kind = (op >> 9) & 7, size = size_tab[(op >> 6) & 3];
        u32 imm, v, r;
        ea_t e;

        if (kind == 7 || !size) ILLEGAL();
        if (mode == 7 && reg == 4) { /* to CCR or SR */
            if (kind != 0 && kind != 1 && kind != 5) ILLEGAL();
            if (size == 4) ILLEGAL();
            if (size == 2) PRIVILEGED();
            imm = fetch16(c);
            v = c->sr;
            r = kind == 0 ? v | imm : kind == 1 ? v & imm : v ^ imm;
            if (size == 1) set_ccr(c, r); else set_sr(c, r);
            c->cycles += 8;
            return;
        }
        if (!ea_is_data_alt(mode, reg)) ILLEGAL();
        imm = size == 4 ? fetch32(c) : fetch16(c) & mask_of(size);
        e = ea_resolve(c, mode, reg, size);
        v = ea_get(c, &e, size);
        switch (kind) {
        case 0:  r = v | imm; set_logic(c, r, size); break;
        case 1:  r = v & imm; set_logic(c, r, size); break;
        case 2:  r = do_sub(c, v, imm, size, false, true); break;
        case 3:  r = do_add(c, v, imm, size, false, true); break;
        case 5:  r = v ^ imm; set_logic(c, r, size); break;
        default: do_sub(c, v, imm, size, false, false); return; /* CMPI */
        }
        ea_put(c, &e, r, size);
        return;
    }

    /* BTST BCHG BCLR BSET, bit number in a register or immediate */
    {
        int kind = (op >> 6) & 3;
        u32 bit, v;
        ea_t e;

        if (op & 0x0100) {
            if (kind == 0 ? !ea_is_data(mode, reg) : !ea_is_data_alt(mode, reg)) ILLEGAL();
            bit = c->d[(op >> 9) & 7];
        } else {
            if (kind == 0 ? (!ea_is_data(mode, reg) || (mode == 7 && reg == 4)) : !ea_is_data_alt(mode, reg))
                ILLEGAL();
            bit = fetch16(c);
        }
        if (mode == 0) {
            bit &= 31;
            v = c->d[reg];
            c->sr = (u16)((c->sr & ~M68K_Z) | (v & (1u << bit) ? 0 : M68K_Z));
            if (kind == 1) v ^= 1u << bit;
            else if (kind == 2) v &= ~(1u << bit);
            else if (kind == 3) v |= 1u << bit;
            c->d[reg] = v;
            c->cycles += 2;
        } else {
            bit &= 7;
            e = ea_resolve(c, mode, reg, 1);
            v = ea_get(c, &e, 1);
            c->sr = (u16)((c->sr & ~M68K_Z) | (v & (1u << bit) ? 0 : M68K_Z));
            if (kind == 1) v ^= 1u << bit;
            else if (kind == 2) v &= ~(1u << bit);
            else if (kind == 3) v |= 1u << bit;
            if (kind) ea_put(c, &e, v, 1);
        }
    }
}

/* Lines 1 to 3: MOVE and MOVEA */
static void line_move(m68k_t *c, u32 op)
{
    int size = (op >> 12) == 1 ? 1 : (op >> 12) == 3 ? 2 : 4;
    int smode = (op >> 3) & 7, sreg = op & 7;
    int dmode = (op >> 6) & 7, dreg = (op >> 9) & 7;
    ea_t s, d;
    u32 v;

    if (!ea_valid(smode, sreg) || (smode == 1 && size == 1)) ILLEGAL();
    if (dmode == 1 ? size == 1 : !ea_is_data_alt(dmode, dreg)) ILLEGAL();

    s = ea_resolve(c, smode, sreg, size);
    v = ea_get(c, &s, size);
    if (dmode == 1) { /* MOVEA: sign extended, flags untouched */
        c->a[dreg] = sext(v, size);
        return;
    }
    d = ea_resolve(c, dmode, dreg, size);
    if (dmode == 4) c->cycles -= 2; /* no penalty for a predecrement destination */
    ea_put(c, &d, v, size);
    set_logic(c, v, size);
}

static void movem(m68k_t *c, u32 op)
{
    int size = op & 0x40 ? 4 : 2, mode = (op >> 3) & 7, reg = op & 7;
    bool to_reg = op & 0x0400;
    u32 list = fetch16(c), addr;
    ea_t e;

    if (to_reg) {
        if (!(mode == 3 || ea_is_control(mode, reg))) ILLEGAL();
        if (mode == 3) addr = c->a[reg];
        else { e = ea_resolve(c, mode, reg, size); addr = e.addr; }
        for (int i = 0; i < 16; i++) {
            if (!(list & (1u << i))) continue;
            u32 v = sext(rd(c, addr, size), size);
            if (i < 8) c->d[i] = v; else c->a[i - 8] = v;
            addr += (u32)size;
        }
        if (mode == 3) c->a[reg] = addr;
        c->cycles += 4;
        return;
    }

    if (!(mode == 4 || (ea_is_control(mode, reg) && !(mode == 7 && reg >= 2)))) ILLEGAL();
    if (mode == 4) { /* the list is reversed: bit 0 is A7 */
        addr = c->a[reg];
        for (int i = 0; i < 16; i++) {
            if (!(list & (1u << i))) continue;
            addr -= (u32)size;
            wr(c, addr, i < 8 ? c->a[7 - i] : c->d[15 - i], size);
        }
        c->a[reg] = addr;
        return;
    }
    e = ea_resolve(c, mode, reg, size);
    addr = e.addr;
    for (int i = 0; i < 16; i++) {
        if (!(list & (1u << i))) continue;
        wr(c, addr, i < 8 ? c->d[i] : c->a[i - 8], size);
        addr += (u32)size;
    }
}

/* Line 4: miscellaneous */
static void line4(m68k_t *c, u32 op)
{
    int mode = (op >> 3) & 7, reg = op & 7, size = size_tab[(op >> 6) & 3];
    ea_t e;
    u32 v, r;

    if (op & 0x0100) {
        int dn = (op >> 9) & 7;
        if ((op & 0xC0) == 0xC0) { /* LEA */
            if (!ea_is_control(mode, reg)) ILLEGAL();
            e = ea_resolve(c, mode, reg, 4);
            c->a[dn] = e.addr;
            return;
        }
        if ((op & 0xC0) == 0x80) { /* CHK */
            if (!ea_is_data(mode, reg)) ILLEGAL();
            e = ea_resolve(c, mode, reg, 2);
            s32 bound = (s16)ea_get(c, &e, 2), val = (s16)c->d[dn];
            c->sr &= (u16)~(M68K_N | M68K_Z | M68K_V | M68K_C);
            c->cycles += 6;
            if (val < 0) { c->sr |= M68K_N; exception(c, 6, c->pc); }
            else if (val > bound) exception(c, 6, c->pc);
            return;
        }
        ILLEGAL();
    }

    switch ((op >> 8) & 0xF) {
    case 0x0: /* NEGX, MOVE from SR */
        if (!ea_is_data_alt(mode, reg)) ILLEGAL();
        if (!size) {
            e = ea_resolve(c, mode, reg, 2);
            if (e.kind == 2) rd16(c, e.addr); /* the 68000 reads before it writes */
            ea_put(c, &e, c->sr, 2);
            return;
        }
        e = ea_resolve(c, mode, reg, size);
        v = ea_get(c, &e, size);
        ea_put(c, &e, do_sub(c, 0, v, size, true, true), size);
        return;
    case 0x2: /* CLR */
        if (!size || !ea_is_data_alt(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        if (e.kind == 2) rd(c, e.addr, size);
        ea_put(c, &e, 0, size);
        set_logic(c, 0, size);
        return;
    case 0x4: /* NEG, MOVE to CCR */
        if (!size) {
            if (!ea_is_data(mode, reg)) ILLEGAL();
            e = ea_resolve(c, mode, reg, 2);
            set_ccr(c, ea_get(c, &e, 2));
            c->cycles += 8;
            return;
        }
        if (!ea_is_data_alt(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        v = ea_get(c, &e, size);
        ea_put(c, &e, do_sub(c, 0, v, size, false, true), size);
        return;
    case 0x6: /* NOT, MOVE to SR */
        if (!size) {
            if (!ea_is_data(mode, reg)) ILLEGAL();
            PRIVILEGED();
            e = ea_resolve(c, mode, reg, 2);
            set_sr(c, ea_get(c, &e, 2));
            c->cycles += 8;
            return;
        }
        if (!ea_is_data_alt(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        r = ~ea_get(c, &e, size) & mask_of(size);
        ea_put(c, &e, r, size);
        set_logic(c, r, size);
        return;
    case 0x8:
        switch ((op >> 6) & 3) {
        case 0: /* NBCD */
            if (!ea_is_data_alt(mode, reg)) ILLEGAL();
            e = ea_resolve(c, mode, reg, 1);
            v = ea_get(c, &e, 1);
            ea_put(c, &e, bcd_sub(c, 0, v), 1);
            c->cycles += 2;
            return;
        case 1:
            if (mode == 0) { /* SWAP */
                c->d[reg] = (c->d[reg] << 16) | (c->d[reg] >> 16);
                set_logic(c, c->d[reg], 4);
                return;
            }
            if (!ea_is_control(mode, reg)) ILLEGAL();
            e = ea_resolve(c, mode, reg, 4); /* PEA */
            push32(c, e.addr);
            return;
        default:
            if (mode == 0) { /* EXT */
                if (op & 0x40) { c->d[reg] = (u32)(s32)(s16)c->d[reg]; set_logic(c, c->d[reg], 4); }
                else {
                    c->d[reg] = (c->d[reg] & 0xFFFF0000) | ((u32)(s32)(s8)c->d[reg] & 0xFFFF);
                    set_logic(c, c->d[reg], 2);
                }
                return;
            }
            movem(c, op);
            return;
        }
    case 0xA: /* TST, TAS, ILLEGAL */
        if (op == 0x4AFC) ILLEGAL();
        if (!ea_is_data_alt(mode, reg)) ILLEGAL();
        if (!size) { /* TAS */
            e = ea_resolve(c, mode, reg, 1);
            v = ea_get(c, &e, 1);
            set_logic(c, v, 1);
            ea_put(c, &e, v | 0x80, 1);
            c->cycles += 2;
            return;
        }
        e = ea_resolve(c, mode, reg, size);
        set_logic(c, ea_get(c, &e, size), size);
        return;
    case 0xC:
        if (!(op & 0x80)) ILLEGAL();
        movem(c, op);
        return;
    case 0xE:
        break;
    default:
        ILLEGAL();
    }

    /* 0x4Exx */
    if ((op & 0xC0) == 0x80 || (op & 0xC0) == 0xC0) { /* JSR, JMP */
        if (!ea_is_control(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, 4);
        if (!(op & 0x40)) push32(c, c->pc);
        c->pc = e.addr;
        c->cycles += 4;
        return;
    }
    if ((op & 0xC0) != 0x40) ILLEGAL();
    switch ((op >> 3) & 7) {
    case 0: case 1: /* TRAP */
        exception(c, 32 + (int)(op & 15), c->pc);
        return;
    case 2: /* LINK */
        push32(c, c->a[reg]);
        c->a[reg] = c->a[7];
        c->a[7] += (u32)(s32)(s16)fetch16(c);
        return;
    case 3: /* UNLK */
        c->a[7] = c->a[reg];
        c->a[reg] = pop32(c);
        return;
    case 4: PRIVILEGED(); c->usp = c->a[reg]; return;
    case 5: PRIVILEGED(); c->a[reg] = c->usp; return;
    case 6:
        switch (reg) {
        case 0: PRIVILEGED(); c->cycles += 128; return; /* RESET: external devices only */
        case 1: return;                                 /* NOP */
        case 2: /* STOP */
            PRIVILEGED();
            set_sr(c, fetch16(c));
            c->stopped = true;
            return;
        case 3: /* RTE */
            PRIVILEGED();
            v = pop16(c);
            c->pc = pop32(c);
            set_sr(c, v);
            c->cycles += 4;
            return;
        case 5: c->pc = pop32(c); c->cycles += 4; return; /* RTS */
        case 6: if (c->sr & M68K_V) exception(c, 7, c->pc); return; /* TRAPV */
        case 7: /* RTR */
            set_ccr(c, pop16(c));
            c->pc = pop32(c);
            c->cycles += 4;
            return;
        default: ILLEGAL();
        }
    default:
        ILLEGAL();
    }
}

/* Line 5: ADDQ, SUBQ, Scc, DBcc */
static void line5(m68k_t *c, u32 op)
{
    int mode = (op >> 3) & 7, reg = op & 7, size = size_tab[(op >> 6) & 3];
    ea_t e;

    if (!size) {
        bool yes = cond(c, (op >> 8) & 15);
        if (mode == 1) { /* DBcc */
            u32 base = c->pc;
            s32 disp = (s16)fetch16(c);
            if (!yes) {
                u32 n = (c->d[reg] - 1) & 0xFFFF;
                c->d[reg] = (c->d[reg] & 0xFFFF0000) | n;
                if (n != 0xFFFF) c->pc = base + (u32)disp;
            }
            c->cycles += 2;
            return;
        }
        if (!ea_is_data_alt(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, 1);
        if (e.kind == 2) rd8(c, e.addr);
        ea_put(c, &e, yes ? 0xFF : 0, 1);
        return;
    }

    u32 q = (op >> 9) & 7;
    if (!q) q = 8;
    if (!ea_is_alterable(mode, reg) || (mode == 1 && size == 1)) ILLEGAL();
    if (mode == 1) { /* whole address register, no flags */
        c->a[reg] = op & 0x0100 ? c->a[reg] - q : c->a[reg] + q;
        c->cycles += 4;
        return;
    }
    e = ea_resolve(c, mode, reg, size);
    u32 v = ea_get(c, &e, size);
    ea_put(c, &e, op & 0x0100 ? do_sub(c, v, q, size, false, true) : do_add(c, v, q, size, false, true), size);
}

/* Line 6: Bcc, BRA, BSR */
static void line6(m68k_t *c, u32 op)
{
    int cc = (op >> 8) & 15;
    u32 base = c->pc;
    s32 disp = (s8)op;

    if (disp == 0) disp = (s16)fetch16(c);
    if (cc == 1) { /* BSR */
        push32(c, c->pc);
        c->pc = base + (u32)disp;
    } else if (cond(c, cc)) {
        c->pc = base + (u32)disp;
        c->cycles += 2;
    }
    c->cycles += 4;
}

/* Lines 8 and C: OR/AND with DIVx/MULx, SBCD/ABCD and EXG */
static void line_logic(m68k_t *c, u32 op, bool is_and)
{
    int mode = (op >> 3) & 7, reg = op & 7, dn = (op >> 9) & 7, opmode = (op >> 6) & 7;
    ea_t e;
    u32 v, r;

    if (opmode == 3 || opmode == 7) { /* MULU MULS / DIVU DIVS */
        if (!ea_is_data(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, 2);
        v = ea_get(c, &e, 2);
        if (is_and) {
            r = opmode == 3 ? (c->d[dn] & 0xFFFF) * v : (u32)((s32)(s16)c->d[dn] * (s32)(s16)v);
            c->d[dn] = r;
            set_logic(c, r, 4);
            c->cycles += 50;
            return;
        }
        if (!v) { exception(c, 5, c->pc); return; }
        c->sr &= (u16)~(M68K_N | M68K_Z | M68K_V | M68K_C);
        if (opmode == 3) {
            u32 quo = c->d[dn] / v, rem = c->d[dn] % v;
            if (quo > 0xFFFF) c->sr |= M68K_V | M68K_N;
            else { c->d[dn] = (rem << 16) | quo; set_nz(c, quo, 2); }
            c->cycles += 136;
        } else {
            s64 num = (s32)c->d[dn], den = (s16)v;
            s64 quo = num / den, rem = num % den;
            if (quo > 32767 || quo < -32768) c->sr |= M68K_V | M68K_N;
            else { c->d[dn] = (((u32)rem & 0xFFFF) << 16) | ((u32)quo & 0xFFFF); set_nz(c, (u32)quo, 2); }
            c->cycles += 154;
        }
        return;
    }

    if (opmode == 4 && mode <= 1) { /* SBCD / ABCD */
        u32 s, d;
        if (mode == 0) {
            s = c->d[reg] & 0xFF; d = c->d[dn] & 0xFF;
            r = is_and ? bcd_add(c, d, s) : bcd_sub(c, d, s);
            c->d[dn] = (c->d[dn] & 0xFFFFFF00) | r;
        } else {
            ea_t se = ea_resolve(c, 4, reg, 1), de;
            s = ea_get(c, &se, 1);
            de = ea_resolve(c, 4, dn, 1);
            d = ea_get(c, &de, 1);
            ea_put(c, &de, is_and ? bcd_add(c, d, s) : bcd_sub(c, d, s), 1);
        }
        c->cycles += 2;
        return;
    }

    if (is_and && (opmode == 5 || opmode == 6) && mode <= 1) { /* EXG */
        u32 *x, *y;
        if (opmode == 5 && mode == 0)      { x = &c->d[dn]; y = &c->d[reg]; }
        else if (opmode == 5)              { x = &c->a[dn]; y = &c->a[reg]; }
        else if (mode == 1)                { x = &c->d[dn]; y = &c->a[reg]; }
        else ILLEGAL();
        v = *x; *x = *y; *y = v;
        c->cycles += 2;
        return;
    }

    int size = size_tab[opmode & 3];
    if (opmode < 3) { /* <ea> op Dn -> Dn */
        if (!ea_is_data(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        v = ea_get(c, &e, size);
        r = is_and ? (c->d[dn] & v) : (c->d[dn] | v);
        r &= mask_of(size);
        c->d[dn] = (c->d[dn] & ~mask_of(size)) | r;
    } else {          /* Dn op <ea> -> <ea> */
        if (!ea_is_mem_alt(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        v = ea_get(c, &e, size);
        r = (is_and ? (c->d[dn] & v) : (c->d[dn] | v)) & mask_of(size);
        ea_put(c, &e, r, size);
    }
    set_logic(c, r, size);
}

/* Lines 9 and D: SUB/ADD, SUBA/ADDA, SUBX/ADDX */
static void line_arith(m68k_t *c, u32 op, bool is_add)
{
    int mode = (op >> 3) & 7, reg = op & 7, dn = (op >> 9) & 7, opmode = (op >> 6) & 7;
    int size = size_tab[opmode & 3];
    ea_t e;
    u32 v, r;

    if (opmode == 3 || opmode == 7) { /* ADDA / SUBA */
        size = opmode == 3 ? 2 : 4;
        if (!ea_valid(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        v = sext(ea_get(c, &e, size), size);
        c->a[dn] = is_add ? c->a[dn] + v : c->a[dn] - v;
        c->cycles += 4;
        return;
    }
    if (opmode >= 4 && mode <= 1) { /* ADDX / SUBX */
        if (mode == 0) {
            r = is_add ? do_add(c, c->d[dn], c->d[reg], size, true, true)
                       : do_sub(c, c->d[dn], c->d[reg], size, true, true);
            c->d[dn] = (c->d[dn] & ~mask_of(size)) | r;
        } else {
            ea_t se = ea_resolve(c, 4, reg, size), de;
            u32 s = ea_get(c, &se, size);
            de = ea_resolve(c, 4, dn, size);
            v = ea_get(c, &de, size);
            ea_put(c, &de, is_add ? do_add(c, v, s, size, true, true) : do_sub(c, v, s, size, true, true), size);
        }
        return;
    }
    if (opmode < 3) {
        if (!ea_valid(mode, reg) || (mode == 1 && size == 1)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        v = ea_get(c, &e, size);
        r = is_add ? do_add(c, c->d[dn], v, size, false, true) : do_sub(c, c->d[dn], v, size, false, true);
        c->d[dn] = (c->d[dn] & ~mask_of(size)) | r;
    } else {
        if (!ea_is_mem_alt(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        v = ea_get(c, &e, size);
        r = is_add ? do_add(c, v, c->d[dn], size, false, true) : do_sub(c, v, c->d[dn], size, false, true);
        ea_put(c, &e, r, size);
    }
}

/* Line B: CMP, CMPA, CMPM, EOR */
static void lineB(m68k_t *c, u32 op)
{
    int mode = (op >> 3) & 7, reg = op & 7, dn = (op >> 9) & 7, opmode = (op >> 6) & 7;
    int size = size_tab[opmode & 3];
    ea_t e;
    u32 v, r;

    if (opmode == 3 || opmode == 7) { /* CMPA */
        size = opmode == 3 ? 2 : 4;
        if (!ea_valid(mode, reg)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        do_sub(c, c->a[dn], sext(ea_get(c, &e, size), size), 4, false, false);
        return;
    }
    if (opmode < 3) { /* CMP */
        if (!ea_valid(mode, reg) || (mode == 1 && size == 1)) ILLEGAL();
        e = ea_resolve(c, mode, reg, size);
        do_sub(c, c->d[dn], ea_get(c, &e, size), size, false, false);
        return;
    }
    if (mode == 1) { /* CMPM (Ay)+,(Ax)+ */
        ea_t se = ea_resolve(c, 3, reg, size), de;
        u32 s = ea_get(c, &se, size);
        de = ea_resolve(c, 3, dn, size);
        do_sub(c, ea_get(c, &de, size), s, size, false, false);
        return;
    }
    if (!ea_is_data_alt(mode, reg)) ILLEGAL(); /* EOR */
    e = ea_resolve(c, mode, reg, size);
    v = ea_get(c, &e, size);
    r = (v ^ c->d[dn]) & mask_of(size);
    ea_put(c, &e, r, size);
    set_logic(c, r, size);
}

/* One shift or rotate, bit by bit so every flag falls out naturally.
 * kind: 0 arithmetic, 1 logical, 2 rotate through X, 3 rotate. */
static u32 shift(m68k_t *c, u32 v, int kind, bool left, unsigned count, int size)
{
    u32 m = mask_of(size), top = msb_of(size);
    bool x = c->sr & M68K_X, carry = false, overflow = false;

    v &= m;
    for (unsigned i = 0; i < count; i++) {
        bool out = left ? (v & top) != 0 : (v & 1) != 0;
        u32 in = 0;

        if (kind == 2)      in = x;
        else if (kind == 3) in = out;
        else if (kind == 0 && !left) in = (v & top) != 0;

        if (left) {
            u32 n = ((v << 1) | in) & m;
            if (kind == 0 && ((v ^ n) & top)) overflow = true;
            v = n;
        } else {
            v = (v >> 1) | (in ? top : 0);
        }
        carry = out;
        if (kind != 3) x = out;
    }

    c->sr &= (u16)~(M68K_N | M68K_Z | M68K_V | M68K_C);
    if (count) {
        if (carry) c->sr |= M68K_C;
        if (kind != 3) c->sr = (u16)((c->sr & ~M68K_X) | (x ? M68K_X : 0));
    } else if (kind == 2 && x) {
        c->sr |= M68K_C; /* ROXx by zero copies X into C */
    }
    if (overflow) c->sr |= M68K_V;
    set_nz(c, v, size);
    return v;
}

static void lineE(m68k_t *c, u32 op)
{
    int size = size_tab[(op >> 6) & 3], reg = op & 7;
    bool left = op & 0x0100;

    if (!size) { /* memory, one bit */
        int mode = (op >> 3) & 7;
        if ((op & 0x0800) || !ea_is_mem_alt(mode, reg)) ILLEGAL();
        ea_t e = ea_resolve(c, mode, reg, 2);
        ea_put(c, &e, shift(c, ea_get(c, &e, 2), (op >> 9) & 3, left, 1, 2), 2);
        return;
    }
    unsigned count = (op >> 9) & 7;
    if (op & 0x20) count = c->d[count] & 63;
    else if (!count) count = 8;
    u32 r = shift(c, c->d[reg], (op >> 3) & 3, left, count, size);
    c->d[reg] = (c->d[reg] & ~mask_of(size)) | r;
    c->cycles += 2 + 2 * (int)count + (size == 4 ? 2 : 0);
}

static void execute(m68k_t *c, u32 op)
{
    switch (op >> 12) {
    case 0x0: line0(c, op); break;
    case 0x1: case 0x2: case 0x3: line_move(c, op); break;
    case 0x4: line4(c, op); break;
    case 0x5: line5(c, op); break;
    case 0x6: line6(c, op); break;
    case 0x7:
        if (op & 0x0100) { illegal(c, op, 4); break; }
        c->d[(op >> 9) & 7] = (u32)(s32)(s8)op; /* MOVEQ */
        set_logic(c, c->d[(op >> 9) & 7], 4);
        break;
    case 0x8: line_logic(c, op, false); break;
    case 0x9: line_arith(c, op, false); break;
    case 0xA: illegal(c, op, 10); break;
    case 0xB: lineB(c, op); break;
    case 0xC: line_logic(c, op, true); break;
    case 0xD: line_arith(c, op, true); break;
    case 0xE: lineE(c, op); break;
    default:  illegal(c, op, 11); break;
    }
}

/* ---- public interface --------------------------------------------------------- */

void m68k_init(m68k_t *cpu, const m68k_bus_t *bus)
{
    memset(cpu, 0, sizeof *cpu);
    cpu->bus = *bus;
    cpu->sr = 0x2700;
}

void m68k_reset(m68k_t *cpu)
{
    cpu->sr = 0x2700;
    cpu->stopped = false;
    cpu->cycles = 0;
    cpu->a[7] = rd32(cpu, 0);
    cpu->pc = rd32(cpu, 4);
}

void m68k_set_irq(m68k_t *cpu, int level)
{
    cpu->irq = level & 7;
}

int m68k_step(m68k_t *cpu)
{
    int mask = (cpu->sr >> 8) & 7;

    cpu->cycles = 0;
    if (cpu->irq > mask || cpu->irq == 7) {
        int level = cpu->irq;
        cpu->stopped = false;
        exception(cpu, 24 + level, cpu->pc); /* autovector */
        cpu->sr = (u16)((cpu->sr & ~0x0700) | (level << 8));
        if (level == 7) cpu->irq = 0; /* level 7 is edge triggered */
        cpu->cycles += 10;
    } else if (cpu->stopped) {
        cpu->cycles = 4;
    } else {
        cpu->op_pc = cpu->pc;
        execute(cpu, fetch16(cpu));
        cpu->instructions++;
    }
    cpu->total_cycles += (u64)cpu->cycles;
    return cpu->cycles;
}
