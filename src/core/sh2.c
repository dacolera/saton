/* Hitachi SH-2 (SH7604) interpreter: CPU core plus on-chip peripherals. */
#include "sh2.h"
#include "hal.h"

#include <stdlib.h>
#include <string.h>

#define SR_T SH2_SR_T
#define SR_S SH2_SR_S
#define SR_Q SH2_SR_Q
#define SR_M SH2_SR_M

static int exec(sh2_t *s, u16 op);
static inline void dmac_tick(sh2_t *s);

/* ------------------------------------------------------------------------
 * On-chip peripherals (0xFFFFFE00-0xFFFFFFFF)
 * ---------------------------------------------------------------------- */

enum {
    IO_SMR   = 0x00, IO_BRR   = 0x01, IO_SCR  = 0x02, IO_TDR  = 0x03,
    IO_SSR   = 0x04, IO_RDR   = 0x05,
    IO_TIER  = 0x10, IO_FTCSR = 0x11, IO_FRCH = 0x12, IO_FRCL = 0x13,
    IO_OCRH  = 0x14, IO_OCRL  = 0x15, IO_TCR  = 0x16, IO_TOCR = 0x17,
    IO_FICRH = 0x18, IO_FICRL = 0x19,
    IO_IPRB  = 0x60, IO_VCRC  = 0x66, IO_VCRD = 0x68,
    IO_WTCSR = 0x80, IO_WTCNT = 0x81, IO_RSTCSR = 0x83,
    IO_SBYCR = 0x91, IO_CCR  = 0x92, IO_IPRA = 0xE2, IO_VCRWDT = 0xE4,
    IO_DIVU  = 0x100, IO_DIVU_END = 0x140,
    IO_DMAC  = 0x180, IO_VCRDMA0 = 0x1A0, IO_DMAOR = 0x1B0, IO_DMAC_END = 0x1B4,
    IO_BCR1  = 0x1E0
};

/* A division takes 39 cycles from the write that starts it, 6 when it
 * overflows; an access to the unit before then waits for the end (SH7604
 * manual, 10.3 and 10.4.1). The result is set at once and the time kept
 * in divu_done. */
#define DIVU_CYCLES          39
#define DIVU_OVERFLOW_CYCLES 6

static void divu_run(sh2_t *s)
{
    s64 dividend = (s64)(((u64)s->dvdnth << 32) | s->dvdntl);
    s32 divisor = (s32)s->dvsr;

    if (divisor != 0 && !(divisor == -1 && dividend == INT64_MIN)) {
        s64 q = dividend / divisor;
        if (q >= INT32_MIN && q <= INT32_MAX) {
            s->dvdnt = s->dvdntl = (u32)q;
            s->dvdnth = (u32)(dividend % divisor);
            s->divu_done = s->cycles + DIVU_CYCLES;
            return;
        }
    }
    /* Overflow or division by zero. With the overflow interrupt off the
     * quotient saturates; with it on the registers keep what the first
     * steps left in them (table 10.2), which is not modelled: they keep
     * the dividend. DVDNTH after an overflow is not modelled either. */
    s->dvcr |= 1;
    s->irq_stale = true;
    s->divu_done = s->cycles + DIVU_OVERFLOW_CYCLES;
    if (s->dvcr & 2)
        return;
    bool neg = divisor == 0 ? dividend < 0 : (dividend < 0) != (divisor < 0);
    s->dvdnt = s->dvdntl = neg ? 0x80000000u : 0x7FFFFFFFu;
}

/* An access to the unit while it divides waits for the end. */
static inline void divu_wait(sh2_t *s)
{
    if (s->cycles < s->divu_done) {
        s->fill_stall += (u32)(s->divu_done - s->cycles);
        s->divu_done = 0; /* paid once, not again for each byte */
    }
}

static u32 divu_read(const sh2_t *s, unsigned idx)
{
    switch (idx) {
    case 0:  return s->dvsr;
    case 1:  return s->dvdnt;
    case 2:  return s->dvcr;
    case 3:  return s->vcrdiv;
    case 4: case 6: return s->dvdnth;
    default: return s->dvdntl;
    }
}

static void divu_write(sh2_t *s, unsigned idx, u32 v)
{
    switch (idx) {
    case 0: s->dvsr = v; break;
    case 1: /* 32 / 32 */
        s->dvdnt = s->dvdntl = v;
        s->dvdnth = (v & 0x80000000u) ? 0xFFFFFFFFu : 0;
        divu_run(s);
        break;
    case 2: s->dvcr = v & 3; break;
    case 3: s->vcrdiv = v & 0xFFFF; break;
    case 4: case 6: s->dvdnth = v; break;
    case 7:
        /* FFFFFF1C, past the documented registers, holds the quotient as
         * DVDNTL does, but a write there only stores it: interrupt
         * handlers save the unit's result there on entry and put it back
         * on exit. Scorcher's VBlank-OUT handler does, and a division
         * started by the write gave the code it interrupted, between its
         * own division and the read of the quotient, a wrong count of
         * polygons and a jump into the game's own trap. */
        s->dvdntl = v;
        break;
    default: /* 64 / 32 */
        s->dvdntl = v;
        divu_run(s);
        break;
    }
}

enum { SSR_TDRE = 0x80, SSR_TEND = 0x04 };
enum { SMR_CA = 0x80, SMR_CHR = 0x40, SMR_PE = 0x20, SCR_TE = 0x20, SCR_CKE1 = 0x02 };

static u8 onchip_read8(sh2_t *s, unsigned off)
{
    if (off >= IO_DIVU && off < IO_DIVU_END) {
        divu_wait(s);
        return (u8)(divu_read(s, (off >> 2) & 7) >> (8 * (3 - (off & 3))));
    }

    bool ocrb = (s->io[IO_TOCR] & 0x10) != 0;
    switch (off) {
    case IO_FTCSR:
        s->ftcsr_read |= s->io[off] & 0x8E;
        return s->io[off];
    case IO_DMAC + 0x0F:
    case IO_DMAC + 0x1F:
        dmac_tick(s);
        if (s->io[off] & 2)
            s->chcr_te_read |= (u8)(1u << ((off - IO_DMAC) >> 4));
        return s->io[off];
    case IO_SSR:
        if (!(s->io[IO_SCR] & SCR_TE))   /* transmitter off: both set */
            s->io[off] |= SSR_TDRE | SSR_TEND;
        else if (!(s->io[off] & SSR_TEND) && s->cycles >= s->sci_tend_at)
            s->io[off] |= SSR_TEND;
        return s->io[off];
    /* FRC and FICR go through TEMP: reading the upper byte puts the lower
     * one there, and the lower byte read is TEMP (SH7604 manual, FRT) */
    case IO_FRCH:  s->frt_temp = (u8)s->frc; return (u8)(s->frc >> 8);
    case IO_FRCL:  return s->frt_temp;
    case IO_OCRH:  return (u8)((ocrb ? s->ocrb : s->ocra) >> 8);
    case IO_OCRL:  return (u8)(ocrb ? s->ocrb : s->ocra);
    case IO_FICRH: s->frt_temp = (u8)s->ficr; return (u8)(s->ficr >> 8);
    case IO_FICRL: return s->frt_temp;
    case IO_WTCSR:
        if (s->io[off] & 0x80)
            s->wdt_ovf_read = true;
        return s->io[off];
    default:       return s->io[off];
    }
}

static void frt_set_clock(sh2_t *s);
static void wdt_write(sh2_t *s, unsigned off, u16 v);
static void cache_mode(sh2_t *s);
static u32  bus_read(sh2_t *s, u32 addr, unsigned size);
static void bus_write(sh2_t *s, u32 addr, u32 value, unsigned size);


/* When the byte just moved to the shift register is out: start bit, data
 * and parity in asynchronous mode, eight bits in synchronous mode, at the
 * rate BRR and the clock select of SMR give. Never with an outside clock,
 * which nothing on the console drives. */
static u64 sci_frame_end(const sh2_t *s)
{
    u8 smr = s->io[IO_SMR];
    if (s->io[IO_SCR] & SCR_CKE1)
        return ~(u64)0;
    u64 bit = (u64)(s->io[IO_BRR] + 1) << (2 * (smr & 3));
    u64 bits = 8;
    if (smr & SMR_CA)
        bit *= 16;
    else {
        bit *= 128;
        bits = 1 + (smr & SMR_CHR ? 7 : 8) + (smr & SMR_PE ? 1 : 0);
    }
    return s->cycles + bit * bits;
}
enum { CCR_CE = 0x01, CCR_ID = 0x02, CCR_OD = 0x04, CCR_TW = 0x08, CCR_CP = 0x10 };

/* A miss fills the whole line, four longwords read from the bus, and the
 * CPU waits for them. A hit costs nothing over the instruction itself.
 * Without this the cache changes what is read but not how long the work
 * takes, and the two CPUs meet on shared data where the real ones do not. */
static inline unsigned cache_fill_cycles(u32 addr)
{
    u32 a = addr & 0x07FFFFFFu;

    /* The BIOS ROM and low work RAM sit on 16 bits, two reads per
     * longword, some 56 cycles a line. Not charged yet: with it the
     * VBlank-OUT handler Sangokushi Koumeiden runs from low work RAM
     * reads the end flag after the frame change and the game stops on a
     * black screen, so something else there still takes too long. */
    if (a < 0x00300000u) return 0;
    return 7;                        /* high work RAM: the first longword, the rest in a burst */
}

