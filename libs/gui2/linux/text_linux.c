#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "text_linux_atlas.h"
#include "text_linux_cache.h"
#include "text_linux_faces.h"
#include "emoji_linux.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_TRUETYPE_TABLES_H
#include <hb.h>
#include <hb-ft.h>

#define FONT_SLOTS 96u
#define GLYPH_CAP  8192u

// Per-codepoint Fontconfig fallback + built-in Cairo A8 keycap symbols (text_linux_fallback.c).
int    sb_text_fc_read_face_index(const FcPattern *pat);
bool   sb_text_fc_find_for_cp(uint32_t cp, char *out, size_t out_sz, int *out_face_index);
int8_t sb_text_dyn_fb_intern(char (*paths)[512], int *indices, uint32_t *io_count, uint32_t cap, const char *path, int face_index);
bool  sb_text_has_builtin_symbol(uint32_t cp);
float sb_text_builtin_symbol_advance(uint32_t cp, float em_px);
bool  sb_text_raster_builtin_symbol(uint32_t cp, uint32_t w, uint32_t h, uint8_t *dst);
bool  sb_text_raster_color_glyph_r8(FT_Face face, cairo_font_face_t *cf, uint32_t gid, float em_px, float bitmap_scale,
                                    uint8_t **out_r8, uint32_t *out_w, uint32_t *out_h, int16_t *out_bx, int16_t *out_by);

#define DYN_FB_MAX   16u
#define DYN_FB_CACHE 128u
#define DYN_FB_WKEY  239u // 239..254 reserved for dynamic Fontconfig fallbacks; 255 is fallback_reg
#define BUILTIN_GID_FLAG (1u << 21)
_Static_assert(SB_SHARED_FACES >= 11u + DYN_FB_MAX, "every FontSpec and dynamic fallback needs a SharedFace");

typedef struct {
    uint32_t cp;
    int8_t   path_ix; // -1 = none found, 0..DYN_FB_MAX-1 = index in dyn_fb_paths
    bool     used;
} CpFallbackEntry;

// TextRun.face slots, matching libs/ui/mac/metal_mac.m: 0..3 regular..bold, 4 mono, 5 light,
// 6 regular with tabular figures, 7 italic, 8 medium italic, 9 serif, 10 serif semibold,
// 11 serif italic, 12 medium and 13 light with tabular figures (light draws regular here).
#define FACE_MONO           4u
#define FACE_TABULAR        6u
#define FACE_ITALIC         7u
#define FACE_ITALIC_MEDIUM  8u
#define FACE_SERIF          9u
#define FACE_SERIF_BOLD     10u
#define FACE_SERIF_ITALIC   11u
#define FACE_TABULAR_MEDIUM 12u
#define FACE_TABULAR_LIGHT  13u

typedef struct {
    uint64_t   key;
    FT_Face            ft_face; // Borrowed from face.shared; size-dependent use needs sb_text_activate_slot().
    SharedFaceSlot     face;
    float              ascent_px;
    float              descent_px;
    float              line_h_px;
    float              cap_px;
    float              bitmap_scale;
    float              ell_w;
    FT_UInt            ell_gid;
    bool               ell_ready;
    bool               is_color;
    // Shape with the OpenType `tnum` feature so every figure takes one advance.
    bool               tnum;
    // An italic slot whose family has no italic file: glyphs are sheared 12° when rasterized.
    bool               oblique;
    uint32_t   used;
    uint64_t   lru;
} FontSlot;

typedef struct {
    uint64_t key;
    uint16_t u0, v0;
    uint16_t w, h;
    int16_t  bearing_x;
    int16_t  bearing_y;
    bool     used;
} GlyphEntry;

typedef struct {
    char path[512];
    int  index; // FC_INDEX: bits 0-15 select a .ttc face, bits 16-30 a variable-font named instance.
} FontSpec;

typedef struct SbShapedGlyph SbShapedGlyph;

struct Gui2LinuxText {
    FT_Library      ft;
    FontSpec        sans_reg, sans_med, sans_semi, sans_bold, mono_reg;
    FontSpec        sans_ital, sans_med_ital;
    FontSpec        serif_reg, serif_bold, serif_ital, fallback_reg;
    char            dyn_fb_paths[DYN_FB_MAX][512];
    int             dyn_fb_indices[DYN_FB_MAX];
    uint32_t        dyn_fb_count;
    CpFallbackEntry cp_cache[DYN_FB_CACHE];
    FontSlot        fonts[FONT_SLOTS];
    SharedFacePool  faces;
    uint64_t        lru_tick;
    GlyphEntry      glyphs[GLYPH_CAP];
    uint8_t        *atlas;
    uint32_t        atlas_dim;
    uint32_t        pen_x, pen_y, shelf_h;
    SbAtlasDirty    upload;
    bool            dirty;
    bool            reset_pending;
    hb_buffer_t    *hb_buf;
    hb_buffer_t    *hb_fb_buf;
    SbShapedGlyph  *shaped;
    uint32_t        shaped_cap;
    SbTextWidthCache width_cache;
};

static bool fc_find(const char *pat_str, FontSpec *out) {
    FcPattern *pat = FcNameParse((const FcChar8 *)pat_str);
    if (!pat) return false;
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res;
    FcPattern *m = FcFontMatch(NULL, pat, &res);
    bool ok = false;
    if (m) {
        FcChar8 *file = NULL;
        if (FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch && file) {
            snprintf(out->path, sizeof(out->path), "%s", (const char *)file);
            out->index = sb_text_fc_read_face_index(m);
            ok = true;
        }
        FcPatternDestroy(m);
    }
    FcPatternDestroy(pat);
    return ok;
}

