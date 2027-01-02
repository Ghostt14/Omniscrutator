// Headless regression tests for shared Metal glyph and icon atlas uploads (#2202):
//   - unified-memory storage mode selection and private glyph atlas blit fallback
//   - direct replaceRegion and chunked growth + UV adjustment parity at 1x and 2x
//   - non-blocking permit-busy fallback (partial and zero extra permits, no leaks)
//   - failed atlas growth allocation leaves the old texture and permits intact
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <assert.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_abi.h"

extern uint32_t ui_metal_test_icon_atlas_height(UiMetal *m);
extern uint32_t ui_metal_test_glyph_atlas_height(UiMetal *m);
extern uint32_t ui_metal_test_glyph_atlas_storage_mode(UiMetal *m);
extern uint32_t ui_metal_test_icon_atlas_storage_mode(UiMetal *m);
extern uintptr_t ui_metal_test_glyph_atlas_ptr(UiMetal *m);
extern uintptr_t ui_metal_test_icon_atlas_ptr(UiMetal *m);
extern uint64_t ui_metal_test_atlas_direct_frames(UiMetal *m);
extern uint64_t ui_metal_test_atlas_blit_frames(UiMetal *m);
extern uint64_t ui_metal_test_atlas_direct_grows(UiMetal *m);
extern uint64_t ui_metal_test_atlas_blit_grows(UiMetal *m);
extern void ui_metal_test_set_force_atlas_blit(UiMetal *m, bool on);
extern void ui_metal_test_set_force_private_glyph_atlas(UiMetal *m, bool on);
extern void ui_metal_test_fail_next_atlas_grow(UiMetal *m);
extern dispatch_semaphore_t ui_metal_test_inflight(UiMetal *m);

static const uint32_t k_ring_count = 3u;
static const char k_rocket[] = "\xF0\x9F\x9A\x80"; // U+1F680
static const char k_fire[] = "\xF0\x9F\x94\xA5";   // U+1F525
static const char k_star[] = "\xE2\xAD\x90";       // U+2B50
static const char k_mark[] = "switchblade.mark";
static const char k_alpha[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

static void assert_free_permits(UiMetal *m, uint32_t expected) {
    dispatch_semaphore_t sem = ui_metal_test_inflight(m);
    assert(sem != nil);
    uint32_t got = 0u;
    while (got <= k_ring_count && dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0) {
        got++;
    }
    for (uint32_t i = 0u; i < got; i++) dispatch_semaphore_signal(sem);
    if (got != expected) {
        fprintf(stderr, "expected %u free permits, got %u\n", expected, got);
    }
    assert(got == expected);
}

static QuadInst make_bg(uint32_t w_pt, uint32_t h_pt) {
    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ 0.0f, 0.0f, (float)w_pt, (float)h_pt };
    q.clip = q.rect;
    q.fill = (blood_f16x4){ (_Float16)0.08f, (_Float16)0.10f, (_Float16)0.14f, (_Float16)1.0f };
    return q;
}

static uint16_t pt_to_sm(float pt) {
    int v = (int)lroundf(pt * 16.0f);
    if (v < 1) v = 1;
    if (v > 65535) v = 65535;
    return (uint16_t)v;
}

static uint32_t append_str(char *buf, size_t cap, uint32_t *len, const char *s, uint32_t *out_len) {
    uint32_t slen = (uint32_t)strlen(s);
    assert((size_t)(*len) + (size_t)slen <= cap);
    uint32_t off = *len;
    memcpy(buf + off, s, slen);
    *len += slen;
    if (out_len) *out_len = slen;
    return off;
}

