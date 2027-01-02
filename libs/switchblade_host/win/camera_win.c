// Native Windows Camera Mirror backend: Media Foundation device enumeration, live BGRA SourceReader
// preview on libs/ui external texture slot 1, device switching, and PNG snapshots (disk + clipboard).
//
// The renderer never sees Media Foundation types. A worker publishes completed top-down BGRA frames
// into a small buffer pool; switchblade_mac_sync_frame (panel_win.c, UI thread) hands the newest
// pending frame to blood_ui_upload_external_pixels and keeps it as the last frame for snapshots.
//
// Headless/demo proofs and the tests in tests/camera_win.c use a deterministic synthesized preview:
// a host with no HWND (or host 0, or SWITCHBLADE_HEADLESS) never initializes Media Foundation or
// touches a real camera. Windows has no TCC prompt; the per-user Privacy > Camera toggle is read
// from the registry and reported as Denied, whose primer opens ms-settings:privacy-webcam.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <aclapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "switchblade_abi.h"
#include "../../ui/ui_host_abi.h"
#include "camera_win_util.h"

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern uint64_t blood_ui_upload_external_pixels(
    uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len,
    uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order
);
extern uint64_t blood_ui_clear_external_texture(uint64_t host, uint64_t slot);
extern void *ui_win_hwnd_for_host(uint64_t host);
extern uint64_t switchblade_mac_write_clipboard_image(uint64_t host, const uint8_t *path, uint64_t path_len);
extern uint64_t switchblade_mac_open_camera_settings(void);

#define SBCAM_EXTERNAL_SLOT SWITCHBLADE_CAMERA_EXTERNAL_SLOT
#define SBCAM_PATH_MAX      1024u
#define SBCAM_MAX_DIM       8192u
#define SBCAM_STOP_WAIT_MS  400u
#define SBCAM_STOP_WAIT_STARTING_MS 1500u
#define SBCAM_PRIVACY_KEY   L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\webcam"

typedef struct {
    uint8_t *p;
    size_t cap;
    uint32_t w;
    uint32_t h;
    uint32_t stride;
} CameraFrame;

typedef struct {
    uint64_t epoch;
    int index;
    uint64_t host;
    HANDLE stop;
    HANDLE prev_thread;
} CameraJob;

typedef struct {
    CRITICAL_SECTION lock;
    bool ready;
    uint64_t epoch;
    bool active;
    uint32_t status;
    int device_idx;
    int device_count;
    wchar_t device_name[SBCAM_DEVICE_NAME_MAX];
    CameraFrame pending;
    CameraFrame last;
    CameraFrame spare;
    HANDLE thread;
    HANDLE stop;
    HANDLE retiring;
} CameraState;

static CameraState g_cam;
static INIT_ONCE g_cam_once = INIT_ONCE_STATIC_INIT;
typedef HRESULT (STDAPICALLTYPE *SbMfStartupFn)(ULONG, DWORD);
typedef HRESULT (STDAPICALLTYPE *SbMfShutdownFn)(void);
typedef HRESULT (STDAPICALLTYPE *SbMfCreateAttributesFn)(IMFAttributes **, UINT32);
typedef HRESULT (STDAPICALLTYPE *SbMfCreateMediaTypeFn)(IMFMediaType **);
typedef HRESULT (STDAPICALLTYPE *SbMfGetStrideFn)(DWORD, DWORD, LONG *);
typedef HRESULT (STDAPICALLTYPE *SbMfEnumDeviceSourcesFn)(IMFAttributes *, IMFActivate ***, UINT32 *);
typedef HRESULT (STDAPICALLTYPE *SbMfCreateSourceReaderFn)(IMFMediaSource *, IMFAttributes *, IMFSourceReader **);

typedef struct {
    bool tried;
    bool loaded;
    SbMfStartupFn startup;
    SbMfShutdownFn shutdown;
    SbMfCreateAttributesFn create_attrs;
    SbMfCreateMediaTypeFn create_media_type;
    SbMfGetStrideFn get_stride;
    SbMfEnumDeviceSourcesFn enum_sources;
    SbMfCreateSourceReaderFn create_reader;
} CameraMfApi;

static SRWLOCK g_mf_lock = SRWLOCK_INIT;
static CameraMfApi g_mf;
static uint32_t g_mf_refs = 0u;

typedef struct {
    bool uninit;
} CameraCom;

static BOOL CALLBACK camera_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_cam.lock);
    g_cam.ready = true;
    return TRUE;
}

static CameraState *camera_state(void) {
    (void)InitOnceExecuteOnce(&g_cam_once, camera_once_cb, NULL, NULL);
    return g_cam.ready ? &g_cam : NULL;
}

// Lazily resolve Media Foundation from System32 so mfplat.dll, mf.dll and mfreadwrite.dll are not
// mapped until the user actually opens or enumerates Camera. Keep module handles mapped after first
// use to avoid racing internal MF threadpool callbacks; balance MFStartup/MFShutdown via g_mf_refs.
static bool camera_mf_load_locked(void) {
    if (g_mf.tried) return g_mf.loaded;
    g_mf.tried = true;
    HMODULE mfplat = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE mf = LoadLibraryExW(L"mf.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE mfrw = LoadLibraryExW(L"mfreadwrite.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mfplat || !mf || !mfrw) {
        if (mfrw) FreeLibrary(mfrw);
        if (mf) FreeLibrary(mf);
        if (mfplat) FreeLibrary(mfplat);
        return false;
    }
    g_mf.startup = (SbMfStartupFn)(void *)GetProcAddress(mfplat, "MFStartup");
    g_mf.shutdown = (SbMfShutdownFn)(void *)GetProcAddress(mfplat, "MFShutdown");
    g_mf.create_attrs = (SbMfCreateAttributesFn)(void *)GetProcAddress(mfplat, "MFCreateAttributes");
    g_mf.create_media_type = (SbMfCreateMediaTypeFn)(void *)GetProcAddress(mfplat, "MFCreateMediaType");
    g_mf.get_stride = (SbMfGetStrideFn)(void *)GetProcAddress(mfplat, "MFGetStrideForBitmapInfoHeader");
    g_mf.enum_sources = (SbMfEnumDeviceSourcesFn)(void *)GetProcAddress(mf, "MFEnumDeviceSources");
    g_mf.create_reader = (SbMfCreateSourceReaderFn)(void *)GetProcAddress(mfrw, "MFCreateSourceReaderFromMediaSource");
    if (!g_mf.startup || !g_mf.shutdown || !g_mf.create_attrs ||
        !g_mf.create_media_type || !g_mf.enum_sources || !g_mf.create_reader) {
        memset(&g_mf, 0, sizeof(g_mf));
        g_mf.tried = true;
        FreeLibrary(mfrw);
        FreeLibrary(mf);
        FreeLibrary(mfplat);
        return false;
    }
    g_mf.loaded = true;
    return true;
}

