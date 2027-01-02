// libs: none beyond kernel32 (bthprops.cpl and setupapi.dll are loaded lazily from System32)
// Windows Bluetooth paired-device read-only enumerator (BT_V1 TSV ->
// SWITCHBLADE_MENU_BLUETOOTH_READY):
// - Lists authenticated/remembered BR/EDR devices from every local radio with
//   BluetoothFindFirstDevice (fIssueInquiry = FALSE, so no blocking inquiry and no pairing prompt).
//   Device names, the 48-bit address, the Class of Device kind, the live connected flag and the
//   last-used time become one BT row each; duplicate addresses across radios merge into one row.
// - Battery comes from the Bluetooth device property Windows exposes on its BTHENUM/BTHLE device
//   nodes ({104EA319-6EE2-4701-BD47-8DDBF425BBE5}, pid 2, DEVPROP_TYPE_BYTE 1..100). Devices that
//   do not report it keep "-" (unknown) instead of inventing values; only a single percentage is
//   available, so the split L/R/Case columns stay "-".
// - Read-only: Windows has no public non-destructive connect/disconnect for a paired classic
//   device. BluetoothSetServiceState persists service/driver configuration (disabling HID can
//   remove a keyboard or mouse driver), so this host never calls it, never toggles a profile and
//   never installs or removes a driver. bluetooth_action reports unsupported; the app offers an
//   explicit Open Bluetooth Settings fallback instead.
// - "Radio absent" is distinguished from "radio off" with a read-only local-info IOCTL and a
//   SetupAPI query for a present Bluetooth class device, so the view can say "Bluetooth is off"
//   only when an adapter exists.
// - Enumeration runs on a CreateThread worker, never the UI thread, and publishes through an
//   SRWLOCK-guarded last-wins slot with a non-destructive, UTF-8-floored, row-aligned read.
//   Names are never logged.
#define WIN32_LEAN_AND_MEAN 1
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <initguid.h>
#include <devguid.h>
#include <setupapi.h>
#include <devpropdef.h>
#include <bthdef.h>
#include <bthsdpdef.h>
#include <winioctl.h>
#include <bthioctl.h>
#include <bluetoothapis.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "switchblade_abi.h"
#include "bluetooth_win_core.h"

_Static_assert(BT_WIN_NAME_CAP == BLUETOOTH_MAX_NAME_SIZE, "BT_WIN_NAME_CAP matches BLUETOOTH_MAX_NAME_SIZE");

// libs/ui/win/shell_win.c (the Windows WindowHost): queues a HostEvent for the Blood event loop.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

#define BT_WIN_MAX_BYTES (16u * 1024u)
// One device row's worst case: a 160-byte UTF-8 name plus address, kind and numeric columns.
#define BT_WIN_ROW_BUDGET 512u
// Everything before the first BT row (header + STATUS) fits comfortably in this.
#define BT_WIN_HEAD_BUDGET 64u

// The Bluetooth stack's battery percentage property, the same value Windows Settings renders.
// Undocumented but stable on Windows 10/11 BTHENUM and BTHLE device nodes.
static const DEVPROPKEY BT_BATTERY_PKEY = {
    { 0x104EA319u, 0x6EE2u, 0x4701u, { 0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5 } },
    2,
};

// GUID_BLUETOOTHLE_DEVICE_INTERFACE (bthledef.h): paired Bluetooth LE device nodes.
static const GUID BT_LE_DEVICE_INTERFACE_GUID = {
    0x781AEE18u, 0x7733u, 0x4CE4u, { 0xAD, 0xD0, 0x91, 0xF4, 0x1C, 0x67, 0xB5, 0x92 }
};

// DEVPKEY_Bluetooth_DeviceAddress (DEVPROP_TYPE_STRING) and LastConnectedTime (FILETIME).
static const DEVPROPKEY BT_ADDR_PKEY = {
    { 0x2BD67D8Bu, 0x8BEBu, 0x48D5u, { 0x87, 0xE0, 0x6C, 0xDA, 0x34, 0x28, 0x04, 0x0A } },
    1,
};
static const DEVPROPKEY BT_LAST_CONNECTED_PKEY = {
    { 0x2BD67D8Bu, 0x8BEBu, 0x48D5u, { 0x87, 0xE0, 0x6C, 0xDA, 0x34, 0x28, 0x04, 0x0A } },
    11,
};
// DEVPKEY_Device_IsConnected (DEVPROP_TYPE_BOOLEAN): a paired LE node stays "present" while off.
static const DEVPROPKEY BT_CONNECTED_PKEY = {
    { 0x83DA6326u, 0x97A6u, 0x4088u, { 0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29 } },
    15,
};
// DEVPKEY_NAME (DEVPROP_TYPE_STRING): unified display name fallback.
static const DEVPROPKEY BT_NAME_PKEY = {
    { 0xB725F130u, 0x47EFu, 0x101Au, { 0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC } },
    10,
};

