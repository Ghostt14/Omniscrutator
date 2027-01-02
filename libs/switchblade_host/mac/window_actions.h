// macOS Switch Window action targeting, dispatch gating, and close/quit polling helpers
// (libs/switchblade_host/mac/window_actions.h). Pure decision helpers are separated from
// AppKit/AX calls so tests/window_actions_mac_test.m can verify them without touching real windows.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "switchblade_abi.h"

#define SB_WIN_SYNTHETIC_WID_BASE 0x80000000u
#define SB_WIN_CLOSE_POLL_US      25000u
#define SB_WIN_CLOSE_POLL_STEPS   20u
#define SB_WIN_MRU_CAP            128u
#define SB_WIN_EXPLICIT_GUARD_NS  (300uLL * 1000000uLL)

#define SB_WIN_FLAG_ON_SCREEN     1u
#define SB_WIN_FLAG_MINIMIZED     2u
#define SB_WIN_FLAG_FRONTMOST     4u
#define SB_WIN_FLAG_HIDDEN_APP    8u

// True when `wid` is a real 32-bit CGWindowID rather than 0 or a synthetic enumerator ID.
static inline bool sb_win_is_real_wid(uint64_t wid) {
    return wid > 0u && wid < (uint64_t)SB_WIN_SYNTHETIC_WID_BASE;
}

// Only Focus may fall back to activating the owning process when the selected window ID cannot be
// matched (without raising an arbitrary sibling). Close and Minimize require the exact (wid, pid).
static inline bool sb_win_action_allows_pid_fallback(uint64_t op) {
    return op == (uint64_t)SWITCHBLADE_WIN_OP_FOCUS;
}

static inline bool sb_win_action_requires_exact(uint64_t op) {
    return op == (uint64_t)SWITCHBLADE_WIN_OP_CLOSE || op == (uint64_t)SWITCHBLADE_WIN_OP_MINIMIZE;
}

// Synchronous pre-flight check before queueing a Switch Window action. Close and Minimize require
// Accessibility trust, `_AXUIElementGetWindow`, and a real CGWindowID so they never silently no-op
// or fall back to a sibling. Close and Quit also require a live host to deliver the fresh snapshot.
static inline bool sb_win_action_can_dispatch(uint64_t op, uint64_t wid, bool ax_trusted,
                                             bool has_get_window, bool has_live_host) {
    if (op < (uint64_t)SWITCHBLADE_WIN_OP_FOCUS || op > (uint64_t)SWITCHBLADE_WIN_OP_QUIT) {
        return false;
    }
    if (op == (uint64_t)SWITCHBLADE_WIN_OP_QUIT) return has_live_host;
    if (op == (uint64_t)SWITCHBLADE_WIN_OP_CLOSE) {
        return has_live_host && ax_trusted && has_get_window && sb_win_is_real_wid(wid);
    }
    if (op == (uint64_t)SWITCHBLADE_WIN_OP_MINIMIZE) {
        return ax_trusted && has_get_window && sb_win_is_real_wid(wid);
    }
    return true;
}

// Poll `still_open` up to `max_steps` times, returning true once the target is gone.
static inline bool sb_win_poll_until_gone(void *ctx, bool (*still_open)(void *ctx),
                                          void (*sleep_step)(void *ctx), uint32_t max_steps) {
    for (uint32_t i = 0u; i < max_steps; i++) {
        if (!still_open(ctx)) return true;
        if (sleep_step) sleep_step(ctx);
    }
    return !still_open(ctx);
}

typedef struct {
    void *ctx;
    bool (*app_alive)(void *ctx);
    bool (*terminate_app)(void *ctx);
    bool (*press_close_exact)(void *ctx, uint32_t wid);
    bool (*toggle_minimize_exact)(void *ctx, uint32_t wid);
    void (*wait_and_publish)(void *ctx, bool is_quit);
    void (*publish_now)(void *ctx);
} SbWinActionIo;

// Execute a Close, Minimize, or Quit mutation on the worker queue. Every Close and Quit path
// publishes a fresh snapshot (after polling when the request was accepted) so the launcher never
// reports success for a declined request or leaves a pending action stranded.
static inline void sb_win_dispatch_mutation(uint64_t op, uint32_t wid, const SbWinActionIo *io) {
    if (!io->app_alive(io->ctx)) {
        io->publish_now(io->ctx);
        return;
    }
    if (op == (uint64_t)SWITCHBLADE_WIN_OP_QUIT) {
        if (io->terminate_app(io->ctx)) io->wait_and_publish(io->ctx, true);
        else io->publish_now(io->ctx);
        return;
    }
    if (op == (uint64_t)SWITCHBLADE_WIN_OP_CLOSE) {
        if (sb_win_is_real_wid(wid) && io->press_close_exact(io->ctx, wid)) {
            io->wait_and_publish(io->ctx, false);
        } else {
            io->publish_now(io->ctx);
        }
        return;
    }
    if (op == (uint64_t)SWITCHBLADE_WIN_OP_MINIMIZE) {
        if (!sb_win_is_real_wid(wid) || !io->toggle_minimize_exact(io->ctx, wid)) {
            io->publish_now(io->ctx);
        }
    }
}