static void onchip_write8(sh2_t *s, unsigned off, u8 v)
{
    bool ocrb = (s->io[IO_TOCR] & 0x10) != 0;
    u16 *ocr = ocrb ? &s->ocrb : &s->ocra;

    switch (off) {
    case IO_SSR: {
        /* TDRE, RDRF, ORER, FER and PER can only be cleared; TEND and MPB
         * are read only. Clearing TDRE with the transmitter on sends the
         * byte in TDR: it moves to the shift register at once, so TDRE
         * comes back, and TEND rises when the frame has gone out. Nothing
         * is wired to the port; with an outside clock nothing shifts it
         * and TEND stays low. EGWord sends bytes from the slave and waits
         * for TDRE between them. */
        u8 old = s->io[off];
        s->io[off] = (u8)((old & (v | 0x07) & 0xFE) | (v & 0x01));
        if ((s->io[IO_SCR] & SCR_TE) && (old & SSR_TDRE) && !(v & SSR_TDRE)) {
            s->io[off] = (u8)((s->io[off] | SSR_TDRE) & ~SSR_TEND);
            s->sci_tend_at = sci_frame_end(s);
        }
        break;
    }
    case IO_FTCSR: {
        /* a status flag is cleared by writing 0 to it after reading it
         * as 1: one set between the read and the write stays (the master
         * of a game can be signalled by the slave right in between) */
        u8 clear = (u8)(s->ftcsr_read & ~v & 0x8E);
        s->io[off] = (u8)((s->io[off] & 0x8E & ~clear) | (v & 0x01));
        s->ftcsr_read &= (u8)~clear;
        break;
    }
    case IO_DMAC + 0x0F:
    case IO_DMAC + 0x1F: {
        /* TE goes to 0 only when written 0 after being read as 1, and
         * while it is 1 setting DE starts nothing. Black Dawn sets up a
         * channel, and a VBlank-IN handler that uses the same channel can
         * come between the count and the control register: its transfer
         * leaves TE set and the count at 0, and the control word written
         * after it must not start a transfer of 16M units. */
        unsigned ch = (off - IO_DMAC) >> 4;
        u8 te = s->io[off] & 2;
        if (!(v & 2) && ((s->chcr_te_read >> ch) & 1))
            te = 0;
        s->chcr_te_read &= (u8)~(1u << ch);
        s->io[off] = (u8)((v & ~2u) | te);
        break;
    }
    /* the upper byte waits in TEMP; the lower byte writes both at once */
    case IO_FRCH:  s->frt_temp = v; break;
    case IO_FRCL:  s->frc = (u16)((s->frt_temp << 8) | v); break;
    case IO_OCRH:  s->frt_temp = v; break;
    case IO_OCRL:  *ocr = (u16)((s->frt_temp << 8) | v); break;
    case IO_FICRH: case IO_FICRL: break; /* read only */
    case IO_WTCSR: case IO_WTCNT: case IO_WTCSR + 2: case IO_RSTCSR:
        break; /* the watchdog takes word writes with a key only, see wdt_write */
    case IO_CCR:
        if (v & CCR_CP) { /* purge: every line invalid, LRU back to 0 */
            memset(s->cache_tag, 0, sizeof s->cache_tag);
            memset(s->cache_lru, 0, sizeof s->cache_lru);
        }
        s->io[off] = (u8)(v & ~CCR_CP); /* CP reads back as 0 */
        cache_mode(s);
        break;
    case IO_DMAOR: case IO_DMAOR + 1: case IO_DMAOR + 2:
        break; /* reserved, read 0 */
    case IO_DMAOR + 3:
        /* PR and DME as written; AE and NMIF can only be cleared */
        s->io[off] = (u8)((v & 0x09) | (s->io[off] & v & 0x06));
        break;
    case IO_BCR1 + 2: /* bit 15 is the MASTER pin: 0 = master, 1 = slave */
        s->io[off] = (u8)((v & 0x7F) | (s->is_slave ? 0x80 : 0));
        break;
    default:
        s->io[off] = v;
        if (off == IO_TCR)
            frt_set_clock(s);
        break;
    }
}

static u32 onchip_read(sh2_t *s, unsigned off, unsigned size)
{
    u32 v = 0;
    if (off == IO_CCR && size == 2) { /* the byte register on both halves */
        v = onchip_read8(s, off);
        return (v << 8) | v;
    }
    for (unsigned i = 0; i < size; i++)
        v = (v << 8) | onchip_read8(s, off + i);
    return v;
}

/* DMAC: two channels. The data is moved at once, whatever the request
 * source is (auto request or the external DREQ lines), but the transfer
 * ends, with TE and its interrupt, only after the time the bus cycles it
 * is made of take. The DMAC's bus cycles wait as the CPU's do (SH7604
 * hardware manual, 9.3.5), and in dual address mode every unit is a read
 * and a write. The SGL's master sends each command to the slave's queue
 * through channel 0 and waits for TE before the next one; ended at once,
 * the master filled the queue faster than the slave could empty it when a
 * long load had left it frames behind, overwrote commands the slave had
 * not read yet, and Ryouko no Oshaberi Room's gallery broke the slave's
 * polygon lists and then all of high work RAM. */
static inline unsigned dmac_access(const sh2_t *s, u32 addr, unsigned size, bool write)
{
    unsigned page = (addr >> 19) & 0xFF, k = (size > 4 ? 4 : size) >> 1; /* 1, 2, 4 -> 0, 1, 2 */
    return 1u + (write ? s->bus.wcost[k][page] : s->bus.rcost[k][page]);
}

static void dmac_settle(sh2_t *s)
{
    s->dmac_next = ~0ull;
    for (unsigned ch = 0; ch < 2; ch++) {
        if (!s->dmac_end[ch])
            continue;
        if (s->cycles >= s->dmac_end[ch]) {
            s->dmac_end[ch] = 0;
            s->io[IO_DMAC + ch * 0x10 + 15] |= 2; /* TE: transfer ended */
            s->irq_stale = true;
        } else if (s->dmac_end[ch] < s->dmac_next) {
            s->dmac_next = s->dmac_end[ch];
        }
    }
}

static inline void dmac_tick(sh2_t *s)
{
    if (s->cycles >= s->dmac_next)
        dmac_settle(s);
}

static void dmac_run(sh2_t *s)
{
    static const u8 unit[4] = { 1, 2, 4, 4 };

    s->irq_stale = true;
    if ((be_read(&s->io[IO_DMAOR], 4) & 7) != 1) /* DME set, no NMIF / AE */
        return;
    for (unsigned ch = 0; ch < 2; ch++) {
        u8 *r = &s->io[IO_DMAC + ch * 0x10];
        u32 chcr = be_read(r + 12, 4);
        if ((chcr & 3) != 1 || s->dmac_end[ch]) /* DE set and TE clear, not already running */
            continue;

        u32 src = be_read(r, 4), dst = be_read(r + 4, 4);
        u32 count = be_read(r + 8, 4) & 0xFFFFFF;
        unsigned size = unit[(chcr >> 10) & 3];
        unsigned sm = (chcr >> 12) & 3, dm = (chcr >> 14) & 3;
        u64 time = 0;

        if (count == 0)
            count = 0x1000000;
        while (count--) {
            time += dmac_access(s, src, size, false) + dmac_access(s, dst, size, true);
            bus_write(s, dst, bus_read(s, src, size), size);
            if (sm == 1) src += size; else if (sm == 2) src -= size;
            if (dm == 1) dst += size; else if (dm == 2) dst -= size;
        }
        be_write(r, src, 4);
        be_write(r + 4, dst, 4);
        be_write(r + 8, 0, 4);
        s->dmac_end[ch] = s->cycles + (time ? time : 1);
        if (s->dmac_end[ch] < s->dmac_next)
            s->dmac_next = s->dmac_end[ch];
    }
}

static void onchip_write(sh2_t *s, unsigned off, u32 v, unsigned size)
{
    s->irq_stale = true; /* priorities, enables, flags: any of them may be in this */
    if (off >= IO_DIVU && off < IO_DIVU_END) {
        unsigned idx = (off >> 2) & 7;
        divu_wait(s);
        if (size < 4) { /* partial write: merge into the 32-bit register */
            unsigned shift = 8 * (4 - size - (off & 3));
            u32 mask = (size == 2 ? 0xFFFFu : 0xFFu) << shift;
            v = (divu_read(s, idx) & ~mask) | ((v << shift) & mask);
        }
        divu_write(s, idx, v);
        return;
    }
    if (off == IO_CCR && size == 2) {
        /* a word written to the cache control register: the low byte is
         * the one it takes. Programs read the word, set CP in the low
         * byte and write it back to purge the cache. */
        onchip_write8(s, off, (u8)v);
        return;
    }
    if (size == 2 && (off == IO_WTCSR || off == IO_WTCSR + 2)) {
        wdt_write(s, off, (u16)v);
        return;
    }
    for (unsigned i = 0; i < size; i++)
        onchip_write8(s, off + i, (u8)(v >> (8 * (size - 1 - i))));
    if (off >= IO_DMAC && off < IO_DMAC_END)
        dmac_run(s);
}

/* The counter moves once every 8, 32 or 128 CPU cycles; the fourth choice
 * is an external clock that is not connected. */
static void frt_set_clock(sh2_t *s)
{
    unsigned sel = s->io[IO_TCR] & 3;

    s->frt_div = sel == 3 ? 0 : 8u << (2 * sel);
}

static void frt_count(sh2_t *s)
{
    unsigned div = s->frt_div;
    u8 before = s->io[IO_FTCSR];

    while (s->frt_acc >= div) {
        s->frt_acc -= div;
        s->frc++;
        if (s->frc == 0)
            s->io[IO_FTCSR] |= 0x02; /* OVF */
        if (s->frc == s->ocrb)
            s->io[IO_FTCSR] |= 0x04; /* OCFB */
        if (s->frc == s->ocra) {
            s->io[IO_FTCSR] |= 0x08; /* OCFA */
            if (s->io[IO_FTCSR] & 0x01) /* CCLRA */
                s->frc = 0;
        }
    }
    if (s->io[IO_FTCSR] != before)
        s->irq_stale = true;
}

static inline void frt_tick(sh2_t *s, unsigned cycles)
{
    if (!s->frt_div)
        return;
    s->frt_acc += cycles;
    if (s->frt_acc >= s->frt_div)
        frt_count(s);
}

