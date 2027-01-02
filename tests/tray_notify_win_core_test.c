// clang -std=c23 -O2 -Wall -Wextra -Werror tests/tray_notify_win_core_test.c -o .build/tray_notify_win_core_test
// Pure unit tests for Windows tray balloon FIFO queueing (#859) and click URL tracking (#864).
// No Win32, desktop, or live tray icon.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "../libs/switchblade_host/win/tray_notify_win_core.h"

static TrayNotifyText make_item(const wchar_t *title, const wchar_t *body, const wchar_t *url, bool sound) {
    TrayNotifyText t = { 0 };
    if (title) {
        size_t n = wcslen(title);
        assert(n < SB_TRAY_TITLE_CAP);
        memcpy(t.title, title, (n + 1u) * sizeof(wchar_t));
    }
    if (body) {
        size_t n = wcslen(body);
        assert(n < SB_TRAY_BODY_CAP);
        memcpy(t.body, body, (n + 1u) * sizeof(wchar_t));
    }
    if (url) {
        size_t n = wcslen(url);
        assert(n < SB_TRAY_URL_CAP);
        memcpy(t.url, url, (n + 1u) * sizeof(wchar_t));
    }
    t.sound = sound;
    return t;
}

static void test_simultaneous_notifications_preserve_fifo(void) {
    TrayNotifyQueue q = { 0 };
    TrayNotifyText a = make_item(L"Design sync", L"Join Zoom", L"https://zoom.us/j/111", true);
    TrayNotifyText b = make_item(L"Hiring panel", L"Join Meet", L"https://meet.google.com/abc-defg-hij", true);
    TrayNotifyText c = make_item(L"Timer", L"Tea finished", NULL, false);

    assert(tray_notify_push(&q, &a));
    assert(tray_notify_push(&q, &b));
    assert(tray_notify_push(&q, &c));
    assert(q.count == 3u);

    TrayNotifyText out = { 0 };
    assert(tray_notify_pop(&q, &out));
    assert(wcscmp(out.title, L"Design sync") == 0);
    assert(wcscmp(out.url, L"https://zoom.us/j/111") == 0);
    assert(out.sound);
    // Popped slot is wiped.
    assert(q.items[0].title[0] == L'\0' && q.items[0].url[0] == L'\0');

    assert(tray_notify_pop(&q, &out));
    assert(wcscmp(out.title, L"Hiring panel") == 0);
    assert(wcscmp(out.url, L"https://meet.google.com/abc-defg-hij") == 0);

    assert(tray_notify_pop(&q, &out));
    assert(wcscmp(out.title, L"Timer") == 0);
    assert(wcscmp(out.body, L"Tea finished") == 0);
    assert(out.url[0] == L'\0' && !out.sound);

    assert(!tray_notify_pop(&q, &out));
    assert(q.count == 0u);
}

static void test_notify_queue_wrap_full_rollback_and_clear(void) {
    TrayNotifyQueue q = { 0 };
    TrayNotifyText out = { 0 };

    // Advance head past zero to exercise ring wrap-around.
    for (size_t i = 0u; i < 10u; i++) {
        TrayNotifyText t = make_item(L"Warm", L"Body", NULL, false);
        assert(tray_notify_push(&q, &t));
        assert(tray_notify_pop(&q, &out));
    }
    assert(q.head == 10u && q.count == 0u);

    // Fill to capacity; the next push fails without overwriting unread items.
    for (size_t i = 0u; i < SB_TRAY_NOTIFY_CAP; i++) {
        wchar_t title[32];
        assert(swprintf(title, 32u, L"Item %zu", i) > 0);
        TrayNotifyText t = make_item(title, L"Body", NULL, true);
        assert(tray_notify_push(&q, &t));
    }
    TrayNotifyText extra = make_item(L"Overflow", L"Body", NULL, true);
    assert(!tray_notify_push(&q, &extra));
    assert(q.count == SB_TRAY_NOTIFY_CAP);

    // Rolling back the tail (failed PostMessageW) removes only the newest item.
    tray_notify_pop_back(&q);
    assert(q.count == SB_TRAY_NOTIFY_CAP - 1u);
    for (size_t i = 0u; i < SB_TRAY_NOTIFY_CAP - 1u; i++) {
        wchar_t want[32];
        assert(swprintf(want, 32u, L"Item %zu", i) > 0);
        assert(tray_notify_pop(&q, &out));
        assert(wcscmp(out.title, want) == 0);
    }
    assert(!tray_notify_pop(&q, &out));

    // Clear wipes queued entries and resets counters.
    assert(tray_notify_push(&q, &extra));
    tray_notify_clear(&q);
    assert(q.head == 0u && q.count == 0u);
    assert(!tray_notify_pop(&q, &out));
}