// ---------------------------------------------------------------------------------------------
// Last-wins slot (non-destructive read, row-aligned + UTF-8-floored on read).
// ---------------------------------------------------------------------------------------------

static SRWLOCK g_bt_slot_lock = SRWLOCK_INIT;
static char    g_bt_buf[BT_WIN_MAX_BYTES];
static size_t  g_bt_len = 0u;

// One queued refresh at a time; repeated Refresh clicks coalesce onto the in-flight pass.
static volatile LONG g_bt_refresh_queued = 0;

static size_t bt_utf8_floor(const char *bytes, size_t len, size_t max_len) {
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0 && (((unsigned char)bytes[n]) & 0xC0u) == 0x80u) n--;
    return n;
}

static size_t bt_utf8_floor_rows(const char *bytes, size_t len, size_t max_len) {
    size_t n = bt_utf8_floor(bytes, len, max_len);
    if (n < len) {
        size_t nl = n;
        while (nl > 0 && bytes[nl - 1u] != '\n') nl--;
        if (nl > 0) n = nl;
    }
    return n;
}

static void bt_slot_store(const char *payload, size_t len) {
    if (!payload || len == 0u || len >= sizeof(g_bt_buf)) return;
    AcquireSRWLockExclusive(&g_bt_slot_lock);
    memcpy(g_bt_buf, payload, len);
    g_bt_buf[len] = 0;
    g_bt_len = len;
    ReleaseSRWLockExclusive(&g_bt_slot_lock);
}

// ---------------------------------------------------------------------------------------------
// Names and times
// ---------------------------------------------------------------------------------------------


// One UTF-8 TSV cell: C0 controls (including tab and line breaks) become spaces and the value is
// cut on a code-point boundary, matching the other Windows service slices.
static void bt_tsv_field(const wchar_t *src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!src || !src[0]) return;
    size_t wl = wcsnlen(src, cap);
    if (wl == 0u) return;
    char tmp[4096];
    int need = WideCharToMultiByte(CP_UTF8, 0, src, (int)wl, tmp, (int)sizeof(tmp) - 1, NULL, NULL);
    if (need <= 0) return;
    tmp[need] = 0;
    size_t n = (size_t)need;
    size_t max = cap - 1u;
    if (n > max) n = bt_utf8_floor(tmp, n, max);
    for (size_t i = 0u; i < n; i++) {
        unsigned char c = (unsigned char)tmp[i];
        dst[i] = (c < 0x20u || c == 0x7Fu) ? ' ' : (char)c;
    }
    dst[n] = 0;
}

static void bt_format_addr(uint64_t addr, int colons, char *out, size_t cap) {
    if (!out || cap < 13u) return;
    if (colons) {
        snprintf(out, cap, "%02llX:%02llX:%02llX:%02llX:%02llX:%02llX",
                 (unsigned long long)((addr >> 40) & 0xFFu),
                 (unsigned long long)((addr >> 32) & 0xFFu),
                 (unsigned long long)((addr >> 24) & 0xFFu),
                 (unsigned long long)((addr >> 16) & 0xFFu),
                 (unsigned long long)((addr >> 8) & 0xFFu),
                 (unsigned long long)(addr & 0xFFu));
    } else {
        snprintf(out, cap, "%012llx", (unsigned long long)(addr & 0xFFFFFFFFFFFFULL));
    }
}

static int64_t bt_epoch_from_systemtime(const SYSTEMTIME *st) {
    if (!st || st->wYear < 1970) return 0;
    FILETIME ft;
    if (!SystemTimeToFileTime(st, &ft)) return 0;
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return bt_epoch_from_ft100ns((uint64_t)u.QuadPart);
}

// ---------------------------------------------------------------------------------------------
// Device kind: the name is the strongest signal, then the Bluetooth Class of Device major/minor.
// Mirrors libs/switchblade_host/mac/bluetooth_mac.m so every platform emits the same eight kinds.
// ---------------------------------------------------------------------------------------------

