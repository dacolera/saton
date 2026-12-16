#ifndef SATON_SH2_H
#define SATON_SH2_H

#include "types.h"

/* Hitachi SH-2 (SH7604) interpreter. The Saturn has two of them. */

#define SH2_SR_T    0x001u
#define SH2_SR_S    0x002u
#define SH2_SR_Q    0x100u
#define SH2_SR_M    0x200u
#define SH2_SR_MASK 0x3F3u

/* External bus seen by the CPU. Addresses arrive already reduced to 27 bits
 * and aligned to the access size (1, 2 or 4 bytes). */
struct sh2;

typedef struct sh2_bus {
    void *ctx;
    u32  (*read)(void *ctx, u32 addr, unsigned size);
    void (*write)(void *ctx, u32 addr, u32 value, unsigned size);
    void (*irq_ack)(void *ctx, struct sh2 *cpu, unsigned level); /* optional */

    /* Optional short cut for plain memory: the 27 bit space in pages of
     * 512K, each one either a pointer to that much memory or NULL, in which
     * case the access goes through read and write above. */
    const u8 *rpage[256];
    u8       *wpage[256];

    /* The time an access takes, in CPU cycles: for the pages above by size
     * (byte, word, longword) and for an instruction fetched from them past
     * the cache, and for everything else from the function, if there is
     * one. */
    u8 rcost[3][256], wcost[3][256], fcost[256];
    unsigned (*cost)(u32 addr, unsigned size, bool write);
} sh2_bus_t;

typedef struct sh2_jit sh2_jit_t;

typedef struct sh2 {
    u32 r[16];
    u32 sr, gbr, vbr, mach, macl, pr, pc;

    bool sleeping;
    bool is_slave;
    bool sh1;         /* an SH-1 (SH7034): 28 bit addresses, no cache and none of the
                       * SH7604's on-chip modules, everything goes to the bus */
    bool nmi_pending;
    u8   irl_level;   /* external interrupt request, 0 = none */
    u8   irl_vector;
    u8   in_capture;  /* interrupts deep inside the FRT input capture interrupt, 0 = not in it */
    u64  cycles;
    u32  fill_stall;  /* cycles spent waiting on the bus, not yet counted */
    u64  divu_done;   /* the cycle the division unit finishes */
    u32  bus_hold;    /* cycles still to wait for the bus, held by an SCU DMA */
    u64  bus_free_at; /* the cycle the SCU lets go of the bus */
    bool bus_touched; /* the instruction went past the cache */
    u32  int_block_pc; /* no interrupt is taken before the instruction here (odd: none) */
    u64  mask_valid_at; /* the cycle a mask RTE put back is compared with the requests */

    sh2_bus_t bus;

    /* On-chip state */
    /* Cache: 64 sets of 4 ways of 16 bytes, write-through, filled on reads
     * only. The other CPU and the DMA write memory behind its back, so it
     * may keep giving what a line held when it was filled. */
    u8  cache_ram[0x1000]; /* data array, way in bits 11-10, usable as RAM (0xC0000000) */
    u32 cache_tag[64][4];  /* address bits 28-10 of the line, bit 0 = valid */
    u8  cache_lru[64];     /* which way was used before which, as the chip keeps it */
    bool cache_on;         /* CCR.CE */
    bool cache_fast;       /* on and in four way mode: translated code looks lines up by itself */
    u32 jit_fast;          /* translated code reads and writes memory in line below this many 512K
                            * pages, counted from the cache-through area (0x20000000) on: 0x800
                            * takes in the cached area too, 0x400 leaves it to the helpers */
    u32 jit_seen[16 * 128]; /* the write count of each page of code memory when its
                             * lines in this cache were last found to be what memory holds */
    u8  io[0x200];         /* raw registers 0xFFFFFE00-0xFFFFFFFF */
    u32 dvsr, dvdnt, dvcr, vcrdiv, dvdnth, dvdntl; /* DIVU */
    u16 frc, ocra, ocrb, ficr;                     /* FRT */
    u32 frt_acc;
    u8  ftcsr_read;            /* FTCSR flags read as 1: only those can be cleared */
    u64 dmac_end[2];           /* DMAC: cycle at which each channel's transfer ends, 0 = none running */
    u64 dmac_next;             /* the first of them, or ~0 */
    u8  chcr_te_read;          /* DMAC channels whose TE was read as 1: only those can
                                * clear it */
    u8  frt_temp;              /* the FRT's byte buffer for its 16 bit registers */
    bool wdt_ovf_read;         /* WTCSR read with OVF set: only then can it be cleared */
    u64 run_until;             /* cycle count at which sh2_run comes back */
    u64 executed;              /* instructions run so far */
    u64 interrupts;            /* interrupts taken so far */
    u64 illegal;               /* illegal instructions met so far, and where the last one was */
    u32 illegal_pc;
    u32 frt_div;               /* CPU cycles per count, 0 = not counting */
    u64 sci_tend_at;           /* cycle count at which the byte being sent is out, ~0 = never */
    u32 wdt_acc, wdt_div;      /* watchdog timer: cycles toward the next count, cycles per count (0 = stopped) */

    /* Translated code, see sh2_x64.h. NULL = everything is interpreted. */
    sh2_jit_t *jit;
    s32 jit_left, jit_start;   /* cycles a block may still spend, and how many it had when last counted */
    s32 jit_fcost;             /* what fetching each instruction of the running block costs: 0 from the cache */
    u32 jit_tmp;               /* a value a block keeps across a call */
    u32 jit_link;              /* where in the code memory the jump is that a block was left by for
                                * want of the next block, 0 = none */
    u32 jit_from;              /* address of the branch a block was left through, 0 = none */

    /* The strongest interrupt request, worked out again only after
     * something it depends on has changed. */
    bool irq_stale;
    bool irq_external;
    u8   irq_level, irq_vector;

    /* Wait loop detection, see sh2_idle_cycles */
    struct {
        u32  pc;               /* top of the loop */
        u32  regs[22];         /* registers at the top */
        u32  addr[8], value[8];/* what one turn of the loop read */
        u8   size[8];
        int  nreads;
        u16  op[8];            /* the instructions of that turn */
        int  nops;
        u32  step[16];         /* what one turn adds to each register (a turn counter) */
        bool counting;         /* some step is not zero */
        int  countdown;        /* register a DT in the loop counts down to its end, or -1 */
        int  cycles;           /* length of one turn */
        u64  start;            /* cycle count at the top */
        bool tracking;         /* a turn is being watched and has done nothing a wait loop does not */
        bool at_top;           /* the CPU sits at the top of a loop known to be waiting */
    } idle;
} sh2_t;

