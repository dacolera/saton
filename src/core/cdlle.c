#include <stdlib.h>
#include <string.h>
#include "cdlle.h"
#include "saturn.h"

/* SH-1 cycles at 20 MHz */
#define US(x)           ((u64)(x) * 20)
#define PERIOD_1X       US(13333)   /* a status packet per sector, 75 a second */
#define PERIOD_STOPPED  US(16667)
#define POWER_ON        US(870000)  /* drive power up to its first packet */
#define SYNC_TO_REQ     US(26)
#define BYTE_GAP        US(26)
#define BYTE_TIMEOUT    US(2000)
#define SEEK_PERIODS    9
#define DATA_DELAY      US(100)     /* sync and header ahead of the data */

/* the 320 dot clock and the SH-1's: drive cycles are counted in the first */
#define MASTER_HZ       26846591u
#define SH1_HZ          20000000u

enum { PH_WAIT, PH_SYNC, PH_BYTE, PH_GAP };

enum {
    DS_TOC = 0x04, DS_STOP = 0x12, DS_SEEK = 0x22, DS_AUDIO = 0x34, DS_DATA = 0x36,
    DS_IDLE = 0x46, DS_RING = 0xB6, DS_NODISC = 0x83,
};

/* ------------------------------------------------------------------------
 * Lines between the chips
 * ---------------------------------------------------------------------- */

static void update_pins(cdlle_t *c)
{
    const cdlle_drive_t *d = &c->drive;
    bool irq6 = (c->cdirql & 1) != 0;
    bool irq7 = (c->cdirqu & c->cdmsku & 0x70) != 0;
    /* port B: PB2 COMSYNC#, PB3 COMREQ#, PB10 TEST# high, PB14 and PB15 the
     * YGR's interrupt lines; all active low */
    u16 pb = 0x0400;
    if (!d->comsync) pb |= 0x0004;
    if (!d->comreq)  pb |= 0x0008;
    if (!irq6)       pb |= 0x4000;
    if (!irq7)       pb |= 0x8000;
    sh1_set_pins(&c->sh1, 1, pb);
    sh1_set_irq(&c->sh1, 6, irq6);
    sh1_set_irq(&c->sh1, 7, irq7);
}

static void update_host_irq(cdlle_t *c)
{
    if (c->hirq & c->hirq_mask)
        scu_raise(c->sat, 16);
}

/* DREQ1: the FIFO can move a word on the SH-1 side */
static void update_dreq1(cdlle_t *c)
{
    bool te = (c->trctl & 4) != 0, dir = (c->trctl & 1) != 0;
    bool req = te && (dir ? c->fifo_n > 0 : c->fifo_n < CDLLE_FIFO);
    sh1_dreq(&c->sh1, 1, req);
}

static void update_dreq0(cdlle_t *c)
{
    sh1_dreq(&c->sh1, 0, c->sector_pos < c->sector_len);
}

static void fifo_push(cdlle_t *c, u16 v)
{
    if (c->fifo_n == CDLLE_FIFO)
        return;
    c->fifo[(c->fifo_r + c->fifo_n++) % CDLLE_FIFO] = v;
}

static u16 fifo_pop(cdlle_t *c)
{
    if (!c->fifo_n)
        return c->fifo[(c->fifo_r + CDLLE_FIFO - 1) % CDLLE_FIFO];
    u16 v = c->fifo[c->fifo_r];
    c->fifo_r = (c->fifo_r + 1) % CDLLE_FIFO;
    c->fifo_n--;
    return v;
}

/* ------------------------------------------------------------------------
 * The board as the SH-1 sees it
 * ---------------------------------------------------------------------- */

static u16 ygr_read(cdlle_t *c, unsigned off)
{
    switch (off & 0x1E) {
    case 0x00: {
        u16 v = fifo_pop(c);
        update_dreq1(c);
        return v;
    }
    case 0x02: return c->trctl;
    case 0x04: return c->cdirql;
    case 0x06: return c->cdirqu;
    case 0x08: return c->cdmskl;
    case 0x0A: return c->cdmsku;
    case 0x0C: return c->reg0c;
    case 0x0E: return c->reg0e;
    case 0x10: case 0x12: case 0x14: case 0x16: return c->cr[((off & 0x1E) - 0x10) >> 1];
    case 0x18: return c->reg18;
    case 0x1A: return c->reg1a;
    case 0x1C: return c->reg1c;
    default:   return c->hirq;
    }
}

