// Pure D3D12 DXGI adapter selection helper for libs/ui/win/d3d12_win.c.
// Kept free of <windows.h> / <dxgi1_6.h> so tests/d3d12_adapter_win_test.c can
// exercise ranking, lazy enumeration, and fallback logic with zero GPU or HWND.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UI_WIN_ADAPTER_MAX_SCAN           64u
#define UI_WIN_PRIMARY_LUID_MAX           8u
#define UI_WIN_DXGI_ADAPTER_FLAG_SOFTWARE 2u
#define UI_WIN_MS_VENDOR_ID               0x1414u
#define UI_WIN_BASIC_RENDER_DEVICE_ID     0x008cu

typedef enum UiAdapterPickReason {
    UI_ADAPTER_PICK_NONE            = 0,
    UI_ADAPTER_PICK_PRIMARY_DISPLAY = 1,
    UI_ADAPTER_PICK_MIN_POWER       = 2,
    UI_ADAPTER_PICK_WARP            = 3,
    UI_ADAPTER_PICK_WARP_FORCED     = 4,
} UiAdapterPickReason;

typedef enum UiPrimaryDisplaySource {
    UI_PRIMARY_SOURCE_NONE = 0,
    UI_PRIMARY_SOURCE_CCD  = 1,
    UI_PRIMARY_SOURCE_DXGI = 2,
} UiPrimaryDisplaySource;

typedef struct UiAdapterLuid {
    uint32_t low;
    int32_t  high;
} UiAdapterLuid;

typedef struct UiAdapterInfo {
    uint32_t      vendor_id;
    uint32_t      device_id;
    uint32_t      flags;
    bool          desc_ok;
    UiAdapterLuid luid;
} UiAdapterInfo;

typedef struct UiAdapterOps {
    void *ctx;
    // Populate `out` for adapter `idx` in DXGI_GPU_PREFERENCE_MINIMUM_POWER order.
    // Returns false once `idx` is past the end (or enumeration fails).
    bool (*get_info)(void *ctx, uint32_t idx, UiAdapterInfo *out);
    // DXGI EnumOutputs fallback: true when adapter `idx` has an AttachedToDesktop output matching
    // the primary monitor. Called only on eligible hardware adapters when `primary_luids_valid`
    // is false (i.e. QueryDisplayConfig was unavailable).
    bool (*drives_primary)(void *ctx, uint32_t idx);
    // Attempt D3D12CreateDevice on adapter `idx`; returns true and retains the device on success.
    bool (*try_create)(void *ctx, uint32_t idx);
    // Attempt EnumWarpAdapter + D3D12CreateDevice; returns true and retains the device on success.
    bool (*try_create_warp)(void *ctx);
    // Kernel adapter LUID(s) driving the primary monitor from QueryDisplayConfig (CCD).
    // When `primary_luids_valid` is true, selection matches `UiAdapterInfo.luid` strictly against
    // `primary_luids[0..primary_luid_count)` and never calls `drives_primary`, so driver app
    // profiles that remap DXGI EnumOutputs (such as NVIDIA's built-in game profile for
    // switchblade.exe) cannot steer a hybrid laptop onto the dGPU.
    const UiAdapterLuid *primary_luids;
    uint32_t             primary_luid_count;
    bool                 primary_luids_valid;
} UiAdapterOps;

static inline const char *ui_win_adapter_reason_name(UiAdapterPickReason reason) {
    switch (reason) {
        case UI_ADAPTER_PICK_PRIMARY_DISPLAY: return "primary-display";
        case UI_ADAPTER_PICK_MIN_POWER:       return "min-power";
        case UI_ADAPTER_PICK_WARP:            return "warp-fallback";
        case UI_ADAPTER_PICK_WARP_FORCED:     return "warp-forced";
        case UI_ADAPTER_PICK_NONE:            return "none";
    }
    return "none";
}

static inline const char *ui_win_primary_source_name(UiPrimaryDisplaySource src) {
    switch (src) {
        case UI_PRIMARY_SOURCE_CCD:  return "ccd";
        case UI_PRIMARY_SOURCE_DXGI: return "dxgi";
        case UI_PRIMARY_SOURCE_NONE: return "none";
    }
    return "none";
}

static inline bool ui_win_luid_is_valid(UiAdapterLuid luid) {
    return luid.low != 0u || luid.high != 0;
}

static inline bool ui_win_luid_equal(UiAdapterLuid a, UiAdapterLuid b) {
    return a.low == b.low && a.high == b.high;
}

// Append a non-zero LUID to `list[0..*count)` if not already present and below `cap`.
static inline bool ui_win_luid_list_add(
    UiAdapterLuid *list,
    uint32_t *count,
    uint32_t cap,
    UiAdapterLuid luid
) {
    if (!list || !count || !ui_win_luid_is_valid(luid)) return false;
    for (uint32_t i = 0u; i < *count; i++) {
        if (ui_win_luid_equal(list[i], luid)) return false;
    }
    if (*count >= cap) return false;
    list[*count] = luid;
    (*count)++;
    return true;
}

