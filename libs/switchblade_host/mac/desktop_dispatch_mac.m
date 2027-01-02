// Dispatch bridges to Switchblade's macOS host service modules, file-open apps, app lifecycle & URL allowlist
// (libs/switchblade_host/mac/desktop_dispatch_mac.m).
#include "desktop_internal.h"
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <crt_externs.h>
#include <unistd.h>
#include <unicode/utf8.h>

static void on_color_picked(void *ctx, bool picked, uint8_t r, uint8_t g, uint8_t b) {
    SwitchbladeDesktop *d = (SwitchbladeDesktop *)ctx;
    if (!d || desktop_current() != d) return;
    int32_t packed = ((int32_t)r << 16) | ((int32_t)g << 8) | (int32_t)b;
    desktop_post_menu(d, picked ? SWITCHBLADE_MENU_COLOR_PICKED : SWITCHBLADE_MENU_COLOR_CANCELLED, packed);
}

static void on_quicklook_closed(void *ctx) {
    SwitchbladeDesktop *d = (SwitchbladeDesktop *)ctx;
    if (d && desktop_current() == d) desktop_reassert_key(d, true);
}

uint64_t switchblade_mac_quicklook(uint64_t host, const uint8_t *path, uint64_t path_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    NSWindow *win = desktop_window(d);
    if (win) win.level = NSNormalWindowLevel;
    uint64_t ok = gui2_sys_quicklook(path, path_len, !d || d->headless, d, on_quicklook_closed);
    if (!ok && win) win.level = NSStatusWindowLevel;
    return ok;
}

uint64_t switchblade_mac_run_script(uint64_t host, const uint8_t *path, uint64_t path_len, uint64_t mode_code, const uint8_t *arg, uint64_t arg_len, const uint8_t *stdin_text, uint64_t stdin_len, const uint8_t *cwd, uint64_t cwd_len, const uint8_t *sel, uint64_t sel_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    return d ? gui2_scripts_run_async(d, on_async_data_ready, d->headless, path, path_len, mode_code, arg, arg_len, stdin_text, stdin_len, cwd, cwd_len, sel, sel_len) : 0;
}

uint64_t switchblade_mac_read_active_browser_tab(uint64_t host, uint8_t *buf, uint64_t cap) {
    pid_t prev_pid = 0;
    SwitchbladeDesktop *d = desktop_for(host);
    if (d) {
        pthread_mutex_lock(&d->ax_mu);
        prev_pid = d->ax.pid;
        pthread_mutex_unlock(&d->ax_mu);
    }
    return gui2_ctl_read_active_browser_tab(prev_pid, buf, cap);
}

uint64_t switchblade_mac_pick_color(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    return d ? gui2_sys_pick_color(d, on_color_picked, d->headless) : 0;
}

static void on_watch_evict_icon(void *ctx, const uint8_t *path, uint32_t len) {
    SwitchbladeDesktop *d = (SwitchbladeDesktop *)ctx;
    if (!d || desktop_current() != d || d->host == 0) return;
    (void)blood_ui_evict_icon(d->host, path, len);
    if (d->thumbs) (void)switchblade_thumbs_evict(d->thumbs, path, len);
}

static void on_watch_wipe_icons(void *ctx) {
    SwitchbladeDesktop *d = (SwitchbladeDesktop *)ctx;
    if (!d || desktop_current() != d || d->host == 0) return;
    (void)blood_ui_evict_icon(d->host, NULL, 0);
    if (d->thumbs) (void)switchblade_thumbs_evict(d->thumbs, NULL, 0);
}

uint64_t switchblade_mac_watch_start(
    uint64_t host,
    const uint8_t *home, uint64_t home_len,
    const uint8_t *custom_root, uint64_t root_len,
    const uint8_t *cache_path, uint64_t cache_len
) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless) return 0;
    gui2_sys_running_apps_refresh();
    return gui2_watch_start(d, on_async_data_ready, on_watch_evict_icon, on_watch_wipe_icons,
                            home, home_len, custom_root, root_len, cache_path, cache_len, d->headless);
}

static NSString *desktop_canon_path_or_nil(NSString *path) {
    if (!path || path.length == 0) return nil;
    char rpbuf[PATH_MAX];
    const char *fsr = path.fileSystemRepresentation;
    if (fsr && realpath(fsr, rpbuf)) {
        return [NSString stringWithUTF8String:rpbuf];
    }
    return [path stringByStandardizingPath];
}

