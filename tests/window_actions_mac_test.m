// xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//   -Ilibs/switchblade_host/mac -framework Foundation -framework ApplicationServices \
//   tests/window_actions_mac_test.m -o /tmp/test-window-actions-mac && /tmp/test-window-actions-mac
//
// Pure unit tests for macOS Switch Window action gating, exact-window mutation dispatch,
// bounded close/quit polling, AX scan ordering, and batched AX attribute decoding.
// Never issues Accessibility IPC or touches a real window.
#include "window_actions.h"
#define SB_WIN_AX_SCAN_MAC_IMPL
#include "window_ax_scan.h"
#include "switchblade_mac_util.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_wid_and_fallback_rules(void) {
    assert(!sb_win_is_real_wid(0u));
    assert(sb_win_is_real_wid(1u));
    assert(sb_win_is_real_wid(42u));
    assert(sb_win_is_real_wid(0x7FFFFFFFu));
    assert(!sb_win_is_real_wid(0x80000000u));
    assert(!sb_win_is_real_wid(0xFFFFFFFFu));
    assert(!sb_win_is_real_wid(0x10000002AuLL));

    assert(sb_win_action_allows_pid_fallback(SWITCHBLADE_WIN_OP_FOCUS));
    assert(!sb_win_action_allows_pid_fallback(SWITCHBLADE_WIN_OP_CLOSE));
    assert(!sb_win_action_allows_pid_fallback(SWITCHBLADE_WIN_OP_MINIMIZE));
    assert(!sb_win_action_allows_pid_fallback(SWITCHBLADE_WIN_OP_QUIT));

    assert(!sb_win_action_requires_exact(SWITCHBLADE_WIN_OP_FOCUS));
    assert(sb_win_action_requires_exact(SWITCHBLADE_WIN_OP_CLOSE));
    assert(sb_win_action_requires_exact(SWITCHBLADE_WIN_OP_MINIMIZE));
    assert(!sb_win_action_requires_exact(SWITCHBLADE_WIN_OP_QUIT));
}

static void test_can_dispatch(void) {
    // Out-of-range ops are rejected.
    assert(!sb_win_action_can_dispatch(0u, 42u, true, true, true));
    assert(!sb_win_action_can_dispatch(5u, 42u, true, true, true));

    // Focus works without AX trust, with synthetic IDs, and without a live host.
    assert(sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_FOCUS, 0u, false, false, false));
    assert(sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_FOCUS, 0x80000000u, false, false, true));

    // Close requires live host, AX trust, _AXUIElementGetWindow, and a real CGWindowID.
    assert(sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_CLOSE, 42u, true, true, true));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_CLOSE, 42u, false, true, true));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_CLOSE, 42u, true, false, true));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_CLOSE, 42u, true, true, false));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_CLOSE, 0u, true, true, true));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_CLOSE, 0x80000000u, true, true, true));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_CLOSE, 0x10000002AuLL, true, true, true));

    // Minimize requires AX trust, _AXUIElementGetWindow, and a real CGWindowID.
    assert(sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_MINIMIZE, 42u, true, true, true));
    assert(sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_MINIMIZE, 42u, true, true, false));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_MINIMIZE, 42u, false, true, true));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_MINIMIZE, 42u, true, false, true));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_MINIMIZE, 0x80000001u, true, true, true));

    // Quit does not require AX trust or a real wid, but needs a live host to confirm via snapshot.
    assert(sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_QUIT, 0u, false, false, true));
    assert(!sb_win_action_can_dispatch(SWITCHBLADE_WIN_OP_QUIT, 42u, true, true, false));
}

typedef struct {
    int remaining_open;
    int checks;
    int sleeps;
} FakePoll;

static bool fake_still_open(void *raw) {
    FakePoll *p = (FakePoll *)raw;
    p->checks++;
    return p->remaining_open > 0;
}

static void fake_sleep(void *raw) {
    FakePoll *p = (FakePoll *)raw;
    p->sleeps++;
    if (p->remaining_open > 0) p->remaining_open--;
}

static void test_poll_until_gone(void) {
    FakePoll gone = { .remaining_open = 0 };
    assert(sb_win_poll_until_gone(&gone, fake_still_open, fake_sleep, SB_WIN_CLOSE_POLL_STEPS));
    assert(gone.checks == 1 && gone.sleeps == 0);

    FakePoll mid = { .remaining_open = 3 };
    assert(sb_win_poll_until_gone(&mid, fake_still_open, fake_sleep, SB_WIN_CLOSE_POLL_STEPS));
    assert(mid.sleeps == 3);

    FakePoll stays = { .remaining_open = 100 };
    assert(!sb_win_poll_until_gone(&stays, fake_still_open, fake_sleep, SB_WIN_CLOSE_POLL_STEPS));
    assert(stays.sleeps == (int)SB_WIN_CLOSE_POLL_STEPS);
}

typedef struct {
    uint32_t wid;
    bool     open;
    bool     minimized;
    int      close_presses;
    int      min_toggles;
} FakeWin;

typedef struct {
    bool    alive;
    bool    terminate_ok;
    bool    close_ok;
    bool    min_ok;
    FakeWin wins[2];
    int     terminate_calls;
    int     wait_calls;
    bool    last_wait_quit;
    int     publish_now_calls;
} FakeApp;

