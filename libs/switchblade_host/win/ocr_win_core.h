// Pure result-classification, text-cleaning, and capture-sizing helpers for Windows OCR (ocr_win.c).
// No Win32 headers, so unit tests can compile and run on any host.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Windows.Media.Ocr skips very small bitmaps (such as a tight single-line selection around 90x27).
// Selections with either side below SB_OCR_MIN_DIM are upscaled (up to SB_OCR_MAX_UPSCALE, bounded
// by the engine's max_dim) and given a matching-color quiet-zone border.
#define SB_OCR_MIN_DIM     64u
#define SB_OCR_SMALL_PAD   16u
#define SB_OCR_MAX_UPSCALE 3u

typedef struct SbOcrCapturePlan {
    uint32_t scaled_w;
    uint32_t scaled_h;
    uint32_t out_w;
    uint32_t out_h;
    uint32_t pad_x;
    uint32_t pad_y;
} SbOcrCapturePlan;

// In WinRT, a NULL HSTRING represents the empty string, so a succeeded get_Text (hr >= 0) with a
// NULL handle is a valid empty recognition result rather than a failure.
static inline bool sb_ocr_consume_text_result(int32_t hr, bool has_handle, bool *should_delete) {
    if (should_delete) *should_delete = false;
    if (hr < 0) return false;
    if (should_delete) *should_delete = has_handle;
    return true;
}

// Finalize a Screen OCR wire record whose sanitized UTF-8 text (when `recognized` is true) starts
// at `record + 3`. Writes "OK\t<text>", "EMPTY", or "ERROR".
static inline void sb_ocr_finish_record(char *record, size_t cap, bool recognized) {
    if (!record || cap < sizeof("ERROR")) return;
    if (recognized) {
        if (record[3] != '\0') {
            memcpy(record, "OK\t", 3u);
        } else {
            memcpy(record, "EMPTY", sizeof("EMPTY"));
        }
    } else {
        memcpy(record, "ERROR", sizeof("ERROR"));
    }
}

// Number of bytes in one whitespace/control code point at the front of s, or 0 for text.
// Sets *is_newline when the code point is a line break (LF, VT, FF, CR, NEL, LS, PS).
static inline size_t sb_ocr_space_len(const char *s, size_t n, bool *is_newline) {
    if (is_newline) *is_newline = false;
    if (!s || n == 0u) return 0u;
    unsigned char c = (unsigned char)s[0];
    if (c <= 0x20u || c == 0x7Fu) {
        if (is_newline && (c == '\n' || c == '\r' || c == '\v' || c == '\f')) *is_newline = true;
        return 1u;
    }
    if (c == 0xC2u && n >= 2u) {
        unsigned char d = (unsigned char)s[1];
        if ((d >= 0x80u && d <= 0x9Fu) || d == 0xA0u) {
            if (is_newline && d == 0x85u) *is_newline = true; // NEL
            return 2u; // C1 controls, NBSP
        }
    }
    if (c == 0xE1u && n >= 3u && (unsigned char)s[1] == 0x9Au && (unsigned char)s[2] == 0x80u) {
        return 3u;
    }
    if (c == 0xE2u && n >= 3u) {
        unsigned char d = (unsigned char)s[1];
        unsigned char e = (unsigned char)s[2];
        if (d == 0x80u && ((e >= 0x80u && e <= 0x8Au) || e == 0xA8u || e == 0xA9u || e == 0xAFu)) {
            if (is_newline && (e == 0xA8u || e == 0xA9u)) *is_newline = true; // LS, PS
            return 3u;
        }
        if (d == 0x81u && e == 0x9Fu) return 3u;
    }
    if (c == 0xE3u && n >= 3u && (unsigned char)s[1] == 0x80u && (unsigned char)s[2] == 0x80u) {
        return 3u; // U+3000 ideographic space
    }
    return 0u;
}

