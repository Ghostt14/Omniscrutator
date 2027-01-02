// macOS uninstall review. A single-use plan stays on the serial worker. Blood
// sends back only the scan ID, strategy and checked indices, never paths or argv.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#include <dirent.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

#define UNINSTALL_MAX_BYTES    (128u * 1024u)
#define UNINSTALL_MAX_ITEMS    128u
#define UNINSTALL_SIZE_MAX_ENT 40000u
#define UNINSTALL_SIZE_MAX_NS         120000000uLL // 120 ms per item cap
#define UNINSTALL_MAX_UUID_CONTAINERS 256u
#define UNINSTALL_MAX_CONTAINER_META  (64 * 1024)

static char      g_uninstall_buf[UNINSTALL_MAX_BYTES];
static G2TsvSlot g_uninstall_slot = G2_TSV_SLOT_INIT(g_uninstall_buf, true);

static dispatch_queue_t g_uninstall_q = NULL;
static pthread_once_t   g_uninstall_once = PTHREAD_ONCE_INIT;
static mach_timebase_info_data_t g_uninstall_tb;

static void uninstall_init_once(void) {
    g_uninstall_q = g2_serial_queue("switchblade.uninstall", QOS_CLASS_USER_INITIATED);
    if (mach_timebase_info(&g_uninstall_tb) != KERN_SUCCESS || g_uninstall_tb.numer == 0 || g_uninstall_tb.denom == 0) {
        g_uninstall_tb.numer = 1;
        g_uninstall_tb.denom = 1;
    }
}

static void uninstall_ensure_init(void) {
    pthread_once(&g_uninstall_once, uninstall_init_once);
}

static uint64_t uninstall_now_ns(void) {
    return mach_absolute_time() * g_uninstall_tb.numer / g_uninstall_tb.denom;
}

typedef struct {
    const char *subdir;
    const char *label;
    bool        check_byhost;   // also scan ByHost/ subdirectory (Preferences)
} UninstallDirSpec;

static const UninstallDirSpec kUninstallDirs[] = {
    { "Application Support",     "App Support", false },
    { "Caches",                  "Caches", false },
    { "Preferences",             "Preferences", true },
    { "Saved Application State", "Saved State", false },
    { "Containers",              "Containers", false },
    { "HTTPStorages",            "HTTP Storage", false },
    { "WebKit",                  "WebKit", false },
    { "Logs",                    "Logs", false },
    { "Cookies",                 "Cookies", false },
    { "Application Scripts",     "App Scripts", false },
    { "LaunchAgents",            "Launch Agents", false },
};

// Do not infer ownership from a display name, a shared group or a bundle prefix.
static bool uninstall_matches_bundle_id(NSString *name, NSString *bid, NSString *folder) {
    if (bid.length < 5 || ![bid containsString:@"."] || [folder isEqual:@"Group Containers"]) return false;
    if ([folder isEqual:@"Preferences/ByHost"]) {
        NSString *prefix = [bid stringByAppendingString:@"."];
        return [name hasPrefix:prefix] && [name hasSuffix:@".plist"] && name.length == prefix.length + 42 &&
            [[NSUUID alloc] initWithUUIDString:[name substringWithRange:NSMakeRange(prefix.length, 36)]] != nil;
    }
    NSString *suffix = @{@"Preferences": @".plist", @"Saved Application State": @".savedState",
                         @"Cookies": @".binarycookies"}[folder] ?: @"";
    return [name isEqual:[bid stringByAppendingString:suffix]];
}

static bool uninstall_is_self_bundle(NSString *path, NSString *bundleId) {
    NSString *selfBid = [[NSBundle mainBundle] bundleIdentifier].lowercaseString;
    NSString *bid = bundleId.lowercaseString;
    if (bid.length > 0) {
        if ((selfBid.length > 0 && [bid isEqualToString:selfBid])
            || [bid isEqualToString:@"anomaly.switchblade"]
            || [bid hasPrefix:@"anomaly.switchblade."]
            || [bid isEqualToString:@"com.anomaly.switchblade"]
            || [bid hasPrefix:@"com.anomaly.switchblade."]
            || [bid isEqualToString:@"com.kitlangton.switchblade"]
            || [bid hasPrefix:@"com.kitlangton.switchblade."]) {
            return true;
        }
    }
    NSString *lowPath = path.lowercaseString;
    return [lowPath hasSuffix:@"/switchblade.app"] || [lowPath hasSuffix:@"/switchblade dev.app"];
}

