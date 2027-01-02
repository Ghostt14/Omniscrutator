// libs: ole32.lib user32.lib windowsapp.lib
// Windows audio and media host services (libs/switchblade_host/win/audio_media_win.c).
//
// Drop-in replacement for the macOS CoreAudio slice (audio_mac.m) and the Linux pactl/media slice
// (os_linux_scripts.c audio + media_linux.c), keeping their exact C signatures, TSV wire formats
// and async request/drain conventions:
//   audio_read          "VOL\t<pct>\t<muted>\t<has_vol>\n" then
//                       "DEV\t<id>\t<in|out>\t<default>\t<transport>\t<name>[\t\t<group_hash>]\n" per endpoint
//   audio_set_default   undocumented IPolicyConfig::SetDefaultEndpoint (console/multimedia/comms)
//   audio_set_volume    IAudioEndpointVolume master volume scalar, unmutes when pct > 0
//   audio_set_mute      IAudioEndpointVolume mute flag, falling back to a 0/restore volume
//   media_request/read  last-wins row "NOW\tstatus\tapp\tbundle\ttitle\tartist\talbum\tpos\tdur\tart\trate_x1000\n"
//   media_command       Windows.Media.Control Try*Async (distinct play/pause); queues (2) on the
//                       serial worker, with a media-key fallback only when it never started or
//                       was rejected
//
// Now Playing metadata comes from Windows.Media.Control through its raw WinRT C ABI
// (GlobalSystemMediaTransportControlsSessionManager); no C++/WinRT dependency. Snapshots and
// transport calls run on one serial worker thread, so the GUI thread never waits on WinRT and a
// refresh queued after a command observes its result.
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <propidl.h>
#include <propsys.h>
#include <roapi.h>
#include <winstring.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "media_win_core.h"

// libs/ui/win/ui_host_abi.h exports, declared here so this slice compiles stand-alone.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern void *ui_win_hwnd_for_host(uint64_t host);

// libs/switchblade_host/mac/switchblade_abi.h wire codes used by this slice.
#define SB_EV_MENU              9u
#define SB_MENU_MEDIA_READY     311

#define SB_AUDIO_MAX_DEVICES    64u
#define SB_AUDIO_NAME_MAX       160u
#define SB_AUDIO_TSV_CAP        16384u
#define SB_MEDIA_TSV_CAP        2048u
#define SB_MEDIA_FIELD_MAX      192u

// CLSIDs / IIDs are defined locally so the link needs no uuid.lib symbol for them.
static const CLSID k_clsid_mmdevice_enumerator = {
    0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E }
};
static const IID k_iid_mmdevice_enumerator = {
    0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 }
};
static const IID k_iid_audio_endpoint_volume = {
    0x5CDF2C82, 0x841E, 0x4546, { 0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A }
};
// CPolicyConfigClient / CPolicyConfigVistaClient. Windows 7-10 expose IPolicyConfig on the first
// class; Windows 11 only answers IPolicyConfigVista on the second (its vtable has one method less).
static const CLSID k_clsid_policy_config_client = {
    0x870AF99C, 0x171D, 0x4F9E, { 0xAF, 0x0D, 0xE6, 0x3D, 0xF4, 0x0C, 0x2B, 0xC9 }
};
static const IID k_iid_policy_config = {
    0xF8679F50, 0x525A, 0x4293, { 0x8B, 0x1A, 0xB9, 0xEC, 0xCB, 0x56, 0xD4, 0x3C }
};
static const CLSID k_clsid_policy_config_vista = {
    0x294935CE, 0xF637, 0x4E7C, { 0xA4, 0x1B, 0xAB, 0x25, 0x54, 0x60, 0xB8, 0x62 }
};
static const IID k_iid_policy_config_vista = {
    0x568B9108, 0x44BF, 0x40B4, { 0x90, 0x06, 0x86, 0xAF, 0xE5, 0xB5, 0xA6, 0x20 }
};
// DEVPKEY_Device_FriendlyName / DEVPKEY_Device_EnumeratorName ({a45c254e-df1c-4efd-8020-...}).
static const PROPERTYKEY k_pkey_friendly_name = {
    { 0xA45C254E, 0xDF1C, 0x4EFD, { 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0 } }, 14
};
static const PROPERTYKEY k_pkey_enumerator_name = {
    { 0xA45C254E, 0xDF1C, 0x4EFD, { 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0 } }, 24
};
// DEVPKEY_Device_ContainerId ({8c7ed206-3f8a-4827-b3ab-ae9e1faefc6c}, 2): shared across the render
// and capture endpoints of one physical headset, distinct across two identical headsets.
static const PROPERTYKEY k_pkey_container_id = {
    { 0x8C7ED206, 0x3F8A, 0x4827, { 0xB3, 0xAB, 0xAE, 0x9E, 0x1F, 0xAE, 0xFC, 0x6C } }, 2
};

// ============================================================================
// Small helpers: COM lifetime, UTF-8/UTF-16, TSV sanitizing
// ============================================================================
typedef struct {
    bool uninit;
} SbCom;

// Balanced init/uninit per call; RPC_E_CHANGED_MODE means the UI thread already owns an apartment,
// in which case CoCreateInstance still works and nothing must be uninitialized.
static HRESULT sb_com_enter(SbCom *c) {
    c->uninit = false;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr)) {
        c->uninit = true;
        return S_OK;
    }
    return hr == RPC_E_CHANGED_MODE ? S_OK : hr;
}

static void sb_com_leave(SbCom *c) {
    if (c->uninit) CoUninitialize();
}

// One NUL-terminated TSV field: controls become spaces, cut on a UTF-8 boundary at cap - 1.
static void sb_tsv_field(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!src || !src[0]) return;
    size_t len = strlen(src);
    size_t n = len < cap - 1u ? len : cap - 1u;
    if (n < len) {
        while (n > 0u && ((unsigned char)src[n] & 0xC0u) == 0x80u) n--;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)src[i];
        dst[i] = (ch < 0x20u || ch == 0x7Fu) ? ' ' : (char)ch;
    }
    dst[n] = 0;
}

// Wide string as one sanitized UTF-8 TSV field; empty when conversion fails.
static void sb_tsv_from_wide(const wchar_t *src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!src || !src[0]) return;
    char utf8[SB_AUDIO_NAME_MAX * 4u];
    int got = WideCharToMultiByte(CP_UTF8, 0, src, -1, utf8, (int)sizeof(utf8), NULL, NULL);
    if (got <= 1) return;
    sb_tsv_field(utf8, dst, cap);
}

static wchar_t sb_lower_w(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? (wchar_t)(c + 32) : c;
}

// Case-insensitive (ASCII) substring test on wide text; used for enumerator/name classification.
static bool sb_wide_contains(const wchar_t *hay, const wchar_t *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nl = wcslen(needle);
    for (const wchar_t *p = hay; p[0]; p++) {
        size_t i = 0;
        while (i < nl && p[i] && sb_lower_w(p[i]) == sb_lower_w(needle[i])) i++;
        if (i == nl) return true;
    }
    return false;
}