// Decodes one UTF-8 scalar value from s[0..n) (returns byte length, >= 1 when n > 0).
static inline size_t sb_ocr_utf8_decode(const char *s, size_t n, uint32_t *cp_out) {
    if (!s || n == 0u) {
        if (cp_out) *cp_out = 0u;
        return 0u;
    }
    uint8_t b0 = (uint8_t)s[0];
    if (b0 < 0x80u) {
        if (cp_out) *cp_out = b0;
        return 1u;
    }
    size_t end = 1u;
    while (end < n && ((uint8_t)s[end] & 0xC0u) == 0x80u) end++;
    uint32_t cp = 0u;
    if ((b0 & 0xE0u) == 0xC0u && end == 2u) {
        cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)((uint8_t)s[1] & 0x3Fu);
    } else if ((b0 & 0xF0u) == 0xE0u && end == 3u) {
        cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
             ((uint32_t)((uint8_t)s[1] & 0x3Fu) << 6) |
             (uint32_t)((uint8_t)s[2] & 0x3Fu);
    } else if ((b0 & 0xF8u) == 0xF0u && end == 4u) {
        cp = ((uint32_t)(b0 & 0x07u) << 18) |
             ((uint32_t)((uint8_t)s[1] & 0x3Fu) << 12) |
             ((uint32_t)((uint8_t)s[2] & 0x3Fu) << 6) |
             (uint32_t)((uint8_t)s[3] & 0x3Fu);
    }
    if (cp_out) *cp_out = cp;
    return end;
}

// True for Chinese/Japanese characters and CJK/fullwidth punctuation where Windows.Media.Ocr
// inserts spurious spaces between adjacent characters. Hangul is intentionally excluded because
// Korean uses spaces between words.
static inline bool sb_ocr_is_cj_no_space(uint32_t cp) {
    return (cp >= 0x2E80u && cp <= 0x2FDFu) ||   // CJK Radicals Supplement, Kangxi Radicals
           (cp >= 0x3001u && cp <= 0x303Fu) ||   // CJK Symbols and Punctuation (excluding U+3000)
           (cp >= 0x3040u && cp <= 0x30FFu) ||   // Hiragana, Katakana
           (cp >= 0x3100u && cp <= 0x312Fu) ||   // Bopomofo
           (cp >= 0x31A0u && cp <= 0x31BFu) ||   // Bopomofo Extended
           (cp >= 0x31F0u && cp <= 0x31FFu) ||   // Katakana Phonetic Extensions
           (cp >= 0x3400u && cp <= 0x4DBFu) ||   // CJK Unified Ideographs Extension A
           (cp >= 0x4E00u && cp <= 0x9FFFu) ||   // CJK Unified Ideographs
           (cp >= 0xF900u && cp <= 0xFAFFu) ||   // CJK Compatibility Ideographs
           (cp >= 0xFE10u && cp <= 0xFE1Fu) ||   // Vertical Forms
           (cp >= 0xFE30u && cp <= 0xFE4Fu) ||   // CJK Compatibility Forms
           (cp >= 0xFF01u && cp <= 0xFF0Fu) ||   // Fullwidth punctuation
           (cp >= 0xFF1Au && cp <= 0xFF20u) ||   // Fullwidth punctuation
           (cp >= 0xFF3Bu && cp <= 0xFF40u) ||   // Fullwidth punctuation
           (cp >= 0xFF5Bu && cp <= 0xFF9Fu) ||   // Fullwidth/halfwidth CJK punct + halfwidth Katakana
           (cp >= 0x20000u && cp <= 0x2FA1Fu) || // CJK Extensions B-F, Compatibility Supplement
           (cp >= 0x30000u && cp <= 0x323AFu);   // CJK Extensions G-H
}

