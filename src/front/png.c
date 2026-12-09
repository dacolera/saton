/* PNG writer. The picture goes in stored (uncompressed) deflate blocks:
 * a few hundred kilobytes for a Saturn screen, and no compressor needed. */
#include "png.h"
#include "hal.h"

#include <stdlib.h>
#include <string.h>

static uint32_t crc_table[256];

static uint32_t crc32_of(const uint8_t *p, size_t n)
{
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_table[i] = c;
        }
    uint32_t c = 0xFFFFFFFFu;
    while (n--)
        c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static uint8_t *put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
    return p + 4;
}

/* A chunk of len data bytes already at p + 8: fills in length, type and CRC. */
static uint8_t *chunk(uint8_t *p, const char *type, size_t len)
{
    put32(p, (uint32_t)len);
    memcpy(p + 4, type, 4);
    return put32(p + 8 + len, crc32_of(p + 4, len + 4));
}

bool png_save(const char *path, const uint32_t *fb, int stride, int width, int height)
{
    if (width <= 0 || height <= 0)
        return false;
    size_t row = (size_t)width * 3 + 1, raw = row * (size_t)height;
    size_t blocks = raw / 65535 + 1;
    size_t idat = 2 + raw + blocks * 5 + 4;
    size_t total = 8 + (12 + 13) + (12 + idat) + 12;
    uint8_t *buf = malloc(total);
    if (!buf)
        return false;

    uint8_t *p = buf;
    memcpy(p, "\x89PNG\r\n\x1a\n", 8);
    p += 8;

    uint8_t *d = p + 8;
    d = put32(d, (uint32_t)width);
    d = put32(d, (uint32_t)height);
    d[0] = 8; d[1] = 2; d[2] = 0; d[3] = 0; d[4] = 0; /* 8 bit RGB */
    p = chunk(p, "IHDR", 13);

    d = p + 8;
    *d++ = 0x78; *d++ = 0x01;                          /* zlib, no compression */
    uint32_t a = 1, b = 0;                             /* Adler-32 */
    size_t left = raw, x = 0;
    int y = 0;
    while (left > 0) {
        size_t n = left > 65535 ? 65535 : left;
        left -= n;
        *d++ = left ? 0 : 1;
        *d++ = (uint8_t)n; *d++ = (uint8_t)(n >> 8);
        *d++ = (uint8_t)~n; *d++ = (uint8_t)(~n >> 8);
        for (size_t i = 0; i < n; i++) {
            uint8_t v;
            if (x == 0) {
                v = 0;                                 /* filter: none */
            } else {
                size_t px = (x - 1) / 3, ch = (x - 1) % 3;
                v = (uint8_t)(fb[(size_t)y * (size_t)stride + px] >> (16 - 8 * ch));
            }
            *d++ = v;
            a = (a + v) % 65521;
            b = (b + a) % 65521;
            if (++x == row) { x = 0; y++; }
        }
    }
    d = put32(d, (b << 16) | a);
    p = chunk(p, "IDAT", (size_t)(d - (p + 8)));
    p = chunk(p, "IEND", 0);

    bool ok = hal_file_save(path, buf, (size_t)(p - buf));
    free(buf);
    return ok;
}
