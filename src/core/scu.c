/* SCU: interrupt controller, DMA, timers and the DSP. */
#include "saturn.h"

#include <string.h>

enum {
    REG_D0EN = 0x10 / 4, REG_D0MD = 0x14 / 4,
    REG_PPAF = 0x80 / 4, REG_PPD = 0x84 / 4, REG_PDA = 0x88 / 4, REG_PDD = 0x8C / 4,
    REG_T0C = 0x90 / 4, REG_T1S = 0x94 / 4, REG_T1MD = 0x98 / 4,
    REG_IMS = 0xA0 / 4, REG_IST = 0xA4 / 4, REG_AIACK = 0xA8 / 4, REG_VER = 0xC8 / 4
};

static const u8 int_level[14] = { 15, 14, 13, 12, 11, 10, 9, 8, 8, 6, 6, 5, 3, 2 };

/* Puts the highest priority pending, unmasked source on the master's IRL.
 * A source that has been put there stays pending until the master takes
 * it: masking it afterwards, or writing 0 to its status bit, clears the
 * status but not the request already handed over, which only the
 * acknowledge (or a reset) drops. Programs rely on it: the BIOS mask
 * change (SYS_CHGSCUIMSK) writes IST at the end of a long VBlank-IN
 * handler, after VBlank-OUT came in with the CPU still masked, and
 * Shunsai's frame change, which its VBlank-OUT handler does, would be
 * lost; the file system library of Pachi-Slot Kanzen Kouryaku Uni-Colle
 * '97 masks VBlank-OUT in the same line it comes in, and Photo Genic and
 * the Japanese Astal stop on the same kind of turn. */
static void update(saturn_t *sat)
{
    scu_t *s = &sat->scu;
    u32 pending = (s->ist & ~s->ims & 0x3FFF) | s->held;
    int best = -1;

    for (int bit = 0; bit < 14; bit++)
        if ((pending >> bit) & 1 && (best < 0 || int_level[bit] > int_level[best]))
            best = bit;

    /* external interrupts from the A-bus: 0 is the CD block, 12 the
     * modem. Levels 7, 4 and 1 by groups of four (ST-097), all masked by
     * IMS bit 15, and taken only while AIACK is 1; taking one sets it
     * back to 0 (ST-097, AIACK): the program sets it again for the next. */
    static const u8 ext_level[16] = { 7, 7, 7, 7, 4, 4, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1 };
    if ((s->ist >> 16) && !(s->ims & 0x8000) && (s->reg[REG_AIACK] & 1)) {
        int ext = -1;
        for (int n = 0; n < 16; n++)
            if ((s->ist >> (16 + n)) & 1 && (ext < 0 || ext_level[n] > ext_level[ext]))
                ext = n;
        if (ext >= 0 && (best < 0 || int_level[best] < ext_level[ext])) {
            s->irq_bit = 16 + ext;
            s->held = 0;
            sh2_set_irl(&sat->master, ext_level[ext], 0x50u + (unsigned)ext);
            return;
        }
    }
    /* only what is on the lines now is held: a request a higher one takes
     * the lines from goes back under the mask and the status. Baku Baku
     * Animal masks timer 0, whose handler it then drops, while VBlank-IN
     * is being answered; holding timer 0 on, the CPU took it inside the
     * VBlank-IN handler and returned into the BIOS. */
    s->irq_bit = best;
    s->held = best >= 0 ? 1u << best : 0;
    if (best >= 0)
        sh2_set_irl(&sat->master, int_level[best], 0x40u + (unsigned)best);
    else
        sh2_set_irl(&sat->master, 0, 0);
}

/* The slave's HBlank-IN and VBlank-IN are levels, not latched requests:
 * IRL 6 for as long as vertical blanking lasts, IRL 2 during horizontal
 * blanking outside it, nothing in the active part of a line. A handler
 * that returns while the blank still lasts is entered again, and a
 * request the slave had masked is gone once the blank ends (Saturn
 * technical bulletin #28, 2.3). */
