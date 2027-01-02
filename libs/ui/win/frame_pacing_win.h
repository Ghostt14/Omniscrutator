// Shared Windows frame-latency semaphore accounting, waitable-swapchain tick gating, and
// per-frame present-stage diagnostic formatting for libs/ui/win/{d3d12_win,shell_win}.c.
// Kept self-contained over <windows.h> so tests/frame_pacing_win_test.c can exercise it
// headlessly with real Win32 semaphores and zero visible windows or GPU devices.
#ifndef BLOOD_UI_WIN_FRAME_PACING_H
#define BLOOD_UI_WIN_FRAME_PACING_H

#include <windows.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define UI_WIN_TICK_NS                   8333333uLL           // ~120 Hz fallback pacing without waitable swapchain
#define UI_WIN_FRAME_LATENCY_POLL_CAP_MS 50u                  // Bounds waitable-swapchain wait / fallback tick if occluded
#define UI_WIN_FRAME_LATENCY_POLL_CAP_NS (50uLL * 1000000uLL)
#define UI_WIN_FRAME_LATENCY_DRAIN_CAP   64u                  // Max surplus tokens drained per acquire

typedef enum UiFrameWaitResult {
    UI_FRAME_WAIT_NONE = 0, // No waitable handle or offscreen frame
    UI_FRAME_WAIT_READY,    // Token already acquired (e.g. by poll's MsgWaitForMultipleObjectsEx)
    UI_FRAME_WAIT_SIGNALED, // WaitForSingleObject consumed a token (WAIT_OBJECT_0)
    UI_FRAME_WAIT_TIMEOUT,  // Blocking wait timed out; entered non-blocking probe mode
    UI_FRAME_WAIT_STALLED,  // Non-blocking 0 ms probe while stalled stayed unsignaled
    UI_FRAME_WAIT_FAILED,   // WaitForSingleObject returned WAIT_FAILED or unexpected status
} UiFrameWaitResult;

static inline const char *ui_frame_wait_result_name(UiFrameWaitResult r) {
    switch (r) {
        case UI_FRAME_WAIT_NONE:     return "none";
        case UI_FRAME_WAIT_READY:    return "ready";
        case UI_FRAME_WAIT_SIGNALED: return "ok";
        case UI_FRAME_WAIT_TIMEOUT:  return "timeout";
        case UI_FRAME_WAIT_STALLED:  return "stalled";
        case UI_FRAME_WAIT_FAILED:   return "failed";
    }
    return "unknown";
}

// Tracks a DXGI frame-latency waitable object configured with SetMaximumFrameLatency(1).
// DXGI's waitable object is a counting semaphore: calling Present() after a WAIT_TIMEOUT
// without consuming a token permanently adds +1 to its count once DWM completes that frame.
// Recording `unwaited` presents and draining surplus tokens non-blockingly only while `ready`
// is true restores MaxFrameLatency=1 without ever starving the semaphore if a driver omits a
// signal (for example on DXGI_STATUS_OCCLUDED).
typedef struct UiFrameLatency {
    HANDLE   handle;
    bool     ready;
    bool     stalled;
    uint32_t unwaited;
    uint64_t timeouts;
    uint64_t stalled_skips;
    uint64_t surplus_drained;
} UiFrameLatency;

static inline void ui_fl_close(UiFrameLatency *fl) {
    if (!fl) return;
    if (fl->handle) {
        CloseHandle(fl->handle);
        fl->handle = NULL;
    }
    fl->ready = false;
    fl->stalled = false;
    fl->unwaited = 0u;
}

static inline void ui_fl_bind(UiFrameLatency *fl, HANDLE h) {
    if (!fl) return;
    ui_fl_close(fl);
    if (h != NULL && h != INVALID_HANDLE_VALUE) {
        fl->handle = h;
    }
}

static inline uint32_t ui_fl_drain_surplus(UiFrameLatency *fl) {
    if (!fl || !fl->handle || !fl->ready || fl->unwaited == 0u) return 0u;
    uint32_t drained = 0u;
    while (fl->unwaited > 0u && drained < UI_WIN_FRAME_LATENCY_DRAIN_CAP) {
        if (WaitForSingleObject(fl->handle, 0u) != WAIT_OBJECT_0) break;
        fl->unwaited--;
        drained++;
    }
    fl->surplus_drained += (uint64_t)drained;
    return drained;
}

// Records a token already consumed by MsgWaitForMultipleObjectsEx or a 0 ms probe.
// Returns the number of leaked surplus tokens drained alongside it.
static inline uint32_t ui_fl_note_ready(UiFrameLatency *fl) {
    if (!fl || !fl->handle) return 0u;
    fl->ready = true;
    fl->stalled = false;
    return ui_fl_drain_surplus(fl);
}

// Non-blocking probe for poll paths (never marks the handle stalled or increments timeouts).
static inline bool ui_fl_try_acquire(UiFrameLatency *fl, uint32_t *out_drained) {
    if (out_drained) *out_drained = 0u;
    if (!fl || !fl->handle || fl->ready) return false;
    if (WaitForSingleObject(fl->handle, 0u) != WAIT_OBJECT_0) return false;
    uint32_t d = ui_fl_note_ready(fl);
    if (out_drained) *out_drained = d;
    return true;
}

