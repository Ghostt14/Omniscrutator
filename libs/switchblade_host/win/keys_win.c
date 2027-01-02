// Windows shortcut hooks: Hyperkey, Alt+Tab switcher, Copilot key, double-tap summon, and recorder.
//
// One WH_KEYBOARD_LL hook serves all five features and exists only while at least one is on:
// - Hyperkey turns Caps Lock (or Left/Right Ctrl, Alt, or Shift) into Ctrl+Alt+Win (optionally +Shift).
//   Its own key is swallowed; pressing it injects the missing modifiers so the chord
//   reaches the focused app, and releasing the Hyper key lifts them again. A quick tap can send
//   Escape or toggle Caps Lock. Nothing is logged.
// - The app switcher is off by default. When the user turns it on, plain Alt+Tab and Alt+Shift+Tab
//   are swallowed and posted to the Blood loop as SWITCHBLADE_MENU_CMD_TAB_*; Alt release commits,
//   Escape cancels. Ctrl+Alt+Tab and every other shortcut pass through untouched, and the hook is
//   removed entirely when the setting is off again.
// - The Copilot key (Win+Shift+F23) is off by default. Windows reserves it from RegisterHotKey
//   (error 1409), so when selected as the Summon Hotkey, only VK_F23 down/up is swallowed while
//   Win+Shift are held; a mask key suppresses the Start menu on Win release, Win and Shift pass
//   through so neither can stick, and SWITCHBLADE_EV_HOTKEY toggles Switchblade on key-down.
// - Double-tap modifier summon (Ctrl, Alt, or Shift) is off by default. It never swallows any key;
//   a companion WH_MOUSE_LL hook is installed only while active so modifier+click cancels the tap.
//
// Low-level hooks do not see input aimed at higher-integrity (elevated) processes, so these features
// follow the same limitation as other non-elevated Windows shortcut helpers.
#define WIN32_LEAN_AND_MEAN 1
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "keys_win_core.h"
#include "../../ui/win/shortcut_win_core.h"
#include "switchblade_abi.h"

_Static_assert(SB_WIN_VK_SHIFT == VK_SHIFT && SB_WIN_VK_CONTROL == VK_CONTROL
               && SB_WIN_VK_MENU == VK_MENU && SB_WIN_VK_CAPITAL == VK_CAPITAL && SB_WIN_VK_ESCAPE == VK_ESCAPE
               && SB_WIN_VK_L == 'L' && SB_WIN_VK_LWIN == VK_LWIN
               && SB_WIN_VK_RWIN == VK_RWIN && SB_WIN_VK_F23 == VK_F23
               && SB_WIN_VK_LSHIFT == VK_LSHIFT && SB_WIN_VK_RSHIFT == VK_RSHIFT
               && SB_WIN_VK_LCONTROL == VK_LCONTROL && SB_WIN_VK_RCONTROL == VK_RCONTROL
               && SB_WIN_VK_LMENU == VK_LMENU && SB_WIN_VK_RMENU == VK_RMENU,
               "SB_WIN_VK_* must match Win32 VK_*");

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern void *ui_win_hwnd_for_host(uint64_t host);
extern uint64_t blood_win_set_recorder_active(uint64_t host, uint64_t enabled);
extern uint64_t blood_win_post_recorder_win(uint64_t host, uint32_t held);
extern uint64_t blood_win_post_recorder_key(uint64_t host, uint32_t vk, uint32_t scan,
                                            uint32_t extended, uint32_t mods, uint32_t down,
                                            uint32_t repeat);

#define SB_HK_QUICK_MASK 3u
#define SB_HK_KEY_OFFSET 4u
#define SB_HK_KEY_MASK 15u
#define SB_HK_QUICK_ESCAPE 1u
#define SB_HK_QUICK_CAPS 2u
#define SB_HK_QUICK_NS 1000000000ull

#define SB_HK_MSG_RESET_HYPER (WM_APP + 21)
#define SB_HK_MSG_RESET_CMD_TAB (WM_APP + 22)
#define SB_HK_MSG_RESET_COPILOT (WM_APP + 23)
#define SB_HK_MSG_RESET_DOUBLE_TAP (WM_APP + 24)
#define SB_HK_MSG_SYNC_MOUSE (WM_APP + 25)
#define SB_HK_MSG_RESET_RECORDER (WM_APP + 26)
#define SB_HK_MSG_DEACTIVATE_RECORDER (WM_APP + 27)
#define SB_HK_MSG_RESET_OVERRIDE (WM_APP + 28)
#define SB_HK_HOTKEY_TOGGLE 1

