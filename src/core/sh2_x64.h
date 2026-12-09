/* SH-2 to x86-64 block translator. Part of sh2.c, included by it alone.
 *
 * A block is a run of instructions starting at some address, turned into
 * host code that does to the CPU state exactly what the interpreter would
 * do, one instruction after the other, and that leaves at the same points
 * the interpreter's loop would stop at:
 *
 * - The cycles a turn may still spend are kept in a host register and
 *   counted down after every instruction; the block is left as soon as
 *   they run out. The budget also ends where the free running timer has
 *   its next count, so that count happens at the same instruction.
 * - Memory the CPU reaches by itself is read and written in line. Any
 *   other access goes through a helper that first brings the cycle count
 *   up to date, since devices may look at it, and afterwards cuts the
 *   budget short if an interrupt may have come up.
 * - An instruction without a translation of its own is carried out by the
 *   interpreter's own code, called from the block.
 *
 * The guest registers stay in the CPU structure; host registers hold them
 * only inside one instruction.
 *
 * Host registers: rbx = the CPU, r15d = cycles left, r14d = jump target
 * kept across a delay slot. System V calling convention. */

#include <stddef.h>

#define JIT_CODE_BYTES   (16u << 20)
#define JIT_BLOCK_OPS    31          /* instructions in a block, at most */
#define JIT_TABLE        (1u << 20)  /* one entry per instruction address in a megabyte, twice */
#define JIT_ROOM         16384       /* free code space asked for before a block is started */
#define JIT_LOOPS        1024
#define JIT_LOOP_TRIES   4

typedef struct {
    u32 pc;
    u32 len;                         /* bytes of guest code translated, 0 = empty entry */
    u32 code;                        /* where its host code is, from the start of the code memory; */
} jit_block_t;                       /* a copy of the guest code comes right before it */

struct sh2_jit {
    hal_exec_t *mem;
    u8         *wbase;               /* where the code is written */
    const u8   *xbase;               /* where the same code is run from */
    size_t      used;
    jit_block_t table[JIT_TABLE];
    /* Loop tops that kept not being wait loops: they are no longer
     * watched, so that their turns run translated from the start. */
    struct { u32 pc; u8 tries; } loops[JIT_LOOPS];
};

sh2_jit_t *sh2_jit_create(void)
{
    sh2_jit_t *j = calloc(1, sizeof *j);
    void *w, *x;

    if (!j)
        return NULL;
    j->mem = hal_exec_alloc(JIT_CODE_BYTES, &w, &x);
    if (!j->mem) {
        free(j);
        return NULL;
    }
    j->wbase = w;
    j->xbase = x;
    return j;
}

void sh2_jit_destroy(sh2_jit_t *j)
{
    if (!j)
        return;
    hal_exec_free(j->mem);
    free(j);
}

/* ---- what the blocks call ---------------------------------------------- */

/* Cycles a block may spend from here: up to the end of the turn and up to
 * the next count of the timer. */
static int jit_budget(const sh2_t *s)
{
    s64 left = (s64)(s->run_until - s->cycles);

    if (s->run_until <= s->cycles)
        return 0;
    if (left > (1 << 30))
        left = 1 << 30;
    if (s->frt_div) {
        s64 f = (s64)s->frt_div - (s64)s->frt_acc;
        if (f < left)
            left = f < 0 ? 0 : f;
    }
    return (int)left;
}

/* Brings the cycle count and the timer up to the last finished instruction. */
static void jit_commit(sh2_t *s)
{
    u32 used = (u32)(s->jit_start - s->jit_left);

    s->cycles += used;
    if (s->frt_div)
        s->frt_acc += used;
    s->jit_start = s->jit_left;
}

/* After anything that may have changed what is due: a new budget, or none
 * when the block has to be left after this instruction. */
static void jit_resume(sh2_t *s, bool leave)
{
    s->jit_left = s->jit_start = leave || s->irq_stale || s->nmi_pending ? 0 : jit_budget(s);
}

static u32 jit_read(sh2_t *s, u32 addr, u32 size)
{
    jit_commit(s);
    u32 v = sh2_mem_read(s, addr, size);
    jit_resume(s, false);
    return v;
}

static void jit_write(sh2_t *s, u32 addr, u32 value, u32 size)
{
    jit_commit(s);
    sh2_mem_write(s, addr, value, size);
    jit_resume(s, false);
}

/* One instruction done by the interpreter. pc2 is the address after it. */
static void jit_interp(sh2_t *s, u32 op, u32 pc2)
{
    u32 mask = s->sr & 0xF0;

    jit_commit(s);
    s->pc = pc2;
    int cyc = exec(s, (u16)op);
    if (cyc == 0) { /* general illegal instruction */
        exception(s, 4, pc2 - 2);
        cyc = 8;
    }
    bool gone = s->pc != pc2;
    if (gone)
        s->jit_from = pc2 - 2;
    jit_resume(s, gone || s->sleeping || (s->sr & 0xF0) != mask);
    s->jit_left -= cyc;
}

