/* Control mode, see control.h. */
#include "control.h"
#include "hal.h"
#include "png.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQ_MAX  (64 * 1024)
#define OUT_MAX  (1024 * 1024)
#define NO_IRQ_FRAMES 600

struct control {
    hal_ctl_t *ch;
    char dir[512];
    bool realtime, quit;

    char req[REQ_MAX];
    char *next;                 /* the next line of the request, NULL = none running */
    bool running;
    int  left;                  /* frames the current command still runs */
    u16  held, pressed;         /* buttons, Saturn bits set = pressed */
    u8   key;                   /* Saturn keyboard code down now, 0 = none */
    char type[256];             /* text being typed, a key every 8 frames */
    int  type_len, type_frames;
    u64  start_frame;

    char out[OUT_MAX];          /* what the commands printed, as JSON strings */
    size_t outlen;
    char anomaly[256];
    char game[128];             /* "id" and "needs" of the disc, as JSON */

    /* watchdog */
    u32  hash;
    u64  still_since;
    bool black;
    u64  irq_count, irq_frame;
    u64  illegal_seen[3];
};

static void out_add(control_t *c, const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);

    size_t need = strlen(line) * 2 + 8;
    if (c->outlen + need >= OUT_MAX)
        return;
    char *o = c->out + c->outlen;
    if (c->outlen)
        *o++ = ',';
    *o++ = '"';
    for (const char *s = line; *s; s++) {
        if (*s == '"' || *s == '\\')
            *o++ = '\\';
        *o++ = (*s == '\n' || *s == '\t') ? ' ' : *s;
    }
    *o++ = '"';
    *o = 0;
    c->outlen = (size_t)(o - c->out);
}

control_t *control_open(const char *dir, bool realtime, char *err, size_t errcap)
{
    control_t *c = calloc(1, sizeof *c);
    if (!c) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    snprintf(c->dir, sizeof c->dir, "%s", dir);
    char path[600];
    snprintf(path, sizeof path, "%s/saton.sock", dir);
    c->ch = hal_ctl_open(path, err, errcap);
    if (!c->ch) {
        free(c);
        return NULL;
    }
    c->realtime = realtime;
    return c;
}

void control_close(control_t *c)
{
    if (!c)
        return;
    hal_ctl_close(c->ch);
    free(c);
}

bool control_paused(const control_t *c) { return !c->running; }
bool control_realtime(const control_t *c) { return c->realtime; }
bool control_quit(const control_t *c) { return c->quit; }

u16 control_pad(const control_t *c)
{
    return (u16)~(c->held | c->pressed);
}

/* Saturn keyboard codes of plain characters (ST-TECH-45). */
static u8 char_key(char ch)
{
    static const char *const rows = "1234567890qwertyuiopasdfghjklzxcvbnm -.,/\r";
    static const u8 codes[] = {
        0x16, 0x1E, 0x26, 0x25, 0x2E, 0x36, 0x3D, 0x3E, 0x46, 0x45,
        0x15, 0x1D, 0x24, 0x2D, 0x2C, 0x35, 0x3C, 0x43, 0x44, 0x4D,
        0x1C, 0x1B, 0x23, 0x2B, 0x34, 0x33, 0x3B, 0x42, 0x4B,
        0x1A, 0x22, 0x21, 0x2A, 0x32, 0x31, 0x3A, 0x29, 0x4E, 0x49, 0x41, 0x4A, 0x5A,
    };
    if (ch >= 'A' && ch <= 'Z')
        ch = (char)(ch + 32);
    if (ch == '_')
        ch = ' ';
    for (int i = 0; rows[i]; i++)
        if (rows[i] == ch)
            return codes[i];
    return 0;
}

void control_keys(const control_t *c, u8 kb[32])
{
    u8 k = c->key;

    if (c->type_len) {
        int t = c->type_frames - c->left; /* frames into the text */
        k = (t % 8) < 4 && t / 8 < c->type_len ? char_key(c->type[t / 8]) : 0;
    }
    if (k)
        kb[k >> 3] |= (u8)(1u << (k & 7));
}

/* Button names to Saturn pad bits (set = pressed). */
static bool parse_buttons(const char *s, u16 *mask)
{
    static const struct { const char *name; u16 bit; } names[] = {
        { "right", 0x8000 }, { "left", 0x4000 }, { "down", 0x2000 }, { "up", 0x1000 },
        { "start", 0x0800 }, { "a", 0x0400 }, { "c", 0x0200 }, { "b", 0x0100 },
        { "r", 0x0080 }, { "x", 0x0040 }, { "y", 0x0020 }, { "z", 0x0010 }, { "l", 0x0008 },
    };
    *mask = 0;
    if (!strcmp(s, "none"))
        return true;
    while (*s) {
        size_t n = strcspn(s, "+,");
        bool found = false;
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            if (strlen(names[i].name) == n && !strncmp(s, names[i].name, n)) {
                *mask |= names[i].bit;
                found = true;
            }
        if (!found)
            return false;
        s += n;
        if (*s)
            s++;
    }
    return true;
}

