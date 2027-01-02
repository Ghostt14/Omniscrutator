// Real coordinator and marker files in a private temporary directory. All
// keyboards, permissions, tap transitions, process waits and signals are fake.
#import <Foundation/Foundation.h>
#import <ApplicationServices/ApplicationServices.h>
#import <IOKit/hidsystem/IOHIDEventSystemClient.h>
#import <IOKit/hidsystem/IOHIDServiceClient.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hidsystem/IOHIDLib.h>
#include "summon_keys_core.h"
#include "shortcut_mac.h"
#include <assert.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

static NSArray *current, *second, *third, *fourth;
static bool keyboard = true, acceptWrites = true, listening = true, trusted = true, tap = true, onConsole = true;
static bool armed, shiftOn, blockRead, stallChild, stallGuard, killed;
static int attempts, fallbacks, clients, guards;
static uint32_t quickPress;
static dispatch_semaphore_t blocked, resume, writeSignal;
static NSString *marker, *apply, *restore;

static IOHIDEventSystemClientRef fakeClient(void) {
    assert(!NSThread.isMainThread);
    clients++;
    return (IOHIDEventSystemClientRef)CFRetain(CFSTR("client"));
}

static NSArray *__strong *fakeSlot(IOHIDServiceClientRef svc) {
    id name = (__bridge id)svc;
    if ([name isEqual:@"second"]) return &second;
    if ([name isEqual:@"third"]) return &third;
    if ([name isEqual:@"fourth"]) return &fourth;
    return &current;
}

static NSArray *fakeServices(void) {
    if (!keyboard) return @[];
    NSMutableArray *out = [NSMutableArray arrayWithObject:@"first"];
    if (second) [out addObject:@"second"];
    if (third) [out addObject:@"third"];
    if (fourth) [out addObject:@"fourth"];
    return out;
}

