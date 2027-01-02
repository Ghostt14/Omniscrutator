// Standalone test for bt_kind_for_dev in libs/switchblade_host/mac/bluetooth_mac.m (#1392).
//
// Compile & run:
//   clang -fobjc-arc -O2 -Wall -Wextra -Werror -I. -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     tests/bluetooth_mac_test.m -framework Cocoa -framework IOBluetooth \
//     -framework CoreBluetooth -framework IOKit -Wl,-undefined,dynamic_lookup \
//     -o /tmp/sb_bluetooth_mac_test && /tmp/sb_bluetooth_mac_test
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libs/switchblade_host/mac/bluetooth_mac.m"

@interface FakeBtDevice : NSObject
@property (nonatomic, copy) NSString *nameOrAddress;
@property (nonatomic, copy) NSString *addressString;
@property (nonatomic, assign) int deviceClassMajor;
@property (nonatomic, assign) int deviceClassMinor;
@end

@implementation FakeBtDevice
@end

int main(void) {
    @autoreleasepool {
        struct {
            NSString *name;
            int major;
            int minor;
            const char *want;
        } cases[] = {
            { @"Sam's iPhone",    0x02, 0x03, "other" },
            { @"Joyce's iPhone",  0x02, 0x03, "other" },
            { @"Joy's iPhone",    0x02, 0x03, "other" },
            { @"Sam's MacBook",   0x01, 0x03, "other" },
            { @"Joyce's MacBook", 0x01, 0x03, "other" },
            { @"Kitchen Echo",    0x04, 0x05, "speaker" },
            { @"Joyful Kitchen",  0x04, 0x05, "speaker" },
            { @"Joy-Con (L)",     0x05, 0x02, "controller" },
            { @"Joy-Con (R)",     0x00, 0x00, "controller" },
            { @"JoyCon Pro",      0x00, 0x00, "controller" },
            { @"Flight Joystick", 0x00, 0x00, "controller" },
            { @"Retro Joypad",    0x00, 0x00, "controller" },
            { @"Pro Controller",  0x00, 0x00, "controller" },
            { @"8BitDo Gamepad",  0x00, 0x00, "controller" },
        };
        size_t n = sizeof(cases) / sizeof(cases[0]);
        for (size_t i = 0; i < n; i++) {
            FakeBtDevice *d = [FakeBtDevice new];
            d.nameOrAddress = cases[i].name;
            d.deviceClassMajor = cases[i].major;
            d.deviceClassMinor = cases[i].minor;
            const char *got = bt_kind_for_dev((id)d);
            if (strcmp(got, cases[i].want) != 0) {
                fprintf(stderr, "FAIL: %s (%d/%d) -> %s (want %s)\n",
                        cases[i].name.UTF8String, cases[i].major, cases[i].minor, got, cases[i].want);
                return 1;
            }
        }
        printf("bluetooth_mac_test: %zu cases passed\n", n);
    }
    return 0;
}
