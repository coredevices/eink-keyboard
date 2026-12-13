#include "ios_keyboard.h"
#include "ios_font.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef HOST_PREVIEW
#include "sdkconfig.h"
#ifdef CONFIG_IDF_TARGET_ESP32
#include "driver/spi_master.h"
#else
#include "display_config.h"
#include "game_audio.h"
#include "input.h"
#include "screen.h"
#endif
#include "fast_display.h"
#include "game_view.h"
#include "player_fps.h"
#include "ssd1681_fast.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#endif

/* 4-shade grayscale values packed into 200x200 2bpp framebuffer (4 pixels/byte,
 * leftmost pixel in bits 1:0). Matches epd_fast gray_plan: 0=White, 1=Light, 2=Dark, 3=Black. */
enum {
    SHADE_W = 0,
    SHADE_L = 1,
    SHADE_D = 2,
    SHADE_K = 3,
};

#define KB_W 200
#define KB_H 200
#define KB_FB_BYTES (KB_W * KB_H / 4)

/* Authentic iPhone Light keyboard geometry fitted to 200x200. */
#define KB_TOP_H 62
#define KB_KEY_H 25
#define KB_ROW_PITCH 33
#define KB_ROW0_Y 70
#define KB_ROW1_Y (KB_ROW0_Y + KB_ROW_PITCH)
#define KB_ROW2_Y (KB_ROW1_Y + KB_ROW_PITCH)
#define KB_ROW3_Y (KB_ROW2_Y + KB_ROW_PITCH)
#define KB_KEY_RADIUS 3

#define KB_MAX_POPUPS 4
#define KB_TEXT_MAX 256

/* Popup animation timings (microseconds) tuned for crisp 30 fps e-paper. */
#define POPUP_GROW_US 66000
#define POPUP_MIN_HOLD_US 135000
#define POPUP_SHRINK_US 99000
#define MOD_FLASH_US 110000
#define CURSOR_BLINK_US 550000
#define CURSOR_SOLID_AFTER_TYPE_US 550000
#define CURSOR_IDLE_STOP_US 15000000

typedef enum {
    KEY_CHAR = 0,
    KEY_SHIFT,
    KEY_BKSP,
    KEY_PAGE_123,
    KEY_PAGE_SYM,
    KEY_SPACE,
    KEY_RETURN,
} key_kind_t;

typedef struct {
    int16_t x, y, w, h;
    key_kind_t kind;
    char ch;
    const char *label;
} kb_key_t;

typedef struct {
    bool active;
    bool held;
    uint8_t page;
    uint8_t key_idx;
    char glyph;
    int64_t down_us;
    int64_t up_us; /* 0 while held or awaiting min hold */
} kb_popup_t;

typedef struct {
    char text[KB_TEXT_MAX + 1];
    size_t text_len;
    uint32_t text_gen;
    uint8_t page; /* 0=ABC, 1=123, 2=#+= */
    bool auto_page;
    bool shift_held;
    bool shift_once;
    bool caps_lock;
    bool sound_on;
    bool dirty_clean;
    uint16_t fps_tenths;
    int64_t last_type_us;
    int64_t mod_flash_until[7]; /* indexed by key_kind_t */
    bool mod_held[7];
    kb_popup_t popups[KB_MAX_POPUPS];
} ios_kb_state_t;

/* Build the exact iPhone key layout for page (0=ABC, 1=123, 2=#+=). */
static unsigned build_page_keys(uint8_t page, bool upper, kb_key_t *out)
{
    unsigned n = 0;
    if (page == 0) {
        static const char r0[] = "qwertyuiop";
        static const char r1[] = "asdfghjkl";
        static const char r2[] = "zxcvbnm";
        for (int i = 0; i < 10; ++i) {
            char c = upper ? (char)(r0[i] - 32) : r0[i];
            out[n++] = (kb_key_t){2 + i * 20, KB_ROW0_Y, 17, KB_KEY_H, KEY_CHAR, c, NULL};
        }
        for (int i = 0; i < 9; ++i) {
            char c = upper ? (char)(r1[i] - 32) : r1[i];
            out[n++] = (kb_key_t){12 + i * 20, KB_ROW1_Y, 17, KB_KEY_H, KEY_CHAR, c, NULL};
        }
        out[n++] = (kb_key_t){2, KB_ROW2_Y, 24, KB_KEY_H, KEY_SHIFT, 0, NULL};
        for (int i = 0; i < 7; ++i) {
            char c = upper ? (char)(r2[i] - 32) : r2[i];
            out[n++] = (kb_key_t){32 + i * 20, KB_ROW2_Y, 17, KB_KEY_H, KEY_CHAR, c, NULL};
        }
        out[n++] = (kb_key_t){175, KB_ROW2_Y, 24, KB_KEY_H, KEY_BKSP, '\b', NULL};
        out[n++] = (kb_key_t){2, KB_ROW3_Y, 45, KB_KEY_H, KEY_PAGE_123, 0, "123"};
    } else if (page == 1) {
        static const char r0[] = "1234567890";
        static const char r1[] = "-/:;()$&@\"";
        static const char r2[] = ".,?!'";
        for (int i = 0; i < 10; ++i)
            out[n++] = (kb_key_t){2 + i * 20, KB_ROW0_Y, 17, KB_KEY_H, KEY_CHAR, r0[i], NULL};
        for (int i = 0; i < 10; ++i)
            out[n++] = (kb_key_t){2 + i * 20, KB_ROW1_Y, 17, KB_KEY_H, KEY_CHAR, r1[i], NULL};
        out[n++] = (kb_key_t){2, KB_ROW2_Y, 24, KB_KEY_H, KEY_PAGE_SYM, 0, "#+="};
        for (int i = 0; i < 5; ++i)
            out[n++] = (kb_key_t){32 + i * 28, KB_ROW2_Y, 25, KB_KEY_H, KEY_CHAR, r2[i], NULL};
        out[n++] = (kb_key_t){175, KB_ROW2_Y, 24, KB_KEY_H, KEY_BKSP, '\b', NULL};
        out[n++] = (kb_key_t){2, KB_ROW3_Y, 45, KB_KEY_H, KEY_PAGE_123, 0, "ABC"};
    } else {
        static const char r0[] = "[]{}#%^*+=";
        static const char r1[] = "_\\|~<>`^$*";
        static const char r2[] = ".,?!'";
        for (int i = 0; i < 10; ++i)
            out[n++] = (kb_key_t){2 + i * 20, KB_ROW0_Y, 17, KB_KEY_H, KEY_CHAR, r0[i], NULL};
        for (int i = 0; i < 10; ++i)
            out[n++] = (kb_key_t){2 + i * 20, KB_ROW1_Y, 17, KB_KEY_H, KEY_CHAR, r1[i], NULL};
        out[n++] = (kb_key_t){2, KB_ROW2_Y, 24, KB_KEY_H, KEY_PAGE_SYM, 0, "123"};
        for (int i = 0; i < 5; ++i)
            out[n++] = (kb_key_t){32 + i * 28, KB_ROW2_Y, 25, KB_KEY_H, KEY_CHAR, r2[i], NULL};
        out[n++] = (kb_key_t){175, KB_ROW2_Y, 24, KB_KEY_H, KEY_BKSP, '\b', NULL};
        out[n++] = (kb_key_t){2, KB_ROW3_Y, 45, KB_KEY_H, KEY_PAGE_123, 0, "ABC"};
    }
    out[n++] = (kb_key_t){50, KB_ROW3_Y, 100, KB_KEY_H, KEY_SPACE, ' ', "space"};
    out[n++] = (kb_key_t){153, KB_ROW3_Y, 46, KB_KEY_H, KEY_RETURN, '\r', "return"};
    return n;
}

