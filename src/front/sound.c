/* Sound output: rate conversion and the hold on the device's buffer. */
#include "sound.h"

#include <string.h>

/* ---- the filter ---------------------------------------------------------
 *
 * Made without the mathematics library, which the project does not link. */

#define PI 3.14159265358979323846

static double sine(double x)
{
    double k = x / PI;
    long   n = (long)(k < 0 ? k - 0.5 : k + 0.5);
    double y, y2, s;

    y = x - (double)n * PI; /* now within a quarter turn of zero */
    y2 = y * y;
    s = y * (1 + y2 * (-1.0 / 6 + y2 * (1.0 / 120 + y2 * (-1.0 / 5040 + y2 * (1.0 / 362880 +
        y2 * (-1.0 / 39916800 + y2 * (1.0 / 6227020800.0 + y2 * (-1.0 / 1307674368000.0))))))));
    return n & 1 ? -s : s;
}

/* Modified Bessel function of order zero, from the square of its argument. */
static double bessel_i0_sq(double x2)
{
    double sum = 1, term = 1;

    for (int k = 1; k < 64 && term > sum * 1e-14; k++) {
        term *= x2 / (4.0 * k * k);
        sum += term;
    }
    return sum;
}

void resample_init(resampler_t *r, u32 in_rate, u32 out_rate)
{
    /* Everything above half the lower of the two rates has to go. Going
     * up, that is all the input can hold anyway; going down, the filter
     * starts a little earlier to have room to fall. */
    const double cutoff = out_rate >= in_rate ? 1.0 : 0.92 * (double)out_rate / (double)in_rate;
    const double beta = 6.8; /* Kaiser window: about 70 dB down past the edge */
    const double half = SOUND_TAPS / 2;
    const double i0b = bessel_i0_sq(beta * beta);

    memset(r, 0, sizeof *r);
    for (int p = 0; p <= SOUND_PHASES; p++) {
        double frac = (double)p / SOUND_PHASES, sum = 0, row[SOUND_TAPS];

        for (int k = 0; k < SOUND_TAPS; k++) {
            double d = (double)(k - (SOUND_TAPS / 2 - 1)) - frac; /* from the output sample to this input sample */
            double u = d / half, x = PI * cutoff * d;
            double w = u * u < 1 ? bessel_i0_sq(beta * beta * (1 - u * u)) / i0b : 0;

            row[k] = (x > -1e-9 && x < 1e-9 ? 1.0 : sine(x) / x) * w;
            sum += row[k];
        }
        for (int k = 0; k < SOUND_TAPS; k++) /* a steady level comes out as it went in */
            r->h[p][k] = (float)(row[k] / sum);
    }
    r->ratio = (double)in_rate / (double)out_rate;
    r->held = SOUND_TAPS - 1; /* silence before the first sample */
    resample_speed(r, 1.0);
}

void resample_speed(resampler_t *r, double speed)
{
    r->step = (u64)(r->ratio * speed * 4294967296.0 + 0.5);
}

int resample_room(const resampler_t *r, int frames)
{
    return (int)(((u64)(frames + 2) << 32) / r->step) + 2;
}

int resample_run(resampler_t *r, const s16 *in, int frames, s16 *out)
{
    int made = 0;

    while (frames > 0) {
        int n = frames > SOUND_CHUNK ? SOUND_CHUNK : frames;
        float *b = r->buf + r->held * 2;

        for (int i = 0; i < n * 2; i++)
            b[i] = (float)in[i];
        r->held += n;
        in += n * 2;
        frames -= n;

        while ((int)(r->pos >> 32) + SOUND_TAPS <= r->held) {
            const float *x = r->buf + (r->pos >> 32) * 2;
            u32 frac = (u32)r->pos;
            const float *h0 = r->h[frac >> 23], *h1 = h0 + SOUND_TAPS;
            float t = (float)(frac & 0x7FFFFF) * (1.0f / 8388608.0f);
            float left = 0, right = 0;

            for (int k = 0; k < SOUND_TAPS; k++) {
                float c = h0[k] + t * (h1[k] - h0[k]);
                left  += c * x[k * 2];
                right += c * x[k * 2 + 1];
            }
            left  += left  < 0 ? -0.5f : 0.5f;
            right += right < 0 ? -0.5f : 0.5f;
            out[made * 2]     = (s16)(left  > 32767 ? 32767 : left  < -32768 ? -32768 : (int)left);
            out[made * 2 + 1] = (s16)(right > 32767 ? 32767 : right < -32768 ? -32768 : (int)right);
            made++;
            r->pos += r->step;
        }

        /* what no later output sample needs goes away */
        int drop = (int)(r->pos >> 32);
        if (drop > r->held)
            drop = r->held;
        memmove(r->buf, r->buf + drop * 2, (size_t)(r->held - drop) * 2 * sizeof r->buf[0]);
        r->held -= drop;
        r->pos -= (u64)drop << 32;
    }
    return made;
}

