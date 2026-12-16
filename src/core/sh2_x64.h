/* SH-2 to x86-64 block translator. Part of sh2.c, included by it alone.
 *
 * A block is a run of instructions starting at some address, turned into
 * host code that does to the CPU state exactly what the interpreter would
 * do, one instruction after the other, and that leaves at the same points
 * the interpreter's loop would stop at:
 *
 * - The cycles a turn may still spend are kept in a host register and
 *   counted down after every instruction; the block is left as soon as
 *   they run out. The budget also ends where the free running timer next
 *   wraps or matches, so that happens after the same instruction.
 * - Memory the CPU reaches by itself is read and written in line. Any
 *   other access goes through a helper that first brings the cycle count
 *   up to date, since devices may look at it, and afterwards cuts the
 *   budget short if an interrupt may have come up.
 * - An instruction without a translation of its own is carried out by the
 *   interpreter's own code, called from the block.
 *
 * - A block that ends at a known address goes straight into the block for
 *   that address while there are cycles left, without going back to the
 *   dispatcher. The dispatcher compares a block with the guest code before
 *   running it; the direct way in cannot afford that, so every write to
 *   work RAM, by a CPU or through the bus, bumps a counter of its 4K page,
 *   and the direct way in is only taken while the counter of the block's
 *   page is what it was when the block was last compared. A block never
 *   crosses a 4K page.
 *
 * The guest registers stay in the CPU structure; host registers hold them
 * only inside one instruction.
 *
 * Host registers: rbx = the CPU, r15d = cycles left, r14d = jump target
 * kept across a delay slot. System V calling convention. */

#include <stddef.h>

#define JIT_CODE_BYTES   (64u << 20)
#define JIT_BLOCK_OPS    31          /* instructions in a block, at most */
#define JIT_TABLE        (1u << 20)  /* one entry per instruction address in a megabyte, twice */
#define JIT_ROOM         16384       /* free code space asked for before a block is started */
#define JIT_LOOPS        1024
#define JIT_LOOP_TRIES   4

typedef struct {
    u32 pc;
    u32 len;                         /* bytes of guest code translated, 0 = empty entry */
    u32 code;                        /* where its host code is, from the start of the code memory */
    u32 gen;                         /* write count of its page when it was last compared with the guest code */
} jit_block_t;                       /* the translated code knows this layout */

/* In the code memory a block is: a copy of its guest code, the way in from
 * the dispatcher, the way in from another block, the body. Nothing there
 * is written again once the block is made, except the jumps to other
 * blocks when they are filled in: writing next to code that runs is very
 * slow on this kind of processor. */
#define JIT_COPY_BYTES   ((JIT_BLOCK_OPS + 1) * 2)
#define JIT_HEAD_BYTES   JIT_COPY_BYTES
#define JIT_LINK_ENTRY   20          /* from the dispatcher's way in to the other one */

struct sh2_jit {
    hal_exec_t *mem;
    u8         *wbase;               /* where the code is written */
    const u8   *xbase;               /* where the same code is run from */
    size_t      used;
    jit_block_t table[JIT_TABLE];
    /* Loop tops that kept not being wait loops: they are no longer
     * watched, so that their turns run translated from the start. */
    struct { u32 pc; u8 tries; } loops[JIT_LOOPS];
    /* Write counts: one per 4K page of each stretch of memory the CPUs
     * write by themselves, found through the same 512K pages as the
     * memory (mirrors share them). */
    u32        *genpage[256];
    u32         gens[16][128];  /* work RAM 4, cartridge RAM up to 8 */
    u32         gen_fixed;           /* for memory that is never written */
    /* Pieces of host code every block uses, made once at the start of
     * the code memory: the slow ways of reading and writing by size, the
     * way out, and the jump to an address held in a register. */
    u8         *t_read[3], *t_write[3], *t_leave, *t_jump;
    /* the same through the cache, which look a line up and go on to the
     * slow ways for anything else, and the fetch of a block's lines */
    u8         *t_cread[3], *t_cwrite[3], *t_fetch;
    bool        ready, no_links;
    u32         flushes;             /* times the code memory was emptied */
};

/* Finds out which stretches of memory there are, from the bus of a CPU. */
static void jit_setup(sh2_jit_t *j, const sh2_t *s)
{
    int n = 0;

    j->ready = true;
    for (int i = 0; i < 256; i++) {
        int k;
        if (!s->bus.wpage[i])
            continue;
        for (k = 0; k < i && s->bus.wpage[k] != s->bus.wpage[i]; k++)
            ;
        if (k < i)        j->genpage[i] = j->genpage[k];
        else if (n < 16)  j->genpage[i] = j->gens[n++];
        else { /* more than was planned for: share the last counters, compare every block */
            j->genpage[i] = j->gens[15];
            j->no_links = true;
        }
    }
}

static inline u32 *jit_gen(sh2_jit_t *j, u32 addr)
{
    u32 *g = j->genpage[(addr >> 19) & 0xFF];

    return g ? &g[(addr >> 12) & 0x7F] : &j->gen_fixed;
}

void sh2_jit_touch(sh2_jit_t *j, u32 addr)
{
    u32 *g = j->genpage[(addr >> 19) & 0xFF];

    if (g)
        g[(addr >> 12) & 0x7F]++;
}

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

void sh2_jit_flush(sh2_jit_t *j)
{
    memset(j->table, 0, sizeof j->table);
    j->used = 0;
    j->flushes++;
}

/* ---- what the blocks call ---------------------------------------------- */

/* Cycles until the free running timer does something other than count:
 * wrap around or match one of its compare registers. */
static s64 jit_timer_event(const sh2_t *s)
{
    u32 n = 0x10000u - s->frc;
    u32 a = (u16)(s->ocra - s->frc), b = (u16)(s->ocrb - s->frc);

    if (a && a < n) n = a;
    if (b && b < n) n = b;
    return (s64)(n - 1) * s->frt_div + ((s64)s->frt_div - (s64)s->frt_acc);
}