// FNV-1a over the endpoint id gives Blood a stable nonzero u32 device id (it rejects id 0).
static uint32_t sb_device_hash(const wchar_t *id) {
    uint64_t h = 1469598103934665603uLL;
    for (const wchar_t *p = id; p[0]; p++) {
        uint16_t units[2];
        units[0] = (uint16_t)((uint32_t)p[0] & 0xFFu);
        units[1] = (uint16_t)(((uint32_t)p[0] >> 8) & 0xFFu);
        for (size_t i = 0; i < 2u; i++) {
            h ^= (uint64_t)units[i];
            h *= 1099511628211uLL;
        }
    }
    uint32_t v = (uint32_t)(h ^ (h >> 32));
    return v != 0u ? v : 1u;
}

static size_t sb_append(uint8_t *buf, size_t cap, size_t off, const char *fmt, ...) {
    if (!buf || off >= cap) return off;
    va_list args;
    va_start(args, fmt);
    int w = vsnprintf((char *)buf + off, cap - off, fmt, args);
    va_end(args);
    if (w > 0 && off + (size_t)w < cap) off += (size_t)w;
    return off;
}

// ============================================================================
// MMDevice helpers
// ============================================================================
static IMMDeviceEnumerator *sb_enum_create(void) {
    IMMDeviceEnumerator *en = NULL;
    HRESULT hr = CoCreateInstance(&k_clsid_mmdevice_enumerator, NULL, CLSCTX_ALL,
                                  &k_iid_mmdevice_enumerator, (void **)&en);
    return SUCCEEDED(hr) ? en : NULL;
}

static wchar_t *sb_device_id(IMMDevice *dev) {
    LPWSTR id = NULL;
    if (!dev || FAILED(IMMDevice_GetId(dev, &id))) return NULL;
    return id;
}

static wchar_t *sb_default_device_id(IMMDeviceEnumerator *en, bool input) {
    IMMDevice *dev = NULL;
    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, input ? eCapture : eRender, eConsole, &dev);
    if (FAILED(hr) || !dev) return NULL;
    wchar_t *id = sb_device_id(dev);
    IMMDevice_Release(dev);
    return id;
}

static void sb_prop_string(IMMDevice *dev, const PROPERTYKEY *key, wchar_t *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    IPropertyStore *ps = NULL;
    if (!dev || FAILED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps))) return;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(IPropertyStore_GetValue(ps, key, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        size_t i = 0;
        while (i + 1u < cap && pv.pwszVal[i]) {
            out[i] = pv.pwszVal[i];
            i++;
        }
        out[i] = 0;
    }
    PropVariantClear(&pv);
    IPropertyStore_Release(ps);
}

static bool sb_prop_container_hash(IMMDevice *dev, char out_hex[SB_AUDIO_GROUP_HEX + 1u]) {
    if (!out_hex) return false;
    out_hex[0] = '\0';
    IPropertyStore *ps = NULL;
    if (!dev || FAILED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)) || !ps) return false;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    GUID g;
    memset(&g, 0, sizeof(g));
    bool have = false;
    if (SUCCEEDED(IPropertyStore_GetValue(ps, &k_pkey_container_id, &pv))) {
        if (pv.vt == VT_CLSID && pv.puuid) {
            g = *pv.puuid;
            have = true;
        } else if (pv.vt == VT_LPWSTR && pv.pwszVal && SUCCEEDED(CLSIDFromString(pv.pwszVal, &g))) {
            have = true;
        }
    }
    PropVariantClear(&pv);
    IPropertyStore_Release(ps);
    if (!have) return false;
    return sb_audio_container_group_hash((uint32_t)g.Data1, (uint16_t)g.Data2, (uint16_t)g.Data3,
                                         g.Data4, out_hex);
}

// The macOS transport vocabulary, inferred from the endpoint's enumerator (USB / BTHENUM / HDAUDIO
// / SWD) with the friendly name as a Bluetooth fallback.
static const char *sb_transport_word(const wchar_t *enumerator, const wchar_t *friendly) {
    if (sb_wide_contains(enumerator, L"BTH") || sb_wide_contains(enumerator, L"BLUETOOTH") ||
        sb_wide_contains(friendly, L"BLUETOOTH")) {
        return "bluetooth";
    }
    if (sb_wide_contains(enumerator, L"USB")) return "usb";
    if (sb_wide_contains(enumerator, L"HDAUDIO") || sb_wide_contains(enumerator, L"ACPI") ||
        sb_wide_contains(enumerator, L"ROOT")) {
        return "builtin";
    }
    if (sb_wide_contains(enumerator, L"SWD") || sb_wide_contains(friendly, L"VIRTUAL") ||
        sb_wide_contains(friendly, L"VBCABLE") || sb_wide_contains(friendly, L"VOICEMEETER")) {
        return "virtual";
    }
    return "other";
}

static IAudioEndpointVolume *sb_volume_open(IMMDevice *dev) {
    IAudioEndpointVolume *vol = NULL;
    if (!dev) return NULL;
    HRESULT hr = IMMDevice_Activate(dev, &k_iid_audio_endpoint_volume, CLSCTX_ALL, NULL, (void **)&vol);
    return SUCCEEDED(hr) ? vol : NULL;
}

static IMMDevice *sb_default_device(IMMDeviceEnumerator *en, EDataFlow flow) {
    IMMDevice *dev = NULL;
    if (!en) return NULL;
    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, flow, eConsole, &dev);
    return SUCCEEDED(hr) ? dev : NULL;
}

// ============================================================================
// Audio snapshot: "VOL" row, then output devices, then input devices
// ============================================================================
static size_t sb_append_endpoints(uint8_t *buf, size_t cap, size_t off, IMMDeviceEnumerator *en,
                                  bool input, const wchar_t *default_id, unsigned *emitted) {
    IMMDeviceCollection *coll = NULL;
    EDataFlow flow = input ? eCapture : eRender;
    if (!en || FAILED(IMMDeviceEnumerator_EnumAudioEndpoints(en, flow, DEVICE_STATE_ACTIVE, &coll)) || !coll) {
        return off;
    }
    UINT count = 0;
    if (FAILED(IMMDeviceCollection_GetCount(coll, &count))) {
        IMMDeviceCollection_Release(coll);
        return off;
    }
    for (UINT i = 0; i < count && *emitted < SB_AUDIO_MAX_DEVICES; i++) {
        IMMDevice *dev = NULL;
        if (FAILED(IMMDeviceCollection_Item(coll, i, &dev)) || !dev) continue;
        wchar_t *id = sb_device_id(dev);
        wchar_t name[SB_AUDIO_NAME_MAX];
        wchar_t enumerator[128];
        sb_prop_string(dev, &k_pkey_friendly_name, name, SB_AUDIO_NAME_MAX);
        sb_prop_string(dev, &k_pkey_enumerator_name, enumerator, 128);
        if (id && name[0]) {
            bool is_default = default_id && wcscmp(default_id, id) == 0;
            char clean[SB_AUDIO_NAME_MAX];
            sb_tsv_from_wide(name, clean, sizeof(clean));
            if (clean[0]) {
                char group_hex[SB_AUDIO_GROUP_HEX + 1u];
                bool has_group = sb_prop_container_hash(dev, group_hex);
                if (has_group) {
                    off = sb_append(buf, cap, off, "DEV\t%lu\t%s\t%d\t%s\t%s\t\t%s\n",
                                    (unsigned long)sb_device_hash(id), input ? "in" : "out",
                                    is_default ? 1 : 0,
                                    sb_transport_word(enumerator, name), clean, group_hex);
                } else {
                    off = sb_append(buf, cap, off, "DEV\t%lu\t%s\t%d\t%s\t%s\n",
                                    (unsigned long)sb_device_hash(id), input ? "in" : "out",
                                    is_default ? 1 : 0,
                                    sb_transport_word(enumerator, name), clean);
                }
                (*emitted)++;
            }
        }
        if (id) CoTaskMemFree(id);
        IMMDevice_Release(dev);
    }
    IMMDeviceCollection_Release(coll);
    return off;
}

