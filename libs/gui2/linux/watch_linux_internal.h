// Internal shared definitions for Linux live app + file watching (watch_linux*.c).
// Cross-TU helpers use the sb_watch_* prefix to keep the link namespace clean.
#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "gui2_linux.h"
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define WL_PATH_CAP             1024
#define WL_DEBOUNCE_MS          300
#define WL_MAX_FILE_WATCHES     2048
#define WL_MAX_APP_SUB_WATCHES  128
#define WL_WATCH_DEPTH          6      /* deepest directory watched; its children are depth 7 */
#define WL_APP_WATCH_DEPTH      8      /* matches OS_LIN_APP_SCAN_MAX_DEPTH */
#define WL_ENT_CAP              (WL_MAX_FILE_WATCHES + WL_MAX_APP_SUB_WATCHES + 64)
#define WL_WD_MAP_CAP        8192      /* open-addressed wd -> ents index hash table */
_Static_assert((WL_WD_MAP_CAP & (WL_WD_MAP_CAP - 1)) == 0 && WL_WD_MAP_CAP >= WL_ENT_CAP * 2,
               "WL_WD_MAP_CAP must be a power of two at least twice WL_ENT_CAP");
#define WL_APPS_TSV_CAP      (1024u * 1024u) /* 1 MiB: matches HostReadOp.ScanApps / WatchDrainApps */
#define WL_FILES_TSV_CAP     (128u * 1024u)
#define WL_PENDING_CAP       (64u * 1024u)
#define WL_EVICT_PATHS       256
#define WL_APP_DIRS          GUI2_LINUX_MAX_APP_DIRS
_Static_assert(WL_APP_DIRS <= 32, "app_anc_for is a 32-bit bitmask");
#define WL_NEW_DIR_CHILDREN  256

#define WL_CTL_STOP 1u
#define WL_CTL_WAKE 2u

enum {
    WATCH_APP_DIR      = 0,
    WATCH_APP_ANCESTOR = 1,
    WATCH_FILE_DIR     = 2,
    WATCH_APP_SUBDIR   = 3,
};

typedef struct {
    int      wd;          // <= 0 when free; Linux inotify wds are >= 1
    int      kind;
    int      app_index;
    uint32_t app_anc_for; // bitmask of app dirs waiting on this ancestor to appear
    uint32_t mask;        // union of every role's inotify mask (one wd per inode)
    int      depth;       // when free: 1-based index of next free slot (0 = end)
    dev_t    dev;
    ino_t    ino;
    char    *path;        // heap-allocated (<= WL_PATH_CAP - 1 bytes), NULL when free
} WatchEnt;

typedef struct {
    int         ino_fd;
    int         stop_pipe[2];
    pthread_t   thread;
    atomic_bool running;
    bool        thread_valid;

    uint64_t  host;
    char      home[WL_PATH_CAP];
    char    **roots;
    int       root_count;
    char      cache_path[WL_PATH_CAP];

    char      app_dir[WL_APP_DIRS][WL_PATH_CAP];
    int       app_dir_count;
    int       app_wd[WL_APP_DIRS];
    int       app_anchor_wd[WL_APP_DIRS];

    WatchEnt *ents;
    int       ent_cap;
    int       ent_high;      /* high-water mark of initialized slots in ents */
    int       ent_free_head; /* 1-based head of free-slot list (0 = empty) */
    int      *wd_map;
    int       live_file_watches;
    int       live_app_sub_watches;

    pthread_mutex_t mu;
    uint8_t  *apps_buf;      /* lazy catalog TSV, drained on the main thread */
    size_t    apps_len;
    bool      apps_pending;
    uint8_t  *files_buf;     /* lazy U/D/F delta TSV, drained on the main thread */
    size_t    files_len;
    bool      files_full;    /* an F record is owed */
    char     *evict[WL_EVICT_PATHS];
    int       evict_count;
    bool      purge_all;

    atomic_bool rescan;
    atomic_bool rescan_discard;

    /* watcher thread only */
    uint8_t  *apps_scratch;
    uint8_t  *files_scratch;
    uint8_t  *pending;
    size_t    pending_len;
    bool      apps_dirty;
    bool      files_dirty;
    bool      overflow_pending;
} LinuxWatch;

void sb_watch_app_dirs_init(LinuxWatch *w);
void sb_watch_app_attach(LinuxWatch *w, int i);
bool sb_watch_set_roots(LinuxWatch *w, const uint8_t *custom_root, uint64_t root_len);
void sb_watch_free_roots(LinuxWatch *w);
void sb_watch_walk_root(LinuxWatch *w);
void sb_watch_read_events(LinuxWatch *w);
int  sb_watch_wd_find(const LinuxWatch *w, int wd);

// Caller holds w->mu (or is tearing down w after joining the watcher thread).
static inline void sb_watch_clear_evict(LinuxWatch *w) {
    for (int i = 0; i < w->evict_count; i++) {
        free(w->evict[i]);
        w->evict[i] = NULL;
    }
    w->evict_count = 0;
}

static inline void sb_watch_free_ents(LinuxWatch *w) {
    if (!w->ents) return;
    for (int i = 0; i < w->ent_high; i++) free(w->ents[i].path);
    free(w->ents);
    w->ents = NULL;
    w->ent_high = 0;
    w->ent_free_head = 0;
}

// True when `name` is the next path component of `target` beneath `anc`.
// Returns true conservatively if `anc` is not a lexical prefix of `target`
// (e.g. a shared inode reached through a symlinked parent or bind mount).
static inline bool sb_watch_anc_matches(const char *anc, const char *target, const char *name) {
    if (!anc || !target || !name || !name[0]) return false;
    size_t alen = strlen(anc);
    while (alen > 1u && anc[alen - 1u] == '/') alen--;
    if (alen == 0u || strncmp(target, anc, alen) != 0) return true;
    const char *rest = target + alen;
    if ((alen > 1u || anc[0] != '/') && *rest != '/') return true;
    while (*rest == '/') rest++;
    size_t nlen = strlen(name);
    return strncmp(rest, name, nlen) == 0 && (rest[nlen] == '\0' || rest[nlen] == '/');
}

static inline bool sb_watch_dirent_maybe_dir(const struct dirent *de) {
#if defined(_DIRENT_HAVE_D_TYPE) || defined(DT_DIR)
    return de->d_type == DT_DIR || de->d_type == DT_UNKNOWN;
#else
    (void)de;
    return true;
#endif
}
