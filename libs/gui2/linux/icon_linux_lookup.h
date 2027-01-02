// Bounded, stat-revalidated directory-entry index for Linux icon lookup
// (included by libs/gui2/linux/icon_linux.c).
//
// Every cached directory snapshot is validated against (dev, ino, mtim, ctim)
// before use, and directories modified within the last 2 seconds are never
// cached so same-tick creations/deletions are discovered immediately (#1275).
// Positive filter hits are always verified with stat(), so hash/Bloom
// collisions can only cause an extra stat(), never a wrong result.
#pragma once

#include "icon_linux_internal.h"
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define SB_ICON_DIR_SLOTS       1024u
#define SB_ICON_DIR_BUCKETS     2048u
#define SB_ICON_DIR_HASH_MAX    256u
#define SB_ICON_DIR_BLOOM_WORDS 256u
#define SB_ICON_DIR_BLOOM_MASK  (SB_ICON_DIR_BLOOM_WORDS * 64u - 1u)
#define SB_ICON_DIR_HEAP_MAX    (160u * 1024u)
#define SB_ICON_DIR_SETTLE_SEC  2
#define SB_ICON_CAND_MAX        1024u
#define SB_ICON_EXT_COUNT       3
#define SB_ICON_FNV_OFFSET      14695981039346656037uLL
#define SB_ICON_FNV_PRIME       1099511628211uLL

enum {
    SB_ICON_DIR_FREE   = 0,
    SB_ICON_DIR_EMPTY  = 1,
    SB_ICON_DIR_HASHES = 2,
    SB_ICON_DIR_BLOOM  = 3,
};

typedef enum {
    SB_ICON_DS_ABSENT   = 0,
    SB_ICON_DS_UNCACHED = 1,
    SB_ICON_DS_CACHED   = 2,
} SbIconDirStatus;

typedef struct {
    uint64_t path_hash;
    uint64_t dev;
    uint64_t ino;
    int64_t  mtim_sec;
    int64_t  ctim_sec;
    int32_t  mtim_nsec;
    int32_t  ctim_nsec;
    uint32_t checked_gen;
    uint32_t last_use;
    char    *path;
    void    *data;
    uint16_t path_len;
    uint16_t count;
    uint16_t data_bytes;
    uint8_t  kind;
    uint8_t  _pad;
} SbIconDirSlot;

typedef struct {
    SbIconDirSlot   slots[SB_ICON_DIR_SLOTS];
    uint16_t        buckets[SB_ICON_DIR_BUCKETS]; // 0 = empty, else slot_idx + 1
    struct timespec now;
    size_t          heap_bytes;
    uint32_t        gen;
    uint32_t        use_clock;
    uint16_t        used;
    uint16_t        free_hint;
} SbIconLookupCache;

_Static_assert(sizeof(SbIconLookupCache) + SB_ICON_DIR_HEAP_MAX < 256u * 1024u,
               "icon lookup cache must stay under 256 KiB");

typedef struct {
    const char        *stem;
    size_t             stem_len;
    const char *const *exts;
    uint64_t           ext_hash[SB_ICON_EXT_COUNT];
    bool               has_slash;
} SbIconLookupQuery;

static SbIconLookupCache *g_icon_lookup;
static uint32_t           g_icon_lookup_batch_depth;
static bool               g_icon_lookup_batch_started;

static inline bool sb_icon_probe_file(const char *cand, char *out, size_t out_sz) {
    struct stat st;
    if (stat(cand, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > ICON_MAX_FILE_BYTES) {
        return false;
    }
    snprintf(out, out_sz, "%s", cand);
    return true;
}

static inline uint64_t sb_icon_fnv_cont(uint64_t h, const char *s, size_t n) {
    const uint8_t *p = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= SB_ICON_FNV_PRIME;
    }
    return h;
}

static inline uint64_t sb_icon_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9uLL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebuLL;
    x ^= x >> 31;
    return x;
}

static inline uint64_t sb_icon_name_hash(const char *s, size_t n) {
    return sb_icon_mix64(sb_icon_fnv_cont(SB_ICON_FNV_OFFSET, s, n));
}

