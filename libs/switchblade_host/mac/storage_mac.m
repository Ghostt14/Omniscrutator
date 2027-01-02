// One cancellable, physical walk per selected folder. Only the largest two levels
// cross into the launcher. Names are never shell commands or persisted scan logs.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Foundation/Foundation.h>
#include "storage_directory.h"
#include "storage_links.h"
#include "storage_cache.h"
#include "storage_cleanup.h"
#include <limits.h>
#include <math.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mount.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

static char storage_buf[512 * 1024];
static G2TsvSlot storage_slot = G2_TSV_SLOT_INIT(storage_buf, true);
static _Atomic uint64_t storage_seq = 0;

// Update storage_seq under storage_slot.mu so relaxed readers never observe
// out-of-order generations relative to g2_tsv_slot_store.
static uint64_t storage_next_seq(void) {
    pthread_mutex_lock(&storage_slot.mu);
    uint64_t seq = ++storage_slot.seq;
    atomic_store_explicit(&storage_seq, seq, memory_order_release);
    pthread_mutex_unlock(&storage_slot.mu);
    return seq;
}

static inline bool storage_current(uint64_t seq) {
    return atomic_load_explicit(&storage_seq, memory_order_relaxed) == seq;
}

static void storage_publish(uint64_t host, uint64_t seq, NSString *text) {
    if (g2_tsv_slot_store(&storage_slot, seq, text))
        switchblade_desktop_notify_host(host, SWITCHBLADE_MENU_STORAGE_READY);
}

static void storage_append_field(NSMutableString *out, NSString *name) {
    NSUInteger len = name.length;
    if (!len) return;
    CFStringInlineBuffer ib;
    CFStringInitInlineBuffer((__bridge CFStringRef)name, &ib, CFRangeMake(0, (CFIndex)len));
    NSUInteger start = 0;
    for (NSUInteger i = 0; i < len; i++) {
        UniChar c = CFStringGetCharacterFromInlineBuffer(&ib, (CFIndex)i);
        NSString *esc = c == '\\' ? @"\\\\" : c == '\t' ? @"\\t" : c == '\r' ? @"\\r" : c == '\n' ? @"\\n" : nil;
        if (!esc) continue;
        // Slice the original NSString so Foundation never strips a leading U+FEFF BOM.
        if (i > start) [out appendString:[name substringWithRange:NSMakeRange(start, i - start)]];
        [out appendString:esc];
        start = i + 1;
    }
    if (start == 0) [out appendString:name];
    else if (start < len) [out appendString:[name substringFromIndex:start]];
}

@interface SBStorageEntry : NSObject
@property(nonatomic, copy) NSString *name;
@property(nonatomic) uint64_t bytes, inode;
@property(nonatomic) BOOL folder;
@property(nonatomic) NSUInteger rank;
@property(nonatomic, strong) NSMutableArray<SBStorageEntry *> *children;
@end
@implementation SBStorageEntry
@end

static SBStorageEntry *storage_entry_new(const char *name, BOOL folder, uint64_t bytes, uint64_t inode, bool with_children) {
    SBStorageEntry *item = [SBStorageEntry new];
    item.name = [NSString stringWithUTF8String:name];
    item.folder = folder;
    item.bytes = bytes;
    item.inode = inode;
    item.rank = NSNotFound;
    if (with_children) item.children = [NSMutableArray array];
    return item;
}

typedef struct {
    char *rel;
    size_t rel_len;
    uint64_t bytes, inode;
    unsigned depth;
    int fd;
    void *row, *child; // retained SBStorageEntry
} StorageJob;

static void storage_job_release(StorageJob *j) {
    free(j->rel);
    if (j->row) CFRelease(j->row);
    if (j->child) CFRelease(j->child);
    if (j->fd >= 0) close(j->fd);
}

@interface SBStorageScan : NSObject {
@public
    uint64_t host, seq, available, total, count, skipped, denied, unreadable, deep, entries;
    dev_t device;
    int root_fd;
    NSString *directory;
    _Atomic bool failed, splice_used;
    bool publishing, stopped, q_init, has_splice;
    StorageSplice splice;
    CFAbsoluteTime nextUpdate;
    os_unfair_lock merge_lock;
    NSMutableArray<SBStorageEntry *> *rows;
    StorageInodeSet *links;
    dispatch_group_t jobs;
    dispatch_queue_t worker_queue;
    pthread_mutex_t q_mu;
    pthread_cond_t q_cv;
    StorageJob *q_items;
    size_t q_len, q_cap;
    unsigned active, spawned, max_workers;
}
@end
@implementation SBStorageScan
- (void)dealloc {
    storage_links_destroy(links);
    for (size_t i = 0; i < q_len; i++) storage_job_release(&q_items[i]);
    free(q_items);
    if (q_init) { pthread_cond_destroy(&q_cv); pthread_mutex_destroy(&q_mu); }
}
@end

