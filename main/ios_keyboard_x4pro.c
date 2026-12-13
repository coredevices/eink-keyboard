#include "ios_keyboard_x4pro.h"
#include "ios_font_x4pro.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef HOST_PREVIEW
#include "gt911_touch.h"
#include "uc8279_fast.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#endif

/* 4-shade grayscale packed into 480x400 2bpp framebuffers (4 pixels/byte,
 * leftmost pixel in bits 1:0): 0=White, 1=Light Gray, 2=Dark Gray, 3=Black. */
enum {
    SHADE_W = 0,
    SHADE_L = 1,
    SHADE_D = 2,
    SHADE_K = 3,
};

#define FB_W 480
#define FB_H 400
#define FB_STRIDE (FB_W / 4)
#define FB_BYTES (FB_STRIDE * FB_H) /* 48,000 bytes */
#define SCREEN_H 800
#define BOT_Y0 400

/* Bottom-half (480x400, local ly = 0..399) layout geometry. */
#define TOOLBAR_H    30
#define PILL_X       12
#define PILL_Y       34
#define PILL_W       456
#define PILL_H       58
#define PILL_R       24
#define SEND_CX      440
#define SEND_CY      (PILL_Y + PILL_H / 2)
#define SEND_R       19

#define TRAY_Y0      102
#define KEY_H        58
#define ROW_PITCH    72
#define ROW0_Y       112
#define ROW1_Y       (ROW0_Y + ROW_PITCH)
#define ROW2_Y       (ROW1_Y + ROW_PITCH)
#define ROW3_Y       (ROW2_Y + ROW_PITCH)
#define KEY_R        8

#define MAX_POPUPS   4
#define TEXT_MAX     256

/* Responsive timings (microseconds). */
#define POPUP_GROW_US            48000
#define POPUP_MIN_HOLD_US        95000
#define POPUP_SHRINK_US          72000
#define MOD_FLASH_US             110000
#define DOUBLE_SHIFT_US          400000
#define BKSP_REPEAT_DELAY_US     380000
#define BKSP_REPEAT_PERIOD_US    110000
#define CURSOR_BLINK_US          650000
#define CURSOR_SOLID_US          650000
#define CURSOR_IDLE_STOP_US      5000000
#define IDLE_POWER_OFF_US        900000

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
    int64_t up_us;
} kb_popup_t;

typedef struct {
    int16_t x, y, w, h;
    const char *label;
    uint8_t ctl;
} tool_btn_t;

static const tool_btn_t s_tool_btns[3] = {
    {12,  4, 68, 22, "Clean", X4_KB_CTL_CLEAN},
    {86,  4, 66, 22, "Clear", X4_KB_CTL_CLEAR},
    {158, 4, 84, 22, NULL,    X4_KB_CTL_CYCLE_PROFILE},
};

typedef struct {
    char text[TEXT_MAX + 1];
    size_t text_len;
    uint32_t text_gen;
    uint8_t page; /* 0=ABC, 1=123, 2=#+= */
    bool auto_page;
    bool shift_held;
    bool shift_once;
    bool caps_lock;
    bool dirty_clean;
    uint16_t fps_tenths;
    char profile_label[12];
    int64_t last_type_us;
    int64_t last_shift_tap_us;
    int64_t mod_flash_until[7];
    bool mod_held[7];
    kb_popup_t popups[MAX_POPUPS];
    /* Active capacitive touch tracking */
    bool touch_active;
    uint8_t touch_id;
    int touch_key_idx;      /* -1 if not on a key */
    int64_t bksp_next_us;   /* auto-repeat timer when holding backspace */
} x4_kb_state_t;

/* Exact iPhone Light key layout scaled to 480px portrait width. */
static unsigned build_page_keys(uint8_t page, bool upper, kb_key_t *out)
{
    unsigned n = 0;
    if (page == 0) {
        static const char r0[] = "qwertyuiop";
        static const char r1[] = "asdfghjkl";
        static const char r2[] = "zxcvbnm";
        for (int i = 0; i < 10; ++i) {
            char c = upper ? (char)(r0[i] - 32) : r0[i];
            out[n++] = (kb_key_t){8 + i * 47, ROW0_Y, 42, KEY_H, KEY_CHAR, c, NULL};
        }
        for (int i = 0; i < 9; ++i) {
            char c = upper ? (char)(r1[i] - 32) : r1[i];
            out[n++] = (kb_key_t){31 + i * 47, ROW1_Y, 42, KEY_H, KEY_CHAR, c, NULL};
        }
        out[n++] = (kb_key_t){8, ROW2_Y, 58, KEY_H, KEY_SHIFT, 0, NULL};
        for (int i = 0; i < 7; ++i) {
            char c = upper ? (char)(r2[i] - 32) : r2[i];
            out[n++] = (kb_key_t){78 + i * 47, ROW2_Y, 42, KEY_H, KEY_CHAR, c, NULL};
        }
        out[n++] = (kb_key_t){414, ROW2_Y, 58, KEY_H, KEY_BKSP, '\b', NULL};
        out[n++] = (kb_key_t){8, ROW3_Y, 106, KEY_H, KEY_PAGE_123, 0, "123"};
    } else if (page == 1) {
        static const char r0[] = "1234567890";
        static const char r1[] = "-/:;()$&@\"";
        static const char r2[] = ".,?!'";
        for (int i = 0; i < 10; ++i)
            out[n++] = (kb_key_t){8 + i * 47, ROW0_Y, 42, KEY_H, KEY_CHAR, r0[i], NULL};
        for (int i = 0; i < 10; ++i)
            out[n++] = (kb_key_t){8 + i * 47, ROW1_Y, 42, KEY_H, KEY_CHAR, r1[i], NULL};
        out[n++] = (kb_key_t){8, ROW2_Y, 58, KEY_H, KEY_PAGE_SYM, 0, "#+="};
        for (int i = 0; i < 5; ++i)
            out[n++] = (kb_key_t){78 + i * 66, ROW2_Y, 60, KEY_H, KEY_CHAR, r2[i], NULL};
        out[n++] = (kb_key_t){414, ROW2_Y, 58, KEY_H, KEY_BKSP, '\b', NULL};
        out[n++] = (kb_key_t){8, ROW3_Y, 106, KEY_H, KEY_PAGE_123, 0, "ABC"};
    } else {
        static const char r0[] = "[]{}#%^*+=";
        static const char r1[] = "_\\|~<>`^$*";
        static const char r2[] = ".,?!'";
        for (int i = 0; i < 10; ++i)
            out[n++] = (kb_key_t){8 + i * 47, ROW0_Y, 42, KEY_H, KEY_CHAR, r0[i], NULL};
        for (int i = 0; i < 10; ++i)
            out[n++] = (kb_key_t){8 + i * 47, ROW1_Y, 42, KEY_H, KEY_CHAR, r1[i], NULL};
        out[n++] = (kb_key_t){8, ROW2_Y, 58, KEY_H, KEY_PAGE_SYM, 0, "123"};
        for (int i = 0; i < 5; ++i)
            out[n++] = (kb_key_t){78 + i * 66, ROW2_Y, 60, KEY_H, KEY_CHAR, r2[i], NULL};
        out[n++] = (kb_key_t){414, ROW2_Y, 58, KEY_H, KEY_BKSP, '\b', NULL};
        out[n++] = (kb_key_t){8, ROW3_Y, 106, KEY_H, KEY_PAGE_123, 0, "ABC"};
    }
    out[n++] = (kb_key_t){122, ROW3_Y, 236, KEY_H, KEY_SPACE, ' ', "space"};
    out[n++] = (kb_key_t){366, ROW3_Y, 106, KEY_H, KEY_RETURN, '\r', "return"};
    return n;
}

