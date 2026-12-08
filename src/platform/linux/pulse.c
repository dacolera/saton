/* Sound output for Linux, speaking the PulseAudio native protocol straight
 * to the server socket (no libpulse).
 *
 * Every packet has a 20 byte descriptor (length, channel, offset, flags).
 * Control packets use channel -1 and carry a list of tagged values; sample
 * data is sent raw on the stream's own channel. The server's requests for
 * more data are read and ignored: the emulator produces sound in real
 * time, and the server buffer absorbs the jitter. Underflow notices are
 * counted, as a measure of how well that works. */
#define _POSIX_C_SOURCE 200809L

#include "hal.h"
#include "types.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

enum { CMD_ERROR = 0, CMD_REPLY = 2, CMD_CREATE_PLAYBACK_STREAM = 3, CMD_AUTH = 8, CMD_SET_CLIENT_NAME = 9,
       CMD_UNDERFLOW = 63 };

#define PROTOCOL_VERSION 12   /* old enough to need no property lists */
#define SAMPLE_S16LE     3
#define VOLUME_NORM      0x10000u
#define TARGET_BYTES     (44100 * 4 / 10) /* aim for 100 ms in the server buffer */

struct hal_audio {
    int fd;
    u32 channel;
    u32 next_tag;
    bool dead;
    u8   in[256];          /* start of the packet being received */
    u32  in_len, in_skip;  /* bytes held, bytes of payload still to drop */
    unsigned underruns;
};

typedef struct { u8 data[1024]; size_t len; } packet_t;

