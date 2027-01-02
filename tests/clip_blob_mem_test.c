// Standalone unit and concurrency test for libs/switchblade_host/mac/clip_blob_mem.c.
// Covers refcounted zero-copy sharing, wipe-on-final-release outside the cache lock,
// same-path replacement, slot/byte eviction, POSIX mmap/munmap for >= 1 MiB payloads,
// generation-checked persisted tracking, trim_persisted, and clip_blob_op sub-ops.
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
#if defined(__APPLE__) && !defined(__STDC_WANT_LIB_EXT1__)
#define __STDC_WANT_LIB_EXT1__ 1
#endif

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <mach/mach.h>
#endif

#define SB_CLIP_BLOB_TEST_HOOKS
#include "clip_blob_mem.c"

static _Atomic uint64_t g_wipe_count = 0u;
static _Atomic size_t   g_last_wipe_len = 0u;
static _Atomic bool     g_last_wipe_mmap = false;
static _Atomic bool     g_check_lock_free = false;
static _Atomic uint64_t g_persisted_cb_count = 0u;

static void on_wipe_hook(const void *ptr, size_t len, bool is_mmap) {
    const uint8_t *b = (const uint8_t *)ptr;
    for (size_t i = 0u; i < len; i++) {
        assert(b[i] == 0u);
    }
    if (atomic_load(&g_check_lock_free)) {
        assert(pthread_mutex_trylock(&g_cbm_mu) == 0);
        pthread_mutex_unlock(&g_cbm_mu);
    }
    atomic_store(&g_last_wipe_len, len);
    atomic_store(&g_last_wipe_mmap, is_mmap);
    (void)atomic_fetch_add(&g_wipe_count, 1u);
}

static void on_persisted_hook(void) {
    if (atomic_load(&g_check_lock_free)) {
        assert(pthread_mutex_trylock(&g_cbm_mu) == 0);
        pthread_mutex_unlock(&g_cbm_mu);
    }
    (void)atomic_fetch_add(&g_persisted_cb_count, 1u);
}

static void reset_cache(bool check_lock_free) {
    sb_clip_blob_set_persisted_cb(NULL);
    g_cbm_test_on_wipe = NULL;
    sb_clip_blob_clear();
    sb_clip_blob_set_capture(false);
    atomic_store(&g_wipe_count, 0u);
    atomic_store(&g_last_wipe_len, 0u);
    atomic_store(&g_last_wipe_mmap, false);
    atomic_store(&g_persisted_cb_count, 0u);
    atomic_store(&g_check_lock_free, check_lock_free);
    g_cbm_test_on_wipe = on_wipe_hook;
}

static void test_retain_share_and_wipe_on_final_release(void) {
    reset_cache(true);
    const char *path = "/tmp/sb-test/clip-images/clip-share.png";
    const size_t plen = strlen(path);
    uint8_t src[128];
    memset(src, 0xA5, sizeof(src));

    assert(sb_clip_blob_put(path, plen, src, sizeof(src)));
    const uint8_t *d1 = NULL, *d2 = NULL;
    size_t n1 = 0u, n2 = 0u;
    uint64_t s1 = 0u, s2 = 0u;
    SbClipBlobRef *r1 = sb_clip_blob_retain(path, plen, &d1, &n1, &s1);
    SbClipBlobRef *r2 = sb_clip_blob_retain(path, plen, &d2, &n2, &s2);
    assert(r1 != NULL && r1 == r2);
    assert(d1 == d2 && n1 == sizeof(src) && n2 == sizeof(src));
    assert(s1 != 0u && s1 == s2);
    assert(memcmp(d1, src, sizeof(src)) == 0);

    // Remove drops lookup access immediately, without wiping while readers hold refs.
    assert(sb_clip_blob_remove(path, plen));
    assert(sb_clip_blob_put_seq(path, plen) == 0u);
    assert(sb_clip_blob_retain(path, plen, NULL, NULL, NULL) == NULL);
    size_t copy_len = 99u;
    assert(sb_clip_blob_copy(path, plen, &copy_len) == NULL && copy_len == 0u);
    assert(g_cbm_total_bytes == 0u);
    assert(atomic_load(&g_wipe_count) == 0u);

    // First release still leaves the payload intact for the second reader.
    sb_clip_blob_release(r1);
    assert(atomic_load(&g_wipe_count) == 0u);
    assert(memcmp(d2, src, sizeof(src)) == 0);

    // Final release wipes and frees outside the cache lock.
    sb_clip_blob_release(r2);
    assert(atomic_load(&g_wipe_count) == 1u);
    assert(atomic_load(&g_last_wipe_len) == sizeof(src));
    assert(!atomic_load(&g_last_wipe_mmap));
    sb_clip_blob_release(NULL);
}

