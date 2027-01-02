// Icon atlas cache: lookup, soft size cap, mid-frame compaction and trimming
// (included by libs/gui2/linux/icon_linux.c).
#pragma once

#define ICON_MAP_CAP   2048u
#define ICON_MAP_PROBE 48u
#define ICON_TIER_MAX  (SB_ICON_ATLAS_TIERS - 1u)

typedef struct {
    uint64_t key;
    uint64_t src_hash; // FNV-1a of the source string (icon path), for per-path eviction
    uint16_t u0, v0;
    uint16_t w, h;
    bool     used;
    bool     evicted;  // tombstone: reclaimed on the next write, skipped on lookup
    uint32_t frame;    // last frame that drew this icon
} IconEntry;

struct Gui2LinuxIcon {
    FT_Library ft;
    FT_Face    emoji_face;
    cairo_font_face_t *emoji_cairo;
    hb_font_t *emoji_hb;
    hb_buffer_t *emoji_buf;
    IconEntry  map[ICON_MAP_CAP];
    uint8_t   *atlas; // BGRA8 premultiplied, lazy 512x256 growing up to 2048x2048
    uint32_t   atlas_w, atlas_h;
    uint32_t   pen_x, pen_y, shelf_h;
    SbAtlasDirty upload;
    uint32_t   tier, soft_tier; // current and scale-derived limits in sb_icon_atlas_tiers
    uint32_t   frame;
    bool       dirty;
    bool       reset_pending;
    bool       can_move;  // every instance emitted this frame is in `insts` and may be remapped
    bool       compacted; // at most one compaction per frame
    // The shape call in progress.
    const IconRun *runs;
    uint32_t       run_count;
    const uint8_t *text;
    uint64_t       text_len;
    float          scale;
    GlyphInst     *insts;
    uint32_t       inst_end;
};

static bool draw_emoji_ft(Gui2LinuxIcon *ic, cairo_t *cr, cairo_surface_t *surf, const uint8_t *utf8, uint32_t len, uint32_t px_w, uint32_t px_h);

static uint32_t icon_slot(uint64_t key) {
    return (uint32_t)((key * 11400714819323198485uLL) >> 53) & (ICON_MAP_CAP - 1u);
}

static uint32_t icon_area(uint32_t w, uint32_t h) { return (w + 2u) * (h + 2u); }

static bool icon_live(const Gui2LinuxIcon *ic, const IconEntry *e) {
    return e->used && !e->evicted && e->frame == ic->frame;
}

// Find `key`, or else the slot to insert it at (NULL when the probe window is full).
static IconEntry *icon_find(Gui2LinuxIcon *ic, uint64_t key, IconEntry **out_free) {
    uint32_t h = icon_slot(key);
    IconEntry *victim = NULL;
    for (uint32_t probe = 0; probe < ICON_MAP_PROBE; probe++) {
        IconEntry *e = &ic->map[(h + probe) & (ICON_MAP_CAP - 1u)];
        if (e->used && !e->evicted && e->key == key) return e;
        if (!e->used || e->evicted) {
            if (!victim) victim = e;
            if (!e->used) break; // empty slot ends the probe: nothing further matches
        }                        // evicted tombstone: keep probing for a live match
    }
    if (out_free) *out_free = victim;
    return NULL;
}

static void icon_clamp_px(uint8_t base_kind, uint32_t *io_w, uint32_t *io_h) {
    uint32_t px_w = *io_w < 2u ? 2u : *io_w;
    uint32_t px_h = *io_h < 2u ? 2u : *io_h;
    if (base_kind == GUI2_ICON_THUMB) {
        uint32_t mx = px_w > px_h ? px_w : px_h;
        if (mx > 512u) {
            double sc = 512.0 / (double)mx;
            px_w = (uint32_t)fmax(8.0, round((double)px_w * sc));
            px_h = (uint32_t)fmax(8.0, round((double)px_h * sc));
        }
    } else {
        if (px_w > 256u) px_w = 256u;
        if (px_h > 256u) px_h = 256u;
    }
    *io_w = px_w;
    *io_h = px_h;
}