static uint64_t render_simple(UiMetal *m, uint32_t w_pt, uint32_t h_pt,
                              const char *emoji, float emoji_pt,
                              const char *label, float label_pt) {
    QuadInst bg = make_bg(w_pt, h_pt);
    char buf[256];
    uint32_t blen = 0u;

    IconRun ic;
    uint32_t ic_n = 0u;
    if (emoji) {
        uint32_t elen = 0u;
        uint32_t eoff = append_str(buf, sizeof(buf), &blen, emoji, &elen);
        memset(&ic, 0, sizeof(ic));
        ic.rect = (blood_f32x4){ 8.0f, 8.0f, emoji_pt, emoji_pt };
        ic.byte_off = eoff;
        ic.byte_len = elen;
        ic.kind = UI_ICON_EMOJI;
        ic.rgba[3] = 255u;
        ic_n = 1u;
    }

    TextRun tr;
    uint32_t tr_n = 0u;
    if (label) {
        uint32_t llen = 0u;
        uint32_t loff = append_str(buf, sizeof(buf), &blen, label, &llen);
        memset(&tr, 0, sizeof(tr));
        tr.rect = (blood_f32x4){ 8.0f, (float)h_pt - label_pt - 16.0f, (float)w_pt - 16.0f, label_pt + 12.0f };
        tr.clip = bg.rect;
        tr.byte_off = loff;
        tr.byte_len = llen;
        tr.size_milli = pt_to_sm(label_pt);
        tr.rgba[0] = tr.rgba[1] = tr.rgba[2] = tr.rgba[3] = 255u;
        tr_n = 1u;
    }

    return ui_metal_render_frame(
        m, &bg, 1u, NULL, 0u,
        ic_n ? &ic : NULL, ic_n,
        tr_n ? &tr : NULL, tr_n,
        (const uint8_t *)buf, (uint64_t)blen,
        NULL, 0u, NULL, 0u, NULL, 0u,
        false, 0.0f, UI_METAL_OFFSCREEN);
}

// Draws an existing small emoji alongside a 128 px emoji to trigger 128 -> 256 icon growth
// while exercising UV scaling on both old (copied) and new (uploaded) tiles in one frame.
static uint64_t render_icon_grow_pair(UiMetal *m, uint32_t w_pt, uint32_t h_pt, float scale,
                                      const char *small_emoji, const char *big_emoji,
                                      const char *label) {
    QuadInst bg = make_bg(w_pt, h_pt);
    char buf[256];
    uint32_t blen = 0u;
    uint32_t s_len = 0u, b_len = 0u, l_len = 0u;
    uint32_t s_off = append_str(buf, sizeof(buf), &blen, small_emoji, &s_len);
    uint32_t b_off = append_str(buf, sizeof(buf), &blen, big_emoji, &b_len);

    float small_pt = 40.0f / scale;
    float big_pt = 128.0f / scale;
    IconRun icons[2];
    memset(icons, 0, sizeof(icons));
    icons[0].rect = (blood_f32x4){ 8.0f, 8.0f, small_pt, small_pt };
    icons[0].byte_off = s_off;
    icons[0].byte_len = s_len;
    icons[0].kind = UI_ICON_EMOJI;
    icons[0].rgba[3] = 255u;

    icons[1].rect = (blood_f32x4){ 16.0f + small_pt, 8.0f, big_pt, big_pt };
    icons[1].byte_off = b_off;
    icons[1].byte_len = b_len;
    icons[1].kind = UI_ICON_EMOJI;
    icons[1].rgba[3] = 255u;

    TextRun tr;
    uint32_t tr_n = 0u;
    if (label) {
        uint32_t l_off = append_str(buf, sizeof(buf), &blen, label, &l_len);
        memset(&tr, 0, sizeof(tr));
        tr.rect = (blood_f32x4){ 8.0f, (float)h_pt - 36.0f, (float)w_pt - 16.0f, 28.0f };
        tr.clip = bg.rect;
        tr.byte_off = l_off;
        tr.byte_len = l_len;
        tr.size_milli = pt_to_sm(18.0f);
        tr.rgba[0] = 230u; tr.rgba[1] = 240u; tr.rgba[2] = 255u; tr.rgba[3] = 255u;
        tr_n = 1u;
    }

    return ui_metal_render_frame(
        m, &bg, 1u, NULL, 0u, icons, 2u,
        tr_n ? &tr : NULL, tr_n,
        (const uint8_t *)buf, (uint64_t)blen,
        NULL, 0u, NULL, 0u, NULL, 0u,
        false, 0.0f, UI_METAL_OFFSCREEN);
}

