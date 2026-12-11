/* VDP2: registers and video timing. Rendering lives in vdp2_render.c. */
#include "saturn.h"
#include "hal.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { REG_TVMD = 0x00 / 2, REG_TVSTAT = 0x04 / 2, REG_HCNT = 0x08 / 2, REG_VCNT = 0x0A / 2 };

#define LINES_NTSC 263
#define LINES_PAL  313

int vdp2_active_lines(const vdp2_t *v)
{
    switch ((v->reg[REG_TVMD] >> 4) & 3) {
    case 0:  return 224;
    case 1:  return 240;
    default: return v->pal ? 256 : 240;
    }
}
#define active_lines vdp2_active_lines

static u16 reg_read(saturn_t *sat, unsigned idx)
{
    vdp2_t *v = &sat->vdp2;
    switch (idx) {
    case REG_TVSTAT: {
        bool display = (v->reg[REG_TVMD] & 0x8000) != 0;
        /* ODD follows the field only in the interlace modes; without
         * interlace it always reads 1 */
        bool odd = (v->reg[REG_TVMD] & 0x80) ? v->odd : true;
        return (u16)(((v->vblank || !display) ? 8 : 0) | (v->hblank ? 4 : 0) |
                     (odd ? 2 : 0) | (v->pal ? 1 : 0));
    }
    case REG_HCNT: return (u16)((v->line_cycles / 4) << 1);
    case REG_VCNT:
        /* double density interlace: the line moves up a bit and bit 0
         * says which field is being shown, 0 for the odd one (the
         * opposite of the ODD bit in TVSTAT) */
        if ((v->reg[REG_TVMD] & 0xC0) == 0xC0)
            return (u16)((v->line << 1) | (v->odd ? 0 : 1));
        /* the exclusive monitor modes count in all ten bits; the others
         * have the line in bits 9 to 1 and bit 0 not valid (ST-058,
         * table 2.4) */
        if (v->reg[REG_TVMD] & 4)
            return (u16)v->line;
        return (u16)(v->line << 1);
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
    vdp2_flush(sat);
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

/* ---- drawing on another thread ---------------------------------------
 *
 * A line is drawn from the registers, the video and colour memory and the
 * sprite frame buffer on display. Handing it to another thread is exact
 * as long as none of that changes before the line is done, so everything
 * that writes to any of it calls vdp2_flush first, which waits for the
 * lines still to be drawn. Programs mostly write during the blanking, when
 * there is nothing to wait for. */

struct vdp2_worker {
    saturn_t     *sat;
    hal_thread_t *thread;
    hal_sem_t    *wake;         /* one post per line handed over */
    int           line[1024];   /* ring of line numbers */
    unsigned      handed;       /* lines handed over so far */
    atomic_uint   done;         /* lines drawn so far */
    atomic_bool   quit;
};

static void worker_main(void *arg)
{
    struct vdp2_worker *w = arg;

    for (;;) {
        hal_sem_wait(w->wake);
        if (atomic_load(&w->quit))
            return;
        unsigned n = atomic_load_explicit(&w->done, memory_order_relaxed);
        vdp2_render_line(w->sat, w->line[n & 1023]);
        atomic_store(&w->done, n + 1);
    }
}

void vdp2_flush_wait(saturn_t *sat)
{
    struct vdp2_worker *w = sat->vdp2.worker;

    /* the lines are short: it is cheaper to stay awake than to sleep */
    for (unsigned spins = 0; atomic_load(&w->done) != w->handed; spins++)
        if (spins > 2000)
            hal_thread_yield();
    sat->vdp2.queued = 0;
}

bool vdp2_thread_start(saturn_t *sat)
{
    struct vdp2_worker *w = calloc(1, sizeof *w);

    if (sat->vdp2.worker || !w) {
        free(w);
        return sat->vdp2.worker != NULL;
    }
    w->sat = sat;
    atomic_init(&w->done, 0);
    atomic_init(&w->quit, false);
    w->wake = hal_sem_create();
    if (w->wake)
        w->thread = hal_thread_start(worker_main, w);
    if (!w->thread) {
        hal_sem_destroy(w->wake);
        free(w);
        return false;
    }
    sat->vdp2.worker = w;
    return true;
}

void vdp2_thread_stop(saturn_t *sat)
{
    struct vdp2_worker *w = sat->vdp2.worker;

    if (!w)
        return;
    vdp2_flush(sat);
    atomic_store(&w->quit, true);
    hal_sem_post(w->wake);
    hal_thread_join(w->thread);
    hal_sem_destroy(w->wake);
    free(w);
    sat->vdp2.worker = NULL;
}

static void draw_line(saturn_t *sat, int line)
{
    struct vdp2_worker *w = sat->vdp2.worker;

    if (!w) {
        vdp2_render_line(sat, line);
        return;
    }
    w->line[w->handed & 1023] = line;
    w->handed++;
    sat->vdp2.queued++;
    hal_sem_post(w->wake);
}

void vdp2_set_clock(saturn_t *sat, bool mode352)
{
    /* 427 or 455 dots per line, four CPU cycles per dot */
    sat->vdp2.cycles_per_line = mode352 ? 1820 : 1708;
}

/* SCU timer 0 against its counter: zeroed at VBlank-OUT, one more at
 * each HBlank-IN after, so T0C 0 fires at VBlank-OUT itself and 263 still
 * fires (SCU final specifications, No.30). On the console VBlank-OUT
 * comes as the count moves onto the last line, so that line's HBlank-IN
 * is the first one after it; here VBlank-OUT is still at the start of
 * line 0, which leaves every match one line later than on the console.
 * Moving it changes when the slave is first signalled, which Guardian
 * Heroes is sensitive to, and waits for the timing of the CPUs. */
static void timer0_compare(saturn_t *sat)
{
    sat->scu.t0_matched = (sat->scu.reg[0x98 / 4] & 1) &&
                          sat->scu.t0_count == (sat->scu.reg[0x90 / 4] & 0x3FF);
    if (sat->scu.t0_matched) {
        scu_raise(sat, SCU_INT_TIMER0);
        scu_dma_trigger(sat, SCU_DMA_TIMER0);
    }
}

void vdp2_tick(saturn_t *sat, int cycles)
{
    vdp2_t *v = &sat->vdp2;
    int hblank_start = v->cycles_per_line * 3 / 4;

    v->line_cycles += cycles;

    /* SCU timer 1: counts down from T1S in dots (four CPU cycles) after
     * HBlank-IN; with MD set it only fires on the line timer 0 matched */
    if (sat->scu.t1_left > 0 && (sat->scu.reg[0x98 / 4] & 1) && (sat->scu.t1_left -= cycles) <= 0) {
        sat->scu.t1_left = 0;
        if (!(sat->scu.reg[0x98 / 4] & 0x100) || sat->scu.t0_matched) {
            scu_raise(sat, SCU_INT_TIMER1);
            scu_dma_trigger(sat, SCU_DMA_TIMER1);
        }
    }

    if (!v->hblank && v->line_cycles >= hblank_start) {
        v->hblank = true;
        if (v->line == (v->pal ? LINES_PAL : LINES_NTSC) - 1)
            vdp1_frame_change(sat);
        if (v->render && v->line < active_lines(v))
            draw_line(sat, v->line);
        scu_raise(sat, SCU_INT_HBLANK_IN);
        scu_slave_irq(sat);
        scu_dma_trigger(sat, SCU_DMA_HBLANK_IN);
        /* SCU timer 0 counts HBlank-INs since VBlank-OUT */
        bool timers = sat->scu.reg[0x98 / 4] & 1;
        sat->scu.t0_count = (u16)((sat->scu.t0_count + 1) & 0x3FF);
        timer0_compare(sat);
        /* timer 1 starts again unless still counting (a T1S longer than
         * the line, or 0, which counts 512, fires every other line) */
        if (!timers)
            sat->scu.t1_left = 0;
        else if (sat->scu.t1_left == 0) {
            u32 t1s = sat->scu.reg[0x94 / 4] & 0x1FF;
            sat->scu.t1_left = (s32)(t1s ? t1s : 0x200) * 4;
        }
    }

    if (v->line_cycles >= v->cycles_per_line) {
        v->line_cycles -= v->cycles_per_line;
        v->hblank = false;
        v->line++;
        if (!v->vblank)
            scu_slave_irq(sat);

        if (v->line == active_lines(v)) {
            v->vblank = true;
            vdp2_flush(sat);
            if (v->render) {
                memcpy(v->out, v->fb, sizeof v->out);
                v->out_w = v->fb_w;
                /* double density interlace: the two fields are woven */
                v->out_h = (v->reg[REG_TVMD] & 0xC0) == 0xC0 ? v->line * 2 : v->line;
            }
            scu_raise(sat, SCU_INT_VBLANK_IN);
            scu_slave_irq(sat);
            scu_dma_trigger(sat, SCU_DMA_VBLANK_IN);
        } else if (v->line == (v->pal ? LINES_PAL : LINES_NTSC) - 1) {
            /* VBlank-OUT comes as the last line starts (VCNT 0x1FF), a
             * line before the display; the VDP1 changes frames in this
             * line's horizontal blanking, so a VBlank-OUT handler still
             * sees the frame before the change */
            v->vblank = false;
            vdp1_vblank_out(sat);
            scu_raise(sat, SCU_INT_VBLANK_OUT);
            scu_slave_irq(sat);
            scu_dma_trigger(sat, SCU_DMA_VBLANK_OUT);
        } else if (v->line >= (v->pal ? LINES_PAL : LINES_NTSC)) {
            v->line = 0;
            v->odd = !v->odd;
            v->frame++;
            /* timer 0 counts the HBlank-INs of the displayed lines: the
             * one of the last line is left out, as games set their
             * compare values for it (BrainDead 13, Parodius) */
            sat->scu.t0_count = 0;
            timer0_compare(sat);
        }
    }
}

bool vdp2_blank_within(const saturn_t *sat, int cycles)
{
    const vdp2_t *v = &sat->vdp2;
    int next = v->line + 1;

    if (v->cycles_per_line - v->line_cycles > cycles)
        return false;
    return next == active_lines(v) || next >= (v->pal ? LINES_PAL : LINES_NTSC);
}

void vdp2_reset(saturn_t *sat)
{
    vdp2_t *v = &sat->vdp2;
    bool pal = v->pal, render = v->render;
    struct vdp2_worker *worker = v->worker;

    vdp2_flush(sat);
    memset(v, 0, sizeof *v);
    v->pal = pal;
    v->render = render;
    v->worker = worker;
    vdp2_set_clock(sat, false);
}