static inline bool storage_precedes(SBStorageEntry *a, SBStorageEntry *b) {
    return a.bytes != b.bytes ? a.bytes > b.bytes : [a.name compare:b.name] != NSOrderedDescending;
}

// Reposition a growing folder in the bounded leaderboard. A folder that falls
// out is still owned by its running tasks and can re-enter as it grows.
static void storage_rank(NSMutableArray<SBStorageEntry *> *rows, NSUInteger limit, SBStorageEntry *item) {
    if (!item.name.length) return;
    NSUInteger cur = item.rank, count = rows.count;
    if (cur != NSNotFound && (cur == 0 || storage_precedes(rows[cur - 1], item))) return;
    if (cur == NSNotFound && count == limit && item.bytes < rows[count - 1].bytes) return;
    NSUInteger lo = 0, hi = cur != NSNotFound ? cur : count;
    while (lo < hi) {
        NSUInteger mid = (lo + hi) / 2;
        if (storage_precedes(rows[mid], item)) lo = mid + 1;
        else hi = mid;
    }
    if (cur != NSNotFound) {
        [rows removeObjectAtIndex:cur];
        [rows insertObject:item atIndex:lo];
        for (NSUInteger i = lo; i <= cur; i++) rows[i].rank = i;
        return;
    }
    if (lo == limit) return;
    [rows insertObject:item atIndex:lo];
    if (rows.count > limit) { rows[limit].rank = NSNotFound; [rows removeLastObject]; }
    for (NSUInteger i = lo; i < rows.count; i++) rows[i].rank = i;
}

typedef struct { uint64_t bytes, inode; void *name; uint16_t parent; bool folder; } StorageSnapItem;
typedef struct {
    uint64_t host, seq, available, total, count, skipped, denied, unreadable, deep, entries;
    int64_t scanned_at_s;
    dev_t device;
    StorageSnapItem *items;
    size_t rows, children;
} StorageSnap;

static bool storage_snap_capture(SBStorageScan *s, bool scanning, StorageSnap *out) {
    *out = (StorageSnap){
        .host = s->host, .seq = s->seq, .available = s->available, .total = s->total,
        .count = s->count, .skipped = s->skipped, .denied = s->denied,
        .unreadable = s->unreadable, .deep = s->deep, .entries = s->entries, .device = s->device,
    };
    size_t rlim = scanning ? MIN(s->rows.count, 32u) : s->rows.count;
    size_t clim = MIN(rlim, 48u), ctotal = 0;
    for (size_t i = 0; i < clim; i++) ctotal += s->rows[i].children.count;
    if (rlim + ctotal) {
        out->items = malloc((rlim + ctotal) * sizeof(StorageSnapItem));
        if (!out->items) return false;
    }
    for (size_t i = 0; i < rlim; i++) {
        SBStorageEntry *e = s->rows[i];
        out->items[i] = (StorageSnapItem){ e.bytes, e.inode, (__bridge_retained void *)e.name, 0, e.folder };
    }
    size_t idx = rlim;
    for (size_t i = 0; i < clim; i++) {
        for (SBStorageEntry *c in s->rows[i].children)
            out->items[idx++] = (StorageSnapItem){ c.bytes, 0, (__bridge_retained void *)c.name, (uint16_t)i, c.folder };
    }
    out->rows = rlim;
    out->children = ctotal;
    return true;
}

