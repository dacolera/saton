/* VDP1: sprite and polygon processor.
 *
 * Walks the command table in VRAM and draws into the back frame buffer.
 * Done: normal, scaled and distorted sprites, polygons, polylines, lines,
 * clipping, local coordinates, all colour modes, mesh, half luminance, half
 * transparency, shadow, Gouraud shading, frame change and erase.
 * Not yet: 8-bit and high resolution frame buffers, rotation, exact end code
 * handling, drawing time limits. */
#include "saturn.h"

#include <stdlib.h>
#include <string.h>

enum {
    R_TVMR = 0, R_FBCR, R_PTMR, R_EWDR, R_EWLR, R_EWRR, R_ENDR,
    R_EDSR = 0x10 / 2, R_LOPR, R_COPR, R_MODR
};

#define FB_W 512
#define FB_H 256
#define VRAM_MASK 0x7FFFFu

typedef struct {
    saturn_t *sat;
    u16  pmod, colr;
    u32  src;
    int  w, h;
    bool textured, gouraud;
    int  gr[4][3]; /* Gouraud corrections for A, B, C, D */
} cmd_t;

static inline u16 vr16(const saturn_t *sat, u32 addr)
{
    return (u16)be_read(&sat->vdp1_vram[addr & VRAM_MASK & ~1u], 2);
}

/* Fetches texel (u, v). Returns false when it is transparent. */
static bool texel(const cmd_t *c, int u, int v, u16 *pix)
{
    const saturn_t *sat = c->sat;
    const u8 *vram = sat->vdp1_vram;
    bool spd = (c->pmod & 0x40) != 0; /* transparent pixels disabled */
    bool ecd = (c->pmod & 0x80) != 0; /* end codes disabled */
    u32 dot;

    if (!c->textured) {
        *pix = c->colr;
        return true;
    }

    switch ((c->pmod >> 3) & 7) {
    case 0: case 1:
        dot = vram[(c->src + (u32)v * (u32)(c->w / 2) + (u32)(u / 2)) & VRAM_MASK];
        dot = (u & 1) ? (dot & 0xF) : (dot >> 4);
        if ((!dot && !spd) || (dot == 0xF && !ecd)) return false;
        if (((c->pmod >> 3) & 7) == 0)
            *pix = (u16)((c->colr & 0xFFF0) | dot);
        else
            *pix = vr16(sat, (u32)c->colr * 8 + dot * 2);
        return true;
    case 2: case 3: case 4: {
        static const u16 mask[3] = { 0x3F, 0x7F, 0xFF };
        u16 mk = mask[((c->pmod >> 3) & 7) - 2];
        dot = vram[(c->src + (u32)v * (u32)c->w + (u32)u) & VRAM_MASK];
        if ((!dot && !spd) || (dot == 0xFF && !ecd)) return false;
        *pix = (u16)((c->colr & ~mk) | (dot & mk));
        return true;
    }
    default:
        dot = vr16(sat, c->src + ((u32)v * (u32)c->w + (u32)u) * 2);
        if ((!dot && !spd) || (dot == 0x7FFF && !ecd)) return false;
        *pix = (u16)dot;
        return true;
    }
}

static inline int clamp5(int v)
{
    return v < 0 ? 0 : v > 31 ? 31 : v;
}

