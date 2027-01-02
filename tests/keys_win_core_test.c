// clang -std=c23 -O2 -Wall -Wextra -Werror tests/keys_win_core_test.c -o .build/keys_win_core_test
// Pure checks for the Windows Copilot-key hook state machine (libs/switchblade_host/win/keys_win_core.h).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/keys_win_core.h"
#include "../libs/ui/win/shortcut_win_core.h"

#define TEST_VK_LWIN 0x5Bu
#define TEST_VK_RWIN 0x5Cu
#define TEST_VK_LSHIFT 0xA0u
#define TEST_VK_RSHIFT 0xA1u
#define TEST_VK_F22 0x85u
#define TEST_VK_F24 0x87u

static void assert_pass(SbCopilotAction a) {
    assert(!a.swallow && !a.send_mask && !a.toggle);
}

static void test_sentinel_and_hook_wanted(void) {
    const uint64_t win_shift = SB_WIN_MOD_CTRL | SB_WIN_MOD_SHIFT;
    assert(sb_win_is_copilot_summon(SB_WIN_SUMMON_KEY_COPILOT, win_shift));
    assert(!sb_win_is_copilot_summon(0xFFFFu, win_shift));
    assert(!sb_win_is_copilot_summon(49u, win_shift));
    assert(!sb_win_is_copilot_summon(SB_WIN_SUMMON_KEY_COPILOT, 0u));
    assert(!sb_win_is_copilot_summon(SB_WIN_SUMMON_KEY_COPILOT, SB_WIN_MOD_CTRL));
    assert(!sb_win_is_copilot_summon(SB_WIN_SUMMON_KEY_COPILOT, SB_WIN_MOD_SHIFT));
    assert(!sb_win_is_copilot_summon(SB_WIN_SUMMON_KEY_COPILOT, win_shift | SB_WIN_MOD_CMD));
    assert(!sb_win_is_copilot_summon(SB_WIN_SUMMON_KEY_COPILOT, win_shift | SB_WIN_MOD_ALT));

    assert(!sb_win_keys_hook_wanted(false, false, false, 0u, false, false));
    assert(sb_win_keys_hook_wanted(true, false, false, 0u, false, false));
    assert(sb_win_keys_hook_wanted(false, true, false, 0u, false, false));
    assert(sb_win_keys_hook_wanted(false, false, true, 0u, false, false));
    assert(sb_win_keys_hook_wanted(false, false, false, SB_WIN_MOD_CMD, false, false));
    assert(sb_win_keys_hook_wanted(false, false, false, 0u, true, false));
    assert(sb_win_keys_hook_wanted(true, true, true, SB_WIN_MOD_SHIFT, true, true));
}

static void test_copilot_press_repeat_release(void) {
    SbCopilotState st = { 0 };

    // Disabled: Win+Shift+F23 passes through untouched.
    assert_pass(sb_copilot_step(&st, false, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true,
    }));
    assert(!st.f23_down);

    // Full Copilot press: Win and Shift pass through; F23 down toggles and masks immediately.
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = TEST_VK_LWIN, .down = true }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = TEST_VK_LSHIFT, .down = true, .win_down = true }));

    SbCopilotAction down = sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true,
    });
    assert(down.swallow && down.send_mask && down.toggle && st.f23_down);

    // Auto-repeat while held is swallowed without re-toggling or re-masking.
    SbCopilotAction rep = sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true,
    });
    assert(rep.swallow && !rep.send_mask && !rep.toggle && st.f23_down);

    // Matching F23 up is swallowed; Win and Shift up always pass through (never stuck).
    SbCopilotAction up = sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = false, .win_down = true, .shift_down = true,
    });
    assert(up.swallow && !up.send_mask && !up.toggle && !st.f23_down);

    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = TEST_VK_LSHIFT, .down = false, .win_down = true }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = TEST_VK_LWIN, .down = false }));

    // Alternate release order: Win and Shift lift before F23 up; F23 up is still swallowed.
    down = sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true,
    });
    assert(down.swallow && down.send_mask && down.toggle);
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = TEST_VK_RWIN, .down = false, .shift_down = true }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = TEST_VK_RSHIFT, .down = false }));
    up = sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = false, .win_down = false, .shift_down = false,
    });
    assert(up.swallow && !up.send_mask && !up.toggle && !st.f23_down);
}

static void test_unrelated_injected_and_reset(void) {
    SbCopilotState st = { 0 };

    // Partial, extra-modifier, Hyper-held, and non-F23 keys pass through.
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = SB_WIN_VK_F23, .down = true }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = SB_WIN_VK_F23, .down = true, .win_down = true }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = SB_WIN_VK_F23, .down = true, .shift_down = true }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true, .ctrl_down = true,
    }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true, .alt_down = true,
    }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true, .hyper_held = true,
    }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = SB_WIN_VK_F23, .down = false, .win_down = true, .shift_down = true }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = TEST_VK_F22, .down = true, .win_down = true, .shift_down = true }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = TEST_VK_F24, .down = true, .win_down = true, .shift_down = true }));
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = 'A', .down = true, .win_down = true, .shift_down = true }));
    assert(!st.f23_down);

    // Injected events never swallow, toggle, or mutate held state.
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .injected = true, .win_down = true, .shift_down = true,
    }));
    assert(!st.f23_down);

    SbCopilotAction down = sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true,
    });
    assert(down.swallow && down.toggle && st.f23_down);
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = false, .injected = true,
    }));
    assert(st.f23_down);

    // Reset (e.g. secure desktop switch) clears held state so the next F23 up passes through
    // and the next Copilot press toggles cleanly.
    sb_copilot_reset(&st);
    assert(!st.f23_down);
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = SB_WIN_VK_F23, .down = false }));
    down = sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true,
    });
    assert(down.swallow && down.send_mask && down.toggle && st.f23_down);

    // Disabling while held clears state and passes through.
    assert_pass(sb_copilot_step(&st, false, (SbCopilotEvent){ .vk = SB_WIN_VK_F23, .down = false }));
    assert(!st.f23_down);

    // Missed F23 up followed by a bare F23 down clears stale state and passes through.
    down = sb_copilot_step(&st, true, (SbCopilotEvent){
        .vk = SB_WIN_VK_F23, .down = true, .win_down = true, .shift_down = true,
    });
    assert(down.swallow && st.f23_down);
    assert_pass(sb_copilot_step(&st, true, (SbCopilotEvent){ .vk = SB_WIN_VK_F23, .down = true }));
    assert(!st.f23_down);
}