static void test_link_queue_overlapping_balloons(void) {
    TrayLinkQueue q = { 0 };
    wchar_t link[SB_TRAY_URL_CAP];

    // Control: single reminder.
    tray_link_push(&q, L"https://zoom.us/j/111");
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(wcscmp(link, L"https://zoom.us/j/111") == 0);
    assert(q.count == 0u);

    // A: timer finishes while a reminder is shown.
    tray_link_push(&q, L"https://zoom.us/j/111");
    tray_link_push(&q, NULL);
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(wcscmp(link, L"https://zoom.us/j/111") == 0);
    assert(q.count == 1u); // hidden tray icon must stay alive for the waiting balloon
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(link[0] == L'\0');
    assert(q.count == 0u);

    // B: reminder waits behind a timer; timer timeout must not erase the reminder's link.
    tray_link_push(&q, L"");
    tray_link_push(&q, L"https://zoom.us/j/111");
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(link[0] == L'\0');
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(wcscmp(link, L"https://zoom.us/j/111") == 0);

    // C: two reminders queued together; each click opens its own meeting.
    tray_link_push(&q, L"https://zoom.us/j/111");
    tray_link_push(&q, L"https://meet.google.com/abc-defg-hij");
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(wcscmp(link, L"https://zoom.us/j/111") == 0);
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(wcscmp(link, L"https://meet.google.com/abc-defg-hij") == 0);
    assert(!tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(link[0] == L'\0');
}

static void test_link_queue_oversized_overflow_and_clear(void) {
    TrayLinkQueue q = { 0 };
    wchar_t link[SB_TRAY_URL_CAP];

    // Oversized URL still occupies an empty slot so later balloons stay aligned.
    wchar_t huge[SB_TRAY_URL_CAP + 4u];
    for (size_t i = 0u; i < SB_TRAY_URL_CAP + 3u; i++) huge[i] = L'a';
    huge[SB_TRAY_URL_CAP + 3u] = L'\0';
    tray_link_push(&q, huge);
    tray_link_push(&q, L"https://zoom.us/j/222");
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP) && link[0] == L'\0');
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP) && wcscmp(link, L"https://zoom.us/j/222") == 0);

    // Overflow evicts the oldest entry and keeps the newest SB_TRAY_NOTIFY_CAP entries.
    for (size_t i = 0u; i < SB_TRAY_NOTIFY_CAP + 2u; i++) {
        wchar_t u[64];
        assert(swprintf(u, 64u, L"https://zoom.us/j/%zu", i) > 0);
        tray_link_push(&q, u);
    }
    assert(q.count == SB_TRAY_NOTIFY_CAP);
    assert(tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(wcscmp(link, L"https://zoom.us/j/2") == 0);

    // Icon removal / Explorer restart clears stale links.
    tray_link_clear(&q);
    assert(q.head == 0u && q.count == 0u);
    assert(!tray_link_pop(&q, link, SB_TRAY_URL_CAP));
    assert(link[0] == L'\0');
}

