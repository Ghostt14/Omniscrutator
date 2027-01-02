// Standalone test for libs/switchblade_host/mac/audio_mac.m: verifies that all CoreAudio HAL calls
// stay off the main thread, reads return immediately while a probe is blocked (on either default
// output or default input), duplicate refreshes coalesce into at most one follow-up probe, snapshots
// publish with SWITCHBLADE_MENU_AUDIO_READY only on change, and setters refresh the cache when
// healthy and fail fast without piling up blocks when stalled.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Foundation -framework CoreAudio -framework AudioToolbox \
//     tests/audio_mac_test.m -o /tmp/sb_audio_mac_test && /tmp/sb_audio_mac_test
#import <Foundation/Foundation.h>
#import <CoreAudio/CoreAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#include <assert.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

static _Atomic uint64_t g_fake_now_ns = 10uLL * NSEC_PER_SEC;
static _Atomic int g_probe_count = 0;
static _Atomic int g_notify_count = 0;
static _Atomic int32_t g_last_notify_menu = 0;
static _Atomic bool g_block_def_out = false;
static _Atomic bool g_block_def_in = false;
static _Atomic bool g_block_devices = false;
static _Atomic bool g_has_def_in = true;
static _Atomic uint32_t g_def_out_id = 71u;
static _Atomic uint32_t g_def_in_id = 94u;
static _Atomic int g_vol_pct = 65;
static _Atomic bool g_per_dev_vol = false;
static _Atomic int g_vol_71 = 20;
static _Atomic int g_vol_88 = 90;
static _Atomic bool g_muted = false;
static _Atomic bool g_has_mute_ctrl = true;
static _Atomic bool g_mute_settable = true;
static _Atomic bool g_has_vol_ctrl = true;
static _Atomic int g_set_calls = 0;
static _Atomic bool g_88_can_be_default = true;
static _Atomic bool g_94_can_be_default = true;
static _Atomic uint32_t g_88_transport = kAudioDeviceTransportTypeBluetooth;

static dispatch_semaphore_t g_probe_entered = NULL;
static dispatch_semaphore_t g_probe_release = NULL;
static dispatch_semaphore_t g_notified = NULL;

