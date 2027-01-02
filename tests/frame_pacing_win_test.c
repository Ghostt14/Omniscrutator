// clang -std=c23 -O2 -Wall -Wextra -Werror tests/frame_pacing_win_test.c -o frame_pacing_win_test.exe
// Headless regression tests for Windows DXGI frame-latency semaphore accounting, stall recovery,
// <120 Hz waitable-swapchain EV_TICK gating, and present-stage diagnostic formatting.
// Zero visible windows, zero GPU devices, zero real input, zero clipboard, zero registry, zero network.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../libs/ui/win/frame_pacing_win.h"

static double now_ms(void) {
    static LARGE_INTEGER fq = { 0 };
    if (fq.QuadPart == 0) (void)QueryPerformanceFrequency(&fq);
    LARGE_INTEGER c = { 0 };
    (void)QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)fq.QuadPart;
}

static HANDLE make_sem(LONG initial, LONG max_count) {
    HANDLE h = CreateSemaphoreW(NULL, initial, max_count, NULL);
    assert(h != NULL);
    return h;
}

static void test_balanced_acquire_and_present(void) {
    UiFrameLatency fl = { 0 };
    uint32_t drained = 99u;
    assert(ui_fl_acquire(&fl, 50u, &drained) == UI_FRAME_WAIT_NONE);
    assert(drained == 0u);

    ui_fl_bind(&fl, make_sem(1, 128));
    for (int i = 0; i < 4; i++) {
        assert(ui_fl_acquire(&fl, 50u, &drained) == UI_FRAME_WAIT_SIGNALED);
        assert(fl.ready && !fl.stalled && drained == 0u);
        // Re-acquiring while already holding the token must not wait or consume again.
        assert(ui_fl_acquire(&fl, 50u, &drained) == UI_FRAME_WAIT_READY);
        assert(fl.ready && drained == 0u);
        assert(WaitForSingleObject(fl.handle, 0u) == WAIT_TIMEOUT);

        ui_fl_after_present(&fl, S_OK);
        assert(!fl.ready && fl.unwaited == 0u);
        assert(ReleaseSemaphore(fl.handle, 1, NULL));
    }
    assert(fl.timeouts == 0u && fl.stalled_skips == 0u && fl.surplus_drained == 0u);
    ui_fl_close(&fl);
    assert(fl.handle == NULL);
}

static void test_timeout_enters_nonblocking_probe_and_recovers(void) {
    UiFrameLatency fl = { 0 };
    ui_fl_bind(&fl, make_sem(0, 128));

    uint32_t drained = 0u;
    assert(ui_fl_acquire(&fl, 20u, &drained) == UI_FRAME_WAIT_TIMEOUT);
    assert(!fl.ready && fl.stalled && fl.timeouts == 1u && fl.stalled_skips == 0u);
    ui_fl_after_present(&fl, S_OK);
    assert(fl.unwaited == 1u);

    // Subsequent calls on a stuck handle must probe with 0 ms instead of blocking 5 * 500 ms.
    double t0 = now_ms();
    for (int i = 0; i < 5; i++) {
        assert(ui_fl_acquire(&fl, 500u, &drained) == UI_FRAME_WAIT_STALLED);
        assert(!fl.ready && fl.stalled && drained == 0u);
        ui_fl_after_present(&fl, S_OK);
    }
    double elapsed = now_ms() - t0;
    assert(elapsed < 500.0);
    assert(fl.timeouts == 1u && fl.stalled_skips == 5u && fl.unwaited == 6u);

    // Once DWM signals again (1 original + 6 unwaited = 7 tokens), acquire recovers and drains all 6.
    assert(ReleaseSemaphore(fl.handle, 7, NULL));
    assert(ui_fl_acquire(&fl, 500u, &drained) == UI_FRAME_WAIT_SIGNALED);
    assert(fl.ready && !fl.stalled && drained == 6u && fl.unwaited == 0u && fl.surplus_drained == 6u);
    assert(WaitForSingleObject(fl.handle, 0u) == WAIT_TIMEOUT);

    ui_fl_close(&fl);
}

