// Bounded in-memory cache of completed subtree totals and deduplicated
// hard-linked inodes, keyed by real (dev, ino), for splicing into ancestor
// scans (such as Home into the Data volume) without re-walking.
#pragma once
#import <Foundation/Foundation.h>
#include "storage_directory.h"
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const CFAbsoluteTime STORAGE_SPLICE_TTL_S = 900.0;
enum { STORAGE_SPLICE_CAP = 4, STORAGE_SPLICE_MAX_INODES = 4u * 1024u * 1024u };

typedef struct {
    dev_t device;
    uint64_t inode;
    uint64_t total, count, skipped, denied, unreadable, deep;
    CFAbsoluteTime at;
} StorageSplice;

typedef struct {
    StorageSplice meta;
    char *local_path;
    uint64_t *inodes;
    size_t inode_count;
    bool has_zero, used;
} StorageCacheSlot;

static pthread_mutex_t storage_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static StorageCacheSlot storage_cache_slots[STORAGE_SPLICE_CAP];

static NSString *storage_local_path_ns(NSString *path) {
    static NSString *const data = @"/System/Volumes/Data";
    NSString *s = path;
    while (s.length > 1 && [s hasSuffix:@"/"]) s = [s substringToIndex:s.length - 1];
    if ([s hasPrefix:@"/System/Volumes/Data/"]) s = [s substringFromIndex:data.length];
    return s;
}

static bool storage_cache_eligible(NSString *root) {
    NSString *local = storage_local_path_ns(root);
    return local.length > 0 && ![local isEqualToString:@"/"] && ![local isEqualToString:@"/System/Volumes/Data"];
}

static bool storage_cache_fresh(CFAbsoluteTime at, CFAbsoluteTime now) {
    return now >= at && (now - at) < STORAGE_SPLICE_TTL_S;
}

static void storage_cache_slot_clear(StorageCacheSlot *slot) {
    free(slot->local_path);
    free(slot->inodes);
    *slot = (StorageCacheSlot){0};
}

static void storage_cache_purge_locked(CFAbsoluteTime now) {
    for (size_t i = 0; i < STORAGE_SPLICE_CAP; i++) {
        if (storage_cache_slots[i].used && !storage_cache_fresh(storage_cache_slots[i].meta.at, now))
            storage_cache_slot_clear(&storage_cache_slots[i]);
    }
}

static void storage_cache_invalidate_path(NSString *path) {
    if (!path.length) return;
    NSString *target = storage_local_path_ns(path);
    const char *t = target.UTF8String;
    if (!t || !*t) return;
    bool all = !strcmp(t, "/System/Volumes/Data") || !strcmp(t, "/");
    size_t tlen = strlen(t);
    pthread_mutex_lock(&storage_cache_mu);
    for (size_t i = 0; i < STORAGE_SPLICE_CAP; i++) {
        StorageCacheSlot *sl = &storage_cache_slots[i];
        if (!sl->used) continue;
        const char *c = sl->local_path;
        size_t clen = strlen(c);
        bool same = !strcmp(c, t);
        bool desc = clen > tlen && !strncmp(c, t, tlen) && c[tlen] == '/';
        bool anc = tlen > clen && !strncmp(t, c, clen) && t[clen] == '/';
        if (all || same || desc || anc) storage_cache_slot_clear(sl);
    }
    pthread_mutex_unlock(&storage_cache_mu);
}

static bool storage_path_is_trash(const char *p) {
    for (const char *s = p; s && *s; ) {
        while (*s == '/') s++;
        const char *e = strchr(s, '/');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        if ((n == 6 && !memcmp(s, ".Trash", 6)) || (n == 8 && !memcmp(s, ".Trashes", 8)))
            return true;
        if (!e) break;
        s = e + 1;
    }
    return false;
}

static void storage_cache_invalidate_trash(NSArray<NSString *> *records, NSString *mask) {
    bool moved = false;
    for (NSUInteger i = 0; i < mask.length && i < records.count; i++) {
        if ([mask characterAtIndex:i] != '1') continue;
        moved = true;
        NSArray<NSString *> *f = [records[i] componentsSeparatedByString:@"\t"];
        if (f.count == 4) storage_cache_invalidate_path(f[3]);
    }
    if (!moved) return;
    // Also drop cached Trash folders (and their ancestors) so a subsequent
    // ancestor scan does not splice a pre-move Trash total and lose the bytes.
    NSString *home = NSHomeDirectory();
    if (home.length) storage_cache_invalidate_path([home stringByAppendingPathComponent:@".Trash"]);
    NSMutableArray<NSString *> *trash_paths = [NSMutableArray array];
    pthread_mutex_lock(&storage_cache_mu);
    for (size_t i = 0; i < STORAGE_SPLICE_CAP; i++) {
        StorageCacheSlot *sl = &storage_cache_slots[i];
        if (sl->used && storage_path_is_trash(sl->local_path)) {
            NSString *p = [NSString stringWithUTF8String:sl->local_path];
            if (p) [trash_paths addObject:p];
            else storage_cache_slot_clear(sl);
        }
    }
    pthread_mutex_unlock(&storage_cache_mu);
    for (NSString *p in trash_paths) storage_cache_invalidate_path(p);
}

