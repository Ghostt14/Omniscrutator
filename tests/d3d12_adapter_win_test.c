// Standalone headless C23 unit tests for libs/ui/win/adapter_select_win.h.
// Zero GPU/DXGI calls, zero windows, zero input, zero network.
#include "adapter_select_win.h"
#include "d3d11_present_core.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct FakeOutput {
    bool      attached;
    uintptr_t mon;
} FakeOutput;

typedef struct FakeAdapter {
    UiAdapterInfo info;
    FakeOutput    outputs[4];
    uint32_t      output_count;
    bool          create_ok;
} FakeAdapter;

typedef struct FakeDxgi {
    const FakeAdapter *adapters;
    uint32_t           count;
    uintptr_t          primary_mon;
    bool               warp_ok;
    uint32_t           info_calls[16];
    uint32_t           output_calls[16];
    uint32_t           create_calls[16];
    uint32_t           create_order[16];
    uint32_t           create_total;
    uint32_t           warp_calls;
} FakeDxgi;

static bool fake_get_info(void *ctx, uint32_t idx, UiAdapterInfo *out) {
    FakeDxgi *f = (FakeDxgi *)ctx;
    if (idx < 16u) f->info_calls[idx]++;
    if (idx >= f->count) return false;
    *out = f->adapters[idx].info;
    return true;
}

static bool fake_drives_primary(void *ctx, uint32_t idx) {
    FakeDxgi *f = (FakeDxgi *)ctx;
    assert(idx < f->count);
    if (idx < 16u) f->output_calls[idx]++;
    const FakeAdapter *a = &f->adapters[idx];
    for (uint32_t i = 0u; i < a->output_count; i++) {
        if (ui_win_output_matches_monitor(a->outputs[i].attached, a->outputs[i].mon, f->primary_mon)) {
            return true;
        }
    }
    return false;
}

static bool fake_try_create(void *ctx, uint32_t idx) {
    FakeDxgi *f = (FakeDxgi *)ctx;
    assert(idx < f->count);
    if (idx < 16u) f->create_calls[idx]++;
    if (f->create_total < 16u) f->create_order[f->create_total] = idx;
    f->create_total++;
    return f->adapters[idx].create_ok;
}

static bool fake_try_warp(void *ctx) {
    FakeDxgi *f = (FakeDxgi *)ctx;
    f->warp_calls++;
    return f->warp_ok;
}

static UiAdapterOps make_ops(FakeDxgi *f) {
    return (UiAdapterOps){
        .ctx = f,
        .get_info = fake_get_info,
        .drives_primary = fake_drives_primary,
        .try_create = fake_try_create,
        .try_create_warp = fake_try_warp,
    };
}

static UiAdapterOps make_ccd_ops(FakeDxgi *f, const UiAdapterLuid *luids, uint32_t count) {
    UiAdapterOps ops = make_ops(f);
    ops.primary_luids = luids;
    ops.primary_luid_count = count;
    ops.primary_luids_valid = true;
    return ops;
}

static UiAdapterInfo hw(uint32_t vendor, uint32_t device) {
    return (UiAdapterInfo){ .vendor_id = vendor, .device_id = device, .flags = 0u, .desc_ok = true };
}

static UiAdapterInfo hw_luid(uint32_t vendor, uint32_t device, uint32_t low, int32_t high) {
    return (UiAdapterInfo){
        .vendor_id = vendor,
        .device_id = device,
        .flags = 0u,
        .desc_ok = true,
        .luid = { .low = low, .high = high },
    };
}