static void test_surplus_drained_via_poll_and_capped(void) {
    UiFrameLatency fl = { 0 };
    ui_fl_bind(&fl, make_sem(0, 256));

    // Simulate 70 unwaited presents after a stall.
    assert(ui_fl_acquire(&fl, 10u, NULL) == UI_FRAME_WAIT_TIMEOUT);
    for (int i = 0; i < 70; i++) {
        ui_fl_after_present(&fl, S_OK);
    }
    assert(fl.unwaited == 70u && fl.stalled);

    // Simulate DWM releasing 71 tokens and MsgWaitForMultipleObjectsEx consuming the first one.
    assert(ReleaseSemaphore(fl.handle, 71, NULL));
    assert(WaitForSingleObject(fl.handle, 0u) == WAIT_OBJECT_0);
    uint32_t d1 = ui_fl_note_ready(&fl);
    assert(fl.ready && !fl.stalled);
    assert(d1 == UI_WIN_FRAME_LATENCY_DRAIN_CAP);
    assert(fl.unwaited == 70u - UI_WIN_FRAME_LATENCY_DRAIN_CAP);

    // The next acquire (still ready) drains the remaining 6 surplus tokens.
    uint32_t d2 = 0u;
    assert(ui_fl_acquire(&fl, 50u, &d2) == UI_FRAME_WAIT_READY);
    assert(d2 == 6u && fl.unwaited == 0u && fl.surplus_drained == 70u);
    assert(WaitForSingleObject(fl.handle, 0u) == WAIT_TIMEOUT);

    ui_fl_close(&fl);
}

static void test_dropped_signal_never_starves_semaphore(void) {
    UiFrameLatency fl = { 0 };
    ui_fl_bind(&fl, make_sem(0, 128));

    // Unwaited occluded present whose driver never releases an extra semaphore token.
    assert(ui_fl_acquire(&fl, 10u, NULL) == UI_FRAME_WAIT_TIMEOUT);
    ui_fl_after_present(&fl, DXGI_STATUS_OCCLUDED);
    assert(fl.unwaited == 1u);

    // Normal 1-token-per-present signaling resumes; drain must never consume our own token.
    for (int i = 0; i < 5; i++) {
        assert(ReleaseSemaphore(fl.handle, 1, NULL));
        uint32_t drained = 99u;
        assert(ui_fl_acquire(&fl, 50u, &drained) == UI_FRAME_WAIT_SIGNALED);
        assert(fl.ready && !fl.stalled && drained == 0u && fl.unwaited == 1u);
        ui_fl_after_present(&fl, S_OK);
        assert(!fl.ready);
    }
    assert(fl.timeouts == 1u && fl.surplus_drained == 0u);
    ui_fl_close(&fl);
}

static void test_try_acquire_and_zero_timeout_do_not_stall(void) {
    UiFrameLatency fl = { 0 };
    ui_fl_bind(&fl, make_sem(0, 64));

    uint32_t drained = 99u;
    assert(!ui_fl_try_acquire(&fl, &drained));
    assert(!fl.ready && !fl.stalled && fl.timeouts == 0u && drained == 0u);

    assert(ui_fl_acquire(&fl, 0u, &drained) == UI_FRAME_WAIT_TIMEOUT);
    assert(!fl.ready && !fl.stalled && fl.timeouts == 0u);

    // Enter stalled state with 2 unwaited presents, then recover via ui_fl_try_acquire.
    assert(ui_fl_acquire(&fl, 10u, NULL) == UI_FRAME_WAIT_TIMEOUT);
    ui_fl_after_present(&fl, S_OK);
    ui_fl_after_present(&fl, S_OK);
    assert(ReleaseSemaphore(fl.handle, 3, NULL));
    assert(ui_fl_try_acquire(&fl, &drained));
    assert(fl.ready && !fl.stalled && drained == 2u && fl.unwaited == 0u);
    // Already ready -> try_acquire returns false without touching semaphore.
    assert(!ui_fl_try_acquire(&fl, &drained));
    assert(WaitForSingleObject(fl.handle, 0u) == WAIT_TIMEOUT);

    ui_fl_close(&fl);
}

static void test_present_errors_and_device_loss(void) {
    UiFrameLatency fl = { 0 };
    ui_fl_bind(&fl, make_sem(1, 16));

    assert(ui_fl_acquire(&fl, 50u, NULL) == UI_FRAME_WAIT_SIGNALED);
    ui_fl_after_present(&fl, E_FAIL);
    assert(fl.ready && fl.unwaited == 0u);

    ui_fl_after_present(&fl, DXGI_ERROR_DEVICE_REMOVED);
    assert(!fl.ready && !fl.stalled && fl.unwaited == 0u);

    assert(ui_fl_acquire(&fl, 10u, NULL) == UI_FRAME_WAIT_TIMEOUT);
    ui_fl_after_present(&fl, S_OK);
    assert(fl.stalled && fl.unwaited == 1u);
    ui_fl_after_present(&fl, DXGI_ERROR_DEVICE_RESET);
    assert(!fl.ready && !fl.stalled && fl.unwaited == 0u);

    ui_fl_close(&fl);
}