// Takes ownership of `inodes` (always freed on rejection or eviction).
// `still_current` is checked under storage_cache_mu so a superseded scan cannot
// repopulate an entry after trash or Rescan invalidates it.
static void storage_cache_put(NSString *root, StorageSplice meta, uint64_t *inodes,
                              size_t inode_count, bool has_zero, CFAbsoluteTime now,
                              bool (^still_current)(void)) {
    NSString *local = storage_local_path_ns(root);
    const char *lp = local.UTF8String;
    if (!lp || !strcmp(lp, "/") || !strcmp(lp, "/System/Volumes/Data") ||
        inode_count > STORAGE_SPLICE_MAX_INODES || !storage_cache_fresh(meta.at, now)) {
        free(inodes);
        return;
    }
    char *copy = strdup(lp);
    if (!copy) { free(inodes); return; }
    const char *home = NSHomeDirectory().UTF8String;
    pthread_mutex_lock(&storage_cache_mu);
    if (still_current && !still_current()) {
        pthread_mutex_unlock(&storage_cache_mu);
        free(copy);
        free(inodes);
        return;
    }
    storage_cache_purge_locked(now);
    size_t pick = STORAGE_SPLICE_CAP;
    for (size_t i = 0; i < STORAGE_SPLICE_CAP; i++) {
        StorageCacheSlot *sl = &storage_cache_slots[i];
        if (!sl->used) { if (pick == STORAGE_SPLICE_CAP) pick = i; continue; }
        if (!strcmp(sl->local_path, copy) ||
            (sl->meta.device == meta.device && sl->meta.inode == meta.inode)) {
            storage_cache_slot_clear(sl);
            if (pick == STORAGE_SPLICE_CAP) pick = i;
        }
    }
    if (pick == STORAGE_SPLICE_CAP) {
        // Evict the oldest non-Home entry first so subfolder drills keep Home warm.
        for (size_t i = 0; i < STORAGE_SPLICE_CAP; i++) {
            bool is_home = home && !strcmp(storage_cache_slots[i].local_path, home);
            bool pick_home = pick < STORAGE_SPLICE_CAP && home && !strcmp(storage_cache_slots[pick].local_path, home);
            if (pick == STORAGE_SPLICE_CAP || (pick_home && !is_home) ||
                (pick_home == is_home && storage_cache_slots[i].meta.at < storage_cache_slots[pick].meta.at))
                pick = i;
        }
        storage_cache_slot_clear(&storage_cache_slots[pick]);
    }
    storage_cache_slots[pick] = (StorageCacheSlot){
        .meta = meta, .local_path = copy, .inodes = inodes,
        .inode_count = inode_count, .has_zero = has_zero, .used = true,
    };
    pthread_mutex_unlock(&storage_cache_mu);
}

static unsigned storage_rel_components(const char *rel) {
    if (!rel || !*rel || rel[0] == '/') return 0;
    unsigned n = 1;
    for (const char *p = rel; *p; p++) {
        if (*p == '/') {
            if (!p[1] || p[1] == '/') return 0;
            n++;
        }
    }
    return n;
}

static bool storage_dir_is_mounted(int fd) {
    struct attrlist req = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS,
        .dirattr = ATTR_DIR_MOUNTSTATUS,
    };
    uint8_t buf[sizeof(uint32_t) + sizeof(attribute_set_t) + sizeof(uint32_t)];
    // Fail closed when mount status cannot be confirmed; normal traversal will decide.
    if (fgetattrlist(fd, &req, buf, sizeof(buf), FSOPT_RETURN_REALDEV) != 0) return true;
    uint32_t len = 0, mounted = 0;
    attribute_set_t ret;
    memcpy(&len, buf, sizeof(len));
    if (len < sizeof(buf)) return true;
    memcpy(&ret, buf + sizeof(len), sizeof(ret));
    if (!(ret.dirattr & ATTR_DIR_MOUNTSTATUS)) return true;
    memcpy(&mounted, buf + sizeof(len) + sizeof(ret), sizeof(mounted));
    return mounted != 0;
}