static float srgb_to_linear(uint8_t c) {
    float x = (float)c / 255.0f;
    return (x <= 0.04045f) ? (x / 12.92f) : powf((x + 0.055f) / 1.055f, 2.4f);
}

static blood_f16x4 rgba8_to_p3_premul(const uint8_t rgba[4]) {
    float sr = srgb_to_linear(rgba[0]);
    float sg = srgb_to_linear(rgba[1]);
    float sb = srgb_to_linear(rgba[2]);
    float a  = (float)rgba[3] / 255.0f;
    // Same sRGB->P3 D65 matrix as gui2/slab.blood so text and quads share identical chromaticity!
    float pr = 0.8224620f * sr + 0.1775380f * sg;
    float pg = 0.0331942f * sr + 0.9668058f * sg;
    float pb = 0.0170826f * sr + 0.0723974f * sg + 0.9105199f * sb;
    return (blood_f16x4){ (_Float16)(pr * a), (_Float16)(pg * a), (_Float16)(pb * a), (_Float16)a };
}

Gui2LinuxText *gui2_linux_text_create(void) {
    Gui2LinuxText *t = (Gui2LinuxText *)calloc(1, sizeof(Gui2LinuxText));
    if (!t) return NULL;
    if (FT_Init_FreeType(&t->ft) != 0) { free(t); return NULL; }
    FcInit();
    // Check bundled fonts beside the executable (<exe_dir>/fonts/) first so bare Linux installs match macOS out of the box!
    char exe_dir[512] = { 0 };
    ssize_t el = readlink("/proc/self/exe", exe_dir, sizeof(exe_dir) - 1);
    if (el > 0) {
        exe_dir[el] = 0;
        char *sl = strrchr(exe_dir, '/');
        if (sl) *sl = 0;
    }
    #define TRY_BUNDLED(dst, fname) ({ \
        bool _ok = false; \
        if (exe_dir[0]) { \
            snprintf((dst).path, sizeof((dst).path), "%s/fonts/%s", exe_dir, (fname)); \
            if (access((dst).path, R_OK) == 0) { (dst).index = 0; _ok = true; } else (dst).path[0] = 0; \
        } _ok; })
    if (!TRY_BUNDLED(t->sans_reg, "Inter-Regular.otf") && !TRY_BUNDLED(t->sans_reg, "Inter-Regular.ttf") &&
        !fc_find("Inter,sans-serif:weight=regular", &t->sans_reg)) {
        fc_find("sans-serif:weight=regular", &t->sans_reg);
    }
    if (!TRY_BUNDLED(t->sans_med, "Inter-Medium.otf") && !TRY_BUNDLED(t->sans_med, "Inter-Medium.ttf") &&
        !fc_find("Inter,sans-serif:weight=medium", &t->sans_med)) {
        t->sans_med = t->sans_reg;
    }
    if (!TRY_BUNDLED(t->sans_semi, "Inter-SemiBold.otf") && !TRY_BUNDLED(t->sans_semi, "Inter-SemiBold.ttf") &&
        !fc_find("Inter,sans-serif:weight=semibold", &t->sans_semi)) {
        if (!fc_find("Inter,sans-serif:weight=bold", &t->sans_semi)) t->sans_semi = t->sans_reg;
    }
    if (!TRY_BUNDLED(t->sans_bold, "Inter-Bold.otf") && !TRY_BUNDLED(t->sans_bold, "Inter-Bold.ttf") &&
        !fc_find("Inter,sans-serif:weight=bold", &t->sans_bold)) {
        t->sans_bold = t->sans_semi;
    }
    // Include generic monospace in the same pattern: FcFontMatch always succeeds and would
    // otherwise resolve a missing JetBrains Mono to the proportional sans-serif default.
    if (!TRY_BUNDLED(t->mono_reg, "JetBrainsMono-Regular.ttf") &&
        !fc_find("JetBrains Mono,monospace:weight=regular", &t->mono_reg)) {
        t->mono_reg = t->sans_reg;
    }
    if (!TRY_BUNDLED(t->sans_ital, "Inter-Italic.otf") && !TRY_BUNDLED(t->sans_ital, "Inter-Italic.ttf") &&
        !fc_find("Inter:weight=regular:slant=italic", &t->sans_ital)) {
        if (!fc_find("sans-serif:weight=regular:slant=italic", &t->sans_ital)) t->sans_ital = t->sans_reg;
    }
    if (!TRY_BUNDLED(t->sans_med_ital, "Inter-MediumItalic.otf") && !TRY_BUNDLED(t->sans_med_ital, "Inter-MediumItalic.ttf") &&
        !fc_find("Inter:weight=medium:slant=italic", &t->sans_med_ital)) {
        t->sans_med_ital = t->sans_ital;
    }
    // Apple's New York is macOS-only; the system serif (Noto Serif, DejaVu Serif) stands in for it.
    if (!fc_find("serif:weight=regular", &t->serif_reg)) t->serif_reg = t->sans_reg;
    // Fontconfig answers the nearest weight, so a serif without a semibold resolves to its bold.
    if (!fc_find("serif:weight=semibold", &t->serif_bold)) t->serif_bold = t->serif_reg;
    if (!fc_find("serif:weight=regular:slant=italic", &t->serif_ital)) t->serif_ital = t->serif_reg;
    #undef TRY_BUNDLED
    if (!fc_find("DejaVu Sans:weight=regular", &t->fallback_reg)) t->fallback_reg = t->sans_reg;
    // Atlas is allocated lazily on the first rasterized glyph (512x512, doubling up to 2048x2048).
    t->hb_buf = hb_buffer_create();
    t->hb_fb_buf = hb_buffer_create();
    if (!t->hb_buf || !t->hb_fb_buf) { gui2_linux_text_destroy(t); return NULL; }
    t->pen_x = 1; t->pen_y = 1; t->shelf_h = 0; t->dirty = false;
    return t;
}

