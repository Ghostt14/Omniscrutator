// xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//   -Ilibs/switchblade_host/mac -framework ApplicationServices -framework CoreGraphics \
//   tests/windows_mac_center_test.m -o /tmp/test-windows-mac-center && /tmp/test-windows-mac-center
//
// Synthetic-AX unit tests for macOS dialog-aware target selection across all command modes,
// set-frame/fullscreen target resolution, and position-only writes when size is unchanged.
// Never issues real Accessibility IPC or moves a window.
#include "window_target_mac.h"
#include "window_frame_write.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t    wid;
    const char *role;
    const char *subrole;
    const char *parent_role;
    bool        minimized;
    bool        fullscreen;
    bool        pos_settable;
    bool        size_settable;
    bool        fs_settable;
    CGRect      frame;
    int         pos_writes;
    int         size_writes;
    int         fs_writes;
    int         retains;
} FakeAxWin;

typedef struct {
    FakeAxWin *focused;
    FakeAxWin *main_win;
    FakeAxWin *windows[8];
    size_t     window_count;
    bool       has_get_wid;
    int        focused_queries;
    int        main_queries;
    int        windows_queries;
    int        detail_reads;
} FakeAxApp;

static const void *fake_retain(FakeAxWin *w) {
    if (!w) return NULL;
    w->retains++;
    return w;
}

static const void *fake_copy_focused(void *ctx) {
    FakeAxApp *app = (FakeAxApp *)ctx;
    app->focused_queries++;
    return fake_retain(app->focused);
}

static const void *fake_copy_main(void *ctx) {
    FakeAxApp *app = (FakeAxApp *)ctx;
    app->main_queries++;
    return fake_retain(app->main_win);
}

static const void *fake_copy_first_std(void *ctx) {
    FakeAxApp *app = (FakeAxApp *)ctx;
    app->windows_queries++;
    for (size_t i = 0u; i < app->window_count; i++) {
        FakeAxWin *w = app->windows[i];
        if (w && sb_win_role_is_standard(w->role, w->subrole)) {
            return fake_retain(w);
        }
    }
    return NULL;
}

static bool fake_read_attrs(void *ctx, const void *el, bool need_dialog_details,
                            SbWinTargetAttrs *out) {
    FakeAxApp *app = (FakeAxApp *)ctx;
    const FakeAxWin *w = (const FakeAxWin *)el;
    if (!w || !out) return false;
    *out = (SbWinTargetAttrs){
        .role = w->role,
        .subrole = w->subrole,
    };
    if (need_dialog_details && sb_win_role_is_dialog(w->role, w->subrole)) {
        app->detail_reads++;
        out->parent_role = w->parent_role;
        out->minimized = w->minimized;
        out->fullscreen = w->fullscreen;
        out->pos_settable = w->pos_settable;
        out->size_settable = w->size_settable;
        out->fs_settable = w->fs_settable;
    }
    return true;
}

static bool fake_get_wid(void *ctx, const void *el, uint32_t *out_wid) {
    const FakeAxApp *app = (const FakeAxApp *)ctx;
    const FakeAxWin *w = (const FakeAxWin *)el;
    if (!app->has_get_wid || !w || !out_wid || w->wid == 0u) return false;
    *out_wid = w->wid;
    return true;
}

static void fake_release(void *ctx, const void *el) {
    (void)ctx;
    if (!el) return;
    FakeAxWin *w = (FakeAxWin *)(uintptr_t)el;
    assert(w->retains > 0);
    w->retains--;
}

static const void *fake_find_by_wid(void *ctx, uint32_t wid32, bool exact) {
    FakeAxApp *app = (FakeAxApp *)ctx;
    FakeAxWin *first_std = NULL;
    for (size_t i = 0u; i < app->window_count; i++) {
        FakeAxWin *w = app->windows[i];
        if (!w) continue;
        if (!exact && !first_std && sb_win_role_is_standard(w->role, w->subrole)) {
            first_std = w;
        }
        if (app->has_get_wid && wid32 > 0u && wid32 < 0x80000000u && w->wid == wid32) {
            return fake_retain(w);
        }
    }
    return exact ? NULL : fake_retain(first_std);
}

static SbWinTargetIo make_target_io(FakeAxApp *app) {
    return (SbWinTargetIo){
        .ctx = app,
        .copy_focused = fake_copy_focused,
        .copy_main = fake_copy_main,
        .copy_first_standard = fake_copy_first_std,
        .read_attrs = fake_read_attrs,
        .get_wid = fake_get_wid,
        .release = fake_release,
    };
}

static bool fake_frame_read(void *ctx, CGPoint *out_pt, CGSize *out_sz) {
    const FakeAxWin *w = (const FakeAxWin *)ctx;
    *out_pt = w->frame.origin;
    *out_sz = w->frame.size;
    return true;
}

