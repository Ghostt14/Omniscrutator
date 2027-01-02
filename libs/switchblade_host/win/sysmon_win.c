// libs: iphlpapi.lib
// System Monitor sampler for Windows (libs/switchblade_host/win/sysmon_win.c):
// One synchronous, read-only snapshot of the cumulative CPU, memory, disk, battery and network
// counters the System Monitor view needs (SYSMON_V1, the same wire format as
// libs/switchblade_host/mac/sysmon_mac.m). Rates and percentages are computed in Blood
// (src/system_monitor.blood); this file only reports cumulative values.
//
// Every source is a Win32 call, never a subprocess: NtQuerySystemInformation
// (SystemProcessorPerformanceInformation) for per-core ticks, GlobalMemoryStatusEx,
// GetDiskFreeSpaceExW, GetSystemPowerStatus and GetIfTable2 (64-bit octet counters).
// Disk and battery change slowly and are cached for 5 s; anything unavailable is omitted or
// reported with the wire format's -1 unknown marker instead of a fabricated value.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <winternl.h>
#include <netioapi.h>
#include <iphlpapi.h>
#include <ipifcons.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "sysmon_win_core.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "switchblade_abi.h"

#define SYSMON_MAX_CORES 64u
// Disk and battery cost a few system calls and change slowly; refresh them every 5 s.
#define SYSMON_SLOW_TTL_NS (5uLL * 1000uLL * 1000uLL * 1000uLL)
#define SYSMON_NAME_MAX 128u

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool full;
} SysmonOut;

static void sysmon_put(SysmonOut *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sysmon_put(SysmonOut *o, const char *fmt, ...) {
    if (o->full) return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof(line) || o->len + (size_t)n > o->cap) {
        o->full = true;
        return;
    }
    memcpy(o->buf + o->len, line, (size_t)n);
    o->len += (size_t)n;
}

// Monotonic nanoseconds since boot (QueryPerformanceCounter), matching the Mac/Linux header.
static uint64_t sysmon_mono_ns(void) {
    static uint64_t freq;
    static bool usable;
    static bool probed;
    if (!probed) {
        LARGE_INTEGER f;
        probed = true;
        if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
            freq = (uint64_t)f.QuadPart;
            usable = true;
        }
    }
    if (usable) {
        LARGE_INTEGER c;
        if (QueryPerformanceCounter(&c) && c.QuadPart >= 0) {
            uint64_t ticks = (uint64_t)c.QuadPart;
            return (ticks / freq) * 1000000000ull + ((ticks % freq) * 1000000000ull) / freq;
        }
    }
    return GetTickCount64() * 1000000ull;
}

// NtQuerySystemInformation is loaded from ntdll at runtime: no extra import library, and the
// sampler still falls back to the aggregate GetSystemTimes when the query is unavailable.
typedef LONG (NTAPI *SysmonNtQueryFn)(ULONG, PVOID, ULONG, PULONG);

static SysmonNtQueryFn sysmon_nt_query(void) {
    static SysmonNtQueryFn fn;
    static bool probed;
    if (!probed) {
        probed = true;
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) {
            FARPROC proc = GetProcAddress(ntdll, "NtQuerySystemInformation");
            if (proc) memcpy(&fn, &proc, sizeof(fn));
        }
    }
    return fn;
}

static uint64_t sysmon_filetime(FILETIME ft) {
    ULARGE_INTEGER v;
    v.LowPart = ft.dwLowDateTime;
    v.HighPart = ft.dwHighDateTime;
    return (uint64_t)v.QuadPart;
}

// The kernel writes one entry per active logical processor but leaves ReturnLength's exact
// meaning unspecified on success; never emit more rows than the machine actually has.
static uint64_t sysmon_cpu_count(void) {
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (n == 0) {
        SYSTEM_INFO si;
        GetNativeSystemInfo(&si);
        n = si.dwNumberOfProcessors;
    }
    return (uint64_t)n;
}

