// Built-in Cairo A8 vector fallback for keycap/UI symbols missing from all installed fonts,
// plus per-codepoint Fontconfig lookup so distros without DejaVu/Noto Symbols never draw tofu.
#define _POSIX_C_SOURCE 200809L
#include "gui2_linux.h"
#include "emoji_linux.h"
#include <cairo.h>
#include <fontconfig/fontconfig.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool sb_text_has_builtin_symbol(uint32_t cp);

// Read FC_INDEX from a matched Fontconfig pattern (for .ttc collections and variable-font
// named instances), defaulting to 0 and clamping negative values so FT_New_Face opens a face.
int sb_text_fc_read_face_index(const FcPattern *pat) {
    int idx = 0;
    if (!pat || FcPatternGetInteger(pat, FC_INDEX, 0, &idx) != FcResultMatch || idx < 0) return 0;
    return idx;
}

// Intern a (path, face_index) fallback face into a fixed-capacity table, returning its slot or -1.
int8_t sb_text_dyn_fb_intern(char (*paths)[512], int *indices, uint32_t *io_count, uint32_t cap,
                             const char *path, int face_index) {
    if (!paths || !indices || !io_count || !path || !path[0] || cap > 127u) return -1;
    if (face_index < 0) face_index = 0;
    uint32_t n = *io_count;
    for (uint32_t i = 0; i < n; i++) {
        if (indices[i] == face_index && strcmp(paths[i], path) == 0) return (int8_t)i;
    }
    if (n >= cap) return -1;
    snprintf(paths[n], sizeof(paths[n]), "%s", path);
    indices[n] = face_index;
    *io_count = n + 1u;
    return (int8_t)n;
}

static bool fc_find_for_cp_pass(uint32_t cp, bool want_color, char *out, size_t out_sz, int *out_face_index) {
    FcPattern *pat = FcPatternCreate();
    FcCharSet *cs = FcCharSetCreate();
    if (!pat || !cs) {
        if (cs) FcCharSetDestroy(cs);
        if (pat) FcPatternDestroy(pat);
        return false;
    }
    FcCharSetAddChar(cs, (FcChar32)cp);
    FcPatternAddCharSet(pat, FC_CHARSET, cs);
    if (want_color) {
        FcPatternAddBool(pat, FC_COLOR, FcTrue);
    } else {
        FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
        FcPatternAddBool(pat, FC_COLOR, FcFalse);
    }
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    FcPattern *m = FcFontMatch(NULL, pat, &res);
    bool ok = false;
    if (m) {
        FcCharSet *mcs = NULL;
        FcChar8 *file = NULL;
        FcBool is_color = FcFalse;
        (void)FcPatternGetBool(m, FC_COLOR, 0, &is_color);
        if ((want_color || !is_color) &&
            FcPatternGetCharSet(m, FC_CHARSET, 0, &mcs) == FcResultMatch && mcs &&
            FcCharSetHasChar(mcs, (FcChar32)cp) &&
            FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch && file) {
            snprintf(out, out_sz, "%s", (const char *)file);
            if (out_face_index) *out_face_index = sb_text_fc_read_face_index(m);
            ok = true;
        }
        FcPatternDestroy(m);
    }
    FcCharSetDestroy(cs);
    FcPatternDestroy(pat);
    return ok;
}

bool sb_text_fc_find_for_cp(uint32_t cp, char *out, size_t out_sz, int *out_face_index) {
    if (out_face_index) *out_face_index = 0;
    if (!out || out_sz == 0 || cp < 0x20u || cp > 0x10FFFFu) return false;
    // Prefer scalable monochrome fonts so letters and UI symbols stay crisp and untinted.
    if (fc_find_for_cp_pass(cp, false, out, out_sz, out_face_index)) return true;
    // Keep built-in vector keycap symbols ahead of color emoji fonts.
    if (sb_text_has_builtin_symbol(cp)) return false;
    // Fall back to color emoji fonts (bitmap CBDT/sbix or scalable COLRv0/COLRv1) rather than tofu.
    return fc_find_for_cp_pass(cp, true, out, out_sz, out_face_index);
}

