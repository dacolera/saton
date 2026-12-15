/* Sega Saturn machine: memory map and CPU wiring. */
#include "saturn.h"
#include "cdlle.h"
#include "hal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Finds the backing storage for a 27-bit bus address.
 *
 *   0000000-00FFFFF  BIOS ROM (512K)
 *   0100000-017FFFF  SMPC
 *   0180000-01FFFFF  backup RAM
 *   0200000-02FFFFF  low work RAM (1M)
 *   1000000-1FFFFFF  MINIT / SINIT (write only, handled apart)
 *   5A00000-5AFFFFF  sound RAM        5B00000-5BFFFFF  SCSP registers
 *   5C00000-5C7FFFF  VDP1 VRAM        5C80000-5CFFFFF  VDP1 framebuffer
 *   5D00000-5D7FFFF  VDP1 registers
 *   5E00000-5EFFFFF  VDP2 VRAM        5F00000-5F7FFFF  VDP2 colour RAM
 *   5F80000-5FBFFFF  VDP2 registers   5FE0000-5FEFFFF  SCU registers
 *   6000000-7FFFFFF  high work RAM (1M, mirrored)
 *
 *   5800000-58FFFFF  CD block (handled apart)
 *
 * The cartridge slot, with an extended RAM cartridge in it:
 *
 *   2400000-27FFFFF  4M cartridge RAM
 *   2400000-247FFFF  1M cartridge: first half    2600000-267FFFF  second half
 *   4FFFFFF          cartridge ID byte (handled apart): 5A = 1M, 5C = 4M
 *
 * With a game's ROM cartridge in it (King of Fighters '95, Ultraman):
 *
 *   2000000-23FFFFF  the ROM, read only, repeated over the 4M when smaller
 *   4FFFFFF          no ID: reads all ones, like an empty slot
 *
 * Without a cartridge, or elsewhere in the slot, reads give all ones. */
static u8 *region(saturn_t *sat, u32 addr, u32 *mask, bool *read_only)
{
    *read_only = false;
    if (addr >= 0x06000000) { *mask = SAT_WRAM_SIZE - 1; return sat->wram_hi; }
    if (addr <  0x00100000) { *mask = SAT_BIOS_SIZE - 1; *read_only = true; return sat->bios; }
    if (addr <  0x00180000) return NULL; /* SMPC, handled apart */
    if (addr <  0x00200000) { *mask = 0xFFFF;  return sat->backup; }
    if (addr <  0x00300000) { *mask = SAT_WRAM_SIZE - 1; return sat->wram_lo; }
    if (addr >= 0x02000000 && addr < 0x02400000 && sat->cart == SAT_CART_ROM) {
        *mask = 0x3FFFFF;
        *read_only = true;
        return sat->cart_ram;
    }
    if (addr >= 0x02400000 && addr < 0x02800000) {
        if (sat->cart == SAT_CART_RAM4M) { *mask = 0x3FFFFF; return sat->cart_ram; }
        if (sat->cart == SAT_CART_RAM1M && (addr & 0x180000) == 0) {
            *mask = 0x7FFFF;
            return sat->cart_ram + ((addr >> 21) & 1) * 0x80000;
        }
        return NULL;
    }
    if (addr <  0x05A00000) return NULL;
    /* 512 KB of sound RAM; above it the space of a second chip the
     * console does not have, see SOUND_HOLE */
    if (addr <  0x05A80000) { *mask = 0x7FFFF; return sat->sound_ram; }
    if (addr <  0x05B00000) return NULL;
    if (addr <  0x05C00000) return NULL; /* SCSP, handled apart */
    if (addr <  0x05C80000) { *mask = 0x7FFFF; return sat->vdp1_vram; }
    if (addr <  0x05D00000) { *mask = 0x3FFFF; return sat->vdp1.fb[sat->vdp1.draw]; }
    if (addr <  0x05E00000) return NULL;
    if (addr <  0x05F00000) { *mask = 0x7FFFF; return sat->vdp2_vram; }
    if (addr <  0x05F80000) { *mask = 0xFFF;   return sat->vdp2_cram; }
    return NULL; /* VDP2 and SCU registers are handled apart */
}