// ASCII-only case fold for keyword matching (device names are usually Latin, and this never
// changes a non-ASCII code point).
static void bt_lower_w(const wchar_t *src, wchar_t *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!src) return;
    size_t n = wcsnlen(src, cap - 1u);
    for (size_t i = 0u; i < n; i++) {
        wchar_t c = src[i];
        dst[i] = (c >= L'A' && c <= L'Z') ? (wchar_t)(c - L'A' + L'a') : c;
    }
    dst[n] = 0;
}

static int bt_name_has(const wchar_t *low, const wchar_t *needle) {
    return low && needle && wcsstr(low, needle) != NULL;
}

static const char *bt_kind_name(const wchar_t *name, uint32_t cod) {
    wchar_t low[BLUETOOTH_MAX_NAME_SIZE];
    bt_lower_w(name, low, BLUETOOTH_MAX_NAME_SIZE);
    if (bt_name_has(low, L"airpod") || bt_name_has(low, L"earbud")) return "earbuds";
    if (bt_name_has(low, L"headphone") || bt_name_has(low, L"headset") || bt_name_has(low, L"wh-1000")) return "headphones";
    if (bt_name_has(low, L"speaker")) return "speaker";
    if (bt_name_has(low, L"keyboard") || bt_name_has(low, L"keychron")) return "keyboard";
    if (bt_name_has(low, L"mouse")) return "mouse";
    if (bt_name_has(low, L"trackpad") || bt_name_has(low, L"touchpad")) return "trackpad";
    if (bt_name_has(low, L"controller") || bt_name_has(low, L"gamepad") ||
        bt_name_has(low, L"joystick") || bt_name_has(low, L"joypad") ||
        bt_name_has(low, L"joy-con") || bt_name_has(low, L"joycon")) return "controller";

    uint32_t maj = (cod >> 8) & 0x1Fu;
    uint32_t mn = (cod >> 2) & 0x3Fu;
    if (maj == 0x04u) {  // Audio/video
        if (mn == 0x05u || mn == 0x07u || mn == 0x0Au) return "speaker";
        return "headphones";
    }
    if (maj == 0x05u) {  // Peripheral
        uint32_t low_nibble = mn & 0x0Fu;
        uint32_t key_field = mn & 0x30u;
        if (low_nibble == 0x01u || low_nibble == 0x02u) return "controller";
        if (key_field == 0x10u || key_field == 0x30u) return "keyboard";
        if (low_nibble == 0x05u) return "trackpad";
        if (key_field == 0x20u) return "mouse";
    }
    return "other";
}

// ---------------------------------------------------------------------------------------------
// BT_V1 encoding (pure over collected facts, so a scratch harness can feed fabricated devices)
// ---------------------------------------------------------------------------------------------

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} BtSb;

static void bt_sb_add(BtSb *s, const char *text) {
    if (!s || !s->buf || !text) return;
    size_t n = strlen(text);
    if (s->len + n >= s->cap) n = (s->cap > s->len + 1u) ? s->cap - s->len - 1u : 0u;
    if (n > 0u) memcpy(s->buf + s->len, text, n);
    s->len += n;
    s->buf[s->len] = 0;
}

static size_t bt_win_encode(const char *status, const BtWinFact *facts, size_t n, char *out, size_t cap) {
    if (!status || !out || cap < BT_WIN_HEAD_BUDGET) return 0u;
    BtSb s = { out, cap, 0u };
    out[0] = 0;
    bt_sb_add(&s, "BT_V1\nSTATUS\t");
    bt_sb_add(&s, status);
    bt_sb_add(&s, "\n");
    if (strcmp(status, "ready") != 0) return s.len;
    size_t emitted = 0u;
    for (size_t i = 0u; i < n && emitted < BT_WIN_MAX_ITEMS; i++) {
        const BtWinFact *f = &facts[i];
        if (f->addr == 0u || f->addr > 0xFFFFFFFFFFFFULL) continue;
        if (s.cap - s.len < BT_WIN_ROW_BUDGET) break;
        char addr[16];
        char name[161];
        bt_format_addr(f->addr, 0, addr, sizeof(addr));
        bt_tsv_field(f->name, name, sizeof(name));
        if (name[0] == 0) bt_format_addr(f->addr, 1, name, sizeof(name));
        char battery[8];
        if (f->battery >= 1 && f->battery <= 100) snprintf(battery, sizeof(battery), "%d", f->battery);
        else snprintf(battery, sizeof(battery), "-");
        char line[BT_WIN_ROW_BUDGET];
        int wrote = snprintf(line, sizeof(line), "BT\t%s\t%s\t%s\t%d\t%s\t-\t-\t-\t%lld\n",
                             addr, name, bt_kind_name(f->name, f->cod), f->connected ? 1 : 0,
                             battery, (long long)f->recent_s);
        if (wrote <= 0 || (size_t)wrote >= sizeof(line)) continue;
        bt_sb_add(&s, line);
        emitted++;
    }
    return s.len;
}