static void file_path(const control_t *c, const char *name, char *out, size_t cap)
{
    if (name[0] == '/')
        snprintf(out, cap, "%s", name);
    else
        snprintf(out, cap, "%s/%s", c->dir, name);
}

static bool shot(control_t *c, saturn_t *sat, const char *name)
{
    char path[1024];
    file_path(c, name, path, sizeof path);
    const vdp2_t *v = &sat->vdp2;
    if (v->out_w <= 0 || v->out_h <= 0) {
        out_add(c, "shot: no complete frame yet");
        return false;
    }
    if (!png_save(path, v->out, VDP2_MAX_W, v->out_w, v->out_h)) {
        out_add(c, "shot: cannot write %s", path);
        return false;
    }
    out_add(c, "shot %s %dx%d", path, v->out_w, v->out_h);
    return true;
}

static void send_reply(control_t *c, saturn_t *sat)
{
    static char reply[OUT_MAX + 4096];
    const sh2_t *m = &sat->master, *s = &sat->slave;
    char anomaly[300];
    if (c->anomaly[0])
        snprintf(anomaly, sizeof anomaly, "\"%s\"", c->anomaly);
    else
        snprintf(anomaly, sizeof anomaly, "null");
    int n = snprintf(reply, sizeof reply,
        "{\"frame\": %llu, \"ran\": %llu, \"anomaly\": %s,\n"
        " \"picture\": {\"width\": %d, \"height\": %d, \"still_frames\": %llu, \"black\": %s},\n"
        " \"master\": {\"pc\": \"%08X\", \"pr\": \"%08X\", \"sr\": \"%03X\", \"interrupts\": %llu, \"illegal\": %llu},\n"
        " \"slave\": {\"on\": %s, \"pc\": \"%08X\", \"illegal\": %llu},\n"
        " \"sound_cpu\": {\"state\": \"%s\", \"pc\": \"%06X\", \"illegal\": %llu},\n"
        " \"cd\": {\"status\": \"%02X\", \"hirq\": \"%04X\", \"fad\": %u, \"commands\": %llu, \"last_command\": \"%02X\"},\n"
        " \"smpc\": {\"comreg\": \"%02X\", \"last_command\": \"%02X\"},\n"
        " \"vdp1_commands\": %llu, \"unmapped\": %llu, \"unmapped_last\": \"%08X\", \"held\": \"%04X\",\n"
        " \"game\": %s,\n"
        " \"out\": [%s]}\n",
        (unsigned long long)sat->vdp2.frame, (unsigned long long)(sat->vdp2.frame - c->start_frame), anomaly,
        sat->vdp2.out_w, sat->vdp2.out_h, (unsigned long long)(sat->vdp2.frame - c->still_since),
        c->black ? "true" : "false",
        (unsigned)m->pc, (unsigned)m->pr, (unsigned)m->sr, (unsigned long long)m->interrupts,
        (unsigned long long)m->illegal,
        sat->slave_on ? "true" : "false", (unsigned)s->pc, (unsigned long long)s->illegal,
        sat->smpc.sndres ? "off" : sat->sound_cpu.stopped ? "stopped" : "running",
        (unsigned)sat->sound_cpu.pc, (unsigned long long)sat->sound_cpu.illegal,
        sat->cd.status, sat->cd.hirq, (unsigned)sat->cd.fad, (unsigned long long)sat->cd.commands,
        sat->cd.last_command, sat->smpc.comreg, sat->smpc.last_command,
        (unsigned long long)sat->vdp1.commands, (unsigned long long)sat->unmapped_count,
        (unsigned)sat->unmapped_last,
        (unsigned)(c->held | c->pressed), c->game[0] ? c->game : "null", c->out);
    if (n < 0)
        n = 0;
    if ((size_t)n >= sizeof reply)
        n = (int)sizeof reply - 1;
    hal_ctl_reply(c->ch, reply, (size_t)n);
    c->running = false;
    c->next = NULL;
    c->left = 0;
    c->pressed = 0;
}

