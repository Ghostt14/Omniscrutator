// Shared color-emoji helpers for Linux (icon_linux.c, text_linux.c, text_linux_fallback.c).
// Supports bitmap strikes (CBDT/sbix via FreeType BGRA) and scalable color fonts
// (COLRv0/COLRv1 via Cairo's FreeType backend, with Cairo owning its own FT_Face).
#pragma once

#include <cairo.h>
#if CAIRO_HAS_FT_FONT
#include <cairo-ft.h>
#endif
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// Select a fixed bitmap strike for non-scalable fonts (returning target_px / strike_ppem in
// *out_bitmap_scale), or set the character size on scalable fonts (scale 1.0f).
static inline bool sb_emoji_select_ft_size(FT_Face face, float target_px, float *out_bitmap_scale) {
    if (out_bitmap_scale) *out_bitmap_scale = 1.0f;
    if (!face) return false;
    if (!FT_IS_SCALABLE(face) && face->num_fixed_sizes > 0) {
        int best = 0;
        float best_ppem = 0.0f;
        int largest = 0;
        float largest_ppem = 0.0f;
        for (int i = 0; i < face->num_fixed_sizes; i++) {
            float ppem = (float)face->available_sizes[i].y_ppem / 64.0f;
            if (!(ppem > 0.0f)) ppem = (float)face->available_sizes[i].height;
            if (ppem > largest_ppem) { largest_ppem = ppem; largest = i; }
            if (ppem >= target_px && (best_ppem == 0.0f || ppem < best_ppem)) {
                best_ppem = ppem;
                best = i;
            }
        }
        int pick = (best_ppem > 0.0f) ? best : largest;
        float pick_ppem = (best_ppem > 0.0f) ? best_ppem : largest_ppem;
        if (FT_Select_Size(face, pick) != 0) return false;
        if (out_bitmap_scale && pick_ppem > 0.0f && target_px > 0.0f) {
            *out_bitmap_scale = target_px / pick_ppem;
        }
        return true;
    }
    FT_F26Dot6 sz = (FT_F26Dot6)lroundf(fmaxf(1.0f, target_px) * 64.0f);
    return FT_Set_Char_Size(face, 0, sz, 72, 72) == 0;
}

// Create a Cairo font face from a file path so Cairo manages its own FT_Library and FT_Face
// lifetime independently of the caller's FT_Library (safe with Cairo's scaled-font cache).
static inline cairo_font_face_t *sb_emoji_cairo_face_from_file(const char *path, int face_index) {
#if CAIRO_HAS_FT_FONT
    if (!path || !path[0]) return NULL;
    FcPattern *pat = FcPatternCreate();
    if (!pat) return NULL;
    FcPatternAddString(pat, FC_FILE, (const FcChar8 *)path);
    FcPatternAddInteger(pat, FC_INDEX, face_index >= 0 ? face_index : 0);
    FcPatternAddBool(pat, FC_COLOR, FcTrue);
    cairo_font_face_t *cf = cairo_ft_font_face_create_for_pattern(pat);
    FcPatternDestroy(pat);
    if (!cf || cairo_font_face_status(cf) != CAIRO_STATUS_SUCCESS) {
        if (cf) cairo_font_face_destroy(cf);
        return NULL;
    }
    return cf;
#else
    (void)path;
    (void)face_index;
    return NULL;
#endif
}

static inline bool sb_emoji_surface_has_ink(cairo_surface_t *surf, uint32_t w, uint32_t h) {
    if (!surf) return false;
    cairo_surface_flush(surf);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) return false;
    const uint8_t *data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    if (!data || stride < (int)(w * 4u)) return false;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = data + (size_t)y * (size_t)stride;
        for (uint32_t x = 0; x < w; x++) {
            if (row[x * 4u + 3u] != 0u) return true;
        }
    }
    return false;
}