static void unmapped(saturn_t *sat, const char *what, u32 addr, unsigned size)
{
    sat->unmapped_count++;
    sat->unmapped_last = addr;
    if (sat->verbose && sat->unmapped_count <= 64)
        hal_log("[bus] unmapped %s%u at %08X (master pc=%08X)",
                what, size * 8, (unsigned)addr, (unsigned)sat->master.pc);
}

/* ---- device time -------------------------------------------------------------
 *
 * The devices do not have to be advanced after every CPU instruction. The
 * cycles the master CPU runs are added up and handed to them in one go,
 * no later than the next moment one of them has something to do: the start
 * of the horizontal blanking or the end of the line, the next sector of
 * the drive, the end of an SMPC command. The sound side gets a short
 * slice of its own so that the 68000 never falls far behind.
 *
 * Whenever a CPU touches a device the cycles owed are paid first, so the
 * device is seen exactly where it would be, and the next instruction
 * settles again, since the access may have changed what comes next. */

#define SOUND_SLICE 256 /* master CPU cycles */

void saturn_sync(saturn_t *sat)
{
    int c = sat->pending;

    sat->pending = 0;
    if (c) {
        smpc_tick(sat, c);
        if (sat->scu.dsp.ex)
            scu_dsp_run(sat, c);
        cdblock_tick(sat, c);
        if (sat->cart == SAT_CART_MODEM)
            modem_tick(sat, c);
        scu_tick(sat, c);
        vdp1_tick(sat, c);
        scsp_tick(sat, c);
        vdp2_tick(sat, c);
    }

    const vdp2_t *v = &sat->vdp2;
    s64 next = (v->hblank ? v->cycles_per_line : v->cycles_per_line * 3 / 4) - v->line_cycles;
    if (next > SOUND_SLICE)
        next = SOUND_SLICE;
    /* the drive counts in cycles of the 320 dot clock */
    s64 cd_next = v->cycles_per_line == 1708 ? sat->cd.timer
                : (sat->cd.timer * v->cycles_per_line + 1707) / 1708;
    if (cd_next < next)
        next = cd_next;
    if (sat->smpc.pending_cmd >= 0 && sat->smpc.timer < next)
        next = sat->smpc.timer;
    int dma_next = scu_next_event(sat);
    if (dma_next < next)
        next = dma_next;
    if (sat->scu.dsp.ex) /* the DSP runs alongside the CPU, instruction by instruction */
        next = 1;
    sat->deadline = next < 1 ? 1 : (int)next;
}

/* A CPU is about to touch a device. */
static inline void device_access(saturn_t *sat)
{
    if (sat->master_running) {
        /* the instructions of this turn that are over count as well, and
         * the turn ends here: what is due next is about to change */
        sat->pending += (int)(sat->master.cycles - sat->run_base);
        sat->run_base = sat->master.cycles;
        sh2_stop(&sat->master);
    }
    if (sat->pending)
        saturn_sync(sat);
    sat->deadline = 0;
}

/* Everything that is not plain memory: the SMPC, and from the CD block up
 * all but the video memories, which nothing looks at between events. */
static inline bool is_device(u32 addr)
{
    if (addr >= 0x05800000)
        return !(addr >= 0x05C00000 && addr < 0x05D00000) && !(addr >= 0x05E00000 && addr < 0x05F80000);
    return addr >= 0x00100000 && addr < 0x00180000;
}

/* Whether an access touches a register of the modem. */
static bool modem_area(const saturn_t *sat, u32 addr, unsigned size)
{
    for (unsigned i = 0; i < size; i++)
        if (modem_owns(sat, addr + i))
            return true;
    return false;
}