/* ---- the hold on the device --------------------------------------------- */

void sound_out_init(sound_out_t *o, hal_audio_t *dev)
{
    int target = dev ? hal_audio_target(dev) : 0, rate = dev ? hal_audio_rate(dev) : HAL_AUDIO_RATE;

    memset(o, 0, sizeof *o);
    o->dev = dev;
    o->rate = rate > 0 ? rate : HAL_AUDIO_RATE;
    o->target = target > 0 ? target : o->rate * SOUND_LATENCY_MS / 1000;
    o->dc_pole = (float)(1 - 2 * PI * SOUND_DC_HZ / SOUND_IN_RATE);
    o->level = target;
    o->speed = o->speed_min = o->speed_max = 1.0;
    o->level_min = o->level_max = target;
    resample_init(&o->rs, SOUND_IN_RATE, (u32)o->rate);
}

/* The sound chip can leave the output off zero for good; what reaches a
 * speaker went through a capacitor that lets only changes through. */
static void block_dc(sound_out_t *o, const s16 *in, s16 *out, int frames)
{
    for (int i = 0; i < frames * 2; i++) {
        int ch = i & 1;
        float x = in[i], y = x - o->dc_in[ch] + o->dc_pole * o->dc_out[ch];

        o->dc_in[ch] = x;
        o->dc_out[ch] = y;
        y += y < 0 ? -0.5f : 0.5f;
        out[i] = (s16)(y > 32767 ? 32767 : y < -32768 ? -32768 : (int)y);
    }
}

void sound_out_push(sound_out_t *o, const s16 *in, int frames)
{
    s16 out[(SOUND_CHUNK * 2) * 2], plain[SOUND_CHUNK * 2];

    if (!o->dev || frames <= 0)
        return;

    int held = hal_audio_queued(o->dev);
    if (held >= 0) {
        /* The device tells what it holds in coarse steps: only the trend
         * over a second or so means anything. */
        double seconds = (double)frames / SOUND_IN_RATE;
        double weight = seconds > 1 ? 1 : seconds;
        double off, bend;

        o->level += ((double)held - o->level) * weight;
        off = (o->level - o->target) / o->target; /* above 0: too much held, use the input up faster */
        if (off > 1)  off = 1;
        if (off < -1) off = -1;
        /* What is still off after a while is a difference of clocks, and
         * is learned, so that the level does not have to stay off to
         * make up for it. */
        o->learned += off * SOUND_PULL * seconds / SOUND_SETTLE;
        if (o->learned > SOUND_MAX_BEND / 2)  o->learned = SOUND_MAX_BEND / 2;
        if (o->learned < -SOUND_MAX_BEND / 2) o->learned = -SOUND_MAX_BEND / 2;
        bend = off * SOUND_PULL + o->learned;
        if (bend > SOUND_MAX_BEND)  bend = SOUND_MAX_BEND;
        if (bend < -SOUND_MAX_BEND) bend = -SOUND_MAX_BEND;
        o->speed = 1 + bend;
        resample_speed(&o->rs, o->speed);

        if (held < o->level_min) o->level_min = held;
        if (held > o->level_max) o->level_max = held;
        if (o->speed < o->speed_min) o->speed_min = o->speed;
        if (o->speed > o->speed_max) o->speed_max = o->speed;
    }

    o->frames_in += (u64)frames;
    while (frames > 0) {
        int n = frames > SOUND_CHUNK ? SOUND_CHUNK : frames;
        int made;

        block_dc(o, in, plain, n);
        made = resample_run(&o->rs, plain, n, out);

        hal_audio_write(o->dev, out, made);
        o->frames_out += (u64)made;
        in += n * 2;
        frames -= n;
    }
}
