/* VDP2 rendering: normal scroll screens NBG0-NBG3, one scanline at a time.
 *
 * Done: cell and bitmap formats, 16 / 256 / 2048 colours and RGB, 1x1 and
 * 2x2 characters, one and two word pattern names, plane sizes, scroll,
 * zoom (NBG0/1), colour RAM modes, priorities, back screen, colour offset.
 * The sprite layer comes from the VDP1 frame buffer on display.
 * Line scroll, vertical cell scroll, rectangular windows and double
 * density interlace are also done. Colour calculation between the top
 * screen and the one under it is done for whole screens and for sprites,
 * by ratio or by addition.
 * Not yet: rotation screens, sprite and line windows, sprite shadows,
 * mosaic, special priority, and in colour calculation the per character
 * and per dot modes, the line colour screen, the extended (three screen)
 * mode, the gradation and the colour calculation window. */
#include "saturn.h"
#include <string.h>

enum {
    R_TVMD = 0x00 / 2, R_RAMCTL = 0x0E / 2, R_BGON = 0x20 / 2, R_CHCTLA = 0x28 / 2,
    R_CHCTLB = 0x2A / 2, R_BMPNA = 0x2C / 2, R_PNCN0 = 0x30 / 2, R_PLSZ = 0x3A / 2,
    R_MPOFN = 0x3C / 2, R_MPABN0 = 0x40 / 2, R_SCXIN0 = 0x70 / 2, R_SCXIN1 = 0x80 / 2,
    R_SCXN2 = 0x90 / 2, R_SCRCTL = 0x9A / 2, R_VCSTAU = 0x9C / 2, R_LSTA0U = 0xA0 / 2,
    R_BKTAU = 0xAC / 2, R_WPSX0 = 0xC0 / 2, R_WCTLA = 0xD0 / 2, R_SPCTL = 0xE0 / 2, R_CRAOFA = 0xE4 / 2,
    R_CCCTL = 0xEC / 2, R_SFCCMD = 0xEE / 2, R_CCRSA = 0x100 / 2, R_CCRNA = 0x108 / 2, R_CCRLB = 0x10E / 2,
    R_CRAOFB = 0xE6 / 2, R_PRISA = 0xF0 / 2, R_PRINA = 0xF8 / 2,
    R_PRINB = 0xFA / 2, R_CLOFEN = 0x110 / 2, R_CLOFSL = 0x112 / 2, R_COAR = 0x114 / 2
};

typedef struct {
    bool on, bitmap, opaque;       /* opaque: dot 0 is drawn too */
    int  prio;
    int  depth;                    /* 0: 16, 1: 256, 2: 2048, 3: RGB555, 4: RGB888 */
    int  cell_shift;               /* 3 = 8x8 characters, 4 = 16x16 */
    int  pn_words;
    u16  pncn;
    int  plane_xs, plane_ys;       /* plane size in pages, as shifts */
    u32  page_bytes;
    u32  map[4];                   /* VRAM address of planes A-D */
    u32  cram_off;
    u32  scx, scy, zmx, zmy;       /* 16.16 fixed point */
    u32  bm_base, bm_pal;
    int  bm_ws, bm_hs;             /* bitmap size as shifts */
    int  ofs[3];                   /* colour offset per channel */
} layer_t;

#define VRAM_MASK 0x7FFFFu

static inline u32 rgb555(u32 c)
{
    return ((c & 0x1F) << 19) | ((c & 0x3E0) << 6) | ((c >> 7) & 0xF8);
}

static inline u32 cram_color(saturn_t *sat, u32 idx)
{
    switch ((sat->vdp2.reg[R_RAMCTL] >> 12) & 3) {
    case 0:  return rgb555(be_read(&sat->vdp2_cram[(idx & 0x3FF) * 2], 2));
    case 1:  return rgb555(be_read(&sat->vdp2_cram[(idx & 0x7FF) * 2], 2));
    default: {
        u32 c = be_read(&sat->vdp2_cram[(idx & 0x3FF) * 4], 4);
        return ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
    }
    }
}

