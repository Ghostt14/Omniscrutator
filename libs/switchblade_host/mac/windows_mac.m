// Window Switcher & MRU window enumerator (libs/switchblade_host/mac/windows_mac.m):
// - Lists every real open window across regular macOS applications in MRU / front-to-back order,
//   combining CGWindowListCopyWindowInfo (instant z-order) with Accessibility kAXWindowsAttribute
//   (real titles without Screen Recording permission, plus minimized and other-Space windows).
// - Tracks app activation MRU via NSWorkspaceDidActivateApplicationNotification plus explicit
//   Switchblade focus operations so Cmd+Tab bounces deterministically between recent windows.
// - Executes window actions (focus/raise/unminimize, close, minimize toggle, quit app) on a
//   dedicated high-priority serial queue so AX IPC never stalls the main UI thread.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "desktop_internal.h"
#define SB_WIN_ACTIONS_MAC_IMPL
#include "window_actions.h"
#define SB_WIN_AX_SCAN_MAC_IMPL
#include "window_ax_scan.h"

// Private AppKit/HIToolbox symbol available on macOS 10.10–26 that maps an AXUIElementRef window
// back to its CGWindowID so on-screen z-order and AX titles match 1:1. Weak-imported so we fall
// back cleanly if Apple ever removes it.
extern AXError _AXUIElementGetWindow(AXUIElementRef element, CGWindowID *out) __attribute__((weak_import));

#ifndef kAXFullScreenAttribute
#define kAXFullScreenAttribute CFSTR("AXFullScreen")
#endif

#define WINS_MAX_BYTES        (128u * 1024u)
#define WINS_MAX_ROWS         256u
#define WINS_FLAG_ON_SCREEN   SB_WIN_FLAG_ON_SCREEN
#define WINS_FLAG_MINIMIZED   SB_WIN_FLAG_MINIMIZED
#define WINS_FLAG_FRONTMOST   SB_WIN_FLAG_FRONTMOST
#define WINS_FLAG_HIDDEN_APP  SB_WIN_FLAG_HIDDEN_APP

static char      g_wins_buf[WINS_MAX_BYTES];
static G2TsvSlot g_wins_slot = G2_TSV_SLOT_INIT(g_wins_buf, true);

static dispatch_queue_t g_wins_enum_q = NULL;
static dispatch_queue_t g_wins_action_q = NULL;
static pthread_once_t   g_wins_once = PTHREAD_ONCE_INIT;

static pthread_mutex_t g_mru_mu = PTHREAD_MUTEX_INITIALIZER;
static SbWinMru        g_mru = {0};
static SbWinFocusWatch g_focus_watch = {0};
static id              g_mru_obs = nil;
static id              g_mru_deact_obs = nil;

static bool wins_is_listed_ax_window(AXUIElementRef w) {
    return sb_win_mac_copy_ax_window_attrs(w, NULL, NULL, NULL);
}

static void wins_mru_observe_focused(uint32_t wid, pid_t pid) {
    if (pid <= 0 || pid == getpid()) return;
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(&g_mru_mu);
    sb_win_mru_observe_focused(&g_mru, wid, (int32_t)pid, now_ns);
    pthread_mutex_unlock(&g_mru_mu);
}

static void wins_mru_record_deactivated(uint32_t wid, pid_t pid) {
    if (pid <= 0 || pid == getpid() || !sb_win_is_real_wid(wid)) return;
    pthread_mutex_lock(&g_mru_mu);
    sb_win_mru_record_deactivated(&g_mru, wid, (int32_t)pid);
    pthread_mutex_unlock(&g_mru_mu);
}

static void wins_ax_focus_cb(AXObserverRef obs, AXUIElementRef el, CFStringRef note, void *refcon) {
    (void)obs; (void)note;
    pid_t pid = (pid_t)(intptr_t)refcon;
    if (!el || pid <= 0 || pid == getpid() || !_AXUIElementGetWindow || !g_wins_enum_q) return;
    AXUIElementRef held = (AXUIElementRef)CFRetain(el);
    dispatch_async(g_wins_enum_q, ^{
        @autoreleasepool {
            CGWindowID wid = 0u;
            if (wins_is_listed_ax_window(held)
                && _AXUIElementGetWindow(held, &wid) == kAXErrorSuccess
                && sb_win_is_real_wid(wid)) {
                wins_mru_observe_focused((uint32_t)wid, pid);
            }
            CFRelease(held);
        }
    });
}

static void wins_watch_front_app(pid_t pid) {
    sb_win_mac_watch_install_async(&g_focus_watch, g_wins_enum_q, pid, wins_ax_focus_cb,
                                   _AXUIElementGetWindow, wins_is_listed_ax_window,
                                   wins_mru_observe_focused);
}

