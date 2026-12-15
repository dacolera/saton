/* The modem made for the Saturn, which goes in the cartridge slot.
 *
 * What the games that use it look for, seen in Pad Nifty, Habitat II and
 * Dragon's Dream:
 *   0x05885029  identification, read once: 0x11 says the modem is there
 *   0x05885031  a control byte, bit 7 set while the modem is in use
 *   0x0582503D  written with 0 after every access to the others
 *   0x05895001  a serial port of the common kind, one register every 4
 *               bytes: data, interrupt enable, interrupt identification
 *               (FIFO control when written), line control, modem control,
 *               line status, modem status, scratch; with the divisor
 *               latch in place of the first two while LCR bit 7 is set
 * Its interrupt is external interrupt 12 of the A-bus (vector 0x5C, the
 * one the games install a handler for), level 1 (ST-097).
 *
 * Behind the port sits a modem that takes the usual AT commands and has
 * no telephone line: every command is answered OK, and a call ends in NO
 * CARRIER after the time a modem waits for one. So a game gets as far as
 * it would on a console whose modem is not plugged into the wall. */

#include "saturn.h"
#include <string.h>

enum {
    /* 9600 bit/s, 10 bits a character, in master cycles (28.6 MHz) */
    BYTE_CYCLES = 28636,
    /* how long a call goes on before the modem gives up on a carrier */
    DIAL_CYCLES = 28636363 * 3,
    EXT_IRQ     = 16 + 12,     /* IST bit of external interrupt 12 */
    LSR_DR = 0x01, LSR_THRE = 0x20, LSR_TEMT = 0x40,
    MSR_CTS = 0x10, MSR_DSR = 0x20,
};

static modem_t *M(saturn_t *sat) { return &sat->modem; }

/* ---- what the modem says --------------------------------------------- */

static void say_byte(modem_t *m, u8 c)
{
    if (m->out_len < sizeof m->out)
        m->out[(m->out_head + m->out_len++) % sizeof m->out] = c;
}

static void say(modem_t *m, const char *s)
{
    while (*s)
        say_byte(m, (u8)*s++);
}

/* result codes: OK 0, CONNECT 1, RING 2, NO CARRIER 3, ERROR 4 */
static void result(modem_t *m, int code)
{
    static const char *const words[] = { "OK", "CONNECT", "RING", "NO CARRIER", "ERROR" };
    char num[3] = { (char)('0' + code), '\r', 0 };

    if (m->quiet)
        return;
    if (m->verbose) {
        say(m, "\r\n");
        say(m, words[code]);
        say(m, "\r\n");
    } else
        say(m, num);
}

/* A whole command line, without the CR. */
static void command(modem_t *m, const char *line)
{
    while (*line == ' ')
        line++;
    if ((line[0] != 'A' && line[0] != 'a') || (line[1] != 'T' && line[1] != 't'))
        return;
    for (const char *p = line + 2; *p; ) {
        char c = *p++;
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        int n = 0;
        bool num = false;
        switch (c) {
        case 'D': /* dial: the rest of the line is the number */
        case 'A': /* answer */
            m->dialing = DIAL_CYCLES;
            return;
        case 'E': case 'V': case 'Q':
            while (*p >= '0' && *p <= '9') { n = n * 10 + (*p++ - '0'); num = true; }
            if (c == 'E') m->echo = !num || n;
            if (c == 'V') m->verbose = !num || n;
            if (c == 'Q') m->quiet = num && n;
            break;
        case 'Z': /* reset to the stored profile */
            m->echo = m->verbose = true;
            m->quiet = false;
            break;
        case 'S': /* S register: number, then =value or ? */
            while (*p >= '0' && *p <= '9') p++;
            if (*p == '=') { p++; while (*p >= '0' && *p <= '9') p++; }
            else if (*p == '?') { p++; say(m, "\r\n000\r\n"); }
            break;
        default: /* H, L, M, X, &F, &C and the rest: taken, nothing to do */
            while (*p && !(*p >= 'A' && *p <= 'Z') && !(*p >= 'a' && *p <= 'z'))
                p++;
            break;
        }
    }
    result(m, 0);
}

/* A character the program sent through the port. */
static void hear(modem_t *m, u8 c)
{
    if (m->dialing && c != '\n') { /* any character ends a call being made,
                                    * but the line feed after the command */
        m->dialing = 0;
        result(m, 3);
        return;
    }
    if (m->echo)
        say_byte(m, c);
    if (c == '\r') {
        m->line[m->line_len] = 0;
        command(m, m->line);
        m->line_len = 0;
    } else if (c == 8) {
        if (m->line_len)
            m->line_len--;
    } else if (c != '\n' && m->line_len < sizeof m->line - 1)
        m->line[m->line_len++] = (char)c;
}

/* ---- the serial port -------------------------------------------------- */

