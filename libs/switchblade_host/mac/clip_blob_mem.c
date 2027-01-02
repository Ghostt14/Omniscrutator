// Portable C11 implementation of the bounded in-memory clipboard image cache and its ABI entry
// point `switchblade_mac_clip_blob_op`. Shared by macOS, Linux, and Windows hosts.
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
#if defined(__APPLE__) && !defined(__STDC_WANT_LIB_EXT1__)
#define __STDC_WANT_LIB_EXT1__ 1
#endif

#include "clip_blob_mem.h"
#include "switchblade_abi.h"

#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
// Translation units that #include this file after <Foundation/Foundation.h> already parsed
// <string.h> without __STDC_WANT_LIB_EXT1__; libSystem always exports memset_s (macOS 10.9+).
extern int memset_s(void *s, size_t smax, int c, size_t n);
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static SRWLOCK g_cbm_mu = SRWLOCK_INIT;
static void cbm_lock(void) { AcquireSRWLockExclusive(&g_cbm_mu); }
static void cbm_unlock(void) { ReleaseSRWLockExclusive(&g_cbm_mu); }
#else
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>
static pthread_mutex_t g_cbm_mu = PTHREAD_MUTEX_INITIALIZER;
static void cbm_lock(void) { pthread_mutex_lock(&g_cbm_mu); }
static void cbm_unlock(void) { pthread_mutex_unlock(&g_cbm_mu); }
#endif

struct SbClipBlobRef {
    uint8_t *data;
    size_t   len;
    uint64_t seq;
    bool     is_mmap;
#ifdef _WIN32
    volatile LONG refs;
#else
    _Atomic uint32_t refs;
#endif
};

typedef struct {
    char          *path;
    size_t         path_len;
    SbClipBlobRef *ref;
    uint64_t       stamp;
    bool           persisted;
} SbClipBlobSlot;

static SbClipBlobSlot        g_cbm_slots[SB_CLIP_BLOB_MAX_SLOTS];
static size_t                g_cbm_total_bytes = 0u;
static uint64_t              g_cbm_clock = 0u;
static uint64_t              g_cbm_put_seq = 0u;
static bool                  g_cbm_capture = false;
static SbClipBlobPersistedCb g_cbm_persisted_cb = NULL;

#ifdef SB_CLIP_BLOB_TEST_HOOKS
static void (*g_cbm_test_on_wipe)(const void *ptr, size_t len, bool is_mmap) = NULL;
#endif

static void cbm_ref_inc(SbClipBlobRef *ref) {
#ifdef _WIN32
    (void)InterlockedIncrement(&ref->refs);
#else
    (void)atomic_fetch_add_explicit(&ref->refs, 1u, memory_order_relaxed);
#endif
}

static bool cbm_ref_dec(SbClipBlobRef *ref) {
#ifdef _WIN32
    return InterlockedDecrement(&ref->refs) == 0;
#else
    return atomic_fetch_sub_explicit(&ref->refs, 1u, memory_order_acq_rel) == 1u;
#endif
}

static void cbm_write_u64_le(uint8_t out[8], uint64_t v) {
    for (size_t i = 0u; i < 8u; i++) out[i] = (uint8_t)((v >> (i * 8u)) & 0xFFu);
}

static uint64_t cbm_read_u64_le(const uint8_t in[8]) {
    uint64_t v = 0u;
    for (size_t i = 0u; i < 8u; i++) v |= ((uint64_t)in[i]) << (i * 8u);
    return v;
}

void sb_clip_blob_wipe(void *ptr, size_t len) {
    if (!ptr || len == 0u) return;
#ifdef _WIN32
    SecureZeroMemory(ptr, len);
#else
#if defined(__APPLE__)
    if (memset_s(ptr, len, 0, len) == 0) return;
#endif
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    for (size_t i = 0u; i < len; i++) p[i] = 0u;
#endif
}