#define SB_HK_MOD_CTRL 1u
#define SB_HK_MOD_ALT 2u
#define SB_HK_MOD_WIN 4u
#define SB_HK_MOD_SHIFT 8u

// Unassigned virtual key and injection tag shared with shell_win.c's WM_HOTKEY Alt mask.
#define SB_HK_MASK_VK UI_WIN_MASK_VK
#define SB_HK_INJECT_TAG ((ULONG_PTR)UI_WIN_INJECT_TAG)

static SRWLOCK g_hk_lock = SRWLOCK_INIT;
static SRWLOCK g_hk_lifecycle = SRWLOCK_INIT;

static HANDLE g_hk_thread;
static DWORD g_hk_thread_id;
static HANDLE g_hk_ready;
static bool g_hk_atexit;
static HHOOK g_hk_hook;
static HHOOK g_hk_mouse_hook;

void switchblade_win_keys_shutdown(void);
static uint64_t g_hk_host;
static bool g_hk_hyper_on;
static bool g_hk_cmd_tab_on;
static bool g_hk_copilot_on;
static bool g_hk_recorder_on;
static HWND g_hk_recorder_hwnd;
static SbDoubleTapMap g_hk_double_tap_map;
static SbWinOverrideMap g_hk_overrides;
static uint32_t g_hk_hyper_shift;
static uint32_t g_hk_hyper_quick;
static uint32_t g_hk_hyper_key;

// Hook-thread-only state. Reset messages let the UI thread clear a held key before stopping.
static bool h_hyper_held;
static bool h_hyper_chorded;
static ULONGLONG h_hyper_down_ms;
static uint32_t h_mods_down;
static bool h_cmd_tab_active;
static bool h_tab_down;
static SbCopilotState h_copilot;
static SbDoubleTapBank h_double_tap;
static SbWinRecorderState h_recorder;
static SbWinOverrideState h_override;

typedef struct {
    bool on;
    bool cmd_tab;
    bool copilot;
    bool recorder;
    HWND recorder_hwnd;
    SbDoubleTapMap double_tap_map;
    SbWinOverrideMap overrides;
    uint32_t shift;
    uint32_t quick;
    uint32_t key;
    uint64_t host;
} HkConfig;

static HkConfig hk_config(void) {
    HkConfig c;
    AcquireSRWLockShared(&g_hk_lock);
    c.on = g_hk_hyper_on;
    c.cmd_tab = g_hk_cmd_tab_on;
    c.copilot = g_hk_copilot_on;
    c.recorder = g_hk_recorder_on;
    c.recorder_hwnd = g_hk_recorder_hwnd;
    c.double_tap_map = g_hk_double_tap_map;
    c.overrides = g_hk_overrides;
    c.shift = g_hk_hyper_shift;
    c.quick = g_hk_hyper_quick;
    c.key = g_hk_hyper_key;
    c.host = g_hk_host;
    ReleaseSRWLockShared(&g_hk_lock);
    return c;
}

static bool hk_phys_down(WORD vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static bool hk_is_extended(WORD vk) {
    return vk == VK_LWIN || vk == VK_RWIN || vk == VK_RMENU || vk == VK_RCONTROL;
}

static bool hk_is_modifier(DWORD vk) {
    return vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT
        || vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL
        || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU
        || vk == VK_LWIN || vk == VK_RWIN;
}

static void hk_send(WORD vk, bool up) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0u) | (hk_is_extended(vk) ? KEYEVENTF_EXTENDEDKEY : 0u);
    in.ki.dwExtraInfo = SB_HK_INJECT_TAG;
    (void)SendInput(1u, &in, sizeof(in));
}

static void hk_send_mask(void) {
    hk_send(SB_HK_MASK_VK, false);
    hk_send(SB_HK_MASK_VK, true);
}

static WORD hk_mod_vk(uint32_t bit) {
    if (bit == SB_HK_MOD_CTRL) return VK_LCONTROL;
    if (bit == SB_HK_MOD_ALT) return VK_LMENU;
    if (bit == SB_HK_MOD_WIN) return VK_LWIN;
    return VK_LSHIFT;
}

// Inject the modifiers the chord needs unless that physical key already provides them.
static void hk_ensure_mods(uint32_t shift) {
    uint32_t want = SB_HK_MOD_CTRL | SB_HK_MOD_ALT | SB_HK_MOD_WIN;
    if (shift != 0u) want |= SB_HK_MOD_SHIFT;
    for (uint32_t bit = 1u; bit <= SB_HK_MOD_SHIFT; bit <<= 1u) {
        if ((want & bit) == 0u || (h_mods_down & bit) != 0u) continue;
        WORD vk = hk_mod_vk(bit);
        if (!hk_phys_down(vk)) {
            hk_send(vk, false);
            h_mods_down |= bit;
        }
    }
}

