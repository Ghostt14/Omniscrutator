// Search Menu Items (libs/switchblade_host/mac/menu_items_mac.m):
// Walks the frontmost app's menu bar through Accessibility (AXMenuBar -> AXMenuBarItem -> AXMenu ->
// AXMenuItem) into a MENU_ITEMS_V1 TSV slot, resolves a pre-summon target synchronously with zero
// main-thread AX IPC, and presses a chosen item (AXPress) after hiding the panel to the app and a
// short serial delay, re-walking by index chain with title verification (and title-path fallback).
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>
#import <ApplicationServices/ApplicationServices.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "desktop_internal.h"

#define MENU_ITEMS_MAX_BYTES  (256u * 1024u)
#define MENU_ITEMS_MAX_ITEMS  1024u
#define MENU_ITEMS_MAX_DEPTH  4u
// Hard deadline on the whole enumeration, so a wedged AX app never stalls the walk queue.
#define MENU_ITEMS_WALK_DEADLINE_NS (400u * 1000u * 1000u)
// Delay after handing focus to the target app before pressing (matches the paste-back handoff).
#define MENU_ITEMS_PRESS_DELAY_MS 70

static char      g_menu_items_buf[MENU_ITEMS_MAX_BYTES];
static G2TsvSlot g_menu_items_slot = G2_TSV_SLOT_INIT(g_menu_items_buf, true);

static dispatch_queue_t g_menu_walk_q = NULL;
static dispatch_queue_t g_menu_press_q = NULL;
static pthread_once_t   g_menu_items_once = PTHREAD_ONCE_INIT;

static void menu_items_init_once(void) {
    g_menu_walk_q = g2_serial_queue("switchblade.menu-items.walk", QOS_CLASS_USER_INITIATED);
    g_menu_press_q = g2_serial_queue("switchblade.menu-items.press", QOS_CLASS_USER_INTERACTIVE);
}

static void menu_items_ensure_init(void) {
    pthread_once(&g_menu_items_once, menu_items_init_once);
}

// ---- AX value decoding (missing attributes are AXValue error placeholders, never NULL) ----

static NSString *menu_items_ax_str(CFArrayRef values, CFIndex i) {
    if (!values || i >= CFArrayGetCount(values)) return nil;
    CFTypeRef v = (CFTypeRef)CFArrayGetValueAtIndex(values, i);
    if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return nil;
    return [(__bridge NSString *)v copy];
}

static bool menu_items_ax_bool(CFArrayRef values, CFIndex i) {
    if (!values || i >= CFArrayGetCount(values)) return false;
    CFTypeRef v = (CFTypeRef)CFArrayGetValueAtIndex(values, i);
    if (!v || CFGetTypeID(v) != CFBooleanGetTypeID()) return false;
    return CFBooleanGetValue((CFBooleanRef)v) ? true : false;
}

// A missing attribute yields fallback, since 0 is a real value (kVK_ANSI_A, plain-command modifiers).
static int64_t menu_items_ax_int(CFArrayRef values, CFIndex i, int64_t fallback) {
    if (!values || i >= CFArrayGetCount(values)) return fallback;
    CFTypeRef v = (CFTypeRef)CFArrayGetValueAtIndex(values, i);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return fallback;
    int64_t out = fallback;
    (void)CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &out);
    return out;
}

static CFArrayRef menu_items_ax_array(CFArrayRef values, CFIndex i) {
    if (!values || i >= CFArrayGetCount(values)) return NULL;
    CFTypeRef v = (CFTypeRef)CFArrayGetValueAtIndex(values, i);
    if (!v || CFGetTypeID(v) != CFArrayGetTypeID()) return NULL;
    return (CFArrayRef)v;
}

// ---- Shortcut decoding (glyph -> cmd char -> virtual key, control chars mapped first) ----

