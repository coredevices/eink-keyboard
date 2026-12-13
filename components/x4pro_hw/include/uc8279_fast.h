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
    UC8279_PROFILE_BALANCED = 0, /* 1F-B / 3F-W asymmetric clean 4-shade */
    UC8279_PROFILE_ULTRAFAST,    /* 1F-B / 2F-W max FPS */
    UC8279_PROFILE_CRISP,        /* 2F-B / 4F-W deepest contrast + max white clear */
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

/* Full 480x800 stock OTP clearing refresh (draws top half + initial bottom half cleanly). */
esp_err_t uc8279_fast_full_clean(const uint8_t *top_fb_2bpp, const uint8_t *bot_fb_2bpp);

/* Crisp stock differential DU partial update strictly for the top chat region (y = 54..395).
 * Only called when sending a message or clearing chat; never touches bottom 480x400 keyboard! */
esp_err_t uc8279_fast_update_top_chat(const uint8_t *prev_top_2bpp, const uint8_t *new_top_2bpp);

/* Submit latest bottom-half 480x400 2bpp framebuffer and mark dirty rect (x: 0..479, ly: 0..399). */
void uc8279_fast_submit_bottom(const uint8_t *bot_fb_2bpp, int x0, int ly0, int x1, int ly1);

/* Execute one fast partial scan strictly within the bottom 480x400 half for any active pixels. */
esp_err_t uc8279_fast_step(uc8279_scan_stats_t *stats);

/* Returns true if any pixel in the bottom 480x400 half still needs pulses. */
bool uc8279_fast_has_work(void);

/* Power down UC8279 analog rails (0x02 POF) when idle so glass rests at 0 V. */
esp_err_t uc8279_fast_power_off(void);

void uc8279_fast_set_profile(uc8279_profile_t profile);
uc8279_profile_t uc8279_fast_get_profile(void);
const char *uc8279_fast_profile_name(uc8279_profile_t profile);

/* --- Full-screen 480x800 high-FPS 1bpp video/watchface mode ---
 * Framebuffer layout is native UC8279 controller scan order (480 gates x 100 bytes = 48,000 B):
 *   gate cy = 479 - x (0..479), column byte cb = y >> 3 (0..99), bit = 0x80 >> (y & 7)
 *   bit value: 1 = white, 0 = black. */
#define X4_VID_FB_BYTES (X4_PANEL_W * (X4_PANEL_H / 8)) /* 48,000 bytes */

/* Clean OTP full-screen clear (init_white ? white : black), then arm 1F fast-video LUT. */
esp_err_t uc8279_fast_video_begin(bool init_white);

/* Submit next 480x800 1bpp frame: waits for prior DRF, uploads only dirty rect, triggers next DRF
 * asynchronously so CPU can render the following frame in parallel during panel BUSY! */
esp_err_t uc8279_fast_video_present(const uint8_t *fb_1bpp, uc8279_scan_stats_t *stats);

/* Finish in-flight video DRF, restore idle PLL/PTOUT, and power off rails cleanly. */
esp_err_t uc8279_fast_video_end(void);

#ifdef __cplusplus
}
#endif