// Acquires one token before submitting an onscreen frame. Once a blocking wait times out
// (occluded, unbound, or non-signaling swapchain), subsequent calls probe with 0 ms so the
// UI thread does not stall for timeout_ms on every keypress; the first WAIT_OBJECT_0 clears
// `stalled` and drains any accumulated surplus tokens.
static inline UiFrameWaitResult ui_fl_acquire(UiFrameLatency *fl, DWORD timeout_ms, uint32_t *out_drained) {
    if (out_drained) *out_drained = 0u;
    if (!fl || !fl->handle) return UI_FRAME_WAIT_NONE;
    if (fl->ready) {
        uint32_t d = ui_fl_drain_surplus(fl);
        if (out_drained) *out_drained = d;
        return UI_FRAME_WAIT_READY;
    }
    bool was_stalled = fl->stalled;
    DWORD eff_timeout = was_stalled ? 0u : timeout_ms;
    DWORD wr = WaitForSingleObject(fl->handle, eff_timeout);
    if (wr == WAIT_OBJECT_0) {
        uint32_t d = ui_fl_note_ready(fl);
        if (out_drained) *out_drained = d;
        return UI_FRAME_WAIT_SIGNALED;
    }
    if (wr == WAIT_TIMEOUT) {
        if (was_stalled) {
            fl->stalled_skips++;
            return UI_FRAME_WAIT_STALLED;
        }
        if (timeout_ms > 0u) {
            fl->stalled = true;
            fl->timeouts++;
        }
        return UI_FRAME_WAIT_TIMEOUT;
    }
    fl->stalled = true;
    return UI_FRAME_WAIT_FAILED;
}

static inline void ui_fl_after_present(UiFrameLatency *fl, HRESULT phr) {
    if (!fl || !fl->handle) return;
    if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
        fl->ready = false;
        fl->stalled = false;
        fl->unwaited = 0u;
        return;
    }
    if (SUCCEEDED(phr)) {
        if (fl->ready) {
            fl->ready = false;
        } else if (fl->unwaited < UINT32_MAX) {
            fl->unwaited++;
        }
    }
}

// Decides whether blood_ui_poll should emit an animation EV_TICK.
// While a visible window is still waiting on an unsignaled DXGI frame-latency handle, defer
// EV_TICK until that handle signals (or fallback_tick_ns expires when occluded) instead of
// firing at the 8.33 ms / 120 Hz fallback and pushing <120 Hz displays (e.g. 60 Hz) into an
// input-blind WaitForSingleObject inside ui_gpu_render on a stale encoded frame.
static inline bool ui_win_should_emit_tick(
    bool drive_ticks,
    bool frame_ready_woke,
    bool waiting_on_swapchain,
    uint64_t now_ns,
    uint64_t next_tick_ns,
    uint64_t fallback_tick_ns
) {
    if (!drive_ticks) return false;
    if (frame_ready_woke) return true;
    if (waiting_on_swapchain) return now_ns >= fallback_tick_ns;
    return now_ns >= next_tick_ns;
}

typedef struct UiWinFrameStats {
    bool              valid;
    bool              warp;
    bool              has_in_flight;
    UiFrameWaitResult wait_result;
    uint32_t          unwaited;
    uint32_t          in_flight;
    uint32_t          present_hr;
    uint64_t          total_us;
    uint64_t          shape_us;
    uint64_t          wait_us;
    uint64_t          fence_us;
    uint64_t          record_us;
    uint64_t          present_us;
    uint64_t          timeouts;
    uint64_t          stalled_skips;
    uint64_t          surplus_drained;
} UiWinFrameStats;

static inline uint64_t ui_win_format_frame_stats(const UiWinFrameStats *st, char *buf, size_t cap) {
    if (!st || !st->valid || !buf || cap == 0u) return 0u;
    int n = snprintf(
        buf, cap,
        "total=%lluus wait=%lluus(%s) shape=%lluus fence=%lluus record=%lluus present=%lluus "
        "timeouts=%llu skipped=%llu drained=%llu unwaited=%u warp=%u",
        (unsigned long long)st->total_us,
        (unsigned long long)st->wait_us,
        ui_frame_wait_result_name(st->wait_result),
        (unsigned long long)st->shape_us,
        (unsigned long long)st->fence_us,
        (unsigned long long)st->record_us,
        (unsigned long long)st->present_us,
        (unsigned long long)st->timeouts,
        (unsigned long long)st->stalled_skips,
        (unsigned long long)st->surplus_drained,
        (unsigned int)st->unwaited,
        st->warp ? 1u : 0u
    );
    if (n <= 0) {
        buf[0] = '\0';
        return 0u;
    }
    size_t len = (size_t)n < cap ? (size_t)n : (cap - 1u);
    if (st->has_in_flight && len + 1u < cap) {
        int m = snprintf(buf + len, cap - len, " in_flight=%u", (unsigned int)st->in_flight);
        if (m > 0) len += (size_t)m < (cap - len) ? (size_t)m : (cap - len - 1u);
    }
    if (st->present_hr != 0u && len + 1u < cap) {
        int m = snprintf(buf + len, cap - len, " hr=0x%08x", (unsigned int)st->present_hr);
        if (m > 0) len += (size_t)m < (cap - len) ? (size_t)m : (cap - len - 1u);
    }
    return (uint64_t)len;
}

#endif // BLOOD_UI_WIN_FRAME_PACING_H
