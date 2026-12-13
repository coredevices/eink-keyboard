#pragma once

#include "ios_dict_x4pro.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Exact QWERTY key centers (a..z) in 480x400 bottom-half local coordinates matching
 * ios_keyboard_x4pro.c:
 *   Row 0 (qwertyuiop): ly = 120 + 28 = 148, cx = 8  + i*47 + 21
 *   Row 1 (asdfghjkl) : ly = 190 + 28 = 218, cx = 31 + i*47 + 21
 *   Row 2 (zxcvbnm)   : ly = 260 + 28 = 288, cx = 78 + i*47 + 21 */
static const int16_t k_key_cx[26] = {
    /* a */  52, /* b */ 287, /* c */ 193, /* d */ 146, /* e */ 123, /* f */ 193,
    /* g */ 240, /* h */ 287, /* i */ 358, /* j */ 334, /* k */ 381, /* l */ 428,
    /* m */ 381, /* n */ 334, /* o */ 405, /* p */ 452, /* q */  29, /* r */ 170,
    /* s */  99, /* t */ 217, /* u */ 311, /* v */ 240, /* w */  76, /* x */ 146,
    /* y */ 264, /* z */  99,
};
static const int16_t k_key_cy[26] = {
    /* a */ 218, /* b */ 288, /* c */ 288, /* d */ 218, /* e */ 148, /* f */ 218,
    /* g */ 218, /* h */ 218, /* i */ 148, /* j */ 218, /* k */ 218, /* l */ 218,
    /* m */ 288, /* n */ 288, /* o */ 148, /* p */ 148, /* q */ 148, /* r */ 148,
    /* s */ 218, /* t */ 148, /* u */ 148, /* v */ 288, /* w */ 148, /* x */ 288,
    /* y */ 148, /* z */ 288,
};

/* 2D Gaussian negative log-likelihood from touch (tx, ty) to letter key center:
 *   sigma_x = 24 px, sigma_y = 32 px  (scaled by 100, shift-fast integer math).
 *   Exact hit = 0, key boundary (dx=24) = 100, 1 horizontal key miss (dx=47) = 383,
 *   1 diagonal row miss (dx=24, dy=70) = 578, 2 keys away (dx=94) = 1536. */
static inline int ios_ac_pt_cost(int tx, int ty, int ch_idx)
{
    int dx = tx - (int)k_key_cx[ch_idx];
    int dy = ty - (int)k_key_cy[ch_idx];
    return ((dx * dx * 178) >> 10) + ((dy * dy * 100) >> 10);
}

static inline int ios_ac_key_sub_cost(char a, char b)
{
    if (a == b) return 0;
    if (a < 'a' || a > 'z' || b < 'a' || b > 'z') return 1200;
    return ios_ac_pt_cost(k_key_cx[a - 'a'], k_key_cy[a - 'a'], b - 'a');
}

/* Spatial-weighted Damerau-Levenshtein distance for length L-1..L+1 & transpositions.
 * Returns cost in the same Gaussian scale (100 = 1 sigma, ~380 = 1 adjacent miss). */
static int ios_ac_edit_cost(const char *s, int slen, const uint16_t pos_cost[15][26],
                            const char *t, int tlen, int cutoff)
{
    int16_t dp[16][16];
    if (slen > 14 || tlen > 14) return cutoff + 1;

    dp[0][0] = 0;
    for (int i = 1; i <= slen; ++i) dp[i][0] = (int16_t)(i * 460);
    for (int j = 1; j <= tlen; ++j) dp[0][j] = (int16_t)(j * 420);

    for (int i = 1; i <= slen; ++i) {
        int row_min = 30000;
        char sc = s[i - 1];
        for (int j = 1; j <= tlen; ++j) {
            char tc = t[j - 1];
            int scost = (tc >= 'a' && tc <= 'z') ? (int)pos_cost[i - 1][tc - 'a'] : 1200;
            if (scost > 1200) scost = 1200;
            int sub = dp[i - 1][j - 1] + scost;
            /* Accidental double-tap of same key is cheaper than deleting a distinct key. */
            int del_extra = (i >= 2 && s[i - 2] == sc) ? 240 : 460;
            int del = dp[i - 1][j] + del_extra;
            /* Dropping the second letter of a doubled letter (helo->hello, realy->really) is common. */
            int ins_cost = (j >= 2 && t[j - 2] == tc) ? 270 : 420;
            int ins = dp[i][j - 1] + ins_cost;
            int best = sub < del ? sub : del;
            if (ins < best) best = ins;
            /* Adjacent transposition (teh -> the, thsi -> this, pebbel -> pebble). */
            if (i >= 2 && j >= 2 && sc == t[j - 2] && s[i - 2] == tc && sc != tc) {
                int tr = dp[i - 2][j - 2] + 290;
                if (tr < best) best = tr;
            }
            if (best > 20000) best = 20000;
            dp[i][j] = (int16_t)best;
            if (best < row_min) row_min = best;
        }
        if (row_min > cutoff) return cutoff + 1;
    }
    return (int)dp[slen][tlen];
}

