// clang -std=c23 -O2 -Wall -Wextra -Werror tests/windows_win_core_test.c -o .build/windows_win_core_test
// Pure checks for clamping fixed-size Windows window origins inside the target monitor's work area.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../libs/switchblade_host/win/http_win_core.h"
#include "../libs/switchblade_host/win/menu_items_win_core.h"
#include "../libs/switchblade_host/win/ocr_win_core.h"
#include "../libs/switchblade_host/win/preview_core.h"
#include "../libs/switchblade_host/win/windows_win_core.h"

static void test_right_and_bottom_overflow(void) {
    // 1920x1040 work area, 1200x700 fixed-size window placed at Right Half (960, 0) -> (720, 0).
    int32_t x = 960, y = 0;
    wm_clamp_fixed_origin(&x, &y, 1200, 700, 0, 0, 1920, 1040);
    assert(x == 720 && y == 0);
    assert(x + 1200 == 1920 && y + 700 <= 1040);

    // Bottom Half (0, 520) with 1200x700 -> (0, 340).
    x = 0;
    y = 520;
    wm_clamp_fixed_origin(&x, &y, 1200, 700, 0, 0, 1920, 1040);
    assert(x == 0 && y == 340);

    // Bottom-Right Quarter (960, 520) with 1200x700 -> (720, 340).
    x = 960;
    y = 520;
    wm_clamp_fixed_origin(&x, &y, 1200, 700, 0, 0, 1920, 1040);
    assert(x == 720 && y == 340);

    // Bottom-Right Quarter (960, 520) with 960x800 fits horizontally but overflows vertically -> (960, 240).
    x = 960;
    y = 520;
    wm_clamp_fixed_origin(&x, &y, 960, 800, 0, 0, 1920, 1040);
    assert(x == 960 && y == 240);
    assert(x + 960 == 1920 && y + 800 == 1040);

    // A smaller fixed-size window that already fits at (960, 0) stays put.
    x = 960;
    y = 0;
    wm_clamp_fixed_origin(&x, &y, 500, 400, 0, 0, 1920, 1040);
    assert(x == 960 && y == 0);
}

static void test_negative_origin_and_oversized(void) {
    // Secondary monitor to the left: [-2560, 0) x [-1440, -40).
    int32_t x = -1280, y = -740;
    wm_clamp_fixed_origin(&x, &y, 1600, 900, -2560, -1440, 0, -40);
    assert(x == -1600 && y == -940);

    // Origin past the left/top edge clamps back to work_left/work_top (e.g. left/top taskbar).
    x = 10;
    y = 0;
    wm_clamp_fixed_origin(&x, &y, 400, 300, 48, 32, 1920, 1080);
    assert(x == 48 && y == 32);

    // Window larger than the work area anchors to the top-left edge so the title bar stays visible.
    x = 960;
    y = 520;
    wm_clamp_fixed_origin(&x, &y, 2400, 1200, 0, 0, 1920, 1040);
    assert(x == 0 && y == 0);

    // Degenerate bounds or sizes leave the origin unchanged.
    x = 100;
    y = 200;
    wm_clamp_fixed_origin(&x, &y, 0, 300, 0, 0, 1920, 0);
    assert(x == 100 && y == 200);
}

static void test_oversized_cross_monitor_anchor(void) {
    // Stacked displays: 1280x720 upper (work bottom -40) above 3840x2160 primary (work bottom 2120).
    // A 1000x1600 fixed-size window anchored at (0, -720) overlaps primary more than upper
    // (880,000 vs 720,000 px^2), yet must stay anchored on the upper display.
    WmWorkRect upper = { 0, -720, 1280, -40 };
    WmWorkRect primary = { 0, 0, 3840, 2120 };
    WmWorkRect empty = { 0, 0, 0, 0 };
    int32_t x = 0, y = -720;
    wm_clamp_fixed_origin_best(&x, &y, 1000, 1600, upper, primary);
    assert(x == 0 && y == -720);

    // Slightly inset (e.g. un-clamped gap or top taskbar) still anchors to the upper display.
    x = 0;
    y = -708;
    wm_clamp_fixed_origin_best(&x, &y, 1000, 1600, upper, primary);
    assert(x == 0 && y == -720);

    // Control: a 1000x600 window on the upper display stays entirely inside its work area
    // (same monitor for origin and rect, so origin_work is passed as empty).
    x = 0;
    y = -720;
    wm_clamp_fixed_origin_best(&x, &y, 1000, 600, empty, upper);
    assert(x == 0 && y == -720 && y + 600 <= upper.bottom);

    // Restore back to primary (0, 0) stays on primary.
    x = 0;
    y = 0;
    wm_clamp_fixed_origin_best(&x, &y, 1000, 1600, empty, primary);
    assert(x == 0 && y == 0);

    // Side-by-side: a 3000x500 window anchored on a 1280x720 left display spills onto primary
    // (1720 vs 1280 px wide) and stays anchored at (-1280, 0).
    WmWorkRect left = { -1280, 0, 0, 680 };
    x = -1280;
    y = 0;
    wm_clamp_fixed_origin_best(&x, &y, 3000, 500, left, primary);
    assert(x == -1280 && y == 0);

    // A window that fits on both displays and only peeks 10 px across the seam stays with the
    // largest-overlap monitor instead of being yanked onto the left display.
    x = -10;
    y = 100;
    wm_clamp_fixed_origin_best(&x, &y, 800, 600, left, primary);
    assert(x == 0 && y == 100);

    // A tall window peeking 10 px into the upper monitor's bottom edge also stays on primary.
    x = 0;
    y = -10;
    wm_clamp_fixed_origin_best(&x, &y, 1000, 1600, upper, primary);
    assert(x == 0 && y == 0);

    // Degenerate rect_work falls back to origin_work; both degenerate leaves origin unchanged.
    x = 500;
    y = -720;
    wm_clamp_fixed_origin_best(&x, &y, 1000, 1600, upper, empty);
    assert(x == 280 && y == -720);
    x = 12;
    y = 34;
    wm_clamp_fixed_origin_best(&x, &y, 1000, 1600, empty, empty);
    assert(x == 12 && y == 34);
}

