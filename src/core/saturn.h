#ifndef SATON_SATURN_H
#define SATON_SATURN_H

#include "sh2.h"
#include "m68k.h"
#include "disc.h"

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

/* what a controller port has on it */
enum { SMPC_DEV_PAD, SMPC_DEV_NONE, SMPC_DEV_ANALOG, SMPC_DEV_KEYBOARD };

typedef struct smpc {
    u8   ireg[7], oreg[32];
    u8   comreg, sr, sf;
    u8   last_command;     /* last command other than INTBACK, for diagnostics */
    u8   port[6];          /* PDR1, PDR2, DDR1, DDR2, IOSEL, EXLE */
    u8   smem[4];
    u8   region;
    bool dotsel, mshnmi, sndres, cdres, sysres, resd;
    bool intback;          /* peripheral data phase still pending */
    bool first_peripheral;
    int  pending_cmd;      /* -1 when idle */
    s64  timer;
    u16  pad1;             /* port 1 buttons, active low */
    u16  pad2;             /* port 2 buttons, active low */
    u8   dev[2];           /* SMPC_DEV_*: a pad (default on port 1), nothing
                            * (default on port 2) or a multi-controller in
                            * analog mode */
    u8   analog[2][4];     /* analog mode: stick X, Y (128 centred), R and L
                            * triggers (0 at rest) */
    /* the Saturn keyboard: keys held now, one bit each by key code, and
     * what it has told the program so far, see port_data */
    u8   kb[32], kb_told[32];
    u8   kb_locks;         /* Caps, Num and Scroll Lock, as in its third byte */
    u8   kb_last;          /* the key that repeats, 0 = none */
    u8   kb_repeat;        /* reads until it repeats */
} smpc_t;

/* SCU DSP: a small fixed point processor used for geometry maths */
typedef struct scu_dsp {
    u32  program[256];
    u32  md[4][64];        /* data RAM, four pages */
    u8   ct[4];            /* data RAM pointers */
    u8   pc, top, data_addr;
    u16  lop;
    s32  rx, ry;
    s64  p, ac, alu;       /* 48-bit values kept sign extended */
    u32  ra0, wa0;
    bool s, z, c, v, t0, e, ex;
    int  jump;             /* pending delayed jump target, -1 = none */
    bool jump_armed;
} scu_dsp_t;

typedef struct scu {
    scu_dsp_t dsp;
    u32 reg[0x34];         /* 0x00-0xCC, one entry per 32-bit register */
    u32 ims, ist;
    u32 held;              /* sources handed to the master, pending until it takes them */
    int irq_bit;           /* source currently on the master's IRL lines, -1 = none */
    s32 dma_end[3];        /* master cycles until each level's end interrupt, 0 = none */
    s32 t1_left;           /* cycles until timer 1 reaches 0, 0 = not counting */
    bool t0_matched;       /* timer 0 matched at the last HBlank-IN or VBlank-OUT */
    u16  t0_count;         /* timer 0: 0 at VBlank-OUT, one more each HBlank-IN */
} scu_t;

#define VDP2_MAX_W 704
#define VDP2_MAX_H 512 /* two interlaced fields of up to 256 lines */

typedef struct vdp2 {
    u16  reg[0x100];
    int  line, line_cycles, cycles_per_line;
    bool hblank, vblank, odd, pal;
    u64  frame;
    /* Xst, Yst and KAst of rotation parameters A and B as last read from
     * the table, and the line each was read on */
    s64  rp_st[2][3];
    int  rp_v0[2][3];

    bool render;                       /* draw lines into fb (costs time) */
    struct vdp2_worker *worker;        /* thread that draws the lines, if any */
    int  queued;                       /* lines handed to it and not known to be done */
    int  fb_w, fb_h, out_w, out_h;
    u32  fb[VDP2_MAX_W * VDP2_MAX_H];  /* frame being drawn, 0x00RRGGBB */
    u32  out[VDP2_MAX_W * VDP2_MAX_H]; /* last complete frame */
} vdp2_t;

