#ifndef SATON_SATURN_H
#define SATON_SATURN_H

#include "sh2.h"

#define SAT_BIOS_SIZE   0x80000u
#define SAT_WRAM_SIZE   0x100000u

/* SCU interrupt sources, also the bit numbers in IST / IMS */
enum {
    SCU_INT_VBLANK_IN = 0, SCU_INT_VBLANK_OUT, SCU_INT_HBLANK_IN, SCU_INT_TIMER0,
    SCU_INT_TIMER1, SCU_INT_DSP_END, SCU_INT_SOUND_REQ, SCU_INT_SMPC,
    SCU_INT_PAD, SCU_INT_DMA2_END, SCU_INT_DMA1_END, SCU_INT_DMA0_END,
    SCU_INT_DMA_ILLEGAL, SCU_INT_SPRITE_END
};

/* SCU DMA start factors */
enum {
    SCU_DMA_VBLANK_IN = 0, SCU_DMA_VBLANK_OUT, SCU_DMA_HBLANK_IN, SCU_DMA_TIMER0,
    SCU_DMA_TIMER1, SCU_DMA_SOUND_REQ, SCU_DMA_SPRITE_END, SCU_DMA_DIRECT
};

typedef struct smpc {
    u8   ireg[7], oreg[32];
    u8   comreg, sr, sf;
    u8   port[6];          /* PDR1, PDR2, DDR1, DDR2, IOSEL, EXLE */
    u8   smem[4];
    u8   region;
    bool dotsel, mshnmi, sndres, cdres, sysres, resd;
    bool intback;          /* peripheral data phase still pending */
    bool first_peripheral;
    int  pending_cmd;      /* -1 when idle */
    s64  timer;
    u16  pad1;             /* port 1 digital pad, active low */
} smpc_t;

typedef struct scu {
    u32 reg[0x34];         /* 0x00-0xCC, one entry per 32-bit register */
    u32 ims, ist;
    int irq_bit;           /* source currently on the master's IRL lines, -1 = none */
    u8  slave_pending;     /* bit 0 HBLANK, bit 1 VBLANK */
} scu_t;

#define VDP2_MAX_W 704
#define VDP2_MAX_H 256

typedef struct vdp2 {
    u16  reg[0x100];
    int  line, line_cycles, cycles_per_line;
    bool hblank, vblank, odd, pal;
    u64  frame;

    bool render;                       /* draw lines into fb (costs time) */
    int  fb_w, fb_h, out_w, out_h;
    u32  fb[VDP2_MAX_W * VDP2_MAX_H];  /* frame being drawn, 0x00RRGGBB */
    u32  out[VDP2_MAX_W * VDP2_MAX_H]; /* last complete frame */
} vdp2_t;

typedef struct vdp1 {
    u16  reg[0x10];
    u8   fb[2][0x40000];   /* two 512x256 16-bit frame buffers */
    int  draw;             /* which one is being drawn; the other is on screen */
    bool manual_change, manual_erase;
    u16  edsr, copr, lopr;
    int  local_x, local_y;
    int  sys_x, sys_y;                 /* system clipping, lower right */
    int  user_x0, user_y0, user_x1, user_y1;
    u64  commands;         /* drawn so far, for statistics */
} vdp1_t;

/* The whole machine. */
typedef struct saturn {
    sh2_t master, slave;
    bool  slave_on;
    s64   slave_debt;

    smpc_t smpc;
    scu_t  scu;
    vdp2_t vdp2;
    vdp1_t vdp1;

    u8 bios[SAT_BIOS_SIZE];
    u8 wram_lo[SAT_WRAM_SIZE];
    u8 wram_hi[SAT_WRAM_SIZE];
    u8 backup[0x10000];

    u8 sound_ram[0x80000];
    u8 vdp1_vram[0x80000];
    u8 vdp2_vram[0x80000];
    u8 vdp2_cram[0x1000];

    /* Stubs: raw register storage only */
    u8 scsp_reg[0x1000];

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

/* smpc.c */
void smpc_reset(saturn_t *sat);
u8   smpc_read(saturn_t *sat, u32 addr);
void smpc_write(saturn_t *sat, u32 addr, u8 value);
void smpc_tick(saturn_t *sat, int cycles);

/* scu.c */
void scu_reset(saturn_t *sat);
u32  scu_read(saturn_t *sat, u32 addr, unsigned size);
void scu_write(saturn_t *sat, u32 addr, u32 value, unsigned size);
void scu_raise(saturn_t *sat, int source);
void scu_irq_ack(saturn_t *sat, sh2_t *cpu);
void scu_dma_trigger(saturn_t *sat, int factor);
void scu_slave_irq(saturn_t *sat, unsigned bit);

/* vdp1.c */
void vdp1_reset(saturn_t *sat);
u32  vdp1_reg_read(saturn_t *sat, u32 addr, unsigned size);
void vdp1_reg_write(saturn_t *sat, u32 addr, u32 value, unsigned size);
void vdp1_frame_start(saturn_t *sat); /* called at VBLANK OUT */

/* vdp2.c */
void vdp2_reset(saturn_t *sat);
u32  vdp2_reg_read(saturn_t *sat, u32 addr, unsigned size);
void vdp2_reg_write(saturn_t *sat, u32 addr, u32 value, unsigned size);
void vdp2_tick(saturn_t *sat, int cycles);
void vdp2_set_clock(saturn_t *sat, bool mode352);
void vdp2_render_line(saturn_t *sat, int line);

#endif
