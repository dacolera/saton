/* Game controllers on Linux, read straight from the kernel's event
 * devices (/dev/input/eventN), in the order they were found. */
#ifndef SATON_GAMEPAD_H
#define SATON_GAMEPAD_H

#include "types.h"

typedef struct gamepads gamepads_t;

gamepads_t *gamepads_open(void);
void gamepads_close(gamepads_t *g);
/* Reads what happened since the last call and picks up controllers
 * plugged in or out. Fills in, Saturn layout and active low, every
 * controller together (all) and the first two apart (pad), with the first
 * two's analog state: stick X and Y (128 centred), R and L triggers (0 at
 * rest). Returns how many controllers there are. */
int gamepads_poll(gamepads_t *g, u16 *all, u16 pad[2], u8 analog[2][4]);
/* True once Select and Start have been held together for a second on one
 * controller: the way to quit without a keyboard. */
bool gamepads_quit(const gamepads_t *g);
/* The actions asked for on any controller since the last call (HAL_ACTION_*). */
unsigned gamepads_actions(gamepads_t *g);

/* The state of one controller, apart from the device, for the tests. */
#define PAD_ABS 6   /* X, Y, Z, RZ, HAT0X, HAT0Y */
typedef struct {
    u8   keys[0x300 / 8];    /* pressed buttons, by key code */
    int  value[PAD_ABS], min[PAD_ABS], max[PAD_ABS], rest[PAD_ABS];
    bool has_abs[PAD_ABS];
    bool live[PAD_ABS];      /* has sent an event since it was opened */
    bool has_tl2, has_tr2;   /* digital triggers: the analog ones are not used */
    bool swap_xy;            /* drivers that send the left face button as BTN_X */
    u16  shifted;            /* Saturn buttons pressed with Select held, still down */
} pad_state_t;

void pad_state_event(pad_state_t *s, int type, int code, int value);
u16 pad_state_bits(const pad_state_t *s);
/* Select works as a shift: while it is held the controller's buttons are
 * not the game's, and pressing R, L, right or left asks for an action
 * (HAL_ACTION_*); a button pressed that way stays away from the game until
 * it is let go. Takes the controller's Saturn bits (pad_state_bits), takes
 * out what the game must not see and returns the actions just asked for. */
unsigned pad_state_shift(pad_state_t *s, u16 *bits);
void pad_state_analog(const pad_state_t *s, u8 out[4]);

#endif