static inline uint8_t get_px(const uint8_t *fb, int x, int y)
{
    if ((unsigned)x >= KB_W || (unsigned)y >= KB_H) return SHADE_W;
    return (fb[y * 50 + (x >> 2)] >> ((x & 3) * 2)) & 3u;
}

static inline void set_px(uint8_t *fb, int x, int y, uint8_t shade)
{
    if ((unsigned)x >= KB_W || (unsigned)y >= KB_H) return;
    uint8_t *p = &fb[y * 50 + (x >> 2)];
    unsigned shift = (unsigned)(x & 3) * 2;
    *p = (uint8_t)((*p & ~(3u << shift)) | ((shade & 3u) << shift));
}

static void fill_hline(uint8_t *fb, int x0, int x1, int y, uint8_t shade)
{
    if ((unsigned)y >= KB_H) return;
    if (x0 < 0) x0 = 0;
    if (x1 >= KB_W) x1 = KB_W - 1;
    for (int x = x0; x <= x1; ++x) set_px(fb, x, y, shade);
}

static void fill_rect(uint8_t *fb, int x, int y, int w, int h, uint8_t shade)
{
    for (int row = y; row < y + h; ++row) fill_hline(fb, x, x + w - 1, row, shade);
}

/* Inset in pixels for a rounded corner of radius r at vertical offset d (0..r-1). */
static int corner_inset(int r, int d)
{
    if (r <= 0 || d >= r) return 0;
    if (r == 3) {
        static const uint8_t t[3] = {2, 1, 0};
        return t[d];
    }
    if (r == 4) {
        static const uint8_t t[4] = {2, 1, 1, 0};
        return t[d];
    }
    if (r == 5) {
        static const uint8_t t[5] = {3, 2, 1, 1, 0};
        return t[d];
    }
    if (r == 6) {
        static const uint8_t t[6] = {4, 2, 1, 1, 0, 0};
        return t[d];
    }
    float dy = (float)(r - d) - 0.5f;
    float dx = (float)r - sqrtf((float)(r * r) - dy * dy);
    int v = (int)(dx + 0.35f);
    return v < 0 ? 0 : v;
}

static void draw_round_rect(uint8_t *fb, int x, int y, int w, int h, int r, uint8_t fill)
{
    for (int dy = 0; dy < h; ++dy) {
        int inset = 0;
        if (dy < r) inset = corner_inset(r, dy);
        else if (h - 1 - dy < r) inset = corner_inset(r, h - 1 - dy);
        fill_hline(fb, x + inset, x + w - 1 - inset, y + dy, fill);
    }
}

static void draw_round_rect_border(uint8_t *fb, int x, int y, int w, int h, int r, uint8_t fill, uint8_t border)
{
    draw_round_rect(fb, x, y, w, h, r, border);
    draw_round_rect(fb, x + 1, y + 1, w - 2, h - 2, r > 1 ? r - 1 : 0, fill);
}

/* Blend 2-bit anti-aliased glyph with clip rect [clip_x0, clip_x1). */
static void draw_glyph_clipped(uint8_t *fb, const ios_font_t *font, char ch,
                               int pen_x, int baseline_y, uint8_t fg,
                               int clip_x0, int clip_x1)
{
    if (ch < 32 || ch > 126) return;
    const ios_glyph_t *g = &font->glyphs[(unsigned)(ch - 32)];
    if (!g->w || !g->h) return;
    const unsigned row_bytes = (g->w + 3u) / 4u;
    const uint8_t *data = font->data + g->offset;
    const int gx0 = pen_x + g->xoff;
    const int gy0 = baseline_y + g->yoff;
    for (unsigned ry = 0; ry < g->h; ++ry) {
        int py = gy0 + (int)ry;
        if ((unsigned)py >= KB_H) continue;
        const uint8_t *row = data + ry * row_bytes;
        for (unsigned rx = 0; rx < g->w; ++rx) {
            int px = gx0 + (int)rx;
            if (px < clip_x0 || px >= clip_x1) continue;
            unsigned a = (row[rx >> 2] >> ((rx & 3u) * 2u)) & 3u;
            if (!a) continue;
            if (a == 3) {
                set_px(fb, px, py, fg);
            } else {
                int bg = get_px(fb, px, py);
                int blended = bg + (((int)fg - bg) * (int)a + 1) / 3;
                if (blended < 0) blended = 0;
                if (blended > 3) blended = 3;
                set_px(fb, px, py, (uint8_t)blended);
            }
        }
    }
}

static int measure_text(const ios_font_t *font, const char *s)
{
    int w = 0;
    for (; *s; ++s) {
        if (*s < 32 || *s > 126) continue;
        w += font->glyphs[(unsigned)(*s - 32)].adv;
    }
    return w;
}

static void draw_centered_char(uint8_t *fb, const ios_font_t *font, char ch,
                               int cx, int cy, uint8_t fg, bool align_lowercase, bool optical_center)
{
    if (ch < 32 || ch > 126) return;
    const ios_glyph_t *g = &font->glyphs[(unsigned)(ch - 32)];
    int pen_x = cx - ((int)g->w / 2) - g->xoff;
    int baseline_y;
    if (optical_center || ch == '-' || ch == '_' || ch == '.' || ch == ',' || ch == '\'' || ch == '"') {
        baseline_y = cy - (g->yoff + (int)g->h / 2);
    } else {
        /* Align by x-height/cap-height so row letters share a crisp horizontal baseline! */
        int ref_top = (align_lowercase && ch >= 'a' && ch <= 'z') ? font->x_top : font->cap_top;
        baseline_y = cy - ref_top / 2;
    }
    draw_glyph_clipped(fb, font, ch, pen_x, baseline_y, fg, 0, KB_W);
}