// Verify every component of `rel` from `root_fd` is a reachable, non-symlink,
// non-dataless, non-firmlink, non-mount directory on `root_dev`, and that the
// target's real (dev, ino) matches the cached subtree. Requires depth >= 2 so
// depth-1 rows never lose their outer-ring children.
static bool storage_cache_verify_rel(int root_fd, dev_t root_dev, const char *rel,
                                     dev_t want_dev, uint64_t want_ino) {
    if (want_dev != root_dev) return false;
    unsigned comps = storage_rel_components(rel);
    if (comps < 2 || comps > 256) return false;
    const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int cur = root_fd;
    struct stat st = {0};
    char comp[NAME_MAX + 1];
    for (const char *p = rel; *p; ) {
        const char *slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        if (!clen || clen >= sizeof(comp) || (clen == 1 && p[0] == '.') ||
            (clen == 2 && p[0] == '.' && p[1] == '.')) {
            if (cur != root_fd) close(cur);
            return false;
        }
        memcpy(comp, p, clen);
        comp[clen] = '\0';
        // Check SF_DATALESS before openat so we never touch a cloud-only folder.
        if (fstatat(cur, comp, &st, AT_SYMLINK_NOFOLLOW | AT_REALDEV) != 0 ||
            !S_ISDIR(st.st_mode) || st.st_dev != root_dev ||
            storage_flags_dataless(st.st_flags) || (st.st_flags & SF_FIRMLINK)) {
            if (cur != root_fd) close(cur);
            return false;
        }
        int next = openat(cur, comp, flags);
        if (cur != root_fd) close(cur);
        if (next < 0) return false;
        if (fstat(next, &st) != 0 || storage_flags_dataless(st.st_flags) ||
            (st.st_flags & SF_FIRMLINK) || storage_dir_is_mounted(next)) {
            close(next);
            return false;
        }
        storage_resolve_real_id(next, &st);
        if (st.st_dev != root_dev) { close(next); return false; }
        cur = next;
        p = slash ? slash + 1 : p + clen;
    }
    if (cur != root_fd) close(cur);
    return st.st_dev == want_dev && (uint64_t)st.st_ino == want_ino;
}

// Return the shallowest fresh cached descendant (depth >= 2) on `root_dev`
// after verifying it on disk. Caller owns `*inodes_out` when true is returned.
static bool storage_cache_lookup(NSString *root, int root_fd, dev_t root_dev, CFAbsoluteTime now,
                                 StorageSplice *out, uint64_t **inodes_out, size_t *count_out, bool *zero_out) {
    NSString *r = storage_local_path_ns(root);
    if ([r isEqualToString:@"/System/Volumes/Data"]) r = @"/";
    const char *rp = r.UTF8String;
    if (!rp || !*rp) return false;
    bool is_root = !strcmp(rp, "/");
    size_t rlen = strlen(rp);

    StorageSplice best = {0};
    char *best_rel = NULL;
    uint64_t *best_inodes = NULL;
    size_t best_count = 0;
    bool best_zero = false;
    unsigned best_depth = UINT_MAX;

    pthread_mutex_lock(&storage_cache_mu);
    storage_cache_purge_locked(now);
    const StorageCacheSlot *chosen = NULL;
    const char *chosen_rel = NULL;
    for (size_t i = 0; i < STORAGE_SPLICE_CAP; i++) {
        const StorageCacheSlot *sl = &storage_cache_slots[i];
        if (!sl->used || sl->meta.device != root_dev) continue;
        const char *c = sl->local_path;
        const char *rel = NULL;
        if (is_root) { if (c[0] == '/' && c[1]) rel = c + 1; }
        else if (!strncmp(c, rp, rlen) && c[rlen] == '/' && c[rlen + 1]) rel = c + rlen + 1;
        unsigned depth = storage_rel_components(rel);
        if (depth >= 2 && (depth < best_depth || (depth == best_depth && (!chosen || sl->meta.total > chosen->meta.total)))) {
            best_depth = depth;
            chosen = sl;
            chosen_rel = rel;
        }
    }
    if (chosen) {
        best = chosen->meta;
        best_rel = strdup(chosen_rel);
        best_count = chosen->inode_count;
        best_zero = chosen->has_zero;
        if (best_rel && best_count) {
            best_inodes = malloc(best_count * sizeof(uint64_t));
            if (best_inodes) memcpy(best_inodes, chosen->inodes, best_count * sizeof(uint64_t));
            else { free(best_rel); best_rel = NULL; }
        }
    }
    pthread_mutex_unlock(&storage_cache_mu);

    if (!best_rel) return false;
    bool ok = storage_cache_verify_rel(root_fd, root_dev, best_rel, best.device, best.inode);
    free(best_rel);
    if (!ok) { free(best_inodes); return false; }
    *out = best;
    *inodes_out = best_inodes;
    *count_out = best_count;
    *zero_out = best_zero;
    return true;
}
