// CoreAudio output and input switching, system volume and mute for Switchblade (libs/switchblade_host/mac/audio_mac.m):
// - all CoreAudio HAL calls run on a dedicated serial background queue so a stalled coreaudiod never hangs the main thread
// - explicit reads wait briefly for a fresh or in-flight probe when stale and healthy; passive reads return the cache immediately; both coalesce refreshes and post SWITCHBLADE_MENU_AUDIO_READY on change
// - setters run on the same serial queue with a bounded wait (skipped when stalled) and refresh the cache right after writing
// Blood never calls the setters in demo, headless or test runs.
#import <Foundation/Foundation.h>
#import <CoreAudio/CoreAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#include <CommonCrypto/CommonDigest.h>
#include <dispatch/dispatch.h>
#include <os/lock.h>
#include <time.h>
#include "switchblade_abi.h"
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

#define AUDIO_MAX_DEVICES 64u
#define AUDIO_NAME_MAX_BYTES 159u
#define AUDIO_UID_HASH_BYTES 16u
#define AUDIO_UID_HASH_HEX 32u
// Minimum gap between read-triggered refreshes so draining a freshly posted
// SWITCHBLADE_MENU_AUDIO_READY snapshot does not immediately re-probe CoreAudio.
#define AUDIO_REFRESH_COOLDOWN_NS (50uLL * NSEC_PER_MSEC)
// Short bounded wait when a stale read starts a fresh probe on a healthy queue so shortcuts
// see external volume, mute and device changes without hanging on a stalled coreaudiod.
#define AUDIO_READ_WAIT_NS (20uLL * NSEC_PER_MSEC)
// Upper bound a setter waits for the serial audio queue when CoreAudio is responsive;
// setters return 0 immediately once an operation is stalled.
#define AUDIO_WRITE_WAIT_NS (100uLL * NSEC_PER_MSEC)

static AudioObjectPropertyAddress audio_addr(AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, AudioObjectPropertyElement el) {
    AudioObjectPropertyAddress a = { sel, scope, el };
    return a;
}

static AudioObjectID audio_default_device(bool input) {
    AudioObjectPropertyAddress a = audio_addr(
        input ? kAudioHardwarePropertyDefaultInputDevice : kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain);
    AudioObjectID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, &dev) != noErr) return kAudioObjectUnknown;
    return dev;
}

static bool audio_has_streams(AudioObjectID dev, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = audio_addr(kAudioDevicePropertyStreams, scope, kAudioObjectPropertyElementMain);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, NULL, &size) != noErr) return false;
    return size >= sizeof(AudioStreamID);
}

static bool audio_can_be_default(AudioObjectID dev, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = audio_addr(kAudioDevicePropertyDeviceCanBeDefaultDevice, scope, kAudioObjectPropertyElementMain);
    if (!AudioObjectHasProperty(dev, &a)) return true;
    UInt32 can = 1u;
    UInt32 size = sizeof(can);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &can) != noErr) return true;
    return can != 0u;
}

static NSString *audio_device_name(AudioObjectID dev) {
    AudioObjectPropertyAddress a = audio_addr(kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain);
    CFStringRef name = NULL;
    UInt32 size = sizeof(name);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &name) != noErr || !name) return @"";
    return (__bridge_transfer NSString *)name;
}

// Hash a CoreAudio device UID into a 32-char lowercase hex SHA-256 prefix with domain separation so
// raw UIDs, MAC addresses and serial numbers never leave this translation unit.
static bool audio_hash_uid(NSString *uid, char out_hex[AUDIO_UID_HASH_HEX + 1u]) {
    if (!uid || uid.length == 0 || !out_hex) return false;
    NSData *d = g2_utf8_data_lossy(uid);
    if (!d || d.length == 0 || d.length > (NSUInteger)UINT32_MAX) return false;
    static const char k_domain[] = "switchblade:audio-uid:v1:";
    static const char k_hex[] = "0123456789abcdef";
    CC_SHA256_CTX ctx;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, k_domain, (CC_LONG)(sizeof(k_domain) - 1u));
    CC_SHA256_Update(&ctx, d.bytes, (CC_LONG)d.length);
    CC_SHA256_Final(digest, &ctx);
    for (size_t i = 0; i < AUDIO_UID_HASH_BYTES; i++) {
        out_hex[i * 2u] = k_hex[digest[i] >> 4u];
        out_hex[i * 2u + 1u] = k_hex[digest[i] & 0x0Fu];
    }
    out_hex[AUDIO_UID_HASH_HEX] = '\0';
    return true;
}

