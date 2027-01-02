// HarfBuzz shaping with contiguous fallback-font sub-run re-shaping (included by text_linux.c).
// Keeping missing clusters together and shaping them with the fallback font preserves OpenType
// GSUB/GPOS (Thai vowel/tone marks, Devanagari reordering and conjuncts, Hangul Jamo composition)
// instead of decoding each glyph's level-0 cluster offset back to its base character.
#pragma once

struct SbShapedGlyph {
    FontSlot *font;
    uint32_t  gid;
    uint32_t  cluster;
    uint32_t  builtin_cp;
    float     x_adv;
    float     x_off;
    float     y_off;
};

typedef struct {
    const SbShapedGlyph       *items;
    const hb_glyph_info_t     *fast_info;
    const hb_glyph_position_t *fast_pos;
    uint32_t                   count;
    hb_direction_t             dir;
    float                      total_w_px;
} SbShapedRun;

static inline SbShapedGlyph sb_shaped_at(const SbShapedRun *r, FontSlot *primary, uint32_t i) {
    if (r->fast_info) {
        return (SbShapedGlyph){
            .font = primary,
            .gid = r->fast_info[i].codepoint,
            .cluster = r->fast_info[i].cluster,
            .builtin_cp = 0u,
            .x_adv = (float)r->fast_pos[i].x_advance / 64.0f,
            .x_off = (float)r->fast_pos[i].x_offset / 64.0f,
            .y_off = (float)r->fast_pos[i].y_offset / 64.0f,
        };
    }
    return r->items[i];
}

static inline uint32_t sb_utf8_next(const uint8_t *s, uint32_t end, uint32_t *io_i) {
    uint32_t i = *io_i;
    if (i >= end) return 0u;
    uint8_t c = s[i];
    if (c < 0x80u) { *io_i = i + 1u; return c; }
    if ((c & 0xE0u) == 0xC0u && i + 1u < end && (s[i + 1u] & 0xC0u) == 0x80u) {
        *io_i = i + 2u;
        return ((uint32_t)(c & 0x1Fu) << 6) | (s[i + 1u] & 0x3Fu);
    }
    if ((c & 0xF0u) == 0xE0u && i + 2u < end &&
        (s[i + 1u] & 0xC0u) == 0x80u && (s[i + 2u] & 0xC0u) == 0x80u) {
        *io_i = i + 3u;
        return ((uint32_t)(c & 0x0Fu) << 12) | ((uint32_t)(s[i + 1u] & 0x3Fu) << 6) | (s[i + 2u] & 0x3Fu);
    }
    if ((c & 0xF8u) == 0xF0u && i + 3u < end &&
        (s[i + 1u] & 0xC0u) == 0x80u && (s[i + 2u] & 0xC0u) == 0x80u && (s[i + 3u] & 0xC0u) == 0x80u) {
        *io_i = i + 4u;
        return ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(s[i + 1u] & 0x3Fu) << 12) |
               ((uint32_t)(s[i + 2u] & 0x3Fu) << 6) | (s[i + 3u] & 0x3Fu);
    }
    *io_i = i + 1u;
    return c;
}

static inline bool sb_text_is_ignorable_cp(uint32_t cp) {
    return cp == 0x200Cu || cp == 0x200Du || (cp >= 0xFE00u && cp <= 0xFE0Fu);
}

static inline bool sb_text_is_neutral_script(hb_script_t sc) {
    return sc == HB_SCRIPT_INVALID || sc == HB_SCRIPT_COMMON ||
           sc == HB_SCRIPT_INHERITED || sc == HB_SCRIPT_UNKNOWN;
}

static bool sb_text_span_is_ignorable(const uint8_t *utf8, uint32_t lo, uint32_t hi) {
    if (lo >= hi) return false;
    for (uint32_t p = lo; p < hi; ) {
        if (!sb_text_is_ignorable_cp(sb_utf8_next(utf8, hi, &p))) return false;
    }
    return true;
}

