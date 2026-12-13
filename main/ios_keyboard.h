#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Serial event kinds delivered from input.c (0xA7 <kind> <value>). */
enum {
    IOS_KB_EVT_KEY_DOWN = 1,
    IOS_KB_EVT_KEY_UP = 2,
    IOS_KB_EVT_CONTROL = 3,
};

/* Control payload bits for IOS_KB_EVT_CONTROL. */
enum {
    IOS_KB_CTL_SHIFT_DOWN = 1,
    IOS_KB_CTL_SHIFT_UP = 2,
    IOS_KB_CTL_CAPS_ON = 3,
    IOS_KB_CTL_CAPS_OFF = 4,
    IOS_KB_CTL_PAGE_123 = 5,
    IOS_KB_CTL_PAGE_SYM = 6,
    IOS_KB_CTL_PAGE_ABC = 7,
    IOS_KB_CTL_CLEAR = 8,
    IOS_KB_CTL_SOUND_ON = 9,
    IOS_KB_CTL_SOUND_OFF = 10,
    IOS_KB_CTL_CLEAN = 11,
};

void ios_keyboard_push_event(uint8_t kind, uint8_t value);
void ios_keyboard_run(void);