/* gu, gv: position inside the primitive, 0-256, for Gouraud interpolation */
static void plot(const cmd_t *c, int x, int y, u16 pix, int gu, int gv)
{
    vdp1_t *v = &c->sat->vdp1;
    v->spent++;

    /* high resolution: 1024 x 256 with one byte for each pixel */
    bool hires = (v->reg[R_TVMR] & 7) == 1;

    if (x < 0 || y < 0 || x > v->sys_x || y > v->sys_y || x >= (hires ? FB_W * 2 : FB_W))
        return;
    if (c->pmod & 0x400) { /* user clipping */
        bool inside = x >= v->user_x0 && x <= v->user_x1 && y >= v->user_y0 && y <= v->user_y1;
        if (inside == ((c->pmod & 0x200) != 0))
            return;
    }
    if ((c->pmod & 0x100) && ((x ^ y) & 1)) /* mesh */
        return;
    if (v->reg[R_FBCR] & 8) { /* double interlace: only the lines of one field are drawn */
        if ((y & 1) != ((v->reg[R_FBCR] >> 2) & 1))
            return;
        y >>= 1;
    }
    if (y >= FB_H)
        return;

    if (hires) {
        /* only the low byte of the colour is kept, so the colour
         * calculations that need RGB pixels do not apply */
        u8 *b = &v->fb[v->draw][y * FB_W * 2 + x];
        *b = (c->pmod & 0x8000) ? (u8)(*b | 0x80) : (u8)pix;
        return;
    }

    u8 *p = &v->fb[v->draw][(y * FB_W + x) * 2];
    u16 dst = (u16)be_read(p, 2);

    if (c->pmod & 0x8000) { /* MSB on: only flags the pixel */
        be_write(p, dst | 0x8000, 2);
        return;
    }

    if (c->gouraud && (pix & 0x8000)) {
        int ch[3];
        for (int i = 0; i < 3; i++) {
            int top = c->gr[0][i] * 256 + (c->gr[1][i] - c->gr[0][i]) * gu;
            int bot = c->gr[3][i] * 256 + (c->gr[2][i] - c->gr[3][i]) * gu;
            int g = (top * 256 + (bot - top) * gv) / 65536;
            ch[i] = clamp5(((pix >> (5 * i)) & 0x1F) + g - 16);
        }
        pix = (u16)(0x8000 | ch[0] | (ch[1] << 5) | (ch[2] << 10));
    }

    switch (c->pmod & 3) {
    case 1: /* shadow: darkens what is already there */
        if (!(dst & 0x8000)) return;
        pix = (u16)(((dst & 0x7BDE) >> 1) | 0x8000);
        break;
    case 2: /* half luminance */
        if (pix & 0x8000) pix = (u16)(((pix & 0x7BDE) >> 1) | 0x8000);
        break;
    case 3: /* half transparency */
        if ((pix & 0x8000) && (dst & 0x8000))
            pix = (u16)((((pix & 0x7BDE) >> 1) + ((dst & 0x7BDE) >> 1)) | 0x8000);
        break;
    }
    be_write(p, pix, 2);
}

/* Axis aligned sprite, top left at (x0, y0), drawn dw x dh pixels. */
static void draw_rect(const cmd_t *c, int x0, int y0, int dw, int dh, bool xflip, bool yflip)
{
    const vdp1_t *v = &c->sat->vdp1;

    if (dw <= 0 || dh <= 0)
        return;
    /* only the rows and columns inside the system clipping */
    int jlo = y0 < 0 ? -y0 : 0, jhi = v->sys_y - y0 < dh - 1 ? v->sys_y - y0 : dh - 1;
    int ilo = x0 < 0 ? -x0 : 0, ihi = v->sys_x - x0 < dw - 1 ? v->sys_x - x0 : dw - 1;
    for (int j = jlo; j <= jhi; j++) {
        int y = y0 + j;
        int tv = j * c->h / dh;
        if (yflip) tv = c->h - 1 - tv;
        for (int i = ilo; i <= ihi; i++) {
            int x = x0 + i;
            int tu = i * c->w / dw;
            if (xflip) tu = c->w - 1 - tu;
            u16 pix;
            if (texel(c, tu, tv, &pix))
                plot(c, x, y, pix, i * 256 / dw, j * 256 / dh);
        }
    }
}

/* Narrows [*lo, *hi] to the steps j of a line from v0 by d over n steps
 * where the coordinate can be within [0, max], or one step after that.
 * The rounded coordinate is never more than half a pixel from the exact
 * one, so the exact one is held to [-1, max + 1]; two more steps on each
 * side cover the division and the step after. */
static void clip_steps(int v0, int d, int n, int max, int *lo, int *hi)
{
    if (d == 0) {
        if (v0 < 0 || v0 > max)
            *hi = -1; /* nowhere */
        return;
    }
    /* v0 + d * j / n within [-1, max + 1] */
    long long a = (long long)(-1 - v0) * n, b = (long long)(max + 1 - v0) * n;
    long long jl, jh;
    if (d > 0) { jl = a / d - 2;  jh = b / d + 2; }
    else       { jl = b / d - 2;  jh = a / d + 2; }
    if (jl > *lo) *lo = jl > n + 1 ? n + 1 : (int)jl;
    if (jh < *hi) *hi = jh < -1 ? -1 : (int)jh;
}