static NSString *desktop_app_display_name(NSFileManager *fm, NSString *appPath) {
    NSString *disp = [fm displayNameAtPath:appPath];
    if (!disp || disp.length == 0) disp = [appPath lastPathComponent];
    if (disp && disp.length > 4u && [disp.lowercaseString hasSuffix:@".app"]) {
        disp = [disp substringToIndex:(disp.length - 4u)];
    }
    return disp ?: @"";
}

uint64_t switchblade_mac_apps_for_file(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap) {
    if (!path || path_len == 0 || path_len >= PATH_MAX || !out || out_cap == 0) return 0uLL;
    if (memchr(path, 0, (size_t)path_len) != NULL) return 0uLL;
    @autoreleasepool {
        NSString *rawPath = g2_ns_from_utf8(path, path_len);
        if (!rawPath || rawPath.length == 0) return 0uLL;
        NSString *expanded = [rawPath stringByExpandingTildeInPath];
        if (!expanded || expanded.length == 0) return 0uLL;
        NSFileManager *fm = [NSFileManager defaultManager];
        BOOL isDir = NO;
        if (![fm fileExistsAtPath:expanded isDirectory:&isDir]) return 0uLL;
        NSURL *fileURL = [NSURL fileURLWithPath:expanded isDirectory:isDir];
        if (!fileURL) return 0uLL;

        NSWorkspace *ws = [NSWorkspace sharedWorkspace];
        NSURL *defaultURL = [ws URLForApplicationToOpenURL:fileURL];
        NSArray<NSURL *> *allURLs = nil;
        if (@available(macOS 12.0, *)) {
            allURLs = [ws URLsForApplicationsToOpenURL:fileURL];
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            CFArrayRef cfArr = LSCopyApplicationURLsForURL((__bridge CFURLRef)fileURL, kLSRolesAll);
            if (cfArr) allURLs = CFBridgingRelease(cfArr);
#pragma clang diagnostic pop
        }

        NSMutableSet<NSString *> *seen = [NSMutableSet set];
        NSMutableArray<NSDictionary<NSString *, NSString *> *> *others = [NSMutableArray array];
        NSString *defName = nil;
        NSString *defPath = nil;

        if (defaultURL && defaultURL.isFileURL && defaultURL.path.length > 0) {
            NSString *canon = desktop_canon_path_or_nil(defaultURL.path);
            if (canon && canon.length > 0 && [fm fileExistsAtPath:canon]) {
                NSString *cleanName = g2_tsv_field_ns(desktop_app_display_name(fm, canon), 256u);
                NSString *cleanPath = g2_tsv_field_ns(canon, 1024u);
                if (cleanName.length > 0 && cleanPath.length > 0) {
                    [seen addObject:canon];
                    defName = cleanName;
                    defPath = cleanPath;
                }
            }
        }

        for (NSURL *u in allURLs) {
            if (!u.isFileURL || u.path.length == 0) continue;
            NSString *canon = desktop_canon_path_or_nil(u.path);
            if (!canon || canon.length == 0 || [seen containsObject:canon]) continue;
            if (![fm fileExistsAtPath:canon]) continue;
            NSString *cleanName = g2_tsv_field_ns(desktop_app_display_name(fm, canon), 256u);
            NSString *cleanPath = g2_tsv_field_ns(canon, 1024u);
            if (cleanName.length == 0 || cleanPath.length == 0) continue;
            [seen addObject:canon];
            [others addObject:@{ @"name": cleanName, @"path": cleanPath }];
        }

        [others sortUsingComparator:^NSComparisonResult(NSDictionary<NSString *, NSString *> *a, NSDictionary<NSString *, NSString *> *b) {
            NSComparisonResult cmp = [a[@"name"] localizedCaseInsensitiveCompare:b[@"name"]];
            if (cmp != NSOrderedSame) return cmp;
            return [a[@"path"] compare:b[@"path"]];
        }];

        size_t off = 0u;
        uint32_t emitted = 0u;
        const uint32_t maxApps = 64u;
        if (defName && defPath && emitted < maxApps) {
            NSString *row = [NSString stringWithFormat:@"1\t%@\t%@\n", defName, defPath];
            NSData *d = g2_utf8_data_lossy(row);
            if (d.length > 0 && off + (size_t)d.length <= (size_t)out_cap) {
                memcpy(out + off, d.bytes, (size_t)d.length);
                off += (size_t)d.length;
                emitted++;
            }
        }

        for (NSDictionary<NSString *, NSString *> *entry in others) {
            if (emitted >= maxApps) break;
            NSString *row = [NSString stringWithFormat:@"0\t%@\t%@\n", entry[@"name"], entry[@"path"]];
            NSData *d = g2_utf8_data_lossy(row);
            if (d.length == 0) continue;
            if (off + (size_t)d.length > (size_t)out_cap) break;
            memcpy(out + off, d.bytes, (size_t)d.length);
            off += (size_t)d.length;
            emitted++;
        }
        return (uint64_t)off;
    }
}