// --- Window-level MRU tracking and deterministic ranking (#2031) ------------------------------

typedef struct {
    int32_t  pid;
    uint32_t wid;
    uint64_t stamp;
} SbWinMruEntry;

typedef struct {
    SbWinMruEntry apps[SB_WIN_MRU_CAP];
    uint32_t      app_len;
    SbWinMruEntry wins[SB_WIN_MRU_CAP];
    uint32_t      win_len;
    uint64_t      clock;
    // Prevents a stale kAXFocusedWindowAttribute read from an activation notification from
    // overwriting an explicit Switchblade focus while the target app is still settling.
    int32_t       explicit_pid;
    uint32_t      explicit_wid;
    uint64_t      explicit_until_ns;
} SbWinMru;

static inline void sb_win_mru_put_app(SbWinMru *m, int32_t pid, uint64_t stamp) {
    for (uint32_t i = 0u; i < m->app_len; i++) {
        if (m->apps[i].pid == pid) { m->apps[i].stamp = stamp; return; }
    }
    if (m->app_len < SB_WIN_MRU_CAP) {
        m->apps[m->app_len++] = (SbWinMruEntry){ .pid = pid, .wid = 0u, .stamp = stamp };
        return;
    }
    uint32_t oldest = 0u;
    for (uint32_t i = 1u; i < SB_WIN_MRU_CAP; i++) {
        if (m->apps[i].stamp < m->apps[oldest].stamp) oldest = i;
    }
    m->apps[oldest] = (SbWinMruEntry){ .pid = pid, .wid = 0u, .stamp = stamp };
}

static inline void sb_win_mru_put_win(SbWinMru *m, uint32_t wid, int32_t pid, uint64_t stamp) {
    for (uint32_t i = 0u; i < m->win_len; i++) {
        if (m->wins[i].wid == wid) {
            m->wins[i].pid = pid;
            m->wins[i].stamp = stamp;
            return;
        }
    }
    if (m->win_len < SB_WIN_MRU_CAP) {
        m->wins[m->win_len++] = (SbWinMruEntry){ .pid = pid, .wid = wid, .stamp = stamp };
        return;
    }
    uint32_t oldest = 0u;
    for (uint32_t i = 1u; i < SB_WIN_MRU_CAP; i++) {
        if (m->wins[i].stamp < m->wins[oldest].stamp) oldest = i;
    }
    m->wins[oldest] = (SbWinMruEntry){ .pid = pid, .wid = wid, .stamp = stamp };
}

static inline uint64_t sb_win_mru_pid_stamp(const SbWinMru *m, int32_t pid) {
    if (pid <= 0) return 0u;
    for (uint32_t i = 0u; i < m->app_len; i++) {
        if (m->apps[i].pid == pid) return m->apps[i].stamp;
    }
    return 0u;
}

static inline uint64_t sb_win_mru_win_stamp(const SbWinMru *m, uint32_t wid) {
    if (!sb_win_is_real_wid(wid)) return 0u;
    for (uint32_t i = 0u; i < m->win_len; i++) {
        if (m->wins[i].wid == wid) return m->wins[i].stamp;
    }
    return 0u;
}

static inline uint64_t sb_win_mru_bump_pid(SbWinMru *m, int32_t pid) {
    if (pid <= 0) return 0u;
    uint64_t stamp = ++m->clock;
    sb_win_mru_put_app(m, pid, stamp);
    return stamp;
}

// Record `wid` (and its owning `pid`) at one shared clock tick so `app_mru` stays equal to the
// focused window's `win_mru`. Synthetic IDs are reassigned on every scan and are never stored.
static inline void sb_win_mru_bump_win(SbWinMru *m, uint32_t wid, int32_t pid) {
    bool real = sb_win_is_real_wid(wid);
    if (pid <= 0 && !real) return;
    uint64_t stamp = ++m->clock;
    if (pid > 0) sb_win_mru_put_app(m, pid, stamp);
    if (real) sb_win_mru_put_win(m, wid, pid, stamp);
}