void scu_slave_irq(saturn_t *sat)
{
    if (sat->vdp2.vblank)      sh2_set_irl(&sat->slave, 6, 0x43); /* VBLANK IN */
    else if (sat->vdp2.hblank) sh2_set_irl(&sat->slave, 2, 0x41); /* HBLANK IN */
    else                       sh2_set_irl(&sat->slave, 0, 0);
}

void scu_raise(saturn_t *sat, int source)
{
    sat->scu.ist |= 1u << source;
    update(sat);
}

void scu_irq_ack(saturn_t *sat, sh2_t *cpu)
{
    scu_t *s = &sat->scu;

    if (cpu == &sat->slave)
        return; /* levels: they drop when the blank ends */
    if (s->irq_bit >= 0) {
        s->ist &= ~(1u << s->irq_bit);
        s->held &= ~(1u << s->irq_bit);
        if (s->irq_bit >= 16)
            s->reg[REG_AIACK] &= ~1u;
        update(sat);
    }
}

/* ---- DMA -------------------------------------------------------------- */

static bool is_b_bus(u32 addr)
{
    addr &= 0x07FFFFFF;
    return addr >= 0x05A00000 && addr < 0x05FE0000;
}

/* Copies one block. The B-bus is 16 bits wide and there the write step
 * applies to every word; elsewhere the addresses just move forward. */
static void dma_copy(saturn_t *sat, u32 *src_p, u32 *dst_p, u32 count, u32 read_add, u32 write_add)
{
    u32 src = *src_p, dst = *dst_p;

    if (is_b_bus(dst)) {
        for (u32 i = 0; i < count; i += 2) {
            /* the source may start on any byte: an odd one is not rounded
             * down to the word that holds it */
            u32 v = (src & 1) ? saturn_read(sat, src, 1) << 8 | saturn_read(sat, src + 1, 1)
                              : saturn_read(sat, src, 2);
            /* the VDP1 registers take no writes from a transfer: one that
             * runs off the end of the frame buffer leaves them alone */
            if ((dst & 0x07F80000) != 0x05D00000)
                saturn_write(sat, dst, v, 2);
            dst += write_add;
            src += read_add ? 2 : 0;
        }
    } else {
        for (u32 i = 0; i < count; i++) {
            saturn_write(sat, dst, saturn_read(sat, src, 1), 1);
            dst += write_add ? 1 : 0;
            src += read_add ? 1 : 0;
        }
    }
    *src_p = src;
    *dst_p = dst;
}

/* ---- DMA time ---------------------------------------------------------
 *
 * The copy itself is done at once, and the time it takes on the console is
 * spent after it. A transfer moves long words, each one read and then
 * written, the read of the next overlapping the write of this one, so a
 * long word costs what the slower of its two sides costs. Estimated
 * master cycles per long word for each side: high work RAM is SDRAM read
 * in bursts, the VDPs take a word per cycle or so, the sound chip and the
 * A bus are slow. None of these figures is in the manuals.
 *
 * While a transfer uses high work RAM the SCU holds the CPUs' bus for its
 * whole length (the SCU manual and its final specifications have the CPU
 * wait while the SCU holds the bus): a CPU running from its cache goes
 * on, its first access past the cache waits for the end (see bus_free_at).
 * Between the A and B buses the CPUs go on.
 *
 * The end interrupt comes when that length is over (the SCU manual has
 * the end flagged when the transfer is done). Programs start a transfer
 * and only then mark it busy, counting on the interrupt to clear the mark,
 * so even the shortest one ends no sooner than DMA_END_CYCLES after the
 * start, past the next instruction; 48 is not measured. Ide Yousuke
 * Meijin no Shin Jissen Mahjong waits for each CD sector it sends to the
 * VDP2 and loads more slowly for it, as it must on the console. */
#define DMA_END_CYCLES 48