// Uploads `count` (<= 15) distinct 128x128 px symbol tiles plus the kept small emoji so
// the icon atlas crosses 256 -> 512 rows while sampling a tile from the earliest shelf.
static uint64_t render_symbol_batch(UiMetal *m, uint32_t w_pt, uint32_t h_pt, float scale,
                                    uint32_t first_id, uint32_t count) {
    assert(count <= 15u);
    QuadInst bg = make_bg(w_pt, h_pt);
    char buf[128];
    uint32_t blen = 0u;
    uint32_t r_len = 0u, m_len = 0u;
    uint32_t r_off = append_str(buf, sizeof(buf), &blen, k_rocket, &r_len);
    uint32_t m_off = append_str(buf, sizeof(buf), &blen, k_mark, &m_len);

    float tile_pt = 128.0f / scale;
    float small_pt = 40.0f / scale;
    IconRun icons[16];
    memset(icons, 0, sizeof(icons));
    icons[0].rect = (blood_f32x4){ 4.0f, 4.0f, small_pt, small_pt };
    icons[0].byte_off = r_off;
    icons[0].byte_len = r_len;
    icons[0].kind = UI_ICON_EMOJI;
    icons[0].rgba[3] = 255u;

    for (uint32_t i = 0u; i < count; i++) {
        float x = (float)((i % 4u) * 32u);
        float y = small_pt + 8.0f + (float)((i / 4u) * 20u);
        icons[1u + i].rect = (blood_f32x4){ x, y, tile_pt, tile_pt };
        icons[1u + i].byte_off = m_off;
        icons[1u + i].byte_len = m_len;
        icons[1u + i].kind = UI_ICON_SYMBOL;
        icons[1u + i].size_milli = (uint16_t)(160u + first_id + i);
        icons[1u + i].rgba[0] = 220u;
        icons[1u + i].rgba[1] = 230u;
        icons[1u + i].rgba[2] = 250u;
        icons[1u + i].rgba[3] = 255u;
    }

    return ui_metal_render_frame(
        m, &bg, 1u, NULL, 0u, icons, 1u + count, NULL, 0u,
        (const uint8_t *)buf, (uint64_t)blen,
        NULL, 0u, NULL, 0u, NULL, 0u,
        false, 0.0f, UI_METAL_OFFSCREEN);
}

// Renders `keep_label` (already resident in the glyph atlas), several large ASCII runs
// sized under the 124 px dedicated-glyph threshold so the glyph atlas grows past 128/256 rows,
// and optionally one oversized "W" (> 124 px) to verify UV scaling skips dedicated textures.
static uint64_t render_glyph_grow(UiMetal *m, uint32_t w_pt, uint32_t h_pt, float scale,
                                  const char *keep_label, float base_px, uint32_t n_sizes,
                                  bool include_dedicated, const char *big_emoji) {
    assert(n_sizes <= 4u);
    QuadInst bg = make_bg(w_pt, h_pt);
    char buf[256];
    uint32_t blen = 0u;
    uint32_t k_len = 0u, a_len = 0u, d_len = 0u, e_len = 0u;
    uint32_t k_off = append_str(buf, sizeof(buf), &blen, keep_label, &k_len);
    uint32_t a_off = append_str(buf, sizeof(buf), &blen, k_alpha, &a_len);
    uint32_t d_off = append_str(buf, sizeof(buf), &blen, "W", &d_len);

    IconRun ic;
    uint32_t ic_n = 0u;
    if (big_emoji) {
        uint32_t e_off = append_str(buf, sizeof(buf), &blen, big_emoji, &e_len);
        memset(&ic, 0, sizeof(ic));
        float big_pt = 128.0f / scale;
        ic.rect = (blood_f32x4){ (float)w_pt - big_pt - 4.0f, 4.0f, big_pt, big_pt };
        ic.byte_off = e_off;
        ic.byte_len = e_len;
        ic.kind = UI_ICON_EMOJI;
        ic.rgba[3] = 255u;
        ic_n = 1u;
    }

    TextRun runs[6];
    memset(runs, 0, sizeof(runs));
    uint32_t rn = 0u;

    runs[rn].rect = (blood_f32x4){ 6.0f, 6.0f, (float)w_pt - 12.0f, 28.0f };
    runs[rn].clip = bg.rect;
    runs[rn].byte_off = k_off;
    runs[rn].byte_len = k_len;
    runs[rn].size_milli = pt_to_sm(18.0f);
    runs[rn].rgba[0] = 255u; runs[rn].rgba[1] = 255u; runs[rn].rgba[2] = 255u; runs[rn].rgba[3] = 255u;
    rn++;

    // Wide logical rect avoids truncation so every glyph in k_alpha is shaped and uploaded.
    for (uint32_t i = 0u; i < n_sizes; i++) {
        float pt = (base_px + (float)i * 6.0f) / scale;
        runs[rn].rect = (blood_f32x4){ 4.0f, 36.0f + (float)i * 28.0f, 8000.0f, pt + 24.0f };
        runs[rn].clip = bg.rect;
        runs[rn].byte_off = a_off;
        runs[rn].byte_len = a_len;
        runs[rn].size_milli = pt_to_sm(pt);
        runs[rn].rgba[0] = 200u; runs[rn].rgba[1] = 220u; runs[rn].rgba[2] = 240u; runs[rn].rgba[3] = 255u;
        rn++;
    }

    if (include_dedicated) {
        float dpt = 210.0f / scale;
        runs[rn].rect = (blood_f32x4){ 20.0f, 40.0f, dpt * 2.0f, dpt * 1.4f };
        runs[rn].clip = bg.rect;
        runs[rn].byte_off = d_off;
        runs[rn].byte_len = d_len;
        runs[rn].size_milli = pt_to_sm(dpt);
        runs[rn].rgba[0] = 255u; runs[rn].rgba[1] = 180u; runs[rn].rgba[2] = 120u; runs[rn].rgba[3] = 255u;
        rn++;
    }

    return ui_metal_render_frame(
        m, &bg, 1u, NULL, 0u,
        ic_n ? &ic : NULL, ic_n,
        runs, rn,
        (const uint8_t *)buf, (uint64_t)blen,
        NULL, 0u, NULL, 0u, NULL, 0u,
        false, 0.0f, UI_METAL_OFFSCREEN);
}