static void draw_centered_label(uint8_t *fb, const ios_font_t *font, const char *s,
                                int cx, int cy, uint8_t fg)
{
    int w = measure_text(font, s);
    int pen_x = cx - w / 2;
    int baseline_y = cy - font->cap_top / 2;
    for (; *s; ++s) {
        if (*s < 32 || *s > 126) continue;
        draw_glyph_clipped(fb, font, *s, pen_x, baseline_y, fg, 0, KB_W);
        pen_x += font->glyphs[(unsigned)(*s - 32)].adv;
    }
}

/* Iconic iOS upward Shift arrow (hollow when off, solid when on, + bar for Caps Lock). */
static void draw_shift_icon(uint8_t *fb, int cx, int cy, bool filled, bool caps, uint8_t bg)
{
    const int top = cy - 6;
    /* Arrowhead: 6 rows tall (y = top..top+5), half-width 0..5 -> 11 px wide. */
    for (int dy = 0; dy < 6; ++dy) {
        int hw = dy;
        int y = top + dy;
        if (filled) {
            fill_hline(fb, cx - hw, cx + hw, y, SHADE_K);
        } else {
            if (dy == 5) {
                fill_hline(fb, cx - hw, cx - 2, y, SHADE_K);
                fill_hline(fb, cx + 2, cx + hw, y, SHADE_K);
            } else {
                set_px(fb, cx - hw, y, SHADE_K);
                set_px(fb, cx + hw, y, SHADE_K);
                if (dy > 0) {
                    set_px(fb, cx - hw + 1, y, SHADE_D);
                    set_px(fb, cx + hw - 1, y, SHADE_D);
                }
            }
        }
    }
    /* Shaft: 5 px wide (cx-2..cx+2), 5 rows tall (top+6..top+10). */
    for (int dy = 6; dy < 11; ++dy) {
        int y = top + dy;
        if (filled) {
            fill_hline(fb, cx - 2, cx + 2, y, SHADE_K);
        } else {
            set_px(fb, cx - 2, y, SHADE_K);
            set_px(fb, cx + 2, y, SHADE_K);
            if (dy == 10) fill_hline(fb, cx - 2, cx + 2, y, SHADE_K);
            else fill_hline(fb, cx - 1, cx + 1, y, bg);
        }
    }
    if (caps) {
        fill_hline(fb, cx - 3, cx + 3, top + 12, SHADE_K);
        fill_hline(fb, cx - 3, cx + 3, top + 13, SHADE_K);
    }
}

/* Iconic iOS Backspace badge (left-pointed pentagon with centered X). */
static void draw_backspace_icon(uint8_t *fb, int cx, int cy, bool pressed)
{
    const int x_tip = cx - 7;
    const int x_mid = cx - 3;
    const int x_r = cx + 6;
    const int hh = 5; /* height 11 px: cy-5 .. cy+5 */
    const uint8_t outline = SHADE_K;
    const uint8_t inside = pressed ? SHADE_K : SHADE_D;
    const uint8_t cross = pressed ? SHADE_W : SHADE_K;

    for (int dy = -hh; dy <= hh; ++dy) {
        int ady = dy < 0 ? -dy : dy;
        int xl = x_tip + (ady * (x_mid - x_tip) + hh / 2) / hh;
        int xr = (ady == hh) ? (x_r - 1) : x_r;
        int y = cy + dy;
        fill_hline(fb, xl, xr, y, inside);
        if (ady == hh) {
            fill_hline(fb, xl, xr, y, outline);
        } else {
            set_px(fb, xl, y, outline);
            set_px(fb, xr, y, outline);
        }
    }
    /* Crisp X centered in right rectangle (cx+1, cy). */
    const int xcx = cx + 1;
    for (int d = -2; d <= 2; ++d) {
        set_px(fb, xcx + d, cy + d, cross);
        set_px(fb, xcx + d, cy - d, cross);
    }
}

static bool key_is_modifier(key_kind_t k)
{
    return k == KEY_SHIFT || k == KEY_BKSP || k == KEY_PAGE_123 || k == KEY_PAGE_SYM || k == KEY_RETURN;
}

static bool kb_is_upper(const ios_kb_state_t *st)
{
    return st->caps_lock || st->shift_held || st->shift_once;
}

static void draw_keycap(uint8_t *fb, const kb_key_t *k, const ios_kb_state_t *st, int64_t now_us)
{
    bool mod = key_is_modifier(k->kind);
    bool pressed = st->mod_held[k->kind] || now_us < st->mod_flash_until[k->kind];
    bool shift_lit = (k->kind == KEY_SHIFT) && kb_is_upper(st);

    uint8_t fill = SHADE_W;
    if (mod) fill = (pressed || shift_lit) ? SHADE_W : SHADE_D;
    else if (k->kind == KEY_SPACE && pressed) fill = SHADE_L;

    /* iOS bottom 1px keycap drop shadow hugging the rounded base. */
    fill_hline(fb, k->x + 2, k->x + k->w - 3, k->y + k->h, SHADE_D);
    draw_round_rect(fb, k->x, k->y, k->w, k->h, KB_KEY_RADIUS, fill);

    int cx = k->x + k->w / 2;
    int cy = k->y + k->h / 2;
    if (k->kind == KEY_CHAR) {
        const ios_font_t *f = (k->w >= 24) ? &ios_font_text : &ios_font_key;
        draw_centered_char(fb, f, k->ch, cx, cy, SHADE_K, st->page == 0 && !kb_is_upper(st), false);
    } else if (k->kind == KEY_SHIFT) {
        draw_shift_icon(fb, cx, cy, shift_lit, st->caps_lock, fill);
    } else if (k->kind == KEY_BKSP) {
        draw_backspace_icon(fb, cx, cy, pressed);
    } else if (k->label) {
        draw_centered_label(fb, &ios_font_mod, k->label, cx, cy, SHADE_K);
    }
}

/* Compute animated popup scale s in [0, 1]; returns <0 when finished. */
static float popup_scale(const kb_popup_t *p, int64_t now_us)
{
    if (!p->active) return -1.0f;
    int64_t age = now_us - p->down_us;
    if (age < 0) age = 0;

    if (p->held) {
        if (age >= POPUP_GROW_US) return 1.0f;
        float t = (float)age / (float)POPUP_GROW_US;
        /* Fast snappy ease-out lift (starts already visibly popped at 0.40). */
        float inv = 1.0f - t;
        return 0.40f + 0.60f * (1.0f - inv * inv);
    }

    int64_t release_start = p->up_us;
    if (release_start < p->down_us + POPUP_MIN_HOLD_US)
        release_start = p->down_us + POPUP_MIN_HOLD_US;

    if (now_us < release_start) {
        if (age >= POPUP_GROW_US) return 1.0f;
        float t = (float)age / (float)POPUP_GROW_US;
        float inv = 1.0f - t;
        return 0.40f + 0.60f * (1.0f - inv * inv);
    }

    int64_t decay = now_us - release_start;
    if (decay >= POPUP_SHRINK_US) return -1.0f;
    float t = 1.0f - (float)decay / (float)POPUP_SHRINK_US;
    return t * t;
}

