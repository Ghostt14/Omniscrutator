// Hermetic Windows Camera Mirror test harness (no webcam, screen or personal data).
//   clang -std=c23 -Wall -Wextra -Werror -Ilibs/switchblade_host/win -Ilibs/switchblade_host/mac \
//         tests/camera_win.c libs/switchblade_host/win/camera_win.c -o .build/camera_win_tests.exe \
//         -lmfuuid -lwindowscodecs -lole32 -ladvapi32 -lshell32 \
//         -luser32 -fuse-ld=lld
// Host 0 is the isolated synthetic path: camera_win.c never initializes Media Foundation there.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "../libs/switchblade_host/win/camera_win_util.h"
#define SB_CAMERA_WIN_CORE_TEST_EMBED
#include "camera_win_core_test.c"

// Stubs for the renderer seam: host 0 never uploads or posts, but the object file still references
// these symbols, exactly like a host harness that links only the camera slice.
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b;
    return 1u;
}
uint64_t blood_ui_upload_external_pixels(
    uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len,
    uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order
) {
    (void)host; (void)slot; (void)pixels; (void)pixels_len; (void)w; (void)h; (void)row_bytes; (void)order;
    return 1u;
}
uint64_t blood_ui_clear_external_texture(uint64_t host, uint64_t slot) {
    (void)host; (void)slot;
    return 1u;
}
void *ui_win_hwnd_for_host(uint64_t host) {
    (void)host;
    return NULL; // Hermetic harness: every host is treated as a headless offscreen shell.
}
uint64_t switchblade_mac_write_clipboard_image(uint64_t host, const uint8_t *path, uint64_t path_len) {
    (void)host; (void)path; (void)path_len;
    return 0u;
}
uint64_t switchblade_mac_open_camera_settings(void) {
    return 0u;
}

extern uint64_t switchblade_mac_camera_start(uint64_t host);
extern uint64_t switchblade_mac_camera_stop(uint64_t host);
extern uint64_t switchblade_mac_camera_switch(uint64_t host);
extern uint64_t switchblade_mac_camera_select(uint64_t host, uint64_t index);
extern uint64_t switchblade_mac_camera_devices(uint64_t host, uint8_t *buf, uint64_t cap);
extern uint64_t switchblade_mac_camera_snap(
    uint64_t host, const uint8_t *dir, uint64_t dir_len,
    uint8_t *out_path, uint64_t out_cap
);
extern uint64_t switchblade_mac_camera_status(uint64_t host, uint8_t *name_buf, uint64_t name_cap);
extern uint64_t switchblade_mac_camera_size(uint64_t host);
extern int64_t switchblade_mac_camera_scan_read(uint64_t host, uint8_t *buf, uint64_t cap);