// Sanitizes UTF-8 OCR output into dst (NUL-terminated, at most cap - 1 bytes, cut on a UTF-8
// boundary without leaving trailing whitespace). Collapses whitespace/controls, trims edges,
// drops spurious spaces between adjacent Chinese/Japanese characters, and when keep_lines is true
// joins non-empty lines with '\n' (matching macOS screen_ocr_clean). Returns bytes written.
static inline size_t sb_ocr_clean_utf8(const char *raw, size_t raw_len,
                                       char *dst, size_t cap, bool keep_lines) {
    if (!dst || cap == 0u) return 0u;
    dst[0] = '\0';
    if (!raw || raw_len == 0u || cap < 2u) return 0u;
    size_t o = 0u;
    size_t i = 0u;
    bool pending_space = false;
    bool pending_nl = false;
    uint32_t prev_cp = 0u;
    while (i < raw_len && o + 1u < cap) {
        bool is_nl = false;
        size_t skip = sb_ocr_space_len(raw + i, raw_len - i, &is_nl);
        if (skip > 0u) {
            if (o > 0u) {
                if (keep_lines && is_nl) pending_nl = true;
                else pending_space = true;
            }
            i += skip;
            continue;
        }
        uint32_t cp = 0u;
        size_t clen = sb_ocr_utf8_decode(raw + i, raw_len - i, &cp);
        char sep = '\0';
        if (pending_nl) {
            sep = '\n';
        } else if (pending_space && !(sb_ocr_is_cj_no_space(prev_cp) && sb_ocr_is_cj_no_space(cp))) {
            sep = ' ';
        }
        size_t sep_len = sep != '\0' ? 1u : 0u;
        if (sep_len + clen >= cap - o) break;
        if (sep_len > 0u) dst[o++] = sep;
        memcpy(dst + o, raw + i, clen);
        o += clen;
        prev_cp = cp;
        pending_space = false;
        pending_nl = false;
        i += clen;
    }
    dst[o] = '\0';
    return o;
}

// Appends one raw UTF-8 OcrLine to dst (whose current length is *len), separated by '\n' when dst
// is already non-empty. Blank lines are skipped and no trailing '\n' is written on truncation.
static inline void sb_ocr_append_line_utf8(char *dst, size_t cap, size_t *len,
                                           const char *raw, size_t raw_len) {
    if (!dst || !len || !raw || raw_len == 0u || cap < 2u || *len >= cap) return;
    size_t cur = *len;
    size_t start = cur > 0u ? cur + 1u : 0u;
    if (start + 1u >= cap) return;
    size_t added = sb_ocr_clean_utf8(raw, raw_len, dst + start, cap - start, true);
    if (added > 0u) {
        if (cur > 0u) dst[cur] = '\n';
        *len = start + added;
    } else {
        dst[cur] = '\0';
    }
}

static inline uint32_t sb_ocr_scaled_dim(uint32_t value, uint32_t longest, uint32_t max_dim) {
    if (value == 0u || longest == 0u || max_dim == 0u) return 0u;
    uint64_t num = (uint64_t)value * (uint64_t)max_dim + (uint64_t)longest - 1u;
    uint32_t out = (uint32_t)(num / (uint64_t)longest);
    if (out == 0u) out = 1u;
    return out > max_dim ? max_dim : out;
}

