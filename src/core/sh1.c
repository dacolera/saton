#include <string.h>
#include "sh1.h"

/* Register offsets in the 512 bytes at 0x5FFFE00 (SH7034 manual,
 * appendix A). */
enum {
    R_SMR = 0x0C0,      /* SCI channel n at 0x0C0 + 8n: SMR, BRR, SCR, TDR, SSR, RDR */
    R_ADCSR = 0x0E8,
    R_TSTR = 0x100, R_TSNC, R_TMDR, R_TFCR,
    R_TOCR = 0x131,
    R_DMAC = 0x140,     /* channel n at 0x140 + 16n: SAR, DAR, -, TCR, -, CHCR */
    R_DMAOR = 0x148,
    R_IPRA = 0x184, R_IPRB = 0x186, R_IPRC = 0x188, R_IPRD = 0x18A, R_IPRE = 0x18C,
    R_ICR = 0x18E,
    R_RTCSR = 0x1AE,
    R_WTCSR = 0x1B8, R_WTCNT = 0x1B9, R_RSTCSR = 0x1BB,
    R_PADR = 0x1C0, R_PBDR = 0x1C2, R_PAIOR = 0x1C4, R_PBIOR = 0x1C6,
    R_PCDR = 0x1D0,
};

enum { SSR_TDRE = 0x80, SSR_RDRF = 0x40, SSR_ORER = 0x20, SSR_TEND = 0x04 };
enum { SCR_TIE = 0x80, SCR_RIE = 0x40, SCR_TE = 0x20, SCR_RE = 0x10, SCR_TEIE = 0x04, SCR_CKE1 = 0x02 };
enum { CHCR_DE = 1, CHCR_TE = 2, CHCR_IE = 4, CHCR_TS = 8, CHCR_TM = 0x10 };
enum { DMAOR_DME = 1, DMAOR_NMIF = 2, DMAOR_AE = 4 };

/* ITU channel n: TCR, TIOR, TIER, TSR, TCNT, GRA, GRB */
static const u16 itu_base[5] = { 0x104, 0x10E, 0x118, 0x122, 0x132 };

static inline u32 be_get(const u8 *p, unsigned size)
{
    u32 v = 0;
    for (unsigned i = 0; i < size; i++)
        v = (v << 8) | p[i];
    return v;
}

static inline void be_put(u8 *p, u32 v, unsigned size)
{
    for (unsigned i = size; i-- > 0; v >>= 8)
        p[i] = (u8)v;
}

static inline u16 io16(const sh1_t *c, unsigned off) { return (u16)(c->io[off] << 8 | c->io[off + 1]); }
static inline u32 io32(const sh1_t *c, unsigned off) { return be_get(&c->io[off], 4); }
static inline void set16(sh1_t *c, unsigned off, u16 v) { c->io[off] = (u8)(v >> 8); c->io[off + 1] = (u8)v; }
static inline void set32(sh1_t *c, unsigned off, u32 v) { be_put(&c->io[off], v, 4); }

static void update_irq(sh1_t *c);
static void dma_poll(sh1_t *c);

/* ------------------------------------------------------------------------
 * Memory map (manual section 8.3: A31-A28 are ignored, A26-A24 select the
 * area and A27 the bus width)
 * ---------------------------------------------------------------------- */

static u32  io_read(sh1_t *c, unsigned off, unsigned size);
static void io_write(sh1_t *c, unsigned off, u32 v, unsigned size);

static u32 mem_read(sh1_t *c, u32 addr, unsigned size)
{
    switch ((addr >> 24) & 0xF) {
    case 0x0: case 0x8:
        return be_get(&c->rom[addr & 0xFFFF], size);   /* on-chip ROM, 64K shadows */
    case 0x5:
        return io_read(c, addr & 0x1FF, size);         /* on-chip modules, 512 byte shadows */
    case 0xF:
        return be_get(&c->ram[addr & 0xFFF], size);    /* on-chip RAM, 4K shadows */
    default:
        return c->board.read ? c->board.read(c->board.ctx, addr, size) : 0;
    }
}

static void mem_write(sh1_t *c, u32 addr, u32 value, unsigned size)
{
    switch ((addr >> 24) & 0xF) {
    case 0x0: case 0x8:
        return;
    case 0x5:
        io_write(c, addr & 0x1FF, value, size);
        return;
    case 0xF:
        be_put(&c->ram[addr & 0xFFF], value, size);
        return;
    default:
        if (c->board.write)
            c->board.write(c->board.ctx, addr, value, size);
    }
}