// Only a screenful crosses the UI boundary during a walk. Always send the
// complete ranked list on completion, before releasing the native scan state.
static void storage_snap_emit(StorageSnap *snap, NSString *directory, NSString *status, NSString *measuring) {
    @autoreleasepool {
        bool scanning = measuring != nil;
        NSMutableString *result = [NSMutableString stringWithCapacity:scanning ? 4096 : 16384];
        [result appendFormat:@"%llu\t%@\t%llu\t%llu\t%llu\t%llu\t",
            snap->seq, status, snap->total, snap->count, snap->skipped, snap->available];
        if (scanning) storage_append_field(result, measuring);
        else [result appendFormat:@"%llu", snap->entries];
        if (snap->skipped || snap->scanned_at_s > 0)
            [result appendFormat:@"\t%llu:%llu:%llu", snap->denied, snap->unreadable, snap->deep];
        if (snap->scanned_at_s > 0)
            [result appendFormat:@"\t%lld", (long long)snap->scanned_at_s];
        [result appendString:@"\n"];
        NSString *home = scanning ? nil : NSHomeDirectory();
        for (size_t i = 0; i < snap->rows + snap->children; i++) {
            StorageSnapItem *it = &snap->items[i];
            NSString *name = (__bridge_transfer NSString *)it->name;
            if (i < snap->rows) [result appendFormat:@"row\t%llu\t%d\t", it->bytes, it->folder ? 1 : 0];
            else [result appendFormat:@"%u\t%llu\t%d\t", (unsigned)it->parent, it->bytes, it->folder ? 1 : 0];
            storage_append_field(result, name);
            if (i < snap->rows && !scanning && it->inode &&
                storage_cleanup_path([directory stringByAppendingPathComponent:name], home))
                [result appendFormat:@"\t%d\t%llu", snap->device, it->inode];
            [result appendString:@"\n"];
        }
        free(snap->items);
        storage_publish(snap->host, snap->seq, result);
    }
}

typedef struct { uint64_t bytes, count, skipped, denied, unreadable, deep; } StorageDelta;
enum { STORAGE_SKIP_DENIED, STORAGE_SKIP_UNREADABLE, STORAGE_SKIP_DEEP };

static void storage_skip(StorageDelta *delta, int reason) {
    delta->skipped++;
    if (reason == STORAGE_SKIP_DENIED) delta->denied++;
    else if (reason == STORAGE_SKIP_UNREADABLE) delta->unreadable++;
    else delta->deep++;
}

static int storage_skip_reason(int err) {
    return (err == EACCES || err == EPERM) ? STORAGE_SKIP_DENIED : STORAGE_SKIP_UNREADABLE;
}

// Merge a worker's batched counts and format/publish snapshots outside merge_lock.
static bool storage_merge(SBStorageScan *s, SBStorageEntry *row, SBStorageEntry *child,
                          StorageDelta delta, uint64_t new_rows, bool rank_row,
                          NSArray<SBStorageEntry *> *top, NSUInteger top_limit, bool force_top) {
    StorageSnap snap = {0};
    NSString *measuring = nil;
    bool emit = false;
    os_unfair_lock_lock(&s->merge_lock);
    s->count += delta.count;
    s->total += delta.bytes;
    s->skipped += delta.skipped;
    s->denied += delta.denied;
    s->unreadable += delta.unreadable;
    s->deep += delta.deep;
    s->entries += new_rows;
    if (row) {
        row.bytes += delta.bytes;
        if (rank_row || delta.bytes) storage_rank(s->rows, 512, row);
        if (child && delta.bytes) {
            child.bytes += delta.bytes;
            storage_rank(row.children, 12, child);
        }
    }
    CFAbsoluteTime now = 0;
    bool due = false, drained = false;
    if (!s->publishing && s->total && (s->rows.count || top.count)) {
        now = CFAbsoluteTimeGetCurrent();
        due = now >= s->nextUpdate;
    }
    if (top.count && (force_top || due)) {
        NSMutableArray<SBStorageEntry *> *dst = row ? row.children : s->rows;
        for (SBStorageEntry *e in top) { e.rank = NSNotFound; storage_rank(dst, top_limit, e); }
        drained = true;
    }
    if (due && s->rows.count && storage_snap_capture(s, true, &snap)) {
        s->nextUpdate = now + 0.20;
        s->publishing = true;
        measuring = row.name ?: @"";
        emit = true;
    }
    os_unfair_lock_unlock(&s->merge_lock);
    if (emit) {
        storage_snap_emit(&snap, s->directory, @"scan", measuring);
        os_unfair_lock_lock(&s->merge_lock);
        s->publishing = false;
        os_unfair_lock_unlock(&s->merge_lock);
    }
    return drained;
}