static bool camera_mf_acquire(void) {
    bool ok = false;
    AcquireSRWLockExclusive(&g_mf_lock);
    if (g_mf_refs > 0u) {
        if (g_mf_refs < UINT32_MAX) {
            g_mf_refs++;
            ok = true;
        }
    } else if (camera_mf_load_locked() && SUCCEEDED(g_mf.startup(MF_VERSION, MFSTARTUP_LITE))) {
        g_mf_refs = 1u;
        ok = true;
    }
    ReleaseSRWLockExclusive(&g_mf_lock);
    return ok;
}

static void camera_mf_release(void) {
    AcquireSRWLockExclusive(&g_mf_lock);
    if (g_mf_refs > 0u) {
        g_mf_refs--;
        if (g_mf_refs == 0u && g_mf.shutdown) {
            (void)g_mf.shutdown();
        }
    }
    ReleaseSRWLockExclusive(&g_mf_lock);
}

static CameraCom camera_com_enter(DWORD model) {
    CameraCom c = { false };
    HRESULT hr = CoInitializeEx(NULL, model);
    c.uninit = (hr == S_OK);
    return c;
}

static void camera_com_leave(CameraCom c) {
    if (c.uninit) CoUninitialize();
}

static bool camera_headless(uint64_t host) {
    wchar_t v[16];
    DWORD n = GetEnvironmentVariableW(L"SWITCHBLADE_HEADLESS", v, (DWORD)(sizeof(v) / sizeof(v[0])));
    if (n > 0u && n < (DWORD)(sizeof(v) / sizeof(v[0])) && v[0] != 0 && wcscmp(v, L"0") != 0) return true;
    if (host == 0u) return true;
    return ui_win_hwnd_for_host(host) == NULL;
}

static void camera_wstr_copy(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!src) return;
    size_t n = wcslen(src);
    if (n >= cap) n = cap - 1u;
    wmemcpy(dst, src, n);
    dst[n] = 0;
}

static bool camera_read_reg_dword(HKEY root, const wchar_t *subkey, const wchar_t *value, DWORD *out) {
    if (!out) return false;
    DWORD v = 0u;
    DWORD sz = (DWORD)sizeof(v);
    if (RegGetValueW(root, subkey, value, RRF_RT_REG_DWORD, NULL, &v, &sz) != ERROR_SUCCESS) return false;
    *out = v;
    return true;
}

static bool camera_read_reg_string(
    HKEY root, const wchar_t *subkey, const wchar_t *value,
    wchar_t *out, DWORD out_chars
) {
    if (!out || out_chars < 2u) return false;
    DWORD sz = out_chars * (DWORD)sizeof(wchar_t);
    if (RegGetValueW(root, subkey, value, RRF_RT_REG_SZ, NULL, out, &sz) != ERROR_SUCCESS) return false;
    out[out_chars - 1u] = 0;
    return true;
}

static int camera_policy_decision(void) {
    static const wchar_t *const policy_key = L"Software\\Policies\\Microsoft\\Windows\\AppPrivacy";
    DWORD v = 0u;
    if (camera_read_reg_dword(HKEY_LOCAL_MACHINE, policy_key, L"LetAppsAccessCamera", &v)) {
        int d = sbcam_privacy_policy_decision(v);
        if (d != SBCAM_PRIVACY_USER_CONTROL) return d;
    }
    if (camera_read_reg_dword(HKEY_CURRENT_USER, policy_key, L"LetAppsAccessCamera", &v)) {
        int d = sbcam_privacy_policy_decision(v);
        if (d != SBCAM_PRIVACY_USER_CONTROL) return d;
    }
    return SBCAM_PRIVACY_USER_CONTROL;
}

static bool camera_read_nonpackaged_app_value(wchar_t *out, DWORD out_chars) {
    if (!out || out_chars < 2u) return false;
    wchar_t exe[SBCAM_PATH_MAX];
    DWORD n = GetModuleFileNameW(NULL, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
    if (n == 0u || n >= (DWORD)(sizeof(exe) / sizeof(exe[0]))) return false;
    for (DWORD i = 0u; i < n; i++) {
        if (exe[i] == L'\\' || exe[i] == L'/') exe[i] = L'#';
    }
    wchar_t key[SBCAM_PATH_MAX + 128u];
    if (swprintf(key, sizeof(key) / sizeof(key[0]), L"%ls\\NonPackaged\\%ls", SBCAM_PRIVACY_KEY, exe) < 0) {
        return false;
    }
    return camera_read_reg_string(HKEY_CURRENT_USER, key, L"Value", out, out_chars);
}

// True only when Windows policy and the global, desktop-app (NonPackaged), and per-app
// Privacy > Camera toggles all permit capture. A force-allow policy wins over user toggles;
// a force-deny policy always wins. Missing settings mean the Windows default (allowed).
bool switchblade_win_camera_privacy_allows(void) {
    int decision = camera_policy_decision();
    if (decision != SBCAM_PRIVACY_USER_CONTROL) {
        return sbcam_privacy_allows(decision, NULL, NULL, NULL);
    }
    wchar_t global_val[16];
    wchar_t np_val[16];
    wchar_t app_val[16];
    bool has_global = camera_read_reg_string(HKEY_CURRENT_USER, SBCAM_PRIVACY_KEY, L"Value", global_val, 16u);
    bool has_np = camera_read_reg_string(
        HKEY_CURRENT_USER, SBCAM_PRIVACY_KEY L"\\NonPackaged", L"Value", np_val, 16u);
    bool has_app = camera_read_nonpackaged_app_value(app_val, 16u);
    return sbcam_privacy_allows(
        decision,
        has_global ? global_val : NULL,
        has_np ? np_val : NULL,
        has_app ? app_val : NULL
    );
}

static wchar_t *camera_wide_from_utf8(const uint8_t *s, uint64_t n) {
    if (!s || n == 0u || n > 0x7fffffffu) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, w, need) != need) {
        free(w);
        return NULL;
    }
    w[need] = 0;
    return w;
}

static uint64_t camera_utf8_out(const wchar_t *src, size_t src_len, uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    out[0] = 0;
    if (!src || src_len == 0u) return 0u;
    int need = WideCharToMultiByte(CP_UTF8, 0, src, (int)src_len, NULL, 0, NULL, NULL);
    if (need <= 0) return 0u;
    size_t n = (size_t)need;
    if (n >= (size_t)cap) n = (size_t)cap - 1u;
    int wrote = WideCharToMultiByte(CP_UTF8, 0, src, (int)src_len, (char *)out, (int)n, NULL, NULL);
    if (wrote < 0) wrote = 0;
    out[wrote] = 0;
    return (uint64_t)wrote;
}

static bool camera_frame_reserve(CameraFrame *f, size_t need) {
    if (!f || need == 0u) return false;
    if (f->p && f->cap >= need) return true;
    uint8_t *p = (uint8_t *)realloc(f->p, need);
    if (!p) return false;
    f->p = p;
    f->cap = need;
    return true;
}