static void hk_release_mods(bool chorded) {
    if (!chorded && (h_mods_down & (SB_HK_MOD_ALT | SB_HK_MOD_WIN)) != 0u) {
        hk_send_mask();
    }
    for (uint32_t bit = SB_HK_MOD_SHIFT; bit; bit >>= 1u) {
        if ((h_mods_down & bit) != 0u) hk_send(hk_mod_vk(bit), true);
    }
    h_mods_down = 0u;
}

static void hk_reset_hyper(void) {
    bool chorded = h_hyper_chorded;
    h_hyper_held = false;
    h_hyper_chorded = false;
    hk_release_mods(chorded);
}

static void hk_reset_cmd_tab(void) {
    h_cmd_tab_active = false;
    h_tab_down = false;
}

static void hk_reset_copilot(void) {
    sb_copilot_reset(&h_copilot);
}

static void hk_reset_double_tap(void) {
    sb_double_tap_bank_reset(&h_double_tap);
}

static void hk_reset_recorder(bool full) {
    bool was_held = full ? sb_win_recorder_win_held(&h_recorder)
                         : sb_win_recorder_deactivate(&h_recorder);
    if (full) sb_win_recorder_reset(&h_recorder);
    if (was_held) {
        HkConfig c = hk_config();
        if (c.host != 0u) (void)blood_win_post_recorder_win(c.host, 0u);
    }
}

static bool hk_other_side_down(DWORD vk) {
    switch (vk) {
    case VK_LCONTROL: return hk_phys_down(VK_RCONTROL);
    case VK_RCONTROL: return hk_phys_down(VK_LCONTROL);
    case VK_LMENU:    return hk_phys_down(VK_RMENU);
    case VK_RMENU:    return hk_phys_down(VK_LMENU);
    case VK_LSHIFT:   return hk_phys_down(VK_RSHIFT);
    case VK_RSHIFT:   return hk_phys_down(VK_LSHIFT);
    case VK_LWIN:     return hk_phys_down(VK_RWIN);
    case VK_RWIN:     return hk_phys_down(VK_LWIN);
    default:          return false;
    }
}

static uint32_t hk_other_mods_down(uint32_t exclude_bit) {
    uint32_t m = 0u;
    if (exclude_bit != SB_WIN_MOD_CMD
        && (hk_phys_down(VK_CONTROL) || hk_phys_down(VK_LCONTROL) || hk_phys_down(VK_RCONTROL))) {
        m |= SB_WIN_MOD_CMD;
    }
    if (exclude_bit != SB_WIN_MOD_SHIFT
        && (hk_phys_down(VK_SHIFT) || hk_phys_down(VK_LSHIFT) || hk_phys_down(VK_RSHIFT))) {
        m |= SB_WIN_MOD_SHIFT;
    }
    if (exclude_bit != SB_WIN_MOD_ALT
        && (hk_phys_down(VK_MENU) || hk_phys_down(VK_LMENU) || hk_phys_down(VK_RMENU))) {
        m |= SB_WIN_MOD_ALT;
    }
    if (exclude_bit != SB_WIN_MOD_CTRL
        && (hk_phys_down(VK_LWIN) || hk_phys_down(VK_RWIN))) {
        m |= SB_WIN_MOD_CTRL;
    }
    return m;
}

static bool hk_mouse_down(void) {
    return hk_phys_down(VK_LBUTTON) || hk_phys_down(VK_RBUTTON) || hk_phys_down(VK_MBUTTON)
        || hk_phys_down(VK_XBUTTON1) || hk_phys_down(VK_XBUTTON2);
}

static LRESULT CALLBACK hk_mouse_proc(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0 && (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN
                      || wp == WM_MBUTTONDOWN || wp == WM_XBUTTONDOWN)) {
        sb_double_tap_bank_cancel(&h_double_tap);
    }
    return CallNextHookEx(g_hk_mouse_hook, code, wp, lp);
}

static void hk_sync_mouse_hook(void) {
    HkConfig c = hk_config();
    bool want = sb_double_tap_map_mask(&c.double_tap_map) != 0u;
    if (want && !g_hk_mouse_hook) {
        g_hk_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, hk_mouse_proc, GetModuleHandleW(NULL), 0u);
    } else if (!want && g_hk_mouse_hook) {
        (void)UnhookWindowsHookEx(g_hk_mouse_hook);
        g_hk_mouse_hook = NULL;
    }
}

static WORD hk_hyper_vk(uint32_t key) {
    return (WORD)sb_win_hyper_vk(key);
}

