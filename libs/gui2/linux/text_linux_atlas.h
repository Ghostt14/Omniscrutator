// Lazy, power-of-two growable atlas helpers and dirty tracking
// (shared by text_linux.c, icon_linux.c and wgpu_linux*.c).
#pragma once

#include "gui2_linux.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define SB_GLYPH_ATLAS_INIT_DIM 512u
#define SB_ICON_ATLAS_INIT_W    512u
#define SB_ICON_ATLAS_INIT_H    256u

// Current allocated side length of the glyph atlas in pixels (0 before the first rasterized glyph).
uint32_t sb_text_atlas_dim(const Gui2LinuxText *t);

// ---- Dirty rectangles ----
// Atlas pixels written since the renderer last uploaded them. Unlike the `out_atlas_dirty` flag of
// the shape calls, these accumulate across the base and overlay layers until taken.
#define SB_ATLAS_DIRTY_MAX 4u

typedef struct { uint32_t x0, y0, x1, y1; } SbAtlasRect; // half-open, in pixels

typedef struct {
    SbAtlasRect rects[SB_ATLAS_DIRTY_MAX];
    uint32_t    count;
} SbAtlasDirty;

static inline SbAtlasRect sb_atlas_rect_union(SbAtlasRect a, SbAtlasRect b) {
    return (SbAtlasRect){
        a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
        a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1,
    };
}

// Record a slot written at (x, y) >= (1, 1), with its one-pixel gutter so stale texels left in a
// reused GPU texture never reach linear filtering. Slots on one shelf share a rectangle.
static inline void sb_atlas_dirty_add(SbAtlasDirty *d, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (w == 0u || h == 0u) return;
    SbAtlasRect r = { x > 0u ? x - 1u : 0u, y > 0u ? y - 1u : 0u, x + w + 1u, y + h + 1u };
    if (d->count > 0u && d->rects[d->count - 1u].y0 == r.y0) {
        d->rects[d->count - 1u] = sb_atlas_rect_union(d->rects[d->count - 1u], r);
        return;
    }
    if (d->count == SB_ATLAS_DIRTY_MAX) {
        d->rects[0] = sb_atlas_rect_union(d->rects[0], d->rects[1]);
        memmove(&d->rects[1], &d->rects[2], (SB_ATLAS_DIRTY_MAX - 2u) * sizeof(SbAtlasRect));
        d->count--;
    }
    d->rects[d->count++] = r;
}

// Hand over and clear the pending rectangles. A new texture (`full`) gets every populated row;
// WebGPU zero-fills the rest, so untouched CPU pages stay untouched.
static inline uint32_t sb_atlas_dirty_take(SbAtlasDirty *d, bool full, uint32_t w, uint32_t used_h,
                                           SbAtlasRect out[SB_ATLAS_DIRTY_MAX]) {
    uint32_t n = d->count;
    d->count = 0u;
    if (full) {
        if (w == 0u || used_h == 0u) return 0u;
        out[0] = (SbAtlasRect){ 0u, 0u, w, used_h };
        return 1u;
    }
    memcpy(out, d->rects, n * sizeof(SbAtlasRect));
    return n;
}

// Rows a shelf packer has written, including the gutter below the last shelf.
static inline uint32_t sb_atlas_used_rows(uint32_t pen_y, uint32_t shelf_h, uint32_t h) {
    if (shelf_h == 0u && pen_y <= 1u) return 0u;
    uint32_t rows = pen_y + shelf_h + 1u;
    return rows < h ? rows : h;
}

uint32_t sb_text_atlas_take_dirty(Gui2LinuxText *t, bool full, SbAtlasRect out[SB_ATLAS_DIRTY_MAX]);
uint32_t sb_icon_atlas_take_dirty(Gui2LinuxIcon *ic, bool full, SbAtlasRect out[SB_ATLAS_DIRTY_MAX]);

static inline uint32_t sb_atlas_next_pow2(uint32_t need, uint32_t min_dim, uint32_t max_dim) {
    uint32_t d = min_dim;
    while (d < need && d < max_dim) d *= 2u;
    return d > max_dim ? max_dim : d;
}

// Rescale normalized UVs of already-emitted GlyphInsts after a power-of-two atlas dimension change.
// Multiplying by a power-of-two ratio is exact in IEEE 754 binary16 (exponent shift only).
static inline void sb_atlas_rescale_uvs(GlyphInst *insts, uint32_t start, uint32_t end,
                                        float sx, float sy) {
    if (!insts || start >= end || (sx == 1.0f && sy == 1.0f)) return;
    for (uint32_t i = start; i < end; i++) {
        insts[i].uv_pos[0]  = (_Float16)((float)insts[i].uv_pos[0]  * sx);
        insts[i].uv_pos[1]  = (_Float16)((float)insts[i].uv_pos[1]  * sy);
        insts[i].uv_size[0] = (_Float16)((float)insts[i].uv_size[0] * sx);
        insts[i].uv_size[1] = (_Float16)((float)insts[i].uv_size[1] * sy);
    }
}