static u32 bus_read(void *ctx, u32 addr, unsigned size) { return mem_read(ctx, addr, size); }
static void bus_write(void *ctx, u32 addr, u32 v, unsigned size) { mem_write(ctx, addr, v, size); }

/* ------------------------------------------------------------------------
 * Interrupt controller (section 5)
 * ---------------------------------------------------------------------- */

/* priority of a source from its 4 bits in IPRA-IPRE */
static unsigned ipr(const sh1_t *c, unsigned reg, unsigned nibble)
{
    return (io16(c, reg) >> (12 - 4 * nibble)) & 0xF;
}

static void consider(unsigned lv, unsigned vec, unsigned *best, unsigned *bvec)
{
    if (lv > *best) {
        *best = lv;
        *bvec = vec;
    }
}

static void update_irq(sh1_t *c)
{
    unsigned best = 0, vec = 0;
    const u8 icr = c->io[R_ICR + 1];

    /* IRQ0-7: vectors 64-71; edge triggered when IRQnS (bit 7 - n) is set */
    for (unsigned n = 0; n < 8; n++) {
        bool edge = (icr >> (7 - n)) & 1;
        bool req = edge ? (c->irq_latch >> n) & 1 : (c->irq_pins >> n) & 1;
        if (req)
            consider(ipr(c, n < 4 ? R_IPRA : R_IPRB, n & 3), 64 + n, &best, &vec);
    }
    /* DMAC: DEIn when TE and IE, vectors 72, 74, 76, 78 */
    for (unsigned ch = 0; ch < 4; ch++) {
        u16 chcr = io16(c, R_DMAC + 16 * ch + 0xE);
        if ((chcr & (CHCR_TE | CHCR_IE)) == (CHCR_TE | CHCR_IE))
            consider(ipr(c, R_IPRC, ch >> 1), 72 + 2 * ch, &best, &vec);
    }
    /* ITU0-4: IMIA, IMIB, OVI, vectors 80 + 4n on */
    for (unsigned ch = 0; ch < 5; ch++) {
        u8 f = c->io[itu_base[ch] + 3] & c->io[itu_base[ch] + 2] & 7;
        unsigned lv = ch < 2 ? ipr(c, R_IPRC, 2 + ch) : ipr(c, R_IPRD, ch - 2);
        if (f & 1)      consider(lv, 80 + 4 * ch, &best, &vec);
        else if (f & 2) consider(lv, 81 + 4 * ch, &best, &vec);
        else if (f & 4) consider(lv, 82 + 4 * ch, &best, &vec);
    }
    /* SCI0-1: ERI, RXI, TXI, TEI, vectors 100 + 4n on */
    for (unsigned ch = 0; ch < 2; ch++) {
        u8 scr = c->io[R_SMR + 8 * ch + 2], ssr = c->io[R_SMR + 8 * ch + 4];
        unsigned lv = ch ? ipr(c, R_IPRE, 0) : ipr(c, R_IPRD, 3);
        if ((scr & SCR_RIE) && (ssr & 0x38))           consider(lv, 100 + 4 * ch, &best, &vec);
        else if ((scr & SCR_RIE) && (ssr & SSR_RDRF))  consider(lv, 101 + 4 * ch, &best, &vec);
        else if ((scr & SCR_TIE) && (ssr & SSR_TDRE))  consider(lv, 102 + 4 * ch, &best, &vec);
        else if ((scr & SCR_TEIE) && (ssr & SSR_TEND)) consider(lv, 103 + 4 * ch, &best, &vec);
    }
    /* watchdog as interval timer (OVF with TME set and WT/IT clear): vector 112 */
    if ((c->io[R_WTCSR] & 0xE0) == 0xA0)
        consider(ipr(c, R_IPRE, 2), 112, &best, &vec);
    /* refresh timer compare match (CMF with CMIE): vector 113 */
    if ((c->io[R_RTCSR + 1] & 0xC0) == 0xC0)
        consider(ipr(c, R_IPRE, 2), 113, &best, &vec);

    c->vector = (u8)vec;
    sh2_set_irl(&c->cpu, best, vec);
}