/* Cycles a block may spend from here: up to the end of the turn and up to
 * the next thing the timer does, so that it happens after the same
 * instruction as when every count is made in its time. */
static int jit_budget(const sh2_t *s)
{
    s64 left = (s64)(s->run_until - s->cycles);

    if (s->run_until <= s->cycles)
        return 0;
    if (left > (1 << 30))
        left = 1 << 30;
    if (s->frt_div) {
        s64 f = jit_timer_event(s);
        if (f < left)
            left = f < 0 ? 0 : f;
    }
    if (s->dmac_next != ~0ull) { /* up to the end of a DMAC transfer */
        s64 d = s->dmac_next > s->cycles ? (s64)(s->dmac_next - s->cycles) : 0;
        if (d < left)
            left = d;
    }
    if (s->wdt_div) { /* up to the watchdog's next wrap around */
        s64 w = (s64)(0xFF - s->io[IO_WTCNT]) * s->wdt_div + ((s64)s->wdt_div - (s64)s->wdt_acc);
        if (w < left)
            left = w < 0 ? 0 : w;
    }
    return (int)left;
}

/* Brings the cycle count and the timer up to the last finished instruction. */
static void jit_commit(sh2_t *s)
{
    u32 used = (u32)(s->jit_start - s->jit_left);

    s->cycles += used;
    if (s->frt_div) {
        s->frt_acc += used;
        if (s->frt_acc >= s->frt_div)
            frt_count(s); /* plain counts, or the event the budget ended at */
    }
    wdt_tick(s, used);
    dmac_tick(s);
    s->jit_start = s->jit_left;
}

/* After anything that may have changed what is due: a new budget, or none
 * when the block has to be left after this instruction. */
static void jit_resume(sh2_t *s, bool leave)
{
    s->jit_left = s->jit_start = leave || s->irq_stale || s->nmi_pending ? 0 : jit_budget(s);
}

/* The cycles the last reads spent filling cache lines, out of the block's. */
static inline void jit_stall(sh2_t *s)
{
    s->jit_left -= (s32)s->fill_stall;
    s->fill_stall = 0;
}

static u32 jit_read(sh2_t *s, u32 addr, u32 size)
{
    /* plain memory in the cached area: no device looks at the time */
    if (addr < 0x20000000u && s->bus.rpage[(addr >> 19) & 0xFF]) {
        u32 v = sh2_mem_read(s, addr, size);
        jit_stall(s);
        return v;
    }
    jit_commit(s);
    u32 v = sh2_mem_read(s, addr, size);
    jit_resume(s, false);
    jit_stall(s);
    return v;
}

/* The lines of a block fetched at its start. */
static void jit_fetch_run(sh2_t *s, u32 pc, u32 len)
{
    cache_fetch_run(s, pc, len);
    jit_stall(s);
}

static void jit_write(sh2_t *s, u32 addr, u32 value, u32 size)
{
    if (addr < 0x20000000u && s->bus.wpage[(addr >> 19) & 0xFF]) {
        sh2_mem_write(s, addr, value, size);
        jit_stall(s);
        return;
    }
    jit_commit(s);
    sh2_mem_write(s, addr, value, size);
    jit_resume(s, false);
    jit_stall(s);
}

/* One instruction done by the interpreter. pc2 is the address after it. */
static void jit_interp(sh2_t *s, u32 op, u32 pc2)
{
    u32 mask = s->sr & 0xF0;

    jit_commit(s);
    s->pc = pc2;
    int cyc = exec(s, (u16)op);
    if (is_int_block_op((u16)op))
        s->int_block_pc = pc2;
    if (cyc == 0) { /* general illegal instruction */
        s->illegal++;
        s->illegal_pc = pc2 - 2;
        exception(s, 4, pc2 - 2);
        cyc = 8;
    }
    bool gone = s->pc != pc2;
    if (gone)
        s->jit_from = pc2 - 2;
    jit_resume(s, gone || s->sleeping || (s->sr & 0xF0) != mask);
    s->jit_left -= cyc + s->jit_fcost;
    jit_stall(s);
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
    sh2_jit_t *j;
    u8  *p;                          /* write position */
    struct { u8 *at; u32 pc; bool set_pc; int done; } stub[3 * JIT_BLOCK_OPS + 4];
    int  nstubs;
    bool wrote;                      /* the instruction just translated writes memory */
} em_t;

#define OFF(f)   ((u32)offsetof(sh2_t, f))
#define R_(n)    (OFF(r) + 4u * (n))

static inline void e8(em_t *e, unsigned b)  { *e->p++ = (u8)b; }
static inline void e32(em_t *e, u32 v)      { memcpy(e->p, &v, 4); e->p += 4; }
static inline void e64(em_t *e, u64 v)      { memcpy(e->p, &v, 8); e->p += 8; }

/* [rbx + off] as the memory operand, reg in the other field */
static inline void modrm(em_t *e, unsigned reg, u32 off)
{
    if (off < 128) { e8(e, 0x43 | (reg << 3)); e8(e, off); } /* the registers: one byte is enough */
    else           { e8(e, 0x83 | (reg << 3)); e32(e, off); }
}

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
    e8(e, 0x0F); e8(e, cc); e8(e, 0xC0);               /* setcc al */
    e8(e, 0x80); modrm(e, 4, OFF(sr)); e8(e, 0xFE);    /* and byte [sr], ~1 */
    e8(e, 0x08); modrm(e, EAX, OFF(sr));               /* or byte [sr], al */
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
static void leave_if(em_t *e, unsigned jcc, u32 next_pc, bool set_pc, int done)
{
    e8(e, 0x0F); e8(e, jcc);   /* jcc rel32 */
    e->stub[e->nstubs].at = e->p;
    e->stub[e->nstubs].pc = next_pc;
    e->stub[e->nstubs].set_pc = set_pc;
    e->stub[e->nstubs].done = done;
    e->nstubs++;
    e32(e, 0);
}

