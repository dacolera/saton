/* SCSP sound chip and its 68000.
 *
 * The 68000 runs on sound RAM next to the register file, the three timers
 * and both interrupt controllers (towards the 68000 and towards the main
 * CPU). The 32 slots play PCM from sound RAM with pitch, loops, envelope,
 * level and pan, mixed to the direct output.
 *
 * The effect DSP runs its 128 step program once per sample on the slots'
 * effect sends and its outputs are mixed back in.
 *
 * Each slot also has an LFO for vibrato and tremolo, and can shift where
 * it reads by what other slots (or itself) played: the sound stack keeps
 * the last two outputs of every slot for that frequency modulation.
 *
 * Not done yet: DMA and MIDI. Envelope times follow the shape of the chip's rate table
 * (halving every four rate steps) rather than its exact step pattern. */
#include "saturn.h"

#include <string.h>

enum { REG_TIMA = 0x418, REG_TIMB = 0x41A, REG_TIMC = 0x41C,
       REG_SCIEB = 0x41E, REG_SCIPD = 0x420, REG_SCIRE = 0x422,
       REG_SCILV0 = 0x424, REG_SCILV1 = 0x426, REG_SCILV2 = 0x428,
       REG_MCIEB = 0x42A, REG_MCIPD = 0x42C, REG_MCIRE = 0x42E };

enum { INT_DMA = 4, INT_CPU = 5, INT_TIMER_A = 6, INT_SAMPLE = 10, INT_MASK = 0x7FF };

#define M68K_CYCLES_PER_SAMPLE 256      /* 11.2896 MHz / 44100 Hz */
#define M68K_PER_LINE_16_16    47023200u /* 11.2896 MHz / 15734.26 Hz, 16.16 fixed point */

static u32 stored(const scsp_t *s, u32 off) { return be_read(&s->reg[off], 2); }

/* Recomputes the level on the 68000 interrupt lines and the request line
 * to the main CPU. */
static void update_irq(saturn_t *sat)
{
    scsp_t *s = &sat->scsp;
    u32 pending = s->scipd & stored(s, REG_SCIEB) & INT_MASK;
    u32 lv0 = stored(s, REG_SCILV0), lv1 = stored(s, REG_SCILV1), lv2 = stored(s, REG_SCILV2);
    int level = 0;

    for (int bit = 0; bit <= 10; bit++) {
        if (!(pending & (1u << bit))) continue;
        int n = bit < 7 ? bit : 7; /* sources 7 and up share one level */
        int l = (int)(((lv0 >> n) & 1) | (((lv1 >> n) & 1) << 1) | (((lv2 >> n) & 1) << 2));
        if (l > level) level = l;
    }
    m68k_set_irq(&sat->sound_cpu, level);

    bool main_req = (s->mcipd & stored(s, REG_MCIEB) & INT_MASK) != 0;
    if (main_req && !s->main_req) {
        scu_raise(sat, SCU_INT_SOUND_REQ);
        scu_dma_trigger(sat, SCU_DMA_SOUND_REQ);
    }
    s->main_req = main_req;
}

/* ---- slots ---------------------------------------------------------------- */

#define EG_MAX     (0x3FFu << 16)
#define EG_START   (0x280u << 16)   /* where an attack starts from */
#define ATT_SILENT 0x400            /* 96 dB down, in steps of 6 dB / 64 */

static u16 gain_tab[64];            /* 2^(-i/64), 1.0 = 4096 */
static u32 decay_step[64];          /* attenuation added per sample */
static u32 attack_mul[64];          /* fraction of the level removed per sample, 16.16 */
static u32 lfo_step[32];            /* LFO turn per sample, a full turn = 2^32 */
static u32 pitch_lfo_mul[8][256];   /* pitch factor by PLFOS and wave value, 16.16 */

/* e^x for the small arguments the pitch LFO needs */
static double exp_small(double x)
{
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 16; k++) {
        term *= x / k;
        sum += term;
    }
    return sum;
}

