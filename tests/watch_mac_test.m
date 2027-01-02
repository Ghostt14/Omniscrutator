// Regression tests for macOS file watcher root resolution, case-only renames, and dropped events.
// Run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework CoreServices \
//     tests/watch_mac_test.m -o /tmp/watch_mac_test && /tmp/watch_mac_test
#include <assert.h>
#include <stdio.h>
#include <stdatomic.h>
#include "switchblade_mac_util.h"
static _Atomic bool g_fake_dataless_flag = false;
static bool fake_flags_dataless(uint32_t flags) {
    return atomic_load(&g_fake_dataless_flag) || g2_flags_dataless(flags);
}
#define g2_flags_dataless fake_flags_dataless
#include "watch_mac.m"
#undef g2_flags_dataless

uint64_t switchblade_desktop_live_host(uint64_t h) { return h; }

static const uint8_t *g_stub_apps_data = NULL;
static size_t g_stub_apps_len = 0;
static uint64_t g_stub_last_cap = 0;
static uint64_t g_stub_last_ignore = 0;
static int g_stub_notify_apps = 0;

uint64_t gui2_sys_scan_apps_ex(
    const uint8_t *c, uint64_t cl, uint64_t ig,
    uint8_t *b, uint64_t cap,
    void (*cb)(void *, const uint8_t *, uint32_t), void *ctx
) {
    (void)c; (void)cl; (void)cb; (void)ctx;
    g_stub_last_cap = cap;
    g_stub_last_ignore = ig;
    if (!g_stub_apps_data || g_stub_apps_len == 0 || !b || cap == 0) return 0;
    size_t n = g2_utf8_floor(g_stub_apps_data, g_stub_apps_len, (size_t)cap);
    if (n > 0) memcpy(b, g_stub_apps_data, n);
    return (uint64_t)n;
}

static void noop_notify(void *ctx, int32_t code) {
    (void)ctx;
    if (code == SWITCHBLADE_MENU_APPS_READY) g_stub_notify_apps++;
}

static WatchState *make_state(void) {
    WatchState *w = calloc(1, sizeof(*w));
    assert(w != NULL);
    w->home_fd = -1;
    w->notify = noop_notify;
    w->apps_tsv = malloc(WATCH_APPS_TSV_CAP);
    w->apps_scratch = malloc(WATCH_APPS_TSV_CAP);
    w->files_tsv = malloc(WATCH_FILES_TSV_CAP);
    w->files_scratch = malloc(WATCH_FILES_TSV_CAP);
    assert(w->apps_tsv && w->apps_scratch && w->files_tsv && w->files_scratch);
    pthread_mutex_init(&w->pend_mu, NULL);
    atomic_init(&w->shutdown, false);
    atomic_init(&w->apps_dirty, false);
    atomic_init(&w->apps_inflight, false);
    atomic_init(&w->apps_wake_pending, false);
    atomic_init(&w->apps_ignore_cache, false);
    atomic_init(&w->apps_wipe_pending, false);
    atomic_init(&w->files_full_rescan, false);
    atomic_init(&w->files_wake_pending, false);
    w->watch_q = dispatch_queue_create("switchblade.test.watch", DISPATCH_QUEUE_SERIAL);
    assert(w->watch_q != NULL);
    return w;
}

static void destroy_state(WatchState *w) {
    atomic_store(&w->shutdown, true);
    dispatch_sync(w->watch_q, ^{
        if (w->files_timer) {
            dispatch_source_cancel(w->files_timer);
            w->files_timer = NULL;
        }
        file_set_clear(w);
    });
    watch_paths_free(&w->changed);
    watch_paths_free(&w->roots);
    watch_paths_free(&w->raw_roots);
    pthread_mutex_destroy(&w->pend_mu);
    free(w->apps_tsv);
    free(w->apps_scratch);
    free(w->files_tsv);
    free(w->files_scratch);
    free(w);
}

static void touch_file(const char *path, mode_t mode) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, mode);
    assert(fd >= 0);
    close(fd);
}