static void leave_if_spent(em_t *e, u32 next_pc, bool set_pc, int done)
{
    leave_if(e, 0x8E, next_pc, set_pc, done); /* jle */
}

/* The cycles of an instruction, and fetching it past the cache when the
 * block runs from there. */
static void spend(em_t *e, int cyc)
{
    e8(e, 0x41); e8(e, 0x83); e8(e, 0xEF); e8(e, (unsigned)cyc); /* sub r15d, cyc */
    e8(e, 0x44); e8(e, 0x2B); modrm(e, 7, OFF(jit_fcost));       /* sub r15d, [jit_fcost] */
}

static void call_rel(em_t *e, const u8 *to)
{
    e8(e, 0xE8); e32(e, (u32)(to - (e->p + 4)));
}

static void jmp_rel(em_t *e, const u8 *to)
{
    e8(e, 0xE9); e32(e, (u32)(to - (e->p + 4)));
}

/* The bus time of an access past the cache, out of the budget: ecx holds
 * the page, the cost comes from the CPU's table at off. Uses esi. */
static void page_wait(em_t *e, u32 off)
{
    e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xB4); e8(e, 0x0B); e32(e, off); /* movzx esi, byte [rbx+rcx+off] */
    e8(e, 0x41); e8(e, 0x29); e8(e, 0xF7);                         /* sub r15d, esi */
}

/* eax = address; leaves the value in eax, sign extended. */
static void mem_read(em_t *e, unsigned size)
{
    u8 *slow1, *slow2, *done;

    e8(e, 0x89); e8(e, 0xC1);                              /* mov ecx, eax */
    e8(e, 0xC1); e8(e, 0xE9); e8(e, 19);                   /* shr ecx, 19 */
    e8(e, 0x81); e8(e, 0xF1); e32(e, 0x400);               /* xor ecx, 0x400: cache-through pages first */
    e8(e, 0x3B); modrm(e, ECX, OFF(jit_fast));             /* cmp ecx, [jit_fast] */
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
    page_wait(e, OFF(bus.rcost[size >> 1]));
    e8(e, 0xEB); done = e->p; e8(e, 0);                    /* jmp done */
    *slow1 = (u8)(e->p - (slow1 + 1));
    *slow2 = (u8)(e->p - (slow2 + 1));
    call_rel(e, e->j->t_cread[size >> 1]);
    *done = (u8)(e->p - (done + 1));
}

/* eax = address, edi = value */
static void mem_write(em_t *e, unsigned size)
{
    u8 *slow1, *slow2, *done;

    e->wrote = true;

    e8(e, 0x89); e8(e, 0xC1);
    e8(e, 0xC1); e8(e, 0xE9); e8(e, 19);
    e8(e, 0x81); e8(e, 0xF1); e32(e, 0x400);
    e8(e, 0x3B); modrm(e, ECX, OFF(jit_fast));
    e8(e, 0x73); slow1 = e->p; e8(e, 0);
    e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xC9);
    e8(e, 0x48); e8(e, 0x8B); e8(e, 0x94); e8(e, 0xCB); e32(e, OFF(bus.wpage));
    e8(e, 0x48); e8(e, 0x85); e8(e, 0xD2);
    e8(e, 0x74); slow2 = e->p; e8(e, 0);
    page_wait(e, OFF(bus.wcost[size >> 1]));
    /* one more write to this 4K page */
    e8(e, 0x48); e8(e, 0xBE); e64(e, (u64)(uintptr_t)e->j->genpage);     /* mov rsi, genpage */
    e8(e, 0x48); e8(e, 0x8B); e8(e, 0x34); e8(e, 0xCE);                 /* mov rsi, [rsi+rcx*8] */
    e8(e, 0x89); e8(e, 0xC1);                                           /* mov ecx, eax */
    e8(e, 0xC1); e8(e, 0xE9); e8(e, 12);                                /* shr ecx, 12 */
    e8(e, 0x83); e8(e, 0xE1); e8(e, 0x7F);                              /* and ecx, 0x7F */
    e8(e, 0xFF); e8(e, 0x04); e8(e, 0x8E);                              /* inc dword [rsi+rcx*4] */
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
    call_rel(e, e->j->t_cwrite[size >> 1]);
    *done = (u8)(e->p - (done + 1));
}

/* ---- the cache, for the thunks ------------------------------------------ */

static void rel32_to(u8 *at, const u8 *to)
{
    u32 rel = (u32)(to - (at + 4));
    memcpy(at, &rel, 4);
}

/* jcc rel32 to a place known already */
static void jcc_to(em_t *e, u8 cc, const u8 *to)
{
    e8(e, 0x0F); e8(e, cc); e->p += 4; rel32_to(e->p - 4, to);
}

/* From eax = address: ecx = set, edx = tag with the valid bit, esi = set * 16. */
static void cache_index(em_t *e)
{
    e8(e, 0x89); e8(e, 0xC1);                              /* mov ecx, eax */
    e8(e, 0xC1); e8(e, 0xE9); e8(e, 4);                    /* shr ecx, 4 */
    e8(e, 0x83); e8(e, 0xE1); e8(e, 63);                   /* and ecx, 63 */
    e8(e, 0x89); e8(e, 0xC2);                              /* mov edx, eax */
    e8(e, 0x81); e8(e, 0xE2); e32(e, 0x1FFFFC00);          /* and edx, 0x1FFFFC00 */
    e8(e, 0x83); e8(e, 0xCA); e8(e, 1);                    /* or edx, 1 */
    e8(e, 0x89); e8(e, 0xCE);                              /* mov esi, ecx */
    e8(e, 0xC1); e8(e, 0xE6); e8(e, 4);                    /* shl esi, 4 */
}