void sh2_init(sh2_t *s, const sh2_bus_t *bus, bool is_slave);
void sh2_reset(sh2_t *s);
int  sh2_step(sh2_t *s); /* runs one instruction, returns cycles spent */

/* Runs instructions until at least budget cycles went by, and returns how
 * many did. It comes back sooner when the CPU halts or reaches the top of
 * a wait loop, and after the instruction during which sh2_stop is called. */
int  sh2_run(sh2_t *s, int budget);
static inline void sh2_stop(sh2_t *s);

/* A translator of SH-2 code into host code, which sh2_run then uses for
 * the CPUs that are given it (one can serve both). What the CPU does stays
 * the same, instruction by instruction. NULL when the platform cannot run
 * code made on the spot. */
sh2_jit_t *sh2_jit_create(void);
void sh2_jit_destroy(sh2_jit_t *j);
/* To be called for every write to memory the CPUs reach by themselves
 * that does not go through sh2_mem_write. */
void sh2_jit_touch(sh2_jit_t *j, u32 addr);
/* Forgets all translated code: for when memory was changed wholesale. */
void sh2_jit_flush(sh2_jit_t *j);

/* Wait loops. A loop that comes back to its top with every register as it
 * was, having written nothing and read only plain memory (or the timer
 * status), will do the same again for as long as what it read stays the
 * same and no interrupt comes in. A loop that also counts its turns in a
 * register nothing else in it looks at is taken the same way, and the
 * count is kept right. sh2_idle_cycles returns the length of
 * one turn when the CPU is at the top of such a loop right now and nothing
 * it reads has changed (1 for a CPU halted by SLEEP), and 0 otherwise.
 * sh2_idle_skip lets that many turns go by without running them. */
static inline void sh2_stop(sh2_t *s)
{
    s->run_until = 0;
}

int  sh2_idle_check(sh2_t *s);
static inline int sh2_idle_cycles(sh2_t *s)
{
    return s->sleeping || s->idle.at_top ? sh2_idle_check(s) : 0;
}
void sh2_idle_skip(sh2_t *s, unsigned turns);
/* how many turns may be skipped at most: a delay loop that counts down
 * has to run its last turn for real */
unsigned sh2_idle_limit(const sh2_t *s);

void sh2_set_irl(sh2_t *s, unsigned level, unsigned vector);
/* An interrupt the CPU would take before its next instruction. */
bool sh2_interrupt_pending(sh2_t *s);
void sh2_nmi(sh2_t *s);
void sh2_frt_input_capture(sh2_t *s);

/* Full 32-bit address space access, as the CPU itself sees it. */
u32  sh2_mem_read(sh2_t *s, u32 addr, unsigned size);
void sh2_mem_write(sh2_t *s, u32 addr, u32 value, unsigned size);

/* Disassembles one opcode into out, returns out. */
char *sh2_dasm(u32 pc, u16 op, char *out, size_t cap);

#endif