// Emit up to SYSMON_MAX_CORES rows. Beyond the cap, fold every remaining processor into the final
// row so busy/total still covers the whole machine instead of silently dropping the tail.
static void sysmon_emit_cores(SysmonOut *o, const SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION *rows,
                              uint64_t count, bool *have) {
    if (count == 0u) return;
    uint64_t emitted = count > SYSMON_MAX_CORES ? (uint64_t)SYSMON_MAX_CORES - 1u : count;
    for (uint64_t i = 0; i < emitted; i++) {
        uint64_t idle = (uint64_t)rows[i].IdleTime.QuadPart;
        uint64_t kernel = (uint64_t)rows[i].KernelTime.QuadPart;
        uint64_t user = (uint64_t)rows[i].UserTime.QuadPart;
        uint64_t total = kernel + user;
        uint64_t busy = total > idle ? total - idle : 0;
        sysmon_put(o, "CORE\t%llu\t%llu\n", (unsigned long long)busy, (unsigned long long)total);
        *have = true;
    }
    if (count > SYSMON_MAX_CORES) {
        uint64_t busy = 0u;
        uint64_t total = 0u;
        for (uint64_t i = (uint64_t)SYSMON_MAX_CORES - 1u; i < count; i++) {
            uint64_t idle = (uint64_t)rows[i].IdleTime.QuadPart;
            uint64_t kernel = (uint64_t)rows[i].KernelTime.QuadPart;
            uint64_t user = (uint64_t)rows[i].UserTime.QuadPart;
            uint64_t row_total = kernel + user;
            total += row_total;
            busy += row_total > idle ? row_total - idle : 0;
        }
        sysmon_put(o, "CORE\t%llu\t%llu\n", (unsigned long long)busy, (unsigned long long)total);
        *have = true;
    }
}

static void sysmon_cpu(SysmonOut *o) {
    SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION local[SYSMON_MAX_CORES] = { 0 };
    SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION *rows = local;
    ULONG bytes = (ULONG)sizeof(local);
    uint64_t heap_capacity = 0u;
    bool heap = false;
    bool have = false;
    SysmonNtQueryFn query = sysmon_nt_query();
    if (query) {
        LONG status = query(SystemProcessorPerformanceInformation, rows, bytes, &bytes);
        // More than SYSMON_MAX_CORES CPUs: grow once to the size the kernel asked for.
        if (status < 0 && bytes > sizeof(local) && bytes <= (16u * 1024u * 1024u)) {
            rows = (SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION *)malloc(bytes);
            if (rows) {
                heap = true;
                heap_capacity = (uint64_t)bytes / sizeof(rows[0]);
                status = query(SystemProcessorPerformanceInformation, rows, bytes, &bytes);
            }
        }
        if (status >= 0) {
            // Cap to both the machine's processor count and any smaller ReturnLength, so a
            // multi-group system never makes us read entries the kernel did not fill.
            uint64_t filled = (uint64_t)bytes / sizeof(rows[0]);
            uint64_t count = sysmon_cpu_count();
            if (filled > 0 && filled < count) count = filled;
            if (count == 0) count = filled;
            uint64_t capacity = heap ? heap_capacity : (uint64_t)SYSMON_MAX_CORES;
            if (capacity == 0u) capacity = (uint64_t)SYSMON_MAX_CORES;
            if (count > capacity) count = capacity;
            sysmon_emit_cores(o, rows, count, &have);
        }
    }
    if (heap) free(rows);
    if (have) return;
    FILETIME idle_ft, kernel_ft, user_ft;
    if (!GetSystemTimes(&idle_ft, &kernel_ft, &user_ft)) return;
    uint64_t idle = sysmon_filetime(idle_ft);
    uint64_t total = sysmon_filetime(kernel_ft) + sysmon_filetime(user_ft);
    uint64_t busy = total > idle ? total - idle : 0;
    if (total > 0) sysmon_put(o, "CORE\t%llu\t%llu\n", (unsigned long long)busy, (unsigned long long)total);
}

// Memory pressure uses the same full-memory thresholds as the Linux fallback in Blood: elevated
// from 85%, critical from 95%. 1/2/4 are the wire codes macOS uses.
static int sysmon_pressure(int load_pct) {
    if (load_pct >= 95) return 4;
    if (load_pct >= 85) return 2;
    return 1;
}

#define SYSMON_SYSTEM_PAGEFILE_INFO 18u
#define SYSMON_STATUS_INFO_LENGTH_MISMATCH ((LONG)0xC0000004L)

typedef struct {
    ULONG NextEntryOffset;
    ULONG TotalSize;
    ULONG TotalInUse;
    ULONG PeakUsage;
    UNICODE_STRING PageFileName;
} SysmonPagefileInfo;

