// Pure, OS-independent BiDi helpers for libs/ui/win/text_win.c (#1343).
// DirectWrite's IDWriteTextAnalyzer::AnalyzeBidi computes resolved UAX #9 levels,
// and GetGlyphs returns glyphs in logical (reading) order with advanceOffset along
// the run's advance direction. These helpers detect bidi text, pick the UAX #9 P2/P3
// paragraph direction, split level runs, convert RTL advanceOffset, and apply UAX #9
// L2 in-place reordering into visual left-to-right order. No Win32 headers.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Conservative superset of UAX #9 R, AL, AN, and explicit bidi format scalars
// (matching libs/ui/field_offsets.blood).
static inline bool ui_win_cp_needs_bidi(uint32_t cp) {
    if (cp < 0x0590u) return false;
    if (cp <= 0x08FFu) return true;
    if (cp == 0x200Fu) return true;
    if (cp >= 0x202Au && cp <= 0x202Eu) return true;
    if (cp >= 0x2066u && cp <= 0x2069u) return true;
    if (cp >= 0xFB1Du && cp <= 0xFDFFu) return true;
    if (cp >= 0xFE70u && cp <= 0xFEFEu) return true;
    if (cp >= 0x10800u && cp <= 0x10FFFu) return true;
    if (cp >= 0x1E800u && cp <= 0x1EFFFu) return true;
    return false;
}

static inline uint32_t ui_win_u16_next(const uint16_t *s, uint32_t len, uint32_t *io_pos) {
    uint32_t i = *io_pos;
    uint32_t u = (uint32_t)s[i++];
    if (u >= 0xD800u && u <= 0xDBFFu && i < len) {
        uint32_t lo = (uint32_t)s[i];
        if (lo >= 0xDC00u && lo <= 0xDFFFu) {
            i++;
            u = 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u);
        }
    }
    *io_pos = i;
    return u;
}

static inline bool ui_win_u16_has_bidi(const uint16_t *s, uint32_t len) {
    if (!s || len == 0u) return false;
    uint32_t i = 0u;
    while (i < len) {
        if (s[i] < 0x0590u) { i++; continue; }
        uint32_t cp = ui_win_u16_next(s, len, &i);
        if (ui_win_cp_needs_bidi(cp)) return true;
    }
    return false;
}

// Returns +1 for strong LTR (L), -1 for strong RTL (R/AL), 0 for weak/neutral/other.
static inline int ui_win_cp_strong_dir(uint32_t cp) {
    if (cp < 0x80u) {
        return ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) ? 1 : 0;
    }
    if (cp <= 0x00FFu) {
        if (cp == 0x00AAu || cp == 0x00B5u || cp == 0x00BAu ||
            (cp >= 0x00C0u && cp != 0x00D7u && cp != 0x00F7u)) return 1;
        return 0;
    }
    if (cp >= 0x0300u && cp <= 0x036Fu) return 0; // combining marks (NSM)
    if (cp < 0x0590u) return 1;                   // Latin Ext, Greek, Cyrillic, Armenian
    if (cp <= 0x05FFu) {
        // Hebrew combining marks (NSM) are skipped; letters and punctuation markers are R.
        if ((cp >= 0x0591u && cp <= 0x05BDu) || cp == 0x05BFu ||
            cp == 0x05C1u || cp == 0x05C2u || cp == 0x05C4u ||
            cp == 0x05C5u || cp == 0x05C7u) return 0;
        return -1;
    }
    if (cp <= 0x06FFu) {
        if (cp <= 0x0607u || cp == 0x0609u || cp == 0x060Au || cp == 0x060Cu ||
            cp == 0x060Eu || cp == 0x060Fu || (cp >= 0x0610u && cp <= 0x061Au) ||
            (cp >= 0x064Bu && cp <= 0x065Fu) || (cp >= 0x0660u && cp <= 0x066Cu) ||
            cp == 0x0670u || (cp >= 0x06D6u && cp <= 0x06EDu) ||
            (cp >= 0x06F0u && cp <= 0x06F9u)) return 0;
        return -1; // includes U+061C ALM and Arabic letters
    }
    if (cp <= 0x08FFu) {
        if (cp == 0x0711u || (cp >= 0x0730u && cp <= 0x074Au) ||
            (cp >= 0x07A6u && cp <= 0x07B0u) || (cp >= 0x07EBu && cp <= 0x07F3u) ||
            (cp >= 0x07F6u && cp <= 0x07F9u) || cp == 0x07FDu ||
            (cp >= 0x0816u && cp <= 0x082Du) || (cp >= 0x0859u && cp <= 0x085Bu) ||
            cp == 0x0890u || cp == 0x0891u || (cp >= 0x0898u && cp <= 0x089Fu) ||
            (cp >= 0x08CAu && cp <= 0x08FFu)) return 0;
        return -1;
    }
    if (cp == 0x200Eu) return 1;  // LRM
    if (cp == 0x200Fu) return -1; // RLM
    if (cp >= 0x2000u && cp <= 0x2BFFu) return 0; // punctuation, symbols, arrows, bidi controls
    if (cp >= 0xFB1Du && cp <= 0xFDFFu) {
        if (cp == 0xFB1Eu || cp == 0xFB29u || (cp >= 0xFD3Eu && cp <= 0xFD4Fu) ||
            cp == 0xFDFDu) return 0;
        return -1;
    }
    if (cp >= 0xFE00u && cp <= 0xFE6Fu) return 0;
    if (cp >= 0xFE70u && cp <= 0xFEFCu) return -1;
    if (cp >= 0x10800u && cp <= 0x10FFFu) return -1;
    if (cp >= 0x1E800u && cp <= 0x1EFFFu) return -1;
    if (cp >= 0x1F000u && cp <= 0x1FFFFu) return 0; // emoji/symbols (ON)
    if (cp >= 0x0900u && cp <= 0x1FFFu) return 1;   // Indic, Thai, Georgian, Ethiopic, etc.
    if (cp >= 0x3040u && cp <= 0x9FFFu) return 1;   // Kana, CJK
    if (cp >= 0xAC00u && cp <= 0xD7AFu) return 1;   // Hangul
    return 0;
}