uint64_t switchblade_mac_audio_read(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    SbCom com;
    if (FAILED(sb_com_enter(&com))) return 0u;
    uint64_t rc = 0u;
    IMMDeviceEnumerator *en = sb_enum_create();
    if (en) {
        IMMDevice *def_out = sb_default_device(en, eRender);
        float volume = 0.0f;
        bool has_volume = false;
        bool muted = false;
        IAudioEndpointVolume *vol = sb_volume_open(def_out);
        if (vol) {
            if (SUCCEEDED(IAudioEndpointVolume_GetMasterVolumeLevelScalar(vol, &volume))) {
                has_volume = true;
            }
            BOOL m = FALSE;
            if (SUCCEEDED(IAudioEndpointVolume_GetMute(vol, &m))) muted = m != FALSE;
            IAudioEndpointVolume_Release(vol);
        }
        long pct = has_volume ? (long)(volume * 100.0f + 0.5f) : 0;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;

        wchar_t *def_out_id = sb_default_device_id(en, false);
        wchar_t *def_in_id = sb_default_device_id(en, true);
        size_t off = 0;
        off = sb_append(buf, (size_t)cap, off, "VOL\t%ld\t%d\t%d\n", pct, muted ? 1 : 0, has_volume ? 1 : 0);
        unsigned emitted = 0;
        off = sb_append_endpoints(buf, (size_t)cap, off, en, false, def_out_id, &emitted);
        off = sb_append_endpoints(buf, (size_t)cap, off, en, true, def_in_id, &emitted);
        rc = (uint64_t)off;
        if (def_out_id) CoTaskMemFree(def_out_id);
        if (def_in_id) CoTaskMemFree(def_in_id);
        if (def_out) IMMDevice_Release(def_out);
        IMMDeviceEnumerator_Release(en);
    }
    sb_com_leave(&com);
    return rc;
}

uint64_t switchblade_mac_audio_read_passive(uint8_t *buf, uint64_t cap) {
    return switchblade_mac_audio_read(buf, cap);
}

// ============================================================================
// Default-device switching through the undocumented IPolicyConfig interface
// ============================================================================
// IUnknown, then GetMixFormat, GetDeviceFormat, ResetDeviceFormat, SetDeviceFormat,
// GetProcessingPeriod, SetProcessingPeriod, GetShareMode, SetShareMode, GetPropertyValue,
// SetPropertyValue, SetDefaultEndpoint, SetEndpointVisibility. Slots this slice never calls stay
// untyped: a COM call only marshals the parameters of the method it invokes.
typedef struct SbPolicyModern SbPolicyModern;
typedef struct SbPolicyModernVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(SbPolicyModern *self, const IID *riid, void **out);
    ULONG (STDMETHODCALLTYPE *AddRef)(SbPolicyModern *self);
    ULONG (STDMETHODCALLTYPE *Release)(SbPolicyModern *self);
    void *get_mix_format;
    void *get_device_format;
    void *reset_device_format;
    void *set_device_format;
    void *get_processing_period;
    void *set_processing_period;
    void *get_share_mode;
    void *set_share_mode;
    void *get_property_value;
    void *set_property_value;
    HRESULT (STDMETHODCALLTYPE *SetDefaultEndpoint)(SbPolicyModern *self, LPCWSTR device_id, int role);
    void *set_endpoint_visibility;
} SbPolicyModernVtbl;

struct SbPolicyModern {
    const SbPolicyModernVtbl *vtbl;
};

// IPolicyConfigVista has no ResetDeviceFormat, so every later slot shifts one place left.
typedef struct SbPolicyVista SbPolicyVista;
typedef struct SbPolicyVistaVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(SbPolicyVista *self, const IID *riid, void **out);
    ULONG (STDMETHODCALLTYPE *AddRef)(SbPolicyVista *self);
    ULONG (STDMETHODCALLTYPE *Release)(SbPolicyVista *self);
    void *get_mix_format;
    void *get_device_format;
    void *set_device_format;
    void *get_processing_period;
    void *set_processing_period;
    void *get_share_mode;
    void *set_share_mode;
    void *get_property_value;
    void *set_property_value;
    HRESULT (STDMETHODCALLTYPE *SetDefaultEndpoint)(SbPolicyVista *self, LPCWSTR device_id, int role);
    void *set_endpoint_visibility;
} SbPolicyVistaVtbl;

struct SbPolicyVista {
    const SbPolicyVistaVtbl *vtbl;
};

// Sets all three roles like the Sound control panel; success is the console role's result. Tries
// the Windows 7-10 interface first, then the Vista/Windows 11 one.
static uint64_t sb_policy_set_default(const wchar_t *device_id) {
    SbPolicyModern *modern = NULL;
    if (SUCCEEDED(CoCreateInstance(&k_clsid_policy_config_client, NULL, CLSCTX_ALL,
                                   &k_iid_policy_config, (void **)&modern))) {
        HRESULT console = modern->vtbl->SetDefaultEndpoint(modern, device_id, 0);
        (void)modern->vtbl->SetDefaultEndpoint(modern, device_id, 1);
        (void)modern->vtbl->SetDefaultEndpoint(modern, device_id, 2);
        (void)modern->vtbl->Release(modern);
        return SUCCEEDED(console) ? 1u : 0u;
    }
    SbPolicyVista *vista = NULL;
    if (SUCCEEDED(CoCreateInstance(&k_clsid_policy_config_vista, NULL, CLSCTX_ALL,
                                   &k_iid_policy_config_vista, (void **)&vista))) {
        HRESULT console = vista->vtbl->SetDefaultEndpoint(vista, device_id, 0);
        (void)vista->vtbl->SetDefaultEndpoint(vista, device_id, 1);
        (void)vista->vtbl->SetDefaultEndpoint(vista, device_id, 2);
        (void)vista->vtbl->Release(vista);
        return SUCCEEDED(console) ? 1u : 0u;
    }
    return 0u;
}

// The wide endpoint id of the enumerated device whose stable hash matches id, or NULL.
static wchar_t *sb_find_endpoint(const uint32_t want, bool input) {
    wchar_t *found = NULL;
    IMMDeviceEnumerator *en = sb_enum_create();
    if (!en) return NULL;
    IMMDeviceCollection *coll = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, input ? eCapture : eRender,
                                                         DEVICE_STATE_ACTIVE, &coll)) && coll) {
        UINT count = 0;
        if (SUCCEEDED(IMMDeviceCollection_GetCount(coll, &count))) {
            for (UINT i = 0; i < count && !found; i++) {
                IMMDevice *dev = NULL;
                if (FAILED(IMMDeviceCollection_Item(coll, i, &dev)) || !dev) continue;
                wchar_t *id = sb_device_id(dev);
                if (id && sb_device_hash(id) == want) found = id;
                else if (id) CoTaskMemFree(id);
                IMMDevice_Release(dev);
            }
        }
        IMMDeviceCollection_Release(coll);
    }
    IMMDeviceEnumerator_Release(en);
    return found;
}

