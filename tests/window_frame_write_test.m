// xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//   -Ilibs/switchblade_host/mac -framework ApplicationServices -framework CoreGraphics \
//   tests/window_frame_write_test.m -o /tmp/test-window-frame-write && /tmp/test-window-frame-write
//
// Pure unit tests for macOS AX window frame-write ordering, AXEnhancedUserInterface save/restore,
// and readback follow-up writes. Never calls real Accessibility APIs or moves a window.
#include "window_frame_write.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    CGRect  frame;
    CGRect  clamp_bounds;
    bool    has_clamp;
    bool    clamp_to_active_display;
    CGRect  displays[4];
    size_t  display_count;
    bool    read_fails;
    bool    fail_set_pos;
    int     fail_set_pos_call;
    int     pos_calls;
    bool    fail_set_size;
    int     fail_set_size_call;
    int     size_calls;
    bool    drop_duplicate_size;
    bool    saw_size;
    CGSize  last_requested_size;
    bool    async_pos_pending;
    bool    delay_first_pos_commit;
    CGPoint pending_pos;
    CGSize  readback_drift;
    bool    eui;
    bool    fail_clear_eui;
    int     eui_set_calls;
    int     settle_calls;
    char    log[64];
    size_t  log_len;
} FakeWin;

static void fake_log(FakeWin *f, char ch) {
    assert(f->log_len + 1u < sizeof(f->log));
    f->log[f->log_len++] = ch;
    f->log[f->log_len] = '\0';
}

static CGRect fake_bounds_for(const FakeWin *f, CGRect r) {
    if (f->clamp_to_active_display && f->display_count > 0u) {
        size_t i = sb_win_display_index(r, f->displays, f->display_count);
        return f->displays[i];
    }
    return f->clamp_bounds;
}

static bool fake_read_frame(void *ctx, CGPoint *out_pt, CGSize *out_sz) {
    FakeWin *f = (FakeWin *)ctx;
    if (f->read_fails) return false;
    *out_pt = f->frame.origin;
    *out_sz = CGSizeMake(f->frame.size.width + f->readback_drift.width,
                         f->frame.size.height + f->readback_drift.height);
    return true;
}

static bool fake_set_pos(void *ctx, CGPoint pt) {
    FakeWin *f = (FakeWin *)ctx;
    fake_log(f, 'P');
    f->pos_calls++;
    if (f->fail_set_pos || (f->fail_set_pos_call > 0 && f->pos_calls == f->fail_set_pos_call)) {
        return false;
    }
    if (f->delay_first_pos_commit) {
        f->delay_first_pos_commit = false;
        f->async_pos_pending = true;
        f->pending_pos = pt;
        return true;
    }
    if (f->async_pos_pending) {
        // Still waiting on the app's run loop to commit the position move.
        f->pending_pos = pt;
        return true;
    }
    if (f->has_clamp) {
        CGRect b = fake_bounds_for(f, CGRectMake(pt.x, pt.y, f->frame.size.width, f->frame.size.height));
        CGFloat max_x = fmax(b.origin.x, CGRectGetMaxX(b) - f->frame.size.width);
        CGFloat max_y = fmax(b.origin.y, CGRectGetMaxY(b) - f->frame.size.height);
        pt.x = fmin(fmax(pt.x, b.origin.x), max_x);
        pt.y = fmin(fmax(pt.y, b.origin.y), max_y);
    }
    f->frame.origin = pt;
    return true;
}