static FakeWin *fake_find_exact(FakeApp *a, uint32_t wid) {
    for (int i = 0; i < 2; i++) {
        if (a->wins[i].open && a->wins[i].wid == wid) return &a->wins[i];
    }
    return NULL;
}

static bool fa_alive(void *raw) { return ((FakeApp *)raw)->alive; }
static bool fa_terminate(void *raw) {
    FakeApp *a = (FakeApp *)raw;
    a->terminate_calls++;
    return a->terminate_ok;
}
static bool fa_close_exact(void *raw, uint32_t wid) {
    FakeApp *a = (FakeApp *)raw;
    FakeWin *w = fake_find_exact(a, wid);
    if (!w) return false;
    w->close_presses++;
    return a->close_ok;
}
static bool fa_min_exact(void *raw, uint32_t wid) {
    FakeApp *a = (FakeApp *)raw;
    FakeWin *w = fake_find_exact(a, wid);
    if (!w) return false;
    if (!a->min_ok) return false;
    w->minimized = !w->minimized;
    w->min_toggles++;
    return true;
}
static void fa_wait(void *raw, bool is_quit) {
    FakeApp *a = (FakeApp *)raw;
    a->wait_calls++;
    a->last_wait_quit = is_quit;
}
static void fa_publish(void *raw) { ((FakeApp *)raw)->publish_now_calls++; }

static SbWinActionIo make_io(FakeApp *a) {
    return (SbWinActionIo){
        .ctx = a,
        .app_alive = fa_alive,
        .terminate_app = fa_terminate,
        .press_close_exact = fa_close_exact,
        .toggle_minimize_exact = fa_min_exact,
        .wait_and_publish = fa_wait,
        .publish_now = fa_publish,
    };
}

static void test_dispatch_mutation(void) {
    // Close live Draft (42): presses only Draft, waits and publishes.
    FakeApp a = {
        .alive = true, .terminate_ok = true, .close_ok = true, .min_ok = true,
        .wins = { { .wid = 42u, .open = true }, { .wid = 43u, .open = true } },
    };
    SbWinActionIo io = make_io(&a);
    sb_win_dispatch_mutation(SWITCHBLADE_WIN_OP_CLOSE, 42u, &io);
    assert(a.wins[0].close_presses == 1 && a.wins[1].close_presses == 0);
    assert(a.wait_calls == 1 && !a.last_wait_quit && a.publish_now_calls == 0);

    // Close already-closed Draft (42): never touches sibling Notes (43), publishes immediately.
    a = (FakeApp){
        .alive = true, .close_ok = true, .min_ok = true,
        .wins = { { .wid = 42u, .open = false }, { .wid = 43u, .open = true } },
    };
    io = make_io(&a);
    sb_win_dispatch_mutation(SWITCHBLADE_WIN_OP_CLOSE, 42u, &io);
    assert(a.wins[0].close_presses == 0 && a.wins[1].close_presses == 0);
    assert(a.wait_calls == 0 && a.publish_now_calls == 1);

    // Close when press fails: skips polling and publishes immediately.
    a = (FakeApp){
        .alive = true, .close_ok = false,
        .wins = { { .wid = 42u, .open = true }, { .wid = 43u, .open = true } },
    };
    io = make_io(&a);
    sb_win_dispatch_mutation(SWITCHBLADE_WIN_OP_CLOSE, 42u, &io);
    assert(a.wins[0].close_presses == 1 && a.wait_calls == 0 && a.publish_now_calls == 1);

    // Minimize already-closed Draft (42): leaves sibling Notes (43) untouched (even if minimized).
    a = (FakeApp){
        .alive = true, .min_ok = true,
        .wins = { { .wid = 42u, .open = false }, { .wid = 43u, .open = true, .minimized = true } },
    };
    io = make_io(&a);
    sb_win_dispatch_mutation(SWITCHBLADE_WIN_OP_MINIMIZE, 42u, &io);
    assert(a.wins[1].minimized && a.wins[1].min_toggles == 0 && a.publish_now_calls == 1);

    // Minimize live Draft (42) succeeds without unnecessary snapshot; failure publishes snapshot.
    a = (FakeApp){
        .alive = true, .min_ok = true,
        .wins = { { .wid = 42u, .open = true }, { .wid = 43u, .open = true } },
    };
    io = make_io(&a);
    sb_win_dispatch_mutation(SWITCHBLADE_WIN_OP_MINIMIZE, 42u, &io);
    assert(a.wins[0].minimized && a.wins[1].min_toggles == 0 && a.publish_now_calls == 0);
    a.min_ok = false;
    sb_win_dispatch_mutation(SWITCHBLADE_WIN_OP_MINIMIZE, 42u, &io);
    assert(a.wins[0].minimized && a.publish_now_calls == 1);

    // Quit accepted polls and publishes; Quit refused publishes immediately.
    a = (FakeApp){ .alive = true, .terminate_ok = true };
    io = make_io(&a);
    sb_win_dispatch_mutation(SWITCHBLADE_WIN_OP_QUIT, 0u, &io);
    assert(a.terminate_calls == 1 && a.wait_calls == 1 && a.last_wait_quit && a.publish_now_calls == 0);

    a = (FakeApp){ .alive = true, .terminate_ok = false };
    io = make_io(&a);
    sb_win_dispatch_mutation(SWITCHBLADE_WIN_OP_QUIT, 0u, &io);
    assert(a.terminate_calls == 1 && a.wait_calls == 0 && a.publish_now_calls == 1);

    // Dead app publishes immediately so a pending Close/Quit never stays stranded.
    a = (FakeApp){ .alive = false };
    io = make_io(&a);
    sb_win_dispatch_mutation(SWITCHBLADE_WIN_OP_QUIT, 0u, &io);
    assert(a.terminate_calls == 0 && a.wait_calls == 0 && a.publish_now_calls == 1);
}