static void test_double_tap_targets_and_vks(void) {
    assert(SB_SUMMON_KEY_DOUBLE_TAP == 0xFFFDu);
    assert(SB_SUMMON_KEY_DOUBLE_TAP != SB_WIN_SUMMON_KEY_COPILOT);
    assert(SB_SUMMON_KEY_DOUBLE_TAP != 0xFFFFu);

    const uint32_t all[4] = { SB_DT_MOD_CMD, SB_DT_MOD_SHIFT, SB_DT_MOD_ALT, SB_DT_MOD_CTRL };
    for (int i = 0; i < 4; i++) {
        assert(sb_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, all[i]) == all[i]);
        assert(sb_double_tap_target(0xFFFFu, all[i]) == 0u);
        assert(sb_double_tap_target(SB_WIN_SUMMON_KEY_COPILOT, all[i]) == 0u);
        assert(sb_double_tap_target(49u, all[i]) == 0u);
    }
    assert(sb_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, 0u) == 0u);
    assert(sb_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, SB_DT_MOD_CMD | SB_DT_MOD_SHIFT) == 0u);
    assert(sb_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, SB_DT_MOD_MASK) == 0u);

    // Windows accepts Ctrl, Alt, and Shift; rejects Win (MOD_CTRL) and multi-bit masks.
    assert(sb_win_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, SB_WIN_MOD_CMD) == SB_WIN_MOD_CMD);
    assert(sb_win_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, SB_WIN_MOD_ALT) == SB_WIN_MOD_ALT);
    assert(sb_win_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, SB_WIN_MOD_SHIFT) == SB_WIN_MOD_SHIFT);
    assert(sb_win_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, SB_WIN_MOD_CTRL) == 0u);
    assert(sb_win_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, SB_WIN_MOD_CMD | SB_WIN_MOD_ALT) == 0u);
    assert(sb_win_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, 0u) == 0u);

    assert(sb_win_vk_mod_bit(SB_WIN_VK_CONTROL) == SB_WIN_MOD_CMD);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_LCONTROL) == SB_WIN_MOD_CMD);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_RCONTROL) == SB_WIN_MOD_CMD);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_SHIFT) == SB_WIN_MOD_SHIFT);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_LSHIFT) == SB_WIN_MOD_SHIFT);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_RSHIFT) == SB_WIN_MOD_SHIFT);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_MENU) == SB_WIN_MOD_ALT);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_LMENU) == SB_WIN_MOD_ALT);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_RMENU) == SB_WIN_MOD_ALT);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_LWIN) == SB_WIN_MOD_CTRL);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_RWIN) == SB_WIN_MOD_CTRL);
    assert(sb_win_vk_mod_bit('C') == 0u);
    assert(sb_win_vk_mod_bit(SB_WIN_VK_F23) == 0u);
    assert(sb_win_hyper_vk(0u) == SB_WIN_VK_CAPITAL && sb_win_hyper_vk(1u) == SB_WIN_VK_RCONTROL && sb_win_hyper_vk(2u) == SB_WIN_VK_RMENU && sb_win_hyper_vk(3u) == SB_WIN_VK_RSHIFT && sb_win_hyper_vk(4u) == SB_WIN_VK_LCONTROL);
    assert(sb_win_hyper_vk(5u) == SB_WIN_VK_RCONTROL && sb_win_hyper_vk(6u) == SB_WIN_VK_LCONTROL && sb_win_hyper_vk(7u) == SB_WIN_VK_LMENU && sb_win_hyper_vk(8u) == SB_WIN_VK_LSHIFT && sb_win_hyper_vk(9u) == SB_WIN_VK_CAPITAL);
}

