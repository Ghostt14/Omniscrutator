// Shared XKB keyboard translation, Compose/dead-key state, and XCB XKB extension wiring.
// XKB wire requests are sent through <xcb/xcbext.h> (matching os_linux_wm.c) so only libxcb is needed.
#define _GNU_SOURCE
#include "shell_linux_internal.h"
#include "shell_linux_hotkeys.h"
#include <dlfcn.h>
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcbext.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define SB_XKB_USE_EXTENSION      0u
#define SB_XKB_SELECT_EVENTS         1u
#define SB_XKB_PER_CLIENT_FLAGS      21u
#define SB_XKB_PCF_DETECTABLE_REPEAT (1u << 0)
#define SB_XKB_USE_CORE_KBD          0x0100u
#define SB_XKB_EV_NEW_KBD_NOTIFY  0u
#define SB_XKB_EV_MAP_NOTIFY      1u
#define SB_XKB_EV_STATE_NOTIFY    2u
#define SB_XKB_EV_MASK_ALL_KBD    ((uint16_t)((1u << SB_XKB_EV_NEW_KBD_NOTIFY) | \
                                              (1u << SB_XKB_EV_MAP_NOTIFY) | \
                                              (1u << SB_XKB_EV_STATE_NOTIFY)))
#define SB_XKB_MAP_PART_ALL       0x00FFu
#define SB_XKB_EVDEV_OFFSET       8u

static xcb_extension_t g_xkb_ext = { "XKEYBOARD", 0 };

uint32_t sb_sh_xkb_mods(struct xkb_state *st) {
    if (!st) return 0;
    uint32_t m = 0;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 1u;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 2u;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 4u;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 8u;
    return m;
}

// On Linux, map physical Ctrl -> UI_MOD_CMD (1u, drawn as "Ctrl") and physical Super/Logo ->
// UI_MOD_CTRL (8u, drawn as "Super") bijectively, matching sb_hk_recorder_mods, the X11/XDG
// hotkey tables, and linux_key_label.
uint32_t sb_sh_normalize_mods(uint32_t m) {
    uint32_t out = m & ~(UI_MOD_CMD | UI_MOD_CTRL);
    if ((m & UI_MOD_CTRL) != 0u) out |= UI_MOD_CMD;
    if ((m & UI_MOD_CMD) != 0u)  out |= UI_MOD_CTRL;
    return out;
}

void sb_sh_xkb_compose_init(LinuxShell *s) {
    if (s->xkb_compose_st) {
        xkb_compose_state_unref(s->xkb_compose_st);
        s->xkb_compose_st = NULL;
    }
    if (!s->xkb_ctx) return;
    const char *env_loc = getenv("LC_ALL");
    if (!env_loc || !env_loc[0]) env_loc = getenv("LC_CTYPE");
    if (!env_loc || !env_loc[0]) env_loc = getenv("LANG");
    // /usr/share/X11/locale/C/Compose is empty on common Linux distros, so try a UTF-8
    // compose table before "C" when the locale is unset or C/POSIX.
    bool env_is_c = !env_loc || !env_loc[0] ||
                    strcmp(env_loc, "C") == 0 || strcmp(env_loc, "POSIX") == 0;
    const char *cands[4] = { env_is_c ? NULL : env_loc, "C.UTF-8", "en_US.UTF-8", "C" };
    struct xkb_compose_table *tbl = NULL;
    for (size_t i = 0; i < 4u; i++) {
        if (!cands[i]) continue;
        tbl = xkb_compose_table_new_from_locale(s->xkb_ctx, cands[i], XKB_COMPOSE_COMPILE_NO_FLAGS);
        if (tbl) break;
    }
    if (tbl) {
        s->xkb_compose_st = xkb_compose_state_new(tbl, XKB_COMPOSE_STATE_NO_FLAGS);
        xkb_compose_table_unref(tbl);
    }
}

void sb_sh_xkb_compose_reset(LinuxShell *s) {
    if (s && s->xkb_compose_st) xkb_compose_state_reset(s->xkb_compose_st);
}