static inline void sb_win_mru_arm_explicit(SbWinMru *m, uint32_t wid, int32_t pid,
                                           uint64_t now_ns, uint64_t guard_ns) {
    if (pid <= 0 || !sb_win_is_real_wid(wid) || now_ns == 0u || guard_ns == 0u) return;
    m->explicit_pid = pid;
    m->explicit_wid = wid;
    m->explicit_until_ns = now_ns + guard_ns;
}

static inline void sb_win_mru_clear_explicit(SbWinMru *m, int32_t pid) {
    if (m->explicit_pid == pid) {
        m->explicit_pid = 0;
        m->explicit_wid = 0u;
        m->explicit_until_ns = 0u;
    }
}

// Record a passively observed focused window for `pid` (from activation, AXObserver, or scan).
// Ignores a conflicting sibling while an explicit focus for `pid` is still within its guard window,
// and avoids advancing `app_mru` past `pid`'s own `win_mru` when `pid` is already newest and `wid`
// could not be resolved.
static inline void sb_win_mru_observe_focused(SbWinMru *m, uint32_t wid, int32_t pid,
                                              uint64_t now_ns) {
    if (pid <= 0) return;
    bool real = sb_win_is_real_wid(wid);
    if (m->explicit_pid == pid && now_ns > 0u && now_ns < m->explicit_until_ns) {
        if (!real || wid != m->explicit_wid) return;
        sb_win_mru_clear_explicit(m, pid);
    }
    if (real) {
        uint64_t cur = sb_win_mru_win_stamp(m, wid);
        if (cur > 0u && cur == m->clock && sb_win_mru_pid_stamp(m, pid) == m->clock) return;
        sb_win_mru_bump_win(m, wid, pid);
        return;
    }
    uint64_t cur_app = sb_win_mru_pid_stamp(m, pid);
    if (cur_app == 0u || cur_app < m->clock) (void)sb_win_mru_bump_pid(m, pid);
}

// Record the last focused window of `pid` as it deactivates without lifting `pid` ahead of a
// newer already-activated app (handles out-of-order DidActivate / DidDeactivate delivery).
static inline void sb_win_mru_record_deactivated(SbWinMru *m, uint32_t wid, int32_t pid) {
    if (pid <= 0 || !sb_win_is_real_wid(wid)) return;
    uint64_t app_stamp = sb_win_mru_pid_stamp(m, pid);
    uint64_t max_sib = 0u;
    uint64_t cur_win = 0u;
    for (uint32_t i = 0u; i < m->win_len; i++) {
        if (m->wins[i].pid != pid) continue;
        if (m->wins[i].stamp > max_sib) max_sib = m->wins[i].stamp;
        if (m->wins[i].wid == wid) cur_win = m->wins[i].stamp;
    }
    if (cur_win > 0u && cur_win == max_sib && cur_win >= app_stamp) return;
    if (app_stamp == m->clock) {
        sb_win_mru_bump_win(m, wid, pid);
        return;
    }
    if (app_stamp > max_sib) {
        sb_win_mru_put_win(m, wid, pid, app_stamp);
        return;
    }
    // Open a slot right above `app_stamp` while keeping every strictly newer app/window ahead.
    uint64_t pivot = app_stamp;
    for (uint32_t i = 0u; i < m->app_len; i++) {
        if (m->apps[i].stamp > pivot) m->apps[i].stamp++;
    }
    for (uint32_t i = 0u; i < m->win_len; i++) {
        if (m->wins[i].stamp > pivot) m->wins[i].stamp++;
    }
    m->clock++;
    sb_win_mru_put_app(m, pid, pivot + 1u);
    sb_win_mru_put_win(m, wid, pid, pivot + 1u);
}

typedef struct {
    int32_t  pid;
    uint32_t wid;
    uint32_t flags;
    uint32_t z_rank;
    uint64_t win_mru;
    uint64_t app_mru;
    uint64_t eff_mru;
    uint8_t  tier;           // 0 = active on-screen window, 1 = normal, 2 = minimized/hidden
    bool     is_app_focused; // AX reported this window as pid's focused or main window
} SbWinRankKey;

static inline bool sb_win_key_on_screen(const SbWinRankKey *k) {
    return (k->flags & SB_WIN_FLAG_ON_SCREEN) != 0u;
}

static inline bool sb_win_key_parked(const SbWinRankKey *k) {
    return (k->flags & (SB_WIN_FLAG_MINIMIZED | SB_WIN_FLAG_HIDDEN_APP)) != 0u;
}