static void assert_pixels_match(UiMetal *a, UiMetal *b, uint8_t *pa, uint8_t *pb,
                                size_t nb, const char *tag) {
    assert(ui_metal_read_pixels(a, pa, nb) == nb);
    assert(ui_metal_read_pixels(b, pb, nb) == nb);
    if (memcmp(pa, pb, nb) != 0) {
        size_t diffs = 0u, first = 0u;
        for (size_t i = 0u; i < nb; i++) {
            if (pa[i] != pb[i]) {
                if (diffs == 0u) first = i;
                diffs++;
            }
        }
        fprintf(stderr, "pixel mismatch (%s): %zu/%zu bytes differ (first at %zu: %u vs %u)\n",
                tag, diffs, nb, first, (unsigned)pa[first], (unsigned)pb[first]);
        assert(0);
    }
}

static void test_storage_modes_and_private_fallback(bool unified) {
    UiMetal *m = ui_metal_create(NULL, 160u, 120u, 2.0f, true);
    assert(m);
    assert(render_simple(m, 160u, 120u, k_rocket, 20.0f, "Mode", 16.0f) != 0u);
    if (unified) {
        assert(ui_metal_test_glyph_atlas_storage_mode(m) == (uint32_t)MTLStorageModeShared);
        assert(ui_metal_test_icon_atlas_storage_mode(m) == (uint32_t)MTLStorageModeShared);
        assert(ui_metal_test_atlas_direct_frames(m) == 1u);
        assert(ui_metal_test_atlas_blit_frames(m) == 0u);
    } else {
        assert(ui_metal_test_glyph_atlas_storage_mode(m) == (uint32_t)MTLStorageModePrivate);
        assert(ui_metal_test_atlas_direct_frames(m) == 0u);
        assert(ui_metal_test_atlas_blit_frames(m) == 1u);
    }
    assert_free_permits(m, k_ring_count);
    ui_metal_destroy(m);

    // Forced private glyph atlas must take the ordered blit path for glyph and mixed frames.
    UiMetal *mp = ui_metal_create(NULL, 160u, 120u, 2.0f, true);
    assert(mp);
    ui_metal_test_set_force_private_glyph_atlas(mp, true);
    assert(render_simple(mp, 160u, 120u, k_rocket, 20.0f, "Priv", 16.0f) != 0u);
    assert(ui_metal_test_glyph_atlas_storage_mode(mp) == (uint32_t)MTLStorageModePrivate);
    assert(ui_metal_test_atlas_direct_frames(mp) == 0u);
    assert(ui_metal_test_atlas_blit_frames(mp) == 1u);
    assert_free_permits(mp, k_ring_count);

    // An icon-only upload still uses the direct path on unified memory since icon_atlas_tex is shared.
    assert(render_simple(mp, 160u, 120u, k_star, 20.0f, NULL, 0.0f) != 0u);
    if (unified) {
        assert(ui_metal_test_atlas_direct_frames(mp) == 1u);
        assert(ui_metal_test_atlas_blit_frames(mp) == 1u);
    } else {
        assert(ui_metal_test_atlas_blit_frames(mp) == 2u);
    }
    assert_free_permits(mp, k_ring_count);
    ui_metal_destroy(mp);
}

