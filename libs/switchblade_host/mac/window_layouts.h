// macOS named window-layout and unified on-screen scan helpers included by windows_mac.m
// (static inline, ARC, -Werror).
// Emits WIN and/or WFRAME rows for on-screen current-Space windows in one bounded AX scan without
// ever reading window titles or capturing screen pixels; strict frame writes use exact CGWindowID
// AX resolution (wins_find_ax_window_exact) with no fallback.
#pragma once

#define SB_WM_REQ_WIN              1u
#define SB_WM_REQ_WFRAME           2u

#define SB_WFRAME_FLAG_MINIMIZED   1u
#define SB_WFRAME_FLAG_FULLSCREEN  2u
#define SB_WFRAME_FLAG_MOVABLE     4u
#define SB_WFRAME_FLAG_RESIZABLE   8u
#define SB_WFRAME_FLAG_AX_MATCHED  16u
#define SB_WFRAME_FLAG_STANDARD    32u

#define SB_WFRAME_SCAN_MAX         32u
#define SB_WIN_SCAN_MAX            64u
#define SB_WFRAME_PID_MAX          16u
#define SB_WFRAME_AX_WIN_MAX       128
#define SB_WFRAME_AX_BUDGET_NS     (120uLL * NSEC_PER_MSEC)
#define SB_WFRAME_WAIT_NS          (150uLL * NSEC_PER_MSEC)
#define SB_WIN_STRICT_WAIT_NS      (300uLL * NSEC_PER_MSEC)

@interface SbWinAsyncBox : NSObject
@property (atomic) BOOL ok;
@property (atomic) BOOL cancelled;
@property (atomic, copy) NSString *text;
@end
@implementation SbWinAsyncBox
@end

static _Atomic bool g_wins_metrics_busy = false;
static _Atomic bool g_wins_strict_busy = false;

static inline dispatch_queue_t wins_metrics_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ q = g2_serial_queue("switchblade.windows.metrics", QOS_CLASS_USER_INTERACTIVE); });
    return q;
}

static inline uint64_t wins_deadline_after(uint64_t budget_ns) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return now ? (now + budget_ns) : 0uLL;
}

static inline bool wins_past_deadline(uint64_t deadline_ns) {
    return deadline_ns != 0uLL && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline_ns;
}

typedef struct {
    pid_t    pid;
    uint32_t wid;
    double   x;
    double   y;
    double   w;
    double   h;
    uint32_t caps_no_onscreen;
    bool     regular_visible;
    bool     valid;
} SbWinTargetHint;

typedef struct {
    uint32_t wid;
    pid_t    pid;
    double   x;
    double   y;
    double   w;
    double   h;
    uint32_t flags;
    bool     scanned;
    bool     ax_frame_ok;
} SbLayoutWinRow;

static inline void wins_ax_frame_settable(AXUIElementRef w, bool *movable, bool *resizable) {
    if (movable) *movable = wins_ax_is_settable(w, kAXPositionAttribute);
    if (resizable) *resizable = wins_ax_is_settable(w, kAXSizeAttribute);
}

static inline uint32_t wins_wframe_flags_from_caps(uint32_t caps) {
    return SB_WFRAME_FLAG_AX_MATCHED
        | ((caps & 16u) ? SB_WFRAME_FLAG_STANDARD : 0u)
        | ((caps & 2u) ? SB_WFRAME_FLAG_MINIMIZED : 0u)
        | ((caps & 4u) ? SB_WFRAME_FLAG_FULLSCREEN : 0u)
        | ((caps & 32u) ? SB_WFRAME_FLAG_MOVABLE : 0u)
        | ((caps & 64u) ? SB_WFRAME_FLAG_RESIZABLE : 0u);
}