static bool uninstall_path_has_traversal(NSString *path) {
    if (path.length == 0 || ![path hasPrefix:@"/"] || [path rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location != NSNotFound) return true;
    for (NSString *comp in [path pathComponents]) {
        if ([comp isEqualToString:@".."]) return true;
    }
    return false;
}

// Validates whether `appPath` is a user-removable `.app` bundle (outside SIP/system roots and not self).
static bool uninstall_is_removable_app_path(NSString *appPath) {
    if (uninstall_path_has_traversal(appPath)) return false;
    NSString *stdPath = [appPath stringByStandardizingPath];
    if (uninstall_path_has_traversal(stdPath)) return false;
    NSString *low = stdPath.lowercaseString;
    // Reject non-apps and apps nested inside another .app (e.g. Xcode's Contents/Applications).
    if (![low hasSuffix:@".app"] || [low containsString:@".app/"]) return false;
    if ([low hasPrefix:@"/system/"] || [low isEqualToString:@"/system"]
        || [low hasPrefix:@"/usr/"] || [low hasPrefix:@"/bin/"] || [low hasPrefix:@"/sbin/"]
        || [low hasPrefix:@"/library/apple/"] || [low hasPrefix:@"/cores/"]) {
        return false;
    }
    if (uninstall_is_self_bundle(stdPath, nil)) return false;
    return true;
}

// Defense-in-depth validator checked before ANY path is passed to trashItemAtURL:.
// Accepts only:
//   1. A removable `.app` bundle outside system roots, OR
//   2. A direct child (or ByHost child for Preferences) inside one of the allowlisted ~/Library subdirs.
static bool uninstall_path_is_allowed_for_trash(NSString *path, NSString *homeDir) {
    if (uninstall_path_has_traversal(path) || homeDir.length < 2) return false;
    NSString *stdPath = [path stringByStandardizingPath];
    if (uninstall_path_has_traversal(stdPath)) return false;
    if (uninstall_is_removable_app_path(stdPath)) return true;

    NSString *libRoot = [[homeDir stringByStandardizingPath] stringByAppendingPathComponent:@"Library"];
    for (size_t i = 0; i < sizeof(kUninstallDirs) / sizeof(kUninstallDirs[0]); i++) {
        NSString *sub = [libRoot stringByAppendingPathComponent:[NSString stringWithUTF8String:kUninstallDirs[i].subdir]];
        NSString *prefix = [sub stringByAppendingString:@"/"];
        if (![stdPath hasPrefix:prefix]) continue;
        NSString *rel = [stdPath substringFromIndex:prefix.length];
        if (rel.length == 0 || [rel isEqualToString:@"."]) return false;
        NSArray<NSString *> *parts = [rel pathComponents];
        if (parts.count == 1 && ![parts[0] isEqualToString:@"/"]) return true;
        if (kUninstallDirs[i].check_byhost && parts.count == 2
            && [parts[0] isEqualToString:@"ByHost"] && parts[1].length > 0 && ![parts[1] isEqualToString:@"/"]) {
            return true;
        }
        return false;
    }
    return false;
}

// Bounded, symlink-safe recursive byte size calculation using lstat (never follows symlinks).
// Sets *partial whenever any entry is skipped and *stopped once the entry or time budget runs out.
static uint64_t uninstall_calc_size_rec(const char *path, uint32_t *entries, uint32_t max_entries,
                                        uint64_t deadline_ns, int depth, bool *partial, bool *stopped) {
    if (!path || *stopped) return 0uLL;
    if (depth > 24) { *partial = true; return 0uLL; }
    if (*entries >= max_entries || (((*entries) & 255u) == 0u && uninstall_now_ns() >= deadline_ns)) {
        *partial = true;
        *stopped = true;
        return 0uLL;
    }
    struct stat st;
    if (lstat(path, &st) != 0) { *partial = true; return 0uLL; }
    (*entries)++;
    if (S_ISLNK(st.st_mode)) return (uint64_t)(st.st_size > 0 ? st.st_size : 0);
    if (!S_ISDIR(st.st_mode)) return (uint64_t)(st.st_size > 0 ? st.st_size : 0);
    if (g2_flags_dataless(st.st_flags)) { *partial = true; return 0uLL; }

    DIR *dir = opendir(path);
    if (!dir) { *partial = true; return 0uLL; }
    uint64_t total = 0uLL;
    char child[PATH_MAX];
    size_t plen = strlen(path);
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno != 0) *partial = true;
            break;
        }
        if (de->d_name[0] == '.' && (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0'))) {
            continue;
        }
        if (*stopped || *entries >= max_entries) { *partial = true; *stopped = true; break; }
        int n = snprintf(child, sizeof(child), "%s/%s", plen > 1 && path[plen - 1] == '/' ? "" : path, de->d_name);
        if (plen > 1 && path[plen - 1] == '/') {
            n = snprintf(child, sizeof(child), "%s%s", path, de->d_name);
        }
        if (n <= 0 || (size_t)n >= sizeof(child)) { *partial = true; continue; }
        total += uninstall_calc_size_rec(child, entries, max_entries, deadline_ns, depth + 1, partial, stopped);
    }
    closedir(dir);
    return total;
}

