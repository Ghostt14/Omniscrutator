// Bluetooth paired-device enumerator & connect/disconnect (libs/switchblade_host/mac/bluetooth_mac.m):
// - Lists paired Bluetooth devices with their connected state and, where available, battery level
//   (private IOBluetoothDevice percent selectors, guarded, plus an IOKit HID `BatteryPercent`
//   fallback for Magic Keyboard / Mouse / Trackpad).
// - Runs connect/disconnect on a dedicated serial queue so the multi-second baseband page never
//   stalls the main UI thread.
// - Reads CoreBluetooth authorization BEFORE touching IOBluetoothDevice, so background warmups can
//   never pop an unsolicited TCC prompt, and gates the prompt behind `ask_perm` for explicit entry.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <IOBluetooth/IOBluetooth.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

// Bluetooth controller power state, weak-imported so we fall back cleanly if Apple removes it.
extern int IOBluetoothPreferenceGetControllerPowerState(void) __attribute__((weak_import));

#define BT_MAX_BYTES (16u * 1024u)

static char      g_bt_buf[BT_MAX_BYTES];
static G2TsvSlot g_bt_slot = G2_TSV_SLOT_INIT(g_bt_buf, true);

static dispatch_queue_t g_bt_enum_q = NULL;
static dispatch_queue_t g_bt_action_q = NULL;
static pthread_once_t g_bt_once = PTHREAD_ONCE_INIT;

// True while an ask_perm enumeration with NotDetermined authorization is in flight, so the macOS
// TCC alert keeps Switchblade from hiding on blur (checked in switchblade_mac_should_suppress_blur).
static atomic_bool g_bt_perm_prompt_active = false;

bool gui2_bluetooth_perm_prompt_active(void) {
    return atomic_load(&g_bt_perm_prompt_active);
}

static void bt_init_once(void) {
    g_bt_enum_q = g2_serial_queue("switchblade.bluetooth.enum", QOS_CLASS_USER_INITIATED);
    g_bt_action_q = g2_serial_queue("switchblade.bluetooth.action", QOS_CLASS_USER_INITIATED);
}

static void bt_ensure_init(void) {
    pthread_once(&g_bt_once, bt_init_once);
}

// Battery percentage from a private selector (>100 or 0 means unknown), calling through objc_msgSend
// behind a respondsToSelector guard so an Apple rename never throws NSUndefinedKeyException.
static int bt_battery_percent(id dev, const char *sel_name) {
    if (!dev) return -1;
    SEL sel = sel_registerName(sel_name);
    if (![dev respondsToSelector:sel]) return -1;
    uint8_t r = ((uint8_t (*)(id, SEL))objc_msgSend)(dev, sel);
    return (r >= 1u && r <= 100u) ? (int)r : -1;
}

// Which of the eight wire kinds a device belongs to, from its name (strongest signal) then its
// Bluetooth Class of Device major/minor class.
static const char *bt_kind_for_dev(IOBluetoothDevice *dev) {
    NSString *name = [dev nameOrAddress] ?: [dev addressString] ?: @"";
    NSString *low = name.lowercaseString;
    if ([low containsString:@"airpod"] || [low containsString:@"earbud"]) return "earbuds";
    if ([low containsString:@"headphone"] || [low containsString:@"headset"] || [low containsString:@"wh-1000"]) return "headphones";
    if ([low containsString:@"speaker"]) return "speaker";
    if ([low containsString:@"keyboard"] || [low containsString:@"keychron"]) return "keyboard";
    if ([low containsString:@"mouse"]) return "mouse";
    if ([low containsString:@"trackpad"] || [low containsString:@"touchpad"]) return "trackpad";
    if ([low containsString:@"controller"] || [low containsString:@"gamepad"] ||
        [low containsString:@"joystick"] || [low containsString:@"joypad"] ||
        [low containsString:@"joy-con"] || [low containsString:@"joycon"])
        return "controller";
    uint16_t maj = (uint16_t)dev.deviceClassMajor;
    uint16_t mn = (uint16_t)dev.deviceClassMinor;
    if (maj == (uint16_t)0x04) {  // kBluetoothDeviceClassMajorAudio
        // Loudspeaker (0x05), Portable (0x07) and HiFi (0x0a) are speakers, not headphones.
        if (mn == (uint16_t)0x05 || mn == (uint16_t)0x07 || mn == (uint16_t)0x0a) return "speaker";
        return "headphones";
    }
    if (maj == (uint16_t)0x05) {  // kBluetoothDeviceClassMajorPeripheral
        // Low nibble 0x01 joystick / 0x02 gamepad / 0x05 digitizer tablet (trackpad); the 0x30 bit
        // field selects keyboard (0x10), keyboard+pointing combo (0x30), or pointing (0x20) mouse.
        uint16_t low_nibble = mn & (uint16_t)0x0f;
        uint16_t key_field = mn & (uint16_t)0x30;
        if (low_nibble == (uint16_t)0x01 || low_nibble == (uint16_t)0x02) return "controller";
        if (key_field == (uint16_t)0x10 || key_field == (uint16_t)0x30) return "keyboard";
        if (low_nibble == (uint16_t)0x05) return "trackpad";
        if (key_field == (uint16_t)0x20) return "mouse";
    }
    return "other";
}

