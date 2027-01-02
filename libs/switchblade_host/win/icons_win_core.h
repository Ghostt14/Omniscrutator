// Pure C23 helpers for the Windows icon atlas: dirty-rect accumulation and a
// bounded newest-first (LIFO) deduplicated extraction queue. No OS headers.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

#define SBW_ICON_JOB_CAP    64u
#define SBW_ICON_FAILED_CAP 256u

// ----------------------------------------------------------------------------
// Half-open dirty bounding rectangle [x0, x1) x [y0, y1) in atlas pixels
// ----------------------------------------------------------------------------

typedef struct SbwDirtyRect {
    uint32_t x0, y0, x1, y1;
    bool dirty;
    bool full;
} SbwDirtyRect;

static inline void sbw_dirty_reset(SbwDirtyRect *d) {
    if (!d) return;
    *d = (SbwDirtyRect){ 0u, 0u, 0u, 0u, false, false };
}

static inline void sbw_dirty_mark_full(SbwDirtyRect *d, uint32_t dim) {
    if (!d || dim == 0u) return;
    *d = (SbwDirtyRect){ 0u, 0u, dim, dim, true, true };
}

static inline void sbw_dirty_mark_rect(
    SbwDirtyRect *d, uint32_t dim,
    uint32_t x, uint32_t y, uint32_t w, uint32_t h
) {
    if (!d || dim == 0u || w == 0u || h == 0u || x >= dim || y >= dim) return;
    if (d->full) return;
    uint32_t rx1 = (w > dim - x) ? dim : (x + w);
    uint32_t ry1 = (h > dim - y) ? dim : (y + h);
    if (!d->dirty) {
        d->x0 = x;
        d->y0 = y;
        d->x1 = rx1;
        d->y1 = ry1;
        d->dirty = true;
    } else {
        if (x < d->x0) d->x0 = x;
        if (y < d->y0) d->y0 = y;
        if (rx1 > d->x1) d->x1 = rx1;
        if (ry1 > d->y1) d->y1 = ry1;
    }
    if (d->x0 == 0u && d->y0 == 0u && d->x1 == dim && d->y1 == dim) {
        d->full = true;
    }
}

// Marks a tile [px, px+w) x [py, py+h), optionally including its 1px gutter ring.
static inline void sbw_dirty_mark_tile(
    SbwDirtyRect *d, uint32_t dim,
    uint32_t px, uint32_t py, uint32_t w, uint32_t h, bool gutter
) {
    if (!d || dim == 0u || w == 0u || h == 0u || px >= dim || py >= dim) return;
    if (!gutter) {
        sbw_dirty_mark_rect(d, dim, px, py, w, h);
        return;
    }
    uint32_t gx0 = (px > 0u) ? (px - 1u) : 0u;
    uint32_t gy0 = (py > 0u) ? (py - 1u) : 0u;
    uint32_t rx1 = (w > dim - px) ? dim : (px + w);
    uint32_t ry1 = (h > dim - py) ? dim : (py + h);
    uint32_t gx1 = (rx1 < dim) ? (rx1 + 1u) : dim;
    uint32_t gy1 = (ry1 < dim) ? (ry1 + 1u) : dim;
    sbw_dirty_mark_rect(d, dim, gx0, gy0, gx1 - gx0, gy1 - gy0);
}

static inline bool sbw_dirty_take(
    SbwDirtyRect *d, uint32_t dim, bool force_all,
    uint32_t *out_x, uint32_t *out_y, uint32_t *out_w, uint32_t *out_h,
    bool *out_full
) {
    if (out_x) *out_x = 0u;
    if (out_y) *out_y = 0u;
    if (out_w) *out_w = 0u;
    if (out_h) *out_h = 0u;
    if (out_full) *out_full = false;
    if (!d || dim == 0u) return false;
    if (!d->dirty && !force_all) return false;
    bool is_full = force_all || d->full ||
                   (d->x0 == 0u && d->y0 == 0u && d->x1 >= dim && d->y1 >= dim);
    if (is_full) {
        if (out_w) *out_w = dim;
        if (out_h) *out_h = dim;
        if (out_full) *out_full = true;
    } else {
        if (out_x) *out_x = d->x0;
        if (out_y) *out_y = d->y0;
        if (out_w) *out_w = d->x1 - d->x0;
        if (out_h) *out_h = d->y1 - d->y0;
    }
    sbw_dirty_reset(d);
    return true;
}