static uint64_t uninstall_path_size_bytes_limited(NSString *path, uint32_t max_entries, uint64_t max_ns, bool *out_partial) {
    bool partial = false;
    bool stopped = false;
    const char *cpath = path.fileSystemRepresentation;
    uint64_t total = 0uLL;
    if (cpath) {
        uint32_t entries = 0u;
        uint64_t deadline = uninstall_now_ns() + max_ns;
        G2DatalessGuard dl = g2_dataless_enter();
        total = uninstall_calc_size_rec(cpath, &entries, max_entries, deadline, 0, &partial, &stopped);
        g2_dataless_leave(dl);
    }
    if (out_partial) *out_partial = partial;
    return total;
}


static NSString *uninstall_display_path(NSString *fullPath, NSString *homeDir) {
    NSString *h = [homeDir stringByStandardizingPath];
    if (h.length > 1 && [fullPath hasPrefix:[h stringByAppendingString:@"/"]]) {
        return [@"~" stringByAppendingString:[fullPath substringFromIndex:h.length]];
    }
    return fullPath;
}

// Compare a path against realpath() output in canonical NFD: on APFS,
// fileSystemRepresentation decomposes accents while realpath() preserves
// the bytes stored on disk (for example NFC "Café Notes.app").
static bool uninstall_same_canonical_path(NSString *path, const char *resolved) {
    if (!path.length || !resolved || !resolved[0]) return false;
    NSString *real = [NSFileManager.defaultManager stringWithFileSystemRepresentation:resolved length:strlen(resolved)];
    if (!real.length) return false;
    return [path.decomposedStringWithCanonicalMapping isEqualToString:real.decomposedStringWithCanonicalMapping];
}

// Refuse symlinked parents as well as leaf links. Bind every row to the
// filesystem object seen at review, not an unrelated replacement at that path.
static NSString *uninstall_identity(NSString *path) {
    struct stat st;
    char resolved[PATH_MAX];
    if (uninstall_path_has_traversal(path) || !realpath(path.fileSystemRepresentation, resolved) ||
        !uninstall_same_canonical_path(path, resolved) ||
        lstat(path.fileSystemRepresentation, &st) || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) return nil;
    return [NSString stringWithFormat:@"%d:%llu:%lld:%ld:%lld:%ld:%lld:%ld", st.st_dev, (unsigned long long)st.st_ino,
            (long long)st.st_birthtimespec.tv_sec, st.st_birthtimespec.tv_nsec,
            (long long)st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec,
            (long long)st.st_ctimespec.tv_sec, st.st_ctimespec.tv_nsec];
}

static bool uninstall_identifier(id value) {
    if (![value isKindOfClass:NSString.class] || [value length] < 5 || [value length] > 200) return false;
    return [value rangeOfString:@"^[A-Za-z0-9-]+(\\.[A-Za-z0-9-]+)+$"
                         options:NSRegularExpressionSearch].location == 0;
}

static NSDictionary *uninstall_plist(NSString *path) {
    struct stat st;
    if (!uninstall_identity(path) || lstat(path.fileSystemRepresentation, &st) || !S_ISREG(st.st_mode) ||
        st.st_size > 2 * 1024 * 1024) return nil;
    return [NSDictionary dictionaryWithContentsOfFile:path];
}