static void wins_init_once(void) {
    g_wins_enum_q = g2_serial_queue("switchblade.windows.enum", QOS_CLASS_USER_INTERACTIVE);
    g_wins_action_q = g2_serial_queue("switchblade.windows.action", QOS_CLASS_USER_INTERACTIVE);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_mru_obs) return;
        NSNotificationCenter *nc = NSWorkspace.sharedWorkspace.notificationCenter;
        NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
        if (front && front.activationPolicy == NSApplicationActivationPolicyRegular
            && front.processIdentifier != getpid()) {
            wins_watch_front_app(front.processIdentifier);
        }
        g_mru_deact_obs = [nc addObserverForName:NSWorkspaceDidDeactivateApplicationNotification
                                          object:nil queue:nil
                                      usingBlock:^(NSNotification *note) {
            NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
            if (!app || app.activationPolicy != NSApplicationActivationPolicyRegular) return;
            pid_t pid = app.processIdentifier;
            if (pid <= 0 || pid == getpid()) return;
            dispatch_async(g_wins_enum_q, ^{
                uint32_t wid = sb_win_mac_focused_wid_for_pid(pid, 0.05f, _AXUIElementGetWindow,
                                                              wins_is_listed_ax_window);
                if (wid != 0u) wins_mru_record_deactivated(wid, pid);
            });
        }];
        g_mru_obs = [nc addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                    object:nil queue:nil
                                usingBlock:^(NSNotification *note) {
            NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
            if (app && app.activationPolicy == NSApplicationActivationPolicyRegular
                && app.processIdentifier != getpid()) {
                wins_watch_front_app(app.processIdentifier);
            }
        }];
    });
}

static void wins_ensure_init(void) {
    pthread_once(&g_wins_once, wins_init_once);
}

@interface SwitchbladeWinRec : NSObject
@property (nonatomic, assign) uint32_t wid;
@property (nonatomic, assign) pid_t    pid;
@property (nonatomic, copy)   NSString *bundle;
@property (nonatomic, copy)   NSString *appName;
@property (nonatomic, copy)   NSString *appPath;
@property (nonatomic, copy)   NSString *title;
@property (nonatomic, assign) uint32_t flags;
@property (nonatomic, assign) uint32_t zRank;
@property (nonatomic, assign) bool     isAppFocused;
@property (nonatomic, assign) SbWinRankKey rankKey;
@end

@implementation SwitchbladeWinRec
@end

