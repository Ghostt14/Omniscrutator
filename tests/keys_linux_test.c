// Unit tests (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/keys_linux_test.c libs/gui2/linux/shell_linux_xkb.c \
//     $(pkg-config --cflags --libs xkbcommon xcb) -o .build/keys_linux_test && .build/keys_linux_test
//
// Live X11/Xvfb integration tests (requires Xvfb, setxkbmap, and libXtst; run under a fresh Xvfb DISPLAY):
//   clang -std=c11 -O2 -Wall -Wextra -Werror -DSB_TEST_X11 \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac -Ilibs/gui2/linux/build \
//     tests/keys_linux_test.c libs/gui2/linux/shell_linux_xkb.c libs/gui2/linux/shell_linux_display.c \
//     libs/gui2/linux/build/xdg-shell.o \
//     $(pkg-config --cflags --libs xkbcommon xcb wayland-client x11 xtst) -lm \
//     -o .build/keys_linux_x11_test && .build/keys_linux_x11_test --x11
#define _GNU_SOURCE
#include "shell_linux_internal.h"
#include "shell_linux_hotkeys.h"
#include <assert.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>

#ifdef SB_TEST_X11
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <unistd.h>
#endif

#define KC(ev) ((uint32_t)(ev) + 8u)
#define MOD_CMD   1u
#define MOD_SHIFT 2u
#define MOD_ALT   4u
#define MOD_CTRL  8u

static HostEvent g_evs[64];
static size_t    g_nev = 0;

void sb_sh_push_ev(LinuxShell *s, HostEvent ev) {
    (void)s;
    if (ev.kind != GUI2_EV_KEY && ev.kind != GUI2_EV_TEXT) return;
    assert(g_nev < sizeof(g_evs) / sizeof(g_evs[0]));
    g_evs[g_nev++] = ev;
}

static void clear_evs(void) { g_nev = 0; }

static void expect_key(const char *label, int32_t key, uint32_t mods) {
    if (g_nev != 1 || g_evs[0].kind != GUI2_EV_KEY || g_evs[0].a != key || g_evs[0].mods != mods) {
        fprintf(stderr, "FAIL [%s]: expected KEY(a=%d '%c', mods=%u), got n=%zu",
                label, key, (key >= 32 && key < 127) ? (char)key : '?', mods, g_nev);
        if (g_nev > 0) {
            fprintf(stderr, " first=(kind=%u a=%d b=0x%x mods=%u)",
                    g_evs[0].kind, g_evs[0].a, (unsigned)g_evs[0].b, g_evs[0].mods);
        }
        fprintf(stderr, "\n");
        exit(1);
    }
    clear_evs();
}

static void expect_text(const char *label, uint32_t cp) {
    if (g_nev != 1 || g_evs[0].kind != GUI2_EV_TEXT || (uint32_t)g_evs[0].b != cp) {
        fprintf(stderr, "FAIL [%s]: expected TEXT(U+%04X), got n=%zu", label, cp, g_nev);
        if (g_nev > 0) {
            fprintf(stderr, " first=(kind=%u a=%d b=U+%04X mods=%u)",
                    g_evs[0].kind, g_evs[0].a, (unsigned)g_evs[0].b, g_evs[0].mods);
        }
        fprintf(stderr, "\n");
        exit(1);
    }
    clear_evs();
}

static void expect_none(const char *label) {
    if (g_nev != 0) {
        fprintf(stderr, "FAIL [%s]: expected 0 events, got n=%zu first=(kind=%u a=%d b=U+%04X mods=%u)\n",
                label, g_nev, g_evs[0].kind, g_evs[0].a, (unsigned)g_evs[0].b, g_evs[0].mods);
        exit(1);
    }
}

static void init_layout(LinuxShell *s, const char *layout, const char *variant, const char *options) {
    memset(s, 0, sizeof(*s));
    s->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    assert(s->xkb_ctx);
    struct xkb_rule_names rn = { .rules = "evdev", .model = "pc105",
                                 .layout = layout, .variant = variant, .options = options };
    s->xkb_map = xkb_keymap_new_from_names(s->xkb_ctx, &rn, XKB_KEYMAP_COMPILE_NO_FLAGS);
    assert(s->xkb_map);
    s->xkb_st = xkb_state_new(s->xkb_map);
    assert(s->xkb_st);
    sb_sh_xkb_compose_init(s);
    assert(s->xkb_compose_st);
}

static xkb_mod_mask_t mod_bit(struct xkb_keymap *map, const char *name) {
    xkb_mod_index_t idx = xkb_keymap_mod_get_index(map, name);
    return idx == XKB_MOD_INVALID ? 0u : (1u << idx);
}

static void press(LinuxShell *s, uint32_t evdev_key, xkb_mod_mask_t dep, uint32_t group) {
    xkb_state_update_mask(s->xkb_st, dep, 0, 0, 0, 0, group);
    sb_sh_push_xkb_key(s, KC(evdev_key), 0, false, false);
}

