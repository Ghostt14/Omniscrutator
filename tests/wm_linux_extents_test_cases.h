// Regression tests for X11 _NET_FRAME_EXTENTS and _GTK_FRAME_EXTENTS (#1321).
// Included from tests/wm_linux_test.c after FakeXcb is defined.
#pragma once

static void test_x11_frame_extents(void) {
    const uint32_t zero[4] = { 0, 0, 0, 0 };
    const uint32_t ssd[4] = { 5, 5, 29, 5 };
    const uint32_t csd[4] = { 26, 26, 23, 29 };
    int32_t mx = 0, my = 0, mw = 0, mh = 0;
    int32_t vx = 0, vy = 0;
    uint32_t vw = 0, vh = 0;

    // Server-side title bar: 0,0 640x1024 -> moveresize 0,0 630x990, client at 5,29 reads back 0,0 640x1024.
    os_lin_x11_moveresize_rect(0, 0, 640, 1024, ssd, zero, &mx, &my, &mw, &mh);
    assert(mx == 0 && my == 0 && mw == 630 && mh == 990);
    os_lin_x11_visible_rect(5, 29, (uint32_t)mw, (uint32_t)mh, ssd, zero, &vx, &vy, &vw, &vh);
    assert(vx == 0 && vy == 0 && vw == 640u && vh == 1024u);

    // GTK CSD shadow (#1321): 0,0 640x1024 -> moveresize -26,-23 692x1076, reads back 0,0 640x1024.
    os_lin_x11_moveresize_rect(0, 0, 640, 1024, zero, csd, &mx, &my, &mw, &mh);
    assert(mx == -26 && my == -23 && mw == 692 && mh == 1076);
    os_lin_x11_visible_rect(mx, my, (uint32_t)mw, (uint32_t)mh, zero, csd, &vx, &vy, &vw, &vh);
    assert(vx == 0 && vy == 0 && vw == 640u && vh == 1024u);

    // Unadjusted GTK client at 0,0 640x1024 reports its visible edges 26..614 and 23..995.
    os_lin_x11_visible_rect(0, 0, 640, 1024, zero, csd, &vx, &vy, &vw, &vh);
    assert(vx == 26 && vy == 23 && vw == 588u && vh == 972u);

    // Combined SSD + CSD and right-half offset round-trip cleanly.
    os_lin_x11_moveresize_rect(640, 0, 640, 1024, ssd, csd, &mx, &my, &mw, &mh);
    assert(mx == 614 && my == -23 && mw == 682 && mh == 1042);
    os_lin_x11_visible_rect(mx + 5, my + 29, (uint32_t)mw, (uint32_t)mh, ssd, csd, &vx, &vy, &vw, &vh);
    assert(vx == 640 && vy == 0 && vw == 640u && vh == 1024u);

    // Bogus UINT32_MAX or shadow wider than the window is ignored; tiny targets clamp to 1x1.
    const uint32_t huge[4] = { UINT32_MAX, 10, 0, 0 };
    const uint32_t wide[4] = { 400, 400, 10, 10 };
    os_lin_x11_moveresize_rect(0, 0, 640, 1024, zero, huge, &mx, &my, &mw, &mh);
    assert(mx == 0 && my == 0 && mw == 640 && mh == 1024);
    os_lin_x11_visible_rect(10, 20, 600, 400, zero, wide, &vx, &vy, &vw, &vh);
    assert(vx == 10 && vy == 20 && vw == 600u && vh == 400u);
    os_lin_x11_moveresize_rect(0, 0, 4, 4, ssd, zero, &mx, &my, &mw, &mh);
    assert(mw == 1 && mh == 1);

    // End-to-end wm_x11_apply sends the shadow-expanded _NET_MOVERESIZE_WINDOW event.
    unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
    unsetenv("SWAYSOCK");
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("XDG_SESSION_TYPE");
    setenv("DISPLAY", ":99", 1);
    uint64_t other_pid = (uint64_t)getpid() + 1u;

    memset(&g_fxcb, 0, sizeof(g_fxcb));
    g_fxcb.managed_win = 0x200u;
    g_fxcb.has_gtk_ext = true;
    memcpy(g_fxcb.gtk_ext, csd, sizeof(csd));
    assert(switchblade_mac_window_set_frame(1u, 0x200u, other_pid, 0.0f, 0.0f, 640.0f, 1024.0f, WM_OP_SET_FRAME) == 1u);
    assert(g_fxcb.has_moveresize);
    assert((int32_t)g_fxcb.moveresize[1] == -26 && (int32_t)g_fxcb.moveresize[2] == -23);
    assert(g_fxcb.moveresize[3] == 692u && g_fxcb.moveresize[4] == 1076u);

    memset(&g_fxcb, 0, sizeof(g_fxcb));
    g_fxcb.managed_win = 0x200u;
    g_fxcb.has_net_ext = true;
    memcpy(g_fxcb.net_ext, ssd, sizeof(ssd));
    assert(switchblade_mac_window_set_frame(1u, 0x200u, other_pid, 0.0f, 0.0f, 640.0f, 1024.0f, WM_OP_SET_FRAME) == 1u);
    assert(g_fxcb.has_moveresize);
    assert((int32_t)g_fxcb.moveresize[1] == 0 && (int32_t)g_fxcb.moveresize[2] == 0);
    assert(g_fxcb.moveresize[3] == 630u && g_fxcb.moveresize[4] == 990u);
    unsetenv("DISPLAY");
}