/* The arithmetic of MAC.L and MAC.W, once both operands were read. */
static void jit_macl(sh2_t *s, u32 x, u32 y)
{
    s64 a = (s32)x, b = (s32)y;
    s64 mac = (s64)((((u64)s->mach << 32) | s->macl) + (u64)(a * b));

    if (s->sr & SR_S) { /* 48-bit saturation */
        if (mac > 0x00007FFFFFFFFFFFll)  mac = 0x00007FFFFFFFFFFFll;
        if (mac < -0x0000800000000000ll) mac = -0x0000800000000000ll;
    }
    s->mach = (u32)((u64)mac >> 32);
    s->macl = (u32)mac;
}

static void jit_macw(sh2_t *s, u32 x, u32 y)
{
    s64 mul = (s64)(s32)x * (s32)y;

    if (s->sr & SR_S) { /* 32-bit saturation, overflow noted in MACH bit 0 */
        s64 r = (s64)(s32)s->macl + mul;
        if (r > INT32_MAX)      { s->mach |= 1; s->macl = 0x7FFFFFFFu; }
        else if (r < INT32_MIN) { s->mach |= 1; s->macl = 0x80000000u; }
        else                    s->macl = (u32)r;
    } else {
        u64 mac = (((u64)s->mach << 32) | s->macl) + (u64)mul;
        s->mach = (u32)(mac >> 32); s->macl = (u32)mac;
    }
}

static void jit_div1(sh2_t *s, u32 n, u32 m)
{
    div1(s, n, m);
}

static void jit_div0s(sh2_t *s, u32 n, u32 m)
{
    u32 q = s->r[n] >> 31, mm = s->r[m] >> 31;

    s->sr = (s->sr & ~(SR_Q | SR_M | SR_T)) | (q ? SR_Q : 0) | (mm ? SR_M : 0) | (q ^ mm);
}

/* ---- emitter ----------------------------------------------------------- */

typedef struct {
    u8  *p;                          /* write position */
    struct { u8 *at; u32 pc; bool set_pc; int done; } stub[2 * JIT_BLOCK_OPS + 4];
    int  nstubs;
} em_t;

#define OFF(f)   ((u32)offsetof(sh2_t, f))
#define R_(n)    (OFF(r) + 4u * (n))

static inline void e8(em_t *e, unsigned b)  { *e->p++ = (u8)b; }
static inline void e32(em_t *e, u32 v)      { memcpy(e->p, &v, 4); e->p += 4; }
static inline void e64(em_t *e, u64 v)      { memcpy(e->p, &v, 8); e->p += 8; }

/* [rbx + off] as the memory operand, reg in the other field */
static inline void modrm(em_t *e, unsigned reg, u32 off) { e8(e, 0x83 | (reg << 3)); e32(e, off); }

enum { EAX = 0, ECX = 1, EDX = 2, ESI = 6, EDI = 7 };

static void ld(em_t *e, unsigned reg, u32 off)       { e8(e, 0x8B); modrm(e, reg, off); }
static void st(em_t *e, u32 off, unsigned reg)       { e8(e, 0x89); modrm(e, reg, off); }
static void mov_mi(em_t *e, u32 off, u32 imm)        { e8(e, 0xC7); modrm(e, 0, off); e32(e, imm); }
/* add 0, or 1, and 4, sub 5, xor 6, cmp 7 */
static void alu_mi(em_t *e, unsigned ext, u32 off, u32 imm) { e8(e, 0x81); modrm(e, ext, off); e32(e, imm); }
static void alu_mr(em_t *e, unsigned ext, u32 off, unsigned reg) { e8(e, 0x01 | (ext << 3)); modrm(e, reg, off); }
static void alu_rm(em_t *e, unsigned ext, unsigned reg, u32 off) { e8(e, 0x03 | (ext << 3)); modrm(e, reg, off); }
static void ld_r14(em_t *e, u32 off)                 { e8(e, 0x44); e8(e, 0x8B); modrm(e, 6, off); }
static void st_r14(em_t *e, u32 off)                 { e8(e, 0x44); e8(e, 0x89); modrm(e, 6, off); }
static void ld_left(em_t *e)                         { e8(e, 0x44); e8(e, 0x8B); modrm(e, 7, OFF(jit_left)); }
static void st_left(em_t *e)                         { e8(e, 0x44); e8(e, 0x89); modrm(e, 7, OFF(jit_left)); }

static void call(em_t *e, uintptr_t fn)
{
    e8(e, 0x48); e8(e, 0xB8); e64(e, (u64)fn);      /* mov rax, fn */
    e8(e, 0xFF); e8(e, 0xD0);                             /* call rax */
}

/* T = host condition; cc is the second byte of the matching SETcc */
enum { CC_B = 0x92, CC_AE = 0x93, CC_E = 0x94, CC_A = 0x97, CC_GE = 0x9D, CC_G = 0x9F };

static void set_t_cc(em_t *e, unsigned cc)
{
    e8(e, 0x0F); e8(e, cc); e8(e, 0xC2);       /* setcc dl */
    ld(e, EAX, OFF(sr));
    e8(e, 0x83); e8(e, 0xE0); e8(e, 0xFE);     /* and eax, ~1 */
    e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xD2);     /* movzx edx, dl */
    e8(e, 0x09); e8(e, 0xD0);                  /* or eax, edx */
    st(e, OFF(sr), EAX);
}