static void build_tables(void)
{
    static const double quarter[4] = { 6.0 / 6, 6.0 / 7, 6.0 / 8, 6.0 / 10 };
    double g = 4096.0;

    if (gain_tab[0])
        return;
    for (int i = 0; i < 64; i++) {
        gain_tab[i] = (u16)(g + 0.5);
        g *= 0.98922801315; /* 2^(-1/64) */
    }
    /* Full scale times in milliseconds at rate 2: 118200 for a decay and
     * 8100 for an attack. Rates 0 and 1 never move. */
    for (int r = 2; r < 64; r++) {
        double scale = quarter[(r - 2) & 3] / (double)(1u << ((r - 2) >> 2));
        double decay_samples = 118200.0 * scale * 44.1;
        double attack_samples = 8100.0 * scale * 44.1;
        double mul = 65536.0 * 6.9 / attack_samples; /* e-folding: ln(1023) is about 6.9 */

        decay_step[r] = (u32)((double)EG_MAX / decay_samples);
        attack_mul[r] = r >= 62 || mul > 65536.0 ? 65536 : (u32)mul;
    }

    /* LFO frequencies in Hz by LFOF, and the pitch swing in cents at the
     * wave's peak by PLFOS (ST-077, tables 4.21 and 4.24) */
    static const double lfo_hz[32] = {
        0.17, 0.19, 0.23, 0.27, 0.34, 0.39, 0.45, 0.55, 0.68, 0.78, 0.92, 1.10, 1.39, 1.60, 1.87, 2.27,
        2.87, 3.31, 3.92, 4.79, 6.15, 7.18, 8.6, 10.8, 14.4, 17.2, 21.5, 28.7, 43.1, 57.4, 86.1, 172.3 };
    static const double cents[8] = { 0, 7, 13.5, 27, 55, 112, 230, 494 };
    for (int f = 0; f < 32; f++)
        lfo_step[f] = (u32)(lfo_hz[f] * 4294967296.0 / 44100.0);
    for (int d = 0; d < 8; d++)
        for (int v = 0; v < 256; v++) {
            double octaves = cents[d] * (double)(s8)v / 128.0 / 1200.0;
            pitch_lfo_mul[d][v] = (u32)(65536.0 * exp_small(octaves * 0.69314718056) + 0.5);
        }
}

static u32 slot_reg(const scsp_t *s, int n, u32 off) { return be_read(&s->reg[(u32)n * 0x20 + off], 2); }

/* Envelope rate actually used: the register value, scaled by pitch when
 * key rate scaling is on. */
static int eg_rate(const scsp_t *s, int n, u32 rate)
{
    u32 krs = (slot_reg(s, n, 0x0A) >> 10) & 15, pitch = slot_reg(s, n, 0x10);
    int r = (int)rate * 2;

    if (!rate)
        return 0;
    if (krs != 15) {
        int oct = (int)((pitch >> 11) & 15);
        if (oct & 8) oct -= 16;
        r += ((int)krs + oct) * 2 + (int)((pitch >> 9) & 1);
    }
    return r < 0 ? 0 : r > 63 ? 63 : r;
}

static void key_on_execute(saturn_t *sat)
{
    scsp_t *s = &sat->scsp;

    for (int n = 0; n < 32; n++) {
        scsp_slot_t *sl = &s->slot[n];
        bool want = slot_reg(s, n, 0x00) & 0x0800;

        if (want && (!sl->on || sl->eg_state == 3)) {
            sl->on = true;
            sl->stopped = false;
            sl->reverse = false;
            sl->phase = 0;
            sl->eg_state = 0;
            sl->eg = eg_rate(s, n, slot_reg(s, n, 0x08) & 31) >= 62 ? 0 : EG_START;
        } else if (!want && sl->on) {
            sl->eg_state = 3;
        }
    }
}

static void slot_envelope(const scsp_t *s, int n, scsp_slot_t *sl)
{
    u32 r08 = slot_reg(s, n, 0x08), r0a = slot_reg(s, n, 0x0A);

    switch (sl->eg_state) {
    case 0: {
        u32 mul = attack_mul[eg_rate(s, n, r08 & 31)];
        u32 cut = mul ? (u32)(((u64)sl->eg * mul) >> 16) + 16 : 0;
        /* with LPSLNK the attack ends only at the loop start: a level at
         * its top waits there (ST-077, LPSLNK) */
        if (cut >= sl->eg) { sl->eg = 0; if (!(r0a & 0x4000)) sl->eg_state = 1; }
        else sl->eg -= cut;
        break;
    }
    case 1:
        sl->eg += decay_step[eg_rate(s, n, (r08 >> 6) & 31)];
        if ((sl->eg >> 21) >= ((r0a >> 5) & 31)) sl->eg_state = 2;
        break;
    case 2:
        sl->eg += decay_step[eg_rate(s, n, (r08 >> 11) & 31)];
        break;
    default:
        sl->eg += decay_step[eg_rate(s, n, r0a & 31)];
        break;
    }
    /* only a release that dies away frees the slot: one still keyed on
     * stays so, silent, and a later KYONEX does not start it again */
    if (sl->eg >= EG_MAX) { sl->eg = EG_MAX; if (sl->eg_state == 3) sl->on = false; }
}