static void hk_quick_action(uint32_t quick) {
    if (quick == SB_HK_QUICK_ESCAPE) {
        hk_send(VK_ESCAPE, false);
        hk_send(VK_ESCAPE, true);
    } else if (quick == SB_HK_QUICK_CAPS) {
        hk_send(VK_CAPITAL, false);
        hk_send(VK_CAPITAL, true);
    }
}

static void hk_post(uint64_t host, int64_t menu) {
    if (host != 0u) (void)blood_ui_post_event(host, SWITCHBLADE_EV_MENU, 0u, menu, 0);
}

static bool hk_step_override(const HkConfig *c, const KBDLLHOOKSTRUCT *k, bool down);
static LRESULT CALLBACK hk_proc(int code, WPARAM wp, LPARAM lp) {
    if (code < 0) return CallNextHookEx(g_hk_hook, code, wp, lp);
    if (wp != WM_KEYDOWN && wp != WM_KEYUP && wp != WM_SYSKEYDOWN && wp != WM_SYSKEYUP) {
        return CallNextHookEx(g_hk_hook, code, wp, lp);
    }
    const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
    if (!k || (k->flags & LLKHF_INJECTED) != 0u || k->dwExtraInfo == SB_HK_INJECT_TAG) {
        sb_double_tap_bank_cancel(&h_double_tap);
        return CallNextHookEx(g_hk_hook, code, wp, lp);
    }

    bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
    HkConfig c = hk_config();

    bool rec_focused = c.recorder && c.recorder_hwnd != NULL
        && GetForegroundWindow() == c.recorder_hwnd;

    if (rec_focused) {
        sb_double_tap_bank_reset(&h_double_tap);
    } else if (sb_double_tap_map_mask(&c.double_tap_map) != 0u) {
        uint32_t vk_mod = sb_win_vk_mod_bit(k->vkCode);
        SbWinDoubleTapEvent dev = {
            .vk = k->vkCode,
            .down = down,
            .injected = false,
            .hyper_held = h_hyper_held,
            .is_hyper_key = c.on && k->vkCode == hk_hyper_vk(c.key),
            .mouse_down = vk_mod != 0u && hk_mouse_down(),
            .other_side_down = vk_mod != 0u && hk_other_side_down(k->vkCode),
            .other_mods = vk_mod != 0u ? hk_other_mods_down(vk_mod) : 0u,
            .now_ms = (uint64_t)GetTickCount64(),
        };
        uint32_t fired = sb_win_double_tap_bank_step(&h_double_tap, &c.double_tap_map, dev);
        if (fired != 0u && c.host != 0u) {
            (void)blood_ui_post_event(c.host, SWITCHBLADE_EV_HOTKEY, 0u, (int64_t)fired, 0);
        }
    }

    if (c.copilot && k->vkCode == VK_F23) {
        bool rec_win = sb_win_recorder_win_held(&h_recorder);
        SbCopilotEvent ev = {
            .vk = k->vkCode,
            .down = down,
            .injected = false,
            .win_down = rec_win || hk_phys_down(VK_LWIN) || hk_phys_down(VK_RWIN),
            .shift_down = hk_phys_down(VK_SHIFT) || hk_phys_down(VK_LSHIFT) || hk_phys_down(VK_RSHIFT),
            .ctrl_down = hk_phys_down(VK_CONTROL) || hk_phys_down(VK_LCONTROL) || hk_phys_down(VK_RCONTROL),
            .alt_down = (k->flags & LLKHF_ALTDOWN) != 0u || hk_phys_down(VK_MENU)
                || hk_phys_down(VK_LMENU) || hk_phys_down(VK_RMENU),
            .hyper_held = h_hyper_held,
        };
        SbCopilotAction act = sb_copilot_step(&h_copilot, true, ev);
        if (act.send_mask && !rec_win) hk_send_mask();
        if (act.toggle && c.host != 0u) {
            (void)blood_ui_post_event(c.host, SWITCHBLADE_EV_HOTKEY, 0u, SB_HK_HOTKEY_TOGGLE, 0);
        }
        if (act.swallow) return 1;
    }

    if (c.recorder || sb_win_recorder_has_pending(&h_recorder)) {
        bool is_win = k->vkCode == VK_LWIN || k->vkCode == VK_RWIN;
        SbWinRecorderEvent rev = {
            .vk = k->vkCode,
            .down = down,
            .injected = false,
            .focused = rec_focused,
            .is_hyper_key = c.on && k->vkCode == hk_hyper_vk(c.key),
            .os_key_down = is_win && down && hk_phys_down((WORD)k->vkCode),
            .other_mods = hk_other_mods_down(SB_WIN_MOD_CTRL),
        };
        if ((k->flags & LLKHF_ALTDOWN) != 0u) rev.other_mods |= SB_WIN_MOD_ALT;
        SbWinRecorderAction ract = sb_win_recorder_step(&h_recorder, c.recorder, rev);
        if (ract.emit_mods && c.host != 0u) {
            (void)blood_win_post_recorder_win(c.host, ract.win_held ? 1u : 0u);
        }
        if (ract.emit_key && c.host != 0u) {
            (void)blood_win_post_recorder_key(
                c.host, k->vkCode, k->scanCode,
                (k->flags & LLKHF_EXTENDED) != 0u ? 1u : 0u,
                ract.mods, ract.key_down ? 1u : 0u, ract.repeat ? 1u : 0u);
        }
        if (ract.swallow) return 1;
    }
    if (hk_step_override(&c, k, down)) return 1;

    if (c.cmd_tab) {
        if (down && k->vkCode == VK_TAB) {
            bool alt = (k->flags & LLKHF_ALTDOWN) != 0u || hk_phys_down(VK_MENU);
            bool ctrl = hk_phys_down(VK_CONTROL);
            bool win = hk_phys_down(VK_LWIN) || hk_phys_down(VK_RWIN);
            if (alt && !ctrl && !win && !h_hyper_held) {
                bool shift = hk_phys_down(VK_SHIFT);
                h_cmd_tab_active = true;
                h_tab_down = true;
                hk_post(c.host, shift ? SWITCHBLADE_MENU_CMD_TAB_PREV : SWITCHBLADE_MENU_CMD_TAB_NEXT);
                return 1;
            }
        } else if (!down && k->vkCode == VK_TAB && h_tab_down) {
            h_tab_down = false;
            return 1;
        } else if (down && k->vkCode == VK_ESCAPE && h_cmd_tab_active) {
            h_cmd_tab_active = false;
            h_tab_down = false;
            hk_send_mask();
            hk_post(c.host, SWITCHBLADE_MENU_CMD_TAB_CANCEL);
            return 1;
        } else if (!down && (k->vkCode == VK_MENU || k->vkCode == VK_LMENU || k->vkCode == VK_RMENU)
                   && h_cmd_tab_active) {
            h_cmd_tab_active = false;
            h_tab_down = false;
            hk_send_mask();
            hk_post(c.host, SWITCHBLADE_MENU_CMD_TAB_COMMIT);
            // Let Alt-up reach the app after the mask key so its menu bar stays closed.
        }
    }

    if (c.on) {
        WORD hvk = hk_hyper_vk(c.key);
        // Suppressed keydowns are not reflected in GetAsyncKeyState. Track the
        // physical down/up pair here, ignoring repeats for the quick-tap timer.
        if (k->vkCode == hvk) {
            if (down) {
                if (h_hyper_held) return 1;
                h_hyper_held = true;
                h_hyper_chorded = false;
                h_hyper_down_ms = GetTickCount64();
                // Defer modifier injection until a non-modifier chord key is pressed so a bare
                // tap never emits Ctrl+Alt+Win(+Shift) (which launches Microsoft 365 on Windows 11).
                return 1;
            }
            if (h_hyper_held) {
                ULONGLONG now = GetTickCount64();
                bool chorded = h_hyper_chorded;
                bool quick = !chorded && c.quick != 0u
                    && (now - h_hyper_down_ms) * 1000000ull < SB_HK_QUICK_NS;
                h_hyper_held = false;
                h_hyper_chorded = false;
                hk_release_mods(chorded);
                if (quick) hk_quick_action(c.quick);
                return 1;
            }
        } else if (h_hyper_held && down && !hk_is_modifier(k->vkCode)) {
            h_hyper_chorded = true;
            hk_ensure_mods(c.shift);
        }
    }
    return CallNextHookEx(g_hk_hook, code, wp, lp);
}