static void test_mru_shared_tick_and_synthetic_ignored(void) {
    SbWinMru m = {0};
    sb_win_mru_bump_win(&m, 101u, 1000);
    assert(sb_win_mru_win_stamp(&m, 101u) == 1u);
    assert(sb_win_mru_pid_stamp(&m, 1000) == 1u);

    // Repeated scan with unresolved wid (0) or same newest wid must not push app_mru past win_mru.
    sb_win_mru_observe_focused(&m, 0u, 1000, 100u);
    assert(sb_win_mru_pid_stamp(&m, 1000) == 1u && m.clock == 1u);
    sb_win_mru_observe_focused(&m, 101u, 1000, 200u);
    assert(sb_win_mru_win_stamp(&m, 101u) == 1u && m.clock == 1u);

    // Synthetic IDs are reassigned every scan and must never enter the per-window table.
    sb_win_mru_bump_win(&m, 0x80000000u, 2000);
    assert(sb_win_mru_win_stamp(&m, 0x80000000u) == 0u);
    assert(sb_win_mru_pid_stamp(&m, 2000) == 2u);
    assert(m.win_len == 1u);

    // Capacity eviction removes the oldest window stamp.
    SbWinMru full = {0};
    for (uint32_t i = 1u; i <= SB_WIN_MRU_CAP + 1u; i++) {
        sb_win_mru_bump_win(&full, i, 500);
    }
    assert(full.win_len == SB_WIN_MRU_CAP);
    assert(sb_win_mru_win_stamp(&full, 1u) == 0u);
    assert(sb_win_mru_win_stamp(&full, 2u) == 2u);
    assert(sb_win_mru_win_stamp(&full, SB_WIN_MRU_CAP + 1u) == SB_WIN_MRU_CAP + 1u);
}

static void test_mru_explicit_guard(void) {
    SbWinMru m = {0};
    sb_win_mru_bump_win(&m, 102u, 1000);
    sb_win_mru_bump_win(&m, 101u, 1000);
    sb_win_mru_arm_explicit(&m, 101u, 1000, 1000u, 500u);

    // Stale sibling and unresolved wid inside the guard window are ignored.
    sb_win_mru_observe_focused(&m, 102u, 1000, 1100u);
    sb_win_mru_observe_focused(&m, 0u, 1000, 1200u);
    assert(sb_win_mru_win_stamp(&m, 101u) > sb_win_mru_win_stamp(&m, 102u));

    // Observing the target window confirms it and clears the guard immediately.
    sb_win_mru_observe_focused(&m, 101u, 1000, 1250u);
    sb_win_mru_observe_focused(&m, 102u, 1000, 1300u);
    assert(sb_win_mru_win_stamp(&m, 102u) > sb_win_mru_win_stamp(&m, 101u));

    // Guard expires once now_ns >= explicit_until_ns; clearing another PID leaves it armed.
    sb_win_mru_arm_explicit(&m, 101u, 1000, 2000u, 500u);
    sb_win_mru_clear_explicit(&m, 9999);
    sb_win_mru_observe_focused(&m, 102u, 1000, 2100u);
    assert(m.explicit_pid == 1000);
    sb_win_mru_observe_focused(&m, 102u, 1000, 2500u);
    assert(sb_win_mru_win_stamp(&m, 102u) == m.clock);
}

static void test_mru_record_deactivated_ordering(void) {
    // Normal order: DidDeactivate(A:W1) before DidActivate(B:W1).
    SbWinMru m = {0};
    sb_win_mru_bump_win(&m, 102u, 1000); // A:W2
    sb_win_mru_record_deactivated(&m, 101u, 1000); // A:W1
    sb_win_mru_bump_win(&m, 201u, 2000); // B:W1
    assert(sb_win_mru_win_stamp(&m, 201u) > sb_win_mru_win_stamp(&m, 101u));
    assert(sb_win_mru_win_stamp(&m, 101u) > sb_win_mru_win_stamp(&m, 102u));

    // Out-of-order: B:W1 already activated before DidDeactivate(A:W1) ran.
    SbWinMru ooo = {0};
    sb_win_mru_bump_win(&ooo, 102u, 1000); // A:W2 = 1, A = 1
    sb_win_mru_bump_win(&ooo, 201u, 2000); // B:W1 = 2, B = 2
    sb_win_mru_record_deactivated(&ooo, 101u, 1000); // A:W1 inserted below B:W1, above A:W2
    assert(sb_win_mru_win_stamp(&ooo, 201u) > sb_win_mru_win_stamp(&ooo, 101u));
    assert(sb_win_mru_win_stamp(&ooo, 101u) > sb_win_mru_win_stamp(&ooo, 102u));
    assert(sb_win_mru_pid_stamp(&ooo, 2000) > sb_win_mru_pid_stamp(&ooo, 1000));

    // Re-recording the already-newest window of A is a no-op.
    uint64_t clk = ooo.clock;
    sb_win_mru_record_deactivated(&ooo, 101u, 1000);
    assert(ooo.clock == clk);

    // Out-of-order when A was never observed before B activated.
    SbWinMru cold = {0};
    sb_win_mru_bump_win(&cold, 201u, 2000);
    sb_win_mru_record_deactivated(&cold, 101u, 1000);
    assert(sb_win_mru_win_stamp(&cold, 201u) > sb_win_mru_win_stamp(&cold, 101u));
    assert(sb_win_mru_win_stamp(&cold, 101u) > 0u);

    // When app_stamp > max_sib, A:W1 reuses app_stamp without shifting B.
    SbWinMru gap = {0};
    sb_win_mru_bump_win(&gap, 102u, 1000); // 1
    (void)sb_win_mru_bump_pid(&gap, 1000); // A = 2
    sb_win_mru_bump_win(&gap, 201u, 2000); // B = 3
    sb_win_mru_record_deactivated(&gap, 101u, 1000);
    assert(sb_win_mru_win_stamp(&gap, 101u) == 2u);
    assert(sb_win_mru_win_stamp(&gap, 201u) == 3u);
}