static inline void sb_icon_query_init(SbIconLookupQuery *q, const char *stem, const char *const *exts) {
    q->stem = stem;
    q->stem_len = strlen(stem);
    q->exts = exts;
    q->has_slash = (memchr(stem, '/', q->stem_len) != NULL);
    uint64_t base = sb_icon_fnv_cont(SB_ICON_FNV_OFFSET, stem, q->stem_len);
    for (int i = 0; i < SB_ICON_EXT_COUNT; i++) {
        q->ext_hash[i] = sb_icon_mix64(sb_icon_fnv_cont(base, exts[i], 4u));
    }
}

static inline void sb_icon_bloom_add(uint64_t *bits, uint64_t h) {
    for (int shift = 0; shift < 64; shift += 16) {
        uint32_t b = (uint32_t)(h >> shift) & SB_ICON_DIR_BLOOM_MASK;
        bits[b >> 6] |= 1uLL << (b & 63u);
    }
}

static inline bool sb_icon_bloom_has(const uint64_t *bits, uint64_t h) {
    for (int shift = 0; shift < 64; shift += 16) {
        uint32_t b = (uint32_t)(h >> shift) & SB_ICON_DIR_BLOOM_MASK;
        if ((bits[b >> 6] & (1uLL << (b & 63u))) == 0u) return false;
    }
    return true;
}

static int sb_icon_cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static inline bool sb_icon_slot_may_have(const SbIconDirSlot *s, uint64_t name_hash) {
    if (s->kind == SB_ICON_DIR_EMPTY) return false;
    if (s->kind == SB_ICON_DIR_HASHES) {
        const uint32_t *arr = (const uint32_t *)s->data;
        uint32_t target = (uint32_t)name_hash;
        uint32_t lo = 0u, hi = s->count;
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo) >> 1);
            if (arr[mid] < target) lo = mid + 1u;
            else if (arr[mid] > target) hi = mid;
            else return true;
        }
        return false;
    }
    if (s->kind == SB_ICON_DIR_BLOOM) {
        return sb_icon_bloom_has((const uint64_t *)s->data, name_hash);
    }
    return true;
}

static inline void sb_icon_lookup_batch_begin(void) {
    if (g_icon_lookup_batch_depth++ == 0u) g_icon_lookup_batch_started = false;
}

static inline void sb_icon_lookup_batch_end(void) {
    if (g_icon_lookup_batch_depth > 0u) g_icon_lookup_batch_depth--;
}

static void sb_icon_lookup_free(void) {
    SbIconLookupCache *c = g_icon_lookup;
    if (!c) return;
    for (uint32_t i = 0; i < SB_ICON_DIR_SLOTS; i++) {
        if (c->slots[i].kind != SB_ICON_DIR_FREE) {
            free(c->slots[i].path);
            free(c->slots[i].data);
        }
    }
    free(c);
    g_icon_lookup = NULL;
    g_icon_lookup_batch_started = false;
}

static void sb_icon_lookup_begin(void) {
    if (!g_icon_lookup) {
        g_icon_lookup = (SbIconLookupCache *)calloc(1u, sizeof(SbIconLookupCache));
        if (!g_icon_lookup) return;
    }
    if (g_icon_lookup_batch_depth > 0u && g_icon_lookup_batch_started) return;
    SbIconLookupCache *c = g_icon_lookup;
    if (clock_gettime(CLOCK_REALTIME, &c->now) != 0) {
        c->now.tv_sec = 0;
        c->now.tv_nsec = 0;
    }
    if (++c->gen == 0u) {
        for (uint32_t i = 0; i < SB_ICON_DIR_SLOTS; i++) c->slots[i].checked_gen = 0u;
        c->gen = 1u;
    }
    if (g_icon_lookup_batch_depth > 0u) g_icon_lookup_batch_started = true;
}

static inline bool sb_icon_dir_is_settled(const struct stat *st, const struct timespec *now) {
    if (now->tv_sec <= 0 || st->st_mtim.tv_sec > now->tv_sec) return false;
    if (st->st_mtim.tv_sec < 0) return true;
    int64_t dsec = (int64_t)now->tv_sec - (int64_t)st->st_mtim.tv_sec;
    if (dsec > SB_ICON_DIR_SETTLE_SEC) return true;
    if (dsec < SB_ICON_DIR_SETTLE_SEC) return false;
    return now->tv_nsec >= st->st_mtim.tv_nsec;
}

