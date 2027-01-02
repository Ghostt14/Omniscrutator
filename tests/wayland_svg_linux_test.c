// Unit tests for Wayland fractional-scale math, layer-shell gating, self-contained Wayland
// protocol descriptors, and optional librsvg dlopen / nanosvg fallback (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/wayland_svg_linux_test.c \
//     libs/gui2/linux/icon_linux_render.c libs/gui2/linux/build/svg_linux.o \
//     $(pkg-config --cflags --libs cairo wayland-client xcb) -ldl -lpthread -lm \
//     -o .build/wayland_svg_linux_test && .build/wayland_svg_linux_test
#define _GNU_SOURCE
#include "gui2_linux.h"
#include "icon_linux_internal.h"
#include "icon_linux_rsvg.h"
#include "icon_linux_xpm.h"
#include "shell_linux_display_util.h"
#include "shell_linux_wayland_proto.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Stub so icon_linux_render.c links standalone without os_linux_apps.c.
bool gui2_linux_find_desktop_icon(const char *desktop_path, char *out, uint64_t out_sz) {
    (void)desktop_path; (void)out; (void)out_sz;
    return false;
}

static void test_layer_shell_gating(void) {
    assert(!sb_sh_wayland_use_layer_shell(false, true, NULL));
    assert(!sb_sh_wayland_use_layer_shell(false, true, "1"));
    assert(sb_sh_wayland_use_layer_shell(true, true, NULL));
    assert(sb_sh_wayland_use_layer_shell(true, true, ""));
    assert(!sb_sh_wayland_use_layer_shell(true, false, NULL));
    assert(!sb_sh_wayland_use_layer_shell(true, true, "0"));
    assert(!sb_sh_wayland_use_layer_shell(true, true, "false"));
    assert(!sb_sh_wayland_use_layer_shell(true, true, "no"));
    assert(sb_sh_wayland_use_layer_shell(true, false, "1"));
    assert(sb_sh_wayland_use_layer_shell(true, false, "true"));
    assert(sb_sh_wayland_use_layer_shell(true, false, "yes"));
}

static void test_fractional_scale_pick(void) {
    uint32_t bs = 99u;

    // With wp_viewporter: preferred_scale / 120.0, buffer_scale always 1.
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 120u, 1, 4u, &bs) - 1.0f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 150u, 2, 4u, &bs) - 1.25f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 180u, 2, 4u, &bs) - 1.5f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 210u, 2, 4u, &bs) - 1.75f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 240u, 2, 4u, &bs) - 2.0f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 60u, 1, 4u, &bs) - 1.0f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 960u, 2, 4u, &bs) - 4.0f) < 1e-5f && bs == 1u);

    // Before preferred_scale arrives (0), fall back to wl_output.scale while keeping buffer_scale 1.
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 0u, 2, 4u, &bs) - 2.0f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 0u, 0, 4u, &bs) - 1.0f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, true, 0u, 9, 4u, &bs) - 4.0f) < 1e-5f && bs == 1u);

    // SWITCHBLADE_SCALE wins over both preferred_scale and wl_output.scale.
    assert(fabsf(sb_sh_wayland_pick_scale("1.5", true, 150u, 2, 4u, &bs) - 1.5f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale("2", true, 150u, 1, 4u, &bs) - 2.0f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale("0.5", true, 180u, 2, 4u, &bs) - 1.0f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale("8", true, 180u, 2, 4u, &bs) - 4.0f) < 1e-5f && bs == 1u);
    // Invalid env string is ignored.
    assert(fabsf(sb_sh_wayland_pick_scale("abc", true, 180u, 1, 4u, &bs) - 1.5f) < 1e-5f && bs == 1u);

    // Without wp_viewporter: ignore fractional scale and use integer wl_output.scale + buffer_scale.
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, false, 180u, 2, 4u, &bs) - 2.0f) < 1e-5f && bs == 2u);
    assert(fabsf(sb_sh_wayland_pick_scale(NULL, false, 180u, 2, 2u, &bs) - 2.0f) < 1e-5f && bs == 1u);
    assert(fabsf(sb_sh_wayland_pick_scale("3", false, 180u, 1, 4u, &bs) - 3.0f) < 1e-5f && bs == 3u);
    assert(fabsf(sb_sh_wayland_pick_scale("1.75", false, 0u, 1, 4u, &bs) - 2.0f) < 1e-5f && bs == 2u);
}