static void leave(em_t *e)
{
    st_left(e);
    e8(e, 0x41); e8(e, 0x5E);  /* pop r14 */
    e8(e, 0x41); e8(e, 0x5F);  /* pop r15 */
    e8(e, 0x5B);               /* pop rbx */
    e8(e, 0xC3);               /* ret */
}

static void add_executed(em_t *e, int n)
{
    e8(e, 0x48); e8(e, 0x83); modrm(e, 0, OFF(executed)); e8(e, (unsigned)n);
}

/* Leaves the block if the cycles ran out. The code that does it comes
 * after the block; set_pc tells whether the CPU's PC still has to be given
 * the address of the next instruction. */
static void leave_if_spent(em_t *e, u32 next_pc, bool set_pc, int done)
{
    e8(e, 0x0F); e8(e, 0x8E);  /* jle rel32 */
    e->stub[e->nstubs].at = e->p;
    e->stub[e->nstubs].pc = next_pc;
    e->stub[e->nstubs].set_pc = set_pc;
    e->stub[e->nstubs].done = done;
    e->nstubs++;
    e32(e, 0);
}

static void spend(em_t *e, int cyc)
{
    e8(e, 0x41); e8(e, 0x83); e8(e, 0xEF); e8(e, (unsigned)cyc); /* sub r15d, cyc */
}

/* eax = address; leaves the value in eax, sign extended. */
static void mem_read(em_t *e, unsigned size)
{
    u8 *slow1, *slow2, *done;

    e8(e, 0x89); e8(e, 0xC1);                              /* mov ecx, eax */
    e8(e, 0xC1); e8(e, 0xE9); e8(e, 19);                   /* shr ecx, 19 */
    e8(e, 0x81); e8(e, 0xF9); e32(e, 0x800);               /* cmp ecx, 0x800 */
    e8(e, 0x73); slow1 = e->p; e8(e, 0);                   /* jae slow */
    e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xC9);                 /* movzx ecx, cl */
    e8(e, 0x48); e8(e, 0x8B); e8(e, 0x94); e8(e, 0xCB); e32(e, OFF(bus.rpage)); /* mov rdx, [rbx+rcx*8+rpage] */
    e8(e, 0x48); e8(e, 0x85); e8(e, 0xD2);                 /* test rdx, rdx */
    e8(e, 0x74); slow2 = e->p; e8(e, 0);                   /* jz slow */
    e8(e, 0x25); e32(e, 0x7FFFFu & ~(size - 1));           /* and eax, offset in the page */
    if (size == 1) {
        e8(e, 0x0F); e8(e, 0xBE); e8(e, 0x04); e8(e, 0x02);                 /* movsx eax, byte [rdx+rax] */
    } else if (size == 2) {
        e8(e, 0x66); e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF0); e8(e, 0x04); e8(e, 0x02); /* movbe ax, [rdx+rax] */
        e8(e, 0x98);                                                        /* cwde */
    } else {
        e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF0); e8(e, 0x04); e8(e, 0x02);    /* movbe eax, [rdx+rax] */
    }
    e8(e, 0xEB); done = e->p; e8(e, 0);                    /* jmp done */

    *slow1 = (u8)(e->p - (slow1 + 1));
    *slow2 = (u8)(e->p - (slow2 + 1));
    st_left(e);
    e8(e, 0x89); e8(e, 0xC6);                              /* mov esi, eax */
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);                 /* mov rdi, rbx */
    e8(e, 0xBA); e32(e, size);                             /* mov edx, size */
    call(e, (uintptr_t)jit_read);
    ld_left(e);
    if (size == 1)      { e8(e, 0x0F); e8(e, 0xBE); e8(e, 0xC0); } /* movsx eax, al */
    else if (size == 2) e8(e, 0x98);                               /* cwde */
    *done = (u8)(e->p - (done + 1));
}

/* eax = address, edi = value */
static void mem_write(em_t *e, unsigned size)
{
    u8 *slow1, *slow2, *done;

    e8(e, 0x89); e8(e, 0xC1);
    e8(e, 0xC1); e8(e, 0xE9); e8(e, 19);
    e8(e, 0x81); e8(e, 0xF9); e32(e, 0x800);
    e8(e, 0x73); slow1 = e->p; e8(e, 0);
    e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xC9);
    e8(e, 0x48); e8(e, 0x8B); e8(e, 0x94); e8(e, 0xCB); e32(e, OFF(bus.wpage));
    e8(e, 0x48); e8(e, 0x85); e8(e, 0xD2);
    e8(e, 0x74); slow2 = e->p; e8(e, 0);
    e8(e, 0x25); e32(e, 0x7FFFFu & ~(size - 1));
    if (size == 1) {
        e8(e, 0x40); e8(e, 0x88); e8(e, 0x3C); e8(e, 0x02);                 /* mov [rdx+rax], dil */
    } else if (size == 2) {
        e8(e, 0x66); e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF1); e8(e, 0x3C); e8(e, 0x02); /* movbe [rdx+rax], di */
    } else {
        e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF1); e8(e, 0x3C); e8(e, 0x02);    /* movbe [rdx+rax], edi */
    }
    e8(e, 0xEB); done = e->p; e8(e, 0);

    *slow1 = (u8)(e->p - (slow1 + 1));
    *slow2 = (u8)(e->p - (slow2 + 1));
    st_left(e);
    e8(e, 0x89); e8(e, 0xFA);                              /* mov edx, edi */
    e8(e, 0x89); e8(e, 0xC6);                              /* mov esi, eax */
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);                 /* mov rdi, rbx */
    e8(e, 0xB9); e32(e, size);                             /* mov ecx, size */
    call(e, (uintptr_t)jit_write);
    ld_left(e);
    *done = (u8)(e->p - (done + 1));
}

