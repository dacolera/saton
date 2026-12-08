/* SCU: interrupt controller, DMA and timers (the DSP is not here yet). */
#include "saturn.h"

#include <string.h>

enum {
    REG_D0EN = 0x10 / 4, REG_D0MD = 0x14 / 4,
    REG_T0C = 0x90 / 4, REG_T1S = 0x94 / 4, REG_T1MD = 0x98 / 4,
    REG_IMS = 0xA0 / 4, REG_IST = 0xA4 / 4, REG_VER = 0xC8 / 4
};

static const u8 int_level[14] = { 15, 14, 13, 12, 11, 10, 9, 8, 8, 6, 6, 5, 3, 2 };

/* Puts the highest priority pending, unmasked source on the master's IRL. */
static void update(saturn_t *sat)
{
    scu_t *s = &sat->scu;
    u32 pending = s->ist & ~s->ims & 0x3FFF;
    int best = -1;

    for (int bit = 0; bit < 14; bit++)
        if ((pending >> bit) & 1 && (best < 0 || int_level[bit] > int_level[best]))
            best = bit;

    s->irq_bit = best;
    if (best >= 0)
        sh2_set_irl(&sat->master, int_level[best], 0x40u + (unsigned)best);
    else
        sh2_set_irl(&sat->master, 0, 0);
}

static void update_slave(saturn_t *sat)
{
    u8 p = sat->scu.slave_pending;
    if (p & 2)      sh2_set_irl(&sat->slave, 6, 0x43); /* VBLANK IN */
    else if (p & 1) sh2_set_irl(&sat->slave, 2, 0x41); /* HBLANK IN */
    else            sh2_set_irl(&sat->slave, 0, 0);
}

void scu_raise(saturn_t *sat, int source)
{
    sat->scu.ist |= 1u << source;
    update(sat);
}

void scu_slave_irq(saturn_t *sat, unsigned bit)
{
    sat->scu.slave_pending |= (u8)(1u << bit);
    update_slave(sat);
}

void scu_irq_ack(saturn_t *sat, sh2_t *cpu)
{
    scu_t *s = &sat->scu;

    if (cpu == &sat->slave) {
        s->slave_pending &= (u8)((s->slave_pending & 2) ? ~2u : ~1u);
        update_slave(sat);
    } else if (s->irq_bit >= 0) {
        s->ist &= ~(1u << s->irq_bit);
        update(sat);
    }
}

/* ---- DMA -------------------------------------------------------------- */

static bool is_b_bus(u32 addr)
{
    addr &= 0x07FFFFFF;
    return addr >= 0x05A00000 && addr < 0x05FE0000;
}

static void dma_run(saturn_t *sat, int level)
{
    scu_t *s = &sat->scu;
    u32 *r = &s->reg[level * 8];
    u32 src = r[0] & 0x07FFFFFF, dst = r[1] & 0x07FFFFFF;
    u32 count = level == 0 ? (r[2] & 0xFFFFF) : (r[2] & 0xFFF);
    u32 read_add = (r[3] & 0x100) ? 4 : 0;
    u32 write_code = r[3] & 7;
    u32 write_add = write_code ? (1u << write_code) : 0;

    if (count == 0)
        count = level == 0 ? 0x100000 : 0x1000;

    if (r[5] & 0x01000000) {
        /* indirect mode is not implemented yet */
        if (sat->verbose)
            sat->unmapped_count++;
    } else if (is_b_bus(dst)) {
        /* B-bus is 16 bits wide: the write step applies to every word */
        for (u32 i = 0; i < count; i += 2) {
            saturn_write(sat, dst, saturn_read(sat, src, 2), 2);
            dst += write_add;
            src += read_add ? 2 : 0;
        }
    } else {
        for (u32 i = 0; i < count; i++) {
            saturn_write(sat, dst, saturn_read(sat, src, 1), 1);
            dst += write_add ? 1 : 0;
            src += read_add ? 1 : 0;
        }
    }

    if (r[5] & 0x00010000) r[0] = src;   /* read address update */
    if (r[5] & 0x00000100) r[1] = dst;   /* write address update */
    r[4] &= ~1u;
    scu_raise(sat, SCU_INT_DMA0_END - level);
}

void scu_dma_trigger(saturn_t *sat, int factor)
{
    for (int level = 0; level < 3; level++) {
        u32 *r = &sat->scu.reg[level * 8];
        if ((r[4] & 0x100) && (int)(r[5] & 7) == factor) {
            if (factor == SCU_DMA_DIRECT && !(r[4] & 1))
                continue;
            dma_run(sat, level);
        }
    }
}

/* ---- registers --------------------------------------------------------- */

static u32 reg_read(saturn_t *sat, unsigned idx)
{
    scu_t *s = &sat->scu;
    switch (idx) {
    case REG_IMS: return s->ims;
    case REG_IST: return s->ist;
    case REG_VER: return 4;
    default:      return idx < 0x34 ? s->reg[idx] : 0;
    }
}

u32 scu_read(saturn_t *sat, u32 addr, unsigned size)
{
    u32 v = reg_read(sat, (addr & 0xFC) >> 2);
    if (size == 4)
        return v;
    return (v >> (8 * (4 - size - (addr & 3)))) & (size == 2 ? 0xFFFFu : 0xFFu);
}

void scu_write(saturn_t *sat, u32 addr, u32 value, unsigned size)
{
    scu_t *s = &sat->scu;
    unsigned idx = (addr & 0xFC) >> 2;

    if (size != 4) {
        unsigned shift = 8 * (4 - size - (addr & 3));
        u32 mask = (size == 2 ? 0xFFFFu : 0xFFu) << shift;
        value = (reg_read(sat, idx) & ~mask) | ((value << shift) & mask);
    }

    switch (idx) {
    case REG_IMS:
        s->ims = value & 0xBFFF;
        update(sat);
        break;
    case REG_IST: /* software can only clear status bits */
        s->ist &= value;
        update(sat);
        break;
    default:
        if (idx < 0x34)
            s->reg[idx] = value;
        if (idx == REG_D0EN || idx == REG_D0EN + 8 || idx == REG_D0EN + 16)
            scu_dma_trigger(sat, SCU_DMA_DIRECT);
        break;
    }
}

void scu_reset(saturn_t *sat)
{
    scu_t *s = &sat->scu;
    memset(s, 0, sizeof *s);
    s->ims = 0xBFFF;
    s->irq_bit = -1;
    sh2_set_irl(&sat->master, 0, 0);
    sh2_set_irl(&sat->slave, 0, 0);
}