static void test_action_target_resolution(void) {
    const uint32_t pid = 4242u;
    const uint32_t other_pid = 9001u;
    const uint64_t win_a = 0x10010u;
    const uint64_t win_b = 0x10020u;

    assert(wm_action_allows_pid_fallback(SWITCHBLADE_WIN_OP_FOCUS) == 1);
    assert(wm_action_allows_pid_fallback(SWITCHBLADE_WIN_OP_CLOSE) == 0);
    assert(wm_action_allows_pid_fallback(SWITCHBLADE_WIN_OP_MINIMIZE) == 0);
    assert(wm_action_allows_pid_fallback(SWITCHBLADE_WIN_OP_QUIT) == 0);
    assert(wm_action_allows_pid_fallback(0u) == 0);

    // Live matching window A is selected for every per-window op.
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_FOCUS, win_a, pid, 1, pid, win_b) == win_a);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_CLOSE, win_a, pid, 1, pid, win_b) == win_a);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_MINIMIZE, win_a, pid, 1, pid, win_b) == win_a);

    // Once A closes, Close and Minimize must never redirect to sibling window B in the same process.
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_CLOSE, win_a, pid, 0, 0u, win_b) == 0u);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_MINIMIZE, win_a, pid, 0, 0u, win_b) == 0u);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_FOCUS, win_a, pid, 0, 0u, win_b) == win_b);

    // A handle recycled by another process is also rejected for Close and Minimize.
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_CLOSE, win_a, pid, 1, other_pid, win_b) == 0u);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_MINIMIZE, win_a, pid, 1, other_pid, win_b) == 0u);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_FOCUS, win_a, pid, 1, other_pid, win_b) == win_b);

    // Missing wid or pid never targets a sibling for Close or Minimize.
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_CLOSE, 0u, pid, 0, 0u, win_b) == 0u);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_MINIMIZE, 0u, pid, 0, 0u, win_b) == 0u);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_FOCUS, 0u, pid, 0, 0u, win_b) == win_b);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_FOCUS, win_a, 0u, 1, 0u, win_b) == 0u);
    assert(wm_resolve_action_target(SWITCHBLADE_WIN_OP_CLOSE, win_a, 0u, 1, 0u, win_b) == 0u);
}

static void test_clip_maximized_frame(void) {
    // #853: 1920x1080 primary with 48 px bottom taskbar; 100% DPI maximized overhang is 8 px/side.
    WmWorkRect work = { 0, 0, 1920, 1032 };
    WmWorkRect raw = { -8, -8, 1928, 1040 };
    WmWorkRect c = wm_clip_maximized_frame(raw, work);
    assert(c.left == 0 && c.top == 0 && c.right == 1920 && c.bottom == 1032);

    // Secondary monitor on the left with negative coordinates.
    WmWorkRect left_work = { -1920, 0, 0, 1032 };
    WmWorkRect left_raw = { -1928, -8, 8, 1040 };
    WmWorkRect lc = wm_clip_maximized_frame(left_raw, left_work);
    assert(lc.left == -1920 && lc.top == 0 && lc.right == 0 && lc.bottom == 1032);

    // 200% DPI monitor (16 px overhang) and a window with a smaller WM_GETMINMAXINFO max size.
    WmWorkRect hi_work = { 0, 0, 3840, 2064 };
    WmWorkRect hi_raw = { -16, -16, 3856, 2080 };
    WmWorkRect hc = wm_clip_maximized_frame(hi_raw, hi_work);
    assert(hc.left == 0 && hc.top == 0 && hc.right == 3840 && hc.bottom == 2064);

    WmWorkRect small = { 100, 50, 1000, 800 };
    WmWorkRect sc = wm_clip_maximized_frame(small, work);
    assert(sc.left == 100 && sc.top == 50 && sc.right == 1000 && sc.bottom == 800);

    // Degenerate or disjoint work area leaves the frame untouched.
    WmWorkRect empty = { 0, 0, 0, 0 };
    WmWorkRect ec = wm_clip_maximized_frame(raw, empty);
    assert(ec.left == -8 && ec.top == -8 && ec.right == 1928 && ec.bottom == 1040);
    WmWorkRect far = { 4000, 0, 5920, 1032 };
    WmWorkRect fc = wm_clip_maximized_frame(raw, far);
    assert(fc.left == -8 && fc.top == -8 && fc.right == 1928 && fc.bottom == 1040);
}

static void test_menu_items_uia_depth(void) {
    // #810: MENU_ITEMS_V1 numbers menu bar parents at depth 0 and their direct items at depth 1.
    unsigned top = mi_top_level_depth();
    assert(top == 0u);
    assert(mi_can_descend(top));
    assert(mi_child_depth(top) == 1u);
    assert(mi_can_descend(MI_MAX_DEPTH - 1u));
    assert(!mi_can_descend(MI_MAX_DEPTH));
}

