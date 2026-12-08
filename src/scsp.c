/* SCSP sound chip and its 68000.
 *
 * The 68000 runs on sound RAM next to the register file, the three timers
 * and both interrupt controllers (towards the 68000 and towards the main
 * CPU). The 32 slots play PCM from sound RAM with pitch, loops, envelope,
 * level and pan, mixed to the direct output.
 *
 * Not done yet: FM between slots, the LFOs, the effect DSP and its sends,
 * DMA and MIDI. Envelope times follow the shape of the chip's rate table
 * (halving every four rate steps) rather than its exact step pattern. */
#include "saturn.h"

#include <string.h>

enum { REG_TIMA = 0x418, REG_TIMB = 0x41A, REG_TIMC = 0x41C,
       REG_SCIEB = 0x41E, REG_SCIPD = 0x420, REG_SCIRE = 0x422,
       REG_SCILV0 = 0x424, REG_SCILV1 = 0x426, REG_SCILV2 = 0x428,
       REG_MCIEB = 0x42A, REG_MCIPD = 0x42C, REG_MCIRE = 0x42E };

enum { INT_CPU = 5, INT_TIMER_A = 6, INT_SAMPLE = 10, INT_MASK = 0x7FF };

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
        if (cut >= sl->eg) { sl->eg = 0; sl->eg_state = 1; }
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
    if (sl->eg >= EG_MAX) { sl->eg = EG_MAX; sl->on = false; }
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

/* Advances one slot by one output sample and adds it to the mix. */
static void slot_run(saturn_t *sat, int n, s32 *left, s32 *right)
{
    scsp_t *s = &sat->scsp;
    scsp_slot_t *sl = &s->slot[n];
    u32 ctl = slot_reg(s, n, 0x00), pitch = slot_reg(s, n, 0x10), out = slot_reg(s, n, 0x16);
    u32 start = ((ctl & 15) << 16) | slot_reg(s, n, 0x02);
    u32 lsa = slot_reg(s, n, 0x04), lea = slot_reg(s, n, 0x06);
    u32 pos = (u32)(sl->phase >> 18), frac = (u32)(sl->phase >> 4) & 0x3FFF;
    int oct = (int)((pitch >> 11) & 15);
    u64 inc = (u64)(0x400 + (pitch & 0x3FF)) << 8;

    /* the sample, linearly interpolated */
    s32 a = slot_wave(sat, ctl, start, pos);
    s32 b = slot_wave(sat, ctl, start, sl->reverse ? (pos ? pos - 1 : 0) : pos + 1);
    s32 v = a + (((b - a) * (s32)frac) >> 14);

    /* level: envelope, total level, send level and pan, all in 6/64 dB steps */
    u32 eg = sl->eg_state == 0 && (slot_reg(s, n, 0x08) & 0x20) ? 0 : sl->eg >> 16;
    u32 disdl = out >> 13, pan = (out >> 8) & 31;
    u32 mvol = be_read(&s->reg[0x400], 2) & 15;
    if (disdl && mvol) {
        u32 att = eg + (slot_reg(s, n, 0x0C) & 0xFF) * 4 + (7 - disdl) * 64 + (15 - mvol) * 32;
        u32 side = (pan & 15) == 15 ? ATT_SILENT : (pan & 15) * 32;
        *left  += apply_att(v, att + (pan & 0x10 ? 0 : side));
        *right += apply_att(v, att + (pan & 0x10 ? side : 0));
    }

    /* next position */
    if (oct & 8) inc >>= 16 - oct; else inc <<= oct;
    if (!sl->reverse) {
        sl->phase += inc;
        pos = (u32)(sl->phase >> 18);
        switch ((ctl >> 5) & 3) {
        case 0: if (pos >= lea) sl->on = false; break;
        case 1: if (pos >= lea) sl->phase = lea > lsa ? sl->phase - ((u64)(lea - lsa) << 18) : (u64)lsa << 18; break;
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
    slot_envelope(s, n, sl);
}

static void mix_sample(saturn_t *sat)
{
    scsp_t *s = &sat->scsp;
    s32 left = 0, right = 0;

    for (int n = 0; n < 32; n++)
        if (s->slot[n].on)
            slot_run(sat, n, &left, &right);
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
    case 0x408: {                        /* monitor: play position of the chosen slot */
        const scsp_slot_t *sl = &s->slot[(stored(s, 0x408) >> 11) & 31];
        return sl->on ? (u32)((sl->phase >> 30) & 15) << 7 : 0;
    }
    case REG_SCIPD: return s->scipd;
    case REG_MCIPD: return s->mcipd;
    case REG_SCIRE:
    case REG_MCIRE: return 0;
    }
    if (off < 0x400 && !(off & 0x1F))
        return stored(s, off) & ~0x1000u; /* KYONEX reads back as zero */
    return stored(s, off);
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
    if (off < 0x400 && !(off & 0x1F) && (v & 0x1000))
        key_on_execute(sat); /* KYONEX: every slot takes its KYONB now */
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
        if (++s->timer[t] == 0)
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
    s->frac += (u32)cycles * (M68K_PER_LINE_16_16 / (u32)sat->vdp2.cycles_per_line);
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

    if (addr < 0x100000)
        return be_read(&sat->sound_ram[addr & 0x7FFFF & ~(u32)(size - 1)], size);
    if (addr < 0x101000)
        return scsp_read(sat, addr, size);
    return size == 1 ? 0xFF : 0xFFFF;
}

static void sound_write(void *ctx, u32 addr, u32 value, unsigned size)
{
    saturn_t *sat = ctx;

    if (addr < 0x100000)
        be_write(&sat->sound_ram[addr & 0x7FFFF & ~(u32)(size - 1)], value, size);
    else if (addr < 0x101000)
        scsp_write(sat, addr, value, size);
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
