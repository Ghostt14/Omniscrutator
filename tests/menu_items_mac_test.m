// Unit tests for shortcut key decoding in libs/switchblade_host/mac/menu_items_mac.m (#1382).
// Run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror -Wl,-dead_strip \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework Carbon -framework ApplicationServices \
//     tests/menu_items_mac_test.m -o /tmp/menu_items_mac_test && /tmp/menu_items_mac_test
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "menu_items_mac.m"
#pragma clang diagnostic pop
#include <assert.h>
#include <stdio.h>

_Atomic(SwitchbladeDesktop *) g_desktop = NULL;
_Atomic uint64_t g_active_host = 0;
_Atomic uint64_t g_ax_perm_prompt_gen = 0;
_Atomic bool g_ax_perm_prompt_active = false;

int main(void) {
    @autoreleasepool {
        // Menu glyph table distinguishes Delete (left) from Forward Delete (right).
        assert([menu_items_glyph_label(kMenuDeleteLeftGlyph) isEqualToString:@"⌫"]);
        assert([menu_items_glyph_label(kMenuDeleteRightGlyph) isEqualToString:@"⌦"]);

        // Virtual key table distinguishes kVK_Delete from kVK_ForwardDelete.
        assert([menu_items_vk_label(kVK_Delete) isEqualToString:@"⌫"]);
        assert([menu_items_vk_label(kVK_ForwardDelete) isEqualToString:@"⌦"]);

        // End-to-end priority: glyph -> cmd char -> virtual key.
        unichar back = NSBackspaceCharacter;
        unichar fwd = NSDeleteFunctionKey;
        NSString *backStr = [NSString stringWithCharacters:&back length:1];
        NSString *fwdStr = [NSString stringWithCharacters:&fwd length:1];
        assert([menu_items_cmd_key(kMenuDeleteLeftGlyph, backStr, kVK_Delete) isEqualToString:@"⌫"]);
        assert([menu_items_cmd_key(kMenuDeleteRightGlyph, fwdStr, kVK_ForwardDelete) isEqualToString:@"⌦"]);
        assert([menu_items_cmd_key(-1, backStr, -1) isEqualToString:@"⌫"]);
        assert([menu_items_cmd_key(-1, fwdStr, -1) isEqualToString:@"⌦"]);
        assert([menu_items_cmd_key(-1, @"", kVK_Delete) isEqualToString:@"⌫"]);
        assert([menu_items_cmd_key(-1, @"", kVK_ForwardDelete) isEqualToString:@"⌦"]);

        printf("menu_items_mac_test: ok\n");
    }
    return 0;
}