static SbClipBlobRef *cbm_alloc_ref(const uint8_t *data, size_t len) {
    SbClipBlobRef *ref = (SbClipBlobRef *)calloc(1u, sizeof(*ref));
    if (!ref) return NULL;
    uint8_t *buf = NULL;
    bool is_mmap = false;
#if !defined(_WIN32)
    if (len >= SB_CLIP_BLOB_MMAP_MIN_BYTES) {
#if defined(MAP_ANONYMOUS)
        const int anon_flag = MAP_ANONYMOUS;
#elif defined(MAP_ANON)
        const int anon_flag = MAP_ANON;
#else
        const int anon_flag = 0;
#endif
        if (anon_flag != 0) {
            void *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | anon_flag, -1, 0);
            if (m != MAP_FAILED) {
                buf = (uint8_t *)m;
                is_mmap = true;
            }
        }
    }
#endif
    if (!buf) {
        buf = (uint8_t *)malloc(len);
        if (!buf) {
            free(ref);
            return NULL;
        }
    }
    memcpy(buf, data, len);
    ref->data = buf;
    ref->len = len;
    ref->seq = 0u;
    ref->is_mmap = is_mmap;
#ifdef _WIN32
    ref->refs = 1;
#else
    atomic_init(&ref->refs, 1u);
#endif
    return ref;
}

void sb_clip_blob_release(SbClipBlobRef *ref) {
    if (!ref || !cbm_ref_dec(ref)) return;
    if (ref->data) {
        sb_clip_blob_wipe(ref->data, ref->len);
#ifdef SB_CLIP_BLOB_TEST_HOOKS
        if (g_cbm_test_on_wipe) g_cbm_test_on_wipe(ref->data, ref->len, ref->is_mmap);
#endif
#if !defined(_WIN32)
        if (ref->is_mmap) (void)munmap(ref->data, ref->len);
        else free(ref->data);
#else
        free(ref->data);
#endif
        ref->data = NULL;
        ref->len = 0u;
    }
    free(ref);
}

static void cbm_release_batch(SbClipBlobRef **refs, size_t count) {
    for (size_t i = 0u; i < count; i++) sb_clip_blob_release(refs[i]);
}

static bool cbm_path_valid(const char *path, size_t path_len) {
    return path != NULL && path_len > 0u && path_len <= SB_CLIP_BLOB_MAX_PATH &&
           memchr(path, '\0', path_len) == NULL;
}

static SbClipBlobRef *cbm_detach_slot_locked(size_t idx) {
    SbClipBlobSlot *s = &g_cbm_slots[idx];
    SbClipBlobRef *old = s->ref;
    if (old) {
        if (g_cbm_total_bytes >= old->len) g_cbm_total_bytes -= old->len;
        else g_cbm_total_bytes = 0u;
    }
    free(s->path);
    memset(s, 0, sizeof(*s));
    return old;
}

static size_t cbm_find_locked(const char *path, size_t path_len) {
    for (size_t i = 0u; i < SB_CLIP_BLOB_MAX_SLOTS; i++) {
        if (g_cbm_slots[i].ref && g_cbm_slots[i].path_len == path_len &&
            memcmp(g_cbm_slots[i].path, path, path_len) == 0) {
            return i;
        }
    }
    return SB_CLIP_BLOB_MAX_SLOTS;
}

static size_t cbm_evict_lru_locked(SbClipBlobRef **dropped, size_t *dropped_n) {
    size_t best = SB_CLIP_BLOB_MAX_SLOTS;
    uint64_t best_stamp = UINT64_MAX;
    for (size_t i = 0u; i < SB_CLIP_BLOB_MAX_SLOTS; i++) {
        if (g_cbm_slots[i].ref && g_cbm_slots[i].stamp <= best_stamp) {
            best_stamp = g_cbm_slots[i].stamp;
            best = i;
        }
    }
    if (best < SB_CLIP_BLOB_MAX_SLOTS) {
        SbClipBlobRef *old = cbm_detach_slot_locked(best);
        if (old) dropped[(*dropped_n)++] = old;
    }
    return best;
}