static bool fake_frame_set_pos(void *ctx, CGPoint pt) {
    FakeAxWin *w = (FakeAxWin *)ctx;
    w->pos_writes++;
    if (!w->pos_settable) return false;
    w->frame.origin = pt;
    return true;
}

static bool fake_frame_set_size(void *ctx, CGSize sz) {
    FakeAxWin *w = (FakeAxWin *)ctx;
    w->size_writes++;
    if (!w->size_settable) return false;
    w->frame.size = sz;
    return true;
}

static CGRect center_on(CGRect vis, CGSize sz) {
    return CGRectMake(round(vis.origin.x + (vis.size.width - sz.width) * 0.5),
                      round(vis.origin.y + (vis.size.height - sz.height) * 0.5),
                      sz.width, sz.height);
}

// Runs the select -> resolve -> apply pipeline for Center on a synthetic app and display.
static bool run_fake_center(FakeAxApp *app, CGRect disp, CGRect vis, FakeAxWin **out_moved) {
    if (out_moved) *out_moved = NULL;
    SbWinTargetIo tio = make_target_io(app);
    uint32_t wid = 0u;
    const void *sel = sb_win_select_target(&tio, SB_WIN_TARGET_MOVE, &wid);
    if (!sel) return false;
    CGRect cur = ((const FakeAxWin *)sel)->frame;
    fake_release(app, sel);

    CGRect dst = center_on(vis, cur.size);
    const void *target = sb_win_resolve_set_target(
        &tio, wid, app->has_get_wid, SB_WIN_TARGET_MOVE, fake_find_by_wid);
    if (!target) return false;
    FakeAxWin *w = (FakeAxWin *)(uintptr_t)target;
    SbWinFrameIo fio = {
        .ctx = w, .read_frame = fake_frame_read,
        .set_pos = fake_frame_set_pos, .set_size = fake_frame_set_size,
    };
    bool ok = sb_win_apply_frame_mode(&fio, dst, &disp, 1u, false);
    fake_release(app, target);
    if (out_moved) *out_moved = w;
    return ok;
}

static FakeAxWin make_std_win(uint32_t wid, CGRect frame, bool resizable) {
    return (FakeAxWin){
        .wid = wid,
        .role = "AXWindow",
        .subrole = "AXStandardWindow",
        .parent_role = "AXApplication",
        .pos_settable = true,
        .size_settable = resizable,
        .frame = frame,
    };
}

static FakeAxWin make_dialog(uint32_t wid, CGRect frame, bool movable, bool resizable) {
    return (FakeAxWin){
        .wid = wid,
        .role = "AXWindow",
        .subrole = "AXDialog",
        .parent_role = "AXApplication",
        .pos_settable = movable,
        .size_settable = resizable,
        .frame = frame,
    };
}

static void test_center_fixed_and_resizable_dialog_with_main(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect vis = CGRectMake(0, 25, 1440, 805);
    CGRect main_start = CGRectMake(60, 80, 900, 600);
    CGRect dlg_start = CGRectMake(120, 140, 320, 240);
    CGRect dlg_expected = center_on(vis, dlg_start.size);

    for (int resizable = 0; resizable < 2; resizable++) {
        FakeAxWin main_w = make_std_win(101u, main_start, true);
        FakeAxWin dlg = make_dialog(202u, dlg_start, true, resizable != 0);
        FakeAxApp app = {
            .focused = &dlg,
            .main_win = &main_w,
            .windows = { &main_w, &dlg },
            .window_count = 2u,
            .has_get_wid = true,
        };
        FakeAxWin *moved = NULL;
        assert(run_fake_center(&app, disp, vis, &moved));
        assert(moved == &dlg);
        assert(CGRectEqualToRect(dlg.frame, dlg_expected));
        assert(dlg.pos_writes == 1);
        assert(dlg.size_writes == 0);
        assert(CGRectEqualToRect(main_w.frame, main_start));
        assert(main_w.pos_writes == 0 && main_w.size_writes == 0);
        assert(app.main_queries == 0 && app.windows_queries == 0);
        assert(dlg.retains == 0 && main_w.retains == 0);
    }
}