// ---------------------------------------------------------------------------------------------
// Lazy System32 loader for bthprops.cpl and setupapi.dll (unloaded after each enumeration)
// ---------------------------------------------------------------------------------------------

typedef HBLUETOOTH_RADIO_FIND (WINAPI *BtFindFirstRadioFn)(const BLUETOOTH_FIND_RADIO_PARAMS *, HANDLE *);
typedef BOOL (WINAPI *BtFindNextRadioFn)(HBLUETOOTH_RADIO_FIND, HANDLE *);
typedef BOOL (WINAPI *BtFindRadioCloseFn)(HBLUETOOTH_RADIO_FIND);
typedef HBLUETOOTH_DEVICE_FIND (WINAPI *BtFindFirstDeviceFn)(const BLUETOOTH_DEVICE_SEARCH_PARAMS *, BLUETOOTH_DEVICE_INFO *);
typedef BOOL (WINAPI *BtFindNextDeviceFn)(HBLUETOOTH_DEVICE_FIND, BLUETOOTH_DEVICE_INFO *);
typedef BOOL (WINAPI *BtFindDeviceCloseFn)(HBLUETOOTH_DEVICE_FIND);

typedef HDEVINFO (WINAPI *BtSetupDiGetClassDevsWFn)(const GUID *, PCWSTR, HWND, DWORD);
typedef BOOL (WINAPI *BtSetupDiEnumDeviceInfoFn)(HDEVINFO, DWORD, PSP_DEVINFO_DATA);
typedef BOOL (WINAPI *BtSetupDiDestroyDeviceInfoListFn)(HDEVINFO);
typedef BOOL (WINAPI *BtSetupDiGetDevicePropertyWFn)(
    HDEVINFO, PSP_DEVINFO_DATA, const DEVPROPKEY *, DEVPROPTYPE *, PBYTE, DWORD, PDWORD, DWORD);
typedef BOOL (WINAPI *BtSetupDiGetDeviceInstanceIdWFn)(HDEVINFO, PSP_DEVINFO_DATA, PWSTR, DWORD, PDWORD);
typedef BOOL (WINAPI *BtSetupDiGetDeviceRegistryPropertyWFn)(
    HDEVINFO, PSP_DEVINFO_DATA, DWORD, PDWORD, PBYTE, DWORD, PDWORD);

typedef struct {
    HMODULE bth_mod;
    HMODULE setup_mod;
    BtFindFirstRadioFn find_first_radio;
    BtFindNextRadioFn find_next_radio;
    BtFindRadioCloseFn find_radio_close;
    BtFindFirstDeviceFn find_first_device;
    BtFindNextDeviceFn find_next_device;
    BtFindDeviceCloseFn find_device_close;
    BtSetupDiGetClassDevsWFn get_class_devs;
    BtSetupDiEnumDeviceInfoFn enum_dev_info;
    BtSetupDiDestroyDeviceInfoListFn destroy_dev_list;
    BtSetupDiGetDevicePropertyWFn get_dev_prop;
    BtSetupDiGetDeviceInstanceIdWFn get_dev_inst_id;
    BtSetupDiGetDeviceRegistryPropertyWFn get_dev_reg_prop;
    int has_bth;
    int has_setup;
} BtWinApi;