// Resolve the canonical Info.plist path for a standard macOS app package
// (Contents/Info.plist) or a wrapped iOS app from the App Store
// (WrappedBundle -> Wrapper/<Name>.app/Info.plist). Fails closed on any
// symlink escape, traversal, or non-regular Info.plist.
static NSString *uninstall_info_plist_path(NSString *app, bool *out_wrapped) {
    if (out_wrapped) *out_wrapped = false;
    struct stat st;
    if (!uninstall_identity(app) || lstat(app.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode)) return nil;

    NSString *contents = [app stringByAppendingPathComponent:@"Contents"];
    if (lstat(contents.fileSystemRepresentation, &st) == 0) {
        if (!S_ISDIR(st.st_mode)) return nil;
        NSString *info = [contents stringByAppendingPathComponent:@"Info.plist"];
        if (!uninstall_identity(info) || lstat(info.fileSystemRepresentation, &st) != 0 || !S_ISREG(st.st_mode)) return nil;
        return info;
    }
    if (errno != ENOENT) return nil;

    NSString *wrapper = [app stringByAppendingPathComponent:@"Wrapper"];
    if (!uninstall_identity(wrapper) || lstat(wrapper.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode)) return nil;

    NSString *link = [app stringByAppendingPathComponent:@"WrappedBundle"];
    if (lstat(link.fileSystemRepresentation, &st) != 0 || !S_ISLNK(st.st_mode)) return nil;
    NSString *dest = [NSFileManager.defaultManager destinationOfSymbolicLinkAtPath:link error:nil];
    if (!dest.length || [dest hasPrefix:@"/"] || [dest.pathComponents containsObject:@".."]) return nil;

    char resolved[PATH_MAX];
    if (!realpath(link.fileSystemRepresentation, resolved)) return nil;
    NSString *target = [NSFileManager.defaultManager stringWithFileSystemRepresentation:resolved length:strlen(resolved)];
    NSString *targetNorm = target.decomposedStringWithCanonicalMapping;
    NSString *wrapPrefix = [wrapper.decomposedStringWithCanonicalMapping stringByAppendingString:@"/"];
    if (!targetNorm.length || ![targetNorm hasPrefix:wrapPrefix]) return nil;
    NSString *rel = [targetNorm substringFromIndex:wrapPrefix.length];
    if (!rel.length || [rel hasPrefix:@"."] || [rel containsString:@"/"]) return nil;
    if (![target.lowercaseString hasSuffix:@".app"] ||
        lstat(target.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode)) return nil;

    NSString *info = [target stringByAppendingPathComponent:@"Info.plist"];
    if (!uninstall_identity(info) || lstat(info.fileSystemRepresentation, &st) != 0 || !S_ISREG(st.st_mode)) return nil;
    if (out_wrapped) *out_wrapped = true;
    return info;
}

static NSString *uninstall_bundle_id(NSString *app) {
    NSString *info = uninstall_info_plist_path(app, NULL);
    if (!info) return nil;
    NSString *bid = uninstall_plist(info)[@"CFBundleIdentifier"];
    return uninstall_identifier(bid) && !uninstall_is_self_bundle(app, bid) ? bid : nil;
}