static void test_fractional_surface_dims(void) {
    // Concrete 1.25x, 1.5x, 1.75x checks including compact panel height (56 pt).
    int32_t lw = 0, lh = 0;
    uint32_t pw = 0, ph = 0;
    sb_sh_wayland_surface_dims_ex(750u, 460u, 1.0f, 1.25f, 1u, true, &lw, &lh, &pw, &ph);
    assert(lw == 750 && lh == 460 && pw == 938u && ph == 575u);

    sb_sh_wayland_surface_dims_ex(750u, 56u, 1.0f, 1.5f, 1u, true, &lw, &lh, &pw, &ph);
    assert(lw == 750 && lh == 56 && pw == 1125u && ph == 84u);

    sb_sh_wayland_surface_dims_ex(750u, 56u, 1.25f, 1.875f, 1u, true, &lw, &lh, &pw, &ph);
    assert(lw == 938 && lh == 70 && pw == 1406u && ph == 105u);

    // Sweep scales x ui_scales x compact/full heights against sb_wgpu_configure_targets (bs == 1).
    const uint32_t frac120[] = { 120u, 150u, 180u, 210u, 240u, 360u };
    const float ui_scales[] = { 0.75f, 1.0f, 1.25f, 1.5f, 1.6f };
    const uint32_t heights[] = { 56u, 57u, 123u, 240u, 460u };
    for (size_t fi = 0; fi < sizeof(frac120) / sizeof(frac120[0]); fi++) {
        uint32_t bs = 0u;
        float base = sb_sh_wayland_pick_scale(NULL, true, frac120[fi], 1, 4u, &bs);
        assert(bs == 1u);
        for (size_t ui = 0; ui < sizeof(ui_scales) / sizeof(ui_scales[0]); ui++) {
            float sc = base * ui_scales[ui];
            for (size_t hi = 0; hi < sizeof(heights) / sizeof(heights[0]); hi++) {
                sb_sh_wayland_surface_dims_ex(750u, heights[hi], ui_scales[ui], sc, bs, true, &lw, &lh, &pw, &ph);
                assert(lw == (int32_t)fmaxf(1.0f, roundf(750.0f * ui_scales[ui])));
                assert(lh == (int32_t)fmaxf(1.0f, roundf((float)heights[hi] * ui_scales[ui])));
                assert(pw == (uint32_t)fmaxf(1.0f, roundf(750.0f * sc)));
                assert(ph == (uint32_t)fmaxf(1.0f, roundf((float)heights[hi] * sc)));
            }
        }
    }

    // Without viewport, delegates identically to sb_sh_wayland_surface_dims.
    int32_t lw2 = 0, lh2 = 0;
    uint32_t pw2 = 0, ph2 = 0;
    sb_sh_wayland_surface_dims(750u, 123u, 1.25f, 2.5f, 2u, &lw2, &lh2, &pw2, &ph2);
    sb_sh_wayland_surface_dims_ex(750u, 123u, 1.25f, 2.5f, 2u, false, &lw, &lh, &pw, &ph);
    assert(lw == lw2 && lh == lh2 && pw == pw2 && ph == ph2);
}

typedef struct {
    int32_t min_w, min_h, max_w, max_h;
} FakeXdgBounds;

static void check_xdg_bounds_invariant(const FakeXdgBounds *b) {
    assert(b->min_w >= 0 && b->min_h >= 0 && b->max_w >= 0 && b->max_h >= 0);
    assert(b->max_w == 0 || b->min_w <= b->max_w);
    assert(b->max_h == 0 || b->min_h <= b->max_h);
}

static SbWlBoundsOrder apply_fake_xdg_bounds(FakeXdgBounds *b, int32_t *prev_w, int32_t *prev_h, int32_t lw, int32_t lh) {
    SbWlBoundsOrder ord = sb_sh_xdg_bounds_order(*prev_w, *prev_h, lw, lh);
    if (ord == SB_WL_BOUNDS_MAX_FIRST) {
        b->max_w = lw; b->max_h = lh; check_xdg_bounds_invariant(b);
        b->min_w = lw; b->min_h = lh; check_xdg_bounds_invariant(b);
    } else {
        b->min_w = (ord == SB_WL_BOUNDS_RELAX_MIN) ? 0 : lw;
        b->min_h = (ord == SB_WL_BOUNDS_RELAX_MIN) ? 0 : lh;
        check_xdg_bounds_invariant(b);
        b->max_w = lw; b->max_h = lh; check_xdg_bounds_invariant(b);
        if (ord == SB_WL_BOUNDS_RELAX_MIN) {
            b->min_w = lw; b->min_h = lh; check_xdg_bounds_invariant(b);
        }
    }
    assert(b->min_w == lw && b->max_w == lw && b->min_h == lh && b->max_h == lh);
    *prev_w = lw;
    *prev_h = lh;
    return ord;
}