static NSString *wins_clean_field(NSString *src, size_t max_bytes) {
    return [g2_tsv_field_ns(src, max_bytes) stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
}

static bool wins_ax_is_bool_true(AXUIElementRef el, CFStringRef attr) {
    CFTypeRef val = NULL;
    bool res = false;
    if (AXUIElementCopyAttributeValue(el, attr, &val) == kAXErrorSuccess && val) {
        if (CFGetTypeID(val) == CFBooleanGetTypeID()) res = CFBooleanGetValue((CFBooleanRef)val);
        CFRelease(val);
    }
    return res;
}

static bool wins_enumerate_into_slot(uint64_t seq) {
    @autoreleasepool {
        pid_t self_pid = getpid();
        NSRunningApplication *front_app = NSWorkspace.sharedWorkspace.frontmostApplication;
        pid_t front_pid = (front_app && front_app.processIdentifier != self_pid) ? front_app.processIdentifier : 0;
        uint32_t front_wid = (front_pid > 0)
            ? sb_win_mac_focused_wid_for_pid(front_pid, 0.025f, _AXUIElementGetWindow, wins_is_listed_ax_window)
            : 0u;
        if (front_pid > 0) wins_mru_observe_focused(front_wid, front_pid);

        // Map regular running applications by PID for O(1) lookup.
        NSMutableDictionary<NSNumber *, NSRunningApplication *> *appsByPid = [NSMutableDictionary dictionary];
        for (NSRunningApplication *app in NSWorkspace.sharedWorkspace.runningApplications) {
            if (app.terminated) continue;
            if (app.activationPolicy != NSApplicationActivationPolicyRegular) continue;
            if (app.processIdentifier <= 0 || app.processIdentifier == self_pid) continue;
            appsByPid[@(app.processIdentifier)] = app;
        }

        // 1. On-screen front-to-back window order from WindowServer (< 1 ms, zero AX IPC).
        NSMutableDictionary<NSNumber *, SwitchbladeWinRec *> *byWid = [NSMutableDictionary dictionary];
        NSMutableDictionary<NSNumber *, NSNumber *> *onScreenByPid = [NSMutableDictionary dictionary];
        NSMutableArray<SwitchbladeWinRec *> *recs = [NSMutableArray array];
        uint32_t z_counter = 0u;

        CFArrayRef cgWins = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
            kCGNullWindowID);
        if (cgWins) {
            CFIndex cnt = CFArrayGetCount(cgWins);
            for (CFIndex i = 0; i < cnt && recs.count < WINS_MAX_ROWS; i++) {
                NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(cgWins, i);
                NSNumber *layer = info[(NSString *)kCGWindowLayer];
                if (layer && layer.intValue != 0) continue;
                NSNumber *alpha = info[(NSString *)kCGWindowAlpha];
                if (alpha && alpha.doubleValue <= 0.0) continue;
                NSNumber *pidNum = info[(NSString *)kCGWindowOwnerPID];
                NSNumber *widNum = info[(NSString *)kCGWindowNumber];
                if (!pidNum || !widNum) continue;
                NSRunningApplication *app = appsByPid[pidNum];
                if (!app) continue;
                NSDictionary *boundsDict = info[(NSString *)kCGWindowBounds];
                CGRect bounds = CGRectZero;
                if (boundsDict && CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &bounds)) {
                    if (bounds.size.width < 48.0 || bounds.size.height < 36.0) continue;
                }
                uint32_t wid = (uint32_t)widNum.unsignedIntValue;
                if (wid == 0u || byWid[@(wid)]) continue;

                SwitchbladeWinRec *r = [[SwitchbladeWinRec alloc] init];
                r.wid = wid;
                r.pid = (pid_t)pidNum.intValue;
                r.bundle = app.bundleIdentifier ?: @"";
                r.appName = app.localizedName ?: (info[(NSString *)kCGWindowOwnerName] ?: @"");
                r.appPath = app.bundleURL ? app.bundleURL.path : @"";
                NSString *cgName = info[(NSString *)kCGWindowName];
                r.title = [cgName isKindOfClass:[NSString class]] ? cgName : @"";
                r.flags = WINS_FLAG_ON_SCREEN
                    | (r.pid == front_pid ? WINS_FLAG_FRONTMOST : 0u)
                    | (app.isHidden ? WINS_FLAG_HIDDEN_APP : 0u);
                r.zRank = z_counter++;
                r.isAppFocused = (r.pid == front_pid && front_wid != 0u && wid == front_wid);
                byWid[@(wid)] = r;
                onScreenByPid[pidNum] = @(onScreenByPid[pidNum].unsignedIntValue + 1u);
                [recs addObject:r];
            }
            CFRelease(cgWins);
        }

        // 2. Enrich with real AX titles + minimized / hidden / other-Space windows (Accessibility
        //    only, never Screen Recording). Scan apps with zero on-screen windows first so the
        //    120 ms deadline is not spent enriching already-listed apps in arbitrary hash order.
        if (AXIsProcessTrusted() && appsByPid.count > 0) {
            size_t n_apps = (size_t)appsByPid.count;
            SbWinAxScanKey *scan_keys = (SbWinAxScanKey *)calloc(n_apps, sizeof(SbWinAxScanKey));
            if (scan_keys) {
                size_t si = 0u;
                pthread_mutex_lock(&g_mru_mu);
                for (NSNumber *pidNum in appsByPid) {
                    int32_t p = (int32_t)pidNum.intValue;
                    scan_keys[si++] = (SbWinAxScanKey){
                        .pid = p,
                        .on_screen_count = (uint32_t)onScreenByPid[pidNum].unsignedIntValue,
                        .app_mru = sb_win_mru_pid_stamp(&g_mru, p),
                        .is_frontmost = (front_pid > 0 && p == (int32_t)front_pid),
                    };
                }
                pthread_mutex_unlock(&g_mru_mu);
                sb_win_ax_scan_sort(scan_keys, n_apps);

                uint64_t ax_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                uint64_t ax_deadline = ax_t0 ? (ax_t0 + 120uLL * NSEC_PER_MSEC) : 0uLL;
                uint32_t synthetic_wid = SB_WIN_SYNTHETIC_WID_BASE;
                for (size_t ai = 0u; ai < n_apps; ai++) {
                    if (ax_deadline && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= ax_deadline) break;
                    pid_t pid = (pid_t)scan_keys[ai].pid;
                    NSRunningApplication *app = appsByPid[@(pid)];
                    AXUIElementRef app_el = app ? AXUIElementCreateApplication(pid) : NULL;
                    if (!app_el) continue;
                    AXUIElementSetMessagingTimeout(app_el, SB_WIN_AX_TIMEOUT_S);
                    uint32_t app_win_count = scan_keys[ai].on_screen_count;
                    bool app_timed_out = false;
                    CFTypeRef arrRef = NULL;
                    AXError err = AXUIElementCopyAttributeValue(app_el, kAXWindowsAttribute, &arrRef);
                    if (err == kAXErrorCannotComplete) app_timed_out = true;
                    if (err == kAXErrorSuccess && arrRef) {
                        if (CFGetTypeID(arrRef) == CFArrayGetTypeID()) {
                            CFArrayRef arr = (CFArrayRef)arrRef;
                            CFIndex n = CFArrayGetCount(arr);
                            for (CFIndex i = 0; i < n && recs.count < WINS_MAX_ROWS; i++) {
                                if (ax_deadline && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= ax_deadline) break;
                                AXUIElementRef w = (AXUIElementRef)CFArrayGetValueAtIndex(arr, i);
                                NSString *axTitle = @"";
                                bool minimized = false, win_timed_out = false;
                                if (!sb_win_mac_copy_ax_window_attrs(w, &axTitle, &minimized, &win_timed_out)) {
                                    if (win_timed_out) { app_timed_out = true; break; }
                                    continue;
                                }
                                CGWindowID wid = 0u;
                                if (_AXUIElementGetWindow) (void)_AXUIElementGetWindow(w, &wid);
                                SwitchbladeWinRec *existing = (wid != 0u) ? byWid[@(wid)] : nil;
                                if (existing) {
                                    if (axTitle.length > 0) existing.title = axTitle;
                                    if (minimized) existing.flags |= WINS_FLAG_MINIMIZED;
                                } else {
                                    // Skip untitled invisible helper windows that aren't minimized.
                                    if (axTitle.length == 0 && !minimized && !app.isHidden) continue;
                                    uint32_t eff_wid = wid != 0u ? (uint32_t)wid : synthetic_wid++;
                                    if (byWid[@(eff_wid)]) continue;
                                    SwitchbladeWinRec *r = [[SwitchbladeWinRec alloc] init];
                                    r.wid = eff_wid;
                                    r.pid = pid;
                                    r.bundle = app.bundleIdentifier ?: @"";
                                    r.appName = app.localizedName ?: @"";
                                    r.appPath = app.bundleURL ? app.bundleURL.path : @"";
                                    r.title = axTitle;
                                    r.flags = (minimized ? WINS_FLAG_MINIMIZED : 0u)
                                        | (pid == front_pid ? WINS_FLAG_FRONTMOST : 0u)
                                        | (app.isHidden ? WINS_FLAG_HIDDEN_APP : 0u);
                                    r.zRank = 100000u + (uint32_t)i;
                                    byWid[@(eff_wid)] = r;
                                    [recs addObject:r];
                                    app_win_count++;
                                }
                            }
                        }
                        CFRelease(arrRef);
                    }
                    uint32_t app_focused_wid = (pid == front_pid) ? front_wid : 0u;
                    if (sb_win_needs_focused_wid((int32_t)pid, (int32_t)front_pid, app_win_count, app_timed_out)
                        && !(ax_deadline && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= ax_deadline)) {
                        app_focused_wid = sb_win_mac_copy_focused_wid(app_el, _AXUIElementGetWindow, wins_is_listed_ax_window);
                    }
                    if (app_focused_wid != 0u) {
                        SwitchbladeWinRec *fw = byWid[@(app_focused_wid)];
                        if (fw && fw.pid == pid) fw.isAppFocused = true;
                    }
                    CFRelease(app_el);
                }
                free(scan_keys);
            }
        }

        // 3. Deterministic per-window MRU sort (snapshot stamps once under lock so siblings are
        //    never tied by a newer app_mru and strict weak ordering holds across Spaces).
        NSUInteger n_recs = recs.count;
        if (n_recs > 0) {
            SbWinRankKey keys[WINS_MAX_ROWS];
            pthread_mutex_lock(&g_mru_mu);
            for (NSUInteger i = 0; i < n_recs; i++) {
                SwitchbladeWinRec *r = recs[i];
                keys[i] = (SbWinRankKey){
                    .pid = (int32_t)r.pid, .wid = r.wid, .flags = r.flags, .z_rank = r.zRank,
                    .win_mru = sb_win_mru_win_stamp(&g_mru, r.wid),
                    .app_mru = sb_win_mru_pid_stamp(&g_mru, (int32_t)r.pid),
                    .is_app_focused = r.isAppFocused,
                };
            }
            pthread_mutex_unlock(&g_mru_mu);
            sb_win_assign_rank_keys(keys, (size_t)n_recs, (int32_t)front_pid);
            for (NSUInteger i = 0; i < n_recs; i++) recs[i].rankKey = keys[i];
            [recs sortUsingComparator:^NSComparisonResult(SwitchbladeWinRec *a, SwitchbladeWinRec *b) {
                SbWinRankKey ka = a.rankKey, kb = b.rankKey;
                int cmp = sb_win_rank_compare(&ka, &kb);
                if (cmp != 0) return cmp < 0 ? NSOrderedAscending : NSOrderedDescending;
                NSComparisonResult nc = [a.appName localizedCaseInsensitiveCompare:b.appName];
                if (nc != NSOrderedSame) return nc;
                return a.wid < b.wid ? NSOrderedAscending : (a.wid > b.wid ? NSOrderedDescending : NSOrderedSame);
            }];
        }

        // 4. Encode WINS_V1 TSV.
        NSMutableString *out = [NSMutableString stringWithCapacity:4096];
        [out appendString:@"WINS_V1\n"];
        NSUInteger rank = 0;
        for (SwitchbladeWinRec *r in recs) {
            if (rank >= WINS_MAX_ROWS) break;
            NSString *bundle = wins_clean_field(r.bundle, 128);
            NSString *appName = wins_clean_field(r.appName, 128);
            NSString *appPath = wins_clean_field(r.appPath, 512);
            NSString *title = wins_clean_field(r.title, 256);
            if (appName.length == 0 && title.length == 0) continue;
            [out appendFormat:@"WIN\t%u\t%d\t%@\t%@\t%@\t%@\t%u\t%lu\n",
                r.wid, (int)r.pid, bundle, appName, appPath, title, r.flags, (unsigned long)rank];
            rank++;
        }

        return g2_tsv_slot_store(&g_wins_slot, seq, out);
    }
}