static void run_unit_tests(void) {
    LinuxShell s;

    // 1. US layout: normal typing and shortcuts unchanged.
    init_layout(&s, "us", NULL, NULL);
    xkb_mod_mask_t ctrl  = mod_bit(s.xkb_map, XKB_MOD_NAME_CTRL);
    xkb_mod_mask_t shift = mod_bit(s.xkb_map, XKB_MOD_NAME_SHIFT);
    xkb_mod_mask_t alt   = mod_bit(s.xkb_map, XKB_MOD_NAME_ALT);
    xkb_mod_mask_t logo  = mod_bit(s.xkb_map, XKB_MOD_NAME_LOGO);
    press(&s, KEY_A, 0, 0);              expect_text("us a", 'a');
    press(&s, KEY_A, shift, 0);          expect_text("us A", 'A');
    press(&s, KEY_1, 0, 0);              expect_text("us 1", '1');
    press(&s, KEY_1, shift, 0);          expect_text("us !", '!');
    press(&s, KEY_SPACE, 0, 0);          expect_key("us space", 32, 0);
    press(&s, KEY_C, ctrl, 0);           expect_key("us Ctrl+C", 'c', MOD_CMD);
    press(&s, KEY_V, ctrl, 0);           expect_key("us Ctrl+V", 'v', MOD_CMD);
    press(&s, KEY_1, ctrl, 0);           expect_key("us Ctrl+1", '1', MOD_CMD);
    press(&s, KEY_1, ctrl | shift, 0);   expect_key("us Ctrl+Shift+1", '1', MOD_CMD | MOD_SHIFT);
    press(&s, KEY_COMMA, ctrl, 0);       expect_key("us Ctrl+,", ',', MOD_CMD);
    press(&s, KEY_LEFTBRACE, ctrl, 0);   expect_key("us Ctrl+[", '[', MOD_CMD);
    press(&s, KEY_SLASH, ctrl, 0);       expect_key("us Ctrl+/", '/', MOD_CMD);
    press(&s, KEY_A, alt, 0);            expect_key("us Alt+A", 'a', MOD_ALT);
    press(&s, KEY_X, logo, 0);           expect_key("us Super+X", 'x', MOD_CTRL);
    press(&s, KEY_X, logo | alt, 0);     expect_key("us Super+Alt+X", 'x', MOD_CTRL | MOD_ALT);
    press(&s, KEY_X, ctrl | logo, 0);    expect_key("us Super+Ctrl+X", 'x', MOD_CMD | MOD_CTRL);
    press(&s, KEY_X, ctrl | shift, 0);   expect_key("us Ctrl+Shift+X", 'x', MOD_CMD | MOD_SHIFT);
    press(&s, KEY_BACKSPACE, logo, 0);   expect_key("us Super+Backspace", 127, MOD_CTRL);
    press(&s, KEY_BACKSPACE, ctrl, 0);   expect_key("us Ctrl+Backspace", 127, MOD_CMD);
    press(&s, KEY_BACKSPACE, ctrl | logo, 0); expect_key("us Super+Ctrl+Backspace", 127, MOD_CMD | MOD_CTRL);
    press(&s, KEY_F, ctrl, 0);           expect_key("us Ctrl+F", 'f', MOD_CMD);
    press(&s, KEY_B, ctrl, 0);           expect_key("us Ctrl+B", 'b', MOD_CMD);
    press(&s, KEY_F, logo, 0);           expect_key("us Super+F", 'f', MOD_CTRL);
    press(&s, KEY_B, logo, 0);           expect_key("us Super+B", 'b', MOD_CTRL);
    for (uint32_t m = 0u; m < 16u; m++) {
        assert(sb_sh_normalize_mods(m) == sb_hk_recorder_mods(m));
    }
    assert(sb_sh_normalize_mods(MOD_CMD | UI_MOD_RIGHT_BUTTON) == (MOD_CTRL | UI_MOD_RIGHT_BUTTON));
    press(&s, KEY_LEFTCTRL, ctrl, 0);    expect_none("us bare Ctrl");
    press(&s, KEY_LEFTSHIFT, shift, 0);  expect_none("us bare Shift");
    sb_sh_xkb_cleanup(&s);

    // 2. French AZERTY: number-row digits, AZERTY letters, AltGr, and dead keys.
    init_layout(&s, "fr", NULL, NULL);
    ctrl  = mod_bit(s.xkb_map, XKB_MOD_NAME_CTRL);
    shift = mod_bit(s.xkb_map, XKB_MOD_NAME_SHIFT);
    xkb_mod_mask_t altgr = mod_bit(s.xkb_map, "Mod5");
    assert(altgr != 0u);
    press(&s, KEY_1, 0, 0);              expect_text("fr plain 1 -> &", '&');
    press(&s, KEY_1, ctrl, 0);           expect_key("fr Ctrl+1", '1', MOD_CMD);
    press(&s, KEY_2, ctrl, 0);           expect_key("fr Ctrl+2 (é)", '2', MOD_CMD);
    press(&s, KEY_0, ctrl, 0);           expect_key("fr Ctrl+0 (à)", '0', MOD_CMD);
    press(&s, KEY_1, ctrl | shift, 0);   expect_key("fr Ctrl+Shift+1", '1', MOD_CMD | MOD_SHIFT);
    press(&s, KEY_Q, ctrl, 0);           expect_key("fr Ctrl+A (KEY_Q)", 'a', MOD_CMD);
    press(&s, KEY_A, ctrl, 0);           expect_key("fr Ctrl+Q (KEY_A)", 'q', MOD_CMD);
    press(&s, KEY_M, ctrl, 0);           expect_key("fr Ctrl+, (KEY_M)", ',', MOD_CMD);
    press(&s, KEY_5, ctrl | altgr, 0);   expect_key("fr Ctrl+AltGr+5 -> [", '[', MOD_CMD);
    press(&s, KEY_E, altgr, 0);          expect_text("fr AltGr+E -> €", 0x20ACu);
    // Dead circumflex (KEY_LEFTBRACE on fr)
    press(&s, KEY_LEFTBRACE, 0, 0);      expect_none("fr dead ^");
    press(&s, KEY_E, 0, 0);              expect_text("fr ^ + e -> ê", 0x00EAu);
    press(&s, KEY_LEFTBRACE, 0, 0);      expect_none("fr dead ^ (upper)");
    press(&s, KEY_LEFTSHIFT, shift, 0);  expect_none("fr Shift during compose");
    press(&s, KEY_E, shift, 0);          expect_text("fr ^ + E -> Ê", 0x00CAu);
    press(&s, KEY_LEFTBRACE, 0, 0);      expect_none("fr dead ^ (space)");
    press(&s, KEY_SPACE, 0, 0);          expect_text("fr ^ + space -> ^", '^');
    // Reset on Escape, shortcut, invalid sequence, and focus loss
    press(&s, KEY_LEFTBRACE, 0, 0);      expect_none("fr dead ^ (esc)");
    press(&s, KEY_ESC, 0, 0);            expect_key("fr Escape", 27, 0);
    press(&s, KEY_E, 0, 0);              expect_text("fr e after esc", 'e');
    press(&s, KEY_LEFTBRACE, 0, 0);      expect_none("fr dead ^ (shortcut)");
    press(&s, KEY_Q, ctrl, 0);           expect_key("fr Ctrl+A cancels compose", 'a', MOD_CMD);
    press(&s, KEY_E, 0, 0);              expect_text("fr e after shortcut", 'e');
    press(&s, KEY_LEFTBRACE, 0, 0);      expect_none("fr dead ^ (invalid)");
    press(&s, KEY_X, 0, 0);              expect_none("fr ^ + x cancelled");
    press(&s, KEY_E, 0, 0);              expect_text("fr e after cancelled", 'e');
    press(&s, KEY_LEFTBRACE, 0, 0);      expect_none("fr dead ^ (blur)");
    sb_sh_xkb_compose_reset(&s);
    press(&s, KEY_E, 0, 0);              expect_text("fr e after reset", 'e');
    sb_sh_xkb_cleanup(&s);

    // 3. Compose fallback when LC_ALL=C (C/Compose is empty on common distros).
    const char *prev_lc = getenv("LC_ALL");
    char *saved_lc = prev_lc ? strdup(prev_lc) : NULL;
    setenv("LC_ALL", "C", 1);
    init_layout(&s, "fr", NULL, NULL);
    press(&s, KEY_LEFTBRACE, 0, 0);      expect_none("fr LC_ALL=C dead ^");
    press(&s, KEY_E, 0, 0);              expect_text("fr LC_ALL=C ^ + e -> ê", 0x00EAu);
    sb_sh_xkb_cleanup(&s);
    if (saved_lc) { setenv("LC_ALL", saved_lc, 1); free(saved_lc); }
    else unsetenv("LC_ALL");

    // 4. German QWERTZ: Ctrl+Z stays 'z', Ctrl+Y stays 'y'.
    init_layout(&s, "de", NULL, NULL);
    ctrl  = mod_bit(s.xkb_map, XKB_MOD_NAME_CTRL);
    altgr = mod_bit(s.xkb_map, "Mod5");
    press(&s, KEY_Y, ctrl, 0);           expect_key("de Ctrl+Z (KEY_Y)", 'z', MOD_CMD);
    press(&s, KEY_Z, ctrl, 0);           expect_key("de Ctrl+Y (KEY_Z)", 'y', MOD_CMD);
    press(&s, KEY_8, ctrl | altgr, 0);   expect_key("de Ctrl+AltGr+8 -> [", '[', MOD_CMD);
    sb_sh_xkb_cleanup(&s);

    // 5. Russian (single non-Latin layout): evdev US-QWERTY fallback for shortcuts.
    init_layout(&s, "ru", NULL, NULL);
    ctrl = mod_bit(s.xkb_map, XKB_MOD_NAME_CTRL);
    press(&s, KEY_A, 0, 0);              expect_text("ru plain A -> ф", 0x0444u);
    press(&s, KEY_A, ctrl, 0);           expect_key("ru Ctrl+A", 'a', MOD_CMD);
    press(&s, KEY_V, ctrl, 0);           expect_key("ru Ctrl+V", 'v', MOD_CMD);
    press(&s, KEY_C, ctrl, 0);           expect_key("ru Ctrl+C", 'c', MOD_CMD);
    press(&s, KEY_K, ctrl, 0);           expect_key("ru Ctrl+K", 'k', MOD_CMD);
    press(&s, KEY_1, ctrl, 0);           expect_key("ru Ctrl+1", '1', MOD_CMD);
    press(&s, KEY_COMMA, ctrl, 0);       expect_key("ru Ctrl+,", ',', MOD_CMD);
    press(&s, KEY_LEFTBRACE, ctrl, 0);   expect_key("ru Ctrl+[", '[', MOD_CMD);
    sb_sh_xkb_cleanup(&s);

    // 6. Multi-layout: non-Latin group respects the user's configured Latin layout.
    init_layout(&s, "fr,ru", NULL, NULL);
    ctrl = mod_bit(s.xkb_map, XKB_MOD_NAME_CTRL);
    press(&s, KEY_Q, ctrl, 1);           expect_key("fr,ru (ru) Ctrl+KEY_Q -> a", 'a', MOD_CMD);
    press(&s, KEY_A, ctrl, 1);           expect_key("fr,ru (ru) Ctrl+KEY_A -> q", 'q', MOD_CMD);
    sb_sh_xkb_cleanup(&s);

    init_layout(&s, "us,ru", "dvorak,", NULL);
    ctrl = mod_bit(s.xkb_map, XKB_MOD_NAME_CTRL);
    press(&s, KEY_S, ctrl, 1);           expect_key("dvorak,ru (ru) Ctrl+KEY_S -> o", 'o', MOD_CMD);
    sb_sh_xkb_cleanup(&s);

    // 7. Arabic: number-row and letter shortcut fallback.
    init_layout(&s, "ara", NULL, NULL);
    ctrl = mod_bit(s.xkb_map, XKB_MOD_NAME_CTRL);
    press(&s, KEY_1, ctrl, 0);           expect_key("ara Ctrl+1", '1', MOD_CMD);
    press(&s, KEY_A, ctrl, 0);           expect_key("ara Ctrl+A", 'a', MOD_CMD);
    sb_sh_xkb_cleanup(&s);

    // 8. UI_MOD_REPEAT is set on repeated EV_KEY (named and shortcut), never on EV_TEXT.
    assert(UI_MOD_REPEAT == 16u);
    init_layout(&s, "us", NULL, NULL);
    ctrl = mod_bit(s.xkb_map, XKB_MOD_NAME_CTRL);
    xkb_state_update_mask(s.xkb_st, 0, 0, 0, 0, 0, 0);
    sb_sh_push_xkb_key(&s, KC(KEY_BACKSPACE), 0, false, false);
    expect_key("us Backspace fresh", 127, 0);
    sb_sh_push_xkb_key(&s, KC(KEY_BACKSPACE), 0, false, true);
    expect_key("us Backspace repeat", 127, UI_MOD_REPEAT);
    xkb_state_update_mask(s.xkb_st, ctrl, 0, 0, 0, 0, 0);
    sb_sh_push_xkb_key(&s, KC(KEY_BACKSPACE), 0, false, false);
    expect_key("us Ctrl+Backspace fresh", 127, MOD_CMD);
    sb_sh_push_xkb_key(&s, KC(KEY_BACKSPACE), 0, false, true);
    expect_key("us Ctrl+Backspace repeat", 127, MOD_CMD | UI_MOD_REPEAT);
    sb_sh_push_xkb_key(&s, KC(KEY_C), 0, false, true);
    expect_key("us Ctrl+C repeat", 'c', MOD_CMD | UI_MOD_REPEAT);
    xkb_state_update_mask(s.xkb_st, 0, 0, 0, 0, 0, 0);
    sb_sh_push_xkb_key(&s, KC(KEY_A), 0, false, true);
    assert(g_nev == 1 && g_evs[0].kind == GUI2_EV_TEXT && g_evs[0].b == 'a' && g_evs[0].mods == 0u);
    clear_evs();
    sb_sh_xkb_cleanup(&s);

    // 9. Wayland repeat state machine: rate <= 0 stops immediately and does not re-arm without a fresh press.
    const uint64_t ms = 1000000uLL;
    SbWlKeyRepeat wr;
    uint32_t out_kc = 0u;
    sb_sh_wl_repeat_init(&wr);
    sb_sh_wl_repeat_set_info(&wr, 25, 400);
    sb_sh_wl_repeat_press(&wr, KC(KEY_BACKSPACE), true, 0uLL);
    assert(wr.active && wr.next_ns == 400uLL * ms);
    assert(!sb_sh_wl_repeat_take(&wr, 399uLL * ms, &out_kc));
    assert(sb_sh_wl_repeat_take(&wr, 400uLL * ms, &out_kc) && out_kc == KC(KEY_BACKSPACE));
    assert(!sb_sh_wl_repeat_take(&wr, 439uLL * ms, &out_kc));
    assert(sb_sh_wl_repeat_take(&wr, 440uLL * ms, &out_kc) && out_kc == KC(KEY_BACKSPACE));
    // Non-repeating key press and unrelated release leave the active key alone.
    sb_sh_wl_repeat_press(&wr, KC(KEY_LEFTCTRL), false, 450uLL * ms);
    sb_sh_wl_repeat_release(&wr, KC(KEY_A));
    assert(wr.active && wr.kc_xkb == KC(KEY_BACKSPACE));
    // rate == 0 stops immediately, and a later positive rate does not re-arm the held key.
    sb_sh_wl_repeat_set_info(&wr, 0, 400);
    assert(!wr.active && wr.rate_hz == 0 && wr.kc_xkb == 0u && wr.next_ns == 0uLL);
    assert(!sb_sh_wl_repeat_take(&wr, 480uLL * ms, &out_kc));
    sb_sh_wl_repeat_press(&wr, KC(KEY_A), true, 500uLL * ms);
    assert(!wr.active);
    sb_sh_wl_repeat_set_info(&wr, 25, 400);
    assert(!wr.active && !sb_sh_wl_repeat_take(&wr, 1000uLL * ms, &out_kc));
    // Fresh press after positive rate arms again; negative rate also disables immediately.
    sb_sh_wl_repeat_press(&wr, KC(KEY_BACKSPACE), true, 1000uLL * ms);
    assert(wr.active);
    sb_sh_wl_repeat_set_info(&wr, -5, 400);
    assert(!wr.active && wr.rate_hz == 0);
    // Defense-in-depth: no 30 Hz fallback if active were ever set with rate_hz <= 0.
    wr.active = true;
    wr.kc_xkb = KC(KEY_BACKSPACE);
    wr.next_ns = 1000uLL * ms;
    assert(!sb_sh_wl_repeat_take(&wr, 2000uLL * ms, &out_kc) && !wr.active);

    // 10. XCB repeat tracker: detectable auto-repeat and legacy same-timestamp release/press pairs.
    SbXcbKeyRepeat xr = { 0 };
    xr.detectable = true;
    assert(!sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_BACKSPACE), 100u));
    assert(sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_BACKSPACE), 500u));
    assert(sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_BACKSPACE), 540u));
    sb_sh_xcb_repeat_release(&xr, (uint8_t)KC(KEY_BACKSPACE), 600u);
    assert(!sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_BACKSPACE), 700u));
    sb_sh_xcb_repeat_reset(&xr);
    assert(!sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_BACKSPACE), 800u));

    memset(&xr, 0, sizeof(xr));
    xr.detectable = false;
    assert(!sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_BACKSPACE), 100u));
    sb_sh_xcb_repeat_release(&xr, (uint8_t)KC(KEY_BACKSPACE), 500u);
    assert(sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_BACKSPACE), 500u));
    sb_sh_xcb_repeat_release(&xr, (uint8_t)KC(KEY_BACKSPACE), 540u);
    assert(!sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_BACKSPACE), 700u));
    sb_sh_xcb_repeat_release(&xr, (uint8_t)KC(KEY_BACKSPACE), 800u);
    assert(!sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_A), 800u));
    sb_sh_xcb_repeat_release(&xr, (uint8_t)KC(KEY_BACKSPACE), 900u);
    sb_sh_xcb_repeat_reset(&xr);
    assert(!sb_sh_xcb_repeat_press(&xr, (uint8_t)KC(KEY_BACKSPACE), 900u));

    // 11. Keypad navigation keys match dedicated keys with Num Lock off, and type digits/dot with Num Lock on.
    _Static_assert(XKB_KEY_KP_Prior == XKB_KEY_KP_Page_Up, "KP_Prior and KP_Page_Up share a keysym");
    _Static_assert(XKB_KEY_KP_Next == XKB_KEY_KP_Page_Down, "KP_Next and KP_Page_Down share a keysym");
    init_layout(&s, "us", NULL, NULL);
    xkb_mod_mask_t num = mod_bit(s.xkb_map, XKB_MOD_NAME_NUM);
    assert(num != 0u);
    press(&s, KEY_KP8, 0, 0);     expect_key("kp Up (numlock off)", 0xF700, 0);
    press(&s, KEY_KP2, 0, 0);     expect_key("kp Down (numlock off)", 0xF701, 0);
    press(&s, KEY_KP4, 0, 0);     expect_key("kp Left (numlock off)", 0xF702, 0);
    press(&s, KEY_KP6, 0, 0);     expect_key("kp Right (numlock off)", 0xF703, 0);
    press(&s, KEY_KPDOT, 0, 0);   expect_key("kp Delete (numlock off)", 0xF728, 0);
    press(&s, KEY_KP7, 0, 0);     expect_key("kp Home (numlock off)", 0xF729, 0);
    press(&s, KEY_KP1, 0, 0);     expect_key("kp End (numlock off)", 0xF72B, 0);
    press(&s, KEY_KP9, 0, 0);     expect_key("kp Page_Up (numlock off)", 0xF72C, 0);
    press(&s, KEY_KP3, 0, 0);     expect_key("kp Page_Down (numlock off)", 0xF72D, 0);
    press(&s, KEY_KPENTER, 0, 0); expect_key("kp Enter (numlock off)", 13, 0);

    // Num Lock locked: keypad keys emit digits/decimal while KP_Enter still submits.
    const struct { uint32_t ev; uint32_t cp; const char *label; } kp_num[] = {
        { KEY_KP1, '1', "kp 1 (numlock on)" },
        { KEY_KP2, '2', "kp 2 (numlock on)" },
        { KEY_KP3, '3', "kp 3 (numlock on)" },
        { KEY_KP4, '4', "kp 4 (numlock on)" },
        { KEY_KP6, '6', "kp 6 (numlock on)" },
        { KEY_KP7, '7', "kp 7 (numlock on)" },
        { KEY_KP8, '8', "kp 8 (numlock on)" },
        { KEY_KP9, '9', "kp 9 (numlock on)" },
        { KEY_KPDOT, '.', "kp . (numlock on)" },
    };
    for (size_t i = 0; i < sizeof(kp_num) / sizeof(kp_num[0]); i++) {
        xkb_state_update_mask(s.xkb_st, 0, 0, num, 0, 0, 0);
        sb_sh_push_xkb_key(&s, KC(kp_num[i].ev), 0, false, false);
        expect_text(kp_num[i].label, kp_num[i].cp);
    }
    xkb_state_update_mask(s.xkb_st, 0, 0, num, 0, 0, 0);
    sb_sh_push_xkb_key(&s, KC(KEY_KPENTER), 0, false, false);
    expect_key("kp Enter (numlock on)", 13, 0);
    sb_sh_xkb_cleanup(&s);

    printf("keys_linux_test: unit tests passed\n");
}

