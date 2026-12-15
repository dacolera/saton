#ifndef SATON_SH1_H
#define SATON_SH1_H

#include "sh2.h"

/* Hitachi SH-1 (SH7034) in on-chip ROM mode: the CD block's own CPU, at
 * 20 MHz. The core is the SH-2 interpreter in its SH-1 mode; this is the
 * chip around it: 64K of ROM in area 0, 4K of RAM in area 7, and the
 * on-chip modules in area 5 (interrupt controller, ITU, DMAC, SCI, ports,
 * watchdog). Every other area is the board's. */

typedef struct sh1 sh1_t;

typedef struct sh1_board {
    void *ctx;
    u32  (*read)(void *ctx, u32 addr, unsigned size);   /* external areas, 28 bit address */
    void (*write)(void *ctx, u32 addr, u32 value, unsigned size);
    /* the device on the far side of DACK in single address DMA (channels 0 and 1) */
    u32  (*dack_read)(void *ctx, unsigned ch, unsigned size);
    void (*dack_write)(void *ctx, unsigned ch, u32 value, unsigned size);
    /* the chip changed what it drives on a port: value of the latch, and
     * which bits are outputs */
    void (*port_out)(void *ctx, unsigned port, u16 value, u16 outputs);
    /* clocked synchronous SCI with the internal clock: a byte went out,
     * and what the far end sent back at the same time is returned */
    u8   (*sci_shift)(void *ctx, unsigned ch, u8 out);
} sh1_board_t;

typedef struct sh1_sci {
    u8  tsr;          /* byte being shifted out */
    bool busy;        /* a byte is going out */
    u32 left;         /* cycles until it is done */
} sh1_sci_t;

struct sh1 {
    sh2_t cpu;
    sh1_board_t board;
    u8  rom[0x10000];
    u8  ram[0x1000];
    u8  io[0x200];            /* registers 0x5FFFE00-0x5FFFFFF, as read */
    u16 pins[3];              /* what the board drives on ports A, B and C */
    u8  irq_pins;             /* IRQ0-7 (bit n = IRQn), 1 = asserted */
    u8  irq_latch;            /* falling edges seen on edge triggered IRQs, not yet taken */
    u8  vector;               /* vector of the interrupt handed to the CPU */
    bool dreq[2];             /* DREQ0 and DREQ1 active */
    u16 tioc;                 /* levels on the ITU pins, bit 2n = TIOCAn, 2n+1 = TIOCBn */

    u16 tcnt[5], gra[5], grb[5];
    u32 itu_acc[5];
    u32 idle_pc;              /* last pc idle_loop looked at, and its answer */
    bool idle_yes;
    sh1_sci_t sci[2];
    u8  sci_flags_read[2];    /* SSR flags read as 1, which may now be written 0 */
    u16 chcr_te_read;         /* channels whose TE was read as 1 */
    bool dma_busy;            /* a transfer is under way: requests it raises wait for it */
    u8  wdt_tcnt;
    u32 wdt_acc;

    u64 cycles;
};

void sh1_init(sh1_t *c, const sh1_board_t *board, const u8 *rom);
void sh1_reset(sh1_t *c);
/* Runs at least that many cycles and returns how many it did. */
int  sh1_run(sh1_t *c, int cycles);

void sh1_set_irq(sh1_t *c, unsigned n, bool asserted); /* pin IRQn */
void sh1_set_pins(sh1_t *c, unsigned port, u16 value); /* what the board drives on a port */
void sh1_dreq(sh1_t *c, unsigned ch, bool active);     /* DREQ0/1 */
/* the level on pin TIOCA (b = 0) or TIOCB (b = 1) of ITU channel ch;
 * an edge the channel is set to capture on copies TCNT into GRA or GRB */
void sh1_set_tioc(sh1_t *c, unsigned ch, unsigned b, bool high);
/* clocked synchronous SCI on an external clock: the far end clocks a byte
 * in, and gets what the chip had to send (0xFF if nothing) */
u8   sh1_sci_clock(sh1_t *c, unsigned ch, u8 in);

#endif