static unsigned side_cycles(u32 addr, bool write)
{
    addr &= 0x07FFFFFF;
    if (addr >= 0x06000000)             return write ? 1 : 2;  /* high work RAM */
    if (addr >= 0x05C00000)             return 2;              /* VDP1, VDP2 */
    if (addr >= 0x05A00000)             return 26;             /* sound */
    if (addr >= 0x05800000)             return 16;             /* CD block */
    return 10;                                                 /* the rest of the A bus */
}

static unsigned long_cycles(u32 src, u32 dst)
{
    unsigned r = side_cycles(src, false), w = side_cycles(dst, true);
    return r > w ? r : w;
}

/* The SCU reaches the A bus, the B bus and high work RAM only. What lies
 * below 0x02000000 (boot ROM, SMPC, backup RAM, low work RAM) is on the
 * CPU bus, out of its reach (SCU-DMA cannot use low work RAM: technical
 * bulletins, ST-210 No. 04). A transfer from or to there is not made:
 * World Cup '98 France starts one from address 0 with a byte count of 0,
 * which copied a megabyte of boot ROM over the whole VDP2 VRAM and showed
 * through its first screens. */
static bool scu_reaches(u32 addr)
{
    return (addr & 0x07FFFFFF) >= 0x02000000;
}

static bool is_high_ram(u32 addr)
{
    return (addr & 0x07FFFFFF) >= 0x06000000;
}

static void dma_finish(saturn_t *sat, int level, u64 cycles, bool hold)
{
    u32 t = cycles > 0x10000000 ? 0x10000000 : (u32)cycles;

    sat->scu.dma_end[level] = t > DMA_END_CYCLES ? (s32)t : DMA_END_CYCLES;
    if (hold) {
        sh2_t *cpu[2] = { &sat->master, &sat->slave };
        for (int i = 0; i < 2; i++)
            if (cpu[i]->bus_free_at < cpu[i]->cycles + t) {
                cpu[i]->bus_free_at = cpu[i]->cycles + t;
                cpu[i]->bus_touched = false; /* the write that started it was done first */
            }
    }
}

/* For the profile that asks for it: a DMA end that would come in the last
 * cycles before VBlank-IN or VBlank-OUT waits until the blank has begun. */
#define BLANK_GUARD 256

void scu_tick(saturn_t *sat, int cycles)
{
    for (int level = 0; level < 3; level++) {
        s32 *t = &sat->scu.dma_end[level];
        if (*t > 0 && (*t -= cycles) <= 0) {
            if (sat->dma_end_off_blank && vdp2_blank_within(sat, BLANK_GUARD)) {
                *t = 1; /* after the blank starts */
                continue;
            }
            *t = 0;
            scu_raise(sat, SCU_INT_DMA0_END - level);
        }
    }
}

/* Master cycles until the next end interrupt, or INT_MAX. */
int scu_next_event(const saturn_t *sat)
{
    int next = 0x7FFFFFFF;
    for (int level = 0; level < 3; level++)
        if (sat->scu.dma_end[level] > 0 && sat->scu.dma_end[level] < next)
            next = sat->scu.dma_end[level];
    return next;
}

/* A table that never ends would hang the machine; no program needs this many. */
#define DMA_INDIRECT_MAX 1024

