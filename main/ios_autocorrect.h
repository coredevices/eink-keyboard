#pragma once

#include "ios_dict_x4pro.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* QWERTY key centers in tenths of key-pitch units (a..z). */
static const int8_t k_qwerty_x[26] = {
    /* a */ 5,  /* b */ 55, /* c */ 35, /* d */ 25, /* e */ 20, /* f */ 35,
    /* g */ 45, /* h */ 55, /* i */ 70, /* j */ 65, /* k */ 75, /* l */ 85,
    /* m */ 75, /* n */ 65, /* o */ 80, /* p */ 90, /* q */ 0,  /* r */ 30,
    /* s */ 15, /* t */ 40, /* u */ 60, /* v */ 45, /* w */ 10, /* x */ 25,
    /* y */ 50, /* z */ 15,
};
static const int8_t k_qwerty_y[26] = {
    /* a */ 10, /* b */ 20, /* c */ 20, /* d */ 10, /* e */ 0,  /* f */ 10,
    /* g */ 10, /* h */ 10, /* i */ 0,  /* j */ 10, /* k */ 10, /* l */ 10,
    /* m */ 20, /* n */ 20, /* o */ 0,  /* p */ 0,  /* q */ 0,  /* r */ 0,
    /* s */ 10, /* t */ 0,  /* u */ 0,  /* v */ 20, /* w */ 0,  /* x */ 20,
    /* y */ 0,  /* z */ 20,
};

static inline int ios_ac_sub_cost(char a, char b)
{
    if (a == b) return 0;
    if (a < 'a' || a > 'z' || b < 'a' || b > 'z') return 12;
    int dx = k_qwerty_x[a - 'a'] - k_qwerty_x[b - 'a'];
    int dy = k_qwerty_y[a - 'a'] - k_qwerty_y[b - 'a'];
    int d2 = dx * dx + dy * dy;
    if (d2 <= 145) return 4; /* direct QWERTY neighbor (e<->r, s<->d, i<->o, g<->h, etc.) */
    if (d2 <= 260) return 7; /* close diagonal neighbor */
    return 12;
}

/* Keyboard-weighted Damerau-Levenshtein distance with early cutoff. */
static int ios_ac_edit_cost(const char *s, int slen, const char *t, int tlen, int cutoff)
{
    uint8_t dp[16][16];
    if (slen > 14 || tlen > 14) return cutoff + 1;

    dp[0][0] = 0;
    for (int i = 1; i <= slen; ++i) dp[i][0] = (uint8_t)(i * 8);
    for (int j = 1; j <= tlen; ++j) dp[0][j] = (uint8_t)(j * 7);

    for (int i = 1; i <= slen; ++i) {
        int row_min = 255;
        char sc = s[i - 1];
        for (int j = 1; j <= tlen; ++j) {
            char tc = t[j - 1];
            int sub = dp[i - 1][j - 1] + ios_ac_sub_cost(sc, tc);
            /* Extra accidental double-tap costs less than a random extra letter. */
            int del_extra = (i >= 2 && s[i - 2] == sc) ? 4 : 8;
            int del = dp[i - 1][j] + del_extra;
            int ins = dp[i][j - 1] + 7;
            int best = sub < del ? sub : del;
            if (ins < best) best = ins;
            /* Adjacent transposition (teh -> the, thsi -> this, pebbel -> pebble). */
            if (i >= 2 && j >= 2 && sc == t[j - 2] && s[i - 2] == tc && sc != tc) {
                int tr = dp[i - 2][j - 2] + 5;
                if (tr < best) best = tr;
            }
            if (best > 250) best = 250;
            dp[i][j] = (uint8_t)best;
            if (best < row_min) row_min = best;
        }
        if (row_min > cutoff) return cutoff + 1;
    }
    return dp[slen][tlen];
}

