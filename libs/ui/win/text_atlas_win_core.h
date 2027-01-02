// Portable grow-on-demand shelf atlas and mid-frame f16 V-UV rescaling for libs/ui/win/text_win.c.
// Width stays fixed at UI_ATLAS_DIM (2048, a multiple of D3D12's 256 B row-pitch and 512 B
// placement alignments for both R8 and RGBA8). Height starts at UI_ATLAS_INIT_H (256) and doubles
// up to UI_ATLAS_DIM (2048), keeping existing pixel offsets and cached (x, y, w, h) coords intact.
#pragma once
#include "ui_win.h"
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

_Static_assert((UI_ATLAS_DIM % 256u) == 0u, "UI_ATLAS_DIM must satisfy D3D12 256 B row-pitch alignment");
_Static_assert(UI_ATLAS_INIT_H > 0u && UI_ATLAS_INIT_H <= UI_ATLAS_DIM, "invalid UI_ATLAS_INIT_H");
_Static_assert((UI_ATLAS_INIT_H & (UI_ATLAS_INIT_H - 1u)) == 0u, "UI_ATLAS_INIT_H must be a power of two");
_Static_assert((UI_ATLAS_DIM & (UI_ATLAS_DIM - 1u)) == 0u, "UI_ATLAS_DIM must be a power of two");

typedef struct UiWinGlyphAtlas {
    uint8_t *r8;          // UI_ATLAS_DIM * height bytes
    uint8_t *rgba;        // Lazily allocated UI_ATLAS_DIM * height * 4 bytes (NULL / 0 B until first CT glyph)
    uint32_t height;      // Power of two in [UI_ATLAS_INIT_H, UI_ATLAS_DIM]
    uint32_t shelf_x;
    uint32_t shelf_y;
    uint32_t shelf_h;
    uint32_t dirty_y0;
    uint32_t dirty_y1;
    uint32_t ct_dirty_y0;
    uint32_t ct_dirty_y1;
    bool     full;
} UiWinGlyphAtlas;

static inline bool ui_win_atlas_non_empty(const UiWinGlyphAtlas *a) {
    return a && (a->shelf_x > 1u || a->shelf_y > 1u || a->shelf_h > 0u);
}

static inline uint32_t ui_win_atlas_next_height(uint32_t cur_h, uint32_t need_rows) {
    if (need_rows > UI_ATLAS_DIM) return 0u;
    uint32_t h = cur_h >= UI_ATLAS_INIT_H ? cur_h : UI_ATLAS_INIT_H;
    while (h < need_rows) {
        if (h >= UI_ATLAS_DIM) return 0u;
        h *= 2u;
    }
    return h <= UI_ATLAS_DIM ? h : 0u;
}

static inline bool ui_win_atlas_init(UiWinGlyphAtlas *a) {
    if (!a) return false;
    memset(a, 0, sizeof(*a));
    a->r8 = (uint8_t *)calloc((size_t)UI_ATLAS_DIM * UI_ATLAS_INIT_H, 1u);
    if (!a->r8) return false;
    a->height = UI_ATLAS_INIT_H;
    a->shelf_x = 1u;
    a->shelf_y = 1u;
    a->shelf_h = 0u;
    a->dirty_y0 = 0u;
    a->dirty_y1 = UI_ATLAS_INIT_H;
    a->ct_dirty_y0 = UI_ATLAS_INIT_H;
    a->ct_dirty_y1 = 0u;
    a->full = false;
    return true;
}

static inline void ui_win_atlas_free(UiWinGlyphAtlas *a) {
    if (!a) return;
    free(a->rgba);
    free(a->r8);
    memset(a, 0, sizeof(*a));
}

static inline void ui_win_atlas_reset(UiWinGlyphAtlas *a) {
    if (!a || !a->r8 || a->height == 0u) return;
    memset(a->r8, 0, (size_t)UI_ATLAS_DIM * a->height);
    if (a->rgba) {
        memset(a->rgba, 0, (size_t)UI_ATLAS_DIM * a->height * 4u);
        a->ct_dirty_y0 = 0u;
        a->ct_dirty_y1 = a->height;
    } else {
        a->ct_dirty_y0 = a->height;
        a->ct_dirty_y1 = 0u;
    }
    a->shelf_x = 1u;
    a->shelf_y = 1u;
    a->shelf_h = 0u;
    a->dirty_y0 = 0u;
    a->dirty_y1 = a->height;
    a->full = false;
}