static void dma_run(saturn_t *sat, int level)
{
    scu_t *s = &sat->scu;
    u32 *r = &s->reg[level * 8];
    u32 size_mask = level == 0 ? 0xFFFFF : 0xFFF;
    u32 read_add = (r[3] & 0x100) ? 4 : 0;
    u32 write_code = r[3] & 7;
    u32 write_add = write_code ? (1u << write_code) : 0;
    u64 cycles = 0;
    bool hold = false;

    if (r[5] & 0x01000000) {
        /* Indirect mode: the write address register points to a table of
         * blocks, three long words each: size, destination, source. Bit 31
         * of the source marks the last block. The size has 20 bits on every
         * level, not the width of the level's count register: the SGL sends
         * Rabbit's 8 KB sprite list through level 1. Assumed, not yet seen
         * in a program: the write address update leaves the register after
         * the table. */
        u32 table = r[1] & 0x07FFFFFF;
        for (int n = 0; n < DMA_INDIRECT_MAX; n++, table += 12) {
            u32 count = saturn_read(sat, table, 4) & 0xFFFFF;
            u32 dst = saturn_read(sat, table + 4, 4) & 0x07FFFFFF;
            u32 last = saturn_read(sat, table + 8, 4);
            u32 src = last & 0x07FFFFFF;
            u32 n_bytes = count ? count : 0x100000;

            cycles += 3ull * side_cycles(table, false);  /* the three long words of the entry */
            cycles += (u64)((n_bytes + 3) / 4) * long_cycles(src, dst);
            hold = hold || is_high_ram(src) || is_high_ram(dst) || is_high_ram(table);
            if (scu_reaches(src) && scu_reaches(dst))
                dma_copy(sat, &src, &dst, n_bytes, read_add, write_add);
            if (last & 0x80000000) {
                table += 12;
                break;
            }
        }
        if (r[5] & 0x00000100) r[1] = table;
    } else {
        u32 src = r[0] & 0x07FFFFFF, dst = r[1] & 0x07FFFFFF;
        u32 count = r[2] & size_mask;
        u32 n_bytes = count ? count : size_mask + 1;

        cycles = (u64)((n_bytes + 3) / 4) * long_cycles(src, dst);
        hold = is_high_ram(src) || is_high_ram(dst);
        if (scu_reaches(src) && scu_reaches(dst))
            dma_copy(sat, &src, &dst, n_bytes, read_add, write_add);
        else
            cycles = 0;
        if (r[5] & 0x00010000) r[0] = src;   /* read address update */
        if (r[5] & 0x00000100) r[1] = dst;   /* write address update */
    }
    r[4] &= ~1u;
    dma_finish(sat, level, cycles, hold);
}

/* Levels started by the same factor run highest first: level 2 has the
 * highest priority and level 0 the lowest (SCU manual, section 3.2). */
void scu_dma_trigger(saturn_t *sat, int factor)
{
    for (int level = 2; level >= 0; level--) {
        u32 *r = &sat->scu.reg[level * 8];
        if ((r[4] & 0x100) && (int)(r[5] & 7) == factor) {
            if (factor == SCU_DMA_DIRECT && !(r[4] & 1))
                continue;
            dma_run(sat, level);
        }
    }
}

/* ---- DSP ---------------------------------------------------------------- */

static inline s64 sext48(s64 v)
{
    return (s64)((u64)v << 16) >> 16;
}

/* Source operand for the X and Y buses; 4-7 also step the RAM pointer. */
static u32 dsp_src(scu_dsp_t *d, unsigned n, bool inc[4])
{
    u32 v = d->md[n & 3][d->ct[n & 3] & 0x3F];
    if (n & 4)
        inc[n & 3] = true;
    return v;
}

static void dsp_dest(scu_dsp_t *d, unsigned n, u32 v, bool inc[4])
{
    switch (n) {
    case 0: case 1: case 2: case 3:
        d->md[n][d->ct[n] & 0x3F] = v;
        inc[n] = true;
        break;
    case 4:  d->rx = (s32)v; break;
    case 5:  d->p = (s64)(s32)v; break;
    case 6:  d->ra0 = v; break;
    case 7:  d->wa0 = v; break;
    case 10: d->lop = (u16)(v & 0xFFF); break;
    case 11: d->top = (u8)v; break;
    case 12: case 13: case 14: case 15:
        d->ct[n & 3] = (u8)(v & 0x3F);
        inc[n & 3] = false;
        break;
    }
}

static bool dsp_cond(const scu_dsp_t *d, unsigned cond)
{
    bool flag = false;
    if (cond & 1) flag |= d->z;
    if (cond & 2) flag |= d->s;
    if (cond & 4) flag |= d->c;
    if (cond & 8) flag |= d->t0;
    return (cond & 0x20) ? flag : !flag;
}

static void dsp_flags32(scu_dsp_t *d, u32 r)
{
    d->z = r == 0;
    d->s = (r >> 31) & 1;
}

