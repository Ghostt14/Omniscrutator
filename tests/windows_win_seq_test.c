// clang -std=c23 -O2 -Wall -Wextra -Werror tests/windows_win_seq_test.c -o .build/windows_win_seq_test
// Pure unit tests for per-window frame placement sequencing (issue #680).
// No Win32, desktop or live windows.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../libs/switchblade_host/win/windows_win_seq.h"

static void test_delayed_restore_superseded_by_direct_snap(void) {
    WmSeqTable t = { 0 };
    const uint64_t hwnd = 0x10042u;
    int32_t last_x = -1;

    // Left Half on a maximized window launches a restore worker with seq1, then pauses after restore.
    uint64_t seq_left = wm_seq_next(&t, hwnd);
    assert(seq_left != 0u);
    assert(wm_seq_is_current(&t, hwnd, seq_left));

    // Right Half arrives on the UI thread once restored, posts directly, and releases its slot.
    uint64_t seq_right = wm_seq_next(&t, hwnd);
    assert(seq_right > seq_left);
    assert(wm_seq_is_current(&t, hwnd, seq_right));
    last_x = 960;
    wm_seq_release(&t, hwnd, seq_right);

    // Delayed Left Half worker resumes and must not overwrite Right Half.
    assert(!wm_seq_is_current(&t, hwnd, seq_left));
    if (wm_seq_is_current(&t, hwnd, seq_left)) last_x = 0;
    wm_seq_release(&t, hwnd, seq_left);
    assert(last_x == 960);

    // Reverse order: Right Half delayed, Left Half wins.
    uint64_t seq_r2 = wm_seq_next(&t, hwnd);
    uint64_t seq_l2 = wm_seq_next(&t, hwnd);
    assert(seq_l2 > seq_r2);
    last_x = 0;
    wm_seq_release(&t, hwnd, seq_l2);
    assert(!wm_seq_is_current(&t, hwnd, seq_r2));
    assert(last_x == 0);
}

static void test_two_overlapping_restore_workers(void) {
    WmSeqTable t = { 0 };
    const uint64_t hwnd = 0x20010u;

    uint64_t s1 = wm_seq_next(&t, hwnd);
    uint64_t s2 = wm_seq_next(&t, hwnd);
    assert(!wm_seq_is_current(&t, hwnd, s1));
    assert(wm_seq_is_current(&t, hwnd, s2));

    // Stale worker releasing its token must not clear the newer worker's slot.
    wm_seq_release(&t, hwnd, s1);
    assert(wm_seq_is_current(&t, hwnd, s2));

    // Newer worker completes and clears its slot; a third command gets a fresh token.
    wm_seq_release(&t, hwnd, s2);
    assert(!wm_seq_is_current(&t, hwnd, s2));
    uint64_t s3 = wm_seq_next(&t, hwnd);
    assert(s3 > s2 && wm_seq_is_current(&t, hwnd, s3));
    assert(!wm_seq_is_current(&t, hwnd, s1));
}

static void test_single_restore_and_distinct_windows(void) {
    WmSeqTable t = { 0 };
    const uint64_t w1 = 0x1111u;
    const uint64_t w2 = 0x2222u;

    uint64_t s1 = wm_seq_next(&t, w1);
    // Many completed direct snaps on other windows must not evict w1's in-flight worker.
    for (uint64_t i = 0u; i < WM_SEQ_SLOTS * 4u; i++) {
        uint64_t other = 0x10000u + i;
        uint64_t so = wm_seq_next(&t, other);
        assert(wm_seq_is_current(&t, other, so));
        wm_seq_release(&t, other, so);
    }
    uint64_t s2 = wm_seq_next(&t, w2);
    assert(wm_seq_is_current(&t, w1, s1));
    assert(wm_seq_is_current(&t, w2, s2));

    wm_seq_release(&t, w1, s1);
    assert(!wm_seq_is_current(&t, w1, s1));
    assert(wm_seq_is_current(&t, w2, s2));
}

static void test_full_table_evicts_oldest_and_fails_closed(void) {
    WmSeqTable t = { 0 };
    uint64_t seqs[WM_SEQ_SLOTS];
    for (size_t i = 0u; i < WM_SEQ_SLOTS; i++) {
        seqs[i] = wm_seq_next(&t, 0x3000u + (uint64_t)i);
    }
    // Refresh the first window so slot 1 (0x3001) becomes the oldest.
    seqs[0] = wm_seq_next(&t, 0x3000u);

    uint64_t extra = wm_seq_next(&t, 0x9999u);
    assert(wm_seq_is_current(&t, 0x9999u, extra));
    assert(wm_seq_is_current(&t, 0x3000u, seqs[0]));
    assert(!wm_seq_is_current(&t, 0x3001u, seqs[1]));
    for (size_t i = 2u; i < WM_SEQ_SLOTS; i++) {
        assert(wm_seq_is_current(&t, 0x3000u + (uint64_t)i, seqs[i]));
    }
}

