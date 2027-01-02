// Live application & file discovery for Switchblade (libs/switchblade_host/mac/watch_mac.m).
//
// Two FSEvents streams plus one vnode source, all idle when nothing changes (0.00% CPU):
//  - apps:  the five catalog roots at directory granularity, debounced 400 ms and scanned on a
//           single-flight serial queue so a Finder copy, DMG drag or Cask stage settles first.
//  - files: the index root at file granularity, filtered in plain C (no CFString/ARC allocations)
//           by the same rules as src/index.blood, debounced 250 ms and resolved with lstat so the
//           delta carries only "U" (exists), "D" (gone/symlink) or "F" (rescan everything) rows.
//  - home:  a vnode watch on $HOME so a later ~/Applications folder is picked up without polling.
//
// Every wake-up is coalesced into one SWITCHBLADE_MENU_APPS_READY / SWITCHBLADE_MENU_FILES_CHANGED host event, and
// the apps delta also reports which .app bundles changed so the renderer evicts just those icons.
#import <Cocoa/Cocoa.h>
#import <CoreServices/CoreServices.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"
#include "watch_paths.h"

#define WATCH_APPS_TSV_CAP  1048576u  // 1 MiB: matches HostReadOp.ScanApps / WatchDrainApps
#define WATCH_FILES_TSV_CAP 131072u
#define WATCH_FILE_SET_CAP  1024u
#define WATCH_MAX_DEPTH     7u
#define WATCH_APPS_DEBOUNCE_MS  400
#define WATCH_FILES_DEBOUNCE_MS 250
#define WATCH_TIMER_LEEWAY_MS   50

typedef struct WatchState {
    void             *ctx;
    Gui2AsyncNotifyCb notify;
    Gui2IconPathCb    evict;
    Gui2IconWipeCb    wipe;

    char              home[PATH_MAX];
    WatchPaths        roots;
    WatchPaths        raw_roots;
    char              cache[1024];
    bool              headless;

    dispatch_queue_t  watch_q;
    dispatch_queue_t  apps_scan_q;

    FSEventStreamRef  apps_stream;
    FSEventStreamRef  files_stream;
    int               home_fd;
    dispatch_source_t home_src;
    dispatch_source_t apps_timer;
    dispatch_source_t files_timer;
    bool              home_apps_watched;

    atomic_bool       shutdown;
    atomic_bool       apps_dirty;
    atomic_bool       apps_inflight;
    atomic_bool       apps_wake_pending;
    atomic_bool       apps_ignore_cache;
    atomic_bool       apps_wipe_pending;
    atomic_bool       files_full_rescan;
    atomic_bool       files_wake_pending;

    // Published scan result and pending file delta, shared with the main-thread drains.
    pthread_mutex_t   pend_mu;
    char             *apps_tsv;
    uint64_t          apps_len;
    char             *files_tsv;
    uint64_t          files_len;
    WatchPaths        changed;

    // Scanner and debounce scratch, owned by apps_scan_q / watch_q respectively.
    char             *apps_scratch;
    char             *files_scratch;
    char             *file_set[WATCH_FILE_SET_CAP];
    uint32_t          file_set_count;
} WatchState;

static WatchState *g_watch = NULL;
static pthread_mutex_t g_watch_mu = PTHREAD_MUTEX_INITIALIZER;

static inline uint64_t watch_fnv(const char *s, size_t n) {
    return g2_fnv1a64_nonzero(s, n);
}

// -----------------------------------------------------------------------------
// Zero-allocation path filter, matching src/index.blood's is_excluded_dir table exactly.
// -----------------------------------------------------------------------------

static inline bool ci_ends_with(const char *s, size_t n, const char *suffix, size_t sn) {
    return n >= sn && strncasecmp(s + (n - sn), suffix, sn) == 0;
}

