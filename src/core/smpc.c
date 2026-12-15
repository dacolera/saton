/* SMPC: system manager and peripheral control (power, clock, RTC, pads). */
#include "saturn.h"
#include "hal.h"

#include <string.h>

enum {
    CMD_MSHON = 0x00, CMD_SSHON = 0x02, CMD_SSHOFF = 0x03, CMD_SNDON = 0x06,
    CMD_SNDOFF = 0x07, CMD_CDON = 0x08, CMD_CDOFF = 0x09, CMD_SYSRES = 0x0D,
    CMD_CKCHG352 = 0x0E, CMD_CKCHG320 = 0x0F, CMD_INTBACK = 0x10,
    CMD_SETTIME = 0x16, CMD_SETSMEM = 0x17, CMD_NMIREQ = 0x18,
    CMD_RESENAB = 0x19, CMD_RESDISA = 0x1A
};

/* How long a command takes, in master CPU cycles. The manual gives only
 * minimums: 30 us for most commands, 40 for CDON, CDOFF and SETSMEM, 70
 * for SETTIME. The console is slower than that: with 35 us Pachi-Slot
 * Hisshou-hou 4, Hissatsu!, Gekka no Kishi and Popoitto Hebereke stop at
 * boot, waiting on a command that ends before they look; 50 us lets
 * them all through. */
#define DELAY_DEFAULT 1432 /* 50 us */
#define DELAY_INTBACK 2500
#define SETTLE_AFTER_VBLANK_IN 8580 /* 300 us */

static u8 bcd(int v)
{
    return (u8)(((v / 10) << 4) | (v % 10));
}

static void intback_status(saturn_t *sat)
{
    smpc_t *s = &sat->smpc;
    hal_date_t now;
    hal_date_now(&now);

    memset(s->oreg, 0, sizeof s->oreg);
    s->oreg[0] = (u8)(0x80 | (s->resd ? 0x40 : 0)); /* clock is set */
    s->oreg[1] = bcd(now.year / 100);
    s->oreg[2] = bcd(now.year % 100);
    s->oreg[3] = (u8)((now.weekday << 4) | now.month);
    s->oreg[4] = bcd(now.day);
    s->oreg[5] = bcd(now.hour);
    s->oreg[6] = bcd(now.minute);
    s->oreg[7] = bcd(now.second);
    s->oreg[8] = 0; /* cartridge code */
    s->oreg[9] = s->region;
    s->oreg[10] = (u8)(0x34 | (s->dotsel ? 0x40 : 0) | (s->mshnmi ? 0x08 : 0) |
                       (s->sysres ? 0x02 : 0) | (s->sndres ? 0x01 : 0));
    s->oreg[11] = (u8)(s->cdres ? 0x40 : 0);
    memcpy(&s->oreg[12], s->smem, 4);
}

/* The Saturn keyboard (ST-TECH-45): ID 34, then four bytes. The first two
 * are the pad buttons, on keys of their own, and the type, 000 for the
 * keyboard; the third has the lock flags, Make or Break, and bits 2 and
 * 1 set; the fourth the code of the key that went down or up. One change
 * a read, in the order of the codes; a key held on its own comes again
 * as Make after a while, and then more often, the way it repeats. */
enum { KB_FIRST_REPEAT = 30, KB_REPEAT = 5 }; /* reads, a frame each */

static bool kb_down(const u8 *set, unsigned k) { return (set[k >> 3] >> (k & 7)) & 1; }