// Rasterize a color-font glyph (bitmap strike or COLRv0/COLRv1) scaled to em_px into a newly
// allocated R8 coverage buffer for the monochrome glyph atlas. Caller frees *out_r8.
bool sb_text_raster_color_glyph_r8(
    FT_Face face, cairo_font_face_t *cf, uint32_t gid, float em_px, float bitmap_scale,
    uint8_t **out_r8, uint32_t *out_w, uint32_t *out_h, int16_t *out_bx, int16_t *out_by
) {
    if (!face || gid == 0u || !out_r8 || !out_w || !out_h || !out_bx || !out_by) return false;
    *out_r8 = NULL;
    uint32_t gw = 0u, gh = 0u;
    int16_t bx = 0, by = 0;
    bool have_bgra = false;
    FT_Set_Transform(face, NULL, NULL);
    if (FT_Load_Glyph(face, (FT_UInt)gid, FT_LOAD_COLOR) == 0 &&
        FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) == 0) {
        FT_Bitmap *bm = &face->glyph->bitmap;
        if (bm->pixel_mode == FT_PIXEL_MODE_BGRA && bm->buffer &&
            bm->width > 0u && bm->rows > 0u && bm->pitch > 0) {
            float sc = (bitmap_scale > 0.0f && isfinite(bitmap_scale)) ? bitmap_scale : 1.0f;
            gw = (uint32_t)fmaxf(1.0f, roundf((float)bm->width * sc));
            gh = (uint32_t)fmaxf(1.0f, roundf((float)bm->rows * sc));
            bx = (int16_t)lroundf((float)face->glyph->bitmap_left * sc);
            by = (int16_t)lroundf((float)face->glyph->bitmap_top * sc);
            have_bgra = true;
        }
    }
    if (!have_bgra) {
        if (!cf) return false;
        uint32_t box = (uint32_t)fmaxf(4.0f, roundf(em_px));
        gw = box;
        gh = box;
        bx = 0;
        by = (int16_t)lroundf((float)box * 0.82f);
    }
    if (gw > 256u || gh > 256u) {
        float fit = 256.0f / (float)(gw > gh ? gw : gh);
        gw = (uint32_t)fmaxf(1.0f, roundf((float)gw * fit));
        gh = (uint32_t)fmaxf(1.0f, roundf((float)gh * fit));
        bx = (int16_t)lroundf((float)bx * fit);
        by = (int16_t)lroundf((float)by * fit);
    }
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)gw, (int)gh);
    if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        if (surf) cairo_surface_destroy(surf);
        return false;
    }
    cairo_t *cr = cairo_create(surf);
    if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
        if (cr) cairo_destroy(cr);
        cairo_surface_destroy(surf);
        return false;
    }
    bool drawn = false;
    if (have_bgra) {
        FT_Bitmap *bm = &face->glyph->bitmap;
        cairo_surface_t *src = cairo_image_surface_create_for_data(
            bm->buffer, CAIRO_FORMAT_ARGB32, (int)bm->width, (int)bm->rows, bm->pitch
        );
        if (src && cairo_surface_status(src) == CAIRO_STATUS_SUCCESS) {
            cairo_scale(cr, (double)gw / (double)bm->width, (double)gh / (double)bm->rows);
            cairo_set_source_surface(cr, src, 0, 0);
            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
            cairo_paint(cr);
            drawn = cairo_status(cr) == CAIRO_STATUS_SUCCESS;
        }
        if (src) cairo_surface_destroy(src);
    } else {
        drawn = sb_emoji_draw_cairo_glyph(cf, cr, surf, gid, gw, gh, 0.95);
    }
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    uint8_t *r8 = NULL;
    if (drawn && cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS) {
        const uint8_t *data = cairo_image_surface_get_data(surf);
        int stride = cairo_image_surface_get_stride(surf);
        if (data && stride >= (int)(gw * 4u)) {
            r8 = (uint8_t *)malloc((size_t)gw * gh);
            if (r8) sb_emoji_bgra_to_r8(data, stride, gw, gh, r8, gw);
        }
    }
    cairo_surface_destroy(surf);
    if (!r8) return false;
    *out_r8 = r8;
    *out_w = gw;
    *out_h = gh;
    *out_bx = bx;
    *out_by = by;
    return true;
}

bool sb_text_has_builtin_symbol(uint32_t cp) {
    switch (cp) {
        case 0x2190u: // ←
        case 0x2191u: // ↑
        case 0x2192u: // →
        case 0x2193u: // ↓
        case 0x2196u: // ↖
        case 0x2197u: // ↗
        case 0x2198u: // ↘
        case 0x2199u: // ↙
        case 0x21B5u: // ↵
        case 0x23CEu: // ⏎
        case 0x21E4u: // ⇤
        case 0x21E5u: // ⇥
        case 0x21E7u: // ⇧
        case 0x2303u: // ⌃
        case 0x2318u: // ⌘
        case 0x2325u: // ⌥
        case 0x2326u: // ⌦
        case 0x232Bu: // ⌫
        case 0x238Bu: // ⎋
        case 0x2423u: // ␣
            return true;
        default:
            return false;
    }
}

float sb_text_builtin_symbol_advance(uint32_t cp, float em_px) {
    if (!sb_text_has_builtin_symbol(cp)) return 0.0f;
    if (cp == 0x232Bu || cp == 0x2326u) return fmaxf(6.0f, roundf(em_px * 1.05f));
    return fmaxf(5.0f, roundf(em_px * 0.90f));
}