static int qsort_rank_cmp(const void *pa, const void *pb) {
    const SbWinRankKey *a = (const SbWinRankKey *)pa;
    const SbWinRankKey *b = (const SbWinRankKey *)pb;
    int c = sb_win_rank_compare(a, b);
    if (c != 0) return c;
    return a->wid < b->wid ? -1 : (a->wid > b->wid ? 1 : 0);
}

static void sort_keys(SbWinRankKey *keys, size_t n, int32_t front_pid) {
    sb_win_assign_rank_keys(keys, n, front_pid);
    qsort(keys, n, sizeof(keys[0]), qsort_rank_cmp);
}

static void test_rank_multi_window_same_pid_and_bounce(void) {
    // #2031 repro: A:W1 (101) and A:W2 (102) share PID 1000 (same title, e.g. "New Tab").
    // User focused A:W2 (1), then A:W1 (2), then B:W1 (3). Even if CGWindowList puts A:W2 above
    // A:W1, Cmd+Tab must rank [B:W1, A:W1, A:W2].
    SbWinRankKey repro[3] = {
        { .pid = 2000, .wid = 201u, .flags = SB_WIN_FLAG_ON_SCREEN | SB_WIN_FLAG_FRONTMOST, .z_rank = 0u, .win_mru = 3u, .app_mru = 3u, .is_app_focused = true },
        { .pid = 1000, .wid = 102u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 1u, .win_mru = 1u, .app_mru = 2u },
        { .pid = 1000, .wid = 101u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 2u, .win_mru = 2u, .app_mru = 2u },
    };
    sort_keys(repro, 3u, 2000);
    assert(repro[0].wid == 201u && repro[1].wid == 101u && repro[2].wid == 102u);

    // Bounce back: activating A dragged A:W2 above B:W1 in CGWindowList z-order ([A:W1, A:W2, B:W1]).
    // A:W2 must NOT inherit A's app_mru (4), so the next Cmd+Tab returns to B:W1.
    SbWinRankKey bounce[3] = {
        { .pid = 1000, .wid = 101u, .flags = SB_WIN_FLAG_ON_SCREEN | SB_WIN_FLAG_FRONTMOST, .z_rank = 0u, .win_mru = 4u, .app_mru = 4u, .is_app_focused = true },
        { .pid = 1000, .wid = 102u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 1u, .win_mru = 1u, .app_mru = 4u },
        { .pid = 2000, .wid = 201u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 2u, .win_mru = 3u, .app_mru = 3u },
    };
    sort_keys(bounce, 3u, 1000);
    assert(bounce[0].wid == 101u && bounce[1].wid == 201u && bounce[2].wid == 102u);

    // Minimized/hidden siblings: newer app_mru must not erase per-window MRU into AX index order.
    SbWinRankKey parked[2] = {
        { .pid = 1000, .wid = 102u, .flags = SB_WIN_FLAG_MINIMIZED, .z_rank = 100000u, .win_mru = 1u, .app_mru = 9u },
        { .pid = 1000, .wid = 101u, .flags = SB_WIN_FLAG_MINIMIZED, .z_rank = 100001u, .win_mru = 5u, .app_mru = 9u },
    };
    sort_keys(parked, 2u, 2000);
    assert(parked[0].wid == 101u && parked[1].wid == 102u);

    // Off-Space / fullscreen A:W1 (more recent) beats on-screen A:W2 (older) when B:W1 is active.
    SbWinRankKey spaces[3] = {
        { .pid = 2000, .wid = 201u, .flags = SB_WIN_FLAG_ON_SCREEN | SB_WIN_FLAG_FRONTMOST, .z_rank = 0u, .win_mru = 3u, .app_mru = 3u },
        { .pid = 1000, .wid = 102u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 1u, .win_mru = 1u, .app_mru = 2u },
        { .pid = 1000, .wid = 101u, .flags = 0u, .z_rank = 100001u, .win_mru = 2u, .app_mru = 2u },
    };
    sort_keys(spaces, 3u, 2000);
    assert(spaces[0].wid == 201u && spaces[1].wid == 101u && spaces[2].wid == 102u);

    // #1815: frontmost app with only an off-Space (or minimized) window stays below row 0.
    SbWinRankKey no_vis[2] = {
        { .pid = 2000, .wid = 201u, .flags = SB_WIN_FLAG_FRONTMOST, .z_rank = 100000u, .win_mru = 5u, .app_mru = 5u },
        { .pid = 1000, .wid = 101u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 0u, .win_mru = 2u, .app_mru = 2u },
    };
    sort_keys(no_vis, 2u, 2000);
    assert(no_vis[0].wid == 101u && no_vis[1].wid == 201u);

    // Cold MRU: A's AX-focused window (z=3) swaps with A's sibling (z=2) without jumping past C (z=1).
    SbWinRankKey cold[4] = {
        { .pid = 2000, .wid = 201u, .flags = SB_WIN_FLAG_ON_SCREEN | SB_WIN_FLAG_FRONTMOST, .z_rank = 0u },
        { .pid = 3000, .wid = 301u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 1u },
        { .pid = 1000, .wid = 102u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 2u },
        { .pid = 1000, .wid = 101u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 3u, .is_app_focused = true },
    };
    sort_keys(cold, 4u, 2000);
    assert(cold[0].wid == 201u && cold[1].wid == 301u && cold[2].wid == 101u && cold[3].wid == 102u);

    // AX-off fallback: app_mru applies to only one representative window of A, not both siblings.
    SbWinRankKey ax_off[3] = {
        { .pid = 1000, .wid = 101u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 1u, .win_mru = 0u, .app_mru = 5u },
        { .pid = 1000, .wid = 102u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 2u, .win_mru = 0u, .app_mru = 5u },
        { .pid = 3000, .wid = 301u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 3u, .win_mru = 3u, .app_mru = 3u },
    };
    sort_keys(ax_off, 3u, 2000);
    assert(ax_off[0].wid == 101u && ax_off[1].wid == 301u && ax_off[2].wid == 102u);

    // Strict weak ordering sanity across a mixed set of windows.
    SbWinRankKey mix[6] = {
        { .pid = 1, .wid = 10u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 0u, .win_mru = 4u, .app_mru = 4u },
        { .pid = 1, .wid = 11u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 1u, .win_mru = 1u, .app_mru = 4u },
        { .pid = 2, .wid = 20u, .flags = 0u, .z_rank = 100000u, .win_mru = 3u, .app_mru = 3u },
        { .pid = 3, .wid = 30u, .flags = SB_WIN_FLAG_ON_SCREEN, .z_rank = 2u, .win_mru = 0u, .app_mru = 0u },
        { .pid = 3, .wid = 31u, .flags = SB_WIN_FLAG_MINIMIZED, .z_rank = 100001u, .win_mru = 9u, .app_mru = 9u },
        { .pid = 4, .wid = 40u, .flags = SB_WIN_FLAG_HIDDEN_APP, .z_rank = 100000u, .win_mru = 2u, .app_mru = 2u },
    };
    sb_win_assign_rank_keys(mix, 6u, 1);
    for (size_t i = 0; i < 6; i++) {
        assert(sb_win_rank_compare(&mix[i], &mix[i]) == 0);
        for (size_t j = 0; j < 6; j++) {
            int ij = sb_win_rank_compare(&mix[i], &mix[j]);
            int ji = sb_win_rank_compare(&mix[j], &mix[i]);
            assert(ij == -ji);
            for (size_t k = 0; k < 6; k++) {
                if (ij < 0 && sb_win_rank_compare(&mix[j], &mix[k]) < 0) {
                    assert(sb_win_rank_compare(&mix[i], &mix[k]) < 0);
                }
            }
        }
    }
}