/* Looks the line up in the four ways. On a hit the LRU bits are updated,
 * edx = way * 1024 and the code goes to hit (patched in by the caller,
 * one place per way, returned in hits); a miss falls through. */
static void cache_lookup(em_t *e, u8 *hits[4])
{
    for (int w = 3; w >= 0; w--) {
        u8 *next;
        e8(e, 0x39); e8(e, 0x94); e8(e, 0x33); e32(e, OFF(cache_tag) + (u32)w * 4); /* cmp [rbx+rsi+tag+w*4], edx */
        e8(e, 0x75); next = e->p; e8(e, 0);                                       /* jne next */
        if (lru_clear[w]) {
            e8(e, 0x80); e8(e, 0xA4); e8(e, 0x0B); e32(e, OFF(cache_lru)); e8(e, (u8)~lru_clear[w]); /* and byte [rbx+rcx+lru], ~clear */
        }
        if (lru_set[w]) {
            e8(e, 0x80); e8(e, 0x8C); e8(e, 0x0B); e32(e, OFF(cache_lru)); e8(e, lru_set[w]);        /* or byte [rbx+rcx+lru], set */
        }
        e8(e, 0xBA); e32(e, (u32)w << 10);                                         /* mov edx, way * 1024 */
        e8(e, 0xE9); hits[w] = e->p; e32(e, 0);                                    /* jmp hit */
        *next = (u8)(e->p - (next + 1));
    }
}

/* esi = where in the data array, from eax = address and edx = way * 1024 */
static void cache_where(em_t *e, unsigned size)
{
    e8(e, 0x89); e8(e, 0xC6);                              /* mov esi, eax */
    e8(e, 0x81); e8(e, 0xE6); e32(e, 0x3FFu & ~(size - 1)); /* and esi, offset in the way */
    e8(e, 0x01); e8(e, 0xD6);                              /* add esi, edx */
}

