/* A line of text over the picture for a moment ("STATE 2 SAVED"), drawn on
 * a copy of the frame so the console's own picture is never touched. */
#ifndef SATON_OSD_H
#define SATON_OSD_H

#include "types.h"

typedef struct osd {
    char text[32];
    int  frames;        /* left to show it */
    u32  *buf;          /* the copy, made when first needed */
    size_t cap;         /* pixels it holds */
} osd_t;

/* Shows text (capitals, digits and spaces) for the given frames. */
void osd_show(osd_t *o, const char *text, int frames);
/* The frame to present: fb itself when there is nothing to show, else the
 * copy with the text in its lower left corner. Counts the frame down. */
const u32 *osd_frame(osd_t *o, const u32 *fb, int stride, int width, int height);
void osd_free(osd_t *o);

#endif