static bool excluded_dir_name(const char *s, size_t n) {
    if (n == 0 || s[0] == '.') return true;
    if (n >= 8u && ci_ends_with(s, n, ".noindex", 8u)) return true;
    switch (n) {
        case 4:  return memcmp(s, "Pods", 4) == 0 || memcmp(s, "dist", 4) == 0 ||
                        memcmp(s, "objs", 4) == 0 || memcmp(s, "venv", 4) == 0;
        case 5:  return memcmp(s, "build", 5) == 0 || memcmp(s, "packs", 5) == 0 ||
                        memcmp(s, "Music", 5) == 0 || memcmp(s, "cache", 5) == 0 ||
                        memcmp(s, "Cache", 5) == 0;
        case 6:  return memcmp(s, "target", 6) == 0 || memcmp(s, "Caches", 6) == 0 ||
                        memcmp(s, "vendor", 6) == 0 || memcmp(s, "Movies", 6) == 0;
        case 7:  return memcmp(s, "Library", 7) == 0 || memcmp(s, "derived", 7) == 0;
        case 8:  return memcmp(s, "Pictures", 8) == 0 || memcmp(s, "GPUCache", 8) == 0 ||
                        memcmp(s, "Carthage", 8) == 0;
        case 9:  return memcmp(s, "worktrees", 9) == 0 || memcmp(s, "zig-cache", 9) == 0 ||
                        memcmp(s, "elm-stuff", 9) == 0 || memcmp(s, "artifacts", 9) == 0;
        case 10: return memcmp(s, "Code Cache", 10) == 0 || memcmp(s, "xcuserdata", 10) == 0;
        case 11: return memcmp(s, "DerivedData", 11) == 0 || memcmp(s, "__pycache__", 11) == 0;
        case 12: return memcmp(s, "Applications", 12) == 0 || memcmp(s, "node_modules", 12) == 0;
        case 13: return memcmp(s, "site-packages", 13) == 0 || memcmp(s, "oss-harnesses", 13) == 0;
        case 14: return memcmp(s, "__pypackages__", 14) == 0;
        case 16: return memcmp(s, "bower_components", 16) == 0;
        case 17: return memcmp(s, "cmake-build-debug", 17) == 0;
        case 19: return memcmp(s, "cmake-build-release", 19) == 0;
        default: return false;
    }
}

// Bundle interiors are never indexed: they are single leaf entries owned by idx_is_bundle.
static bool bundle_suffix(const char *s, size_t n) {
    return ci_ends_with(s, n, ".xcodeproj", 10u) || ci_ends_with(s, n, ".xcworkspace", 12u) ||
           ci_ends_with(s, n, ".framework", 10u) || ci_ends_with(s, n, ".bundle", 7u) ||
           ci_ends_with(s, n, ".pkg", 4u) || ci_ends_with(s, n, ".photoslibrary", 14u) ||
           ci_ends_with(s, n, ".screenstudio", 13u) || ci_ends_with(s, n, ".mindnode", 9u);
}

static bool files_path_allowed(const WatchState *w, const char *p, FSEventStreamEventFlags flags) {
    size_t plen = strlen(p);
    if (plen == 0 || plen >= PATH_MAX) return false;
    for (size_t i = 0; i < plen; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == '\t' || c == '\r' || c == '\n') return false;
    }
    size_t rlen = 0;
    if (watch_match_root(&w->roots, p, &rlen) < 0) return false;
    const char *rel = p + rlen;
    while (*rel == '/') rel++;
    if (*rel == '\0') return false;   // the root itself (handled by watch_files_cb)

    bool is_dir = (flags & (kFSEventStreamEventFlagItemIsDir | kFSEventStreamEventFlagMustScanSubDirs)) != 0;
    uint32_t depth = 0;
    const char *c = rel;
    for (;;) {
        const char *slash = strchr(c, '/');
        size_t n = slash ? (size_t)(slash - c) : strlen(c);
        if (n == 0 || c[0] == '.') return false;
        if (ci_ends_with(c, n, ".app", 4u)) return false;
        if (++depth > WATCH_MAX_DEPTH) return false;
        if (!slash) {
            if (is_dir && excluded_dir_name(c, n)) return false;
            return true;
        }
        if (bundle_suffix(c, n)) return false;
        if (excluded_dir_name(c, n)) return false;
        c = slash + 1;
    }
}

// -----------------------------------------------------------------------------
// Open-addressed set of the unique paths waiting for one debounced lstat pass.
// -----------------------------------------------------------------------------