static u8 iir(const modem_t *m)
{
    u8 fifo = (m->fcr & 1) ? 0xC0 : 0;

    if ((m->ier & 1) && m->rx_ready)
        return fifo | 0x04;
    if ((m->ier & 2) && m->thre_irq)
        return fifo | 0x02;
    return fifo | 0x01;
}

/* The interrupt line to the SCU follows the port. */
static void update_irq(saturn_t *sat)
{
    modem_t *m = M(sat);

    if (!(iir(m) & 1) && !(sat->scu.ist & (1u << EXT_IRQ)))
        scu_raise(sat, EXT_IRQ);
}

void modem_reset(saturn_t *sat)
{
    modem_t *m = M(sat);

    memset(m, 0, sizeof *m);
    m->echo = m->verbose = true;
}

void modem_tick(saturn_t *sat, int cycles)
{
    modem_t *m = M(sat);

    /* what the program sends goes out at the speed of the line */
    if (m->tx_len) {
        m->tx_busy -= cycles;
        while (m->tx_len && m->tx_busy <= 0) {
            hear(m, m->tx[0]);
            memmove(m->tx, m->tx + 1, --m->tx_len);
            m->tx_busy += BYTE_CYCLES;
        }
        if (!m->tx_len) {
            m->tx_busy = 0;
            m->thre_irq = true;
        }
    }
    if (m->dialing > 0 && (m->dialing -= cycles) <= 0) {
        m->dialing = 0;
        result(m, 3);
    }
    /* what the modem says comes in at the speed of the line, into a FIFO
     * of 16 */
    if (m->out_len > m->rx_ready && m->rx_ready < 16) {
        m->rx_wait -= cycles;
        while (m->rx_wait <= 0 && m->out_len > m->rx_ready && m->rx_ready < 16) {
            m->rx_ready++;
            m->rx_wait += BYTE_CYCLES;
        }
    } else
        m->rx_wait = BYTE_CYCLES;
    update_irq(sat);
}

bool modem_owns(const saturn_t *sat, u32 addr)
{
    return sat->cart == SAT_CART_MODEM
        && ((addr >= 0x05895000 && addr < 0x05895020) || addr == 0x05885029
            || addr == 0x05885031 || addr == 0x0582503D);
}

u8 modem_read(saturn_t *sat, u32 addr)
{
    modem_t *m = M(sat);
    u8 v = 0xFF;

    if (addr == 0x05885029)
        return 0x11;
    if (addr == 0x05885031)
        return m->ctrl;
    if (addr < 0x05895000 || !(addr & 1))
        return 0xFF;
    switch ((addr - 0x05895001) / 4) {
    case 0:
        if (m->lcr & 0x80)
            return m->dll;
        v = 0;
        if (m->rx_ready) {
            v = m->out[m->out_head];
            m->out_head = (u16)((m->out_head + 1) % sizeof m->out);
            m->out_len--;
            m->rx_ready--;
        }
        break;
    case 1: return (m->lcr & 0x80) ? m->dlm : m->ier;
    case 2:
        v = iir(m);
        if ((v & 0x0F) == 0x02) /* reading it is what takes the THRE interrupt away */
            m->thre_irq = false;
        break;
    case 3: return m->lcr;
    case 4: return m->mcr;
    case 5: return (m->rx_ready ? LSR_DR : 0) | (m->tx_len ? 0 : LSR_THRE | LSR_TEMT);
    case 6: return MSR_CTS | MSR_DSR; /* no carrier, no ring, nothing changes */
    case 7: return m->scr;
    }
    update_irq(sat);
    return v;
}

void modem_write(saturn_t *sat, u32 addr, u8 v)
{
    modem_t *m = M(sat);

    if (addr == 0x05885031) {
        m->ctrl = v;
        return;
    }
    if (addr < 0x05895000 || !(addr & 1))
        return;
    switch ((addr - 0x05895001) / 4) {
    case 0:
        if (m->lcr & 0x80) { m->dll = v; return; }
        if (!m->tx_len)
            m->tx_busy = BYTE_CYCLES;
        if (m->tx_len < sizeof m->tx)
            m->tx[m->tx_len++] = v;
        m->thre_irq = false;
        break;
    case 1:
        if (m->lcr & 0x80) { m->dlm = v; return; }
        /* enabling THRE with the holding register empty asks at once */
        if ((v & 2) && !(m->ier & 2) && !m->tx_len)
            m->thre_irq = true;
        m->ier = v & 0x0F;
        break;
    case 2:
        m->fcr = v;
        if (v & 4) /* clear the transmitter */
            m->tx_len = 0;
        if (v & 2) { /* clear the receiver */
            m->out_head = (u16)((m->out_head + m->rx_ready) % sizeof m->out);
            m->out_len = (u16)(m->out_len - m->rx_ready);
            m->rx_ready = 0;
        }
        break;
    case 3: m->lcr = v; break;
    case 4: m->mcr = v; break;
    case 7: m->scr = v; break;
    }
    update_irq(sat);
}