static void ygr_write(cdlle_t *c, unsigned off, u16 v)
{
    switch (off & 0x1E) {
    case 0x00:
        fifo_push(c, v);
        update_dreq1(c);
        return;
    case 0x02:
        c->trctl = v & 0xF;
        c->byte_left = false;
        if (v & 2) {
            c->fifo_n = 0;
            c->fifo_r = 0;
        }
        update_dreq1(c);
        return;
    case 0x04: c->cdirql = v & 3; break;
    case 0x06: c->cdirqu &= v; break;
    case 0x08: c->cdmskl = v & 3; break;
    case 0x0A: c->cdmsku = v & 0x70; break;
    case 0x0C: c->reg0c = v & 3; break;
    case 0x0E: c->reg0e = v; break;
    case 0x10: case 0x12: case 0x14: case 0x16:
        c->rr[((off & 0x1E) - 0x10) >> 1] = v;
        return;
    case 0x18: c->reg18 = v & 0x3F; break;
    case 0x1A:
        c->reg1a = v & 0xD7;
        update_dreq0(c);
        break;
    case 0x1C: break;
    case 0x1E:
        c->hirq |= v & 0x3FFF;
        update_host_irq(c);
        return;
    }
    update_pins(c);
}

static u32 board_read(void *ctx, u32 addr, unsigned size)
{
    cdlle_t *c = ctx;
    switch ((addr >> 24) & 7) {
    case 1: {                                   /* sector buffer DRAM */
        u32 v = 0;
        for (unsigned i = 0; i < size; i++)
            v = (v << 8) | c->dram[(addr + i) & 0x7FFFF];
        return v;
    }
    case 2: case 3: case 4:
        if ((addr & 0xF00000) == 0x100000)      /* MPEG card: not there */
            return 0;
        if (size == 4)
            return (u32)ygr_read(c, addr & 0x1F) << 16 | ygr_read(c, (addr + 2) & 0x1F);
        if (size == 1) {
            u16 v = ygr_read(c, addr & 0x1E);
            return addr & 1 ? (u8)v : (u8)(v >> 8);
        }
        return ygr_read(c, addr & 0x1F);
    default:
        return 0;
    }
}

static void board_write(void *ctx, u32 addr, u32 v, unsigned size)
{
    cdlle_t *c = ctx;
    switch ((addr >> 24) & 7) {
    case 1:
        for (unsigned i = size; i-- > 0; v >>= 8)
            c->dram[(addr + i) & 0x7FFFF] = (u8)v;
        return;
    case 2: case 3: case 4:
        if ((addr & 0xF00000) == 0x100000)
            return;
        if (size == 4) {
            ygr_write(c, addr & 0x1F, (u16)(v >> 16));
            ygr_write(c, (addr + 2) & 0x1F, (u16)v);
        } else {
            ygr_write(c, addr & 0x1F, (u16)v);
        }
        return;
    default:
        return;
    }
}

static u32 board_dack_read(void *ctx, unsigned ch, unsigned size)
{
    cdlle_t *c = ctx;
    (void)size;
    if (ch == 0) {
        u16 v = c->sector_pos < c->sector_len ? c->sector[c->sector_pos++] : 0;
        if (c->sector_pos >= c->sector_len)
            sh1_dreq(&c->sh1, 0, false);
        return v;
    }
    u16 v = fifo_pop(c);
    update_dreq1(c);
    return v;
}

static void board_dack_write(void *ctx, unsigned ch, u32 v, unsigned size)
{
    cdlle_t *c = ctx;
    (void)size;
    if (ch == 1) {
        fifo_push(c, (u16)v);
        update_dreq1(c);
    }
}

/* ------------------------------------------------------------------------
 * The drive
 * ---------------------------------------------------------------------- */

static u8 bcd(unsigned v) { return (u8)((v / 10) << 4 | (v % 10)); }

static int track_at(const disc_t *disc, u32 fad)
{
    int n = disc_track_count(disc), found = -1;
    for (int i = 0; i < n; i++)
        if (fad >= disc_track(disc, i)->fad_begin)
            found = i;
    return found;
}