// The GPU copy keeps stale texels until each reused slot is uploaded with its gutter.
static void text_atlas_reset(Gui2LinuxText *t) {
    if (t->atlas && t->atlas_dim > 0u) {
        memset(t->atlas, 0, (size_t)t->atlas_dim * sb_atlas_used_rows(t->pen_y, t->shelf_h, t->atlas_dim));
    }
    t->upload.count = 0u;
    memset(t->glyphs, 0, sizeof(t->glyphs));
    t->pen_x = 1u;
    t->pen_y = 1u;
    t->shelf_h = 0u;
    t->dirty = true;
    t->reset_pending = false;
}

static bool text_atlas_reserve(Gui2LinuxText *t, uint32_t gw, uint32_t gh, uint32_t *px, uint32_t *py, uint32_t *sh) {
    bool grew = false, full = false;
    bool ok = sb_r8_atlas_reserve(&t->atlas, &t->atlas_dim, GUI2_LINUX_GLYPH_ATLAS_DIM,
                                  t->pen_x, t->pen_y, t->shelf_h, gw, gh, px, py, sh, &grew, &full);
    if (grew) t->dirty = true;
    // Defer full-atlas clear to the next frame start so glyphs already emitted keep valid UVs.
    if (full) t->reset_pending = true;
    return ok;
}

static void text_atlas_commit(Gui2LinuxText *t, uint32_t px, uint32_t py, uint32_t sh,
                              uint32_t gw, uint32_t gh, const uint8_t *src, size_t pitch) {
    for (uint32_t r = 0; r < gh; r++) {
        memcpy(t->atlas + (size_t)(py + r) * t->atlas_dim + px, src + (size_t)r * pitch, gw);
    }
    t->pen_x = px + gw + 2u;
    t->pen_y = py;
    t->shelf_h = gh > sh ? gh : sh;
    t->dirty = true;
    sb_atlas_dirty_add(&t->upload, px, py, gw, gh);
}

void gui2_linux_text_destroy(Gui2LinuxText *t) {
    if (!t) return;
    for (uint32_t i = 0; i < FONT_SLOTS; i++) {
        if (t->fonts[i].used) sb_text_slot_release(&t->fonts[i].face);
    }
    if (t->hb_fb_buf) hb_buffer_destroy(t->hb_fb_buf);
    if (t->hb_buf) hb_buffer_destroy(t->hb_buf);
    if (t->ft) FT_Done_FreeType(t->ft);
    free(t->shaped);
    free(t->atlas);
    free(t);
}

// True when slot `face` draws slanted glyphs, whose ink overhangs their advance on both sides.
static inline bool face_is_italic(uint8_t face) {
    return face == FACE_ITALIC || face == FACE_ITALIC_MEDIUM || face == FACE_SERIF_ITALIC;
}

