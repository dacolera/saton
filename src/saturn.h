#ifndef SATON_SATURN_H
#define SATON_SATURN_H

#include "sh2.h"

#define SAT_BIOS_SIZE   0x80000u
#define SAT_WRAM_SIZE   0x100000u

/* The whole machine. Only the CPUs and memories are real so far; the other
 * chips are plain register storage so software can at least read back what
 * it wrote. */
typedef struct saturn {
    sh2_t master, slave;
    bool  slave_on;
    s64   slave_debt;

    u8 bios[SAT_BIOS_SIZE];
    u8 wram_lo[SAT_WRAM_SIZE];
    u8 wram_hi[SAT_WRAM_SIZE];
    u8 backup[0x10000];

    u8 sound_ram[0x80000];
    u8 vdp1_vram[0x80000];
    u8 vdp1_fb[0x40000];
    u8 vdp2_vram[0x80000];
    u8 vdp2_cram[0x1000];

    /* Stubs: raw register storage only */
    u8 smpc_reg[0x80];
    u8 scsp_reg[0x1000];
    u8 vdp1_reg[0x20];
    u8 vdp2_reg[0x200];
    u8 scu_reg[0x100];

    bool verbose;
    u64  unmapped_count;
} saturn_t;

saturn_t *saturn_create(void);
void saturn_destroy(saturn_t *sat);
bool saturn_load_bios(saturn_t *sat, const char *path);
void saturn_reset(saturn_t *sat);
int  saturn_step(saturn_t *sat); /* one master instruction, returns cycles */

u32  saturn_read(saturn_t *sat, u32 addr, unsigned size);
void saturn_write(saturn_t *sat, u32 addr, u32 value, unsigned size);

#endif