static void test_ocr_empty_hstring(void) {
    // #820: WinRT returns S_OK (0) with a NULL HSTRING for an empty recognition result.
    bool del = true;
    char rec[64] = "ERROR";
    rec[3] = '\0';
    bool ok = sb_ocr_consume_text_result(0, false, &del);
    assert(ok && !del);
    sb_ocr_finish_record(rec, sizeof(rec), ok);
    assert(strcmp(rec, "EMPTY") == 0);

    // Non-NULL HSTRING that trims to empty (whitespace-only) is also EMPTY and must be deleted.
    memcpy(rec, "ERROR", sizeof("ERROR"));
    rec[3] = '\0';
    ok = sb_ocr_consume_text_result(0, true, &del);
    assert(ok && del);
    sb_ocr_finish_record(rec, sizeof(rec), ok);
    assert(strcmp(rec, "EMPTY") == 0);

    // Non-empty recognized text produces OK\t<text> and deletes the HSTRING.
    memcpy(rec, "ERROR", sizeof("ERROR"));
    memcpy(rec + 3, "Hello", sizeof("Hello"));
    ok = sb_ocr_consume_text_result(0, true, &del);
    assert(ok && del);
    sb_ocr_finish_record(rec, sizeof(rec), ok);
    assert(strcmp(rec, "OK\tHello") == 0);

    // Failed HRESULT (E_FAIL = 0x80004005) produces ERROR and does not delete.
    const int32_t e_fail = (int32_t)0x80004005u;
    memcpy(rec, "OK\tX", sizeof("OK\tX"));
    ok = sb_ocr_consume_text_result(e_fail, false, &del);
    assert(!ok && !del);
    sb_ocr_finish_record(rec, sizeof(rec), ok);
    assert(strcmp(rec, "ERROR") == 0);
    assert(!sb_ocr_consume_text_result(e_fail, true, &del) && !del);
    assert(sb_ocr_consume_text_result(0, false, NULL));
}

static void test_monitor_overlay_bounds(void) {
    int32_t ox = 0, oy = 0;
    uint32_t w = 0u, h = 0u;

    // A: 2560x1440 at 150%, right of 1920x1080 at 100% — origin stays physical (1920, 0).
    wm_monitor_overlay_bounds((WmWorkRect){ 1920, 0, 4480, 1440 }, 1.5f, &ox, &oy, &w, &h);
    assert(ox == 1920 && oy == 0 && w == 1707u && h == 960u);

    // B: 2560x1440 at 150%, left of primary — negative physical origin is not divided by scale.
    wm_monitor_overlay_bounds((WmWorkRect){ -2560, 0, 0, 1440 }, 1.5f, &ox, &oy, &w, &h);
    assert(ox == -2560 && oy == 0 && w == 1707u && h == 960u);

    // C: 3840x2160 at 200%, right of 2560x1440 at 100%.
    wm_monitor_overlay_bounds((WmWorkRect){ 2560, 0, 6400, 2160 }, 2.0f, &ox, &oy, &w, &h);
    assert(ox == 2560 && oy == 0 && w == 1920u && h == 1080u);

    // D: 3840x2160 at 200%, right of 3840x2160 at 200% (must not land in the [1920, 3840) gap).
    wm_monitor_overlay_bounds((WmWorkRect){ 3840, 0, 7680, 2160 }, 2.0f, &ox, &oy, &w, &h);
    assert(ox == 3840 && oy == 0 && w == 1920u && h == 1080u);

    // Vertically stacked scaled displays above and below primary keep physical top.
    wm_monitor_overlay_bounds((WmWorkRect){ 0, -1440, 2560, 0 }, 1.5f, &ox, &oy, &w, &h);
    assert(ox == 0 && oy == -1440 && w == 1707u && h == 960u);
    wm_monitor_overlay_bounds((WmWorkRect){ 0, 2160, 3840, 4320 }, 2.0f, &ox, &oy, &w, &h);
    assert(ox == 0 && oy == 2160 && w == 1920u && h == 1080u);

    // Controls: 100% secondary and 150% primary at (0, 0).
    wm_monitor_overlay_bounds((WmWorkRect){ 2560, 0, 4480, 1080 }, 1.0f, &ox, &oy, &w, &h);
    assert(ox == 2560 && oy == 0 && w == 1920u && h == 1080u);
    wm_monitor_overlay_bounds((WmWorkRect){ 0, 0, 2560, 1440 }, 1.5f, &ox, &oy, &w, &h);
    assert(ox == 0 && oy == 0 && w == 1707u && h == 960u);

    // Degenerate rects clamp to 16x16 pt; non-positive or NaN scale falls back to 1.0.
    wm_monitor_overlay_bounds((WmWorkRect){ 100, 200, 100, 150 }, 1.5f, &ox, &oy, &w, &h);
    assert(ox == 100 && oy == 200 && w == 16u && h == 16u);
    wm_monitor_overlay_bounds((WmWorkRect){ 100, 200, 900, 800 }, 0.0f, &ox, &oy, &w, &h);
    assert(ox == 100 && oy == 200 && w == 800u && h == 600u);
    wm_monitor_overlay_bounds((WmWorkRect){ 100, 200, 900, 800 }, 0.0f / 0.0f, &ox, &oy, &w, &h);
    assert(ox == 100 && oy == 200 && w == 800u && h == 600u);
}

