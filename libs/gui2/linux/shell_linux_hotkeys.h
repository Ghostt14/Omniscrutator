// Linux global hotkey mapping and X11 passive key grabs (header-only, zero new deps).
// Shared by shell_linux.c, shell_linux_display.c, and shell_linux_xkb.c; the optional
// Wayland org.freedesktop.portal.GlobalShortcuts backend lives in shell_linux_hotkeys_portal.h.
#pragma once

#include "gui2_linux.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcb.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define SB_HK_MAX_SLOTS     80u
#define SB_HK_MAX_KEYCODES  4u
#define SB_HK_KEYCODE_NONE  0xFFFFu
#define SB_HK_MOD_MASK      (UI_MOD_CMD | UI_MOD_SHIFT | UI_MOD_OPT | UI_MOD_CTRL)
#define SB_HK_LOCK_MASK     ((uint16_t)(XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2))

struct SbHkPortal;

typedef struct {
    bool     used;
    bool     x11_grabbed;
    uint32_t id;
    uint32_t mac_kc;
    uint32_t mods;
    uint16_t xcb_mods;
    uint8_t  n_kcs;
    uint8_t  kcs[SB_HK_MAX_KEYCODES];
} SbHotkeySlot;

typedef struct SbHotkeyMgr {
    SbHotkeySlot       slots[SB_HK_MAX_SLOTS];
    bool               recording;
    struct SbHkPortal *portal;
} SbHotkeyMgr;

typedef struct {
    bool (*grab)(void *ctx, uint8_t keycode, uint16_t modifiers);
    void (*ungrab)(void *ctx, uint8_t keycode, uint16_t modifiers);
    void (*flush)(void *ctx);
    void  *ctx;
} SbHkX11Ops;

typedef struct {
    xcb_connection_t *conn;
    xcb_window_t      root;
} SbHkXcbCtx;