static NSString *menu_items_glyph_label(uint32_t g) {
    switch (g) {
        case kMenuReturnGlyph: case kMenuReturnR2LGlyph: case kMenuNonmarkingReturnGlyph:
        case kMenuEnterGlyph: return @"↩";
        case kMenuTabRightGlyph: case kMenuTabLeftGlyph: return @"⇥";
        case kMenuDeleteLeftGlyph: return @"⌫";
        case kMenuDeleteRightGlyph: return @"⌦";
        case kMenuEscapeGlyph: return @"⎋";
        case kMenuSpaceGlyph: return @"Space";
        case kMenuUpArrowGlyph: return @"↑";
        case kMenuDownArrowGlyph: return @"↓";
        case kMenuLeftArrowGlyph: return @"←";
        case kMenuRightArrowGlyph: return @"→";
        case kMenuNorthwestArrowGlyph: return @"↖";
        case kMenuSoutheastArrowGlyph: return @"↘";
        case kMenuPageUpGlyph: return @"⇞";
        case kMenuPageDownGlyph: return @"⇟";
        case kMenuCommandGlyph: return @"⌘";
        case kMenuShiftGlyph: return @"⇧";
        case kMenuOptionGlyph: return @"⌥";
        case kMenuControlGlyph: return @"⌃";
        case kMenuCapsLockGlyph: return @"⇪";
        case kMenuClearGlyph: return @"Clear";
        case kMenuHelpGlyph: return @"Help";
        case kMenuF1Glyph: return @"F1";
        case kMenuF2Glyph: return @"F2";
        case kMenuF3Glyph: return @"F3";
        case kMenuF4Glyph: return @"F4";
        case kMenuF5Glyph: return @"F5";
        case kMenuF6Glyph: return @"F6";
        case kMenuF7Glyph: return @"F7";
        case kMenuF8Glyph: return @"F8";
        case kMenuF9Glyph: return @"F9";
        case kMenuF10Glyph: return @"F10";
        case kMenuF11Glyph: return @"F11";
        case kMenuF12Glyph: return @"F12";
        case kMenuF13Glyph: return @"F13";
        case kMenuF14Glyph: return @"F14";
        case kMenuF15Glyph: return @"F15";
        case kMenuF16Glyph: return @"F16";
        case kMenuF17Glyph: return @"F17";
        case kMenuF18Glyph: return @"F18";
        case kMenuF19Glyph: return @"F19";
        default: return @"";
    }
}

static NSString *menu_items_vk_label(uint32_t vk) {
    switch (vk) {
        case kVK_ANSI_A: return @"A";
        case kVK_ANSI_S: return @"S";
        case kVK_ANSI_D: return @"D";
        case kVK_ANSI_F: return @"F";
        case kVK_ANSI_H: return @"H";
        case kVK_ANSI_G: return @"G";
        case kVK_ANSI_Z: return @"Z";
        case kVK_ANSI_X: return @"X";
        case kVK_ANSI_C: return @"C";
        case kVK_ANSI_V: return @"V";
        case kVK_ANSI_B: return @"B";
        case kVK_ANSI_Q: return @"Q";
        case kVK_ANSI_W: return @"W";
        case kVK_ANSI_E: return @"E";
        case kVK_ANSI_R: return @"R";
        case kVK_ANSI_Y: return @"Y";
        case kVK_ANSI_T: return @"T";
        case kVK_ANSI_U: return @"U";
        case kVK_ANSI_I: return @"I";
        case kVK_ANSI_O: return @"O";
        case kVK_ANSI_P: return @"P";
        case kVK_ANSI_L: return @"L";
        case kVK_ANSI_K: return @"K";
        case kVK_ANSI_J: return @"J";
        case kVK_ANSI_N: return @"N";
        case kVK_ANSI_M: return @"M";
        case kVK_ANSI_0: return @"0";
        case kVK_ANSI_1: return @"1";
        case kVK_ANSI_2: return @"2";
        case kVK_ANSI_3: return @"3";
        case kVK_ANSI_4: return @"4";
        case kVK_ANSI_5: return @"5";
        case kVK_ANSI_6: return @"6";
        case kVK_ANSI_7: return @"7";
        case kVK_ANSI_8: return @"8";
        case kVK_ANSI_9: return @"9";
        case kVK_Return: return @"↩";
        case kVK_Tab: return @"⇥";
        case kVK_Space: return @"Space";
        case kVK_Delete: return @"⌫";
        case kVK_ForwardDelete: return @"⌦";
        case kVK_Escape: return @"⎋";
        case kVK_Home: return @"↖";
        case kVK_End: return @"↘";
        case kVK_PageUp: return @"⇞";
        case kVK_PageDown: return @"⇟";
        case kVK_UpArrow: return @"↑";
        case kVK_DownArrow: return @"↓";
        case kVK_LeftArrow: return @"←";
        case kVK_RightArrow: return @"→";
        case kVK_F1: return @"F1";
        case kVK_F2: return @"F2";
        case kVK_F3: return @"F3";
        case kVK_F4: return @"F4";
        case kVK_F5: return @"F5";
        case kVK_F6: return @"F6";
        case kVK_F7: return @"F7";
        case kVK_F8: return @"F8";
        case kVK_F9: return @"F9";
        case kVK_F10: return @"F10";
        case kVK_F11: return @"F11";
        case kVK_F12: return @"F12";
        case kVK_F13: return @"F13";
        case kVK_F14: return @"F14";
        case kVK_F15: return @"F15";
        case kVK_F16: return @"F16";
        case kVK_F17: return @"F17";
        case kVK_F18: return @"F18";
        case kVK_F19: return @"F19";
        case kVK_F20: return @"F20";
        default: return @"";
    }
}