static void test_double_tap_timing_and_repeats(void) {
    const uint32_t all[4] = { SB_DT_MOD_CMD, SB_DT_MOD_SHIFT, SB_DT_MOD_ALT, SB_DT_MOD_CTRL };
    for (int i = 0; i < 4; i++) {
        uint32_t t = all[i];
        SbDoubleTapState st = { 0 };
        assert(!sb_double_tap_on_mods(&st, t, t, 100));
        assert(!sb_double_tap_on_mods(&st, t, t, 150)); // auto-repeat ignored
        assert(!sb_double_tap_on_mods(&st, t, 0, 180));
        assert(st.phase == SB_DT_WAIT_SECOND);
        assert(!sb_double_tap_on_mods(&st, t, t, 300)); // does not fire on 2nd press
        assert(!sb_double_tap_on_mods(&st, t, t, 340)); // auto-repeat ignored
        assert(sb_double_tap_on_mods(&st, t, 0, 380));  // fires on 2nd release
        assert(st.phase == SB_DT_IDLE);

        // A 3rd tap starts a fresh sequence; a 4th tap fires again.
        assert(!sb_double_tap_on_mods(&st, t, t, 450));
        assert(!sb_double_tap_on_mods(&st, t, 0, 500));
        assert(!sb_double_tap_on_mods(&st, t, t, 560));
        assert(sb_double_tap_on_mods(&st, t, 0, 610));
    }

    // Exact inclusive boundaries: tap == 250 ms, gap == 300 ms, tap == 250 ms.
    SbDoubleTapState st = { 0 };
    uint32_t c = SB_DT_MOD_CMD;
    assert(!sb_double_tap_on_mods(&st, c, c, 1000));
    assert(!sb_double_tap_on_mods(&st, c, 0, 1000 + SB_DT_MAX_TAP_MS));
    uint64_t t2 = 1000 + SB_DT_MAX_TAP_MS + SB_DT_MAX_GAP_MS;
    assert(!sb_double_tap_on_mods(&st, c, c, t2));
    assert(sb_double_tap_on_mods(&st, c, 0, t2 + SB_DT_MAX_TAP_MS));

    // First tap 1 ms too long: rejected; next single tap does not trigger.
    assert(!sb_double_tap_on_mods(&st, c, c, 2000));
    assert(!sb_double_tap_on_mods(&st, c, 0, 2000 + SB_DT_MAX_TAP_MS + 1));
    assert(st.phase == SB_DT_IDLE);
    assert(!sb_double_tap_on_mods(&st, c, c, 2300));
    assert(!sb_double_tap_on_mods(&st, c, 0, 2350));

    // Gap 1 ms too long: second tap becomes a new first tap, so the following tap fires.
    uint64_t late = 2350 + SB_DT_MAX_GAP_MS + 1;
    assert(!sb_double_tap_on_mods(&st, c, c, late));
    assert(st.phase == SB_DT_FIRST_DOWN);
    assert(!sb_double_tap_on_mods(&st, c, 0, late + 50));
    assert(!sb_double_tap_on_mods(&st, c, c, late + 150));
    assert(sb_double_tap_on_mods(&st, c, 0, late + 200));

    // Second tap 1 ms too long: rejected and returns to IDLE.
    assert(!sb_double_tap_on_mods(&st, c, c, 4000));
    assert(!sb_double_tap_on_mods(&st, c, 0, 4050));
    assert(!sb_double_tap_on_mods(&st, c, c, 4150));
    assert(!sb_double_tap_on_mods(&st, c, 0, 4150 + SB_DT_MAX_TAP_MS + 1));
    assert(st.phase == SB_DT_IDLE);

    // Non-monotonic timestamps never underflow or false-trigger.
    assert(!sb_double_tap_on_mods(&st, c, c, 5000));
    assert(!sb_double_tap_on_mods(&st, c, 0, 4999));
    assert(st.phase == SB_DT_IDLE);
    assert(!sb_double_tap_on_mods(&st, c, c, 5000));
    assert(!sb_double_tap_on_mods(&st, c, 0, 5050));
    assert(!sb_double_tap_on_mods(&st, c, c, 5040));
    assert(st.phase == SB_DT_FIRST_DOWN);
    assert(!sb_double_tap_on_mods(&st, c, 0, 5060));

    // Invalid target resets state.
    assert(!sb_double_tap_on_mods(&st, 0u, c, 5100));
    assert(st.phase == SB_DT_IDLE);
}

