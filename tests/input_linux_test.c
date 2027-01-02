// Standalone tests for Linux pointer-leave hover clearing (Wayland + X11) and
// X11 global hotkey auto-repeat suppression in shell_linux_display.c (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac -Ilibs/ui/.build/linux \
//     tests/input_linux_test.c libs/gui2/linux/shell_linux_xkb.c \
//     libs/ui/.build/linux/xdg-shell.o \
//     $(pkg-config --cflags --libs xkbcommon xcb wayland-client) -lm \
//     -o .build/input_linux_test && .build/input_linux_test
#define _GNU_SOURCE
#include <assert.h>
#include <linux/input-event-codes.h>
#include <stdarg.h>
#include <stdint.h>
#include <wayland-cursor.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shell_linux_display.c"

_Static_assert(sizeof(SbWlCursorImage) == sizeof(struct wl_cursor_image), "SbWlCursorImage ABI mismatch");
_Static_assert(sizeof(SbWlCursor) == sizeof(struct wl_cursor), "SbWlCursor ABI mismatch");

// Minimal GPU and monitor stubs required by shell_linux_display.c.
struct Gui2LinuxGpu { int dummy; };
static struct Gui2LinuxGpu g_fake_gpu;
Gui2LinuxGpu *gui2_linux_gpu_create(const Gui2LinuxSurfaceDesc *sd, uint32_t w, uint32_t h, float sc, bool light) {
    (void)sd; (void)w; (void)h; (void)sc; (void)light;
    return &g_fake_gpu;
}
static uint32_t g_wl_seq = 0u;
static uint32_t g_gpu_rebind_null_seq = 0u;
bool gui2_linux_gpu_rebind_surface(Gui2LinuxGpu *g, const Gui2LinuxSurfaceDesc *sd, uint32_t w, uint32_t h, float sc) {
    (void)g; (void)w; (void)h; (void)sc;
    if (!sd) g_gpu_rebind_null_seq = ++g_wl_seq;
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

// Fake XCB event queue and no-op transport overrides.
static xcb_generic_event_t *g_xcb_q[128];
static size_t               g_xcb_head = 0u;
static size_t               g_xcb_tail = 0u;

xcb_generic_event_t *xcb_poll_for_event(xcb_connection_t *c) {
    (void)c;
    if (g_xcb_head == g_xcb_tail) return NULL;
    return g_xcb_q[g_xcb_head++];
}
xcb_void_cookie_t xcb_unmap_window(xcb_connection_t *c, xcb_window_t w) {
    (void)c; (void)w;
    return (xcb_void_cookie_t){ 0 };
}
int xcb_flush(xcb_connection_t *c) { (void)c; return 1; }
void xcb_disconnect(xcb_connection_t *c) { (void)c; }

static void q_reset(void) {
    while (g_xcb_head < g_xcb_tail) free(g_xcb_q[g_xcb_head++]);
    g_xcb_head = 0u;
    g_xcb_tail = 0u;
}

static void q_push(const void *ev, size_t sz) {
    assert(g_xcb_tail < sizeof(g_xcb_q) / sizeof(g_xcb_q[0]));
    xcb_generic_event_t *copy = (xcb_generic_event_t *)calloc(1, sz < sizeof(*copy) ? sizeof(*copy) : sz);
    assert(copy);
    memcpy(copy, ev, sz);
    g_xcb_q[g_xcb_tail++] = copy;
}

static HostEvent g_evs[128];
static size_t    g_nev = 0u;

void sb_sh_push_ev(LinuxShell *s, HostEvent ev) {
    (void)s;
    assert(g_nev < sizeof(g_evs) / sizeof(g_evs[0]));
    g_evs[g_nev++] = ev;
}

static bool fake_grab(void *ctx, uint8_t kc, uint16_t mods) {
    (void)ctx; (void)kc; (void)mods;
    return true;
}
static void fake_ungrab(void *ctx, uint8_t kc, uint16_t mods) {
    (void)ctx; (void)kc; (void)mods;
}

static void test_wayland_pointer_leave(void) {
    static int surf_tag = 0;
    static int backdrop_tag = 0;
    struct wl_surface *panel = (struct wl_surface *)&surf_tag;
    struct wl_surface *backdrop = (struct wl_surface *)&backdrop_tag;

    LinuxShell s;
    memset(&s, 0, sizeof(s));
    s.kind = GUI2_LINUX_SURFACE_WAYLAND;
    s.visible = true;
    s.ui_scale = 1.0f;
    s.wl_surf = panel;
    s.wl_backdrops[0].surf = backdrop;
    g_nev = 0u;

    // Enter panel, then leave: emits off-panel move (-16, -16) matching macOS/Windows.
    ptr_l.enter(&s, NULL, 1u, panel, wl_fixed_from_int(100), wl_fixed_from_int(120));
    assert(g_nev == 1u && g_evs[0].kind == GUI2_EV_MOVE && g_evs[0].a == 1600 && g_evs[0].b == 1920);
    g_nev = 0u;

    ptr_l.leave(&s, NULL, 2u, panel);
    assert(s.wl_ptr_surf == NULL);
    assert(g_nev == 1u && g_evs[0].kind == GUI2_EV_MOVE && g_evs[0].a == -16 && g_evs[0].b == -16);
    g_nev = 0u;

    // Leaving a backdrop or NULL surface must not emit an off-panel move.
    ptr_l.enter(&s, NULL, 3u, backdrop, wl_fixed_from_int(10), wl_fixed_from_int(10));
    ptr_l.leave(&s, NULL, 4u, backdrop);
    ptr_l.leave(&s, NULL, 5u, NULL);
    assert(g_nev == 0u);

    // Re-entering restores pointer coordinates; normal drag past the edge keeps tracking
    // until button release, then the post-release leave clears hover.
    ptr_l.enter(&s, NULL, 6u, panel, wl_fixed_from_int(50), wl_fixed_from_int(60));
    assert(g_nev == 1u && g_evs[0].kind == GUI2_EV_MOVE && g_evs[0].a == 800 && g_evs[0].b == 960);
    g_nev = 0u;

    ptr_l.button(&s, NULL, 7u, 10u, 272u, WL_POINTER_BUTTON_STATE_PRESSED);
    ptr_l.motion(&s, NULL, 20u, wl_fixed_from_int(900), wl_fixed_from_int(120));
    ptr_l.button(&s, NULL, 8u, 30u, 272u, WL_POINTER_BUTTON_STATE_RELEASED);
    ptr_l.leave(&s, NULL, 9u, panel);
    assert(g_nev == 4u);
    assert(g_evs[0].kind == GUI2_EV_DOWN);
    assert(g_evs[1].kind == GUI2_EV_MOVE && g_evs[1].a == 900 * 16 && g_evs[1].b == 120 * 16);
    assert(g_evs[2].kind == GUI2_EV_UP);
    assert(g_evs[3].kind == GUI2_EV_MOVE && g_evs[3].a == -16 && g_evs[3].b == -16);
    g_nev = 0u;

    // A leave delivered while button 1 is still down does not yank an active drag to (-1, -1),
    // and clears wl_ptr_down so a subsequent enter/leave clears hover normally.
    ptr_l.enter(&s, NULL, 10u, panel, wl_fixed_from_int(40), wl_fixed_from_int(40));
    ptr_l.button(&s, NULL, 11u, 40u, 272u, WL_POINTER_BUTTON_STATE_PRESSED);
    g_nev = 0u;
    ptr_l.leave(&s, NULL, 12u, panel);
    assert(g_nev == 0u && !s.wl_ptr_down);

    ptr_l.enter(&s, NULL, 13u, panel, wl_fixed_from_int(40), wl_fixed_from_int(40));
    g_nev = 0u;
    ptr_l.leave(&s, NULL, 14u, panel);
    assert(g_nev == 1u && g_evs[0].kind == GUI2_EV_MOVE && g_evs[0].a == -16 && g_evs[0].b == -16);

    // Right-button press (BTN_RIGHT = 273) emits EV_DOWN with UI_MOD_RIGHT_BUTTON without
    // latching wl_ptr_down; its release emits nothing.
    ptr_l.enter(&s, NULL, 15u, panel, wl_fixed_from_int(75), wl_fixed_from_int(80));
    g_nev = 0u;
    ptr_l.button(&s, NULL, 16u, 50u, 273u, WL_POINTER_BUTTON_STATE_PRESSED);
    ptr_l.button(&s, NULL, 17u, 60u, 273u, WL_POINTER_BUTTON_STATE_RELEASED);
    assert(g_nev == 1u && !s.wl_ptr_down);
    assert(g_evs[0].kind == GUI2_EV_DOWN && (g_evs[0].mods & UI_MOD_RIGHT_BUTTON) != 0u);
    assert(g_evs[0].a == 75 * 16 && g_evs[0].b == 80 * 16);
    g_nev = 0u;

    // Destroying the Wayland surface extensions also clears wl_ptr_down.
    s.wl_backdrops[0].surf = NULL;
    s.wl_ptr_down = true;
    sb_sh_wl_destroy_surface_exts(&s);
    assert(!s.wl_ptr_down);
}

static void init_xcb_shell(LinuxShell *s, SbHotkeyMgr *mgr, bool detectable) {
    static int fake_conn_tag = 0;
    memset(s, 0, sizeof(*s));
    memset(mgr, 0, sizeof(*mgr));
    s->kind = GUI2_LINUX_SURFACE_XCB;
    s->visible = true;
    s->scale = 1.0f;
    s->xcb_conn = (xcb_connection_t *)&fake_conn_tag;
    s->xcb_root = 0x100u;
    s->xcb_win = 0x200u;
    s->xcb_rep.detectable = detectable;
    s->xcb_hk_rep.detectable = detectable;
    s->hk = mgr;
    s->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    assert(s->xkb_ctx);
    struct xkb_rule_names rn = { .rules = "evdev", .model = "pc105", .layout = "us" };
    s->xkb_map = xkb_keymap_new_from_names(s->xkb_ctx, &rn, XKB_KEYMAP_COMPILE_NO_FLAGS);
    assert(s->xkb_map);
    s->xkb_st = xkb_state_new(s->xkb_map);
    assert(s->xkb_st);
    q_reset();
    g_nev = 0u;
}

static void push_leave(xcb_window_t win, uint8_t detail, uint8_t mode, uint16_t state) {
    xcb_leave_notify_event_t ln = {
        .response_type = XCB_LEAVE_NOTIFY,
        .detail = detail,
        .event = win,
        .state = state,
        .mode = mode,
    };
    q_push(&ln, sizeof(ln));
}

static void push_key(uint8_t type, xcb_window_t win, uint8_t kc, uint16_t state, xcb_timestamp_t t) {
    xcb_key_press_event_t ke = {
        .response_type = type,
        .detail = kc,
        .time = t,
        .event = win,
        .state = state,
    };
    q_push(&ke, sizeof(ke));
}

static void test_x11_pointer_leave(void) {
    assert((SB_SH_XCB_WIN_EVENT_MASK & XCB_EVENT_MASK_LEAVE_WINDOW) != 0u);

    LinuxShell s;
    SbHotkeyMgr mgr;
    init_xcb_shell(&s, &mgr, true);

    // Normal leave clears hover.
    push_leave(s.xcb_win, XCB_NOTIFY_DETAIL_ANCESTOR, XCB_NOTIFY_MODE_NORMAL, 0u);
    sb_sh_display_pump(&s);
    assert(g_nev == 1u && g_evs[0].kind == GUI2_EV_MOVE && g_evs[0].a == -16 && g_evs[0].b == -16);
    g_nev = 0u;

    // Other window, inferior child, and transient grab leaves are ignored.
    push_leave(s.xcb_root, XCB_NOTIFY_DETAIL_ANCESTOR, XCB_NOTIFY_MODE_NORMAL, 0u);
    push_leave(s.xcb_win, XCB_NOTIFY_DETAIL_INFERIOR, XCB_NOTIFY_MODE_NORMAL, 0u);
    push_leave(s.xcb_win, XCB_NOTIFY_DETAIL_ANCESTOR, XCB_NOTIFY_MODE_GRAB, 0u);
    sb_sh_display_pump(&s);
    assert(g_nev == 0u);

    // Dragging with button 1 held ignores LeaveNotify and keeps motion coordinates;
    // releasing outside delivers UP followed by NotifyUngrab -> off-panel MOVE.
    push_leave(s.xcb_win, XCB_NOTIFY_DETAIL_ANCESTOR, XCB_NOTIFY_MODE_NORMAL, XCB_BUTTON_MASK_1);
    xcb_motion_notify_event_t mn = {
        .response_type = XCB_MOTION_NOTIFY, .event = s.xcb_win,
        .event_x = 900, .event_y = 200, .state = XCB_BUTTON_MASK_1,
    };
    q_push(&mn, sizeof(mn));
    xcb_button_release_event_t br = {
        .response_type = XCB_BUTTON_RELEASE, .detail = 1, .event = s.xcb_win,
        .event_x = 900, .event_y = 200, .state = XCB_BUTTON_MASK_1,
    };
    q_push(&br, sizeof(br));
    push_leave(s.xcb_win, XCB_NOTIFY_DETAIL_ANCESTOR, XCB_NOTIFY_MODE_UNGRAB, 0u);
    sb_sh_display_pump(&s);
    assert(g_nev == 3u);
    assert(g_evs[0].kind == GUI2_EV_MOVE && g_evs[0].a == 900 * 16 && g_evs[0].b == 200 * 16);
    assert(g_evs[1].kind == GUI2_EV_UP);
    assert(g_evs[2].kind == GUI2_EV_MOVE && g_evs[2].a == -16 && g_evs[2].b == -16);
    g_nev = 0u;

    // Returning inside sends normal pointer coordinates again.
    mn.event_x = 80; mn.event_y = 90; mn.state = 0u;
    q_push(&mn, sizeof(mn));
    sb_sh_display_pump(&s);
    assert(g_nev == 1u && g_evs[0].kind == GUI2_EV_MOVE && g_evs[0].a == 80 * 16 && g_evs[0].b == 90 * 16);

    sb_sh_display_cleanup(&s);
}

static size_t count_hotkeys(int32_t id) {
    size_t n = 0u;
    for (size_t i = 0u; i < g_nev; i++) {
        if (g_evs[i].kind == GUI2_EV_HOTKEY && (id == 0 || g_evs[i].a == id)) n++;
    }
    return n;
}

static void test_x11_hotkey_repeat_detectable(void) {
    LinuxShell s;
    SbHotkeyMgr mgr;
    init_xcb_shell(&s, &mgr, true);
    SbHkX11Ops ops = { .grab = fake_grab, .ungrab = fake_ungrab };
    // Alt+Space (mac kc 49) -> id 1; Ctrl+Alt+D (mac kc 2) -> id 100.
    assert(sb_hk_x11_register(&mgr, &ops, s.xkb_map, 1, 49, UI_MOD_OPT));
    assert(sb_hk_x11_register(&mgr, &ops, s.xkb_map, 100, 2, UI_MOD_CMD | UI_MOD_OPT));

    const uint8_t kc_space = (uint8_t)(KEY_SPACE + 8u);
    const uint8_t kc_d = (uint8_t)(KEY_D + 8u);
    const uint8_t kc_x = (uint8_t)(KEY_X + 8u);
    const uint8_t kc_alt = (uint8_t)(KEY_LEFTALT + 8u);
    const uint16_t m_alt = XCB_MOD_MASK_1;
    const uint16_t m_ca = XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1;

    // Initial press fires once.
    push_key(XCB_KEY_PRESS, s.xcb_root, kc_space, m_alt, 100u);
    sb_sh_display_pump(&s);
    assert(count_hotkeys(1) == 1u);
    g_nev = 0u;

    // Panel focus changes and hide/show reset xcb_rep, NOT xcb_hk_rep.
    xcb_focus_in_event_t fi = { .response_type = XCB_FOCUS_IN, .detail = XCB_NOTIFY_DETAIL_ANCESTOR, .event = s.xcb_win };
    xcb_focus_out_event_t fo = { .response_type = XCB_FOCUS_OUT, .detail = XCB_NOTIFY_DETAIL_ANCESTOR, .event = s.xcb_win, .mode = XCB_NOTIFY_MODE_NORMAL };
    q_push(&fi, sizeof(fi));
    q_push(&fo, sizeof(fo));
    sb_sh_display_pump(&s);
    sb_sh_display_hide(&s);
    g_nev = 0u;

    // 35 consecutive auto-repeat KeyPress events are all suppressed.
    for (uint32_t i = 0u; i < 35u; i++) {
        push_key(XCB_KEY_PRESS, s.xcb_root, kc_space, m_alt, 760u + i * 40u);
    }
    sb_sh_display_pump(&s);
    assert(count_hotkeys(0) == 0u);
    q_reset();

    // Releasing only Space (Alt stays held) and pressing again fires a new hotkey event.
    push_key(XCB_KEY_RELEASE, s.xcb_root, kc_space, m_alt, 2200u);
    push_key(XCB_KEY_PRESS, s.xcb_root, kc_space, m_alt, 2300u);
    sb_sh_display_pump(&s);
    assert(count_hotkeys(1) == 1u);
    g_nev = 0u;

    // Even if a server emits a synthetic same-timestamp Release/Press pair across a passive grab,
    // it is still suppressed; releasing Alt alone does not clear Space's held state.
    push_key(XCB_KEY_RELEASE, s.xcb_root, kc_space, m_alt, 2960u);
    push_key(XCB_KEY_PRESS, s.xcb_root, kc_space, m_alt, 2960u);
    push_key(XCB_KEY_RELEASE, s.xcb_root, kc_alt, m_alt, 3000u);
    push_key(XCB_KEY_PRESS, s.xcb_root, kc_space, m_alt, 3040u);
    sb_sh_display_pump(&s);
    assert(count_hotkeys(0) == 0u);
    q_reset();

    // Overlapping unmatched key and second hotkey during Space's grab: releasing Space ends
    // the grab, so D does not stay stuck down even without a root KeyRelease for D.
    push_key(XCB_KEY_PRESS, s.xcb_root, kc_x, m_alt, 3100u);
    push_key(XCB_KEY_PRESS, s.xcb_root, kc_d, m_ca, 3150u);
    push_key(XCB_KEY_PRESS, s.xcb_root, kc_d, m_ca, 3200u);
    push_key(XCB_KEY_RELEASE, s.xcb_root, kc_space, m_ca, 3300u);
    push_key(XCB_KEY_PRESS, s.xcb_root, kc_d, m_ca, 3500u);
    sb_sh_display_pump(&s);
    assert(count_hotkeys(100) == 2u && count_hotkeys(0) == 2u);

    sb_sh_display_cleanup(&s);
    assert(!s.xcb_hk_rep.detectable && s.xcb_hk_grab_kc == 0u);
}

static void test_x11_hotkey_repeat_legacy(void) {
    LinuxShell s;
    SbHotkeyMgr mgr;
    init_xcb_shell(&s, &mgr, false);
    SbHkX11Ops ops = { .grab = fake_grab, .ungrab = fake_ungrab };
    assert(sb_hk_x11_register(&mgr, &ops, s.xkb_map, 100, 2, UI_MOD_CMD | UI_MOD_OPT));

    const uint8_t kc_d = (uint8_t)(KEY_D + 8u);
    const uint16_t m_ca = XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1;

    push_key(XCB_KEY_PRESS, s.xcb_root, kc_d, m_ca, 100u);
    for (uint32_t i = 0u; i < 10u; i++) {
        xcb_timestamp_t t = 760u + i * 40u;
        push_key(XCB_KEY_RELEASE, s.xcb_root, kc_d, m_ca, t);
        push_key(XCB_KEY_PRESS, s.xcb_root, kc_d, m_ca, t);
    }
    sb_sh_display_pump(&s);
    assert(count_hotkeys(100) == 1u && count_hotkeys(0) == 1u);
    g_nev = 0u;

    // Distinct timestamp after real release fires again with modifiers still down.
    push_key(XCB_KEY_RELEASE, s.xcb_root, kc_d, m_ca, 2000u);
    push_key(XCB_KEY_PRESS, s.xcb_root, kc_d, m_ca, 2100u);
    sb_sh_display_pump(&s);
    assert(count_hotkeys(100) == 1u);

    sb_sh_display_cleanup(&s);
}

// ---- #842: Wayland default cursor on wl_pointer.enter ----

typedef struct FakeWlProxy {
    const struct wl_interface *iface;
    uint32_t                   version;
    bool                       destroyed;
    uint32_t                   destroy_seq;
} FakeWlProxy;

static FakeWlProxy g_wl_proxies[32];
static size_t      g_wl_nproxies = 0u;
static uint32_t    g_wl_get_ptr_calls = 0u;
static uint32_t    g_wl_set_shape_calls = 0u;
static uint32_t    g_wl_last_shape_serial = 0u;
static uint32_t    g_wl_last_shape = 0u;
static uint32_t    g_wl_set_cursor_calls = 0u;
static uint32_t    g_wl_last_cursor_serial = 0u;
static void       *g_wl_last_cursor_surf = NULL;
static int32_t     g_wl_last_hx = 0, g_wl_last_hy = 0;
static int32_t     g_wl_last_buf_scale = 0;
static void       *g_wl_last_attached_buf = NULL;
static uint32_t    g_wl_cursor_commits = 0u;
static uint32_t    g_wl_flushes = 0u;

static void reset_fake_wl(void) {
    memset(g_wl_proxies, 0, sizeof(g_wl_proxies));
    g_wl_nproxies = 0u;
    g_wl_get_ptr_calls = g_wl_set_shape_calls = g_wl_last_shape_serial = g_wl_last_shape = 0u;
    g_wl_set_cursor_calls = g_wl_last_cursor_serial = 0u;
    g_wl_last_cursor_surf = g_wl_last_attached_buf = NULL;
    g_wl_last_hx = g_wl_last_hy = g_wl_last_buf_scale = 0;
    g_wl_cursor_commits = g_wl_flushes = 0u;
    g_wl_seq = g_gpu_rebind_null_seq = 0u;
}

static struct wl_proxy *alloc_fake_wl(const struct wl_interface *iface, uint32_t ver) {
    assert(g_wl_nproxies < sizeof(g_wl_proxies) / sizeof(g_wl_proxies[0]));
    FakeWlProxy *p = &g_wl_proxies[g_wl_nproxies++];
    p->iface = iface;
    p->version = ver;
    p->destroyed = false;
    return (struct wl_proxy *)p;
}

uint32_t wl_proxy_get_version(struct wl_proxy *proxy) {
    return proxy ? ((FakeWlProxy *)proxy)->version : 0u;
}

void wl_proxy_destroy(struct wl_proxy *proxy) {
    if (proxy) {
        ((FakeWlProxy *)proxy)->destroyed = true;
        ((FakeWlProxy *)proxy)->destroy_seq = ++g_wl_seq;
    }
}

int wl_display_flush(struct wl_display *dpy) {
    (void)dpy;
    g_wl_flushes++;
    return 0;
}

struct wl_proxy *wl_proxy_marshal_flags(struct wl_proxy *proxy, uint32_t opcode,
                                        const struct wl_interface *interface,
                                        uint32_t version, uint32_t flags, ...) {
    FakeWlProxy *fp = (FakeWlProxy *)proxy;
    va_list ap;
    va_start(ap, flags);
    if (fp && fp->iface == &sb_wp_cursor_shape_manager_v1_interface &&
        opcode == SB_WP_CURSOR_SHAPE_MGR_GET_POINTER) {
        g_wl_get_ptr_calls++;
    } else if (fp && fp->iface == &sb_wp_cursor_shape_device_v1_interface &&
               opcode == SB_WP_CURSOR_SHAPE_DEV_SET_SHAPE) {
        g_wl_set_shape_calls++;
        g_wl_last_shape_serial = va_arg(ap, uint32_t);
        g_wl_last_shape = va_arg(ap, uint32_t);
    } else if (fp && fp->iface == &wl_pointer_interface && opcode == WL_POINTER_SET_CURSOR) {
        g_wl_set_cursor_calls++;
        g_wl_last_cursor_serial = va_arg(ap, uint32_t);
        g_wl_last_cursor_surf = va_arg(ap, void *);
        g_wl_last_hx = va_arg(ap, int32_t);
        g_wl_last_hy = va_arg(ap, int32_t);
    } else if (fp && fp->iface == &wl_surface_interface) {
        if (opcode == WL_SURFACE_SET_BUFFER_SCALE) {
            g_wl_last_buf_scale = va_arg(ap, int32_t);
        } else if (opcode == WL_SURFACE_ATTACH) {
            g_wl_last_attached_buf = va_arg(ap, void *);
        } else if (opcode == WL_SURFACE_COMMIT) {
            g_wl_cursor_commits++;
        }
    }
    va_end(ap);
    if (flags & WL_MARSHAL_FLAG_DESTROY) {
        if (fp) { fp->destroyed = true; fp->destroy_seq = ++g_wl_seq; }
        return NULL;
    }
    if (interface) return alloc_fake_wl(interface, version);
    return NULL;
}

static int             g_fake_theme_tag = 0;
static int             g_fake_buf_tag = 0;
static int             g_fake_theme_loads = 0;
static int             g_fake_theme_destroys = 0;
static int             g_fake_theme_last_size = 0;
static SbWlCursorImage g_fake_cur_img = { .width = 48u, .height = 48u, .hotspot_x = 10u, .hotspot_y = 6u, .delay = 0u };
static SbWlCursorImage *g_fake_cur_imgs[1] = { &g_fake_cur_img };
static SbWlCursor      g_fake_cur = { .image_count = 1u, .images = g_fake_cur_imgs, .name = (char *)"left_ptr" };

static struct wl_cursor_theme *fake_theme_load(const char *name, int size, struct wl_shm *shm) {
    (void)name; (void)shm;
    g_fake_theme_loads++;
    g_fake_theme_last_size = size;
    return (struct wl_cursor_theme *)&g_fake_theme_tag;
}
static void fake_theme_destroy(struct wl_cursor_theme *theme) {
    assert(theme == (struct wl_cursor_theme *)&g_fake_theme_tag);
    g_fake_theme_destroys++;
}
static SbWlCursor *fake_theme_get_cursor(struct wl_cursor_theme *theme, const char *name) {
    (void)theme;
    // Simulate a theme without "default" that only provides "left_ptr".
    if (strcmp(name, "left_ptr") == 0) return &g_fake_cur;
    return NULL;
}
static struct wl_buffer *fake_image_get_buffer(SbWlCursorImage *img) {
    assert(img == &g_fake_cur_img);
    return (struct wl_buffer *)&g_fake_buf_tag;
}

static void test_wayland_pointer_cursor(void) {
    static int dpy_tag = 0, panel_tag = 0, backdrop_tag = 0;
    struct wl_surface *panel = (struct wl_surface *)&panel_tag;
    struct wl_surface *backdrop = (struct wl_surface *)&backdrop_tag;

    // 1. wp_cursor_shape_v1 path: sets default shape on both panel and backdrop, reuses device,
    //    ignores NULL surface, and destroys device when the seat drops pointer capability.
    reset_fake_wl();
    LinuxShell s;
    memset(&s, 0, sizeof(s));
    s.kind = GUI2_LINUX_SURFACE_WAYLAND;
    s.visible = true;
    s.ui_scale = 1.0f;
    s.wl_dpy = (struct wl_display *)&dpy_tag;
    s.wl_surf = panel;
    s.wl_backdrops[0].surf = backdrop;
    struct wl_registry *reg = (struct wl_registry *)alloc_fake_wl(&wl_registry_interface, 1u);
    sb_sh_wl_bind_ext_global(&s, reg, 7u, "wp_cursor_shape_manager_v1", 2u);
    assert(s.wl_cursor_shape_mgr != NULL);
    s.wl_ptr = (struct wl_pointer *)alloc_fake_wl(&wl_pointer_interface, 5u);

    g_nev = 0u;
    ptr_l.enter(&s, s.wl_ptr, 41u, panel, wl_fixed_from_int(10), wl_fixed_from_int(20));
    assert(g_wl_get_ptr_calls == 1u && g_wl_set_shape_calls == 1u);
    assert(g_wl_last_shape_serial == 41u && g_wl_last_shape == SB_WP_CURSOR_SHAPE_DEFAULT);
    assert(g_wl_flushes == 1u && g_nev == 1u);

    g_nev = 0u;
    ptr_l.enter(&s, s.wl_ptr, 42u, backdrop, wl_fixed_from_int(5), wl_fixed_from_int(5));
    assert(g_wl_get_ptr_calls == 1u && g_wl_set_shape_calls == 2u);
    assert(g_wl_last_shape_serial == 42u && g_wl_last_shape == SB_WP_CURSOR_SHAPE_DEFAULT);
    assert(g_nev == 0u);

    ptr_l.enter(&s, s.wl_ptr, 43u, NULL, 0, 0);
    assert(g_wl_set_shape_calls == 2u);

    FakeWlProxy *dev_fp = (FakeWlProxy *)s.wl_cursor_shape_dev;
    FakeWlProxy *mgr_fp = (FakeWlProxy *)s.wl_cursor_shape_mgr;
    seat_l.capabilities(&s, NULL, 0u);
    assert(s.wl_ptr == NULL && s.wl_cursor_shape_dev == NULL && dev_fp->destroyed);
    sb_sh_wl_destroy_ext_globals(&s);
    assert(s.wl_cursor_shape_mgr == NULL && mgr_fp->destroyed);

    // 2. libwayland-cursor fallback when wp_cursor_shape_manager_v1 is absent.
    reset_fake_wl();
    g_fake_theme_loads = g_fake_theme_destroys = g_fake_theme_last_size = 0;
    SbWlCursorApi saved_api = g_sb_wl_cursor_api;
    g_sb_wl_cursor_api = (SbWlCursorApi){
        .probed = true, .ready = true,
        .theme_load = fake_theme_load, .theme_destroy = fake_theme_destroy,
        .theme_get_cursor = fake_theme_get_cursor, .image_get_buffer = fake_image_get_buffer,
    };
    setenv("XCURSOR_SIZE", "32", 1);
    memset(&s, 0, sizeof(s));
    s.kind = GUI2_LINUX_SURFACE_WAYLAND;
    s.visible = true;
    s.ui_scale = 1.0f;
    s.wl_out_scale = 2;
    s.wl_dpy = (struct wl_display *)&dpy_tag;
    s.wl_comp = (struct wl_compositor *)alloc_fake_wl(&wl_compositor_interface, 4u);
    s.wl_shm = (struct wl_shm *)alloc_fake_wl(&wl_shm_interface, 1u);
    s.wl_ptr = (struct wl_pointer *)alloc_fake_wl(&wl_pointer_interface, 5u);
    s.wl_surf = panel;

    g_nev = 0u;
    ptr_l.enter(&s, s.wl_ptr, 99u, panel, wl_fixed_from_int(1), wl_fixed_from_int(2));
    assert(g_fake_theme_loads == 1 && g_fake_theme_last_size == 64);
    assert(g_wl_set_cursor_calls == 1u && g_wl_last_cursor_serial == 99u);
    assert(g_wl_last_cursor_surf == s.wl_cursor_surf);
    assert(g_wl_last_hx == 5 && g_wl_last_hy == 3);
    assert(g_wl_last_buf_scale == 2 && g_wl_last_attached_buf == &g_fake_buf_tag);
    assert(g_wl_cursor_commits == 1u && g_wl_flushes == 1u);

    // Invalid XCURSOR_SIZE falls back to 24.
    assert(sb_sh_wl_cursor_base_size("") == 24);
    assert(sb_sh_wl_cursor_base_size("abc") == 24);
    assert(sb_sh_wl_cursor_base_size("999") == 24);
    assert(sb_sh_wl_cursor_base_size("24") == 24);

    FakeWlProxy *cs_fp = (FakeWlProxy *)s.wl_cursor_surf;
    sb_sh_wl_destroy_ext_globals(&s);
    assert(s.wl_cursor_surf == NULL && cs_fp->destroyed);
    assert(s.wl_cursor_theme == NULL && g_fake_theme_destroys == 1);
    unsetenv("XCURSOR_SIZE");
    g_sb_wl_cursor_api = saved_api;
}

static void test_x11_right_click(void) {
    LinuxShell s;
    SbHotkeyMgr mgr;
    init_xcb_shell(&s, &mgr, true);

    xcb_button_press_event_t press = {
        .response_type = XCB_BUTTON_PRESS,
        .detail = 3u,
        .event = s.xcb_win,
        .event_x = 120,
        .event_y = 90,
        .state = XCB_MOD_MASK_SHIFT,
    };
    xcb_button_release_event_t rel = press;
    rel.response_type = XCB_BUTTON_RELEASE;
    q_push(&press, sizeof(press));
    q_push(&rel, sizeof(rel));
    sb_sh_display_pump(&s);
    assert(g_nev == 1u);
    assert(g_evs[0].kind == GUI2_EV_DOWN);
    assert(g_evs[0].mods == (UI_MOD_SHIFT | UI_MOD_RIGHT_BUTTON));
    assert(g_evs[0].a == 120 * 16 && g_evs[0].b == 90 * 16);

    xkb_state_unref(s.xkb_st);
    xkb_keymap_unref(s.xkb_map);
    xkb_context_unref(s.xkb_ctx);
}

static void test_wayland_destroy_window_backdrop_before_gpu(void) {
    reset_fake_wl();
    LinuxShell s;
    memset(&s, 0, sizeof(s));
    s.kind = GUI2_LINUX_SURFACE_WAYLAND;
    s.gpu = &g_fake_gpu;
    s.wl_dpy = (struct wl_display *)alloc_fake_wl(&wl_display_interface, 1u);
    FakeWlProxy *bd_vp = (FakeWlProxy *)alloc_fake_wl(&sb_wp_viewport_interface, 1u);
    FakeWlProxy *bd_ls = (FakeWlProxy *)alloc_fake_wl(&sb_zwlr_layer_surface_v1_interface, 4u);
    FakeWlProxy *bd_sf = (FakeWlProxy *)alloc_fake_wl(&wl_surface_interface, 4u);
    FakeWlProxy *bd_buf = (FakeWlProxy *)alloc_fake_wl(&wl_buffer_interface, 1u);
    FakeWlProxy *panel_ls = (FakeWlProxy *)alloc_fake_wl(&sb_zwlr_layer_surface_v1_interface, 4u);
    FakeWlProxy *panel_sf = (FakeWlProxy *)alloc_fake_wl(&wl_surface_interface, 4u);
    s.wl_backdrops[0].viewport = (struct sb_wp_viewport *)bd_vp;
    s.wl_backdrops[0].layer = (struct sb_zwlr_layer_surface_v1 *)bd_ls;
    s.wl_backdrops[0].surf = (struct wl_surface *)bd_sf;
    s.wl_backdrop_buf = (struct wl_buffer *)bd_buf;
    s.wl_layer_surf = (struct sb_zwlr_layer_surface_v1 *)panel_ls;
    s.wl_surf = (struct wl_surface *)panel_sf;
    s.wl_ptr_surf = s.wl_backdrops[0].surf;

    wayland_destroy_window(&s);
    assert(bd_vp->destroyed && bd_ls->destroyed && bd_sf->destroyed && bd_buf->destroyed);
    assert(panel_ls->destroyed && panel_sf->destroyed);
    assert(g_gpu_rebind_null_seq > 0u);
    assert(bd_ls->destroy_seq < g_gpu_rebind_null_seq);
    assert(bd_sf->destroy_seq < g_gpu_rebind_null_seq);
    assert(bd_buf->destroy_seq < g_gpu_rebind_null_seq);
    assert(g_gpu_rebind_null_seq < panel_ls->destroy_seq);
    assert(panel_ls->destroy_seq < panel_sf->destroy_seq);
    assert(s.wl_ptr_surf == NULL && s.wl_layer_surf == NULL && s.wl_surf == NULL);
    assert(s.wl_backdrop_buf == NULL && g_wl_flushes == 1u);
}

int main(void) {
    test_wayland_pointer_leave();
    test_wayland_pointer_cursor();
    test_wayland_destroy_window_backdrop_before_gpu();
    test_x11_pointer_leave();
    test_x11_right_click();
    test_x11_hotkey_repeat_detectable();
    test_x11_hotkey_repeat_legacy();
    printf("input_linux_test: passed\n");
    return 0;
}
