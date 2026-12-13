#include "ios_keyboard_x4pro.h"
#include "ios_autocorrect.h"
#include "ios_font_x4pro.h"
#include "x4_watchfaces.h"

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

#define FB_W      480
#define FB_H      400
#define FB_STRIDE (FB_W / 4)
#define FB_BYTES  (FB_STRIDE * FB_H) /* 48,000 bytes */
#define SCREEN_H  800
#define BOT_Y0    400

/* Bottom-half (480x400, local ly = 0..399) layout with QuickType predictive bar:
 *   ly =   0..22 : Slim status + control pills + live FPS
 *   ly =  25..73 : Rounded iMessage composer input pill + Send arrow
 *   ly =  77..111: 3-slot iOS QuickType autocorrect / suggestion strip
 *   ly = 112..399: 4-row iPhone Light keyboard (42x56 real thumb-sized keys) */
#define TOOLBAR_H    24
#define PILL_X       12
#define PILL_Y       25
#define PILL_W       456
#define PILL_H       48
#define PILL_R       22
#define SEND_CX      442
#define SEND_CY      (PILL_Y + PILL_H / 2)
#define SEND_R       17

#define QT_Y0        77
#define QT_H         34
#define QT_SLOT_W    (FB_W / 3) /* 160 px per QuickType slot */

#define TRAY_Y0      112
#define KEY_H        56
#define ROW_PITCH    70
#define ROW0_Y       120
#define ROW1_Y       (ROW0_Y + ROW_PITCH)
#define ROW2_Y       (ROW1_Y + ROW_PITCH)
#define ROW3_Y       (ROW2_Y + ROW_PITCH)
#define KEY_R        8

/* Natural human thumb-centroid offset (thumbs land ~5px below visually targeted key center). */
#define TOUCH_Y_BIAS (-5)

#define MAX_POPUPS   4
#define TEXT_MAX     256
#define CHAT_MAX     16
#define CHAT_MSG_MAX 128

/* Responsive timings (microseconds). */
#define POPUP_GROW_US          45000
#define POPUP_MIN_HOLD_US      85000
#define POPUP_SHRINK_US        65000
#define MOD_FLASH_US           100000
#define DOUBLE_SHIFT_US        400000
#define BKSP_REPEAT_DELAY_US   380000
#define BKSP_REPEAT_PERIOD_US  110000
#define CURSOR_BLINK_US        650000
#define CURSOR_SOLID_US        650000
#define CURSOR_IDLE_STOP_US    5000000
#define IDLE_POWER_OFF_US      900000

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
    {12,  2, 64, 20, "Clean", X4_KB_CTL_CLEAN},
    {82,  2, 62, 20, "Clear", X4_KB_CTL_CLEAR},
    {150, 2, 74, 20, NULL,    X4_KB_CTL_CYCLE_PROFILE},
};

typedef struct {
    char text[CHAT_MSG_MAX];
    bool outgoing; /* true = right solid black bubble, false = left outlined white bubble */
} chat_msg_t;

typedef struct {
    bool active;
    bool committed;
    uint8_t id;
    uint8_t page;
    int key_idx;
    key_kind_t kind;
    char ch;
    int16_t down_x;
    int16_t down_y;
} finger_slot_t;

#define MAX_FINGERS 5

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
    bool dirty_chat;
    uint16_t fps_tenths;
    char profile_label[12];
    int64_t last_type_us;
    int64_t last_shift_tap_us;
    int64_t mod_flash_until[7];
    bool mod_held[7];
    kb_popup_t popups[MAX_POPUPS];

    /* Autocorrect + QuickType + Bayesian touch-coordinate buffer + Backspace-undo */
    ios_ac_result_t ac;
    uint8_t next_bonus[26];
    int16_t word_tx[16];
    int16_t word_ly[16];
    uint8_t word_has_xy[16];
    int word_xy_len;
    bool undo_valid;
    size_t undo_pos;       /* start offset of autocorrected word in text[] */
    size_t undo_new_len;   /* length of replaced word + trailing delimiter */
    char undo_raw[24];     /* original raw word before autocorrect */
    char undo_delim;       /* trailing delimiter char (' ', '.', etc.) */

    /* Alternating iMessage chat history (top half y = 0..399) */
    chat_msg_t chat[CHAT_MAX];
    int chat_count;
    bool next_outgoing;

    /* Per-ID multi-touch finger tracker (supports fast 2-thumb rollover without drops/doubles) */
    finger_slot_t fingers[MAX_FINGERS];
    int64_t bksp_next_us;

    /* 5x consecutive 123/ABC tap trigger for full-screen watchface FPS demo */
    uint8_t abc_tap_streak;
    int64_t abc_last_tap_us;
    bool enter_watchface_demo;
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