/* One textured line from (x0, y0) to (x1, y1) using texture row tv. */
static void draw_line(const cmd_t *c, int x0, int y0, int x1, int y1, int tv, int gv, bool xflip)
{
    const vdp1_t *v = &c->sat->vdp1;
    int dx = x1 - x0, dy = y1 - y0;
    int n = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
    int px = x0, py = y0, lo = 0, hi = n;

    if (n > 4096)
        return;
    /* Only the part of the line that can be inside the system clipping
     * is walked: plot drops everything else anyway. A step plots its own
     * point and, on a diagonal, the point with the x of the step before,
     * hence the one step of slack the narrowing leaves. */
    clip_steps(x0, dx, n, v->sys_x, &lo, &hi);
    clip_steps(y0, dy, n, v->sys_y, &lo, &hi);
    if (lo > hi)
        return;
    if (lo > 0) { /* where the step before the first one walked was */
        px = n ? x0 + (dx * (lo - 1) + (dx >= 0 ? n / 2 : -n / 2)) / n : x0;
        py = n ? y0 + (dy * (lo - 1) + (dy >= 0 ? n / 2 : -n / 2)) / n : y0;
    }
    for (int j = lo; j <= hi; j++) {
        int x = n ? x0 + (dx * j + (dx >= 0 ? n / 2 : -n / 2)) / n : x0;
        int y = n ? y0 + (dy * j + (dy >= 0 ? n / 2 : -n / 2)) / n : y0;
        int tu = c->textured ? j * c->w / (n + 1) : 0;
        int gu = j * 256 / (n + 1);
        u16 pix;

        if (xflip) tu = c->w - 1 - tu;
        if (texel(c, tu, tv, &pix)) {
            /* a diagonal step gets one more pixel so no holes are left */
            if (j && x != px && y != py)
                plot(c, px, y, pix, gu, gv);
            plot(c, x, y, pix, gu, gv);
        }
        px = x;
        py = y;
    }
}

/* Quadrilateral A-B-C-D (clockwise from the top left), the way the hardware
 * does it: a bundle of lines running from edge A-D to edge B-C. */
static void draw_quad(const cmd_t *c, const int p[8], bool xflip, bool yflip)
{
    int ax = p[0], ay = p[1], bx = p[2], by = p[3], cx = p[4], cy = p[5], dx = p[6], dy = p[7];
    int n = abs(dx - ax);
    if (abs(dy - ay) > n) n = abs(dy - ay);
    if (abs(cx - bx) > n) n = abs(cx - bx);
    if (abs(cy - by) > n) n = abs(cy - by);

    if (n > 4096)
        return;
    for (int i = 0; i <= n; i++) {
        int lx = n ? ax + (dx - ax) * i / n : ax, ly = n ? ay + (dy - ay) * i / n : ay;
        int rx = n ? bx + (cx - bx) * i / n : bx, ry = n ? by + (cy - by) * i / n : by;
        int tv = c->textured ? i * c->h / (n + 1) : 0;
        if (yflip) tv = c->h - 1 - tv;
        draw_line(c, lx, ly, rx, ry, tv, i * 256 / (n + 1), xflip);
    }
}

