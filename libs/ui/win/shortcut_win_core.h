// Pure Windows shortcut-key scalar resolution for non-ASCII keyboard layouts (e.g. Russian).
// No Win32 headers so unit tests run on any host. Mirrors shortcut_mac.h and shell_linux_xkb.c.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define UI_WIN_SC_MOD_CMD  1u
#define UI_WIN_SC_MOD_OPT  4u
#define UI_WIN_SC_MOD_CTRL 8u

// Win32 RegisterHotKey / WM_HOTKEY LOWORD(lParam) modifier bits (verified in shell_win.c).
#define UI_WIN_HK_MOD_ALT     0x0001u
#define UI_WIN_HK_MOD_CONTROL 0x0002u
#define UI_WIN_HK_MOD_SHIFT   0x0004u
#define UI_WIN_HK_MOD_WIN     0x0008u

// Portable modifier flag passed only to Windows blood_ui_register_hotkey to allow falling back to
// the opt-in WH_KEYBOARD_LL override table when RegisterHotKey fails. Stripped before RegisterHotKey
// and never sent on macOS or Linux.
#define UI_WIN_MOD_OVERRIDE 0x10000u

// Unassigned virtual key used to suppress bare Alt menu-bar and bare Win Start-menu activation,
// plus the SendInput dwExtraInfo sentinel shared with keys_win.c's WH_KEYBOARD_LL hook.
#define UI_WIN_MASK_VK    0xE8u
#define UI_WIN_VK_NONAME  0xFCu
#define UI_WIN_INJECT_TAG 0x5342484Bu

#define UI_WIN_VK_OEM_1      0xBAu
#define UI_WIN_VK_OEM_PLUS   0xBBu
#define UI_WIN_VK_OEM_COMMA  0xBCu
#define UI_WIN_VK_OEM_MINUS  0xBDu
#define UI_WIN_VK_OEM_PERIOD 0xBEu
#define UI_WIN_VK_OEM_2      0xBFu
#define UI_WIN_VK_OEM_3      0xC0u
#define UI_WIN_VK_OEM_4      0xDBu
#define UI_WIN_VK_OEM_5      0xDCu
#define UI_WIN_VK_OEM_6      0xDDu
#define UI_WIN_VK_OEM_7      0xDEu

static inline bool ui_win_is_printable_ascii(int32_t cp) {
    return cp >= 32 && cp < 127;
}

// PS/2 set-1 (non-extended) scancode -> US-QWERTY unshifted punctuation fallback.
static inline int32_t ui_win_oem_scancode_ascii(int32_t sc) {
    switch (sc) {
        case 0x0C: return '-';
        case 0x0D: return '=';
        case 0x1A: return '[';
        case 0x1B: return ']';
        case 0x27: return ';';
        case 0x28: return '\'';
        case 0x29: return '`';
        case 0x2B: return '\\';
        case 0x33: return ',';
        case 0x34: return '.';
        case 0x35: return '/';
        default:   return 0;
    }
}

// Win32 VK_OEM_* -> US-QWERTY unshifted punctuation fallback for synthetic events with sc == 0.
static inline int32_t ui_win_oem_vk_ascii(uint32_t vk) {
    switch (vk) {
        case UI_WIN_VK_OEM_1:      return ';';
        case UI_WIN_VK_OEM_PLUS:   return '=';
        case UI_WIN_VK_OEM_COMMA:  return ',';
        case UI_WIN_VK_OEM_MINUS:  return '-';
        case UI_WIN_VK_OEM_PERIOD: return '.';
        case UI_WIN_VK_OEM_2:      return '/';
        case UI_WIN_VK_OEM_3:      return '`';
        case UI_WIN_VK_OEM_4:      return '[';
        case UI_WIN_VK_OEM_5:      return '\\';
        case UI_WIN_VK_OEM_6:      return ']';
        case UI_WIN_VK_OEM_7:      return '\'';
        default:                   return 0;
    }
}

// Resolves a non-AltGr shortcut chord's key scalar. Printable ASCII from the active layout stays
// untouched so US, Dvorak, QWERTZ, and AZERTY keep their own key labels. When a Ctrl/Win/Alt
// chord lands on a non-ASCII character (e.g. Cyrillic on Russian), prefer `alt_layout_ascii`
// from another installed keyboard layout, then fall back to the US-QWERTY physical key.
static inline int32_t ui_win_resolve_shortcut_scalar(
    int32_t base, uint32_t mods, uint32_t vk, int32_t sc, int32_t alt_layout_ascii
) {
    if ((mods & (UI_WIN_SC_MOD_CMD | UI_WIN_SC_MOD_CTRL | UI_WIN_SC_MOD_OPT)) == 0u) return base;
    if (ui_win_is_printable_ascii(base) || base < 128) return base;
    if (ui_win_is_printable_ascii(alt_layout_ascii)) return alt_layout_ascii;
    int32_t fb = (sc != 0) ? ui_win_oem_scancode_ascii(sc) : ui_win_oem_vk_ascii(vk);
    return fb != 0 ? fb : base;
}

// True for dummy mask virtual keys that must never become UI key events, recorder keys, or beeps.
static inline bool ui_win_is_mask_vk(uint32_t vk) {
    return vk == UI_WIN_MASK_VK || vk == UI_WIN_VK_NONAME;
}

// True when a WM_HOTKEY handler should inject UI_WIN_MASK_VK (down + up) before posting the event
// so releasing Alt after a swallowed Alt or Alt+Shift chord does not focus the foreground app's
// menu bar (or trigger Windows' Alt+Shift input-language switch). Ctrl+Alt and Win+Alt chords are
// excluded, and injection is skipped once Alt is up, in headless mode, while recording, or when
// our own process already owns the foreground window (or no window is foreground).
static inline bool ui_win_should_mask_alt_hotkey(
    uint32_t win_mods, bool alt_down, bool headless, bool fg_is_self, bool recording
) {
    if (headless || fg_is_self || recording || !alt_down) return false;
    return (win_mods & UI_WIN_HK_MOD_ALT) != 0u
        && (win_mods & (UI_WIN_HK_MOD_CONTROL | UI_WIN_HK_MOD_WIN)) == 0u;
}