static void bt_api_load(BtWinApi *api) {
    memset(api, 0, sizeof(*api));
    api->bth_mod = LoadLibraryExW(L"bthprops.cpl", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (api->bth_mod) {
        api->find_first_radio = (BtFindFirstRadioFn)(void *)GetProcAddress(api->bth_mod, "BluetoothFindFirstRadio");
        api->find_next_radio = (BtFindNextRadioFn)(void *)GetProcAddress(api->bth_mod, "BluetoothFindNextRadio");
        api->find_radio_close = (BtFindRadioCloseFn)(void *)GetProcAddress(api->bth_mod, "BluetoothFindRadioClose");
        api->find_first_device = (BtFindFirstDeviceFn)(void *)GetProcAddress(api->bth_mod, "BluetoothFindFirstDevice");
        api->find_next_device = (BtFindNextDeviceFn)(void *)GetProcAddress(api->bth_mod, "BluetoothFindNextDevice");
        api->find_device_close = (BtFindDeviceCloseFn)(void *)GetProcAddress(api->bth_mod, "BluetoothFindDeviceClose");
        api->has_bth = api->find_first_radio && api->find_next_radio && api->find_radio_close &&
                       api->find_first_device && api->find_next_device && api->find_device_close;
    }
    api->setup_mod = LoadLibraryExW(L"setupapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (api->setup_mod) {
        api->get_class_devs = (BtSetupDiGetClassDevsWFn)(void *)GetProcAddress(api->setup_mod, "SetupDiGetClassDevsW");
        api->enum_dev_info = (BtSetupDiEnumDeviceInfoFn)(void *)GetProcAddress(api->setup_mod, "SetupDiEnumDeviceInfo");
        api->destroy_dev_list = (BtSetupDiDestroyDeviceInfoListFn)(void *)GetProcAddress(api->setup_mod, "SetupDiDestroyDeviceInfoList");
        api->get_dev_prop = (BtSetupDiGetDevicePropertyWFn)(void *)GetProcAddress(api->setup_mod, "SetupDiGetDevicePropertyW");
        api->get_dev_inst_id = (BtSetupDiGetDeviceInstanceIdWFn)(void *)GetProcAddress(api->setup_mod, "SetupDiGetDeviceInstanceIdW");
        api->get_dev_reg_prop = (BtSetupDiGetDeviceRegistryPropertyWFn)(void *)GetProcAddress(api->setup_mod, "SetupDiGetDeviceRegistryPropertyW");
        api->has_setup = api->get_class_devs && api->enum_dev_info && api->destroy_dev_list &&
                         api->get_dev_prop && api->get_dev_inst_id && api->get_dev_reg_prop;
    }
}

static void bt_api_unload(BtWinApi *api) {
    if (api->setup_mod) FreeLibrary(api->setup_mod);
    if (api->bth_mod) FreeLibrary(api->bth_mod);
    memset(api, 0, sizeof(*api));
}

// ---------------------------------------------------------------------------------------------
// Radio / device facts
// ---------------------------------------------------------------------------------------------

// True when a present Bluetooth class device exists, even if its radio is switched off. A machine
// with no adapter at all reports Unsupported instead of PowerOff.
static int bt_class_device_present(const BtWinApi *api) {
    if (!api || !api->has_setup) return 0;
    HDEVINFO devs = api->get_class_devs(&GUID_DEVCLASS_BLUETOOTH, NULL, NULL, DIGCF_PRESENT);
    if (devs == INVALID_HANDLE_VALUE) return 0;
    SP_DEVINFO_DATA info;
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    BOOL any = api->enum_dev_info(devs, 0u, &info);
    api->destroy_dev_list(devs);
    return any ? 1 : 0;
}

static void bt_fact_add(BtWinFact *facts, size_t *n, const BLUETOOTH_DEVICE_INFO *info) {
    if (!facts || !n || !info) return;
    int64_t recent = bt_epoch_from_systemtime(&info->stLastUsed);
    if (recent == 0) recent = bt_epoch_from_systemtime(&info->stLastSeen);
    bt_fact_upsert(facts, n, (uint64_t)info->Address.ullLong, info->szName,
                   (uint32_t)info->ulClassofDevice, info->fConnected ? 1 : 0, recent);
}

// Enumerate paired Bluetooth Low Energy devices via SetupAPI (#1339).
// BluetoothFindFirstDevice only returns classic BR/EDR devices; merging by 48-bit
// address keeps dual-mode devices listed once.
static void bt_enumerate_le(const BtWinApi *api, BtWinFact *facts, size_t *n) {
    if (!api || !api->has_setup || !facts || !n) return;
    HDEVINFO devs = api->get_class_devs(
        &BT_LE_DEVICE_INTERFACE_GUID, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) return;
    SP_DEVINFO_DATA info;
    for (DWORD i = 0u;; i++) {
        memset(&info, 0, sizeof(info));
        info.cbSize = sizeof(info);
        if (!api->enum_dev_info(devs, i, &info)) break;

        uint64_t addr = 0u;
        DEVPROPTYPE type = 0u;
        wchar_t addr_str[64] = { 0 };
        if (api->get_dev_prop(devs, &info, &BT_ADDR_PKEY, &type,
                                      (PBYTE)addr_str, (DWORD)(sizeof(addr_str) - sizeof(wchar_t)),
                                      NULL, 0u) &&
            type == DEVPROP_TYPE_STRING) {
            addr_str[63] = 0;
            (void)bt_parse_addr_w(addr_str, &addr);
        }
        if (addr == 0u) {
            wchar_t inst[512] = { 0 };
            if (!api->get_dev_inst_id(devs, &info, inst,
                                             (DWORD)(sizeof(inst) / sizeof(inst[0])), NULL) ||
                !bt_instance_addr(inst, &addr)) {
                continue;
            }
        }

        wchar_t name[BT_WIN_NAME_CAP] = { 0 };
        DWORD name_bytes = (DWORD)(sizeof(name) - sizeof(wchar_t));
        if (!api->get_dev_reg_prop(devs, &info, SPDRP_FRIENDLYNAME, NULL,
                                               (PBYTE)name, name_bytes, NULL) || name[0] == 0) {
            type = 0u;
            name[0] = 0;
            if (!api->get_dev_prop(devs, &info, &BT_NAME_PKEY, &type,
                                           (PBYTE)name, name_bytes, NULL, 0u) ||
                type != DEVPROP_TYPE_STRING) {
                name[0] = 0;
            }
        }
        name[BT_WIN_NAME_CAP - 1u] = 0;

        int connected = 0;
        DEVPROP_BOOLEAN conn_val = DEVPROP_FALSE;
        type = 0u;
        if (api->get_dev_prop(devs, &info, &BT_CONNECTED_PKEY, &type,
                                      (PBYTE)&conn_val, (DWORD)sizeof(conn_val), NULL, 0u) &&
            type == DEVPROP_TYPE_BOOLEAN && conn_val != DEVPROP_FALSE) {
            connected = 1;
        }

        int64_t recent = 0;
        FILETIME ft = { 0 };
        type = 0u;
        if (api->get_dev_prop(devs, &info, &BT_LAST_CONNECTED_PKEY, &type,
                                      (PBYTE)&ft, (DWORD)sizeof(ft), NULL, 0u) &&
            type == DEVPROP_TYPE_FILETIME) {
            ULARGE_INTEGER u;
            u.LowPart = ft.dwLowDateTime;
            u.HighPart = ft.dwHighDateTime;
            recent = bt_epoch_from_ft100ns((uint64_t)u.QuadPart);
        }

        bt_fact_upsert(facts, n, addr, name, 0u, connected, recent);
    }
    api->destroy_dev_list(devs);
}

static int bt_enumerate_radio(const BtWinApi *api, HANDLE radio, BtWinFact *facts, size_t *n) {
    BLUETOOTH_DEVICE_SEARCH_PARAMS sp;
    memset(&sp, 0, sizeof(sp));
    sp.dwSize = sizeof(sp);
    sp.fReturnAuthenticated = TRUE;
    sp.fReturnRemembered = TRUE;
    sp.fReturnUnknown = FALSE;
    sp.fReturnConnected = TRUE;
    sp.fIssueInquiry = FALSE;
    sp.cTimeoutMultiplier = 0u;
    sp.hRadio = radio;

    BLUETOOTH_DEVICE_INFO info;
    memset(&info, 0, sizeof(info));
    info.dwSize = sizeof(info);
    HBLUETOOTH_DEVICE_FIND find = api->find_first_device(&sp, &info);
    if (!find) {
        DWORD err = GetLastError();
        return err == ERROR_NO_MORE_ITEMS ? 1 : (err == ERROR_ACCESS_DENIED ? -1 : 0);
    }
    do {
        bt_fact_add(facts, n, &info);
        memset(&info, 0, sizeof(info));
        info.dwSize = sizeof(info);
    } while (api->find_next_device(find, &info));
    api->find_device_close(find);
    return 1;
}

// 1 when the radio answers the read-only local-info IOCTL (powered on), -1 when access is
// denied, 0 when the radio is off or not answering. BluetoothFindFirstRadio can hand back a
// powered-off radio, which would otherwise enumerate as an error and read as "no adapter".
static int bt_query_radio(HANDLE radio) {
    BTH_LOCAL_RADIO_INFO info;
    DWORD returned = 0u;
    memset(&info, 0, sizeof(info));
    if (DeviceIoControl(radio, IOCTL_BTH_GET_LOCAL_INFO, NULL, 0u, &info, sizeof(info), &returned, NULL)) {
        return 1;
    }
    return GetLastError() == ERROR_ACCESS_DENIED ? -1 : 0;
}

// Fill facts from every radio and return one of ready/power_off/unsupported/denied.
static const char *bt_collect_facts(const BtWinApi *api, BtWinFact *facts, size_t *n) {
    *n = 0u;
    if (!api || !api->has_bth) {
        return bt_class_device_present(api) ? "power_off" : "unsupported";
    }
    BLUETOOTH_FIND_RADIO_PARAMS rp;
    memset(&rp, 0, sizeof(rp));
    rp.dwSize = sizeof(rp);
    HANDLE first = NULL;
    SetLastError(0);
    HBLUETOOTH_RADIO_FIND find = api->find_first_radio(&rp, &first);
    if (!find) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) return "denied";
        if (err == ERROR_SERVICE_NOT_ACTIVE || err == ERROR_SERVICE_DISABLED) return "power_off";
        return bt_class_device_present(api) ? "power_off" : "unsupported";
    }
    int saw_ok = 0;
    int saw_powered = 0;
    int saw_denied = 0;
    int saw_error = 0;
    int saw_off = 0;
    HANDLE radio = first;
    for (;;) {
        if (radio) {
            int powered = bt_query_radio(radio);
            if (powered > 0) {
                saw_powered = 1;
                int r = bt_enumerate_radio(api, radio, facts, n);
                if (r > 0) saw_ok = 1;
                else if (r < 0) saw_denied = 1;
                else saw_error = 1;
            } else if (powered < 0) {
                saw_denied = 1;
            } else {
                saw_off = 1;
            }
            CloseHandle(radio);
        }
        radio = NULL;
        if (!api->find_next_radio(find, &radio)) break;
    }
    api->find_radio_close(find);
    if (saw_ok || saw_powered) {
        bt_enumerate_le(api, facts, n);
        if (saw_ok || *n > 0u) return "ready";
    }
    if (saw_denied) return "denied";
    if (saw_off || saw_error) return bt_class_device_present(api) ? "power_off" : "unsupported";
    return "ready";
}