static bool fake_set_size(void *ctx, CGSize sz) {
    FakeWin *f = (FakeWin *)ctx;
    fake_log(f, 'S');
    f->size_calls++;
    if (f->fail_set_size || (f->fail_set_size_call > 0 && f->size_calls == f->fail_set_size_call)) {
        return false;
    }
    if (f->drop_duplicate_size && f->saw_size
        && sz.width == f->last_requested_size.width && sz.height == f->last_requested_size.height) {
        return true;
    }
    f->saw_size = true;
    f->last_requested_size = sz;
    if (f->has_clamp) {
        CGRect b = fake_bounds_for(f, f->frame);
        CGFloat max_w = fmax(1.0, CGRectGetMaxX(b) - f->frame.origin.x);
        CGFloat max_h = fmax(1.0, CGRectGetMaxY(b) - f->frame.origin.y);
        sz.width = fmin(sz.width, max_w);
        sz.height = fmin(sz.height, max_h);
    }
    f->frame.size = sz;
    return true;
}

static bool fake_get_eui(void *ctx) {
    return ((FakeWin *)ctx)->eui;
}

static bool fake_set_eui(void *ctx, bool enabled) {
    FakeWin *f = (FakeWin *)ctx;
    f->eui_set_calls++;
    if (!enabled && f->fail_clear_eui) {
        fake_log(f, 'x');
        return false;
    }
    f->eui = enabled;
    fake_log(f, enabled ? 'E' : 'e');
    return true;
}

static void fake_settle(void *ctx) {
    FakeWin *f = (FakeWin *)ctx;
    f->settle_calls++;
    fake_log(f, 'W');
    if (f->async_pos_pending) {
        f->async_pos_pending = false;
        f->frame.origin = f->pending_pos;
    }
}

static SbWinFrameIo make_io(FakeWin *f) {
    return (SbWinFrameIo){
        .ctx = f,
        .read_frame = fake_read_frame,
        .set_pos = fake_set_pos,
        .set_size = fake_set_size,
        .get_enhanced_ui = fake_get_eui,
        .set_enhanced_ui = fake_set_eui,
        .settle = fake_settle,
    };
}

