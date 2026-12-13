#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    X4_KB_EVT_KEY_DOWN = 1,
    X4_KB_EVT_KEY_UP   = 2,
    X4_KB_EVT_CONTROL  = 3,
};

/* Matches IOS_KB_CTL_* so tools/web_keyboard.py works across all boards. */
enum {
    X4_KB_CTL_SHIFT_DOWN    = 1,
    X4_KB_CTL_SHIFT_UP      = 2,
    X4_KB_CTL_CAPS_ON       = 3,
    X4_KB_CTL_CAPS_OFF      = 4,
    X4_KB_CTL_PAGE_123      = 5,
    X4_KB_CTL_PAGE_SYM      = 6,
    X4_KB_CTL_PAGE_ABC      = 7,
    X4_KB_CTL_CLEAR         = 8,
    X4_KB_CTL_CLEAN         = 11,
    X4_KB_CTL_CYCLE_PROFILE = 12,
    X4_KB_CTL_DUMP_STATE    = 13,
};

void x4_keyboard_push_event(uint8_t type, uint8_t code);
void x4_keyboard_run(void);

#ifdef __cplusplus
}
#endif