/* Runs commands until one needs frames to go by, or the request ends. */
static void advance(control_t *c, saturn_t *sat)
{
    while (c->running && c->left == 0) {
        c->pressed = 0;
        c->key = 0;
        c->type_len = 0;
        if (!c->next || !*c->next) {
            send_reply(c, sat);
            return;
        }
        char *line = c->next;
        size_t len = strcspn(line, "\n;");
        c->next = line[len] ? line + len + 1 : line + len;
        line[len] = 0;

        char cmd[32] = "", a1[600] = "", a2[64] = "", a3[16] = "";
        int k = sscanf(line, " %31s %599s %63s %15s", cmd, a1, a2, a3);
        if (k <= 0 || cmd[0] == '#')
            continue;
        for (char *p = cmd; *p; p++)
            if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
        for (char *p = a1; *p && (!strcmp(cmd, "hold") || !strcmp(cmd, "press") || !strcmp(cmd, "speed")); p++)
            if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);

        if (!strcmp(cmd, "step")) {
            c->left = k >= 2 ? atoi(a1) : 1;
        } else if (!strcmp(cmd, "hold")) {
            if (k < 2 || !parse_buttons(a1, &c->held)) {
                out_add(c, "hold: unknown buttons '%s'", a1);
                c->next = NULL;
            }
        } else if (!strcmp(cmd, "press")) {
            u16 mask;
            if (k < 2 || !parse_buttons(a1, &mask)) {
                out_add(c, "press: unknown buttons '%s'", a1);
                c->next = NULL;
            } else {
                c->left = k >= 3 ? atoi(a2) : 6;
                c->pressed = mask;
            }
        } else if (!strcmp(cmd, "key")) { /* a Saturn keyboard code, hex */
            c->key = (u8)strtoul(a1, NULL, 16);
            c->left = k >= 3 ? atoi(a2) : 6;
        } else if (!strcmp(cmd, "type")) { /* letters, digits, - . , / and
                                            * _ for a space, \r for Enter */
            const char *t = line + strspn(line, " ") + 4;
            t += strspn(t, " ");
            c->type_len = 0;
            for (; *t && c->type_len < (int)sizeof c->type; t++) {
                if (t[0] == '\\' && t[1] == 'r') { c->type[c->type_len++] = '\r'; t++; }
                else c->type[c->type_len++] = *t;
            }
            c->type_frames = c->left = c->type_len * 8;
        } else if (!strcmp(cmd, "shot")) {
            shot(c, sat, k >= 2 ? a1 : "screen.png");
        } else if (!strcmp(cmd, "peek") && k >= 3) {
            u32 addr = (u32)strtoul(a1, NULL, 16);
            unsigned n = (unsigned)strtoul(a2, NULL, 0);
            if (n > 4096) n = 4096;
            for (unsigned i = 0; i < n; i += 16) {
                char hex[64];
                int h = 0;
                for (unsigned j = i; j < n && j < i + 16; j++)
                    h += snprintf(hex + h, sizeof hex - (size_t)h, "%02X", saturn_read(sat, addr + j, 1) & 0xFF);
                out_add(c, "%08X %s", (unsigned)(addr + i), hex);
            }
        } else if (!strcmp(cmd, "poke") && k >= 3) {
            unsigned size = k >= 4 ? (unsigned)atoi(a3) : 1;
            if (size != 1 && size != 2 && size != 4) size = 1;
            saturn_write(sat, (u32)strtoul(a1, NULL, 16), (u32)strtoul(a2, NULL, 16), size);
        } else if (!strcmp(cmd, "save") || !strcmp(cmd, "load")) {
            char path[1024], err[256] = "";
            file_path(c, k >= 2 ? a1 : "state", path, sizeof path);
            bool save = cmd[0] == 's';
            if (save ? saturn_state_save(sat, path, err, sizeof err)
                     : saturn_state_load(sat, path, err, sizeof err)) {
                out_add(c, "%s %s", save ? "saved" : "loaded", path);
                if (!save) {
                    c->still_since = sat->vdp2.frame;
                    c->irq_count = sat->master.interrupts;
                    c->irq_frame = sat->vdp2.frame;
                    c->illegal_seen[0] = sat->master.illegal;
                    c->illegal_seen[1] = sat->slave.illegal;
                    c->illegal_seen[2] = sat->sound_cpu.illegal;
                    c->start_frame = sat->vdp2.frame;
                }
            } else {
                out_add(c, "%s: %s", cmd, err);
                c->next = NULL;
            }
        } else if (!strcmp(cmd, "speed") && k >= 2) {
            c->realtime = strcmp(a1, "max") != 0;
        } else if (!strcmp(cmd, "status")) {
            /* the answer has it */
        } else if (!strcmp(cmd, "quit")) {
            c->quit = true;
            send_reply(c, sat);
            return;
        } else {
            out_add(c, "unknown command: %s", line);
            c->next = NULL;
        }
    }
}