static void checksum(u8 *p)
{
    u8 sum = 0;
    for (int i = 0; i < 11; i++)
        sum = (u8)(sum + p[i]);
    p[11] = (u8)~sum;
    p[12] = 0;
}

static void msf(u8 *p, u32 fad)
{
    p[0] = bcd(fad / 4500);
    p[1] = bcd((fad / 75) % 60);
    p[2] = bcd(fad % 75);
}

/* bytes 1-10 of a status: the subcode Q of where the head is */
static void position(cdlle_t *c, u8 *p)
{
    disc_t *disc = c->sat->cd.disc;
    u32 fad = c->drive.fad;

    if (fad >= disc_leadout_fad(disc)) {
        p[1] = 0x01; p[2] = 0xAA; p[3] = 0x01;
        p[4] = p[5] = p[6] = 0;
    } else {
        int i = track_at(disc, fad);
        const disc_track_t *t = disc_track(disc, i < 0 ? 0 : i);
        p[1] = t->audio ? 0x01 : 0x41;
        p[2] = bcd((unsigned)t->number);
        p[3] = fad < t->fad ? 0 : 1;
        msf(&p[4], fad < t->fad ? t->fad - fad : fad - t->fad);
    }
    p[7] = 0x04;
    msf(&p[8], fad);
}

/* the lead-in table of contents, one Q entry each */
static int toc_entries(const disc_t *disc)
{
    return disc_track_count(disc) + 3;
}

static void toc_entry(cdlle_t *c, int i, u8 *p)
{
    disc_t *disc = c->sat->cd.disc;
    int n = disc_track_count(disc);
    const disc_track_t *first = disc_track(disc, 0), *last = disc_track(disc, n - 1);
    unsigned frame = (unsigned)(3 * i + c->drive.toc_repeat);

    memset(p + 1, 0, 10);
    p[2] = 0;
    p[4] = 0; p[5] = 0; p[6] = bcd(frame % 75);
    if (i == 0) {
        p[1] = first->audio ? 0x01 : 0x41; p[3] = 0xA0;
        p[8] = bcd((unsigned)first->number); p[9] = 0x00; p[10] = 0x00;
    } else if (i == 1) {
        p[1] = last->audio ? 0x01 : 0x41; p[3] = 0xA1;
        p[8] = bcd((unsigned)last->number);
    } else if (i == 2) {
        p[1] = last->audio ? 0x01 : 0x41; p[3] = 0xA2;
        msf(&p[8], disc_leadout_fad(disc));
    } else {
        const disc_track_t *t = disc_track(disc, i - 3);
        p[1] = t->audio ? 0x01 : 0x41;
        p[3] = bcd((unsigned)t->number);
        msf(&p[8], t->fad);
    }
}

/* the standard CD-ROM scrambler sequence, from byte 12 of a sector on */
static u8 scramble_byte(int i)
{
    static u8 table[2340];
    static bool made;
    if (!made) {
        u16 lfsr = 1;
        for (int n = 0; n < 2340; n++) {
            u8 b = 0;
            for (int k = 0; k < 8; k++) {
                b |= (u8)((lfsr & 1) << k);
                u16 fb = (u16)((lfsr ^ (lfsr >> 1)) & 1);
                lfsr = (u16)((lfsr >> 1) | (fb << 14));
            }
            table[n] = b;
        }
        made = true;
    }
    return table[i];
}

/* a sector of the security ring past the lead-out: mode 2, the subheader
 * 00 00 1C 00 twice, user data alternating A8 and 59 as it reads after
 * descrambling, and the EDC of the first 2064 bytes. It reaches the YGR
 * still scrambled, and the firmware descrambles it in software. */