static int measure_text_n(const ios_x4_font_t *font, const char *s, int n)
{
    int w = 0;
    for (int i = 0; i < n && s[i]; ++i) {
        if (s[i] < 32 || s[i] > 126) continue;
        w += font->glyphs[(unsigned)(s[i] - 32)].adv;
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

static void draw_text_line_n(uint8_t *fb, const ios_x4_font_t *font, const char *s, int n,
                             int x, int baseline_y, uint8_t fg, int clip_x0, int clip_x1)
{
    int pen = x;
    for (int i = 0; i < n && s[i]; ++i) {
        if (s[i] < 32 || s[i] > 126) continue;
        draw_glyph_clipped(fb, font, s[i], pen, baseline_y, fg, clip_x0, clip_x1);
        pen += font->glyphs[(unsigned)(s[i] - 32)].adv;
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

static void draw_centered_label_clipped(uint8_t *fb, const ios_x4_font_t *font, const char *s,
                                        int cx, int cy, uint8_t fg, int clip_x0, int clip_x1)
{
    int w = measure_text(font, s);
    int pen_x = cx - w / 2;
    if (pen_x < clip_x0) pen_x = clip_x0;
    int baseline_y = cy - font->cap_top / 2;
    draw_text_line(fb, font, s, pen_x, baseline_y, fg, clip_x0, clip_x1);
}

static void draw_centered_label(uint8_t *fb, const ios_x4_font_t *font, const char *s,
                                int cx, int cy, uint8_t fg)
{
    draw_centered_label_clipped(fb, font, s, cx, cy, fg, 0, FB_W);
}

static void draw_shift_icon(uint8_t *fb, int cx, int cy, bool filled, bool caps, uint8_t fg)
{
    const int top = cy - 12;
    for (int dy = 0; dy < 12; ++dy) {
        int hw = dy;
        int y = top + dy;
        if (filled) {
            fill_hline(fb, cx - hw, cx + hw, y, fg);
        } else if (dy < 2) {
            fill_hline(fb, cx - hw, cx + hw, y, fg);
        } else {
            fill_hline(fb, cx - hw, cx - hw + 2, y, fg);
            fill_hline(fb, cx + hw - 2, cx + hw, y, fg);
        }
    }
    if (!filled) {
        fill_hline(fb, cx - 11, cx - 5, top + 12, fg);
        fill_hline(fb, cx - 11, cx - 5, top + 13, fg);
        fill_hline(fb, cx + 5, cx + 11, top + 12, fg);
        fill_hline(fb, cx + 5, cx + 11, top + 13, fg);
    } else {
        fill_hline(fb, cx - 11, cx + 11, top + 12, fg);
    }
    int stem_h = caps ? 7 : 9;
    for (int dy = 12; dy < 12 + stem_h; ++dy) {
        int y = top + dy;
        if (filled) {
            fill_hline(fb, cx - 5, cx + 5, y, fg);
        } else {
            fill_hline(fb, cx - 5, cx - 3, y, fg);
            fill_hline(fb, cx + 3, cx + 5, y, fg);
        }
    }
    fill_hline(fb, cx - 5, cx + 5, top + 12 + stem_h, fg);
    fill_hline(fb, cx - 5, cx + 5, top + 13 + stem_h, fg);
    if (caps) {
        fill_hline(fb, cx - 6, cx + 6, top + 24, fg);
        fill_hline(fb, cx - 6, cx + 6, top + 25, fg);
    }
}

static void draw_bksp_icon(uint8_t *fb, int cx, int cy, bool inverted)
{
    const int half_h = 10;
    const int left_tip = cx - 15;
    const int body_l = cx - 6;
    const int body_r = cx + 14;
    const uint8_t outline = inverted ? SHADE_W : SHADE_K;
    const uint8_t fill = inverted ? SHADE_K : SHADE_W;
    const uint8_t xcol = inverted ? SHADE_W : SHADE_K;

    for (int dy = -half_h; dy <= half_h; ++dy) {
        int ady = dy < 0 ? -dy : dy;
        int xl = left_tip + (ady * (body_l - left_tip) + half_h / 2) / half_h;
        int xr = body_r - (ady >= half_h - 1 ? 1 : 0);
        int y = cy + dy;
        if (ady >= half_h - 1) {
            fill_hline(fb, xl, xr, y, outline);
        } else {
            fill_hline(fb, xl, xr, y, fill);
            fill_hline(fb, xl, xl + 2, y, outline);
            fill_hline(fb, xr - 1, xr, y, outline);
        }
    }
    int xcx = cx + 4;
    for (int d = -4; d <= 4; ++d) {
        fill_hline(fb, xcx + d - 1, xcx + d, cy + d, xcol);
        fill_hline(fb, xcx - d - 1, xcx - d, cy + d, xcol);
    }
}

static void draw_send_arrow(uint8_t *fb, int cx, int cy, uint8_t fg)
{
    for (int dy = -7; dy <= 7; ++dy) {
        fill_hline(fb, cx - 1, cx + 1, cy + dy, fg);
    }
    for (int d = 0; d <= 5; ++d) {
        fill_hline(fb, cx - d - 1, cx - d + 1, cy - 7 + d, fg);
        fill_hline(fb, cx + d - 1, cx + d + 1, cy - 7 + d, fg);
    }
}

/* Crisp high-contrast B/W keycaps (pure paper-white interior + 2px jet-black outline + solid
 * jet-black bottom lip; active Shift / Return / pressed keys invert to solid jet-black!). */
static void draw_keycap(uint8_t *fb, const kb_key_t *k, bool pressed, bool shift_on, bool caps_lock,
                        bool highlight_return)
{
    bool is_mod = (k->kind != KEY_CHAR && k->kind != KEY_SPACE);
    bool inverted = pressed ||
                    (k->kind == KEY_SHIFT && (shift_on || caps_lock)) ||
                    (k->kind == KEY_RETURN && highlight_return);
    uint8_t bg = inverted ? SHADE_K : SHADE_W;
    uint8_t fg = inverted ? SHADE_W : SHADE_K;

    /* Solid jet-black drop lip under each keycap (3px for modifiers, 2px for letters/space). */
    draw_round_rect(fb, k->x, k->y + (is_mod ? 3 : 2), k->w, k->h, KEY_R, SHADE_K);
    if (inverted) {
        draw_round_rect(fb, k->x, k->y, k->w, k->h, KEY_R, SHADE_K);
    } else {
        draw_round_rect_border(fb, k->x, k->y, k->w, k->h, KEY_R, 2, bg, SHADE_K);
    }

    int cx = k->x + k->w / 2;
    int cy = k->y + k->h / 2;
    if (k->kind == KEY_CHAR) {
        draw_centered_char(fb, &ios_x4_font_key, k->ch, cx, cy, fg, true, false);
    } else if (k->kind == KEY_SHIFT) {
        draw_shift_icon(fb, cx, cy, shift_on || caps_lock, caps_lock, fg);
    } else if (k->kind == KEY_BKSP) {
        draw_bksp_icon(fb, cx, cy, inverted);
    } else if (k->label) {
        draw_centered_label(fb, &ios_x4_font_mod, k->label, cx, cy, fg);
    }
}

/* Signature iPhone enlarged teardrop key-preview callout balloon: pure white fill + crisp 2px
 * jet-black border + 46px Medium SF Pro jet-black letter! */
static void draw_ios_popup(uint8_t *fb, const kb_key_t *k, char glyph, float scale)
{
    if (scale <= 0.05f) return;

    int extra_w = (int)lroundf(28.0f * scale);
    int head_w = k->w + extra_w;
    int head_h = (int)lroundf(66.0f * scale);
    if (head_h < 22) head_h = 22;
    int neck_h = (int)lroundf(14.0f * scale);
    if (neck_h < 4) neck_h = 4;

    int k_l = k->x;
    int k_r = k->x + k->w - 1;
    int k_bot = k->y + k->h - 1;

    int head_l = k->x + (k->w - head_w) / 2;
    if (head_l < 4) head_l = 4;
    if (head_l + head_w > FB_W - 4) head_l = FB_W - 4 - head_w;
    int head_r = head_l + head_w - 1;

    int head_top = k->y - head_h - neck_h + 6;
    if (head_top < 4) head_top = 4;
    int head_bot = head_top + head_h - 1;
    int head_r_corner = (scale > 0.65f) ? 13 : 8;

    const int total_top = head_top;
    const int total_bot = k_bot;

    /* 1) Crisp jet-black drop shadow (+2, +2) */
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
        fill_hline(fb, lx + 2, rx + 2, y + 2, SHADE_K);
    }

    /* 2) Pure white teardrop fill + crisp 2px continuous jet-black outline */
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
        if (y <= total_top + 1 || y >= total_bot - 1) {
            fill_hline(fb, lx, rx, y, SHADE_K);
        } else {
            fill_hline(fb, lx, rx, y, SHADE_W);
            int l_lo = (prev_lx >= 0 && prev_lx < lx) ? prev_lx : lx;
            int l_hi = (prev_lx >= 0 && prev_lx > lx) ? prev_lx : lx;
            int r_lo = (prev_rx >= 0 && prev_rx < rx) ? prev_rx : rx;
            int r_hi = (prev_rx >= 0 && prev_rx > rx) ? prev_rx : rx;
            fill_hline(fb, l_lo, l_hi + 1, y, SHADE_K);
            fill_hline(fb, r_lo - 1, r_hi, y, SHADE_K);
        }
        prev_lx = lx;
        prev_rx = rx;
    }

    const ios_x4_font_t *pf = (scale >= 0.55f) ? &ios_x4_font_pop : &ios_x4_font_key;
    int gcx = (head_l + head_r) / 2;
    int gcy = (head_top + head_bot) / 2 + 1;
    draw_centered_char(fb, pf, glyph, gcx, gcy, SHADE_K, false, true);
}

/* --- Alternating iMessage Chat Thread Renderer (Top Half y = 0..399) --- */

typedef struct {
    const char *start;
    int len;
    int px_w;
} wrap_line_t;

static int wrap_bubble_text(const ios_x4_font_t *font, const char *s, int max_w,
                            wrap_line_t *lines, int max_lines)
{
    int nlines = 0;
    const char *p = s;
    while (*p && nlines < max_lines) {
        while (*p == ' ') ++p;
        if (!*p) break;
        const char *line_start = p;
        const char *last_space = NULL;
        int w = 0;
        int last_space_w = 0;
        while (*p) {
            char c = *p;
            int adv = (c >= 32 && c <= 126) ? font->glyphs[(unsigned)(c - 32)].adv : 0;
            if (w + adv > max_w && p > line_start) break;
            w += adv;
            if (c == ' ') {
                last_space = p;
                last_space_w = w - adv;
            }
            ++p;
        }
        if (*p && last_space && last_space > line_start) {
            lines[nlines++] = (wrap_line_t){line_start, (int)(last_space - line_start), last_space_w};
            p = last_space + 1;
        } else {
            int len = (int)(p - line_start);
            while (len > 0 && line_start[len - 1] == ' ') --len;
            lines[nlines++] = (wrap_line_t){line_start, len, measure_text_n(font, line_start, len)};
        }
    }
    return nlines;
}

static void render_chat_top_half(uint8_t *top_fb, const x4_kb_state_t *st)
{
    memset(top_fb, 0, FB_BYTES);

    /* Minimal iOS iMessage top navigation bar (y = 0..52) */
    draw_centered_label(top_fb, &ios_x4_font_text, "iMessage", FB_W / 2, 26, SHADE_K);
    fill_hline(top_fb, 0, FB_W - 1, 52, SHADE_K);

    /* Layout bubbles bottom-up from y = 388 toward y = 58 so newest messages anchor above input! */
    const ios_x4_font_t *font = &ios_x4_font_title; /* 22px crisp SF Pro */
    const int line_h = 26;
    const int pad_x = 16;
    const int pad_y = 10;
    const int max_text_w = 320;
    const int gap_y = 10;
    int cur_bot = 388;

    for (int m = st->chat_count - 1; m >= 0 && cur_bot > 64; --m) {
        const chat_msg_t *msg = &st->chat[m];
        wrap_line_t lines[6];
        int nl = wrap_bubble_text(font, msg->text, max_text_w, lines, 6);
        if (nl == 0) continue;

        int content_w = 0;
        for (int i = 0; i < nl; ++i) {
            if (lines[i].px_w > content_w) content_w = lines[i].px_w;
        }
        int bw = content_w + pad_x * 2;
        if (bw < 56) bw = 56;
        int bh = nl * line_h + pad_y * 2 - 4;
        int by = cur_bot - bh;
        if (by < 58) break; /* older messages scroll cleanly off the top */

        int bx = msg->outgoing ? (FB_W - 16 - bw) : 16;
        int r = (bh < 44) ? (bh / 2) : 20;

        if (msg->outgoing) {
            draw_round_rect(top_fb, bx, by, bw, bh, r, SHADE_K);
        } else {
            draw_round_rect_border(top_fb, bx, by, bw, bh, r, 2, SHADE_W, SHADE_K);
        }
        uint8_t fg = msg->outgoing ? SHADE_W : SHADE_K;
        for (int i = 0; i < nl; ++i) {
            int baseline_y = by + pad_y + i * line_h - font->cap_top;
            draw_text_line_n(top_fb, font, lines[i].start, lines[i].len,
                             bx + pad_x, baseline_y, fg, bx + 4, bx + bw - 4);
        }
        cur_bot = by - gap_y;
    }

    /* Hairline bottom separator at y = 399 marking the 480x400 fast-refresh boundary */
    fill_hline(top_fb, 0, FB_W - 1, 399, SHADE_K);
}

/* --- Bottom-Half (480x400) Keyboard + QuickType Renderer --- */

static uint8_t *s_base_fb;
static bool s_base_valid;
static uint8_t s_base_page;
static bool s_base_upper;
static bool s_base_caps;
static bool s_base_has_text;

static size_t current_word_start(const x4_kb_state_t *st)
{
    size_t i = st->text_len;
    while (i > 0) {
        char c = st->text[i - 1];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '\'') {
            --i;
        } else {
            break;
        }
    }
    return i;
}

static void extract_prev_word(const x4_kb_state_t *st, size_t ws, char out[20])
{
    out[0] = '\0';
    size_t end = ws;
    while (end > 0 && st->text[end - 1] == ' ') --end;
    if (end == 0) return;
    size_t start = end;
    while (start > 0) {
        char c = st->text[start - 1];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '\'') {
            --start;
        } else {
            break;
        }
    }
    size_t len = end - start;
    if (len == 0) return;
    if (len > 18) len = 18;
    memcpy(out, st->text + start, len);
    out[len] = '\0';
}

