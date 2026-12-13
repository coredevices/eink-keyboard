#pragma once

/* Full-screen 480x800 high-FPS Pebble watchface demos for Xteink X4 Pro (UC8279 0x68):
 *   0) Vortex                    (inspired by ygalanter/vortex)
 *   1) Waterfall                 (inspired by kjubybot/pebble-waterfall)
 *   2) Drifting Versatile Digits (inspired by Jceggbert5/pebble-drifting-versatile-digits)
 *
 * Renders directly into UC8279 native controller scan order (480 gates x 100 bytes = 48,000 B):
 *   gate cy = 479 - x (0..479), col byte cb = y >> 3 (0..99), bit = 0x80 >> (y & 7)
 *   bit value: 1 = white, 0 = black. */

#include "ios_font_x4pro.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef HOST_PREVIEW
#include "gt911_touch.h"
#include "uc8279_fast.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

#define WF_W      480
#define WF_H      800
#define WF_ROW_B  (WF_H / 8)        /* 100 bytes per vertical gate */
#define WF_BYTES  (WF_W * WF_ROW_B) /* 48,000 bytes */

static inline void wf_set_px(uint8_t *fb, int x, int y, bool white)
{
    if ((unsigned)x >= WF_W || (unsigned)y >= WF_H) return;
    int cy = (WF_W - 1) - x;
    uint8_t *b = &fb[cy * WF_ROW_B + (y >> 3)];
    uint8_t mask = (uint8_t)(0x80u >> (y & 7));
    if (white) *b |= mask;
    else       *b &= (uint8_t)~mask;
}

/* Fast byte-aligned vertical span fill along y0..y1 at column x (native controller byte axis!). */
static void wf_fill_vline(uint8_t *fb, int x, int y0, int y1, bool white)
{
    if ((unsigned)x >= WF_W) return;
    if (y0 < 0) y0 = 0;
    if (y1 >= WF_H) y1 = WF_H - 1;
    if (y0 > y1) return;

    uint8_t *col = fb + ((WF_W - 1) - x) * WF_ROW_B;
    int b0 = y0 >> 3;
    int b1 = y1 >> 3;
    uint8_t m0 = (uint8_t)(0xFFu >> (y0 & 7));
    uint8_t m1 = (uint8_t)(0xFFu << (7 - (y1 & 7)));

    if (b0 == b1) {
        uint8_t m = m0 & m1;
        if (white) col[b0] |= m;
        else       col[b0] &= (uint8_t)~m;
        return;
    }
    if (white) col[b0] |= m0;
    else       col[b0] &= (uint8_t)~m0;

    if (b1 > b0 + 1) {
        memset(col + b0 + 1, white ? 0xFF : 0x00, (size_t)(b1 - b0 - 1));
    }
    if (white) col[b1] |= m1;
    else       col[b1] &= (uint8_t)~m1;
}

static void wf_fill_rect(uint8_t *fb, int x, int y, int w, int h, bool white)
{
    int x0 = x < 0 ? 0 : x;
    int x1 = x + w - 1;
    if (x1 >= WF_W) x1 = WF_W - 1;
    int y0 = y, y1 = y + h - 1;
    for (int cx = x0; cx <= x1; ++cx) {
        wf_fill_vline(fb, cx, y0, y1, white);
    }
}

static void wf_fill_circle(uint8_t *fb, int cx, int cy, int r, bool white)
{
    if (r <= 0) return;
    int r2 = r * r;
    for (int dx = -r; dx <= r; ++dx) {
        int rem = r2 - dx * dx;
        if (rem < 0) continue;
        int dy = (int)sqrtf((float)rem + 0.25f);
        wf_fill_vline(fb, cx + dx, cy - dy, cy + dy, white);
    }
}

static void wf_fill_ellipse(uint8_t *fb, int cx, int cy, int rx, int ry, bool white)
{
    if (rx <= 0 || ry <= 0) return;
    float inv_rx2 = 1.0f / ((float)rx * (float)rx);
    for (int dx = -rx; dx <= rx; ++dx) {
        float t = 1.0f - (float)(dx * dx) * inv_rx2;
        if (t < 0.0f) continue;
        int dy = (int)(sqrtf(t) * (float)ry + 0.35f);
        wf_fill_vline(fb, cx + dx, cy - dy, cy + dy, white);
    }
}