static void bt_apply_battery(BtWinFact *facts, size_t n, uint64_t addr, int pct) {
    if (!facts || pct < 1 || pct > 100) return;
    for (size_t i = 0u; i < n; i++) {
        if (facts[i].addr != addr) continue;
        if (facts[i].battery == 0) facts[i].battery = pct;
        return;
    }
}

static void bt_battery_pass(const BtWinApi *api, const GUID *class_guid, const wchar_t *enumerator,
                            BtWinFact *facts, size_t n) {
    if (!api || !api->has_setup) return;
    DWORD flags = DIGCF_PRESENT | (class_guid ? 0u : DIGCF_ALLCLASSES);
    HDEVINFO devs = api->get_class_devs(class_guid, enumerator, NULL, flags);
    if (devs == INVALID_HANDLE_VALUE) return;
    SP_DEVINFO_DATA info;
    for (DWORD i = 0u;; i++) {
        memset(&info, 0, sizeof(info));
        info.cbSize = sizeof(info);
        if (!api->enum_dev_info(devs, i, &info)) break;
        wchar_t inst[512];
        if (!api->get_dev_inst_id(devs, &info, inst, (DWORD)(sizeof(inst) / sizeof(inst[0])), NULL)) continue;
        if (!wcsstr(inst, L"BTH")) continue;
        uint64_t addr = 0u;
        if (!bt_instance_addr(inst, &addr)) continue;
        int known = 0;
        for (size_t k = 0u; k < n; k++) {
            if (facts[k].addr == addr) { known = 1; break; }
        }
        if (!known) continue;
        DEVPROPTYPE type = 0u;
        DWORD need = 0u;
        (void)api->get_dev_prop(devs, &info, &BT_BATTERY_PKEY, &type, NULL, 0u, &need, 0u);
        uint32_t raw = 0u;
        if (need == 0u || need > sizeof(raw)) continue;
        if (!api->get_dev_prop(devs, &info, &BT_BATTERY_PKEY, &type,
                                       (PBYTE)&raw, need, &need, 0u)) continue;
        if (type == DEVPROP_TYPE_BYTE) bt_apply_battery(facts, n, addr, (int)(raw & 0xFFu));
        else if (type == DEVPROP_TYPE_UINT32) bt_apply_battery(facts, n, addr, (int)raw);
    }
    api->destroy_dev_list(devs);
}

