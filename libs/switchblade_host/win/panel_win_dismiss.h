// Included by panel_win.c: Win32 glue for the bounded Start/Search dismiss-and-claim handoff (#546).
// Keeps panel_win.c under the 800-line cap while sharing its UI-thread subclass and focus helpers.

static SbPanelDismissState g_dismiss = { 0 };
static HWND g_dismiss_hwnd = NULL;
static bool g_dismiss_timer_armed = false;

// Query global async key state (not per-thread GetKeyState, which misses key-up events while
// Start/Search owns the foreground). Includes modifiers injected by Hyperkey via SendInput.
static bool panel_any_modifier_down(void) {
    static const int k_mods[] = {
        VK_CONTROL, VK_LCONTROL, VK_RCONTROL,
        VK_MENU,    VK_LMENU,    VK_RMENU,
        VK_SHIFT,   VK_LSHIFT,   VK_RSHIFT,
        VK_LWIN,    VK_RWIN,
    };
    for (size_t i = 0u; i < sizeof(k_mods) / sizeof(k_mods[0]); i++) {
        if (((uint16_t)GetAsyncKeyState(k_mods[i]) & 0x8000u) != 0u) return true;
    }
    return false;
}

static bool panel_any_mouse_button_down(void) {
    return (((uint16_t)GetAsyncKeyState(VK_LBUTTON) & 0x8000u) != 0u) ||
           (((uint16_t)GetAsyncKeyState(VK_RBUTTON) & 0x8000u) != 0u) ||
           (((uint16_t)GetAsyncKeyState(VK_MBUTTON) & 0x8000u) != 0u);
}

static bool panel_send_dismiss_escape(void) {
    WORD scan = (WORD)MapVirtualKeyW(VK_ESCAPE, MAPVK_VK_TO_VSC);
    INPUT esc[2] = { 0 };
    esc[0].type = INPUT_KEYBOARD;
    esc[0].ki.wVk = VK_ESCAPE;
    esc[0].ki.wScan = scan;
    esc[0].ki.dwExtraInfo = (ULONG_PTR)SB_PANEL_ESC_INJECT_TAG;
    esc[1].type = INPUT_KEYBOARD;
    esc[1].ki.wVk = VK_ESCAPE;
    esc[1].ki.wScan = scan;
    esc[1].ki.dwFlags = KEYEVENTF_KEYUP;
    esc[1].ki.dwExtraInfo = (ULONG_PTR)SB_PANEL_ESC_INJECT_TAG;
    UINT sent = SendInput(2u, esc, (int)sizeof(esc[0]));
    if (sent == 1u) {
        // Best-effort release so a partial SendInput never leaves Escape stuck down.
        (void)SendInput(1u, &esc[1], (int)sizeof(esc[1]));
    }
    return sent == 2u;
}

static void panel_dismiss_finish(bool post_focus_check, bool gained_key) {
    if (g_dismiss_timer_armed && g_dismiss_hwnd && IsWindow(g_dismiss_hwnd)) {
        (void)KillTimer(g_dismiss_hwnd, SB_PANEL_DISMISS_TIMER_ID);
    }
    g_dismiss_timer_armed = false;
    g_dismiss_hwnd = NULL;
    sb_panel_dismiss_reset(&g_dismiss);
    uint64_t host = g_active_host;
    if (host == 0u) return;
    // Clear any blur_deferred armed during the refused initial show even if WM_SETFOCUS was not
    // re-sent (for example when our thread already held thread-local focus before promotion).
    if (gained_key) (void)blood_ui_post_event(host, SWITCHBLADE_EV_FOCUS, 0u, 0, 0);
    if (post_focus_check) schedule_focus_check(host);
}

static void panel_dismiss_cancel(void) {
    panel_dismiss_finish(false, false);
}

static bool panel_dismiss_suppresses_blur(ULONGLONG now_ms) {
    return sb_panel_dismiss_suppresses_blur(&g_dismiss, (uint64_t)now_ms);
}