typedef struct vdp1 {
    u16  reg[0x10];
    u8   fb[2][0x40000];   /* two 512x256 16-bit frame buffers */
    int  draw;             /* which one is being drawn; the other is on screen */
    bool manual_change, manual_erase;
    bool erase_pending;    /* the buffer on screen is erased when it leaves it */
    bool vbe_latched;      /* VBE was set at VBlank-OUT: the blanking erases */
    bool changed_early;    /* a manual change was done after VBlank-OUT, before the change point */
    u16  edsr, copr, lopr;
    int  local_x, local_y;
    int  sys_x, sys_y;                 /* system clipping, lower right */
    int  user_x0, user_y0, user_x1, user_y1;
    u64  commands;         /* drawn so far, for statistics */
    u64  spent;            /* pixels walked in the list being drawn */
    u64  clocks;           /* clocks gone by since it started */
    bool busy;             /* a list is being drawn */
    bool list_in_call;
    u32  list_addr, list_ret;
    int  list_count;       /* commands read so far */
} vdp1_t;

#define CD_BLOCKS     200
#define CD_PARTITIONS 24
#define CD_MAX_FILES  256

typedef struct cd_sector {
    u8  data[DISC_SECTOR_SIZE];
    u32 fad;
    u8  fn, cn, sm, ci;    /* mode 2 subheader */
} cd_sector_t;

typedef struct cd_filter {
    u32 fad, range;
    u8  mode, chan, smmask, cimask, fid, smval, cival;
    u8  true_conn, false_conn;
} cd_filter_t;

typedef struct cd_file {
    u32 fad, size;
    u8  unit, gap, fn, attr;
} cd_file_t;

/* CD block, emulated at the command level (no SH-1 firmware). */
#define CD_AUDIO_FIFO (588 * 4) /* sample pairs: four sectors */

typedef struct cdblock {
    disc_t *disc;
    u16  hirq, hirq_mask, cr[4];
    u8   status, options, repcnt, ctrladdr, track, index;
    u8   max_repeat;       /* 0 = play once, 15 = for ever */
    bool audio_skip;       /* audio plays at single speed: every other step is idle */
    s16  cdda[CD_AUDIO_FIFO * 2]; /* samples on their way to the sound chip */
    int  cdda_pos, cdda_len;
    u32  fad, play_fad, play_end;
    bool file_play, buffer_full, host_busy, hold_report;
    u8   cd_conn, last_buffer, auth;
    u8   busy_steps;       /* drive steps left reporting busy after a seek */
    u8   pend_steps;       /* drive steps left before a finished play raises PEND */
    bool pend_efls;        /* and EFLS with it: the play was a file read */
    bool seek_reading;     /* the seek is over, the first sector not read yet: still answering seek */
    s32  seek_hold;        /* master cycles still answering seek after that sector */
    u8   seek_steps;       /* drive steps left seeking before a play starts */
    int  get_size;                         /* bytes handed out per sector */
    int  put_size;                         /* bytes taken per sector written in */
    u8   put_block[CD_BLOCKS];             /* blocks a put fills, in order */
    u32  calc_size;

    cd_filter_t filter[CD_PARTITIONS];
    cd_sector_t block[CD_BLOCKS];
    bool block_used[CD_BLOCKS];
    u8   part[CD_PARTITIONS][CD_BLOCKS];   /* block numbers, in arrival order */
    int  part_count[CD_PARTITIONS];
    int  free_blocks;

    /* data transfer in progress */
    int  xfer;                             /* 0 none, 1 info buffer, 2 sectors */
    u8   info[CD_MAX_FILES * 12];
    u32  info_len, info_pos;
    int  xfer_part, xfer_first, xfer_count, xfer_index;
    u32  xfer_offset, xfer_bytes;
    bool xfer_delete;

    cd_file_t file[CD_MAX_FILES];
    int  nfiles;
    u32  dir_fad, dir_size;    /* the current directory's record */
    u32  first_fid;            /* file id of file[2]: read directory can move it */

    s64  timer;            /* drive cycles to the next sector step */
    u32  clock_frac;       /* CPU cycles not yet turned into drive cycles */
    u64  commands, sectors_read;
    u8   last_command;     /* last command other than Get Status, for diagnostics */
} cdblock_t;

