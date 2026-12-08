#ifndef SATON_TYPES_H
#define SATON_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

/* The Saturn is big-endian everywhere; memory is kept as raw bytes. */
static inline u32 be_read(const u8 *p, unsigned size)
{
    switch (size) {
    case 1:  return p[0];
    case 2:  return ((u32)p[0] << 8) | p[1];
    default: return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
    }
}

static inline void be_write(u8 *p, u32 v, unsigned size)
{
    switch (size) {
    case 1:  p[0] = (u8)v; break;
    case 2:  p[0] = (u8)(v >> 8); p[1] = (u8)v; break;
    default: p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; break;
    }
}

#endif