static void test_display_lookup_and_order(void) {
    CGRect displays[3] = {
        CGRectMake(-1920, 0, 1920, 1080),
        CGRectMake(0, 0, 1440, 900),
        CGRectMake(1440, 0, 2560, 1440),
    };
    assert(sb_win_display_index(CGRectMake(0, 0, 100, 100), NULL, 0) == SIZE_MAX);
    assert(sb_win_display_index(CGRectMake(720, 25, 720, 805), displays, 3) == 1u);
    assert(sb_win_display_index(CGRectMake(-960, 25, 960, 1055), displays, 3) == 0u);
    assert(sb_win_display_index(CGRectMake(1440, 25, 800, 600), displays, 3) == 2u);
    // Zero overlap picks the nearest display center.
    assert(sb_win_display_index(CGRectMake(600, 1500, 100, 100), displays, 3) == 1u);

    CGRect out = CGRectZero;
    assert(sb_win_same_display(CGRectMake(720, 25, 720, 805), CGRectMake(0, 25, 1440, 805), displays, 3, &out));
    assert(CGRectEqualToRect(out, displays[1]));
    assert(!sb_win_same_display(CGRectMake(720, 25, 720, 805), CGRectMake(1440, 25, 2560, 1400), displays, 3, &out));
    assert(CGRectEqualToRect(out, CGRectZero));
    assert(!sb_win_same_display(CGRectMake(0, 0, 100, 100), CGRectMake(0, 0, 200, 200), NULL, 0, &out));

    CGRect main_d = displays[1];
    CGRect max_r = CGRectMake(0, 25, 1440, 805);
    CGRect left_r = CGRectMake(0, 25, 720, 805);
    CGRect right_r = CGRectMake(720, 25, 720, 805);
    CGRect top_r = CGRectMake(0, 25, 1440, 402);
    CGRect bot_r = CGRectMake(0, 427, 1440, 403);
    CGRect br_q = CGRectMake(720, 427, 720, 403);

    // Same-display growth writes position first so width/height are not clamped at the old origin.
    assert(sb_win_frame_write_order(right_r, max_r, true, main_d) == SB_WIN_WRITE_POS_FIRST);
    assert(sb_win_frame_write_order(left_r, max_r, true, main_d) == SB_WIN_WRITE_POS_FIRST);
    assert(sb_win_frame_write_order(bot_r, max_r, true, main_d) == SB_WIN_WRITE_POS_FIRST);
    assert(sb_win_frame_write_order(br_q, max_r, true, main_d) == SB_WIN_WRITE_POS_FIRST);
    assert(sb_win_frame_write_order(CGRectMake(960, 25, 480, 805), CGRectMake(480, 25, 960, 805), true, main_d)
           == SB_WIN_WRITE_POS_FIRST);

    // Same-display shrink or pure move writes size first.
    assert(sb_win_frame_write_order(max_r, right_r, true, main_d) == SB_WIN_WRITE_SIZE_FIRST);
    assert(sb_win_frame_write_order(max_r, left_r, true, main_d) == SB_WIN_WRITE_SIZE_FIRST);
    assert(sb_win_frame_write_order(left_r, right_r, true, main_d) == SB_WIN_WRITE_SIZE_FIRST);

    // Mixed-axis moves pick whichever intermediate rect fits inside the display.
    assert(sb_win_frame_write_order(right_r, top_r, true, main_d) == SB_WIN_WRITE_POS_FIRST);
    assert(sb_win_frame_write_order(top_r, right_r, true, main_d) == SB_WIN_WRITE_SIZE_FIRST);

    // Empty display rect still falls back to growing vs shrinking.
    assert(sb_win_frame_write_order(right_r, max_r, true, CGRectZero) == SB_WIN_WRITE_POS_FIRST);
    assert(sb_win_frame_write_order(max_r, right_r, true, CGRectZero) == SB_WIN_WRITE_SIZE_FIRST);

    // Cross-display growth writes position first so the source display does not clamp the resize;
    // shrinking and mixed-axis moves that fit neither intermediate write size first.
    CGRect big_r = CGRectMake(1440, 25, 2560, 1400);
    assert(sb_win_frame_write_order(right_r, big_r, false, CGRectZero) == SB_WIN_WRITE_POS_FIRST);
    assert(sb_win_frame_write_order(big_r, max_r, false, CGRectZero) == SB_WIN_WRITE_SIZE_FIRST);
    assert(sb_win_frame_write_order_for_displays(max_r, big_r, displays[1], displays[2])
           == SB_WIN_WRITE_POS_FIRST);
    assert(sb_win_frame_write_order_for_displays(big_r, max_r, displays[2], displays[1])
           == SB_WIN_WRITE_SIZE_FIRST);
    CGRect portrait = CGRectMake(-1080, 0, 1080, 1920);
    CGRect landscape = CGRectMake(0, 0, 1920, 1080);
    assert(sb_win_frame_write_order_for_displays(
               CGRectMake(0, 25, 1920, 600), CGRectMake(-1080, 25, 1000, 1200), landscape, portrait)
           == SB_WIN_WRITE_SIZE_FIRST);
}

static void test_apply_right_half_to_maximize(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect dst = CGRectMake(0, 25, 1440, 805);
    FakeWin f = {
        .frame = CGRectMake(720, 25, 720, 805),
        .clamp_bounds = disp,
        .has_clamp = true,
        .drop_duplicate_size = true,
    };
    SbWinFrameIo io = make_io(&f);
    assert(sb_win_apply_frame(&io, dst, &disp, 1u));
    assert(strcmp(f.log, "PSP") == 0);
    assert(CGRectEqualToRect(f.frame, dst));
    assert(f.settle_calls == 0);
    assert(f.eui_set_calls == 0);
}

static void test_apply_maximize_to_right_half(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect dst = CGRectMake(720, 25, 720, 805);
    FakeWin f = {
        .frame = CGRectMake(0, 25, 1440, 805),
        .clamp_bounds = disp,
        .has_clamp = true,
    };
    SbWinFrameIo io = make_io(&f);
    assert(sb_win_apply_frame(&io, dst, &disp, 1u));
    assert(strcmp(f.log, "SPS") == 0);
    assert(CGRectEqualToRect(f.frame, dst));
    assert(f.settle_calls == 0);
}

