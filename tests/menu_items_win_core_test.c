// clang -std=c23 -O2 -Wall -Wextra -Werror tests/menu_items_win_core_test.c -o .build/menu_items_win_core_test
// Pure checks for Windows menu-items depth, WM_INITMENUPOPUP timeout, and system-menu detection.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/menu_items_win_core.h"

static void test_depth_helpers(void) {
    assert(mi_top_level_depth() == 0u);
    assert(mi_can_descend(0u));
    assert(mi_can_descend(MI_MAX_DEPTH - 1u));
    assert(!mi_can_descend(MI_MAX_DEPTH));
    assert(mi_child_depth(0u) == 1u);
}

static void test_init_popup_timeout(void) {
    // #1868: bounded per-popup timeout respects remaining deadline and stops once expired.
    assert(mi_init_popup_timeout_ms(100u, 500u) == MI_INIT_POPUP_TIMEOUT_MS);
    assert(mi_init_popup_timeout_ms(100u, 150u) == MI_INIT_POPUP_TIMEOUT_MS);
    assert(mi_init_popup_timeout_ms(100u, 125u) == 25u);
    assert(mi_init_popup_timeout_ms(100u, 101u) == 1u);
    assert(mi_init_popup_timeout_ms(100u, 100u) == 0u);
    assert(mi_init_popup_timeout_ms(200u, 100u) == 0u);
    assert(mi_init_popup_timeout_ms(0u, UINT64_MAX) == MI_INIT_POPUP_TIMEOUT_MS);
}

static void test_system_menu_bar_detection(void) {
    // #1931: AutomationId "SystemMenuBar" identifies the non-client window menu in every locale.
    assert(mi_is_system_menu_bar("SystemMenuBar", "System", "System", 1u, MI_CT_TITLE_BAR));
    assert(mi_is_system_menu_bar("SystemMenuBar", "\xE7\xB3\xBB\xE7\xBB\x9F",
                                 "\xE7\xB3\xBB\xE7\xBB\x9F", 1u, MI_CT_TITLE_BAR));
    assert(mi_is_system_menu_bar("SystemMenuBar", "\xEC\x8B\x9C\xEC\x8A\xA4\xED\x85\x9C",
                                 "\xEC\x8B\x9C\xEC\x8A\xA4\xED\x85\x9C", 1u, 0));
    assert(mi_is_system_menu_bar("SystemMenuBar", "Sistema", "Sistema", 1u, 0));
    assert(mi_is_system_menu_bar("SystemMenuBar", NULL, NULL, 0u, 0));

    // App-owned menu bars with their own AutomationId are never skipped, even with one item
    // or a single menu literally named "System".
    assert(!mi_is_system_menu_bar("MenuBar", "Application", "File", 1u, 50032));
    assert(!mi_is_system_menu_bar("MenuBar", "Application", "System", 1u, 50032));
    assert(!mi_is_system_menu_bar("menuStrip1", "menuStrip1", "File", 1u, 50032));
    assert(!mi_is_system_menu_bar("AppMenuBar", "Menu", "File", 1u, MI_CT_TITLE_BAR));

    // When a provider omits AutomationId, a single-item bar inside TitleBar is still skipped
    // in any language, while a multi-item custom title-bar menu or a window-level single-item
    // app menu bar stays visible.
    assert(mi_is_system_menu_bar("", "\xE7\xB3\xBB\xE7\xBB\x9F",
                                 "\xE7\xB3\xBB\xE7\xBB\x9F", 1u, MI_CT_TITLE_BAR));
    assert(mi_is_system_menu_bar(NULL, "Sistema", "Sistema", 1u, MI_CT_TITLE_BAR));
    assert(!mi_is_system_menu_bar("", "", "File", 4u, MI_CT_TITLE_BAR));
    assert(!mi_is_system_menu_bar("", "", "File", 1u, 50032));
    assert(!mi_is_system_menu_bar("", "Menu", "File", 1u, 0));

    // Legacy fallback when AutomationId and TitleBar parent are both absent.
    assert(mi_is_system_menu_bar("", "System", "System", 1u, 0));
    assert(!mi_is_system_menu_bar("", "System", "File", 2u, 0));
}

int main(void) {
    test_depth_helpers();
    test_init_popup_timeout();
    test_system_menu_bar_detection();
    printf("menu_items_win_core_test: ok\n");
    return 0;
}