#ifndef DESKTOP_OPEN_FILE_WAIT_NS
#define DESKTOP_OPEN_FILE_WAIT_NS (5LL * (int64_t)NSEC_PER_SEC)
#endif

uint64_t switchblade_mac_open_file_with(const uint8_t *file_path, uint64_t file_len, const uint8_t *app_path, uint64_t app_len) {
    if (!file_path || file_len == 0 || file_len >= PATH_MAX) return 0uLL;
    if (!app_path || app_len == 0 || app_len >= PATH_MAX) return 0uLL;
    if (memchr(file_path, 0, (size_t)file_len) != NULL || memchr(app_path, 0, (size_t)app_len) != NULL) return 0uLL;
    if (desktop_is_headless()) return 0uLL;
    @autoreleasepool {
        NSString *fRaw = g2_ns_from_utf8(file_path, file_len);
        NSString *aRaw = g2_ns_from_utf8(app_path, app_len);
        if (!fRaw || fRaw.length == 0 || !aRaw || aRaw.length == 0) return 0uLL;
        NSString *fExp = [fRaw stringByExpandingTildeInPath];
        NSString *aExp = [aRaw stringByExpandingTildeInPath];
        if (!fExp || fExp.length == 0 || !aExp || aExp.length == 0) return 0uLL;
        NSFileManager *fm = [NSFileManager defaultManager];
        BOOL fDir = NO;
        BOOL aDir = NO;
        if (![fm fileExistsAtPath:fExp isDirectory:&fDir]) return 0uLL;
        if (![fm fileExistsAtPath:aExp isDirectory:&aDir]) return 0uLL;
        NSURL *fileURL = [NSURL fileURLWithPath:fExp isDirectory:fDir];
        NSURL *appURL = [NSURL fileURLWithPath:aExp isDirectory:aDir];
        if (!fileURL || !appURL) return 0uLL;

        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block _Atomic bool opened = false;
        void (^launchBlock)(void) = ^{
            NSWorkspaceOpenConfiguration *cfg = [NSWorkspaceOpenConfiguration configuration];
            cfg.activates = YES;
            [[NSWorkspace sharedWorkspace] openURLs:@[fileURL]
                               withApplicationAtURL:appURL
                                      configuration:cfg
                                  completionHandler:^(NSRunningApplication * _Nullable app, NSError * _Nullable err) {
                atomic_store_explicit(&opened, app != nil && err == nil, memory_order_release);
                dispatch_semaphore_signal(done);
            }];
        };
        if ([NSThread isMainThread]) {
            launchBlock();
        } else {
            dispatch_async(dispatch_get_main_queue(), launchBlock);
        }
        // LaunchServices runs the completion handler on a background queue; bound the wait so a
        // stalled launch cannot block the caller indefinitely.
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, DESKTOP_OPEN_FILE_WAIT_NS)) != 0) {
            return 0uLL;
        }
        return atomic_load_explicit(&opened, memory_order_acquire) ? 1uLL : 0uLL;
    }
}

static void desktop_launch_app_url(NSURL *url) {
    if (!url) return;
    NSWorkspaceOpenConfiguration *cfg = [NSWorkspaceOpenConfiguration configuration];
    cfg.activates = YES;
    [[NSWorkspace sharedWorkspace] openApplicationAtURL:url
                                          configuration:cfg
                                      completionHandler:^(NSRunningApplication * _Nullable app, NSError * _Nullable err) {
        (void)app;
        (void)err;
    }];
}

#ifndef DESKTOP_RESTART_WAIT_MS
#define DESKTOP_RESTART_WAIT_MS 60000u
#endif
#ifndef DESKTOP_RESTART_FAST_MS
#define DESKTOP_RESTART_FAST_MS 4000u
#endif

