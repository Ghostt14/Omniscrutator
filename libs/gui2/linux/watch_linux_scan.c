#define _GNU_SOURCE
#include "watch_linux_internal.h"
#include "watch_linux_xdg.h"
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// inotify watch table, name filters, .desktop ancestor landing, bounded home walk,
// and inotify event decoding/delta queuing for Linux live app + file watching.

// ============================================================================
// Name filters (mirrors idx_is_bundle + is_excluded_dir in src/index.blood)
// ============================================================================
static bool name_has_suffix_ci(const char *name, const char *suffix) {
    size_t nl = strlen(name), sl = strlen(suffix);
    if (nl < sl) return false;
    const char *p = name + nl - sl;
    for (size_t i = 0; i < sl; i++) {
        char a = (p[i] >= 'A' && p[i] <= 'Z') ? (char)(p[i] - 'A' + 'a') : p[i];
        char b = (suffix[i] >= 'A' && suffix[i] <= 'Z') ? (char)(suffix[i] - 'A' + 'a') : suffix[i];
        if (a != b) return false;
    }
    return true;
}

static bool is_bundle_name(const char *name) {
    return name_has_suffix_ci(name, ".app") || name_has_suffix_ci(name, ".xcodeproj") ||
           name_has_suffix_ci(name, ".xcworkspace") || name_has_suffix_ci(name, ".framework") ||
           name_has_suffix_ci(name, ".bundle") || name_has_suffix_ci(name, ".pkg") ||
           name_has_suffix_ci(name, ".photoslibrary") || name_has_suffix_ci(name, ".screenstudio") ||
           name_has_suffix_ci(name, ".mindnode");
}

static bool is_excluded_dir(const char *name) {
    size_t n = strlen(name);
    if (n == 0 || name[0] == '.') return true;
    if (n >= 8 && strcmp(name + n - 8, ".noindex") == 0) return true;
    switch (n) {
        case 4: return strcmp(name, "Pods") == 0 || strcmp(name, "dist") == 0 || strcmp(name, "objs") == 0 || strcmp(name, "venv") == 0;
        case 5: return strcmp(name, "build") == 0 || strcmp(name, "packs") == 0 || strcmp(name, "Music") == 0 || strcmp(name, "cache") == 0 || strcmp(name, "Cache") == 0;
        case 6: return strcmp(name, "target") == 0 || strcmp(name, "Caches") == 0 || strcmp(name, "vendor") == 0 || strcmp(name, "Movies") == 0;
        case 7: return strcmp(name, "Library") == 0 || strcmp(name, "derived") == 0;
        case 8: return strcmp(name, "Pictures") == 0 || strcmp(name, "GPUCache") == 0 || strcmp(name, "Carthage") == 0;
        case 9: return strcmp(name, "worktrees") == 0 || strcmp(name, "zig-cache") == 0 || strcmp(name, "elm-stuff") == 0 || strcmp(name, "artifacts") == 0;
        case 10: return strcmp(name, "Code Cache") == 0 || strcmp(name, "xcuserdata") == 0;
        case 11: return strcmp(name, "DerivedData") == 0 || strcmp(name, "__pycache__") == 0;
        case 12: return strcmp(name, "Applications") == 0 || strcmp(name, "node_modules") == 0;
        case 13: return strcmp(name, "site-packages") == 0 || strcmp(name, "oss-harnesses") == 0;
        case 14: return strcmp(name, "__pypackages__") == 0;
        case 16: return strcmp(name, "bower_components") == 0;
        case 17: return strcmp(name, "cmake-build-debug") == 0;
        case 19: return strcmp(name, "cmake-build-release") == 0;
        default: return false;
    }
}

// The delta wire format is line oriented: names carrying tabs/CR/LF are dropped at this boundary.
static bool name_is_plain(const char *name) {
    if (!name[0]) return false;
    return strpbrk(name, "\t\n\r") == NULL;
}

// ============================================================================
// Watch table
// ============================================================================
static uint32_t app_dir_mask(void) {
    return IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE |
           IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_DONT_FOLLOW;
}

// Root applications/ directories may be symlinks (e.g. into a dotfiles repo), matching
// os_linux_apps.c which follows them with stat(); subdirectories keep IN_DONT_FOLLOW.
static uint32_t app_root_mask(void) {
    return app_dir_mask() & ~(uint32_t)IN_DONT_FOLLOW;
}

// Ancestors of a missing applications/ dir (e.g. ~/.local or ~/.local/share) may also be symlinks,
// matching the stat() walk in sb_watch_app_attach() and app_root_mask().
static uint32_t app_ancestor_mask(void) {
    return IN_CREATE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR;
}

