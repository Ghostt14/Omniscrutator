// Dirty-rectangle, soft-cap, compaction and trim tests for the Linux glyph and icon atlases.
// Included by tests/perf_audio_linux_test.c, whose stub rasterizer colors an icon by name[1].
#pragma once

#define AT_MAX 4096u
#define AT_IDS 8192u

static char      at_names[AT_IDS * 4u];
static IconRun   at_runs[AT_MAX];
static GlyphInst at_out[AT_MAX];
static ClipRect  at_clips[AT_MAX * 2u];
static uint32_t  at_ids[AT_MAX];

// A CPU stand-in for the GPU texture, fed only through the dirty rectangles.
typedef struct { uint8_t *px; uint32_t w, h, bpp; uint64_t uploaded; } AtMirror;

static void at_sync(AtMirror *m, const uint8_t *src, const SbAtlasRect *r, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        CHECK(r[i].x0 < r[i].x1 && r[i].y0 < r[i].y1 && r[i].x1 <= m->w && r[i].y1 <= m->h);
        for (uint32_t y = r[i].y0; y < r[i].y1; y++) {
            size_t off = ((size_t)y * m->w + r[i].x0) * m->bpp;
            memcpy(m->px + off, src + off, (size_t)(r[i].x1 - r[i].x0) * m->bpp);
        }
        m->uploaded += (uint64_t)(r[i].x1 - r[i].x0) * (r[i].y1 - r[i].y0);
    }
}

static bool at_fit(AtMirror *m, uint32_t w, uint32_t h, uint32_t bpp) {
    if (m->px && m->w == w && m->h == h) return false;
    free(m->px);
    *m = (AtMirror){ (uint8_t *)calloc((size_t)w * h, bpp), w, h, bpp, 0u };
    CHECK(m->px != NULL);
    return true;
}

static uint32_t at_px(float uv, uint32_t dim) { return (uint32_t)lroundf(uv * (float)dim); }

// The mirror must match the CPU atlas over each instance and its one-pixel gutter.
static void at_check_mirror(const AtMirror *m, const uint8_t *src, const GlyphInst *g, uint32_t n, uint32_t uv_dim) {
    for (uint32_t i = 0; i < n; i++) {
        uint32_t x = at_px((float)g[i].uv_pos[0], uv_dim), y = at_px((float)g[i].uv_pos[1], uv_dim);
        uint32_t w = at_px((float)g[i].uv_size[0], uv_dim), h = at_px((float)g[i].uv_size[1], uv_dim);
        CHECK(x >= 1u && y >= 1u && x + w < m->w && y + h < m->h);
        for (uint32_t r = y - 1u; r <= y + h; r++) {
            size_t off = ((size_t)r * m->w + x - 1u) * m->bpp;
            CHECK(memcmp(m->px + off, src + off, (size_t)(w + 2u) * m->bpp) == 0);
        }
    }
}

static uint32_t at_sync_icons(AtMirror *m, Gui2LinuxIcon *ic) {
    uint32_t w, h;
    sb_icon_atlas_size(ic, &w, &h);
    SbAtlasRect r[SB_ATLAS_DIRTY_MAX];
    bool fresh = at_fit(m, w, h, 4u);
    uint32_t n = sb_icon_atlas_take_dirty(ic, fresh, r);
    at_sync(m, gui2_linux_icon_atlas_pixels(ic), r, n);
    return n;
}

static uint32_t at_sync_glyphs(AtMirror *m, Gui2LinuxText *t) {
    uint32_t d = sb_text_atlas_dim(t);
    SbAtlasRect r[SB_ATLAS_DIRTY_MAX];
    bool fresh = at_fit(m, d, d, 1u);
    uint32_t n = sb_text_atlas_take_dirty(t, fresh, r);
    at_sync(m, gui2_linux_text_atlas_pixels(t), r, n);
    return n;
}

static void at_run(uint32_t i, uint32_t id, float pt, bool overlay) {
    CHECK(i < AT_MAX && id < AT_IDS);
    char *s = at_names + id * 4u;
    s[0] = (char)('A' + (id >> 12));
    s[1] = (char)('0' + (id & 15u));
    s[2] = (char)('0' + ((id >> 4) & 63u));
    s[3] = (char)('0' + ((id >> 10) & 3u));
    IconRun *r = &at_runs[i];
    memset(r, 0, sizeof(*r));
    r->kind = (uint8_t)(GUI2_ICON_SF_SYMBOL | (overlay ? GUI2_RUN_OV : 0u));
    r->rect = (blood_f32x4){ (float)i, 0.0f, pt, pt };
    r->byte_off = id * 4u;
    r->byte_len = 4u;
    memset(r->rgba, 255, 4);
    at_ids[i] = id;
}

