// Pure preview sizing and cache budget policy shared by the macOS (thumb_cache.h) and
// Windows (icons_win.c) thumbnail caches. No OS headers so unit tests run anywhere.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "switchblade_abi.h"

// Longest edge of a preview, in both logical and texture pixels.
#define SB_TCACHE_PREVIEW_MAX_PX 1536u
// Total RGBA8 bytes held by cached textures. One maximum-size preview (9 MiB) always fits,
// with room to spare for a full panel of grid cards.
#define SB_TCACHE_BUDGET_BYTES (24uLL * 1024uLL * 1024uLL)
// Marks preview and card keys so queued, ready and cached entries can be found on hide
// without extra state. Bit 63 stays reserved for macOS contact keys.
#define SB_TCACHE_PREVIEW_KEY (UINT64_C(1) << 62)
#define SB_TCACHE_CARD_KEY    (UINT64_C(1) << 61)
#define SB_TCACHE_HIDE_MASK   (SB_TCACHE_PREVIEW_KEY | SB_TCACHE_CARD_KEY)
// Total inset materialize_host_media (src/ui/ui_helpers.blood) leaves inside a preview stage.
#define SB_TCACHE_STAGE_INSET 20u

typedef struct {
    uint16_t logical_w, logical_h; // reported in the handle; the UI lays out from these
    uint16_t tex_w, tex_h;         // size of the cached texture
    double   radius;               // corner radius in texture pixels
} SbPreviewPlan;

// Per-slot accounting, embedded in each platform's slot struct. bytes == 0 marks a free slot.
typedef struct {
    uint64_t lru;
    uint32_t bytes;
} SbThumbUse;

static inline uint32_t sb_tcache_bytes(uint32_t w, uint32_t h) {
    return w * h * 4u;
}

static inline uint16_t sb_tcache_px(double v, uint32_t hi) {
    if (!(v >= 1.0)) return 1u;
    return (uint16_t)(v >= (double)hi ? hi : (uint32_t)v);
}

static inline double sb_tcache_scale(float scale) {
    if (!(scale > 0.0f)) return 1.0;
    return scale > 8.0f ? 8.0 : (double)scale;
}

// Plans a preview for an upright source of src_w x src_h pixels drawn in a stage_w x stage_h pt
// box. The logical size is the source capped at 1536 px. The texture is the size the UI draws
// that logical image at, in device pixels, and never larger than the logical size.
static inline SbPreviewPlan sb_tcache_preview_plan(uint32_t src_w, uint32_t src_h,
                                                   uint32_t stage_w, uint32_t stage_h,
                                                   uint32_t rad_milli, float scale) {
    SbPreviewPlan p = { 0, 0, 0, 0, 0.0 };
    if (src_w == 0u || src_h == 0u) return p;

    const uint32_t cap = SB_TCACHE_PREVIEW_MAX_PX;
    p.logical_w = (uint16_t)(src_w > cap ? cap : src_w);
    p.logical_h = (uint16_t)(src_h > cap ? cap : src_h);
    if (src_w > cap || src_h > cap) {
        double k = fmin((double)cap / (double)src_w, (double)cap / (double)src_h);
        p.logical_w = sb_tcache_px(round((double)src_w * k), cap);
        p.logical_h = sb_tcache_px(round((double)src_h * k), cap);
    }
    double lw = (double)p.logical_w, lh = (double)p.logical_h;

    double box_w = stage_w > SB_TCACHE_STAGE_INSET ? (double)(stage_w - SB_TCACHE_STAGE_INSET) : 320.0;
    double box_h = stage_h > SB_TCACHE_STAGE_INSET ? (double)(stage_h - SB_TCACHE_STAGE_INSET) : 240.0;
    double fit = fmin(fmin(box_w / lw, box_h / lh), 1.0);

    double k = fit * sb_tcache_scale(scale);
    p.tex_w = p.logical_w;
    p.tex_h = p.logical_h;
    if (k < 1.0) {
        // Round up so the texture always covers the drawn pixels.
        p.tex_w = sb_tcache_px(ceil(lw * k - 1e-6), p.logical_w);
        p.tex_h = sb_tcache_px(ceil(lh * k - 1e-6), p.logical_h);
    }

    // Round proportionally to the stage so corners keep their on-screen radius.
    double r_pt = rad_milli > 0u ? (double)rad_milli / 16.0 : 9.0;
    double r_logical = fmin(r_pt / fmax(fit, 0.05), fmin(lw, lh) * 0.28);
    p.radius = r_logical * ((double)p.tex_w / lw);
    return p;
}