static void test_cross_dpi_move_and_reapply(void) {
    // Scale-difference detection: standard Windows DPI pairs, 1 DPI step, near-equal, and invalid.
    assert(wm_scales_differ(1.0f, 1.5f) == 1);
    assert(wm_scales_differ(1.5f, 1.0f) == 1);
    assert(wm_scales_differ(2.0f, 1.25f) == 1);
    assert(wm_scales_differ(1.0f, 97.0f / 96.0f) == 1);
    assert(wm_scales_differ(1.0f, 1.0f) == 0);
    assert(wm_scales_differ(1.5f, 1.5f) == 0);
    assert(wm_scales_differ(1.0f, 1.0005f) == 0);
    assert(wm_scales_differ(0.0f, 1.5f) == 0);
    assert(wm_scales_differ(1.0f, -1.0f) == 0);
    assert(wm_scales_differ(1.0f, 0.0f / 0.0f) == 0);
    assert(wm_scales_differ(1.0f / 0.0f, 1.0f) == 0);

    // Eligibility: requires a different monitor, different scale, resizable, and not hung.
    assert(wm_is_cross_dpi_move(1, 1.0f, 1.5f, 1, 0) == 1);
    assert(wm_is_cross_dpi_move(0, 1.0f, 1.5f, 1, 0) == 0);
    assert(wm_is_cross_dpi_move(1, 1.0f, 1.0f, 1, 0) == 0);
    assert(wm_is_cross_dpi_move(1, 1.5f, 1.5f, 1, 0) == 0);
    assert(wm_is_cross_dpi_move(1, 1.0f, 1.5f, 0, 0) == 0);
    assert(wm_is_cross_dpi_move(1, 1.0f, 1.5f, 1, 1) == 0);

    // #919: 100% -> 150% Next Display plans 1280x796 on B; WM_DPICHANGED rescales to 1920x1194.
    // Second pass re-applies the target expanded by the freshly measured 150% DWM inset (10 px).
    WmWorkRect target_b = { 1920, 318, 3200, 1114 };
    WmWorkRect scaled_up = { 1920, 318, 3840, 1512 };
    WmWorkRect inset_150 = { 10, 0, 10, 10 };
    WmWorkRect outer = { 0, 0, 0, 0 };
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_b, scaled_up, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 1);
    assert(outer.left == 1910 && outer.top == 318 && outer.right == 3210 && outer.bottom == 1124);

    // Reverse direction: 150% -> 100% shrinks 960x600 to 640x400; second pass restores 960x600
    // with the freshly measured 100% DWM inset (7 px).
    WmWorkRect target_a = { 0, 240, 960, 840 };
    WmWorkRect scaled_down = { 0, 240, 640, 640 };
    WmWorkRect inset_100 = { 7, 0, 7, 7 };
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_a, scaled_down, inset_100,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 1);
    assert(outer.left == -7 && outer.top == 240 && outer.right == 967 && outer.bottom == 847);

    // Negative-origin secondary display to the left of primary.
    WmWorkRect target_left = { -1280, 0, 0, 1380 };
    WmWorkRect spilled = { -1280, 0, 640, 2070 };
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_left, spilled, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 1);
    assert(outer.left == -1290 && outer.top == 0 && outer.right == 10 && outer.bottom == 1390);

    // Exact match, 1 px shift, and 1 px single-edge rounding skip the second pass.
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_b, target_b, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 0);
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_b,
                                     (WmWorkRect){ 1921, 319, 3201, 1115 }, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 0);
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_b,
                                     (WmWorkRect){ 1920, 318, 3201, 1114 }, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 0);

    // Opposite 1 px inset rounding on both sides (2 px width drift) and 2 px edge drift re-apply.
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_b,
                                     (WmWorkRect){ 1919, 318, 3201, 1114 }, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 1);
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_b,
                                     (WmWorkRect){ 1920, 318, 3202, 1114 }, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 1);

    // Same-DPI, fixed-size, hung, and degenerate rects never trigger a second pass.
    assert(wm_plan_cross_dpi_reapply(0, 1, 0, target_b, scaled_up, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 0);
    assert(wm_plan_cross_dpi_reapply(1, 0, 0, target_b, scaled_up, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 0);
    assert(wm_plan_cross_dpi_reapply(1, 1, 1, target_b, scaled_up, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 0);
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, (WmWorkRect){ 0, 0, 0, 100 }, scaled_up, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 0);
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_b, (WmWorkRect){ 0, 0, 100, 0 }, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, &outer) == 0);

    // Out-of-range insets clamp to [0, WM_FRAME_INSET_MAX], and NULL out_outer is safe.
    WmWorkRect clamped = wm_expand_rect_by_inset((WmWorkRect){ 100, 200, 500, 600 },
                                                 (WmWorkRect){ -5, 100, 12, 999 });
    assert(clamped.left == 100 && clamped.top == 200 - WM_FRAME_INSET_MAX &&
           clamped.right == 512 && clamped.bottom == 600 + WM_FRAME_INSET_MAX);
    assert(wm_plan_cross_dpi_reapply(1, 1, 0, target_b, scaled_up, inset_150,
                                     WM_CROSS_DPI_TOLERANCE_PX, NULL) == 1);
}

static void test_resolve_app_frame_pid(void) {
    // Non-minimized frame: keep only a distinct hosted CoreWindow PID; drop empty ghosts.
    assert(wm_resolve_app_frame_pid(100u, 500u, 0) == 500u);
    assert(wm_resolve_app_frame_pid(100u, 0u, 0) == 0u);
    assert(wm_resolve_app_frame_pid(100u, 100u, 0) == 0u);
    assert(wm_resolve_app_frame_pid(0u, 0u, 0) == 0u);

    // Minimized frame (#1045): prefer a distinct CoreWindow PID, otherwise fall back to frame_pid
    // because Windows detaches the CoreWindow child while a Store app is minimized.
    assert(wm_resolve_app_frame_pid(100u, 500u, 1) == 500u);
    assert(wm_resolve_app_frame_pid(100u, 0u, 1) == 100u);
    assert(wm_resolve_app_frame_pid(100u, 100u, 1) == 100u);
    assert(wm_resolve_app_frame_pid(0u, 0u, 1) == 0u);
}

