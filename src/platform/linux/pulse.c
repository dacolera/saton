/* Sound output for Linux, speaking the PulseAudio native protocol straight
 * to the server socket (no libpulse).
 *
 * Every packet has a 20 byte descriptor (length, channel, offset, flags).
 * Control packets use channel -1 and carry a list of tagged values; sample
 * data is sent raw on the stream's own channel. The server asks for data
 * as its buffer empties; the emulator does not wait for that, it writes
 * sound as it makes it, but the requests are added up, because what was
 * asked for and not yet written tells how full the buffer is. Underflow
 * notices are counted.
 *
 * The sound waits in two places on the server: in the buffer of the
 * stream and, after that, in the output device, which takes what it needs
 * from the stream in gulps of up to its own length. The stream is opened
 * asking the server to fit both into the latency wanted; it answers with
 * the two lengths it settled on. The stream buffer has to be kept about
 * full for the gulps to find enough in it. */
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
       CMD_GET_SERVER_INFO = 20, CMD_GET_SINK_INFO = 21, CMD_REQUEST = 61, CMD_UNDERFLOW = 63 };

#define PROTOCOL_VERSION 13   /* the first where the server fits the device's latency to the stream */
#define SAMPLE_S16LE     3
#define VOLUME_NORM      0x10000u