// Canonical macOS Carbon virtual keycode (0..127) -> XKB keysym, matching
// libs/ui/win/shell_win.c (vk_for_keycode), src/search/overrides.blood, and
// src/input/hotkeys.blood. Modifier-only and unmapped keycodes yield NoSymbol.
static inline xkb_keysym_t sb_hk_keysym_for_mac_keycode(uint64_t mac_kc) {
    static const xkb_keysym_t tbl[128] = {
        [0]   = XKB_KEY_a,            [1]   = XKB_KEY_s,            [2]   = XKB_KEY_d,
        [3]   = XKB_KEY_f,            [4]   = XKB_KEY_h,            [5]   = XKB_KEY_g,
        [6]   = XKB_KEY_z,            [7]   = XKB_KEY_x,            [8]   = XKB_KEY_c,
        [9]   = XKB_KEY_v,            [11]  = XKB_KEY_b,            [12]  = XKB_KEY_q,
        [13]  = XKB_KEY_w,            [14]  = XKB_KEY_e,            [15]  = XKB_KEY_r,
        [16]  = XKB_KEY_y,            [17]  = XKB_KEY_t,            [18]  = XKB_KEY_1,
        [19]  = XKB_KEY_2,            [20]  = XKB_KEY_3,            [21]  = XKB_KEY_4,
        [22]  = XKB_KEY_6,            [23]  = XKB_KEY_5,            [24]  = XKB_KEY_equal,
        [25]  = XKB_KEY_9,            [26]  = XKB_KEY_7,            [27]  = XKB_KEY_minus,
        [28]  = XKB_KEY_8,            [29]  = XKB_KEY_0,            [30]  = XKB_KEY_bracketright,
        [31]  = XKB_KEY_o,            [32]  = XKB_KEY_u,            [33]  = XKB_KEY_bracketleft,
        [34]  = XKB_KEY_i,            [35]  = XKB_KEY_p,            [36]  = XKB_KEY_Return,
        [37]  = XKB_KEY_l,            [38]  = XKB_KEY_j,            [39]  = XKB_KEY_apostrophe,
        [40]  = XKB_KEY_k,            [41]  = XKB_KEY_semicolon,    [42]  = XKB_KEY_backslash,
        [43]  = XKB_KEY_comma,        [44]  = XKB_KEY_slash,        [45]  = XKB_KEY_n,
        [46]  = XKB_KEY_m,            [47]  = XKB_KEY_period,       [48]  = XKB_KEY_Tab,
        [49]  = XKB_KEY_space,        [50]  = XKB_KEY_grave,        [51]  = XKB_KEY_BackSpace,
        [53]  = XKB_KEY_Escape,       [64]  = XKB_KEY_F17,          [65]  = XKB_KEY_KP_Decimal,
        [67]  = XKB_KEY_KP_Multiply,  [69]  = XKB_KEY_KP_Add,       [75]  = XKB_KEY_KP_Divide,
        [76]  = XKB_KEY_KP_Enter,     [78]  = XKB_KEY_KP_Subtract,  [79]  = XKB_KEY_F18,
        [80]  = XKB_KEY_F19,          [82]  = XKB_KEY_KP_0,         [83]  = XKB_KEY_KP_1,
        [84]  = XKB_KEY_KP_2,         [85]  = XKB_KEY_KP_3,         [86]  = XKB_KEY_KP_4,
        [87]  = XKB_KEY_KP_5,         [88]  = XKB_KEY_KP_6,         [89]  = XKB_KEY_KP_7,
        [90]  = XKB_KEY_F20,          [91]  = XKB_KEY_KP_8,         [92]  = XKB_KEY_KP_9,
        [96]  = XKB_KEY_F5,           [97]  = XKB_KEY_F6,           [98]  = XKB_KEY_F7,
        [99]  = XKB_KEY_F3,           [100] = XKB_KEY_F8,           [101] = XKB_KEY_F9,
        [103] = XKB_KEY_F11,          [105] = XKB_KEY_F13,          [106] = XKB_KEY_F16,
        [107] = XKB_KEY_F14,          [109] = XKB_KEY_F10,          [111] = XKB_KEY_F12,
        [113] = XKB_KEY_F15,          [114] = XKB_KEY_Insert,       [115] = XKB_KEY_Home,
        [116] = XKB_KEY_Page_Up,      [117] = XKB_KEY_Delete,       [118] = XKB_KEY_F4,
        [119] = XKB_KEY_End,          [120] = XKB_KEY_F2,           [121] = XKB_KEY_Page_Down,
        [122] = XKB_KEY_F1,           [123] = XKB_KEY_Left,         [124] = XKB_KEY_Right,
        [125] = XKB_KEY_Down,         [126] = XKB_KEY_Up,
    };
    return mac_kc < 128u ? tbl[mac_kc] : XKB_KEY_NoSymbol;
}

static inline uint32_t sb_hk_mac_keycode_lookup_sym(xkb_keysym_t sym) {
    if (sym == XKB_KEY_NoSymbol) return SB_HK_KEYCODE_NONE;
    if (sym == XKB_KEY_ISO_Left_Tab) return 48u;
    if (sym >= XKB_KEY_A && sym <= XKB_KEY_Z) sym = sym - XKB_KEY_A + XKB_KEY_a;
    for (uint32_t i = 0; i < 128u; i++) {
        if (sb_hk_keysym_for_mac_keycode(i) == sym) return i;
    }
    return SB_HK_KEYCODE_NONE;
}

// Reverse lookup for GUI2_EV_KEY.b so the shortcut recorder saves the canonical
// Carbon keycode (instead of 0, which is 'a'). Falls back to the resolved ASCII
// shortcut character for non-Latin/AZERTY/shifted chords.
static inline uint32_t sb_hk_mac_keycode_for_sym(xkb_keysym_t sym, uint32_t ascii_cp) {
    uint32_t kc = sb_hk_mac_keycode_lookup_sym(sym);
    if (kc != SB_HK_KEYCODE_NONE) return kc;
    if (ascii_cp >= 32u && ascii_cp < 127u) {
        return sb_hk_mac_keycode_lookup_sym((xkb_keysym_t)ascii_cp);
    }
    return SB_HK_KEYCODE_NONE;
}