static bool audio_device_uid_hash(AudioObjectID dev, char out_hex[AUDIO_UID_HASH_HEX + 1u]) {
    AudioObjectPropertyAddress a = audio_addr(kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain);
    if (!AudioObjectHasProperty(dev, &a)) return false;
    CFStringRef uid = NULL;
    UInt32 size = sizeof(uid);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &uid) != noErr || !uid) return false;
    NSString *ns = (__bridge_transfer NSString *)uid;
    return audio_hash_uid(ns, out_hex);
}

typedef struct {
    AudioObjectID id;
    bool has_hash;
    char uid_hash[AUDIO_UID_HASH_HEX + 1u];
} AudioSeenDev;

typedef struct {
    AudioObjectID id;
    Float32 vol;
} AudioPreMute;

// Accessed exclusively on audio_queue().
static AudioSeenDev g_audio_seen[AUDIO_MAX_DEVICES];
static UInt32 g_audio_seen_count = 0u;
static AudioPreMute g_audio_pre_mute[AUDIO_MAX_DEVICES];
static UInt32 g_audio_pre_mute_next = 0u;

static void audio_save_pre_mute(AudioObjectID dev, Float32 vol) {
    if (dev == kAudioObjectUnknown || vol <= 0.01f) return;
    for (UInt32 i = 0; i < AUDIO_MAX_DEVICES; i++) {
        if (g_audio_pre_mute[i].id == dev) {
            g_audio_pre_mute[i].vol = vol;
            return;
        }
    }
    for (UInt32 i = 0; i < AUDIO_MAX_DEVICES; i++) {
        if (g_audio_pre_mute[i].id == kAudioObjectUnknown) {
            g_audio_pre_mute[i] = (AudioPreMute){ .id = dev, .vol = vol };
            return;
        }
    }
    UInt32 slot = g_audio_pre_mute_next % AUDIO_MAX_DEVICES;
    g_audio_pre_mute[slot] = (AudioPreMute){ .id = dev, .vol = vol };
    g_audio_pre_mute_next = (slot + 1u) % AUDIO_MAX_DEVICES;
}

static Float32 audio_load_pre_mute(AudioObjectID dev) {
    for (UInt32 i = 0; i < AUDIO_MAX_DEVICES; i++) {
        if (g_audio_pre_mute[i].id == dev && g_audio_pre_mute[i].vol > 0.01f) {
            return g_audio_pre_mute[i].vol;
        }
    }
    return 0.5f;
}

// Protects the cached snapshot and scheduling flags only; never held across CoreAudio IPC,
// dispatch_async, or host notifications.
static os_unfair_lock g_audio_lock = OS_UNFAIR_LOCK_INIT;
static NSData *g_audio_cache = nil;
static uint64_t g_audio_cache_ns = 0uLL;
static uint64_t g_audio_op_started_ns = 0uLL;
static bool g_audio_in_flight = false;
static bool g_audio_pending = false;
static bool g_audio_dirty = true;
static bool g_audio_write_queued = false;
static bool g_audio_stalled = false;
static bool g_audio_read_slow = false;
// On-demand completion groups for blocking readers joining an in-flight or queued follow-up probe.
// Each non-nil group has been entered exactly once and is left once by audio_run_refresh().
static dispatch_group_t g_audio_cur_group = nil;
static dispatch_group_t g_audio_next_group = nil;

static dispatch_queue_t audio_queue(void) {
    static dispatch_queue_t q = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = g2_serial_queue("anomaly.switchblade.audio", QOS_CLASS_USER_INITIATED);
    });
    return q;
}

// Reject recycled AudioObjectIDs (e.g. after coreaudiod restarts inside the cache TTL) so Blood
// reloads and re-resolves by UID hash instead of switching a different device.
static bool audio_seen_uid_matches(AudioObjectID dev) {
    for (UInt32 i = 0; i < g_audio_seen_count; i++) {
        if (g_audio_seen[i].id == dev) {
            @autoreleasepool {
                char cur[AUDIO_UID_HASH_HEX + 1u];
                bool has_hash = audio_device_uid_hash(dev, cur);
                return has_hash == g_audio_seen[i].has_hash &&
                    (!has_hash || memcmp(cur, g_audio_seen[i].uid_hash, AUDIO_UID_HASH_HEX) == 0);
            }
        }
    }
    return false;
}