/* Reads dot number index from pixel data starting at base. */
static inline bool fetch_dot(saturn_t *sat, const layer_t *L, u32 base, u32 index, u32 pal, u32 *rgb)
{
    const u8 *vram = sat->vdp2_vram;
    u32 dot;

    switch (L->depth) {
    case 0:
        dot = vram[(base + (index >> 1)) & VRAM_MASK];
        dot = (index & 1) ? (dot & 0xF) : (dot >> 4);
        if (!dot && !L->opaque) return false;
        *rgb = cram_color(sat, ((pal << 4) | dot) + L->cram_off);
        return true;
    case 1:
        dot = vram[(base + index) & VRAM_MASK];
        if (!dot && !L->opaque) return false;
        *rgb = cram_color(sat, (((pal & 0x70) << 4) | dot) + L->cram_off);
        return true;
    case 2:
        dot = be_read(&vram[(base + index * 2) & VRAM_MASK & ~1u], 2) & 0x7FF;
        if (!dot && !L->opaque) return false;
        *rgb = cram_color(sat, dot + L->cram_off);
        return true;
    case 3:
        dot = be_read(&vram[(base + index * 2) & VRAM_MASK & ~1u], 2);
        if (!(dot & 0x8000) && !L->opaque) return false;
        *rgb = rgb555(dot);
        return true;
    default:
        dot = be_read(&vram[(base + index * 4) & VRAM_MASK & ~3u], 4);
        if (!(dot & 0x80000000u) && !L->opaque) return false;
        *rgb = ((dot & 0xFF) << 16) | (dot & 0xFF00) | ((dot >> 16) & 0xFF);
        return true;
    }
}

/* Where the dots of one row of eight of a character are, as its pattern
 * name says. Neighbouring dots of a line share it, so the map is looked up
 * once for every eight dots and not once per dot. */
typedef struct {
    u32 key;           /* row and column of eight in the map, ~0 = nothing kept */
    u32 base, row;     /* pixel data address and number of the first dot of the row */
    u32 flip;          /* 7 when the row is read backwards */
    u32 pal;
} cell_t;

static void cell_lookup(saturn_t *sat, const layer_t *L, u32 x, u32 y, cell_t *cell)
{
    const u8 *vram = sat->vdp2_vram;
    const unsigned pxs = 9 + (unsigned)L->plane_xs, pys = 9 + (unsigned)L->plane_ys;
    const unsigned cs = (unsigned)L->cell_shift;
    unsigned plane = ((y >> pys) << 1) | (x >> pxs);
    u32 px = x & ((1u << pxs) - 1), py = y & ((1u << pys) - 1);
    u32 page = ((py >> 9) << L->plane_xs) + (px >> 9);
    u32 addr = L->map[plane] + page * L->page_bytes;
    const u32 cells = 512u >> cs;
    u32 cx = (px & 511) >> cs, cy = (py & 511) >> cs;
    u32 ch, pal;
    bool xflip, yflip;

    if (L->pn_words == 2) {
        u32 pn = be_read(&vram[(addr + (cy * cells + cx) * 4) & VRAM_MASK], 4);
        yflip = (pn >> 31) & 1;
        xflip = (pn >> 30) & 1;
        pal = (pn >> 16) & 0x7F;
        ch = pn & 0x7FFF;
    } else {
        u32 pn = be_read(&vram[(addr + (cy * cells + cx) * 2) & VRAM_MASK], 2);
        u32 scn = L->pncn & 0x1F, splt = (L->pncn >> 5) & 7;
        bool wide = (L->pncn & 0x4000) != 0; /* 12-bit character number, no flip */

        if (L->depth == 0) pal = (pn >> 12) | (splt << 4);
        else               pal = ((pn >> 12) & 7) << 4;
        yflip = !wide && (pn & 0x800);
        xflip = !wide && (pn & 0x400);
        if (cs == 3) {
            ch = wide ? ((pn & 0xFFF) | ((scn & 0x1C) << 10))
                      : ((pn & 0x3FF) | (scn << 10));
        } else {
            ch = wide ? (((pn & 0xFFF) << 2) | (scn & 3) | ((scn & 0x10) << 10))
                      : (((pn & 0x3FF) << 2) | (scn & 3) | ((scn & 0x1C) << 10));
        }
    }

    const u32 size = 1u << cs;
    u32 dx = px & (size - 1), dy = py & (size - 1);
    if (xflip) dx = size - 1 - dx;
    if (yflip) dy = size - 1 - dy;

    static const u32 cell_bytes[5] = { 32, 64, 128, 128, 256 };
    u32 base = ch * 0x20;
    if (cs == 4) { /* four 8x8 cells side by side and one pair over the other */
        base += (((dy >> 3) << 1) | (dx >> 3)) * cell_bytes[L->depth];
        dy &= 7;
    }
    cell->base = base;
    cell->row = dy * 8;
    cell->flip = xflip ? 7 : 0;
    cell->pal = pal;
}