// True when w is a real standard window (role AXWindow, subrole empty/AXStandardWindow) and
// not a Desktop AXScrollArea, an AXSheet on a document window, or a bare application element.
static bool wins_is_standard_ax_window(AXUIElementRef w) {
    if (!w) return false;
    NSString *role = g2_ax_copy_nsstring(w, kAXRoleAttribute);
    if (role.length == 0 || ![role isEqualToString:@"AXWindow"]) return false;
    NSString *sub = g2_ax_copy_nsstring(w, kAXSubroleAttribute);
    return (sub.length == 0 || [sub isEqualToString:@"AXStandardWindow"]);
}

static AXUIElementRef wins_find_ax_window_mode(pid_t pid, uint32_t wid, bool exact) {
    if (pid <= 0 || !AXIsProcessTrusted() || (exact && (wid == 0u || wid >= 0x80000000u || !_AXUIElementGetWindow))) return NULL;
    AXUIElementRef app_el = AXUIElementCreateApplication(pid);
    if (!app_el) return NULL;
    AXUIElementSetMessagingTimeout(app_el, 0.15f);
    CFTypeRef arrRef = NULL;
    AXUIElementRef matched = NULL;
    AXUIElementRef first_std = NULL;
    if (AXUIElementCopyAttributeValue(app_el, kAXWindowsAttribute, &arrRef) == kAXErrorSuccess && arrRef) {
        if (CFGetTypeID(arrRef) == CFArrayGetTypeID()) {
            CFArrayRef arr = (CFArrayRef)arrRef;
            CFIndex n = CFArrayGetCount(arr);
            for (CFIndex i = 0; i < n; i++) {
                AXUIElementRef w = (AXUIElementRef)CFArrayGetValueAtIndex(arr, i);
                if (!exact && !first_std && wins_is_standard_ax_window(w)) first_std = (AXUIElementRef)CFRetain(w);
                if (wid > 0u && wid < 0x80000000u && _AXUIElementGetWindow) {
                    CGWindowID cwid = 0u;
                    if (_AXUIElementGetWindow(w, &cwid) == kAXErrorSuccess && (uint32_t)cwid == wid) {
                        matched = (AXUIElementRef)CFRetain(w);
                        break;
                    }
                }
            }
        }
        CFRelease(arrRef);
    }
    if (!matched) matched = sb_win_mac_match_focused_exact(app_el, wid, _AXUIElementGetWindow);
    CFRelease(app_el);
    if (matched) { if (first_std) CFRelease(first_std); return matched; }
    return exact ? NULL : first_std;
}
static AXUIElementRef wins_find_ax_window_exact(pid_t pid, uint32_t wid32) { return wins_find_ax_window_mode(pid, wid32, true); }