static FontSlot *get_font_slot(Gui2LinuxText *t, uint16_t size_milli, uint8_t weight, float scale, uint8_t wkey_override, const char *path_override, int face_index) {
    bool fallback = (path_override != NULL);
    uint32_t px_q4 = sb_text_font_px_q4(size_milli, sb_text_norm_scale(scale));
    uint8_t wkey = fallback ? wkey_override : (weight < DYN_FB_WKEY ? weight : 0u);
    uint64_t key = ((uint64_t)px_q4 << 8) | (uint64_t)wkey;

    uint32_t empty_ix = FONT_SLOTS, lru_ix = 0;
    uint64_t best_lru = UINT64_MAX;
    for (uint32_t i = 0; i < FONT_SLOTS; i++) {
        if (t->fonts[i].used && t->fonts[i].key == key) {
            t->fonts[i].lru = ++t->lru_tick;
            return &t->fonts[i];
        }
        if (!t->fonts[i].used && empty_ix == FONT_SLOTS) empty_ix = i;
        if (t->fonts[i].used && t->fonts[i].lru < best_lru) { best_lru = t->fonts[i].lru; lru_ix = i; }
    }

    uint32_t slot = (empty_ix < FONT_SLOTS) ? empty_ix : lru_ix;
    if (t->fonts[slot].used) {
        sb_text_slot_release(&t->fonts[slot].face);
        memset(&t->fonts[slot], 0, sizeof(FontSlot));
    }

    const char *path = path_override;
    int fidx = face_index;
    if (!fallback) {
        const FontSpec *spec = &t->sans_reg;
        if (weight == FACE_MONO) spec = &t->mono_reg;
        else if (weight == 3u) spec = &t->sans_bold;
        else if (weight == 2u) spec = &t->sans_semi;
        else if (weight == 1u || weight == FACE_TABULAR_MEDIUM) spec = &t->sans_med;
        else if (weight == FACE_ITALIC) spec = &t->sans_ital;
        else if (weight == FACE_ITALIC_MEDIUM) spec = &t->sans_med_ital;
        else if (weight == FACE_SERIF) spec = &t->serif_reg;
        else if (weight == FACE_SERIF_BOLD) spec = &t->serif_bold;
        else if (weight == FACE_SERIF_ITALIC) spec = &t->serif_ital;
        path = spec->path;
        fidx = spec->index;
    }

    float em_px = (float)px_q4 / 4.0f;
    float bm_scale = 1.0f;
    if (!sb_text_slot_open(&t->faces, t->ft, path, fidx, em_px, &t->fonts[slot].face, &bm_scale)) return NULL;
    FT_Face face = t->fonts[slot].face.shared->ft_face;
    bool is_color = FT_HAS_COLOR(face) != 0;

    t->fonts[slot].key = key;
    t->fonts[slot].ft_face = face;
    t->fonts[slot].bitmap_scale = bm_scale;
    t->fonts[slot].is_color = is_color;
    t->fonts[slot].ascent_px = ((float)face->size->metrics.ascender / 64.0f) * bm_scale;
    t->fonts[slot].descent_px = (-(float)face->size->metrics.descender / 64.0f) * bm_scale;
    t->fonts[slot].line_h_px = fmaxf(((float)face->size->metrics.height / 64.0f) * bm_scale,
                                     (t->fonts[slot].ascent_px + t->fonts[slot].descent_px) * 1.15f);
    float cap_px = 0.0f;
    const TT_OS2 *os2 = (const TT_OS2 *)FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
    if (os2 && os2->version >= 2u && os2->version != 0xFFFFu && os2->sCapHeight > 0 && face->units_per_EM > 0u) {
        cap_px = (float)FT_MulFix(os2->sCapHeight, face->size->metrics.y_scale) / 64.0f;
    }
    if (!(cap_px > 0.0f)) {
        FT_UInt h_gid = FT_Get_Char_Index(face, 'H');
        if (h_gid != 0u && FT_Load_Glyph(face, h_gid, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT) == 0) {
            if (face->glyph->metrics.horiBearingY > 0) {
                cap_px = (float)face->glyph->metrics.horiBearingY / 64.0f;
            } else if (face->glyph->metrics.height > 0) {
                cap_px = (float)face->glyph->metrics.height / 64.0f;
            }
        }
    }
    t->fonts[slot].cap_px = cap_px;
    t->fonts[slot].tnum = !fallback && (weight == FACE_TABULAR || weight == FACE_TABULAR_MEDIUM || weight == FACE_TABULAR_LIGHT);
    t->fonts[slot].oblique = !fallback && face_is_italic(weight) && (face->style_flags & FT_STYLE_FLAG_ITALIC) == 0;
    t->fonts[slot].used = 1;
    t->fonts[slot].lru = ++t->lru_tick;
    return &t->fonts[slot];
}

static FontSlot *get_font(Gui2LinuxText *t, uint16_t size_milli, uint8_t weight, float scale, bool fallback) {
    return get_font_slot(t, size_milli, weight, scale, 255u,
                         fallback ? t->fallback_reg.path : NULL,
                         fallback ? t->fallback_reg.index : 0);
}

static FontSlot *resolve_dyn_fallback(Gui2LinuxText *t, uint32_t cp, uint16_t size_milli, float scale, FT_UInt *out_gid) {
    if (!t || cp < 0x20u || cp > 0x10FFFFu) return NULL;
    uint32_t h = (cp * 2654435761u) & (DYN_FB_CACHE - 1u);
    int8_t pix = -2;
    if (t->cp_cache[h].used && t->cp_cache[h].cp == cp) {
        pix = t->cp_cache[h].path_ix;
    } else {
        char path[512] = { 0 };
        int face_ix = 0;
        pix = sb_text_fc_find_for_cp(cp, path, sizeof(path), &face_ix)
            ? sb_text_dyn_fb_intern(t->dyn_fb_paths, t->dyn_fb_indices, &t->dyn_fb_count, DYN_FB_MAX, path, face_ix)
            : -1;
        t->cp_cache[h] = (CpFallbackEntry){ .cp = cp, .path_ix = pix, .used = true };
    }
    if (pix < 0) return NULL;
    FontSlot *ds = get_font_slot(t, size_milli, 0, scale, (uint8_t)(DYN_FB_WKEY + (uint8_t)pix), t->dyn_fb_paths[pix], t->dyn_fb_indices[pix]);
    if (!ds) return NULL;
    FT_UInt g = FT_Get_Char_Index(ds->ft_face, cp);
    if (!g) return NULL;
    if (out_gid) *out_gid = g;
    return ds;
}

static GlyphEntry *raster_builtin_glyph(Gui2LinuxText *t, FontSlot *fs, uint32_t cp) {
    uint64_t key = (fs->key << 24) | ((uint64_t)(BUILTIN_GID_FLAG | (cp & 0x1FFFFFu)) << 2);
    uint32_t h = (uint32_t)((key * 11400714819323198485uLL) >> 51) & (GLYPH_CAP - 1u);
    for (uint32_t probe = 0; probe < 48u; probe++) {
        uint32_t ix = (h + probe) & (GLYPH_CAP - 1u);
        if (t->glyphs[ix].used && t->glyphs[ix].key == key) return &t->glyphs[ix];
        if (!t->glyphs[ix].used) {
            float em_px = (float)(fs->key >> 8) / 4.0f;
            uint32_t gw = (uint32_t)fmaxf(6.0f, sb_text_builtin_symbol_advance(cp, em_px));
            uint32_t gh = (uint32_t)fmaxf(6.0f, roundf(em_px * 0.90f));
            uint32_t px = 0, py = 0, sh = 0;
            if (!text_atlas_reserve(t, gw, gh, &px, &py, &sh)) return NULL;
            uint8_t *tmp = (uint8_t *)calloc((size_t)gw * gh, 1);
            if (!tmp) return NULL;
            bool ok = sb_text_raster_builtin_symbol(cp, gw, gh, tmp);
            if (ok) text_atlas_commit(t, px, py, sh, gw, gh, tmp, gw);
            free(tmp);
            if (!ok) return NULL;
            GlyphEntry *e = &t->glyphs[ix];
            e->key = key; e->used = true;
            e->u0 = (uint16_t)px; e->v0 = (uint16_t)py;
            e->w = (uint16_t)gw; e->h = (uint16_t)gh;
            e->bearing_x = 0;
            // Vertically center on the font's cap-height (matching keycap centering).
            float mid = (fs->cap_px > 0.0f ? fs->cap_px : (fs->ascent_px - fs->descent_px)) * 0.5f;
            e->bearing_y = (int16_t)lroundf(mid + (float)gh * 0.5f);
            return e;
        }
    }
    t->reset_pending = true;
    return NULL;
}

