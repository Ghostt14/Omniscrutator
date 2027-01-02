// macOS Switch Window Accessibility scan ordering and batched attribute helpers
// (libs/switchblade_host/mac/window_ax_scan.h). Pure ordering and filtering helpers stay
// separate from CoreFoundation/AX calls so tests/window_actions_mac_test.m can verify them
// without touching real windows or issuing Accessibility IPC.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SB_WIN_AX_TIMEOUT_S 0.025f

typedef struct {
    int32_t  pid;
    uint32_t on_screen_count;
    uint64_t app_mru;
    bool     is_frontmost;
} SbWinAxScanKey;

// Deterministic AX scan order: apps with zero on-screen windows go first (most recent app_mru,
// then pid ascending) so hidden, minimized, and other-Space apps are discovered before the scan
// deadline is spent enriching titles of already-listed on-screen apps. On-screen apps follow,
// frontmost first, then app_mru descending, then pid ascending.
static inline int sb_win_ax_scan_compare(const SbWinAxScanKey *a, const SbWinAxScanKey *b) {
    bool a_off = (a->on_screen_count == 0u);
    bool b_off = (b->on_screen_count == 0u);
    if (a_off != b_off) return a_off ? -1 : 1;
    if (!a_off && a->is_frontmost != b->is_frontmost) return a->is_frontmost ? -1 : 1;
    if (a->app_mru != b->app_mru) return a->app_mru > b->app_mru ? -1 : 1;
    if (a->pid != b->pid) return a->pid < b->pid ? -1 : 1;
    return 0;
}

static inline int sb_win_ax_scan_qsort_cmp(const void *lhs, const void *rhs) {
    return sb_win_ax_scan_compare((const SbWinAxScanKey *)lhs, (const SbWinAxScanKey *)rhs);
}

static inline void sb_win_ax_scan_sort(SbWinAxScanKey *keys, size_t n) {
    if (!keys || n < 2u) return;
    qsort(keys, n, sizeof(*keys), sb_win_ax_scan_qsort_cmp);
}

// True when the AX pass should query kAXFocusedWindowAttribute / kAXMainWindowAttribute for `pid`.
// `is_app_focused` only breaks ties among sibling windows of the same PID, so 0- and 1-window apps
// skip the extra IPC. `front_pid` is already queried once before the AX pass, and an app that just
// timed out is skipped so it cannot burn another timeout slice.
static inline bool sb_win_needs_focused_wid(int32_t pid, int32_t front_pid,
                                            uint32_t listed_win_count, bool app_timed_out) {
    if (pid <= 0 || app_timed_out || listed_win_count < 2u) return false;
    if (front_pid > 0 && pid == front_pid) return false;
    return true;
}

// True when an AX window's role and subrole qualify for the switcher list. Empty or NULL values
// (missing or unsupported attributes) are accepted, matching single-attribute reads.
static inline bool sb_win_ax_role_is_listed(const char *role, const char *subrole) {
    if (role && role[0] != '\0' && strcmp(role, "AXWindow") != 0) return false;
    if (subrole && subrole[0] != '\0'
        && strcmp(subrole, "AXStandardWindow") != 0
        && strcmp(subrole, "AXDialog") != 0) {
        return false;
    }
    return true;
}

#ifdef SB_WIN_AX_SCAN_MAC_IMPL
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>

enum {
    SB_WIN_AX_ATTR_ROLE      = 0,
    SB_WIN_AX_ATTR_SUBROLE   = 1,
    SB_WIN_AX_ATTR_TITLE     = 2,
    SB_WIN_AX_ATTR_MINIMIZED = 3,
    SB_WIN_AX_ATTR_COUNT     = 4,
};