static bool hk_handle_msg(UINT msg) {
    if (msg == SB_HK_MSG_RESET_HYPER) {
        hk_reset_hyper();
        return true;
    }
    if (msg == SB_HK_MSG_RESET_CMD_TAB) {
        hk_reset_cmd_tab();
        return true;
    }
    if (msg == SB_HK_MSG_RESET_COPILOT) {
        hk_reset_copilot();
        return true;
    }
    if (msg == SB_HK_MSG_RESET_DOUBLE_TAP) {
        hk_reset_double_tap();
        return true;
    }
    if (msg == SB_HK_MSG_SYNC_MOUSE) {
        hk_sync_mouse_hook();
        return true;
    }
    if (msg == SB_HK_MSG_RESET_RECORDER) {
        hk_reset_recorder(true);
        return true;
    }
    if (msg == SB_HK_MSG_DEACTIVATE_RECORDER) { hk_reset_recorder(false); return true; }
    if (msg == SB_HK_MSG_RESET_OVERRIDE) { sb_win_override_reset(&h_override); return true; }
    return false;
}

// Win+L, Ctrl+Alt+Del, and UAC switch to a secure desktop where key-up events never reach
// our WH_KEYBOARD_LL hook. Clear held state and release injected modifiers on desktop switch.
static void CALLBACK hk_win_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
                                       LONG id_object, LONG id_child,
                                       DWORD event_thread, DWORD event_time) {
    (void)hook;
    (void)hwnd;
    (void)id_object;
    (void)id_child;
    (void)event_thread;
    (void)event_time;
    if (event != EVENT_SYSTEM_DESKTOPSWITCH) return;
    DWORD tid = GetCurrentThreadId();
    (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_HYPER, 0u, 0u);
    (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_CMD_TAB, 0u, 0u);
    (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_COPILOT, 0u, 0u);
    (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_DOUBLE_TAP, 0u, 0u);
    (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_RECORDER, 0u, 0u);
    (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_OVERRIDE, 0u, 0u);
}