static GlyphEntry *raster_glyph(Gui2LinuxText *t, FontSlot *fs, uint32_t gid, uint32_t subbin) {
    if (fs->is_color) subbin = 0u;
    uint64_t key = (fs->key << 24) | ((uint64_t)(gid & 0xFFFFFu) << 2) | (subbin & 3u);
    uint32_t h = (uint32_t)((key * 11400714819323198485uLL) >> 51) & (GLYPH_CAP - 1u);
    for (uint32_t probe = 0; probe < 48u; probe++) {
        uint32_t ix = (h + probe) & (GLYPH_CAP - 1u);
        if (t->glyphs[ix].used && t->glyphs[ix].key == key) return &t->glyphs[ix];
        if (!t->glyphs[ix].used) {
            sb_text_activate_slot(&fs->face);
            if (fs->is_color) {
                uint8_t *r8 = NULL;
                uint32_t gw = 0u, gh = 0u;
                int16_t bx = 0, by = 0;
                float em_px = (float)(fs->key >> 8) / 4.0f;
                if (!sb_text_raster_color_glyph_r8(fs->ft_face, fs->face.shared->cairo_face, gid, em_px,
                                                   fs->bitmap_scale, &r8, &gw, &gh, &bx, &by)) {
                    return NULL;
                }
                uint32_t px = 0, py = 0, sh = 0;
                if (!text_atlas_reserve(t, gw, gh, &px, &py, &sh)) {
                    free(r8);
                    return NULL;
                }
                text_atlas_commit(t, px, py, sh, gw, gh, r8, gw);
                free(r8);
                GlyphEntry *e = &t->glyphs[ix];
                *e = (GlyphEntry){ .key = key, .u0 = (uint16_t)px, .v0 = (uint16_t)py,
                                   .w = (uint16_t)gw, .h = (uint16_t)gh,
                                   .bearing_x = bx, .bearing_y = by, .used = true };
                return e;
            }
            sb_text_slot_set_transform(&fs->face, subbin, fs->oblique);
            // Light hinting preserves exact Inter/JetBrains Mono glyph proportions without blurry stems!
            if (FT_Load_Glyph(fs->ft_face, gid, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT) != 0) return NULL;
            if (FT_Render_Glyph(fs->ft_face->glyph, FT_RENDER_MODE_NORMAL) != 0) return NULL;
            FT_Bitmap *bm = &fs->ft_face->glyph->bitmap;
            uint32_t gw = bm->width, gh = bm->rows;
            GlyphEntry *e = &t->glyphs[ix];
            if (gw == 0 || gh == 0) {
                e->key = key; e->used = true;
                e->u0 = 0; e->v0 = 0; e->w = 0; e->h = 0;
                e->bearing_x = (int16_t)fs->ft_face->glyph->bitmap_left;
                e->bearing_y = (int16_t)fs->ft_face->glyph->bitmap_top;
                return e;
            }
            uint32_t px = 0, py = 0, sh = 0;
            if (!text_atlas_reserve(t, gw, gh, &px, &py, &sh)) return NULL;
            e->key = key; e->used = true;
            e->w = (uint16_t)gw; e->h = (uint16_t)gh;
            e->bearing_x = (int16_t)fs->ft_face->glyph->bitmap_left;
            e->bearing_y = (int16_t)fs->ft_face->glyph->bitmap_top;
            e->u0 = (uint16_t)px;
            e->v0 = (uint16_t)py;
            text_atlas_commit(t, px, py, sh, gw, gh, bm->buffer, (size_t)bm->pitch);
            return e;
        }
    }
    t->reset_pending = true;
    return NULL;
}

#include "text_linux_shape.h"

bool gui2_linux_text_metrics(Gui2LinuxText *t, uint16_t size_milli, uint8_t face, float scale, float out[4]) {
    if (!t || !size_milli || !out || !(scale > 0.0f) || !isfinite(scale)) return false;
    FontSlot *f = get_font(t, size_milli, face, scale, false);
    if (!f) return false;
    float ascent = f->ascent_px / scale;
    float descent = fmaxf(f->descent_px / scale, 0.0f);
    float leading = fmaxf(f->line_h_px / scale - ascent - descent, 0.0f);
    float cap = f->cap_px / scale;
    if (!isfinite(ascent) || !(ascent > 0.0f) || !isfinite(descent) || !isfinite(leading) || !isfinite(cap)) return false;
    out[0] = ascent;
    out[1] = descent;
    out[2] = leading;
    out[3] = cap;
    return true;
}