static inline bool sb_icon_stat_same(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
           a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

static inline bool sb_icon_slot_stat_eq(const SbIconDirSlot *s, const struct stat *st) {
    return s->dev == (uint64_t)st->st_dev &&
           s->ino == (uint64_t)st->st_ino &&
           s->mtim_sec == (int64_t)st->st_mtim.tv_sec &&
           s->mtim_nsec == (int32_t)st->st_mtim.tv_nsec &&
           s->ctim_sec == (int64_t)st->st_ctim.tv_sec &&
           s->ctim_nsec == (int32_t)st->st_ctim.tv_nsec;
}

static int sb_icon_bucket_find(const SbIconLookupCache *c, const char *path, size_t len, uint64_t hash) {
    const uint32_t mask = SB_ICON_DIR_BUCKETS - 1u;
    uint32_t pos = (uint32_t)hash & mask;
    for (;;) {
        uint16_t entry = c->buckets[pos];
        if (entry == 0u) return -1;
        uint16_t idx = (uint16_t)(entry - 1u);
        const SbIconDirSlot *s = &c->slots[idx];
        if (s->path_hash == hash && s->path_len == len && memcmp(s->path, path, len) == 0) {
            return (int)idx;
        }
        pos = (pos + 1u) & mask;
    }
}

static void sb_icon_bucket_insert(SbIconLookupCache *c, uint16_t slot_idx, uint64_t hash) {
    const uint32_t mask = SB_ICON_DIR_BUCKETS - 1u;
    uint32_t pos = (uint32_t)hash & mask;
    while (c->buckets[pos] != 0u) pos = (pos + 1u) & mask;
    c->buckets[pos] = (uint16_t)(slot_idx + 1u);
}

static void sb_icon_bucket_remove(SbIconLookupCache *c, uint16_t slot_idx, uint64_t hash) {
    const uint32_t mask = SB_ICON_DIR_BUCKETS - 1u;
    uint32_t pos = (uint32_t)hash & mask;
    uint16_t target = (uint16_t)(slot_idx + 1u);
    while (c->buckets[pos] != 0u && c->buckets[pos] != target) pos = (pos + 1u) & mask;
    if (c->buckets[pos] != target) return;
    uint32_t hole = pos;
    for (;;) {
        pos = (pos + 1u) & mask;
        uint16_t entry = c->buckets[pos];
        if (entry == 0u) {
            c->buckets[hole] = 0u;
            return;
        }
        uint32_t home = (uint32_t)c->slots[entry - 1u].path_hash & mask;
        if (((pos - home) & mask) >= ((pos - hole) & mask)) {
            c->buckets[hole] = entry;
            hole = pos;
        }
    }
}

static void sb_icon_slot_clear(SbIconLookupCache *c, uint16_t idx) {
    SbIconDirSlot *s = &c->slots[idx];
    if (s->kind == SB_ICON_DIR_FREE) return;
    sb_icon_bucket_remove(c, idx, s->path_hash);
    size_t freed = (size_t)s->path_len + 1u + (size_t)s->data_bytes;
    c->heap_bytes = (c->heap_bytes >= freed) ? (c->heap_bytes - freed) : 0u;
    free(s->path);
    free(s->data);
    memset(s, 0, sizeof(*s));
    if (c->used > 0u) c->used--;
    c->free_hint = idx;
}

static inline bool sb_icon_slot_evictable(const SbIconLookupCache *c, uint32_t i, int protect_idx) {
    return (int)i != protect_idx &&
           c->slots[i].kind != SB_ICON_DIR_FREE &&
           (c->gen == 0u || c->slots[i].checked_gen != c->gen);
}

static bool sb_icon_dir_has_evictable(const SbIconLookupCache *c, int protect_idx) {
    for (uint32_t i = 0; i < SB_ICON_DIR_SLOTS; i++) {
        if (sb_icon_slot_evictable(c, i, protect_idx)) return true;
    }
    return false;
}

static bool sb_icon_dir_evict_one(SbIconLookupCache *c, int protect_idx) {
    int best = -1;
    uint32_t best_age = 0u;
    for (uint32_t i = 0; i < SB_ICON_DIR_SLOTS; i++) {
        if (!sb_icon_slot_evictable(c, i, protect_idx)) continue;
        uint32_t age = c->use_clock - c->slots[i].last_use;
        if (best < 0 || age > best_age) {
            best = (int)i;
            best_age = age;
        }
    }
    if (best < 0) return false;
    sb_icon_slot_clear(c, (uint16_t)best);
    return true;
}

static bool sb_icon_dir_scan(const char *path, const struct stat *st,
                             uint8_t *out_kind, void **out_data,
                             uint16_t *out_count, uint16_t *out_bytes) {
    DIR *d = opendir(path);
    if (!d) return false;

    uint64_t stack_h[SB_ICON_DIR_HASH_MAX];
    uint64_t stack_bloom[SB_ICON_DIR_BLOOM_WORDS];
    uint32_t count = 0u;
    bool use_bloom = false;
    bool ok = true;

    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno != 0) ok = false;
            break;
        }
        const char *nm = de->d_name;
        if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) continue;
        uint64_t h = sb_icon_name_hash(nm, strlen(nm));
        if (!use_bloom) {
            if (count < SB_ICON_DIR_HASH_MAX) {
                stack_h[count++] = h;
                continue;
            }
            memset(stack_bloom, 0, sizeof(stack_bloom));
            for (uint32_t i = 0; i < count; i++) sb_icon_bloom_add(stack_bloom, stack_h[i]);
            use_bloom = true;
        }
        sb_icon_bloom_add(stack_bloom, h);
    }

    struct stat st_after;
    if (ok && (fstat(dirfd(d), &st_after) != 0 || !sb_icon_stat_same(st, &st_after))) {
        ok = false;
    }
    closedir(d);
    if (!ok) return false;

    if (!use_bloom && count == 0u) {
        *out_kind = SB_ICON_DIR_EMPTY;
        *out_data = NULL;
        *out_count = 0u;
        *out_bytes = 0u;
        return true;
    }
    if (!use_bloom) {
        size_t bytes = (size_t)count * sizeof(uint32_t);
        uint32_t *arr = (uint32_t *)malloc(bytes);
        if (!arr) return false;
        for (uint32_t i = 0; i < count; i++) arr[i] = (uint32_t)stack_h[i];
        if (count > 1u) qsort(arr, count, sizeof(uint32_t), sb_icon_cmp_u32);
        *out_kind = SB_ICON_DIR_HASHES;
        *out_data = arr;
        *out_count = (uint16_t)count;
        *out_bytes = (uint16_t)bytes;
        return true;
    }
    uint64_t *bits = (uint64_t *)malloc(sizeof(stack_bloom));
    if (!bits) return false;
    memcpy(bits, stack_bloom, sizeof(stack_bloom));
    *out_kind = SB_ICON_DIR_BLOOM;
    *out_data = bits;
    *out_count = 0u;
    *out_bytes = (uint16_t)sizeof(stack_bloom);
    return true;
}