static void test_invalid_inputs_and_wrap(void) {
    WmSeqTable t = { 0 };
    assert(wm_seq_next(NULL, 1u) == 0u);
    assert(wm_seq_next(&t, 0u) == 0u);
    assert(!wm_seq_is_current(NULL, 1u, 1u));
    assert(!wm_seq_is_current(&t, 0u, 1u));
    assert(!wm_seq_is_current(&t, 1u, 0u));
    wm_seq_release(NULL, 1u, 1u);
    wm_seq_release(&t, 0u, 1u);
    wm_seq_release(&t, 1u, 0u);

    t.next_seq = UINT64_MAX;
    uint64_t s = wm_seq_next(&t, 0x42u);
    assert(s == 1u && wm_seq_is_current(&t, 0x42u, s));
}

static void test_scan_seq_supersedes_and_wraps(void) {
    uint64_t latest = 0u;
    assert(wm_scan_seq_next(NULL) == 0u);
    assert(!wm_scan_seq_is_current(0u, 0u));
    assert(!wm_scan_seq_is_current(1u, 0u));
    assert(wm_scan_seq_tag(0u) == 0);

    // Overlapping scans: s2 supersedes s1 whether s1 completes before or after s2 stores.
    const char *slot = "init";
    uint64_t s1 = wm_scan_seq_next(&latest);
    assert(s1 == 1u && wm_scan_seq_is_current(latest, s1));
    uint64_t s2 = wm_scan_seq_next(&latest);
    assert(s2 == 2u && !wm_scan_seq_is_current(latest, s1) && wm_scan_seq_is_current(latest, s2));
    if (wm_scan_seq_is_current(latest, s1)) slot = "stale_before";
    assert(slot[0] == 'i');
    if (wm_scan_seq_is_current(latest, s2)) slot = "fresh_s2";
    if (wm_scan_seq_is_current(latest, s1)) slot = "stale_after";
    assert(slot[0] == 'f');

    // A later Close/Quit mutation snapshot supersedes an in-flight request.
    uint64_t s3 = wm_scan_seq_next(&latest);
    assert(s3 == 3u && !wm_scan_seq_is_current(latest, s2) && wm_scan_seq_is_current(latest, s3));

    // Positive int32_t tag mapping wraps across INT32_MAX without returning 0 or negative values.
    assert(wm_scan_seq_tag(1u) == 1);
    assert(wm_scan_seq_tag(2u) == 2);
    assert(wm_scan_seq_tag(WM_SCAN_SEQ_TAG_MAX) == INT32_MAX);
    assert(wm_scan_seq_tag(WM_SCAN_SEQ_TAG_MAX + 1u) == 1);
    assert(wm_scan_seq_tag(WM_SCAN_SEQ_TAG_MAX + 2u) == 2);
    assert(wm_scan_seq_tag(2uLL * WM_SCAN_SEQ_TAG_MAX) == INT32_MAX);
    assert(wm_scan_seq_tag(2uLL * WM_SCAN_SEQ_TAG_MAX + 1u) == 1);
    assert(wm_scan_seq_tag(UINT64_MAX) == 3);

    latest = UINT64_MAX;
    uint64_t wrapped = wm_scan_seq_next(&latest);
    assert(wrapped == 1u && wm_scan_seq_is_current(latest, wrapped));
}