uint64_t switchblade_mac_audio_set_default(uint64_t device_id, uint64_t is_input) {
    if (device_id == 0u || device_id > 0xFFFFFFFFuLL) return 0u;
    SbCom com;
    if (FAILED(sb_com_enter(&com))) return 0u;
    uint64_t rc = 0u;
    wchar_t *target = sb_find_endpoint((uint32_t)device_id, is_input != 0u);
    if (target) {
        rc = sb_policy_set_default(target);
        CoTaskMemFree(target);
    }
    sb_com_leave(&com);
    return rc;
}

// ============================================================================
// Volume and mute on the default render endpoint
// ============================================================================
static SRWLOCK g_audio_lock = SRWLOCK_INIT;
static float g_pre_mute_volume = 0.5f;

uint64_t switchblade_mac_audio_set_volume(uint64_t pct_0_100) {
    uint64_t pct = pct_0_100 > 100u ? 100u : pct_0_100;
    SbCom com;
    if (FAILED(sb_com_enter(&com))) return 0u;
    uint64_t rc = 0u;
    IMMDeviceEnumerator *en = sb_enum_create();
    IMMDevice *dev = sb_default_device(en, eRender);
    IAudioEndpointVolume *vol = sb_volume_open(dev);
    if (vol) {
        float scalar = (float)pct / 100.0f;
        if (SUCCEEDED(IAudioEndpointVolume_SetMasterVolumeLevelScalar(vol, scalar, NULL))) {
            rc = 1u;
            if (pct > 0u) (void)IAudioEndpointVolume_SetMute(vol, FALSE, NULL);
        }
        IAudioEndpointVolume_Release(vol);
    }
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    sb_com_leave(&com);
    return rc;
}

// Same eConsole input as the default badge in Audio. Never fall back to changing input gain.
uint64_t switchblade_win_toggle_mic_mute(void) {
    SbCom com;
    if (FAILED(sb_com_enter(&com))) return 0u;
    IMMDeviceEnumerator *en = sb_enum_create();
    IMMDevice *dev = sb_default_device(en, eCapture);
    IAudioEndpointVolume *vol = sb_volume_open(dev);
    uint64_t rc = 0u;
    if (vol) {
        BOOL muted = FALSE;
        if (SUCCEEDED(IAudioEndpointVolume_GetMute(vol, &muted)) &&
            SUCCEEDED(IAudioEndpointVolume_SetMute(vol, !muted, NULL)) &&
            SUCCEEDED(IAudioEndpointVolume_GetMute(vol, &muted))) {
            rc = muted ? 2u : 1u;
        }
        IAudioEndpointVolume_Release(vol);
    }
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    sb_com_leave(&com);
    return rc;
}

uint64_t switchblade_mac_audio_set_mute(uint64_t muted) {
    SbCom com;
    if (FAILED(sb_com_enter(&com))) return 0u;
    uint64_t rc = 0u;
    IMMDeviceEnumerator *en = sb_enum_create();
    IMMDevice *dev = sb_default_device(en, eRender);
    IAudioEndpointVolume *vol = sb_volume_open(dev);
    if (vol) {
        if (SUCCEEDED(IAudioEndpointVolume_SetMute(vol, muted != 0u ? TRUE : FALSE, NULL))) {
            rc = 1u;
        } else {
            // Endpoints without a hardware mute flag fall back to a 0 / remembered volume.
            AcquireSRWLockExclusive(&g_audio_lock);
            if (muted != 0u) {
                float current = 0.0f;
                if (SUCCEEDED(IAudioEndpointVolume_GetMasterVolumeLevelScalar(vol, &current)) && current > 0.01f) {
                    g_pre_mute_volume = current;
                }
                if (SUCCEEDED(IAudioEndpointVolume_SetMasterVolumeLevelScalar(vol, 0.0f, NULL))) rc = 1u;
            } else {
                float restore = g_pre_mute_volume > 0.01f ? g_pre_mute_volume : 0.5f;
                if (SUCCEEDED(IAudioEndpointVolume_SetMasterVolumeLevelScalar(vol, restore, NULL))) rc = 1u;
            }
            ReleaseSRWLockExclusive(&g_audio_lock);
        }
        IAudioEndpointVolume_Release(vol);
    }
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    sb_com_leave(&com);
    return rc;
}

// ============================================================================
// Media: Now Playing via the Windows.Media.Control WinRT C ABI, last-wins TSV, MENU_MEDIA_READY
// ============================================================================
#define SB_MEDIA_WAIT_MS          2000u
#define SB_MEDIA_PROPS_WAIT_MS    1000u
#define SB_MEDIA_COMMAND_WAIT_MS  750u
// switchblade_mac_media_command returns 1 only for a synchronous host that confirmed the command.
// This slice is asynchronous: it queues the command and returns 2 so a caller can tell the two apart.
#define SB_MEDIA_COMMAND_QUEUED   2u

// One serial worker owns every WinRT call. Requests and commands are FIFO, so a refresh queued after
// a command observes its result; only adjacent duplicate refreshes are coalesced.
typedef enum {
    SB_MEDIA_JOB_REFRESH,
    SB_MEDIA_JOB_COMMAND,
} SbMediaJobKind;

typedef struct SbMediaJob {
    struct SbMediaJob *next;
    SbMediaJobKind kind;
    uint64_t host;
    uint64_t seq;
    uint64_t cmd;
} SbMediaJob;

static SRWLOCK g_media_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_media_work = CONDITION_VARIABLE_INIT;
static SbMediaJob *g_media_head = NULL;
static SbMediaJob *g_media_tail = NULL;
static INIT_ONCE g_media_worker_once = INIT_ONCE_STATIC_INIT;
static char g_media_tsv[SB_MEDIA_TSV_CAP];
static size_t g_media_len = 0u;
static uint64_t g_media_seq = 0u;

static bool sb_shell_live(uint64_t host) {
    return host != 0u && ui_win_hwnd_for_host(host) != NULL;
}

static bool sb_media_store(uint64_t seq, const char *row) {
    size_t len = row ? strlen(row) : 0u;
    if (len >= SB_MEDIA_TSV_CAP) len = SB_MEDIA_TSV_CAP - 1u;
    while (len > 0u && ((unsigned char)row[len] & 0xC0u) == 0x80u) len--;
    bool stored = false;
    AcquireSRWLockExclusive(&g_media_lock);
    if (seq == g_media_seq) {
        if (len > 0u) memcpy(g_media_tsv, row, len);
        g_media_tsv[len] = 0;
        g_media_len = len;
        stored = true;
    }
    ReleaseSRWLockExclusive(&g_media_lock);
    return stored;
}

// ----------------------------------------------------------------------------
// Raw WinRT ABI (SDK 10.0.19041 cppwinrt/impl/Windows.Media.Control.0.h). The IInspectable
// prefix is spelled once; only the slots this slice calls carry a prototype. Methods are in
// metadata order, including the ones left unused between them.
// ----------------------------------------------------------------------------
#define SB_WINRT_BASE \
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(void *self, const IID *riid, void **out); \
    ULONG (STDMETHODCALLTYPE *AddRef)(void *self); \
    ULONG (STDMETHODCALLTYPE *Release)(void *self); \
    void *get_iids; \
    void *get_runtime_class_name; \
    void *get_trust_level