void control_poll(control_t *c, saturn_t *sat, int timeout_ms)
{
    if (c->running)
        return;
    int n = hal_ctl_wait(c->ch, c->req, sizeof c->req, timeout_ms);
    if (n < 0)
        return;
    c->next = c->req;
    c->running = true;
    c->left = 0;
    c->outlen = 0;
    c->out[0] = 0;
    c->anomaly[0] = 0;
    c->start_frame = sat->vdp2.frame;
    advance(c, sat);
}

static bool in_memory(u32 pc)
{
    u32 a = pc & 0x07FFFFFF;
    if ((pc >> 28) == 0xC) return true;                 /* cache used as RAM */
    /* Programs also run code they put in sound RAM or in the video RAM
     * of either VDP: X-Men runs a routine from VDP1 VRAM, Soviet Strike
     * and PGA Tour 97 from VDP2 VRAM. */
    return a < 0x00100000                               /* BIOS */
        || (a >= 0x00200000 && a < 0x00300000)          /* low work RAM */
        || (a >= 0x05A00000 && a < 0x05A80000)          /* sound RAM */
        || (a >= 0x05C00000 && a < 0x05C80000)          /* VDP1 VRAM */
        || (a >= 0x05E00000 && a < 0x05E80000)          /* VDP2 VRAM */
        || (a >= 0x06000000);                           /* high work RAM */
}

static void watchdog(control_t *c, saturn_t *sat)
{
    const vdp2_t *v = &sat->vdp2;
    u32 h = 2166136261u;
    bool black = true;
    for (int y = 0; y < v->out_h; y += 4)
        for (int x = 0; x < v->out_w; x += 4) {
            u32 p = v->out[y * VDP2_MAX_W + x];
            h = (h ^ p) * 16777619u;
            black &= p == 0;
        }
    if (h != c->hash) {
        c->hash = h;
        c->still_since = v->frame;
    }
    c->black = black;

    if (sat->master.interrupts != c->irq_count) {
        c->irq_count = sat->master.interrupts;
        c->irq_frame = v->frame;
    }
    if (c->anomaly[0])
        return;
    const u64 ill[3] = { sat->master.illegal, sat->slave.illegal, sat->sound_cpu.illegal };
    static const char *who[3] = { "master SH-2", "slave SH-2", "sound 68000" };
    for (int i = 0; i < 3; i++)
        if (ill[i] != c->illegal_seen[i]) {
            c->illegal_seen[i] = ill[i];
            if (i == 2) {
                /* Not an anomaly: games reset the sound CPU into a stub
                 * while they load its program, and it may run into data
                 * for a moment before the next reset. Noted only. */
                if (c->running)
                    out_add(c, "note: frame %llu, %s ran an illegal instruction at %06X (%04X)",
                            (unsigned long long)v->frame, who[i], (unsigned)sat->sound_cpu.illegal_pc,
                            (unsigned)sat->sound_cpu.illegal_op);
                continue;
            }
            snprintf(c->anomaly, sizeof c->anomaly, "%s ran an illegal instruction at %08X", who[i],
                     (unsigned)(i ? sat->slave.illegal_pc : sat->master.illegal_pc));
            return;
        }
    if (!in_memory(sat->master.pc)) {
        snprintf(c->anomaly, sizeof c->anomaly, "master SH-2 runs outside memory, PC %08X",
                 (unsigned)sat->master.pc);
        return;
    }
    if (v->frame - c->irq_frame == NO_IRQ_FRAMES)
        snprintf(c->anomaly, sizeof c->anomaly, "master SH-2 took no interrupt for %d frames, PC %08X",
                 NO_IRQ_FRAMES, (unsigned)sat->master.pc);
}

void control_frame(control_t *c, saturn_t *sat)
{
    bool had = c->anomaly[0] != 0;
    watchdog(c, sat);
    if (!c->running)
        return;
    if (!had && c->anomaly[0]) {
        shot(c, sat, "anomaly.png");
        char path[1024], err[256];
        file_path(c, "anomaly.state", path, sizeof path);
        if (saturn_state_save(sat, path, err, sizeof err))
            out_add(c, "saved %s", path);
        send_reply(c, sat);
        return;
    }
    if (c->left > 0 && --c->left == 0)
        advance(c, sat);
}

void control_set_game(control_t *c, const char *id, const char *needs)
{
    char n[64] = "null";
    if (needs)
        snprintf(n, sizeof n, "\"%.60s\"", needs);
    snprintf(c->game, sizeof c->game, "{\"id\": \"%.24s\", \"needs\": %s}", id, n);
}