static void test_ui_scale_cycle_and_bounds(void) {
    // Cycle 90% -> 100% -> 115% -> 130% -> 90% (and back up/down) at 1.0, 1.25, 1.5, and 2.0.
    const uint64_t cycle_milli[] = { 900u, 1000u, 1150u, 1300u, 900u, 1300u, 1150u, 1000u, 900u };
    const struct { uint32_t frac120; int32_t out_scale; float want_vp_base; } outputs[] = {
        { 120u, 1, 1.0f  },
        { 150u, 2, 1.25f }, // Hyprland 1.25x advertises wl_output.scale = 2 and preferred_scale = 150
        { 180u, 2, 1.5f  },
        { 240u, 2, 2.0f  },
    };
    const uint32_t heights[] = { 460u, 56u };

    for (size_t oi = 0; oi < sizeof(outputs) / sizeof(outputs[0]); oi++) {
        for (int vp = 0; vp <= 1; vp++) {
            bool use_vp = (vp == 1);
            uint32_t bs = 0u;
            float base = sb_sh_wayland_pick_scale(NULL, use_vp, outputs[oi].frac120, outputs[oi].out_scale, 4u, &bs);
            if (use_vp) {
                assert(bs == 1u && fabsf(base - outputs[oi].want_vp_base) < 1e-5f);
            } else {
                assert(bs == (uint32_t)outputs[oi].out_scale && fabsf(base - (float)outputs[oi].out_scale) < 1e-5f);
            }

            for (size_t hi = 0; hi < sizeof(heights) / sizeof(heights[0]); hi++) {
                const uint32_t w_pt = 750u, h_pt = heights[hi];
                FakeXdgBounds bounds = { 0, 0, 0, 0 };
                int32_t prev_w = 0, prev_h = 0;
                int32_t init_lw = 0, init_lh = 0;
                uint32_t init_pw = 0, init_ph = 0;
                int32_t last_lw = 0, last_lh = 0;

                for (size_t ci = 0; ci < sizeof(cycle_milli) / sizeof(cycle_milli[0]); ci++) {
                    float ui = (float)cycle_milli[ci] / 1000.0f;
                    float sc = base * ui;
                    int32_t lw = 0, lh = 0;
                    uint32_t pw = 0, ph = 0;
                    sb_sh_wayland_surface_dims_ex(w_pt, h_pt, ui, sc, bs, use_vp, &lw, &lh, &pw, &ph);

                    assert(lw >= 16 && lh >= 16);
                    assert(pw > 0u && ph > 0u);
                    assert(pw % bs == 0u && ph % bs == 0u);

                    // Matches sb_wgpu_target_dims in wgpu_linux.c.
                    float log_sc = sc / (float)bs;
                    uint32_t want_pw = (uint32_t)fmaxf(1.0f, roundf((float)w_pt * log_sc)) * bs;
                    uint32_t want_ph = (uint32_t)fmaxf(1.0f, roundf((float)h_pt * log_sc)) * bs;
                    assert(pw == want_pw && ph == want_ph);

                    SbWlBoundsOrder ord = apply_fake_xdg_bounds(&bounds, &prev_w, &prev_h, lw, lh);
                    if (ci == 0) {
                        assert(ord == SB_WL_BOUNDS_MIN_FIRST);
                        init_lw = lw; init_lh = lh; init_pw = pw; init_ph = ph;
                    } else if (cycle_milli[ci] > cycle_milli[ci - 1]) {
                        assert(lw > last_lw && lh > last_lh);
                        assert(ord == SB_WL_BOUNDS_MAX_FIRST);
                    } else if (cycle_milli[ci] < cycle_milli[ci - 1]) {
                        assert(lw < last_lw && lh < last_lh);
                        assert(ord == SB_WL_BOUNDS_MIN_FIRST);
                    }
                    if (cycle_milli[ci] == 900u) {
                        assert(lw == init_lw && lh == init_lh && pw == init_pw && ph == init_ph);
                    }
                    last_lw = lw;
                    last_lh = lh;
                }
            }
        }
    }

    // Mixed grow/shrink transitions (e.g. wider + shorter, narrower + taller) and unchanged bounds.
    FakeXdgBounds b = { 0, 0, 0, 0 };
    int32_t pw = 0, ph = 0;
    assert(apply_fake_xdg_bounds(&b, &pw, &ph, 750, 460) == SB_WL_BOUNDS_MIN_FIRST);
    assert(apply_fake_xdg_bounds(&b, &pw, &ph, 750, 460) == SB_WL_BOUNDS_MIN_FIRST);
    assert(apply_fake_xdg_bounds(&b, &pw, &ph, 975, 73) == SB_WL_BOUNDS_RELAX_MIN);
    assert(apply_fake_xdg_bounds(&b, &pw, &ph, 675, 414) == SB_WL_BOUNDS_RELAX_MIN);
    // Compact-panel height-only shrink and grow.
    assert(apply_fake_xdg_bounds(&b, &pw, &ph, 675, 50) == SB_WL_BOUNDS_MIN_FIRST);
    assert(apply_fake_xdg_bounds(&b, &pw, &ph, 675, 414) == SB_WL_BOUNDS_MAX_FIRST);
}
static void check_msg(const struct wl_message *m, const char *name, const char *sig) {
    assert(strcmp(m->name, name) == 0);
    assert(strcmp(m->signature, sig) == 0);
    assert(m->types != NULL);
}

