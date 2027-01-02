// Bounded FIFO queues for Windows tray balloon notifications and their click URLs
// (tray_hotkey_win.c). No Win32 headers, so tests/tray_notify_win_core_test.c can
// compile and run on any host.
//
// - TrayNotifyQueue carries pending balloons from producer threads to the tray
//   thread (guarded by g_tray_mu in tray_hotkey_win.c) so simultaneous reminders
//   or timers do not overwrite one another (#859).
// - TrayLinkQueue tracks one click URL per balloon accepted by Shell_NotifyIconW
//   (tray thread only) in FIFO order, matching the shell's documented balloon
//   queue so dismissing or clicking a balloon pops its own URL (#864).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

#define SB_TRAY_NOTIFY_CAP 32u
#define SB_TRAY_TITLE_CAP  128u
#define SB_TRAY_BODY_CAP   544u
#define SB_TRAY_URL_CAP    512u

typedef struct {
    wchar_t title[SB_TRAY_TITLE_CAP];
    wchar_t body[SB_TRAY_BODY_CAP];
    wchar_t url[SB_TRAY_URL_CAP];
    bool sound;
} TrayNotifyText;

typedef struct {
    TrayNotifyText items[SB_TRAY_NOTIFY_CAP];
    size_t head;
    size_t count;
} TrayNotifyQueue;

typedef struct {
    wchar_t urls[SB_TRAY_NOTIFY_CAP][SB_TRAY_URL_CAP];
    size_t head;
    size_t count;
} TrayLinkQueue;

// Portable wipe that compilers cannot elide as a dead store (avoids relying on
// C23 memset_explicit availability across C runtimes).
static inline void tray_wipe(void *ptr, size_t len) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len-- > 0u) *p++ = 0u;
}

static inline bool tray_notify_push(TrayNotifyQueue *q, const TrayNotifyText *item) {
    if (!q || !item || q->count >= SB_TRAY_NOTIFY_CAP) return false;
    size_t idx = (q->head + q->count) % SB_TRAY_NOTIFY_CAP;
    q->items[idx] = *item;
    q->count++;
    return true;
}

static inline bool tray_notify_pop(TrayNotifyQueue *q, TrayNotifyText *out) {
    if (!q || !out || q->count == 0u) return false;
    *out = q->items[q->head];
    tray_wipe(&q->items[q->head], sizeof(q->items[q->head]));
    q->head = (q->head + 1u) % SB_TRAY_NOTIFY_CAP;
    q->count--;
    return true;
}

// Roll back the most recently pushed item when PostMessageW fails.
static inline void tray_notify_pop_back(TrayNotifyQueue *q) {
    if (!q || q->count == 0u) return;
    q->count--;
    size_t idx = (q->head + q->count) % SB_TRAY_NOTIFY_CAP;
    tray_wipe(&q->items[idx], sizeof(q->items[idx]));
}

static inline void tray_notify_clear(TrayNotifyQueue *q) {
    if (!q) return;
    tray_wipe(q, sizeof(*q));
}

// Record one accepted balloon's click URL (empty when none or too long) so the
// FIFO stays aligned 1-to-1 with balloons queued by the shell. If full (for
// example after suppressed balloons never delivered a dismiss event), evict the
// oldest entry so newer reminders do not stall forever.
static inline void tray_link_push(TrayLinkQueue *q, const wchar_t *url) {
    if (!q) return;
    if (q->count >= SB_TRAY_NOTIFY_CAP) {
        tray_wipe(q->urls[q->head], sizeof(q->urls[q->head]));
        q->head = (q->head + 1u) % SB_TRAY_NOTIFY_CAP;
        q->count--;
    }
    size_t idx = (q->head + q->count) % SB_TRAY_NOTIFY_CAP;
    q->urls[idx][0] = L'\0';
    if (url && url[0] != L'\0') {
        size_t n = wcslen(url);
        if (n < SB_TRAY_URL_CAP) {
            memcpy(q->urls[idx], url, (n + 1u) * sizeof(wchar_t));
        }
    }
    q->count++;
}