static void test_ocr_multiline_and_cjk(void) {
    char out[256];

    // #1336: Screen OCR (keep_lines=true) preserves line breaks, trims edges, drops blank lines,
    // and turns tabs/controls into spaces; clipboard OCR (keep_lines=false) stays on one line.
    const char *addr = "  12 Main\tStreet  \r\n\r\n  Springfield \n USA \r\n";
    sb_ocr_clean_utf8(addr, strlen(addr), out, sizeof(out), true);
    assert(strcmp(out, "12 Main Street\nSpringfield\nUSA") == 0);

    sb_ocr_clean_utf8(addr, strlen(addr), out, sizeof(out), false);
    assert(strcmp(out, "12 Main Street Springfield USA") == 0);

    // Unicode line separators (NEL U+0085, LS U+2028, PS U+2029) and runs of ASCII spaces.
    const char *uni = "a   b\xC2\x85" "c\xE2\x80\xA8" "d\xE2\x80\xA9" "e";
    sb_ocr_clean_utf8(uni, strlen(uni), out, sizeof(out), true);
    assert(strcmp(out, "a b\nc\nd\ne") == 0);

    // OcrResult.Lines accumulation skips blank lines and avoids trailing '\n' on truncation.
    char joined[32] = {0};
    size_t jlen = 0u;
    sb_ocr_append_line_utf8(joined, sizeof(joined), &jlen, "   ", 3u);
    assert(jlen == 0u && joined[0] == '\0');
    sb_ocr_append_line_utf8(joined, sizeof(joined), &jlen, " 12 Main ", 9u);
    sb_ocr_append_line_utf8(joined, sizeof(joined), &jlen, "\t\r\n", 3u);
    sb_ocr_append_line_utf8(joined, sizeof(joined), &jlen, "USA", 3u);
    assert(strcmp(joined, "12 Main\nUSA") == 0 && jlen == strlen("12 Main\nUSA"));

    char tight[9] = {0};
    size_t tlen = 0u;
    sb_ocr_append_line_utf8(tight, sizeof(tight), &tlen, "1234567", 7u);
    sb_ocr_append_line_utf8(tight, sizeof(tight), &tlen, "XYZ", 3u);
    assert(strcmp(tight, "1234567") == 0 && tlen == 7u);

    // Truncation before a multi-byte UTF-8 character must not leave a trailing space or newline.
    char cut[6] = {0};
    const char *mb = "ab \xE4\xBD\xA0"; // "ab 你" (6 bytes, needs cap >= 7)
    sb_ocr_clean_utf8(mb, strlen(mb), cut, sizeof(cut), false);
    assert(strcmp(cut, "ab") == 0);
    const char *mb_nl = "ab\n\xE4\xBD\xA0";
    sb_ocr_clean_utf8(mb_nl, strlen(mb_nl), cut, sizeof(cut), true);
    assert(strcmp(cut, "ab") == 0);

    // #1337: Remove spurious spaces inserted between adjacent Chinese/Japanese characters.
    const char *zh = "\xE5\xBF\xAB \xE6\x8D\xB7 \xE9\x94\xAE \xE6\x8C\x87 \xE5\x8D\x97"; // 快 捷 键 指 南
    sb_ocr_clean_utf8(zh, strlen(zh), out, sizeof(out), false);
    assert(strcmp(out, "\xE5\xBF\xAB\xE6\x8D\xB7\xE9\x94\xAE\xE6\x8C\x87\xE5\x8D\x97") == 0);

    const char *zh_punct = "\xE4\xBD\xA0 \xE5\xA5\xBD \xEF\xBC\x8C \xE4\xB8\x96 \xE7\x95\x8C \xEF\xBC\x81";
    sb_ocr_clean_utf8(zh_punct, strlen(zh_punct), out, sizeof(out), true);
    assert(strcmp(out, "\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C\xEF\xBC\x81") == 0);

    // Japanese Kanji + Katakana + Hiragana.
    const char *ja = "\xE6\x9D\xB1 \xE4\xBA\xAC \xE3\x82\xBF \xE3\x83\xAF \xE3\x83\xBC \xE3\x81\xA7 \xE3\x81\x99";
    sb_ocr_clean_utf8(ja, strlen(ja), out, sizeof(out), true);
    assert(strcmp(out, "\xE6\x9D\xB1\xE4\xBA\xAC\xE3\x82\xBF\xE3\x83\xAF\xE3\x83\xBC\xE3\x81\xA7\xE3\x81\x99") == 0);

    // Multiline Chinese keeps the line break in Screen OCR.
    const char *zh_ml = "\xE4\xBD\xA0 \xE5\xA5\xBD\r\n\xE4\xB8\x96 \xE7\x95\x8C";
    sb_ocr_clean_utf8(zh_ml, strlen(zh_ml), out, sizeof(out), true);
    assert(strcmp(out, "\xE4\xBD\xA0\xE5\xA5\xBD\n\xE4\xB8\x96\xE7\x95\x8C") == 0);

    // Mixed Chinese + English keeps word spaces around Latin runs.
    const char *mixed = "\xE4\xBD\xA0 \xE5\xA5\xBD Windows 11 \xE4\xB8\x96 \xE7\x95\x8C";
    sb_ocr_clean_utf8(mixed, strlen(mixed), out, sizeof(out), true);
    assert(strcmp(out, "\xE4\xBD\xA0\xE5\xA5\xBD Windows 11 \xE4\xB8\x96\xE7\x95\x8C") == 0);

    // Korean (Hangul) keeps its word spaces.
    const char *ko = "\xEC\x95\x88\xEB\x85\x95 \xED\x95\x98\xEC\x84\xB8\xEC\x9A\x94"; // 안녕 하세요
    sb_ocr_clean_utf8(ko, strlen(ko), out, sizeof(out), true);
    assert(strcmp(out, ko) == 0);

    // CJK Extension B (4-byte UTF-8, U+20000).
    const char *extb = "\xF0\xA0\x80\x80 \xE5\xA5\xBD";
    sb_ocr_clean_utf8(extb, strlen(extb), out, sizeof(out), false);
    assert(strcmp(out, "\xF0\xA0\x80\x80\xE5\xA5\xBD") == 0);
}

