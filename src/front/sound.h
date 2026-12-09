#ifndef SATON_SOUND_H
#define SATON_SOUND_H

/* The way of the sound from the console to the device of the platform.
 *
 * The console makes 44100 samples a second of its own time; the device
 * takes its own rate, by its own clock. The two clocks
 * are never quite the same, and the picture may be tied to a screen that
 * is a little faster or slower than the console's. So the conversion from
 * one rate to the other is made a touch faster or slower, by an amount
 * nobody hears, to keep the device holding about as much sound as it was
 * asked to hold: it then neither runs dry nor falls behind the picture.
 *
 * Nothing here calls the system: every platform uses it as it is. */

#include "hal.h"
#include "types.h"

#define SOUND_IN_RATE   44100
#define SOUND_LATENCY_MS 60    /* asked of the device unless told otherwise: three to four frames */
#define SOUND_LATENCY_MIN 20
#define SOUND_LATENCY_MAX 250
#define SOUND_DC_HZ     5.0    /* below this the output is let go, as through a coupling capacitor */
#define SOUND_TAPS      48     /* input samples that go into each output sample */
#define SOUND_PHASES    512    /* places between two input samples the filter is kept for */
#define SOUND_CHUNK     1024   /* input frames taken in one go */

/* Rate conversion with a windowed sinc filter. */
typedef struct {
    float h[SOUND_PHASES + 1][SOUND_TAPS];
    float buf[(SOUND_TAPS + SOUND_CHUNK + 2) * 2];
    int   held;                /* frames in buf */
    u64   pos;                 /* where in buf the next output sample starts, 32.32 */
    u64   step;                /* input frames per output frame, 32.32 */
    double ratio;              /* the same when nothing is adjusted */
} resampler_t;

void resample_init(resampler_t *r, u32 in_rate, u32 out_rate);
/* speed 1.0 is the plain conversion; above it the input is used up
 * faster, so fewer samples come out. */
void resample_speed(resampler_t *r, double speed);
/* Takes all of the input; out must have room for what resample_room says. */
int  resample_run(resampler_t *r, const s16 *in, int frames, s16 *out);
int  resample_room(const resampler_t *r, int frames);

/* How far the conversion may be bent, as a fraction. A lasting difference
 * of clocks takes a few tenths of a percent; the rest is there to fill the
 * device again quickly after something held the emulator up, and is only
 * used for the second or two that takes. 2% is a third of a semitone. */
#define SOUND_MAX_BEND  0.020
#define SOUND_PULL      0.020  /* bend when the device is empty or holds twice the target */
#define SOUND_SETTLE    30.0   /* seconds over which a lasting difference of clocks is learned */

typedef struct {
    hal_audio_t *dev;
    resampler_t  rs;
    float   dc_pole, dc_in[2], dc_out[2];
    int     rate;              /* of the device */
    int     target;            /* frames the device should hold */
    double  level;             /* what it holds, smoothed */
    double  learned;           /* the part of the bend that makes up for the clocks */
    double  speed;
    /* for the report at the end */
    int     level_min, level_max;
    double  speed_min, speed_max;
    u64     frames_in, frames_out;
} sound_out_t;

/* The target is what the device says it wants to hold, the rate the one
 * it plays at. */
void sound_out_init(sound_out_t *o, hal_audio_t *dev);
/* Sound the console made, 16 bit stereo at SOUND_IN_RATE. */
void sound_out_push(sound_out_t *o, const s16 *in, int frames);

#endif
