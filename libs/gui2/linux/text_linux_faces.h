// Shared FreeType faces for text_linux.c. Every FontSlot that opens the same (path, face_index)
// borrows one refcounted FT_Face and cairo_font_face_t and owns only its FT_Size, so the
// autofitter, glyph slot and HarfBuzz layout state exist per font file, not per (size, weight).
// Call sb_text_activate_slot() before any size-dependent FreeType call and
// sb_text_shape_font() right before hb_shape().
#pragma once

#include "emoji_linux.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SIZES_H
#include <hb.h>
#include <hb-ft.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SB_SHARED_FACES    32u
// hb_ft_font_changed() drops hb-ft's advance cache, and a frame interleaves a few sizes of one
// face. Keeping a few hb-ft fonts per face, each bound to one scale, avoids that on every run.
#define SB_SHARED_HB_FONTS 4u

typedef struct {
    hb_font_t *font;
    FT_Fixed   x_scale, y_scale; // The only size inputs hb_ft_font_changed() reads.
    uint32_t   used;
} SharedHbFont;

typedef struct {
    FT_Face            ft_face;
    FT_Size            base_size;   // Created by FT_New_Face; parked on when the active size is freed.
    FT_Size            active_size; // Slot size now selected on ft_face, or NULL.
    cairo_font_face_t *cairo_face;  // Scalable color fonts only; Cairo sizes it on every draw.
    char              *path;
    int                face_index;
    uint32_t           refs;        // 0 = free entry.
    uint32_t           hb_tick;
    SharedHbFont       hb[SB_SHARED_HB_FONTS];
} SharedFace;

typedef struct {
    SharedFace faces[SB_SHARED_FACES];
} SharedFacePool;

// One FontSlot's hold on a SharedFace.
typedef struct {
    SharedFace *shared;
    FT_Size     ft_size;
    // Transform left by this slot's last rasterized glyph. Restored on activation so later loads
    // (and hb-ft contour points in older HarfBuzz) see what a private FT_Face would have kept.
    uint8_t     subbin;
    bool        sheared;
} SharedFaceSlot;

static inline void sb_shared_face_release(SharedFace *sf) {
    if (!sf || sf->refs == 0u || --sf->refs > 0u) return;
    for (uint32_t i = 0u; i < SB_SHARED_HB_FONTS; i++) {
        if (sf->hb[i].font) hb_font_destroy(sf->hb[i].font);
    }
    if (sf->cairo_face) cairo_font_face_destroy(sf->cairo_face);
    FT_Done_Face(sf->ft_face);
    free(sf->path);
    memset(sf, 0, sizeof(*sf));
}

static inline SharedFace *sb_shared_face_acquire(SharedFacePool *pool, FT_Library ft, const char *path, int face_index) {
    if (face_index < 0) face_index = 0;
    SharedFace *sf = NULL;
    for (uint32_t i = 0u; i < SB_SHARED_FACES; i++) {
        SharedFace *e = &pool->faces[i];
        if (e->refs == 0u) {
            if (!sf) sf = e;
        } else if (e->face_index == face_index && strcmp(e->path, path) == 0) {
            e->refs++;
            return e;
        }
    }
    if (!sf) return NULL;
    char *copy = strdup(path);
    if (!copy) return NULL;
    FT_Face face = NULL;
    if (FT_New_Face(ft, path, (FT_Long)face_index, &face) != 0) {
        free(copy);
        return NULL;
    }
    sf->ft_face = face;
    sf->base_size = face->size;
    sf->path = copy;
    sf->face_index = face_index;
    sf->refs = 1u;
    if (FT_HAS_COLOR(face) && FT_IS_SCALABLE(face)) sf->cairo_face = sb_emoji_cairo_face_from_file(path, face_index);
    return sf;
}

static inline void sb_text_slot_set_transform(SharedFaceSlot *s, uint32_t subbin, bool sheared) {
    FT_Vector delta = { (FT_Pos)(subbin * 16u), 0 };
    // 16.16 shear of tan(12°) for an oblique stand-in; a true italic face draws as it is.
    FT_Matrix shear = { 0x10000, 0x3666, 0, 0x10000 };
    s->subbin = (uint8_t)subbin;
    s->sheared = sheared;
    FT_Set_Transform(s->shared->ft_face, sheared ? &shear : NULL, &delta);
}

// Select this slot's FT_Size and leftover transform on its shared face.
static inline void sb_text_activate_slot(SharedFaceSlot *s) {
    SharedFace *sf = s->shared;
    if (sf->active_size == s->ft_size) return;
    (void)FT_Activate_Size(s->ft_size);
    sf->active_size = s->ft_size;
    sb_text_slot_set_transform(s, s->subbin, s->sheared);
}

// Activate the slot and return an hb-ft font synced to its size, valid until the next call.
static inline hb_font_t *sb_text_shape_font(SharedFaceSlot *s) {
    sb_text_activate_slot(s);
    SharedFace *sf = s->shared;
    const FT_Size_Metrics *m = &s->ft_size->metrics;
    SharedHbFont *pick = &sf->hb[0];
    for (uint32_t i = 0u; i < SB_SHARED_HB_FONTS; i++) {
        SharedHbFont *h = &sf->hb[i];
        if (h->font && h->x_scale == m->x_scale && h->y_scale == m->y_scale) {
            h->used = ++sf->hb_tick;
            return h->font;
        }
        if (h->used < pick->used) pick = h;
    }
    if (pick->font) {
        hb_ft_font_changed(pick->font); // Keeps the load flags set at creation.
    } else {
        pick->font = hb_ft_font_create_referenced(sf->ft_face);
        if (pick->font && FT_HAS_COLOR(sf->ft_face)) hb_ft_font_set_load_flags(pick->font, FT_LOAD_COLOR);
    }
    pick->x_scale = m->x_scale;
    pick->y_scale = m->y_scale;
    pick->used = ++sf->hb_tick;
    return pick->font;
}

static inline void sb_text_slot_release(SharedFaceSlot *s) {
    SharedFace *sf = s->shared;
    if (!sf) return;
    if (s->ft_size) {
        if (sf->active_size == s->ft_size) {
            (void)FT_Activate_Size(sf->base_size);
            sf->active_size = NULL;
        }
        (void)FT_Done_Size(s->ft_size);
    }
    sb_shared_face_release(sf);
    memset(s, 0, sizeof(*s));
}

// Bind `s` to the shared face for (path, face_index) with a fresh FT_Size at em_px, left active.
static inline bool sb_text_slot_open(SharedFacePool *pool, FT_Library ft, const char *path, int face_index,
                                     float em_px, SharedFaceSlot *s, float *out_bitmap_scale) {
    memset(s, 0, sizeof(*s));
    s->shared = sb_shared_face_acquire(pool, ft, path, face_index);
    if (!s->shared) return false;
    FT_Face face = s->shared->ft_face;
    if (FT_New_Size(face, &s->ft_size) != 0) {
        s->ft_size = NULL;
        sb_text_slot_release(s);
        return false;
    }
    sb_text_activate_slot(s);
    (void)sb_emoji_select_ft_size(face, em_px, out_bitmap_scale);
    return true;
}
