/* VDP2 rendering: normal scroll screens NBG0-NBG3 and the rotation scroll
 * screen RBG0, one scanline at a time.
 *
 * Done: cell and bitmap formats, 16 / 256 / 2048 colours and RGB, 1x1 and
 * 2x2 characters, one and two word pattern names, plane sizes, scroll,
 * zoom (NBG0/1), colour RAM modes, priorities, back screen, colour offset.
 * The sprite layer comes from the VDP1 frame buffer on display.
 * Line scroll, vertical cell scroll, rectangular windows and double
 * density interlace are also done. Colour calculation between the top
 * screen and the one under it is done for whole screens and for sprites,
 * by ratio or by addition.
 * RBG0 has both rotation parameters, coefficient tables (scale or
 * viewpoint, per line or per dot) and the screen over modes; RBG1 takes
 * parameter B and the display settings of NBG0, and turns off the NBGs.
 * The line colour screen (one colour RAM entry per line, or one for the
 * whole screen) goes under the screens that ask for it, and colour
 * calculation then mixes them with it.
 * Line windows, the sprite window and the colour calculation window.
 * Special priority and special colour calculation (per character, per
 * dot by special code, or by the top bit of the colour), and sprite
 * shadows (normal and top bit, the transparent kind too).
 * Mosaic: each block of dots shows the dot at its top left corner
 * (rotation screens only across, and NBG0/1 lose vertical cell scroll).
 * Line colour from two word rotation coefficients, extended (three
 * screen) colour calculation and gradation. Rotation start values are
 * read once a frame, or again on the lines RPRCTL asks for. */
#include "saturn.h"
#include <string.h>

enum {
    R_TVMD = 0x00 / 2, R_RAMCTL = 0x0E / 2, R_CYCA0L = 0x10 / 2, R_BGON = 0x20 / 2, R_CHCTLA = 0x28 / 2,
    R_CHCTLB = 0x2A / 2, R_BMPNA = 0x2C / 2, R_PNCN0 = 0x30 / 2, R_PLSZ = 0x3A / 2,
    R_MPOFN = 0x3C / 2, R_MPABN0 = 0x40 / 2, R_SCXIN0 = 0x70 / 2, R_SCXIN1 = 0x80 / 2,
    R_SCXN2 = 0x90 / 2, R_SCRCTL = 0x9A / 2, R_VCSTAU = 0x9C / 2, R_LSTA0U = 0xA0 / 2,
    R_BKTAU = 0xAC / 2, R_WPSX0 = 0xC0 / 2, R_WCTLA = 0xD0 / 2, R_SPCTL = 0xE0 / 2, R_CRAOFA = 0xE4 / 2,
    R_CCCTL = 0xEC / 2, R_SFCCMD = 0xEE / 2, R_CCRSA = 0x100 / 2, R_CCRNA = 0x108 / 2, R_CCRLB = 0x10E / 2,
    R_CRAOFB = 0xE6 / 2, R_PRISA = 0xF0 / 2, R_PRINA = 0xF8 / 2,
    R_PRINB = 0xFA / 2, R_CLOFEN = 0x110 / 2, R_CLOFSL = 0x112 / 2, R_COAR = 0x114 / 2,
    R_BMPNB = 0x2E / 2, R_PNCR = 0x38 / 2, R_MPOFR = 0x3E / 2, R_MPABRA = 0x50 / 2,
    R_RPMD = 0xB0 / 2, R_KTCTL = 0xB4 / 2, R_KTAOF = 0xB6 / 2, R_OVPNRA = 0xB8 / 2,
    R_RPTAU = 0xBC / 2, R_PRIR = 0xFC / 2, R_CCRR = 0x10C / 2,
    R_LCTAU = 0xA8 / 2, R_LNCLEN = 0xE8 / 2, R_LWTA0U = 0xD8 / 2,
    R_MZCTL = 0x22 / 2, R_RPRCTL = 0xB2 / 2, R_SFSEL = 0x24 / 2, R_SFCODE = 0x26 / 2, R_SDCTL = 0xE2 / 2, R_SFPRMD = 0xEA / 2
};

/* What a fetched dot carries besides its colour: its colour RAM index
 * (or DOT_RGB for direct colour) and the special priority and special
 * colour calculation bits of its character or bitmap. */
#define DOT_RGB  0x8000u
#define DOT_SPR  0x10000u
#define DOT_SCC  0x20000u
#define DOT_LC   0x80000000u   /* bits 30-24: line colour from a coefficient */