// Reject non-folder entries that cannot beat the local top-K before allocating.
static void storage_top_add(NSMutableArray<SBStorageEntry *> *top, NSUInteger limit, const StorageLeaf *leaf) {
    if (top.count == limit) {
        SBStorageEntry *last = top[limit - 1];
        if (leaf->bytes < last.bytes) return;
        if (leaf->bytes == last.bytes) {
            char buf[NAME_MAX + 1];
            bool ascii = true;
            for (const unsigned char *p = (const unsigned char *)leaf->name; *p; p++)
                if (*p >= 0x80) { ascii = false; break; }
            if (ascii && CFStringGetCString((__bridge CFStringRef)last.name, buf, sizeof(buf), kCFStringEncodingASCII) &&
                strcmp(buf, leaf->name) <= 0) return;
        }
    }
    storage_rank(top, limit, storage_entry_new(leaf->name, NO, leaf->bytes, leaf->regular ? leaf->inode : 0, false));
}

static const int storage_open_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
// macOS rejects O_NOFOLLOW | O_NOFOLLOW_ANY with EINVAL; O_NOFOLLOW_ANY covers all components.
static const int storage_open_rel_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC;

// Open a root-relative path without following symlinks in any component,
// chunking at PATH_MAX so deep trees hold at most 2 descriptors per worker.
static int storage_open_rel(int root_fd, const char *rel, size_t len) {
    if (len < PATH_MAX)
        return openat(root_fd, rel, memchr(rel, '/', len) ? storage_open_rel_flags : storage_open_flags);
    int cur = root_fd;
    char chunk[PATH_MAX];
    for (size_t pos = 0; pos < len; ) {
        size_t take = len - pos;
        if (take >= sizeof(chunk)) {
            take = sizeof(chunk) - 1;
            while (take > 0 && rel[pos + take] != '/') take--;
            if (!take) { if (cur != root_fd) close(cur); errno = ENAMETOOLONG; return -1; }
        }
        memcpy(chunk, rel + pos, take);
        chunk[take] = '\0';
        int next = openat(cur, chunk, storage_open_rel_flags);
        int err = errno;
        if (cur != root_fd) close(cur);
        if (next < 0) { errno = err; return -1; }
        cur = next;
        pos += take + (pos + take < len && rel[pos + take] == '/');
    }
    return cur;
}

static void storage_worker(SBStorageScan *s);

static size_t storage_queue_push(SBStorageScan *s, StorageJob *jobs, size_t n) {
    if (!n) return 0;
    pthread_mutex_lock(&s->q_mu);
    if (s->stopped || !storage_current(s->seq)) {
        s->stopped = true;
        pthread_cond_broadcast(&s->q_cv);
        pthread_mutex_unlock(&s->q_mu);
        for (size_t i = 0; i < n; i++) storage_job_release(&jobs[i]);
        return 0;
    }
    if (s->q_len + n > s->q_cap) {
        size_t ncap = s->q_cap ? s->q_cap : 64;
        while (ncap < s->q_len + n && ncap <= SIZE_MAX / (2 * sizeof(StorageJob))) ncap *= 2;
        StorageJob *ni = ncap >= s->q_len + n ? realloc(s->q_items, ncap * sizeof(StorageJob)) : NULL;
        if (!ni) {
            pthread_mutex_unlock(&s->q_mu);
            for (size_t i = 0; i < n; i++) storage_job_release(&jobs[i]);
            return n;
        }
        s->q_items = ni;
        s->q_cap = ncap;
    }
    memcpy(s->q_items + s->q_len, jobs, n * sizeof(StorageJob));
    s->q_len += n;
    unsigned idle = s->spawned > s->active ? s->spawned - s->active : 0;
    unsigned room = s->max_workers > s->spawned ? s->max_workers - s->spawned : 0;
    unsigned want = s->q_len > idle ? (unsigned)MIN(s->q_len - idle, (size_t)room) : 0;
    s->spawned += want;
    if (idle > 0) { if (n == 1) pthread_cond_signal(&s->q_cv); else pthread_cond_broadcast(&s->q_cv); }
    pthread_mutex_unlock(&s->q_mu);
    for (unsigned i = 0; i < want; i++)
        dispatch_group_async(s->jobs, s->worker_queue, ^{ storage_worker(s); });
    return 0;
}