static const char *audio_transport_word(AudioObjectID dev) {
    AudioObjectPropertyAddress a = audio_addr(kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain);
    UInt32 t = 0;
    UInt32 size = sizeof(t);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &t) != noErr) return "other";
    switch (t) {
        case kAudioDeviceTransportTypeBuiltIn: return "builtin";
        case kAudioDeviceTransportTypeBluetooth:
        case kAudioDeviceTransportTypeBluetoothLE: return "bluetooth";
        case kAudioDeviceTransportTypeUSB: return "usb";
        case kAudioDeviceTransportTypeAirPlay: return "airplay";
        case kAudioDeviceTransportTypeVirtual:
        case kAudioDeviceTransportTypeAggregate:
        case kAudioDeviceTransportTypeAutoAggregate: return "virtual";
        default: return "other";
    }
}

static bool audio_get_f32(AudioObjectID dev, AudioObjectPropertyAddress a, Float32 *out) {
    if (!AudioObjectHasProperty(dev, &a)) return false;
    Float32 v = 0.0f;
    UInt32 size = sizeof(v);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &v) != noErr) return false;
    *out = v;
    return true;
}

static bool audio_settable(AudioObjectID dev, AudioObjectPropertyAddress a) {
    if (!AudioObjectHasProperty(dev, &a)) return false;
    Boolean settable = false;
    return AudioObjectIsPropertySettable(dev, &a, &settable) == noErr && settable;
}

// The output volume of dev from 0 to 1: the virtual main volume, else the main element, else the mean
// of channels 1 and 2.
static bool audio_get_volume(AudioObjectID dev, Float32 *out) {
    if (audio_get_f32(dev, audio_addr(kAudioHardwareServiceDeviceProperty_VirtualMainVolume, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain), out)) return true;
    if (audio_get_f32(dev, audio_addr(kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain), out)) return true;
    Float32 l = 0.0f, r = 0.0f;
    bool hl = audio_get_f32(dev, audio_addr(kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 1), &l);
    bool hr = audio_get_f32(dev, audio_addr(kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 2), &r);
    if (hl && hr) { *out = (l + r) * 0.5f; return true; }
    if (hl) { *out = l; return true; }
    if (hr) { *out = r; return true; }
    return false;
}

static bool audio_get_mute(AudioObjectID dev, bool has_vol, Float32 vol) {
    AudioObjectPropertyAddress a = audio_addr(kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain);
    if (AudioObjectHasProperty(dev, &a)) {
        UInt32 m = 0;
        UInt32 size = sizeof(m);
        if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &m) == noErr && m != 0) return true;
        if (audio_settable(dev, a)) return false;
    }
    // Outputs without a settable mute control are muted by driving volume to 0.
    return has_vol && vol <= 0.0001f;
}

static bool audio_set_f32(AudioObjectID dev, AudioObjectPropertyAddress a, Float32 v) {
    if (!audio_settable(dev, a)) return false;
    return AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof(v), &v) == noErr;
}

static bool audio_set_volume_scalar(AudioObjectID dev, Float32 v) {
    if (audio_set_f32(dev, audio_addr(kAudioHardwareServiceDeviceProperty_VirtualMainVolume, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain), v)) return true;
    if (audio_set_f32(dev, audio_addr(kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain), v)) return true;
    bool l = audio_set_f32(dev, audio_addr(kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 1), v);
    bool r = audio_set_f32(dev, audio_addr(kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 2), v);
    return l || r;
}

static bool audio_set_mute_flag(AudioObjectID dev, bool muted) {
    AudioObjectPropertyAddress a = audio_addr(kAudioDevicePropertyMute, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain);
    if (!audio_settable(dev, a)) return false;
    UInt32 m = muted ? 1u : 0u;
    return AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof(m), &m) == noErr;
}