static void fx_on_prop_count_state(xcb_atom_t prop) {
    if (prop == FX_ATOM_STATE) g_fxcb.state_reads++;
}

static void fx_on_prop_ssd_unmax(xcb_atom_t prop) {
    if (prop != FX_ATOM_STATE) return;
    g_fxcb.state_reads++;
    if (g_fxcb.unmax_sent > 0 && g_fxcb.state_reads >= 3) {
        static const uint32_t ssd[4] = { 5, 5, 29, 5 };
        g_fxcb.nstate = 0;
        g_fxcb.has_net_ext = true;
        memcpy(g_fxcb.net_ext, ssd, sizeof(ssd));
    }
}

static void fx_on_prop_csd_lag(xcb_atom_t prop) {
    if (prop != FX_ATOM_STATE) return;
    g_fxcb.state_reads++;
    if (g_fxcb.unmax_sent > 0 && g_fxcb.state_reads >= 3) g_fxcb.nstate = 0;
    if (g_fxcb.unmax_sent > 0 && g_fxcb.state_reads >= 4) {
        static const uint32_t csd[4] = { 26, 26, 23, 29 };
        g_fxcb.has_gtk_ext = true;
        memcpy(g_fxcb.gtk_ext, csd, sizeof(csd));
    }
}

static void fx_on_prop_clear_only(xcb_atom_t prop) {
    if (prop != FX_ATOM_STATE) return;
    g_fxcb.state_reads++;
    if (g_fxcb.unmax_sent > 0 && g_fxcb.state_reads >= 2) g_fxcb.nstate = 0;
}