static void test_apply_async_position_race_retries_once(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect dst = CGRectMake(0, 25, 1440, 805);
    FakeWin f = {
        .frame = CGRectMake(720, 25, 720, 805),
        .clamp_bounds = disp,
        .has_clamp = true,
        .delay_first_pos_commit = true,
        .eui = true,
    };
    SbWinFrameIo io = make_io(&f);
    assert(sb_win_apply_frame(&io, dst, &disp, 1u));
    // EUI stays disabled across the settle + follow-up write, then is restored at the end.
    assert(strcmp(f.log, "ePSPWPSPE") == 0);
    assert(f.settle_calls == 1);
    assert(f.eui == true);
    assert(CGRectEqualToRect(f.frame, dst));
}

static void test_apply_tolerance_and_eui_and_errors(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect dst = CGRectMake(0, 25, 1440, 805);

    // Within 2 pt tolerance: no settle or follow-up write.
    FakeWin within = {
        .frame = CGRectMake(720, 25, 720, 805),
        .readback_drift = CGSizeMake(-1.5, 0.0),
    };
    SbWinFrameIo io_within = make_io(&within);
    assert(sb_win_apply_frame(&io_within, dst, &disp, 1u));
    assert(strcmp(within.log, "PSP") == 0);
    assert(within.settle_calls == 0);

    // Beyond 2 pt tolerance on size only (e.g. clamped width or terminal cell snap): one size retry.
    FakeWin beyond = {
        .frame = CGRectMake(720, 25, 720, 805),
        .readback_drift = CGSizeMake(-3.0, 0.0),
    };
    SbWinFrameIo io_beyond = make_io(&beyond);
    assert(sb_win_apply_frame(&io_beyond, dst, &disp, 1u));
    assert(strcmp(beyond.log, "PSPWS") == 0);
    assert(beyond.settle_calls == 1);

    // If clearing AXEnhancedUserInterface fails, do not attempt to restore it.
    FakeWin eui_fail = {
        .frame = CGRectMake(720, 25, 720, 805),
        .eui = true,
        .fail_clear_eui = true,
    };
    SbWinFrameIo io_eui_fail = make_io(&eui_fail);
    assert(sb_win_apply_frame(&io_eui_fail, dst, &disp, 1u));
    assert(strcmp(eui_fail.log, "xPSP") == 0);
    assert(eui_fail.eui_set_calls == 1);

    // Write failure returns false, reverts the partial position write, skips retry, and restores EUI.
    FakeWin sz_fail = {
        .frame = CGRectMake(720, 25, 720, 805),
        .eui = true,
        .fail_set_size = true,
    };
    SbWinFrameIo io_sz_fail = make_io(&sz_fail);
    assert(!sb_win_apply_frame(&io_sz_fail, dst, &disp, 1u));
    assert(strcmp(sz_fail.log, "ePSPE") == 0);
    assert(CGRectEqualToRect(sz_fail.frame, CGRectMake(720, 25, 720, 805)));
    assert(sz_fail.eui == true);
    assert(sz_fail.settle_calls == 0);

    // Unknown initial frame falls back to size -> position -> size without retrying.
    FakeWin no_read = {
        .frame = CGRectMake(720, 25, 720, 805),
        .read_fails = true,
    };
    SbWinFrameIo io_no_read = make_io(&no_read);
    assert(sb_win_apply_frame(&io_no_read, dst, &disp, 1u));
    assert(strcmp(no_read.log, "SPS") == 0);
    assert(no_read.settle_calls == 0);
}