static inline uint8_t get_px(const uint8_t *fb, int x, int y)
{
    if ((unsigned)x >= FB_W || (unsigned)y >= FB_H) return SHADE_W;
    return (fb[y * FB_STRIDE + (x >> 2)] >> ((x & 3) * 2)) & 3u;
}

static inline void set_px(uint8_t *fb, int x, int y, uint8_t shade)
{
    if ((unsigned)x >= FB_W || (unsigned)y >= FB_H) return;
    uint8_t *p = &fb[y * FB_STRIDE + (x >> 2)];
    unsigned shift = (unsigned)(x & 3) * 2;
    *p = (uint8_t)((*p & ~(3u << shift)) | ((shade & 3u) << shift));
}

static void fill_hline(uint8_t *fb, int x0, int x1, int y, uint8_t shade)
{
    if ((unsigned)y >= FB_H) return;
    if (x0 < 0) x0 = 0;
    if (x1 >= FB_W) x1 = FB_W - 1;
    if (x0 > x1) return;
    uint8_t *row = fb + y * FB_STRIDE;
    while (x0 <= x1 && (x0 & 3)) {
        unsigned shift = (unsigned)(x0 & 3) * 2;
        uint8_t *p = &row[x0 >> 2];
        *p = (uint8_t)((*p & ~(3u << shift)) | ((shade & 3u) << shift));
        ++x0;
    }
    uint8_t packed = (uint8_t)(shade | (shade << 2) | (shade << 4) | (shade << 6));
    while (x0 + 3 <= x1) {
        row[x0 >> 2] = packed;
        x0 += 4;
    }
    while (x0 <= x1) {
        unsigned shift = (unsigned)(x0 & 3) * 2;
        uint8_t *p = &row[x0 >> 2];
        *p = (uint8_t)((*p & ~(3u << shift)) | ((shade & 3u) << shift));
        ++x0;
    }
}

static void fill_rect(uint8_t *fb, int x, int y, int w, int h, uint8_t shade)
{
    for (int row = y; row < y + h; ++row) fill_hline(fb, x, x + w - 1, row, shade);
}

static int corner_inset(int r, int d)
{
    if (r <= 0 || d >= r) return 0;
    float dy = (float)(r - d) - 0.5f;
    float dx = (float)r - sqrtf((float)(r * r) - dy * dy);
    int v = (int)(dx + 0.35f);
    return v < 0 ? 0 : v;
}

static void draw_round_rect(uint8_t *fb, int x, int y, int w, int h, int r, uint8_t fill)
{
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int dy = 0; dy < h; ++dy) {
        int inset = 0;
        if (dy < r) inset = corner_inset(r, dy);
        else if (h - 1 - dy < r) inset = corner_inset(r, h - 1 - dy);
        fill_hline(fb, x + inset, x + w - 1 - inset, y + dy, fill);
    }
}

static void draw_round_rect_border(uint8_t *fb, int x, int y, int w, int h, int r, int bw,
                                   uint8_t fill, uint8_t border)
{
    draw_round_rect(fb, x, y, w, h, r, border);
    if (w > 2 * bw && h > 2 * bw) {
        draw_round_rect(fb, x + bw, y + bw, w - 2 * bw, h - 2 * bw, r > bw ? r - bw : 0, fill);
    }
}

static void draw_circle(uint8_t *fb, int cx, int cy, int r, uint8_t fill)
{
    for (int dy = -r; dy <= r; ++dy) {
        int dx = (int)sqrtf((float)(r * r - dy * dy) + 0.25f);
        fill_hline(fb, cx - dx, cx + dx, cy + dy, fill);
    }
}