typedef struct {
    bool        alive;
    bool        already_active;
    bool        match_only_after_activate;
    bool        activated;
    uint32_t    available_wids[2];
    const char *titles[2];
    uint32_t    held_wid;
    uint32_t    raised_wids[4];
    int         raise_count;
    int         find_calls;
    int         release_calls;
    uint32_t    recorded_wid;
    bool        recorded_exact;
    int         record_calls;
    char        trace[128];
} FakeFocus;

static void ff_log(FakeFocus *f, const char *step) {
    if (f->trace[0] != '\0') strncat(f->trace, ",", sizeof(f->trace) - strlen(f->trace) - 1u);
    strncat(f->trace, step, sizeof(f->trace) - strlen(f->trace) - 1u);
}
static bool ff_alive(void *r) { return ((FakeFocus *)r)->alive; }
static void ff_unhide(void *r) { ff_log((FakeFocus *)r, "unhide"); }
static bool ff_find_exact(void *r, uint32_t wid) {
    FakeFocus *f = (FakeFocus *)r;
    f->find_calls++;
    ff_log(f, "find");
    if (f->match_only_after_activate && !f->activated) return false;
    for (int i = 0; i < 2; i++) {
        if (f->available_wids[i] == wid) { f->held_wid = wid; return true; }
    }
    return false;
}
static void ff_unmin(void *r) { ff_log((FakeFocus *)r, "unmin"); }
static void ff_raise(void *r) {
    FakeFocus *f = (FakeFocus *)r;
    assert(f->held_wid != 0u && f->raise_count < 4);
    f->raised_wids[f->raise_count++] = f->held_wid;
    ff_log(f, "raise");
}
static void ff_arm(void *r, uint32_t wid) { (void)wid; ff_log((FakeFocus *)r, "arm"); }
static void ff_clear(void *r) { ff_log((FakeFocus *)r, "clear"); }
static bool ff_activate(void *r) {
    FakeFocus *f = (FakeFocus *)r;
    ff_log(f, "act");
    if (f->already_active) return false;
    f->activated = true;
    return true;
}
static void ff_record(void *r, uint32_t wid, bool exact) {
    FakeFocus *f = (FakeFocus *)r;
    f->recorded_wid = wid;
    f->recorded_exact = exact;
    f->record_calls++;
    ff_log(f, exact ? "mru_win" : "mru_pid");
}
static void ff_release(void *r) {
    FakeFocus *f = (FakeFocus *)r;
    f->held_wid = 0u;
    f->release_calls++;
    ff_log(f, "rel");
}