// Windows.Foundation.IAsyncOperation<T>, followed through IAsyncInfo for status polling.
typedef struct SbWinrtAsync SbWinrtAsync;
typedef struct SbWinrtAsyncVtbl {
    SB_WINRT_BASE;
    void *put_completed;
    void *get_completed;
    HRESULT (STDMETHODCALLTYPE *GetResults)(SbWinrtAsync *self, void *out);
} SbWinrtAsyncVtbl;
struct SbWinrtAsync {
    const SbWinrtAsyncVtbl *vtbl;
};

typedef struct SbWinrtAsyncInfo SbWinrtAsyncInfo;
typedef struct SbWinrtAsyncInfoVtbl {
    SB_WINRT_BASE;
    void *get_id;
    HRESULT (STDMETHODCALLTYPE *get_Status)(SbWinrtAsyncInfo *self, int32_t *status);
    void *get_error_code;
    HRESULT (STDMETHODCALLTYPE *Cancel)(SbWinrtAsyncInfo *self);
    void *close;
} SbWinrtAsyncInfoVtbl;
struct SbWinrtAsyncInfo {
    const SbWinrtAsyncInfoVtbl *vtbl;
};

typedef struct SbMediaManagerStatics SbMediaManagerStatics;
typedef struct SbMediaManagerStaticsVtbl {
    SB_WINRT_BASE;
    HRESULT (STDMETHODCALLTYPE *RequestAsync)(SbMediaManagerStatics *self, SbWinrtAsync **out);
} SbMediaManagerStaticsVtbl;
struct SbMediaManagerStatics {
    const SbMediaManagerStaticsVtbl *vtbl;
};

typedef struct SbMediaManager SbMediaManager;
typedef struct SbMediaSession SbMediaSession;
typedef struct SbMediaProps SbMediaProps;
typedef struct SbMediaPlaybackInfo SbMediaPlaybackInfo;
typedef struct SbMediaTimeline SbMediaTimeline;

typedef struct SbMediaManagerVtbl {
    SB_WINRT_BASE;
    HRESULT (STDMETHODCALLTYPE *GetCurrentSession)(SbMediaManager *self, SbMediaSession **out);
    void *get_sessions;
    void *add_current_session_changed;
    void *remove_current_session_changed;
    void *add_sessions_changed;
    void *remove_sessions_changed;
} SbMediaManagerVtbl;
struct SbMediaManager {
    const SbMediaManagerVtbl *vtbl;
};

typedef struct SbMediaSessionVtbl {
    SB_WINRT_BASE;
    HRESULT (STDMETHODCALLTYPE *get_SourceAppUserModelId)(SbMediaSession *self, HSTRING *out);
    HRESULT (STDMETHODCALLTYPE *TryGetMediaPropertiesAsync)(SbMediaSession *self, SbWinrtAsync **out);
    HRESULT (STDMETHODCALLTYPE *GetTimelineProperties)(SbMediaSession *self, SbMediaTimeline **out);
    HRESULT (STDMETHODCALLTYPE *GetPlaybackInfo)(SbMediaSession *self, SbMediaPlaybackInfo **out);
    HRESULT (STDMETHODCALLTYPE *TryPlayAsync)(SbMediaSession *self, SbWinrtAsync **out);
    HRESULT (STDMETHODCALLTYPE *TryPauseAsync)(SbMediaSession *self, SbWinrtAsync **out);
    void *try_stop;
    void *try_record;
    void *try_fast_forward;
    void *try_rewind;
    HRESULT (STDMETHODCALLTYPE *TrySkipNextAsync)(SbMediaSession *self, SbWinrtAsync **out);
    HRESULT (STDMETHODCALLTYPE *TrySkipPreviousAsync)(SbMediaSession *self, SbWinrtAsync **out);
    void *try_channel_up;
    void *try_channel_down;
    HRESULT (STDMETHODCALLTYPE *TryTogglePlayPauseAsync)(SbMediaSession *self, SbWinrtAsync **out);
    void *try_change_auto_repeat;
    void *try_change_playback_rate;
    void *try_change_shuffle;
    void *try_change_playback_position;
    void *add_timeline_changed;
    void *remove_timeline_changed;
    void *add_playback_info_changed;
    void *remove_playback_info_changed;
    void *add_media_properties_changed;
    void *remove_media_properties_changed;
} SbMediaSessionVtbl;
struct SbMediaSession {
    const SbMediaSessionVtbl *vtbl;
};

typedef struct SbMediaPropsVtbl {
    SB_WINRT_BASE;
    HRESULT (STDMETHODCALLTYPE *get_Title)(SbMediaProps *self, HSTRING *out);
    void *get_subtitle;
    HRESULT (STDMETHODCALLTYPE *get_AlbumArtist)(SbMediaProps *self, HSTRING *out);
    HRESULT (STDMETHODCALLTYPE *get_Artist)(SbMediaProps *self, HSTRING *out);
    HRESULT (STDMETHODCALLTYPE *get_AlbumTitle)(SbMediaProps *self, HSTRING *out);
    void *get_track_number;
    void *get_genres;
    void *get_album_track_count;
    void *get_playback_type;
    void *get_thumbnail;
} SbMediaPropsVtbl;
struct SbMediaProps {
    const SbMediaPropsVtbl *vtbl;
};

// Windows.Foundation.IReference<double> (nullable PlaybackRate).
typedef struct SbWinrtDoubleRef SbWinrtDoubleRef;
typedef struct SbWinrtDoubleRefVtbl {
    SB_WINRT_BASE;
    HRESULT (STDMETHODCALLTYPE *get_Value)(SbWinrtDoubleRef *self, double *out);
} SbWinrtDoubleRefVtbl;
struct SbWinrtDoubleRef {
    const SbWinrtDoubleRefVtbl *vtbl;
};

typedef struct SbMediaPlaybackInfoVtbl {
    SB_WINRT_BASE;
    void *get_controls;
    HRESULT (STDMETHODCALLTYPE *get_PlaybackStatus)(SbMediaPlaybackInfo *self, int32_t *out);
    void *get_playback_type;
    void *get_auto_repeat_mode;
    HRESULT (STDMETHODCALLTYPE *get_PlaybackRate)(SbMediaPlaybackInfo *self, SbWinrtDoubleRef **out);
    void *get_is_shuffle_active;
} SbMediaPlaybackInfoVtbl;
struct SbMediaPlaybackInfo {
    const SbMediaPlaybackInfoVtbl *vtbl;
};

typedef struct SbMediaTimelineVtbl {
    SB_WINRT_BASE;
    HRESULT (STDMETHODCALLTYPE *get_StartTime)(SbMediaTimeline *self, int64_t *out);
    HRESULT (STDMETHODCALLTYPE *get_EndTime)(SbMediaTimeline *self, int64_t *out);
    void *get_min_seek_time;
    void *get_max_seek_time;
    HRESULT (STDMETHODCALLTYPE *get_Position)(SbMediaTimeline *self, int64_t *out);
    HRESULT (STDMETHODCALLTYPE *get_LastUpdatedTime)(SbMediaTimeline *self, int64_t *out);
} SbMediaTimelineVtbl;
struct SbMediaTimeline {
    const SbMediaTimelineVtbl *vtbl;
};

static const IID k_iid_async_info = {
    0x00000036, 0x0000, 0x0000, { 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }
};
static const IID k_iid_media_manager_statics = {
    0x2050C4EE, 0x11A0, 0x57DE, { 0xAE, 0xD7, 0xC9, 0x7C, 0x70, 0x33, 0x82, 0x45 }
};
static const wchar_t k_media_manager_class[] =
    L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager";