// Map a raw cmd char to a display token: control characters and AppKit function-key characters
// become named keys, printable ones upper-case, and anything else @"" so the virtual key decides.
static NSString *menu_items_char_label(NSString *c) {
    if (!c || c.length == 0) return @"";
    unichar ch = [c characterAtIndex:0];
    switch (ch) {
        case 0x0D: case 0x0A: case 0x03: return @"↩";
        case 0x09: return @"⇥";
        case 0x1B: return @"⎋";
        case 0x7F: case 0x08: return @"⌫";
        case 0x1C: case NSLeftArrowFunctionKey: return @"←";
        case 0x1D: case NSRightArrowFunctionKey: return @"→";
        case 0x1E: case NSUpArrowFunctionKey: return @"↑";
        case 0x1F: case NSDownArrowFunctionKey: return @"↓";
        case NSDeleteFunctionKey: return @"⌦";
        case NSHomeFunctionKey: return @"↖";
        case NSEndFunctionKey: return @"↘";
        case NSPageUpFunctionKey: return @"⇞";
        case NSPageDownFunctionKey: return @"⇟";
        case ' ': return @"Space";
        default: break;
    }
    if (ch >= NSF1FunctionKey && ch <= NSF20FunctionKey) {
        return [NSString stringWithFormat:@"F%u", (unsigned)(ch - NSF1FunctionKey + 1)];
    }
    if (ch < 0x20 || (ch >= 0xF700 && ch <= 0xF8FF)) return @"";
    return [c uppercaseString];
}

// Priority: menu glyph -> cmd char -> virtual key. Returns @"" when the item has no shortcut.
// Missing attributes arrive as -1; a bare virtual key 0 (kVK_ANSI_A) only counts alongside a cmd char.
static NSString *menu_items_cmd_key(int64_t glyph, NSString *cmd_char, int64_t vk) {
    if (glyph > 0) {
        NSString *label = menu_items_glyph_label((uint32_t)glyph);
        if (label.length > 0) return label;
    }
    NSString *label = menu_items_char_label(cmd_char);
    if (label.length > 0) return label;
    if (vk > 0 || (vk == 0 && cmd_char.length > 0)) return menu_items_vk_label((uint32_t)vk);
    return @"";
}

// ---- Menu walk ----

// One array of the attributes we batch-fetch per AXMenuItem.
static CFArrayRef menu_items_attrs(void) {
    static CFArrayRef attrs = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        CFStringRef names[] = {
            kAXRoleAttribute,
            kAXTitleAttribute,
            kAXEnabledAttribute,
            kAXMenuItemCmdCharAttribute,
            kAXMenuItemCmdModifiersAttribute,
            kAXMenuItemCmdVirtualKeyAttribute,
            kAXMenuItemCmdGlyphAttribute,
            kAXMenuItemMarkCharAttribute,
            kAXChildrenAttribute,
            kAXSubroleAttribute,
        };
        attrs = CFArrayCreate(NULL, (const void **)names, 10, &kCFTypeArrayCallBacks);
    });
    return attrs;
}