static inline CFArrayRef sb_win_mac_ax_window_attr_names(void) {
    static CFArrayRef attrs = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const void *names[SB_WIN_AX_ATTR_COUNT] = {
            kAXRoleAttribute,
            kAXSubroleAttribute,
            kAXTitleAttribute,
            kAXMinimizedAttribute,
        };
        attrs = CFArrayCreate(kCFAllocatorDefault, names, SB_WIN_AX_ATTR_COUNT,
                              &kCFTypeArrayCallBacks);
    });
    return attrs;
}

// Extract a string from an AXUIElementCopyMultipleAttributeValues result array. Unavailable
// attributes arrive as AXValueRef (kAXValueAXErrorType) or kCFNull and decode to nil.
static inline NSString *sb_win_mac_ax_value_string(CFArrayRef values, CFIndex idx) {
    if (!values || idx < 0 || idx >= CFArrayGetCount(values)) return nil;
    CFTypeRef v = CFArrayGetValueAtIndex(values, idx);
    if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return nil;
    return [(__bridge NSString *)v copy];
}

static inline bool sb_win_mac_ax_value_bool(CFArrayRef values, CFIndex idx) {
    if (!values || idx < 0 || idx >= CFArrayGetCount(values)) return false;
    CFTypeRef v = CFArrayGetValueAtIndex(values, idx);
    if (!v || CFGetTypeID(v) != CFBooleanGetTypeID()) return false;
    return CFBooleanGetValue((CFBooleanRef)v) != false;
}

// Decode a 4-element [role, subrole, title, minimized] array returned by
// AXUIElementCopyMultipleAttributeValues(..., 0, &values). Returns true when the window is listed.
static inline bool sb_win_mac_decode_ax_window_attrs(CFArrayRef values,
                                                     NSString * __autoreleasing *out_title,
                                                     bool *out_minimized) {
    if (out_title) *out_title = @"";
    if (out_minimized) *out_minimized = false;
    if (!values || CFArrayGetCount(values) < SB_WIN_AX_ATTR_COUNT) return false;
    NSString *role = sb_win_mac_ax_value_string(values, SB_WIN_AX_ATTR_ROLE);
    NSString *sub = sb_win_mac_ax_value_string(values, SB_WIN_AX_ATTR_SUBROLE);
    if (!sb_win_ax_role_is_listed(role.UTF8String, sub.UTF8String)) return false;
    if (out_title) *out_title = sb_win_mac_ax_value_string(values, SB_WIN_AX_ATTR_TITLE) ?: @"";
    if (out_minimized) *out_minimized = sb_win_mac_ax_value_bool(values, SB_WIN_AX_ATTR_MINIMIZED);
    return true;
}

// Fetch role, subrole, title, and minimized in one AX IPC after setting the per-element messaging
// timeout on `w` (HIServices does not inherit timeouts from the parent app element). Returns true
// when `w` is a listed window; sets `*out_timed_out` on kAXErrorCannotComplete.
static inline bool sb_win_mac_copy_ax_window_attrs(AXUIElementRef w,
                                                   NSString * __autoreleasing *out_title,
                                                   bool *out_minimized,
                                                   bool *out_timed_out) {
    if (out_title) *out_title = @"";
    if (out_minimized) *out_minimized = false;
    if (out_timed_out) *out_timed_out = false;
    if (!w || CFGetTypeID(w) != AXUIElementGetTypeID()) return false;
    CFArrayRef names = sb_win_mac_ax_window_attr_names();
    if (!names) return false;
    AXUIElementSetMessagingTimeout(w, SB_WIN_AX_TIMEOUT_S);
    CFArrayRef values = NULL;
    AXError err = AXUIElementCopyMultipleAttributeValues(w, names, 0, &values);
    if (err != kAXErrorSuccess || !values) {
        if (values) CFRelease(values);
        if (out_timed_out && err == kAXErrorCannotComplete) *out_timed_out = true;
        return false;
    }
    bool listed = sb_win_mac_decode_ax_window_attrs(values, out_title, out_minimized);
    CFRelease(values);
    return listed;
}
#endif