#ifdef SB_TEST_X11
// Minimal GPU/helper stubs so shell_linux_display.c links without wgpu-native.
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
static void run_cmd(const char *cmd) {
    int rc = system(cmd);
    if (rc != 0) {
        fprintf(stderr, "FAIL: command failed (%d): %s\n", rc, cmd);
        exit(1);
    }
}

static void pump_until(LinuxShell *s, Display *dpy, size_t want_evs, int max_ms) {
    XSync(dpy, False);
    for (int elapsed = 0; elapsed <= max_ms; elapsed += 10) {
        sb_sh_display_pump(s);
        if (g_nev >= want_evs && want_evs > 0) return;
        usleep(10000);
    }
    sb_sh_display_pump(s);
}

static void xtest_tap(Display *dpy, uint32_t evdev_key) {
    XTestFakeKeyEvent(dpy, KC(evdev_key), True, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(evdev_key), False, CurrentTime);
    XSync(dpy, False);
}

static void xtest_chord(Display *dpy, uint32_t mod_evdev, uint32_t key_evdev) {
    XTestFakeKeyEvent(dpy, KC(mod_evdev), True, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(key_evdev), True, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(key_evdev), False, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(mod_evdev), False, CurrentTime);
    XSync(dpy, False);
}

static void open_xcb_shell(LinuxShell *s, Display *dpy) {
    memset(s, 0, sizeof(*s));
    s->w_pt = 400;
    s->h_pt = 300;
    s->ui_scale = 1.0f;
    assert(sb_sh_try_xcb(s));
    assert(s->xcb_xkb_event_base != 0u);
    pump_until(s, dpy, 0, 80);
    XSetInputFocus(dpy, (Window)s->xcb_win, RevertToPointerRoot, CurrentTime);
    pump_until(s, dpy, 0, 50);
    clear_evs();
}

