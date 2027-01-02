// clang -std=c23 -O2 -Wall -Wextra -Werror tests/text_atlas_win_core_test.c -o .build/text_atlas_win_core_test
// Pure unit tests for grow-on-demand Windows glyph atlas and mid-frame f16 V-UV rescaling (#1548).
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../libs/ui/win/text_atlas_win_core.h"

static void unpack_uv(blood_f16x2 v, uint16_t out[2]) {
    memcpy(out, &v, sizeof(uint16_t) * 2u);
}

static void assert_uv_exact(const GlyphInst *g, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t atlas_h) {
    uint16_t p[2], s[2];
    unpack_uv(g->uv_pos, p);
    unpack_uv(g->uv_size, s);
    uint16_t want_u = ui_f32_to_f16_bits((float)x / (float)UI_ATLAS_DIM);
    uint16_t want_v = ui_f32_to_f16_bits((float)y / (float)atlas_h);
    uint16_t want_uw = ui_f32_to_f16_bits((float)w / (float)UI_ATLAS_DIM);
    uint16_t want_vh = ui_f32_to_f16_bits((float)h / (float)atlas_h);
    assert(p[0] == want_u);
    assert(p[1] == want_v);
    assert(s[0] == want_uw);
    assert(s[1] == want_vh);
    assert(ui_f16_bits_to_f32(p[1]) * (float)atlas_h == (float)y);
    assert(ui_f16_bits_to_f32(s[1]) * (float)atlas_h == (float)h);
}

static void test_init_and_lazy_cleartype(void) {
    UiWinGlyphAtlas a;
    assert(ui_win_atlas_init(&a));
    assert(a.r8 != NULL);
    assert(a.rgba == NULL);
    assert(a.height == UI_ATLAS_INIT_H);
    assert(UI_ATLAS_INIT_H == 256u);
    assert(UI_ATLAS_DIM == 2048u);
    assert(!a.full);
    assert(!ui_win_atlas_non_empty(&a));

    uint32_t y0 = 0u, y1 = 0u;
    assert(ui_win_atlas_take_dirty(&a, &y0, &y1));
    assert(y0 == 0u && y1 == 256u);
    assert(!ui_win_atlas_take_dirty(&a, &y0, &y1));
    assert(!ui_win_atlas_take_dirty_rgba(&a, &y0, &y1));

    // Allocate a grayscale glyph before ClearType is enabled; RGBA stays 0 B.
    uint32_t gx = 0u, gy = 0u;
    assert(ui_win_atlas_alloc(&a, 12u, 18u, &gx, &gy));
    assert(gx == 1u && gy == 1u);
    assert(a.rgba == NULL);
    assert(ui_win_atlas_non_empty(&a));
    a.r8[(size_t)(gy + 2u) * UI_ATLAS_DIM + (gx + 3u)] = 0xA5u;

    assert(ui_win_atlas_take_dirty(&a, &y0, &y1));
    assert(y0 == 1u && y1 == 19u);

    // Enabling ClearType lazily allocates at the current height and backfills grayscale ink.
    assert(ui_win_atlas_ensure_rgba(&a));
    assert(a.rgba != NULL);
    size_t idx = ((size_t)(gy + 2u) * UI_ATLAS_DIM + (gx + 3u)) * 4u;
    assert(a.rgba[idx + 0u] == 0xA5u);
    assert(a.rgba[idx + 1u] == 0xA5u);
    assert(a.rgba[idx + 2u] == 0xA5u);
    assert(a.rgba[idx + 3u] == 255u);
    // Unwritten neighbor stays transparent zero.
    assert(a.rgba[idx + 4u] == 0u && a.rgba[idx + 7u] == 0u);
    assert(ui_win_atlas_take_dirty_rgba(&a, &y0, &y1));
    assert(y0 == 0u && y1 == 256u);

    // Dropping ClearType returns RGBA to 0 B.
    ui_win_atlas_drop_rgba(&a);
    assert(a.rgba == NULL);
    assert(!ui_win_atlas_take_dirty_rgba(&a, &y0, &y1));

    ui_win_atlas_free(&a);
    assert(a.r8 == NULL && a.rgba == NULL && a.height == 0u);
}