static uint64_t icon_key(uint64_t sh, uint8_t base_kind, uint8_t weight, uint16_t size_milli, uint32_t px_w, uint32_t px_h) {
    return sh ^ ((uint64_t)base_kind << 56) ^ ((uint64_t)weight << 48) ^ ((uint64_t)size_milli << 32) ^ ((uint64_t)px_w << 16) ^ (uint64_t)px_h;
}

static uint32_t icon_run_px(float pt, float scale) {
    return (uint32_t)fmaxf(2.0f, roundf(pt * scale));
}

// Mark cached icons that later runs of this frame (either layer) will draw, so a compaction
// triggered early in the frame keeps them.
static void icon_mark_frame(Gui2LinuxIcon *ic) {
    for (uint32_t ri = 0; ri < ic->run_count; ri++) {
        const IconRun *ir = &ic->runs[ri];
        uint8_t kind = ir->kind & 0x3Fu;
        if (kind == GUI2_ICON_CAMERA_FEED) continue;
        if (ir->byte_len > 0 && (uint64_t)ir->byte_off + ir->byte_len > ic->text_len) continue;
        if (kind == GUI2_ICON_SF_SYMBOL && ir->rgba[3] == 0u) continue;
        uint32_t w = icon_run_px(ir->rect[2], ic->scale), h = icon_run_px(ir->rect[3], ic->scale);
        uint8_t weight = ir->weight;
        uint16_t size_milli = ir->size_milli;
        if (kind == GUI2_ICON_PREWARM) {
            if (ir->byte_len == 0) continue;
            kind = GUI2_ICON_FILE_PATH; weight = 0; size_milli = 0; w = h = 64u;
        }
        icon_clamp_px(kind, &w, &h);
        uint64_t sh = sb_icon_fnv1a_bytes(ir->byte_len > 0 ? ic->text + ir->byte_off : (const uint8_t *)"", ir->byte_len);
        IconEntry *e = icon_find(ic, icon_key(sh, kind, weight, size_milli, w, h), NULL);
        if (e) e->frame = ic->frame;
    }
}

typedef struct {
    IconEntry e;
    uint16_t  old_u, old_v, slot;
} IconMoved;

static int icon_moved_cmp(const void *a, const void *b) {
    const IconMoved *ma = (const IconMoved *)a, *mb = (const IconMoved *)b;
    if (ma->old_v != mb->old_v) return ma->old_v < mb->old_v ? -1 : 1;
    return ma->old_u < mb->old_u ? -1 : (ma->old_u > mb->old_u ? 1 : 0);
}

static void icon_set_uv(GlyphInst *g, const IconEntry *e) {
    float inv_dim = 1.0f / (float)GUI2_LINUX_ICON_ATLAS_DIM;
    g->uv_pos = (blood_f16x2){ (_Float16)((float)e->u0 * inv_dim), (_Float16)((float)e->v0 * inv_dim) };
    g->uv_size = (blood_f16x2){ (_Float16)((float)e->w * inv_dim), (_Float16)((float)e->h * inv_dim) };
}

static void icon_atlas_clear(Gui2LinuxIcon *ic) {
    memset(ic->map, 0, sizeof(ic->map));
    sb_bgra_atlas_free(ic->atlas, ic->atlas_w, ic->atlas_h);
    ic->atlas = NULL;
    ic->atlas_w = ic->atlas_h = 0u;
    ic->pen_x = 1u; ic->pen_y = 1u; ic->shelf_h = 0u;
    ic->upload.count = 0u;
    ic->tier = ic->soft_tier;
    ic->reset_pending = false;
}