static s32 slot_wave(saturn_t *sat, u32 ctl, u32 start, u32 pos)
{
    scsp_t *s = &sat->scsp;
    s32 v;

    switch ((ctl >> 7) & 3) {
    case 0:
        if (ctl & 0x10) v = (s8)sat->sound_ram[(start + pos) & 0x7FFFF] * 256;
        else            v = (s16)be_read(&sat->sound_ram[(start + pos * 2) & 0x7FFFE], 2);
        break;
    case 1:
        s->noise = (s->noise >> 1) | (((s->noise ^ (s->noise >> 3)) & 1) << 16);
        v = (s16)(s->noise & 0xFFFF);
        break;
    default:
        v = 0;
        break;
    }
    if (ctl & 0x0200) v ^= 0x7FFF;  /* SBCTL: flip the magnitude bits */
    if (ctl & 0x0400) v ^= ~0x7FFF; /* and the sign */
    return (s16)v;
}

static s32 apply_att(s32 v, u32 att)
{
    return att >= ATT_SILENT ? 0 : (v * gain_tab[att & 63]) >> (12 + (att >> 6));
}

/* Adds a signal to the stereo mix through a send level (0 off, 7 full,
 * 6 dB steps) and a pan (3 dB steps, 15 = off on that side). */
static void output(const scsp_t *s, s32 v, u32 level, u32 pan, s32 *left, s32 *right)
{
    u32 mvol = be_read(&s->reg[0x400], 2) & 15;

    if (!level || !mvol)
        return;
    u32 att = (7 - level) * 64 + (15 - mvol) * 32;
    u32 side = (pan & 15) == 15 ? ATT_SILENT : (pan & 15) * 32;
    *left  += apply_att(v, att + (pan & 0x10 ? 0 : side));
    *right += apply_att(v, att + (pan & 0x10 ? side : 0));
}

/* LFO wave value 0-255 at a position 0-255 */
static u32 lfo_wave(const scsp_slot_t *sl, u32 wave, u32 pos)
{
    switch (wave) {
    case 0:  return pos;                                     /* sawtooth */
    case 1:  return pos < 128 ? 0 : 255;                     /* square */
    case 2:  return pos < 128 ? pos * 2 : 511 - pos * 2;     /* triangle */
    default: return sl->lfo_noise;                           /* noise */
    }
}