static u8 *keyboard_data(smpc_t *s, u8 *p)
{
    /* the pad buttons: arrows, Esc for Start, Z X C, A S D, Q E */
    static const u8 b1[8] = { 0x22, 0x21, 0x1A, 0x76, 0x89, 0x8A, 0x86, 0x8D }; /* B C A St U D L R */
    static const u8 b2[5] = { 0x15, 0x23, 0x1B, 0x1C, 0x24 };                   /* L Z Y X R, from bit 3 */
    u8 by1 = 0xFF, by2 = 0xF8, flags = 0x06, code = 0;

    for (int i = 0; i < 8; i++)
        if (kb_down(s->kb, b1[i])) by1 &= (u8)~(1u << i);
    for (int i = 0; i < 5; i++)
        if (kb_down(s->kb, b2[i])) by2 &= (u8)~(1u << (i + 3));

    for (unsigned k = 1; k < 256; k++) {
        bool now = kb_down(s->kb, k);
        if (now == kb_down(s->kb_told, k))
            continue;
        s->kb_told[k >> 3] ^= (u8)(1u << (k & 7));
        code = (u8)k;
        if (now) {
            flags |= 0x08;
            if (k == 0x58) s->kb_locks ^= 0x40;       /* Caps Lock */
            if (k == 0x77) s->kb_locks ^= 0x20;       /* Num Lock */
            if (k == 0x7E) s->kb_locks ^= 0x10;       /* Scroll Lock */
            s->kb_last = (u8)k;
            s->kb_repeat = KB_FIRST_REPEAT;
        } else {
            flags |= 0x01;
            if (s->kb_last == k)
                s->kb_last = 0;
        }
        break;
    }
    if (!code && s->kb_last && --s->kb_repeat == 0) {
        code = s->kb_last;
        flags |= 0x08;
        s->kb_repeat = KB_REPEAT;
    }
    *p++ = 0xF1;
    *p++ = 0x34;
    *p++ = by1;
    *p++ = by2;
    *p++ = (u8)(flags | s->kb_locks);
    *p++ = code;
    return p;
}

/* One port's part of the peripheral data: a standard pad reports ID 02
 * and its two button bytes; a multi-controller in analog mode reports ID
 * 16, the same buttons, then stick X and Y and the R and L triggers
 * (STN-43). The low three bits of the second button byte read 1. */
static u8 *port_data(smpc_t *s, int n, u8 *p)
{
    u16 pad = n ? s->pad2 : s->pad1;

    switch (s->dev[n]) {
    case SMPC_DEV_NONE:
        *p++ = 0xF0;                   /* nothing connected */
        return p;
    case SMPC_DEV_KEYBOARD:
        return keyboard_data(s, p);
    case SMPC_DEV_ANALOG:
        *p++ = 0xF1;                   /* direct, one peripheral */
        *p++ = 0x16;                   /* analog device, six data bytes */
        *p++ = (u8)(pad >> 8);
        *p++ = (u8)(pad | 7);
        for (int i = 0; i < 4; i++)
            *p++ = s->analog[n][i];
        return p;
    default:
        *p++ = 0xF1;
        *p++ = 0x02;                   /* digital pad, two data bytes */
        *p++ = (u8)(pad >> 8);
        *p++ = (u8)(pad | 7);
        return p;
    }
}

static void intback_peripheral(saturn_t *sat)
{
    smpc_t *s = &sat->smpc;

    s->sr = (u8)((s->first_peripheral ? 0xC0 : 0x80) | (s->ireg[1] >> 4));
    s->first_peripheral = false;

    memset(s->oreg, 0, sizeof s->oreg);
    port_data(s, 1, port_data(s, 0, s->oreg));
    s->intback = false;                /* everything fits in one reply */
}

static void intback(saturn_t *sat)
{
    smpc_t *s = &sat->smpc;

    if (s->intback) {
        intback_peripheral(sat);
    } else if (s->ireg[0] != 0) {
        s->first_peripheral = true;
        s->intback = (s->ireg[1] & 0x08) != 0;
        intback_status(sat);
        s->sr = (u8)(0x4F | (s->intback ? 0x20 : 0));
    } else if (s->ireg[1] & 0x08) {
        s->first_peripheral = true;
        intback_peripheral(sat);
    } else {
        return;
    }
    scu_raise(sat, SCU_INT_SMPC);
}