static CFTypeRef fakeRead(IOHIDServiceClientRef svc) {
    if (blockRead) {
        blockRead = false;
        dispatch_semaphore_signal(blocked);
        assert(dispatch_semaphore_wait(resume, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    }
    return CFBridgingRetain(*fakeSlot(svc));
}

static Boolean fakeWrite(IOHIDServiceClientRef svc, CFArrayRef value) {
    attempts++;
    if (acceptWrites) *fakeSlot(svc) = [(__bridge NSArray *)value copy];
    if (writeSignal) dispatch_semaphore_signal(writeSignal);
    // Report success even if the actual service ignored the request.
    return true;
}

static int fakeSpawn(pid_t *pid, const char *path) {
    assert(!NSThread.isMainThread);
    if (strcmp(path, "/usr/bin/hidutil") == 0) {
        fallbacks++;
        if (stallChild) {
            *pid = 123;
            killed = false;
            return 0;
        }
    } else {
        assert(!strcmp(path, "/bin/sh"));
        guards++;
        if (stallGuard) {
            *pid = 456;
            killed = false;
            return 0;
        }
    }
    return EACCES;
}

static int fakeKill(pid_t pid, int sig) {
    if (sig == SIGTERM && (pid == -456 || pid == 456)) return -1;
    assert((pid == 123 || pid == 456) && sig == SIGKILL);
    killed = true;
    return 0;
}

static pid_t fakeWait(pid_t pid, int *status, int opts) {
    assert((pid == 123 || pid == 456) && opts == WNOHANG);
    if (status) *status = 0;
    return killed ? pid : 0;
}

static int portsCreated, portsDestroyed, iterNextCount, liveObjects, matchAdds;
static io_object_t nextFakeObj = 100;
static io_iterator_t lastIter = IO_OBJECT_NULL;
static IOServiceMatchingCallback lastMatchCb;
static void *lastMatchRefcon;
static dispatch_queue_t lastPortQueue;
static NSDictionary *lastMatching;
static NSNotificationCenter *fakeCenter;

static IONotificationPortRef fakePortCreate(mach_port_t mainPort) {
    (void)mainPort;
    portsCreated++;
    return (IONotificationPortRef)(uintptr_t)(0x5000 + portsCreated);
}

static void fakePortSetQueue(IONotificationPortRef port, dispatch_queue_t queue) {
    assert(port && queue); lastPortQueue = queue;
}
static void fakePortDestroy(IONotificationPortRef port) {
    assert(port); portsDestroyed++; lastPortQueue = nil;
}

static kern_return_t fakeAddMatching(IONotificationPortRef port, const io_name_t type, CFDictionaryRef matching,
                                     IOServiceMatchingCallback cb, void *refcon, io_iterator_t *outIter) {
    assert(port != NULL && strcmp(type, kIOFirstMatchNotification) == 0 && matching != NULL && cb != NULL);
    lastMatching = [(__bridge NSDictionary *)matching copy];
    CFRelease(matching);
    matchAdds++;
    lastMatchCb = cb;
    lastMatchRefcon = refcon;
    lastIter = nextFakeObj++;
    liveObjects++;
    *outIter = lastIter;
    return KERN_SUCCESS;
}

static io_object_t fakeIterNext(io_iterator_t iter) {
    assert(iter == lastIter && iter != IO_OBJECT_NULL);
    if (iterNextCount <= 0) return IO_OBJECT_NULL;
    iterNextCount--;
    liveObjects++;
    return nextFakeObj++;
}

static kern_return_t fakeObjectRelease(io_object_t obj) {
    assert(obj != IO_OBJECT_NULL && liveObjects > 0);
    liveObjects--;
    if (obj == lastIter) lastIter = IO_OBJECT_NULL;
    return KERN_SUCCESS;
}

// Drive deadlines deterministically without sleeping the test runner.
static uint64_t now = 10 * NSEC_PER_SEC;
#define clock_gettime_nsec_np(kind) now
#define usleep(us) ((void)(now += (us) * 1000ULL))
#define AXIsProcessTrusted() trusted
#define IOHIDEventSystemClientCreateSimpleClient(allocator) fakeClient()
#define IOHIDEventSystemClientCopyServices(client) ((void)(client), CFBridgingRetain(fakeServices()))
#define IOHIDServiceClientConformsTo(svc, page, usage) ((void)(svc), true)
#define IOHIDServiceClientCopyProperty(svc, key) fakeRead(svc)
#define IOHIDServiceClientSetProperty(svc, key, value) fakeWrite(svc, value)
#define IOHIDCheckAccess(kind) (listening ? kIOHIDAccessTypeGranted : kIOHIDAccessTypeDenied)
#define posix_spawn(pid, path, actions, attr, args, env) ((void)(args), fakeSpawn(pid, path))
#define kill(pid, sig) fakeKill(pid, sig)
#define waitpid(pid, status, opts) fakeWait(pid, status, opts)
#define IONotificationPortCreate(port) fakePortCreate(port)
#define IONotificationPortSetDispatchQueue(port, q) fakePortSetQueue(port, q)
#define IONotificationPortDestroy(port) fakePortDestroy(port)
#define IOServiceAddMatchingNotification(p, t, m, cb, rc, it) fakeAddMatching(p, t, m, cb, rc, it)
static bool fakeCapsLockOn = false;
static int capsLockGets = 0, capsLockSets = 0;
static io_service_t fakeGetMatchingService(mach_port_t p, CFDictionaryRef m) {
    (void)p; if (m) CFRelease(m); liveObjects++; return nextFakeObj++;
}
static kern_return_t fakeServiceOpen(io_service_t s, task_port_t t, uint32_t ty, io_connect_t *c) {
    (void)s; (void)t; (void)ty; *c = 0x77; return KERN_SUCCESS;
}
static kern_return_t fakeGetModLock(io_connect_t c, int sel, bool *state) {
    assert(c == 0x77 && sel == kIOHIDCapsLockState); capsLockGets++; *state = fakeCapsLockOn; return KERN_SUCCESS;
}
static kern_return_t fakeSetModLock(io_connect_t c, int sel, bool state) {
    assert(c == 0x77 && sel == kIOHIDCapsLockState); capsLockSets++; fakeCapsLockOn = state; return KERN_SUCCESS;
}
#define IOServiceGetMatchingService(p, m) fakeGetMatchingService(p, m)
#define IOServiceOpen(s, t, ty, c) fakeServiceOpen(s, t, ty, c)
#define IOServiceClose(c) ((void)(c), KERN_SUCCESS)
#define IOHIDGetModifierLockState(c, sel, st) fakeGetModLock(c, sel, st)
#define IOHIDSetModifierLockState(c, sel, st) fakeSetModLock(c, sel, st)
#define IOIteratorNext(it) fakeIterNext(it)
#define IOObjectRelease(obj) fakeObjectRelease(obj)
#define HK_WATCH_RETRY_NS (20ULL * NSEC_PER_MSEC)
#define HK_WATCH_RETRY_LEEWAY_NS (2ULL * NSEC_PER_MSEC)
#define HK_WATCH_CENTER fakeCenter
#include "hyperkey_mac.m"

bool switchblade_desktop_is_headless(void) { return false; }
bool switchblade_session_on_console(void) { return onConsole; }
void switchblade_summon_keys_request_hyper(bool on) {
    switchblade_hyperkey_on_tap(on && tap);
}
bool switchblade_summon_keys_set_hyper(bool on, bool shift, uint32_t quick) {
    armed = on && tap;
    shiftOn = shift;
    quickPress = quick;
    return armed;
}

static uint64_t request(uint64_t config, NSString *ap, NSString *rs) {
    return switchblade_mac_hyperkey_set(1, config,
        (const uint8_t *)ap.UTF8String, [ap lengthOfBytesUsingEncoding:NSUTF8StringEncoding],
        (const uint8_t *)rs.UTF8String, [rs lengthOfBytesUsingEncoding:NSUTF8StringEncoding],
        (const uint8_t *)marker.UTF8String, [marker lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
}

static void drain(void) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(hk_queue(), ^{ dispatch_semaphore_signal(done); });
    assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
}

static uint64_t pollStatus(uint64_t config) {
    return request(config | SWITCHBLADE_HYPERKEY_POLL, nil, nil);
}

static uint64_t finish(uint64_t config, NSString *ap, NSString *rs) {
    assert(request(config, ap, rs) == SWITCHBLADE_HYPERKEY_PENDING);
    drain();
    return pollStatus(config);
}

static NSArray *baseline(void) {
    uint8_t buf[4096];
    uint64_t n = switchblade_mac_hyperkey_read_mapping(1, buf, sizeof(buf));
    assert(n > 0 && n < sizeof(buf));
    return [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:buf length:n] options:0 error:nil];
}

static bool marked(void) { return [NSFileManager.defaultManager fileExistsAtPath:marker]; }

// In-memory events only. Exercise each real HID mapping and both tap representations
// of F18, through the exact panel conversion and the modifier bits registered on save.
static void test_recorder(void) {
    uint64_t usages[] = { 0x700000039, 0x7000000E7, 0x7000000E6, 0x7000000E5, 0x7000000E0, 0x7000000E4, 0x7000000E3, 0x7000000E2, 0x7000000E1 };
    assert(hk_source(9) == nil);
    NSArray *f1Map = @[@{ @"HIDKeyboardModifierMappingSrc": @0x70000003A,
                          @"HIDKeyboardModifierMappingDst": @0x70000006D }];
    assert(!hk_matches(f1Map, @[], 3) && !hk_replaceable(f1Map, @[]));
    for (unsigned key = 0; key < 9; key++) {
        NSArray *map = @[@{ @"HIDKeyboardModifierMappingSrc": @(usages[key]),
                             @"HIDKeyboardModifierMappingDst": @0x70000006D }];
        assert(hk_matches(map, @[], key));
        for (unsigned shift = 0; shift < 2; shift++) {
            SkCore c;
            sk_init(&c);
            sk_set_hyper(&c, true, shift, SK_QUICK_ESCAPE);
            SkInput trigger = { .kind = key ? SK_IN_FLAGS : SK_IN_KEY_DOWN, .keycode = SK_KEY_F18, .hyper_down = true };
            uint32_t fx, held;
            assert(sk_on_input(&c, &trigger, true, false, 0, &fx) == SK_SWALLOW);
            assert(sk_recorder_edge(&c, false, &trigger, &held) && held == (shift ? 15u : 13u));
            SkInput letter = { .kind = SK_IN_KEY_DOWN, .keycode = kVK_ANSI_O };
            assert(sk_on_input(&c, &letter, true, false, 0, &fx) == SK_PASS && (fx & SK_FX_HYPER_MODS));
            CGEventFlags translated = ui_shortcut_flags(sk_hyper_mods(&c));
            NSEvent *e = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint
                modifierFlags:(NSEventModifierFlags)translated timestamp:0 windowNumber:0 context:nil
                characters:@"" charactersIgnoringModifiers:@"o" isARepeat:NO keyCode:letter.keycode];
            HostEvent recorded;
            assert(ui_shortcut_event(e, 0, 1, &recorded));
            assert(recorded.kind == SWITCHBLADE_EV_KEY && recorded.b == 31 && recorded.mods == held);
            assert(ui_shortcut_carbon(recorded.mods) == (UInt32)(cmdKey | optionKey | controlKey | (shift ? shiftKey : 0)));
            NSEvent *repeat = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint
                modifierFlags:0 timestamp:0 windowNumber:0 context:nil
                characters:@"\r" charactersIgnoringModifiers:@"\r" isARepeat:YES keyCode:kVK_Return];
            assert(!ui_shortcut_event(repeat, 13, 2, &recorded));
            trigger.kind = key ? SK_IN_FLAGS : SK_IN_KEY_UP;
            trigger.hyper_down = false;
            assert(sk_on_input(&c, &trigger, true, false, 0, &fx) == SK_SWALLOW);
            assert(sk_recorder_edge(&c, true, &trigger, &held) && !held && !(fx & SK_FX_HYPER_QUICK));
            assert(sk_on_input(&c, &letter, true, false, 0, &fx) == SK_PASS && !(fx & SK_FX_HYPER_MODS));
            // A later press matches the same keycode and mask while the panel is hidden.
            trigger.kind = SK_IN_KEY_DOWN;
            assert(sk_on_input(&c, &trigger, false, false, 0, &fx) == SK_SWALLOW);
            assert(sk_on_input(&c, &letter, false, false, 0, &fx) == SK_PASS && (fx & SK_FX_HYPER_MODS));
            assert(letter.keycode == recorded.b && sk_hyper_mods(&c) == recorded.mods);
        }
    }
}

