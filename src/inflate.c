/* Deflate decompressor (RFC 1951), raw streams only. */
#include "codecs.h"

typedef struct {
    const u8 *src;
    size_t srclen, pos;
    u32 bitbuf;
    int bitcnt;
    bool error;
} bits_t;

typedef struct {
    u16 count[16];
    u16 symbol[288];
} huff_t;

static u32 getbits(bits_t *b, int need)
{
    u32 val = b->bitbuf;
    while (b->bitcnt < need) {
        if (b->pos >= b->srclen) { b->error = true; return 0; }
        val |= (u32)b->src[b->pos++] << b->bitcnt;
        b->bitcnt += 8;
    }
    b->bitbuf = need < 32 ? val >> need : 0;
    b->bitcnt -= need;
    return need < 32 ? val & ((1u << need) - 1) : val;
}

static void build(huff_t *h, const u8 *length, int n)
{
    u16 offs[16];

    for (int i = 0; i < 16; i++) h->count[i] = 0;
    for (int i = 0; i < n; i++) h->count[length[i]]++;
    h->count[0] = 0;
    offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = (u16)(offs[i] + h->count[i]);
    for (int i = 0; i < n; i++)
        if (length[i]) h->symbol[offs[length[i]]++] = (u16)i;
}

static int decode(bits_t *b, const huff_t *h)
{
    int code = 0, first = 0, index = 0;

    for (int len = 1; len <= 15; len++) {
        code |= (int)getbits(b, 1);
        if (b->error) return -1;
        int count = h->count[len];
        if (code - count < first)
            return h->symbol[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static const u16 len_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                  35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const u8  len_extra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                   3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const u16 dist_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                   257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                   8193, 12289, 16385, 24577 };
static const u8  dist_extra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static bool codes(bits_t *b, const huff_t *lit, const huff_t *dist, u8 *dst, size_t dstlen, size_t *out)
{
    for (;;) {
        int sym = decode(b, lit);
        if (sym < 0) return false;
        if (sym < 256) {
            if (*out >= dstlen) return false;
            dst[(*out)++] = (u8)sym;
        } else if (sym == 256) {
            return true;
        } else {
            sym -= 257;
            if (sym >= 29) return false;
            size_t len = len_base[sym] + getbits(b, len_extra[sym]);
            int ds = decode(b, dist);
            if (ds < 0 || ds >= 30) return false;
            size_t d = dist_base[ds] + getbits(b, dist_extra[ds]);
            if (b->error || d > *out || *out + len > dstlen) return false;
            for (size_t i = 0; i < len; i++, (*out)++)
                dst[*out] = dst[*out - d];
        }
    }
}

bool inflate_raw(const u8 *src, size_t srclen, u8 *dst, size_t dstlen)
{
    bits_t b = { src, srclen, 0, 0, 0, false };
    size_t out = 0;
    u32 last;

    do {
        last = getbits(&b, 1);
        u32 type = getbits(&b, 2);
        if (b.error) return false;

        if (type == 0) { /* stored */
            b.bitbuf = 0; b.bitcnt = 0;
            if (b.pos + 4 > srclen) return false;
            size_t len = src[b.pos] | ((size_t)src[b.pos + 1] << 8);
            b.pos += 4;
            if (b.pos + len > srclen || out + len > dstlen) return false;
            for (size_t i = 0; i < len; i++) dst[out++] = src[b.pos++];
        } else if (type == 1) { /* fixed codes */
            huff_t lit, dist;
            u8 l[288];
            int i = 0;
            for (; i < 144; i++) l[i] = 8;
            for (; i < 256; i++) l[i] = 9;
            for (; i < 280; i++) l[i] = 7;
            for (; i < 288; i++) l[i] = 8;
            build(&lit, l, 288);
            for (i = 0; i < 30; i++) l[i] = 5;
            build(&dist, l, 30);
            if (!codes(&b, &lit, &dist, dst, dstlen, &out)) return false;
        } else if (type == 2) { /* dynamic codes */
            static const u8 order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
            huff_t lit, dist;
            u8 l[320];
            int nlen = (int)getbits(&b, 5) + 257, ndist = (int)getbits(&b, 5) + 1;
            int ncode = (int)getbits(&b, 4) + 4, i;

            if (b.error || nlen > 286 || ndist > 30) return false;
            for (i = 0; i < ncode; i++) l[order[i]] = (u8)getbits(&b, 3);
            for (; i < 19; i++) l[order[i]] = 0;
            build(&lit, l, 19);

            for (i = 0; i < nlen + ndist; ) {
                int sym = decode(&b, &lit);
                if (sym < 0) return false;
                if (sym < 16) {
                    l[i++] = (u8)sym;
                } else {
                    u8 val = 0;
                    int rep;
                    if (sym == 16) {
                        if (i == 0) return false;
                        val = l[i - 1];
                        rep = 3 + (int)getbits(&b, 2);
                    } else if (sym == 17) {
                        rep = 3 + (int)getbits(&b, 3);
                    } else {
                        rep = 11 + (int)getbits(&b, 7);
                    }
                    if (b.error || i + rep > nlen + ndist) return false;
                    while (rep--) l[i++] = val;
                }
            }
            build(&lit, l, nlen);
            build(&dist, l + nlen, ndist);
            if (!codes(&b, &lit, &dist, dst, dstlen, &out)) return false;
        } else {
            return false;
        }
    } while (!last && !b.error);

    return !b.error && out == dstlen;
}
