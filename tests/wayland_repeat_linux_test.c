// Standalone end-to-end tests for Wayland client-side key repeat in shell_linux_display.c
// (no compositor required; drives kbd_l and sb_sh_display_pump with a simulated clock):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac -Ilibs/ui/.build/linux \
//     tests/wayland_repeat_linux_test.c libs/gui2/linux/shell_linux_xkb.c \
//     libs/ui/.build/linux/xdg-shell.o \
//     $(pkg-config --cflags --libs xkbcommon xcb wayland-client) -lm \
//     -o .build/wayland_repeat_linux_test && .build/wayland_repeat_linux_test
#define _GNU_SOURCE
#include <assert.h>
#include <linux/input-event-codes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static uint64_t g_now_ns = 0uLL;

// Override glibc clock_gettime so sb_sh_mono_ns() reads the simulated clock.
int clock_gettime(clockid_t clk_id, struct timespec *tp) {
    (void)clk_id;
    tp->tv_sec = (time_t)(g_now_ns / 1000000000uLL);
    tp->tv_nsec = (long)(g_now_ns % 1000000000uLL);
    return 0;
}

#include "shell_linux_display.c"

// Minimal shell, GPU, and monitor stubs required by shell_linux_display.c.
struct Gui2LinuxGpu { int dummy; };
static struct Gui2LinuxGpu g_fake_gpu;
Gui2LinuxGpu *gui2_linux_gpu_create(const Gui2LinuxSurfaceDesc *sd, uint32_t w, uint32_t h, float sc, bool light) {
    (void)sd; (void)w; (void)h; (void)sc; (void)light;
    return &g_fake_gpu;
}
bool gui2_linux_gpu_rebind_surface(Gui2LinuxGpu *g, const Gui2LinuxSurfaceDesc *sd, uint32_t w, uint32_t h, float sc) {
    (void)g; (void)sd; (void)w; (void)h; (void)sc;
    return true;
}
void gui2_linux_gpu_release_hidden(Gui2LinuxGpu *g) { (void)g; }
void gui2_linux_gpu_resize(Gui2LinuxGpu *g, uint32_t w, uint32_t h, float sc) {
    (void)g; (void)w; (void)h; (void)sc;
}
uint32_t os_lin_x11_monitors(xcb_connection_t *c, xcb_window_t root, OsLinMonitor *out, uint32_t cap) {
    (void)c; (void)root; (void)out; (void)cap;
    return 0u;
}
uint8_t os_lin_x11_randr_select_screen_change(xcb_connection_t *c, xcb_window_t root) {
    (void)c; (void)root;
    return 0u;
}
void os_lin_x11_pick_panel_pos(const OsLinMonitor *mons, uint32_t nmon, int32_t rw, int32_t rh,
                               bool has_ptr, int32_t px, int32_t py, bool has_act, int32_t ax, int32_t ay,
                               uint16_t pw, uint16_t ph, int16_t *ox, int16_t *oy) {
    (void)mons; (void)nmon; (void)rw; (void)rh; (void)has_ptr; (void)px; (void)py;
    (void)has_act; (void)ax; (void)ay; (void)pw; (void)ph;
    if (ox) *ox = 0;
    if (oy) *oy = 0;
}

static HostEvent g_evs[64];
static size_t    g_nev = 0u;

void sb_sh_push_ev(LinuxShell *s, HostEvent ev) {
    (void)s;
    if (ev.kind != GUI2_EV_KEY && ev.kind != GUI2_EV_TEXT) return;
    assert(g_nev < sizeof(g_evs) / sizeof(g_evs[0]));
    g_evs[g_nev++] = ev;
}

static LinuxShell *g_pending_shell = NULL;
static bool        g_pending_disable_repeat = false;
static bool        g_pending_release_bs = false;

int wl_display_dispatch_pending(struct wl_display *dpy) {
    (void)dpy;
    if (g_pending_shell && g_pending_disable_repeat) {
        g_pending_disable_repeat = false;
        kbd_l.repeat_info(g_pending_shell, NULL, 0, 400);
    }
    if (g_pending_shell && g_pending_release_bs) {
        g_pending_release_bs = false;
        kbd_l.key(g_pending_shell, NULL, 99u, 0u, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_RELEASED);
    }
    return 0;
}

int wl_display_flush(struct wl_display *dpy) {
    (void)dpy;
    return 0;
}

static void init_wl_shell(LinuxShell *s) {
    static int fake_dpy_tag = 0;
    static int fake_surf_tag = 0;
    memset(s, 0, sizeof(*s));
    s->kind = GUI2_LINUX_SURFACE_WAYLAND;
    s->visible = true;
    s->wl_dpy = (struct wl_display *)&fake_dpy_tag;
    s->wl_surf = (struct wl_surface *)&fake_surf_tag;
    sb_sh_wl_repeat_init(&s->wl_rep);
    s->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    assert(s->xkb_ctx);
    struct xkb_rule_names rn = { .rules = "evdev", .model = "pc105", .layout = "us" };
    s->xkb_map = xkb_keymap_new_from_names(s->xkb_ctx, &rn, XKB_KEYMAP_COMPILE_NO_FLAGS);
    assert(s->xkb_map);
    s->xkb_st = xkb_state_new(s->xkb_map);
    assert(s->xkb_st);
    assert(xkb_keymap_key_repeats(s->xkb_map, KEY_BACKSPACE + 8u));
    g_pending_shell = s;
    g_pending_disable_repeat = false;
    g_pending_release_bs = false;
    g_nev = 0u;
    g_now_ns = 0uLL;
}

