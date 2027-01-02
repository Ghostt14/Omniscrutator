// Bounded LRU cache of parsed .desktop running-app targets and per-scan process
// lookup index for os_linux_procs.c. Kept in a header so build.sh stays unchanged.
#pragma once

#include "os_linux_desktop.h"
#include "os_linux_procs.h"

#define OS_LIN_DESKTOP_CACHE_CAP      2048u
#define OS_LIN_DESKTOP_CACHE_BUCKETS  2048u // power of two
#define OS_LIN_DESKTOP_CACHE_MAX_PATH 4096u
#define OS_LIN_DESKTOP_CACHE_SETTLE_S 2

#define OS_LIN_DC_VALID   0x01u
#define OS_LIN_DC_SANDBOX 0x02u

typedef struct OsLinDesktopCacheEntry {
    uint64_t                       hash;
    struct OsLinDesktopCacheEntry *hnext;
    struct OsLinDesktopCacheEntry *lru_prev;
    struct OsLinDesktopCacheEntry *lru_next;
    dev_t                          dev;
    ino_t                          ino;
    off_t                          size;
    struct timespec                mtim;
    struct timespec                ctim;
    uint16_t                       path_len;
    uint8_t                        val_len;
    uint8_t                        wm_len;
    uint8_t                        kind;
    uint8_t                        flags;
    uint8_t                        alias;
    char                           data[]; // path\0value\0wm_class\0
} OsLinDesktopCacheEntry;

typedef struct {
    pthread_mutex_t          mu;
    OsLinDesktopCacheEntry **buckets; // lazily allocated on first insert (0 B when empty)
    OsLinDesktopCacheEntry  *lru_head;
    OsLinDesktopCacheEntry  *lru_tail;
    size_t                   count;
    uint64_t                 hits;
    uint64_t                 misses;
} OsLinDesktopCache;

#define OS_LIN_DESKTOP_CACHE_INIT { PTHREAD_MUTEX_INITIALIZER, NULL, NULL, NULL, 0u, 0u, 0u }

static inline bool os_lin_ts_settled(struct timespec ts, struct timespec now) {
    if (ts.tv_sec > now.tv_sec) return false;
    if (ts.tv_sec < 0 && now.tv_sec >= OS_LIN_DESKTOP_CACHE_SETTLE_S) return true;
    int64_t ds = (int64_t)now.tv_sec - (int64_t)ts.tv_sec;
    if (ds > OS_LIN_DESKTOP_CACHE_SETTLE_S) return true;
    if (ds == OS_LIN_DESKTOP_CACHE_SETTLE_S) return now.tv_nsec >= ts.tv_nsec;
    return false;
}

static inline bool os_lin_ts_in_future(struct timespec ts, struct timespec now) {
    return ts.tv_sec > now.tv_sec || (ts.tv_sec == now.tv_sec && ts.tv_nsec > now.tv_nsec);
}

// Skip caching files modified within the last 2 s (or in the future) so rapid in-place
// rewrites on coarse-timestamp filesystems are always re-read. Also require settled ctime
// when ctime has no sub-second component (tv_nsec == 0) or lies in the future; on
// fine-grained filesystems, exact (mtim, ctim) comparison still invalidates metadata changes
// while allowing backdated-mtime files (e.g. utimensat, package installs) to cache.
static inline bool os_lin_stat_is_cacheable(const struct stat *st, const struct timespec *now) {
    if (!st || !now || !S_ISREG(st->st_mode)) return false;
    if (!os_lin_ts_settled(st->st_mtim, *now)) return false;
    if (os_lin_ts_in_future(st->st_ctim, *now)) return false;
    if (st->st_ctim.tv_nsec == 0 && !os_lin_ts_settled(st->st_ctim, *now)) return false;
    return true;
}