static inline uint32_t wins_win_caps_from_wframe_flags(uint32_t flags) {
    return 1u
        | ((flags & SB_WFRAME_FLAG_MINIMIZED) ? 2u : 0u)
        | ((flags & SB_WFRAME_FLAG_FULLSCREEN) ? 4u : 0u)
        | ((flags & SB_WFRAME_FLAG_STANDARD) ? 16u : 0u)
        | ((flags & SB_WFRAME_FLAG_MOVABLE) ? 32u : 0u)
        | ((flags & SB_WFRAME_FLAG_RESIZABLE) ? 64u : 0u);
}

static inline void wins_append_window_frames(NSMutableString *out, uint32_t req_flags, const SbWinTargetHint *target) {
    bool want_win = (req_flags & SB_WM_REQ_WIN) != 0u;
    bool want_wframe = (req_flags & SB_WM_REQ_WFRAME) != 0u;
    if (!out || (!want_win && !want_wframe) || !AXIsProcessTrusted()) return;

    pid_t self_pid = getpid();
    NSMutableDictionary<NSNumber *, NSRunningApplication *> *appsByPid = [NSMutableDictionary dictionary];
    for (NSRunningApplication *app in NSWorkspace.sharedWorkspace.runningApplications) {
        if (app.terminated || app.isHidden) continue;
        if (app.activationPolicy != NSApplicationActivationPolicyRegular) continue;
        if (app.processIdentifier <= 0 || app.processIdentifier == self_pid) continue;
        appsByPid[@(app.processIdentifier)] = app;
    }

    uint32_t row_limit = want_win ? SB_WIN_SCAN_MAX : SB_WFRAME_SCAN_MAX;
    bool has_target = (target != NULL) && target->valid;
    bool need_target_check = want_win && has_target;
    bool target_on_screen = false;
    // An incomplete scan cannot establish ordinals for that bundle or prove a partner is gone.
    NSMutableSet<NSString *> *partial = [NSMutableSet set];
    uint32_t target_wid = has_target ? target->wid : 0u;

    SbLayoutWinRow rows[SB_WIN_SCAN_MAX];
    uint32_t row_len = 0u;
    if (appsByPid.count > 0u || need_target_check) {
        CFArrayRef cgWins = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
            kCGNullWindowID);
        if (cgWins) {
            CFIndex cnt = CFArrayGetCount(cgWins);
            for (CFIndex i = 0; i < cnt; i++) {
                NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(cgWins, i);
                NSNumber *layer = info[(NSString *)kCGWindowLayer];
                if (layer && layer.intValue != 0) continue;
                NSNumber *alpha = info[(NSString *)kCGWindowAlpha];
                if (alpha && alpha.doubleValue <= 0.0) continue;
                NSNumber *pidNum = info[(NSString *)kCGWindowOwnerPID];
                NSNumber *widNum = info[(NSString *)kCGWindowNumber];
                if (!pidNum || !widNum) continue;
                pid_t row_pid = (pid_t)pidNum.intValue;
                uint32_t wid = (uint32_t)widNum.unsignedIntValue;
                if (row_pid <= 0 || row_pid == self_pid || wid == 0u || wid >= 0x80000000u) continue;
                if (need_target_check && wid == target_wid) {
                    target_on_screen = target->regular_visible && row_pid == target->pid;
                    need_target_check = false;
                }
                if (!appsByPid[pidNum]) continue;
                bool dup = false;
                for (uint32_t j = 0; j < row_len; j++) {
                    if (rows[j].wid == wid) { dup = true; break; }
                }
                if (dup) continue;
                NSDictionary *boundsDict = info[(NSString *)kCGWindowBounds];
                CGRect bounds = CGRectZero;
                if (!boundsDict || !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &bounds)) continue;
                if (bounds.size.width < 48.0 || bounds.size.height < 36.0) continue;
                if (row_len >= row_limit) {
                    [partial addObject:appsByPid[pidNum].bundleIdentifier ?: @""];
                    continue;
                }
                rows[row_len++] = (SbLayoutWinRow){
                    .wid = wid,
                    .pid = row_pid,
                    .x = (double)bounds.origin.x,
                    .y = (double)bounds.origin.y,
                    .w = (double)bounds.size.width,
                    .h = (double)bounds.size.height,
                    .flags = 0u,
                    .scanned = false,
                    .ax_frame_ok = false,
                };
            }
            CFRelease(cgWins);
        } else {
            [out appendString:@"WTRUNC\n"];
        }
    }

    bool target_emitted_win = false;
    if (want_win && has_target) {
        if (isfinite(target->x) && isfinite(target->y) && isfinite(target->w) && isfinite(target->h)) {
            wins_append_metrics_win(out, target->pid, target->wid,
                CGPointMake((CGFloat)target->x, (CGFloat)target->y),
                CGSizeMake((CGFloat)target->w, (CGFloat)target->h),
                target->caps_no_onscreen | (target_on_screen ? 1u : 0u));
            target_emitted_win = true;
        }
    }
    if (row_len == 0u || appsByPid.count == 0u) return;
    if (!_AXUIElementGetWindow && !want_wframe) { [out appendString:@"WTRUNC\n"]; return; }

    if (has_target && target->regular_visible) {
        for (uint32_t j = 0; j < row_len; j++) {
            if (rows[j].pid == target->pid && rows[j].wid == target->wid) {
                bool t_finite = isfinite(target->x) && isfinite(target->y) && isfinite(target->w) && isfinite(target->h);
                if (t_finite && target->w > 0.0 && target->h > 0.0) {
                    rows[j].x = target->x;
                    rows[j].y = target->y;
                    rows[j].w = target->w;
                    rows[j].h = target->h;
                    rows[j].ax_frame_ok = true;
                }
                rows[j].flags = wins_wframe_flags_from_caps(target->caps_no_onscreen);
                rows[j].scanned = true;
                break;
            }
        }
    }

    pid_t pids[SB_WFRAME_PID_MAX];
    uint32_t pid_len = 0u;
    for (uint32_t i = 0; i < row_len; i++) {
        if (rows[i].scanned) continue;
        bool seen = false;
        for (uint32_t p = 0; p < pid_len; p++) {
            if (pids[p] == rows[i].pid) { seen = true; break; }
        }
        if (seen) continue;
        if (pid_len < SB_WFRAME_PID_MAX) pids[pid_len++] = rows[i].pid;
        else [partial addObject:appsByPid[@(rows[i].pid)].bundleIdentifier ?: @""];
    }

    uint64_t ax_deadline = wins_deadline_after(SB_WFRAME_AX_BUDGET_NS);
    bool budget_hit = false;
    for (uint32_t p = 0; p < pid_len; p++) {
        pid_t pid = pids[p];
        uint32_t remaining = 0u;
        for (uint32_t j = 0; j < row_len; j++) {
            if (rows[j].pid == pid && !rows[j].scanned) remaining++;
        }
        if (remaining == 0u) continue;
        bool ax_ok = false;
        if (!budget_hit && wins_past_deadline(ax_deadline)) budget_hit = true;
        if (!budget_hit && _AXUIElementGetWindow) {
            AXUIElementRef app_el = AXUIElementCreateApplication(pid);
            if (app_el) {
                AXUIElementSetMessagingTimeout(app_el, 0.025f);
                CFTypeRef arrRef = NULL;
                if (AXUIElementCopyAttributeValue(app_el, kAXWindowsAttribute, &arrRef) == kAXErrorSuccess && arrRef) {
                    if (CFGetTypeID(arrRef) == CFArrayGetTypeID()) {
                        ax_ok = true;
                        CFArrayRef arr = (CFArrayRef)arrRef;
                        CFIndex n = CFArrayGetCount(arr);
                        if (n > SB_WFRAME_AX_WIN_MAX) { ax_ok = false; n = SB_WFRAME_AX_WIN_MAX; }
                        for (CFIndex i = 0; i < n && remaining > 0u; i++) {
                            if (wins_past_deadline(ax_deadline)) { budget_hit = true; ax_ok = false; break; }
                            AXUIElementRef w = (AXUIElementRef)CFArrayGetValueAtIndex(arr, i);
                            AXUIElementSetMessagingTimeout(w, 0.025f);
                            CGWindowID cwid = 0u;
                            if (_AXUIElementGetWindow(w, &cwid) != kAXErrorSuccess || cwid == 0u) { ax_ok = false; continue; }
                            for (uint32_t j = 0; j < row_len; j++) {
                                if (rows[j].pid != pid || rows[j].wid != (uint32_t)cwid || rows[j].scanned) continue;
                                CGPoint pt = CGPointZero;
                                CGSize sz = CGSizeZero;
                                bool frame_ok = wins_ax_read_frame(w, &pt, &sz)
                                    && isfinite((double)pt.x) && isfinite((double)pt.y)
                                    && isfinite((double)sz.width) && isfinite((double)sz.height)
                                    && sz.width > 0.0 && sz.height > 0.0;
                                if (!frame_ok) ax_ok = false;
                                if (frame_ok) {
                                    rows[j].x = (double)pt.x;
                                    rows[j].y = (double)pt.y;
                                    rows[j].w = (double)sz.width;
                                    rows[j].h = (double)sz.height;
                                    rows[j].ax_frame_ok = true;
                                }
                                if (frame_ok || want_wframe) {
                                    bool std_win = wins_is_standard_ax_window(w);
                                    bool min_win = wins_ax_is_bool_true(w, kAXMinimizedAttribute);
                                    bool fs_win = wins_ax_is_bool_true(w, kAXFullScreenAttribute);
                                    bool mov = false;
                                    bool res = false;
                                    wins_ax_frame_settable(w, &mov, &res);
                                    rows[j].flags = SB_WFRAME_FLAG_AX_MATCHED
                                        | (std_win ? SB_WFRAME_FLAG_STANDARD : 0u)
                                        | (min_win ? SB_WFRAME_FLAG_MINIMIZED : 0u)
                                        | (fs_win ? SB_WFRAME_FLAG_FULLSCREEN : 0u)
                                        | (mov ? SB_WFRAME_FLAG_MOVABLE : 0u)
                                        | (res ? SB_WFRAME_FLAG_RESIZABLE : 0u);
                                }
                                rows[j].scanned = true;
                                remaining--;
                                break;
                            }
                        }
                    }
                    CFRelease(arrRef);
                }
                CFRelease(app_el);
            }
        }
        if (!ax_ok) [partial addObject:appsByPid[@(pid)].bundleIdentifier ?: @""];
        if (want_wframe) {
            for (uint32_t j = 0; j < row_len; j++) {
                if (rows[j].pid != pid || rows[j].scanned) continue;
                rows[j].scanned = true;
                if (!ax_ok && rows[j].flags == 0u) {
                    // Report unmatched candidate so the planner treats this app as ambiguous.
                    rows[j].flags = SB_WFRAME_FLAG_STANDARD;
                }
            }
        }
    }

    if (partial.count) {
        [out appendString:@"WTRUNC\n"];
        if (want_wframe) {
            for (NSString *bundle in partial) {
                [out appendFormat:@"WAMBIG\t%@\n", wins_clean_field(bundle, 128)];
            }
        }
    }
    if (want_win) {
        for (uint32_t i = 0; i < row_len; i++) {
            const SbLayoutWinRow *r = &rows[i];
            if (!r->scanned || !r->ax_frame_ok) continue;
            if ((r->flags & SB_WFRAME_FLAG_AX_MATCHED) == 0u) continue;
            if (target_emitted_win && r->wid == target_wid) continue;
            wins_append_metrics_win(out, r->pid, r->wid,
                CGPointMake((CGFloat)r->x, (CGFloat)r->y),
                CGSizeMake((CGFloat)r->w, (CGFloat)r->h),
                wins_win_caps_from_wframe_flags(r->flags));
        }
    }
    if (want_wframe) {
        uint32_t wframe_limit = row_len < SB_WFRAME_SCAN_MAX ? row_len : SB_WFRAME_SCAN_MAX;
        for (uint32_t i = 0; i < wframe_limit; i++) {
            const SbLayoutWinRow *r = &rows[i];
            if (!r->scanned || (r->flags & SB_WFRAME_FLAG_STANDARD) == 0u) continue;
            if (!isfinite(r->x) || !isfinite(r->y) || !isfinite(r->w) || !isfinite(r->h)) continue;
            NSRunningApplication *app = appsByPid[@(r->pid)];
            if (!app) continue;
            NSString *bundle = wins_clean_field(app.bundleIdentifier ?: @"", 128);
            NSString *appName = wins_clean_field(app.localizedName ?: @"", 128);
            [out appendFormat:@"WFRAME\t%u\t%d\t%@\t%@\t%.2f\t%.2f\t%.2f\t%.2f\t%u\n",
                r->wid, (int)r->pid, bundle, appName, r->x, r->y, r->w, r->h, r->flags];
        }
    }
}