// ----------------------------------------------------------------------------
// Bounded newest-first (LIFO) deduplicated icon extraction queue
//
// Pending jobs live in a ring [head, head + count) ordered oldest -> newest.
// Re-requesting a pending key promotes it to the newest end; pushing when full
// evicts the oldest entry so fast typing never backlogs stale search prefixes.
// Callers own job.spec memory (returned via out_evicted / pop / remove).
// ----------------------------------------------------------------------------

typedef struct SbwIconJob {
    uint64_t key;
    uint64_t src_hash;
    uint64_t gen;
    uint8_t *spec;
    uint32_t spec_len;
    uint32_t px_w;
    uint32_t px_h;
    uint16_t size_milli;
    uint8_t  kind;
    uint8_t  weight;
    float    scale;
} SbwIconJob;

typedef enum SbwIconPushResult {
    SBW_ICON_PUSH_ADDED       = 0,
    SBW_ICON_PUSH_DUP_ACTIVE  = 1,
    SBW_ICON_PUSH_DUP_PENDING = 2,
} SbwIconPushResult;

typedef struct SbwIconQueue {
    SbwIconJob items[SBW_ICON_JOB_CAP];
    uint32_t   head;
    uint32_t   count;
    uint64_t   active_key;
    uint64_t   active_src_hash;
    bool       has_active;
    bool       active_evicted;
} SbwIconQueue;

static inline bool sbw_icon_queue_touch(SbwIconQueue *q, uint64_t key) {
    if (!q) return false;
    if (q->has_active && !q->active_evicted && q->active_key == key) return true;
    for (uint32_t i = 0u; i < q->count; i++) {
        uint32_t ix = (q->head + i) % SBW_ICON_JOB_CAP;
        if (q->items[ix].key != key) continue;
        if (i + 1u < q->count) {
            SbwIconJob hit = q->items[ix];
            for (uint32_t j = i; j + 1u < q->count; j++) {
                uint32_t dst = (q->head + j) % SBW_ICON_JOB_CAP;
                uint32_t src = (q->head + j + 1u) % SBW_ICON_JOB_CAP;
                q->items[dst] = q->items[src];
            }
            uint32_t tail = (q->head + q->count - 1u) % SBW_ICON_JOB_CAP;
            q->items[tail] = hit;
        }
        return true;
    }
    return false;
}

static inline SbwIconPushResult sbw_icon_queue_push(
    SbwIconQueue *q, const SbwIconJob *job,
    SbwIconJob *out_evicted, bool *did_evict
) {
    if (did_evict) *did_evict = false;
    if (out_evicted) memset(out_evicted, 0, sizeof(*out_evicted));
    if (!q || !job) return SBW_ICON_PUSH_DUP_PENDING;
    if (q->has_active && !q->active_evicted && q->active_key == job->key) {
        return SBW_ICON_PUSH_DUP_ACTIVE;
    }
    if (sbw_icon_queue_touch(q, job->key)) {
        return SBW_ICON_PUSH_DUP_PENDING;
    }
    if (q->count == SBW_ICON_JOB_CAP) {
        if (out_evicted) *out_evicted = q->items[q->head];
        if (did_evict) *did_evict = true;
        q->items[q->head] = *job;
        q->head = (q->head + 1u) % SBW_ICON_JOB_CAP;
        return SBW_ICON_PUSH_ADDED;
    }
    uint32_t slot = (q->head + q->count) % SBW_ICON_JOB_CAP;
    q->items[slot] = *job;
    q->count++;
    return SBW_ICON_PUSH_ADDED;
}

static inline bool sbw_icon_queue_pop_newest(SbwIconQueue *q, SbwIconJob *out) {
    if (!q || q->count == 0u) return false;
    q->count--;
    uint32_t slot = (q->head + q->count) % SBW_ICON_JOB_CAP;
    SbwIconJob job = q->items[slot];
    memset(&q->items[slot], 0, sizeof(q->items[slot]));
    q->has_active = true;
    q->active_evicted = false;
    q->active_key = job.key;
    q->active_src_hash = job.src_hash;
    if (out) *out = job;
    return true;
}

static inline bool sbw_icon_queue_pop_oldest_raw(SbwIconQueue *q, SbwIconJob *out) {
    if (!q || q->count == 0u) return false;
    if (out) *out = q->items[q->head];
    memset(&q->items[q->head], 0, sizeof(q->items[q->head]));
    q->head = (q->head + 1u) % SBW_ICON_JOB_CAP;
    q->count--;
    return true;
}

