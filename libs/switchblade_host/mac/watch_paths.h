// Path-list, root-matching, and on-disk spelling helpers for watch_mac.m.
#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include "switchblade_mac_util.h"

typedef struct {
    char   **items;
    uint32_t len;
    uint32_t cap;
} WatchPaths;

static void watch_paths_free(WatchPaths *l) {
    for (uint32_t i = 0; i < l->len; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->len = 0;
    l->cap = 0;
}

static bool watch_paths_add(WatchPaths *l, const char *path, uint32_t len) {
    if (len == 0 || len >= PATH_MAX) return false;
    if (l->len == l->cap) {
        uint32_t cap = l->cap ? l->cap * 2u : 16u;
        char **items = realloc(l->items, (size_t)cap * sizeof(char *));
        if (!items) return false;
        l->items = items;
        l->cap = cap;
    }
    char *copy = malloc((size_t)len + 1u);
    if (!copy) return false;
    memcpy(copy, path, len);
    copy[len] = '\0';
    l->items[l->len++] = copy;
    return true;
}

static inline size_t watch_trimmed_len(const char *p) {
    size_t n = strlen(p);
    while (n > 1u && p[n - 1u] == '/') n--;
    return n;
}

// Copies a path, preferring its canonical form: FSEvents reports resolved paths, so a root passed
// through a symlink (such as /tmp, /var, or ~/Dropbox) or in another letter case would otherwise
// fail the prefix check on every event.
static bool watch_copy_path(char *dst, const uint8_t *src, uint64_t len) {
    char tmp[PATH_MAX];
    if (!dst || !g2_copy_nul_bytes(tmp, sizeof(tmp), src, len)) return false;
    char resolved[PATH_MAX];
    if (realpath(tmp, resolved)) {
        size_t rlen = strlen(resolved);
        if (rlen > 0 && rlen < PATH_MAX) {
            memcpy(dst, resolved, rlen + 1u);
            return true;
        }
    }
    memcpy(dst, tmp, (size_t)len + 1u);
    return true;
}

// Adds a watched root, recording both its resolved path (for FSEvents matching) and the caller's
// trimmed spelling (so emitted delta rows keep matching the paths indexed by Blood).
static void watch_add_root(WatchPaths *roots, WatchPaths *raw_roots, const uint8_t *src, uint64_t len) {
    char raw[PATH_MAX];
    char resolved[PATH_MAX];
    if (!g2_copy_nul_bytes(raw, sizeof(raw), src, len)) return;
    size_t raw_len = watch_trimmed_len(raw);
    if (raw_len == 0) return;
    for (size_t i = 0; i < raw_len; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c == '\t' || c == '\r' || c == '\n') return;
    }
    raw[raw_len] = '\0';
    if (!watch_copy_path(resolved, (const uint8_t *)raw, (uint64_t)raw_len)) return;
    size_t res_len = watch_trimmed_len(resolved);
    if (res_len == 0) return;
    resolved[res_len] = '\0';
    for (uint32_t i = 0; i < roots->len; i++) {
        if (strcmp(roots->items[i], resolved) == 0) return;
    }
    if (!watch_paths_add(roots, resolved, (uint32_t)res_len)) return;
    if (!watch_paths_add(raw_roots, raw, (uint32_t)raw_len)) {
        roots->len--;
        free(roots->items[roots->len]);
    }
}

// Returns the index of the longest root in `roots` that equals or contains `p`, or -1.
static int32_t watch_match_root(const WatchPaths *roots, const char *p, size_t *out_rlen) {
    int32_t best_ix = -1;
    size_t best = 0;
    for (uint32_t i = 0; i < roots->len; i++) {
        const char *r = roots->items[i];
        size_t rlen = watch_trimmed_len(r);
        if (rlen <= best) continue;
        if ((rlen == 1u && r[0] == '/' && p[0] == '/') ||
            (strncmp(p, r, rlen) == 0 && (p[rlen] == '\0' || p[rlen] == '/'))) {
            best = rlen;
            best_ix = (int32_t)i;
        }
    }
    if (out_rlen) *out_rlen = best;
    return best_ix;
}

// True when `p` is "/", equals a watched root, or is an ancestor directory of a watched root.
// Used for FSEvents MustScanSubDirs and EventIdsWrapped notices that cover a whole root.
static bool watch_path_covers_root(const WatchPaths *roots, const char *p) {
    size_t plen = watch_trimmed_len(p);
    if (plen == 0 || roots->len == 0) return false;
    if (plen == 1u && p[0] == '/') return true;
    for (uint32_t i = 0; i < roots->len; i++) {
        const char *r = roots->items[i];
        size_t rlen = watch_trimmed_len(r);
        if (rlen >= plen && strncmp(r, p, plen) == 0 && (rlen == plen || r[plen] == '/')) {
            return true;
        }
    }
    return false;
}

// Rewrites the resolved root prefix of `p` back to the caller-supplied root spelling when they
// differ (for example a symlinked ancestor or a differently cased included folder).
static const char *watch_remap_to_raw_root(
    const WatchPaths *roots, const WatchPaths *raw_roots, const char *p, char *buf, size_t cap
) {
    size_t rlen = 0;
    int32_t ix = watch_match_root(roots, p, &rlen);
    if (ix < 0 || (uint32_t)ix >= raw_roots->len) return p;
    const char *r = roots->items[ix];
    const char *raw = raw_roots->items[ix];
    if (strcmp(r, raw) == 0) return p;
    const char *tail = p + rlen;
    while (*tail == '/') tail++;
    if (*tail == '\0') return raw;
    size_t raw_len = strlen(raw);
    size_t tail_len = strlen(tail);
    bool need_sep = !(raw_len == 1u && raw[0] == '/');
    size_t total = raw_len + (need_sep ? 1u : 0u) + tail_len;
    if (total >= cap) return p;
    memcpy(buf, raw, raw_len);
    size_t off = raw_len;
    if (need_sep) buf[off++] = '/';
    memcpy(buf + off, tail, tail_len + 1u);
    return buf;
}

typedef struct {
    uint32_t        len;
    attrreference_t ref;
    char            buf[PATH_MAX];
} WatchFullPathAttr;

// True when `p` matches the exact byte spelling stored on disk. On case-insensitive APFS/HFS+,
// lstat succeeds for the old name after a case-only rename; ATTR_CMN_FULLPATH exposes the new one
// without opening a file descriptor or following symlinks.
static bool watch_path_matches_disk(const char *p) {
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_FULLPATH;
    WatchFullPathAttr out;
    if (getattrlist(p, &al, &out, sizeof(out), FSOPT_NOFOLLOW) == 0 &&
        out.ref.attr_dataoffset >= (int32_t)sizeof(out.ref) &&
        out.ref.attr_length > 0) {
        size_t off = (size_t)out.ref.attr_dataoffset;
        size_t avail = sizeof(out) - offsetof(WatchFullPathAttr, ref);
        if (off < avail && out.ref.attr_length <= avail - off) {
            const char *actual = (const char *)&out.ref + off;
            return actual[out.ref.attr_length - 1u] == '\0' && strcmp(actual, p) == 0;
        }
    }
    char resolved[PATH_MAX];
    if (realpath(p, resolved)) return strcmp(resolved, p) == 0;
    return true;
}
