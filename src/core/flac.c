/* FLAC frame decoder, written against the format description.
 *
 * It decodes bare frames, with no stream header in front of them, which is
 * how CHD images store them. Only what those images need is handled: one
 * or two channels of 16 bit samples. Everything a frame needs to be decoded
 * is in its own header, except a sample size of "see the stream header",
 * which is taken as 16 bits.
 *
 * The CRC bytes of the frames are skipped, not checked: the caller has a
 * checksum of its own over the decoded data. */
#include <string.h>
#include "codecs.h"

#define FLAC_MAX_BLOCK 65536

typedef struct {
    const u8 *src;
    size_t    len, pos;  /* pos in bytes */
    u32       acc;       /* bits not consumed yet, left aligned */
    int       bits;
    bool      bad;       /* ran past the end */
} bitreader_t;

static u32 get_bits(bitreader_t *b, int n)
{
    u32 v = 0;

    while (n > 0) {
        if (!b->bits) {
            if (b->pos >= b->len) {
                b->bad = true;
                return 0;
            }
            b->acc = b->src[b->pos++];
            b->bits = 8;
        }
        int take = n < b->bits ? n : b->bits;
        v = (v << take) | ((b->acc >> (b->bits - take)) & ((1u << take) - 1));
        b->bits -= take;
        n -= take;
    }
    return v;
}

static s32 get_signed(bitreader_t *b, int n)
{
    u32 v = get_bits(b, n);
    if (n < 32 && (v & (1u << (n - 1))))
        v |= ~0u << n;
    return (s32)v;
}

/* Number of zero bits before the next one bit. */
static u32 get_unary(bitreader_t *b)
{
    u32 n = 0;
    while (!b->bad && !get_bits(b, 1))
        n++;
    return n;
}

/* The residual: what is left after the prediction, in partitions that each
 * have their own Rice parameter. */
static bool residual(bitreader_t *b, s32 *out, u32 blocksize, u32 order)
{
    int  param_bits = get_bits(b, 2) ? 5 : 4;
    u32  escape = (1u << param_bits) - 1;
    u32  porder = get_bits(b, 4);
    u32  parts = 1u << porder;
    u32  i = order;

    if ((blocksize >> porder) << porder != blocksize && porder)
        return false;
    for (u32 p = 0; p < parts; p++) {
        u32 n = blocksize >> porder;
        if (!p) {
            if (n < order)
                return false;
            n -= order;
        }
        u32 k = get_bits(b, param_bits);
        if (i + n > blocksize)
            return false;
        if (k == escape) { /* samples stored as they are */
            int raw = (int)get_bits(b, 5);
            for (u32 j = 0; j < n; j++)
                out[i++] = raw ? get_signed(b, raw) : 0;
        } else {
            for (u32 j = 0; j < n; j++) {
                u32 v = get_unary(b) << k;
                if (k)
                    v |= get_bits(b, (int)k);
                out[i++] = (s32)(v >> 1) ^ -(s32)(v & 1);
            }
        }
        if (b->bad)
            return false;
    }
    return i == blocksize;
}

