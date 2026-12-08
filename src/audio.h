#ifndef SATON_AUDIO_H
#define SATON_AUDIO_H

#include "types.h"

/* Live sound output: 44.1 kHz, 16 bit, stereo. */
typedef struct audio audio_t;

/* volume: 0 to 100 */
audio_t *audio_open(const char *name, int volume, char *err, size_t errcap);
void audio_write(audio_t *a, const s16 *samples, int frames);
unsigned audio_underruns(const audio_t *a); /* times the server ran out of data */
void audio_close(audio_t *a);

#endif