static SbWinFocusIo make_focus_io(FakeFocus *f) {
    return (SbWinFocusIo){
        .ctx = f, .app_alive = ff_alive, .unhide_if_hidden = ff_unhide,
        .find_exact = ff_find_exact, .unminimize_if_needed = ff_unmin,
        .raise_and_make_main = ff_raise, .arm_explicit_guard = ff_arm,
        .clear_explicit_guard = ff_clear, .activate_app = ff_activate,
        .record_mru = ff_record, .release_win = ff_release,
    };
}

static void test_dispatch_focus_sequence(void) {
    // Inactive multi-window app with two same-title windows: raises exact target before AND after
    // activation, never touches sibling 102.
    FakeFocus f = { .alive = true, .available_wids = { 102u, 101u }, .titles = { "New Tab", "New Tab" } };
    SbWinFocusIo io = make_focus_io(&f);
    assert(sb_win_dispatch_focus(101u, true, &io));
    assert(strcmp(f.trace, "unhide,find,unmin,raise,arm,act,raise,mru_win,rel") == 0);
    assert(f.raise_count == 2 && f.raised_wids[0] == 101u && f.raised_wids[1] == 101u);
    assert(f.recorded_wid == 101u && f.recorded_exact && f.release_calls == 1);

    // Already-active app (same-app Cmd+`): skips redundant post-activation raise.
    f = (FakeFocus){ .alive = true, .already_active = true, .available_wids = { 102u, 101u } };
    io = make_focus_io(&f);
    assert(sb_win_dispatch_focus(101u, true, &io));
    assert(strcmp(f.trace, "unhide,find,unmin,raise,arm,act,mru_win,rel") == 0);
    assert(f.raise_count == 1 && f.raised_wids[0] == 101u);

    // Exact lookup misses before activation and succeeds on the post-activation retry.
    f = (FakeFocus){ .alive = true, .match_only_after_activate = true, .available_wids = { 102u, 101u } };
    io = make_focus_io(&f);
    assert(sb_win_dispatch_focus(101u, true, &io));
    assert(strcmp(f.trace, "unhide,find,arm,act,find,unmin,raise,mru_win,rel") == 0);
    assert(f.raise_count == 1 && f.raised_wids[0] == 101u && f.recorded_wid == 101u);

    // Exact lookup misses both times: never raises sibling 102, clears guard, bumps PID only.
    f = (FakeFocus){ .alive = true, .available_wids = { 102u, 0u } };
    io = make_focus_io(&f);
    assert(!sb_win_dispatch_focus(101u, true, &io));
    assert(strcmp(f.trace, "unhide,find,arm,act,find,clear,mru_pid") == 0);
    assert(f.raise_count == 0 && f.recorded_wid == 0u && !f.recorded_exact && f.release_calls == 0);

    // Synthetic wid or missing AX support: never looks up or raises a sibling, activates PID only.
    f = (FakeFocus){ .alive = true, .available_wids = { 102u, 101u } };
    io = make_focus_io(&f);
    assert(!sb_win_dispatch_focus(0x80000000u, true, &io));
    assert(strcmp(f.trace, "unhide,act,mru_pid") == 0 && f.find_calls == 0 && f.raise_count == 0);

    f = (FakeFocus){ .alive = true, .available_wids = { 102u, 101u } };
    io = make_focus_io(&f);
    assert(!sb_win_dispatch_focus(101u, false, &io));
    assert(strcmp(f.trace, "unhide,act,mru_pid") == 0 && f.find_calls == 0 && f.raise_count == 0);

    // Terminated app is a no-op.
    f = (FakeFocus){ .alive = false, .available_wids = { 101u, 0u } };
    io = make_focus_io(&f);
    assert(!sb_win_dispatch_focus(101u, true, &io));
    assert(f.trace[0] == '\0' && f.record_calls == 0);
}