static bool storage_queue_pop(SBStorageScan *s, StorageJob *out, bool finished_prev, bool wait) {
    pthread_mutex_lock(&s->q_mu);
    if (finished_prev && wait) s->active--;
    for (;;) {
        if (s->stopped || !storage_current(s->seq)) {
            s->stopped = true;
            pthread_cond_broadcast(&s->q_cv);
            pthread_mutex_unlock(&s->q_mu);
            return false;
        }
        if (s->q_len > 0) {
            *out = s->q_items[--s->q_len];
            if (!finished_prev || wait) s->active++;
            pthread_mutex_unlock(&s->q_mu);
            return true;
        }
        if (!wait) { pthread_mutex_unlock(&s->q_mu); return false; }
        if (s->active == 0) {
            s->stopped = true;
            pthread_cond_broadcast(&s->q_cv);
            pthread_mutex_unlock(&s->q_mu);
            return false;
        }
        pthread_cond_wait(&s->q_cv, &s->q_mu);
    }
}

typedef struct {
    uint8_t *buf;
    StorageDelta batch;
    uint64_t new_rows;
    __strong SBStorageEntry *row, *child;
} StorageWorker;

static void storage_worker_flush_top(SBStorageScan *s, StorageWorker *w,
                                     NSMutableArray<SBStorageEntry *> *top, NSUInteger top_limit, bool force_top) {
    if (!w->batch.count && !w->batch.skipped && !w->batch.bytes && !w->new_rows && !(force_top && top.count)) return;
    if (storage_merge(s, w->row, w->child, w->batch, w->new_rows, false, top, top_limit, force_top))
        [top removeAllObjects];
    w->batch = (StorageDelta){0};
    w->new_rows = 0;
}

static void storage_worker_flush(SBStorageScan *s, StorageWorker *w) {
    storage_worker_flush_top(s, w, nil, 0, false);
}

static void storage_worker_target(SBStorageScan *s, StorageWorker *w, SBStorageEntry *row, SBStorageEntry *child) {
    if (w->row == row && w->child == child) return;
    storage_worker_flush(s, w);
    w->row = row;
    w->child = child;
}