static void put_raw32(u8 *p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
static u32  get_raw32(const u8 *p)  { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }

static void put_u32(packet_t *p, u32 v) { p->data[p->len++] = 'L'; put_raw32(p->data + p->len, v); p->len += 4; }
static void put_bool(packet_t *p, bool v) { p->data[p->len++] = v ? '1' : '0'; }
static void put_string(packet_t *p, const char *s)
{
    if (!s) { p->data[p->len++] = 'N'; return; }
    p->data[p->len++] = 't';
    memcpy(p->data + p->len, s, strlen(s) + 1);
    p->len += strlen(s) + 1;
}
static void put_blob(packet_t *p, const u8 *data, u32 n)
{
    p->data[p->len++] = 'x';
    put_raw32(p->data + p->len, n);
    memcpy(p->data + p->len + 4, data, n);
    p->len += 4 + n;
}

static bool send_all(hal_audio_t *a, const void *buf, size_t len)
{
    const u8 *p = buf;
    while (len) {
        ssize_t n = send(a->fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { a->dead = true; return false; }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool recv_all(hal_audio_t *a, void *buf, size_t len)
{
    u8 *p = buf;
    while (len) {
        ssize_t n = read(a->fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { a->dead = true; return false; }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool send_packet(hal_audio_t *a, u32 channel, const void *payload, size_t len)
{
    u8 desc[20] = { 0 };
    put_raw32(desc, (u32)len);
    put_raw32(desc + 4, channel);
    return send_all(a, desc, sizeof desc) && send_all(a, payload, len);
}

/* Sends a command and waits for its reply. The reply payload after the
 * command and tag is copied to out (up to cap bytes). */
static bool command(hal_audio_t *a, packet_t *p, u8 *out, size_t cap, char *err, size_t errcap)
{
    u32 tag = get_raw32(p->data + 6);

    if (!send_packet(a, 0xFFFFFFFFu, p->data, p->len)) {
        snprintf(err, errcap, "the sound server closed the connection");
        return false;
    }
    for (;;) {
        u8 desc[20], body[2048];
        if (!recv_all(a, desc, sizeof desc)) break;
        u32 len = get_raw32(desc);
        if (len > sizeof body) { /* not ours: skip it */
            while (len) {
                u32 n = len > sizeof body ? (u32)sizeof body : len;
                if (!recv_all(a, body, n)) break;
                len -= n;
            }
            if (a->dead) break;
            continue;
        }
        if (!recv_all(a, body, len)) break;
        if (get_raw32(desc + 4) != 0xFFFFFFFFu || len < 10 || body[0] != 'L' || body[5] != 'L')
            continue;
        if (get_raw32(body + 6) != tag)
            continue;
        if (get_raw32(body + 1) == CMD_REPLY) {
            if (out) memcpy(out, body + 10, len - 10 < cap ? len - 10 : cap);
            return true;
        }
        snprintf(err, errcap, "the sound server refused a request (error %u)",
                 len >= 15 ? (unsigned)get_raw32(body + 11) : 0);
        return false;
    }
    snprintf(err, errcap, "the sound server closed the connection");
    return false;
}

static void begin(hal_audio_t *a, packet_t *p, u32 cmd)
{
    p->len = 0;
    put_u32(p, cmd);
    put_u32(p, a->next_tag++);
}

hal_audio_t *hal_audio_open(const char *name, int volume, char *err, size_t errcap)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR"), *home = getenv("HOME"), *cookie_env = getenv("PULSE_COOKIE");
    struct sockaddr_un addr;
    char path[512];
    u8 cookie[256] = { 0 }, reply[64] = { 0 };
    packet_t p;
    hal_audio_t *a = calloc(1, sizeof *a);

    if (!a) { snprintf(err, errcap, "out of memory"); return NULL; }
    a->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s/pulse/native", runtime ? runtime : "/run/user/0");
    if (a->fd < 0 || connect(a->fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        snprintf(err, errcap, "no sound server at %s", addr.sun_path);
        hal_audio_close(a);
        return NULL;
    }

    if (cookie_env) snprintf(path, sizeof path, "%s", cookie_env);
    else            snprintf(path, sizeof path, "%s/.config/pulse/cookie", home ? home : "");
    FILE *f = fopen(path, "rb");
    if (f) {
        if (fread(cookie, 1, sizeof cookie, f) != sizeof cookie)
            memset(cookie, 0, sizeof cookie);
        fclose(f);
    }

    begin(a, &p, CMD_AUTH);
    put_u32(&p, PROTOCOL_VERSION);
    put_blob(&p, cookie, sizeof cookie);
    if (!command(a, &p, NULL, 0, err, errcap)) { hal_audio_close(a); return NULL; }

    begin(a, &p, CMD_SET_CLIENT_NAME);
    put_string(&p, name);
    if (!command(a, &p, NULL, 0, err, errcap)) { hal_audio_close(a); return NULL; }

    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    u32 vol = VOLUME_NORM * (u32)volume / 100;

    begin(a, &p, CMD_CREATE_PLAYBACK_STREAM);
    put_string(&p, name);
    p.data[p.len++] = 'a';              /* sample spec */
    p.data[p.len++] = SAMPLE_S16LE;
    p.data[p.len++] = 2;
    put_raw32(p.data + p.len, 44100); p.len += 4;
    p.data[p.len++] = 'm';              /* channel map: front left, front right */
    p.data[p.len++] = 2;
    p.data[p.len++] = 1;
    p.data[p.len++] = 2;
    put_u32(&p, 0xFFFFFFFFu);           /* default sink */
    put_string(&p, NULL);
    put_u32(&p, 0xFFFFFFFFu);           /* maxlength: server default */
    put_bool(&p, false);                /* not corked */
    put_u32(&p, TARGET_BYTES);          /* tlength */
    put_u32(&p, 0xFFFFFFFFu);           /* prebuf: server default */
    put_u32(&p, 0xFFFFFFFFu);           /* minreq: server default */
    put_u32(&p, 0);                     /* sync id */
    p.data[p.len++] = 'v';              /* volume per channel */
    p.data[p.len++] = 2;
    put_raw32(p.data + p.len, vol); p.len += 4;
    put_raw32(p.data + p.len, vol); p.len += 4;
    for (int i = 0; i < 7; i++)         /* no remap, no remix, fix format/rate/channels, no move, variable rate */
        put_bool(&p, false);
    if (!command(a, &p, reply, sizeof reply, err, errcap)) { hal_audio_close(a); return NULL; }
    if (reply[0] != 'L') {
        snprintf(err, errcap, "unexpected answer from the sound server");
        hal_audio_close(a);
        return NULL;
    }
    a->channel = get_raw32(reply + 1);

    /* start with some silence in the buffer, as slack against jitter */
    static const s16 silence[1024 * 2];
    for (int left = TARGET_BYTES / 4; left > 0; left -= 1024)
        hal_audio_write(a, silence, left > 1024 ? 1024 : left);
    return a;
}

void hal_audio_write(hal_audio_t *a, const s16 *samples, int frames)
{
    u8 buf[4096];

    if (!a || a->dead)
        return;

    /* look at what the server sent (requests for data, notices) */
    for (;;) {
        struct pollfd pfd = { a->fd, POLLIN, 0 };
        if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & (POLLIN | POLLHUP)))
            break;
        ssize_t got = read(a->fd, buf, sizeof buf);
        if (got <= 0) { a->dead = true; return; }
        for (ssize_t i = 0; i < got; i++) {
            if (a->in_skip) { a->in_skip--; continue; }
            a->in[a->in_len++] = buf[i];
            if (a->in_len < 25) /* descriptor and the command value */
                continue;
            u32 len = get_raw32(a->in);
            if (a->in[20] == 'L' && get_raw32(a->in + 21) == CMD_UNDERFLOW)
                a->underruns++;
            a->in_skip = len > 5 ? len - 5 : 0;
            a->in_len = 0;
        }
    }

    while (frames > 0) {
        int n = frames > 1024 ? 1024 : frames;
        for (int i = 0; i < n * 2; i++) { /* little endian on the wire */
            buf[i * 2] = (u8)samples[i];
            buf[i * 2 + 1] = (u8)((u16)samples[i] >> 8);
        }
        if (!send_packet(a, a->channel, buf, (size_t)n * 4))
            return;
        samples += n * 2;
        frames -= n;
    }
}

unsigned hal_audio_underruns(const hal_audio_t *a)
{
    return a ? a->underruns : 0;
}

void hal_audio_close(hal_audio_t *a)
{
    if (!a)
        return;
    if (a->fd >= 0)
        close(a->fd);
    free(a);
}