/* Advances one slot by one output sample and adds it to the mix. */
static void slot_run(saturn_t *sat, int n, s32 *left, s32 *right)
{
    scsp_t *s = &sat->scsp;
    scsp_slot_t *sl = &s->slot[n];
    u32 ctl = slot_reg(s, n, 0x00), pitch = slot_reg(s, n, 0x10), out = slot_reg(s, n, 0x16);
    u32 start = ((ctl & 15) << 16) | slot_reg(s, n, 0x02);
    u32 lsa = slot_reg(s, n, 0x04), lea = slot_reg(s, n, 0x06);
    u32 pos, frac;
    int oct = (int)((pitch >> 11) & 15);
    /* FNS is the fraction under a leading one. Bit 10, which the manual
     * leaves out, turns that leading one off: voices streamed at a
     * quarter of the output rate use 0x7E00 (OCT -1, FNS 0x200 with bit
     * 10), which plays at 11025 Hz, not 33075. */
    u64 inc = (u64)((pitch & 0x7FF) ^ 0x400) << 8;

    /* LFO: sawtooth, square, triangle or noise, 256 steps a turn. The
     * pitch side is the same wave with its top bit turned over, so it
     * swings both ways around the note. */
    u32 lfo_reg = slot_reg(s, n, 0x12);
    if (lfo_reg & 0x8000) { /* LFORE holds it at the start */
        sl->lfo = 0;
    } else {
        u32 was = sl->lfo >> 24;
        sl->lfo += lfo_step[(lfo_reg >> 10) & 31];
        if (sl->lfo >> 24 != was) {
            s->noise = (s->noise >> 1) | (((s->noise ^ (s->noise >> 3)) & 1) << 16);
            sl->lfo_noise = (u8)s->noise;
        }
    }
    u32 lpos = sl->lfo >> 24;
    u32 alfo = lfo_wave(sl, (lfo_reg >> 3) & 3, lpos);
    u32 plfo = lfo_wave(sl, (lfo_reg >> 8) & 3, lpos) ^ 0x80;

    /* FM: the average of two sound stack entries, scaled by MDL, moves
     * where the sample is read (by up to 2^MDL samples at full scale) */
    u32 sp = (s->sous_gen * 32 + (u32)n) & 63;
    u32 fm = slot_reg(s, n, 0x0E), mdl = fm >> 12;
    s64 read = (s64)sl->phase;
    if (mdl > 4) {
        s32 x = (s16)stored(s, 0x600 + ((sp + ((fm >> 6) & 63)) & 63) * 2);
        s32 y = (s16)stored(s, 0x600 + ((sp + (fm & 63)) & 63) * 2);
        read += (s64)((x + y) >> 1) * ((s64)1 << (mdl + 3));
    }
    pos = (u32)(read >> 18);
    frac = (u32)(read >> 4) & 0x3FFF;

    /* the sample, linearly interpolated */
    s32 a = slot_wave(sat, ctl, start, pos);
    s32 b = slot_wave(sat, ctl, start, sl->reverse ? (pos ? pos - 1 : 0) : pos + 1);
    s32 v = sl->stopped ? 0 : a + (((b - a) * (s32)frac) >> 14);

    /* level: envelope, LFO tremolo, total level, send level and pan, all
     * in 6/64 dB steps (ALFOS 7 swings 24 dB); SDIR sends the sample out
     * without envelope or total level */
    u32 eg = sl->eg_state == 0 && (slot_reg(s, n, 0x08) & 0x20) ? 0 : sl->eg >> 16;
    u32 alfos = lfo_reg & 7;
    u32 disdl = out >> 13, pan = (out >> 8) & 31;
    u32 imxl = slot_reg(s, n, 0x14) & 7;
    u32 r0c = slot_reg(s, n, 0x0C);
    if (!(r0c & 0x100))
        v = apply_att(v, eg + (r0c & 0xFF) * 4 + (alfos ? alfo >> (7 - alfos) : 0));
    if (!(r0c & 0x200)) /* STWINH keeps it off the sound stack */
        be_write(&s->reg[0x600 + sp * 2], (u32)(v > 32767 ? 32767 : v < -32768 ? -32768 : v) & 0xFFFF, 2);
    output(s, v, disdl, pan, left, right);
    if (imxl) /* effect send into one of the DSP inputs */
        s->mixs[(slot_reg(s, n, 0x14) >> 3) & 15] += (v << 4) >> (7 - imxl);

    /* next position */
    if (oct & 8) inc >>= 16 - oct; else inc <<= oct;
    if (lfo_reg & 0xE0) /* PLFOS: vibrato */
        inc = (inc * pitch_lfo_mul[(lfo_reg >> 5) & 7][plfo]) >> 16;
    if (sl->stopped) {
        /* nothing more to read */
    } else if (!sl->reverse) {
        sl->phase = (sl->phase + inc) & ((1ull << 34) - 1); /* a 16 bit sample counter */
        pos = (u32)(sl->phase >> 18);
        switch ((ctl >> 5) & 3) {
        case 0: /* loop off: the reading stops at the end, the envelope and
                 * the key stay as they are until a key off (ST-077, LPCTL).
                 * Ending the slot there let the next KYONEX, from any slot,
                 * start it again: Sega Rally's menu sounds played over and
                 * over. */
            if (pos >= lea) sl->stopped = true;
            break;
        case 1: /* back by the loop's length: with the end on the start
                 * that is nothing, and the counter runs on through all
                 * 65536 samples. Streamed sound plays a 128K ring of 16
                 * bit samples with both at 0. */
            if (pos >= lea) {
                if (lea > lsa) sl->phase -= (u64)(lea - lsa) << 18;
                else if (lea < lsa) sl->phase = (u64)lsa << 18;
            }
            break;
        case 2: if (pos >= lsa) { sl->reverse = true; sl->phase = (u64)lea << 18; } break;
        default: if (pos >= lea) { sl->reverse = true; sl->phase = (u64)lea << 18; } break;
        }
    } else {
        bool under = sl->phase < inc;
        sl->phase = under ? 0 : sl->phase - inc;
        if (under || (u32)(sl->phase >> 18) <= lsa) {
            if (((ctl >> 5) & 3) == 3) { sl->reverse = false; sl->phase = (u64)lsa << 18; }
            else sl->phase = (u64)lea << 18;
        }
    }
    /* LPSLNK: reaching the loop start ends the attack, at whatever
     * level it got to */
    if (sl->eg_state == 0 && (slot_reg(s, n, 0x0A) & 0x4000) && (u32)(sl->phase >> 18) >= lsa)
        sl->eg_state = 1;
    slot_envelope(s, n, sl);
}

