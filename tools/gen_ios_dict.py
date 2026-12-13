#!/usr/bin/env python3
"""Build a compact frequency-ranked English dictionary (~5000 words) for X4 Pro autocorrect.

Uses /tmp/google-10000.txt (frequency order) intersected with /usr/share/dict/words
plus common conversational/contraction/tech words, grouped by word length for <0.5 ms lookup.
"""

from pathlib import Path
import re

OUT_PATH = Path(__file__).resolve().parents[1] / "main/ios_dict_x4pro.h"
GOOGLE_PATH = Path("/tmp/google-10000.txt")
SYS_DICT = Path("/usr/share/dict/words")

# Everyday conversational, texting, and hardware words guaranteed high priority
EXTRA_WORDS = [
    # Ultra-common casual / texting words (may be absent from 1934 web2 or ranked low)
    "hey", "hi", "hello", "yeah", "yep", "nope", "okay", "ok", "thanks", "thank",
    "please", "sorry", "cool", "awesome", "great", "nice", "good", "wow", "lol",
    "haha", "hahaha", "sure", "maybe", "probably", "definitely", "actually",
    "basically", "literally", "totally", "really", "pretty", "super", "very",
    "going", "doing", "getting", "looking", "working", "typing", "testing",
    "trying", "using", "making", "taking", "coming", "seeing", "saying", "thinking",
    "feeling", "wanted", "needed", "looks", "works", "feels", "seems", "means",
    "friends", "guys", "everyone", "someone", "anyone", "something", "anything",
    "nothing", "everything", "today", "tomorrow", "yesterday", "tonight", "later",
    "soon", "minute", "minutes", "hour", "hours", "morning", "afternoon", "evening",
    "weekend", "lunch", "dinner", "coffee", "breakfast", "home", "office", "phone",
    "text", "texting", "message", "messages", "chat", "email", "call", "meeting",
    # Tech / Pebble / e-ink demo vocabulary
    "pebble", "iphone", "android", "watch", "smartwatch", "eink", "epaper", "screen",
    "display", "keyboard", "touch", "touchscreen", "finger", "thumb", "thumbs",
    "button", "buttons", "fast", "faster", "fastest", "slow", "slower", "refresh",
    "ghosting", "contrast", "grayscale", "pixel", "pixels", "frame", "frames",
    "autocorrect", "dictionary", "predict", "prediction", "demo", "firmware",
    "hardware", "software", "battery", "wifi", "bluetooth", "serial", "usb",
    "waveshare", "watchy", "xteink", "pro", "light", "dark", "clean", "clear",
    "send", "sent", "reply", "hello", "world", "quick", "brown", "fox", "jumps",
    "lazy", "dog", "eric", "core", "devices",
]