// Grow (or lazily allocate) a square R8 atlas to new_dim, preserving existing pixels at their
// exact (x, y) coordinates so cached GlyphEntry pixel rects remain valid.
static inline bool sb_r8_atlas_grow(uint8_t **io_pixels, uint32_t *io_dim, uint32_t new_dim) {
    uint32_t old_dim = *io_dim;
    if (new_dim <= old_dim) return *io_pixels != NULL;
    uint8_t *buf = (uint8_t *)calloc((size_t)new_dim * new_dim, 1u);
    if (!buf) return false;
    if (*io_pixels && old_dim > 0u) {
        for (uint32_t r = 0; r < old_dim; r++) {
            memcpy(buf + (size_t)r * new_dim, *io_pixels + (size_t)r * old_dim, old_dim);
        }
        free(*io_pixels);
    }
    *io_pixels = buf;
    *io_dim = new_dim;
    return true;
}

// Reserve a (gw x gh) slot using shelf packing, allocating lazily at SB_GLYPH_ATLAS_INIT_DIM and
// doubling up to max_dim before reporting *out_full = true. Does not advance pen_x/pen_y/shelf_h;
// the caller commits them once rasterization succeeds.
static inline bool sb_r8_atlas_reserve(
    uint8_t **io_pixels, uint32_t *io_dim, uint32_t max_dim,
    uint32_t pen_x, uint32_t pen_y, uint32_t shelf_h,
    uint32_t gw, uint32_t gh,
    uint32_t *out_px, uint32_t *out_py, uint32_t *out_sh,
    bool *out_grew, bool *out_full
) {
    if (out_grew) *out_grew = false;
    if (out_full) *out_full = false;
    if (gw + 3u > max_dim || gh + 3u > max_dim) return false;
    uint32_t dim = *io_dim;
    if (dim == 0u || !*io_pixels) {
        uint32_t need = gw > gh ? gw : gh;
        uint32_t init_dim = sb_atlas_next_pow2(need + 3u, SB_GLYPH_ATLAS_INIT_DIM, max_dim);
        if (!sb_r8_atlas_grow(io_pixels, io_dim, init_dim)) return false;
        dim = *io_dim;
        if (out_grew) *out_grew = true;
    }
    for (;;) {
        uint32_t px = pen_x, py = pen_y, sh = shelf_h;
        if (px + gw + 2u >= dim) { px = 1u; py += sh + 2u; sh = 0u; }
        if (px + gw + 2u < dim && py + gh + 2u < dim) {
            *out_px = px;
            *out_py = py;
            *out_sh = sh;
            return true;
        }
        if (dim >= max_dim) {
            if (out_full) *out_full = true;
            return false;
        }
        uint32_t next_dim = dim * 2u > max_dim ? max_dim : dim * 2u;
        if (!sb_r8_atlas_grow(io_pixels, io_dim, next_dim)) return false;
        dim = *io_dim;
        if (out_grew) *out_grew = true;
    }
}

// Current allocated dimensions of the CPU BGRA8 icon atlas in pixels (0x0 before the first icon).
void sb_icon_atlas_size(const Gui2LinuxIcon *ic, uint32_t *out_w, uint32_t *out_h);