// #1928: Tiling a maximized or fullscreen X11 window waits for _NET_WM_STATE to clear and
// frame extents to update (bounded) before computing _NET_MOVERESIZE_WINDOW.
static void test_x11_unmax_extents_wait(void) {
    // Pure state-check and wait-decision helpers.
    const uint32_t none_only[2] = { 0u, 99u };
    const uint32_t with_max_v[2] = { 99u, FX_ATOM_MAX_V };
    const uint32_t with_max_h[1] = { FX_ATOM_MAX_H };
    const uint32_t with_fs[1] = { FX_ATOM_FS };
    assert(!os_lin_x11_state_is_max_or_fs(NULL, 1u, FX_ATOM_MAX_V, FX_ATOM_MAX_H, FX_ATOM_FS));
    assert(!os_lin_x11_state_is_max_or_fs(none_only, 2u, 0u, 0u, 0u));
    assert(!os_lin_x11_state_is_max_or_fs(none_only, 2u, FX_ATOM_MAX_V, FX_ATOM_MAX_H, FX_ATOM_FS));
    assert(os_lin_x11_state_is_max_or_fs(with_max_v, 2u, FX_ATOM_MAX_V, FX_ATOM_MAX_H, FX_ATOM_FS));
    assert(os_lin_x11_state_is_max_or_fs(with_max_h, 1u, FX_ATOM_MAX_V, FX_ATOM_MAX_H, FX_ATOM_FS));
    assert(os_lin_x11_state_is_max_or_fs(with_fs, 1u, FX_ATOM_MAX_V, FX_ATOM_MAX_H, FX_ATOM_FS));

    const OsLinX11Extents e_max = { .net = { 0, 0, 24, 0 }, .gtk = { 0, 0, 0, 0 } };
    const OsLinX11Extents e_ssd = { .net = { 5, 5, 29, 5 }, .gtk = { 0, 0, 0, 0 } };
    const OsLinX11Extents e_csd = { .net = { 0, 0, 24, 0 }, .gtk = { 26, 26, 23, 29 } };
    assert(!os_lin_x11_extents_changed(&e_max, &e_max));
    assert(os_lin_x11_extents_changed(&e_max, &e_ssd));
    assert(os_lin_x11_extents_changed(&e_max, &e_csd));

    // Extents changing while still maximized keeps waiting until state clears.
    OsLinX11UnmaxWait uw = { .before = e_max, .start_ms = 1000u, .cleared_ms = 0u, .cleared = false };
    assert(!os_lin_x11_unmax_wait_done(&uw, true, &e_ssd, 1005u));
    assert(!uw.cleared);
    assert(os_lin_x11_unmax_wait_done(&uw, false, &e_ssd, 1010u));

    // State clearing without extents change waits up to the settle cap, then stops.
    OsLinX11UnmaxWait uw_same = { .before = e_max, .start_ms = 1000u, .cleared_ms = 0u, .cleared = false };
    assert(!os_lin_x11_unmax_wait_done(&uw_same, false, &e_max, 1010u));
    assert(uw_same.cleared && uw_same.cleared_ms == 1010u);
    assert(!os_lin_x11_unmax_wait_done(&uw_same, false, &e_max, 1010u + OS_LIN_X11_EXTENTS_SETTLE_MS - 1u));
    assert(os_lin_x11_unmax_wait_done(&uw_same, false, &e_max, 1010u + OS_LIN_X11_EXTENTS_SETTLE_MS));

    // Unresponsive WM stops at the overall deadline.
    OsLinX11UnmaxWait uw_hang = { .before = e_max, .start_ms = 1000u, .cleared_ms = 0u, .cleared = false };
    assert(!os_lin_x11_unmax_wait_done(&uw_hang, true, &e_max, 1000u + OS_LIN_X11_UNMAX_WAIT_MS - 1u));
    assert(os_lin_x11_unmax_wait_done(&uw_hang, true, &e_max, 1000u + OS_LIN_X11_UNMAX_WAIT_MS));

    // End-to-end wm_x11_apply checks.
    unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
    unsetenv("SWAYSOCK");
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("XDG_SESSION_TYPE");
    setenv("DISPLAY", ":99", 1);
    uint64_t other_pid = (uint64_t)getpid() + 1u;

    // 1. Normal window does not enter the wait loop (single _NET_WM_STATE read).
    memset(&g_fxcb, 0, sizeof(g_fxcb));
    g_fxcb.managed_win = 0x200u;
    g_fxcb.on_prop = fx_on_prop_count_state;
    assert(switchblade_mac_window_set_frame(1u, 0x200u, other_pid, 0.0f, 0.0f, 640.0f, 1024.0f, WM_OP_SET_FRAME) == 1u);
    assert(g_fxcb.state_reads == 1);

    // 2. Maximized SSD window updates _NET_FRAME_EXTENTS from 0,0,24,0 to 5,5,29,5 on unmaximize.
    memset(&g_fxcb, 0, sizeof(g_fxcb));
    g_fxcb.managed_win = 0x200u;
    g_fxcb.state[0] = FX_ATOM_MAX_V;
    g_fxcb.state[1] = FX_ATOM_MAX_H;
    g_fxcb.nstate = 2u;
    g_fxcb.has_net_ext = true;
    g_fxcb.net_ext[2] = 24u;
    g_fxcb.on_prop = fx_on_prop_ssd_unmax;
    assert(switchblade_mac_window_set_frame(1u, 0x200u, other_pid, 0.0f, 0.0f, 640.0f, 1024.0f, WM_OP_SET_FRAME) == 1u);
    assert(g_fxcb.has_moveresize && g_fxcb.state_reads == 3);
    assert((int32_t)g_fxcb.moveresize[1] == 0 && (int32_t)g_fxcb.moveresize[2] == 0);
    assert(g_fxcb.moveresize[3] == 630u && g_fxcb.moveresize[4] == 990u);

    // 3. Maximized GTK CSD window restores _GTK_FRAME_EXTENTS after _NET_WM_STATE clears.
    memset(&g_fxcb, 0, sizeof(g_fxcb));
    g_fxcb.managed_win = 0x200u;
    g_fxcb.state[0] = FX_ATOM_MAX_V;
    g_fxcb.state[1] = FX_ATOM_MAX_H;
    g_fxcb.nstate = 2u;
    g_fxcb.has_gtk_ext = true;
    g_fxcb.on_prop = fx_on_prop_csd_lag;
    assert(switchblade_mac_window_set_frame(1u, 0x200u, other_pid, 0.0f, 0.0f, 640.0f, 1024.0f, WM_OP_SET_FRAME) == 1u);
    assert(g_fxcb.has_moveresize && g_fxcb.state_reads == 4);
    assert((int32_t)g_fxcb.moveresize[1] == -26 && (int32_t)g_fxcb.moveresize[2] == -23);
    assert(g_fxcb.moveresize[3] == 692u && g_fxcb.moveresize[4] == 1076u);

    // 4. Fullscreen GTK CSD window with _GTK_FRAME_EXTENTS initially absent restores it.
    memset(&g_fxcb, 0, sizeof(g_fxcb));
    g_fxcb.managed_win = 0x200u;
    g_fxcb.state[0] = FX_ATOM_FS;
    g_fxcb.nstate = 1u;
    g_fxcb.on_prop = fx_on_prop_csd_lag;
    assert(switchblade_mac_window_set_frame(1u, 0x200u, other_pid, 0.0f, 0.0f, 640.0f, 1024.0f, WM_OP_SET_FRAME) == 1u);
    assert(g_fxcb.has_moveresize && g_fxcb.state_reads == 4);
    assert((int32_t)g_fxcb.moveresize[1] == -26 && (int32_t)g_fxcb.moveresize[2] == -23);
    assert(g_fxcb.moveresize[3] == 692u && g_fxcb.moveresize[4] == 1076u);

    // 5. Maximized undecorated window whose extents remain zero settles and still tiles.
    memset(&g_fxcb, 0, sizeof(g_fxcb));
    g_fxcb.managed_win = 0x200u;
    g_fxcb.state[0] = FX_ATOM_MAX_H;
    g_fxcb.nstate = 1u;
    g_fxcb.on_prop = fx_on_prop_clear_only;
    assert(switchblade_mac_window_set_frame(1u, 0x200u, other_pid, 0.0f, 0.0f, 640.0f, 1024.0f, WM_OP_SET_FRAME) == 1u);
    assert(g_fxcb.has_moveresize);
    assert((int32_t)g_fxcb.moveresize[1] == 0 && (int32_t)g_fxcb.moveresize[2] == 0);
    assert(g_fxcb.moveresize[3] == 640u && g_fxcb.moveresize[4] == 1024u);

    unsetenv("DISPLAY");
}