/* Exact dictionary lookup returning Zipf tier (0..255), or -1 if absent. */
static int ios_ac_exact_tier(const char *lo, int len)
{
    if (len < 1 || len > IOS_DICT_MAX_LEN) return -1;
    uint16_t cnt = ios_dict_cnt[len];
    const char *p = ios_dict_blob + ios_dict_blob_off[len];
    const uint8_t *t = ios_dict_tier + ios_dict_tier_off[len];
    for (uint16_t i = 0; i < cnt; ++i, p += len) {
        if (memcmp(p, lo, (size_t)len) == 0) return (int)t[i];
    }
    return -1;
}

static bool ios_ac_is_bigram_pair(const char *prev_lo, const char *next_w, int next_len)
{
    if (!prev_lo || !prev_lo[0]) return false;
    for (int i = 0; i < IOS_DICT_BIGRAM_CNT; ++i) {
        if (strcmp(ios_dict_bigrams[i].prev, prev_lo) == 0 &&
            (int)strlen(ios_dict_bigrams[i].next) == next_len &&
            memcmp(ios_dict_bigrams[i].next, next_w, (size_t)next_len) == 0) {
            return true;
        }
    }
    return false;
}

static void ios_ac_apply_case(const char *raw, int raw_len, const char *src, char *dst, size_t cap)
{
    bool first_upper = (raw_len >= 1 && raw[0] >= 'A' && raw[0] <= 'Z');
    bool all_upper = (raw_len >= 2);
    for (int i = 0; i < raw_len; ++i) {
        if (raw[i] >= 'a' && raw[i] <= 'z') {
            all_upper = false;
            break;
        }
    }
    size_t i = 0;
    for (; src[i] && i + 1 < cap; ++i) {
        char c = src[i];
        if (all_upper && c >= 'a' && c <= 'z') c = (char)(c - 32);
        else if (i == 0 && first_upper && c >= 'a' && c <= 'z') c = (char)(c - 32);
        dst[i] = c;
    }
    dst[i] = '\0';
}

static inline bool ios_ac_is_bottom_row_slip(char c)
{
    return c == 'c' || c == 'v' || c == 'b' || c == 'n' || c == 'm';
}

typedef struct {
    char raw[24];    /* verbatim typed word (left slot) */
    char best[24];   /* primary suggestion / autocorrect (center slot) */
    char alt[24];    /* secondary suggestion / completion (right slot) */
    bool auto_apply; /* true -> center slot auto-replaces raw on Space/Return/punct */
    bool has_word;
} ios_ac_result_t;

/* Next-word QuickType predictions from conversational bigrams when current word is empty. */
static void ios_ac_predict_next(const char *prev_word, char out0[24], char out1[24], char out2[24])
{
    out0[0] = out1[0] = out2[0] = '\0';
    if (prev_word && prev_word[0]) {
        char plo[18];
        int plen = 0;
        for (; prev_word[plen] && plen < 16; ++plen) {
            char c = prev_word[plen];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            plo[plen] = c;
        }
        plo[plen] = '\0';

        const char *hits[3] = {NULL, NULL, NULL};
        int nhits = 0;
        for (int i = 0; i < IOS_DICT_BIGRAM_CNT && nhits < 3; ++i) {
            if (strcmp(ios_dict_bigrams[i].prev, plo) == 0) {
                const char *nxt = ios_dict_bigrams[i].next;
                /* Standalone "i" displays capitalized. */
                if (strcmp(nxt, "i") == 0) nxt = "I";
                hits[nhits++] = nxt;
            }
        }
        if (nhits >= 1) strncpy(out0, hits[0], 23);
        if (nhits >= 2) strncpy(out1, hits[1], 23);
        if (nhits >= 3) strncpy(out2, hits[2], 23);
    }
    if (!out0[0]) strcpy(out0, "I");
    if (!out1[0]) strcpy(out1, "The");
    if (!out2[0]) strcpy(out2, "Hey");
}