static inline bool cell_pixel(saturn_t *sat, const layer_t *L, u32 x, u32 y, cell_t *cell, u32 *rgb)
{
    x &= (1024u << L->plane_xs) - 1;
    y &= (1024u << L->plane_ys) - 1;
    u32 key = (y << 12) | (x >> 3);

    if (key != cell->key) {
        cell_lookup(sat, L, x, y, cell);
        cell->key = key;
    }
    return fetch_dot(sat, L, cell->base, cell->row + ((x & 7) ^ cell->flip), cell->pal, rgb);
}

static inline bool layer_pixel(saturn_t *sat, const layer_t *L, u32 x, u32 y, cell_t *cell, u32 *rgb)
{
    if (L->bitmap) {
        x &= (1u << L->bm_ws) - 1;
        y &= (1u << L->bm_hs) - 1;
        return fetch_dot(sat, L, L->bm_base, (y << L->bm_ws) + x, L->bm_pal, rgb);
    }
    return cell_pixel(sat, L, x, y, cell, rgb);
}

static int sext9(u32 v)
{
    return (int)((v & 0x1FF) ^ 0x100) - 0x100;
}

static void color_offset(const u16 *reg, unsigned bit, int ofs[3])
{
    ofs[0] = ofs[1] = ofs[2] = 0;
    if (!((reg[R_CLOFEN] >> bit) & 1))
        return;
    const u16 *src = &reg[R_COAR + (((reg[R_CLOFSL] >> bit) & 1) ? 3 : 0)];
    for (int i = 0; i < 3; i++)
        ofs[i] = sext9(src[i]);
}

static inline u32 apply_offset(u32 rgb, const int ofs[3])
{
    int r = (int)(rgb >> 16) + ofs[0], g = (int)((rgb >> 8) & 0xFF) + ofs[1], b = (int)(rgb & 0xFF) + ofs[2];
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return ((u32)r << 16) | ((u32)g << 8) | (u32)b;
}