// Compute `eff_mru`, `tier`, and same-PID `is_app_focused` z-rank promotion so `sb_win_rank_compare`
// is a pure lexicographic strict weak ordering. `app_mru` is inherited by at most one representative
// window of a PID, and only when no window of that PID already carries `win_mru >= app_mru`, so
// sibling windows never get dragged ahead of each other or ahead of intervening apps.
static inline void sb_win_assign_rank_keys(SbWinRankKey *keys, size_t n, int32_t front_pid) {
    for (size_t i = 0u; i < n; i++) {
        keys[i].eff_mru = keys[i].win_mru;
        keys[i].tier = sb_win_key_parked(&keys[i]) ? 2u : 1u;
    }
    for (size_t i = 0u; i < n; i++) {
        int32_t pid = keys[i].pid;
        if (pid <= 0) continue;
        bool seen = false;
        for (size_t p = 0u; p < i; p++) {
            if (keys[p].pid == pid) { seen = true; break; }
        }
        if (seen) continue;

        uint64_t app_mru = keys[i].app_mru;
        bool covered = false;
        size_t rep = n;
        for (size_t j = i; j < n; j++) {
            if (keys[j].pid != pid) continue;
            if (app_mru > 0u && keys[j].win_mru >= app_mru) covered = true;
            if (rep == n) { rep = j; continue; }
            const SbWinRankKey *c = &keys[j];
            const SbWinRankKey *b = &keys[rep];
            bool c_vis = sb_win_key_on_screen(c) && !sb_win_key_parked(c);
            bool b_vis = sb_win_key_on_screen(b) && !sb_win_key_parked(b);
            bool better = false;
            if (c->is_app_focused != b->is_app_focused) {
                better = c->is_app_focused;
            } else if (c_vis != b_vis) {
                better = c_vis;
            } else if (!c_vis && c->win_mru != b->win_mru) {
                better = c->win_mru > b->win_mru;
            } else if (c->z_rank != b->z_rank) {
                better = c->z_rank < b->z_rank;
            }
            if (better) rep = j;
        }
        if (app_mru > 0u && !covered && rep < n && keys[rep].eff_mru < app_mru) {
            keys[rep].eff_mru = app_mru;
        }

        // On cold MRU (eff_mru == 0), promote an app's AX-focused window to the lowest z_rank
        // among its siblings in the same visibility bucket without reordering other apps.
        for (size_t j = i; j < n; j++) {
            if (keys[j].pid != pid || !keys[j].is_app_focused || keys[j].eff_mru != 0u) continue;
            bool j_on = sb_win_key_on_screen(&keys[j]);
            size_t min_ix = j;
            for (size_t k = i; k < n; k++) {
                if (keys[k].pid != pid || keys[k].eff_mru != 0u) continue;
                if (keys[k].tier != keys[j].tier || sb_win_key_on_screen(&keys[k]) != j_on) continue;
                if (keys[k].z_rank < keys[min_ix].z_rank) min_ix = k;
            }
            if (min_ix != j) {
                uint32_t tmp = keys[j].z_rank;
                keys[j].z_rank = keys[min_ix].z_rank;
                keys[min_ix].z_rank = tmp;
            }
            break;
        }
    }

    // Pin the frontmost app's single active on-screen window to tier 0 (row 0). When the frontmost
    // app has no on-screen window, demote its off-Space windows to tier 2 so row 0 stays the most
    // recent window to switch to (#1815).
    if (front_pid <= 0) return;
    size_t active = n;
    for (size_t i = 0u; i < n; i++) {
        if (keys[i].pid != front_pid) continue;
        if (!sb_win_key_on_screen(&keys[i]) || sb_win_key_parked(&keys[i])) continue;
        if (active == n) { active = i; continue; }
        const SbWinRankKey *c = &keys[i];
        const SbWinRankKey *b = &keys[active];
        bool better = (c->is_app_focused != b->is_app_focused) ? c->is_app_focused
            : (c->eff_mru != b->eff_mru) ? (c->eff_mru > b->eff_mru)
            : (c->z_rank < b->z_rank);
        if (better) active = i;
    }
    if (active < n) {
        keys[active].tier = 0u;
    } else {
        for (size_t i = 0u; i < n; i++) {
            if (keys[i].pid == front_pid && !sb_win_key_on_screen(&keys[i])) keys[i].tier = 2u;
        }
    }
}

static inline int sb_win_rank_compare(const SbWinRankKey *a, const SbWinRankKey *b) {
    if (a->tier != b->tier) return a->tier < b->tier ? -1 : 1;
    if (a->eff_mru != b->eff_mru) return a->eff_mru > b->eff_mru ? -1 : 1;
    if (a->win_mru != b->win_mru) return a->win_mru > b->win_mru ? -1 : 1;
    bool a_on = sb_win_key_on_screen(a);
    bool b_on = sb_win_key_on_screen(b);
    if (a_on != b_on) return a_on ? -1 : 1;
    if (a->z_rank != b->z_rank) return a->z_rank < b->z_rank ? -1 : 1;
    return 0;
}

