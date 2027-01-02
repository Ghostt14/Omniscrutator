// Headless wgpu regression tests for Linux QUAD_FROST scroll-edge and popover compositing.
// Run on Linux (requires libgui2linux.a, libwgpu_native.a, and a Vulkan ICD such as lavapipe):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/frost_linux_test.c libs/ui/.build/linux/libgui2linux.a libs/ui/.build/linux/libwgpu_native.a \
//     $(pkg-config --libs freetype2 harfbuzz fontconfig libpng cairo wayland-client xkbcommon xcb) \
//     -lpthread -ldl -lm -o .build/frost_linux_test && .build/frost_linux_test
#define _GNU_SOURCE
#include "gui2_linux.h"
#include "shell_linux_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PANEL_W 750u
#define PANEL_H 460u
#define SCALE   2u
#define PX_W    (PANEL_W * SCALE)
#define PX_H    (PANEL_H * SCALE)

#define FLAG_SQUIRCLE      1u
#define FLAG_PANEL_CORNER  2u
#define FLAG_OVERLAY       4u
#define FLAG_FROST_DOWN    (FLAG_OVERLAY | 256u | GUI2_QUAD_FROST)
#define FLAG_FROST_UP      (FLAG_OVERLAY | 512u | GUI2_QUAD_FROST)
#define FLAG_FROST_PANEL   (FLAG_OVERLAY | FLAG_SQUIRCLE | GUI2_QUAD_FROST)

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s:%d %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static int iabs(int v) { return v < 0 ? -v : v; }

static const uint8_t *px_at(const uint8_t *bgra, uint32_t x_pt, uint32_t y_pt) {
    uint32_t x = x_pt * SCALE;
    uint32_t y = y_pt * SCALE;
    return bgra + ((size_t)y * PX_W + x) * 4u;
}

static void check_near(const char *label, const uint8_t *got, const uint8_t *ref, int tol) {
    if (iabs((int)got[0] - (int)ref[0]) > tol ||
        iabs((int)got[1] - (int)ref[1]) > tol ||
        iabs((int)got[2] - (int)ref[2]) > tol ||
        iabs((int)got[3] - (int)ref[3]) > tol) {
        fprintf(stderr,
                "FAIL: %s BGRA=(%u,%u,%u,%u) expected near (%u,%u,%u,%u) tol=%d\n",
                label, got[0], got[1], got[2], got[3],
                ref[0], ref[1], ref[2], ref[3], tol);
        exit(1);
    }
}

static QuadInst make_light_panel(void) {
    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ 0.0f, 0.0f, (float)PANEL_W, (float)PANEL_H };
    q.kind = 0u;
    q.flags = FLAG_PANEL_CORNER;
    q.radii = (blood_f16x4){ (_Float16)22.0f, (_Float16)22.0f, (_Float16)22.0f, (_Float16)22.0f };
    // Premultiplied translucent Light panel (straight linear ~0.90, alpha 0.80) with a dark 1 pt rim.
    q.border = (blood_f16x4){ (_Float16)1.0f, (_Float16)0.0f, (_Float16)0.0f, (_Float16)0.0f };
    q.fill = (blood_f16x4){ (_Float16)0.72f, (_Float16)0.72f, (_Float16)0.72f, (_Float16)0.80f };
    q.second_ink = (blood_f16x4){ (_Float16)0.02f, (_Float16)0.02f, (_Float16)0.02f, (_Float16)0.25f };
    return q;
}

static QuadInst make_rect(float x, float y, float w, float h, float r, float g, float b, float a) {
    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ x, y, w, h };
    q.kind = 0u;
    q.flags = FLAG_SQUIRCLE;
    q.fill = (blood_f16x4){ (_Float16)r, (_Float16)g, (_Float16)b, (_Float16)a };
    return q;
}

static QuadInst make_frost(float x, float y, float w, float h, float radius, uint32_t flags, float alpha) {
    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ x, y, w, h };
    q.kind = 0u;
    q.flags = flags;
    q.radii = (blood_f16x4){ (_Float16)radius, (_Float16)radius, (_Float16)radius, (_Float16)radius };
    q.border = (blood_f16x4){ (_Float16)0.0f, (_Float16)0.0f, (_Float16)0.0f, (_Float16)alpha };
    return q;
}

