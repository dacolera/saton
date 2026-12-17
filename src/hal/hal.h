#ifndef SATON_HAL_H
#define SATON_HAL_H

/* Hardware abstraction layer.
 *
 * Everything the emulator needs from the machine it runs on goes through
 * these functions, and each platform (src/platform/NAME) implements them.
 * The core in src/core only uses the memory, string and formatting parts
 * of the C library: no files, no clock, no threads of its own, no terminal.
 *
 * The first part is used by the core itself; the second part by the front
 * end that owns the main loop. */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- used by the core -------------------------------------------------- */

/* Files, read only, addressed by offset so that no position is shared. */
typedef struct hal_file hal_file_t;

/* On failure returns NULL and writes the reason to err. */
hal_file_t *hal_file_open(const char *path, char *err, size_t errcap);
int64_t hal_file_size(hal_file_t *f);
/* Reads exactly len bytes at offset; false when that is not possible. */
bool hal_file_read(hal_file_t *f, uint64_t offset, void *buf, size_t len);
/* Reads the whole file into memory now, so that later reads never wait on
 * the drive (a disc image on a spinning disk can take 100 ms a seek, more
 * over a network share). False when it could not: reads then go to the
 * file as before. */
bool hal_file_preload(hal_file_t *f);
void hal_file_close(hal_file_t *f);

/* Diagnostics for whoever is running the emulator; one line per call. */
void hal_log(const char *fmt, ...);

/* Local date and time, for the battery backed clock of the console. */
typedef struct hal_date {
    int year, month, day;      /* month 1-12, day 1-31 */
    int weekday;               /* 0 = Sunday */
    int hour, minute, second;
} hal_date_t;

void hal_date_now(hal_date_t *d);

/* Threads, for the work the core can hand to another processor. A
 * platform without them returns NULL from hal_thread_start and the core
 * does that work in line. */
typedef struct hal_thread hal_thread_t;

hal_thread_t *hal_thread_start(void (*fn)(void *arg), void *arg);
void hal_thread_join(hal_thread_t *t); /* waits for fn to return and frees t */
void hal_thread_yield(void);           /* lets another thread run */

/* Memory for code made while running. The same bytes may show up at two
 * addresses, one to write them at and one to run them from, for platforms
 * that do not allow both at once; elsewhere the two are the same. NULL
 * when the platform has no such memory, and the core then interprets. */
typedef struct hal_exec hal_exec_t;

hal_exec_t *hal_exec_alloc(size_t size, void **write, void **exec);
void hal_exec_free(hal_exec_t *m);

/* A counting semaphore: wait sleeps until there is a post to take. */
typedef struct hal_sem hal_sem_t;

hal_sem_t *hal_sem_create(void);
void hal_sem_post(hal_sem_t *s);
void hal_sem_wait(hal_sem_t *s);
void hal_sem_destroy(hal_sem_t *s);

/* ---- used by the front end --------------------------------------------- */

/* Called first thing in main, before any thread exists and before any
 * other HAL function: a platform that has to change its privileges or
 * prepare its directories does it here. Returns false when it cannot run. */
bool hal_platform_init(void);
void hal_platform_exit(void);
/* True once the system asked the program to stop (the session closing,
 * "exit game" in the Steam menu): the front end then quits as if Esc had
 * been pressed, and keeps what has to be kept. */
bool hal_quit_requested(void);

/* Where what lasts between runs is kept (the backup RAM): fills out with
 * the full path of file name there, making the directory if needed.
 * False when the platform has no such place. */
bool hal_data_path(const char *name, char *out, size_t cap);
/* Replaces the file at path with len bytes, all or nothing: a crash in the
 * middle leaves the old file. */
bool hal_file_save(const char *path, const void *buf, size_t len);

/* A screen to show frames on, with the events that come with it.
 *
 * Keys on a keyboard: arrows = d-pad, Enter = Start, Z X C = A B C,
 * A S D = X Y Z, Q W = L R, Esc = quit. */
typedef struct hal_video hal_video_t;

hal_video_t *hal_video_open(const char *title, int width, int height, bool fullscreen,
                            char *err, size_t errcap);
void hal_video_close(hal_video_t *v);
/* Shows a frame of 0x00RRGGBB pixels, scaled to the screen in 4:3 (or
 * filling it, see hal_video_view). */
