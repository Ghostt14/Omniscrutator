#define _GNU_SOURCE
#include "watch_linux_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

// Live app + file discovery for Linux: one joinable watcher thread, one inotify fd, one self-pipe.
// 0% idle CPU (poll timeout -1 while clean), a 300 ms trailing debounce, and the same five
// switchblade_mac_watch_* symbols the macOS shim exports.

static LinuxWatch    *g_watch = NULL;
static pthread_mutex_t g_life_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool     g_apps_wake_pending  = false;
static atomic_bool     g_files_wake_pending = false;

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

// ============================================================================
// Debounced flush: every queued path is re-stat'ed, so bitmask history can't lie
// ============================================================================
static void scan_apps(LinuxWatch *w) {
    if (!w->apps_scratch) {
        w->apps_scratch = (uint8_t *)malloc(WL_APPS_TSV_CAP);
        if (!w->apps_scratch) return;
    }
    uint64_t n = gui2_linux_scan_apps_buf(w->apps_scratch, WL_APPS_TSV_CAP);
    if (n > WL_APPS_TSV_CAP) n = WL_APPS_TSV_CAP;
    pthread_mutex_lock(&w->mu);
    if (n > 0 && !w->apps_buf) {
        w->apps_buf = (uint8_t *)malloc(WL_APPS_TSV_CAP);
        if (!w->apps_buf) {
            pthread_mutex_unlock(&w->mu);
            return;
        }
    }
    if (n > 0) memcpy(w->apps_buf, w->apps_scratch, (size_t)n);
    w->apps_len = (size_t)n;
    w->apps_pending = true;
    pthread_mutex_unlock(&w->mu);
    if (!atomic_exchange(&g_apps_wake_pending, true)) {
        gui2_linux_shell_post_menu(w->host, GUI2_MENU_APPS_READY, 0);
    }
}

static void flush_files(LinuxWatch *w) {
    bool full = w->files_full;
    size_t rec = 0;
    size_t off = 0;
    if (!full && w->pending_len > 0 && !w->files_scratch) {
        w->files_scratch = (uint8_t *)malloc(WL_FILES_TSV_CAP);
        if (!w->files_scratch) full = true;
    }
    while (!full && off < w->pending_len) {
        uint8_t *nl = (uint8_t *)memchr(w->pending + off, '\n', w->pending_len - off);
        if (!nl) break;
        size_t l = (size_t)(nl - (w->pending + off));
        if (l > 0 && l + 4u < WL_PATH_CAP) {
            char path[WL_PATH_CAP];
            memcpy(path, w->pending + off, l);
            path[l] = 0;
            struct stat st;
            bool present = lstat(path, &st) == 0 && !S_ISLNK(st.st_mode) &&
                           (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode));
            if (rec + l + 3u > WL_FILES_TSV_CAP) {
                full = true;
                break;
            }
            w->files_scratch[rec++] = (uint8_t)(present ? 'U' : 'D');
            w->files_scratch[rec++] = (uint8_t)'\t';
            memcpy(w->files_scratch + rec, path, l);
            rec += l;
            w->files_scratch[rec++] = (uint8_t)'\n';
        }
        off += l + 1u;
    }
    w->pending_len = 0;
    w->files_full = false;
    w->files_dirty = false;

    bool dropped = false;
    pthread_mutex_lock(&w->mu);
    if ((full || rec > 0) && !w->files_buf) {
        w->files_buf = (uint8_t *)malloc(WL_FILES_TSV_CAP);
        if (!w->files_buf) dropped = true;
    }
    if (!dropped) {
        if (full || (rec > 0 && w->files_len + rec > WL_FILES_TSV_CAP)) {
            memcpy(w->files_buf, "F\t\n", 3);
            w->files_len = 3;
        } else if (rec > 0) {
            memcpy(w->files_buf + w->files_len, w->files_scratch, rec);
            w->files_len += rec;
        }
    }
    bool have = w->files_len > 0;
    pthread_mutex_unlock(&w->mu);
    if (dropped) w->files_full = true;

    if (have && !atomic_exchange(&g_files_wake_pending, true)) {
        gui2_linux_shell_post_menu(w->host, GUI2_MENU_FILES_CHANGED, 0);
    }
}

static void handle_rescan(LinuxWatch *w) {
    if (!atomic_exchange(&w->rescan, false)) return;
    // Self-heal: a .desktop dir that appeared while a scan was in flight gets its watch here.
    for (int i = 0; i < w->app_dir_count; i++) {
        if (w->app_wd[i] < 0) sb_watch_app_attach(w, i);
    }
    bool discard = atomic_exchange(&w->rescan_discard, false);
    if (discard) {
        pthread_mutex_lock(&w->mu);
        w->purge_all = true;
        pthread_mutex_unlock(&w->mu);
    }
    scan_apps(w);
}