static void test_same_path_replacement_and_clear(void) {
    reset_cache(true);
    const char *path = "/tmp/sb-test/clip-images/clip-replace.png";
    const size_t plen = strlen(path);
    uint8_t v1[64], v2[96];
    memset(v1, 0x11, sizeof(v1));
    memset(v2, 0x22, sizeof(v2));

    assert(sb_clip_blob_put(path, plen, v1, sizeof(v1)));
    const uint8_t *d1 = NULL;
    size_t n1 = 0u;
    uint64_t s1 = 0u;
    SbClipBlobRef *r1 = sb_clip_blob_retain(path, plen, &d1, &n1, &s1);
    assert(r1 != NULL && s1 != 0u);

    // Replace same path while r1 is retained.
    assert(sb_clip_blob_put(path, plen, v2, sizeof(v2)));
    assert(atomic_load(&g_wipe_count) == 0u);
    assert(g_cbm_total_bytes == sizeof(v2));

    const uint8_t *d2 = NULL;
    size_t n2 = 0u;
    uint64_t s2 = 0u;
    SbClipBlobRef *r2 = sb_clip_blob_retain(path, plen, &d2, &n2, &s2);
    assert(r2 != NULL && r2 != r1 && s2 > s1);
    assert(n1 == sizeof(v1) && memcmp(d1, v1, sizeof(v1)) == 0);
    assert(n2 == sizeof(v2) && memcmp(d2, v2, sizeof(v2)) == 0);

    // Release old reader -> wipes v1 only.
    sb_clip_blob_release(r1);
    assert(atomic_load(&g_wipe_count) == 1u);
    assert(atomic_load(&g_last_wipe_len) == sizeof(v1));
    assert(memcmp(d2, v2, sizeof(v2)) == 0);

    // Clear while r2 is retained -> drops lookup, wipes v2 only on r2 release.
    sb_clip_blob_clear();
    assert(sb_clip_blob_put_seq(path, plen) == 0u);
    assert(g_cbm_total_bytes == 0u);
    assert(atomic_load(&g_wipe_count) == 1u);
    assert(memcmp(d2, v2, sizeof(v2)) == 0);

    sb_clip_blob_release(r2);
    assert(atomic_load(&g_wipe_count) == 2u);
    assert(atomic_load(&g_last_wipe_len) == sizeof(v2));
}

static void test_eviction_slot_and_byte_caps(void) {
    reset_cache(true);
    char path[128];
    uint8_t tiny[32];
    memset(tiny, 0x33, sizeof(tiny));

    // Slot cap eviction while slot 0 is retained.
    snprintf(path, sizeof(path), "/tmp/sb-test/clip-images/slot-0.png");
    assert(sb_clip_blob_put(path, strlen(path), tiny, sizeof(tiny)));
    const uint8_t *d0 = NULL;
    size_t n0 = 0u;
    SbClipBlobRef *r0 = sb_clip_blob_retain(path, strlen(path), &d0, &n0, NULL);
    assert(r0 != NULL);

    for (unsigned i = 1u; i <= SB_CLIP_BLOB_MAX_SLOTS; i++) {
        snprintf(path, sizeof(path), "/tmp/sb-test/clip-images/slot-%u.png", i);
        assert(sb_clip_blob_put(path, strlen(path), tiny, sizeof(tiny)));
    }
    snprintf(path, sizeof(path), "/tmp/sb-test/clip-images/slot-0.png");
    assert(sb_clip_blob_put_seq(path, strlen(path)) == 0u);
    assert(atomic_load(&g_wipe_count) == 0u);
    assert(memcmp(d0, tiny, sizeof(tiny)) == 0);
    sb_clip_blob_release(r0);
    assert(atomic_load(&g_wipe_count) == 1u);
    assert(g_cbm_total_bytes == SB_CLIP_BLOB_MAX_SLOTS * sizeof(tiny));

    // Byte cap eviction (96 MiB = 6 * 16 MiB; inserting a 7th evicts the oldest).
    reset_cache(true);
    const size_t big_len = SB_CLIP_BLOB_MAX_ITEM_BYTES;
    uint8_t *big = (uint8_t *)malloc(big_len);
    assert(big != NULL);
    memset(big, 0x5A, big_len);
    for (unsigned i = 0u; i < 6u; i++) {
        snprintf(path, sizeof(path), "/tmp/sb-test/clip-images/big-%u.png", i);
        assert(sb_clip_blob_put(path, strlen(path), big, big_len));
    }
    assert(g_cbm_total_bytes == SB_CLIP_BLOB_MAX_TOTAL);
    snprintf(path, sizeof(path), "/tmp/sb-test/clip-images/big-6.png");
    assert(sb_clip_blob_put(path, strlen(path), big, big_len));
    assert(g_cbm_total_bytes == SB_CLIP_BLOB_MAX_TOTAL);
    assert(atomic_load(&g_wipe_count) == 1u);
    snprintf(path, sizeof(path), "/tmp/sb-test/clip-images/big-0.png");
    assert(sb_clip_blob_put_seq(path, strlen(path)) == 0u);
    free(big);
    sb_clip_blob_clear();
    assert(g_cbm_total_bytes == 0u);
    assert(atomic_load(&g_wipe_count) == 7u);
}