static SbIconDirStatus sb_icon_dir_state(const char *path, size_t len, uint64_t hash,
                                         const SbIconDirSlot **out_slot) {
    *out_slot = NULL;
    SbIconLookupCache *c = g_icon_lookup;
    int idx = (c && len < SB_ICON_CAND_MAX) ? sb_icon_bucket_find(c, path, len, hash) : -1;
    if (idx >= 0 && c->slots[idx].checked_gen == c->gen) {
        c->slots[idx].last_use = ++c->use_clock;
        *out_slot = &c->slots[idx];
        return SB_ICON_DS_CACHED;
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (idx >= 0) sb_icon_slot_clear(c, (uint16_t)idx);
        return SB_ICON_DS_ABSENT;
    }
    if (!c || len >= SB_ICON_CAND_MAX) return SB_ICON_DS_UNCACHED;

    if (!sb_icon_dir_is_settled(&st, &c->now)) {
        if (idx >= 0) sb_icon_slot_clear(c, (uint16_t)idx);
        return SB_ICON_DS_UNCACHED;
    }
    if (idx >= 0 && sb_icon_slot_stat_eq(&c->slots[idx], &st)) {
        c->slots[idx].checked_gen = c->gen;
        c->slots[idx].last_use = ++c->use_clock;
        *out_slot = &c->slots[idx];
        return SB_ICON_DS_CACHED;
    }

    if (idx < 0 &&
        (c->used >= SB_ICON_DIR_SLOTS || c->heap_bytes + len + 1u > SB_ICON_DIR_HEAP_MAX) &&
        !sb_icon_dir_has_evictable(c, -1)) {
        return SB_ICON_DS_UNCACHED;
    }

    uint8_t kind = SB_ICON_DIR_FREE;
    void *data = NULL;
    uint16_t count = 0u, data_bytes = 0u;
    if (!sb_icon_dir_scan(path, &st, &kind, &data, &count, &data_bytes)) {
        if (idx >= 0) sb_icon_slot_clear(c, (uint16_t)idx);
        return SB_ICON_DS_UNCACHED;
    }

    if (idx >= 0) {
        SbIconDirSlot *s = &c->slots[idx];
        c->heap_bytes = (c->heap_bytes >= s->data_bytes) ? (c->heap_bytes - s->data_bytes) : 0u;
        free(s->data);
        s->data = NULL;
        s->data_bytes = 0u;
        while (c->heap_bytes + data_bytes > SB_ICON_DIR_HEAP_MAX) {
            if (!sb_icon_dir_evict_one(c, idx)) {
                free(data);
                sb_icon_slot_clear(c, (uint16_t)idx);
                return SB_ICON_DS_UNCACHED;
            }
        }
    } else {
        size_t need = len + 1u + (size_t)data_bytes;
        while (c->used >= SB_ICON_DIR_SLOTS || c->heap_bytes + need > SB_ICON_DIR_HEAP_MAX) {
            if (!sb_icon_dir_evict_one(c, -1)) {
                free(data);
                return SB_ICON_DS_UNCACHED;
            }
        }
        char *pcopy = (char *)malloc(len + 1u);
        if (!pcopy) {
            free(data);
            return SB_ICON_DS_UNCACHED;
        }
        memcpy(pcopy, path, len);
        pcopy[len] = '\0';
        uint16_t slot_i = c->free_hint;
        while (c->slots[slot_i].kind != SB_ICON_DIR_FREE) {
            slot_i = (uint16_t)((slot_i + 1u) % SB_ICON_DIR_SLOTS);
        }
        c->free_hint = (uint16_t)((slot_i + 1u) % SB_ICON_DIR_SLOTS);
        c->slots[slot_i].path = pcopy;
        c->slots[slot_i].path_len = (uint16_t)len;
        c->slots[slot_i].path_hash = hash;
        sb_icon_bucket_insert(c, slot_i, hash);
        c->heap_bytes += len + 1u;
        c->used++;
        idx = (int)slot_i;
    }

    SbIconDirSlot *s = &c->slots[idx];
    s->dev = (uint64_t)st.st_dev;
    s->ino = (uint64_t)st.st_ino;
    s->mtim_sec = (int64_t)st.st_mtim.tv_sec;
    s->mtim_nsec = (int32_t)st.st_mtim.tv_nsec;
    s->ctim_sec = (int64_t)st.st_ctim.tv_sec;
    s->ctim_nsec = (int32_t)st.st_ctim.tv_nsec;
    s->checked_gen = c->gen;
    s->last_use = ++c->use_clock;
    s->data = data;
    s->count = count;
    s->data_bytes = data_bytes;
    s->kind = kind;
    c->heap_bytes += data_bytes;
    *out_slot = s;
    return SB_ICON_DS_CACHED;
}