static void test_double_tap_chords_and_key_counter(void) {
    SbDoubleTapState st = { 0 };
    uint32_t c = SB_DT_MOD_CMD;
    uint32_t s = SB_DT_MOD_SHIFT;

    // Cmd+C (cancel while held), auto-repeat, release, then bare Cmd tap: no trigger.
    assert(!sb_double_tap_on_mods(&st, c, c, 100));
    sb_double_tap_cancel(&st);
    assert(st.phase == SB_DT_WAIT_RELEASE);
    assert(!sb_double_tap_on_mods(&st, c, c, 120));
    assert(st.phase == SB_DT_WAIT_RELEASE);
    assert(!sb_double_tap_on_mods(&st, c, 0, 150));
    assert(st.phase == SB_DT_IDLE);
    assert(!sb_double_tap_on_mods(&st, c, c, 200));
    assert(!sb_double_tap_on_mods(&st, c, 0, 250));

    // Cmd tap, then Cmd+C during second tap: no trigger.
    assert(!sb_double_tap_on_mods(&st, c, c, 300));
    sb_double_tap_cancel(&st);
    assert(!sb_double_tap_on_mods(&st, c, 0, 350));
    assert(st.phase == SB_DT_IDLE);

    // Cmd tap, then cancel during gap (key or click), then Cmd tap: no trigger.
    assert(!sb_double_tap_on_mods(&st, c, c, 400));
    assert(!sb_double_tap_on_mods(&st, c, 0, 450));
    sb_double_tap_cancel(&st);
    assert(st.phase == SB_DT_IDLE);
    assert(!sb_double_tap_on_mods(&st, c, c, 500));
    assert(!sb_double_tap_on_mods(&st, c, 0, 550));

    // Cmd then Shift, release Shift first, then release Cmd: no trigger on next Cmd tap.
    sb_double_tap_reset(&st);
    assert(!sb_double_tap_on_mods(&st, c, c, 600));
    assert(!sb_double_tap_on_mods(&st, c, c | s, 620));
    assert(st.phase == SB_DT_WAIT_RELEASE);
    assert(!sb_double_tap_on_mods(&st, c, c, 640));
    assert(st.phase == SB_DT_WAIT_RELEASE);
    assert(!sb_double_tap_on_mods(&st, c, 0, 660));
    assert(st.phase == SB_DT_IDLE);
    assert(!sb_double_tap_on_mods(&st, c, c, 700));
    assert(!sb_double_tap_on_mods(&st, c, 0, 740));

    // Shift then Cmd, release Shift first, then release Cmd: no trigger on next Cmd tap.
    sb_double_tap_reset(&st);
    assert(!sb_double_tap_on_mods(&st, c, s, 800));
    assert(!sb_double_tap_on_mods(&st, c, c | s, 820));
    assert(st.phase == SB_DT_WAIT_RELEASE);
    assert(!sb_double_tap_on_mods(&st, c, c, 840));
    assert(!sb_double_tap_on_mods(&st, c, 0, 860));
    assert(st.phase == SB_DT_IDLE);

    // Hard reset clears WAIT_RELEASE (e.g. missed key-up on desktop switch).
    assert(!sb_double_tap_on_mods(&st, c, c, 900));
    sb_double_tap_cancel(&st);
    sb_double_tap_reset(&st);
    assert(st.phase == SB_DT_IDLE);

    // Session key-down counter (macOS without Accessibility): Cmd+C and Cmd, A, Cmd cancel,
    // including uint32_t wraparound.
    uint32_t last = UINT32_MAX;
    sb_double_tap_on_key_counter(&st, &last, UINT32_MAX);
    assert(!sb_double_tap_on_mods(&st, c, c, 1000));
    sb_double_tap_on_key_counter(&st, &last, 0u); // wrapped: key pressed while Cmd held
    assert(!sb_double_tap_on_mods(&st, c, 0, 1050));
    assert(st.phase == SB_DT_IDLE);
    sb_double_tap_on_key_counter(&st, &last, 0u);
    assert(!sb_double_tap_on_mods(&st, c, c, 1100));
    sb_double_tap_on_key_counter(&st, &last, 0u);
    assert(!sb_double_tap_on_mods(&st, c, 0, 1150));
    sb_double_tap_on_key_counter(&st, &last, 1u); // key pressed during gap
    assert(!sb_double_tap_on_mods(&st, c, c, 1200));
    assert(st.phase == SB_DT_FIRST_DOWN);
    sb_double_tap_on_key_counter(&st, &last, 1u);
    assert(!sb_double_tap_on_mods(&st, c, 0, 1250));
    sb_double_tap_on_key_counter(&st, &last, 1u);
    assert(!sb_double_tap_on_mods(&st, c, c, 1300));
    sb_double_tap_on_key_counter(&st, &last, 1u);
    assert(sb_double_tap_on_mods(&st, c, 0, 1350));
}

static void test_win_double_tap_step(void) {
    SbDoubleTapState st = { 0 };
    uint32_t t = SB_WIN_MOD_CMD;

    // Overlapping LCTRL + RCTRL counts as a single hold until both lift.
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = true, .now_ms = 100 }));
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_RCONTROL, .down = true, .other_side_down = true, .now_ms = 120 }));
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = false, .other_side_down = true, .now_ms = 140 }));
    assert(st.phase == SB_DT_FIRST_DOWN);
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_RCONTROL, .down = false, .now_ms = 160 }));
    assert(st.phase == SB_DT_WAIT_SECOND);
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_RCONTROL, .down = true, .now_ms = 220 }));
    assert(sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_RCONTROL, .down = false, .now_ms = 260 }));

    // Releasing Ctrl while a mouse button is still held cancels and returns to IDLE (not stuck).
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = true, .now_ms = 400 }));
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = false, .mouse_down = true, .now_ms = 450 }));
    assert(st.phase == SB_DT_IDLE);

    // Injected, Hyper-held, Hyper-key (e.g. Right Ctrl remapped), and non-modifier VKs cancel.
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = true, .now_ms = 500 }));
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = false, .now_ms = 540 }));
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = true, .injected = true, .now_ms = 580 }));
    assert(st.phase == SB_DT_IDLE);

    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_RCONTROL, .down = true, .is_hyper_key = true, .now_ms = 600 }));
    assert(st.phase == SB_DT_IDLE);

    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = true, .hyper_held = true, .now_ms = 620 }));
    assert(st.phase == SB_DT_IDLE);

    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = true, .now_ms = 700 }));
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = 'C', .down = true, .now_ms = 720 }));
    assert(st.phase == SB_DT_WAIT_RELEASE);
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = false, .now_ms = 750 }));
    assert(st.phase == SB_DT_IDLE);

    // Other modifier held (e.g. Shift+Ctrl) cancels.
    assert(!sb_win_double_tap_step(&st, t, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LCONTROL, .down = true, .other_mods = SB_WIN_MOD_SHIFT, .now_ms = 800 }));
    assert(st.phase == SB_DT_WAIT_RELEASE);
    assert(!sb_win_double_tap_step(&st, SB_WIN_MOD_CTRL, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LWIN, .down = true, .now_ms = 820 }));
    assert(st.phase == SB_DT_IDLE);
}