/* Render the unified iOS teardrop key callout balloon + flared neck + key stem. */
static void draw_key_popup(uint8_t *fb, const kb_key_t *k, char glyph, float s)
{
    if (s <= 0.02f) return;

    const int full_hw = (k->w + 14 > 31) ? (k->w + 14) : 31;
    const int cur_hw = k->w + (int)((float)(full_hw - k->w) * s + 0.5f);
    const int lift = (int)(31.0f * s + 0.5f);
    const int top_y = k->y - lift;
    const int bot_y = k->y + k->h - 1;
    const int total_h = bot_y - top_y + 1;
    if (total_h <= 0 || total_h > 100) return;

    /* Clamp balloon head inside screen margins [2, 198] for authentic edge-key asymmetry! */
    int target_hx = k->x + k->w / 2 - cur_hw / 2;
    if (target_hx < 2) target_hx = 2;
    if (target_hx + cur_hw > KB_W - 2) target_hx = KB_W - 2 - cur_hw;

    const int r_top = 3 + (int)(3.0f * s + 0.5f); /* 3..6 */
    const int neck_h = (int)(8.0f * s + 0.5f);
    const int neck_bot = k->y + 3;
    const int neck_top = neck_bot - neck_h;

    int16_t lx[100], rx[100];
    for (int i = 0; i < total_h; ++i) {
        int y = top_y + i;
        int l, r;
        if (y < neck_top) {
            int inset = (i < r_top) ? corner_inset(r_top, i) : 0;
            l = target_hx + inset;
            r = target_hx + cur_hw - 1 - inset;
        } else if (y < neck_bot && neck_h > 0) {
            float u = (float)(y - neck_top) / (float)neck_h;
            /* Smooth S-curve flare connecting head to key stem. */
            float f = u * u * (3.0f - 2.0f * u);
            l = (int)((float)target_hx + ((float)k->x - (float)target_hx) * f + 0.5f);
            r = (int)((float)(target_hx + cur_hw - 1) +
                      ((float)(k->x + k->w - 1) - (float)(target_hx + cur_hw - 1)) * f + 0.5f);
        } else {
            int from_bot = bot_y - y;
            int inset = (from_bot < KB_KEY_RADIUS) ? corner_inset(KB_KEY_RADIUS, from_bot) : 0;
            l = k->x + inset;
            r = k->x + k->w - 1 - inset;
        }
        lx[i] = (int16_t)l;
        rx[i] = (int16_t)r;
    }

    /* Pass 1: subtle floating drop shadow below & beside balloon. */
    for (int i = 2; i < total_h; ++i) {
        int y = top_y + i;
        if (y + 1 < KB_H) {
            set_px(fb, lx[i] - 1, y + 1, SHADE_L);
            set_px(fb, rx[i] + 1, y + 1, SHADE_D);
        }
    }
    fill_hline(fb, lx[total_h - 1], rx[total_h - 1], bot_y + 1, SHADE_D);

    /* Pass 2: pure white interior. */
    for (int i = 0; i < total_h; ++i) {
        fill_hline(fb, lx[i], rx[i], top_y + i, SHADE_W);
    }

    /* Pass 3: crisp 1px dark-gray silhouette outline so white popup separates cleanly. */
    for (int i = 0; i < total_h; ++i) {
        int y = top_y + i;
        if (i == 0 || i == total_h - 1) {
            fill_hline(fb, lx[i], rx[i], y, SHADE_D);
            continue;
        }
        int pl = lx[i - 1], pr = rx[i - 1];
        int nl = lx[i + 1], nr = rx[i + 1];
        int l_in = lx[i];
        int l_span = (pl > nl ? pl : nl);
        if (l_span < l_in) l_span = l_in;
        fill_hline(fb, l_in, l_span, y, SHADE_D);

        int r_in = rx[i];
        int r_span = (pr < nr ? pr : nr);
        if (r_span > r_in) r_span = r_in;
        fill_hline(fb, r_span, r_in, y, SHADE_D);
    }

    /* Pass 4: enlarged crisp letter centered in the rising balloon head! */
    const int head_cx = target_hx + cur_hw / 2;
    const int head_cy = top_y + (neck_top - top_y) / 2 + 1;
    if (s >= 0.45f) {
        draw_centered_char(fb, &ios_font_pop, glyph, head_cx, head_cy, SHADE_K, false, true);
    } else {
        int cy = k->y + k->h / 2 - (int)(12.0f * s);
        draw_centered_char(fb, &ios_font_key, glyph, head_cx, cy, SHADE_K, false, true);
    }
}

static void draw_fps_badge(uint8_t *fb, uint16_t fps_tenths)
{
    char label[16];
    if (fps_tenths > 999) fps_tenths = 999;
    snprintf(label, sizeof(label), "%u.%u FPS", (unsigned)(fps_tenths / 10u), (unsigned)(fps_tenths % 10u));
    /* Right-aligned iOS status-bar style readout in the 12px white header above the input pill. */
    fill_rect(fb, 128, 0, KB_W - 128, 12, SHADE_W);
    int w = measure_text(&ios_font_mod, label);
    int pen_x = KB_W - 7 - w;
    int baseline_y = 6 - ios_font_mod.cap_top / 2;
    for (const char *s = label; *s; ++s) {
        if (*s < 32 || *s > 126) continue;
        draw_glyph_clipped(fb, &ios_font_mod, *s, pen_x, baseline_y, SHADE_K, 0, KB_W);
        pen_x += ios_font_mod.glyphs[(unsigned)(*s - 32)].adv;
    }
}