bool sb_clip_blob_capture_enabled(void) {
    cbm_lock();
    bool on = g_cbm_capture;
    cbm_unlock();
    return on;
}

void sb_clip_blob_set_capture(bool enabled) {
    cbm_lock();
    g_cbm_capture = enabled;
    cbm_unlock();
}

void sb_clip_blob_set_persisted_cb(SbClipBlobPersistedCb cb) {
    cbm_lock();
    g_cbm_persisted_cb = cb;
    cbm_unlock();
}

bool sb_clip_blob_is_clip_image_path(const char *path, size_t path_len) {
    static const char kSeg[] = "clip-images";
    const size_t seg_len = sizeof(kSeg) - 1u;
    if (!cbm_path_valid(path, path_len) || path_len < seg_len + 2u) return false;
    for (size_t i = 0u; i + seg_len + 1u < path_len; i++) {
        if ((path[i] == '/' || path[i] == '\\') &&
            memcmp(path + i + 1u, kSeg, seg_len) == 0 &&
            (path[i + 1u + seg_len] == '/' || path[i + 1u + seg_len] == '\\')) {
            return true;
        }
    }
    return false;
}

static bool cbm_put_ex(const char *path, size_t path_len, const uint8_t *data, size_t len, bool persisted) {
    if (!cbm_path_valid(path, path_len) || !data || len == 0u || len > SB_CLIP_BLOB_MAX_ITEM_BYTES) {
        return false;
    }
    char *p_copy = (char *)malloc(path_len + 1u);
    if (!p_copy) return false;
    SbClipBlobRef *ref = cbm_alloc_ref(data, len);
    if (!ref) {
        free(p_copy);
        return false;
    }
    memcpy(p_copy, path, path_len);
    p_copy[path_len] = '\0';

    SbClipBlobRef *dropped[SB_CLIP_BLOB_MAX_SLOTS];
    size_t dropped_n = 0u;
    SbClipBlobPersistedCb cb = NULL;

    cbm_lock();
    size_t existing = cbm_find_locked(path, path_len);
    if (existing < SB_CLIP_BLOB_MAX_SLOTS) {
        SbClipBlobRef *old = cbm_detach_slot_locked(existing);
        if (old) dropped[dropped_n++] = old;
    }
    while (g_cbm_total_bytes + len > SB_CLIP_BLOB_MAX_TOTAL) {
        if (cbm_evict_lru_locked(dropped, &dropped_n) == SB_CLIP_BLOB_MAX_SLOTS) break;
    }
    size_t dst = SB_CLIP_BLOB_MAX_SLOTS;
    for (size_t i = 0u; i < SB_CLIP_BLOB_MAX_SLOTS; i++) {
        if (!g_cbm_slots[i].ref) { dst = i; break; }
    }
    if (dst == SB_CLIP_BLOB_MAX_SLOTS) dst = cbm_evict_lru_locked(dropped, &dropped_n);
    if (dst == SB_CLIP_BLOB_MAX_SLOTS) {
        cbm_unlock();
        sb_clip_blob_release(ref);
        free(p_copy);
        cbm_release_batch(dropped, dropped_n);
        return false;
    }
    uint64_t seq = ++g_cbm_put_seq;
    if (seq == 0u) seq = ++g_cbm_put_seq;
    ref->seq = seq;
    g_cbm_slots[dst].path = p_copy;
    g_cbm_slots[dst].path_len = path_len;
    g_cbm_slots[dst].ref = ref;
    g_cbm_slots[dst].stamp = ++g_cbm_clock;
    g_cbm_slots[dst].persisted = persisted;
    g_cbm_total_bytes += len;
    if (persisted) cb = g_cbm_persisted_cb;
    cbm_unlock();

    cbm_release_batch(dropped, dropped_n);
    if (cb) cb();
    return true;
}

