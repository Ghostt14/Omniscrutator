// Per-window monotonic sequence tracker for Windows frame placement (windows_win.c).
// No Win32 headers, so tests/windows_win_seq_test.c can compile and run on any host.
// Callers synchronize all accesses with an external lock (g_wm_frame_lock in windows_win.c).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WM_SEQ_SLOTS 32u

typedef struct {
    uint64_t key;
    uint64_t seq;
} WmSeqSlot;

typedef struct {
    uint64_t  next_seq;
    WmSeqSlot slots[WM_SEQ_SLOTS];
} WmSeqTable;

// Assign a fresh, strictly non-zero sequence number for `key`, superseding any older in-flight
// command for the same window. Reuses an empty slot, or evicts the oldest entry when full so an
// evicted worker fails closed instead of overwriting newer state.
static inline uint64_t wm_seq_next(WmSeqTable *t, uint64_t key) {
    if (!t || key == 0u) return 0u;
    uint64_t seq = ++t->next_seq;
    if (seq == 0u) seq = ++t->next_seq;
    size_t empty = WM_SEQ_SLOTS;
    size_t oldest = 0u;
    for (size_t i = 0u; i < WM_SEQ_SLOTS; i++) {
        if (t->slots[i].key == key) {
            t->slots[i].seq = seq;
            return seq;
        }
        if (t->slots[i].key == 0u) {
            if (empty == WM_SEQ_SLOTS) empty = i;
        } else if (t->slots[oldest].key == 0u || t->slots[i].seq < t->slots[oldest].seq) {
            oldest = i;
        }
    }
    size_t dst = empty < WM_SEQ_SLOTS ? empty : oldest;
    t->slots[dst].key = key;
    t->slots[dst].seq = seq;
    return seq;
}

// True only while `seq` is still the latest active command registered for `key`.
static inline int wm_seq_is_current(const WmSeqTable *t, uint64_t key, uint64_t seq) {
    if (!t || key == 0u || seq == 0u) return 0;
    for (size_t i = 0u; i < WM_SEQ_SLOTS; i++) {
        if (t->slots[i].key == key) return t->slots[i].seq == seq ? 1 : 0;
    }
    return 0;
}

// Clear `key`'s slot once `seq` finishes, leaving a newer command's slot intact. Because
// `next_seq` never resets and missing slots fail closed, any older worker still sees itself stale.
static inline void wm_seq_release(WmSeqTable *t, uint64_t key, uint64_t seq) {
    if (!t || key == 0u || seq == 0u) return;
    for (size_t i = 0u; i < WM_SEQ_SLOTS; i++) {
        if (t->slots[i].key == key) {
            if (t->slots[i].seq == seq) {
                t->slots[i].key = 0u;
                t->slots[i].seq = 0u;
            }
            return;
        }
    }
}

// Monotonic sequence and in-flight foreground tracker for the WINS_V1 snapshot slot (windows_win.c).
// Callers synchronize all accesses with an external lock (g_wins_lock in windows_win.c).
#define WM_SCAN_SEQ_TAG_MAX 0x7FFFFFFFuLL

typedef struct {
    uint64_t seq;
    uint64_t fg_hwnd;
    uint32_t fg_pid;
    int      in_flight;
} WmScanState;

static inline uint64_t wm_scan_seq_next(uint64_t *latest_seq) {
    if (!latest_seq) return 0u;
    uint64_t seq = ++(*latest_seq);
    if (seq == 0u) seq = ++(*latest_seq);
    return seq;
}

static inline int wm_scan_seq_is_current(uint64_t latest_seq, uint64_t seq) {
    return (seq != 0u && seq == latest_seq) ? 1 : 0;
}

// Compute the next non-zero scan sequence without publishing it, so a caller can spawn its worker
// under the slot lock and leave the prior sequence intact if thread creation fails.
static inline uint64_t wm_scan_peek_next(const WmScanState *s) {
    if (!s) return 0u;
    uint64_t seq = s->seq;
    return wm_scan_seq_next(&seq);
}

// Publish a tentatively assigned request sequence and its UI-thread-captured foreground snapshot.
static inline void wm_scan_commit_request(WmScanState *s, uint64_t seq,
                                          uint64_t fg_hwnd, uint32_t fg_pid) {
    if (!s || seq == 0u) return;
    s->seq = seq;
    s->fg_hwnd = fg_hwnd;
    s->fg_pid = fg_pid;
    s->in_flight = 1;
}

// Advance the sequence for a mutation-triggered snapshot (Close/Quit/Minimize). When it passes no
// foreground snapshot of its own and supersedes an in-flight scan, carry forward that scan's
// captured foreground so the UI-thread snapshot is not lost.
static inline uint64_t wm_scan_begin_mutation(WmScanState *s,
                                              uint64_t *io_fg_hwnd, uint32_t *io_fg_pid) {
    if (!s) return 0u;
    uint64_t fg_hwnd = io_fg_hwnd ? *io_fg_hwnd : 0u;
    uint32_t fg_pid = io_fg_pid ? *io_fg_pid : 0u;
    if (fg_hwnd == 0u && s->in_flight) {
        fg_hwnd = s->fg_hwnd;
        fg_pid = s->fg_pid;
    }
    uint64_t seq = wm_scan_seq_next(&s->seq);
    s->fg_hwnd = fg_hwnd;
    s->fg_pid = fg_pid;
    s->in_flight = 1;
    if (io_fg_hwnd) *io_fg_hwnd = fg_hwnd;
    if (io_fg_pid) *io_fg_pid = fg_pid;
    return seq;
}

// Complete `seq` if it is still current, clearing the in-flight foreground snapshot. Returns 1 when
// `seq` owns the slot and should publish (or clear on failure) and notify, or 0 if superseded.
static inline int wm_scan_finish(WmScanState *s, uint64_t seq) {
    if (!s || !wm_scan_seq_is_current(s->seq, seq)) return 0;
    s->fg_hwnd = 0u;
    s->fg_pid = 0u;
    s->in_flight = 0;
    return 1;
}

// Finish `seq` and update the caller's NUL-terminated snapshot buffer under its lock. When `seq` is
// current and `payload` is invalid (NULL, empty, or does not fit with a NUL terminator), clears the
// buffer so a failed scan never serves stale bytes, while still returning 1 so the caller notifies
// the UI to unblock. Returns 0 without touching the buffer when `seq` is superseded.
static inline int wm_scan_slot_finish(WmScanState *s, uint64_t seq,
                                      char *buf, size_t cap, size_t *io_len,
                                      const char *payload, size_t len) {
    if (!buf || cap == 0u || !io_len) return 0;
    if (!wm_scan_finish(s, seq)) return 0;
    if (payload != NULL && len > 0u && len < cap) {
        memcpy(buf, payload, len);
        buf[len] = '\0';
        *io_len = len;
    } else {
        buf[0] = '\0';
        *io_len = 0u;
    }
    return 1;
}

// Map a non-zero 64-bit scan sequence into a positive int32_t HostEvent.b tag (1..=INT32_MAX)
// without returning 0 (reserved for rejected/unsupported requests) or a negative value.
static inline int32_t wm_scan_seq_tag(uint64_t seq) {
    if (seq == 0u) return 0;
    return (int32_t)(((seq - 1u) % WM_SCAN_SEQ_TAG_MAX) + 1u);
}