static int wf_measure_text(const ios_x4_font_t *font, const char *s, int scale)
{
    int w = 0;
    for (; *s; ++s) {
        if (*s < 32 || *s > 126) continue;
        w += font->glyphs[(unsigned)(*s - 32)].adv * scale;
    }
    return w;
}

static void wf_draw_text(uint8_t *fb, const ios_x4_font_t *font, const char *s,
                         int x, int baseline_y, int scale, bool white)
{
    int pen = x;
    for (; *s; ++s) {
        if (*s < 32 || *s > 126) continue;
        const ios_x4_glyph_t *g = &font->glyphs[(unsigned)(*s - 32)];
        if (g->w && g->h) {
            unsigned row_bytes = (g->w + 3u) / 4u;
            const uint8_t *data = font->data + g->offset;
            int gx0 = pen + g->xoff * scale;
            int gy0 = baseline_y + g->yoff * scale;
            for (unsigned ry = 0; ry < g->h; ++ry) {
                const uint8_t *row = data + ry * row_bytes;
                for (unsigned rx = 0; rx < g->w; ++rx) {
                    unsigned a = (row[rx >> 2] >> ((rx & 3u) * 2u)) & 3u;
                    if (a < 2u) continue;
                    int px = gx0 + (int)rx * scale;
                    int py = gy0 + (int)ry * scale;
                    if (scale == 1) {
                        wf_set_px(fb, px, py, white);
                    } else {
                        for (int sx = 0; sx < scale; ++sx) {
                            wf_fill_vline(fb, px + sx, py, py + scale - 1, white);
                        }
                    }
                }
            }
        }
        pen += g->adv * scale;
    }
}

/* Crisp top-right FPS HUD drawn across all 3 watchfaces (x=340..472, y=14..42). */
static void wf_draw_fps_hud(uint8_t *fb, uint16_t fps_tenths)
{
    char buf[16];
    if (fps_tenths > 0) {
        snprintf(buf, sizeof(buf), "%u.%u FPS", fps_tenths / 10u, fps_tenths % 10u);
    } else {
        snprintf(buf, sizeof(buf), "-- FPS");
    }
    wf_fill_rect(fb, 340, 14, 132, 28, false);
    int w = wf_measure_text(&ios_x4_font_mod, buf, 1);
    int tx = 468 - w;
    if (tx < 344) tx = 344;
    int base = 28 - ios_x4_font_mod.cap_top / 2;
    wf_draw_text(fb, &ios_x4_font_mod, buf, tx, base, 1, true);
}

/* =========================================================================
 * Watchface 0: VORTEX (inspired by ygalanter/vortex)
 * Continuous swirling white spiral vortex into glowing orbital ring with
 * 3 orbiting time spheres (hollow hour, hollow minute, smooth gliding second)
 * and centered digital time.
 * ========================================================================= */