static void dsp_operation(scu_dsp_t *d, u32 op, bool inc[4])
{
    u32 acl = (u32)d->ac, pl = (u32)d->p, r;
    s64 mul = sext48((s64)d->rx * (s64)d->ry); /* the operands as they were before this instruction */

    d->alu = d->ac;
    switch ((op >> 26) & 0xF) {
    case 0x1: r = acl & pl; dsp_flags32(d, r); d->c = false; d->alu = (d->ac & ~0xFFFFFFFFll) | r; break;
    case 0x2: r = acl | pl; dsp_flags32(d, r); d->c = false; d->alu = (d->ac & ~0xFFFFFFFFll) | r; break;
    case 0x3: r = acl ^ pl; dsp_flags32(d, r); d->c = false; d->alu = (d->ac & ~0xFFFFFFFFll) | r; break;
    case 0x4: /* ADD */
        r = acl + pl;
        dsp_flags32(d, r);
        d->c = r < acl;
        d->v |= ((~(acl ^ pl) & (acl ^ r)) >> 31) & 1;
        d->alu = (d->ac & ~0xFFFFFFFFll) | r;
        break;
    case 0x5: /* SUB */
        r = acl - pl;
        dsp_flags32(d, r);
        d->c = acl < pl;
        d->v |= (((acl ^ pl) & (acl ^ r)) >> 31) & 1;
        d->alu = (d->ac & ~0xFFFFFFFFll) | r;
        break;
    case 0x6: { /* AD2: full 48-bit add */
        u64 a = (u64)d->ac & 0xFFFFFFFFFFFFull, b = (u64)d->p & 0xFFFFFFFFFFFFull, sum = a + b;
        d->c = (sum >> 48) & 1;
        d->v |= ((~(a ^ b) & (a ^ sum)) >> 47) & 1;
        d->alu = sext48((s64)sum);
        d->z = (sum & 0xFFFFFFFFFFFFull) == 0;
        d->s = (sum >> 47) & 1;
        break;
    }
    case 0x8: d->c = acl & 1; r = (acl & 0x80000000u) | (acl >> 1); dsp_flags32(d, r); d->alu = (d->ac & ~0xFFFFFFFFll) | r; break;
    case 0x9: d->c = acl & 1; r = (acl << 31) | (acl >> 1);         dsp_flags32(d, r); d->alu = (d->ac & ~0xFFFFFFFFll) | r; break;
    case 0xA: d->c = acl >> 31; r = acl << 1;                       dsp_flags32(d, r); d->alu = (d->ac & ~0xFFFFFFFFll) | r; break;
    case 0xB: d->c = acl >> 31; r = (acl << 1) | (acl >> 31);       dsp_flags32(d, r); d->alu = (d->ac & ~0xFFFFFFFFll) | r; break;
    case 0xF: r = (acl << 8) | (acl >> 24); d->c = r & 1;           dsp_flags32(d, r); d->alu = (d->ac & ~0xFFFFFFFFll) | r; break;
    default: break;
    }

    /* X bus */
    if (op & 0x02000000)
        d->rx = (s32)dsp_src(d, (op >> 20) & 7, inc);
    switch ((op >> 23) & 3) {
    case 2: d->p = mul; break;
    case 3: d->p = (s64)(s32)dsp_src(d, (op >> 20) & 7, inc); break;
    }

    /* Y bus */
    if (op & 0x00080000)
        d->ry = (s32)dsp_src(d, (op >> 14) & 7, inc);
    switch ((op >> 17) & 3) {
    case 1: d->ac = 0; break;
    case 2: d->ac = d->alu; break;
    case 3: d->ac = (s64)(s32)dsp_src(d, (op >> 14) & 7, inc); break;
    }

    /* D1 bus */
    switch ((op >> 12) & 3) {
    case 1:
        dsp_dest(d, (op >> 8) & 0xF, (u32)(s32)(s8)op, inc);
        break;
    case 3: {
        unsigned src = op & 0xF;
        u32 v;
        if (src < 8)        v = dsp_src(d, src, inc);
        else if (src == 9)  v = (u32)d->alu;
        else if (src == 10) v = (u32)((u64)d->alu >> 16);
        else                v = 0;
        dsp_dest(d, (op >> 8) & 0xF, v, inc);
        break;
    }
    }
}