static void test_protocol_descriptors(void) {
    // wp_viewporter / wp_viewport
    assert(strcmp(sb_wp_viewporter_interface.name, "wp_viewporter") == 0);
    assert(sb_wp_viewporter_interface.version == 1);
    assert(sb_wp_viewporter_interface.method_count == 2 && sb_wp_viewporter_interface.event_count == 0);
    check_msg(&sb_wp_viewporter_interface.methods[SB_WP_VIEWPORTER_DESTROY], "destroy", "");
    check_msg(&sb_wp_viewporter_interface.methods[SB_WP_VIEWPORTER_GET_VIEWPORT], "get_viewport", "no");
    assert(sb_wp_viewporter_interface.methods[1].types[0] == &sb_wp_viewport_interface);
    assert(sb_wp_viewporter_interface.methods[1].types[1] == &wl_surface_interface);

    assert(strcmp(sb_wp_viewport_interface.name, "wp_viewport") == 0);
    assert(sb_wp_viewport_interface.version == 1);
    assert(sb_wp_viewport_interface.method_count == 3 && sb_wp_viewport_interface.event_count == 0);
    check_msg(&sb_wp_viewport_interface.methods[SB_WP_VIEWPORT_DESTROY], "destroy", "");
    check_msg(&sb_wp_viewport_interface.methods[SB_WP_VIEWPORT_SET_SOURCE], "set_source", "ffff");
    check_msg(&sb_wp_viewport_interface.methods[SB_WP_VIEWPORT_SET_DEST], "set_destination", "ii");

    // wp_fractional_scale_manager_v1 / wp_fractional_scale_v1
    assert(strcmp(sb_wp_fractional_scale_manager_v1_interface.name, "wp_fractional_scale_manager_v1") == 0);
    assert(sb_wp_fractional_scale_manager_v1_interface.version == 1);
    assert(sb_wp_fractional_scale_manager_v1_interface.method_count == 2);
    assert(sb_wp_fractional_scale_manager_v1_interface.event_count == 0);
    check_msg(&sb_wp_fractional_scale_manager_v1_interface.methods[SB_WP_FRAC_MGR_DESTROY], "destroy", "");
    check_msg(&sb_wp_fractional_scale_manager_v1_interface.methods[SB_WP_FRAC_MGR_GET_FRACTIONAL_SCALE],
              "get_fractional_scale", "no");
    assert(sb_wp_fractional_scale_manager_v1_interface.methods[1].types[0] == &sb_wp_fractional_scale_v1_interface);
    assert(sb_wp_fractional_scale_manager_v1_interface.methods[1].types[1] == &wl_surface_interface);

    assert(strcmp(sb_wp_fractional_scale_v1_interface.name, "wp_fractional_scale_v1") == 0);
    assert(sb_wp_fractional_scale_v1_interface.version == 1);
    assert(sb_wp_fractional_scale_v1_interface.method_count == 1);
    assert(sb_wp_fractional_scale_v1_interface.event_count == 1);
    check_msg(&sb_wp_fractional_scale_v1_interface.methods[SB_WP_FRAC_SCALE_DESTROY], "destroy", "");
    check_msg(&sb_wp_fractional_scale_v1_interface.events[0], "preferred_scale", "u");

    // zwlr_layer_shell_v1 / zwlr_layer_surface_v1
    assert(strcmp(sb_zwlr_layer_shell_v1_interface.name, "zwlr_layer_shell_v1") == 0);
    assert(sb_zwlr_layer_shell_v1_interface.version == 4);
    assert(sb_zwlr_layer_shell_v1_interface.method_count == 2);
    assert(sb_zwlr_layer_shell_v1_interface.event_count == 0);
    check_msg(&sb_zwlr_layer_shell_v1_interface.methods[SB_WLR_LAYER_SHELL_GET_LAYER_SURFACE],
              "get_layer_surface", "no?ous");
    assert(sb_zwlr_layer_shell_v1_interface.methods[0].types[0] == &sb_zwlr_layer_surface_v1_interface);
    assert(sb_zwlr_layer_shell_v1_interface.methods[0].types[1] == &wl_surface_interface);
    assert(sb_zwlr_layer_shell_v1_interface.methods[0].types[2] == &wl_output_interface);
    check_msg(&sb_zwlr_layer_shell_v1_interface.methods[SB_WLR_LAYER_SHELL_DESTROY], "destroy", "3");

    assert(strcmp(sb_zwlr_layer_surface_v1_interface.name, "zwlr_layer_surface_v1") == 0);
    assert(sb_zwlr_layer_surface_v1_interface.version == 4);
    assert(sb_zwlr_layer_surface_v1_interface.method_count == 9);
    assert(sb_zwlr_layer_surface_v1_interface.event_count == 2);
    check_msg(&sb_zwlr_layer_surface_v1_interface.methods[SB_WLR_LAYER_SURFACE_SET_SIZE], "set_size", "uu");
    check_msg(&sb_zwlr_layer_surface_v1_interface.methods[SB_WLR_LAYER_SURFACE_SET_ANCHOR], "set_anchor", "u");
    check_msg(&sb_zwlr_layer_surface_v1_interface.methods[SB_WLR_LAYER_SURFACE_SET_EXCL_ZONE], "set_exclusive_zone", "i");
    check_msg(&sb_zwlr_layer_surface_v1_interface.methods[SB_WLR_LAYER_SURFACE_SET_MARGIN], "set_margin", "iiii");
    check_msg(&sb_zwlr_layer_surface_v1_interface.methods[SB_WLR_LAYER_SURFACE_SET_KBD_INTERACT],
              "set_keyboard_interactivity", "u");
    check_msg(&sb_zwlr_layer_surface_v1_interface.methods[SB_WLR_LAYER_SURFACE_GET_POPUP], "get_popup", "o");
    check_msg(&sb_zwlr_layer_surface_v1_interface.methods[SB_WLR_LAYER_SURFACE_ACK_CONFIGURE], "ack_configure", "u");
    check_msg(&sb_zwlr_layer_surface_v1_interface.methods[SB_WLR_LAYER_SURFACE_DESTROY], "destroy", "");
    check_msg(&sb_zwlr_layer_surface_v1_interface.methods[SB_WLR_LAYER_SURFACE_SET_LAYER], "set_layer", "2u");
    check_msg(&sb_zwlr_layer_surface_v1_interface.events[0], "configure", "uuu");
    check_msg(&sb_zwlr_layer_surface_v1_interface.events[1], "closed", "");

    assert(SB_WLR_LAYER_TOP == 2 && SB_WLR_LAYER_OVERLAY == 3);
    assert((SB_WLR_ANCHOR_TOP | SB_WLR_ANCHOR_BOTTOM | SB_WLR_ANCHOR_LEFT | SB_WLR_ANCHOR_RIGHT) == 15);
    assert(SB_WLR_KBD_NONE == 0 && SB_WLR_KBD_EXCLUSIVE == 1 && SB_WLR_KBD_ON_DEMAND == 2);
}

static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    size_t n = strlen(text);
    assert(fwrite(text, 1, n, f) == n);
    fclose(f);
}

static uint32_t sample_argb(cairo_surface_t *surf, int x, int y) {
    cairo_surface_flush(surf);
    const uint8_t *data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    uint32_t px = 0;
    memcpy(&px, data + (size_t)y * (size_t)stride + (size_t)x * 4u, 4u);
    return px;
}