/* Compute Bayesian spatial + language-model 3-slot QuickType suggestions and autocorrect.
 *   tx/ty/has_xy : actual touch points (already bias-adjusted) for each char in raw, or NULL
 *   prev_word    : preceding word in composer for bigram context (may be NULL or "") */
static void ios_ac_suggest_spatial(const char *raw, int raw_len,
                                   const int16_t *tx, const int16_t *ty, const uint8_t *has_xy,
                                   const char *prev_word, ios_ac_result_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!raw || raw_len <= 0) return;
    if (raw_len > 15) raw_len = 15;

    char lo[16];
    int lo_len = 0;
    bool all_alpha = true;
    for (int i = 0; i < raw_len; ++i) {
        char c = raw[i];
        out->raw[i] = c;
        if (c >= 'A' && c <= 'Z') lo[lo_len++] = (char)(c + 32);
        else if (c >= 'a' && c <= 'z') lo[lo_len++] = c;
        else if (c == '\'') {
            all_alpha = false;
            lo[lo_len++] = c;
        } else {
            return;
        }
    }
    out->raw[raw_len] = '\0';
    lo[lo_len] = '\0';
    out->has_word = true;

    /* Normalize previous word for fast bigram matching. */
    char prev_lo[18] = {0};
    const char *bg_targets[16];
    uint8_t bg_lens[16];
    int bg_cnt = 0;
    if (prev_word && prev_word[0]) {
        int pl = 0;
        for (; prev_word[pl] && pl < 16; ++pl) {
            char c = prev_word[pl];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            prev_lo[pl] = c;
        }
        prev_lo[pl] = '\0';
        for (int i = 0; i < IOS_DICT_BIGRAM_CNT && bg_cnt < 16; ++i) {
            if (strcmp(ios_dict_bigrams[i].prev, prev_lo) == 0) {
                bg_targets[bg_cnt] = ios_dict_bigrams[i].next;
                bg_lens[bg_cnt] = (uint8_t)strlen(ios_dict_bigrams[i].next);
                bg_cnt++;
            }
        }
    }

    /* 1) Standalone "i" -> "I" */
    if (lo_len == 1 && lo[0] == 'i') {
        strcpy(out->best, "I");
        strcpy(out->alt, "I'm");
        out->auto_apply = (raw[0] == 'i');
        return;
    }

    /* 2) Exact contraction map (im -> I'm, dont -> don't, thats -> that's, etc.) */
    for (int i = 0; i < IOS_DICT_CONTRACTION_CNT; ++i) {
        if (strcmp(lo, ios_dict_contractions[i].raw) == 0) {
            ios_ac_apply_case(raw, raw_len, ios_dict_contractions[i].fixed, out->best, sizeof(out->best));
            if (ios_dict_contractions[i].fixed[0] == 'I') {
                strncpy(out->best, ios_dict_contractions[i].fixed, sizeof(out->best) - 1);
            }
            out->auto_apply = true;
            break;
        }
    }

    /* 3) Exact dictionary lookup (returns Zipf tier 0..255 or -1). */
    int raw_tier = all_alpha ? ios_ac_exact_tier(lo, lo_len) : -1;
    bool is_exact = (raw_tier >= 0);

    /* 4) Prefix completions (for QuickType right slot like "keyb" -> "keyboard"). */
    char pref1[20] = {0}, pref2[20] = {0};
    int pref1_score = 9999, pref2_score = 9999;
    if (all_alpha && lo_len >= 2 && lo_len < IOS_DICT_MAX_LEN) {
        int max_pl = lo_len + 6;
        if (max_pl > IOS_DICT_MAX_LEN) max_pl = IOS_DICT_MAX_LEN;
        for (int L = lo_len + 1; L <= max_pl; ++L) {
            uint16_t cnt = ios_dict_cnt[L];
            const char *p = ios_dict_blob + ios_dict_blob_off[L];
            const uint8_t *t = ios_dict_tier + ios_dict_tier_off[L];
            for (uint16_t i = 0; i < cnt; ++i, p += L) {
                if (memcmp(p, lo, (size_t)lo_len) == 0) {
                    int score = (int)t[i] + (L - lo_len) * 14;
                    for (int b = 0; b < bg_cnt; ++b) {
                        if (bg_lens[b] == L && memcmp(bg_targets[b], p, (size_t)L) == 0) {
                            score -= 80;
                            break;
                        }
                    }
                    if (score < pref1_score) {
                        pref2_score = pref1_score;
                        memcpy(pref2, pref1, sizeof(pref2));
                        pref1_score = score;
                        memcpy(pref1, p, (size_t)L);
                        pref1[L] = '\0';
                    } else if (score < pref2_score) {
                        pref2_score = score;
                        memcpy(pref2, p, (size_t)L);
                        pref2[L] = '\0';
                    }
                }
            }
        }
    }

    if (out->auto_apply) {
        if (pref1[0]) ios_ac_apply_case(raw, raw_len, pref1, out->alt, sizeof(out->alt));
        return;
    }

    if (!all_alpha || lo_len < 2 || lo_len > IOS_DICT_MAX_LEN) {
        if (is_exact) strncpy(out->best, out->raw, sizeof(out->best) - 1);
        else if (pref1[0]) ios_ac_apply_case(raw, raw_len, pref1, out->best, sizeof(out->best));
        if (pref1[0] && is_exact) ios_ac_apply_case(raw, raw_len, pref1, out->alt, sizeof(out->alt));
        return;
    }

    /* 5) Precompute 2D Gaussian spatial cost table pos_cost[i][c] once (<2 us!). */
    uint16_t pos_cost[15][26];
    bool any_xy = false;
    for (int i = 0; i < lo_len; ++i) {
        int px, py;
        if (tx && ty && has_xy && has_xy[i]) {
            px = (int)tx[i];
            py = (int)ty[i];
            any_xy = true;
        } else {
            px = (int)k_key_cx[lo[i] - 'a'];
            py = (int)k_key_cy[lo[i] - 'a'];
        }
        for (int c = 0; c < 26; ++c) {
            int cost = ios_ac_pt_cost(px, py, c);
            if (cost > 4000) cost = 4000;
            pos_cost[i][c] = (uint16_t)cost;
        }
    }

    /* Compute raw word's own Bayesian score if it is in the dictionary. */
    int raw_total = 99999;
    if (is_exact) {
        int r_sp = 0;
        for (int i = 0; i < lo_len; ++i) r_sp += pos_cost[i][lo[i] - 'a'];
        int r_bg = 0;
        for (int b = 0; b < bg_cnt; ++b) {
            if (bg_lens[b] == lo_len && memcmp(bg_targets[b], lo, (size_t)lo_len) == 0) {
                r_bg = 220;
                break;
            }
        }
        raw_total = r_sp + raw_tier * 2 - r_bg;
    }

    /* 6) Bayesian Continuous Spatial Decode (same-length L = lo_len):
     *    Scores EVERY length-L word by exact 2D Gaussian touch distance + Zipf prior - bigram.
     *    Solves single & double adjacent fat-fingers (gkw->how, yiu->you, fkr->for, tgat->that)! */
    char cand1[24] = {0}, cand2[24] = {0};
    int score1 = 99999, score2 = 99999;
    int spatial1 = 99999;
    int tier1 = 255;
    int bigram1 = 0;

    /* Per-character and total spatial budgets allow up to 2 adjacent key errors even on 3-letter words! */
    const int char_max = 680;
    const int same_len_budget = (lo_len == 2) ? 720 : ((lo_len == 3) ? 1140 : (lo_len * 360 + 200));

    {
        uint16_t cnt = ios_dict_cnt[lo_len];
        const char *p = ios_dict_blob + ios_dict_blob_off[lo_len];
        const uint8_t *t = ios_dict_tier + ios_dict_tier_off[lo_len];
        for (uint16_t idx = 0; idx < cnt; ++idx, p += lo_len) {
            if (is_exact && memcmp(p, lo, (size_t)lo_len) == 0) continue;
            int sp = 0;
            bool ok = true;
            for (int k = 0; k < lo_len; ++k) {
                int cc = (int)pos_cost[k][p[k] - 'a'];
                if (cc > char_max) {
                    ok = false;
                    break;
                }
                sp += cc;
                if (sp > same_len_budget) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;

            int bg = 0;
            for (int b = 0; b < bg_cnt; ++b) {
                if (bg_lens[b] == lo_len && memcmp(bg_targets[b], p, (size_t)lo_len) == 0) {
                    bg = 220;
                    break;
                }
            }
            int total = sp + (int)t[idx] * 2 - bg;
            if (total < score1) {
                score2 = score1;
                memcpy(cand2, cand1, sizeof(cand2));
                score1 = total;
                spatial1 = sp;
                tier1 = (int)t[idx];
                bigram1 = bg;
                memcpy(cand1, p, (size_t)lo_len);
                cand1[lo_len] = '\0';
            } else if (total < score2) {
                score2 = total;
                memcpy(cand2, p, (size_t)lo_len);
                cand2[lo_len] = '\0';
            }
        }
    }

    /* 7) Exact valid common word protection (LatinIME / iOS behavior):
     *    - Never auto-replace common valid English words (tier < 185, e.g., "fat", "cat", "see", "can").
     *    - DO rescue rare obscure-word collisions (tier >= 185, e.g., "fir"->"for", "yew"->"you") when
     *      actual touch points were physically near the border & frequency/bigram overwhelmingly wins! */
    if (is_exact) {
        if (any_xy && raw_tier >= 185 && cand1[0] && tier1 <= 115 &&
            spatial1 <= 520 && (score1 + 220 < raw_total)) {
            ios_ac_apply_case(raw, raw_len, cand1, out->best, sizeof(out->best));
            out->auto_apply = true;
            if (pref1[0]) ios_ac_apply_case(raw, raw_len, pref1, out->alt, sizeof(out->alt));
            return;
        }
        strncpy(out->best, out->raw, sizeof(out->best) - 1);
        if (pref1[0]) {
            ios_ac_apply_case(raw, raw_len, pref1, out->alt, sizeof(out->alt));
        } else if (cand1[0] && spatial1 <= 460) {
            ios_ac_apply_case(raw, raw_len, cand1, out->alt, sizeof(out->alt));
        }
        return;
    }

    /* 8) Spatial Damerau-Levenshtein pass for insertions, deletions & transpositions
     *    (helo->hello, teh->the, thsi->this, keybaord->keyboard, pebbel->pebble, helllo->hello). */
    int edit_budget = (lo_len <= 3) ? 620 : ((lo_len <= 5) ? 840 : 1080);
    int l_lo = lo_len > 2 ? lo_len - 1 : 2;
    int l_hi = lo_len < IOS_DICT_MAX_LEN ? lo_len + 1 : IOS_DICT_MAX_LEN;
    for (int L = l_lo; L <= l_hi; ++L) {
        uint16_t cnt = ios_dict_cnt[L];
        const char *p = ios_dict_blob + ios_dict_blob_off[L];
        const uint8_t *t = ios_dict_tier + ios_dict_tier_off[L];
        for (uint16_t idx = 0; idx < cnt; ++idx, p += L) {
            if (L == lo_len && memcmp(p, cand1, (size_t)L) == 0) continue;
            /* Fast first-2-char rejection: if neither char 0 nor char 1 is plausible at pos 0..1, skip. */
            int c00 = pos_cost[0][p[0] - 'a'];
            int c01 = (L > 1) ? pos_cost[0][p[1] - 'a'] : 4000;
            int c10 = (lo_len > 1) ? pos_cost[1][p[0] - 'a'] : 4000;
            if (c00 > 680 && c01 > 680 && c10 > 680) continue;

            int ec = ios_ac_edit_cost(lo, lo_len, pos_cost, p, L, edit_budget);
            if (ec > edit_budget) continue;

            int bg = 0;
            for (int b = 0; b < bg_cnt; ++b) {
                if (bg_lens[b] == L && memcmp(bg_targets[b], p, (size_t)L) == 0) {
                    bg = 220;
                    break;
                }
            }
            /* Slight +70 preference for same-length spatial match when tied with ins/del. */
            int total = ec + (L != lo_len ? 70 : 0) + (int)t[idx] * 2 - bg;
            if (total < score1) {
                score2 = score1;
                memcpy(cand2, cand1, sizeof(cand2));
                score1 = total;
                spatial1 = ec;
                tier1 = (int)t[idx];
                bigram1 = bg;
                memcpy(cand1, p, (size_t)L);
                cand1[L] = '\0';
            } else if (total < score2 && strcmp(cand1, p) != 0) {
                score2 = total;
                memcpy(cand2, p, (size_t)L);
                cand2[L] = '\0';
            }
        }
    }

    /* 9) LatinIME Missed-Space & Bottom-Row Space-Slip Splitting:
     *    - "hellothere" -> "hello there", "seehow" -> "see how", "inthe" -> "in the"
     *    - "thisbworks" -> "this works", "andnsee" -> "and see" (c/v/b/n/m accidentally hit for space) */
    char split_cand[24] = {0};
    int split_score = 99999;
    if (lo_len >= 4) {
        /* 9a) Direct split A + B */
        for (int k = 1; k <= lo_len - 1; ++k) {
            int l1 = k, l2 = lo_len - k;
            if (l1 == 1 && lo[0] != 'i' && lo[0] != 'a') continue;
            if (l2 == 1 && lo[k] != 'i' && lo[k] != 'a') continue;
            int t1 = ios_ac_exact_tier(lo, l1);
            if (t1 < 0 || t1 > 165) continue;
            int t2 = ios_ac_exact_tier(lo + k, l2);
            if (t2 < 0 || t2 > 165) continue;
            char w1[16];
            memcpy(w1, lo, (size_t)l1);
            w1[l1] = '\0';
            int bg_ab = ios_ac_is_bigram_pair(w1, lo + k, l2) ? 220 : 0;
            int bg_pa = 0;
            for (int b = 0; b < bg_cnt; ++b) {
                if (bg_lens[b] == l1 && memcmp(bg_targets[b], lo, (size_t)l1) == 0) {
                    bg_pa = 140;
                    break;
                }
            }
            int sc = 360 + t1 + t2 - bg_ab - bg_pa;
            if (sc < split_score) {
                split_score = sc;
                snprintf(split_cand, sizeof(split_cand), "%.*s %.*s",
                         l1, (l1 == 1 && lo[0] == 'i') ? "I" : lo,
                         l2, (l2 == 1 && lo[k] == 'i') ? "I" : (lo + k));
            }
        }
        /* 9b) Bottom-row space-slip split A + drop(c/v/b/n/m) + B */
        if (lo_len >= 5) {
            for (int k = 1; k <= lo_len - 2; ++k) {
                if (!ios_ac_is_bottom_row_slip(lo[k])) continue;
                int l1 = k, l2 = lo_len - k - 1;
                if (l1 == 1 && lo[0] != 'i' && lo[0] != 'a') continue;
                if (l2 == 1 && lo[k + 1] != 'i' && lo[k + 1] != 'a') continue;
                int t1 = ios_ac_exact_tier(lo, l1);
                if (t1 < 0 || t1 > 155) continue;
                int t2 = ios_ac_exact_tier(lo + k + 1, l2);
                if (t2 < 0 || t2 > 155) continue;
                char w1[16];
                memcpy(w1, lo, (size_t)l1);
                w1[l1] = '\0';
                int bg_ab = ios_ac_is_bigram_pair(w1, lo + k + 1, l2) ? 220 : 0;
                int bg_pa = 0;
                for (int b = 0; b < bg_cnt; ++b) {
                    if (bg_lens[b] == l1 && memcmp(bg_targets[b], lo, (size_t)l1) == 0) {
                        bg_pa = 140;
                        break;
                    }
                }
                bool low_tap = (ty && has_xy && has_xy[k] && ty[k] >= 285);
                int sc = 400 + t1 + t2 - bg_ab - bg_pa - (low_tap ? 110 : 0);
                if (sc < split_score) {
                    split_score = sc;
                    snprintf(split_cand, sizeof(split_cand), "%.*s %.*s",
                             l1, (l1 == 1 && lo[0] == 'i') ? "I" : lo,
                             l2, (l2 == 1 && lo[k + 1] == 'i') ? "I" : (lo + k + 1));
                }
            }
        }
    }

    if (split_cand[0] && split_score < score1) {
        if (cand1[0]) {
            memcpy(cand2, cand1, sizeof(cand2));
            score2 = score1;
        }
        memcpy(cand1, split_cand, sizeof(cand1));
        score1 = split_score;
        spatial1 = 300;
        bigram1 = 0;
    } else if (split_cand[0] && split_score < score2) {
        memcpy(cand2, split_cand, sizeof(cand2));
        score2 = split_score;
    }

    if (cand1[0]) {
        ios_ac_apply_case(raw, raw_len, cand1, out->best, sizeof(out->best));
        /* Auto-apply threshold: strong Bayesian spatial match (including 2 adjacent misses
         * on 3-letter words like gkw->how, yiu->you, fkr->for!). */
        int auto_sp_max = (lo_len == 2) ? 580 : ((lo_len == 3) ? 1050 : (lo_len * 320 + 160));
        out->auto_apply = (spatial1 <= auto_sp_max) || (bigram1 > 0 && spatial1 <= auto_sp_max + 150);
        if (cand2[0]) {
            ios_ac_apply_case(raw, raw_len, cand2, out->alt, sizeof(out->alt));
        } else if (pref1[0] && strcmp(pref1, cand1) != 0) {
            ios_ac_apply_case(raw, raw_len, pref1, out->alt, sizeof(out->alt));
        }
    } else if (pref1[0]) {
        ios_ac_apply_case(raw, raw_len, pref1, out->best, sizeof(out->best));
        if (pref2[0]) ios_ac_apply_case(raw, raw_len, pref2, out->alt, sizeof(out->alt));
    }
}

