#ifndef SATON_WINDOW_H
#define SATON_WINDOW_H

#include "types.h"

/* A window to show frames in and a keyboard to read the pad from.
 *
 * Keys: arrows = d-pad, Enter = Start, Z X C = A B C, A S D = X Y Z,
 * Q W = L R, Esc = quit. */
typedef struct window window_t;

window_t *window_open(const char *title, int width, int height, bool fullscreen, char *err, size_t errcap);
void window_close(window_t *w);

/* Handles pending events. Fills in the pad state (Saturn layout, active
 * low) and returns false once the user asked to quit. */
bool window_poll(window_t *w, u16 *pad);

/* Shows a frame of 0x00RRGGBB pixels, scaled to the window. */
void window_present(window_t *w, const u32 *fb, int stride, int width, int height);

/* Sleeps until the next frame is due. */
void window_wait_frame(window_t *w, long frame_ns);

#endif