static void camera_frame_free(CameraFrame *f) {
    if (!f) return;
    free(f->p);
    memset(f, 0, sizeof(*f));
}

static void camera_clear_frames_locked(CameraState *s) {
    camera_frame_free(&s->pending);
    camera_frame_free(&s->last);
    camera_frame_free(&s->spare);
}

static CameraFrame camera_take_spare(void) {
    CameraFrame f = { 0 };
    CameraState *s = camera_state();
    if (!s) return f;
    EnterCriticalSection(&s->lock);
    f = s->spare;
    memset(&s->spare, 0, sizeof(s->spare));
    LeaveCriticalSection(&s->lock);
    return f;
}

static void camera_return_spare(CameraFrame f) {
    CameraState *s = camera_state();
    if (!s) {
        camera_frame_free(&f);
        return;
    }
    EnterCriticalSection(&s->lock);
    if (s->spare.p) {
        camera_frame_free(&f);
    } else {
        s->spare = f;
    }
    LeaveCriticalSection(&s->lock);
}

static bool camera_enum_activates(
    IMFActivate ***out_devs, UINT32 *out_count,
    wchar_t names[][SBCAM_DEVICE_NAME_MAX], int *out_names
) {
    if (out_devs) *out_devs = NULL;
    if (out_count) *out_count = 0u;
    if (out_names) *out_names = 0;
    if (!camera_mf_acquire()) return false;

    CameraCom com = camera_com_enter(COINIT_APARTMENTTHREADED);
    IMFAttributes *attrs = NULL;
    IMFActivate **devs = NULL;
    UINT32 count = 0u;
    bool ok = false;
    if (SUCCEEDED(g_mf.create_attrs(&attrs, 1u)) && attrs) {
        if (SUCCEEDED(attrs->lpVtbl->SetGUID(
                attrs, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) &&
            SUCCEEDED(g_mf.enum_sources(attrs, &devs, &count))) {
            ok = true;
        }
    }
    int kept = 0;
    if (ok && names && out_names) {
        for (UINT32 i = 0u; i < count && kept < SBCAM_MAX_DEVICES; i++) {
            names[kept][0] = 0;
            if (devs && devs[i]) {
                WCHAR *fn = NULL;
                UINT32 fn_len = 0u;
                if (SUCCEEDED(devs[i]->lpVtbl->GetAllocatedString(
                        devs[i], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &fn, &fn_len)) && fn && fn_len > 0u) {
                    size_t n = (size_t)fn_len;
                    if (n >= SBCAM_DEVICE_NAME_MAX) n = SBCAM_DEVICE_NAME_MAX - 1u;
                    wmemcpy(names[kept], fn, n);
                    names[kept][n] = 0;
                }
                CoTaskMemFree(fn);
            }
            if (names[kept][0] == 0) {
                (void)swprintf(names[kept], SBCAM_DEVICE_NAME_MAX, L"Camera %u", (unsigned)(kept + 1));
            }
            kept++;
        }
    }
    if (out_devs && out_count) {
        *out_devs = devs;
        *out_count = count;
        devs = NULL;
    }
    if (devs) {
        for (UINT32 i = 0u; i < count; i++) {
            if (devs[i]) devs[i]->lpVtbl->Release(devs[i]);
        }
        CoTaskMemFree(devs);
    }
    if (attrs) attrs->lpVtbl->Release(attrs);
    camera_com_leave(com);
    // Callers that keep out_devs (camera_worker) hold their own camera_mf_acquire() ref.
    camera_mf_release();
    if (out_names) *out_names = kept;
    return ok;
}

static bool camera_list_devices(wchar_t names[][SBCAM_DEVICE_NAME_MAX], int *count) {
    return camera_enum_activates(NULL, NULL, names, count) && *count > 0;
}

static void camera_publish_status(uint64_t epoch, uint32_t status) {
    CameraState *s = camera_state();
    if (!s) return;
    EnterCriticalSection(&s->lock);
    if (s->epoch == epoch && s->active) s->status = status;
    LeaveCriticalSection(&s->lock);
}

static uint32_t camera_fail_start(uint64_t epoch, uint32_t status) {
    CameraState *s = camera_state();
    if (s) {
        EnterCriticalSection(&s->lock);
        if (s->epoch == epoch) {
            s->status = status;
            s->active = false;
        }
        LeaveCriticalSection(&s->lock);
    }
    return status;
}

static void camera_set_device(uint64_t epoch, const wchar_t names[][SBCAM_DEVICE_NAME_MAX], int count, int idx) {
    CameraState *s = camera_state();
    if (!s || !names || count <= 0) return;
    wchar_t label[SBCAM_DEVICE_NAME_MAX] = { 0 };
    sbcam_unique_label(names, count, idx, label, SBCAM_DEVICE_NAME_MAX);
    EnterCriticalSection(&s->lock);
    if (s->epoch == epoch && s->active) {
        wmemcpy(s->device_name, label, SBCAM_DEVICE_NAME_MAX);
        s->device_name[SBCAM_DEVICE_NAME_MAX - 1u] = 0;
        s->device_idx = idx;
        s->device_count = count;
    }
    LeaveCriticalSection(&s->lock);
}

static bool camera_fill_preview(CameraFrame *f, int idx) {
    const uint32_t w = SBCAM_PREVIEW_W;
    const uint32_t h = SBCAM_PREVIEW_H;
    const uint32_t stride = w * 4u;
    size_t need = 0u;
    if (!sbcam_frame_size(w, h, stride, &need) || !camera_frame_reserve(f, need)) return false;
    const float tint_r = (idx % 2 == 0) ? 1.00f : 1.06f;
    const float tint_b = (idx % 2 == 0) ? 1.08f : 0.98f;
    for (uint32_t y = 0u; y < h; y++) {
        const float ny = (float)y / (float)(h - 1u);
        uint8_t *row = f->p + (size_t)y * stride;
        for (uint32_t x = 0u; x < w; x++) {
            const float nx = (float)x / (float)(w - 1u);
            const float dx = (nx - 0.5f) * 1.77f;
            const float dy = ny - 0.44f;
            const float r2 = dx * dx + dy * dy;
            const float glow = expf(-r2 * 2.3f);
            const float head = expf(-((dx * dx) + (ny - 0.38f) * (ny - 0.38f)) * 42.0f);
            const float shoulder = expf(-((dx * dx * 0.35f) + (ny - 0.88f) * (ny - 0.88f)) * 12.0f);
            float luma = 20.0f + glow * 38.0f + head * 26.0f + shoulder * 20.0f;
            if (x == w / 3u || x == (w * 2u) / 3u || y == h / 3u || y == (h * 2u) / 3u) luma += 10.0f;
            row[x * 4u + 0u] = (uint8_t)fminf(255.0f, luma * tint_b);
            row[x * 4u + 1u] = (uint8_t)fminf(255.0f, luma * 1.02f);
            row[x * 4u + 2u] = (uint8_t)fminf(255.0f, luma * tint_r);
            row[x * 4u + 3u] = 255u;
        }
    }
    f->w = w;
    f->h = h;
    f->stride = stride;
    return true;
}

static bool camera_publish_frame(CameraFrame *f, uint64_t epoch, uint64_t host, CameraFrame *recycled) {
    CameraState *s = camera_state();
    if (recycled) memset(recycled, 0, sizeof(*recycled));
    if (!s || !f || !f->p) return false;
    bool published = false;
    EnterCriticalSection(&s->lock);
    if (s->epoch == epoch && s->active) {
        if (recycled) *recycled = s->pending;
        s->pending = *f;
        memset(f, 0, sizeof(*f));
        s->status = SBCAM_STATUS_LIVE;
        published = true;
    }
    LeaveCriticalSection(&s->lock);
    if (published && host != 0u) {
        (void)blood_ui_post_event(host, SWITCHBLADE_EV_TICK, 0u, SWITCHBLADE_TICK_CAMERA_FRAME, 0);
    }
    return published;
}

static bool camera_refresh_format(IMFSourceReader *reader, uint32_t *w, uint32_t *h, uint32_t *stride, bool *bottom_up) {
    IMFMediaType *mt = NULL;
    HRESULT hr = reader->lpVtbl->GetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &mt);
    if (FAILED(hr) || !mt) return false;
    UINT32 uw = 0u, uh = 0u;
    UINT64 packed_size = 0u;
    bool ok = SUCCEEDED(mt->lpVtbl->GetUINT64(mt, &MF_MT_FRAME_SIZE, &packed_size));
    if (ok) {
        uw = (UINT32)(packed_size >> 32);
        uh = (UINT32)(packed_size & 0xffffffffu);
        ok = uw > 0u && uh > 0u && uw <= SBCAM_MAX_DIM && uh <= SBCAM_MAX_DIM;
    }
    if (ok) {
        UINT32 ds = 0u;
        bool has_stride = SUCCEEDED(mt->lpVtbl->GetUINT32(mt, &MF_MT_DEFAULT_STRIDE, &ds));
        LONG fallback = -(LONG)(uw * 4u);
        if (!has_stride) {
            GUID subtype = MFVideoFormat_RGB32;
            (void)mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE, &subtype);
            LONG calc = 0;
            if (g_mf.get_stride && SUCCEEDED(g_mf.get_stride(subtype.Data1, uw, &calc)) && calc != 0) {
                fallback = calc;
            }
        }
        uint32_t abs_stride = 0u;
        bool is_bottom_up = false;
        ok = sbcam_resolve_rgb32_stride(uw, has_stride, ds, (int32_t)fallback, &abs_stride, &is_bottom_up);
        if (ok) {
            *w = uw;
            *h = uh;
            *stride = abs_stride;
            *bottom_up = is_bottom_up;
        }
    }
    mt->lpVtbl->Release(mt);
    return ok;
}