/* Watchdog timer. WTCNT counts up once every 2 to 8192 CPU cycles while
 * WTCSR.TME is set; when it wraps around WTCSR.OVF is set. In interval
 * timer mode (WT/IT clear) that asks for an interrupt, with the priority
 * in IPRA[7:4] and the vector in VCRWDT[14:8]; watchdog mode, which would
 * reset the chip, only sets RSTCSR.WOVF here. Clearing TME stops the count
 * and sets WTCNT back to 0; it also clears OVF, which the manual does not
 * say but programs rely on. */
enum { WTCSR_OVF = 0x80, WTCSR_WT = 0x40, WTCSR_TME = 0x20, RSTCSR_WOVF = 0x80 };

static void wdt_set_clock(sh2_t *s)
{
    static const u16 div[8] = { 2, 64, 128, 256, 512, 1024, 4096, 8192 };
    u8 csr = s->io[IO_WTCSR];

    s->wdt_div = (csr & WTCSR_TME) ? div[csr & 7] : 0;
    if (!s->wdt_div) {
        s->io[IO_WTCNT] = 0;
        s->wdt_acc = 0;
    }
}

static void wdt_count(sh2_t *s)
{
    while (s->wdt_acc >= s->wdt_div) {
        s->wdt_acc -= s->wdt_div;
        if (++s->io[IO_WTCNT] == 0) {
            if (s->io[IO_WTCSR] & WTCSR_WT) {
                s->io[IO_RSTCSR] |= RSTCSR_WOVF;
            } else {
                s->io[IO_WTCSR] |= WTCSR_OVF;
                s->irq_stale = true;
            }
        }
    }
}

static inline void wdt_tick(sh2_t *s, unsigned cycles)
{
    if (!s->wdt_div)
        return;
    s->wdt_acc += cycles;
    if (s->wdt_acc >= s->wdt_div)
        wdt_count(s);
}

/* WTCSR and WTCNT share the word at 0xFFFFFE80, told apart by the upper
 * byte: 0xA5 writes WTCSR, 0x5A writes WTCNT. At 0xFFFFFE82, 0xA5 with 0
 * clears RSTCSR.WOVF and 0x5A writes RSTE and RSTS. OVF and WOVF can only
 * be cleared. */
static void wdt_write(sh2_t *s, unsigned off, u16 v)
{
    u8 key = (u8)(v >> 8), lo = (u8)v;

    if (off == IO_WTCSR) {
        if (key == 0xA5) {
            /* OVF is cleared by writing 0 after reading it as 1 */
            u8 ovf = s->io[IO_WTCSR] & WTCSR_OVF;
            if (!(lo & WTCSR_OVF) && s->wdt_ovf_read)
                ovf = 0;
            s->wdt_ovf_read = false;
            /* stopping the timer drops OVF too, and with it the interval
             * interrupt: Actua Golf's handler only writes 0xA582 */
            if (!(lo & WTCSR_TME))
                ovf = 0;
            s->io[IO_WTCSR] = (u8)(ovf | (lo & 0x67) | 0x18);
            s->irq_stale = true;
            wdt_set_clock(s);
        } else if (key == 0x5A) {
            s->io[IO_WTCNT] = lo;
        }
    } else if (key == 0xA5) {
        if (lo == 0)
            s->io[IO_RSTCSR] &= (u8)~RSTCSR_WOVF;
    } else if (key == 0x5A) {
        s->io[IO_RSTCSR] = (u8)((s->io[IO_RSTCSR] & RSTCSR_WOVF) | (lo & 0x60) | 0x1F);
    }
}

static void wdt_reset(sh2_t *s)
{
    s->io[IO_WTCSR] = 0x18;
    s->io[IO_WTCNT] = 0;
    s->io[IO_RSTCSR] = 0x1F;
    wdt_set_clock(s);
}

void sh2_frt_input_capture(sh2_t *s)
{
    s->ficr = s->frc;
    s->io[IO_FTCSR] |= 0x80; /* ICF */
    s->irq_stale = true;
}

/* ------------------------------------------------------------------------
 * Memory access
 * ---------------------------------------------------------------------- */

/* A read made while a turn of a candidate wait loop is being watched. */
static void idle_note(sh2_t *s, u32 addr, unsigned size, u32 value)
{
    int n = s->idle.nreads;

    if (n == 8) {
        s->idle.tracking = false;
        return;
    }
    s->idle.addr[n] = addr;
    s->idle.size[n] = (u8)size;
    s->idle.value[n] = value;
    s->idle.nreads = n + 1;
}

/* An instruction run while a turn is being watched. */
static inline void idle_op(sh2_t *s, u16 op)
{
    if (s->idle.nops < 8)
        s->idle.op[s->idle.nops] = op;
    s->idle.nops++;
}

/* ------------------------------------------------------------------------
 * Cache
 * ---------------------------------------------------------------------- */

/* The six LRU bits say, for each pair of ways (0-1, 0-2, 0-3, 1-2, 1-3,
 * 2-3, from bit 5 down), which of the two was used last. Using a way
 * clears and sets its own three of them. */
static const u8 lru_clear[4] = { 0x38, 0x06, 0x01, 0x00 };
static const u8 lru_set[4]   = { 0x00, 0x20, 0x14, 0x0B };

static void cache_mode(sh2_t *s)
{
    s->cache_on = (s->io[IO_CCR] & CCR_CE) != 0;
    s->cache_fast = s->cache_on && !(s->io[IO_CCR] & CCR_TW);
    /* with the cache on, translated code leaves reads and writes of the
     * cached area (the first 512M) to the helpers */
    s->jit_fast = s->cache_on ? 0x400 : 0x800;
}

static inline unsigned size_index(unsigned size) { return size >> 1; } /* 1, 2, 4 -> 0, 1, 2 */

/* What an access past the cache waits for the bus. */
static inline void bus_wait(sh2_t *s, u32 addr, unsigned size, bool write)
{
    unsigned page = (addr >> 19) & 0xFF;

    s->bus_touched = true;

    if (write ? s->bus.wpage[page] != NULL : s->bus.rpage[page] != NULL)
        s->fill_stall += write ? s->bus.wcost[size_index(size)][page] : s->bus.rcost[size_index(size)][page];
    else if (s->bus.cost)
        s->fill_stall += s->bus.cost(addr & 0x07FFFFFFu, size, write);
}

/* The way that holds addr, or -1. In two way mode ways 0 and 1 are RAM. */
static inline int cache_find(const sh2_t *s, u32 addr)
{
    const u32 *t = s->cache_tag[(addr >> 4) & 63];
    u32 tag = (addr & 0x1FFFFC00u) | 1;

    if (t[3] == tag) return 3;
    if (t[2] == tag) return 2;
    if (s->io[IO_CCR] & CCR_TW) return -1;
    if (t[1] == tag) return 1;
    if (t[0] == tag) return 0;
    return -1;
}

static inline unsigned cache_victim(const sh2_t *s, unsigned lru)
{
    if (s->io[IO_CCR] & CCR_TW) return (lru & 0x01) ? 2 : 3;
    if ((lru & 0x38) == 0x38)   return 0;
    if ((lru & 0x26) == 0x06)   return 1;
    if ((lru & 0x15) == 0x01)   return 2;
    return 3;
}

static inline u8 *cache_data(sh2_t *s, u32 addr, int way)
{
    return &s->cache_ram[((u32)way << 10) | (addr & 0x3F0)];
}

/* A read of plain memory at addr (page = its 512K) through the cache: the
 * line it is in, filled first on a miss unless fill is false, in which
 * case NULL means read the memory itself. */
static inline u8 *cache_read_line(sh2_t *s, u32 addr, const u8 *page, bool fill)
{
    unsigned set = (addr >> 4) & 63;
    int way = cache_find(s, addr);

    if (way < 0) {
        if (!fill)
            return NULL;
        way = (int)cache_victim(s, s->cache_lru[set]);
        s->cache_tag[set][way] = (addr & 0x1FFFFC00u) | 1;
        memcpy(cache_data(s, addr, way), page + (addr & 0x7FFF0), 16);
        s->fill_stall += cache_fill_cycles(addr);
        s->bus_touched = true;
    }
    s->cache_lru[set] = (u8)((s->cache_lru[set] & ~lru_clear[way]) | lru_set[way]);
    return cache_data(s, addr, way);
}

/* What the CPU would read at addr of the cached area right now, without
 * using the cache for it: for looking, not for running. */
static u32 cache_peek(sh2_t *s, u32 addr, unsigned size)
{
    int way = s->cache_on ? cache_find(s, addr) : -1;

    if (way >= 0)
        return be_read(cache_data(s, addr, way) + (addr & 15), size);
    return be_read(s->bus.rpage[(addr >> 19) & 0xFF] + (addr & 0x7FFFF), size);
}

/* The instructions from pc for len bytes being fetched, line by line. */
static void cache_fetch_run(sh2_t *s, u32 pc, u32 len)
{
    const u8 *page = s->bus.rpage[(pc >> 19) & 0xFF];
    bool fill = !(s->io[IO_CCR] & CCR_ID);

    if (!page)
        return;
    for (u32 a = pc & ~15u; a < pc + len; a += 16)
        cache_read_line(s, a, page, fill);
}

/* Address array (0x60000000): entry from bits 9-4, way from CCR.W1-W0. */
static u32 cache_array_read(const sh2_t *s, u32 addr)
{
    unsigned set = (addr >> 4) & 63, way = (s->io[IO_CCR] >> 6) & 3;
    u32 t = s->cache_tag[set][way];

    return (t & 0x1FFFFC00u) | ((u32)s->cache_lru[set] << 4) | ((t & 1) << 2);
}

/* The tag and the valid bit come from the address written to, the LRU
 * bits from the data (SH7604 manual, figure 8.11). */