static inline bool sb_icon_dir_exists(const char *dir, size_t len, uint64_t fnv) {
    const SbIconDirSlot *slot = NULL;
    return sb_icon_dir_state(dir, len, sb_icon_mix64(fnv), &slot) != SB_ICON_DS_ABSENT;
}

static inline bool sb_icon_dir_may_have_child(const char *dir, size_t len, uint64_t fnv,
                                              const char *child, size_t child_len) {
    const SbIconDirSlot *slot = NULL;
    SbIconDirStatus ds = sb_icon_dir_state(dir, len, sb_icon_mix64(fnv), &slot);
    if (ds == SB_ICON_DS_ABSENT) return false;
    if (ds == SB_ICON_DS_CACHED) return sb_icon_slot_may_have(slot, sb_icon_name_hash(child, child_len));
    return true;
}

static bool sb_icon_probe_leaf(char buf[SB_ICON_CAND_MAX], size_t dir_len,
                               SbIconDirStatus ds, const SbIconDirSlot *slot,
                               const SbIconLookupQuery *q, const char *exact_name,
                               char *out, size_t out_sz) {
    if (ds == SB_ICON_DS_ABSENT) return false;
    bool use_filter = (ds == SB_ICON_DS_CACHED && !q->has_slash);
    if (use_filter && slot->kind == SB_ICON_DIR_EMPTY) return false;

    if (exact_name) {
        size_t elen = strlen(exact_name);
        if (dir_len + 1u + elen < SB_ICON_CAND_MAX &&
            (!use_filter || sb_icon_slot_may_have(slot, sb_icon_name_hash(exact_name, elen)))) {
            buf[dir_len] = '/';
            memcpy(buf + dir_len + 1u, exact_name, elen + 1u);
            if (sb_icon_probe_file(buf, out, out_sz)) return true;
        }
    }

    if (dir_len + 1u + q->stem_len + 4u >= SB_ICON_CAND_MAX) return false;
    bool stem_copied = false;
    for (int ei = 0; ei < SB_ICON_EXT_COUNT; ei++) {
        if (use_filter && !sb_icon_slot_may_have(slot, q->ext_hash[ei])) continue;
        if (!stem_copied) {
            buf[dir_len] = '/';
            memcpy(buf + dir_len + 1u, q->stem, q->stem_len);
            stem_copied = true;
        }
        memcpy(buf + dir_len + 1u + q->stem_len, q->exts[ei], 5u);
        if (sb_icon_probe_file(buf, out, out_sz)) return true;
    }
    return false;
}

