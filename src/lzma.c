/* LZMA decompressor for raw streams (no header), fixed lc=3 lp=0 pb=2. */
#include "codecs.h"

#define LC 3
#define PB 2
#define PROB_INIT 1024

typedef struct {
    const u8 *src;
    size_t srclen, pos;
    u32 range, code;
    bool error;
} rc_t;

typedef struct {
    u16 choice, choice2;
    u16 low[1 << PB][8], mid[1 << PB][8], high[256];
} len_t;

typedef struct {
    u16 lit[0x300 << LC];
    u16 is_match[12 << 4], is_rep0_long[12 << 4];
    u16 is_rep[12], is_rep_g0[12], is_rep_g1[12], is_rep_g2[12];
    u16 pos_slot[4][64], align[16], pos[115];
    len_t len, rep_len;
} model_t;

static inline u8 rc_byte(rc_t *rc)
{
    if (rc->pos >= rc->srclen) { rc->error = true; return 0; }
    return rc->src[rc->pos++];
}

static inline void rc_normalize(rc_t *rc)
{
    if (rc->range < (1u << 24)) {
        rc->range <<= 8;
        rc->code = (rc->code << 8) | rc_byte(rc);
    }
}

static inline unsigned rc_bit(rc_t *rc, u16 *prob)
{
    u32 bound = (rc->range >> 11) * *prob;
    unsigned bit;

    if (rc->code < bound) {
        *prob = (u16)(*prob + ((2048 - *prob) >> 5));
        rc->range = bound;
        bit = 0;
    } else {
        *prob = (u16)(*prob - (*prob >> 5));
        rc->code -= bound;
        rc->range -= bound;
        bit = 1;
    }
    rc_normalize(rc);
    return bit;
}

static u32 rc_direct(rc_t *rc, int n)
{
    u32 res = 0;
    while (n--) {
        rc->range >>= 1;
        rc->code -= rc->range;
        u32 t = 0 - (rc->code >> 31);
        rc->code += rc->range & t;
        rc_normalize(rc);
        res = (res << 1) + t + 1;
    }
    return res;
}

static unsigned tree(rc_t *rc, u16 *probs, int bits)
{
    unsigned m = 1;
    for (int i = 0; i < bits; i++)
        m = (m << 1) + rc_bit(rc, &probs[m]);
    return m - (1u << bits);
}

static unsigned tree_reverse(rc_t *rc, u16 *probs, int bits)
{
    unsigned m = 1, sym = 0;
    for (int i = 0; i < bits; i++) {
        unsigned bit = rc_bit(rc, &probs[m]);
        m = (m << 1) + bit;
        sym |= bit << i;
    }
    return sym;
}

static unsigned len_decode(rc_t *rc, len_t *l, unsigned pos_state)
{
    if (!rc_bit(rc, &l->choice))  return tree(rc, l->low[pos_state], 3);
    if (!rc_bit(rc, &l->choice2)) return 8 + tree(rc, l->mid[pos_state], 3);
    return 16 + tree(rc, l->high, 8);
}

bool lzma_raw(const u8 *src, size_t srclen, u8 *dst, size_t dstlen)
{
    static model_t m; /* about 28K, kept off the stack */
    rc_t rc = { src, srclen, 0, 0xFFFFFFFFu, 0, false };
    u32 rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
    unsigned state = 0;
    size_t out = 0;

    {
        u16 *p = (u16 *)&m;
        for (size_t i = 0; i < sizeof(m) / sizeof(u16); i++)
            p[i] = PROB_INIT;
    }
    if (srclen < 5 || src[0] != 0)
        return false;
    rc.pos = 1;
    for (int i = 0; i < 4; i++)
        rc.code = (rc.code << 8) | rc_byte(&rc);

    while (out < dstlen && !rc.error) {
        unsigned pos_state = (unsigned)out & ((1u << PB) - 1);
        unsigned len;

        if (!rc_bit(&rc, &m.is_match[(state << 4) + pos_state])) {
            u16 *probs = &m.lit[0x300 * (size_t)((out ? dst[out - 1] : 0) >> (8 - LC))];
            unsigned sym = 1;

            if (state >= 7) {
                unsigned match = dst[out - rep0 - 1];
                do {
                    unsigned mbit = (match >> 7) & 1;
                    match <<= 1;
                    unsigned bit = rc_bit(&rc, &probs[((1 + mbit) << 8) + sym]);
                    sym = (sym << 1) | bit;
                    if (mbit != bit)
                        break;
                } while (sym < 0x100);
            }
            while (sym < 0x100)
                sym = (sym << 1) | rc_bit(&rc, &probs[sym]);
            dst[out++] = (u8)sym;
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }

        if (rc_bit(&rc, &m.is_rep[state])) {
            if (out == 0)
                return false;
            if (!rc_bit(&rc, &m.is_rep_g0[state])) {
                if (!rc_bit(&rc, &m.is_rep0_long[(state << 4) + pos_state])) {
                    state = state < 7 ? 9 : 11;
                    if (rep0 >= out) return false;
                    dst[out] = dst[out - rep0 - 1];
                    out++;
                    continue;
                }
            } else {
                u32 dist;
                if (!rc_bit(&rc, &m.is_rep_g1[state])) {
                    dist = rep1;
                } else {
                    if (!rc_bit(&rc, &m.is_rep_g2[state])) {
                        dist = rep2;
                    } else {
                        dist = rep3;
                        rep3 = rep2;
                    }
                    rep2 = rep1;
                }
                rep1 = rep0;
                rep0 = dist;
            }
            len = len_decode(&rc, &m.rep_len, pos_state);
            state = state < 7 ? 8 : 11;
        } else {
            rep3 = rep2; rep2 = rep1; rep1 = rep0;
            len = len_decode(&rc, &m.len, pos_state);
            state = state < 7 ? 7 : 10;

            unsigned slot = tree(&rc, m.pos_slot[len > 3 ? 3 : len], 6);
            if (slot < 4) {
                rep0 = slot;
            } else {
                int direct = (int)(slot >> 1) - 1;
                rep0 = (2 | (slot & 1)) << direct;
                if (slot < 14) {
                    rep0 += tree_reverse(&rc, &m.pos[rep0 - slot], direct);
                } else {
                    rep0 += rc_direct(&rc, direct - 4) << 4;
                    rep0 += tree_reverse(&rc, m.align, 4);
                }
            }
            if (rep0 == 0xFFFFFFFFu) /* end marker */
                break;
        }

        if (rep0 >= out)
            return false;
        len += 2;
        for (unsigned i = 0; i < len && out < dstlen; i++, out++)
            dst[out] = dst[out - rep0 - 1];
    }
    return !rc.error && out == dstlen;
}