static void setup_layer(saturn_t *sat, int n, layer_t *L)
{
    const u16 *reg = sat->vdp2.reg;
    u16 bgon = reg[R_BGON], cha = reg[R_CHCTLA], chb = reg[R_CHCTLB];
    unsigned bmsz = 0, plsz;

    L->on = (bgon >> n) & 1;
    L->opaque = (bgon >> (8 + n)) & 1;
    L->bitmap = false;
    L->prio = n < 2 ? (reg[R_PRINA] >> (8 * n)) & 7 : (reg[R_PRINB] >> (8 * (n - 2))) & 7;
    if (!L->on || !L->prio) {
        L->on = false;
        return;
    }

    switch (n) {
    case 0:
        L->cell_shift = (cha & 1) ? 4 : 3;
        L->bitmap = (cha >> 1) & 1;
        bmsz = (cha >> 2) & 3;
        L->depth = (cha >> 4) & 7;
        break;
    case 1:
        L->cell_shift = (cha & 0x100) ? 4 : 3;
        L->bitmap = (cha >> 9) & 1;
        bmsz = (cha >> 10) & 3;
        L->depth = (cha >> 12) & 3;
        break;
    case 2:
        L->cell_shift = (chb & 1) ? 4 : 3;
        L->depth = (chb >> 1) & 1;
        break;
    default:
        L->cell_shift = (chb & 0x10) ? 4 : 3;
        L->depth = (chb >> 5) & 1;
        break;
    }
    if (L->depth > 4)
        L->depth = 4;

    L->pncn = reg[R_PNCN0 + n];
    L->pn_words = (L->pncn & 0x8000) ? 1 : 2;
    plsz = (reg[R_PLSZ] >> (2 * n)) & 3;
    L->plane_xs = plsz & 1;
    L->plane_ys = (plsz >> 1) & 1;
    L->page_bytes = (L->cell_shift == 3 ? 0x1000u : 0x400u) * (u32)L->pn_words * 2;
    L->cram_off = ((reg[R_CRAOFA] >> (4 * n)) & 7u) << 8;

    u32 mapoff = (reg[R_MPOFN] >> (4 * n)) & 7u;
    u32 mask = ~(u32)((L->plane_xs ? 1 : 0) | (L->plane_ys ? 2 : 0));
    for (int i = 0; i < 4; i++) {
        u32 num = (reg[R_MPABN0 + n * 2 + (i >> 1)] >> ((i & 1) * 8)) & 0x3F;
        L->map[i] = (((mapoff << 6) | num) & mask) * L->page_bytes;
    }

    if (L->bitmap) {
        L->bm_ws = (bmsz & 2) ? 10 : 9;
        L->bm_hs = (bmsz & 1) ? 9 : 8;
        L->bm_base = mapoff * 0x20000u;
        L->bm_pal = ((reg[R_BMPNA] >> (8 * n)) & 7u) << 4;
    }

    if (n < 2) {
        const u16 *sc = &reg[n ? R_SCXIN1 : R_SCXIN0];
        L->scx = ((u32)(sc[0] & 0x7FF) << 16) | (sc[1] & 0xFF00);
        L->scy = ((u32)(sc[2] & 0x7FF) << 16) | (sc[3] & 0xFF00);
        L->zmx = ((u32)(sc[4] & 7) << 16) | (sc[5] & 0xFF00);
        L->zmy = ((u32)(sc[6] & 7) << 16) | (sc[7] & 0xFF00);
    } else {
        const u16 *sc = &reg[R_SCXN2 + (n - 2) * 2];
        L->scx = (u32)(sc[0] & 0x7FF) << 16;
        L->scy = (u32)(sc[1] & 0x7FF) << 16;
        L->zmx = L->zmy = 0x10000;
    }
    color_offset(reg, (unsigned)n, L->ofs);
}

/* Windows. Each screen has a control byte: for each of the two rectangular
 * windows an enable bit and an area bit (inside or outside), and a bit
 * that says whether several windows combine with OR or AND. Where the
 * result is true the screen is transparent. The sprite window and line
 * windows are not handled. Fills hide[] and returns false when no window
 * applies to this screen. */
static bool window_line(const u16 *reg, unsigned ctl, int line, int width, u8 *hide)
{
    bool hi = width > 352, use_and = ctl & 0x80;
    bool any = false;

    if (!(ctl & 0x0A))
        return false;
    for (int w = 0; w < 2; w++) {
        if (!((ctl >> (w * 2 + 1)) & 1))
            continue;
        const u16 *r = &reg[R_WPSX0 + w * 4];
        int sx = r[0] & 0x3FF, sy = r[1] & 0x1FF, ex = r[2] & 0x3FF, ey = r[3] & 0x1FF;
        bool outside = (ctl >> (w * 2)) & 1;
        bool in_y = line >= sy && line <= ey;

        if (!hi) { sx >>= 1; ex >>= 1; }
        for (int x = 0; x < width; x++) {
            bool in = in_y && x >= sx && x <= ex;
            u8 v = (u8)(in != outside);
            if (!any)         hide[x] = v;
            else if (use_and) hide[x] &= v;
            else              hide[x] |= v;
        }
        any = true;
    }
    return true;
}

/* Colour calculation of a top pixel with the one under it. By ratio the
 * top takes 31 - ratio parts in 32 and the other one the rest; by addition
 * the two are summed as they are and each channel stops at its maximum. */
static inline u32 blend(u32 top, u32 under, unsigned ratio, bool add)
{
    if (add) {
        u32 rb = (top & 0xFF00FF) + (under & 0xFF00FF);
        u32 g = (top & 0x00FF00) + (under & 0x00FF00);
        if (rb & 0x01000000) rb |= 0x00FF0000;
        if (rb & 0x00000100) rb |= 0x000000FF;
        if (g & 0x00010000)  g |= 0x0000FF00;
        return (rb & 0xFF00FF) | (g & 0x00FF00);
    }
    unsigned a = 31 - ratio, b = ratio + 1;
    u32 rb = ((top & 0xFF00FF) * a + (under & 0xFF00FF) * b) >> 5;
    u32 g = ((top & 0x00FF00) * a + (under & 0x00FF00) * b) >> 5;
    return (rb & 0xFF00FF) | (g & 0x00FF00);
}