static void execute(saturn_t *sat, u32 addr, u16 ctrl)
{
    vdp1_t *v = &sat->vdp1;
    cmd_t c;
    int p[8];

    /* coordinates are 13 bit signed numbers; programs leave anything in
     * the three bits above, and the hardware does not look at them */
    for (int i = 0; i < 8; i++)
        p[i] = ((int)(vr16(sat, addr + 0x0C + (u32)i * 2) & 0x1FFF) ^ 0x1000) - 0x1000;

    switch (ctrl & 0xF) {
    case 8: case 11: /* user clipping */
        v->user_x0 = p[0]; v->user_y0 = p[1]; v->user_x1 = p[4]; v->user_y1 = p[5];
        return;
    case 9: /* system clipping */
        v->sys_x = p[4]; v->sys_y = p[5];
        return;
    case 10: /* local coordinates */
        v->local_x = p[0]; v->local_y = p[1];
        return;
    default:
        break;
    }
    if ((ctrl & 0xF) > 7)
        return;

    u16 size = vr16(sat, addr + 0x0A);
    c.sat = sat;
    c.pmod = vr16(sat, addr + 0x04);
    c.colr = vr16(sat, addr + 0x06);
    c.src = (u32)vr16(sat, addr + 0x08) * 8;
    c.w = ((size >> 8) & 0x3F) * 8;
    c.h = size & 0xFF;
    c.textured = (ctrl & 0xF) < 4;
    c.gouraud = (c.pmod & 4) != 0;
    if (c.gouraud) {
        u32 tab = (u32)vr16(sat, addr + 0x1C) * 8;
        for (int i = 0; i < 4; i++) {
            u16 g = vr16(sat, tab + (u32)i * 2);
            c.gr[i][0] = g & 0x1F; c.gr[i][1] = (g >> 5) & 0x1F; c.gr[i][2] = (g >> 10) & 0x1F;
        }
    }
    if (c.textured && (c.w == 0 || c.h == 0))
        return;

    bool xflip = (ctrl & 0x10) != 0, yflip = (ctrl & 0x20) != 0;
    for (int i = 0; i < 8; i += 2) {
        p[i] += v->local_x;
        p[i + 1] += v->local_y;
    }
    v->commands++;

    switch (ctrl & 0xF) {
    case 0: /* normal sprite */
        draw_rect(&c, p[0], p[1], c.w, c.h, xflip, yflip);
        break;
    case 1: { /* scaled sprite */
        unsigned zp = (ctrl >> 8) & 0xF;
        int x0 = p[0], y0 = p[1], dw, dh;
        if (zp == 0) { /* two corners: A and C */
            dw = p[4] - p[0]; dh = p[5] - p[1];
            if (dw < 0) { x0 = p[4]; dw = -dw; xflip = !xflip; }
            if (dh < 0) { y0 = p[5]; dh = -dh; yflip = !yflip; }
        } else {       /* zoom point plus display size in B */
            dw = p[2] - v->local_x; dh = p[3] - v->local_y;
            if (dw < 0) { dw = -dw; xflip = !xflip; }
            if (dh < 0) { dh = -dh; yflip = !yflip; }
            switch (zp & 3)        { case 2: x0 -= dw / 2; break; case 3: x0 -= dw; break; }
            switch ((zp >> 2) & 3) { case 2: y0 -= dh / 2; break; case 3: y0 -= dh; break; }
        }
        draw_rect(&c, x0, y0, dw + 1, dh + 1, xflip, yflip);
        break;
    }
    case 2: case 3: /* distorted sprite */
    case 4:         /* polygon */
        draw_quad(&c, p, xflip, yflip);
        break;
    case 5: case 7: /* polyline */
        draw_line(&c, p[0], p[1], p[2], p[3], 0, 0, false);
        draw_line(&c, p[2], p[3], p[4], p[5], 0, 0, false);
        draw_line(&c, p[4], p[5], p[6], p[7], 0, 0, false);
        draw_line(&c, p[6], p[7], p[0], p[1], 0, 0, false);
        break;
    case 6: /* line */
        draw_line(&c, p[0], p[1], p[2], p[3], 0, 0, false);
        break;
    }
}

/* The VDP1 draws about one pixel per clock, a master CPU clock here, and
 * the list is drawn in step with time: a command is taken once the clocks
 * of the ones before it have passed. Programs count on it: some are still
 * writing the end of the list when drawing starts, and the console only
 * gets there after the first commands are drawn. Each pixel walked
 * (clipped ones too) counts as one clock and each command read as 16.
 *
 * What is not drawn when the frame changes is never drawn: the next frame
 * starts the list again from the top, and the end flag is not set. Until
 * then a list takes the time it takes: Densha de Go! EX changes frames by
 * hand and waits for the end interrupt of a list of huge polygons that
 * takes a little over two frames.
 *
 * A list drawn all at once (see change_frame) has no frame change to stop
 * it, so it is cut after two frames of clocks, which also keeps lists some
 * games build on purpose to never end from taking long to emulate (2048
 * full screen polygons in Burning Rangers). A cut list sets no end flag.
 * That holds when frames change by themselves, as the next change would
 * drop the list anyway. When the program changes them by hand nothing is
 * coming to stop it, so the rest of the list is drawn as time goes by:
 * Funky Fantasy asks for a change and waits for the end flag of a list
 * of some 250 full screen sprites, which takes about 26 frames. */
