// Pure C23 helpers for Windows panel DWM backdrop decoding and fallback.
// Kept free of Windows headers so unit tests run on any host.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "../../ui/win/focus_win_core.h"

// Matches DWM_SYSTEMBACKDROP_TYPE and DWM_WINDOW_CORNER_PREFERENCE values.
enum {
    SB_PANEL_BACKDROP_NONE = 1,
    SB_PANEL_BACKDROP_MAINWINDOW = 2,
    SB_PANEL_BACKDROP_TRANSIENTWINDOW = 3,
    SB_PANEL_BACKDROP_TABBEDWINDOW = 4,
    SB_PANEL_CORNER_DONOTROUND = 1,
    SB_PANEL_CORNER_ROUND = 2,
};

typedef struct {
    int corner;
    int frame_margin; // -1 extends DWM frame across the client area; 0 keeps it unextended.
} SbPanelBackdropFrame;

// Matches GLASS_KNOBS_LIGHT_BIT (src/ui/glass.blood) and KNOB_LIGHT_APPEARANCE_BIT.
#define SB_PANEL_KNOB_LIGHT_APPEARANCE_BIT 0x400u

// True when Switchblade's effective panel appearance is Light (preset_id bit 10).
static inline bool sb_panel_decode_light_appearance(uint32_t preset_id) {
    return (preset_id & SB_PANEL_KNOB_LIGHT_APPEARANCE_BIT) != 0u;
}

// Decode preset_id bits 14..16 (0 Auto, 1 Mica, 2 Acrylic, 3 Tabbed, 4 None).
// Returns false for unknown modes so callers leave the window unchanged.
static inline bool sb_panel_decode_backdrop(uint32_t preset_id, int *out_backdrop) {
    if (!out_backdrop) return false;
    switch ((preset_id >> 14) & 7u) {
        case 0u: *out_backdrop = SB_PANEL_BACKDROP_NONE; return true;
        case 1u: *out_backdrop = SB_PANEL_BACKDROP_MAINWINDOW; return true;
        case 2u: *out_backdrop = SB_PANEL_BACKDROP_TRANSIENTWINDOW; return true;
        case 3u: *out_backdrop = SB_PANEL_BACKDROP_TABBEDWINDOW; return true;
        case 4u: *out_backdrop = SB_PANEL_BACKDROP_NONE; return true;
        default: return false;
    }
}

// Choose DWM corner preference and frame margin after DWMWA_SYSTEMBACKDROP_TYPE returns.
// When the attribute fails (for example E_INVALIDARG on Windows 10 or Windows 11 21H2),
// keep margins at 0 and avoid forcing DWM's 8 px corner box over the panel's own backing.
static inline SbPanelBackdropFrame sb_panel_backdrop_frame(int backdrop, bool backdrop_ok) {
    bool active = backdrop_ok && backdrop != SB_PANEL_BACKDROP_NONE;
    return (SbPanelBackdropFrame){
        .corner = active ? SB_PANEL_CORNER_ROUND : SB_PANEL_CORNER_DONOTROUND,
        .frame_margin = active ? -1 : 0,
    };
}

