/* Game controllers through the kernel's event devices. A device counts as a
 * controller when it has the south face button (BTN_SOUTH, what the kernel
 * calls BTN_GAMEPAD). The layout follows the Saturn pad, bottom row A B C
 * and top row X Y Z:
 *
 *   left, bottom, right face buttons   A, B, C
 *   left shoulder, top face, right shoulder   X, Y, Z
 *   left and right triggers            L, R
 *   Start                              Start
 *   d-pad or left stick                directions
 *   Select and Start held for a second  quit (the Saturn has no Select)
 *   Select with R, L, right, left      save state, load state, next and
 *                                      previous slot (see pad_state_shift)
 */
#define _DEFAULT_SOURCE

#include "gamepad.h"
#include "hal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_PADS 8

static const int abs_code[PAD_ABS] = { ABS_X, ABS_Y, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y };
enum { AX, AY, AZ, ARZ, HX, HY };

typedef struct {
    int fd;
    int number;          /* N of /dev/input/eventN */
    pad_state_t s;
} pad_dev_t;

/* Opening every event device takes some 20 ms, so a thread of its own
 * looks for controllers and hands them over; the frame never waits. */
struct gamepads {
    pad_dev_t dev[MAX_PADS];     /* read by the caller only */
    int count;

    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool threaded, stop;
    pad_dev_t found[MAX_PADS];   /* opened by the thread, not yet taken */
    int nfound;
    int known[MAX_PADS * 2];     /* numbers open or waiting, under the lock */
    int nknown;
    double combo_since;          /* Select and Start held since then, 0 = not */
    bool quit;
    unsigned actions;            /* HAL_ACTION_* not yet handed over */
};

static bool key(const pad_state_t *s, int code)
{
    return code >= 0 && code < 0x300 && (s->keys[code >> 3] >> (code & 7) & 1);
}

void pad_state_event(pad_state_t *s, int type, int code, int value)
{
    if (type == EV_KEY && code >= 0 && code < 0x300) {
        if (value)
            s->keys[code >> 3] |= (u8)(1 << (code & 7));
        else
            s->keys[code >> 3] &= (u8)~(1 << (code & 7));
    } else if (type == EV_ABS) {
        for (int i = 0; i < PAD_ABS; i++)
            if (abs_code[i] == code) {
                s->value[i] = value;
                s->live[i] = true;
            }
    }
}

/* Sticks and hats count only once they have sent an event: the receiver
 * of a wireless controller that is switched off or asleep reports them at
 * 0 and the hat up, which read as left and up held, and some games then
 * ignore the other buttons (Sentimental Graffiti's menu). */

/* -1, 0 or 1: a stick counts once it is half way out */
static int stick(const pad_state_t *s, int i)
{
    if (!s->has_abs[i] || !s->live[i] || s->max[i] <= s->min[i])
        return 0;
    int centre = s->min[i] + (s->max[i] - s->min[i]) / 2, half = (s->max[i] - s->min[i]) / 4;
    return s->value[i] < centre - half ? -1 : s->value[i] > centre + half ? 1 : 0;
}

static int hat(const pad_state_t *s, int i)
{
    return !s->has_abs[i] || !s->live[i] ? 0 : s->value[i] < 0 ? -1 : s->value[i] > 0 ? 1 : 0;
}

/* an analog trigger counts once it is half way from where it rests */
static bool trigger(const pad_state_t *s, int i)
{
    if (!s->has_abs[i] || s->max[i] <= s->rest[i])
        return false;
    return s->value[i] - s->rest[i] > (s->max[i] - s->rest[i]) / 2;
}