static void test_ax_scan_order(void) {
    // Off-screen apps (on_screen_count == 0) always come before on-screen apps, even when an
    // on-screen app is frontmost with a higher app_mru.
    SbWinAxScanKey keys[] = {
        { .pid = 500, .on_screen_count = 1u, .app_mru = 100u, .is_frontmost = true },
        { .pid = 300, .on_screen_count = 0u, .app_mru = 5u,   .is_frontmost = false },
        { .pid = 200, .on_screen_count = 3u, .app_mru = 200u, .is_frontmost = false },
        { .pid = 100, .on_screen_count = 0u, .app_mru = 5u,   .is_frontmost = false },
        { .pid = 400, .on_screen_count = 0u, .app_mru = 20u,  .is_frontmost = false },
        { .pid = 250, .on_screen_count = 2u, .app_mru = 50u,  .is_frontmost = false },
        { .pid = 150, .on_screen_count = 1u, .app_mru = 50u,  .is_frontmost = false },
        { .pid = 50,  .on_screen_count = 0u, .app_mru = 0u,   .is_frontmost = false },
    };
    size_t n = sizeof(keys) / sizeof(keys[0]);

    // Verify strict weak ordering across all pairs and triples.
    for (size_t i = 0u; i < n; i++) {
        assert(sb_win_ax_scan_compare(&keys[i], &keys[i]) == 0);
        for (size_t j = 0u; j < n; j++) {
            int ij = sb_win_ax_scan_compare(&keys[i], &keys[j]);
            int ji = sb_win_ax_scan_compare(&keys[j], &keys[i]);
            assert((ij < 0 && ji > 0) || (ij > 0 && ji < 0) || (ij == 0 && ji == 0));
            for (size_t k = 0u; k < n; k++) {
                if (ij < 0 && sb_win_ax_scan_compare(&keys[j], &keys[k]) < 0) {
                    assert(sb_win_ax_scan_compare(&keys[i], &keys[k]) < 0);
                }
            }
        }
    }

    sb_win_ax_scan_sort(keys, n);
    const int32_t want[] = { 400, 100, 300, 50, 500, 200, 150, 250 };
    for (size_t i = 0u; i < n; i++) assert(keys[i].pid == want[i]);

    // Empty and single-element inputs are safe no-ops.
    sb_win_ax_scan_sort(NULL, 0u);
    SbWinAxScanKey one = { .pid = 77, .on_screen_count = 0u, .app_mru = 1u, .is_frontmost = false };
    sb_win_ax_scan_sort(&one, 1u);
    assert(one.pid == 77);
}

static void test_needs_focused_wid(void) {
    assert(!sb_win_needs_focused_wid(0, 10, 3u, false));
    assert(!sb_win_needs_focused_wid(-1, 10, 3u, false));
    assert(!sb_win_needs_focused_wid(20, 10, 0u, false));
    assert(!sb_win_needs_focused_wid(20, 10, 1u, false));
    assert(sb_win_needs_focused_wid(20, 10, 2u, false));
    assert(sb_win_needs_focused_wid(20, 10, 5u, false));
    // front_pid was already queried before the AX pass.
    assert(!sb_win_needs_focused_wid(10, 10, 2u, false));
    assert(sb_win_needs_focused_wid(10, 0, 2u, false));
    // Timed-out app must not burn another timeout slice.
    assert(!sb_win_needs_focused_wid(20, 10, 3u, true));
}