static DWORD WINAPI hk_thread_proc(LPVOID param) {
    (void)param;
    MSG msg;
    // Force this thread's input queue before the UI thread may PostThreadMessage WM_QUIT.
    (void)PeekMessageW(&msg, NULL, 0u, 0u, PM_NOREMOVE);
    g_hk_hook = SetWindowsHookExW(WH_KEYBOARD_LL, hk_proc, GetModuleHandleW(NULL), 0u);
    if (g_hk_hook) hk_sync_mouse_hook();
    (void)SetEvent(g_hk_ready);
    if (!g_hk_hook) return 0u;
    HWINEVENTHOOK ev_hook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH,
                                            NULL, hk_win_event_proc, 0u, 0u, WINEVENT_OUTOFCONTEXT);
    while (GetMessageW(&msg, NULL, 0u, 0u) > 0) {
        if (hk_handle_msg(msg.message)) continue;
        (void)TranslateMessage(&msg);
        (void)DispatchMessageW(&msg);
    }
    if (ev_hook) (void)UnhookWinEvent(ev_hook);
    if (g_hk_mouse_hook) (void)UnhookWindowsHookEx(g_hk_mouse_hook);
    g_hk_mouse_hook = NULL;
    if (g_hk_hook) (void)UnhookWindowsHookEx(g_hk_hook);
    g_hk_hook = NULL;
    hk_reset_hyper();
    hk_reset_cmd_tab();
    hk_reset_copilot();
    hk_reset_double_tap();
    sb_win_recorder_reset(&h_recorder);
    sb_win_override_reset(&h_override);
    return 0u;
}

// Caller holds g_hk_lifecycle.
static bool hk_start_locked(void) {
    if (g_hk_thread) return g_hk_hook != NULL;
    g_hk_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_hk_ready) return false;
    g_hk_thread = CreateThread(NULL, 0u, hk_thread_proc, NULL, 0u, &g_hk_thread_id);
    if (!g_hk_thread) {
        (void)CloseHandle(g_hk_ready);
        g_hk_ready = NULL;
        return false;
    }
    (void)WaitForSingleObject(g_hk_ready, 5000u);
    if (!g_hk_hook) {
        (void)CloseHandle(g_hk_ready);
        g_hk_ready = NULL;
        (void)CloseHandle(g_hk_thread);
        g_hk_thread = NULL;
        g_hk_thread_id = 0u;
        return false;
    }
    if (!g_hk_atexit) {
        g_hk_atexit = true;
        (void)atexit(switchblade_win_keys_shutdown);
    }
    return true;
}

// Caller holds g_hk_lifecycle.
static void hk_stop_locked(void) {
    if (!g_hk_thread) return;
    if (g_hk_hook) (void)PostThreadMessageW(g_hk_thread_id, WM_QUIT, 0u, 0u);
    if (GetCurrentThreadId() != g_hk_thread_id) {
        (void)WaitForSingleObject(g_hk_thread, 5000u);
    }
    (void)CloseHandle(g_hk_thread);
    g_hk_thread = NULL;
    g_hk_thread_id = 0u;
    if (g_hk_ready) {
        (void)CloseHandle(g_hk_ready);
        g_hk_ready = NULL;
    }
    g_hk_hook = NULL;
}