static bool file_set_add(WatchState *w, const char *p, size_t n) {
    if (n == 0 || n >= PATH_MAX) return false;
    if (w->file_set_count >= WATCH_FILE_SET_CAP - 1u) return false;
    uint32_t mask = WATCH_FILE_SET_CAP - 1u;
    uint32_t i = (uint32_t)(watch_fnv(p, n) & mask);
    for (uint32_t k = 0; k < WATCH_FILE_SET_CAP; k++) {
        uint32_t ix = (i + k) & mask;
        char *e = w->file_set[ix];
        if (!e) {
            char *copy = malloc(n + 1u);
            if (!copy) return false;
            memcpy(copy, p, n);
            copy[n] = '\0';
            w->file_set[ix] = copy;
            w->file_set_count++;
            return true;
        }
        if (strlen(e) == n && memcmp(e, p, n) == 0) return true;
    }
    return false;
}

static void file_set_clear(WatchState *w) {
    for (uint32_t i = 0; i < WATCH_FILE_SET_CAP; i++) {
        free(w->file_set[i]);
        w->file_set[i] = NULL;
    }
    w->file_set_count = 0;
}

// -----------------------------------------------------------------------------
// FSEvents streams
// -----------------------------------------------------------------------------

static void watch_apps_cb(
    ConstFSEventStreamRef stream, void *info, size_t num_events,
    void *event_paths, const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]
);

static void watch_files_cb(
    ConstFSEventStreamRef stream, void *info, size_t num_events,
    void *event_paths, const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]
);

static void arm_apps_timer(WatchState *w);
static void arm_files_timer(WatchState *w);

static void stream_stop(FSEventStreamRef *ref) {
    if (!*ref) return;
    FSEventStreamStop(*ref);
    FSEventStreamInvalidate(*ref);
    FSEventStreamRelease(*ref);
    *ref = NULL;
}

// The five catalog roots, directory granularity: FSEvents is recursive under each one, so a 500 MB
// bundle copy costs one callback instead of thousands.
static FSEventStreamRef apps_stream_create(WatchState *w) {
    char home_apps[PATH_MAX];
    (void)snprintf(home_apps, sizeof(home_apps), "%s/Applications", w->home);
    const char *roots[5] = {
        "/Applications",
        "/System/Applications",
        "/System/Applications/Utilities",
        "/System/Library/CoreServices/Applications",
        home_apps,
    };
    CFMutableArrayRef paths = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (!paths) return NULL;
    for (int i = 0; i < 5; i++) {
        struct stat st;
        if (stat(roots[i], &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        CFStringRef s = CFStringCreateWithFileSystemRepresentation(NULL, roots[i]);
        if (s) {
            CFArrayAppendValue(paths, s);
            CFRelease(s);
        }
    }
    if (CFArrayGetCount(paths) == 0) {
        CFRelease(paths);
        return NULL;
    }
    FSEventStreamContext ctx = { 0, w, NULL, NULL, NULL };
    FSEventStreamRef stream = FSEventStreamCreate(
        NULL, watch_apps_cb, &ctx, paths,
        kFSEventStreamEventIdSinceNow, 0.25,
        kFSEventStreamCreateFlagWatchRoot | kFSEventStreamCreateFlagNoDefer
    );
    CFRelease(paths);
    if (!stream) return NULL;
    FSEventStreamSetDispatchQueue(stream, w->watch_q);
    if (!FSEventStreamStart(stream)) {
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        return NULL;
    }
    return stream;
}

// File granularity with raw UTF-8 C strings (no kFSEventStreamCreateFlagUseCFTypes), so a 5,000-file
// build in target/ costs zero CFString/ARC allocations before the C filter drops every path.
static FSEventStreamRef files_stream_create(WatchState *w) {
    if (w->roots.len == 0) return NULL;
    CFMutableArrayRef paths = CFArrayCreateMutable(NULL, (CFIndex)w->roots.len, &kCFTypeArrayCallBacks);
    if (!paths) return NULL;
    for (uint32_t i = 0; i < w->roots.len; i++) {
        struct stat st;
        if (stat(w->roots.items[i], &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        CFStringRef s = CFStringCreateWithFileSystemRepresentation(NULL, w->roots.items[i]);
        if (s) { CFArrayAppendValue(paths, s); CFRelease(s); }
    }
    if (CFArrayGetCount(paths) == 0) { CFRelease(paths); return NULL; }
    FSEventStreamContext ctx = { 0, w, NULL, NULL, NULL };
    FSEventStreamRef stream = FSEventStreamCreate(
        NULL, watch_files_cb, &ctx, paths,
        kFSEventStreamEventIdSinceNow, 0.25,
        kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
        kFSEventStreamCreateFlagWatchRoot
    );
    CFRelease(paths);
    if (!stream) return NULL;
    FSEventStreamSetDispatchQueue(stream, w->watch_q);
    if (!FSEventStreamStart(stream)) {
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        return NULL;
    }
    return stream;
}

// -----------------------------------------------------------------------------
// Apps: 400 ms trailing debounce, single-flight scan on apps_scan_q
// -----------------------------------------------------------------------------

static void watch_apps_scan_loop(WatchState *w);

static void watch_kick_apps_scan(WatchState *w) {
    if (atomic_load(&w->shutdown)) return;
    if (atomic_exchange(&w->apps_inflight, true)) return;
    dispatch_async(w->apps_scan_q, ^{
        watch_apps_scan_loop(w);
    });
}

static void arm_apps_timer(WatchState *w) {
    if (atomic_load(&w->shutdown)) return;
    if (!w->apps_timer) {
        w->apps_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, w->watch_q);
        if (!w->apps_timer) return;
        dispatch_source_set_event_handler(w->apps_timer, ^{
            if (atomic_load(&w->shutdown)) return;
            atomic_store(&w->apps_dirty, true);
            watch_kick_apps_scan(w);
        });
        dispatch_resume(w->apps_timer);
    }
    // Trailing: each new event pushes the deadline out, so a copy in progress settles first.
    dispatch_source_set_timer(
        w->apps_timer,
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)((uint64_t)WATCH_APPS_DEBOUNCE_MS * NSEC_PER_MSEC)),
        DISPATCH_TIME_FOREVER,
        (uint64_t)WATCH_TIMER_LEEWAY_MS * NSEC_PER_MSEC
    );
}

static void watch_apps_cb(
    ConstFSEventStreamRef stream, void *info, size_t num_events,
    void *event_paths, const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]
) {
    (void)stream;
    (void)num_events;
    (void)event_paths;
    (void)flags;
    (void)ids;
    WatchState *w = (WatchState *)info;
    if (!w || atomic_load(&w->shutdown)) return;
    arm_apps_timer(w);
}