u32 saturn_read(saturn_t *sat, u32 addr, unsigned size)
{
    u32 mask;
    bool ro;
    addr &= 0x07FFFFFF & ~(u32)(size - 1);

    if (addr < 0x06000000 && is_device(addr))
        device_access(sat);

    if (addr >= 0x00100000 && addr < 0x00180000)
        return smpc_read(sat, addr);
    if (sat->cart == SAT_CART_MODEM && modem_area(sat, addr, size)) {
        u32 v = 0;
        for (unsigned i = 0; i < size; i++)
            v = v << 8 | (modem_owns(sat, addr + i) ? modem_read(sat, addr + i) : 0xFF);
        return v;
    }
    if (addr >= 0x05800000 && addr < 0x05900000)
        return cdblock_read(sat, addr, size);
    if (addr >= 0x05B00000 && addr < 0x05C00000)
        return scsp_read(sat, addr, size);
    if (addr >= 0x05A80000 && addr < 0x05B00000)
        return 0; /* SOUND_HOLE */
    if (addr >= 0x05D00000 && addr < 0x05D80000)
        return vdp1_reg_read(sat, addr, size);
    if (addr >= 0x05F80000 && addr < 0x05FC0000)
        return vdp2_reg_read(sat, addr, size);
    if (addr >= 0x05FE0000 && addr < 0x05FF0000)
        return scu_read(sat, addr, size);
    if (addr >= 0x04000000 && addr < 0x05000000) { /* cartridge ID in the last byte */
        u32 all = 0xFFFFFFFFu >> (32 - size * 8);
        if (addr + size == 0x05000000 && (sat->cart == SAT_CART_RAM1M || sat->cart == SAT_CART_RAM4M))
            return (all & ~0xFFu) | (sat->cart == SAT_CART_RAM4M ? 0x5C : 0x5A);
        return all;
    }

    u8 *p = region(sat, addr, &mask, &ro);
    if (!p) {
        unmapped(sat, "read", addr, size);
        return 0xFFFFFFFFu >> (32 - size * 8);
    }
    return be_read(p + (addr & mask), size);
}

void saturn_write(saturn_t *sat, u32 addr, u32 value, unsigned size)
{
    u32 mask;
    bool ro;
    addr &= 0x07FFFFFF & ~(u32)(size - 1);

    if (addr < 0x06000000 && is_device(addr))
        device_access(sat);

    /* MINIT / SINIT: each CPU pokes the other one's FRT input capture pin */
    if (addr >= 0x01000000 && addr < 0x02000000) {
        /* The first signal to a slave just turned on hands it the work
         * it starts with, and programs rely on the master losing the bus
         * to it for a while then: the slave copies and clears memory in
         * tight loops, and the master's next writes land after them. SGL
         * programs put a table the slave fills right under the command
         * queue and write the next command while it fills; written at
         * once, the command is wiped and the program waits forever. The
         * buses are not shared cycle by cycle here, so the master waits
         * the time those loops take, once. */
        if (addr < 0x01800000 && sat->slave_fresh) {
            sat->slave_fresh = false;
            sat->master_hold = SLAVE_START_HOLD;
        }
        if (addr >= 0x01800000 && sat->slave_running)
            sat->slave_lead = SAT_SIGNAL_LEAD;
        sh2_frt_input_capture(addr < 0x01800000 ? &sat->slave : &sat->master);
        return;
    }
    if (addr >= 0x00100000 && addr < 0x00180000) {
        smpc_write(sat, addr, (u8)value);
        return;
    }
    if (sat->cart == SAT_CART_MODEM && modem_area(sat, addr, size)) {
        for (unsigned i = 0; i < size; i++)
            if (modem_owns(sat, addr + i))
                modem_write(sat, addr + i, (u8)(value >> (8 * (size - 1 - i))));
        return;
    }
    if (addr >= 0x05800000 && addr < 0x05900000) {
        cdblock_write(sat, addr, value, size);
        return;
    }
    if (addr >= 0x05B00000 && addr < 0x05C00000) {
        scsp_write(sat, addr, value, size);
        return;
    }
    /* SOUND_HOLE: the sound RAM is not mirrored above its 512 KB. BlackFire
     * copies its sound driver with a transfer of 1 MB (a count of 0), and
     * the upper half would have written over the driver. */
    if (addr >= 0x05A80000 && addr < 0x05B00000)
        return;
    if (addr >= 0x05D00000 && addr < 0x05D80000) {
        vdp1_reg_write(sat, addr, value, size);
        return;
    }
    if (addr >= 0x05F80000 && addr < 0x05FC0000) {
        vdp2_reg_write(sat, addr, value, size);
        return;
    }
    if (addr >= 0x05FE0000 && addr < 0x05FF0000) {
        scu_write(sat, addr, value, size);
        return;
    }

    u8 *p = region(sat, addr, &mask, &ro);
    if (!p) {
        unmapped(sat, "write", addr, size);
        return;
    }
    if (ro)
        return;
    if (p == sat->vdp2_vram || p == sat->vdp2_cram)
        vdp2_flush(sat); /* lines not drawn yet must not see this */
    else if (sat->master.jit && (p == sat->wram_lo || p == sat->wram_hi))
        sh2_jit_touch(sat->master.jit, addr); /* there may be translated code for this */
    be_write(p + (addr & mask), value, size);
}