unsigned pad_state_shift(pad_state_t *s, u16 *bits)
{
    u16 down = (u16)~*bits;
    if (!key(s, BTN_SELECT)) {
        s->shifted &= down;
        *bits |= s->shifted;
        return 0;
    }
    u16 fresh = (u16)(down & ~s->shifted);
    s->shifted = down;
    *bits = 0xFFFF;
    unsigned a = 0;
    if (fresh & 0x0080) a |= HAL_ACTION_SAVE_STATE; /* R */
    if (fresh & 0x0008) a |= HAL_ACTION_LOAD_STATE; /* L */
    if (fresh & 0x8000) a |= HAL_ACTION_NEXT_SLOT;  /* right */
    if (fresh & 0x4000) a |= HAL_ACTION_PREV_SLOT;  /* left */
    return a;
}

u16 pad_state_bits(const pad_state_t *s)
{
    int x = hat(s, HX), y = hat(s, HY);
    if (key(s, BTN_DPAD_LEFT)) x = -1;
    if (key(s, BTN_DPAD_RIGHT)) x = 1;
    if (key(s, BTN_DPAD_UP)) y = -1;
    if (key(s, BTN_DPAD_DOWN)) y = 1;
    if (!x) x = stick(s, AX);
    if (!y) y = stick(s, AY);

    int west = s->swap_xy ? BTN_NORTH : BTN_WEST, north = s->swap_xy ? BTN_WEST : BTN_NORTH;
    u16 down = 0;
    if (x > 0) down |= 1 << 15;
    if (x < 0) down |= 1 << 14;
    if (y > 0) down |= 1 << 13;
    if (y < 0) down |= 1 << 12;
    if (key(s, BTN_START)) down |= 1 << 11;
    if (key(s, west)) down |= 1 << 10;              /* A */
    if (key(s, BTN_EAST)) down |= 1 << 9;           /* C */
    if (key(s, BTN_SOUTH)) down |= 1 << 8;          /* B */
    if (key(s, BTN_TR2) || (!s->has_tr2 && trigger(s, ARZ))) down |= 1 << 7;  /* R */
    if (key(s, BTN_TL)) down |= 1 << 6;             /* X */
    if (key(s, north)) down |= 1 << 5;              /* Y */
    if (key(s, BTN_TR)) down |= 1 << 4;             /* Z */
    if (key(s, BTN_TL2) || (!s->has_tl2 && trigger(s, AZ))) down |= 1 << 3;   /* L */
    return (u16)~down;
}

/* 0 to 255 over a stick's range, 128 in the middle and when it is not there */
static u8 stick_value(const pad_state_t *s, int i)
{
    if (!s->has_abs[i] || !s->live[i] || s->max[i] <= s->min[i])
        return 128;
    long v = (long)(s->value[i] - s->min[i]) * 255 / (s->max[i] - s->min[i]);
    return (u8)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* 0 at rest to 255 fully in; a digital trigger is one or the other */
static u8 trigger_value(const pad_state_t *s, int i, int button)
{
    if (key(s, button))
        return 255;
    if (!s->has_abs[i] || s->max[i] <= s->rest[i])
        return 0;
    long v = (long)(s->value[i] - s->rest[i]) * 255 / (s->max[i] - s->rest[i]);
    return (u8)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* the multi-controller's analog mode: stick X and Y, then R and L */
void pad_state_analog(const pad_state_t *s, u8 out[4])
{
    out[0] = stick_value(s, AX);
    out[1] = stick_value(s, AY);
    out[2] = trigger_value(s, ARZ, BTN_TR2);
    out[3] = trigger_value(s, AZ, BTN_TL2);
}

/* ---- devices -------------------------------------------------------------- */

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

#define HAS_BIT(bits, n) ((bits)[(n) / 8] >> ((n) % 8) & 1)

/* Reads the whole state again: at the start, and when the kernel dropped
 * events because they were not read in time. */
static void sync_state(pad_dev_t *d)
{
    ioctl(d->fd, EVIOCGKEY(sizeof d->s.keys), d->s.keys);
    for (int i = 0; i < PAD_ABS; i++) {
        struct input_absinfo ai;
        if (d->s.has_abs[i] && ioctl(d->fd, EVIOCGABS(abs_code[i]), &ai) == 0)
            d->s.value[i] = ai.value;
    }
}

/* Opens eventN when it is a controller; false otherwise. */
static bool try_open(pad_dev_t *d, int number)
{
    char path[32];
    snprintf(path, sizeof path, "/dev/input/event%d", number);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    u8 keys[0x300 / 8] = { 0 }, abs[(ABS_MAX + 8) / 8] = { 0 };
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 || !HAS_BIT(keys, BTN_SOUTH)) {
        close(fd);
        return false;
    }
    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);

    memset(d, 0, sizeof *d);
    d->fd = fd;
    d->number = number;
    d->s.has_tl2 = HAS_BIT(keys, BTN_TL2);
    d->s.has_tr2 = HAS_BIT(keys, BTN_TR2);
    for (int i = 0; i < PAD_ABS; i++) {
        struct input_absinfo ai;
        if (HAS_BIT(abs, abs_code[i]) && ioctl(fd, EVIOCGABS(abs_code[i]), &ai) == 0) {
            d->s.has_abs[i] = true;
            d->s.min[i] = ai.minimum;
            d->s.max[i] = ai.maximum;
            d->s.rest[i] = ai.value;  /* where an analog trigger rests */
        }
    }
    char name[128] = "";
    struct input_id id;
    ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
    /* the Xbox driver, and the virtual pad Steam makes after it, report
     * the left face button as BTN_X, which has the code of BTN_NORTH */
    if (ioctl(fd, EVIOCGID, &id) == 0 && (id.vendor == 0x045E || id.vendor == 0x28DE))
        d->s.swap_xy = true;
    if (strstr(name, "X-Box") || strstr(name, "Xbox") || strstr(name, "XBOX"))
        d->s.swap_xy = true;
    sync_state(d);
    fprintf(stderr, "controller: %s (event%d)\n", name, number);
    return true;
}