static void test_svg_rsvg_and_fallback(void) {
    assert(sb_icon_rsvg_enabled(NULL));
    assert(sb_icon_rsvg_enabled(""));
    assert(sb_icon_rsvg_enabled("1"));
    assert(!sb_icon_rsvg_enabled("0"));
    assert(!sb_icon_rsvg_enabled("false"));
    assert(!sb_icon_rsvg_enabled("no"));

    char dir[] = "/tmp/sb-svg-test-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char simple_svg[256], use_svg[256], bad_svg[256], missing_svg[256];
    snprintf(simple_svg, sizeof(simple_svg), "%s/simple.svg", dir);
    snprintf(use_svg, sizeof(use_svg), "%s/use.svg", dir);
    snprintf(bad_svg, sizeof(bad_svg), "%s/bad.svg", dir);
    snprintf(missing_svg, sizeof(missing_svg), "%s/missing.svg", dir);

    write_file(simple_svg,
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"32\" viewBox=\"0 0 32 32\">"
        "<rect x=\"0\" y=\"0\" width=\"32\" height=\"32\" fill=\"#ff0000\"/></svg>\n");
    write_file(use_svg,
        "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" "
        "width=\"32\" height=\"32\" viewBox=\"0 0 32 32\">"
        "<defs><rect id=\"box\" x=\"0\" y=\"0\" width=\"32\" height=\"32\" fill=\"#0000ff\"/></defs>"
        "<use href=\"#box\" xlink:href=\"#box\"/></svg>\n");
    write_file(bad_svg, "<svg><not-valid-xml");

    // 1. Missing library fails cleanly without touching the target Cairo surface.
    SbRsvgApi missing_api;
    assert(!sb_icon_rsvg_load(&missing_api, "libnonexistent-rsvg-999.so"));
    assert(!missing_api.ready);
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 32, 32);
    cairo_t *cr = cairo_create(surf);
    assert(!sb_icon_try_draw_svg_rsvg_api(&missing_api, cr, simple_svg, 32u, 32u));
    assert(sample_argb(surf, 16, 16) == 0u);

    // 2. nanosvg fallback rasterizes simple.svg to opaque red.
    uint8_t rgba[32 * 32 * 4];
    assert(gui2_linux_rasterize_svg_rgba(simple_svg, 32u, 32u, rgba));
    const uint8_t *mid = rgba + (16 * 32 + 16) * 4;
    assert(mid[0] > 240u && mid[1] < 15u && mid[2] < 15u && mid[3] > 240u);

    // 3. When librsvg-2.so.2 is installed, it renders <defs>/<use> SVGs and rejects invalid input cleanly.
    SbRsvgApi real_api;
    bool has_rsvg = sb_icon_rsvg_load(&real_api, "librsvg-2.so.2");
    if (has_rsvg) {
        assert(!sb_icon_try_draw_svg_rsvg_api(&real_api, cr, bad_svg, 32u, 32u));
        assert(!sb_icon_try_draw_svg_rsvg_api(&real_api, cr, missing_svg, 32u, 32u));
        assert(!sb_icon_try_draw_svg_rsvg_api(&real_api, cr, use_svg, 0u, 32u));
        assert(!sb_icon_try_draw_svg_rsvg_api(&real_api, cr, use_svg, SB_RSVG_MAX_DIM + 1u, 32u));
        assert(sample_argb(surf, 16, 16) == 0u);

        assert(sb_icon_try_draw_svg_rsvg_api(&real_api, cr, use_svg, 32u, 32u));
        uint32_t px = sample_argb(surf, 16, 16);
        uint32_t a = (px >> 24) & 0xFFu, r = (px >> 16) & 0xFFu, g = (px >> 8) & 0xFFu, b = px & 0xFFu;
        assert(a > 240u && r < 15u && g < 15u && b > 240u);
    }

    // 4. End-to-end sb_icon_try_draw_svg_or_png renders simple.svg (via librsvg or nanosvg)
    //    and use.svg when librsvg is enabled and installed.
    cairo_surface_t *s2 = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 32, 32);
    cairo_t *cr2 = cairo_create(s2);
    assert(sb_icon_try_draw_svg_or_png(cr2, simple_svg, 32u, 32u));
    uint32_t px2 = sample_argb(s2, 16, 16);
    assert(((px2 >> 24) & 0xFFu) > 240u && ((px2 >> 16) & 0xFFu) > 240u && (px2 & 0xFFu) < 15u);
    cairo_destroy(cr2);
    cairo_surface_destroy(s2);

    if (has_rsvg && sb_icon_rsvg_enabled(getenv("SWITCHBLADE_LIBRSVG"))) {
        cairo_surface_t *s3 = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 32, 32);
        cairo_t *cr3 = cairo_create(s3);
        assert(sb_icon_try_draw_svg_or_png(cr3, use_svg, 32u, 32u));
        uint32_t px3 = sample_argb(s3, 16, 16);
        assert(((px3 >> 24) & 0xFFu) > 240u && (px3 & 0xFFu) > 240u && ((px3 >> 16) & 0xFFu) < 15u);
        cairo_destroy(cr3);
        cairo_surface_destroy(s3);
    }

    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    unlink(simple_svg);
    unlink(use_svg);
    unlink(bad_svg);
    rmdir(dir);
    printf("wayland_svg_linux_test: svg ok (librsvg=%s, enabled=%s)\n",
           has_rsvg ? "present" : "absent",
           sb_icon_rsvg_enabled(getenv("SWITCHBLADE_LIBRSVG")) ? "yes" : "no");
}