// UAX #9 P2/P3: paragraph is RTL iff its first strong scalar is R or AL (default LTR).
static inline bool ui_win_u16_base_is_rtl(const uint16_t *s, uint32_t len) {
    if (!s || len == 0u) return false;
    uint32_t i = 0u;
    while (i < len) {
        uint32_t cp = ui_win_u16_next(s, len, &i);
        int d = ui_win_cp_strong_dir(cp);
        if (d != 0) return d < 0;
    }
    return false;
}

// Length of the maximal contiguous slice starting at `start` (at most `max_len`)
// that shares `levels[start]`.
static inline uint32_t ui_win_bidi_run_len(const uint8_t *levels, uint32_t start, uint32_t max_len) {
    if (!levels || max_len == 0u) return max_len;
    uint8_t lvl = levels[start];
    uint32_t n = 1u;
    while (n < max_len && levels[start + n] == lvl) n++;
    return n;
}

// Convert DWRITE_GLYPH_OFFSET.advanceOffset (positive in the run's advance direction,
// i.e. leftward for RTL) into a visual left-to-right x offset.
static inline float ui_win_bidi_glyph_dx(float advance_offset, bool is_rtl) {
    return is_rtl ? -advance_offset : advance_offset;
}

// UAX #9 L2: reorder logical-order `items[0..count)` (each `elem_size` bytes) and
// their resolved `levels[0..count)` in place into visual left-to-right order.
// `swap_tmp` must point to at least `elem_size` writable bytes.
static inline void ui_win_bidi_reorder_l2(
    void *items, size_t elem_size, uint8_t *levels, uint32_t count, void *swap_tmp
) {
    if (!items || !levels || !swap_tmp || elem_size == 0u || count < 2u) return;
    uint8_t max_lvl = 0u;
    uint8_t lowest_odd = 0xFFu;
    for (uint32_t i = 0u; i < count; i++) {
        uint8_t lv = levels[i];
        if (lv > max_lvl) max_lvl = lv;
        if ((lv & 1u) != 0u && lv < lowest_odd) lowest_odd = lv;
    }
    if (lowest_odd == 0xFFu) return;

    uint8_t *base = (uint8_t *)items;
    for (uint32_t lvl = max_lvl; lvl >= lowest_odd; lvl--) {
        uint32_t i = 0u;
        while (i < count) {
            if (levels[i] < lvl) { i++; continue; }
            uint32_t j = i + 1u;
            while (j < count && levels[j] >= lvl) j++;
            uint32_t lo = i, hi = j - 1u;
            while (lo < hi) {
                uint8_t *pa = base + (size_t)lo * elem_size;
                uint8_t *pb = base + (size_t)hi * elem_size;
                memcpy(swap_tmp, pa, elem_size);
                memcpy(pa, pb, elem_size);
                memcpy(pb, swap_tmp, elem_size);
                uint8_t tl = levels[lo];
                levels[lo] = levels[hi];
                levels[hi] = tl;
                lo++;
                hi--;
            }
            i = j;
        }
        if (lvl == 0u) break;
    }
}