static void test_pure_helpers(void) {
    // 2x2 BGRA buffer: memory row 0 is red (B=0, R=255), memory row 1 is blue (B=255, R=0).
    const uint8_t src[16] = {
        0u, 0u, 255u, 0u, 0u, 0u, 254u, 0u,
        255u, 0u, 0u, 0u, 254u, 0u, 0u, 0u,
    };
    uint8_t dst[16] = { 0 };
    uint32_t abs_stride = 0u;
    bool bottom_up = false;

    // Media Foundation MF_MT_DEFAULT_STRIDE: positive = top-down, negative = bottom-up.
    assert(sbcam_resolve_rgb32_stride(2u, true, 8u, -8, &abs_stride, &bottom_up));
    assert(abs_stride == 8u && !bottom_up);
    assert(sbcam_normalize_bgra(dst, sizeof(dst), 8u, src, (int32_t)abs_stride, 2u, 2u, bottom_up));
    assert(dst[0] == 0u && dst[2] == 255u && dst[3] == 255u);
    assert(dst[8] == 255u && dst[10] == 0u && dst[11] == 255u);

    // Negative MF_MT_DEFAULT_STRIDE (stored as UINT32 two's complement) is bottom-up RGB32.
    assert(sbcam_resolve_rgb32_stride(2u, true, (uint32_t)(int32_t)-8, 8, &abs_stride, &bottom_up));
    assert(abs_stride == 8u && bottom_up);
    memset(dst, 0, sizeof(dst));
    assert(sbcam_normalize_bgra(dst, sizeof(dst), 8u, src, -8, 2u, 2u, bottom_up));
    assert(dst[0] == 255u && dst[2] == 0u && dst[3] == 255u);
    assert(dst[8] == 0u && dst[10] == 255u && dst[11] == 255u);

    // Absent MF_MT_DEFAULT_STRIDE uses MFGetStrideForBitmapInfoHeader's negative RGB32 fallback.
    assert(sbcam_resolve_rgb32_stride(2u, false, 0u, -8, &abs_stride, &bottom_up));
    assert(abs_stride == 8u && bottom_up);
    // Zero fallback also defaults to bottom-up RGB32; undersized stride clamps to w * 4.
    assert(sbcam_resolve_rgb32_stride(2u, false, 0u, 0, &abs_stride, &bottom_up));
    assert(abs_stride == 8u && bottom_up);
    assert(sbcam_resolve_rgb32_stride(2u, true, (uint32_t)(int32_t)-4, 0, &abs_stride, &bottom_up));
    assert(abs_stride == 8u && bottom_up);
    assert(!sbcam_resolve_rgb32_stride(0u, false, 0u, -8, &abs_stride, &bottom_up));

    // Padded 2x2 surface (12-byte pitch) via IMF2DBuffer::Lock2D: scanline0 is always the top row.
    const uint8_t padded[24] = {
        0u, 0u, 255u, 0u, 0u, 0u, 254u, 0u, 0xAAu, 0xAAu, 0xAAu, 0xAAu,
        255u, 0u, 0u, 0u, 254u, 0u, 0u, 0u, 0xBBu, 0xBBu, 0xBBu, 0xBBu,
    };
    memset(dst, 0, sizeof(dst));
    assert(sbcam_normalize_bgra_scanline0(dst, sizeof(dst), 8u, padded, 12, 2u, 2u));
    assert(dst[0] == 0u && dst[2] == 255u && dst[3] == 255u);
    assert(dst[8] == 255u && dst[10] == 0u && dst[11] == 255u);
    // Bottom-up Lock2D: scanline0 points to row 1 (top row, blue) and pitch is -12.
    memset(dst, 0, sizeof(dst));
    assert(sbcam_normalize_bgra_scanline0(dst, sizeof(dst), 8u, padded + 12, -12, 2u, 2u));
    assert(dst[0] == 255u && dst[2] == 0u && dst[3] == 255u);
    assert(dst[8] == 0u && dst[10] == 255u && dst[11] == 255u);
    assert(!sbcam_normalize_bgra_scanline0(dst, sizeof(dst), 8u, padded, -4, 2u, 2u));

    assert(!sbcam_normalize_bgra(dst, sizeof(dst), 8u, src, 4, 2u, 2u, true));
    assert(!sbcam_normalize_bgra(NULL, sizeof(dst), 8u, src, 8, 2u, 2u, true));

    size_t bytes = 0u;
    assert(sbcam_frame_size(640u, 360u, 640u * 4u, &bytes) && bytes == 640u * 360u * 4u);
    assert(!sbcam_frame_size(640u, 360u, 8u, &bytes));
    assert(!sbcam_frame_size(0u, 360u, 640u * 4u, &bytes));

    wchar_t names[3][SBCAM_DEVICE_NAME_MAX] = { L"Camera", L"Camera", L"Camera" };
    wchar_t label[SBCAM_DEVICE_NAME_MAX];
    sbcam_unique_label(names, 3, 2, label, SBCAM_DEVICE_NAME_MAX);
    assert(wcscmp(label, L"Camera (3)") == 0);
    wchar_t solo[1][SBCAM_DEVICE_NAME_MAX] = { L"USB Camera" };
    sbcam_unique_label(solo, 1, 0, label, SBCAM_DEVICE_NAME_MAX);
    assert(wcscmp(label, L"USB Camera") == 0);

    assert(sbcam_next_device(0, 2) == 1);
    assert(sbcam_next_device(1, 2) == 0);
    assert(sbcam_next_device(7, 0) == 0);

    // Windows AppPrivacy policy: 0 user control, 1 force allow, 2 force deny; unknown is user control.
    assert(sbcam_privacy_policy_decision(0u) == SBCAM_PRIVACY_USER_CONTROL);
    assert(sbcam_privacy_policy_decision(1u) == SBCAM_PRIVACY_FORCE_ALLOW);
    assert(sbcam_privacy_policy_decision(2u) == SBCAM_PRIVACY_FORCE_DENY);
    assert(sbcam_privacy_policy_decision(9u) == SBCAM_PRIVACY_USER_CONTROL);
    assert(sbcam_privacy_value_denied(L"Deny"));
    assert(sbcam_privacy_value_denied(L"deny"));
    assert(!sbcam_privacy_value_denied(L"Allow"));
    assert(!sbcam_privacy_value_denied(L""));
    assert(!sbcam_privacy_value_denied(NULL));

    // Open-time HRESULTs: preserve E_ACCESSDENIED from ActivateObject / MFCreateSourceReaderFromMediaSource
    // instead of collapsing it to E_FAIL, and map only access-denied errors to SBCAM_STATUS_DENIED.
    static_assert((int32_t)E_ACCESSDENIED == SBCAM_HR_E_ACCESSDENIED, "E_ACCESSDENIED value");
    static_assert((int32_t)E_FAIL == SBCAM_HR_E_FAIL, "E_FAIL value");
    assert((int32_t)HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) == SBCAM_HR_E_ACCESSDENIED);
    assert(sbcam_open_hresult((int32_t)E_ACCESSDENIED, false) == (int32_t)E_ACCESSDENIED);
    assert(sbcam_failure_status(sbcam_open_hresult((int32_t)E_ACCESSDENIED, false)) == SBCAM_STATUS_DENIED);
    assert(sbcam_failure_status(sbcam_open_hresult((int32_t)HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED), false)) == SBCAM_STATUS_DENIED);
    assert(sbcam_open_hresult((int32_t)S_OK, false) == (int32_t)E_FAIL);
    assert(sbcam_failure_status(sbcam_open_hresult((int32_t)S_OK, false)) == SBCAM_STATUS_NO_CAMERA);
    assert(sbcam_open_hresult((int32_t)S_OK, true) == (int32_t)S_OK);
    assert(sbcam_failure_status(sbcam_open_hresult((int32_t)E_FAIL, false)) == SBCAM_STATUS_NO_CAMERA);
    assert(sbcam_failure_status(sbcam_open_hresult((int32_t)E_OUTOFMEMORY, false)) == SBCAM_STATUS_NO_CAMERA);
    // MF_E_HW_MFT_FAILED_START_STREAMING (0xC00D3704) is a busy/hardware failure, not a privacy denial.
    assert(sbcam_failure_status(sbcam_open_hresult((int32_t)0xC00D3704u, false)) == SBCAM_STATUS_NO_CAMERA);
}