static void cache_array_write(sh2_t *s, u32 addr, u32 v)
{
    unsigned set = (addr >> 4) & 63, way = (s->io[IO_CCR] >> 6) & 3;

    s->cache_tag[set][way] = (addr & 0x1FFFFC00u) | ((addr >> 2) & 1);
    s->cache_lru[set] = (u8)((v >> 4) & 0x3F);
}

/* Associative purge (0x40000000): the line holding addr, if any, is let go. */
static void cache_purge_line(sh2_t *s, u32 addr)
{
    u32 *t = s->cache_tag[(addr >> 4) & 63], tag = (addr & 0x1FFFFC00u) | 1;

    for (int w = 0; w < 4; w++)
        if (t[w] == tag)
            t[w] = 0;
}

#define FTCSR_ADDR 0xFFFFFE11u

/* The bus as the DMAC sees it: the cached area is no different from the
 * cache-through one, and the cache is neither looked at nor changed. */
static u32 bus_read(sh2_t *s, u32 addr, unsigned size)
{
    addr &= ~(u32)(size - 1);
    if (addr < 0x40000000u) {
        const u8 *page = s->bus.rpage[(addr >> 19) & 0xFF];
        if (page)
            return be_read(page + (addr & 0x7FFFF), size);
        return s->bus.read(s->bus.ctx, addr & 0x07FFFFFF, size);
    }
    return sh2_mem_read(s, addr, size);
}

static void bus_write(sh2_t *s, u32 addr, u32 value, unsigned size)
{
    addr &= ~(u32)(size - 1);
    if (addr < 0x40000000u) {
        u8 *page = s->bus.wpage[(addr >> 19) & 0xFF];
        if (page) {
            if (s->jit)
                sh2_jit_touch(s->jit, addr);
            be_write(page + (addr & 0x7FFFF), value, size);
        } else
            s->bus.write(s->bus.ctx, addr & 0x07FFFFFF, value, size);
        return;
    }
    sh2_mem_write(s, addr, value, size);
}

u32 sh2_mem_read(sh2_t *s, u32 addr, unsigned size)
{
    addr &= ~(u32)(size - 1);
    if (s->sh1) {
        s->idle.tracking = false;
        return s->bus.read(s->bus.ctx, addr & 0x0FFFFFFF, size);
    }
    switch (addr >> 29) {
    case 0: case 1: { /* cached and cache-through views of the same bus */
        const u8 *page = s->bus.rpage[(addr >> 19) & 0xFF];
        u32 v;
        if (page) {
            const u8 *line = NULL;
            if (s->cache_on && addr < 0x20000000u)
                line = cache_read_line(s, addr, page, !(s->io[IO_CCR] & CCR_OD));
            if (!line)
                bus_wait(s, addr, size, false);
            v = line ? be_read(line + (addr & 15), size) : be_read(page + (addr & 0x7FFFF), size);
            if (s->idle.tracking)
                idle_note(s, addr, size, v);
            return v;
        }
        s->idle.tracking = false; /* a device: reading it may not be repeatable */
        if (s->cache_on && addr < 0x20000000u) {
            /* devices are not filled into the cache, but a line put there
             * through the address array is still found */
            int way = cache_find(s, addr);
            if (way >= 0)
                return be_read(cache_data(s, addr, way) + (addr & 15), size);
        }
        bus_wait(s, addr, size, false);
        return s->bus.read(s->bus.ctx, addr & 0x07FFFFFF, size);
    }
    case 3:
        s->idle.tracking = false;
        return size == 4 ? cache_array_read(s, addr) : 0;
    case 4: /* not in the manual's map: the data array shows up here too */
    case 6:
        s->idle.tracking = false;
        return be_read(&s->cache_ram[addr & 0xFFF], size);
    case 7:
        if (addr == FTCSR_ADDR && size == 1 && s->idle.tracking) {
            idle_note(s, addr, 1, s->io[IO_FTCSR]);
            s->ftcsr_read |= s->io[IO_FTCSR] & 0x8E;
            return s->io[IO_FTCSR];
        }
        s->idle.tracking = false;
        if (addr >= 0xFFFFFE00u)
            return onchip_read(s, addr & 0x1FF, size);
        return 0;
    default:
        s->idle.tracking = false;
        return 0;
    }
}

void sh2_mem_write(sh2_t *s, u32 addr, u32 value, unsigned size)
{
    addr &= ~(u32)(size - 1);
    s->idle.tracking = false;
    if (s->sh1) {
        s->bus.write(s->bus.ctx, addr & 0x0FFFFFFF, value, size);
        return;
    }
    switch (addr >> 29) {
    case 0: case 1: {
        u8 *page = s->bus.wpage[(addr >> 19) & 0xFF];
        if (s->cache_on && addr < 0x20000000u) {
            /* write-through: a line that holds the address takes the
             * write too, a miss leaves the cache as it was */
            int way = cache_find(s, addr);
            if (way >= 0) {
                unsigned set = (addr >> 4) & 63;
                be_write(cache_data(s, addr, way) + (addr & 15), value, size);
                s->cache_lru[set] = (u8)((s->cache_lru[set] & ~lru_clear[way]) | lru_set[way]);
            }
        }
        bus_wait(s, addr, size, true); /* write-through: it goes to the bus either way */
        if (page) {
            if (s->jit)
                sh2_jit_touch(s->jit, addr);
            be_write(page + (addr & 0x7FFFF), value, size);
        } else
            s->bus.write(s->bus.ctx, addr & 0x07FFFFFF, value, size);
        break;
    }
    case 2:
        cache_purge_line(s, addr);
        break;
    case 3:
        if (size == 4)
            cache_array_write(s, addr, value);
        break;
    case 4:
    case 6:
        be_write(&s->cache_ram[addr & 0xFFF], value, size);
        break;
    case 7:
        if (addr >= 0xFFFFFE00u)
            onchip_write(s, addr & 0x1FF, value, size);
        break;
    default:
        break;
    }
}

/* Instruction fetch: the same read, kept out of the wait loop bookkeeping. */
static inline u32 fetch16(sh2_t *s, u32 pc)
{
    if (s->sh1)
        return s->bus.read(s->bus.ctx, pc & 0x0FFFFFFE, 2);
    const u8 *page = pc < 0x40000000u ? s->bus.rpage[(pc >> 19) & 0xFF] : NULL;

    if (page) {
        if (s->cache_on && pc < 0x20000000u) {
            const u8 *line = cache_read_line(s, pc, page, !(s->io[IO_CCR] & CCR_ID));
            if (line)
                return be_read(line + (pc & 14), 2);
        }
        s->fill_stall += s->bus.fcost[(pc >> 19) & 0xFF];
        s->bus_touched = true;
        return be_read(page + (pc & 0x7FFFE), 2);
    }
    return sh2_mem_read(s, pc, 2);
}

#define mr8(a)      sh2_mem_read(s, (a), 1)
#define mr16(a)     sh2_mem_read(s, (a), 2)
#define mr32(a)     sh2_mem_read(s, (a), 4)
#define mw8(a, v)   sh2_mem_write(s, (a), (v), 1)
#define mw16(a, v)  sh2_mem_write(s, (a), (v), 2)
#define mw32(a, v)  sh2_mem_write(s, (a), (v), 4)

/* ------------------------------------------------------------------------
 * Exceptions and interrupts
 * ---------------------------------------------------------------------- */

static void exception(sh2_t *s, unsigned vector, u32 return_pc)
{
    s->r[15] -= 4; mw32(s->r[15], s->sr);
    s->r[15] -= 4; mw32(s->r[15], return_pc);
    s->pc = mr32(s->vbr + vector * 4);
}

void sh2_set_irl(sh2_t *s, unsigned level, unsigned vector)
{
    s->irl_level = (u8)(level & 0xF);
    s->irl_vector = (u8)vector;
    s->irq_stale = true;
}

void sh2_nmi(sh2_t *s)
{
    s->nmi_pending = true;
}

/* The strongest interrupt request there is right now, external or from
 * the on-chip modules. True when the CPU would accept it. */
static bool interrupt_request(const sh2_t *s, unsigned *plevel, unsigned *pvector, bool *pexternal)
{
    unsigned level = s->irl_level, vector = s->irl_vector;
    bool external = level > 0;
    unsigned lv;

    /* DIVU overflow: priority in IPRA[15:12] */
    lv = s->io[IO_IPRA] >> 4;
    if ((s->dvcr & 3) == 3 && lv > level) {
        level = lv; vector = s->vcrdiv & 0x7F; external = false;
    }

    /* DMAC transfer end: priority in IPRA[11:8] */
    lv = s->io[IO_IPRA] & 0xF;
    for (unsigned ch = 0; ch < 2 && lv > level; ch++) {
        if ((s->io[IO_DMAC + ch * 0x10 + 15] & 6) == 6) { /* TE and IE */
            level = lv; external = false;
            vector = s->io[IO_VCRDMA0 + ch * 8 + 3] & 0x7F;
        }
    }

    /* watchdog in interval timer mode: priority in IPRA[7:4] */
    lv = s->io[IO_IPRA + 1] >> 4;
    if ((s->io[IO_WTCSR] & (WTCSR_OVF | WTCSR_WT)) == WTCSR_OVF && lv > level) {
        level = lv; external = false;
        vector = s->io[IO_VCRWDT] & 0x7F;
    }

    /* FRT: priority in IPRB[11:8] */
    lv = s->io[IO_IPRB] & 0xF;
    u8 flags = s->io[IO_FTCSR] & s->io[IO_TIER] & 0x8E;
    if (flags && lv > level) {
        level = lv; external = false;
        if (flags & 0x80)      vector = s->io[IO_VCRC] & 0x7F;     /* ICI */
        else if (flags & 0x0C) vector = s->io[IO_VCRC + 1] & 0x7F; /* OCI */
        else                   vector = s->io[IO_VCRD] & 0x7F;     /* OVI */
    }

    *plevel = level;
    *pvector = vector;
    *pexternal = external;
    return level > ((s->sr >> 4) & 0xF);
}