struct hal_audio {
    int fd;
    u32 channel;
    u32 next_tag;
    bool dead;
    u8   in[40];           /* start of the packet being received */
    u32  in_len, in_skip;  /* bytes held, bytes of payload still to drop */
    u32  rate;             /* samples a second, that of the output device */
    u32  length;           /* bytes the server tries to hold in the stream buffer */
    u32  device;           /* frames in the output device after that */
    s64  wanted;           /* bytes the server asked for and did not get yet */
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
/* a list of properties with one text entry */
static void put_prop(packet_t *p, const char *key, const char *value)
{
    u32 n = (u32)strlen(value) + 1;

    p->data[p->len++] = 'P';
    put_string(p, key);
    put_u32(p, n);
    p->data[p->len++] = 'x';
    put_raw32(p->data + p->len, n);
    memcpy(p->data + p->len + 4, value, n);
    p->len += 4 + n;
    put_string(p, NULL);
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

/* How long a command waits for the server to begin its reply. A server
 * that never answers leaves the run without sound instead of stuck. */
#define REPLY_TIMEOUT_MS 3000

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
        struct pollfd pfd = { .fd = a->fd, .events = POLLIN };
        int ready;
        do ready = poll(&pfd, 1, REPLY_TIMEOUT_MS);
        while (ready < 0 && errno == EINTR);
        if (ready <= 0) {
            a->dead = true;
            snprintf(err, errcap, "the sound server did not answer");
            return false;
        }
        if (!recv_all(a, desc, sizeof desc)) break;
        /* Only the start of a long packet is kept, which holds all a reply
         * is read for; the rest is let go. The details of a sink, with its
         * ports and properties, can be longer than the buffer (the Steam
         * Deck's are), and that reply has to be seen. */
        u32 len = get_raw32(desc), keep = len > sizeof body ? (u32)sizeof body : len;
        if (!recv_all(a, body, keep)) break;
        for (u32 rest = len - keep; rest; ) {
            u8 skip[2048];
            u32 n = rest > sizeof skip ? (u32)sizeof skip : rest;
            if (!recv_all(a, skip, n)) break;
            rest -= n;
        }
        if (a->dead) break;
        len = keep;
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

/* Skips one tagged value of a reply; false when it is not one of the kinds
 * expected there. */
static bool skip_value(const u8 *r, size_t len, size_t *at)
{
    if (*at >= len)
        return false;
    switch (r[(*at)++]) {
    case 'N': case '0': case '1': return true;
    case 'L': *at += 4; return *at <= len;
    case 't': while (*at < len && r[*at]) (*at)++; (*at)++; return *at <= len;
    case 'a': *at += 6; return *at <= len;
    default:  return false;
    }
}

/* The rate of the device the stream will go to: the default sink's. */
static u32 sink_rate(hal_audio_t *a)
{
    u8 reply[1024] = { 0 }, sink[256];
    char err[64];
    packet_t p;
    size_t at = 0;

    /* server name, version, user, host, default sample spec, default sink */
    begin(a, &p, CMD_GET_SERVER_INFO);
    if (!command(a, &p, reply, sizeof reply, err, sizeof err))
        return 0;
    for (int i = 0; i < 5; i++)
        if (!skip_value(reply, sizeof reply, &at))
            return 0;
    if (reply[at] != 't')
        return 0;
    snprintf((char *)sink, sizeof sink, "%s", (const char *)reply + at + 1);

    /* index, name, description, sample spec of that sink */
    memset(reply, 0, sizeof reply);
    begin(a, &p, CMD_GET_SINK_INFO);
    put_u32(&p, 0xFFFFFFFFu);
    put_string(&p, (const char *)sink);
    if (!command(a, &p, reply, sizeof reply, err, sizeof err))
        return 0;
    at = 0;
    for (int i = 0; i < 3; i++)
        if (!skip_value(reply, sizeof reply, &at))
            return 0;
    if (reply[at] != 'a')
        return 0;
    u32 rate = get_raw32(reply + at + 3);
    return rate >= 8000 && rate <= 384000 ? rate : 0;
}

hal_audio_t *hal_audio_open(const char *name, int volume, int latency_ms, char *err, size_t errcap)
{
    u32 target_bytes;
    const char *runtime = getenv("XDG_RUNTIME_DIR"), *home = getenv("HOME"), *cookie_env = getenv("PULSE_COOKIE");
    struct sockaddr_un addr;
    char path[512];
    u8 cookie[256] = { 0 }, reply[512] = { 0 };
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
    put_prop(&p, "application.name", name);
    if (!command(a, &p, NULL, 0, err, errcap)) { hal_audio_close(a); return NULL; }

    a->rate = sink_rate(a);
    if (!a->rate)
        a->rate = HAL_AUDIO_RATE;
    target_bytes = a->rate * (u32)latency_ms / 1000 * 4;

    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    u32 vol = VOLUME_NORM * (u32)volume / 100;

    begin(a, &p, CMD_CREATE_PLAYBACK_STREAM);
    p.data[p.len++] = 'a';              /* sample spec */
    p.data[p.len++] = SAMPLE_S16LE;
    p.data[p.len++] = 2;
    put_raw32(p.data + p.len, a->rate); p.len += 4;
    p.data[p.len++] = 'm';              /* channel map: front left, front right */
    p.data[p.len++] = 2;
    p.data[p.len++] = 1;
    p.data[p.len++] = 2;
    put_u32(&p, 0xFFFFFFFFu);           /* default sink */
    put_string(&p, NULL);
    put_u32(&p, 0xFFFFFFFFu);           /* maxlength: server default */
    put_bool(&p, false);                /* not corked */
    put_u32(&p, target_bytes);          /* tlength: stream buffer and device together */
    put_u32(&p, 0xFFFFFFFFu);           /* prebuf: server default, play once the buffer is about full */
    put_u32(&p, 0xFFFFFFFFu);           /* minreq: server default */
    put_u32(&p, 0);                     /* sync id */
    p.data[p.len++] = 'v';              /* volume per channel */
    p.data[p.len++] = 2;
    put_raw32(p.data + p.len, vol); p.len += 4;
    put_raw32(p.data + p.len, vol); p.len += 4;
    for (int i = 0; i < 7; i++)         /* no remap, no remix, fix format/rate/channels, no move, variable rate */
        put_bool(&p, false);
    put_bool(&p, false);                /* not muted */
    put_bool(&p, true);                 /* fit the latency of the device to this stream */
    put_prop(&p, "media.name", name);
    if (!command(a, &p, reply, sizeof reply, err, errcap)) { hal_audio_close(a); return NULL; }
    if (reply[0] != 'L') {
        snprintf(err, errcap, "unexpected answer from the sound server");
        hal_audio_close(a);
        return NULL;
    }
    a->channel = get_raw32(reply + 1);
    /* then: stream index, bytes wanted right away, the buffer the server
     * settled on (longest, length to hold, start, smallest request), the
     * sample format (7 bytes), the channels (4 bytes), the device (index
     * and name), whether it is suspended, and the latency set on it in
     * microseconds */
    a->length = target_bytes / 2;
    a->device = target_bytes / 8;
    if (reply[10] == 'L')
        a->wanted = get_raw32(reply + 11);
    if (reply[15] == 'L' && reply[20] == 'L')
        a->length = get_raw32(reply + 21);
    if (reply[25] == 'L' && reply[30] == 'L' && reply[35] == 'a' && reply[42] == 'm' && reply[46] == 'L' &&
        reply[51] == 't') {
        size_t at = 52 + strnlen((const char *)reply + 52, sizeof reply - 52 - 12) + 1;
        if (reply[at + 1] == 'U') {
            u64 usec = ((u64)get_raw32(reply + at + 2) << 32) | get_raw32(reply + at + 6);
            a->device = (u32)(usec * a->rate / 1000000u);
        }
    }

    /* start with the stream buffer full of silence */
    static const s16 silence[1024 * 2];
    for (int left = (int)(a->length / 4); left > 0; left -= 1024)
        hal_audio_write(a, silence, left > 1024 ? 1024 : left);
    return a;
}

/* Looks at what the server sent: requests for data, notices. */
static void hear(hal_audio_t *a)
{
    u8 buf[4096];

    for (;;) {
        struct pollfd pfd = { a->fd, POLLIN, 0 };
        if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & (POLLIN | POLLHUP)))
            break;
        ssize_t got = read(a->fd, buf, sizeof buf);
        if (got <= 0) { a->dead = true; return; }
        for (ssize_t i = 0; i < got; i++) {
            if (a->in_skip) { a->in_skip--; continue; }
            a->in[a->in_len++] = buf[i];
            if (a->in_len < 20)
                continue;
            /* the descriptor is in; of the payload, the first four
             * values are of interest: command, tag, channel, bytes */
            u32 len = get_raw32(a->in), keep = len < 20 ? len : 20;
            if (a->in_len < 20 + keep)
                continue;
            if (keep >= 5 && a->in[20] == 'L') {
                u32 cmd = get_raw32(a->in + 21);
                if (cmd == CMD_UNDERFLOW)
                    a->underruns++;
                else if (cmd == CMD_REQUEST && keep == 20 && a->in[35] == 'L')
                    a->wanted += get_raw32(a->in + 36);
            }
            a->in_skip = len - keep;
            a->in_len = 0;
        }
    }
}

int hal_audio_queued(hal_audio_t *a)
{
    s64 held;

    if (!a || a->dead)
        return -1;
    hear(a);
    held = (s64)a->length - a->wanted;
    return (int)a->device + (held < 0 ? 0 : (int)(held / 4));
}

int hal_audio_rate(const hal_audio_t *a)
{
    return a ? (int)a->rate : HAL_AUDIO_RATE;
}

int hal_audio_target(const hal_audio_t *a)
{
    return a ? (int)(a->device + a->length / 8) : 0;
}

void hal_audio_write(hal_audio_t *a, const s16 *samples, int frames)
{
    u8 buf[4096];

    if (!a || a->dead)
        return;
    hear(a);
    if (a->dead)
        return;

    while (frames > 0) {
        int n = frames > 1024 ? 1024 : frames;
        for (int i = 0; i < n * 2; i++) { /* little endian on the wire */
            buf[i * 2] = (u8)samples[i];
            buf[i * 2 + 1] = (u8)((u16)samples[i] >> 8);
        }
        if (!send_packet(a, a->channel, buf, (size_t)n * 4))
            return;
        a->wanted -= (s64)n * 4;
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