static void cache_thunks(sh2_jit_t *j, em_t *e)
{
    for (unsigned k = 0; k < 3; k++) {
        unsigned size = 1u << k;
        u8 *hits[4], *slow;

        /* read: eax = address, value back in eax; anything but a hit in
         * the cached area with the cache in four way mode goes the slow way */
        j->t_cread[k] = e->p;
        e8(e, 0x3D); e32(e, 0x20000000);                   /* cmp eax, 0x20000000 */
        jcc_to(e, 0x83, j->t_read[k]);                     /* jae slow read */
        e8(e, 0x80); modrm(e, 7, OFF(cache_fast)); e8(e, 0); /* cmp byte [cache_fast], 0 */
        jcc_to(e, 0x84, j->t_read[k]);                     /* je slow read */
        cache_index(e);
        cache_lookup(e, hits);
        jmp_rel(e, j->t_read[k]);                          /* miss: the C code fills the line */
        for (int w = 0; w < 4; w++) rel32_to(hits[w], e->p);
        cache_where(e, size);
        if (size == 1) {
            e8(e, 0x0F); e8(e, 0xBE); e8(e, 0x84); e8(e, 0x33); e32(e, OFF(cache_ram));               /* movsx eax, byte [rbx+rsi+ram] */
        } else if (size == 2) {
            e8(e, 0x66); e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF0); e8(e, 0x84); e8(e, 0x33); e32(e, OFF(cache_ram)); /* movbe ax */
            e8(e, 0x98);                                                                               /* cwde */
        } else {
            e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF0); e8(e, 0x84); e8(e, 0x33); e32(e, OFF(cache_ram));   /* movbe eax */
        }
        e8(e, 0xC3);

        /* write: eax = address, edi = value. A hit takes the value into
         * the line, and the write goes on to memory either way. */
        j->t_cwrite[k] = e->p;
        e8(e, 0x3D); e32(e, 0x20000000);
        jcc_to(e, 0x83, j->t_write[k]);
        e8(e, 0x80); modrm(e, 7, OFF(cache_fast)); e8(e, 0);
        jcc_to(e, 0x84, j->t_write[k]);
        cache_index(e);
        cache_lookup(e, hits);
        e8(e, 0xE9); slow = e->p; e32(e, 0);               /* miss: to memory */
        for (int w = 0; w < 4; w++) rel32_to(hits[w], e->p);
        cache_where(e, size);
        if (size == 1) {
            e8(e, 0x40); e8(e, 0x88); e8(e, 0xBC); e8(e, 0x33); e32(e, OFF(cache_ram));               /* mov [rbx+rsi+ram], dil */
        } else if (size == 2) {
            e8(e, 0x66); e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF1); e8(e, 0xBC); e8(e, 0x33); e32(e, OFF(cache_ram)); /* movbe [..], di */
        } else {
            e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF1); e8(e, 0xBC); e8(e, 0x33); e32(e, OFF(cache_ram));   /* movbe [..], edi */
        }
        rel32_to(slow, e->p);
        /* the memory itself, as the blocks write it in line */
        e8(e, 0x89); e8(e, 0xC1);                                           /* mov ecx, eax */
        e8(e, 0xC1); e8(e, 0xE9); e8(e, 19);                                /* shr ecx, 19 */
        e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xC9);                              /* movzx ecx, cl */
        e8(e, 0x48); e8(e, 0x8B); e8(e, 0x94); e8(e, 0xCB); e32(e, OFF(bus.wpage)); /* mov rdx, [rbx+rcx*8+wpage] */
        e8(e, 0x48); e8(e, 0x85); e8(e, 0xD2);                              /* test rdx, rdx */
        jcc_to(e, 0x84, j->t_write[k]);                                     /* jz: a device, the slow way */
        page_wait(e, OFF(bus.wcost[k]));
        e8(e, 0x48); e8(e, 0xBE); e64(e, (u64)(uintptr_t)j->genpage);     /* mov rsi, genpage */
        e8(e, 0x48); e8(e, 0x8B); e8(e, 0x34); e8(e, 0xCE);                 /* mov rsi, [rsi+rcx*8] */
        e8(e, 0x89); e8(e, 0xC1);                                           /* mov ecx, eax */
        e8(e, 0xC1); e8(e, 0xE9); e8(e, 12);                                /* shr ecx, 12 */
        e8(e, 0x83); e8(e, 0xE1); e8(e, 0x7F);                              /* and ecx, 0x7F */
        e8(e, 0xFF); e8(e, 0x04); e8(e, 0x8E);                              /* inc dword [rsi+rcx*4] */
        e8(e, 0x25); e32(e, 0x7FFFFu & ~(size - 1));                        /* and eax, offset in the page */
        if (size == 1) {
            e8(e, 0x40); e8(e, 0x88); e8(e, 0x3C); e8(e, 0x02);                 /* mov [rdx+rax], dil */
        } else if (size == 2) {
            e8(e, 0x66); e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF1); e8(e, 0x3C); e8(e, 0x02); /* movbe [rdx+rax], di */
        } else {
            e8(e, 0x0F); e8(e, 0x38); e8(e, 0xF1); e8(e, 0x3C); e8(e, 0x02);    /* movbe [rdx+rax], edi */
        }
        e8(e, 0xC3);
    }

    /* fetch: eax = address of the block, edx = its length; called only
     * with the cache on. Each line is looked up; a miss, or two way mode,
     * goes to the C code. Called, so the stack is 8 off. */
    {
        u8 *hits[4], *all_c, *top, *next;

        j->t_fetch = e->p;
        e8(e, 0x8D); e8(e, 0x3C); e8(e, 0x10);             /* lea edi, [rax+rdx]: the end */
        e8(e, 0x83); e8(e, 0xE0); e8(e, 0xF0);             /* and eax, ~15 */
        e8(e, 0x80); modrm(e, 7, OFF(cache_fast)); e8(e, 0);
        e8(e, 0x0F); e8(e, 0x84); all_c = e->p; e32(e, 0); /* je all_c */
        top = e->p;
        cache_index(e);
        cache_lookup(e, hits);
        e8(e, 0x50);                                       /* push rax */
        e8(e, 0x57);                                       /* push rdi */
        e8(e, 0x48); e8(e, 0x83); e8(e, 0xEC); e8(e, 8);   /* sub rsp, 8 */
        e8(e, 0x89); e8(e, 0xC6);                          /* mov esi, eax */
        e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);             /* mov rdi, rbx */
        e8(e, 0xBA); e32(e, 1);                            /* mov edx, 1 */
        st_left(e);
        call(e, (uintptr_t)jit_fetch_run);
        ld_left(e);
        e8(e, 0x48); e8(e, 0x83); e8(e, 0xC4); e8(e, 8);   /* add rsp, 8 */
        e8(e, 0x5F);                                       /* pop rdi */
        e8(e, 0x58);                                       /* pop rax */
        next = e->p;
        for (int w = 0; w < 4; w++) rel32_to(hits[w], next);
        e8(e, 0x83); e8(e, 0xC0); e8(e, 16);               /* add eax, 16 */
        e8(e, 0x39); e8(e, 0xF8);                          /* cmp eax, edi */
        jcc_to(e, 0x82, top);                              /* jb top */
        e8(e, 0xC3);
        rel32_to(all_c, e->p);
        e8(e, 0x48); e8(e, 0x83); e8(e, 0xEC); e8(e, 8);   /* sub rsp, 8 */
        e8(e, 0x89); e8(e, 0xC6);                          /* mov esi, eax */
        e8(e, 0x89); e8(e, 0xFA);                          /* mov edx, edi */
        e8(e, 0x29); e8(e, 0xC2);                          /* sub edx, eax */
        e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);             /* mov rdi, rbx */
        st_left(e);
        call(e, (uintptr_t)jit_fetch_run);
        ld_left(e);
        e8(e, 0x48); e8(e, 0x83); e8(e, 0xC4); e8(e, 8);   /* add rsp, 8 */
        e8(e, 0xC3);
    }
}