// Clears the active marker and returns true if the active job was NOT evicted.
static inline bool sbw_icon_queue_finish_active(SbwIconQueue *q, uint64_t key) {
    if (!q || !q->has_active || q->active_key != key) return false;
    bool keep = !q->active_evicted;
    q->has_active = false;
    q->active_evicted = false;
    q->active_key = 0u;
    q->active_src_hash = 0u;
    return keep;
}

// Removes pending jobs whose src_hash matches h1 or h2, returning how many were
// copied into out_removed (capacity >= SBW_ICON_JOB_CAP). Also flags a matching
// active job as evicted so its stale result is discarded on completion.
static inline uint32_t sbw_icon_queue_evict_hash(
    SbwIconQueue *q, uint64_t h1, uint64_t h2, SbwIconJob *out_removed
) {
    if (!q) return 0u;
    if (q->has_active && (q->active_src_hash == h1 || q->active_src_hash == h2)) {
        q->active_evicted = true;
    }
    uint32_t kept = 0u;
    uint32_t removed = 0u;
    uint32_t orig_count = q->count;
    for (uint32_t i = 0u; i < orig_count; i++) {
        uint32_t src = (q->head + i) % SBW_ICON_JOB_CAP;
        SbwIconJob job = q->items[src];
        if (job.src_hash == h1 || job.src_hash == h2) {
            if (out_removed) out_removed[removed] = job;
            removed++;
        } else {
            uint32_t dst = (q->head + kept) % SBW_ICON_JOB_CAP;
            if (dst != src) q->items[dst] = job;
            kept++;
        }
    }
    for (uint32_t i = kept; i < orig_count; i++) {
        uint32_t slot = (q->head + i) % SBW_ICON_JOB_CAP;
        memset(&q->items[slot], 0, sizeof(q->items[slot]));
    }
    q->count = kept;
    if (kept == 0u) q->head = 0u;
    return removed;
}

// ----------------------------------------------------------------------------
// Bounded failed-key ring (with src_hash for targeted eviction)
// ----------------------------------------------------------------------------

typedef struct SbwIconFailedSet {
    uint64_t keys[SBW_ICON_FAILED_CAP];
    uint64_t hashes[SBW_ICON_FAILED_CAP];
    uint32_t count;
    uint32_t next;
} SbwIconFailedSet;

static inline bool sbw_icon_failed_contains(const SbwIconFailedSet *s, uint64_t key) {
    if (!s) return false;
    for (uint32_t i = 0u; i < s->count; i++) {
        if (s->keys[i] == key) return true;
    }
    return false;
}

static inline void sbw_icon_failed_add(SbwIconFailedSet *s, uint64_t key, uint64_t src_hash) {
    if (!s || sbw_icon_failed_contains(s, key)) return;
    if (s->count < SBW_ICON_FAILED_CAP) {
        s->keys[s->count] = key;
        s->hashes[s->count] = src_hash;
        s->count++;
    } else {
        s->keys[s->next] = key;
        s->hashes[s->next] = src_hash;
        s->next = (s->next + 1u) % SBW_ICON_FAILED_CAP;
    }
}

static inline void sbw_icon_failed_evict_hash(SbwIconFailedSet *s, uint64_t h1, uint64_t h2) {
    if (!s) return;
    uint32_t kept = 0u;
    for (uint32_t i = 0u; i < s->count; i++) {
        if (s->hashes[i] == h1 || s->hashes[i] == h2) continue;
        if (kept != i) {
            s->keys[kept] = s->keys[i];
            s->hashes[kept] = s->hashes[i];
        }
        kept++;
    }
    s->count = kept;
    if (s->next >= kept) s->next = 0u;
}

static inline void sbw_icon_failed_clear(SbwIconFailedSet *s) {
    if (!s) return;
    s->count = 0u;
    s->next = 0u;
}

// ----------------------------------------------------------------------------
// Row image-thumbnail eligibility policy (no OS headers)
// ----------------------------------------------------------------------------

// Skip full-file decode above 32 MiB for row-sized icons (shell cache only).
#define SBW_ROW_THUMB_MAX_BYTES (32uLL * 1024uLL * 1024uLL)

#define SBW_ATTR_INVALID               0xFFFFFFFFu
#define SBW_ATTR_DIRECTORY             0x00000010u
#define SBW_ATTR_OFFLINE               0x00001000u
#define SBW_ATTR_RECALL_ON_OPEN        0x00040000u
#define SBW_ATTR_RECALL_ON_DATA_ACCESS 0x00400000u

#define SBW_DRIVE_REMOVABLE 2u
#define SBW_DRIVE_FIXED     3u
#define SBW_DRIVE_RAMDISK   6u

