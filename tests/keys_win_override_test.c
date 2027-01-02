// clang -std=c23 -O2 -Wall -Wextra -Werror tests/keys_win_override_test.c -o .build/keys_win_override_test
// Pure checks for the opt-in Windows WH_KEYBOARD_LL hotkey override table and state machine (#1619).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/keys_win_core.h"
#include "../libs/ui/win/shortcut_win_core.h"

static void assert_ov_pass(SbWinOverrideAction a) {
    assert(!a.swallow && !a.send_mask && a.fire_id == 0u);
}

static void test_hook_wanted_and_flag(void) {
    assert(UI_WIN_MOD_OVERRIDE == 0x10000u);
    assert((UI_WIN_MOD_OVERRIDE & SB_WIN_SUMMON_MOD_MASK) == 0u);
    assert(!sb_win_keys_hook_wanted(false, false, false, 0u, false, false));
    assert(sb_win_keys_hook_wanted(false, false, false, 0u, false, true));
    assert(sb_win_keys_hook_wanted(true, false, false, 0u, false, false));
    assert(sb_win_keys_hook_wanted(false, false, false, 0u, true, true));
}

static void test_hard_blocked_chords(void) {
    const uint32_t ctrl = SB_WIN_MOD_CMD;
    const uint32_t shift = SB_WIN_MOD_SHIFT;
    const uint32_t alt = SB_WIN_MOD_ALT;
    const uint32_t win = SB_WIN_MOD_CTRL;

    // Kernel, winlogon, GPU reset, Escape, bare F12, and window-switcher Tab chords.
    assert(sb_win_override_hard_blocked(SB_WIN_VK_L, win));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_DELETE, ctrl | alt));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_B, win | ctrl | shift));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_TAB, win));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_TAB, win | shift));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_TAB, alt));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_TAB, alt | shift));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_TAB, ctrl | alt));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_ESCAPE, ctrl | shift));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_ESCAPE, ctrl));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_ESCAPE, alt));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_F12, 0u));
    assert(sb_win_override_hard_blocked(UI_WIN_MASK_VK, win));
    assert(sb_win_override_hard_blocked(UI_WIN_VK_NONAME, win));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_LWIN, 0u));
    assert(sb_win_override_hard_blocked(SB_WIN_VK_RWIN, win));
    assert(sb_win_override_hard_blocked(0u, win));
    assert(sb_win_override_hard_blocked(256u, win));

    // Overridable Windows-owned chords.
    assert(!sb_win_override_hard_blocked('V', win));
    assert(!sb_win_override_hard_blocked('N', win));
    assert(!sb_win_override_hard_blocked(' ', win));
    assert(!sb_win_override_hard_blocked(UI_WIN_VK_OEM_PERIOD, win));
    assert(!sb_win_override_hard_blocked(UI_WIN_VK_OEM_1, win));
    assert(!sb_win_override_hard_blocked('S', win | shift));
    assert(!sb_win_override_hard_blocked('E', win));
    assert(!sb_win_override_hard_blocked('R', win));
    assert(!sb_win_override_hard_blocked('L', win | shift));
    assert(!sb_win_override_hard_blocked(SB_WIN_VK_F12, ctrl));
    assert(!sb_win_override_hard_blocked(SB_WIN_VK_F1, 0u));
    assert(!sb_win_override_hard_blocked(SB_WIN_VK_TAB, ctrl));
    assert(!sb_win_override_hard_blocked(SB_WIN_VK_TAB, win | ctrl | alt));

    SbWinOverrideMap map = { 0 };
    assert(!sb_win_override_map_bind(&map, 1u, SB_WIN_VK_L, win));
    assert(!sb_win_override_map_bind(&map, 1u, SB_WIN_VK_TAB, alt));
    assert(!sb_win_override_map_bind(&map, 1u, SB_WIN_VK_TAB, win));
    assert(!sb_win_override_map_bind(&map, 1u, SB_WIN_VK_DELETE, ctrl | alt));
    assert(!sb_win_override_map_bind(&map, 1u, SB_WIN_VK_B, win | ctrl | shift));
    assert(!sb_win_override_map_bind(&map, 1u, SB_WIN_VK_F12, 0u));
    assert(!sb_win_override_map_bind(&map, 1u, 'V', 0u));
    assert(!sb_win_override_map_bind(&map, 1u, 'V', shift));
    assert(!sb_win_override_map_bind(&map, 1u, 'V', win | UI_WIN_MOD_OVERRIDE));
    assert(!sb_win_override_map_bind(&map, 0u, 'V', win));
    assert(!sb_win_override_map_bind(&map, 0x80000000u, 'V', win));
    assert(map.count == 0u);
}