static void build_base_bottom(uint8_t *base, uint8_t page, bool upper, bool caps_lock, bool has_text)
{
    /* Pure paper-white tray + crisp 2px jet-black borders = maximum e-ink readability! */
    memset(base, 0, FB_BYTES);
    fill_rect(base, 0, QT_Y0 - 2, FB_W, 2, SHADE_K);

    kb_key_t keys[36];
    unsigned nkeys = build_page_keys(page, upper, keys);
    for (unsigned i = 0; i < nkeys; ++i) {
        draw_keycap(base, &keys[i], false, upper, caps_lock, has_text);
    }
}

static void render_quicktype_bar(uint8_t *fb, const x4_kb_state_t *st)
{
    /* Crisp 2px jet-black dividers & bottom bar separator */
    fill_rect(fb, QT_SLOT_W, QT_Y0 + 5, 2, QT_H - 10, SHADE_K);
    fill_rect(fb, QT_SLOT_W * 2, QT_Y0 + 5, 2, QT_H - 10, SHADE_K);
    fill_rect(fb, 0, TRAY_Y0 - 2, FB_W, 2, SHADE_K);

    char slot0[28] = {0};
    char next0[24] = {0}, next1[24] = {0}, next2[24] = {0};
    const char *slot1 = "";
    const char *slot2 = "";
    bool highlight_center = false;

    if (st->ac.has_word && st->ac.raw[0]) {
        snprintf(slot0, sizeof(slot0), "\"%s\"", st->ac.raw);
        slot1 = st->ac.best[0] ? st->ac.best : st->ac.raw;
        slot2 = st->ac.alt;
        highlight_center = st->ac.auto_apply;
    } else {
        char prev[20];
        extract_prev_word(st, st->text_len, prev);
        ios_ac_predict_next(prev, next0, next1, next2);
        strncpy(slot0, next0, sizeof(slot0) - 1);
        slot1 = next1;
        slot2 = next2;
    }

    int cy = QT_Y0 + QT_H / 2;
    if (highlight_center) {
        /* Solid jet-black pill indicates Space/Return will auto-apply this correction! */
        draw_round_rect(fb, QT_SLOT_W + 6, QT_Y0 + 2, QT_SLOT_W - 10, QT_H - 6, 7, SHADE_K);
    }
    if (slot0[0]) {
        draw_centered_label_clipped(fb, &ios_x4_font_mod, slot0, QT_SLOT_W / 2, cy,
                                    SHADE_K, 4, QT_SLOT_W - 4);
    }
    if (slot1[0]) {
        draw_centered_label_clipped(fb, &ios_x4_font_mod, slot1, QT_SLOT_W + QT_SLOT_W / 2, cy,
                                    highlight_center ? SHADE_W : SHADE_K,
                                    QT_SLOT_W + 8, QT_SLOT_W * 2 - 6);
    }
    if (slot2[0]) {
        draw_centered_label_clipped(fb, &ios_x4_font_mod, slot2, QT_SLOT_W * 2 + QT_SLOT_W / 2, cy,
                                    SHADE_K, QT_SLOT_W * 2 + 4, FB_W - 4);
    }
}