static void audio_append_dev_with_uid(NSMutableString *out, AudioObjectID dev, bool input, AudioObjectID def, const char *transport, NSString *name, const char *uid_hash) {
    // NSString's %s interprets bytes in the system encoding, not necessarily UTF-8.
    NSString *clean = g2_tsv_field_ns(name, AUDIO_NAME_MAX_BYTES);
    if (clean.length == 0) return;
    if (uid_hash && uid_hash[0] != '\0') {
        [out appendFormat:@"DEV\t%u\t%s\t%d\t%s\t%@\t%s\n", (unsigned)dev, input ? "in" : "out", dev == def ? 1 : 0, transport, clean, uid_hash];
    } else {
        [out appendFormat:@"DEV\t%u\t%s\t%d\t%s\t%@\n", (unsigned)dev, input ? "in" : "out", dev == def ? 1 : 0, transport, clean];
    }
}

static void audio_append_dev(NSMutableString *out, AudioObjectID dev, bool input, AudioObjectID def, const char *transport, NSString *name) {
    audio_append_dev_with_uid(out, dev, input, def, transport, name, NULL);
}

// Runs exclusively on audio_queue().
static NSData *audio_probe_snapshot(void) {
    @autoreleasepool {
        AudioObjectID def_out = audio_default_device(false);
        AudioObjectID def_in = audio_default_device(true);
        Float32 vol = 0.0f;
        bool has_vol = def_out != kAudioObjectUnknown && audio_get_volume(def_out, &vol);
        bool muted = def_out != kAudioObjectUnknown && audio_get_mute(def_out, has_vol, vol);
        long pct = has_vol ? lroundf(vol * 100.0f) : 0;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        NSMutableString *out = [NSMutableString stringWithFormat:@"VOL\t%ld\t%d\t%d\n", pct, muted ? 1 : 0, has_vol ? 1 : 0];

        g_audio_seen_count = 0u;
        AudioObjectPropertyAddress a = audio_addr(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain);
        UInt32 size = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &size) == noErr && size >= sizeof(AudioObjectID)) {
            UInt32 n = size / (UInt32)sizeof(AudioObjectID);
            if (n > AUDIO_MAX_DEVICES) n = AUDIO_MAX_DEVICES;
            AudioObjectID ids[AUDIO_MAX_DEVICES];
            size = n * (UInt32)sizeof(AudioObjectID);
            if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, ids) == noErr) {
                n = size / (UInt32)sizeof(AudioObjectID);
                if (n > AUDIO_MAX_DEVICES) n = AUDIO_MAX_DEVICES;
                char hashes[AUDIO_MAX_DEVICES][AUDIO_UID_HASH_HEX + 1u];
                bool has_hash[AUDIO_MAX_DEVICES];
                for (UInt32 i = 0; i < n; i++) {
                    has_hash[i] = audio_device_uid_hash(ids[i], hashes[i]);
                    AudioSeenDev *seen = &g_audio_seen[g_audio_seen_count++];
                    seen->id = ids[i];
                    seen->has_hash = has_hash[i];
                    if (seen->has_hash) memcpy(seen->uid_hash, hashes[i], sizeof(seen->uid_hash));
                }
                for (UInt32 pass = 0; pass < 2; pass++) {
                    bool input = pass == 1;
                    for (UInt32 i = 0; i < n; i++) {
                        AudioObjectID dev = ids[i];
                        AudioObjectPropertyScope scope = input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
                        if (!audio_has_streams(dev, scope) || !audio_can_be_default(dev, scope)) continue;
                        if (has_hash[i]) {
                            audio_append_dev_with_uid(out, dev, input, input ? def_in : def_out, audio_transport_word(dev), audio_device_name(dev), hashes[i]);
                        } else {
                            audio_append_dev(out, dev, input, input ? def_in : def_out, audio_transport_word(dev), audio_device_name(dev));
                        }
                    }
                }
            }
        }
        NSData *d = g2_utf8_data_lossy(out);
        if (!d || d.length == 0) return nil;
        return [d copy];
    }
}

static void audio_notify_ready(void) {
    uint64_t live = switchblade_desktop_live_host(0uLL);
    if (live != 0uLL) switchblade_desktop_notify_host(live, SWITCHBLADE_MENU_AUDIO_READY);
}