void cdlle_ring_sector(u32 fad, u8 *raw)
{
    memset(raw, 0, DISC_SECTOR_SIZE);
    memset(&raw[1], 0xFF, 10);
    msf(&raw[12], fad);
    raw[15] = 2;
    raw[18] = raw[22] = 0x1C;
    for (int i = 24; i < DISC_SECTOR_SIZE - 4; i++)
        raw[i] = (u8)((i & 1 ? 0x59 : 0xA8) ^ scramble_byte(i - 12));
    u32 edc = 0;
    for (int i = 0; i < 2064; i++) {
        edc ^= raw[i];
        for (int k = 0; k < 8; k++)
            edc = (edc >> 1) ^ (edc & 1 ? 0xD8018001u : 0);
    }
    for (int i = 0; i < 4; i++)
        raw[DISC_SECTOR_SIZE - 4 + i] = (u8)(edc >> (8 * i));
}

/* a sector as the YGR passes it on: the raw sector without its 12 bytes
 * of sync, in words */
static void deliver_sector(cdlle_t *c, u32 fad)
{
    u8 raw[DISC_SECTOR_SIZE];
    disc_t *disc = c->sat->cd.disc;

    if (fad >= disc_leadout_fad(disc)) {
        /* past the program area: the security ring */
        cdlle_ring_sector(fad, raw);
    } else if (!disc_read_sector(disc, fad, raw)) {
        memset(raw, 0, sizeof raw);
    }
    if (fad < 150) {
        memset(raw, 0, sizeof raw);
        msf(&raw[12], fad);
        raw[15] = 1;
    }
    for (int i = 0; i < 1170; i++)
        c->sector[i] = (u16)(raw[12 + 2 * i] << 8 | raw[13 + 2 * i]);
    c->sector_pos = c->sector_len = 0;
    c->data_pending = true;
    c->data_at = c->sh1.cpu.cycles + DATA_DELAY;
    update_dreq0(c);
    /* sector detected: the header comes first, the data follows */
    c->cdirqu |= 0x10;
    update_pins(c);
}

static void deliver_audio(cdlle_t *c, u32 fad)
{
    u8 raw[DISC_SECTOR_SIZE];
    cdblock_t *cd = &c->sat->cd;

    if (!disc_read_sector(c->sat->cd.disc, fad, raw))
        memset(raw, 0, sizeof raw);
    for (int i = 0; i < DISC_SECTOR_SIZE / 2; i++) {
        if (cd->cdda_len == CD_AUDIO_FIFO * 2) {
            cd->cdda_pos = (cd->cdda_pos + 2) % (CD_AUDIO_FIFO * 2);
            cd->cdda_len -= 2;
        }
        cd->cdda[(cd->cdda_pos + cd->cdda_len++) % (CD_AUDIO_FIFO * 2)] =
            (s16)(raw[2 * i] | raw[2 * i + 1] << 8);
    }
}

static bool audio_at(cdlle_t *c, u32 fad)
{
    disc_t *disc = c->sat->cd.disc;
    if (fad >= disc_leadout_fad(disc))
        return false;
    int i = track_at(disc, fad);
    return i >= 0 && disc_track(disc, i)->audio;
}

/* what the drive does at the start of each status period, and the status
 * it then sends */
static void drive_step(cdlle_t *c)
{
    cdlle_drive_t *d = &c->drive;
    u8 *p = d->status;

    if (!c->sat->cd.disc) {
        d->state = DS_NODISC;
        p[0] = DS_NODISC;
        memset(p + 1, 0xFF, 10);
        checksum(p);
        return;
    }
    switch (d->state) {
    case DS_SEEK:
        if (--d->seek_left <= 0) {
            d->fad = d->target;
            d->state = d->after_seek;
            if (d->state == DS_DATA && audio_at(c, d->fad))
                d->state = DS_AUDIO;
        }
        break;
    case DS_DATA:
    case DS_AUDIO:
        d->state = audio_at(c, d->fad) ? DS_AUDIO : DS_DATA;
        if (d->state == DS_AUDIO)
            deliver_audio(c, d->fad);
        else
            deliver_sector(c, d->fad);
        d->fad++;
        p[0] = d->state;
        position(c, p);   /* built after the head moved on: the sector delivered + 1 */
        checksum(p);
        return;
    case DS_IDLE:
        if (++d->fad > d->target + 5)
            d->fad = d->target;
        break;
    case DS_TOC:
        p[0] = DS_TOC;
        toc_entry(c, d->toc_index, p);
        checksum(p);
        if (++d->toc_repeat == 3) {
            d->toc_repeat = 0;
            if (++d->toc_index == toc_entries(c->sat->cd.disc)) {
                d->state = DS_IDLE;
                d->target = d->fad;
            }
        }
        return;
    case DS_RING:
        if (d->ring_first) {
            u32 f = d->fad + 4;
            d->ring_first = false;
            p[0] = DS_RING; p[1] = 0x44; p[2] = 0xF1;
            p[3] = (u8)(f >> 16); p[4] = (u8)(f >> 8); p[5] = (u8)f;
            p[6] = p[7] = p[8] = p[9] = 0x09;
            p[10] = (u8)(f % 75);
            checksum(p);
            return;
        }
        if (--d->seek_left <= 0) {
            d->state = DS_IDLE;
            d->target = d->fad;
        }
        break;
    default:
        break;
    }
    p[0] = d->state;
    position(c, p);
    checksum(p);
}