static NSString *menu_items_trimmed(NSString *s) {
    if (!s) return @"";
    return [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
}

// The non-empty AXMenu child of node, retained; NULL when absent or empty.
static AXUIElementRef menu_items_child_menu(AXUIElementRef node) {
    CFTypeRef childrenRef = NULL;
    if (AXUIElementCopyAttributeValue(node, kAXChildrenAttribute, &childrenRef) != kAXErrorSuccess || !childrenRef) return NULL;
    AXUIElementRef menu = NULL;
    if (CFGetTypeID(childrenRef) == CFArrayGetTypeID()) {
        CFArrayRef children = (CFArrayRef)childrenRef;
        for (CFIndex i = 0; i < CFArrayGetCount(children) && !menu; i++) {
            AXUIElementRef c = (AXUIElementRef)CFArrayGetValueAtIndex(children, i);
            NSString *role = g2_ax_copy_nsstring(c, kAXRoleAttribute);
            if (role && [role isEqualToString:@"AXMenu"]) {
                menu = (AXUIElementRef)CFRetain(c);
            }
        }
    }
    CFRelease(childrenRef);
    return menu;
}

// The child at idx of menu, retained; NULL when out of range.
static AXUIElementRef menu_items_child_at(AXUIElementRef menu, CFIndex idx) {
    CFTypeRef childrenRef = NULL;
    if (AXUIElementCopyAttributeValue(menu, kAXChildrenAttribute, &childrenRef) != kAXErrorSuccess || !childrenRef) return NULL;
    AXUIElementRef item = NULL;
    if (CFGetTypeID(childrenRef) == CFArrayGetTypeID()) {
        CFArrayRef children = (CFArrayRef)childrenRef;
        if (idx >= 0 && idx < CFArrayGetCount(children)) {
            item = (AXUIElementRef)CFRetain((AXUIElementRef)CFArrayGetValueAtIndex(children, idx));
        }
    }
    CFRelease(childrenRef);
    return item;
}

// The system Apple menu: untitled, the 0xF8FF logo, or (modern macOS) "Apple" as the first bar child.
static bool menu_items_is_apple_menu_bar_item(NSString *title, uint32_t child_idx) {
    NSString *t = menu_items_trimmed(title);
    if (t.length == 0) return true;
    if ([t characterAtIndex:0] == (unichar)0xF8FF) return true;
    return child_idx == 0u && [t isEqualToString:@"Apple"];
}

// The menu bar's AXMenuBarItem children, retained. kAXMenuBarAttribute is an AXUIElement (role
// AXMenuBar), not an array; NULL when the app exposes no menu bar.
static CFArrayRef menu_items_copy_bar_children(AXUIElementRef app_el, float timeout_s) {
    CFTypeRef barEl = NULL;
    if (AXUIElementCopyAttributeValue(app_el, kAXMenuBarAttribute, &barEl) != kAXErrorSuccess || !barEl) return NULL;
    if (CFGetTypeID(barEl) != AXUIElementGetTypeID()) {
        CFRelease(barEl);
        return NULL;
    }
    AXUIElementSetMessagingTimeout((AXUIElementRef)barEl, timeout_s);
    CFTypeRef children = NULL;
    AXError err = AXUIElementCopyAttributeValue((AXUIElementRef)barEl, kAXChildrenAttribute, &children);
    CFRelease(barEl);
    if (err != kAXErrorSuccess || !children) return NULL;
    if (CFGetTypeID(children) != CFArrayGetTypeID()) {
        CFRelease(children);
        return NULL;
    }
    return (CFArrayRef)children;
}

static void menu_items_walk_menu(
    AXUIElementRef menu, uint32_t depth, NSMutableString *rows, uint64_t deadline, bool *truncated, uint32_t *count
);

// Emit one bar item (depth 0) if it is a real menu, then recurse into its menu.
static void menu_items_walk_bar_item(
    AXUIElementRef bar_item, uint32_t child_idx, NSMutableString *rows, uint64_t deadline, bool *truncated, uint32_t *count
) {
    NSString *role = g2_ax_copy_nsstring(bar_item, kAXRoleAttribute);
    if (!role || ![role isEqualToString:@"AXMenuBarItem"]) return;
    NSString *title = g2_ax_copy_nsstring(bar_item, kAXTitleAttribute);
    if (menu_items_is_apple_menu_bar_item(title, child_idx)) return;
    [rows appendFormat:@"P\t%u\t%u\t%@\n", 0u, child_idx, g2_tsv_field_ns(title, 256)];
    AXUIElementRef menu = menu_items_child_menu(bar_item);
    if (menu) {
        menu_items_walk_menu(menu, 1u, rows, deadline, truncated, count);
        CFRelease(menu);
    }
}

static void menu_items_walk_menu(
    AXUIElementRef menu, uint32_t depth, NSMutableString *rows, uint64_t deadline, bool *truncated, uint32_t *count
) {
    CFTypeRef childrenRef = NULL;
    if (AXUIElementCopyAttributeValue(menu, kAXChildrenAttribute, &childrenRef) != kAXErrorSuccess || !childrenRef) return;
    if (CFGetTypeID(childrenRef) != CFArrayGetTypeID()) {
        CFRelease(childrenRef);
        return;
    }
    CFArrayRef children = (CFArrayRef)childrenRef;
    CFIndex n = CFArrayGetCount(children);
    for (CFIndex i = 0; i < n; i++) {
        if (g2_mono_ns() > deadline) { *truncated = true; break; }
        if (*count >= MENU_ITEMS_MAX_ITEMS) { *truncated = true; break; }
        AXUIElementRef item = (AXUIElementRef)CFArrayGetValueAtIndex(children, i);
        AXUIElementSetMessagingTimeout(item, 0.05f);
        CFArrayRef values = NULL;
        if (AXUIElementCopyMultipleAttributeValues(item, menu_items_attrs(), 0, &values) != kAXErrorSuccess || !values) continue;
        NSString *role = menu_items_ax_str(values, 0);
        if (!role || ![role isEqualToString:@"AXMenuItem"]) {
            CFRelease(values);
            continue;
        }
        NSString *subrole = menu_items_ax_str(values, 9);
        NSString *title = menu_items_ax_str(values, 1);
        if ([subrole isEqualToString:@"AXSeparatorMenuItem"] || menu_items_trimmed(title).length == 0) { // separator
            CFRelease(values);
            continue;
        }
        bool enabled = menu_items_ax_bool(values, 2);
        NSString *mark = menu_items_ax_str(values, 7);
        bool checked = (mark && mark.length > 0);
        CFArrayRef sub_children = menu_items_ax_array(values, 8);
        AXUIElementRef submenu = NULL;
        bool has_ax_menu = false;
        if (sub_children) {
            for (CFIndex k = 0; k < CFArrayGetCount(sub_children) && !submenu; k++) {
                AXUIElementRef c = (AXUIElementRef)CFArrayGetValueAtIndex(sub_children, k);
                NSString *crole = g2_ax_copy_nsstring(c, kAXRoleAttribute);
                if (crole && [crole isEqualToString:@"AXMenu"]) {
                    has_ax_menu = true;
                    CFTypeRef subRef = NULL;
                    if (AXUIElementCopyAttributeValue(c, kAXChildrenAttribute, &subRef) == kAXErrorSuccess && subRef) {
                        if (CFGetTypeID(subRef) == CFArrayGetTypeID() && CFArrayGetCount((CFArrayRef)subRef) > 0) {
                            submenu = (AXUIElementRef)CFRetain(c);
                        }
                        CFRelease(subRef);
                    }
                }
            }
        }
        if (submenu) {
            if (depth < MENU_ITEMS_MAX_DEPTH) {
                [rows appendFormat:@"P\t%u\t%u\t%@\n", depth, (uint32_t)i, g2_tsv_field_ns(title, 256)];
                menu_items_walk_menu(submenu, depth + 1u, rows, deadline, truncated, count);
            }
            CFRelease(submenu);
        } else if (!has_ax_menu) {
            // Leaf item; an empty submenu container (an AXMenu with no children) is skipped.
            uint32_t flags = (enabled ? 1u : 0u) | (checked ? 2u : 0u);
            int64_t glyph = menu_items_ax_int(values, 6, -1);
            int64_t vk = menu_items_ax_int(values, 5, -1);
            int64_t mods = menu_items_ax_int(values, 4, 0);
            NSString *cmd_char = menu_items_ax_str(values, 3);
            NSString *cmd_key = menu_items_cmd_key(glyph, cmd_char, vk);
            [rows appendFormat:@"I\t%u\t%u\t%u\t%lld\t%@\t%@\n",
                depth, (uint32_t)i, flags, (long long)mods, g2_tsv_field_ns(cmd_key, 64), g2_tsv_field_ns(title, 256)];
            *count = *count + 1u;
        }
        CFRelease(values);
    }
    CFRelease(childrenRef);
}

// Enumerate the menu tree into a MENU_ITEMS_V1 TSV string.
static NSString *menu_items_enumerate(uint64_t seq, pid_t pid, NSString *bundle_key, NSString *app_name, NSString *app_path) {
    NSMutableString *rows = [NSMutableString stringWithCapacity:4096];
    uint64_t deadline = g2_mono_ns() + MENU_ITEMS_WALK_DEADLINE_NS;
    bool truncated = false;
    uint32_t count = 0u;
    AXUIElementRef app_el = AXUIElementCreateApplication(pid);
    if (app_el) AXUIElementSetMessagingTimeout(app_el, 0.05f);
    CFArrayRef bar = app_el ? menu_items_copy_bar_children(app_el, 0.05f) : NULL;
    if (bar) {
        for (CFIndex i = 0; i < CFArrayGetCount(bar); i++) {
            if (g2_mono_ns() > deadline) { truncated = true; break; }
            AXUIElementRef bar_item = (AXUIElementRef)CFArrayGetValueAtIndex(bar, i);
            AXUIElementSetMessagingTimeout(bar_item, 0.05f);
            menu_items_walk_bar_item(bar_item, (uint32_t)i, rows, deadline, &truncated, &count);
        }
        CFRelease(bar);
    }
    if (app_el) CFRelease(app_el);
    NSString *header = [NSString stringWithFormat:@"MENU_ITEMS_V1\t%d\t%@\t%@\t%@\t%d\t%llu\n",
        (int)pid, g2_tsv_field_ns(bundle_key, 256), g2_tsv_field_ns(app_name, 256),
        g2_tsv_field_ns(app_path, 512), truncated ? 1 : 0, (unsigned long long)seq];
    return [header stringByAppendingString:rows];
}

// ---- Request / read / press ABI ----

static uint64_t menu_items_copy_single_line(NSString *line, uint8_t *buf, uint64_t cap) {
    if (!line) return 0;
    return g2_copy_utf8_out(line, buf, cap, true);
}

uint64_t switchblade_mac_menu_items_request(uint64_t host, uint64_t reuse, uint64_t prefetch, uint8_t *buf, uint64_t cap) {
    (void)prefetch; // AX walks always read attributes only, including on explicit entry.
    menu_items_ensure_init();
    uint64_t live_host = switchblade_desktop_live_host(host);
    if (live_host == 0uLL) return 0uLL;
    if (!buf || cap == 0u) return 0uLL;
    if (!AXIsProcessTrusted()) {
        return menu_items_copy_single_line(@"NO_AX\t0\t\t\t", buf, cap);
    }
    SwitchbladeDesktop *d = desktop_for(host);
    NSRunningApplication *target = nil;

    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (front && front.processIdentifier != getpid()
        && ![front.bundleIdentifier isEqualToString:@"com.apple.loginwindow"]
        && front.activationPolicy == NSApplicationActivationPolicyRegular) {
        target = front;
    }

    if (!target && d) {
        pthread_mutex_lock(&d->ax_mu);
        pid_t ax_pid = d->ax.pid;
        pthread_mutex_unlock(&d->ax_mu);
        if (ax_pid > 0 && ax_pid != getpid()) {
            NSRunningApplication *ax_app = [NSRunningApplication runningApplicationWithProcessIdentifier:ax_pid];
            if (ax_app && !ax_app.terminated
                && ax_app.activationPolicy == NSApplicationActivationPolicyRegular
                && ![ax_app.bundleIdentifier isEqualToString:@"com.apple.loginwindow"]) {
                target = ax_app;
            }
        }
    }

    if (!target && d) {
        pid_t last = (pid_t)atomic_load(&d->last_external_pid);
        if (last > 0 && last != getpid()) {
            NSRunningApplication *last_app = [NSRunningApplication runningApplicationWithProcessIdentifier:last];
            if (last_app && !last_app.terminated
                && last_app.activationPolicy == NSApplicationActivationPolicyRegular
                && ![last_app.bundleIdentifier isEqualToString:@"com.apple.loginwindow"]) {
                target = last_app;
            }
        }
    }

    if (!target) {
        return menu_items_copy_single_line(@"NONE\t0\t\t\t", buf, cap);
    }

    pid_t pid = target.processIdentifier;
    NSString *bundle_key = target.bundleIdentifier.length > 0
        ? target.bundleIdentifier
        : [NSString stringWithFormat:@"pid:%d", (int)pid];
    NSString *app_name = target.localizedName ?: @"";
    NSString *app_path = target.bundleURL ? target.bundleURL.path : @"";
    // Requests run on the panel thread. NSRunningApplication equality identifies a process
    // instance even when a PID is recycled. Never wait for the worker to finish on entry.
    static NSRunningApplication *previous = nil;
    static uint64_t previous_host = 0;
    static uint64_t seq = 0;
    bool adopt = reuse != 0 && reuse == seq && previous_host == live_host && [target isEqual:previous];
    if (!adopt) {
        previous = target;
        previous_host = live_host;
        seq = g2_tsv_slot_next_seq(&g_menu_items_slot);
    }
    NSString *line = [NSString stringWithFormat:@"OK\t%d\t%@\t%@\t%@\t%llu",
        (int)pid, g2_tsv_field_ns(bundle_key, 256), g2_tsv_field_ns(app_name, 256), g2_tsv_field_ns(app_path, 512), (unsigned long long)seq];
    uint64_t written = menu_items_copy_single_line(line, buf, cap);

    if (adopt) return written;
    uint64_t walk = seq;
    dispatch_async(g_menu_walk_q, ^{
        @autoreleasepool {
            NSString *tsv = menu_items_enumerate(walk, pid, bundle_key, app_name, app_path);
            if (g2_tsv_slot_store(&g_menu_items_slot, walk, tsv)) {
                switchblade_desktop_notify_host(live_host, SWITCHBLADE_MENU_MENU_ITEMS_READY);
            }
        }
    });
    return written;
}

uint64_t switchblade_mac_menu_items_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_menu_items_slot, buf, cap, false);
}

