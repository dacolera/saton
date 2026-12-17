/* CHD (version 5) reader for CD images, written against the format itself:
 * compressed hunk map, cdlz (LZMA) and cdzl (deflate) codecs, sync and ECC
 * reconstruction. FLAC hunks (cdfl, audio tracks) are not decoded yet and
 * read back as silence. */
#include "disc.h"
#include "hal.h"
#include "codecs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAME_BYTES 2448 /* 2352 sector + 96 subcode */
#define TAG(a, b, c, d) (((u32)(a) << 24) | ((u32)(b) << 16) | ((u32)(c) << 8) | (u32)(d))

enum { MAP_TYPE0 = 0, MAP_NONE = 4, MAP_SELF = 5, MAP_PARENT = 6, MAP_RLE_SMALL = 7,
       MAP_RLE_LARGE = 8, MAP_SELF0 = 9, MAP_SELF1 = 10, MAP_PARENT_SELF = 11,
       MAP_PARENT0 = 12, MAP_PARENT1 = 13 };

struct chd {
    hal_file_t *f;
    u32  comp[4];
    u64  logical, map_offset, meta_offset;
    u32  hunk_bytes, unit_bytes, hunk_count;
    u8  *type;
    u64 *offset;
    u32 *length;
    u16 *crc;
    u8  *cache, *cbuf, *tmp;
    s16 *pcm;                      /* samples out of the FLAC decoder */
    u32  cache_hunk;
    bool cache_unsupported;
};

/* ---- small helpers ------------------------------------------------------ */

static u64 be64(const u8 *p) { return ((u64)be_read(p, 4) << 32) | be_read(p + 4, 4); }

static bool read_at(chd_t *c, u64 off, void *buf, size_t len)
{
    return hal_file_read(c->f, off, buf, len);
}