static bool tsv_has_row(const WatchState *w, char tag, const char *path) {
    char want[PATH_MAX + 4];
    int n = snprintf(want, sizeof(want), "%c\t%s\n", tag, path);
    assert(n > 0 && (size_t)n < sizeof(want));
    size_t wlen = (size_t)n;
    size_t off = 0;
    while (off + wlen <= w->files_len) {
        if (memcmp(w->files_tsv + off, want, wlen) == 0) return true;
        const char *nl = memchr(w->files_tsv + off, '\n', (size_t)w->files_len - off);
        if (!nl) break;
        off = (size_t)(nl - w->files_tsv) + 1u;
    }
    return false;
}

static void flush_paths(WatchState *w, const char *const *paths, size_t n) {
    dispatch_sync(w->watch_q, ^{
        w->files_len = 0;
        for (size_t i = 0; i < n; i++) {
            assert(file_set_add(w, paths[i], strlen(paths[i])));
        }
        watch_files_flush(w);
    });
}

static bool send_one_rescan(WatchState *w, const char *path, FSEventStreamEventFlags flags) {
    __block bool full = false;
    dispatch_sync(w->watch_q, ^{
        atomic_store(&w->files_full_rescan, false);
        file_set_clear(w);
        FSEventStreamEventId id = 1;
        const char *one[] = { path };
        watch_files_cb(NULL, w, 1, one, &flags, &id);
        full = atomic_load(&w->files_full_rescan);
        if (w->files_timer) {
            dispatch_source_cancel(w->files_timer);
            w->files_timer = NULL;
        }
    });
    return full;
}

static void test_dropped_events(const char *base) {
    char root[PATH_MAX], root_slash[PATH_MAX], sub[PATH_MAX], caches[PATH_MAX];
    char lib[PATH_MAX], target[PATH_MAX], pics[PATH_MAX], shots[PATH_MAX], other[PATH_MAX];
    snprintf(root, sizeof(root), "%s/home", base);
    snprintf(root_slash, sizeof(root_slash), "%s/", root);
    snprintf(sub, sizeof(sub), "%s/sub", root);
    snprintf(caches, sizeof(caches), "%s/Library/Caches", root);
    snprintf(lib, sizeof(lib), "%s/Library", root);
    snprintf(target, sizeof(target), "%s/target", root);
    snprintf(pics, sizeof(pics), "%s/Pictures", root);
    snprintf(shots, sizeof(shots), "%s/Pictures/Shots", root);
    snprintf(other, sizeof(other), "%s/unrelated", base);
    assert(mkdir(root, 0700) == 0);

    WatchState *w = make_state();
    watch_add_root(&w->roots, &w->raw_roots, (const uint8_t *)root, strlen(root));

    FSEventStreamEventFlags dropped = kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped;
    assert(send_one_rescan(w, root, dropped));
    assert(send_one_rescan(w, root_slash, dropped));
    assert(send_one_rescan(w, "/", dropped));
    assert(send_one_rescan(w, base, kFSEventStreamEventFlagMustScanSubDirs));
    assert(send_one_rescan(w, "/", kFSEventStreamEventFlagEventIdsWrapped));
    assert(send_one_rescan(w, sub, dropped));

    // Excluded directories and unrelated paths must not trigger a full rescan.
    assert(!send_one_rescan(w, caches, dropped));
    assert(!send_one_rescan(w, lib, kFSEventStreamEventFlagMustScanSubDirs));
    assert(!send_one_rescan(w, target, kFSEventStreamEventFlagMustScanSubDirs));
    assert(!send_one_rescan(w, pics, dropped));
    assert(!send_one_rescan(w, other, dropped));

    // When a subfolder under an excluded dir is itself a watched root, a notice on the excluded
    // ancestor covers that root and must trigger a full rescan.
    assert(mkdir(pics, 0700) == 0);
    assert(mkdir(shots, 0700) == 0);
    watch_add_root(&w->roots, &w->raw_roots, (const uint8_t *)shots, strlen(shots));
    assert(send_one_rescan(w, pics, dropped));

    // A full-rescan flush supersedes earlier queued delta rows cleanly.
    dispatch_sync(w->watch_q, ^{
        const char *prior = "U\t/private/tmp/prior.txt\n";
        memcpy(w->files_tsv, prior, strlen(prior));
        w->files_len = strlen(prior);
        atomic_store(&w->files_full_rescan, true);
        watch_files_flush(w);
    });
    assert(w->files_len == 3u && memcmp(w->files_tsv, "F\t\n", 3) == 0);
    destroy_state(w);
}