static bool subframe(bitreader_t *b, s32 *out, u32 blocksize, int bps)
{
    if (get_bits(b, 1))
        return false;
    u32 type = get_bits(b, 6);
    int wasted = 0;
    if (get_bits(b, 1))
        wasted = (int)get_unary(b) + 1;
    bps -= wasted;
    if (bps < 1 || bps > 32)
        return false;

    if (type == 0) { /* one value for the whole block */
        s32 v = get_signed(b, bps);
        for (u32 i = 0; i < blocksize; i++)
            out[i] = v;
    } else if (type == 1) { /* not compressed */
        for (u32 i = 0; i < blocksize; i++)
            out[i] = get_signed(b, bps);
    } else if (type >= 8 && type <= 12) { /* fixed predictors */
        u32 order = type - 8;
        if (order > blocksize)
            return false;
        for (u32 i = 0; i < order; i++)
            out[i] = get_signed(b, bps);
        if (!residual(b, out, blocksize, order))
            return false;
        for (u32 i = order; i < blocksize; i++) {
            s64 p = 0;
            switch (order) {
            case 1: p = out[i - 1]; break;
            case 2: p = 2 * (s64)out[i - 1] - out[i - 2]; break;
            case 3: p = 3 * (s64)out[i - 1] - 3 * (s64)out[i - 2] + out[i - 3]; break;
            case 4: p = 4 * (s64)out[i - 1] - 6 * (s64)out[i - 2] + 4 * (s64)out[i - 3] - out[i - 4]; break;
            }
            out[i] = (s32)(out[i] + p);
        }
    } else if (type >= 32) { /* linear prediction with its own coefficients */
        u32 order = type - 31;
        s32 coef[32];
        if (order > blocksize)
            return false;
        for (u32 i = 0; i < order; i++)
            out[i] = get_signed(b, bps);
        int precision = (int)get_bits(b, 4) + 1;
        int shift = get_signed(b, 5);
        if (precision == 16 || shift < 0)
            return false;
        for (u32 i = 0; i < order; i++)
            coef[i] = get_signed(b, precision);
        if (!residual(b, out, blocksize, order))
            return false;
        for (u32 i = order; i < blocksize; i++) {
            s64 p = 0;
            for (u32 j = 0; j < order; j++)
                p += (s64)coef[j] * out[i - 1 - j];
            out[i] = (s32)(out[i] + (p >> shift));
        }
    } else {
        return false;
    }

    if (wasted)
        for (u32 i = 0; i < blocksize; i++)
            out[i] = (s32)((u32)out[i] << wasted);
    return !b->bad;
}

bool flac_decode_frames(const u8 *src, size_t srclen, s16 *dst, size_t samples, size_t *used)
{
    static s32 ch[2][FLAC_MAX_BLOCK];
    bitreader_t b = { src, srclen, 0, 0, 0, false };
    size_t done = 0;

    while (done < samples) {
        /* frame header */
        if (get_bits(&b, 15) != 0x7FFC)
            return false;
        get_bits(&b, 1); /* fixed or variable block size: the count below does not care */
        u32 bs_code = get_bits(&b, 4), sr_code = get_bits(&b, 4);
        u32 chan = get_bits(&b, 4), size_code = get_bits(&b, 3);
        get_bits(&b, 1);

        /* frame or sample number, in the variable length form UTF-8 uses */
        u32 lead = get_bits(&b, 8);
        for (u32 m = 0x80; (lead & m) && m > 1; m >>= 1)
            if (m != 0x80)
                get_bits(&b, 8);

        u32 blocksize;
        if (bs_code == 1)      blocksize = 192;
        else if (bs_code <= 5) blocksize = 576u << (bs_code - 2);
        else if (bs_code == 6) blocksize = get_bits(&b, 8) + 1;
        else if (bs_code == 7) blocksize = get_bits(&b, 16) + 1;
        else                   blocksize = 256u << (bs_code - 8);
        if (sr_code == 12)                       get_bits(&b, 8);
        else if (sr_code == 13 || sr_code == 14) get_bits(&b, 16);
        get_bits(&b, 8); /* header CRC */

        int bps = size_code == 0 || size_code == 4 ? 16 : size_code == 1 ? 8 : size_code == 2 ? 12 : 0;
        if (b.bad || !bs_code || !bps || blocksize > FLAC_MAX_BLOCK || chan > 10 || (chan < 8 && chan > 1))
            return false;

        /* the difference channel of a stereo pair needs one more bit */
        if (!subframe(&b, ch[0], blocksize, bps + (chan == 9)))
            return false;
        if (chan && !subframe(&b, ch[1], blocksize, bps + (chan == 8 || chan == 10)))
            return false;

        b.bits = 0;        /* padding up to a whole byte */
        get_bits(&b, 16);  /* frame CRC */
        if (b.bad)
            return false;

        for (u32 i = 0; i < blocksize && done < samples; i++, done++) {
            s32 l = ch[0][i], r = chan ? ch[1][i] : l;
            switch (chan) {
            case 8:  r = l - r; break;                    /* left and difference */
            case 9:  l = l + r; break;                    /* difference and right */
            case 10: {                                    /* middle and difference */
                s32 mid = (s32)(((u32)l << 1) | ((u32)r & 1)), side = r;
                l = (mid + side) >> 1;
                r = (mid - side) >> 1;
                break;
            }
            }
            dst[done * 2] = (s16)l;
            dst[done * 2 + 1] = (s16)r;
        }
    }
    *used = b.pos;
    return true;
}