static void test_options_and_hardware(void) {
    assert([current[0][@"HIDKeyboardModifierMappingDst"] unsignedLongLongValue] == 0x700000029ULL);
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_READY && [baseline() isEqual:current]);
    assert(!armed && !marked());
    stallGuard = true;
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE);
    assert(armed && attempts == 1 && fallbacks == 0 && clients >= 4 && guards == 1);
    assert([current isEqual:hk_decode(apply)]);
    struct stat st;
    assert(stat(marker.fileSystemRepresentation, &st) == 0 && (st.st_mode & 0777) == 0600);
    // Shift and quick press are tap settings only.
    assert(finish(7, nil, nil) == SWITCHBLADE_HYPERKEY_ACTIVE);
    assert(armed && shiftOn && quickPress == 1 && attempts == 1 && guards == 1);
    assert(finish(9, nil, nil) == SWITCHBLADE_HYPERKEY_ACTIVE);
    assert(armed && !shiftOn && quickPress == 2 && attempts == 1 && guards == 1);
    assert(finish(SWITCHBLADE_HYPERKEY_ON | SWITCHBLADE_HYPERKEY_QUICK_SUMMON, nil, nil) == SWITCHBLADE_HYPERKEY_ACTIVE);
    assert(armed && !shiftOn && quickPress == SK_QUICK_SUMMON && attempts == 1 && guards == 1);
    NSString *right = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x700000029},{\"HIDKeyboardModifierMappingSrc\":0x7000000E7,\"HIDKeyboardModifierMappingDst\":0x70000006D}]}";
    assert(finish(17, nil, nil) == SWITCHBLADE_HYPERKEY_READY);
    assert([baseline() isEqual:hk_decode(restore)]);
    assert(finish(17, right, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && [current isEqual:hk_decode(right)]);
    assert(guards == 1);
    // Switch to Right Shift (key 3, 0x7000000E5) and toggle Include Shift without rewriting HID.
    NSString *rshift = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x700000029},{\"HIDKeyboardModifierMappingSrc\":0x7000000E5,\"HIDKeyboardModifierMappingDst\":0x70000006D}]}";
    uint64_t rshiftCfg = SWITCHBLADE_HYPERKEY_ON | (3uLL << 4);
    assert(finish(rshiftCfg, nil, nil) == SWITCHBLADE_HYPERKEY_READY);
    assert(finish(rshiftCfg, rshift, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && [current isEqual:hk_decode(rshift)] && !shiftOn);
    int rshiftWrites = attempts;
    assert(finish(rshiftCfg | SWITCHBLADE_HYPERKEY_SHIFT, nil, nil) == SWITCHBLADE_HYPERKEY_ACTIVE && shiftOn && attempts == rshiftWrites);
    assert(finish(rshiftCfg, nil, nil) == SWITCHBLADE_HYPERKEY_ACTIVE && !shiftOn && attempts == rshiftWrites);
    // Switch to Left Ctrl (key 4, 0x7000000E0) and Left Shift (key 8, 0x7000000E1): stays clear of POLL (bit 8).
    NSString *lctrl = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x700000029},{\"HIDKeyboardModifierMappingSrc\":0x7000000E0,\"HIDKeyboardModifierMappingDst\":0x70000006D}]}";
    uint64_t lctrlCfg = SWITCHBLADE_HYPERKEY_ON | (4uLL << 4);
    assert(finish(lctrlCfg, nil, nil) == SWITCHBLADE_HYPERKEY_READY && finish(lctrlCfg, lctrl, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && [current isEqual:hk_decode(lctrl)]);
    NSString *lshift = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x700000029},{\"HIDKeyboardModifierMappingSrc\":0x7000000E1,\"HIDKeyboardModifierMappingDst\":0x70000006D}]}";
    uint64_t lshiftCfg = SWITCHBLADE_HYPERKEY_ON | (8uLL << 4);
    assert(finish(lshiftCfg, nil, nil) == SWITCHBLADE_HYPERKEY_READY && finish(lshiftCfg, lshift, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && [current isEqual:hk_decode(lshift)]);
    assert(finish(rshiftCfg, rshift, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && [current isEqual:hk_decode(rshift)]);
    assert(guards == 1);
    // A fresh keyboard has no map; recheck must inspect it as well as the first.
    second = @[];
    g_hk_next_check = 0;
    (void)pollStatus(rshiftCfg);
    drain();
    assert(pollStatus(rshiftCfg) == SWITCHBLADE_HYPERKEY_ACTIVE && [second isEqual:current]);
    assert(finish(0, nil, nil) == 0 && [second isEqual:hk_decode(restore)] && !armed && !marked());
    assert(killed); // a guard that ignores both TERM signals cannot wedge disable
    stallGuard = false;
    second = nil;
    keyboard = false;
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_NO_KEYBOARD && !armed);
    keyboard = true;
    g_hk_next_check = 0;
    (void)pollStatus(1);
    drain();
    assert(pollStatus(1) == SWITCHBLADE_HYPERKEY_READY);
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE);
    now += 2 * NSEC_PER_SEC;
    assert(pollStatus(1) != SWITCHBLADE_HYPERKEY_ACTIVE); // hung run loop
    switchblade_hyperkey_on_tap(false);
    assert(pollStatus(1) != SWITCHBLADE_HYPERKEY_ACTIVE);
    drain();
    assert(!armed && [current isEqual:hk_decode(restore)] && !marked());
}

static void test_failures_and_crash(void) {
    trusted = false;
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_NEEDS_AX && !armed);
    trusted = true;
    tap = false;
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && !armed && !marked());
    tap = true;
    listening = false;
    acceptWrites = false;
    stallChild = true;
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_NEEDS_INPUT);
    assert(killed && !armed && [current isEqual:hk_decode(restore)] && fallbacks == 1 && !marked());
    stallChild = false;
    // A listening denial is a hint on failure, not a veto of a working tap and verified service.
    acceptWrites = true;
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && marked());
    listening = true;
    acceptWrites = false;
    assert(finish(0, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && !armed && marked());
    assert(fallbacks == 2);
    acceptWrites = true;
    assert(finish(0, nil, nil) == 0 && [current isEqual:hk_decode(restore)] && !marked());

    // Force quit with the preference saved on, no guard restore. Discard process
    // memory only, then drive the exact prepare/apply sequence of the next launch.
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE);
    dispatch_sync(hk_queue(), ^{
        g_hk_apply = g_hk_restore = nil;
        hk_release();
        armed = false;
        atomic_store(&g_hk_consuming, false);
    });
    int lease = open([marker stringByAppendingString:@".lock"].fileSystemRepresentation, O_RDWR);
    assert(lease >= 0 && flock(lease, LOCK_EX | LOCK_NB) == 0);
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && marked()); // old guard still owns it
    close(lease);
    acceptWrites = false;
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && marked() && !armed);
    acceptWrites = true;
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_READY && !marked());
    assert([baseline() isEqual:hk_decode(restore)] && [baseline() isEqual:current]);
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE);
    assert(finish(0, nil, nil) == 0 && [current isEqual:hk_decode(restore)] && !marked());
}