uint64_t gui2_linux_text_measure_milli(Gui2LinuxText *t, const uint8_t *utf8, uint32_t len, uint16_t size_milli, uint8_t weight, float scale) {
    if (!t || !utf8 || len == 0) return 0;
    float raw_sc = sb_text_norm_scale(scale), sc = fmaxf(raw_sc, 0.25f);
    uint32_t px_q4 = sb_text_font_px_q4(size_milli, raw_sc), hash = 0u;
    uint8_t wkey = weight < DYN_FB_WKEY ? weight : 0u;
    // Skip caching when raw_sc < 0.25 so dynamic fallback's clamped scale matches px_q4.
    bool cacheable = (len <= SB_TEXT_WIDTH_MAX_BYTES && sc == raw_sc);
    float px = 0.0f;
    if (!cacheable || !sb_text_width_lookup(&t->width_cache, px_q4, wkey, utf8, len, &hash, &px)) {
        FontSlot *fs = get_font(t, size_milli, weight, scale, false);
        if (!fs) return 0;
        FontSlot *fb = (sc == raw_sc) ? NULL : get_font(t, size_milli, 0u, scale, true);
        px = sb_text_shape_run(t, fs, fb, size_milli, sc, utf8, len, NULL);
        if (cacheable) sb_text_width_store(&t->width_cache, hash, px_q4, wkey, utf8, len, px);
    }
    return (uint64_t)fmaxf(0.0f, roundf((px / sc) * 16.0f));
}

static bool text_is_uniform_rtl(const uint8_t *utf8, uint32_t len) {
    if (len == 0) return false;
    for (uint32_t i = 0; i < len; ) {
        uint8_t b0 = utf8[i];
        if (b0 < 0xC2u || b0 > 0xF4u) return false;
        uint32_t step = (b0 < 0xE0u) ? 2u : ((b0 < 0xF0u) ? 3u : 4u);
        if (step > len - i) return false;
        if (b0 == 0xE0u && utf8[i + 1] < 0xA0u) return false;
        for (uint32_t j = 1; j < step; j++) {
            if ((utf8[i + j] & 0xC0u) != 0x80u) return false;
        }
        uint32_t p = i;
        uint32_t cp = sb_utf8_next(utf8, len, &p);
        i += step;
        if ((cp >= 0x0660u && cp <= 0x0669u) || (cp >= 0x06F0u && cp <= 0x06F9u)) return false;
        bool rtl = (cp >= 0x0590u && cp <= 0x08FFu) ||
                   (cp >= 0xFB1Du && cp <= 0xFDFFu) ||
                   (cp >= 0xFE70u && cp <= 0xFEFFu);
        if (!rtl) return false;
    }
    return true;
}

// HarfBuzz cluster-level caret offsets for uniform RTL runs. Shaping the full run once
// avoids contextual Arabic width inversions (e.g. final vs medial beh in DejaVu Sans)
// that occur when measuring isolated prefixes. Mixed/LTR text returns 0 for UAX #9.
uint64_t gui2_linux_text_field_offsets(
    Gui2LinuxText *t, const uint8_t *utf8, uint32_t len, uint16_t size_milli,
    uint8_t weight, float scale, const uint64_t *bytes, uint64_t count, float *out, uint64_t cap
) {
    if (!t || !utf8 || len == 0 || len > 1048576u || !size_milli || !bytes || !out || count == 0 || count > cap) {
        return 0;
    }
    for (uint64_t k = 0; k < count; k++) {
        if (bytes[k] > (uint64_t)len || (k > 0 && bytes[k] <= bytes[k - 1])) return 0;
    }
    if (!text_is_uniform_rtl(utf8, len)) return 0;
    FontSlot *fs = get_font(t, size_milli, weight, scale, false);
    if (!fs) return 0;
    float raw_sc = sb_text_norm_scale(scale), sc = fmaxf(raw_sc, 0.25f);
    FontSlot *fb = (sc == raw_sc) ? NULL : get_font(t, size_milli, 0u, scale, true);
    SbShapedRun run = { 0 };
    (void)sb_text_shape_run(t, fs, fb, size_milli, sc, utf8, len, &run);
    if (run.count == 0u || run.dir != HB_DIRECTION_RTL) return 0;
    float inv_scale = 1.0f / sc;
    uint64_t k = count;
    while (k > 0 && bytes[k - 1] == (uint64_t)len) out[--k] = 0.0f;
    uint32_t c_hi = len;
    float x = 0.0f;
    for (uint32_t i = 0u; i < run.count; ) {
        SbShapedGlyph g = sb_shaped_at(&run, fs, i);
        uint32_t c_lo = g.cluster;
        if (c_lo >= c_hi) return 0;
        float x0 = x;
        while (i < run.count) {
            SbShapedGlyph gi = sb_shaped_at(&run, fs, i);
            if (gi.cluster != c_lo) break;
            x += gi.x_adv;
            i++;
        }
        float x1 = x;
        float span = (float)(c_hi - c_lo);
        while (k > 0 && bytes[k - 1] >= (uint64_t)c_lo) {
            float frac = (float)(bytes[k - 1] - (uint64_t)c_lo) / span;
            out[--k] = (x1 - (x1 - x0) * frac) * inv_scale;
        }
        c_hi = c_lo;
    }
    if (c_hi != 0 || k != 0) return 0;
    return count;
}