static void test_center_dialog_without_main_and_variants(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect vis = CGRectMake(0, 25, 1440, 805);

    // No main window, with a standard sibling.
    FakeAxWin sib = make_std_win(105u, CGRectMake(40, 60, 800, 500), true);
    FakeAxWin dlg1 = make_dialog(205u, CGRectMake(50, 90, 300, 200), true, false);
    FakeAxApp with_sib = {
        .focused = &dlg1,
        .main_win = NULL,
        .windows = { &sib, &dlg1 },
        .window_count = 2u,
        .has_get_wid = true,
    };
    FakeAxWin *moved = NULL;
    assert(run_fake_center(&with_sib, disp, vis, &moved));
    assert(moved == &dlg1 && dlg1.pos_writes == 1 && dlg1.size_writes == 0);
    assert(sib.pos_writes == 0 && sib.size_writes == 0);
    assert(with_sib.windows_queries == 0);
    assert(dlg1.retains == 0 && sib.retains == 0);

    // No main window, no standard siblings, nil parent, and AXSystemDialog subrole.
    FakeAxWin dlg2 = make_dialog(206u, CGRectMake(50, 90, 300, 200), true, false);
    dlg2.parent_role = NULL;
    FakeAxApp alone = {
        .focused = &dlg2,
        .windows = { &dlg2 },
        .window_count = 1u,
        .has_get_wid = true,
    };
    assert(run_fake_center(&alone, disp, vis, &moved));
    assert(moved == &dlg2 && dlg2.pos_writes == 1 && dlg2.size_writes == 0);
    assert(dlg2.retains == 0);

    FakeAxWin sys_dlg = make_dialog(207u, CGRectMake(50, 90, 340, 220), true, false);
    sys_dlg.subrole = "AXSystemDialog";
    FakeAxApp sys_app = {
        .focused = &sys_dlg,
        .main_win = &sib,
        .windows = { &sib, &sys_dlg },
        .window_count = 2u,
        .has_get_wid = true,
    };
    assert(run_fake_center(&sys_app, disp, vis, &moved));
    assert(moved == &sys_dlg && sys_dlg.pos_writes == 1 && sys_dlg.size_writes == 0);
    assert(sib.pos_writes == 0 && sys_dlg.retains == 0 && sib.retains == 0);
}

static void assert_center_blocks(FakeAxWin focused) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect vis = CGRectMake(0, 25, 1440, 805);
    CGRect main_start = CGRectMake(80, 100, 900, 600);
    FakeAxWin main_w = make_std_win(101u, main_start, true);
    FakeAxApp app = {
        .focused = &focused,
        .main_win = &main_w,
        .windows = { &main_w, &focused },
        .window_count = 2u,
        .has_get_wid = true,
    };
    FakeAxWin *moved = NULL;
    assert(!run_fake_center(&app, disp, vis, &moved));
    assert(moved == NULL);
    assert(app.main_queries == 0 && app.windows_queries == 0);
    assert(CGRectEqualToRect(main_w.frame, main_start));
    assert(main_w.pos_writes == 0 && main_w.size_writes == 0);
    assert(focused.pos_writes == 0 && focused.size_writes == 0);
    assert(focused.retains == 0 && main_w.retains == 0);
}

static void test_center_blocks_immovable_and_attached_panels(void) {
    CGRect f = CGRectMake(120, 140, 320, 240);

    // Immovable AXDialog (AXPosition not settable).
    assert_center_blocks(make_dialog(202u, f, false, false));

    // Attached AXDialog whose AXParent is an AXWindow.
    FakeAxWin attached_dlg = make_dialog(203u, f, true, false);
    attached_dlg.parent_role = "AXWindow";
    assert_center_blocks(attached_dlg);

    // Attached AXSheet and AXDrawer (both as AXWindow subrole and as direct role).
    FakeAxWin sheet_sub = make_dialog(204u, f, true, false);
    sheet_sub.subrole = "AXSheet";
    assert_center_blocks(sheet_sub);

    FakeAxWin sheet_role = make_dialog(205u, f, true, false);
    sheet_role.role = "AXSheet";
    sheet_role.subrole = "";
    assert_center_blocks(sheet_role);

    FakeAxWin drawer_sub = make_dialog(206u, f, true, false);
    drawer_sub.subrole = "AXDrawer";
    assert_center_blocks(drawer_sub);

    FakeAxWin drawer_role = make_dialog(207u, f, true, false);
    drawer_role.role = "AXDrawer";
    drawer_role.subrole = "";
    assert_center_blocks(drawer_role);

    // Minimized and fullscreen AXDialog must not move or fall through to the main window.
    FakeAxWin min_dlg = make_dialog(208u, f, true, false);
    min_dlg.minimized = true;
    assert_center_blocks(min_dlg);

    FakeAxWin fs_dlg = make_dialog(209u, f, true, false);
    fs_dlg.fullscreen = true;
    assert_center_blocks(fs_dlg);
}

static void test_center_fixed_size_standard_window(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect vis = CGRectMake(0, 25, 1440, 805);
    FakeAxWin fixed_std = make_std_win(110u, CGRectMake(90, 110, 480, 360), false);
    FakeAxApp app = {
        .focused = &fixed_std,
        .main_win = &fixed_std,
        .windows = { &fixed_std },
        .window_count = 1u,
        .has_get_wid = true,
    };
    FakeAxWin *moved = NULL;
    assert(run_fake_center(&app, disp, vis, &moved));
    assert(moved == &fixed_std);
    assert(CGRectEqualToRect(fixed_std.frame, center_on(vis, CGSizeMake(480, 360))));
    assert(fixed_std.pos_writes == 1 && fixed_std.size_writes == 0);
    // Standard windows skip extra dialog-only AX reads.
    assert(app.detail_reads == 0);
    assert(fixed_std.retains == 0);
}