void hal_video_present(hal_video_t *v, const uint32_t *fb, int stride, int width, int height);
/* How frames are shown from now on: fill stretches the picture over the
 * whole screen instead of keeping 4:3 with bars at the sides; sharp
 * scales by whole numbers first and smooths only what is left, where the
 * screen allows (the default), instead of no filter at all. */
void hal_video_view(hal_video_t *v, bool fill, bool sharp);
/* Sleeps until the next frame is due. Returns how late the frame already
 * was, in nanoseconds, 0 when it was on time. */
int64_t hal_video_wait_frame(hal_video_t *v, long frame_ns);

/* What the player holds, buttons in the Saturn layout and active low. */
typedef struct hal_input {
    uint16_t keys;          /* the keyboard */
    uint16_t all;           /* every controller together */
    int      count;         /* controllers connected */
    uint16_t pad[2];        /* the first two controllers apart */
    uint8_t  analog[2][4];  /* and their stick X, Y (128 centred) and R, L
                             * triggers (0 at rest) */
    uint8_t  kb[32];        /* keys held on the keyboard, one bit each by the
                             * Saturn keyboard's key code (ST-TECH-45): bit
                             * code & 7 of byte code >> 3 */
    unsigned actions;       /* HAL_ACTION_* asked for since the last poll */
} hal_input_t;

/* What the player asks of the emulator rather than of the game: F2 save,
 * F4 load, F6 and F7 the slot down and up on the keyboard; on a controller
 * Select held with R, L, right and left (the Saturn has no Select). */
#define HAL_ACTION_SAVE_STATE 0x1
#define HAL_ACTION_LOAD_STATE 0x2
#define HAL_ACTION_NEXT_SLOT  0x4
#define HAL_ACTION_PREV_SLOT  0x8

/* Handles pending events, fills in the input and returns false once the
 * user asked to quit. */
bool hal_input_poll(hal_video_t *v, hal_input_t *in);
/* With whole set, the keyboard is the game's, as the Saturn keyboard:
 * Esc goes to it and no longer quits (closing the window still does). */
void hal_input_keyboard(hal_video_t *v, bool whole);

/* Sound output: 16 bit, stereo, at the rate the device plays at, so that
 * nothing between here and the speaker converts it again. The front end
 * converts what the console makes to that rate (src/front/sound.c).
 * volume: 0 to 100. latency_ms: time wished for between a write and the
 * speaker; the device settles on what it can do and starts out holding
 * that much silence. */
#define HAL_AUDIO_RATE 48000   /* when the device does not say */

typedef struct hal_audio hal_audio_t;

hal_audio_t *hal_audio_open(const char *name, int volume, int latency_ms, char *err, size_t errcap);
/* Samples a second the device takes. */
int hal_audio_rate(const hal_audio_t *a);
/* Frames the device holds when it is as full as it wants to be: what the
 * front end steers hal_audio_queued towards. */
int hal_audio_target(const hal_audio_t *a);
void hal_audio_write(hal_audio_t *a, const int16_t *samples, int frames);
/* Frames written and not played yet, as well as the device knows; -1 when
 * it cannot tell. */
int hal_audio_queued(hal_audio_t *a);
unsigned hal_audio_underruns(const hal_audio_t *a); /* times the device ran out of data */
void hal_audio_close(hal_audio_t *a);

/* A control channel: another program on the same machine drives the
 * emulator through it (tests, automated runs). A request is a piece of
 * text; the emulator answers it with another one, and then the next
 * request may come. */
typedef struct hal_ctl hal_ctl_t;

/* Starts listening at path (a name in the file system); NULL and the
 * reason in err when that cannot be done. */
hal_ctl_t *hal_ctl_open(const char *path, char *err, size_t errcap);
/* Waits up to timeout_ms for a request. Returns its length, with the text
 * in buf ended by a 0, or -1 when none came. A request must be answered
 * with hal_ctl_reply before the next one is taken. */
int hal_ctl_wait(hal_ctl_t *c, char *buf, size_t cap, int timeout_ms);
void hal_ctl_reply(hal_ctl_t *c, const char *text, size_t len);
void hal_ctl_close(hal_ctl_t *c);
/* The other side: sends a request to the emulator listening at path and
 * waits for the answer, which it returns in *reply (ended by a 0, to be
 * freed with free). False when nobody listens there. */
bool hal_ctl_request(const char *path, const char *text, size_t len, char **reply, size_t *reply_len);

#endif