// ============================================================================
// Watcher thread: blocking poll, -1 while clean (0.00% idle CPU), 300 ms while dirty
// ============================================================================
static void *watch_thread(void *arg) {
    LinuxWatch *w = (LinuxWatch *)arg;

    // Watches land on the thread so switchblade_mac_watch_start returns immediately on the main thread.
    for (int i = 0; i < w->app_dir_count; i++) sb_watch_app_attach(w, i);
    sb_watch_walk_root(w);
    for (int i = 0; i < w->app_dir_count; i++) {
        if (w->app_wd[i] < 0) sb_watch_app_attach(w, i);
    }

    struct pollfd fds[2];
    fds[0].fd = w->ino_fd;
    fds[0].events = POLLIN;
    fds[0].revents = 0;
    fds[1].fd = w->stop_pipe[0];
    fds[1].events = POLLIN;
    fds[1].revents = 0;

    bool dirty = false;
    uint64_t deadline = 0;

    for (;;) {
        int timeout = -1;
        if (dirty) {
            uint64_t now = mono_ms();
            timeout = (deadline > now) ? (int)(deadline - now) : 0;
        }
        int pr = poll(fds, 2, timeout);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[1].revents & POLLIN) {
            uint8_t ctl[32];
            ssize_t n = read(w->stop_pipe[0], ctl, sizeof(ctl));
            bool stop = false, wake = false;
            for (ssize_t i = 0; i < n; i++) {
                if (ctl[i] == (uint8_t)WL_CTL_STOP) stop = true;
                else if (ctl[i] == (uint8_t)WL_CTL_WAKE) wake = true;
            }
            fds[1].revents = 0;
            if (stop) break;
            if (wake) handle_rescan(w);
        }
        if ((fds[0].revents | fds[1].revents) & (POLLERR | POLLNVAL)) break;
        if (fds[0].revents & POLLIN) {
            sb_watch_read_events(w);
            fds[0].revents = 0;
            if (w->apps_dirty || w->files_dirty) {
                dirty = true;
                deadline = mono_ms() + WL_DEBOUNCE_MS;
            }
        }
        if (dirty && (int64_t)(mono_ms() - deadline) >= 0) {
            if (w->apps_dirty) {
                w->apps_dirty = false;
                scan_apps(w);
            }
            if (w->files_dirty || w->files_full || w->pending_len > 0) flush_files(w);
            dirty = false;
        }
    }
    atomic_store(&w->running, false);
    return NULL;
}

// ============================================================================
// C ABI
// ============================================================================
static void watch_free(LinuxWatch *w) {
    if (!w) return;
    if (w->ino_fd >= 0) close(w->ino_fd);
    if (w->stop_pipe[0] >= 0) close(w->stop_pipe[0]);
    if (w->stop_pipe[1] >= 0) close(w->stop_pipe[1]);
    sb_watch_free_roots(w);
    sb_watch_free_ents(w);
    sb_watch_clear_evict(w);
    free(w->wd_map);
    free(w->apps_buf);
    free(w->files_buf);
    free(w->apps_scratch);
    free(w->files_scratch);
    free(w->pending);
    pthread_mutex_destroy(&w->mu);
    free(w);
}

static size_t copy_records(uint8_t *dst, size_t dst_cap, uint8_t *src, size_t *src_len) {
    size_t n = *src_len;
    if (n == 0 || !src) return 0;
    if (n > dst_cap) {
        size_t cut = dst_cap;
        while (cut > 0 && src[cut - 1] != (uint8_t)'\n') cut--;
        if (cut == 0) return 0;
        n = cut;
    }
    memcpy(dst, src, n);
    if (n < *src_len) {
        memmove(src, src + n, *src_len - n);
        *src_len -= n;
    } else {
        *src_len = 0;
    }
    return n;
}