static void test_case_only_rename(const char *base) {
    char docs[PATH_MAX], old_f[PATH_MAX], new_f[PATH_MAX];
    char old_d[PATH_MAX], new_d[PATH_MAX], old_child[PATH_MAX];
    char secret[PATH_MAX], nfc[PATH_MAX], link_p[PATH_MAX];
    snprintf(docs, sizeof(docs), "%s/case_docs", base);
    assert(mkdir(docs, 0700) == 0);
    snprintf(old_f, sizeof(old_f), "%s/readme.md", docs);
    snprintf(new_f, sizeof(new_f), "%s/README.md", docs);
    touch_file(old_f, 0600);
    assert(rename(old_f, new_f) == 0);

    snprintf(old_d, sizeof(old_d), "%s/project", docs);
    snprintf(new_d, sizeof(new_d), "%s/Project", docs);
    snprintf(old_child, sizeof(old_child), "%s/plan.txt", old_d);
    assert(mkdir(old_d, 0700) == 0);
    touch_file(old_child, 0600);
    assert(rename(old_d, new_d) == 0);

    snprintf(secret, sizeof(secret), "%s/secret.txt", docs);
    touch_file(secret, 0000);
    snprintf(nfc, sizeof(nfc), "%s/caf\xc3\xa9.txt", docs);
    touch_file(nfc, 0600);
    snprintf(link_p, sizeof(link_p), "%s/link.md", docs);
    assert(symlink(new_f, link_p) == 0);

    WatchState *w = make_state();
    watch_add_root(&w->roots, &w->raw_roots, (const uint8_t *)docs, strlen(docs));
    const char *batch[] = { old_f, new_f, old_d, new_d, old_child, secret, nfc, link_p };
    flush_paths(w, batch, sizeof(batch) / sizeof(batch[0]));
    assert(tsv_has_row(w, 'U', new_f));
    assert(tsv_has_row(w, 'D', old_f));
    assert(tsv_has_row(w, 'U', new_d));
    assert(tsv_has_row(w, 'D', old_d));
    assert(tsv_has_row(w, 'D', old_child));
    assert(tsv_has_row(w, 'U', secret));
    assert(tsv_has_row(w, 'U', nfc));
    assert(tsv_has_row(w, 'D', link_p));

    assert(chmod(secret, 0600) == 0);
    assert(unlink(new_f) == 0);
    const char *removed[] = { new_f };
    flush_paths(w, removed, 1);
    assert(tsv_has_row(w, 'D', new_f));
    destroy_state(w);
}