static void test_win_shortcut_scalar(void) {
    const uint32_t ctrl = UI_WIN_SC_MOD_CMD;
    const uint32_t alt = UI_WIN_SC_MOD_OPT;
    const uint32_t win = UI_WIN_SC_MOD_CTRL;

    // Russian (kbdru) non-ASCII punctuation keys fall back to US-QWERTY for Ctrl/Alt/Win chords.
    assert(ui_win_resolve_shortcut_scalar(0x0431 /* б */, ctrl, UI_WIN_VK_OEM_COMMA, 0x33, 0) == ',');
    assert(ui_win_resolve_shortcut_scalar(0x0445 /* х */, ctrl, UI_WIN_VK_OEM_4, 0x1A, 0) == '[');
    assert(ui_win_resolve_shortcut_scalar(0x044A /* ъ */, ctrl, UI_WIN_VK_OEM_6, 0x1B, 0) == ']');
    assert(ui_win_resolve_shortcut_scalar(0x044E /* ю */, ctrl, UI_WIN_VK_OEM_PERIOD, 0x34, 0) == '.');
    assert(ui_win_resolve_shortcut_scalar(0x0436 /* ж */, alt, UI_WIN_VK_OEM_1, 0x27, 0) == ';');
    assert(ui_win_resolve_shortcut_scalar(0x044D /* э */, win, UI_WIN_VK_OEM_7, 0x28, 0) == '\'');
    assert(ui_win_resolve_shortcut_scalar(0x0451 /* ё */, ctrl, UI_WIN_VK_OEM_3, 0x29, 0) == '`');

    // Synthetic WM_KEYDOWN with sc == 0 falls back via VK_OEM_*.
    assert(ui_win_resolve_shortcut_scalar(0x0431, ctrl, UI_WIN_VK_OEM_COMMA, 0, 0) == ',');
    assert(ui_win_resolve_shortcut_scalar(0x0445, ctrl, UI_WIN_VK_OEM_4, 0, 0) == '[');
    assert(ui_win_resolve_shortcut_scalar(0x044A, ctrl, UI_WIN_VK_OEM_6, 0, 0) == ']');

    // Another installed ASCII layout wins over the hardcoded US-QWERTY fallback (e.g. fr + ru).
    assert(ui_win_resolve_shortcut_scalar(0x0431, ctrl, UI_WIN_VK_OEM_COMMA, 0x33, ';') == ';');
    // Non-ASCII candidate from another layout is ignored.
    assert(ui_win_resolve_shortcut_scalar(0x0431, ctrl, UI_WIN_VK_OEM_COMMA, 0x33, 0x0431) == ',');

    // Printable ASCII from the active layout (US, German, French, Dvorak) stays untouched.
    assert(ui_win_resolve_shortcut_scalar(',', ctrl, UI_WIN_VK_OEM_COMMA, 0x33, ';') == ',');
    assert(ui_win_resolve_shortcut_scalar(';', ctrl, UI_WIN_VK_OEM_PERIOD, 0x33, ',') == ';');
    assert(ui_win_resolve_shortcut_scalar('+', ctrl, UI_WIN_VK_OEM_PLUS, 0x1B, ']') == '+');
    assert(ui_win_resolve_shortcut_scalar('.', ctrl, UI_WIN_VK_OEM_2, 0x35, '/') == '.');

    // German non-ASCII keys follow physical scancode rather than mismatched VK_OEM_4.
    assert(ui_win_resolve_shortcut_scalar(0x00DF /* ß */, ctrl, UI_WIN_VK_OEM_4, 0x0C, 0) == '-');
    assert(ui_win_resolve_shortcut_scalar(0x00FC /* ü */, ctrl, UI_WIN_VK_OEM_1, 0x1A, 0) == '[');

    // Unmodified/Shift-only input and dead/empty keys (base == 0) are never remapped.
    assert(ui_win_resolve_shortcut_scalar(0x0431, 0u, UI_WIN_VK_OEM_COMMA, 0x33, ',') == 0x0431);
    assert(ui_win_resolve_shortcut_scalar(0x0431, 2u, UI_WIN_VK_OEM_COMMA, 0x33, ',') == 0x0431);
    assert(ui_win_resolve_shortcut_scalar(0, ctrl, UI_WIN_VK_OEM_4, 0x1A, '[') == 0);
}