// Repack the icons this frame uses (or `all` cached ones) into a new atlas of at most `tier`,
// dropping the rest, and point already-emitted instances at their new slots. The new atlas starts
// at init_w x init_h (bounded by `tier`), or lazily when those are 0. Leaves everything intact on failure.
static bool icon_atlas_compact(Gui2LinuxIcon *ic, uint32_t tier, uint32_t init_w, uint32_t init_h, bool all) {
    IconMoved *moved = (IconMoved *)malloc(ICON_MAP_CAP * sizeof(IconMoved));
    if (!moved) return false;
    uint32_t n = 0u;
    for (uint32_t i = 0; i < ICON_MAP_CAP; i++) {
        const IconEntry *e = &ic->map[i];
        if (all ? (e->used && !e->evicted) : icon_live(ic, e)) moved[n++] = (IconMoved){ *e, e->u0, e->v0, 0u };
    }
    qsort(moved, n, sizeof(IconMoved), icon_moved_cmp);

    // Assign map slots up front so a probe overflow aborts before anything changes.
    uint8_t taken[ICON_MAP_CAP] = { 0 };
    for (uint32_t i = 0; i < n; i++) {
        uint32_t s = icon_slot(moved[i].e.key), probe = 0u;
        while (probe < ICON_MAP_PROBE && taken[s]) { s = (s + 1u) & (ICON_MAP_CAP - 1u); probe++; }
        if (probe == ICON_MAP_PROBE) { free(moved); return false; }
        taken[s] = 1u;
        moved[i].slot = (uint16_t)s;
    }

    uint32_t max_w = sb_icon_atlas_tiers[tier][0], max_h = sb_icon_atlas_tiers[tier][1];
    uint8_t *buf = NULL;
    uint32_t w = 0u, h = 0u, pen_x = 1u, pen_y = 1u, shelf = 0u;
    bool ok = true;
    if (init_w > 0u && init_h > 0u) {
        ok = sb_bgra_atlas_grow(&buf, &w, &h, init_w < max_w ? init_w : max_w, init_h < max_h ? init_h : max_h);
    }
    for (uint32_t i = 0; ok && i < n; i++) {
        IconEntry *e = &moved[i].e;
        uint32_t px = 0u, py = 0u, sh = 0u;
        ok = sb_bgra_atlas_reserve_in(&buf, &w, &h, max_w, max_h, pen_x, pen_y, shelf, e->w, e->h,
                                      &px, &py, &sh, NULL, NULL);
        if (!ok) break;
        for (uint32_t r = 0; r < e->h; r++) {
            memcpy(buf + ((size_t)(py + r) * w + px) * 4u,
                   ic->atlas + ((size_t)(e->v0 + r) * ic->atlas_w + e->u0) * 4u, (size_t)e->w * 4u);
        }
        e->u0 = (uint16_t)px; e->v0 = (uint16_t)py;
        pen_x = px + e->w + 2u; pen_y = py;
        shelf = e->h > sh ? e->h : sh;
    }
    if (!ok) {
        sb_bgra_atlas_free(buf, w, h);
        free(moved);
        return false;
    }

    icon_atlas_clear(ic);
    ic->atlas = buf; ic->atlas_w = w; ic->atlas_h = h;
    ic->pen_x = pen_x; ic->pen_y = pen_y; ic->shelf_h = shelf;
    ic->tier = tier;
    ic->dirty = true;
    for (uint32_t i = 0; i < n; i++) ic->map[moved[i].slot] = moved[i].e;
    uint32_t rows = sb_atlas_used_rows(pen_y, shelf, h);
    if (rows > 0u) {
        ic->upload.rects[0] = (SbAtlasRect){ 0u, 0u, w, rows };
        ic->upload.count = 1u;
    }
    for (uint32_t i = 0; i < ic->inst_end; i++) {
        GlyphInst *g = &ic->insts[i];
        IconMoved probe = {
            .old_u = (uint16_t)lroundf((float)g->uv_pos[0] * (float)GUI2_LINUX_ICON_ATLAS_DIM),
            .old_v = (uint16_t)lroundf((float)g->uv_pos[1] * (float)GUI2_LINUX_ICON_ATLAS_DIM),
        };
        const IconMoved *m = (const IconMoved *)bsearch(&probe, moved, n, sizeof(IconMoved), icon_moved_cmp);
        if (m) icon_set_uv(g, &m->e);
    }
    free(moved);
    return true;
}

typedef struct { uint32_t live, total, live_n, total_n; } IconUsage;

static IconUsage icon_usage(const Gui2LinuxIcon *ic) {
    IconUsage u = { 0 };
    for (uint32_t i = 0; i < ICON_MAP_CAP; i++) {
        const IconEntry *e = &ic->map[i];
        if (!e->used) continue;
        uint32_t a = icon_area(e->w, e->h);
        u.total += a; u.total_n++;
        if (icon_live(ic, e)) { u.live += a; u.live_n++; }
    }
    return u;
}

