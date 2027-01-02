// Async macOS screen capture (region or active window) to a private 0600 PNG for Ask AI (#748).
// Included by sys_media_mac.m; reuses /usr/sbin/screencapture like Screen OCR without touching clipboard.
#pragma once
#include "desktop_internal.h"

static char g_sc_buf[4096];
static G2TsvSlot g_sc_slot = G2_TSV_SLOT_INIT(g_sc_buf, false);
static atomic_bool g_sc_busy = false;

// Resolves the app that was frontmost before the Switchblade panel was summoned (main thread).
static pid_t sc_resolve_target_pid(SwitchbladeDesktop *d) {
    pid_t self_pid = getpid();
    pid_t target = 0;
    pthread_mutex_lock(&d->ax_mu);
    target = d->ax.pid;
    pthread_mutex_unlock(&d->ax_mu);
    if (target <= 0 || target == self_pid) {
        target = (pid_t)atomic_load(&d->last_external_pid);
    }
    if (target <= 0 || target == self_pid) {
        NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
        if (front && !front.terminated && front.processIdentifier != self_pid) {
            target = front.processIdentifier;
        }
    }
    if (target <= 0 || target == self_pid) return 0;
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:target];
    if (!app || app.terminated || [app.bundleIdentifier isEqualToString:@"com.apple.loginwindow"]) {
        return 0;
    }
    return target;
}

// Finds the topmost on-screen normal-layer window owned by target_pid (never Switchblade itself).
static uint32_t sc_find_window_id(pid_t target_pid) {
    pid_t self_pid = getpid();
    if (target_pid <= 0 || target_pid == self_pid) return 0u;
    CFArrayRef list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!list) return 0u;
    uint32_t found = 0u;
    CFIndex count = CFArrayGetCount(list);
    for (CFIndex i = 0; i < count; i++) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(list, i);
        NSNumber *pid_n = info[(NSString *)kCGWindowOwnerPID];
        NSNumber *layer_n = info[(NSString *)kCGWindowLayer];
        NSNumber *wid_n = info[(NSString *)kCGWindowNumber];
        NSNumber *alpha_n = info[(NSString *)kCGWindowAlpha];
        if (!pid_n || !layer_n || !wid_n) continue;
        if ((pid_t)pid_n.intValue != target_pid || layer_n.intValue != 0) continue;
        if (alpha_n && alpha_n.doubleValue <= 0.01) continue;
        CFDictionaryRef bounds_ref = (__bridge CFDictionaryRef)info[(NSString *)kCGWindowBounds];
        CGRect bounds = CGRectZero;
        if (!bounds_ref || !CGRectMakeWithDictionaryRepresentation(bounds_ref, &bounds)) continue;
        if (bounds.size.width < 3.0 || bounds.size.height < 3.0) continue;
        uint32_t wid = wid_n.unsignedIntValue;
        if (wid > 0u) { found = wid; break; }
    }
    CFRelease(list);
    return found;
}

static void sc_finish(uint64_t h, uint64_t seq, NSString *rec) {
    (void)g2_tsv_slot_store(&g_sc_slot, seq, rec);
    atomic_store(&g_sc_busy, false);
    switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_SCREEN_CAPTURE_READY);
}

static uint64_t sc_capture_start(uint64_t host, uint64_t mode, const uint8_t *dir, uint64_t dir_len) {
    uint64_t h = switchblade_desktop_live_host(host);
    SwitchbladeDesktop *d = desktop_for(h);
    if (!h || !d || d->headless || switchblade_desktop_is_headless()) return 0;
    if (!dir || dir_len == 0 || dir_len >= 4096 || mode > 1u) return 0;
    if (atomic_exchange(&g_sc_busy, true)) return 0;
    NSString *dir_str = nil;
    pid_t target_pid = 0;
    @autoreleasepool {
        dir_str = g2_ns_from_utf8(dir, dir_len);
        if (mode == 1u) target_pid = sc_resolve_target_pid(d);
    }
    if (!dir_str || dir_str.length == 0) {
        atomic_store(&g_sc_busy, false);
        return 0;
    }
    uint64_t seq = g2_tsv_slot_next_seq(&g_sc_slot);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            NSFileManager *fm = [NSFileManager defaultManager];
            NSDictionary *attrs = @{ NSFilePosixPermissions: @(0700) };
            if (![fm createDirectoryAtPath:dir_str withIntermediateDirectories:YES attributes:attrs error:nil]) {
                sc_finish(h, seq, @"ERROR\tCouldn't create temporary capture folder");
                return;
            }
            const char *dir_fs = dir_str.fileSystemRepresentation;
            if (dir_fs) (void)chmod(dir_fs, 0700);
            NSString *name = [NSString stringWithFormat:@"capture-%d-%llu.png",
                              (int)getpid(), (unsigned long long)seq];
            NSString *out_path = [dir_str stringByAppendingPathComponent:name];
            const char *out_fs = out_path.fileSystemRepresentation;
            if (!out_fs) {
                sc_finish(h, seq, @"ERROR\tCouldn't create temporary capture file");
                return;
            }
            (void)unlink(out_fs);
            // Let the hidden launcher panel finish ordering out before capturing.
            usleep(120000);

            NSArray<NSString *> *args = nil;
            if (mode == 1u) {
                uint32_t wid = sc_find_window_id(target_pid);
                if (wid == 0u) {
                    sc_finish(h, seq, @"ERROR\tNo active window to capture");
                    return;
                }
                args = @[ @"-l", [NSString stringWithFormat:@"%u", wid], @"-o", @"-x", @"-t", @"png", out_path ];
            } else {
                args = @[ @"-i", @"-x", @"-t", @"png", out_path ];
            }

            NSTask *task = [[NSTask alloc] init];
            task.executableURL = [NSURL fileURLWithPath:@"/usr/sbin/screencapture"];
            task.arguments = args;
            NSError *err = nil;
            int status = -1;
            if ([task launchAndReturnError:&err]) {
                [task waitUntilExit];
                status = task.terminationStatus;
            }
            struct stat st;
            bool ok = (status == 0 && lstat(out_fs, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0);
            NSString *rec = nil;
            if (ok) {
                (void)chmod(out_fs, 0600);
                rec = [@"OK\t" stringByAppendingString:out_path];
            } else {
                (void)unlink(out_fs);
                if (status == -1) {
                    rec = @"ERROR\tCouldn't start screen capture";
                } else if (mode == 1u) {
                    rec = @"ERROR\tCouldn't capture active window (check Screen Recording permission)";
                } else {
                    rec = @"CANCEL\n";
                }
            }
            sc_finish(h, seq, rec);
        }
    });
    return 1;
}