// Record visual left-to-right [x0, x1] pixel spans for each UTF-16 cluster start
// from a visually reordered glyph array. `cl_x0` and `cl_x1` must have length
// `u16_len`; continuation code units inside a multi-unit cluster stay at -1.0f.
// Returns false on out-of-range, non-contiguous, NaN-advance, or missing leading
// cluster so the caller can defer to the portable fallback.
static inline bool ui_win_bidi_cluster_spans(
    const void *glyphs, size_t glyph_stride,
    size_t cluster_off, uint32_t cluster_mask, size_t adv_off,
    uint32_t glyph_count, uint32_t u16_len, float width_px,
    float *cl_x0, float *cl_x1
) {
    if (!glyphs || glyph_count == 0u || u16_len == 0u || !cl_x0 || !cl_x1 || !(width_px >= 0.0f)) {
        return false;
    }
    if (glyph_stride < cluster_off + sizeof(uint32_t) || glyph_stride < adv_off + sizeof(float)) {
        return false;
    }
    for (uint32_t u = 0u; u < u16_len; u++) {
        cl_x0[u] = -1.0f;
        cl_x1[u] = -1.0f;
    }
    const uint8_t *base = (const uint8_t *)glyphs;
    float pen = 0.0f;
    for (uint32_t g = 0u; g < glyph_count; ) {
        uint32_t cl = 0u;
        memcpy(&cl, base + (size_t)g * glyph_stride + cluster_off, sizeof(cl));
        cl &= cluster_mask;
        if (cl >= u16_len || cl_x0[cl] >= 0.0f) return false;
        float x0 = pen;
        if (x0 < 0.0f) x0 = 0.0f;
        if (x0 > width_px) x0 = width_px;
        for (;;) {
            float adv = 0.0f;
            memcpy(&adv, base + (size_t)g * glyph_stride + adv_off, sizeof(adv));
            if (!(adv == adv)) return false;
            pen += adv;
            g++;
            if (g >= glyph_count) break;
            uint32_t next_cl = 0u;
            memcpy(&next_cl, base + (size_t)g * glyph_stride + cluster_off, sizeof(next_cl));
            if ((next_cl & cluster_mask) != cl) break;
        }
        float x1 = pen;
        if (x1 < x0) x1 = x0;
        if (x1 > width_px) x1 = width_px;
        cl_x0[cl] = x0;
        cl_x1[cl] = x1;
    }
    return cl_x0[0] >= 0.0f;
}

// Map strictly increasing UTF-8 byte stops `bytes[0..count)` of validated UTF-8
// `text[0..text_len)` (`u16_len` UTF-16 code units) to visual caret x offsets in
// points using whole-line shaped cluster spans and resolved UAX #9 `levels`.
//
// Shaping the full line once avoids contextual Arabic width inversions (for
// example, final beh in a truncated prefix being wider than medial beh + final
// alef in the full word). Line ends and boundaries between different bidi
// levels take the edge of the lower-level (enclosing) run, matching
// libs/ui/field_offsets.blood. Stops strictly inside a multi-unit cluster (such
// as an Arabic lam-alef ligature) are split proportionally along the cluster's
// reading direction. Returns false on invalid stops or a cluster spanning a
// bidi level change.
static inline bool ui_win_bidi_caret_offsets(
    const uint8_t *text, uint64_t text_len, uint32_t u16_len,
    const uint8_t *levels, bool base_rtl,
    const float *cl_x0, const float *cl_x1,
    float width_px, float scale,
    const uint64_t *bytes, uint64_t count, float *out
) {
    if (!text || text_len == 0u || u16_len == 0u || !levels || !cl_x0 || !cl_x1
        || !bytes || !out || count == 0u || !(width_px >= 0.0f) || !(scale > 0.0f)
        || cl_x0[0] < 0.0f) {
        return false;
    }
    float total_pt = width_px / scale;
    uint32_t prev_c = 0u;
    uint32_t c_start = 0u;
    uint32_t c_end = 1u;
    while (c_end < u16_len && cl_x0[c_end] < 0.0f) {
        if (levels[c_end] != levels[c_start]) return false;
        c_end++;
    }

    uint64_t prev_b = 0u;
    uint64_t pos = 0u;
    uint32_t units = 0u;
    for (uint64_t i = 0u; i < count; i++) {
        uint64_t b = bytes[i];
        if (b > text_len || (i > 0u && b <= prev_b)) return false;
        if (b < text_len && (text[b] & 0xC0u) == 0x80u) return false;
        prev_b = b;
        while (pos < b) {
            uint8_t ch = text[pos++];
            if ((ch & 0xC0u) != 0x80u) units += (ch >= 0xF0u) ? 2u : 1u;
        }
        float x_px = 0.0f;
        if (units == 0u) {
            x_px = base_rtl ? width_px : 0.0f;
        } else if (units >= u16_len) {
            if (units > u16_len) return false;
            x_px = base_rtl ? 0.0f : width_px;
        } else {
            while (units >= c_end) {
                prev_c = c_start;
                c_start = c_end;
                c_end = c_start + 1u;
                while (c_end < u16_len && cl_x0[c_end] < 0.0f) {
                    if (levels[c_end] != levels[c_start]) return false;
                    c_end++;
                }
            }
            if (units == c_start) {
                uint8_t lv_prev = levels[prev_c];
                uint8_t lv_curr = levels[c_start];
                if (lv_prev < lv_curr) {
                    x_px = (lv_prev & 1u) != 0u ? cl_x0[prev_c] : cl_x1[prev_c];
                } else {
                    x_px = (lv_curr & 1u) != 0u ? cl_x1[c_start] : cl_x0[c_start];
                }
            } else {
                float frac = (float)(units - c_start) / (float)(c_end - c_start);
                float x0 = cl_x0[c_start];
                float x1 = cl_x1[c_start];
                x_px = (levels[c_start] & 1u) != 0u
                    ? (x1 - (x1 - x0) * frac)
                    : (x0 + (x1 - x0) * frac);
            }
        }
        float x_pt = x_px / scale;
        if (x_pt < 0.0f) x_pt = 0.0f;
        if (x_pt > total_pt) x_pt = total_pt;
        out[i] = x_pt;
    }
    return true;
}