// Poll without holding a worker thread while an app finishes quitting (e.g. a Save dialog).
static void desktop_restart_poll(NSArray<NSRunningApplication *> *toWait, NSURL *relaunchURL,
                                 NSString *appName, uint32_t elapsed_ms) {
    bool alive = false;
    for (NSRunningApplication *ra in toWait) {
        pid_t pid = ra.processIdentifier;
        bool gone = [ra isTerminated] || (pid > 0 && kill(pid, 0) != 0 && errno == ESRCH);
        if (!gone) {
            alive = true;
            break;
        }
    }
    if (!alive) {
        dispatch_async(dispatch_get_main_queue(), ^{
            desktop_launch_app_url(relaunchURL);
        });
        return;
    }
    if (elapsed_ms >= DESKTOP_RESTART_WAIT_MS) {
        SwitchbladeDesktop *d = desktop_current();
        if (d && !d->headless) {
            NSString *label = appName.length > 0 ? appName : @"App";
            NSString *msg = [NSString stringWithFormat:@"Restart timed out: %@ is still running", label];
            const char *utf8 = msg.UTF8String;
            if (utf8) {
                (void)switchblade_mac_ai_toast(d->host, (const uint8_t *)utf8, (uint64_t)strlen(utf8), 4000uLL);
            }
        }
        return;
    }
    uint32_t step_ms = elapsed_ms < DESKTOP_RESTART_FAST_MS ? 50u : 250u;
    if (elapsed_ms + step_ms > DESKTOP_RESTART_WAIT_MS) step_ms = DESKTOP_RESTART_WAIT_MS - elapsed_ms;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)step_ms * (int64_t)NSEC_PER_MSEC),
                   dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        @autoreleasepool {
            desktop_restart_poll(toWait, relaunchURL, appName, elapsed_ms + step_ms);
        }
    });
}

// True when pid owns at least one visible, normal-layer window on the current Space.
// Uses CGWindowListCopyWindowInfo metadata only (no Screen Recording or Accessibility prompt).
static bool desktop_pid_has_visible_window(pid_t pid) {
    if (pid <= 0) return false;
    CFArrayRef wins = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (!wins) return false;
    bool found = false;
    CFIndex cnt = CFArrayGetCount(wins);
    for (CFIndex i = 0; i < cnt; i++) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(wins, i);
        NSNumber *layer = info[(NSString *)kCGWindowLayer];
        if (layer && layer.intValue != 0) continue;
        NSNumber *alpha = info[(NSString *)kCGWindowAlpha];
        if (alpha && alpha.doubleValue <= 0.0) continue;
        NSNumber *pidNum = info[(NSString *)kCGWindowOwnerPID];
        if (!pidNum || (pid_t)pidNum.intValue != pid) continue;
        NSDictionary *boundsDict = info[(NSString *)kCGWindowBounds];
        CGRect bounds = CGRectZero;
        if (boundsDict && CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)boundsDict, &bounds)) {
            if (bounds.size.width < 48.0 || bounds.size.height < 36.0) continue;
        }
        found = true;
        break;
    }
    CFRelease(wins);
    return found;
}

