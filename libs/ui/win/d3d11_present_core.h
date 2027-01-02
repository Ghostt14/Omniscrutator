// Pure activation and fence-sequence helpers for the Windows D3D11 present bridge.
// Kept free of <windows.h> / Direct3D headers so tests can run on any host.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UI_WIN_AMD_VENDOR_ID 0x1002u

// Parses BLOOD_UI_D3D11_PRESENT: "0" -> 0, "1" -> 1, unset/empty/other -> -1.
static inline int ui_win_parse_d3d11_present_env(const char *val, size_t len) {
    if (!val || len != 1u) return -1;
    if (val[0] == '0') return 0;
    if (val[0] == '1') return 1;
    return -1;
}

// Decides whether a UiGpu surface should present through a D3D11-owned swapchain
// fed by a shared D3D12 texture so ID3D12CommandQueue never calls Present.
//   - headless: always false (no swapchain is created).
//   - env_override == 0: force off (escape hatch on AMD).
//   - env_override == 1: force on (enables testing on WARP and non-AMD GPUs).
//   - otherwise: AMD hardware only (!is_warp && vendor_id == 0x1002).
static inline bool ui_win_should_use_d3d11_present(
    uint32_t vendor_id,
    bool is_warp,
    bool headless,
    int env_override
) {
    if (headless) return false;
    if (env_override == 0) return false;
    if (env_override == 1) return true;
    return !is_warp && vendor_id == UI_WIN_AMD_VENDOR_ID;
}

// Monotonic two-fence counters shared between D3D12 and D3D11.
// Values are committed only after the corresponding Signal call succeeds so
// neither queue ever waits on an unsignaled value, and UINT64_MAX is reserved
// because D3D12 uses it as the device-removed GetCompletedValue sentinel.
typedef struct UiD3d11PresentSeq {
    uint64_t val_12_to_11;
    uint64_t val_11_to_12;
} UiD3d11PresentSeq;

static inline void ui_d3d11_seq_reset(UiD3d11PresentSeq *s) {
    if (!s) return;
    s->val_12_to_11 = 0uLL;
    s->val_11_to_12 = 0uLL;
}

// Returns the f_11_to_12 value D3D12 must wait on before writing the shared
// texture, or 0 when no prior D3D11 copy has been signaled.
static inline uint64_t ui_d3d11_seq_d12_wait_value(const UiD3d11PresentSeq *s) {
    return s ? s->val_11_to_12 : 0uLL;
}

static inline uint64_t ui_d3d11_seq_next_12_to_11(const UiD3d11PresentSeq *s) {
    if (!s || s->val_12_to_11 >= UINT64_MAX - 1uLL) return 0uLL;
    return s->val_12_to_11 + 1uLL;
}

static inline void ui_d3d11_seq_commit_12_to_11(UiD3d11PresentSeq *s, uint64_t val) {
    if (!s || val == 0uLL || val == UINT64_MAX) return;
    if (val > s->val_12_to_11) s->val_12_to_11 = val;
}

static inline uint64_t ui_d3d11_seq_next_11_to_12(const UiD3d11PresentSeq *s) {
    if (!s || s->val_11_to_12 >= UINT64_MAX - 1uLL) return 0uLL;
    return s->val_11_to_12 + 1uLL;
}

static inline void ui_d3d11_seq_commit_11_to_12(UiD3d11PresentSeq *s, uint64_t val) {
    if (!s || val == 0uLL || val == UINT64_MAX) return;
    if (val > s->val_11_to_12) s->val_11_to_12 = val;
}

// Present() normally flushes the D3D11 immediate context on S_OK (0). On any
// other HRESULT (errors or DXGI_STATUS_OCCLUDED), flush explicitly so a
// queued f_11_to_12 signal cannot stay stuck in the immediate context.
static inline bool ui_d3d11_seq_needs_flush_after_present(int32_t present_hr) {
    return present_hr != 0;
}