static void test_map_add_replace_remove_full_clear(void) {
    const uint32_t win = SB_WIN_MOD_CTRL;
    const uint32_t alt = SB_WIN_MOD_ALT;
    SbWinOverrideMap map = { 0 };

    // Bind summon (id 1) and custom (id 100), reject duplicate chord on another id.
    assert(sb_win_override_map_bind(&map, 1u, ' ', win));
    assert(sb_win_override_map_bind(&map, 100u, 'V', win));
    assert(map.count == 2u);
    assert(sb_win_override_map_find(&map, ' ', win) == 1u);
    assert(sb_win_override_map_find(&map, 'V', win) == 100u);
    assert(!sb_win_override_map_bind(&map, 101u, 'V', win));
    assert(map.count == 2u);

    // Replace existing id in place (no count growth, old chord freed).
    assert(sb_win_override_map_bind(&map, 100u, 'N', win));
    assert(map.count == 2u);
    assert(sb_win_override_map_find(&map, 'V', win) == 0u);
    assert(sb_win_override_map_find(&map, 'N', win) == 100u);
    assert(sb_win_override_map_bind(&map, 100u, 'N', win));
    assert(map.count == 2u);

    // Unbind existing and missing ids.
    assert(!sb_win_override_map_unbind(&map, 999u));
    assert(sb_win_override_map_unbind(&map, 1u));
    assert(map.count == 1u);
    assert(sb_win_override_map_find(&map, ' ', win) == 0u);
    assert(sb_win_override_map_find(&map, 'N', win) == 100u);

    // Fill to SB_WIN_OVERRIDE_MAX (32), reject 33rd, allow replacing an existing slot while full.
    sb_win_override_map_clear(&map);
    assert(map.count == 0u);
    for (uint32_t i = 0u; i < SB_WIN_OVERRIDE_MAX; i++) {
        uint32_t vk = (i < 26u) ? ('A' + i) : ('0' + (i - 26u));
        assert(sb_win_override_map_bind(&map, 100u + i, vk, alt));
    }
    assert(map.count == SB_WIN_OVERRIDE_MAX);
    assert(!sb_win_override_map_bind(&map, 200u, '9', alt));
    assert(sb_win_override_map_bind(&map, 100u, '9', alt));
    assert(map.count == SB_WIN_OVERRIDE_MAX);
    assert(sb_win_override_map_find(&map, '9', alt) == 100u);
    assert(sb_win_override_map_find(&map, 'A', alt) == 0u);

    // Removing one slot allows a new binding; clear empties everything and drops hook need.
    assert(sb_win_override_map_unbind(&map, 110u));
    assert(map.count == SB_WIN_OVERRIDE_MAX - 1u);
    assert(sb_win_override_map_bind(&map, 200u, 'A', alt));
    assert(map.count == SB_WIN_OVERRIDE_MAX);
    sb_win_override_map_clear(&map);
    assert(map.count == 0u);
    assert(!sb_win_keys_hook_wanted(false, false, false, 0u, false, map.count != 0u));
}

