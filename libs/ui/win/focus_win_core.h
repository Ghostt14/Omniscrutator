// Pure Windows keyboard-focus predicates shared by libs/ui/win/shell_win.c and
// libs/switchblade_host/win/panel_win.c. No Win32 headers so unit tests run on any host.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool on_owner_thread;
    bool non_activating;
    bool hidden;
    bool visible;
    bool minimized;
    bool enabled;
    bool is_foreground;
    bool other_thread_window_active;
    bool has_focus;
} UiWinFocusState;

// True when `hwnd` owns both the desktop foreground and its UI thread's keyboard focus.
// A foreground window whose UI thread has hwndFocus == NULL (for example after AttachThreadInput
// detach or a skipped WM_ACTIVATE) is visible and active yet drops typed keystrokes.
static inline bool ui_win_has_key_focus(uintptr_t hwnd, uintptr_t fg_hwnd, uintptr_t focus_hwnd) {
    return hwnd != 0u && fg_hwnd == hwnd && focus_hwnd == hwnd;
}

// True when the owning UI thread should call SetFocus(hwnd) to attach keyboard input to a shown,
// foreground window that does not currently hold focus. Never claims focus off-thread, for
// non-activating/hidden/minimized/disabled windows, while another window is foreground, or while
// a different window on the same thread is active.
static inline bool ui_win_should_claim_focus(UiWinFocusState st) {
    if (!st.on_owner_thread || st.non_activating) return false;
    if (st.hidden || !st.visible || st.minimized || !st.enabled) return false;
    if (!st.is_foreground || st.other_thread_window_active) return false;
    return !st.has_focus;
}

// True when a WM_ACTIVATE message represents an activating, non-minimized transition
// (WA_ACTIVE == 1 or WA_CLICKACTIVE == 2, never WA_INACTIVE == 0).
static inline bool ui_win_wm_activate_wants_focus(uint16_t state, uint16_t minimized_flag) {
    return (state == 1u || state == 2u) && minimized_flag == 0u;
}

// True when a panel key-focus retry may call SetForegroundWindow(hwnd) over `fg_hwnd`.
// Only activate when no window is foreground, over the window the panel was summoned over, or
// over one of our own windows; never steal foreground from an unrelated app the user switched to.
static inline bool ui_win_may_reassert_foreground(uintptr_t hwnd, uintptr_t fg_hwnd,
                                                  uintptr_t show_fg_hwnd, bool fg_is_ours) {
    if (hwnd == 0u || fg_hwnd == hwnd) return false;
    return fg_hwnd == 0u || fg_hwnd == show_fg_hwnd || fg_is_ours;
}