bool sb_clip_blob_put(const char *path, size_t path_len, const uint8_t *data, size_t len) {
    return cbm_put_ex(path, path_len, data, len, false);
}

bool sb_clip_blob_put_persisted(const char *path, size_t path_len, const uint8_t *data, size_t len) {
    return cbm_put_ex(path, path_len, data, len, true);
}

SbClipBlobRef *sb_clip_blob_retain(
    const char *path, size_t path_len,
    const uint8_t **out_data, size_t *out_len, uint64_t *out_seq
) {
    if (out_data) *out_data = NULL;
    if (out_len) *out_len = 0u;
    if (out_seq) *out_seq = 0u;
    if (!cbm_path_valid(path, path_len)) return NULL;
    cbm_lock();
    size_t idx = cbm_find_locked(path, path_len);
    if (idx == SB_CLIP_BLOB_MAX_SLOTS) {
        cbm_unlock();
        return NULL;
    }
    SbClipBlobRef *ref = g_cbm_slots[idx].ref;
    cbm_ref_inc(ref);
    g_cbm_slots[idx].stamp = ++g_cbm_clock;
    if (out_data) *out_data = ref->data;
    if (out_len) *out_len = ref->len;
    if (out_seq) *out_seq = ref->seq;
    cbm_unlock();
    return ref;
}

uint64_t sb_clip_blob_put_seq(const char *path, size_t path_len) {
    if (!cbm_path_valid(path, path_len)) return 0u;
    cbm_lock();
    size_t idx = cbm_find_locked(path, path_len);
    uint64_t seq = (idx < SB_CLIP_BLOB_MAX_SLOTS) ? g_cbm_slots[idx].ref->seq : 0u;
    cbm_unlock();
    return seq;
}

bool sb_clip_blob_mark_persisted(const char *path, size_t path_len, uint64_t expected_seq) {
    if (!cbm_path_valid(path, path_len) || expected_seq == 0u) return false;
    bool marked = false;
    SbClipBlobPersistedCb cb = NULL;
    cbm_lock();
    size_t idx = cbm_find_locked(path, path_len);
    if (idx < SB_CLIP_BLOB_MAX_SLOTS && g_cbm_slots[idx].ref->seq == expected_seq) {
        g_cbm_slots[idx].persisted = true;
        marked = true;
        cb = g_cbm_persisted_cb;
    }
    cbm_unlock();
    if (marked && cb) cb();
    return marked;
}

size_t sb_clip_blob_trim_persisted(void) {
    SbClipBlobRef *dropped[SB_CLIP_BLOB_MAX_SLOTS];
    size_t dropped_n = 0u;
    cbm_lock();
    for (size_t i = 0u; i < SB_CLIP_BLOB_MAX_SLOTS; i++) {
        if (g_cbm_slots[i].ref && g_cbm_slots[i].persisted) {
            SbClipBlobRef *old = cbm_detach_slot_locked(i);
            if (old) dropped[dropped_n++] = old;
        }
    }
    cbm_unlock();
    cbm_release_batch(dropped, dropped_n);
    return dropped_n;
}

uint8_t *sb_clip_blob_copy(const char *path, size_t path_len, size_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!out_len) return NULL;
    const uint8_t *data = NULL;
    size_t n = 0u;
    SbClipBlobRef *ref = sb_clip_blob_retain(path, path_len, &data, &n, NULL);
    if (!ref) return NULL;
    uint8_t *copy = (uint8_t *)malloc(n);
    if (copy) {
        memcpy(copy, data, n);
        *out_len = n;
    }
    sb_clip_blob_release(ref);
    return copy;
}

bool sb_clip_blob_remove(const char *path, size_t path_len) {
    if (!cbm_path_valid(path, path_len)) return false;
    SbClipBlobRef *old = NULL;
    cbm_lock();
    size_t idx = cbm_find_locked(path, path_len);
    bool found = idx < SB_CLIP_BLOB_MAX_SLOTS;
    if (found) old = cbm_detach_slot_locked(idx);
    cbm_unlock();
    sb_clip_blob_release(old);
    return found;
}