static void test_apply_cross_display_duplicate_size(void) {
    CGRect pair[2] = { CGRectMake(0, 0, 1440, 900), CGRectMake(1440, 0, 2560, 1440) };
    CGRect big_dst = CGRectMake(1440, 25, 2560, 1400);
    CGRect starts[2] = { CGRectMake(720, 25, 720, 805), CGRectMake(0, 25, 1440, 805) };
    for (size_t si = 0u; si < 2u; si++) {
        for (int drop = 0; drop < 2; drop++) {
            FakeWin cross = {
                .frame = starts[si],
                .has_clamp = true,
                .clamp_to_active_display = true,
                .displays = { pair[0], pair[1] },
                .display_count = 2u,
                .drop_duplicate_size = (drop != 0),
            };
            SbWinFrameIo io_cross = make_io(&cross);
            assert(sb_win_apply_frame(&io_cross, big_dst, pair, 2u));
            assert(strcmp(cross.log, "PSP") == 0);
            assert(CGRectEqualToRect(cross.frame, big_dst));
            assert(cross.settle_calls == 0);
        }
    }

    // Cross-display shrink still uses size -> position -> size and reaches the smaller target.
    CGRect small_dst = CGRectMake(0, 25, 1440, 805);
    FakeWin shrink = {
        .frame = big_dst,
        .has_clamp = true,
        .clamp_to_active_display = true,
        .displays = { pair[0], pair[1] },
        .display_count = 2u,
        .drop_duplicate_size = true,
    };
    SbWinFrameIo io_shrink = make_io(&shrink);
    assert(sb_win_apply_frame(&io_shrink, small_dst, pair, 2u));
    assert(strcmp(shrink.log, "SPS") == 0);
    assert(CGRectEqualToRect(shrink.frame, small_dst));

    // Mixed-axis cross-display pre-shrinks to min(cur, dst) so dst.size is not dropped as a duplicate.
    CGRect mixed_pair[2] = { CGRectMake(-1080, 0, 1080, 1920), CGRectMake(0, 0, 1920, 1080) };
    CGRect mixed_dst = CGRectMake(-1080, 25, 1000, 1200);
    FakeWin mixed = {
        .frame = CGRectMake(0, 25, 1920, 600),
        .has_clamp = true,
        .clamp_to_active_display = true,
        .displays = { mixed_pair[0], mixed_pair[1] },
        .display_count = 2u,
        .drop_duplicate_size = true,
    };
    SbWinFrameIo io_mixed = make_io(&mixed);
    assert(sb_win_apply_frame(&io_mixed, mixed_dst, mixed_pair, 2u));
    assert(strcmp(mixed.log, "SPS") == 0);
    assert(CGRectEqualToRect(mixed.frame, mixed_dst));
    assert(mixed.settle_calls == 0);
}