static void render_bottom_frame(uint8_t *fb, const x4_kb_state_t *st, int64_t now_us)
{
    const bool upper = (st->page == 0) && (st->shift_held || st->shift_once || st->caps_lock);
    const bool has_text = (st->text_len > 0);

    if (!s_base_valid || s_base_page != st->page || s_base_upper != upper ||
        s_base_caps != st->caps_lock || s_base_has_text != has_text) {
        build_base_bottom(s_base_fb, st->page, upper, st->caps_lock, has_text);
        s_base_valid = true;
        s_base_page = st->page;
        s_base_upper = upper;
        s_base_caps = st->caps_lock;
        s_base_has_text = has_text;
    }
    memcpy(fb, s_base_fb, FB_BYTES);

    /* 1) Slim top status & control pills (ly = 0..22): pure white + crisp jet-black border */
    for (int i = 0; i < 3; ++i) {
        const tool_btn_t *b = &s_tool_btns[i];
        const char *lbl = b->label ? b->label : st->profile_label;
        draw_round_rect_border(fb, b->x, b->y, b->w, b->h, 5, 1, SHADE_W, SHADE_K);
        draw_centered_label(fb, &ios_x4_font_mod, lbl, b->x + b->w / 2, b->y + b->h / 2, SHADE_K);
    }
    char fps_buf[20];
    if (st->fps_tenths > 0) {
        snprintf(fps_buf, sizeof(fps_buf), "%u.%u FPS", st->fps_tenths / 10u, st->fps_tenths % 10u);
    } else {
        snprintf(fps_buf, sizeof(fps_buf), "-- FPS");
    }
    int fw = measure_text(&ios_x4_font_mod, fps_buf);
    int fbase = 12 - ios_x4_font_mod.cap_top / 2;
    draw_text_line(fb, &ios_x4_font_mod, fps_buf, FB_W - 14 - fw, fbase, SHADE_K, 240, FB_W - 8);

    /* 2) iMessage rounded composer input pill (ly = 25..73): crisp 2px jet-black border */
    draw_round_rect_border(fb, PILL_X, PILL_Y, PILL_W, PILL_H, PILL_R, 2, SHADE_W, SHADE_K);
    const int text_clip_l = PILL_X + 18;
    const int text_clip_r = SEND_CX - SEND_R - 10;
    const int text_baseline = PILL_Y + PILL_H / 2 - ios_x4_font_text.cap_top / 2;
    const int avail_w = text_clip_r - text_clip_l - 8;

    int64_t since_type = now_us - st->last_type_us;
    bool cursor_on = (since_type < CURSOR_SOLID_US) ||
                     (since_type < CURSOR_IDLE_STOP_US && (((now_us / CURSOR_BLINK_US) & 1) == 0));

    if (st->text_len == 0) {
        draw_text_line(fb, &ios_x4_font_text, "iMessage", text_clip_l, text_baseline,
                       SHADE_D, text_clip_l, text_clip_r);
        if (cursor_on) {
            fill_rect(fb, text_clip_l, PILL_Y + 9, 3, 30, SHADE_K);
        }
    } else {
        int tw = measure_text(&ios_x4_font_text, st->text);
        int start_x = (tw > avail_w) ? (text_clip_l + avail_w - tw) : text_clip_l;
        draw_text_line(fb, &ios_x4_font_text, st->text, start_x, text_baseline,
                       SHADE_K, text_clip_l, text_clip_r);
        if (cursor_on) {
            int cx = start_x + tw + 3;
            if (cx > text_clip_r - 4) cx = text_clip_r - 4;
            fill_rect(fb, cx, PILL_Y + 9, 3, 30, SHADE_K);
        }
    }
    if (has_text) {
        draw_circle(fb, SEND_CX, SEND_CY, SEND_R, SHADE_K);
        draw_send_arrow(fb, SEND_CX, SEND_CY, SHADE_W);
    } else {
        draw_circle(fb, SEND_CX, SEND_CY, SEND_R, SHADE_K);
        draw_circle(fb, SEND_CX, SEND_CY, SEND_R - 2, SHADE_W);
        draw_send_arrow(fb, SEND_CX, SEND_CY, SHADE_K);
    }

    /* 3) 3-slot iOS QuickType autocorrect / prediction bar (ly = 77..111) */
    render_quicktype_bar(fb, st);

    /* 4) Highlight any pressed modifier / space / return key (solid jet-black inverted!) */
    kb_key_t keys[36];
    unsigned nkeys = build_page_keys(st->page, upper, keys);
    for (unsigned i = 0; i < nkeys; ++i) {
        const kb_key_t *k = &keys[i];
        if (k->kind == KEY_CHAR) continue;
        bool pressed = st->mod_held[k->kind] || (now_us < st->mod_flash_until[k->kind]);
        if (pressed) {
            draw_keycap(fb, k, true, upper, st->caps_lock, has_text);
        }
    }

    /* 5) Floating iOS teardrop callout balloons */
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

/* --- Autocorrect, Chat Send & Forgiving iPhone Touch Engine --- */

static void refresh_autocorrect(x4_kb_state_t *st)
{
    size_t ws = current_word_start(st);
    int wlen = (int)(st->text_len - ws);
    if (wlen <= 0) {
        st->word_xy_len = 0;
    } else if (st->word_xy_len > wlen) {
        st->word_xy_len = wlen;
    }
    char prev[20];
    extract_prev_word(st, ws, prev);
    const int16_t *txp = (st->word_xy_len == wlen && wlen > 0 && wlen <= 15) ? st->word_tx : NULL;
    const int16_t *typ = txp ? st->word_ly : NULL;
    const uint8_t *hxp = txp ? st->word_has_xy : NULL;
    ios_ac_suggest_spatial(st->text + ws, wlen, txp, typ, hxp, prev, &st->ac);
    ios_ac_next_letter_bonus(st->text + ws, wlen, st->next_bonus);
}

static void replace_current_word(x4_kb_state_t *st, const char *replacement, char trailing,
                                 bool record_undo, int64_t now_us)
{
    size_t ws = current_word_start(st);
    size_t old_len = st->text_len - ws;
    size_t rep_len = strlen(replacement);
    size_t add_delim = trailing ? 1u : 0u;

    if (record_undo && old_len > 0 && old_len < sizeof(st->undo_raw)) {
        memcpy(st->undo_raw, st->text + ws, old_len);
        st->undo_raw[old_len] = '\0';
        st->undo_pos = ws;
        st->undo_new_len = rep_len + add_delim;
        st->undo_delim = trailing;
        st->undo_valid = true;
    } else {
        st->undo_valid = false;
    }

    if (ws + rep_len + add_delim >= TEXT_MAX) {
        st->text_len = 0;
        ws = 0;
    }
    memcpy(st->text + ws, replacement, rep_len);
    st->text_len = ws + rep_len;
    if (trailing) {
        st->text[st->text_len++] = trailing;
    }
    st->text[st->text_len] = '\0';
    st->word_xy_len = 0;
    st->text_gen++;
    st->last_type_us = now_us;
    refresh_autocorrect(st);
}

static void push_chat_message(x4_kb_state_t *st, const char *msg)
{
    /* Trim leading/trailing spaces */
    while (*msg == ' ') ++msg;
    size_t len = strlen(msg);
    while (len > 0 && msg[len - 1] == ' ') --len;
    if (len == 0) return;

    if (st->chat_count >= CHAT_MAX) {
        memmove(&st->chat[0], &st->chat[1], sizeof(chat_msg_t) * (CHAT_MAX - 1));
        st->chat_count = CHAT_MAX - 1;
    }
    chat_msg_t *slot = &st->chat[st->chat_count++];
    if (len >= CHAT_MSG_MAX) len = CHAT_MSG_MAX - 1;
    memcpy(slot->text, msg, len);
    slot->text[len] = '\0';
    slot->outgoing = st->next_outgoing;
    st->next_outgoing = !st->next_outgoing; /* Alternate right / left each message! */
    st->dirty_chat = true;
#ifndef HOST_PREVIEW
    ESP_LOGI("x4_kb", "X4_SENT|side=%s|msg=%s", slot->outgoing ? "R" : "L", slot->text);
#endif
}

static void send_current_message(x4_kb_state_t *st, int64_t now_us)
{
    if (st->text_len == 0) return;
    /* Auto-apply pending autocorrect on final word before sending (exact iPhone behavior). */
    if (st->ac.has_word && st->ac.auto_apply && st->ac.best[0]) {
        replace_current_word(st, st->ac.best, 0, false, now_us);
    }
    push_chat_message(st, st->text);
    st->text_len = 0;
    st->text[0] = '\0';
    st->text_gen++;
    st->undo_valid = false;
    st->shift_once = true; /* Auto-capitalize start of next message */
    st->last_type_us = now_us;
    refresh_autocorrect(st);
}

static bool is_word_boundary_punct(char ch)
{
    return ch == ' ' || ch == '.' || ch == ',' || ch == '!' || ch == '?' || ch == ';' || ch == ':';
}

static void append_char_at(x4_kb_state_t *st, char ch, int16_t tx, int16_t eff_ly,
                           bool has_xy, int64_t now_us)
{
    if (ch == '\b') {
        /* iOS undo-autocorrect on immediate backspace after corrected space! */
        if (st->undo_valid && st->text_len == st->undo_pos + st->undo_new_len) {
            size_t raw_len = strlen(st->undo_raw);
            memcpy(st->text + st->undo_pos, st->undo_raw, raw_len);
            st->text_len = st->undo_pos + raw_len;
            st->text[st->text_len] = '\0';
            st->undo_valid = false;
            st->word_xy_len = 0;
            st->text_gen++;
            st->last_type_us = now_us;
            refresh_autocorrect(st);
            return;
        }
        st->undo_valid = false;
        if (st->text_len > 0) {
            st->text[--st->text_len] = '\0';
            if (st->word_xy_len > 0) st->word_xy_len--;
            st->text_gen++;
        }
        if (st->text_len == 0) st->shift_once = true;
        st->last_type_us = now_us;
        refresh_autocorrect(st);
        return;
    }

    if (ch == '\r' || ch == '\n') {
        send_current_message(st, now_us);
        return;
    }

    if (is_word_boundary_punct(ch)) {
        /* Double-space -> ". " shortcut (classic iOS!) */
        if (ch == ' ' && st->text_len >= 2 && st->text[st->text_len - 1] == ' ' &&
            st->text[st->text_len - 2] != ' ' && st->text[st->text_len - 2] != '.') {
            st->text[st->text_len - 1] = '.';
            if (st->text_len < TEXT_MAX) {
                st->text[st->text_len++] = ' ';
                st->text[st->text_len] = '\0';
            }
            st->undo_valid = false;
            st->word_xy_len = 0;
            st->shift_once = true;
            st->text_gen++;
            st->last_type_us = now_us;
            refresh_autocorrect(st);
            return;
        }
        /* Auto-apply autocorrect if center suggestion is active! */
        if (st->ac.has_word && st->ac.auto_apply && st->ac.best[0]) {
            replace_current_word(st, st->ac.best, ch, true, now_us);
            if (ch == '.' || ch == '!' || ch == '?') st->shift_once = true;
            return;
        }
    }

    st->undo_valid = false;
    if (ch >= 32 && ch <= 126) {
        if (st->text_len >= TEXT_MAX) {
            memmove(st->text, st->text + 32, st->text_len - 32);
            st->text_len -= 32;
        }
        st->text[st->text_len++] = ch;
        st->text[st->text_len] = '\0';
        st->text_gen++;

        bool is_word_ch = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '\'';
        if (is_word_ch) {
            size_t ws = current_word_start(st);
            int wlen = (int)(st->text_len - ws);
            if (wlen == 1) {
                st->word_xy_len = 0;
            }
            if (wlen <= 15 && st->word_xy_len == wlen - 1) {
                st->word_tx[st->word_xy_len] = tx;
                st->word_ly[st->word_xy_len] = eff_ly;
                st->word_has_xy[st->word_xy_len] = has_xy ? 1u : 0u;
                st->word_xy_len++;
            } else {
                st->word_xy_len = 0;
            }
        } else {
            st->word_xy_len = 0;
        }

        if (ch == ' ' && st->text_len >= 2) {
            char prev = st->text[st->text_len - 2];
            if (prev == '.' || prev == '!' || prev == '?') st->shift_once = true;
        }
    }
    st->last_type_us = now_us;
    refresh_autocorrect(st);
}

static inline void append_char(x4_kb_state_t *st, char ch, int64_t now_us)
{
    append_char_at(st, ch, 0, 0, false, now_us);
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

/* Forgiving iPhone-style spatial hit-testing:
 * 1) Applies natural upward thumb-centroid bias (-5 px).
 * 2) Zero dead zones anywhere in the keyboard tray (gaps/edges smoothly pick nearest key).
 * 3) Dynamic iOS hitbox expansion: slightly favors letter keys that continue real dictionary words! */
static int hit_test_key(const kb_key_t *keys, unsigned nkeys, int x, int ly,
                        const uint8_t next_bonus[26], bool use_dynamic_bias)
{
    if (ly < TRAY_Y0 - 4) return -1;
    int eff_y = ly + TOUCH_Y_BIAS;
    if (eff_y < ROW0_Y) eff_y = ROW0_Y;

    int best = -1;
    int best_score = 100000000;

    for (unsigned i = 0; i < nkeys; ++i) {
        const kb_key_t *k = &keys[i];
        /* Distance from (x, eff_y) to key rectangle (0 if directly inside key!). */
        int rx = x < k->x ? (k->x - x) : (x >= k->x + k->w ? (x - (k->x + k->w - 1)) : 0);
        int ry = eff_y < k->y ? (k->y - eff_y) : (eff_y >= k->y + k->h ? (eff_y - (k->y + k->h - 1)) : 0);

        /* Also measure distance to key center for soft boundary arbitration on letter keys. */
        int cx = k->x + k->w / 2;
        int cy = k->y + k->h / 2;
        int dcx = x - cx;
        int dcy = eff_y - cy;

        /* Primary term: squared distance outside keycap (heavily favors keys you actually touched)
         * + small center tie-breaker (makes gaps split cleanly and lets dynamic bias arbitrate edges). */
        int score = (rx * rx + ry * ry * 2) * 16 + (dcx * dcx + dcy * dcy);

        /* Gentle dynamic hitbox expansion (~4px); full-word Bayesian spatial decoder handles holistic correction. */
        if (use_dynamic_bias && k->kind == KEY_CHAR && next_bonus) {
            char lo = (k->ch >= 'A' && k->ch <= 'Z') ? (char)(k->ch + 32) : k->ch;
            if (lo >= 'a' && lo <= 'z') {
                uint8_t b = next_bonus[lo - 'a'];
                score -= (int)b * 26;
            }
        }
        if (score < best_score) {
            best_score = score;
            best = (int)i;
        }
    }
    return best;
}

#ifndef HOST_PREVIEW

static const char *TAG = "x4_kb";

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

static void reset_chat_seed(x4_kb_state_t *st)
{
    st->chat_count = 0;
    st->next_outgoing = false;
    push_chat_message(st, "Tap below to type! Press send to chat.");
    /* next_outgoing is now true, so Eric's first sent message lands on the RIGHT! */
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
        if (st->text_len > 0) {
            st->text_len = 0;
            st->text[0] = '\0';
            st->text_gen++;
            st->undo_valid = false;
            st->shift_once = true;
            refresh_autocorrect(st);
        } else {
            /* Second tap of Clear resets chat history cleanly */
            reset_chat_seed(st);
        }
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
    case X4_KB_CTL_DUMP_STATE: {
        const char *last_msg = (st->chat_count > 0) ? st->chat[st->chat_count - 1].text : "";
        ESP_LOGI(TAG, "X4_STATE|text=%s|chat_n=%d|last=%s|drop=%lu",
                 st->text, st->chat_count, last_msg,
                 (unsigned long)gt911_touch_dropped_count());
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

    if (c == 0x0E) {
        st->shift_held = down;
        st->mod_held[KEY_SHIFT] = down;
        if (down) st->mod_flash_until[KEY_SHIFT] = now_us + MOD_FLASH_US;
        return;
    }
    if (c == 0x0F && down) {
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

static void handle_quicktype_tap(x4_kb_state_t *st, int slot_idx, int64_t now_us)
{
    char next0[24] = {0}, next1[24] = {0}, next2[24] = {0};
    const char *word = NULL;
    if (st->ac.has_word && st->ac.raw[0]) {
        if (slot_idx == 0) word = st->ac.raw;
        else if (slot_idx == 1) word = st->ac.best[0] ? st->ac.best : st->ac.raw;
        else if (slot_idx == 2) word = st->ac.alt[0] ? st->ac.alt : NULL;
    } else {
        char prev[20];
        extract_prev_word(st, st->text_len, prev);
        ios_ac_predict_next(prev, next0, next1, next2);
        if (slot_idx == 0) word = next0;
        else if (slot_idx == 1) word = next1;
        else if (slot_idx == 2) word = next2;
    }
    if (!word || !word[0]) return;
    replace_current_word(st, word, ' ', false, now_us);
    st->shift_once = false;
    if (st->page != 0) {
        st->page = 0;
        st->auto_page = false;
    }
}

static void commit_finger_slot(x4_kb_state_t *st, finger_slot_t *s, int64_t now_us)
{
    if (!s->active || s->committed || s->key_idx < 0) return;
    s->committed = true;

    if (s->kind == KEY_CHAR) {
        release_key_popup(st, s->page, (uint8_t)s->key_idx, now_us);
        int eff_ly = (int)s->down_y - BOT_Y0 + TOUCH_Y_BIAS;
        if (eff_ly < ROW0_Y) eff_ly = ROW0_Y;
        append_char_at(st, s->ch, s->down_x, (int16_t)eff_ly, s->page == 0, now_us);
        if (s->page == 0 && st->shift_once && !st->caps_lock) {
            st->shift_once = false;
        }
    } else if (s->kind == KEY_SPACE) {
        st->mod_held[KEY_SPACE] = false;
        append_char(st, ' ', now_us);
        if (st->page != 0 && st->auto_page) {
            st->page = 0;
            st->auto_page = false;
        }
    } else if (s->kind == KEY_RETURN) {
        st->mod_held[KEY_RETURN] = false;
        append_char(st, '\r', now_us);
    } else {
        st->mod_held[s->kind] = false;
    }
}

static void begin_touch_key(x4_kb_state_t *st, const kb_key_t *k, int key_idx, int64_t now_us)
{
    if (k->kind != KEY_PAGE_123) {
        st->abc_tap_streak = 0;
    }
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
        if (now_us - st->abc_last_tap_us <= 2500000LL) {
            st->abc_tap_streak++;
        } else {
            st->abc_tap_streak = 1;
        }
        st->abc_last_tap_us = now_us;
        if (st->abc_tap_streak >= 5) {
            st->abc_tap_streak = 0;
            st->page = 0;
            st->enter_watchface_demo = true;
        }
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

static finger_slot_t *find_finger_slot(x4_kb_state_t *st, uint8_t id)
{
    for (int i = 0; i < MAX_FINGERS; ++i) {
        if (st->fingers[i].active && st->fingers[i].id == id) return &st->fingers[i];
    }
    return NULL;
}

static finger_slot_t *alloc_finger_slot(x4_kb_state_t *st)
{
    for (int i = 0; i < MAX_FINGERS; ++i) {
        if (!st->fingers[i].active) return &st->fingers[i];
    }
    /* Fallback: evict slot 0 cleanly if >5 simultaneous touches somehow arrive */
    commit_finger_slot(st, &st->fingers[0], esp_timer_get_time());
    st->fingers[0].active = false;
    return &st->fingers[0];
}

static void handle_touch_frame(x4_kb_state_t *st, const gt911_frame_t *tf, int64_t now_us)
{
    static bool prev_home = false;
    if (tf->home_pressed && !prev_home) {
        st->dirty_clean = true;
    }
    prev_home = tf->home_pressed;

    /* 1) Process lifted fingers FIRST (any active slot whose ID is no longer present in tf->pts). */
    for (int i = 0; i < MAX_FINGERS; ++i) {
        finger_slot_t *s = &st->fingers[i];
        if (!s->active) continue;
        bool still_down = false;
        for (uint8_t j = 0; j < tf->count; ++j) {
            if (tf->pts[j].id == s->id) {
                still_down = true;
                break;
            }
        }
        if (!still_down) {
            if (!s->committed && s->key_idx >= 0) {
                commit_finger_slot(st, s, now_us);
            }
            if (s->kind == KEY_BKSP) {
                st->mod_held[KEY_BKSP] = false;
                st->bksp_next_us = 0;
            }
            s->active = false;
        }
    }

    /* 2) Process newly landed fingers (rollover-commits any older uncommitted finger first!). */
    for (uint8_t j = 0; j < tf->count; ++j) {
        const gt911_point_t *pt = &tf->pts[j];
        if (find_finger_slot(st, pt->id) != NULL) continue;

        /* Two-thumb rollover: commit any older uncommitted finger in chronological order
         * BEFORE hit-testing this new finger so autocorrect bonus & Shift state are up to date! */
        for (int i = 0; i < MAX_FINGERS; ++i) {
            if (st->fingers[i].active && !st->fingers[i].committed && st->fingers[i].key_idx >= 0) {
                commit_finger_slot(st, &st->fingers[i], now_us);
            }
        }

        finger_slot_t *s = alloc_finger_slot(st);
        memset(s, 0, sizeof(*s));
        s->active = true;
        s->id = pt->id;
        s->key_idx = -1;
        s->down_x = (int16_t)pt->x;
        s->down_y = (int16_t)pt->y;

        int tx = (int)pt->x;
        int ty = (int)pt->y;
        if (ty < BOT_Y0) {
            s->committed = true;
            continue;
        }
        int ly = ty - BOT_Y0;

        /* Top control pills ([Clean], [Clear], [Profile]) */
        if (ly < TOOLBAR_H) {
            s->committed = true;
            for (int b = 0; b < 3; ++b) {
                const tool_btn_t *btn = &s_tool_btns[b];
                if (tx >= btn->x - 6 && tx <= btn->x + btn->w + 6 && ly >= 0 && ly <= TOOLBAR_H + 2) {
                    handle_control(st, btn->ctl, now_us);
                    break;
                }
            }
            continue;
        }

        /* Circular Send button inside composer pill */
        if (ly < QT_Y0) {
            s->committed = true;
            int sdx = tx - SEND_CX;
            int sdy = ly - SEND_CY;
            if (sdx * sdx + sdy * sdy <= (SEND_R + 16) * (SEND_R + 16)) {
                send_current_message(st, now_us);
            }
            continue;
        }

        /* 3-slot iOS QuickType suggestion bar */
        if (ly >= QT_Y0 && ly < TRAY_Y0 - 2) {
            s->committed = true;
            int slot_idx = tx / QT_SLOT_W;
            if (slot_idx < 0) slot_idx = 0;
            if (slot_idx > 2) slot_idx = 2;
            handle_quicktype_tap(st, slot_idx, now_us);
            continue;
        }

        /* Forgiving key hit test with dynamic dictionary bias */
        bool upper = (st->page == 0) && (st->shift_held || st->shift_once || st->caps_lock);
        kb_key_t keys[36];
        unsigned nkeys = build_page_keys(st->page, upper, keys);
        int idx = hit_test_key(keys, nkeys, tx, ly, st->next_bonus, st->page == 0);
        if (idx >= 0) {
            s->page = st->page;
            s->key_idx = idx;
            s->kind = keys[idx].kind;
            s->ch = keys[idx].ch;
            begin_touch_key(st, &keys[idx], idx, now_us);
            /* Instant-action modifiers are committed immediately on DOWN. */
            if (s->kind == KEY_SHIFT || s->kind == KEY_BKSP ||
                s->kind == KEY_PAGE_123 || s->kind == KEY_PAGE_SYM) {
                s->committed = true;
            }
        } else {
            s->committed = true;
        }
    }

    /* 3) Process deliberate finger drags (>= 15 px movement) on still-uncommitted char fingers. */
    for (uint8_t j = 0; j < tf->count; ++j) {
        const gt911_point_t *pt = &tf->pts[j];
        finger_slot_t *s = find_finger_slot(st, pt->id);
        if (!s || s->committed || s->kind != KEY_CHAR || s->key_idx < 0 || s->page != st->page) continue;
        if (pt->y < BOT_Y0) continue;

        int dx = (int)pt->x - (int)s->down_x;
        int dy = (int)pt->y - (int)s->down_y;
        if (dx * dx + dy * dy < 15 * 15) continue; /* ignore tiny thumb-pad wobble on tap/lift */

        bool upper = (st->page == 0) && (st->shift_held || st->shift_once || st->caps_lock);
        kb_key_t keys[36];
        unsigned nkeys = build_page_keys(st->page, upper, keys);
        int idx = hit_test_key(keys, nkeys, (int)pt->x, (int)pt->y - BOT_Y0, NULL, false);
        if (idx >= 0 && idx != s->key_idx && keys[idx].kind == KEY_CHAR) {
            release_key_popup(st, s->page, (uint8_t)s->key_idx, now_us);
            s->key_idx = idx;
            s->ch = keys[idx].ch;
            s->down_x = (int16_t)pt->x;
            s->down_y = (int16_t)pt->y;
            spawn_popup(st, st->page, (uint8_t)idx, s->ch, true, now_us);
            st->last_type_us = now_us;
        }
    }
}

static bool diff_bottom_fb(const uint8_t *cur, const uint8_t *prev,
                           int *out_x0, int *out_ly0, int *out_x1, int *out_ly1)
{
    int x0 = FB_W, x1 = -1, y0 = FB_H, y1 = -1;
    const uint32_t *c32 = (const uint32_t *)cur;
    const uint32_t *p32 = (const uint32_t *)prev;
    const int words_per_row = FB_STRIDE / 4;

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
    uint8_t *top_fb      = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *prev_top_fb = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *cur_fb      = heap_caps_malloc(FB_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *prev_fb     = heap_caps_malloc(FB_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_base_fb            = heap_caps_malloc(FB_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!cur_fb)    cur_fb    = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!prev_fb)   prev_fb   = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_base_fb) s_base_fb = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!top_fb || !prev_top_fb || !cur_fb || !prev_fb || !s_base_fb) {
        ESP_LOGE(TAG, "Framebuffer alloc failed");
        return;
    }

    x4_kb_state_t st;
    memset(&st, 0, sizeof(st));
    st.shift_once = true;
    st.last_type_us = esp_timer_get_time();
    snprintf(st.profile_label, sizeof(st.profile_label), "%s",
             uc8279_fast_profile_name(uc8279_fast_get_profile()));
    reset_chat_seed(&st);
    st.dirty_chat = false;
    refresh_autocorrect(&st);

    render_chat_top_half(top_fb, &st);
    memcpy(prev_top_fb, top_fb, FB_BYTES);
    render_bottom_frame(cur_fb, &st, st.last_type_us);
    memcpy(prev_fb, cur_fb, FB_BYTES);

    ESP_LOGI(TAG, "X4_KB_START,bottom_window,480x400,y0,%d,dict_words,%u", BOT_Y0, (unsigned)sizeof(ios_dict_tier));
    (void)uc8279_fast_full_clean(top_fb, cur_fb);

    int64_t last_activity_us = esp_timer_get_time();
    int64_t last_fps_log_us = last_activity_us;
    int64_t last_fps_ui_us = 0;
    uint32_t ema_scan_us = 0;
    uint32_t scan_count = 0;
    uint16_t live_fps_tenths = 0;
    bool ui_dirty_from_input = true;

    for (;;) {
        int64_t now_us = esp_timer_get_time();

        /* 1) Drain ALL queued GT911 touchscreen frames captured by Core-1 reader (or USB inject) */
        gt911_frame_t tf;
        while (gt911_touch_pop(&tf)) {
            int64_t ev_ts = tf.ts_us ? tf.ts_us : now_us;
            handle_touch_frame(&st, &tf, ev_ts);
            last_activity_us = now_us;
            ui_dirty_from_input = true;
        }

        /* 2) Backspace hold auto-repeat */
        if (st.mod_held[KEY_BKSP] && st.bksp_next_us > 0 && now_us >= st.bksp_next_us) {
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

        /* 3b) 5x ABC/123 tap triggers full-screen 3-watchface high-FPS demo mode! */
        if (st.enter_watchface_demo) {
            st.enter_watchface_demo = false;
            st.abc_tap_streak = 0;
            for (int i = 0; i < MAX_FINGERS; ++i) st.fingers[i].active = false;
            for (int i = 0; i < MAX_POPUPS; ++i) st.popups[i].active = false;
            x4_watchfaces_run_demo();
            /* Drain any serial/button events queued while in demo mode */
            while (pop_event(&ev)) {}
            st.dirty_clean = true;
            last_activity_us = esp_timer_get_time();
        }

        /* 4) Explicit full clean refresh if requested */
        if (st.dirty_clean) {
            st.dirty_clean = false;
            st.dirty_chat = false;
            expire_popups(&st, now_us);
            render_chat_top_half(top_fb, &st);
            memcpy(prev_top_fb, top_fb, FB_BYTES);
            render_bottom_frame(cur_fb, &st, now_us);
            memcpy(prev_fb, cur_fb, FB_BYTES);
            (void)uc8279_fast_full_clean(top_fb, cur_fb);
            last_activity_us = esp_timer_get_time();
            continue;
        }

        /* 5) Update top chat thread ONLY when a message was sent or chat was cleared! */
        if (st.dirty_chat) {
            st.dirty_chat = false;
            render_chat_top_half(top_fb, &st);
            (void)uc8279_fast_update_top_chat(prev_top_fb, top_fb);
            memcpy(prev_top_fb, top_fb, FB_BYTES);
            last_activity_us = esp_timer_get_time();
        }

        /* 6) Render bottom-half 480x400 frame */
        expire_popups(&st, now_us);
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

        /* 7) Drive one fast partial scan strictly within the bottom 480x400 region */
        if (uc8279_fast_has_work()) {
            uc8279_scan_stats_t stats;
            esp_err_t err = uc8279_fast_step(&stats);
            if (err == ESP_OK && stats.scanned && stats.total_us > 0) {
                scan_count++;
                if (ui_dirty_from_input || stats.active_pixels > 400) {
                    if (ema_scan_us == 0) ema_scan_us = stats.total_us;
                    else ema_scan_us = (ema_scan_us * 3u + stats.total_us) / 4u;
                    uint32_t fps10 = 10000000u / ema_scan_us;
                    if (fps10 > 999) fps10 = 999;
                    live_fps_tenths = (uint16_t)fps10;
                }
                last_activity_us = esp_timer_get_time();

                if (scan_count <= 8 || (last_activity_us - last_fps_log_us) >= 600000LL) {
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
            if (!has_active_animations(&st, now_us) && (now_us - last_activity_us) > IDLE_POWER_OFF_US) {
                (void)uc8279_fast_power_off();
            }
            vTaskDelay(pdMS_TO_TICKS(8));
        }
    }
}

#else /* HOST_PREVIEW */

int main(int argc, char **argv)
{
    const char *out_path = (argc > 1) ? argv[1] : "/tmp/x4pro_preview_v2.pgm";
    uint8_t *top_fb = calloc(1, FB_BYTES);
    uint8_t *bot_fb = calloc(1, FB_BYTES);
    s_base_fb = calloc(1, FB_BYTES);

    x4_kb_state_t st;
    memset(&st, 0, sizeof(st));
    st.next_outgoing = false;
    push_chat_message(&st, "Tap below to type! Press send to chat.");
    push_chat_message(&st, "Hey! Typing on e-ink feels way smoother now");
    push_chat_message(&st, "And the chat alternates sides automatically!");
    push_chat_message(&st, "Autocorrect works too");

    snprintf(st.text, sizeof(st.text), "I can see gkw");
    st.text_len = strlen(st.text);
    refresh_autocorrect(&st);
    st.fps_tenths = 148;
    snprintf(st.profile_label, sizeof(st.profile_label), "BLACK");
    st.last_type_us = 1000000;
    spawn_popup(&st, 0, 14, 'g', true, 1000000);

    render_chat_top_half(top_fb, &st);
    render_bottom_frame(bot_fb, &st, 1200000);

    FILE *f = fopen(out_path, "wb");
    if (!f) return 1;
    fprintf(f, "P5\n%d %d\n255\n", FB_W, SCREEN_H);
    static const uint8_t lut[4] = {248, 214, 142, 18};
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