// Query actual pagefile occupancy via SystemPageFileInformation (18) instead of
// commit_used - phys_used, which over-reports swap when committed pages sit in RAM.
static uint64_t sysmon_pagefile_used(void) {
    SysmonNtQueryFn query = sysmon_nt_query();
    if (!query) return 0u;
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    uint64_t page_size = (uint64_t)si.dwPageSize;
    if (page_size == 0u) return 0u;

    uint64_t local[512] = { 0 };
    uint8_t *buf = (uint8_t *)local;
    ULONG cap = (ULONG)sizeof(local);
    ULONG ret = 0u;
    bool heap = false;
    LONG status = query(SYSMON_SYSTEM_PAGEFILE_INFO, buf, cap, &ret);
    for (int attempt = 0; status == SYSMON_STATUS_INFO_LENGTH_MISMATCH && attempt < 4; attempt++) {
        ULONG next = ret > cap ? ret : cap * 2u;
        if (next <= cap || next > (1024u * 1024u)) break;
        uint8_t *grown = (uint8_t *)malloc(next);
        if (!grown) break;
        if (heap) free(buf);
        buf = grown;
        cap = next;
        heap = true;
        ret = 0u;
        status = query(SYSMON_SYSTEM_PAGEFILE_INFO, buf, cap, &ret);
    }

    uint64_t used_pages = 0u;
    uint64_t total_pages = 0u;
    if (status >= 0 && ret >= (ULONG)sizeof(SysmonPagefileInfo)) {
        size_t limit = ret < cap ? (size_t)ret : (size_t)cap;
        size_t off = 0u;
        while (off + sizeof(SysmonPagefileInfo) <= limit) {
            SysmonPagefileInfo pf;
            memcpy(&pf, buf + off, sizeof(pf));
            used_pages += (uint64_t)pf.TotalInUse;
            total_pages += (uint64_t)pf.TotalSize;
            if (pf.NextEntryOffset == 0u || (size_t)pf.NextEntryOffset > limit - off) break;
            off += (size_t)pf.NextEntryOffset;
        }
    }
    if (heap) free(buf);
    if (used_pages > total_pages) used_pages = total_pages;
    if (used_pages > UINT64_MAX / page_size) return UINT64_MAX;
    return used_pages * page_size;
}

static void sysmon_mem(SysmonOut *o) {
    MEMORYSTATUSEX ms;
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return;
    uint64_t total = (uint64_t)ms.ullTotalPhys;
    uint64_t used = total > ms.ullAvailPhys ? total - (uint64_t)ms.ullAvailPhys : 0;
    uint64_t swap = sysmon_pagefile_used();
    sysmon_put(o, "MEM\t%llu\t%llu\t%llu\t%d\n", (unsigned long long)used, (unsigned long long)total, (unsigned long long)swap, sysmon_pressure((int)ms.dwMemoryLoad));
}

// The boot volume root ("C:\\"), which is what the Mac sampler reports for "/".
static void sysmon_root(wchar_t out[4]) {
    wchar_t win[MAX_PATH];
    UINT n = GetWindowsDirectoryW(win, MAX_PATH);
    if (n >= 3 && win[1] == L':' && win[2] == L'\\') {
        out[0] = win[0];
        out[1] = win[1];
        out[2] = win[2];
        out[3] = 0;
        return;
    }
    wchar_t drive[8];
    DWORD m = GetEnvironmentVariableW(L"SystemDrive", drive, (DWORD)(sizeof(drive) / sizeof(drive[0])));
    if (m >= 2 && drive[1] == L':') {
        out[0] = drive[0];
        out[1] = drive[1];
        out[2] = L'\\';
        out[3] = 0;
        return;
    }
    out[0] = L'C';
    out[1] = L':';
    out[2] = L'\\';
    out[3] = 0;
}

static uint64_t g_disk_at_ns;
static uint64_t g_disk_free;
static uint64_t g_disk_total;

static void sysmon_disk(SysmonOut *o, uint64_t now) {
    if (g_disk_at_ns == 0 || now - g_disk_at_ns >= SYSMON_SLOW_TTL_NS) {
        g_disk_at_ns = now;
        wchar_t root[4];
        sysmon_root(root);
        ULARGE_INTEGER free_bytes, total_bytes, total_free;
        free_bytes.QuadPart = 0;
        total_bytes.QuadPart = 0;
        total_free.QuadPart = 0;
        if (GetDiskFreeSpaceExW(root, &free_bytes, &total_bytes, &total_free)) {
            g_disk_free = (uint64_t)free_bytes.QuadPart;
            g_disk_total = (uint64_t)total_bytes.QuadPart;
        } else {
            g_disk_free = 0;
            g_disk_total = 0;
        }
    }
    sysmon_put(o, "DISK\t%llu\t%llu\n", (unsigned long long)g_disk_free, (unsigned long long)g_disk_total);
}

static uint64_t g_bat_at_ns;
static SysmonBattery g_bat = { 0, 0, -1, -1, -1 };