static void run_x11_tests(void) {
    Display *dpy = XOpenDisplay(NULL);
    assert(dpy && "DISPLAY must point to a running Xvfb");
    int ev_b = 0, err_b = 0, maj = 0, min = 0;
    assert(XTestQueryExtension(dpy, &ev_b, &err_b, &maj, &min));

    LinuxShell s;

    // Row 1 & 4: French Ctrl+1, Ctrl+A, and ^ then e -> ê.
    run_cmd("setxkbmap -option '' fr");
    open_xcb_shell(&s, dpy);
    xtest_chord(dpy, KEY_LEFTCTRL, KEY_1);
    pump_until(&s, dpy, 1, 500);
    expect_key("x11 fr Ctrl+1", '1', MOD_CMD);

    xtest_chord(dpy, KEY_LEFTCTRL, KEY_Q);
    pump_until(&s, dpy, 1, 500);
    expect_key("x11 fr Ctrl+A", 'a', MOD_CMD);

    xtest_tap(dpy, KEY_LEFTBRACE);
    pump_until(&s, dpy, 0, 50);
    expect_none("x11 fr dead ^");
    xtest_tap(dpy, KEY_E);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 fr ^ + e -> ê", 0x00EAu);

    // Row 6: Live layout change fr -> de while running (KEY_Y is 'y' on fr, 'z' on de).
    xtest_tap(dpy, KEY_Y);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 fr KEY_Y -> y", 'y');

    run_cmd("setxkbmap -option '' de");
    pump_until(&s, dpy, 0, 150);
    clear_evs();

    xtest_tap(dpy, KEY_Y);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 fr->de KEY_Y -> z", 'z');

    xtest_chord(dpy, KEY_LEFTCTRL, KEY_Y);
    pump_until(&s, dpy, 1, 500);
    expect_key("x11 de Ctrl+Z", 'z', MOD_CMD);
    sb_sh_display_cleanup(&s);

    // Row 2 & 3: Russian Ctrl+A and Ctrl+V.
    run_cmd("setxkbmap -option '' ru");
    open_xcb_shell(&s, dpy);
    xtest_chord(dpy, KEY_LEFTCTRL, KEY_A);
    pump_until(&s, dpy, 1, 500);
    expect_key("x11 ru Ctrl+A", 'a', MOD_CMD);

    xtest_chord(dpy, KEY_LEFTCTRL, KEY_V);
    pump_until(&s, dpy, 1, 500);
    expect_key("x11 ru Ctrl+V", 'v', MOD_CMD);
    sb_sh_display_cleanup(&s);

    // Row 5: Second layout (us,ru -option grp:shifts_toggle): toggle to ru and back to us.
    run_cmd("setxkbmap -option '' us,ru -option grp:shifts_toggle");
    open_xcb_shell(&s, dpy);
    xtest_tap(dpy, KEY_A);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 us,ru group 0 -> a", 'a');

    XTestFakeKeyEvent(dpy, KC(KEY_LEFTSHIFT), True, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(KEY_RIGHTSHIFT), True, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(KEY_RIGHTSHIFT), False, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(KEY_LEFTSHIFT), False, CurrentTime);
    pump_until(&s, dpy, 0, 80);
    clear_evs();
    assert(s.xcb_xkb_group == 1u);

    xtest_tap(dpy, KEY_A);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 us,ru group 1 -> ф", 0x0444u);

    xtest_chord(dpy, KEY_LEFTCTRL, KEY_A);
    pump_until(&s, dpy, 1, 500);
    expect_key("x11 us,ru group 1 Ctrl+A", 'a', MOD_CMD);

    XTestFakeKeyEvent(dpy, KC(KEY_LEFTSHIFT), True, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(KEY_RIGHTSHIFT), True, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(KEY_RIGHTSHIFT), False, CurrentTime);
    XTestFakeKeyEvent(dpy, KC(KEY_LEFTSHIFT), False, CurrentTime);
    pump_until(&s, dpy, 0, 80);
    clear_evs();
    assert(s.xcb_xkb_group == 0u);

    xtest_tap(dpy, KEY_A);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 us,ru back to group 0 -> a", 'a');
    sb_sh_display_cleanup(&s);

    // US sanity check.
    run_cmd("setxkbmap -option '' us");
    open_xcb_shell(&s, dpy);
    xtest_tap(dpy, KEY_H);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 us h", 'h');
    xtest_chord(dpy, KEY_LEFTCTRL, KEY_C);
    pump_until(&s, dpy, 1, 500);
    expect_key("x11 us Ctrl+C", 'c', MOD_CMD);
    xtest_chord(dpy, KEY_LEFTCTRL, KEY_V);
    pump_until(&s, dpy, 1, 500);
    expect_key("x11 us Ctrl+V", 'v', MOD_CMD);
    xtest_chord(dpy, KEY_LEFTCTRL, KEY_1);
    pump_until(&s, dpy, 1, 500);
    expect_key("x11 us Ctrl+1", '1', MOD_CMD);

    // #1059: Swap A and Q via XChangeKeyboardMapping (same request as xmodmap), leaving
    // _XKB_RULES_NAMES as "us". Both live reload and a fresh shell must type "aqw".
    KeySym syms_a[2] = { 'a', 'A' };
    KeySym syms_q[2] = { 'q', 'Q' };
    XChangeKeyboardMapping(dpy, (int)KC(KEY_Q), 2, syms_a, 1);
    XChangeKeyboardMapping(dpy, (int)KC(KEY_A), 2, syms_q, 1);
    XSync(dpy, False);
    pump_until(&s, dpy, 0, 150);
    clear_evs();
    xtest_tap(dpy, KEY_Q);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 xmodmap live KEY_Q -> a", 'a');
    xtest_tap(dpy, KEY_A);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 xmodmap live KEY_A -> q", 'q');
    xtest_tap(dpy, KEY_W);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 xmodmap live KEY_W -> w", 'w');
    sb_sh_display_cleanup(&s);

    open_xcb_shell(&s, dpy);
    xtest_tap(dpy, KEY_Q);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 xmodmap startup KEY_Q -> a", 'a');
    xtest_tap(dpy, KEY_A);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 xmodmap startup KEY_A -> q", 'q');
    xtest_tap(dpy, KEY_W);
    pump_until(&s, dpy, 1, 500);
    expect_text("x11 xmodmap startup KEY_W -> w", 'w');
    sb_sh_display_cleanup(&s);
    run_cmd("setxkbmap -option '' us");

    XCloseDisplay(dpy);
    printf("keys_linux_test: X11/Xvfb integration tests passed\n");
}
#endif