static void test_mmap_threshold(void) {
    reset_cache(true);
    const size_t below = SB_CLIP_BLOB_MMAP_MIN_BYTES - 1u;
    const size_t exact = SB_CLIP_BLOB_MMAP_MIN_BYTES;
    const size_t above = SB_CLIP_BLOB_MMAP_MIN_BYTES + 4097u;
    uint8_t *buf = (uint8_t *)malloc(above);
    assert(buf != NULL);
    memset(buf, 0x7C, above);

    const char *p = "/tmp/sb-test/clip-images/mmap.png";
    const size_t plen = strlen(p);

    assert(sb_clip_blob_put(p, plen, buf, below));
    assert(sb_clip_blob_remove(p, plen));
    assert(atomic_load(&g_last_wipe_len) == below);
    assert(!atomic_load(&g_last_wipe_mmap));

    assert(sb_clip_blob_put(p, plen, buf, exact));
    assert(sb_clip_blob_remove(p, plen));
    assert(atomic_load(&g_last_wipe_len) == exact);
    assert(atomic_load(&g_last_wipe_mmap));

    assert(sb_clip_blob_put(p, plen, buf, above));
    size_t got_len = 0u;
    uint8_t *copy = sb_clip_blob_copy(p, plen, &got_len);
    assert(copy != NULL && got_len == above && memcmp(copy, buf, above) == 0);
    free(copy);
    assert(sb_clip_blob_remove(p, plen));
    assert(atomic_load(&g_last_wipe_len) == above);
    assert(atomic_load(&g_last_wipe_mmap));

    free(buf);
}