static void test_symlink_and_case_root_remap(const char *base) {
    char home[PATH_MAX], pics_real[PATH_MAX], pics_raw[PATH_MAX];
    char cloud[PATH_MAX], db_real[PATH_MAX], work_real[PATH_MAX], db_link[PATH_MAX], work_raw[PATH_MAX];
    snprintf(home, sizeof(home), "%s/remap_home", base);
    snprintf(pics_real, sizeof(pics_real), "%s/Pictures", home);
    snprintf(pics_raw, sizeof(pics_raw), "%s/pictures", home);
    snprintf(cloud, sizeof(cloud), "%s/cloud", base);
    snprintf(db_real, sizeof(db_real), "%s/Dropbox", cloud);
    snprintf(work_real, sizeof(work_real), "%s/Work", db_real);
    snprintf(db_link, sizeof(db_link), "%s/Dropbox", home);
    snprintf(work_raw, sizeof(work_raw), "%s/Work", db_link);
    assert(mkdir(home, 0700) == 0);
    assert(mkdir(pics_real, 0700) == 0);
    assert(mkdir(cloud, 0700) == 0);
    assert(mkdir(db_real, 0700) == 0);
    assert(mkdir(work_real, 0700) == 0);
    assert(symlink(db_real, db_link) == 0);

    char pic_file_real[PATH_MAX], pic_file_raw[PATH_MAX];
    char work_file_real[PATH_MAX], work_file_raw[PATH_MAX];
    char work_gone_real[PATH_MAX], work_gone_raw[PATH_MAX];
    snprintf(pic_file_real, sizeof(pic_file_real), "%s/shot.png", pics_real);
    snprintf(pic_file_raw, sizeof(pic_file_raw), "%s/shot.png", pics_raw);
    snprintf(work_file_real, sizeof(work_file_real), "%s/new.txt", work_real);
    snprintf(work_file_raw, sizeof(work_file_raw), "%s/new.txt", work_raw);
    snprintf(work_gone_real, sizeof(work_gone_real), "%s/gone.txt", work_real);
    snprintf(work_gone_raw, sizeof(work_gone_raw), "%s/gone.txt", work_raw);
    touch_file(pic_file_real, 0600);
    touch_file(work_file_real, 0600);

    struct stat ci_st;
    bool case_insensitive = (lstat(pics_raw, &ci_st) == 0);

    WatchState *w = make_state();
    watch_add_root(&w->roots, &w->raw_roots, (const uint8_t *)home, strlen(home));
    if (case_insensitive) {
        watch_add_root(&w->roots, &w->raw_roots, (const uint8_t *)pics_raw, strlen(pics_raw));
    }
    watch_add_root(&w->roots, &w->raw_roots, (const uint8_t *)work_raw, strlen(work_raw));
    // Duplicate resolved root is ignored.
    watch_add_root(&w->roots, &w->raw_roots, (const uint8_t *)work_real, strlen(work_real));
    assert(w->roots.len == (case_insensitive ? 3u : 2u));

    assert(files_path_allowed(w, work_file_real, kFSEventStreamEventFlagItemIsFile));
    if (case_insensitive) {
        assert(files_path_allowed(w, pic_file_real, kFSEventStreamEventFlagItemIsFile));
    }

    const char *batch[] = { work_file_real, work_gone_real, db_link, pic_file_real };
    flush_paths(w, batch, case_insensitive ? 4u : 3u);
    assert(tsv_has_row(w, 'U', work_file_raw));
    assert(tsv_has_row(w, 'D', work_gone_raw));
    assert(!tsv_has_row(w, 'D', db_link));
    if (case_insensitive) {
        assert(tsv_has_row(w, 'U', pic_file_raw));
    }
    destroy_state(w);
}

typedef struct {
    int evict_count;
    int wipe_count;
    char paths[4][PATH_MAX];
} EvictLog;

static void record_evict(void *ctx, const uint8_t *path, uint32_t len) {
    EvictLog *log = (EvictLog *)ctx;
    if (log->evict_count < 4 && len < PATH_MAX) {
        memcpy(log->paths[log->evict_count], path, len);
        log->paths[log->evict_count][len] = '\0';
    }
    log->evict_count++;
}

static void record_wipe(void *ctx) {
    ((EvictLog *)ctx)->wipe_count++;
}

static void test_drain_files_evicts_icons(void) {
    WatchState *w = make_state();
    EvictLog log = { 0 };
    w->ctx = &log;
    w->evict = record_evict;
    w->wipe = record_wipe;
    g_watch = w;

    const char *delta = "U\t/tmp/shot1.png\nD\t/tmp/shot2.png\n";
    memcpy(w->files_tsv, delta, strlen(delta));
    w->files_len = strlen(delta);
    uint8_t buf[256];
    uint64_t n = switchblade_mac_watch_drain_files(1u, buf, sizeof(buf));
    assert(n == strlen(delta));
    assert(log.evict_count == 2 && log.wipe_count == 0);
    assert(strcmp(log.paths[0], "/tmp/shot1.png") == 0);
    assert(strcmp(log.paths[1], "/tmp/shot2.png") == 0);

    memcpy(w->files_tsv, "F\t\n", 3);
    w->files_len = 3;
    n = switchblade_mac_watch_drain_files(1u, buf, sizeof(buf));
    assert(n == 3 && log.wipe_count == 1);

    g_watch = NULL;
    destroy_state(w);
}