static void test_ocr_capture_plan_and_pad(void) {
    SbOcrCapturePlan p = {0};

    // #1338: Tight single-line selection (90x27) is upscaled and padded to >= 64 px on both axes.
    assert(sb_ocr_plan_capture_size(90u, 27u, 2600u, &p));
    assert(p.scaled_w == 270u && p.scaled_h == 81u);
    assert(p.out_w == 302u && p.out_h == 113u);
    assert(p.pad_x == 16u && p.pad_y == 16u);

    // Wide thin line stays within max_dim while reaching >= 64 px height via 2x scale + padding.
    assert(sb_ocr_plan_capture_size(1200u, 24u, 2600u, &p));
    assert(p.scaled_w == 2400u && p.scaled_h == 48u);
    assert(p.out_w == 2432u && p.out_h == 80u);
    assert(p.pad_x == 16u && p.pad_y == 16u);

    // Near-max-dim thin line cannot upscale past max_dim; padding still brings height to 64 px.
    assert(sb_ocr_plan_capture_size(2600u, 20u, 2600u, &p));
    assert(p.scaled_w == 2600u && p.scaled_h == 20u);
    assert(p.out_w == 2600u && p.out_h == 64u);
    assert(p.pad_x == 0u && p.pad_y == 22u);

    // Minimum 3x3 selection caps upscale at 3x and pads to 64x64.
    assert(sb_ocr_plan_capture_size(3u, 3u, 2600u, &p));
    assert(p.scaled_w == 9u && p.scaled_h == 9u);
    assert(p.out_w == 64u && p.out_h == 64u);
    assert(p.pad_x == 27u && p.pad_y == 27u);

    // Normal and exact-threshold selections are untouched.
    assert(sb_ocr_plan_capture_size(400u, 200u, 2600u, &p));
    assert(p.scaled_w == 400u && p.scaled_h == 200u && p.out_w == 400u && p.out_h == 200u);
    assert(p.pad_x == 0u && p.pad_y == 0u);
    assert(sb_ocr_plan_capture_size(64u, 64u, 2600u, &p));
    assert(p.out_w == 64u && p.out_h == 64u && p.pad_x == 0u && p.pad_y == 0u);

    // Oversized selection downscales to max_dim without padding when both sides stay >= 64.
    assert(sb_ocr_plan_capture_size(5200u, 2600u, 2600u, &p));
    assert(p.scaled_w == 2600u && p.scaled_h == 1300u && p.out_w == 2600u && p.out_h == 1300u);

    // Invalid inputs fail cleanly.
    assert(!sb_ocr_plan_capture_size(0u, 10u, 2600u, &p));
    assert(!sb_ocr_plan_capture_size(10u, 0u, 2600u, &p));
    assert(!sb_ocr_plan_capture_size(10u, 10u, 0u, &p));
    assert(!sb_ocr_plan_capture_size(10u, 10u, 2600u, NULL));

    // Padding uses the averaged corner color (dark-mode friendly) and forces opaque alpha.
    const uint8_t src[2 * 2 * 4] = {
        20, 30, 40, 0,   20, 30, 40, 12,
        20, 30, 40, 77,  20, 30, 40, 99,
    };
    SbOcrCapturePlan small = { 2u, 2u, 4u, 4u, 1u, 1u };
    uint8_t dst[4 * 4 * 4];
    memset(dst, 0, sizeof(dst));
    sb_ocr_pad_bgra(src, &small, dst);
    for (size_t i = 0u; i < 16u; i++) {
        assert(dst[i * 4u + 0u] == 20u && dst[i * 4u + 1u] == 30u &&
               dst[i * 4u + 2u] == 40u && dst[i * 4u + 3u] == 255u);
    }

    // Center pixel is placed at (pad_x, pad_y) while corners determine the border.
    const uint8_t src3[3 * 3 * 4] = {
        10, 10, 10, 0,   10, 10, 10, 0,   10, 10, 10, 0,
        10, 10, 10, 0,  200, 210, 220, 5, 10, 10, 10, 0,
        10, 10, 10, 0,   10, 10, 10, 0,   10, 10, 10, 0,
    };
    SbOcrCapturePlan p3 = { 3u, 3u, 5u, 5u, 1u, 1u };
    uint8_t dst3[5 * 5 * 4];
    sb_ocr_pad_bgra(src3, &p3, dst3);
    assert(dst3[0] == 10u && dst3[3] == 255u);
    const uint8_t *mid = dst3 + (2u * 5u + 2u) * 4u;
    assert(mid[0] == 200u && mid[1] == 210u && mid[2] == 220u && mid[3] == 255u);
}