static int32_t wins_seq_tag(uint64_t seq) {
    return seq == 0u ? 0 : (int32_t)(((seq - 1u) % 0x7FFFFFFFuLL) + 1u);
}

static uint64_t wins_queue_snapshot(uint64_t target) {
    if (target == 0uLL || switchblade_desktop_live_host(target) != target) return 0uLL;
    uint64_t seq = g2_tsv_slot_next_seq(&g_wins_slot);
    int32_t tag = wins_seq_tag(seq);
    dispatch_async(g_wins_enum_q, ^{
        if (!g2_tsv_slot_is_current(&g_wins_slot, seq)) return;
        if (wins_enumerate_into_slot(seq) || g2_tsv_slot_clear_if_current(&g_wins_slot, seq)) {
            switchblade_desktop_notify_b(target, SWITCHBLADE_MENU_WINDOWS_READY, tag);
        }
    });
    return (uint64_t)tag;
}

static void wins_publish_snapshot(uint64_t target) { (void)wins_queue_snapshot(target); }

uint64_t switchblade_mac_windows_request(uint64_t host) {
    if (host == 0uLL || switchblade_desktop_live_host(host) != host) return 0uLL;
    wins_ensure_init();
    return wins_queue_snapshot(host);
}

uint64_t switchblade_mac_windows_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_wins_slot, buf, cap, false);
}