static void test_tick_gating_60hz_and_fallback(void) {
    const uint64_t t0 = 1000000000uLL;
    const uint64_t next_120 = t0 + UI_WIN_TICK_NS;
    const uint64_t fallback = t0 + UI_WIN_FRAME_LATENCY_POLL_CAP_NS;

    // Not animating -> never tick.
    assert(!ui_win_should_emit_tick(false, true, false, fallback + 1u, next_120, fallback));

    // 60 Hz (16.67 ms): while waitable swapchain is unsignaled, 8 ms hires_timer wakes must NOT
    // emit a premature EV_TICK before VSync.
    assert(!ui_win_should_emit_tick(true, false, true, t0 + 8500000uLL, next_120, fallback));
    assert(!ui_win_should_emit_tick(true, false, true, t0 + 16000000uLL, next_120, fallback));
    assert(!ui_win_should_emit_tick(true, false, true, fallback - 1uLL, next_120, fallback));

    // VSync wakeup emits immediately at both 360 Hz and 60 Hz.
    assert(ui_win_should_emit_tick(true, true, false, t0 + 2778000uLL, next_120, fallback));
    assert(ui_win_should_emit_tick(true, true, false, t0 + 16667000uLL, next_120, fallback));

    // Occluded/stalled waitable swapchain still emits a bounded fallback tick at 50 ms.
    assert(ui_win_should_emit_tick(true, false, true, fallback, next_120, fallback));

    // Without a pending waitable swapchain (non-waitable, hidden, or token already ready),
    // keep the ~120 Hz TICK_NS fallback.
    assert(!ui_win_should_emit_tick(true, false, false, next_120 - 1uLL, next_120, fallback));
    assert(ui_win_should_emit_tick(true, false, false, next_120, next_120, fallback));
}

static void test_format_frame_stats(void) {
    char buf[256];
    UiWinFrameStats st = { 0 };
    assert(ui_win_format_frame_stats(NULL, buf, sizeof(buf)) == 0u);
    assert(ui_win_format_frame_stats(&st, buf, sizeof(buf)) == 0u);

    st = (UiWinFrameStats){
        .valid = true,
        .warp = false,
        .has_in_flight = true,
        .wait_result = UI_FRAME_WAIT_TIMEOUT,
        .unwaited = 2u,
        .in_flight = 3u,
        .present_hr = (uint32_t)DXGI_STATUS_OCCLUDED,
        .total_us = 101234uLL,
        .shape_us = 180uLL,
        .wait_us = 100120uLL,
        .fence_us = 4uLL,
        .record_us = 95uLL,
        .present_us = 410uLL,
        .timeouts = 1uLL,
        .stalled_skips = 0uLL,
        .surplus_drained = 4uLL,
    };
    assert(ui_win_format_frame_stats(&st, NULL, sizeof(buf)) == 0u);
    assert(ui_win_format_frame_stats(&st, buf, 0u) == 0u);

    uint64_t n = ui_win_format_frame_stats(&st, buf, sizeof(buf));
    assert(n == strlen(buf) && n > 0u);
    assert(strstr(buf, "total=101234us") != NULL);
    assert(strstr(buf, "wait=100120us(timeout)") != NULL);
    assert(strstr(buf, "shape=180us") != NULL);
    assert(strstr(buf, "fence=4us") != NULL);
    assert(strstr(buf, "present=410us") != NULL);
    assert(strstr(buf, "timeouts=1 skipped=0 drained=4 unwaited=2 warp=0") != NULL);
    assert(strstr(buf, "in_flight=3") != NULL);
    assert(strstr(buf, "hr=0x087a0001") != NULL);

    // Truncation stays NUL-terminated and returns exact byte length <= cap - 1.
    char tiny[24];
    memset(tiny, 'X', sizeof(tiny));
    uint64_t tn = ui_win_format_frame_stats(&st, tiny, sizeof(tiny));
    assert(tn == sizeof(tiny) - 1u);
    assert(tiny[sizeof(tiny) - 1u] == '\0');
    assert(strlen(tiny) == tn);

    char one[1] = { 'X' };
    assert(ui_win_format_frame_stats(&st, one, 1u) == 0u);
    assert(one[0] == '\0');
}

int main(void) {
    test_balanced_acquire_and_present();
    test_timeout_enters_nonblocking_probe_and_recovers();
    test_surplus_drained_via_poll_and_capped();
    test_dropped_signal_never_starves_semaphore();
    test_try_acquire_and_zero_timeout_do_not_stall();
    test_present_errors_and_device_loss();
    test_tick_gating_60hz_and_fallback();
    test_format_frame_stats();
    printf("frame_pacing_win_test: all 8 tests passed\n");
    return 0;
}