// --- Exact-window focus sequencing (#2031) ---------------------------------------------------

typedef struct {
    void *ctx;
    bool (*app_alive)(void *ctx);
    void (*unhide_if_hidden)(void *ctx);
    bool (*find_exact)(void *ctx, uint32_t wid);
    void (*unminimize_if_needed)(void *ctx);
    void (*raise_and_make_main)(void *ctx);
    void (*arm_explicit_guard)(void *ctx, uint32_t wid);
    void (*clear_explicit_guard)(void *ctx);
    // Returns true when an activation request was sent (false when the app was already active).
    bool (*activate_app)(void *ctx);
    void (*record_mru)(void *ctx, uint32_t wid, bool matched_exact);
    void (*release_win)(void *ctx);
} SbWinFocusIo;

// Focus a specific window without ever raising an arbitrary sibling on lookup miss:
// unhide first, match only the exact real CGWindowID, unminimize and pre-raise to avoid flashing
// a sibling, activate the app, retry the exact lookup once if it missed while hidden/inactive,
// and re-apply main + raise after activation so AppKit/Chromium/Electron keep the target in front.
static inline bool sb_win_dispatch_focus(uint32_t wid, bool can_match_exact, const SbWinFocusIo *io) {
    if (!io->app_alive(io->ctx)) return false;
    io->unhide_if_hidden(io->ctx);
    bool real_wid = can_match_exact && sb_win_is_real_wid(wid);
    bool matched = real_wid && io->find_exact(io->ctx, wid);
    if (matched) {
        io->unminimize_if_needed(io->ctx);
        io->raise_and_make_main(io->ctx);
    }
    if (real_wid && io->arm_explicit_guard) io->arm_explicit_guard(io->ctx, wid);
    bool did_activate = io->activate_app(io->ctx);
    bool matched_after = false;
    if (!matched && real_wid) {
        matched = io->find_exact(io->ctx, wid);
        if (matched) {
            matched_after = true;
            io->unminimize_if_needed(io->ctx);
        }
    }
    if (matched) {
        if (did_activate || matched_after) io->raise_and_make_main(io->ctx);
        io->record_mru(io->ctx, wid, true);
        io->release_win(io->ctx);
    } else {
        if (real_wid && io->clear_explicit_guard) io->clear_explicit_guard(io->ctx);
        io->record_mru(io->ctx, 0u, false);
    }
    return matched;
}

#ifdef SB_WIN_ACTIONS_MAC_IMPL
#include <errno.h>
#include <signal.h>
#include <unistd.h>

typedef AXUIElementRef (*SbWinFindExactFn)(pid_t pid, uint32_t wid);

static inline bool sb_win_cg_window_alive(pid_t pid, uint32_t wid32) {
    if (pid <= 0 || !sb_win_is_real_wid(wid32)) return false;
    CFArrayRef info = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, (CGWindowID)wid32);
    if (!info) return true;
    bool alive = false;
    CFIndex n = CFArrayGetCount(info);
    for (CFIndex i = 0; i < n; i++) {
        NSDictionary *d = (__bridge NSDictionary *)CFArrayGetValueAtIndex(info, i);
        NSNumber *num = d[(__bridge NSString *)kCGWindowNumber];
        NSNumber *owner = d[(__bridge NSString *)kCGWindowOwnerPID];
        if (num && owner && num.unsignedIntValue == wid32 && owner.intValue == (int)pid) {
            alive = true;
            break;
        }
    }
    CFRelease(info);
    return alive;
}

static inline bool sb_win_pid_still_running(void *raw) {
    pid_t pid = *(const pid_t *)raw;
    if (pid <= 0) return false;
    if (kill(pid, 0) != 0 && errno == ESRCH) return false;
    NSRunningApplication *cur = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    return cur != nil && !cur.terminated;
}

typedef struct {
    pid_t            pid;
    uint32_t         wid;
    SbWinFindExactFn find_exact;
} SbWinClosePollCtx;

static inline bool sb_win_window_still_open(void *raw) {
    SbWinClosePollCtx *c = (SbWinClosePollCtx *)raw;
    if (!sb_win_pid_still_running(&c->pid)) return false;
    if (!sb_win_cg_window_alive(c->pid, c->wid)) return false;
    AXUIElementRef win = c->find_exact(c->pid, c->wid);
    if (!win) return false;
    CFRelease(win);
    return true;
}

static inline void sb_win_sleep_poll_step(void *raw) {
    (void)raw;
    usleep(SB_WIN_CLOSE_POLL_US);
}

typedef void (*SbWinPublishFn)(uint64_t target);