static void wins_focus_unhide(NSRunningApplication *app) {
    if (app.isHidden) [app unhide];
}
static void wins_focus_raise(AXUIElementRef win) {
    (void)AXUIElementSetAttributeValue(win, kAXMainAttribute, kCFBooleanTrue);
    (void)AXUIElementPerformAction(win, kAXRaiseAction);
}
// Switchblade's panel never activates Switchblade (#74), and macOS may decline an activation asked
// for by an inactive process: Accessibility names the target frontmost first. Launch Services
// reopens the app, which can open a new window or bring another one forward, so it runs only when
// both of those were refused.
static bool wins_focus_activate(NSRunningApplication *app, pid_t pid) {
    if (app.isActive) return false;
    bool ax_activated = false;
    if (AXIsProcessTrusted()) {
        AXUIElementRef app_el = AXUIElementCreateApplication(pid);
        if (app_el) {
            AXUIElementSetMessagingTimeout(app_el, 0.15f);
            ax_activated = (AXUIElementSetAttributeValue(app_el, kAXFrontmostAttribute, kCFBooleanTrue) == kAXErrorSuccess);
            CFRelease(app_el);
        }
    }
    BOOL activated = ax_activated ? NO : [app activateWithOptions:0];
    if (!ax_activated && !activated && !app.isActive && app.bundleURL) {
        NSWorkspaceOpenConfiguration *cfg = [NSWorkspaceOpenConfiguration configuration];
        cfg.activates = YES;
        [[NSWorkspace sharedWorkspace] openApplicationAtURL:app.bundleURL configuration:cfg completionHandler:nil];
    }
    return true;
}

uint64_t switchblade_mac_windows_action(uint64_t host, uint64_t wid, uint64_t pid_u, uint64_t op) {
    wins_ensure_init();
    if (pid_u == 0uLL || pid_u > 0x7FFFFFFFuLL) return 0uLL;
    pid_t pid = (pid_t)pid_u;
    if (pid == getpid()) return 0uLL;
    uint64_t target = switchblade_desktop_live_host(host);
    if (!sb_win_action_can_dispatch(op, wid, AXIsProcessTrusted(), _AXUIElementGetWindow != NULL, target != 0uLL)) {
        return 0uLL;
    }
    uint32_t wid32 = (uint32_t)wid;
    if (sb_win_action_requires_exact(op) && !sb_win_cg_window_alive(pid, wid32)) return 0uLL;

    dispatch_async(g_wins_action_q, ^{
        @autoreleasepool {
            NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
            if (op == SWITCHBLADE_WIN_OP_FOCUS) {
                SbWinFocusMacCtx fctx = {
                    .app = app, .pid = pid, .mru_mu = &g_mru_mu, .mru = &g_mru,
                    .find_exact = wins_find_ax_window_exact, .is_bool_true = wins_ax_is_bool_true,
                    .unhide = wins_focus_unhide, .raise = wins_focus_raise, .activate = wins_focus_activate,
                };
                sb_win_mac_run_focus(&fctx, wid32, AXIsProcessTrusted() && _AXUIElementGetWindow != NULL);
                return;
            }

            sb_win_mac_run_mutation(op, app, pid, wid32, target, wins_find_ax_window_exact,
                                    wins_ax_is_bool_true, wins_publish_snapshot);
        }
    });
    return 1uLL;
}

// --- Window management (macOS #95) -----------------------------------------------------------

// Resolves the process the window commands target: the app frontmost before the panel was summoned.
static pid_t wins_resolve_prev_target_pid(SwitchbladeDesktop *d) {
    pid_t self_pid = getpid();
    pid_t target = 0;
    if (!atomic_load(&d->visible)) {
        NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
        if (front && !front.terminated && front.processIdentifier != self_pid
            && ![front.bundleIdentifier isEqualToString:@"com.apple.loginwindow"]) {
            target = front.processIdentifier;
        }
    } else {
        pthread_mutex_lock(&d->ax_mu);
        target = d->ax.pid;
        pthread_mutex_unlock(&d->ax_mu);
    }
    if (target <= 0 || target == self_pid) {
        target = (pid_t)atomic_load(&d->last_external_pid);
    }
    if (target <= 0 || target == self_pid) return 0;
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:target];
    if (!app || app.terminated) return 0;
    return target;
}

static bool wins_ax_copy_value(AXUIElementRef win, CFStringRef attr, AXValueType type, void *out) {
    CFTypeRef v = NULL;
    bool ok = false;
    if (AXUIElementCopyAttributeValue(win, attr, &v) == kAXErrorSuccess && v) {
        if (CFGetTypeID(v) == AXValueGetTypeID() && AXValueGetType((AXValueRef)v) == type) {
            ok = AXValueGetValue((AXValueRef)v, type, out);
        }
        CFRelease(v);
    }
    return ok;
}