void switchblade_win_keys_shutdown(void) {
    AcquireSRWLockExclusive(&g_hk_lock);
    g_hk_hyper_on = false;
    g_hk_cmd_tab_on = false;
    g_hk_copilot_on = false;
    g_hk_recorder_on = false;
    g_hk_recorder_hwnd = NULL;
    sb_double_tap_map_clear(&g_hk_double_tap_map);
    sb_win_override_map_clear(&g_hk_overrides);
    ReleaseSRWLockExclusive(&g_hk_lock);
    AcquireSRWLockExclusive(&g_hk_lifecycle);
    hk_stop_locked();
    ReleaseSRWLockExclusive(&g_hk_lifecycle);
}

static bool hk_refresh(void) {
    bool want;
    bool live = false;
    AcquireSRWLockShared(&g_hk_lock);
    want = sb_win_keys_hook_wanted(g_hk_hyper_on, g_hk_cmd_tab_on, g_hk_copilot_on,
                                   sb_double_tap_map_mask(&g_hk_double_tap_map), g_hk_recorder_on,
                                   g_hk_overrides.count != 0u);
    ReleaseSRWLockShared(&g_hk_lock);
    AcquireSRWLockExclusive(&g_hk_lifecycle);
    if (want) {
        live = hk_start_locked();
    } else {
        hk_stop_locked();
    }
    ReleaseSRWLockExclusive(&g_hk_lifecycle);
    return live;
}

static void hk_post_reset(bool hyper, bool cmd_tab, bool copilot, bool double_tap, bool sync_mouse) {
    DWORD tid;
    AcquireSRWLockShared(&g_hk_lifecycle);
    tid = g_hk_thread_id;
    bool running = g_hk_thread != NULL && g_hk_hook != NULL;
    ReleaseSRWLockShared(&g_hk_lifecycle);
    if (!running || tid == 0u) return;
    if (hyper) (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_HYPER, 0u, 0u);
    if (cmd_tab) (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_CMD_TAB, 0u, 0u);
    if (copilot) (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_COPILOT, 0u, 0u);
    if (double_tap) (void)PostThreadMessageW(tid, SB_HK_MSG_RESET_DOUBLE_TAP, 0u, 0u);
    if (sync_mouse) (void)PostThreadMessageW(tid, SB_HK_MSG_SYNC_MOUSE, 0u, 0u);
}

uint64_t switchblade_mac_hyperkey_set(uint64_t host, uint64_t config, const uint8_t *apply,
                                      uint64_t apply_len, const uint8_t *restore,
                                      uint64_t restore_len, const uint8_t *marker,
                                      uint64_t marker_len) {
    (void)apply;
    (void)apply_len;
    (void)restore;
    (void)restore_len;
    (void)marker;
    (void)marker_len;
    bool on = (config & SWITCHBLADE_HYPERKEY_ON) != 0u;
    uint32_t shift = (config & SWITCHBLADE_HYPERKEY_SHIFT) != 0u ? 1u : 0u;
    uint32_t quick = (uint32_t)((config >> 2) & SB_HK_QUICK_MASK);
    uint32_t key = (uint32_t)((config >> SB_HK_KEY_OFFSET) & SB_HK_KEY_MASK);
    if (quick > SB_HK_QUICK_CAPS) quick = 0u;
    AcquireSRWLockExclusive(&g_hk_lock);
    g_hk_hyper_on = on;
    g_hk_hyper_shift = shift;
    g_hk_hyper_quick = quick;
    g_hk_hyper_key = key;
    if (host != 0u) g_hk_host = host;
    ReleaseSRWLockExclusive(&g_hk_lock);
    // A key change while Hyperkey is held lets go of the old chord before the new key takes over.
    hk_post_reset(true, false, false, false, false);
    bool live = hk_refresh();
    if (!on) return 0u;
    return live ? SWITCHBLADE_HYPERKEY_ACTIVE : SWITCHBLADE_HYPERKEY_FAILED;
}

uint64_t switchblade_mac_hyperkey_read_mapping(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    (void)buf;
    (void)cap;
    return 0u;
}

uint64_t switchblade_win_keys_set_cmd_tab(uint64_t host, uint64_t enabled) {
    bool on = enabled != 0u;
    AcquireSRWLockExclusive(&g_hk_lock);
    g_hk_cmd_tab_on = on;
    if (host != 0u) g_hk_host = host;
    ReleaseSRWLockExclusive(&g_hk_lock);
    if (!on) hk_post_reset(false, true, false, false, false);
    bool live = hk_refresh();
    return on && live ? 1u : 0u;
}