void sb_sh_xkb_cleanup(LinuxShell *s) {
    if (s->xkb_compose_st) { xkb_compose_state_unref(s->xkb_compose_st); s->xkb_compose_st = NULL; }
    if (s->xkb_st) { xkb_state_unref(s->xkb_st); s->xkb_st = NULL; }
    if (s->xkb_map) { xkb_keymap_unref(s->xkb_map); s->xkb_map = NULL; }
    if (s->xkb_ctx) { xkb_context_unref(s->xkb_ctx); s->xkb_ctx = NULL; }
}

static uint32_t keymap_level_ascii(struct xkb_keymap *map, uint32_t kc_xkb,
                                   xkb_layout_index_t layout, xkb_level_index_t level) {
    const xkb_keysym_t *syms = NULL;
    int n = xkb_keymap_key_get_syms_by_level(map, kc_xkb, layout, level, &syms);
    if (n != 1 || !syms) return 0u;
    uint32_t cp = xkb_keysym_to_utf32(syms[0]);
    if (cp >= 'A' && cp <= 'Z') cp += 32u;
    return (cp >= 32u && cp < 127u) ? cp : 0u;
}

static uint32_t evdev_number_row_digit(uint32_t kc_xkb) {
    if (kc_xkb < SB_XKB_EVDEV_OFFSET) return 0u;
    uint32_t ev = kc_xkb - SB_XKB_EVDEV_OFFSET;
    if (ev >= KEY_1 && ev <= KEY_9) return (uint32_t)('1' + (ev - KEY_1));
    if (ev == KEY_0) return '0';
    return 0u;
}

static uint32_t evdev_qwerty_ascii(uint32_t kc_xkb, bool include_punct) {
    uint32_t d = evdev_number_row_digit(kc_xkb);
    if (d != 0u) return d;
    if (kc_xkb < SB_XKB_EVDEV_OFFSET) return 0u;
    switch (kc_xkb - SB_XKB_EVDEV_OFFSET) {
        case KEY_Q: return 'q'; case KEY_W: return 'w'; case KEY_E: return 'e';
        case KEY_R: return 'r'; case KEY_T: return 't'; case KEY_Y: return 'y';
        case KEY_U: return 'u'; case KEY_I: return 'i'; case KEY_O: return 'o';
        case KEY_P: return 'p';
        case KEY_A: return 'a'; case KEY_S: return 's'; case KEY_D: return 'd';
        case KEY_F: return 'f'; case KEY_G: return 'g'; case KEY_H: return 'h';
        case KEY_J: return 'j'; case KEY_K: return 'k'; case KEY_L: return 'l';
        case KEY_Z: return 'z'; case KEY_X: return 'x'; case KEY_C: return 'c';
        case KEY_V: return 'v'; case KEY_B: return 'b'; case KEY_N: return 'n';
        case KEY_M: return 'm';
        default: break;
    }
    if (!include_punct) return 0u;
    switch (kc_xkb - SB_XKB_EVDEV_OFFSET) {
        case KEY_COMMA: return ','; case KEY_DOT: return '.'; case KEY_SLASH: return '/';
        case KEY_SEMICOLON: return ';'; case KEY_APOSTROPHE: return '\'';
        case KEY_LEFTBRACE: return '['; case KEY_RIGHTBRACE: return ']';
        case KEY_BACKSLASH: return '\\'; case KEY_MINUS: return '-';
        case KEY_EQUAL: return '='; case KEY_GRAVE: return '`';
        default: return 0u;
    }
}