static bool wins_ax_read_frame(AXUIElementRef win, CGPoint *out_pt, CGSize *out_sz) {
    return win && out_pt && out_sz
        && wins_ax_copy_value(win, kAXPositionAttribute, kAXValueCGPointType, out_pt)
        && wins_ax_copy_value(win, kAXSizeAttribute, kAXValueCGSizeType, out_sz);
}

static bool wins_ax_is_settable(AXUIElementRef el, CFStringRef attr) {
    Boolean ok = false;
    return AXUIElementIsAttributeSettable(el, attr, &ok) == kAXErrorSuccess && ok;
}

#define SB_WIN_TARGET_MAC_IMPL
#include "window_target_mac.h"

static uint32_t wins_ax_caps_flags(AXUIElementRef w, bool on_screen, bool hidden) {
    return (on_screen ? 1u : 0u) | (wins_ax_is_bool_true(w, kAXMinimizedAttribute) ? 2u : 0u)
        | (wins_ax_is_bool_true(w, kAXFullScreenAttribute) ? 4u : 0u) | (hidden ? 8u : 0u)
        | (wins_is_standard_ax_window(w) ? 16u : 0u)
        | (wins_ax_is_settable(w, kAXPositionAttribute) ? 32u : 0u)
        | (wins_ax_is_settable(w, kAXSizeAttribute) ? 64u : 0u);
}

static NSDictionary<NSNumber *, NSNumber *> *wins_copy_on_screen_pids(pid_t self_pid) {
    NSMutableDictionary<NSNumber *, NSNumber *> *map = [NSMutableDictionary dictionary];
    CFArrayRef cg = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!cg) return map;
    for (CFIndex i = 0, n = CFArrayGetCount(cg); i < n; i++) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(cg, i);
        NSNumber *layer = info[(NSString *)kCGWindowLayer], *alpha = info[(NSString *)kCGWindowAlpha];
        NSNumber *pidN = info[(NSString *)kCGWindowOwnerPID], *widN = info[(NSString *)kCGWindowNumber];
        if ((layer && layer.intValue != 0) || (alpha && alpha.doubleValue <= 0.0) || !pidN || !widN) continue;
        pid_t p = (pid_t)pidN.intValue;
        uint32_t w = (uint32_t)widN.unsignedIntValue;
        if (p > 0 && p != self_pid && w > 0u && w < 0x80000000u) map[@(w)] = @(p);
    }
    CFRelease(cg);
    return map;
}

static void wins_append_metrics_win(NSMutableString *out, pid_t pid, uint32_t wid, CGPoint pt, CGSize sz, uint32_t caps) {
    [out appendFormat:@"WIN\t%d\t%u\t%.2f\t%.2f\t%.2f\t%.2f\t%u\n",
        (int)pid, wid, (double)pt.x, (double)pt.y, (double)sz.width, (double)sz.height, caps];
}

#include "window_frame_write.h"

static bool wins_apply_frame_strict(pid_t pid, uint32_t wid32, float x, float y, float w, float h) {
    if (!AXIsProcessTrusted()) return false;
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (!app || app.terminated || app.isHidden || app.activationPolicy != NSApplicationActivationPolicyRegular) return false;
    NSNumber *owner = wins_copy_on_screen_pids(getpid())[@(wid32)];
    if (!owner || (pid_t)owner.intValue != pid) return false;
    AXUIElementRef win = wins_find_ax_window_exact(pid, wid32);
    if (!win) return false;
    AXUIElementSetMessagingTimeout(win, 0.15f);
    bool ok = (wins_ax_caps_flags(win, true, false) == (1u | 16u | 32u | 64u)) && wins_ax_write_frame(pid, win, x, y, w, h);
    CFRelease(win);
    return ok;
}

// Request a bounded scan only for a pairing or saved-layout operation.
#include "window_layouts.h"