static void irq_ack(void *ctx, sh2_t *cpu, unsigned level)
{
    sh1_t *c = ctx;
    (void)cpu; (void)level;
    if (c->vector >= 64 && c->vector < 72)
        c->irq_latch &= (u8)~(1u << (c->vector - 64));
    update_irq(c);
}

void sh1_set_irq(sh1_t *c, unsigned n, bool asserted)
{
    u8 bit = (u8)(1u << n);
    if (asserted && !(c->irq_pins & bit))
        c->irq_latch |= bit;
    c->irq_pins = asserted ? c->irq_pins | bit : c->irq_pins & (u8)~bit;
    update_irq(c);
}

/* ------------------------------------------------------------------------
 * ITU (section 10): the five 16 bit timers in plain counting mode, with
 * compare match against GRA and GRB, clearing on either, and overflow.
 * Input capture, PWM, the synchronous and buffered modes are not used.
 * ---------------------------------------------------------------------- */

static void itu_dma(sh1_t *c, unsigned ch);

/* A counter cleared by a compare match goes to 0 on the count after the
 * one that matched: it shows the general register's value for a whole
 * count, and its period is the register's value + 1 (section 10.6.9). */
static bool itu_clear_next(const sh1_t *c, unsigned ch)
{
    const unsigned b = itu_base[ch];
    const u8 tcr = c->io[b], tior = c->io[b + 1];
    const u16 t = c->tcnt[ch];
    return (((tcr >> 5) & 3) == 1 && !(tior & 0x04) && t == c->gra[ch]) ||
           (((tcr >> 5) & 3) == 2 && !(tior & 0x40) && t == c->grb[ch]);
}

/* counts to the next event: a compare match, the overflow or the clear
 * after a match */
static u32 itu_to_event(const sh1_t *c, unsigned ch)
{
    const unsigned b = itu_base[ch];
    const u8 tior = c->io[b + 1];
    const u16 t = c->tcnt[ch];

    if (itu_clear_next(c, ch))
        return 1;
    u32 to_a = (u16)(c->gra[ch] - t), to_b = (u16)(c->grb[ch] - t), step = 0x10000u - t;
    if (!(tior & 0x04) && to_a && to_a < step) step = to_a;
    if (!(tior & 0x40) && to_b && to_b < step) step = to_b;
    return step;
}

static void itu_count(sh1_t *c, unsigned ch, u32 n)
{
    const unsigned b = itu_base[ch];
    const u8 tior = c->io[b + 1];
    const bool cmp_a = !(tior & 0x04), cmp_b = !(tior & 0x40); /* IOx2 set: input capture */

    while (n) {
        bool clear = itu_clear_next(c, ch);
        u32 step = itu_to_event(c, ch);
        u16 t = c->tcnt[ch];
        if (step > n) {
            c->tcnt[ch] = (u16)(t + n);
            return;
        }
        n -= step;
        t = clear ? 0 : (u16)(t + step);
        c->tcnt[ch] = t;
        if (t == 0 && !clear)
            c->io[b + 3] |= 4;
        if (cmp_b && t == c->grb[ch])
            c->io[b + 3] |= 2;
        if (cmp_a && t == c->gra[ch]) {
            c->io[b + 3] |= 1;
            if (ch < 4)
                itu_dma(c, ch);
        }
    }
}

static void itu_tick(sh1_t *c, unsigned cyc)
{
    const u8 tstr = c->io[R_TSTR];
    bool changed = false;

    for (unsigned ch = 0; ch < 5; ch++) {
        if (!((tstr >> ch) & 1))
            continue;
        unsigned psc = c->io[itu_base[ch]] & 7;
        if (psc >= 4)
            continue;                /* clocked from the TCLK pins: none wired */
        c->itu_acc[ch] += cyc;
        u32 n = c->itu_acc[ch] >> psc;
        if (!n)
            continue;
        c->itu_acc[ch] -= n << psc;
        u8 before = c->io[itu_base[ch] + 3];
        itu_count(c, ch, n);
        changed |= c->io[itu_base[ch] + 3] != before;
    }
    if (changed)
        update_irq(c);
}