static bool storage_process_job(SBStorageScan *s, StorageWorker *w, StorageJob *job, StorageJob *next_out) {
    SBStorageEntry *row = job->row ? (__bridge_transfer SBStorageEntry *)job->row : nil;
    SBStorageEntry *child = job->child ? (__bridge_transfer SBStorageEntry *)job->child : nil;
    char *rel = job->rel;
    size_t rel_len = job->rel_len;
    unsigned depth = job->depth;
    int fd = job->fd;
    if (!storage_current(s->seq)) {
        if (fd >= 0 && fd != s->root_fd) close(fd);
        free(rel);
        return false;
    }
    if (depth == 0) {
        fd = s->root_fd;
        storage_worker_target(s, w, nil, nil);
    } else {
        if (fd < 0) fd = storage_open_rel(s->root_fd, rel, rel_len);
        if (fd < 0) {
            int reason = storage_skip_reason(errno);
            storage_worker_target(s, w, row, child);
            storage_skip(&w->batch, reason);
            free(rel);
            return false;
        }
        if (depth == 1) {
            row = storage_entry_new(rel, YES, 0, job->inode, true);
            child = nil;
            storage_worker_target(s, w, row, nil);
            (void)storage_merge(s, row, nil, (StorageDelta){ .bytes = job->bytes, .count = 1 }, 1, true, nil, 0, false);
        } else {
            if (depth == 2) {
                const char *slash = strrchr(rel, '/');
                child = storage_entry_new(slash ? slash + 1 : rel, YES, 0, job->inode, false);
            }
            storage_worker_target(s, w, row, child);
            w->batch.bytes += job->bytes;
            w->batch.count++;
        }
    }

    enum { PENDING_CAP = 64 };
    StorageJob pending_buf[PENDING_CAP], *pending = pending_buf;
    __block size_t pending_len = 0;
    __block unsigned seen = 0, last_top_seen = 0;
    NSUInteger top_limit = depth == 0 ? 512 : 12;
    __block NSMutableArray<SBStorageEntry *> *top = nil;

    bool ok = storage_read_directory_buf(fd, w->buf, STORAGE_BULK_BUF_SIZE, ^bool(const StorageLeaf *leaf) {
        int err = leaf ? 0 : errno;
        if ((++seen & 255) == 0 && !storage_current(s->seq)) return false;
        if (!leaf) { storage_skip(&w->batch, storage_skip_reason(err)); return true; }
        if (leaf->device != s->device || leaf->mount) return true;
        if (leaf->folder) {
            if (storage_leaf_skip_dataless(leaf)) { storage_skip(&w->batch, STORAGE_SKIP_UNREADABLE); return true; }
            if (depth >= 256) { storage_skip(&w->batch, STORAGE_SKIP_DEEP); return true; }
            if (s->has_splice && depth >= 1 && leaf->device == s->splice.device &&
                (uint64_t)leaf->inode == s->splice.inode &&
                !atomic_exchange_explicit(&s->splice_used, true, memory_order_relaxed)) {
                StorageDelta d = { leaf->bytes + s->splice.total, 1 + s->splice.count,
                    s->splice.skipped, s->splice.denied, s->splice.unreadable, s->splice.deep };
                SBStorageEntry *sc = depth == 1 ? storage_entry_new(leaf->name, YES, 0, leaf->inode, false) : child;
                (void)storage_merge(s, row, sc, d, 0, false, nil, 0, false);
                return true;
            }
            size_t nlen = strlen(leaf->name), rlen = rel_len ? rel_len + 1 + nlen : nlen;
            char *sub_rel = malloc(rlen + 1);
            if (!sub_rel) { storage_skip(&w->batch, STORAGE_SKIP_UNREADABLE); return true; }
            if (rel_len) { memcpy(sub_rel, rel, rel_len); sub_rel[rel_len] = '/'; memcpy(sub_rel + rel_len + 1, leaf->name, nlen + 1); }
            else memcpy(sub_rel, leaf->name, nlen + 1);
            if (pending_len == PENDING_CAP) {
                size_t dropped = storage_queue_push(s, pending, PENDING_CAP - 1);
                while (dropped--) storage_skip(&w->batch, STORAGE_SKIP_UNREADABLE);
                pending[0] = pending[PENDING_CAP - 1];
                pending_len = 1;
            }
            pending[pending_len++] = (StorageJob){
                sub_rel, rlen, leaf->bytes, leaf->inode, depth + 1, -1,
                row ? (__bridge_retained void *)row : NULL, child ? (__bridge_retained void *)child : NULL,
            };
            return true;
        }
        // Only st_nlink > 1 inodes are recorded; a post-scan link of a single-link file
        // falls under the 900s snapshot-TTL contract (like mv/cp/rm) until expiry or Rescan.
        bool dup = false;
        if (leaf->linked) {
            int lr = storage_links_insert(s->links, (uint64_t)leaf->inode);
            if (lr == STORAGE_LINK_DUP) dup = true;
            else if (lr == STORAGE_LINK_OOM) {
                atomic_store_explicit(&s->failed, true, memory_order_relaxed);
                storage_skip(&w->batch, STORAGE_SKIP_UNREADABLE);
                pthread_mutex_lock(&s->q_mu);
                s->stopped = true;
                pthread_cond_broadcast(&s->q_cv);
                pthread_mutex_unlock(&s->q_mu);
                return false;
            }
        }
        w->batch.count++;
        if (!dup) {
            w->batch.bytes += leaf->bytes;
            if (depth == 0 || (depth == 1 && leaf->bytes > 0)) {
                if (depth == 0) w->new_rows++;
                if (!top) top = [NSMutableArray arrayWithCapacity:MIN(top_limit, 16u)];
                storage_top_add(top, top_limit, leaf);
            }
        }
        if (w->batch.count >= 512) {
            // Drain root top-K only when a snapshot is actually due to avoid re-ranking churn.
            if (depth == 0 && top.count && seen - last_top_seen >= 4096) { last_top_seen = seen; storage_worker_flush_top(s, w, top, top_limit, false); }
            else storage_worker_flush(s, w);
        }
        return true;
    });
    if (!ok) {
        storage_skip(&w->batch, storage_skip_reason(errno));
        if (!depth) atomic_store_explicit(&s->failed, true, memory_order_relaxed);
    }
    if (top.count) storage_worker_flush_top(s, w, top, top_limit, true);

    bool has_next = false;
    if (pending_len > 1) {
        size_t dropped = storage_queue_push(s, pending, pending_len - 1);
        while (dropped--) storage_skip(&w->batch, STORAGE_SKIP_UNREADABLE);
    }
    if (pending_len >= 1) {
        StorageJob last = pending[pending_len - 1];
        const char *slash = strrchr(last.rel, '/');
        bool live = storage_current(s->seq) && !atomic_load_explicit(&s->failed, memory_order_relaxed);
        int sub_fd = live ? openat(fd, slash ? slash + 1 : last.rel, storage_open_flags) : -1;
        if (sub_fd >= 0) { last.fd = sub_fd; *next_out = last; has_next = true; }
        else { if (live) storage_skip(&w->batch, storage_skip_reason(errno)); storage_job_release(&last); }
    }
    if (fd != s->root_fd) close(fd);
    free(rel);
    return has_next;
}