static bool camera_stop_requested(const CameraJob *job) {
    return !job || !job->stop || WaitForSingleObject(job->stop, 0u) == WAIT_OBJECT_0;
}

static DWORD WINAPI camera_worker(LPVOID param) {
    CameraJob *job = (CameraJob *)param;
    if (!job) return 0u;
    CameraCom com = camera_com_enter(COINIT_MULTITHREADED);
    CameraFrame work = { 0 };
    IMFActivate **devs = NULL;
    UINT32 dev_count = 0u;
    IMFAttributes *attrs = NULL;
    IMFSourceReader *reader = NULL;
    uint32_t w = 0u, h = 0u, stride = 0u;
    bool bottom_up = false;
    uint32_t failure = SBCAM_STATUS_NO_CAMERA;
    bool stopped = false;

    if (job->prev_thread) {
        HANDLE waits[2] = { job->stop, job->prev_thread };
        DWORD wr = WaitForMultipleObjects(2u, waits, FALSE, 10000u);
        if (wr == WAIT_OBJECT_0) {
            stopped = true;
            CameraState *s = camera_state();
            if (s) {
                EnterCriticalSection(&s->lock);
                if (!s->retiring) { s->retiring = job->prev_thread; job->prev_thread = NULL; }
                LeaveCriticalSection(&s->lock);
            }
        }
        if (job->prev_thread) {
            CloseHandle(job->prev_thread);
            job->prev_thread = NULL;
        }
    }

    bool mf_held = !stopped && !camera_stop_requested(job) && camera_mf_acquire();
    if (mf_held && !camera_stop_requested(job)) {
        wchar_t names[SBCAM_MAX_DEVICES][SBCAM_DEVICE_NAME_MAX];
        int name_count = 0;
        if (camera_enum_activates(&devs, &dev_count, names, &name_count) &&
            dev_count > 0u && !camera_stop_requested(job)) {
            int pick = job->index % (int)dev_count;
            if (pick < 0) pick += (int)dev_count;
            camera_set_device(job->epoch, names, name_count, pick);
            if (SUCCEEDED(g_mf.create_attrs(&attrs, 2u)) && attrs) {
                if (FAILED(attrs->lpVtbl->SetUINT32(
                        attrs, &MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE))) {
                    (void)attrs->lpVtbl->SetUINT32(attrs, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
                }
            }
            IMFMediaSource *source = NULL;
            HRESULT hr = E_FAIL;
            if (!camera_stop_requested(job)) {
                hr = devs[pick]->lpVtbl->ActivateObject(
                    devs[pick], &IID_IMFMediaSource, (void **)&source);
                hr = (HRESULT)sbcam_open_hresult((int32_t)hr, source != NULL);
                if (SUCCEEDED(hr)) {
                    hr = g_mf.create_reader(source, attrs, &reader);
                    source->lpVtbl->Release(source);
                    hr = (HRESULT)sbcam_open_hresult((int32_t)hr, reader != NULL);
                }
            }
            if (!camera_stop_requested(job) && SUCCEEDED(hr) && reader) {
                (void)reader->lpVtbl->SetStreamSelection(reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
                (void)reader->lpVtbl->SetStreamSelection(reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
                IMFMediaType *mt = NULL;
                if (SUCCEEDED(g_mf.create_media_type(&mt)) && mt) {
                    (void)mt->lpVtbl->SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
                    (void)mt->lpVtbl->SetGUID(mt, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
                    hr = reader->lpVtbl->SetCurrentMediaType(
                        reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt);
                    mt->lpVtbl->Release(mt);
                } else {
                    hr = E_OUTOFMEMORY;
                }
                if (!camera_stop_requested(job) && SUCCEEDED(hr) &&
                    camera_refresh_format(reader, &w, &h, &stride, &bottom_up)) {
                    failure = SBCAM_STATUS_IDLE;
                    while (WaitForSingleObject(job->stop, 0u) != WAIT_OBJECT_0) {
                        DWORD flags = 0u;
                        IMFSample *sample = NULL;
                        hr = reader->lpVtbl->ReadSample(
                            reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0u,
                            NULL, &flags, NULL, &sample);
                        if (WaitForSingleObject(job->stop, 0u) == WAIT_OBJECT_0) {
                            if (sample) sample->lpVtbl->Release(sample);
                            stopped = true;
                            break;
                        }
                        if (FAILED(hr)) {
                            failure = sbcam_failure_status((int32_t)hr);
                            break;
                        }
                        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0u &&
                            !camera_refresh_format(reader, &w, &h, &stride, &bottom_up)) {
                            failure = SBCAM_STATUS_NO_CAMERA;
                            break;
                        }
                        if (!sample) {
                            if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0u) break;
                            continue;
                        }
                        IMFMediaBuffer *buf = NULL;
                        if (SUCCEEDED(sample->lpVtbl->ConvertToContiguousBuffer(sample, &buf)) && buf) {
                            bool copied = false;
                            IMF2DBuffer *buf2d = NULL;
                            if (SUCCEEDED(buf->lpVtbl->QueryInterface(buf, &IID_IMF2DBuffer, (void **)&buf2d)) && buf2d) {
                                BYTE *scanline0 = NULL;
                                LONG pitch = 0;
                                if (SUCCEEDED(buf2d->lpVtbl->Lock2D(buf2d, &scanline0, &pitch)) && scanline0) {
                                    if (camera_frame_reserve(&work, (size_t)w * 4u * h) &&
                                        sbcam_normalize_bgra_scanline0(work.p, work.cap, w * 4u, scanline0, (int32_t)pitch, w, h)) {
                                        copied = true;
                                    }
                                    (void)buf2d->lpVtbl->Unlock2D(buf2d);
                                }
                                buf2d->lpVtbl->Release(buf2d);
                            } else {
                                BYTE *ptr = NULL;
                                DWORD max_len = 0u, cur_len = 0u;
                                if (SUCCEEDED(buf->lpVtbl->Lock(buf, &ptr, &max_len, &cur_len)) && ptr) {
                                    size_t need = 0u;
                                    if (sbcam_frame_size(w, h, stride, &need) && cur_len >= need && max_len >= need &&
                                        camera_frame_reserve(&work, (size_t)w * 4u * h) &&
                                        sbcam_normalize_bgra(work.p, work.cap, w * 4u, ptr, (int32_t)stride, w, h, bottom_up)) {
                                        copied = true;
                                    }
                                    (void)buf->lpVtbl->Unlock(buf);
                                }
                            }
                            if (copied) {
                                work.w = w;
                                work.h = h;
                                work.stride = w * 4u;
                                CameraFrame recycled = { 0 };
                                if (camera_publish_frame(&work, job->epoch, job->host, &recycled)) {
                                    work = recycled;
                                }
                            }
                            buf->lpVtbl->Release(buf);
                        }
                        sample->lpVtbl->Release(sample);
                    }
                } else {
                    failure = sbcam_failure_status((int32_t)hr);
                }
            } else {
                failure = sbcam_failure_status((int32_t)hr);
            }
        }
    }
    if (camera_stop_requested(job)) stopped = true;
    if (!stopped && failure != SBCAM_STATUS_IDLE) camera_publish_status(job->epoch, failure);
    if (reader) reader->lpVtbl->Release(reader);
    if (attrs) attrs->lpVtbl->Release(attrs);
    if (devs) {
        for (UINT32 i = 0u; i < dev_count; i++) {
            if (devs[i]) devs[i]->lpVtbl->Release(devs[i]);
        }
        CoTaskMemFree(devs);
    }
    camera_frame_free(&work);
    if (mf_held) camera_mf_release();
    camera_com_leave(com);
    if (job->stop) CloseHandle(job->stop);
    free(job);
    return 0u;
}

static void camera_stop_stream(uint64_t host, bool clear_texture) {
    CameraState *s = camera_state();
    HANDLE th = NULL;
    HANDLE stop = NULL;
    DWORD wait_ms = SBCAM_STOP_WAIT_MS;
    if (s) {
        EnterCriticalSection(&s->lock);
        if (s->status == SBCAM_STATUS_STARTING) wait_ms = SBCAM_STOP_WAIT_STARTING_MS;
        s->epoch++;
        s->active = false;
        s->status = SBCAM_STATUS_IDLE;
        th = s->thread;
        stop = s->stop;
        s->thread = NULL;
        s->stop = NULL;
        s->device_name[0] = 0;
        camera_clear_frames_locked(s);
        LeaveCriticalSection(&s->lock);
    }
    if (stop) (void)SetEvent(stop);
    if (th) {
        if (WaitForSingleObject(th, wait_ms) == WAIT_TIMEOUT && s) {
            // Keep the handle so the next worker can wait off the UI thread before reopening.
            EnterCriticalSection(&s->lock);
            HANDLE old = s->retiring;
            s->retiring = th;
            LeaveCriticalSection(&s->lock);
            if (old) CloseHandle(old);
        } else {
            CloseHandle(th);
        }
    }
    if (stop) CloseHandle(stop);
    if (clear_texture && host != 0u) (void)blood_ui_clear_external_texture(host, SBCAM_EXTERNAL_SLOT);
}

static uint32_t camera_start_stream(uint64_t host, int index) {
    CameraState *s = camera_state();
    if (!s) return SBCAM_STATUS_IDLE;
    camera_stop_stream(host, true);
    bool headless = camera_headless(host);
    uint64_t epoch = 0u;
    EnterCriticalSection(&s->lock);
    s->epoch++;
    epoch = s->epoch;
    s->active = true;
    s->status = SBCAM_STATUS_STARTING;
    s->device_idx = index;
    s->device_name[0] = 0;
    LeaveCriticalSection(&s->lock);
    if (host != 0u) (void)blood_ui_clear_external_texture(host, SBCAM_EXTERNAL_SLOT);

    if (headless) {
        int pick = index % 2;
        if (pick < 0) pick += 2;
        wchar_t names[2][SBCAM_DEVICE_NAME_MAX];
        camera_wstr_copy(names[0], SBCAM_DEVICE_NAME_MAX, L"Built-in Camera (Preview)");
        camera_wstr_copy(names[1], SBCAM_DEVICE_NAME_MAX, L"USB Camera (Preview)");
        camera_set_device(epoch, names, 2, pick);
        CameraFrame f = camera_take_spare();
        if (!camera_fill_preview(&f, pick)) {
            camera_frame_free(&f);
            return camera_fail_start(epoch, SBCAM_STATUS_NO_CAMERA);
        }
        CameraFrame recycled = { 0 };
        if (!camera_publish_frame(&f, epoch, host, &recycled)) {
            camera_frame_free(&f);
            return camera_fail_start(epoch, SBCAM_STATUS_NO_CAMERA);
        }
        if (recycled.p) camera_return_spare(recycled);
        return SBCAM_STATUS_LIVE;
    }

    if (!switchblade_win_camera_privacy_allows()) {
        return camera_fail_start(epoch, SBCAM_STATUS_DENIED);
    }

    wchar_t names[SBCAM_MAX_DEVICES][SBCAM_DEVICE_NAME_MAX];
    int count = 0;
    if (!camera_list_devices(names, &count) || count <= 0) {
        return camera_fail_start(epoch, SBCAM_STATUS_NO_CAMERA);
    }
    int pick = index % count;
    if (pick < 0) pick += count;
    camera_set_device(epoch, names, count, pick);

    HANDLE stop_ui = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE stop_worker = NULL;
    if (!stop_ui || !DuplicateHandle(
            GetCurrentProcess(), stop_ui, GetCurrentProcess(), &stop_worker,
            0u, FALSE, DUPLICATE_SAME_ACCESS)) {
        if (stop_ui) CloseHandle(stop_ui);
        return camera_fail_start(epoch, SBCAM_STATUS_NO_CAMERA);
    }
    CameraJob *job = (CameraJob *)calloc(1u, sizeof(CameraJob));
    if (!job) {
        CloseHandle(stop_worker);
        CloseHandle(stop_ui);
        return camera_fail_start(epoch, SBCAM_STATUS_NO_CAMERA);
    }
    job->epoch = epoch;
    job->index = pick;
    job->host = host;
    job->stop = stop_worker;
    HANDLE prev_thread = NULL;
    EnterCriticalSection(&s->lock);
    prev_thread = s->retiring;
    s->retiring = NULL;
    LeaveCriticalSection(&s->lock);
    job->prev_thread = prev_thread;
    HANDLE th = CreateThread(NULL, 0u, camera_worker, job, 0u, NULL);
    if (!th) {
        if (prev_thread) {
            EnterCriticalSection(&s->lock);
            if (!s->retiring) { s->retiring = prev_thread; prev_thread = NULL; }
            LeaveCriticalSection(&s->lock);
            if (prev_thread) CloseHandle(prev_thread);
        }
        CloseHandle(stop_worker);
        CloseHandle(stop_ui);
        free(job);
        return camera_fail_start(epoch, SBCAM_STATUS_NO_CAMERA);
    }
    EnterCriticalSection(&s->lock);
    if (s->epoch == epoch && s->active) {
        s->thread = th;
        s->stop = stop_ui;
        th = NULL;
        stop_ui = NULL;
    }
    LeaveCriticalSection(&s->lock);
    if (th) CloseHandle(th);
    if (stop_ui) {
        (void)SetEvent(stop_ui);
        CloseHandle(stop_ui);
    }
    return SBCAM_STATUS_STARTING;
}

static bool camera_encode_png(
    const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t stride,
    uint8_t **out, size_t *out_len
) {
    if (!out || !out_len) return false;
    *out = NULL;
    *out_len = 0u;
    uint64_t row_bytes = (uint64_t)w * 4u;
    if (!bgra || w == 0u || h == 0u || (uint64_t)stride < row_bytes) return false;
    uint64_t total = (uint64_t)stride * h;
    if (total > (uint64_t)UINT_MAX) return false;

    CameraCom com = camera_com_enter(COINIT_APARTMENTTHREADED);
    IWICImagingFactory *factory = NULL;
    IWICBitmap *bitmap = NULL;
    IStream *mem = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(
            &CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
            &IID_IWICImagingFactory, (void **)&factory)) && factory) {
        if (SUCCEEDED(factory->lpVtbl->CreateBitmapFromMemory(
                factory, w, h, &GUID_WICPixelFormat32bppBGRA,
                stride, (UINT)total, (BYTE *)bgra, &bitmap)) && bitmap) {
            if (SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &mem)) && mem &&
                SUCCEEDED(factory->lpVtbl->CreateEncoder(factory, &GUID_ContainerFormatPng, NULL, &enc)) && enc &&
                SUCCEEDED(enc->lpVtbl->Initialize(enc, mem, WICBitmapEncoderNoCache)) &&
                SUCCEEDED(enc->lpVtbl->CreateNewFrame(enc, &frame, NULL)) && frame &&
                SUCCEEDED(frame->lpVtbl->Initialize(frame, NULL))) {
                WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                if (SUCCEEDED(frame->lpVtbl->SetSize(frame, w, h)) &&
                    SUCCEEDED(frame->lpVtbl->SetPixelFormat(frame, &fmt)) &&
                    SUCCEEDED(frame->lpVtbl->WriteSource(frame, (IWICBitmapSource *)bitmap, NULL)) &&
                    SUCCEEDED(frame->lpVtbl->Commit(frame)) &&
                    SUCCEEDED(enc->lpVtbl->Commit(enc))) {
                    STATSTG st;
                    memset(&st, 0, sizeof(st));
                    HGLOBAL hg = NULL;
                    if (SUCCEEDED(mem->lpVtbl->Stat(mem, &st, STATFLAG_NONAME)) &&
                        st.cbSize.QuadPart > 0 &&
                        st.cbSize.QuadPart <= (ULONGLONG)64u * 1024u * 1024u &&
                        SUCCEEDED(GetHGlobalFromStream(mem, &hg)) && hg) {
                        void *d = GlobalLock(hg);
                        if (d) {
                            size_t n = (size_t)st.cbSize.QuadPart;
                            uint8_t *buf = (uint8_t *)malloc(n);
                            if (buf) {
                                memcpy(buf, d, n);
                                *out = buf;
                                *out_len = n;
                                ok = true;
                            }
                            GlobalUnlock(hg);
                        }
                    }
                }
            }
        }
    }
    if (frame) frame->lpVtbl->Release(frame);
    if (enc) enc->lpVtbl->Release(enc);
    if (mem) mem->lpVtbl->Release(mem);
    if (bitmap) bitmap->lpVtbl->Release(bitmap);
    if (factory) factory->lpVtbl->Release(factory);
    camera_com_leave(com);
    return ok;
}