// Resolve a leaf by index chain (bar item index, then one index per menu level) with title
// verification, falling back to a title-path walk when dynamic menus shifted indices.
static AXUIElementRef menu_items_resolve_leaf(pid_t pid, NSArray<NSString *> *fields) {
    if (fields.count < 3) return NULL;
    NSString *chain = fields[0];
    NSArray<NSString *> *idx_parts = [chain componentsSeparatedByString:@"."];
    NSString *leaf_title = fields.lastObject;
    NSMutableArray<NSNumber *> *idx_nums = [NSMutableArray arrayWithCapacity:idx_parts.count];
    bool idx_ok = true;
    for (NSString *p in idx_parts) {
        NSInteger v = [p integerValue];
        if (v < 0) { idx_ok = false; break; }
        [idx_nums addObject:@(v)];
    }

    if (idx_ok && idx_nums.count >= 2) {
        AXUIElementRef app_el = AXUIElementCreateApplication(pid);
        if (app_el) {
            AXUIElementSetMessagingTimeout(app_el, 0.15f);
            CFArrayRef bar = menu_items_copy_bar_children(app_el, 0.15f);
            CFRelease(app_el);
            AXUIElementRef leaf = NULL;
            if (bar) {
                CFIndex bar_idx = (CFIndex)idx_nums[0].integerValue;
                if (bar_idx >= 0 && bar_idx < CFArrayGetCount(bar)) {
                    AXUIElementRef menu = menu_items_child_menu((AXUIElementRef)CFArrayGetValueAtIndex(bar, bar_idx));
                    if (menu) {
                        for (NSUInteger k = 1; k < idx_nums.count; k++) {
                            CFIndex item_idx = (CFIndex)idx_nums[k].integerValue;
                            AXUIElementRef item = menu_items_child_at(menu, item_idx);
                            if (!item) break;
                            if (k == idx_nums.count - 1) {
                                NSString *title = g2_ax_copy_nsstring(item, kAXTitleAttribute);
                                if ([menu_items_trimmed(title) isEqualToString:menu_items_trimmed(leaf_title)]) {
                                    leaf = (AXUIElementRef)CFRetain(item);
                                }
                            } else {
                                AXUIElementRef sub = menu_items_child_menu(item);
                                if (!sub) { CFRelease(item); break; }
                                CFRelease(menu);
                                menu = sub;
                            }
                            CFRelease(item);
                        }
                        CFRelease(menu);
                    }
                }
                CFRelease(bar);
            }
            if (leaf) return leaf;
        }
    }

    // Title-path fallback: match the first segment against menu-bar titles, then descend.
    AXUIElementRef app_el = AXUIElementCreateApplication(pid);
    if (!app_el) return NULL;
    AXUIElementSetMessagingTimeout(app_el, 0.15f);
    CFArrayRef bar = menu_items_copy_bar_children(app_el, 0.15f);
    CFRelease(app_el);
    if (!bar) return NULL;
    AXUIElementRef result = NULL;
    for (CFIndex i = 0; i < CFArrayGetCount(bar) && !result; i++) {
        AXUIElementRef bar_item = (AXUIElementRef)CFArrayGetValueAtIndex(bar, i);
        NSString *bar_title = g2_ax_copy_nsstring(bar_item, kAXTitleAttribute);
        if (![menu_items_trimmed(bar_title) isEqualToString:menu_items_trimmed(fields[1])]) continue;
        AXUIElementRef walk = menu_items_child_menu(bar_item);
        if (!walk) continue;
        bool ok = true;
        NSUInteger seg_end = fields.count - 1;
        for (NSUInteger s = 2; s < seg_end; s++) {
            NSString *want = fields[s];
            AXUIElementRef next = NULL;
            CFTypeRef childRef = NULL;
            if (AXUIElementCopyAttributeValue(walk, kAXChildrenAttribute, &childRef) == kAXErrorSuccess && childRef) {
                if (CFGetTypeID(childRef) == CFArrayGetTypeID()) {
                    CFArrayRef kids = (CFArrayRef)childRef;
                    for (CFIndex j = 0; j < CFArrayGetCount(kids) && !next; j++) {
                        AXUIElementRef c = (AXUIElementRef)CFArrayGetValueAtIndex(kids, j);
                        NSString *ct = g2_ax_copy_nsstring(c, kAXTitleAttribute);
                        if ([menu_items_trimmed(ct) isEqualToString:menu_items_trimmed(want)]) {
                            next = menu_items_child_menu(c);
                        }
                    }
                }
                CFRelease(childRef);
            }
            if (!next) { ok = false; break; }
            CFRelease(walk);
            walk = next;
        }
        if (ok) {
            CFTypeRef leafRef = NULL;
            if (AXUIElementCopyAttributeValue(walk, kAXChildrenAttribute, &leafRef) == kAXErrorSuccess && leafRef) {
                if (CFGetTypeID(leafRef) == CFArrayGetTypeID()) {
                    CFArrayRef leaves = (CFArrayRef)leafRef;
                    for (CFIndex j = 0; j < CFArrayGetCount(leaves) && !result; j++) {
                        AXUIElementRef c = (AXUIElementRef)CFArrayGetValueAtIndex(leaves, j);
                        NSString *ct = g2_ax_copy_nsstring(c, kAXTitleAttribute);
                        if ([menu_items_trimmed(ct) isEqualToString:menu_items_trimmed(leaf_title)]) {
                            result = (AXUIElementRef)CFRetain(c);
                        }
                    }
                }
                CFRelease(leafRef);
            }
        }
        CFRelease(walk);
    }
    CFRelease(bar);
    return result;
}