static inline bool ui_win_atlas_ensure_rgba(UiWinGlyphAtlas *a) {
    if (!a || !a->r8 || a->height == 0u) return false;
    if (a->rgba) return true;
    uint8_t *rgba = (uint8_t *)calloc((size_t)UI_ATLAS_DIM * a->height * 4u, 1u);
    if (!rgba) return false;
    // Backfill any already-cached grayscale-only (icon/PUA) rows as neutral R == G == B.
    if (ui_win_atlas_non_empty(a)) {
        uint32_t used_y = a->shelf_y + a->shelf_h;
        if (used_y > a->height) used_y = a->height;
        size_t npx = (size_t)used_y * UI_ATLAS_DIM;
        for (size_t i = 0u; i < npx; i++) {
            uint8_t v = a->r8[i];
            if (v != 0u) {
                rgba[i * 4u + 0u] = v;
                rgba[i * 4u + 1u] = v;
                rgba[i * 4u + 2u] = v;
                rgba[i * 4u + 3u] = 255u;
            }
        }
    }
    a->rgba = rgba;
    a->ct_dirty_y0 = 0u;
    a->ct_dirty_y1 = a->height;
    return true;
}

static inline void ui_win_atlas_drop_rgba(UiWinGlyphAtlas *a) {
    if (!a) return;
    free(a->rgba);
    a->rgba = NULL;
    a->ct_dirty_y0 = a->height;
    a->ct_dirty_y1 = 0u;
}

// Doubles atlas height until it holds need_rows (capped at UI_ATLAS_DIM). Allocates fresh zeroed
// buffers before swapping so OOM leaves existing pixels, pointers, and height untouched. Marks
// [0, new_h) dirty so a newly created GPU texture receives both old glyphs and zeroed 1 px gutters.
static inline bool ui_win_atlas_grow(UiWinGlyphAtlas *a, uint32_t need_rows) {
    if (!a || !a->r8 || a->height == 0u) return false;
    uint32_t old_h = a->height;
    uint32_t new_h = ui_win_atlas_next_height(old_h, need_rows);
    if (new_h == 0u) return false;
    if (new_h == old_h) return true;

    uint8_t *new_r8 = (uint8_t *)calloc((size_t)UI_ATLAS_DIM * new_h, 1u);
    if (!new_r8) return false;
    uint8_t *new_rgba = NULL;
    if (a->rgba) {
        new_rgba = (uint8_t *)calloc((size_t)UI_ATLAS_DIM * new_h * 4u, 1u);
        if (!new_rgba) {
            free(new_r8);
            return false;
        }
    }

    memcpy(new_r8, a->r8, (size_t)UI_ATLAS_DIM * old_h);
    free(a->r8);
    a->r8 = new_r8;
    if (a->rgba) {
        memcpy(new_rgba, a->rgba, (size_t)UI_ATLAS_DIM * old_h * 4u);
        free(a->rgba);
        a->rgba = new_rgba;
        a->ct_dirty_y0 = 0u;
        a->ct_dirty_y1 = new_h;
    } else {
        a->ct_dirty_y0 = new_h;
        a->ct_dirty_y1 = 0u;
    }
    a->height = new_h;
    a->dirty_y0 = 0u;
    a->dirty_y1 = new_h;
    return true;
}

// Reserves a uw x uh slot with 1 px gutters, growing height on demand up to UI_ATLAS_DIM.
// Sets a->full and leaves shelf coordinates untouched when the glyph cannot fit.
static inline bool ui_win_atlas_alloc(
    UiWinGlyphAtlas *a, uint32_t uw, uint32_t uh, uint32_t *ax_out, uint32_t *ay_out
) {
    if (!a || !a->r8 || a->height == 0u || uw == 0u || uh == 0u) return false;
    if (uw >= UI_ATLAS_DIM - 2u || uh >= UI_ATLAS_DIM - 2u) {
        a->full = true;
        return false;
    }
    uint32_t sx = a->shelf_x;
    uint32_t sy = a->shelf_y;
    uint32_t sh = a->shelf_h;
    if (sx + uw + 1u >= UI_ATLAS_DIM) {
        sx = 1u;
        sy += sh + 1u;
        sh = 0u;
    }
    if (sy + uh + 1u >= a->height) {
        if (sy + uh + 1u >= UI_ATLAS_DIM || !ui_win_atlas_grow(a, sy + uh + 2u)) {
            a->full = true;
            return false;
        }
    }
    a->shelf_x = sx + uw + 1u;
    a->shelf_y = sy;
    a->shelf_h = uh > sh ? uh : sh;
    if (sy < a->dirty_y0) a->dirty_y0 = sy;
    if (sy + uh > a->dirty_y1) a->dirty_y1 = sy + uh;
    if (a->rgba) {
        if (sy < a->ct_dirty_y0) a->ct_dirty_y0 = sy;
        if (sy + uh > a->ct_dirty_y1) a->ct_dirty_y1 = sy + uh;
    }
    if (ax_out) *ax_out = sx;
    if (ay_out) *ay_out = sy;
    return true;
}