static void execute(saturn_t *sat, int cmd)
{
    smpc_t *s = &sat->smpc;

    switch (cmd) {
    case CMD_SSHON:
        /* it lets go of the slave's reset line: a slave already running
         * goes on as it was. SGL programs send SSHON at a change of scene
         * from the SMPC queue they run at VBLANK-OUT, after the master has
         * handed the slave its next work and signalled it; reset again,
         * the slave lost the signal and never ran the work. */
        if (!sat->slave_on) {
            sh2_reset(&sat->slave);
            sat->slave_on = true;
            sat->slave_debt = 0;
            sat->slave_fresh = true;
        }
        break;
    case CMD_SSHOFF:   sat->slave_on = false; break;
    case CMD_SNDON:    s->sndres = false; scsp_cpu_reset(sat); break;
    case CMD_SNDOFF:   s->sndres = true; break;
    case CMD_CDON:     s->cdres = false; break;
    case CMD_CDOFF:    s->cdres = true; break;
    case CMD_SYSRES:   saturn_reset(sat); return;
    case CMD_CKCHG352:
    case CMD_CKCHG320: /* clock change: slave and sound CPU off, then NMI to the master */
        s->dotsel = cmd == CMD_CKCHG352;
        vdp2_set_clock(sat, s->dotsel);
        sat->slave_on = false;
        /* Programs load their sound driver after a clock change and only
         * then send SNDON, with no SNDOFF before: the 68000 has to be
         * stopped here, or the old driver runs over the new one while it
         * is being written. */
        s->sndres = true;
        /* the clock change also puts the sound chip back to its power on
         * state (ST-169, CKCHG352 and CKCHG320): The King of Fighters '95
         * loads voice samples where the boot sound's reverb kept writing
         * its delay ring, and they played as noise */
        scsp_reset(sat);
        sh2_nmi(&sat->master);
        break;
    case CMD_INTBACK:  intback(sat); break;
    case CMD_SETSMEM:  memcpy(s->smem, s->ireg, 4); break;
    case CMD_NMIREQ:   sh2_nmi(&sat->master); break;
    case CMD_RESENAB:  s->resd = false; break;
    case CMD_RESDISA:  s->resd = true; break;
    default:           break; /* MSHON, SETTIME and unknown codes */
    }
    s->oreg[31] = (u8)cmd;
    s->sf = 0;
}

void smpc_reset(saturn_t *sat)
{
    smpc_t *s = &sat->smpc;
    u8 region = s->region ? s->region : 4; /* default: North America */
    u8 smem[4];
    u16 pad1 = s->pad1, pad2 = s->pad2;
    u8 dev[2], analog[2][4], kb[32];

    /* what is plugged in stays plugged in, and the keys held stay held */
    memcpy(kb, s->kb, sizeof kb);
    memcpy(dev, s->dev, sizeof dev);
    memcpy(analog, s->analog, sizeof analog);
    memcpy(smem, s->smem, 4);
    memset(s, 0, sizeof *s);
    memcpy(s->smem, smem, 4);
    memcpy(s->dev, dev, sizeof dev);
    memcpy(s->analog, analog, sizeof analog);
    memcpy(s->kb, kb, sizeof kb);
    memcpy(s->kb_told, kb, sizeof kb);
    s->region = region;
    s->pad1 = pad1 ? pad1 : 0xFFFF;
    s->pad2 = pad2 ? pad2 : 0xFFFF;
    s->pending_cmd = -1;
    s->resd = true;
    s->sndres = true;
    s->cdres = true;
}

/* PDR1 and PDR2 read in direct mode (IOSEL set for the port): the pins
 * the program drives (DDR set) read back what it wrote, the others come
 * from the peripheral. A digital pad answers on D3-D0 the four buttons
 * TH and TR select, active low, with TL high:
 *   TH 0 TR 1: Right Left Down Up      TH 1 TR 0: Start A C B
 *   TH 0 TR 0: R X Y Z                 TH 1 TR 1: L and the pad's ID, 100
 * A multi-controller answers there as a standard pad. A port with nothing
 * connected reads high on every input. */