static void test_distinct_keyboard_maps(void) {
    NSArray *foreign = @[@{@"HIDKeyboardModifierMappingSrc": @0x7000000E7,
                           @"HIDKeyboardModifierMappingDst": @0x700000029}];
    int before = fallbacks;
    second = foreign;
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && !armed && !marked());
    second = nil;
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE);
    second = foreign;
    assert(finish(7, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && !armed && marked());
    assert([second isEqual:foreign] && [current isEqual:hk_decode(restore)] && before == fallbacks);
    second = nil;
    assert(finish(0, nil, nil) == 0 && !marked());
}

static NSDictionary *hkPair(uint64_t src, uint64_t dst) {
    return @{ @"HIDKeyboardModifierMappingSrc": @(src), @"HIDKeyboardModifierMappingDst": @(dst) };
}

static void test_reordered_keyboard_maps(void) {
    // Helper edge cases: nil, empty, mismatches, duplicate Src, and malformed entries.
    assert(!hk_maps_equal(nil, nil) && !hk_maps_equal(nil, @[]) && !hk_maps_equal(@[], nil));
    assert(hk_maps_equal(@[], @[]));
    NSArray *ab = @[hkPair(0x700000080, 0x70000006E), hkPair(0xC000000E9, 0x70000006E)];
    NSArray *ba = @[hkPair(0xC000000E9, 0x70000006E), hkPair(0x700000080, 0x70000006E)];
    assert(hk_maps_equal(ab, ba));
    assert(!hk_maps_equal(ab, @[hkPair(0xC000000E9, 0x70000006E), hkPair(0x700000080, 0x70000006C)]));
    assert(!hk_maps_equal(ab, @[hkPair(0xC000000EA, 0x70000006E), hkPair(0x700000080, 0x70000006E)]));
    assert(!hk_maps_equal(ab, @[hkPair(0x700000080, 0x70000006E)]));

    NSArray *dup1 = @[hkPair(0x700000039, 0x700000029), hkPair(0x700000039, 0x7000000E0)];
    NSArray *dup2 = @[hkPair(0x700000039, 0x7000000E0), hkPair(0x700000039, 0x700000029)];
    assert(hk_maps_equal(dup1, [dup1 copy]));
    assert(!hk_maps_equal(dup1, dup2));
    NSArray *dup3a = @[hkPair(0x700000080, 0x70000006E), dup1[0], dup1[1]];
    NSArray *dup3b = @[dup1[0], dup1[1], hkPair(0x700000080, 0x70000006E)];
    assert(!hk_maps_equal(dup3a, dup3b));

    NSDictionary *extra = @{ @"HIDKeyboardModifierMappingSrc": @1, @"HIDKeyboardModifierMappingDst": @2, @"Extra": @3 };
    assert(hk_maps_equal(@[extra, hkPair(4, 5)], @[extra, hkPair(4, 5)]));
    assert(!hk_maps_equal(@[extra, hkPair(4, 5)], @[hkPair(4, 5), extra]));
    NSDictionary *boolEntry = @{ @"HIDKeyboardModifierMappingSrc": @YES, @"HIDKeyboardModifierMappingDst": @2 };
    assert(!hk_maps_equal(@[hkPair(4, 5), hkPair(1, 2)], @[boolEntry, hkPair(4, 5)]));
    NSDictionary *strEntry = @{ @"HIDKeyboardModifierMappingSrc": @"1", @"HIDKeyboardModifierMappingDst": @2 };
    assert(!hk_maps_equal(@[strEntry, hkPair(4, 5)], @[hkPair(4, 5), strEntry]));

    // Four HID keyboard services with the same 12 unique-Src entries in two orders
    // (Volume Up -> F19 at positions 2 and 7 on built-in, 11 and 12 on externals).
    NSDictionary *volUpA = hkPair(0x700000080, 0x70000006E);
    NSDictionary *volUpB = hkPair(0xC000000E9, 0x70000006E);
    NSArray *other10 = @[
        hkPair(0x70000007F, 0x700000069), hkPair(0x700000081, 0x70000006A),
        hkPair(0xC000000E2, 0x700000069), hkPair(0xC000000EA, 0x70000006A),
        hkPair(0xC0000006F, 0x70000006B), hkPair(0xC00000070, 0x70000006C),
        hkPair(0xFF0100000020, 0x70000006B), hkPair(0xFF0100000021, 0x70000006C),
        hkPair(0x700000068, 0x700000068), hkPair(0x700000035, 0x700000064),
    ];
    NSMutableArray *builtIn = [other10 mutableCopy];
    [builtIn insertObject:volUpA atIndex:1];
    [builtIn insertObject:volUpB atIndex:6];
    NSArray *external = [other10 arrayByAddingObjectsFromArray:@[volUpA, volUpB]];
    assert(builtIn.count == 12 && external.count == 12 && ![builtIn isEqual:external]);

    current = [builtIn copy];
    second = [external copy];
    third = [external copy];
    fourth = [external copy];
    __block NSArray *common = nil;
    dispatch_async(hk_queue(), ^{ common = hk_current(); });
    drain();
    assert([common isEqual:builtIn]);

    int fbBefore = fallbacks;
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_READY && [baseline() isEqual:builtIn]);
    NSString *twelveRestore = hk_encode(builtIn);
    NSDictionary *capsF18 = hkPair(0x700000039, 0x70000006D);
    NSArray *builtInApplied = [builtIn arrayByAddingObject:capsF18];
    NSString *twelveApply = hk_encode(builtInApplied);
    assert(twelveRestore && twelveApply);

    // Service enumeration order can also flip between prepare and apply.
    current = [external copy];
    second = [builtIn copy];
    assert(finish(1, twelveApply, twelveRestore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed && marked());
    assert(fallbacks == fbBefore);
    for (NSArray *svc in @[current, second, third, fourth]) assert([svc isEqual:builtInApplied]);

    // Reordered applied maps stay active, replaceable, and trigger no needless writes.
    NSArray *externalApplied = [@[capsF18] arrayByAddingObjectsFromArray:external];
    assert(hk_replaceable(externalApplied, builtIn));
    second = [externalApplied copy];
    third = [externalApplied copy];
    fourth = [externalApplied copy];
    int writesBefore = attempts;
    g_hk_next_check = 0;
    (void)pollStatus(1);
    drain();
    assert(pollStatus(1) == SWITCHBLADE_HYPERKEY_ACTIVE && armed && attempts == writesBefore);

    // Hotplugging an empty service repairs only that service while reordered peers pass readback.
    third = @[];
    g_hk_next_check = 0;
    (void)pollStatus(1);
    drain();
    assert(pollStatus(1) == SWITCHBLADE_HYPERKEY_ACTIVE && attempts == writesBefore + 1);
    assert([second isEqual:externalApplied] && [third isEqual:builtInApplied] && [fourth isEqual:externalApplied]);
    assert(fallbacks == fbBefore);

    // Restore succeeds cleanly across reordered applied maps and skips an already-restored peer.
    fourth = [external copy];
    writesBefore = attempts;
    assert(finish(0, nil, nil) == 0 && !armed && !marked() && fallbacks == fbBefore);
    assert(attempts == writesBefore + 3);
    assert([current isEqual:builtIn] && [second isEqual:builtIn] && [third isEqual:builtIn] && [fourth isEqual:external]);

    // Coordinator still rejects genuine mismatches and reordered duplicate Src entries.
    third = fourth = nil;
    current = ab;
    second = @[hkPair(0xC000000E9, 0x70000006E), hkPair(0x700000080, 0x70000006C)];
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && !armed && !marked());
    second = @[hkPair(0xC000000EA, 0x70000006E), hkPair(0x700000080, 0x70000006E)];
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && !armed && !marked());
    second = @[hkPair(0x700000080, 0x70000006E)];
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && !armed && !marked());
    current = dup1;
    second = dup2;
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED && !armed && !marked());
    second = [dup1 copy];
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_READY && [baseline() isEqual:dup1]);
    assert(finish(0, nil, nil) == 0 && !marked());

    second = nil;
    current = hk_decode(restore);
}