// Previews and cards (GIF, screenshot, plugin, link) are released when the panel hides;
// mini row icons, favicons and contacts stay warm so list rows do not pop in.
static inline bool sb_tcache_kind_release_on_hide(uint64_t kind) {
    return kind == SWITCHBLADE_THUMB_PREVIEW || kind == SWITCHBLADE_THUMB_CARD;
}

// Tags a non-contact cache key by kind. Preview keys also fold in the scale their texture
// was sized for; card keys already encode device-pixel dimensions and only set the card bit.
static inline uint64_t sb_tcache_tag_key(uint64_t key, uint64_t kind, float scale) {
    key &= ~SB_TCACHE_HIDE_MASK;
    if (kind == SWITCHBLADE_THUMB_PREVIEW) {
        uint64_t q = (uint64_t)llround(sb_tcache_scale(scale) * 100.0);
        key = (key ^ (q * UINT64_C(0x9E3779B97F4A7C15))) * UINT64_C(1099511628211);
        return (key & ~((UINT64_C(1) << 63) | SB_TCACHE_CARD_KEY)) | SB_TCACHE_PREVIEW_KEY;
    }
    if (sb_tcache_kind_release_on_hide(kind)) {
        return (key & ~(UINT64_C(1) << 63)) | SB_TCACHE_CARD_KEY;
    }
    return key ? key : 1uLL;
}

static inline bool sb_tcache_is_preview(uint64_t key) {
    return (key >> 62) == 1u;
}

static inline bool sb_tcache_release_on_hide(uint64_t key) {
    return (key & (UINT64_C(1) << 63)) == 0u && (key & SB_TCACHE_HIDE_MASK) != 0u;
}

// `first` points at slot 0's SbThumbUse; `stride` is the size of one platform slot.
static inline const SbThumbUse *sb_tcache_use_at(const SbThumbUse *first, size_t stride, uint32_t i) {
    return (const SbThumbUse *)(const void *)((const char *)first + stride * (size_t)i);
}

static inline uint64_t sb_tcache_used_bytes(const SbThumbUse *first, size_t stride, uint32_t cap) {
    uint64_t used = 0u;
    for (uint32_t i = 0u; i < cap; i++) used += sb_tcache_use_at(first, stride, i)->bytes;
    return used;
}

// Returns the least recently used slot to evict before `need` more bytes fit within `cap` slots
// and `budget` bytes, or `cap` when nothing has to go. Callers free the victim and ask again.
// An entry larger than the whole budget empties the cache and is then admitted alone.
static inline uint32_t sb_tcache_victim(const SbThumbUse *first, size_t stride, uint32_t cap,
                                        uint64_t need, uint64_t budget) {
    uint64_t used = 0u;
    uint32_t oldest = cap;
    uint64_t oldest_lru = 0u;
    bool have_free = false;
    for (uint32_t i = 0u; i < cap; i++) {
        const SbThumbUse *u = sb_tcache_use_at(first, stride, i);
        if (u->bytes == 0u) { have_free = true; continue; }
        used += u->bytes;
        if (oldest == cap || u->lru < oldest_lru) { oldest = i; oldest_lru = u->lru; }
    }
    if (have_free && used + need <= budget) return cap;
    return oldest;
}

// Returns the first free slot, or `cap` when every slot is taken.
static inline uint32_t sb_tcache_free_slot(const SbThumbUse *first, size_t stride, uint32_t cap) {
    for (uint32_t i = 0u; i < cap; i++) {
        if (sb_tcache_use_at(first, stride, i)->bytes == 0u) return i;
    }
    return cap;
}