/* DMA between the external bus and the DSP memories. Address stepping here
 * is the common case only (four bytes per word). */
static void dsp_dma(saturn_t *sat, u32 op)
{
    scu_dsp_t *d = &sat->scu.dsp;
    bool inc[4] = { false, false, false, false };
    u32 count = (op & 0x2000) ? dsp_src(d, op & 7, inc) & 0xFF : op & 0xFF;
    unsigned sel = (op >> 8) & 7, add = (op >> 15) & 7;
    bool hold = (op & 0x4000) != 0;

    for (int i = 0; i < 4; i++)
        if (inc[i]) d->ct[i] = (d->ct[i] + 1) & 0x3F;
    if (count == 0)
        count = 0x100;

    if (!(op & 0x1000)) { /* external bus -> DSP */
        u32 addr = d->ra0 << 2;
        for (u32 i = 0; i < count; i++) {
            u32 v = saturn_read(sat, addr & 0x07FFFFFF, 4);
            if (sel < 4) {
                d->md[sel][d->ct[sel] & 0x3F] = v;
                d->ct[sel] = (d->ct[sel] + 1) & 0x3F;
            } else if (sel == 4) {
                d->program[(u8)i] = v;
            }
            if (add) addr += 4;
        }
        if (!hold) d->ra0 = addr >> 2;
    } else if (sel < 4) { /* DSP -> external bus */
        u32 addr = d->wa0 << 2;
        u32 step = add ? (1u << add) : 0;
        for (u32 i = 0; i < count; i++) {
            saturn_write(sat, addr & 0x07FFFFFF, d->md[sel][d->ct[sel] & 0x3F], 4);
            d->ct[sel] = (d->ct[sel] + 1) & 0x3F;
            addr += step < 4 && step ? 4 : step;
        }
        if (!hold) d->wa0 = addr >> 2;
    }
    d->t0 = false;
}

static void dsp_step(saturn_t *sat)
{
    scu_dsp_t *d = &sat->scu.dsp;
    u32 op = d->program[d->pc];
    bool inc[4] = { false, false, false, false };
    u8 here = d->pc;

    d->pc++;
    switch (op >> 30) {
    case 0:
        dsp_operation(d, op, inc);
        break;
    case 2: { /* MVI */
        unsigned dest = (op >> 26) & 0xF;
        u32 imm;
        if (op & 0x02000000) {
            if (!dsp_cond(d, (op >> 19) & 0x3F))
                break;
            imm = (u32)((s32)(op << 13) >> 13);
        } else {
            imm = (u32)((s32)(op << 7) >> 7);
        }
        if (dest == 12) { /* MVI to PC: subroutine call */
            d->top = d->pc;
            d->jump = (int)(imm & 0xFF);
            d->jump_armed = false;
        } else {
            dsp_dest(d, dest, imm, inc);
        }
        break;
    }
    case 3:
        switch ((op >> 28) & 3) {
        case 0: /* DMA */
            dsp_dma(sat, op);
            break;
        case 1: /* JMP */
            if (!(op & 0x02000000) || dsp_cond(d, (op >> 19) & 0x3F)) {
                d->jump = (int)(op & 0xFF);
                d->jump_armed = false;
            }
            break;
        case 2: /* LPS repeats the next instruction, BTM loops back to TOP */
            if (d->lop) {
                d->jump = (op & 0x08000000) ? here : d->top;
                d->jump_armed = false;
                d->lop--;
            }
            break;
        case 3: /* END / ENDI */
            d->ex = false;
            d->e = true;
            if (op & 0x08000000)
                scu_raise(sat, SCU_INT_DSP_END);
            break;
        }
        break;
    default:
        break;
    }

    for (int i = 0; i < 4; i++)
        if (inc[i]) d->ct[i] = (d->ct[i] + 1) & 0x3F;

    /* jumps take effect after the instruction that follows them */
    if (d->jump >= 0) {
        if (d->jump_armed) {
            d->pc = (u8)d->jump;
            d->jump = -1;
        } else {
            d->jump_armed = true;
        }
    }
}