static void test_standard_mode_keeps_strict_rule(void) {
    FakeAxWin main_w = make_std_win(101u, CGRectMake(60, 80, 900, 600), true);
    FakeAxWin sib = make_std_win(102u, CGRectMake(70, 90, 800, 500), true);
    FakeAxWin dlg = make_dialog(202u, CGRectMake(120, 140, 320, 240), true, false);

    // With main window: saved-layout / pairing mode keeps selecting main_w.
    FakeAxApp app = {
        .focused = &dlg,
        .main_win = &main_w,
        .windows = { &sib, &main_w, &dlg },
        .window_count = 3u,
        .has_get_wid = true,
    };
    SbWinTargetIo io = make_target_io(&app);
    uint32_t wid = 0u;
    const void *sel = sb_win_select_target(&io, SB_WIN_TARGET_STANDARD, &wid);
    assert(sel == &main_w && wid == 101u && app.detail_reads == 0);
    fake_release(&app, sel);

    // Without main window: falls through to first standard sibling.
    app.main_win = NULL;
    sel = sb_win_select_target(&io, SB_WIN_TARGET_STANDARD, &wid);
    assert(sel == &sib && wid == 102u);
    fake_release(&app, sel);

    // Without main or standard siblings: returns NULL.
    app.windows[0] = &dlg;
    app.window_count = 1u;
    sel = sb_win_select_target(&io, SB_WIN_TARGET_STANDARD, &wid);
    assert(sel == NULL && wid == 0u);

    // Non-window focused element (e.g. Finder Desktop AXScrollArea) still skips in Center mode.
    FakeAxWin desktop = { .wid = 0u, .role = "AXScrollArea", .subrole = "" };
    app.focused = &desktop;
    app.main_win = &main_w;
    sel = sb_win_select_target(&io, SB_WIN_TARGET_MOVE, &wid);
    assert(sel == &main_w && wid == 101u);
    fake_release(&app, sel);

    assert(main_w.retains == 0 && sib.retains == 0 && dlg.retains == 0 && desktop.retains == 0);
}

static void test_resolve_set_target_race_and_no_wid(void) {
    FakeAxWin main_w = make_std_win(101u, CGRectMake(60, 80, 900, 600), true);
    FakeAxWin dlg = make_dialog(202u, CGRectMake(120, 140, 320, 240), true, false);

    // Dialog dismissed between metrics_read and set_frame: Center must not move main_w.
    FakeAxApp closed = {
        .focused = &main_w,
        .main_win = &main_w,
        .windows = { &main_w },
        .window_count = 1u,
        .has_get_wid = true,
    };
    SbWinTargetIo cio = make_target_io(&closed);
    assert(sb_win_resolve_set_target(&cio, 202u, true, SB_WIN_TARGET_MOVE, fake_find_by_wid) == NULL);

    // Standard mode (saved layouts / pairing) preserves its existing fallback to first standard window.
    const void *std_res = sb_win_resolve_set_target(&cio, 202u, true, SB_WIN_TARGET_STANDARD, fake_find_by_wid);
    assert(std_res == &main_w);
    fake_release(&closed, std_res);

    // When _AXUIElementGetWindow is unavailable (wid == 0), each command mode enforces its own
    // dialog/block rule instead of falling back to main_w.
    FakeAxApp no_wid = {
        .focused = &dlg,
        .main_win = &main_w,
        .windows = { &main_w, &dlg },
        .window_count = 2u,
        .has_get_wid = false,
    };
    SbWinTargetIo nio = make_target_io(&no_wid);
    const void *dlg_res = sb_win_resolve_set_target(&nio, 0u, false, SB_WIN_TARGET_MOVE, fake_find_by_wid);
    assert(dlg_res == &dlg);
    fake_release(&no_wid, dlg_res);
    assert(sb_win_resolve_set_target(&nio, 0u, false, SB_WIN_TARGET_RESIZE, fake_find_by_wid) == NULL);
    assert(sb_win_resolve_set_target(&nio, 0u, false, SB_WIN_TARGET_FULLSCREEN, fake_find_by_wid) == NULL);

    dlg.size_settable = true;
    dlg_res = sb_win_resolve_set_target(&nio, 0u, false, SB_WIN_TARGET_RESIZE, fake_find_by_wid);
    assert(dlg_res == &dlg);
    fake_release(&no_wid, dlg_res);

    dlg.fs_settable = true;
    dlg_res = sb_win_resolve_set_target(&nio, 0u, false, SB_WIN_TARGET_FULLSCREEN, fake_find_by_wid);
    assert(dlg_res == &dlg);
    fake_release(&no_wid, dlg_res);

    dlg.pos_settable = false;
    assert(sb_win_resolve_set_target(&nio, 0u, false, SB_WIN_TARGET_MOVE, fake_find_by_wid) == NULL);
    assert(sb_win_resolve_set_target(&nio, 0u, false, SB_WIN_TARGET_RESIZE, fake_find_by_wid) == NULL);

    assert(main_w.retains == 0 && dlg.retains == 0);
}