uint64_t switchblade_mac_window_metrics_read(uint64_t host, uint64_t scan, uint8_t *buf, uint64_t cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!switchblade_desktop_live_host(host) || !d || !buf || cap == 0) return 0uLL;
    uint32_t req_flags = (uint32_t)(scan & (SB_WM_REQ_WIN | SB_WM_REQ_WFRAME));
    bool want_win = (req_flags & SB_WM_REQ_WIN) != 0u;
    SbWinTargetMode target_mode = sb_win_target_mode_for_scan(scan);
    @autoreleasepool {
        NSMutableString *resp = [NSMutableString stringWithCapacity:(req_flags != 0u) ? 4096u : 1024u];
        [resp appendString:@"WINFRAME_V1\n"];
        NSArray<NSScreen *> *screens = NSScreen.screens;
        double primary_h = screens.count > 0 ? (double)screens.firstObject.frame.size.height : (double)CGRectGetHeight(CGDisplayBounds(CGMainDisplayID()));
        [resp appendFormat:@"PRIMARY\t%.2f\n", primary_h];
        for (NSUInteger i = 0; i < screens.count; i++) {
            NSScreen *scr = screens[i];
            NSRect f = scr.frame, v = scr.visibleFrame;
            [resp appendFormat:@"SCR\t%lu\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\n",
                (unsigned long)i, (double)f.origin.x, (double)f.origin.y, (double)f.size.width, (double)f.size.height,
                (double)v.origin.x, (double)v.origin.y, (double)v.size.width, (double)v.size.height, (double)scr.backingScaleFactor];
        }
        if (AXIsProcessTrusted()) {
            pid_t target_pid = wins_resolve_prev_target_pid(d);
            bool got = false;
            if (!atomic_exchange(&g_wins_metrics_busy, true)) {
                SbWinAsyncBox *box = [[SbWinAsyncBox alloc] init];
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                dispatch_async(wins_metrics_queue(), ^{
                    @autoreleasepool {
                        NSMutableString *out = [NSMutableString stringWithCapacity:(req_flags != 0u) ? 4096u : 512u];
                        SbWinTargetHint target_hint = {0};
                        wins_append_target_frame(out, target_pid, want_win, target_mode, &target_hint);
                        if (req_flags == SB_WM_REQ_WFRAME) {
                            wins_append_layout_frames(out);
                        } else if (req_flags != 0u) {
                            wins_append_window_frames(out, req_flags, target_hint.valid ? &target_hint : NULL);
                        }
                        box.text = out;
                        atomic_store(&g_wins_metrics_busy, false);
                        dispatch_semaphore_signal(sem);
                    }
                });
                if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)SB_WFRAME_WAIT_NS)) == 0) {
                    NSString *scan_text = box.text;
                    if (scan_text.length > 0) [resp appendString:scan_text];
                    got = true;
                }
            }
            if (!got && req_flags != 0u) [resp appendString:@"WTRUNC\n"];
        }

        NSData *data = [resp dataUsingEncoding:NSUTF8StringEncoding];
        if (!data || data.length == 0 || (uint64_t)data.length > cap) return 0uLL;
        memcpy(buf, data.bytes, (size_t)data.length);
        return (uint64_t)data.length;
    }
}

uint64_t switchblade_mac_window_set_frame(uint64_t host, uint64_t wid, uint64_t pid_u, float x, float y, float w, float h, uint64_t op) {
    if (!switchblade_desktop_live_host(host) || pid_u == 0uLL || pid_u > 0x7FFFFFFFuLL || (pid_t)pid_u == getpid() || op > 5uLL) return 0uLL;
    wins_ensure_init();
    pid_t pid = (pid_t)pid_u;
    uint32_t wid32 = (uint32_t)wid;
    if (op == 4uLL) {
        if (wid == 0uLL || wid >= 0x80000000uLL || !isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) || w <= 0.0f || h <= 0.0f) return 0uLL;
        if (atomic_exchange(&g_wins_strict_busy, true)) return 0uLL;
        SbWinAsyncBox *box = [[SbWinAsyncBox alloc] init];
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        if (!box || !sem) { atomic_store(&g_wins_strict_busy, false); return 0uLL; }
        dispatch_async(g_wins_action_q, ^{
            @autoreleasepool {
                if (!box.cancelled) {
                    box.ok = wins_apply_frame_strict(pid, wid32, x, y, w, h) ? YES : NO;
                }
                atomic_store(&g_wins_strict_busy, false);
                dispatch_semaphore_signal(sem);
            }
        });
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)SB_WIN_STRICT_WAIT_NS)) != 0) {
            box.cancelled = YES;
            return 0uLL;
        }
        return box.ok ? 1uLL : 0uLL;
    }
    dispatch_async(g_wins_action_q, ^{
        @autoreleasepool {
            if (!AXIsProcessTrusted()) return;
            NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
            if (!app || app.terminated) return;

            SbWinTargetMode mode = sb_win_target_mode_for_op(op);
            AXUIElementRef win = wins_resolve_set_frame_ax_window(pid, wid32, mode);
            if (!win) return;
            AXUIElementSetMessagingTimeout(win, 0.15f);
            if (op == 0uLL || op == 5uLL) {
                if (wins_is_standard_ax_window(win)) {
                    if (wins_ax_is_bool_true(win, kAXFullScreenAttribute)) (void)AXUIElementSetAttributeValue(win, kAXFullScreenAttribute, kCFBooleanFalse);
                    if (wins_ax_is_bool_true(win, kAXMinimizedAttribute)) (void)AXUIElementSetAttributeValue(win, kAXMinimizedAttribute, kCFBooleanFalse);
                }
                (void)wins_ax_write_frame_mode(pid, win, x, y, w, h, false);
            } else {
                bool want = (op == 3uLL) ? !wins_ax_is_bool_true(win, kAXFullScreenAttribute) : (op == 2uLL);
                (void)AXUIElementSetAttributeValue(win, kAXFullScreenAttribute, want ? kCFBooleanTrue : kCFBooleanFalse);
            }
            CFRelease(win);
        }
    });
    return 1uLL;
}