static void test_double_tap_map_and_bank(void) {
    SbDoubleTapMap map = {0};
    assert(sb_double_tap_map_mask(&map) == 0u);
    assert(!sb_double_tap_map_bind(&map, 0u, SB_DT_MOD_CMD));
    assert(!sb_double_tap_map_bind(&map, 1u, 0u));
    assert(!sb_double_tap_map_bind(&map, 1u, SB_DT_MOD_CMD | SB_DT_MOD_SHIFT));
    assert(!sb_double_tap_map_unbind(&map, 0u));
    assert(!sb_double_tap_map_unbind(&map, 100u));

    assert(sb_double_tap_map_bind(&map, SB_DT_SUMMON_ID, SB_DT_MOD_CMD));
    assert(sb_double_tap_map_bind(&map, 100u, SB_DT_MOD_SHIFT));
    assert(sb_double_tap_map_bind(&map, 101u, SB_DT_MOD_ALT));
    assert(sb_double_tap_map_mask(&map) == (SB_DT_MOD_CMD | SB_DT_MOD_SHIFT | SB_DT_MOD_ALT));

    // Conflict with summon or another custom id is rejected without mutating the map.
    assert(!sb_double_tap_map_bind(&map, 102u, SB_DT_MOD_CMD));
    assert(!sb_double_tap_map_bind(&map, 100u, SB_DT_MOD_ALT));
    assert(!sb_double_tap_map_bind(&map, SB_DT_SUMMON_ID, SB_DT_MOD_SHIFT));
    assert(map.ids[sb_double_tap_slot(SB_DT_MOD_CMD)] == SB_DT_SUMMON_ID);
    assert(map.ids[sb_double_tap_slot(SB_DT_MOD_SHIFT)] == 100u);
    assert(map.ids[sb_double_tap_slot(SB_DT_MOD_ALT)] == 101u);

    // Rebinding the same id moves its slot cleanly.
    assert(sb_double_tap_map_bind(&map, 101u, SB_DT_MOD_CTRL));
    assert(map.ids[sb_double_tap_slot(SB_DT_MOD_ALT)] == 0u);
    assert(map.ids[sb_double_tap_slot(SB_DT_MOD_CTRL)] == 101u);

    // Bank fires the matching hotkey id and cancels an earlier modifier when switching.
    SbDoubleTapBank bank = {0};
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_CMD, 100u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 150u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_SHIFT, 200u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 240u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_SHIFT, 300u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 340u) == 100u);

    // Summon id 1 still fires independently, and Ctrl fires 101.
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_CMD, 500u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 540u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_CMD, 600u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 640u) == SB_DT_SUMMON_ID);

    // Simultaneous chord cancels both slots until released.
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_CMD, 800u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_CMD | SB_DT_MOD_SHIFT, 830u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_SHIFT, 860u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 890u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_SHIFT, 930u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 960u) == 0u);

    // Key counter cancels an active custom slot (not only slot 0).
    uint32_t kc = 7u;
    sb_double_tap_bank_reset(&bank);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_SHIFT, 1100u) == 0u);
    sb_double_tap_bank_on_key_counter(&bank, &kc, 8u);
    assert(kc == 8u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 1140u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_SHIFT, 1200u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 1240u) == 0u);

    // Extra modifier (Fn) cancels held slots and resets released ones.
    sb_double_tap_bank_reset(&bank);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_CTRL, 1400u) == 0u);
    sb_double_tap_bank_on_extra_mod(&bank, SB_DT_MOD_CTRL);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 1440u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, SB_DT_MOD_CTRL, 1500u) == 0u);
    assert(sb_double_tap_bank_on_mods(&bank, &map, 0u, 1540u) == 0u);

    // Windows bank steps multiple slots and ignores Win (SB_WIN_MOD_CTRL) even if populated.
    sb_double_tap_bank_reset(&bank);
    assert(sb_win_double_tap_bank_step(&bank, &map, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LSHIFT, .down = true, .now_ms = 2000u }) == 0u);
    assert(sb_win_double_tap_bank_step(&bank, &map, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LSHIFT, .down = false, .now_ms = 2040u }) == 0u);
    assert(sb_win_double_tap_bank_step(&bank, &map, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_RSHIFT, .down = true, .now_ms = 2100u }) == 0u);
    assert(sb_win_double_tap_bank_step(&bank, &map, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_RSHIFT, .down = false, .now_ms = 2140u }) == 100u);
    assert(sb_win_double_tap_bank_step(&bank, &map, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LWIN, .down = true, .now_ms = 2300u }) == 0u);
    assert(sb_win_double_tap_bank_step(&bank, &map, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LWIN, .down = false, .now_ms = 2340u }) == 0u);
    assert(sb_win_double_tap_bank_step(&bank, &map, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LWIN, .down = true, .now_ms = 2400u }) == 0u);
    assert(sb_win_double_tap_bank_step(&bank, &map, (SbWinDoubleTapEvent){ .vk = SB_WIN_VK_LWIN, .down = false, .now_ms = 2440u }) == 0u);

    // Unbinding summon leaves custom slots active.
    assert(sb_double_tap_map_unbind(&map, SB_DT_SUMMON_ID));
    assert(sb_double_tap_map_mask(&map) == (SB_DT_MOD_SHIFT | SB_DT_MOD_CTRL));
    sb_double_tap_map_clear(&map);
    assert(sb_double_tap_map_mask(&map) == 0u);
}

static void assert_rec_pass(SbWinRecorderAction a) {
    assert(!a.swallow && !a.emit_mods && !a.emit_key);
}