static bool run_fake_frame_op(FakeAxApp *app, SbWinTargetMode mode, uint32_t wid,
                              CGRect dst, const CGRect *disps, size_t disp_count,
                              FakeAxWin **out_hit) {
    if (out_hit) *out_hit = NULL;
    SbWinTargetIo tio = make_target_io(app);
    const void *target = sb_win_resolve_set_target(
        &tio, wid, app->has_get_wid, mode, fake_find_by_wid);
    if (!target) return false;
    FakeAxWin *w = (FakeAxWin *)(uintptr_t)target;
    SbWinFrameIo fio = {
        .ctx = w, .read_frame = fake_frame_read,
        .set_pos = fake_frame_set_pos, .set_size = fake_frame_set_size,
    };
    bool ok = sb_win_apply_frame_mode(&fio, dst, disps, disp_count, false);
    fake_release(app, target);
    if (out_hit) *out_hit = w;
    return ok;
}

static bool run_fake_fullscreen_op(FakeAxApp *app, uint32_t wid, bool enter, FakeAxWin **out_hit) {
    if (out_hit) *out_hit = NULL;
    SbWinTargetIo tio = make_target_io(app);
    SbWinTargetMode mode = sb_win_target_mode_for_op(enter ? 2uLL : 1uLL);
    const void *target = sb_win_resolve_set_target(
        &tio, wid, app->has_get_wid, mode, fake_find_by_wid);
    if (!target) return false;
    FakeAxWin *w = (FakeAxWin *)(uintptr_t)target;
    w->fs_writes++;
    w->fullscreen = enter;
    fake_release(app, target);
    if (out_hit) *out_hit = w;
    return true;
}

static void test_scan_and_op_mode_mapping(void) {
    assert(sb_win_target_mode_for_scan(0u) == SB_WIN_TARGET_STANDARD);
    assert(sb_win_target_mode_for_scan(1u) == SB_WIN_TARGET_STANDARD); // pairs
    assert(sb_win_target_mode_for_scan(2u) == SB_WIN_TARGET_STANDARD); // saved layouts
    assert(sb_win_target_mode_for_scan(SB_WM_REQ_MOVE_TARGET) == SB_WIN_TARGET_MOVE);
    assert(sb_win_target_mode_for_scan(SB_WM_REQ_RESIZE_TARGET) == SB_WIN_TARGET_RESIZE);
    assert(sb_win_target_mode_for_scan(SB_WM_REQ_FS_TARGET) == SB_WIN_TARGET_FULLSCREEN);

    assert(sb_win_target_mode_for_op(0uLL) == SB_WIN_TARGET_RESIZE);
    assert(sb_win_target_mode_for_op(1uLL) == SB_WIN_TARGET_FULLSCREEN);
    assert(sb_win_target_mode_for_op(2uLL) == SB_WIN_TARGET_FULLSCREEN);
    assert(sb_win_target_mode_for_op(3uLL) == SB_WIN_TARGET_FULLSCREEN);
    assert(sb_win_target_mode_for_op(4uLL) == SB_WIN_TARGET_STANDARD);
    assert(sb_win_target_mode_for_op(5uLL) == SB_WIN_TARGET_MOVE);
}