static void test_growth_preserves_pixels_and_midframe_uvs(void) {
    UiWinGlyphAtlas a;
    assert(ui_win_atlas_init(&a));
    assert(ui_win_atlas_ensure_rgba(&a));
    uint32_t y0 = 0u, y1 = 0u;
    assert(ui_win_atlas_take_dirty(&a, &y0, &y1));
    assert(ui_win_atlas_take_dirty_rgba(&a, &y0, &y1));

    GlyphInst emitted[4];
    memset(emitted, 0, sizeof(emitted));
    uint32_t coords[4][4];
    uint32_t n = 0u;

    // Emit glyph 0 on shelf 0 (2000 x 200) at height 256.
    uint32_t ax = 0u, ay = 0u;
    assert(ui_win_atlas_alloc(&a, 2000u, 200u, &ax, &ay));
    assert(a.height == 256u && ax == 1u && ay == 1u);
    a.r8[(size_t)(ay + 199u) * UI_ATLAS_DIM + (ax + 7u)] = 0x7Bu;
    size_t ct0 = ((size_t)(ay + 199u) * UI_ATLAS_DIM + (ax + 7u)) * 4u;
    a.rgba[ct0 + 0u] = 0x11u;
    a.rgba[ct0 + 1u] = 0x22u;
    a.rgba[ct0 + 2u] = 0x33u;
    a.rgba[ct0 + 3u] = 0xFFu;
    emitted[n].uv_pos = ui_f16x2((float)ax / (float)UI_ATLAS_DIM, (float)ay / (float)a.height);
    emitted[n].uv_size = ui_f16x2(2000.0f / (float)UI_ATLAS_DIM, 200.0f / (float)a.height);
    coords[n][0] = ax; coords[n][1] = ay; coords[n][2] = 2000u; coords[n][3] = 200u;
    n++;

    // Emit glyph 1 (2000 x 100): wraps to y = 202, needs 202 + 100 + 2 = 304 -> grows 256 -> 512.
    uint32_t prev_h = a.height;
    assert(ui_win_atlas_alloc(&a, 2000u, 100u, &ax, &ay));
    assert(a.height == 512u && ax == 1u && ay == 202u);
    ui_win_atlas_rescale_glyph_uv_v(emitted, n, prev_h, a.height);
    emitted[n].uv_pos = ui_f16x2((float)ax / (float)UI_ATLAS_DIM, (float)ay / (float)a.height);
    emitted[n].uv_size = ui_f16x2(2000.0f / (float)UI_ATLAS_DIM, 100.0f / (float)a.height);
    coords[n][0] = ax; coords[n][1] = ay; coords[n][2] = 2000u; coords[n][3] = 100u;
    n++;

    // Existing pixels preserved; newly grown rows zeroed; full [0, 512) marked dirty for both.
    assert(a.r8[(size_t)200u * UI_ATLAS_DIM + 8u] == 0x7Bu);
    assert(a.rgba[ct0 + 0u] == 0x11u && a.rgba[ct0 + 1u] == 0x22u &&
           a.rgba[ct0 + 2u] == 0x33u && a.rgba[ct0 + 3u] == 0xFFu);
    assert(a.r8[(size_t)256u * UI_ATLAS_DIM] == 0u);
    assert(a.r8[(size_t)511u * UI_ATLAS_DIM + (UI_ATLAS_DIM - 1u)] == 0u);
    assert(a.rgba[((size_t)511u * UI_ATLAS_DIM + (UI_ATLAS_DIM - 1u)) * 4u] == 0u);
    assert(ui_win_atlas_take_dirty(&a, &y0, &y1) && y0 == 0u && y1 == 512u);
    assert(ui_win_atlas_take_dirty_rgba(&a, &y0, &y1) && y0 == 0u && y1 == 512u);

    // Emit glyph 2 (2000 x 256): wraps to y = 303, needs 561 -> grows 512 -> 1024.
    prev_h = a.height;
    assert(ui_win_atlas_alloc(&a, 2000u, 256u, &ax, &ay));
    assert(a.height == 1024u && ax == 1u && ay == 303u);
    ui_win_atlas_rescale_glyph_uv_v(emitted, n, prev_h, a.height);
    emitted[n].uv_pos = ui_f16x2((float)ax / (float)UI_ATLAS_DIM, (float)ay / (float)a.height);
    emitted[n].uv_size = ui_f16x2(2000.0f / (float)UI_ATLAS_DIM, 256.0f / (float)a.height);
    coords[n][0] = ax; coords[n][1] = ay; coords[n][2] = 2000u; coords[n][3] = 256u;
    n++;

    // Emit glyph 3 (2000 x 500): wraps to y = 560, needs 1062 -> grows 1024 -> 2048.
    prev_h = a.height;
    assert(ui_win_atlas_alloc(&a, 2000u, 500u, &ax, &ay));
    assert(a.height == 2048u && ax == 1u && ay == 560u);
    ui_win_atlas_rescale_glyph_uv_v(emitted, n, prev_h, a.height);
    emitted[n].uv_pos = ui_f16x2((float)ax / (float)UI_ATLAS_DIM, (float)ay / (float)a.height);
    emitted[n].uv_size = ui_f16x2(2000.0f / (float)UI_ATLAS_DIM, 500.0f / (float)a.height);
    coords[n][0] = ax; coords[n][1] = ay; coords[n][2] = 2000u; coords[n][3] = 500u;
    n++;

    // Every earlier glyph's f16 UV is still bit-exact after chained rescaling 256 -> 512 -> 1024 -> 2048.
    for (uint32_t i = 0u; i < n; i++) {
        assert_uv_exact(&emitted[i], coords[i][0], coords[i][1], coords[i][2], coords[i][3], 2048u);
    }
    assert(a.r8[(size_t)200u * UI_ATLAS_DIM + 8u] == 0x7Bu);
    assert(a.rgba[ct0 + 2u] == 0x33u);

    ui_win_atlas_free(&a);
}