// Plans the StretchBlt size and optional quiet-zone padding for a Screen OCR capture rectangle.
// Large captures are downscaled to max_dim; captures with either side below SB_OCR_MIN_DIM are
// uniformly upscaled (integer factor up to SB_OCR_MAX_UPSCALE, staying within max_dim) and padded
// up to at least min(SB_OCR_MIN_DIM, max_dim) with up to SB_OCR_SMALL_PAD margin on each side.
static inline bool sb_ocr_plan_capture_size(uint32_t src_w, uint32_t src_h, uint32_t max_dim,
                                            SbOcrCapturePlan *out) {
    if (!out || src_w == 0u || src_h == 0u || max_dim == 0u) return false;
    uint32_t sw = src_w;
    uint32_t sh = src_h;
    uint32_t longest = sw > sh ? sw : sh;
    if (longest > max_dim) {
        sw = sb_ocr_scaled_dim(sw, longest, max_dim);
        sh = sb_ocr_scaled_dim(sh, longest, max_dim);
    }
    uint32_t min_target = max_dim < SB_OCR_MIN_DIM ? max_dim : SB_OCR_MIN_DIM;
    uint32_t ow = sw;
    uint32_t oh = sh;
    uint32_t pad_x = 0u;
    uint32_t pad_y = 0u;
    if (sw < min_target || sh < min_target) {
        uint32_t k = 1u;
        while (k < SB_OCR_MAX_UPSCALE && (sw * k < min_target || sh * k < min_target)) {
            uint32_t nk = k + 1u;
            if ((uint64_t)sw * nk > max_dim || (uint64_t)sh * nk > max_dim) break;
            k = nk;
        }
        sw *= k;
        sh *= k;
        uint64_t want_w = (uint64_t)sw + 2u * SB_OCR_SMALL_PAD;
        uint64_t want_h = (uint64_t)sh + 2u * SB_OCR_SMALL_PAD;
        if (want_w < min_target) want_w = min_target;
        if (want_h < min_target) want_h = min_target;
        if (want_w > max_dim) want_w = max_dim;
        if (want_h > max_dim) want_h = max_dim;
        ow = (uint32_t)want_w;
        oh = (uint32_t)want_h;
        pad_x = (ow - sw) / 2u;
        pad_y = (oh - sh) / 2u;
    }
    out->scaled_w = sw;
    out->scaled_h = sh;
    out->out_w = ow;
    out->out_h = oh;
    out->pad_x = pad_x;
    out->pad_y = pad_y;
    return true;
}

// Copies a top-down BGRA8 bitmap (plan->scaled_w x plan->scaled_h) into dst (plan->out_w x
// plan->out_h), filling any border with the average of the four corner pixels and forcing
// alpha = 255 everywhere so both light- and dark-mode selections keep a clean background.
static inline void sb_ocr_pad_bgra(const uint8_t *src, const SbOcrCapturePlan *plan, uint8_t *dst) {
    if (!src || !plan || !dst || plan->scaled_w == 0u || plan->scaled_h == 0u) return;
    if (plan->out_w < plan->scaled_w + plan->pad_x || plan->out_h < plan->scaled_h + plan->pad_y) return;
    size_t sw = plan->scaled_w;
    size_t sh = plan->scaled_h;
    size_t ow = plan->out_w;
    size_t oh = plan->out_h;
    if (ow == sw && oh == sh) {
        size_t count = sw * sh;
        memcpy(dst, src, count * 4u);
        for (size_t i = 0u; i < count; i++) dst[4u * i + 3u] = 255u;
        return;
    }
    const uint8_t *c0 = src;
    const uint8_t *c1 = src + (sw - 1u) * 4u;
    const uint8_t *c2 = src + (sh - 1u) * sw * 4u;
    const uint8_t *c3 = src + ((sh - 1u) * sw + (sw - 1u)) * 4u;
    uint8_t bg[4] = {
        (uint8_t)(((unsigned)c0[0] + c1[0] + c2[0] + c3[0] + 2u) / 4u),
        (uint8_t)(((unsigned)c0[1] + c1[1] + c2[1] + c3[1] + 2u) / 4u),
        (uint8_t)(((unsigned)c0[2] + c1[2] + c2[2] + c3[2] + 2u) / 4u),
        255u,
    };
    size_t total = ow * oh;
    for (size_t i = 0u; i < total; i++) memcpy(dst + 4u * i, bg, 4u);
    for (size_t y = 0u; y < sh; y++) {
        uint8_t *row = dst + ((plan->pad_y + y) * ow + plan->pad_x) * 4u;
        memcpy(row, src + y * sw * 4u, sw * 4u);
        for (size_t x = 0u; x < sw; x++) row[4u * x + 3u] = 255u;
    }
}