static uint32_t file_dir_mask(void) {
    return IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB |
           IN_DELETE_SELF | IN_MOVE_SELF | IN_EXCL_UNLINK | IN_ONLYDIR | IN_DONT_FOLLOW;
}

// Open-addressed hash table mapping any positive inotify wd (1..INT_MAX) to
// its WatchEnt index in w->ents (-1 = empty). The kernel assigns descriptors
// monotonically without reusing removed ones, so direct indexing by wd breaks
// once cumulative churn passes the table size. Backward-shift deletion avoids
// tombstones so occupancy and probe length track live watches only.
static uint32_t wd_hash(int wd) {
    uint32_t x = (uint32_t)wd * 2654435761u;
    return (x ^ (x >> 16)) & (uint32_t)(WL_WD_MAP_CAP - 1);
}

int sb_watch_wd_find(const LinuxWatch *w, int wd) {
    if (!w || !w->wd_map || !w->ents || wd <= 0) return -1;
    uint32_t mask = (uint32_t)(WL_WD_MAP_CAP - 1);
    uint32_t slot = wd_hash(wd);
    for (uint32_t probe = 0; probe < (uint32_t)WL_WD_MAP_CAP; probe++) {
        int ix = w->wd_map[slot];
        if (ix < 0) return -1;
        if (w->ents[ix].wd == wd) return ix;
        slot = (slot + 1u) & mask;
    }
    return -1;
}

static bool wd_map_put(LinuxWatch *w, int wd, int ix) {
    if (wd <= 0 || ix < 0 || ix >= w->ent_cap) return false;
    uint32_t mask = (uint32_t)(WL_WD_MAP_CAP - 1);
    uint32_t slot = wd_hash(wd);
    for (uint32_t probe = 0; probe < (uint32_t)WL_WD_MAP_CAP; probe++) {
        int cur = w->wd_map[slot];
        if (cur < 0 || w->ents[cur].wd == wd) {
            w->wd_map[slot] = ix;
            return true;
        }
        slot = (slot + 1u) & mask;
    }
    return false;
}

static void wd_map_remove(LinuxWatch *w, int wd) {
    if (wd <= 0) return;
    uint32_t mask = (uint32_t)(WL_WD_MAP_CAP - 1);
    uint32_t slot = wd_hash(wd);
    uint32_t probe = 0;
    for (; probe < (uint32_t)WL_WD_MAP_CAP; probe++) {
        int cur = w->wd_map[slot];
        if (cur < 0) return;
        if (w->ents[cur].wd == wd) break;
        slot = (slot + 1u) & mask;
    }
    if (probe == (uint32_t)WL_WD_MAP_CAP) return;

    uint32_t hole = slot;
    uint32_t scan = (hole + 1u) & mask;
    for (uint32_t step = 0; step < (uint32_t)WL_WD_MAP_CAP; step++) {
        int cur = w->wd_map[scan];
        if (cur < 0) break;
        uint32_t home = wd_hash(w->ents[cur].wd);
        if (((hole - home) & mask) < ((scan - home) & mask)) {
            w->wd_map[hole] = cur;
            hole = scan;
        }
        scan = (scan + 1u) & mask;
    }
    w->wd_map[hole] = -1;
}

static int watch_slot(LinuxWatch *w) {
    if (w->ent_free_head > 0) {
        int ix = w->ent_free_head - 1;
        w->ent_free_head = w->ents[ix].depth;
        return ix;
    }
    return (w->ent_high < w->ent_cap) ? w->ent_high++ : -1;
}

static void watch_slot_release(LinuxWatch *w, int ix) {
    w->ents[ix] = (WatchEnt){ .app_index = -1, .depth = w->ent_free_head };
    w->ent_free_head = ix + 1;
}

static void watch_count_adjust(LinuxWatch *w, int kind, int delta) {
    if (kind == WATCH_FILE_DIR) {
        w->live_file_watches += delta;
        if (w->live_file_watches < 0) w->live_file_watches = 0;
    } else if (kind == WATCH_APP_SUBDIR) {
        w->live_app_sub_watches += delta;
        if (w->live_app_sub_watches < 0) w->live_app_sub_watches = 0;
    }
}

static void watch_drop_index(LinuxWatch *w, int ix) {
    if (ix < 0 || ix >= w->ent_high) return;
    WatchEnt *e = &w->ents[ix];
    int wd = e->wd;
    if (wd <= 0) return;
    wd_map_remove(w, wd);
    watch_count_adjust(w, e->kind, -1);
    free(e->path);
    watch_slot_release(w, ix);
}