// Render a single glyph from a scalable color font (e.g. COLRv0/COLRv1) centered into an
// empty (px_w x px_h) ARGB32 surface. Returns true only when non-transparent ink was drawn.
static inline bool sb_emoji_draw_cairo_glyph(
    cairo_font_face_t *cf, cairo_t *cr, cairo_surface_t *surf,
    uint32_t gid, uint32_t px_w, uint32_t px_h, double fill_frac
) {
#if CAIRO_HAS_FT_FONT
    if (!cf || !cr || !surf || gid == 0u || px_w == 0u || px_h == 0u) return false;
    double base_px = fmin((double)px_w, (double)px_h) * fill_frac;
    if (!(base_px >= 1.0)) return false;

    cairo_save(cr);
    cairo_set_font_face(cr, cf);
    cairo_font_options_t *opts = cairo_font_options_create();
    if (opts) {
#if CAIRO_VERSION >= CAIRO_VERSION_ENCODE(1, 17, 8)
        cairo_font_options_set_color_mode(opts, CAIRO_COLOR_MODE_COLOR);
#endif
        cairo_set_font_options(cr, opts);
        cairo_font_options_destroy(opts);
    }
    // Foreground color used by COLR palette index 0xFFFF (and monochrome outline glyphs).
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
    cairo_set_font_size(cr, base_px);

    cairo_glyph_t g = { .index = (unsigned long)gid, .x = 0.0, .y = 0.0 };
    cairo_text_extents_t ext;
    cairo_glyph_extents(cr, &g, 1, &ext);

    if (ext.width > 0.0 && ext.height > 0.0 && isfinite(ext.width) && isfinite(ext.height)) {
        double sc = fmin((double)px_w / ext.width, (double)px_h / ext.height) * fill_frac;
        if (isfinite(sc) && sc > 0.0 && sc < 1.0) {
            cairo_set_font_size(cr, base_px * sc);
            cairo_glyph_extents(cr, &g, 1, &ext);
        }
        g.x = ((double)px_w - ext.width) * 0.5 - ext.x_bearing;
        g.y = ((double)px_h - ext.height) * 0.5 - ext.y_bearing;
    } else {
        cairo_font_extents_t fext;
        cairo_font_extents(cr, &fext);
        double adv = (ext.x_advance > 0.0 && isfinite(ext.x_advance)) ? ext.x_advance : base_px;
        double fh = (fext.ascent + fext.descent > 0.0) ? (fext.ascent + fext.descent) : base_px;
        double asc = (fext.ascent > 0.0) ? fext.ascent : base_px * 0.8;
        g.x = ((double)px_w - adv) * 0.5;
        g.y = ((double)px_h - fh) * 0.5 + asc;
    }

    cairo_show_glyphs(cr, &g, 1);
    bool ok = cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    cairo_restore(cr);
    return ok && sb_emoji_surface_has_ink(surf, px_w, px_h);
#else
    (void)cf; (void)cr; (void)surf; (void)gid; (void)px_w; (void)px_h; (void)fill_frac;
    return false;
#endif
}

// Draw a color-font glyph into an empty (px_w x px_h) ARGB32 surface. Prefers FreeType's
// BGRA bitmap path for CBDT/sbix strikes, then falls back to Cairo for COLRv0/COLRv1.
static inline bool sb_emoji_draw_glyph(
    FT_Face face, cairo_font_face_t *cf, cairo_t *cr, cairo_surface_t *surf,
    uint32_t gid, uint32_t px_w, uint32_t px_h, double fill_frac
) {
    if (!face || !cr || gid == 0u || px_w == 0u || px_h == 0u) return false;
    if (FT_Load_Glyph(face, (FT_UInt)gid, FT_LOAD_COLOR) == 0 &&
        FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) == 0) {
        FT_Bitmap *bm = &face->glyph->bitmap;
        if (bm->pixel_mode == FT_PIXEL_MODE_BGRA && bm->buffer &&
            bm->width > 0u && bm->rows > 0u && bm->pitch > 0) {
            cairo_surface_t *src = cairo_image_surface_create_for_data(
                bm->buffer, CAIRO_FORMAT_ARGB32, (int)bm->width, (int)bm->rows, bm->pitch
            );
            if (!src || cairo_surface_status(src) != CAIRO_STATUS_SUCCESS) {
                if (src) cairo_surface_destroy(src);
                return false;
            }
            double sc = fmin((double)px_w / (double)bm->width, (double)px_h / (double)bm->rows) * fill_frac;
            double ox = ((double)px_w - (double)bm->width * sc) * 0.5;
            double oy = ((double)px_h - (double)bm->rows * sc) * 0.5;
            cairo_save(cr);
            cairo_translate(cr, ox, oy);
            cairo_scale(cr, sc, sc);
            cairo_set_source_surface(cr, src, 0, 0);
            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
            cairo_paint(cr);
            cairo_restore(cr);
            cairo_surface_destroy(src);
            return true;
        }
    }
    if (cf && FT_HAS_COLOR(face)) {
        return sb_emoji_draw_cairo_glyph(cf, cr, surf, gid, px_w, px_h, fill_frac);
    }
    return false;
}

// Convert premultiplied CAIRO_FORMAT_ARGB32 (little-endian BGRA) to R8 glyph-atlas coverage.
// Keeps a 25% alpha floor so dark emoji stay visible while preserving luminance contrast.
static inline void sb_emoji_bgra_to_r8(
    const uint8_t *bgra, int stride, uint32_t w, uint32_t h,
    uint8_t *dst, uint32_t dst_stride
) {
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *srow = bgra + (size_t)y * (size_t)stride;
        uint8_t *drow = dst + (size_t)y * (size_t)dst_stride;
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = srow + x * 4u;
            uint32_t a = p[3];
            if (a == 0u) { drow[x] = 0u; continue; }
            uint32_t luma_pm = (54u * (uint32_t)p[2] + 183u * (uint32_t)p[1] + 19u * (uint32_t)p[0]) >> 8;
            if (luma_pm > a) luma_pm = a;
            uint32_t cov = (a + 3u * luma_pm + 2u) >> 2;
            drow[x] = (uint8_t)(cov > 255u ? 255u : cov);
        }
    }
}