static void test_ax_role_and_batched_decode(void) {
    assert(sb_win_ax_role_is_listed("AXWindow", "AXStandardWindow"));
    assert(sb_win_ax_role_is_listed("AXWindow", "AXDialog"));
    assert(sb_win_ax_role_is_listed("AXWindow", ""));
    assert(sb_win_ax_role_is_listed("AXWindow", NULL));
    assert(sb_win_ax_role_is_listed(NULL, NULL));
    assert(sb_win_ax_role_is_listed("", "AXStandardWindow"));
    assert(!sb_win_ax_role_is_listed("AXScrollArea", NULL));
    assert(!sb_win_ax_role_is_listed("AXSheet", "AXDialog"));
    assert(!sb_win_ax_role_is_listed("AXWindow", "AXFloatingWindow"));
    assert(!sb_win_ax_role_is_listed("AXWindow", "AXSystemDialog"));
    assert(!sb_win_ax_role_is_listed("AXWindow", "AXUnknown"));

    @autoreleasepool {
        AXError no_val = kAXErrorNoValue;
        AXValueRef ax_err = AXValueCreate(kAXValueAXErrorType, &no_val);
        assert(ax_err != NULL);
        int num_raw = 42;
        CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &num_raw);
        assert(num != NULL);

        NSString *title = @"stale";
        bool minimized = true;

        // Standard listed window with title and minimized=true.
        const void *ok_vals[4] = { CFSTR("AXWindow"), CFSTR("AXStandardWindow"), CFSTR("Docs"), kCFBooleanTrue };
        CFArrayRef ok = CFArrayCreate(kCFAllocatorDefault, ok_vals, 4, &kCFTypeArrayCallBacks);
        assert(sb_win_mac_decode_ax_window_attrs(ok, &title, &minimized));
        assert([title isEqualToString:@"Docs"] && minimized);
        assert(sb_win_mac_decode_ax_window_attrs(ok, NULL, NULL));
        CFRelease(ok);

        // Missing/unsupported attributes arrive as AXValueRef(kAXValueAXErrorType) without aborting.
        const void *err_vals[4] = { CFSTR("AXWindow"), ax_err, ax_err, ax_err };
        CFArrayRef errs = CFArrayCreate(kCFAllocatorDefault, err_vals, 4, &kCFTypeArrayCallBacks);
        assert(sb_win_mac_decode_ax_window_attrs(errs, &title, &minimized));
        assert([title isEqualToString:@""] && !minimized);
        CFRelease(errs);

        const void *partial_vals[4] = { ax_err, ax_err, CFSTR("Notes"), kCFBooleanTrue };
        CFArrayRef partial = CFArrayCreate(kCFAllocatorDefault, partial_vals, 4, &kCFTypeArrayCallBacks);
        assert(sb_win_mac_decode_ax_window_attrs(partial, &title, &minimized));
        assert([title isEqualToString:@"Notes"] && minimized);
        CFRelease(partial);

        // kCFNull and unexpected CF types are ignored cleanly.
        const void *odd_vals[4] = { CFSTR("AXWindow"), CFSTR("AXDialog"), num, kCFNull };
        CFArrayRef odd = CFArrayCreate(kCFAllocatorDefault, odd_vals, 4, &kCFTypeArrayCallBacks);
        assert(sb_win_mac_decode_ax_window_attrs(odd, &title, &minimized));
        assert([title isEqualToString:@""] && !minimized);
        CFRelease(odd);

        // Rejected role/subrole returns false and clears outputs.
        title = @"stale";
        minimized = true;
        const void *bad_vals[4] = { CFSTR("AXWindow"), CFSTR("AXFloatingWindow"), CFSTR("HUD"), kCFBooleanTrue };
        CFArrayRef bad = CFArrayCreate(kCFAllocatorDefault, bad_vals, 4, &kCFTypeArrayCallBacks);
        assert(!sb_win_mac_decode_ax_window_attrs(bad, &title, &minimized));
        assert([title isEqualToString:@""] && !minimized);
        CFRelease(bad);

        // NULL and short arrays, plus NULL/non-AXUIElement inputs, fail closed.
        assert(!sb_win_mac_decode_ax_window_attrs(NULL, &title, &minimized));
        CFArrayRef short_arr = CFArrayCreate(kCFAllocatorDefault, ok_vals, 3, &kCFTypeArrayCallBacks);
        assert(!sb_win_mac_decode_ax_window_attrs(short_arr, &title, &minimized));
        CFRelease(short_arr);

        bool timed_out = true;
        assert(!sb_win_mac_copy_ax_window_attrs(NULL, &title, &minimized, &timed_out));
        assert(!timed_out && [title isEqualToString:@""] && !minimized);
        assert(!sb_win_mac_copy_ax_window_attrs((AXUIElementRef)num, &title, &minimized, &timed_out));
        assert(!timed_out);

        CFRelease(num);
        CFRelease(ax_err);
    }
}

static void test_tsv_slot_clear_if_current(void) {
    @autoreleasepool {
        static char buf[64];
        static G2TsvSlot slot = G2_TSV_SLOT_INIT(buf, true);
        uint8_t out[64] = { 0 };

        assert(!g2_tsv_slot_is_current(NULL, 1u));
        assert(!g2_tsv_slot_is_current(&slot, 0u));
        assert(!g2_tsv_slot_clear_if_current(NULL, 1u));
        assert(!g2_tsv_slot_clear_if_current(&slot, 0u));

        uint64_t s1 = g2_tsv_slot_next_seq(&slot);
        assert(s1 == 1u && g2_tsv_slot_is_current(&slot, s1));
        assert(g2_tsv_slot_store(&slot, s1, @"WINS_V1\n"));
        assert(g2_tsv_slot_read(&slot, out, sizeof(out), false) == 8u);

        // Superseded scan failing to store must neither clear buffered data nor signal notify.
        uint64_t s2 = g2_tsv_slot_next_seq(&slot);
        assert(s2 == 2u && !g2_tsv_slot_is_current(&slot, s1) && g2_tsv_slot_is_current(&slot, s2));
        assert(!g2_tsv_slot_store(&slot, s1, @""));
        assert(!g2_tsv_slot_clear_if_current(&slot, s1));
        assert(g2_tsv_slot_read(&slot, out, sizeof(out), false) == 8u);

        // Current scan failing to store (nil/empty) clears stale bytes and signals notify.
        assert(!g2_tsv_slot_store(&slot, s2, nil));
        assert(g2_tsv_slot_clear_if_current(&slot, s2));
        assert(g2_tsv_slot_read(&slot, out, sizeof(out), false) == 0u);
        assert(buf[0] == '\0');

        // UINT64_MAX wraps to 1, skipping the wildcard 0 generation.
        slot.seq = UINT64_MAX;
        uint64_t wrapped = g2_tsv_slot_next_seq(&slot);
        assert(wrapped == 1u && g2_tsv_slot_is_current(&slot, wrapped));
    }
}

int main(void) {
    test_wid_and_fallback_rules();
    test_can_dispatch();
    test_poll_until_gone();
    test_dispatch_mutation();
    test_mru_shared_tick_and_synthetic_ignored();
    test_mru_explicit_guard();
    test_mru_record_deactivated_ordering();
    test_rank_multi_window_same_pid_and_bounce();
    test_dispatch_focus_sequence();
    test_ax_scan_order();
    test_needs_focused_wid();
    test_ax_role_and_batched_decode();
    test_tsv_slot_clear_if_current();
    puts("window_actions_mac_test: ok");
    return 0;
}