// Rasterizes a monochrome A8 coverage bitmap centered on the cap-height box into `dst` (stride `w`).
bool sb_text_raster_builtin_symbol(uint32_t cp, uint32_t w, uint32_t h, uint8_t *dst) {
    if (!sb_text_has_builtin_symbol(cp) || w == 0 || h == 0 || !dst) return false;
    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_A8, (int)w, (int)h);
    if (!sf || cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
        if (sf) cairo_surface_destroy(sf);
        return false;
    }
    cairo_t *cr = cairo_create(sf);
    double sc = fmin((double)w, (double)h) / 16.0;
    double ox = ((double)w - 16.0 * sc) * 0.5;
    double oy = ((double)h - 16.0 * sc) * 0.5;
    cairo_translate(cr, ox, oy);
    cairo_scale(cr, sc, sc);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
    cairo_set_line_width(cr, 1.45);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    const double pi = 3.141592653589793;

    switch (cp) {
        case 0x21B5u: // ↵
        case 0x23CEu: // ⏎
            cairo_move_to(cr, 12.8, 3.8);
            cairo_line_to(cr, 12.8, 9.6);
            cairo_line_to(cr, 3.2, 9.6);
            cairo_move_to(cr, 6.4, 6.4);
            cairo_line_to(cr, 3.2, 9.6);
            cairo_line_to(cr, 6.4, 12.8);
            cairo_stroke(cr);
            break;
        case 0x2190u: // ←
            cairo_move_to(cr, 13.0, 8.0); cairo_line_to(cr, 3.0, 8.0);
            cairo_move_to(cr, 6.5, 4.5); cairo_line_to(cr, 3.0, 8.0); cairo_line_to(cr, 6.5, 11.5);
            cairo_stroke(cr);
            break;
        case 0x2192u: // →
            cairo_move_to(cr, 3.0, 8.0); cairo_line_to(cr, 13.0, 8.0);
            cairo_move_to(cr, 9.5, 4.5); cairo_line_to(cr, 13.0, 8.0); cairo_line_to(cr, 9.5, 11.5);
            cairo_stroke(cr);
            break;
        case 0x2191u: // ↑
            cairo_move_to(cr, 8.0, 13.0); cairo_line_to(cr, 8.0, 3.0);
            cairo_move_to(cr, 4.5, 6.5); cairo_line_to(cr, 8.0, 3.0); cairo_line_to(cr, 11.5, 6.5);
            cairo_stroke(cr);
            break;
        case 0x2193u: // ↓
            cairo_move_to(cr, 8.0, 3.0); cairo_line_to(cr, 8.0, 13.0);
            cairo_move_to(cr, 4.5, 9.5); cairo_line_to(cr, 8.0, 13.0); cairo_line_to(cr, 11.5, 9.5);
            cairo_stroke(cr);
            break;
        case 0x2196u: // ↖
            cairo_move_to(cr, 12.2, 12.2); cairo_line_to(cr, 3.8, 3.8);
            cairo_move_to(cr, 8.8, 3.8); cairo_line_to(cr, 3.8, 3.8); cairo_line_to(cr, 3.8, 8.8);
            cairo_stroke(cr);
            break;
        case 0x2197u: // ↗
            cairo_move_to(cr, 3.8, 12.2); cairo_line_to(cr, 12.2, 3.8);
            cairo_move_to(cr, 7.2, 3.8); cairo_line_to(cr, 12.2, 3.8); cairo_line_to(cr, 12.2, 8.8);
            cairo_stroke(cr);
            break;
        case 0x2198u: // ↘
            cairo_move_to(cr, 3.8, 3.8); cairo_line_to(cr, 12.2, 12.2);
            cairo_move_to(cr, 7.2, 12.2); cairo_line_to(cr, 12.2, 12.2); cairo_line_to(cr, 12.2, 7.2);
            cairo_stroke(cr);
            break;
        case 0x2199u: // ↙
            cairo_move_to(cr, 12.2, 3.8); cairo_line_to(cr, 3.8, 12.2);
            cairo_move_to(cr, 8.8, 12.2); cairo_line_to(cr, 3.8, 12.2); cairo_line_to(cr, 3.8, 7.2);
            cairo_stroke(cr);
            break;
        case 0x21E5u: // ⇥
            cairo_move_to(cr, 2.5, 8.0); cairo_line_to(cr, 10.8, 8.0);
            cairo_move_to(cr, 7.6, 4.8); cairo_line_to(cr, 10.8, 8.0); cairo_line_to(cr, 7.6, 11.2);
            cairo_move_to(cr, 13.2, 4.0); cairo_line_to(cr, 13.2, 12.0);
            cairo_stroke(cr);
            break;
        case 0x21E4u: // ⇤
            cairo_move_to(cr, 13.5, 8.0); cairo_line_to(cr, 5.2, 8.0);
            cairo_move_to(cr, 8.4, 4.8); cairo_line_to(cr, 5.2, 8.0); cairo_line_to(cr, 8.4, 11.2);
            cairo_move_to(cr, 2.8, 4.0); cairo_line_to(cr, 2.8, 12.0);
            cairo_stroke(cr);
            break;
        case 0x21E7u: // ⇧
            cairo_move_to(cr, 8.0, 2.8); cairo_line_to(cr, 13.2, 8.4); cairo_line_to(cr, 10.2, 8.4);
            cairo_line_to(cr, 10.2, 13.0); cairo_line_to(cr, 5.8, 13.0); cairo_line_to(cr, 5.8, 8.4);
            cairo_line_to(cr, 2.8, 8.4); cairo_close_path(cr);
            cairo_stroke(cr);
            break;
        case 0x2303u: // ⌃
            cairo_move_to(cr, 3.8, 10.4); cairo_line_to(cr, 8.0, 5.6); cairo_line_to(cr, 12.2, 10.4);
            cairo_stroke(cr);
            break;
        case 0x2325u: // ⌥
            cairo_move_to(cr, 2.6, 4.6); cairo_line_to(cr, 6.2, 4.6);
            cairo_line_to(cr, 10.0, 11.4); cairo_line_to(cr, 13.4, 11.4);
            cairo_move_to(cr, 9.6, 4.6); cairo_line_to(cr, 13.4, 4.6);
            cairo_stroke(cr);
            break;
        case 0x2318u: // ⌘
            cairo_rectangle(cr, 5.6, 5.6, 4.8, 4.8);
            cairo_new_sub_path(cr); cairo_arc(cr, 4.2, 4.2, 1.5, 0, 2.0 * pi);
            cairo_new_sub_path(cr); cairo_arc(cr, 11.8, 4.2, 1.5, 0, 2.0 * pi);
            cairo_new_sub_path(cr); cairo_arc(cr, 4.2, 11.8, 1.5, 0, 2.0 * pi);
            cairo_new_sub_path(cr); cairo_arc(cr, 11.8, 11.8, 1.5, 0, 2.0 * pi);
            cairo_stroke(cr);
            break;
        case 0x232Bu: // ⌫
            cairo_set_line_width(cr, 1.3);
            cairo_move_to(cr, 5.4, 4.0); cairo_line_to(cr, 14.0, 4.0);
            cairo_line_to(cr, 14.0, 12.0); cairo_line_to(cr, 5.4, 12.0);
            cairo_line_to(cr, 1.8, 8.0); cairo_close_path(cr);
            cairo_move_to(cr, 7.6, 6.2); cairo_line_to(cr, 11.2, 9.8);
            cairo_move_to(cr, 11.2, 6.2); cairo_line_to(cr, 7.6, 9.8);
            cairo_stroke(cr);
            break;
        case 0x2326u: // ⌦
            cairo_set_line_width(cr, 1.3);
            cairo_move_to(cr, 10.6, 4.0); cairo_line_to(cr, 2.0, 4.0);
            cairo_line_to(cr, 2.0, 12.0); cairo_line_to(cr, 10.6, 12.0);
            cairo_line_to(cr, 14.2, 8.0); cairo_close_path(cr);
            cairo_move_to(cr, 4.8, 6.2); cairo_line_to(cr, 8.4, 9.8);
            cairo_move_to(cr, 8.4, 6.2); cairo_line_to(cr, 4.8, 9.8);
            cairo_stroke(cr);
            break;
        case 0x238Bu: // ⎋
            cairo_arc(cr, 8.6, 8.6, 4.6, -0.55 * pi, 1.05 * pi);
            cairo_move_to(cr, 8.6, 8.6); cairo_line_to(cr, 3.4, 3.4);
            cairo_move_to(cr, 6.8, 3.4); cairo_line_to(cr, 3.4, 3.4); cairo_line_to(cr, 3.4, 6.8);
            cairo_stroke(cr);
            break;
        case 0x2423u: // ␣
            cairo_move_to(cr, 2.8, 8.6); cairo_line_to(cr, 2.8, 11.6);
            cairo_line_to(cr, 13.2, 11.6); cairo_line_to(cr, 13.2, 8.6);
            cairo_stroke(cr);
            break;
        default:
            break;
    }

    cairo_destroy(cr);
    cairo_surface_flush(sf);
    const uint8_t *src = cairo_image_surface_get_data(sf);
    int stride = cairo_image_surface_get_stride(sf);
    for (uint32_t r = 0; r < h; r++) {
        memcpy(dst + (size_t)r * w, src + (size_t)r * (size_t)stride, w);
    }
    cairo_surface_destroy(sf);
    return true;
}