static void test_persisted_tracking_and_trim(void) {
    reset_cache(true);
    sb_clip_blob_set_persisted_cb(on_persisted_hook);

    const char *p_unp = "/tmp/sb-test/clip-images/unpersisted.png";
    const char *p_sav = "/tmp/sb-test/clip-images/saved.png";
    const char *p_stg = "/tmp/sb-test/clip-images/staged.png";
    const char *p_rep = "/tmp/sb-test/clip-images/replaced.png";
    uint8_t a[40], b[40];
    memset(a, 0x41, sizeof(a));
    memset(b, 0x42, sizeof(b));

    // Native puts start unpersisted and do not fire the persisted callback.
    assert(sb_clip_blob_put(p_unp, strlen(p_unp), a, sizeof(a)));
    assert(sb_clip_blob_put(p_sav, strlen(p_sav), a, sizeof(a)));
    assert(sb_clip_blob_put(p_rep, strlen(p_rep), a, sizeof(a)));
    assert(atomic_load(&g_persisted_cb_count) == 0u);

    // Invalid / stale mark_persisted calls fail and do not fire the callback.
    uint64_t sav_seq = sb_clip_blob_put_seq(p_sav, strlen(p_sav));
    assert(!sb_clip_blob_mark_persisted(p_sav, strlen(p_sav), 0u));
    assert(!sb_clip_blob_mark_persisted(p_sav, strlen(p_sav), sav_seq + 99u));
    assert(!sb_clip_blob_mark_persisted("/tmp/sb-test/clip-images/missing.png", 36u, sav_seq));
    assert(atomic_load(&g_persisted_cb_count) == 0u);

    // Matching mark_persisted and put_persisted both fire the callback outside the lock.
    assert(sb_clip_blob_mark_persisted(p_sav, strlen(p_sav), sav_seq));
    assert(atomic_load(&g_persisted_cb_count) == 1u);
    assert(sb_clip_blob_put_persisted(p_stg, strlen(p_stg), a, sizeof(a)));
    assert(atomic_load(&g_persisted_cb_count) == 2u);

    // Same-path replacement resets persisted and rejects marking with the old generation.
    uint64_t rep_old = sb_clip_blob_put_seq(p_rep, strlen(p_rep));
    assert(sb_clip_blob_mark_persisted(p_rep, strlen(p_rep), rep_old));
    assert(atomic_load(&g_persisted_cb_count) == 3u);
    assert(sb_clip_blob_put(p_rep, strlen(p_rep), b, sizeof(b)));
    uint64_t rep_new = sb_clip_blob_put_seq(p_rep, strlen(p_rep));
    assert(rep_new > rep_old);
    assert(!sb_clip_blob_mark_persisted(p_rep, strlen(p_rep), rep_old));
    assert(atomic_load(&g_persisted_cb_count) == 3u);

    // Retain p_sav across trim_persisted: lookup disappears, reader stays valid until release.
    const uint8_t *sav_d = NULL;
    size_t sav_n = 0u;
    SbClipBlobRef *sav_r = sb_clip_blob_retain(p_sav, strlen(p_sav), &sav_d, &sav_n, NULL);
    assert(sav_r != NULL);
    atomic_store(&g_wipe_count, 0u);

    assert(sb_clip_blob_trim_persisted() == 2u);
    assert(sb_clip_blob_put_seq(p_sav, strlen(p_sav)) == 0u);
    assert(sb_clip_blob_put_seq(p_stg, strlen(p_stg)) == 0u);
    assert(sb_clip_blob_put_seq(p_unp, strlen(p_unp)) != 0u);
    assert(sb_clip_blob_put_seq(p_rep, strlen(p_rep)) == rep_new);
    assert(atomic_load(&g_wipe_count) == 1u); // p_stg wiped; p_sav still held by sav_r
    assert(sav_n == sizeof(a) && memcmp(sav_d, a, sizeof(a)) == 0);

    sb_clip_blob_release(sav_r);
    assert(atomic_load(&g_wipe_count) == 2u);

    // Second trim is a no-op while only unpersisted entries remain.
    assert(sb_clip_blob_trim_persisted() == 0u);
    sb_clip_blob_set_persisted_cb(NULL);
}

static void test_abi_subops(void) {
    reset_cache(true);
    const uint8_t *p1 = (const uint8_t *)"/tmp/sb-test/clip-images/abi-1.png";
    const uint64_t l1 = (uint64_t)strlen((const char *)p1);
    const uint8_t *p2 = (const uint8_t *)"/tmp/sb-test/clip-images/abi-2.png";
    const uint64_t l2 = (uint64_t)strlen((const char *)p2);
    const uint8_t payload[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    uint8_t seq_buf[8] = { 0 };
    uint8_t short_buf[4] = { 0 };

    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_GET_SEQ, p1, l1, NULL, 0u, seq_buf, 8u) == 0);
    assert(cbm_read_u64_le(seq_buf) == 0u);
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_GET_SEQ, p1, l1, NULL, 0u, short_buf, 4u) == -2);

    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_PUT, p1, l1, payload, sizeof(payload), NULL, 0u) == 1);
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_PUT_PERSISTED, p2, l2, payload, sizeof(payload), NULL, 0u) == 1);
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_GET_SEQ, p1, l1, NULL, 0u, seq_buf, 8u) == 1);
    uint64_t s1 = cbm_read_u64_le(seq_buf);
    assert(s1 != 0u);

    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_MARK_PERSISTED, p1, l1, short_buf, 4u, NULL, 0u) == -1);
    uint8_t bad_seq[8];
    cbm_write_u64_le(bad_seq, s1 + 1u);
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_MARK_PERSISTED, p1, l1, bad_seq, 8u, NULL, 0u) == 0);

    // Trim drops only p2 (put_persisted), leaving p1 (unpersisted).
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_TRIM_PERSISTED, NULL, 0u, NULL, 0u, NULL, 0u) == 1);
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_GET, p2, l2, NULL, 0u, NULL, 0u) == 0);
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_GET, p1, l1, NULL, 0u, NULL, 0u) == (int64_t)sizeof(payload));

    // Mark p1 with its exact seq and trim again.
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_MARK_PERSISTED, p1, l1, seq_buf, 8u, NULL, 0u) == 1);
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_TRIM_PERSISTED, NULL, 0u, NULL, 0u, NULL, 0u) == 1);
    assert(switchblade_mac_clip_blob_op(SWITCHBLADE_BLOB_OP_GET, p1, l1, NULL, 0u, NULL, 0u) == 0);
}