int64_t switchblade_mac_app_lifecycle(const uint8_t *path_or_bid, uint64_t len, uint64_t op) {
    if (!path_or_bid || len == 0 || len >= 2048) return 0;
    if (op < SWITCHBLADE_APP_OP_QUIT || op > SWITCHBLADE_APP_OP_HIDE_IF_FRONTMOST) return 0;
    if (desktop_is_headless()) return 0;

    @autoreleasepool {
        NSString *raw = g2_ns_from_utf8(path_or_bid, len);
        if (!raw) return 0;
        NSString *spec = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (spec.length == 0) return 0;

        // The main loop owns one foreground request. Retain the actual instances: a new
        // launch at the same path (or reuse of a pid) is not the process we asked to quit.
        static NSArray<NSRunningApplication *> *quitting;
        static NSString *quitSpec;
        if (op == SWITCHBLADE_APP_OP_QUIT_STATUS) {
            if (![quitSpec isEqualToString:spec] || !quitting.count) return 0;
            for (NSRunningApplication *ra in quitting) {
                if (!ra.terminated) return 1;
            }
            quitting = nil;
            quitSpec = nil;
            gui2_sys_running_apps_refresh();
            return 2;
        }
        bool tracked = op == SWITCHBLADE_APP_OP_TRACK_QUIT || op == SWITCHBLADE_APP_OP_TRACK_FORCE_QUIT;
        pid_t self_pid = getpid();
        NSString *selfBundleId = [[NSBundle mainBundle] bundleIdentifier];
        NSString *selfCanonPath = desktop_canon_path_or_nil([[NSBundle mainBundle] bundlePath]);

        bool isPath = [spec hasPrefix:@"/"] || [spec hasSuffix:@".app"];
        NSString *targetCanonPath = isPath ? desktop_canon_path_or_nil(spec) : nil;
        NSString *targetBid = nil;
        NSURL *appURL = nil;

        if (isPath) {
            if ([[NSFileManager defaultManager] fileExistsAtPath:spec]) {
                appURL = [NSURL fileURLWithPath:spec];
            } else if (targetCanonPath && [[NSFileManager defaultManager] fileExistsAtPath:targetCanonPath]) {
                appURL = [NSURL fileURLWithPath:targetCanonPath];
            }
            NSBundle *bundle = [NSBundle bundleWithPath:(targetCanonPath ?: spec)];
            if (!bundle && appURL) bundle = [NSBundle bundleWithURL:appURL];
            if (bundle.bundleIdentifier.length > 0) targetBid = bundle.bundleIdentifier;
        } else {
            targetBid = spec;
            appURL = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:spec];
            if (appURL.path.length > 0) targetCanonPath = desktop_canon_path_or_nil(appURL.path);
        }

        if (selfCanonPath.length > 0 && targetCanonPath.length > 0 && [selfCanonPath isEqualToString:targetCanonPath]) {
            return 0;
        }
        if (selfBundleId.length > 0 && targetBid.length > 0 && [selfBundleId isEqualToString:targetBid]) {
            return 0;
        }

        if (op == SWITCHBLADE_APP_OP_HIDE_IF_FRONTMOST) {
            NSRunningApplication *front = [NSWorkspace sharedWorkspace].frontmostApplication;
            if (!front || front.terminated || front.hidden) return 0;
            pid_t fpid = front.processIdentifier;
            if (fpid <= 0 || fpid == self_pid) return 0;
            bool hit = false;
            if (isPath && front.bundleURL.path.length > 0) {
                NSString *frontPath = front.bundleURL.path;
                if ([frontPath isEqualToString:spec] || (targetCanonPath && [frontPath isEqualToString:targetCanonPath])) {
                    hit = true;
                } else if (targetCanonPath) {
                    NSString *frontCanon = desktop_canon_path_or_nil(frontPath);
                    if (frontCanon && [frontCanon isEqualToString:targetCanonPath]) hit = true;
                }
            }
            if (!hit && targetBid.length > 0 && front.bundleIdentifier.length > 0 &&
                [front.bundleIdentifier isEqualToString:targetBid]) {
                hit = true;
            }
            if (!hit || !desktop_pid_has_visible_window(fpid)) return 0;
            // -[NSRunningApplication hide] is asynchronous and can return NO on macOS 27 even
            // when the app hides; the target is already frontmost with a visible window, so do
            // not return 0 and immediately re-activate it.
            (void)[front hide];
            return 1;
        }

        NSMutableArray<NSRunningApplication *> *matched = [NSMutableArray array];
        NSMutableSet<NSNumber *> *seenPids = [NSMutableSet set];

        void (^considerApp)(NSRunningApplication *) = ^(NSRunningApplication *ra) {
            if (!ra || ra.terminated) return;
            // An installed copy with the same bundle id is not the selected application.
            if (tracked && isPath && ![ra.bundleURL.path isEqualToString:spec] &&
                ![desktop_canon_path_or_nil(ra.bundleURL.path) isEqualToString:targetCanonPath]) return;
            pid_t pid = ra.processIdentifier;
            if (pid <= 0 || pid == self_pid) return;
            NSNumber *key = @(pid);
            if ([seenPids containsObject:key]) return;
            [seenPids addObject:key];
            [matched addObject:ra];
        };

        if (targetBid.length > 0) {
            for (NSRunningApplication *ra in [NSRunningApplication runningApplicationsWithBundleIdentifier:targetBid]) {
                considerApp(ra);
            }
        }
        for (NSRunningApplication *ra in [NSWorkspace sharedWorkspace].runningApplications) {
            if (ra.terminated || ra.processIdentifier <= 0 || ra.processIdentifier == self_pid) continue;
            bool hit = false;
            if (targetBid.length > 0 && ra.bundleIdentifier.length > 0 && [ra.bundleIdentifier isEqualToString:targetBid]) {
                hit = true;
            } else if (isPath && ra.bundleURL.path.length > 0) {
                NSString *raPath = ra.bundleURL.path;
                if ([raPath isEqualToString:spec] || (targetCanonPath && [raPath isEqualToString:targetCanonPath])) {
                    hit = true;
                } else if (targetCanonPath) {
                    NSString *raCanon = desktop_canon_path_or_nil(raPath);
                    if (raCanon && [raCanon isEqualToString:targetCanonPath]) hit = true;
                }
            }
            if (hit) considerApp(ra);
        }

        if (!appURL && matched.count > 0) {
            appURL = matched.firstObject.bundleURL;
        }

        if (tracked) {
            quitting = nil;
            quitSpec = nil;
            if (!matched.count) {
                gui2_sys_running_apps_refresh();
                return 3;
            }
            bool refused = false;
            for (NSRunningApplication *ra in matched) {
                BOOL accepted = op == SWITCHBLADE_APP_OP_TRACK_FORCE_QUIT ? [ra forceTerminate] : [ra terminate];
                if (!accepted && !ra.terminated) refused = true;
            }
            if (refused) return -1;
            quitting = [matched copy];
            quitSpec = [spec copy];
            return 1;
        }

        if (op == SWITCHBLADE_APP_OP_QUIT) {
            int64_t acted = 0;
            for (NSRunningApplication *ra in matched) {
                if ([ra terminate]) acted = 1;
            }
            if (acted) gui2_sys_running_apps_refresh();
            return acted;
        }

        if (op == SWITCHBLADE_APP_OP_FORCE_QUIT) {
            int64_t acted = 0;
            for (NSRunningApplication *ra in matched) {
                if ([ra forceTerminate]) acted = 1;
            }
            if (acted) gui2_sys_running_apps_refresh();
            return acted;
        }

        if (op == SWITCHBLADE_APP_OP_HIDE) {
            int64_t acted = 0;
            for (NSRunningApplication *ra in matched) {
                if ([ra hide] || ra.hidden) acted = 1;
            }
            return acted;
        }

        if (op == SWITCHBLADE_APP_OP_UNHIDE) {
            int64_t acted = 0;
            for (NSRunningApplication *ra in matched) {
                if (!ra.hidden || [ra unhide]) acted = 1;
            }
            return acted;
        }

        if (op == SWITCHBLADE_APP_OP_RESTART) {
            if (!appURL) return 0;
            if (matched.count == 0) {
                desktop_launch_app_url(appURL);
                return 1;
            }
            int64_t signaled = 0;
            for (NSRunningApplication *ra in matched) {
                if ([ra terminate]) signaled = 1;
            }
            if (!signaled) return 0;
            NSArray<NSRunningApplication *> *toWait = [matched copy];
            NSURL *relaunchURL = appURL;
            NSString *appName = relaunchURL.lastPathComponent.stringByDeletingPathExtension;
            dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
                @autoreleasepool {
                    desktop_restart_poll(toWait, relaunchURL, appName, 0u);
                }
            });
            return 1;
        }

        return 0;
    }
}