void sb_clip_blob_clear(void) {
    SbClipBlobRef *dropped[SB_CLIP_BLOB_MAX_SLOTS];
    size_t dropped_n = 0u;
    cbm_lock();
    for (size_t i = 0u; i < SB_CLIP_BLOB_MAX_SLOTS; i++) {
        if (g_cbm_slots[i].ref || g_cbm_slots[i].path) {
            SbClipBlobRef *old = cbm_detach_slot_locked(i);
            if (old) dropped[dropped_n++] = old;
        }
    }
    g_cbm_total_bytes = 0u;
    cbm_unlock();
    cbm_release_batch(dropped, dropped_n);
}

int64_t switchblade_mac_clip_blob_op(
    uint64_t op,
    const uint8_t *path, uint64_t path_len,
    const uint8_t *data, uint64_t data_len,
    uint8_t *out, uint64_t out_cap
) {
    switch (op) {
        case SWITCHBLADE_BLOB_OP_SET_CAPTURE:
            sb_clip_blob_set_capture(data_len != 0u);
            return 1;
        case SWITCHBLADE_BLOB_OP_PUT:
            return sb_clip_blob_put((const char *)path, (size_t)path_len, data, (size_t)data_len) ? 1 : -1;
        case SWITCHBLADE_BLOB_OP_PUT_PERSISTED:
            return sb_clip_blob_put_persisted((const char *)path, (size_t)path_len, data, (size_t)data_len) ? 1 : -1;
        case SWITCHBLADE_BLOB_OP_GET: {
            if (!cbm_path_valid((const char *)path, (size_t)path_len)) return -1;
            if (out_cap == 0u) {
                cbm_lock();
                size_t idx = cbm_find_locked((const char *)path, (size_t)path_len);
                if (idx == SB_CLIP_BLOB_MAX_SLOTS) {
                    cbm_unlock();
                    return 0;
                }
                size_t n = g_cbm_slots[idx].ref->len;
                g_cbm_slots[idx].stamp = ++g_cbm_clock;
                cbm_unlock();
                return (int64_t)n;
            }
            const uint8_t *src = NULL;
            size_t n = 0u;
            SbClipBlobRef *ref = sb_clip_blob_retain((const char *)path, (size_t)path_len, &src, &n, NULL);
            if (!ref) return 0;
            if (!out || out_cap < (uint64_t)n) {
                sb_clip_blob_release(ref);
                return -2;
            }
            memcpy(out, src, n);
            sb_clip_blob_release(ref);
            return (int64_t)n;
        }
        case SWITCHBLADE_BLOB_OP_GET_SEQ: {
            if (!cbm_path_valid((const char *)path, (size_t)path_len)) return -1;
            if (!out || out_cap < 8u) return -2;
            uint64_t seq = sb_clip_blob_put_seq((const char *)path, (size_t)path_len);
            cbm_write_u64_le(out, seq);
            return seq != 0u ? 1 : 0;
        }
        case SWITCHBLADE_BLOB_OP_MARK_PERSISTED: {
            if (!cbm_path_valid((const char *)path, (size_t)path_len) || !data || data_len != 8u) return -1;
            uint64_t seq = cbm_read_u64_le(data);
            return sb_clip_blob_mark_persisted((const char *)path, (size_t)path_len, seq) ? 1 : 0;
        }
        case SWITCHBLADE_BLOB_OP_TRIM_PERSISTED:
            return (int64_t)sb_clip_blob_trim_persisted();
        case SWITCHBLADE_BLOB_OP_REMOVE:
            return sb_clip_blob_remove((const char *)path, (size_t)path_len) ? 1 : 0;
        case SWITCHBLADE_BLOB_OP_CLEAR:
            sb_clip_blob_clear();
            return 1;
        default:
            return -1;
    }
}