// Attach the Windows battery percentage to matching facts. Three read-only passes cover classic
// service nodes, LE nodes, and the Bluetooth class; a device that publishes no value stays unknown.
static void bt_collect_batteries(const BtWinApi *api, BtWinFact *facts, size_t n) {
    if (!api || !api->has_setup || !facts || n == 0u) return;
    bt_battery_pass(api, NULL, L"BTHENUM", facts, n);
    bt_battery_pass(api, NULL, L"BTHLE", facts, n);
    bt_battery_pass(api, NULL, L"BTHLEDevice", facts, n);
    bt_battery_pass(api, &GUID_DEVCLASS_BLUETOOTH, NULL, facts, n);
}

static void bt_refresh_payload(void) {
    BtWinFact *facts = (BtWinFact *)calloc(BT_WIN_MAX_ITEMS, sizeof(BtWinFact));
    char *out = (char *)malloc(BT_WIN_MAX_BYTES);
    if (facts && out) {
        BtWinApi api;
        bt_api_load(&api);
        size_t n = 0u;
        const char *status = bt_collect_facts(&api, facts, &n);
        if (strcmp(status, "ready") == 0) bt_collect_batteries(&api, facts, n);
        bt_api_unload(&api);
        size_t len = bt_win_encode(status, facts, n, out, BT_WIN_MAX_BYTES);
        if (len > 0u) bt_slot_store(out, len);
    } else {
        static const char fallback[] = "BT_V1\nSTATUS\tunsupported\n";
        bt_slot_store(fallback, sizeof(fallback) - 1u);
    }
    free(out);
    free(facts);
}