// Wrapped iOS apps keep sandbox data under ~/Library/Containers/<UUID>/.
// Match only a real UUID directory whose non-symlink, bounded metadata plist
// records the exact app identifier.
static bool uninstall_container_matches_id(NSString *path, NSString *name, NSString *bid) {
    if (!uninstall_identifier(bid) || name.length != 36 || ![[NSUUID alloc] initWithUUIDString:name]) return false;
    struct stat st;
    if (!uninstall_identity(path) || lstat(path.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    NSString *meta = [path stringByAppendingPathComponent:@".com.apple.containermanagerd.metadata.plist"];
    if (!uninstall_identity(meta) || lstat(meta.fileSystemRepresentation, &st) != 0 ||
        !S_ISREG(st.st_mode) || st.st_size > UNINSTALL_MAX_CONTAINER_META) return false;
    NSDictionary *plist = [NSDictionary dictionaryWithContentsOfFile:meta];
    id ident = plist[@"MCMMetadataIdentifier"];
    return [ident isKindOfClass:NSString.class] && [ident isEqualToString:bid];
}

static bool uninstall_is_app_store_app(NSString *app) {
    struct stat st;
    NSString *receipt = [app stringByAppendingPathComponent:@"Contents/_MASReceipt/receipt"];
    NSString *meta = [app stringByAppendingPathComponent:@"Wrapper/iTunesMetadata.plist"];
    return (lstat(receipt.fileSystemRepresentation, &st) == 0 && S_ISREG(st.st_mode)) ||
           (lstat(meta.fileSystemRepresentation, &st) == 0 && S_ISREG(st.st_mode));
}

static bool uninstall_is_permission_error(NSError *err) {
    NSError *cur = err;
    for (int depth = 0; cur && depth < 8; depth++, cur = cur.userInfo[NSUnderlyingErrorKey]) {
        if ([cur.domain isEqual:NSCocoaErrorDomain] && cur.code == NSFileWriteNoPermissionError) return true;
        if ([cur.domain isEqual:NSPOSIXErrorDomain] && (cur.code == EACCES || cur.code == EPERM)) return true;
        if ([cur.domain isEqual:NSOSStatusErrorDomain] && (cur.code == -5000 || cur.code == -54)) return true;
    }
    return false;
}

static NSString *uninstall_app_permission_message(NSString *app) {
    if (uninstall_is_app_store_app(app))
        return @"App Store apps can’t be removed here. Remove this app in Finder.";
    struct stat st;
    if (lstat(app.fileSystemRepresentation, &st) == 0 && st.st_uid == 0 && geteuid() != 0)
        return @"This app is owned by an administrator. Remove it in Finder.";
    return @"Permission denied for this app. Remove it in Finder.";
}

// Moving a directory into Trash updates its parent entry, so both the app
// directory and its parent must be writable (App Store apps are root:wheel 0755).
static bool uninstall_app_is_writable(NSString *app) {
    NSString *parent = app.stringByDeletingLastPathComponent;
    if (access(app.fileSystemRepresentation, W_OK) != 0 && (errno == EACCES || errno == EPERM)) return false;
    if (access(parent.fileSystemRepresentation, W_OK) != 0 && (errno == EACCES || errno == EPERM)) return false;
    return true;
}

// Only user LaunchAgents. SMAppService cannot unregister another developer's
// embedded services. Never edit system databases or boot out a job by label.
static NSString *uninstall_agent_kind(NSDictionary *plist, NSString *filename, NSString *app, NSString *bid) {
    NSString *label = plist[@"Label"];
    if (!uninstall_identifier(label) || ![filename isEqual:[label stringByAppendingString:@".plist"]] ||
        !([label isEqual:bid] || [label hasPrefix:[bid stringByAppendingString:@"."]])) return nil;
    NSArray *args = plist[@"ProgramArguments"];
    if (args && ![args isKindOfClass:NSArray.class]) return nil;
    NSString *exe = plist[@"Program"] ?: args.firstObject;
    struct stat st;
    if (![exe isKindOfClass:NSString.class] || (args.count && ![args.firstObject isEqual:exe]) ||
        ![exe hasPrefix:[app stringByAppendingString:@"/Contents/"]] ||
        !uninstall_identity(exe) || lstat(exe.fileSystemRepresentation, &st) || !S_ISREG(st.st_mode) ||
        ![NSFileManager.defaultManager isExecutableFileAtPath:exe]) return nil;
    return [plist[@"RunAtLoad"] isEqual:@YES] ? @"Login item" : @"Background item";
}

#include "uninstall_cask.h"

@interface SBUninstallPlan : NSObject
@property uint64_t scan;
@property(copy) NSString *app;
@property(copy) NSString *bid;
@property(copy) NSString *infoPath;
@property(copy) NSString *infoIdentity;
@property bool wrapped;
@property(copy) NSArray<NSRunningApplication *> *running;
@property(copy) NSDictionary *brew;
@property(strong) NSMutableArray<NSDictionary *> *rows;
@end
@implementation SBUninstallPlan
@end

static SBUninstallPlan *uninstall_plan; // accessed only on g_uninstall_q

static void uninstall_add_in(SBUninstallPlan *plan, NSString *home, NSString *kind, NSString *path, NSDictionary *agent) {
    if (plan.rows.count >= UNINSTALL_MAX_ITEMS || !uninstall_path_is_allowed_for_trash(path, home)) return;
    NSString *identity = uninstall_identity(path);
    if (!identity) return;
    bool partial = false;
    uint64_t bytes = uninstall_path_size_bytes_limited(path, UNINSTALL_SIZE_MAX_ENT, UNINSTALL_SIZE_MAX_NS, &partial);
    [plan.rows addObject:@{@"kind":kind, @"path":path, @"identity":identity, @"agent":agent ?: @{},
                           @"bytes":@(bytes), @"partial":@(partial)}];
}

static void uninstall_scan_folder_in(SBUninstallPlan *plan, NSString *home, NSString *folder, NSString *kind) {
    NSString *dir = [[home stringByAppendingPathComponent:@"Library"] stringByAppendingPathComponent:folder];
    if (!uninstall_identity(dir)) return;
    bool agents = [folder isEqual:@"LaunchAgents"];
    bool containers = [folder isEqual:@"Containers"];
    bool matchedDirect = false;
    NSArray<NSString *> *names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil];
    for (NSString *name in names) {
        if (plan.rows.count == UNINSTALL_MAX_ITEMS) break;
        NSString *path = [dir stringByAppendingPathComponent:name];
        if (agents) {
            if (![name hasPrefix:plan.bid] || ![name hasSuffix:@".plist"]) continue;
            NSDictionary *agent = uninstall_plist(path);
            NSString *type = uninstall_agent_kind(agent, name, plan.app, plan.bid);
            if (type) uninstall_add_in(plan, home, type, path, agent);
        } else if (uninstall_matches_bundle_id(name, plan.bid, folder)) {
            uninstall_add_in(plan, home, kind, path, nil);
            matchedDirect = true;
        }
    }
    if (containers && plan.wrapped && !matchedDirect && plan.rows.count < UNINSTALL_MAX_ITEMS) {
        uint32_t checked = 0;
        for (NSString *name in names) {
            if (name.length != 36 || ![[NSUUID alloc] initWithUUIDString:name]) continue;
            if (checked++ >= UNINSTALL_MAX_UUID_CONTAINERS) break;
            NSString *path = [dir stringByAppendingPathComponent:name];
            if (uninstall_container_matches_id(path, name, plan.bid)) {
                uninstall_add_in(plan, home, kind, path, nil);
                break;
            }
        }
    }
}

static NSArray<NSRunningApplication *> *uninstall_running(NSString *bid) {
    NSMutableArray *live = [NSMutableArray array];
    for (NSRunningApplication *ra in [NSRunningApplication runningApplicationsWithBundleIdentifier:bid]) {
        if (!ra.terminated) [live addObject:ra];
    }
    return live;
}

// Called only on the serial worker, after confirmation and preflight. A bundle
// ID alone cannot authorize quitting a second copy or a newly launched process.
static NSString *uninstall_quit(SBUninstallPlan *p, NSArray<NSRunningApplication *> *live, NSTimeInterval timeout) {
    NSRunningApplication *target = p.running.firstObject;
    if (!live.count) {
        for (NSRunningApplication *app in p.running) {
            if (!app.terminated) return @"Couldn’t verify the app exited. Scan again.";
        }
        return @"";
    }
    if (p.running.count != 1 || live.count != 1 || ![target isEqual:live.firstObject] ||
        ![target.bundleIdentifier isEqual:p.bid] || ![target.bundleURL.path isEqual:p.app]) {
        return @"The running app changed or another copy is open. Scan again.";
    }
    // Normal Quit lets the app present its own Save/Cancel UI. A successful
    // request does not imply exit. Never escalate or retry after a timeout.
    if (![target terminate]) return @"Couldn’t request Quit. Save your work, quit the app and scan again.";
    NSTimeInterval deadline = NSProcessInfo.processInfo.systemUptime + timeout;
    while (NSProcessInfo.processInfo.systemUptime < deadline) {
        if (target.terminated) return @"";
        [NSThread sleepForTimeInterval:0.1];
    }
    return @"Quit was cancelled or timed out. Save your work and scan again.";
}

static bool uninstall_shared(NSString *app, NSString *bid) {
    for (NSURL *url in [NSWorkspace.sharedWorkspace URLsForApplicationsWithBundleIdentifier:bid]) {
        if (![url.path isEqual:app] && [NSFileManager.defaultManager fileExistsAtPath:url.path]) return true;
    }
    return false;
}

static NSString *uninstall_scan_in(NSString *app, uint64_t scan, NSString *home) {
    uninstall_plan = nil;
    NSString *err = [NSString stringWithFormat:@"UNINSTALL_SCAN_V2\t%llu\nERROR\tCouldn’t verify this app or its installer.\n", scan];
    bool wrapped = false;
    NSString *infoPath = uninstall_info_plist_path(app, &wrapped);
    NSString *bid = infoPath ? uninstall_bundle_id(app) : nil;
    if (!bid || !uninstall_identity(app)) return err;
    NSDictionary *brew = uninstall_cask(app);
    if (!brew) return [NSString stringWithFormat:@"UNINSTALL_SCAN_V2\t%llu\nERROR\tAmbiguous Homebrew install. Check the cask in Terminal.\n", scan];
    SBUninstallPlan *p = [SBUninstallPlan new];
    p.scan = scan;
    p.app = app;
    p.bid = bid;
    p.infoPath = infoPath;
    p.infoIdentity = uninstall_identity(infoPath);
    p.wrapped = wrapped;
    if (!p.infoIdentity) return err;
    p.running = uninstall_running(bid);
    p.brew = brew;
    p.rows = [NSMutableArray array];
    uninstall_add_in(p, home, @"Application", app, nil);
    if (!p.rows.count) return err;
    // Never offer shared Library data if another registered copy has the same ID.
    bool shared = uninstall_shared(app, bid);
    if (!shared) {
        for (size_t i = 0; i < sizeof(kUninstallDirs) / sizeof(kUninstallDirs[0]); i++) {
            NSString *folder = [NSString stringWithUTF8String:kUninstallDirs[i].subdir];
            NSString *label = [NSString stringWithUTF8String:kUninstallDirs[i].label];
            uninstall_scan_folder_in(p, home, folder, label);
            if (kUninstallDirs[i].check_byhost) uninstall_scan_folder_in(p, home, @"Preferences/ByHost", label);
        }
    }
    NSMutableString *out = [NSMutableString stringWithFormat:@"UNINSTALL_SCAN_V2\t%llu\nMETA\t%@\t%d\t%@\t%d\t%d\n",
        scan, bid, p.running.count > 0, brew[@"full_token"] ?: @"-", [brew[@"zap"] boolValue], shared];
    for (NSDictionary *row in p.rows) {
        [out appendFormat:@"ITEM\t%@\t%@\t%@\t%d\t%d\n", row[@"kind"], row[@"bytes"],
            uninstall_display_path(row[@"path"], home), [row[@"agent"] count] != 0, [row[@"partial"] boolValue]];
    }
    if ([out lengthOfBytesUsingEncoding:NSUTF8StringEncoding] >= UNINSTALL_MAX_BYTES) return err;
    uninstall_plan = p;
    return out;
}

static NSString *uninstall_scan(NSString *app, uint64_t scan) {
    return uninstall_scan_in(app, scan, NSHomeDirectory());
}

uint64_t switchblade_mac_uninstall_scan(uint64_t host, const uint8_t *app_path, uint64_t app_path_len) {
    if (!app_path || !app_path_len || app_path_len > 2048 || switchblade_desktop_is_headless()) return 0;
    uninstall_ensure_init();
    uint64_t target = switchblade_desktop_live_host(host);
    NSString *app = [[NSString alloc] initWithBytes:app_path length:app_path_len encoding:NSUTF8StringEncoding];
    if (!target || !uninstall_is_removable_app_path(app)) return 0;
    uint64_t seq = g2_tsv_slot_next_seq(&g_uninstall_slot);
    dispatch_async(g_uninstall_q, ^{
        @autoreleasepool {
            if (g2_tsv_slot_store(&g_uninstall_slot, seq, uninstall_scan(app, seq)))
                switchblade_desktop_notify_host(target, SWITCHBLADE_MENU_UNINSTALL_SCAN_READY);
        }
    });
    return seq;
}

uint64_t switchblade_mac_uninstall_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_uninstall_slot, buf, cap, false);
}