// Smallest limit, from the soft cap up, that this frame's icons fill at most halfway.
static uint32_t icon_tier_for(const Gui2LinuxIcon *ic, uint32_t need) {
    uint32_t tier = ic->soft_tier;
    while (tier < ICON_TIER_MAX && need * 2u > sb_icon_atlas_tier_area(tier)) tier++;
    return tier;
}

// Make room mid-frame by evicting icons this frame doesn't draw. Returns false when that would
// free too little to be worth it, so a frame that alone fills the atlas grows instead of thrashing.
static bool icon_atlas_reclaim(Gui2LinuxIcon *ic, uint32_t w, uint32_t h, bool map_full) {
    if (!ic->can_move || ic->compacted) return false;
    ic->compacted = true;
    icon_mark_frame(ic);
    IconUsage u = icon_usage(ic);
    uint32_t need = u.live + icon_area(w, h);
    if (need * 2u > sb_icon_atlas_tier_area(ICON_TIER_MAX)) return false;
    if (map_full ? u.live_n * 2u > u.total_n : (u.total - u.live) * 4u < u.total) return false;
    // Keeping the size lets the GPU texture be reused.
    return icon_atlas_compact(ic, icon_tier_for(ic, need), ic->atlas_w, ic->atlas_h, false);
}

static bool icon_atlas_try(Gui2LinuxIcon *ic, uint32_t w, uint32_t h, uint32_t *px, uint32_t *py, uint32_t *sh, bool *full) {
    bool grew = false;
    uint32_t old_w = ic->atlas_w;
    uint32_t max_w = sb_icon_atlas_tiers[ic->tier][0], max_h = sb_icon_atlas_tiers[ic->tier][1];
    bool ok = sb_bgra_atlas_reserve_in(&ic->atlas, &ic->atlas_w, &ic->atlas_h, max_w, max_h,
                                       ic->pen_x, ic->pen_y, ic->shelf_h, w, h, px, py, sh, &grew, full);
    if (grew) ic->dirty = true;
    // Widening strands the right half of earlier shelves; repack to use it.
    if (ok && old_w > 0u && ic->atlas_w > old_w && ic->can_move &&
        icon_atlas_compact(ic, ic->tier, ic->atlas_w, ic->atlas_h, true)) {
        ok = sb_bgra_atlas_reserve_in(&ic->atlas, &ic->atlas_w, &ic->atlas_h, max_w, max_h,
                                      ic->pen_x, ic->pen_y, ic->shelf_h, w, h, px, py, sh, NULL, full);
    }
    return ok;
}

// Reserve a slot within the current limit. Past it, evict stale icons first and raise the limit
// (up to 2048x2048) only when this frame's own icons need the room.
static bool icon_atlas_reserve(Gui2LinuxIcon *ic, uint32_t w, uint32_t h, uint32_t *px, uint32_t *py, uint32_t *sh) {
    bool full = false;
    if (icon_atlas_try(ic, w, h, px, py, sh, &full)) return true;
    if (!full) return false;
    if (icon_atlas_reclaim(ic, w, h, false) && icon_atlas_try(ic, w, h, px, py, sh, &full)) return true;
    while (full && ic->tier < ICON_TIER_MAX) {
        ic->tier++;
        if (icon_atlas_try(ic, w, h, px, py, sh, &full)) return true;
    }
    if (full) ic->reset_pending = true;
    return false;
}

