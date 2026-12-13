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
    int64_t ts_us; /* monotonic capture timestamp */
    uint8_t count;
    bool home_pressed;
    bool injected;
    gt911_point_t pts[GT911_MAX_POINTS];
} gt911_frame_t;

/* Power up GT911 (GPIO2 active-low), select I2C address 0x5D via RST/INT handshake, verify "911",
 * and start dedicated Core-1 interrupt-driven reader task so e-ink scans never drop fast taps. */
esp_err_t gt911_touch_init(void);

/* Pop next timestamped touch frame from the lock-free queue (populated by Core-1 GT911 task
 * or by gt911_touch_inject). Non-blocking; returns false when queue is empty. */
bool gt911_touch_pop(gt911_frame_t *out);

/* Inject a simulated real touch frame into the exact same OS touch queue (used for USB test harness). */
bool gt911_touch_inject(const gt911_frame_t *frame);

/* Number of frames dropped due to queue overflow (diagnostic counter, should stay 0). */
uint32_t gt911_touch_dropped_count(void);

#ifdef __cplusplus
}
#endif