static bool uninstall_unchanged(NSDictionary *row, SBUninstallPlan *plan) {
    NSString *path = row[@"path"];
    if (!uninstall_path_is_allowed_for_trash(path, NSHomeDirectory()) ||
        ![row[@"identity"] isEqual:uninstall_identity(path)]) return false;
    if (![row[@"agent"] count]) return true;
    NSDictionary *agent = uninstall_plist(path);
    return [row[@"agent"] isEqual:agent] &&
        [row[@"kind"] isEqual:uninstall_agent_kind(agent, path.lastPathComponent, plan.app, plan.bid)];
}

static NSIndexSet *uninstall_selection(SBUninstallPlan *p, NSString *payload, NSString **strategy) {
    NSArray<NSString *> *fields = [payload componentsSeparatedByString:@"\t"];
    if (!p || fields.count < 3 || ![fields[0] isEqual:@(p.scan).stringValue]) return nil;
    NSMutableIndexSet *selected = [NSMutableIndexSet indexSet];
    for (NSUInteger i = 2; i < fields.count; i++) {
        NSUInteger idx = fields[i].integerValue;
        if (idx >= p.rows.count || ![fields[i] isEqual:@(idx).stringValue] || [selected containsIndex:idx]) return nil;
        [selected addIndex:idx];
    }
    bool brew = [selected containsIndex:0] && p.brew.count;
    *strategy = fields[1];
    if ([*strategy isEqual:@"zap"]) {
        if (!brew || selected.count != 1 || ![p.brew[@"zap"] boolValue]) return nil;
    } else if (![*strategy isEqual:(brew ? @"brew" : @"trash")]) return nil;
    return selected;
}

