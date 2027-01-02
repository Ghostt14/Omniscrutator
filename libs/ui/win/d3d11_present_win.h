// D3D12 -> D3D11 present bridge for libs/ui/win/d3d12_win.c.
//
// On AMD hardware (or when BLOOD_UI_D3D11_PRESENT=1), owns the DXGI swapchain
// with a lazily loaded ID3D11Device5 on the same adapter LUID as ID3D12Device
// so ID3D12CommandQueue never calls Present. D3D12 renders into a single
// D3D12_HEAP_FLAG_SHARED BGRA8_UNORM texture, transitions it back to COMMON,
// and synchronizes with D3D11 purely on the GPU via two shared NT-handle fences.
#pragma once

#include <windows.h>
#include <d3d12.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "d3d11_present_core.h"

_Static_assert(
    D3D12_RESOURCE_STATE_COMMON == D3D12_RESOURCE_STATE_PRESENT &&
    D3D12_RESOURCE_STATE_COMMON == 0,
    "D3D12 COMMON and PRESENT resource states must both equal 0"
);

// Exact official Windows SDK IIDs, defined locally so d3d11.dll stays strictly
// dynamic with no d3d11.lib link dependency.
static const GUID UI_IID_ID3D11Texture2D = {
    0x6f15aaf2u, 0xd208u, 0x4e89u, { 0x9au, 0xb4u, 0x48u, 0x95u, 0x35u, 0xd3u, 0x4fu, 0x9cu }
};
static const GUID UI_IID_ID3D11Device5 = {
    0x8ffde202u, 0xa0e7u, 0x45dfu, { 0x9eu, 0x01u, 0xe8u, 0x37u, 0x80u, 0x1bu, 0x5eu, 0xa0u }
};
static const GUID UI_IID_ID3D11DeviceContext4 = {
    0x917600dau, 0xf58cu, 0x4c33u, { 0x98u, 0xd8u, 0x3eu, 0x15u, 0xb3u, 0x90u, 0xfau, 0x24u }
};
static const GUID UI_IID_ID3D11Fence = {
    0xaffde9d1u, 0x1df7u, 0x4bb7u, { 0x8au, 0x34u, 0x0fu, 0x46u, 0x25u, 0x1du, 0xabu, 0x80u }
};

#define UI_D3D11_RELEASE(p) do { \
    if (p) { \
        ((IUnknown *)(p))->lpVtbl->Release((IUnknown *)(p)); \
        (p) = NULL; \
    } \
} while (0)

typedef HRESULT (WINAPI *UiPfnD3D11CreateDevice)(
    IDXGIAdapter *pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL *pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    ID3D11Device **ppDevice,
    D3D_FEATURE_LEVEL *pFeatureLevel,
    ID3D11DeviceContext **ppImmediateContext
);

typedef struct UiD3d11Present {
    bool                  active;
    ID3D11Device5        *dev11;
    ID3D11DeviceContext4 *ctx11;
    ID3D12Resource       *tex12;
    ID3D11Texture2D      *tex11;
    uint32_t              tex_w;
    uint32_t              tex_h;
    ID3D12Fence          *f_12_to_11_d12;
    ID3D11Fence          *f_12_to_11_d11;
    ID3D12Fence          *f_11_to_12_d12;
    ID3D11Fence          *f_11_to_12_d11;
    UiD3d11PresentSeq     seq;
#ifdef UI_WIN_TEST
    void (*test_copy)(void *, ID3D12Resource *, ID3D11DeviceContext4 *, ID3D11Texture2D *);
    void *test_copy_ctx;
#endif
} UiD3d11Present;

static SRWLOCK                g_ui_d3d11_lock = SRWLOCK_INIT;
static bool                   g_ui_d3d11_tried = false;
static UiPfnD3D11CreateDevice g_ui_d3d11_create_fn = NULL;