static bool panel_dismiss_start(HWND hwnd, ULONGLONG now_ms) {
    panel_dismiss_cancel();
    if (!hwnd || hwnd != g_panel_hwnd || !IsWindow(hwnd)) return false;
    if (SetTimer(hwnd, SB_PANEL_DISMISS_TIMER_ID, SB_PANEL_DISMISS_POLL_MS, NULL) == 0u) {
        return false;
    }
    g_dismiss_hwnd = hwnd;
    g_dismiss_timer_armed = true;
    sb_panel_dismiss_begin(&g_dismiss, (uint64_t)now_ms);
    return true;
}

static void panel_dismiss_tick(HWND hwnd) {
    if (!sb_panel_dismiss_active(&g_dismiss) || hwnd != g_dismiss_hwnd) {
        if (hwnd && IsWindow(hwnd)) (void)KillTimer(hwnd, SB_PANEL_DISMISS_TIMER_ID);
        return;
    }
    bool visible = IsWindow(hwnd) != FALSE && IsWindowVisible(hwnd) != FALSE;
    HWND fg = visible ? GetForegroundWindow() : NULL;
    bool fg_is_ours = window_is_ours(fg);
    bool fg_is_shell_launcher = !fg_is_ours && is_shell_launcher_window(fg);
    bool fg_is_shell_desktop = !fg_is_ours && !fg_is_shell_launcher && is_shell_desktop_window(fg);
    SbPanelDismissInput in = {
        .now_ms = (uint64_t)GetTickCount64(),
        .panel_hwnd = (uintptr_t)hwnd,
        .fg_hwnd = (uintptr_t)fg,
        .panel_visible = visible,
        .fg_is_ours = fg_is_ours,
        .fg_is_shell_launcher = fg_is_shell_launcher,
        .fg_is_shell_desktop = fg_is_shell_desktop,
        .modifiers_down = panel_any_modifier_down(),
        .mouse_down = panel_any_mouse_button_down(),
    };
    SbPanelDismissAction act = sb_panel_dismiss_step(&g_dismiss, in);
    switch (act) {
        case SB_PANEL_DISMISS_ACT_WAIT:
            return;

        case SB_PANEL_DISMISS_ACT_SEND_ESC: {
            // Re-verify immediately before SendInput so Escape never lands on a non-Start window,
            // on our own panel, or combined with a freshly pressed modifier.
            if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
                panel_dismiss_cancel();
                return;
            }
            HWND cur_fg = GetForegroundWindow();
            if (cur_fg == hwnd) {
                panel_dismiss_finish(true, panel_ensure_keyboard_focus(hwnd));
                return;
            }
            if (panel_any_modifier_down() || window_is_ours(cur_fg) ||
                !is_shell_launcher_window(cur_fg)) {
                return;
            }
            bool ok = panel_send_dismiss_escape();
            if (!sb_panel_dismiss_active(&g_dismiss) || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
                panel_dismiss_cancel();
                return;
            }
            if (!sb_panel_dismiss_note_esc(&g_dismiss, ok, (uint64_t)GetTickCount64())) {
                panel_dismiss_finish(true, false);
            }
            return;
        }

        case SB_PANEL_DISMISS_ACT_CLAIM: {
            panel_force_foreground(hwnd, fg, fg_is_shell_launcher);
            if (!sb_panel_dismiss_active(&g_dismiss) || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
                panel_dismiss_cancel();
                return;
            }
            bool claimed = panel_ensure_keyboard_focus(hwnd);
            if (!sb_panel_dismiss_note_claim(&g_dismiss, claimed, (uint64_t)GetTickCount64())) {
                panel_dismiss_finish(true, claimed);
            }
            return;
        }

        case SB_PANEL_DISMISS_ACT_DONE: {
            if (!visible) {
                panel_dismiss_cancel();
                return;
            }
            bool gained = (fg == hwnd) && panel_ensure_keyboard_focus(hwnd);
            panel_dismiss_finish(true, gained);
            return;
        }

        case SB_PANEL_DISMISS_ACT_NONE:
        default:
            panel_dismiss_cancel();
            return;
    }
}