// Removes all watches of target_kind at `prefix` or strictly beneath `prefix/`.
// Entries still serving as an app-dir ancestor are demoted instead of unwatched.
static void watch_drop_subtree(LinuxWatch *w, const char *prefix, int target_kind) {
    size_t plen = strlen(prefix);
    if (plen == 0u) return;
    for (int i = 0; i < w->ent_high; i++) {
        WatchEnt *e = &w->ents[i];
        if (e->wd <= 0 || e->kind != target_kind) continue;
        bool match = (strcmp(e->path, prefix) == 0) ||
                     (strncmp(e->path, prefix, plen) == 0 && e->path[plen] == '/');
        if (!match) continue;
        if (e->app_anc_for != 0u) {
            watch_count_adjust(w, e->kind, -1);
            e->kind = WATCH_APP_ANCESTOR;
            e->app_index = -1;
        } else {
            (void)inotify_rm_watch(w->ino_fd, e->wd);
            watch_drop_index(w, i);
        }
    }
}

// Adds or renews a watch; *added is true only when a new table slot was consumed.
static int watch_add(
    LinuxWatch *w, const char *path, int kind, int app_index, int depth,
    uint32_t mask, int *err_out, bool *added
) {
    if (added) *added = false;
    int wd = inotify_add_watch(w->ino_fd, path, mask);
    if (wd <= 0) {
        if (err_out) *err_out = (wd < 0) ? errno : EINVAL;
        return -1;
    }
    if (err_out) *err_out = 0;
    bool follow = (mask & (uint32_t)IN_DONT_FOLLOW) == 0u;
    uint32_t ev_mask = mask & ~(uint32_t)IN_DONT_FOLLOW;
    struct stat st;
    bool have_st = ((follow ? stat(path, &st) : lstat(path, &st)) == 0 && S_ISDIR(st.st_mode));
    int existing = sb_watch_wd_find(w, wd);
    if (existing >= 0) {
        // Same inode (and therefore the same wd) can be wanted by several roles: an app ancestor
        // watch vs. the $HOME file walk, or an app dir that also sits inside the walk root. Merge
        // the masks instead of letting the later role silently replace the earlier one, keeping
        // IN_DONT_FOLLOW strictly per-call so merging through a symlinked app root still succeeds.
        WatchEnt *e = &w->ents[existing];
        uint32_t merged = e->mask | ev_mask;
        if (merged != ev_mask) {
            (void)inotify_add_watch(w->ino_fd, path, merged | (mask & (uint32_t)IN_DONT_FOLLOW));
        }
        e->mask = merged;
        int old_kind = e->kind;
        if (kind == WATCH_APP_ANCESTOR) {
            e->app_anc_for |= (uint32_t)1u << (uint32_t)app_index;
            if (e->kind != WATCH_FILE_DIR && e->kind != WATCH_APP_DIR && e->kind != WATCH_APP_SUBDIR) {
                e->kind = WATCH_APP_ANCESTOR;
                e->app_index = app_index;
            }
        } else if (kind == WATCH_APP_DIR) {
            e->kind = WATCH_APP_DIR;
            e->app_index = app_index;
        } else if (kind == WATCH_APP_SUBDIR) {
            if (e->kind != WATCH_APP_DIR) {
                e->kind = WATCH_APP_SUBDIR;
                e->app_index = app_index;
            }
        } else if (e->kind == WATCH_APP_ANCESTOR) {
            e->kind = WATCH_FILE_DIR;
            e->app_index = -1;
        }
        if (old_kind != e->kind) {
            watch_count_adjust(w, old_kind, -1);
            watch_count_adjust(w, e->kind, 1);
        }
        if (kind == e->kind || old_kind == WATCH_APP_ANCESTOR) {
            bool keep_depth = old_kind == WATCH_FILE_DIR && kind == WATCH_FILE_DIR && e->depth < depth;
            if (strcmp(e->path, path) == 0) {
                if (!keep_depth) e->depth = depth;
            } else {
                char *copy = strndup(path, WL_PATH_CAP - 1u);
                if (copy) { free(e->path); e->path = copy; if (!keep_depth) e->depth = depth; }
            }
        }
        if (have_st) { e->dev = st.st_dev; e->ino = st.st_ino; }
        return wd;
    }
    char *copy = strndup(path, WL_PATH_CAP - 1u);
    int ix = copy ? watch_slot(w) : -1;
    if (ix < 0) {
        int fail_err = copy ? ENOSPC : ENOMEM;
        free(copy);
        (void)inotify_rm_watch(w->ino_fd, wd);
        if (err_out) *err_out = fail_err;
        return -1;
    }
    WatchEnt *e = &w->ents[ix];
    e->wd = wd;
    if (!wd_map_put(w, wd, ix)) {
        free(copy);
        watch_slot_release(w, ix);
        (void)inotify_rm_watch(w->ino_fd, wd);
        if (err_out) *err_out = ENOSPC;
        return -1;
    }
    e->kind = kind;
    e->app_index = app_index;
    e->app_anc_for = (kind == WATCH_APP_ANCESTOR) ? ((uint32_t)1u << (uint32_t)app_index) : 0u;
    e->mask = ev_mask;
    e->depth = depth;
    e->dev = have_st ? st.st_dev : 0;
    e->ino = have_st ? st.st_ino : 0;
    e->path = copy;
    watch_count_adjust(w, kind, 1);
    if (added) *added = true;
    return wd;
}