static void watch_app_changed_cb(void *ctx, const uint8_t *path, uint32_t len) {
    WatchState *w = (WatchState *)ctx;
    if (!w || !path || len == 0) return;
    pthread_mutex_lock(&w->pend_mu);
    watch_paths_add(&w->changed, (const char *)path, len);
    pthread_mutex_unlock(&w->pend_mu);
}

static void watch_apps_scan_loop(WatchState *w) {
    while (!atomic_load(&w->shutdown) && atomic_exchange(&w->apps_dirty, false)) {
        uint64_t ignore = atomic_exchange(&w->apps_ignore_cache, false) ? 1u : 0u;
        uint64_t n = gui2_sys_scan_apps_ex(
            (const uint8_t *)w->cache, (uint64_t)strlen(w->cache), ignore,
            (uint8_t *)w->apps_scratch, WATCH_APPS_TSV_CAP,
            watch_app_changed_cb, w
        );
        pthread_mutex_lock(&w->pend_mu);
        if (n > WATCH_APPS_TSV_CAP) n = WATCH_APPS_TSV_CAP;
        if (n) memcpy(w->apps_tsv, w->apps_scratch, (size_t)n);
        w->apps_len = n;
        pthread_mutex_unlock(&w->pend_mu);
        if (!atomic_exchange(&w->apps_wake_pending, true) && w->notify) {
            w->notify(w->ctx, SWITCHBLADE_MENU_APPS_READY);
        }
    }
    atomic_store(&w->apps_inflight, false);
    // A dirty flag set between the loop test and the inflight clear must still schedule a scan.
    if (atomic_load(&w->apps_dirty)) watch_kick_apps_scan(w);
}

// -----------------------------------------------------------------------------
// Files: 250 ms trailing debounce, lstat resolution, F fallback
// -----------------------------------------------------------------------------