static void test_multistep_jump_and_f16_exactness(void) {
    UiWinGlyphAtlas a;
    assert(ui_win_atlas_init(&a));
    uint32_t ax = 0u, ay = 0u;
    // Fill to y = 1 + 253 = 254 (fits in 256: 1 + 253 + 1 = 255 < 256).
    assert(ui_win_atlas_alloc(&a, 2000u, 253u, &ax, &ay));
    assert(a.height == 256u);
    // Next glyph wraps to y = 255, height 256 -> 255 + 256 + 2 = 513 -> jumps 256 -> 1024.
    GlyphInst g;
    memset(&g, 0, sizeof(g));
    g.uv_pos = ui_f16x2(1.0f / (float)UI_ATLAS_DIM, 255.0f / 256.0f);
    g.uv_size = ui_f16x2(17.0f / (float)UI_ATLAS_DIM, 1.0f / 256.0f);
    assert(ui_win_atlas_alloc(&a, 2000u, 256u, &ax, &ay));
    assert(a.height == 1024u && ay == 255u);
    ui_win_atlas_rescale_glyph_uv_v(&g, 1u, 256u, 1024u);
    assert_uv_exact(&g, 1u, 255u, 17u, 1u, 1024u);
    // RGBA stayed NULL through growth and its dirty sentinel updated to new height.
    assert(a.rgba == NULL && a.ct_dirty_y0 == 1024u && a.ct_dirty_y1 == 0u);
    ui_win_atlas_free(&a);
}

static void test_cap_full_reset_and_dirty_clamp(void) {
    UiWinGlyphAtlas a;
    assert(ui_win_atlas_init(&a));
    assert(ui_win_atlas_next_height(256u, 256u) == 256u);
    assert(ui_win_atlas_next_height(256u, 257u) == 512u);
    assert(ui_win_atlas_next_height(256u, 2048u) == 2048u);
    assert(ui_win_atlas_next_height(2048u, 2049u) == 0u);

    uint32_t ax = 0u, ay = 0u;
    assert(ui_win_atlas_alloc(&a, 2000u, 2000u, &ax, &ay));
    assert(a.height == 2048u && !a.full);
    a.r8[(size_t)10u * UI_ATLAS_DIM + 10u] = 0xEEu;

    uint32_t saved_sx = a.shelf_x, saved_sy = a.shelf_y, saved_sh = a.shelf_h;
    // Wrapping to y = 2002 with height 50 exceeds 2048 (2002 + 50 + 1 = 2053 >= 2048).
    assert(!ui_win_atlas_alloc(&a, 2000u, 50u, &ax, &ay));
    assert(a.height == 2048u);
    assert(a.full);
    assert(a.shelf_x == saved_sx && a.shelf_y == saved_sy && a.shelf_h == saved_sh);

    // A narrow glyph still fits in the remaining width of the current shelf before reset.
    assert(ui_win_atlas_alloc(&a, 10u, 10u, &ax, &ay));
    assert(ax == saved_sx && ay == saved_sy);

    // Reset clears full, zeroes pixels, keeps height 2048, and marks [0, 2048) dirty.
    ui_win_atlas_reset(&a);
    assert(!a.full);
    assert(a.height == 2048u);
    assert(!ui_win_atlas_non_empty(&a));
    assert(a.r8[(size_t)10u * UI_ATLAS_DIM + 10u] == 0u);
    uint32_t y0 = 0u, y1 = 0u;
    assert(ui_win_atlas_take_dirty(&a, &y0, &y1) && y0 == 0u && y1 == 2048u);

    // Abort-restore dirty clamping.
    ui_win_atlas_mark_dirty(&a, 100u, 4096u);
    assert(ui_win_atlas_take_dirty(&a, &y0, &y1) && y0 == 100u && y1 == 2048u);
    ui_win_atlas_mark_dirty(&a, 2048u, 3000u);
    assert(!ui_win_atlas_take_dirty(&a, &y0, &y1));

    ui_win_atlas_free(&a);
}

int main(void) {
    test_init_and_lazy_cleartype();
    test_growth_preserves_pixels_and_midframe_uvs();
    test_multistep_jump_and_f16_exactness();
    test_cap_full_reset_and_dirty_clamp();
    printf("text_atlas_win_core_test: ok\n");
    return 0;
}
