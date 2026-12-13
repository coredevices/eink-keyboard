#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define X4_PANEL_W 480
#define X4_PANEL_H 800

/* Active fast-refresh region strictly constrained to the bottom half: 480 x 400 (y = 400..799). */
#define X4_KB_Y0 400
#define X4_KB_W 480
#define X4_KB_H 400
#define X4_KB_FB_BYTES (X4_KB_W * X4_KB_H / 4)

typedef enum {
    UC8279_PROFILE_BALANCED = 0, /* 2-frame pulse, 4-shade grayscale */
    UC8279_PROFILE_ULTRAFAST,    /* 1-frame pulse, highest FPS */
    UC8279_PROFILE_CRISP,        /* 4-frame pulse, deepest contrast */
    UC8279_PROFILE_COUNT,
} uc8279_profile_t;

typedef struct {
    uint32_t upload_us;
    uint32_t busy_us;
    uint32_t total_us;
    uint16_t win_w;
    uint16_t win_h;
    uint32_t active_pixels;
    bool scanned;
} uc8279_scan_stats_t;

/* Assert power latch (GPIO 1), configure SPI2 + control GPIOs, reset and initialize UC8279 (0x68). */
esp_err_t uc8279_fast_init(void);

/* Full 480x800 stock OTP clearing refresh (draws static top half + initial bottom half cleanly).
 * top_fb_2bpp: 480x400 2bpp framebuffer for y=0..399 (0=white..3=black); thresholded to crisp B/W.
 * bot_fb_2bpp: 480x400 2bpp framebuffer for y=400..799 (0=white..3=black); syncs bottom-half state. */
esp_err_t uc8279_fast_full_clean(const uint8_t *top_fb_2bpp, const uint8_t *bot_fb_2bpp);

/* Submit latest bottom-half 480x400 2bpp framebuffer and mark dirty rect (in local bottom-half coords
 * x: 0..479, ly: 0..399) for the optical dose planner. Does not touch top half y=0..399. */
void uc8279_fast_submit_bottom(const uint8_t *bot_fb_2bpp, int x0, int ly0, int x1, int ly1);

/* Execute one fast partial scan strictly within the bottom 480x400 half for any active pixels.
 * Returns ESP_OK; stats->scanned is false when every pixel in the bottom half has settled. */
esp_err_t uc8279_fast_step(uc8279_scan_stats_t *stats);

/* Returns true if any pixel in the bottom 480x400 half still needs pulses to reach its target shade. */
bool uc8279_fast_has_work(void);

/* Power down UC8279 analog rails (0x02 POF) when idle so glass rests at 0 V. */
esp_err_t uc8279_fast_power_off(void);

/* Select fast pulse profile (Balanced / UltraFast / Crisp). */
void uc8279_fast_set_profile(uc8279_profile_t profile);
uc8279_profile_t uc8279_fast_get_profile(void);
const char *uc8279_fast_profile_name(uc8279_profile_t profile);

#ifdef __cplusplus
}
#endif