static void wf_render_vortex(uint8_t *fb, int64_t elapsed_us, uint16_t fps_tenths)
{
    memset(fb, 0x00, WF_BYTES);

    const float t = (float)elapsed_us * 1e-6f;
    const int cx = WF_W / 2;
    const int cy = WF_H / 2 + 12;
    const float ring_r = 168.0f;

    /* 1) Swirling 2-arm vortex spiral breathing smoothly into the orbital ring (4.4s cycle) */
    float cyc = fmodf(t, 4.4f) / 4.4f; /* 0..1 */
    float swirl = 0.5f - 0.5f * cosf(cyc * 6.2831853f); /* 0..1..0 */
    float rot = t * 1.55f;

    /* Thick bold luminous vortex spiral ribbons so moving ink accumulates full bright white! */
    for (int arm = 0; arm < 2; ++arm) {
        float arm_off = (float)arm * 3.14159265f;
        const int steps = 88;
        for (int i = 0; i < steps; ++i) {
            float u = (float)i / (float)(steps - 1);
            float r = (36.0f + (ring_r - 36.0f) * (0.32f + 0.68f * swirl)) * u;
            if (u > 0.78f) {
                float blend = (u - 0.78f) / 0.22f;
                r = r * (1.0f - blend) + ring_r * blend;
            }
            float ang = rot + arm_off + u * (9.5f - 3.0f * swirl);
            int px = cx + (int)lroundf(cosf(ang) * r);
            int py = cy + (int)lroundf(sinf(ang) * r);
            int rad = (arm == 0) ? (int)(6 + u * 7.0f) : (int)(5 + u * 5.0f);
            wf_fill_circle(fb, px, py, rad, true);
        }
    }

    /* Clean smooth outer orbital ring (thickness 6px) */
    for (int i = 0; i < 360; ++i) {
        float ang = (float)i * (6.2831853f / 360.0f);
        int px = cx + (int)lroundf(cosf(ang) * ring_r);
        int py = cy + (int)lroundf(sinf(ang) * ring_r);
        wf_fill_circle(fb, px, py, 3, true);
    }

    /* 2) Simulated live clock starting at 10:09:00 */
    int total_s = 10 * 3600 + 9 * 60 + (int)(elapsed_us / 1000000LL);
    int hr = (total_s / 3600) % 24;
    int mn = (total_s / 60) % 60;
    float sec_f = fmodf(t, 60.0f);

    /* Center black shield so digital time stays crystal-clear over inner vortex */
    wf_fill_circle(fb, cx, cy, 114, false);

    /* 3) Authentic Vortex time spheres on the orbital ring (0 rad = 12 o'clock) */
    float hr_ang = ((float)(hr % 12) + (float)mn / 60.0f) * (6.2831853f / 12.0f) - 1.5707963f;
    float mn_ang = ((float)mn + sec_f / 60.0f) * (6.2831853f / 60.0f) - 1.5707963f;
    float sc_ang = sec_f * (6.2831853f / 60.0f) - 1.5707963f;

    /* Hour sphere: large thick white ring */
    int hx = cx + (int)lroundf(cosf(hr_ang) * ring_r);
    int hy = cy + (int)lroundf(sinf(hr_ang) * ring_r);
    wf_fill_circle(fb, hx, hy, 28, true);
    wf_fill_circle(fb, hx, hy, 10, false);

    /* Minute sphere: medium thin white ring */
    int mx = cx + (int)lroundf(cosf(mn_ang) * ring_r);
    int my = cy + (int)lroundf(sinf(mn_ang) * ring_r);
    wf_fill_circle(fb, mx, my, 21, true);
    wf_fill_circle(fb, mx, my, 12, false);

    /* Second sphere: smooth gliding solid white dot */
    int sx = cx + (int)lroundf(cosf(sc_ang) * ring_r);
    int sy = cy + (int)lroundf(sinf(sc_ang) * ring_r);
    wf_fill_circle(fb, sx, sy, 11, true);

    /* 4) Centered bold digital time + date */
    char tbuf[8];
    snprintf(tbuf, sizeof(tbuf), "%02d:%02d", hr, mn);
    int tw = wf_measure_text(&ios_x4_font_key, tbuf, 2);
    wf_draw_text(fb, &ios_x4_font_key, tbuf, cx - tw / 2, cy + 8, 2, true);

    const char *dbuf = "SAT DEC 12";
    int dw = wf_measure_text(&ios_x4_font_mod, dbuf, 1);
    wf_draw_text(fb, &ios_x4_font_mod, dbuf, cx - dw / 2, cy + 52, 1, true);

    wf_draw_fps_hud(fb, fps_tenths);
}

/* =========================================================================
 * Watchface 1: WATERFALL (inspired by kjubybot/pebble-waterfall)
 * 8 giant 3x5 blocky pixel digits (HHMM top, MMSS bottom) filling all 480x800,
 * with randomized per-column 2-front waterfall clear + pour cascades!
 * ========================================================================= */
#define WF_FALL_COLS 120 /* 4px-wide columns across 480px width */

typedef struct {
    bool inited;
    int cycle_idx;
    bool old_grid[12][10];
    bool new_grid[12][10];
    uint16_t clear_speed[WF_FALL_COLS];
    uint16_t new_speed[WF_FALL_COLS];
    uint32_t rng;
} wf_waterfall_t;