static bool file_is_png(const wchar_t *path, DWORD *size_out) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint8_t sig[8] = { 0 };
    DWORD n = 0u;
    bool ok = ReadFile(h, sig, sizeof(sig), &n, NULL) && n == sizeof(sig) &&
              sig[0] == 0x89u && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G';
    LARGE_INTEGER sz;
    if (GetFileSizeEx(h, &sz)) {
        if (size_out) *size_out = (DWORD)sz.QuadPart;
        if (sz.QuadPart <= 1000) ok = false;
    } else {
        ok = false;
    }
    CloseHandle(h);
    return ok;
}

static void test_synthetic_pipeline(void) {
    uint8_t buf[2048] = { 0 };
    uint64_t n = switchblade_mac_camera_devices(0u, buf, sizeof(buf));
    assert(n > 0u);
    char *text = (char *)buf;
    assert(strstr(text, "Built-in Camera (Preview)") != NULL);
    assert(strstr(text, "USB Camera (Preview)") != NULL);
    assert(strchr(text, '\n') != NULL);
    assert(switchblade_mac_camera_scan_read(0u, buf, sizeof(buf)) == 0);
    assert(buf[0] == 0u);

    uint8_t name[128] = { 0 };
    assert(switchblade_mac_camera_start(0u) == SBCAM_STATUS_LIVE);
    uint64_t packed = switchblade_mac_camera_status(0u, name, sizeof(name));
    assert((packed & 0xffu) == SBCAM_STATUS_LIVE);
    assert(strstr((char *)name, "Built-in Camera (Preview)") != NULL);
    // Starting/live start is idempotent: a repeated Enter must not tear down the preview.
    assert(switchblade_mac_camera_start(0u) == SBCAM_STATUS_LIVE);
    packed = switchblade_mac_camera_status(0u, name, sizeof(name));
    assert(strstr((char *)name, "Built-in Camera (Preview)") != NULL);
    uint64_t dims = switchblade_mac_camera_size(0u);
    assert(((dims >> 32) & 0xffffffffu) == SBCAM_PREVIEW_W);
    assert((dims & 0xffffffffu) == SBCAM_PREVIEW_H);

    assert(switchblade_mac_camera_switch(0u) == SBCAM_STATUS_LIVE);
    packed = switchblade_mac_camera_status(0u, name, sizeof(name));
    assert(strstr((char *)name, "USB Camera (Preview)") != NULL);
    assert(switchblade_mac_camera_switch(0u) == SBCAM_STATUS_LIVE);
    packed = switchblade_mac_camera_status(0u, name, sizeof(name));
    assert(strstr((char *)name, "Built-in Camera (Preview)") != NULL);
    assert(switchblade_mac_camera_select(0u, 1u) == SBCAM_STATUS_LIVE);
    packed = switchblade_mac_camera_status(0u, name, sizeof(name));
    assert(strstr((char *)name, "USB Camera (Preview)") != NULL);
    assert(switchblade_mac_camera_start(0u) == SBCAM_STATUS_LIVE);
    packed = switchblade_mac_camera_status(0u, name, sizeof(name));
    assert(strstr((char *)name, "USB Camera (Preview)") != NULL);

    // Repeated synthetic stop/start stays live and deterministic; stop is idempotent.
    for (int i = 0; i < 4; i++) {
        assert(switchblade_mac_camera_switch(0u) == SBCAM_STATUS_LIVE);
        switchblade_mac_camera_stop(0u);
        packed = switchblade_mac_camera_status(0u, name, sizeof(name));
        assert((packed & 0xffu) == SBCAM_STATUS_IDLE);
        switchblade_mac_camera_stop(0u);
        assert(switchblade_mac_camera_start(0u) == SBCAM_STATUS_LIVE);
        packed = switchblade_mac_camera_status(0u, name, sizeof(name));
        assert((packed & 0xffu) == SBCAM_STATUS_LIVE && name[0] != 0u);
    }

    wchar_t tmp[1024];
    DWORD tlen = GetTempPathW((DWORD)(sizeof(tmp) / sizeof(tmp[0])), tmp);
    assert(tlen > 0u && tlen < (DWORD)(sizeof(tmp) / sizeof(tmp[0])));
    wchar_t dir[1024];
    assert(swprintf(dir, 1024u, L"%lssb-camera-test-%lu", tmp, (unsigned long)GetCurrentProcessId()) > 0);
    (void)RemoveDirectoryW(dir);
    assert(CreateDirectoryW(dir, NULL));
    char dir_utf8[1024];
    int dir_len = WideCharToMultiByte(CP_UTF8, 0, dir, -1, dir_utf8, (int)sizeof(dir_utf8), NULL, NULL);
    assert(dir_len > 1);

    uint8_t out[1024] = { 0 };
    uint64_t wrote = switchblade_mac_camera_snap(
        0u, (const uint8_t *)dir_utf8, (uint64_t)(dir_len - 1), out, sizeof(out));
    assert(wrote > 0u && wrote < sizeof(out));
    out[wrote] = 0u;
    wchar_t snap_path[1024];
    assert(MultiByteToWideChar(CP_UTF8, 0, (const char *)out, -1, snap_path, 1024) > 0);
    assert(wcsstr(snap_path, L"Switchblade-") != NULL);
    assert(wcslen(snap_path) > 4u && wcscmp(snap_path + wcslen(snap_path) - 4u, L".png") == 0);
    DWORD png_size = 0u;
    assert(file_is_png(snap_path, &png_size));
    assert(DeleteFileW(snap_path));
    assert(RemoveDirectoryW(dir));

    switchblade_mac_camera_stop(0u);
    switchblade_mac_camera_stop(0u);
    packed = switchblade_mac_camera_status(0u, name, sizeof(name));
    assert((packed & 0xffu) == SBCAM_STATUS_IDLE);
    dims = switchblade_mac_camera_size(0u);
    assert(((dims >> 32) & 0xffffffffu) == 1280u && (dims & 0xffffffffu) == 720u);
    assert(switchblade_mac_camera_snap(0u, NULL, 0u, out, sizeof(out)) == 0u);
}

int main(void) {
    // Media Foundation DLLs must stay unloaded until a real camera is opened or enumerated.
    assert(GetModuleHandleW(L"mfreadwrite.dll") == NULL);
    assert(GetModuleHandleW(L"mf.dll") == NULL);
    assert(GetModuleHandleW(L"mfplat.dll") == NULL);
    run_camera_win_core_tests();
    test_pure_helpers();
    test_synthetic_pipeline();
    assert(GetModuleHandleW(L"mfreadwrite.dll") == NULL);
    assert(GetModuleHandleW(L"mf.dll") == NULL);
    assert(GetModuleHandleW(L"mfplat.dll") == NULL);
    printf("camera_win: synthetic preview, switching, status and PNG snapshot PASSED\n");
    return 0;
}