static void watch_files_flush(WatchState *w);

static void arm_files_timer(WatchState *w) {
    if (atomic_load(&w->shutdown)) return;
    if (!w->files_timer) {
        w->files_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, w->watch_q);
        if (!w->files_timer) return;
        dispatch_source_set_event_handler(w->files_timer, ^{
            if (atomic_load(&w->shutdown)) return;
            watch_files_flush(w);
        });
        dispatch_resume(w->files_timer);
    }
    dispatch_source_set_timer(
        w->files_timer,
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)((uint64_t)WATCH_FILES_DEBOUNCE_MS * NSEC_PER_MSEC)),
        DISPATCH_TIME_FOREVER,
        (uint64_t)WATCH_TIMER_LEEWAY_MS * NSEC_PER_MSEC
    );
}

static void watch_files_cb(
    ConstFSEventStreamRef stream, void *info, size_t num_events,
    void *event_paths, const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]
) {
    (void)stream;
    (void)ids;
    WatchState *w = (WatchState *)info;
    if (!w || atomic_load(&w->shutdown)) return;
    const char *const *paths = (const char *const *)event_paths;
    if (!paths) return;
    bool changed = false;
    for (size_t i = 0; i < num_events; i++) {
        const char *p = paths[i];
        if (!p) continue;
        bool must_scan = (flags[i] & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagEventIdsWrapped)) != 0;
        // A root change or a dropped-events/wrap notice on a watched root (or an ancestor like "/")
        // has no per-file delta and must rescan before files_path_allowed skips the root itself.
        if ((flags[i] & kFSEventStreamEventFlagRootChanged) ||
            (must_scan && watch_path_covers_root(&w->roots, p))) {
            atomic_store(&w->files_full_rescan, true);
            changed = true;
            continue;
        }
        // Filter first: a kernel coalesce inside target/ or Library/Caches/ must never force a re-walk.
        if (!files_path_allowed(w, p, flags[i])) continue;
        changed = true;
        if (must_scan) atomic_store(&w->files_full_rescan, true);
        if (!file_set_add(w, p, strlen(p))) atomic_store(&w->files_full_rescan, true);
    }
    if (changed) arm_files_timer(w);
}

static void watch_files_flush(WatchState *w) {
    if (atomic_load(&w->shutdown)) return;
    bool full = atomic_exchange(&w->files_full_rescan, false);
    char *out = w->files_scratch;
    size_t used = 0;
    if (full) {
        memcpy(out, "F\t\n", 3);
        used = 3;
    } else {
        G2DatalessGuard dl = g2_dataless_enter();
        for (uint32_t i = 0; i < WATCH_FILE_SET_CAP; i++) {
            const char *p = w->file_set[i];
            if (!p) continue;
            struct stat st;
            bool exists = (lstat(p, &st) == 0);
            bool is_link = exists && S_ISLNK(st.st_mode);
            char tag;
            if (!exists || is_link) tag = 'D';
            else if (S_ISDIR(st.st_mode)) tag = !watch_path_matches_disk(p) ? 'D' : (g2_flags_dataless(st.st_flags) ? 'L' : 'U');
            else if (S_ISREG(st.st_mode)) tag = watch_path_matches_disk(p) ? 'U' : 'D';
            else continue;
            char remapped[PATH_MAX];
            const char *emit = watch_remap_to_raw_root(&w->roots, &w->raw_roots, p, remapped, sizeof(remapped));
            // Do not tombstone a live symlink ancestor (e.g. ~/Dropbox) of an included root, or
            // remove_path would drop the indexed descendants under ~/Dropbox/Work.
            if (is_link && watch_path_covers_root(&w->raw_roots, emit)) continue;
            size_t plen = strlen(emit);
            if (used + 3u + plen + 1u > WATCH_FILES_TSV_CAP) {
                // More unique paths than one delta can carry: escalate to a full re-walk instead of
                // ever emitting a truncated row.
                memcpy(out, "F\t\n", 3);
                used = 3;
                break;
            }
            out[used++] = tag;
            out[used++] = '\t';
            memcpy(out + used, emit, plen);
            used += plen;
            out[used++] = '\n';
        }
        g2_dataless_leave(dl);
    }
    file_set_clear(w);
    if (used == 0) return;
    bool full_out = (used == 3u && memcmp(out, "F\t\n", 3) == 0);
    pthread_mutex_lock(&w->pend_mu);
    bool already_full = (w->files_len == 3u && memcmp(w->files_tsv, "F\t\n", 3) == 0);
    if (!already_full) {
        if (full_out || w->files_len + used > WATCH_FILES_TSV_CAP) {
            memcpy(w->files_tsv, "F\t\n", 3);
            w->files_len = 3;
        } else {
            memcpy(w->files_tsv + w->files_len, out, used);
            w->files_len += used;
        }
    }
    pthread_mutex_unlock(&w->pend_mu);
    if (!atomic_exchange(&w->files_wake_pending, true) && w->notify) {
        w->notify(w->ctx, SWITCHBLADE_MENU_FILES_CHANGED);
    }
}