static bool camera_make_dir(const wchar_t *dir) {
    if (!dir || dir[0] == 0) return false;
    DWORD attrs = GetFileAttributesW(dir);
    if (attrs != INVALID_FILE_ATTRIBUTES) return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    wchar_t tmp[SBCAM_PATH_MAX];
    size_t n = wcslen(dir);
    if (n >= SBCAM_PATH_MAX) return false;
    wmemcpy(tmp, dir, n + 1u);
    for (wchar_t *p = tmp + 1; *p; p++) {
        if (*p == L'\\' || *p == L'/') {
            wchar_t c = *p;
            *p = 0;
            (void)CreateDirectoryW(tmp, NULL);
            *p = c;
        }
    }
    (void)CreateDirectoryW(tmp, NULL);
    attrs = GetFileAttributesW(tmp);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
}

static void camera_make_private(const wchar_t *path) {
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return;
    DWORD len = 0u;
    (void)GetTokenInformation(token, TokenUser, NULL, 0u, &len);
    if (len == 0u) {
        CloseHandle(token);
        return;
    }
    TOKEN_USER *tu = (TOKEN_USER *)malloc(len);
    if (!tu || !GetTokenInformation(token, TokenUser, tu, len, &len)) {
        free(tu);
        CloseHandle(token);
        return;
    }
    EXPLICIT_ACCESS_W ea;
    memset(&ea, 0, sizeof(ea));
    ea.grfAccessPermissions = GENERIC_ALL;
    ea.grfAccessMode = SET_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = (LPWSTR)tu->User.Sid;
    PACL acl = NULL;
    if (SetEntriesInAclW(1u, &ea, NULL, &acl) == ERROR_SUCCESS && acl) {
        (void)SetNamedSecurityInfoW(
            (LPWSTR)path, SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
            NULL, NULL, acl, NULL);
    }
    if (acl) LocalFree(acl);
    free(tu);
    CloseHandle(token);
}