static u32 bus_read(void *ctx, u32 addr, unsigned size)
{
    return saturn_read(ctx, addr, size);
}

static void bus_write(void *ctx, u32 addr, u32 value, unsigned size)
{
    saturn_write(ctx, addr, value, size);
}

static void bus_irq_ack(void *ctx, sh2_t *cpu, unsigned level)
{
    (void)level;
    scu_irq_ack(ctx, cpu);
}

/* ---- bus time ----------------------------------------------------------
 *
 * What an access of the SH-2 past its cache costs, in its own cycles. High
 * work RAM is SDRAM on the 32 bit bus: a read waits about 7 cycles, a write
 * goes into a buffer and lets the CPU go on after 2. Low work RAM and the
 * BIOS ROM sit on 16 bits: each half of a longword is a read of 7 and 8
 * cycles. The devices behind the SCU are slower still, the B bus ones the
 * most: reading the VDP1 takes some 28 cycles, the VDP2 40 and the sound
 * chip 48, while a write is queued and holds the CPU for the time the bus
 * stays busy with it.
 *
 * Only the memories are charged for now. With the device times too, some
 * thirty discs that ran stopped on a black screen (House of the Dead,
 * Bomberman Wars, Blast Wind, Chaos Control Remix and others): SGL
 * programs where master and slave meet on the command queue and the
 * frame flags, and the slave, slower, no longer got there in time. The
 * two CPUs do not share the bus cycle by cycle here, which is what such
 * programs need to see the timing they were made for. */
static void page_costs(sh2_bus_t *bus, int first, int last, u8 r, u8 w, u8 fetch, bool narrow)
{
    for (int i = first; i <= last; i++) {
        bus->rcost[0][i] = bus->rcost[1][i] = r;
        bus->rcost[2][i] = narrow ? (u8)(2 * r) : r;
        bus->wcost[0][i] = bus->wcost[1][i] = w;
        bus->wcost[2][i] = narrow ? (u8)(2 * w) : w;
        bus->fcost[i] = fetch;
    }
}

static void bus_costs(sh2_bus_t *bus)
{
    page_costs(bus, 0x00, 0x01, 0, 0, 0, true);      /* BIOS ROM */
    page_costs(bus, 0x04, 0x05, 0, 0, 0, true);      /* low work RAM: not yet, see cache_fill_cycles */
    page_costs(bus, 0x40, 0x47, 10, 10, 10, true);   /* cartridge ROM */
    page_costs(bus, 0x48, 0x4F, 10, 10, 10, true);   /* cartridge RAM */
    page_costs(bus, 0xC0, 0xFF, 7, 2, 4, false);     /* high work RAM: 7 for two instructions */
    bus->cost = NULL; /* devices: see above */
}

saturn_t *saturn_create(void)
{
    saturn_t *sat = calloc(1, sizeof(*sat));
    if (!sat)
        return NULL;

    sat->cpu_slice = SAT_CPU_SLICE;

    sh2_bus_t bus = { .ctx = sat, .read = bus_read, .write = bus_write, .irq_ack = bus_irq_ack };

    /* plain memory the CPUs reach without going through the bus functions:
     * the BIOS (512K, read only), low work RAM and high work RAM with its
     * mirrors up to the end of the space */
    bus.rpage[0] = bus.rpage[1] = sat->bios;
    for (int i = 0; i < 2; i++)
        bus.rpage[4 + i] = bus.wpage[4 + i] = sat->wram_lo + i * 0x80000;
    for (int i = 0xC0; i < 0x100; i++)
        bus.rpage[i] = bus.wpage[i] = sat->wram_hi + (i & 1) * 0x80000;
    bus_costs(&bus);
    sh2_init(&sat->master, &bus, false);
    sh2_init(&sat->slave, &bus, true);
    scsp_init(sat); /* a state may be loaded without a reset first */
    sat->smpc.dev[1] = SMPC_DEV_NONE;
    return sat;
}

