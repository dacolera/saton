/* Tests of the controller layout: kernel events in, Saturn pad bits out. */
#include "../src/platform/linux/gamepad.h"
#include "hal.h"

#include <linux/input.h>
#include <stdio.h>
#include <string.h>

static int checks, failures;

#define CHECK_PAD(s, want) do { \
        u16 got_ = pad_state_bits(s), want_ = (u16)(want); checks++; \
        if (got_ != want_) { failures++; \
            printf("FAIL %s:%d: pad %04X, expected %04X\n", __FILE__, __LINE__, got_, want_); } \
    } while (0)

/* a controller with a hat, two sticks from 0 to 255 at 128, analog
 * triggers resting at 0 and, when asked, digital ones as well */
static void make(pad_state_t *s, bool digital_triggers)
{
    memset(s, 0, sizeof *s);
    for (int i = 0; i < PAD_ABS; i++) {
        s->has_abs[i] = true;
        s->min[i] = i < 4 ? 0 : -1;
        s->max[i] = i < 4 ? 255 : 1;
        s->rest[i] = s->value[i] = i < 2 ? 128 : 0;
        s->live[i] = true;
    }
    s->has_tl2 = s->has_tr2 = digital_triggers;
}

static void press(pad_state_t *s, int code, int value) { pad_state_event(s, EV_KEY, code, value); }