// The 48-bit address in `d` as a big-endian network integer, or 0 when it has a zero address.
static uint64_t bt_addr48(const BluetoothDeviceAddress *d) {
    if (!d) return 0uLL;
    uint64_t addr = 0uLL;
    for (int i = 0; i < 6; i++) { addr = (addr << 8) | (uint64_t)d->data[i]; }
    return addr;
}

// Battery percentage (1..100) or -1 for unknown, normalized from either a float fraction in
// (0.0, 1.0] or a raw integer percent in 0..100.
static int bt_cfnumber_percent(CFTypeRef v) {
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return -1;
    CFNumberType num_type = CFNumberGetType((CFNumberRef)v);
    // A float/double stores a fraction in (0.0, 1.0]; an integer stores a raw percent 1..100. Read
    // only the stored representation so an integer 1 (1%) is never coerced to 1.0 as "100%".
    bool is_float = (num_type == kCFNumberFloatType || num_type == kCFNumberDoubleType ||
                     num_type == kCFNumberFloat32Type || num_type == kCFNumberFloat64Type ||
                     num_type == kCFNumberCGFloatType);
    if (is_float) {
        double dbl = 0.0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberFloat64Type, &dbl) && dbl > 0.0 && dbl <= 1.0) {
            long pct = lround(dbl * 100.0);
            return (pct >= 1 && pct <= 100) ? (int)pct : -1;
        }
        return -1;
    }
    int64_t ival = 0;
    if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &ival) && ival >= 1 && ival <= 100) {
        return (int)ival;
    }
    return -1;
}

// Strip every non-hex character (":", "-", spaces) so "aa-bb-cc-dd-ee-ff" and "aabbccddeeff"
// both read as the same 12-hex address string.
static NSString *bt_norm_addr_string(NSString *s) {
    NSMutableString *out = [NSMutableString stringWithCapacity:16];
    for (NSUInteger i = 0; i < s.length; i++) {
        unichar c = [s characterAtIndex:i];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
            [out appendFormat:@"%c", (char)c];
        }
    }
    return out.length == 12 ? out : nil;
}

// A per-pass IOKit HID battery map: 48-bit address -> percent, for Magic Keyboard/Mouse/Trackpad
// whose battery never surfaces on IOBluetoothDevice.
static NSMutableDictionary<NSNumber *, NSNumber *> *bt_ioid_battery_map(void) {
    NSMutableDictionary<NSNumber *, NSNumber *> *map = [NSMutableDictionary dictionary];
    const char *classes[2] = { "AppleDeviceManagementHIDEventService", "IOHIDDevice" };
    for (int ci = 0; ci < 2; ci++) {
        CFMutableDictionaryRef match = IOServiceMatching(classes[ci]);
        if (!match) continue;
        io_iterator_t iter = 0;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) continue;
        io_registry_entry_t entry = 0;
        while ((entry = IOIteratorNext(iter)) != 0) {
            CFMutableDictionaryRef props = NULL;
            if (IORegistryEntryCreateCFProperties(entry, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
                NSString *addr_norm = nil;
                CFTypeRef raw_addr = CFDictionaryGetValue(props, CFSTR("DeviceAddress"));
                if (raw_addr && CFGetTypeID(raw_addr) == CFStringGetTypeID()) {
                    addr_norm = bt_norm_addr_string((__bridge NSString *)raw_addr);
                }
                if (!addr_norm) {
                    CFTypeRef raw_ser = CFDictionaryGetValue(props, CFSTR("SerialNumber"));
                    if (raw_ser && CFGetTypeID(raw_ser) == CFStringGetTypeID()) {
                        addr_norm = bt_norm_addr_string((__bridge NSString *)raw_ser);
                    }
                }
                CFTypeRef raw_pct = CFDictionaryGetValue(props, CFSTR("BatteryPercent"));
                int pct = bt_cfnumber_percent(raw_pct);
                if (addr_norm && pct > 0) {
                    NSScanner *sc = [NSScanner scannerWithString:addr_norm];
                    unsigned long long v = 0uLL;
                    if ([sc scanHexLongLong:&v] && v > 0uLL && v <= 0xFFFFFFFFFFFFuLL) {
                        map[@(v)] = @(pct);
                    }
                }
                CFRelease(props);
            }
            IOObjectRelease(entry);
        }
        IOObjectRelease(iter);
    }
    return map;
}