/* fn(cpu, a, b) for work that is plain arithmetic on the CPU state */
static void call2(em_t *e, uintptr_t fn, u32 a, u32 b)
{
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);  /* mov rdi, rbx */
    e8(e, 0xBE); e32(e, a);                 /* mov esi, a */
    e8(e, 0xBA); e32(e, b);                 /* mov edx, b */
    call(e, fn);
}

/* MAC.L and MAC.W: two operands read through Rn and Rm, both moved on */
static void emit_mac(em_t *e, unsigned size, u32 rn, u32 rm)
{
    ld(e, EAX, rn);
    mem_read(e, size);
    st(e, OFF(jit_tmp), EAX);
    alu_mi(e, 0, rn, size);
    ld(e, EAX, rm);
    mem_read(e, size);
    alu_mi(e, 0, rm, size);
    e8(e, 0x89); e8(e, 0xC2);               /* mov edx, eax */
    ld(e, ESI, OFF(jit_tmp));
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);  /* mov rdi, rbx */
    call(e, size == 4 ? (uintptr_t)jit_macl : (uintptr_t)jit_macw);
}

/* CF = T, for the instructions that take the T bit in */
static void t_to_carry(em_t *e)
{
    e8(e, 0x0F); e8(e, 0xBA); modrm(e, 4, OFF(sr)); e8(e, 0); /* bt dword [sr], 0 */
}

static void add_eax(em_t *e, u32 imm)
{
    if (imm) { e8(e, 0x05); e32(e, imm); }
}

static void mov_eax(em_t *e, u32 imm)
{
    e8(e, 0xB8); e32(e, imm);
}

/* Translates one instruction that is not a branch. pc is its address.
 * Returns the cycles it takes, or 0 when it has no translation here (and
 * then nothing was emitted). */