/* Convenience wrapper when no touch coordinates are available (USB keyboard / legacy callers). */
static inline void ios_ac_suggest(const char *raw, int raw_len, ios_ac_result_t *out)
{
    ios_ac_suggest_spatial(raw, raw_len, NULL, NULL, NULL, NULL, out);
}

/* Dynamic iOS hitbox expansion: compute next-letter likelihood bonus (0..10) for current prefix. */
static void ios_ac_next_letter_bonus(const char *raw, int raw_len, uint8_t bonus[26])
{
    memset(bonus, 0, 26);
    if (!raw || raw_len < 1 || raw_len >= IOS_DICT_MAX_LEN) return;
    char lo[16];
    for (int i = 0; i < raw_len; ++i) {
        char c = raw[i];
        if (c >= 'A' && c <= 'Z') lo[i] = (char)(c + 32);
        else if (c >= 'a' && c <= 'z') lo[i] = c;
        else return;
    }
    int max_l = raw_len + 4;
    if (max_l > IOS_DICT_MAX_LEN) max_l = IOS_DICT_MAX_LEN;
    for (int L = raw_len + 1; L <= max_l; ++L) {
        uint16_t cnt = ios_dict_cnt[L];
        const char *p = ios_dict_blob + ios_dict_blob_off[L];
        const uint8_t *t = ios_dict_tier + ios_dict_tier_off[L];
        for (uint16_t i = 0; i < cnt; ++i, p += L) {
            if (memcmp(p, lo, (size_t)raw_len) == 0) {
                char nxt = p[raw_len];
                if (nxt >= 'a' && nxt <= 'z') {
                    uint8_t b = (uint8_t)(10u - (t[i] / 28u));
                    if (b < 2) b = 2;
                    if (b > bonus[nxt - 'a']) bonus[nxt - 'a'] = b;
                }
            }
        }
    }
}