static inline bool os_lin_stat_eq(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
           a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

static inline bool os_lin_dc_entry_stat_eq(const OsLinDesktopCacheEntry *e, const struct stat *st) {
    return e->dev == st->st_dev &&
           e->ino == st->st_ino &&
           e->size == st->st_size &&
           e->mtim.tv_sec == st->st_mtim.tv_sec &&
           e->mtim.tv_nsec == st->st_mtim.tv_nsec &&
           e->ctim.tv_sec == st->st_ctim.tv_sec &&
           e->ctim.tv_nsec == st->st_ctim.tv_nsec;
}

static inline void os_lin_dc_lru_remove(OsLinDesktopCache *c, OsLinDesktopCacheEntry *e) {
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
    else c->lru_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
    else c->lru_tail = e->lru_prev;
    e->lru_prev = NULL;
    e->lru_next = NULL;
}

static inline void os_lin_dc_lru_push_front(OsLinDesktopCache *c, OsLinDesktopCacheEntry *e) {
    e->lru_prev = NULL;
    e->lru_next = c->lru_head;
    if (c->lru_head) c->lru_head->lru_prev = e;
    else c->lru_tail = e;
    c->lru_head = e;
}

static inline void os_lin_dc_unlink_locked(OsLinDesktopCache *c, OsLinDesktopCacheEntry *e) {
    size_t bi = (size_t)(e->hash & (OS_LIN_DESKTOP_CACHE_BUCKETS - 1u));
    OsLinDesktopCacheEntry **pp = &c->buckets[bi];
    while (*pp && *pp != e) pp = &(*pp)->hnext;
    if (*pp == e) *pp = e->hnext;
    e->hnext = NULL;
    os_lin_dc_lru_remove(c, e);
    c->count--;
}

static inline OsLinDesktopCacheEntry *os_lin_dc_find_locked(
    const OsLinDesktopCache *c, const char *path, size_t plen, uint64_t hash) {
    if (!c->buckets) return NULL;
    size_t bi = (size_t)(hash & (OS_LIN_DESKTOP_CACHE_BUCKETS - 1u));
    for (OsLinDesktopCacheEntry *e = c->buckets[bi]; e; e = e->hnext) {
        if (e->hash == hash && e->path_len == plen && memcmp(e->data, path, plen) == 0) return e;
    }
    return NULL;
}

static inline bool os_lin_desktop_cache_lookup(
    OsLinDesktopCache *c, const char *path, size_t plen, uint64_t hash,
    const struct stat *st, OsLinAppTarget *out, OsLinLauncherAlias *alias_out, bool *valid_out) {
    OsLinDesktopCacheEntry *stale = NULL;
    bool hit = false;
    pthread_mutex_lock(&c->mu);
    OsLinDesktopCacheEntry *e = os_lin_dc_find_locked(c, path, plen, hash);
    if (e && os_lin_dc_entry_stat_eq(e, st)) {
        if (c->lru_head != e) {
            os_lin_dc_lru_remove(c, e);
            os_lin_dc_lru_push_front(c, e);
        }
        bool valid = (e->flags & OS_LIN_DC_VALID) != 0u;
        memset(out, 0, sizeof(*out));
        if (valid) {
            out->kind = (OsLinTargetKind)e->kind;
            out->is_sandbox_wrapper = (e->flags & OS_LIN_DC_SANDBOX) != 0u;
            memcpy(out->value, e->data + e->path_len + 1u, (size_t)e->val_len + 1u);
            memcpy(out->wm_class, e->data + e->path_len + 1u + (size_t)e->val_len + 1u,
                   (size_t)e->wm_len + 1u);
        }
        if (alias_out) *alias_out = (OsLinLauncherAlias)e->alias;
        *valid_out = valid;
        c->hits++;
        hit = true;
    } else {
        if (e) {
            os_lin_dc_unlink_locked(c, e);
            stale = e;
        }
        c->misses++;
    }
    pthread_mutex_unlock(&c->mu);
    free(stale);
    return hit;
}

static inline void os_lin_desktop_cache_evict_miss(
    OsLinDesktopCache *c, const char *path, size_t plen, uint64_t hash) {
    OsLinDesktopCacheEntry *stale = NULL;
    pthread_mutex_lock(&c->mu);
    OsLinDesktopCacheEntry *e = os_lin_dc_find_locked(c, path, plen, hash);
    if (e) {
        os_lin_dc_unlink_locked(c, e);
        stale = e;
    }
    c->misses++;
    pthread_mutex_unlock(&c->mu);
    free(stale);
}

static inline void os_lin_desktop_cache_put(
    OsLinDesktopCache *c, const char *path, size_t plen, uint64_t hash,
    const struct stat *st, bool valid, const OsLinAppTarget *tgt, OsLinLauncherAlias alias) {
    if (plen > OS_LIN_DESKTOP_CACHE_MAX_PATH || plen > UINT16_MAX) return;
    size_t vlen = (valid && tgt) ? strlen(tgt->value) : 0u;
    size_t wlen = (valid && tgt) ? strlen(tgt->wm_class) : 0u;
    if (vlen >= sizeof(tgt->value) || wlen >= sizeof(tgt->wm_class)) return;

    size_t total = sizeof(OsLinDesktopCacheEntry) + plen + 1u + vlen + 1u + wlen + 1u;
    OsLinDesktopCacheEntry *ne = (OsLinDesktopCacheEntry *)malloc(total);
    if (!ne) return;
    ne->hash = hash;
    ne->hnext = NULL;
    ne->lru_prev = NULL;
    ne->lru_next = NULL;
    ne->dev = st->st_dev;
    ne->ino = st->st_ino;
    ne->size = st->st_size;
    ne->mtim = st->st_mtim;
    ne->ctim = st->st_ctim;
    ne->path_len = (uint16_t)plen;
    ne->val_len = (uint8_t)vlen;
    ne->wm_len = (uint8_t)wlen;
    ne->kind = (valid && tgt) ? (uint8_t)tgt->kind : (uint8_t)OS_LIN_TARGET_NONE;
    ne->flags = valid ? (uint8_t)(OS_LIN_DC_VALID | ((tgt && tgt->is_sandbox_wrapper) ? OS_LIN_DC_SANDBOX : 0u)) : 0u;
    ne->alias = valid ? (uint8_t)alias : (uint8_t)OS_LIN_ALIAS_NONE;

    char *p = ne->data;
    memcpy(p, path, plen);
    p[plen] = '\0';
    p += plen + 1u;
    if (vlen > 0u) memcpy(p, tgt->value, vlen);
    p[vlen] = '\0';
    p += vlen + 1u;
    if (wlen > 0u) memcpy(p, tgt->wm_class, wlen);
    p[wlen] = '\0';

    OsLinDesktopCacheEntry *old = NULL;
    OsLinDesktopCacheEntry *evicted = NULL;
    pthread_mutex_lock(&c->mu);
    if (!c->buckets) {
        c->buckets = (OsLinDesktopCacheEntry **)calloc(OS_LIN_DESKTOP_CACHE_BUCKETS, sizeof(*c->buckets));
        if (!c->buckets) {
            pthread_mutex_unlock(&c->mu);
            free(ne);
            return;
        }
    }
    old = os_lin_dc_find_locked(c, path, plen, hash);
    if (old) os_lin_dc_unlink_locked(c, old);
    if (c->count >= OS_LIN_DESKTOP_CACHE_CAP && c->lru_tail) {
        evicted = c->lru_tail;
        os_lin_dc_unlink_locked(c, evicted);
    }
    size_t bi = (size_t)(hash & (OS_LIN_DESKTOP_CACHE_BUCKETS - 1u));
    ne->hnext = c->buckets[bi];
    c->buckets[bi] = ne;
    os_lin_dc_lru_push_front(c, ne);
    c->count++;
    pthread_mutex_unlock(&c->mu);
    free(old);
    free(evicted);
}

static inline void os_lin_desktop_cache_clear(OsLinDesktopCache *c) {
    pthread_mutex_lock(&c->mu);
    OsLinDesktopCacheEntry *e = c->lru_head;
    while (e) {
        OsLinDesktopCacheEntry *next = e->lru_next;
        free(e);
        e = next;
    }
    free(c->buckets);
    c->buckets = NULL;
    c->lru_head = NULL;
    c->lru_tail = NULL;
    c->count = 0u;
    c->hits = 0u;
    c->misses = 0u;
    pthread_mutex_unlock(&c->mu);
}

static inline bool os_lin_read_desktop_target_file(
    const char *path, OsLinAppTarget *out, bool skip_hidden,
    struct stat *fst_out, bool *read_ok_out) {
    memset(out, 0, sizeof(*out));
    if (read_ok_out) *read_ok_out = false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[1024], exec_line[1024] = { 0 }, wm_class[128] = { 0 };
    bool in_entry = false, nodisp = false, bad_type = false;
    while (os_lin_desktop_read_line(f, line, sizeof(line))) {
        if (line[0] == '[') { in_entry = (strcmp(line, "[Desktop Entry]") == 0); continue; }
        if (!in_entry) continue;
        const char *key = NULL, *val = NULL;
        if (!gui2_linux_desktop_split_kv(line, &key, &val)) continue;
        if (strcmp(key, "Exec") == 0 && !exec_line[0]) snprintf(exec_line, sizeof(exec_line), "%s", val);
        else if (strcmp(key, "StartupWMClass") == 0 && !wm_class[0]) snprintf(wm_class, sizeof(wm_class), "%s", val);
        else if (skip_hidden && strcmp(key, "Type") == 0 && strcmp(val, "Application") != 0) bad_type = true;
        else if (skip_hidden && (strcmp(key, "NoDisplay") == 0 || strcmp(key, "Hidden") == 0) && strcmp(val, "true") == 0) nodisp = true;
    }
    bool io_ok = !ferror(f);
    if (io_ok && fst_out && fstat(fileno(f), fst_out) != 0) io_ok = false;
    fclose(f);
    if (read_ok_out) *read_ok_out = io_ok;
    if (skip_hidden && (nodisp || bad_type || !exec_line[0])) return false;
    os_lin_parse_exec_target(exec_line, wm_class, out);
    return !out->is_self && (out->kind != OS_LIN_TARGET_NONE || out->wm_class[0] != 0);
}

// Reads a .desktop target with skip_hidden=true, caching both positive and negative
// (e.g. NoDisplay/Hidden/PWA/generic) results when the file's stat is settled.
static inline bool os_lin_read_desktop_target_cached(
    OsLinDesktopCache *c, const char *path, const struct stat *st,
    const struct timespec *now, OsLinAppTarget *out, OsLinLauncherAlias *alias_out) {
    struct stat local_st;
    if (!st) {
        if (stat(path, &local_st) != 0) {
            memset(out, 0, sizeof(*out));
            if (alias_out) *alias_out = OS_LIN_ALIAS_NONE;
            return false;
        }
        st = &local_st;
    }
    bool cacheable = os_lin_stat_is_cacheable(st, now);
    size_t plen = strlen(path);
    uint64_t hash = (plen <= OS_LIN_DESKTOP_CACHE_MAX_PATH)
        ? os_lin_fnv1a_bytes((const uint8_t *)path, plen) : 0u;
    if (hash != 0u) {
        if (cacheable) {
            bool valid = false;
            if (os_lin_desktop_cache_lookup(c, path, plen, hash, st, out, alias_out, &valid)) {
                return valid;
            }
        } else {
            os_lin_desktop_cache_evict_miss(c, path, plen, hash);
        }
    }
    struct stat fst;
    bool read_ok = false;
    bool valid = os_lin_read_desktop_target_file(path, out, true, cacheable ? &fst : NULL, &read_ok);
    OsLinLauncherAlias alias = (valid && out->kind == OS_LIN_TARGET_BIN)
        ? os_lin_classify_launcher_alias(out->value) : OS_LIN_ALIAS_NONE;
    if (alias_out) *alias_out = alias;
    if (hash != 0u && cacheable && read_ok && os_lin_stat_eq(st, &fst)) {
        os_lin_desktop_cache_put(c, path, plen, hash, &fst, valid, out, alias);
    }
    return valid;
}

// --- Precomputed target & per-scan process matching ---

static inline bool os_lin_proc_matches_name_exact(const OsLinProcName *p, const char *name) {
    if (!name || !name[0]) return false;
    if (p->exe_base[0] && strcmp(p->exe_base, name) == 0) return true;
    const char *cand = os_lin_proc_comm_cand(p);
    return cand && strcmp(cand, name) == 0;
}

static inline bool os_lin_proc_matches_name_lower(const OsLinProcName *p, const char *lower) {
    if (!lower || !lower[0]) return false;
    if (p->exe_base[0] && os_lin_str_eq_lower(p->exe_base, lower)) return true;
    const char *cand = os_lin_proc_comm_cand(p);
    return cand && os_lin_str_eq_lower(cand, lower);
}

static inline bool os_lin_any_proc_matches_target_fast(
    const OsLinProcName *procs, size_t nprocs, const OsLinAppTarget *t) {
    if (!procs || nprocs == 0u || !t || t->is_self) return false;
    if (t->kind == OS_LIN_TARGET_NONE && !t->wm_class[0]) return false;
    if (t->kind == OS_LIN_TARGET_FLATPAK) {
        if (!t->value[0]) return false;
        for (size_t i = 0; i < nprocs; i++) {
            if (procs[i].flatpak_id[0] && strcmp(procs[i].flatpak_id, t->value) == 0) return true;
        }
        return false;
    }
    if (t->kind == OS_LIN_TARGET_SNAP) {
        if (!t->value[0]) return false;
        for (size_t i = 0; i < nprocs; i++) {
            if (procs[i].snap_pkg[0] && strcmp(procs[i].snap_pkg, t->value) == 0) return true;
        }
        return false;
    }
    if (t->is_sandbox_wrapper) return false;
    OsLinLauncherAlias alias = (t->kind == OS_LIN_TARGET_BIN)
        ? os_lin_classify_launcher_alias(t->value) : OS_LIN_ALIAS_NONE;
    char wm_lower[sizeof(t->wm_class)];
    if (t->wm_class[0]) os_lin_str_tolower(t->wm_class, wm_lower, sizeof(wm_lower));
    else wm_lower[0] = '\0';
    for (size_t i = 0; i < nprocs; i++) {
        if (t->kind == OS_LIN_TARGET_BIN &&
            (os_lin_proc_matches_name_exact(&procs[i], t->value) ||
             os_lin_proc_matches_alias_kind(&procs[i], alias))) {
            return true;
        }
        if (wm_lower[0] && os_lin_proc_matches_name_lower(&procs[i], wm_lower)) return true;
    }
    return false;
}

// Per-scan open-addressed index for up to 512 processes (<= 1,024 names => load <= 0.5).
#define OS_LIN_PROC_IDX_MAX_PROCS 512u
#define OS_LIN_PROC_IDX_SLOTS     2048u

typedef struct {
    const OsLinProcName *procs;
    size_t               nprocs;
    uint8_t              alias_mask;
    bool                 has_flatpak;
    bool                 has_snap;
    const char          *exact[OS_LIN_PROC_IDX_SLOTS];
    const char          *icase[OS_LIN_PROC_IDX_SLOTS];
} OsLinProcIndex;

static inline uint64_t os_lin_fnv1a_lower(const char *s) {
    uint64_t h = 14695981039346656037uLL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint8_t)tolower(*p);
        h *= 1099511628211uLL;
    }
    return h ? h : 1uLL;
}