static inline bool ui_win_luid_list_contains(
    const UiAdapterLuid *list,
    uint32_t count,
    UiAdapterLuid luid
) {
    if (!list || !ui_win_luid_is_valid(luid)) return false;
    for (uint32_t i = 0u; i < count; i++) {
        if (ui_win_luid_equal(list[i], luid)) return true;
    }
    return false;
}

// Skip software adapters and Microsoft Basic Render Driver (0x1414:0x008c), even when Windows
// omits DXGI_ADAPTER_FLAG_SOFTWARE on a display-only primary proxy (whose ResizeBuffers leaks
// 6 Event handles per resize), falling through to EnumWarpAdapter.
static inline bool ui_win_adapter_is_eligible(const UiAdapterInfo *info) {
    if (!info || !info->desc_ok) return false;
    if ((info->flags & UI_WIN_DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) return false;
    if (info->vendor_id == UI_WIN_MS_VENDOR_ID && info->device_id == UI_WIN_BASIC_RENDER_DEVICE_ID) {
        return false;
    }
    return true;
}

static inline bool ui_win_output_matches_monitor(bool attached_to_desktop, uintptr_t output_mon, uintptr_t target_mon) {
    return attached_to_desktop && target_mon != 0u && output_mon == target_mon;
}

// Select and create a D3D12 device:
//   1. If `prefer_warp`, go straight to WARP without enumerating hardware adapters.
//   2. Otherwise, if `has_primary_monitor`, prefer the first eligible hardware adapter (in
//      MINIMUM_POWER order) driving the primary monitor. Stops as soon as one succeeds, so a
//      hybrid laptop whose panel is wired to the iGPU never probes or wakes the dGPU.
//   3. Fall back to the remaining eligible hardware adapters in MINIMUM_POWER order (skipping
//      any primary-display adapter whose D3D12CreateDevice already failed, e.g. a display-only
//      virtual/indirect display adapter).
//   4. Fall back to WARP last.
// On a hardware pick, writes the winning index to `*out_idx` (when non-NULL); otherwise UINT32_MAX.
static inline UiAdapterPickReason ui_win_select_adapter(
    const UiAdapterOps *ops,
    bool prefer_warp,
    bool has_primary_monitor,
    uint32_t *out_idx
) {
    if (out_idx) *out_idx = UINT32_MAX;
    if (!ops) return UI_ADAPTER_PICK_NONE;

    if (prefer_warp) {
        if (ops->try_create_warp && ops->try_create_warp(ops->ctx)) {
            return UI_ADAPTER_PICK_WARP_FORCED;
        }
        return UI_ADAPTER_PICK_NONE;
    }

    uint64_t eligible_mask = 0u;
    uint64_t tried_mask = 0u;
    uint32_t scanned = 0u;
    bool exhausted = false;

    bool can_check_primary = has_primary_monitor && ops->get_info && ops->try_create &&
                             (ops->primary_luids_valid
                                  ? (ops->primary_luids != NULL && ops->primary_luid_count > 0u)
                                  : (ops->drives_primary != NULL));
    if (can_check_primary) {
        for (uint32_t idx = 0u; idx < UI_WIN_ADAPTER_MAX_SCAN; idx++) {
            UiAdapterInfo info = { 0 };
            if (!ops->get_info(ops->ctx, idx, &info)) {
                exhausted = true;
                break;
            }
            scanned = idx + 1u;
            if (!ui_win_adapter_is_eligible(&info)) continue;
            uint64_t bit = 1uLL << idx;
            eligible_mask |= bit;
            bool is_primary = ops->primary_luids_valid
                ? ui_win_luid_list_contains(ops->primary_luids, ops->primary_luid_count, info.luid)
                : ops->drives_primary(ops->ctx, idx);
            if (is_primary) {
                tried_mask |= bit;
                if (ops->try_create(ops->ctx, idx)) {
                    if (out_idx) *out_idx = idx;
                    return UI_ADAPTER_PICK_PRIMARY_DISPLAY;
                }
            }
        }
        if (scanned == UI_WIN_ADAPTER_MAX_SCAN) exhausted = true;
    }

    if (ops->get_info && ops->try_create) {
        for (uint32_t idx = 0u; idx < UI_WIN_ADAPTER_MAX_SCAN; idx++) {
            uint64_t bit = 1uLL << idx;
            if (idx < scanned) {
                if ((eligible_mask & bit) == 0u || (tried_mask & bit) != 0u) continue;
            } else {
                if (exhausted) break;
                UiAdapterInfo info = { 0 };
                if (!ops->get_info(ops->ctx, idx, &info)) break;
                if (!ui_win_adapter_is_eligible(&info)) continue;
            }
            if (ops->try_create(ops->ctx, idx)) {
                if (out_idx) *out_idx = idx;
                return UI_ADAPTER_PICK_MIN_POWER;
            }
        }
    }

    if (ops->try_create_warp && ops->try_create_warp(ops->ctx)) {
        return UI_ADAPTER_PICK_WARP;
    }
    return UI_ADAPTER_PICK_NONE;
}