#define DRAW_FRAMES 2
#define AT_ONCE ((u64)1 << 40) /* the clocks given to a list drawn all at once */
#define COMMAND_CLOCKS 16

static void draw_start(saturn_t *sat)
{
    vdp1_t *v = &sat->vdp1;

    v->busy = true;
    v->list_addr = v->list_ret = 0;
    v->list_in_call = false;
    v->list_count = 0;
    v->spent = 0;
    v->clocks = 0;
    v->start_hold = 0;
    v->edsr &= (u16)~2; /* CEF: not finished yet */
}

/* Draws the commands whose turn has come. */
static void draw_run(saturn_t *sat)
{
    vdp1_t *v = &sat->vdp1;
    u64 budget = (u64)sat->vdp2.cycles_per_line * 263 * DRAW_FRAMES;

    while (v->busy && v->spent <= v->clocks) {
        u32 addr = v->list_addr;
        u16 ctrl = vr16(sat, addr);
        u32 next = addr + 0x20;

        /* No count of commands ends a list: one that never ends gets no
         * end flag and no end interrupt, as the time it is given runs out
         * or the frame changes. Stellar Assault leaves a list that jumps
         * to itself while it loads, so that no frame is changed until it
         * has the next one ready, then points the jump at the rest. */
        if (ctrl & 0x8000) {
            v->copr = (u16)(addr >> 3); /* the end command is the last one read */
            v->busy = false;
            v->edsr |= 2; /* CEF: drawing finished in this frame */
            scu_raise(sat, SCU_INT_SPRITE_END);
            scu_dma_trigger(sat, SCU_DMA_SPRITE_END);
            return;
        }
        v->list_count++;
        v->spent += COMMAND_CLOCKS;
        if (v->clocks >= AT_ONCE && v->spent > budget) {
            if (v->reg[R_FBCR] & 2) { /* manual change: go on as time goes by */
                v->clocks = v->spent;
                return;
            }
            v->busy = false; /* out of time: no end flag, no end interrupt */
            return;
        }
        if (!(ctrl & 0x4000))
            execute(sat, addr, ctrl);
        v->copr = (u16)(addr >> 3);

        switch ((ctrl >> 12) & 3) {
        case 1: /* jump */
            next = (u32)vr16(sat, addr + 2) * 8;
            break;
        case 2: /* call */
            if (!v->list_in_call) { v->list_ret = addr + 0x20; v->list_in_call = true; }
            next = (u32)vr16(sat, addr + 2) * 8;
            break;
        case 3: /* return */
            if (v->list_in_call) { next = v->list_ret; v->list_in_call = false; }
            break;
        }
        /* the link counts in 8 byte steps and is taken as it is: a table
         * may start in the middle of another one. Rounding it to the 32
         * bytes of a command turned the end of the list Dracula X sets
         * up (a jump to 0x08) into a jump to the top, and a list that
         * never ended. */
        v->list_addr = next & VRAM_MASK & ~0x7u;
    }
}

void vdp1_tick(saturn_t *sat, int cycles)
{
    vdp1_t *v = &sat->vdp1;

    if (v->start_hold > 0) {
        v->start_hold -= cycles;
        if (v->start_hold > 0)
            return;
    }
    if (v->busy) {
        v->clocks += (u64)cycles;
        draw_run(sat);
    }
}

static void draw_list(saturn_t *sat)
{
    draw_start(sat);
    draw_run(sat);
}

static void erase(saturn_t *sat, int which)
{
    vdp1_t *v = &sat->vdp1;
    int x0 = ((v->reg[R_EWLR] >> 9) & 0x3F) * 8, y0 = v->reg[R_EWLR] & 0x1FF;
    int x1 = ((v->reg[R_EWRR] >> 9) & 0x7F) * 8, y1 = v->reg[R_EWRR] & 0x1FF;
    u8 *fb = v->fb[which];

    if (x1 > FB_W) x1 = FB_W;
    if (y1 >= FB_H) y1 = FB_H - 1;
    /* in high resolution the same words are written, each one covering two
     * pixels, and the horizontal unit is 16 pixels instead of 8 */
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x < x1; x++)
            be_write(&fb[(y * FB_W + x) * 2], v->reg[R_EWDR], 2);
}

