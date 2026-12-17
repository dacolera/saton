/* Window, keyboard and controllers for Linux, speaking the X11 wire protocol straight to
 * the server socket (no Xlib, no extensions). Frames go out with plain
 * PutImage requests, scaled in software to the window size. */
#define _POSIX_C_SOURCE 200809L

#include "hal.h"
#include "types.h"
#include "gamepad.h"
#include "vulkan.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum { OP_CREATE_WINDOW = 1, OP_MAP_WINDOW = 8, OP_INTERN_ATOM = 16, OP_CHANGE_PROPERTY = 18,
       OP_CREATE_PIXMAP = 53, OP_FREE_PIXMAP = 54, OP_CREATE_GC = 55, OP_PUT_IMAGE = 72,
       OP_QUERY_EXTENSION = 98, OP_GET_KEYBOARD_MAPPING = 101 };
/* minor opcodes of the RENDER extension */
enum { RENDER_QUERY_VERSION = 0, RENDER_QUERY_PICT_FORMATS = 1, RENDER_CREATE_PICTURE = 4,
       RENDER_FREE_PICTURE = 7, RENDER_COMPOSITE = 8, RENDER_SET_PICTURE_TRANSFORM = 28 };

enum { EV_ERROR = 0, EV_REPLY = 1, EV_KEY_PRESS = 2, EV_KEY_RELEASE = 3,
       EV_CONFIGURE = 22, EV_CLIENT_MESSAGE = 33 };

enum { ATOM_ATOM = 4, ATOM_STRING = 31, ATOM_WM_NAME = 39 };

#define KEYSYM_LEFT   0xFF51
#define KEYSYM_UP     0xFF52
#define KEYSYM_RIGHT  0xFF53
#define KEYSYM_DOWN   0xFF54
#define KEYSYM_RETURN 0xFF0D
#define KEYSYM_ESCAPE 0xFF1B
#define KEYSYM_F2     0xFFBF
#define KEYSYM_F4     0xFFC1
#define KEYSYM_F6     0xFFC3
#define KEYSYM_F7     0xFFC4

struct hal_video {
    int  fd;
    u32  id_base, id_next;
    u32  win, gc, root;
    u32  wm_protocols, wm_delete;
    u32  max_request;       /* bytes */
    int  width, height;
    u32  keysym[256];       /* by keycode */
    u32 *scaled;
    int  scaled_cap;
    /* RENDER extension: the server scales the picture, so only the small
     * frame travels through the socket. 0 when it is not available. */
    u8   render;            /* major opcode */
    u32  render_format;     /* picture format of a 24 bit deep drawable */
    u32  pixmap, src_pic, dst_pic;
    int  pix_w, pix_h;
    u16  pad;               /* Saturn digital pad, active low */
    u8   kb[32];            /* keys held, by Saturn keyboard code */
    bool kb_whole;          /* the keyboard is the game's: Esc does not quit */
    bool quit;
    unsigned actions;       /* HAL_ACTION_* from the keyboard, not yet handed over */
    u8   in[4096];          /* bytes read ahead of the event parser */
    int  in_len;
    struct timespec next_frame;
    bool clock_started;
    bool awake;                /* waiting for frames without sleeping, see hal_video_wait_frame */
    vkp_t *vk;                 /* frames go through Vulkan when it works */
    bool fill, sharp;          /* see hal_video_view */
    gamepads_t *pads;          /* controllers, read straight from the kernel */
    int  light;                /* light frames in a row while awake */

    /* Scaling a frame and sending it to the server takes several
     * milliseconds on a large screen, so a second thread does it. After
     * the window is open that thread is the only one that writes to the
     * socket; the main thread only reads events. */
    pthread_t       thread;
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    bool threaded, stop, have;
    u32 *frame, *work;      /* newest frame waiting; frame being sent */
    int  frame_w, frame_h;
};

/* ---- little endian packing ---------------------------------------------- */