static inline uint32_t wf_xorshift(uint32_t *s)
{
    uint32_t x = *s ? *s : 0x12345678u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void wf_waterfall_fill_grid(int tick, bool grid[12][10])
{
    static const uint16_t k_digits[10] = {
        0b111101101101111, /* 0 */
        0b011001001001001, /* 1 */
        0b111001111100111, /* 2 */
        0b111001111001111, /* 3 */
        0b101101111001001, /* 4 */
        0b111100111001111, /* 5 */
        0b111100111101111, /* 6 */
        0b111101001001001, /* 7 */
        0b111101111101111, /* 8 */
        0b111101111001111, /* 9 */
    };
    int total_s = 10 * 3600 + 9 * 60 + tick * 7; /* advance digits visibly every cascade */
    int hr = (total_s / 3600) % 24;
    int mn = (total_s / 60) % 60;
    int sc = total_s % 60;
    uint8_t d[8] = {
        (uint8_t)(hr / 10), (uint8_t)(hr % 10), (uint8_t)(mn / 10), (uint8_t)(mn % 10),
        (uint8_t)(mn / 10), (uint8_t)(mn % 10), (uint8_t)(sc / 10), (uint8_t)(sc % 10),
    };
    for (int gc = 0; gc < 12; ++gc) {
        for (int gr = 0; gr < 10; ++gr) {
            int slot = (gr / 5) * 4 + (gc / 3);
            int dc = gc % 3;
            int dr = gr % 5;
            grid[gc][gr] = ((k_digits[d[slot]] >> (14 - dr * 3 - dc)) & 1u) != 0;
        }
    }
}

static void wf_render_waterfall(uint8_t *fb, wf_waterfall_t *ws, int64_t elapsed_us, uint16_t fps_tenths)
{
    const int64_t cycle_us = 2950000LL; /* 2.7s cascade + 0.25s crisp hold */
    int cyc = (int)(elapsed_us / cycle_us);
    if (!ws->inited || cyc != ws->cycle_idx) {
        if (!ws->inited) {
            ws->rng = 0xCAFEBABEu;
            memset(ws->old_grid, 0, sizeof(ws->old_grid));
            wf_waterfall_fill_grid(0, ws->new_grid);
            ws->inited = true;
        } else {
            memcpy(ws->old_grid, ws->new_grid, sizeof(ws->old_grid));
            wf_waterfall_fill_grid(cyc, ws->new_grid);
        }
        ws->cycle_idx = cyc;
        for (int c = 0; c < WF_FALL_COLS; ++c) {
            ws->clear_speed[c] = (uint16_t)(256u + (wf_xorshift(&ws->rng) & 0xFFu));
            ws->new_speed[c]   = (uint16_t)(256u + (wf_xorshift(&ws->rng) & 0xFFu));
        }
    }

    /* EaseInOut progress over 2.7s active cascade window */
    float u = (float)(elapsed_us % cycle_us) / 2700000.0f;
    if (u > 1.0f) u = 1.0f;
    float p = u * u * (3.0f - 2.0f * u); /* smoothstep EaseInOut */

    float clear_p = p * 2.0f;
    if (clear_p > 1.0f) clear_p = 1.0f;
    float new_p = (cyc == 0) ? p : ((p * 4.0f - 1.0f) / 3.0f);
    if (new_p < 0.0f) new_p = 0.0f;
    if (new_p > 1.0f) new_p = 1.0f;

    uint32_t clear_base = (uint32_t)(clear_p * 256.0f);
    uint32_t new_base   = (uint32_t)(new_p * 256.0f);

    /* Render 120 columns x 4px wide directly via byte-aligned vertical spans! */
    for (int col = 0; col < WF_FALL_COLS; ++col) {
        int cfy = (int)((clear_base * ws->clear_speed[col] * WF_H) >> 16);
        int nfy = (int)((new_base * ws->new_speed[col] * WF_H) >> 16);
        if (cfy > WF_H) cfy = WF_H;
        if (nfy > cfy)  nfy = cfy;

        int x0 = col * 4;
        int gc = x0 / 40; /* 0..11 */
        bool is_grid_line = ((x0 % 40) == 0);
        bool is_digit_gap = ((x0 % 120) == 0 && x0 > 0); /* wider black gutter between digits */

        for (int dx = 0; dx < 4; ++dx) {
            int x = x0 + dx;
            if ((is_digit_gap && dx < 4) || (is_grid_line && dx < 2)) {
                wf_fill_vline(fb, x, 0, WF_H - 1, false);
                continue;
            }
            /* Paint each of the 10 grid rows (80px tall each) according to waterfall fronts */
            for (int gr = 0; gr < 10; ++gr) {
                int ry0 = gr * 80;
                int ry1 = ry0 + 79;
                /* Middle horizontal divider between top HHMM and bottom MMSS */
                if (gr == 4) ry1 = 395;
                if (gr == 5) {
                    wf_fill_vline(fb, x, 396, 403, false);
                    ry0 = 404;
                }
                bool new_on = ws->new_grid[gc][gr];
                bool old_on = ws->old_grid[gc][gr];

                /* Segment 1: [ry0 .. min(ry1, nfy-1)] -> new_grid */
                int s1 = (nfy - 1 < ry1) ? (nfy - 1) : ry1;
                if (s1 >= ry0) wf_fill_vline(fb, x, ry0, s1, new_on);

                /* Segment 2: [max(ry0, nfy) .. min(ry1, cfy-1)] -> black waterfall gap */
                int g0 = (nfy > ry0) ? nfy : ry0;
                int g1 = (cfy - 1 < ry1) ? (cfy - 1) : ry1;
                if (g1 >= g0) wf_fill_vline(fb, x, g0, g1, false);

                /* Segment 3: [max(ry0, cfy) .. ry1] -> old_grid */
                int o0 = (cfy > ry0) ? cfy : ry0;
                if (ry1 >= o0) wf_fill_vline(fb, x, o0, ry1, old_on);
            }
        }
    }

    wf_draw_fps_hud(fb, fps_tenths);
}

/* =========================================================================
 * Watchface 2: DRIFTING VERSATILE DIGITS (inspired by Jceggbert5)
 * Bouncing late-night DVD screensaver clock: bold HH:MM perched on an
 * elliptical disc with cycling versatile pill (seconds / date / battery),
 * applying 4x4 Bayer ordered dither cycling on every wall bounce!
 * ========================================================================= */
#define DVD_LOGO_W 220
#define DVD_LOGO_H 104
#define DVD_DISC_H 32
#define DVD_TOP_Y  64 /* stay strictly below band 0 (y=0..63) HUD! */

typedef struct {
    bool inited;
    float x, y;
    float vx, vy;
    int bounces;
    int64_t last_us;
} wf_dvd_t;

static void wf_render_dvd(uint8_t *fb, wf_dvd_t *ds, int64_t elapsed_us, uint16_t fps_tenths)
{
    static const uint8_t bayer4[16] = {
         0,  8,  2, 10,
        12,  4, 14,  6,
         3, 11,  1,  9,
        15,  7, 13,  5,
    };
    static const uint8_t dither_levels[5] = {16, 13, 15, 11, 16};

    if (!ds->inited) {
        ds->x = 120.0f;
        ds->y = 260.0f;
        /* Smooth authentic DVD drift (~2.2 px/frame at 30+ FPS -> bold bright strokes + short clean tail!) */
        ds->vx = 68.0f;
        ds->vy = 56.0f;
        ds->bounces = 0;
        ds->last_us = elapsed_us;
        ds->inited = true;
    }

    float dt = (float)(elapsed_us - ds->last_us) * 1e-6f;
    if (dt < 0.0f) dt = 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    ds->last_us = elapsed_us;

    ds->x += ds->vx * dt;
    ds->y += ds->vy * dt;

    const float max_x = (float)(WF_W - DVD_LOGO_W);
    const float min_y = (float)DVD_TOP_Y;
    const float max_y = (float)(WF_H - DVD_LOGO_H);

    if (ds->x <= 0.0f) {
        ds->x = 0.0f;
        ds->vx = fabsf(ds->vx);
        ds->bounces++;
    } else if (ds->x >= max_x) {
        ds->x = max_x;
        ds->vx = -fabsf(ds->vx);
        ds->bounces++;
    }
    if (ds->y <= min_y) {
        ds->y = min_y;
        ds->vy = fabsf(ds->vy);
        ds->bounces++;
    } else if (ds->y >= max_y) {
        ds->y = max_y;
        ds->vy = -fabsf(ds->vy);
        ds->bounces++;
    }

    memset(fb, 0x00, WF_BYTES);

    int lx = (int)lroundf(ds->x);
    int ly = (int)lroundf(ds->y);

    int total_s = 10 * 3600 + 9 * 60 + (int)(elapsed_us / 1000000LL);
    int hr = (total_s / 3600) % 24;
    int mn = (total_s / 60) % 60;
    int sc = total_s % 60;

    /* 1) Giant bold thickened HH:MM perched directly above the elliptical disc */
    char tbuf[8];
    snprintf(tbuf, sizeof(tbuf), "%02d:%02d", hr, mn);
    int tw = wf_measure_text(&ios_x4_font_key, tbuf, 2);
    int tx = lx + (DVD_LOGO_W - tw) / 2;
    int tbase = ly + 62;
    wf_draw_text(fb, &ios_x4_font_key, tbuf, tx, tbase, 2, true);
    wf_draw_text(fb, &ios_x4_font_key, tbuf, tx + 2, tbase, 2, true);
    wf_draw_text(fb, &ios_x4_font_key, tbuf, tx, tbase + 2, 2, true);

    /* 2) Full-width elliptical DVD disc right below the digits */
    int disc_cx = lx + DVD_LOGO_W / 2;
    int disc_cy = ly + DVD_LOGO_H - DVD_DISC_H / 2;
    wf_fill_ellipse(fb, disc_cx, disc_cy, DVD_LOGO_W / 2, DVD_DISC_H / 2, true);

    /* 3) Apply authentic B&W 4x4 Bayer ordered dither cycling on every wall bounce! */
    uint8_t thresh = dither_levels[ds->bounces % 5];
    if (thresh < 16) {
        for (int x = lx; x < lx + DVD_LOGO_W; ++x) {
            int bx = x & 3;
            for (int y = ly; y < ly + DVD_LOGO_H; ++y) {
                if (bayer4[((y & 3) << 2) | bx] >= thresh) {
                    wf_set_px(fb, x, y, false);
                }
            }
        }
    }

    /* 4) Solid readable versatile center pill inside the disc (cycles SS / date / battery every 3s) */
    char pbuf[12];
    int mode = (int)((elapsed_us / 3000000LL) % 3);
    if (mode == 0) snprintf(pbuf, sizeof(pbuf), "%02d", sc);
    else if (mode == 1) snprintf(pbuf, sizeof(pbuf), "DEC 12");
    else snprintf(pbuf, sizeof(pbuf), "94%%");

    int pw = wf_measure_text(&ios_x4_font_mod, pbuf, 1);
    int pill_rx = pw / 2 + 16;
    if (pill_rx < 32) pill_rx = 32;
    wf_fill_ellipse(fb, disc_cx, disc_cy, pill_rx, DVD_DISC_H / 2 - 2, true);
    int pbase = disc_cy - ios_x4_font_mod.cap_top / 2;
    wf_draw_text(fb, &ios_x4_font_mod, pbuf, disc_cx - pw / 2, pbase, 1, false);

    wf_draw_fps_hud(fb, fps_tenths);
}

#ifndef HOST_PREVIEW

/* Runs full-screen 3-watchface high-FPS demo loop:
 *   Vortex -> (tap) -> Waterfall -> (tap) -> Drifting Versatile Digits -> (tap) -> return to keyboard!
 * Returns cleanly when done (caller triggers uc8279_fast_full_clean to restore keyboard). */
static void x4_watchfaces_run_demo(void)
{
    static const char *const k_names[3] = {"VORTEX", "WATERFALL", "DVD"};
    uint8_t *fb = heap_caps_malloc(WF_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!fb) fb = heap_caps_malloc(WF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!fb) {
        ESP_LOGE("x4_wf", "Watchface FB alloc failed");
        return;
    }

    /* Drain any residual touch frames from the 5th ABC tap before entering demo */
    gt911_frame_t tf;
    while (gt911_touch_pop(&tf)) {}

    bool finger_was_down = false;

    for (int face = 0; face < 3; ++face) {
        ESP_LOGI("x4_wf", "X4_WF_ENTER|face=%d|name=%s", face, k_names[face]);
        if (uc8279_fast_video_begin(false) != ESP_OK) {
            break;
        }
        /* Drain any touches that occurred during the OTP full clear */
        finger_was_down = false;
        while (gt911_touch_pop(&tf)) {
            finger_was_down = (tf.count > 0);
        }

        wf_waterfall_t ws;
        wf_dvd_t ds;
        memset(&ws, 0, sizeof(ws));
        memset(&ds, 0, sizeof(ds));

        int64_t face_t0 = esp_timer_get_time();
        int64_t prev_present_us = face_t0;
        int64_t last_hud_us = face_t0;
        int64_t last_log_us = face_t0;
        uint32_t ema_frame_us = 0;
        uint16_t live_fps_tenths = 0;
        uint16_t shown_fps_tenths = 0;
        uint32_t frames = 0;
        bool advance = false;
        bool abort_demo = false;

        while (!advance && !abort_demo) {
            int64_t now_us = esp_timer_get_time();
            int64_t elapsed_us = now_us - face_t0;

            /* Poll touch queue for tap-to-advance (and home/back button to exit) */
            while (gt911_touch_pop(&tf)) {
                if (tf.home_pressed) {
                    abort_demo = true;
                    break;
                }
                bool down = (tf.count > 0);
                if (down && !finger_was_down && elapsed_us > 350000LL) {
                    advance = true;
                }
                finger_was_down = down;
            }
            if (advance || abort_demo) break;

            /* Update displayed FPS every 1.5s (and immediately once first measurement settles). */
            if (live_fps_tenths > 0 &&
                (shown_fps_tenths == 0 || (now_us - last_hud_us) >= 1500000LL)) {
                shown_fps_tenths = live_fps_tenths;
                last_hud_us = now_us;
            }

            if (face == 0) {
                wf_render_vortex(fb, elapsed_us, shown_fps_tenths);
            } else if (face == 1) {
                wf_render_waterfall(fb, &ws, elapsed_us, shown_fps_tenths);
            } else {
                wf_render_dvd(fb, &ds, elapsed_us, shown_fps_tenths);
            }

            uc8279_scan_stats_t stats;
            esp_err_t err = uc8279_fast_video_present(fb, &stats);
            if (err != ESP_OK) {
                abort_demo = true;
                break;
            }
            if (!stats.scanned) {
                vTaskDelay(pdMS_TO_TICKS(10));
                prev_present_us = esp_timer_get_time();
                continue;
            }

            int64_t after_us = esp_timer_get_time();
            uint32_t frame_us = (uint32_t)(after_us - prev_present_us);
            prev_present_us = after_us;
            frames++;
            if (frames >= 2 && frame_us > 5000 && frame_us < 1000000) {
                if (ema_frame_us == 0) ema_frame_us = frame_us;
                else ema_frame_us = (ema_frame_us * 3u + frame_us) / 4u;
                uint32_t f10 = 10000000u / ema_frame_us;
                if (f10 > 999) f10 = 999;
                live_fps_tenths = (uint16_t)f10;
            }
            if (frames == 3 || (after_us - last_log_us) >= 1000000LL) {
                ESP_LOGI("x4_wf", "X4_WF_FPS|face=%s|frames=%lu|fps=%u.%u|frame_us=%lu|busy_us=%lu|up_us=%lu|win=%ux%u",
                         k_names[face], (unsigned long)frames,
                         live_fps_tenths / 10u, live_fps_tenths % 10u,
                         (unsigned long)ema_frame_us,
                         (unsigned long)stats.busy_us,
                         (unsigned long)stats.upload_us,
                         stats.win_w, stats.win_h);
                last_log_us = after_us;
            }
        }
        if (abort_demo) break;
    }

    (void)uc8279_fast_video_end();
    free(fb);
    /* Drain any leftover touch events before returning to keyboard */
    while (gt911_touch_pop(&tf)) {}
    ESP_LOGI("x4_wf", "X4_WF_EXIT");
}

#endif /* !HOST_PREVIEW */