static IconEntry *atlas_get_or_raster(
    Gui2LinuxIcon *ic, uint8_t base_kind, uint8_t weight, uint16_t size_milli, float scale,
    const uint8_t *str, uint32_t slen, uint32_t px_w, uint32_t px_h
) {
    icon_clamp_px(base_kind, &px_w, &px_h);
    uint64_t sh = sb_icon_fnv1a_bytes(str, slen);
    uint64_t key = icon_key(sh, base_kind, weight, size_milli, px_w, px_h);

    IconEntry *e = NULL;
    IconEntry *hit = icon_find(ic, key, &e);
    if (hit) {
        hit->frame = ic->frame;
        return hit;
    }
    if (!e) {
        if (icon_atlas_reclaim(ic, px_w, px_h, true)) (void)icon_find(ic, key, &e);
        if (!e) {
            ic->reset_pending = true;
            return NULL;
        }
    }
    if (ic->reset_pending && ic->tier == ICON_TIER_MAX) {
        // The atlas is exhausted for this frame; don't rasterize icons that cannot be stored.
        uint32_t px, py, shelf;
        if (!icon_atlas_try(ic, px_w, px_h, &px, &py, &shelf, NULL)) return NULL;
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)px_w, (int)px_h);
    if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        if (surf) cairo_surface_destroy(surf);
        return NULL;
    }
    cairo_t *cr = cairo_create(surf);
    if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
        if (cr) cairo_destroy(cr);
        cairo_surface_destroy(surf);
        return NULL;
    }

    char nbuf[512];
    uint32_t cp_n = slen < sizeof(nbuf) - 1u ? slen : (uint32_t)(sizeof(nbuf) - 1u);
    if (str && cp_n > 0) memcpy(nbuf, str, cp_n);
    nbuf[cp_n] = 0;

    bool drawn = true;
    if (base_kind == GUI2_ICON_SF_SYMBOL) {
        sb_icon_draw_sf_symbol(cr, nbuf, px_w, px_h, weight);
    } else if (base_kind == GUI2_ICON_EMOJI) {
        if (!draw_emoji_ft(ic, cr, surf, str, slen, px_w, px_h)) {
            sb_icon_draw_sf_symbol(cr, "face.smiling", px_w, px_h, 1);
        }
    } else if (base_kind == GUI2_ICON_FOLDER) {
        cairo_set_source_rgba(cr, 0.34, 0.72, 0.98, 1.0);
        double pad = (double)px_w * 0.08;
        sb_icon_cairo_rrect(cr, pad, pad + (double)px_h * 0.14, (double)px_w - pad * 2.0, (double)px_h * 0.72, (double)px_w * 0.14);
        cairo_fill(cr);
    } else if (base_kind == GUI2_ICON_THUMB) {
        double r_pt = (size_milli > 0u) ? ((double)size_milli / 16.0) : 8.0;
        drawn = sb_icon_draw_thumb_png_cover(cr, nbuf, px_w, px_h, r_pt * (double)scale);
    } else {
        if (!sb_icon_try_draw_svg_or_png(cr, nbuf, px_w, px_h)) {
            sb_icon_draw_app_tile(cr, nbuf, px_w, px_h);
        }
    }

    // Reserve only once the raster exists, so a missing thumbnail never evicts or grows anything.
    uint32_t px = 0u, py = 0u, shelf = 0u;
    const uint8_t *src = NULL;
    int stride = 0;
    if (drawn) {
        cairo_surface_flush(surf);
        src = (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS) ? cairo_image_surface_get_data(surf) : NULL;
        stride = cairo_image_surface_get_stride(surf);
    }
    bool ok = src && stride >= (int)(px_w * 4u) && icon_atlas_reserve(ic, px_w, px_h, &px, &py, &shelf);
    if (ok) {
        (void)icon_find(ic, key, &e); // compaction may have rebuilt the map
        if (!e) {
            ok = false;
            ic->reset_pending = true;
        }
    }
    if (ok) {
        for (uint32_t r = 0; r < px_h; r++) {
            memcpy(
                ic->atlas + ((size_t)(py + r) * ic->atlas_w + px) * 4u,
                src + (size_t)r * (size_t)stride,
                (size_t)px_w * 4u
            );
        }
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    if (!ok) return NULL;

    *e = (IconEntry){ .key = key, .src_hash = sh, .u0 = (uint16_t)px, .v0 = (uint16_t)py,
                      .w = (uint16_t)px_w, .h = (uint16_t)px_h, .used = true, .frame = ic->frame };
    ic->pen_x = px + px_w + 2u;
    ic->pen_y = py;
    ic->shelf_h = px_h > shelf ? px_h : shelf;
    ic->dirty = true;
    sb_atlas_dirty_add(&ic->upload, px, py, px_w, px_h);
    return e;
}