static void forget(gamepads_t *g, int number)
{
    for (int i = 0; i < g->nknown; i++)
        if (g->known[i] == number) {
            g->known[i] = g->known[--g->nknown];
            break;
        }
}

static void drop(gamepads_t *g, int i)
{
    fprintf(stderr, "controller: event%d gone\n", g->dev[i].number);
    close(g->dev[i].fd);
    if (g->threaded) {
        pthread_mutex_lock(&g->lock);
        forget(g, g->dev[i].number);
        pthread_mutex_unlock(&g->lock);
    }
    g->dev[i] = g->dev[--g->count];
}

static void scan(gamepads_t *g)
{
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return;
    struct dirent *e;
    while ((e = readdir(dir))) {
        int n;
        char end;
        if (sscanf(e->d_name, "event%d%c", &n, &end) != 1)
            continue;
        pthread_mutex_lock(&g->lock);
        bool have = g->nknown == MAX_PADS * 2 || g->nfound == MAX_PADS;
        for (int i = 0; i < g->nknown; i++)
            have |= g->known[i] == n;
        pthread_mutex_unlock(&g->lock);
        pad_dev_t d;
        if (have || !try_open(&d, n))
            continue;
        pthread_mutex_lock(&g->lock);
        g->found[g->nfound++] = d;
        g->known[g->nknown++] = n;
        pthread_mutex_unlock(&g->lock);
    }
    closedir(dir);
}

/* Looks at the directory twice a second and opens new devices only when
 * it changed, for three seconds: the access rights come a moment after
 * the device node. */
static void *scan_thread(void *arg)
{
    gamepads_t *g = arg;
    struct timespec mtime = { 0, 0 };
    double retry_until = 0;
    pthread_mutex_lock(&g->lock);
    while (!g->stop) {
        pthread_mutex_unlock(&g->lock);
        double t = now_s();
        struct stat st;
        if (stat("/dev/input", &st) == 0 &&
            (st.st_mtim.tv_sec != mtime.tv_sec || st.st_mtim.tv_nsec != mtime.tv_nsec)) {
            mtime = st.st_mtim;
            retry_until = t + 3.0;
        }
        if (t < retry_until)
            scan(g);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 500000000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        pthread_mutex_lock(&g->lock);
        if (!g->stop)
            pthread_cond_timedwait(&g->cond, &g->lock, &until);
    }
    pthread_mutex_unlock(&g->lock);
    return NULL;
}