static void storage_worker(SBStorageScan *s) {
    uint8_t *buf = malloc(STORAGE_BULK_BUF_SIZE);
    if (!buf) {
        pthread_mutex_lock(&s->q_mu);
        if (s->spawned > 0 && --s->spawned == 0) {
            atomic_store_explicit(&s->failed, true, memory_order_relaxed);
            s->stopped = true;
            pthread_cond_broadcast(&s->q_cv);
        }
        pthread_mutex_unlock(&s->q_mu);
        return;
    }
    StorageDatalessGuard guard = storage_dataless_enter();
    StorageWorker w = { .buf = buf };
    StorageJob job;
    bool have = storage_queue_pop(s, &job, false, true);
    while (have) {
        StorageJob next;
        bool has_next = false;
        @autoreleasepool { has_next = storage_process_job(s, &w, &job, &next); }
        if (has_next) { job = next; continue; }
        if (storage_queue_pop(s, &job, true, false)) continue;
        storage_worker_flush(s, &w);
        w.row = nil;
        w.child = nil;
        have = storage_queue_pop(s, &job, true, true);
    }
    storage_worker_flush(s, &w);
    w.row = nil;
    w.child = nil;
    free(buf);
    storage_dataless_leave(guard);
}

static unsigned storage_worker_limit(void) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    unsigned n = cpus > 0 ? (unsigned)cpus : 4u;
    if (n < 4u) n = 4u;
    if (n > 8u) n = 8u;
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        // Reserve headroom for the app; each worker holds at most 2 open directory fds.
        uint64_t reserve = rl.rlim_cur > 128 ? 64 : rl.rlim_cur / 2;
        uint64_t avail = rl.rlim_cur > reserve + 2 ? rl.rlim_cur - reserve - 2 : 2;
        unsigned by_fd = (unsigned)MAX(avail / 2, (uint64_t)1);
        if (n > by_fd) n = by_fd;
    }
    return n;
}

static void storage_walk(uint64_t host, uint64_t seq, NSString *root, bool refresh) {
    if (!storage_current(seq)) return;
    SBStorageScan *s = [SBStorageScan new];
    s->host = host;
    s->seq = seq;
    s->root_fd = -1;
    s->merge_lock = OS_UNFAIR_LOCK_INIT;
    StorageDatalessGuard guard = storage_dataless_enter();
    struct stat base;
    int fd = storage_open_root(root.fileSystemRepresentation, storage_open_flags, &base);
    if (fd < 0) {
        StorageDelta delta = {0};
        storage_skip(&delta, storage_skip_reason(errno));
        s->skipped = delta.skipped; s->denied = delta.denied; s->unreadable = delta.unreadable; s->deep = delta.deep;
        StorageSnap snap;
        (void)storage_snap_capture(s, false, &snap);
        storage_snap_emit(&snap, nil, @"error", nil);
        storage_dataless_leave(guard);
        return;
    }
    struct statfs volume;
    if (fstatfs(fd, &volume) == 0) s->available = (uint64_t)volume.f_bavail * volume.f_bsize;
    s->root_fd = fd;
    s->device = base.st_dev;
    s->directory = storage_local_path_ns(root);
    s->rows = [NSMutableArray array];
    s->links = storage_links_create();
    CFAbsoluteTime started = CFAbsoluteTimeGetCurrent();
    if (!refresh && s->links) {
        StorageSplice sp = {0};
        uint64_t *seed = NULL; size_t seed_n = 0; bool seed_z = false;
        if (storage_cache_lookup(root, fd, s->device, started, &sp, &seed, &seed_n, &seed_z)) {
            bool ok = !seed_z || storage_links_insert(s->links, 0) != STORAGE_LINK_OOM;
            for (size_t i = 0; ok && i < seed_n; i++)
                if (storage_links_insert(s->links, seed[i]) == STORAGE_LINK_OOM) ok = false;
            free(seed);
            if (ok) { s->splice = sp; s->has_splice = true; }
            else { storage_links_destroy(s->links); s->links = storage_links_create(); }
        }
    }
    if (!s->links) {
        close(fd);
        s->root_fd = -1;
        StorageSnap snap;
        (void)storage_snap_capture(s, false, &snap);
        storage_snap_emit(&snap, nil, @"error", nil);
        storage_dataless_leave(guard);
        return;
    }
    s->jobs = dispatch_group_create();
    s->worker_queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    pthread_mutex_init(&s->q_mu, NULL);
    pthread_cond_init(&s->q_cv, NULL);
    s->q_init = true;
    s->max_workers = storage_worker_limit();
    s->nextUpdate = CFAbsoluteTimeGetCurrent() + 0.075;
    StorageJob root_job = { .fd = -1, .depth = 0 };
    if (storage_queue_push(s, &root_job, 1) > 0)
        atomic_store_explicit(&s->failed, true, memory_order_relaxed);
    dispatch_group_wait(s->jobs, DISPATCH_TIME_FOREVER);
    close(fd);
    s->root_fd = -1;
    if (storage_current(seq)) {
        bool failed = atomic_load_explicit(&s->failed, memory_order_relaxed);
        if (!failed && s->has_splice && !atomic_load_explicit(&s->splice_used, memory_order_relaxed)) {
            // The verified subtree vanished or was skipped before splicing, so pre-seeded
            // inodes may have suppressed outside hard links. Retry once without splicing.
            storage_dataless_leave(guard);
            storage_walk(host, seq, root, true);
            return;
        }
        CFAbsoluteTime oldest = (s->has_splice && s->splice.at < started) ? s->splice.at : started;
        if (!failed && storage_cache_eligible(root)) {
            uint64_t *inodes = NULL; size_t n = 0; bool z = false;
            if (storage_links_export(s->links, STORAGE_SPLICE_MAX_INODES, &inodes, &n, &z)) {
                CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
                StorageSplice meta = { s->device, (uint64_t)base.st_ino, s->total, s->count,
                    s->skipped, s->denied, s->unreadable, s->deep, oldest };
                storage_cache_put(root, meta, inodes, n, z, now, ^bool{ return storage_current(seq); });
            }
        }
        StorageSnap snap;
        if (!storage_snap_capture(s, false, &snap)) failed = true;
        if (!failed && s->has_splice) {
            double epoch = floor(oldest + kCFAbsoluteTimeIntervalSince1970);
            if (epoch > 0.0 && epoch < (double)INT64_MAX) snap.scanned_at_s = (int64_t)epoch;
        }
        storage_snap_emit(&snap, s->directory, failed ? @"error" : @"done", nil);
    }
    storage_dataless_leave(guard);
}