static void put16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static u32  get16(const u8 *p)  { return p[0] | ((u32)p[1] << 8); }
static u32  get32(const u8 *p)  { return p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

static bool send_all(hal_video_t *w, const void *buf, size_t len)
{
    const u8 *p = buf;
    while (len) {
        ssize_t n = write(w->fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) { /* socket full: wait for the server to drain it */
                struct pollfd pfd = { w->fd, POLLOUT, 0 };
                poll(&pfd, 1, 1000);
                continue;
            }
            w->quit = true;
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool recv_all(hal_video_t *w, void *buf, size_t len)
{
    u8 *p = buf;
    while (len) {
        ssize_t n = read(w->fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { w->quit = true; return false; }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

/* ---- events ----------------------------------------------------------------- */

/* Saturn keyboard codes (ST-TECH-45) by Linux key code, which is the X
 * key code less 8: where the key is, whatever the layout. 0 = none. */
static const u8 saturn_key[128] = {
    [1] = 0x76,                                     /* Esc */
    [2] = 0x16, [3] = 0x1E, [4] = 0x26, [5] = 0x25, [6] = 0x2E, /* 1-5 */
    [7] = 0x36, [8] = 0x3D, [9] = 0x3E, [10] = 0x46, [11] = 0x45, /* 6-0 */
    [12] = 0x4E, [13] = 0x55, [14] = 0x66, [15] = 0x0D, /* - ^ Back Tab */
    [16] = 0x15, [17] = 0x1D, [18] = 0x24, [19] = 0x2D, [20] = 0x2C, /* Q-T */
    [21] = 0x35, [22] = 0x3C, [23] = 0x43, [24] = 0x44, [25] = 0x4D, /* Y-P */
    [26] = 0x54, [27] = 0x5B, [28] = 0x5A, [29] = 0x14, /* @ [ Enter Ctrl */
    [30] = 0x1C, [31] = 0x1B, [32] = 0x23, [33] = 0x2B, [34] = 0x34, /* A-G */
    [35] = 0x33, [36] = 0x3B, [37] = 0x42, [38] = 0x4B, /* H-L */
    [39] = 0x4C, [40] = 0x52, [42] = 0x12, [43] = 0x5D, /* ; : Shift ] */
    [44] = 0x1A, [45] = 0x22, [46] = 0x21, [47] = 0x2A, [48] = 0x32, /* Z-B */
    [49] = 0x31, [50] = 0x3A, [51] = 0x41, [52] = 0x49, [53] = 0x4A, /* N M , . / */
    [54] = 0x59, [56] = 0x11, [57] = 0x29, [58] = 0x58, /* Shift Alt Space Caps */
    [59] = 0x05, [60] = 0x06, [61] = 0x04, [62] = 0x0C, [63] = 0x03, /* F1-F5 */
    [64] = 0x0B, [65] = 0x83, [66] = 0x0A, [67] = 0x01, [68] = 0x09, /* F6-F10 */
    [69] = 0x77, [70] = 0x7E, [87] = 0x78, [88] = 0x07, /* Num Scroll F11 F12 */
    [89] = 0x51, [96] = 0x5A, [97] = 0x18, [99] = 0x84, /* _ KPEnter Ctrl Print */
    [100] = 0x17, [102] = 0x87, [103] = 0x89, [104] = 0x8B, /* Alt Home Up PgUp */
    [105] = 0x86, [106] = 0x8D, [107] = 0x88, [108] = 0x8A, /* Left Right End Down */
    [109] = 0x8C, [110] = 0x81, [111] = 0x85, [119] = 0x82, /* PgDn Ins Del Pause */
    [124] = 0x6A,                                   /* Yen */
};

static void set_key(hal_video_t *w, u8 xcode, bool down)
{
    u8 k = xcode >= 8 && xcode - 8 < 128 ? saturn_key[xcode - 8] : 0;
    if (!k)
        return;
    if (down) w->kb[k >> 3] |= (u8)(1u << (k & 7));
    else      w->kb[k >> 3] &= (u8)~(1u << (k & 7));
}

static void set_button(hal_video_t *w, u32 keysym, bool down)
{
    u16 bit = 0;

    if (keysym >= 'A' && keysym <= 'Z')
        keysym += 'a' - 'A';
    switch (keysym) {
    case KEYSYM_RIGHT:  bit = 0x8000; break;
    case KEYSYM_LEFT:   bit = 0x4000; break;
    case KEYSYM_DOWN:   bit = 0x2000; break;
    case KEYSYM_UP:     bit = 0x1000; break;
    case KEYSYM_RETURN: bit = 0x0800; break; /* Start */
    case 'z':           bit = 0x0400; break; /* A */
    case 'c':           bit = 0x0200; break; /* C */
    case 'x':           bit = 0x0100; break; /* B */
    case 'w':           bit = 0x0080; break; /* R */
    case 'a':           bit = 0x0040; break; /* X */
    case 's':           bit = 0x0020; break; /* Y */
    case 'd':           bit = 0x0010; break; /* Z */
    case 'q':           bit = 0x0008; break; /* L */
    case KEYSYM_ESCAPE: if (down && !w->kb_whole) w->quit = true; return;
    /* with the Saturn keyboard on a port these keys are the game's */
    case KEYSYM_F2: if (down && !w->kb_whole) w->actions |= HAL_ACTION_SAVE_STATE; return;
    case KEYSYM_F4: if (down && !w->kb_whole) w->actions |= HAL_ACTION_LOAD_STATE; return;
    case KEYSYM_F6: if (down && !w->kb_whole) w->actions |= HAL_ACTION_PREV_SLOT; return;
    case KEYSYM_F7: if (down && !w->kb_whole) w->actions |= HAL_ACTION_NEXT_SLOT; return;
    default:            return;
    }
    if (down) w->pad &= (u16)~bit;
    else      w->pad |= bit;
}

static void handle_event(hal_video_t *w, const u8 *ev)
{
    switch (ev[0] & 0x7F) {
    case EV_ERROR:
        fprintf(stderr, "[x11] server error %u on request %u\n", ev[1], ev[10]);
        break;
    case EV_KEY_PRESS:
    case EV_KEY_RELEASE:
        set_button(w, w->keysym[ev[1]], (ev[0] & 0x7F) == EV_KEY_PRESS);
        set_key(w, ev[1], (ev[0] & 0x7F) == EV_KEY_PRESS);
        break;
    case EV_CONFIGURE:
        w->width = (int)get16(ev + 20);
        w->height = (int)get16(ev + 22);
        break;
    case EV_CLIENT_MESSAGE:
        if (get32(ev + 8) == w->wm_protocols && get32(ev + 12) == w->wm_delete)
            w->quit = true;
        break;
    }
}

/* Waits for the reply to a request just sent; events that arrive first are
 * handled on the way. Returns a malloc'd buffer with the whole reply. */
static u8 *wait_reply(hal_video_t *w, u32 *len)
{
    for (;;) {
        u8 head[32];
        if (!recv_all(w, head, 32))
            return NULL;
        if (head[0] == EV_REPLY) {
            u32 extra = get32(head + 4) * 4;
            u8 *buf = malloc(32 + extra);
            if (!buf) return NULL;
            memcpy(buf, head, 32);
            if (extra && !recv_all(w, buf + 32, extra)) { free(buf); return NULL; }
            *len = 32 + extra;
            return buf;
        }
        handle_event(w, head);
        if (head[0] == EV_ERROR)
            return NULL;
    }
}

static u32 intern_atom(hal_video_t *w, const char *name)
{
    u8 req[64] = { 0 };
    size_t n = strlen(name), total = 8 + ((n + 3) & ~(size_t)3);
    u32 len, atom = 0;

    req[0] = OP_INTERN_ATOM;
    put16(req + 2, (u32)(total / 4));
    put16(req + 4, (u32)n);
    memcpy(req + 8, name, n);
    if (!send_all(w, req, total))
        return 0;
    u8 *rep = wait_reply(w, &len);
    if (rep) atom = get32(rep + 8);
    free(rep);
    return atom;
}

/* ---- connection ---------------------------------------------------------------- */

/* Finds the MIT-MAGIC-COOKIE-1 for this display in the Xauthority file. */
static int read_cookie(int display, u8 cookie[16])
{
    char path[1024];
    const char *env = getenv("XAUTHORITY"), *home = getenv("HOME");
    char want[16];
    int found = 0;

    if (env) snprintf(path, sizeof path, "%s", env);
    else     snprintf(path, sizeof path, "%s/.Xauthority", home ? home : "");
    snprintf(want, sizeof want, "%d", display);

    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    for (;;) {
        u8 hdr[2], field[4][256];
        size_t flen[4];
        if (fread(hdr, 1, 2, f) != 2) /* family */
            break;
        bool ok = true;
        for (int i = 0; i < 4 && ok; i++) { /* address, number, name, data */
            u8 l[2];
            if (fread(l, 1, 2, f) != 2) { ok = false; break; }
            flen[i] = ((size_t)l[0] << 8) | l[1];
            if (flen[i] > 255 || fread(field[i], 1, flen[i], f) != flen[i]) ok = false;
        }
        if (!ok)
            break;
        bool number_ok = flen[1] == 0 || (flen[1] == strlen(want) && !memcmp(field[1], want, flen[1]));
        if (number_ok && flen[2] == 18 && !memcmp(field[2], "MIT-MAGIC-COOKIE-1", 18) && flen[3] == 16) {
            memcpy(cookie, field[3], 16);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

static bool x_connect(hal_video_t *w, char *err, size_t errcap)
{
    const char *env = getenv("DISPLAY");
    const char *colon = env ? strchr(env, ':') : NULL;
    int display = colon ? atoi(colon + 1) : 0;
    struct sockaddr_un addr;
    u8 cookie[16], req[12 + 20 + 16] = { 0 }, head[8];
    int have_cookie;

    if (!colon) { snprintf(err, errcap, "DISPLAY is not set"); return false; }

    w->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "/tmp/.X11-unix/X%d", display);
    if (w->fd < 0 || connect(w->fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        snprintf(err, errcap, "cannot connect to the X server at %s", addr.sun_path);
        return false;
    }

    have_cookie = read_cookie(display, cookie);
    req[0] = 'l'; /* little endian */
    put16(req + 2, 11);
    put16(req + 6, have_cookie ? 18 : 0);
    put16(req + 8, have_cookie ? 16 : 0);
    if (have_cookie) {
        memcpy(req + 12, "MIT-MAGIC-COOKIE-1", 18);
        memcpy(req + 32, cookie, 16);
    }
    if (!send_all(w, req, have_cookie ? sizeof req : 12) || !recv_all(w, head, 8)) {
        snprintf(err, errcap, "X server closed the connection");
        return false;
    }

    u32 extra = get16(head + 6) * 4;
    u8 *setup = malloc(extra + 1);
    if (!setup || !recv_all(w, setup, extra)) {
        free(setup);
        snprintf(err, errcap, "short reply from the X server");
        return false;
    }
    if (head[0] != 1) {
        snprintf(err, errcap, "X server refused the connection: %.*s", (int)head[1], (char *)setup);
        free(setup);
        return false;
    }

    w->id_base = get32(setup + 4);
    w->id_next = 1;
    u32 vendor_len = get16(setup + 16);
    w->max_request = get16(setup + 18) * 4;
    unsigned nformats = setup[21];
    unsigned min_key = setup[26], max_key = setup[27];
    const u8 *formats = setup + 32 + ((vendor_len + 3) & ~3u);
    const u8 *screen = formats + nformats * 8;
    unsigned root_depth = screen[38], bpp = 0;

    w->root = get32(screen);
    for (unsigned i = 0; i < nformats; i++)
        if (formats[i * 8] == root_depth)
            bpp = formats[i * 8 + 1];
    bool lsb = setup[22] == 0;
    free(setup);
    if (root_depth != 24 || bpp != 32 || !lsb) {
        snprintf(err, errcap, "unsupported screen format (depth %u, %u bits per pixel)", root_depth, bpp);
        return false;
    }

    /* keyboard mapping: keycode -> first keysym */
    u8 km[8] = { OP_GET_KEYBOARD_MAPPING, 0, 2, 0, (u8)min_key, (u8)(max_key - min_key + 1), 0, 0 };
    u32 len;
    if (!send_all(w, km, sizeof km))
        return false;
    u8 *rep = wait_reply(w, &len);
    if (rep) {
        unsigned per = rep[1];
        for (unsigned k = min_key; k <= max_key && per; k++) {
            size_t off = 32 + (size_t)(k - min_key) * per * 4;
            if (off + 4 <= len)
                w->keysym[k] = get32(rep + off);
        }
        free(rep);
    }
    return true;
}

#define FRAME_MAX_PIXELS (1024 * 1024)

/* Looks for the RENDER extension and for the picture format that matches
 * the screen (24 bits deep, 8 bits per colour, no alpha). */
static void render_setup(hal_video_t *w)
{
    static const char name[] = "RENDER";
    u8 req[16] = { 0 };
    u32 len;

    req[0] = OP_QUERY_EXTENSION;
    put16(req + 2, 4);
    put16(req + 4, 6);
    memcpy(req + 8, name, 6);
    if (!send_all(w, req, 16))
        return;
    u8 *rep = wait_reply(w, &len);
    u8 major = rep && rep[8] ? rep[9] : 0;
    free(rep);
    if (!major)
        return;

    memset(req, 0, sizeof req);
    req[0] = major;
    req[1] = RENDER_QUERY_VERSION;
    put16(req + 2, 3);
    put32(req + 8, 11); /* minor version we know about; transforms need 0.6 */
    if (!send_all(w, req, 12))
        return;
    rep = wait_reply(w, &len);
    bool recent = rep && (get32(rep + 8) > 0 || get32(rep + 12) >= 6);
    free(rep);
    if (!recent)
        return;

    memset(req, 0, sizeof req);
    req[0] = major;
    req[1] = RENDER_QUERY_PICT_FORMATS;
    put16(req + 2, 1);
    if (!send_all(w, req, 4))
        return;
    rep = wait_reply(w, &len);
    if (!rep)
        return;
    u32 count = get32(rep + 8);
    for (u32 i = 0; i < count && 32 + (i + 1) * 28 <= len; i++) {
        const u8 *f = rep + 32 + i * 28;
        /* direct colour, depth 24, red at bit 16, green at 8, blue at 0, no alpha */
        if (f[4] == 1 && f[5] == 24 && get16(f + 8) == 16 && get16(f + 10) == 0xFF &&
            get16(f + 12) == 8 && get16(f + 14) == 0xFF && get16(f + 16) == 0 &&
            get16(f + 18) == 0xFF && get16(f + 22) == 0) {
            w->render_format = get32(f);
            break;
        }
    }
    free(rep);
    if (w->render_format)
        w->render = major;
}

static void render_create_picture(hal_video_t *w, u32 picture, u32 drawable)
{
    u8 req[20] = { 0 };
    req[0] = w->render;
    req[1] = RENDER_CREATE_PICTURE;
    put16(req + 2, 5);
    put32(req + 4, picture);
    put32(req + 8, drawable);
    put32(req + 12, w->render_format);
    send_all(w, req, 20);
}

static void *present_thread(void *arg);

/* ---- public interface ------------------------------------------------------------ */

hal_video_t *hal_video_open(const char *title, int width, int height, bool fullscreen, char *err, size_t errcap)
{
    hal_video_t *w = calloc(1, sizeof *w);
    u8 req[64];
    size_t n;

    if (!w) { snprintf(err, errcap, "out of memory"); return NULL; }
    w->fd = -1;
    w->pad = 0xFFFF;
    w->sharp = true;
    w->width = width;
    w->height = height;
    if (!x_connect(w, err, errcap)) {
        hal_video_close(w);
        return NULL;
    }
    w->win = w->id_base | w->id_next++;
    w->gc = w->id_base | w->id_next++;

    /* CreateWindow: black background, key and structure events */
    memset(req, 0, sizeof req);
    req[0] = OP_CREATE_WINDOW;
    put16(req + 2, 10);
    put32(req + 4, w->win);
    put32(req + 8, w->root);
    put16(req + 16, (u32)width);
    put16(req + 18, (u32)height);
    put16(req + 22, 1);            /* InputOutput */
    put32(req + 28, 0x0802);       /* background pixel, event mask */
    put32(req + 32, 0);
    put32(req + 36, 0x00020003);   /* StructureNotify, KeyPress, KeyRelease */
    send_all(w, req, 40);

    /* window title */
    n = strlen(title);
    if (n > 32) n = 32;
    memset(req, 0, sizeof req);
    req[0] = OP_CHANGE_PROPERTY;
    put16(req + 2, (u32)(6 + (n + 3) / 4));
    put32(req + 4, w->win);
    put32(req + 8, ATOM_WM_NAME);
    put32(req + 12, ATOM_STRING);
    req[16] = 8;
    put32(req + 20, (u32)n);
    memcpy(req + 24, title, n);
    send_all(w, req, 24 + ((n + 3) & ~(size_t)3));

    /* ask the window manager to tell us about the close button */
    w->wm_protocols = intern_atom(w, "WM_PROTOCOLS");
    w->wm_delete = intern_atom(w, "WM_DELETE_WINDOW");
    memset(req, 0, sizeof req);
    req[0] = OP_CHANGE_PROPERTY;
    put16(req + 2, 7);
    put32(req + 4, w->win);
    put32(req + 8, w->wm_protocols);
    put32(req + 12, ATOM_ATOM);
    req[16] = 32;
    put32(req + 20, 1);
    put32(req + 24, w->wm_delete);
    send_all(w, req, 28);

    /* full screen: a hint the window manager reads when the window is mapped */
    if (fullscreen) {
        u32 state = intern_atom(w, "_NET_WM_STATE");
        u32 full = intern_atom(w, "_NET_WM_STATE_FULLSCREEN");
        memset(req, 0, sizeof req);
        req[0] = OP_CHANGE_PROPERTY;
        put16(req + 2, 7);
        put32(req + 4, w->win);
        put32(req + 8, state);
        put32(req + 12, ATOM_ATOM);
        req[16] = 32;
        put32(req + 20, 1);
        put32(req + 24, full);
        send_all(w, req, 28);
    }

    memset(req, 0, sizeof req);
    req[0] = OP_CREATE_GC;
    put16(req + 2, 4);
    put32(req + 4, w->gc);
    put32(req + 8, w->win);
    send_all(w, req, 16);

    render_setup(w);
    if (w->render) {
        w->pixmap = w->id_base | w->id_next++;
        w->src_pic = w->id_base | w->id_next++;
        w->dst_pic = w->id_base | w->id_next++;
        render_create_picture(w, w->dst_pic, w->win);
    }

    memset(req, 0, sizeof req);
    req[0] = OP_MAP_WINDOW;
    put16(req + 2, 2);
    put32(req + 4, w->win);
    send_all(w, req, 8);

    if (w->quit) {
        snprintf(err, errcap, "lost the X server while creating the window");
        hal_video_close(w);
        return NULL;
    }
    /* the GPU scales the picture and waits for the screen; SATON_VIDEO=x11
     * keeps the plain X11 path */
    const char *video = getenv("SATON_VIDEO");
    if (!video || strcmp(video, "x11")) {
        char name[300] = "", why[200] = "";
        w->vk = vkp_open(w->win, name, sizeof name, why, sizeof why);
        if (w->vk)
            fprintf(stderr, "video: Vulkan on %s\n", name);
        else
            fprintf(stderr, "video: X11 (Vulkan: %s)\n", why);
    } else {
        fprintf(stderr, "video: X11\n");
    }

    w->pads = gamepads_open();

    /* without the thread frames are simply sent from the caller */
    w->frame = malloc((size_t)FRAME_MAX_PIXELS * 4);
    w->work = malloc((size_t)FRAME_MAX_PIXELS * 4);
    if (w->frame && w->work && !pthread_mutex_init(&w->lock, NULL)) {
        if (!pthread_cond_init(&w->cond, NULL)) {
            if (!pthread_create(&w->thread, NULL, present_thread, w))
                w->threaded = true;
            else
                pthread_cond_destroy(&w->cond);
        }
        if (!w->threaded)
            pthread_mutex_destroy(&w->lock);
    }
    return w;
}

void hal_video_view(hal_video_t *w, bool fill, bool sharp)
{
    if (!w)
        return;
    pthread_mutex_lock(&w->lock);
    w->fill = fill;
    w->sharp = sharp;
    pthread_mutex_unlock(&w->lock);
}

void hal_video_close(hal_video_t *w)
{
    if (!w)
        return;
    if (w->threaded) {
        pthread_mutex_lock(&w->lock);
        w->stop = true;
        pthread_cond_signal(&w->cond);
        pthread_mutex_unlock(&w->lock);
        pthread_join(w->thread, NULL);
        pthread_mutex_destroy(&w->lock);
        pthread_cond_destroy(&w->cond);
    }
    vkp_close(w->vk);
    gamepads_close(w->pads);
    if (w->fd >= 0)
        close(w->fd);
    free(w->frame);
    free(w->work);
    free(w->scaled);
    free(w);
}

bool hal_input_poll(hal_video_t *w, hal_input_t *in)
{
    for (;;) {
        struct pollfd pfd = { w->fd, POLLIN, 0 };
        if (w->quit || poll(&pfd, 1, 0) <= 0 || !(pfd.revents & (POLLIN | POLLHUP)))
            break;
        ssize_t n = read(w->fd, w->in + w->in_len, sizeof w->in - (size_t)w->in_len);
        if (n <= 0) { w->quit = true; break; }
        w->in_len += (int)n;
        int used = 0;
        while (w->in_len - used >= 32) {
            handle_event(w, w->in + used);
            used += 32;
        }
        memmove(w->in, w->in + used, (size_t)(w->in_len - used));
        w->in_len -= used;
    }
    in->keys = w->pad;
    memcpy(in->kb, w->kb, sizeof in->kb);
    in->count = gamepads_poll(w->pads, &in->all, in->pad, in->analog);
    in->actions = w->actions | gamepads_actions(w->pads);
    w->actions = 0;
    if (gamepads_quit(w->pads))
        w->quit = true;
    return !w->quit;
}

void hal_input_keyboard(hal_video_t *w, bool whole)
{
    w->kb_whole = whole;
}

/* PutImage in strips that fit the server's request size limit. */
static void put_image(hal_video_t *w, u32 drawable, const u32 *pixels, int stride, int width, int height,
                      int dx, int dy)
{
    int rows_max = stride == width ? (int)((w->max_request - 24) / ((u32)width * 4)) : 1;

    if (rows_max < 1)
        return;
    for (int y = 0; y < height && !w->quit; y += rows_max) {
        int rows = height - y < rows_max ? height - y : rows_max;
        u8 req[24] = { 0 };
        req[0] = OP_PUT_IMAGE;
        req[1] = 2; /* ZPixmap */
        put16(req + 2, (u32)(6 + width * rows));
        put32(req + 4, drawable);
        put32(req + 8, w->gc);
        put16(req + 12, (u32)width);
        put16(req + 14, (u32)rows);
        put16(req + 16, (u32)dx);
        put16(req + 18, (u32)(dy + y));
        req[21] = 24; /* depth */
        send_all(w, req, 24);
        send_all(w, pixels + (size_t)y * (size_t)stride, (size_t)width * (size_t)rows * 4);
    }
}

/* The frame goes to a pixmap as it is and the server draws it on the
 * window through a transform that maps window pixels back to frame pixels. */
static void present_scaled_by_server(hal_video_t *w, const u32 *fb, int stride, int width, int height,
                                     int ox, int oy, int ww, int wh)
{
    u8 req[44];

    if (width != w->pix_w || height != w->pix_h) {
        if (w->pix_w) {
            memset(req, 0, sizeof req);
            req[0] = w->render;
            req[1] = RENDER_FREE_PICTURE;
            put16(req + 2, 2);
            put32(req + 4, w->src_pic);
            send_all(w, req, 8);
            memset(req, 0, sizeof req);
            req[0] = OP_FREE_PIXMAP;
            put16(req + 2, 2);
            put32(req + 4, w->pixmap);
            send_all(w, req, 8);
        }
        memset(req, 0, sizeof req);
        req[0] = OP_CREATE_PIXMAP;
        req[1] = 24;
        put16(req + 2, 4);
        put32(req + 4, w->pixmap);
        put32(req + 8, w->win);
        put16(req + 12, (u32)width);
        put16(req + 14, (u32)height);
        send_all(w, req, 16);
        render_create_picture(w, w->src_pic, w->pixmap);
        w->pix_w = width;
        w->pix_h = height;
    }
    put_image(w, w->pixmap, fb, stride, width, height, 0, 0);

    memset(req, 0, sizeof req);
    req[0] = w->render;
    req[1] = RENDER_SET_PICTURE_TRANSFORM;
    put16(req + 2, 11);
    put32(req + 4, w->src_pic);
    put32(req + 8, (u32)(((u64)width << 16) / (u32)ww));    /* 16.16, row by row */
    put32(req + 24, (u32)(((u64)height << 16) / (u32)wh));
    put32(req + 40, 1u << 16);
    send_all(w, req, 44);

    memset(req, 0, sizeof req);
    req[0] = w->render;
    req[1] = RENDER_COMPOSITE;
    put16(req + 2, 9);
    req[4] = 1; /* operator: source */
    put32(req + 8, w->src_pic);
    put32(req + 16, w->dst_pic);
    put16(req + 28, (u32)ox);
    put16(req + 30, (u32)oy);
    put16(req + 32, (u32)ww);
    put16(req + 34, (u32)wh);
    send_all(w, req, 36);
}

static void present_now(hal_video_t *w, const u32 *fb, int stride, int width, int height)
{
    int ww = w->width, wh = w->height, ox = 0, oy = 0;

    if (w->quit || width <= 0 || height <= 0 || ww <= 0 || wh <= 0)
        return;
    if (w->vk) {
        if (vkp_present(w->vk, fb, stride, width, height, ww, wh, w->fill, w->sharp))
            return;
        fprintf(stderr, "video: Vulkan stopped working, going on with X11\n");
        vkp_close(w->vk);
        w->vk = NULL;
    }
    /* the picture keeps the 4:3 shape of a television, centred, unless it
     * is to fill the window; the rest stays with its black background */
    if (w->fill) {
    } else if (ww * 3 > wh * 4) {
        ox = (ww - wh * 4 / 3) / 2;
        ww = wh * 4 / 3;
    } else {
        oy = (wh - ww * 3 / 4) / 2;
        wh = ww * 3 / 4;
    }
    if (ww <= 0 || wh <= 0)
        return;
    if (w->render) {
        present_scaled_by_server(w, fb, stride, width, height, ox, oy, ww, wh);
        return;
    }
    if (ww * wh > w->scaled_cap) {
        free(w->scaled);
        w->scaled = malloc((size_t)ww * (size_t)wh * 4);
        w->scaled_cap = w->scaled ? ww * wh : 0;
        if (!w->scaled)
            return;
    }

    /* nearest neighbour scaling to the window size */
    for (int y = 0, last = -1; y < wh; y++) {
        int sy = y * height / wh;
        const u32 *src = fb + (size_t)sy * (size_t)stride;
        u32 *dst = w->scaled + (size_t)y * (size_t)ww;
        if (sy == last) { /* same source line as the row above */
            memcpy(dst, dst - ww, (size_t)ww * 4);
            continue;
        }
        last = sy;
        /* 16.16 steps instead of a division for every pixel */
        u32 step = (u32)(((u64)width << 16) / (u32)ww), pos = 0;
        for (int x = 0; x < ww; x++, pos += step)
            dst[x] = src[pos >> 16];
    }
    put_image(w, w->win, w->scaled, ww, ww, wh, ox, oy);
}

static void *present_thread(void *arg)
{
    hal_video_t *w = arg;

    pthread_mutex_lock(&w->lock);
    while (!w->stop) {
        if (!w->have) {
            pthread_cond_wait(&w->cond, &w->lock);
            continue;
        }
        u32 *t = w->frame; w->frame = w->work; w->work = t;
        int fw = w->frame_w, fh = w->frame_h;
        w->have = false;
        pthread_mutex_unlock(&w->lock);
        present_now(w, w->work, fw, fw, fh);
        pthread_mutex_lock(&w->lock);
    }
    pthread_mutex_unlock(&w->lock);
    return NULL;
}

void hal_video_present(hal_video_t *w, const u32 *fb, int stride, int width, int height)
{
    if (!w->threaded || width <= 0 || height <= 0 || width * height > FRAME_MAX_PIXELS) {
        present_now(w, fb, stride, width, height);
        return;
    }
    /* hand the newest frame over; one that was still waiting is dropped */
    pthread_mutex_lock(&w->lock);
    for (int y = 0; y < height; y++)
        memcpy(w->frame + (size_t)y * (size_t)width, fb + (size_t)y * (size_t)stride, (size_t)width * 4);
    w->frame_w = width;
    w->frame_h = height;
    w->have = true;
    pthread_cond_signal(&w->cond);
    pthread_mutex_unlock(&w->lock);
}

int64_t hal_video_wait_frame(hal_video_t *w, long frame_ns)
{
    struct timespec now;

    /* the clock starts with the first frame, so what is set up after the
     * window opens (the sound, for one) does not count against it */
    if (!w->clock_started) {
        clock_gettime(CLOCK_MONOTONIC, &w->next_frame);
        w->clock_started = true;
    }
    w->next_frame.tv_nsec += frame_ns;
    while (w->next_frame.tv_nsec >= 1000000000L) {
        w->next_frame.tv_nsec -= 1000000000L;
        w->next_frame.tv_sec++;
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long late = (long long)(now.tv_sec - w->next_frame.tv_sec) * 1000000000LL +
                     (now.tv_nsec - w->next_frame.tv_nsec);
    if (late > 4 * (long long)frame_ns) {
        w->next_frame = now; /* far behind: give up on catching up */
        return late;
    }
    if (late >= 0) {
        w->awake = true;     /* a little behind: make it up on the next frames */
        w->light = 0;
        return late;
    }

    /* A processor that saves power lowers its clock while the thread
     * sleeps a good part of every frame, and the next heavy frame then
     * takes longer than it has. So after a frame that left less than a
     * third of its time the rest is waited out awake, and only a run of
     * light frames, each leaving more than half, goes back to sleeping. */
    long long left = -late;
    if (left * 10 < (long long)frame_ns * 3) {
        w->awake = true;
        w->light = 0;
    } else if (left * 100 > (long long)frame_ns * 55) {
        if (w->awake && ++w->light >= 30)
            w->awake = false;
    } else {
        w->light = 0;
    }
    if (w->awake) {
        do {
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
            clock_gettime(CLOCK_MONOTONIC, &now);
        } while (now.tv_sec < w->next_frame.tv_sec ||
                 (now.tv_sec == w->next_frame.tv_sec && now.tv_nsec < w->next_frame.tv_nsec));
        return 0;
    }
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &w->next_frame, NULL) == EINTR)
        ;
    return 0;
}