static inline void os_lin_proc_index_add_name(OsLinProcIndex *idx, const char *s) {
    if (!s || !s[0]) return;
    size_t mask = OS_LIN_PROC_IDX_SLOTS - 1u;
    size_t ei = (size_t)(os_lin_fnv1a_bytes((const uint8_t *)s, strlen(s)) & mask);
    while (idx->exact[ei]) {
        if (strcmp(idx->exact[ei], s) == 0) break;
        ei = (ei + 1u) & mask;
    }
    idx->exact[ei] = s;

    size_t ii = (size_t)(os_lin_fnv1a_lower(s) & mask);
    while (idx->icase[ii]) {
        if (strcasecmp(idx->icase[ii], s) == 0) break;
        ii = (ii + 1u) & mask;
    }
    idx->icase[ii] = s;
}

static inline bool os_lin_proc_index_init(OsLinProcIndex *idx, const OsLinProcName *procs, size_t nprocs) {
    if (!idx || !procs || nprocs > OS_LIN_PROC_IDX_MAX_PROCS) return false;
    memset(idx, 0, sizeof(*idx));
    idx->procs = procs;
    idx->nprocs = nprocs;
    for (size_t i = 0; i < nprocs; i++) {
        const OsLinProcName *p = &procs[i];
        if (p->flatpak_id[0]) idx->has_flatpak = true;
        if (p->snap_pkg[0]) idx->has_snap = true;
        if (p->exe_base[0]) os_lin_proc_index_add_name(idx, p->exe_base);
        const char *cand = os_lin_proc_comm_cand(p);
        if (cand) os_lin_proc_index_add_name(idx, cand);
        if (!p->flatpak_id[0] && !p->snap_pkg[0]) {
            for (unsigned a = 1u; a < (unsigned)OS_LIN_ALIAS_COUNT; a++) {
                if ((idx->alias_mask & (1u << a)) == 0u &&
                    os_lin_proc_matches_alias_kind(p, (OsLinLauncherAlias)a)) {
                    idx->alias_mask |= (uint8_t)(1u << a);
                }
            }
        }
    }
    return true;
}

