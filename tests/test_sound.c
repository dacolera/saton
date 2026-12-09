/* Tests of the sound output: the rate conversion and the hold on the
 * device's buffer, against a device that only exists here. */
#include "sound.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
static bool verbose; /* -v: also print what passed, with its figures */

static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL: %s\n", what);
    } else if (verbose) {
        printf("ok: %s\n", what);
    }
}

/* ---- a device ----------------------------------------------------------- */

struct hal_audio {
    double held;       /* frames in its buffer */
    int    step;       /* it reports what it holds rounded down to this */
    int    dry;        /* times it ran out */
    bool   stopped;    /* ran out, and waits to be full again before it plays on */
    s16   *kept;       /* everything written, when asked to keep it */
    int    kept_len, kept_cap;
};

void hal_audio_write(hal_audio_t *a, const int16_t *samples, int frames)
{
    a->held += frames;
    if (a->kept && a->kept_len + frames <= a->kept_cap) {
        memcpy(a->kept + a->kept_len * 2, samples, (size_t)frames * 4);
        a->kept_len += frames;
    }
}

#define SOUND_LATENCY (48000 * SOUND_LATENCY_MS / 1000)

int hal_audio_target(const hal_audio_t *a)
{
    (void)a;
    return SOUND_LATENCY;
}

int hal_audio_rate(const hal_audio_t *a)
{
    (void)a;
    return 48000;
}

int hal_audio_queued(hal_audio_t *a)
{
    return (int)a->held / a->step * a->step;
}

/* ---- sine waves without the mathematics library ------------------------- */

typedef struct { double c, s, dc, ds; } osc_t;

/* turns: fraction of a turn per sample */
static void osc_init(osc_t *o, double turns)
{
    /* cosine and sine of a small angle by series, after halving it */
    double x = 2 * 3.14159265358979323846 * turns / 1024, x2 = x * x;
    double c = 1 - x2 / 2 + x2 * x2 / 24 - x2 * x2 * x2 / 720;
    double s = x * (1 - x2 / 6 + x2 * x2 / 120 - x2 * x2 * x2 / 5040);

    for (int i = 0; i < 10; i++) { /* double the angle ten times */
        double c2 = c * c - s * s, s2 = 2 * c * s;
        c = c2; s = s2;
    }
    o->c = 1; o->s = 0; o->dc = c; o->ds = s;
}

static double osc_next(osc_t *o)
{
    double s = o->s, c = o->c * o->dc - o->s * o->ds;

    o->s = o->s * o->dc + o->c * o->ds;
    o->c = c;
    return s;
}

/* How far, in dB, everything that is not the tone lies below the tone:
 * the tone is taken out by fitting a sine and a cosine of its frequency. */
static double purity_db(const s16 *x, int n, double turns)
{
    osc_t o;
    double ss = 0, cc = 0, sc = 0, xs = 0, xc = 0, xx = 0;

    osc_init(&o, turns);
    for (int i = 0; i < n; i++) {
        double c = o.c, s = osc_next(&o), v = x[i * 2];
        ss += s * s; cc += c * c; sc += s * c;
        xs += v * s; xc += v * c; xx += v * v;
    }
    double det = ss * cc - sc * sc;
    double a = (xs * cc - xc * sc) / det, b = (xc * ss - xs * sc) / det;
    double tone = a * xs + b * xc, rest = xx - tone;
    if (rest < 1e-9) rest = 1e-9;
    /* 10 log10(tone / rest), by counting halvings: precise to a quarter of a dB or so */
    double ratio = tone / rest, db = 0;
    while (ratio >= 2)   { ratio /= 2; db += 3.0103; }
    while (ratio < 1)    { ratio *= 2; db -= 3.0103; }
    return db + (ratio - 1) * 3.0103; /* close enough between the powers of two */
}

static void test_tone(double hz, double least_db, const char *what)
{
    enum { N = 44100 };
    static s16 in[N * 2], out[(N + 4096) * 2];
    static resampler_t r;
    osc_t o;
    char text[96];

    osc_init(&o, hz / 44100.0);
    for (int i = 0; i < N; i++) {
        s16 v = (s16)(osc_next(&o) * 20000);
        in[i * 2] = v;
        in[i * 2 + 1] = (s16)-v;
    }
    resample_init(&r, 44100, 48000);
    int made = resample_run(&r, in, N, out);
    snprintf(text, sizeof text, "one second in gives one second out (%d frames)", made);
    check(made >= 48000 - 2 && made <= 48000 + 2, text);

    /* past the start, where the filter is still filling up */
    double db = purity_db(out + 200 * 2, made - 400, hz / 48000.0);
    snprintf(text, sizeof text, "%s: %.0f Hz comes out clean (%.1f dB, at least %.0f wanted)", what, hz, db, least_db);
    check(db >= least_db, text);

    bool mirrored = true;
    for (int i = 0; i < made; i++)
        if (out[i * 2] + out[i * 2 + 1] < -1 || out[i * 2] + out[i * 2 + 1] > 1)
            mirrored = false;
    check(mirrored, "the two channels are converted alike");
}