void sh1_set_tioc(sh1_t *c, unsigned ch, unsigned b, bool high)
{
    const unsigned bit = 2 * ch + b, base = itu_base[ch];
    const bool was = (c->tioc >> bit) & 1;
    /* IOx2 set: input capture, IOx1-0: 00 rising, 01 falling, 1x both */
    const unsigned io = (c->io[base + 1] >> (b ? 4 : 0)) & 7;

    c->tioc = (u16)(high ? c->tioc | (1u << bit) : c->tioc & ~(1u << bit));
    if (was == high || !(io & 4))
        return;
    if ((io & 2) || (io & 1) == !high) {
        if (b) c->grb[ch] = c->tcnt[ch]; else c->gra[ch] = c->tcnt[ch];
        c->io[base + 3] |= (u8)(b ? 2 : 1);
        if (!b && ch < 4)
            itu_dma(c, ch);
        update_irq(c);
    }
}

/* ------------------------------------------------------------------------
 * SCI (section 13), clocked synchronous mode only: 8 bits, no start or
 * stop bits, sent and received on the same clock.
 * ---------------------------------------------------------------------- */

static unsigned sci_byte_cycles(const sh1_t *c, unsigned ch)
{
    unsigned n = c->io[R_SMR + 8 * ch] & 3, brr = c->io[R_SMR + 8 * ch + 1];
    /* bit rate = clock / (8 x 2^(2n-1) x (N+1)): 4 << 2n cycles a bit */
    return 8u * (4u << (2 * n)) * (brr + 1);
}

/* TDR holds a byte and the shifter is free: the byte moves in */
static void sci_load(sh1_t *c, unsigned ch)
{
    u8 *ssr = &c->io[R_SMR + 8 * ch + 4];
    sh1_sci_t *s = &c->sci[ch];

    if (s->busy || (*ssr & SSR_TDRE) || !(c->io[R_SMR + 8 * ch + 2] & SCR_TE))
        return;
    s->tsr = c->io[R_SMR + 8 * ch + 3];
    s->busy = true;
    s->left = sci_byte_cycles(c, ch);
    *ssr = (u8)((*ssr | SSR_TDRE) & ~SSR_TEND);
}

static void sci_receive(sh1_t *c, unsigned ch, u8 in)
{
    u8 *ssr = &c->io[R_SMR + 8 * ch + 4];
    if (!(c->io[R_SMR + 8 * ch + 2] & SCR_RE))
        return;
    if (*ssr & SSR_RDRF) {
        *ssr |= SSR_ORER;
        return;
    }
    c->io[R_SMR + 8 * ch + 5] = in;
    *ssr |= SSR_RDRF;
}

static void sci_done(sh1_t *c, unsigned ch, u8 in)
{
    u8 *ssr = &c->io[R_SMR + 8 * ch + 4];
    c->sci[ch].busy = false;
    sci_receive(c, ch, in);
    if (*ssr & SSR_TDRE)
        *ssr |= SSR_TEND;
    sci_load(c, ch);
    dma_poll(c);
    update_irq(c);
}

static void sci_tick(sh1_t *c, unsigned cyc)
{
    for (unsigned ch = 0; ch < 2; ch++) {
        sh1_sci_t *s = &c->sci[ch];
        if (!s->busy || (c->io[R_SMR + 8 * ch + 2] & SCR_CKE1))
            continue;
        if (s->left > cyc) {
            s->left -= cyc;
            continue;
        }
        u8 in = c->board.sci_shift ? c->board.sci_shift(c->board.ctx, ch, s->tsr) : 0xFF;
        sci_done(c, ch, in);
    }
}

u8 sh1_sci_clock(sh1_t *c, unsigned ch, u8 in)
{
    sh1_sci_t *s = &c->sci[ch];
    u8 out = 0xFF;

    if (!(c->io[R_SMR + 8 * ch + 2] & SCR_CKE1))
        return out;
    sci_load(c, ch);
    if (s->busy)
        out = s->tsr;
    sci_done(c, ch, in);
    return out;
}

/* ------------------------------------------------------------------------
 * DMAC (section 9). Each request moves one unit, or the whole count in
 * burst mode; auto request moves the whole count at once.
 * ---------------------------------------------------------------------- */

