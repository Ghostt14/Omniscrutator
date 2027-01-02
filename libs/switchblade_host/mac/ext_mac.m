// Tier 0 Extension Host Services (libs/switchblade_host/mac/ext_mac.m):
// - Safe O_NOFOLLOW manifest reader rejecting symlinks, world-writable files, and AppTranslocation.
// - Fast (< 2 ms) SecStaticCode bundle verification (kSecCSDoNotValidateResources + quarantine gate).
// - Deterministic executable discovery across <App>.app/Contents/{MacOS,Helpers} and augmented PATH.
// - Asynchronous direct-argv runner (zero /bin/sh -c!) feeding SWITCHBLADE_MENU_SCRIPT_DONE.
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#define EXT_MANIFEST_MAX    (256u * 1024u)
#define EXT_PATH_MAX        4096u
#define EXT_MAX_ARGS        64u
#define EXT_ARGV_TIMEOUT_S  15.0
#define EXT_NET_TIMEOUT_S   120.0
#define EXT_GIF_TIMEOUT_S   600.0
#define EXT_OSA_TIMEOUT_S   2.5

static bool ext_stat_owner_safe(const struct stat *st) {
    if (!st) return false;
    uid_t uid = getuid();
    gid_t gid = getgid();
    if (st->st_uid != uid && st->st_uid != 0) return false;
    if ((st->st_mode & S_IWOTH) != 0) return false;
    if ((st->st_mode & S_IWGRP) != 0 && st->st_gid != gid && st->st_gid != 0) return false;
    return true;
}

uint64_t switchblade_mac_ext_read_manifest(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap) {
    if (!path || path_len == 0 || path_len >= EXT_PATH_MAX || !out || out_cap == 0) return 0;
    @autoreleasepool {
        NSString *p = g2_ns_from_utf8(path, path_len);
        if (g2_path_has_translocation(p)) return 0;
        const char *fs = p.fileSystemRepresentation;
        if (!fs || g2_path_is_dataless(fs)) return 0;
        G2DatalessGuard dl = g2_dataless_enter();
        int fd = open(fs, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) { g2_dataless_leave(dl); return 0; }
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || g2_flags_dataless(st.st_flags) || !ext_stat_owner_safe(&st)) {
            close(fd);
            g2_dataless_leave(dl);
            return 0;
        }
        if (st.st_size <= 0 || (uint64_t)st.st_size > EXT_MANIFEST_MAX || (uint64_t)st.st_size > out_cap) {
            close(fd);
            g2_dataless_leave(dl);
            return 0;
        }
        size_t want = (size_t)st.st_size;
        size_t got = 0;
        while (got < want) {
            ssize_t r = read(fd, out + got, want - got);
            if (r < 0) {
                if (errno == EINTR) continue;
                close(fd);
                g2_dataless_leave(dl);
                return 0;
            }
            if (r == 0) break;
            got += (size_t)r;
        }
        close(fd);
        g2_dataless_leave(dl);
        if (got == 0) return 0;
        NSString *valid = [[NSString alloc] initWithBytes:out length:got encoding:NSUTF8StringEncoding];
        if (!valid) return 0;
        return (uint64_t)got;
    }
}

uint64_t switchblade_mac_ext_verify_app_bundle(const uint8_t *app_path, uint64_t app_len) {
    if (!app_path || app_len == 0 || app_len >= EXT_PATH_MAX) return 0;
    @autoreleasepool {
        NSString *p = g2_ns_from_utf8(app_path, app_len);
        if (g2_path_has_translocation(p)) return 0;
        const char *fs = p.fileSystemRepresentation;
        if (!fs) return 0;
        struct stat st;
        if (lstat(fs, &st) != 0 || !S_ISDIR(st.st_mode) || !ext_stat_owner_safe(&st)) return 0;
        NSURL *url = [NSURL fileURLWithPath:p isDirectory:YES];
        SecStaticCodeRef code = NULL;
        OSStatus cs = SecStaticCodeCreateWithPath((__bridge CFURLRef)url, kSecCSDefaultFlags, &code);
        if (cs != errSecSuccess || !code) {
            if (code) CFRelease(code);
            return 0;
        }
        OSStatus vs = SecStaticCodeCheckValidity(code, kSecCSDoNotValidateResources, NULL);
        if (vs != errSecSuccess) {
            CFRelease(code);
            return 0;
        }
        ssize_t qlen = getxattr(fs, "com.apple.quarantine", NULL, 0, 0, XATTR_NOFOLLOW);
        if (qlen >= 0) {
            NSString *team = g2_seccode_team_id(code);
            NSString *self_team = g2_running_team_id();
            bool trusted_team = [team isEqualToString:@"5NZ4Q7NXJ4"] ||
                                (self_team.length > 0 && [team isEqualToString:self_team]);
            if (!trusted_team) {
                CFRelease(code);
                return 0;
            }
        }
        CFRelease(code);
        return 1;
    }
}