static void test_focus_blur_debounce(void) {
    const uint64_t ms = 1000000uLL;
    const uint64_t shown = 1000uLL * ms;
    SbFocusBlur fb;
    sb_sh_focus_reset(&fb);

    // 1. Show (e.g. configure without ACTIVATED): stray leave before enter never blurs.
    sb_sh_focus_on_leave(&fb, shown + 800uLL * ms, true, true, shown);
    assert(!fb.blur_pending);
    assert(!sb_sh_focus_take_blur(&fb, shown + 2000uLL * ms, true, true));

    // 2. First wl-paste during post-summon refresh (inside 250 ms grace window) is ignored.
    sb_sh_focus_on_enter(&fb);
    assert(fb.has_focus);
    sb_sh_focus_on_leave(&fb, shown + 100uLL * ms, true, true, shown);
    assert(!fb.has_focus && !fb.blur_pending);
    assert(!sb_sh_focus_take_blur(&fb, shown + 500uLL * ms, true, true));
    // Clock edge case: now_ns <= shown_at_ns does not underflow.
    sb_sh_focus_on_enter(&fb);
    sb_sh_focus_on_leave(&fb, shown, true, true, shown);
    assert(!fb.blur_pending);
    sb_sh_focus_on_enter(&fb);
    sb_sh_focus_on_leave(&fb, shown - 10uLL * ms, true, true, shown);
    assert(!fb.blur_pending);
    // Exact grace boundary (250 ms) is still inside grace.
    sb_sh_focus_on_enter(&fb);
    sb_sh_focus_on_leave(&fb, shown + SB_BLUR_SHOW_GRACE_NS, true, true, shown);
    assert(!fb.blur_pending);

    // 3. Same-batch leave->enter at ~800 ms (750 ms visible clipboard poll spawning wl-paste
    //    on GNOME/Mutter, including triple inspect/read/TOCTOU-inspect calls) cancels blur.
    sb_sh_focus_on_enter(&fb);
    for (int i = 0; i < 3; i++) {
        sb_sh_focus_on_leave(&fb, shown + 800uLL * ms, true, true, shown);
        assert(fb.blur_pending);
        sb_sh_focus_on_enter(&fb);
        assert(!fb.blur_pending && fb.has_focus);
    }
    assert(!sb_sh_focus_take_blur(&fb, shown + 800uLL * ms, true, true));
    assert(!sb_sh_focus_take_blur(&fb, shown + 1200uLL * ms, true, true));

    // 4. Next-frame enter within debounce window cancels blur and clamp_wait_ms bounds poll.
    sb_sh_focus_on_leave(&fb, shown + 800uLL * ms, true, true, shown);
    assert(sb_sh_focus_clamp_wait_ms(&fb, shown + 800uLL * ms, 750) == 150);
    assert(sb_sh_focus_clamp_wait_ms(&fb, shown + 800uLL * ms, 8) == 8);
    assert(!sb_sh_focus_take_blur(&fb, shown + 830uLL * ms, true, true));
    sb_sh_focus_on_enter(&fb);
    assert(sb_sh_focus_clamp_wait_ms(&fb, shown + 830uLL * ms, 750) == 750);
    assert(!sb_sh_focus_take_blur(&fb, shown + 1000uLL * ms, true, true));

    // 5. Main-thread stall past deadline: enter drained before take_blur still cancels blur.
    sb_sh_focus_on_leave(&fb, shown + 800uLL * ms, true, true, shown);
    sb_sh_focus_on_enter(&fb);
    assert(!sb_sh_focus_take_blur(&fb, shown + 1050uLL * ms, true, true));

    // 6. Real focus loss fires once at the debounce deadline.
    sb_sh_focus_on_leave(&fb, shown + 800uLL * ms, true, true, shown);
    assert(!sb_sh_focus_take_blur(&fb, shown + 949uLL * ms, true, true));
    assert(sb_sh_focus_clamp_wait_ms(&fb, shown + 949uLL * ms, 750) == 1);
    assert(sb_sh_focus_clamp_wait_ms(&fb, shown + 960uLL * ms, 750) == 1);
    assert(sb_sh_focus_take_blur(&fb, shown + 950uLL * ms, true, true));
    assert(!sb_sh_focus_take_blur(&fb, shown + 951uLL * ms, true, true));

    // 7. Pending blur clears on hide, non-daemon mode, and reset (re-show).
    sb_sh_focus_on_enter(&fb);
    sb_sh_focus_on_leave(&fb, shown + 800uLL * ms, false, true, shown);
    assert(!fb.blur_pending);
    sb_sh_focus_on_enter(&fb);
    sb_sh_focus_on_leave(&fb, shown + 800uLL * ms, true, true, shown);
    assert(!sb_sh_focus_take_blur(&fb, shown + 1000uLL * ms, true, false));
    assert(!fb.blur_pending);
    sb_sh_focus_on_enter(&fb);
    sb_sh_focus_on_leave(&fb, shown + 800uLL * ms, true, true, shown);
    sb_sh_focus_reset(&fb);
    assert(!fb.has_focus && !fb.blur_pending);
    assert(!sb_sh_focus_take_blur(&fb, shown + 1000uLL * ms, true, true));
}