static void test_http_exif_orientation_and_target(void) {
    // #1333: Oriented dimension planning accounts for 90/270-degree swaps before fitting max_w/max_h.
    uint32_t rw = 0u, rh = 0u, ow = 0u, oh = 0u;
    sb_http_oriented_dims(40u, 20u, 6u, 0u, 0u, &rw, &rh, &ow, &oh);
    assert(rw == 40u && rh == 20u && ow == 20u && oh == 40u);

    sb_http_oriented_dims(40u, 20u, 1u, 0u, 0u, &rw, &rh, &ow, &oh);
    assert(rw == 40u && rh == 20u && ow == 40u && oh == 20u);

    sb_http_oriented_dims(400u, 200u, 6u, 200u, 100u, &rw, &rh, &ow, &oh);
    assert(ow == 50u && oh == 100u && rw == 100u && rh == 50u);

    sb_http_oriented_dims(40u, 20u, 99u, 0u, 0u, &rw, &rh, &ow, &oh);
    assert(rw == 40u && rh == 20u && ow == 40u && oh == 20u);

    // 3x2 asymmetric grid where pixel (x, y) stores id = y * 3 + x in byte 0:
    //   [0, 1, 2]
    //   [3, 4, 5]
    uint8_t src[3 * 2 * 4];
    for (uint32_t i = 0u; i < 6u; i++) {
        src[i * 4u + 0u] = (uint8_t)i;
        src[i * 4u + 1u] = (uint8_t)(i + 10u);
        src[i * 4u + 2u] = (uint8_t)(i + 20u);
        src[i * 4u + 3u] = 255u;
    }
    assert(sb_http_apply_orientation_bgra(src, 3u, 2u, 1u, &ow, &oh) == NULL && ow == 3u && oh == 2u);
    assert(sb_http_apply_orientation_bgra(src, 3u, 2u, 0u, &ow, &oh) == NULL);
    assert(sb_http_apply_orientation_bgra(src, 3u, 2u, 9u, &ow, &oh) == NULL);

    static const struct {
        uint16_t orient;
        uint32_t w, h;
        uint8_t ids[6];
    } cases[] = {
        { 2u, 3u, 2u, { 2, 1, 0, 5, 4, 3 } }, // flip H
        { 3u, 3u, 2u, { 5, 4, 3, 2, 1, 0 } }, // rotate 180
        { 4u, 3u, 2u, { 3, 4, 5, 0, 1, 2 } }, // flip V
        { 5u, 2u, 3u, { 0, 3, 1, 4, 2, 5 } }, // transpose
        { 6u, 2u, 3u, { 3, 0, 4, 1, 5, 2 } }, // rotate 90 CW (left col {0,3} -> top row {3,0})
        { 7u, 2u, 3u, { 5, 2, 4, 1, 3, 0 } }, // transverse
        { 8u, 2u, 3u, { 2, 5, 1, 4, 0, 3 } }, // rotate 270 CW
    };
    for (size_t c = 0u; c < sizeof(cases) / sizeof(cases[0]); c++) {
        uint8_t *rot = sb_http_apply_orientation_bgra(src, 3u, 2u, cases[c].orient, &ow, &oh);
        assert(rot != NULL && ow == cases[c].w && oh == cases[c].h);
        for (size_t i = 0u; i < 6u; i++) {
            uint8_t id = cases[c].ids[i];
            assert(rot[i * 4u + 0u] == id && rot[i * 4u + 1u] == id + 10u &&
                   rot[i * 4u + 2u] == id + 20u && rot[i * 4u + 3u] == 255u);
        }
        free(rot);
    }

    // #1406: Strip RFC 3986 #fragment from WinHttpOpenRequest targets while keeping query and %23.
    static const struct {
        const wchar_t *path;
        const wchar_t *extra;
        const wchar_t *want;
    } targets[] = {
        { L"/3/library/json.html", L"#basic-usage", L"/3/library/json.html" },
        { L"/en-US/docs/Web/HTTP", L"#guides", L"/en-US/docs/Web/HTTP" },
        { L"/page", L"?a=1&b=2#sec", L"/page?a=1&b=2" },
        { L"/page", L"#sec?notquery", L"/page" },
        { L"/page", L"?a=1%232#sec", L"/page?a=1%232" },
        { L"/page", L"#", L"/page" },
        { L"", L"#top", L"/" },
        { L"", L"?q=1#top", L"/?q=1" },
        { L"", L"", L"/" },
        { L"/a#frag", L"?ignored", L"/a" },
        { NULL, NULL, L"/" },
    };
    for (size_t i = 0u; i < sizeof(targets) / sizeof(targets[0]); i++) {
        wchar_t *got = sb_http_build_request_target_w(targets[i].path, targets[i].extra);
        assert(got != NULL && wcscmp(got, targets[i].want) == 0);
        free(got);
    }

    // #1405: QuickLook ignores WM_DPICHANGED's suggested rect during programmatic placement.
    assert(sbp_should_apply_dpi_rect(false, true));
    assert(!sbp_should_apply_dpi_rect(true, true));
    assert(!sbp_should_apply_dpi_rect(false, false));
    assert(!sbp_should_apply_dpi_rect(true, false));
}

static void test_app_frame_cache_and_pid_match(void) {
    WmAppFrameCache cache = { 0 };
    // Ignore zero IDs and frames whose core_pid equals frame_pid.
    wm_app_frame_cache_put(&cache, 0u, 200u, 300u);
    wm_app_frame_cache_put(&cache, 10u, 0u, 300u);
    wm_app_frame_cache_put(&cache, 10u, 200u, 0u);
    wm_app_frame_cache_put(&cache, 10u, 200u, 200u);
    assert(wm_app_frame_cache_get(&cache, 10u, 200u) == 0u);

    // Store, recall, require matching frame_pid, update in place, and remove.
    wm_app_frame_cache_put(&cache, 10u, 200u, 300u);
    wm_app_frame_cache_put(&cache, 20u, 200u, 301u);
    assert(wm_app_frame_cache_get(&cache, 10u, 200u) == 300u);
    assert(wm_app_frame_cache_get(&cache, 20u, 200u) == 301u);
    assert(wm_app_frame_cache_get(&cache, 10u, 299u) == 0u);
    wm_app_frame_cache_put(&cache, 10u, 200u, 305u);
    assert(wm_app_frame_cache_get(&cache, 10u, 200u) == 305u);
    wm_app_frame_cache_remove(&cache, 10u);
    assert(wm_app_frame_cache_get(&cache, 10u, 200u) == 0u);

    // Ring eviction stays bounded at WM_APP_FRAME_CACHE_CAP.
    WmAppFrameCache ring = { 0 };
    for (uint32_t i = 0u; i < WM_APP_FRAME_CACHE_CAP + 4u; i++) {
        wm_app_frame_cache_put(&ring, 1000u + i, 200u, 5000u + i);
    }
    assert(wm_app_frame_cache_get(&ring, 1000u, 200u) == 0u);
    assert(wm_app_frame_cache_get(&ring, 1000u + WM_APP_FRAME_CACHE_CAP + 3u, 200u) ==
           5000u + WM_APP_FRAME_CACHE_CAP + 3u);

    // #1863: PID matching across Store-app minimize/restore transitions.
    // Open frame with attached CoreWindow (300) matches 300 or shared frame_pid 200 (restored).
    assert(wm_app_frame_matches_pid(300u, 200u, 300u, 0, 0u));
    assert(wm_app_frame_matches_pid(200u, 200u, 300u, 0, 0u));
    assert(!wm_app_frame_matches_pid(301u, 200u, 300u, 0, 301u));
    // Minimized frame with detached CoreWindow matches frame_pid (200) or remembered core (300),
    // never an unrelated Store app (301).
    assert(wm_app_frame_matches_pid(200u, 200u, 0u, 1, 300u));
    assert(wm_app_frame_matches_pid(300u, 200u, 0u, 1, 300u));
    assert(!wm_app_frame_matches_pid(301u, 200u, 0u, 1, 300u));
    assert(!wm_app_frame_matches_pid(300u, 200u, 0u, 1, 0u));
    // Non-minimized frame without a CoreWindow (ghost) never matches a remembered core PID.
    assert(!wm_app_frame_matches_pid(300u, 200u, 0u, 0, 300u));
    assert(!wm_app_frame_matches_pid(0u, 200u, 300u, 0, 300u));
    assert(!wm_app_frame_matches_pid(300u, 0u, 300u, 0, 300u));
}