// Raw XCB KeyPress/ButtonPress state -> unnormalized modifier bits (matching sb_sh_xkb_mods).
static inline uint32_t sb_hk_xcb_state_to_mods(uint16_t st) {
    uint32_t m = 0u;
    if (st & XCB_MOD_MASK_4)       m |= UI_MOD_CMD;
    if (st & XCB_MOD_MASK_SHIFT)   m |= UI_MOD_SHIFT;
    if (st & XCB_MOD_MASK_1)       m |= UI_MOD_OPT;
    if (st & XCB_MOD_MASK_CONTROL) m |= UI_MOD_CTRL;
    return m;
}

// While the shortcut recorder is open, map physical Ctrl -> UI_MOD_CMD (1, drawn as "Ctrl")
// and physical Super/Logo -> UI_MOD_CTRL (8) bijectively (matching Windows and the X11/XDG
// registration tables below), so Ctrl, Super, and Ctrl+Super remain distinct chords.
static inline uint32_t sb_hk_recorder_mods(uint32_t raw) {
    uint32_t out = raw & (UI_MOD_SHIFT | UI_MOD_OPT);
    if (raw & UI_MOD_CTRL) out |= UI_MOD_CMD;
    if (raw & UI_MOD_CMD)  out |= UI_MOD_CTRL;
    return out;
}

// Switchblade portable modifier bits -> X11 core modifier mask (matches shell_win.c).
static inline uint16_t sb_hk_mods_to_xcb(uint32_t mods) {
    uint16_t m = 0u;
    if (mods & UI_MOD_CMD)   m |= XCB_MOD_MASK_CONTROL;
    if (mods & UI_MOD_SHIFT) m |= XCB_MOD_MASK_SHIFT;
    if (mods & UI_MOD_OPT)   m |= XCB_MOD_MASK_1;
    if (mods & UI_MOD_CTRL)  m |= XCB_MOD_MASK_4;
    return m;
}

// The 4 CapsLock (Lock) / NumLock (Mod2) combinations grabbed for every X11 hotkey.
static inline uint16_t sb_hk_lock_combo(uint32_t idx) {
    static const uint16_t combos[4] = {
        0u,
        XCB_MOD_MASK_LOCK,
        XCB_MOD_MASK_2,
        (uint16_t)(XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2),
    };
    return combos[idx & 3u];
}

