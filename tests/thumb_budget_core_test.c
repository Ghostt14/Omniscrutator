// clang -std=c11 -O2 -Wall -Wextra -Werror tests/thumb_budget_core_test.c -lm -o thumb_budget_core_test
// Portable tests for the preview sizing and cache budget shared by macOS and Windows.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../libs/switchblade_host/mac/thumb_budget_core.h"

// The clipboard preview card (clip_preview_card_rect) and its RADIUS_INNER corner.
#define STAGE_W 385u
#define STAGE_H 192u
#define RAD (10u * 16u)

static bool near_eq(double a, double b) { return fabs(a - b) < 1e-6; }

static void test_screenshot_fits_stage(void) {
    SbPreviewPlan p = sb_tcache_preview_plan(1920u, 1080u, STAGE_W, STAGE_H, RAD, 2.0f);
    assert(p.logical_w == 1536u && p.logical_h == 864u);
    assert(p.tex_w == 612u && p.tex_h == 344u);
    assert(sb_tcache_bytes(p.tex_w, p.tex_h) < sb_tcache_bytes(p.logical_w, p.logical_h) / 6u);

    // The on-screen corner radius is still 10 pt.
    double drawn_w = 1536.0 * (172.0 / 864.0);
    assert(near_eq(p.radius * drawn_w / (double)p.tex_w, 10.0));

    p = sb_tcache_preview_plan(1920u, 1080u, STAGE_W, STAGE_H, RAD, 1.0f);
    assert(p.logical_w == 1536u && p.logical_h == 864u);
    assert(p.tex_w == 306u && p.tex_h == 172u);

    // Portrait sources are limited by height, wide ones by width.
    p = sb_tcache_preview_plan(1000u, 2000u, STAGE_W, STAGE_H, RAD, 2.0f);
    assert(p.logical_w == 768u && p.logical_h == 1536u && p.tex_w == 172u && p.tex_h == 344u);
    p = sb_tcache_preview_plan(1460u, 344u, STAGE_W, STAGE_H, RAD, 2.0f);
    assert(p.logical_w == 1460u && p.logical_h == 344u && p.tex_w == 730u && p.tex_h == 172u);
}

static void test_never_upscales(void) {
    // Smaller than the stage: drawn 1 px per pt, so the texture keeps every source pixel.
    SbPreviewPlan p = sb_tcache_preview_plan(100u, 80u, STAGE_W, STAGE_H, RAD, 2.0f);
    assert(p.logical_w == 100u && p.logical_h == 80u && p.tex_w == 100u && p.tex_h == 80u);
    assert(near_eq(p.radius, 10.0));

    // Slightly larger than the stage: 2x would exceed the source.
    p = sb_tcache_preview_plan(400u, 200u, STAGE_W, STAGE_H, RAD, 2.0f);
    assert(p.tex_w == 400u && p.tex_h == 200u);
    assert(near_eq(p.radius, 10.0 / (172.0 / 200.0)));

    p = sb_tcache_preview_plan(4000u, 4000u, 4096u, 4096u, RAD, 3.0f);
    assert(p.tex_w == 1536u && p.tex_h == 1536u);
}

static void test_radius_matches_previous_rule(void) {
    // Default radius, the 0.05 fit floor and the 28% cap, in logical pixels.
    SbPreviewPlan p = sb_tcache_preview_plan(1536u, 1536u, 60u, 60u, 0u, 2.0f);
    double fit = 40.0 / 1536.0;
    double logical_r = fmin(9.0 / fmax(fit, 0.05), 1536.0 * 0.28);
    assert(near_eq(p.radius, logical_r * (double)p.tex_w / 1536.0));
    p = sb_tcache_preview_plan(20u, 10u, STAGE_W, STAGE_H, 0u, 1.0f);
    assert(near_eq(p.radius, 2.8));
}