// ---------------------------------------------------------------------------------------------
// Worker thread
// ---------------------------------------------------------------------------------------------

typedef struct {
    uint64_t host;
} BtWinJob;

static void bt_post_ready(uint64_t host) {
    if (host == 0u) return;
    (void)blood_ui_post_event(host, (uint64_t)SWITCHBLADE_EV_MENU, 0u,
                              (int64_t)SWITCHBLADE_MENU_BLUETOOTH_READY, 0);
}

static DWORD WINAPI bt_worker(LPVOID param) {
    BtWinJob *job = (BtWinJob *)param;
    if (!job) return 0u;
    uint64_t host = job->host;
    free(job);
    bt_refresh_payload();
    (void)InterlockedExchange(&g_bt_refresh_queued, 0);
    bt_post_ready(host);
    return 0u;
}

static uint64_t bt_start_job(uint64_t host) {
    BtWinJob *job = (BtWinJob *)malloc(sizeof(BtWinJob));
    if (!job) return 0u;
    job->host = host;
    HANDLE t = CreateThread(NULL, 0u, bt_worker, job, 0u, NULL);
    if (!t) {
        free(job);
        return 0u;
    }
    CloseHandle(t);
    return 1u;
}

// ---------------------------------------------------------------------------------------------
// ABI
// ---------------------------------------------------------------------------------------------

uint64_t switchblade_mac_bluetooth_request(uint64_t host, uint64_t ask_perm) {
    (void)ask_perm;  // Windows asks for no Bluetooth consent prompt.
    if (host == 0u) return 0u;
    if (InterlockedCompareExchange(&g_bt_refresh_queued, 1, 0) != 0) return 1u;
    if (!bt_start_job(host)) {
        (void)InterlockedExchange(&g_bt_refresh_queued, 0);
        return 0u;
    }
    return 1u;
}

uint64_t switchblade_mac_bluetooth_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    uint64_t n = 0u;
    AcquireSRWLockShared(&g_bt_slot_lock);
    if (g_bt_len > 0u) {
        size_t want = (g_bt_len > (size_t)cap) ? (size_t)cap : g_bt_len;
        size_t take = bt_utf8_floor_rows(g_bt_buf, g_bt_len, want);
        if (take > 0u) {
            memcpy(buf, g_bt_buf, take);
            n = (uint64_t)take;
        }
    }
    ReleaseSRWLockShared(&g_bt_slot_lock);
    return n;
}

uint64_t switchblade_mac_bluetooth_action(uint64_t host, uint64_t addr48, uint64_t op) {
    // Read-only host: Windows offers no non-destructive public connect/disconnect for a paired
    // classic device. BluetoothSetServiceState persists service/driver configuration, and
    // disabling HID can remove a keyboard or mouse driver, so it is never called here. The app's
    // explicit fallback is Open Bluetooth Settings; report the operation unsupported instead of
    // toggling any profile or pretending it succeeded.
    (void)host;
    (void)addr48;
    (void)op;
    return 0u;
}