// Resolve the ASCII key character for a Ctrl/Alt/Super shortcut chord:
// 1. Number-row keys (without AltGr/Level3) resolve to their ASCII digit so AZERTY Ctrl+1 -> '1'
//    instead of '&', while Ctrl+AltGr+5 on AZERTY still yields '['.
// 2. Any printable ASCII keysym from the active layout is kept (lowercased), so AZERTY Ctrl+A
//    stays 'a', QWERTZ Ctrl+Z stays 'z', and punctuation shortcuts like Ctrl+, / Ctrl+[ stay intact.
// 3. Non-ASCII keys (e.g. Cyrillic 'ф'/'м') search other configured layouts in the keymap first
//    (respecting e.g. fr,ru or us(dvorak),ru), then fall back to standard evdev US-QWERTY.
static uint32_t resolve_shortcut_cp(struct xkb_keymap *map, struct xkb_state *st,
                                    uint32_t kc_xkb, xkb_keysym_t sym) {
    xkb_layout_index_t active_layout = st ? xkb_state_key_get_layout(st, kc_xkb) : XKB_LAYOUT_INVALID;
    xkb_level_index_t active_level = (st && active_layout != XKB_LAYOUT_INVALID)
        ? xkb_state_key_get_level(st, kc_xkb, active_layout)
        : XKB_LEVEL_INVALID;

    uint32_t raw_cp = xkb_keysym_to_utf32(sym);
    uint32_t num_digit = evdev_number_row_digit(kc_xkb);
    if (num_digit != 0u && (active_level == XKB_LEVEL_INVALID || active_level < 2u)) {
        if (raw_cp >= '0' && raw_cp <= '9') return raw_cp;
        if (map && active_layout != XKB_LAYOUT_INVALID) {
            xkb_level_index_t nlevels = xkb_keymap_num_levels_for_key(map, kc_xkb, active_layout);
            if (nlevels > 2u) nlevels = 2u;
            for (xkb_level_index_t lvl = 0; lvl < nlevels; lvl++) {
                uint32_t lcp = keymap_level_ascii(map, kc_xkb, active_layout, lvl);
                if (lcp >= '0' && lcp <= '9') return lcp;
            }
        }
        return num_digit;
    }

    uint32_t cp = raw_cp;
    if (cp >= 'A' && cp <= 'Z') cp += 32u;
    if (cp >= 32u && cp < 127u) return cp;

    if (map) {
        xkb_layout_index_t nlayouts = xkb_keymap_num_layouts_for_key(map, kc_xkb);
        for (xkb_layout_index_t g = 0; g < nlayouts; g++) {
            if (g == active_layout) continue;
            uint32_t gcp = keymap_level_ascii(map, kc_xkb, g, 0);
            if (gcp != 0u) return gcp;
        }
    }

    return evdev_qwerty_ascii(kc_xkb, raw_cp >= 128u);
}