/* ---- effect DSP -------------------------------------------------------------
 *
 * A 128 step microprogram per sample. Each step multiplies X (an input or
 * a work value) by Y (a coefficient), adds B, and can store the shifted
 * result in the work ring, in the delay memory in sound RAM, or in one of
 * the 16 outputs. Delay memory holds 16 bit floating point values. */

static s32 sext24(s32 v) { return (s32)((u32)v << 8) >> 8; }

static s32 sat24(s32 v) { return v > 0x7FFFFF ? 0x7FFFFF : v < -0x800000 ? -0x800000 : v; }

static u16 dsp_pack(s32 val)
{
    u32 sign = ((u32)val >> 23) & 1;
    u32 t = ((u32)val ^ ((u32)val << 1)) & 0xFFFFFF;
    u32 exponent = 0;

    for (int k = 0; k < 12; k++) {
        if (t & 0x800000) break;
        t <<= 1;
        exponent++;
    }
    u32 m = exponent < 12 ? ((u32)val << exponent) & 0x3FFFFF : (u32)val << 11;
    return (u16)(((m >> 11) & 0x7FF) | (sign << 15) | (exponent << 11));
}

static s32 dsp_unpack(u32 val)
{
    u32 sign = (val >> 15) & 1, exponent = (val >> 11) & 15;
    u32 u = (val & 0x7FF) << 11;

    if (exponent > 11) { exponent = 11; u |= sign << 22; }
    else u |= (sign ^ 1) << 22;
    u |= sign << 23;
    return sext24((s32)u) >> exponent;
}

static void dsp_run(saturn_t *sat)
{
    scsp_t *s = &sat->scsp;
    u32 rb = be_read(&s->reg[0x402], 2);
    u32 ring_mask = (0x2000u << ((rb >> 7) & 3)) - 1, ring_base = (rb & 0x7F) << 12;
    s32 acc = 0, shifted = 0, memval = 0, y_reg = 0;
    u32 frc = 0, adrs = 0;

    memset(s->efreg, 0, sizeof s->efreg);
    for (int step = 0; step < s->dsp_steps; step++) {
        const u8 *ins = &s->reg[0x800 + step * 8];
        u32 w0 = be_read(ins, 2), w1 = be_read(ins + 2, 2), w2 = be_read(ins + 4, 2), w3 = be_read(ins + 6, 2);
        u32 tra = (w0 >> 8) & 0x7F, twa = w0 & 0x7F, ira = (w1 >> 6) & 0x3F, shift = (w2 >> 4) & 3;
        s32 inputs, b = 0, x, y;

        if (!(w0 | w1 | w2 | w3))
            continue;

        if (ira < 0x20)      inputs = s->mems[ira];
        else if (ira < 0x30) inputs = sext24(s->mixs[ira - 0x20] << 4);
        else if (ira < 0x32) inputs = sext24(s->exts[ira - 0x30] << 8);
        else                 inputs = 0;

        if (w1 & 0x0020) s->mems[w1 & 0x1F] = memval;                 /* IWT */

        if (!(w2 & 0x0002)) {                                         /* ZERO */
            b = w2 & 0x0001 ? acc : s->temp[(tra + s->dsp_dec) & 0x7F]; /* BSEL */
            if (w2 & 0x0004) b = -b;                                  /* NEGB */
        }
        x = w1 & 0x8000 ? inputs : s->temp[(tra + s->dsp_dec) & 0x7F]; /* XSEL */
        switch ((w1 >> 13) & 3) {                                     /* YSEL */
        case 0:  y = (s32)frc; break;
        case 1:  y = (s16)be_read(&s->reg[0x700 + ((w3 >> 9) & 0x3F) * 2], 2) >> 3; break;
        case 2:  y = (y_reg >> 11) & 0x1FFF; break;
        default: y = (y_reg >> 4) & 0x0FFF; break;
        }
        if (w2 & 0x0008) y_reg = inputs;                              /* YRL */

        switch (shift) {
        case 0:  shifted = sat24(acc); break;
        case 1:  shifted = sat24(acc * 2); break;
        case 2:  shifted = sext24(acc * 2); break;
        default: shifted = sext24(acc); break;
        }
        y = (s32)((u32)y << 19) >> 19; /* 13 bit signed */
        acc = (s32)(((s64)x * y) >> 12) + b;

        if (w0 & 0x0080) s->temp[(twa + s->dsp_dec) & 0x7F] = shifted; /* TWT */
        if (w2 & 0x0040)                                              /* FRCL */
            frc = shift == 3 ? (u32)shifted & 0x0FFF : ((u32)shifted >> 11) & 0x1FFF;

        if (w2 & 0x6000) {                                            /* MRD or MWT */
            bool table = w2 & 0x8000;
            u32 addr = be_read(&s->reg[0x780 + ((w3 >> 2) & 0x1F) * 2], 2);

            if (!table) addr += s->dsp_dec;
            if (w3 & 0x0002) addr += adrs & 0x0FFF;                   /* ADREB */
            if (w3 & 0x0001) addr++;                                  /* NXADR */
            addr &= table ? 0xFFFF : ring_mask;
            u8 *mem = &sat->sound_ram[((ring_base + addr) << 1) & 0x7FFFE];
            if ((w2 & 0x2000) && (step & 1))                          /* MRD */
                memval = w3 & 0x8000 ? (s32)((s16)be_read(mem, 2)) * 256 : dsp_unpack(be_read(mem, 2));
            if ((w2 & 0x4000) && (step & 1))                          /* MWT */
                be_write(mem, w3 & 0x8000 ? (u32)(shifted >> 8) & 0xFFFF : dsp_pack(shifted), 2);
        }
        if (w2 & 0x0080)                                              /* ADRL */
            adrs = shift == 3 ? ((u32)shifted >> 12) & 0xFFF : (u32)(inputs >> 16);
        if (w2 & 0x1000) s->efreg[(w2 >> 8) & 15] += shifted >> 8;    /* EWT */
    }
    s->dsp_dec--;
}