static bool ios_ac_exact_lookup(const char *lo, int len)
{
    if (len < 1 || len > IOS_DICT_MAX_LEN) return false;
    uint16_t cnt = ios_dict_cnt[len];
    const char *p = ios_dict_blob + ios_dict_blob_off[len];
    for (uint16_t i = 0; i < cnt; ++i, p += len) {
        if (memcmp(p, lo, (size_t)len) == 0) return true;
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

typedef struct {
    char raw[18];         /* verbatim typed word (left slot) */
    char best[18];        /* primary suggestion / autocorrect (center slot) */
    char alt[18];         /* secondary suggestion / completion (right slot) */
    bool auto_apply;      /* true -> center slot auto-replaces raw on Space/Return/punct */
    bool has_word;
} ios_ac_result_t;

/* Compute iOS-style 3-slot QuickType suggestions and autocorrect decision for current word. */
static void ios_ac_suggest(const char *raw, int raw_len, ios_ac_result_t *out)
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

    /* 1) Standalone "i" -> "I" */
    if (lo_len == 1 && lo[0] == 'i') {
        strcpy(out->best, "I");
        strcpy(out->alt, "I'm");
        out->auto_apply = (raw[0] == 'i');
        return;
    }

    /* 2) Common contraction map (im -> I'm, dont -> don't, thats -> that's, etc.) */
    for (int i = 0; i < IOS_DICT_CONTRACTION_CNT; ++i) {
        if (strcmp(lo, ios_dict_contractions[i].raw) == 0) {
            ios_ac_apply_case(raw, raw_len, ios_dict_contractions[i].fixed, out->best, sizeof(out->best));
            /* Keep raw capitalization if contraction starts with capital I */
            if (ios_dict_contractions[i].fixed[0] == 'I') {
                strncpy(out->best, ios_dict_contractions[i].fixed, sizeof(out->best) - 1);
            }
            out->auto_apply = true;
            /* Also provide a completion in alt if available */
            break;
        }
    }

    /* 3) Exact dictionary check (if valid word, never auto-replace it!) */
    bool is_exact = all_alpha && ios_ac_exact_lookup(lo, lo_len);
    if (is_exact && !out->auto_apply) {
        strncpy(out->best, out->raw, sizeof(out->best) - 1);
    }

    /* 4) Find top prefix completions (great for QuickType tapping like "keyb" -> "keyboard") */
    char pref1[16] = {0}, pref2[16] = {0};
    int pref1_tier = 999, pref2_tier = 999;
    if (all_alpha && lo_len >= 2 && lo_len < IOS_DICT_MAX_LEN) {
        int max_pl = lo_len + 6;
        if (max_pl > IOS_DICT_MAX_LEN) max_pl = IOS_DICT_MAX_LEN;
        for (int L = lo_len + 1; L <= max_pl; ++L) {
            uint16_t cnt = ios_dict_cnt[L];
            const char *p = ios_dict_blob + ios_dict_blob_off[L];
            const uint8_t *t = ios_dict_tier + ios_dict_tier_off[L];
            for (uint16_t i = 0; i < cnt; ++i, p += L) {
                if (memcmp(p, lo, (size_t)lo_len) == 0) {
                    int score = (int)t[i] + (L - lo_len) * 8;
                    if (score < pref1_tier) {
                        pref2_tier = pref1_tier;
                        memcpy(pref2, pref1, sizeof(pref2));
                        pref1_tier = score;
                        memcpy(pref1, p, (size_t)L);
                        pref1[L] = '\0';
                    } else if (score < pref2_tier) {
                        pref2_tier = score;
                        memcpy(pref2, p, (size_t)L);
                        pref2[L] = '\0';
                    }
                    break; /* buckets are frequency-sorted: first match in length L is best! */
                }
            }
        }
    }

    if (out->auto_apply) {
        /* Contraction already filled out->best; put best prefix completion in out->alt. */
        if (pref1[0]) ios_ac_apply_case(raw, raw_len, pref1, out->alt, sizeof(out->alt));
        return;
    }

    if (is_exact) {
        /* Valid word: center = word (or top completion if 2-letter prefix?), keep exact safe! */
        if (pref1[0]) ios_ac_apply_case(raw, raw_len, pref1, out->alt, sizeof(out->alt));
        return;
    }

    if (!all_alpha || lo_len < 2 || lo_len > IOS_DICT_MAX_LEN) {
        if (pref1[0]) ios_ac_apply_case(raw, raw_len, pref1, out->best, sizeof(out->best));
        return;
    }

    /* 5) Keyboard-weighted fuzzy search across lengths [lo_len - 1 .. lo_len + 1] */
    int max_edit = (lo_len <= 3) ? 7 : ((lo_len <= 5) ? 10 : 13);
    char cand1[16] = {0}, cand2[16] = {0};
    int score1 = 9999, score2 = 9999;
    int edit1 = 999;

    int l_lo = lo_len > 2 ? lo_len - 1 : 2;
    int l_hi = lo_len < IOS_DICT_MAX_LEN ? lo_len + 1 : IOS_DICT_MAX_LEN;
    for (int L = l_lo; L <= l_hi; ++L) {
        uint16_t cnt = ios_dict_cnt[L];
        const char *p = ios_dict_blob + ios_dict_blob_off[L];
        const uint8_t *t = ios_dict_tier + ios_dict_tier_off[L];
        for (uint16_t i = 0; i < cnt; ++i, p += L) {
            /* Quick first-char proximity filter for long words: skip only if first 2 chars far */
            int ec = ios_ac_edit_cost(lo, lo_len, p, L, max_edit);
            if (ec > max_edit) continue;
            /* Combine keyboard edit cost (dominant) with real word frequency tier (tie-breaker). */
            int total = ec * 16 + ((int)t[i] / 6);
            if (total < score1) {
                score2 = score1;
                memcpy(cand2, cand1, sizeof(cand2));
                score1 = total;
                edit1 = ec;
                memcpy(cand1, p, (size_t)L);
                cand1[L] = '\0';
            } else if (total < score2) {
                score2 = total;
                memcpy(cand2, p, (size_t)L);
                cand2[L] = '\0';
            }
        }
    }

    if (cand1[0]) {
        ios_ac_apply_case(raw, raw_len, cand1, out->best, sizeof(out->best));
        int auto_thresh = (lo_len <= 3) ? 6 : ((lo_len <= 5) ? 9 : 12);
        out->auto_apply = (edit1 <= auto_thresh);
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
                    /* Higher bonus for higher-frequency words (smaller tier). */
                    uint8_t b = (uint8_t)(10u - (t[i] / 28u));
                    if (b < 2) b = 2;
                    if (b > bonus[nxt - 'a']) bonus[nxt - 'a'] = b;
                }
            }
        }
    }
}