static void test_unrelated_external_remaps(void) {
    NSArray *isoSwap = @[
        @{@"HIDKeyboardModifierMappingSrc": @0x700000035, @"HIDKeyboardModifierMappingDst": @0x700000064},
        @{@"HIDKeyboardModifierMappingSrc": @0x700000064, @"HIDKeyboardModifierMappingDst": @0x700000035},
    ];
    NSString *emptyRestore = @"{\"UserKeyMapping\":[]}";
    // Empty baseline: another utility adds an unrelated ISO swap while Caps Lock -> F18 stays intact.
    current = @[];
    assert(finish(1, apply, emptyRestore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed);
    NSArray *withSwap = [hk_decode(apply) arrayByAddingObjectsFromArray:isoSwap];
    current = withSwap;
    int writesBefore = attempts;
    g_hk_next_check = 0;
    (void)pollStatus(1);
    drain();
    assert(pollStatus(1) == SWITCHBLADE_HYPERKEY_ACTIVE && armed && switchblade_hyperkey_consuming());
    assert(attempts == writesBefore && [current isEqual:withSwap]);
    // Tap-only option changes also keep the unrelated swap untouched.
    assert(finish(7, nil, nil) == SWITCHBLADE_HYPERKEY_ACTIVE && shiftOn && attempts == writesBefore);
    // A hotplugged empty second keyboard gets our map while the first keeps its ISO swap.
    second = @[];
    g_hk_next_check = 0;
    (void)pollStatus(7);
    drain();
    assert(pollStatus(7) == SWITCHBLADE_HYPERKEY_ACTIVE && [current isEqual:withSwap] && [second isEqual:hk_decode(apply)]);
    // Disabling removes only Caps Lock -> F18 and preserves the ISO swap.
    assert(finish(0, nil, nil) == 0 && !armed && !marked());
    assert([current isEqual:isoSwap] && [second isEqual:@[]]);
    second = nil;

    // Non-empty baseline (Caps Lock -> Escape): disable and source-key switch both preserve the ISO swap.
    current = hk_decode(restore);
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed);
    current = [hk_decode(apply) arrayByAddingObjectsFromArray:isoSwap];
    NSString *right = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x700000029},{\"HIDKeyboardModifierMappingSrc\":0x7000000E7,\"HIDKeyboardModifierMappingDst\":0x70000006D}]}";
    assert(finish(17, right, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed);
    NSArray *expectedRight = [[hk_decode(restore) arrayByAddingObjectsFromArray:isoSwap]
        arrayByAddingObject:@{@"HIDKeyboardModifierMappingSrc": @0x7000000E7, @"HIDKeyboardModifierMappingDst": @0x70000006D}];
    assert([current isEqual:expectedRight]);
    assert(finish(0, nil, nil) == 0 && !armed && !marked());
    assert([current isEqual:[hk_decode(restore) arrayByAddingObjectsFromArray:isoSwap]]);

    // Crash recovery with a stale marker preserves unrelated entries added before exit.
    current = hk_decode(restore);
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed);
    current = [hk_decode(apply) arrayByAddingObjectsFromArray:isoSwap];
    dispatch_sync(hk_queue(), ^{
        g_hk_apply = g_hk_restore = nil;
        hk_release();
        armed = false;
        atomic_store(&g_hk_consuming, false);
    });
    assert(finish(0, nil, nil) == 0 && !armed && !marked());
    assert([current isEqual:[hk_decode(restore) arrayByAddingObjectsFromArray:isoSwap]]);

    // Crash recovery also infers and restores a stale Left Ctrl (key 4) -> F18 mapping.
    NSString *rshift = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x700000029},{\"HIDKeyboardModifierMappingSrc\":0x7000000E0,\"HIDKeyboardModifierMappingDst\":0x70000006D}]}";
    current = hk_decode(restore);
    assert(finish(SWITCHBLADE_HYPERKEY_ON | (4uLL << 4), rshift, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed);
    current = [hk_decode(rshift) arrayByAddingObjectsFromArray:isoSwap];
    dispatch_sync(hk_queue(), ^{
        g_hk_apply = g_hk_restore = nil;
        hk_release();
        armed = false;
        atomic_store(&g_hk_consuming, false);
    });
    assert(finish(0, nil, nil) == 0 && !armed && !marked());
    assert([current isEqual:[hk_decode(restore) arrayByAddingObjectsFromArray:isoSwap]]);

    // Same-key conflict: another app overrides Caps Lock (or duplicates it) -> fail closed without clobbering.
    current = hk_decode(restore);
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed);
    NSArray *takenOver = [@[@{@"HIDKeyboardModifierMappingSrc": @0x700000039,
                              @"HIDKeyboardModifierMappingDst": @0x7000000E0}]
        arrayByAddingObjectsFromArray:isoSwap];
    current = takenOver;
    int fbBefore = fallbacks;
    g_hk_next_check = 0;
    (void)pollStatus(1);
    drain();
    assert(pollStatus(1) == SWITCHBLADE_HYPERKEY_FAILED && !armed && !switchblade_hyperkey_consuming());
    assert([current isEqual:takenOver] && marked() && fallbacks == fbBefore);
    current = hk_decode(restore);
    assert(finish(0, nil, nil) == 0 && !marked());

    // Switching to a source key another app remapped fails closed and preserves the foreign entry.
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed);
    NSDictionary *foreignRight = @{@"HIDKeyboardModifierMappingSrc": @0x7000000E7,
                                   @"HIDKeyboardModifierMappingDst": @0x700000029};
    current = [hk_decode(apply) arrayByAddingObject:foreignRight];
    assert(finish(17, right, restore) == SWITCHBLADE_HYPERKEY_FAILED && !armed && !marked());
    assert([current isEqual:[hk_decode(restore) arrayByAddingObject:foreignRight]]);
    current = hk_decode(restore);
}