static hb_script_t sb_text_span_script(const uint8_t *utf8, uint32_t lo, uint32_t hi) {
    hb_unicode_funcs_t *uf = hb_unicode_funcs_get_default();
    for (uint32_t p = lo; p < hi; ) {
        hb_script_t sc = hb_unicode_script(uf, sb_utf8_next(utf8, hi, &p));
        if (!sb_text_is_neutral_script(sc)) return sc;
    }
    return HB_SCRIPT_COMMON;
}

static bool sb_text_font_covers_span(const FontSlot *fs, const uint8_t *utf8, uint32_t lo, uint32_t hi) {
    if (!fs || !fs->ft_face || lo >= hi) return false;
    bool saw_visible = false;
    for (uint32_t p = lo; p < hi; ) {
        uint32_t cp = sb_utf8_next(utf8, hi, &p);
        if (sb_text_is_ignorable_cp(cp)) continue;
        if (FT_Get_Char_Index(fs->ft_face, cp) == 0u) return false;
        saw_visible = true;
    }
    return saw_visible;
}

static FontSlot *sb_text_pick_cluster_font(
    Gui2LinuxText *t, FontSlot *primary, FontSlot *fb,
    FontSlot *hint, hb_script_t hint_script, hb_script_t c_script,
    uint16_t size_milli, float scale,
    const uint8_t *utf8, uint32_t lo, uint32_t hi
) {
    // Keep an active script run in one fallback font and skip repeated Fontconfig lookups.
    bool same_script = !sb_text_is_neutral_script(c_script) && c_script == hint_script;
    if (same_script && sb_text_font_covers_span(hint, utf8, lo, hi)) return hint;
    if (sb_text_font_covers_span(fb, utf8, lo, hi)) return fb;
    if (!same_script && sb_text_font_covers_span(hint, utf8, lo, hi)) return hint;
    uint32_t first_cp = 0u;
    for (uint32_t p = lo; p < hi; ) {
        uint32_t cp = sb_utf8_next(utf8, hi, &p);
        if (sb_text_is_ignorable_cp(cp)) continue;
        if (first_cp == 0u) first_cp = cp;
        if (FT_Get_Char_Index(primary->ft_face, cp) == 0u) {
            FontSlot *ds = resolve_dyn_fallback(t, cp, size_milli, scale, NULL);
            if (ds && sb_text_font_covers_span(ds, utf8, lo, hi)) return ds;
        }
    }
    if (first_cp != 0u && FT_Get_Char_Index(primary->ft_face, first_cp) != 0u) {
        FontSlot *ds = resolve_dyn_fallback(t, first_cp, size_milli, scale, NULL);
        if (ds && sb_text_font_covers_span(ds, utf8, lo, hi)) return ds;
    }
    return NULL;
}

static bool sb_text_shaped_push(Gui2LinuxText *t, uint32_t *io_n, SbShapedGlyph g) {
    uint32_t n = *io_n;
    if (n >= t->shaped_cap) {
        uint32_t ncap = t->shaped_cap ? t->shaped_cap * 2u : 64u;
        if (ncap <= n) return false;
        SbShapedGlyph *nb = (SbShapedGlyph *)realloc(t->shaped, (size_t)ncap * sizeof(SbShapedGlyph));
        if (!nb) return false;
        t->shaped = nb;
        t->shaped_cap = ncap;
    }
    t->shaped[n] = g;
    *io_n = n + 1u;
    return true;
}

static float sb_text_ft_glyph_adv(FontSlot *fs, uint32_t gid) {
    if (!fs || !fs->ft_face) return 0.0f;
    sb_text_activate_slot(&fs->face);
    FT_Int32 flags = fs->is_color ? FT_LOAD_COLOR : (FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT);
    if (FT_Load_Glyph(fs->ft_face, gid, flags) == 0) {
        float sc = (fs->bitmap_scale > 0.0f) ? fs->bitmap_scale : 1.0f;
        return ((float)fs->ft_face->glyph->advance.x / 64.0f) * sc;
    }
    return 0.0f;
}