static bool audio_publish_snapshot(NSData *snap, bool from_refresh, bool *out_rerun, dispatch_group_t *out_done) {
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    bool changed = false;
    bool rerun = false;
    dispatch_group_t done = nil;
    os_unfair_lock_lock(&g_audio_lock);
    if (snap && snap.length > 0) {
        changed = !g_audio_cache || ![g_audio_cache isEqualToData:snap];
        g_audio_cache = snap;
        g_audio_cache_ns = now_ns;
    }
    g_audio_op_started_ns = 0uLL;
    g_audio_stalled = false;
    g_audio_read_slow = false;
    if (from_refresh) {
        done = g_audio_cur_group;
        if (g_audio_pending) {
            g_audio_pending = false;
            g_audio_cur_group = g_audio_next_group;
            g_audio_next_group = nil;
            rerun = true;
        } else {
            g_audio_cur_group = nil;
            g_audio_in_flight = false;
        }
    }
    os_unfair_lock_unlock(&g_audio_lock);
    if (out_rerun) *out_rerun = rerun;
    if (out_done) *out_done = done;
    return changed;
}

static void audio_run_refresh(void) {
    uint64_t start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    os_unfair_lock_lock(&g_audio_lock);
    g_audio_dirty = false;
    g_audio_op_started_ns = start_ns;
    os_unfair_lock_unlock(&g_audio_lock);

    NSData *snap = audio_probe_snapshot();
    bool rerun = false;
    dispatch_group_t done = nil;
    bool changed = audio_publish_snapshot(snap, true, &rerun, &done);
    if (done) dispatch_group_leave(done);
    if (rerun) {
        dispatch_async(audio_queue(), ^{
            audio_run_refresh();
        });
    }
    if (changed) audio_notify_ready();
}

static bool audio_cache_stale_locked(uint64_t now_ns) {
    return g_audio_dirty || !g_audio_cache ||
        (now_ns >= g_audio_cache_ns && (now_ns - g_audio_cache_ns) >= AUDIO_REFRESH_COOLDOWN_NS);
}

static bool audio_schedule_refresh_locked(void) {
    if (g_audio_in_flight) {
        g_audio_pending = true;
        return false;
    }
    g_audio_in_flight = true;
    g_audio_pending = false;
    g_audio_read_slow = false;
    return true;
}

static dispatch_group_t audio_wait_group_locked(void) {
    // Join the queued follow-up once the running probe has started so explicit callers observe
    // external changes made after the running probe already sampled CoreAudio.
    if (g_audio_pending && g_audio_op_started_ns != 0uLL) {
        if (!g_audio_next_group) {
            g_audio_next_group = dispatch_group_create();
            dispatch_group_enter(g_audio_next_group);
        }
        return g_audio_next_group;
    }
    if (!g_audio_cur_group) {
        g_audio_cur_group = dispatch_group_create();
        dispatch_group_enter(g_audio_cur_group);
    }
    return g_audio_cur_group;
}

static uint64_t audio_run_write(uint64_t (^op)(void)) {
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    os_unfair_lock_lock(&g_audio_lock);
    bool busy_stalled = g_audio_stalled ||
        (g_audio_op_started_ns != 0uLL && now_ns >= g_audio_op_started_ns &&
         (now_ns - g_audio_op_started_ns) >= AUDIO_WRITE_WAIT_NS);
    if (g_audio_write_queued || busy_stalled) {
        os_unfair_lock_unlock(&g_audio_lock);
        return 0;
    }
    g_audio_write_queued = true;
    g_audio_dirty = true;
    os_unfair_lock_unlock(&g_audio_lock);

    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block uint64_t result = 0;
    dispatch_async(audio_queue(), ^{
        uint64_t start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        os_unfair_lock_lock(&g_audio_lock);
        g_audio_dirty = false;
        g_audio_op_started_ns = start_ns;
        os_unfair_lock_unlock(&g_audio_lock);

        uint64_t ok = op();
        NSData *snap = audio_probe_snapshot();
        bool changed = audio_publish_snapshot(snap, false, NULL, NULL);

        os_unfair_lock_lock(&g_audio_lock);
        g_audio_write_queued = false;
        os_unfair_lock_unlock(&g_audio_lock);

        result = ok;
        dispatch_semaphore_signal(done);
        if (changed) audio_notify_ready();
    });

    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)AUDIO_WRITE_WAIT_NS)) != 0) {
        os_unfair_lock_lock(&g_audio_lock);
        if (g_audio_write_queued) g_audio_stalled = true;
        os_unfair_lock_unlock(&g_audio_lock);
        return 0;
    }
    return result;
}