// Shape both layers like the renderer and check every instance samples its own icon.
static uint32_t at_frame(Gui2LinuxIcon *ic, uint32_t n, float scale, bool *dirty) {
    uint32_t cn = 0u;
    bool d0 = false, d1 = false;
    uint32_t a = gui2_linux_icon_shape_runs(ic, at_runs, n, (const uint8_t *)at_names, sizeof(at_names),
                                            false, scale, at_out, 0u, AT_MAX, at_clips, &cn, AT_MAX * 2u, 0u, &d0);
    uint32_t b = gui2_linux_icon_shape_runs(ic, at_runs, n, (const uint8_t *)at_names, sizeof(at_names),
                                            true, scale, at_out, a, AT_MAX, at_clips, &cn, AT_MAX * 2u, 0u, &d1);
    if (dirty) *dirty = d0 || d1;
    uint32_t w, h;
    sb_icon_atlas_size(ic, &w, &h);
    const uint8_t *px = gui2_linux_icon_atlas_pixels(ic);
    for (uint32_t i = 0; i < a + b; i++) {
        uint32_t id = at_ids[(uint32_t)lroundf(at_out[i].pos[0] / scale)];
        uint32_t x = at_px((float)at_out[i].uv_pos[0], GUI2_LINUX_ICON_ATLAS_DIM);
        uint32_t y = at_px((float)at_out[i].uv_pos[1], GUI2_LINUX_ICON_ATLAS_DIM);
        uint32_t s = at_px((float)at_out[i].uv_size[0], GUI2_LINUX_ICON_ATLAS_DIM);
        CHECK(x + s < w && y + s < h);
        int want = (int)lround((0.2 + 0.5 * (double)(id & 15u) / 16.0) * 255.0);
        const uint8_t *p0 = px + ((size_t)y * w + x) * 4u;
        const uint8_t *p1 = px + ((size_t)(y + s - 1u) * w + x + s - 1u) * 4u;
        CHECK(p0[3] == 255u && p1[3] == 255u && abs((int)p0[2] - want) <= 1 && abs((int)p1[2] - want) <= 1);
        CHECK(p0[-1] == 0u && p1[7] == 0u); // gutter stays clear
    }
    return a + b;
}

static uint32_t at_area(Gui2LinuxIcon *ic) {
    uint32_t w, h;
    sb_icon_atlas_size(ic, &w, &h);
    return w * h;
}

static void test_atlas_dirty_rects(void) {
    SbAtlasDirty d = { 0 };
    SbAtlasRect r[SB_ATLAS_DIRTY_MAX];
    sb_atlas_dirty_add(&d, 1u, 1u, 10u, 10u);
    sb_atlas_dirty_add(&d, 13u, 1u, 10u, 20u);
    sb_atlas_dirty_add(&d, 30u, 1u, 0u, 5u);
    CHECK(d.count == 1u && d.rects[0].x0 == 0u && d.rects[0].y0 == 0u && d.rects[0].x1 == 24u && d.rects[0].y1 == 22u);
    for (uint32_t i = 1; i < 8u; i++) sb_atlas_dirty_add(&d, 5u, 1u + i * 30u, 8u, 8u);
    CHECK(sb_atlas_dirty_take(&d, false, 512u, 300u, r) == SB_ATLAS_DIRTY_MAX);
    CHECK(r[0].y0 == 0u && r[0].y1 >= 1u + 4u * 30u + 9u && r[SB_ATLAS_DIRTY_MAX - 1u].y1 == 220u);
    CHECK(sb_atlas_dirty_take(&d, false, 512u, 300u, r) == 0u);
    CHECK(sb_atlas_dirty_take(&d, true, 512u, 300u, r) == 1u && r[0].x1 == 512u && r[0].y1 == 300u);
    CHECK(sb_atlas_dirty_take(&d, true, 512u, 0u, r) == 0u);

    // One new icon in each layer uploads just those two slots.
    Gui2LinuxIcon *ic = gui2_linux_icon_create();
    CHECK(ic != NULL);
    AtMirror m = { 0 };
    CHECK(sb_icon_atlas_take_dirty(ic, true, r) == 0u);
    at_run(0, 1, 20.0f, false);
    CHECK(at_frame(ic, 1, 1.0f, NULL) == 1u && at_sync_icons(&m, ic) == 1u && m.uploaded == 512u * 22u);
    CHECK(at_frame(ic, 1, 1.0f, NULL) == 1u && at_sync_icons(&m, ic) == 0u);
    at_run(1, 2, 20.0f, false);
    at_run(2, 3, 20.0f, true);
    m.uploaded = 0u;
    CHECK(at_frame(ic, 3, 1.0f, NULL) == 3u && at_sync_icons(&m, ic) == 1u && m.uploaded == 44u * 22u);
    at_check_mirror(&m, gui2_linux_icon_atlas_pixels(ic), at_out, 3u, GUI2_LINUX_ICON_ATLAS_DIM);
    // After a reset the reused texture still holds old texels; new slots bring clean gutters.
    gui2_linux_icon_invalidate_all(ic);
    at_run(0, 7, 12.0f, false);
    at_run(1, 8, 16.0f, true);
    CHECK(at_frame(ic, 2, 1.0f, NULL) == 2u && at_sync_icons(&m, ic) == 1u);
    at_check_mirror(&m, gui2_linux_icon_atlas_pixels(ic), at_out, 2u, GUI2_LINUX_ICON_ATLAS_DIM);
    free(m.px);
    gui2_linux_icon_destroy(ic);
}