# Web-crawl noise / non-word abbreviations to exclude from autocorrect targets
STOP_JUNK = {
    "aa", "ab", "ac", "ad", "ae", "af", "ag", "ah", "ai", "ak", "al", "ao", "ap",
    "ar", "au", "av", "aw", "ax", "ay", "ba", "bb", "bc", "bd", "bf", "bg", "bi",
    "bk", "bl", "bm", "bn", "bo", "bp", "br", "bs", "bt", "bu", "bv", "bw", "bx",
    "ca", "cb", "cc", "cd", "ce", "cf", "cg", "ch", "ci", "cj", "ck", "cl", "cm",
    "cn", "co", "cp", "cr", "cs", "ct", "cu", "cv", "cw", "cx", "cy", "da", "db",
    "dc", "dd", "de", "df", "dg", "dh", "di", "dj", "dk", "dl", "dm", "dn", "dp",
    "dr", "ds", "dt", "du", "dv", "dw", "dx", "dy", "ea", "eb", "ec", "ed", "ee",
    "ef", "eg", "eh", "ei", "ek", "el", "em", "en", "eo", "ep", "eq", "er", "es",
    "et", "eu", "ev", "ew", "ex", "ey", "fa", "fb", "fc", "fd", "fe", "ff", "fg",
    "fh", "fi", "fj", "fk", "fl", "fm", "fn", "fo", "fp", "fr", "fs", "ft", "fu",
    "fv", "fw", "fx", "fy", "ga", "gb", "gc", "gd", "ge", "gf", "gg", "gh", "gi",
    "gj", "gk", "gl", "gm", "gn", "gp", "gr", "gs", "gt", "gu", "gv", "gw", "gx",
    "gy", "ha", "hb", "hc", "hd", "hf", "hg", "hh", "hj", "hk", "hl", "hm", "hn",
    "ho", "hp", "hq", "hr", "hs", "ht", "hu", "hv", "hw", "hx", "hy", "ia", "ib",
    "ic", "id", "ie", "ig", "ih", "ii", "ij", "ik", "il", "im", "io", "ip", "iq",
    "ir", "iu", "iv", "iw", "ix", "iy", "ja", "jb", "jc", "jd", "je", "jf", "jg",
    "jh", "ji", "jj", "jk", "jl", "jm", "jn", "jo", "jp", "jr", "js", "jt", "ju",
    "jv", "jw", "jx", "jy", "ka", "kb", "kc", "kd", "ke", "kf", "kg", "kh", "ki",
    "kj", "kk", "kl", "km", "kn", "ko", "kp", "kr", "ks", "kt", "ku", "kv", "kw",
    "kx", "ky", "la", "lb", "lc", "ld", "le", "lf", "lg", "lh", "li", "lj", "lk",
    "ll", "lm", "ln", "lo", "lp", "lr", "ls", "lt", "lu", "lv", "lw", "lx", "ly",
    "ma", "mb", "mc", "md", "mf", "mg", "mh", "mi", "mj", "mk", "ml", "mm", "mn",
    "mo", "mp", "mr", "ms", "mt", "mu", "mv", "mw", "mx", "na", "nb", "nc", "nd",
    "ne", "nf", "ng", "nh", "ni", "nj", "nk", "nl", "nm", "nn", "np", "nr", "ns",
    "nt", "nu", "nv", "nw", "nx", "ny", "oa", "ob", "oc", "od", "oe", "og", "oi",
    "ol", "om", "oo", "op", "os", "ot", "ou", "ov", "ow", "ox", "oy", "pa", "pb",
    "pc", "pd", "pe", "pf", "pg", "ph", "pi", "pj", "pk", "pl", "pm", "pn", "po",
    "pp", "pr", "ps", "pt", "pu", "pv", "pw", "px", "py", "qa", "qc", "ql", "qq",
    "ra", "rb", "rc", "rd", "re", "rf", "rg", "rh", "ri", "rj", "rk", "rl", "rm",
    "rn", "ro", "rp", "rr", "rs", "rt", "ru", "rv", "rw", "rx", "ry", "sa", "sb",
    "sc", "sd", "se", "sf", "sg", "sh", "si", "sj", "sk", "sl", "sm", "sn", "sp",
    "sq", "sr", "ss", "st", "su", "sv", "sw", "sx", "sy", "ta", "tb", "tc", "td",
    "te", "tf", "tg", "th", "ti", "tj", "tk", "tl", "tm", "tn", "tp", "tr", "ts",
    "tt", "tu", "tv", "tw", "tx", "ty", "ua", "ub", "uc", "ud", "ue", "uf", "ug",
    "uh", "ui", "uj", "uk", "ul", "um", "un", "uo", "ur", "ut", "uu", "uv", "uw",
    "ux", "uy", "va", "vb", "vc", "vd", "ve", "vf", "vg", "vh", "vi", "vj", "vk",
    "vl", "vm", "vn", "vo", "vp", "vr", "vs", "vt", "vu", "vv", "vw", "vx", "vy",
    "wa", "wb", "wc", "wd", "wf", "wg", "wh", "wi", "wj", "wk", "wl", "wm", "wn",
    "wo", "wp", "wr", "ws", "wt", "wu", "wv", "ww", "wx", "wy", "xa", "xc", "xd",
    "xe", "xf", "xh", "xi", "xl", "xm", "xo", "xp", "xr", "xs", "xt", "xu", "xv",
    "xx", "xy", "ya", "yb", "yc", "yd", "ye", "yf", "yg", "yh", "yi", "yj", "yk",
    "yl", "ym", "yn", "yo", "yp", "yr", "ys", "yt", "yu", "yv", "yw", "yx", "yy",
    "za", "zb", "zc", "zd", "ze", "zf", "zg", "zh", "zi", "zj", "zk", "zl", "zm",
    "zn", "zo", "zp", "zr", "zs", "zt", "zu", "zv", "zw", "zx", "zy", "zz",
    # Common web junk 3+ letters that interfere with typing typos
    "www", "com", "org", "net", "edu", "gov", "html", "htm", "php", "asp", "jsp",
    "xml", "css", "gif", "jpg", "jpeg", "png", "pdf", "doc", "xls", "ppt", "zip",
    "exe", "dll", "src", "var", "std", "tmp", "usr", "etc", "bin", "dev", "url",
    "uri", "cgi", "sql", "ftp", "ssh", "tcp", "udp", "dns", "ssl", "tls", "rss",
    "faq", "mfg", "qty", "sku", "isbn", "issn", "utc", "gmt", "est", "pst", "cst",
    "mst", "jan", "feb", "mar", "apr", "jun", "jul", "aug", "sep", "oct", "nov",
    "dec", "mon", "tue", "wed", "thu", "fri", "sat", "sun", "teh", "hte", "adn",
    "taht", "thsi", "waht", "woudl", "coudl", "shoudl", "recieve", "seperate",
    "int", "str", "char", "bool", "void", "null", "true", "false", "img", "div",
    "span", "href", "alt", "nav", "btn", "cfg", "idx", "cnt", "len", "ptr",
}

