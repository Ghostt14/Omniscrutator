// Standalone test for per-device and per-channel microphone volume-fallback mute in
// libs/switchblade_host/mac/system_mac.m (#1814).
#include "desktop_internal.h"
#import <CoreAudio/CoreAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>

enum {
    DEV_MIC_ONE = 201u,
    DEV_MIC_TWO = 202u,
    DEV_MIC_STEREO = 203u,
    DEV_MIC_SILENT = 204u,
};

static _Atomic uint32_t g_active_mic = DEV_MIC_ONE;
static Float32 g_mic_one_vol = 0.30f;
static Float32 g_mic_two_vol = 0.90f;
static Float32 g_mic_stereo_ch[2] = { 0.60f, 0.0f };
static Float32 g_mic_silent_vol = 0.0f;

static Float32 *mic_slot(AudioObjectID obj, const AudioObjectPropertyAddress *addr) {
    if (!addr || addr->mScope != kAudioObjectPropertyScopeInput) return NULL;
    if (obj == DEV_MIC_STEREO) {
        if (addr->mSelector == kAudioDevicePropertyVolumeScalar &&
            (addr->mElement == 1u || addr->mElement == 2u)) {
            return &g_mic_stereo_ch[addr->mElement - 1u];
        }
        return NULL;
    }
    if (addr->mSelector != kAudioHardwareServiceDeviceProperty_VirtualMainVolume ||
        addr->mElement != kAudioObjectPropertyElementMain) {
        return NULL;
    }
    if (obj == DEV_MIC_ONE) return &g_mic_one_vol;
    if (obj == DEV_MIC_TWO) return &g_mic_two_vol;
    if (obj == DEV_MIC_SILENT) return &g_mic_silent_vol;
    return NULL;
}

static Boolean stub_has_prop(AudioObjectID obj, const AudioObjectPropertyAddress *addr) {
    return mic_slot(obj, addr) != NULL;
}

static OSStatus stub_is_settable(AudioObjectID obj, const AudioObjectPropertyAddress *addr, Boolean *out) {
    *out = mic_slot(obj, addr) != NULL;
    return noErr;
}

static OSStatus stub_get_prop(
    AudioObjectID obj, const AudioObjectPropertyAddress *addr,
    UInt32 qsz, const void *qdata, UInt32 *io_sz, void *out
) {
    (void)qsz; (void)qdata;
    if (obj == kAudioObjectSystemObject && addr->mSelector == kAudioHardwarePropertyDefaultInputDevice) {
        *(AudioDeviceID *)out = (AudioDeviceID)atomic_load(&g_active_mic);
        *io_sz = sizeof(AudioDeviceID);
        return noErr;
    }
    Float32 *slot = mic_slot(obj, addr);
    if (!slot) return kAudioHardwareUnknownPropertyError;
    *(Float32 *)out = *slot;
    *io_sz = sizeof(Float32);
    return noErr;
}

static OSStatus stub_set_prop(
    AudioObjectID obj, const AudioObjectPropertyAddress *addr,
    UInt32 qsz, const void *qdata, UInt32 in_sz, const void *in
) {
    (void)qsz; (void)qdata; (void)in_sz;
    Float32 *slot = mic_slot(obj, addr);
    if (!slot) return kAudioHardwareUnknownPropertyError;
    *slot = *(const Float32 *)in;
    return noErr;
}

#define AudioObjectHasProperty stub_has_prop
#define AudioObjectIsPropertySettable stub_is_settable
#define AudioObjectGetPropertyData stub_get_prop
#define AudioObjectSetPropertyData stub_set_prop
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "system_mac.m"
#pragma clang diagnostic pop

_Atomic(SwitchbladeDesktop *) g_desktop = NULL;
void desktop_sync_keep_awake_status(bool active) { (void)active; }
uint64_t switchblade_desktop_live_host(uint64_t host) { return host; }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b;
    return 1uLL;
}

static bool near_f(Float32 a, Float32 b) { return fabsf(a - b) < 0.001f; }

int main(void) {
    @autoreleasepool {
        // 1. Muting mic 2 does not overwrite mic 1's saved pre-mute level.
        atomic_store(&g_active_mic, DEV_MIC_ONE);
        assert(system_toggle_mic_mute() == 2uLL && near_f(g_mic_one_vol, 0.0f));
        atomic_store(&g_active_mic, DEV_MIC_TWO);
        assert(system_toggle_mic_mute() == 2uLL && near_f(g_mic_two_vol, 0.0f));
        atomic_store(&g_active_mic, DEV_MIC_ONE);
        assert(system_toggle_mic_mute() == 1uLL && near_f(g_mic_one_vol, 0.30f));
        atomic_store(&g_active_mic, DEV_MIC_TWO);
        assert(system_toggle_mic_mute() == 1uLL && near_f(g_mic_two_vol, 0.90f));

        // 2. Stereo input preserves a genuinely silent channel instead of raising it to 0.75.
        atomic_store(&g_active_mic, DEV_MIC_STEREO);
        assert(system_toggle_mic_mute() == 2uLL);
        assert(near_f(g_mic_stereo_ch[0], 0.0f) && near_f(g_mic_stereo_ch[1], 0.0f));
        assert(system_toggle_mic_mute() == 1uLL);
        assert(near_f(g_mic_stereo_ch[0], 0.60f) && near_f(g_mic_stereo_ch[1], 0.0f));

        // 3. A mic that was already at 0% with no saved level still becomes audible on unmute.
        atomic_store(&g_active_mic, DEV_MIC_SILENT);
        assert(system_toggle_mic_mute() == 1uLL && near_f(g_mic_silent_vol, 0.75f));

        printf("mic_mute_mac_test: OK\n");
    }
    return 0;
}