uint64_t switchblade_mac_menu_items_press(uint64_t host, uint64_t pid_u, const uint8_t *spec, uint64_t spec_len) {
    menu_items_ensure_init();
    if (switchblade_desktop_live_host(host) == 0uLL) return 0uLL;
    if (!AXIsProcessTrusted()) return 0uLL;
    if (pid_u == 0uLL || pid_u > 0x7FFFFFFFuLL) return 0uLL;
    pid_t pid = (pid_t)pid_u;
    if (pid == getpid()) return 0uLL;
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (!app || app.terminated) return 0uLL;
    NSString *spec_str = g2_ns_from_utf8(spec, spec_len);
    if (!spec_str || spec_str.length == 0) return 0uLL;

    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0uLL;
    if (atomic_load(&d->visible)) {
        (void)switchblade_mac_on_set_visible(host, 0uLL);
        (void)blood_ui_hide_to_app(host, (int32_t)pid);
    }

    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(MENU_ITEMS_PRESS_DELAY_MS * NSEC_PER_MSEC)),
        g_menu_press_q, ^{
        @autoreleasepool {
            NSRunningApplication *now = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
            if (!now || now.terminated) return;
            if (NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier != pid) {
                (void)[now activateWithOptions:0];
            }
            NSArray<NSString *> *fields = [spec_str componentsSeparatedByString:@"\t"];
            AXUIElementRef leaf = menu_items_resolve_leaf(pid, fields);
            if (leaf) {
                (void)AXUIElementPerformAction(leaf, kAXPressAction);
                CFRelease(leaf);
            }
        }
    });
    return 1uLL;
}