static void test_package_leaves_and_dataless_guard(const char *base) {
    WatchState *w = make_state();
    watch_add_root(&w->roots, &w->raw_roots, (const uint8_t *)base, strlen(base));

    char ss_leaf[PATH_MAX], ss_inner[PATH_MAX], mn_leaf[PATH_MAX], mn_inner[PATH_MAX];
    snprintf(ss_leaf, sizeof(ss_leaf), "%s/Demo.screenstudio", base);
    snprintf(ss_inner, sizeof(ss_inner), "%s/Demo.ScreenStudio/recording.mp4", base);
    snprintf(mn_leaf, sizeof(mn_leaf), "%s/Plan.mindnode", base);
    snprintf(mn_inner, sizeof(mn_inner), "%s/Plan.MindNode/contents.xml", base);
    assert(files_path_allowed(w, ss_leaf, kFSEventStreamEventFlagItemIsDir));
    assert(!files_path_allowed(w, ss_inner, kFSEventStreamEventFlagItemIsFile));
    assert(files_path_allowed(w, mn_leaf, kFSEventStreamEventFlagItemIsDir));
    assert(!files_path_allowed(w, mn_inner, kFSEventStreamEventFlagItemIsFile));

    assert(g2_flags_dataless(SF_DATALESS));
    assert(g2_flags_dataless(SF_DATALESS | UF_COMPRESSED));
    assert(!g2_flags_dataless(UF_COMPRESSED));
    assert(!g2_flags_dataless(0u));
    assert(!g2_path_is_dataless(NULL));
    assert(!g2_path_is_dataless(""));
    assert(!g2_path_is_dataless(base));
    assert(!g2_path_bytes_dataless((const uint8_t *)base, strlen(base)));

    int proc_before = getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_PROCESS);
    int orig = getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD);
    assert(orig >= 0);
    const int policies[] = {
        IOPOL_MATERIALIZE_DATALESS_FILES_DEFAULT,
        IOPOL_MATERIALIZE_DATALESS_FILES_ON,
        IOPOL_MATERIALIZE_DATALESS_FILES_OFF,
    };
    for (size_t i = 0; i < sizeof(policies) / sizeof(policies[0]); i++) {
        assert(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD, policies[i]) == 0);
        G2DatalessGuard g = g2_dataless_enter();
        assert(getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD) ==
               IOPOL_MATERIALIZE_DATALESS_FILES_OFF);
        assert(getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_PROCESS) == proc_before);
        errno = EDEADLK;
        g2_dataless_leave(g);
        assert(errno == EDEADLK);
        assert(getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD) == policies[i]);
        assert(getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_PROCESS) == proc_before);
    }
    assert(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD, orig) == 0);

    // watch_files_flush restores the caller thread's dataless policy on exit.
    char note[PATH_MAX];
    snprintf(note, sizeof(note), "%s/plain.txt", base);
    touch_file(note, 0600);
    const char *note_p = note;
    dispatch_sync(w->watch_q, ^{
        int q_orig = getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD);
        assert(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                              IOPOL_MATERIALIZE_DATALESS_FILES_ON) == 0);
        w->files_len = 0;
        assert(file_set_add(w, note_p, strlen(note_p)));
        watch_files_flush(w);
        assert(getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD) ==
               IOPOL_MATERIALIZE_DATALESS_FILES_ON);
        assert(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD, q_orig) == 0);
    });
    assert(tsv_has_row(w, 'U', note));

    // An SF_DATALESS directory emits a leaf-only 'L' row so the indexer never descends into it.
    char cloud_dir[PATH_MAX];
    snprintf(cloud_dir, sizeof(cloud_dir), "%s/Offloaded", base);
    assert(mkdir(cloud_dir, 0700) == 0);
    const char *cloud_batch[] = { cloud_dir, note };
    atomic_store(&g_fake_dataless_flag, true);
    flush_paths(w, cloud_batch, 2u);
    atomic_store(&g_fake_dataless_flag, false);
    assert(tsv_has_row(w, 'L', cloud_dir));
    assert(tsv_has_row(w, 'U', note));
    destroy_state(w);
}

static uint8_t *make_fake_apps_tsv(size_t rows, size_t *out_len) {
    const size_t row_max = 256u;
    size_t cap = rows * row_max + 1u;
    uint8_t *buf = malloc(cap);
    assert(buf != NULL);
    size_t used = 0;
    for (size_t i = 0; i < rows; i++) {
        int n = snprintf(
            (char *)buf + used, cap - used,
            "/Applications/Sample Tool %04zu.app\t/Applications/Sample Tool %04zu.app\t"
            "/Applications\tcom.example.sample%04zu\tSample Tool %04zu\t\t"
            "alpha beta gamma delta epsilon zeta eta theta\t3\t1\t0\t1700000000\n",
            i, i, i, i
        );
        assert(n > 0 && (size_t)n < cap - used);
        used += (size_t)n;
    }
    *out_len = used;
    return buf;
}