static void test_all_modes_dialog_matrix(void) {
    const char *subroles[2] = { "AXDialog", "AXSystemDialog" };
    // 16 cases: 2 subroles x 4 states (fixed, resizable, immovable, attached) x main present/absent.
    int move_dlg = 0, move_none = 0, res_dlg = 0, res_none = 0;
    int fs_dlg = 0, fs_none = 0, std_main = 0, std_sib = 0;

    for (int sr = 0; sr < 2; sr++) {
        for (int state = 0; state < 4; state++) {
            for (int has_main = 0; has_main < 2; has_main++) {
                FakeAxWin main_w = make_std_win(101u, CGRectMake(60, 80, 900, 600), true);
                FakeAxWin sib = make_std_win(102u, CGRectMake(70, 90, 800, 500), true);
                FakeAxWin dlg = make_dialog(202u, CGRectMake(120, 140, 320, 240),
                                            state != 2, state == 1);
                dlg.subrole = subroles[sr];
                if (state == 3) dlg.parent_role = "AXWindow";
                FakeAxApp app = {
                    .focused = &dlg, .main_win = has_main ? &main_w : NULL,
                    .windows = { &sib, &main_w, &dlg }, .window_count = 3u, .has_get_wid = true,
                };
                SbWinTargetIo io = make_target_io(&app);
                uint32_t wid = 0u;

                const void *sm = sb_win_select_target(&io, SB_WIN_TARGET_MOVE, &wid);
                assert(sm != &main_w && sm != &sib);
                if (sm == &dlg) { move_dlg++; assert(wid == 202u); fake_release(&app, sm); }
                else { move_none++; assert(sm == NULL && wid == 0u); }

                const void *sr_sel = sb_win_select_target(&io, SB_WIN_TARGET_RESIZE, &wid);
                assert(sr_sel != &main_w && sr_sel != &sib);
                if (sr_sel == &dlg) { res_dlg++; assert(wid == 202u); fake_release(&app, sr_sel); }
                else { res_none++; assert(sr_sel == NULL && wid == 0u); }

                const void *sf = sb_win_select_target(&io, SB_WIN_TARGET_FULLSCREEN, &wid);
                assert(sf != &main_w && sf != &sib);
                if (sf == &dlg) { fs_dlg++; fake_release(&app, sf); }
                else { fs_none++; assert(sf == NULL && wid == 0u); }

                assert(app.main_queries == 0 && app.windows_queries == 0);

                // Saved-layout / pairing mode stays standard-window-only.
                const void *ss = sb_win_select_target(&io, SB_WIN_TARGET_STANDARD, &wid);
                if (ss == &main_w) std_main++;
                else if (ss == &sib) std_sib++;
                else assert(false);
                fake_release(&app, ss);

                assert(main_w.retains == 0 && sib.retains == 0 && dlg.retains == 0);
            }
        }
    }
    assert(move_dlg == 8 && move_none == 8);
    assert(res_dlg == 4 && res_none == 12);
    assert(fs_dlg == 0 && fs_none == 16);
    assert(std_main == 8 && std_sib == 8);

    // Sheets, drawers, and minimized dialogs block across all three command modes.
    const SbWinTargetMode cmd_modes[3] = { SB_WIN_TARGET_MOVE, SB_WIN_TARGET_RESIZE, SB_WIN_TARGET_FULLSCREEN };
    FakeAxWin panels[5] = {
        make_dialog(301u, CGRectMake(10, 20, 300, 200), true, true),
        make_dialog(302u, CGRectMake(10, 20, 300, 200), true, true),
        make_dialog(303u, CGRectMake(10, 20, 300, 200), true, true),
        make_dialog(304u, CGRectMake(10, 20, 300, 200), true, true),
        make_dialog(305u, CGRectMake(10, 20, 300, 200), true, true),
    };
    panels[0].subrole = "AXSheet";
    panels[1].role = "AXSheet"; panels[1].subrole = "";
    panels[2].subrole = "AXDrawer";
    panels[3].role = "AXDrawer"; panels[3].subrole = "";
    panels[4].minimized = true; panels[4].fs_settable = true;
    for (int p = 0; p < 5; p++) {
        panels[p].fs_settable = true;
        FakeAxWin main_w = make_std_win(101u, CGRectMake(60, 80, 900, 600), true);
        FakeAxApp app = {
            .focused = &panels[p], .main_win = &main_w,
            .windows = { &main_w, &panels[p] }, .window_count = 2u, .has_get_wid = true,
        };
        SbWinTargetIo io = make_target_io(&app);
        for (int m = 0; m < 3; m++) {
            uint32_t wid = 99u;
            assert(sb_win_select_target(&io, cmd_modes[m], &wid) == NULL && wid == 0u);
        }
        assert(app.main_queries == 0 && app.windows_queries == 0);
        assert(panels[p].retains == 0 && main_w.retains == 0);
    }

    // AXFloatingWindow preserves existing skip-to-main behavior in every command mode.
    FakeAxWin main_w = make_std_win(101u, CGRectMake(60, 80, 900, 600), true);
    FakeAxWin floating = make_dialog(306u, CGRectMake(10, 20, 200, 150), true, true);
    floating.subrole = "AXFloatingWindow";
    FakeAxApp fapp = {
        .focused = &floating, .main_win = &main_w,
        .windows = { &main_w, &floating }, .window_count = 2u, .has_get_wid = true,
    };
    SbWinTargetIo fio = make_target_io(&fapp);
    for (int m = 0; m < 3; m++) {
        uint32_t wid = 0u;
        const void *sel = sb_win_select_target(&fio, cmd_modes[m], &wid);
        assert(sel == &main_w && wid == 101u);
        fake_release(&fapp, sel);
    }
    assert(main_w.retains == 0 && floating.retains == 0);
}