static uint32_t push_glyph_inst(
    Gui2LinuxText *t, FontSlot *fs, uint32_t gid, float gx, float gy,
    blood_f16x4 col, uint32_t clip_ix, GlyphInst *out_glyphs, uint32_t glyph_start, uint32_t gn
) {
    float fl_x = floorf(gx);
    uint32_t subbin = (uint32_t)floorf((gx - fl_x) * 4.0f) & 3u;
    uint32_t prev_dim = t->atlas_dim;
    GlyphEntry *ge = raster_glyph(t, fs, gid, subbin);
    if (prev_dim > 0u && t->atlas_dim != prev_dim) {
        float r = (float)prev_dim / (float)t->atlas_dim;
        sb_atlas_rescale_uvs(out_glyphs, glyph_start, gn, r, r);
    }
    if (!ge || ge->w == 0 || ge->h == 0) return gn;
    float inv_dim = 1.0f / (float)t->atlas_dim;
    out_glyphs[gn++] = (GlyphInst){
        .pos = (blood_f32x2){ fl_x + (float)ge->bearing_x, gy - (float)ge->bearing_y },
        .color = col,
        .size = (blood_f16x2){ (_Float16)ge->w, (_Float16)ge->h },
        .uv_pos = (blood_f16x2){ (_Float16)((float)ge->u0 * inv_dim), (_Float16)((float)ge->v0 * inv_dim) },
        .uv_size = (blood_f16x2){ (_Float16)((float)ge->w * inv_dim), (_Float16)((float)ge->h * inv_dim) },
        .clip_ix = clip_ix,
    };
    return gn;
}

static uint32_t emit_shaped(
    Gui2LinuxText *t, FontSlot *fs, uint16_t size_milli, float scale,
    const uint8_t *utf8, uint32_t len,
    float box_x_px, float box_w_px, float baseline_px,
    uint8_t align, blood_f16x4 col,
    uint32_t clip_ix, bool truncate,
    GlyphInst *out_glyphs, uint32_t glyph_start, uint32_t gn, uint32_t glyph_cap
) {
    if (len == 0) return gn;
    SbShapedRun run = { 0 };
    float total_w_px = sb_text_shape_run(t, fs, NULL, size_milli, scale, utf8, len, &run);

    // Ellipsis truncation when single-line text overflows rect.w (matches CoreText CTLineCreateTruncatedLine!)
    bool need_trunc = truncate && box_w_px > 20.0f && total_w_px > box_w_px + 2.0f;
    float ell_w = 0.0f;
    FT_UInt ell_gid = 0;
    if (need_trunc) {
        if (!fs->ell_ready) {
            fs->ell_gid = FT_Get_Char_Index(fs->ft_face, 0x2026u); // '…'
            sb_text_activate_slot(&fs->face);
            if (fs->ell_gid && FT_Load_Glyph(fs->ft_face, fs->ell_gid, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT) == 0) {
                fs->ell_w = (float)fs->ft_face->glyph->advance.x / 64.0f;
            }
            fs->ell_ready = true;
        }
        ell_gid = fs->ell_gid; ell_w = fs->ell_w;
    }

    float pen_x = box_x_px;
    if (!need_trunc) {
        if (align == 1u) pen_x = box_x_px + (box_w_px - total_w_px) * 0.5f;
        else if (align == 2u) pen_x = box_x_px + (box_w_px - total_w_px);
    }

    bool rtl_trunc = need_trunc && run.dir == HB_DIRECTION_RTL;
    uint32_t start_i = 0u;
    if (rtl_trunc) {
        // Visual order is left-to-right, so an RTL line begins on the right: keep whole trailing
        // visual clusters that fit and place the ellipsis on the left where the end was cut.
        float avail_w = fmaxf(0.0f, box_w_px - ell_w);
        float kept_w = 0.0f;
        start_i = run.count;
        while (start_i > 0u) {
            uint32_t cl = sb_shaped_at(&run, fs, start_i - 1u).cluster;
            uint32_t j = start_i;
            float cw = 0.0f;
            while (j > 0u && sb_shaped_at(&run, fs, j - 1u).cluster == cl) {
                j--;
                cw += sb_shaped_at(&run, fs, j).x_adv;
            }
            if (kept_w + cw > avail_w) break;
            kept_w += cw;
            start_i = j;
        }
        if (align == 2u) pen_x = box_x_px + fmaxf(0.0f, box_w_px - (ell_w + kept_w));
        else if (align == 1u) pen_x = box_x_px + fmaxf(0.0f, (box_w_px - (ell_w + kept_w)) * 0.5f);
        if (ell_gid && gn < glyph_cap) {
            gn = push_glyph_inst(t, fs, ell_gid, pen_x, baseline_px, col, clip_ix, out_glyphs, glyph_start, gn);
            pen_x += ell_w;
        }
    }

    float limit_x = box_x_px + box_w_px - ell_w;

    for (uint32_t i = start_i; i < run.count && gn < glyph_cap; i++) {
        SbShapedGlyph sg = sb_shaped_at(&run, fs, i);
        if (need_trunc && !rtl_trunc && pen_x + sg.x_adv > limit_x) {
            if (ell_gid && gn < glyph_cap) {
                gn = push_glyph_inst(t, fs, ell_gid, pen_x, baseline_px, col, clip_ix, out_glyphs, glyph_start, gn);
            }
            break;
        }
        float gx = pen_x + sg.x_off;
        float gy = baseline_px - sg.y_off;
        if (sg.builtin_cp != 0u) {
            uint32_t prev_dim = t->atlas_dim;
            GlyphEntry *ge = raster_builtin_glyph(t, fs, sg.builtin_cp);
            if (prev_dim > 0u && t->atlas_dim != prev_dim) {
                float r = (float)prev_dim / (float)t->atlas_dim;
                sb_atlas_rescale_uvs(out_glyphs, glyph_start, gn, r, r);
            }
            if (ge && ge->w > 0 && ge->h > 0) {
                float inv_dim = 1.0f / (float)t->atlas_dim;
                out_glyphs[gn++] = (GlyphInst){
                    .pos = (blood_f32x2){ roundf(gx) + (float)ge->bearing_x, gy - (float)ge->bearing_y },
                    .color = col,
                    .size = (blood_f16x2){ (_Float16)ge->w, (_Float16)ge->h },
                    .uv_pos = (blood_f16x2){ (_Float16)((float)ge->u0 * inv_dim), (_Float16)((float)ge->v0 * inv_dim) },
                    .uv_size = (blood_f16x2){ (_Float16)((float)ge->w * inv_dim), (_Float16)((float)ge->h * inv_dim) },
                    .clip_ix = clip_ix,
                };
            }
        } else {
            gn = push_glyph_inst(t, sg.font, sg.gid, gx, gy, col, clip_ix, out_glyphs, glyph_start, gn);
        }
        pen_x += sg.x_adv;
    }
    return gn;
}