static void test_pieces(void)
{
    enum { N = 20000 };
    static s16 in[N * 2], whole[N * 4], parts[N * 4];
    static resampler_t r;
    u32 seed = 12345;

    for (int i = 0; i < N * 2; i++) {
        seed = seed * 1664525u + 1013904223u;
        in[i] = (s16)(seed >> 16);
    }
    resample_init(&r, 44100, 48000);
    int n1 = resample_run(&r, in, N, whole);

    resample_init(&r, 44100, 48000);
    int n2 = 0, at = 0;
    while (at < N) {
        seed = seed * 1664525u + 1013904223u;
        int n = 1 + (int)((seed >> 16) % 1500);
        if (n > N - at) n = N - at;
        n2 += resample_run(&r, in + at * 2, n, parts + n2 * 2);
        at += n;
    }
    check(n1 == n2 && !memcmp(whole, parts, (size_t)n1 * 4), "the result does not depend on how the input is cut up");

    /* a steady level stays what it was, whatever the place between samples */
    for (int i = 0; i < N * 2; i++)
        in[i] = 12345;
    resample_init(&r, 44100, 48000);
    n1 = resample_run(&r, in, N, whole);
    bool flat = true;
    for (int i = 200; i < n1; i++)
        if (whole[i * 2] != 12345)
            flat = false;
    check(flat, "a steady level comes out as it went in");

    /* full scale noise must not wrap around */
    check(resample_room(&r, 735) >= 735 * 48000 / 44100 + 1, "room asked for is enough");
}

/* The console makes one frame of sound per picture; the device plays at
 * its own rate. speed_in: how fast the console runs against real time.
 * speed_dev: how fast the device plays against its nominal rate. */
static void test_hold(double speed_in, double speed_dev, int step, double stall, const char *what)
{
    const int stall_at = 60 * 60; /* the emulator held up for stall seconds a minute in */
    static sound_out_t o;
    static s16 in[1024 * 2];
    hal_audio_t dev = { .held = SOUND_LATENCY, .step = step };
    char text[128];
    double low = 1e9, high = 0, in_owed = 0;
    int back = -1;
    int end_low = 1 << 30, end_high = 0;
    const int pictures = 60 * 240; /* four minutes */

    sound_out_init(&o, &dev);
    for (int f = 0; f < pictures; f++) {
        /* real time for one picture, the console being that fast */
        double seconds = (1.0 / 59.8261) / speed_in;

        in_owed += 44100.0 / 59.8261;
        int n = (int)in_owed;
        in_owed -= n;
        sound_out_push(&o, in, n);
        /* like a sound server: once dry, it waits until it holds the
         * target again before it plays on */
        if (dev.stopped && dev.held >= SOUND_LATENCY)
            dev.stopped = false;
        if (!dev.stopped)
            dev.held -= seconds * 48000 * speed_dev + (f == stall_at ? stall * 48000 : 0);
        if (dev.held < 0) {
            dev.held = 0;
            dev.stopped = true;
            if (f != stall_at)
                dev.dry++;
        }
        if (stall && f >= stall_at && back < 0 && dev.held >= SOUND_LATENCY * 80 / 100)
            back = f - stall_at; /* pictures it took to fill up again */
        if (stall && f >= stall_at && back < 0)
            continue; /* draining and filling up again: looked at apart */
        if (dev.held < low)  low = dev.held;
        if (dev.held > high) high = dev.held;
        if (f >= pictures - 60 * 30) { /* the last half minute */
            if (dev.held < end_low)  end_low = (int)dev.held;
            if (dev.held > end_high) end_high = (int)dev.held;
        }
    }
    if (stall) {
        snprintf(text, sizeof text, "%s: filled up again in %.1f s", what, back / 59.8261);
        check(back >= 0 && back < 60 * 3, text);
    }
    snprintf(text, sizeof text, "%s: never dry (held %.0f to %.0f frames)", what, low, high);
    check(dev.dry == 0 && low > SOUND_LATENCY / 4, text);
    snprintf(text, sizeof text, "%s: never more than twice the target (%.0f)", what, high);
    check(high < SOUND_LATENCY * 2, text);
    snprintf(text, sizeof text, "%s: settles at the target (%d to %d, target %d)", what, end_low, end_high, SOUND_LATENCY);
    check(end_low > SOUND_LATENCY * 80 / 100 && end_high < SOUND_LATENCY * 120 / 100, text);
    snprintf(text, sizeof text, "%s: bend within bounds (%+.3f%% to %+.3f%%)", what, (o.speed_min - 1) * 100, (o.speed_max - 1) * 100);
    check(o.speed_min >= 1 - SOUND_MAX_BEND - 1e-9 && o.speed_max <= 1 + SOUND_MAX_BEND + 1e-9, text);
}

static void test_dc(void)
{
    static sound_out_t o;
    static s16 in[735 * 2];
    hal_audio_t dev = { .held = SOUND_LATENCY, .step = 1, .kept = malloc(48000 * 4 * 4), .kept_cap = 48000 * 4 };
    char text[96];

    for (int i = 0; i < 735 * 2; i++)
        in[i] = 8000;
    sound_out_init(&o, &dev);
    for (int f = 0; f < 60 * 3; f++) {
        sound_out_push(&o, in, 735);
        dev.held -= 48000.0 / 59.8261;
    }
    int last = dev.kept[(dev.kept_len - 1) * 2];
    snprintf(text, sizeof text, "a lasting offset dies away (%d left of 8000 after 3 s)", last);
    check(last > -40 && last < 40, text);
    free(dev.kept);
}

int main(int argc, char **argv)
{
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    test_tone(1000, 60, "middle");
    test_tone(10000, 60, "high");
    test_tone(18000, 55, "top");
    test_pieces();
    test_hold(1.0, 1.0, 1, 0, "equal clocks");
    test_hold(1.0, 1.0, 960, 0, "device that reports in steps of 20 ms");
    test_hold(60.0 / 59.8261, 1.0, 480, 0, "picture tied to a 60 Hz screen");
    test_hold(1.0, 1.003, 480, 0, "device 0.3% fast");
    test_hold(1.0, 0.997, 480, 0, "device 0.3% slow");
    test_hold(1.0, 1.003, 480, 0.2, "device 0.3% fast, emulator held up 200 ms");
    test_dc();
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
