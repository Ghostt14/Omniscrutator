// Native macOS core system helpers for Switchblade (libs/switchblade_host/mac/sys_mac.m):
// - Local timezone UTC offset (localtime_r), atomic 0600 private file write, unlink
// - libproc fast process + listening TCP port snapshot (<2ms, zero shell forks) with delta % CPU
// - Safe SIGTERM / SIGKILL process signaling
// - App catalog discovery (Finder, 5 roots, Cryptex .app symlinks, catalog.tsv v5 cache) & running-apps snapshot
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"
#include "app_localized_mac.h"

int64_t switchblade_mac_tz_offset_s(void) {
    time_t now = time(NULL);
    struct tm local_tm;
    if (localtime_r(&now, &local_tm) == NULL) return 0;
    return (int64_t)local_tm.tm_gmtoff;
}

uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len, const uint8_t *data, uint64_t data_len) {
    char dst[PATH_MAX];
    if (!g2_copy_nul_bytes(dst, sizeof(dst), path, path_len)) return 0;
    @autoreleasepool {
        NSString *full = g2_ns_from_utf8(path, path_len);
        if (full.length == 0) return 0;
        NSString *dir = [full stringByDeletingLastPathComponent];
        if (dir.length > 0) {
            NSFileManager *fm = [NSFileManager defaultManager];
            BOOL is_dir = NO;
            BOOL dir_existed = [fm fileExistsAtPath:dir isDirectory:&is_dir];
            if (dir_existed && !is_dir) return 0;
            if (!dir_existed) {
                NSError *err = nil;
                if (![fm createDirectoryAtPath:dir
                   withIntermediateDirectories:YES
                                    attributes:@{ NSFilePosixPermissions: @(0700) }
                                         error:&err]) return 0;
                if (chmod(dir.fileSystemRepresentation, 0700) != 0) return 0;
            }
        }
        char tmp[PATH_MAX + 32];
        int fd = -1;
        for (int attempt = 0; attempt < 4; attempt++) {
            int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%d.%08x", dst, (int)getpid(), arc4random());
            if (tn <= 0 || (size_t)tn >= sizeof(tmp)) return 0;
            fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0 || errno != EEXIST) break;
        }
        if (fd < 0) return 0;
        if (fchmod(fd, 0600) != 0) { close(fd); unlink(tmp); return 0; }
        uint64_t off = 0;
        bool ok = true;
        while (off < data_len) {
            ssize_t wr = write(fd, data + off, (size_t)(data_len - off));
            if (wr < 0 && errno == EINTR) continue;
            if (wr <= 0) { ok = false; break; }
            off += (uint64_t)wr;
        }
        while (ok && fsync(fd) != 0) { if (errno != EINTR) ok = false; }
        if (close(fd) != 0) ok = false;
        if (!ok || rename(tmp, dst) != 0) {
            unlink(tmp);
            return 0;
        }
        return 1;
    }
}

uint64_t switchblade_mac_unlink_file(const uint8_t *path, uint64_t path_len) {
    char pbuf[1024];
    if (!g2_copy_nul_bytes(pbuf, sizeof(pbuf), path, path_len)) return 0;
    return (unlink(pbuf) == 0) ? 1uLL : 0uLL;
}

#define PROC_CPU_TABLE_CAP 2048
typedef struct {
    pid_t    pid;
    uint64_t cpu_ns;
    uint64_t wall_ns;
} ProcCpuSample;

static ProcCpuSample g_cpu_prev[PROC_CPU_TABLE_CAP];
static int           g_cpu_prev_count = 0;
static mach_timebase_info_data_t g_sys_tb = {0, 0};

static uint64_t sys_ticks_to_ns(uint64_t ticks) {
    if (g_sys_tb.denom == 0) mach_timebase_info(&g_sys_tb);
    if (g_sys_tb.denom == 0) return ticks;
    return (ticks / g_sys_tb.denom) * g_sys_tb.numer + ((ticks % g_sys_tb.denom) * g_sys_tb.numer) / g_sys_tb.denom;
}

static uint32_t compute_delta_cpu_x10(pid_t pid, uint64_t cur_cpu_ns, uint64_t now_wall_ns) {
    for (int i = 0; i < g_cpu_prev_count; i++) {
        if (g_cpu_prev[i].pid == pid) {
            if (now_wall_ns > g_cpu_prev[i].wall_ns && cur_cpu_ns >= g_cpu_prev[i].cpu_ns) {
                uint64_t dw = now_wall_ns - g_cpu_prev[i].wall_ns;
                uint64_t dc = cur_cpu_ns - g_cpu_prev[i].cpu_ns;
                if (dw >= 50000000uLL) {
                    uint64_t pct_x10 = (dc * 1000uLL) / dw;
                    return (pct_x10 > 9999uLL) ? 9999u : (uint32_t)pct_x10;
                }
            }
            return 0u;
        }
    }
    return 0u;
}

#include "sys_ports_mac.h"