// BGRA8 atlas storage is mapped directly: pages stay untouched until written, and freeing
// returns them to the OS instead of leaving them in the malloc heap.
static inline uint8_t *sb_bgra_atlas_alloc(uint32_t w, uint32_t h) {
    void *p = mmap(NULL, (size_t)w * h * 4u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : (uint8_t *)p;
}

static inline void sb_bgra_atlas_free(uint8_t *pixels, uint32_t w, uint32_t h) {
    if (pixels) munmap(pixels, (size_t)w * h * 4u);
}

// Grow (or lazily allocate) a BGRA8 atlas to at least (new_w x new_h), preserving existing pixels
// at their exact (x, y) coordinates so cached IconEntry pixel rects remain valid.
// Release the result with sb_bgra_atlas_free.
static inline bool sb_bgra_atlas_grow(uint8_t **io_pixels, uint32_t *io_w, uint32_t *io_h,
                                      uint32_t new_w, uint32_t new_h) {
    uint32_t old_w = *io_w, old_h = *io_h;
    if (new_w < old_w) new_w = old_w;
    if (new_h < old_h) new_h = old_h;
    if (new_w == old_w && new_h == old_h) return *io_pixels != NULL;
    if (new_w == 0u || new_h == 0u) return false;
    uint8_t *buf = sb_bgra_atlas_alloc(new_w, new_h);
    if (!buf) return false;
    if (*io_pixels && old_w > 0u && old_h > 0u) {
        size_t old_row = (size_t)old_w * 4u;
        size_t new_row = (size_t)new_w * 4u;
        for (uint32_t r = 0; r < old_h; r++) {
            memcpy(buf + (size_t)r * new_row, *io_pixels + (size_t)r * old_row, old_row);
        }
        sb_bgra_atlas_free(*io_pixels, old_w, old_h);
    }
    *io_pixels = buf;
    *io_w = new_w;
    *io_h = new_h;
    return true;
}


// Reserve an (iw x ih) BGRA8 slot using shelf packing, allocating lazily at
// SB_ICON_ATLAS_INIT_W x SB_ICON_ATLAS_INIT_H (512x256) and doubling dimensions up to
// max_w x max_h in a single reallocation before reporting *out_full = true.
static inline bool sb_bgra_atlas_reserve_in(
    uint8_t **io_pixels, uint32_t *io_w, uint32_t *io_h, uint32_t max_w, uint32_t max_h,
    uint32_t pen_x, uint32_t pen_y, uint32_t shelf_h,
    uint32_t iw, uint32_t ih,
    uint32_t *out_px, uint32_t *out_py, uint32_t *out_sh,
    bool *out_grew, bool *out_full
) {
    if (out_grew) *out_grew = false;
    if (out_full) *out_full = false;
    uint32_t tw = (*io_pixels && *io_w > 0u) ? *io_w : sb_atlas_next_pow2(iw + 4u, SB_ICON_ATLAS_INIT_W, max_w);
    uint32_t th = (*io_pixels && *io_h > 0u) ? *io_h : sb_atlas_next_pow2(ih + 4u, SB_ICON_ATLAS_INIT_H, max_h);
    uint32_t px = 0u, py = 0u, sh = 0u;
    for (;;) {
        px = pen_x; py = pen_y; sh = shelf_h;
        if (px + iw + 2u >= tw) { px = 1u; py += sh + 2u; sh = 0u; }
        if (px + iw + 2u < tw && py + ih + 2u < th) break;
        if (tw >= max_w && th >= max_h) {
            if (out_full) *out_full = true;
            return false;
        }
        if (px + iw + 2u >= tw && tw < max_w) {
            tw = tw * 2u > max_w ? max_w : tw * 2u;
        } else if (th < tw && th < max_h) {
            th = th * 2u > max_h ? max_h : th * 2u;
        } else if (tw < max_w) {
            tw = tw * 2u > max_w ? max_w : tw * 2u;
        } else {
            th = th * 2u > max_h ? max_h : th * 2u;
        }
    }
    if (!*io_pixels || tw != *io_w || th != *io_h) {
        if (!sb_bgra_atlas_grow(io_pixels, io_w, io_h, tw, th)) return false;
        if (out_grew) *out_grew = true;
    }
    *out_px = px;
    *out_py = py;
    *out_sh = sh;
    return true;
}

// Same, bounded by a max_dim x max_dim square. A slot no atlas of that size holds is rejected
// without reporting full.
static inline bool sb_bgra_atlas_reserve(
    uint8_t **io_pixels, uint32_t *io_w, uint32_t *io_h, uint32_t max_dim,
    uint32_t pen_x, uint32_t pen_y, uint32_t shelf_h,
    uint32_t iw, uint32_t ih,
    uint32_t *out_px, uint32_t *out_py, uint32_t *out_sh,
    bool *out_grew, bool *out_full
) {
    if (iw + 3u >= max_dim || ih + 3u >= max_dim) {
        if (out_grew) *out_grew = false;
        if (out_full) *out_full = false;
        return false;
    }
    return sb_bgra_atlas_reserve_in(io_pixels, io_w, io_h, max_dim, max_dim, pen_x, pen_y, shelf_h,
                                    iw, ih, out_px, out_py, out_sh, out_grew, out_full);
}

// Icon atlas size limits, in growth order. The soft cap depends on the backing scale and holds
// about two or more screens of the emoji grid (up to 7 rows x 8 cells of 46 pt):
// 210 cells at 1x in 1024x512, 100 at 2x in 1024x1024, 98 at 3x in 2048x1024.
#define SB_ICON_ATLAS_TIERS 4u
static const uint32_t sb_icon_atlas_tiers[SB_ICON_ATLAS_TIERS][2] = {
    { 1024u, 512u }, { 1024u, 1024u }, { 2048u, 1024u }, { GUI2_LINUX_ICON_ATLAS_DIM, GUI2_LINUX_ICON_ATLAS_DIM },
};

static inline uint32_t sb_icon_atlas_soft_tier(float scale) {
    if (scale <= 1.0f) return 0u;
    return scale <= 2.0f ? 1u : 2u;
}

static inline uint32_t sb_icon_atlas_tier_area(uint32_t tier) {
    return sb_icon_atlas_tiers[tier][0] * sb_icon_atlas_tiers[tier][1];
}

// Drop cached icons the last frame did not draw and repack the rest into the smallest atlas.
// Call between frames, when the panel hides.
void sb_icon_atlas_trim(Gui2LinuxIcon *ic);
