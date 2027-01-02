// Pure geometry and target-resolution helpers for Windows window management (windows_win.c).
// No Win32 headers, so tests/windows_win_core_test.c can compile and run on any host.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../mac/switchblade_abi.h"

typedef struct {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
} WmWorkRect;

// Clamp one axis of a fixed-size window's origin so [pos, pos + size] stays inside [lo, hi].
// When the window is larger than the span, anchor to lo so the left/top edge (title bar) stays
// reachable.
static inline int32_t wm_clamp_fixed_axis(int32_t pos, int32_t size, int32_t lo, int32_t hi) {
    if (hi <= lo || size <= 0) return pos;
    int64_t max_pos = (int64_t)hi - (int64_t)size;
    if (max_pos < (int64_t)lo) return lo;
    if ((int64_t)pos < (int64_t)lo) return lo;
    if ((int64_t)pos > max_pos) return (int32_t)max_pos;
    return pos;
}

// Shift a fixed-size window's visible origin (x, y) into the target monitor's work area without
// changing its preserved (w, h).
static inline void wm_clamp_fixed_origin(int32_t *x, int32_t *y, int32_t w, int32_t h,
                                         int32_t work_left, int32_t work_top,
                                         int32_t work_right, int32_t work_bottom) {
    if (x) *x = wm_clamp_fixed_axis(*x, w, work_left, work_right);
    if (y) *y = wm_clamp_fixed_axis(*y, h, work_top, work_bottom);
}

static inline uint64_t wm_abs_diff_i32(int32_t a, int32_t b) {
    int64_t d = (int64_t)a - (int64_t)b;
    return (uint64_t)(d < 0 ? -d : d);
}

// Clamp a fixed-size window's visible origin (x, y) against whichever of two candidate work areas
// (the monitor nearest the top-left origin vs the monitor with the largest rectangle overlap)
// shifts the requested origin less, preferring the origin monitor on ties.
//
// When the window fits on both monitors, smaller shift matches larger overlap. When it is wider or
// taller than the destination monitor (so the planner anchors its title bar at the destination's
// top-left and lets the remainder spill onto a larger neighbor), the origin monitor requires zero
// or minimal shift while the largest-overlap neighbor would pull it back off the destination.
static inline void wm_clamp_fixed_origin_best(int32_t *x, int32_t *y, int32_t w, int32_t h,
                                              WmWorkRect origin_work, WmWorkRect rect_work) {
    if (!x || !y) return;
    int origin_ok = origin_work.right > origin_work.left && origin_work.bottom > origin_work.top;
    int rect_ok = rect_work.right > rect_work.left && rect_work.bottom > rect_work.top;
    if (!origin_ok && !rect_ok) return;
    if (!origin_ok) {
        wm_clamp_fixed_origin(x, y, w, h,
                              rect_work.left, rect_work.top, rect_work.right, rect_work.bottom);
        return;
    }
    if (!rect_ok) {
        wm_clamp_fixed_origin(x, y, w, h,
                              origin_work.left, origin_work.top, origin_work.right, origin_work.bottom);
        return;
    }
    int32_t orig_x = *x;
    int32_t orig_y = *y;
    int32_t ox = orig_x;
    int32_t oy = orig_y;
    int32_t rx = orig_x;
    int32_t ry = orig_y;
    wm_clamp_fixed_origin(&ox, &oy, w, h,
                          origin_work.left, origin_work.top, origin_work.right, origin_work.bottom);
    wm_clamp_fixed_origin(&rx, &ry, w, h,
                          rect_work.left, rect_work.top, rect_work.right, rect_work.bottom);
    uint64_t d_origin = wm_abs_diff_i32(ox, orig_x) + wm_abs_diff_i32(oy, orig_y);
    uint64_t d_rect = wm_abs_diff_i32(rx, orig_x) + wm_abs_diff_i32(ry, orig_y);
    if (d_origin <= d_rect) {
        *x = ox;
        *y = oy;
    } else {
        *x = rx;
        *y = ry;
    }
}

// Clip a maximized window's raw GetWindowRect (which overhangs its monitor by the invisible resize
// border on all four sides, e.g. 8 px at 100% DPI) to its monitor's work area so the reported
// visible frame never spills onto an adjacent monitor or under the taskbar. Returns `frame`
// unchanged when `work` is degenerate or does not overlap `frame`.
static inline WmWorkRect wm_clip_maximized_frame(WmWorkRect frame, WmWorkRect work) {
    if (work.right <= work.left || work.bottom <= work.top) return frame;
    WmWorkRect out = {
        frame.left > work.left ? frame.left : work.left,
        frame.top > work.top ? frame.top : work.top,
        frame.right < work.right ? frame.right : work.right,
        frame.bottom < work.bottom ? frame.bottom : work.bottom,
    };
    if (out.right <= out.left || out.bottom <= out.top) return frame;
    return out;
}