static void draw_glyph_clipped(uint8_t *fb, const ios_x4_font_t *font, char ch,
                               int pen_x, int baseline_y, uint8_t fg,
                               int clip_x0, int clip_x1)
{
    if (ch < 32 || ch > 126) return;
    const ios_x4_glyph_t *g = &font->glyphs[(unsigned)(ch - 32)];
    if (!g->w || !g->h) return;
    const unsigned row_bytes = (g->w + 3u) / 4u;
    const uint8_t *data = font->data + g->offset;
    const int gx0 = pen_x + g->xoff;
    const int gy0 = baseline_y + g->yoff;
    for (unsigned ry = 0; ry < g->h; ++ry) {
        int py = gy0 + (int)ry;
        if ((unsigned)py >= FB_H) continue;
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

static int measure_text(const ios_x4_font_t *font, const char *s)
{
    int w = 0;
    for (; *s; ++s) {
        if (*s < 32 || *s > 126) continue;
        w += font->glyphs[(unsigned)(*s - 32)].adv;
    }
    return w;
}

static void draw_text_line(uint8_t *fb, const ios_x4_font_t *font, const char *s,
                           int x, int baseline_y, uint8_t fg, int clip_x0, int clip_x1)
{
    int pen = x;
    for (; *s; ++s) {
        if (*s < 32 || *s > 126) continue;
        draw_glyph_clipped(fb, font, *s, pen, baseline_y, fg, clip_x0, clip_x1);
        pen += font->glyphs[(unsigned)(*s - 32)].adv;
    }
}

static void draw_centered_char(uint8_t *fb, const ios_x4_font_t *font, char ch,
                               int cx, int cy, uint8_t fg, bool align_lowercase, bool optical_center)
{
    if (ch < 32 || ch > 126) return;
    const ios_x4_glyph_t *g = &font->glyphs[(unsigned)(ch - 32)];
    int pen_x = cx - ((int)g->w / 2) - g->xoff;
    int baseline_y;
    if (optical_center || ch == '-' || ch == '_' || ch == '.' || ch == ',' || ch == '\'' || ch == '"') {
        baseline_y = cy - (g->yoff + (int)g->h / 2);
    } else {
        int ref_top = (align_lowercase && ch >= 'a' && ch <= 'z') ? font->x_top : font->cap_top;
        baseline_y = cy - ref_top / 2;
    }
    draw_glyph_clipped(fb, font, ch, pen_x, baseline_y, fg, 0, FB_W);
}

static void draw_centered_label(uint8_t *fb, const ios_x4_font_t *font, const char *s,
                                int cx, int cy, uint8_t fg)
{
    int w = measure_text(font, s);
    int pen_x = cx - w / 2;
    int baseline_y = cy - font->cap_top / 2;
    draw_text_line(fb, font, s, pen_x, baseline_y, fg, 0, FB_W);
}

/* Crisp 2.4x vector iOS Shift upward arrow (hollow when off, solid when on, + underline for Caps). */
static void draw_shift_icon(uint8_t *fb, int cx, int cy, bool filled, bool caps)
{
    const int top = cy - 12;
    /* Arrowhead: 12 rows tall (half-width 0..11) */
    for (int dy = 0; dy < 12; ++dy) {
        int hw = dy;
        int y = top + dy;
        if (filled) {
            fill_hline(fb, cx - hw, cx + hw, y, SHADE_K);
        } else {
            if (dy < 2) {
                fill_hline(fb, cx - hw, cx + hw, y, SHADE_K);
            } else {
                fill_hline(fb, cx - hw, cx - hw + 2, y, SHADE_K);
                fill_hline(fb, cx + hw - 2, cx + hw, y, SHADE_K);
            }
        }
    }
    /* Horizontal shoulder */
    if (!filled) {
        fill_hline(fb, cx - 11, cx - 5, top + 12, SHADE_K);
        fill_hline(fb, cx - 11, cx - 5, top + 13, SHADE_K);
        fill_hline(fb, cx + 5, cx + 11, top + 12, SHADE_K);
        fill_hline(fb, cx + 5, cx + 11, top + 13, SHADE_K);
    } else {
        fill_hline(fb, cx - 11, cx + 11, top + 12, SHADE_K);
    }
    /* Stem: 9 rows tall */
    int stem_h = caps ? 7 : 9;
    for (int dy = 12; dy < 12 + stem_h; ++dy) {
        int y = top + dy;
        if (filled) {
            fill_hline(fb, cx - 5, cx + 5, y, SHADE_K);
        } else {
            fill_hline(fb, cx - 5, cx - 3, y, SHADE_K);
            fill_hline(fb, cx + 3, cx + 5, y, SHADE_K);
        }
    }
    /* Bottom of stem */
    fill_hline(fb, cx - 5, cx + 5, top + 12 + stem_h, SHADE_K);
    fill_hline(fb, cx - 5, cx + 5, top + 13 + stem_h, SHADE_K);
    /* Caps lock underline bar */
    if (caps) {
        fill_hline(fb, cx - 6, cx + 6, top + 24, SHADE_K);
        fill_hline(fb, cx - 6, cx + 6, top + 25, SHADE_K);
    }
}

/* Crisp 2.4x vector iOS Backspace icon (pentagon housing + bold X). */
static void draw_bksp_icon(uint8_t *fb, int cx, int cy, bool pressed, uint8_t bg)
{
    const int half_h = 10;
    const int left_tip = cx - 15;
    const int body_l = cx - 6;
    const int body_r = cx + 14;
    const uint8_t fg = pressed ? SHADE_W : SHADE_K;
    const uint8_t fill = pressed ? SHADE_K : bg;

    for (int dy = -half_h; dy <= half_h; ++dy) {
        int ady = dy < 0 ? -dy : dy;
        int xl = left_tip + (ady * (body_l - left_tip) + half_h / 2) / half_h;
        int xr = body_r - (ady >= half_h - 1 ? 1 : 0);
        int y = cy + dy;
        if (ady >= half_h - 1) {
            fill_hline(fb, xl, xr, y, SHADE_K);
        } else {
            fill_hline(fb, xl, xr, y, fill);
            fill_hline(fb, xl, xl + 2, y, SHADE_K);
            fill_hline(fb, xr - 1, xr, y, SHADE_K);
        }
    }
    /* Crisp bold X centered at (cx + 4, cy) */
    int xcx = cx + 4;
    for (int d = -4; d <= 4; ++d) {
        fill_hline(fb, xcx + d - 1, xcx + d, cy + d, fg);
        fill_hline(fb, xcx - d - 1, xcx - d, cy + d, fg);
    }
}

/* Upward arrow inside the circular iMessage send button. */
static void draw_send_arrow(uint8_t *fb, int cx, int cy, uint8_t fg)
{
    for (int dy = -8; dy <= 8; ++dy) {
        fill_hline(fb, cx - 1, cx + 1, cy + dy, fg);
    }
    for (int d = 0; d <= 6; ++d) {
        fill_hline(fb, cx - d - 1, cx - d + 1, cy - 8 + d, fg);
        fill_hline(fb, cx + d - 1, cx + d + 1, cy - 8 + d, fg);
    }
}

static void draw_keycap(uint8_t *fb, const kb_key_t *k, bool pressed, bool shift_on, bool caps_lock)
{
    bool is_mod = (k->kind != KEY_CHAR && k->kind != KEY_SPACE);
    uint8_t bg;
    if (k->kind == KEY_SHIFT) {
        bg = (shift_on || pressed) ? SHADE_W : SHADE_L;
    } else if (is_mod) {
        bg = pressed ? SHADE_W : SHADE_L;
    } else {
        bg = pressed ? SHADE_L : SHADE_W;
    }

    /* Authentic iOS bottom drop shadow (2px subtle dark lip under key). */
    draw_round_rect(fb, k->x, k->y + 2, k->w, k->h, KEY_R, SHADE_D);
    if (is_mod && bg == SHADE_L) {
        /* Distinct outline so modifier keycaps read clearly against the light gray tray. */
        draw_round_rect_border(fb, k->x, k->y, k->w, k->h, KEY_R, 1, bg, SHADE_D);
    } else {
        draw_round_rect(fb, k->x, k->y, k->w, k->h, KEY_R, bg);
    }

    int cx = k->x + k->w / 2;
    int cy = k->y + k->h / 2;
    if (k->kind == KEY_CHAR) {
        draw_centered_char(fb, &ios_x4_font_key, k->ch, cx, cy, SHADE_K, true, false);
    } else if (k->kind == KEY_SHIFT) {
        draw_shift_icon(fb, cx, cy, shift_on || caps_lock, caps_lock);
    } else if (k->kind == KEY_BKSP) {
        draw_bksp_icon(fb, cx, cy, pressed, bg);
    } else if (k->label) {
        draw_centered_label(fb, &ios_x4_font_mod, k->label, cx, cy, SHADE_K);
    }
}

/* Signature iPhone enlarged teardrop key-preview callout balloon.
 * Guaranteed to stay cleanly inside ly >= 0 (y >= 400 bottom half) even for Row 0! */
static void draw_ios_popup(uint8_t *fb, const kb_key_t *k, char glyph, float scale)
{
    if (scale <= 0.05f) return;

    int extra_w = (int)lroundf(30.0f * scale);
    int head_w = k->w + extra_w;
    int head_h = (int)lroundf(70.0f * scale);
    if (head_h < 22) head_h = 22;
    int neck_h = (int)lroundf(16.0f * scale);
    if (neck_h < 4) neck_h = 4;

    int k_l = k->x;
    int k_r = k->x + k->w - 1;
    int k_bot = k->y + k->h - 1;

    /* Asymmetric iOS edge clamping for Q/P/1/0 so head stays comfortably inside 0..479. */
    int head_l = k->x + (k->w - head_w) / 2;
    if (head_l < 4) head_l = 4;
    if (head_l + head_w > FB_W - 4) head_l = FB_W - 4 - head_w;
    int head_r = head_l + head_w - 1;

    int head_top = k->y - head_h - neck_h + 6;
    if (head_top < 4) head_top = 4;
    int head_bot = head_top + head_h - 1;
    int head_r_corner = (scale > 0.65f) ? 14 : 9;

    /* Compute horizontal span [lx, rx] of the unified teardrop silhouette at row y. */
    const int total_top = head_top;
    const int total_bot = k_bot;

    /* 1) Subtle drop shadow offset (+2, +2) behind teardrop */
    for (int y = total_top; y <= total_bot; ++y) {
        int lx, rx;
        if (y <= head_bot) {
            int dy = y - head_top;
            int inset = 0;
            if (dy < head_r_corner) inset = corner_inset(head_r_corner, dy);
            else if (head_bot - y < 5) inset = corner_inset(5, head_bot - y);
            lx = head_l + inset;
            rx = head_r - inset;
        } else if (y < k->y + 10) {
            float t = (float)(y - head_bot) / (float)(k->y + 10 - head_bot);
            float s = t * t * (3.0f - 2.0f * t);
            lx = (int)lroundf((float)head_l + ((float)k_l - (float)head_l) * s);
            rx = (int)lroundf((float)head_r + ((float)k_r - (float)head_r) * s);
        } else {
            int dy_bot = k_bot - y;
            int inset = (dy_bot < KEY_R) ? corner_inset(KEY_R, dy_bot) : 0;
            lx = k_l + inset;
            rx = k_r - inset;
        }
        fill_hline(fb, lx + 2, rx + 2, y + 2, SHADE_D);
    }

    /* 2) Crisp 2px continuous dark outline + pure white interior fill */
    int prev_lx = -1, prev_rx = -1;
    for (int y = total_top; y <= total_bot; ++y) {
        int lx, rx;
        if (y <= head_bot) {
            int dy = y - head_top;
            int inset = 0;
            if (dy < head_r_corner) inset = corner_inset(head_r_corner, dy);
            else if (head_bot - y < 5) inset = corner_inset(5, head_bot - y);
            lx = head_l + inset;
            rx = head_r - inset;
        } else if (y < k->y + 10) {
            float t = (float)(y - head_bot) / (float)(k->y + 10 - head_bot);
            float s = t * t * (3.0f - 2.0f * t);
            lx = (int)lroundf((float)head_l + ((float)k_l - (float)head_l) * s);
            rx = (int)lroundf((float)head_r + ((float)k_r - (float)head_r) * s);
        } else {
            int dy_bot = k_bot - y;
            int inset = (dy_bot < KEY_R) ? corner_inset(KEY_R, dy_bot) : 0;
            lx = k_l + inset;
            rx = k_r - inset;
        }
        bool cap_row = (y <= total_top + 1) || (y >= total_bot - 1);
        if (cap_row) {
            fill_hline(fb, lx, rx, y, SHADE_K);
        } else {
            fill_hline(fb, lx, rx, y, SHADE_W);
            int l_hi = (prev_lx >= 0 && prev_lx > lx) ? prev_lx : lx + 1;
            int l_lo = (prev_lx >= 0 && prev_lx < lx) ? prev_lx : lx;
            int r_lo = (prev_rx >= 0 && prev_rx < rx) ? prev_rx : rx - 1;
            int r_hi = (prev_rx >= 0 && prev_rx > rx) ? prev_rx : rx;
            if (l_hi < lx + 1) l_hi = lx + 1;
            if (r_lo > rx - 1) r_lo = rx - 1;
            fill_hline(fb, l_lo, l_hi, y, SHADE_K);
            fill_hline(fb, r_lo, r_hi, y, SHADE_K);
        }
        prev_lx = lx;
        prev_rx = rx;
    }

    /* Enlarged crisp SF Pro glyph centered in teardrop head */
    const ios_x4_font_t *pf = (scale >= 0.55f) ? &ios_x4_font_pop : &ios_x4_font_key;
    int gcx = (head_l + head_r) / 2;
    int gcy = (head_top + head_bot) / 2 + 1;
    draw_centered_char(fb, pf, glyph, gcx, gcy, SHADE_K, false, true);
}

/* Render static top half (y = 0..399, 480x400) drawn ONLY on boot / Clean Refresh. */
static void render_static_top_half(uint8_t *top_fb)
{
    memset(top_fb, 0, FB_BYTES); /* pure white */

    /* Minimal iMessage header bar */
    draw_centered_label(top_fb, &ios_x4_font_text, "iMessage", FB_W / 2, 32, SHADE_K);
    fill_hline(top_fb, 0, FB_W - 1, 64, SHADE_K);

    /* Incoming bubble (left, clean rounded outline) */
    draw_round_rect_border(top_fb, 20, 96, 396, 86, 20, 2, SHADE_W, SHADE_K);
    draw_text_line(top_fb, &ios_x4_font_title, "Xteink X4 Pro - Touch Demo", 38, 130, SHADE_K, 24, 410);
    draw_text_line(top_fb, &ios_x4_font_mod, "UC8279 0x68 + GT911 Capacitive Touch", 38, 162, SHADE_K, 24, 410);

    /* Outgoing bubble (right, bold inverted iMessage style) */
    draw_round_rect(top_fb, 114, 204, 346, 86, 20, SHADE_K);
    draw_text_line(top_fb, &ios_x4_font_title, "Bottom 480x400 fast refresh", 134, 238, SHADE_W, 120, 454);
    draw_text_line(top_fb, &ios_x4_font_mod, "Top half stays static at 0 V", 134, 270, SHADE_W, 120, 454);

    /* Subtle hairline boundary at y = 399 marking the exact 480x400 split */
    draw_centered_label(top_fb, &ios_x4_font_mod, "Active refresh constrained below this line (480x400)",
                        FB_W / 2, 376, SHADE_K);
    for (int x = 0; x < FB_W; x += 6) {
        fill_hline(top_fb, x, x + 2, 398, SHADE_K);
    }
}

/* Cached static bottom-half keyboard tray (rebuilt only on page/shift/caps change). */
static uint8_t *s_base_fb;
static bool s_base_valid;
static uint8_t s_base_page;
static bool s_base_upper;
static bool s_base_caps;

static void build_base_bottom(uint8_t *base, uint8_t page, bool upper, bool caps_lock)
{
    memset(base, 0, FB_BYTES); /* pure white top bar + composer area */
    fill_hline(base, 0, FB_W - 1, TRAY_Y0, SHADE_D);
    fill_rect(base, 0, TRAY_Y0 + 1, FB_W, FB_H - TRAY_Y0 - 1, SHADE_L);

    kb_key_t keys[36];
    unsigned nkeys = build_page_keys(page, upper, keys);
    for (unsigned i = 0; i < nkeys; ++i) {
        draw_keycap(base, &keys[i], false, upper, caps_lock);
    }
}

static void render_bottom_frame(uint8_t *fb, const x4_kb_state_t *st, int64_t now_us)
{
    const bool upper = (st->page == 0) && (st->shift_held || st->shift_once || st->caps_lock);

    if (!s_base_valid || s_base_page != st->page || s_base_upper != upper || s_base_caps != st->caps_lock) {
        build_base_bottom(s_base_fb, st->page, upper, st->caps_lock);
        s_base_valid = true;
        s_base_page = st->page;
        s_base_upper = upper;
        s_base_caps = st->caps_lock;
    }
    memcpy(fb, s_base_fb, FB_BYTES);

    /* 1) Top status + tappable control pills (ly = 0..29) */
    for (int i = 0; i < 3; ++i) {
        const tool_btn_t *b = &s_tool_btns[i];
        const char *lbl = b->label ? b->label : st->profile_label;
        draw_round_rect_border(fb, b->x, b->y, b->w, b->h, 6, 1, SHADE_W, SHADE_D);
        draw_centered_label(fb, &ios_x4_font_mod, lbl, b->x + b->w / 2, b->y + b->h / 2, SHADE_K);
    }
    char fps_buf[20];
    if (st->fps_tenths > 0) {
        snprintf(fps_buf, sizeof(fps_buf), "%u.%u FPS", st->fps_tenths / 10u, st->fps_tenths % 10u);
    } else {
        snprintf(fps_buf, sizeof(fps_buf), "-- FPS");
    }
    int fw = measure_text(&ios_x4_font_mod, fps_buf);
    int fbase = 15 - ios_x4_font_mod.cap_top / 2;
    draw_text_line(fb, &ios_x4_font_mod, fps_buf, FB_W - 14 - fw, fbase, SHADE_K, 250, FB_W - 8);

    /* 2) iMessage rounded composer input pill (ly = 34..92) */
    draw_round_rect_border(fb, PILL_X, PILL_Y, PILL_W, PILL_H, PILL_R, 2, SHADE_W, SHADE_D);
    const int text_clip_l = PILL_X + 18;
    const int text_clip_r = SEND_CX - SEND_R - 10;
    const int text_baseline = PILL_Y + PILL_H / 2 - ios_x4_font_text.cap_top / 2;
    const int avail_w = text_clip_r - text_clip_l - 8;

    int64_t since_type = now_us - st->last_type_us;
    bool cursor_on = (since_type < CURSOR_SOLID_US) ||
                     (since_type < CURSOR_IDLE_STOP_US && (((now_us / CURSOR_BLINK_US) & 1) == 0));

    if (st->text_len == 0) {
        draw_text_line(fb, &ios_x4_font_text, "iMessage", text_clip_l, text_baseline,
                       SHADE_L, text_clip_l, text_clip_r);
        if (cursor_on) {
            fill_rect(fb, text_clip_l, PILL_Y + 13, 3, 32, SHADE_K);
        }
    } else {
        int tw = measure_text(&ios_x4_font_text, st->text);
        int start_x = (tw > avail_w) ? (text_clip_l + avail_w - tw) : text_clip_l;
        draw_text_line(fb, &ios_x4_font_text, st->text, start_x, text_baseline,
                       SHADE_K, text_clip_l, text_clip_r);
        if (cursor_on) {
            int cx = start_x + tw + 3;
            if (cx > text_clip_r - 4) cx = text_clip_r - 4;
            fill_rect(fb, cx, PILL_Y + 13, 3, 32, SHADE_K);
        }
    }
    /* Circular send button inside pill right */
    draw_circle(fb, SEND_CX, SEND_CY, SEND_R, st->text_len > 0 ? SHADE_K : SHADE_L);
    draw_send_arrow(fb, SEND_CX, SEND_CY, SHADE_W);

    /* 3) Highlight any currently pressed modifier / space / return key */
    kb_key_t keys[36];
    unsigned nkeys = build_page_keys(st->page, upper, keys);
    for (unsigned i = 0; i < nkeys; ++i) {
        const kb_key_t *k = &keys[i];
        if (k->kind == KEY_CHAR) continue;
        bool pressed = st->mod_held[k->kind] || (now_us < st->mod_flash_until[k->kind]);
        if (pressed) {
            draw_keycap(fb, k, true, upper, st->caps_lock);
        }
    }

    /* 4) Floating iOS teardrop callout balloons (painted on top of tray + composer pill!) */
    for (int p = 0; p < MAX_POPUPS; ++p) {
        const kb_popup_t *pop = &st->popups[p];
        if (!pop->active || pop->page != st->page || pop->key_idx >= nkeys) continue;
        float scale = 1.0f;
        int64_t age = now_us - pop->down_us;
        if (age < POPUP_GROW_US) {
            float t = (float)age / (float)POPUP_GROW_US;
            scale = 0.45f + 0.55f * (1.0f - (1.0f - t) * (1.0f - t));
        } else if (!pop->held && pop->up_us > 0) {
            int64_t hold_end = pop->down_us + POPUP_MIN_HOLD_US;
            int64_t shrink_start = pop->up_us > hold_end ? pop->up_us : hold_end;
            if (now_us > shrink_start) {
                float t = (float)(now_us - shrink_start) / (float)POPUP_SHRINK_US;
                if (t >= 1.0f) continue;
                scale = 1.0f - t * t;
            }
        }
        draw_ios_popup(fb, &keys[pop->key_idx], pop->glyph, scale);
    }
}

/* --- Keyboard State & Touch Hit-Testing Helpers --- */

static void append_char(x4_kb_state_t *st, char ch, int64_t now_us)
{
    if (ch == '\b') {
        if (st->text_len > 0) {
            st->text[--st->text_len] = '\0';
            st->text_gen++;
        }
    } else if (ch == '\r' || ch == '\n') {
        st->text_len = 0;
        st->text[0] = '\0';
        st->text_gen++;
    } else if (ch >= 32 && ch <= 126) {
        if (st->text_len >= TEXT_MAX) {
            memmove(st->text, st->text + 32, st->text_len - 32);
            st->text_len -= 32;
        }
        st->text[st->text_len++] = ch;
        st->text[st->text_len] = '\0';
        st->text_gen++;
    }
    st->last_type_us = now_us;
}

static kb_popup_t *spawn_popup(x4_kb_state_t *st, uint8_t page, uint8_t key_idx, char glyph,
                               bool held, int64_t now_us)
{
    kb_popup_t *slot = NULL;
    for (int i = 0; i < MAX_POPUPS; ++i) {
        if (st->popups[i].active && st->popups[i].page == page && st->popups[i].key_idx == key_idx) {
            slot = &st->popups[i];
            break;
        }
    }
    if (!slot) {
        for (int i = 0; i < MAX_POPUPS; ++i) {
            if (!st->popups[i].active) {
                slot = &st->popups[i];
                break;
            }
        }
    }
    if (!slot) {
        slot = &st->popups[0];
        for (int i = 1; i < MAX_POPUPS; ++i) {
            if (st->popups[i].down_us < slot->down_us) slot = &st->popups[i];
        }
    }
    slot->active = true;
    slot->held = held;
    slot->page = page;
    slot->key_idx = key_idx;
    slot->glyph = glyph;
    slot->down_us = now_us;
    slot->up_us = held ? 0 : now_us;
    return slot;
}

static void release_key_popup(x4_kb_state_t *st, uint8_t page, uint8_t key_idx, int64_t now_us)
{
    for (int i = 0; i < MAX_POPUPS; ++i) {
        kb_popup_t *p = &st->popups[i];
        if (p->active && p->page == page && p->key_idx == key_idx && p->held) {
            p->held = false;
            p->up_us = now_us;
        }
    }
}

static void expire_popups(x4_kb_state_t *st, int64_t now_us)
{
    for (int i = 0; i < MAX_POPUPS; ++i) {
        kb_popup_t *p = &st->popups[i];
        if (!p->active || p->held || p->up_us == 0) continue;
        int64_t hold_end = p->down_us + POPUP_MIN_HOLD_US;
        int64_t shrink_start = p->up_us > hold_end ? p->up_us : hold_end;
        if (now_us >= shrink_start + POPUP_SHRINK_US) {
            p->active = false;
        }
    }
}

static bool has_active_animations(const x4_kb_state_t *st, int64_t now_us)
{
    for (int i = 0; i < MAX_POPUPS; ++i) {
        if (st->popups[i].active) return true;
    }
    for (int k = 0; k < 7; ++k) {
        if (st->mod_held[k] || now_us < st->mod_flash_until[k]) return true;
    }
    return false;
}

/* Hit-test touch point (local bottom-half x, ly) to nearest key in row so gap taps never miss. */
static int hit_test_key(const kb_key_t *keys, unsigned nkeys, int x, int ly)
{
    if (ly < TRAY_Y0) return -1;
    /* Direct bounding-box hit first (with 3px padding). */
    for (unsigned i = 0; i < nkeys; ++i) {
        const kb_key_t *k = &keys[i];
        if (x >= k->x - 3 && x < k->x + k->w + 3 && ly >= k->y - 6 && ly < k->y + k->h + 6) {
            return (int)i;
        }
    }
    /* Otherwise snap to closest key horizontally in the matching row band. */
    int best = -1;
    int best_d = 9999;
    for (unsigned i = 0; i < nkeys; ++i) {
        const kb_key_t *k = &keys[i];
        int dy = ly - (k->y + k->h / 2);
        if (dy < 0) dy = -dy;
        if (dy > ROW_PITCH / 2) continue;
        int cx = k->x + k->w / 2;
        int dx = x - cx;
        if (dx < 0) dx = -dx;
        if (dx < best_d) {
            best_d = dx;
            best = (int)i;
        }
    }
    return best;
}

#ifndef HOST_PREVIEW

static const char *TAG = "x4_kb";

/* Lock-free ring buffer for USB-Serial/JTAG + physical button events. */
typedef struct {
    uint8_t type;
    uint8_t code;
} kb_evt_t;

#define EVT_RING_CAP 64
static kb_evt_t s_evt_ring[EVT_RING_CAP];
static _Atomic unsigned s_evt_head;
static _Atomic unsigned s_evt_tail;

void x4_keyboard_push_event(uint8_t type, uint8_t code)
{
    unsigned h = atomic_load_explicit(&s_evt_head, memory_order_relaxed);
    unsigned next = (h + 1u) % EVT_RING_CAP;
    if (next == atomic_load_explicit(&s_evt_tail, memory_order_acquire)) return;
    s_evt_ring[h] = (kb_evt_t){type, code};
    atomic_store_explicit(&s_evt_head, next, memory_order_release);
}

static bool pop_event(kb_evt_t *out)
{
    unsigned t = atomic_load_explicit(&s_evt_tail, memory_order_relaxed);
    if (t == atomic_load_explicit(&s_evt_head, memory_order_acquire)) return false;
    *out = s_evt_ring[t];
    atomic_store_explicit(&s_evt_tail, (t + 1u) % EVT_RING_CAP, memory_order_release);
    return true;
}

static int find_char_key(uint8_t page, bool upper, char ch, kb_key_t *keys_out, unsigned *n_out)
{
    unsigned n = build_page_keys(page, upper, keys_out);
    if (n_out) *n_out = n;
    for (unsigned i = 0; i < n; ++i) {
        if (keys_out[i].kind == KEY_CHAR) {
            if (keys_out[i].ch == ch) return (int)i;
            if (page == 0 && ((ch >= 'A' && ch <= 'Z' && keys_out[i].ch == (char)(ch + 32)) ||
                              (ch >= 'a' && ch <= 'z' && keys_out[i].ch == (char)(ch - 32)))) {
                return (int)i;
            }
        }
    }
    return -1;
}

static void handle_control(x4_kb_state_t *st, uint8_t ctl, int64_t now_us)
{
    switch (ctl) {
    case X4_KB_CTL_SHIFT_DOWN:
        st->shift_held = true;
        st->mod_held[KEY_SHIFT] = true;
        st->mod_flash_until[KEY_SHIFT] = now_us + MOD_FLASH_US;
        break;
    case X4_KB_CTL_SHIFT_UP:
        st->shift_held = false;
        st->mod_held[KEY_SHIFT] = false;
        break;
    case X4_KB_CTL_CAPS_ON:
        st->caps_lock = true;
        st->mod_flash_until[KEY_SHIFT] = now_us + MOD_FLASH_US;
        break;
    case X4_KB_CTL_CAPS_OFF:
        st->caps_lock = false;
        break;
    case X4_KB_CTL_PAGE_123:
        st->page = 1;
        st->auto_page = false;
        break;
    case X4_KB_CTL_PAGE_SYM:
        st->page = 2;
        st->auto_page = false;
        break;
    case X4_KB_CTL_PAGE_ABC:
        st->page = 0;
        st->auto_page = false;
        break;
    case X4_KB_CTL_CLEAR:
        st->text_len = 0;
        st->text[0] = '\0';
        st->text_gen++;
        st->last_type_us = now_us;
        break;
    case X4_KB_CTL_CLEAN:
        st->dirty_clean = true;
        break;
    case X4_KB_CTL_CYCLE_PROFILE: {
        uc8279_profile_t next = (uc8279_profile_t)((uc8279_fast_get_profile() + 1) % UC8279_PROFILE_COUNT);
        uc8279_fast_set_profile(next);
        snprintf(st->profile_label, sizeof(st->profile_label), "%s", uc8279_fast_profile_name(next));
        st->last_type_us = now_us;
        break;
    }
    default:
        break;
    }
}

static void handle_serial_event(x4_kb_state_t *st, const kb_evt_t *ev, int64_t now_us)
{
    if (ev->type == X4_KB_EVT_CONTROL) {
        handle_control(st, ev->code, now_us);
        return;
    }
    bool down = (ev->type == X4_KB_EVT_KEY_DOWN);
    uint8_t c = ev->code;

    if (c == 0x0E) { /* Shift */
        st->shift_held = down;
        st->mod_held[KEY_SHIFT] = down;
        if (down) st->mod_flash_until[KEY_SHIFT] = now_us + MOD_FLASH_US;
        return;
    }
    if (c == 0x0F && down) { /* Caps Lock */
        st->caps_lock = !st->caps_lock;
        st->mod_flash_until[KEY_SHIFT] = now_us + MOD_FLASH_US;
        return;
    }
    if (c == 0x08 || c == 0x7F) {
        st->mod_held[KEY_BKSP] = down;
        if (down) {
            st->mod_flash_until[KEY_BKSP] = now_us + MOD_FLASH_US;
            append_char(st, '\b', now_us);
        }
        return;
    }
    if (c == ' ') {
        st->mod_held[KEY_SPACE] = down;
        if (down) {
            st->mod_flash_until[KEY_SPACE] = now_us + MOD_FLASH_US;
            append_char(st, ' ', now_us);
            if (st->auto_page && st->page != 0) {
                st->page = 0;
                st->auto_page = false;
            }
        }
        return;
    }
    if (c == '\r' || c == '\n') {
        st->mod_held[KEY_RETURN] = down;
        if (down) {
            st->mod_flash_until[KEY_RETURN] = now_us + MOD_FLASH_US;
            append_char(st, '\r', now_us);
        }
        return;
    }
    if (c >= 33 && c <= 126) {
        kb_key_t keys[36];
        bool upper = st->shift_held || st->shift_once || st->caps_lock || (c >= 'A' && c <= 'Z');
        uint8_t target_page = st->page;
        int idx = find_char_key(target_page, upper, (char)c, keys, NULL);
        if (idx < 0) {
            for (uint8_t p = 0; p < 3; ++p) {
                idx = find_char_key(p, upper, (char)c, keys, NULL);
                if (idx >= 0) {
                    target_page = p;
                    break;
                }
            }
        }
        if (down) {
            if (target_page != st->page) {
                st->page = target_page;
                st->auto_page = (target_page != 0);
            }
            if (idx >= 0) {
                spawn_popup(st, st->page, (uint8_t)idx, (char)c, true, now_us);
            }
            append_char(st, (char)c, now_us);
            st->shift_once = false;
        } else if (idx >= 0) {
            release_key_popup(st, target_page, (uint8_t)idx, now_us);
        }
    }
}

static void commit_touch_key(x4_kb_state_t *st, int key_idx, int64_t now_us)
{
    bool upper = (st->page == 0) && (st->shift_held || st->shift_once || st->caps_lock);
    kb_key_t keys[36];
    unsigned nkeys = build_page_keys(st->page, upper, keys);
    if (key_idx < 0 || (unsigned)key_idx >= nkeys) return;

    const kb_key_t *k = &keys[key_idx];
    if (k->kind == KEY_CHAR) {
        release_key_popup(st, st->page, (uint8_t)key_idx, now_us);
        append_char(st, k->ch, now_us);
        if (st->page == 0 && st->shift_once && !st->caps_lock) {
            st->shift_once = false;
        }
    } else if (k->kind == KEY_SPACE) {
        st->mod_held[KEY_SPACE] = false;
        append_char(st, ' ', now_us);
        if (st->page != 0 && st->auto_page) {
            st->page = 0;
            st->auto_page = false;
        }
    } else if (k->kind == KEY_RETURN) {
        st->mod_held[KEY_RETURN] = false;
        append_char(st, '\r', now_us);
    } else {
        st->mod_held[k->kind] = false;
    }
}

static void begin_touch_key(x4_kb_state_t *st, int key_idx, int64_t now_us)
{
    bool upper = (st->page == 0) && (st->shift_held || st->shift_once || st->caps_lock);
    kb_key_t keys[36];
    unsigned nkeys = build_page_keys(st->page, upper, keys);
    if (key_idx < 0 || (unsigned)key_idx >= nkeys) return;

    const kb_key_t *k = &keys[key_idx];
    if (k->kind == KEY_CHAR) {
        spawn_popup(st, st->page, (uint8_t)key_idx, k->ch, true, now_us);
        st->last_type_us = now_us;
    } else if (k->kind == KEY_SHIFT) {
        st->mod_flash_until[KEY_SHIFT] = now_us + MOD_FLASH_US;
        if (st->caps_lock) {
            st->caps_lock = false;
            st->shift_once = false;
        } else if (now_us - st->last_shift_tap_us < DOUBLE_SHIFT_US) {
            st->caps_lock = true;
            st->shift_once = false;
        } else {
            st->shift_once = !st->shift_once;
        }
        st->last_shift_tap_us = now_us;
        st->last_type_us = now_us;
    } else if (k->kind == KEY_BKSP) {
        st->mod_held[KEY_BKSP] = true;
        st->mod_flash_until[KEY_BKSP] = now_us + MOD_FLASH_US;
        append_char(st, '\b', now_us);
        st->bksp_next_us = now_us + BKSP_REPEAT_DELAY_US;
    } else if (k->kind == KEY_PAGE_123) {
        st->mod_flash_until[KEY_PAGE_123] = now_us + MOD_FLASH_US;
        st->page = (st->page == 0) ? 1 : 0;
        st->auto_page = false;
        st->last_type_us = now_us;
    } else if (k->kind == KEY_PAGE_SYM) {
        st->mod_flash_until[KEY_PAGE_SYM] = now_us + MOD_FLASH_US;
        st->page = (st->page == 1) ? 2 : 1;
        st->auto_page = false;
        st->last_type_us = now_us;
    } else if (k->kind == KEY_SPACE || k->kind == KEY_RETURN) {
        st->mod_held[k->kind] = true;
        st->mod_flash_until[k->kind] = now_us + MOD_FLASH_US;
        st->last_type_us = now_us;
    }
}

static void handle_touch_frame(x4_kb_state_t *st, const gt911_frame_t *tf, int64_t now_us)
{
    /* Capacitive home icon below glass acts as quick Clean Refresh. */
    static bool prev_home = false;
    if (tf->home_pressed && !prev_home) {
        st->dirty_clean = true;
    }
    prev_home = tf->home_pressed;

    /* No fingers touching -> release active key cleanly! */
    if (tf->count == 0) {
        if (st->touch_active) {
            if (st->touch_key_idx >= 0) {
                commit_touch_key(st, st->touch_key_idx, now_us);
            }
            st->touch_active = false;
            st->touch_key_idx = -1;
            st->bksp_next_us = 0;
        }
        return;
    }

    /* Multi-touch rollover: if a NEW finger (different track_id) landed while another finger
     * is still down, immediately commit the old finger's key and switch tracking to the new finger! */
    const gt911_point_t *pt = &tf->pts[0];
    bool is_new_finger = !st->touch_active;
    if (st->touch_active) {
        const gt911_point_t *same = NULL;
        const gt911_point_t *newer = NULL;
        for (uint8_t i = 0; i < tf->count; ++i) {
            if (tf->pts[i].id == st->touch_id) same = &tf->pts[i];
            else if (tf->pts[i].y >= BOT_Y0) newer = &tf->pts[i];
        }
        if (newer) {
            /* Two-thumb rollover! Commit old key immediately and begin new key! */
            if (st->touch_key_idx >= 0) {
                commit_touch_key(st, st->touch_key_idx, now_us);
            }
            pt = newer;
            is_new_finger = true;
        } else if (same) {
            pt = same;
            is_new_finger = false;
        } else {
            if (st->touch_key_idx >= 0) {
                commit_touch_key(st, st->touch_key_idx, now_us);
            }
            pt = &tf->pts[0];
            is_new_finger = true;
        }
    }

    int tx = (int)pt->x;
    int ty = (int)pt->y;
    if (ty < BOT_Y0) {
        /* Touch in untouched static top half -> ignore gracefully. */
        if (is_new_finger) {
            st->touch_active = true;
            st->touch_id = pt->id;
            st->touch_key_idx = -1;
        }
        return;
    }
    int ly = ty - BOT_Y0;

    if (is_new_finger) {
        st->touch_active = true;
        st->touch_id = pt->id;
        st->touch_key_idx = -1;
        st->bksp_next_us = 0;

        /* Check top toolbar buttons ([Clean], [Clear], [Profile]) */
        if (ly < TOOLBAR_H + 4) {
            for (int i = 0; i < 3; ++i) {
                const tool_btn_t *b = &s_tool_btns[i];
                if (tx >= b->x - 4 && tx <= b->x + b->w + 4 && ly >= b->y - 4 && ly <= b->y + b->h + 6) {
                    handle_control(st, b->ctl, now_us);
                    return;
                }
            }
            return;
        }
        /* Check Send circle button inside composer pill */
        int sdx = tx - SEND_CX;
        int sdy = ly - SEND_CY;
        if (sdx * sdx + sdy * sdy <= (SEND_R + 10) * (SEND_R + 10)) {
            append_char(st, '\r', now_us);
            return;
        }
        /* Key hit test */
        bool upper = (st->page == 0) && (st->shift_held || st->shift_once || st->caps_lock);
        kb_key_t keys[36];
        unsigned nkeys = build_page_keys(st->page, upper, keys);
        int idx = hit_test_key(keys, nkeys, tx, ly);
        if (idx >= 0) {
            st->touch_key_idx = idx;
            begin_touch_key(st, idx, now_us);
        }
        return;
    }

    /* Finger dragged while held: smoothly slide popup between character keys! */
    if (st->touch_key_idx >= 0) {
        bool upper = (st->page == 0) && (st->shift_held || st->shift_once || st->caps_lock);
        kb_key_t keys[36];
        unsigned nkeys = build_page_keys(st->page, upper, keys);
        if ((unsigned)st->touch_key_idx < nkeys && keys[st->touch_key_idx].kind == KEY_CHAR) {
            int idx = hit_test_key(keys, nkeys, tx, ly);
            if (idx >= 0 && idx != st->touch_key_idx && keys[idx].kind == KEY_CHAR) {
                release_key_popup(st, st->page, (uint8_t)st->touch_key_idx, now_us);
                st->touch_key_idx = idx;
                spawn_popup(st, st->page, (uint8_t)idx, keys[idx].ch, true, now_us);
                st->last_type_us = now_us;
            }
        }
    }
}

/* Diff current vs previous 480x400 2bpp frame to get exact dirty bounding box! */
static bool diff_bottom_fb(const uint8_t *cur, const uint8_t *prev,
                           int *out_x0, int *out_ly0, int *out_x1, int *out_ly1)
{
    int x0 = FB_W, x1 = -1, y0 = FB_H, y1 = -1;
    const uint32_t *c32 = (const uint32_t *)cur;
    const uint32_t *p32 = (const uint32_t *)prev;
    const int words_per_row = FB_STRIDE / 4; /* 120 / 4 = 30 uint32 words = 480 px */

    for (int y = 0; y < FB_H; ++y) {
        const uint32_t *cr = c32 + y * words_per_row;
        const uint32_t *pr = p32 + y * words_per_row;
        for (int w = 0; w < words_per_row; ++w) {
            if (cr[w] != pr[w]) {
                int lx0 = w * 16;
                int lx1 = lx0 + 15;
                if (lx0 < x0) x0 = lx0;
                if (lx1 > x1) x1 = lx1;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
    }
    if (x1 < x0) return false;
    *out_x0 = x0;
    *out_ly0 = y0;
    *out_x1 = x1;
    *out_ly1 = y1;
    return true;
}

void x4_keyboard_run(void)
{
    /* Put hot 48KB buffers in internal DRAM (fall back to PSRAM if needed). */
    uint8_t *top_fb  = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *cur_fb  = heap_caps_malloc(FB_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *prev_fb = heap_caps_malloc(FB_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_base_fb        = heap_caps_malloc(FB_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!cur_fb)  cur_fb  = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!prev_fb) prev_fb = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_base_fb) s_base_fb = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!top_fb || !cur_fb || !prev_fb || !s_base_fb) {
        ESP_LOGE(TAG, "Framebuffer alloc failed");
        return;
    }

    x4_kb_state_t st;
    memset(&st, 0, sizeof(st));
    st.shift_once = true; /* Authentic iOS auto-capitalize on empty field */
    st.touch_key_idx = -1;
    st.last_type_us = esp_timer_get_time();
    snprintf(st.profile_label, sizeof(st.profile_label), "%s",
             uc8279_fast_profile_name(uc8279_fast_get_profile()));

    render_static_top_half(top_fb);
    render_bottom_frame(cur_fb, &st, st.last_type_us);
    memcpy(prev_fb, cur_fb, FB_BYTES);

    ESP_LOGI(TAG, "X4_KB_START,bottom_window,480x400,y0,%d", BOT_Y0);
    (void)uc8279_fast_full_clean(top_fb, cur_fb);

    int64_t last_activity_us = esp_timer_get_time();
    int64_t last_fps_log_us = last_activity_us;
    int64_t last_fps_ui_us = 0;
    uint32_t ema_scan_us = 0;
    uint32_t scan_count = 0;
    uint16_t live_fps_tenths = 0;
    bool ui_dirty_from_input = true; /* true when a real UI/typing scan ran (prevents FPS self-loop) */

    for (;;) {
        int64_t now_us = esp_timer_get_time();

        /* 1) Drain GT911 touchscreen frames */
        gt911_frame_t tf;
        while (gt911_touch_poll(&tf)) {
            if (tf.count > 0) {
                ESP_LOGI(TAG, "X4_TOUCH,cnt,%u,x,%u,y,%u", tf.count, tf.pts[0].x, tf.pts[0].y);
            }
            handle_touch_frame(&st, &tf, now_us);
            last_activity_us = now_us;
            ui_dirty_from_input = true;
        }

        /* 2) Backspace hold auto-repeat */
        if (st.touch_active && st.mod_held[KEY_BKSP] && st.bksp_next_us > 0 && now_us >= st.bksp_next_us) {
            append_char(&st, '\b', now_us);
            st.bksp_next_us = now_us + BKSP_REPEAT_PERIOD_US;
            last_activity_us = now_us;
            ui_dirty_from_input = true;
        }

        /* 3) Drain USB-Serial/JTAG & physical button events */
        kb_evt_t ev;
        while (pop_event(&ev)) {
            handle_serial_event(&st, &ev, now_us);
            last_activity_us = now_us;
            ui_dirty_from_input = true;
        }

        /* 4) Explicit full clean refresh if requested */
        if (st.dirty_clean) {
            st.dirty_clean = false;
            expire_popups(&st, now_us);
            render_bottom_frame(cur_fb, &st, now_us);
            memcpy(prev_fb, cur_fb, FB_BYTES);
            (void)uc8279_fast_full_clean(top_fb, cur_fb);
            last_activity_us = esp_timer_get_time();
            continue;
        }

        /* 5) Update animations and render latest bottom-half 480x400 frame */
        expire_popups(&st, now_us);
        /* Only refresh the on-screen FPS readout every 300 ms when real scans happened,
         * so the FPS label never triggers an infinite redraw loop or stretches small key windows! */
        if (ui_dirty_from_input && live_fps_tenths > 0 && !has_active_animations(&st, now_us) &&
            !uc8279_fast_has_work() && (now_us - last_fps_ui_us) >= 300000LL) {
            if (st.fps_tenths != live_fps_tenths) {
                st.fps_tenths = live_fps_tenths;
            }
            ui_dirty_from_input = false;
            last_fps_ui_us = now_us;
        }
        render_bottom_frame(cur_fb, &st, now_us);

        int dx0, dy0, dx1, dy1;
        if (diff_bottom_fb(cur_fb, prev_fb, &dx0, &dy0, &dx1, &dy1)) {
            uc8279_fast_submit_bottom(cur_fb, dx0, dy0, dx1, dy1);
            memcpy(prev_fb, cur_fb, FB_BYTES);
            last_activity_us = now_us;
        }

        /* 6) Drive one fast partial scan strictly within the bottom 480x400 region */
        if (uc8279_fast_has_work()) {
            uc8279_scan_stats_t stats;
            esp_err_t err = uc8279_fast_step(&stats);
            if (err == ESP_OK && stats.scanned && stats.total_us > 0) {
                scan_count++;
                /* Only fold real typing/animation scans (not tiny FPS-only scans) into FPS EMA. */
                if (ui_dirty_from_input || stats.active_pixels > 400) {
                    if (ema_scan_us == 0) ema_scan_us = stats.total_us;
                    else ema_scan_us = (ema_scan_us * 3u + stats.total_us) / 4u;
                    uint32_t fps10 = 10000000u / ema_scan_us;
                    if (fps10 > 999) fps10 = 999;
                    live_fps_tenths = (uint16_t)fps10;
                }
                last_activity_us = esp_timer_get_time();

                if (scan_count <= 10 || (last_activity_us - last_fps_log_us) >= 500000LL) {
                    ESP_LOGI(TAG, "X4_SCAN,#%lu,win,%ux%u,px,%lu,up_us,%lu,busy_us,%lu,tot_us,%lu,fps,%u.%u",
                             (unsigned long)scan_count, stats.win_w, stats.win_h,
                             (unsigned long)stats.active_pixels,
                             (unsigned long)stats.upload_us,
                             (unsigned long)stats.busy_us,
                             (unsigned long)stats.total_us,
                             live_fps_tenths / 10u, live_fps_tenths % 10u);
                    last_fps_log_us = last_activity_us;
                }
            }
            taskYIELD();
        } else {
            /* Nothing to scan right now -> power off UC8279 analog rails after idle timeout! */
            if (!has_active_animations(&st, now_us) && (now_us - last_activity_us) > IDLE_POWER_OFF_US) {
                (void)uc8279_fast_power_off();
            }
            vTaskDelay(pdMS_TO_TICKS(8));
        }
    }
}

#else /* HOST_PREVIEW */

/* Compile on macOS to visually inspect the full 480x800 (top static + bottom 480x400) layout:
 * cc -O2 -DHOST_PREVIEW -Imain main/ios_keyboard_x4pro.c -lm -o /tmp/x4_prev && /tmp/x4_prev /tmp/x4_prev.pgm */
int main(int argc, char **argv)
{
    const char *out_path = (argc > 1) ? argv[1] : "/tmp/x4pro_preview.pgm";
    uint8_t *top_fb = calloc(1, FB_BYTES);
    uint8_t *bot_fb = calloc(1, FB_BYTES);
    s_base_fb = calloc(1, FB_BYTES);

    x4_kb_state_t st;
    memset(&st, 0, sizeof(st));
    snprintf(st.text, sizeof(st.text), "Hello Pebble");
    st.text_len = strlen(st.text);
    st.fps_tenths = 248;
    snprintf(st.profile_label, sizeof(st.profile_label), "2F-4G");
    st.last_type_us = 1000000;
    /* Show enlarged teardrop popup on 'g' (row 1, idx 14) and 'q' (row 0, idx 0) */
    spawn_popup(&st, 0, 14, 'g', true, 1000000);
    spawn_popup(&st, 0, 0, 'q', true, 1000000);

    render_static_top_half(top_fb);
    render_bottom_frame(bot_fb, &st, 1200000);

    FILE *f = fopen(out_path, "wb");
    if (!f) return 1;
    fprintf(f, "P5\n%d %d\n255\n", FB_W, SCREEN_H);
    static const uint8_t lut[4] = {248, 206, 136, 18};
    for (int y = 0; y < FB_H; ++y) {
        for (int x = 0; x < FB_W; ++x) fputc(lut[get_px(top_fb, x, y)], f);
    }
    for (int y = 0; y < FB_H; ++y) {
        for (int x = 0; x < FB_W; ++x) fputc(lut[get_px(bot_fb, x, y)], f);
    }
    fclose(f);
    printf("Wrote %s (%dx%d)\n", out_path, FB_W, SCREEN_H);
    return 0;
}

#endif