static void drive_command(cdlle_t *c)
{
    cdlle_drive_t *d = &c->drive;
    const u8 *m = d->cmd;
    u8 sum = 0;

    for (int i = 0; i < 12; i++)
        sum = (u8)(sum + m[i]);
    if (sum != 0xFF || !c->sat->cd.disc)   /* byte 11 is the inverted sum of 0-10 */
        return;
    u32 fad = (u32)m[1] << 16 | (u32)m[2] << 8 | m[3];
    if (m[0])
        d->speed = m[10] == 1 ? 1 : 2;
    switch (m[0]) {
    case 0x00:
        break;
    case 0x02:
        d->state = DS_RING;
        d->ring_first = true;
        d->fad = fad >= 4 ? fad - 4 : 0;   /* the head lands 4 frames early, as on any seek */
        d->seek_left = SEEK_PERIODS;
        break;
    case 0x03:
        d->state = DS_TOC;
        d->toc_index = d->toc_repeat = 0;
        break;
    case 0x04:
        d->state = DS_STOP;
        break;
    case 0x06:
    case 0x09:
        d->state = DS_SEEK;
        d->after_seek = m[0] == 0x06 ? DS_DATA : DS_IDLE;
        d->target = fad >= 4 ? fad - 4 : 0;
        /* and the way the pickup has to go, in status periods */
        d->seek_left = SEEK_PERIODS
            + (int)(disc_travel_us(d->fad, d->target) / (d->speed == 1 ? 13333u : 6667u));
        break;
    case 0x08:
    default:
        d->state = DS_IDLE;
        d->target = d->fad;
        break;
    }
}

static u64 period(const cdlle_t *c)
{
    const cdlle_drive_t *d = &c->drive;
    if (d->state == DS_STOP || d->state == DS_NODISC)
        return PERIOD_STOPPED;
    if (d->state == DS_AUDIO)
        return PERIOD_1X;
    return d->speed == 2 ? PERIOD_1X / 2 : PERIOD_1X;
}

static void set_lines(cdlle_t *c, bool comsync, bool comreq)
{
    cdlle_drive_t *d = &c->drive;
    bool fell = comreq && !d->comreq, rose = !comreq && d->comreq;
    d->comsync = comsync;
    d->comreq = comreq;
    update_pins(c);
    if (fell || rose)
        sh1_set_tioc(&c->sh1, 3, 1, !comreq);   /* COMREQ# on TIOCB3 */
}

/* a step of the exchange that is due now */
static void drive_event(cdlle_t *c)
{
    cdlle_drive_t *d = &c->drive;
    u64 now = c->sh1.cpu.cycles;

    switch (d->phase) {
    case PH_WAIT:
        d->packet_start = now;
        drive_step(c);
        d->byte = 0;
        set_lines(c, true, false);
        d->phase = PH_SYNC;
        d->at = now + SYNC_TO_REQ;
        break;
    case PH_SYNC:
    case PH_GAP:
        set_lines(c, d->comsync, true);
        d->phase = PH_BYTE;
        d->at = now + BYTE_TIMEOUT;
        break;
    case PH_BYTE:
        /* the firmware never clocked the byte: the exchange is dropped */
        set_lines(c, false, false);
        d->phase = PH_WAIT;
        d->at = d->packet_start + period(c);
        break;
    }
}

