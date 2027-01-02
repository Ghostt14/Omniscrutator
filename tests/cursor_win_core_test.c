// clang -std=c23 -O2 -Wall -Wextra -Werror tests/cursor_win_core_test.c -o .build/cursor_win_core_test -lm
// Pure checks for Windows I-beam text-field hit-testing (libs/ui/win/cursor_win_core.h).
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

#include "../libs/ui/win/cursor_win_core.h"

static void test_text_field_hit_bounds_and_scale(void) {
    const uint8_t tf = UI_WIN_CURSOR_ROLE_TEXT_FIELD;

    // 1x DPI, 1x UI scale: half-open [10, 110) x [20, 50).
    assert(ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 1.0f, 1.0f, 10.0, 20.0));
    assert(ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 1.0f, 1.0f, 109.9, 49.9));
    assert(!ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 1.0f, 1.0f, 9.9, 20.0));
    assert(!ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 1.0f, 1.0f, 110.0, 20.0));
    assert(!ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 1.0f, 1.0f, 50.0, 50.0));
    assert(!ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 1.0f, 1.0f, -1.0, 25.0));

    // Combined DPI (2.0) and UI scale (1.25) => effective scale 2.5: [25, 275) x [50, 125).
    assert(ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 2.0f, 1.25f, 25.0, 50.0));
    assert(ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 2.0f, 1.25f, 274.0, 124.0));
    assert(!ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 2.0f, 1.25f, 24.0, 60.0));
    assert(!ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 2.0f, 1.25f, 275.0, 60.0));

    // Invalid/non-positive scales fall back to 1.0.
    assert(ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, 0.0f, -1.0f, 50.0, 30.0));
    assert(ui_win_text_field_hit(tf, 0u, 10.0, 20.0, 100.0, 30.0, NAN, INFINITY, 50.0, 30.0));
}

static void test_text_field_hit_role_flags_and_degenerate(void) {
    const uint8_t tf = UI_WIN_CURSOR_ROLE_TEXT_FIELD;

    // Non-text-field roles and disabled text fields never request an I-beam.
    assert(!ui_win_text_field_hit(0u, 0u, 0.0, 0.0, 100.0, 30.0, 1.0f, 1.0f, 10.0, 10.0));
    assert(!ui_win_text_field_hit(7u, 0u, 0.0, 0.0, 100.0, 30.0, 1.0f, 1.0f, 10.0, 10.0));
    assert(!ui_win_text_field_hit(tf, UI_WIN_CURSOR_FLAG_DISABLED, 0.0, 0.0, 100.0, 30.0, 1.0f, 1.0f, 10.0, 10.0));
    // Other flags (e.g. selected) still allow I-beam when enabled.
    assert(ui_win_text_field_hit(tf, 4u, 0.0, 0.0, 100.0, 30.0, 1.0f, 1.0f, 10.0, 10.0));

    // Empty, negative, or non-finite rects and coordinates are rejected.
    assert(!ui_win_text_field_hit(tf, 0u, 0.0, 0.0, 0.0, 30.0, 1.0f, 1.0f, 0.0, 10.0));
    assert(!ui_win_text_field_hit(tf, 0u, 0.0, 0.0, 100.0, -5.0, 1.0f, 1.0f, 10.0, 0.0));
    assert(!ui_win_text_field_hit(tf, 0u, NAN, 0.0, 100.0, 30.0, 1.0f, 1.0f, 10.0, 10.0));
    assert(!ui_win_text_field_hit(tf, 0u, 0.0, 0.0, INFINITY, 30.0, 1.0f, 1.0f, 10.0, 10.0));
    assert(!ui_win_text_field_hit(tf, 0u, 0.0, 0.0, 100.0, 30.0, 1.0f, 1.0f, NAN, 10.0));
}

int main(void) {
    test_text_field_hit_bounds_and_scale();
    test_text_field_hit_role_flags_and_degenerate();
    printf("cursor_win_core_test: ok\n");
    return 0;
}