/* The same, from what was worked out last time when nothing changed since. */
static inline bool interrupt_wanted(sh2_t *s)
{
    if (s->irq_stale) {
        unsigned level, vector;
        bool external;

        interrupt_request(s, &level, &vector, &external);
        s->irq_level = (u8)level;
        s->irq_vector = (u8)vector;
        s->irq_external = external;
        s->irq_stale = false;
    }
    return s->irq_level > ((s->sr >> 4) & 0xF);
}

bool sh2_interrupt_pending(sh2_t *s)
{
    return s->nmi_pending || interrupt_wanted(s);
}

/* The free running timer as reset leaves it. */
static void frt_reset(sh2_t *s)
{
    memset(&s->io[IO_TIER], 0, IO_FICRL + 1 - IO_TIER);
    s->io[IO_TIER] = 0x01;
    s->io[IO_TOCR] = 0xE0;
    s->frc = 0; s->ficr = 0; s->frt_acc = 0;
    s->ocra = s->ocrb = 0xFFFF;
    frt_set_clock(s);
}

/* Standby (SLEEP with SBYCR.SSBY set) initializes the free running timer
 * and the DMAC channel and operation registers; the interrupt controller,
 * bus state controller and the rest are kept. Done when the NMI wakes the
 * CPU, so nothing latched while it slept survives either. */
static void standby_exit(sh2_t *s)
{
    frt_reset(s);
    memset(&s->io[IO_DMAC + 0x0C], 0, 4); /* CHCR0 */
    memset(&s->io[IO_DMAC + 0x1C], 0, 4); /* CHCR1 */
    memset(&s->io[IO_DMAOR], 0, 4);
    s->chcr_te_read = 0;
    s->dmac_end[0] = s->dmac_end[1] = 0;
    s->dmac_next = ~0ull;
    s->irq_stale = true;
}

/* Enters an interrupt and returns the cycles that takes. */
static int take_interrupt(sh2_t *s)
{
    unsigned level = s->irq_level, vector = s->irq_vector;
    bool external = s->irq_external;

    if (s->nmi_pending) {
        s->nmi_pending = false;
        if (s->sleeping && (s->io[IO_SBYCR] & 0x80))
            standby_exit(s);
        else /* the DMAC stops: no transfer starts until NMIF is cleared */
            s->io[IO_DMAOR + 3] |= 0x02;
        exception(s, 11, s->pc);
        s->sr |= 0xF0;
        s->sleeping = false;
        return 13;
    }

    if (s->in_capture || (!external && vector == (s->io[IO_VCRC] & 0x7Fu) &&
                          (s->io[IO_FTCSR] & s->io[IO_TIER] & 0x80))) {
        if (!s->in_capture++)
            sh2_stop(s); /* the turn ends: the CPUs are kept closer from here */
    }
    exception(s, vector, s->pc);
    s->interrupts++;
    s->sr = (s->sr & ~0xF0u) | (level << 4);
    s->sleeping = false;
    if (external && s->bus.irq_ack)
        s->bus.irq_ack(s->bus.ctx, s, level);
    return 13;
}

/* Returns the cycles spent entering an interrupt, or 0 if none was taken. */
static inline int check_interrupts(sh2_t *s)
{
    if (s->nmi_pending || (interrupt_wanted(s) && s->cycles >= s->mask_valid_at))
        return take_interrupt(s);
    return 0;
}

/* ------------------------------------------------------------------------
 * Instruction execution
 * ---------------------------------------------------------------------- */

static inline void set_t(sh2_t *s, bool c)
{
    s->sr = (s->sr & ~SR_T) | (c ? SR_T : 0);
}

/* Instructions that change PC are not allowed in a delay slot. */
static bool is_branch_op(u16 op)
{
    unsigned lo = op & 0xFF;
    switch (op >> 12) {
    case 0x0: return lo == 0x03 || lo == 0x23 || lo == 0x0B || lo == 0x2B;
    case 0x4: return lo == 0x0B || lo == 0x2B;
    case 0x8: { unsigned hi = (op >> 8) & 0xF; return hi == 0x9 || hi == 0xB || hi == 0xD || hi == 0xF; }
    case 0xA: case 0xB: return true;
    case 0xC: return (op >> 8) == 0xC3;
    default:  return false;
    }
}

/* MOV.W and MOV.L @(disp,PC) and MOVA: they read PC. */
static bool is_pc_relative_op(u16 op)
{
    return (op >> 12) == 0x9 || (op >> 12) == 0xD || (op >> 8) == 0xC7;
}

/* LDC, LDC.L, STC, STC.L, LDS, LDS.L, STS and STS.L: the instruction
 * after one of them is not preceded by an interrupt (SH7604 hardware
 * manual, table 4.10). A program lowers the mask with LDC and still runs
 * the next instruction before a pending interrupt comes in. */
static bool is_int_block_op(u16 op)
{
    unsigned lo = op & 0xFF;
    switch (op >> 12) {
    case 0x0: return lo == 0x02 || lo == 0x12 || lo == 0x22 ||  /* STC */
                     lo == 0x0A || lo == 0x1A || lo == 0x2A;    /* STS */
    case 0x4: return lo == 0x0E || lo == 0x1E || lo == 0x2E ||  /* LDC */
                     lo == 0x07 || lo == 0x17 || lo == 0x27 ||  /* LDC.L */
                     lo == 0x0A || lo == 0x1A || lo == 0x2A ||  /* LDS */
                     lo == 0x06 || lo == 0x16 || lo == 0x26 ||  /* LDS.L */
                     lo == 0x03 || lo == 0x13 || lo == 0x23 ||  /* STC.L */
                     lo == 0x02 || lo == 0x12 || lo == 0x22;    /* STS.L */
    default:  return false;
    }
}

/* What a PC relative instruction in the slot of a branch taken counts
 * from: the branch target plus SLOT_PC_BIAS, where elsewhere it counts
 * from its own address plus 4. */
#define SLOT_PC_BIAS 2

/* Runs the delay slot instruction (at s->pc) and then jumps to target.
 * The target is computed by the caller before the slot executes. */
static int delay_branch(sh2_t *s, u32 target)
{
    u16 op = (u16)fetch16(s, s->pc);
    int cyc = 0;

    if (s->idle.tracking)
        idle_op(s, op);
    if (!is_branch_op(op)) {
        /* exec counts PC relative addresses from s->pc + 2 */
        s->pc = is_pc_relative_op(op) ? target + SLOT_PC_BIAS - 2 : s->pc + 2;
        cyc = exec(s, op);
    }
    if (cyc == 0) { /* slot illegal instruction */
        s->illegal++;
        s->illegal_pc = s->pc - 2;
        exception(s, 6, target);
        return 8;
    }
    s->pc = target;
    if (is_int_block_op(op))
        s->int_block_pc = target;
    return cyc;
}

static void div1(sh2_t *s, unsigned n, unsigned m)
{
    u32 *R = s->r;
    u32 old_q = (s->sr & SR_Q) ? 1 : 0;
    u32 mbit  = (s->sr & SR_M) ? 1 : 0;
    u32 q     = R[n] >> 31;
    u32 tmp0, carry;

    R[n] = (R[n] << 1) | (s->sr & SR_T);
    tmp0 = R[n];
    if (old_q == mbit) { R[n] -= R[m]; carry = R[n] > tmp0; }
    else               { R[n] += R[m]; carry = R[n] < tmp0; }

    q = q ^ carry ^ mbit;
    s->sr = (s->sr & ~(SR_Q | SR_T)) | (q ? SR_Q : 0) | (q == mbit ? SR_T : 0);
}

/* Executes one opcode. On entry s->pc already points past the opcode.
 * Returns the cycle count, or 0 for an undefined opcode (nothing changed). */