/* The pieces of host code shared by all blocks. */
static void jit_thunks(sh2_jit_t *j)
{
    em_t em, *e = &em;

    e->j = j;
    e->p = j->wbase;
    for (unsigned k = 0; k < 3; k++) {
        unsigned size = 1u << k;

        /* slow read: eax = address, value back in eax. Called, so the
         * stack is 8 off the 16 the C code wants. */
        j->t_read[k] = e->p;
        e8(e, 0x48); e8(e, 0x83); e8(e, 0xEC); e8(e, 8);       /* sub rsp, 8 */
        st_left(e);
        e8(e, 0x89); e8(e, 0xC6);                              /* mov esi, eax */
        e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);                 /* mov rdi, rbx */
        e8(e, 0xBA); e32(e, size);                             /* mov edx, size */
        call(e, (uintptr_t)jit_read);
        ld_left(e);
        if (size == 1)      { e8(e, 0x0F); e8(e, 0xBE); e8(e, 0xC0); } /* movsx eax, al */
        else if (size == 2) e8(e, 0x98);                               /* cwde */
        e8(e, 0x48); e8(e, 0x83); e8(e, 0xC4); e8(e, 8);       /* add rsp, 8 */
        e8(e, 0xC3);

        /* slow write: eax = address, edi = value */
        j->t_write[k] = e->p;
        e8(e, 0x48); e8(e, 0x83); e8(e, 0xEC); e8(e, 8);
        st_left(e);
        e8(e, 0x89); e8(e, 0xFA);                              /* mov edx, edi */
        e8(e, 0x89); e8(e, 0xC6);                              /* mov esi, eax */
        e8(e, 0x48); e8(e, 0x89); e8(e, 0xDF);                 /* mov rdi, rbx */
        e8(e, 0xB9); e32(e, size);                             /* mov ecx, size */
        call(e, (uintptr_t)jit_write);
        ld_left(e);
        e8(e, 0x48); e8(e, 0x83); e8(e, 0xC4); e8(e, 8);
        e8(e, 0xC3);
    }

    cache_thunks(j, e);

    j->t_leave = e->p;
    leave(e);

    /* Jump to the address in r14d, which is in the CPU's PC already.
     * eax = address of the branch, flags = from counting its cycles. */
    j->t_jump = e->p;
    {
        u8 *out[4];
        int nout = 0;

        e8(e, 0x0F); e8(e, 0x8E); out[nout++] = e->p; e32(e, 0);           /* jle out */
        if (!j->no_links) {
            /* A short way back may be the top of a loop: the dispatcher's. */
            e8(e, 0x89); e8(e, 0xC2);                                      /* mov edx, eax */
            e8(e, 0x44); e8(e, 0x29); e8(e, 0xF2);                         /* sub edx, r14d */
            e8(e, 0xFF); e8(e, 0xCA);                                      /* dec edx */
            e8(e, 0x83); e8(e, 0xFA); e8(e, 64);                           /* cmp edx, 64 */
            e8(e, 0x0F); e8(e, 0x82); out[nout++] = e->p; e32(e, 0);       /* jb out */
            /* the block for the target, looked up in the table */
            e8(e, 0x44); e8(e, 0x89); e8(e, 0xF2);                         /* mov edx, r14d */
            e8(e, 0x44); e8(e, 0x89); e8(e, 0xF1);                         /* mov ecx, r14d */
            e8(e, 0xD1); e8(e, 0xEA);                                      /* shr edx, 1 */
            e8(e, 0x81); e8(e, 0xE2); e32(e, 0x7FFFF);                     /* and edx, 0x7FFFF */
            e8(e, 0xC1); e8(e, 0xE9); e8(e, 7);                            /* shr ecx, 7 */
            e8(e, 0x81); e8(e, 0xE1); e32(e, 0x80000);                     /* and ecx, 0x80000 */
            e8(e, 0x09); e8(e, 0xCA);                                      /* or edx, ecx */
            e8(e, 0x48); e8(e, 0xC1); e8(e, 0xE2); e8(e, 4);               /* shl rdx, 4 */
            e8(e, 0x48); e8(e, 0xB9); e64(e, (u64)(uintptr_t)j->table);    /* mov rcx, table */
            e8(e, 0x48); e8(e, 0x01); e8(e, 0xCA);                         /* add rdx, rcx */
            e8(e, 0x44); e8(e, 0x39); e8(e, 0x32);                         /* cmp [rdx], r14d */
            e8(e, 0x0F); e8(e, 0x85); out[nout++] = e->p; e32(e, 0);       /* jne out */
            e8(e, 0x8B); e8(e, 0x4A); e8(e, 4);                            /* mov ecx, [rdx+4] */
            e8(e, 0x85); e8(e, 0xC9);                                      /* test ecx, ecx */
            e8(e, 0x0F); e8(e, 0x84); out[nout++] = e->p; e32(e, 0);       /* jz out */
            e8(e, 0x8B); e8(e, 0x52); e8(e, 8);                            /* mov edx, [rdx+8] */
            e8(e, 0x48); e8(e, 0xB9); e64(e, (u64)(uintptr_t)(j->xbase + JIT_LINK_ENTRY)); /* mov rcx, code + way in */
            e8(e, 0x48); e8(e, 0x01); e8(e, 0xCA);                         /* add rdx, rcx */
            e8(e, 0xFF); e8(e, 0xE2);                                      /* jmp rdx */
        }
        for (int i = 0; i < nout; i++) {
            u32 rel = (u32)(e->p - (out[i] + 4));
            memcpy(out[i], &rel, 4);
        }
        st(e, OFF(jit_from), EAX);
        leave(e);
    }
    j->used = (size_t)(e->p - j->wbase);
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

/* The end of a block through a taken branch to an address only known
 * when it runs, held in r14d. */
static void leave_taken(em_t *e, int cyc, u32 from, int done)
{
    add_executed(e, done);
    st_r14(e, OFF(pc));
    mov_eax(e, from);
    spend(e, cyc);
    jmp_rel(e, e->j->t_jump);
}

/* The end of a block at a known address: on into the block for it when
 * there are cycles left, back to the dispatcher otherwise. cyc is what the
 * last instruction costs, or -1 when that was counted already and cycles
 * are known to be left. from is the address of the branch taken, 0 when
 * the block simply ran on.
 *
 * The jump into the next block starts out as a jump to the line after it,
 * which tells the dispatcher where the jump is; the dispatcher fills it in
 * once the next block exists. */
static void leave_linked(em_t *e, int cyc, u32 target, u32 from, int done)
{
    u8 *out[3];
    int nout = 0;

    add_executed(e, done);
    if (cyc >= 0) {
        spend(e, cyc);
        e8(e, 0x0F); e8(e, 0x8E); out[nout++] = e->p; e32(e, 0);       /* jle out */
    }
    if (!e->j->no_links) {
        if (from && target < from && from - target <= 64) {
            /* The top of a loop. The dispatcher has to see it for as long
             * as the loop may turn out to be a wait loop. */
            e8(e, 0x48); e8(e, 0xB8); e64(e, (u64)(uintptr_t)&e->j->loops[(target >> 1) & (JIT_LOOPS - 1)]);
            e8(e, 0x81); e8(e, 0x38); e32(e, target);                  /* cmp dword [rax], target */
            e8(e, 0x0F); e8(e, 0x85); out[nout++] = e->p; e32(e, 0);   /* jne out */
            e8(e, 0x80); e8(e, 0x78); e8(e, 4); e8(e, JIT_LOOP_TRIES); /* cmp byte [rax+4], tries */
            e8(e, 0x0F); e8(e, 0x82); out[nout++] = e->p; e32(e, 0);   /* jb out */
        }
        e8(e, 0xE9); u8 *site = e->p; e32(e, 0);                       /* jmp next block */
        mov_mi(e, OFF(jit_link), (u32)(site - e->j->wbase));
    }
    for (int i = 0; i < nout; i++) {
        u32 rel = (u32)(e->p - (out[i] + 4));
        memcpy(out[i], &rel, 4);
    }
    mov_mi(e, OFF(pc), target);
    if (from)
        mov_mi(e, OFF(jit_from), from);
    jmp_rel(e, e->j->t_leave);
}

