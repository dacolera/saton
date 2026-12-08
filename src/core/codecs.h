#ifndef SATON_CODECS_H
#define SATON_CODECS_H

#include "types.h"

/* Raw deflate stream (no zlib or gzip wrapper). True when dst was filled. */
bool inflate_raw(const u8 *src, size_t srclen, u8 *dst, size_t dstlen);

/* Raw LZMA stream with lc=3, lp=0, pb=2. True when dst was filled. */
bool lzma_raw(const u8 *src, size_t srclen, u8 *dst, size_t dstlen);

/* FLAC frames with no stream header before them, one or two channels of 16
 * bit samples. Fills dst with samples pairs (left, right) and sets used to
 * the number of source bytes the frames took. */
bool flac_decode_frames(const u8 *src, size_t srclen, s16 *dst, size_t samples, size_t *used);

#endif