uint64_t switchblade_mac_storage_scan(uint64_t host, const uint8_t *path, uint64_t len, uint64_t refresh) {
    uint64_t seq = storage_next_seq();
    if (!len || !path || len > 4096 || path[0] != '/' || memchr(path, 0, len)) return 0;
    uint64_t target = switchblade_desktop_live_host(host);
    NSString *root = [[NSString alloc] initWithBytes:path length:(NSUInteger)len encoding:NSUTF8StringEncoding];
    if (!root || !target) return 0;
    bool bypass = refresh != 0;
    if (bypass) storage_cache_invalidate_path(root);
    // Run each walk independently so a cancelled scan never stalls its replacement.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool { storage_walk(target, seq, root, bypass); }
    });
    return seq;
}

uint64_t switchblade_mac_storage_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&storage_slot, buf, cap, true);
}

uint64_t switchblade_mac_storage_trash(uint64_t host, const uint8_t *bytes, uint64_t len) {
    uint64_t target = switchblade_desktop_live_host(host);
    if (!target || !bytes || !len || len > 512 * 1024 || memchr(bytes, 0, len)) return 0;
    NSString *text = [[NSString alloc] initWithBytes:bytes length:len encoding:NSUTF8StringEncoding];
    NSArray<NSString *> *records = [text componentsSeparatedByString:@"\n"];
    if (!records.count || records.count > 512) return 0;
    uint64_t seq = storage_next_seq();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            NSMutableArray<NSString *> *dests = [NSMutableArray array];
            NSString *result = storage_recycle(records, NSHomeDirectory(), ^BOOL(NSURL *url) {
                NSURL *dest = nil;
                BOOL ok = [NSFileManager.defaultManager trashItemAtURL:url resultingItemURL:&dest error:nil];
                if (ok && dest.path.length) [dests addObject:dest.path];
                return ok;
            });
            storage_cache_invalidate_trash(records, result);
            for (NSString *dest in dests) storage_cache_invalidate_path(dest);
            storage_publish(target, seq, [NSString stringWithFormat:@"%llu\ttrash\t%@\n", seq, result]);
        }
    });
    return seq;
}