static bool dma_requested(const sh1_t *c, unsigned ch, unsigned rs)
{
    switch (rs) {
    case 0x0: case 0x2: case 0x3: return ch < 2 && c->dreq[ch];
    case 0x4: return (c->io[R_SMR + 4] & SSR_RDRF) != 0;
    case 0x5: return (c->io[R_SMR + 4] & SSR_TDRE) && (c->io[R_SMR + 2] & SCR_TE) && !c->sci[0].busy;
    case 0x6: return (c->io[R_SMR + 12] & SSR_RDRF) != 0;
    case 0x7: return (c->io[R_SMR + 12] & SSR_TDRE) && (c->io[R_SMR + 10] & SCR_TE) && !c->sci[1].busy;
    case 0xC: return true;
    default:  return false;   /* ITU compare match A comes through itu_dma */
    }
}

static unsigned dma_unit(sh1_t *c, unsigned ch, unsigned rs)
{
    const unsigned b = R_DMAC + 16 * ch;
    const u16 chcr = io16(c, b + 0xE);
    const unsigned size = (chcr & CHCR_TS) ? 2 : 1;
    u32 sar = io32(c, b), dar = io32(c, b + 4), v;
    static const int step[4] = { 0, 1, -1, 0 };

    if (rs == 2) {           /* memory to the device on DACK */
        v = mem_read(c, sar, size);
        if (c->board.dack_write)
            c->board.dack_write(c->board.ctx, ch, v, size);
    } else if (rs == 3) {    /* the device on DACK to memory */
        v = c->board.dack_read ? c->board.dack_read(c->board.ctx, ch, size) : 0;
        mem_write(c, dar, v, size);
    } else {
        v = mem_read(c, sar, size);
        mem_write(c, dar, v, size);
        if (rs == 0x4 || rs == 0x6)
            c->io[R_SMR + 8 * (rs == 0x6) + 4] &= (u8)~SSR_RDRF;   /* reading RDR clears RDRF */
        if (rs == 0x5 || rs == 0x7) {
            c->io[R_SMR + 8 * (rs == 0x7) + 4] &= (u8)~SSR_TDRE;   /* writing TDR clears TDRE */
            sci_load(c, rs == 0x7);
        }
    }
    sar += (u32)(step[(chcr >> 12) & 3] * (int)size);
    dar += (u32)(step[(chcr >> 14) & 3] * (int)size);
    set32(c, b, sar);
    set32(c, b + 4, dar);
    u16 tcr = (u16)(io16(c, b + 0xA) - 1);
    set16(c, b + 0xA, tcr);
    if (tcr == 0) {
        set16(c, b + 0xE, (u16)(chcr | CHCR_TE));
        update_irq(c);
    }
    return size == 2 ? 3 : 2;
}

static bool dma_live(const sh1_t *c, unsigned ch)
{
    u16 dmaor = io16(c, R_DMAOR), chcr = io16(c, R_DMAC + 16 * ch + 0xE);
    return (dmaor & (DMAOR_DME | DMAOR_NMIF | DMAOR_AE)) == DMAOR_DME &&
           (chcr & (CHCR_DE | CHCR_TE)) == CHCR_DE;
}

static void dma_poll(sh1_t *c)
{
    if (c->dma_busy)
        return;
    c->dma_busy = true;
    for (unsigned ch = 0; ch < 4; ch++) {
        while (dma_live(c, ch)) {
            unsigned rs = (io16(c, R_DMAC + 16 * ch + 0xE) >> 8) & 0xF;
            if (!dma_requested(c, ch, rs))
                break;
            c->cpu.cycles += dma_unit(c, ch, rs);
        }
    }
    c->dma_busy = false;
}

/* compare match A of ITU0-3 asks the channels set to RS 1000-1011 for a unit */
static void itu_dma(sh1_t *c, unsigned ch)
{
    for (unsigned d = 0; d < 4; d++) {
        u16 chcr = io16(c, R_DMAC + 16 * d + 0xE);
        if (((chcr >> 8) & 0xF) != 8 + ch || !dma_live(c, d))
            continue;
        c->cpu.cycles += dma_unit(c, d, 8 + ch);
        c->io[itu_base[ch] + 3] &= (u8)~1;   /* the transfer clears IMFA */
    }
}

void sh1_dreq(sh1_t *c, unsigned ch, bool active)
{
    c->dreq[ch] = active;
    if (active)
        dma_poll(c);
}

/* ------------------------------------------------------------------------
 * Ports A, B and C (sections 15-17): a data register bit reads the latch
 * where the pin is an output and the pin where it is an input.
 * ---------------------------------------------------------------------- */