int main(void)
{
    pad_state_t s;
    make(&s, true);
    CHECK_PAD(&s, 0xFFFF);

    /* face buttons in the Saturn order: A B C below, X Y Z above */
    static const struct { int code; u16 bit; } buttons[] = {
        { BTN_WEST, 1 << 10 }, { BTN_SOUTH, 1 << 8 }, { BTN_EAST, 1 << 9 },
        { BTN_TL, 1 << 6 }, { BTN_NORTH, 1 << 5 }, { BTN_TR, 1 << 4 },
        { BTN_TL2, 1 << 3 }, { BTN_TR2, 1 << 7 }, { BTN_START, 1 << 11 },
        { BTN_DPAD_UP, 1 << 12 }, { BTN_DPAD_DOWN, 1 << 13 },
        { BTN_DPAD_LEFT, 1 << 14 }, { BTN_DPAD_RIGHT, 1 << 15 },
    };
    for (size_t i = 0; i < sizeof buttons / sizeof *buttons; i++) {
        press(&s, buttons[i].code, 1);
        CHECK_PAD(&s, ~buttons[i].bit);
        press(&s, buttons[i].code, 0);
    }
    CHECK_PAD(&s, 0xFFFF);
    press(&s, BTN_SELECT, 1);   /* not on the Saturn pad */
    press(&s, BTN_MODE, 1);
    CHECK_PAD(&s, 0xFFFF);
    press(&s, BTN_SELECT, 0);
    press(&s, BTN_MODE, 0);

    /* hat */
    pad_state_event(&s, EV_ABS, ABS_HAT0X, -1);
    pad_state_event(&s, EV_ABS, ABS_HAT0Y, 1);
    CHECK_PAD(&s, ~(1 << 14 | 1 << 13));
    pad_state_event(&s, EV_ABS, ABS_HAT0X, 0);
    pad_state_event(&s, EV_ABS, ABS_HAT0Y, 0);

    /* left stick: a little does nothing, half way out is a direction */
    pad_state_event(&s, EV_ABS, ABS_X, 160);
    CHECK_PAD(&s, 0xFFFF);
    pad_state_event(&s, EV_ABS, ABS_X, 250);
    pad_state_event(&s, EV_ABS, ABS_Y, 5);
    CHECK_PAD(&s, ~(1 << 15 | 1 << 12));
    /* the hat wins over the stick */
    pad_state_event(&s, EV_ABS, ABS_HAT0X, -1);
    CHECK_PAD(&s, ~(1 << 14 | 1 << 12));
    pad_state_event(&s, EV_ABS, ABS_HAT0X, 0);
    pad_state_event(&s, EV_ABS, ABS_X, 128);
    pad_state_event(&s, EV_ABS, ABS_Y, 128);

    /* with digital triggers the analog axes are left alone */
    pad_state_event(&s, EV_ABS, ABS_Z, 255);
    CHECK_PAD(&s, 0xFFFF);

    /* without them, the analog triggers count half way down */
    make(&s, false);
    pad_state_event(&s, EV_ABS, ABS_Z, 100);
    CHECK_PAD(&s, 0xFFFF);
    pad_state_event(&s, EV_ABS, ABS_Z, 200);
    pad_state_event(&s, EV_ABS, ABS_RZ, 255);
    CHECK_PAD(&s, ~(1 << 3 | 1 << 7));

    /* a "trigger" that rests in the middle, as some right sticks do, needs
     * to go most of the way */
    make(&s, false);
    s.rest[2] = s.value[2] = 128;
    pad_state_event(&s, EV_ABS, ABS_Z, 180);
    CHECK_PAD(&s, 0xFFFF);
    pad_state_event(&s, EV_ABS, ABS_Z, 240);
    CHECK_PAD(&s, ~(1 << 3));

    /* a wireless receiver whose controller is off reports the sticks at 0
     * and the hat up: nothing counts until they send an event */
    make(&s, true);
    for (int i = 0; i < PAD_ABS; i++)
        s.live[i] = false;
    s.value[0] = s.value[1] = 0;
    s.value[5] = -1;
    CHECK_PAD(&s, 0xFFFF);
    pad_state_event(&s, EV_ABS, ABS_X, 0);
    CHECK_PAD(&s, ~(1 << 14));

    /* drivers that send the left face button as BTN_X (= BTN_NORTH) */
    make(&s, true);
    s.swap_xy = true;
    press(&s, BTN_NORTH, 1);
    CHECK_PAD(&s, ~(1 << 10));
    press(&s, BTN_NORTH, 0);
    press(&s, BTN_WEST, 1);
    CHECK_PAD(&s, ~(1 << 5));

    /* the 3D Control Pad's analog mode: stick X and Y, R and L triggers */
    u8 a[4];
#define CHECK_ANALOG(x, y, r, l) do { pad_state_analog(&s, a); checks++; \
        if (a[0] != (x) || a[1] != (y) || a[2] != (r) || a[3] != (l)) { failures++; \
            printf("FAIL %s:%d: analog %u %u %u %u\n", __FILE__, __LINE__, a[0], a[1], a[2], a[3]); } \
    } while (0)
    make(&s, false);
    CHECK_ANALOG(128, 128, 0, 0);
    pad_state_event(&s, EV_ABS, ABS_X, 0);
    pad_state_event(&s, EV_ABS, ABS_Y, 255);
    pad_state_event(&s, EV_ABS, ABS_RZ, 255);
    pad_state_event(&s, EV_ABS, ABS_Z, 51);
    CHECK_ANALOG(0, 255, 255, 51);
    /* a stick that never moved stays centred; a digital trigger is all in */
    make(&s, true);
    s.live[0] = false;
    s.value[0] = 0;
    press(&s, BTN_TL2, 1);
    CHECK_ANALOG(128, 128, 0, 255);


    /* Select is a shift: R, L, right and left ask for the save state
     * actions and do not reach the game, then or later while held */
    {
        pad_state_t p;
        make(&p, true);
        u16 bits;
        unsigned a;
#define SHIFT(want_bits, want_actions) do { \
            bits = pad_state_bits(&p); a = pad_state_shift(&p, &bits); checks++; \
            if (bits != (u16)(want_bits) || a != (unsigned)(want_actions)) { failures++; \
                printf("FAIL %s:%d: shift %04X %X, expected %04X %X\n", __FILE__, __LINE__, \
                       bits, a, (u16)(want_bits), (unsigned)(want_actions)); } \
        } while (0)
        press(&p, BTN_TR2, 1);
        SHIFT(~(1 << 7), 0);                     /* R alone is the game's */
        press(&p, BTN_TR2, 0);
        press(&p, BTN_SELECT, 1);
        SHIFT(0xFFFF, 0);
        press(&p, BTN_TR2, 1);
        SHIFT(0xFFFF, HAL_ACTION_SAVE_STATE);    /* once, when pressed */
        SHIFT(0xFFFF, 0);
        press(&p, BTN_TL2, 1);
        SHIFT(0xFFFF, HAL_ACTION_LOAD_STATE);
        press(&p, BTN_DPAD_RIGHT, 1);
        SHIFT(0xFFFF, HAL_ACTION_NEXT_SLOT);
        press(&p, BTN_DPAD_RIGHT, 0);
        press(&p, BTN_DPAD_LEFT, 1);
        SHIFT(0xFFFF, HAL_ACTION_PREV_SLOT);
        press(&p, BTN_DPAD_LEFT, 0);
        press(&p, BTN_TL2, 0);
        press(&p, BTN_START, 1);
        SHIFT(0xFFFF, 0);                        /* Start with Select: quitting */
        press(&p, BTN_START, 0);
        press(&p, BTN_SELECT, 0);
        SHIFT(0xFFFF, 0);                        /* R still held: kept from the game */
        press(&p, BTN_A, 1);
        SHIFT((u16)~(1 << 8), 0);                /* what is pressed now is the game's */
        press(&p, BTN_TR2, 0);
        SHIFT((u16)~(1 << 8), 0);
        press(&p, BTN_TR2, 1);
        SHIFT((u16)~((1 << 8) | (1 << 7)), 0);   /* R again, let go in between */
#undef SHIFT
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