static void maybe_block(_Atomic bool *flag) {
    if (atomic_exchange(flag, false)) {
        dispatch_semaphore_signal(g_probe_entered);
        long rc = dispatch_semaphore_wait(g_probe_release, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
        assert(rc == 0);
    }
}

static Boolean fake_has_property(AudioObjectID obj, const AudioObjectPropertyAddress *addr) {
    assert(!NSThread.isMainThread);
    if (obj == 71u || obj == 88u) {
        if (addr->mSelector == kAudioDevicePropertyDeviceUID) return true;
        if (addr->mSelector == kAudioHardwareServiceDeviceProperty_VirtualMainVolume) return atomic_load(&g_has_vol_ctrl);
        if (addr->mSelector == kAudioDevicePropertyMute) return atomic_load(&g_has_mute_ctrl);
        if (addr->mSelector == kAudioDevicePropertyDeviceCanBeDefaultDevice) return true;
        return false;
    }
    if (obj == 94u) {
        return addr->mSelector == kAudioDevicePropertyDeviceUID ||
            addr->mSelector == kAudioDevicePropertyDeviceCanBeDefaultDevice;
    }
    return false;
}

static OSStatus fake_is_settable(AudioObjectID obj, const AudioObjectPropertyAddress *addr, Boolean *out) {
    assert(!NSThread.isMainThread);
    if (addr->mSelector == kAudioDevicePropertyMute && !atomic_load(&g_mute_settable)) {
        *out = false;
        return noErr;
    }
    *out = fake_has_property(obj, addr);
    return noErr;
}

static OSStatus fake_get_size(
    AudioObjectID obj, const AudioObjectPropertyAddress *addr,
    UInt32 qsize, const void *qdata, UInt32 *out_size
) {
    (void)qsize; (void)qdata;
    assert(!NSThread.isMainThread);
    if (obj == kAudioObjectSystemObject && addr->mSelector == kAudioHardwarePropertyDevices) {
        *out_size = atomic_load(&g_has_def_in) ? (3u * sizeof(AudioObjectID)) : (2u * sizeof(AudioObjectID));
        return noErr;
    }
    if (addr->mSelector == kAudioDevicePropertyStreams) {
        if ((obj == 71u || obj == 88u) && addr->mScope == kAudioObjectPropertyScopeOutput) {
            *out_size = sizeof(AudioStreamID);
        } else if (obj == 94u && addr->mScope == kAudioObjectPropertyScopeInput && atomic_load(&g_has_def_in)) {
            *out_size = sizeof(AudioStreamID);
        } else {
            *out_size = 0;
        }
        return noErr;
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus fake_get_data(
    AudioObjectID obj, const AudioObjectPropertyAddress *addr,
    UInt32 qsize, const void *qdata, UInt32 *io_size, void *out_data
) {
    (void)qsize; (void)qdata;
    assert(!NSThread.isMainThread);
    if (obj == kAudioObjectSystemObject) {
        if (addr->mSelector == kAudioHardwarePropertyDefaultOutputDevice) {
            maybe_block(&g_block_def_out);
            *(AudioObjectID *)out_data = atomic_load(&g_def_out_id);
            *io_size = sizeof(AudioObjectID);
            return noErr;
        }
        if (addr->mSelector == kAudioHardwarePropertyDefaultInputDevice) {
            maybe_block(&g_block_def_in);
            if (!atomic_load(&g_has_def_in)) return kAudioHardwareUnknownPropertyError;
            *(AudioObjectID *)out_data = atomic_load(&g_def_in_id);
            *io_size = sizeof(AudioObjectID);
            return noErr;
        }
        if (addr->mSelector == kAudioHardwarePropertyDevices) {
            maybe_block(&g_block_devices);
            atomic_fetch_add(&g_probe_count, 1);
            AudioObjectID *ids = (AudioObjectID *)out_data;
            ids[0] = 71u;
            ids[1] = 88u;
            if (atomic_load(&g_has_def_in)) {
                ids[2] = 94u;
                *io_size = 3u * sizeof(AudioObjectID);
            } else {
                *io_size = 2u * sizeof(AudioObjectID);
            }
            return noErr;
        }
    }
    if (addr->mSelector == kAudioDevicePropertyDeviceUID) {
        CFStringRef s = (obj == 71u) ? CFSTR("uid-speakers") : (obj == 88u) ? CFSTR("uid-headphones") : CFSTR("uid-mic");
        *(CFStringRef *)out_data = CFRetain(s);
        *io_size = sizeof(CFStringRef);
        return noErr;
    }
    if (addr->mSelector == kAudioObjectPropertyName) {
        CFStringRef s = (obj == 71u) ? CFSTR("Desk Speakers") : (obj == 88u) ? CFSTR("Headphones") : CFSTR("Desk Mic");
        *(CFStringRef *)out_data = CFRetain(s);
        *io_size = sizeof(CFStringRef);
        return noErr;
    }
    if (addr->mSelector == kAudioDevicePropertyTransportType) {
        *(UInt32 *)out_data = (obj == 88u) ? atomic_load(&g_88_transport) : kAudioDeviceTransportTypeUSB;
        *io_size = sizeof(UInt32);
        return noErr;
    }
    if (addr->mSelector == kAudioDevicePropertyDeviceCanBeDefaultDevice) {
        bool can = true;
        if (obj == 88u && addr->mScope == kAudioObjectPropertyScopeOutput) can = atomic_load(&g_88_can_be_default);
        if (obj == 94u && addr->mScope == kAudioObjectPropertyScopeInput) can = atomic_load(&g_94_can_be_default);
        *(UInt32 *)out_data = can ? 1u : 0u;
        *io_size = sizeof(UInt32);
        return noErr;
    }
    if (addr->mSelector == kAudioHardwareServiceDeviceProperty_VirtualMainVolume) {
        int pct = atomic_load(&g_per_dev_vol)
            ? atomic_load(obj == 88u ? &g_vol_88 : &g_vol_71)
            : atomic_load(&g_vol_pct);
        *(Float32 *)out_data = (Float32)pct / 100.0f;
        *io_size = sizeof(Float32);
        return noErr;
    }
    if (addr->mSelector == kAudioDevicePropertyMute) {
        *(UInt32 *)out_data = atomic_load(&g_muted) ? 1u : 0u;
        *io_size = sizeof(UInt32);
        return noErr;
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus fake_set_data(
    AudioObjectID obj, const AudioObjectPropertyAddress *addr,
    UInt32 qsize, const void *qdata, UInt32 in_size, const void *in_data
) {
    (void)qsize; (void)qdata; (void)in_size;
    assert(!NSThread.isMainThread);
    atomic_fetch_add(&g_set_calls, 1);
    if (obj == kAudioObjectSystemObject && addr->mSelector == kAudioHardwarePropertyDefaultOutputDevice) {
        atomic_store(&g_def_out_id, *(const AudioObjectID *)in_data);
        return noErr;
    }
    if (obj == kAudioObjectSystemObject && addr->mSelector == kAudioHardwarePropertyDefaultInputDevice) {
        atomic_store(&g_def_in_id, *(const AudioObjectID *)in_data);
        return noErr;
    }
    if (addr->mSelector == kAudioHardwareServiceDeviceProperty_VirtualMainVolume) {
        Float32 v = *(const Float32 *)in_data;
        int pct = (int)lroundf(v * 100.0f);
        if (atomic_load(&g_per_dev_vol)) {
            atomic_store(obj == 88u ? &g_vol_88 : &g_vol_71, pct);
        } else {
            atomic_store(&g_vol_pct, pct);
        }
        return noErr;
    }
    if (addr->mSelector == kAudioDevicePropertyMute) {
        atomic_store(&g_muted, *(const UInt32 *)in_data != 0u);
        return noErr;
    }
    return kAudioHardwareUnknownPropertyError;
}

static uint64_t real_now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

#define clock_gettime_nsec_np(kind) atomic_load(&g_fake_now_ns)
#define AudioObjectHasProperty fake_has_property
#define AudioObjectIsPropertySettable fake_is_settable
#define AudioObjectGetPropertyDataSize fake_get_size
#define AudioObjectGetPropertyData fake_get_data
#define AudioObjectSetPropertyData fake_set_data
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "audio_mac.m"
#pragma clang diagnostic pop

uint64_t switchblade_desktop_live_host(uint64_t host) {
    (void)host;
    return 42uLL;
}

void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) {
    assert(host == 42uLL);
    atomic_store(&g_last_notify_menu, menu_a);
    atomic_fetch_add(&g_notify_count, 1);
    dispatch_semaphore_signal(g_notified);
}

static void drain_audio_queue(void) {
    for (;;) {
        dispatch_sync(audio_queue(), ^{});
        os_unfair_lock_lock(&g_audio_lock);
        bool busy = g_audio_in_flight || g_audio_pending || g_audio_write_queued;
        os_unfair_lock_unlock(&g_audio_lock);
        if (!busy) return;
    }
}

static NSString *read_snapshot(void) {
    uint8_t buf[4096];
    uint64_t n = switchblade_mac_audio_read(buf, sizeof(buf));
    if (n == 0) return @"";
    return [[NSString alloc] initWithBytes:buf length:(NSUInteger)n encoding:NSUTF8StringEncoding];
}

static NSString *read_snapshot_passive(void) {
    uint8_t buf[4096];
    uint64_t n = switchblade_mac_audio_read_passive(buf, sizeof(buf));
    if (n == 0) return @"";
    return [[NSString alloc] initWithBytes:buf length:(NSUInteger)n encoding:NSUTF8StringEncoding];
}

static uint64_t cached_snapshot_ns(void) {
    os_unfair_lock_lock(&g_audio_lock);
    uint64_t ns = g_audio_cache_ns;
    os_unfair_lock_unlock(&g_audio_lock);
    return ns;
}

static void drain_notified(void) {
    while (dispatch_semaphore_wait(g_notified, DISPATCH_TIME_NOW) == 0) {}
}

static int parse_vol_pct(NSString *snap) {
    NSArray<NSString *> *lines = [snap componentsSeparatedByString:@"\n"];
    assert(lines.count > 0);
    NSArray<NSString *> *cols = [lines[0] componentsSeparatedByString:@"\t"];
    assert(cols.count >= 4 && [cols[0] isEqualToString:@"VOL"]);
    return cols[1].intValue;
}

int main(void) {
    @autoreleasepool {
        g_probe_entered = dispatch_semaphore_create(0);
        g_probe_release = dispatch_semaphore_create(0);
        g_notified = dispatch_semaphore_create(0);

        // 1. Cold startup read while default output (dOut) is blocked returns immediately and
        //    coalesces 10 duplicate reads into one follow-up probe (2 total, not 11).
        atomic_store(&g_block_def_out, true);
        uint64_t t0 = real_now_ns();
        NSString *s0 = read_snapshot();
        uint64_t dt0 = real_now_ns() - t0;
        assert(s0.length == 0);
        assert(dt0 < 50uLL * NSEC_PER_MSEC);
        assert(dispatch_semaphore_wait(g_probe_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);

        for (int i = 0; i < 10; i++) {
            assert(read_snapshot().length == 0);
        }

        // While the probe has been blocked past AUDIO_WRITE_WAIT_NS, setters fail fast in 0 ms
        // without queueing extra blocks onto audio_queue().
        atomic_fetch_add(&g_fake_now_ns, AUDIO_WRITE_WAIT_NS + NSEC_PER_MSEC);
        uint64_t tw0 = real_now_ns();
        assert(switchblade_mac_audio_set_volume(80) == 0);
        assert(switchblade_mac_audio_set_mute(1) == 0);
        assert(switchblade_mac_audio_set_default(88, 0) == 0);
        assert(real_now_ns() - tw0 < 50uLL * NSEC_PER_MSEC);
        assert(atomic_load(&g_set_calls) == 0);

        // Unblock dOut: snapshot publishes, AUDIO_READY fires once, and the single coalesced
        // follow-up probe completes without firing a duplicate notification.
        dispatch_semaphore_signal(g_probe_release);
        assert(dispatch_semaphore_wait(g_notified, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        drain_audio_queue();
        assert(atomic_load(&g_probe_count) == 2);
        assert(atomic_load(&g_notify_count) == 1);
        assert(atomic_load(&g_last_notify_menu) == SWITCHBLADE_MENU_AUDIO_READY);

        // 2. Reading inside the cooldown returns the cached snapshot without re-probing.
        NSString *s1 = read_snapshot();
        assert([s1 hasPrefix:@"VOL\t65\t0\t1\n"]);
        assert([s1 containsString:@"Desk Speakers"]);
        assert([s1 containsString:@"Desk Mic"]);
        drain_audio_queue();
        assert(atomic_load(&g_probe_count) == 2);

        // 3. Past cooldown, a blocked default input (dIn) probe still returns the prior cached
        //    snapshot immediately; once unblocked with no default mic and a new volume, it
        //    publishes the updated snapshot and notifies once.
        atomic_fetch_add(&g_fake_now_ns, AUDIO_REFRESH_COOLDOWN_NS + NSEC_PER_MSEC);
        atomic_store(&g_has_def_in, false);
        atomic_store(&g_vol_pct, 40);
        atomic_store(&g_block_def_in, true);
        uint64_t t1 = real_now_ns();
        NSString *stale = read_snapshot();
        assert(real_now_ns() - t1 < 50uLL * NSEC_PER_MSEC);
        assert([stale isEqualToString:s1]);
        assert(dispatch_semaphore_wait(g_probe_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);

        dispatch_semaphore_signal(g_probe_release);
        assert(dispatch_semaphore_wait(g_notified, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        drain_audio_queue();
        assert(atomic_load(&g_probe_count) == 3);
        assert(atomic_load(&g_notify_count) == 2);
        NSString *s2 = read_snapshot();
        assert([s2 hasPrefix:@"VOL\t40\t0\t1\n"]);
        assert(![s2 containsString:@"Desk Mic"]);

        // 4. Healthy setters run off the main thread and refresh the cache before returning.
        assert(switchblade_mac_audio_set_volume(75) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t75\t0\t1\n"]);
        assert(switchblade_mac_audio_set_mute(1) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t75\t1\t1\n"]);
        assert(switchblade_mac_audio_set_default(88, 0) == 1);
        assert([read_snapshot() containsString:@"DEV\t88\tout\t1\tbluetooth\tHeadphones"]);
        assert(switchblade_mac_audio_set_default(999, 0) == 0);
        assert(switchblade_mac_audio_set_default(0, 0) == 0);
        drain_audio_queue();

        // 5. A setter that hits a freshly stalled queue times out within the bound, and a second
        //    setter returns immediately without queueing behind it; recovery clears stall state.
        atomic_store(&g_block_def_out, true);
        int sets_before = atomic_load(&g_set_calls);
        uint64_t ts0 = real_now_ns();
        assert(switchblade_mac_audio_set_volume(20) == 0);
        uint64_t dts = real_now_ns() - ts0;
        assert(dts < 500uLL * NSEC_PER_MSEC);
        assert(dispatch_semaphore_wait(g_probe_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);

        uint64_t ts1 = real_now_ns();
        assert(switchblade_mac_audio_set_volume(30) == 0);
        assert(real_now_ns() - ts1 < 50uLL * NSEC_PER_MSEC);

        dispatch_semaphore_signal(g_probe_release);
        drain_audio_queue();
        assert(atomic_load(&g_set_calls) >= sets_before + 1);
        assert([read_snapshot() hasPrefix:@"VOL\t20\t0\t1\n"]);
        assert(switchblade_mac_audio_set_volume(55) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t55\t0\t1\n"]);
        drain_audio_queue();

        // 6. Outputs without a settable mute control report muted when driven to 0% so toggling
        //    mute again restores the saved level; devices with a real mute control keep their flag.
        assert(switchblade_mac_audio_set_volume(0) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t0\t0\t1\n"]);

        atomic_store(&g_has_mute_ctrl, false);
        assert(switchblade_mac_audio_set_volume(65) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t65\t0\t1\n"]);
        assert(switchblade_mac_audio_set_mute(1) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t0\t1\t1\n"]);
        assert(switchblade_mac_audio_set_mute(0) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t65\t0\t1\n"]);
        assert(switchblade_mac_audio_set_mute(1) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t0\t1\t1\n"]);
        assert(switchblade_mac_audio_set_volume(30) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t30\t0\t1\n"]);

        // Read-only mute property (0) also falls back to volume-based mute and reports muted at 0%.
        atomic_store(&g_has_mute_ctrl, true);
        atomic_store(&g_mute_settable, false);
        atomic_store(&g_muted, false);
        assert(switchblade_mac_audio_set_volume(60) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t60\t0\t1\n"]);
        assert(switchblade_mac_audio_set_mute(1) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t0\t1\t1\n"]);
        assert(switchblade_mac_audio_set_mute(0) == 1);
        assert([read_snapshot() hasPrefix:@"VOL\t60\t0\t1\n"]);

        // Output with neither volume nor mute control is not falsely reported as muted.
        atomic_store(&g_has_mute_ctrl, false);
        atomic_store(&g_has_vol_ctrl, false);
        atomic_fetch_add(&g_fake_now_ns, AUDIO_REFRESH_COOLDOWN_NS + NSEC_PER_MSEC);
        (void)read_snapshot();
        drain_audio_queue();
        assert([read_snapshot() hasPrefix:@"VOL\t0\t0\t0\n"]);

        // 7. Past cooldown on a healthy queue, a single read observes external volume, mute and
        //    default-device changes immediately without returning the stale cached snapshot.
        atomic_store(&g_has_vol_ctrl, true);
        atomic_store(&g_has_mute_ctrl, true);
        atomic_store(&g_mute_settable, true);
        atomic_store(&g_def_out_id, 71u);
        atomic_store(&g_vol_pct, 65);
        atomic_store(&g_muted, false);
        atomic_fetch_add(&g_fake_now_ns, AUDIO_REFRESH_COOLDOWN_NS + NSEC_PER_MSEC);
        assert([read_snapshot() hasPrefix:@"VOL\t65\t0\t1\n"]);
        drain_audio_queue();

        atomic_fetch_add(&g_fake_now_ns, 3600uLL * NSEC_PER_SEC);
        atomic_store(&g_vol_pct, 10);
        atomic_store(&g_muted, true);
        atomic_store(&g_def_out_id, 88u);
        NSString *fresh = read_snapshot();
        assert([fresh hasPrefix:@"VOL\t10\t1\t1\n"]);
        assert([fresh containsString:@"DEV\t88\tout\t1\tbluetooth\tHeadphones"]);
        drain_audio_queue();

        // 8. Devices reporting DeviceCanBeDefaultDevice == 0 are omitted and refused by set_default;
        //    virtual devices reporting 1 remain listed.
        atomic_store(&g_has_def_in, true);
        atomic_store(&g_def_out_id, 71u);
        atomic_store(&g_88_transport, kAudioDeviceTransportTypeVirtual);
        atomic_store(&g_88_can_be_default, false);
        atomic_store(&g_94_can_be_default, false);
        atomic_fetch_add(&g_fake_now_ns, AUDIO_REFRESH_COOLDOWN_NS + NSEC_PER_MSEC);
        NSString *filtered = read_snapshot();
        assert([filtered containsString:@"DEV\t71\tout\t1\tusb\tDesk Speakers"]);
        assert(![filtered containsString:@"DEV\t88\t"]);
        assert(![filtered containsString:@"DEV\t94\t"]);
        assert(switchblade_mac_audio_set_default(88, 0) == 0);
        assert(switchblade_mac_audio_set_default(94, 1) == 0);

        atomic_store(&g_88_can_be_default, true);
        atomic_fetch_add(&g_fake_now_ns, AUDIO_REFRESH_COOLDOWN_NS + NSEC_PER_MSEC);
        NSString *with_virt = read_snapshot();
        assert([with_virt containsString:@"DEV\t88\tout\t0\tvirtual\tHeadphones"]);
        assert(switchblade_mac_audio_set_default(88, 0) == 1);
        drain_audio_queue();

        // 9. Passive read skips the 20 ms wait when the input probe is blocked, preserves the
        //    cached snapshot's actual age, coalesces repeated passive refreshes into one follow-up
        //    probe, and publishes a single AUDIO_READY notification after release.
        atomic_store(&g_has_def_in, true);
        atomic_store(&g_94_can_be_default, true);
        atomic_store(&g_88_transport, kAudioDeviceTransportTypeBluetooth);
        atomic_store(&g_def_out_id, 71u);
        atomic_store(&g_vol_pct, 65);
        atomic_store(&g_muted, false);
        atomic_fetch_add(&g_fake_now_ns, AUDIO_REFRESH_COOLDOWN_NS + NSEC_PER_MSEC);
        NSString *base9 = read_snapshot();
        assert([base9 hasPrefix:@"VOL\t65\t0\t1\n"]);
        drain_audio_queue();
        drain_notified();

        uint64_t age_before = cached_snapshot_ns();
        int probes_before = atomic_load(&g_probe_count);
        int notifies_before = atomic_load(&g_notify_count);
        atomic_fetch_add(&g_fake_now_ns, 3600uLL * NSEC_PER_SEC);
        uint64_t expected_publish_ns = atomic_load(&g_fake_now_ns);
        atomic_store(&g_vol_pct, 35);
        atomic_store(&g_block_def_in, true);

        uint64_t tp0 = real_now_ns();
        NSString *p0 = read_snapshot_passive();
        uint64_t dt_passive = real_now_ns() - tp0;
        assert(dt_passive < 10uLL * NSEC_PER_MSEC);
        assert([p0 isEqualToString:base9]);
        assert(cached_snapshot_ns() == age_before);
        assert(dispatch_semaphore_wait(g_probe_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);

        for (int i = 0; i < 5; i++) {
            uint64_t tpi = real_now_ns();
            assert([read_snapshot_passive() isEqualToString:base9]);
            assert(real_now_ns() - tpi < 10uLL * NSEC_PER_MSEC);
            assert(cached_snapshot_ns() == age_before);
        }

        dispatch_semaphore_signal(g_probe_release);
        assert(dispatch_semaphore_wait(g_notified, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        drain_audio_queue();
        assert(atomic_load(&g_probe_count) == probes_before + 2);
        assert(atomic_load(&g_notify_count) == notifies_before + 1);
        assert(atomic_load(&g_last_notify_menu) == SWITCHBLADE_MENU_AUDIO_READY);
        assert(cached_snapshot_ns() == expected_publish_ns);
        assert([read_snapshot_passive() hasPrefix:@"VOL\t35\t0\t1\n"]);

        // Cold passive read returns empty (unloaded) without waiting and keeps cache age at 0
        // until the background probe publishes.
        drain_notified();
        notifies_before = atomic_load(&g_notify_count);
        os_unfair_lock_lock(&g_audio_lock);
        g_audio_cache = nil;
        g_audio_cache_ns = 0uLL;
        g_audio_dirty = true;
        os_unfair_lock_unlock(&g_audio_lock);
        atomic_store(&g_block_def_in, true);
        uint64_t tc0 = real_now_ns();
        assert(read_snapshot_passive().length == 0);
        assert(real_now_ns() - tc0 < 10uLL * NSEC_PER_MSEC);
        assert(cached_snapshot_ns() == 0uLL);
        assert(dispatch_semaphore_wait(g_probe_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        dispatch_semaphore_signal(g_probe_release);
        assert(dispatch_semaphore_wait(g_notified, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        drain_audio_queue();
        assert(atomic_load(&g_notify_count) == notifies_before + 1);
        assert([read_snapshot_passive() hasPrefix:@"VOL\t35\t0\t1\n"]);

        // 10. Explicit audio read (Volume Up, #1222) joins an in-flight passive probe with a
        //     bounded wait so an external volume change is observed before stepping volume.
        atomic_fetch_add(&g_fake_now_ns, 3600uLL * NSEC_PER_SEC);
        atomic_store(&g_block_def_in, true);
        assert([read_snapshot_passive() hasPrefix:@"VOL\t35\t0\t1\n"]);
        assert(dispatch_semaphore_wait(g_probe_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        atomic_store(&g_vol_pct, 10);
        dispatch_after(
            dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_MSEC),
            dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
            ^{ dispatch_semaphore_signal(g_probe_release); }
        );
        NSString *joined = read_snapshot();
        assert([joined hasPrefix:@"VOL\t10\t0\t1\n"]);
        int next_vol = parse_vol_pct(joined) + 10;
        assert(switchblade_mac_audio_set_volume((uint64_t)next_vol) == 1);
        assert(atomic_load(&g_vol_pct) == 20);
        assert([read_snapshot() hasPrefix:@"VOL\t20\t0\t1\n"]);
        drain_audio_queue();

        // 10b. External volume change arriving after the passive probe already sampled volume
        //      (while listing devices) is still picked up by joining the coalesced follow-up.
        atomic_fetch_add(&g_fake_now_ns, 3600uLL * NSEC_PER_SEC);
        atomic_store(&g_block_devices, true);
        assert([read_snapshot_passive() hasPrefix:@"VOL\t20\t0\t1\n"]);
        assert(dispatch_semaphore_wait(g_probe_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        atomic_store(&g_vol_pct, 10);
        dispatch_after(
            dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_MSEC),
            dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
            ^{ dispatch_semaphore_signal(g_probe_release); }
        );
        NSString *joined_after_sample = read_snapshot();
        assert([joined_after_sample hasPrefix:@"VOL\t10\t0\t1\n"]);
        assert(switchblade_mac_audio_set_volume((uint64_t)(parse_vol_pct(joined_after_sample) + 10)) == 1);
        assert(atomic_load(&g_vol_pct) == 20);
        drain_audio_queue();

        // 10c. Joining a stalled passive probe stays bounded, and a second explicit read while the
        //      same probe stays blocked does not stack another 20 ms wait.
        atomic_fetch_add(&g_fake_now_ns, 3600uLL * NSEC_PER_SEC);
        atomic_store(&g_block_def_in, true);
        assert([read_snapshot_passive() hasPrefix:@"VOL\t20\t0\t1\n"]);
        assert(dispatch_semaphore_wait(g_probe_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        uint64_t tb0 = real_now_ns();
        assert([read_snapshot() hasPrefix:@"VOL\t20\t0\t1\n"]);
        uint64_t dt_blocking = real_now_ns() - tb0;
        assert(dt_blocking >= AUDIO_READ_WAIT_NS && dt_blocking < 100uLL * NSEC_PER_MSEC);
        uint64_t tb1 = real_now_ns();
        assert([read_snapshot() hasPrefix:@"VOL\t20\t0\t1\n"]);
        assert(real_now_ns() - tb1 < 10uLL * NSEC_PER_MSEC);
        dispatch_semaphore_signal(g_probe_release);
        drain_audio_queue();

        // 11. Outputs without a mute control remember pre-mute volume per AudioDeviceID (#1814),
        //     and a device with no saved level starting at 0% still becomes audible on unmute.
        dispatch_sync(audio_queue(), ^{
            memset(g_audio_pre_mute, 0, sizeof(g_audio_pre_mute));
            g_audio_pre_mute_next = 0u;
        });
        atomic_store(&g_has_vol_ctrl, true);
        atomic_store(&g_has_mute_ctrl, false);
        atomic_store(&g_per_dev_vol, true);
        atomic_store(&g_vol_71, 0);
        atomic_store(&g_def_out_id, 71u);
        assert(switchblade_mac_audio_set_mute(0) == 1);
        assert(atomic_load(&g_vol_71) == 50);

        atomic_store(&g_vol_71, 20);
        atomic_store(&g_vol_88, 90);
        atomic_store(&g_def_out_id, 71u);
        assert(switchblade_mac_audio_set_mute(1) == 1);
        assert(atomic_load(&g_vol_71) == 0);
        atomic_store(&g_def_out_id, 88u);
        assert(switchblade_mac_audio_set_mute(1) == 1);
        assert(atomic_load(&g_vol_88) == 0);
        atomic_store(&g_def_out_id, 71u);
        assert(switchblade_mac_audio_set_mute(0) == 1);
        assert(atomic_load(&g_vol_71) == 20);
        atomic_store(&g_def_out_id, 88u);
        assert(switchblade_mac_audio_set_mute(0) == 1);
        assert(atomic_load(&g_vol_88) == 90);
        atomic_store(&g_per_dev_vol, false);
        drain_audio_queue();

        printf("audio_mac_test: OK (blocked-input passive=%.3f ms, blocking=%.3f ms)\n",
            (double)dt_passive / 1e6, (double)dt_blocking / 1e6);
    }
    return 0;
}
