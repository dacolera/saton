/* Sega Saturn machine: memory map and CPU wiring. */
#include "saturn.h"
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
 * The cartridge slot is not mapped yet. */
static u8 *region(saturn_t *sat, u32 addr, u32 *mask, bool *read_only)
{
    *read_only = false;
    if (addr >= 0x06000000) { *mask = SAT_WRAM_SIZE - 1; return sat->wram_hi; }
    if (addr <  0x00100000) { *mask = SAT_BIOS_SIZE - 1; *read_only = true; return sat->bios; }
    if (addr <  0x00180000) return NULL; /* SMPC, handled apart */
    if (addr <  0x00200000) { *mask = 0xFFFF;  return sat->backup; }
    if (addr <  0x00300000) { *mask = SAT_WRAM_SIZE - 1; return sat->wram_lo; }
    if (addr <  0x05A00000) return NULL;
    if (addr <  0x05B00000) { *mask = 0x7FFFF; return sat->sound_ram; }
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
    if (sat->verbose && sat->unmapped_count <= 64)
        hal_log("[bus] unmapped %s%u at %08X (master pc=%08X)",
                what, size * 8, (unsigned)addr, (unsigned)sat->master.pc);
}

u32 saturn_read(saturn_t *sat, u32 addr, unsigned size)
{
    u32 mask;
    bool ro;
    addr &= 0x07FFFFFF & ~(u32)(size - 1);

    if (addr >= 0x00100000 && addr < 0x00180000)
        return smpc_read(sat, addr);
    if (addr >= 0x05800000 && addr < 0x05900000)
        return cdblock_read(sat, addr, size);
    if (addr >= 0x05B00000 && addr < 0x05C00000)
        return scsp_read(sat, addr, size);
    if (addr >= 0x05D00000 && addr < 0x05D80000)
        return vdp1_reg_read(sat, addr, size);
    if (addr >= 0x05F80000 && addr < 0x05FC0000)
        return vdp2_reg_read(sat, addr, size);
    if (addr >= 0x05FE0000 && addr < 0x05FF0000)
        return scu_read(sat, addr, size);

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

    /* MINIT / SINIT: each CPU pokes the other one's FRT input capture pin */
    if (addr >= 0x01000000 && addr < 0x02000000) {
        sh2_frt_input_capture(addr < 0x01800000 ? &sat->slave : &sat->master);
        return;
    }
    if (addr >= 0x00100000 && addr < 0x00180000) {
        smpc_write(sat, addr, (u8)value);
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
    if (!ro)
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

saturn_t *saturn_create(void)
{
    saturn_t *sat = calloc(1, sizeof(*sat));
    if (!sat)
        return NULL;

    sh2_bus_t bus = { sat, bus_read, bus_write, bus_irq_ack };
    sh2_init(&sat->master, &bus, false);
    sh2_init(&sat->slave, &bus, true);
    return sat;
}

void saturn_destroy(saturn_t *sat)
{
    if (sat)
        disc_close(sat->cd.disc);
    free(sat);
}

bool saturn_load_bios(saturn_t *sat, const char *path)
{
    char err[160];
    hal_file_t *f = hal_file_open(path, err, sizeof err);
    if (!f)
        return false;
    bool ok = hal_file_read(f, 0, sat->bios, SAT_BIOS_SIZE);
    hal_file_close(f);
    return ok;
}

void saturn_reset(saturn_t *sat)
{
    sat->slave_on = false; /* the slave stays off until SMPC turns it on */
    sat->slave_debt = 0;
    sh2_reset(&sat->master);
    sh2_reset(&sat->slave);
    smpc_reset(sat);
    scu_reset(sat);
    vdp2_reset(sat);
    vdp1_reset(sat);
    cdblock_reset(sat);
    scsp_reset(sat);
}

int saturn_step(saturn_t *sat)
{
    int cyc = sh2_step(&sat->master);
    if (sat->slave_on) {
        sat->slave_debt += cyc;
        while (sat->slave_debt > 0)
            sat->slave_debt -= sh2_step(&sat->slave);
    }
    smpc_tick(sat, cyc);
    if (sat->scu.dsp.ex)
        scu_dsp_run(sat, cyc);
    cdblock_tick(sat, cyc);
    scsp_tick(sat, cyc);
    vdp2_tick(sat, cyc);
    return cyc;
}