typedef struct {
    __unsafe_unretained NSRunningApplication *app;
    pid_t            pid;
    uint32_t         wid;
    uint64_t         target;
    SbWinFindExactFn find_exact;
    bool (*is_minimized)(AXUIElementRef win, CFStringRef attr);
    SbWinPublishFn   publish;
} SbWinMacCtx;

static inline bool sb_win_mac_app_alive(void *raw) {
    SbWinMacCtx *c = (SbWinMacCtx *)raw;
    return c->app != nil && !c->app.terminated;
}

static inline bool sb_win_mac_terminate(void *raw) {
    SbWinMacCtx *c = (SbWinMacCtx *)raw;
    return [c->app terminate] == YES;
}

static inline bool sb_win_mac_press_close_exact(void *raw, uint32_t wid) {
    SbWinMacCtx *c = (SbWinMacCtx *)raw;
    AXUIElementRef win = c->find_exact(c->pid, wid);
    if (!win) return false;
    AXUIElementSetMessagingTimeout(win, 0.15f);
    CFTypeRef btn = NULL;
    bool pressed = false;
    if (AXUIElementCopyAttributeValue(win, kAXCloseButtonAttribute, &btn) == kAXErrorSuccess && btn) {
        pressed = (AXUIElementPerformAction((AXUIElementRef)btn, kAXPressAction) == kAXErrorSuccess);
        CFRelease(btn);
    }
    CFRelease(win);
    return pressed;
}

static inline bool sb_win_mac_toggle_minimize_exact(void *raw, uint32_t wid) {
    SbWinMacCtx *c = (SbWinMacCtx *)raw;
    AXUIElementRef win = c->find_exact(c->pid, wid);
    if (!win) return false;
    AXUIElementSetMessagingTimeout(win, 0.15f);
    bool cur = c->is_minimized(win, kAXMinimizedAttribute);
    AXError err = AXUIElementSetAttributeValue(win, kAXMinimizedAttribute,
                                               cur ? kCFBooleanFalse : kCFBooleanTrue);
    CFRelease(win);
    return err == kAXErrorSuccess;
}

static inline void sb_win_mac_publish_now(void *raw) {
    SbWinMacCtx *c = (SbWinMacCtx *)raw;
    if (c->publish) c->publish(c->target);
}

// Poll off the serial action queue so a subsequent Focus (for example, to answer a save prompt)
// is never blocked behind the 500 ms close/quit wait.
static inline void sb_win_mac_wait_and_publish(void *raw, bool is_quit) {
    SbWinMacCtx *c = (SbWinMacCtx *)raw;
    pid_t pid = c->pid;
    uint32_t wid = c->wid;
    uint64_t target = c->target;
    SbWinFindExactFn find_exact = c->find_exact;
    SbWinPublishFn publish = c->publish;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            if (is_quit) {
                pid_t p = pid;
                (void)sb_win_poll_until_gone(&p, sb_win_pid_still_running,
                                             sb_win_sleep_poll_step, SB_WIN_CLOSE_POLL_STEPS);
            } else {
                SbWinClosePollCtx pc = { .pid = pid, .wid = wid, .find_exact = find_exact };
                (void)sb_win_poll_until_gone(&pc, sb_win_window_still_open,
                                             sb_win_sleep_poll_step, SB_WIN_CLOSE_POLL_STEPS);
            }
            if (publish) publish(target);
        }
    });
}

static inline void sb_win_mac_run_mutation(uint64_t op, NSRunningApplication *app, pid_t pid,
                                           uint32_t wid, uint64_t target,
                                           SbWinFindExactFn find_exact,
                                           bool (*is_minimized)(AXUIElementRef, CFStringRef),
                                           SbWinPublishFn publish) {
    SbWinMacCtx ctx = {
        .app = app,
        .pid = pid,
        .wid = wid,
        .target = target,
        .find_exact = find_exact,
        .is_minimized = is_minimized,
        .publish = publish,
    };
    SbWinActionIo io = {
        .ctx = &ctx,
        .app_alive = sb_win_mac_app_alive,
        .terminate_app = sb_win_mac_terminate,
        .press_close_exact = sb_win_mac_press_close_exact,
        .toggle_minimize_exact = sb_win_mac_toggle_minimize_exact,
        .wait_and_publish = sb_win_mac_wait_and_publish,
        .publish_now = sb_win_mac_publish_now,
    };
    sb_win_dispatch_mutation(op, wid, &io);
}

typedef AXError (*SbWinGetWidFn)(AXUIElementRef element, CGWindowID *out);
typedef bool (*SbWinIsListedFn)(AXUIElementRef element);