static UiPfnD3D11CreateDevice ui_d3d11_load_create_device(void) {
    AcquireSRWLockExclusive(&g_ui_d3d11_lock);
    if (!g_ui_d3d11_tried) {
        g_ui_d3d11_tried = true;
        // Keep d3d11.dll mapped for process lifetime so COM/DXGI teardown never
        // races with FreeLibrary (same pattern as d3dcompiler_47.dll).
        HMODULE mod = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mod) {
            g_ui_d3d11_create_fn = (UiPfnD3D11CreateDevice)(void *)GetProcAddress(mod, "D3D11CreateDevice");
        }
    }
    UiPfnD3D11CreateDevice fn = g_ui_d3d11_create_fn;
    ReleaseSRWLockExclusive(&g_ui_d3d11_lock);
    return fn;
}

static inline int ui_d3d11_present_env_override(void) {
    char buf[8];
    DWORD n = GetEnvironmentVariableA("BLOOD_UI_D3D11_PRESENT", buf, (DWORD)sizeof(buf));
    if (n == 0u || n >= (DWORD)sizeof(buf)) return -1;
    return ui_win_parse_d3d11_present_env(buf, (size_t)n);
}

static inline void ui_d3d11_present_log(const char *line) {
    if (!line) return;
    fputs(line, stderr);
    fflush(stderr);
    OutputDebugStringA(line);
}

static inline bool ui_d3d11_present_is_removed(const UiD3d11Present *b) {
    if (!b || !b->active || !b->dev11) return false;
    return b->dev11->lpVtbl->GetDeviceRemovedReason(b->dev11) != S_OK;
}

static inline void ui_d3d11_present_drop_texture(UiD3d11Present *b) {
    if (!b) return;
    UI_D3D11_RELEASE(b->tex11);
    UI_D3D11_RELEASE(b->tex12);
    b->tex_w = 0u;
    b->tex_h = 0u;
}

// Caller must have waited for D3D12 and D3D11 idle first.
static inline void ui_d3d11_present_prepare_resize(UiD3d11Present *b) {
    if (!b) return;
    ui_d3d11_present_drop_texture(b);
    if (b->ctx11) {
        b->ctx11->lpVtbl->ClearState(b->ctx11);
        b->ctx11->lpVtbl->Flush(b->ctx11);
    }
}

// Caller should release the DXGI swapchain before destroying the bridge.
static inline void ui_d3d11_present_destroy(UiD3d11Present *b) {
    if (!b) return;
    ui_d3d11_present_drop_texture(b);
    if (b->ctx11) {
        b->ctx11->lpVtbl->ClearState(b->ctx11);
        b->ctx11->lpVtbl->Flush(b->ctx11);
    }
    UI_D3D11_RELEASE(b->f_12_to_11_d11);
    UI_D3D11_RELEASE(b->f_11_to_12_d11);
    UI_D3D11_RELEASE(b->ctx11);
    UI_D3D11_RELEASE(b->dev11);
    UI_D3D11_RELEASE(b->f_12_to_11_d12);
    UI_D3D11_RELEASE(b->f_11_to_12_d12);
    memset(b, 0, sizeof(*b));
}

static bool ui_d3d11_open_shared_fence(
    ID3D12Device *dev12,
    ID3D11Device5 *dev11,
    ID3D12Fence **out_f12,
    ID3D11Fence **out_f11,
    const char **out_stage,
    HRESULT *out_hr
) {
    *out_f12 = NULL;
    *out_f11 = NULL;
    ID3D12Fence *f12 = NULL;
    HRESULT hr = dev12->lpVtbl->CreateFence(
        dev12, 0uLL, D3D12_FENCE_FLAG_SHARED, &IID_ID3D12Fence, (void **)&f12
    );
    if (FAILED(hr) || !f12) {
        UI_D3D11_RELEASE(f12);
        *out_stage = "CreateFence";
        *out_hr = FAILED(hr) ? hr : E_FAIL;
        return false;
    }
    HANDLE h = NULL;
    hr = dev12->lpVtbl->CreateSharedHandle(
        dev12, (ID3D12DeviceChild *)f12, NULL, GENERIC_ALL, NULL, &h
    );
    if (FAILED(hr) || !h) {
        if (h) CloseHandle(h);
        UI_D3D11_RELEASE(f12);
        *out_stage = "CreateSharedHandle(fence)";
        *out_hr = FAILED(hr) ? hr : E_FAIL;
        return false;
    }
    ID3D11Fence *f11 = NULL;
    hr = dev11->lpVtbl->OpenSharedFence(dev11, h, &UI_IID_ID3D11Fence, (void **)&f11);
    CloseHandle(h);
    if (FAILED(hr) || !f11) {
        UI_D3D11_RELEASE(f11);
        UI_D3D11_RELEASE(f12);
        *out_stage = "OpenSharedFence";
        *out_hr = FAILED(hr) ? hr : E_FAIL;
        return false;
    }
    *out_f12 = f12;
    *out_f11 = f11;
    return true;
}