// Real battery state, charge and runtime from GetSystemPowerStatus.
static SysmonBattery sysmon_battery_from_status(const SYSTEM_POWER_STATUS *st) {
    return sysmon_battery_from_fields((uint8_t)st->ACLineStatus,
                                      (uint8_t)st->BatteryFlag,
                                      (uint8_t)st->BatteryLifePercent,
                                      (uint32_t)st->BatteryLifeTime);
}

static SysmonBattery sysmon_read_battery(void) {
    SYSTEM_POWER_STATUS st;
    memset(&st, 0, sizeof(st));
    if (!GetSystemPowerStatus(&st)) return (SysmonBattery){ 0, 0, -1, -1, -1 };
    return sysmon_battery_from_status(&st);
}

static void sysmon_battery(SysmonOut *o, uint64_t now) {
    if (g_bat_at_ns == 0 || now - g_bat_at_ns >= SYSMON_SLOW_TTL_NS) {
        g_bat_at_ns = now;
        g_bat = sysmon_read_battery();
    }
    sysmon_put(o, "BAT\t%d\t%d\t%d\t%d\t%d\n", g_bat.state, g_bat.pct, g_bat.health, g_bat.cycles, g_bat.minutes);
}

// Interface aliases are localized Unicode; the wire format is UTF-8 TSV, so control characters
// become spaces and a missing name falls back to the description or the interface index.
static void sysmon_if_name(const WCHAR *wide, char *out, size_t cap) {
    out[0] = 0;
    if (!wide || !wide[0] || cap < 2) return;
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, out, (int)cap, NULL, NULL);
    if (n <= 0) n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)cap, NULL, NULL);
    if (n <= 0) {
        out[0] = 0;
        return;
    }
    out[cap - 1] = 0;
    for (size_t i = 0; out[i]; i++) {
        unsigned char c = (unsigned char)out[i];
        if (c < 0x20 || c == 0x7f) out[i] = ' ';
    }
}

static bool sysmon_net_row(const MIB_IF_ROW2 *row) {
    if (row->OperStatus != IfOperStatusUp) return false;
    if (row->Type == IF_TYPE_SOFTWARE_LOOPBACK || row->Type == IF_TYPE_TUNNEL) return false;
    // NDIS filter miniports repeat the physical adapter's counters; the Blood side filters
    // virtual names as well, but skipping them here keeps the wire small and unambiguous.
    if (row->InterfaceAndOperStatusFlags.FilterInterface) return false;
    return true;
}

// 64-bit per-interface octet counters. Prefer the physical adapters so VPN/vSwitch/vEthernet
// interfaces carrying the same packets do not double count (the Mac sampler drops utun/tap the
// same way); a VM or VPN-only machine has no hardware interface up, so fall back to the virtual
// ones instead of reporting no network at all.
static void sysmon_net(SysmonOut *o) {
    PMIB_IF_TABLE2 table = NULL;
    DWORD rc = GetIfTable2(&table);
    if (rc != NO_ERROR || !table) {
        if (table) FreeMibTable(table);
        return;
    }
    bool have_hardware = false;
    for (ULONG i = 0; i < table->NumEntries && !have_hardware; i++) {
        const MIB_IF_ROW2 *row = &table->Table[i];
        if (sysmon_net_row(row) && row->InterfaceAndOperStatusFlags.HardwareInterface) have_hardware = true;
    }
    for (ULONG i = 0; i < table->NumEntries; i++) {
        const MIB_IF_ROW2 *row = &table->Table[i];
        if (!sysmon_net_row(row)) continue;
        if (have_hardware && !row->InterfaceAndOperStatusFlags.HardwareInterface) continue;
        char name[SYSMON_NAME_MAX];
        sysmon_if_name(row->Alias, name, sizeof(name));
        if (!name[0]) sysmon_if_name(row->Description, name, sizeof(name));
        if (!name[0]) snprintf(name, sizeof(name), "if%lu", (unsigned long)row->InterfaceIndex);
        sysmon_put(o, "NET\t%s\t%llu\t%llu\n", name, (unsigned long long)row->InOctets, (unsigned long long)row->OutOctets);
    }
    FreeMibTable(table);
}

uint64_t switchblade_mac_sysmon_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0) return 0;
    uint64_t now = sysmon_mono_ns();
    SysmonOut o = { (char *)buf, (size_t)cap, 0, false };
    sysmon_put(&o, "SYSMON_V1\t%llu\n", (unsigned long long)now);
    sysmon_cpu(&o);
    sysmon_mem(&o);
    sysmon_disk(&o, now);
    sysmon_battery(&o, now);
    sysmon_net(&o);
    return (uint64_t)o.len;
}