uint64_t switchblade_mac_list_processes(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    if (!switchblade_desktop_live_host(host)) {
        const char *demo =
            "4821\t142\t218\t3000\tnode\t/usr/local/bin/node next dev -p 3000\n"
            "5104\t86\t312\t5173\tvite\t/opt/homebrew/bin/bun run dev\n"
            "2910\t44\t480\t4096\topencode\t~/.local/share/opencode-builds/current/opencode serve\n"
            "6211\t18\t96\t8080\tpython3\t/usr/bin/python3 -m http.server 8080\n"
            "7402\t12\t640\t0\tBrave Browser\t/Applications/Brave Browser.app/Contents/MacOS/Brave Browser\n"
            "8120\t5\t128\t0\tGhostty\t/Applications/Ghostty.app/Contents/MacOS/ghostty\n";
        uint64_t n = (uint64_t)strlen(demo);
        if (n > cap) n = cap;
        memcpy(buf, demo, (size_t)n);
        return n;
    }
    int est = proc_listallpids(NULL, 0);
    if (est <= 0) return 0;
    int max_pids = est + 128;
    pid_t *pids = (pid_t *)malloc((size_t)max_pids * sizeof(pid_t));
    if (!pids) return 0;
    int npids = proc_listallpids(pids, (int)((size_t)max_pids * sizeof(pid_t)));
    if (npids < 0) npids = 0;
    if (npids > max_pids) npids = max_pids;
    pid_t self_pid = getpid();
    uid_t my_uid = getuid();
    uint64_t now_wall_ns = sys_ticks_to_ns(mach_absolute_time());

    ProcCpuSample next_samples[PROC_CPU_TABLE_CAP];
    int next_count = 0;
    uint64_t written = 0;
    for (int i = 0; i < npids; i++) {
        pid_t pid = pids[i];
        if (pid <= 1 || pid == self_pid) continue;
        struct proc_taskallinfo tai;
        int r = proc_pidinfo(pid, PROC_PIDTASKALLINFO, 0, &tai, (int)sizeof(tai));
        if (r != (int)sizeof(tai)) continue;
        if (tai.pbsd.pbi_uid != my_uid) continue;

        char raw_path[PROC_PIDPATHINFO_MAXSIZE];
        raw_path[0] = 0;
        proc_pidpath(pid, raw_path, sizeof(raw_path));

        const char *name_src = tai.pbsd.pbi_name[0] ? tai.pbsd.pbi_name : tai.pbsd.pbi_comm;
        if (raw_path[0]) {
            const char *slash = strrchr(raw_path, '/');
            if (slash && slash[1]) name_src = slash + 1;
        }
        if (!name_src || !name_src[0]) continue;

        char name_clean[128];
        char cmd_clean[256];
        g2_copy_tsv_cstr(name_src, strlen(name_src), name_clean, sizeof(name_clean));
        const char *cmd_src = raw_path[0] ? raw_path : name_src;
        g2_copy_tsv_cstr(cmd_src, strlen(cmd_src), cmd_clean, sizeof(cmd_clean));

        uint64_t mem_mb = (uint64_t)(tai.ptinfo.pti_resident_size / (1024uLL * 1024uLL));
        uint64_t cur_cpu_ns = sys_ticks_to_ns(tai.ptinfo.pti_total_user + tai.ptinfo.pti_total_system);
        uint32_t cpu_x10 = compute_delta_cpu_x10(pid, cur_cpu_ns, now_wall_ns);
        if (next_count < PROC_CPU_TABLE_CAP) {
            next_samples[next_count].pid = pid;
            next_samples[next_count].cpu_ns = cur_cpu_ns;
            next_samples[next_count].wall_ns = now_wall_ns;
            next_count++;
        }
        char ports_buf[PROC_PORTS_PER_PID * 6u + 1u];
        find_listening_tcp_ports(pid, (uint64_t)tai.pbsd.pbi_start_tvsec, now_wall_ns,
                                 ports_buf, sizeof(ports_buf));

        char line[768];
        int ln = snprintf(
            line, sizeof(line), "%d\t%u\t%llu\t%s\t%s\t%s\n",
            (int)pid, cpu_x10, mem_mb, ports_buf, name_clean, cmd_clean
        );
        if (ln <= 0 || (size_t)ln >= sizeof(line)) continue;
        if (written + (uint64_t)ln > cap) break;
        memcpy(buf + written, line, (size_t)ln);
        written += (uint64_t)ln;
    }
    if (next_count > 0) {
        memcpy(g_cpu_prev, next_samples, (size_t)next_count * sizeof(ProcCpuSample));
        g_cpu_prev_count = next_count;
    }
    free(pids);
    return written;
}