static void draw_text_bar(uint8_t *fb, const ios_kb_state_t *st, int64_t now_us)
{
    /* Clean white composer header with hairline separator. */
    fill_rect(fb, 0, 0, KB_W, KB_TOP_H - 1, SHADE_W);
    fill_hline(fb, 0, KB_W - 1, KB_TOP_H - 1, SHADE_D);

    /* Authentic iOS iMessage rounded input pill (x=6..193, y=13..46). */
    const int px = 6, py = 13, pw = 188, ph = 34, pr = 12;
    draw_round_rect_border(fb, px, py, pw, ph, pr, SHADE_W, SHADE_D);

    const int clip_x0 = px + 10;
    const int clip_x1 = px + pw - 10;
    const int max_w = clip_x1 - clip_x0 - 4;
    const int baseline_y = py + ph / 2 - ios_font_text.cap_top / 2;

    int64_t idle_us = now_us - st->last_type_us;
    bool cursor_on = (idle_us < CURSOR_SOLID_AFTER_TYPE_US) ||
                     (idle_us < CURSOR_IDLE_STOP_US && (((now_us / CURSOR_BLINK_US) & 1) == 0));

    int cursor_x = clip_x0;
    if (st->text_len == 0) {
        /* Subtle placeholder text like iOS iMessage. */
        const char *ph_str = "iMessage";
        int tx = clip_x0 + 3;
        for (; *ph_str; ++ph_str) {
            draw_glyph_clipped(fb, &ios_font_text, *ph_str, tx, baseline_y, SHADE_D, clip_x0, clip_x1);
            tx += ios_font_text.glyphs[(unsigned)(*ph_str - 32)].adv;
        }
    } else {
        int total_w = measure_text(&ios_font_text, st->text);
        int start_x = clip_x0;
        if (total_w > max_w) start_x = clip_x0 + max_w - total_w;
        int tx = start_x;
        for (size_t i = 0; i < st->text_len; ++i) {
            char c = st->text[i];
            if (c < 32 || c > 126) continue;
            draw_glyph_clipped(fb, &ios_font_text, c, tx, baseline_y, SHADE_K, clip_x0, clip_x1);
            tx += ios_font_text.glyphs[(unsigned)(c - 32)].adv;
        }
        cursor_x = tx + 1;
        if (cursor_x > clip_x1 - 2) cursor_x = clip_x1 - 2;
    }

    if (cursor_on) {
        fill_rect(fb, cursor_x, py + 8, 2, ph - 16, SHADE_K);
    }
}

typedef struct {
    uint8_t *fb; /* 10 KB cached static base (allocated after gray_plan_t so DRAM stays unfragmented) */
    uint32_t kb_sig;
    uint32_t text_gen;
    int8_t cursor_state;
    bool kb_valid;
    bool text_valid;
} kb_cache_t;

static uint32_t kb_layer_sig(const ios_kb_state_t *st, int64_t now_us)
{
    uint32_t sig = (uint32_t)st->page | ((uint32_t)kb_is_upper(st) << 3) | ((uint32_t)st->caps_lock << 4);
    for (unsigned k = 0; k < 7; ++k) {
        if (st->mod_held[k] || now_us < st->mod_flash_until[k]) sig |= (1u << (8 + k));
    }
    return sig;
}

static bool ios_kb_render_cached(const ios_kb_state_t *st, int64_t now_us, uint8_t *fb, kb_cache_t *cache)
{
    kb_key_t keys[32];
    const unsigned key_count = build_page_keys(st->page, kb_is_upper(st), keys);

    if (cache && cache->fb) {
        int64_t idle_us = now_us - st->last_type_us;
        int8_t cursor_on = ((idle_us < CURSOR_SOLID_AFTER_TYPE_US) ||
                            (idle_us < CURSOR_IDLE_STOP_US && (((now_us / CURSOR_BLINK_US) & 1) == 0))) ? 1 : 0;
        if (!cache->text_valid || cache->text_gen != st->text_gen || cache->cursor_state != cursor_on) {
            draw_text_bar(cache->fb, st, now_us);
            cache->text_gen = st->text_gen;
            cache->cursor_state = cursor_on;
            cache->text_valid = true;
        }
        uint32_t sig = kb_layer_sig(st, now_us);
        if (!cache->kb_valid || cache->kb_sig != sig) {
            fill_rect(cache->fb, 0, KB_TOP_H, KB_W, KB_H - KB_TOP_H, SHADE_L);
            for (unsigned i = 0; i < key_count; ++i) draw_keycap(cache->fb, &keys[i], st, now_us);
            cache->kb_sig = sig;
            cache->kb_valid = true;
        }
        memcpy(fb, cache->fb, KB_FB_BYTES);
    } else {
        draw_text_bar(fb, st, now_us);
        fill_rect(fb, 0, KB_TOP_H, KB_W, KB_H - KB_TOP_H, SHADE_L);
        for (unsigned i = 0; i < key_count; ++i) draw_keycap(fb, &keys[i], st, now_us);
    }

    /* Draw active animated teardrop callout popups on top of everything (even Row 1 over divider!). */
    bool animating = false;
    for (unsigned i = 0; i < KB_MAX_POPUPS; ++i) {
        const kb_popup_t *p = &st->popups[i];
        if (!p->active || p->page != st->page || p->key_idx >= key_count) continue;
        float s = popup_scale(p, now_us);
        if (s > 0.0f) {
            draw_key_popup(fb, &keys[p->key_idx], p->glyph, s);
            animating = true;
        }
    }

    for (unsigned k = 0; k < 7; ++k) {
        if (now_us < st->mod_flash_until[k]) animating = true;
    }
    return animating;
}

static bool ios_kb_render(const ios_kb_state_t *st, int64_t now_us, uint8_t *fb)
{
    return ios_kb_render_cached(st, now_us, fb, NULL);
}

static void kb_init_state(ios_kb_state_t *st, int64_t now_us)
{
    memset(st, 0, sizeof(*st));
    st->shift_once = true; /* Auto-capitalize first letter like iPhone! */
    st->sound_on = true;
    st->last_type_us = now_us;
}

/* Locate which page and key index corresponds to an ASCII character. */
static bool find_char_key(char c, uint8_t preferred_page, uint8_t *out_page, uint8_t *out_idx, char *out_glyph)
{
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        kb_key_t keys[32];
        bool up = (c >= 'A' && c <= 'Z');
        unsigned n = build_page_keys(0, up, keys);
        for (unsigned i = 0; i < n; ++i) {
            if (keys[i].kind == KEY_CHAR && keys[i].ch == c) {
                *out_page = 0;
                *out_idx = (uint8_t)i;
                *out_glyph = c;
                return true;
            }
        }
    }
    uint8_t order[3] = {preferred_page, 1, 2};
    for (int p = 0; p < 3; ++p) {
        uint8_t pg = order[p];
        if (pg == 0) continue;
        kb_key_t keys[32];
        unsigned n = build_page_keys(pg, false, keys);
        for (unsigned i = 0; i < n; ++i) {
            if (keys[i].kind == KEY_CHAR && keys[i].ch == c) {
                *out_page = pg;
                *out_idx = (uint8_t)i;
                *out_glyph = c;
                return true;
            }
        }
    }
    return false;
}

