/* Showing frames through Vulkan, on a window the X11 backend created.
 * libvulkan and libxcb are loaded when the window opens, so the program
 * still starts on a machine without them and keeps the X11 path. */
#ifndef SATON_VULKAN_H
#define SATON_VULKAN_H

#include "types.h"

#include <stddef.h>

typedef struct vkp vkp_t;

/* Returns NULL, with the reason in err, when Vulkan cannot show frames on
 * that window. name receives the device in use. */
vkp_t *vkp_open(u32 window, char *name, size_t namecap, char *err, size_t errcap);
void vkp_close(vkp_t *v);
/* Shows a frame of 0x00RRGGBB pixels on a win_w x win_h window, in 4:3
 * or filling it, scaled sharp (see vulkan.c) or with no filter, waiting
 * for the screen as the driver sees fit. Returns false when the device was
 * lost and Vulkan should not be used any more. */
bool vkp_present(vkp_t *v, const u32 *fb, int stride, int width, int height, int win_w, int win_h,
                 bool fill, bool sharp);

#endif