static bool ext_is_exec_file(NSString *path) {
    if (!path || path.length == 0) return false;
    const char *fs = path.fileSystemRepresentation;
    struct stat st;
    return fs && stat(fs, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0022) == 0 && ext_stat_owner_safe(&st) && access(fs, X_OK) == 0;
}

static NSArray<NSString *> *ext_search_dirs(void) {
    NSMutableOrderedSet<NSString *> *dirs = [NSMutableOrderedSet orderedSet];
    NSString *env_path = NSProcessInfo.processInfo.environment[@"PATH"];
    if (env_path.length > 0) {
        for (NSString *part in [env_path componentsSeparatedByString:@":"]) {
            if (part.length > 0) [dirs addObject:part];
        }
    }
    NSString *home = NSHomeDirectory();
    if (home.length > 0) {
        [dirs addObject:[home stringByAppendingPathComponent:@"bin"]];
        [dirs addObject:[home stringByAppendingPathComponent:@".local/bin"]];
        [dirs addObject:[home stringByAppendingPathComponent:@".cargo/bin"]];
        [dirs addObject:[home stringByAppendingPathComponent:@".bun/bin"]];
    }
    // A custom Homebrew prefix (Intel /usr/local, Apple-silicon /opt/homebrew, or a manual one) is not
    // always on LaunchServices' minimal PATH, so honour HOMEBREW_PREFIX before the stock guesses.
    NSString *brew_prefix = NSProcessInfo.processInfo.environment[@"HOMEBREW_PREFIX"];
    if (brew_prefix.length > 0) {
        [dirs addObject:[brew_prefix stringByAppendingPathComponent:@"bin"]];
        [dirs addObject:[brew_prefix stringByAppendingPathComponent:@"sbin"]];
    }
    [dirs addObject:@"/opt/homebrew/bin"];
    [dirs addObject:@"/opt/homebrew/sbin"];
    [dirs addObject:@"/usr/local/bin"];
    [dirs addObject:@"/usr/local/sbin"];
    [dirs addObject:@"/usr/bin"];
    [dirs addObject:@"/usr/sbin"];
    [dirs addObject:@"/bin"];
    [dirs addObject:@"/sbin"];
    return dirs.array;
}

NSString *ext_augmented_path_string(void) {
    return [[ext_search_dirs() copy] componentsJoinedByString:@":"];
}

static NSString *ext_resolve_exec(NSString *bin, NSString *app_path) {
    if (!bin || bin.length == 0 || bin.length >= 1024) return nil;
    if ([bin containsString:@"/"]) {
        NSString *cand = [bin hasPrefix:@"~/"] ? [bin stringByExpandingTildeInPath] : bin;
        return ext_is_exec_file(cand) ? cand : nil;
    }
    if ([bin isEqualToString:@"."] || [bin isEqualToString:@".."]) return nil;
    if (app_path && app_path.length > 0) {
        NSString *m1 = [[app_path stringByAppendingPathComponent:@"Contents/MacOS"] stringByAppendingPathComponent:bin];
        if (ext_is_exec_file(m1)) return m1;
        NSString *m2 = [[app_path stringByAppendingPathComponent:@"Contents/Helpers"] stringByAppendingPathComponent:bin];
        if (ext_is_exec_file(m2)) return m2;
    }
    for (NSString *dir in ext_search_dirs()) {
        NSString *cand = [dir stringByAppendingPathComponent:bin];
        if (ext_is_exec_file(cand)) return cand;
    }
    return nil;
}

uint64_t switchblade_mac_ext_check_exec(
    const uint8_t *bin, uint64_t bin_len,
    const uint8_t *app_path, uint64_t app_len,
    uint8_t *resolved_out, uint64_t out_cap
) {
    if (!bin || bin_len == 0 || bin_len >= 1024) return 0;
    @autoreleasepool {
        NSString *b = g2_ns_from_utf8(bin, bin_len);
        NSString *a = (app_path && app_len > 0 && app_len < EXT_PATH_MAX) ? g2_ns_from_utf8(app_path, app_len) : nil;
        NSString *found = ext_resolve_exec(b, a);
        if (!found) return 0;
        if (!resolved_out || out_cap == 0) return 1;
        return g2_copy_utf8_out(found, resolved_out, out_cap, false);
    }
}

static NSArray<NSString *> *ext_parse_argv_nul(const uint8_t *buf, uint64_t len) {
    if (!buf || len == 0) return nil;
    NSMutableArray<NSString *> *items = [NSMutableArray array];
    uint64_t start = 0;
    for (uint64_t i = 0; i <= len; i++) {
        if (i == len || buf[i] == 0) {
            if (i == len && start == len) break;
            uint64_t seg_len = i - start;
            NSString *s = seg_len == 0 ? @"" : g2_ns_from_utf8(buf + start, seg_len);
            if (!s) return nil;
            [items addObject:s];
            if (items.count >= EXT_MAX_ARGS) break;
            start = i + 1;
        }
    }
    return items.count > 0 ? items : nil;
}