/* The top bit of a colour RAM entry, one of the ways a sprite dot asks
 * for colour calculation. */
static bool cram_msb(saturn_t *sat, u32 idx)
{
    if (((sat->vdp2.reg[R_RAMCTL] >> 12) & 3) < 2)
        return (sat->vdp2_cram[(idx & 0x7FF) * 2] & 0x80) != 0;
    return (sat->vdp2_cram[(idx & 0x3FF) * 4] & 0x80) != 0;
}

/* Decodes one line of the VDP1 frame buffer into colours and priorities
 * (priority 0 = nothing to show). cc[] gets 0 where the dot takes no part
 * in colour calculation and 0x80 plus its ratio where it does. */
static void sprite_line(saturn_t *sat, int line, int width, u32 *rgb, u8 *prio, u8 *cc)
{
    static const u8  cc_shift[16] = { 11, 11, 11, 11, 10, 11, 10, 9, 0, 6, 0, 6, 0, 6, 0, 6 };
    static const u8  cc_mask[16]  = { 7, 3, 7, 3, 7, 1, 3, 7, 0, 1, 0, 3, 0, 1, 0, 3 };
    static const u8  pr_shift[16] = { 14, 13, 14, 13, 13, 12, 12, 12, 7, 7, 6, 0, 7, 7, 6, 0 };
    static const u8  pr_mask[16]  = { 3, 7, 1, 3, 3, 7, 7, 7, 1, 1, 3, 0, 1, 1, 3, 0 };
    static const u16 dc_mask[16]  = { 0x7FF, 0x7FF, 0x7FF, 0x7FF, 0x3FF, 0x7FF, 0x3FF, 0x1FF,
                                      0x7F, 0x3F, 0x3F, 0x3F, 0xFF, 0xFF, 0xFF, 0xFF };
    const u16 *reg = sat->vdp2.reg;
    const u8 *fb = sat->vdp1.fb[sat->vdp1.draw ^ 1];
    unsigned type = reg[R_SPCTL] & 0xF;
    bool mixed = (reg[R_SPCTL] & 0x20) != 0; /* RGB pixels allowed */
    u32 cram_off = ((reg[R_CRAOFB] >> 4) & 7u) << 8;
    int shift = width > 352 ? 1 : 0;         /* low resolution sprites on a hi-res screen */
    bool fb8 = (sat->vdp1.reg[0] & 7) == 1;  /* VDP1 in high resolution: 1024 wide, 8 bits */
    bool cc_en = (reg[R_CCCTL] & 0x40) != 0;
    unsigned cc_cond = (reg[R_SPCTL] >> 12) & 3, cc_num = (reg[R_SPCTL] >> 8) & 7;

    for (int x = 0; x < width; x++) {
        u32 pix = fb8 ? fb[(line & 255) * 1024 + ((shift ? x : x * 2) & 1023)]
                      : be_read(&fb[((line & 255) * 512 + ((x >> shift) & 511)) * 2], 2);
        unsigned pr, ccn = 0;
        bool msb = true;

        prio[x] = 0;
        cc[x] = 0;
        if (!pix)
            continue;
        if (mixed && (pix & 0x8000)) {
            rgb[x] = rgb555(pix);
            pr = 0;
        } else {
            if (type >= 8)
                pix &= 0xFF;
            u32 dc = pix & dc_mask[type];
            if (!dc)
                continue;
            pr = (pix >> pr_shift[type]) & pr_mask[type];
            ccn = (pix >> cc_shift[type]) & cc_mask[type];
            rgb[x] = cram_color(sat, dc + cram_off);
            if (cc_en && cc_cond == 3)
                msb = cram_msb(sat, dc + cram_off);
        }
        prio[x] = (reg[R_PRISA + (pr >> 1)] >> ((pr & 1) * 8)) & 7;
        if (cc_en) {
            /* which dots are calculated: by priority against a number, or by the top bit */
            bool en = cc_cond == 0 ? prio[x] <= cc_num : cc_cond == 1 ? prio[x] == cc_num
                    : cc_cond == 2 ? prio[x] >= cc_num : msb;
            if (en)
                cc[x] = (u8)(0x80 | ((reg[R_CCRSA + (ccn >> 1)] >> ((ccn & 1) * 8)) & 31));
        }
    }
}