static bool ui_d3d11_present_init(
    UiD3d11Present *b,
    IDXGIFactory6 *factory,
    ID3D12Device *dev12,
    LUID adapter_luid,
    bool has_adapter_luid,
    bool is_warp,
    bool enable_debug,
    const char **out_stage,
    HRESULT *out_hr
) {
    const char *stage = "init";
    HRESULT hr = E_FAIL;
    if (!b) return false;
    memset(b, 0, sizeof(*b));
    if (!factory || !dev12 || !has_adapter_luid) {
        stage = "adapter-luid";
        hr = E_INVALIDARG;
        goto fail;
    }

    UiPfnD3D11CreateDevice create_fn = ui_d3d11_load_create_device();
    if (!create_fn) {
        stage = "LoadLibrary(d3d11.dll)";
        hr = HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
        goto fail;
    }

    IDXGIAdapter1 *adapter = NULL;
    hr = factory->lpVtbl->EnumAdapterByLuid(
        factory, adapter_luid, &IID_IDXGIAdapter1, (void **)&adapter
    );
    if ((FAILED(hr) || !adapter) && is_warp) {
        UI_D3D11_RELEASE(adapter);
        HRESULT whr = factory->lpVtbl->EnumWarpAdapter(factory, &IID_IDXGIAdapter1, (void **)&adapter);
        if (SUCCEEDED(whr) && adapter) {
            DXGI_ADAPTER_DESC1 wd;
            memset(&wd, 0, sizeof(wd));
            if (FAILED(adapter->lpVtbl->GetDesc1(adapter, &wd)) ||
                wd.AdapterLuid.LowPart != adapter_luid.LowPart ||
                wd.AdapterLuid.HighPart != adapter_luid.HighPart) {
                UI_D3D11_RELEASE(adapter);
            } else {
                hr = S_OK;
            }
        }
    }
    if (FAILED(hr) || !adapter) {
        UI_D3D11_RELEASE(adapter);
        stage = "EnumAdapterByLuid";
        if (SUCCEEDED(hr)) hr = E_FAIL;
        goto fail;
    }

    static const D3D_FEATURE_LEVEL k_levels[2] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    UINT base_flags = (UINT)D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    UINT flags = base_flags | (enable_debug ? (UINT)D3D11_CREATE_DEVICE_DEBUG : 0u);
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    hr = create_fn(
        (IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
        flags, k_levels, 2u, D3D11_SDK_VERSION, &dev, NULL, &ctx
    );
    if ((FAILED(hr) || !dev || !ctx) && enable_debug) {
        UI_D3D11_RELEASE(ctx);
        UI_D3D11_RELEASE(dev);
        hr = create_fn(
            (IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
            base_flags, k_levels, 2u, D3D11_SDK_VERSION, &dev, NULL, &ctx
        );
    }
    UI_D3D11_RELEASE(adapter);
    if (FAILED(hr) || !dev || !ctx) {
        UI_D3D11_RELEASE(ctx);
        UI_D3D11_RELEASE(dev);
        stage = "D3D11CreateDevice";
        if (SUCCEEDED(hr)) hr = E_FAIL;
        goto fail;
    }

    hr = dev->lpVtbl->QueryInterface(dev, &UI_IID_ID3D11Device5, (void **)&b->dev11);
    HRESULT chr = ctx->lpVtbl->QueryInterface(ctx, &UI_IID_ID3D11DeviceContext4, (void **)&b->ctx11);
    UI_D3D11_RELEASE(ctx);
    UI_D3D11_RELEASE(dev);
    if (FAILED(hr) || !b->dev11) {
        stage = "QueryInterface(ID3D11Device5)";
        if (SUCCEEDED(hr)) hr = E_NOINTERFACE;
        goto fail;
    }
    if (FAILED(chr) || !b->ctx11) {
        stage = "QueryInterface(ID3D11DeviceContext4)";
        hr = FAILED(chr) ? chr : E_NOINTERFACE;
        goto fail;
    }

    if (!ui_d3d11_open_shared_fence(
            dev12, b->dev11, &b->f_12_to_11_d12, &b->f_12_to_11_d11, &stage, &hr)) {
        goto fail;
    }
    if (!ui_d3d11_open_shared_fence(
            dev12, b->dev11, &b->f_11_to_12_d12, &b->f_11_to_12_d11, &stage, &hr)) {
        goto fail;
    }

    ui_d3d11_seq_reset(&b->seq);
    b->active = true;
    if (out_stage) *out_stage = NULL;
    if (out_hr) *out_hr = S_OK;
    return true;

fail:
    ui_d3d11_present_destroy(b);
    if (out_stage) *out_stage = stage;
    if (out_hr) *out_hr = hr;
    return false;
}

static bool ui_d3d11_present_create_texture(
    UiD3d11Present *b,
    ID3D12Device *dev12,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    const char **out_stage,
    HRESULT *out_hr
) {
    const char *stage = "create-texture";
    HRESULT hr = E_FAIL;
    if (!b || !b->active || !b->dev11 || !dev12 || width == 0u || height == 0u) {
        hr = E_INVALIDARG;
        goto fail;
    }
    ui_d3d11_present_drop_texture(b);

    D3D12_HEAP_PROPERTIES hp = {
        .Type = D3D12_HEAP_TYPE_DEFAULT,
        .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
        .CreationNodeMask = 1u,
        .VisibleNodeMask = 1u,
    };
    D3D12_RESOURCE_DESC rd = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Alignment = 0uLL,
        .Width = width,
        .Height = height,
        .DepthOrArraySize = 1u,
        .MipLevels = 1u,
        .Format = format,
        .SampleDesc = { 1u, 0u },
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
        // D3D11 imports this allocation as a shared texture. Allow a layout it
        // can read without D3D12-only render-target compression metadata.
        // The two fences still serialize every write and copy.
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                 D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
    };
    ID3D12Resource *tex12 = NULL;
    hr = dev12->lpVtbl->CreateCommittedResource(
        dev12, &hp, D3D12_HEAP_FLAG_SHARED, &rd,
        D3D12_RESOURCE_STATE_COMMON, NULL,
        &IID_ID3D12Resource, (void **)&tex12
    );
    if (FAILED(hr) || !tex12) {
        UI_D3D11_RELEASE(tex12);
        stage = "CreateCommittedResource(shared)";
        if (SUCCEEDED(hr)) hr = E_FAIL;
        goto fail;
    }

    HANDLE h = NULL;
    hr = dev12->lpVtbl->CreateSharedHandle(
        dev12, (ID3D12DeviceChild *)tex12, NULL, GENERIC_ALL, NULL, &h
    );
    if (FAILED(hr) || !h) {
        if (h) CloseHandle(h);
        UI_D3D11_RELEASE(tex12);
        stage = "CreateSharedHandle(texture)";
        if (SUCCEEDED(hr)) hr = E_FAIL;
        goto fail;
    }

    ID3D11Texture2D *tex11 = NULL;
    hr = b->dev11->lpVtbl->OpenSharedResource1(
        b->dev11, h, &UI_IID_ID3D11Texture2D, (void **)&tex11
    );
    CloseHandle(h);
    if (FAILED(hr) || !tex11) {
        UI_D3D11_RELEASE(tex11);
        UI_D3D11_RELEASE(tex12);
        stage = "OpenSharedResource1";
        if (SUCCEEDED(hr)) hr = E_FAIL;
        goto fail;
    }

    b->tex12 = tex12;
    b->tex11 = tex11;
    b->tex_w = width;
    b->tex_h = height;
    if (out_stage) *out_stage = NULL;
    if (out_hr) *out_hr = S_OK;
    return true;

fail:
    if (out_stage) *out_stage = stage;
    if (out_hr) *out_hr = hr;
    return false;
}

// Enqueues a GPU-side wait on queue12 so D3D12 cannot overwrite tex12 until
// D3D11 finishes copying the previous frame.
static inline HRESULT ui_d3d11_present_wait_before_d12(
    const UiD3d11Present *b,
    ID3D12CommandQueue *queue12
) {
    if (!b || !b->active) return S_OK;
    if (!queue12 || !b->f_11_to_12_d12) return E_INVALIDARG;
    uint64_t wait_val = ui_d3d11_seq_d12_wait_value(&b->seq);
    if (wait_val == 0uLL) return S_OK;
    return queue12->lpVtbl->Wait(queue12, b->f_11_to_12_d12, wait_val);
}

// Called immediately after queue12->ExecuteCommandLists has rendered into tex12
// and transitioned tex12 back to COMMON/PRESENT. Signals D3D12->D3D11, waits
// and copies tex11 -> swapchain buffer 0 on D3D11, signals D3D11->D3D12, and
// calls Present on the D3D11-owned swapchain. Sets *out_sync_ok to true once
// both fence signals were enqueued cleanly.
static HRESULT ui_d3d11_present_submit(
    UiD3d11Present *b,
    ID3D12CommandQueue *queue12,
    IDXGISwapChain3 *sc,
    UINT sync_interval,
    UINT present_flags,
    bool *out_sync_ok
) {
    if (out_sync_ok) *out_sync_ok = false;
    if (!b || !b->active || !b->dev11 || !b->ctx11 || !b->tex11 ||
        !b->f_12_to_11_d12 || !b->f_12_to_11_d11 || !b->f_11_to_12_d11 ||
        !queue12 || !sc) {
        return E_INVALIDARG;
    }

    uint64_t next_12 = ui_d3d11_seq_next_12_to_11(&b->seq);
    if (next_12 == 0uLL) return E_FAIL;
    HRESULT hr = queue12->lpVtbl->Signal(queue12, b->f_12_to_11_d12, next_12);
    if (FAILED(hr)) {
        return ui_d3d11_present_is_removed(b) ? DXGI_ERROR_DEVICE_REMOVED : hr;
    }
    ui_d3d11_seq_commit_12_to_11(&b->seq, next_12);

    hr = b->ctx11->lpVtbl->Wait(b->ctx11, b->f_12_to_11_d11, next_12);
    if (FAILED(hr)) {
        return ui_d3d11_present_is_removed(b) ? DXGI_ERROR_DEVICE_REMOVED : hr;
    }

    // D3D11 flip-model swapchains always expose the current backbuffer at index 0.
    ID3D11Texture2D *bb11 = NULL;
    hr = sc->lpVtbl->GetBuffer(sc, 0u, &UI_IID_ID3D11Texture2D, (void **)&bb11);
    if (FAILED(hr) || !bb11) {
        UI_D3D11_RELEASE(bb11);
        b->ctx11->lpVtbl->Flush(b->ctx11);
        if (ui_d3d11_present_is_removed(b)) return DXGI_ERROR_DEVICE_REMOVED;
        return FAILED(hr) ? hr : E_FAIL;
    }

    // FLIP_DISCARD discards prior backbuffer contents, so always copy the full frame.
    b->ctx11->lpVtbl->CopyResource(b->ctx11, (ID3D11Resource *)bb11, (ID3D11Resource *)b->tex11);
#ifdef UI_WIN_TEST
    // Capture buffer 0 before Present rotates it. Leave tex12's barriers untouched.
    if (b->test_copy) b->test_copy(b->test_copy_ctx, b->tex12, b->ctx11, bb11);
#endif
    UI_D3D11_RELEASE(bb11);

    uint64_t next_11 = ui_d3d11_seq_next_11_to_12(&b->seq);
    if (next_11 == 0uLL) {
        b->ctx11->lpVtbl->Flush(b->ctx11);
        return E_FAIL;
    }
    hr = b->ctx11->lpVtbl->Signal(b->ctx11, b->f_11_to_12_d11, next_11);
    if (FAILED(hr)) {
        b->ctx11->lpVtbl->Flush(b->ctx11);
        return ui_d3d11_present_is_removed(b) ? DXGI_ERROR_DEVICE_REMOVED : hr;
    }
    ui_d3d11_seq_commit_11_to_12(&b->seq, next_11);
    if (out_sync_ok) *out_sync_ok = true;

    HRESULT phr = sc->lpVtbl->Present(sc, sync_interval, present_flags);
    if (ui_d3d11_seq_needs_flush_after_present((int32_t)phr)) {
        b->ctx11->lpVtbl->Flush(b->ctx11);
    }
    if (FAILED(phr) && ui_d3d11_present_is_removed(b)) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    return phr;
}

// Flushes D3D11 and waits (bounded) for f_11_to_12 to reach the latest signaled
// value. Skips waiting and returns false if either device has been removed.
static bool ui_d3d11_present_wait_idle(
    UiD3d11Present *b,
    ID3D12Device *dev12,
    HANDLE fence_ev,
    uint32_t timeout_ms,
    uint64_t (*now_us_fn)(void)
) {
    if (!b || !b->active) return true;
    if (ui_d3d11_present_is_removed(b)) return false;
    if (dev12 && dev12->lpVtbl->GetDeviceRemovedReason(dev12) != S_OK) return false;
    if (b->ctx11) b->ctx11->lpVtbl->Flush(b->ctx11);

    uint64_t target = b->seq.val_11_to_12;
    if (target == 0uLL || !b->f_11_to_12_d12) return true;

    uint64_t cur = b->f_11_to_12_d12->lpVtbl->GetCompletedValue(b->f_11_to_12_d12);
    if (cur == UINT64_MAX) return false;
    if (cur >= target) return true;
    if (!fence_ev || !now_us_fn) return false;

    uint64_t deadline_us = now_us_fn() + (uint64_t)timeout_ms * 1000uLL;
    (void)ResetEvent(fence_ev);
    if (FAILED(b->f_11_to_12_d12->lpVtbl->SetEventOnCompletion(b->f_11_to_12_d12, target, fence_ev))) {
        cur = b->f_11_to_12_d12->lpVtbl->GetCompletedValue(b->f_11_to_12_d12);
        return cur != UINT64_MAX && cur >= target;
    }
    for (;;) {
        cur = b->f_11_to_12_d12->lpVtbl->GetCompletedValue(b->f_11_to_12_d12);
        if (cur == UINT64_MAX) return false;
        if (cur >= target) return true;
        if (ui_d3d11_present_is_removed(b)) return false;
        if (dev12 && dev12->lpVtbl->GetDeviceRemovedReason(dev12) != S_OK) return false;
        uint64_t now = now_us_fn();
        if (now >= deadline_us) return false;
        uint64_t rem_us = deadline_us - now;
        DWORD rem_ms = (DWORD)((rem_us + 999uLL) / 1000uLL);
        if (rem_ms == 0u) rem_ms = 1u;
        DWORD wr = WaitForSingleObject(fence_ev, rem_ms);
        if (wr != WAIT_OBJECT_0) {
            cur = b->f_11_to_12_d12->lpVtbl->GetCompletedValue(b->f_11_to_12_d12);
            return cur != UINT64_MAX && cur >= target;
        }
    }
}