static u16 crc16(const u8 *p, size_t len)
{
    u16 crc = 0xFFFF;
    while (len--) {
        crc ^= (u16)(*p++ << 8);
        for (int i = 0; i < 8; i++)
            crc = (u16)((crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

/* ---- ECC regeneration (CD-ROM mode 1 P and Q parity) -------------------- */

static u8 ecc_f[256], ecc_b[256];

static void ecc_init(void)
{
    if (ecc_f[1])
        return;
    for (unsigned i = 0; i < 256; i++) {
        unsigned j = (i << 1) ^ ((i & 0x80) ? 0x11D : 0);
        ecc_f[i] = (u8)j;
        ecc_b[i ^ j] = (u8)i;
    }
}

static void ecc_block(const u8 *src, unsigned major_count, unsigned minor_count,
                      unsigned major_mult, unsigned minor_inc, u8 *dest)
{
    unsigned size = major_count * minor_count;

    for (unsigned major = 0; major < major_count; major++) {
        unsigned index = (major >> 1) * major_mult + (major & 1);
        u8 a = 0, b = 0;
        for (unsigned minor = 0; minor < minor_count; minor++) {
            u8 t = src[index];
            index += minor_inc;
            if (index >= size) index -= size;
            a ^= t;
            b ^= t;
            a = ecc_f[a];
        }
        a = ecc_b[ecc_f[a] ^ b];
        dest[major] = a;
        dest[major + major_count] = a ^ b;
    }
}

static void ecc_generate(u8 *sector)
{
    static const u8 sync[12] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    memcpy(sector, sync, 12);
    ecc_block(sector + 0x0C, 86, 24, 2, 86, sector + 0x81C);
    ecc_block(sector + 0x0C, 52, 43, 86, 88, sector + 0x8C8);
}

/* ---- compressed map ------------------------------------------------------ */

typedef struct {
    const u8 *p;
    size_t len, bitpos;
} bitreader_t;

static u32 br_read(bitreader_t *b, int n)
{
    u32 v = 0;
    while (n--) {
        size_t byte = b->bitpos >> 3;
        unsigned bit = byte < b->len ? (b->p[byte] >> (7 - (b->bitpos & 7))) & 1 : 0;
        v = (v << 1) | bit;
        b->bitpos++;
    }
    return v;
}

/* Canonical Huffman code over 16 symbols, at most 8 bits. */
typedef struct {
    u8 bits[16];
    u8 lookup[256], lookup_len[256];
} maphuff_t;

static bool maphuff_import(maphuff_t *h, bitreader_t *b)
{
    u32 histo[33] = { 0 }, code[16];
    int cur = 0;

    while (cur < 16) {
        int nb = (int)br_read(b, 4);
        if (nb != 1) {
            h->bits[cur++] = (u8)nb;
        } else {
            nb = (int)br_read(b, 4);
            if (nb == 1) {
                h->bits[cur++] = 1;
            } else {
                int rep = (int)br_read(b, 4) + 3;
                while (rep-- && cur < 16)
                    h->bits[cur++] = (u8)nb;
            }
        }
    }
    for (int i = 0; i < 16; i++) {
        if (h->bits[i] > 8) return false;
        histo[h->bits[i]]++;
    }
    u32 start = 0;
    for (int len = 32; len > 0; len--) {
        u32 next = (start + histo[len]) >> 1;
        histo[len] = start;
        start = next;
    }
    memset(h->lookup_len, 0, sizeof h->lookup_len);
    for (int i = 0; i < 16; i++) {
        if (!h->bits[i]) continue;
        code[i] = histo[h->bits[i]]++;
        int shift = 8 - h->bits[i];
        for (u32 v = code[i] << shift; v < ((code[i] + 1) << shift) && v < 256; v++) {
            h->lookup[v] = (u8)i;
            h->lookup_len[v] = h->bits[i];
        }
    }
    return true;
}

static int maphuff_decode(const maphuff_t *h, bitreader_t *b)
{
    size_t save = b->bitpos;
    u32 peek = br_read(b, 8);
    if (!h->lookup_len[peek])
        return -1;
    b->bitpos = save + h->lookup_len[peek];
    return h->lookup[peek];
}

static bool load_map(chd_t *c, char *err, size_t errcap)
{
    u32 n = c->hunk_count;

    c->type = calloc(n, 1);
    c->offset = calloc(n, sizeof(u64));
    c->length = calloc(n, sizeof(u32));
    c->crc = calloc(n, sizeof(u16));
    if (!c->type || !c->offset || !c->length || !c->crc) {
        snprintf(err, errcap, "out of memory");
        return false;
    }

    if (c->comp[0] == 0) { /* uncompressed image: four bytes per hunk */
        u8 *raw = malloc((size_t)n * 4);
        bool ok = raw && read_at(c, c->map_offset, raw, (size_t)n * 4);
        for (u32 i = 0; ok && i < n; i++) {
            c->type[i] = MAP_NONE;
            c->offset[i] = (u64)be_read(raw + i * 4, 4) * c->hunk_bytes;
            c->length[i] = c->hunk_bytes;
        }
        free(raw);
        if (!ok) snprintf(err, errcap, "cannot read the hunk map");
        return ok;
    }

    u8 hdr[16];
    if (!read_at(c, c->map_offset, hdr, 16)) {
        snprintf(err, errcap, "cannot read the hunk map header");
        return false;
    }
    u32 maplen = be_read(hdr, 4);
    u64 first = ((u64)be_read(hdr + 4, 2) << 32) | be_read(hdr + 6, 4);
    int lengthbits = hdr[12], selfbits = hdr[13], parentbits = hdr[14];

    u8 *raw = malloc(maplen);
    if (!raw || !read_at(c, c->map_offset + 16, raw, maplen)) {
        free(raw);
        snprintf(err, errcap, "cannot read the hunk map");
        return false;
    }

    bitreader_t b = { raw, maplen, 0 };
    maphuff_t h;
    memset(&h, 0, sizeof h);
    bool ok = maphuff_import(&h, &b);

    /* first pass: one compression type per hunk, run length encoded */
    int last = 0, rep = 0;
    for (u32 i = 0; ok && i < n; i++) {
        if (rep > 0) {
            c->type[i] = (u8)last;
            rep--;
            continue;
        }
        int val = maphuff_decode(&h, &b);
        if (val < 0) { ok = false; break; }
        if (val == MAP_RLE_SMALL) {
            c->type[i] = (u8)last;
            rep = 2 + maphuff_decode(&h, &b);
        } else if (val == MAP_RLE_LARGE) {
            c->type[i] = (u8)last;
            rep = 2 + 16 + (maphuff_decode(&h, &b) << 4);
            rep += maphuff_decode(&h, &b);
        } else {
            c->type[i] = (u8)(last = val);
        }
    }

    /* second pass: where each hunk lives */
    u64 cur = first, last_parent = 0;
    u32 last_self = 0;
    for (u32 i = 0; ok && i < n; i++) {
        u64 off = cur;
        u32 len = 0;
        u16 crc = 0;

        switch (c->type[i]) {
        case 0: case 1: case 2: case 3:
            len = br_read(&b, lengthbits);
            cur += len;
            crc = (u16)br_read(&b, 16);
            break;
        case MAP_NONE:
            len = c->hunk_bytes;
            cur += len;
            crc = (u16)br_read(&b, 16);
            break;
        case MAP_SELF:
            off = last_self = br_read(&b, selfbits);
            break;
        case MAP_PARENT:
            off = last_parent = br_read(&b, parentbits);
            break;
        case MAP_SELF1:
            last_self++;
            /* fall through */
        case MAP_SELF0:
            c->type[i] = MAP_SELF;
            off = last_self;
            break;
        case MAP_PARENT_SELF:
            c->type[i] = MAP_PARENT;
            off = last_parent = ((u64)i * c->hunk_bytes) / c->unit_bytes;
            break;
        case MAP_PARENT1:
            last_parent += c->hunk_bytes / c->unit_bytes;
            /* fall through */
        case MAP_PARENT0:
            c->type[i] = MAP_PARENT;
            off = last_parent;
            break;
        default:
            ok = false;
            break;
        }
        c->offset[i] = off;
        c->length[i] = len;
        c->crc[i] = crc;
    }

    free(raw);
    if (!ok) snprintf(err, errcap, "corrupt hunk map");
    return ok;
}

/* ---- hunks ---------------------------------------------------------------- */

/* CD codecs: sector data and subcode are compressed apart, and sectors whose
 * sync and ECC could be recomputed had them stripped. */
static bool decode_cd(chd_t *c, u32 codec, const u8 *src, u32 srclen, u8 *dst, bool *unsupported)
{
    u32 frames = c->hunk_bytes / FRAME_BYTES;
    u32 lenbytes = c->hunk_bytes < 65536 ? 2 : 3;
    u32 eccbytes = (frames + 7) / 8;
    u32 header = eccbytes + lenbytes;

    if (codec == TAG('c', 'd', 'f', 'l')) {
        /* The sector data taken as 16 bit stereo samples, high byte first,
         * in FLAC frames with nothing in front of them, then the subcode
         * deflated. Made for audio tracks, but the image builder picks
         * whichever codec gives the smallest hunk, so data sectors that
         * happen to look like a waveform end up here too. */
        u8 *sub = c->tmp + frames * 2352;
        size_t used = 0;
        if (!flac_decode_frames(src, srclen, c->pcm, frames * 2352 / 4, &used))
            return false;
        if (!inflate_raw(src + used, srclen - used, sub, frames * 96))
            memset(sub, 0, frames * 96);
        for (u32 i = 0; i < frames; i++) {
            u8 *sector = dst + i * FRAME_BYTES;
            const s16 *pcm = c->pcm + i * (2352 / 2);
            for (u32 k = 0; k < 2352 / 2; k++) {
                sector[k * 2] = (u8)((u16)pcm[k] >> 8);
                sector[k * 2 + 1] = (u8)pcm[k];
            }
            memcpy(sector + 2352, sub + i * 96, 96);
        }
        return true;
    }
    if (codec != TAG('c', 'd', 'l', 'z') && codec != TAG('c', 'd', 'z', 'l')) {
        /* a codec this reader does not know: reads as zeros */
        memset(dst, 0, c->hunk_bytes);
        *unsupported = true;
        return true;
    }
    if (srclen < header)
        return false;
    u32 baselen = ((u32)src[eccbytes] << 8) | src[eccbytes + 1];
    if (lenbytes > 2)
        baselen = (baselen << 8) | src[eccbytes + 2];
    if (header + baselen > srclen)
        return false;

    u8 *base = c->tmp, *sub = c->tmp + frames * 2352;
    bool ok;
    if (codec == TAG('c', 'd', 'l', 'z'))
        ok = lzma_raw(src + header, baselen, base, frames * 2352);
    else
        ok = inflate_raw(src + header, baselen, base, frames * 2352);
    if (!ok)
        return false;
    if (!inflate_raw(src + header + baselen, srclen - header - baselen, sub, frames * 96))
        memset(sub, 0, frames * 96);

    ecc_init();
    for (u32 i = 0; i < frames; i++) {
        u8 *sector = dst + i * FRAME_BYTES;
        memcpy(sector, base + i * 2352, 2352);
        memcpy(sector + 2352, sub + i * 96, 96);
        if (src[i / 8] & (1 << (i % 8)))
            ecc_generate(sector);
    }
    return true;
}

static bool load_hunk(chd_t *c, u32 hunk, int depth)
{
    if (hunk >= c->hunk_count)
        return false;
    if (hunk == c->cache_hunk)
        return true;
    c->cache_hunk = 0xFFFFFFFFu;
    c->cache_unsupported = false;

    switch (c->type[hunk]) {
    case 0: case 1: case 2: case 3:
        if (c->length[hunk] > c->hunk_bytes * 2 ||
            !read_at(c, c->offset[hunk], c->cbuf, c->length[hunk]))
            return false;
        if (!decode_cd(c, c->comp[c->type[hunk]], c->cbuf, c->length[hunk], c->cache,
                       &c->cache_unsupported))
            return false;
        break;
    case MAP_NONE:
        if (!read_at(c, c->offset[hunk], c->cache, c->hunk_bytes))
            return false;
        break;
    case MAP_SELF:
        if (depth > 2 || !load_hunk(c, (u32)c->offset[hunk], depth + 1))
            return false;
        break;
    default: /* parent images are not supported */
        return false;
    }
    c->cache_hunk = hunk;
    return true;
}

bool chd_read_frame(chd_t *c, u32 frame, u8 *out)
{
    u32 per_hunk = c->hunk_bytes / FRAME_BYTES;

    if (!load_hunk(c, frame / per_hunk, 0)) {
        memset(out, 0, 2352);
        return false;
    }
    memcpy(out, c->cache + (frame % per_hunk) * FRAME_BYTES, 2352);
    return true;
}

long chd_verify(chd_t *c, u32 *hunks, u32 *unsupported)
{
    long bad = 0;

    *hunks = c->hunk_count;
    *unsupported = 0;
    for (u32 i = 0; i < c->hunk_count; i++) {
        if (c->type[i] > MAP_NONE)
            continue;
        if (!load_hunk(c, i, 0)) {
            bad++;
        } else if (c->cache_unsupported) {
            (*unsupported)++;
        } else if (crc16(c->cache, c->hunk_bytes) != c->crc[i]) {
            bad++;
        }
    }
    return bad;
}

/* ---- metadata -------------------------------------------------------------- */

bool chd_metadata(chd_t *c, const char *tag, int index, char *out, size_t cap)
{
    u64 off = c->meta_offset;

    for (int guard = 0; off && guard < 1000; guard++) {
        u8 hdr[16];
        if (!read_at(c, off, hdr, 16))
            return false;
        u32 len = be_read(hdr + 4, 4) & 0x00FFFFFF;
        if (!memcmp(hdr, tag, 4) && index-- == 0) {
            if (len >= cap) len = (u32)cap - 1;
            if (!read_at(c, off + 16, out, len))
                return false;
            out[len] = '\0';
            return true;
        }
        off = be64(hdr + 8);
    }
    return false;
}

/* ---- open / close ----------------------------------------------------------- */

s64 chd_preload(chd_t *c)
{
    return c && hal_file_preload(c->f) ? hal_file_size(c->f) : 0;
}

void chd_close(chd_t *c)
{
    if (!c)
        return;
    hal_file_close(c->f);
    free(c->type); free(c->offset); free(c->length); free(c->crc);
    free(c->cache); free(c->cbuf); free(c->tmp); free(c->pcm);
    free(c);
}

chd_t *chd_open(const char *path, char *err, size_t errcap)
{
    u8 hdr[124];
    chd_t *c = calloc(1, sizeof *c);

    if (!c) { snprintf(err, errcap, "out of memory"); return NULL; }
    c->cache_hunk = 0xFFFFFFFFu;
    c->f = hal_file_open(path, err, errcap);
    if (!c->f) {
        chd_close(c);
        return NULL;
    }
    if (!hal_file_read(c->f, 0, hdr, sizeof hdr) || memcmp(hdr, "MComprHD", 8)) {
        snprintf(err, errcap, "not a CHD file");
        chd_close(c);
        return NULL;
    }
    if (be_read(hdr + 12, 4) != 5) {
        snprintf(err, errcap, "only CHD version 5 is supported (this is version %u)",
                 (unsigned)be_read(hdr + 12, 4));
        chd_close(c);
        return NULL;
    }
    for (int i = 0; i < 4; i++)
        c->comp[i] = be_read(hdr + 16 + i * 4, 4);
    c->logical = be64(hdr + 32);
    c->map_offset = be64(hdr + 40);
    c->meta_offset = be64(hdr + 48);
    c->hunk_bytes = be_read(hdr + 56, 4);
    c->unit_bytes = be_read(hdr + 60, 4);

    if (c->unit_bytes != FRAME_BYTES || c->hunk_bytes == 0 || c->hunk_bytes % FRAME_BYTES ||
        c->hunk_bytes > FRAME_BYTES * 64) {
        snprintf(err, errcap, "this CHD is not a CD image");
        chd_close(c);
        return NULL;
    }
    c->hunk_count = (u32)((c->logical + c->hunk_bytes - 1) / c->hunk_bytes);
    c->cache = malloc(c->hunk_bytes);
    c->cbuf = malloc(c->hunk_bytes * 2);
    c->tmp = malloc(c->hunk_bytes);
    c->pcm = malloc(c->hunk_bytes);
    if (!c->cache || !c->cbuf || !c->tmp || !c->pcm) {
        snprintf(err, errcap, "out of memory");
        chd_close(c);
        return NULL;
    }
    if (!load_map(c, err, errcap)) {
        chd_close(c);
        return NULL;
    }
    return c;
}