/* The CPUs reach the cartridge RAM directly too, like work RAM. */
void saturn_set_cart(saturn_t *sat, int cart)
{
    sh2_t *cpu[2] = { &sat->master, &sat->slave };

    sat->cart = cart;
    for (int c = 0; c < 2; c++)
        for (int i = 0x40; i < 0x50; i++) {
            u8 *p = NULL;
            if (i < 0x48) { /* the ROM area: read only, writes go the slow way and are dropped */
                cpu[c]->bus.rpage[i] = cart == SAT_CART_ROM ? sat->cart_ram + (i - 0x40) * 0x80000 : NULL;
                cpu[c]->bus.wpage[i] = NULL;
                continue;
            }
            if (cart == SAT_CART_RAM4M)
                p = sat->cart_ram + (i - 0x48) * 0x80000;
            else if (cart == SAT_CART_RAM1M && (i == 0x48 || i == 0x4C))
                p = sat->cart_ram + (i == 0x4C) * 0x80000;
            cpu[c]->bus.rpage[i] = cpu[c]->bus.wpage[i] = p;
        }
}

bool saturn_load_cart_rom(saturn_t *sat, const char *path, char *err, size_t errcap)
{
    hal_file_t *f = hal_file_open(path, err, errcap);
    if (!f)
        return false;
    int64_t size = hal_file_size(f);
    bool ok = size > 0 && size <= (int64_t)sizeof sat->cart_ram
              && hal_file_read(f, 0, sat->cart_ram, (size_t)size);
    hal_file_close(f);
    if (!ok) {
        snprintf(err, errcap, "%s: not a ROM cartridge dump of up to 4M", path);
        return false;
    }
    /* a smaller ROM shows up again and again over the area */
    for (size_t at = (size_t)size; at < sizeof sat->cart_ram; at += (size_t)size)
        memcpy(sat->cart_ram + at, sat->cart_ram,
               sizeof sat->cart_ram - at < (size_t)size ? sizeof sat->cart_ram - at : (size_t)size);
    saturn_set_cart(sat, SAT_CART_ROM);
    return true;
}

void saturn_destroy(saturn_t *sat)
{
    if (sat) {
        sh2_jit_destroy(sat->master.jit);
        vdp2_thread_stop(sat);
        disc_close(sat->cd.disc);
    }
    free(sat);
}

bool saturn_load_bios(saturn_t *sat, const char *path)
{
    char err[160];
    hal_file_t *f = hal_file_open(path, err, sizeof err);
    if (!f)
        return false;
    bool ok = hal_file_read(f, 0, sat->bios, SAT_BIOS_SIZE);
    if (sat->master.jit)
        sh2_jit_flush(sat->master.jit); /* code translated from the old contents is no good */
    hal_file_close(f);
    return ok;
}

void saturn_reset(saturn_t *sat)
{
    sat->slave_on = false; /* the slave stays off until SMPC turns it on */
    sat->slave_debt = 0;
    sat->pending = sat->deadline = 0;
    sh2_reset(&sat->master);
    sh2_reset(&sat->slave);
    smpc_reset(sat);
    scu_reset(sat);
    modem_reset(sat);
    vdp2_reset(sat);
    vdp1_reset(sat);
    cdblock_reset(sat);
    scsp_reset(sat);
}

/* One turn of the master, then the slave and the devices if they are due.
 * whole: the master runs every instruction that fits before the slave or
 * the devices are due, otherwise a single one. */