static void test_direct_parity_and_growth_at_scale(float scale) {
    const uint32_t W = 256u, H = 220u;
    const uint32_t pw = (uint32_t)lroundf((float)W * scale);
    const uint32_t ph = (uint32_t)lroundf((float)H * scale);
    const size_t nb = (size_t)pw * (size_t)ph * 4u;
    uint8_t *pd = malloc(nb);
    uint8_t *pb = malloc(nb);
    uint8_t *p0 = malloc(nb);
    assert(pd && pb && p0);

    UiMetal *direct = ui_metal_create(NULL, W, H, scale, true);
    UiMetal *blit = ui_metal_create(NULL, W, H, scale, true);
    assert(direct && blit);
    ui_metal_test_set_force_atlas_blit(blit, true);

    char tag[64];
    float small_pt = 40.0f / scale;

    // 1. Initial upload fits inside 128-row glyph and icon atlases.
    assert(render_simple(direct, W, H, k_rocket, small_pt, "Hello 123", 18.0f) != 0u);
    assert(render_simple(blit, W, H, k_rocket, small_pt, "Hello 123", 18.0f) != 0u);
    assert(ui_metal_test_icon_atlas_height(direct) == 128u);
    assert(ui_metal_test_glyph_atlas_height(direct) == 128u);
    assert(ui_metal_test_atlas_direct_frames(direct) == 1u);
    assert(ui_metal_test_atlas_blit_frames(direct) == 0u);
    assert(ui_metal_test_atlas_blit_frames(blit) == 1u);
    snprintf(tag, sizeof(tag), "init@%.0fx", scale);
    assert_pixels_match(direct, blit, pd, pb, nb, tag);
    memcpy(p0, pd, nb);
    assert_free_permits(direct, k_ring_count);

    // 2. Grow icon atlas 128 -> 256 while redrawing the earlier emoji in the same frame.
    assert(render_icon_grow_pair(direct, W, H, scale, k_rocket, k_fire, "Hello 123") != 0u);
    assert(render_icon_grow_pair(blit, W, H, scale, k_rocket, k_fire, "Hello 123") != 0u);
    assert(ui_metal_test_icon_atlas_height(direct) == 256u);
    assert(ui_metal_test_icon_atlas_height(blit) == 256u);
    assert(ui_metal_test_atlas_direct_grows(direct) == 1u);
    assert(ui_metal_test_atlas_blit_grows(blit) == 1u);
    snprintf(tag, sizeof(tag), "icon-256@%.0fx", scale);
    assert_pixels_match(direct, blit, pd, pb, nb, tag);
    assert_free_permits(direct, k_ring_count);

    // 3. Grow icon atlas 256 -> 512 across many 8-row scratch-buffer copy bands.
    assert(render_symbol_batch(direct, W, H, scale, 0u, 15u) != 0u);
    assert(render_symbol_batch(blit, W, H, scale, 0u, 15u) != 0u);
    assert(ui_metal_test_icon_atlas_height(direct) == 512u);
    assert(ui_metal_test_icon_atlas_height(blit) == 512u);
    assert(ui_metal_test_atlas_direct_grows(direct) == 2u);
    snprintf(tag, sizeof(tag), "icon-512@%.0fx", scale);
    assert_pixels_match(direct, blit, pd, pb, nb, tag);
    assert_free_permits(direct, k_ring_count);

    // 4. Grow glyph atlas past 128 rows with a resident run and a dedicated (> 124 px) glyph.
    uint64_t grows_before = ui_metal_test_atlas_direct_grows(direct);
    assert(render_glyph_grow(direct, W, H, scale, "Hello 123", 76.0f, 3u, true, NULL) != 0u);
    assert(render_glyph_grow(blit, W, H, scale, "Hello 123", 76.0f, 3u, true, NULL) != 0u);
    uint32_t gh = ui_metal_test_glyph_atlas_height(direct);
    assert(gh >= 256u && gh == ui_metal_test_glyph_atlas_height(blit));
    assert(ui_metal_test_atlas_direct_grows(direct) == grows_before + 1u);
    snprintf(tag, sizeof(tag), "glyph-grow@%.0fx", scale);
    assert_pixels_match(direct, blit, pd, pb, nb, tag);
    assert_free_permits(direct, k_ring_count);

    // 5. Re-render frame 1 with zero new uploads; must match both blit and original frame 1.
    uint64_t df_before = ui_metal_test_atlas_direct_frames(direct);
    assert(render_simple(direct, W, H, k_rocket, small_pt, "Hello 123", 18.0f) != 0u);
    assert(render_simple(blit, W, H, k_rocket, small_pt, "Hello 123", 18.0f) != 0u);
    assert(ui_metal_test_atlas_direct_frames(direct) == df_before);
    assert(ui_metal_test_atlas_blit_frames(direct) == 0u);
    snprintf(tag, sizeof(tag), "replay@%.0fx", scale);
    assert_pixels_match(direct, blit, pd, pb, nb, tag);
    assert(memcmp(pd, p0, nb) == 0);
    assert_free_permits(direct, k_ring_count);

    ui_metal_destroy(direct);
    ui_metal_destroy(blit);

    // 6. Simultaneous icon + glyph atlas growth in a single frame.
    UiMetal *d2 = ui_metal_create(NULL, W, H, scale, true);
    UiMetal *b2 = ui_metal_create(NULL, W, H, scale, true);
    assert(d2 && b2);
    ui_metal_test_set_force_atlas_blit(b2, true);
    assert(render_simple(d2, W, H, k_rocket, small_pt, "Seed", 18.0f) != 0u);
    assert(render_simple(b2, W, H, k_rocket, small_pt, "Seed", 18.0f) != 0u);
    assert(render_glyph_grow(d2, W, H, scale, "Seed", 76.0f, 3u, false, k_fire) != 0u);
    assert(render_glyph_grow(b2, W, H, scale, "Seed", 76.0f, 3u, false, k_fire) != 0u);
    assert(ui_metal_test_icon_atlas_height(d2) == 256u);
    assert(ui_metal_test_glyph_atlas_height(d2) >= 256u);
    assert(ui_metal_test_atlas_direct_grows(d2) == 2u);
    assert(ui_metal_test_atlas_blit_frames(d2) == 0u);
    snprintf(tag, sizeof(tag), "both-grow@%.0fx", scale);
    assert_pixels_match(d2, b2, pd, pb, nb, tag);
    assert_free_permits(d2, k_ring_count);
    ui_metal_destroy(d2);
    ui_metal_destroy(b2);

    free(pd);
    free(pb);
    free(p0);
}