// Balanced RoInitialize/RoUninitialize per worker call; RPC_E_CHANGED_MODE means the thread
// already lives in an apartment and WinRT still works there.
typedef struct {
    bool uninit;
} SbRo;

static HRESULT sb_ro_enter(SbRo *ro) {
    ro->uninit = false;
    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        ro->uninit = true;
        return S_OK;
    }
    return hr == RPC_E_CHANGED_MODE ? S_OK : hr;
}

static void sb_ro_leave(SbRo *ro) {
    if (ro->uninit) RoUninitialize();
}

// Every WinRT interface starts with IUnknown; Release is its third vtable slot.
static void sb_winrt_release(void *obj) {
    typedef struct {
        void *query_interface;
        void *add_ref;
        ULONG (STDMETHODCALLTYPE *Release)(void *self);
    } SbUnknownVtbl;
    typedef struct {
        const SbUnknownVtbl *vtbl;
    } SbUnknown;
    if (!obj) return;
    const SbUnknown *u = (const SbUnknown *)obj;
    if (u->vtbl && u->vtbl->Release) (void)u->vtbl->Release((void *)u);
}

// Wait for an IAsyncOperation through its IAsyncInfo view; never blocks the GUI (worker only).
// A timeout cancels the operation before releasing it: the caller must not also send a media key for
// work that may still be applied by the media app.
static HRESULT sb_winrt_wait(SbWinrtAsync *op, uint32_t timeout_ms) {
    if (!op) return E_POINTER;
    SbWinrtAsyncInfo *info = NULL;
    HRESULT hr = op->vtbl->QueryInterface(op, &k_iid_async_info, (void **)&info);
    if (FAILED(hr) || !info) return FAILED(hr) ? hr : E_NOINTERFACE;
    bool timed_out = false;
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeout_ms;
    for (;;) {
        int32_t status = 0;
        hr = info->vtbl->get_Status(info, &status);
        if (FAILED(hr)) break;
        if (status == 1) {
            hr = S_OK;
            break;
        }
        if (status != 0) {
            hr = E_FAIL;
            break;
        }
        if (GetTickCount64() >= deadline) {
            timed_out = true;
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            break;
        }
        Sleep(4u);
    }
    if (timed_out) (void)info->vtbl->Cancel(info);
    sb_winrt_release(info);
    return hr;
}

static HRESULT sb_media_manager_factory(SbMediaManagerStatics **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    HSTRING cls = NULL;
    HRESULT hr = WindowsCreateString(k_media_manager_class, (UINT32)wcslen(k_media_manager_class), &cls);
    if (SUCCEEDED(hr) && !cls) hr = E_OUTOFMEMORY;
    if (SUCCEEDED(hr)) hr = RoGetActivationFactory(cls, &k_iid_media_manager_statics, (void **)out);
    if (cls) WindowsDeleteString(cls);
    return hr;
}

// Request the system session manager; false when WinRT or the manager is unavailable.
static bool sb_media_manager_open(SbMediaManager **out, uint32_t timeout_ms) {
    if (!out) return false;
    *out = NULL;
    SbMediaManagerStatics *statics = NULL;
    if (FAILED(sb_media_manager_factory(&statics)) || !statics) return false;
    SbWinrtAsync *op = NULL;
    if (SUCCEEDED(statics->vtbl->RequestAsync(statics, &op)) && op) {
        if (SUCCEEDED(sb_winrt_wait(op, timeout_ms))) {
            (void)op->vtbl->GetResults(op, (void **)out);
        }
        sb_winrt_release(op);
    }
    sb_winrt_release(statics);
    return *out != NULL;
}

// HSTRING to a sanitized NUL-terminated UTF-8 TSV field.
static void sb_tsv_from_hstring(HSTRING src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!src) return;
    UINT32 len = 0;
    const wchar_t *raw = WindowsGetStringRawBuffer(src, &len);
    if (!raw || len == 0u) return;
    wchar_t buf[SB_MEDIA_FIELD_MAX];
    if (len > SB_MEDIA_FIELD_MAX - 1u) len = SB_MEDIA_FIELD_MAX - 1u;
    memcpy(buf, raw, (size_t)len * sizeof(wchar_t));
    buf[len] = 0;
    sb_tsv_from_wide(buf, dst, cap);
}

// The snapshot every read fills, and the one TSV row it becomes.
typedef struct {
    char status[16];
    char app[SB_MEDIA_FIELD_MAX];
    char bundle[SB_MEDIA_FIELD_MAX];
    char title[SB_MEDIA_FIELD_MAX];
    char artist[SB_MEDIA_FIELD_MAX];
    char album[SB_MEDIA_FIELD_MAX];
    int64_t pos_ms;
    int64_t dur_ms;
    int64_t rate_x1000;
} SbMediaSnap;

static void sb_media_snap_stopped(SbMediaSnap *snap) {
    memset(snap, 0, sizeof(*snap));
    snprintf(snap->status, sizeof(snap->status), "%s", "stopped");
    snap->rate_x1000 = SB_MEDIA_RATE_DEFAULT;
}

// GlobalSystemMediaTransportControlsSessionPlaybackStatus: Closed 0, Opened 1, Changing 2,
// Stopped 3, Playing 4, Paused 5.
static const char *sb_media_status_word(int32_t status) {
    switch (status) {
        case 4: return "playing";
        case 5: return "paused";
        case 1: return "paused";
        case 2: return "playing";
        default: return "stopped";
    }
}