static void test_step_match_repeat_keyup_and_mask(void) {
    const uint32_t ctrl = SB_WIN_MOD_CMD;
    const uint32_t shift = SB_WIN_MOD_SHIFT;
    const uint32_t alt = SB_WIN_MOD_ALT;
    const uint32_t win = SB_WIN_MOD_CTRL;

    SbWinOverrideMap map = { 0 };
    SbWinOverrideState st = { 0 };
    assert(sb_win_override_map_bind(&map, 100u, 'V', win));
    assert(sb_win_override_map_bind(&map, 101u, 'N', win));
    assert(sb_win_override_map_bind(&map, 102u, 'K', alt));
    assert(sb_win_override_map_bind(&map, 103u, 'K', ctrl | shift));
    assert(sb_win_override_map_bind(&map, 104u, SB_WIN_VK_F1, 0u));

    // Exact modifier match: Win+Shift+V, Ctrl+V, and bare V pass through.
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win | shift, .down = true }));
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = ctrl, .down = true }));
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = 0u, .down = true }));
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = false }));
    assert(!sb_win_override_has_pending(&st));

    // Modifier keys themselves always pass through.
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = SB_WIN_VK_LWIN, .mods = win, .down = true }));

    // Win+V fires, swallows, and requests mask key (0xE8) to suppress Start menu.
    SbWinOverrideAction a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = true });
    assert(a.swallow && a.send_mask && a.fire_id == 100u);
    assert(sb_win_override_has_pending(&st));

    // Auto-repeat while held is swallowed without re-firing or re-masking.
    SbWinOverrideAction rep = sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = true });
    assert(rep.swallow && !rep.send_mask && rep.fire_id == 0u);

    // Matching V key-up is swallowed even after Win lifted first.
    SbWinOverrideAction up = sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = 0u, .down = false });
    assert(up.swallow && !up.send_mask && up.fire_id == 0u);
    assert(!sb_win_override_has_pending(&st));

    // Win+N works independently.
    a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'N', .mods = win, .down = true });
    assert(a.swallow && a.send_mask && a.fire_id == 101u);
    up = sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'N', .mods = win, .down = false });
    assert(up.swallow && !up.send_mask && up.fire_id == 0u);

    // Alt+K requests mask key; Ctrl+Shift+K and bare F1 do not need a mask key.
    a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'K', .mods = alt, .down = true });
    assert(a.swallow && a.send_mask && a.fire_id == 102u);
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'K', .mods = alt, .down = false }).swallow);

    a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'K', .mods = ctrl | shift, .down = true });
    assert(a.swallow && !a.send_mask && a.fire_id == 103u);
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'K', .mods = 0u, .down = false }).swallow);

    a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = SB_WIN_VK_F1, .mods = 0u, .down = true });
    assert(a.swallow && !a.send_mask && a.fire_id == 104u);
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = SB_WIN_VK_F1, .mods = 0u, .down = false }).swallow);

    // Missed key-up followed by an unrelated bare V clears the swallowed bit and passes through.
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = true }).fire_id == 100u);
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = 0u, .down = true }));
    assert(!sb_win_override_has_pending(&st));
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = 0u, .down = false }));
}

static void test_step_guards(void) {
    const uint32_t win = SB_WIN_MOD_CTRL;
    SbWinOverrideMap map = { 0 };
    SbWinOverrideState st = { 0 };
    assert(sb_win_override_map_bind(&map, 100u, 'V', win));

    // Injected events, recorder-active, headless, and non-Hyperkey chords under hyper_held do not fire.
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = true, .injected = true }));
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = UI_WIN_MASK_VK, .mods = win, .down = true, .injected = true }));
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = true, .recorder_active = true }));
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = true, .headless = true }));
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = true, .hyper_held = true }));
    assert(!sb_win_override_has_pending(&st));

    // If a key-down was swallowed before recorder opened or slot was removed, its key-up still drains.
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = true }).fire_id == 100u);
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = false, .injected = true }));
    assert(sb_win_override_has_pending(&st));
    assert(sb_win_override_map_unbind(&map, 100u));
    SbWinOverrideAction drain = sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = 0u, .down = false, .recorder_active = true });
    assert(drain.swallow && !drain.send_mask && drain.fire_id == 0u);
    assert(!sb_win_override_has_pending(&st));

    // Defense-in-depth: even a corrupted map containing Win+L is never swallowed.
    map.slots[0] = (SbWinOverrideSlot){ .id = 77u, .vk = SB_WIN_VK_L, .mods = win };
    map.count = 1u;
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = SB_WIN_VK_L, .mods = win, .down = true }));

    // Headless and reset clear pending swallowed bits.
    assert(sb_win_override_map_bind(&map, 100u, 'V', win));
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = true }).fire_id == 100u);
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'V', .mods = win, .down = false, .headless = true }));
    assert(!sb_win_override_has_pending(&st));
}