// Resolve the effective PID for an ApplicationFrameWindow (UWP/Store host frame).
// Windows detaches the hosted CoreWindow child while a Store app is minimized, so a minimized
// frame with no distinct CoreWindow child falls back to `frame_pid` (#1045); non-minimized frames
// without a distinct CoreWindow child are empty ghosts and return 0.
static inline uint32_t wm_resolve_app_frame_pid(uint32_t frame_pid, uint32_t core_pid,
                                                int is_iconic) {
    if (core_pid != 0u && core_pid != frame_pid) return core_pid;
    if (is_iconic && frame_pid != 0u) return frame_pid;
    return 0u;
}

// Bounded cache remembering the last distinct CoreWindow PID hosted by an ApplicationFrameWindow.
// Windows detaches the CoreWindow child while a Store app is minimized, so a row snapshotted while
// open keeps the app's CoreWindow PID after the frame becomes iconic (#1863).
#define WM_APP_FRAME_CACHE_CAP 64u

typedef struct {
    uint64_t wid;
    uint32_t frame_pid;
    uint32_t core_pid;
} WmAppFrameEntry;

typedef struct {
    WmAppFrameEntry entries[WM_APP_FRAME_CACHE_CAP];
    uint32_t next;
} WmAppFrameCache;

static inline void wm_app_frame_cache_put(WmAppFrameCache *c, uint64_t wid,
                                          uint32_t frame_pid, uint32_t core_pid) {
    if (!c || wid == 0u || frame_pid == 0u || core_pid == 0u || core_pid == frame_pid) return;
    for (uint32_t i = 0u; i < WM_APP_FRAME_CACHE_CAP; i++) {
        if (c->entries[i].wid == wid) {
            c->entries[i].frame_pid = frame_pid;
            c->entries[i].core_pid = core_pid;
            return;
        }
    }
    uint32_t slot = c->next % WM_APP_FRAME_CACHE_CAP;
    c->entries[slot] = (WmAppFrameEntry){ wid, frame_pid, core_pid };
    c->next = (slot + 1u) % WM_APP_FRAME_CACHE_CAP;
}

static inline uint32_t wm_app_frame_cache_get(const WmAppFrameCache *c, uint64_t wid,
                                              uint32_t frame_pid) {
    if (!c || wid == 0u || frame_pid == 0u) return 0u;
    for (uint32_t i = 0u; i < WM_APP_FRAME_CACHE_CAP; i++) {
        if (c->entries[i].wid == wid && c->entries[i].frame_pid == frame_pid) {
            return c->entries[i].core_pid;
        }
    }
    return 0u;
}

static inline void wm_app_frame_cache_remove(WmAppFrameCache *c, uint64_t wid) {
    if (!c || wid == 0u) return;
    for (uint32_t i = 0u; i < WM_APP_FRAME_CACHE_CAP; i++) {
        if (c->entries[i].wid == wid) {
            c->entries[i] = (WmAppFrameEntry){ 0u, 0u, 0u };
            return;
        }
    }
}

// True when a live ApplicationFrameWindow matches `expected_pid` across minimize/restore
// transitions: either its attached CoreWindow matches, it was snapshotted while minimized under
// `frame_pid` and later restored, or it is now minimized with its CoreWindow detached and its
// last observed CoreWindow PID matches `expected_pid` (#1863).
static inline int wm_app_frame_matches_pid(uint32_t expected_pid, uint32_t frame_pid,
                                           uint32_t core_pid, int is_iconic,
                                           uint32_t remembered_core_pid) {
    if (expected_pid == 0u || frame_pid == 0u) return 0;
    if (core_pid != 0u && core_pid != frame_pid) {
        return (expected_pid == core_pid || expected_pid == frame_pid) ? 1 : 0;
    }
    if (expected_pid == frame_pid) return 1;
    if (is_iconic && remembered_core_pid != 0u && expected_pid == remembered_core_pid) return 1;
    return 0;
}

// Only Focus may fall back to another visible window of the same process when the selected handle
// is stale. Close and Minimize must target the exact (wid, pid) window so a closed selection never
// redirects to a sibling window.
static inline int wm_action_allows_pid_fallback(uint64_t op) {
    return op == (uint64_t)SWITCHBLADE_WIN_OP_FOCUS ? 1 : 0;
}

// Resolve a Switch Window action's target handle from the liveness/owner of the requested `wid`
// and an optional same-process `fallback_wid`. Returns 0 when no valid target may be acted on.
static inline uint64_t wm_resolve_action_target(uint64_t op, uint64_t wid, uint32_t expected_pid,
                                                int wid_alive, uint32_t wid_pid,
                                                uint64_t fallback_wid) {
    if (expected_pid == 0u) return 0u;
    if (wid != 0u && wid_alive && wid_pid == expected_pid) return wid;
    if (wm_action_allows_pid_fallback(op)) return fallback_wid;
    return 0u;
}