#define SCSP_AUDIO_MAX 4096   /* stereo frames kept for the front end */

typedef struct scsp_slot {
    bool on, reverse;
    bool stopped;          /* loop off and past its end: reads no more, keeps its envelope */
    int  eg_state;         /* 0 attack, 1 decay 1, 2 decay 2, 3 release */
    u32  eg;               /* attenuation, 10.16 fixed point, 0 = loudest */
    u64  phase;            /* sample position, 18 fractional bits */
    u32  lfo;              /* LFO position, one turn in 32 bits */
    u8   lfo_noise;        /* noise wave value, new each 1/256 of a turn */
} scsp_slot_t;

/* SCSP: registers, timers, interrupts and the 32 PCM slots. */
typedef struct scsp {
    scsp_slot_t slot[32];
    u32  noise;
    u32  sous_gen;         /* which half of the sound stack this sample writes */

    /* effect DSP */
    s32  mixs[16];         /* slot sends into the DSP, 20 bit */
    s32  temp[128];        /* work ring, 24 bit */
    s32  mems[32];         /* values read from the delay memory, 24 bit */
    s32  efreg[16];        /* DSP outputs, 16 bit */
    s32  exts[2];          /* external (CD) input, 16 bit */
    u32  dsp_dec;          /* ring position, counts down once per sample */
    int  dsp_steps;        /* program steps worth running, 0 = no program */
    s16  audio[SCSP_AUDIO_MAX * 2]; /* left, right at 44.1 kHz */
    int  audio_len;                 /* frames waiting; the front end resets it */

    u8   reg[0x1000];
    u16  scipd, mcipd;     /* pending interrupts: sound CPU side, main CPU side */
    u8   timer[3];
    u32  timer_div[3];
    bool main_req;         /* level of the request line to the main CPU */
    u32  frac;             /* 16.16 leftover of the SH-2 to 68000 clock ratio */
    s64  debt;             /* 68000 cycles still to run */
    int  sample_cycles;
} scsp_t;

/* The modem in the cartridge slot, see modem.c. */
typedef struct modem {
    u8   ier, lcr, mcr, fcr, scr, dll, dlm, ctrl;
    u8   tx[16], tx_len;   /* the transmit FIFO, first character going out */
    bool thre_irq;         /* the holding register is empty and has not been told */
    bool echo, verbose, quiet;
    s32  tx_busy;          /* cycles until the first character in tx is gone */
    s32  rx_wait;          /* cycles until the next character comes in */
    s32  dialing;          /* cycles until a call gives up, 0 = no call */
    u16  out_head, out_len;/* what the modem has to say */
    u16  rx_ready;         /* of it, what has come in through the line */
    u8   out[256];
    char line[64];         /* the command line being typed */
    u16  line_len;
} modem_t;