// Write a bare `BT_V1\nSTATUS\t<status>\n` payload (no device rows).
static void bt_write_status(const char *status) {
    uint64_t seq = g2_tsv_slot_next_seq(&g_bt_slot);
    NSMutableString *out = [NSMutableString stringWithCapacity:64];
    [out appendString:@"BT_V1\n"];
    [out appendFormat:@"STATUS\t%s\n", status];
    (void)g2_tsv_slot_store(&g_bt_slot, seq, out);
}

static void bt_enumerate_into_slot(void) {
    @autoreleasepool {
        NSArray<IOBluetoothDevice *> *devs = [IOBluetoothDevice pairedDevices];
        // The enumeration itself can surface (or lose) the TCC grant; re-check after it so a
        // Don't Allow or a revoked grant reads 'denied', never a false 'ready'/empty list.
        CBManagerAuthorization auth = CBManager.authorization;
        if (auth == CBManagerAuthorizationDenied || auth == CBManagerAuthorizationRestricted) {
            bt_write_status("denied");
            return;
        }
        NSMutableDictionary<NSNumber *, NSNumber *> *batt = bt_ioid_battery_map();
        NSMutableString *out = [NSMutableString stringWithCapacity:4096];
        [out appendString:@"BT_V1\n"];
        [out appendString:@"STATUS\tready\n"];
        for (IOBluetoothDevice *dev in devs) {
            if (![dev isPaired]) continue;
            const BluetoothDeviceAddress *bda = [dev getAddress];
            uint64_t addr = bt_addr48(bda);
            if (addr == 0uLL || addr > 0xFFFFFFFFFFFFuLL) continue;
            NSString *name_s = [dev nameOrAddress] ?: [dev addressString] ?: @"";
            NSString *name = g2_tsv_field_ns(name_s, 160);
            if (name.length == 0) continue;

            const char *kind = bt_kind_for_dev(dev);
            int connected = [dev isConnected] ? 1 : 0;
            int single = bt_battery_percent(dev, "batteryPercentSingle");
            if (single < 0) single = bt_battery_percent(dev, "batteryPercentCombined");
            int left = bt_battery_percent(dev, "batteryPercentLeft");
            int right = bt_battery_percent(dev, "batteryPercentRight");
            int casep = bt_battery_percent(dev, "batteryPercentCase");
            // IOKit HID fallback: Magic Keyboard / Mouse / Trackpad report battery there, not above.
            if (single < 0 && left < 0 && right < 0 && casep < 0 && connected) {
                NSNumber *p = batt[@(addr)];
                if (p) single = p.intValue;
            }
            NSDate *recent = dev.recentAccessDate;
            int64_t recent_s = recent ? (int64_t)[recent timeIntervalSince1970] : 0;

            [out appendFormat:@"BT\t%012llx\t%@\t%s\t%d\t%s\t%s\t%s\t%s\t%lld\n",
                addr, name, kind, connected,
                (single >= 0 ? [[NSString stringWithFormat:@"%d", single] UTF8String] : "-"),
                (left >= 0 ? [[NSString stringWithFormat:@"%d", left] UTF8String] : "-"),
                (right >= 0 ? [[NSString stringWithFormat:@"%d", right] UTF8String] : "-"),
                (casep >= 0 ? [[NSString stringWithFormat:@"%d", casep] UTF8String] : "-"),
                recent_s];
        }
        uint64_t seq = g2_tsv_slot_next_seq(&g_bt_slot);
        (void)g2_tsv_slot_store(&g_bt_slot, seq, out);
    }
}

static void bt_refresh_payload(uint64_t target, bool ask_perm);

// Retained CoreBluetooth gate: requests authorization once (popping the TCC alert with no power
// prompt) and re-enumerates the moment the grant settles, Allow or Don't Allow.
@interface SBBluetoothPermGate : NSObject <CBCentralManagerDelegate>
@property (nonatomic, strong) CBCentralManager *central;
@property (nonatomic) uint64_t target;
- (instancetype)initWithTarget:(uint64_t)target queue:(dispatch_queue_t)q;
@end

static SBBluetoothPermGate *g_bt_perm_gate = nil;