static float sb_text_flush_fallback(
    Gui2LinuxText *t, uint32_t *io_n,
    FontSlot **io_fs, hb_script_t *io_script,
    const uint8_t *utf8, uint32_t len, uint32_t lo, uint32_t hi,
    hb_direction_t outer_dir
) {
    FontSlot *fs = *io_fs;
    hb_script_t script = *io_script;
    *io_fs = NULL;
    *io_script = HB_SCRIPT_INVALID;
    if (!fs || hi <= lo || !t->hb_fb_buf) return 0.0f;
    hb_buffer_clear_contents(t->hb_fb_buf);
    hb_buffer_add_utf8(t->hb_fb_buf, (const char *)utf8, (int)len, lo, (int)(hi - lo));
    if (!sb_text_is_neutral_script(script)) {
        hb_buffer_set_script(t->hb_fb_buf, script);
    }
    if (outer_dir != HB_DIRECTION_INVALID) {
        hb_buffer_set_direction(t->hb_fb_buf, outer_dir);
    }
    hb_buffer_guess_segment_properties(t->hb_fb_buf);
    hb_shape(sb_text_shape_font(&fs->face), t->hb_fb_buf, NULL, 0u);
    unsigned int fn = 0u;
    hb_glyph_info_t *fi = hb_buffer_get_glyph_infos(t->hb_fb_buf, &fn);
    hb_glyph_position_t *fp = hb_buffer_get_glyph_positions(t->hb_fb_buf, &fn);
    float sc = (fs->bitmap_scale > 0.0f) ? fs->bitmap_scale : 1.0f;
    float adv = 0.0f;
    for (unsigned int k = 0u; k < fn; k++) {
        float xa = ((float)fp[k].x_advance / 64.0f) * sc;
        SbShapedGlyph g = {
            .font = fs, .gid = fi[k].codepoint, .cluster = fi[k].cluster,
            .x_adv = xa, .x_off = ((float)fp[k].x_offset / 64.0f) * sc, .y_off = ((float)fp[k].y_offset / 64.0f) * sc,
        };
        if (sb_text_shaped_push(t, io_n, g)) adv += xa;
    }
    return adv;
}

// Per-codepoint fallback when no single font covers an entire cluster (e.g. built-in keycap
// symbols or a base glyph paired with an unsupported modifier). Walks each codepoint in
// [lo, hi) so a trailing mark or modifier never repeats the base character.
static float sb_text_emit_split_cluster(
    Gui2LinuxText *t, uint32_t *io_n, FontSlot *fs, FontSlot *fb,
    uint16_t size_milli, float scale, const uint8_t *utf8, uint32_t lo, uint32_t hi
) {
    float adv = 0.0f;
    float em_px = (float)(fs->key >> 8) / 4.0f;
    for (uint32_t p = lo; p < hi; ) {
        uint32_t cp = sb_utf8_next(utf8, hi, &p);
        if (sb_text_is_ignorable_cp(cp)) continue;
        SbShapedGlyph g = { .font = fs, .gid = 0u, .cluster = lo };
        FT_UInt gid = FT_Get_Char_Index(fs->ft_face, cp);
        if (gid != 0u) {
            g.gid = gid;
            g.x_adv = sb_text_ft_glyph_adv(fs, gid);
        } else if (fb && (gid = FT_Get_Char_Index(fb->ft_face, cp)) != 0u) {
            g.font = fb;
            g.gid = gid;
            g.x_adv = sb_text_ft_glyph_adv(fb, gid);
        } else {
            FontSlot *ds = resolve_dyn_fallback(t, cp, size_milli, scale, &gid);
            if (ds) {
                g.font = ds;
                g.gid = gid;
                g.x_adv = sb_text_ft_glyph_adv(ds, gid);
            } else if (sb_text_has_builtin_symbol(cp)) {
                g.builtin_cp = cp;
                g.x_adv = sb_text_builtin_symbol_advance(cp, em_px);
            } else {
                g.x_adv = sb_text_ft_glyph_adv(fs, 0u);
            }
        }
        if (sb_text_shaped_push(t, io_n, g)) adv += g.x_adv;
    }
    return adv;
}

#include "text_linux_bidi.h"