static void push_utf8_text(LinuxShell *s, const char *str, uint32_t mods, uint64_t ts) {
    const uint8_t *p = (const uint8_t *)str;
    while (*p) {
        uint8_t c = p[0];
        uint32_t cp = c;
        size_t step = 1u;
        if ((c & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(c & 0x1Fu) << 6) | (p[1] & 0x3Fu);
            step = 2u;
        } else if ((c & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(c & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
            step = 3u;
        } else if ((c & 0xF8u) == 0xF0u && (p[1] & 0xC0u) == 0x80u &&
                   (p[2] & 0xC0u) == 0x80u && (p[3] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) |
                 ((uint32_t)(p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu);
            step = 4u;
        }
        if (cp >= 32u && cp != 127u) {
            sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_TEXT, .mods = mods, .b = (int32_t)cp, .t_ns = ts });
        }
        p += step;
    }
}

static bool feed_compose(LinuxShell *s, xkb_keysym_t sym, uint32_t mods, uint64_t ts) {
    if (!s->xkb_compose_st || sym == XKB_KEY_NoSymbol) return false;
    if (xkb_compose_state_feed(s->xkb_compose_st, sym) != XKB_COMPOSE_FEED_ACCEPTED) return false;
    enum xkb_compose_status st = xkb_compose_state_get_status(s->xkb_compose_st);
    if (st == XKB_COMPOSE_COMPOSING) return true;
    if (st == XKB_COMPOSE_COMPOSED) {
        char buf[64];
        int n = xkb_compose_state_get_utf8(s->xkb_compose_st, buf, sizeof(buf));
        xkb_compose_state_reset(s->xkb_compose_st);
        if (n > 0) {
            if ((size_t)n >= sizeof(buf)) buf[sizeof(buf) - 1u] = '\0';
            push_utf8_text(s, buf, mods, ts);
        }
        return true;
    }
    if (st == XKB_COMPOSE_CANCELLED) {
        xkb_compose_state_reset(s->xkb_compose_st);
        return true;
    }
    return false;
}

static int32_t named_keysym_code(xkb_keysym_t sym) {
    // Match libs/ui/mac/shell_mac.m (named_key_code) and src/ui_helpers.blood KEY_* constants.
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) return 13;
    if (sym == XKB_KEY_Escape) return 27;
    if (sym == XKB_KEY_BackSpace) return 127;
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) return 9;
    if (sym == XKB_KEY_space) return 32;
    if (sym == XKB_KEY_Up || sym == XKB_KEY_KP_Up) return 0xF700;
    if (sym == XKB_KEY_Down || sym == XKB_KEY_KP_Down) return 0xF701;
    if (sym == XKB_KEY_Left || sym == XKB_KEY_KP_Left) return 0xF702;
    if (sym == XKB_KEY_Right || sym == XKB_KEY_KP_Right) return 0xF703;
    if (sym == XKB_KEY_Delete || sym == XKB_KEY_KP_Delete) return 0xF728;
    if (sym == XKB_KEY_Home || sym == XKB_KEY_KP_Home) return 0xF729;
    if (sym == XKB_KEY_End || sym == XKB_KEY_KP_End) return 0xF72B;
    if (sym == XKB_KEY_Page_Up || sym == XKB_KEY_KP_Page_Up) return 0xF72C;
    if (sym == XKB_KEY_Page_Down || sym == XKB_KEY_KP_Page_Down) return 0xF72D;
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F20) return (int32_t)(0xF704u + (uint32_t)(sym - XKB_KEY_F1));
    return 0;
}

void sb_sh_push_xkb_key(LinuxShell *s, uint32_t kc_xkb, uint32_t override_mods, bool use_override, bool is_repeat) {
    if (!s->xkb_st) return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(s->xkb_st, kc_xkb);
    uint32_t raw_mods = use_override ? override_mods : sb_sh_xkb_mods(s->xkb_st);
    uint32_t mods = s->hk_recording ? sb_hk_recorder_mods(raw_mods) : sb_sh_normalize_mods(raw_mods);
    uint32_t ev_mods = mods | (is_repeat ? UI_MOD_REPEAT : 0u);
    uint64_t ts = sb_sh_mono_ns();

    struct xkb_keymap *map = s->xkb_map ? s->xkb_map : xkb_state_get_keymap(s->xkb_st);
    // AltGr/Level3 is Mod5 (not in mods); also skip treating Alt as a shortcut modifier if the
    // keymap consumes Alt itself to select this key's level.
    bool alt_shortcut = (mods & 4u) != 0u;
    if (alt_shortcut && map) {
        xkb_mod_index_t alt_idx = xkb_keymap_mod_get_index(map, XKB_MOD_NAME_ALT);
        if (alt_idx != XKB_MOD_INVALID &&
            xkb_state_mod_index_is_consumed2(s->xkb_st, kc_xkb, alt_idx, XKB_CONSUMED_MODE_GTK) > 0) {
            alt_shortcut = false;
        }
    }
    bool is_shortcut = (mods & (1u | 8u)) != 0u || alt_shortcut;

    // Allow dead-key + space (e.g. '^' then space -> '^') to finish an active compose sequence.
    if (sym == XKB_KEY_space && !is_shortcut && s->xkb_compose_st &&
        xkb_compose_state_get_status(s->xkb_compose_st) == XKB_COMPOSE_COMPOSING) {
        if (feed_compose(s, sym, mods, ts)) return;
    }

    int32_t named = named_keysym_code(sym);
    if (named != 0) {
        sb_sh_xkb_compose_reset(s);
        uint32_t mac_kc = sb_hk_mac_keycode_for_sym(sym, 0u);
        sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_KEY, .mods = ev_mods, .a = named, .b = (int32_t)mac_kc, .t_ns = ts });
        return;
    }

    if (is_shortcut) {
        uint32_t cp = resolve_shortcut_cp(map, s->xkb_st, kc_xkb, sym);
        if (cp > 0u && cp < 127u) {
            sb_sh_xkb_compose_reset(s);
            uint32_t mac_kc = sb_hk_mac_keycode_for_sym(sym, cp);
            if (mac_kc == SB_HK_KEYCODE_NONE && map) {
                xkb_layout_index_t lay = xkb_state_key_get_layout(s->xkb_st, kc_xkb);
                if (lay != XKB_LAYOUT_INVALID) {
                    mac_kc = sb_hk_mac_keycode_for_sym(XKB_KEY_NoSymbol, keymap_level_ascii(map, kc_xkb, lay, 0));
                }
            }
            sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_KEY, .mods = ev_mods, .a = (int32_t)cp, .b = (int32_t)mac_kc, .t_ns = ts });
        }
        return;
    }

    if (feed_compose(s, sym, mods, ts)) return;

    uint32_t cp = xkb_state_key_get_utf32(s->xkb_st, kc_xkb);
    if (cp >= 32u && cp != 127u) {
        sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_TEXT, .mods = mods, .b = (int32_t)cp, .t_ns = ts });
    }
}