typedef struct UiWinTruncSpan {
    uint32_t start;    // first kept visual glyph index (inclusive)
    uint32_t end;      // last kept visual glyph index (exclusive)
    float    kept_w;   // sum of advances in [start, end)
    bool     ell_left; // true when the ellipsis belongs on the visual left (RTL)
} UiWinTruncSpan;

// Choose the kept visual glyph slice [start, end) when a single shaped line
// (already in UAX #9 L2 visual left-to-right order) overflows its box and must
// fit within `avail_w` (box_w - ellipsis_adv).
// - LTR (`base_rtl == false`): keeps a prefix from the visual left [0, end) and
//   places the ellipsis on the right.
// - RTL (`base_rtl == true`): keeps whole trailing visual clusters from the
//   visual right [start, count) (the logical start of the RTL line, keeping
//   combining marks attached to their base glyph) and places the ellipsis on
//   the left.
static inline UiWinTruncSpan ui_win_bidi_truncate_span(
    const void *glyphs, size_t glyph_stride,
    size_t cluster_off, uint32_t cluster_mask, size_t adv_off,
    uint32_t count, float avail_w, bool base_rtl
) {
    UiWinTruncSpan out = {
        .start = base_rtl ? count : 0u,
        .end = base_rtl ? count : 0u,
        .kept_w = 0.0f,
        .ell_left = base_rtl,
    };
    if (!glyphs || count == 0u || !(avail_w > 0.0f)) return out;
    if (glyph_stride < cluster_off + sizeof(uint32_t) || glyph_stride < adv_off + sizeof(float)) {
        return out;
    }
    const uint8_t *base = (const uint8_t *)glyphs;
    if (!base_rtl) {
        uint32_t keep = 0u;
        float w = 0.0f;
        while (keep < count) {
            float adv = 0.0f;
            memcpy(&adv, base + (size_t)keep * glyph_stride + adv_off, sizeof(adv));
            if (!(w + adv <= avail_w)) break;
            w += adv;
            keep++;
        }
        out.start = 0u;
        out.end = keep;
        out.kept_w = w;
        return out;
    }
    uint32_t start = count;
    float w = 0.0f;
    while (start > 0u) {
        uint32_t cl = 0u;
        memcpy(&cl, base + (size_t)(start - 1u) * glyph_stride + cluster_off, sizeof(cl));
        cl &= cluster_mask;
        uint32_t j = start;
        float cw = 0.0f;
        while (j > 0u) {
            uint32_t prev_cl = 0u;
            memcpy(&prev_cl, base + (size_t)(j - 1u) * glyph_stride + cluster_off, sizeof(prev_cl));
            if ((prev_cl & cluster_mask) != cl) break;
            float adv = 0.0f;
            memcpy(&adv, base + (size_t)(j - 1u) * glyph_stride + adv_off, sizeof(adv));
            cw += adv;
            j--;
        }
        if (!(w + cw <= avail_w)) break;
        w += cw;
        start = j;
    }
    out.start = start;
    out.end = count;
    out.kept_w = w;
    return out;
}