/* Translates the block that starts at pc into b. src points at its guest
 * code, room is how many bytes of it may be read. False when nothing could
 * be translated. */
static bool jit_translate(sh2_jit_t *j, jit_block_t *b, u32 pc, const u8 *src, u32 room)
{
    em_t em, *e = &em;
    u8 *copy = j->wbase + j->used, *start = copy + JIT_HEAD_BYTES;
    u8 *body, *stale, *stale2, *fetch_len = NULL;
    u32 at = pc, len = 0;
    int done = 0;
    bool open = true; /* the block still runs on into the next instruction */

    e->j = j;
    e->p = start;
    e->nstubs = 0;
    /* the way in from the dispatcher */
    e8(e, 0x53);                             /* push rbx */
    e8(e, 0x41); e8(e, 0x57);                /* push r15 */
    e8(e, 0x41); e8(e, 0x56);                /* push r14 */
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xFB);   /* mov rbx, rdi */
    ld_left(e);
    e8(e, 0xE9); body = e->p; e32(e, 0);     /* jmp body */
    /* the way in from another block: only if this is still the block
     * the table has for the address, and nothing was written to the page
     * since it was last compared with the guest code */
    e8(e, 0x48); e8(e, 0xB9); e64(e, (u64)(uintptr_t)b);               /* mov rcx, table entry */
    e8(e, 0x81); e8(e, 0x79); e8(e, 8); e32(e, (u32)(start - j->wbase)); /* cmp dword [rcx+8], this code */
    e8(e, 0x0F); e8(e, 0x85); stale = e->p; e32(e, 0);                 /* jne stale */
    e8(e, 0x48); e8(e, 0xB8); e64(e, (u64)(uintptr_t)jit_gen(j, pc));  /* mov rax, count of the page */
    e8(e, 0x8B); e8(e, 0x00);                                          /* mov eax, [rax] */
    e8(e, 0x3B); e8(e, 0x41); e8(e, 12);                               /* cmp eax, [rcx+12] */
    e8(e, 0x0F); e8(e, 0x85); stale2 = e->p; e32(e, 0);                /* jne stale */
    {
        u32 rel = (u32)(e->p - (body + 4));
        memcpy(body, &rel, 4);
    }
    {
        /* the lines of the block go through the cache, when it is on;
         * past it, each instruction waits for the bus */
        u8 *skip = NULL, *over = NULL;
        if (pc < 0x20000000u) {
            e8(e, 0x80); modrm(e, 7, OFF(cache_on)); e8(e, 0);  /* cmp byte [cache_on], 0 */
            e8(e, 0x74); skip = e->p; e8(e, 0);                  /* je skip */
            e8(e, 0xB8); e32(e, pc);                             /* mov eax, pc */
            e8(e, 0xBA); fetch_len = e->p; e32(e, 0);            /* mov edx, length, filled in at the end */
            call_rel(e, j->t_fetch);
            mov_mi(e, OFF(jit_fcost), 0);
            e8(e, 0xEB); over = e->p; e8(e, 0);                  /* jmp over */
            *skip = (u8)(e->p - (skip + 1));
        }
        e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xB3); e32(e, OFF(bus.fcost) + ((pc >> 19) & 0xFF)); /* movzx esi, byte [rbx+fcost of the page] */
        e8(e, 0x89); modrm(e, 6, OFF(jit_fcost));               /* mov [jit_fcost], esi: spent as each instruction runs */
        if (over)
            *over = (u8)(e->p - (over + 1));
    }

    while (open && done < JIT_BLOCK_OPS && len + 2 <= room) {
        u16 op = (u16)be_read(src + len, 2);
        bool has_slot = len + 4 <= room; /* the next instruction is in the same page */
        u16 slot = has_slot ? (u16)be_read(src + len + 2, 2) : 0;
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
                /* a PC relative slot counts from the target (see delay_branch):
                 * emit_op counts from its pc + 4. With the target in a
                 * register it is left to the interpreter. */
                bool pcrel = is_pc_relative_op(slot);
                u32 slot_pc = pcrel ? target + SLOT_PC_BIAS - 4 : at + 2;
                slot_cyc = !has_slot || is_branch_op(slot) || (pcrel && reg) ? 0 : emit_op(e, slot, slot_pc);
                if (slot_cyc && is_int_block_op(slot)) {
                    /* no interrupt before the target (see is_int_block_op) */
                    if (reg) st_r14(e, OFF(int_block_pc));
                    else     mov_mi(e, OFF(int_block_pc), target);
                }
                if (!slot_cyc) {
                    /* a slot without a translation, or in the next page:
                     * the interpreter takes the whole branch, and the
                     * block ends there */
                    e->p = first;
                    emit_interp(e, op, at);
                    add_executed(e, done + 1);
                    jmp_rel(e, j->t_leave);
                    len += 2;
                    open = false;
                    break;
                }
            }
            if (reg) leave_taken(e, 2 + slot_cyc, at, done + 1);
            else     leave_linked(e, delayed ? 2 + slot_cyc : 3, target, at, done + 1);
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
        } else if ((e->wrote = false, cyc = emit_op(e, op, at)) != 0) {
            if (is_int_block_op(op))
                mov_mi(e, OFF(int_block_pc), at + 2); /* see is_int_block_op */
            spend(e, cyc);
            leave_if_spent(e, at + 2, true, done + 1);
            if (e->wrote) {
                /* Programs patch an instruction a little further on in
                 * the code that is running, the immediate of a MOV made a
                 * loop count, and the CPU then runs the new instruction.
                 * A write to the block's own page leaves it here, and the
                 * dispatcher compares the rest with memory. */
                e8(e, 0x48); e8(e, 0xB8); e64(e, (u64)(uintptr_t)jit_gen(j, pc)); /* mov rax, count of the page */
                e8(e, 0x8B); e8(e, 0x00);                                         /* mov eax, [rax] */
                e8(e, 0x48); e8(e, 0xB9); e64(e, (u64)(uintptr_t)b);              /* mov rcx, table entry */
                e8(e, 0x3B); e8(e, 0x41); e8(e, 12);                              /* cmp eax, [rcx+12] */
                leave_if(e, 0x85, at + 2, true, done + 1);                        /* jne */
            }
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
    if (open)
        leave_linked(e, -1, at, 0, done);
    {
        /* reached from another block after a write to the page: back to
         * the dispatcher, which compares */
        u32 rel = (u32)(e->p - (stale + 4));
        memcpy(stale, &rel, 4);
        rel = (u32)(e->p - (stale2 + 4));
        memcpy(stale2, &rel, 4);
        mov_mi(e, OFF(pc), pc);
        jmp_rel(e, j->t_leave);
    }
    if (e->nstubs) {
        /* Out of cycles after an instruction. Each such way out says how
         * many instructions were done; the rest is common: the PC is that
         * many instructions on from the start of the block, unless the
         * interpreter left it right already. */
        u8 *with_pc = e->p, *without;

        e8(e, 0x8D); e8(e, 0x04); e8(e, 0x55); e32(e, pc);           /* lea eax, [rdx*2 + pc] */
        st(e, OFF(pc), EAX);
        without = e->p;
        e8(e, 0x48); e8(e, 0x01); modrm(e, EDX, OFF(executed));      /* add [executed], rdx */
        jmp_rel(e, j->t_leave);
        for (int i = 0; i < e->nstubs; i++) {
            u32 rel = (u32)(e->p - (e->stub[i].at + 4));
            memcpy(e->stub[i].at, &rel, 4);
            e8(e, 0xBA); e32(e, (u32)e->stub[i].done);               /* mov edx, done */
            jmp_rel(e, e->stub[i].set_pc ? with_pc : without);
        }
    }

    if (fetch_len)
        memcpy(fetch_len, &len, 4);
    b->pc = pc;
    b->len = len;
    b->code = (u32)(start - j->wbase);
    memcpy(copy, src, len);
    b->gen = *jit_gen(j, pc);
    j->used = (size_t)(e->p - j->wbase);
    return true;
}

