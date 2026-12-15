#ifndef SATON_CDLLE_H
#define SATON_CDLLE_H

#include "sh1.h"
#include "disc.h"

/* The CD block at the chip level: its SH-1 running the real firmware, the
 * gate array between it and the Saturn (YGR), 512K of sector buffer, and
 * the drive mechanism it talks to over SCI0. An alternative to the command
 * level model in cdblock.c, used when a CD block ROM is given. */

typedef struct saturn saturn_t;

#define CDLLE_FIFO 6        /* words in the host data FIFO */

typedef struct cdlle_drive {
    u8   state;             /* drive state code, status byte 0 */
    u8   after_seek;        /* state to go to when the seek is over */
    u32  fad, target;
    int  speed;             /* 1 or 2 */
    int  seek_left;         /* status periods until the seek is over */
    int  toc_index, toc_repeat;
    bool ring_first;        /* the next status is the security ring report */

    u8   status[13], cmd[13];
    int  byte;              /* byte of the exchange under way */
    int  phase;
    u64  at;                /* SH-1 cycle of the next step of the exchange */
    u64  packet_start;
    bool comsync, comreq;   /* line levels as driven, true = asserted (low) */
} cdlle_drive_t;

typedef struct cdlle {
    sh1_t sh1;
    saturn_t *sat;
    u8   dram[0x80000];

    /* YGR, SH-1 side */
    u16  trctl, cdirql, cdirqu, cdmskl, cdmsku, reg0c, reg0e, reg18, reg1a, reg1c;
    u16  cr[4];             /* what the host wrote */
    u16  rr[4];             /* what the host reads */
    /* YGR, host side */
    u16  hirq, hirq_mask;
    u16  fifo[CDLLE_FIFO];
    int  fifo_r, fifo_n;
    /* a sector on its way into the buffer through DMA channel 0 */
    u16  sector[1170];
    int  sector_pos, sector_len;

    cdlle_drive_t drive;

    u16  byte_word;         /* the word a byte read of the data port took */
    bool byte_left;         /* its low byte is still to come */
    u64  data_at;           /* when the detected sector's data starts to flow */
    bool data_pending;
    s64  owed;              /* SH-1 cycles to run (negative: ran ahead) */
    u64  frac;              /* remainder of the clock conversion */
} cdlle_t;

cdlle_t *cdlle_create(saturn_t *sat, const u8 *rom);
void cdlle_destroy(cdlle_t *c);
void cdlle_reset(cdlle_t *c);
void cdlle_tick(cdlle_t *c, int drive_cycles);   /* in cycles of the 320 dot clock */
u32  cdlle_host_read(cdlle_t *c, u32 addr, unsigned size);
void cdlle_host_write(cdlle_t *c, u32 addr, u32 value, unsigned size);
void cdlle_ring_sector(u32 fad, u8 *raw);           /* DISC_SECTOR_SIZE bytes */
/* Save states: the whole board goes after the console's state. Loading
 * keeps what belongs to this run (callbacks, the console it is part of)
 * and refuses a state made with another ROM. */
size_t cdlle_state_size(void);
void cdlle_state_save(const cdlle_t *c, void *out);
bool cdlle_state_load(cdlle_t *c, const void *in);

#endif