typedef enum SbwThumbPolicy {
    SBW_THUMB_SKIP       = 0, // fall back to normal file icon without reading file
    SBW_THUMB_CACHE_ONLY = 1, // try SIIGBF_INCACHEONLY only (e.g. huge local file)
    SBW_THUMB_EXTRACT    = 2, // try shell cache, then WIC / shell thumbnail provider
} SbwThumbPolicy;

static inline bool sbw_attrs_is_cloud_only(uint32_t attrs) {
    if (attrs == SBW_ATTR_INVALID) return false;
    return (attrs & (SBW_ATTR_OFFLINE | SBW_ATTR_RECALL_ON_DATA_ACCESS |
                     SBW_ATTR_RECALL_ON_OPEN)) != 0u;
}

static inline bool sbw_drive_type_is_local(uint32_t drive_type) {
    return drive_type == SBW_DRIVE_FIXED ||
           drive_type == SBW_DRIVE_REMOVABLE ||
           drive_type == SBW_DRIVE_RAMDISK;
}

// Returns the uppercase ASCII drive letter ('A'..'Z') for an absolute local
// drive path ("C:\...", "C:/...", "\\?\C:\..."), or 0 for UNC, device,
// scheme, relative, drive-relative, or NTFS alternate-data-stream paths.
static inline char sbw_path_local_drive_letter_utf8(const uint8_t *s, size_t len) {
    if (!s || len < 3u) return 0;
    size_t off = 0u;
    if (len >= 7u &&
        (s[0] == '\\' || s[0] == '/') &&
        (s[1] == '\\' || s[1] == '/') &&
        s[2] == '?' &&
        (s[3] == '\\' || s[3] == '/')) {
        off = 4u;
    }
    if (len - off < 3u) return 0;
    uint8_t c = s[off];
    if (c >= 'a' && c <= 'z') c = (uint8_t)(c - ('a' - 'A'));
    if (c < 'A' || c > 'Z') return 0;
    if (s[off + 1u] != ':') return 0;
    if (s[off + 2u] != '\\' && s[off + 2u] != '/') return 0;
    for (size_t i = off + 3u; i < len; i++) {
        if (s[i] == ':' || s[i] == 0u) return 0;
    }
    return (char)c;
}

static inline SbwThumbPolicy sbw_image_thumb_policy(
    bool is_local_drive, uint32_t attrs, uint64_t file_size
) {
    if (!is_local_drive) return SBW_THUMB_SKIP;
    if (attrs == SBW_ATTR_INVALID || (attrs & SBW_ATTR_DIRECTORY) != 0u) {
        return SBW_THUMB_SKIP;
    }
    if (sbw_attrs_is_cloud_only(attrs)) return SBW_THUMB_SKIP;
    if (file_size == 0u) return SBW_THUMB_SKIP;
    if (file_size > SBW_ROW_THUMB_MAX_BYTES) return SBW_THUMB_CACHE_ONLY;
    return SBW_THUMB_EXTRACT;
}

// ----------------------------------------------------------------------------
// .lnk shortcut icon resolution policy (no OS headers)
// ----------------------------------------------------------------------------

// True when `s` is a bare Windows filename (such as "notepad.exe" or
// "shell32.dll") with no directory separators, drive/scheme/ADS colon,
// wildcards, quotes, control characters, or dot-segment ("." / "..").
static inline bool sbw_is_bare_icon_name_wide(const wchar_t *s) {
    if (!s || !s[0]) return false;
    if (s[0] == L'.' && (s[1] == 0 || (s[1] == L'.' && s[2] == 0))) return false;
    for (const wchar_t *p = s; *p; p++) {
        uint32_t c = (uint32_t)*p;
        if (c < 0x20u || c == 0x7Fu) return false;
        if (c == (uint32_t)'\\' || c == (uint32_t)'/' || c == (uint32_t)':' ||
            c == (uint32_t)'<' || c == (uint32_t)'>' || c == (uint32_t)'"' ||
            c == (uint32_t)'|' || c == (uint32_t)'?' || c == (uint32_t)'*') {
            return false;
        }
    }
    return true;
}