uint64_t switchblade_mac_watch_start(
    uint64_t host,
    const uint8_t *home, uint64_t home_len,
    const uint8_t *custom_root, uint64_t root_len,
    const uint8_t *cache_path, uint64_t cache_len
) {
    if (host == 0 || gui2_linux_shell_is_headless(host)) return 0;

    pthread_mutex_lock(&g_life_mu);
    if (g_watch) {
        if (atomic_load(&g_watch->running)) {
            pthread_mutex_unlock(&g_life_mu);
            return 1;
        }
        LinuxWatch *dead = g_watch;
        g_watch = NULL;
        if (dead->thread_valid && !pthread_equal(pthread_self(), dead->thread)) {
            (void)pthread_join(dead->thread, NULL);
            dead->thread_valid = false;
        }
        watch_free(dead);
    }

    LinuxWatch *w = (LinuxWatch *)calloc(1, sizeof(LinuxWatch));
    if (!w) {
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }
    w->ino_fd = -1;
    w->stop_pipe[0] = -1;
    w->stop_pipe[1] = -1;
    w->host = host;
    pthread_mutex_init(&w->mu, NULL);
    atomic_init(&w->running, false);
    atomic_init(&w->rescan, false);
    atomic_init(&w->rescan_discard, false);

    if (home && home_len > 0) {
        size_t n = home_len < WL_PATH_CAP - 1u ? (size_t)home_len : WL_PATH_CAP - 1u;
        memcpy(w->home, home, n);
        w->home[n] = 0;
    } else {
        const char *e = getenv("HOME");
        snprintf(w->home, WL_PATH_CAP, "%s", e ? e : "");
    }
    if (!sb_watch_set_roots(w, custom_root, root_len)) {
        watch_free(w);
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }
    if (cache_path && cache_len > 0) {
        size_t n = cache_len < WL_PATH_CAP - 1u ? (size_t)cache_len : WL_PATH_CAP - 1u;
        memcpy(w->cache_path, cache_path, n);
        w->cache_path[n] = 0;
    }

    // Slots >= ent_high stay untouched until allocated; TSV/pending buffers allocate on first use.
    w->ent_cap = WL_ENT_CAP;
    w->ents = (WatchEnt *)malloc((size_t)w->ent_cap * sizeof(WatchEnt));
    w->wd_map = (int *)malloc((size_t)WL_WD_MAP_CAP * sizeof(int));
    if (!w->ents || !w->wd_map) {
        watch_free(w);
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }
    for (int i = 0; i < WL_WD_MAP_CAP; i++) w->wd_map[i] = -1;
    sb_watch_app_dirs_init(w);

    w->ino_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (w->ino_fd < 0) {
        watch_free(w);
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }
    if (pipe2(w->stop_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        watch_free(w);
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }

    atomic_store(&w->running, true);
    if (pthread_create(&w->thread, NULL, watch_thread, w) != 0) {
        atomic_store(&w->running, false);
        watch_free(w);
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }
    w->thread_valid = true;
    g_watch = w;
    pthread_mutex_unlock(&g_life_mu);
    return 1;
}

uint64_t switchblade_mac_watch_stop(uint64_t host) {
    (void)host;
    pthread_mutex_lock(&g_life_mu);
    LinuxWatch *w = g_watch;
    if (!w) {
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }
    g_watch = NULL;

    if (w->thread_valid && pthread_equal(pthread_self(), w->thread)) {
        atomic_store(&w->running, false);
        pthread_mutex_unlock(&g_life_mu);
        return 1;
    }
    if (w->thread_valid) {
        uint8_t b = (uint8_t)WL_CTL_STOP;
        ssize_t ignored = write(w->stop_pipe[1], &b, 1);
        (void)ignored;
        (void)pthread_join(w->thread, NULL);
        w->thread_valid = false;
    }
    atomic_store(&w->running, false);
    watch_free(w);
    pthread_mutex_unlock(&g_life_mu);
    return 1;
}

uint64_t switchblade_mac_apps_request_rescan(uint64_t host, uint64_t discard_cache) {
    if (host == 0 || gui2_linux_shell_is_headless(host)) return 0;
    pthread_mutex_lock(&g_life_mu);
    LinuxWatch *w = g_watch;
    if (!w || !atomic_load(&w->running)) {
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }
    atomic_store(&w->rescan_discard, discard_cache != 0);
    atomic_store(&w->rescan, true);
    uint8_t b = (uint8_t)WL_CTL_WAKE;
    ssize_t ignored = write(w->stop_pipe[1], &b, 1);
    (void)ignored;
    pthread_mutex_unlock(&g_life_mu);
    return 1;
}

uint64_t switchblade_mac_watch_drain_apps(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    pthread_mutex_lock(&g_life_mu);
    LinuxWatch *w = g_watch;
    if (!w) {
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }

    // Clear the coalesced wake flag before taking w->mu: a scan that lands in between posts a
    // fresh wake instead of being swallowed by a flag that is about to go false.
    atomic_store(&g_apps_wake_pending, false);
    pthread_mutex_lock(&w->mu);
    if (!w->apps_pending) {
        pthread_mutex_unlock(&w->mu);
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }
    size_t out = copy_records(buf, (size_t)cap, w->apps_buf, &w->apps_len);
    w->apps_pending = false;

    if (w->purge_all) {
        w->purge_all = false;
        sb_watch_clear_evict(w);
        pthread_mutex_unlock(&w->mu);
        pthread_mutex_unlock(&g_life_mu);
        gui2_linux_shell_evict_icons(host, NULL, 0, true);
        return (uint64_t)out;
    }
    // Only the .desktop files that actually changed are evicted, so every other visible app icon
    // keeps its exact atlas slot and never flashes a placeholder.
    for (int i = 0; i < w->evict_count; i++) {
        gui2_linux_shell_evict_icons(host, (const uint8_t *)w->evict[i], (uint32_t)strlen(w->evict[i]), false);
    }
    sb_watch_clear_evict(w);
    pthread_mutex_unlock(&w->mu);
    pthread_mutex_unlock(&g_life_mu);
    return (uint64_t)out;
}

uint64_t switchblade_mac_watch_drain_files(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0) return 0;
    pthread_mutex_lock(&g_life_mu);
    LinuxWatch *w = g_watch;
    if (!w) {
        pthread_mutex_unlock(&g_life_mu);
        return 0;
    }

    atomic_store(&g_files_wake_pending, false);
    pthread_mutex_lock(&w->mu);
    size_t out = copy_records(buf, (size_t)cap, w->files_buf, &w->files_len);
    pthread_mutex_unlock(&w->mu);
    pthread_mutex_unlock(&g_life_mu);
    return (uint64_t)out;
}