static void test_xpm_render_and_bounds(void) {
    char dir[] = "/tmp/sb-xpm-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char p[512];

    // 1. Valid 1-cpp XPM covering None, 3/6/9/12-digit hex, named X11 colors,
    //    grey->gray folding, grayNN, and s/m/g/c priority.
    snprintf(p, sizeof(p), "%s/ok1.xpm", dir);
    write_file(p,
        "/* XPM */\n"
        "/* comment before decl */\n"
        "static const char *const ok1_xpm[] = {\n"
        "\"4 2 8 1\",\n"
        "\"  c None\",\n"
        "\"a c #f0a\",\n"
        "\"b s fg m black c #123456\",\n"
        "\"c c #12f34f56f\",\n"
        "\"d c #ab00cd00ef00\",\n"
        "\"e c Dark Slate Grey m black\",\n"
        "\"f c gray50\",\n"
        "\"g c no_such_color_xyz m white\",\n"
        "\" abc\",\n"
        "\"defg\"\n"
        "};\n");
    cairo_surface_t *s1 = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 4, 2);
    cairo_t *cr1 = cairo_create(s1);
    assert(sb_icon_try_draw_svg_or_png(cr1, p, 4u, 2u));
    assert(sample_argb(s1, 0, 0) == 0x00000000u);
    assert(sample_argb(s1, 1, 0) == 0xFFFF00AAu);
    assert(sample_argb(s1, 2, 0) == 0xFF123456u);
    assert(sample_argb(s1, 3, 0) == 0xFF123456u);
    assert(sample_argb(s1, 0, 1) == 0xFFABCDEFu);
    assert(sample_argb(s1, 1, 1) == 0xFF2F4F4Fu);
    assert(sample_argb(s1, 2, 1) == 0xFF808080u);
    assert(sample_argb(s1, 3, 1) == 0xFFFFFFFFu);
    cairo_destroy(cr1);
    cairo_surface_destroy(s1);
    unlink(p);

    // 2. Valid 2-cpp XPM with space/escaped keys, // comment, hotspot + XPMEXT, and scaling.
    snprintf(p, sizeof(p), "%s/ok2.xpm", dir);
    write_file(p,
        "/* XPM */\n"
        "static char *ok2[] = {\n"
        "// header with hotspot and extension marker\n"
        "\"2 2 3 2 0 0 XPMEXT\",\n"
        "\"  \tc None\",\n"
        "\"\\\"a\tc #FF0000\",\n"
        "\"\\\\b\tc #0000FF\",\n"
        "\"\\\"a\\\"a\",\n"
        "\"\\\\b  \",\n"
        "\"XPMENDEXT\"\n"
        "};\n");
    cairo_surface_t *s2 = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 2, 2);
    cairo_t *cr2 = cairo_create(s2);
    assert(sb_icon_try_draw_svg_or_png(cr2, p, 2u, 2u));
    assert(sample_argb(s2, 0, 0) == 0xFFFF0000u);
    assert(sample_argb(s2, 1, 0) == 0xFFFF0000u);
    assert(sample_argb(s2, 0, 1) == 0xFF0000FFu);
    assert(sample_argb(s2, 1, 1) == 0x00000000u);
    cairo_destroy(cr2);
    cairo_surface_destroy(s2);

    cairo_surface_t *s3 = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
    cairo_t *cr3 = cairo_create(s3);
    assert(sb_icon_try_draw_svg_or_png(cr3, p, 16u, 16u));
    assert(((sample_argb(s3, 4, 2) >> 16) & 0xFFu) > 200u);
    assert(!sb_icon_try_draw_svg_or_png(cr3, p, 0u, 16u));
    cairo_destroy(cr3);
    cairo_surface_destroy(s3);
    unlink(p);

    // 3. Malformed, overflowing, and adversarial XPM inputs fail cleanly without drawing.
    static const char *const bad_cases[] = {
        "not an xpm file at all",
        "/* XPM */ static char *x[] = { \"2000 2000 1 1\", \". c #000\" };",
        "/* XPM */ static char *x[] = { \"4294967295 1 1 1\", \". c #000\" };",
        "/* XPM */ static char *x[] = { \"99999999999999999999 1 1 1\", \". c #000\" };",
        "/* XPM */ static char *x[] = { \"0 2 1 1\", \". c #000\" };",
        "/* XPM */ static char *x[] = { \"2 0 1 1\", \". c #000\" };",
        "/* XPM */ static char *x[] = { \"2 2 0 1\", \"..\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 0\", \". c #000\" };",
        "/* XPM */ static char *x[] = { \"-2 2 1 1\", \". c #000\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 9\", \". c #000\" };",
        "/* XPM */ static char *x[] = { \"2 2 20000 1\", \". c #000\" };",
        "/* XPM */ static char *x[] = { \"1024 1024 1 1\", \". c #000\", \".\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1 bogus\", \". c #000\", \"..\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c #000\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c #000\", \".\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c #000\", \"...\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c #000\", \".?\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c #12345\", \"..\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c #GGGGGG\", \"..\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c gray101\", \"..\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c unknowncolor\", \"..\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c\", \"..\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \".c #000\", \"..\", \"..\" };",
        "/* XPM */ static char *x[] = { \"2 2 1 1\", \". c #000, \"..\" };",
        "/* XPM */ static char *x[] = { /* unterminated \"1 1 1 1\" };",
        "/* XPM */ static char *x[] = { \"1 1 1 1\", \"\\x c #000\", \"x\" };",
    };
    cairo_surface_t *sb = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 4, 4);
    cairo_t *crb = cairo_create(sb);
    snprintf(p, sizeof(p), "%s/bad.xpm", dir);
    for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
        write_file(p, bad_cases[i]);
        assert(!sb_icon_try_draw_svg_or_png(crb, p, 4u, 4u));
        assert(sample_argb(sb, 0, 0) == 0u);
    }

    // Embedded NUL byte is rejected.
    static const char nul_xpm[] = "/* XPM */ static char *x[] = { \"1 1 1 1\", \". c #000\", \".\"\0 };";
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(write(fd, nul_xpm, sizeof(nul_xpm)) == (ssize_t)sizeof(nul_xpm));
    assert(close(fd) == 0);
    assert(!sb_icon_try_draw_svg_or_png(crb, p, 4u, 4u));

    // Oversized file (> SB_XPM_MAX_FILE_BYTES, sparse) is rejected.
    fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)(SB_XPM_MAX_FILE_BYTES + 1)) == 0);
    assert(close(fd) == 0);
    assert(!sb_icon_try_draw_svg_or_png(crb, p, 4u, 4u));
    unlink(p);

    // Directory and FIFO (non-regular files) are rejected without blocking.
    snprintf(p, sizeof(p), "%s/dir.xpm", dir);
    assert(mkdir(p, 0700) == 0);
    assert(!sb_icon_try_draw_svg_or_png(crb, p, 4u, 4u));
    rmdir(p);

    snprintf(p, sizeof(p), "%s/fifo.xpm", dir);
    assert(mkfifo(p, 0600) == 0);
    assert(!sb_icon_try_draw_svg_or_png(crb, p, 4u, 4u));
    unlink(p);

    assert(sample_argb(sb, 0, 0) == 0u);
    cairo_destroy(crb);
    cairo_surface_destroy(sb);
    rmdir(dir);
}
static void write_solid_png(const char *path, int w, int h, double r, double g, double b) {
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    assert(s && cairo_surface_status(s) == CAIRO_STATUS_SUCCESS);
    cairo_t *cr = cairo_create(s);
    cairo_set_source_rgba(cr, r, g, b, 1.0);
    cairo_paint(cr);
    cairo_destroy(cr);
    assert(cairo_surface_write_to_png(s, path) == CAIRO_STATUS_SUCCESS);
    cairo_surface_destroy(s);
}