static int emit_op(em_t *e, u16 op, u32 pc)
{
    const unsigned n = (op >> 8) & 0xF, m = (op >> 4) & 0xF;
    const u32 rn = R_(n), rm = R_(m), r0 = R_(0);
    static const u8 sizes[3] = { 1, 2, 4 };

    switch (op >> 12) {
    case 0x0:
        switch (op & 0xF) {
        case 0x2:
            if (m > 2) return 0;                                                   /* STC */
            ld(e, EAX, m == 0 ? OFF(sr) : m == 1 ? OFF(gbr) : OFF(vbr)); st(e, rn, EAX);
            return 1;
        case 0x4: case 0x5: case 0x6:                                              /* MOV Rm,@(R0,Rn) */
            ld(e, EAX, rn); alu_rm(e, 0, EAX, r0); ld(e, EDI, rm);
            mem_write(e, sizes[(op & 0xF) - 4]);
            return 1;
        case 0x7:                                                                  /* MUL.L */
            ld(e, EAX, rn); e8(e, 0x0F); e8(e, 0xAF); modrm(e, EAX, rm); st(e, OFF(macl), EAX);
            return 2;
        case 0x8:
            if (m == 0) { alu_mi(e, 4, OFF(sr), ~1u); return 1; }                  /* CLRT */
            if (m == 1) { alu_mi(e, 1, OFF(sr), 1); return 1; }                    /* SETT */
            if (m == 2) { mov_mi(e, OFF(mach), 0); mov_mi(e, OFF(macl), 0); return 1; } /* CLRMAC */
            return 0;
        case 0x9:
            if (m == 0) return 1;                                                  /* NOP */
            if (m == 1) { alu_mi(e, 4, OFF(sr), ~(u32)(SR_M | SR_Q | SR_T)); return 1; } /* DIV0U */
            if (m == 2) {                                                          /* MOVT */
                ld(e, EAX, OFF(sr)); e8(e, 0x83); e8(e, 0xE0); e8(e, 0x01); st(e, rn, EAX);
                return 1;
            }
            return 0;
        case 0xA:                                                                  /* STS */
            if (m > 2) return 0;
            ld(e, EAX, m == 0 ? OFF(mach) : m == 1 ? OFF(macl) : OFF(pr)); st(e, rn, EAX);
            return 1;
        case 0xC: case 0xD: case 0xE:                                              /* MOV @(R0,Rm),Rn */
            ld(e, EAX, rm); alu_rm(e, 0, EAX, r0);
            mem_read(e, sizes[(op & 0xF) - 0xC]);
            st(e, rn, EAX);
            return 1;
        case 0xF: emit_mac(e, 4, rn, rm); return 3;                                /* MAC.L */
        }
        return 0;

    case 0x1:                                                                      /* MOV.L Rm,@(disp,Rn) */
        ld(e, EAX, rn); add_eax(e, (op & 0xF) * 4); ld(e, EDI, rm);
        mem_write(e, 4);
        return 1;

    case 0x2:
        switch (op & 0xF) {
        case 0x0: case 0x1: case 0x2:                                              /* MOV Rm,@Rn */
            ld(e, EAX, rn); ld(e, EDI, rm);
            mem_write(e, sizes[op & 0xF]);
            return 1;
        case 0x4: case 0x5: case 0x6:                                              /* MOV Rm,@-Rn */
            ld(e, EDI, rm); alu_mi(e, 5, rn, sizes[(op & 0xF) - 4]); ld(e, EAX, rn);
            mem_write(e, sizes[(op & 0xF) - 4]);
            return 1;
        case 0x7: call2(e, (uintptr_t)jit_div0s, n, m); return 1;                  /* DIV0S */
        case 0xD:                                                                  /* XTRCT */
            ld(e, EAX, rm); e8(e, 0xC1); e8(e, 0xE0); e8(e, 16);                   /* shl eax, 16 */
            ld(e, ECX, rn); e8(e, 0xC1); e8(e, 0xE9); e8(e, 16);                   /* shr ecx, 16 */
            e8(e, 0x09); e8(e, 0xC8); st(e, rn, EAX);                              /* or eax, ecx */
            return 1;
        case 0x8:                                                                  /* TST */
            ld(e, EAX, rn); e8(e, 0x85); modrm(e, EAX, rm); set_t_cc(e, CC_E);
            return 1;
        case 0x9: ld(e, EAX, rm); alu_mr(e, 4, rn, EAX); return 1;                 /* AND */
        case 0xA: ld(e, EAX, rm); alu_mr(e, 6, rn, EAX); return 1;                 /* XOR */
        case 0xB: ld(e, EAX, rm); alu_mr(e, 1, rn, EAX); return 1;                 /* OR */
        case 0xE: case 0xF:                                                        /* MULU.W, MULS.W */
            e8(e, 0x0F); e8(e, (op & 1) ? 0xBF : 0xB7); modrm(e, EAX, rn);         /* movzx/movsx eax, word */
            e8(e, 0x0F); e8(e, (op & 1) ? 0xBF : 0xB7); modrm(e, ECX, rm);
            e8(e, 0x0F); e8(e, 0xAF); e8(e, 0xC1);                                 /* imul eax, ecx */
            st(e, OFF(macl), EAX);
            return 2;
        }
        return 0;

    case 0x3: {
        unsigned cc = 0;
        switch (op & 0xF) {
        case 0x0: cc = CC_E;  break;
        case 0x2: cc = CC_AE; break;
        case 0x3: cc = CC_GE; break;
        case 0x6: cc = CC_A;  break;
        case 0x7: cc = CC_G;  break;
        case 0x4: call2(e, (uintptr_t)jit_div1, n, m); return 1;                   /* DIV1 */
        case 0x5: case 0xD:                                                        /* DMULU.L, DMULS.L */
            ld(e, EAX, rn); e8(e, 0xF7); modrm(e, (op & 8) ? 5 : 4, rm);           /* mul / imul dword [rm] */
            st(e, OFF(macl), EAX); st(e, OFF(mach), EDX);
            return 2;
        case 0xA:                                                                  /* SUBC */
            ld(e, EAX, rn); t_to_carry(e); e8(e, 0x1B); modrm(e, EAX, rm);         /* sbb eax, [rm] */
            st(e, rn, EAX); set_t_cc(e, CC_B);
            return 1;
        case 0xE:                                                                  /* ADDC */
            ld(e, EAX, rn); t_to_carry(e); e8(e, 0x13); modrm(e, EAX, rm);         /* adc eax, [rm] */
            st(e, rn, EAX); set_t_cc(e, CC_B);
            return 1;
        case 0x8: ld(e, EAX, rm); alu_mr(e, 5, rn, EAX); return 1;                 /* SUB */
        case 0xC: ld(e, EAX, rm); alu_mr(e, 0, rn, EAX); return 1;                 /* ADD */
        default:  return 0;
        }
        ld(e, EAX, rn); alu_rm(e, 7, EAX, rm); set_t_cc(e, cc);                    /* CMP/xx */
        return 1;
    }

    case 0x4:
        switch (op & 0xFF) {
        case 0x00: case 0x20: e8(e, 0xD1); modrm(e, 4, rn); set_t_cc(e, CC_B); return 1; /* SHLL, SHAL */
        case 0x01: e8(e, 0xD1); modrm(e, 5, rn); set_t_cc(e, CC_B); return 1;            /* SHLR */
        case 0x21: e8(e, 0xD1); modrm(e, 7, rn); set_t_cc(e, CC_B); return 1;            /* SHAR */
        case 0x04: e8(e, 0xD1); modrm(e, 0, rn); set_t_cc(e, CC_B); return 1;            /* ROTL */
        case 0x05: e8(e, 0xD1); modrm(e, 1, rn); set_t_cc(e, CC_B); return 1;            /* ROTR */
        case 0x24: t_to_carry(e); e8(e, 0xD1); modrm(e, 2, rn); set_t_cc(e, CC_B); return 1; /* ROTCL */
        case 0x25: t_to_carry(e); e8(e, 0xD1); modrm(e, 3, rn); set_t_cc(e, CC_B); return 1; /* ROTCR */
        case 0x10: alu_mi(e, 5, rn, 1); set_t_cc(e, CC_E); return 1;                     /* DT */
        case 0x11: alu_mi(e, 7, rn, 0); set_t_cc(e, CC_GE); return 1;                    /* CMP/PZ */
        case 0x15: alu_mi(e, 7, rn, 0); set_t_cc(e, CC_G); return 1;                     /* CMP/PL */
        case 0x08: e8(e, 0xC1); modrm(e, 4, rn); e8(e, 2);  return 1;                    /* SHLL2 */
        case 0x18: e8(e, 0xC1); modrm(e, 4, rn); e8(e, 8);  return 1;
        case 0x28: e8(e, 0xC1); modrm(e, 4, rn); e8(e, 16); return 1;
        case 0x09: e8(e, 0xC1); modrm(e, 5, rn); e8(e, 2);  return 1;                    /* SHLR2 */
        case 0x19: e8(e, 0xC1); modrm(e, 5, rn); e8(e, 8);  return 1;
        case 0x29: e8(e, 0xC1); modrm(e, 5, rn); e8(e, 16); return 1;
        case 0x0A: ld(e, EAX, rn); st(e, OFF(mach), EAX); return 1;                      /* LDS */
        case 0x1A: ld(e, EAX, rn); st(e, OFF(macl), EAX); return 1;
        case 0x2A: ld(e, EAX, rn); st(e, OFF(pr), EAX);   return 1;
        case 0x1E: ld(e, EAX, rn); st(e, OFF(gbr), EAX);  return 1;                      /* LDC GBR */
        case 0x02: case 0x12: case 0x22:                                                 /* STS.L x,@-Rn */
            alu_mi(e, 5, rn, 4); ld(e, EAX, rn);
            ld(e, EDI, (op & 0xF0) == 0x00 ? OFF(mach) : (op & 0xF0) == 0x10 ? OFF(macl) : OFF(pr));
            mem_write(e, 4);
            return 1;
        case 0x06: case 0x16: case 0x26:                                                 /* LDS.L @Rn+,x */
            ld(e, EAX, rn);
            mem_read(e, 4);
            st(e, (op & 0xF0) == 0x00 ? OFF(mach) : (op & 0xF0) == 0x10 ? OFF(macl) : OFF(pr), EAX);
            alu_mi(e, 0, rn, 4);
            return 1;
        }
        if ((op & 0xF) == 0xF) { emit_mac(e, 2, rn, rm); return 3; }               /* MAC.W */
        return 0;

    case 0x5:                                                                      /* MOV.L @(disp,Rm),Rn */
        ld(e, EAX, rm); add_eax(e, (op & 0xF) * 4);
        mem_read(e, 4);
        st(e, rn, EAX);
        return 1;

    case 0x6:
        switch (op & 0xF) {
        case 0x0: case 0x1: case 0x2:                                              /* MOV @Rm,Rn */
            ld(e, EAX, rm);
            mem_read(e, sizes[op & 0xF]);
            st(e, rn, EAX);
            return 1;
        case 0x3: ld(e, EAX, rm); st(e, rn, EAX); return 1;                        /* MOV Rm,Rn */
        case 0x4: case 0x5: case 0x6:                                              /* MOV @Rm+,Rn */
            ld(e, EAX, rm);
            mem_read(e, sizes[(op & 0xF) - 4]);
            if (n != m)
                alu_mi(e, 0, rm, sizes[(op & 0xF) - 4]);
            st(e, rn, EAX);
            return 1;
        case 0x7: ld(e, EAX, rm); e8(e, 0xF7); e8(e, 0xD0); st(e, rn, EAX); return 1;            /* NOT */
        case 0x8: ld(e, EAX, rm); e8(e, 0x86); e8(e, 0xC4); st(e, rn, EAX); return 1;            /* SWAP.B: xchg al, ah */
        case 0x9: ld(e, EAX, rm); e8(e, 0xC1); e8(e, 0xC0); e8(e, 16); st(e, rn, EAX); return 1; /* SWAP.W */
        case 0xB: ld(e, EAX, rm); e8(e, 0xF7); e8(e, 0xD8); st(e, rn, EAX); return 1;            /* NEG */
        case 0xC: e8(e, 0x0F); e8(e, 0xB6); modrm(e, EAX, rm); st(e, rn, EAX); return 1;         /* EXTU.B */
        case 0xD: e8(e, 0x0F); e8(e, 0xB7); modrm(e, EAX, rm); st(e, rn, EAX); return 1;         /* EXTU.W */
        case 0xE: e8(e, 0x0F); e8(e, 0xBE); modrm(e, EAX, rm); st(e, rn, EAX); return 1;         /* EXTS.B */
        case 0xF: e8(e, 0x0F); e8(e, 0xBF); modrm(e, EAX, rm); st(e, rn, EAX); return 1;         /* EXTS.W */
        }
        return 0;

    case 0x7:                                                                      /* ADD #imm,Rn */
        alu_mi(e, 0, rn, (u32)(s8)op);
        return 1;

    case 0x8:
        switch (n) {
        case 0x0: case 0x1:                                                        /* MOV R0,@(disp,Rm) */
            ld(e, EAX, rm); add_eax(e, (op & 0xF) * (n + 1)); ld(e, EDI, r0);
            mem_write(e, n + 1);
            return 1;
        case 0x4: case 0x5:                                                        /* MOV @(disp,Rm),R0 */
            ld(e, EAX, rm); add_eax(e, (op & 0xF) * (n - 3));
            mem_read(e, n - 3);
            st(e, r0, EAX);
            return 1;
        case 0x8:                                                                  /* CMP/EQ #imm,R0 */
            alu_mi(e, 7, r0, (u32)(s8)op); set_t_cc(e, CC_E);
            return 1;
        }
        return 0;

    case 0x9:                                                                      /* MOV.W @(disp,PC),Rn */
        mov_eax(e, pc + 4 + (op & 0xFF) * 2);
        mem_read(e, 2);
        st(e, rn, EAX);
        return 1;

    case 0xC: {
        u32 imm = op & 0xFF;
        switch (n) {
        case 0x0: case 0x1: case 0x2:                                              /* MOV R0,@(disp,GBR) */
            ld(e, EAX, OFF(gbr)); add_eax(e, imm * sizes[n]); ld(e, EDI, r0);
            mem_write(e, sizes[n]);
            return 1;
        case 0x4: case 0x5: case 0x6:                                              /* MOV @(disp,GBR),R0 */
            ld(e, EAX, OFF(gbr)); add_eax(e, imm * sizes[n - 4]);
            mem_read(e, sizes[n - 4]);
            st(e, r0, EAX);
            return 1;
        case 0x7: mov_mi(e, r0, ((pc + 4) & ~3u) + imm * 4); return 1;             /* MOVA */
        case 0x8: e8(e, 0xF7); modrm(e, 0, r0); e32(e, imm); set_t_cc(e, CC_E); return 1; /* TST #imm,R0 */
        case 0x9: alu_mi(e, 4, r0, imm); return 1;                                 /* AND #imm,R0 */
        case 0xA: alu_mi(e, 6, r0, imm); return 1;                                 /* XOR #imm,R0 */
        case 0xB: alu_mi(e, 1, r0, imm); return 1;                                 /* OR #imm,R0 */
        }
        return 0;
    }

    case 0xD:                                                                      /* MOV.L @(disp,PC),Rn */
        mov_eax(e, ((pc + 4) & ~3u) + (op & 0xFF) * 4);
        mem_read(e, 4);
        st(e, rn, EAX);
        return 1;

    case 0xE:                                                                      /* MOV #imm,Rn */
        mov_mi(e, rn, (u32)(s8)op);
        return 1;
    }
    return 0;
}