static void *stress_worker(void *arg) {
    uint32_t st = (uint32_t)(uintptr_t)arg * 0x9E3779B9u + 1u;
    uint8_t buf[256];
    char path[96];
    for (unsigned i = 0u; i < 4000u; i++) {
        st ^= st << 13; st ^= st >> 17; st ^= st << 5;
        unsigned key = st % 20u;
        int plen = snprintf(path, sizeof(path), "/tmp/sb-test/clip-images/s-%u.png", key);
        unsigned op = (st >> 8) % 8u;
        if (op == 0u || op == 1u) {
            uint8_t tag = (uint8_t)(((st >> 16) % 254u) + 1u);
            size_t len = (size_t)(((st >> 24) % 240u) + 16u);
            memset(buf, tag, len);
            if (op == 0u) (void)sb_clip_blob_put(path, (size_t)plen, buf, len);
            else (void)sb_clip_blob_put_persisted(path, (size_t)plen, buf, len);
        } else if (op == 2u || op == 3u) {
            const uint8_t *d = NULL;
            size_t n = 0u;
            uint64_t seq = 0u;
            SbClipBlobRef *r = sb_clip_blob_retain(path, (size_t)plen, &d, &n, &seq);
            if (r) {
                assert(n >= 16u && seq != 0u);
                uint8_t tag = d[0];
                assert(tag != 0u);
                for (size_t k = 1u; k < n; k++) assert(d[k] == tag);
                sb_clip_blob_release(r);
            }
        } else if (op == 4u) {
            size_t n = 0u;
            uint8_t *c = sb_clip_blob_copy(path, (size_t)plen, &n);
            if (c) {
                assert(n >= 16u && c[0] != 0u);
                for (size_t k = 1u; k < n; k++) assert(c[k] == c[0]);
                free(c);
            }
        } else if (op == 5u) {
            uint64_t seq = sb_clip_blob_put_seq(path, (size_t)plen);
            if (seq != 0u) (void)sb_clip_blob_mark_persisted(path, (size_t)plen, seq);
        } else if (op == 6u) {
            if ((i & 7u) == 0u) (void)sb_clip_blob_trim_persisted();
            else (void)sb_clip_blob_remove(path, (size_t)plen);
        } else {
            if ((i & 63u) == 0u) sb_clip_blob_clear();
        }
    }
    return NULL;
}

static void test_concurrent_stress(void) {
    reset_cache(false);
    pthread_t th[4];
    for (uintptr_t i = 0u; i < 4u; i++) {
        assert(pthread_create(&th[i], NULL, stress_worker, (void *)(i + 1u)) == 0);
    }
    for (size_t i = 0u; i < 4u; i++) {
        assert(pthread_join(th[i], NULL) == 0);
    }
    sb_clip_blob_clear();
    assert(g_cbm_total_bytes == 0u);
}

#ifdef __APPLE__
static double current_phys_footprint_mib(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    kern_return_t kr = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
    assert(kr == KERN_SUCCESS);
    return (double)info.phys_footprint / (1024.0 * 1024.0);
}

static void run_footprint_probe(void) {
    g_cbm_test_on_wipe = NULL;
    sb_clip_blob_clear();
    const size_t len = 6u * 1024u * 1024u;
    uint8_t *src = (uint8_t *)malloc(len);
    assert(src != NULL);
    memset(src, 0x6B, len);
    double before = current_phys_footprint_mib();
    char path[128];
    for (unsigned i = 0u; i < 10u; i++) {
        snprintf(path, sizeof(path), "/tmp/sb-test/clip-images/fp-%u.png", i);
        assert(sb_clip_blob_put_persisted(path, strlen(path), src, len));
    }
    double staged = current_phys_footprint_mib();
    size_t trimmed = sb_clip_blob_trim_persisted();
    assert(trimmed == 10u);
    double after = current_phys_footprint_mib();
    free(src);
    printf("footprint_mib: before=%.2f staged=%.2f after_trim=%.2f\n", before, staged, after);
}
#endif

int main(int argc, char **argv) {
#ifdef __APPLE__
    if (argc == 2 && strcmp(argv[1], "--footprint") == 0) {
        run_footprint_probe();
        return 0;
    }
#else
    (void)argc;
    (void)argv;
#endif
    test_retain_share_and_wipe_on_final_release();
    test_same_path_replacement_and_clear();
    test_eviction_slot_and_byte_caps();
    test_mmap_threshold();
    test_persisted_tracking_and_trim();
    test_abi_subops();
    test_concurrent_stress();
    printf("clip_blob_mem_test: OK\n");
    return 0;
}