static uint64_t audio_read_impl(uint8_t *buf, uint64_t cap, bool allow_wait) {
    if (!buf || cap == 0) return 0;
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    NSData *snap = nil;
    bool should_dispatch = false;
    dispatch_group_t wait_group = nil;
    os_unfair_lock_lock(&g_audio_lock);
    snap = g_audio_cache;
    if (audio_cache_stale_locked(now_ns)) {
        should_dispatch = audio_schedule_refresh_locked();
        bool op_slow = g_audio_op_started_ns != 0uLL && now_ns >= g_audio_op_started_ns &&
            (now_ns - g_audio_op_started_ns) >= AUDIO_READ_WAIT_NS;
        if (allow_wait && !g_audio_stalled && !g_audio_write_queued && !g_audio_read_slow && !op_slow) {
            wait_group = audio_wait_group_locked();
        }
    }
    os_unfair_lock_unlock(&g_audio_lock);

    if (should_dispatch) {
        dispatch_async(audio_queue(), ^{
            audio_run_refresh();
        });
    }
    if (wait_group) {
        long rc = dispatch_group_wait(wait_group, dispatch_time(DISPATCH_TIME_NOW, (int64_t)AUDIO_READ_WAIT_NS));
        os_unfair_lock_lock(&g_audio_lock);
        if (rc != 0 && (g_audio_cur_group == wait_group || g_audio_next_group == wait_group)) {
            g_audio_read_slow = true;
        }
        snap = g_audio_cache;
        os_unfair_lock_unlock(&g_audio_lock);
    }
    if (!snap || snap.length == 0) return 0;
    size_t out_n = g2_utf8_floor_rows((const uint8_t *)snap.bytes, (size_t)snap.length, (size_t)cap, true);
    if (out_n > 0) memcpy(buf, snap.bytes, out_n);
    return (uint64_t)out_n;
}

uint64_t switchblade_mac_audio_read(uint8_t *buf, uint64_t cap) {
    return audio_read_impl(buf, cap, true);
}

// Nonblocking read for passive background refreshes: returns the cached snapshot (keeping its
// actual g_audio_cache_ns age) and schedules or coalesces a probe that posts
// SWITCHBLADE_MENU_AUDIO_READY when the snapshot changes.
uint64_t switchblade_mac_audio_read_passive(uint8_t *buf, uint64_t cap) {
    return audio_read_impl(buf, cap, false);
}

uint64_t switchblade_mac_audio_set_default(uint64_t device_id, uint64_t is_input) {
    if (device_id == 0 || device_id > UINT32_MAX) return 0;
    AudioObjectID dev = (AudioObjectID)device_id;
    bool input = is_input != 0;
    return audio_run_write(^uint64_t {
        AudioObjectPropertyScope scope = input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
        if (!audio_has_streams(dev, scope) || !audio_can_be_default(dev, scope)) return 0;
        if (!audio_seen_uid_matches(dev)) return 0;
        AudioObjectPropertyAddress a = audio_addr(
            input ? kAudioHardwarePropertyDefaultInputDevice : kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain);
        AudioObjectID target = dev;
        return AudioObjectSetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, sizeof(target), &target) == noErr ? 1uLL : 0uLL;
    });
}

uint64_t switchblade_mac_audio_set_volume(uint64_t pct_0_100) {
    uint64_t pct = pct_0_100 > 100 ? 100 : pct_0_100;
    return audio_run_write(^uint64_t {
        AudioObjectID dev = audio_default_device(false);
        if (dev == kAudioObjectUnknown) return 0;
        bool ok = audio_set_volume_scalar(dev, (Float32)pct / 100.0f);
        if (ok && pct > 0) (void)audio_set_mute_flag(dev, false);
        return ok ? 1uLL : 0uLL;
    });
}

uint64_t switchblade_mac_audio_set_mute(uint64_t muted) {
    bool want_muted = muted != 0;
    return audio_run_write(^uint64_t {
        AudioObjectID dev = audio_default_device(false);
        if (dev == kAudioObjectUnknown) return 0;
        if (audio_set_mute_flag(dev, want_muted)) return 1uLL;
        if (want_muted) {
            Float32 cur = 0.0f;
            if (audio_get_volume(dev, &cur) && cur > 0.01f) audio_save_pre_mute(dev, cur);
            return audio_set_volume_scalar(dev, 0.0f) ? 1uLL : 0uLL;
        }
        return audio_set_volume_scalar(dev, audio_load_pre_mute(dev)) ? 1uLL : 0uLL;
    });
}