static void test_degenerate_inputs(void) {
    SbPreviewPlan p = sb_tcache_preview_plan(0u, 10u, STAGE_W, STAGE_H, RAD, 2.0f);
    assert(p.tex_w == 0u && p.tex_h == 0u);
    p = sb_tcache_preview_plan(16000u, 1u, STAGE_W, STAGE_H, RAD, 2.0f);
    assert(p.logical_w == 1536u && p.logical_h == 1u && p.tex_w == 730u && p.tex_h == 1u);
    p = sb_tcache_preview_plan(1280u, 960u, 16u, 16u, RAD, 1.0f);
    assert(p.tex_w == 320u && p.tex_h == 240u);
    p = sb_tcache_preview_plan(1280u, 960u, 340u, 260u, RAD, NAN);
    assert(p.tex_w == 320u && p.tex_h == 240u);
}

static void test_sweep_bounds(void) {
    const float scales[] = { 1.0f, 1.25f, 1.5f, 2.0f, 3.2f };
    for (uint32_t w = 7u; w < 5000u; w += 331u) {
        for (uint32_t h = 5u; h < 5000u; h += 277u) {
            for (size_t i = 0; i < sizeof(scales) / sizeof(scales[0]); i++) {
                SbPreviewPlan p = sb_tcache_preview_plan(w, h, STAGE_W, STAGE_H, RAD, scales[i]);
                assert(p.logical_w <= 1536u && p.logical_h <= 1536u);
                assert(p.tex_w >= 1u && p.tex_h >= 1u && p.tex_w <= p.logical_w && p.tex_h <= p.logical_h);
                double fit = fmin(fmin(365.0 / p.logical_w, 172.0 / p.logical_h), 1.0);
                double want_w = fmin(p.logical_w * fit * scales[i], (double)p.logical_w);
                double want_h = fmin(p.logical_h * fit * scales[i], (double)p.logical_h);
                assert(p.tex_w >= want_w - 1e-3 && p.tex_w < want_w + 1.0);
                assert(p.tex_h >= want_h - 1e-3 && p.tex_h < want_h + 1.0);
                assert(p.radius <= 0.5 * fmin(p.tex_w, p.tex_h));
            }
        }
    }
}

static void test_keys(void) {
    assert(!sb_tcache_kind_release_on_hide(SWITCHBLADE_THUMB_MINI));
    assert(!sb_tcache_kind_release_on_hide(SWITCHBLADE_THUMB_FAVICON));
    assert(!sb_tcache_kind_release_on_hide(SWITCHBLADE_THUMB_CONTACT));
    assert(sb_tcache_kind_release_on_hide(SWITCHBLADE_THUMB_CARD));
    assert(sb_tcache_kind_release_on_hide(SWITCHBLADE_THUMB_PREVIEW));

    const uint64_t keep_kinds[] = {
        SWITCHBLADE_THUMB_MINI,
        SWITCHBLADE_THUMB_FAVICON,
        SWITCHBLADE_THUMB_CONTACT,
    };
    const uint64_t raws[] = { UINT64_C(0x7FFFFFFFFFFFFFFF), UINT64_C(0xFFFFFFFFFFFFFFFF) };
    for (size_t i = 0; i < sizeof(keep_kinds) / sizeof(keep_kinds[0]); i++) {
        uint64_t kind = keep_kinds[i];
        for (size_t j = 0; j < sizeof(raws) / sizeof(raws[0]); j++) {
            uint64_t tagged = sb_tcache_tag_key(raws[j], kind, 2.0f);
            assert(!sb_tcache_is_preview(tagged));
            assert(!sb_tcache_release_on_hide(tagged));
        }
        assert(sb_tcache_tag_key(SB_TCACHE_HIDE_MASK, kind, 2.0f) != 0u);
        assert(sb_tcache_tag_key(42u, kind, 1.0f) == sb_tcache_tag_key(42u, kind, 2.0f));
    }

    for (uint64_t k = 1u; k < 2000u; k++) {
        uint64_t h = k * UINT64_C(0x9E3779B97F4A7C15);
        uint64_t a = sb_tcache_tag_key(h, SWITCHBLADE_THUMB_PREVIEW, 2.0f);
        assert(sb_tcache_is_preview(a) && sb_tcache_release_on_hide(a));
        assert((a & SB_TCACHE_CARD_KEY) == 0u);
        assert(a == sb_tcache_tag_key(h, SWITCHBLADE_THUMB_PREVIEW, 2.0f));
        assert(a != sb_tcache_tag_key(h, SWITCHBLADE_THUMB_PREVIEW, 1.0f));

        // Cards release on hide, clear bit 63 (Windows FNV hashes can set it),
        // are never tagged as previews, and do not fold scale into the key.
        uint64_t c = sb_tcache_tag_key(h | (UINT64_C(1) << 63), SWITCHBLADE_THUMB_CARD, 2.0f);
        assert(!sb_tcache_is_preview(c) && sb_tcache_release_on_hide(c));
        assert(c == sb_tcache_tag_key(h, SWITCHBLADE_THUMB_CARD, 1.0f));
        assert(c != a);
        assert(c != sb_tcache_tag_key(h, SWITCHBLADE_THUMB_MINI, 2.0f));
    }
    // macOS contact keys set bit 63 and are never previews or released on hide.
    uint64_t contact = (UINT64_C(1) << 63) | SB_TCACHE_HIDE_MASK | 5u;
    assert(!sb_tcache_is_preview(contact));
    assert(!sb_tcache_release_on_hide(contact));
}