static void mix_sample(saturn_t *sat)
{
    scsp_t *s = &sat->scsp;
    s32 left = 0, right = 0;

    memset(s->mixs, 0, sizeof s->mixs);
    for (int n = 0; n < 32; n++) {
        if (s->slot[n].on)
            slot_run(sat, n, &left, &right);
        else if (!(slot_reg(s, n, 0x0C) & 0x200)) /* a silent slot stacks a zero */
            be_write(&s->reg[0x600 + ((s->sous_gen * 32 + (u32)n) & 63) * 2], 0, 2);
    }
    s->sous_gen ^= 1;

    /* The external input is the CD drive's audio. Its two channels go to
     * the output through the effect send level and pan of slots 16 and 17,
     * and are there for the DSP to read as well. */
    cdblock_audio_sample(sat, &s->exts[0], &s->exts[1]);
    for (int n = 0; n < 2; n++) {
        u32 out = slot_reg(s, 16 + n, 0x16);
        if (s->exts[n])
            output(s, s->exts[n], (out >> 5) & 7, out & 31, &left, &right);
    }
    if (s->dsp_steps) {
        /* the DSP outputs come back through the effect sends of slots 0 to 15 */
        dsp_run(sat);
        for (int n = 0; n < 16; n++) {
            u32 out = slot_reg(s, n, 0x16);
            if (s->efreg[n])
                output(s, s->efreg[n], (out >> 5) & 7, out & 31, &left, &right);
        }
    }
    /* DAC18B sends 18 bit words to a converter that takes 16: the
     * console's then plays the sound four times louder, clipped
     * (Virtua Fighter 2 sets it, and plays its CD music 16 dB down) */
    if (be_read(&s->reg[0x400], 2) & 0x0100) {
        left *= 4;
        right *= 4;
    }
    if (s->audio_len < SCSP_AUDIO_MAX) {
        s->audio[s->audio_len * 2]     = (s16)(left  > 32767 ? 32767 : left  < -32768 ? -32768 : left);
        s->audio[s->audio_len * 2 + 1] = (s16)(right > 32767 ? 32767 : right < -32768 ? -32768 : right);
        s->audio_len++;
    }
}

/* ---- registers --------------------------------------------------------------- */

static void raise(saturn_t *sat, int bit)
{
    sat->scsp.scipd |= (u16)(1u << bit);
    sat->scsp.mcipd |= (u16)(1u << bit);
}