static void test_hyperkey_overrides(void) {
    const uint32_t ctrl = SB_WIN_MOD_CMD;
    const uint32_t shift = SB_WIN_MOD_SHIFT;
    const uint32_t alt = SB_WIN_MOD_ALT;
    const uint32_t win = SB_WIN_MOD_CTRL;
    const uint32_t hyper = ctrl | alt | win;
    const uint32_t hyper_s = hyper | shift;

    assert(sb_win_hyper_mods(false) == hyper);
    assert(sb_win_hyper_mods(true) == hyper_s);

    SbWinOverrideMap map = { 0 };
    SbWinOverrideState st = { 0 };
    assert(sb_win_override_map_bind(&map, 200u, 'K', hyper));
    assert(sb_win_override_map_bind(&map, 201u, 'K', hyper_s));
    assert(sb_win_override_map_bind(&map, 202u, 'J', hyper));
    assert(sb_win_override_map_bind(&map, 203u, SB_WIN_VK_CAPITAL, hyper));

    // #1864: Hyperkey+K before deferred modifier injection (OS mods == 0) fires and swallows
    // without sending a spurious 0xE8 mask key (neither Win nor Alt is down in the OS).
    SbWinOverrideAction a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = 'K', .mods = 0u, .down = true, .hyper_held = true, .hyper_shift = false,
    });
    assert(a.swallow && !a.send_mask && a.fire_id == 200u);
    SbWinOverrideAction rep = sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = 'K', .mods = 0u, .down = true, .hyper_held = true, .hyper_shift = false,
    });
    assert(rep.swallow && !rep.send_mask && rep.fire_id == 0u);
    // Key-up stays swallowed even after Hyperkey lifts first.
    SbWinOverrideAction up = sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = 'K', .mods = 0u, .down = false, .hyper_held = false,
    });
    assert(up.swallow && !up.send_mask && up.fire_id == 0u);
    assert(!sb_win_override_has_pending(&st));

    // Hyperkey+K when Ctrl+Alt+Win were already injected into the OS also fires and masks.
    a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = 'K', .mods = hyper, .down = true, .hyper_held = true, .hyper_shift = false,
    });
    assert(a.swallow && a.send_mask && a.fire_id == 200u);
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'K', .down = false }).swallow);

    // Same chord held by hand still fires and masks.
    a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = 'K', .mods = hyper, .down = true, .hyper_held = false,
    });
    assert(a.swallow && a.send_mask && a.fire_id == 200u);
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'K', .down = false }).swallow);

    // Include Shift on matches Ctrl+Alt+Win+Shift+K and does not match Ctrl+Alt+Win+J.
    a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = 'K', .mods = 0u, .down = true, .hyper_held = true, .hyper_shift = true,
    });
    assert(a.swallow && !a.send_mask && a.fire_id == 201u);
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'K', .down = false }).swallow);
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = 'J', .mods = 0u, .down = true, .hyper_held = true, .hyper_shift = true,
    }));

    // Include Shift off with physical Shift held matches Ctrl+Alt+Win+Shift+K.
    a = sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = 'K', .mods = shift, .down = true, .hyper_held = true, .hyper_shift = false,
    });
    assert(a.swallow && !a.send_mask && a.fire_id == 201u);
    assert(sb_win_override_step(&st, &map, (SbWinOverrideEvent){ .vk = 'K', .down = false }).swallow);

    // The Hyperkey itself and recorder-active events always pass through.
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = SB_WIN_VK_CAPITAL, .mods = 0u, .down = true, .hyper_held = true, .is_hyper_key = true,
    }));
    assert_ov_pass(sb_win_override_step(&st, &map, (SbWinOverrideEvent){
        .vk = 'K', .mods = 0u, .down = true, .hyper_held = true, .recorder_active = true,
    }));
    assert(!sb_win_override_has_pending(&st));
}

int main(void) {
    test_hook_wanted_and_flag();
    test_hard_blocked_chords();
    test_map_add_replace_remove_full_clear();
    test_step_match_repeat_keyup_and_mask();
    test_step_guards();
    test_hyperkey_overrides();
    printf("keys_win_override_test: ok\n");
    return 0;
}