typedef struct {
    bool tried;
    int32_t (*get_core_kbd_id)(xcb_connection_t *conn);
    struct xkb_keymap *(*keymap_new_from_device)(
        struct xkb_context *ctx, xcb_connection_t *conn,
        int32_t device_id, enum xkb_keymap_compile_flags flags);
    struct xkb_state *(*state_new_from_device)(
        struct xkb_keymap *keymap, xcb_connection_t *conn, int32_t device_id);
} SbXkbX11Api;

static SbXkbX11Api g_xkb_x11 = { 0 };

#ifdef SB_XKB_TEST_HOOK
typedef struct xkb_keymap *(*SbXkbTestDeviceFn)(struct xkb_context *ctx, xcb_connection_t *conn);
SbXkbTestDeviceFn sb_sh_xkb_test_device_fn = NULL;
bool sb_sh_xkb_test_device_override = false;
#endif

// Optionally load libxkbcommon-x11.so.0 via dlopen (zero new build-time or DT_NEEDED dependency)
// so we read the X server's live keymap, including xmodmap and xkbcomp edits that leave
// _XKB_RULES_NAMES unchanged.
static struct xkb_keymap *xkb_x11_load_device_keymap(
    struct xkb_context *ctx, xcb_connection_t *conn, struct xkb_state **out_state
) {
    if (out_state) *out_state = NULL;
#ifdef SB_XKB_TEST_HOOK
    if (sb_sh_xkb_test_device_override) {
        return sb_sh_xkb_test_device_fn ? sb_sh_xkb_test_device_fn(ctx, conn) : NULL;
    }
#endif
    if (!g_xkb_x11.tried) {
        g_xkb_x11.tried = true;
        void *dl = dlopen("libxkbcommon-x11.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (dl) {
            void *f_id = dlsym(dl, "xkb_x11_get_core_keyboard_device_id");
            void *f_km = dlsym(dl, "xkb_x11_keymap_new_from_device");
            void *f_st = dlsym(dl, "xkb_x11_state_new_from_device");
            if (f_id && f_km) {
                memcpy(&g_xkb_x11.get_core_kbd_id, &f_id, sizeof(f_id));
                memcpy(&g_xkb_x11.keymap_new_from_device, &f_km, sizeof(f_km));
                memcpy(&g_xkb_x11.state_new_from_device, &f_st, sizeof(f_st));
            } else {
                dlclose(dl);
            }
        }
    }
    if (!g_xkb_x11.get_core_kbd_id || !g_xkb_x11.keymap_new_from_device) return NULL;
    int32_t dev_id = g_xkb_x11.get_core_kbd_id(conn);
    if (dev_id < 0) return NULL;
    struct xkb_keymap *km = g_xkb_x11.keymap_new_from_device(ctx, conn, dev_id, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (km && out_state && g_xkb_x11.state_new_from_device) {
        *out_state = g_xkb_x11.state_new_from_device(km, conn, dev_id);
    }
    return km;
}

void sb_sh_xcb_xkb_reload(LinuxShell *s, bool force) {
    if (!s->xcb_conn || !s->xkb_ctx) return;
    xcb_get_property_reply_t *rep = NULL;
    const char *val = NULL;
    int val_len = 0;
    struct xkb_rule_names rnames = { 0 };

    if (s->xcb_xkb_rules_atom != XCB_ATOM_NONE && s->xcb_root) {
        xcb_get_property_cookie_t ck = xcb_get_property(
            s->xcb_conn, 0, s->xcb_root, s->xcb_xkb_rules_atom, XCB_ATOM_STRING, 0, 1024);
        rep = xcb_get_property_reply(s->xcb_conn, ck, NULL);
        if (rep && rep->format == 8) {
            val = (const char *)xcb_get_property_value(rep);
            val_len = xcb_get_property_value_length(rep);
        }
    }

    bool cacheable = val_len >= 0 && (size_t)val_len <= sizeof(s->xcb_xkb_rules_cache);
    if (!force && s->xkb_map && cacheable && (uint16_t)val_len == s->xcb_xkb_rules_len &&
        (val_len == 0 || memcmp(val, s->xcb_xkb_rules_cache, (size_t)val_len) == 0)) {
        free(rep);
        return;
    }

    struct xkb_keymap *new_map = NULL;
    struct xkb_state *dev_st = NULL;
    if (s->xcb_xkb_event_base != 0u) {
        new_map = xkb_x11_load_device_keymap(s->xkb_ctx, s->xcb_conn, &dev_st);
    }

    if (!new_map && val && val_len > 0) {
        const char *p = val;
        int rem = val_len;
        const char *fields[5] = { 0 };
        for (int fi = 0; fi < 5 && rem > 0; fi++) {
            const char *nul = (const char *)memchr(p, '\0', (size_t)rem);
            if (!nul) break;
            if (p[0]) fields[fi] = p;
            int step = (int)(nul - p) + 1;
            p += step;
            rem -= step;
        }
        rnames.rules = fields[0];
        rnames.model = fields[1];
        rnames.layout = fields[2];
        rnames.variant = fields[3];
        rnames.options = fields[4];
    }

    if (!new_map && rnames.layout) {
        new_map = xkb_keymap_new_from_names(s->xkb_ctx, &rnames, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }
    if (!new_map && !s->xkb_map) {
        new_map = xkb_keymap_new_from_names(s->xkb_ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }

    if (new_map) {
        struct xkb_state *new_st = dev_st ? dev_st : xkb_state_new(new_map);
        if (new_st) {
            if (s->xkb_st) xkb_state_unref(s->xkb_st);
            if (s->xkb_map) xkb_keymap_unref(s->xkb_map);
            s->xkb_map = new_map;
            s->xkb_st = new_st;
            if (cacheable) {
                if (val_len > 0) memcpy(s->xcb_xkb_rules_cache, val, (size_t)val_len);
                s->xcb_xkb_rules_len = (uint16_t)val_len;
            } else {
                s->xcb_xkb_rules_len = UINT16_MAX;
            }
            xkb_layout_index_t nl = xkb_keymap_num_layouts(new_map);
            if (dev_st) {
                uint8_t grp = (uint8_t)(xkb_state_serialize_layout(new_st, XKB_STATE_LAYOUT_EFFECTIVE) & 3u);
                s->xcb_xkb_group = (grp < nl) ? grp : 0u;
            } else {
                if (s->xcb_xkb_group >= nl) s->xcb_xkb_group = 0u;
                if (s->xcb_xkb_group > 0u) {
                    xkb_state_update_mask(s->xkb_st, 0, 0, 0, 0, 0, s->xcb_xkb_group);
                }
            }
            sb_sh_xkb_compose_reset(s);
            sb_hk_x11_regrab(s->hk, s->xcb_conn, s->xcb_root, s->xkb_map);
        } else {
            xkb_keymap_unref(new_map);
        }
    }
    free(rep);
}

void sb_sh_xcb_xkb_init(LinuxShell *s) {
    s->xcb_xkb_event_base = 0u;
    s->xcb_xkb_group = 0u;
    s->xcb_xkb_rules_len = UINT16_MAX;
    s->xcb_xkb_rules_atom = XCB_ATOM_NONE;
    s->xcb_rep.detectable = false;
    sb_sh_xcb_repeat_reset(&s->xcb_rep);
    s->xcb_hk_rep.detectable = false;
    sb_sh_xcb_hk_reset(&s->xcb_hk_rep, &s->xcb_hk_grab_kc);
    if (!s->xcb_conn) return;

    const char *atom_name = "_XKB_RULES_NAMES";
    xcb_intern_atom_reply_t *ar = xcb_intern_atom_reply(
        s->xcb_conn, xcb_intern_atom(s->xcb_conn, 0, (uint16_t)strlen(atom_name), atom_name), NULL);
    if (ar) {
        s->xcb_xkb_rules_atom = ar->atom;
        free(ar);
    }
    // Watch _XKB_RULES_NAMES on the root window too: setxkbmap updates this property right after
    // the server emits XkbNewKeyboardNotify/XkbMapNotify.
    if (s->xcb_xkb_rules_atom != XCB_ATOM_NONE && s->xcb_root) {
        uint32_t root_mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
        xcb_change_window_attributes(s->xcb_conn, s->xcb_root, XCB_CW_EVENT_MASK, &root_mask);
    }

    // Tell the X server this client speaks XKB so core KeyPress state bits 13..14 carry the
    // active layout group, and subscribe to live keymap and state notifications.
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(s->xcb_conn, &g_xkb_ext);
    if (ext && ext->present) {
        struct {
            uint8_t  major_opcode;
            uint8_t  minor_opcode;
            uint16_t length;
            uint16_t wanted_major;
            uint16_t wanted_minor;
        } use_req = { 0, 0, 0, 1u, 0u };
        struct iovec parts[4];
        parts[2].iov_base = &use_req;
        parts[2].iov_len = sizeof(use_req);
        parts[3].iov_base = NULL;
        parts[3].iov_len = 0;
        xcb_protocol_request_t use_pr = {
            .count = 2, .ext = &g_xkb_ext, .opcode = SB_XKB_USE_EXTENSION, .isvoid = 0
        };
        unsigned int seq = xcb_send_request(s->xcb_conn, XCB_REQUEST_CHECKED, parts + 2, &use_pr);
        xcb_generic_error_t *err = NULL;
        uint8_t *rep = (uint8_t *)xcb_wait_for_reply(s->xcb_conn, seq, &err);
        bool supported = (rep != NULL && err == NULL && rep[1] != 0u);
        free(rep);
        free(err);

        if (supported) {
            s->xcb_xkb_event_base = ext->first_event;
            struct {
                uint8_t  major_opcode;
                uint8_t  minor_opcode;
                uint16_t length;
                uint16_t device_spec;
                uint16_t affect_which;
                uint16_t clear;
                uint16_t select_all;
                uint16_t affect_map;
                uint16_t map;
            } sel_req = {
                0, 0, 0,
                SB_XKB_USE_CORE_KBD,
                SB_XKB_EV_MASK_ALL_KBD,
                0u,
                SB_XKB_EV_MASK_ALL_KBD,
                SB_XKB_MAP_PART_ALL,
                SB_XKB_MAP_PART_ALL,
            };
            parts[2].iov_base = &sel_req;
            parts[2].iov_len = sizeof(sel_req);
            parts[3].iov_base = NULL;
            parts[3].iov_len = 0;
            xcb_protocol_request_t sel_pr = {
                .count = 2, .ext = &g_xkb_ext, .opcode = SB_XKB_SELECT_EVENTS, .isvoid = 1
            };
            xcb_void_cookie_t ck = {
                .sequence = xcb_send_request(s->xcb_conn, XCB_REQUEST_CHECKED, parts + 2, &sel_pr)
            };
            free(xcb_request_check(s->xcb_conn, ck));

            // Request detectable auto-repeat so held keys omit synthetic KeyRelease events.
            struct {
                uint8_t  major_opcode;
                uint8_t  minor_opcode;
                uint16_t length;
                uint16_t device_spec;
                uint16_t pad1;
                uint32_t change;
                uint32_t value;
                uint32_t ctrls_to_change;
                uint32_t auto_ctrls;
                uint32_t auto_ctrl_values;
            } pcf_req = {
                0, 0, 0, SB_XKB_USE_CORE_KBD, 0u,
                SB_XKB_PCF_DETECTABLE_REPEAT, SB_XKB_PCF_DETECTABLE_REPEAT, 0u, 0u, 0u,
            };
            parts[2].iov_base = &pcf_req;
            parts[2].iov_len = sizeof(pcf_req);
            parts[3].iov_base = NULL;
            parts[3].iov_len = 0;
            xcb_protocol_request_t pcf_pr = {
                .count = 2, .ext = &g_xkb_ext, .opcode = SB_XKB_PER_CLIENT_FLAGS, .isvoid = 0
            };
            unsigned int pcf_seq = xcb_send_request(s->xcb_conn, XCB_REQUEST_CHECKED, parts + 2, &pcf_pr);
            xcb_generic_error_t *pcf_err = NULL;
            uint8_t *pcf_rep = (uint8_t *)xcb_wait_for_reply(s->xcb_conn, pcf_seq, &pcf_err);
            if (pcf_rep && !pcf_err) {
                uint32_t pcf_sup = 0u, pcf_val = 0u;
                memcpy(&pcf_sup, pcf_rep + 8, sizeof(pcf_sup));
                memcpy(&pcf_val, pcf_rep + 12, sizeof(pcf_val));
                bool det = ((pcf_sup & pcf_val) & SB_XKB_PCF_DETECTABLE_REPEAT) != 0u;
                s->xcb_rep.detectable = det;
                s->xcb_hk_rep.detectable = det;
            }
            free(pcf_rep);
            free(pcf_err);
        }
    }

    sb_sh_xcb_xkb_reload(s, true);
}

void sb_sh_xcb_xkb_handle_event(LinuxShell *s, const xcb_generic_event_t *ev) {
    const uint8_t *raw = (const uint8_t *)ev;
    uint8_t xkb_type = raw[1];
    if (xkb_type == SB_XKB_EV_NEW_KBD_NOTIFY || xkb_type == SB_XKB_EV_MAP_NOTIFY) {
        // Force reload: xmodmap and xkbcomp update the server keymap without changing _XKB_RULES_NAMES.
        sb_sh_xcb_xkb_reload(s, true);
    } else if (xkb_type == SB_XKB_EV_STATE_NOTIFY) {
        // xcb_xkb_state_notify_event_t wire offsets: baseMods=10, latchedMods=11, lockedMods=12, group=13.
        uint8_t base_mods = raw[10];
        uint8_t latched_mods = raw[11];
        uint8_t locked_mods = raw[12];
        uint8_t group = raw[13] & 3u;
        s->xcb_xkb_group = group;
        if (s->xkb_st) {
            xkb_state_update_mask(s->xkb_st, base_mods, latched_mods, locked_mods, 0, 0, group);
        }
    }
}