static void test_recorder_bare_win_and_chords(void) {
    SbWinRecorderState st = { 0 };
    const uint32_t vk_k = 0x4Bu;

    // Disabled or unfocused: LWin passes through untouched.
    assert_rec_pass(sb_win_recorder_step(&st, false, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }));
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = false,
    }));
    assert(!sb_win_recorder_has_pending(&st));

    // Bare LWin down, repeat, up: swallowed, mods emitted only on edges, cleared on up.
    SbWinRecorderAction a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    });
    assert(a.swallow && a.emit_mods && a.win_held && !a.emit_key && a.mods == SB_WIN_MOD_CTRL);
    assert(sb_win_recorder_win_held(&st));

    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    });
    assert(a.swallow && !a.emit_mods && a.win_held && !a.emit_key);

    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = true,
    });
    assert(a.swallow && a.emit_mods && !a.win_held && !a.emit_key && a.mods == 0u);
    assert(!sb_win_recorder_has_pending(&st));

    // Bare RWin down/up and overlapping LWin + RWin.
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_RWIN, .down = true, .focused = true,
    });
    assert(a.swallow && a.emit_mods && a.win_held && a.mods == SB_WIN_MOD_CTRL);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    });
    assert(a.swallow && !a.emit_mods && a.win_held);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_RWIN, .down = false, .focused = true,
    });
    assert(a.swallow && !a.emit_mods && a.win_held);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = true,
    });
    assert(a.swallow && a.emit_mods && !a.win_held && a.mods == 0u);
    assert(!sb_win_recorder_has_pending(&st));

    // LWin + K: release K before Win (including auto-repeat).
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }).swallow);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_k, .down = true, .focused = true,
    });
    assert(a.swallow && a.emit_key && a.key_down && !a.repeat && a.mods == SB_WIN_MOD_CTRL);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_k, .down = true, .focused = true,
    });
    assert(a.swallow && a.emit_key && a.key_down && a.repeat && a.mods == SB_WIN_MOD_CTRL);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_k, .down = false, .focused = true,
    });
    assert(a.swallow && a.emit_key && !a.key_down && a.mods == SB_WIN_MOD_CTRL);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = true,
    });
    assert(a.swallow && a.emit_mods && !a.win_held && !sb_win_recorder_has_pending(&st));

    // LWin + K: release Win before K; matching K up is still swallowed.
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }).swallow);
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_k, .down = true, .focused = true,
    }).swallow);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = true,
    });
    assert(a.swallow && a.emit_mods && !a.win_held && !sb_win_recorder_win_held(&st));
    assert(sb_win_recorder_has_pending(&st));
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_k, .down = false, .focused = true,
    });
    assert(a.swallow && a.emit_key && !a.key_down && a.mods == 0u);
    assert(!sb_win_recorder_has_pending(&st));

    // LWin + Shift + K: Shift passes through; K carries Win+Shift (and strips stray MOD_CTRL).
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }).swallow);
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LSHIFT, .down = true, .focused = true,
    }));
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_k, .down = true, .focused = true, .other_mods = SB_WIN_MOD_SHIFT,
    });
    assert(a.swallow && a.emit_key && a.key_down && a.mods == (SB_WIN_MOD_CTRL | SB_WIN_MOD_SHIFT));
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_k, .down = false, .focused = true, .other_mods = SB_WIN_MOD_SHIFT,
    });
    assert(a.swallow && a.emit_key && !a.key_down);
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LSHIFT, .down = false, .focused = true,
    }));
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = true,
    });
    assert(a.swallow && a.emit_mods && !a.win_held && !sb_win_recorder_has_pending(&st));

    // Bare Escape passes through cleanly to cancel; Win+Escape is swallowed as a Win chord.
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = SB_WIN_VK_ESCAPE, .down = true, .focused = true,
    }));
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = SB_WIN_VK_ESCAPE, .down = false, .focused = true,
    }));
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }).swallow);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = SB_WIN_VK_ESCAPE, .down = true, .focused = true,
    });
    assert(a.swallow && a.emit_key && a.key_down && a.mods == SB_WIN_MOD_CTRL);
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = SB_WIN_VK_ESCAPE, .down = false, .focused = true,
    }).swallow);
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = true,
    }).swallow);
    assert(!sb_win_recorder_has_pending(&st));
}

static void test_recorder_deactivate_focus_and_guards(void) {
    SbWinRecorderState st = { 0 };
    const uint32_t vk_k = 0x4Bu;
    const uint32_t vk_a = 0x41u;

    // recorder_active = false while LWin and K are still held: no stuck modifier,
    // orphaned K up and LWin up are swallowed once, and a fresh LWin down passes through.
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }).swallow);
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_k, .down = true, .focused = true,
    }).swallow);
    SbWinRecorderAction a = sb_win_recorder_step(&st, false, (SbWinRecorderEvent){
        .vk = vk_k, .down = false, .focused = true,
    });
    assert(a.swallow && a.emit_mods && !a.win_held && !a.emit_key && a.mods == 0u);
    assert(!sb_win_recorder_win_held(&st));
    a = sb_win_recorder_step(&st, false, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = true,
    });
    assert(a.swallow && !a.emit_mods && !a.emit_key);
    assert(!sb_win_recorder_has_pending(&st));
    assert_rec_pass(sb_win_recorder_step(&st, false, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }));

    // Explicit deactivate (hook message) while RWin is held drains only its orphaned key-up.
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_RWIN, .down = true, .focused = true,
    }).swallow);
    assert(sb_win_recorder_deactivate(&st));
    assert(!sb_win_recorder_win_held(&st) && sb_win_recorder_has_pending(&st));
    assert(!sb_win_recorder_deactivate(&st));
    a = sb_win_recorder_step(&st, false, (SbWinRecorderEvent){
        .vk = TEST_VK_RWIN, .down = false, .focused = true,
    });
    assert(a.swallow && !a.emit_mods && !sb_win_recorder_has_pending(&st));

    // Focus lost while LWin is held: clears held Win, lets other app's key through,
    // swallows orphaned LWin up, and lets a fresh LWin down through if up was missed.
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }).swallow);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_a, .down = true, .focused = false,
    });
    assert(!a.swallow && a.emit_mods && !a.win_held && !a.emit_key);
    assert(!sb_win_recorder_win_held(&st));
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = false,
    });
    assert(a.swallow && !a.emit_mods && !sb_win_recorder_has_pending(&st));

    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }).swallow);
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = false,
    });
    assert(!a.swallow && a.emit_mods && !a.win_held && !sb_win_recorder_has_pending(&st));

    // Injected events are always ignored (including while Win is held).
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true, .injected = true,
    }));
    assert(!sb_win_recorder_has_pending(&st));
    assert(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true,
    }).swallow);
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = vk_k, .down = true, .focused = true, .injected = true,
    }));
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = true, .injected = true,
    }));
    assert(sb_win_recorder_win_held(&st));

    // Plain Win+L passes through for winlogon; Win+Shift+L is captured as a chord.
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = SB_WIN_VK_L, .down = true, .focused = true,
    }));
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = SB_WIN_VK_L, .down = false, .focused = true,
    }));
    a = sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = SB_WIN_VK_L, .down = true, .focused = true, .other_mods = SB_WIN_MOD_SHIFT,
    });
    assert(a.swallow && a.emit_key && a.key_down && a.mods == (SB_WIN_MOD_CTRL | SB_WIN_MOD_SHIFT));

    // Configured Hyperkey trigger is never swallowed by the recorder.
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = 0x14u, .down = true, .focused = true, .is_hyper_key = true,
    }));

    // Full reset (desktop switch) clears held and pending drain state.
    sb_win_recorder_reset(&st);
    assert(!sb_win_recorder_has_pending(&st));

    // Pre-held Win key (already down in OS before recording opened) and its key-up pass through.
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = true, .focused = true, .os_key_down = true,
    }));
    assert_rec_pass(sb_win_recorder_step(&st, true, (SbWinRecorderEvent){
        .vk = TEST_VK_LWIN, .down = false, .focused = true,
    }));
    assert(!sb_win_recorder_has_pending(&st));
}

