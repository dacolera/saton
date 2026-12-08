/* VDP2: registers and video timing. Rendering lives in vdp2_render.c. */
#include "saturn.h"

#include <string.h>

enum { REG_TVMD = 0x00 / 2, REG_TVSTAT = 0x04 / 2, REG_HCNT = 0x08 / 2, REG_VCNT = 0x0A / 2 };

#define LINES_NTSC 263
#define LINES_PAL  313

static int active_lines(const vdp2_t *v)
{
    switch ((v->reg[REG_TVMD] >> 4) & 3) {
    case 0:  return 224;
    case 1:  return 240;
    default: return v->pal ? 256 : 240;
    }
}

static u16 reg_read(saturn_t *sat, unsigned idx)
{
    vdp2_t *v = &sat->vdp2;
    switch (idx) {
    case REG_TVSTAT: {
        bool display = (v->reg[REG_TVMD] & 0x8000) != 0;
        return (u16)(((v->vblank || !display) ? 8 : 0) | (v->hblank ? 4 : 0) |
                     (v->odd ? 2 : 0) | (v->pal ? 1 : 0));
    }
    case REG_HCNT: return (u16)((v->line_cycles / 4) << 1);
    case REG_VCNT: return (u16)v->line;
    default:       return v->reg[idx];
    }
}

u32 vdp2_reg_read(saturn_t *sat, u32 addr, unsigned size)
{
    unsigned idx = (addr & 0x1FE) >> 1;
    if (size == 4)
        return ((u32)reg_read(sat, idx) << 16) | reg_read(sat, (idx + 1) & 0xFF);
    u16 v = reg_read(sat, idx);
    if (size == 2)
        return v;
    return (addr & 1) ? (v & 0xFF) : (v >> 8);
}

void vdp2_reg_write(saturn_t *sat, u32 addr, u32 value, unsigned size)
{
    vdp2_t *v = &sat->vdp2;
    unsigned idx = (addr & 0x1FE) >> 1;

    if (size == 4) {
        v->reg[idx] = (u16)(value >> 16);
        v->reg[(idx + 1) & 0xFF] = (u16)value;
    } else if (size == 2) {
        v->reg[idx] = (u16)value;
    } else if (addr & 1) {
        v->reg[idx] = (u16)((v->reg[idx] & 0xFF00) | (value & 0xFF));
    } else {
        v->reg[idx] = (u16)((v->reg[idx] & 0x00FF) | ((value & 0xFF) << 8));
    }
}

void vdp2_set_clock(saturn_t *sat, bool mode352)
{
    /* 427 or 455 dots per line, four CPU cycles per dot */
    sat->vdp2.cycles_per_line = mode352 ? 1820 : 1708;
}

void vdp2_tick(saturn_t *sat, int cycles)
{
    vdp2_t *v = &sat->vdp2;
    int hblank_start = v->cycles_per_line * 3 / 4;

    v->line_cycles += cycles;

    if (!v->hblank && v->line_cycles >= hblank_start) {
        v->hblank = true;
        if (v->render && v->line < active_lines(v))
            vdp2_render_line(sat, v->line);
        scu_raise(sat, SCU_INT_HBLANK_IN);
        scu_slave_irq(sat, 0);
        scu_dma_trigger(sat, SCU_DMA_HBLANK_IN);
        /* SCU timer 0 counts lines */
        if ((sat->scu.reg[0x98 / 4] & 1) && (u32)v->line == (sat->scu.reg[0x90 / 4] & 0x3FF)) {
            scu_raise(sat, SCU_INT_TIMER0);
            scu_dma_trigger(sat, SCU_DMA_TIMER0);
        }
    }

    if (v->line_cycles >= v->cycles_per_line) {
        v->line_cycles -= v->cycles_per_line;
        v->hblank = false;
        v->line++;

        if (v->line == active_lines(v)) {
            v->vblank = true;
            if (v->render) {
                memcpy(v->out, v->fb, sizeof v->out);
                v->out_w = v->fb_w;
                v->out_h = v->line;
            }
            scu_raise(sat, SCU_INT_VBLANK_IN);
            scu_slave_irq(sat, 1);
            scu_dma_trigger(sat, SCU_DMA_VBLANK_IN);
        } else if (v->line >= (v->pal ? LINES_PAL : LINES_NTSC)) {
            v->line = 0;
            v->vblank = false;
            v->odd = !v->odd;
            v->frame++;
            vdp1_frame_start(sat);
            /* Stand-in for the sound CPU, which is not emulated yet: the BIOS
             * and most games hand commands to the 68000 sound driver through
             * sound RAM at 0x700 and wait for it to clear the command byte.
             * Acknowledge them so the main CPU does not wait forever. To be
             * removed once the 68000 and the SCSP exist. */
            memset(&sat->sound_ram[0x700], 0, 0x80);
            scu_raise(sat, SCU_INT_VBLANK_OUT);
            scu_dma_trigger(sat, SCU_DMA_VBLANK_OUT);
        }
    }
}

void vdp2_reset(saturn_t *sat)
{
    vdp2_t *v = &sat->vdp2;
    bool pal = v->pal, render = v->render;
    memset(v, 0, sizeof *v);
    v->pal = pal;
    v->render = render;
    vdp2_set_clock(sat, false);
}
