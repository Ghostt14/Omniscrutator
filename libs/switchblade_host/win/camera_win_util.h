// Pure helpers shared by the Windows Media Foundation camera (win/camera_win.c) and its
// hermetic test harness (tests/camera_win.c). No Windows headers, no hardware, no I/O here.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

// Device slots and the UTF-8 label buffer the DesktopHost ABI exposes (HostReadOp.CameraDevices).
#define SBCAM_MAX_DEVICES     32
#define SBCAM_DEVICE_NAME_MAX 128

// Raw status codes shared with camera.blood's CameraStatus mapping.
enum {
    SBCAM_STATUS_IDLE = 0,
    SBCAM_STATUS_LIVE = 1,
    SBCAM_STATUS_PERMISSION_NEEDED = 2,
    SBCAM_STATUS_DENIED = 3,
    SBCAM_STATUS_NO_CAMERA = 4,
    SBCAM_STATUS_STARTING = 5,
    SBCAM_STATUS_NEEDS_PERMISSION = 6,
};

// Deterministic offscreen preview size used by --headless-render / --headless-daemon proofs.
enum {
    SBCAM_PREVIEW_W = 640,
    SBCAM_PREVIEW_H = 360,
};

// Windows AppPrivacy policy values (HKLM/HKCU ...\AppPrivacy\LetAppsAccessCamera).
enum {
    SBCAM_PRIVACY_USER_CONTROL = 0,
    SBCAM_PRIVACY_FORCE_ALLOW = 1,
    SBCAM_PRIVACY_FORCE_DENY = 2,
};

/// Map a LetAppsAccessCamera DWORD to user-control, force-allow, or force-deny.
static inline int sbcam_privacy_policy_decision(uint32_t value) {
    if (value == SBCAM_PRIVACY_FORCE_ALLOW) return SBCAM_PRIVACY_FORCE_ALLOW;
    if (value == SBCAM_PRIVACY_FORCE_DENY) return SBCAM_PRIVACY_FORCE_DENY;
    return SBCAM_PRIVACY_USER_CONTROL;
}

/// ConsentStore strings are "Allow" or "Deny" (case-insensitive ASCII); anything else is not a denial.
static inline bool sbcam_privacy_value_denied(const wchar_t *value) {
    if (!value) return false;
    static const wchar_t k_deny[4] = { L'd', L'e', L'n', L'y' };
    for (size_t i = 0u; i < 4u; i++) {
        wchar_t c = value[i];
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        if (c != k_deny[i]) return false;
    }
    return value[4] == 0;
}

/// Combine AppPrivacy policy with the three HKCU ConsentStore\webcam `Value` strings:
/// parent `webcam` ("Let apps access your camera"), `webcam\NonPackaged` ("Let desktop apps
/// access your camera"), and per-exe `webcam\NonPackaged\<exe>`. Pass NULL for absent values.
/// Force-deny and force-allow policies win; under user control, any "Deny" blocks capture.
static inline bool sbcam_privacy_allows(
    int policy_decision,
    const wchar_t *global_value,
    const wchar_t *nonpackaged_value,
    const wchar_t *per_app_value
) {
    if (policy_decision == SBCAM_PRIVACY_FORCE_DENY) return false;
    if (policy_decision == SBCAM_PRIVACY_FORCE_ALLOW) return true;
    if (sbcam_privacy_value_denied(global_value)) return false;
    if (sbcam_privacy_value_denied(nonpackaged_value)) return false;
    if (sbcam_privacy_value_denied(per_app_value)) return false;
    return true;
}

// Standard COM/Win32 HRESULT codes used without pulling in <windows.h>.
#define SBCAM_HR_E_FAIL         ((int32_t)0x80004005u)
#define SBCAM_HR_E_ACCESSDENIED ((int32_t)0x80070005u)

/// True when a Media Foundation/COM HRESULT means Windows denied camera access
/// (E_ACCESSDENIED and HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) are both 0x80070005).
static inline bool sbcam_is_access_denied(int32_t hr) {
    return hr == SBCAM_HR_E_ACCESSDENIED;
}

/// Preserve a failed COM open HRESULT (such as E_ACCESSDENIED from IMFActivate::ActivateObject or
/// MFCreateSourceReaderFromMediaSource); only synthesize E_FAIL when a call succeeded with a NULL
/// output pointer.
static inline int32_t sbcam_open_hresult(int32_t hr, bool has_object) {
    if (hr < 0) return hr;
    return has_object ? hr : SBCAM_HR_E_FAIL;
}

/// Map a failed camera open, format, or ReadSample HRESULT to the UI status code.
static inline uint32_t sbcam_failure_status(int32_t hr) {
    return sbcam_is_access_denied(hr) ? SBCAM_STATUS_DENIED : SBCAM_STATUS_NO_CAMERA;
}

/// The next device index, wrapping both forwards and backwards without dividing by zero.
static inline int sbcam_next_device(int index, int count) {
    if (count <= 0) return 0;
    int next = index + 1;
    next %= count;
    if (next < 0) next += count;
    return next;
}

/// Overflow-safe byte length of a top-down BGRA frame with `stride` bytes per row.
static inline bool sbcam_frame_size(uint32_t w, uint32_t h, uint32_t stride, size_t *out_len) {
    if (!out_len || w == 0u || h == 0u) return false;
    uint64_t row = (uint64_t)w * 4u;
    if ((uint64_t)stride < row) return false;
    uint64_t total = (uint64_t)stride * (uint64_t)h;
    if (total > (uint64_t)SIZE_MAX) return false;
    *out_len = (size_t)total;
    return true;
}