// ============================================================================
// .desktop watches (with ancestor landing so a not-yet-created dir attaches itself)
// ============================================================================
// Drops an app dir's ancestor landing without disturbing a file watch that shares its wd.
static void app_anchor_release(LinuxWatch *w, int i) {
    int wd = w->app_anchor_wd[i];
    w->app_anchor_wd[i] = -1;
    int ix = sb_watch_wd_find(w, wd);
    if (ix < 0) return;
    WatchEnt *e = &w->ents[ix];
    e->app_anc_for &= ~((uint32_t)1u << (uint32_t)i);
    if (e->kind == WATCH_APP_ANCESTOR && e->app_anc_for == 0) {
        (void)inotify_rm_watch(w->ino_fd, wd);
        watch_drop_index(w, ix);
    }
}

// Recursively watches non-hidden, non-symlink subdirectories of an applications/ root so
// nested .desktop files (e.g. wine/Programs/*.desktop) trigger live rescans.
static void watch_app_subdir_tree(LinuxWatch *w, const char *path, int app_index, int depth) {
    if (depth > WL_APP_WATCH_DEPTH || w->live_app_sub_watches >= WL_MAX_APP_SUB_WATCHES) return;
    if (depth > 0) {
        struct stat st;
        if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return;
        if (watch_add(w, path, WATCH_APP_SUBDIR, app_index, depth, app_dir_mask(), NULL, NULL) < 0) return;
    }
    if (depth >= WL_APP_WATCH_DEPTH) return;
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && w->live_app_sub_watches < WL_MAX_APP_SUB_WATCHES) {
        if (de->d_name[0] == '.' || !sb_watch_dirent_maybe_dir(de)) continue;
        char child[WL_PATH_CAP];
        int cl = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (cl <= 0 || (size_t)cl >= sizeof(child)) continue;
        watch_app_subdir_tree(w, child, app_index, depth + 1);
    }
    closedir(d);
}