static inline bool ui_win_atlas_take_dirty(UiWinGlyphAtlas *a, uint32_t *y0, uint32_t *y1) {
    if (!a || !a->r8 || a->dirty_y1 <= a->dirty_y0) return false;
    uint32_t hi = a->dirty_y1 > a->height ? a->height : a->dirty_y1;
    uint32_t lo = a->dirty_y0;
    a->dirty_y0 = a->height;
    a->dirty_y1 = 0u;
    if (hi <= lo) return false;
    *y0 = lo;
    *y1 = hi;
    return true;
}

static inline void ui_win_atlas_mark_dirty(UiWinGlyphAtlas *a, uint32_t y0, uint32_t y1) {
    if (!a || !a->r8 || y1 <= y0 || y0 >= a->height) return;
    if (y1 > a->height) y1 = a->height;
    if (y0 < a->dirty_y0) a->dirty_y0 = y0;
    if (y1 > a->dirty_y1) a->dirty_y1 = y1;
}

static inline bool ui_win_atlas_take_dirty_rgba(UiWinGlyphAtlas *a, uint32_t *y0, uint32_t *y1) {
    if (!a || !a->rgba || a->ct_dirty_y1 <= a->ct_dirty_y0) return false;
    uint32_t hi = a->ct_dirty_y1 > a->height ? a->height : a->ct_dirty_y1;
    uint32_t lo = a->ct_dirty_y0;
    a->ct_dirty_y0 = a->height;
    a->ct_dirty_y1 = 0u;
    if (hi <= lo) return false;
    *y0 = lo;
    *y1 = hi;
    return true;
}

static inline void ui_win_atlas_mark_dirty_rgba(UiWinGlyphAtlas *a, uint32_t y0, uint32_t y1) {
    if (!a || !a->rgba || y1 <= y0 || y0 >= a->height) return;
    if (y1 > a->height) y1 = a->height;
    if (y0 < a->ct_dirty_y0) a->ct_dirty_y0 = y0;
    if (y1 > a->ct_dirty_y1) a->ct_dirty_y1 = y1;
}

static inline void ui_win_atlas_mark_all_dirty(UiWinGlyphAtlas *a) {
    if (!a || !a->r8) return;
    a->dirty_y0 = 0u;
    a->dirty_y1 = a->height;
    if (a->rgba) {
        a->ct_dirty_y0 = 0u;
        a->ct_dirty_y1 = a->height;
    }
}

// Rescales the vertical (v) component of already-emitted GlyphInst UVs after mid-frame atlas
// height growth. Because old_h and new_h are powers of two in [256, 2048] and every integer in
// [0, 2048] is exact in IEEE-754 binary16 (with 1/2048 = 2^-11 >= 2^-14 min normal), scaling by
// old_h / new_h is bit-exact and avoids compiler-rt f16 libcalls on Windows MSVC.
static inline void ui_win_atlas_rescale_glyph_uv_v(
    GlyphInst *glyphs, uint32_t count, uint32_t old_h, uint32_t new_h
) {
    if (!glyphs || count == 0u || old_h == 0u || new_h == 0u || old_h == new_h) return;
    float scale = (float)old_h / (float)new_h;
    for (uint32_t i = 0u; i < count; i++) {
        uint16_t p[2], s[2];
        memcpy(p, &glyphs[i].uv_pos, sizeof(p));
        memcpy(s, &glyphs[i].uv_size, sizeof(s));
        p[1] = ui_f32_to_f16_bits(ui_f16_bits_to_f32(p[1]) * scale);
        s[1] = ui_f32_to_f16_bits(ui_f16_bits_to_f32(s[1]) * scale);
        memcpy(&glyphs[i].uv_pos, p, sizeof(p));
        memcpy(&glyphs[i].uv_size, s, sizeof(s));
    }
}

#ifdef __cplusplus
}
#endif