// Tombstones every cached raster of one source path (a .desktop file, or a file thumbnail path).
// The atlas pixels stay put; the entries are reclaimed by the next write, so only this path
// re-rasterizes and every other visible icon keeps its exact atlas slot.
void gui2_linux_icon_evict_path(Gui2LinuxIcon *ic, const uint8_t *path, uint32_t len) {
    if (!ic || !path || len == 0) return;
    uint64_t sh = sb_icon_fnv1a_bytes(path, len);
    for (uint32_t i = 0; i < ICON_MAP_CAP; i++) {
        IconEntry *e = &ic->map[i];
        if (e->used && !e->evicted && e->src_hash == sh) e->evicted = true;
    }
}

// Drops every icon and frees the atlas; the next icon allocates it again at its initial size.
void gui2_linux_icon_invalidate_all(Gui2LinuxIcon *ic) {
    if (!ic) return;
    icon_atlas_clear(ic);
    ic->dirty = true;
}

void sb_icon_atlas_trim(Gui2LinuxIcon *ic) {
    if (!ic) return;
    ic->insts = NULL;
    ic->inst_end = 0u;
    ic->can_move = false;
    if (ic->reset_pending) {
        gui2_linux_icon_invalidate_all(ic);
        return;
    }
    // Only worth it when the survivors fit an atlas at most half this size.
    uint32_t area = ic->atlas_w * ic->atlas_h;
    if (!ic->atlas || area <= SB_ICON_ATLAS_INIT_W * SB_ICON_ATLAS_INIT_H) return;
    IconUsage u = icon_usage(ic);
    uint32_t need = u.live + u.live / 10u;
    if (need > area / 2u) return;
    // Start at the smallest growth step that holds them, so widening strands no shelf space.
    uint32_t w = SB_ICON_ATLAS_INIT_W, h = SB_ICON_ATLAS_INIT_H;
    while (w * h < need) {
        if (h < w) h *= 2u; else w *= 2u;
    }
    (void)icon_atlas_compact(ic, icon_tier_for(ic, u.live), u.live_n ? w : 0u, h, false);
}

static void icon_frame_begin(Gui2LinuxIcon *ic, const IconRun *runs, uint32_t run_count,
                             const uint8_t *text, uint64_t text_len, bool overlay_layer, float scale,
                             GlyphInst *insts, uint32_t inst_start) {
    if (!overlay_layer && inst_start == 0) {
        if (ic->reset_pending) gui2_linux_icon_invalidate_all(ic);
        ic->frame++;
        ic->compacted = false;
        ic->can_move = true;
        ic->soft_tier = sb_icon_atlas_soft_tier(scale);
        if (ic->tier < ic->soft_tier) ic->tier = ic->soft_tier;
    } else if (inst_start != ic->inst_end || (inst_start > 0u && insts != ic->insts)) {
        ic->can_move = false; // earlier instances live somewhere we can't remap
    }
    ic->runs = runs; ic->run_count = run_count;
    ic->text = text; ic->text_len = text_len;
    ic->scale = scale;
    ic->insts = insts; ic->inst_end = inst_start;
}

// Forget the caller's buffers; only the address of `insts` is kept, to match the next layer.
static void icon_frame_end(Gui2LinuxIcon *ic, uint32_t inst_end) {
    ic->inst_end = inst_end;
    ic->runs = NULL; ic->run_count = 0u;
    ic->text = NULL; ic->text_len = 0u;
}

const uint8_t *gui2_linux_icon_atlas_pixels(const Gui2LinuxIcon *ic) {
    return ic ? ic->atlas : NULL;
}

void sb_icon_atlas_size(const Gui2LinuxIcon *ic, uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = ic ? ic->atlas_w : 0u;
    if (out_h) *out_h = ic ? ic->atlas_h : 0u;
}

uint32_t sb_icon_atlas_take_dirty(Gui2LinuxIcon *ic, bool full, SbAtlasRect out[SB_ATLAS_DIRTY_MAX]) {
    if (!ic || !ic->atlas) return 0u;
    return sb_atlas_dirty_take(&ic->upload, full, ic->atlas_w,
                               sb_atlas_used_rows(ic->pen_y, ic->shelf_h, ic->atlas_h), out);
}
