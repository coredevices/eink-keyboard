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

#ifdef __cplusplus
}
#endif