typedef struct { int pad; SbThumbUse use; char tail[3]; } Slot;
#define CAP 240u
static Slot slots[CAP];
static uint64_t tick;

static uint32_t insert(uint32_t bytes) {
    uint32_t v;
    while ((v = sb_tcache_victim(&slots[0].use, sizeof(Slot), CAP, bytes, SB_TCACHE_BUDGET_BYTES)) < CAP) {
        memset(&slots[v], 0, sizeof(Slot));
    }
    uint32_t ix = sb_tcache_free_slot(&slots[0].use, sizeof(Slot), CAP);
    assert(ix < CAP);
    slots[ix].use.lru = ++tick;
    slots[ix].use.bytes = bytes;
    return ix;
}
static uint64_t used(void) { return sb_tcache_used_bytes(&slots[0].use, sizeof(Slot), CAP); }

static void test_slot_cap(void) {
    memset(slots, 0, sizeof(slots));
    for (uint32_t i = 0; i < CAP; i++) assert(insert(sb_tcache_bytes(64u, 64u)) == i);
    slots[0].use.lru = ++tick; // touch the oldest
    assert(insert(sb_tcache_bytes(64u, 64u)) == 1u);
    assert(used() == (uint64_t)CAP * sb_tcache_bytes(64u, 64u));
}

static void test_byte_budget(void) {
    memset(slots, 0, sizeof(slots));
    const uint32_t mib = 1024u * 1024u;
    for (uint32_t i = 0; i < 24u; i++) assert(insert(mib) == i);
    assert(used() == SB_TCACHE_BUDGET_BYTES);
    slots[0].use.lru = ++tick;
    // One 3 MiB entry evicts the three least recently used.
    assert(insert(3u * mib) == 1u);
    assert(slots[0].use.bytes == mib && slots[2].use.bytes == 0u && slots[3].use.bytes == 0u && slots[4].use.bytes == mib);
    assert(used() == SB_TCACHE_BUDGET_BYTES);

    // A maximum-size preview fits in a full cache.
    uint32_t max_preview = sb_tcache_bytes(SB_TCACHE_PREVIEW_MAX_PX, SB_TCACHE_PREVIEW_MAX_PX);
    assert(2u * (uint64_t)max_preview <= SB_TCACHE_BUDGET_BYTES);
    uint32_t ix = insert(max_preview);
    assert(slots[ix].use.bytes == max_preview && used() <= SB_TCACHE_BUDGET_BYTES);

    for (uint32_t i = 0; i < 1000u; i++) {
        (void)insert(sb_tcache_bytes(64u + (i * 37u) % 1400u, 64u + (i * 91u) % 900u));
        assert(used() <= SB_TCACHE_BUDGET_BYTES);
    }

    // An entry over budget is admitted alone instead of looping.
    ix = insert(30u * mib);
    assert(ix == 0u && used() == 30u * (uint64_t)mib);
}

int main(void) {
    test_screenshot_fits_stage();
    test_never_upscales();
    test_radius_matches_previous_rule();
    test_degenerate_inputs();
    test_sweep_bounds();
    test_keys();
    test_slot_cap();
    test_byte_budget();
    printf("thumb_budget_core_test: ok\n");
    return 0;
}