static u16 port_outputs(const sh1_t *c, unsigned port)
{
    return port == 0 ? io16(c, R_PAIOR) : port == 1 ? io16(c, R_PBIOR) : 0;
}

static u16 port_read(const sh1_t *c, unsigned port, u16 latch)
{
    u16 out = port_outputs(c, port);
    return (u16)((latch & out) | (c->pins[port] & ~out));
}

void sh1_set_pins(sh1_t *c, unsigned port, u16 value)
{
    c->pins[port] = value;
}

static void port_changed(sh1_t *c, unsigned port)
{
    if (c->board.port_out)
        c->board.port_out(c->board.ctx, port, io16(c, port ? R_PBDR : R_PADR), port_outputs(c, port));
}

/* ------------------------------------------------------------------------
 * Register access
 * ---------------------------------------------------------------------- */

static u8 io_read8(sh1_t *c, unsigned off)
{
    if (off >= R_SMR && off < R_SMR + 16 && (off & 7) == 4) {
        c->sci_flags_read[(off - R_SMR) >> 3] |= c->io[off];
        return c->io[off];
    }
    for (unsigned ch = 0; ch < 5; ch++) {
        unsigned b = itu_base[ch];
        if (off < b + 4 || off > b + 9)
            continue;
        u16 v = off < b + 6 ? c->tcnt[ch] : off < b + 8 ? c->gra[ch] : c->grb[ch];
        return (off - b) & 1 ? (u8)v : (u8)(v >> 8);
    }
    if (off >= R_DMAC && off < R_DMAC + 0x40 && (off & 0xF) == 0xF) {
        if (c->io[off] & CHCR_TE)
            c->chcr_te_read |= (u16)(1u << ((off - R_DMAC) >> 4));
        return c->io[off];
    }
    switch (off) {
    case R_PADR: return (u8)(port_read(c, 0, io16(c, R_PADR)) >> 8);
    case R_PADR + 1: return (u8)port_read(c, 0, io16(c, R_PADR));
    case R_PBDR: return (u8)(port_read(c, 1, io16(c, R_PBDR)) >> 8);
    case R_PBDR + 1: return (u8)port_read(c, 1, io16(c, R_PBDR));
    case R_PCDR: return 0;
    case R_PCDR + 1: return (u8)c->pins[2];
    case R_WTCNT: return c->wdt_tcnt;
    case R_ADCSR: return c->io[off] | 0x80; /* the A/D converter is always done */
    default: return c->io[off];
    }
}

static void io_write8(sh1_t *c, unsigned off, u8 v)
{
    /* SCI */
    if (off >= R_SMR && off < R_SMR + 16) {
        unsigned ch = (off - R_SMR) >> 3, r = off & 7;
        if (r == 4) {
            /* a flag goes to 0 only when written 0 after being read as 1;
             * MPBT takes what is written */
            u8 clear = (u8)(c->sci_flags_read[ch] & ~v & 0xF8);
            c->io[off] = (u8)((c->io[off] & ~clear & 0xFE) | (v & 1));
            c->sci_flags_read[ch] &= (u8)~clear;
        } else if (r == 2) {
            c->io[off] = v;
            if (!(v & SCR_TE)) {
                c->io[R_SMR + 8 * ch + 4] |= SSR_TDRE | SSR_TEND;
                c->sci[ch].busy = false;
            }
        } else if (r < 5) {
            c->io[off] = v;
        }
        sci_load(c, ch);
        dma_poll(c);
        update_irq(c);
        return;
    }
    /* ITU */
    for (unsigned ch = 0; ch < 5; ch++) {
        unsigned b = itu_base[ch];
        if (off < b || off > b + 9)
            continue;
        u16 *reg = off < b + 6 ? &c->tcnt[ch] : off < b + 8 ? &c->gra[ch] : &c->grb[ch];
        switch (off - b) {
        case 3:
            c->io[off] &= (u8)(v | 0xF8);   /* flags written 0 are cleared */
            update_irq(c);
            return;
        case 0: case 1: case 2:
            c->io[off] = v;
            update_irq(c);
            return;
        default:
            *reg = (off - b) & 1 ? (u16)((*reg & 0xFF00) | v) : (u16)((*reg & 0xFF) | v << 8);
            return;
        }
    }
    /* DMAC: TE goes to 0 only when written 0 after being read as 1 */
    if (off >= R_DMAC && off < R_DMAC + 0x40 && (off & 0xF) == 0xF) {
        unsigned ch = (off - R_DMAC) >> 4;
        u8 te = c->io[off] & CHCR_TE;
        if (!(v & CHCR_TE) && ((c->chcr_te_read >> ch) & 1))
            te = 0;
        c->chcr_te_read &= (u16)~(1u << ch);
        c->io[off] = (u8)((v & ~CHCR_TE) | te);
        update_irq(c);
        dma_poll(c);
        return;
    }
    if (off == R_DMAOR + 1) {
        c->io[off] = (u8)((v & DMAOR_DME) | (c->io[off] & v & (DMAOR_NMIF | DMAOR_AE)));
        dma_poll(c);
        return;
    }
    switch (off) {
    case R_PADR: case R_PADR + 1: case R_PAIOR: case R_PAIOR + 1:
        c->io[off] = v;
        port_changed(c, 0);
        return;
    case R_PBDR: case R_PBDR + 1: case R_PBIOR: case R_PBIOR + 1:
        c->io[off] = v;
        port_changed(c, 1);
        return;
    case R_ICR: case R_ICR + 1:
    case R_IPRA: case R_IPRA + 1: case R_IPRB: case R_IPRB + 1: case R_IPRC: case R_IPRC + 1:
    case R_IPRD: case R_IPRD + 1: case R_IPRE: case R_IPRE + 1:
        c->io[off] = v;
        update_irq(c);
        return;
    default:
        c->io[off] = v;
    }
}