gamepads_t *gamepads_open(void)
{
    gamepads_t *g = calloc(1, sizeof *g);
    if (!g)
        return NULL;
    if (pthread_mutex_init(&g->lock, NULL))
        return g;  /* no controllers, but the keyboard still works */
    if (pthread_cond_init(&g->cond, NULL)) {
        pthread_mutex_destroy(&g->lock);
        return g;
    }
    if (pthread_create(&g->thread, NULL, scan_thread, g)) {
        pthread_cond_destroy(&g->cond);
        pthread_mutex_destroy(&g->lock);
        return g;
    }
    g->threaded = true;
    return g;
}

void gamepads_close(gamepads_t *g)
{
    if (!g)
        return;
    if (g->threaded) {
        pthread_mutex_lock(&g->lock);
        g->stop = true;
        pthread_cond_signal(&g->cond);
        pthread_mutex_unlock(&g->lock);
        pthread_join(g->thread, NULL);
        pthread_cond_destroy(&g->cond);
        pthread_mutex_destroy(&g->lock);
        for (int i = 0; i < g->nfound; i++)
            close(g->found[i].fd);
    }
    for (int i = 0; i < g->count; i++)
        close(g->dev[i].fd);
    free(g);
}

int gamepads_poll(gamepads_t *g, u16 *all, u16 pad[2], u8 analog[2][4])
{
    *all = pad[0] = pad[1] = 0xFFFF;
    for (int p = 0; p < 2; p++) {
        analog[p][0] = analog[p][1] = 128;
        analog[p][2] = analog[p][3] = 0;
    }
    if (!g)
        return 0;
    /* take what the thread found; trylock, so the frame never waits */
    if (g->threaded && !pthread_mutex_trylock(&g->lock)) {
        while (g->nfound && g->count < MAX_PADS)
            g->dev[g->count++] = g->found[--g->nfound];
        pthread_mutex_unlock(&g->lock);
    }

    for (int i = 0; i < g->count; i++) {
        pad_dev_t *d = &g->dev[i];
        struct input_event ev[64];
        bool gone = false;
        for (;;) {
            ssize_t n = read(d->fd, ev, sizeof ev);
            if (n < 0) {
                gone = errno != EAGAIN && errno != EINTR;
                break;
            }
            if (n == 0)
                break;
            for (size_t k = 0; k < (size_t)n / sizeof *ev; k++) {
                if (ev[k].type == EV_SYN && ev[k].code == SYN_DROPPED)
                    sync_state(d);
                else
                    pad_state_event(&d->s, ev[k].type, ev[k].code, ev[k].value);
            }
            if ((size_t)n < sizeof ev)
                break;
        }
        if (gone) {
            drop(g, i--);
            continue;
        }
        u16 bits = pad_state_bits(&d->s);
        g->actions |= pad_state_shift(&d->s, &bits);
        *all &= bits;
        if (i < 2) {
            pad[i] = bits;
            pad_state_analog(&d->s, analog[i]);
        }
    }
    bool combo = false;
    for (int i = 0; i < g->count; i++)
        combo |= key(&g->dev[i].s, BTN_SELECT) && key(&g->dev[i].s, BTN_START);
    if (!combo) {
        g->combo_since = 0;
    } else {
        double t = now_s();
        if (!g->combo_since)
            g->combo_since = t;
        else if (t - g->combo_since >= 1.0)
            g->quit = true;
    }
    return g->count;
}

bool gamepads_quit(const gamepads_t *g)
{
    return g && g->quit;
}

unsigned gamepads_actions(gamepads_t *g)
{
    if (!g)
        return 0;
    unsigned a = g->actions;
    g->actions = 0;
    return a;
}