/* The interpreter does this one. */
static void emit_interp(em_t *e, u16 op, u32 pc)
{
    st_left(e);
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);  /* mov rdi, rbx */
    e8(e, 0xBE); e32(e, op);                /* mov esi, op */
    e8(e, 0xBA); e32(e, pc + 2);            /* mov edx, pc + 2 */
    call(e, (uintptr_t)jit_interp);
    ld_left(e);
}

/* The end of a turn through a taken branch: target in r14d when reg. */
static void leave_taken(em_t *e, int cyc, bool reg, u32 target, u32 from, int done)
{
    spend(e, cyc);
    if (reg) st_r14(e, OFF(pc));
    else     mov_mi(e, OFF(pc), target);
    mov_mi(e, OFF(jit_from), from);
    add_executed(e, done);
    leave(e);
}

/* Translates the block that starts at pc into b. src points at its guest
 * code, room is how many bytes of it may be read. False when nothing could
 * be translated. */
static bool jit_translate(sh2_jit_t *j, jit_block_t *b, u32 pc, const u8 *src, u32 room)
{
    em_t em, *e = &em;
    u8 *copy = j->wbase + j->used, *start = copy + (JIT_BLOCK_OPS + 1) * 2;
    u32 at = pc, len = 0;
    int done = 0;
    bool open = true; /* the block still runs on into the next instruction */

    e->p = start;
    e->nstubs = 0;
    e8(e, 0x53);                             /* push rbx */
    e8(e, 0x41); e8(e, 0x57);                /* push r15 */
    e8(e, 0x41); e8(e, 0x56);                /* push r14 */
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xFB);   /* mov rbx, rdi */
    ld_left(e);

    while (open && done < JIT_BLOCK_OPS && len + 4 <= room) {
        u16 op = (u16)be_read(src + len, 2);
        u16 slot = (u16)be_read(src + len + 2, 2);
        unsigned hi = op >> 8;
        bool cond = hi == 0x89 || hi == 0x8B || hi == 0x8D || hi == 0x8F;
        bool delayed = hi == 0x8D || hi == 0x8F || (op >> 12) == 0xA || (op >> 12) == 0xB ||
                       (op & 0xF0FF) == 0x400B || (op & 0xF0FF) == 0x402B || op == 0x000B;
        int cyc;

        if (cond || delayed) {
            u8 *skip = NULL, *first = e->p;
            int slot_cyc = 0;
            bool reg = false;
            u32 target = 0;

            if (cond) {
                target = at + 4 + (u32)((s32)(s8)op * 2);
                e8(e, 0xF6); modrm(e, 0, OFF(sr)); e8(e, 1);      /* test byte [sr], 1 */
                e8(e, 0x0F); e8(e, (hi & 2) ? 0x85 : 0x84);       /* BF: jnz over, BT: jz over */
                skip = e->p; e32(e, 0);
            } else if ((op >> 12) >= 0xA) {                       /* BRA, BSR */
                target = at + 4 + (u32)(((s32)((op & 0xFFF) ^ 0x800) - 0x800) * 2);
            } else {                                              /* JMP, JSR, RTS */
                reg = true;
                ld_r14(e, op == 0x000B ? OFF(pr) : R_((op >> 8) & 0xF));
            }
            if ((op >> 12) == 0xB || (op & 0xF0FF) == 0x400B)     /* BSR, JSR */
                mov_mi(e, OFF(pr), at + 4);
            if (delayed) {
                slot_cyc = is_branch_op(slot) ? 0 : emit_op(e, slot, at + 2);
                if (!slot_cyc) {
                    /* a slot without a translation: the interpreter takes
                     * the whole branch, and the turn ends there */
                    e->p = first;
                    emit_interp(e, op, at);
                    add_executed(e, done + 1);
                    leave(e);
                    len += 4;
                    open = false;
                    break;
                }
            }
            leave_taken(e, (delayed ? 2 + slot_cyc : 3), reg, target, at, done + 1);
            if (!cond) {
                len += 4;
                open = false;
                break;
            }
            u32 rel = (u32)(e->p - (skip + 4));
            memcpy(skip, &rel, 4);
            cyc = 1;
            spend(e, cyc);
            leave_if_spent(e, at + 2, true, done + 1);
        } else if ((cyc = emit_op(e, op, at)) != 0) {
            spend(e, cyc);
            leave_if_spent(e, at + 2, true, done + 1);
        } else {
            emit_interp(e, op, at);
            e8(e, 0x45); e8(e, 0x85); e8(e, 0xFF);                /* test r15d, r15d */
            leave_if_spent(e, at + 2, false, done + 1);
        }
        at += 2;
        len += 2;
        done++;
    }
    if (done == 0 && open)
        return false;
    if (open) {
        mov_mi(e, OFF(pc), at);
        add_executed(e, done);
        leave(e);
    }
    for (int i = 0; i < e->nstubs; i++) {
        u32 rel = (u32)(e->p - (e->stub[i].at + 4));
        memcpy(e->stub[i].at, &rel, 4);
        if (e->stub[i].set_pc)
            mov_mi(e, OFF(pc), e->stub[i].pc);
        add_executed(e, e->stub[i].done);
        leave(e);
    }

    b->pc = pc;
    b->len = len;
    b->code = (u32)(start - j->wbase);
    memcpy(copy, src, len);
    j->used = (size_t)(e->p - j->wbase);
    return true;
}

/* The block for where the CPU is, translated now if need be. NULL when
 * that address cannot have one. */
static const jit_block_t *jit_block(sh2_t *s)
{
    sh2_jit_t *j = s->jit;
    u32 pc = s->pc;
    const u8 *page = pc < 0x40000000u && !(pc & 1) ? s->bus.rpage[(pc >> 19) & 0xFF] : NULL;

    if (!page)
        return NULL;
    const u8 *src = page + (pc & 0x7FFFF);
    /* high work RAM in one half of the table, everything else in the other */
    jit_block_t *b = &j->table[((pc >> 1) & 0x7FFFF) | ((pc >> 7) & 0x80000)];


    /* the guest code is compared every time: programs load and change
     * code through too many doors to watch them all */
    if (b->pc == pc && b->len && !memcmp(src, j->wbase + b->code - (JIT_BLOCK_OPS + 1) * 2, b->len))
        return b;
    if (j->used + JIT_ROOM > JIT_CODE_BYTES) { /* full: start over */
        memset(j->table, 0, sizeof j->table);
        j->used = 0;
    }
    b->len = 0;
    if (!jit_translate(j, b, pc, src, 0x80000 - (pc & 0x7FFFF)))
        return NULL;
    return b;
}