// Attaches the .desktop dir watch, or lands a watch on its nearest existing ancestor. After the
// ancestor watch is in place the target is re-checked: a dir created inside the add-to-create
// window would otherwise never produce an event we could hear.
void sb_watch_app_attach(LinuxWatch *w, int i) {
    if (i < 0 || i >= w->app_dir_count || !w->app_dir[i][0]) return;
    for (int attempt = 0; attempt < 4; attempt++) {
        int err = 0;
        int wd = watch_add(w, w->app_dir[i], WATCH_APP_DIR, i, 0, app_root_mask(), &err, NULL);
        if (wd >= 0) {
            w->app_wd[i] = wd;
            if (w->app_anchor_wd[i] >= 0) app_anchor_release(w, i);
            watch_app_subdir_tree(w, w->app_dir[i], i, 0);
            return;
        }
        if (err != ENOENT && err != ENOTDIR) return;

        char anc[WL_PATH_CAP];
        snprintf(anc, sizeof(anc), "%s", w->app_dir[i]);
        for (;;) {
            char *sl = strrchr(anc, '/');
            if (!sl) return;
            if (sl == anc) anc[1] = 0;
            else *sl = 0;
            if (!anc[0]) return;
            struct stat st;
            if (stat(anc, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            int awd = watch_add(w, anc, WATCH_APP_ANCESTOR, i, 0, app_ancestor_mask(), NULL, NULL);
            if (awd >= 0) {
                if (w->app_anchor_wd[i] >= 0 && w->app_anchor_wd[i] != awd) app_anchor_release(w, i);
                w->app_anchor_wd[i] = awd;
            }
            break;
        }
        struct stat dst;
        if (stat(w->app_dir[i], &dst) != 0 || !S_ISDIR(dst.st_mode)) return; // still missing: the ancestor watch reports it
    }
}

void sb_watch_app_dirs_init(LinuxWatch *w) {
    Gui2LinuxAppDir dirs[WL_APP_DIRS];
    int n = gui2_linux_collect_app_dirs(w->home[0] ? w->home : NULL, false, dirs, WL_APP_DIRS);
    for (int i = 0; i < n; i++) {
        snprintf(w->app_dir[i], WL_PATH_CAP, "%s", dirs[i].dir);
    }
    for (int k = n; k < WL_APP_DIRS; k++) {
        w->app_dir[k][0] = 0;
    }
    w->app_dir_count = n;
    for (int k = 0; k < WL_APP_DIRS; k++) {
        w->app_wd[k] = -1;
        w->app_anchor_wd[k] = -1;
    }
}

// ============================================================================
// Bounded home walk: non-hidden, non-symlink, non-bundle, non-excluded dirs only
// ============================================================================
void sb_watch_free_roots(LinuxWatch *w) {
    if (!w) return;
    for (int i = 0; i < w->root_count; i++) free(w->roots[i]);
    free(w->roots);
    w->roots = NULL;
    w->root_count = 0;
}

static bool watch_push_root(LinuxWatch *w, const uint8_t *src, size_t len, int *cap) {
    while (len > 1u && src[len - 1u] == (uint8_t)'/') len--;
    if (len == 0u || len >= WL_PATH_CAP) return true;
    if (w->root_count == *cap) {
        int next = *cap > 0 ? (*cap * 2) : 4;
        char **grown = (char **)realloc(w->roots, (size_t)next * sizeof(char *));
        if (!grown) return false;
        w->roots = grown;
        *cap = next;
    }
    char *copy = (char *)malloc(len + 1u);
    if (!copy) return false;
    memcpy(copy, src, len);
    copy[len] = 0;
    w->roots[w->root_count++] = copy;
    return true;
}

bool sb_watch_set_roots(LinuxWatch *w, const uint8_t *custom_root, uint64_t root_len) {
    sb_watch_free_roots(w);
    int cap = 0;
    if (custom_root && root_len > 0u) {
        uint64_t off = 0u;
        while (off < root_len) {
            const uint8_t *nul = (const uint8_t *)memchr(custom_root + off, 0, (size_t)(root_len - off));
            uint64_t slen = nul ? (uint64_t)(nul - (custom_root + off)) : (root_len - off);
            if (slen > 0u && !watch_push_root(w, custom_root + off, (size_t)slen, &cap)) {
                sb_watch_free_roots(w);
                return false;
            }
            off += slen + (nul ? 1u : 0u);
        }
        return true;
    }
    if (w->home[0]) {
        return watch_push_root(w, (const uint8_t *)w->home, strlen(w->home), &cap);
    }
    return true;
}

static bool is_priority_dir(const char *name) {
    return strcmp(name, "Desktop") == 0 ||
           strcmp(name, "Downloads") == 0 ||
           strcmp(name, "Documents") == 0;
}

static void walk_enqueue_dir(
    LinuxWatch *w, const char *path, int depth, int *q, int *tail, uint8_t *seen
) {
    if (depth > WL_WATCH_DEPTH || w->live_file_watches >= WL_MAX_FILE_WATCHES) return;
    int wd = watch_add(w, path, WATCH_FILE_DIR, -1, depth, file_dir_mask(), NULL, NULL);
    if (wd < 0) return;
    int ix = sb_watch_wd_find(w, wd);
    if (ix >= 0 && ix < w->ent_cap && !seen[ix] && *tail < w->ent_cap) {
        seen[ix] = 1u;
        q[(*tail)++] = ix;
    }
}

static void walk_enqueue_child(
    LinuxWatch *w, const char *prefix, const char *nm, int depth,
    int *q, int *tail, uint8_t *seen
) {
    char child[WL_PATH_CAP];
    int cl = snprintf(child, sizeof(child), "%s/%s", prefix, nm);
    if (cl <= 0 || (size_t)cl >= sizeof(child)) return;
    struct stat st;
    if (lstat(child, &st) != 0 || !S_ISDIR(st.st_mode)) return; /* lstat skips symlinks */
    walk_enqueue_dir(w, child, depth, q, tail, seen);
}

void sb_watch_walk_root(LinuxWatch *w) {
    if (w->root_count <= 0 || !w->roots || w->ent_cap <= 0) return;
    int *q = (int *)malloc((size_t)w->ent_cap * sizeof(int));
    uint8_t *seen = (uint8_t *)calloc((size_t)w->ent_cap, 1u);
    if (!q || !seen) { free(q); free(seen); return; }

    // Breadth-first walk: attach every explicit root at depth 0 first, then each level across
    // all roots (with Desktop/Downloads/Documents ahead of sibling folders at depth 1) so one
    // deep tree like ~/src cannot exhaust the watch budget before standard folders are watched.
    int head = 0, tail = 0;
    for (int i = 0; i < w->root_count && w->live_file_watches < WL_MAX_FILE_WATCHES; i++) {
        if (!w->roots[i] || !w->roots[i][0]) continue;
        walk_enqueue_dir(w, w->roots[i], 0, q, &tail, seen);
    }
    static const char *const kPriority[3] = { "Desktop", "Downloads", "Documents" };
    while (head < tail && w->live_file_watches < WL_MAX_FILE_WATCHES) {
        int ix = q[head++];
        int depth = w->ents[ix].depth;
        if (depth >= WL_WATCH_DEPTH) continue;
        char dir_path[WL_PATH_CAP];
        snprintf(dir_path, sizeof(dir_path), "%s", w->ents[ix].path);
        const char *prefix = (dir_path[0] == '/' && dir_path[1] == 0) ? "" : dir_path;
        char xdg_prio[3][WL_PATH_CAP];
        int n_xdg = 0;
        if (depth == 0) {
            bool is_home = w->home[0] && strcmp(dir_path, w->home) == 0;
            if (is_home || !w->home[0]) n_xdg = sb_watch_collect_xdg_priority(dir_path, is_home, xdg_prio);
            for (int p = 0; p < n_xdg && w->live_file_watches < WL_MAX_FILE_WATCHES; p++) {
                const char *nm = xdg_prio[p];
                if (nm[0] != '.' && name_is_plain(nm) && !is_excluded_dir(nm) && !name_has_suffix_ci(nm, ".app"))
                    walk_enqueue_child(w, prefix, nm, 1, q, &tail, seen);
            }
            for (int p = 0; p < 3 && w->live_file_watches < WL_MAX_FILE_WATCHES; p++) {
                walk_enqueue_child(w, prefix, kPriority[p], 1, q, &tail, seen);
            }
        }
        DIR *d = opendir(dir_path);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL && w->live_file_watches < WL_MAX_FILE_WATCHES) {
            const char *nm = de->d_name;
            if (nm[0] == '.' || !sb_watch_dirent_maybe_dir(de) || !name_is_plain(nm)) continue;
            if (depth == 0 && (is_priority_dir(nm) || sb_watch_in_list(nm, xdg_prio, n_xdg))) continue;
            if (is_excluded_dir(nm) || is_bundle_name(nm)) continue;
            walk_enqueue_child(w, prefix, nm, depth + 1, q, &tail, seen);
        }
        closedir(d);
    }
    free(q);
    free(seen);
}

// Rebuilds inotify watches after IN_Q_OVERFLOW: drops watches whose directory vanished or was
// replaced while events were lost, then re-attaches app dirs and re-walks file roots so newly
// created folders are watched before the full-rescan record is flushed.
static void sb_watch_refresh(LinuxWatch *w) {
    for (int i = 0; i < w->ent_high; i++) {
        WatchEnt *e = &w->ents[i];
        if (e->wd <= 0 || (e->kind != WATCH_FILE_DIR && e->kind != WATCH_APP_SUBDIR)) continue;
        struct stat st;
        bool alive = lstat(e->path, &st) == 0 && S_ISDIR(st.st_mode) &&
                     (e->ino == 0 || (st.st_dev == e->dev && st.st_ino == e->ino));
        if (alive) continue;
        if (e->app_anc_for != 0u) {
            watch_count_adjust(w, e->kind, -1);
            e->kind = WATCH_APP_ANCESTOR;
            e->app_index = -1;
        } else {
            (void)inotify_rm_watch(w->ino_fd, e->wd);
            watch_drop_index(w, i);
        }
    }
    for (int i = 0; i < w->app_dir_count; i++) sb_watch_app_attach(w, i);
    sb_watch_walk_root(w);
}

// ============================================================================
// Delta accumulation
// ============================================================================
static void latch_files_full(LinuxWatch *w) {
    w->files_full = true;
    w->files_dirty = true;
}

static void queue_path(LinuxWatch *w, const char *path) {
    size_t l = strlen(path);
    if (l == 0 || l >= WL_PATH_CAP) return;
    if (!name_is_plain(path)) return;
    if (w->pending_len + l + 1u > WL_PENDING_CAP) {
        latch_files_full(w);
        return;
    }
    if (!w->pending) {
        w->pending = (uint8_t *)malloc(WL_PENDING_CAP);
        if (!w->pending) { latch_files_full(w); return; }
    }
    memcpy(w->pending + w->pending_len, path, l);
    w->pending[w->pending_len + l] = '\n';
    w->pending_len += l + 1u;
    w->files_dirty = true;
}

// Installs an inotify watch on a newly created or moved-in directory and recursively watches and
// queues any subdirectories/files that already exist inside it (e.g. mkdir -p, tar extraction, or
// folder rename). The watch is attached before opendir so concurrent creates are never missed.
static void watch_and_queue_tree(LinuxWatch *w, const char *path, int depth, int *queued_budget) {
    if (depth > WL_WATCH_DEPTH) return;
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    if (w->live_file_watches >= WL_MAX_FILE_WATCHES) {
        latch_files_full(w);
        return;
    }
    int err = 0;
    if (watch_add(w, path, WATCH_FILE_DIR, -1, depth, file_dir_mask(), &err, NULL) < 0) {
        if (err == ENOSPC || err == EMFILE) latch_files_full(w);
        return;
    }

    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *nm = de->d_name;
        if (nm[0] == '.' || !name_is_plain(nm) || name_has_suffix_ci(nm, ".app")) continue;
        char child[WL_PATH_CAP];
        int cl = snprintf(child, sizeof(child), "%s/%s", path, nm);
        if (cl <= 0 || (size_t)cl >= sizeof(child)) continue;
        struct stat cst;
        if (lstat(child, &cst) != 0 || S_ISLNK(cst.st_mode)) continue;
        bool cdir = S_ISDIR(cst.st_mode);
        if (cdir && is_excluded_dir(nm)) continue;
        if (!cdir && !S_ISREG(cst.st_mode)) continue;
        if (*queued_budget > 0) {
            queue_path(w, child);
            (*queued_budget)--;
        } else {
            latch_files_full(w);
        }
        if (cdir && !is_bundle_name(nm) && depth < WL_WATCH_DEPTH) {
            watch_and_queue_tree(w, child, depth + 1, queued_budget);
        }
    }
    closedir(d);
}