uint64_t switchblade_mac_open_url(const uint8_t *url, uint64_t url_len) {
    if (!url || url_len == 0 || url_len >= 4096) return 0;
    @autoreleasepool {
        NSString *s = g2_ns_from_utf8(url, url_len);
        if (!s || s.length == 0) return 0;
        NSURL *u = [NSURL URLWithString:s];
        if (!u || !u.scheme) return 0;
        NSString *scheme = u.scheme.lowercaseString;
        if (scheme.length == 0 || scheme.length > 64) return 0;
        bool denied = [scheme isEqualToString:@"file"] ||
                      [scheme isEqualToString:@"javascript"] ||
                      [scheme isEqualToString:@"data"] ||
                      [scheme isEqualToString:@"vbscript"] ||
                      [scheme isEqualToString:@"ssh"] ||
                      [scheme isEqualToString:@"sftp"] ||
                      [scheme isEqualToString:@"ftp"] ||
                      [scheme isEqualToString:@"telnet"] ||
                      [scheme isEqualToString:@"smb"] ||
                      [scheme isEqualToString:@"afp"] ||
                      [scheme isEqualToString:@"nfs"] ||
                      [scheme isEqualToString:@"vnc"] ||
                      [scheme isEqualToString:@"rdp"] ||
                      [scheme isEqualToString:@"jar"] ||
                      [scheme isEqualToString:@"blob"] ||
                      [scheme isEqualToString:@"about"];
        if (denied) return 0;
        NSWorkspace *ws = [NSWorkspace sharedWorkspace];
        // Return 0 without calling openURL: when no app handles opencode:// so macOS
        // does not show its "no application set to open the URL" dialog (#1169).
        if ([scheme isEqualToString:@"opencode"] && ![ws URLForApplicationToOpenURL:u]) {
            return 0;
        }
        return [ws openURL:u] ? 1uLL : 0uLL;
    }
}