// #1930: Non-square PNG and XPM icons preserve aspect ratio and center inside the target box.
static void test_png_xpm_aspect_ratio(void) {
    char dir[] = "/tmp/sb-icon-ar-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char p[512];

    // 1. Wide 2:1 PNG (128x64 -> 48x24 centered at y=12..36).
    snprintf(p, sizeof(p), "%s/wide.png", dir);
    write_solid_png(p, 128, 64, 1.0, 0.0, 0.0);
    cairo_surface_t *sw = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 48, 48);
    cairo_t *crw = cairo_create(sw);
    assert(sb_icon_try_draw_svg_or_png(crw, p, 48u, 48u));
    assert(sample_argb(sw, 24, 0) == 0u && sample_argb(sw, 24, 10) == 0u);
    assert(sample_argb(sw, 24, 37) == 0u && sample_argb(sw, 24, 47) == 0u);
    assert(sample_argb(sw, 24, 15) == 0xFFFF0000u && sample_argb(sw, 24, 24) == 0xFFFF0000u);
    assert(sample_argb(sw, 24, 32) == 0xFFFF0000u);
    assert(sample_argb(sw, 4, 24) == 0xFFFF0000u && sample_argb(sw, 43, 24) == 0xFFFF0000u);
    cairo_destroy(crw);
    cairo_surface_destroy(sw);
    unlink(p);

    // 2. Tall 1:2 PNG (64x128 -> 24x48 centered at x=12..36).
    snprintf(p, sizeof(p), "%s/tall.png", dir);
    write_solid_png(p, 64, 128, 0.0, 1.0, 0.0);
    cairo_surface_t *st = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 48, 48);
    cairo_t *crt = cairo_create(st);
    assert(sb_icon_try_draw_svg_or_png(crt, p, 48u, 48u));
    assert(sample_argb(st, 0, 24) == 0u && sample_argb(st, 10, 24) == 0u);
    assert(sample_argb(st, 37, 24) == 0u && sample_argb(st, 47, 24) == 0u);
    assert(sample_argb(st, 15, 24) == 0xFF00FF00u && sample_argb(st, 24, 24) == 0xFF00FF00u);
    assert(sample_argb(st, 32, 24) == 0xFF00FF00u);
    assert(sample_argb(st, 24, 4) == 0xFF00FF00u && sample_argb(st, 24, 43) == 0xFF00FF00u);
    cairo_destroy(crt);
    cairo_surface_destroy(st);
    unlink(p);

    // 3. Square PNG (48x48 -> 48x48) still fills the entire square.
    snprintf(p, sizeof(p), "%s/sq.png", dir);
    write_solid_png(p, 48, 48, 0.0, 0.0, 1.0);
    cairo_surface_t *ss = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 48, 48);
    cairo_t *crs = cairo_create(ss);
    assert(sb_icon_try_draw_svg_or_png(crs, p, 48u, 48u));
    assert(sample_argb(ss, 0, 0) == 0xFF0000FFu && sample_argb(ss, 47, 0) == 0xFF0000FFu);
    assert(sample_argb(ss, 0, 47) == 0xFF0000FFu && sample_argb(ss, 47, 47) == 0xFF0000FFu);
    assert(sample_argb(ss, 24, 24) == 0xFF0000FFu);
    cairo_destroy(crs);
    cairo_surface_destroy(ss);
    unlink(p);

    // 4. Wide 2:1 XPM (16x8 -> 48x24 centered at y=12..36).
    snprintf(p, sizeof(p), "%s/wide.xpm", dir);
    write_file(p,
        "/* XPM */\n"
        "static char *w[] = {\n"
        "\"16 8 1 1\",\n"
        "\"r c #FF0000\",\n"
        "\"rrrrrrrrrrrrrrrr\",\n\"rrrrrrrrrrrrrrrr\",\n"
        "\"rrrrrrrrrrrrrrrr\",\n\"rrrrrrrrrrrrrrrr\",\n"
        "\"rrrrrrrrrrrrrrrr\",\n\"rrrrrrrrrrrrrrrr\",\n"
        "\"rrrrrrrrrrrrrrrr\",\n\"rrrrrrrrrrrrrrrr\"\n"
        "};\n");
    cairo_surface_t *sx = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 48, 48);
    cairo_t *crx = cairo_create(sx);
    assert(sb_icon_try_draw_svg_or_png(crx, p, 48u, 48u));
    assert(sample_argb(sx, 24, 0) == 0u && sample_argb(sx, 24, 8) == 0u);
    assert(sample_argb(sx, 24, 39) == 0u && sample_argb(sx, 24, 47) == 0u);
    assert(sample_argb(sx, 24, 16) == 0xFFFF0000u && sample_argb(sx, 24, 24) == 0xFFFF0000u);
    assert(sample_argb(sx, 24, 31) == 0xFFFF0000u);
    assert(sample_argb(sx, 8, 24) == 0xFFFF0000u && sample_argb(sx, 39, 24) == 0xFFFF0000u);
    cairo_destroy(crx);
    cairo_surface_destroy(sx);
    unlink(p);

    rmdir(dir);
}

int main(void) {
    test_focus_blur_debounce();
    test_layer_shell_gating();
    test_fractional_scale_pick();
    test_fractional_surface_dims();
    test_ui_scale_cycle_and_bounds();
    test_protocol_descriptors();
    test_svg_rsvg_and_fallback();
    test_xpm_render_and_bounds();
    test_png_xpm_aspect_ratio();
    printf("wayland_svg_linux_test: ok\n");
    return 0;
}