static float sb_text_shape_segment(
    Gui2LinuxText *t, FontSlot *fs, FontSlot **io_fb, bool *io_fb_tried,
    uint16_t size_milli, float scale,
    const uint8_t *utf8, uint32_t len, uint32_t seg_lo, uint32_t seg_hi,
    hb_direction_t seg_dir, uint32_t *io_n, SbShapedRun *fast_out
) {
    if (seg_hi <= seg_lo) return 0.0f;
    hb_buffer_clear_contents(t->hb_buf);
    hb_buffer_add_utf8(t->hb_buf, (const char *)utf8, (int)len, seg_lo, (int)(seg_hi - seg_lo));
    if (seg_dir != HB_DIRECTION_INVALID) hb_buffer_set_direction(t->hb_buf, seg_dir);
    hb_buffer_guess_segment_properties(t->hb_buf);
    hb_feature_t tnum = { HB_TAG('t', 'n', 'u', 'm'), 1u, HB_FEATURE_GLOBAL_START, HB_FEATURE_GLOBAL_END };
    hb_shape(sb_text_shape_font(&fs->face), t->hb_buf, fs->tnum ? &tnum : NULL, fs->tnum ? 1u : 0u);
    unsigned int count = 0u;
    hb_glyph_info_t *info = hb_buffer_get_glyph_infos(t->hb_buf, &count);
    hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(t->hb_buf, &count);
    hb_direction_t dir = hb_buffer_get_direction(t->hb_buf);

    bool has_missing = false;
    float adv = 0.0f;
    for (unsigned int i = 0u; i < count; i++) {
        if (info[i].codepoint == 0u) { has_missing = true; break; }
        adv += (float)pos[i].x_advance / 64.0f;
    }
    if (!has_missing) {
        if (fast_out) {
            *fast_out = (SbShapedRun){ .fast_info = info, .fast_pos = pos, .count = count, .dir = dir, .total_w_px = adv };
            return adv;
        }
        if (io_n) {
            for (unsigned int i = 0u; i < count; i++) {
                SbShapedGlyph g = {
                    .font = fs, .gid = info[i].codepoint, .cluster = info[i].cluster,
                    .x_adv = (float)pos[i].x_advance / 64.0f,
                    .x_off = (float)pos[i].x_offset / 64.0f,
                    .y_off = (float)pos[i].y_offset / 64.0f,
                };
                (void)sb_text_shaped_push(t, io_n, g);
            }
        }
        return adv;
    }

    // Resolve the static fallback slot only when a glyph is missing from the primary font.
    // FONT_SLOTS (96) > 1 + 1 + DYN_FB_MAX (16), so this cannot evict fs or earlier run slots.
    if (!*io_fb_tried) {
        *io_fb = get_font(t, size_milli, 0u, scale, true);
        *io_fb_tried = true;
    }
    FontSlot *fb = *io_fb;
    bool rtl = (dir == HB_DIRECTION_RTL);
    uint32_t n = io_n ? *io_n : 0u;
    adv = 0.0f;
    FontSlot *pend_fs = NULL, *last_fb = NULL;
    hb_script_t pend_script = HB_SCRIPT_INVALID, last_script = HB_SCRIPT_INVALID;
    uint32_t pend_lo = 0u, pend_hi = 0u;

    for (unsigned int i = 0u; i < count; ) {
        uint32_t c_lo = info[i].cluster;
        unsigned int j = i;
        bool missing = false;
        while (j < count && info[j].cluster == c_lo) {
            if (info[j].codepoint == 0u) missing = true;
            j++;
        }
        uint32_t c_hi = rtl ? ((i > 0u) ? info[i - 1u].cluster : seg_hi)
                            : ((j < count) ? info[j].cluster : seg_hi);
        if (c_lo < seg_lo) c_lo = seg_lo;
        if (c_lo > seg_hi) c_lo = seg_hi;
        if (c_hi <= c_lo || c_hi > seg_hi) c_hi = seg_hi;

        if (!missing) {
            bool adj = pend_fs && (rtl ? (c_hi == pend_lo) : (c_lo == pend_hi));
            if (adj && sb_text_span_is_ignorable(utf8, c_lo, c_hi)) {
                if (rtl) pend_lo = c_lo; else pend_hi = c_hi;
                i = j;
                continue;
            }
            adv += sb_text_flush_fallback(t, &n, &pend_fs, &pend_script, utf8, len, pend_lo, pend_hi, dir);
            for (unsigned int k = i; k < j; k++) {
                float xa = (float)pos[k].x_advance / 64.0f;
                SbShapedGlyph g = {
                    .font = fs, .gid = info[k].codepoint, .cluster = info[k].cluster,
                    .x_adv = xa, .x_off = (float)pos[k].x_offset / 64.0f, .y_off = (float)pos[k].y_offset / 64.0f,
                };
                if (sb_text_shaped_push(t, &n, g)) adv += xa;
            }
            i = j;
            continue;
        }

        hb_script_t c_script = sb_text_span_script(utf8, c_lo, c_hi);
        FontSlot *cfs = sb_text_pick_cluster_font(t, fs, fb, last_fb, last_script, c_script,
                                                  size_milli, scale, utf8, c_lo, c_hi);
        if (cfs) {
            bool adj = rtl ? (c_hi == pend_lo) : (c_lo == pend_hi);
            bool compat = (pend_script == c_script) ||
                          sb_text_is_neutral_script(pend_script) ||
                          sb_text_is_neutral_script(c_script);
            if (pend_fs == cfs && adj && compat) {
                if (rtl) pend_lo = c_lo; else pend_hi = c_hi;
                if (sb_text_is_neutral_script(pend_script) && !sb_text_is_neutral_script(c_script)) {
                    pend_script = c_script;
                }
            } else {
                adv += sb_text_flush_fallback(t, &n, &pend_fs, &pend_script, utf8, len, pend_lo, pend_hi, dir);
                pend_fs = cfs;
                pend_script = c_script;
                pend_lo = c_lo;
                pend_hi = c_hi;
            }
            last_fb = cfs;
            if (!sb_text_is_neutral_script(c_script)) last_script = c_script;
        } else {
            adv += sb_text_flush_fallback(t, &n, &pend_fs, &pend_script, utf8, len, pend_lo, pend_hi, dir);
            adv += sb_text_emit_split_cluster(t, &n, fs, fb, size_milli, scale, utf8, c_lo, c_hi);
        }
        i = j;
    }
    adv += sb_text_flush_fallback(t, &n, &pend_fs, &pend_script, utf8, len, pend_lo, pend_hi, dir);

    if (io_n) *io_n = n;
    if (fast_out) *fast_out = (SbShapedRun){ .items = t->shaped, .count = n, .dir = dir, .total_w_px = adv };
    return adv;
}