static void test_toast_allowed(void) {
    // #1040: matching bound host is allowed regardless of Show Tray Icon visibility.
    assert(tray_toast_allowed(1u, 1u));
    assert(tray_toast_allowed(42u, 42u));
    // Unbound/shut-down, zero, or mismatched hosts are rejected.
    assert(!tray_toast_allowed(0u, 0u));
    assert(!tray_toast_allowed(0u, 1u));
    assert(!tray_toast_allowed(1u, 0u));
    assert(!tray_toast_allowed(1u, 2u));

    // Empty dismiss requests and persistent (ttl_ms == 0) running HUDs do not queue tray balloons.
    assert(!tray_toast_should_post(0u, 0u));
    assert(!tray_toast_should_post(0u, 1800u));
    assert(!tray_toast_should_post(12u, 0u));
    assert(tray_toast_should_post(12u, 1800u));
}

static void test_toggle_guard_blur_bounce(void) {
    TrayToggleGuard g = { 0 };

    // Hidden panel: clicking the tray icon opens it.
    tray_toggle_note_down(&g, 1000u);
    assert(tray_toggle_should_post(&g, true, 1060u));

    // Panel open, taskbar steals focus on mouse-down BEFORE WM_LBUTTONDOWN arrives.
    tray_toggle_note_panel(&g, true, false, 1100u);
    tray_toggle_note_panel(&g, false, true, 3000u);
    tray_toggle_note_down(&g, 3005u);
    assert(!tray_toggle_should_post(&g, true, 3080u));
    // Immediately clicking again opens the panel (the blur-hide was consumed once).
    tray_toggle_note_down(&g, 3150u);
    assert(tray_toggle_should_post(&g, true, 3200u));

    // Panel open, WM_LBUTTONDOWN arrives BEFORE blur-hide, and user holds for 800 ms.
    tray_toggle_note_panel(&g, true, false, 4000u);
    tray_toggle_note_down(&g, 5000u);
    tray_toggle_note_panel(&g, false, true, 5010u);
    assert(!tray_toggle_should_post(&g, true, 5800u));

    // Shell delivers NIN_SELECT without a preceding WM_LBUTTONDOWN.
    tray_toggle_note_panel(&g, true, false, 6000u);
    tray_toggle_note_panel(&g, false, true, 7000u);
    assert(!tray_toggle_should_post(&g, true, 7120u));
    assert(tray_toggle_should_post(&g, true, 7200u));

    // Clicking elsewhere on the taskbar blurs the panel; a later tray click opens it.
    tray_toggle_note_panel(&g, true, false, 8000u);
    tray_toggle_note_panel(&g, false, true, 9000u);
    tray_toggle_note_down(&g, 9000u + SB_TRAY_BLUR_SUPPRESS_MS + 50u);
    assert(tray_toggle_should_post(&g, true, 9000u + SB_TRAY_BLUR_SUPPRESS_MS + 100u));

    // Hiding via Escape/hotkey (from_blur == false) never suppresses the next click.
    tray_toggle_note_panel(&g, true, false, 10000u);
    tray_toggle_note_panel(&g, false, false, 10500u);
    tray_toggle_note_down(&g, 10550u);
    assert(tray_toggle_should_post(&g, true, 10600u));

    // Panel still visible when NIN_SELECT arrives (no blur occurred): toggle closes it.
    tray_toggle_note_panel(&g, true, false, 11000u);
    tray_toggle_note_down(&g, 12000u);
    assert(tray_toggle_should_post(&g, true, 12050u));

    // Stale WM_LBUTTONDOWN (dragged off) does not suppress a later NIN_KEYSELECT.
    tray_toggle_note_panel(&g, true, false, 13000u);
    tray_toggle_note_down(&g, 14000u);
    tray_toggle_note_panel(&g, false, true, 14005u);
    assert(tray_toggle_should_post(&g, false, 16000u));
}

int main(void) {
    test_simultaneous_notifications_preserve_fifo();
    test_notify_queue_wrap_full_rollback_and_clear();
    test_link_queue_overlapping_balloons();
    test_link_queue_oversized_overflow_and_clear();
    test_toast_allowed();
    test_toggle_guard_blur_bounce();
    printf("tray_notify_win_core_test: ok\n");
    return 0;
}