// Compute a full-monitor overlay's panel-origin coordinates and logical size (pt) for
// blood_ui_set_panel_origin / ui_win_resolve_panel_origin: each monitor is anchored at its
// physical rcMonitor.left/top and only its extents are scaled by 1/scale.
static inline void wm_monitor_overlay_bounds(
    WmWorkRect mon, float scale,
    int32_t *origin_x, int32_t *origin_y,
    uint32_t *w_pt, uint32_t *h_pt
) {
    double sc = (scale > 0.0f && scale < 100.0f) ? (double)scale : 1.0;
    int64_t pw = (int64_t)mon.right - (int64_t)mon.left;
    int64_t ph = (int64_t)mon.bottom - (int64_t)mon.top;
    if (pw < 0) pw = 0;
    if (ph < 0) ph = 0;
    double dw = (double)pw / sc + 0.5;
    double dh = (double)ph / sc + 0.5;
    uint32_t w = dw >= (double)UINT32_MAX ? UINT32_MAX : (uint32_t)dw;
    uint32_t h = dh >= (double)UINT32_MAX ? UINT32_MAX : (uint32_t)dh;
    if (w < 16u) w = 16u;
    if (h < 16u) h = 16u;
    if (origin_x) *origin_x = mon.left;
    if (origin_y) *origin_y = mon.top;
    if (w_pt) *w_pt = w;
    if (h_pt) *h_pt = h;
}

#define WM_FRAME_INSET_MAX        64
#define WM_CROSS_DPI_TOLERANCE_PX 1

static inline int32_t wm_clamp_frame_inset(int32_t v) {
    if (v < 0) return 0;
    if (v > WM_FRAME_INSET_MAX) return WM_FRAME_INSET_MAX;
    return v;
}

static inline int32_t wm_sat_i32(int64_t v) {
    if (v < (int64_t)INT32_MIN) return INT32_MIN;
    if (v > (int64_t)INT32_MAX) return INT32_MAX;
    return (int32_t)v;
}

// Expand a visible frame by a (clamped) invisible DWM resize-border inset to obtain the outer
// GetWindowRect / SetWindowPos rectangle.
static inline WmWorkRect wm_expand_rect_by_inset(WmWorkRect vis, WmWorkRect inset) {
    WmWorkRect out = {
        wm_sat_i32((int64_t)vis.left - (int64_t)wm_clamp_frame_inset(inset.left)),
        wm_sat_i32((int64_t)vis.top - (int64_t)wm_clamp_frame_inset(inset.top)),
        wm_sat_i32((int64_t)vis.right + (int64_t)wm_clamp_frame_inset(inset.right)),
        wm_sat_i32((int64_t)vis.bottom + (int64_t)wm_clamp_frame_inset(inset.bottom)),
    };
    return out;
}

// True when both effective monitor scales are finite, positive, and differ by at least 0.1%.
static inline int wm_scales_differ(float src_scale, float dst_scale) {
    if (!(src_scale > 0.0f && src_scale < 100.0f) ||
        !(dst_scale > 0.0f && dst_scale < 100.0f)) {
        return 0;
    }
    double ratio = (double)dst_scale / (double)src_scale;
    return (ratio > 0.999 && ratio < 1.001) ? 0 : 1;
}

// True when placing a window crosses between two monitors with different DPI scaling and the
// window can safely run a synchronous first pass plus optional follow-up on a worker thread.
// Fixed-size windows (SWP_NOSIZE) and hung windows stay on the single async SetWindowPos path.
static inline int wm_is_cross_dpi_move(int different_monitor, float src_scale, float dst_scale,
                                       int resizable, int hung) {
    if (!different_monitor || !resizable || hung) return 0;
    return wm_scales_differ(src_scale, dst_scale);
}

// True when `actual` matches `target` within `tolerance_px` on every edge as well as width and
// height (so opposite 1 px inset errors that sum to a 2 px size drift are still caught).
static inline int wm_rect_within_tolerance(WmWorkRect target, WmWorkRect actual,
                                           int32_t tolerance_px) {
    uint64_t tol = tolerance_px > 0 ? (uint64_t)tolerance_px : 0u;
    if (wm_abs_diff_i32(actual.left, target.left) > tol ||
        wm_abs_diff_i32(actual.top, target.top) > tol ||
        wm_abs_diff_i32(actual.right, target.right) > tol ||
        wm_abs_diff_i32(actual.bottom, target.bottom) > tol) {
        return 0;
    }
    int64_t tw = (int64_t)target.right - (int64_t)target.left;
    int64_t th = (int64_t)target.bottom - (int64_t)target.top;
    int64_t aw = (int64_t)actual.right - (int64_t)actual.left;
    int64_t ah = (int64_t)actual.bottom - (int64_t)actual.top;
    int64_t dw = aw - tw;
    int64_t dh = ah - th;
    uint64_t udw = (uint64_t)(dw < 0 ? -dw : dw);
    uint64_t udh = (uint64_t)(dh < 0 ? -dh : dh);
    return (udw <= tol && udh <= tol) ? 1 : 0;
}