static inline char sb_panel_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static inline bool sb_panel_ascii_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (sb_panel_ascii_lower(*a) != sb_panel_ascii_lower(*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

// True for Windows 10/11 Start menu and Search flyout host executables (basename only).
static inline bool sb_panel_is_shell_launcher_exe(const char *exe_basename) {
    return sb_panel_ascii_eq_ci(exe_basename, "StartMenuExperienceHost.exe") ||
           sb_panel_ascii_eq_ci(exe_basename, "SearchHost.exe") ||
           sb_panel_ascii_eq_ci(exe_basename, "SearchApp.exe");
}

typedef struct {
    uintptr_t hwnd;
    uintptr_t fg_hwnd;
    uintptr_t show_fg_hwnd;
    bool fg_is_ours;
    bool show_fg_is_shell_launcher;
    bool fg_is_shell_handoff;
} SbPanelReassertState;

// True when the panel's single post-show key retry may claim foreground over `fg_hwnd`.
// Extends ui_win_may_reassert_foreground for summons made while Start/Search was open: Windows
// can hand foreground between StartMenuExperienceHost, SearchHost/SearchApp, and the taskbar or
// desktop while the flyout reacts or dismisses. Never steals focus from an unrelated user app,
// and never pulls focus back if the user summoned over a normal app and then clicked Start/tray.
static inline bool sb_panel_may_reassert_foreground(SbPanelReassertState st) {
    if (ui_win_may_reassert_foreground(st.hwnd, st.fg_hwnd, st.show_fg_hwnd, st.fg_is_ours)) {
        return true;
    }
    if (st.hwnd == 0u || st.fg_hwnd == st.hwnd) return false;
    return st.show_fg_is_shell_launcher && st.fg_is_shell_handoff;
}

typedef struct {
    bool suppressed;
    uintptr_t prev_hwnd;
    bool prev_is_valid;
    bool prev_is_ours;
    bool prev_is_shell_launcher;
    uintptr_t cur_fg;
    uintptr_t panel_hwnd;
    bool cur_fg_is_ours;
} SbPanelRestoreState;

// True when hiding the panel should restore foreground to the window it was summoned over.
// Skips Start/Search flyout hosts because Windows keeps their windows alive and cloaked after
// dismissal; restoring them would hand focus back to a hidden shell flyout.
static inline bool sb_panel_should_restore_foreground(SbPanelRestoreState st) {
    if (st.suppressed || st.prev_hwnd == 0u || !st.prev_is_valid) return false;
    if (st.prev_is_ours || st.prev_is_shell_launcher) return false;
    return st.cur_fg == 0u || st.cur_fg == st.panel_hwnd || st.cur_fg_is_ours;
}

// Bounded, non-blocking Start/Search dismiss-and-claim state machine (#546).
// Windows 11 refuses SetForegroundWindow while StartMenuExperienceHost/SearchHost/SearchApp is
// foreground; dismissing it with a single bare VK_ESCAPE after all modifiers are released and
// waiting until it leaves foreground lets the panel take focus reliably.
enum {
    SB_PANEL_DISMISS_POLL_MS = 12u,
    SB_PANEL_DISMISS_MOD_WAIT_MS = 400u,
    SB_PANEL_DISMISS_CLOSE_WAIT_MS = 300u,
};

// Dedicated SendInput dwExtraInfo sentinel ("SBES") for the dismiss Escape. Distinct from
// UI_WIN_INJECT_TAG so panel_wndproc can drop a racing self-delivered dismiss Escape without
// swallowing Hyperkey's quick-tap Escape; keys_win.c ignores all LLKHF_INJECTED events.
#define SB_PANEL_ESC_INJECT_TAG 0x53424553u

typedef enum {
    SB_PANEL_DISMISS_IDLE = 0,
    SB_PANEL_DISMISS_WAIT_MODS = 1,
    SB_PANEL_DISMISS_WAIT_CLOSE = 2,
    SB_PANEL_DISMISS_CLAIMING = 3,
} SbPanelDismissPhase;

typedef enum {
    SB_PANEL_DISMISS_ACT_NONE = 0,
    SB_PANEL_DISMISS_ACT_WAIT = 1,
    SB_PANEL_DISMISS_ACT_SEND_ESC = 2,
    SB_PANEL_DISMISS_ACT_CLAIM = 3,
    SB_PANEL_DISMISS_ACT_DONE = 4,
} SbPanelDismissAction;

typedef struct {
    SbPanelDismissPhase phase;
    uint64_t deadline_ms;
    uintptr_t handoff_hwnd; // First non-shell foreign window restored when Start/Search closes.
    bool esc_sent;          // Monotonic per summon: VK_ESCAPE is attempted at most once.
    bool tried_direct;      // True once a direct (no-Escape) foreground claim was attempted.
} SbPanelDismissState;

typedef struct {
    uint64_t now_ms;
    uintptr_t panel_hwnd;
    uintptr_t fg_hwnd;
    bool panel_visible;
    bool fg_is_ours;
    bool fg_is_shell_launcher;
    bool fg_is_shell_desktop;
    bool modifiers_down;
    bool mouse_down;
} SbPanelDismissInput;

static inline uint64_t sb_panel_add_sat_u64(uint64_t a, uint64_t b) {
    return (UINT64_MAX - a < b) ? UINT64_MAX : (a + b);
}

static inline bool sb_panel_dismiss_active(const SbPanelDismissState *st) {
    return st && st->phase != SB_PANEL_DISMISS_IDLE;
}

// True while a bounded dismiss-and-claim handoff is still inside its deadline, so a stalled
// timer can never leave blur suppressed indefinitely.
static inline bool sb_panel_dismiss_suppresses_blur(const SbPanelDismissState *st, uint64_t now_ms) {
    return sb_panel_dismiss_active(st) && now_ms < st->deadline_ms;
}

static inline void sb_panel_dismiss_reset(SbPanelDismissState *st) {
    if (!st) return;
    *st = (SbPanelDismissState){ 0 };
}

static inline void sb_panel_dismiss_begin(SbPanelDismissState *st, uint64_t now_ms) {
    if (!st) return;
    *st = (SbPanelDismissState){
        .phase = SB_PANEL_DISMISS_WAIT_MODS,
        .deadline_ms = sb_panel_add_sat_u64(now_ms, SB_PANEL_DISMISS_MOD_WAIT_MS),
        .handoff_hwnd = 0u,
        .esc_sent = false,
        .tried_direct = false,
    };
}

static inline SbPanelDismissAction sb_panel_dismiss_step(SbPanelDismissState *st,
                                                        SbPanelDismissInput in) {
    if (!st || st->phase == SB_PANEL_DISMISS_IDLE) return SB_PANEL_DISMISS_ACT_NONE;
    if (!in.panel_visible || in.panel_hwnd == 0u || in.fg_hwnd == in.panel_hwnd) {
        sb_panel_dismiss_reset(st);
        return SB_PANEL_DISMISS_ACT_DONE;
    }
    bool fg_is_neutral = (in.fg_hwnd == 0u) || in.fg_is_ours || in.fg_is_shell_desktop;

    switch (st->phase) {
        case SB_PANEL_DISMISS_WAIT_MODS:
            if (in.fg_is_shell_launcher) {
                if (in.now_ms >= st->deadline_ms || st->esc_sent) {
                    sb_panel_dismiss_reset(st);
                    return SB_PANEL_DISMISS_ACT_DONE;
                }
                if (!st->tried_direct) {
                    st->tried_direct = true;
                    return SB_PANEL_DISMISS_ACT_CLAIM;
                }
                return in.modifiers_down ? SB_PANEL_DISMISS_ACT_WAIT
                                         : SB_PANEL_DISMISS_ACT_SEND_ESC;
            }
            if (fg_is_neutral) {
                st->phase = SB_PANEL_DISMISS_CLAIMING;
                st->deadline_ms = sb_panel_add_sat_u64(in.now_ms, SB_PANEL_DISMISS_CLOSE_WAIT_MS);
                st->handoff_hwnd = 0u;
                return SB_PANEL_DISMISS_ACT_CLAIM;
            }
            // A normal app took foreground before Escape was sent; never send Escape or steal focus.
            sb_panel_dismiss_reset(st);
            return SB_PANEL_DISMISS_ACT_DONE;

        case SB_PANEL_DISMISS_WAIT_CLOSE:
            if (in.fg_is_shell_launcher) {
                if (in.now_ms >= st->deadline_ms) {
                    sb_panel_dismiss_reset(st);
                    return SB_PANEL_DISMISS_ACT_DONE;
                }
                return SB_PANEL_DISMISS_ACT_WAIT;
            }
            if (fg_is_neutral) {
                st->phase = SB_PANEL_DISMISS_CLAIMING;
                st->handoff_hwnd = 0u;
                return SB_PANEL_DISMISS_ACT_CLAIM;
            }
            if (in.mouse_down) {
                sb_panel_dismiss_reset(st);
                return SB_PANEL_DISMISS_ACT_DONE;
            }
            // Closing Start/Search returns foreground to the previous window behind it; allow
            // claiming over that single handoff window, not a different app clicked afterward.
            st->phase = SB_PANEL_DISMISS_CLAIMING;
            st->handoff_hwnd = in.fg_hwnd;
            return SB_PANEL_DISMISS_ACT_CLAIM;

        case SB_PANEL_DISMISS_CLAIMING:
            if (in.now_ms >= st->deadline_ms || in.fg_is_shell_launcher) {
                sb_panel_dismiss_reset(st);
                return SB_PANEL_DISMISS_ACT_DONE;
            }
            if (fg_is_neutral) return SB_PANEL_DISMISS_ACT_CLAIM;
            if (in.mouse_down) {
                sb_panel_dismiss_reset(st);
                return SB_PANEL_DISMISS_ACT_DONE;
            }
            if (st->handoff_hwnd == 0u && st->esc_sent) {
                st->handoff_hwnd = in.fg_hwnd;
                return SB_PANEL_DISMISS_ACT_CLAIM;
            }
            if (in.fg_hwnd == st->handoff_hwnd) return SB_PANEL_DISMISS_ACT_CLAIM;
            sb_panel_dismiss_reset(st);
            return SB_PANEL_DISMISS_ACT_DONE;

        case SB_PANEL_DISMISS_IDLE:
        default:
            return SB_PANEL_DISMISS_ACT_NONE;
    }
}

// Record the result of ACT_SEND_ESC. `sent_ok` is true only when both VK_ESCAPE down and up were
// accepted by SendInput. Returns true while the dismiss timer should remain armed.
static inline bool sb_panel_dismiss_note_esc(SbPanelDismissState *st, bool sent_ok,
                                             uint64_t now_ms) {
    if (!st || st->phase != SB_PANEL_DISMISS_WAIT_MODS) return false;
    if (!sent_ok) {
        sb_panel_dismiss_reset(st);
        return false;
    }
    st->esc_sent = true;
    st->phase = SB_PANEL_DISMISS_WAIT_CLOSE;
    st->deadline_ms = sb_panel_add_sat_u64(now_ms, SB_PANEL_DISMISS_CLOSE_WAIT_MS);
    return true;
}

// Record the result of ACT_CLAIM. Returns true while the dismiss timer should remain armed.
static inline bool sb_panel_dismiss_note_claim(SbPanelDismissState *st, bool claimed,
                                               uint64_t now_ms) {
    if (!st || st->phase == SB_PANEL_DISMISS_IDLE) return false;
    if (claimed || (st->phase == SB_PANEL_DISMISS_CLAIMING && now_ms >= st->deadline_ms)) {
        sb_panel_dismiss_reset(st);
        return false;
    }
    return true;
}
