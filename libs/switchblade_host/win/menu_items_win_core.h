// Pure MENU_ITEMS_V1 helpers shared by Win32, MSAA, and UI Automation walkers in
// menu_items_win.c. No Win32 headers, so unit tests can compile and run on any host.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// menu_items_parse_tsv expects top-level menu bar parents at depth 0 and their items at >= 1.
#define MI_MENU_BAR_DEPTH        0u
#define MI_MAX_DEPTH             4u
#define MI_CT_TITLE_BAR          50037
#define MI_INIT_POPUP_TIMEOUT_MS 50u

static inline unsigned mi_top_level_depth(void) {
    return MI_MENU_BAR_DEPTH;
}

static inline bool mi_can_descend(unsigned depth) {
    return depth < MI_MAX_DEPTH;
}

static inline unsigned mi_child_depth(unsigned depth) {
    return depth + 1u;
}

// Per-popup SendMessageTimeoutW budget for WM_INITMENUPOPUP, clamped to the remaining walk
// deadline and MI_INIT_POPUP_TIMEOUT_MS. Returns 0 when the deadline has already passed.
static inline unsigned mi_init_popup_timeout_ms(uint64_t now_ms, uint64_t deadline_ms) {
    if (now_ms >= deadline_ms) return 0u;
    uint64_t rem = deadline_ms - now_ms;
    return rem > (uint64_t)MI_INIT_POPUP_TIMEOUT_MS ? MI_INIT_POPUP_TIMEOUT_MS : (unsigned)rem;
}

// True when a UI Automation MenuBar is the window's non-client system menu (OBJID_SYSMENU).
// Windows localizes the system menu's Name (e.g. "System", "Sistema", and CJK equivalents),
// while its UIA AutomationId stays "SystemMenuBar" across display languages.
static inline bool mi_is_system_menu_bar(const char *bar_auto_id, const char *bar_name,
                                         const char *first_item_name, size_t item_count,
                                         int parent_control_type) {
    if (bar_auto_id && bar_auto_id[0] != '\0') {
        return strcmp(bar_auto_id, "SystemMenuBar") == 0;
    }
    if (item_count != 1u) return false;
    if (parent_control_type == MI_CT_TITLE_BAR) return true;
    return (bar_name && strcmp(bar_name, "System") == 0) ||
           (first_item_name && strcmp(first_item_name, "System") == 0);
}