static u32 io_read(sh1_t *c, unsigned off, unsigned size)
{
    u32 v = 0;
    for (unsigned i = 0; i < size; i++)
        v = (v << 8) | io_read8(c, (off + i) & 0x1FF);
    return v;
}

static void io_write(sh1_t *c, unsigned off, u32 v, unsigned size)
{
    /* the watchdog and the refresh timer take words with a key in the
     * upper byte (sections 8.2 and 12.2.4) */
    if (size == 2 && off == R_WTCSR) {
        if ((v >> 8) == 0x5A)
            c->wdt_tcnt = (u8)v;
        else if ((v >> 8) == 0xA5)
            c->io[R_WTCSR] = (u8)((c->io[R_WTCSR] & 0x80 & v) | (v & 0x67) | 0x18);
        return;
    }
    if (size == 2 && off == R_WTCSR + 2) {
        if ((v >> 8) == 0xA5) {
            if (!(v & 0x80))
                c->io[R_RSTCSR] &= 0x7F;
        } else if ((v >> 8) == 0x5A) {
            c->io[R_RSTCSR] = (u8)((c->io[R_RSTCSR] & 0x80) | (v & 0x60) | 0x1F);
        }
        return;
    }
    if (size == 2 && off >= 0x1AC && off <= 0x1B2) {
        c->io[off] = 0;
        c->io[off + 1] = (u8)v;
        update_irq(c);
        return;
    }
    for (unsigned i = 0; i < size; i++)
        io_write8(c, (off + i) & 0x1FF, (u8)(v >> (8 * (size - 1 - i))));
}

/* ------------------------------------------------------------------------ */

void sh1_init(sh1_t *c, const sh1_board_t *board, const u8 *rom)
{
    sh2_bus_t bus;

    memset(c, 0, sizeof *c);
    memset(&bus, 0, sizeof bus);
    bus.ctx = c;
    bus.read = bus_read;
    bus.write = bus_write;
    bus.irq_ack = irq_ack;
    sh2_init(&c->cpu, &bus, false);
    c->cpu.sh1 = true;
    c->board = *board;
    memcpy(c->rom, rom, sizeof c->rom);
}