uint64_t switchblade_mac_kill_process(uint64_t host, uint64_t pid_u64, uint64_t force) {
    if (!switchblade_desktop_live_host(host)) return 1;
    if (pid_u64 <= 1uLL || pid_u64 > 9999999uLL) return 0;
    pid_t pid = (pid_t)pid_u64;
    if (pid == getpid()) return 0;
    // The list may be stale: only signal a live process that still belongs to this user, never a
    // recycled PID now owned by someone else.
    struct proc_taskallinfo info;
    memset(&info, 0, sizeof(info));
    int r = proc_pidinfo(pid, PROC_PIDTASKALLINFO, 0, &info, (int)sizeof(info));
    if (r != (int)sizeof(info) || info.pbsd.pbi_uid != getuid()) return 0;
    int sig = (force != 0uLL) ? SIGKILL : SIGTERM;
    return (kill(pid, sig) == 0) ? 1uLL : 0uLL;
}

// -----------------------------------------------------------------------------
// Native macOS App Catalog Discovery (5 roots, Cryptex .app symlinks, catalog.tsv v5 cache)
// -----------------------------------------------------------------------------

static inline void append_sanitized_ns(NSMutableString *dst, NSString *s) {
    if (s.length > 0) [dst appendString:g2_tsv_field_ns(s, PATH_MAX - 1u)];
}

static BOOL bundle_has_icon(NSString *canonPath, NSDictionary *info) {
    NSString *iconName = nil;
    id f1 = info[@"CFBundleIconFile"];
    id f2 = info[@"CFBundleIconName"];
    if ([f1 isKindOfClass:[NSString class]] && ((NSString *)f1).length > 0) iconName = (NSString *)f1;
    else if ([f2 isKindOfClass:[NSString class]] && ((NSString *)f2).length > 0) iconName = (NSString *)f2;
    if (!iconName) return NO;
    NSString *resDir = [canonPath stringByAppendingPathComponent:@"Contents/Resources"];
    NSFileManager *fm = [NSFileManager defaultManager];
    if ([fm fileExistsAtPath:[resDir stringByAppendingPathComponent:iconName]]) return YES;
    if ([fm fileExistsAtPath:[resDir stringByAppendingPathComponent:[iconName stringByAppendingString:@".icns"]]]) return YES;
    if ([fm fileExistsAtPath:[resDir stringByAppendingPathComponent:@"Assets.car"]]) return YES;
    return NO;
}

// -----------------------------------------------------------------------------
// Thread-safe running-apps snapshot.
//
// NSWorkspace (and its notifications) are main-thread/KVO state. The sets below are only ever built
// on the main thread; the background apps scanner reads them under running_apps_lock, never asks
// NSWorkspace, and never dispatch_sync's the main queue (that would deadlock blood_ui_close).
// -----------------------------------------------------------------------------

static NSObject *running_apps_lock;
static NSData *running_apps_cache;
static NSSet<NSString *> *g_run_paths;
static NSSet<NSString *> *g_run_bids;
static NSSet<NSString *> *g_run_regular_paths;
static NSSet<NSString *> *g_last_scanned_canon;
static NSSet<NSString *> *g_last_extra_canon;

static BOOL is_extra_running_app_path(NSString *canon) {
    return canon.length > 4
        && [canon.lowercaseString hasSuffix:@".app"]
        && ![canon hasPrefix:@"/System/Library/"]
        && ![canon containsString:@"/.Trash/"];
}

// Returns YES when a foreground (Dock) .app outside the standard roots appeared or quit.
static BOOL running_apps_refresh(void) {
    if (![NSThread isMainThread]) return NO;
    pid_t selfPid = getpid();
    NSMutableSet<NSString *> *paths = [NSMutableSet set];
    NSMutableSet<NSString *> *bids = [NSMutableSet set];
    NSMutableSet<NSString *> *regular = [NSMutableSet set];
    NSMutableString *out = [NSMutableString stringWithCapacity:4096];
    for (NSRunningApplication *ra in NSWorkspace.sharedWorkspace.runningApplications) {
        if (ra.terminated || ra.activationPolicy == NSApplicationActivationPolicyProhibited) continue;
        NSString *p = ra.bundleURL.path ?: @"";
        NSString *bid = ra.bundleIdentifier ?: @"";
        if (p.length == 0 && bid.length == 0) continue;
        if (p.length > 0) {
            char rpbuf[PATH_MAX];
            if (realpath(p.fileSystemRepresentation, rpbuf)) {
                NSString *rp = [NSString stringWithUTF8String:rpbuf];
                if (rp) {
                    [paths addObject:rp];
                    if (ra.activationPolicy == NSApplicationActivationPolicyRegular
                        && ra.processIdentifier != selfPid
                        && is_extra_running_app_path(rp)) {
                        [regular addObject:rp];
                    }
                }
            }
        }
        if (bid.length > 0) [bids addObject:bid];
        append_sanitized_ns(out, p);
        [out appendString:@"\t"];
        append_sanitized_ns(out, bid);
        [out appendString:@"\n"];
    }
    NSData *utf8 = g2_utf8_data_lossy(out);
    BOOL extraChanged = NO;
    @synchronized (running_apps_lock) {
        g_run_paths = paths;
        g_run_bids = bids;
        g_run_regular_paths = regular;
        running_apps_cache = utf8;
        if (g_last_scanned_canon != nil) {
            for (NSString *rp in regular) {
                if (![g_last_scanned_canon containsObject:rp]) { extraChanged = YES; break; }
            }
            if (!extraChanged) {
                for (NSString *ep in g_last_extra_canon) {
                    if (![regular containsObject:ep]) { extraChanged = YES; break; }
                }
            }
        }
    }
    return extraChanged;
}