static inline int turn_of_master(saturn_t *sat, bool whole)
{
    /* A CPU that is only waiting does not have to be run: the master's
     * whole turns of a wait loop that fit before the devices are next due
     * go by at once, and so do the slave's inside the time it is owed. */
    int cyc, add, turn = sh2_idle_cycles(&sat->master);
    /* The slave runs behind the master, so it sees what the master wrote
     * up to a slice early. While the master answers the FRT input capture
     * interrupt, the way the CPUs signal each other, the two keep close:
     * Gungriffon's master hands the slave a command in it and only then
     * clears the capture flag, and a slave a slice behind could finish
     * the command and signal again before that, a signal then lost.
     * The same holds the other way: Die Hard Trilogy's slave reads a flag
     * and then a function from a table in its capture interrupt, while
     * the master may clear both before it turns the slave off. A slice
     * ahead, the master cleared the table between the two reads, and the
     * slave called address 0. */
    bool capture = sat->master.in_capture || (sat->slave_on && sat->slave.in_capture);
    int slice = capture && sat->cpu_slice > SAT_CAPTURE_SLICE
              ? SAT_CAPTURE_SLICE : sat->cpu_slice;
    int room = sat->deadline - sat->pending - 1;

    unsigned turns = turn && room >= turn ? (unsigned)(room / turn) : 0;

    if (turns && turns > sh2_idle_limit(&sat->master))
        turns = sh2_idle_limit(&sat->master);
    if (turns) {
        cyc = (int)turns * turn;
        sh2_idle_skip(&sat->master, turns);
        add = cyc;
    } else if (whole) {
        int budget = sat->deadline - sat->pending;

        if (sat->slave_on && slice - sat->slave_debt < budget)
            budget = (int)(slice - sat->slave_debt);
        sat->run_base = sat->master.cycles;
        sat->master_running = true;
        cyc = sh2_run(&sat->master, budget);
        sat->master_running = false;
        add = (int)(sat->master.cycles - sat->run_base); /* the rest was added on the way */
    } else {
        cyc = sh2_step(&sat->master);
        add = cyc;
    }
    if (sat->master_hold) {
        cyc += sat->master_hold;
        add += sat->master_hold;
        sat->master.cycles += (u64)sat->master_hold;
        sat->master_hold = 0;
    }
    if (sat->slave_on) {
        sat->slave_debt += cyc;
        /* once the master is a slice ahead the slave runs all it is owed */
        sat->slave_running = true;
        if (sat->slave_debt >= slice)
        while (sat->slave_debt > 0) {
            turn = sh2_idle_cycles(&sat->slave);
            unsigned n = turn ? (unsigned)((sat->slave_debt + turn - 1) / turn) : 0;
            if (n && n > sh2_idle_limit(&sat->slave))
                n = sh2_idle_limit(&sat->slave);
            if (n) {
                sh2_idle_skip(&sat->slave, n);
                sat->slave_debt -= (s64)n * turn;
            } else if (whole) {
                sat->slave_debt -= sh2_run(&sat->slave, (int)sat->slave_debt);
            } else {
                sat->slave_debt -= sh2_step(&sat->slave);
            }
        }
        /* The master needs some time to see a signal from the slave and
         * answer it, and the slave goes on meanwhile. Run in turns, the
         * master would answer before the slave's next instruction: Race
         * Drivin's slave signals that a job is done and then clears the
         * job's slot, and the master's next job, written in between, was
         * cleared with it. */
        while (sat->slave_lead > 0) {
            int n = whole ? sh2_run(&sat->slave, sat->slave_lead) : sh2_step(&sat->slave);
            sat->slave_lead = n < sat->slave_lead ? sat->slave_lead - n : 0;
            sat->slave_debt -= n;
        }
        sat->slave_running = false;
    }
    sat->pending += add;
    if (sat->pending >= sat->deadline)
        saturn_sync(sat);
    return cyc;
}

/* ---- save states --------------------------------------------------------
 * The file is a header and then saturn_t as it lies in memory. A build
 * where the structure changed size refuses it; one where only the code
 * changed takes it, which is the point: fix, rebuild, load the state the
 * problem showed up in. It also belongs to the disc it was made with. */

#define STATE_MAGIC   "SATONSTA"
#define STATE_VERSION 1

typedef struct {
    char magic[8];
    u32  version;
    u32  size;          /* sizeof(saturn_t) */
    u32  disc;          /* mark of the disc: its first data sector */
    u64  frame;
} state_header_t;

static u32 fnv(const void *p, size_t n, u32 h)
{
    const u8 *b = p;
    while (n--)
        h = (h ^ *b++) * 16777619u;
    return h;
}

static u32 disc_mark(saturn_t *sat)
{
    static u8 sec[2352];
    if (!sat->cd.disc || !disc_read_sector(sat->cd.disc, 150, sec))
        return 0;
    return fnv(sec, sizeof sec, 2166136261u);
}

bool saturn_state_save(saturn_t *sat, const char *path, char *err, size_t errcap)
{
    vdp2_flush(sat);
    size_t len = sizeof(state_header_t) + sizeof(saturn_t) + (sat->cdlle ? cdlle_state_size() : 0);
    u8 *buf = malloc(len);
    if (!buf) {
        snprintf(err, errcap, "out of memory");
        return false;
    }
    state_header_t h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, STATE_MAGIC, 8);
    h.version = STATE_VERSION;
    h.size = (u32)sizeof(saturn_t);
    h.disc = disc_mark(sat);
    h.frame = sat->vdp2.frame;
    memcpy(buf, &h, sizeof h);
    memcpy(buf + sizeof h, sat, sizeof *sat);
    if (sat->cdlle)
        cdlle_state_save(sat->cdlle, buf + sizeof h + sizeof *sat);
    bool ok = hal_file_save(path, buf, len);
    free(buf);
    if (!ok)
        snprintf(err, errcap, "cannot write %s", path);
    return ok;
}