/* The block for where the CPU is, translated now if need be. NULL when
 * that address cannot have one. */
/* True when a line of the len bytes from pc is in this CPU's cache with
 * something other than what memory holds now. The cache is filled from
 * memory, and the other CPU or a DMA can write memory behind it: the CPU
 * then goes on running what its cache holds. DoDonPachi's slave waits in
 * a loop while the master loads new code over it, and only restarts the
 * slave after. Code translated from memory would run the new code, so
 * such code is left to the interpreter, which fetches through the cache. */
static bool jit_cache_stale(sh2_t *s, u32 pc, u32 len, const u8 *page)
{
    if (!s->cache_on || pc >= 0x20000000u)
        return false;
    for (u32 a = pc & ~15u; a < pc + len; a += 16) {
        int way = cache_find(s, a);
        if (way >= 0 && memcmp(cache_data(s, a, way), page + (a & 0x7FFF0), 16))
            return true;
    }
    return false;
}

/* Whether code from pc may be run translated, as far as the cache goes:
 * a line can only go stale when memory is written, which counts up the
 * write count of its page, so the lines of a page are compared again
 * only when that count is not the one they were last found good at. */
static bool jit_cache_ok(sh2_t *s, u32 pc, u32 len, const u8 *page)
{
    sh2_jit_t *j = s->jit;
    u32 *g = jit_gen(j, pc);

    if (!s->cache_on || pc >= 0x20000000u || g == &j->gen_fixed)
        return true;
    u32 *seen = &s->jit_seen[g - &j->gens[0][0]];
    if (*seen == *g)
        return true;
    bool clean = true;
    for (unsigned set = 0; set < 64 && clean; set++)
        for (unsigned way = 0; way < 4; way++) {
            u32 t = s->cache_tag[set][way];
            u32 a = (t & 0x1FFFFC00u) | (set << 4);
            if ((t & 1) && (a >> 12) == ((pc & 0x1FFFFFFFu) >> 12) &&
                memcmp(cache_data(s, a, (int)way), page + (a & 0x7FFF0), 16)) {
                clean = false;
                break;
            }
        }
    if (clean) {
        *seen = *g;
        return true;
    }
    return !jit_cache_stale(s, pc, len, page);
}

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


    /* the guest code is compared every time a block is run from here */
    if (b->pc == pc && b->len && !memcmp(src, j->wbase + b->code - JIT_HEAD_BYTES, b->len)) {
        if (!jit_cache_ok(s, pc, b->len, page))
            return NULL;
        b->gen = *jit_gen(j, pc); /* good as of now */
        return b;
    }
    if (!j->ready)
        jit_setup(j, s);
    if (j->used + JIT_ROOM > JIT_CODE_BYTES) /* full: start over */
        sh2_jit_flush(j);
    if (!j->used)
        jit_thunks(j);
    b->len = 0;
    if (!jit_translate(j, b, pc, src, 0x1000 - (pc & 0xFFF)))
        return NULL;
    if (jit_cache_stale(s, pc, b->len, page)) { /* memory changed: always looked at */
        b->len = 0;
        return NULL;
    }
    return b;
}