// -----------------------------------------------------------------------------
// $HOME vnode source: bootstrap the ~/Applications watch when the folder appears
// -----------------------------------------------------------------------------

static void watch_stop_home_vnode(WatchState *w) {
    if (w->home_src) {
        dispatch_source_cancel(w->home_src);
        w->home_src = NULL;
    } else if (w->home_fd >= 0) {
        close(w->home_fd);
        w->home_fd = -1;
    }
}

static void watch_home_changed(WatchState *w) {
    if (atomic_load(&w->shutdown) || w->home_apps_watched) return;
    char apps[PATH_MAX];
    (void)snprintf(apps, sizeof(apps), "%s/Applications", w->home);
    struct stat st;
    if (stat(apps, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    w->home_apps_watched = true;
    watch_stop_home_vnode(w);
    stream_stop(&w->apps_stream);
    w->apps_stream = apps_stream_create(w);
    arm_apps_timer(w);
}

static void watch_setup_home_vnode(WatchState *w) {
    if (w->home[0] == '\0') return;
    char apps[PATH_MAX];
    (void)snprintf(apps, sizeof(apps), "%s/Applications", w->home);
    struct stat st;
    w->home_apps_watched = (stat(apps, &st) == 0 && S_ISDIR(st.st_mode));
    if (w->home_apps_watched) return;
    int fd = open(w->home, O_EVTONLY | O_CLOEXEC);
    if (fd < 0) return;
    dispatch_source_t src = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd,
        DISPATCH_VNODE_WRITE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_DELETE, w->watch_q
    );
    if (!src) {
        close(fd);
        return;
    }
    w->home_fd = -1;
    dispatch_source_set_event_handler(src, ^{
        watch_home_changed(w);
    });
    dispatch_source_set_cancel_handler(src, ^{
        close(fd);
    });
    dispatch_resume(src);
    w->home_src = src;
}

static void watch_setup(WatchState *w) {
    if (atomic_load(&w->shutdown)) return;
    w->apps_stream = apps_stream_create(w);
    w->files_stream = files_stream_create(w);
    watch_setup_home_vnode(w);
    // Publish a first catalog immediately so the panel never waits for the first filesystem event.
    atomic_store(&w->apps_dirty, true);
    watch_kick_apps_scan(w);
}

// -----------------------------------------------------------------------------
// C entry points (shell_mac.m exports them as the blood_mac_watch_* ABI)
// -----------------------------------------------------------------------------

uint64_t gui2_watch_start(
    void *ctx, Gui2AsyncNotifyCb notify, Gui2IconPathCb evict, Gui2IconWipeCb wipe,
    const uint8_t *home, uint64_t home_len,
    const uint8_t *custom_root, uint64_t root_len,
    const uint8_t *cache_path, uint64_t cache_len,
    bool headless
) {
    if (headless || !notify) return 0;
    if (home_len == 0 || home_len >= PATH_MAX) return 0;
    if (cache_len >= sizeof(((WatchState *)0)->cache) || (root_len > 0 && !custom_root)) return 0;

    WatchState *w = calloc(1, sizeof(WatchState));
    if (!w) return 0;
    w->home_fd = -1;
    w->ctx = ctx;
    w->notify = notify;
    w->evict = evict;
    w->wipe = wipe;
    w->headless = headless;
    if (!watch_copy_path(w->home, home, home_len)) { free(w); return 0; }
    if (root_len > 0) {
        for (uint64_t off = 0; off < root_len; ) {
            const uint8_t *nul = memchr(custom_root + off, 0, (size_t)(root_len - off));
            uint64_t slen = nul ? (uint64_t)(nul - (custom_root + off)) : (root_len - off);
            if (slen > 0) watch_add_root(&w->roots, &w->raw_roots, custom_root + off, slen);
            off += slen + (nul ? 1u : 0u);
        }
    } else {
        watch_add_root(&w->roots, &w->raw_roots, home, home_len);
    }
    if (cache_len > 0 && !watch_copy_path(w->cache, cache_path, cache_len)) {
        watch_paths_free(&w->roots); watch_paths_free(&w->raw_roots); free(w); return 0;
    }
    pthread_mutex_init(&w->pend_mu, NULL);
    atomic_init(&w->shutdown, false);
    atomic_init(&w->apps_dirty, false);
    atomic_init(&w->apps_inflight, false);
    atomic_init(&w->apps_wake_pending, false);
    atomic_init(&w->apps_ignore_cache, false);
    atomic_init(&w->apps_wipe_pending, false);
    atomic_init(&w->files_full_rescan, false);
    atomic_init(&w->files_wake_pending, false);
    w->apps_tsv = malloc(WATCH_APPS_TSV_CAP);
    w->apps_scratch = malloc(WATCH_APPS_TSV_CAP);
    w->files_tsv = malloc(WATCH_FILES_TSV_CAP);
    w->files_scratch = malloc(WATCH_FILES_TSV_CAP);
    w->watch_q = g2_serial_queue("com.kitlangton.switchblade.watch", QOS_CLASS_UTILITY);
    w->apps_scan_q = g2_serial_queue("com.kitlangton.switchblade.apps-scan", QOS_CLASS_UTILITY);
    if (!w->apps_tsv || !w->apps_scratch || !w->files_tsv || !w->files_scratch ||
        !w->watch_q || !w->apps_scan_q) {
        free(w->apps_tsv);
        free(w->apps_scratch);
        free(w->files_tsv);
        free(w->files_scratch);
        watch_paths_free(&w->roots);
        watch_paths_free(&w->raw_roots);
        pthread_mutex_destroy(&w->pend_mu);
        free(w);
        return 0;
    }

    pthread_mutex_lock(&g_watch_mu);
    if (g_watch) {
        pthread_mutex_unlock(&g_watch_mu);
        free(w->apps_tsv);
        free(w->apps_scratch);
        free(w->files_tsv);
        free(w->files_scratch);
        watch_paths_free(&w->roots);
        watch_paths_free(&w->raw_roots);
        pthread_mutex_destroy(&w->pend_mu);
        free(w);
        return 1;
    }
    g_watch = w;
    pthread_mutex_unlock(&g_watch_mu);

    dispatch_async(w->watch_q, ^{
        watch_setup(w);
    });
    return 1;
}

// Safe to call from blood_ui_close before the shell frees anything: every stream, timer and vnode
// source is torn down on watch_q, and the serial scan queue is drained before the state is freed.
uint64_t switchblade_mac_watch_stop(uint64_t host) {
    (void)host;
    pthread_mutex_lock(&g_watch_mu);
    WatchState *w = g_watch;
    g_watch = NULL;
    pthread_mutex_unlock(&g_watch_mu);
    if (!w) return 0;
    atomic_store(&w->shutdown, true);

    dispatch_sync(w->watch_q, ^{
        stream_stop(&w->apps_stream);
        stream_stop(&w->files_stream);
        if (w->apps_timer) {
            dispatch_source_cancel(w->apps_timer);
            w->apps_timer = NULL;
        }
        if (w->files_timer) {
            dispatch_source_cancel(w->files_timer);
            w->files_timer = NULL;
        }
        watch_stop_home_vnode(w);
        file_set_clear(w);
    });
    // The scanner may still hold the state; this also drains any block queued behind it.
    dispatch_sync(w->apps_scan_q, ^{});

    pthread_mutex_lock(&w->pend_mu);
    WatchPaths changed = w->changed;
    memset(&w->changed, 0, sizeof(w->changed));
    pthread_mutex_unlock(&w->pend_mu);
    watch_paths_free(&changed);
    watch_paths_free(&w->roots);
    watch_paths_free(&w->raw_roots);
    pthread_mutex_destroy(&w->pend_mu);
    free(w->apps_tsv);
    free(w->apps_scratch);
    free(w->files_tsv);
    free(w->files_scratch);
    free(w);
    return 1;
}

uint64_t switchblade_mac_apps_request_rescan(uint64_t host, uint64_t discard_cache) {
    if (!switchblade_desktop_live_host(host)) return 0;
    WatchState *w = g_watch;
    if (!w || atomic_load(&w->shutdown)) return 0;
    if (discard_cache) {
        atomic_store(&w->apps_ignore_cache, true);
        atomic_store(&w->apps_wipe_pending, true);
    }
    atomic_store(&w->apps_dirty, true);
    dispatch_async(w->watch_q, ^{
        watch_kick_apps_scan(w);
    });
    return 1;
}

// Main thread: copies the latest catalog snapshot and evicts the icons of just the changed .app
// bundles (or the whole atlas after a discarded cache), so untouched icons never flash.
uint64_t switchblade_mac_watch_drain_apps(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!switchblade_desktop_live_host(host)) return 0;
    WatchState *w = g_watch;
    if (!w || !buf || cap == 0) return 0;
    // Clear the wake latch before reading: a scan that publishes after this point must notify again.
    atomic_store(&w->apps_wake_pending, false);
    if (atomic_exchange(&w->apps_wipe_pending, false) && w->wipe) w->wipe(w->ctx);

    WatchPaths changed;
    memset(&changed, 0, sizeof(changed));
    uint64_t n = 0;
    pthread_mutex_lock(&w->pend_mu);
    n = (w->apps_len < cap) ? w->apps_len : cap;
    while (n > 0 && w->apps_tsv[n - 1] != '\n') n--;
    if (n) memcpy(buf, w->apps_tsv, (size_t)n);
    w->apps_len = 0;
    changed = w->changed;
    memset(&w->changed, 0, sizeof(w->changed));
    pthread_mutex_unlock(&w->pend_mu);

    if (w->evict) {
        for (uint32_t i = 0; i < changed.len; i++) {
            w->evict(w->ctx, (const uint8_t *)changed.items[i], (uint32_t)strlen(changed.items[i]));
        }
    }
    watch_paths_free(&changed);
    return n;
}