typedef struct {
    bool on, bitmap, opaque;       /* opaque: dot 0 is drawn too */
    int  prio;
    int  depth;                    /* 0: 16, 1: 256, 2: 2048, 3: RGB555, 4: RGB888 */
    int  cell_shift;               /* 3 = 8x8 characters, 4 = 16x16 */
    int  pn_words;
    u16  pncn;
    int  plane_xs, plane_ys;       /* plane size in pages, as shifts */
    u32  page_bytes;
    u32  map[16];                  /* VRAM address of planes A-D, A-P for rotation */
    int  map_ws, map_hs;           /* size of the whole map in dots, as shifts */
    int  plane_cols;               /* planes in a row of the map, as a shift */
    int  over;                     /* rotation: what lies outside the map */
    u16  ovpnr;                    /* rotation: pattern name repeated outside */
    u32  cram_off;
    u32  scx, scy, zmx, zmy;       /* 16.16 fixed point */
    u32  bm_base, bm_pal;
    u32  bm_sp;                    /* bitmap special bits, as DOT_SPR / DOT_SCC */
    int  bm_ws, bm_hs;             /* bitmap size as shifts */
    int  ofs[3];                   /* colour offset per channel */
    u8   pn_deny, cp_deny;         /* VRAM banks with no pattern name / character read */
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
static inline bool fetch_dot(saturn_t *sat, const layer_t *L, u32 base, u32 index, u32 pal, u32 *rgb,
                             u32 *info)
{
    const u8 *vram = sat->vdp2_vram;
    u32 dot;
    /* a bank the cycle pattern gives this screen no slot in reads zero */
#define DENIED(a) ((L->cp_deny >> (((a) & VRAM_MASK) >> 17)) & 1)

    switch (L->depth) {
    case 0:
        dot = DENIED(base + (index >> 1)) ? 0 : vram[(base + (index >> 1)) & VRAM_MASK];
        dot = (index & 1) ? (dot & 0xF) : (dot >> 4);
        if (!dot && !L->opaque) return false;
        *info = ((pal << 4) | dot) + L->cram_off;
        *rgb = cram_color(sat, *info);
        return true;
    case 1:
        dot = DENIED(base + index) ? 0 : vram[(base + index) & VRAM_MASK];
        if (!dot && !L->opaque) return false;
        *info = (((pal & 0x70) << 4) | dot) + L->cram_off;
        *rgb = cram_color(sat, *info);
        return true;
    case 2:
        dot = DENIED(base + index * 2) ? 0 : be_read(&vram[(base + index * 2) & VRAM_MASK & ~1u], 2) & 0x7FF;
        if (!dot && !L->opaque) return false;
        *info = dot + L->cram_off;
        *rgb = cram_color(sat, *info);
        return true;
    case 3:
        dot = DENIED(base + index * 2) ? 0 : be_read(&vram[(base + index * 2) & VRAM_MASK & ~1u], 2);
        if (!(dot & 0x8000) && !L->opaque) return false;
        *info = DOT_RGB;
        *rgb = rgb555(dot);
        return true;
    default:
        dot = DENIED(base + index * 4) ? 0 : be_read(&vram[(base + index * 4) & VRAM_MASK & ~3u], 4);
        if (!(dot & 0x80000000u) && !L->opaque) return false;
        *info = DOT_RGB;
        *rgb = ((dot & 0xFF) << 16) | (dot & 0xFF00) | ((dot >> 16) & 0xFF);
        return true;
    }
#undef DENIED
}

/* Where the dots of one row of eight of a character are, as its pattern
 * name says. Neighbouring dots of a line share it, so the map is looked up
 * once for every eight dots and not once per dot. */
typedef struct {
    u32 key;           /* row and column of eight in the map, ~0 = nothing kept */
    u32 base, row;     /* pixel data address and number of the first dot of the row */
    u32 flip;          /* 7 when the row is read backwards */
    u32 pal;
    u32 sp;            /* special bits, as DOT_SPR / DOT_SCC */
    bool blank;        /* no character read in its bank: every dot is 0 */
} cell_t;

/* The character a pattern name points at, and where dot px, py of the
 * screen falls in it. words is 1 or 2, the size of pn. */
static void decode_pn(const layer_t *L, u32 pn, int words, u32 px, u32 py, cell_t *cell)
{
    const unsigned cs = (unsigned)L->cell_shift;
    u32 ch, pal;
    bool xflip, yflip;

    if (words == 2) {
        yflip = (pn >> 31) & 1;
        xflip = (pn >> 30) & 1;
        pal = (pn >> 16) & 0x7F;
        ch = pn & 0x7FFF;
        cell->sp = ((pn >> 29) & 1 ? DOT_SPR : 0) | ((pn >> 28) & 1 ? DOT_SCC : 0);
    } else {
        u32 scn = L->pncn & 0x1F, splt = (L->pncn >> 5) & 7;
        bool wide = (L->pncn & 0x4000) != 0; /* 12-bit character number, no flip */

        cell->sp = ((L->pncn >> 9) & 1 ? DOT_SPR : 0) | ((L->pncn >> 8) & 1 ? DOT_SCC : 0);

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

static void cell_lookup(saturn_t *sat, const layer_t *L, u32 x, u32 y, cell_t *cell)
{
    const u8 *vram = sat->vdp2_vram;
    const unsigned pxs = 9 + (unsigned)L->plane_xs, pys = 9 + (unsigned)L->plane_ys;
    const unsigned cs = (unsigned)L->cell_shift;
    unsigned plane = ((y >> pys) << L->plane_cols) | (x >> pxs);
    u32 px = x & ((1u << pxs) - 1), py = y & ((1u << pys) - 1);
    u32 page = ((py >> 9) << L->plane_xs) + (px >> 9);
    u32 addr = L->map[plane] + page * L->page_bytes;
    const u32 cells = 512u >> cs;
    u32 cx = (px & 511) >> cs, cy = (py & 511) >> cs;
    u32 pn = L->pn_words == 2 ? be_read(&vram[(addr + (cy * cells + cx) * 4) & VRAM_MASK], 4)
                              : be_read(&vram[(addr + (cy * cells + cx) * 2) & VRAM_MASK], 2);
    if ((L->pn_deny >> ((addr & VRAM_MASK) >> 17)) & 1)
        pn = 0;
    decode_pn(L, pn, L->pn_words, px, py, cell);
    cell->blank = (L->cp_deny >> ((cell->base & VRAM_MASK) >> 17)) & 1;
}

/* Dot 0 of a character, for one read from a bank it may not read. */
static bool blank_dot(saturn_t *sat, const layer_t *L, u32 pal, u32 *rgb, u32 *info)
{
    if (!L->opaque)
        return false;
    switch (L->depth) {
    case 0:  *info = (pal << 4) + L->cram_off; break;
    case 1:  *info = ((pal & 0x70) << 4) + L->cram_off; break;
    case 2:  *info = L->cram_off; break;
    default: *info = DOT_RGB; *rgb = 0; return true;
    }
    *rgb = cram_color(sat, *info);
    return true;
}

static inline bool cell_pixel(saturn_t *sat, const layer_t *L, u32 x, u32 y, cell_t *cell, u32 *rgb,
                              u32 *info)
{
    x &= (1u << L->map_ws) - 1;
    y &= (1u << L->map_hs) - 1;
    u32 key = (y << 12) | (x >> 3);

    if (key != cell->key) {
        cell_lookup(sat, L, x, y, cell);
        cell->key = key;
    }
    if (cell->blank ? !blank_dot(sat, L, cell->pal, rgb, info)
                    : !fetch_dot(sat, L, cell->base, cell->row + ((x & 7) ^ cell->flip), cell->pal, rgb, info))
        return false;
    *info |= cell->sp;
    return true;
}

static inline bool layer_pixel(saturn_t *sat, const layer_t *L, u32 x, u32 y, cell_t *cell, u32 *rgb,
                               u32 *info)
{
    if (L->bitmap) {
        x &= (1u << L->bm_ws) - 1;
        y &= (1u << L->bm_hs) - 1;
        if (!fetch_dot(sat, L, L->bm_base, (y << L->bm_ws) + x, L->bm_pal, rgb, info))
            return false;
        *info |= L->bm_sp;
        return true;
    }
    return cell_pixel(sat, L, x, y, cell, rgb, info);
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

/* VRAM banks in which the cycle pattern gives normal screen n no pattern
 * name read (pn) or no character pattern read (cp); what the screen reads
 * there is zero. An undivided VRAM A or B follows the pattern of its first
 * half, high resolution has only the first four slots, and banks holding
 * rotation data are not read by the normal screens. */
static void cycle_deny(const u16 *reg, int n, int depth, u8 *pn, u8 *cp)
{
    const u16 ramctl = reg[R_RAMCTL], bgon = reg[R_BGON];
    const int slots = (reg[R_TVMD] & 2) ? 4 : 8;

    *pn = *cp = 0;
    for (int b = 0; b < 4; b++) {
        int src = b;
        if (b == 1 && !(ramctl & 0x100)) src = 0;
        if (b == 3 && !(ramctl & 0x200)) src = 2;
        /* character pattern reads a depth needs in a bank: 1 slot for 16
         * colours, 2 for 256, 4 for 2048 and RGB555, 8 for RGB888 */
        static const int need[5] = { 1, 2, 4, 4, 8 };
        bool has_pn = false;
        int cp_slots = 0;
        for (int t = 0; t < slots; t++) {
            unsigned code = (reg[R_CYCA0L + src * 2 + (t >> 2)] >> (12 - 4 * (t & 3))) & 0xF;
            has_pn |= code == (unsigned)n;
            cp_slots += code == (unsigned)n + 4;
        }
        bool has_cp = cp_slots >= need[depth > 4 || depth < 0 ? 0 : depth];
        bool rot = ((bgon & 0x10) && ((ramctl >> (2 * src)) & 3))
                || ((bgon & 0x30) == 0x30 && b >= 2);
        if (!has_pn || rot) *pn |= (u8)(1u << b);
        if (!has_cp || rot) *cp |= (u8)(1u << b);
    }
}

/* Vertical cell scroll table reads: for each column of 8 dots one entry is
 * read in each slot the cycle pattern of the table's bank gives NBG0 (code
 * 0xC) or NBG1 (0xD), in slot order, and a screen keeps the last entry read
 * in its own slots. The manual asks for one slot per screen, NBG0 first,
 * which gives the alternating table of ST-058. Rockman X3 gives NBG0 two
 * slots: a column steps over two entries and NBG0 takes the second, where
 * the game keeps the offsets its movie needs. A slot reads only for a
 * screen shown with cell scroll on: Soviet Strike leaves an NBG1 slot next
 * to NBG0's with NBG1 off and a table of NBG0 entries alone. Returns false
 * when the bank has no slot for screen n. */
static bool vcs_slots(const u16 *reg, u32 addr, int n, int *step, u32 *off)
{
    const u16 ramctl = reg[R_RAMCTL];
    const int slots = (reg[R_TVMD] & 2) ? 4 : 8;
    int src = (int)((addr >> 17) & 3), count = 0, mine = -1;

    if (src == 1 && !(ramctl & 0x100)) src = 0;
    if (src == 3 && !(ramctl & 0x200)) src = 2;
    for (int t = 0; t < slots; t++) {
        unsigned code = (reg[R_CYCA0L + src * 2 + (t >> 2)] >> (12 - 4 * (t & 3))) & 0xF;
        if (code != 0xC && code != 0xD)
            continue;
        unsigned m = code - 0xC;
        if (!((reg[R_SCRCTL] >> (8 * m)) & 1) || !((reg[R_BGON] >> m) & 1))
            continue;
        if (m == (unsigned)n)
            mine = count;
        count++;
    }
    if (mine < 0)
        return false;
    *step = count * 4;
    *off = (u32)mine * 4;
    return true;
}

static void setup_layer(saturn_t *sat, int n, layer_t *L)
{
    const u16 *reg = sat->vdp2.reg;
    u16 bgon = reg[R_BGON], cha = reg[R_CHCTLA], chb = reg[R_CHCTLB];
    unsigned bmsz = 0, plsz;

    L->on = (bgon >> n) & 1;
    L->opaque = (bgon >> (8 + n)) & 1;
    L->bitmap = false;
    L->pn_deny = L->cp_deny = 0;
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
    L->map_ws = 10 + L->plane_xs;
    L->map_hs = 10 + L->plane_ys;
    L->plane_cols = 1;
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
        L->bm_sp = (((reg[R_BMPNA] >> (8 * n)) >> 5) & 1 ? DOT_SPR : 0)
                 | (((reg[R_BMPNA] >> (8 * n)) >> 4) & 1 ? DOT_SCC : 0);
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
    /* bitmaps too: Aquazone shows a 1024x256 RGB bitmap over all of VRAM
     * with slots only in VRAM A0, and the rest stays clear. The pattern is
     * read for each line, so films that swap it mid frame still show. */
    cycle_deny(reg, n, L->depth, &L->pn_deny, &L->cp_deny);
}

/* ---- rotation scroll screen RBG0 ----------------------------------------
 *
 * Each dot of the screen is mapped to a dot of the plane with rotation
 * parameters read from a table in VRAM (A at the table address, B 0x80
 * after it). With Hcnt, Vcnt the dot and line counters:
 *   Xsp = A(Xst + dXst Vcnt - Px) + B(Yst + dYst Vcnt - Py) + C(Zst - Pz)
 *   Ysp = D(...) + E(...) + F(Zst - Pz)
 *   Xp  = A(Px - Cx) + B(Py - Cy) + C(Pz - Cz) + Cx + Mx, Yp likewise
 *   X   = kx (Xsp + (A dX + B dY) Hcnt) + Xp
 *   Y   = ky (Ysp + (D dX + E dY) Hcnt) + Yp
 * A coefficient table can replace kx and ky, one of them, or Xp, for each
 * line (KAst + dKAst Vcnt) or each dot (+ dKAx Hcnt); a coefficient with
 * its top bit set makes the dot transparent. Values are kept as 16.16
 * fixed point. */

typedef struct {
    layer_t L;
    s64 xsp, ysp, xp, yp, dx, dy, kx, ky;
    s64 ka, dkax;                  /* coefficient address of the line, 16.16 */
    bool kte, kword, per_dot;      /* coefficients on, one word each, per dot */
    bool klce;                     /* two word coefficients carry line colour */
    int  kmode;
    u32  kbase;
    cell_t cell;
} rparam_t;

typedef struct {
    rparam_t p[2];
    int mode;                      /* RPMD */
    bool windowed;                 /* parameter window for mode 3 */
    int hshift;                    /* Hcnt counts pairs of dots in high resolution */
} rot_t;

/* A word of the table with its low six bits cleared (they are not
 * used), sign extended from bit top. */
static s64 tbl(saturn_t *sat, u32 addr, int top)
{
    u32 v = be_read(&sat->vdp2_vram[addr & VRAM_MASK & ~3u], 4) & ~0x3Fu;
    s64 r = (s64)(v & ((2u << top) - 1));
    return (r >> top) & 1 ? r - ((s64)2 << top) : r;
}

static s64 tbl16(saturn_t *sat, u32 addr) /* 14 bit signed integer */
{
    s64 v = (s64)(be_read(&sat->vdp2_vram[addr & VRAM_MASK & ~1u], 2) & 0x3FFF);
    return ((v & 0x2000) ? v - 0x4000 : v) << 16;
}

#define FMUL(a, b) (((a) * (b)) >> 16)

/* Address of the table of rotation parameter n. */
static u32 rp_table(saturn_t *sat, int n)
{
    const u16 *reg = sat->vdp2.reg;
    u32 t = ((((u32)reg[R_RPTAU] & 7) << 16) | (reg[R_RPTAU + 1] & 0xFFFE)) * 2;
    t = (t & ~0xFFu) + (t & 0x7Cu);   /* bit 6 of the word address is ignored */
    return t + (u32)n * 0x80;
}

/* Xst, Yst and KAst are read from the table on the first line, and again
 * on a line where RPRCTL asks for it (the bit then clears); the rest of
 * the table is read on every line. Their deltas count from the line they
 * were read on. */
static void rp_latch(saturn_t *sat, int line)
{
    vdp2_t *v2 = &sat->vdp2;
    for (int n = 0; n < 2; n++) {
        unsigned re = line == 0 ? 7 : (v2->reg[R_RPRCTL] >> (8 * n)) & 7;
        if (!re)
            continue;
        u32 t = rp_table(sat, n);
        if (re & 1) { v2->rp_st[n][0] = tbl(sat, t + 0x00, 28); v2->rp_v0[n][0] = line; }
        if (re & 2) { v2->rp_st[n][1] = tbl(sat, t + 0x04, 28); v2->rp_v0[n][1] = line; }
        if (re & 4) {
            v2->rp_st[n][2] = (s64)(be_read(&sat->vdp2_vram[(t + 0x54) & VRAM_MASK & ~3u], 4) & ~0x3Fu);
            v2->rp_v0[n][2] = line;
        }
    }
    v2->reg[R_RPRCTL] &= (u16)~0x0707u;
}

static void setup_rparam(saturn_t *sat, int n, int line, rparam_t *P, const layer_t *base)
{
    const u16 *reg = sat->vdp2.reg;
    layer_t *L = &P->L;
    *L = *base;

    unsigned plsz = (reg[R_PLSZ] >> (8 + 4 * n)) & 3;
    L->plane_xs = plsz & 1;
    L->plane_ys = (plsz >> 1) & 1;
    L->map_ws = 11 + L->plane_xs;
    L->map_hs = 11 + L->plane_ys;
    L->plane_cols = 2;
    L->over = (reg[R_PLSZ] >> (10 + 4 * n)) & 3;
    L->ovpnr = reg[R_OVPNRA + n];
    u32 mapoff = (reg[R_MPOFR] >> (4 * n)) & 7u;
    u32 mask = ~(u32)((L->plane_xs ? 1 : 0) | (L->plane_ys ? 2 : 0));
    for (int i = 0; i < 16; i++) {
        u32 num = (reg[R_MPABRA + n * 8 + (i >> 1)] >> ((i & 1) * 8)) & 0x3F;
        L->map[i] = (((mapoff << 6) | num) & mask) * L->page_bytes;
    }
    if (L->bitmap)
        L->bm_base = mapoff * 0x20000u;
    P->cell.key = ~0u;

    u32 t = rp_table(sat, n);
    s64 V = line;
    vdp2_t *v2 = &sat->vdp2;
    s64 xst = v2->rp_st[n][0], yst = v2->rp_st[n][1], zst = tbl(sat, t + 0x08, 28);
    s64 dxst = tbl(sat, t + 0x0C, 18), dyst = tbl(sat, t + 0x10, 18);
    s64 dx = tbl(sat, t + 0x14, 18), dy = tbl(sat, t + 0x18, 18);
    s64 a = tbl(sat, t + 0x1C, 19), b = tbl(sat, t + 0x20, 19), c = tbl(sat, t + 0x24, 19);
    s64 d = tbl(sat, t + 0x28, 19), e = tbl(sat, t + 0x2C, 19), f = tbl(sat, t + 0x30, 19);
    s64 px = tbl16(sat, t + 0x34), py = tbl16(sat, t + 0x36), pz = tbl16(sat, t + 0x38);
    s64 cx = tbl16(sat, t + 0x3C), cy = tbl16(sat, t + 0x3E), cz = tbl16(sat, t + 0x40);
    s64 mx = tbl(sat, t + 0x44, 29), my = tbl(sat, t + 0x48, 29);
    s64 xs = xst + dxst * (V - v2->rp_v0[n][0]) - px, ys = yst + dyst * (V - v2->rp_v0[n][1]) - py;
    s64 zs = zst - pz;

    P->xsp = FMUL(a, xs) + FMUL(b, ys) + FMUL(c, zs);
    P->ysp = FMUL(d, xs) + FMUL(e, ys) + FMUL(f, zs);
    P->xp = FMUL(a, px - cx) + FMUL(b, py - cy) + FMUL(c, pz - cz) + cx + mx;
    P->yp = FMUL(d, px - cx) + FMUL(e, py - cy) + FMUL(f, pz - cz) + cy + my;
    P->dx = FMUL(a, dx) + FMUL(b, dy);
    P->dy = FMUL(d, dx) + FMUL(e, dy);
    P->kx = (s64)(s32)(be_read(&sat->vdp2_vram[(t + 0x4C) & VRAM_MASK], 4) << 8) >> 8;
    P->ky = (s64)(s32)(be_read(&sat->vdp2_vram[(t + 0x50) & VRAM_MASK], 4) << 8) >> 8;

    unsigned kt = reg[R_KTCTL] >> (8 * n);
    P->kte = kt & 1;
    P->kword = (kt >> 1) & 1;
    P->kmode = (kt >> 2) & 3;
    P->klce = P->kte && !P->kword && ((kt >> 4) & 1);
    unsigned aos = (reg[R_KTAOF] >> (8 * n)) & 7;
    P->kbase = P->kword ? aos * 0x20000u : (aos & 3) * 0x40000u;
    P->ka = v2->rp_st[n][2] + tbl(sat, t + 0x58, 25) * (V - v2->rp_v0[n][2]);
    P->dkax = tbl(sat, t + 0x5C, 25);
    P->per_dot = P->dkax != 0;
}

/* Reads the coefficient at address ka and puts it in place. Returns false
 * when its top bit is set. */
static bool coefficient(saturn_t *sat, rparam_t *P, s64 ka, s64 *kx, s64 *ky, s64 *xp, u32 *lc)
{
    u32 i = (u32)(ka >> 16), v;
    s64 k;
    if (sat->vdp2.reg[R_RAMCTL] & 0x8000) { /* in the upper half of colour RAM */
        u32 a = 0x800 + ((i & 0x3FF) << (P->kword ? 1 : 2));
        v = P->kword ? be_read(&sat->vdp2_cram[a & 0xFFE], 2) : be_read(&sat->vdp2_cram[a & 0xFFC], 4);
    } else {
        v = P->kword ? be_read(&sat->vdp2_vram[(P->kbase + i * 2) & VRAM_MASK], 2)
                     : be_read(&sat->vdp2_vram[(P->kbase + i * 4) & VRAM_MASK], 4);
    }
    if (P->kword) {
        if (v & 0x8000)
            return false;
        k = (s64)(s16)(u16)(v << 1) >> 1;          /* sign at bit 14 */
        k = P->kmode == 3 ? k << 14 : k << 6;      /* 2 or 10 fraction bits */
    } else {
        if (v & 0x80000000u)
            return false;
        if (P->klce)
            *lc = DOT_LC | (v & 0x7F000000u);
        k = (s64)(s32)(v << 8) >> 8;                /* sign at bit 23 */
        if (P->kmode == 3)
            k <<= 8;                                /* 8 fraction bits */
    }
    switch (P->kmode) {
    case 0:  *kx = *ky = k; break;
    case 1:  *kx = k; break;
    case 2:  *ky = k; break;
    default: *xp = k; break;
    }
    return true;
}

/* Dot x of the line through one parameter; false when nothing shows. */
static bool rot_param_pixel(saturn_t *sat, rparam_t *P, s64 h, u32 *rgb, u32 *info, bool *coef_msb)
{
    s64 kx = P->kx, ky = P->ky, xp = P->xp;
    u32 lc = 0;
    if (P->kte && !coefficient(sat, P, P->ka + P->dkax * h, &kx, &ky, &xp, &lc)) {
        *coef_msb = true;
        return false;
    }
    s64 X = FMUL(kx, P->xsp + P->dx * h) + xp;
    s64 Y = FMUL(ky, P->ysp + P->dy * h) + P->yp;
    s32 x = (s32)(X >> 16), y = (s32)(Y >> 16);
    layer_t *L = &P->L;
    s32 w = L->bitmap ? 1 << L->bm_ws : 1 << L->map_ws, ht = L->bitmap ? 1 << L->bm_hs : 1 << L->map_hs;

    switch (L->over) {
    case 0:
        break;
    case 1:
        if (x < 0 || y < 0 || x >= w || y >= ht) {
            if (L->bitmap)
                return false;
            cell_t c;
            decode_pn(L, L->ovpnr, 1, (u32)x & 511, (u32)y & 511, &c);
            if (!fetch_dot(sat, L, c.base, c.row + (((u32)x & 7) ^ c.flip), c.pal, rgb, info))
                return false;
            *info |= c.sp | lc;
            return true;
        }
        break;
    case 2:
        if (x < 0 || y < 0 || x >= w || y >= ht)
            return false;
        break;
    default:
        if (x < 0 || y < 0 || x >= 512 || y >= 512)
            return false;
        break;
    }
    if (!layer_pixel(sat, L, (u32)x, (u32)y, &P->cell, rgb, info))
        return false;
    *info |= lc;
    return true;
}

static bool rot_pixel(saturn_t *sat, rot_t *R, int x, const u8 *inside, u32 *rgb, u32 *info)
{
    s64 h = x >> R->hshift;
    bool msb = false;
    switch (R->mode) {
    case 0:
        return rot_param_pixel(sat, &R->p[0], h, rgb, info, &msb);
    case 1:
        return rot_param_pixel(sat, &R->p[1], h, rgb, info, &msb);
    case 2:
        /* the top bit of A's coefficient hands the dot to B */
        if (rot_param_pixel(sat, &R->p[0], h, rgb, info, &msb))
            return true;
        return msb && rot_param_pixel(sat, &R->p[1], h, rgb, info, &msb);
    default:
        return rot_param_pixel(sat, &R->p[R->windowed && inside[x] ? 1 : 0], h, rgb, info, &msb);
    }
}

/* RBG0 for a line: the settings of both parameters. Returns false when the
 * screen is not shown. */
static bool setup_rbg0(saturn_t *sat, int line, int width, rot_t *R, layer_t *L)
{
    const u16 *reg = sat->vdp2.reg;
    u16 chb = reg[R_CHCTLB];

    memset(L, 0, sizeof *L);
    L->on = (reg[R_BGON] >> 4) & 1;
    L->opaque = (reg[R_BGON] >> 12) & 1;
    L->prio = reg[R_PRIR] & 7;
    if (!L->on || !L->prio) {
        L->on = false;
        return false;
    }
    L->cell_shift = (chb & 0x100) ? 4 : 3;
    L->bitmap = (chb >> 9) & 1;
    L->depth = (chb >> 12) & 7;
    if (L->depth > 4)
        L->depth = 4;
    L->bm_ws = 9;
    L->bm_hs = (chb & 0x400) ? 9 : 8;
    L->bm_pal = (reg[R_BMPNB] & 7u) << 4;
    L->bm_sp = ((reg[R_BMPNB] >> 5) & 1 ? DOT_SPR : 0) | ((reg[R_BMPNB] >> 4) & 1 ? DOT_SCC : 0);
    L->pncn = reg[R_PNCR];
    L->pn_words = (L->pncn & 0x8000) ? 1 : 2;
    L->page_bytes = (L->cell_shift == 3 ? 0x1000u : 0x400u) * (u32)L->pn_words * 2;
    L->cram_off = (reg[R_CRAOFB] & 7u) << 8;
    color_offset(reg, 4, L->ofs);

    R->mode = reg[R_RPMD] & 3;
    R->hshift = width > 352 ? 1 : 0;
    /* vertical mosaic on RBG0: every line of a block uses the parameters
     * of the block's top line */
    int m_line = line;
    if ((reg[R_MZCTL] >> 4) & 1) {
        int v_mosaic = (int)(reg[R_MZCTL] >> 12) + 1;
        m_line = (line / v_mosaic) * v_mosaic;
    }
    for (int n = 0; n < 2; n++)
        if (R->mode != (n ? 0 : 1))
            setup_rparam(sat, n, m_line, &R->p[n], L);
    return true;
}

/* RBG1: rotation parameter B, drawn with the settings of NBG0 (cells
 * only). The top bit of its coefficients always means transparent. */
static bool setup_rbg1(saturn_t *sat, int line, int width, rot_t *R, layer_t *L)
{
    const u16 *reg = sat->vdp2.reg;
    u16 cha = reg[R_CHCTLA];

    memset(L, 0, sizeof *L);
    L->on = (reg[R_BGON] & 0x30) == 0x30;
    L->opaque = (reg[R_BGON] >> 8) & 1;
    L->prio = reg[R_PRINA] & 7;
    if (!L->on || !L->prio) {
        L->on = false;
        return false;
    }
    L->cell_shift = (cha & 1) ? 4 : 3;
    L->depth = (cha >> 4) & 7;
    if (L->depth > 4)
        L->depth = 4;
    L->pncn = reg[R_PNCN0];
    L->pn_words = (L->pncn & 0x8000) ? 1 : 2;
    L->page_bytes = (L->cell_shift == 3 ? 0x1000u : 0x400u) * (u32)L->pn_words * 2;
    L->cram_off = (reg[R_CRAOFA] & 7u) << 8;
    color_offset(reg, 0, L->ofs);

    R->mode = 1;
    R->windowed = false;
    R->hshift = width > 352 ? 1 : 0;
    setup_rparam(sat, 1, line, &R->p[1], L);
    return true;
}

/* Windows. Each screen has a control byte: for each of the two windows
 * W0 and W1 and for the sprite window an enable bit and an area bit
 * (inside or outside), and a bit that says whether several windows
 * combine with OR or AND. Where the result is true the screen is
 * transparent (for the colour calculation window: not calculated).
 *
 * W0 and W1 are rectangles, unless their line window bit is set: then the
 * left and right edges of each line come from a table in VRAM (start and
 * end, a word each), and only top and bottom from the registers. Edges
 * count as inside; a start past the end leaves the whole line outside.
 * The sprite window is inside where a sprite dot has its top bit set.
 * Fills hide[] and returns false when no window applies. */
typedef struct {
    saturn_t *sat;
    int row, width;
    const u8 *spwin;               /* sprite window bit per dot, NULL when off */
} wctx_t;

static bool window_line(const wctx_t *wc, unsigned ctl, u8 *hide)
{
    const u16 *reg = wc->sat->vdp2.reg;
    int width = wc->width, line = wc->row;
    bool hi = width > 352, use_and = ctl & 0x80;
    bool any = false;

    /* With W0, W1 and the sprite window all off, LOG says it all: OR
     * leaves the whole screen outside the window, AND puts it all inside. */
    if (!(ctl & 0x2A)) {
        if (!use_and)
            return false;
        memset(hide, 1, (size_t)width);
        return true;
    }
    for (int w = 0; w < 3; w++) {
        if (!((ctl >> (w * 2 + 1)) & 1))
            continue;
        bool outside = (ctl >> (w * 2)) & 1;
        if (w == 2) {
            for (int x = 0; x < width; x++) {
                u8 v = (u8)((wc->spwin && wc->spwin[x]) != outside);
                if (!any)         hide[x] = v;
                else if (use_and) hide[x] &= v;
                else              hide[x] |= v;
            }
            any = true;
            continue;
        }
        const u16 *r = &reg[R_WPSX0 + w * 4];
        int sx = r[0] & 0x3FF, sy = r[1] & 0x1FF, ex = r[2] & 0x3FF, ey = r[3] & 0x1FF;
        const u16 *lw = &reg[R_LWTA0U + w * 2];
        if (lw[0] & 0x8000) {
            u32 a = ((((u32)lw[0] & 7) << 16) | (lw[1] & 0xFFFE)) * 2 + (u32)line * 4;
            sx = (int)(be_read(&wc->sat->vdp2_vram[a & VRAM_MASK & ~3u], 2) & 0x3FF);
            ex = (int)(be_read(&wc->sat->vdp2_vram[(a + 2) & VRAM_MASK & ~1u], 2) & 0x3FF);
        }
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
 * in colour calculation and 0x80 plus its ratio where it does.
 * shade[] marks shadows: SHADE_UNDER for a shadow dot, which is not
 * drawn but halves the brightness of the screen under it, SHADE_SELF for
 * a sprite dot with the top bit set, drawn at half brightness. A shadow
 * dot has the colour code that is all ones but its lowest bit; with the
 * top bit shadow (types 2 to 7, palette dots, no sprite window) a dot
 * that is only the top bit is a transparent shadow, shown when SDCTL
 * allows it, with the priority of register 0. */
enum { SHADE_NONE, SHADE_UNDER, SHADE_SELF };

static void sprite_line(saturn_t *sat, int line, int width, u32 *rgb, u8 *prio, u8 *cc, u8 *spwin,
                        u8 *shade)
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
    /* sprite window: the top bit of palette dots of types 2 to 7 */
    bool win = spwin && (reg[R_SPCTL] & 0x10) && !mixed && type >= 2 && type <= 7;
    bool msb_shadow = !(reg[R_SPCTL] & 0x10) && !mixed && type >= 2 && type <= 7;
    bool clear_shadow = msb_shadow && (reg[R_SDCTL] & 0x100);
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
        shade[x] = SHADE_NONE;
        if (spwin)
            spwin[x] = (u8)(win && (pix & 0x8000));
        /* With the sprite window on, the top bit of types 2 to 7 is the
         * window's, even where RGB dots are allowed, and a dot that is only
         * that bit has no colour: The Tower masks its name entry box with a
         * polygon of 0x8000 that way, and the box must show through. Without
         * the window such a dot in an RGB frame is black (Burning Rangers). */
        if (!pix || (pix == 0x8000 && (reg[R_SPCTL] & 0x10) && type >= 2 && type <= 7))
            continue;
        if (msb_shadow && (pix & 0x8000)) {
            pix &= 0x7FFF;
            if (!pix) {
                if (clear_shadow) {
                    shade[x] = SHADE_UNDER;
                    prio[x] = reg[R_PRISA] & 7;
                }
                continue;
            }
            shade[x] = SHADE_SELF;
        }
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
            if (dc == dc_mask[type] - 1u) {
                shade[x] = SHADE_UNDER;
                prio[x] = (reg[R_PRISA + (pr >> 1)] >> ((pr & 1) * 8)) & 7;
                continue;
            }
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

/* Special priority and special colour calculation of one screen (bit:
 * its number in SFPRMD / SFCCMD / SFSEL, NBG0-3 and RBG0 = 4). With
 * special priority the lowest bit of the priority comes from each dot,
 * so the screen shows at two levels. */
typedef struct {
    unsigned prmode, ccmode, base;
    u8 code;                       /* the special codes of the screen */
} special_t;

static bool special_setup(saturn_t *sat, unsigned bit, int prio, int level, special_t *sp)
{
    const u16 *reg = sat->vdp2.reg;
    sp->prmode = (reg[R_SFPRMD] >> (bit * 2)) & 3;
    if (sp->prmode == 3)
        sp->prmode = 0;
    sp->ccmode = (reg[R_SFCCMD] >> (bit * 2)) & 3;
    sp->base = (unsigned)prio & 6;
    sp->code = (u8)(reg[R_SFCODE] >> (((reg[R_SFSEL] >> bit) & 1) ? 8 : 0));
    return sp->prmode ? (prio | 1) == (level | 1) : prio == level;
}

/* Whether a palette dot has one of the special codes: each code bit
 * stands for two values of the lowest four bits of the dot. */
static inline bool special_code(const special_t *sp, u32 info)
{
    return !(info & DOT_RGB) && ((sp->code >> ((info & 0xF) >> 1)) & 1);
}

static inline int special_prio(saturn_t *sat, const special_t *sp, u32 info)
{
    (void)sat;
    bool b = sp->prmode == 1 ? (info & DOT_SPR) != 0 : special_code(sp, info);
    return (int)(sp->base | (b ? 1u : 0u));
}

static inline bool special_cc(saturn_t *sat, const special_t *sp, u32 info)
{
    switch (sp->ccmode) {
    case 0:  return true;
    case 1:  return (info & DOT_SCC) != 0;
    case 2:  return special_code(sp, info);
    default: return (info & DOT_RGB) || cram_msb(sat, info & 0xFFF);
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
     * count lines of that picture, and so do the tables with a word per
     * line (back screen, line colour, line scroll, line windows), which
     * hold the lines of both fields together (ST-058, 7.1 and 7.2); the
     * sprite frame buffer is read once per field line. Single density
     * interlace repeats the same lines in both fields and needs nothing
     * special. */
    bool dense = (reg[R_TVMD] & 0xC0) == 0xC0;
    int row = dense ? line * 2 + (v->odd ? 1 : 0) : line; /* line of the whole picture */

    if (line < 0 || row >= VDP2_MAX_H)
        return;
    rp_latch(sat, line);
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
        bk += (u32)row * 2;
    int bofs[3];
    color_offset(reg, 5, bofs);
    u32 back_raw = rgb555(be_read(&sat->vdp2_vram[bk & VRAM_MASK & ~1u], 2));
    u32 back = apply_offset(back_raw, bofs);

    /* Colour calculation: a screen that has it enabled is mixed with
     * whatever is right under it at that dot, or with the line colour
     * screen when that one is inserted under it. */
    bool cc_on = (reg[R_CCCTL] & 0x5F) != 0;
    u32 lncl = 0, lncl_idx = 0;
    unsigned lncl_ratio = reg[R_CCRLB] & 31;
    bool lc_en[7] = { false };
    {
        unsigned en = reg[R_LNCLEN];
        static const u8 bit_of[7] = { 0, 1, 2, 3, 5, 4, 0 }; /* NBG0-3, sprites, RBG0, RBG1 */
        for (int i = 0; i < 7; i++)
            lc_en[i] = cc_on && ((en >> bit_of[i]) & 1);
        if (en & 0x3F) {
            /* a word per line (per line of the whole picture in double
             * density), or the first word for every line */
            u32 a = ((((u32)reg[R_LCTAU] & 7) << 16) | reg[R_LCTAU + 1]) * 2;
            if (reg[R_LCTAU] & 0x8000)
                a += (u32)row * 2;
            lncl_idx = be_read(&sat->vdp2_vram[a & VRAM_MASK & ~1u], 2) & 0x7FF;
            lncl = cram_color(sat, lncl_idx);
        }
    }
    bool cc_add = (reg[R_CCCTL] & 0x100) != 0, cc_second = (reg[R_CCCTL] & 0x200) != 0;

    layer_t layers[4];
    for (int n = 0; n < 4; n++)
        setup_layer(sat, n, &layers[n]);
    /* the rotation screens: RBG0, and RBG1 in place of the NBGs */
    static __thread rot_t rot[2];  /* large: kept off the stack */
    layer_t rbg[2];
    bool rbg_on[2];
    rbg_on[0] = setup_rbg0(sat, line, width, &rot[0], &rbg[0]);
    rbg_on[1] = rbg_on[0] && setup_rbg1(sat, line, width, &rot[1], &rbg[1]);
    if ((reg[R_BGON] & 0x30) == 0x30)
        for (int n = 0; n < 4; n++)
            layers[n].on = false;
    u32 srgb[VDP2_MAX_W];
    u8  sprio[VDP2_MAX_W], scc[VDP2_MAX_W], spwin[VDP2_MAX_W], shade[VDP2_MAX_W];
    int sofs[3];
    sprite_line(sat, line, width, srgb, sprio, scc, spwin, shade);
    wctx_t wc = { sat, row, width, (reg[R_SPCTL] & 0x10) ? spwin : NULL };

    u8 rp_inside[VDP2_MAX_W];
    if (rbg_on[0] && rot[0].mode == 3)
        rot[0].windowed = window_line(&wc, reg[R_WCTLA + 3] & 0xFF, rp_inside);
    /* the colour calculation window: no calculation where it says so */
    u8 ccwin[VDP2_MAX_W];
    bool ccw_on = window_line(&wc, reg[R_WCTLA + 3] >> 8, ccwin);
    color_offset(reg, 6, sofs);
    bool s_has_ofs = sofs[0] || sofs[1] || sofs[2];

    u8 hide[VDP2_MAX_W];
    if (window_line(&wc, reg[R_WCTLA + 2] >> 8, hide))
        for (int x = 0; x < width; x++)
            if (hide[x]) sprio[x] = 0;

    /* The screens are gone through from the highest priority down (on a
     * tie sprites are over NBG0, NBG0 over NBG1...), so a dot that is
     * already settled is never fetched from the screens under it. A dot
     * is settled by the first screen that shows there, unless that one
     * asks for colour calculation: then it waits for the next one down,
     * which it is mixed with. The colour offset is the top screen's and
     * goes on the result. */
    /* OPEN: nothing yet. WAITING: the top screen waits for the second.
     * Extended colour calculation (three screens) adds: W3, the second
     * waits for the third; W_L2, the line colour went in as the second
     * and waits for the screen under the top; W_L3, both wait for one
     * more screen. */
    enum { OPEN, WAITING, W3, W_L2, W_L3, DONE };
    u8  state[VDP2_MAX_W];
    u32 top[VDP2_MAX_W];            /* colour of a waiting dot */
    u32 mid[VDP2_MAX_W], mid2[VDP2_MAX_W]; /* second (and third) of a waiting dot */
    u8  sratio[VDP2_MAX_W];
    u8  tratio[VDP2_MAX_W], twho[VDP2_MAX_W];
    u8  owho[VDP2_MAX_W];           /* the top screen of a settled dot, 7 = back screen */
    u8  shadowed[VDP2_MAX_W];       /* a shadow sprite was on top */
    bool any_shade = false;
    const int *ofs_of[7] = { layers[0].ofs, layers[1].ofs, layers[2].ofs, layers[3].ofs, sofs,
                             rbg[0].ofs, rbg[1].ofs };
    bool has_ofs[7];
    int left = width;               /* dots not settled yet */

    /* mosaic: a block of mzh dots across and mzv lines down repeats its
     * top left dot; with double density both fields show the same lines */
    unsigned mz = reg[R_MZCTL];
    int mzh = (int)((mz >> 8) & 15) + 1, mzv = (int)(mz >> 12) + 1;
    int mz_line = line - line % mzv;
    int mz_row = dense ? mz_line * 2 : mz_line;

    memset(state, OPEN, (size_t)width);
    memset(shadowed, 0, (size_t)width);

    /* Extended colour calculation, normal TV modes only: the second image
     * is first mixed half and half with the third when its own colour
     * calculation is on. With the line colour screen as the second and
     * LCCCEN on, the screen under the top is mixed in too: line colour 1/2
     * and that screen 1/2, or 1/4 and 1/4 with the one under it when that
     * screen has colour calculation on. */
    u16 ccctl = reg[R_CCCTL];
    bool cc_ext = (ccctl & 0x400) && !(ccctl & 0x8000) && width <= 352;
    bool lc_cc = (ccctl & 0x20) != 0;
    u32 dot_lncl = lncl;            /* the line colour of the dot being shown */

    /* Gradation: the second image of the chosen screen's dots (where it is
     * the top or the second) is that screen blurred across: the dot two to
     * the left and the one to the left a quarter each, the dot itself half.
     * Normal TV modes and colour RAM mode 0 only. */
    int blur_who = -1;
    if ((ccctl & 0x8000) && width <= 352 && !((reg[R_RAMCTL] >> 12) & 3)) {
        static const s8 who_of[8] = { 4, 5, 0, -1, 1, 2, 3, -1 };
        blur_who = who_of[(ccctl >> 12) & 7];
        if (blur_who == 0 && rbg_on[1])
            blur_who = 6;
    }
#define HALF(c)    (((c) >> 1) & 0x7F7F7Fu)
#define QUARTER(c) (((c) >> 2) & 0x3F3F3Fu)
    u32 sblur[VDP2_MAX_W];
    if (blur_who == 4) {
        u32 b1 = 0, b2 = 0;
        for (int x = 0; x < width; x++) {
            u32 c = sprio[x] && shade[x] != SHADE_UNDER ? srgb[x] : 0;
            if (!x) b1 = b2 = c;
            sblur[x] = QUARTER(b2) + QUARTER(b1) + HALF(c);
            b2 = b1; b1 = c;
        }
    }
    for (int n = 0; n < 4; n++)
        has_ofs[n] = layers[n].ofs[0] || layers[n].ofs[1] || layers[n].ofs[2];
    has_ofs[4] = s_has_ofs;
    for (int r = 0; r < 2; r++)
        has_ofs[5 + r] = rbg_on[r] && (rbg[r].ofs[0] || rbg[r].ofs[1] || rbg[r].ofs[2]);

/* The top dot mixed with what is under it, colour offset of the top. */
#define FINAL(x, under, r2) do { \
    u32 m_ = blend(top[x], (under), cc_second ? (unsigned)(r2) : tratio[x], cc_add); \
    out[x] = has_ofs[twho[x]] ? apply_offset(m_, ofs_of[twho[x]]) : m_; \
    state[x] = DONE; left--; \
} while (0)

/* A screen shows colour c at dot x; cc and ratio are its colour calculation. */
#define SHOW(x, c, who, cc_, ratio) do { \
    switch (state[x]) { \
    case OPEN: { \
        bool cc = (cc_) && !(ccw_on && ccwin[x]); \
        owho[x] = (u8)(who); \
        if (cc) { \
            top[x] = (c); tratio[x] = (u8)(ratio); twho[x] = (u8)(who); \
            if (!lc_en[who]) \
                state[x] = WAITING; \
            else if (cc_ext && lc_cc) { \
                mid[x] = dot_lncl; state[x] = W_L2; \
            } else \
                FINAL(x, dot_lncl, lncl_ratio); \
        } else { \
            out[x] = has_ofs[who] ? apply_offset((c), ofs_of[who]) : (c); \
            state[x] = DONE; left--; \
        } \
        break; \
    } \
    case WAITING: \
        if (cc_ext && (cc_)) { mid[x] = (c); sratio[x] = (u8)(ratio); state[x] = W3; } \
        else FINAL(x, (c), (ratio)); \
        break; \
    case W3: \
        FINAL(x, HALF(mid[x]) + HALF(c), sratio[x]); \
        break; \
    case W_L2: \
        if (cc_) { mid2[x] = (c); state[x] = W_L3; } \
        else FINAL(x, HALF(mid[x]) + HALF(c), lncl_ratio); \
        break; \
    default: \
        FINAL(x, HALF(mid[x]) + QUARTER(mid2[x]) + QUARTER(c), lncl_ratio); \
        break; \
    } \
} while (0)

/* The gradation screen: bl is its blurred colour at x. */
#define SHOW_BLUR(x, c, bl, who, cc_, ratio) do { \
    if (state[x] == OPEN) { \
        if ((cc_) && !(ccw_on && ccwin[x])) { \
            owho[x] = (u8)(who); \
            top[x] = (c); tratio[x] = (u8)(ratio); twho[x] = (u8)(who); \
            FINAL(x, (bl), (ratio)); \
        } else { \
            SHOW(x, (c), who, false, ratio); \
        } \
    } else { \
        SHOW(x, (bl), who, (cc_), ratio); \
    } \
} while (0)

    for (int prio = 7; prio >= 1 && left > 0; prio--) {
        for (int x = 0; x < width; x++) {
            if (sprio[x] != prio || state[x] == DONE)
                continue;
            if (shade[x]) {
                any_shade = true;
                if (shade[x] == SHADE_UNDER) {
                    /* only a shadow on top counts; the dot itself is clear */
                    if (state[x] == OPEN)
                        shadowed[x] = 1;
                    continue;
                }
            }
            if (blur_who == 4)
                SHOW_BLUR(x, srgb[x], sblur[x], 4, cc_on && scc[x], scc[x] & 31);
            else
                SHOW(x, srgb[x], 4, cc_on && scc[x], scc[x] & 31);
        }
        /* on a tie RBG0 comes under the sprites, and RBG1 under RBG0 in
         * the place of NBG0, whose colour calculation and window it uses */
        for (int r = 0; r < 2 && left > 0; r++) {
            unsigned bit = r ? 0 : 4;
            special_t sp;
            if (!rbg_on[r] || !special_setup(sat, bit, rbg[r].prio, prio, &sp))
                continue;
            bool lcc = cc_on && ((reg[R_CCCTL] >> bit) & 1);
            unsigned lratio = (r ? reg[R_CCRNA] : reg[R_CCRR]) & 31;
            unsigned wctl = r ? reg[R_WCTLA] & 0xFF : reg[R_WCTLA + 2] & 0xFF;
            bool windowed = window_line(&wc, wctl, hide);
            /* mosaic: across only */
            int bw = ((mz >> (r ? 0 : 4)) & 1) ? mzh : 1;
            bool got = false, blur_me = blur_who == 5 + r;
            u32 brgb = 0, binfo = 0, b1 = 0, b2 = 0, bl = 0;
            for (int x = 0; x < width; x++) {
                u32 rgb = 0, info = 0;
                bool skip = state[x] == DONE || (windowed && hide[x]), ok;
                if (skip && !blur_me)
                    continue;
                if (bw > 1) {
                    if (x % bw == 0)
                        got = rot_pixel(sat, &rot[r], x, rp_inside, &brgb, &binfo);
                    ok = got;
                    rgb = brgb;
                    info = binfo;
                } else {
                    ok = rot_pixel(sat, &rot[r], x, rp_inside, &rgb, &info);
                }
                if (blur_me) {
                    u32 c = ok ? rgb : 0;
                    if (!x) b1 = b2 = c;
                    bl = QUARTER(b2) + QUARTER(b1) + HALF(c);
                    b2 = b1; b1 = c;
                }
                if (skip || !ok)
                    continue;
                if (sp.prmode && special_prio(sat, &sp, info) != prio)
                    continue;
                /* line colour from the coefficient: its lower 7 bits */
                dot_lncl = (info & DOT_LC) ? cram_color(sat, (lncl_idx & 0x780) | ((info >> 24) & 0x7F))
                                           : lncl;
                if (blur_me)
                    SHOW_BLUR(x, rgb, bl, 5 + r, lcc && special_cc(sat, &sp, info), lratio);
                else
                    SHOW(x, rgb, 5 + r, lcc && special_cc(sat, &sp, info), lratio);
            }
            dot_lncl = lncl;
        }
        for (int n = 0; n < 4 && left > 0; n++) {
            const layer_t *L = &layers[n];
            special_t sp;
            if (!L->on || !special_setup(sat, (unsigned)n, L->prio, prio, &sp))
                continue;
            bool mosaic = (mz >> n) & 1;
            int lrow = mosaic ? mz_row : row;
            int bw = mosaic ? mzh : 1;
            u32 yf = L->scy + (u32)lrow * L->zmy;
            u32 xf = L->scx, zmx = L->zmx;
            const u8 *vcs = NULL;
            int vcs_step = 4;
            bool lcc = cc_on && ((reg[R_CCCTL] >> n) & 1);
            unsigned lratio = (reg[R_CCRNA + (n >> 1)] >> ((n & 1) * 8)) & 31;
            bool windowed = window_line(&wc, (reg[R_WCTLA + (n >> 1)] >> ((n & 1) * 8)) & 0xFF, hide);

            if (n < 2) {
                /* line scroll: a table with, for each line (or group of
                 * lines), an X offset, a Y coordinate and a zoom, whichever
                 * are enabled. Vertical cell scroll: a Y offset for each 8
                 * pixel column. */
                unsigned sc = (reg[R_SCRCTL] >> (n * 8)) & 0x3F;
                if (sc & 0x0E) {
                    u32 addr = ((((u32)reg[R_LSTA0U + n * 2] & 7) << 16) | reg[R_LSTA0U + n * 2 + 1]) * 2;
                    u32 per = ((sc >> 1) & 1) + ((sc >> 2) & 1) + ((sc >> 3) & 1);
                    addr += ((u32)lrow >> ((sc >> 4) & 3)) * per * 4;
                    if (sc & 2) { xf += be_read(&sat->vdp2_vram[addr & VRAM_MASK & ~3u], 4) & 0x07FFFF00; addr += 4; }
                    if (sc & 4) {
                        /* with an interval the lines after the one read go
                         * on from its Y by the vertical increment (ST-058,
                         * line scroll interval) */
                        u32 since = (u32)lrow & ((1u << ((sc >> 4) & 3)) - 1);
                        yf = L->scy + (be_read(&sat->vdp2_vram[addr & VRAM_MASK & ~3u], 4) & 0x07FFFF00) + since * L->zmy;
                        addr += 4;
                    }
                    if (sc & 8) zmx = be_read(&sat->vdp2_vram[addr & VRAM_MASK & ~3u], 4) & 0x0007FF00;
                }
                if ((sc & 1) && !mosaic) {
                    u32 addr = ((((u32)reg[R_VCSTAU] & 7) << 16) | reg[R_VCSTAU + 1]) * 2;
                    u32 off;
                    if (vcs_slots(reg, addr, n, &vcs_step, &off))
                        addr += off;
                    /* with both screens scrolling this way their entries alternate */
                    else if ((reg[R_SCRCTL] & 0x0101) == 0x0101) { vcs_step = 8; addr += (u32)n * 4; }
                    vcs = &sat->vdp2_vram[addr & VRAM_MASK & ~3u];
                }
            }
            cell_t cell = { ~0u, 0, 0, 0, 0, 0, false };
            bool got = false, blur_me = blur_who == n;
            u32 brgb = 0, binfo = 0, b1 = 0, b2 = 0, bl = 0;
            for (int x = 0; x < width; x++, xf += zmx) {
                u32 rgb = 0, info = 0, y = yf;
                bool skip = state[x] == DONE || (windowed && hide[x]), ok;
                if (skip && !blur_me)
                    continue;
                if (bw > 1) {
                    if (x % bw == 0)
                        got = layer_pixel(sat, L, xf >> 16, y >> 16, &cell, &brgb, &binfo);
                    ok = got;
                    rgb = brgb;
                    info = binfo;
                } else {
                    if (vcs)
                        y += be_read(vcs + (x >> 3) * vcs_step, 4) & 0x07FFFF00;
                    ok = layer_pixel(sat, L, xf >> 16, y >> 16, &cell, &rgb, &info);
                }
                if (blur_me) {
                    u32 c = ok ? rgb : 0;
                    if (!x) b1 = b2 = c;
                    bl = QUARTER(b2) + QUARTER(b1) + HALF(c);
                    b2 = b1; b1 = c;
                }
                if (skip || !ok)
                    continue;
                if (sp.prmode && special_prio(sat, &sp, info) != prio)
                    continue;
                if (blur_me)
                    SHOW_BLUR(x, rgb, bl, n, lcc && special_cc(sat, &sp, info), lratio);
                else
                    SHOW(x, rgb, n, lcc && special_cc(sat, &sp, info), lratio);
            }
        }
    }

    /* what is left shows the back screen, or is mixed with it */
    unsigned bratio = (reg[R_CCRLB] >> 8) & 31;
    for (int x = 0; x < width && left > 0; x++) {
        if (state[x] == OPEN) {
            out[x] = back;
            owho[x] = 7;
        } else if (state[x] != DONE) {
            SHOW(x, back_raw, 4, false, bratio);
        }
    }
#undef SHOW
#undef SHOW_BLUR
#undef FINAL
#undef HALF
#undef QUARTER

    /* Shadows come last, after colour calculation and colour offset:
     * half the brightness of the top screen where it allows shadows, and
     * of the sprite dots that shade themselves. */
    if (any_shade) {
        static const u8 sd_bit[8] = { 0, 1, 2, 3, 0xFF, 4, 0, 5 };
        unsigned sden = reg[R_SDCTL];
        for (int x = 0; x < width; x++) {
            unsigned w = owho[x];
            bool half = shadowed[x] ? (sd_bit[w] != 0xFF && ((sden >> sd_bit[w]) & 1))
                                    : (w == 4 && shade[x] == SHADE_SELF && sprio[x]);
            if (half)
                out[x] = (out[x] >> 1) & 0x7F7F7F;
        }
    }
}