static u32 read16(saturn_t *sat, u32 off)
{
    scsp_t *s = &sat->scsp;

    switch (off) {
    case 0x404:     return 0x0900;       /* MIDI: both buffers empty */
    case 0x408: {                        /* monitor of the chosen slot */
        /* CA: play position in 4K samples; SGC: envelope phase; EG: the
         * top five bits of its attenuation, 31 = silent. A slot that is
         * not sounding reads as released and silent. Sound drivers watch
         * EG to know when a released note has died away. */
        const scsp_slot_t *sl = &s->slot[(stored(s, 0x408) >> 11) & 31];
        if (!sl->on)
            return 3u << 5 | 0x1F;
        u32 eg = (sl->eg >= EG_MAX ? EG_MAX : sl->eg) >> 21;
        return (u32)((sl->phase >> 30) & 15) << 7 | (u32)(sl->eg_state & 3) << 5 | eg;
    }
    case REG_SCIPD: return s->scipd;
    case REG_MCIPD: return s->mcipd;
    case REG_SCIRE:
    case REG_MCIRE: return 0;
    }
    /* the DSP outputs of the last sample and the CD audio coming in can be
     * read: sound drivers measure the level of what plays with them */
    if (off >= 0xEC0 && off < 0xEE0)
        return (u16)s->efreg[(off - 0xEC0) / 2];
    if (off == 0xEE0 || off == 0xEE2)
        return (u16)s->exts[(off - 0xEE0) / 2];
    return stored(s, off);
}

static void write16(saturn_t *sat, u32 off, u32 v);

/* The sound chip's own DMA, between sound RAM and its registers. DMEA
 * (0x412 and the top nibble of 0x414) is the RAM address, DRGA (0x414)
 * the register one, DTLG (0x416) the length in bytes. DDIR set copies
 * registers to RAM, DGATE set moves zeros instead of data. It is done at
 * once; DEXE then drops and the DMA end interrupt is raised. Darius II
 * clears its registers this way at boot and waits for DEXE to drop. */
static void dma_run(saturn_t *sat)
{
    scsp_t *s = &sat->scsp;
    u32 ctl = stored(s, 0x416);
    u32 mem = (stored(s, 0x412) & 0xFFFE) | (stored(s, 0x414) & 0xF000) << 4;
    u32 reg = stored(s, 0x414) & 0xFFE;
    u32 len = ctl & 0xFFE;
    bool to_mem = ctl & 0x2000, zero = ctl & 0x4000;

    for (u32 i = 0; i < len; i += 2) {
        u32 m = (mem + i) & 0x7FFFE, r = (reg + i) & 0xFFE;
        if (to_mem)
            be_write(&sat->sound_ram[m], zero ? 0 : read16(sat, r), 2);
        else if (r != 0x416)
            write16(sat, r, zero ? 0 : be_read(&sat->sound_ram[m], 2));
    }
    be_write(&s->reg[0x416], ctl & ~0x1000u, 2);
    raise(sat, INT_DMA);
    update_irq(sat);
}

static void write16(saturn_t *sat, u32 off, u32 v)
{
    scsp_t *s = &sat->scsp;

    switch (off) {
    case REG_TIMA: case REG_TIMB: case REG_TIMC: {
        int t = (int)(off - REG_TIMA) / 2;
        s->timer[t] = (u8)v;
        s->timer_div[t] = 0;
        break;
    }
    case REG_SCIPD: if (v & (1u << INT_CPU)) s->scipd |= 1u << INT_CPU; update_irq(sat); return;
    case REG_MCIPD: if (v & (1u << INT_CPU)) s->mcipd |= 1u << INT_CPU; update_irq(sat); return;
    case REG_SCIRE: s->scipd &= (u16)~v; update_irq(sat); return;
    case REG_MCIRE: s->mcipd &= (u16)~v; update_irq(sat); return;
    }
    be_write(&s->reg[off], v, 2);
    if (off >= REG_SCIEB && off <= REG_MCIRE)
        update_irq(sat);
    if (off >= 0x800 && off < 0xC00 && v && (int)((off - 0x800) / 8) >= s->dsp_steps)
        s->dsp_steps = (int)((off - 0x800) / 8) + 1; /* the program got longer */
    if (off < 0x400 && !(off & 0x1F) && (v & 0x1000)) {
        /* KYONEX is a trigger, written and never held: kept in the
         * register, a byte write to the other half of the word would
         * carry it again and key every slot a second time. */
        be_write(&s->reg[off], v & ~0x1000u, 2);
        key_on_execute(sat); /* every slot takes its KYONB now */
    }
    if (off == 0x416 && (v & 0x1000))
        dma_run(sat);
}

u32 scsp_read(saturn_t *sat, u32 addr, unsigned size)
{
    u32 off = addr & 0xFFE;

    if (size == 1) {
        u32 w = read16(sat, off);
        return addr & 1 ? w & 0xFF : w >> 8;
    }
    if (size == 2)
        return read16(sat, off);
    return (read16(sat, off) << 16) | read16(sat, (off + 2) & 0xFFE);
}

