#ifndef SATON_PNG_H
#define SATON_PNG_H

#include <stdbool.h>
#include <stdint.h>

/* Writes width x height pixels of 0x00RRGGBB (rows stride apart) as a PNG
 * file, uncompressed, through hal_file_save. */
bool png_save(const char *path, const uint32_t *fb, int stride, int width, int height);

#endif