void sh1_reset(sh1_t *c)
{
    memset(c->io, 0, sizeof c->io);
    memset(c->tcnt, 0, sizeof c->tcnt);
    memset(c->itu_acc, 0, sizeof c->itu_acc);
    memset(c->sci, 0, sizeof c->sci);
    memset(c->sci_flags_read, 0, sizeof c->sci_flags_read);
    c->chcr_te_read = 0;
    c->tioc = 0x3FF;
    for (unsigned ch = 0; ch < 5; ch++) {
        c->gra[ch] = c->grb[ch] = 0xFFFF;
        c->io[itu_base[ch]] = 0x80;
        c->io[itu_base[ch] + 1] = 0x88;
        c->io[itu_base[ch] + 2] = 0xF8;
        c->io[itu_base[ch] + 3] = 0xF8;
    }
    for (unsigned ch = 0; ch < 2; ch++) {
        c->io[R_SMR + 8 * ch + 1] = 0xFF;          /* BRR */
        c->io[R_SMR + 8 * ch + 3] = 0xFF;          /* TDR */
        c->io[R_SMR + 8 * ch + 4] = SSR_TDRE | SSR_TEND;
    }
    c->io[R_TSTR] = 0xE0; c->io[R_TSNC] = 0xE0; c->io[R_TMDR] = 0x80; c->io[R_TFCR] = 0xC0;
    c->io[R_TOCR] = 0xFF;
    c->io[R_WTCSR] = 0x18; c->io[R_RSTCSR] = 0x1F;
    c->irq_latch = 0;
    c->wdt_tcnt = 0;
    sh2_reset(&c->cpu);
    update_irq(c);
}

/* True when pc is in a loop of nothing but NOPs closed by a BRA back into
 * it, with a NOP in its slot: the CD block firmware's main loop, which only
 * waits for interrupts. Found by its shape, not its address, so that every
 * firmware revision gets it. */
static bool idle_loop(sh1_t *c, u32 pc)
{
    if (pc == c->idle_pc)
        return c->idle_yes;
    c->idle_pc = pc;
    c->idle_yes = false;
    if (((pc >> 24) & 0xF) != 0 && ((pc >> 24) & 0xF) != 8)
        return false;                       /* only the on-chip ROM */
    for (u32 a = pc; a < pc + 16; a += 2) {
        u16 op = (u16)be_get(&c->rom[a & 0xFFFF], 2);
        if (op == 0x0009)
            continue;
        if ((op & 0xF000) != 0xA000)
            return false;
        s32 disp = (s32)(op & 0xFFF);
        if (disp & 0x800)
            disp -= 0x1000;
        u32 target = a + 4 + (u32)(disp * 2);
        if (target > pc || be_get(&c->rom[(a + 2) & 0xFFFF], 2) != 0x0009)
            return false;
        for (u32 t = target; t < pc; t += 2)
            if (be_get(&c->rom[t & 0xFFFF], 2) != 0x0009)
                return false;
        c->idle_yes = true;
        return true;
    }
    return false;
}

/* cycles until the next thing that may raise an on-chip interrupt: an ITU
 * compare match or overflow, or the end of a byte on an SCI clocked from
 * inside */
static u64 next_event(const sh1_t *c)
{
    u64 best = ~0ull;
    const u8 tstr = c->io[R_TSTR];

    for (unsigned ch = 0; ch < 5; ch++) {
        unsigned b = itu_base[ch], psc = c->io[b] & 7;
        if (!((tstr >> ch) & 1) || psc >= 4)
            continue;
        u64 cyc = ((u64)itu_to_event(c, ch) << psc) - c->itu_acc[ch];
        if (cyc < best)
            best = cyc;
    }
    for (unsigned ch = 0; ch < 2; ch++)
        if (c->sci[ch].busy && !(c->io[R_SMR + 8 * ch + 2] & SCR_CKE1) && c->sci[ch].left < best)
            best = c->sci[ch].left;
    return best;
}

int sh1_run(sh1_t *c, int cycles)
{
    u64 start = c->cpu.cycles;

    while (c->cpu.cycles - start < (u64)cycles) {
        /* waiting in the idle loop with nothing to take: time goes by up
         * to the next on-chip event at once (outside events, from the
         * drive and the host, already end the slice) */
        if (idle_loop(c, c->cpu.pc) && !sh2_interrupt_pending(&c->cpu)) {
            u64 left = (u64)cycles - (c->cpu.cycles - start), skip = next_event(c);
            if (skip > left)
                skip = left;
            if (skip) {
                c->cpu.cycles += skip;
                itu_tick(c, (unsigned)skip);
                sci_tick(c, (unsigned)skip);
                continue;
            }
        }
        u64 before = c->cpu.cycles;
        sh2_step(&c->cpu);
        unsigned cyc = (unsigned)(c->cpu.cycles - before);
        itu_tick(c, cyc);
        sci_tick(c, cyc);
    }
    int done = (int)(c->cpu.cycles - start);
    c->cycles += (u64)done;
    return done;
}