static void kb_spawn_popup(ios_kb_state_t *st, uint8_t page, uint8_t key_idx, char glyph, int64_t now_us)
{
    /* Reuse existing slot for same key, else pick free or oldest slot. */
    int slot = -1;
    int64_t oldest = INT64_MAX;
    for (int i = 0; i < KB_MAX_POPUPS; ++i) {
        if (st->popups[i].active && st->popups[i].page == page && st->popups[i].key_idx == key_idx) {
            slot = i;
            break;
        }
        if (!st->popups[i].active) {
            slot = i;
            break;
        }
        if (st->popups[i].down_us < oldest) {
            oldest = st->popups[i].down_us;
            slot = i;
        }
    }
    if (slot < 0) slot = 0;
    st->popups[slot] = (kb_popup_t){
        .active = true,
        .held = true,
        .page = page,
        .key_idx = key_idx,
        .glyph = glyph,
        .down_us = now_us,
        .up_us = 0,
    };
}

static void kb_release_popup(ios_kb_state_t *st, char c, int64_t now_us)
{
    char lo = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    char hi = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    for (int i = 0; i < KB_MAX_POPUPS; ++i) {
        if (st->popups[i].active && st->popups[i].held &&
            (st->popups[i].glyph == c || st->popups[i].glyph == lo || st->popups[i].glyph == hi)) {
            st->popups[i].held = false;
            st->popups[i].up_us = now_us;
        }
    }
}

static void kb_reap_popups(ios_kb_state_t *st, int64_t now_us)
{
    for (int i = 0; i < KB_MAX_POPUPS; ++i) {
        if (st->popups[i].active && popup_scale(&st->popups[i], now_us) < 0.0f) {
            st->popups[i].active = false;
        }
    }
}

static bool kb_apply_event(ios_kb_state_t *st, uint8_t kind, uint8_t value, int64_t now_us, int *click_tone)
{
    *click_tone = 0;
    if (kind == IOS_KB_EVT_KEY_DOWN) {
        st->last_type_us = now_us;
        if (value == '\b' || value == 0x7F) {
            st->mod_held[KEY_BKSP] = true;
            st->mod_flash_until[KEY_BKSP] = now_us + MOD_FLASH_US;
            if (st->text_len > 0) {
                st->text[--st->text_len] = '\0';
                ++st->text_gen;
                if (st->text_len == 0) st->shift_once = true;
            }
            *click_tone = 2; /* deeper delete click */
            return true;
        }
        if (value == '\r' || value == '\n') {
            st->mod_held[KEY_RETURN] = true;
            st->mod_flash_until[KEY_RETURN] = now_us + MOD_FLASH_US;
            st->text_len = 0;
            st->text[0] = '\0';
            ++st->text_gen;
            st->shift_once = true;
            if (st->auto_page) { st->page = 0; st->auto_page = false; }
            *click_tone = 2;
            return true;
        }
        if (value == ' ') {
            st->mod_held[KEY_SPACE] = true;
            st->mod_flash_until[KEY_SPACE] = now_us + MOD_FLASH_US;
            if (st->text_len < KB_TEXT_MAX) {
                st->text[st->text_len++] = ' ';
                st->text[st->text_len] = '\0';
                ++st->text_gen;
            }
            /* Auto-capitalize after ". ", "! ", "? " like iOS. */
            if (st->text_len >= 2) {
                char prev = st->text[st->text_len - 2];
                if (prev == '.' || prev == '!' || prev == '?') st->shift_once = true;
            }
            if (st->auto_page) { st->page = 0; st->auto_page = false; }
            *click_tone = 2;
            return true;
        }
        if (value >= 33 && value <= 126) {
            char ch = (char)value;
            uint8_t pg = 0, idx = 0;
            char glyph = ch;
            if (find_char_key(ch, st->page, &pg, &idx, &glyph)) {
                if (pg != st->page) {
                    st->auto_page = (pg != 0);
                    st->page = pg;
                }
                kb_spawn_popup(st, pg, idx, glyph, now_us);
            }
            if (st->text_len < KB_TEXT_MAX) {
                st->text[st->text_len++] = ch;
                st->text[st->text_len] = '\0';
                ++st->text_gen;
            }
            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
                st->shift_once = false;
            }
            *click_tone = 1; /* crisp iOS key tap */
            return true;
        }
    } else if (kind == IOS_KB_EVT_KEY_UP) {
        if (value == '\b' || value == 0x7F) { st->mod_held[KEY_BKSP] = false; return true; }
        if (value == '\r' || value == '\n') { st->mod_held[KEY_RETURN] = false; return true; }
        if (value == ' ') { st->mod_held[KEY_SPACE] = false; return true; }
        if (value >= 33 && value <= 126) {
            kb_release_popup(st, (char)value, now_us);
            return true;
        }
    } else if (kind == IOS_KB_EVT_CONTROL) {
        switch (value) {
            case IOS_KB_CTL_SHIFT_DOWN:
                st->shift_held = true;
                st->mod_flash_until[KEY_SHIFT] = now_us + MOD_FLASH_US;
                return true;
            case IOS_KB_CTL_SHIFT_UP:
                st->shift_held = false;
                return true;
            case IOS_KB_CTL_CAPS_ON:
                st->caps_lock = true;
                return true;
            case IOS_KB_CTL_CAPS_OFF:
                st->caps_lock = false;
                return true;
            case IOS_KB_CTL_PAGE_123:
                st->page = (st->page == 0) ? 1 : 0;
                st->auto_page = false;
                st->mod_flash_until[KEY_PAGE_123] = now_us + MOD_FLASH_US;
                *click_tone = 2;
                return true;
            case IOS_KB_CTL_PAGE_SYM:
                st->page = (st->page == 1) ? 2 : 1;
                st->auto_page = false;
                st->mod_flash_until[KEY_PAGE_SYM] = now_us + MOD_FLASH_US;
                *click_tone = 2;
                return true;
            case IOS_KB_CTL_PAGE_ABC:
                st->page = 0;
                st->auto_page = false;
                return true;
            case IOS_KB_CTL_CLEAR:
                st->text_len = 0;
                st->text[0] = '\0';
                ++st->text_gen;
                st->shift_once = true;
                st->last_type_us = now_us;
                return true;
            case IOS_KB_CTL_SOUND_ON:
                st->sound_on = true;
                return false;
            case IOS_KB_CTL_SOUND_OFF:
                st->sound_on = false;
                return false;
            case IOS_KB_CTL_CLEAN:
                st->dirty_clean = true;
                return true;
            default:
                break;
        }
    }
    return false;
}

#ifndef HOST_PREVIEW

static const char *TAG = "ios_kb";

typedef struct { uint8_t kind, value; } kb_evt_t;
#define KB_Q_LEN 64
static kb_evt_t evt_q[KB_Q_LEN];
static _Atomic unsigned evt_r, evt_w;