@implementation SBBluetoothPermGate
- (instancetype)initWithTarget:(uint64_t)target queue:(dispatch_queue_t)q {
    self = [super init];
    if (self) {
        _target = target;
        // CBCentralManager's delegate is weak; the static strong reference keeps this gate (and its
        // manager) alive until the authorization decision lands.
        _central = [[CBCentralManager alloc] initWithDelegate:self queue:q
            options:@{ CBCentralManagerOptionShowPowerAlertKey : @NO }];
    }
    return self;
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    (void)central;
    CBManagerAuthorization auth = CBManager.authorization;
    if (auth == CBManagerAuthorizationNotDetermined) return;  // TCC alert still pending.
    // The decision landed: stop suppressing blur, release the gate, and re-enumerate.
    atomic_store(&g_bt_perm_prompt_active, false);
    g_bt_perm_gate = nil;
    bt_refresh_payload(_target, false);
}
@end

static void bt_refresh_payload(uint64_t target, bool ask_perm) {
    CBManagerAuthorization auth = CBManager.authorization;
    if (auth == CBManagerAuthorizationDenied || auth == CBManagerAuthorizationRestricted) {
        bt_write_status("denied");
        if (target) switchblade_desktop_notify_host(target, SWITCHBLADE_MENU_BLUETOOTH_READY);
        return;
    }
    if (auth == CBManagerAuthorizationNotDetermined) {
        if (!ask_perm) {
            bt_write_status("needs_permission");
            if (target) switchblade_desktop_notify_host(target, SWITCHBLADE_MENU_BLUETOOTH_READY);
            return;
        }
        // Explicit entry: ask CoreBluetooth once and wait for the TCC decision, keeping blur
        // suppression up the whole time the alert shows; the delegate re-enumerates on settlement.
        atomic_store(&g_bt_perm_prompt_active, true);
        if (!g_bt_perm_gate) {
            g_bt_perm_gate = [[SBBluetoothPermGate alloc] initWithTarget:target queue:g_bt_enum_q];
        }
        return;
    }
    bool power_on = true;
    if (IOBluetoothPreferenceGetControllerPowerState) {
        power_on = IOBluetoothPreferenceGetControllerPowerState() != 0;
    }
    if (!power_on) {
        bt_write_status("power_off");
    } else {
        @autoreleasepool { bt_enumerate_into_slot(); }
    }
    if (target) switchblade_desktop_notify_host(target, SWITCHBLADE_MENU_BLUETOOTH_READY);
}

uint64_t switchblade_mac_bluetooth_request(uint64_t host, uint64_t ask_perm) {
    bt_ensure_init();
    uint64_t target = switchblade_desktop_live_host(host);
    if (!target) return 0uLL;
    dispatch_async(g_bt_enum_q, ^{ bt_refresh_payload(target, ask_perm != 0u); });
    return 1uLL;
}

uint64_t switchblade_mac_bluetooth_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_bt_slot, buf, cap, false);
}

uint64_t switchblade_mac_bluetooth_action(uint64_t host, uint64_t addr48, uint64_t op) {
    bt_ensure_init();
    if (addr48 == 0uLL || addr48 > 0xFFFFFFFFFFFFuLL) return 0uLL;
    if (op != SWITCHBLADE_BT_OP_CONNECT && op != SWITCHBLADE_BT_OP_DISCONNECT) return 0uLL;
    uint64_t target = switchblade_desktop_live_host(host);
    // Headless and zero hosts never touch real IOBluetooth hardware.
    if (!target) return 0uLL;
    // Decode the 48-bit address into a struct the block copies by value (blocks cannot capture C arrays).
    BluetoothDeviceAddress bda;
    uint64_t cur = addr48;
    for (int i = 5; i >= 0; i--) {
        bda.data[i] = (uint8_t)(cur & 0xFFuLL);
        cur >>= 8;
    }
    dispatch_async(g_bt_action_q, ^{
        @autoreleasepool {
            IOBluetoothDevice *dev = [IOBluetoothDevice deviceWithAddress:&bda];
            // Serialize every follow-up refresh onto the enum queue so an older in-flight pass can't
            // overwrite post-connect state, and cover the unresolvable/unpaired case too so a stuck
            // 'in_flight' row always clears in the UI.
            if (!dev || ![dev isPaired]) {
                dispatch_async(g_bt_enum_q, ^{ bt_refresh_payload(target, false); });
                return;
            }
            if (op == SWITCHBLADE_BT_OP_CONNECT) {
                (void)[dev openConnection];
            } else {
                (void)[dev closeConnection];
            }
            dispatch_async(g_bt_enum_q, ^{ bt_refresh_payload(target, false); });
        }
    });
    return 1uLL;
}