/* Called once per frame, at the start of the display period.
 *
 * The VDP1 erases the frame buffer that is on screen while it is scanned
 * out, and a frame buffer change then hands that clean buffer to the
 * drawing side. In automatic mode both happen every frame. In manual mode
 * the program asks for each one separately: a typical 30 frames per second
 * loop asks for an erase in one frame and for a change in the next.
 *
 * Whether a frame gets erased is settled when its display starts, so the
 * erase itself is carried out here one frame later, on the buffer that
 * has just left the screen. Programs that cannot wait a frame set VBE and
 * get the erase done inside the vertical blanking instead. */
/* The frame buffers trade places: the one drawn shows, the one shown is
 * drawn into.
 *
 * A change made at the frame boundary hands back a list that is already
 * drawn: the vertical blanking interrupt that follows finds the end flag
 * set. Programs that check the flag there, and change frames only once
 * it is set, never moved on when the list was still being drawn (Sonic
 * Wings Special, Battle Monsters, Radiant Silvergun and two dozen more).
 * A change the program asks for by writing FBCR right after the blanking
 * takes its time instead: programs that start it and then get ready for
 * the end interrupt (Marvel Super Heroes vs. Street Fighter) must not see
 * it come before they are. */
static void change_frame(saturn_t *sat, bool at_once)
{
    vdp1_t *v = &sat->vdp1;

    v->draw ^= 1;
    v->busy = false; /* what is left of the list is dropped */
    /* CEF is copied into BEF and stays as it was until a list starts:
     * a change with no list after it leaves it set. GunBlaze-S and Doom
     * stop drawing, keep changing frames and wait for the flag before
     * each change; cleared at the change, it never came back. */
    v->edsr = (u16)((v->edsr & 2) | ((v->edsr >> 1) & 1));
    v->lopr = v->copr;
    if ((v->reg[R_PTMR] & 3) == 2) {
        draw_start(sat);
        if (at_once) {
            /* still cut by the budget: a list that never ends gets no
             * end flag. After a manual change it is drawn a line into
             * the frame, not as the frame starts: until then the end flag
             * reads clear, as it does on the chip while the list is
             * drawn. Garou Densetsu 3 asks for the change and waits to
             * see the flag clear before it goes on; set again within the
             * same step, it never was. Automatic changes keep the list
             * drawn at once (Astal and Radiant Silvergun count on it). */
            v->clocks = AT_ONCE;
            if (v->reg[R_FBCR] & 2) {
                v->start_hold = sat->vdp2.cycles_per_line;
                return;
            }
        }
        draw_run(sat);
        if (v->clocks >= AT_ONCE) /* not left to go on as time goes by */
            v->busy = false;
    }
}

void vdp1_frame_start(saturn_t *sat)
{
    vdp1_t *v = &sat->vdp1;

    vdp2_flush(sat); /* the frame buffer on display is about to change */
    bool automatic = !(v->reg[R_FBCR] & 2);

    /* VBE: in manual mode, erase during the vertical blanking that just
     * ended, without waiting for a frame of display */
    bool vblank_erase = !automatic && (v->reg[R_TVMR] & 8);

    if (v->erase_pending || vblank_erase)
        erase(sat, v->draw ^ 1);

    v->changed_at_start = automatic || v->manual_change;
    if (v->changed_at_start)
        change_frame(sat, true);
    v->erase_pending = automatic || v->manual_erase;
    v->manual_change = v->manual_erase = false;
}

void vdp1_line0_hblank(saturn_t *sat)
{
    vdp1_t *v = &sat->vdp1;

    /* A change asked for since the frame started, so during line 0. The
     * frame start and this blanking stand for one moment of the chip: a
     * request made again before it, when the frame already changed as it
     * started, is the same change. Nihon Daihyou Team asks in VBlank-IN
     * and again in VBlank-OUT and then waits for both end flags; a second
     * change copied a clear end flag into the previous one for good. */
    if (v->manual_change && v->changed_at_start) {
        v->manual_change = false;
    } else if (v->manual_change) {
        vdp2_flush(sat);
        /* an erase asked for in the frame before belongs to the buffer
         * shown until now, as it would at the start of a frame: left for
         * the next one it would wipe the buffer this change puts on screen */
        if (v->erase_pending) {
            erase(sat, v->draw ^ 1);
            v->erase_pending = false;
        }
        change_frame(sat, false);
        v->manual_change = false;
    }
    v->changed_at_start = false;
}