static void running_apps_install_observers(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        running_apps_lock = [NSObject new];
        NSNotificationCenter *nc = NSWorkspace.sharedWorkspace.notificationCenter;
        for (NSNotificationName name in @[NSWorkspaceDidLaunchApplicationNotification,
                                          NSWorkspaceDidTerminateApplicationNotification]) {
            [nc addObserverForName:name object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *note) {
                (void)note;
                BOOL extraChanged = running_apps_refresh();
                uint64_t live = switchblade_desktop_live_host(0);
                switchblade_desktop_notify_host(live, SWITCHBLADE_MENU_RUNNING_APPS_CHANGED);
                if (extraChanged && live != 0) {
                    (void)switchblade_mac_apps_request_rescan(live, 0);
                }
            }];
        }
    });
}

// Called on the main thread before a scan: installs the launch/terminate observers and rebuilds the
// snapshot so a scan started by blood_mac_watch_start already knows what is running.
void gui2_sys_running_apps_refresh(void) {
    running_apps_install_observers();
    running_apps_refresh();
}

uint64_t switchblade_mac_running_apps(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    running_apps_install_observers();
    if ([NSThread isMainThread]) {
        BOOL stale = NO;
        @synchronized (running_apps_lock) { stale = (running_apps_cache == nil); }
        if (stale) running_apps_refresh();
    }
    NSData *utf8;
    @synchronized (running_apps_lock) { utf8 = running_apps_cache; }
    if (!utf8) return 0;
    size_t n = g2_utf8_floor_rows((const uint8_t *)utf8.bytes, (size_t)utf8.length, (size_t)cap, true);
    if (n > 0) memcpy(buf, utf8.bytes, n);
    return (uint64_t)n;
}

// The running-apps sets as a background scan may use them: immutable, main-thread-populated copies.
static void running_apps_sets(NSSet<NSString *> **out_paths, NSSet<NSString *> **out_bids,
                              NSSet<NSString *> **out_regular) {
    NSSet<NSString *> *paths = nil;
    NSSet<NSString *> *bids = nil;
    NSSet<NSString *> *regular = nil;
    @synchronized (running_apps_lock) {
        paths = g_run_paths;
        bids = g_run_bids;
        regular = g_run_regular_paths;
    }
    *out_paths = paths ?: [NSSet set];
    *out_bids = bids ?: [NSSet set];
    if (out_regular) *out_regular = regular ?: [NSSet set];
}

// 64-bit FNV-1a over app metadata, launch stem, and consulted localization files.
static NSString *app_cache_fingerprint(
    const struct stat *st,
    const struct stat *pst, bool has_plist,
    const struct stat *rst, bool has_res,
    uint64_t lang_fp,
    NSString *stem,
    uint64_t loc_fp
) {
    uint64_t dl_bits = (g2_flags_dataless(st->st_flags) ? 1u : 0u)
                     | ((has_plist && g2_flags_dataless(pst->st_flags)) ? 2u : 0u)
                     | ((has_res && g2_flags_dataless(rst->st_flags)) ? 4u : 0u);
    const uint64_t fields[] = {
        (uint64_t)st->st_ino,
        (uint64_t)st->st_mtimespec.tv_sec,
        (uint64_t)st->st_mtimespec.tv_nsec,
        has_plist ? (uint64_t)pst->st_ino : 0u,
        has_plist ? (uint64_t)pst->st_size : 0u,
        has_plist ? (uint64_t)pst->st_mtimespec.tv_sec : 0u,
        has_plist ? (uint64_t)pst->st_mtimespec.tv_nsec : 0u,
        has_plist ? (uint64_t)pst->st_ctimespec.tv_sec : 0u,
        has_plist ? (uint64_t)pst->st_ctimespec.tv_nsec : 0u,
        has_res ? (uint64_t)rst->st_ino : 0u,
        has_res ? (uint64_t)rst->st_mtimespec.tv_sec : 0u,
        has_res ? (uint64_t)rst->st_mtimespec.tv_nsec : 0u,
        has_res ? (uint64_t)rst->st_ctimespec.tv_sec : 0u,
        has_res ? (uint64_t)rst->st_ctimespec.tv_nsec : 0u,
        dl_bits,
        lang_fp,
        loc_fp,
    };
    uint64_t h = g2_fnv1a64_update(G2_FNV1A64_INIT, fields, sizeof(fields));
    const char *stem_utf8 = stem.UTF8String;
    if (stem_utf8) h = g2_fnv1a64_update(h, stem_utf8, strlen(stem_utf8));
    char hex[17];
    snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)(h ? h : 1uLL));
    return [NSString stringWithUTF8String:hex];
}