static inline bool os_lin_proc_index_has_exact(const OsLinProcIndex *idx, const char *s) {
    if (!s || !s[0]) return false;
    size_t mask = OS_LIN_PROC_IDX_SLOTS - 1u;
    size_t i = (size_t)(os_lin_fnv1a_bytes((const uint8_t *)s, strlen(s)) & mask);
    while (idx->exact[i]) {
        if (strcmp(idx->exact[i], s) == 0) return true;
        i = (i + 1u) & mask;
    }
    return false;
}

static inline bool os_lin_proc_index_has_icase(const OsLinProcIndex *idx, const char *s) {
    if (!s || !s[0]) return false;
    size_t mask = OS_LIN_PROC_IDX_SLOTS - 1u;
    size_t i = (size_t)(os_lin_fnv1a_lower(s) & mask);
    while (idx->icase[i]) {
        if (strcasecmp(idx->icase[i], s) == 0) return true;
        i = (i + 1u) & mask;
    }
    return false;
}

static inline bool os_lin_proc_index_matches(
    const OsLinProcIndex *idx, const OsLinAppTarget *t, OsLinLauncherAlias alias) {
    if (!idx || idx->nprocs == 0u || !t || t->is_self) return false;
    if (t->kind == OS_LIN_TARGET_FLATPAK) {
        if (!idx->has_flatpak || !t->value[0]) return false;
        for (size_t i = 0; i < idx->nprocs; i++) {
            if (idx->procs[i].flatpak_id[0] && strcmp(idx->procs[i].flatpak_id, t->value) == 0) return true;
        }
        return false;
    }
    if (t->kind == OS_LIN_TARGET_SNAP) {
        if (!idx->has_snap || !t->value[0]) return false;
        for (size_t i = 0; i < idx->nprocs; i++) {
            if (idx->procs[i].snap_pkg[0] && strcmp(idx->procs[i].snap_pkg, t->value) == 0) return true;
        }
        return false;
    }
    if (t->is_sandbox_wrapper) return false;
    if (t->kind == OS_LIN_TARGET_BIN) {
        if (os_lin_proc_index_has_exact(idx, t->value)) return true;
        if (alias != OS_LIN_ALIAS_NONE && (idx->alias_mask & (1u << (unsigned)alias)) != 0u) return true;
    }
    if (t->wm_class[0] && os_lin_proc_index_has_icase(idx, t->wm_class)) return true;
    return false;
}