static void test_move_resize_and_fullscreen_writes(void) {
    CGRect disps[2] = { CGRectMake(0, 0, 1440, 900), CGRectMake(1440, 0, 1920, 1080) };
    CGRect main_start = CGRectMake(60, 80, 900, 600);
    FakeAxWin main_w = make_std_win(101u, main_start, true);
    FakeAxWin dlg = make_dialog(202u, CGRectMake(200, 140, 320, 240), true, false);
    FakeAxApp app = {
        .focused = &dlg, .main_win = &main_w,
        .windows = { &main_w, &dlg }, .window_count = 2u, .has_get_wid = true,
    };
    SbWinTargetIo io = make_target_io(&app);
    FakeAxWin *hit = NULL;

    // Move Left, Move to Left Edge, and Next Display on a fixed-size dialog write only AXPosition.
    CGRect moves[3] = { CGRectMake(160, 140, 320, 240), CGRectMake(0, 140, 320, 240), CGRectMake(1440, 140, 320, 240) };
    for (int i = 0; i < 3; i++) {
        uint32_t wid = 0u;
        const void *sel = sb_win_select_target(&io, SB_WIN_TARGET_MOVE, &wid);
        assert(sel == &dlg && wid == 202u);
        fake_release(&app, sel);
        assert(run_fake_frame_op(&app, SB_WIN_TARGET_MOVE, wid, moves[i], disps, 2u, &hit));
        assert(hit == &dlg && CGRectEqualToRect(dlg.frame, moves[i]));
    }
    assert(dlg.pos_writes == 3 && dlg.size_writes == 0);

    // Left Half on the fixed-size dialog leaves both windows untouched.
    uint32_t wid = 0u;
    assert(sb_win_select_target(&io, SB_WIN_TARGET_RESIZE, &wid) == NULL);
    assert(!run_fake_frame_op(&app, SB_WIN_TARGET_RESIZE, 202u,
                              CGRectMake(0, 25, 720, 805), disps, 2u, &hit));
    assert(dlg.pos_writes == 3 && dlg.size_writes == 0);

    // Toggle Fullscreen without explicit fs_settable leaves both windows untouched.
    assert(sb_win_select_target(&io, SB_WIN_TARGET_FULLSCREEN, &wid) == NULL);
    assert(!run_fake_fullscreen_op(&app, 202u, true, &hit));
    assert(dlg.fs_writes == 0);

    // Toggle Fullscreen with explicit fs_settable enters and exits on the dialog only.
    dlg.fs_settable = true;
    const void *fs_sel = sb_win_select_target(&io, SB_WIN_TARGET_FULLSCREEN, &wid);
    assert(fs_sel == &dlg && wid == 202u);
    fake_release(&app, fs_sel);
    assert(run_fake_fullscreen_op(&app, wid, true, &hit) && hit == &dlg && dlg.fullscreen);
    // While fullscreen, MOVE and RESIZE block, while FULLSCREEN can still exit.
    assert(sb_win_select_target(&io, SB_WIN_TARGET_MOVE, &wid) == NULL);
    assert(sb_win_select_target(&io, SB_WIN_TARGET_RESIZE, &wid) == NULL);
    fs_sel = sb_win_select_target(&io, SB_WIN_TARGET_FULLSCREEN, &wid);
    assert(fs_sel == &dlg && wid == 202u);
    fake_release(&app, fs_sel);
    assert(run_fake_fullscreen_op(&app, wid, false, &hit) && hit == &dlg && !dlg.fullscreen);
    assert(dlg.fs_writes == 2);

    // Left Half on a resizable movable dialog resizes only the dialog.
    dlg.size_settable = true;
    CGRect left_half = CGRectMake(0, 25, 720, 805);
    const void *r_sel = sb_win_select_target(&io, SB_WIN_TARGET_RESIZE, &wid);
    assert(r_sel == &dlg && wid == 202u);
    fake_release(&app, r_sel);
    assert(run_fake_frame_op(&app, SB_WIN_TARGET_RESIZE, wid, left_half, disps, 2u, &hit));
    assert(hit == &dlg && CGRectEqualToRect(dlg.frame, left_half) && dlg.size_writes > 0);

    assert(CGRectEqualToRect(main_w.frame, main_start));
    assert(main_w.pos_writes == 0 && main_w.size_writes == 0 && main_w.fs_writes == 0);
    assert(main_w.retains == 0 && dlg.retains == 0);
}