static NSString *uninstall_preflight(SBUninstallPlan *p, NSIndexSet *selected, NSString *strategy) {
    if (!p || !selected || !p.rows.count) return @"The app or installer changed. Scan again.";
    NSString *infoPath = uninstall_info_plist_path(p.app, NULL);
    if (!infoPath || ![p.infoPath isEqual:infoPath] ||
        ![p.bid isEqual:uninstall_bundle_id(p.app)] || !uninstall_unchanged(p.rows[0], p) ||
        ![p.infoIdentity isEqual:uninstall_identity(infoPath)] ||
        ![p.brew isEqual:uninstall_cask(p.app)])
        return @"The app or installer changed. Scan again.";
    if ([selected containsIndex:0] && !p.brew.count && !uninstall_app_is_writable(p.app))
        return uninstall_app_permission_message(p.app);
    if ((selected.lastIndex > 0 || [strategy isEqual:@"zap"]) && uninstall_shared(p.app, p.bid))
        return @"Another copy shares this data. Scan again.";
    for (NSUInteger i = [selected indexGreaterThanIndex:0]; i != NSNotFound; i = [selected indexGreaterThanIndex:i]) {
        if (!uninstall_unchanged(p.rows[i], p)) return @"An item changed. Scan again.";
    }
    return @"";
}