static void test_apply_partial_failure_reverts(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect start = CGRectMake(100, 100, 640, 480);
    CGRect right = CGRectMake(720, 25, 720, 805);
    CGRect max_r = CGRectMake(0, 25, 1440, 805);

    // POS_FIRST: failed resize reverts the moved origin back to start.
    FakeWin f_sz = { .frame = start, .fail_set_size = true };
    SbWinFrameIo io_sz = make_io(&f_sz);
    assert(!sb_win_apply_frame(&io_sz, right, &disp, 1u));
    assert(CGRectEqualToRect(f_sz.frame, start));

    // Best-effort mode (non-strict single-window move) preserves the move for fixed-size windows.
    FakeWin f_best = { .frame = start, .fail_set_size = true };
    SbWinFrameIo io_best = make_io(&f_best);
    assert(!sb_win_apply_frame_mode(&io_best, right, &disp, 1u, false));
    assert(CGRectEqualToRect(f_best.frame, CGRectMake(720, 25, 640, 480)));

    // POS_FIRST: second position write fails after resize -> reverts size then position.
    FakeWin f_pos2 = {
        .frame = right,
        .clamp_bounds = disp,
        .has_clamp = true,
        .fail_set_pos_call = 2,
    };
    SbWinFrameIo io_pos2 = make_io(&f_pos2);
    assert(!sb_win_apply_frame(&io_pos2, max_r, &disp, 1u));
    assert(CGRectEqualToRect(f_pos2.frame, right));

    // SIZE_FIRST: failed position write reverts the initial shrink.
    FakeWin f_pos = { .frame = max_r, .clamp_bounds = disp, .has_clamp = true, .fail_set_pos = true };
    SbWinFrameIo io_pos = make_io(&f_pos);
    assert(!sb_win_apply_frame(&io_pos, right, &disp, 1u));
    assert(CGRectEqualToRect(f_pos.frame, max_r));

    // SIZE_FIRST: failed resize reverts the position write.
    FakeWin f_s_sz = { .frame = max_r, .fail_set_size = true };
    SbWinFrameIo io_s_sz = make_io(&f_s_sz);
    assert(!sb_win_apply_frame(&io_s_sz, right, &disp, 1u));
    assert(CGRectEqualToRect(f_s_sz.frame, max_r));

    // SIZE_FIRST: second size write fails after move -> reverts position then size.
    FakeWin f_sz2 = {
        .frame = max_r,
        .clamp_bounds = disp,
        .has_clamp = true,
        .fail_set_size_call = 2,
    };
    SbWinFrameIo io_sz2 = make_io(&f_sz2);
    assert(!sb_win_apply_frame(&io_sz2, right, &disp, 1u));
    assert(CGRectEqualToRect(f_sz2.frame, max_r));
}

static void test_apply_unchanged_size_writes_pos_only(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect start = CGRectMake(120, 140, 320, 240);
    CGRect centered = CGRectMake(560, 308, 320, 240);

    // Fixed-size window (read-only AXSize): succeeds in both strict and best-effort mode with no S write.
    FakeWin fixed = { .frame = start, .fail_set_size = true };
    SbWinFrameIo io_fixed = make_io(&fixed);
    assert(sb_win_apply_frame(&io_fixed, centered, &disp, 1u));
    assert(strcmp(fixed.log, "P") == 0);
    assert(fixed.size_calls == 0);
    assert(CGRectEqualToRect(fixed.frame, centered));

    // %.2f TSV round-trip drift within SB_WIN_SIZE_SAME_TOL_PT still skips AXSize.
    FakeWin rounded = { .frame = CGRectMake(120, 140, 320.004, 239.996), .fail_set_size = true };
    SbWinFrameIo io_rounded = make_io(&rounded);
    assert(sb_win_apply_frame_mode(&io_rounded, centered, &disp, 1u, false));
    assert(strcmp(rounded.log, "P") == 0 && rounded.size_calls == 0);

    // Async position lag retries only AXPosition, never AXSize.
    FakeWin lagged = { .frame = start, .fail_set_size = true, .delay_first_pos_commit = true };
    SbWinFrameIo io_lagged = make_io(&lagged);
    assert(sb_win_apply_frame_mode(&io_lagged, centered, &disp, 1u, false));
    assert(strcmp(lagged.log, "PWP") == 0 && lagged.size_calls == 0);
    assert(CGRectEqualToRect(lagged.frame, centered));

    // A real 1 pt resize still writes AXSize.
    FakeWin resized = { .frame = start };
    SbWinFrameIo io_resized = make_io(&resized);
    assert(sb_win_apply_frame(&io_resized, CGRectMake(560, 308, 321, 240), &disp, 1u));
    assert(resized.size_calls > 0);
}

int main(void) {
    test_display_lookup_and_order();
    test_apply_right_half_to_maximize();
    test_apply_maximize_to_right_half();
    test_apply_async_position_race_retries_once();
    test_apply_tolerance_and_eui_and_errors();
    test_apply_cross_display_duplicate_size();
    test_apply_partial_failure_reverts();
    test_apply_unchanged_size_writes_pos_only();
    printf("window_frame_write_test: PASSED\n");
    return 0;
}