static u8 port_read(const smpc_t *s, int n)
{
    u8 pdr = s->port[n], ddr = s->port[2 + n] & 0x7F;
    u8 in = 0x7F;

    if ((s->port[4] & (1 << n)) && s->dev[n] != SMPC_DEV_NONE) {
        bool th = (ddr & 0x40) ? (pdr & 0x40) != 0 : true;
        bool tr = (ddr & 0x20) ? (pdr & 0x20) != 0 : true;
        unsigned shift = th ? (tr ? 0 : 8) : (tr ? 12 : 4);
        u8 nib = (u8)(((n ? s->pad2 : s->pad1) >> shift) & 0x0F);
        if (th && tr)
            nib = (u8)((nib & 0x08) | 0x04);          /* L, then 1 0 0 */
        in = (u8)(0x70 | nib);
    } else if (!(s->port[4] & (1 << n))) {
        return pdr;                                    /* not in direct mode */
    }
    return (u8)((pdr & ddr) | (in & ~ddr & 0x7F) | (pdr & 0x80));
}

u8 smpc_read(saturn_t *sat, u32 addr)
{
    smpc_t *s = &sat->smpc;
    unsigned reg = (addr | 1) & 0x7F;

    if (reg >= 0x21 && reg <= 0x5F) return s->oreg[(reg - 0x21) >> 1];
    if (reg == 0x61) return s->sr;
    if (reg == 0x63) return s->sf;
    if (reg == 0x75 || reg == 0x77) return port_read(s, (reg - 0x75) >> 1);
    if (reg >= 0x79) return s->port[(reg - 0x75) >> 1];
    return 0;
}

void smpc_write(saturn_t *sat, u32 addr, u8 value)
{
    smpc_t *s = &sat->smpc;
    unsigned reg = (addr | 1) & 0x7F;

    if (reg <= 0x0D) {
        s->ireg[reg >> 1] = value;
        if (reg == 0x01 && s->intback) {
            if (value & 0x40) {            /* break */
                s->intback = false;
                s->sr &= 0x0F;
            } else if (value & 0x80) {     /* continue */
                s->pending_cmd = CMD_INTBACK;
                s->timer = DELAY_INTBACK;
                s->sf = 1;
            }
        }
    } else if (reg == 0x1F) {
        s->comreg = value;
        if (value != CMD_INTBACK) /* asked every frame */
            s->last_command = value;
        s->pending_cmd = value;
        s->timer = value == CMD_INTBACK ? DELAY_INTBACK : DELAY_DEFAULT;
    } else if (reg == 0x63) {
        s->sf = value & 1;
    } else if (reg >= 0x75) {
        s->port[(reg - 0x75) >> 1] = value;
    }
}

void smpc_tick(saturn_t *sat, int cycles)
{
    smpc_t *s = &sat->smpc;

    if (s->pending_cmd < 0)
        return;
    s->timer -= cycles;
    if (s->timer <= 0) {
        int cmd = s->pending_cmd;
        /* the pads are read from VBlank-OUT on: a reply with peripheral
         * data only, asked for during the vertical blanking, waits for its
         * end. With the acquisition time optimized (IREG1 OPE = 0) the
         * collection always starts at VBlank-OUT and is then moved to end
         * near the next VBlank-IN (ST-169, peripheral data collection time
         * optimization). NHL 98 asks that way 60 us into the blanking and
         * takes the data only once VBlank-OUT has turned its handler on;
         * given right away it was dropped and Start did nothing. Without
         * the optimization the first 300 us of the blanking are left out:
         * Revolution X asks then and takes the data in the same handler. A
         * status request goes on to the pads at once too: Batman Forever
         * and others found no pad when its second part waited. */
        const vdp2_t *v = &sat->vdp2;
        int into = (v->line - vdp2_active_lines(v)) * v->cycles_per_line + v->line_cycles;
        bool peripheral = s->ireg[0] == 0 && (s->ireg[1] & 0x08);
        bool optimized = !(s->ireg[1] & 0x02);
        if (cmd == CMD_INTBACK && peripheral && v->vblank
            && (optimized || into >= SETTLE_AFTER_VBLANK_IN)) {
            s->timer = 0;
            return;
        }
        s->pending_cmd = -1;
        execute(sat, cmd);
    }
}