static NSString *uninstall_execute(SBUninstallPlan *p, NSString *payload, uint64_t seq) {
    NSString *strategy;
    NSIndexSet *selected = uninstall_selection(p, payload, &strategy);
    NSString *error = uninstall_preflight(p, selected, strategy);
    NSUInteger trashed = 0;
    uint64_t bytes = 0;
    bool brewed = false, removed = false, bytes_partial = false;
    if (!error.length) {
        error = uninstall_quit(p, uninstall_running(p.bid), 30.0);
        // Quitting can save preferences, replace files or change the install.
        if (!error.length && p.running.count) error = uninstall_preflight(p, selected, strategy);
        if (!error.length && uninstall_running(p.bid).count) error = @"App still running. Scan again.";
    }
    if (!error.length && [selected containsIndex:0] && p.brew.count) {
        error = uninstall_brew_run(p.brew, [strategy isEqual:@"zap"]);
        struct stat st;
        removed = lstat(p.app.fileSystemRepresentation, &st) != 0 && errno == ENOENT;
        brewed = !error.length && removed;
        if (!error.length && !removed) error = @"Homebrew finished but the app is still installed.";
    }
    // Stop on any failure. In particular never fall back to Trash on a brew error.
    for (NSUInteger i = selected.firstIndex; !error.length && i != NSNotFound; i = [selected indexGreaterThanIndex:i]) {
        if (i == 0 && p.brew.count) continue;
        NSDictionary *row = p.rows[i];
        NSString *path = row[@"path"];
        // The app may have just moved away; compare the saved agent plist
        // again without requiring its target executable to still be present.
        if (!uninstall_path_is_allowed_for_trash(path, NSHomeDirectory()) ||
            ![row[@"identity"] isEqual:uninstall_identity(path)] ||
            ([row[@"agent"] count] && ![row[@"agent"] isEqual:uninstall_plist(path)])) {
            error = @"An item changed or disappeared. Check Trash.";
            break;
        }
        if (uninstall_running(p.bid).count) {
            error = @"App reopened. Remaining items were left in place.";
            break;
        }
        NSError *err = nil;
        if (![NSFileManager.defaultManager trashItemAtURL:[NSURL fileURLWithPath:path] resultingItemURL:nil error:&err]) {
            if (i == 0 && uninstall_is_permission_error(err)) {
                error = uninstall_app_permission_message(path);
            } else {
                error = err.localizedDescription ?: @"Couldn’t move an item to Trash.";
            }
            break;
        }
        trashed++;
        bytes += [row[@"bytes"] unsignedLongLongValue];
        if ([row[@"partial"] boolValue]) bytes_partial = true;
        if (i == 0) removed = true;
    }
    NSUInteger failed = selected ? selected.count - trashed - brewed : 1;
    return [NSString stringWithFormat:@"UNINSTALL_DONE_V2\t%llu\nDONE\t%lu\t%lu\t%llu\t%d\t%d\t%@\t%d\n",
            seq, trashed, failed, bytes, removed, brewed, g2_tsv_field_ns(error, 160), bytes_partial];
}

uint64_t switchblade_mac_uninstall_exec(uint64_t host, const uint8_t *paths_tsv, uint64_t paths_len) {
    if (!paths_tsv || !paths_len || paths_len > 1024 || switchblade_desktop_is_headless()) return 0;
    uninstall_ensure_init();
    uint64_t target = switchblade_desktop_live_host(host);
    NSString *payload = [[NSString alloc] initWithBytes:paths_tsv length:paths_len encoding:NSUTF8StringEncoding];
    if (!target || !payload) return 0;
    uint64_t seq = g2_tsv_slot_next_seq(&g_uninstall_slot);
    dispatch_async(g_uninstall_q, ^{
        @autoreleasepool {
            SBUninstallPlan *p = uninstall_plan;
            uninstall_plan = nil;
            if (g2_tsv_slot_store(&g_uninstall_slot, seq, uninstall_execute(p, payload, seq)))
                switchblade_desktop_notify_host(target, SWITCHBLADE_MENU_UNINSTALL_DONE);
        }
    });
    return seq;
}