static void test_focus_change_between_read_and_apply(void) {
    CGRect disp = CGRectMake(0, 0, 1440, 900);
    CGRect main_start = CGRectMake(60, 80, 900, 600);
    CGRect sib_start = CGRectMake(90, 100, 800, 500);
    const SbWinTargetMode modes[3] = { SB_WIN_TARGET_MOVE, SB_WIN_TARGET_RESIZE, SB_WIN_TARGET_FULLSCREEN };

    for (int m = 0; m < 3; m++) {
        SbWinTargetMode mode = modes[m];
        FakeAxWin main_w = make_std_win(101u, main_start, true);
        FakeAxWin sib = make_std_win(102u, sib_start, true);
        FakeAxWin dlg = make_dialog(202u, CGRectMake(200, 140, 320, 240), true, true);
        dlg.fs_settable = true;
        FakeAxWin other_dlg = make_dialog(203u, CGRectMake(300, 200, 320, 240), true, true);
        other_dlg.fs_settable = true;
        FakeAxApp app = {
            .focused = &dlg, .main_win = &main_w,
            .windows = { &sib, &main_w, &dlg, &other_dlg }, .window_count = 4u,
            .has_get_wid = true,
        };
        SbWinTargetIo io = make_target_io(&app);
        uint32_t wid = 0u;
        const void *sel = sb_win_select_target(&io, mode, &wid);
        assert(sel == &dlg && wid == 202u);
        fake_release(&app, sel);

        // 1. Focus moves to main_w while dlg is still open: apply hits dlg, never main_w or sib.
        app.focused = &main_w;
        FakeAxWin *hit = NULL;
        if (mode == SB_WIN_TARGET_FULLSCREEN) {
            assert(run_fake_fullscreen_op(&app, wid, true, &hit) && hit == &dlg);
            dlg.fullscreen = false;
        } else {
            CGRect dst = (mode == SB_WIN_TARGET_MOVE)
                ? CGRectMake(160, 140, 320, 240)
                : CGRectMake(0, 25, 720, 805);
            assert(run_fake_frame_op(&app, mode, wid, dst, &disp, 1u, &hit) && hit == &dlg);
        }

        // 2. Focus moves to another dialog while dlg is still open: still hits dlg only.
        app.focused = &other_dlg;
        if (mode == SB_WIN_TARGET_FULLSCREEN) {
            assert(run_fake_fullscreen_op(&app, wid, true, &hit) && hit == &dlg);
            dlg.fullscreen = false;
        } else {
            assert(run_fake_frame_op(&app, mode, wid, CGRectMake(120, 140, 320, 240), &disp, 1u, &hit));
            assert(hit == &dlg);
        }

        // 3. dlg becomes ineligible between read and apply: abort with zero writes.
        app.focused = &dlg;
        int prev_pos = dlg.pos_writes, prev_sz = dlg.size_writes, prev_fs = dlg.fs_writes;
        if (mode == SB_WIN_TARGET_MOVE) dlg.pos_settable = false;
        else if (mode == SB_WIN_TARGET_RESIZE) dlg.size_settable = false;
        else dlg.fs_settable = false;
        if (mode == SB_WIN_TARGET_FULLSCREEN) {
            assert(!run_fake_fullscreen_op(&app, wid, true, &hit));
        } else {
            assert(!run_fake_frame_op(&app, mode, wid, CGRectMake(0, 25, 720, 805), &disp, 1u, &hit));
        }
        assert(dlg.pos_writes == prev_pos && dlg.size_writes == prev_sz && dlg.fs_writes == prev_fs);

        // 4. dlg closes and focus moves to main_w: abort with zero writes (no fallback to first_std).
        app.focused = &main_w;
        app.windows[2] = &other_dlg;
        app.window_count = 3u;
        if (mode == SB_WIN_TARGET_FULLSCREEN) {
            assert(!run_fake_fullscreen_op(&app, wid, true, &hit));
        } else {
            assert(!run_fake_frame_op(&app, mode, wid, CGRectMake(0, 25, 720, 805), &disp, 1u, &hit));
        }

        assert(main_w.pos_writes == 0 && main_w.size_writes == 0 && main_w.fs_writes == 0);
        assert(sib.pos_writes == 0 && sib.size_writes == 0 && sib.fs_writes == 0);
        assert(other_dlg.pos_writes == 0 && other_dlg.size_writes == 0 && other_dlg.fs_writes == 0);
        assert(CGRectEqualToRect(main_w.frame, main_start));
        assert(CGRectEqualToRect(sib.frame, sib_start));
        assert(main_w.retains == 0 && sib.retains == 0 && dlg.retains == 0 && other_dlg.retains == 0);
    }
}

int main(void) {
    test_center_fixed_and_resizable_dialog_with_main();
    test_center_dialog_without_main_and_variants();
    test_center_blocks_immovable_and_attached_panels();
    test_center_fixed_size_standard_window();
    test_standard_mode_keeps_strict_rule();
    test_resolve_set_target_race_and_no_wid();
    test_scan_and_op_mode_mapping();
    test_all_modes_dialog_matrix();
    test_move_resize_and_fullscreen_writes();
    test_focus_change_between_read_and_apply();
    printf("windows_mac_center_test: PASSED\n");
    return 0;
}