VALID_SHORT_2 = {
    "am", "an", "as", "at", "be", "by", "do", "go", "he", "hi", "if", "in",
    "is", "it", "me", "my", "no", "of", "oh", "ok", "on", "or", "so", "to",
    "up", "us", "we",
}

# Contraction auto-replacements (typed without apostrophe -> proper English)
CONTRACTIONS = [
    ("im", "I'm"),
    ("ive", "I've"),
    ("ill", "I'll"),
    ("id", "I'd"),
    ("dont", "don't"),
    ("cant", "can't"),
    ("wont", "won't"),
    ("didnt", "didn't"),
    ("doesnt", "doesn't"),
    ("isnt", "isn't"),
    ("arent", "aren't"),
    ("wasnt", "wasn't"),
    ("werent", "weren't"),
    ("havent", "haven't"),
    ("hasnt", "hasn't"),
    ("hadnt", "hadn't"),
    ("wouldnt", "wouldn't"),
    ("couldnt", "couldn't"),
    ("shouldnt", "shouldn't"),
    ("youre", "you're"),
    ("youve", "you've"),
    ("youll", "you'll"),
    ("youd", "you'd"),
    ("theyre", "they're"),
    ("theyve", "they've"),
    ("theyll", "they'll"),
    ("weve", "we've"),
    ("well", "well"),  # keep "well" as normal word (not auto-replaced to we'll)
    ("thats", "that's"),
    ("whats", "what's"),
    ("whos", "who's"),
    ("wheres", "where's"),
    ("heres", "here's"),
    ("theres", "there's"),
    ("its", "its"),    # keep "its" valid so it doesn't over-correct possessive
    ("hes", "he's"),
    ("shes", "she's"),
    ("lets", "let's"),
    ("ain't", "ain't"),
    ("aint", "ain't"),
    ("gonna", "gonna"),
    ("wanna", "wanna"),
    ("gotta", "gotta"),
]