/// Decode a Media Foundation RGB32 stride into an unsigned row pitch and vertical orientation.
/// Unlike GDI BITMAPINFOHEADER.biHeight, MF_MT_DEFAULT_STRIDE is a signed INT32 stored in a UINT32
/// attribute where positive is top-down and negative is bottom-up. When the attribute is absent,
/// callers pass the stride from MFGetStrideForBitmapInfoHeader (negative for MFVideoFormat_RGB32).
static inline bool sbcam_resolve_rgb32_stride(
    uint32_t w, bool has_attr, uint32_t attr_bits, int32_t fallback_stride,
    uint32_t *out_abs_stride, bool *out_bottom_up
) {
    if (!out_abs_stride || !out_bottom_up || w == 0u || w > 0x1fffffffu) return false;
    int32_t signed_stride = has_attr ? (int32_t)attr_bits : fallback_stride;
    if (signed_stride == 0) signed_stride = -(int32_t)(w * 4u);
    int64_t abs_stride = signed_stride < 0 ? -(int64_t)signed_stride : (int64_t)signed_stride;
    int64_t min_stride = (int64_t)w * 4;
    if (abs_stride < min_stride) abs_stride = min_stride;
    if (abs_stride > (int64_t)UINT32_MAX) return false;
    *out_abs_stride = (uint32_t)abs_stride;
    *out_bottom_up = signed_stride < 0;
    return true;
}

/// Copy a contiguous Media Foundation RGB32 buffer (from IMFMediaBuffer::Lock, where `src` is the
/// lowest address in memory) into a tightly packed, top-down BGRA8 frame and force alpha to 255
/// (webcam samples leave alpha at 0, which would make a PNG snapshot transparent).
/// In Media Foundation, a negative default stride is bottom-up (`bottom_up == true`, so `src`
/// points to the bottom row); a positive default stride is top-down (`bottom_up == false`).
static inline bool sbcam_normalize_bgra(
    uint8_t *dst, size_t dst_cap, uint32_t dst_stride,
    const uint8_t *src, int32_t src_stride,
    uint32_t w, uint32_t h, bool bottom_up
) {
    if (!dst || !src || w == 0u || h == 0u) return false;
    size_t row_bytes = (size_t)w * 4u;
    if ((size_t)dst_stride < row_bytes) return false;
    size_t need = 0u;
    if (!sbcam_frame_size(w, h, dst_stride, &need) || need > dst_cap) return false;
    int64_t stride = (int64_t)src_stride;
    if (stride < 0) stride = -stride;
    if ((uint64_t)stride < (uint64_t)row_bytes) return false;
    for (uint32_t y = 0u; y < h; y++) {
        size_t sy = bottom_up ? (size_t)(h - 1u - y) : (size_t)y;
        const uint8_t *s = src + (ptrdiff_t)sy * (ptrdiff_t)stride;
        uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
        memcpy(d, s, row_bytes);
        for (uint32_t x = 0u; x < w; x++) d[(size_t)x * 4u + 3u] = 255u;
    }
    return true;
}

/// Copy an IMF2DBuffer::Lock2D RGB32 surface into a tightly packed, top-down BGRA8 frame with alpha
/// forced to 255. `scanline0` always points to the top displayed row; `pitch` is signed and may be
/// negative for bottom-up surfaces (stepping backwards in memory toward the bottom row).
static inline bool sbcam_normalize_bgra_scanline0(
    uint8_t *dst, size_t dst_cap, uint32_t dst_stride,
    const uint8_t *scanline0, int32_t pitch,
    uint32_t w, uint32_t h
) {
    if (!dst || !scanline0 || w == 0u || h == 0u) return false;
    size_t row_bytes = (size_t)w * 4u;
    if ((size_t)dst_stride < row_bytes) return false;
    size_t need = 0u;
    if (!sbcam_frame_size(w, h, dst_stride, &need) || need > dst_cap) return false;
    int64_t abs_pitch = pitch < 0 ? -(int64_t)pitch : (int64_t)pitch;
    if ((uint64_t)abs_pitch < (uint64_t)row_bytes) return false;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *s = scanline0 + (ptrdiff_t)y * (ptrdiff_t)pitch;
        uint8_t *d = dst + (size_t)y * (size_t)dst_stride;
        memcpy(d, s, row_bytes);
        for (uint32_t x = 0u; x < w; x++) d[(size_t)x * 4u + 3u] = 255u;
    }
    return true;
}

/// Friendly name at `index`, disambiguated Mac-style ("Camera (2)") when several devices share it.
static inline void sbcam_unique_label(
    const wchar_t names[][SBCAM_DEVICE_NAME_MAX], int count, int index,
    wchar_t *out, size_t cap
) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    if (index < 0 || index >= count || names[index][0] == 0) return;
    int total = 0;
    int occurrence = 0;
    for (int i = 0; i < count; i++) {
        if (wcscmp(names[i], names[index]) == 0) {
            total++;
            if (i <= index) occurrence++;
        }
    }
    if (total > 1) {
        (void)swprintf(out, cap, L"%ls (%d)", names[index], occurrence);
    } else {
        size_t n = wcslen(names[index]);
        if (n >= cap) n = cap - 1u;
        wmemcpy(out, names[index], n);
        out[n] = 0;
    }
}