static void test_permit_busy_fallback(void) {
    const uint32_t W = 256u, H = 200u;
    const float scale = 2.0f;
    const size_t nb = (size_t)(W * 2u) * (size_t)(H * 2u) * 4u;
    uint8_t *pm = malloc(nb);
    uint8_t *pr = malloc(nb);
    assert(pm && pr);

    UiMetal *m = ui_metal_create(NULL, W, H, scale, true);
    UiMetal *ref = ui_metal_create(NULL, W, H, scale, true);
    assert(m && ref);
    ui_metal_test_set_force_atlas_blit(ref, true);

    dispatch_semaphore_t sem = ui_metal_test_inflight(m);
    assert(sem != nil);

    // Seed on the direct path.
    assert(render_simple(m, W, H, k_rocket, 20.0f, "Alpha", 18.0f) != 0u);
    assert(render_simple(ref, W, H, k_rocket, 20.0f, "Alpha", 18.0f) != 0u);
    assert(ui_metal_test_atlas_direct_frames(m) == 1u);
    assert(ui_metal_test_atlas_blit_frames(m) == 0u);
    assert_free_permits(m, 3u);

    // Hold 1 of 3 permits: frame takes 1, try_acquire_idle_permits gets 1 of 2, fails on the
    // last, immediately returns the 1 extra permit, and grows via ordered blit without waiting.
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0);
    double t0 = now_ms();
    assert(render_icon_grow_pair(m, W, H, scale, k_rocket, k_fire, "Beta") != 0u);
    assert(now_ms() - t0 < 1000.0);
    assert(render_icon_grow_pair(ref, W, H, scale, k_rocket, k_fire, "Beta") != 0u);
    assert(ui_metal_test_atlas_direct_frames(m) == 1u);
    assert(ui_metal_test_atlas_blit_frames(m) == 1u);
    assert(ui_metal_test_atlas_blit_grows(m) == 1u);
    assert(ui_metal_test_icon_atlas_height(m) == 256u);
    assert_free_permits(m, 2u);
    assert_pixels_match(m, ref, pm, pr, nb, "busy-1");

    // Hold 2 of 3 permits: frame takes the last permit, try_acquire_idle_permits gets 0 of 2,
    // falls back to blit, and leaves exactly 1 permit free after completion.
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0);
    t0 = now_ms();
    assert(render_simple(m, W, H, k_star, 20.0f, "Gamma", 18.0f) != 0u);
    assert(now_ms() - t0 < 1000.0);
    assert(render_simple(ref, W, H, k_star, 20.0f, "Gamma", 18.0f) != 0u);
    assert(ui_metal_test_atlas_direct_frames(m) == 1u);
    assert(ui_metal_test_atlas_blit_frames(m) == 2u);
    assert_free_permits(m, 1u);
    assert_pixels_match(m, ref, pm, pr, nb, "busy-2");

    // Release both held permits: next growth returns to the direct path and copies rows
    // that were previously written by the GPU blit fallback.
    dispatch_semaphore_signal(sem);
    dispatch_semaphore_signal(sem);
    assert_free_permits(m, 3u);

    assert(render_symbol_batch(m, W, H, scale, 0u, 15u) != 0u);
    assert(render_symbol_batch(ref, W, H, scale, 0u, 15u) != 0u);
    assert(ui_metal_test_atlas_direct_frames(m) == 2u);
    assert(ui_metal_test_atlas_blit_frames(m) == 2u);
    assert(ui_metal_test_atlas_direct_grows(m) == 1u);
    assert(ui_metal_test_icon_atlas_height(m) == 512u);
    assert_free_permits(m, 3u);
    assert_pixels_match(m, ref, pm, pr, nb, "busy-recover");

    ui_metal_destroy(m);
    ui_metal_destroy(ref);
    free(pm);
    free(pr);
}