/* The whole machine. */
typedef struct saturn {
    sh2_t master, slave;
    bool  slave_on;
    s64   slave_debt;
    bool  slave_running;   /* inside the slave's turn */
    s32   slave_lead;      /* cycles the slave runs on after signalling the master */
    bool  slave_fresh;   /* reset by SSHON and not signalled since */
    int   master_hold;   /* cycles the master is to wait for the bus */
    bool  master_running;  /* inside the master's turn; run_base is the cycle count */
    u64   run_base;        /* of the master up to which pending has been added */
    int   cpu_slice;       /* cycles the master may run before the slave catches up */
    bool  dma_end_off_blank; /* no SCU DMA end just before a VBlank (workaround) */
    int   pending;         /* master CPU cycles the devices have not seen yet */
    int   deadline;        /* how many of them may pile up before they must */

    smpc_t smpc;
    scu_t  scu;
    vdp2_t vdp2;
    vdp1_t vdp1;
    cdblock_t cd;
    struct cdlle *cdlle;   /* the CD block at the chip level, NULL = the command level model */
    scsp_t scsp;
    m68k_t sound_cpu;
    modem_t modem;

    u8 bios[SAT_BIOS_SIZE];
    u8 wram_lo[SAT_WRAM_SIZE];
    u8 wram_hi[SAT_WRAM_SIZE];
    u8 backup[0x10000];

    u8 sound_ram[0x80000];
    u8 vdp1_vram[0x80000];
    u8 vdp2_vram[0x80000];
    u8 vdp2_cram[0x1000];

    /* the cartridge slot: nothing, an extended RAM cartridge, a game's
     * ROM cartridge, whose contents are kept in cart_ram, or the modem */
    int cart;                  /* SAT_CART_* */
    u8  cart_ram[0x400000];

    bool verbose;
    u64  unmapped_count;
    u32  unmapped_last;    /* address of the last unmapped access */
} saturn_t;

enum { SAT_CART_NONE, SAT_CART_RAM1M, SAT_CART_RAM4M, SAT_CART_ROM, SAT_CART_MODEM };

saturn_t *saturn_create(void);
/* Puts a cartridge in the slot (before the first reset). */
void saturn_set_cart(saturn_t *sat, int cart);
/* Puts a game's ROM cartridge in the slot: a dump of up to 4M, read as
 * it is (big endian). */
bool saturn_load_cart_rom(saturn_t *sat, const char *path, char *err, size_t errcap);
void saturn_destroy(saturn_t *sat);
bool saturn_load_bios(saturn_t *sat, const char *path);
void saturn_reset(saturn_t *sat);
/* The two CPUs take turns. With cpu_slice 0 the slave catches up after
 * every instruction of the master, which is the closest to the console
 * and the slowest. The default lets the master get this many cycles
 * ahead first; it is still the same run every time. A master that
 * writes two things the slave reads a few instructions apart must not
 * do both in one turn: Deroon Dero Dero's master empties the SGL command
 * queue and posts the first command some 40 cycles later, and a slave
 * that saw only the second came in mid-entry and read an argument as a
 * command (64 here lost it; 32 costs some 4 percent). */
#define SAT_CPU_SLICE 32
#define SAT_CAPTURE_SLICE 8 /* while the master answers an FRT input capture */
#define SAT_SIGNAL_LEAD 64 /* slave cycles before the master sees its signal, see turn_of_master */
#define SLAVE_START_HOLD 4000 /* master cycles lost to a slave just started, see SINIT */

/* Save states: the whole machine in a file, to go back to later with the
 * same disc, in a build whose saturn_t has not changed. Called between frames, never in the
 * middle of a turn. The BIOS and the settings of this run (cpu_slice,
 * render, verbose) stay as they are; the backup RAM goes back too. */
bool saturn_state_save(saturn_t *sat, const char *path, char *err, size_t errcap);
bool saturn_state_load(saturn_t *sat, const char *path, char *err, size_t errcap);

int  saturn_step(saturn_t *sat);
/* The same for a whole turn of the master: every instruction it may run
 * before the slave or the devices are due. Returns cycles. */
int  saturn_run(saturn_t *sat);
/* Has saturn_run use translated code for both CPUs from now on. False,
 * and nothing changes, when the platform cannot run such code. */
bool saturn_jit_start(saturn_t *sat); /* one master instruction, returns cycles */

/* hands the devices the cycles they are owed; saturn_step does it when due */
void saturn_sync(saturn_t *sat);
u32  saturn_read(saturn_t *sat, u32 addr, unsigned size);
void saturn_write(saturn_t *sat, u32 addr, u32 value, unsigned size);