void vdp2_render_line(saturn_t *sat, int line)
{
    vdp2_t *v = &sat->vdp2;
    const u16 *reg = v->reg;
    static const int widths[4] = { 320, 352, 640, 704 };
    int width = widths[reg[R_TVMD] & 3];
    u32 *out;

    /* Double density interlace: each field shows every other line of a
     * picture with twice the lines. The scroll screens and the windows
     * count lines of that picture; the sprite frame buffer, the back
     * screen table and the line scroll table are read once per field
     * line. Single density interlace repeats the same lines in both fields
     * and needs nothing special. */
    bool dense = (reg[R_TVMD] & 0xC0) == 0xC0;
    int row = dense ? line * 2 + (v->odd ? 1 : 0) : line; /* line of the whole picture */

    if (line < 0 || row >= VDP2_MAX_H)
        return;
    out = &v->fb[row * VDP2_MAX_W];
    v->fb_w = width;

    if (!(reg[R_TVMD] & 0x8000)) { /* display off */
        for (int x = 0; x < width; x++)
            out[x] = 0;
        return;
    }

    /* back screen: one colour for the screen or one per line */
    u32 bk = (((u32)(reg[R_BKTAU] & 7) << 16) | reg[R_BKTAU + 1]) * 2;
    if (reg[R_BKTAU] & 0x8000)
        bk += (u32)line * 2;
    int bofs[3];
    color_offset(reg, 5, bofs);
    u32 back_raw = rgb555(be_read(&sat->vdp2_vram[bk & VRAM_MASK & ~1u], 2));
    u32 back = apply_offset(back_raw, bofs);

    /* Colour calculation: a screen that has it enabled is mixed with
     * whatever is right under it at that dot. */
    bool cc_on = (reg[R_CCCTL] & 0x4F) != 0;
    bool cc_add = (reg[R_CCCTL] & 0x100) != 0, cc_second = (reg[R_CCCTL] & 0x200) != 0;

    layer_t layers[4];
    for (int n = 0; n < 4; n++)
        setup_layer(sat, n, &layers[n]);

    u32 srgb[VDP2_MAX_W];
    u8  sprio[VDP2_MAX_W], scc[VDP2_MAX_W];
    int sofs[3];
    sprite_line(sat, line, width, srgb, sprio, scc);
    color_offset(reg, 6, sofs);
    bool s_has_ofs = sofs[0] || sofs[1] || sofs[2];

    u8 hide[VDP2_MAX_W];
    if (window_line(reg, reg[R_WCTLA + 2] >> 8, row, width, hide))
        for (int x = 0; x < width; x++)
            if (hide[x]) sprio[x] = 0;

    /* The screens are gone through from the highest priority down (on a
     * tie sprites are over NBG0, NBG0 over NBG1...), so a dot that is
     * already settled is never fetched from the screens under it. A dot
     * is settled by the first screen that shows there, unless that one
     * asks for colour calculation: then it waits for the next one down,
     * which it is mixed with. The colour offset is the top screen's and
     * goes on the result. */
    enum { OPEN, WAITING, DONE };
    u8  state[VDP2_MAX_W];
    u32 top[VDP2_MAX_W];            /* colour of a waiting dot */
    u8  tratio[VDP2_MAX_W], twho[VDP2_MAX_W];
    const int *ofs_of[5] = { layers[0].ofs, layers[1].ofs, layers[2].ofs, layers[3].ofs, sofs };
    bool has_ofs[5];
    int left = width;               /* dots not settled yet */

    memset(state, OPEN, (size_t)width);
    for (int n = 0; n < 4; n++)
        has_ofs[n] = layers[n].ofs[0] || layers[n].ofs[1] || layers[n].ofs[2];
    has_ofs[4] = s_has_ofs;

/* A screen shows colour c at dot x; cc and ratio are its colour calculation. */
#define SHOW(x, c, who, cc, ratio) do { \
    if (state[x] == OPEN) { \
        if (cc) { \
            top[x] = (c); tratio[x] = (u8)(ratio); twho[x] = (u8)(who); state[x] = WAITING; \
        } else { \
            out[x] = has_ofs[who] ? apply_offset((c), ofs_of[who]) : (c); \
            state[x] = DONE; left--; \
        } \
    } else { \
        u32 m_ = blend(top[x], (c), cc_second ? (unsigned)(ratio) : tratio[x], cc_add); \
        out[x] = has_ofs[twho[x]] ? apply_offset(m_, ofs_of[twho[x]]) : m_; \
        state[x] = DONE; left--; \
    } \
} while (0)

    for (int prio = 7; prio >= 1 && left > 0; prio--) {
        for (int x = 0; x < width; x++) {
            if (sprio[x] != prio || state[x] == DONE)
                continue;
            SHOW(x, srgb[x], 4, cc_on && scc[x], scc[x] & 31);
        }
        for (int n = 0; n < 4 && left > 0; n++) {
            const layer_t *L = &layers[n];
            if (!L->on || L->prio != prio)
                continue;
            u32 yf = L->scy + (u32)row * L->zmy;
            u32 xf = L->scx, zmx = L->zmx;
            const u8 *vcs = NULL;
            int vcs_step = 4;
            /* only the whole screen mode of colour calculation is handled */
            bool lcc = cc_on && ((reg[R_CCCTL] >> n) & 1) && !((reg[R_SFCCMD] >> (n * 2)) & 3);
            unsigned lratio = (reg[R_CCRNA + (n >> 1)] >> ((n & 1) * 8)) & 31;
            bool windowed = window_line(reg, (reg[R_WCTLA + (n >> 1)] >> ((n & 1) * 8)) & 0xFF, row, width, hide);

            if (n < 2) {
                /* line scroll: a table with, for each line (or group of
                 * lines), an X offset, a Y coordinate and a zoom, whichever
                 * are enabled. Vertical cell scroll: a Y offset for each 8
                 * pixel column. */
                unsigned sc = (reg[R_SCRCTL] >> (n * 8)) & 0x3F;
                if (sc & 0x0E) {
                    u32 addr = ((((u32)reg[R_LSTA0U + n * 2] & 7) << 16) | reg[R_LSTA0U + n * 2 + 1]) * 2;
                    u32 per = ((sc >> 1) & 1) + ((sc >> 2) & 1) + ((sc >> 3) & 1);
                    addr += ((u32)line >> ((sc >> 4) & 3)) * per * 4;
                    if (sc & 2) { xf += be_read(&sat->vdp2_vram[addr & VRAM_MASK & ~3u], 4) & 0x07FFFF00; addr += 4; }
                    if (sc & 4) { yf = L->scy + (be_read(&sat->vdp2_vram[addr & VRAM_MASK & ~3u], 4) & 0x07FFFF00); addr += 4; }
                    if (sc & 8) zmx = be_read(&sat->vdp2_vram[addr & VRAM_MASK & ~3u], 4) & 0x0007FF00;
                }
                if (sc & 1) {
                    u32 addr = ((((u32)reg[R_VCSTAU] & 7) << 16) | reg[R_VCSTAU + 1]) * 2;
                    /* with both screens scrolling this way their entries alternate */
                    if ((reg[R_SCRCTL] & 0x0101) == 0x0101) { vcs_step = 8; addr += (u32)n * 4; }
                    vcs = &sat->vdp2_vram[addr & VRAM_MASK & ~3u];
                }
            }
            cell_t cell = { ~0u, 0, 0, 0, 0 };
            for (int x = 0; x < width; x++, xf += zmx) {
                u32 rgb, y = yf;
                if (state[x] == DONE || (windowed && hide[x]))
                    continue;
                if (vcs)
                    y += be_read(vcs + (x >> 3) * vcs_step, 4) & 0x07FFFF00;
                if (!layer_pixel(sat, L, xf >> 16, y >> 16, &cell, &rgb))
                    continue;
                SHOW(x, rgb, n, lcc, lratio);
            }
        }
    }

    /* what is left shows the back screen, or is mixed with it */
    unsigned bratio = (reg[R_CCRLB] >> 8) & 31;
    for (int x = 0; x < width && left > 0; x++) {
        if (state[x] == OPEN)
            out[x] = back;
        else if (state[x] == WAITING)
            SHOW(x, back_raw, 4, false, bratio);
    }
#undef SHOW
}