int main(void) {
    const uintptr_t MON_PRIMARY = 0x1001u;
    const uintptr_t MON_SECOND  = 0x1002u;

    // 1. Desktop with iGPU (min-power idx 0, no outputs) + dGPU (idx 1, drives primary):
    //    picks dGPU without creating a D3D12 device on the iGPU.
    {
        const FakeAdapter list[] = {
            { .info = hw(0x8086u, 0x4680u), .output_count = 0u, .create_ok = true },
            { .info = hw(0x10deu, 0x2482u), .outputs = { { true, MON_SECOND }, { true, MON_PRIMARY } }, .output_count = 2u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ops(&f);
        uint32_t picked = 0u;
        UiAdapterPickReason r = ui_win_select_adapter(&ops, false, true, &picked);
        assert(r == UI_ADAPTER_PICK_PRIMARY_DISPLAY && picked == 1u);
        assert(f.create_calls[0] == 0u && f.create_calls[1] == 1u && f.warp_calls == 0u);
    }

    // 2. Hybrid laptop with panel wired to iGPU (idx 0): picks iGPU and never probes/wakes dGPU (idx 1).
    {
        const FakeAdapter list[] = {
            { .info = hw(0x8086u, 0xa7a0u), .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = true },
            { .info = hw(0x10deu, 0x28e0u), .output_count = 0u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ops(&f);
        uint32_t picked = 99u;
        UiAdapterPickReason r = ui_win_select_adapter(&ops, false, true, &picked);
        assert(r == UI_ADAPTER_PICK_PRIMARY_DISPLAY && picked == 0u);
        assert(f.info_calls[1] == 0u && f.output_calls[1] == 0u && f.create_calls[1] == 0u);
        assert(f.warp_calls == 0u);
    }

    // 3. Docked hybrid laptop: iGPU drives secondary panel, dGPU drives primary external monitor.
    {
        const FakeAdapter list[] = {
            { .info = hw(0x1002u, 0x164eu), .outputs = { { true, MON_SECOND } }, .output_count = 1u, .create_ok = true },
            { .info = hw(0x10deu, 0x2782u), .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ops(&f);
        uint32_t picked = 0u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_PRIMARY_DISPLAY);
        assert(picked == 1u && f.create_calls[0] == 0u && f.create_calls[1] == 1u);
    }

    // 4. Detached output (AttachedToDesktop == false) does not count as driving the primary monitor.
    {
        const FakeAdapter list[] = {
            { .info = hw(0x8086u, 0x4680u), .output_count = 0u, .create_ok = true },
            { .info = hw(0x10deu, 0x2482u), .outputs = { { false, MON_PRIMARY } }, .output_count = 1u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ops(&f);
        uint32_t picked = 99u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_MIN_POWER);
        assert(picked == 0u && f.create_calls[0] == 1u && f.create_calls[1] == 0u);
    }

    // 5. Software adapter, Basic Render Driver (even without SOFTWARE flag), and failed GetDesc1 are skipped.
    {
        const FakeAdapter list[] = {
            { .info = { .vendor_id = 0x1234u, .device_id = 0x0001u, .flags = UI_WIN_DXGI_ADAPTER_FLAG_SOFTWARE, .desc_ok = true },
              .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = true },
            { .info = { .vendor_id = UI_WIN_MS_VENDOR_ID, .device_id = UI_WIN_BASIC_RENDER_DEVICE_ID, .flags = 0u, .desc_ok = true },
              .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = true },
            { .info = { .vendor_id = 0x8086u, .device_id = 0x4680u, .flags = 0u, .desc_ok = false },
              .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = true },
            { .info = hw(0x10deu, 0x2782u), .output_count = 0u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 4u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ops(&f);
        uint32_t picked = 0u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_MIN_POWER);
        assert(picked == 3u);
        for (uint32_t i = 0u; i < 3u; i++) {
            assert(f.output_calls[i] == 0u && f.create_calls[i] == 0u);
        }
        assert(f.create_calls[3] == 1u && f.warp_calls == 0u);
    }

    // 6. Primary-output virtual/indirect display adapter failing D3D12CreateDevice falls back to
    //    MINIMUM_POWER hardware adapter (even when ordered earlier) without retrying the failure.
    {
        const FakeAdapter list[] = {
            { .info = hw(0x8086u, 0x4680u), .output_count = 0u, .create_ok = true },
            { .info = hw(0x1bddu, 0x0001u), .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = false },
            { .info = hw(0x10deu, 0x2504u), .output_count = 0u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 3u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ops(&f);
        uint32_t picked = 99u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_MIN_POWER);
        assert(picked == 0u);
        assert(f.create_calls[0] == 1u && f.create_calls[1] == 1u && f.create_calls[2] == 0u);
        assert(f.create_total == 2u && f.create_order[0] == 1u && f.create_order[1] == 0u);
        // Pass 2 reuses Pass 1's scan instead of re-enumerating.
        assert(f.info_calls[0] == 1u && f.info_calls[1] == 1u && f.info_calls[2] == 1u);

        // And when the failing primary-output adapter is at index 0, Pass 2 skips it (no retry).
        const FakeAdapter list2[] = {
            { .info = hw(0x1bddu, 0x0001u), .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = false },
            { .info = hw(0x8086u, 0x4680u), .output_count = 0u, .create_ok = true },
        };
        FakeDxgi f2 = { .adapters = list2, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops2 = make_ops(&f2);
        assert(ui_win_select_adapter(&ops2, false, true, &picked) == UI_ADAPTER_PICK_MIN_POWER);
        assert(picked == 1u && f2.create_calls[0] == 1u && f2.create_calls[1] == 1u);
    }

    // 7. No-output / headless (has_primary_monitor == false) uses MINIMUM_POWER without EnumOutputs.
    {
        const FakeAdapter list[] = {
            { .info = hw(0x8086u, 0x4680u), .output_count = 0u, .create_ok = true },
            { .info = hw(0x10deu, 0x2482u), .output_count = 0u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = 0u, .warp_ok = true };
        UiAdapterOps ops = make_ops(&f);
        uint32_t picked = 99u;
        assert(ui_win_select_adapter(&ops, false, false, &picked) == UI_ADAPTER_PICK_MIN_POWER);
        assert(picked == 0u && f.output_calls[0] == 0u && f.info_calls[1] == 0u);
        assert(!ui_win_output_matches_monitor(true, 0u, 0u));
    }

    // 8. Only software / failing hardware adapters -> WARP fallback; WARP failure -> NONE.
    {
        const FakeAdapter list[] = {
            { .info = { .vendor_id = UI_WIN_MS_VENDOR_ID, .device_id = UI_WIN_BASIC_RENDER_DEVICE_ID,
                        .flags = UI_WIN_DXGI_ADAPTER_FLAG_SOFTWARE, .desc_ok = true },
              .output_count = 0u, .create_ok = true },
            { .info = hw(0x1bddu, 0x0001u), .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = false },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ops(&f);
        uint32_t picked = 0u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_WARP);
        assert(picked == UINT32_MAX && f.create_calls[1] == 1u && f.warp_calls == 1u);

        FakeDxgi f2 = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = false };
        UiAdapterOps ops2 = make_ops(&f2);
        assert(ui_win_select_adapter(&ops2, false, true, &picked) == UI_ADAPTER_PICK_NONE);
        assert(picked == UINT32_MAX && f2.warp_calls == 1u);
    }

    // 9. Forced WARP override skips all hardware enumeration and creation.
    {
        const FakeAdapter list[] = {
            { .info = hw(0x10deu, 0x2782u), .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 1u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ops(&f);
        uint32_t picked = 0u;
        assert(ui_win_select_adapter(&ops, true, true, &picked) == UI_ADAPTER_PICK_WARP_FORCED);
        assert(picked == UINT32_MAX && f.info_calls[0] == 0u && f.create_total == 0u && f.warp_calls == 1u);
    }

    // 10. Reason labels are distinct and non-empty for diagnostics logging.
    assert(strcmp(ui_win_adapter_reason_name(UI_ADAPTER_PICK_PRIMARY_DISPLAY), "primary-display") == 0);
    assert(strcmp(ui_win_adapter_reason_name(UI_ADAPTER_PICK_MIN_POWER), "min-power") == 0);
    assert(strcmp(ui_win_adapter_reason_name(UI_ADAPTER_PICK_WARP), "warp-fallback") == 0);
    assert(strcmp(ui_win_adapter_reason_name(UI_ADAPTER_PICK_WARP_FORCED), "warp-forced") == 0);
    assert(strcmp(ui_win_adapter_reason_name(UI_ADAPTER_PICK_NONE), "none") == 0);

    assert(strcmp(ui_win_primary_source_name(UI_PRIMARY_SOURCE_CCD), "ccd") == 0);
    assert(strcmp(ui_win_primary_source_name(UI_PRIMARY_SOURCE_DXGI), "dxgi") == 0);
    assert(strcmp(ui_win_primary_source_name(UI_PRIMARY_SOURCE_NONE), "none") == 0);

    // 11. Hybrid laptop with spoofed DXGI EnumOutputs (NVIDIA game profile for switchblade.exe):
    //     DXGI lists the primary monitor on the dGPU, while CCD reports the iGPU LUID.
    //     Selection picks the iGPU, never calls EnumOutputs, and never probes/wakes the dGPU.
    {
        const UiAdapterLuid igpu_luid = { .low = 0x00012345u, .high = 0 };
        const FakeAdapter list[] = {
            { .info = hw_luid(0x8086u, 0x7d55u, igpu_luid.low, igpu_luid.high),
              .output_count = 0u, .create_ok = true },
            { .info = hw_luid(0x10deu, 0x2dd8u, 0x00019999u, 0),
              .outputs = { { true, MON_PRIMARY }, { true, MON_SECOND } }, .output_count = 2u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ccd_ops(&f, &igpu_luid, 1u);
        uint32_t picked = 99u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_PRIMARY_DISPLAY);
        assert(picked == 0u);
        assert(f.output_calls[0] == 0u && f.output_calls[1] == 0u);
        assert(f.info_calls[1] == 0u && f.create_calls[0] == 1u && f.create_calls[1] == 0u);
    }

    // 12. Even if DXGI orders the dGPU before the iGPU, CCD LUID still selects the iGPU without
    //     calling EnumOutputs or creating a D3D12 device on the dGPU.
    {
        const UiAdapterLuid igpu_luid = { .low = 0x00012345u, .high = 0 };
        const FakeAdapter list[] = {
            { .info = hw_luid(0x10deu, 0x2dd8u, 0x00019999u, 0),
              .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = true },
            { .info = hw_luid(0x8086u, 0x7d55u, igpu_luid.low, igpu_luid.high),
              .output_count = 0u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ccd_ops(&f, &igpu_luid, 1u);
        uint32_t picked = 99u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_PRIMARY_DISPLAY);
        assert(picked == 1u);
        assert(f.output_calls[0] == 0u && f.output_calls[1] == 0u);
        assert(f.create_calls[0] == 0u && f.create_calls[1] == 1u);
    }

    // 13. Desktop / docked laptop where CCD confirms the primary monitor is wired to the dGPU
    //     (including a non-zero negative HighPart): picks the dGPU without calling EnumOutputs.
    {
        const UiAdapterLuid dgpu_luid = { .low = 0x00012345u, .high = -7 };
        const FakeAdapter list[] = {
            { .info = hw_luid(0x8086u, 0x4680u, 0x00012345u, 0), .output_count = 0u, .create_ok = true },
            { .info = hw_luid(0x10deu, 0x2782u, dgpu_luid.low, dgpu_luid.high), .output_count = 0u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ccd_ops(&f, &dgpu_luid, 1u);
        uint32_t picked = 99u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_PRIMARY_DISPLAY);
        assert(picked == 1u && f.create_calls[0] == 0u && f.create_calls[1] == 1u);
        assert(f.output_calls[0] == 0u && f.output_calls[1] == 0u);
    }

    // 14. Cross-adapter clone: CCD lists dGPU then iGPU; MINIMUM_POWER order picks iGPU first.
    //     If the first cloned adapter fails D3D12CreateDevice, the second cloned adapter wins.
    {
        const UiAdapterLuid clone_luids[] = {
            { .low = 0x200u, .high = 0 },
            { .low = 0x100u, .high = 0 },
        };
        const FakeAdapter list[] = {
            { .info = hw_luid(0x8086u, 0x7d55u, 0x100u, 0), .create_ok = true },
            { .info = hw_luid(0x10deu, 0x2dd8u, 0x200u, 0), .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ccd_ops(&f, clone_luids, 2u);
        uint32_t picked = 99u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_PRIMARY_DISPLAY);
        assert(picked == 0u && f.info_calls[1] == 0u && f.create_calls[1] == 0u);

        const FakeAdapter list2[] = {
            { .info = hw_luid(0x1bddu, 0x0001u, 0x100u, 0), .create_ok = false },
            { .info = hw_luid(0x8086u, 0x7d55u, 0x200u, 0), .create_ok = true },
        };
        FakeDxgi f2 = { .adapters = list2, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops2 = make_ccd_ops(&f2, clone_luids, 2u);
        assert(ui_win_select_adapter(&ops2, false, true, &picked) == UI_ADAPTER_PICK_PRIMARY_DISPLAY);
        assert(picked == 1u && f2.create_calls[0] == 1u && f2.create_calls[1] == 1u);
    }

    // 15. When CCD succeeds with an unmatched LUID (e.g. display-only adapter) or 0 matching paths,
    //     do NOT fall back to spoofed DXGI EnumOutputs; fall back to MINIMUM_POWER instead.
    {
        const UiAdapterLuid idd_luid = { .low = 0xdeadbeefu, .high = 0 };
        const FakeAdapter list[] = {
            { .info = hw_luid(0x8086u, 0x7d55u, 0x100u, 0), .output_count = 0u, .create_ok = true },
            { .info = hw_luid(0x10deu, 0x2dd8u, 0x200u, 0),
              .outputs = { { true, MON_PRIMARY } }, .output_count = 1u, .create_ok = true },
        };
        FakeDxgi f = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops = make_ccd_ops(&f, &idd_luid, 1u);
        uint32_t picked = 99u;
        assert(ui_win_select_adapter(&ops, false, true, &picked) == UI_ADAPTER_PICK_MIN_POWER);
        assert(picked == 0u && f.output_calls[0] == 0u && f.output_calls[1] == 0u);
        assert(f.create_calls[0] == 1u && f.create_calls[1] == 0u);

        FakeDxgi f2 = { .adapters = list, .count = 2u, .primary_mon = MON_PRIMARY, .warp_ok = true };
        UiAdapterOps ops2 = make_ccd_ops(&f2, NULL, 0u);
        assert(ui_win_select_adapter(&ops2, false, true, &picked) == UI_ADAPTER_PICK_MIN_POWER);
        assert(picked == 0u && f2.output_calls[0] == 0u && f2.info_calls[1] == 0u);
    }

    // 16. LUID list helpers reject zero LUIDs, deduplicate, respect capacity, and handle NULL.
    {
        UiAdapterLuid list[2];
        memset(list, 0, sizeof(list));
        uint32_t count = 0u;
        const UiAdapterLuid zero = { .low = 0u, .high = 0 };
        const UiAdapterLuid a = { .low = 1u, .high = 0 };
        const UiAdapterLuid b = { .low = 0u, .high = 1 };
        const UiAdapterLuid c = { .low = 2u, .high = 0 };
        assert(!ui_win_luid_is_valid(zero));
        assert(ui_win_luid_is_valid(a) && ui_win_luid_is_valid(b));
        assert(!ui_win_luid_list_add(NULL, &count, 2u, a));
        assert(!ui_win_luid_list_add(list, NULL, 2u, a));
        assert(!ui_win_luid_list_add(list, &count, 2u, zero) && count == 0u);
        assert(ui_win_luid_list_add(list, &count, 2u, a) && count == 1u);
        assert(!ui_win_luid_list_add(list, &count, 2u, a) && count == 1u);
        assert(ui_win_luid_list_add(list, &count, 2u, b) && count == 2u);
        assert(!ui_win_luid_list_add(list, &count, 2u, c) && count == 2u);
        assert(ui_win_luid_list_contains(list, count, a));
        assert(ui_win_luid_list_contains(list, count, b));
        assert(!ui_win_luid_list_contains(list, count, c));
        assert(!ui_win_luid_list_contains(list, count, zero));
        assert(!ui_win_luid_list_contains(NULL, count, a));
    }

    // 17. D3D11 present bridge activation policy and BLOOD_UI_D3D11_PRESENT parsing.
    {
        assert(ui_win_parse_d3d11_present_env(NULL, 0u) == -1);
        assert(ui_win_parse_d3d11_present_env("", 0u) == -1);
        assert(ui_win_parse_d3d11_present_env("0", 1u) == 0);
        assert(ui_win_parse_d3d11_present_env("1", 1u) == 1);
        assert(ui_win_parse_d3d11_present_env("2", 1u) == -1);
        assert(ui_win_parse_d3d11_present_env("01", 2u) == -1);
        assert(ui_win_parse_d3d11_present_env("true", 4u) == -1);
        assert(ui_win_parse_d3d11_present_env("false", 5u) == -1);
        assert(ui_win_parse_d3d11_present_env(" 1", 2u) == -1);

        // Unset or invalid: AMD hardware only (non-WARP, non-headless).
        assert(ui_win_should_use_d3d11_present(0x1002u, false, false, -1));
        assert(!ui_win_should_use_d3d11_present(0x10deu, false, false, -1)); // NVIDIA
        assert(!ui_win_should_use_d3d11_present(0x8086u, false, false, -1)); // Intel
        assert(!ui_win_should_use_d3d11_present(0x4d4fu, false, false, -1)); // Qualcomm
        assert(!ui_win_should_use_d3d11_present(0x1414u, true, false, -1));  // WARP
        assert(!ui_win_should_use_d3d11_present(0x1002u, true, false, -1));  // AMD vendor ID with WARP
        assert(!ui_win_should_use_d3d11_present(0x0000u, false, false, -1));
        assert(ui_win_should_use_d3d11_present(0x1002u, false, false, -99));
        assert(!ui_win_should_use_d3d11_present(0x8086u, false, false, 2));

        // BLOOD_UI_D3D11_PRESENT=0 explicitly selects direct D3D12.
        assert(!ui_win_should_use_d3d11_present(0x1002u, false, false, 0));
        assert(!ui_win_should_use_d3d11_present(0x10deu, false, false, 0));
        assert(!ui_win_should_use_d3d11_present(0x1414u, true, false, 0));

        // BLOOD_UI_D3D11_PRESENT=1 opts in on hardware and WARP.
        assert(ui_win_should_use_d3d11_present(0x1002u, false, false, 1));
        assert(ui_win_should_use_d3d11_present(0x10deu, false, false, 1));
        assert(ui_win_should_use_d3d11_present(0x8086u, false, false, 1));
        assert(ui_win_should_use_d3d11_present(0x4d4fu, false, false, 1));
        assert(ui_win_should_use_d3d11_present(0x1414u, true, false, 1));

        // Headless never activates the bridge, even on AMD or with override=1.
        assert(!ui_win_should_use_d3d11_present(0x1002u, false, true, -1));
        assert(!ui_win_should_use_d3d11_present(0x1002u, false, true, 1));
        assert(!ui_win_should_use_d3d11_present(0x1414u, true, true, 1));
        assert(!ui_win_should_use_d3d11_present(0x1002u, false, true, 0));
    }

    // 18. D3D11 present bridge two-fence sequence helpers and flush policy.
    {
        UiD3d11PresentSeq seq = { .val_12_to_11 = 7uLL, .val_11_to_12 = 9uLL };
        ui_d3d11_seq_reset(&seq);
        assert(seq.val_12_to_11 == 0uLL && seq.val_11_to_12 == 0uLL);
        assert(ui_d3d11_seq_d12_wait_value(&seq) == 0uLL);
        assert(ui_d3d11_seq_d12_wait_value(NULL) == 0uLL);
        assert(ui_d3d11_seq_next_12_to_11(NULL) == 0uLL);
        assert(ui_d3d11_seq_next_11_to_12(NULL) == 0uLL);

        // Uncommitted next values must not advance stored counters (failed Signal safety).
        uint64_t n12 = ui_d3d11_seq_next_12_to_11(&seq);
        assert(n12 == 1uLL && seq.val_12_to_11 == 0uLL);
        ui_d3d11_seq_commit_12_to_11(&seq, n12);
        assert(seq.val_12_to_11 == 1uLL && ui_d3d11_seq_d12_wait_value(&seq) == 0uLL);

        uint64_t n11 = ui_d3d11_seq_next_11_to_12(&seq);
        assert(n11 == 1uLL && ui_d3d11_seq_d12_wait_value(&seq) == 0uLL);
        ui_d3d11_seq_commit_11_to_12(&seq, n11);
        assert(ui_d3d11_seq_d12_wait_value(&seq) == 1uLL);

        // Rejects non-monotonic and sentinel UINT64_MAX commits/overflows.
        ui_d3d11_seq_commit_12_to_11(&seq, 0uLL);
        ui_d3d11_seq_commit_12_to_11(&seq, UINT64_MAX);
        assert(seq.val_12_to_11 == 1uLL);
        seq.val_12_to_11 = UINT64_MAX - 1uLL;
        seq.val_11_to_12 = UINT64_MAX - 1uLL;
        assert(ui_d3d11_seq_next_12_to_11(&seq) == 0uLL);
        assert(ui_d3d11_seq_next_11_to_12(&seq) == 0uLL);
        ui_d3d11_seq_reset(NULL);

        // Flush after Present whenever HRESULT != S_OK (0), including DXGI_STATUS_OCCLUDED.
        assert(!ui_d3d11_seq_needs_flush_after_present(0));
        assert(ui_d3d11_seq_needs_flush_after_present((int32_t)0x087a0001));
        assert(ui_d3d11_seq_needs_flush_after_present((int32_t)0x80004005u));
    }

    puts("PASS: d3d12 adapter selection and d3d11 present core (CCD LUID, spoofed DXGI, primary display, hybrid iGPU, software skip, fallback, headless, WARP, bridge policy/fences)");
    return 0;
}