def main():
    sys_words = set()
    for line in SYS_DICT.read_text().splitlines():
        w = line.strip()
        if w.isalpha() and w.islower() and 2 <= len(w) <= 13:
            sys_words.add(w)
    # Add regular plurals/past/gerund forms of valid roots (web2 omits many inflections like "works", "typing")
    extra_set = set(EXTRA_WORDS)
    google_words = [
        line.strip().lower()
        for line in GOOGLE_PATH.read_text().splitlines()
        if line.strip().isalpha()
    ]

    def is_real_word(w: str) -> bool:
        if len(w) < 2 or len(w) > 13 or w in STOP_JUNK:
            return False
        if len(w) == 2:
            return w in VALID_SHORT_2
        if w in extra_set or w in sys_words:
            return True
        # Accept common inflections whose stem is in sys_words
        for suf in ("s", "es", "ed", "d", "ing", "er", "est", "ly", "ies", "ied"):
            if w.endswith(suf) and len(w) > len(suf) + 2:
                stem = w[: -len(suf)]
                if stem in sys_words or (stem + "e") in sys_words or (stem + "y") in sys_words:
                    return True
                if len(stem) >= 2 and stem[-1] == stem[-2] and stem[:-1] in sys_words:
                    return True
        return False

    seen = set()
    ranked = []
    # Single-letter valid words ("a", "i") at top
    for w in ("a", "i"):
        seen.add(w)
        ranked.append(w)

    # First pass: top 6000 frequency-ranked real English words from google-10000
    for w in google_words:
        if w in seen:
            continue
        if is_real_word(w):
            seen.add(w)
            ranked.append(w)
        if len(ranked) >= 5200:
            break

    # Ensure all EXTRA_WORDS are included
    for w in EXTRA_WORDS:
        if w not in seen and 2 <= len(w) <= 13:
            seen.add(w)
            ranked.append(w)

    # Group by length (1..13) while keeping frequency rank (0..N-1) per word
    by_len = {L: [] for L in range(1, 14)}
    for rank, w in enumerate(ranked):
        by_len[len(w)].append((w, rank))

    # Emit compact flat byte arrays per length: each entry is L chars (NO null terminator needed!)
    # plus parallel uint16_t rank array (or even simpler: words within each length bucket are
    # ALREADY sorted by frequency rank, so index inside bucket IS relative frequency, and we also
    # store a compact uint8_t freq_tier 0..255 = min(255, rank * 255 // len(ranked))!)
    total_words = len(ranked)
    lines = [
        "#pragma once",
        f"/* Auto-generated by tools/gen_ios_dict.py: {total_words} frequency-ranked English words. */",
        "#include <stdint.h>",
        "",
        "#define IOS_DICT_MAX_LEN 13",
        "",
    ]

    blob = bytearray()
    tiers = bytearray()
    bucket_off = [0] * 15
    bucket_cnt = [0] * 15

    for L in range(1, 14):
        bucket_off[L] = len(tiers)
        bucket_cnt[L] = len(by_len[L])
        for w, rank in by_len[L]:
            blob.extend(w.encode("ascii"))
            tier = min(255, (rank * 255) // max(1, total_words - 1))
            tiers.append(tier)

    # Emit byte offset in blob for each length bucket
    blob_off = [0] * 15
    cur = 0
    for L in range(1, 14):
        blob_off[L] = cur
        cur += bucket_cnt[L] * L

    lines.append(f"static const uint16_t ios_dict_cnt[15] = {{{','.join(str(x) for x in bucket_cnt)}}};")
    lines.append(f"static const uint32_t ios_dict_blob_off[15] = {{{','.join(str(x) for x in blob_off)}}};")
    lines.append(f"static const uint16_t ios_dict_tier_off[15] = {{{','.join(str(x) for x in bucket_off)}}};")
    lines.append(f"static const char ios_dict_blob[{len(blob)}] = {{")
    for i in range(0, len(blob), 24):
        chunk = ",".join(str(b) for b in blob[i : i + 24])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append(f"static const uint8_t ios_dict_tier[{len(tiers)}] = {{")
    for i in range(0, len(tiers), 24):
        chunk = ",".join(str(b) for b in tiers[i : i + 24])
        lines.append(f"    {chunk},")
    lines.append("};")

    # Emit contractions table (only entries where raw != fixed)
    cmap = [(a, b) for a, b in CONTRACTIONS if a != b]
    lines.append("")
    lines.append("typedef struct { const char *raw; const char *fixed; } ios_contraction_t;")
    lines.append(f"static const ios_contraction_t ios_dict_contractions[{len(cmap)}] = {{")
    for raw, fixed in cmap:
        lines.append(f'    {{"{raw}", "{fixed}"}},')
    lines.append("};")
    lines.append(f"#define IOS_DICT_CONTRACTION_CNT {len(cmap)}")
    lines.append("")

    OUT_PATH.write_text("\n".join(lines))
    print(f"Wrote {OUT_PATH}: {total_words} words, blob={len(blob)}B, tiers={len(tiers)}B, total={len(blob)+len(tiers)}B")


if __name__ == "__main__":
    main()