static void test_bounded_and_latest(void) {
    blocked = dispatch_semaphore_create(0);
    resume = dispatch_semaphore_create(0);
    blockRead = true;
    assert(request(1, nil, nil) == SWITCHBLADE_HYPERKEY_PENDING);
    assert(dispatch_semaphore_wait(blocked, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    // The HID driver is still inside its read. Settings can poll, time out,
    // change options and switch off without waiting or running the main loop.
    assert(pollStatus(1) == SWITCHBLADE_HYPERKEY_PENDING);
    hk_timeout(g_hk_generation);
    assert(pollStatus(1) == SWITCHBLADE_HYPERKEY_FAILED);
    int before = attempts;
    assert(request(7, apply, restore) == SWITCHBLADE_HYPERKEY_PENDING);
    assert(request(0, nil, nil) == SWITCHBLADE_HYPERKEY_PENDING);
    dispatch_semaphore_signal(resume);
    drain();
    assert(pollStatus(0) == 0 && attempts == before && !marked() && !armed);

    assert(!hk_decode(@"{\"UserKeyMapping\":[{}]}"));
    assert(!hk_decode(@"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":true,\"HIDKeyboardModifierMappingDst\":1}]}"));
    assert(finish(17, apply, restore) == SWITCHBLADE_HYPERKEY_FAILED && !armed);
    current = @[@{}];
    uint8_t buf[4096];
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_FAILED);
    assert(switchblade_mac_hyperkey_read_mapping(1, buf, sizeof(buf)) == 0);
    current = nil;
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_READY);
    assert(switchblade_mac_hyperkey_read_mapping(1, buf, sizeof(buf)) == 2 && !strcmp((char *)buf, "[]"));
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_FAILED && !marked()); // baseline drift
    assert(finish(0, nil, nil) == 0);
}