// Format a chord as an XDG Shortcuts spec `preferred_trigger` (e.g. "CTRL+ALT+k", "LOGO+space").
static inline bool sb_hk_format_xdg_trigger(uint64_t mac_kc, uint32_t mods, char *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    xkb_keysym_t sym = sb_hk_keysym_for_mac_keycode(mac_kc);
    if (sym == XKB_KEY_NoSymbol) return false;
    char key_name[64];
    int kn = xkb_keysym_get_name(sym, key_name, sizeof(key_name));
    if (kn <= 0 || (size_t)kn >= sizeof(key_name)) return false;
    // xkb_keysym_get_name returns the legacy aliases "Prior"/"Next" for Page_Up/Page_Down.
    const char *kname = sym == XKB_KEY_Page_Up ? "Page_Up"
                      : sym == XKB_KEY_Page_Down ? "Page_Down" : key_name;

    int n = snprintf(out, cap, "%s%s%s%s%s",
                     (mods & UI_MOD_CMD)   ? "CTRL+"  : "",
                     (mods & UI_MOD_OPT)   ? "ALT+"   : "",
                     (mods & UI_MOD_SHIFT) ? "SHIFT+" : "",
                     (mods & UI_MOD_CTRL)  ? "LOGO+"  : "",
                     kname);
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static inline bool sb_hk_key_has_sym(struct xkb_keymap *map, xkb_keycode_t kc,
                                     xkb_layout_index_t layout, xkb_level_index_t level,
                                     xkb_keysym_t target) {
    const xkb_keysym_t *syms = NULL;
    int n = xkb_keymap_key_get_syms_by_level(map, kc, layout, level, &syms);
    if (n <= 0 || !syms) return false;
    for (int i = 0; i < n; i++) {
        xkb_keysym_t s = syms[i];
        if (s >= XKB_KEY_A && s <= XKB_KEY_Z) s = s - XKB_KEY_A + XKB_KEY_a;
        if (s == target) return true;
    }
    return false;
}

static inline void sb_hk_push_kc(uint8_t out[SB_HK_MAX_KEYCODES], uint8_t *count, uint8_t kc) {
    if (*count >= SB_HK_MAX_KEYCODES) return;
    for (uint8_t i = 0; i < *count; i++) {
        if (out[i] == kc) return;
    }
    out[(*count)++] = kc;
}

// Resolve an XKB keysym to X11 core keycodes (8..255) in the active keymap.
// Prefers layout 0 level 0; falls back to all layouts, levels 0..1 (e.g. AZERTY digits, ru,us).
static inline uint8_t sb_hk_find_x11_keycodes(struct xkb_keymap *map, xkb_keysym_t sym,
                                              uint8_t out[SB_HK_MAX_KEYCODES]) {
    if (!map || sym == XKB_KEY_NoSymbol) return 0u;
    xkb_keycode_t lo = xkb_keymap_min_keycode(map);
    xkb_keycode_t hi = xkb_keymap_max_keycode(map);
    if (lo < 8u) lo = 8u;
    if (hi > 255u) hi = 255u;
    uint8_t count = 0u;

    for (xkb_keycode_t kc = lo; kc <= hi && count < SB_HK_MAX_KEYCODES; kc++) {
        if (xkb_keymap_num_layouts_for_key(map, kc) > 0u &&
            sb_hk_key_has_sym(map, kc, 0u, 0u, sym)) {
            sb_hk_push_kc(out, &count, (uint8_t)kc);
        }
    }
    if (count > 0u) return count;

    for (xkb_keycode_t kc = lo; kc <= hi && count < SB_HK_MAX_KEYCODES; kc++) {
        xkb_layout_index_t nl = xkb_keymap_num_layouts_for_key(map, kc);
        for (xkb_layout_index_t g = 0u; g < nl; g++) {
            xkb_level_index_t nlv = xkb_keymap_num_levels_for_key(map, kc, g);
            if (nlv > 2u) nlv = 2u;
            for (xkb_level_index_t lv = 0u; lv < nlv; lv++) {
                if (sb_hk_key_has_sym(map, kc, g, lv, sym)) {
                    sb_hk_push_kc(out, &count, (uint8_t)kc);
                    break;
                }
            }
        }
    }
    return count;
}

static inline bool sb_hk_xcb_grab_fn(void *ctx, uint8_t kc, uint16_t mods) {
    SbHkXcbCtx *x = (SbHkXcbCtx *)ctx;
    if (!x || !x->conn || !x->root) return false;
    xcb_void_cookie_t ck = xcb_grab_key_checked(
        x->conn, 0, x->root, mods, kc, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
    xcb_generic_error_t *err = xcb_request_check(x->conn, ck);
    if (err) {
        free(err);
        return false;
    }
    return true;
}

static inline void sb_hk_xcb_ungrab_fn(void *ctx, uint8_t kc, uint16_t mods) {
    SbHkXcbCtx *x = (SbHkXcbCtx *)ctx;
    if (!x || !x->conn || !x->root) return;
    (void)xcb_ungrab_key(x->conn, kc, x->root, mods);
}

static inline void sb_hk_xcb_flush_fn(void *ctx) {
    SbHkXcbCtx *x = (SbHkXcbCtx *)ctx;
    if (x && x->conn) (void)xcb_flush(x->conn);
}

static inline SbHkX11Ops sb_hk_xcb_ops(SbHkXcbCtx *ctx) {
    return (SbHkX11Ops){
        .grab = sb_hk_xcb_grab_fn,
        .ungrab = sb_hk_xcb_ungrab_fn,
        .flush = sb_hk_xcb_flush_fn,
        .ctx = ctx,
    };
}

static inline void sb_hk_x11_ungrab_kcs(const SbHkX11Ops *ops, const uint8_t *kcs,
                                        uint8_t n_kcs, uint16_t xcb_mods) {
    for (uint8_t i = 0u; i < n_kcs; i++) {
        for (uint32_t c = 0u; c < 4u; c++) {
            ops->ungrab(ops->ctx, kcs[i], (uint16_t)(xcb_mods | sb_hk_lock_combo(c)));
        }
    }
}

// Grab every (keycode, lock-mask combo); on any failure (e.g. BadAccess), roll back
// every grab already acquired by this call and return false.
static inline bool sb_hk_x11_grab_kcs(const SbHkX11Ops *ops, const uint8_t *kcs,
                                      uint8_t n_kcs, uint16_t xcb_mods) {
    if (n_kcs == 0u) return false;
    for (uint8_t i = 0u; i < n_kcs; i++) {
        for (uint32_t c = 0u; c < 4u; c++) {
            uint16_t m = (uint16_t)(xcb_mods | sb_hk_lock_combo(c));
            if (!ops->grab(ops->ctx, kcs[i], m)) {
                for (uint32_t rc = 0u; rc < c; rc++) {
                    ops->ungrab(ops->ctx, kcs[i], (uint16_t)(xcb_mods | sb_hk_lock_combo(rc)));
                }
                sb_hk_x11_ungrab_kcs(ops, kcs, i, xcb_mods);
                if (ops->flush) ops->flush(ops->ctx);
                return false;
            }
        }
    }
    if (ops->flush) ops->flush(ops->ctx);
    return true;
}

static inline int sb_hk_find_slot(const SbHotkeyMgr *mgr, uint32_t id) {
    if (!mgr) return -1;
    for (uint32_t i = 0u; i < SB_HK_MAX_SLOTS; i++) {
        if (mgr->slots[i].used && mgr->slots[i].id == id) return (int)i;
    }
    return -1;
}

static inline int sb_hk_free_slot(const SbHotkeyMgr *mgr) {
    if (!mgr) return -1;
    for (uint32_t i = 0u; i < SB_HK_MAX_SLOTS; i++) {
        if (!mgr->slots[i].used) return (int)i;
    }
    return -1;
}

// True when another slot (id != exclude_id) shares any (keycode, xcb_mods) pair.
// X11 silently replaces a same-client GrabKey on the same window instead of returning
// BadAccess, so a later UngrabKey on either slot would drop the grab for both.
// When `grabbed_only` is false, paused slots (during recording) also count as owners.
static inline bool sb_hk_x11_has_conflict(const SbHotkeyMgr *mgr, uint32_t exclude_id,
                                          const uint8_t *kcs, uint8_t n_kcs,
                                          uint16_t xcb_mods, bool grabbed_only) {
    if (!mgr) return false;
    for (uint32_t i = 0u; i < SB_HK_MAX_SLOTS; i++) {
        const SbHotkeySlot *sl = &mgr->slots[i];
        if (!sl->used || sl->id == exclude_id || sl->xcb_mods != xcb_mods) continue;
        if (grabbed_only && !sl->x11_grabbed) continue;
        for (uint8_t a = 0u; a < sl->n_kcs; a++) {
            for (uint8_t b = 0u; b < n_kcs; b++) {
                if (sl->kcs[a] == kcs[b]) return true;
            }
        }
    }
    return false;
}

// Register (or replace) an X11 global hotkey. Always performs the real checked grab even
// while `mgr->recording` is true so the recorder detects BadAccess conflicts before closing;
// firing stays suppressed while `recording` is true. Restores the prior binding on failure.
static inline bool sb_hk_x11_register(SbHotkeyMgr *mgr, const SbHkX11Ops *ops,
                                      struct xkb_keymap *map, uint64_t id,
                                      uint64_t mac_kc, uint64_t mods_raw) {
    if (!mgr || !ops || !ops->grab || !ops->ungrab || !map) return false;
    if (id == 0u || id > UINT32_MAX) return false;
    xkb_keysym_t sym = sb_hk_keysym_for_mac_keycode(mac_kc);
    if (sym == XKB_KEY_NoSymbol) return false;

    uint8_t kcs[SB_HK_MAX_KEYCODES] = { 0 };
    uint8_t n_kcs = sb_hk_find_x11_keycodes(map, sym, kcs);
    if (n_kcs == 0u) return false;

    uint32_t mods = (uint32_t)(mods_raw & SB_HK_MOD_MASK);
    uint16_t xcb_mods = sb_hk_mods_to_xcb(mods);
    if (sb_hk_x11_has_conflict(mgr, (uint32_t)id, kcs, n_kcs, xcb_mods, false)) {
        return false;
    }

    SbHotkeySlot prev = { 0 };
    int slot_i = sb_hk_find_slot(mgr, (uint32_t)id);
    if (slot_i >= 0) {
        prev = mgr->slots[slot_i];
        if (prev.x11_grabbed) {
            sb_hk_x11_ungrab_kcs(ops, prev.kcs, prev.n_kcs, prev.xcb_mods);
            if (ops->flush) ops->flush(ops->ctx);
        }
        memset(&mgr->slots[slot_i], 0, sizeof(mgr->slots[slot_i]));
    } else {
        slot_i = sb_hk_free_slot(mgr);
        if (slot_i < 0) return false;
    }

    if (!sb_hk_x11_grab_kcs(ops, kcs, n_kcs, xcb_mods)) {
        if (prev.used) {
            if (prev.x11_grabbed) {
                prev.x11_grabbed = sb_hk_x11_grab_kcs(ops, prev.kcs, prev.n_kcs, prev.xcb_mods);
            }
            mgr->slots[slot_i] = prev;
        }
        return false;
    }

    SbHotkeySlot *sl = &mgr->slots[slot_i];
    sl->used = true;
    sl->x11_grabbed = true;
    sl->id = (uint32_t)id;
    sl->mac_kc = (uint32_t)mac_kc;
    sl->mods = mods;
    sl->xcb_mods = xcb_mods;
    sl->n_kcs = n_kcs;
    memcpy(sl->kcs, kcs, sizeof(kcs));
    return true;
}

static inline bool sb_hk_x11_unregister(SbHotkeyMgr *mgr, const SbHkX11Ops *ops, uint64_t id) {
    if (!mgr || id == 0u || id > UINT32_MAX) return false;
    int slot_i = sb_hk_find_slot(mgr, (uint32_t)id);
    if (slot_i < 0) return false;
    SbHotkeySlot *sl = &mgr->slots[slot_i];
    if (sl->x11_grabbed && ops && ops->ungrab) {
        sb_hk_x11_ungrab_kcs(ops, sl->kcs, sl->n_kcs, sl->xcb_mods);
        if (ops->flush) ops->flush(ops->ctx);
    }
    memset(sl, 0, sizeof(*sl));
    return true;
}

static inline void sb_hk_x11_set_recording(SbHotkeyMgr *mgr, const SbHkX11Ops *ops,
                                           struct xkb_keymap *map, bool recording) {
    if (!mgr || mgr->recording == recording) return;
    mgr->recording = recording;
    if (!ops || !ops->grab || !ops->ungrab) return;
    for (uint32_t i = 0u; i < SB_HK_MAX_SLOTS; i++) {
        SbHotkeySlot *sl = &mgr->slots[i];
        if (!sl->used) continue;
        if (recording) {
            if (sl->x11_grabbed) {
                sb_hk_x11_ungrab_kcs(ops, sl->kcs, sl->n_kcs, sl->xcb_mods);
                sl->x11_grabbed = false;
            }
        } else if (!sl->x11_grabbed) {
            if (map) {
                xkb_keysym_t sym = sb_hk_keysym_for_mac_keycode(sl->mac_kc);
                sl->n_kcs = sb_hk_find_x11_keycodes(map, sym, sl->kcs);
            }
            if (!sb_hk_x11_has_conflict(mgr, sl->id, sl->kcs, sl->n_kcs, sl->xcb_mods, true)) {
                sl->x11_grabbed = sb_hk_x11_grab_kcs(ops, sl->kcs, sl->n_kcs, sl->xcb_mods);
            }
        }
    }
    if (ops->flush) ops->flush(ops->ctx);
}

static inline void sb_hk_x11_regrab_ops(SbHotkeyMgr *mgr, const SbHkX11Ops *ops,
                                        struct xkb_keymap *map) {
    if (!mgr || !ops || !ops->grab || !ops->ungrab || !map) return;
    bool touched = false;
    // Release every old grab before acquiring any new one so a layout change that
    // swaps two bound keys (e.g. US A/Q -> FR A/Q) cannot ungrab an earlier slot's
    // newly acquired keycode.
    for (uint32_t i = 0u; i < SB_HK_MAX_SLOTS; i++) {
        SbHotkeySlot *sl = &mgr->slots[i];
        if (!sl->used) continue;
        touched = true;
        if (sl->x11_grabbed) {
            sb_hk_x11_ungrab_kcs(ops, sl->kcs, sl->n_kcs, sl->xcb_mods);
            sl->x11_grabbed = false;
        }
        xkb_keysym_t sym = sb_hk_keysym_for_mac_keycode(sl->mac_kc);
        sl->n_kcs = sb_hk_find_x11_keycodes(map, sym, sl->kcs);
    }
    if (!mgr->recording) {
        for (uint32_t i = 0u; i < SB_HK_MAX_SLOTS; i++) {
            SbHotkeySlot *sl = &mgr->slots[i];
            if (!sl->used || sl->n_kcs == 0u) continue;
            if (sb_hk_x11_has_conflict(mgr, sl->id, sl->kcs, sl->n_kcs, sl->xcb_mods, true)) {
                continue;
            }
            sl->x11_grabbed = sb_hk_x11_grab_kcs(ops, sl->kcs, sl->n_kcs, sl->xcb_mods);
        }
    }
    if (touched && ops->flush) ops->flush(ops->ctx);
}

static inline void sb_hk_x11_regrab(SbHotkeyMgr *mgr, xcb_connection_t *conn,
                                    xcb_window_t root, struct xkb_keymap *map) {
    if (!mgr || !conn || !root || !map) return;
    SbHkXcbCtx ctx = { .conn = conn, .root = root };
    SbHkX11Ops ops = sb_hk_xcb_ops(&ctx);
    sb_hk_x11_regrab_ops(mgr, &ops, map);
}

static inline void sb_hk_x11_ungrab_all(SbHotkeyMgr *mgr, const SbHkX11Ops *ops) {
    if (!mgr) return;
    bool touched = false;
    for (uint32_t i = 0u; i < SB_HK_MAX_SLOTS; i++) {
        SbHotkeySlot *sl = &mgr->slots[i];
        if (!sl->used) continue;
        if (sl->x11_grabbed && ops && ops->ungrab) {
            sb_hk_x11_ungrab_kcs(ops, sl->kcs, sl->n_kcs, sl->xcb_mods);
            touched = true;
        }
        memset(sl, 0, sizeof(*sl));
    }
    if (touched && ops && ops->flush) ops->flush(ops->ctx);
}

// Match an XCB_KEY_PRESS against grabbed root-window hotkeys. Returns true when the event
// targeted `root` (so the caller consumes it instead of routing it as panel text input);
// writes the matched hotkey id to `*out_id` (or 0 when suppressed/unmatched).
static inline bool sb_hk_x11_handle_key_press(const SbHotkeyMgr *mgr,
                                              const xcb_key_press_event_t *kp,
                                              xcb_window_t root, bool recording,
                                              uint32_t *out_id) {
    if (out_id) *out_id = 0u;
    if (!kp || root == 0u || kp->event != root) return false;
    if (!mgr || recording || mgr->recording) return true;
    uint16_t mods = (uint16_t)((kp->state & 0xFFu) & (uint16_t)~SB_HK_LOCK_MASK);
    for (uint32_t i = 0u; i < SB_HK_MAX_SLOTS; i++) {
        const SbHotkeySlot *sl = &mgr->slots[i];
        if (!sl->used || !sl->x11_grabbed || sl->xcb_mods != mods) continue;
        for (uint8_t k = 0u; k < sl->n_kcs; k++) {
            if (sl->kcs[k] == kp->detail) {
                if (out_id) *out_id = sl->id;
                return true;
            }
        }
    }
    return true;
}