// Evict cached icon-atlas tiles and thumbnails for drained file-delta rows on the main thread
// (after releasing pend_mu) so overwritten images refresh while untouched ones stay cached.
static void watch_evict_drained_files(WatchState *w, const uint8_t *buf, size_t len) {
    if (!w || !buf || len == 0u || (!w->evict && !w->wipe)) return;
    size_t off = 0u;
    while (off < len) {
        const uint8_t *nl = (const uint8_t *)memchr(buf + off, '\n', len - off);
        size_t line_len = nl ? (size_t)(nl - (buf + off)) : (len - off);
        const uint8_t *line = buf + off;
        if (line_len >= 2u && line[1] == (uint8_t)'\t') {
            if (line[0] == (uint8_t)'F') {
                if (w->wipe) w->wipe(w->ctx);
                return;
            }
            if ((line[0] == (uint8_t)'U' || line[0] == (uint8_t)'L' || line[0] == (uint8_t)'D') && line_len > 2u && w->evict) {
                w->evict(w->ctx, line + 2u, (uint32_t)(line_len - 2u));
            }
        }
        off += line_len + (nl ? 1u : 0u);
    }
}

uint64_t switchblade_mac_watch_drain_files(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!switchblade_desktop_live_host(host)) return 0;
    WatchState *w = g_watch;
    if (!w || !buf || cap == 0) return 0;
    atomic_store(&w->files_wake_pending, false);
    uint64_t n = 0;
    pthread_mutex_lock(&w->pend_mu);
    n = (w->files_len < cap) ? w->files_len : cap;
    while (n > 0 && w->files_tsv[n - 1] != '\n') n--;
    if (n) memcpy(buf, w->files_tsv, (size_t)n);
    w->files_len = 0;
    pthread_mutex_unlock(&w->pend_mu);
    watch_evict_drained_files(w, buf, (size_t)n);
    return n;
}