void parse_headless_argv(SwitchbladeDesktop *d) {
    int argc = *_NSGetArgc();
    char **argv = *_NSGetArgv();
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--headless-render") == 0 && i + 1 < argc) {
            d->headless = true;
            i++;
        } else if (strcmp(argv[i], "--headless-daemon") == 0) {
            d->headless = true;
            d->headless_daemon = true;
        } else if (strcmp(argv[i], "--headless-query") == 0 && i + 1 < argc) {
            d->headless_query = argv[++i];
        } else if (strcmp(argv[i], "--headless-downs") == 0 && i + 1 < argc) {
            d->headless_down_steps = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--headless-pin") == 0) {
            d->headless_pin = true;
        } else if (strcmp(argv[i], "--headless-ticks") == 0 && i + 1 < argc) {
            d->has_headless_ticks = true;
            d->headless_ticks = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--headless-actions") == 0) {
            d->headless_actions = true;
        } else if (strcmp(argv[i], "--headless-actions-query") == 0 && i + 1 < argc) {
            d->headless_actions = true;
            d->headless_actions_query = argv[++i];
        }
    }
}

uint64_t switchblade_mac_headless_step(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !d->headless || d->headless_daemon || d->host == 0) return 0;

    int step = d->script_step++;
    const char *q = d->headless_query ? d->headless_query : "";
    int qlen = (int)strlen(q);
    int downs = (d->headless_down_steps > 0) ? d->headless_down_steps : 0;
    int pin_n = d->headless_pin ? 1 : 0;
    int act_n = d->headless_actions ? 1 : 0;
    const char *aq = d->headless_actions_query ? d->headless_actions_query : "";
    int aqlen = act_n ? (int)strlen(aq) : 0;
    int ticks = (d->has_headless_ticks && d->headless_ticks >= 0) ? d->headless_ticks : 36;
    int pre = qlen + downs + pin_n;

    uint32_t kind = SWITCHBLADE_EV_QUIT;
    uint32_t mods = 0u;
    int32_t a = 0, b = 0;

    if (step < qlen || (step >= pre + act_n && step < pre + act_n + aqlen)) {
        // Script offsets count UTF-8 bytes; each text event carries one Unicode scalar.
        int base = step < qlen ? 0 : pre + act_n;
        int offset = step - base;
        const char *text = step < qlen ? q : aq;
        int length = step < qlen ? qlen : aqlen;
        UChar32 ch;
        U8_NEXT_OR_FFFD(text, offset, length, ch);
        d->script_step = base + offset;
        if (ch == ' ') {
            kind = SWITCHBLADE_EV_KEY;
            a = 32;
            b = 49;
        } else {
            kind = SWITCHBLADE_EV_TEXT;
            b = (int32_t)ch;
        }
    } else if (step < qlen + downs) {
        kind = SWITCHBLADE_EV_KEY;
        a = 0xF701; // KEY_DOWN in libs/ui
        b = 125;
    } else if (pin_n && step == qlen + downs) {
        kind = SWITCHBLADE_EV_KEY;
        mods = 1u;
        a = 'p';
    } else if (act_n && step == pre) {
        kind = SWITCHBLADE_EV_KEY;
        mods = 1u;
        a = 'k';
    } else if (step < pre + act_n + aqlen + ticks) {
        kind = SWITCHBLADE_EV_TICK;
        if (step < pre + act_n + aqlen + 2) a = SWITCHBLADE_TICK_ANIMATION;
    } else {
        kind = SWITCHBLADE_EV_QUIT;
    }

    return blood_ui_post_event(d->host, kind, mods, a, b);
}