static u8 board_sci_shift(void *ctx, unsigned ch, u8 out)
{
    cdlle_t *c = ctx;
    cdlle_drive_t *d = &c->drive;

    if (ch != 0 || d->phase != PH_BYTE)
        return 0xFF;
    u8 in = d->status[d->byte];
    d->cmd[d->byte] = out;
    if (++d->byte == 13) {
        set_lines(c, false, false);
        drive_command(c);
        d->phase = PH_WAIT;
        d->at = d->packet_start + period(c);
    } else {
        set_lines(c, false, false);
        d->phase = PH_GAP;
        d->at = c->sh1.cpu.cycles + BYTE_GAP;
    }
    return in;
}

/* ------------------------------------------------------------------------
 * Running
 * ---------------------------------------------------------------------- */

static void run(cdlle_t *c, s64 cycles)
{
    while (cycles > 0) {
        u64 now = c->sh1.cpu.cycles;
        if (now >= c->drive.at) {
            drive_event(c);
            continue;
        }
        if (c->data_pending && now >= c->data_at) {
            c->data_pending = false;
            c->sector_pos = 0;
            c->sector_len = 1170;
            update_dreq0(c);
            continue;
        }
        u64 next = c->drive.at;
        if (c->data_pending && c->data_at < next)
            next = c->data_at;
        u64 slice = next - now;
        if ((s64)slice > cycles)
            slice = (u64)cycles;
        int done = sh1_run(&c->sh1, (int)slice);
        cycles -= done;
    }
}

void cdlle_tick(cdlle_t *c, int drive_cycles)
{
    u64 n = (u64)drive_cycles * SH1_HZ + c->frac;
    c->owed += (s64)(n / MASTER_HZ);
    c->frac = n % MASTER_HZ;
    if (c->owed > 0) {
        s64 before = (s64)c->sh1.cpu.cycles;
        run(c, c->owed);
        c->owed -= (s64)c->sh1.cpu.cycles - before;
    }
}

/* Runs the SH-1 ahead of the console; the next tick pays the time back. */
static void lend(cdlle_t *c, s64 cycles)
{
    s64 before = (s64)c->sh1.cpu.cycles;
    run(c, cycles);
    c->owed -= (s64)c->sh1.cpu.cycles - before;
}

/* The DMAC feeds the data FIFO by cycle stealing: the SH-1 keeps running
 * from its own ROM between the words the host takes. A host that empties
 * the FIFO in one burst would otherwise see a whole sector go through
 * while the SH-1 stood still, and the firmware, which starts the next
 * sector's transfer from the transfer end interrupt and takes some
 * instructions to leave it, would be interrupted again by its own end. */
#define HOST_WORD 2   /* SH-1 cycles the CPU gets for each word read */

/* the host waits on an empty FIFO: the SH-1 runs ahead until it fills it */
static void catch_up(cdlle_t *c)
{
    for (int i = 0; i < 64 && !c->fifo_n && (c->trctl & 4) && !(c->trctl & 1); i++)
        lend(c, 200);
}

/* ------------------------------------------------------------------------
 * The host side of the YGR (0x25890000, every 64 bytes in 0x25800000-0x258FFFFF)
 * ---------------------------------------------------------------------- */

static u16 host_read16(cdlle_t *c, unsigned off)
{
    switch (off & 0x3C) {
    case 0x00:
        if (c->trctl & 1)
            return 0;
        if (!c->fifo_n)
            catch_up(c);
        {
            u16 v = fifo_pop(c);
            update_dreq1(c);
            lend(c, HOST_WORD);
            return v;
        }
    case 0x08: return c->hirq;
    case 0x0C: return c->hirq_mask;
    case 0x18: return c->rr[0];
    case 0x1C: return c->rr[1];
    case 0x20: return c->rr[2];
    case 0x24:
        c->cdirql |= 2;
        update_pins(c);
        return c->rr[3];
    default:   return 0;
    }
}

static void host_write16(cdlle_t *c, unsigned off, u16 v)
{
    switch (off & 0x3C) {
    case 0x00:
        if (c->trctl & 1) {
            fifo_push(c, v);
            update_dreq1(c);
        }
        return;
    case 0x08:
        c->hirq &= v;
        update_host_irq(c);
        return;
    case 0x0C:
        c->hirq_mask = v;
        update_host_irq(c);
        return;
    case 0x18: c->cr[0] = v; return;
    case 0x1C: c->cr[1] = v; return;
    case 0x20: c->cr[2] = v; return;
    case 0x24:
        c->cr[3] = v;
        c->cdirql |= 1;
        update_pins(c);
        return;
    default:
        return;
    }
}

