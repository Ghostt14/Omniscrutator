// clang -std=c23 -O2 -Wall -Wextra -Werror tests/accessibility_win_core_test.c -o .build/accessibility_win_core_test
// Pure unit tests for locale-independent browser tab close-button matching (#1340).
#include <assert.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/accessibility_win_core.h"

int main(void) {
    // Language-independent UIA ClassName / AutomationId (covers every locale, even unlisted ones).
    assert(sb_tab_is_close_button(L"TabCloseButton", NULL, L"Funga"));
    assert(sb_tab_is_close_button(L"TabCloseButton", L"", NULL));
    assert(sb_tab_is_close_button(L"tab-close-button close-icon", NULL, L"Loka"));
    assert(sb_tab_is_close_button(NULL, L"CloseTabButton", L""));
    assert(sb_tab_is_close_button(NULL, L"tab-close-button", NULL));

    // Localized fallback names when class metadata is omitted.
    assert(sb_tab_is_close_button(NULL, NULL, L"Close"));
    assert(sb_tab_is_close_button(NULL, NULL, L"close tab"));
    assert(sb_tab_is_close_button(NULL, NULL, L"Schlie\u00dfen"));
    assert(sb_tab_is_close_button(NULL, NULL, L"Tab schlie\u00dfen"));
    assert(sb_tab_is_close_button(NULL, NULL, L"Fermer"));
    assert(sb_tab_is_close_button(NULL, NULL, L"Fermer l'onglet"));
    assert(sb_tab_is_close_button(NULL, NULL, L"Fermer l\u2019onglet"));
    assert(sb_tab_is_close_button(NULL, NULL, L"Cerrar"));
    assert(sb_tab_is_close_button(NULL, NULL, L"Cerrar pesta\u00f1a"));
    assert(sb_tab_is_close_button(NULL, NULL, L"Zamknij kart\u0119"));
    assert(sb_tab_is_close_button(NULL, NULL, L"\u9589\u3058\u308b"));
    assert(sb_tab_is_close_button(NULL, NULL, L"\u5173\u95ed"));
    assert(sb_tab_is_close_button(NULL, NULL, L"\u0417\u0430\u043a\u0440\u044b\u0442\u044c"));
    assert(sb_tab_is_close_button(NULL, NULL, L"\u0625\u063a\u0644\u0627\u0642"));
    assert(sb_tab_is_close_button(NULL, NULL, L"\u05e1\u05d2\u05d9\u05e8\u05d4"));

    // Non-close buttons (such as a pinned tab's audio mute button) must never match.
    assert(!sb_tab_is_close_button(L"AlertIndicatorButton", NULL, L"Mute tab"));
    assert(!sb_tab_is_close_button(L"AlertIndicatorButton", L"CloseButton", L"Close"));
    assert(!sb_tab_is_close_button(L"tab-icon-sound soundplaying", NULL, L"Close"));
    assert(!sb_tab_is_close_button(L"not-tab-close-button", NULL, L"Mute"));
    assert(!sb_tab_is_close_button(NULL, NULL, L"Mute site"));
    assert(!sb_tab_is_close_button(NULL, NULL, L"Close all tabs"));
    assert(!sb_tab_is_close_button(NULL, NULL, L""));
    assert(!sb_tab_is_close_button(NULL, NULL, NULL));

    // Context read mode: headless or destroyed panel always fails closed.
    const SbAxReadState base = {
        .has_panel = true,
        .panel_visible = false,
        .has_cached = true,
        .panel_hwnd = 0x100u,
        .fg_hwnd = 0x200u,
        .fg_pid = 2000u,
        .self_pid = 1000u,
        .cached_hwnd = 0x200u,
        .cached_pid = 2000u,
    };
    SbAxReadState s = base;
    s.has_panel = false;
    assert(sb_ax_read_mode(s) == SB_AX_READ_NONE);

    // Visible panel preserves the cached summon snapshot (including selection text).
    s = base;
    s.panel_visible = true;
    s.fg_hwnd = 0u;
    s.fg_pid = 0u;
    assert(sb_ax_read_mode(s) == SB_AX_READ_CACHED);
    s.fg_hwnd = 0x100u;
    s.fg_pid = 1000u;
    assert(sb_ax_read_mode(s) == SB_AX_READ_CACHED);
    s.has_cached = false;
    assert(sb_ax_read_mode(s) == SB_AX_READ_NONE);

    // Hidden panel fails closed when foreground is NULL, the panel, unknown PID, or self.
    s = base;
    s.fg_hwnd = 0u;
    assert(sb_ax_read_mode(s) == SB_AX_READ_NONE);
    s = base;
    s.fg_hwnd = 0x100u;
    assert(sb_ax_read_mode(s) == SB_AX_READ_NONE);
    s = base;
    s.fg_pid = 0u;
    assert(sb_ax_read_mode(s) == SB_AX_READ_NONE);
    s = base;
    s.fg_hwnd = 0x150u;
    s.fg_pid = 1000u;
    assert(sb_ax_read_mode(s) == SB_AX_READ_NONE);

    // Hidden panel keeps a cached snapshot only when both HWND and PID still match
    // (preserving completed AI-command selection captures for the same window).
    assert(sb_ax_read_mode(base) == SB_AX_READ_CACHED);

    // Hidden panel switches to live metadata on a different window, different PID,
    // same-PID UWP host window switch, recycled HWND, or empty cache.
    s = base;
    s.fg_hwnd = 0x300u;
    s.fg_pid = 3000u;
    assert(sb_ax_read_mode(s) == SB_AX_READ_LIVE);
    s = base;
    s.fg_hwnd = 0x300u;
    assert(sb_ax_read_mode(s) == SB_AX_READ_LIVE);
    s = base;
    s.fg_pid = 3000u;
    assert(sb_ax_read_mode(s) == SB_AX_READ_LIVE);
    s = base;
    s.has_cached = false;
    assert(sb_ax_read_mode(s) == SB_AX_READ_LIVE);

    printf("accessibility_win_core_test: ok\n");
    return 0;
}
