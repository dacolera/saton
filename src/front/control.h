#ifndef SATON_CONTROL_H
#define SATON_CONTROL_H

#include "saturn.h"

/* Control mode: another program drives the emulator through a channel in
 * a directory (DIR/saton.sock), one request at a time, and the emulator
 * waits between requests. A request is a list of commands, one per line:
 *
 *   step N            run N frames with the buttons held
 *   hold BUTTONS      buttons held from now on (a+start, none)
 *   press BUTTONS [N] hold them for N frames (6), then let go
 *   key CODE [N]      hold a Saturn keyboard key (hex code, ST-TECH-45) for
 *                     N frames (6), with the keyboard on a port
 *   type TEXT         type letters, digits, - . , / on it, _ for a space
 *                     and \r for Enter, a key every 8 frames
 *   shot [FILE]       the last frame as PNG (DIR/screen.png)
 *   peek ADDR LEN     bytes of memory, in hex
 *   poke ADDR VALUE [SIZE]
 *   save [FILE]       the whole machine to a file (DIR/state)
 *   load [FILE]       back to a saved state
 *   speed real|max    pace of the frames run: the console's, or flat out
 *   status            nothing; the answer always has the state
 *   quit              leave the emulator
 *
 * The answer is a JSON object with the state of the machine, what the
 * commands printed, and the anomaly that stopped the request, if any.
 * A watchdog looks at every frame: an illegal instruction on an SH-2, the
 * main CPU running outside memory or taking no interrupt for 10 seconds stop the
 * request at once and leave DIR/anomaly.png and DIR/anomaly.state. */
typedef struct control control_t;

control_t *control_open(const char *dir, bool realtime, char *err, size_t errcap);
void control_close(control_t *c);
/* After every frame: the watchdog, and the request moves on. */
void control_frame(control_t *c, saturn_t *sat);
/* True when no request is running: the emulator should wait. */
bool control_paused(const control_t *c);
/* While paused: waits up to timeout_ms for a request and starts it. */
void control_poll(control_t *c, saturn_t *sat, int timeout_ms);
u16  control_pad(const control_t *c); /* buttons held, active low */
/* adds the Saturn keyboard keys a key or type command holds down */
void control_keys(const control_t *c, u8 kb[32]);
bool control_realtime(const control_t *c);
bool control_quit(const control_t *c);
/* The disc's identity and what it needs that the emulator lacks (NULL:
 * nothing), for the answers. */
void control_set_game(control_t *c, const char *id, const char *needs);

#endif