// Resolve the CGWindowID of `pid`'s focused or main AX window without falling back to
// `kAXWindowsAttribute[0]`, so an unknown focus state never attributes MRU to a random sibling.
static inline uint32_t sb_win_mac_copy_focused_wid(AXUIElementRef app_el, SbWinGetWidFn get_wid,
                                                   SbWinIsListedFn is_listed) {
    if (!app_el || !get_wid) return 0u;
    const CFStringRef attrs[2] = { kAXFocusedWindowAttribute, kAXMainWindowAttribute };
    for (int i = 0; i < 2; i++) {
        CFTypeRef v = NULL;
        AXError err = AXUIElementCopyAttributeValue(app_el, attrs[i], &v);
        if (err == kAXErrorCannotComplete || err == kAXErrorInvalidUIElement) { if (v) CFRelease(v); break; }
        if (err != kAXErrorSuccess || !v) continue;
        uint32_t out = 0u;
        if (CFGetTypeID(v) == AXUIElementGetTypeID()) {
            AXUIElementRef w = (AXUIElementRef)v;
            AXUIElementSetMessagingTimeout(w, 0.025f);
            CGWindowID cwid = 0u;
            if ((!is_listed || is_listed(w))
                && get_wid(w, &cwid) == kAXErrorSuccess && sb_win_is_real_wid(cwid)) {
                out = (uint32_t)cwid;
            }
        }
        CFRelease(v);
        if (out != 0u) return out;
    }
    return 0u;
}

static inline uint32_t sb_win_mac_focused_wid_for_pid(pid_t pid, float timeout_s,
                                                      SbWinGetWidFn get_wid,
                                                      SbWinIsListedFn is_listed) {
    if (pid <= 0 || !AXIsProcessTrusted() || !get_wid) return 0u;
    AXUIElementRef app_el = AXUIElementCreateApplication(pid);
    if (!app_el) return 0u;
    AXUIElementSetMessagingTimeout(app_el, timeout_s);
    uint32_t wid = sb_win_mac_copy_focused_wid(app_el, get_wid, is_listed);
    CFRelease(app_el);
    return wid;
}

static inline AXUIElementRef sb_win_mac_match_focused_exact(AXUIElementRef app_el, uint32_t wid,
                                                            SbWinGetWidFn get_wid) {
    if (!app_el || !get_wid || !sb_win_is_real_wid(wid)) return NULL;
    const CFStringRef attrs[2] = { kAXFocusedWindowAttribute, kAXMainWindowAttribute };
    for (int i = 0; i < 2; i++) {
        CFTypeRef v = NULL;
        if (AXUIElementCopyAttributeValue(app_el, attrs[i], &v) != kAXErrorSuccess || !v) continue;
        CGWindowID cwid = 0u;
        if (CFGetTypeID(v) == AXUIElementGetTypeID()
            && get_wid((AXUIElementRef)v, &cwid) == kAXErrorSuccess && (uint32_t)cwid == wid) {
            return (AXUIElementRef)v;
        }
        CFRelease(v);
    }
    return NULL;
}

typedef struct {
    __unsafe_unretained NSRunningApplication *app;
    pid_t            pid;
    AXUIElementRef   win;
    pthread_mutex_t *mru_mu;
    SbWinMru        *mru;
    SbWinFindExactFn find_exact;
    bool (*is_bool_true)(AXUIElementRef, CFStringRef);
    void (*unhide)(NSRunningApplication *);
    void (*raise)(AXUIElementRef);
    bool (*activate)(NSRunningApplication *, pid_t);
} SbWinFocusMacCtx;