static char sb_lower_c(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static void sb_media_app_from_aumid(const char *aumid, char *app, size_t cap) {
    const char *name = aumid;
    const char *bang = strrchr(aumid, '!');
    if (bang && bang[1]) name = bang + 1;
    const char *slash = strrchr(name, '\\');
    if (slash && slash[1]) name = slash + 1;
    size_t len = strlen(name);
    if (len > 4u && name[len - 4u] == '.' && sb_lower_c(name[len - 3u]) == 'e' &&
        sb_lower_c(name[len - 2u]) == 'x' && sb_lower_c(name[len - 1u]) == 'e') {
        len -= 4u;
    }
    char trimmed[SB_MEDIA_FIELD_MAX];
    size_t n = len < sizeof(trimmed) - 1u ? len : sizeof(trimmed) - 1u;
    memcpy(trimmed, name, n);
    trimmed[n] = 0;
    sb_tsv_field(trimmed, app, cap);
}

static void sb_media_timeline_fill(SbMediaSession *session, SbMediaSnap *snap) {
    SbMediaTimeline *timeline = NULL;
    if (FAILED(session->vtbl->GetTimelineProperties(session, &timeline)) || !timeline) return;
    int64_t start = 0;
    int64_t end = 0;
    int64_t pos = 0;
    int64_t updated = 0;
    (void)timeline->vtbl->get_StartTime(timeline, &start);
    (void)timeline->vtbl->get_EndTime(timeline, &end);
    (void)timeline->vtbl->get_Position(timeline, &pos);
    (void)timeline->vtbl->get_LastUpdatedTime(timeline, &updated);
    sb_winrt_release(timeline);

    // Position is sampled at LastUpdatedTime; advance a playing track by the rate-scaled sample age.
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    int64_t now = ((int64_t)ft.dwHighDateTime << 32) | (int64_t)ft.dwLowDateTime;
    bool playing = strcmp(snap->status, "playing") == 0;
    SbMediaTimelineMs tl = sb_media_timeline_compute(start, end, pos, updated, now,
                                                     playing, snap->rate_x1000);
    snap->pos_ms = tl.pos_ms;
    snap->dur_ms = tl.dur_ms;
}

// The art field stays empty like Linux's MPRIS slice: Windows exposes artwork only as a
// RandomAccessStream, which would add a WIC decode path the panel does not require yet.
static void sb_media_props_fill(SbMediaSession *session, SbMediaSnap *snap) {
    SbWinrtAsync *op = NULL;
    if (FAILED(session->vtbl->TryGetMediaPropertiesAsync(session, &op)) || !op) return;
    SbMediaProps *props = NULL;
    if (SUCCEEDED(sb_winrt_wait(op, SB_MEDIA_PROPS_WAIT_MS))) {
        (void)op->vtbl->GetResults(op, (void **)&props);
    }
    sb_winrt_release(op);
    if (!props) return;

    HSTRING h = NULL;
    if (SUCCEEDED(props->vtbl->get_Title(props, &h)) && h) {
        sb_tsv_from_hstring(h, snap->title, sizeof(snap->title));
        WindowsDeleteString(h);
    }
    h = NULL;
    if (SUCCEEDED(props->vtbl->get_Artist(props, &h)) && h) {
        sb_tsv_from_hstring(h, snap->artist, sizeof(snap->artist));
        WindowsDeleteString(h);
    }
    if (snap->artist[0] == 0) {
        h = NULL;
        if (SUCCEEDED(props->vtbl->get_AlbumArtist(props, &h)) && h) {
            sb_tsv_from_hstring(h, snap->artist, sizeof(snap->artist));
            WindowsDeleteString(h);
        }
    }
    h = NULL;
    if (SUCCEEDED(props->vtbl->get_AlbumTitle(props, &h)) && h) {
        sb_tsv_from_hstring(h, snap->album, sizeof(snap->album));
        WindowsDeleteString(h);
    }
    sb_winrt_release(props);
}

static bool sb_media_session_snapshot(SbMediaSession *session, SbMediaSnap *snap) {
    HSTRING aumid = NULL;
    if (SUCCEEDED(session->vtbl->get_SourceAppUserModelId(session, &aumid)) && aumid) {
        sb_tsv_from_hstring(aumid, snap->bundle, sizeof(snap->bundle));
        WindowsDeleteString(aumid);
    }
    if (snap->bundle[0]) sb_media_app_from_aumid(snap->bundle, snap->app, sizeof(snap->app));

    SbMediaPlaybackInfo *info = NULL;
    if (SUCCEEDED(session->vtbl->GetPlaybackInfo(session, &info)) && info) {
        int32_t status = 0;
        if (SUCCEEDED(info->vtbl->get_PlaybackStatus(info, &status))) {
            snprintf(snap->status, sizeof(snap->status), "%s", sb_media_status_word(status));
        }
        SbWinrtDoubleRef *rate_ref = NULL;
        if (SUCCEEDED(info->vtbl->get_PlaybackRate(info, &rate_ref)) && rate_ref) {
            double rate = 0.0;
            if (SUCCEEDED(rate_ref->vtbl->get_Value(rate_ref, &rate))) {
                snap->rate_x1000 = sb_media_rate_x1000(rate);
            }
            sb_winrt_release(rate_ref);
        }
        sb_winrt_release(info);
    }
    sb_media_timeline_fill(session, snap);
    sb_media_props_fill(session, snap);
    return true;
}

// A read-only snapshot from the system's current media session; false means no session.
static bool sb_media_winrt_snapshot(SbMediaSnap *snap) {
    SbRo ro;
    if (FAILED(sb_ro_enter(&ro))) return false;
    bool ok = false;
    SbMediaManager *manager = NULL;
    if (sb_media_manager_open(&manager, SB_MEDIA_WAIT_MS)) {
        SbMediaSession *session = NULL;
        if (SUCCEEDED(manager->vtbl->GetCurrentSession(manager, &session)) && session) {
            ok = sb_media_session_snapshot(session, snap);
            sb_winrt_release(session);
        }
        sb_winrt_release(manager);
    }
    sb_ro_leave(&ro);
    return ok;
}

static size_t sb_media_row(char *out, size_t cap, const SbMediaSnap *snap) {
    return sb_media_format_row(out, cap, snap->status, snap->app, snap->bundle,
                               snap->title, snap->artist, snap->album,
                               snap->pos_ms, snap->dur_ms, snap->rate_x1000);
}

// ----------------------------------------------------------------------------
// Transport: WinRT Try*Async first so play and pause stay distinct; media keys are a fallback
// only when there is no session (or for toggle/skip, whose key is unambiguous).
// ----------------------------------------------------------------------------
static int sb_send_media_key(WORD vk) {
    INPUT in[2];
    memset(in, 0, sizeof(in));
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = vk;
    in[0].ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
    return SendInput(2u, in, (int)sizeof(INPUT)) == 2u ? 1 : 0;
}

// The transport call has five observable outcomes. Only a call that never started, or a completed
// rejection, can safely be repeated with a media key; a started-but-unconfirmed operation may still
// be applied by the app and must not be duplicated.
typedef enum {
    SB_MEDIA_COMMAND_NOT_STARTED = 0,
    SB_MEDIA_COMMAND_CONFIRMED = 1,
    SB_MEDIA_COMMAND_REJECTED = 2,
    SB_MEDIA_COMMAND_TIMED_OUT = 3,
    SB_MEDIA_COMMAND_UNCONFIRMED = 4,
} SbMediaCommandResult;

static SbMediaCommandResult sb_media_winrt_command(uint64_t cmd, bool *had_session) {
    *had_session = false;
    SbRo ro;
    if (FAILED(sb_ro_enter(&ro))) return SB_MEDIA_COMMAND_NOT_STARTED;
    SbMediaCommandResult result = SB_MEDIA_COMMAND_NOT_STARTED;
    SbMediaManager *manager = NULL;
    if (sb_media_manager_open(&manager, SB_MEDIA_COMMAND_WAIT_MS)) {
        SbMediaSession *session = NULL;
        if (SUCCEEDED(manager->vtbl->GetCurrentSession(manager, &session)) && session) {
            *had_session = true;
            SbWinrtAsync *op = NULL;
            HRESULT hr = E_FAIL;
            switch (cmd) {
                case 1u: hr = session->vtbl->TryTogglePlayPauseAsync(session, &op); break;
                case 2u: hr = session->vtbl->TryPlayAsync(session, &op); break;
                case 3u: hr = session->vtbl->TryPauseAsync(session, &op); break;
                case 4u: hr = session->vtbl->TrySkipNextAsync(session, &op); break;
                case 5u: hr = session->vtbl->TrySkipPreviousAsync(session, &op); break;
                default: break;
            }
            if (SUCCEEDED(hr) && op) {
                HRESULT wait = sb_winrt_wait(op, SB_MEDIA_COMMAND_WAIT_MS);
                if (wait == HRESULT_FROM_WIN32(ERROR_TIMEOUT)) {
                    result = SB_MEDIA_COMMAND_TIMED_OUT;
                } else if (FAILED(wait)) {
                    result = SB_MEDIA_COMMAND_UNCONFIRMED;
                } else {
                    bool accepted = false;
                    HRESULT got = op->vtbl->GetResults(op, (void *)&accepted);
                    result = SUCCEEDED(got) && accepted ? SB_MEDIA_COMMAND_CONFIRMED : SB_MEDIA_COMMAND_REJECTED;
                }
                sb_winrt_release(op);
            }
            sb_winrt_release(session);
        }
        sb_winrt_release(manager);
    }
    sb_ro_leave(&ro);
    return result;
}

static WORD sb_media_command_key(uint64_t cmd) {
    if (cmd == 4u) return VK_MEDIA_NEXT_TRACK;
    if (cmd == 5u) return VK_MEDIA_PREV_TRACK;
    return VK_MEDIA_PLAY_PAUSE;
}

// A command that was never issued, or whose operation completed as rejected, may safely use the
// media-key fallback. A confirmed, timed-out (already cancelled) or otherwise unconfirmed operation
// must not send a second key.
static bool sb_media_command_fallback(SbMediaCommandResult result, bool had_session, uint64_t cmd) {
    if (result == SB_MEDIA_COMMAND_CONFIRMED || result == SB_MEDIA_COMMAND_TIMED_OUT ||
        result == SB_MEDIA_COMMAND_UNCONFIRMED) {
        return false;
    }
    // An explicit play/pause must not degrade to a blind toggle while a session exists.
    return !had_session || cmd == 1u || cmd == 4u || cmd == 5u;
}

static void sb_media_queue_push_locked(SbMediaJob *job) {
    job->next = NULL;
    if (g_media_tail) g_media_tail->next = job;
    else g_media_head = job;
    g_media_tail = job;
}

// Coalesce only a refresh at the tail of the queue: no command follows it, so moving its sequence
// cannot reorder a transport command. A refresh before a command is left untouched.
static bool sb_media_queue_coalesce_refresh_locked(uint64_t host, uint64_t seq) {
    if (!g_media_tail || g_media_tail->kind != SB_MEDIA_JOB_REFRESH) return false;
    g_media_tail->host = host;
    g_media_tail->seq = seq;
    return true;
}

static bool sb_media_queue_refresh(uint64_t host) {
    SbMediaJob *job = (SbMediaJob *)calloc(1u, sizeof(*job));
    if (!job) return false;
    job->kind = SB_MEDIA_JOB_REFRESH;
    job->host = host;
    bool coalesced = false;
    AcquireSRWLockExclusive(&g_media_lock);
    job->seq = ++g_media_seq;
    coalesced = sb_media_queue_coalesce_refresh_locked(host, job->seq);
    if (!coalesced) sb_media_queue_push_locked(job);
    (void)WakeConditionVariable(&g_media_work);
    ReleaseSRWLockExclusive(&g_media_lock);
    if (coalesced) free(job);
    return true;
}

static bool sb_media_queue_command(uint64_t host, uint64_t cmd) {
    SbMediaJob *job = (SbMediaJob *)calloc(1u, sizeof(*job));
    if (!job) return false;
    job->kind = SB_MEDIA_JOB_COMMAND;
    job->host = host;
    job->cmd = cmd;
    AcquireSRWLockExclusive(&g_media_lock);
    sb_media_queue_push_locked(job);
    (void)WakeConditionVariable(&g_media_work);
    ReleaseSRWLockExclusive(&g_media_lock);
    return true;
}

static bool sb_media_refresh_current(uint64_t seq) {
    AcquireSRWLockExclusive(&g_media_lock);
    bool current = seq == g_media_seq;
    ReleaseSRWLockExclusive(&g_media_lock);
    return current;
}

static bool sb_media_worker_refresh(SbMediaJob *job) {
    // A request that arrived while this job was queued already has a newer sequence; skip the
    // expensive WinRT snapshot and let the newer refresh report the state.
    if (!sb_media_refresh_current(job->seq)) return false;
    SbMediaSnap snap;
    sb_media_snap_stopped(&snap);
    (void)sb_media_winrt_snapshot(&snap);
    char row[SB_MEDIA_TSV_CAP];
    row[0] = 0;
    (void)sb_media_row(row, sizeof(row), &snap);
    if (row[0] == 0) snprintf(row, sizeof(row), "NOW\tstopped\t\t\t\t\t\t0\t0\t\n");
    bool stored = sb_media_store(job->seq, row);
    if (stored && job->host != 0u) {
        (void)blood_ui_post_event(job->host, SB_EV_MENU, 0u, SB_MENU_MEDIA_READY, 0);
    }
    return stored;
}

static void sb_media_worker_command(SbMediaJob *job) {
    bool had_session = false;
    SbMediaCommandResult result = sb_media_winrt_command(job->cmd, &had_session);
    if (sb_media_command_fallback(result, had_session, job->cmd)) {
        (void)sb_send_media_key(sb_media_command_key(job->cmd));
    }
    // Refresh only after transport finishes. Adjacent pending snapshots coalesce.
    (void)sb_media_queue_refresh(job->host);
}

static DWORD WINAPI sb_media_worker_thread(LPVOID param);

static BOOL CALLBACK sb_media_worker_init(PINIT_ONCE once, PVOID param, PVOID *context) {
    (void)once;
    (void)param;
    (void)context;
    HANDLE thread = CreateThread(NULL, 0u, sb_media_worker_thread, NULL, 0u, NULL);
    if (!thread) return FALSE;
    CloseHandle(thread);
    return TRUE;
}

static bool sb_media_worker_ensure(void) {
    return InitOnceExecuteOnce(&g_media_worker_once, sb_media_worker_init, NULL, NULL) != FALSE;
}

static DWORD WINAPI sb_media_worker_thread(LPVOID param) {
    (void)param;
    for (;;) {
        AcquireSRWLockExclusive(&g_media_lock);
        while (g_media_head == NULL) {
            (void)SleepConditionVariableSRW(&g_media_work, &g_media_lock, INFINITE, 0u);
        }
        SbMediaJob *job = g_media_head;
        g_media_head = job->next;
        if (g_media_head == NULL) g_media_tail = NULL;
        ReleaseSRWLockExclusive(&g_media_lock);

        if (job->kind == SB_MEDIA_JOB_REFRESH) {
            (void)sb_media_worker_refresh(job);
        } else {
            sb_media_worker_command(job);
        }
        free(job);
    }
    return 0u;
}

uint64_t switchblade_mac_media_request(uint64_t host, const uint8_t *art_dir, uint64_t art_dir_len) {
    (void)art_dir;
    (void)art_dir_len;
    if (!sb_shell_live(host)) return 0u;
    if (!sb_media_worker_ensure()) return 0u;
    return sb_media_queue_refresh(host) ? 1u : 0u;
}

uint64_t switchblade_mac_media_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    uint64_t out = 0u;
    AcquireSRWLockExclusive(&g_media_lock);
    size_t len = g_media_len;
    if (len > (size_t)cap) {
        len = (size_t)cap;
        while (len > 0u && ((unsigned char)g_media_tsv[len] & 0xC0u) == 0x80u) len--;
    }
    if (len > 0u) memcpy(buf, g_media_tsv, len);
    g_media_len = 0u;
    ReleaseSRWLockExclusive(&g_media_lock);
    out = (uint64_t)len;
    return out;
}

uint64_t switchblade_mac_media_command(uint64_t host, uint64_t cmd) {
    if (!sb_shell_live(host) || cmd < 1u || cmd > 5u) return 0u;
    if (!sb_media_worker_ensure()) return 0u;
    return sb_media_queue_command(host, cmd) ? SB_MEDIA_COMMAND_QUEUED : 0u;
}