static void test_foreground_resolution_and_matching(void) {
    const uint32_t self_pid = 900u;
    // Request-time foreign snapshot wins when the worker later sees NULL (mid-activation) or self.
    assert(wm_pick_foreground_hwnd(0x100u, 10u, 10u, 0u, 0u, 0x300u, self_pid) == 0x100u);
    assert(wm_pick_foreground_hwnd(0x100u, 10u, 10u, 0x999u, self_pid, 0x300u, self_pid) == 0x100u);
    // Destroyed, recycled, zero-PID, or self-owned snapshots fall through to live foreign fg.
    assert(wm_pick_foreground_hwnd(0x100u, 10u, 0u, 0x200u, 20u, 0x300u, self_pid) == 0x200u);
    assert(wm_pick_foreground_hwnd(0x100u, 10u, 11u, 0x200u, 20u, 0x300u, self_pid) == 0x200u);
    assert(wm_pick_foreground_hwnd(0x100u, 0u, 0u, 0x200u, 20u, 0x300u, self_pid) == 0x200u);
    assert(wm_pick_foreground_hwnd(0x999u, self_pid, self_pid, 0x200u, 20u, 0x300u, self_pid) == 0x200u);
    // Both snapshot and live NULL or self-owned fall back to the captured previous window.
    assert(wm_pick_foreground_hwnd(0u, 0u, 0u, 0u, 0u, 0x300u, self_pid) == 0x300u);
    assert(wm_pick_foreground_hwnd(0u, 0u, 0u, 0x999u, self_pid, 0x300u, self_pid) == 0x300u);
    assert(wm_pick_foreground_hwnd(0x999u, self_pid, self_pid, 0u, 0u, 0x300u, self_pid) == 0x300u);
    assert(wm_pick_foreground_hwnd(0u, 0u, 0u, 0u, 0u, 0u, self_pid) == 0u);

    // wm_resolve_target falls back to prev on NULL fg only while the panel is visible.
    assert(wm_should_use_previous_target(0u, 0u, 0x999u, 1, self_pid) == 1);
    assert(wm_should_use_previous_target(0u, 0u, 0x999u, 0, self_pid) == 0);
    assert(wm_should_use_previous_target(0u, 0u, 0u, 1, self_pid) == 0);
    assert(wm_should_use_previous_target(0x999u, self_pid, 0x999u, 0, self_pid) == 1);
    assert(wm_should_use_previous_target(0x998u, self_pid, 0x999u, 1, self_pid) == 1);
    assert(wm_should_use_previous_target(0x100u, 10u, 0x999u, 1, self_pid) == 0);

    // Row matching prefers GA_ROOT, then Alt+Tab owner-walk root, then GA_ROOTOWNER.
    const uint64_t rows[3] = { 0x10u, 0x20u, 0x30u };
    assert(wm_match_foreground_row(rows, 3u, 0x30u, 0x20u, 0x10u) == 2u);
    assert(wm_match_foreground_row(rows, 3u, 0x40u, 0x20u, 0x10u) == 1u);
    assert(wm_match_foreground_row(rows, 3u, 0x40u, 0x50u, 0x10u) == 0u);
    // Unlisted foreign window (e.g. desktop Progman or taskbar) leaves no row marked frontmost.
    assert(wm_match_foreground_row(rows, 3u, 0x40u, 0x40u, 0x40u) == 3u);
    assert(wm_match_foreground_row(rows, 3u, 0u, 0u, 0u) == 3u);
    assert(wm_match_foreground_row(rows, 0u, 0x10u, 0x10u, 0x10u) == 0u);
    assert(wm_match_foreground_row(NULL, 3u, 0x10u, 0x10u, 0x10u) == 3u);

    // Active non-minimized row is pinned ahead of other on-screen rows (e.g. WS_EX_TOPMOST);
    // minimized rows stay last even when flagged frontmost.
    assert(wm_win_encode_pass(1, 0) == 0);
    assert(wm_win_encode_pass(0, 0) == 1);
    assert(wm_win_encode_pass(0, 1) == 2);
    assert(wm_win_encode_pass(1, 1) == 2);
}

int main(void) {
    test_right_and_bottom_overflow();
    test_negative_origin_and_oversized();
    test_oversized_cross_monitor_anchor();
    test_action_target_resolution();
    test_resolve_app_frame_pid();
    test_app_frame_cache_and_pid_match();
    test_clip_maximized_frame();
    test_menu_items_uia_depth();
    test_ocr_empty_hstring();
    test_ocr_multiline_and_cjk();
    test_ocr_capture_plan_and_pad();
    test_http_exif_orientation_and_target();
    test_monitor_overlay_bounds();
    test_cross_dpi_move_and_reapply();
    test_foreground_resolution_and_matching();
    printf("windows_win_core_test: ok\n");
    return 0;
}