static inline void wins_append_target_frame(NSMutableString *out, pid_t target_pid, bool want_win,
                                            SbWinTargetMode mode, SbWinTargetHint *hint) {
    uint32_t wid = 0u;
    AXUIElementRef win = (target_pid > 0) ? wins_copy_focused_ax_window_mode(target_pid, mode, &wid) : NULL;
    if (!win) return;
    AXUIElementSetMessagingTimeout(win, 0.15f);
    CGPoint pt = CGPointZero;
    CGSize sz = CGSizeZero;
    if (wins_ax_read_frame(win, &pt, &sz)) {
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:target_pid];
        uint32_t caps = want_win ? wins_ax_caps_flags(win, false, app ? app.isHidden : false) : 0u;
        bool is_fs = want_win ? ((caps & 4u) != 0u) : wins_ax_is_bool_true(win, kAXFullScreenAttribute);
        bool is_min = want_win ? ((caps & 2u) != 0u) : wins_ax_is_bool_true(win, kAXMinimizedAttribute);
        NSString *app_name = wins_clean_field(app ? (app.localizedName ?: @"") : @"", 128);
        if (mode != SB_WIN_TARGET_STANDARD) {
            bool is_res = want_win ? ((caps & 64u) != 0u) : wins_ax_is_settable(win, kAXSizeAttribute);
            [out appendFormat:@"TARGET\t%d\t%u\t%.2f\t%.2f\t%.2f\t%.2f\t%d\t%d\t%@\t%d\n",
                (int)target_pid, wid, (double)pt.x, (double)pt.y, (double)sz.width, (double)sz.height,
                is_fs ? 1 : 0, is_min ? 1 : 0, app_name, is_res ? 1 : 0];
        } else {
            [out appendFormat:@"TARGET\t%d\t%u\t%.2f\t%.2f\t%.2f\t%.2f\t%d\t%d\t%@\n",
                (int)target_pid, wid, (double)pt.x, (double)pt.y, (double)sz.width, (double)sz.height,
                is_fs ? 1 : 0, is_min ? 1 : 0, app_name];
        }
        if (want_win && hint && wid > 0u && wid < 0x80000000u && sz.width > 0.0 && sz.height > 0.0) {
            *hint = (SbWinTargetHint){
                .pid = target_pid, .wid = wid,
                .x = (double)pt.x, .y = (double)pt.y, .w = (double)sz.width, .h = (double)sz.height,
                .caps_no_onscreen = caps,
                .regular_visible = (app != nil) && !app.terminated && !app.isHidden
                    && app.activationPolicy == NSApplicationActivationPolicyRegular
                    && target_pid != getpid(),
                .valid = true,
            };
        }
    }
    CFRelease(win);
}

static inline void wins_append_layout_frames(NSMutableString *out) {
    wins_append_window_frames(out, SB_WM_REQ_WFRAME, NULL);
}
