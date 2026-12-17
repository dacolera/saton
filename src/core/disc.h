#ifndef SATON_DISC_H
#define SATON_DISC_H

#include "types.h"

#define DISC_SECTOR_SIZE 2352
#define DISC_MAX_TRACKS  99

/* FAD (frame address) counts sectors from the start of the disc; the first
 * sector of track 1 is FAD 150. */
typedef struct disc_track {
    int  number;
    bool audio;
    u32  fad_begin;   /* first sector, pregap included */
    u32  fad;         /* index 01, what the table of contents reports */
    u32  frames;      /* from fad_begin to the end of the track */
} disc_track_t;

typedef struct disc disc_t;

disc_t *disc_open(const char *path, char *err, size_t errcap);
void disc_close(disc_t *d);
/* Reads the whole image into memory (see hal_file_preload): for play,
 * where waiting on the drive in the middle of a frame would be felt.
 * Returns the bytes now held in memory. */
s64  disc_preload(disc_t *d);
int  disc_track_count(const disc_t *d);
const disc_track_t *disc_track(const disc_t *d, int index);
u32  disc_leadout_fad(const disc_t *d);
/* Microseconds the pickup takes to travel from one frame address to
 * another, on top of what any seek costs. */
u32  disc_travel_us(u32 from, u32 to);

/* Reads one raw 2352-byte sector. Sectors outside any track come back as
 * zeros. Returns false on a read or decompression error. */
bool disc_read_sector(disc_t *d, u32 fad, u8 *out);

/* CHD images only: checks every hunk against its stored CRC. Returns the
 * number of bad hunks, or -1 if the image is not a CHD. */
long disc_verify(disc_t *d, u32 *hunks, u32 *unsupported);

/* ---- chd.c -------------------------------------------------------------- */

typedef struct chd chd_t;

chd_t *chd_open(const char *path, char *err, size_t errcap);
void chd_close(chd_t *c);
s64  chd_preload(chd_t *c);
bool chd_read_frame(chd_t *c, u32 frame, u8 *out); /* 2352 bytes */
/* Copies the index-th metadata entry with this tag as a string. */
bool chd_metadata(chd_t *c, const char *tag, int index, char *out, size_t cap);
long chd_verify(chd_t *c, u32 *hunks, u32 *unsupported);

#endif
