#ifndef SATON_M68K_H
#define SATON_M68K_H

#include "types.h"

/* Motorola 68000 interpreter. In the Saturn it is the sound CPU. */

typedef struct m68k_bus {
    void *ctx;
    u32  (*read)(void *ctx, u32 addr, unsigned size);            /* size 1 or 2 */
    void (*write)(void *ctx, u32 addr, u32 value, unsigned size);
} m68k_bus_t;

typedef struct m68k {
    u32  d[8], a[8];       /* a[7] is the active stack pointer */
    u32  pc;
    u16  sr;
    u32  usp, ssp;         /* the stack pointer that is not active */
    bool stopped;          /* STOP: waiting for an interrupt */
    int  irq;              /* level on the IPL lines, 0 = none */
    u32  op_pc;            /* address of the instruction being executed */
    int  cycles;           /* spent by the current step */
    u64  total_cycles, instructions;
    u64  illegal;          /* illegal instructions met so far */
    u32  illegal_pc;       /* where the last one was, and its first word */
    u16  illegal_op;
    m68k_bus_t bus;
} m68k_t;

enum { M68K_C = 0x01, M68K_V = 0x02, M68K_Z = 0x04, M68K_N = 0x08, M68K_X = 0x10,
       M68K_S = 0x2000, M68K_T = 0x8000 };

void m68k_init(m68k_t *cpu, const m68k_bus_t *bus);
void m68k_reset(m68k_t *cpu);            /* loads SSP and PC from vectors 0 and 1 */
int  m68k_step(m68k_t *cpu);             /* one instruction, returns cycles */
void m68k_set_irq(m68k_t *cpu, int level);

#endif