uint32_t gui2_linux_text_shape_runs(
    Gui2LinuxText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay_layer,
    float scale,
    GlyphInst *out_glyphs, uint32_t glyph_start, uint32_t glyph_cap,
    ClipRect *out_clips, uint32_t *io_clip_count, uint32_t clip_cap, uint32_t frame_clips,
    bool *out_atlas_dirty
) {
    if (!t) return 0;
    if (!overlay_layer && glyph_start == 0 &&
        (t->reset_pending || (t->atlas_dim >= GUI2_LINUX_GLYPH_ATLAS_DIM &&
                              t->pen_y + t->shelf_h + 96u >= GUI2_LINUX_GLYPH_ATLAS_DIM))) {
        text_atlas_reset(t);
    }
    uint32_t gn = glyph_start;
    uint32_t cn = io_clip_count ? *io_clip_count : 0;

    for (uint32_t ri = 0; ri < run_count; ri++) {
        const TextRun *tr = &runs[ri];
        if (tr->size_milli == 0u) continue;
        bool is_ov = (tr->align & GUI2_RUN_OV) != 0u;
        if (is_ov != overlay_layer) continue;
        if (tr->byte_len == 0 || (uint64_t)tr->byte_off + tr->byte_len > text_len) continue;
        FontSlot *fs = get_font(t, tr->size_milli, tr->face, scale, false);
        if (!fs) continue;

        float dx = isfinite(tr->shift[0]) ? tr->shift[0] : 0.0f;
        float dy = isfinite(tr->shift[1]) ? tr->shift[1] : 0.0f;
        float pad_x = face_is_italic(tr->face) ? fmaxf(2.0f, (float)tr->size_milli / 16.0f * 0.25f) : 2.0f;
        blood_f32x4 ink = { tr->rect[0] + dx - pad_x, tr->rect[1] + dy - 4.0f, tr->rect[2] + pad_x * 2.0f, tr->rect[3] + 8.0f };
        uint32_t clip_ix;
        if (!gui2_run_clip(out_clips, &cn, clip_cap, frame_clips, ink, tr->clip,
                           (tr->align & UI_RUN_CLIP_INDEX) != 0u, &clip_ix)) continue;
        if (tr->fade_y > 0.0f && isfinite(tr->fade_y) && out_clips[clip_ix + 1u].rect[3] > 0) {
            clip_ix |= ((uint32_t)lrintf(fminf(255.0f, tr->fade_y) * 64.0f) & 0x3FFFu) << 16;
        }
        clip_ix |= (uint32_t)((tr->align >> 4) & 3u) << 30;

        uint8_t al = tr->align & 3u;
        float box_x_px = (tr->rect[0] + dx) * scale;
        float box_y_px = (tr->rect[1] + dy) * scale;
        float box_w_px = tr->rect[2] * scale;
        float box_h_px = tr->rect[3] * scale;
        float baseline_px = roundf(box_y_px + (box_h_px + fs->ascent_px - fs->descent_px) * 0.5f);

        blood_f16x4 col = rgba8_to_p3_premul(tr->rgba);
        // Keycaps & single-char glyphs never truncate; wider labels truncate cleanly with '…'.
        bool can_trunc = (tr->byte_len > 3u && tr->rect[2] >= 48.0f);

        gn = emit_shaped(
            t, fs, tr->size_milli, scale, text_bytes + tr->byte_off, tr->byte_len,
            box_x_px, box_w_px, baseline_px, al, col,
            clip_ix, can_trunc, out_glyphs, glyph_start, gn, glyph_cap
        );
    }

    if (io_clip_count) *io_clip_count = cn;
    if (out_atlas_dirty) *out_atlas_dirty = t->dirty;
    t->dirty = false;
    return gn - glyph_start;
}

const uint8_t *gui2_linux_text_atlas_pixels(const Gui2LinuxText *t) {
    return t ? t->atlas : NULL;
}

uint32_t sb_text_atlas_dim(const Gui2LinuxText *t) {
    return t ? t->atlas_dim : 0u;
}

uint32_t sb_text_atlas_take_dirty(Gui2LinuxText *t, bool full, SbAtlasRect out[SB_ATLAS_DIRTY_MAX]) {
    if (!t || !t->atlas) return 0u;
    return sb_atlas_dirty_take(&t->upload, full, t->atlas_dim,
                               sb_atlas_used_rows(t->pen_y, t->shelf_h, t->atlas_dim), out);
}
