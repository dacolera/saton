/* SCSP sound chip and its 68000.
 *
 * What exists so far is what the sound driver needs to run: the 68000 on
 * sound RAM, the register file, the three timers and both interrupt
 * controllers (towards the 68000 and towards the main CPU). No sound is
 * generated yet: the slot and DSP registers only hold what was written. */
#include "saturn.h"

#include <string.h>

enum { REG_TIMA = 0x418, REG_TIMB = 0x41A, REG_TIMC = 0x41C,
       REG_SCIEB = 0x41E, REG_SCIPD = 0x420, REG_SCIRE = 0x422,
       REG_MCIEB = 0x424, REG_MCIPD = 0x426, REG_MCIRE = 0x428,
       REG_SCILV0 = 0x42A, REG_SCILV1 = 0x42C, REG_SCILV2 = 0x42E };

enum { INT_CPU = 5, INT_TIMER_A = 6, INT_SAMPLE = 10, INT_MASK = 0x7FF };

#define M68K_CYCLES_PER_SAMPLE 256      /* 11.2896 MHz / 44100 Hz */
#define M68K_PER_SH2_16_16     25836    /* 11.2896 MHz / 28.6364 MHz, 16.16 fixed point */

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
    case 0x408:     return 0;            /* slot monitor: nothing is playing */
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
    if (off >= REG_SCIEB && off <= REG_SCILV2)
        update_irq(sat);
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
}

void scsp_tick(saturn_t *sat, int cycles)
{
    scsp_t *s = &sat->scsp;

    s->frac += (u32)cycles * M68K_PER_SH2_16_16;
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

    memset(&sat->scsp, 0, sizeof sat->scsp);
    m68k_init(&sat->sound_cpu, &bus);
}

void scsp_cpu_reset(saturn_t *sat)
{
    m68k_reset(&sat->sound_cpu);
}