static void test_win_alt_hotkey_mask(void) {
    const uint32_t alt = UI_WIN_HK_MOD_ALT, ctrl = UI_WIN_HK_MOD_CONTROL;
    const uint32_t shift = UI_WIN_HK_MOD_SHIFT, win = UI_WIN_HK_MOD_WIN, norep = 0x4000u;
    assert(UI_WIN_MASK_VK == 0xE8u && UI_WIN_VK_NONAME == 0xFCu && UI_WIN_INJECT_TAG == 0x5342484Bu);
    assert(ui_win_is_mask_vk(UI_WIN_MASK_VK) && ui_win_is_mask_vk(UI_WIN_VK_NONAME));
    assert(!ui_win_is_mask_vk(0u) && !ui_win_is_mask_vk(SB_WIN_VK_MENU) && !ui_win_is_mask_vk(' '));
    assert(!ui_win_is_mask_vk(0xE7u) && !ui_win_is_mask_vk(0xE9u) && !ui_win_is_mask_vk(0xFFu));
    const uint32_t mask[] = { alt, alt | shift, alt | norep, alt | shift | norep };
    for (size_t i = 0; i < sizeof(mask) / sizeof(mask[0]); i++)
        assert(ui_win_should_mask_alt_hotkey(mask[i], true, false, false, false));
    const uint32_t skip[] = { 0u, ctrl, shift, win, ctrl | shift, win | shift, alt | ctrl,
                              alt | win, alt | ctrl | shift, alt | win | shift, alt | ctrl | win };
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); i++)
        assert(!ui_win_should_mask_alt_hotkey(skip[i], true, false, false, false));
    assert(!ui_win_should_mask_alt_hotkey(alt, false, false, false, false));
    assert(!ui_win_should_mask_alt_hotkey(alt, true, true, false, false));
    assert(!ui_win_should_mask_alt_hotkey(alt, true, false, true, false));
    assert(!ui_win_should_mask_alt_hotkey(alt, true, false, false, true));
    assert(!ui_win_should_mask_alt_hotkey(alt | shift, false, false, false, false));
    // Hook state machines ignore injected 0xE8 (never swallow, never trigger, cancel bare Alt tap).
    assert(sb_win_vk_mod_bit(UI_WIN_MASK_VK) == 0u);
    SbCopilotState cs = { .f23_down = true };
    SbCopilotAction ca = sb_copilot_step(&cs, true, (SbCopilotEvent){ .vk = UI_WIN_MASK_VK, .down = true, .injected = true });
    assert(!ca.swallow && !ca.send_mask && !ca.toggle && cs.f23_down);
    SbWinRecorderState rs = { .lwin_down = true };
    assert_rec_pass(sb_win_recorder_step(&rs, true, (SbWinRecorderEvent){ .vk = UI_WIN_MASK_VK, .down = true, .focused = true, .injected = true }));
    assert(sb_win_recorder_win_held(&rs));
    SbDoubleTapState ds = { .phase = SB_DT_FIRST_DOWN, .down_ms = 10u };
    assert(!sb_win_double_tap_step(&ds, SB_WIN_MOD_ALT, (SbWinDoubleTapEvent){ .vk = UI_WIN_MASK_VK, .down = true, .injected = true, .now_ms = 20u }));
    assert(ds.phase == SB_DT_WAIT_RELEASE);
}

int main(void) {
    test_sentinel_and_hook_wanted();
    test_copilot_press_repeat_release();
    test_unrelated_injected_and_reset();
    test_double_tap_targets_and_vks();
    test_double_tap_timing_and_repeats();
    test_double_tap_chords_and_key_counter();
    test_win_double_tap_step();
    test_double_tap_map_and_bank();
    test_win_shortcut_scalar();
    test_win_alt_hotkey_mask();
    test_recorder_bare_win_and_chords();
    test_recorder_deactivate_focus_and_guards();
    printf("keys_win_core_test: ok\n");
    return 0;
}