void ios_keyboard_push_event(uint8_t kind, uint8_t value)
{
    unsigned w = atomic_load(&evt_w), r = atomic_load(&evt_r);
    if (w - r < KB_Q_LEN) {
        evt_q[w % KB_Q_LEN] = (kb_evt_t){kind, value};
        atomic_store(&evt_w, w + 1);
    }
}

static bool pop_event(kb_evt_t *out)
{
    unsigned r = atomic_load(&evt_r);
    if (r == atomic_load(&evt_w)) return false;
    *out = evt_q[r % KB_Q_LEN];
    atomic_store(&evt_r, r + 1);
    return true;
}

#ifndef CONFIG_IDF_TARGET_ESP32
/* Soft damped iOS "Tock" key click (~4.5 ms at 31,250 Hz), followed by silence to clear I2S DMA. */
static int16_t click_normal[GAME_AUDIO_BLOCK_SAMPLES];
static int16_t click_mod[GAME_AUDIO_BLOCK_SAMPLES];
static int16_t click_silence[GAME_AUDIO_BLOCK_SAMPLES];
static bool clicks_built;

static void build_clicks(void)
{
    if (clicks_built) return;
    memset(click_normal, 0, sizeof(click_normal));
    memset(click_mod, 0, sizeof(click_mod));
    memset(click_silence, 0, sizeof(click_silence));
    for (unsigned i = 0; i < 140; ++i) {
        float t = (float)i / 31250.0f;
        float env = expf(-t * 1400.0f) * (i < 6 ? (float)i / 6.0f : 1.0f);
        /* Crisp iOS wooden tap: 1450 Hz + 2900 Hz short transient. */
        float s1 = (0.70f * sinf(2.0f * 3.1415926f * 1450.0f * t) +
                    0.30f * sinf(2.0f * 3.1415926f * 2900.0f * t)) * env;
        click_normal[i] = (int16_t)(s1 * 11000.0f);
        /* Slightly deeper thock for Space / Backspace / Return. */
        float env2 = expf(-t * 1150.0f) * (i < 6 ? (float)i / 6.0f : 1.0f);
        float s2 = (0.75f * sinf(2.0f * 3.1415926f * 980.0f * t) +
                    0.25f * sinf(2.0f * 3.1415926f * 1960.0f * t)) * env2;
        click_mod[i] = (int16_t)(s2 * 11500.0f);
    }
    clicks_built = true;
}

static void play_click(int tone)
{
    if (!tone) return;
    build_clicks();
    game_audio_submit(tone == 2 ? click_mod : click_normal, GAME_AUDIO_BLOCK_SAMPLES);
    /* 3 silence blocks (1572 frames) completely clear the 6x256=1536-frame DMA ring. */
    for (int i = 0; i < 3; ++i) game_audio_submit(click_silence, GAME_AUDIO_BLOCK_SAMPLES);
}
#else
static uint8_t watchy_panel[SSD1681_FRAME_BYTES];
#endif

static uint8_t fb_cur[KB_FB_BYTES];
static uint8_t fb_prev[KB_FB_BYTES];

/* Convert 4-shade fb to 1-bit binary panel frame for initial full refresh seed (threshold >= 2 -> black). */
static void fb_to_binary(const uint8_t *fb, uint8_t *panel)
{
    memset(panel, 0xff, SSD1681_FRAME_BYTES);
    for (unsigned y = 0; y < KB_H; ++y) {
        for (unsigned x = 0; x < KB_W; ++x) {
            if (get_px(fb, (int)x, (int)y) >= SHADE_D) {
                panel[y * 25 + (x >> 3)] &= (uint8_t)~(0x80u >> (x & 7u));
            }
        }
    }
}

void ios_keyboard_run(void)
{
#ifdef CONFIG_IDF_TARGET_ESP32
    uint8_t *const panel = watchy_panel;
    static const ssd1681_config_t watchy_cfg = {
        .power = -1, .busy = 19, .rst = 9, .dc = 10, .cs = 5,
        .clk = 18, .mosi = 23, .spi_host = SPI3_HOST, .spi_hz = SSD1681_SPI_HZ,
    };
    const ssd1681_config_t *epd_cfg = &watchy_cfg;
#else
    uint8_t *const panel = screen_panel();
    const ssd1681_config_t *epd_cfg = NULL;
#endif
    const UBaseType_t caller_priority = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, 20);

    ssd1681_handle_t d = NULL;
    esp_err_t error = ssd1681_create(epd_cfg, &d);
    if (!error) error = ssd1681_enable_continuous_play(d);

    ios_kb_state_t st;
    int64_t now = esp_timer_get_time();
    kb_init_state(&st, now);
    (void)ios_kb_render(&st, now, fb_cur);

#ifndef CONFIG_IDF_TARGET_ESP32
    /* Ensure DISPLAY_GRAYSCALE mode so epd_fast drives all 4 shades cleanly. */
    display_config_t cfg = display_config_get();
    if (cfg.mode != DISPLAY_GRAYSCALE) {
        cfg.mode = DISPLAY_GRAYSCALE;
        display_config_set(&cfg);
    }