void scu_dsp_run(saturn_t *sat, int instructions)
{
    scu_dsp_t *d = &sat->scu.dsp;
    while (d->ex && instructions-- > 0)
        dsp_step(sat);
}

/* ---- registers --------------------------------------------------------- */

static u32 reg_read(saturn_t *sat, unsigned idx)
{
    scu_t *s = &sat->scu;
    switch (idx) {
    case REG_PPAF: {
        scu_dsp_t *d = &s->dsp;
        u32 v = ((u32)d->t0 << 23) | ((u32)d->s << 22) | ((u32)d->z << 21) | ((u32)d->c << 20) |
                ((u32)d->v << 19) | ((u32)d->e << 18) | ((u32)d->ex << 16) | d->pc;
        d->v = d->e = false; /* cleared by reading */
        return v;
    }
    case REG_PDD: {
        scu_dsp_t *d = &s->dsp;
        u32 v = d->md[d->data_addr >> 6][d->data_addr & 0x3F];
        d->data_addr++;
        return v;
    }
    case REG_IMS: return s->ims;
    case REG_IST: return s->ist;
    case REG_VER: return 4;
    default:      return idx < 0x34 ? s->reg[idx] : 0;
    }
}

u32 scu_read(saturn_t *sat, u32 addr, unsigned size)
{
    u32 v = reg_read(sat, (addr & 0xFC) >> 2);
    if (size == 4)
        return v;
    return (v >> (8 * (4 - size - (addr & 3)))) & (size == 2 ? 0xFFFFu : 0xFFu);
}

void scu_write(saturn_t *sat, u32 addr, u32 value, unsigned size)
{
    scu_t *s = &sat->scu;
    unsigned idx = (addr & 0xFC) >> 2;

    if (size != 4) {
        unsigned shift = 8 * (4 - size - (addr & 3));
        u32 mask = (size == 2 ? 0xFFFFu : 0xFFu) << shift;
        value = (reg_read(sat, idx) & ~mask) | ((value << shift) & mask);
    }

    switch (idx) {
    case REG_PPAF:
        if (value & 0x8000)
            s->dsp.pc = (u8)value;
        s->dsp.ex = (value & 0x10000) != 0;
        if (s->dsp.ex) {
            s->dsp.jump = -1;
            s->dsp.e = false;
        }
        if (value & 0x20000) { /* single step */
            s->dsp.ex = true;
            scu_dsp_run(sat, 1);
            s->dsp.ex = false;
        }
        break;
    case REG_PPD:
        s->dsp.program[s->dsp.pc++] = value;
        break;
    case REG_PDA:
        s->dsp.data_addr = (u8)value;
        break;
    case REG_PDD:
        s->dsp.md[s->dsp.data_addr >> 6][s->dsp.data_addr & 0x3F] = value;
        s->dsp.data_addr++;
        break;
    case REG_IMS:
        s->ims = value & 0xBFFF;
        update(sat);
        break;
    case REG_IST: /* software can only clear status bits */
        s->ist &= value;
        update(sat);
        break;
    default:
        if (idx < 0x34)
            s->reg[idx] = value;
        if (idx == REG_D0EN || idx == REG_D0EN + 8 || idx == REG_D0EN + 16)
            scu_dma_trigger(sat, SCU_DMA_DIRECT);
        if (idx == REG_AIACK)
            update(sat);
        break;
    }
}

void scu_reset(saturn_t *sat)
{
    scu_t *s = &sat->scu;
    memset(s, 0, sizeof *s);
    s->ims = 0xBFFF;
    s->irq_bit = -1;
    s->dsp.jump = -1;
    sh2_set_irl(&sat->master, 0, 0);
    sh2_set_irl(&sat->slave, 0, 0);
}