static inline bool tray_link_pop(TrayLinkQueue *q, wchar_t *out, size_t cap) {
    if (out && cap > 0u) out[0] = L'\0';
    if (!q || q->count == 0u) return false;
    if (out && cap > 0u) {
        size_t n = wcslen(q->urls[q->head]);
        if (n >= cap) n = cap - 1u;
        memcpy(out, q->urls[q->head], n * sizeof(wchar_t));
        out[n] = L'\0';
    }
    tray_wipe(q->urls[q->head], sizeof(q->urls[q->head]));
    q->head = (q->head + 1u) % SB_TRAY_NOTIFY_CAP;
    q->count--;
    return true;
}

static inline void tray_link_clear(TrayLinkQueue *q) {
    if (!q) return;
    tray_wipe(q, sizeof(*q));
}

// True when a command toast (switchblade_mac_ai_toast) may post through the tray
// balloon helper. Show Tray Icon being off must not suppress toasts because
// tray_balloon registers a temporary NIS_HIDDEN icon when needed (#1040); only
// an unbound, mismatched, or shut-down host is rejected.
static inline bool tray_toast_allowed(uint64_t tray_host, uint64_t host) {
    return host != 0u && tray_host == host;
}

// True when a command toast should be queued as a Windows tray balloon.
// Empty text is a dismiss request (tray_balloon would otherwise fall back to
// showing "Switchblade" as the body), and ttl_ms == 0 is a persistent running
// HUD that FIFO tray balloons cannot hold, update in place, or dismiss cleanly.
static inline bool tray_toast_should_post(uint64_t len, uint64_t ttl_ms) {
    return len > 0u && ttl_ms > 0u;
}

// Suppresses the reopen bounce when a user clicks the tray icon to close an open
// panel (#1334). Pressing the mouse button on the taskbar blurs and hides the panel
// before NIN_SELECT / WM_LBUTTONUP arrives; consuming that blur-hide once lets the
// panel stay closed while the very next click opens it again.
#define SB_TRAY_BLUR_SUPPRESS_MS 300u

typedef struct {
    bool     panel_visible;
    bool     blur_hide_pending;
    uint64_t blur_hide_ms;
    bool     down_active;
    bool     down_suppress_candidate;
} TrayToggleGuard;

static inline void tray_toggle_note_panel(
    TrayToggleGuard *g, bool visible, bool from_blur, uint64_t now_ms
) {
    if (!g) return;
    g->panel_visible = visible;
    if (visible) {
        g->blur_hide_pending = false;
        g->blur_hide_ms = 0u;
        g->down_active = false;
        g->down_suppress_candidate = false;
    } else if (from_blur) {
        g->blur_hide_pending = true;
        g->blur_hide_ms = now_ms;
    } else {
        g->blur_hide_pending = false;
        g->blur_hide_ms = 0u;
    }
}

static inline void tray_toggle_note_down(TrayToggleGuard *g, uint64_t now_ms) {
    if (!g) return;
    g->down_active = true;
    bool recent = g->blur_hide_pending && now_ms >= g->blur_hide_ms &&
                  (now_ms - g->blur_hide_ms) <= SB_TRAY_BLUR_SUPPRESS_MS;
    g->down_suppress_candidate = g->panel_visible || recent;
}

// Returns true when the tray handler should post HOTKEY_TOGGLE, or false when the
// click that just finished already dismissed the panel via blur.
static inline bool tray_toggle_should_post(
    TrayToggleGuard *g, bool from_mouse, uint64_t now_ms
) {
    if (!g) return true;
    bool had_down = from_mouse && g->down_active;
    bool down_cand = g->down_suppress_candidate;
    g->down_active = false;
    g->down_suppress_candidate = false;
    if (g->panel_visible) return true;
    if (!g->blur_hide_pending) return true;
    bool recent = now_ms >= g->blur_hide_ms &&
                  (now_ms - g->blur_hide_ms) <= SB_TRAY_BLUR_SUPPRESS_MS;
    bool suppress = had_down ? down_cand : recent;
    g->blur_hide_pending = false;
    g->blur_hide_ms = 0u;
    return !suppress;
}