uint64_t switchblade_win_keys_set_summon(uint64_t host, uint64_t copilot, uint32_t double_tap_mod) {
    bool cop_on = copilot != 0u;
    uint32_t dt_mod = sb_win_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, double_tap_mod);
    bool want = cop_on || dt_mod != 0u;
    AcquireSRWLockExclusive(&g_hk_lock);
    SbDoubleTapMap prev_map = g_hk_double_tap_map;
    bool prev_cop = g_hk_copilot_on;
    bool dt_ok = true;
    bool dt_changed = false;
    if (dt_mod != 0u) {
        dt_ok = sb_double_tap_map_bind(&g_hk_double_tap_map, SB_DT_SUMMON_ID, dt_mod);
        dt_changed = dt_ok;
    } else {
        dt_changed = sb_double_tap_map_unbind(&g_hk_double_tap_map, SB_DT_SUMMON_ID);
    }
    if (dt_ok) {
        g_hk_copilot_on = cop_on;
        if (host != 0u) g_hk_host = host;
    }
    ReleaseSRWLockExclusive(&g_hk_lock);
    if (!dt_ok) return 0u;
    hk_post_reset(false, false, !cop_on, dt_changed, dt_changed);
    bool live = hk_refresh();
    if (want && !live) {
        AcquireSRWLockExclusive(&g_hk_lock);
        g_hk_copilot_on = prev_cop;
        g_hk_double_tap_map = prev_map;
        ReleaseSRWLockExclusive(&g_hk_lock);
        return 0u;
    }
    return want ? 1u : 0u;
}

uint64_t switchblade_mac_set_double_tap_hotkey(uint64_t host, uint64_t hotkey_id, uint64_t mods) {
    if (hotkey_id == 0u || hotkey_id > 0x7FFFFFFFu) return 0u;
    if (mods == 0u) {
        AcquireSRWLockExclusive(&g_hk_lock);
        bool changed = sb_double_tap_map_unbind(&g_hk_double_tap_map, (uint32_t)hotkey_id);
        ReleaseSRWLockExclusive(&g_hk_lock);
        if (!changed) return 0u;
        hk_post_reset(false, false, false, true, true);
        (void)hk_refresh();
        return 1u;
    }
    uint32_t dt_mod = sb_win_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, mods);
    if (host == 0u || dt_mod == 0u || mods != (uint64_t)dt_mod) return 0u;
    AcquireSRWLockExclusive(&g_hk_lock);
    SbDoubleTapMap prev_map = g_hk_double_tap_map;
    bool bound = sb_double_tap_map_bind(&g_hk_double_tap_map, (uint32_t)hotkey_id, dt_mod);
    if (bound) g_hk_host = host;
    ReleaseSRWLockExclusive(&g_hk_lock);
    if (!bound) return 0u;
    hk_post_reset(false, false, false, true, true);
    if (!hk_refresh()) {
        AcquireSRWLockExclusive(&g_hk_lock);
        g_hk_double_tap_map = prev_map;
        ReleaseSRWLockExclusive(&g_hk_lock);
        return 0u;
    }
    return 1u;
}

static void hk_post_msg(UINT msg) {
    AcquireSRWLockShared(&g_hk_lifecycle);
    DWORD tid = g_hk_thread_id;
    bool running = g_hk_thread != NULL && g_hk_hook != NULL;
    ReleaseSRWLockShared(&g_hk_lifecycle);
    if (running && tid != 0u) (void)PostThreadMessageW(tid, msg, 0u, 0u);
}

uint64_t switchblade_mac_set_hotkey_recorder(uint64_t host, uint64_t enabled) {
    HWND hwnd = host != 0u ? (HWND)ui_win_hwnd_for_host(host) : NULL;
    if (enabled == 0u) {
        uint64_t ok = hwnd ? blood_win_set_recorder_active(host, 0u) : 0u;
        AcquireSRWLockExclusive(&g_hk_lock);
        bool was_on = g_hk_recorder_on;
        g_hk_recorder_on = false;
        g_hk_recorder_hwnd = NULL;
        ReleaseSRWLockExclusive(&g_hk_lock);
        if (was_on) {
            hk_post_msg(SB_HK_MSG_DEACTIVATE_RECORDER);
            (void)hk_refresh();
        }
        return ok;
    }
    if (!hwnd || blood_win_set_recorder_active(host, 1u) == 0u) return 0u;
    AcquireSRWLockExclusive(&g_hk_lock);
    g_hk_recorder_on = true;
    g_hk_recorder_hwnd = hwnd;
    g_hk_host = host;
    ReleaseSRWLockExclusive(&g_hk_lock);
    if (!hk_refresh()) {
        AcquireSRWLockExclusive(&g_hk_lock);
        g_hk_recorder_on = false;
        g_hk_recorder_hwnd = NULL;
        ReleaseSRWLockExclusive(&g_hk_lock);
        (void)blood_win_set_recorder_active(host, 0u);
        return 0u;
    }
    return 1u;
}

#include "keys_win_override.h"