static void render_and_read(Gui2LinuxGpu *g, const QuadInst *quads, uint32_t n, uint8_t *bgra) {
    size_t cap = (size_t)PX_W * PX_H * 4u;
    // preview_backdrop = false clears to transparent black (0,0,0,0), matching live Wayland/X11.
    CHECK(gui2_linux_gpu_render(g, quads, n, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
}

static void test_light_header_scroll_frost(Gui2LinuxGpu *g, uint8_t *bgra) {
    QuadInst quads[4];
    quads[0] = make_light_panel();
    // Scrolled dark row + bright red icon peeking under the 56 pt search header.
    quads[1] = make_rect(12.0f, 34.0f, 726.0f, 44.0f, 0.04f, 0.04f, 0.04f, 1.0f);
    quads[2] = make_rect(20.0f, 38.0f, 24.0f, 24.0f, 0.85f, 0.05f, 0.05f, 1.0f);
    // Exact Root header scroll-edge frost band from view_emit_edge_blur (x=2, y=2, w=746, h=68).
    quads[3] = make_frost(2.0f, 2.0f, 746.0f, 68.0f, 0.0f, FLAG_FROST_UP, 1.0f);

    render_and_read(g, quads, 4u, bgra);

    const uint8_t *corner = px_at(bgra, 2u, 2u);
    const uint8_t *ref = px_at(bgra, 375u, 200u);
    const uint8_t *hdr_c = px_at(bgra, 375u, 24u);
    const uint8_t *hdr_top = px_at(bgra, 375u, 12u);
    const uint8_t *hdr_l = px_at(bgra, 28u, 24u);
    const uint8_t *hdr_r = px_at(bgra, 722u, 24u);
    const uint8_t *hdr_veil = px_at(bgra, 375u, 38u);
    const uint8_t *row_below = px_at(bgra, 375u, 74u);

    printf("header: ref=(%u,%u,%u,%u) c=(%u,%u,%u,%u) top=(%u,%u,%u,%u) l=(%u,%u,%u,%u) r=(%u,%u,%u,%u) veil=(%u,%u,%u,%u)\n",
           ref[2], ref[1], ref[0], ref[3],
           hdr_c[2], hdr_c[1], hdr_c[0], hdr_c[3],
           hdr_top[2], hdr_top[1], hdr_top[0], hdr_top[3],
           hdr_l[2], hdr_l[1], hdr_l[0], hdr_l[3],
           hdr_r[2], hdr_r[1], hdr_r[0], hdr_r[3],
           hdr_veil[2], hdr_veil[1], hdr_veil[0], hdr_veil[3]);

    CHECK(corner[3] == 0u);
    check_near("header_center", hdr_c, ref, 2);
    check_near("header_top", hdr_top, ref, 2);
    check_near("header_left", hdr_l, ref, 2);
    check_near("header_right", hdr_r, ref, 2);
    // At y=38 (t = 1 - 36/68 = 0.47 >= 0.39), the scrolled row must be fully veiled into the panel glass.
    check_near("header_veiled_row", hdr_veil, ref, 2);
    // Below the 70 pt band, the dark row stays un-veiled.
    CHECK(row_below[0] < 80u && row_below[1] < 80u && row_below[2] < 80u && row_below[3] >= 250u);
}

static void test_footer_and_overlapping_popover_frost(Gui2LinuxGpu *g, uint8_t *bgra) {
    QuadInst quads[3];
    quads[0] = make_light_panel();
    quads[1] = make_frost(2.0f, 402.0f, 746.0f, 34.0f, 0.0f, FLAG_FROST_DOWN, 1.0f);
    quads[2] = make_frost(500.0f, 300.0f, 220.0f, 120.0f, 12.0f, FLAG_FROST_PANEL, 1.0f);

    render_and_read(g, quads, 3u, bgra);

    const uint8_t *ref = px_at(bgra, 375u, 200u);
    const uint8_t *foot = px_at(bgra, 200u, 425u);
    const uint8_t *pop = px_at(bgra, 610u, 360u);
    const uint8_t *overlap = px_at(bgra, 610u, 412u);

    check_near("footer_center", foot, ref, 2);
    check_near("popover_center", pop, ref, 3);
    check_near("popover_footer_overlap", overlap, ref, 3);
}

static void test_inset_header_scroll_frost(Gui2LinuxGpu *g, uint8_t *bgra) {
    QuadInst quads[3];
    quads[0] = make_light_panel();
    quads[1] = make_rect(12.0f, 80.0f, 306.0f, 36.0f, 0.04f, 0.04f, 0.04f, 1.0f);
    // Short (!chrome, h=22 <= 28) inset scroll-edge band under filter chips.
    quads[2] = make_frost(2.0f, 80.0f, 326.0f, 22.0f, 0.0f, FLAG_FROST_UP, 1.0f);

    render_and_read(g, quads, 3u, bgra);

    const uint8_t *ref = px_at(bgra, 375u, 200u);
    const uint8_t *top_edge = px_at(bgra, 160u, 81u);
    check_near("inset_header_top", top_edge, ref, 3);
}

static float srgb_u8_to_lin(uint8_t v) {
    float c = (float)v / 255.0f;
    return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}

static int comp_srgb_u8(uint8_t src_premul, uint8_t src_a, uint8_t dst) {
    float v = (float)src_premul + (float)dst * (1.0f - (float)src_a / 255.0f);
    if (v < 0.0f) return 0;
    if (v > 255.0f) return 255;
    return (int)lroundf(v);
}

static QuadInst make_bevel_panel_rgb(
    uint8_t r_u8, uint8_t g_u8, uint8_t b_u8, float fill_a,
    float key_lin, float key_a, float key_top, float key_bot,
    float lip_lin, float lip_a, float lip_top, float lip_bot
) {
    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ 0.0f, 0.0f, (float)PANEL_W, (float)PANEL_H };
    q.clip = q.rect;
    q.kind = 6u; // PANEL_BEVEL
    q.flags = FLAG_PANEL_CORNER;
    q.radii = (blood_f16x4){ (_Float16)22.0f, (_Float16)22.0f, (_Float16)22.0f, (_Float16)22.0f };
    q.border = (blood_f16x4){ (_Float16)key_top, (_Float16)key_bot, (_Float16)lip_top, (_Float16)lip_bot };
    q.fill = (blood_f16x4){
        (_Float16)(srgb_u8_to_lin(r_u8) * fill_a),
        (_Float16)(srgb_u8_to_lin(g_u8) * fill_a),
        (_Float16)(srgb_u8_to_lin(b_u8) * fill_a),
        (_Float16)fill_a,
    };
    float kl = key_lin * key_a;
    q.second_ink = (blood_f16x4){ (_Float16)kl, (_Float16)kl, (_Float16)kl, (_Float16)key_a };
    float ll = lip_lin * lip_a;
    q.shadow = (blood_f16x4){ (_Float16)ll, (_Float16)ll, (_Float16)ll, (_Float16)lip_a };
    return q;
}

static QuadInst make_bevel_panel(
    uint8_t fill_u8, float fill_a,
    float key_lin, float key_a, float key_top, float key_bot,
    float lip_lin, float lip_a, float lip_top, float lip_bot
) {
    return make_bevel_panel_rgb(fill_u8, fill_u8, fill_u8, fill_a, key_lin, key_a, key_top, key_bot, lip_lin, lip_a, lip_top, lip_bot);
}

static void check_corner_no_over_premul(const char *label, const uint8_t *bgra, uint32_t w) {
    for (uint32_t y = 0; y < 30u; y++) {
        for (uint32_t x = 0; x < 30u; x++) {
            const uint8_t *p = bgra + ((size_t)y * w + x) * 4u;
            if (p[3] == 0u) {
                CHECK(p[0] == 0u && p[1] == 0u && p[2] == 0u);
            } else if (p[3] < 255u) {
                // Allow 1 LSB for 8-bit sRGB attachment rounding.
                if (p[0] > p[3] + 1u || p[1] > p[3] + 1u || p[2] > p[3] + 1u) {
                    fprintf(stderr, "FAIL: %s over-premul at (%u,%u) BGRA=(%u,%u,%u,%u)\n",
                            label, x, y, p[0], p[1], p[2], p[3]);
                    exit(1);
                }
            }
        }
    }
}

// Regression test for #1154: live panel backing must follow light/dark updates and fold into
// the full-panel bevel card so 1x corners have neither a dark fringe over white nor a bright
// over-premultiplied halo over black, and airy dark presets keep no translucent edge gap.
static void test_panel_backing_corners_1x(void) {
    Gui2LinuxSurfaceDesc hd = { .kind = GUI2_LINUX_SURFACE_HEADLESS };
    // Start dark, matching launch without --light before blood_ui_set_glass syncs the theme.
    Gui2LinuxGpu *g = gui2_linux_gpu_create(&hd, PANEL_W, PANEL_H, 1.0f, false);
    CHECK(g != NULL);
    gui2_linux_gpu_set_panel_backing(g, true);
    size_t cap = (size_t)PANEL_W * PANEL_H * 4u;
    uint8_t *bgra = (uint8_t *)calloc(cap, 1u);
    CHECK(bgra != NULL);

    // Light Dusk (fill sRGB 234, alpha 0.92) with a dark outer rim and light inner lip.
    QuadInst light_dusk = make_bevel_panel(
        234u, 0.92f,
        srgb_u8_to_lin(32u), 0.11f, 1.30f, 1.60f,
        1.0f, 0.55f, 1.0f, 0.36f
    );

    // While still dark, the backing darkens the translucent light card interior.
    CHECK(gui2_linux_gpu_render(g, &light_dusk, 1u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    uint8_t dark_bg_mid = bgra[((size_t)200u * PANEL_W + 375u) * 4u + 1u];

    // Switching to light backing (as blood_ui_set_glass does for GlassAppearance_Light).
    gui2_linux_gpu_set_light_bg(g, true);
    CHECK(gui2_linux_gpu_render(g, &light_dusk, 1u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    const uint8_t *mid = bgra + ((size_t)200u * PANEL_W + 375u) * 4u;
    CHECK(mid[1] > dark_bg_mid + 4u && mid[1] >= 232u && mid[3] >= 253u);
    CHECK(bgra[3] == 0u && bgra[((size_t)2u * PANEL_W + 2u) * 4u + 3u] == 0u);
    check_corner_no_over_premul("light_dusk_1x", bgra, PANEL_W);

    // Top-left corner composited over white in sRGB space must not dip into a dark fringe,
    // and over black must stay clear outside the bevel's 1 px AA contour (x=14, y=0).
    int min_over_white = 255;
    for (uint32_t y = 0; y < 30u; y++) {
        for (uint32_t x = 0; x < 30u; x++) {
            const uint8_t *p = bgra + ((size_t)y * PANEL_W + x) * 4u;
            int w = comp_srgb_u8(p[1], p[3], 255u);
            if (w < min_over_white) min_over_white = w;
        }
    }
    const uint8_t *p14 = bgra + 14u * 4u;
    const uint8_t *p15 = bgra + 15u * 4u;
    printf("corner_1x: dark_mid=%u light_mid=%u min_over_white=%d p14_a=%u p15_a=%u\n",
           dark_bg_mid, mid[1], min_over_white, p14[3], p15[3]);
    CHECK(min_over_white >= 224);
    CHECK(p14[3] == 0u && p15[3] == 0u);

    // Fallback backing (no panel card quad) also stays free of over-premultiplied corner fringes.
    CHECK(gui2_linux_gpu_render(g, NULL, 0u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    CHECK(bgra[3] == 0u && bgra[((size_t)200u * PANEL_W + 375u) * 4u + 1u] >= 230u);
    check_corner_no_over_premul("fallback_light_1x", bgra, PANEL_W);

    // Switching back to dark backing: airy Dark Mist (fill sRGB 20, alpha 0.36) keeps full
    // backing right up to the straight edge with no translucent inset ring over white.
    gui2_linux_gpu_set_light_bg(g, false);
    QuadInst dark_mist = make_bevel_panel(
        20u, 0.36f,
        0.0f, 0.40f, 1.0f, 1.0f,
        1.0f, 0.05f, 2.05f, 0.98f
    );
    CHECK(gui2_linux_gpu_render(g, &dark_mist, 1u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    const uint8_t *e0 = bgra + 100u * 4u;
    const uint8_t *e1 = bgra + ((size_t)1u * PANEL_W + 100u) * 4u;
    const uint8_t *ei = bgra + ((size_t)20u * PANEL_W + 100u) * 4u;
    int e0_w = comp_srgb_u8(e0[1], e0[3], 255u);
    int e1_w = comp_srgb_u8(e1[1], e1[3], 255u);
    int ei_w = comp_srgb_u8(ei[1], ei[3], 255u);
    printf("dark_mist_edge_over_white: y0=%d y1=%d y20=%d\n", e0_w, e1_w, ei_w);
    CHECK(e0_w < 90 && iabs(e1_w - ei_w) <= 2);

    // Preview backdrop follows gui2_linux_gpu_set_light_bg too.
    gui2_linux_gpu_set_light_bg(g, true);
    CHECK(gui2_linux_gpu_render(g, NULL, 0u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, true) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    CHECK(bgra[1] >= 235u && bgra[3] == 255u);

    free(bgra);
    gui2_linux_gpu_destroy(g);
}

// Regression test for #1709: explicit theme.toml surface = "#RRGGBBAA" (preset_id bit 11)
// disables the fixed 95%/96% live panel backing so compositor blur shows through, clearing
// the bit restores the backing on live shells, and headless shells always keep backing off.
static void test_panel_backing_explicit_surface_alpha(void) {
    const uint32_t other_bits = 0x3FFu | 0x400u | (7u << 14);
    CHECK((GUI2_GLASS_KNOBS_SURFACE_ALPHA_BIT & other_bits) == 0u);
    CHECK(gui2_linux_wants_panel_backing(false, 0u));
    CHECK(gui2_linux_wants_panel_backing(false, other_bits));
    CHECK(!gui2_linux_wants_panel_backing(false, GUI2_GLASS_KNOBS_SURFACE_ALPHA_BIT));
    CHECK(!gui2_linux_wants_panel_backing(false, other_bits | GUI2_GLASS_KNOBS_SURFACE_ALPHA_BIT));
    CHECK(!gui2_linux_wants_panel_backing(true, 0u));
    CHECK(!gui2_linux_wants_panel_backing(true, other_bits));
    CHECK(!gui2_linux_wants_panel_backing(true, GUI2_GLASS_KNOBS_SURFACE_ALPHA_BIT));

    Gui2LinuxSurfaceDesc hd = { .kind = GUI2_LINUX_SURFACE_HEADLESS };
    Gui2LinuxGpu *g = gui2_linux_gpu_create(&hd, PANEL_W, PANEL_H, 1.0f, false);
    CHECK(g != NULL);
    size_t cap = (size_t)PANEL_W * PANEL_H * 4u;
    uint8_t *bgra = (uint8_t *)calloc(cap, 1u);
    CHECK(bgra != NULL);
    const size_t mid_off = ((size_t)200u * PANEL_W + 375u) * 4u;

    LinuxShell sh;
    memset(&sh, 0, sizeof(sh));
    sh.gpu = g;
    sh.headless = false;

    // surface = "#1a1b2680" (alpha 128/255).
    QuadInst half = make_bevel_panel_rgb(
        0x1au, 0x1bu, 0x26u, 128.0f / 255.0f,
        0.0f, 0.40f, 1.0f, 1.0f,
        1.0f, 0.06f, 2.05f, 0.98f
    );

    // Without bit 11, live panel backing folds in 0.95 dark backing (~249/255).
    SwitchbladeGlassKnobs k;
    memset(&k, 0, sizeof(k));
    k.preset_id = 1u;
    sb_sh_apply_glass_knobs(&sh, &k);
    CHECK(sh.has_knobs && sh.knobs.preset_id == 1u);
    CHECK(gui2_linux_gpu_render(g, &half, 1u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    uint8_t backed_a = bgra[mid_off + 3u];
    CHECK(backed_a >= 247u && backed_a <= 251u);

    // With bit 11 set, live panel backing turns off and alpha matches ~128/255 with clean corners.
    k.preset_id = 1u | GUI2_GLASS_KNOBS_SURFACE_ALPHA_BIT;
    sb_sh_apply_glass_knobs(&sh, &k);
    CHECK(sh.knobs.preset_id == k.preset_id);
    CHECK(gui2_linux_gpu_render(g, &half, 1u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    uint8_t direct_a = bgra[mid_off + 3u];
    printf("surface_alpha_1709: backed_a=%u direct_a=%u\n", backed_a, direct_a);
    CHECK(direct_a >= 126u && direct_a <= 130u);
    CHECK(bgra[3] == 0u && bgra[((size_t)2u * PANEL_W + 2u) * 4u + 3u] == 0u);
    check_corner_no_over_premul("surface_alpha_80", bgra, PANEL_W);

    // Explicit opaque (#1a1b26ff) and fully transparent (#1a1b2600) with bit 11 set.
    QuadInst opaque = make_bevel_panel_rgb(
        0x1au, 0x1bu, 0x26u, 1.0f,
        0.0f, 0.40f, 1.0f, 1.0f,
        1.0f, 0.06f, 2.05f, 0.98f
    );
    CHECK(gui2_linux_gpu_render(g, &opaque, 1u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    CHECK(bgra[mid_off + 3u] == 255u && bgra[3] == 0u);

    QuadInst clear = make_bevel_panel_rgb(
        0x1au, 0x1bu, 0x26u, 0.0f,
        0.0f, 0.40f, 1.0f, 1.0f,
        1.0f, 0.06f, 2.05f, 0.98f
    );
    CHECK(gui2_linux_gpu_render(g, &clear, 1u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    CHECK(bgra[mid_off + 3u] == 0u && bgra[3] == 0u);

    // Clearing bit 11 (e.g. theme reload to #RRGGBB or removing theme.toml) restores backing.
    k.preset_id = 2u | 0x400u | (2u << 14);
    sb_sh_apply_glass_knobs(&sh, &k);
    CHECK(gui2_linux_gpu_render(g, &half, 1u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    CHECK(bgra[mid_off + 3u] >= 247u && bgra[mid_off + 3u] <= 251u);

    // Headless shell always keeps panel_backing off, even when bit 11 is clear.
    sh.headless = true;
    k.preset_id = 1u;
    sb_sh_apply_glass_knobs(&sh, &k);
    CHECK(gui2_linux_gpu_render(g, &half, 1u, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, cap) == cap);
    CHECK(bgra[mid_off + 3u] >= 126u && bgra[mid_off + 3u] <= 130u);

    free(bgra);
    gui2_linux_gpu_destroy(g);
}

#include "atlas_wgpu_test_cases.h"

int main(void) {
    Gui2LinuxSurfaceDesc hd = { .kind = GUI2_LINUX_SURFACE_HEADLESS };
    Gui2LinuxGpu *g = gui2_linux_gpu_create(&hd, PANEL_W, PANEL_H, (float)SCALE, true);
    CHECK(g != NULL);
    uint8_t *bgra = (uint8_t *)calloc((size_t)PX_W * PX_H * 4u, 1u);
    CHECK(bgra != NULL);

    test_light_header_scroll_frost(g, bgra);
    test_footer_and_overlapping_popover_frost(g, bgra);
    // Verify lazy scroll/frost targets release cleanly while hidden and recreate on the next frame.
    gui2_linux_gpu_release_hidden(g);
    test_inset_header_scroll_frost(g, bgra);
    test_light_header_scroll_frost(g, bgra);

    free(bgra);
    gui2_linux_gpu_destroy(g);
    test_panel_backing_corners_1x();
    test_panel_backing_explicit_surface_alpha();
    test_atlas_partial_upload();
    printf("frost_linux_test: ok\n");
    return 0;
}