static void test_glyph_dirty_rects(void) {
    static const char text[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    static const char syms[] = "\xe2\x86\x90\xe2\x86\x91\xe2\x86\x92\xe2\x86\x93";
    Gui2LinuxText *t = gui2_linux_text_create();
    CHECK(t != NULL);
    AtMirror m = { 0 };
    TextRun runs[2];
    memset(runs, 0, sizeof(runs));
    for (int i = 0; i < 2; i++) {
        runs[i].rect = (blood_f32x4){ 0, 0, 20000, 400 };
        runs[i].size_milli = 14u * 16u;
        memset(runs[i].rgba, 255, 4);
    }
    runs[1].align = GUI2_RUN_OV;
    uint32_t resets = 0u;
    float prev_v = 0.0f;
    for (uint32_t f = 0; f < 60u; f++) {
        const char *s = f == 2u ? syms : text;
        runs[0].byte_len = f < 2u ? 3u + f * 3u : (uint32_t)strlen(s);
        runs[1].byte_off = f < 2u ? 20u + f * 3u : 0u;
        runs[1].byte_len = f < 2u ? 3u : (uint32_t)strlen(s);
        if (f >= 3u) {
            runs[0].size_milli = (uint16_t)(120u * 16u + f * 8u);
            runs[1].size_milli = (uint16_t)(60u * 16u + f * 8u);
        }
        uint32_t cn = 0u;
        uint32_t a = gui2_linux_text_shape_runs(t, runs, 2u, (const uint8_t *)s, strlen(s), false, 1.0f,
                                                at_out, 0u, AT_MAX, at_clips, &cn, 64u, 0u, NULL);
        uint32_t d0 = sb_text_atlas_dim(t);
        uint32_t b = gui2_linux_text_shape_runs(t, runs, 2u, (const uint8_t *)s, strlen(s), true, 1.0f,
                                                at_out, a, AT_MAX, at_clips, &cn, 64u, 0u, NULL);
        uint32_t d = sb_text_atlas_dim(t);
        sb_atlas_rescale_uvs(at_out, 0u, a, (float)d0 / (float)d, (float)d0 / (float)d);
        CHECK(a > 0u);
        m.uploaded = 0u;
        CHECK(at_sync_glyphs(&m, t) > 0u);
        if (f == 1u) CHECK(m.uploaded < 4096u);
        at_check_mirror(&m, gui2_linux_text_atlas_pixels(t), at_out, a + b, d);
        float v = (float)at_out[0].uv_pos[1] * (float)d;
        if (f > 3u && v < prev_v) resets++;
        prev_v = v;
        if (resets > 0u && f > 10u) break;
    }
    CHECK(resets > 0u);
    free(m.px);
    gui2_linux_text_destroy(t);
}

// Scrolling an emoji-sized grid stays inside the soft cap, never drops an icon and never
// re-rasterizes one that stayed on screen.
static void test_icon_soft_cap(float scale) {
    Gui2LinuxIcon *ic = gui2_linux_icon_create();
    CHECK(ic != NULL);
    AtMirror m = { 0 };
    uint32_t cap = sb_icon_atlas_tier_area(sb_icon_atlas_soft_tier(scale));
    uint32_t rows = scale > 2.0f ? 30u : 60u;
    g_icon_rasters = 0u;
    for (uint32_t row = 0; row < rows; row++) {
        // New icons come first, so compaction happens before the kept ones are looked up.
        for (uint32_t i = 0; i < 48u; i++) at_run(i, 100u + (row + 5u) * 8u + 7u - i, 46.0f, false);
        at_run(48, 100u + (row + 1u) * 8u, 18.0f, true);
        at_run(49, 0u, 18.0f, true);
        CHECK(at_frame(ic, 50u, scale, NULL) == 50u);
        CHECK(at_area(ic) <= cap);
        at_sync_icons(&m, ic);
        if (row % 7u == 0u) at_check_mirror(&m, gui2_linux_icon_atlas_pixels(ic), at_out, 50u, GUI2_LINUX_ICON_ATLAS_DIM);
    }
    CHECK(g_icon_rasters == 48u + (rows - 1u) * 8u + rows + 1u);
    bool dirty = true;
    CHECK(at_frame(ic, 50u, scale, &dirty) == 50u && !dirty);
    free(m.px);
    gui2_linux_icon_destroy(ic);
}

static void test_icon_over_cap(void) {
    Gui2LinuxIcon *ic = gui2_linux_icon_create();
    CHECK(ic != NULL);
    // One frame larger than the soft cap grows past it and then holds steady.
    for (uint32_t i = 0; i < 400u; i++) at_run(i, i, 46.0f, i >= 300u);
    CHECK(at_frame(ic, 400u, 1.0f, NULL) == 400u);
    CHECK(at_area(ic) > sb_icon_atlas_tier_area(0u));
    bool dirty = true;
    for (int k = 0; k < 3; k++) CHECK(at_frame(ic, 400u, 1.0f, &dirty) == 400u && !dirty);

    // Scrolling on with small frames returns to the soft cap.
    AtMirror m = { 0 };
    for (uint32_t f = 0; f < 120u; f++) {
        for (uint32_t i = 0; i < 40u; i++) at_run(i, 400u + f * 20u + i, 46.0f, false);
        CHECK(at_frame(ic, 40u, 1.0f, NULL) == 40u);
        at_sync_icons(&m, ic);
    }
    CHECK(at_area(ic) <= sb_icon_atlas_tier_area(0u));
    at_check_mirror(&m, gui2_linux_icon_atlas_pixels(ic), at_out, 40u, GUI2_LINUX_ICON_ATLAS_DIM);
    free(m.px);

    // Trimming keeps the last frame's icons in a smaller atlas.
    for (uint32_t f = 0; f < 12u; f++) {
        for (uint32_t i = 0; i < 16u; i++) at_run(i, 3000u + f * 16u + i, 46.0f, false);
        CHECK(at_frame(ic, 16u, 1.0f, NULL) == 16u);
    }
    uint32_t before = at_area(ic);
    sb_icon_atlas_trim(ic);
    CHECK(at_area(ic) < before && at_area(ic) == 512u * 256u);
    uint32_t rasters = g_icon_rasters;
    CHECK(at_frame(ic, 16u, 1.0f, NULL) == 16u && g_icon_rasters == rasters);

    // A frame beyond 2048x2048 keeps all 49 slots that fit and resets on the next frame.
    gui2_linux_icon_invalidate_all(ic);
    for (uint32_t i = 0; i < 60u; i++) at_run(i, 4000u + i, 256.0f, false);
    uint32_t got = at_frame(ic, 60u, 1.0f, NULL);
    CHECK(got == 49u && at_area(ic) == 2048u * 2048u);
    at_run(0, 5000u, 32.0f, false);
    CHECK(at_frame(ic, 1u, 1.0f, NULL) == 1u && at_area(ic) == 512u * 256u);

    // An overlay layer in a separate buffer can't remap earlier instances, so it grows instead.
    gui2_linux_icon_invalidate_all(ic);
    for (uint32_t f = 0; f < 20u; f++) {
        for (uint32_t i = 0; i < 20u; i++) at_run(i, 5100u + f * 20u + i, 46.0f, i >= 10u);
        static GlyphInst ov[20];
        uint32_t cn = 0u;
        CHECK(gui2_linux_icon_shape_runs(ic, at_runs, 20u, (const uint8_t *)at_names, sizeof(at_names),
                                         false, 1.0f, at_out, 0u, 20u, at_clips, &cn, 128u, 0u, NULL) == 10u);
        CHECK(gui2_linux_icon_shape_runs(ic, at_runs, 20u, (const uint8_t *)at_names, sizeof(at_names),
                                         true, 1.0f, ov, 10u, 20u, at_clips, &cn, 128u, 0u, NULL) == 10u);
    }
    CHECK(at_area(ic) > sb_icon_atlas_tier_area(0u));

    // Exhausting the lookup table with tiny icons also evicts without dropping any.
    gui2_linux_icon_invalidate_all(ic);
    for (uint32_t f = 0; f < 100u; f++) {
        for (uint32_t i = 0; i < 40u; i++) at_run(i, f * 40u + i, 4.0f, false);
        CHECK(at_frame(ic, 40u, 1.0f, NULL) == 40u);
    }
    gui2_linux_icon_destroy(ic);
    sb_icon_atlas_trim(NULL);
}

static void test_atlas_memory(void) {
    test_atlas_dirty_rects();
    test_glyph_dirty_rects();
    test_icon_soft_cap(1.0f);
    test_icon_soft_cap(2.0f);
    test_icon_soft_cap(3.0f);
    test_icon_over_cap();
    printf("PASS test_atlas_memory\n");
}