static float sb_text_shape_run(
    Gui2LinuxText *t, FontSlot *fs, FontSlot *fb, uint16_t size_milli, float scale,
    const uint8_t *utf8, uint32_t len, SbShapedRun *out
) {
    SbBidiRun stack_runs[SB_BIDI_STACK_RUNS];
    SbBidiRun *runs = NULL, *heap_runs = NULL;
    uint8_t base = 0u;
    bool fb_tried = (fb != NULL);
    uint32_t nruns = sb_bidi_visual_runs(utf8, len, stack_runs, &runs, &heap_runs, &base);
    if (nruns == 0u) {
        return sb_text_shape_segment(t, fs, &fb, &fb_tried, size_milli, scale, utf8, len,
                                     0u, len, HB_DIRECTION_LTR, NULL, out);
    }
    hb_direction_t base_dir = base ? HB_DIRECTION_RTL : HB_DIRECTION_LTR;
    if (nruns == 1u) {
        hb_direction_t d = (runs[0].level & 1u) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR;
        free(heap_runs);
        float adv = sb_text_shape_segment(t, fs, &fb, &fb_tried, size_milli, scale, utf8, len,
                                          0u, len, d, NULL, out);
        if (out) out->dir = base_dir;
        return adv;
    }
    uint32_t n = 0u;
    float total = 0.0f;
    for (uint32_t r = 0u; r < nruns; r++) {
        hb_direction_t d = (runs[r].level & 1u) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR;
        total += sb_text_shape_segment(t, fs, &fb, &fb_tried, size_milli, scale, utf8, len,
                                       runs[r].lo, runs[r].hi, d, &n, NULL);
    }
    free(heap_runs);
    if (out) *out = (SbShapedRun){ .items = t->shaped, .count = n, .dir = base_dir, .total_w_px = total };
    return total;
}
