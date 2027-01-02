// clang -std=c23 -O2 -Wall -Wextra -Werror tests/focus_win_core_test.c -o .build/focus_win_core_test
// Pure checks for Windows panel keyboard-focus predicates (libs/ui/win/focus_win_core.h).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../libs/ui/win/focus_win_core.h"

static void test_panel_keyboard_focus_predicates(void) {
    const uintptr_t panel = 0x20010u;
    const uintptr_t other = 0x20020u;
    const uintptr_t prev_fg = 0x20030u;

    // Issue #900: foreground alone is not key focus when the UI thread has hwndFocus == NULL.
    assert(ui_win_has_key_focus(panel, panel, panel));
    assert(!ui_win_has_key_focus(panel, panel, 0u));
    assert(!ui_win_has_key_focus(panel, panel, other));
    assert(!ui_win_has_key_focus(panel, other, panel));
    assert(!ui_win_has_key_focus(panel, 0u, panel));
    assert(!ui_win_has_key_focus(0u, 0u, 0u));

    // Claim focus when visible, enabled, foreground on the owner thread, and missing focus.
    const UiWinFocusState stuck = {
        .on_owner_thread = true,
        .non_activating = false,
        .hidden = false,
        .visible = true,
        .minimized = false,
        .enabled = true,
        .is_foreground = true,
        .other_thread_window_active = false,
        .has_focus = false,
    };
    assert(ui_win_should_claim_focus(stuck));

    // Each guard independently suppresses SetFocus.
    UiWinFocusState st = stuck;
    st.has_focus = true;
    assert(!ui_win_should_claim_focus(st));

    st = stuck;
    st.on_owner_thread = false;
    assert(!ui_win_should_claim_focus(st));

    st = stuck;
    st.non_activating = true;
    assert(!ui_win_should_claim_focus(st));

    st = stuck;
    st.hidden = true;
    assert(!ui_win_should_claim_focus(st));

    st = stuck;
    st.visible = false;
    assert(!ui_win_should_claim_focus(st));

    st = stuck;
    st.minimized = true;
    assert(!ui_win_should_claim_focus(st));

    st = stuck;
    st.enabled = false;
    assert(!ui_win_should_claim_focus(st));

    st = stuck;
    st.is_foreground = false;
    assert(!ui_win_should_claim_focus(st));

    st = stuck;
    st.other_thread_window_active = true;
    assert(!ui_win_should_claim_focus(st));

    // WM_ACTIVATE: only WA_ACTIVE (1) and WA_CLICKACTIVE (2) when not minimized.
    assert(!ui_win_wm_activate_wants_focus(0u, 0u));
    assert(ui_win_wm_activate_wants_focus(1u, 0u));
    assert(ui_win_wm_activate_wants_focus(2u, 0u));
    assert(!ui_win_wm_activate_wants_focus(1u, 1u));
    assert(!ui_win_wm_activate_wants_focus(2u, 1u));
    assert(!ui_win_wm_activate_wants_focus(3u, 0u));

    // Foreground reassert only overrides NULL, the summon target, or our own window.
    assert(!ui_win_may_reassert_foreground(0u, prev_fg, prev_fg, false));
    assert(!ui_win_may_reassert_foreground(panel, panel, prev_fg, true));
    assert(ui_win_may_reassert_foreground(panel, 0u, prev_fg, false));
    assert(ui_win_may_reassert_foreground(panel, prev_fg, prev_fg, false));
    assert(ui_win_may_reassert_foreground(panel, other, prev_fg, true));
    assert(!ui_win_may_reassert_foreground(panel, other, prev_fg, false));
    assert(!ui_win_may_reassert_foreground(panel, other, 0u, false));
}

int main(void) {
    test_panel_keyboard_focus_predicates();
    printf("focus_win_core_test: ok\n");
    return 0;
}