// The resolved executable determines the wall-clock budget for a direct-argv run.
// Let networkQuality converge at its own pace. Older releases don't know -M; even where
// supported, cutting off a slow link at 30 seconds can yield an incomplete measurement.
static double ext_timeout_for_exe(NSString *exe_path) {
    NSString *exe_name = exe_path.lastPathComponent;
    if ([exe_name isEqualToString:@"networkQuality"] || [exe_name isEqualToString:@"speedtest"]) return EXT_NET_TIMEOUT_S;
    if ([exe_path isEqualToString:@"/usr/bin/osascript"]) return EXT_OSA_TIMEOUT_S;
    return EXT_ARGV_TIMEOUT_S;
}

uint64_t switchblade_mac_ext_run_argv(
    uint64_t host,
    const uint8_t *tag, uint64_t tag_len,
    const uint8_t *argv_nul, uint64_t argv_len,
    uint64_t mode_code,
    const uint8_t *stdin_text, uint64_t stdin_len,
    const uint8_t *cwd, uint64_t cwd_len,
    const uint8_t *sel, uint64_t sel_len,
    const uint8_t *app_path, uint64_t app_len
) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h || tag_len == 0 || tag_len >= 512 || argv_len == 0 || argv_len > GUI2_SUBTASK_ENV_MAX || cwd_len >= EXT_PATH_MAX) return 0;
    NSString *tag_str = g2_ns_from_utf8(tag, tag_len);
    NSArray<NSString *> *argv = ext_parse_argv_nul(argv_nul, argv_len);
    if (!tag_str || !argv || argv.count == 0 || argv[0].length == 0) return 0;
    NSString *app_str = (app_path && app_len > 0 && app_len < EXT_PATH_MAX) ? g2_ns_from_utf8(app_path, app_len) : nil;
    size_t s_cap = sel ? g2_utf8_floor(sel, (size_t)sel_len, GUI2_SUBTASK_ENV_MAX) : 0;
    size_t in_cap = stdin_text ? g2_utf8_floor(stdin_text, (size_t)stdin_len, GUI2_SUBTASK_STDIN_MAX) : 0;
    NSString *sel_str = s_cap > 0 ? g2_ns_from_utf8(sel, s_cap) : nil;
    NSString *cwd_str = cwd_len > 0 ? g2_ns_from_utf8(cwd, cwd_len) : nil;
    NSData *in_data = (stdin_text && in_cap > 0) ? [NSData dataWithBytes:stdin_text length:in_cap] : nil;

    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0);
        queue = dispatch_queue_create("com.anomaly.switchblade.ext_argv", attr);
    });
    dispatch_async(queue, ^{
        @autoreleasepool {
            NSString *exe_path = ext_resolve_exec(argv[0], app_str);
            if (!exe_path) {
                NSString *msg = [NSString stringWithFormat:@"Command not found: %@", argv[0]];
                gui2_scripts_push_result_record(tag_str, GUI2_SUBTASK_EXIT_NOT_FOUND, mode_code, msg);
                switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_SCRIPT_DONE);
                return;
            }
            NSMutableDictionary<NSString *, NSString *> *extra = [NSMutableDictionary dictionaryWithCapacity:8];
            if (sel_str.length > 0) extra[@"SWITCHBLADE_SELECTION"] = sel_str;
            NSArray<NSString *> *tail = argv.count > 1 ? [argv subarrayWithRange:NSMakeRange(1, argv.count - 1)] : @[];
            Gui2Progress progress = nil;
            if ([tag_str hasPrefix:@"speedtest:"]) {
                progress = ^(NSString *lines) {
                    gui2_scripts_push_progress(tag_str, mode_code, lines);
                    switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_SCRIPT_DONE);
                };
                // -c only prints a final document. New tools accept --json but
                // omit it from normal help. Probe option parsing with help only;
                // older releases redraw human-readable rates on a terminal.
                if ([exe_path isEqualToString:@"/usr/bin/networkQuality"] && [tail isEqualToArray:@[@"-c"]]) {
                    int status = -1;
                    NSString *help = gui2_subtask_run_blocking(exe_path, @[@"--json", @"-h"], nil, nil, nil, nil, 1, &status);
                    tail = status == 0 && [help hasPrefix:@"USAGE:"] ? @[@"--json"] : @[];
                }
                extra[@"PYTHONUNBUFFERED"] = @"1";
                extra[@"LC_ALL"] = @"C";
                extra[@"LANG"] = @"C";
                extra[@"NO_COLOR"] = @"1";
                extra[@"TERM"] = @"dumb";
            }
            extra[@"PATH"] = ext_augmented_path_string();
            int code = 0;
            // GIF downloads and encodes need minutes; every other run keeps its executable's budget.
            double budget = [tag_str hasPrefix:@"gif:"] ? EXT_GIF_TIMEOUT_S : ext_timeout_for_exe(exe_path);
            NSString *text = gui2_subtask_run_streaming(exe_path, tail, in_data, cwd_str, nil, extra, progress, budget, &code);
            gui2_scripts_push_result_record(tag_str, code, mode_code, text);
            switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_SCRIPT_DONE);
        }
    });
    return 1;
}