bool saturn_state_load(saturn_t *sat, const char *path, char *err, size_t errcap)
{
    hal_file_t *f = hal_file_open(path, err, errcap);
    if (!f)
        return false;
    state_header_t h;
    saturn_t *in = NULL;
    void *board = NULL;
    bool ok = false;
    /* a state made with the CD block at the chip level carries its board
     * after the console */
    int64_t base = (int64_t)(sizeof h + sizeof(saturn_t)), lle = (int64_t)cdlle_state_size();
    int64_t size = hal_file_size(f);
    if ((size != base && size != base + lle)
        || !hal_file_read(f, 0, &h, sizeof h) || memcmp(h.magic, STATE_MAGIC, 8)
        || h.version != STATE_VERSION || h.size != sizeof(saturn_t)) {
        snprintf(err, errcap, "%s: not a save state of this version", path);
    } else if ((size == base + lle) != (sat->cdlle != NULL)) {
        snprintf(err, errcap, "%s: made %s a CD block ROM (--cd-rom)", path,
                 sat->cdlle ? "without" : "with");
    } else if (h.disc != disc_mark(sat)) {
        snprintf(err, errcap, "%s: made with another disc", path);
    } else if (!(in = malloc(sizeof *in)) || (sat->cdlle && !(board = malloc((size_t)lle)))) {
        snprintf(err, errcap, "out of memory");
    } else if (!hal_file_read(f, sizeof h, in, sizeof *in)
               || (board && !hal_file_read(f, base, board, (size_t)lle))) {
        snprintf(err, errcap, "%s: cannot read", path);
    } else if (board && !cdlle_state_load(sat->cdlle, board)) {
        snprintf(err, errcap, "%s: made with another CD block ROM", path);
    } else {
        ok = true;
    }
    hal_file_close(f);
    free(board);
    if (!ok) {
        free(in);
        return false;
    }

    vdp2_flush(sat);
    /* what belongs to this run: pointers into it and its settings */
    sh2_bus_t mbus = sat->master.bus, sbus = sat->slave.bus;
    m68k_bus_t snd = sat->sound_cpu.bus;
    sh2_jit_t *jit = sat->master.jit;
    struct vdp2_worker *worker = sat->vdp2.worker;
    disc_t *disc = sat->cd.disc;
    bool render = sat->vdp2.render, verbose = sat->verbose;
    int cart = sat->cart;
    int slice = sat->cpu_slice;
    bool no_hold = sat->dma_end_off_blank;
    struct cdlle *cdlle = sat->cdlle;

    memcpy(in->bios, sat->bios, sizeof in->bios);
    memcpy(sat, in, sizeof *sat);
    free(in);

    sat->master.bus = mbus;
    sat->slave.bus = sbus;
    sat->sound_cpu.bus = snd;
    sat->master.jit = sat->slave.jit = jit;
    sat->master.jit_link = sat->slave.jit_link = 0;
    sat->master.jit_from = sat->slave.jit_from = 0;
    sat->vdp2.worker = worker;
    sat->vdp2.queued = 0;
    sat->cd.disc = disc;
    sat->cdlle = cdlle;
    sat->vdp2.render = render;
    sat->verbose = verbose;
    sat->cpu_slice = slice;
    sat->dma_end_off_blank = no_hold;
    sat->cart = cart; /* the slot of this run; the pages above point to it */
    if (jit)
        sh2_jit_flush(jit); /* translated from what memory held before */
    return true;
}

bool saturn_jit_start(saturn_t *sat)
{
    if (!sat->master.jit)
        sat->master.jit = sat->slave.jit = sh2_jit_create();
    return sat->master.jit != NULL;
}

int saturn_step(saturn_t *sat)
{
    return turn_of_master(sat, false);
}

int saturn_run(saturn_t *sat)
{
    return turn_of_master(sat, true);
}