// Decide whether a resizable window needs one follow-up SetWindowPos after a cross-DPI move (for
// example, when the target handled WM_DPICHANGED by rescaling to Windows' suggested rectangle or
// its invisible DWM resize border changed at the destination DPI). Returns 1 and writes the outer
// rectangle expanded by the freshly measured `actual_inset` to `out_outer` when a second pass is
// needed; returns 0 otherwise so callers never loop or issue redundant moves.
static inline int wm_plan_cross_dpi_reapply(
    int cross_dpi, int resizable, int hung,
    WmWorkRect target_vis, WmWorkRect actual_vis, WmWorkRect actual_inset,
    int32_t tolerance_px, WmWorkRect *out_outer
) {
    if (!cross_dpi || !resizable || hung) return 0;
    if (target_vis.right <= target_vis.left || target_vis.bottom <= target_vis.top) return 0;
    if (actual_vis.right <= actual_vis.left || actual_vis.bottom <= actual_vis.top) return 0;
    if (wm_rect_within_tolerance(target_vis, actual_vis, tolerance_px)) return 0;
    if (out_outer) *out_outer = wm_expand_rect_by_inset(target_vis, actual_inset);
    return 1;
}

// Pick the foreground window handle for a window-switcher scan. Prefers the request-time snapshot
// (taken on the UI thread before the panel activates) when it is still alive with its captured
// foreign PID, then a live foreign foreground window, and finally the previously captured summon
// target when both are NULL (mid-activation) or belong to this process.
static inline uint64_t wm_pick_foreground_hwnd(
    uint64_t snap_hwnd, uint32_t snap_pid, uint32_t snap_live_pid,
    uint64_t live_hwnd, uint32_t live_pid,
    uint64_t prev_hwnd, uint32_t self_pid
) {
    if (snap_hwnd != 0u && snap_pid != 0u && snap_live_pid == snap_pid &&
        snap_pid != self_pid) {
        return snap_hwnd;
    }
    if (live_hwnd != 0u && live_pid != 0u && live_pid != self_pid) {
        return live_hwnd;
    }
    return prev_hwnd;
}

// True when wm_resolve_target should fall back to the captured summon target instead of using
// `fg_hwnd` directly: either `fg_hwnd` belongs to this process/panel, or `fg_hwnd` is NULL while
// the panel is visible (for example, mid-activation after ShowWindow). When the panel is hidden, a
// NULL foreground does not resurrect a stale target from an earlier summon.
static inline int wm_should_use_previous_target(
    uint64_t fg_hwnd, uint32_t fg_pid,
    uint64_t panel_hwnd, int panel_visible,
    uint32_t self_pid
) {
    if (fg_hwnd == 0u) return (panel_hwnd != 0u && panel_visible) ? 1 : 0;
    if (panel_hwnd != 0u && fg_hwnd == panel_hwnd) return 1;
    if (self_pid != 0u && fg_pid == self_pid) return 1;
    return 0;
}

// Pick the single enumerated row index matching the foreground window, or `n` when none matches.
// Prefers the exact GA_ROOT handle (so a listed modal dialog or WS_EX_APPWINDOW owned window wins
// over its owner), then its Alt+Tab owner-walk root (nested popups or hidden-owner apps with a
// focused tool palette), then GA_ROOTOWNER (an owner whose focused popup was skipped for being
// untitled or undersized).
static inline size_t wm_match_foreground_row(
    const uint64_t *row_wids, size_t n,
    uint64_t fg_root, uint64_t fg_alt_tab, uint64_t fg_owner
) {
    if (!row_wids || n == 0u) return n;
    const uint64_t candidates[3] = { fg_root, fg_alt_tab, fg_owner };
    for (size_t c = 0u; c < 3u; c++) {
        uint64_t want = candidates[c];
        if (want == 0u) continue;
        for (size_t i = 0u; i < n; i++) {
            if (row_wids[i] == want) return i;
        }
    }
    return n;
}

// Encoding bucket for a WINS_V1 row: 0 = active non-minimized window (pinned to row 0 even when an
// unrelated WS_EX_TOPMOST window sits above it in EnumWindows z-order), 1 = other non-minimized
// windows in z-order, 2 = minimized windows in z-order.
static inline int wm_win_encode_pass(int is_frontmost, int is_minimized) {
    if (is_minimized) return 2;
    if (is_frontmost) return 0;
    return 1;
}