#endif
    draw_fps_badge(fb_cur, 0);
    memcpy(fb_prev, fb_cur, sizeof(fb_prev));
    fb_to_binary(fb_cur, panel);
    fast_display_set_gray_game_view(fb_cur, GAME_VIEW_FULL);

    if (error == ESP_OK) error = ssd1681_power_on(d);
    if (error == ESP_OK) error = fast_display_full(d, panel, DISPLAY_GRAYSCALE);

    /* Allocate 10 KB base-layer cache after gray_plan_t so DRAM stays unfragmented. */
    kb_cache_t cache = {0};
    cache.fb = heap_caps_malloc(KB_FB_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    bool analog_on = (error == ESP_OK);
    int64_t last_change = esp_timer_get_time();
    int64_t next_image = 0;
    bool overlay_only = false;
    player_fps_t fps;
    player_fps_reset(&fps, last_change);

#ifndef CONFIG_IDF_TARGET_ESP32
    bool sound_playing = false;
    game_audio_set_volume(-15.0f);
    if (st.sound_on) {
        game_audio_set_enabled(true);
        game_audio_set_playing(true);
        sound_playing = true;
    }
#endif

    ESP_LOGI(TAG, "IOS_KB_START,error,%d,cache,%u,free_dram,%u,largest,%u", error, cache.fb != NULL,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

#ifdef CONFIG_IDF_TARGET_ESP32
    while (error == ESP_OK) {
#else
    while (error == ESP_OK && !screen_failed()) {
        if (input_hardware_event()) break;
#endif
        /* Drain all queued serial key events before rendering the next frame. */
        kb_evt_t ev;
        int click_tone = 0;
        while (pop_event(&ev)) {
            int tone = 0;
            (void)kb_apply_event(&st, ev.kind, ev.value, esp_timer_get_time(), &tone);
            if (tone) click_tone = tone;
        }
#ifndef CONFIG_IDF_TARGET_ESP32
        if (st.sound_on != sound_playing) {
            game_audio_set_enabled(st.sound_on);
            game_audio_set_playing(st.sound_on);
            sound_playing = st.sound_on;
        }
        if (click_tone && st.sound_on) play_click(click_tone);
#else
        (void)click_tone;
#endif

        if (st.dirty_clean) {
            st.dirty_clean = false;
            now = esp_timer_get_time();
            kb_reap_popups(&st, now);
            (void)ios_kb_render_cached(&st, now, fb_cur, &cache);
            draw_fps_badge(fb_cur, st.fps_tenths);
            memcpy(fb_prev, fb_cur, sizeof(fb_prev));
            fb_to_binary(fb_cur, panel);
            fast_display_set_gray_game_view(fb_cur, GAME_VIEW_FULL);
            error = fast_display_full(d, panel, DISPLAY_GRAYSCALE);
            analog_on = (error == ESP_OK);
            last_change = esp_timer_get_time();
            player_fps_reset(&fps, last_change);
            next_image = 0;
            continue;
        }

        fast_display_wait_slot(d, next_image);
        now = esp_timer_get_time();

        bool content_changed = false;
        if (now >= next_image) {
            kb_reap_popups(&st, now);
            (void)ios_kb_render_cached(&st, now, fb_cur, &cache);
            draw_fps_badge(fb_cur, st.fps_tenths);
            if (memcmp(fb_cur, fb_prev, sizeof(fb_cur)) != 0) {
                memcpy(fb_prev, fb_cur, sizeof(fb_prev));
                content_changed = true;
                last_change = now;
            }
            next_image = fast_display_next_image(next_image, now);
        }

        bool fps_changed = player_fps_poll(&fps, now);
        if (fps_changed) {
            st.fps_tenths = (uint16_t)fps.tenths;
            draw_fps_badge(fb_cur, st.fps_tenths);
            memcpy(fb_prev, fb_cur, sizeof(fb_prev));
            last_change = now;
        }

        unsigned pending = fast_display_pending(d);
        if (content_changed) overlay_only = false;
        else if (fps_changed && !pending) overlay_only = true;
        if (content_changed || fps_changed || pending) {
            bool real_work = content_changed || (pending && !overlay_only);
            fast_display_set_gray_game_view(fb_cur, GAME_VIEW_FULL);
            error = fast_display_update(d, panel);
            if (error) break;
            if (real_work) player_fps_presented(&fps);
            analog_on = true;
            pending = fast_display_pending(d);
            if (!pending) overlay_only = false;
        }

        /* Automatic 750ms idle analog power-off keeps the glass at 0V between words. */
        if (!content_changed && !fps_changed && !pending && analog_on && now - last_change >= 750000) {
            ssd1681_timing_t timing;
            error = ssd1681_analog_power(d, false, &timing);
            analog_on = false;
        }
    }

    free(cache.fb);
    fast_display_set_gray_game(NULL);
#ifndef CONFIG_IDF_TARGET_ESP32
    game_audio_set_playing(false);
    if (error == ESP_OK && !screen_failed()) {
        if (screen_take_display(d, 1, analog_on)) d = NULL;
        else error = fast_display_finish(d, panel);
    }
    esp_err_t off = ssd1681_destroy(d);
    if (error == ESP_OK) error = off;
    if (error != ESP_OK) screen_fail();
#else
    if (error == ESP_OK) error = fast_display_finish(d, panel);
    esp_err_t off = ssd1681_destroy(d);
    if (error == ESP_OK) error = off;
#endif
    ESP_LOGI(TAG, "IOS_KB_END,error,%d", error);
    vTaskPrioritySet(NULL, caller_priority);
}

#else
/* Host PNG preview harness: compile with -DHOST_PREVIEW to inspect exact 200x200 renders! */
#include <stdio.h>

static void write_pgm(const char *path, const uint8_t *fb)
{
    static const uint8_t lut[4] = {255, 206, 152, 18};
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5\n%d %d\n255\n", KB_W, KB_H);
    for (int y = 0; y < KB_H; ++y)
        for (int x = 0; x < KB_W; ++x)
            fputc(lut[get_px(fb, x, y)], f);
    fclose(f);
}

int main(void)
{
    uint8_t fb[KB_FB_BYTES];
    ios_kb_state_t st;
    int tone = 0;
    int64_t t = 1000000;

    /* Frame 1: Typing "Hello world" with active popup on 'g' and lowercase keys. */
    kb_init_state(&st, t);
    const char *msg = "Hello, iPhone";
    for (const char *p = msg; *p; ++p) {
        t += 120000;
        kb_apply_event(&st, IOS_KB_EVT_KEY_DOWN, (uint8_t)*p, t, &tone);
        t += 50000;
        kb_apply_event(&st, IOS_KB_EVT_KEY_UP, (uint8_t)*p, t, &tone);
    }
    t += 500000;
    kb_reap_popups(&st, t);
    kb_apply_event(&st, IOS_KB_EVT_KEY_DOWN, 'g', t, &tone);
    ios_kb_render(&st, t + POPUP_GROW_US, fb);
    draw_fps_badge(fb, 297);
    write_pgm("/tmp/ios_kb_preview_mid.pgm", fb);

    /* Frame 2: Edge key 'Q' popped up with Shift active (uppercase keys!). */
    kb_init_state(&st, t);
    kb_apply_event(&st, IOS_KB_EVT_KEY_DOWN, 'Q', t, &tone);
    st.shift_held = true;
    ios_kb_render(&st, t + POPUP_GROW_US, fb);
    write_pgm("/tmp/ios_kb_preview_edge_q.pgm", fb);

    /* Frame 3: 123 numbers/symbols page with '@' popped up! */
    kb_init_state(&st, t);
    const char *msg3 = "eric@pebble.com";
    for (const char *p = msg3; *p; ++p) {
        t += 120000;
        kb_apply_event(&st, IOS_KB_EVT_KEY_DOWN, (uint8_t)*p, t, &tone);
        kb_apply_event(&st, IOS_KB_EVT_KEY_UP, (uint8_t)*p, t, &tone);
    }
    t += 500000;
    kb_reap_popups(&st, t);
    kb_apply_event(&st, IOS_KB_EVT_KEY_DOWN, '@', t, &tone);
    ios_kb_render(&st, t + POPUP_GROW_US, fb);
    write_pgm("/tmp/ios_kb_preview_123.pgm", fb);
    return 0;
}
#endif