static void test_failed_growth_allocation(void) {
    const uint32_t W = 256u, H = 200u;
    const float scale = 2.0f;
    const size_t nb = (size_t)(W * 2u) * (size_t)(H * 2u) * 4u;
    uint8_t *pm = malloc(nb);
    uint8_t *pr = malloc(nb);
    assert(pm && pr);

    // 1. Direct-path icon atlas growth failure leaves old texture and all 3 permits intact.
    UiMetal *m = ui_metal_create(NULL, W, H, scale, true);
    UiMetal *ref = ui_metal_create(NULL, W, H, scale, true);
    assert(m && ref);
    assert(render_simple(m, W, H, k_rocket, 20.0f, "Keep", 18.0f) != 0u);
    uintptr_t old_icon = ui_metal_test_icon_atlas_ptr(m);
    uintptr_t old_glyph = ui_metal_test_glyph_atlas_ptr(m);
    uint64_t drops = ui_metal_dropped_frames(m);
    uint64_t df = ui_metal_test_atlas_direct_frames(m);
    assert(old_icon != 0u && ui_metal_test_icon_atlas_height(m) == 128u);

    ui_metal_test_fail_next_atlas_grow(m);
    assert(render_icon_grow_pair(m, W, H, scale, k_rocket, k_fire, "Keep") == 0u);
    assert(ui_metal_dropped_frames(m) == drops + 1u);
    assert(ui_metal_test_icon_atlas_ptr(m) == old_icon);
    assert(ui_metal_test_icon_atlas_height(m) == 128u);
    assert(ui_metal_test_glyph_atlas_ptr(m) == old_glyph);
    assert(ui_metal_test_atlas_direct_grows(m) == 0u);
    assert(ui_metal_test_atlas_direct_frames(m) == df);
    assert_free_permits(m, 3u);

    // Subsequent frame resets the dropped icon atlas and recovers with exact pixel parity.
    assert(render_icon_grow_pair(m, W, H, scale, k_rocket, k_fire, "Keep") != 0u);
    assert(render_icon_grow_pair(ref, W, H, scale, k_rocket, k_fire, "Keep") != 0u);
    assert(ui_metal_test_icon_atlas_height(m) == 256u);
    assert_free_permits(m, 3u);
    assert_pixels_match(m, ref, pm, pr, nb, "fail-icon-recover");

    // 2. Direct-path glyph atlas growth failure leaves old glyph texture and permits intact.
    old_glyph = ui_metal_test_glyph_atlas_ptr(m);
    drops = ui_metal_dropped_frames(m);
    df = ui_metal_test_atlas_direct_frames(m);
    uint64_t grows = ui_metal_test_atlas_direct_grows(m);
    assert(ui_metal_test_glyph_atlas_height(m) == 128u);

    ui_metal_test_fail_next_atlas_grow(m);
    assert(render_glyph_grow(m, W, H, scale, "Keep", 76.0f, 3u, false, NULL) == 0u);
    assert(ui_metal_dropped_frames(m) == drops + 1u);
    assert(ui_metal_test_glyph_atlas_ptr(m) == old_glyph);
    assert(ui_metal_test_glyph_atlas_height(m) == 128u);
    assert(ui_metal_test_atlas_direct_grows(m) == grows);
    assert(ui_metal_test_atlas_direct_frames(m) == df);
    assert_free_permits(m, 3u);

    assert(render_glyph_grow(m, W, H, scale, "Keep", 76.0f, 3u, false, NULL) != 0u);
    assert(render_glyph_grow(ref, W, H, scale, "Keep", 76.0f, 3u, false, NULL) != 0u);
    assert(ui_metal_test_glyph_atlas_height(m) >= 256u);
    assert_free_permits(m, 3u);
    assert_pixels_match(m, ref, pm, pr, nb, "fail-glyph-recover");
    ui_metal_destroy(m);
    ui_metal_destroy(ref);

    // 3. Blit-fallback growth failure (1 permit held) ends the encoder and leaks no permits.
    UiMetal *mb = ui_metal_create(NULL, W, H, scale, true);
    assert(mb);
    assert(render_simple(mb, W, H, k_rocket, 20.0f, "Busy", 18.0f) != 0u);
    old_icon = ui_metal_test_icon_atlas_ptr(mb);
    drops = ui_metal_dropped_frames(mb);
    dispatch_semaphore_t sem = ui_metal_test_inflight(mb);
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0);
    ui_metal_test_fail_next_atlas_grow(mb);
    assert(render_icon_grow_pair(mb, W, H, scale, k_rocket, k_fire, "Busy") == 0u);
    assert(ui_metal_dropped_frames(mb) == drops + 1u);
    assert(ui_metal_test_icon_atlas_ptr(mb) == old_icon);
    assert(ui_metal_test_icon_atlas_height(mb) == 128u);
    assert(ui_metal_test_atlas_blit_grows(mb) == 0u);
    assert_free_permits(mb, 2u);
    dispatch_semaphore_signal(sem);
    assert_free_permits(mb, 3u);
    ui_metal_destroy(mb);

    free(pm);
    free(pr);
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication].activationPolicy = NSApplicationActivationPolicyProhibited;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            printf("metal_atlas_mac_test: skipped (no Metal device)\n");
            return 0;
        }
        bool unified = dev.hasUnifiedMemory ? true : false;
        test_storage_modes_and_private_fallback(unified);
        if (unified) {
            test_direct_parity_and_growth_at_scale(1.0f);
            test_direct_parity_and_growth_at_scale(2.0f);
            test_permit_busy_fallback();
            test_failed_growth_allocation();
        }
        printf("metal_atlas_mac_test: ok\n");
    }
    return 0;
}