static void runOnHk(void (^block)(void)) { dispatch_async(hk_queue(), block); drain(); }
static void fireArrival(int count) { runOnHk(^{ iterNextCount = count; lastMatchCb(lastMatchRefcon, lastIter); }); }

static void test_watch_repair_and_lifecycle(void) {
    current = hk_decode(restore);
    second = third = fourth = nil;
    assert(!g_hk_watch_active && portsCreated == portsDestroyed && liveObjects == 0);
    int addsBefore = matchAdds;

    // Prepare (READY) and failed activation must not start the watcher.
    assert(finish(1, nil, nil) == SWITCHBLADE_HYPERKEY_READY && !g_hk_watch_active && matchAdds == addsBefore);
    trusted = false;
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_NEEDS_AX && !g_hk_watch_active && matchAdds == addsBefore);
    trusted = true;

    // Activation registers keyboard IOHIDEventService matching and drains existing entries without extra writes.
    iterNextCount = 2;
    int writesBefore = attempts;
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && g_hk_watch_active);
    assert(matchAdds == addsBefore + 1 && lastPortQueue == hk_queue() && iterNextCount == 0 && liveObjects == 1);
    assert([lastMatching[@kIOProviderClassKey] isEqual:@"IOHIDEventService"]);
    assert([lastMatching[@kIOHIDDeviceUsagePageKey] isEqual:@(kHIDPage_GenericDesktop)]);
    assert([lastMatching[@kIOHIDDeviceUsageKey] isEqual:@(kHIDUsage_GD_Keyboard)]);
    assert(g_hk_watch_wake_obs != nil && g_hk_watch_screens_obs != nil && attempts == writesBefore + 1);

    // Option changes while active keep the single watcher registration.
    assert(finish(7, nil, nil) == SWITCHBLADE_HYPERKEY_ACTIVE && matchAdds == addsBefore + 1);

    // Empty iterator does not trigger a repair.
    int clientsBefore = clients;
    fireArrival(0);
    assert(clients == clientsBefore && g_hk_watch_retry == nil);

    // Immediate repair on arrival without advancing now or polling; drains multiple services once.
    assert(g_hk_next_check > now);
    second = @[];
    writesBefore = attempts;
    int guardsBefore = guards;
    fireArrival(2);
    assert(iterNextCount == 0 && liveObjects == 1 && attempts == writesBefore + 1 && guards == guardsBefore);
    assert([second isEqual:hk_decode(apply)] && g_hk_watch_retry != nil);

    // Bounded follow-up retry catches a keyboard appearing in IOHIDEventSystemClient after IOService match.
    writeSignal = dispatch_semaphore_create(0);
    writesBefore = attempts;
    runOnHk(^{ iterNextCount = 1; lastMatchCb(lastMatchRefcon, lastIter); assert(attempts == writesBefore); third = @[]; });
    assert(dispatch_semaphore_wait(writeSignal, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    drain();
    assert([third isEqual:hk_decode(apply)] && attempts == writesBefore + 1 && g_hk_watch_retry == nil);
    writeSignal = nil;

    // Back-to-back wake notifications coalesce into one queued repair and one retry timer.
    dispatch_semaphore_t hold = dispatch_semaphore_create(0), entered = dispatch_semaphore_create(0);
    dispatch_async(hk_queue(), ^{
        dispatch_semaphore_signal(entered);
        assert(dispatch_semaphore_wait(hold, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    });
    assert(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    clientsBefore = clients;
    [fakeCenter postNotificationName:NSWorkspaceDidWakeNotification object:nil];
    [fakeCenter postNotificationName:NSWorkspaceScreensDidWakeNotification object:nil];
    dispatch_semaphore_signal(hold);
    drain();
    assert(clients == clientsBefore + 1 && g_hk_watch_retry != nil);

    // Transient off-console or write failure skips teardown and clears g_hk_next_check for the next poll.
    runOnHk(^{
        onConsole = false;
        int wb = attempts;
        iterNextCount = 1; lastMatchCb(lastMatchRefcon, lastIter);
        assert(attempts == wb && g_hk_next_check == 0 && armed);
        onConsole = true; g_hk_next_check = now + 3 * NSEC_PER_SEC;
        acceptWrites = false; fourth = @[];
        iterNextCount = 1; lastMatchCb(lastMatchRefcon, lastIter);
        assert(g_hk_next_check == 0 && armed && [fourth isEqual:@[]]);
        acceptWrites = true; fourth = nil;
    });

    // Mid-switch (READY) does not write; switching to Right Cmd repairs only Right Cmd, not Caps Lock -> F18.
    NSString *right = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x700000029},{\"HIDKeyboardModifierMappingSrc\":0x7000000E7,\"HIDKeyboardModifierMappingDst\":0x70000006D}]}";
    assert(finish(17, nil, nil) == SWITCHBLADE_HYPERKEY_READY);
    dispatch_sync(hk_queue(), ^{ fourth = @[]; });
    writesBefore = attempts;
    fireArrival(1);
    assert(attempts == writesBefore && [fourth isEqual:@[]]);
    dispatch_sync(hk_queue(), ^{ fourth = nil; });
    assert(finish(17, right, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && matchAdds == addsBefore + 1);
    dispatch_sync(hk_queue(), ^{ fourth = @[]; });
    fireArrival(1);
    assert([fourth isEqual:hk_decode(right)]);

    // Disabling cancels the pending retry, removes observers, releases iterator and destroys the port.
    IOServiceMatchingCallback staleCb = lastMatchCb; void *staleRc = lastMatchRefcon; io_iterator_t staleIt = lastIter;
    assert(g_hk_watch_retry != nil);
    assert(finish(0, nil, nil) == 0 && !g_hk_watch_active && g_hk_watch_retry == nil);
    assert(g_hk_watch_wake_obs == nil && g_hk_watch_screens_obs == nil && g_hk_watch_port == NULL);
    assert(portsCreated == portsDestroyed && liveObjects == 0);
    second = @[];
    writesBefore = attempts;
    [fakeCenter postNotificationName:NSWorkspaceDidWakeNotification object:nil];
    dispatch_async(hk_queue(), ^{ staleCb(staleRc, staleIt); });
    [NSThread sleepForTimeInterval:0.05];
    drain();
    assert(attempts == writesBefore && [second isEqual:@[]]);

    // Shutdown also tears down the watcher cleanly.
    second = third = fourth = nil;
    assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && g_hk_watch_active);
    switchblade_hyperkey_shutdown();
    assert(!g_hk_watch_active && portsCreated == portsDestroyed && liveObjects == 0 && !marked());
}

int main(void) {
    @autoreleasepool {
        NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        marker = [dir stringByAppendingPathComponent:@"restore.json"];
        apply = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x70000006D}]}";
        restore = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x700000029}]}";
        fakeCenter = [[NSNotificationCenter alloc] init];
        current = hk_decode(restore);
        test_recorder();
        test_options_and_hardware();
        test_failures_and_crash();
        test_distinct_keyboard_maps();
        test_reordered_keyboard_maps();
        test_unrelated_external_remaps();
        test_bounded_and_latest();
        test_watch_repair_and_lifecycle();
        // Fast user switching pauses Hyperkey, restores the keyboard map, and avoids re-arming until active.
        current = hk_decode(restore);
        assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed && marked());
        onConsole = false;
        switchblade_hyperkey_on_console(false);
        drain();
        assert(!armed && !switchblade_hyperkey_consuming() && [current isEqual:hk_decode(restore)] && !marked());
        int writes_off = attempts;
        now += 10 * NSEC_PER_SEC;
        assert(pollStatus(1) == SWITCHBLADE_HYPERKEY_FAILED);
        drain();
        assert(attempts == writes_off && !armed);
        assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_FAILED && !armed && attempts == writes_off);
        onConsole = true;
        switchblade_hyperkey_on_console(true);
        (void)pollStatus(1);
        drain();
        assert(pollStatus(1) == SWITCHBLADE_HYPERKEY_READY);
        assert(finish(1, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE && armed);
        assert(finish(0, nil, nil) == 0 && [current isEqual:hk_decode(restore)] && !marked());
        // Latched Caps Lock (e.g. pressed during boot before remap) is cleared when arming Caps Lock
        // without Quick Press: Caps Lock, preserved when Quick Press is Caps Lock or on other keys,
        // and not polled on routine health checks.
        fakeCapsLockOn = true; capsLockGets = capsLockSets = 0;
        assert(finish(SWITCHBLADE_HYPERKEY_ON | SWITCHBLADE_HYPERKEY_QUICK_CAPS, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE);
        assert(fakeCapsLockOn && capsLockGets == 0 && capsLockSets == 0);
        assert(finish(SWITCHBLADE_HYPERKEY_ON | SWITCHBLADE_HYPERKEY_QUICK_ESCAPE, nil, nil) == SWITCHBLADE_HYPERKEY_ACTIVE);
        assert(!fakeCapsLockOn && capsLockGets == 1 && capsLockSets == 1);
        g_hk_next_check = 0; (void)pollStatus(SWITCHBLADE_HYPERKEY_ON | SWITCHBLADE_HYPERKEY_QUICK_ESCAPE); drain();
        assert(capsLockGets == 1 && capsLockSets == 1);
        assert(finish(0, nil, nil) == 0);
        NSString *rightOnly = @"{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":0x700000039,\"HIDKeyboardModifierMappingDst\":0x700000029},{\"HIDKeyboardModifierMappingSrc\":0x7000000E7,\"HIDKeyboardModifierMappingDst\":0x70000006D}]}";
        fakeCapsLockOn = true; capsLockGets = capsLockSets = 0;
        assert(finish(SWITCHBLADE_HYPERKEY_ON | (1uLL << 4), rightOnly, restore) == SWITCHBLADE_HYPERKEY_ACTIVE);
        assert(fakeCapsLockOn && capsLockGets == 0 && capsLockSets == 0);
        assert(finish(0, nil, nil) == 0);
        fakeCapsLockOn = true; capsLockGets = capsLockSets = 0;
        assert(finish(SWITCHBLADE_HYPERKEY_ON, apply, restore) == SWITCHBLADE_HYPERKEY_ACTIVE);
        assert(!fakeCapsLockOn && capsLockSets == 1);
        switchblade_hyperkey_toggle_caps_lock(); drain();
        assert(fakeCapsLockOn && capsLockSets == 2);
        assert(finish(0, nil, nil) == 0 && [current isEqual:hk_decode(restore)] && !marked());
        assert(!g_hk_watch_active && portsCreated == portsDestroyed && liveObjects == 0);
        assert([NSFileManager.defaultManager removeItemAtPath:dir error:nil]);
        puts("hyperkey: simulated HID, tap, child timeout, hotplug and crash recovery passed");
    }
}