static int exec(sh2_t *s, u16 op)
{
    const unsigned n = (op >> 8) & 0xF;
    const unsigned m = (op >> 4) & 0xF;
    const u32 t = s->sr & SR_T;
    u32 *R = s->r;

    switch (op >> 12) {
    case 0x0:
        switch (op & 0xF) {
        case 0x2: /* STC */
            switch (m) {
            case 0: R[n] = s->sr;  return 1;
            case 1: R[n] = s->gbr; return 1;
            case 2: R[n] = s->vbr; return 1;
            }
            return 0;
        case 0x3:
            if (m == 0) { /* BSRF */
                u32 target = s->pc + 2 + R[n];
                s->pr = s->pc + 2;
                return 2 + delay_branch(s, target);
            }
            if (m == 2) /* BRAF */
                return 2 + delay_branch(s, s->pc + 2 + R[n]);
            return 0;
        case 0x4: mw8(R[n] + R[0], R[m]);  return 1;
        case 0x5: mw16(R[n] + R[0], R[m]); return 1;
        case 0x6: mw32(R[n] + R[0], R[m]); return 1;
        case 0x7: s->macl = R[n] * R[m];   return 2; /* MUL.L */
        case 0x8:
            switch (m) {
            case 0: set_t(s, false); return 1;           /* CLRT */
            case 1: set_t(s, true);  return 1;           /* SETT */
            case 2: s->mach = s->macl = 0; return 1;     /* CLRMAC */
            }
            return 0;
        case 0x9:
            switch (m) {
            case 0: return 1;                                       /* NOP */
            case 1: s->sr &= ~(SR_M | SR_Q | SR_T); return 1;       /* DIV0U */
            case 2: R[n] = t; return 1;                             /* MOVT */
            }
            return 0;
        case 0xA: /* STS */
            switch (m) {
            case 0: R[n] = s->mach; return 1;
            case 1: R[n] = s->macl; return 1;
            case 2: R[n] = s->pr;   return 1;
            }
            return 0;
        case 0xB:
            switch (m) {
            case 0: /* RTS */
                return 2 + delay_branch(s, s->pr);
            case 1: /* SLEEP */
                s->sleeping = true;
                return 3;
            case 2: { /* RTE */
                u32 target = mr32(R[15]); R[15] += 4;
                if (s->in_capture)
                    s->in_capture--;
                s->sr = mr32(R[15]) & SH2_SR_MASK; R[15] += 4;
                /* the request is compared with the mask put back 5 states
                 * after it is in SR (SH7604 manual, table 5.8): what the
                 * interrupt broke into goes on a little before a request
                 * still there is taken again, as the slave's blanking
                 * interrupts are while the blank lasts (Destruction Derby's
                 * slave takes its jobs during VBlank so) */
                s->mask_valid_at = s->cycles + 4 + 5;
                return 4 + delay_branch(s, target);
            }
            }
            return 0;
        case 0xC: R[n] = (u32)(s8)mr8(R[m] + R[0]);   return 1;
        case 0xD: R[n] = (u32)(s16)mr16(R[m] + R[0]); return 1;
        case 0xE: R[n] = mr32(R[m] + R[0]);           return 1;
        case 0xF: { /* MAC.L */
            s64 a = (s32)mr32(R[n]); R[n] += 4;
            s64 b = (s32)mr32(R[m]); R[m] += 4;
            s64 mac = (s64)((((u64)s->mach << 32) | s->macl) + (u64)(a * b));
            if (s->sr & SR_S) { /* 48-bit saturation */
                if (mac > 0x00007FFFFFFFFFFFll)  mac = 0x00007FFFFFFFFFFFll;
                if (mac < -0x0000800000000000ll) mac = -0x0000800000000000ll;
            }
            s->mach = (u32)((u64)mac >> 32);
            s->macl = (u32)mac;
            return 3;
        }
        }
        return 0;

    case 0x1: /* MOV.L Rm,@(disp,Rn) */
        mw32(R[n] + (op & 0xF) * 4, R[m]);
        return 1;

    case 0x2:
        switch (op & 0xF) {
        case 0x0: mw8(R[n], R[m]);  return 1;
        case 0x1: mw16(R[n], R[m]); return 1;
        case 0x2: mw32(R[n], R[m]); return 1;
        case 0x4: { u32 v = R[m]; R[n] -= 1; mw8(R[n], v);  return 1; }
        case 0x5: { u32 v = R[m]; R[n] -= 2; mw16(R[n], v); return 1; }
        case 0x6: { u32 v = R[m]; R[n] -= 4; mw32(R[n], v); return 1; }
        case 0x7: { /* DIV0S */
            u32 q = R[n] >> 31, mm = R[m] >> 31;
            s->sr = (s->sr & ~(SR_Q | SR_M | SR_T)) | (q ? SR_Q : 0) | (mm ? SR_M : 0) | (q ^ mm);
            return 1;
        }
        case 0x8: set_t(s, (R[n] & R[m]) == 0); return 1; /* TST */
        case 0x9: R[n] &= R[m]; return 1;
        case 0xA: R[n] ^= R[m]; return 1;
        case 0xB: R[n] |= R[m]; return 1;
        case 0xC: { /* CMP/STR */
            u32 x = R[n] ^ R[m];
            set_t(s, !(x & 0xFF000000u) || !(x & 0x00FF0000u) || !(x & 0x0000FF00u) || !(x & 0x000000FFu));
            return 1;
        }
        case 0xD: R[n] = (R[m] << 16) | (R[n] >> 16); return 1; /* XTRCT */
        case 0xE: s->macl = (u32)(u16)R[n] * (u32)(u16)R[m]; return 2;               /* MULU.W */
        case 0xF: s->macl = (u32)((s32)(s16)R[n] * (s32)(s16)R[m]); return 2;        /* MULS.W */
        }
        return 0;

    case 0x3:
        switch (op & 0xF) {
        case 0x0: set_t(s, R[n] == R[m]); return 1;             /* CMP/EQ */
        case 0x2: set_t(s, R[n] >= R[m]); return 1;             /* CMP/HS */
        case 0x3: set_t(s, (s32)R[n] >= (s32)R[m]); return 1;   /* CMP/GE */
        case 0x4: div1(s, n, m); return 1;
        case 0x5: { /* DMULU.L */
            u64 p = (u64)R[n] * (u64)R[m];
            s->mach = (u32)(p >> 32); s->macl = (u32)p;
            return 2;
        }
        case 0x6: set_t(s, R[n] > R[m]); return 1;              /* CMP/HI */
        case 0x7: set_t(s, (s32)R[n] > (s32)R[m]); return 1;    /* CMP/GT */
        case 0x8: R[n] -= R[m]; return 1;
        case 0xA: { /* SUBC */
            u32 tmp1 = R[n] - R[m], tmp0 = R[n];
            R[n] = tmp1 - t;
            set_t(s, tmp0 < tmp1 || tmp1 < R[n]);
            return 1;
        }
        case 0xB: { /* SUBV */
            u32 a = R[n], b = R[m], r = a - b;
            R[n] = r;
            set_t(s, ((a ^ b) & (a ^ r)) >> 31);
            return 1;
        }
        case 0xC: R[n] += R[m]; return 1;
        case 0xD: { /* DMULS.L */
            s64 p = (s64)(s32)R[n] * (s64)(s32)R[m];
            s->mach = (u32)((u64)p >> 32); s->macl = (u32)p;
            return 2;
        }
        case 0xE: { /* ADDC */
            u32 tmp1 = R[n] + R[m], tmp0 = R[n];
            R[n] = tmp1 + t;
            set_t(s, tmp0 > tmp1 || tmp1 > R[n]);
            return 1;
        }
        case 0xF: { /* ADDV */
            u32 a = R[n], b = R[m], r = a + b;
            R[n] = r;
            set_t(s, (~(a ^ b) & (a ^ r)) >> 31);
            return 1;
        }
        }
        return 0;

    case 0x4:
        switch (op & 0xFF) {
        case 0x00: case 0x20: set_t(s, R[n] >> 31); R[n] <<= 1; return 1;       /* SHLL, SHAL */
        case 0x10: R[n]--; set_t(s, R[n] == 0); return 1;                       /* DT */
        case 0x01: set_t(s, R[n] & 1); R[n] >>= 1; return 1;                    /* SHLR */
        case 0x11: set_t(s, (s32)R[n] >= 0); return 1;                          /* CMP/PZ */
        case 0x21: set_t(s, R[n] & 1); R[n] = (u32)((s32)R[n] >> 1); return 1;  /* SHAR */
        case 0x02: R[n] -= 4; mw32(R[n], s->mach); return 1;
        case 0x12: R[n] -= 4; mw32(R[n], s->macl); return 1;
        case 0x22: R[n] -= 4; mw32(R[n], s->pr);   return 1;
        case 0x03: R[n] -= 4; mw32(R[n], s->sr);   return 2;
        case 0x13: R[n] -= 4; mw32(R[n], s->gbr);  return 2;
        case 0x23: R[n] -= 4; mw32(R[n], s->vbr);  return 2;
        case 0x04: set_t(s, R[n] >> 31); R[n] = (R[n] << 1) | (R[n] >> 31); return 1;     /* ROTL */
        case 0x24: { u32 c = R[n] >> 31; R[n] = (R[n] << 1) | t; set_t(s, c); return 1; } /* ROTCL */
        case 0x05: set_t(s, R[n] & 1); R[n] = (R[n] >> 1) | (R[n] << 31); return 1;       /* ROTR */
        case 0x15: set_t(s, (s32)R[n] > 0); return 1;                                     /* CMP/PL */
        case 0x25: { u32 c = R[n] & 1; R[n] = (R[n] >> 1) | (t << 31); set_t(s, c); return 1; } /* ROTCR */
        case 0x06: s->mach = mr32(R[n]); R[n] += 4; return 1;
        case 0x16: s->macl = mr32(R[n]); R[n] += 4; return 1;
        case 0x26: s->pr   = mr32(R[n]); R[n] += 4; return 1;
        case 0x07: s->sr   = mr32(R[n]) & SH2_SR_MASK; R[n] += 4; return 3;
        case 0x17: s->gbr  = mr32(R[n]); R[n] += 4; return 3;
        case 0x27: s->vbr  = mr32(R[n]); R[n] += 4; return 3;
        case 0x08: R[n] <<= 2;  return 1;
        case 0x18: R[n] <<= 8;  return 1;
        case 0x28: R[n] <<= 16; return 1;
        case 0x09: R[n] >>= 2;  return 1;
        case 0x19: R[n] >>= 8;  return 1;
        case 0x29: R[n] >>= 16; return 1;
        case 0x0A: s->mach = R[n]; return 1;
        case 0x1A: s->macl = R[n]; return 1;
        case 0x2A: s->pr   = R[n]; return 1;
        case 0x0B: { /* JSR */
            u32 target = R[n];
            s->pr = s->pc + 2;
            return 2 + delay_branch(s, target);
        }
        case 0x1B: { /* TAS.B */
            /* the read never goes through the cache, whatever the area:
             * it is the semaphore of the two CPUs. The write is a plain
             * write through, updating the line if it holds the byte. */
            u32 a = R[n];
            u32 v = mr8(a < 0x20000000u ? a | 0x20000000u : a);
            set_t(s, v == 0);
            mw8(R[n], v | 0x80);
            return 4;
        }
        case 0x2B: return 2 + delay_branch(s, R[n]); /* JMP */
        case 0x0E: s->sr  = R[n] & SH2_SR_MASK; return 1;
        case 0x1E: s->gbr = R[n]; return 1;
        case 0x2E: s->vbr = R[n]; return 1;
        }
        if ((op & 0xF) == 0xF) { /* MAC.W */
            s32 a = (s16)mr16(R[n]); R[n] += 2;
            s32 b = (s16)mr16(R[m]); R[m] += 2;
            s64 mul = (s64)a * b;
            if (s->sr & SR_S) { /* 32-bit saturation, overflow noted in MACH bit 0 */
                s64 r = (s64)(s32)s->macl + mul;
                if (r > INT32_MAX)      { s->mach |= 1; s->macl = 0x7FFFFFFFu; }
                else if (r < INT32_MIN) { s->mach |= 1; s->macl = 0x80000000u; }
                else                    s->macl = (u32)r;
            } else {
                u64 mac = (((u64)s->mach << 32) | s->macl) + (u64)mul;
                s->mach = (u32)(mac >> 32); s->macl = (u32)mac;
            }
            return 3;
        }
        return 0;

    case 0x5: /* MOV.L @(disp,Rm),Rn */
        R[n] = mr32(R[m] + (op & 0xF) * 4);
        return 1;

    case 0x6:
        switch (op & 0xF) {
        case 0x0: R[n] = (u32)(s8)mr8(R[m]);   return 1;
        case 0x1: R[n] = (u32)(s16)mr16(R[m]); return 1;
        case 0x2: R[n] = mr32(R[m]);           return 1;
        case 0x3: R[n] = R[m];                 return 1;
        case 0x4: { u32 v = (u32)(s8)mr8(R[m]);   if (n != m) R[m] += 1; R[n] = v; return 1; }
        case 0x5: { u32 v = (u32)(s16)mr16(R[m]); if (n != m) R[m] += 2; R[n] = v; return 1; }
        case 0x6: { u32 v = mr32(R[m]);           if (n != m) R[m] += 4; R[n] = v; return 1; }
        case 0x7: R[n] = ~R[m]; return 1;
        case 0x8: R[n] = (R[m] & 0xFFFF0000u) | ((R[m] & 0xFF) << 8) | ((R[m] >> 8) & 0xFF); return 1; /* SWAP.B */
        case 0x9: R[n] = (R[m] << 16) | (R[m] >> 16); return 1;                                        /* SWAP.W */
        case 0xA: { /* NEGC */
            u32 tmp = 0 - R[m];
            u32 r = tmp - t;
            set_t(s, 0 < tmp || tmp < r);
            R[n] = r;
            return 1;
        }
        case 0xB: R[n] = 0 - R[m]; return 1;
        case 0xC: R[n] = R[m] & 0xFF;   return 1;
        case 0xD: R[n] = R[m] & 0xFFFF; return 1;
        case 0xE: R[n] = (u32)(s8)R[m];  return 1;
        case 0xF: R[n] = (u32)(s16)R[m]; return 1;
        }
        return 0;

    case 0x7: /* ADD #imm,Rn */
        R[n] += (u32)(s8)op;
        return 1;

    case 0x8: {
        s32 disp = (s8)op;
        switch (n) {
        case 0x0: mw8(R[m] + (op & 0xF), R[0]);      return 1;
        case 0x1: mw16(R[m] + (op & 0xF) * 2, R[0]); return 1;
        case 0x4: R[0] = (u32)(s8)mr8(R[m] + (op & 0xF));        return 1;
        case 0x5: R[0] = (u32)(s16)mr16(R[m] + (op & 0xF) * 2);  return 1;
        case 0x8: set_t(s, R[0] == (u32)disp); return 1; /* CMP/EQ #imm,R0 */
        case 0x9: /* BT */
            if (t) { s->pc = s->pc + 2 + (u32)(disp * 2); return 3; }
            return 1;
        case 0xB: /* BF */
            if (!t) { s->pc = s->pc + 2 + (u32)(disp * 2); return 3; }
            return 1;
        case 0xD: /* BT/S */
            if (t) return 2 + delay_branch(s, s->pc + 2 + (u32)(disp * 2));
            return 1;
        case 0xF: /* BF/S */
            if (!t) return 2 + delay_branch(s, s->pc + 2 + (u32)(disp * 2));
            return 1;
        }
        return 0;
    }

    case 0x9: /* MOV.W @(disp,PC),Rn */
        R[n] = (u32)(s16)mr16(s->pc + 2 + (op & 0xFF) * 2);
        return 1;

    case 0xA: case 0xB: { /* BRA, BSR */
        s32 disp = (s32)((op & 0xFFF) ^ 0x800) - 0x800;
        u32 target = s->pc + 2 + (u32)(disp * 2);
        if ((op >> 12) == 0xB)
            s->pr = s->pc + 2;
        return 2 + delay_branch(s, target);
    }

    case 0xC: {
        u32 imm = op & 0xFF;
        switch (n) {
        case 0x0: mw8(s->gbr + imm, R[0]);      return 1;
        case 0x1: mw16(s->gbr + imm * 2, R[0]); return 1;
        case 0x2: mw32(s->gbr + imm * 4, R[0]); return 1;
        case 0x3: exception(s, imm, s->pc);     return 8; /* TRAPA */
        case 0x4: R[0] = (u32)(s8)mr8(s->gbr + imm);        return 1;
        case 0x5: R[0] = (u32)(s16)mr16(s->gbr + imm * 2);  return 1;
        case 0x6: R[0] = mr32(s->gbr + imm * 4);            return 1;
        case 0x7: R[0] = ((s->pc + 2) & ~3u) + imm * 4;     return 1; /* MOVA */
        case 0x8: set_t(s, (R[0] & imm) == 0); return 1;
        case 0x9: R[0] &= imm; return 1;
        case 0xA: R[0] ^= imm; return 1;
        case 0xB: R[0] |= imm; return 1;
        case 0xC: set_t(s, (mr8(s->gbr + R[0]) & imm) == 0); return 3;
        case 0xD: { u32 a = s->gbr + R[0]; mw8(a, mr8(a) & imm); return 3; }
        case 0xE: { u32 a = s->gbr + R[0]; mw8(a, mr8(a) ^ imm); return 3; }
        case 0xF: { u32 a = s->gbr + R[0]; mw8(a, mr8(a) | imm); return 3; }
        }
        return 0;
    }

    case 0xD: /* MOV.L @(disp,PC),Rn */
        R[n] = mr32(((s->pc + 2) & ~3u) + (op & 0xFF) * 4);
        return 1;

    case 0xE: /* MOV #imm,Rn */
        R[n] = (u32)(s8)op;
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * Public interface
 * ---------------------------------------------------------------------- */

void sh2_init(sh2_t *s, const sh2_bus_t *bus, bool is_slave)
{
    memset(s, 0, sizeof(*s));
    s->bus = *bus;
    s->is_slave = is_slave;
    cache_mode(s);
}

void sh2_reset(sh2_t *s)
{
    memset(s->r, 0, sizeof(s->r));
    memset(s->io, 0, sizeof(s->io));
    s->gbr = s->vbr = s->mach = s->macl = s->pr = 0;
    s->sr = 0xF0;
    s->sleeping = false;
    s->nmi_pending = false;
    s->int_block_pc = 1;
    s->bus_hold = 0;
    s->bus_free_at = 0;
    /* a wait loop found before the reset is not being waited in any more:
     * left as it was, the CPU would keep skipping turns of a loop it has
     * left, and not run at all until what that loop read changed */
    memset(&s->idle, 0, sizeof s->idle);
    s->idle.countdown = -1;
    s->irl_level = s->irl_vector = 0;
    s->dvsr = s->dvdnt = s->dvcr = s->vcrdiv = s->dvdnth = s->dvdntl = 0;
    s->divu_done = 0;
    s->dmac_end[0] = s->dmac_end[1] = 0;
    s->dmac_next = ~0ull;
    s->irq_stale = true;
    s->io[IO_BRR] = s->io[IO_TDR] = 0xFF;
    s->io[IO_SSR] = SSR_TDRE | SSR_TEND;
    s->io[IO_BCR1 + 2] = (u8)(0x03 | (s->is_slave ? 0x80 : 0));
    s->io[IO_BCR1 + 3] = 0xF0;
    frt_reset(s);
    wdt_reset(s);
    memset(s->cache_tag, 0, sizeof s->cache_tag);
    memset(s->cache_lru, 0, sizeof s->cache_lru);
    cache_mode(s); /* CCR = 0: off */

    s->pc = mr32(0);
    s->r[15] = mr32(4);
}

#include "sh2_x64.h"

/* Which general registers an instruction reads and writes, for the few
 * instructions a wait loop is made of. False for anything else. */
static bool idle_op_regs(u16 op, u32 *reads, u32 *writes)
{
    u32 n = 1u << ((op >> 8) & 15), m = 1u << ((op >> 4) & 15);

    *reads = *writes = 0;
    switch (op >> 12) {
    case 0x0: return op == 0x0009;                               /* NOP */
    case 0x2: if ((op & 15) != 8) return false;                  /* TST Rm,Rn */
              *reads = m | n; return true;
    case 0x3: switch (op & 15) {                                 /* CMP/xx Rm,Rn */
              case 0: case 2: case 3: case 6: case 7: *reads = m | n; return true;
              default: return false;
              }
    case 0x4: if ((op & 0xFF) == 0x10) { *reads = *writes = n; return true; }  /* DT */
              if ((op & 0xFF) != 0x11 && (op & 0xFF) != 0x15) return false;   /* CMP/PZ, CMP/PL */
              *reads = n; return true;
    case 0x5: *reads = m; *writes = n; return true;              /* MOV.L @(disp,Rm),Rn */
    case 0x6: switch (op & 15) {                                 /* MOV @Rm,Rn, MOV, EXTU, EXTS */
              case 0: case 1: case 2: case 3: case 12: case 13: case 14: case 15:
                  *reads = m; *writes = n; return true;
              default: return false;
              }
    case 0x7: *reads = *writes = n; return true;                 /* ADD #imm,Rn */
    case 0x8: switch ((op >> 8) & 15) {
              case 4: case 5: *reads = m; *writes = 1; return true;  /* MOV.B/W @(disp,Rm),R0 */
              case 8: *reads = 1; return true;                       /* CMP/EQ #imm,R0 */
              case 9: case 11: case 13: case 15: return true;        /* BT, BF, BT/S, BF/S */
              default: return false;
              }
    case 0x9: case 0xD: case 0xE: *writes = n; return true;      /* MOV @(disp,PC),Rn, MOV #imm,Rn */
    case 0xA: return true;                                       /* BRA */
    case 0xC: switch ((op >> 8) & 15) {
              case 4: case 5: case 6: *writes = 1; return true;      /* MOV @(disp,GBR),R0 */
              case 8: *reads = 1; return true;                       /* TST #imm,R0 */
              case 9: case 11: *reads = *writes = 1; return true;    /* AND, OR #imm,R0 */
              default: return false;
              }
    default:  return false;
    }
}

/* A turn changed some registers. That is still a wait loop when each of
 * them is only ever touched by ADD #imm on itself: a turn counter that
 * nothing in the loop looks at. One register may instead be counted down
 * by DT, as in a delay loop: that one decides when the loop ends, so the
 * skipping stops short of it. */
static bool idle_counting(sh2_t *s)
{
    u32 changed = 0;

    if (s->idle.nops > 8 || memcmp(&s->idle.regs[16], &s->sr, 6 * sizeof(u32)))
        return false; /* SR, GBR, VBR, MACH, MACL and PR must be as they were */
    for (int i = 0; i < 16; i++) {
        s->idle.step[i] = s->r[i] - s->idle.regs[i];
        if (s->idle.step[i])
            changed |= 1u << i;
    }
    if (changed & 0x8000)
        return false; /* not the stack pointer */
    s->idle.countdown = -1;
    for (int i = 0; i < s->idle.nops; i++) {
        u16 op = s->idle.op[i];
        u32 reads, writes;
        if (!idle_op_regs(op, &reads, &writes))
            return false;
        if ((op & 0xF0FF) == 0x4010) { /* DT: one per loop, one step down per turn */
            int n = (op >> 8) & 15;
            if (s->idle.countdown >= 0 || s->idle.step[n] != 0xFFFFFFFFu)
                return false;
            s->idle.countdown = n;
        } else if (((reads | writes) & changed) && (op >> 12) != 7) {
            return false;
        }
    }
    return true;
}

/* The CPU has just jumped a short way back: the top of a loop. If the turn
 * that ended here was being watched, did nothing but read, and left every
 * register as it found it (or only counted), the loop is waiting.
 * Otherwise start watching the turn that begins now. */
static void idle_edge(sh2_t *s)
{
    bool again = s->idle.pc == s->pc; /* the turn that ends here began at this top too */

    if (s->idle.tracking && again) {
        bool same = !memcmp(s->idle.regs, s->r, sizeof s->idle.regs);
        if (same || idle_counting(s)) {
            s->idle.counting = !same;
            s->idle.cycles = (int)(s->cycles - s->idle.start);
            s->idle.at_top = s->idle.cycles > 0;
            s->idle.tracking = false;
            if (s->jit)
                s->jit->loops[(s->pc >> 1) & (JIT_LOOPS - 1)].tries = 0;
            return;
        }
    }
    if (s->jit) {
        /* A watched turn is interpreted. A loop that went round a few
         * times without turning out to be waiting is left alone from then
         * on, so that it runs translated. */
        u32 i = (s->pc >> 1) & (JIT_LOOPS - 1);
        if (s->jit->loops[i].pc != s->pc) {
            s->jit->loops[i].pc = s->pc;
            s->jit->loops[i].tries = 0;
        }
        if (s->jit->loops[i].tries >= JIT_LOOP_TRIES) {
            s->idle.tracking = false;
            return;
        }
        s->jit->loops[i].tries++;
    }
    s->idle.nops = 0;
    s->idle.pc = s->pc;
    memcpy(s->idle.regs, s->r, sizeof s->idle.regs);
    s->idle.nreads = 0;
    s->idle.start = s->cycles;
    s->idle.tracking = true;
}

int sh2_idle_check(sh2_t *s)
{
    if (!s->sleeping && !s->idle.at_top)
        return 0;
    if (s->nmi_pending || interrupt_wanted(s))
        return 0;
    if (s->sleeping)
        return 1;
    for (int i = 0; i < s->idle.nreads; i++) {
        u32 addr = s->idle.addr[i], v;
        if (addr == FTCSR_ADDR)
            v = s->io[IO_FTCSR];
        else
            v = addr < 0x20000000u ? cache_peek(s, addr, s->idle.size[i])
                                   : be_read(s->bus.rpage[(addr >> 19) & 0xFF] + (addr & 0x7FFFF), s->idle.size[i]);
        if (v != s->idle.value[i]) {
            s->idle.at_top = false;
            return 0;
        }
    }
    return s->idle.cycles;
}

unsigned sh2_idle_limit(const sh2_t *s)
{
    /* a loop waiting for a DMAC transfer to end is not skipped past it */
    if (s->dmac_next != ~0ull) {
        u64 left = s->dmac_next > s->cycles ? s->dmac_next - s->cycles : 0;
        unsigned turn = s->sleeping ? 1u : (unsigned)s->idle.cycles;
        u64 turns = turn ? left / turn + 1 : 1;
        unsigned lim = turns < 0xFFFFFFFFull ? (unsigned)turns : 0xFFFFFFFFu;
        if (!s->sleeping && s->idle.counting && s->idle.countdown >= 0) {
            u32 r = s->r[s->idle.countdown];
            u32 c = r > 1 ? r - 1 : 0;
            return c < lim ? c : lim;
        }
        return lim;
    }
    if (s->sleeping || !s->idle.counting || s->idle.countdown < 0)
        return 0xFFFFFFFFu;
    u32 left = s->r[s->idle.countdown];
    return left > 1 ? left - 1 : 0;
}

void sh2_idle_skip(sh2_t *s, unsigned turns)
{
    unsigned cyc = turns * (unsigned)(s->sleeping ? 1 : s->idle.cycles);

    if (!s->sleeping && s->idle.counting)
        for (int i = 0; i < 15; i++)
            s->r[i] += s->idle.step[i] * turns;
    frt_tick(s, cyc);
    wdt_tick(s, cyc);
    s->cycles += cyc;
    dmac_tick(s);
}

static inline int step(sh2_t *s)
{
    if (s->bus_hold) {
        /* the bus is the SCU's: nothing is fetched, nothing is taken in,
         * time goes by in short steps so that the devices keep up */
        int cyc = s->bus_hold < 32 ? (int)s->bus_hold : 32;
        s->bus_hold -= (u32)cyc;
        frt_tick(s, (unsigned)cyc);
        wdt_tick(s, (unsigned)cyc);
        s->cycles += (u64)cyc;
        dmac_tick(s);
        return cyc;
    }
    s->bus_touched = false;
    bool blocked = s->pc == s->int_block_pc;
    s->int_block_pc = 1;
    int cyc = blocked ? 0 : check_interrupts(s);
    u32 before = s->pc;

    s->idle.at_top = false;
    if (cyc == 0) {
        if (s->sleeping) {
            cyc = 1;
        } else {
            u16 op = (u16)fetch16(s, s->pc);
            if (s->idle.tracking)
                idle_op(s, op);
            s->pc += 2;
            cyc = exec(s, op);
            if (is_int_block_op(op))
                s->int_block_pc = s->pc;
            if (cyc == 0) { /* general illegal instruction */
                s->illegal++;
                s->illegal_pc = s->pc - 2;
                exception(s, 4, s->pc - 2);
                cyc = 8;
            }
        }
    }
    cyc += (int)s->fill_stall;
    s->fill_stall = 0;
    frt_tick(s, (unsigned)cyc);
    wdt_tick(s, (unsigned)cyc);
    s->cycles += (u64)cyc;
    dmac_tick(s);
    s->executed++;
    /* An SCU transfer holds the bus: what runs from the cache goes on,
     * the first access past it waits for the rest of the transfer. The
     * access is made here and the wait taken after it, in short steps.
     * Waiting for one burst at a time instead, every access of an
     * interrupt handler paid it while the handler had the CPU mask open
     * and the SCU's not yet set, and other interrupts came in there. */
    if (s->bus_touched && s->cycles < s->bus_free_at) {
        s->bus_hold = (u32)(s->bus_free_at - s->cycles);
        s->bus_free_at = 0;
    }
    if (s->pc < before && before - s->pc <= 64)
        idle_edge(s);
    return cyc;
}

int sh2_step(sh2_t *s)
{
    return step(s);
}

/* One go of translated code, or one interpreted instruction where there
 * is none or where the interpreter has to look at what happens. */
static inline void jit_go(sh2_t *s)
{
    const jit_block_t *b;

    if (s->bus_hold || s->cycles < s->bus_free_at || s->idle.tracking || s->sleeping || s->nmi_pending || interrupt_wanted(s) ||
        !(b = jit_block(s))) {
        step(s);
        return;
    }
    s->int_block_pc = 1;
    s->idle.at_top = false;
    s->jit_from = 0;
    s->jit_link = 0;
    s->jit_left = s->jit_start = jit_budget(s);
    ((void (*)(sh2_t *))(uintptr_t)(s->jit->xbase + b->code))(s);
    jit_commit(s);
    if (s->jit_from && s->pc < s->jit_from && s->jit_from - s->pc <= 64)
        idle_edge(s);
    if (s->jit_link) {
        /* the block ended at a jump with nowhere to go yet: the block for
         * where the CPU is now is where it goes from now on */
        sh2_jit_t *j = s->jit;
        u32 site = s->jit_link, flushes = j->flushes;
        const jit_block_t *next = jit_block(s);

        if (next && flushes == j->flushes) {
            u32 rel = next->code + JIT_LINK_ENTRY - (site + 4);
            memcpy(j->wbase + site, &rel, 4);
        }
    }
}

int sh2_run(sh2_t *s, int budget)
{
    u64 start = s->cycles;

    s->run_until = start + (u64)(budget > 0 ? budget : 1);
    if (s->jit) {
        do
            jit_go(s);
        while (s->cycles < s->run_until && !s->sleeping && !s->idle.at_top);
    } else {
        do
            step(s);
        while (s->cycles < s->run_until && !s->sleeping && !s->idle.at_top);
    }
    return (int)(s->cycles - start);
}