static inline bool sb_win_mac_f_alive(void *r) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    return c->app != nil && !c->app.terminated;
}
static inline void sb_win_mac_f_unhide(void *r) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    c->unhide(c->app);
}
static inline bool sb_win_mac_f_find(void *r, uint32_t wid) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    c->win = c->find_exact(c->pid, wid);
    if (c->win) AXUIElementSetMessagingTimeout(c->win, 0.15f);
    return c->win != NULL;
}
static inline void sb_win_mac_f_unmin(void *r) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    if (c->win && c->is_bool_true(c->win, kAXMinimizedAttribute)) {
        (void)AXUIElementSetAttributeValue(c->win, kAXMinimizedAttribute, kCFBooleanFalse);
    }
}
static inline void sb_win_mac_f_raise(void *r) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    if (c->win) c->raise(c->win);
}
static inline void sb_win_mac_f_arm(void *r, uint32_t wid) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(c->mru_mu);
    sb_win_mru_arm_explicit(c->mru, wid, (int32_t)c->pid, now_ns, SB_WIN_EXPLICIT_GUARD_NS);
    pthread_mutex_unlock(c->mru_mu);
}
static inline void sb_win_mac_f_clear(void *r) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    pthread_mutex_lock(c->mru_mu);
    sb_win_mru_clear_explicit(c->mru, (int32_t)c->pid);
    pthread_mutex_unlock(c->mru_mu);
}
static inline bool sb_win_mac_f_activate(void *r) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    return c->activate(c->app, c->pid);
}
static inline void sb_win_mac_f_record(void *r, uint32_t wid, bool matched) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    pthread_mutex_lock(c->mru_mu);
    if (matched) sb_win_mru_bump_win(c->mru, wid, (int32_t)c->pid);
    else (void)sb_win_mru_bump_pid(c->mru, (int32_t)c->pid);
    pthread_mutex_unlock(c->mru_mu);
}
static inline void sb_win_mac_f_release(void *r) {
    SbWinFocusMacCtx *c = (SbWinFocusMacCtx *)r;
    if (c->win) { CFRelease(c->win); c->win = NULL; }
}
static inline void sb_win_mac_run_focus(SbWinFocusMacCtx *ctx, uint32_t wid, bool can_match_exact) {
    SbWinFocusIo io = {
        .ctx = ctx, .app_alive = sb_win_mac_f_alive, .unhide_if_hidden = sb_win_mac_f_unhide,
        .find_exact = sb_win_mac_f_find, .unminimize_if_needed = sb_win_mac_f_unmin,
        .raise_and_make_main = sb_win_mac_f_raise, .arm_explicit_guard = sb_win_mac_f_arm,
        .clear_explicit_guard = sb_win_mac_f_clear, .activate_app = sb_win_mac_f_activate,
        .record_mru = sb_win_mac_f_record, .release_win = sb_win_mac_f_release,
    };
    (void)sb_win_dispatch_focus(wid, can_match_exact, &io);
}

// Single-process AXObserver tracker for the currently frontmost app so in-app window switches
// (clicks or Cmd+`) update per-window MRU while the app is still active.
typedef struct {
    AXObserverRef    obs;
    pid_t            pid;
    _Atomic uint64_t gen;
} SbWinFocusWatch;

static inline void sb_win_mac_watch_detach_main(SbWinFocusWatch *w) {
    if (!w->obs) return;
    CFRunLoopSourceRef src = AXObserverGetRunLoopSource(w->obs);
    if (src) CFRunLoopRemoveSource(CFRunLoopGetMain(), src, kCFRunLoopDefaultMode);
    CFRelease(w->obs);
    w->obs = NULL;
    w->pid = 0;
}

static inline void sb_win_mac_watch_install_async(SbWinFocusWatch *w, dispatch_queue_t q, pid_t pid,
                                                  AXObserverCallback cb, SbWinGetWidFn get_wid,
                                                  SbWinIsListedFn is_listed,
                                                  void (*on_focused)(uint32_t wid, pid_t pid)) {
    uint64_t gen = atomic_fetch_add(&w->gen, 1uLL) + 1uLL;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (w->pid != pid) sb_win_mac_watch_detach_main(w);
    });
    if (pid <= 0 || pid == getpid()) return;
    dispatch_async(q, ^{
        @autoreleasepool {
            uint32_t wid = sb_win_mac_focused_wid_for_pid(pid, 0.05f, get_wid, is_listed);
            if (on_focused) on_focused(wid, pid);
            if (!AXIsProcessTrusted() || !get_wid || atomic_load(&w->gen) != gen) return;
            AXObserverRef obs = NULL;
            if (AXObserverCreate(pid, cb, &obs) != kAXErrorSuccess || !obs) return;
            AXUIElementRef app_el = AXUIElementCreateApplication(pid);
            if (!app_el) { CFRelease(obs); return; }
            AXUIElementSetMessagingTimeout(app_el, 0.05f);
            void *ref = (void *)(intptr_t)pid;
            AXError e1 = AXObserverAddNotification(obs, app_el, kAXFocusedWindowChangedNotification, ref);
            AXError e2 = AXObserverAddNotification(obs, app_el, kAXMainWindowChangedNotification, ref);
            CFRelease(app_el);
            if (e1 != kAXErrorSuccess && e2 != kAXErrorSuccess) { CFRelease(obs); return; }
            dispatch_async(dispatch_get_main_queue(), ^{
                if (atomic_load(&w->gen) != gen) { CFRelease(obs); return; }
                sb_win_mac_watch_detach_main(w);
                CFRunLoopSourceRef src = AXObserverGetRunLoopSource(obs);
                if (src) CFRunLoopAddSource(CFRunLoopGetMain(), src, kCFRunLoopDefaultMode);
                w->obs = obs;
                w->pid = pid;
            });
        }
    });
}
#endif
