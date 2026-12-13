#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GT911_MAX_POINTS 5

typedef struct {
    uint8_t id;
    uint16_t x; /* 0..479 portrait */
    uint16_t y; /* 0..799 portrait */
} gt911_point_t;

typedef struct {
    uint8_t count;
    bool home_pressed;
    gt911_point_t pts[GT911_MAX_POINTS];
} gt911_frame_t;

/* Power up GT911 (GPIO2 active-low), select I2C address 0x5D via RST/INT handshake, verify "911". */
esp_err_t gt911_touch_init(void);

/* Non-blocking poll of GT911 status (0x814E). Returns true if a fresh touch frame was read & acked. */
bool gt911_touch_poll(gt911_frame_t *out);

#ifdef __cplusplus
}
#endif