static void test_ctrl_backspace_repeat_sets_mod_repeat(void) {
    const uint64_t ms = 1000000uLL;
    LinuxShell s;
    init_wl_shell(&s);

    xkb_mod_index_t ctrl_idx = xkb_keymap_mod_get_index(s.xkb_map, XKB_MOD_NAME_CTRL);
    assert(ctrl_idx != XKB_MOD_INVALID);
    kbd_l.modifiers(&s, NULL, 1u, 1u << ctrl_idx, 0u, 0u, 0u);
    kbd_l.repeat_info(&s, NULL, 25, 400);

    // Initial press at 0 ms carries UI_MOD_CMD without UI_MOD_REPEAT.
    g_now_ns = 0uLL;
    kbd_l.key(&s, NULL, 2u, 0u, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_PRESSED);
    assert(g_nev == 1u);
    assert(g_evs[0].kind == GUI2_EV_KEY && g_evs[0].a == 127 && g_evs[0].mods == UI_MOD_CMD);

    // Timer repeats at 400, 440, 480 ms carry UI_MOD_CMD | UI_MOD_REPEAT.
    g_now_ns = 399uLL * ms;
    sb_sh_display_pump(&s);
    assert(g_nev == 1u);

    g_now_ns = 400uLL * ms;
    sb_sh_display_pump(&s);
    g_now_ns = 440uLL * ms;
    sb_sh_display_pump(&s);
    g_now_ns = 480uLL * ms;
    sb_sh_display_pump(&s);
    assert(g_nev == 4u);
    for (size_t i = 1u; i < 4u; i++) {
        assert(g_evs[i].kind == GUI2_EV_KEY);
        assert(g_evs[i].a == 127);
        assert(g_evs[i].mods == (UI_MOD_CMD | UI_MOD_REPEAT));
    }

    // Release stops repeat; a fresh press omits UI_MOD_REPEAT again.
    kbd_l.key(&s, NULL, 3u, 490u, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_RELEASED);
    g_now_ns = 600uLL * ms;
    sb_sh_display_pump(&s);
    assert(g_nev == 4u);

    kbd_l.key(&s, NULL, 4u, 600u, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_PRESSED);
    assert(g_nev == 5u && g_evs[4].mods == UI_MOD_CMD);
    sb_sh_xkb_cleanup(&s);
}

static void test_repeat_info_zero_stops_held_key(void) {
    const uint64_t ms = 1000000uLL;
    LinuxShell s;
    init_wl_shell(&s);

    kbd_l.repeat_info(&s, NULL, 25, 400);
    g_now_ns = 0uLL;
    kbd_l.key(&s, NULL, 1u, 0u, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_PRESSED);
    g_now_ns = 400uLL * ms;
    sb_sh_display_pump(&s);
    assert(g_nev == 2u);
    assert(g_evs[0].mods == 0u && g_evs[1].mods == UI_MOD_REPEAT);

    // Compositor disables repeat while key 14 stays held: no repeats at 440 or 480 ms.
    kbd_l.repeat_info(&s, NULL, 0, 400);
    assert(!s.wl_rep.active && s.wl_rep.rate_hz == 0);
    g_now_ns = 440uLL * ms;
    sb_sh_display_pump(&s);
    g_now_ns = 480uLL * ms;
    sb_sh_display_pump(&s);
    assert(g_nev == 2u);

    // Re-enabling repeat while the same key is still held must not re-arm it.
    kbd_l.repeat_info(&s, NULL, 25, 400);
    g_now_ns = 1000uLL * ms;
    sb_sh_display_pump(&s);
    assert(g_nev == 2u);

    kbd_l.key(&s, NULL, 2u, 1000u, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_RELEASED);
    g_now_ns = 1500uLL * ms;
    sb_sh_display_pump(&s);
    assert(g_nev == 2u);

    // Pending repeat_info(rate=0) or key release queued on wl_display runs before the timer.
    g_now_ns = 2000uLL * ms;
    kbd_l.key(&s, NULL, 3u, 2000u, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_PRESSED);
    assert(g_nev == 3u);
    g_pending_disable_repeat = true;
    g_now_ns = 2400uLL * ms;
    sb_sh_display_pump(&s);
    assert(g_nev == 3u && !s.wl_rep.active);

    kbd_l.repeat_info(&s, NULL, 25, 400);
    kbd_l.key(&s, NULL, 4u, 2500u, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_RELEASED);
    g_now_ns = 2500uLL * ms;
    kbd_l.key(&s, NULL, 5u, 2500u, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_PRESSED);
    assert(g_nev == 4u);
    g_pending_release_bs = true;
    g_now_ns = 2900uLL * ms;
    sb_sh_display_pump(&s);
    assert(g_nev == 4u && !s.wl_rep.active);

    sb_sh_xkb_cleanup(&s);
}

int main(void) {
    test_ctrl_backspace_repeat_sets_mod_repeat();
    test_repeat_info_zero_stops_held_key();
    printf("wayland_repeat_linux_test: passed\n");
    return 0;
}