u32 cdlle_host_read(cdlle_t *c, u32 addr, unsigned size)
{
    unsigned off = addr & 0x3F;
    if (size == 4) {
        if ((off & 0x3C) == 0 && !(addr & 0x80000)) {
            u32 hi = host_read16(c, 0);
            return hi << 16 | host_read16(c, 0);
        }
        u16 v = host_read16(c, off);
        return (u32)v << 16 | v;
    }
    if (size == 1 && (off & 0x3C) == 0 && !(c->trctl & 1)) {
        /* bytes from the data port come one at a time out of each word */
        if (c->byte_left) {
            c->byte_left = false;
            return (u8)c->byte_word;
        }
        c->byte_word = host_read16(c, 0);
        c->byte_left = true;
        return (u8)(c->byte_word >> 8);
    }
    u16 v = host_read16(c, off & ~1u);
    return size == 1 ? (off & 1 ? (u8)v : (u8)(v >> 8)) : v;
}

void cdlle_host_write(cdlle_t *c, u32 addr, u32 value, unsigned size)
{
    unsigned off = addr & 0x3F;
    if (size == 4) {
        host_write16(c, off, (u16)(value >> 16));
        host_write16(c, off + 2, (u16)value);
        return;
    }
    host_write16(c, off & ~1u, (u16)value);
}

/* ------------------------------------------------------------------------ */

size_t cdlle_state_size(void)
{
    return sizeof(cdlle_t);
}

void cdlle_state_save(const cdlle_t *c, void *out)
{
    memcpy(out, c, sizeof *c);
}

bool cdlle_state_load(cdlle_t *c, const void *in)
{
    const cdlle_t *s = in;
    if (memcmp(s->sh1.rom, c->sh1.rom, sizeof c->sh1.rom))
        return false;
    saturn_t *sat = c->sat;
    sh1_board_t board = c->sh1.board;
    sh2_bus_t bus = c->sh1.cpu.bus;
    sh2_jit_t *jit = c->sh1.cpu.jit;
    memcpy(c, s, sizeof *c);
    c->sat = sat;
    c->sh1.board = board;
    c->sh1.cpu.bus = bus;   /* its pages point into this board's ROM and RAM */
    c->sh1.cpu.jit = jit;
    c->sh1.idle_pc = 1;     /* nothing looked at yet */
    return true;
}

cdlle_t *cdlle_create(saturn_t *sat, const u8 *rom)
{
    cdlle_t *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    sh1_board_t board = {
        .ctx = c,
        .read = board_read,
        .write = board_write,
        .dack_read = board_dack_read,
        .dack_write = board_dack_write,
        .sci_shift = board_sci_shift,
    };
    c->sat = sat;
    sh1_init(&c->sh1, &board, rom);
    cdlle_reset(c);
    return c;
}

void cdlle_destroy(cdlle_t *c)
{
    free(c);
}

void cdlle_reset(cdlle_t *c)
{
    c->trctl = c->cdirql = c->cdirqu = c->cdmskl = c->cdmsku = 0;
    c->reg0c = c->reg0e = c->reg18 = c->reg1a = c->reg1c = 0;
    memset(c->cr, 0, sizeof c->cr);
    memset(c->rr, 0, sizeof c->rr);
    c->hirq = c->hirq_mask = 0;
    c->fifo_n = c->fifo_r = 0;
    c->sector_pos = c->sector_len = 0;
    c->data_pending = c->byte_left = false;
    c->owed = 0;
    c->frac = 0;
    sh1_reset(&c->sh1);
    memset(&c->drive, 0, sizeof c->drive);
    c->drive.state = DS_IDLE;
    c->drive.fad = c->drive.target = 150;
    c->drive.speed = 2;
    c->drive.phase = PH_WAIT;
    c->drive.at = c->sh1.cpu.cycles + POWER_ON;
    update_pins(c);
}