static NSArray<NSString *> *app_dir_names(NSString *dirPath) {
    const char *fs = dirPath.fileSystemRepresentation;
    if (!fs || g2_path_is_dataless(fs)) return @[];
    DIR *d = opendir(fs);
    if (!d) return @[];
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        NSString *nm = [NSString stringWithUTF8String:de->d_name];
        if ([nm.lowercaseString hasSuffix:@".app"]) [names addObject:nm];
    }
    closedir(d);
    [names sortUsingSelector:@selector(compare:)];
    return names;
}

static NSString *const kCatalogCacheHeader = @"# switchblade-catalog v5\n";

static void collect_app_bundles(
    NSString *dirPath,
    NSArray<NSString *> *names,
    int rootPrio,
    BOOL allowNested,
    NSArray<NSString *> *prefLangs,
    uint64_t langFp,
    NSMutableSet<NSString *> *seenCanon,
    NSMutableDictionary<NSString *, NSArray<NSString *> *> *cacheMap,
    NSSet<NSString *> *runPaths,
    NSSet<NSString *> *runBids,
    NSMutableString *outTsv,
    NSMutableString *newCacheTsv,
    BOOL *cacheDirty,
    BOOL ignoreCache,
    Gui2AppPathCb changed,
    void *changedCtx
) {
    for (NSString *nm in names) @autoreleasepool {
        NSString *full = [dirPath stringByAppendingPathComponent:nm];
        struct stat st;
        if (stat(full.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        char rpbuf[PATH_MAX];
        if (!realpath(full.fileSystemRepresentation, rpbuf)) continue;
        NSString *canon = [NSString stringWithUTF8String:rpbuf];
        if (!canon || [canon containsString:@"/.Trash/"] || [seenCanon containsObject:canon]) continue;
        [seenCanon addObject:canon];

        long long mtime = (long long)st.st_mtime;
        NSString *resPath = nil;
        NSString *plistPath = sb_app_info_paths(canon, &resPath);
        struct stat pst;
        bool hasPlist = (stat(plistPath.fileSystemRepresentation, &pst) == 0);
        if (hasPlist && (long long)pst.st_mtime > mtime) mtime = (long long)pst.st_mtime;
        struct stat rst;
        bool hasRes = (stat(resPath.fileSystemRepresentation, &rst) == 0);
        NSString *stem = [nm substringToIndex:nm.length - 4];
        NSString *bid = @"";
        NSString *title = stem;
        NSString *altsStr = @"";
        NSString *kwsStr = @"";
        NSString *locDeps = @"";
        int hasIcon = 0;

        NSArray<NSString *> *cached = cacheMap[canon];
        uint64_t locFp = 0;
        NSString *fp = nil;
        BOOL cacheHit = NO;
        if (!ignoreCache && cached && cached.count >= 8 &&
            sb_app_loc_deps_fingerprint(resPath, hasRes, cached[7], &locFp)) {
            fp = app_cache_fingerprint(&st, &pst, hasPlist, &rst, hasRes, langFp, stem, locFp);
            cacheHit = [cached[1] isEqualToString:fp];
        }
        if (cacheHit) {
            bid = cached[2];
            if (cached[3].length > 0) title = cached[3];
            altsStr = cached[4];
            kwsStr = cached[5];
            hasIcon = [cached[6] intValue];
            locDeps = cached[7];
        } else {
            *cacheDirty = YES;
            if (!ignoreCache && changed) {
                const char *cpath = canon.fileSystemRepresentation;
                if (cpath) changed(changedCtx, (const uint8_t *)cpath, (uint32_t)strlen(cpath));
            }
            bool plistDataless = g2_flags_dataless(st.st_flags) || (hasPlist && g2_flags_dataless(pst.st_flags));
            NSData *pdata = plistDataless ? nil : [NSData dataWithContentsOfFile:plistPath];
            if (pdata) {
                id pl = [NSPropertyListSerialization propertyListWithData:pdata
                                                                  options:NSPropertyListImmutable
                                                                   format:NULL
                                                                    error:nil];
                if ([pl isKindOfClass:[NSDictionary class]]) {
                    NSDictionary *info = (NSDictionary *)pl;
                    if ([info[@"CFBundleIdentifier"] isKindOfClass:[NSString class]]) {
                        bid = g2_tsv_field_ns(info[@"CFBundleIdentifier"], 160);
                    }
                    altsStr = sb_app_resolve_names(canon, info, stem, prefLangs, &title, &locDeps);

                    NSMutableArray<NSString *> *kws = [NSMutableArray array];
                    id kwVal = info[@"MDItemKeywords"];
                    if ([kwVal isKindOfClass:[NSArray class]]) {
                        for (id x in (NSArray *)kwVal) {
                            if ([x isKindOfClass:[NSString class]]) {
                                NSString *sv = g2_tsv_field_ns((NSString *)x, 80);
                                if (sv.length > 0) [kws addObject:sv];
                            }
                        }
                    } else if ([kwVal isKindOfClass:[NSString class]]) {
                        NSString *sv = g2_tsv_field_ns((NSString *)kwVal, 160);
                        if (sv.length > 0) [kws addObject:sv];
                    }
                    kwsStr = [[kws componentsJoinedByString:@" "] stringByReplacingOccurrencesOfString:@"," withString:@" "];
                    hasIcon = bundle_has_icon(canon, info) ? 1 : 0;
                }
            }
            if (!sb_app_loc_deps_fingerprint(resPath, hasRes, locDeps, &locFp)) {
                locDeps = @"";
                locFp = 0;
            }
            fp = app_cache_fingerprint(&st, &pst, hasPlist, &rst, hasRes, langFp, stem, locFp);
        }

        BOOL isRunning = [runPaths containsObject:canon] ||
                         (bid.length > 0 && [runBids containsObject:bid] && ![stem containsString:@"fix-"]);

        [newCacheTsv appendFormat:@"C\t%@\t%lld\t%@\t%@\t%@\t%@\t%@\t%d\t%@\n",
            canon, mtime, fp, bid, g2_tsv_field_ns(title, PATH_MAX - 1u), altsStr, kwsStr, hasIcon, locDeps];

        append_sanitized_ns(outTsv, full);       [outTsv appendString:@"\t"];
        append_sanitized_ns(outTsv, canon);      [outTsv appendString:@"\t"];
        append_sanitized_ns(outTsv, dirPath);    [outTsv appendString:@"\t"];
        append_sanitized_ns(outTsv, bid);        [outTsv appendString:@"\t"];
        append_sanitized_ns(outTsv, title);      [outTsv appendString:@"\t"];
        append_sanitized_ns(outTsv, altsStr);    [outTsv appendString:@"\t"];
        append_sanitized_ns(outTsv, kwsStr);     [outTsv appendString:@"\t"];
        [outTsv appendFormat:@"%d\t%d\t%d\t%lld\n", rootPrio, hasIcon, isRunning ? 1 : 0, mtime];

        // Xcode ships standalone tools inside these two folders; match by identifier so renamed
        // installs (such as Xcode-beta.app) are covered without recursing past depth 1.
        if (allowNested && [bid isEqualToString:@"com.apple.dt.Xcode"]) {
            for (NSString *rel in @[@"Contents/Applications", @"Contents/Developer/Applications"]) {
                NSString *nested = [canon stringByAppendingPathComponent:rel];
                collect_app_bundles(nested, app_dir_names(nested), rootPrio, NO, prefLangs, langFp,
                                    seenCanon, cacheMap, runPaths, runBids, outTsv, newCacheTsv,
                                    cacheDirty, ignoreCache, changed, changedCtx);
            }
        }
    }
}

static uint64_t scan_app_roots_for_langs(
    NSString *coreServices, NSArray<NSArray *> *roots,
    NSSet<NSString *> *extraApps, BOOL recordSeen,
    NSArray<NSString *> *prefLangs,
    const uint8_t *cache_path, uint64_t cache_len, uint64_t ignore_cache,
    uint8_t *buf, uint64_t cap,
    Gui2AppPathCb changed, void *changed_ctx
) {
    if (!buf || cap == 0) return 0;
    G2DatalessGuard dl = g2_dataless_enter();
    @autoreleasepool {
        NSMutableDictionary<NSString *, NSArray<NSString *> *> *cacheMap = [NSMutableDictionary dictionary];
        NSString *cachePathStr = nil;
        if (cache_path && cache_len > 0 && cache_len < 1024) {
            cachePathStr = g2_ns_from_utf8(cache_path, cache_len);
            if (cachePathStr) {
                NSString *rawCache = [NSString stringWithContentsOfFile:cachePathStr encoding:NSUTF8StringEncoding error:nil];
                if ([rawCache hasPrefix:kCatalogCacheHeader]) {
                    for (NSString *line in [rawCache componentsSeparatedByString:@"\n"]) {
                        if (![line hasPrefix:@"C\t"]) continue;
                        NSArray<NSString *> *cols = [line componentsSeparatedByString:@"\t"];
                        // v5 rows: C canon mtime fp bid title alts kws hasIcon locDeps
                        if (cols.count >= 10) {
                            cacheMap[cols[1]] = @[cols[2], cols[3], cols[4], cols[5], cols[6], cols[7], cols[8], cols[9]];
                        }
                    }
                }
            }
        }

        NSSet<NSString *> *runPaths = nil;
        NSSet<NSString *> *runBids = nil;
        running_apps_sets(&runPaths, &runBids, NULL);

        NSArray<NSString *> *langs = prefLangs ?: @[];
        uint64_t langFp = sb_app_lang_fingerprint(langs);
        NSMutableSet<NSString *> *seenCanon = [NSMutableSet set];
        NSMutableString *outTsv = [NSMutableString stringWithCapacity:32768];
        NSMutableString *newCacheTsv = [NSMutableString stringWithString:kCatalogCacheHeader];
        BOOL cacheDirty = (cacheMap.count == 0) || (ignore_cache != 0);

        // Finder lives beside CoreServices/Applications, and its Go destinations (AirDrop,
        // iCloud Drive, Recents, etc.) live directly inside Finder.app/Contents/Applications.
        // Visit both before any symlink to them so launch paths stay stable, without recursing
        // into other apps or exposing unrelated system helpers.
        collect_app_bundles(coreServices, @[@"Finder.app"], 1, NO, langs, langFp, seenCanon, cacheMap,
                            runPaths, runBids, outTsv, newCacheTsv, &cacheDirty, ignore_cache != 0, changed, changed_ctx);
        NSString *finderApps = [coreServices stringByAppendingPathComponent:@"Finder.app/Contents/Applications"];
        collect_app_bundles(finderApps, app_dir_names(finderApps), 1, NO, langs, langFp, seenCanon, cacheMap,
                            runPaths, runBids, outTsv, newCacheTsv, &cacheDirty, ignore_cache != 0, changed, changed_ctx);

        for (NSArray *pair in roots) {
            NSString *root = pair[0];
            int prio = [pair[1] intValue];
            collect_app_bundles(root, app_dir_names(root), prio, YES, langs, langFp, seenCanon, cacheMap,
                                runPaths, runBids, outTsv, newCacheTsv, &cacheDirty, ignore_cache != 0, changed, changed_ctx);

            // Depth-1 non-symlink, non-.app subdirectories (e.g. /Applications/Utilities)
            const char *rootFs = root.fileSystemRepresentation;
            DIR *d = (rootFs && !g2_path_is_dataless(rootFs)) ? opendir(rootFs) : NULL;
            if (!d) continue;
            NSMutableArray<NSString *> *subdirs = [NSMutableArray array];
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (de->d_name[0] == '.') continue;
                NSString *nm = [NSString stringWithUTF8String:de->d_name];
                if (!nm || [nm.lowercaseString hasSuffix:@".app"]) continue;
                NSString *sub = [root stringByAppendingPathComponent:nm];
                struct stat lst;
                if (lstat(sub.fileSystemRepresentation, &lst) == 0 && S_ISDIR(lst.st_mode) && !g2_flags_dataless(lst.st_flags)) {
                    [subdirs addObject:sub];
                }
            }
            closedir(d);
            [subdirs sortUsingSelector:@selector(compare:)];
            for (NSString *sub in subdirs) {
                collect_app_bundles(sub, app_dir_names(sub), prio, YES, langs, langFp, seenCanon, cacheMap,
                                    runPaths, runBids, outTsv, newCacheTsv, &cacheDirty, ignore_cache != 0, changed, changed_ctx);
            }
        }

        // Include currently running foreground (Dock) .app bundles outside the standard roots
        // (e.g. local project builds) at priority 0 so installed copies still win on dedupe.
        NSMutableSet<NSString *> *extraAdded = [NSMutableSet set];
        if (extraApps.count > 0) {
            NSArray<NSString *> *sorted = [[extraApps allObjects] sortedArrayUsingSelector:@selector(compare:)];
            for (NSString *ep in sorted) {
                if (!is_extra_running_app_path(ep) || [seenCanon containsObject:ep]) continue;
                NSUInteger before = seenCanon.count;
                collect_app_bundles(ep.stringByDeletingLastPathComponent, @[ep.lastPathComponent], 0, NO,
                                    langs, langFp, seenCanon, cacheMap, runPaths, runBids, outTsv, newCacheTsv,
                                    &cacheDirty, ignore_cache != 0, changed, changed_ctx);
                if (seenCanon.count > before) [extraAdded addObject:ep];
            }
        }
        if (recordSeen && running_apps_lock != nil) {
            NSSet<NSString *> *seenCopy = [seenCanon copy];
            NSSet<NSString *> *extraCopy = [extraAdded copy];
            @synchronized (running_apps_lock) {
                g_last_scanned_canon = seenCopy;
                g_last_extra_canon = extraCopy;
            }
        }

        // Prune uninstalled apps: any cached bundle we did not see this pass is gone.
        if (seenCanon.count != cacheMap.count) cacheDirty = YES;
        if (changed && !ignore_cache) {
            for (NSString *old in cacheMap) {
                if ([seenCanon containsObject:old]) continue;
                const char *cpath = old.fileSystemRepresentation;
                if (cpath) changed(changed_ctx, (const uint8_t *)cpath, (uint32_t)strlen(cpath));
            }
        }

        if (cacheDirty && cachePathStr.length > 0) {
            NSData *cdata = g2_utf8_data_lossy(newCacheTsv);
            if (cdata) {
                switchblade_mac_write_private_file(cache_path, cache_len, (const uint8_t *)cdata.bytes, (uint64_t)cdata.length);
            }
        }

        uint64_t written = g2_copy_utf8_out(outTsv, buf, cap, true);
        g2_dataless_leave(dl);
        return written;
    }
}

static uint64_t scan_app_roots(
    NSString *coreServices, NSArray<NSArray *> *roots,
    NSSet<NSString *> *extraApps, BOOL recordSeen,
    const uint8_t *cache_path, uint64_t cache_len, uint64_t ignore_cache,
    uint8_t *buf, uint64_t cap,
    Gui2AppPathCb changed, void *changed_ctx
) {
    return scan_app_roots_for_langs(coreServices, roots, extraApps, recordSeen, NSLocale.preferredLanguages,
                                    cache_path, cache_len, ignore_cache, buf, cap, changed, changed_ctx);
}

// Full catalog scan. ignore_cache rescans every bundle (a manual reload); changed receives the
// canonical path of every bundle whose fingerprint changed and of every bundle that disappeared.
uint64_t gui2_sys_scan_apps_ex(
    const uint8_t *cache_path, uint64_t cache_len, uint64_t ignore_cache,
    uint8_t *buf, uint64_t cap,
    Gui2AppPathCb changed, void *changed_ctx
) {
    @autoreleasepool {
        NSString *coreServices = @"/System/Library/CoreServices";
        NSArray<NSArray *> *roots = @[
            @[@"/Applications", @(3)],
            @[@"/System/Applications", @(2)],
            @[@"/System/Applications/Utilities", @(2)],
            @[[coreServices stringByAppendingPathComponent:@"Applications"], @(1)],
            @[[NSHomeDirectory() stringByAppendingPathComponent:@"Applications"], @(1)],
        ];
        NSSet<NSString *> *unusedPaths = nil;
        NSSet<NSString *> *unusedBids = nil;
        NSSet<NSString *> *extraRunning = nil;
        running_apps_sets(&unusedPaths, &unusedBids, &extraRunning);
        return scan_app_roots(coreServices, roots, extraRunning, YES, cache_path, cache_len, ignore_cache, buf, cap, changed, changed_ctx);
    }
}

uint64_t switchblade_mac_scan_apps(const uint8_t *cache_path, uint64_t cache_len, uint8_t *buf, uint64_t cap) {
    // Main thread only: this keeps NSWorkspace off the background scanner queue.
    gui2_sys_running_apps_refresh();
    return gui2_sys_scan_apps_ex(cache_path, cache_len, 0, buf, cap, NULL, NULL);
}

uint64_t switchblade_mac_open_app_url(const uint8_t *path, uint64_t path_len) {
    if (!path || path_len == 0 || path_len >= 1024) return 0;
    @autoreleasepool {
        NSString *pstr = g2_ns_from_utf8(path, path_len);
        if (!pstr) return 0;
        NSURL *url = [NSURL fileURLWithPath:pstr];
        NSWorkspaceOpenConfiguration *cfg = [NSWorkspaceOpenConfiguration configuration];
        cfg.activates = YES;
        [[NSWorkspace sharedWorkspace] openApplicationAtURL:url configuration:cfg completionHandler:nil];
        return 1;
    }
}

uint64_t switchblade_mac_should_reduce_motion(void) {
    return [NSWorkspace sharedWorkspace].accessibilityDisplayShouldReduceMotion ? 1uLL : 0uLL;
}

// Language & Region: temperature pref ("F"/"C"/"-"), region, locale identifier, clock ("24"/"12"/"-"), and IANA tz.
uint64_t switchblade_mac_weather_locale(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    @autoreleasepool {
        NSString *unit = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleTemperatureUnit"];
        const char *pref = "-";
        if ([unit isEqualToString:@"Fahrenheit"]) pref = "F";
        else if ([unit isEqualToString:@"Celsius"]) pref = "C";
        NSLocale *cur = [NSLocale currentLocale];
        id region = [cur objectForKey:NSLocaleCountryCode];
        const char *rc = [region isKindOfClass:[NSString class]] ? [(NSString *)region UTF8String] : "";
        const char *lc = cur.localeIdentifier ? [cur.localeIdentifier UTF8String] : "";
        NSString *jfmt = [NSDateFormatter dateFormatFromTemplate:@"j" options:0 locale:cur];
        const char *clk = "-";
        if (jfmt && ([jfmt rangeOfString:@"H"].location != NSNotFound || [jfmt rangeOfString:@"k"].location != NSNotFound)) clk = "24";
        else if (jfmt && ([jfmt rangeOfString:@"h"].location != NSNotFound || [jfmt rangeOfString:@"K"].location != NSNotFound)) clk = "12";
        NSString *tzn = [NSTimeZone localTimeZone].name;
        const char *tz = tzn ? [tzn UTF8String] : "";
        int n = snprintf((char *)buf, (size_t)cap, "%s\t%s\t%s\t%s\t%s", pref, rc ? rc : "", lc ? lc : "", clk, tz ? tz : "");
        if (n <= 0) return 0;
        return (uint64_t)n < cap ? (uint64_t)n : cap - 1;
    }
}