static bool camera_write_file(const wchar_t *path, const uint8_t *data, size_t len) {
    wchar_t tmp[SBCAM_PATH_MAX];
    if (swprintf(tmp, SBCAM_PATH_MAX, L"%ls.tmp", path) < 0) return false;
    HANDLE fh = CreateFileW(tmp, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    size_t off = 0u;
    while (off < len) {
        DWORD chunk = (DWORD)((len - off) > (1u << 20) ? (1u << 20) : (len - off));
        DWORD wrote = 0u;
        if (!WriteFile(fh, data + off, chunk, &wrote, NULL) || wrote == 0u) {
            ok = false;
            break;
        }
        off += wrote;
    }
    if (ok) (void)FlushFileBuffers(fh);
    CloseHandle(fh);
    if (ok && !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) ok = false;
    if (!ok) (void)DeleteFileW(tmp);
    return ok;
}

static bool camera_photo_path(const wchar_t *dir, wchar_t *out, size_t cap) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t base[80];
    if (swprintf(base, 80u, L"Switchblade-%04u-%02u-%02u-%02u%02u%02u",
                 (unsigned)t.wYear, (unsigned)t.wMonth, (unsigned)t.wDay,
                 (unsigned)t.wHour, (unsigned)t.wMinute, (unsigned)t.wSecond) < 0) {
        return false;
    }
    for (unsigned suffix = 1u; suffix <= 999u; suffix++) {
        int n = (suffix == 1u)
            ? swprintf(out, cap, L"%ls\\%ls.png", dir, base)
            : swprintf(out, cap, L"%ls\\%ls-%u.png", dir, base, suffix);
        if (n < 0) return false;
        if (GetFileAttributesW(out) == INVALID_FILE_ATTRIBUTES) return true;
    }
    return false;
}