#ifdef SB_XKB_TEST_HOOK
typedef struct xkb_keymap *(*SbXkbTestDeviceFn)(struct xkb_context *ctx, xcb_connection_t *conn);
extern SbXkbTestDeviceFn sb_sh_xkb_test_device_fn;
extern bool sb_sh_xkb_test_device_override;

static const char *g_fake_dev_layout = NULL;
static int g_fake_dev_calls = 0;

static struct xkb_keymap *fake_dev_keymap(struct xkb_context *ctx, xcb_connection_t *conn) {
    (void)conn;
    g_fake_dev_calls++;
    if (!g_fake_dev_layout) return NULL;
    struct xkb_rule_names rn = { .rules = "evdev", .model = "pc105", .layout = g_fake_dev_layout };
    return xkb_keymap_new_from_names(ctx, &rn, XKB_KEYMAP_COMPILE_NO_FLAGS);
}

// #1059: Prefer the live X11 device keymap over _XKB_RULES_NAMES and force-reload on
// XkbMapNotify / XkbNewKeyboardNotify even when _XKB_RULES_NAMES has not changed.
static void test_x11_device_keymap_reload(void) {
    int dummy_conn = 0;
    LinuxShell s = { 0 };
    s.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    assert(s.xkb_ctx != NULL);
    s.xcb_conn = (xcb_connection_t *)&dummy_conn;
    s.xcb_xkb_event_base = 85u;
    s.xcb_xkb_rules_atom = XCB_ATOM_NONE; // no xcb_get_property traffic on dummy_conn
    s.xcb_xkb_rules_len = UINT16_MAX;

    sb_sh_xkb_test_device_override = true;
    sb_sh_xkb_test_device_fn = fake_dev_keymap;
    g_fake_dev_calls = 0;

    // 1. Initial load uses device keymap ("fr": KEY_Q -> 'a', KEY_A -> 'q').
    g_fake_dev_layout = "fr";
    sb_sh_xcb_xkb_reload(&s, true);
    assert(g_fake_dev_calls == 1 && s.xkb_map != NULL);
    assert(xkb_state_key_get_utf32(s.xkb_st, KC(KEY_Q)) == 'a');
    assert(xkb_state_key_get_utf32(s.xkb_st, KC(KEY_A)) == 'q');

    // 2. Non-forced reload with unchanged _XKB_RULES_NAMES (len 0) stays cached.
    g_fake_dev_layout = "us";
    sb_sh_xcb_xkb_reload(&s, false);
    assert(g_fake_dev_calls == 1);
    assert(xkb_state_key_get_utf32(s.xkb_st, KC(KEY_Q)) == 'a');

    // 3. XkbMapNotify (type 1) forces a reload from the device even with unchanged rules.
    uint8_t ev[32] = { 0 };
    ev[0] = 85u;
    ev[1] = 1u;
    sb_sh_xcb_xkb_handle_event(&s, (const xcb_generic_event_t *)ev);
    assert(g_fake_dev_calls == 2);
    assert(xkb_state_key_get_utf32(s.xkb_st, KC(KEY_Q)) == 'q');

    // 4. XkbNewKeyboardNotify (type 0) also forces a reload.
    g_fake_dev_layout = "de";
    ev[1] = 0u;
    sb_sh_xcb_xkb_handle_event(&s, (const xcb_generic_event_t *)ev);
    assert(g_fake_dev_calls == 3);
    assert(xkb_state_key_get_utf32(s.xkb_st, KC(KEY_Y)) == 'z');

    // 5. Missing libxkbcommon-x11 (NULL device keymap) falls back cleanly to default keymap.
    sb_sh_xkb_cleanup(&s);
    s.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    s.xcb_xkb_rules_len = UINT16_MAX;
    g_fake_dev_layout = NULL;
    sb_sh_xcb_xkb_reload(&s, true);
    assert(s.xkb_map != NULL && s.xkb_st != NULL);

    sb_sh_xkb_test_device_override = false;
    sb_sh_xkb_test_device_fn = NULL;
    sb_sh_xkb_cleanup(&s);
    printf("keys_linux_test: device keymap reload unit test passed\n");
}
#endif

int main(int argc, char **argv) {
    run_unit_tests();
#ifdef SB_XKB_TEST_HOOK
    test_x11_device_keymap_reload();
#endif
#ifdef SB_TEST_X11
    if (argc > 1 && strcmp(argv[1], "--x11") == 0) {
        run_x11_tests();
    }
#else
    (void)argc; (void)argv;
#endif
    return 0;
}