/* smpc.c */
void smpc_reset(saturn_t *sat);
u8   smpc_read(saturn_t *sat, u32 addr);
void smpc_write(saturn_t *sat, u32 addr, u8 value);
void smpc_tick(saturn_t *sat, int cycles);

/* modem.c */
void modem_reset(saturn_t *sat);
void modem_tick(saturn_t *sat, int cycles);
bool modem_owns(const saturn_t *sat, u32 addr);
u8   modem_read(saturn_t *sat, u32 addr);
void modem_write(saturn_t *sat, u32 addr, u8 value);

/* scu.c */
void scu_reset(saturn_t *sat);
u32  scu_read(saturn_t *sat, u32 addr, unsigned size);
void scu_write(saturn_t *sat, u32 addr, u32 value, unsigned size);
void scu_raise(saturn_t *sat, int source);
void scu_irq_ack(saturn_t *sat, sh2_t *cpu);
void scu_dma_trigger(saturn_t *sat, int factor);
void scu_slave_irq(saturn_t *sat); /* the slave's IRL after a change of blanking */
void scu_dsp_run(saturn_t *sat, int instructions);
void scu_tick(saturn_t *sat, int cycles);
int  scu_next_event(const saturn_t *sat);

/* scsp.c */
void scsp_init(saturn_t *sat);   /* once, when the machine is made */
void scsp_reset(saturn_t *sat);
void scsp_cpu_reset(saturn_t *sat);  /* SNDON: the 68000 starts from its reset vector */
u32  scsp_read(saturn_t *sat, u32 addr, unsigned size);
void scsp_write(saturn_t *sat, u32 addr, u32 value, unsigned size);
void scsp_tick(saturn_t *sat, int cycles);

/* cdblock.c */
void cdblock_reset(saturn_t *sat);
u32  cdblock_read(saturn_t *sat, u32 addr, unsigned size);
void cdblock_write(saturn_t *sat, u32 addr, u32 value, unsigned size);
void cdblock_tick(saturn_t *sat, int cycles);
/* next pair of CD audio samples for the sound chip, silence when there is none */
void cdblock_audio_sample(saturn_t *sat, s32 *left, s32 *right);

/* vdp1.c */
void vdp1_reset(saturn_t *sat);
u32  vdp1_reg_read(saturn_t *sat, u32 addr, unsigned size);
void vdp1_reg_write(saturn_t *sat, u32 addr, u32 value, unsigned size);
void vdp1_vblank_out(saturn_t *sat);    /* at VBlank-OUT, the start of the last line */
void vdp1_frame_change(saturn_t *sat);  /* the change point: HBlank-IN of the last line */
void vdp1_tick(saturn_t *sat, int cycles);

/* vdp2.c */
void vdp2_reset(saturn_t *sat);
u32  vdp2_reg_read(saturn_t *sat, u32 addr, unsigned size);
void vdp2_reg_write(saturn_t *sat, u32 addr, u32 value, unsigned size);
void vdp2_tick(saturn_t *sat, int cycles);
int  vdp2_active_lines(const vdp2_t *v); /* lines shown: 224, 240 or 256 */
void vdp2_set_clock(saturn_t *sat, bool mode352);
void vdp2_render_line(saturn_t *sat, int line);
/* True when VBlank-IN or VBlank-OUT comes within that many cycles. */
bool vdp2_blank_within(const saturn_t *sat, int cycles);
/* Draws the lines on a thread of their own from now on. False, and
 * nothing changes, when the platform has no threads to give. */
bool vdp2_thread_start(saturn_t *sat);
void vdp2_thread_stop(saturn_t *sat);
/* To be called before anything a line is drawn from changes. */
void vdp2_flush_wait(saturn_t *sat);
static inline void vdp2_flush(saturn_t *sat)
{
    if (sat->vdp2.queued)
        vdp2_flush_wait(sat);
}

#endif