static size_t count_newlines(const uint8_t *buf, size_t len) {
    size_t count = 0;
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n') count++;
    }
    return count;
}

static void test_apps_scan_capacity_and_drain(void) {
    // Matches HostReadOp.ScanApps / WatchDrainApps in src/host/host_surface.blood.
    const size_t host_cap = 1048576u;
    assert(WATCH_APPS_TSV_CAP == host_cap);

    WatchState *w = make_state();
    snprintf(w->cache, sizeof(w->cache), "/private/tmp/unused-catalog.tsv");
    g_watch = w;

    uint8_t *out = malloc(host_cap);
    assert(out != NULL);

    // Control (< 256 KiB) and large catalog (> 256 KiB, < 1 MiB) must both drain intact
    // for normal watched refreshes and cache-bypassing reloads.
    const size_t counts[] = { 100u, 2000u, 5000u };
    for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        size_t rows = counts[ci];
        size_t len = 0;
        uint8_t *tsv = make_fake_apps_tsv(rows, &len);
        if (rows == 100u) assert(len < 262144u);
        if (rows == 2000u) assert(len > 262144u && len < host_cap);
        if (rows == 5000u) assert(len > 786432u && len <= host_cap);

        g_stub_apps_data = tsv;
        g_stub_apps_len = len;
        for (int ignore = 0; ignore <= 1; ignore++) {
            g_stub_last_cap = 0;
            g_stub_last_ignore = 99u;
            g_stub_notify_apps = 0;
            atomic_store(&w->apps_ignore_cache, ignore != 0);
            atomic_store(&w->apps_dirty, true);
            watch_apps_scan_loop(w);

            assert(g_stub_last_cap == host_cap);
            assert(g_stub_last_ignore == (uint64_t)ignore);
            assert(g_stub_notify_apps == 1);

            uint64_t drained = switchblade_mac_watch_drain_apps(1u, out, host_cap);
            assert(drained == (uint64_t)len);
            assert(out[drained - 1] == '\n');
            assert(count_newlines(out, (size_t)drained) == rows);
            assert(memcmp(out, tsv, len) == 0);
            assert(switchblade_mac_watch_drain_apps(1u, out, host_cap) == 0u);
        }
        free(tsv);
    }

    // Over-capacity snapshot (> 1 MiB): drain must trim any partial trailing row to '\n'.
    size_t over_len = 0;
    uint8_t *over = make_fake_apps_tsv(7000u, &over_len);
    assert(over_len > host_cap);
    assert(over[host_cap - 1u] != '\n');
    g_stub_apps_data = over;
    g_stub_apps_len = over_len;
    atomic_store(&w->apps_dirty, true);
    watch_apps_scan_loop(w);
    uint64_t drained = switchblade_mac_watch_drain_apps(1u, out, host_cap);
    assert(drained > 0u && drained < host_cap);
    assert(out[drained - 1u] == '\n');
    assert(memcmp(out, over, (size_t)drained) == 0);
    assert(memchr(over + drained, '\n', host_cap - (size_t)drained) == NULL);

    // Smaller caller buffer also trims cleanly on a row boundary.
    atomic_store(&w->apps_dirty, true);
    watch_apps_scan_loop(w);
    uint64_t small = switchblade_mac_watch_drain_apps(1u, out, 500u);
    assert(small > 0u && small <= 500u && out[small - 1u] == '\n');
    assert(memcmp(out, over, (size_t)small) == 0);

    g_stub_apps_data = NULL;
    g_stub_apps_len = 0;
    free(over);
    free(out);
    g_watch = NULL;
    destroy_state(w);
}

int main(void) {
    char tmpl[] = "/private/tmp/sb_watch_mac_test.XXXXXX";
    char *base = mkdtemp(tmpl);
    assert(base != NULL);
    test_dropped_events(base);
    test_case_only_rename(base);
    test_symlink_and_case_root_remap(base);
    test_drain_files_evicts_icons();
    test_package_leaves_and_dataless_guard(base);
    test_apps_scan_capacity_and_drain();
    [NSFileManager.defaultManager removeItemAtPath:@(base) error:nil];
    printf("watch_mac_test: ok\n");
    return 0;
}