static bool sb_icon_lookup_in_subdir(const char *tdir, size_t tdir_len, uint64_t tdir_fnv,
                                     const char *subdir, const SbIconLookupQuery *q,
                                     char *out, size_t out_sz) {
    if (tdir_len >= SB_ICON_CAND_MAX) return false;
    const SbIconDirSlot *slot = NULL;
    SbIconDirStatus ds = sb_icon_dir_state(tdir, tdir_len, sb_icon_mix64(tdir_fnv), &slot);
    if (ds == SB_ICON_DS_ABSENT) return false;

    char buf[SB_ICON_CAND_MAX];
    memcpy(buf, tdir, tdir_len);
    size_t len = tdir_len;
    uint64_t fnv = tdir_fnv;

    const char *p = subdir;
    while (*p) {
        const char *sl = strchr(p, '/');
        size_t seg = sl ? (size_t)(sl - p) : strlen(p);
        if (ds == SB_ICON_DS_CACHED && !sb_icon_slot_may_have(slot, sb_icon_name_hash(p, seg))) {
            return false;
        }
        if (len + 1u + seg >= sizeof(buf)) return false;
        buf[len] = '/';
        memcpy(buf + len + 1u, p, seg);
        fnv = sb_icon_fnv_cont(fnv, buf + len, 1u + seg);
        len += 1u + seg;
        buf[len] = '\0';
        ds = sb_icon_dir_state(buf, len, sb_icon_mix64(fnv), &slot);
        if (ds == SB_ICON_DS_ABSENT) return false;
        if (!sl) break;
        p = sl + 1;
    }
    return sb_icon_probe_leaf(buf, len, ds, slot, q, NULL, out, out_sz);
}

static bool sb_icon_lookup_in_dir(const char *dir, const SbIconLookupQuery *q,
                                  const char *exact_name, char *out, size_t out_sz) {
    size_t len = strlen(dir);
    if (len >= SB_ICON_CAND_MAX) return false;
    uint64_t fnv = sb_icon_fnv_cont(SB_ICON_FNV_OFFSET, dir, len);
    const SbIconDirSlot *slot = NULL;
    SbIconDirStatus ds = sb_icon_dir_state(dir, len, sb_icon_mix64(fnv), &slot);
    if (ds == SB_ICON_DS_ABSENT) return false;
    char buf[SB_ICON_CAND_MAX];
    memcpy(buf, dir, len);
    buf[len] = '\0';
    return sb_icon_probe_leaf(buf, len, ds, slot, q, exact_name, out, out_sz);
}