static u16 reg_read(saturn_t *sat, unsigned idx)
{
    vdp1_t *v = &sat->vdp1;
    switch (idx) {
    case R_EDSR: return v->edsr;
    /* the two low bits read 0 (ST-013, 4.7 and 4.8): the address is in
     * units of 8 bytes, a command takes 32 */
    case R_LOPR: return v->lopr & ~3u;
    case R_COPR: return v->copr & ~3u;
    case R_MODR: return (u16)(0x1000 | ((v->reg[R_PTMR] & 2) << 7) |
                              ((v->reg[R_FBCR] & 0x1E) << 3) | (v->reg[R_TVMR] & 0xF));
    default:     return 0; /* the others are write only */
    }
}

u32 vdp1_reg_read(saturn_t *sat, u32 addr, unsigned size)
{
    unsigned idx = (addr & 0x1E) >> 1;
    u16 val = reg_read(sat, idx);
    if (size == 4)
        return ((u32)val << 16) | reg_read(sat, (idx + 1) & 0xF);
    if (size == 2)
        return val;
    return (addr & 1) ? (val & 0xFF) : (val >> 8);
}

static void reg_write(saturn_t *sat, unsigned idx, u16 value)
{
    vdp1_t *v = &sat->vdp1;

    if (idx > R_ENDR)
        return;
    v->reg[idx] = value;
    switch (idx) {
    case R_FBCR:
        /* one request per write; the last one before the frame ends counts */
        v->manual_change = (value & 3) == 3;
        v->manual_erase = (value & 3) == 2;
        /* The request is taken in at the first horizontal blanking after
         * the vertical one ends (vdp1_line0_hblank), which is why the
         * manual says to write it right after VBlank-OUT: written then,
         * the change is made in this frame, not a frame later. Games that
         * erase during the vertical blanking (VBE) count on it: the buffer
         * erased then would otherwise stay on screen for a frame. Until
         * that blanking nothing changes: Sangokushi Koumeiden writes the
         * request and reads the end flag right after, and goes on only
         * if it is still set. */
        break;
    case R_PTMR:
        if ((value & 3) == 1) { /* draw right now */
            /* into the frame the change waiting for this line's blanking
             * hands over: Alone in the Dark 2 asks for the change and
             * then for a list, and waits for its end */
            if (v->manual_change && sat->vdp2.line == 0 && !sat->vdp2.vblank && !sat->vdp2.hblank)
                vdp1_line0_hblank(sat);
            draw_list(sat);
        }
        break;
    case R_ENDR:
        /* forced end: the list being drawn stops, with no end flag and no
         * end interrupt, and cannot go on (ST-013, ENDR). The chip takes
         * some 30 clocks to stop; here it is at once. */
        v->busy = false;
        break;
    }
}

void vdp1_reg_write(saturn_t *sat, u32 addr, u32 value, unsigned size)
{
    vdp2_flush(sat); /* the sprite screen is drawn from these too */
    unsigned idx = (addr & 0x1E) >> 1;

    if (size == 4) {
        reg_write(sat, idx, (u16)(value >> 16));
        reg_write(sat, (idx + 1) & 0xF, (u16)value);
    } else if (size == 2) {
        reg_write(sat, idx, (u16)value);
    } else {
        u16 old = sat->vdp1.reg[idx];
        reg_write(sat, idx, (addr & 1) ? (u16)((old & 0xFF00) | (value & 0xFF))
                                       : (u16)((old & 0x00FF) | ((value & 0xFF) << 8)));
    }
}

void vdp1_reset(saturn_t *sat)
{
    vdp1_t *v = &sat->vdp1;
    memset(v, 0, sizeof *v);
    v->sys_x = FB_W - 1;
    v->sys_y = FB_H - 1;
    v->user_x1 = FB_W - 1;
    v->user_y1 = FB_H - 1;
}