void scsp_write(saturn_t *sat, u32 addr, u32 value, unsigned size)
{
    u32 off = addr & 0xFFE;

    /* TxCTL alone, the upper byte of a timer register: the count goes on;
     * it starts again only when TIMx itself is written */
    if (size == 1 && !(addr & 1) && off >= REG_TIMA && off <= REG_TIMC) {
        be_write(&sat->scsp.reg[off], (stored(&sat->scsp, off) & 0x00FF) | ((value & 0xFF) << 8), 2);
        return;
    }
    if (size == 1) {
        u32 w = stored(&sat->scsp, off);
        w = addr & 1 ? (w & 0xFF00) | (value & 0xFF) : (w & 0x00FF) | ((value & 0xFF) << 8);
        write16(sat, off, w);
    } else if (size == 2) {
        write16(sat, off, value & 0xFFFF);
    } else {
        write16(sat, off, value >> 16);
        write16(sat, (off + 2) & 0xFFE, value & 0xFFFF);
    }
}

/* One output sample went by (44.1 kHz): the timers count on this clock. */
static void sample(saturn_t *sat)
{
    scsp_t *s = &sat->scsp;

    for (int t = 0; t < 3; t++) {
        unsigned prescale = (stored(s, REG_TIMA + (u32)t * 2) >> 8) & 7;
        if (++s->timer_div[t] < (1u << prescale))
            continue;
        s->timer_div[t] = 0;
        /* an up counter that asks for its interrupt as it reaches FF
         * (ST-077, TIMA): (255 - TIMx) counts after it was set */
        if (++s->timer[t] == 0xFF)
            raise(sat, INT_TIMER_A + t);
    }
    raise(sat, INT_SAMPLE);
    update_irq(sat);
    mix_sample(sat);
}

void scsp_tick(saturn_t *sat, int cycles)
{
    scsp_t *s = &sat->scsp;

    /* 717.5 68000 cycles per video line, whatever the SH-2 clock is */
    /* runs once per main CPU instruction: the two known line lengths get
     * constants instead of a division */
    u32 per_line = (u32)sat->vdp2.cycles_per_line;
    u32 rate = per_line == 1708 ? M68K_PER_LINE_16_16 / 1708
             : per_line == 1820 ? M68K_PER_LINE_16_16 / 1820
             : M68K_PER_LINE_16_16 / per_line;
    s->frac += (u32)cycles * rate;
    s->debt += s->frac >> 16;
    s->frac &= 0xFFFF;
    while (s->debt > 0) {
        int n = sat->smpc.sndres ? (int)s->debt : m68k_step(&sat->sound_cpu);
        s->debt -= n;
        s->sample_cycles += n;
        while (s->sample_cycles >= M68K_CYCLES_PER_SAMPLE) {
            s->sample_cycles -= M68K_CYCLES_PER_SAMPLE;
            sample(sat);
        }
    }
}

/* ---- the 68000's view of memory -------------------------------------------- */

static u32 sound_read(void *ctx, u32 addr, unsigned size)
{
    saturn_t *sat = ctx;

    if (addr < 0x80000) /* the space of a second chip above reads nothing */
        return be_read(&sat->sound_ram[addr & ~(u32)(size - 1)], size);
    if (addr < 0x100000)
        return 0;
    if (addr < 0x101000)
        return scsp_read(sat, addr, size);
    return size == 1 ? 0xFF : 0xFFFF;
}

static void sound_write(void *ctx, u32 addr, u32 value, unsigned size)
{
    saturn_t *sat = ctx;

    if (addr < 0x80000)
        be_write(&sat->sound_ram[addr & ~(u32)(size - 1)], value, size);
    else if (addr < 0x101000)
        scsp_write(sat, addr, value, size);
}

void scsp_init(saturn_t *sat)
{
    m68k_bus_t bus = { sat, sound_read, sound_write };

    build_tables();
    sat->sound_cpu.bus = bus;
}

void scsp_reset(saturn_t *sat)
{
    m68k_bus_t bus = { sat, sound_read, sound_write };

    build_tables();
    memset(&sat->scsp, 0, sizeof sat->scsp);
    sat->scsp.noise = 1;
    m68k_init(&sat->sound_cpu, &bus);
}

void scsp_cpu_reset(saturn_t *sat)
{
    m68k_reset(&sat->sound_cpu);
}