// Joins a directory slice (stripping one pair of surrounding ASCII double
// quotes and trailing slashes) with a bare filename into `out`. Callers must
// still verify that the directory and joined path sit on a local drive before
// touching the filesystem.
static inline bool sbw_join_dir_file_wide(const wchar_t *dir, size_t dir_len,
                                          const wchar_t *name,
                                          wchar_t *out, size_t cap) {
    if (!dir || !out || cap < 4u || !sbw_is_bare_icon_name_wide(name)) return false;
    if (dir_len >= 2u && dir[0] == L'"' && dir[dir_len - 1u] == L'"') {
        dir++;
        dir_len -= 2u;
    }
    while (dir_len > 0u && (dir[dir_len - 1u] == L'\\' || dir[dir_len - 1u] == L'/')) {
        dir_len--;
    }
    if (dir_len == 0u) return false;
    size_t name_len = wcslen(name);
    if (dir_len + 1u + name_len + 1u > cap) return false;
    wmemcpy(out, dir, dir_len);
    out[dir_len] = L'\\';
    wmemcpy(out + dir_len + 1u, name, name_len);
    out[dir_len + 1u + name_len] = 0;
    return true;
}

typedef enum SbwLnkIconAction {
    SBW_LNK_ICON_SKIP_UNSAFE  = 0, // non-local/UNC/ADS/remote: skip extraction and shell
    SBW_LNK_ICON_USE_EXPLICIT = 1, // safe local GetIconLocation: extract before shell
    SBW_LNK_ICON_USE_SHELL    = 2, // no explicit icon: defer to IShellItemImageFactory
    SBW_LNK_ICON_USE_TARGET   = 3, // post-shell fallback: extract from safe local target
} SbwLnkIconAction;

// Decides how to resolve a .lnk shortcut's icon before (explicit_only=true) or
// after (explicit_only=false) IShellItemImageFactory. Explicit local icon
// locations win before the shell so custom profile .ico files are not masked by
// a generic shell document icon, while shortcuts without an explicit icon
// location (such as packaged/Store or advertised shortcuts) still go to the
// shell first. Any non-local .lnk, icon location, or fallback target is blocked
// to avoid SMB/NTLM requests.
static inline SbwLnkIconAction sbw_lnk_icon_action(
    bool lnk_is_local,
    bool has_icon_loc,
    bool icon_loc_is_local,
    bool has_target,
    bool target_is_local,
    bool explicit_only
) {
    if (!lnk_is_local) return SBW_LNK_ICON_SKIP_UNSAFE;
    if (has_icon_loc && !icon_loc_is_local) return SBW_LNK_ICON_SKIP_UNSAFE;
    if (explicit_only) {
        if (has_icon_loc) return SBW_LNK_ICON_USE_EXPLICIT;
        if (has_target && !target_is_local) return SBW_LNK_ICON_SKIP_UNSAFE;
        return SBW_LNK_ICON_USE_SHELL;
    }
    if (has_target && !target_is_local) return SBW_LNK_ICON_SKIP_UNSAFE;
    if (has_target) return SBW_LNK_ICON_USE_TARGET;
    return SBW_LNK_ICON_USE_SHELL;
}

// ----------------------------------------------------------------------------
// Store / UWP (shell:AppsFolder) appearance-dependent icon cache policy
// ----------------------------------------------------------------------------

// True when a UTF-8 icon spec resolves to a shell:AppsFolder\ entry (either an
// explicit "shell:AppsFolder\..." / "shell:AppsFolder/..." prefix, or a bare
// AUMID "Publisher!App" with no path separators or colon). Matches sbw_spec_wide.
static inline bool sbw_spec_is_store_app_utf8(const uint8_t *s, size_t len) {
    if (!s || len == 0u) return false;
    static const char k_prefix[] = "shell:appsfolder";
    const size_t plen = sizeof(k_prefix) - 1u;
    if (len > plen && (s[plen] == '\\' || s[plen] == '/')) {
        bool match = true;
        for (size_t i = 0u; i < plen; i++) {
            uint8_t c = s[i];
            if (c >= 'A' && c <= 'Z') c = (uint8_t)(c - 'A' + 'a');
            if (c != (uint8_t)k_prefix[i]) { match = false; break; }
        }
        if (match) return true;
    }
    bool has_bang = false;
    for (size_t i = 0u; i < len; i++) {
        uint8_t c = s[i];
        if (c == '\\' || c == '/' || c == ':' || c == 0u) return false;
        if (c == '!') has_bang = true;
    }
    return has_bang;
}

// Mixes the effective Light-theme bit into an atlas or disk cache key for Store
// app icons so white-on-transparent glyphs never reuse a dark-theme entry on a
// light panel (or vice versa). Non-Store specs keep their key unchanged.
static inline uint64_t sbw_icon_key_with_theme(uint64_t key, bool is_store_app, bool light_theme) {
    if (!is_store_app || !light_theme) return key;
    return key ^ 0x9E3779B97F4A7C15uLL;
}