static void test_scan_state_tentative_mutation_and_slot_finish(void) {
    WmScanState s = { 0 };
    char buf[16] = { 0 };
    size_t buf_len = 0u;

    // Null and zero-seq guards fail closed without mutating state.
    assert(wm_scan_peek_next(NULL) == 0u);
    wm_scan_commit_request(NULL, 1u, 0x10u, 1u);
    wm_scan_commit_request(&s, 0u, 0x10u, 1u);
    assert(s.seq == 0u && !s.in_flight && s.fg_hwnd == 0u && s.fg_pid == 0u);
    assert(wm_scan_begin_mutation(NULL, NULL, NULL) == 0u);
    assert(!wm_scan_finish(NULL, 1u) && !wm_scan_finish(&s, 0u));
    assert(!wm_scan_slot_finish(&s, 1u, NULL, sizeof(buf), &buf_len, "x", 1u));
    assert(!wm_scan_slot_finish(&s, 1u, buf, 0u, &buf_len, "x", 1u));
    assert(!wm_scan_slot_finish(&s, 1u, buf, sizeof(buf), NULL, "x", 1u));

    // Seed slot with a completed scan 1, then start in-flight request 2 with captured foreground.
    uint64_t s1 = wm_scan_peek_next(&s);
    assert(s1 == 1u && s.seq == 0u);
    wm_scan_commit_request(&s, s1, 0x111u, 11u);
    assert(wm_scan_slot_finish(&s, s1, buf, sizeof(buf), &buf_len, "WINS_V1\n", 8u) == 1);
    assert(buf_len == 8u && strcmp(buf, "WINS_V1\n") == 0);
    assert(!s.in_flight && s.fg_hwnd == 0u && s.fg_pid == 0u);

    uint64_t s2 = wm_scan_peek_next(&s);
    assert(s2 == 2u);
    wm_scan_commit_request(&s, s2, 0x222u, 22u);
    assert(s.seq == 2u && s.in_flight && s.fg_hwnd == 0x222u && s.fg_pid == 22u);

    // Failed CreateThread peeks tentative seq 3 and never commits: s2 and its foreground survive.
    uint64_t failed = wm_scan_peek_next(&s);
    assert(failed == 3u && s.seq == 2u && wm_scan_seq_is_current(s.seq, s2));
    assert(s.in_flight && s.fg_hwnd == 0x222u && s.fg_pid == 22u);

    // Mutation superseding in-flight s2 inherits s2's captured foreground (and chains to s4).
    uint64_t fg = 0u;
    uint32_t pid = 0u;
    uint64_t s3 = wm_scan_begin_mutation(&s, &fg, &pid);
    assert(s3 == 3u && fg == 0x222u && pid == 22u && s.in_flight);
    // Stale s2 finishing (valid or failed) must not overwrite/clear buf or drop s3's foreground.
    assert(wm_scan_slot_finish(&s, s2, buf, sizeof(buf), &buf_len, "stale", 5u) == 0);
    assert(wm_scan_slot_finish(&s, s2, buf, sizeof(buf), &buf_len, NULL, 0u) == 0);
    assert(buf_len == 8u && strcmp(buf, "WINS_V1\n") == 0);
    assert(s.in_flight && s.fg_hwnd == 0x222u && s.fg_pid == 22u);

    fg = 0u;
    pid = 0u;
    uint64_t s4 = wm_scan_begin_mutation(&s, &fg, &pid);
    assert(s4 == 4u && fg == 0x222u && pid == 22u);

    // Explicit foreground on a mutation overrides the inherited snapshot.
    fg = 0x333u;
    pid = 33u;
    uint64_t s5 = wm_scan_begin_mutation(&s, &fg, &pid);
    assert(s5 == 5u && fg == 0x333u && pid == 33u && s.fg_hwnd == 0x333u && s.fg_pid == 33u);

    // Exact cap - 1 boundary stores cleanly and clears in-flight state.
    const char *exact = "0123456789abcde";
    assert(wm_scan_slot_finish(&s, s5, buf, sizeof(buf), &buf_len, exact, 15u) == 1);
    assert(buf_len == 15u && strcmp(buf, exact) == 0 && !s.in_flight && s.fg_hwnd == 0u);

    // Mutation after completion does not resurrect the completed scan's foreground.
    fg = 0u;
    pid = 0u;
    uint64_t s6 = wm_scan_begin_mutation(&s, &fg, &pid);
    assert(s6 == 6u && fg == 0u && pid == 0u);

    // Current scan allocation/encode/capacity failures clear stale bytes and still signal notify.
    assert(wm_scan_slot_finish(&s, s6, buf, sizeof(buf), &buf_len, NULL, 0u) == 1);
    assert(buf_len == 0u && buf[0] == '\0' && !s.in_flight);

    uint64_t s7 = wm_scan_peek_next(&s);
    wm_scan_commit_request(&s, s7, 0x444u, 44u);
    assert(wm_scan_slot_finish(&s, s7, buf, sizeof(buf), &buf_len, "WINS_V1\n", 8u) == 1);
    uint64_t s8 = wm_scan_peek_next(&s);
    wm_scan_commit_request(&s, s8, 0x444u, 44u);
    assert(wm_scan_slot_finish(&s, s8, buf, sizeof(buf), &buf_len, "WINS_V1\n", 0u) == 1);
    assert(buf_len == 0u && buf[0] == '\0' && !s.in_flight && s.fg_hwnd == 0u);

    uint64_t s9 = wm_scan_peek_next(&s);
    wm_scan_commit_request(&s, s9, 0x444u, 44u);
    assert(wm_scan_slot_finish(&s, s9, buf, sizeof(buf), &buf_len, "WINS_V1\n", 8u) == 1);
    uint64_t s10 = wm_scan_peek_next(&s);
    wm_scan_commit_request(&s, s10, 0x444u, 44u);
    assert(wm_scan_slot_finish(&s, s10, buf, sizeof(buf), &buf_len, "0123456789abcdef", 16u) == 1);
    assert(buf_len == 0u && buf[0] == '\0' && !s.in_flight && s.fg_hwnd == 0u);

    // Peek wraps across UINT64_MAX to 1 without mutating s.seq.
    s.seq = UINT64_MAX;
    assert(wm_scan_peek_next(&s) == 1u && s.seq == UINT64_MAX);
}

int main(void) {
    test_delayed_restore_superseded_by_direct_snap();
    test_two_overlapping_restore_workers();
    test_single_restore_and_distinct_windows();
    test_full_table_evicts_oldest_and_fails_closed();
    test_invalid_inputs_and_wrap();
    test_scan_seq_supersedes_and_wraps();
    test_scan_state_tentative_mutation_and_slot_finish();
    printf("windows_win_seq_test: ok\n");
    return 0;
}