static bool camera_temp_path(wchar_t *out, size_t cap) {
    wchar_t dir[SBCAM_PATH_MAX];
    DWORD n = GetTempPathW((DWORD)(sizeof(dir) / sizeof(dir[0])), dir);
    if (n == 0u || n >= (DWORD)(sizeof(dir) / sizeof(dir[0]))) return false;
    for (unsigned suffix = 0u; suffix < 1000u; suffix++) {
        int wrote = (suffix == 0u)
            ? swprintf(out, cap, L"%lsSwitchblade-camera-%lu-%llu.png",
                       dir, (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64())
            : swprintf(out, cap, L"%lsSwitchblade-camera-%lu-%llu-%u.png",
                       dir, (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64(), suffix);
        if (wrote < 0) return false;
        if (GetFileAttributesW(out) == INVALID_FILE_ATTRIBUTES) return true;
    }
    return false;
}

static bool camera_copy_to_clipboard(uint64_t host, const wchar_t *path) {
    if (!host || !path) return false;
    uint8_t utf8[SBCAM_PATH_MAX];
    uint64_t n = camera_utf8_out(path, wcslen(path), utf8, sizeof(utf8));
    if (n == 0u) return false;
    return switchblade_mac_write_clipboard_image(host, utf8, n) != 0u;
}

static bool camera_has_frame(CameraFrame *out, bool *live) {
    CameraState *s = camera_state();
    if (live) *live = false;
    if (out) memset(out, 0, sizeof(*out));
    if (!s || !out) return false;
    bool ok = false;
    EnterCriticalSection(&s->lock);
    const CameraFrame *src = s->pending.p ? &s->pending : &s->last;
    if (live) *live = s->active && s->status == SBCAM_STATUS_LIVE;
    if (src->p && src->w > 0u && src->h > 0u) {
        size_t need = 0u;
        if (sbcam_frame_size(src->w, src->h, src->stride, &need) &&
            camera_frame_reserve(out, need)) {
            memcpy(out->p, src->p, need);
            out->w = src->w;
            out->h = src->h;
            out->stride = src->stride;
            ok = true;
        }
    }
    LeaveCriticalSection(&s->lock);
    return ok;
}

uint64_t switchblade_mac_camera_start(uint64_t host) {
    CameraState *s = camera_state();
    if (!s) return 0u;
    int idx = 0;
    uint32_t active_status = SBCAM_STATUS_IDLE;
    EnterCriticalSection(&s->lock);
    idx = s->device_idx;
    if (s->active && (s->status == SBCAM_STATUS_STARTING || s->status == SBCAM_STATUS_LIVE)) {
        active_status = s->status;
    }
    LeaveCriticalSection(&s->lock);
    // Re-entering Camera (or a duplicated Enter while the first frame is still arriving) must not
    // tear down a worker that is already starting or live.
    if (active_status != SBCAM_STATUS_IDLE) return (uint64_t)active_status;
    return (uint64_t)camera_start_stream(host, idx);
}

uint64_t switchblade_mac_camera_stop(uint64_t host) {
    camera_stop_stream(host, true);
    return 1u;
}

uint64_t switchblade_mac_camera_switch(uint64_t host) {
    CameraState *s = camera_state();
    if (!s) return 0u;
    int idx = 0;
    int count = 0;
    EnterCriticalSection(&s->lock);
    idx = s->device_idx;
    count = s->device_count;
    LeaveCriticalSection(&s->lock);
    if (camera_headless(host) || count <= 0) count = 2;
    return (uint64_t)camera_start_stream(host, sbcam_next_device(idx, count));
}

uint64_t switchblade_mac_camera_select(uint64_t host, uint64_t index) {
    return (uint64_t)camera_start_stream(host, (int)(index & 0x7fffffffu));
}

uint64_t switchblade_mac_camera_devices(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    buf[0] = 0;
    wchar_t names[SBCAM_MAX_DEVICES][SBCAM_DEVICE_NAME_MAX];
    int count = 0;
    if (camera_headless(host)) {
        camera_wstr_copy(names[0], SBCAM_DEVICE_NAME_MAX, L"Built-in Camera (Preview)");
        camera_wstr_copy(names[1], SBCAM_DEVICE_NAME_MAX, L"USB Camera (Preview)");
        count = 2;
    } else if (!camera_list_devices(names, &count)) {
        count = 0;
    }
    uint64_t off = 0u;
    for (int i = 0; i < count; i++) {
        if (i > 0 && off + 1u < cap) buf[off++] = (uint8_t)'\n';
        wchar_t label[SBCAM_DEVICE_NAME_MAX];
        sbcam_unique_label(names, count, i, label, SBCAM_DEVICE_NAME_MAX);
        uint8_t line[SBCAM_DEVICE_NAME_MAX * 4u];
        uint64_t n = camera_utf8_out(label, wcslen(label), line, sizeof(line));
        if (off + n >= cap) break;
        memcpy(buf + off, line, (size_t)n);
        off += n;
    }
    buf[off < cap ? off : cap - 1u] = 0;
    return off;
}

uint64_t switchblade_mac_camera_snap(
    uint64_t host, const uint8_t *dir, uint64_t dir_len,
    uint8_t *out_path, uint64_t out_cap
) {
    if (out_path && out_cap > 0u) out_path[0] = 0;
    CameraFrame frame = { 0 };
    bool live = false;
    if (!camera_has_frame(&frame, &live)) {
        camera_frame_free(&frame);
        return 0u;
    }
    uint8_t *png = NULL;
    size_t png_len = 0u;
    bool encoded = camera_encode_png(frame.p, frame.w, frame.h, frame.stride, &png, &png_len);
    camera_frame_free(&frame);
    if (!encoded) return 0u;

    bool headless = camera_headless(host);
    wchar_t *dir_w = (dir && dir_len > 0u) ? camera_wide_from_utf8(dir, dir_len) : NULL;
    bool have_dir = dir_w && dir_w[0] != 0;
    bool saved = false;
    wchar_t path[SBCAM_PATH_MAX];
    path[0] = 0;
    if (have_dir && camera_make_dir(dir_w) && camera_photo_path(dir_w, path, SBCAM_PATH_MAX)) {
        saved = camera_write_file(path, png, png_len);
        if (saved) camera_make_private(path);
    }
    free(dir_w);

    if (headless) {
        free(png);
        if (!live) {
            if (saved) (void)DeleteFileW(path);
            return 0u;
        }
        if (have_dir) {
            if (!saved) return 0u;
            return camera_utf8_out(path, wcslen(path), out_path, out_cap);
        }
        return camera_utf8_out(L"clipboard", 9u, out_path, out_cap);
    }

    if (saved) {
        free(png);
        (void)camera_copy_to_clipboard(host, path);
        return camera_utf8_out(path, wcslen(path), out_path, out_cap);
    }
    wchar_t tmp[SBCAM_PATH_MAX];
    if (!camera_temp_path(tmp, SBCAM_PATH_MAX) || !camera_write_file(tmp, png, png_len)) {
        free(png);
        return 0u;
    }
    free(png);
    bool copied = camera_copy_to_clipboard(host, tmp);
    (void)DeleteFileW(tmp);
    if (!copied) return 0u;
    return camera_utf8_out(L"clipboard", 9u, out_path, out_cap);
}

uint64_t switchblade_mac_camera_status(uint64_t host, uint8_t *name_buf, uint64_t name_cap) {
    (void)host;
    CameraState *s = camera_state();
    if (!s) return 0u;
    uint32_t status = SBCAM_STATUS_IDLE;
    wchar_t name[SBCAM_DEVICE_NAME_MAX];
    name[0] = 0;
    EnterCriticalSection(&s->lock);
    status = s->status;
    wmemcpy(name, s->device_name, SBCAM_DEVICE_NAME_MAX);
    name[SBCAM_DEVICE_NAME_MAX - 1u] = 0;
    LeaveCriticalSection(&s->lock);
    uint64_t n = camera_utf8_out(name, wcslen(name), name_buf, name_cap);
    return (uint64_t)status | (n << 8);
}

uint64_t switchblade_mac_camera_size(uint64_t host) {
    (void)host;
    CameraState *s = camera_state();
    if (!s) return ((uint64_t)1280u << 32) | 720u;
    uint32_t w = 1280u, h = 720u;
    EnterCriticalSection(&s->lock);
    const CameraFrame *f = s->pending.p ? &s->pending : &s->last;
    if (f->p && f->w > 0u && f->h > 0u) {
        w = f->w;
        h = f->h;
    }
    LeaveCriticalSection(&s->lock);
    return ((uint64_t)w << 32) | (uint64_t)h;
}

int64_t switchblade_mac_camera_scan_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (buf && cap > 0u) buf[0] = 0;
    // QR/barcode auto-detection is not part of the Windows Media Foundation port yet. The Camera
    // view, --headless-camera-scan proof fixtures and Cmd+K scan actions still render normally.
    return 0;
}

uint64_t switchblade_mac_camera_request_permission(uint64_t host) {
    if (camera_headless(host)) return switchblade_mac_camera_start(host);
    if (!switchblade_win_camera_privacy_allows()) {
        CameraState *s = camera_state();
        if (s) {
            EnterCriticalSection(&s->lock);
            s->status = SBCAM_STATUS_DENIED;
            LeaveCriticalSection(&s->lock);
        }
        (void)switchblade_mac_open_camera_settings();
        return (uint64_t)SBCAM_STATUS_DENIED;
    }
    return switchblade_mac_camera_start(host);
}

uint64_t switchblade_win_camera_sync(uint64_t host) {
    CameraState *s = camera_state();
    if (!s) return 0u;
    CameraFrame take = { 0 };
    bool have = false;
    EnterCriticalSection(&s->lock);
    if (s->active && s->pending.p) {
        take = s->pending;
        memset(&s->pending, 0, sizeof(s->pending));
        have = true;
    }
    LeaveCriticalSection(&s->lock);
    if (!have) return 1u;
    bool uploaded = false;
    if (host != 0u && take.p) {
        uploaded = blood_ui_upload_external_pixels(
            host, SBCAM_EXTERNAL_SLOT, take.p, (uint64_t)take.cap,
            take.w, take.h, take.stride, PixelOrder_Bgra8) != 0u;
    }
    EnterCriticalSection(&s->lock);
    if (s->last.p) {
        if (!s->spare.p) {
            s->spare = s->last;
        } else {
            camera_frame_free(&s->last);
        }
    }
    s->last = take;
    LeaveCriticalSection(&s->lock);
    return uploaded || host == 0u ? 1u : 0u;
}

void switchblade_win_camera_shutdown(uint64_t host) {
    camera_stop_stream(host, true);
}