static void evict_record(LinuxWatch *w, const char *path) {
    char *copy = strndup(path, WL_PATH_CAP - 1u);
    pthread_mutex_lock(&w->mu);
    if (copy && !w->purge_all && w->evict_count < WL_EVICT_PATHS) {
        w->evict[w->evict_count++] = copy;
        copy = NULL;
    } else {
        w->purge_all = true;
    }
    pthread_mutex_unlock(&w->mu);
    free(copy);
}

// ============================================================================
// inotify event handling
// ============================================================================
static bool child_ignored(const char *name, bool is_dir) {
    if (name[0] == '.') return true;
    if (!name_is_plain(name)) return true;
    if (name_has_suffix_ci(name, ".app")) return true;
    if (is_dir && is_excluded_dir(name)) return true;
    return false;
}

static void handle_event(LinuxWatch *w, const struct inotify_event *ev) {
    if (ev->mask & IN_Q_OVERFLOW) {
        latch_files_full(w);
        w->apps_dirty = true;
        w->overflow_pending = true;
        return;
    }
    int ix = sb_watch_wd_find(w, ev->wd);
    if (ix < 0) return;
    WatchEnt *e = &w->ents[ix];

    if (ev->mask & IN_IGNORED) {
        watch_drop_index(w, ix);
        return;
    }
    if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT)) {
        // On a rename inside the watched tree, IN_MOVED_TO may have already renewed this wd at its
        // new path before IN_MOVE_SELF arrives; keep the watch if the same inode lives at e->path.
        if ((ev->mask & IN_MOVE_SELF) && !(ev->mask & (IN_DELETE_SELF | IN_UNMOUNT)) &&
            (e->kind == WATCH_FILE_DIR || e->kind == WATCH_APP_SUBDIR) && e->ino != 0) {
            struct stat st;
            if (lstat(e->path, &st) == 0 && S_ISDIR(st.st_mode) &&
                st.st_dev == e->dev && st.st_ino == e->ino) {
                return;
            }
        }
        int kind = e->kind;
        int app_index = e->app_index;
        uint32_t anc = e->app_anc_for;
        char gone[WL_PATH_CAP];
        snprintf(gone, sizeof(gone), "%s", e->path);
        if (ev->mask & IN_MOVE_SELF) (void)inotify_rm_watch(w->ino_fd, ev->wd);
        watch_drop_index(w, ix);
        for (int i = 0; i < w->app_dir_count; i++) {
            if (anc & ((uint32_t)1u << (uint32_t)i)) w->app_anchor_wd[i] = -1;
        }
        if (kind == WATCH_APP_DIR) {
            w->app_wd[app_index] = -1;
            watch_drop_subtree(w, gone, WATCH_APP_SUBDIR);
            w->apps_dirty = true;
            sb_watch_app_attach(w, app_index);
        } else if (kind == WATCH_APP_SUBDIR) {
            watch_drop_subtree(w, gone, WATCH_APP_SUBDIR);
            w->apps_dirty = true;
        } else if (kind != WATCH_APP_ANCESTOR) {
            watch_drop_subtree(w, gone, WATCH_FILE_DIR);
            queue_path(w, gone);
        }
        return;
    }
    if (e->app_anc_for != 0u && ev->len > 0 && ev->name[0] != 0 &&
        (ev->mask & (IN_CREATE | IN_MOVED_TO))) {
        uint32_t anc = e->app_anc_for;
        char anc_path[WL_PATH_CAP];
        snprintf(anc_path, sizeof(anc_path), "%s", e->path);
        bool matched = false;
        for (int i = 0; i < w->app_dir_count; i++) {
            if ((anc & ((uint32_t)1u << (uint32_t)i)) &&
                sb_watch_anc_matches(anc_path, w->app_dir[i], ev->name)) {
                sb_watch_app_attach(w, i);
                matched = true;
            }
        }
        if (matched) {
            w->apps_dirty = true;
            // The retry may have released this ancestor watch; re-resolve before touching it.
            ix = sb_watch_wd_find(w, ev->wd);
            if (ix < 0) return;
            e = &w->ents[ix];
        }
    }
    if (e->kind == WATCH_APP_ANCESTOR) return;
    if (ev->len == 0 || ev->name[0] == 0) return;

    char path[WL_PATH_CAP];
    int pl = snprintf(path, sizeof(path), "%s/%s", e->path, ev->name);
    if (pl <= 0 || (size_t)pl >= sizeof(path)) return;

    if (e->kind == WATCH_APP_DIR || e->kind == WATCH_APP_SUBDIR) {
        w->apps_dirty = true;
        if (ev->mask & IN_ISDIR) {
            int app_index = e->app_index;
            int parent_depth = e->depth;
            if (ev->mask & IN_MOVED_FROM) watch_drop_subtree(w, path, WATCH_APP_SUBDIR);
            if ((ev->mask & (IN_CREATE | IN_MOVED_TO)) && ev->name[0] != '.' && parent_depth < WL_APP_WATCH_DEPTH) {
                watch_app_subdir_tree(w, path, app_index, parent_depth + 1);
            }
        }
        if (name_has_suffix_ci(ev->name, ".desktop")) evict_record(w, path);
        return;
    }

    bool is_dir_event = (ev->mask & IN_ISDIR) != 0;
    if (child_ignored(ev->name, is_dir_event)) return;

    if (is_dir_event) {
        int parent_depth = e->depth;
        if (ev->mask & IN_MOVED_FROM) {
            watch_drop_subtree(w, path, WATCH_FILE_DIR);
        }
        queue_path(w, path);
        if ((ev->mask & (IN_CREATE | IN_MOVED_TO)) && parent_depth < WL_WATCH_DEPTH &&
            !is_bundle_name(ev->name)) {
            int budget = WL_NEW_DIR_CHILDREN;
            watch_and_queue_tree(w, path, parent_depth + 1, &budget);
        }
        return;
    }

    if (ev->mask & (IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_CLOSE_WRITE)) queue_path(w, path);
    else if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) queue_path(w, path);
}

void sb_watch_read_events(LinuxWatch *w) {
    union {
        struct inotify_event ev;
        char raw[65536];
    } buf;
    for (;;) {
        ssize_t n = read(w->ino_fd, buf.raw, sizeof(buf.raw));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        ssize_t off = 0;
        while (off + (ssize_t)sizeof(struct inotify_event) <= n) {
            const struct inotify_event *ev = (const struct inotify_event *)(buf.raw + off);
            size_t step = sizeof(struct inotify_event) + ev->len;
            off += (ssize_t)step;
            handle_event(w, ev);
        }
    }
    if (w->overflow_pending) {
        w->overflow_pending = false;
        sb_watch_refresh(w);
    }
}
