// libs: shell32.lib ole32.lib oleaut32.lib uuid.lib shlwapi.lib advapi32.lib user32.lib iphlpapi.lib dwmapi.lib version.lib ws2_32.lib
// Windows implementations of the Switchblade "apps & processes" DesktopHost slice:
//   list_processes, kill_process, scan_apps (Start Menu .lnk + Store/UWP AppsFolder), running_apps,
//   open_app_url, apps_for_file (SHAssocEnumHandlers, desktop and packaged AppX handlers), open_file_with
//   (the chosen handler invoked through the shell, plus the native reveal/edit/terminal internal actions),
//   app_lifecycle, open_url, uninstall_scan/read/exec
//   (HKLM+HKCU Uninstall registry, UninstallString, Recycle Bin).
//
// Wire formats are copied from libs/gui2/linux/os_linux_apps.c and libs/switchblade_host/mac:
//   catalog row   : full\tcanon\tparent\tbid\ttitle\talts\tkeywords\tprio\thas_icon\trunning\tmtime[\tcan_runas]\n
//   running apps  : <exe-or-shell path>\t<aumid-or-empty>\n
//   processes     : pid\tcpu_x10\tmem_mb\tport\tname\tcommand\n
//   apps_for_file : <1 default|0>\t<display name>\t<app path or shell:AppsFolder\\<AUMID>>\n
//   uninstall     : UNINSTALL_SCAN_V1 / META / ITEM ... / UNINSTALL_DONE_V1 (mac uninstall_mac.m)
//
// host_win.c already defines strong open_url / open_app_url / open_file_with (plain ShellExecuteW).
// The richer Store-AUMID / association-handler / scheme-filtered versions here compile only with
// -DSB_APPS_OWNS_LAUNCHERS; define that and delete host_win.c's three copies to use them. Every other
// symbol below is a strong override of the weak stubs in stubs_win.c.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define COBJMACROS
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <initguid.h>
#include <shlobj.h>
#include <shlguid.h>
#include <knownfolders.h>
#include <shobjidl.h>
#include <propkey.h>
#include <shlwapi.h>
#include <appmodel.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <iphlpapi.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <winioctl.h>
#include <stdbool.h>
#include <stdint.h>
#include <wctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "apps_win_core.h"

// switchblade_host/host.blood APP_OP_* and menu event codes.
#define SB_APP_OP_QUIT       1u
#define SB_APP_OP_FORCE_QUIT 2u
#define SB_APP_OP_RESTART    3u
#define SB_APP_OP_HIDE       4u
#define SB_APP_OP_UNHIDE     5u
#define SB_APP_OP_TRACK_QUIT 6u
#define SB_APP_OP_TRACK_FORCE_QUIT 7u
#define SB_APP_OP_QUIT_STATUS 8u
#define SB_EV_MENU           9u
#define SB_MENU_UNINSTALL_SCAN_READY 322
#define SB_MENU_UNINSTALL_DONE       323

// Posted by libs/ui/win/shell_win.c; declared locally so this file stays independent of libs/ui headers.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

#define SB_WPATH 2048
#define SB_WNAME 256
#define SB_WCMD  2048
#define SB_UNINSTALL_CAP (128u * 1024u)
#define SB_UNINSTALL_MAX_ITEMS 128u

// ============================================================================
// UTF-8 <-> UTF-16, byte/wide builders
// ============================================================================

static wchar_t *sb_wide_alloc(const uint8_t *s, uint64_t n) {
    if (!s || n == 0u || n > 0x7fffffffu || memchr(s, 0, (size_t)n) != NULL) return NULL;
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

static void sb_copy_w(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = 0; return; }
    size_t i = 0;
    while (src[i] && i + 1u < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

// Windows paths compare case-insensitively; the catalog and the running-apps snapshot both use this
// lowercase form so the Blood-side exact-match refresh (CatalogIndex.refresh_running) always hits.
static void sb_copy_lower_w(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = 0; return; }
    size_t i = 0;
    while (src[i] && i + 1u < cap) { dst[i] = (wchar_t)towlower(src[i]); i++; }
    dst[i] = 0;
}

typedef struct {
    uint8_t *p;
    size_t len;
    size_t cap;
} SbU8;

static bool sb_u8_reserve(SbU8 *b, size_t add) {
    if (b->len + add <= b->cap) return true;
    size_t nc = b->cap ? b->cap : 8192u;
    while (nc < b->len + add) {
        if (nc > (size_t)0x7ffffff0u) return false;
        nc *= 2u;
    }
    uint8_t *np = (uint8_t *)realloc(b->p, nc);
    if (!np) return false;
    b->p = np;
    b->cap = nc;
    return true;
}

static void sb_u8_raw(SbU8 *b, const void *src, size_t n) {
    if (!b || !src || n == 0u) return;
    if (!sb_u8_reserve(b, n)) return;
    memcpy(b->p + b->len, src, n);
    b->len += n;
}

static void sb_u8_cstr(SbU8 *b, const char *s) {
    if (s) sb_u8_raw(b, s, strlen(s));
}

static void sb_u8_ch(SbU8 *b, char c) { sb_u8_raw(b, &c, 1u); }

static void sb_u8_u64(SbU8 *b, uint64_t v) {
    char tmp[24];
    size_t i = sizeof(tmp);
    if (v == 0u) { sb_u8_ch(b, '0'); return; }
    while (v > 0u && i > 0u) { tmp[--i] = (char)('0' + (v % 10u)); v /= 10u; }
    sb_u8_raw(b, tmp + i, sizeof(tmp) - i);
}

static void sb_u8_wide_n(SbU8 *b, const wchar_t *w, size_t max_chars) {
    if (!b || !w) return;
    size_t n = 0;
    while (w[n] && (max_chars == 0u || n < max_chars)) n++;
    if (n == 0u) return;
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, (int)n, NULL, 0, NULL, NULL);
    UINT flags = WC_ERR_INVALID_CHARS;
    if (need <= 0) {
        flags = 0;
        need = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, NULL, 0, NULL, NULL);
    }
    if (need <= 0) return;
    if (!sb_u8_reserve(b, (size_t)need)) return;
    if (WideCharToMultiByte(CP_UTF8, flags, w, (int)n, (char *)b->p + b->len, need, NULL, NULL) <= 0) return;
    // TSV is line-oriented: tabs, CR, LF and other C0 controls become spaces.
    for (int i = 0; i < need; i++) {
        unsigned char c = b->p[b->len + (size_t)i];
        if (c < 0x20u || c == 0x7fu) b->p[b->len + (size_t)i] = (uint8_t)' ';
    }
    b->len += (size_t)need;
}

static void sb_u8_wide(SbU8 *b, const wchar_t *w) { sb_u8_wide_n(b, w, 0u); }

static uint64_t sb_u8_flush(SbU8 *b, uint8_t *buf, uint64_t cap) {
    if (!b || !buf || cap == 0u) return 0u;
    size_t n = b->len;
    if (n > (size_t)cap) n = (size_t)cap;
    while (n > 0u && b->p[n - 1u] != (uint8_t)'\n') n--;
    if (n > 0u) memcpy(buf, b->p, n);
    return (uint64_t)n;
}

// ============================================================================
// Path helpers
// ============================================================================

static const wchar_t *sb_base_w(const wchar_t *p) {
    const wchar_t *base = p;
    for (const wchar_t *q = p; q && *q; q++) if (*q == L'\\' || *q == L'/') base = q + 1;
    return base;
}

static void sb_dir_w(const wchar_t *p, wchar_t *out, size_t cap) {
    const wchar_t *base = sb_base_w(p);
    size_t n = (size_t)(base - p);
    while (n > 0u && (p[n - 1u] == L'\\' || p[n - 1u] == L'/')) n--;
    if (n >= cap) n = cap - 1u;
    if (n > 0u) memcpy(out, p, n * sizeof(wchar_t));
    out[n] = 0;
}

static void sb_stem_w(const wchar_t *p, wchar_t *out, size_t cap) {
    const wchar_t *base = sb_base_w(p);
    const wchar_t *dot = NULL;
    for (const wchar_t *q = base; *q; q++) if (*q == L'.') dot = q;
    size_t n = dot ? (size_t)(dot - base) : wcslen(base);
    if (n >= cap) n = cap - 1u;
    memcpy(out, base, n * sizeof(wchar_t));
    out[n] = 0;
}

static bool sb_ends_i(const wchar_t *s, const wchar_t *suffix) {
    if (!s || !suffix) return false;
    size_t sl = wcslen(s), fl = wcslen(suffix);
    return sl >= fl && _wcsicmp(s + sl - fl, suffix) == 0;
}

static bool sb_contains_i(const wchar_t *s, const wchar_t *needle) {
    if (!s || !needle || !*needle) return false;
    size_t nl = wcslen(needle);
    for (const wchar_t *q = s; *q; q++) {
        if (_wcsnicmp(q, needle, nl) == 0) return true;
    }
    return false;
}

static bool sb_path_exists_w(const wchar_t *p) {
    return p && p[0] && GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

static bool sb_path_isdir_w(const wchar_t *p) {
    DWORD a = p && p[0] ? GetFileAttributesW(p) : INVALID_FILE_ATTRIBUTES;
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static bool sb_join_w(wchar_t *out, size_t cap, const wchar_t *dir, const wchar_t *name) {
    if (!out || cap == 0u || !dir || !name) return false;
    size_t dl = wcslen(dir);
    bool sep = dl > 0u && dir[dl - 1u] != L'\\' && dir[dl - 1u] != L'/';
    if (dl + (sep ? 1u : 0u) + wcslen(name) + 1u > cap) return false;
    sb_copy_w(out, cap, dir);
    if (sep) sb_copy_w(out + dl, cap - dl, L"\\");
    size_t cur = wcslen(out);
    sb_copy_w(out + cur, cap - cur, name);
    return true;
}

static bool sb_valid_utf8_arg(const uint8_t *p, uint64_t n, uint64_t cap) {
    if (!p || n == 0u || n >= cap) return false;
    return memchr(p, 0, (size_t)n) == NULL;
}

static bool sb_ascii_alpha_w(wchar_t c) {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

static bool sb_ascii_digit_w(wchar_t c) {
    return c >= L'0' && c <= L'9';
}

static bool sb_is_drive_abs_w(const wchar_t *p) {
    return p && sb_ascii_alpha_w(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/');
}

static void sb_trim_w(wchar_t *s) {
    if (!s || !s[0]) return;
    size_t start = 0u;
    while (s[start] == L' ' || s[start] == L'\t' || s[start] == L'\r' || s[start] == L'\n') start++;
    size_t len = wcslen(s + start);
    while (len > 0u) {
        wchar_t c = s[start + len - 1u];
        if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n') break;
        len--;
    }
    if (start > 0u && len > 0u) memmove(s, s + start, len * sizeof(wchar_t));
    s[len] = 0;
}

// True for RFC 3986 URI schemes with >= 2 chars (http:, https:, ms-settings:, shell:, steam:, ...).
// Single-letter Windows drive prefixes (C:\, C:/) and UNC paths return false.
static bool sb_has_uri_scheme_w(const wchar_t *s) {
    if (!s || !sb_ascii_alpha_w(s[0])) return false;
    const wchar_t *colon = wcschr(s, L':');
    if (!colon) return false;
    size_t len = (size_t)(colon - s);
    if (len < 2u || len > 64u) return false;
    for (size_t i = 1u; i < len; i++) {
        wchar_t c = s[i];
        if (!sb_ascii_alpha_w(c) && !sb_ascii_digit_w(c) && c != L'+' && c != L'-' && c != L'.') {
            return false;
        }
    }
    return true;
}

// Normalize '/' to '\' and collapse repeated separators in local/UNC paths while keeping
// leading '\\' (UNC and '\\?\' / '\\.\' extended prefixes) and leaving URIs untouched.
static void sb_normalize_slashes(wchar_t *p) {
    if (!p || !p[0] || sb_has_uri_scheme_w(p)) return;
    size_t r = 0u, w = 0u;
    if ((p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/')) {
        p[0] = L'\\';
        p[1] = L'\\';
        r = 2u;
        w = 2u;
        while (p[r] == L'\\' || p[r] == L'/') r++;
    }
    bool prev_sep = false;
    while (p[r]) {
        wchar_t c = p[r++];
        if (c == L'/' || c == L'\\') {
            if (!prev_sep) {
                p[w++] = L'\\';
                prev_sep = true;
            }
        } else {
            p[w++] = c;
            prev_sep = false;
        }
    }
    p[w] = 0;
}

static void sb_parent_dir_for_exec_w(const wchar_t *path, wchar_t *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    if (!path || !path[0]) return;
    sb_dir_w(path, out, cap);
    size_t n = wcslen(out);
    if (n > 0u && out[n - 1u] == L':' && n + 2u <= cap) {
        out[n] = L'\\';
        out[n + 1u] = 0;
    }
}

static INIT_ONCE g_known_folders_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK sb_export_known_folders_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    static const struct {
        const wchar_t *env;
        const KNOWNFOLDERID *id;
    } kfs[] = {
        { L"SWITCHBLADE_KNOWN_DESKTOP",   &FOLDERID_Desktop },
        { L"SWITCHBLADE_KNOWN_DOCUMENTS", &FOLDERID_Documents },
        { L"SWITCHBLADE_KNOWN_DOWNLOADS", &FOLDERID_Downloads },
        { L"SWITCHBLADE_KNOWN_PICTURES",  &FOLDERID_Pictures },
        { L"SWITCHBLADE_KNOWN_MUSIC",     &FOLDERID_Music },
        { L"SWITCHBLADE_KNOWN_VIDEOS",    &FOLDERID_Videos },
    };
    for (size_t i = 0; i < sizeof(kfs) / sizeof(kfs[0]); i++) {
        if (GetEnvironmentVariableW(kfs[i].env, NULL, 0) > 0u) continue;
        PWSTR p = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(kfs[i].id, KF_FLAG_DONT_VERIFY, NULL, &p)) && p) {
            if (p[0]) (void)SetEnvironmentVariableW(kfs[i].env, p);
            CoTaskMemFree(p);
        }
    }
    return TRUE;
}

static void sb_export_known_folders_once(void) {
    (void)InitOnceExecuteOnce(&g_known_folders_once, sb_export_known_folders_cb, NULL, NULL);
}

static bool sb_looks_like_aumid(const wchar_t *s);
static bool sb_reg_sz(HKEY hk, const wchar_t *name, wchar_t *out, size_t cap);

// ============================================================================
// COM guard
// ============================================================================

typedef struct {
    bool owned;
} SbCom;

static void sb_com_enter(SbCom *c) {
    c->owned = false;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (hr == S_OK || hr == S_FALSE) c->owned = true;
}

static void sb_com_leave(SbCom *c) {
    if (c->owned) CoUninitialize();
    c->owned = false;
}

// ============================================================================
// Process / app snapshots
// ============================================================================

typedef struct {
    DWORD pid;
    wchar_t exe[SB_WPATH];
    wchar_t name[SB_WNAME];
    wchar_t aumid[SB_WNAME];
} SbProc;

#ifdef APPS_WIN_TEST_HOOKS
static volatile LONG g_sb_proc_snapshot_calls = 0;
#endif

static bool sb_query_proc_image(DWORD pid, bool with_aumid,
                                wchar_t *exe, size_t exe_cap,
                                wchar_t *aumid, size_t aumid_cap) {
    if (exe && exe_cap > 0u) exe[0] = 0;
    if (aumid && aumid_cap > 0u) aumid[0] = 0;
    if (pid == 0u || !exe || exe_cap == 0u) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD sz = (DWORD)exe_cap;
    DWORD err = 0u;
    if (!QueryFullProcessImageNameW(h, 0, exe, &sz)) {
        err = GetLastError();
        exe[0] = 0;
    }
    if (with_aumid && aumid && aumid_cap > 0u) {
        UINT32 alen = (UINT32)aumid_cap;
        if (GetApplicationUserModelId(h, &alen, aumid) != ERROR_SUCCESS) aumid[0] = 0;
    }
    CloseHandle(h);
    if (!exe[0]) SetLastError(err);
    return exe[0] != 0;
}

static size_t sb_proc_snapshot(SbProc **out, bool with_aumid) {
#ifdef APPS_WIN_TEST_HOOKS
    InterlockedIncrement(&g_sb_proc_snapshot_calls);
#endif
    *out = NULL;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0u;
    size_t cap = 512u, n = 0u;
    SbProc *arr = (SbProc *)calloc(cap, sizeof(SbProc));
    if (!arr) { CloseHandle(snap); return 0u; }
    PROCESSENTRY32W pe;
    memset(&pe, 0, sizeof(pe));
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (n >= cap) {
                size_t nc = cap * 2u;
                SbProc *np = (SbProc *)realloc(arr, nc * sizeof(SbProc));
                if (!np) break;
                memset(np + cap, 0, (nc - cap) * sizeof(SbProc));
                arr = np;
                cap = nc;
            }
            SbProc *p = &arr[n];
            p->pid = pe.th32ProcessID;
            sb_copy_w(p->name, SB_WNAME, pe.szExeFile);
            if (!sb_query_proc_image(p->pid, with_aumid, p->exe, SB_WPATH, p->aumid, SB_WNAME)) {
                sb_copy_w(p->exe, SB_WPATH, p->name);
            }
            n++;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    *out = arr;
    return n;
}

// HWNDs hidden by Switchblade's own Hide action so Unhide restores only those windows and never
// surfaces invisible IME/GDI+/DDE helper windows, while hidden apps still count as running.
// Each hidden window is also tagged with a USER32 window property so a restarted Switchblade can
// still recognize and unhide it after an update (ExitProcess) or crash (#1050), and clean exit
// restores windows hidden by this process so quitting never strands them off the taskbar.
#define SB_HIDDEN_PROP     L"Switchblade.HiddenByApp"
#define SB_HIDDEN_PROP_VAL ((HANDLE)(uintptr_t)1u)
// SW_SHOWNA keeps a window's current maximized/minimized/normal state without activating it;
// SW_SHOWNOACTIVATE behaves like SW_SHOWNORMAL and unmaximizes/unminimizes windows (#1049).
#define SB_UNHIDE_SHOW_CMD SW_SHOWNA

static HWND *g_hidden_hwnds = NULL;
static size_t g_hidden_n = 0u;
static size_t g_hidden_cap = 0u;
static bool g_hidden_atexit = false;
static SRWLOCK g_hidden_lock = SRWLOCK_INIT;

static void sb_hidden_restore_on_exit(void) {
    AcquireSRWLockExclusive(&g_hidden_lock);
    HWND *list = g_hidden_hwnds;
    size_t n = g_hidden_n;
    g_hidden_hwnds = NULL;
    g_hidden_n = 0u;
    g_hidden_cap = 0u;
    ReleaseSRWLockExclusive(&g_hidden_lock);
    for (size_t i = 0; i < n; i++) {
        HWND h = list[i];
        if (!h || !IsWindow(h)) continue;
        if (GetPropW(h, SB_HIDDEN_PROP) == SB_HIDDEN_PROP_VAL) {
            (void)RemovePropW(h, SB_HIDDEN_PROP);
        }
        if (!IsWindowVisible(h)) {
            (void)ShowWindowAsync(h, SB_UNHIDE_SHOW_CMD);
        }
    }
    free(list);
}

static void sb_hidden_prune(void) {
    AcquireSRWLockExclusive(&g_hidden_lock);
    size_t w = 0u;
    for (size_t i = 0; i < g_hidden_n; i++) {
        HWND h = g_hidden_hwnds[i];
        if (h && IsWindow(h)) g_hidden_hwnds[w++] = h;
    }
    g_hidden_n = w;
    ReleaseSRWLockExclusive(&g_hidden_lock);
}

static bool sb_hidden_has(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    bool hit = false;
    AcquireSRWLockShared(&g_hidden_lock);
    for (size_t i = 0; i < g_hidden_n; i++) {
        if (g_hidden_hwnds[i] == hwnd) { hit = true; break; }
    }
    ReleaseSRWLockShared(&g_hidden_lock);
    if (hit) return true;
    return GetPropW(hwnd, SB_HIDDEN_PROP) == SB_HIDDEN_PROP_VAL;
}

static void sb_hidden_add(HWND hwnd) {
    if (!hwnd) return;
    (void)SetPropW(hwnd, SB_HIDDEN_PROP, SB_HIDDEN_PROP_VAL);
    bool reg_atexit = false;
    AcquireSRWLockExclusive(&g_hidden_lock);
    size_t w = 0u;
    bool exists = false;
    for (size_t i = 0; i < g_hidden_n; i++) {
        HWND h = g_hidden_hwnds[i];
        if (h == hwnd) { exists = true; g_hidden_hwnds[w++] = h; }
        else if (IsWindow(h)) { g_hidden_hwnds[w++] = h; }
    }
    g_hidden_n = w;
    if (!exists) {
        if (g_hidden_n >= g_hidden_cap) {
            size_t nc = g_hidden_cap ? g_hidden_cap * 2u : 32u;
            HWND *np = (HWND *)realloc(g_hidden_hwnds, nc * sizeof(HWND));
            if (np) { g_hidden_hwnds = np; g_hidden_cap = nc; }
        }
        if (g_hidden_n < g_hidden_cap) g_hidden_hwnds[g_hidden_n++] = hwnd;
    }
    if (!g_hidden_atexit) {
        g_hidden_atexit = true;
        reg_atexit = true;
    }
    ReleaseSRWLockExclusive(&g_hidden_lock);
    if (reg_atexit) (void)atexit(sb_hidden_restore_on_exit);
}

static bool sb_hidden_remove(HWND hwnd) {
    if (!hwnd) return false;
    bool removed = false;
    AcquireSRWLockExclusive(&g_hidden_lock);
    size_t w = 0u;
    for (size_t i = 0; i < g_hidden_n; i++) {
        HWND h = g_hidden_hwnds[i];
        if (h == hwnd) { removed = true; continue; }
        if (IsWindow(h)) g_hidden_hwnds[w++] = h;
    }
    g_hidden_n = w;
    ReleaseSRWLockExclusive(&g_hidden_lock);
    if (GetPropW(hwnd, SB_HIDDEN_PROP) == SB_HIDDEN_PROP_VAL &&
        RemovePropW(hwnd, SB_HIDDEN_PROP) != NULL) {
        removed = true;
    }
    return removed;
}

static bool sb_is_cabinet_window(HWND hwnd) {
    wchar_t cls[64];
    cls[0] = 0;
    if (GetClassNameW(hwnd, cls, 64) == 0) return false;
    return _wcsicmp(cls, L"CabinetWClass") == 0 || _wcsicmp(cls, L"ExploreWClass") == 0;
}

static bool sb_is_app_window(HWND hwnd) {
    if (GetWindow(hwnd, GW_OWNER) != NULL) return false;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0) return false;
    DWORD cloaked = 0;
    // Skip suspended UWP / app-cloaked windows, but keep DWM_CLOAKED_SHELL (other virtual desktops).
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        (cloaked & (DWM_CLOAKED_APP | DWM_CLOAKED_INHERITED)) != 0u) return false;
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(hwnd, cls, 64);
    static const wchar_t *skip[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
        L"NotifyIconOverflowWindow", L"TopLevelWindowForOverflowXamlIsland",
    };
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
        if (_wcsicmp(cls, skip[i]) == 0) return false;
    }
    return true;
}

static bool sb_is_running_app_window(HWND hwnd) {
    // Only visible top-level app windows (or windows Switchblade itself hid) count as running.
    if (!sb_is_app_window(hwnd)) return false;
    if (!IsWindowVisible(hwnd) && !sb_hidden_has(hwnd)) return false;
    return GetWindowTextLengthW(hwnd) > 0;
}

typedef struct {
    DWORD *pids;
    size_t n;
    size_t cap;
} SbPidSet;

static bool sb_pidset_has(const SbPidSet *s, DWORD pid) {
    if (!s || pid == 0u) return false;
    for (size_t i = 0; i < s->n; i++) if (s->pids[i] == pid) return true;
    return false;
}

static bool sb_pidset_add(SbPidSet *s, DWORD pid) {
    if (pid == 0u) return true;
    if (sb_pidset_has(s, pid)) return true;
    if (s->n >= s->cap) {
        size_t nc = s->cap ? s->cap * 2u : 64u;
        DWORD *np = (DWORD *)realloc(s->pids, nc * sizeof(DWORD));
        if (!np) return false;
        s->pids = np;
        s->cap = nc;
    }
    s->pids[s->n++] = pid;
    return true;
}

typedef struct {
    DWORD frame_pid;
    DWORD app_pid;
} SbHostedPid;

static BOOL CALLBACK sb_core_window_cb(HWND hwnd, LPARAM lp) {
    SbHostedPid *s = (SbHostedPid *)lp;
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, 64u) == 0) return TRUE;
    if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") != 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0u && pid != s->frame_pid) {
        s->app_pid = pid;
        return FALSE;
    }
    return TRUE;
}

// A Store app's top-level window belongs to ApplicationFrameHost; its CoreWindow child is the app.
static DWORD sb_window_app_pid(HWND hwnd, DWORD owner_pid) {
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, 64u) == 0) return owner_pid;
    if (_wcsicmp(cls, L"ApplicationFrameWindow") != 0) return owner_pid;
    SbHostedPid s = { owner_pid, 0u };
    EnumChildWindows(hwnd, sb_core_window_cb, (LPARAM)&s);
    return s.app_pid != 0u ? s.app_pid : owner_pid;
}

static bool sb_window_owned_by(HWND hwnd, DWORD pid) {
    DWORD owner = 0;
    GetWindowThreadProcessId(hwnd, &owner);
    if (owner == pid) return true;
    return sb_window_app_pid(hwnd, owner) == pid;
}

typedef struct {
    SbPidSet pids;
    SbPidSet cabinet_pids;
} SbRunScan;

static BOOL CALLBACK sb_running_win_cb(HWND hwnd, LPARAM lp) {
    SbRunScan *s = (SbRunScan *)lp;
    if (!sb_is_running_app_window(hwnd)) return TRUE;
    DWORD owner = 0;
    GetWindowThreadProcessId(hwnd, &owner);
    DWORD pid = sb_window_app_pid(hwnd, owner);
    if (pid > 0u && pid != GetCurrentProcessId()) {
        (void)sb_pidset_add(&s->pids, pid);
        if (sb_is_cabinet_window(hwnd)) (void)sb_pidset_add(&s->cabinet_pids, pid);
    }
    return TRUE;
}

typedef struct {
    wchar_t path[SB_WPATH];
    wchar_t aumid[SB_WNAME];
} SbRunApp;

typedef struct {
    SbRunApp *v;
    size_t n;
    size_t cap;
} SbRunSet;

static bool sb_runset_has_path(const SbRunSet *s, const wchar_t *path) {
    if (!path || !path[0]) return false;
    for (size_t i = 0; i < s->n; i++)
        if (_wcsicmp(s->v[i].path, path) == 0) return true;
    return false;
}

static bool sb_runset_has_aumid(const SbRunSet *s, const wchar_t *aumid) {
    if (!aumid || !aumid[0]) return false;
    for (size_t i = 0; i < s->n; i++)
        if (_wcsicmp(s->v[i].aumid, aumid) == 0) return true;
    return false;
}

static void sb_runset_free(SbRunSet *s) {
    free(s->v);
    memset(s, 0, sizeof(*s));
}

typedef bool (*SbProcQueryFn)(DWORD pid, wchar_t *exe, size_t exe_cap,
                              wchar_t *aumid, size_t aumid_cap, void *ctx);

static bool sb_running_query_proc(DWORD pid, wchar_t *exe, size_t exe_cap,
                                  wchar_t *aumid, size_t aumid_cap, void *ctx) {
    (void)ctx;
    return sb_query_proc_image(pid, true, exe, exe_cap, aumid, aumid_cap);
}

static void sb_runset_push(SbRunSet *out, const wchar_t *exe, const wchar_t *aumid, bool has_cabinet) {
    if (!out || out->n >= out->cap || !exe || !exe[0]) return;
    const wchar_t *base = sb_base_w(exe);
    // Ghost ApplicationFrameHost windows with no CoreWindow child are not an app.
    if (_wcsicmp(base, L"ApplicationFrameHost.exe") == 0) return;
    // File Explorer only counts as running when a folder window (CabinetWClass) is open.
    if (_wcsicmp(base, L"explorer.exe") == 0 && !has_cabinet) return;
    sb_copy_lower_w(out->v[out->n].path, SB_WPATH, exe);
    sb_copy_lower_w(out->v[out->n].aumid, SB_WNAME, aumid ? aumid : L"");
    out->n++;
}

// Query only the unique windowed PIDs collected by EnumWindows instead of snapshotting and opening
// every process on the system.
static void sb_running_set_from_scan(const SbRunScan *scan, SbProcQueryFn query, void *ctx,
                                     SbRunSet *out) {
    memset(out, 0, sizeof(*out));
    if (!scan || scan->pids.n == 0u || !query) return;
    out->v = (SbRunApp *)calloc(scan->pids.n, sizeof(SbRunApp));
    if (!out->v) return;
    out->cap = scan->pids.n;

    SbPidSet denied;
    memset(&denied, 0, sizeof(denied));
    wchar_t exe[SB_WPATH];
    wchar_t aumid[SB_WNAME];
    for (size_t i = 0; i < scan->pids.n && out->n < out->cap; i++) {
        DWORD pid = scan->pids.pids[i];
        exe[0] = 0;
        aumid[0] = 0;
        if (!query(pid, exe, SB_WPATH, aumid, SB_WNAME, ctx)) {
            if (GetLastError() == ERROR_ACCESS_DENIED) (void)sb_pidset_add(&denied, pid);
            continue;
        }
        sb_runset_push(out, exe, aumid, sb_pidset_has(&scan->cabinet_pids, pid));
    }

    // Preserve the bare exe-name fallback only when a protected windowed process denied OpenProcess.
    if (denied.n > 0u && out->n < out->cap) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe;
            memset(&pe, 0, sizeof(pe));
            pe.dwSize = sizeof(pe);
            size_t left = denied.n;
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (!sb_pidset_has(&denied, pe.th32ProcessID)) continue;
                    sb_runset_push(out, pe.szExeFile, L"",
                                   sb_pidset_has(&scan->cabinet_pids, pe.th32ProcessID));
                    if (--left == 0u || out->n >= out->cap) break;
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    }
    free(denied.pids);
}

static void sb_running_set(SbRunSet *out) {
    memset(out, 0, sizeof(*out));
    SbRunScan scan;
    memset(&scan, 0, sizeof(scan));
    EnumWindows(sb_running_win_cb, (LPARAM)&scan);
    sb_running_set_from_scan(&scan, sb_running_query_proc, NULL, out);
    free(scan.pids.pids);
    free(scan.cabinet_pids.pids);
}

// ============================================================================
// .lnk resolution and file version strings
// ============================================================================

typedef struct {
    wchar_t target[SB_WPATH];
    wchar_t args[SB_WCMD];
    wchar_t workdir[SB_WPATH];
    wchar_t desc[SB_WNAME];
    wchar_t icon[SB_WPATH];
    wchar_t aumid[SB_WNAME];
    bool is_msi;
    bool has_virtual_pidl;
} SbLink;

typedef UINT (WINAPI *SbMsiGetShortcutTargetWFn)(LPCWSTR, LPWSTR, LPWSTR, LPWSTR);
typedef int (WINAPI *SbMsiGetComponentPathWFn)(LPCWSTR, LPCWSTR, LPWSTR, LPDWORD);

static INIT_ONCE g_msi_once = INIT_ONCE_STATIC_INIT;
static SbMsiGetShortcutTargetWFn g_msi_get_shortcut_target = NULL;
static SbMsiGetComponentPathWFn g_msi_get_component_path = NULL;

static BOOL CALLBACK sb_msi_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    // Loaded dynamically from System32 so package.blood link libs stay untouched.
    HMODULE mod = LoadLibraryExW(L"msi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (mod) {
        g_msi_get_shortcut_target = (SbMsiGetShortcutTargetWFn)(void *)GetProcAddress(mod, "MsiGetShortcutTargetW");
        g_msi_get_component_path = (SbMsiGetComponentPathWFn)(void *)GetProcAddress(mod, "MsiGetComponentPathW");
    }
    return TRUE;
}

static void sb_resolve_msi_shortcut(const wchar_t *lnk_path, SbLink *out) {
    (void)InitOnceExecuteOnce(&g_msi_once, sb_msi_init_cb, NULL, NULL);
    if (!g_msi_get_shortcut_target) return;
    wchar_t product[64] = {0};
    wchar_t feature[64] = {0};
    wchar_t component[64] = {0};
    if (g_msi_get_shortcut_target(lnk_path, product, feature, component) != ERROR_SUCCESS) return;
    out->is_msi = true;
    if (!g_msi_get_component_path || !product[0] || !component[0]) return;
    wchar_t path[SB_WPATH] = {0};
    DWORD cch = (DWORD)SB_WPATH;
    int state = g_msi_get_component_path(product, component, path, &cch);
    // INSTALLSTATE_LOCAL (3) or INSTALLSTATE_DEFAULT (5) with a real local path.
    if ((state == 3 || state == 5) && path[0]) {
        sb_normalize_slashes(path);
        if (sb_path_exists_w(path)) sb_copy_w(out->target, SB_WPATH, path);
    }
}

static bool sb_resolve_lnk(const wchar_t *lnk_path, SbLink *out) {
    memset(out, 0, sizeof(*out));
    IShellLinkW *sl = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl);
    if (FAILED(hr) || !sl) return false;
    IPersistFile *pf = NULL;
    hr = IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf);
    if (SUCCEEDED(hr) && pf) {
        hr = IPersistFile_Load(pf, lnk_path, STGM_READ);
        if (SUCCEEDED(hr)) {
            WIN32_FIND_DATAW fd;
            memset(&fd, 0, sizeof(fd));
            (void)IShellLinkW_GetPath(sl, out->target, SB_WPATH, &fd, 0);
            if (!out->target[0]) {
                wchar_t raw[SB_WPATH] = {0};
                if (SUCCEEDED(IShellLinkW_GetPath(sl, raw, SB_WPATH, &fd, SLGP_RAWPATH)) && raw[0]) {
                    DWORD en = ExpandEnvironmentStringsW(raw, out->target, SB_WPATH);
                    if (en == 0u || en > SB_WPATH) sb_copy_w(out->target, SB_WPATH, raw);
                }
            }
            (void)IShellLinkW_GetArguments(sl, out->args, SB_WCMD);
            (void)IShellLinkW_GetWorkingDirectory(sl, out->workdir, SB_WPATH);
            (void)IShellLinkW_GetDescription(sl, out->desc, SB_WNAME);
            int icon_idx = 0;
            (void)IShellLinkW_GetIconLocation(sl, out->icon, SB_WPATH, &icon_idx);

            IPropertyStore *ps = NULL;
            if (SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPropertyStore, (void **)&ps)) && ps) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(IPropertyStore_GetValue(ps, &PKEY_AppUserModel_ID, &pv))) {
                    if (pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0]) {
                        sb_copy_w(out->aumid, SB_WNAME, pv.pwszVal);
                    }
                    PropVariantClear(&pv);
                }
                IPropertyStore_Release(ps);
            }

            if (!out->target[0]) {
                PIDLIST_ABSOLUTE pidl = NULL;
                if (SUCCEEDED(IShellLinkW_GetIDList(sl, &pidl)) && pidl) {
                    wchar_t fs[SB_WPATH] = {0};
                    if (SHGetPathFromIDListEx(pidl, fs, SB_WPATH, GPFIDL_DEFAULT) && fs[0]) {
                        sb_copy_w(out->target, SB_WPATH, fs);
                    } else {
                        out->has_virtual_pidl = true;
                    }
                    ILFree(pidl);
                }
            }
        }
        IPersistFile_Release(pf);
    }
    IShellLinkW_Release(sl);
    if (FAILED(hr)) return false;

    sb_trim_w(out->args);
    if (out->workdir[0] && wcschr(out->workdir, L'%')) {
        wchar_t exp[SB_WPATH] = {0};
        DWORD en = ExpandEnvironmentStringsW(out->workdir, exp, SB_WPATH);
        if (en > 0u && en <= SB_WPATH) sb_copy_w(out->workdir, SB_WPATH, exp);
    }
    sb_trim_w(out->workdir);
    sb_trim_w(out->aumid);
    sb_normalize_slashes(out->target);
    bool installer_stub = out->target[0] && sb_contains_i(out->target, L"\\Windows\\Installer\\");
    if (!out->target[0] || installer_stub) {
        if (installer_stub) out->target[0] = 0;
        sb_resolve_msi_shortcut(lnk_path, out);
    }
    return true;
}

// 1-entry cache of the last scanned directory's desktop.ini presence (links are sorted by path, so
// siblings are adjacent). Avoids spinning up SHCreateItemFromParsingName + shell extensions for
// every unlocalized .lnk/.url/.appref-ms shortcut during cold scans.
typedef struct {
    wchar_t dir[SB_WPATH];
    wchar_t ini[SB_WPATH];
    bool has_ini;
} SbIniCache;

static void sb_shell_display_name(const wchar_t *path, const wchar_t *parent, SbIniCache *ic, wchar_t *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    if (parent && parent[0] && ic) {
        if (_wcsicmp(ic->dir, parent) != 0) {
            sb_copy_w(ic->dir, SB_WPATH, parent);
            ic->has_ini = sb_join_w(ic->ini, SB_WPATH, parent, L"desktop.ini") && sb_path_exists_w(ic->ini);
        }
        if (ic->has_ini) {
            const wchar_t *base = sb_base_w(path);
            wchar_t res[SB_WPATH] = {0};
            if (base && base[0] &&
                GetPrivateProfileStringW(L"LocalizedFileNames", base, L"", res, SB_WPATH, ic->ini) > 0u &&
                res[0]) {
                if (res[0] == L'@') {
                    if (FAILED(SHLoadIndirectString(res, out, (UINT)cap, NULL))) out[0] = 0;
                } else {
                    sb_copy_w(out, cap, res);
                }
                if (!out[0]) {
                    IShellItem *item = NULL;
                    if (SUCCEEDED(SHCreateItemFromParsingName(path, NULL, &IID_IShellItem, (void **)&item)) && item) {
                        LPWSTR disp = NULL;
                        if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_NORMALDISPLAY, &disp)) && disp && disp[0]) {
                            sb_copy_w(out, cap, disp);
                            CoTaskMemFree(disp);
                        } else if (disp) {
                            CoTaskMemFree(disp);
                        }
                        IShellItem_Release(item);
                    }
                }
            }
        }
    }
    sb_trim_w(out);
    if (out[0]) {
        static const wchar_t *exts[] = { L".lnk", L".url", L".appref-ms" };
        for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
            if (sb_ends_i(out, exts[i])) {
                out[wcslen(out) - wcslen(exts[i])] = 0;
                break;
            }
        }
    }
    if (!out[0]) sb_stem_w(path, out, cap);
}

// Resolve a .lnk on a thread whose COM apartment state is unknown (UI thread, plain worker).
static bool sb_resolve_lnk_auto(const wchar_t *lnk_path, SbLink *out) {
    SbCom com;
    sb_com_enter(&com);
    bool ok = sb_resolve_lnk(lnk_path, out);
    sb_com_leave(&com);
    return ok;
}

typedef struct {
    wchar_t description[SB_WNAME];
    wchar_t product[SB_WNAME];
    wchar_t company[SB_WNAME];
} SbVerInfo;

static void sb_version_strings(const wchar_t *path, SbVerInfo *out) {
    memset(out, 0, sizeof(*out));
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(path, &dummy);
    if (sz == 0u) return;
    void *block = malloc(sz);
    if (!block) return;
    if (!GetFileVersionInfoW(path, 0, sz, block)) { free(block); return; }
    struct { WORD lang; WORD cp; } *tr = NULL;
    UINT tr_len = 0;
    if (VerQueryValueW(block, L"\\VarFileInfo\\Translation", (void **)&tr, &tr_len) && tr_len >= sizeof(*tr) && tr) {
        wchar_t key[96];
        UINT dummy_len = 0;
        wchar_t *val = NULL;
        swprintf(key, 96, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
        if (VerQueryValueW(block, key, (void **)&val, &dummy_len) && val) sb_copy_w(out->description, SB_WNAME, val);
        val = NULL;
        swprintf(key, 96, L"\\StringFileInfo\\%04x%04x\\ProductName", tr->lang, tr->cp);
        if (VerQueryValueW(block, key, (void **)&val, &dummy_len) && val) sb_copy_w(out->product, SB_WNAME, val);
        val = NULL;
        swprintf(key, 96, L"\\StringFileInfo\\%04x%04x\\CompanyName", tr->lang, tr->cp);
        if (VerQueryValueW(block, key, (void **)&val, &dummy_len) && val) sb_copy_w(out->company, SB_WNAME, val);
    }
    free(block);
}

static long long sb_file_mtime(const wchar_t *path) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER u;
    u.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    u.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    if (u.QuadPart < 116444736000000000ull) return 0;
    return (long long)((u.QuadPart - 116444736000000000ull) / 10000000ull);
}

// ============================================================================
// Start Menu / AppsFolder catalog scan
// ============================================================================

typedef struct {
    wchar_t **v;
    size_t n;
    size_t cap;
} SbWList;

static void sb_wlist_free(SbWList *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    memset(l, 0, sizeof(*l));
}

static bool sb_wlist_push(SbWList *l, const wchar_t *s, size_t len) {
    if (l->n >= l->cap) {
        size_t nc = l->cap ? l->cap * 2u : 64u;
        wchar_t **nv = (wchar_t **)realloc(l->v, nc * sizeof(wchar_t *));
        if (!nv) return false;
        l->v = nv;
        l->cap = nc;
    }
    wchar_t *copy = (wchar_t *)malloc((len + 1u) * sizeof(wchar_t));
    if (!copy) return false;
    memcpy(copy, s, len * sizeof(wchar_t));
    copy[len] = 0;
    l->v[l->n++] = copy;
    return true;
}

static bool sb_wlist_has_i(const SbWList *l, const wchar_t *s) {
    if (!l || !s || !s[0]) return false;
    for (size_t i = 0; i < l->n; i++) {
        if (_wcsicmp(l->v[i], s) == 0) return true;
    }
    return false;
}

static void sb_wlist_add_unique_i(SbWList *l, const wchar_t *s) {
    if (!l || !s || !s[0] || sb_wlist_has_i(l, s)) return;
    (void)sb_wlist_push(l, s, wcslen(s));
}

typedef struct {
    SbWList links;
    SbWList bids;
    SbWList targets;
    SbWList titles;
    SbWList guard_paths;
    SbU8 guards;
    uint8_t drive_state[26]; // 0 = unknown, 1 = local, 2 = DRIVE_REMOTE (skip)
    bool record_guards;
    bool guards_overflow;
} SbScanSeen;

static void sb_scan_seen_free(SbScanSeen *s) {
    sb_wlist_free(&s->links);
    sb_wlist_free(&s->bids);
    sb_wlist_free(&s->targets);
    sb_wlist_free(&s->titles);
    sb_wlist_free(&s->guard_paths);
    free(s->guards.p);
    memset(&s->guards, 0, sizeof(s->guards));
}

static bool sb_cat_drive_is_remote(uint8_t drive_state[26], int idx) {
    if (idx < 0 || idx >= 26) return true;
    if (drive_state[idx] == 0u) {
        wchar_t root[4] = { (wchar_t)(L'A' + idx), L':', L'\\', 0 };
        UINT dt = GetDriveTypeW(root);
        drive_state[idx] = (dt == DRIVE_REMOTE) ? 2u : 1u;
    }
    return drive_state[idx] == 2u;
}

static void sb_scan_record_guard(SbScanSeen *seen, const wchar_t *target, bool is_msi, bool exists) {
    if (!seen || !seen->record_guards || seen->guards_overflow) return;
    if (!sb_win_cat_should_guard_lnk_target_w(target, is_msi)) return;
    int drv = sb_win_cat_guard_drive_index_w(target);
    if (sb_cat_drive_is_remote(seen->drive_state, drv)) return;
    if (sb_wlist_has_i(&seen->guard_paths, target)) return;
    if (seen->guard_paths.n >= SB_WIN_CAT_GUARD_MAX) {
        seen->guards_overflow = true;
        return;
    }
    size_t tlen = wcslen(target);
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, target, (int)tlen, NULL, 0, NULL, NULL);
    if (need <= 0 || (size_t)need >= SB_WIN_BID_PATH_MAX * 4u) {
        seen->guards_overflow = true;
        return;
    }
    size_t line_len = SB_WIN_CAT_GUARD_PREFIX_LEN + 2u + (size_t)need + 1u;
    if (!sb_u8_reserve(&seen->guards, line_len)) {
        seen->guards_overflow = true;
        return;
    }
    if (!sb_wlist_push(&seen->guard_paths, target, tlen)) {
        seen->guards_overflow = true;
        return;
    }
    size_t prev = seen->guards.len;
    sb_u8_raw(&seen->guards, SB_WIN_CAT_GUARD_PREFIX, SB_WIN_CAT_GUARD_PREFIX_LEN);
    sb_u8_ch(&seen->guards, exists ? '1' : '0');
    sb_u8_ch(&seen->guards, '\t');
    int wrote = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, target, (int)tlen,
        (char *)seen->guards.p + seen->guards.len, need, NULL, NULL
    );
    if (wrote != need) {
        seen->guards.len = prev;
        seen->guards_overflow = true;
        return;
    }
    seen->guards.len += (size_t)wrote;
    sb_u8_ch(&seen->guards, '\n');
}

static uint64_t sb_fnv1a_bytes(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static uint64_t sb_fnv1a_find(uint64_t h, const wchar_t *full, const WIN32_FIND_DATAW *fd) {
    // Mix an order-independent per-file hash into the caller's XOR/sum accumulator so NTFS/FAT
    // enumeration order never causes spurious cache misses.
    uint64_t fh = 14695981039346656037ull;
    fh = sb_fnv1a_bytes(fh, full, wcslen(full) * sizeof(wchar_t));
    fh = sb_fnv1a_bytes(fh, &fd->ftLastWriteTime, sizeof(fd->ftLastWriteTime));
    fh = sb_fnv1a_bytes(fh, &fd->nFileSizeLow, sizeof(fd->nFileSizeLow));
    fh = sb_fnv1a_bytes(fh, &fd->nFileSizeHigh, sizeof(fd->nFileSizeHigh));
    return h ^ fh;
}

static void sb_collect_links(const wchar_t *dir, int depth, int max_depth, bool is_desktop, SbWList *out, uint64_t *fp) {
    if (!dir || !dir[0] || depth > max_depth || out->n >= 4096u) return;
    wchar_t pat[SB_WPATH];
    if (!sb_join_w(pat, SB_WPATH, dir, L"*")) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        // Skip symlinks/junctions, but allow non-surrogate reparse points (e.g. OneDrive Desktop).
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
            IsReparseTagNameSurrogate(fd.dwReserved0)) continue;
        wchar_t full[SB_WPATH];
        if (!sb_join_w(full, SB_WPATH, dir, fd.cFileName)) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (depth >= max_depth) continue;
            if (_wcsicmp(fd.cFileName, L"Startup") == 0) continue;
            sb_collect_links(full, depth + 1, max_depth, is_desktop, out, fp);
        } else if (fp && _wcsicmp(fd.cFileName, L"desktop.ini") == 0) {
            *fp = sb_fnv1a_find(*fp, full, &fd);
        } else if (is_desktop) {
            if (sb_ends_i(fd.cFileName, L".url") || sb_ends_i(fd.cFileName, L".lnk")) {
                if (fp) *fp = sb_fnv1a_find(*fp, full, &fd);
                (void)sb_wlist_push(out, full, wcslen(full));
            }
        } else if (sb_ends_i(fd.cFileName, L".lnk") ||
                   sb_ends_i(fd.cFileName, L".appref-ms") ||
                   sb_ends_i(fd.cFileName, L".url")) {
            if (fp) *fp = sb_fnv1a_find(*fp, full, &fd);
            (void)sb_wlist_push(out, full, wcslen(full));
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int sb_wcmp_qsort(const void *a, const void *b) {
    const wchar_t *const *pa = (const wchar_t *const *)a;
    const wchar_t *const *pb = (const wchar_t *const *)b;
    return _wcsicmp(*pa, *pb);
}

static bool sb_is_word_char_w(wchar_t c) {
    return iswalnum(c) != 0;
}

static bool sb_contains_phrase_i(const wchar_t *s, const wchar_t *phrase) {
    if (!s || !phrase || !phrase[0]) return false;
    size_t pl = wcslen(phrase);
    for (const wchar_t *q = s; *q; q++) {
        if (_wcsnicmp(q, phrase, pl) != 0) continue;
        bool left_ok = (q == s) || !sb_is_word_char_w(q[-1]);
        bool right_ok = (q[pl] == 0) || !sb_is_word_char_w(q[pl]);
        if (left_ok && right_ok) return true;
    }
    return false;
}

static bool sb_starts_phrase_i(const wchar_t *s, const wchar_t *phrase) {
    if (!s || !phrase || !phrase[0]) return false;
    while (*s == L' ' || *s == L'\t') s++;
    size_t pl = wcslen(phrase);
    if (_wcsnicmp(s, phrase, pl) != 0) return false;
    return s[pl] == 0 || !sb_is_word_char_w(s[pl]);
}

static bool sb_ends_phrase_i(const wchar_t *s, const wchar_t *phrase) {
    if (!s || !phrase || !phrase[0]) return false;
    size_t sl = wcslen(s);
    while (sl > 0u && (s[sl - 1u] == L' ' || s[sl - 1u] == L'\t')) sl--;
    size_t pl = wcslen(phrase);
    if (sl < pl) return false;
    if (_wcsnicmp(s + sl - pl, phrase, pl) != 0) return false;
    return sl == pl || !sb_is_word_char_w(s[sl - pl - 1u]);
}

// Extract the target executable filename from Squirrel/Velopack Update.exe arguments
// (--processStart <exe> or --processStartAndWait <exe>, with optional '=' and quotes).
static bool sb_squirrel_extract_exe(const wchar_t *args, wchar_t *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!args || !args[0] || !out || cap < 2u) return false;
    static const wchar_t *flags[2] = { L"--processStartAndWait", L"--processStart" };
    for (const wchar_t *q = args; *q; q++) {
        if (q != args && q[-1] != L' ' && q[-1] != L'\t') continue;
        for (size_t f = 0; f < 2u; f++) {
            size_t fl = wcslen(flags[f]);
            if (_wcsnicmp(q, flags[f], fl) != 0) continue;
            const wchar_t *p = q + fl;
            if (*p == L'=') {
                p++;
            } else if (*p == L' ' || *p == L'\t') {
                while (*p == L' ' || *p == L'\t') p++;
            } else {
                continue;
            }
            size_t n = 0u;
            if (*p == L'"') {
                p++;
                while (*p && *p != L'"' && n + 1u < cap) out[n++] = *p++;
            } else {
                while (*p && *p != L' ' && *p != L'\t' && n + 1u < cap) out[n++] = *p++;
            }
            out[n] = 0;
            if (n == 0u || wcschr(out, L'\\') || wcschr(out, L'/') || wcschr(out, L':') ||
                wcscmp(out, L".") == 0 || wcscmp(out, L"..") == 0) {
                out[0] = 0;
                return false;
            }
            return true;
        }
    }
    return false;
}

static int sb_cmp_app_ver_dir(const wchar_t *a, const wchar_t *b) {
    const wchar_t *pa = (_wcsnicmp(a, L"app-", 4) == 0) ? a + 4 : a;
    const wchar_t *pb = (_wcsnicmp(b, L"app-", 4) == 0) ? b + 4 : b;
    for (int part = 0; part < 4; part++) {
        unsigned long va = 0, vb = 0;
        bool ha = sb_ascii_digit_w(*pa), hb = sb_ascii_digit_w(*pb);
        while (sb_ascii_digit_w(*pa)) { va = va * 10ul + (unsigned long)(*pa - L'0'); pa++; }
        while (sb_ascii_digit_w(*pb)) { vb = vb * 10ul + (unsigned long)(*pb - L'0'); pb++; }
        if (ha && hb && va != vb) return va > vb ? 1 : -1;
        if (ha != hb) return ha ? 1 : -1;
        if (*pa == L'.') pa++;
        if (*pb == L'.') pb++;
        if (!*pa && !*pb) break;
    }
    return _wcsicmp(a, b);
}

// Resolve a Squirrel Update.exe + --processStart <exe> to the newest sibling app-*\<exe>
// (or current\<exe> for Velopack) so running-dot and lifecycle actions match the real process.
static bool sb_squirrel_resolve_exe(const wchar_t *update_exe, const wchar_t *proc_exe, wchar_t *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!update_exe || !update_exe[0] || !proc_exe || !proc_exe[0] || !out || cap < 2u) return false;
    wchar_t dir[SB_WPATH];
    sb_dir_w(update_exe, dir, SB_WPATH);
    if (!dir[0]) return false;

    wchar_t pat[SB_WPATH];
    if (!sb_join_w(pat, SB_WPATH, dir, L"app-*")) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    wchar_t best_name[SB_WNAME] = {0};
    wchar_t best_path[SB_WPATH] = {0};
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            wchar_t sub[SB_WPATH], cand[SB_WPATH];
            if (!sb_join_w(sub, SB_WPATH, dir, fd.cFileName)) continue;
            if (!sb_join_w(cand, SB_WPATH, sub, proc_exe)) continue;
            if (!sb_path_exists_w(cand) || sb_path_isdir_w(cand)) continue;
            if (!best_path[0] || sb_cmp_app_ver_dir(fd.cFileName, best_name) > 0) {
                sb_copy_w(best_name, SB_WNAME, fd.cFileName);
                sb_copy_w(best_path, SB_WPATH, cand);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (!best_path[0]) {
        wchar_t cur[SB_WPATH], cand[SB_WPATH];
        if (sb_join_w(cur, SB_WPATH, dir, L"current") &&
            sb_join_w(cand, SB_WPATH, cur, proc_exe) &&
            sb_path_exists_w(cand) && !sb_path_isdir_w(cand)) {
            sb_copy_w(best_path, SB_WPATH, cand);
        }
    }
    if (!best_path[0]) return false;
    sb_copy_w(out, cap, best_path);
    return true;
}

static bool sb_msiexec_is_uninstall(const wchar_t *args) {
    if (!args || !args[0]) return false;
    for (const wchar_t *q = args; *q; q++) {
        if (*q != L'/' && *q != L'-') continue;
        if (q != args && q[-1] != L' ' && q[-1] != L'\t') continue;
        if ((q[1] == L'x' || q[1] == L'X') &&
            (q[2] == 0 || q[2] == L' ' || q[2] == L'\t' || q[2] == L'{')) {
            return true;
        }
        if (_wcsnicmp(q + 1, L"uninstall", 9) == 0 &&
            (q[10] == 0 || q[10] == L' ' || q[10] == L'\t' || q[10] == L'{')) {
            return true;
        }
    }
    return false;
}

static bool sb_name_is_junk_ex(const wchar_t *name, bool allow_updater_suffix) {
    if (!name || !name[0]) return false;
    static const wchar_t *any_phrase[] = {
        L"uninstall", L"uninstaller", L"readme", L"read me", L"documentation",
        L"release notes", L"what's new", L"whats new", L"changelog", L"change log",
        L"license", L"licence", L"website", L"homepage", L"home page",
        L"check for updates", L"check for update", L"user manual", L"reference manual",
        L"user guide", L"quick start guide", L"getting started", L"online support",
        L"visit website", L"eula", L"legal notices", L"third-party notices",
    };
    static const wchar_t *prefix_phrase[] = {
        L"repair", L"remove", L"modify or repair",
    };
    static const wchar_t *suffix_phrase[] = {
        L"help", L"manual", L"manuals", L"support",
        L"on the web", L"web site",
    };
    for (size_t i = 0; i < sizeof(any_phrase) / sizeof(any_phrase[0]); i++) {
        if (sb_contains_phrase_i(name, any_phrase[i])) return true;
    }
    for (size_t i = 0; i < sizeof(prefix_phrase) / sizeof(prefix_phrase[0]); i++) {
        if (sb_starts_phrase_i(name, prefix_phrase[i])) return true;
    }
    for (size_t i = 0; i < sizeof(suffix_phrase) / sizeof(suffix_phrase[0]); i++) {
        if (sb_ends_phrase_i(name, suffix_phrase[i])) return true;
    }
    if (!allow_updater_suffix && sb_ends_phrase_i(name, L"updater")) return true;
    return false;
}

static bool sb_name_is_junk(const wchar_t *name) {
    return sb_name_is_junk_ex(name, false);
}

static bool sb_has_non_ws_w(const wchar_t *s) {
    if (!s) return false;
    for (const wchar_t *q = s; *q; q++) {
        if (*q != L' ' && *q != L'\t' && *q != L'\r' && *q != L'\n') return true;
    }
    return false;
}

// True when a shortcut launches a script directly or runs a shell/script host with arguments.
static bool sb_link_runs_script_or_cmd(const wchar_t *target, const wchar_t *args) {
    if (!target || !target[0] || sb_has_uri_scheme_w(target)) return false;
    static const wchar_t *script_exts[] = {
        L".ps1", L".cmd", L".bat", L".vbs", L".vbe", L".js",
        L".jse", L".wsf", L".py", L".pyw", L".sh", L".ahk",
    };
    static const wchar_t *script_hosts[] = {
        L"powershell.exe", L"pwsh.exe", L"cmd.exe", L"wscript.exe", L"cscript.exe",
        L"wt.exe", L"bash.exe", L"wsl.exe", L"python.exe", L"pythonw.exe",
        L"py.exe", L"pyw.exe", L"node.exe", L"bun.exe",
        L"autohotkey.exe", L"autohotkey64.exe", L"autohotkey32.exe",
    };
    const wchar_t *base = sb_base_w(target);
    for (size_t i = 0; i < sizeof(script_exts) / sizeof(script_exts[0]); i++) {
        if (sb_ends_i(base, script_exts[i])) return true;
    }
    if (!sb_has_non_ws_w(args)) return false;
    for (size_t i = 0; i < sizeof(script_hosts) / sizeof(script_hosts[0]); i++) {
        if (_wcsicmp(base, script_hosts[i]) == 0) return true;
    }
    return false;
}

static bool sb_link_is_junk(const wchar_t *link_path, const wchar_t *target, const wchar_t *args) {
    static const wchar_t *exe_junk[] = {
        L"unins000.exe", L"unins001.exe", L"unins002.exe", L"uninstall.exe",
        L"uninstaller.exe", L"unwise.exe", L"setup.exe", L"updater.exe", L"install.exe",
    };
    static const wchar_t *doc_exts[] = {
        L".chm", L".hlp", L".txt", L".md", L".rtf", L".pdf", L".htm", L".html", L".log",
    };
    wchar_t stem[SB_WNAME];
    sb_stem_w(link_path, stem, SB_WNAME);
    bool allow_updater = sb_link_runs_script_or_cmd(target, args);
    if (sb_name_is_junk_ex(stem, allow_updater)) return true;
    if (target && target[0]) {
        const wchar_t *base = sb_base_w(target);
        if (_wcsicmp(base, L"update.exe") == 0) {
            wchar_t proc_exe[SB_WNAME];
            return !sb_squirrel_extract_exe(args, proc_exe, SB_WNAME);
        }
        if (_wcsicmp(base, L"msiexec.exe") == 0) {
            return sb_msiexec_is_uninstall(args);
        }
        for (size_t i = 0; i < sizeof(exe_junk) / sizeof(exe_junk[0]); i++) {
            if (_wcsicmp(base, exe_junk[i]) == 0) return true;
        }
        for (size_t i = 0; i < sizeof(doc_exts) / sizeof(doc_exts[0]); i++) {
            if (sb_ends_i(base, doc_exts[i])) return true;
        }
    }
    return false;
}

// Host/launcher binaries whose bare running process must not mark parameterized shortcuts running.
static bool sb_is_generic_host_exe(const wchar_t *exe) {
    if (!exe || !exe[0]) return false;
    const wchar_t *base = sb_base_w(exe);
    static const wchar_t *hosts[] = {
        L"explorer.exe", L"cmd.exe", L"powershell.exe", L"pwsh.exe",
        L"rundll32.exe", L"mmc.exe", L"control.exe", L"wscript.exe",
        L"cscript.exe", L"mshta.exe", L"msiexec.exe", L"conhost.exe",
        L"java.exe", L"javaw.exe", L"python.exe", L"pythonw.exe",
        L"chrome_proxy.exe", L"msedge_proxy.exe", L"update.exe",
    };
    for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); i++) {
        if (_wcsicmp(base, hosts[i]) == 0) return true;
    }
    return false;
}

static const wchar_t *sb_game_url_launcher(const wchar_t *url) {
    if (!url || !url[0]) return NULL;
    static const struct { const wchar_t *prefix; const wchar_t *kw; } schemes[] = {
        { L"steam://",                  L"game steam" },
        { L"com.epicgames.launcher://", L"game epic" },
        { L"uplay://",                  L"game ubisoft uplay" },
        { L"goggalaxy://",              L"game gog" },
        { L"battlenet://",              L"game battlenet blizzard" },
        { L"origin://",                 L"game origin ea" },
        { L"origin2://",                L"game origin ea" },
    };
    for (size_t i = 0; i < sizeof(schemes) / sizeof(schemes[0]); i++) {
        size_t pl = wcslen(schemes[i].prefix);
        if (_wcsnicmp(url, schemes[i].prefix, pl) == 0 && url[pl] != 0) return schemes[i].kw;
    }
    return NULL;
}

static void sb_compute_bid_lc(
    const wchar_t *target, const wchar_t *args, const wchar_t *workdir,
    const wchar_t *aumid, wchar_t *out, size_t cap
) {
    sb_win_compute_bid_lc_w(target, args, workdir, aumid, out, cap);
}

// Reject verbose shortcut/version description sentences so they never outrank real app/settings titles.
static bool sb_is_crisp_alt(const wchar_t *s, const wchar_t *title) {
    if (!s || !s[0]) return false;
    wchar_t tmp[SB_WNAME];
    sb_copy_w(tmp, SB_WNAME, s);
    sb_trim_w(tmp);
    size_t len = wcslen(tmp);
    if (len == 0u || len > 40u) return false;
    if (title && title[0] && _wcsicmp(tmp, title) == 0) return false;
    if (tmp[len - 1u] == L'.') return false;
    size_t spaces = 0u;
    for (size_t i = 0; i < len; i++) {
        wchar_t c = tmp[i];
        if (c == L' ') spaces++;
        if (c == L',' || c == L';' || c == L':' || c == L'|' ||
            c == 0x00AE || c == 0x2122 || c == 0x00A9) return false;
    }
    if (spaces > 3u) return false;
    static const wchar_t *bad_sub[] = {
        L"Operating System", L"Windows Host", L"Application Frame", L"Microsoft Corporation",
    };
    for (size_t i = 0; i < sizeof(bad_sub) / sizeof(bad_sub[0]); i++) {
        if (sb_contains_i(tmp, bad_sub[i])) return false;
    }
    static const wchar_t *bad_verbs[] = {
        L"Displays ", L"Display ", L"Opens ", L"Starts ", L"Provides ", L"Launches ",
        L"Configures ", L"Manages ", L"Shows ", L"Allows ", L"Creates ", L"View ",
        L"Edit ", L"Run ", L"Use ", L"This ",
    };
    for (size_t i = 0; i < sizeof(bad_verbs) / sizeof(bad_verbs[0]); i++) {
        if (_wcsnicmp(tmp, bad_verbs[i], wcslen(bad_verbs[i])) == 0) return false;
    }
    return true;
}

static void sb_append_pipe_unique(wchar_t *buf, size_t cap, const wchar_t *val, const wchar_t *title) {
    if (!buf || cap == 0u || !val || !val[0]) return;
    if (title && title[0] && _wcsicmp(val, title) == 0) return;
    size_t vl = wcslen(val);
    size_t cur = wcslen(buf);
    for (size_t k = 0; k < cur;) {
        size_t e = k;
        while (buf[e] && buf[e] != L'|') e++;
        if (e - k == vl && _wcsnicmp(buf + k, val, vl) == 0) return;
        k = buf[e] ? e + 1u : e;
    }
    if (cur + vl + (cur > 0u ? 2u : 1u) > cap) return;
    if (cur > 0u) buf[cur++] = L'|';
    sb_copy_w(buf + cur, cap - cur, val);
}

static void sb_append_space_kw(wchar_t *buf, size_t cap, const wchar_t *val) {
    if (!buf || cap == 0u || !val || !val[0]) return;
    size_t cur = wcslen(buf);
    size_t vl = wcslen(val);
    if (cur + vl + (cur > 0u ? 2u : 1u) > cap) return;
    if (cur > 0u) buf[cur++] = L' ';
    sb_copy_w(buf + cur, cap - cur, val);
}

typedef struct {
    const wchar_t *title;
    const wchar_t *file;
    const wchar_t *alts;
    const wchar_t *kws;
    bool in_windir;
} SbSysTool;

// Curated Windows system and admin tools verified on disk under System32 / Windows.
// Every entry is a real file path so host_desktop.blood's Fs.exists launch check passes directly.
static const SbSysTool g_sys_tools[] = {
    { L"Device Manager",            L"devmgmt.msc",                  L"devmgmt",                   L"hardware drivers devices devmgmt", false },
    { L"Disk Management",           L"diskmgmt.msc",                 L"diskmgmt",                  L"partitions volumes drives format diskmgmt", false },
    { L"Services",                  L"services.msc",                 L"",                          L"daemons background startup services", false },
    { L"Event Viewer",              L"eventvwr.msc",                 L"eventvwr",                  L"logs crash errors eventvwr", false },
    { L"Registry Editor",           L"regedit.exe",                  L"regedit",                   L"regedit registry hklm hkcu", true },
    { L"Environment Variables",     L"SystemPropertiesAdvanced.exe", L"System Properties Advanced", L"env path environment variables sysdm", false },
    { L"Task Manager",              L"Taskmgr.exe",                  L"taskmgr",                   L"processes cpu memory performance taskmgr", false },
    { L"Resource Monitor",          L"resmon.exe",                   L"resmon",                    L"cpu memory disk network resmon", false },
    { L"Performance Monitor",       L"perfmon.msc",                  L"perfmon",                   L"counters diagnostics perfmon", false },
    { L"System Configuration",      L"msconfig.exe",                 L"msconfig",                  L"boot startup services msconfig", false },
    { L"System Information",        L"msinfo32.exe",                 L"msinfo32",                  L"specs hardware bios msinfo32", false },
    { L"Computer Management",       L"compmgmt.msc",                 L"compmgmt",                  L"admin system tools compmgmt", false },
    { L"Task Scheduler",            L"taskschd.msc",                 L"taskschd",                  L"cron scheduled tasks automation taskschd", false },
    { L"Windows Defender Firewall", L"wf.msc",                       L"wf",                        L"firewall network security rules wf", false },
    { L"Local Group Policy Editor", L"gpedit.msc",                   L"gpedit",                    L"group policy gpo gpedit", false },
    { L"Disk Cleanup",              L"cleanmgr.exe",                 L"cleanmgr",                  L"storage temp cache cleanmgr", false },
    { L"DirectX Diagnostic Tool",   L"dxdiag.exe",                   L"dxdiag",                    L"directx gpu graphics dxdiag", false },
    { L"Control Panel",             L"control.exe",                  L"control",                   L"settings classic control panel", false },
    { L"Programs and Features",     L"appwiz.cpl",                   L"appwiz",                    L"uninstall add remove programs appwiz", false },
    { L"Network Connections",       L"ncpa.cpl",                     L"ncpa",                      L"adapters ethernet wifi ip ncpa", false },
    { L"Sound Control Panel",       L"mmsys.cpl",                    L"mmsys",                     L"audio playback recording mmsys", false },
    { L"Power Options",             L"powercfg.cpl",                 L"powercfg",                  L"power plan battery sleep powercfg", false },
    { L"Windows Features",          L"OptionalFeatures.exe",         L"OptionalFeatures",          L"turn windows features on off wsl hyper-v", false },
    { L"About Windows",             L"winver.exe",                   L"winver",                    L"winver version build", false },
    { L"Character Map",             L"charmap.exe",                  L"charmap",                   L"symbols unicode glyphs charmap", false },
    { L"System Properties",         L"sysdm.cpl",                    L"sysdm",                     L"computer name domain hardware sysdm", false },
};

static const SbSysTool *sb_match_sys_tool(const wchar_t *target, const wchar_t *args, const wchar_t *aumid) {
    const wchar_t *base = (target && target[0]) ? sb_base_w(target) : L"";
    bool has_args = args && args[0];
    // Parameterized generic-host shortcuts (e.g. Administrative Tools.lnk ->
    // `control.exe /name Microsoft.AdministrativeTools`) must not inherit Control Panel's alts/kws.
    bool host_with_args = has_args && base[0] && sb_is_generic_host_exe(base);
    bool is_cpl_aumid = aumid && _wcsicmp(aumid, L"Microsoft.Windows.ControlPanel") == 0;
    for (size_t i = 0; i < sizeof(g_sys_tools) / sizeof(g_sys_tools[0]); i++) {
        if (is_cpl_aumid && _wcsicmp(g_sys_tools[i].file, L"control.exe") == 0) return &g_sys_tools[i];
        if (base[0] && !host_with_args && _wcsicmp(base, g_sys_tools[i].file) == 0) return &g_sys_tools[i];
        if (has_args && _wcsicmp(base, L"mmc.exe") == 0 &&
            sb_contains_i(args, g_sys_tools[i].file)) return &g_sys_tools[i];
    }
    return NULL;
}

static void sb_cat_row_ex(
    SbU8 *b, const wchar_t *full, const wchar_t *canon, const wchar_t *parent,
    const wchar_t *bid, const wchar_t *title, const wchar_t *alts,
    const wchar_t *kws, int prio, int has_icon, int running, long long mtime,
    int can_runas
) {
    sb_u8_wide(b, full);       sb_u8_ch(b, '\t');
    sb_u8_wide(b, canon);      sb_u8_ch(b, '\t');
    sb_u8_wide(b, parent);     sb_u8_ch(b, '\t');
    sb_u8_wide(b, bid);        sb_u8_ch(b, '\t');
    sb_u8_wide(b, title);      sb_u8_ch(b, '\t');
    sb_u8_wide(b, alts);       sb_u8_ch(b, '\t');
    sb_u8_wide(b, kws);        sb_u8_ch(b, '\t');
    sb_u8_u64(b, (uint64_t)prio); sb_u8_ch(b, '\t');
    sb_u8_u64(b, (uint64_t)has_icon); sb_u8_ch(b, '\t');
    sb_u8_u64(b, (uint64_t)running); sb_u8_ch(b, '\t');
    {
        char tmp[32];
        int n = snprintf(tmp, sizeof(tmp), "%lld", mtime);
        if (n > 0) sb_u8_raw(b, tmp, (size_t)n);
    }
    if (can_runas) {
        sb_u8_ch(b, '\t');
        sb_u8_ch(b, '1');
    }
    sb_u8_ch(b, '\n');
}

static void sb_cat_row(
    SbU8 *b, const wchar_t *full, const wchar_t *canon, const wchar_t *parent,
    const wchar_t *bid, const wchar_t *title, const wchar_t *alts,
    const wchar_t *kws, int prio, int has_icon, int running, long long mtime
) {
    sb_cat_row_ex(b, full, canon, parent, bid, title, alts, kws, prio, has_icon, running, mtime, 0);
}

static void sb_scan_links_list(
    SbU8 *b, SbWList *links, int prio, bool is_desktop, const wchar_t *windir,
    const SbRunSet *run, SbScanSeen *seen, SbIniCache *ic, size_t *found
) {
    if (!links || links->n == 0u) return;
    if (links->n > 1u) qsort(links->v, links->n, sizeof(wchar_t *), sb_wcmp_qsort);
    for (size_t i = 0; i < links->n; i++) {
        if (b->len + 4096u > (size_t)0x4000000u) break; // 64 MB safety cap
        const wchar_t *lnk = links->v[i];
        if (sb_wlist_has_i(&seen->links, lnk)) continue;
        sb_wlist_add_unique_i(&seen->links, lnk);

        wchar_t parent[SB_WPATH];
        sb_dir_w(lnk, parent, SB_WPATH);

        // Allowlisted game .url shortcuts (Steam, Epic, Ubisoft, GOG, Battle.net, EA/Origin).
        if (sb_ends_i(lnk, L".url")) {
            wchar_t url[SB_WPATH] = {0};
            GetPrivateProfileStringW(L"InternetShortcut", L"URL", L"", url, SB_WPATH, lnk);
            sb_trim_w(url);
            const wchar_t *game_kw = sb_game_url_launcher(url);
            if (!game_kw) continue;
            wchar_t title[SB_WNAME];
            sb_shell_display_name(lnk, parent, ic, title, SB_WNAME);
            if (!title[0] || sb_name_is_junk(title)) continue;
            wchar_t canon_lc[SB_WPATH], bid_lc[SB_WPATH];
            sb_copy_lower_w(canon_lc, SB_WPATH, lnk);
            sb_copy_lower_w(bid_lc, SB_WPATH, url);
            sb_wlist_add_unique_i(&seen->bids, bid_lc);
            sb_wlist_add_unique_i(&seen->titles, title);
            sb_cat_row(b, lnk, canon_lc, parent, bid_lc, title, L"", game_kw,
                       prio, 1, 0, sb_file_mtime(lnk));
            (*found)++;
            continue;
        }

        // ClickOnce .appref-ms shortcuts (Start Menu only).
        if (sb_ends_i(lnk, L".appref-ms")) {
            if (is_desktop) continue;
            wchar_t title[SB_WNAME];
            sb_shell_display_name(lnk, parent, ic, title, SB_WNAME);
            if (!title[0] || sb_name_is_junk(title)) continue;
            wchar_t canon_lc[SB_WPATH];
            sb_copy_lower_w(canon_lc, SB_WPATH, lnk);
            sb_wlist_add_unique_i(&seen->bids, canon_lc);
            sb_wlist_add_unique_i(&seen->titles, title);
            sb_cat_row(b, lnk, canon_lc, parent, canon_lc, title, L"", L"",
                       prio, 1, 0, sb_file_mtime(lnk));
            (*found)++;
            continue;
        }

        SbLink link;
        if (!sb_resolve_lnk(lnk, &link)) continue;
        const wchar_t *target = link.target;
        if (sb_link_is_junk(lnk, target, link.args)) continue;

        if (is_desktop) {
            // Strict Desktop .lnk filter: existing local non-system .exe files only. Check the
            // path filter and remote-drive state before probing disk so network paths are untouched.
            if (!sb_win_desktop_lnk_target_allowed_w(target, windir)) continue;
            int drv = sb_win_cat_guard_drive_index_w(target);
            if (sb_cat_drive_is_remote(seen->drive_state, drv)) continue;
            if (!sb_path_exists_w(target)) {
                sb_scan_record_guard(seen, target, link.is_msi, false);
                continue;
            }
            if (sb_path_isdir_w(target)) continue;
        }

        bool target_is_uri = target[0] && sb_has_uri_scheme_w(target);
        bool has_local_target = target[0] && !target_is_uri && !link.is_msi;
        if (!is_desktop && has_local_target && !sb_path_exists_w(target)) {
            sb_scan_record_guard(seen, target, link.is_msi, false);
            continue;
        }
        if (!target[0] && !link.is_msi && !link.has_virtual_pidl) continue;
        if (!target[0]) target = lnk;

        bool allow_updater = !is_desktop && sb_link_runs_script_or_cmd(link.target, link.args);
        wchar_t title[SB_WNAME];
        sb_shell_display_name(lnk, parent, ic, title, SB_WNAME);
        if (!title[0] || sb_name_is_junk_ex(title, allow_updater)) continue;

        // Squirrel Update.exe --processStart <exe>: resolve canon to the newest app-*\<exe>
        // while keeping `lnk` as the launch path.
        bool is_squirrel = false;
        wchar_t squirrel_exe[SB_WPATH] = {0};
        if (_wcsicmp(sb_base_w(target), L"update.exe") == 0) {
            wchar_t proc_exe[SB_WNAME] = {0};
            if (sb_squirrel_extract_exe(link.args, proc_exe, SB_WNAME)) {
                is_squirrel = true;
                (void)sb_squirrel_resolve_exe(target, proc_exe, squirrel_exe, SB_WPATH);
            }
        }

        wchar_t bid_lc[SB_WPATH + SB_WCMD + SB_WPATH + 8u];
        sb_compute_bid_lc(target, link.args, link.workdir, link.aumid,
                          bid_lc, sizeof(bid_lc) / sizeof(bid_lc[0]));

        if (is_desktop) {
            bool dup = sb_win_desktop_lnk_is_duplicate(
                sb_wlist_has_i(&seen->bids, bid_lc),
                sb_wlist_has_i(&seen->titles, title),
                sb_wlist_has_i(&seen->targets, target),
                squirrel_exe[0] != 0 && sb_wlist_has_i(&seen->targets, squirrel_exe),
                sb_has_non_ws_w(link.args)
            );
            if (dup) continue;
        }

        if (has_local_target) {
            sb_scan_record_guard(seen, link.target, link.is_msi, true);
        }

        wchar_t stem[SB_WNAME];
        sb_stem_w(lnk, stem, SB_WNAME);

        bool target_is_dir = !target_is_uri && sb_path_isdir_w(target);
        bool generic_host = sb_is_generic_host_exe(target);
        bool host_with_args = generic_host && link.args[0] != 0;
        const wchar_t *info_exe = squirrel_exe[0] ? squirrel_exe : target;

        SbVerInfo vi;
        memset(&vi, 0, sizeof(vi));
        if (!target_is_uri && !target_is_dir && (!generic_host || squirrel_exe[0]) &&
            sb_ends_i(info_exe, L".exe")) {
            sb_version_strings(info_exe, &vi);
        }

        // Crisp alternate names and keywords only — never index verbose .lnk description sentences.
        wchar_t alts[512] = {0};
        wchar_t kws[512] = {0};
        sb_append_pipe_unique(alts, 512u, stem, title);
        if (!target_is_uri && !target_is_dir && (!generic_host || squirrel_exe[0]) &&
            (sb_ends_i(info_exe, L".exe") || sb_ends_i(info_exe, L".msc") || sb_ends_i(info_exe, L".cpl"))) {
            wchar_t exe_stem[SB_WNAME];
            sb_stem_w(info_exe, exe_stem, SB_WNAME);
            sb_append_pipe_unique(alts, 512u, exe_stem, title);
            if (exe_stem[0] && _wcsicmp(exe_stem, title) != 0) sb_append_space_kw(kws, 512u, exe_stem);
        }
        if (vi.description[0] && sb_is_crisp_alt(vi.description, title)) {
            sb_append_pipe_unique(alts, 512u, vi.description, title);
        }
        const SbSysTool *tool = sb_match_sys_tool(target, link.args, link.aumid);
        if (tool) {
            if (tool->alts[0]) sb_append_pipe_unique(alts, 512u, tool->alts, title);
            if (tool->kws[0]) sb_append_space_kw(kws, 512u, tool->kws);
            sb_wlist_add_unique_i(&seen->targets, tool->file);
        }
        if (vi.company[0] && _wcsicmp(vi.company, L"Microsoft Corporation") != 0 &&
            wcslen(vi.company) <= 48u) {
            sb_append_space_kw(kws, 512u, vi.company);
        }

        // Parameterized host shortcuts (explorer.exe <folder>, cmd.exe /k ..., rundll32, mmc),
        // folder shortcuts, and URI shortcuts must never inherit the bare host's running dot.
        wchar_t canon_lc[SB_WPATH];
        int running = 0;
        if (is_squirrel) {
            if (squirrel_exe[0]) {
                sb_copy_lower_w(canon_lc, SB_WPATH, squirrel_exe);
                if (run && sb_runset_has_path(run, squirrel_exe)) running = 1;
            } else {
                sb_copy_lower_w(canon_lc, SB_WPATH, lnk);
            }
        } else if (target_is_dir || target_is_uri || host_with_args || target == lnk) {
            sb_copy_lower_w(canon_lc, SB_WPATH, lnk);
        } else {
            sb_copy_lower_w(canon_lc, SB_WPATH, target);
            if (run && sb_runset_has_path(run, target)) running = 1;
        }
        if (!running && run && link.aumid[0] && sb_runset_has_aumid(run, link.aumid)) running = 1;

        sb_wlist_add_unique_i(&seen->bids, bid_lc);
        if (!target_is_uri && !target_is_dir && !link.args[0]) sb_wlist_add_unique_i(&seen->targets, target);
        if (squirrel_exe[0]) sb_wlist_add_unique_i(&seen->targets, squirrel_exe);
        sb_wlist_add_unique_i(&seen->titles, title);

        int row_prio = is_desktop ? 1 : prio;
        int has_icon = (!target_is_uri && sb_path_exists_w(target)) ? 1 : (link.icon[0] != 0 ? 1 : 0);
        sb_cat_row(b, lnk, canon_lc, parent, bid_lc, title, alts, kws,
                   row_prio, has_icon, running, sb_file_mtime(lnk));
        (*found)++;
    }
}

static bool sb_known_folder_w(const KNOWNFOLDERID *id, wchar_t *out, size_t cap);

_Static_assert(sizeof(wchar_t) == 2u, "Windows wchar_t must be UTF-16");

static bool sb_windows_apps_dir_w(wchar_t *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = 0;
    wchar_t lad[SB_WPATH];
    if (!sb_known_folder_w(&FOLDERID_LocalAppData, lad, SB_WPATH)) return false;
    if (!sb_is_drive_abs_w(lad) || wcschr(lad + 2, L':') != NULL) return false;
    return sb_join_w(out, cap, lad, L"Microsoft\\WindowsApps");
}

// Resolve a strict `shell:AppsFolder\<PFN>!<AppId>` target to a verified IO_REPARSE_TAG_APPEXECLINK
// v3 `.exe` alias directly inside `<win_apps_dir>\<PFN>\` whose embedded AUMID matches (ASCII
// case-insensitive). Launching the alias via ShellExecuteExW("runas") preserves MSIX package
// identity, unlike running the target under Program Files\WindowsApps directly. Pass out=NULL to
// probe whether an eligible alias exists without copying its path.
static bool sb_resolve_appsfolder_runas_alias_in(
    const wchar_t *win_apps_dir, const wchar_t *target, wchar_t *out, size_t cap
) {
    if (out && cap > 0u) out[0] = 0;
    if (!win_apps_dir || !win_apps_dir[0] || !target || !target[0]) return false;
    if (out && cap < 2u) return false;
    if (!sb_is_drive_abs_w(win_apps_dir) || wcschr(win_apps_dir + 2, L':') != NULL) return false;

    char ascii[SB_WIN_APPSFOLDER_TARGET_MAX + 1u];
    size_t tlen = 0u;
    while (target[tlen] != 0) {
        if (tlen >= SB_WIN_APPSFOLDER_TARGET_MAX || (uint32_t)target[tlen] > 0x7Fu) return false;
        ascii[tlen] = (char)target[tlen];
        tlen++;
    }
    ascii[tlen] = '\0';

    SbWinAppsFolderAumid parsed;
    if (!sb_win_parse_appsfolder_aumid(ascii, &parsed)) return false;

    wchar_t pfn_w[SB_WIN_APPSFOLDER_TARGET_MAX + 1u];
    for (size_t i = 0u; i < parsed.pfn_len; i++) pfn_w[i] = (wchar_t)(uint8_t)parsed.pfn[i];
    pfn_w[parsed.pfn_len] = 0;

    wchar_t pfn_dir[SB_WPATH];
    if (!sb_join_w(pfn_dir, SB_WPATH, win_apps_dir, pfn_w)) return false;
    DWORD dir_attr = GetFileAttributesW(pfn_dir);
    if (dir_attr == INVALID_FILE_ATTRIBUTES ||
        (dir_attr & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (dir_attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return false;
    }

    wchar_t pat[SB_WPATH];
    if (!sb_join_w(pat, SB_WPATH, pfn_dir, L"*.exe")) return false;
    WIN32_FIND_DATAW fd;
    HANDLE hf = FindFirstFileW(pat, &fd);
    if (hf == INVALID_HANDLE_VALUE) return false;

    uint8_t *rbuf = NULL;
    wchar_t best_name[MAX_PATH] = {0};
    size_t best_name_len = 0u;
    wchar_t best_path[SB_WPATH] = {0};
    bool best_matches_target = false;
    bool found = false;
    size_t guard = 0u;
    do {
        if (guard++ >= 256u) break;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) continue;
        if (fd.dwReserved0 != SB_WIN_IO_REPARSE_TAG_APPEXECLINK) continue;

        size_t nlen = wcslen(fd.cFileName);
        if (nlen == 0u || nlen >= MAX_PATH) continue;
        SbWinUtf16LeSpan name_span = { (const uint8_t *)fd.cFileName, nlen };
        if (!sb_win_is_alias_exe_name(name_span)) continue;

        wchar_t cand[SB_WPATH];
        if (!sb_join_w(cand, SB_WPATH, pfn_dir, fd.cFileName)) continue;

        if (!rbuf) {
            rbuf = (uint8_t *)malloc(SB_WIN_REPARSE_MAX_BUFFER_SIZE);
            if (!rbuf) break;
        }
        HANDLE h = CreateFileW(
            cand, FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL
        );
        if (h == INVALID_HANDLE_VALUE) continue;
        DWORD got = 0u;
        BOOL ok = DeviceIoControl(
            h, FSCTL_GET_REPARSE_POINT, NULL, 0,
            rbuf, SB_WIN_REPARSE_MAX_BUFFER_SIZE, &got, NULL
        );
        CloseHandle(h);
        if (!ok || got == 0u) continue;

        SbWinAppExecLinkV3 link;
        if (!sb_win_parse_appexeclink_v3(rbuf, (size_t)got, &link)) continue;
        if (!sb_win_utf16le_eq_ascii_ci(link.aumid, parsed.aumid, parsed.aumid_len)) continue;

        if (!out) {
            found = true;
            break;
        }
        bool matches_target = sb_win_utf16le_eq_ci(name_span, sb_win_utf16le_basename(link.target_exe));
        SbWinUtf16LeSpan best_span = { found ? (const uint8_t *)best_name : NULL, best_name_len };
        if (sb_win_alias_is_better(name_span, matches_target, best_span, best_matches_target)) {
            memcpy(best_name, fd.cFileName, (nlen + 1u) * sizeof(wchar_t));
            best_name_len = nlen;
            sb_copy_w(best_path, SB_WPATH, cand);
            best_matches_target = matches_target;
            found = true;
        }
    } while (FindNextFileW(hf, &fd));

    FindClose(hf);
    free(rbuf);
    if (!found) return false;
    if (out) {
        size_t plen = wcslen(best_path);
        if (plen == 0u || plen + 1u > cap) return false;
        memcpy(out, best_path, (plen + 1u) * sizeof(wchar_t));
    }
    return true;
}

#ifdef SB_APPS_OWNS_LAUNCHERS
static bool sb_resolve_appsfolder_runas_alias(const wchar_t *target, wchar_t *out, size_t cap) {
    if (out && cap > 0u) out[0] = 0;
    wchar_t win_apps[SB_WPATH];
    if (!sb_windows_apps_dir_w(win_apps, SB_WPATH)) return false;
    return sb_resolve_appsfolder_runas_alias_in(win_apps, target, out, cap);
}
#endif

static void sb_scan_apps_folder(SbU8 *b, const SbRunSet *run, SbScanSeen *seen, size_t *found) {
    IShellItem *folder = NULL;
    HRESULT hr = SHGetKnownFolderItem(&FOLDERID_AppsFolder, KF_FLAG_DEFAULT, NULL, &IID_IShellItem, (void **)&folder);
    if (FAILED(hr) || !folder) return;
    IEnumShellItems *items = NULL;
    hr = IShellItem_BindToHandler(folder, NULL, &BHID_EnumItems, &IID_IEnumShellItems, (void **)&items);
    if (FAILED(hr) || !items) { IShellItem_Release(folder); return; }
    wchar_t win_apps_dir[SB_WPATH] = {0};
    bool has_win_apps = sb_windows_apps_dir_w(win_apps_dir, SB_WPATH) && sb_path_isdir_w(win_apps_dir);
    IShellItem *child = NULL;
    size_t guard = 0;
    while (guard++ < 4096u && IEnumShellItems_Next(items, 1, &child, NULL) == S_OK && child) {
        wchar_t aumid[SB_WNAME];
        aumid[0] = 0;
        IShellItem2 *item2 = NULL;
        if (SUCCEEDED(IShellItem_QueryInterface(child, &IID_IShellItem2, (void **)&item2)) && item2) {
            LPWSTR id = NULL;
            if (SUCCEEDED(IShellItem2_GetString(item2, &PKEY_AppUserModel_ID, &id)) && id) {
                sb_copy_w(aumid, SB_WNAME, id);
                CoTaskMemFree(id);
            }
            IShellItem2_Release(item2);
        }
        // The AppsFolder also lists desktop apps (as CLSIDs/parsing names); filter to unseen
        // packaged AUMIDs before calling GetDisplayName so desktop shortcuts are skipped cheaply
        // and Start Menu .lnk shortcuts sharing the exact same AUMID are not duplicated.
        wchar_t bid_lc[SB_WNAME];
        bid_lc[0] = 0;
        if (aumid[0] && sb_looks_like_aumid(aumid)) {
            sb_copy_lower_w(bid_lc, SB_WNAME, aumid);
        }
        if (bid_lc[0] && !sb_wlist_has_i(&seen->bids, bid_lc)) {
            wchar_t title[SB_WNAME];
            title[0] = 0;
            LPWSTR disp = NULL;
            if (SUCCEEDED(IShellItem_GetDisplayName(child, SIGDN_NORMALDISPLAY, &disp)) && disp) {
                sb_copy_w(title, SB_WNAME, disp);
                CoTaskMemFree(disp);
            }
            if (title[0] && !sb_contains_phrase_i(title, L"uninstall")) {
                wchar_t full[SB_WPATH];
                full[0] = 0;
                sb_copy_w(full, SB_WPATH, L"shell:AppsFolder\\");
                size_t cur = wcslen(full);
                sb_copy_w(full + cur, SB_WPATH - cur, aumid);

                // Publisher + package tokens as search keywords: Microsoft.WindowsCalculator_8wekyb3d8bbwe!App
                wchar_t kws[SB_WNAME];
                kws[0] = 0;
                size_t kw = 0;
                for (const wchar_t *q = aumid; *q && kw + 2u < SB_WNAME; q++) {
                    if (*q == L'!' || *q == L'_') break;
                    wchar_t c = (*q == L'.') ? L' ' : *q;
                    if (c == L' ' && (kw == 0u || kws[kw - 1u] == L' ')) continue;
                    kws[kw++] = c;
                }
                kws[kw] = 0;

                wchar_t canon_lc[SB_WPATH];
                sb_copy_lower_w(canon_lc, SB_WPATH, full);
                sb_wlist_add_unique_i(&seen->bids, bid_lc);
                sb_wlist_add_unique_i(&seen->titles, title);
                int can_runas = (has_win_apps &&
                                 sb_resolve_appsfolder_runas_alias_in(win_apps_dir, full, NULL, 0u)) ? 1 : 0;
                sb_cat_row_ex(b, full, canon_lc, L"Apps", bid_lc, title, L"", kws, 2, 1,
                              run && sb_runset_has_aumid(run, aumid) ? 1 : 0, 0, can_runas);
                (*found)++;
            }
        }
        IShellItem_Release(child);
        child = NULL;
    }
    IEnumShellItems_Release(items);
    IShellItem_Release(folder);
}

static void sb_scan_system_tools(SbU8 *b, const SbRunSet *run, SbScanSeen *seen, size_t *found) {
    wchar_t sysdir[MAX_PATH] = {0};
    wchar_t windir[MAX_PATH] = {0};
    UINT sn = GetSystemDirectoryW(sysdir, MAX_PATH);
    UINT wn = GetWindowsDirectoryW(windir, MAX_PATH);
    if (sn == 0u || sn >= MAX_PATH) sysdir[0] = 0;
    if (wn == 0u || wn >= MAX_PATH) windir[0] = 0;

    for (size_t i = 0; i < sizeof(g_sys_tools) / sizeof(g_sys_tools[0]); i++) {
        const SbSysTool *t = &g_sys_tools[i];
        const wchar_t *base_dir = t->in_windir ? windir : sysdir;
        if (!base_dir[0]) continue;
        wchar_t full[SB_WPATH];
        if (!sb_join_w(full, SB_WPATH, base_dir, t->file)) continue;
        if (!sb_path_exists_w(full) || sb_path_isdir_w(full)) continue;
        if (sb_wlist_has_i(&seen->targets, full) ||
            sb_wlist_has_i(&seen->targets, t->file) ||
            sb_wlist_has_i(&seen->bids, full) ||
            sb_wlist_has_i(&seen->titles, t->title)) continue;

        wchar_t canon_lc[SB_WPATH];
        sb_copy_lower_w(canon_lc, SB_WPATH, full);
        int running = (run && sb_ends_i(full, L".exe") && sb_runset_has_path(run, full)) ? 1 : 0;
        sb_wlist_add_unique_i(&seen->bids, canon_lc);
        sb_wlist_add_unique_i(&seen->targets, full);
        sb_wlist_add_unique_i(&seen->titles, t->title);
        sb_cat_row(b, full, canon_lc, base_dir, canon_lc, t->title, t->alts, t->kws,
                   1, 1, running, sb_file_mtime(full));
        (*found)++;
    }
}

static bool sb_app_paths_skip_exe(const wchar_t *base) {
    static const wchar_t *skip[] = {
        L"cmmigr.exe", L"fsquirt.exe", L"helpctr.exe", L"hh.exe", L"iediagcmd.exe",
        L"iexplore.exe", L"migwiz.exe", L"mip.exe", L"mplayer2.exe", L"pbrush.exe",
        L"sidebar.exe", L"tabtip.exe", L"wab.exe", L"wabmig.exe", L"write.exe",
        L"py.exe", L"pyw.exe", L"git.exe", L"bash.exe", L"sh.exe", L"node.exe",
    };
    if (sb_is_generic_host_exe(base)) return true;
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
        if (_wcsicmp(base, skip[i]) == 0) return true;
    }
    return false;
}

// Normalize and validate an App Paths (Default) value into an existing local .exe path.
// Windows allows (Default) to omit the .exe suffix; append it only when the final path
// component has no extension, and reject non-.exe targets, directories, ADS, and "..".
static bool sb_resolve_app_paths_exe(const wchar_t *raw, wchar_t *out, size_t cap) {
    if (!raw || !out || cap == 0u) return false;
    out[0] = 0;
    size_t rl = wcslen(raw);
    if (rl == 0u || rl >= cap) return false;
    memcpy(out, raw, (rl + 1u) * sizeof(wchar_t));

    sb_trim_w(out);
    size_t el = wcslen(out);
    if (el >= 2u && out[0] == L'"' && out[el - 1u] == L'"') {
        memmove(out, out + 1, (el - 2u) * sizeof(wchar_t));
        out[el - 2u] = 0;
        sb_trim_w(out);
    }
    sb_normalize_slashes(out);
    if (!sb_is_drive_abs_w(out) || wcschr(out + 2, L':') != NULL) goto fail;

    for (const wchar_t *p = out + 3; *p; ) {
        const wchar_t *sep = wcschr(p, L'\\');
        size_t slen = sep ? (size_t)(sep - p) : wcslen(p);
        if (slen == 2u && p[0] == L'.' && p[1] == L'.') goto fail;
        if (!sep) break;
        p = sep + 1;
    }

    const wchar_t *base = sb_base_w(out);
    if (!base[0]) goto fail;
    if (!sb_ends_i(out, L".exe")) {
        if (wcschr(base, L'.') != NULL) goto fail;
        el = wcslen(out);
        if (el + 4u >= cap) goto fail;
        memcpy(out + el, L".exe", 5u * sizeof(wchar_t));
    } else if (wcslen(base) <= 4u) {
        goto fail;
    }

    if (sb_contains_i(out, L"\\WindowsApps\\")) goto fail;
    if (!sb_path_exists_w(out) || sb_path_isdir_w(out)) goto fail;
    return true;

fail:
    out[0] = 0;
    return false;
}

static void sb_scan_app_paths_hive(SbU8 *b, HKEY root, const SbRunSet *run, SbScanSeen *seen, size_t *found) {
    HKEY hk = NULL;
    if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths",
                      0, KEY_READ, &hk) != ERROR_SUCCESS || !hk) return;
    wchar_t sub[SB_WNAME];
    for (DWORD i = 0; i < 2048u; i++) {
        DWORD slen = SB_WNAME;
        if (RegEnumKeyExW(hk, i, sub, &slen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        if (!sb_ends_i(sub, L".exe") || sb_app_paths_skip_exe(sub)) continue;
        HKEY child = NULL;
        if (RegOpenKeyExW(hk, sub, 0, KEY_READ, &child) != ERROR_SUCCESS || !child) continue;
        wchar_t raw[SB_WPATH] = {0};
        bool ok = sb_reg_sz(child, NULL, raw, SB_WPATH);
        RegCloseKey(child);
        if (!ok) continue;
        wchar_t exe[SB_WPATH] = {0};
        if (!sb_resolve_app_paths_exe(raw, exe, SB_WPATH)) continue;
        const wchar_t *base = sb_base_w(exe);
        if (sb_app_paths_skip_exe(base) || sb_link_is_junk(exe, exe, L"")) continue;
        if (sb_wlist_has_i(&seen->targets, exe) || sb_wlist_has_i(&seen->bids, exe)) continue;

        // Keep Windows GUI executables only (HIWORD != 0); skip console CLI tools in App Paths.
        DWORD_PTR exetype = SHGetFileInfoW(exe, 0, NULL, 0, SHGFI_EXETYPE);
        if (exetype == 0u || HIWORD(exetype) == 0u) continue;

        SbVerInfo vi;
        sb_version_strings(exe, &vi);
        wchar_t title[SB_WNAME] = {0};
        if (vi.description[0] && sb_is_crisp_alt(vi.description, L"") && !sb_name_is_junk(vi.description)) {
            sb_copy_w(title, SB_WNAME, vi.description);
            sb_trim_w(title);
        } else {
            sb_stem_w(exe, title, SB_WNAME);
        }
        if (!title[0] || sb_name_is_junk(title) || sb_wlist_has_i(&seen->titles, title)) continue;

        wchar_t alts[SB_WNAME] = {0};
        wchar_t sub_stem[SB_WNAME] = {0};
        wchar_t exe_stem[SB_WNAME] = {0};
        sb_stem_w(sub, sub_stem, SB_WNAME);
        sb_stem_w(exe, exe_stem, SB_WNAME);
        sb_append_pipe_unique(alts, SB_WNAME, sub_stem, title);
        sb_append_pipe_unique(alts, SB_WNAME, exe_stem, title);

        wchar_t parent[SB_WPATH];
        sb_dir_w(exe, parent, SB_WPATH);
        wchar_t canon_lc[SB_WPATH];
        sb_copy_lower_w(canon_lc, SB_WPATH, exe);
        int running = (run && sb_runset_has_path(run, exe)) ? 1 : 0;
        sb_wlist_add_unique_i(&seen->bids, canon_lc);
        sb_wlist_add_unique_i(&seen->targets, exe);
        sb_wlist_add_unique_i(&seen->titles, title);
        sb_cat_row(b, exe, canon_lc, parent, canon_lc, title, alts, exe_stem,
                   1, 1, running, sb_file_mtime(exe));
        (*found)++;
    }
    RegCloseKey(hk);
}

static bool sb_known_folder_w(const KNOWNFOLDERID *id, wchar_t *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = 0;
    PWSTR p = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, NULL, &p)) && p) {
        sb_copy_w(out, cap, p);
        CoTaskMemFree(p);
        sb_normalize_slashes(out);
        return out[0] != 0;
    }
    return false;
}

#define SB_CAT_CACHE_MAGIC SB_WIN_CAT_CACHE_MAGIC
#define SB_CAT_CACHE_MAX   (16u * 1024u * 1024u)

static uint64_t sb_fp_reg_key(uint64_t h, HKEY root, const wchar_t *subkey) {
    HKEY hk = NULL;
    DWORD subkeys = 0u;
    FILETIME ft = {0};
    if (RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE, &hk) == ERROR_SUCCESS && hk) {
        (void)RegQueryInfoKeyW(hk, NULL, NULL, NULL, &subkeys, NULL, NULL, NULL, NULL, NULL, NULL, &ft);
        RegCloseKey(hk);
    }
    h = sb_fnv1a_bytes(h, &subkeys, sizeof(subkeys));
    return sb_fnv1a_bytes(h, &ft, sizeof(ft));
}

static uint64_t sb_scan_extra_fingerprint(uint64_t link_xor, size_t total_links) {
    uint64_t h = 14695981039346656037ull;
    h = sb_fnv1a_bytes(h, &link_xor, sizeof(link_xor));
    uint64_t cnt = (uint64_t)total_links;
    h = sb_fnv1a_bytes(h, &cnt, sizeof(cnt));
    LANGID lang = GetUserDefaultUILanguage();
    h = sb_fnv1a_bytes(h, &lang, sizeof(lang));
    h = sb_fp_reg_key(h, HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths");
    h = sb_fp_reg_key(h, HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths");
    h = sb_fp_reg_key(h, HKEY_CURRENT_USER,
                      L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\Repository\\Packages");
    wchar_t lad[SB_WPATH] = {0}, pkgs[SB_WPATH] = {0};
    DWORD ln = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, SB_WPATH);
    if (ln > 0u && ln < SB_WPATH) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (sb_join_w(pkgs, SB_WPATH, lad, L"Packages") &&
            GetFileAttributesExW(pkgs, GetFileExInfoStandard, &fad)) {
            h = sb_fnv1a_bytes(h, &fad.ftLastWriteTime, sizeof(fad.ftLastWriteTime));
        }
        if (sb_join_w(pkgs, SB_WPATH, lad, L"Microsoft\\WindowsApps") &&
            GetFileAttributesExW(pkgs, GetFileExInfoStandard, &fad)) {
            h = sb_fnv1a_bytes(h, &fad.ftLastWriteTime, sizeof(fad.ftLastWriteTime));
        }
    }
    return h;
}

static bool sb_u8_slice_running(const SbRunSet *run, const uint8_t *canon, size_t clen,
                                const uint8_t *bid, size_t blen) {
    if (!run) return false;
    wchar_t w[SB_WPATH];
    if (clen > 0u && clen < SB_WPATH) {
        int wn = MultiByteToWideChar(CP_UTF8, 0, (const char *)canon, (int)clen, w, SB_WPATH - 1);
        if (wn > 0) {
            w[wn] = 0;
            if (sb_runset_has_path(run, w)) return true;
        }
    }
    if (blen > 0u && blen < SB_WPATH) {
        int wn = MultiByteToWideChar(CP_UTF8, 0, (const char *)bid, (int)blen, w, SB_WPATH - 1);
        if (wn > 0) {
            w[wn] = 0;
            if (sb_runset_has_aumid(run, w)) return true;
        }
    }
    return false;
}

typedef struct {
    uint8_t drive_state[26];
} SbCatProbeCtx;

static SbWinCatProbe sb_cat_probe_guard(const SbWinCatGuard *g, void *ctx) {
    SbCatProbeCtx *pc = (SbCatProbeCtx *)ctx;
    if (!g || !pc) return SB_WIN_CAT_PROBE_ERROR;
    if (sb_cat_drive_is_remote(pc->drive_state, g->drive_index)) {
        return SB_WIN_CAT_PROBE_SKIP;
    }
    wchar_t w[SB_WPATH];
    int wn = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        (const char *)g->path, (int)g->path_len,
        w, SB_WPATH - 1
    );
    if (wn <= 0) return SB_WIN_CAT_PROBE_ERROR;
    w[wn] = 0;
    return sb_path_exists_w(w) ? SB_WIN_CAT_PROBE_EXISTS : SB_WIN_CAT_PROBE_MISSING;
}

// Read a cached catalog TSV when its version, fingerprint, and recorded local shortcut target
// existence guards match, refreshing column 9 (running) against the live process snapshot so
// running dots never go stale.
static bool sb_cat_cache_read(const wchar_t *cpath, uint64_t want_fp, const SbRunSet *run, SbU8 *out) {
    if (!cpath || !cpath[0]) return false;
    HANDLE hf = CreateFileW(cpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hf == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(hf, &fsz) || fsz.QuadPart <= 0 || (uint64_t)fsz.QuadPart > SB_CAT_CACHE_MAX) {
        CloseHandle(hf);
        return false;
    }
    size_t sz = (size_t)fsz.QuadPart;
    uint8_t *raw = (uint8_t *)malloc(sz);
    if (!raw) { CloseHandle(hf); return false; }
    DWORD got = 0u;
    BOOL ok = ReadFile(hf, raw, (DWORD)sz, &got, NULL);
    CloseHandle(hf);
    if (!ok || (size_t)got != sz) { free(raw); return false; }

    char hdr[48];
    int hlen = snprintf(hdr, sizeof(hdr), "%s%016llx\n", SB_CAT_CACHE_MAGIC, (unsigned long long)want_fp);
    if (hlen <= 0 || sz < (size_t)hlen || memcmp(raw, hdr, (size_t)hlen) != 0) {
        free(raw);
        return false;
    }
    const uint8_t *body = raw + (size_t)hlen;
    size_t body_len = sz - (size_t)hlen;
    SbCatProbeCtx probe_ctx;
    memset(&probe_ctx, 0, sizeof(probe_ctx));
    size_t rows_off = 0u;
    if (!sb_win_cat_validate_guards(body, body_len, sb_cat_probe_guard, &probe_ctx, &rows_off)) {
        free(raw);
        return false;
    }
    if (!sb_u8_reserve(out, body_len - rows_off)) { free(raw); return false; }

    const uint8_t *p = body + rows_off;
    const uint8_t *end = raw + sz;
    while (p < end) {
        const uint8_t *nl = (const uint8_t *)memchr(p, '\n', (size_t)(end - p));
        if (!nl) { out->len = 0u; free(raw); return false; }
        const uint8_t *tabs[11];
        int tc = 0;
        for (const uint8_t *q = p; q < nl; q++) {
            if (*q == (uint8_t)'\t') {
                if (tc >= 11) { tc = 12; break; }
                tabs[tc++] = q;
            }
        }
        if (tc != 10 && tc != 11) { out->len = 0u; free(raw); return false; }
        const uint8_t *canon = tabs[0] + 1;
        size_t clen = (size_t)(tabs[1] - canon);
        const uint8_t *bid = tabs[2] + 1;
        size_t blen = (size_t)(tabs[3] - bid);
        bool running = sb_u8_slice_running(run, canon, clen, bid, blen);
        // Copy cols 0..8 including tab before col 9, write fresh running flag, then tab + col 10 + '\n'.
        sb_u8_raw(out, p, (size_t)(tabs[8] - p) + 1u);
        sb_u8_ch(out, running ? '1' : '0');
        sb_u8_raw(out, tabs[9], (size_t)(nl - tabs[9]) + 1u);
        p = nl + 1;
    }
    free(raw);
    return true;
}

static void sb_cat_cache_write(const wchar_t *cpath, uint64_t fp, const SbU8 *guards, const SbU8 *body) {
    if (!cpath || !cpath[0] || !body || body->len == 0u) return;
    size_t glen = (guards && guards->p) ? guards->len : 0u;
    char hdr[48];
    int hlen = snprintf(hdr, sizeof(hdr), "%s%016llx\n", SB_CAT_CACHE_MAGIC, (unsigned long long)fp);
    if (hlen <= 0) return;
    if ((size_t)hlen > SB_CAT_CACHE_MAX ||
        glen > SB_CAT_CACHE_MAX - (size_t)hlen ||
        body->len > SB_CAT_CACHE_MAX - (size_t)hlen - glen) {
        return;
    }
    wchar_t parent[SB_WPATH];
    sb_dir_w(cpath, parent, SB_WPATH);
    if (parent[0] && !sb_path_isdir_w(parent)) {
        (void)SHCreateDirectoryExW(NULL, parent, NULL);
    }
    wchar_t tmp[SB_WPATH];
    int tn = swprintf(tmp, SB_WPATH, L"%ls.tmp.%lu", cpath, (unsigned long)GetCurrentProcessId());
    if (tn <= 0 || tn >= SB_WPATH) return;
    HANDLE hf = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return;
    DWORD w1 = 0u, wg = 0u, w2 = 0u;
    BOOL ok = WriteFile(hf, hdr, (DWORD)hlen, &w1, NULL) && w1 == (DWORD)hlen &&
              (glen == 0u || (WriteFile(hf, guards->p, (DWORD)glen, &wg, NULL) && wg == (DWORD)glen)) &&
              WriteFile(hf, body->p, (DWORD)body->len, &w2, NULL) && w2 == (DWORD)body->len;
    CloseHandle(hf);
    if (ok) {
        if (!MoveFileExW(tmp, cpath, MOVEFILE_REPLACE_EXISTING)) (void)DeleteFileW(tmp);
    } else {
        (void)DeleteFileW(tmp);
    }
}

uint64_t switchblade_mac_scan_apps(const uint8_t *cache_path, uint64_t cache_len, uint8_t *buf, uint64_t cap) {
    sb_export_known_folders_once();
    if (!buf || cap == 0u) return 0u;

    static const struct {
        const KNOWNFOLDERID *id;
        int max_depth;
        bool is_desktop;
        int prio;
    } roots[6] = {
        { &FOLDERID_CommonPrograms,  5, false, 2 },
        { &FOLDERID_Programs,        5, false, 3 },
        { &FOLDERID_CommonStartMenu, 0, false, 2 },
        { &FOLDERID_StartMenu,       0, false, 3 },
        // Desktop (top-level only): allowlisted game .url shortcuts (prio 2) and strictly filtered
        // local .exe .lnk shortcuts (emitted at prio 1 after Start Menu, AppsFolder, and system tools).
        { &FOLDERID_Desktop,         0, true,  2 },
        { &FOLDERID_PublicDesktop,   0, true,  2 },
    };

    wchar_t *cpath = (cache_path && cache_len > 0u && cache_len < 4096u)
        ? sb_wide_alloc(cache_path, cache_len)
        : NULL;
    if (cpath) sb_normalize_slashes(cpath);

    SbWList lists[6];
    memset(lists, 0, sizeof(lists));
    uint64_t link_xor = 0u;
    size_t total_links = 0u;
    wchar_t dir[SB_WPATH];
    for (size_t r = 0; r < 6u; r++) {
        if (sb_known_folder_w(roots[r].id, dir, SB_WPATH)) {
            sb_collect_links(dir, 0, roots[r].max_depth, roots[r].is_desktop, &lists[r], cpath ? &link_xor : NULL);
            total_links += lists[r].n;
        }
    }

    SbRunSet run;
    sb_running_set(&run);

    SbU8 b;
    memset(&b, 0, sizeof(b));
    uint64_t fp = cpath ? sb_scan_extra_fingerprint(link_xor, total_links) : 0u;
    if (cpath && sb_cat_cache_read(cpath, fp, &run, &b)) {
        uint64_t n = sb_u8_flush(&b, buf, cap);
        free(b.p);
        for (size_t r = 0; r < 6u; r++) sb_wlist_free(&lists[r]);
        sb_runset_free(&run);
        free(cpath);
        return n;
    }

    SbCom com;
    sb_com_enter(&com);
    SbScanSeen seen;
    memset(&seen, 0, sizeof(seen));
    seen.record_guards = (cpath != NULL);
    SbIniCache ic;
    memset(&ic, 0, sizeof(ic));
    size_t found = 0;

    wchar_t windir[MAX_PATH] = {0};
    UINT wn = GetWindowsDirectoryW(windir, MAX_PATH);
    if (wn == 0u || wn >= MAX_PATH) sb_copy_w(windir, MAX_PATH, L"C:\\Windows");

    // Start Menu, packaged apps, and curated system tools run before Desktop and Public Desktop so
    // existing entries always win on duplicates; user Desktop runs before Public Desktop.
    for (size_t r = 0; r < 4u; r++) {
        sb_scan_links_list(&b, &lists[r], roots[r].prio, roots[r].is_desktop, windir,
                           &run, &seen, &ic, &found);
        sb_wlist_free(&lists[r]);
    }

    sb_scan_apps_folder(&b, &run, &seen, &found);
    sb_scan_system_tools(&b, &run, &seen, &found);

    for (size_t r = 4u; r < 6u; r++) {
        sb_scan_links_list(&b, &lists[r], roots[r].prio, roots[r].is_desktop, windir,
                           &run, &seen, &ic, &found);
        sb_wlist_free(&lists[r]);
    }

    sb_scan_app_paths_hive(&b, HKEY_CURRENT_USER, &run, &seen, &found);
    sb_scan_app_paths_hive(&b, HKEY_LOCAL_MACHINE, &run, &seen, &found);

    if (cpath && found > 0u && !seen.guards_overflow) {
        sb_cat_cache_write(cpath, fp, &seen.guards, &b);
    }

    uint64_t n = sb_u8_flush(&b, buf, cap);
    free(b.p);
    sb_scan_seen_free(&seen);
    sb_runset_free(&run);
    sb_com_leave(&com);
    free(cpath);
    return n;
}

// ============================================================================
// Running apps (exe path \t AUMID per window-owning process)
// ============================================================================

uint64_t switchblade_mac_running_apps(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    SbRunSet run;
    sb_running_set(&run);
    SbU8 b;
    memset(&b, 0, sizeof(b));
    for (size_t i = 0; i < run.n; i++) {
        sb_u8_wide(&b, run.v[i].path);
        sb_u8_ch(&b, '\t');
        if (run.v[i].aumid[0]) sb_u8_wide(&b, run.v[i].aumid);
        else sb_u8_wide(&b, run.v[i].path);
        sb_u8_ch(&b, '\n');
    }
    uint64_t n = sb_u8_flush(&b, buf, cap);
    free(b.p);
    sb_runset_free(&run);
    return n;
}

// ============================================================================
// Process list / kill
// ============================================================================

typedef struct {
    DWORD pid;
    uint16_t port;
} SbPort;

typedef struct {
    DWORD pid;
    uint64_t cpu100;
    uint64_t wall100;
} SbCpuPrev;

#define SB_CPU_TABLE_CAP 2048
static SbCpuPrev g_cpu_prev[SB_CPU_TABLE_CAP];
static size_t g_cpu_prev_n = 0;
static SRWLOCK g_cpu_lock = SRWLOCK_INIT;

static uint32_t sb_cpu_delta(DWORD pid, uint64_t cur100, uint64_t wall100) {
    uint32_t out = 0;
    AcquireSRWLockExclusive(&g_cpu_lock);
    for (size_t i = 0; i < g_cpu_prev_n; i++) {
        if (g_cpu_prev[i].pid == pid) {
            if (wall100 > g_cpu_prev[i].wall100 && cur100 >= g_cpu_prev[i].cpu100) {
                uint64_t dw = wall100 - g_cpu_prev[i].wall100;
                uint64_t dc = cur100 - g_cpu_prev[i].cpu100;
                if (dw >= 500000u) { // 50 ms in 100 ns units
                    uint64_t x10 = (dc * 1000u) / dw;
                    out = x10 > 9999u ? 9999u : (uint32_t)x10;
                }
            }
            g_cpu_prev[i].cpu100 = cur100;
            g_cpu_prev[i].wall100 = wall100;
            ReleaseSRWLockExclusive(&g_cpu_lock);
            return out;
        }
    }
    if (g_cpu_prev_n >= SB_CPU_TABLE_CAP) {
        memmove(g_cpu_prev, g_cpu_prev + 1, (SB_CPU_TABLE_CAP - 1u) * sizeof(SbCpuPrev));
        g_cpu_prev_n = SB_CPU_TABLE_CAP - 1u;
    }
    g_cpu_prev[g_cpu_prev_n].pid = pid;
    g_cpu_prev[g_cpu_prev_n].cpu100 = cur100;
    g_cpu_prev[g_cpu_prev_n].wall100 = wall100;
    g_cpu_prev_n++;
    ReleaseSRWLockExclusive(&g_cpu_lock);
    return out;
}

static void sb_ports_add(SbPort *ports, size_t *n, size_t cap, DWORD pid, uint16_t port) {
    if (!ports || pid == 0u || port == 0u || *n >= cap) return;
    for (size_t i = 0; i < *n; i++) if (ports[i].pid == pid && ports[i].port == port) return;
    ports[*n].pid = pid;
    ports[*n].port = port;
    (*n)++;
}

static size_t sb_listening_ports(SbPort *ports, size_t cap) {
    size_t n = 0;
    DWORD size = 0;
    if (GetExtendedTcpTable(NULL, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) == ERROR_INSUFFICIENT_BUFFER && size > 0u) {
        MIB_TCPTABLE_OWNER_PID *t = (MIB_TCPTABLE_OWNER_PID *)malloc(size);
        if (t) {
            if (GetExtendedTcpTable(t, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR) {
                for (DWORD i = 0; i < t->dwNumEntries; i++) {
                    uint16_t port = (uint16_t)ntohs((u_short)t->table[i].dwLocalPort);
                    sb_ports_add(ports, &n, cap, t->table[i].dwOwningPid, port);
                }
            }
            free(t);
        }
    }
    size = 0;
    if (GetExtendedTcpTable(NULL, &size, FALSE, AF_INET6, TCP_TABLE_OWNER_PID_LISTENER, 0) == ERROR_INSUFFICIENT_BUFFER && size > 0u) {
        MIB_TCP6TABLE_OWNER_PID *t6 = (MIB_TCP6TABLE_OWNER_PID *)malloc(size);
        if (t6) {
            if (GetExtendedTcpTable(t6, &size, FALSE, AF_INET6, TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR) {
                for (DWORD i = 0; i < t6->dwNumEntries; i++) {
                    uint16_t port = (uint16_t)ntohs((u_short)t6->table[i].dwLocalPort);
                    sb_ports_add(ports, &n, cap, t6->table[i].dwOwningPid, port);
                }
            }
            free(t6);
        }
    }
    return n;
}

static void sb_write_ports_for(SbU8 *b, const SbPort *ports, size_t n, DWORD pid) {
    uint16_t found[32];
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        if (ports[i].pid != pid || ports[i].port == 0u) continue;
        uint16_t port = ports[i].port;
        size_t pos = 0;
        while (pos < count && found[pos] < port) pos++;
        if (pos < count && found[pos] == port) continue;
        if (pos >= 32u) continue;
        if (count < 32u) count++;
        for (size_t j = count - 1u; j > pos; j--) found[j] = found[j - 1u];
        found[pos] = port;
    }
    if (count == 0u) { sb_u8_u64(b, 0u); return; }
    for (size_t i = 0; i < count; i++) {
        if (i > 0u) sb_u8_ch(b, ',');
        sb_u8_u64(b, (uint64_t)found[i]);
    }
}

uint64_t switchblade_mac_list_processes(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    SbProc *procs = NULL;
    size_t n = sb_proc_snapshot(&procs, false);
    if (n == 0u) { free(procs); return 0u; }

    SbPort *ports = (SbPort *)malloc(2048u * sizeof(SbPort));
    size_t nports = ports ? sb_listening_ports(ports, 2048u) : 0u;

    DWORD self = GetCurrentProcessId();
    uint64_t wall100 = GetTickCount64() * 10000ull;
    SbU8 b;
    memset(&b, 0, sizeof(b));
    for (size_t i = 0; i < n; i++) {
        SbProc *p = &procs[i];
        if (p->pid <= 4u || p->pid == self) continue;
        const wchar_t *name = sb_base_w(p->exe);
        if (!name || !name[0]) name = p->name;
        if (!name || !name[0]) continue;

        uint64_t cpu100 = 0;
        uint64_t mem_mb = 0;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p->pid);
        if (!h) continue; // system/protected process: mac filters other-uid processes the same way
        FILETIME ct, et, kt, ut;
        if (GetProcessTimes(h, &ct, &et, &kt, &ut)) {
            ULARGE_INTEGER k, u;
            k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
            u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
            cpu100 = k.QuadPart + u.QuadPart;
        }
        // GetProcessMemoryInfo only needs PROCESS_QUERY_LIMITED_INFORMATION on Windows 10/11, so
        // reusing `h` reports memory for elevated (administrator) processes too (#1867).
        PROCESS_MEMORY_COUNTERS pmc;
        memset(&pmc, 0, sizeof(pmc));
        pmc.cb = (DWORD)sizeof(pmc);
        if (GetProcessMemoryInfo(h, &pmc, (DWORD)sizeof(pmc))) {
            mem_mb = (uint64_t)pmc.WorkingSetSize / (1024ull * 1024ull);
        }
        CloseHandle(h);
        uint32_t cpu_x10 = sb_cpu_delta(p->pid, cpu100, wall100);
        sb_u8_u64(&b, (uint64_t)p->pid); sb_u8_ch(&b, '\t');
        sb_u8_u64(&b, (uint64_t)cpu_x10); sb_u8_ch(&b, '\t');
        sb_u8_u64(&b, mem_mb); sb_u8_ch(&b, '\t');
        sb_write_ports_for(&b, ports, nports, p->pid); sb_u8_ch(&b, '\t');
        sb_u8_wide(&b, name); sb_u8_ch(&b, '\t');
        sb_u8_wide(&b, p->exe);
        sb_u8_ch(&b, '\n');
    }
    uint64_t out = sb_u8_flush(&b, buf, cap);
    free(b.p);
    free(ports);
    free(procs);
    return out;
}

// Hard C-level shell/system process denylist: never TerminateProcess these (and for explorer.exe,
// only close/hide/unhide visible CabinetWClass folder windows).
static bool sb_is_protected_process_name(const wchar_t *exe_or_name) {
    if (!exe_or_name || !exe_or_name[0]) return false;
    const wchar_t *base = sb_base_w(exe_or_name);
    static const wchar_t *denied[] = {
        L"explorer.exe", L"dwm.exe", L"csrss.exe", L"winlogon.exe", L"wininit.exe",
        L"services.exe", L"lsass.exe", L"smss.exe", L"sihost.exe", L"ctfmon.exe",
        L"taskhostw.exe", L"ApplicationFrameHost.exe", L"StartMenuExperienceHost.exe",
        L"ShellExperienceHost.exe", L"SearchHost.exe", L"TextInputHost.exe",
        L"LockApp.exe", L"RuntimeBroker.exe", L"fontdrvhost.exe", L"conhost.exe",
    };
    for (size_t i = 0; i < sizeof(denied) / sizeof(denied[0]); i++) {
        if (_wcsicmp(base, denied[i]) == 0) return true;
        // Also match a bare stem without .exe (e.g. target_name = "csrss").
        size_t dl = wcslen(denied[i]);
        if (dl > 4u && wcslen(base) == dl - 4u && _wcsnicmp(base, denied[i], dl - 4u) == 0) return true;
    }
    return false;
}

static bool sb_is_explorer_name(const wchar_t *exe_or_name) {
    if (!exe_or_name || !exe_or_name[0]) return false;
    const wchar_t *base = sb_base_w(exe_or_name);
    return _wcsicmp(base, L"explorer.exe") == 0 || _wcsicmp(base, L"explorer") == 0;
}

static bool sb_terminate_pid(DWORD pid) {
    if (pid <= 4u || pid == GetCurrentProcessId()) return false;
    HANDLE q = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!q) return false;
    wchar_t img[SB_WPATH] = {0};
    DWORD sz = (DWORD)SB_WPATH;
    bool got = QueryFullProcessImageNameW(q, 0, img, &sz) != FALSE;
    CloseHandle(q);
    if (!got || sb_is_protected_process_name(img)) return false;
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (!h) return false;
    BOOL ok = TerminateProcess(h, 1u);
    CloseHandle(h);
    return ok != 0;
}

typedef struct {
    DWORD pid;
    bool cabinet_only;
    int acted;
    int matched;
} SbWinAct;

static BOOL CALLBACK sb_close_win_cb(HWND hwnd, LPARAM lp) {
    SbWinAct *a = (SbWinAct *)lp;
    if (!sb_window_owned_by(hwnd, a->pid) || !sb_is_app_window(hwnd)) return TRUE;
    if (a->cabinet_only && !sb_is_cabinet_window(hwnd)) return TRUE;
    if (!IsWindowVisible(hwnd) && !sb_hidden_has(hwnd)) return TRUE;
    a->matched++;
    // Keep the window in the hidden set after posting WM_CLOSE: the app may show a
    // save prompt and the user may click Cancel (#1335). Removing it early strands
    // the window off-screen and lets a second Quit fall through to TerminateProcess.
    // Closed windows are pruned via IsWindow() in sb_hidden_prune/add/remove.
    if (PostMessageW(hwnd, WM_CLOSE, 0, 0)) {
        a->acted++;
    }
    return TRUE;
}

static BOOL CALLBACK sb_hide_win_cb(HWND hwnd, LPARAM lp) {
    SbWinAct *a = (SbWinAct *)lp;
    if (!sb_window_owned_by(hwnd, a->pid) || !sb_is_app_window(hwnd)) return TRUE;
    if (a->cabinet_only && !sb_is_cabinet_window(hwnd)) return TRUE;
    if (IsWindowVisible(hwnd)) {
        sb_hidden_add(hwnd);
        if (ShowWindowAsync(hwnd, SW_HIDE)) {
            a->acted++;
        } else {
            (void)sb_hidden_remove(hwnd);
        }
    }
    return TRUE;
}

static BOOL CALLBACK sb_show_win_cb(HWND hwnd, LPARAM lp) {
    SbWinAct *a = (SbWinAct *)lp;
    if (!sb_window_owned_by(hwnd, a->pid)) return TRUE;
    if (a->cabinet_only && !sb_is_cabinet_window(hwnd)) return TRUE;
    if (!sb_hidden_remove(hwnd)) return TRUE;
    if (!IsWindowVisible(hwnd)) {
        ShowWindowAsync(hwnd, SB_UNHIDE_SHOW_CMD);
        a->acted++;
    }
    return TRUE;
}

static int sb_close_app_ex_matched(DWORD pid, bool cabinet_only, int *out_matched) {
    sb_hidden_prune();
    SbWinAct a = { pid, cabinet_only, 0, 0 };
    EnumWindows(sb_close_win_cb, (LPARAM)&a);
    if (out_matched) *out_matched = a.matched;
    return a.acted;
}

static int sb_close_app_ex(DWORD pid, bool cabinet_only) {
    return sb_close_app_ex_matched(pid, cabinet_only, NULL);
}

static int sb_hide_app_ex(DWORD pid, bool cabinet_only) {
    SbWinAct a = { pid, cabinet_only, 0, 0 };
    EnumWindows(sb_hide_win_cb, (LPARAM)&a);
    return a.acted;
}

static int sb_show_app_ex(DWORD pid, bool cabinet_only) {
    sb_hidden_prune();
    SbWinAct a = { pid, cabinet_only, 0, 0 };
    EnumWindows(sb_show_win_cb, (LPARAM)&a);
    return a.acted;
}

uint64_t switchblade_mac_kill_process(uint64_t host, uint64_t pid, uint64_t force) {
    (void)host;
    if (pid <= 4u || pid > 0xffffffffull) return 0u;
    DWORD target = (DWORD)pid;
    if (target == GetCurrentProcessId()) return 0u;
    // Only signal a process this user may open; never a recycled PID owned by someone else.
    HANDLE probe = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target);
    if (!probe) return 0u;
    wchar_t img[SB_WPATH] = {0};
    DWORD sz = (DWORD)SB_WPATH;
    bool got = QueryFullProcessImageNameW(probe, 0, img, &sz) != FALSE;
    CloseHandle(probe);
    if (!got) return 0u;
    if (sb_is_protected_process_name(img)) {
        return (force == 0u && sb_is_explorer_name(img) && sb_close_app_ex(target, true) > 0) ? 1u : 0u;
    }
    if (force != 0u) return sb_terminate_pid(target) ? 1u : 0u;
    int matched = 0;
    int closed = sb_close_app_ex_matched(target, false, &matched);
    if (closed > 0) return 1u;
    // Never force-kill a process with a live app window whose WM_CLOSE could not be posted.
    if (matched > 0) return 0u;
    return sb_terminate_pid(target) ? 1u : 0u;
}

// ============================================================================
// Launching: URLs, app links, Store AUMIDs, files with apps
// ============================================================================

static bool sb_shell_exec_ex(
    const wchar_t *file, const wchar_t *params, const wchar_t *verb,
    const wchar_t *dir, bool runas, bool sync
) {
    wchar_t exe_dir[SB_WPATH] = {0};
    const wchar_t *use_dir = dir;
    if ((!use_dir || !use_dir[0]) && file && sb_is_drive_abs_w(file) && sb_ends_i(file, L".exe")) {
        sb_parent_dir_for_exec_w(file, exe_dir, SB_WPATH);
        if (exe_dir[0]) use_dir = exe_dir;
    }
    SHELLEXECUTEINFOW ei;
    memset(&ei, 0, sizeof(ei));
    ei.cbSize = sizeof(ei);
    // UI-thread calls use SEE_MASK_ASYNCOK so a slow shell handler cannot stall the launcher;
    // short-lived worker threads pass sync=true (SEE_MASK_NOASYNC) before exiting.
    ei.fMask = (sync ? SEE_MASK_NOASYNC : SEE_MASK_ASYNCOK) | SEE_MASK_NOCLOSEPROCESS;
    if (!runas) ei.fMask |= SEE_MASK_FLAG_NO_UI;
    ei.lpVerb = runas ? L"runas" : (verb ? verb : L"open");
    ei.lpFile = file;
    ei.lpParameters = params;
    ei.lpDirectory = use_dir;
    ei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&ei)) return false;
    if (ei.hProcess) {
        DWORD pid = GetProcessId(ei.hProcess);
        if (pid != 0u) (void)AllowSetForegroundWindow(pid);
        CloseHandle(ei.hProcess);
    }
    return true;
}

static bool sb_shell_exec_in(const wchar_t *file, const wchar_t *params, const wchar_t *verb, const wchar_t *dir) {
    return sb_shell_exec_ex(file, params, verb, dir, false, false);
}

static bool sb_shell_exec(const wchar_t *file, const wchar_t *params, const wchar_t *verb, bool runas) {
    return sb_shell_exec_ex(file, params, verb, NULL, runas, false);
}

/// One quoted Windows command-line argument in `out`; false when it cannot be represented
/// (an embedded quote or no room). Trailing backslashes are doubled so the closing quote is
/// not escaped, which matters for a terminal opened at a drive root such as `C:\`.
static bool sb_quote_arg_w(wchar_t *out, size_t cap, const wchar_t *arg) {
    if (!out || !arg || wcschr(arg, L'"')) return false;
    size_t n = wcslen(arg);
    size_t trailing = 0;
    while (trailing < n && arg[n - 1u - trailing] == L'\\') trailing++;
    if (n + trailing + 3u > cap) return false;
    out[0] = L'"';
    memcpy(out + 1, arg, n * sizeof(wchar_t));
    for (size_t i = 0; i < trailing; i++) out[1u + n + i] = L'\\';
    out[1u + n + trailing] = L'"';
    out[2u + n + trailing] = 0;
    return true;
}

static bool sb_looks_like_aumid(const wchar_t *s) {
    if (!s || !s[0]) return false;
    if (_wcsnicmp(s, L"shell:AppsFolder\\", 17) == 0) s += 17;
    if (!s[0] || wcschr(s, L'\\') || wcschr(s, L'/') || wcschr(s, L':') || wcschr(s, L'"')) return false;
    // Packaged AUMIDs are <PackageFamilyName>!<AppId>, e.g. Microsoft.WindowsCalculator_8wekyb3d8bbwe!App.
    // AppsFolder also carries shell verbs whose AppUserModel.ID is junk; require exactly one
    // `!` and a package-family separator so a plain file name never launches as an app.
    bool has_bang = false, has_package_sep = false;
    for (const wchar_t *q = s; *q; q++) {
        wchar_t c = *q;
        if (c == L'!') {
            if (has_bang || !has_package_sep || !q[1]) return false;
            has_bang = true;
            continue;
        }
        if (c == L'_' && q != s && q[1] != L'!') has_package_sep = true;
        if (!(iswalnum(c) || c == L'.' || c == L'_' || c == L'-')) return false;
    }
    return has_bang && has_package_sep;
}

static bool sb_activate_aumid(const wchar_t *aumid, bool sync) {
    if (!aumid || !sb_looks_like_aumid(aumid)) return false;
    SbCom com;
    sb_com_enter(&com);
    bool ok = false;
    IApplicationActivationManager *aam = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_ApplicationActivationManager, NULL, CLSCTX_LOCAL_SERVER,
                                   &IID_IApplicationActivationManager, (void **)&aam)) && aam) {
        // Delegate foreground activation rights across the out-of-proc AAM COM broker before
        // activating, then also grant the returned target PID directly.
        (void)CoAllowSetForegroundWindow((IUnknown *)aam, NULL);
        DWORD pid = 0u;
        ok = SUCCEEDED(IApplicationActivationManager_ActivateApplication(aam, aumid, NULL, AO_NONE, &pid));
        if (ok && pid != 0u) (void)AllowSetForegroundWindow(pid);
        IApplicationActivationManager_Release(aam);
    }
    sb_com_leave(&com);
    if (ok) return true;

    wchar_t target[SB_WPATH];
    sb_copy_w(target, SB_WPATH, L"shell:AppsFolder\\");
    size_t cur = wcslen(target);
    sb_copy_w(target + cur, SB_WPATH - cur, aumid);
    return sb_shell_exec_ex(target, NULL, L"open", NULL, false, sync);
}

static bool sb_is_runas_target_allowed(const wchar_t *path) {
    if (!path || !sb_is_drive_abs_w(path)) return false;
    if (wcschr(path + 2, L':') != NULL) return false;
    if (!sb_ends_i(path, L".exe") && !sb_ends_i(path, L".lnk") &&
        !sb_ends_i(path, L".msc") && !sb_ends_i(path, L".cpl")) return false;
    return sb_path_exists_w(path) && !sb_path_isdir_w(path);
}

static bool sb_launch_spec_ex(const wchar_t *spec, bool sync) {
    if (!spec || !spec[0]) return false;
    if (_wcsnicmp(spec, L"shell:AppsFolder\\", 17) == 0) {
        // Only a well-formed packaged AUMID may activate as an AppsFolder spec.
        if (!sb_looks_like_aumid(spec)) return false;
        return sb_activate_aumid(spec + 17, sync);
    }
    if (sb_looks_like_aumid(spec)) {
        return sb_activate_aumid(spec, sync);
    }
    wchar_t norm[SB_WPATH];
    sb_copy_w(norm, SB_WPATH, spec);
    sb_normalize_slashes(norm);
    return sb_shell_exec_ex(norm, NULL, L"open", NULL, false, sync);
}

static bool sb_launch_spec(const wchar_t *spec) {
    return sb_launch_spec_ex(spec, false);
}

#ifdef SB_APPS_OWNS_LAUNCHERS
#ifdef APPS_WIN_TEST_HOOKS
static void sb_suppress_focus_restore(void) {}
static void sb_clear_focus_restore_suppression(void) {}
#else
// Defined by panel_win.c; plain strong externs so COFF/lld-link never resolves a weak-extern NULL.
extern void switchblade_win_suppress_focus_restore(void);
extern void switchblade_win_clear_focus_restore_suppression(void);

static void sb_suppress_focus_restore(void) {
    switchblade_win_suppress_focus_restore();
}

static void sb_clear_focus_restore_suppression(void) {
    switchblade_win_clear_focus_restore_suppression();
}
#endif

// Trusted catalog/action entry point (untrusted URLs go through switchblade_mac_open_url, which
// rejects switchblade-runas: via sb_scheme_denied). In src/host/host_desktop.blood,
// app_url_path_allowed also blocks switchblade-runas: unless a caller explicitly opts in for a
// local catalog "Run as administrator" action. Even here, only existing local drive-absolute
// .exe/.lnk/.msc/.cpl files or strict shell:AppsFolder\<PFN>!<AppId> targets backed by a verified
// APPEXECLINK v3 alias under %LOCALAPPDATA%\Microsoft\WindowsApps\<PFN>\ may elevate.
uint64_t switchblade_mac_open_app_url(const uint8_t *path, uint64_t path_len) {
    if (!sb_valid_utf8_arg(path, path_len, 4096u)) return 0u;
    wchar_t *w = sb_wide_alloc(path, path_len);
    if (!w) return 0u;
    uint64_t ok = 0u;
    if (_wcsnicmp(w, L"switchblade-runas:", 18) == 0) {
        wchar_t *target = w + 18;
        sb_normalize_slashes(target);
        if (sb_is_runas_target_allowed(target)) {
            sb_suppress_focus_restore();
            ok = sb_shell_exec_ex(target, NULL, NULL, NULL, true, false) ? 1u : 0u;
            if (!ok) sb_clear_focus_restore_suppression();
        } else {
            wchar_t alias[SB_WPATH] = {0};
            if (sb_resolve_appsfolder_runas_alias(target, alias, SB_WPATH)) {
                wchar_t sysdir[MAX_PATH] = {0};
                UINT sn = GetSystemDirectoryW(sysdir, MAX_PATH);
                const wchar_t *dir = (sn > 0u && sn < MAX_PATH) ? sysdir : NULL;
                sb_suppress_focus_restore();
                ok = sb_shell_exec_ex(alias, NULL, NULL, dir, true, false) ? 1u : 0u;
                if (!ok) sb_clear_focus_restore_suppression();
            }
        }
    } else {
        sb_normalize_slashes(w);
        sb_suppress_focus_restore();
        ok = sb_launch_spec(w) ? 1u : 0u;
        if (!ok) sb_clear_focus_restore_suppression();
    }
    free(w);
    return ok;
}

static bool sb_join_known_exe_w(const wchar_t *base, UINT blen, const wchar_t *rel, wchar_t *out, size_t cap) {
    if (!base || blen == 0u || !rel || !rel[0] || !out || cap == 0u) return false;
    while (blen > 0u && (base[blen - 1u] == L'\\' || base[blen - 1u] == L'/')) blen--;
    size_t rlen = wcslen(rel);
    if ((size_t)blen + 1u + rlen + 1u > cap) return false;
    memcpy(out, base, (size_t)blen * sizeof(wchar_t));
    out[blen] = L'\\';
    memcpy(out + blen + 1u, rel, (rlen + 1u) * sizeof(wchar_t));
    return sb_path_exists_w(out) && !sb_path_isdir_w(out);
}

static bool sb_sys_exe_w(const wchar_t *rel, wchar_t *out, size_t cap) {
    wchar_t sys[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) return false;
    return sb_join_known_exe_w(sys, n, rel, out, cap);
}

static bool sb_win_exe_w(const wchar_t *rel, wchar_t *out, size_t cap) {
    wchar_t win[MAX_PATH];
    UINT n = GetWindowsDirectoryW(win, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) return false;
    return sb_join_known_exe_w(win, n, rel, out, cap);
}

static bool sb_find_wt_w(wchar_t *out, size_t cap) {
    wchar_t lad[SB_WPATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, SB_WPATH);
    if (n == 0u || n >= SB_WPATH || !sb_is_drive_abs_w(lad)) return false;
    return sb_join_known_exe_w(lad, (UINT)n, L"Microsoft\\WindowsApps\\wt.exe", out, cap);
}

static bool sb_scheme_denied(const wchar_t *url) {
    static const wchar_t *denied[] = {
        L"file", L"javascript", L"data", L"vbscript", L"about", L"blob", L"jar",
        L"ssh", L"sftp", L"ftp", L"telnet", L"smb", L"afp", L"nfs", L"vnc", L"rdp",
        L"shell", L"ms-msdt", L"search-ms", L"search", L"ms-appinstaller",
        L"ms-officecmd", L"ms-cxh", L"ms-its", L"its", L"mk", L"mhtml", L"res", L"jnlp",
        L"switchblade", L"switchblade-runas",
    };
    if (!url || !url[0]) return true;
    const wchar_t *colon = wcschr(url, L':');
    if (!colon) return true;
    size_t len = (size_t)(colon - url);
    // Require >= 2 chars so single-letter Windows drive paths (C:\...) never pass as URL schemes.
    if (len < 2u || len > 64u || colon[1] == L'\\') return true;
    // RFC 3986 scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ).
    if (!sb_ascii_alpha_w(url[0])) return true;
    for (size_t i = 1u; i < len; i++) {
        wchar_t c = url[i];
        if (!sb_ascii_alpha_w(c) && !sb_ascii_digit_w(c) && c != L'+' && c != L'-' && c != L'.') {
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(denied) / sizeof(denied[0]); i++) {
        if (wcslen(denied[i]) == len && _wcsnicmp(url, denied[i], len) == 0) return true;
    }
    return false;
}

static bool sb_http_url_w(const wchar_t *s) {
    return _wcsnicmp(s, L"https://", 8) == 0 || _wcsnicmp(s, L"http://", 7) == 0;
}

uint64_t switchblade_mac_open_url(const uint8_t *url, uint64_t url_len) {
    if (!sb_valid_utf8_arg(url, url_len, 4096u)) return 0u;
    wchar_t *w = sb_wide_alloc(url, url_len);
    if (!w) return 0u;
    uint64_t ok = 0u;
    if (!sb_scheme_denied(w)) {
        sb_suppress_focus_restore();
        ok = sb_shell_exec(w, NULL, L"open", false) ? 1u : 0u;
        if (!ok) sb_clear_focus_restore_suppression();
    }
    free(w);
    return ok;
}

// Explorer reveal and the editor/terminal launches are native Shell calls rather than a
// spawned helper: none of them waits on the app, and none builds a shell command string.
static uint64_t switchblade_win_reveal_file(const wchar_t *w) {
    if (!w || !w[0]) return 0u;
    if (_wcsnicmp(w, L"shell:", 6) == 0 || sb_has_uri_scheme_w(w)) return 0u;
    wchar_t norm[SB_WPATH];
    sb_copy_w(norm, SB_WPATH, w);
    sb_normalize_slashes(norm);
    if (!sb_path_exists_w(norm)) return 0u;

    SbCom com;
    sb_com_enter(&com);
    // Match Windows "Open file location": reveal a .lnk's real target when it exists locally.
    if (sb_ends_i(norm, L".lnk")) {
        SbLink link;
        if (sb_resolve_lnk(norm, &link) && link.target[0] && !sb_has_uri_scheme_w(link.target)) {
            wchar_t resolved[SB_WPATH] = {0};
            if (_wcsicmp(sb_base_w(link.target), L"update.exe") == 0) {
                wchar_t proc_exe[SB_WNAME] = {0};
                if (sb_squirrel_extract_exe(link.args, proc_exe, SB_WNAME)) {
                    (void)sb_squirrel_resolve_exe(link.target, proc_exe, resolved, SB_WPATH);
                }
            }
            const wchar_t *cand = resolved[0] ? resolved : link.target;
            if (sb_path_exists_w(cand)) sb_copy_w(norm, SB_WPATH, cand);
        }
    }
    bool ok = false;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(norm);
    if (pidl) {
        ok = SUCCEEDED(SHOpenFolderAndSelectItems(pidl, 0, NULL, 0));
        ILFree(pidl);
    }
    if (!ok) {
        size_t cap = wcslen(norm) + 16u;
        wchar_t *params = (wchar_t *)malloc(cap * sizeof(wchar_t));
        if (params) {
            sb_copy_w(params, cap, L"/select,");
            size_t cur = wcslen(params);
            wchar_t explorer[SB_WPATH];
            if (sb_win_exe_w(L"explorer.exe", explorer, SB_WPATH) &&
                sb_quote_arg_w(params + cur, cap - cur, norm)) {
                ok = sb_shell_exec_in(explorer, params, L"open", NULL);
            }
            free(params);
        }
    }
    sb_com_leave(&com);
    return ok ? 1u : 0u;
}

/// Open `path` with the shell's edit verb, so a script is edited instead of executed. A system
/// with no editor association for the type falls back to Notepad rather than the open verb.
static uint64_t switchblade_win_edit_file(const wchar_t *w) {
    if (!w || !w[0]) return 0u;
    wchar_t norm[SB_WPATH];
    sb_copy_w(norm, SB_WPATH, w);
    sb_normalize_slashes(norm);
    bool ok = false;
    if (sb_path_exists_w(norm) && !sb_path_isdir_w(norm)) {
        ok = sb_shell_exec_in(norm, NULL, L"edit", NULL);
        if (!ok) {
            size_t cap = wcslen(norm) + 4u;
            wchar_t *params = (wchar_t *)malloc(cap * sizeof(wchar_t));
            if (params) {
                wchar_t notepad[SB_WPATH];
                if (sb_sys_exe_w(L"notepad.exe", notepad, SB_WPATH) &&
                    sb_quote_arg_w(params, cap, norm)) {
                    ok = sb_shell_exec_in(notepad, params, L"open", NULL);
                }
                free(params);
            }
        }
    }
    return ok ? 1u : 0u;
}

/// The directory a terminal should start in: the path itself for a directory, its parent for a
/// file (keeping the backslash on a drive root).
static bool sb_terminal_dir_w(const wchar_t *path, wchar_t *out, size_t cap) {
    if (!sb_path_exists_w(path)) return false;
    if (sb_path_isdir_w(path)) {
        sb_copy_w(out, cap, path);
        return out[0] != 0;
    }
    sb_dir_w(path, out, cap);
    size_t n = wcslen(out);
    if (n > 0u && out[n - 1u] == L':') {
        // A parent that is only a drive root (`C:` or `\\\\?\\C:`) needs its separator back.
        if (n + 2u <= cap) { out[n] = L'\\'; out[n + 1u] = 0; }
    } else if (n == 0u && cap > 1u) {
        sb_copy_w(out, cap, L"\\");
    }
    return out[0] != 0;
}

static uint64_t switchblade_win_open_terminal(const wchar_t *w) {
    if (!w || !w[0]) return 0u;
    wchar_t norm[SB_WPATH];
    sb_copy_w(norm, SB_WPATH, w);
    sb_normalize_slashes(norm);
    wchar_t dir[SB_WPATH];
    bool ok = false;
    if (sb_terminal_dir_w(norm, dir, SB_WPATH)) {
        // Resolve every terminal strictly from a trusted absolute directory and pass dir only via
        // lpDirectory (with "-d ." for wt.exe so semicolons in dir cannot split wt subcommands).
        wchar_t exe[SB_WPATH];
        if (sb_find_wt_w(exe, SB_WPATH)) {
            ok = sb_shell_exec_in(exe, L"-d .", L"open", dir);
        }
        if (!ok && sb_sys_exe_w(L"WindowsPowerShell\\v1.0\\powershell.exe", exe, SB_WPATH)) {
            ok = sb_shell_exec_in(exe, NULL, L"open", dir);
        }
        if (!ok && sb_sys_exe_w(L"cmd.exe", exe, SB_WPATH)) {
            ok = sb_shell_exec_in(exe, NULL, L"open", dir);
        }
    }
    return ok ? 1u : 0u;
}

// Hand the URL to a catalog-resolved executable without waiting on the browser.
static uint64_t switchblade_win_open_url_with_app(const wchar_t *u, const wchar_t *a) {
    bool target_ok = !sb_scheme_denied(u);
    bool app_ok = sb_ends_i(a, L".exe") && sb_path_exists_w(a) && !sb_path_isdir_w(a);
    uint64_t ok = 0u;
    if (target_ok && app_ok) {
        size_t cap = wcslen(u) + 4u;
        wchar_t *params = (wchar_t *)malloc(cap * sizeof(wchar_t));
        if (params) {
            if (sb_quote_arg_w(params, cap, u)) {
                ok = sb_shell_exec_in(a, params, L"open", NULL) ? 1u : 0u;
            }
            free(params);
        }
    }
    return ok;
}

/// A package identity ("PackageFamilyName!AppId") stripped of the optional AppsFolder prefix.
static const wchar_t *sb_aumid_core(const wchar_t *s) {
    if (!s || !s[0]) return NULL;
    if (_wcsnicmp(s, L"shell:AppsFolder\\", 17) == 0) s += 17;
    return s[0] ? s : NULL;
}

static bool sb_aumid_family(const wchar_t *aumid, wchar_t *out, size_t cap) {
    const wchar_t *core = sb_aumid_core(aumid);
    if (!core || !sb_looks_like_aumid(core)) return false;
    const wchar_t *bang = wcschr(core, L'!');
    if (!bang || bang == core) return false;
    size_t n = (size_t)(bang - core);
    if (n >= cap) return false;
    memcpy(out, core, n * sizeof(wchar_t));
    out[n] = 0;
    return true;
}

/// Installed for the current user, not just a stale association string. A package family that
/// no longer resolves (uninstalled or reset Store app) must never reach launch.
static bool sb_aumid_installed(const wchar_t *aumid) {
    wchar_t family[SB_WNAME];
    if (!sb_aumid_family(aumid, family, SB_WNAME)) return false;
    UINT32 count = 0;
    UINT32 chars = 0;
    LONG rc = GetPackagesByPackageFamily(family, &count, NULL, &chars, NULL);
    if (rc == ERROR_SUCCESS) return count > 0;
    if (rc != ERROR_INSUFFICIENT_BUFFER || count == 0 || count > 64u || chars == 0u || chars > 0x10000u) return false;
    PWSTR *names = (PWSTR *)calloc(count, sizeof(PWSTR));
    wchar_t *buf = (wchar_t *)malloc((size_t)chars * sizeof(wchar_t));
    if (!names || !buf) { free(names); free(buf); return false; }
    UINT32 got = count;
    UINT32 got_chars = chars;
    rc = GetPackagesByPackageFamily(family, &got, names, &got_chars, buf);
    bool ok = rc == ERROR_SUCCESS && got > 0;
    free(names);
    free(buf);
    return ok;
}

static bool sb_aumid_spec(const wchar_t *aumid, wchar_t *out, size_t cap) {
    const wchar_t *core = sb_aumid_core(aumid);
    if (!core || !sb_looks_like_aumid(core)) return false;
    sb_copy_w(out, cap, L"shell:AppsFolder\\");
    size_t cur = wcslen(out);
    sb_copy_w(out + cur, cap - cur, core);
    return true;
}

/// The AUMID the shell attaches to an association handler. Packaged (AppX/MSIX) handlers expose
/// IObjectWithAppUserModelID; a desktop handler's AppID is not a package and is ignored by callers.
static bool sb_assoc_handler_aumid(IAssocHandler *h, wchar_t *out, size_t cap) {
    out[0] = 0;
    IObjectWithAppUserModelID *obj = NULL;
    if (!h || FAILED(IAssocHandler_QueryInterface(h, &IID_IObjectWithAppUserModelID, (void **)&obj)) || !obj) return false;
    LPWSTR id = NULL;
    bool ok = SUCCEEDED(IObjectWithAppUserModelID_GetAppID(obj, &id)) && id && sb_looks_like_aumid(id);
    if (ok) sb_copy_w(out, cap, id);
    if (id) CoTaskMemFree(id);
    IObjectWithAppUserModelID_Release(obj);
    return ok;
}

static bool sb_path_absolute_w(const wchar_t *p) {
    if (!p || !p[0]) return false;
    if ((p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/')) return true;
    return iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/');
}

// Association key for SHAssocEnumHandlers / AssocQueryStringW: "Folder" for directories,
// ".ext" for files with an extension, and "." for extensionless files and dotfiles.
static bool sb_assoc_key_w(const wchar_t *file, wchar_t *out, size_t cap, bool *is_dir_out) {
    if (!file || !out || cap < 8u) return false;
    bool is_dir = sb_path_isdir_w(file);
    if (is_dir_out) *is_dir_out = is_dir;
    if (is_dir) {
        sb_copy_w(out, cap, L"Folder");
        return true;
    }
    const wchar_t *base = sb_base_w(file);
    const wchar_t *dot = wcsrchr(base, L'.');
    if (!dot || dot == base || !dot[1]) {
        sb_copy_w(out, cap, L".");
        return true;
    }
    sb_copy_w(out, cap, dot);
    return true;
}

static bool sb_assoc_handler_named(IAssocHandler *h, const wchar_t *path) {
    LPWSTR name = NULL;
    bool match = SUCCEEDED(IAssocHandler_GetName(h, &name)) && name && _wcsicmp(name, path) == 0;
    if (name) CoTaskMemFree(name);
    return match;
}

/// Whether `app` is the current user default for `ext`. A default is allowed to come from the
/// broader NONE set because some defaults are not "recommended", but nothing else outside the
/// picker's RECOMMENDED set may be invoked.
static bool sb_assoc_is_default(const wchar_t *ext, bool packaged, const wchar_t *app) {
    wchar_t def[SB_WPATH];
    DWORD sz = (DWORD)SB_WPATH;
    HRESULT hr = AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, packaged ? ASSOCSTR_APPID : ASSOCSTR_EXECUTABLE,
                                   ext, NULL, def, &sz);
    if (hr != S_OK) return false;
    const wchar_t *core = packaged ? sb_aumid_core(def) : def;
    return core && _wcsicmp(core, app) == 0;
}

/// 0 = not in this filter set, 1 = invoked, -1 = matched but the shell refused. A non-zero
/// result prevents a NONE fallback from turning a refused handler into a second activation attempt.
static int sb_assoc_try_filter(
    const wchar_t *ext, ASSOC_FILTER filter, bool packaged, const wchar_t *want,
    IDataObject *pdo, bool *enum_ok
) {
    if (enum_ok) *enum_ok = false;
    IEnumAssocHandlers *handlers = NULL;
    if (FAILED(SHAssocEnumHandlers(ext, filter, &handlers)) || !handlers) return 0;
    int result = 0;
    IAssocHandler *h = NULL;
    size_t guard = 0;
    while (guard++ < 256u && IEnumAssocHandlers_Next(handlers, 1, &h, NULL) == S_OK && h) {
        if (enum_ok) *enum_ok = true;
        bool match = false;
        if (packaged) {
            wchar_t h_aumid[SB_WNAME];
            if (sb_assoc_handler_aumid(h, h_aumid, SB_WNAME)) {
                const wchar_t *core = sb_aumid_core(h_aumid);
                match = core && _wcsicmp(core, want) == 0;
            }
        } else {
            match = sb_assoc_handler_named(h, want);
        }
        if (match) {
            result = SUCCEEDED(IAssocHandler_Invoke(h, pdo)) ? 1 : -1;
        }
        IAssocHandler_Release(h);
        h = NULL;
        if (match) break;
    }
    IEnumAssocHandlers_Release(handlers);
    return result;
}

/// Invoke the handler the user picked for this exact file. The handler is re-enumerated from
/// the shell at call time and the file is bound through BHID_DataObject, so the OS owns the
/// command line, arguments and activation contract. Nothing here accepts a raw shell command,
/// and a handler that disappeared or a package that was uninstalled fails closed.
static bool sb_assoc_invoke(const wchar_t *file, const wchar_t *app) {
    if (!sb_path_exists_w(file)) return false;
    wchar_t ext[64];
    bool is_dir = false;
    if (!sb_assoc_key_w(file, ext, 64, &is_dir)) return false;

    wchar_t want_aumid[SB_WNAME];
    bool want_packaged = false;
    if (_wcsnicmp(app, L"shell:AppsFolder\\", 17) == 0 || sb_looks_like_aumid(app)) {
        const wchar_t *core = sb_aumid_core(app);
        if (!core || !sb_looks_like_aumid(core)) return false;
        sb_copy_w(want_aumid, SB_WNAME, core);
        want_packaged = true;
        if (!sb_aumid_installed(want_aumid)) return false;
    } else {
        if (!sb_path_absolute_w(app)) return false;
        if (!sb_path_exists_w(app) || sb_path_isdir_w(app)) return false;
        // ApplicationFrameHost hosts packaged windows; its raw path is not a document handler.
        // Other handler targets (including rundll32-backed .dll entries and .lnk) are fine: the
        // shell handler we re-enumerate owns the actual invocation.
        if (sb_ends_i(app, L"\\ApplicationFrameHost.exe") || sb_contains_i(app, L"\\WindowsApps\\")) return false;
    }

    // Directories default to File Explorer (which SHAssocEnumHandlers does not always enumerate).
    if (is_dir && !want_packaged && sb_assoc_is_default(ext, false, app)) {
        wchar_t quoted[SB_WPATH + 8u];
        if (sb_quote_arg_w(quoted, sizeof(quoted) / sizeof(quoted[0]), file)) {
            return sb_shell_exec_in(app, quoted, L"open", NULL);
        }
        return false;
    }

    IShellItem *item = NULL;
    if (FAILED(SHCreateItemFromParsingName(file, NULL, &IID_IShellItem, (void **)&item)) || !item) return false;
    IShellItemArray *items = NULL;
    HRESULT hr = SHCreateShellItemArrayFromShellItem(item, &IID_IShellItemArray, (void **)&items);
    IShellItem_Release(item);
    if (FAILED(hr) || !items) return false;
    IDataObject *pdo = NULL;
    hr = IShellItemArray_BindToHandler(items, NULL, &BHID_DataObject, &IID_IDataObject, (void **)&pdo);
    IShellItemArray_Release(items);
    if (FAILED(hr) || !pdo) return false;

    // Match apps_for_file's exact filter contract: try RECOMMENDED first; fall back to NONE when
    // RECOMMENDED yielded no handlers, or when the chosen app is the current user default.
    bool rec_had_any = false;
    int invoked = sb_assoc_try_filter(ext, ASSOC_FILTER_RECOMMENDED, want_packaged,
                                      want_packaged ? want_aumid : app, pdo, &rec_had_any);
    if (invoked == 0 && (!rec_had_any || sb_assoc_is_default(ext, want_packaged, want_packaged ? want_aumid : app))) {
        invoked = sb_assoc_try_filter(ext, ASSOC_FILTER_NONE, want_packaged,
                                      want_packaged ? want_aumid : app, pdo, NULL);
    }
    IDataObject_Release(pdo);
    return invoked > 0;
}

static uint64_t sb_open_document(const wchar_t *f, const wchar_t *a) {
    if (!sb_path_exists_w(f)) return 0u;
    SbCom com;
    sb_com_enter(&com);
    bool ok = sb_assoc_invoke(f, a);
    sb_com_leave(&com);
    return ok ? 1u : 0u;
}

uint64_t switchblade_mac_open_file_with(const uint8_t *file_path, uint64_t file_len, const uint8_t *app_path, uint64_t app_len) {
    if (!sb_valid_utf8_arg(file_path, file_len, 4096u)) return 0u;
    if (!sb_valid_utf8_arg(app_path, app_len, 4096u)) return 0u;
    wchar_t *f = sb_wide_alloc(file_path, file_len);
    wchar_t *a = sb_wide_alloc(app_path, app_len);
    if (!f || !a) { free(f); free(a); return 0u; }
    sb_normalize_slashes(f);
    sb_normalize_slashes(a);

    // Internal verbs are never sent to the shell as executable names.
    sb_suppress_focus_restore();
    uint64_t result;
    if (_wcsicmp(a, L"switchblade:reveal") == 0) result = switchblade_win_reveal_file(f);
    else if (_wcsicmp(a, L"switchblade:edit") == 0) result = switchblade_win_edit_file(f);
    else if (_wcsicmp(a, L"switchblade:terminal") == 0) result = switchblade_win_open_terminal(f);
    else if (sb_http_url_w(f)) result = switchblade_win_open_url_with_app(f, a);
    else result = sb_open_document(f, a);
    if (!result) sb_clear_focus_restore_suppression();
    free(f);
    free(a);
    return result;
}
#endif // SB_APPS_OWNS_LAUNCHERS

// ============================================================================
// apps_for_file (SHAssocEnumHandlers)
// ============================================================================

typedef struct {
    wchar_t name[SB_WNAME];
    wchar_t path[SB_WPATH];
    bool is_default;
} SbAssoc;

static int sb_assoc_cmp(const void *a, const void *b) {
    const SbAssoc *pa = (const SbAssoc *)a;
    const SbAssoc *pb = (const SbAssoc *)b;
    int c = _wcsicmp(pa->name, pb->name);
    if (c != 0) return c;
    return _wcsicmp(pa->path, pb->path);
}

// Whether Open In may list `app`. A packaged handler must still resolve to a package family
// installed for this user (not a stale association left by an uninstalled Store app); a desktop
// handler must be an existing file (a .dll or .lnk handler is valid; IAssocHandler::Invoke knows
// how to launch it). Raw WindowsApps binaries and ApplicationFrameHost are never document
// handlers and are not exposed as launch targets.
static bool sb_assoc_app_supported(const wchar_t *app) {
    if (!app || !app[0]) return false;
    if (_wcsnicmp(app, L"shell:AppsFolder\\", 17) == 0 || sb_looks_like_aumid(app)) {
        return sb_aumid_installed(app);
    }
    if (!sb_path_exists_w(app) || sb_path_isdir_w(app)) return false;
    if (sb_ends_i(app, L"\\ApplicationFrameHost.exe") || sb_contains_i(app, L"\\WindowsApps\\")) return false;
    return true;
}

static bool sb_assoc_add(SbAssoc *arr, size_t *n, size_t cap, const wchar_t *name, const wchar_t *path, bool is_default) {
    if (*n >= cap || !name || !name[0] || !path || !path[0]) return false;
    if (!sb_assoc_app_supported(path)) return false;
    for (size_t i = 0; i < *n; i++) {
        if (_wcsicmp(arr[i].path, path) == 0) {
            if (is_default) arr[i].is_default = true;
            return true;
        }
    }
    sb_copy_w(arr[*n].name, SB_WNAME, name);
    sb_copy_w(arr[*n].path, SB_WPATH, path);
    arr[*n].is_default = is_default;
    (*n)++;
    return true;
}

uint64_t switchblade_mac_apps_for_file(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap) {
    if (!sb_valid_utf8_arg(path, path_len, 4096u)) return 0u;
    if (!out || out_cap == 0u) return 0u;
    wchar_t *p = sb_wide_alloc(path, path_len);
    if (!p) return 0u;
    sb_normalize_slashes(p);
    if (!sb_path_exists_w(p)) { free(p); return 0u; }
    wchar_t ext[64];
    bool is_dir = false;
    if (!sb_assoc_key_w(p, ext, 64, &is_dir)) { free(p); return 0u; }
    (void)is_dir;

    SbCom com;
    sb_com_enter(&com);

    SbAssoc apps[64];
    size_t napps = 0;

    wchar_t def_exe[SB_WPATH];
    wchar_t def_name[SB_WNAME];
    wchar_t def_appid[SB_WNAME];
    def_exe[0] = 0;
    def_name[0] = 0;
    def_appid[0] = 0;
    DWORD sz = (DWORD)SB_WPATH;
    if (AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_EXECUTABLE, ext, NULL, def_exe, &sz) != S_OK) def_exe[0] = 0;
    sz = (DWORD)SB_WNAME;
    if (AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_FRIENDLYAPPNAME, ext, NULL, def_name, &sz) != S_OK) def_name[0] = 0;
    sz = (DWORD)SB_WNAME;
    if (AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_APPID, ext, NULL, def_appid, &sz) != S_OK) def_appid[0] = 0;
    if (def_appid[0] && !sb_looks_like_aumid(def_appid)) def_appid[0] = 0;
    if (def_exe[0] && sb_ends_i(def_exe, L"ApplicationFrameHost.exe")) def_exe[0] = 0;

    // A packaged default comes back as ApplicationFrameHost.exe from ASSOCSTR_EXECUTABLE; its
    // AUMID is the only valid launch identity. Fall back to the executable for desktop defaults
    // (including desktop apps that publish an AppID but are not packaged).
    bool def_added = false;
    if (def_appid[0] && def_name[0]) {
        wchar_t spec[SB_WPATH];
        if (sb_aumid_spec(def_appid, spec, SB_WPATH)) {
            def_added = sb_assoc_add(apps, &napps, 64u, def_name, spec, true);
        }
    }
    if (!def_added && def_exe[0] && def_name[0]) {
        (void)sb_assoc_add(apps, &napps, 64u, def_name, def_exe, true);
    }

    static const ASSOC_FILTER filters[2] = { ASSOC_FILTER_RECOMMENDED, ASSOC_FILTER_NONE };
    for (int fi = 0; fi < 2; fi++) {
        IEnumAssocHandlers *handlers = NULL;
        HRESULT hr = SHAssocEnumHandlers(ext, filters[fi], &handlers);
        bool had_any = false;
        if (SUCCEEDED(hr) && handlers) {
            IAssocHandler *h = NULL;
            size_t guard = 0;
            while (guard++ < 128u && IEnumAssocHandlers_Next(handlers, 1, &h, NULL) == S_OK && h) {
                had_any = true;
                LPWSTR name = NULL;
                LPWSTR app = NULL;
                wchar_t handler_aumid[SB_WNAME];
                bool packaged = sb_assoc_handler_aumid(h, handler_aumid, SB_WNAME) && sb_aumid_installed(handler_aumid);
                // GetName returns a path that does not exist for packaged handlers (and may fail on
                // stale registry entries), so only require it for the desktop fallback.
                bool have_name = SUCCEEDED(IAssocHandler_GetUIName(h, &name)) && name && name[0];
                if (have_name && packaged) {
                    wchar_t spec[SB_WPATH];
                    if (sb_aumid_spec(handler_aumid, spec, SB_WPATH)) {
                        const wchar_t *core = sb_aumid_core(handler_aumid);
                        bool is_def = def_appid[0] && core && _wcsicmp(core, def_appid) == 0;
                        sb_assoc_add(apps, &napps, 64u, name, spec, is_def);
                    }
                } else if (have_name && SUCCEEDED(IAssocHandler_GetName(h, &app)) && app && app[0]) {
                    bool is_def = def_exe[0] && _wcsicmp(app, def_exe) == 0;
                    if (!is_def && def_appid[0] && sb_looks_like_aumid(app)) {
                        const wchar_t *core = sb_aumid_core(app);
                        is_def = core && _wcsicmp(core, def_appid) == 0;
                    }
                    if (!is_def && def_name[0] && _wcsicmp(name, def_name) == 0) is_def = true;
                    sb_assoc_add(apps, &napps, 64u, name, app, is_def);
                }
                if (name) CoTaskMemFree(name);
                if (app) CoTaskMemFree(app);
                IAssocHandler_Release(h);
                h = NULL;
            }
            IEnumAssocHandlers_Release(handlers);
        }
        if (had_any) break;
    }

    // Default first (mac order), then the remaining handlers sorted by display name.
    SbU8 b;
    memset(&b, 0, sizeof(b));
    if (napps > 1u) qsort(apps, napps, sizeof(SbAssoc), sb_assoc_cmp);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < napps; i++) {
            if ((pass == 0) != apps[i].is_default) continue;
            sb_u8_ch(&b, pass == 0 ? '1' : '0');
            sb_u8_ch(&b, '\t');
            sb_u8_wide(&b, apps[i].name);
            sb_u8_ch(&b, '\t');
            sb_u8_wide(&b, apps[i].path);
            sb_u8_ch(&b, '\n');
        }
    }
    uint64_t n = sb_u8_flush(&b, out, out_cap);
    free(b.p);
    sb_com_leave(&com);
    free(p);
    return n;
}

// ============================================================================
// app_lifecycle
// ============================================================================

typedef struct {
    wchar_t spec[SB_WPATH];
    DWORD *pids;
    size_t npids;
} SbRestartJob;

#ifndef SB_RESTART_WAIT_MS
#define SB_RESTART_WAIT_MS 60000u
#endif
#ifndef SB_RESTART_FAST_MS
#define SB_RESTART_FAST_MS 4000u
#endif
#ifndef APPS_WIN_TEST_HOOKS
extern uint64_t switchblade_win_tray_balloon(const wchar_t *title, const wchar_t *body, const wchar_t *url, bool sound);
#endif

static DWORD WINAPI sb_restart_thread(LPVOID arg) {
    SbRestartJob *job = (SbRestartJob *)arg;
    bool all_gone = false;
    for (DWORD elapsed = 0; ; ) {
        bool alive = false;
        for (size_t i = 0; i < job->npids; i++) {
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, job->pids[i]);
            if (h) {
                DWORD code = 0;
                if (GetExitCodeProcess(h, &code) && code == STILL_ACTIVE) alive = true;
                CloseHandle(h);
            }
            if (alive) break;
        }
        if (!alive) { all_gone = true; break; }
        if (elapsed >= SB_RESTART_WAIT_MS) break;
        DWORD step = elapsed < SB_RESTART_FAST_MS ? 50u : 250u;
        if (elapsed + step > SB_RESTART_WAIT_MS) step = SB_RESTART_WAIT_MS - elapsed;
        Sleep(step);
        elapsed += step;
    }
    if (all_gone) {
        SbCom com;
        sb_com_enter(&com);
        (void)sb_launch_spec_ex(job->spec, true);
        sb_com_leave(&com);
#ifndef APPS_WIN_TEST_HOOKS
    } else {
        (void)switchblade_win_tray_balloon(L"Restart timed out", L"The app is still running and was not reopened.", NULL, false);
#endif
    }
    free(job->pids);
    free(job);
    return 0u;
}

// Creation time distinguishes a reused PID without holding a process handle across ticks.
static int sb_quit_instance(DWORD pid, FILETIME *created) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!h) return GetLastError() == ERROR_INVALID_PARAMETER ? 0 : -1;
    FILETIME exit_time, kernel, user;
    DWORD wait = WaitForSingleObject(h, 0);
    int state = wait == WAIT_OBJECT_0 ? 0 : -1;
    if (wait == WAIT_TIMEOUT && GetProcessTimes(h, created, &exit_time, &kernel, &user)) state = 1;
    CloseHandle(h);
    return state;
}

typedef struct {
    DWORD pid;
    bool is_explorer;
} SbMatchedProc;

typedef struct {
    DWORD pid;
    FILETIME created;
    bool is_explorer;
} SbQuitEntry;

typedef struct {
    DWORD pid;
    bool found;
} SbCabCheck;

static BOOL CALLBACK sb_has_cabinet_cb(HWND hwnd, LPARAM lp) {
    SbCabCheck *c = (SbCabCheck *)lp;
    if (!sb_window_owned_by(hwnd, c->pid)) return TRUE;
    if (!sb_is_cabinet_window(hwnd)) return TRUE;
    if (!IsWindowVisible(hwnd) && !sb_hidden_has(hwnd)) return TRUE;
    c->found = true;
    return FALSE;
}

static bool sb_has_cabinet_window(DWORD pid) {
    SbCabCheck c = { pid, false };
    EnumWindows(sb_has_cabinet_cb, (LPARAM)&c);
    return c.found;
}

int64_t switchblade_mac_app_lifecycle(const uint8_t *path_or_bid, uint64_t len, uint64_t op) {
    if (!sb_valid_utf8_arg(path_or_bid, len, 2048u)) return 0;
    if (op < SB_APP_OP_QUIT || op > SB_APP_OP_QUIT_STATUS) return 0;
    static uint8_t quit_spec[2048];
    static size_t quit_len, quit_count, quit_cap;
    static SbQuitEntry *quitting = NULL;
    if (op == SB_APP_OP_QUIT_STATUS) {
        if (!quit_count || quit_len != len || memcmp(quit_spec, path_or_bid, quit_len) != 0) return 0;
        for (size_t i = 0; i < quit_count; i++) {
            if (quitting[i].is_explorer) {
                if (sb_has_cabinet_window(quitting[i].pid)) return 1;
                continue;
            }
            FILETIME created;
            int state = sb_quit_instance(quitting[i].pid, &created);
            if (state < 0) return 0;
            if (state && CompareFileTime(&created, &quitting[i].created) == 0) return 1;
        }
        quit_count = 0;
        return 2;
    }
    bool tracked = op == SB_APP_OP_TRACK_QUIT || op == SB_APP_OP_TRACK_FORCE_QUIT;
    wchar_t *raw = sb_wide_alloc(path_or_bid, len);
    if (!raw) return 0;
    wchar_t spec[SB_WPATH];
    sb_copy_w(spec, SB_WPATH, raw);
    free(raw);
    sb_trim_w(spec);
    wchar_t *s = spec;
    if (!s[0]) return 0;
    // Catalog rows for packaged apps carry the shell spec; match and relaunch by AUMID.
    if (_wcsnicmp(s, L"shell:AppsFolder\\", 17) == 0) {
        s += 17;
        if (!s[0]) return 0;
    } else {
        sb_normalize_slashes(s);
    }

    wchar_t target_exe[SB_WPATH] = {0};
    wchar_t target_aumid[SB_WNAME] = {0};
    wchar_t target_name[SB_WNAME] = {0};

    bool path_like = (wcschr(s, L'\\') != NULL) || (wcschr(s, L'/') != NULL) || sb_ends_i(s, L".exe") || sb_ends_i(s, L".lnk");
    if (sb_ends_i(s, L".lnk") && sb_path_exists_w(s)) {
        SbLink link;
        if (sb_resolve_lnk_auto(s, &link)) {
            if (link.aumid[0]) sb_copy_w(target_aumid, SB_WNAME, link.aumid);
            if (link.target[0] && _wcsicmp(sb_base_w(link.target), L"update.exe") == 0) {
                wchar_t proc_exe[SB_WNAME] = {0};
                if (sb_squirrel_extract_exe(link.args, proc_exe, SB_WNAME)) {
                    (void)sb_squirrel_resolve_exe(link.target, proc_exe, target_exe, SB_WPATH);
                }
            } else if (link.target[0] && sb_is_generic_host_exe(link.target) && link.args[0]) {
                // Parameterized host shortcut (cmd.exe /k ..., explorer.exe <dir>): never act on all
                // instances of the bare host executable.
                if (!target_aumid[0]) return 0;
            } else if (link.target[0] && !sb_has_uri_scheme_w(link.target)) {
                sb_copy_w(target_exe, SB_WPATH, link.target);
            }
        }
        if (!target_exe[0] && !target_aumid[0]) return 0;
    } else if (sb_path_exists_w(s)) {
        sb_copy_w(target_exe, SB_WPATH, s);
    } else if (wcschr(s, L'|') != NULL) {
        // Catalog bid of the form "lower(target)|lower(args)[|cwd=lower(dir)]".
        wchar_t head[SB_WPATH];
        sb_copy_w(head, SB_WPATH, s);
        wchar_t *bar = wcschr(head, L'|');
        if (bar) *bar = 0;
        wchar_t args[SB_WCMD];
        sb_win_bid_extract_args_w(wcschr(s, L'|') + 1, args, SB_WCMD);
        if (_wcsicmp(sb_base_w(head), L"update.exe") == 0) {
            wchar_t proc_exe[SB_WNAME] = {0};
            if (sb_squirrel_extract_exe(args, proc_exe, SB_WNAME)) {
                (void)sb_squirrel_resolve_exe(head, proc_exe, target_exe, SB_WPATH);
            }
        } else if (!sb_is_generic_host_exe(head) && sb_path_exists_w(head)) {
            sb_copy_w(target_exe, SB_WPATH, head);
        }
        if (!target_exe[0]) return 0;
    } else if (path_like) {
        return 0;
    } else if (sb_looks_like_aumid(s)) {
        sb_copy_w(target_aumid, SB_WNAME, s);
    } else {
        sb_copy_w(target_name, SB_WNAME, s);
        if (sb_ends_i(target_name, L".exe")) target_name[wcslen(target_name) - 4u] = 0;
    }

    if (target_exe[0] && sb_ends_i(target_exe, L".exe")) {
        wchar_t self[SB_WPATH];
        if (GetModuleFileNameW(NULL, self, (DWORD)SB_WPATH) > 0 && _wcsicmp(self, target_exe) == 0) return 0;
    }

    uint64_t eff_op = op;
    if (op == SB_APP_OP_TRACK_QUIT) eff_op = SB_APP_OP_QUIT;
    else if (op == SB_APP_OP_TRACK_FORCE_QUIT) eff_op = SB_APP_OP_FORCE_QUIT;
    bool explorer_allowed_op = (eff_op == SB_APP_OP_QUIT || eff_op == SB_APP_OP_HIDE || eff_op == SB_APP_OP_UNHIDE);

    const wchar_t *check_name = target_exe[0] ? target_exe : target_name;
    if (check_name[0] && sb_is_protected_process_name(check_name)) {
        if (!(sb_is_explorer_name(check_name) && explorer_allowed_op)) return 0;
    }

    SbProc *procs = NULL;
    size_t n = sb_proc_snapshot(&procs, true);
    if (n == 0u) { free(procs); return 0; }

    DWORD self_pid = GetCurrentProcessId();
    bool target_is_dir = target_exe[0] && sb_path_isdir_w(target_exe);
    size_t target_exe_len = target_exe[0] ? wcslen(target_exe) : 0u;
    SbMatchedProc *matched = NULL;
    size_t nmatched = 0u, mcap = 0u;
    for (size_t i = 0; i < n; i++) {
        SbProc *p = &procs[i];
        if (p->pid <= 4u || p->pid == self_pid) continue;
        bool hit = false;
        if (target_exe[0]) {
            if (_wcsicmp(p->exe, target_exe) == 0) hit = true;
            else if (target_is_dir && _wcsnicmp(p->exe, target_exe, target_exe_len) == 0 &&
                     (p->exe[target_exe_len] == L'\\' || p->exe[target_exe_len] == 0)) hit = true;
        }
        if (!hit && target_aumid[0] && p->aumid[0] && _wcsicmp(p->aumid, target_aumid) == 0) hit = true;
        // Never fall back to bare process-name matching when target_exe or target_aumid is known.
        if (!hit && !target_exe[0] && !target_aumid[0] && target_name[0]) {
            wchar_t pname[SB_WNAME];
            sb_stem_w(p->exe, pname, SB_WNAME);
            if (_wcsicmp(pname, target_name) == 0) hit = true;
            if (!hit && p->aumid[0]) {
                const wchar_t *bang = wcschr(p->aumid, L'!');
                size_t plen = bang ? (size_t)(bang - p->aumid) : wcslen(p->aumid);
                if (plen == wcslen(target_name) && _wcsnicmp(p->aumid, target_name, plen) == 0) hit = true;
            }
        }
        if (!hit) continue;
        bool is_exp = sb_is_explorer_name(p->exe) || sb_is_explorer_name(p->name);
        if (sb_is_protected_process_name(p->exe) || sb_is_protected_process_name(p->name)) {
            if (!(is_exp && explorer_allowed_op)) continue;
        }
        if (nmatched >= mcap) {
            size_t nc = mcap ? mcap * 2u : 64u;
            SbMatchedProc *np = (SbMatchedProc *)realloc(matched, nc * sizeof(SbMatchedProc));
            if (!np) break;
            matched = np;
            mcap = nc;
        }
        matched[nmatched].pid = p->pid;
        matched[nmatched].is_explorer = is_exp;
        nmatched++;
    }
    free(procs);

    bool any_explorer = false;
    for (size_t i = 0; i < nmatched; i++) if (matched[i].is_explorer) any_explorer = true;
    if (tracked) {
        quit_count = 0;
        if (!nmatched) { free(matched); return 3; }
        if (len > sizeof(quit_spec)) { free(matched); return 0; }
        if (nmatched > quit_cap) {
            SbQuitEntry *nq = (SbQuitEntry *)realloc(quitting, nmatched * sizeof(SbQuitEntry));
            if (!nq) { free(matched); return 0; }
            quitting = nq;
            quit_cap = nmatched;
        }
        for (size_t i = 0; i < nmatched; i++) {
            quitting[i].pid = matched[i].pid;
            quitting[i].is_explorer = matched[i].is_explorer;
            if (matched[i].is_explorer) {
                memset(&quitting[i].created, 0, sizeof(quitting[i].created));
            } else if (sb_quit_instance(matched[i].pid, &quitting[i].created) != 1) {
                free(matched);
                return 0;
            }
        }
        quit_count = nmatched;
        quit_len = (size_t)len;
        memcpy(quit_spec, path_or_bid, quit_len);
        op = eff_op;
    }

    int64_t acted = 0;
    if (op == SB_APP_OP_QUIT) {
        // Quit All / Quit All Except Frontmost are graceful: ask windows to close, never terminate.
        for (size_t i = 0; i < nmatched; i++) {
            if (sb_close_app_ex(matched[i].pid, matched[i].is_explorer) > 0) acted = 1;
        }
        free(matched);
        if (tracked && any_explorer && acted == 0) {
            quit_count = 0;
            return 3;
        }
        return acted;
    }

    if (op == SB_APP_OP_FORCE_QUIT) {
        for (size_t i = 0; i < nmatched; i++) {
            if (matched[i].is_explorer) continue;
            if (sb_terminate_pid(matched[i].pid)) acted = 1;
        }
        free(matched);
        return acted;
    }

    if (op == SB_APP_OP_HIDE) {
        for (size_t i = 0; i < nmatched; i++) {
            if (sb_hide_app_ex(matched[i].pid, matched[i].is_explorer) > 0) acted = 1;
        }
        free(matched);
        return acted;
    }

    if (op == SB_APP_OP_UNHIDE) {
        for (size_t i = 0; i < nmatched; i++) {
            if (sb_show_app_ex(matched[i].pid, matched[i].is_explorer) > 0) acted = 1;
        }
        free(matched);
        return acted;
    }

    // RESTART
    if (nmatched == 0u) {
        free(matched);
        return sb_launch_spec(s) ? 1 : 0;
    }
    int64_t signaled = 0;
    for (size_t i = 0; i < nmatched; i++) {
        if (matched[i].is_explorer) continue;
        if (sb_close_app_ex(matched[i].pid, false) > 0) signaled = 1;
    }
    if (!signaled) { free(matched); return 0; }
    SbRestartJob *job = (SbRestartJob *)calloc(1, sizeof(SbRestartJob));
    DWORD *jpids = job ? (DWORD *)malloc(nmatched * sizeof(DWORD)) : NULL;
    if (!job || !jpids) { free(jpids); free(job); free(matched); return 0; }
    sb_copy_w(job->spec, SB_WPATH, s);
    job->pids = jpids;
    job->npids = nmatched;
    for (size_t i = 0; i < nmatched; i++) job->pids[i] = matched[i].pid;
    free(matched);
    HANDLE th = CreateThread(NULL, 0, sb_restart_thread, job, 0, NULL);
    if (th) CloseHandle(th);
    else { free(job->pids); free(job); return 0; }
    return 1;
}

// ============================================================================
// Uninstall: registry scan, TSV slot, Recycle Bin / UninstallString exec
// ============================================================================

static char g_uninstall_buf[SB_UNINSTALL_CAP];
static size_t g_uninstall_len = 0u;
static SRWLOCK g_uninstall_lock = SRWLOCK_INIT;

static void sb_slot_store(const char *data) {
    if (!data) return;
    size_t n = strlen(data);
    if (n > SB_UNINSTALL_CAP - 1u) {
        n = SB_UNINSTALL_CAP - 1u;
        while (n > 0u && data[n - 1u] != '\n') n--;
    }
    AcquireSRWLockExclusive(&g_uninstall_lock);
    memcpy(g_uninstall_buf, data, n);
    g_uninstall_buf[n] = 0;
    g_uninstall_len = n;
    ReleaseSRWLockExclusive(&g_uninstall_lock);
}

static uint64_t sb_slot_read(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_uninstall_lock);
    size_t n = g_uninstall_len;
    if (n > (size_t)cap) n = (size_t)cap;
    while (n > 0u && g_uninstall_buf[n - 1u] != '\n') n--;
    if (n > 0u) memcpy(buf, g_uninstall_buf, n);
    ReleaseSRWLockShared(&g_uninstall_lock);
    return (uint64_t)n;
}

typedef struct {
    wchar_t hive[8];
    wchar_t key[512];
    wchar_t display_name[SB_WNAME];
    wchar_t display_icon[SB_WPATH];
    wchar_t install_location[SB_WPATH];
    wchar_t uninstall[SB_WCMD];
    wchar_t quiet_uninstall[SB_WCMD];
    wchar_t publisher[SB_WNAME];
    wchar_t display_version[64];
    uint64_t estimated_kb;
    DWORD system_component;
    bool has_parent_key;
} SbUninstEntry;

static bool sb_reg_sz(HKEY hk, const wchar_t *name, wchar_t *out, size_t cap) {
    if (out && cap) out[0] = 0;
    DWORD type = 0;
    DWORD bytes = 0;
    if (RegQueryValueExW(hk, name, NULL, &type, NULL, &bytes) != ERROR_SUCCESS || bytes == 0u) return false;
    if (type != REG_SZ && type != REG_EXPAND_SZ) return false;
    if (bytes > 0x10000u) return false;
    wchar_t *tmp = (wchar_t *)malloc(bytes + sizeof(wchar_t));
    if (!tmp) return false;
    memset(tmp, 0, bytes + sizeof(wchar_t));
    DWORD got = bytes;
    if (RegQueryValueExW(hk, name, NULL, &type, (BYTE *)tmp, &got) != ERROR_SUCCESS) { free(tmp); return false; }
    tmp[bytes / sizeof(wchar_t)] = 0;
    if (type == REG_EXPAND_SZ) {
        wchar_t exp[SB_WPATH * 2u];
        DWORD n = ExpandEnvironmentStringsW(tmp, exp, (DWORD)(sizeof(exp) / sizeof(exp[0])));
        if (n > 0u && n <= sizeof(exp) / sizeof(exp[0])) sb_copy_w(out, cap, exp);
        else sb_copy_w(out, cap, tmp);
    } else {
        sb_copy_w(out, cap, tmp);
    }
    free(tmp);
    return out && out[0];
}

static DWORD sb_reg_dw(HKEY hk, const wchar_t *name) {
    DWORD v = 0, got = sizeof(v), type = 0;
    if (RegQueryValueExW(hk, name, NULL, &type, (BYTE *)&v, &got) == ERROR_SUCCESS && type == REG_DWORD) return v;
    return 0u;
}

static void sb_uninst_add_root(SbUninstEntry **arr, size_t *n, size_t *cap, HKEY root, const wchar_t *hive_name, const wchar_t *subkey) {
    HKEY hk = NULL;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS || !hk) return;
    wchar_t name[512];
    for (DWORD i = 0; i < 8192u; i++) {
        DWORD nlen = 512;
        if (RegEnumKeyExW(hk, i, name, &nlen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        HKEY child = NULL;
        if (RegOpenKeyExW(hk, name, 0, KEY_READ, &child) != ERROR_SUCCESS || !child) continue;
        SbUninstEntry e;
        memset(&e, 0, sizeof(e));
        sb_copy_w(e.hive, 8, hive_name);
        // Store the full subkey path (Software\Microsoft\Windows\CurrentVersion\Uninstall\<name>) so
        // META and the "uninstall:" item can reopen the key directly in uninstall_exec.
        sb_copy_w(e.key, 512, subkey);
        {
            size_t kl = wcslen(e.key);
            size_t nl = wcslen(name);
            if (kl + 1u + nl >= 512u) { RegCloseKey(child); continue; }
            e.key[kl] = L'\\';
            sb_copy_w(e.key + kl + 1u, 512u - kl - 1u, name);
        }
        bool ok = sb_reg_sz(child, L"DisplayName", e.display_name, SB_WNAME);
        sb_reg_sz(child, L"DisplayIcon", e.display_icon, SB_WPATH);
        sb_reg_sz(child, L"InstallLocation", e.install_location, SB_WPATH);
        sb_reg_sz(child, L"UninstallString", e.uninstall, SB_WCMD);
        sb_reg_sz(child, L"QuietUninstallString", e.quiet_uninstall, SB_WCMD);
        sb_reg_sz(child, L"Publisher", e.publisher, SB_WNAME);
        sb_reg_sz(child, L"DisplayVersion", e.display_version, 64);
        wchar_t parent[64];
        e.has_parent_key = sb_reg_sz(child, L"ParentKeyName", parent, 64);
        e.system_component = sb_reg_dw(child, L"SystemComponent");
        e.estimated_kb = (uint64_t)sb_reg_dw(child, L"EstimatedSize");
        RegCloseKey(child);
        if (!ok || e.system_component == 1u || e.has_parent_key) continue;
        if (!e.uninstall[0] && !e.quiet_uninstall[0] && !e.install_location[0]) continue;
        if (*n >= *cap) {
            size_t nc = *cap ? *cap * 2u : 128u;
            SbUninstEntry *na = (SbUninstEntry *)realloc(*arr, nc * sizeof(SbUninstEntry));
            if (!na) { RegCloseKey(hk); return; }
            *arr = na;
            *cap = nc;
        }
        (*arr)[(*n)++] = e;
    }
    RegCloseKey(hk);
}

static size_t sb_uninst_collect(SbUninstEntry **out) {
    size_t n = 0, cap = 0;
    SbUninstEntry *arr = NULL;
    static const wchar_t *subs[4] = {
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
        L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
        L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
    };
    sb_uninst_add_root(&arr, &n, &cap, HKEY_LOCAL_MACHINE, L"HKLM", subs[0]);
    sb_uninst_add_root(&arr, &n, &cap, HKEY_LOCAL_MACHINE, L"HKLM", subs[1]);
    sb_uninst_add_root(&arr, &n, &cap, HKEY_CURRENT_USER, L"HKCU", subs[2]);
    sb_uninst_add_root(&arr, &n, &cap, HKEY_CURRENT_USER, L"HKCU", subs[3]);
    *out = arr;
    return n;
}

static void sb_uninst_icon_exe(const wchar_t *icon, wchar_t *out, size_t cap) {
    out[0] = 0;
    if (!icon || !icon[0]) return;
    wchar_t tmp[SB_WPATH];
    if (icon[0] == L'"') {
        sb_copy_w(tmp, SB_WPATH, icon + 1);
        wchar_t *q = wcschr(tmp, L'"');
        if (q) *q = 0;
    } else {
        sb_copy_w(tmp, SB_WPATH, icon);
        // strip a trailing ",0"
        wchar_t *comma = wcsrchr(tmp, L',');
        if (comma && (comma[1] == L'0' || comma[1] == L'-') && comma[2] == 0) *comma = 0;
    }
    sb_copy_w(out, cap, tmp);
}

static bool sb_path_prefix_i(const wchar_t *path, const wchar_t *dir) {
    if (!path || !dir || !dir[0]) return false;
    size_t dl = wcslen(dir);
    while (dl > 0u && (dir[dl - 1u] == L'\\' || dir[dl - 1u] == L'/')) dl--;
    if (_wcsnicmp(path, dir, dl) != 0) return false;
    return path[dl] == 0 || path[dl] == L'\\' || path[dl] == L'/';
}

static bool sb_under_home(const wchar_t *path) {
    if (!path || !path[0]) return false;
    wchar_t home[SB_WPATH];
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, SB_WPATH);
    if (n == 0u || n >= SB_WPATH) return false;
    wchar_t home_full[SB_WPATH];
    DWORD hn = GetFullPathNameW(home, SB_WPATH, home_full, NULL);
    if (hn == 0u || hn >= SB_WPATH) return false;
    while (hn > 0u && (home_full[hn - 1u] == L'\\' || home_full[hn - 1u] == L'/')) home_full[--hn] = 0;
    wchar_t path_full[SB_WPATH];
    DWORD pn = GetFullPathNameW(path, SB_WPATH, path_full, NULL);
    if (pn == 0u || pn >= SB_WPATH) return false;
    while (pn > 0u && (path_full[pn - 1u] == L'\\' || path_full[pn - 1u] == L'/')) path_full[--pn] = 0;
    return hn > 0u && pn > hn && sb_path_prefix_i(path_full, home_full);
}

static bool sb_safe_dir_segment_w(const wchar_t *s) {
    if (!s || !s[0]) return false;
    bool has_name_char = false;
    for (const wchar_t *p = s; *p; p++) {
        wchar_t c = *p;
        if (c < L' ' || c == L'\\' || c == L'/' || c == L':') return false;
        if (c != L'.' && c != L' ') has_name_char = true;
    }
    return has_name_char;
}

static bool sb_join_child_dir_w(wchar_t *out, size_t cap, const wchar_t *root, const wchar_t *seg) {
    if (!out || cap == 0u || !root || !root[0] || !sb_safe_dir_segment_w(seg)) return false;
    wchar_t root_full[SB_WPATH];
    DWORD rn = GetFullPathNameW(root, SB_WPATH, root_full, NULL);
    if (rn == 0u || rn >= SB_WPATH) return false;
    while (rn > 0u && (root_full[rn - 1u] == L'\\' || root_full[rn - 1u] == L'/')) root_full[--rn] = 0;
    if (rn == 0u) return false;
    wchar_t raw[SB_WPATH];
    if (!sb_join_w(raw, SB_WPATH, root_full, seg)) return false;
    wchar_t cand_full[SB_WPATH];
    DWORD cn = GetFullPathNameW(raw, SB_WPATH, cand_full, NULL);
    if (cn == 0u || cn >= SB_WPATH) return false;
    while (cn > 0u && (cand_full[cn - 1u] == L'\\' || cand_full[cn - 1u] == L'/')) cand_full[--cn] = 0;
    if (cn <= rn || !sb_path_prefix_i(cand_full, root_full)) return false;
    DWORD attr = GetFileAttributesW(cand_full);
    if (attr == INVALID_FILE_ATTRIBUTES) return false;
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0u || (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) return false;
    if ((size_t)cn + 1u > cap) return false;
    memcpy(out, cand_full, ((size_t)cn + 1u) * sizeof(wchar_t));
    return true;
}

static int sb_uninst_match_score(const SbUninstEntry *e, const wchar_t *exe, const wchar_t *name, const wchar_t *app_dir) {
    int score = 0;
    wchar_t icon_exe[SB_WPATH];
    sb_uninst_icon_exe(e->display_icon, icon_exe, SB_WPATH);
    if (exe && exe[0]) {
        if (icon_exe[0] && _wcsicmp(icon_exe, exe) == 0) score = 100;
        if (score < 80 && e->install_location[0] && sb_path_prefix_i(exe, e->install_location)) score = 80;
        if (score < 70 && e->uninstall[0] && sb_contains_i(e->uninstall, exe)) score = 70;
        if (score < 55 && app_dir && app_dir[0] && e->install_location[0] && sb_path_prefix_i(app_dir, e->install_location)) score = 55;
    }
    if (score == 0 && name && name[0] && _wcsicmp(e->display_name, name) == 0) score = 60;
    if (score == 0 && name && wcslen(name) >= 4u && e->display_name[0] && sb_contains_i(e->display_name, name)) score = 40;
    if (score > 0) {
        if (e->uninstall[0] || e->quiet_uninstall[0]) score += 2;
        if (wcscmp(e->hive, L"HKLM") == 0) score += 1;
    }
    return score;
}

#define SB_PATH_SIZE_MAX_DEPTH 48u

static uint64_t sb_path_size_rec(const wchar_t *path, uint32_t *entries, ULONGLONG deadline, uint32_t depth) {
    if (!path || !path[0] || depth >= SB_PATH_SIZE_MAX_DEPTH || *entries >= 40000u || GetTickCount64() >= deadline) return 0;
    wchar_t buf[SB_WPATH];
    if (!sb_join_w(buf, SB_WPATH, path, L"*")) return 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(buf, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD attr = GetFileAttributesW(path);
        if (attr == INVALID_FILE_ATTRIBUTES) return 0;
        (*entries)++;
        return 0;
    }
    uint64_t total = 0;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (*entries >= 40000u || GetTickCount64() >= deadline) break;
        if (!sb_join_w(buf, SB_WPATH, path, fd.cFileName)) continue;
        (*entries)++;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            total += sb_path_size_rec(buf, entries, deadline, depth + 1u);
        } else {
            ULARGE_INTEGER u;
            u.LowPart = fd.nFileSizeLow;
            u.HighPart = fd.nFileSizeHigh;
            total += u.QuadPart;
        }
    } while (FindNextFile(h, &fd));
    FindClose(h);
    return total;
}

static uint64_t sb_path_size(const wchar_t *path) {
    uint32_t entries = 0;
    ULONGLONG deadline = GetTickCount64() + 120u;
    if (sb_path_isdir_w(path)) return sb_path_size_rec(path, &entries, deadline, 0u);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER u;
    u.LowPart = fad.nFileSizeLow;
    u.HighPart = fad.nFileSizeHigh;
    return u.QuadPart;
}

static void sb_uninst_display_path(const wchar_t *full, wchar_t *out, size_t cap) {
    wchar_t home[SB_WPATH];
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, SB_WPATH);
    if (n > 0u && n < SB_WPATH && sb_path_prefix_i(full, home)) {
        sb_copy_w(out, cap, L"~");
        size_t cur = 1;
        sb_copy_w(out + cur, cap - cur, full + n);
        return;
    }
    sb_copy_w(out, cap, full);
}

typedef struct {
    bool have;
    SbUninstEntry entry;
} SbUninstBest;

typedef struct {
    uint64_t host;
    wchar_t *app;
} SbUninstScanJob;

static void sb_uninstall_scan_work(uint64_t host, wchar_t *app) {
    SbCom com;
    sb_com_enter(&com);

    wchar_t app_name[SB_WNAME];
    wchar_t app_exe[SB_WPATH];
    wchar_t app_dir[SB_WPATH];
    app_exe[0] = 0;
    app_dir[0] = 0;
    sb_stem_w(app, app_name, SB_WNAME);

    if (sb_ends_i(app, L".lnk") && sb_path_exists_w(app)) {
        SbLink link;
        if (sb_resolve_lnk(app, &link) && link.target[0] &&
            !sb_contains_i(link.target, L"\\Windows\\Installer\\")) {
            sb_copy_w(app_exe, SB_WPATH, link.target);
        }
    } else if (sb_path_isdir_w(app)) {
        sb_copy_w(app_dir, SB_WPATH, app);
        sb_stem_w(app, app_name, SB_WNAME);
    } else if (sb_path_exists_w(app)) {
        sb_copy_w(app_exe, SB_WPATH, app);
    }
    if (app_exe[0]) sb_stem_w(app_exe, app_name, SB_WNAME);

    bool is_store = sb_looks_like_aumid(app);

    SbUninstEntry *entries = NULL;
    size_t nentries = 0;
    if (!is_store) nentries = sb_uninst_collect(&entries);

    SbUninstBest best;
    memset(&best, 0, sizeof(best));
    int best_score = 0;
    for (size_t i = 0; i < nentries; i++) {
        int score = sb_uninst_match_score(&entries[i], app_exe[0] ? app_exe : NULL, app_name, app_dir[0] ? app_dir : NULL);
        if (score > best_score) { best_score = score; best.entry = entries[i]; best.have = true; }
    }

    wchar_t running_name[SB_WNAME];
    sb_copy_w(running_name, SB_WNAME, app_exe[0] ? sb_base_w(app_exe) : app_name);
    bool running = false;
    {
        SbProc *procs = NULL;
        size_t np = sb_proc_snapshot(&procs, false);
        for (size_t i = 0; i < np; i++) {
            if (_wcsicmp(sb_base_w(procs[i].exe), running_name) == 0) { running = true; break; }
        }
        free(procs);
    }

    wchar_t meta_name[SB_WNAME];
    sb_copy_w(meta_name, SB_WNAME, best.have ? best.entry.display_name : app_name);
    if (!meta_name[0]) sb_copy_w(meta_name, SB_WNAME, app_name);

    SbU8 out;
    memset(&out, 0, sizeof(out));
    sb_u8_cstr(&out, "UNINSTALL_SCAN_V1\nMETA\t");
    sb_u8_wide(&out, meta_name); sb_u8_ch(&out, '\t');
    if (best.have) {
        sb_u8_wide(&out, best.entry.hive);
        sb_u8_ch(&out, '\\');
        sb_u8_wide(&out, best.entry.key);
    } else if (is_store) {
        sb_u8_wide(&out, app);
    }
    sb_u8_ch(&out, '\t');
    sb_u8_wide(&out, app);
    sb_u8_ch(&out, '\t');
    sb_u8_u64(&out, running ? 1u : 0u);
    sb_u8_ch(&out, '\n');

    size_t items = 0;
    if (best.have && (best.entry.uninstall[0] || best.entry.quiet_uninstall[0])) {
        sb_u8_cstr(&out, "ITEM\tUninstaller\t");
        sb_u8_u64(&out, best.entry.estimated_kb * 1024ull);
        sb_u8_ch(&out, '\t');
        sb_u8_wide(&out, L"Run ");
        sb_u8_wide(&out, best.entry.display_name);
        if (best.entry.display_version[0]) {
            sb_u8_wide(&out, L" ");
            sb_u8_wide(&out, best.entry.display_version);
        }
        sb_u8_cstr(&out, " uninstaller");
        sb_u8_ch(&out, '\t');
        sb_u8_cstr(&out, "uninstall:");
        sb_u8_wide(&out, best.entry.hive);
        sb_u8_ch(&out, '\\');
        sb_u8_wide(&out, best.entry.key);
        sb_u8_ch(&out, '\n');
        items++;
    } else if (best.have && best.entry.install_location[0] && sb_under_home(best.entry.install_location)) {
        uint64_t sz = sb_path_size(best.entry.install_location);
        sb_u8_cstr(&out, "ITEM\tApplication\t");
        sb_u8_u64(&out, sz); sb_u8_ch(&out, '\t');
        sb_u8_wide(&out, best.entry.install_location); sb_u8_ch(&out, '\t');
        sb_u8_wide(&out, best.entry.install_location); sb_u8_ch(&out, '\n');
        items++;
    } else if (!best.have && is_store) {
        // Store apps are removed through Settings; offer that entry point without pretending to trash files.
        sb_u8_cstr(&out, "ITEM\tStore App\t0\tOpen Settings > Apps > Installed apps\tms-settings:appsfeatures\n");
        items++;
    } else {
        const wchar_t *target = app_exe[0] ? app_exe : app;
        if (sb_path_exists_w(target) && (sb_under_home(target) || sb_ends_i(target, L".lnk"))) {
            uint64_t sz = sb_path_size(target);
            sb_u8_cstr(&out, "ITEM\tApplication\t");
            sb_u8_u64(&out, sz); sb_u8_ch(&out, '\t');
            sb_u8_wide(&out, target); sb_u8_ch(&out, '\t');
            sb_u8_wide(&out, target); sb_u8_ch(&out, '\n');
            items++;
        }
    }

    // Allowlisted user data roots: %LOCALAPPDATA%, %APPDATA%, %PROGRAMDATA%, matched by display
    // name, exe stem, or <publisher>\<name> (Chrome-style vendor folders).
    static const wchar_t *env_roots[3] = { L"LOCALAPPDATA", L"APPDATA", L"PROGRAMDATA" };
    static const wchar_t *labels[3] = { L"Local AppData", L"Roaming AppData", L"ProgramData" };
    wchar_t added[32][SB_WPATH];
    size_t nadded = 0;
    const wchar_t *name_cands[2] = { meta_name, app_name };
    for (size_t r = 0; r < 3u; r++) {
        wchar_t root[SB_WPATH];
        DWORD rn = GetEnvironmentVariableW(env_roots[r], root, SB_WPATH);
        if (rn == 0u || rn >= SB_WPATH) continue;
        for (size_t c = 0; c < 2u && items < SB_UNINSTALL_MAX_ITEMS; c++) {
            if (!name_cands[c][0] || (c == 1u && _wcsicmp(name_cands[c], meta_name) == 0)) continue;
            wchar_t cand[SB_WPATH];
            if (!sb_join_child_dir_w(cand, SB_WPATH, root, name_cands[c])) continue;
            bool dup = false;
            for (size_t a = 0; a < nadded; a++) if (_wcsicmp(added[a], cand) == 0) { dup = true; break; }
            if (dup) continue;
            if (nadded < 32u) sb_copy_w(added[nadded++], SB_WPATH, cand);
            uint64_t sz = sb_path_size(cand);
            wchar_t disp[SB_WPATH];
            sb_uninst_display_path(cand, disp, SB_WPATH);
            sb_u8_cstr(&out, "ITEM\t");
            sb_u8_wide(&out, labels[r]); sb_u8_ch(&out, '\t');
            sb_u8_u64(&out, sz); sb_u8_ch(&out, '\t');
            sb_u8_wide(&out, disp); sb_u8_ch(&out, '\t');
            sb_u8_wide(&out, cand); sb_u8_ch(&out, '\n');
            items++;
        }
        if (best.have && best.entry.publisher[0] && items < SB_UNINSTALL_MAX_ITEMS) {
            wchar_t pubdir[SB_WPATH];
            if (!sb_join_child_dir_w(pubdir, SB_WPATH, root, best.entry.publisher)) continue;
            for (size_t c = 0; c < 2u && items < SB_UNINSTALL_MAX_ITEMS; c++) {
                if (!name_cands[c][0] || (c == 1u && _wcsicmp(name_cands[c], meta_name) == 0)) continue;
                wchar_t cand2[SB_WPATH];
                if (!sb_join_child_dir_w(cand2, SB_WPATH, pubdir, name_cands[c])) continue;
                bool dup = false;
                for (size_t a = 0; a < nadded; a++) if (_wcsicmp(added[a], cand2) == 0) { dup = true; break; }
                if (dup) continue;
                if (nadded < 32u) sb_copy_w(added[nadded++], SB_WPATH, cand2);
                uint64_t sz = sb_path_size(cand2);
                wchar_t disp[SB_WPATH];
                sb_uninst_display_path(cand2, disp, SB_WPATH);
                sb_u8_cstr(&out, "ITEM\t");
                sb_u8_wide(&out, labels[r]); sb_u8_ch(&out, '\t');
                sb_u8_u64(&out, sz); sb_u8_ch(&out, '\t');
                sb_u8_wide(&out, disp); sb_u8_ch(&out, '\t');
                sb_u8_wide(&out, cand2); sb_u8_ch(&out, '\n');
                items++;
            }
        }
    }

    sb_u8_ch(&out, '\0');
    sb_slot_store((const char *)out.p);
    free(out.p);
    free(entries);
    if (host != 0u) (void)blood_ui_post_event(host, SB_EV_MENU, 0u, SB_MENU_UNINSTALL_SCAN_READY, 0);
    sb_com_leave(&com);
}

static DWORD WINAPI sb_uninstall_scan_thread(LPVOID lp) {
    SbUninstScanJob *job = (SbUninstScanJob *)lp;
    if (job) {
        sb_uninstall_scan_work(job->host, job->app);
        free(job->app);
        free(job);
    }
    return 0u;
}

uint64_t switchblade_mac_uninstall_scan(uint64_t host, const uint8_t *app_path, uint64_t app_path_len) {
    if (!sb_valid_utf8_arg(app_path, app_path_len, 2048u)) return 0u;
    wchar_t *w = sb_wide_alloc(app_path, app_path_len);
    if (!w) return 0u;
    sb_normalize_slashes(w);
    if (sb_contains_i(w, L"switchblade")) { free(w); return 0u; }
    SbUninstScanJob *job = (SbUninstScanJob *)calloc(1, sizeof(SbUninstScanJob));
    if (!job) { free(w); return 0u; }
    job->host = host;
    job->app = w;
    HANDLE th = CreateThread(NULL, 0, sb_uninstall_scan_thread, job, 0, NULL);
    if (!th) { free(job->app); free(job); return 0u; }
    CloseHandle(th);
    return 1u;
}

uint64_t switchblade_mac_uninstall_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return sb_slot_read(buf, cap);
}

static bool sb_reg_split(const wchar_t *full, HKEY *root, const wchar_t **sub) {
    if (_wcsnicmp(full, L"HKLM\\", 5) == 0) { *root = HKEY_LOCAL_MACHINE; *sub = full + 5; return true; }
    if (_wcsnicmp(full, L"HKCU\\", 5) == 0) { *root = HKEY_CURRENT_USER; *sub = full + 5; return true; }
    return false;
}

static bool sb_resolve_bare_sys_exe(const wchar_t *token, wchar_t *out, size_t cap) {
    if (!token || !token[0] || wcschr(token, L'\\') || wcschr(token, L'/') || wcschr(token, L':')) return false;
    wchar_t name[SB_WNAME];
    sb_copy_w(name, SB_WNAME, token);
    if (!sb_ends_i(name, L".exe")) {
        size_t nl = wcslen(name);
        if (nl + 5u > SB_WNAME) return false;
        sb_copy_w(name + nl, SB_WNAME - nl, L".exe");
    }
    wchar_t dir[MAX_PATH];
    UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    if (n > 0u && n < MAX_PATH && sb_join_w(out, cap, dir, name) &&
        sb_path_exists_w(out) && !sb_path_isdir_w(out)) return true;
    n = GetWindowsDirectoryW(dir, MAX_PATH);
    if (n > 0u && n < MAX_PATH && sb_join_w(out, cap, dir, name) &&
        sb_path_exists_w(out) && !sb_path_isdir_w(out)) return true;
    return false;
}

// Safely split a registry UninstallString into an explicit existing executable path and its
// parameters. For unquoted paths with spaces, probe the LONGEST existing .exe prefix at a
// whitespace boundary (never appending .exe to a shorter segment such as C:\Program.exe).
static bool sb_split_uninstall_cmd(
    const wchar_t *cmd, wchar_t *exe_out, size_t exe_cap, wchar_t *params_out, size_t params_cap
) {
    if (exe_out && exe_cap) exe_out[0] = 0;
    if (params_out && params_cap) params_out[0] = 0;
    if (!cmd || !exe_out || exe_cap < 2u || !params_out || params_cap < 2u) return false;
    const wchar_t *r = cmd;
    while (*r == L' ' || *r == L'\t') r++;
    if (!*r) return false;

    if (*r == L'"') {
        r++;
        const wchar_t *end = wcschr(r, L'"');
        if (!end || end == r) return false;
        size_t el = (size_t)(end - r);
        if (el >= exe_cap) return false;
        wchar_t cand[SB_WPATH];
        if (el >= SB_WPATH) return false;
        memcpy(cand, r, el * sizeof(wchar_t));
        cand[el] = 0;
        sb_trim_w(cand);
        sb_normalize_slashes(cand);
        if (sb_is_drive_abs_w(cand) || (cand[0] == L'\\' && cand[1] == L'\\')) {
            if (!sb_ends_i(cand, L".exe") || !sb_path_exists_w(cand) || sb_path_isdir_w(cand)) return false;
            sb_copy_w(exe_out, exe_cap, cand);
        } else if (!sb_resolve_bare_sys_exe(cand, exe_out, exe_cap)) {
            return false;
        }
        const wchar_t *rest = end + 1;
        while (*rest == L' ' || *rest == L'\t') rest++;
        sb_copy_w(params_out, params_cap, rest);
        return true;
    }

    // Bare system binary such as "MsiExec.exe /X{GUID}" or "rundll32.exe ...".
    size_t tok_len = 0u;
    while (r[tok_len] && r[tok_len] != L' ' && r[tok_len] != L'\t') tok_len++;
    bool has_path_sep = false;
    for (size_t i = 0; i < tok_len; i++) {
        if (r[i] == L'\\' || r[i] == L'/' || r[i] == L':') { has_path_sep = true; break; }
    }
    if (!has_path_sep) {
        wchar_t tok[SB_WNAME];
        if (tok_len == 0u || tok_len >= SB_WNAME) return false;
        memcpy(tok, r, tok_len * sizeof(wchar_t));
        tok[tok_len] = 0;
        if (!sb_resolve_bare_sys_exe(tok, exe_out, exe_cap)) return false;
        const wchar_t *rest = r + tok_len;
        while (*rest == L' ' || *rest == L'\t') rest++;
        sb_copy_w(params_out, params_cap, rest);
        return true;
    }

    // Unquoted path: scan backwards from end-of-string for the longest existing .exe prefix.
    size_t total = wcslen(r);
    while (total > 0u && (r[total - 1u] == L' ' || r[total - 1u] == L'\t')) total--;
    for (size_t pos = total; pos > 0u; pos--) {
        if (pos < total && r[pos] != L' ' && r[pos] != L'\t') continue;
        if (r[pos - 1u] == L' ' || r[pos - 1u] == L'\t') continue;
        if (pos >= SB_WPATH || pos >= exe_cap) continue;
        wchar_t cand[SB_WPATH];
        memcpy(cand, r, pos * sizeof(wchar_t));
        cand[pos] = 0;
        sb_normalize_slashes(cand);
        if (!sb_is_drive_abs_w(cand) && !(cand[0] == L'\\' && cand[1] == L'\\')) continue;
        if (!sb_ends_i(cand, L".exe")) continue;
        if (sb_path_exists_w(cand) && !sb_path_isdir_w(cand)) {
            sb_copy_w(exe_out, exe_cap, cand);
            const wchar_t *rest = r + pos;
            while (*rest == L' ' || *rest == L'\t') rest++;
            sb_copy_w(params_out, params_cap, rest);
            return true;
        }
    }
    return false;
}

static bool sb_run_command(const wchar_t *cmd) {
    wchar_t exe[SB_WPATH];
    wchar_t params[SB_WCMD];
    if (!sb_split_uninstall_cmd(cmd, exe, SB_WPATH, params, SB_WCMD)) return false;

    wchar_t dir[SB_WPATH] = {0};
    if (sb_is_drive_abs_w(exe)) sb_parent_dir_for_exec_w(exe, dir, SB_WPATH);

    size_t qcap = wcslen(exe) + wcslen(params) + 8u;
    wchar_t *cmdline = (wchar_t *)malloc(qcap * sizeof(wchar_t));
    if (!cmdline) return false;
    if (!sb_quote_arg_w(cmdline, qcap, exe)) { free(cmdline); return false; }
    if (params[0]) {
        size_t cur = wcslen(cmdline);
        cmdline[cur++] = L' ';
        sb_copy_w(cmdline + cur, qcap - cur, params);
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(exe, cmdline, NULL, NULL, FALSE, 0, NULL, dir[0] ? dir : NULL, &si, &pi);
    DWORD err = ok ? 0u : GetLastError();
    free(cmdline);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    if (err == ERROR_ELEVATION_REQUIRED) {
        return sb_shell_exec_ex(exe, params[0] ? params : NULL, NULL, dir[0] ? dir : NULL, true, true);
    }
    return false;
}

static bool sb_pack_fileop_from(const wchar_t *item, wchar_t from[SB_WPATH + 2u]) {
    if (!item) return false;
    size_t n = wcslen(item);
    if (n == 0u || n >= SB_WPATH) return false;
    memcpy(from, item, n * sizeof(wchar_t));
    from[n] = 0;
    from[n + 1u] = 0;
    return true;
}

static uint64_t sb_uninstall_do_one(const wchar_t *item, wchar_t *first_err, size_t err_cap, bool *failed) {
    if (!item || !item[0]) return 0u;
    if (_wcsnicmp(item, L"uninstall:", 10) == 0) {
        HKEY root = NULL;
        const wchar_t *sub = NULL;
        if (!sb_reg_split(item + 10, &root, &sub)) { *failed = true; return 0u; }
        HKEY hk = NULL;
        if (RegOpenKeyExW(root, sub, 0, KEY_READ, &hk) != ERROR_SUCCESS || !hk) { *failed = true; return 0u; }
        wchar_t cmd[SB_WCMD];
        if (!sb_reg_sz(hk, L"UninstallString", cmd, SB_WCMD)) sb_reg_sz(hk, L"QuietUninstallString", cmd, SB_WCMD);
        uint64_t kb = (uint64_t)sb_reg_dw(hk, L"EstimatedSize");
        RegCloseKey(hk);
        if (!cmd[0] || !sb_run_command(cmd)) {
            *failed = true;
            if (!first_err[0]) sb_copy_w(first_err, err_cap, L"Couldn't start the uninstaller");
            return 0u;
        }
        return kb * 1024ull;
    }
    if (_wcsnicmp(item, L"ms-settings:", 12) == 0) {
        if (!sb_shell_exec_ex(item, NULL, L"open", NULL, false, true)) { *failed = true; return 0u; }
        return 0u;
    }
    if (wcslen(item) >= SB_WPATH) { *failed = true; return 0u; }
    wchar_t norm[SB_WPATH];
    sb_copy_w(norm, SB_WPATH, item);
    sb_normalize_slashes(norm);
    wchar_t from[SB_WPATH + 2u];
    if (!sb_pack_fileop_from(norm, from) || !sb_path_exists_w(norm)) { *failed = true; return 0u; }
    uint64_t sz = sb_path_size(norm);
    SHFILEOPSTRUCTW op;
    memset(&op, 0, sizeof(op));
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_ALLOWUNDO | FOF_NO_UI;
    int rc = SHFileOperationW(&op);
    if (rc != 0 || op.fAnyOperationsAborted) {
        *failed = true;
        if (!first_err[0]) {
            if (rc == 0 && op.fAnyOperationsAborted) {
                sb_copy_w(first_err, err_cap, L"Recycle Bin operation was aborted");
            } else {
                wchar_t msg[128];
                swprintf(msg, 128, L"Recycle Bin refused (code %d)", rc);
                sb_copy_w(first_err, err_cap, msg);
            }
        }
        return 0u;
    }
    return sz;
}

typedef struct {
    uint64_t host;
    wchar_t *payload;
} SbUninstExecJob;

static void sb_uninstall_exec_work(uint64_t host, wchar_t *payload) {
    SbCom com;
    sb_com_enter(&com);
    uint64_t trashed = 0, failed = 0, freed = 0;
    wchar_t first_err[SB_WNAME];
    first_err[0] = 0;
    wchar_t *line = payload;
    while (line && *line) {
        wchar_t *nl = wcschr(line, L'\n');
        if (nl) *nl = 0;
        while (*line == L' ' || *line == L'\t' || *line == L'\r') line++;
        size_t ll = wcslen(line);
        while (ll > 0u && (line[ll - 1u] == L' ' || line[ll - 1u] == L'\t' || line[ll - 1u] == L'\r')) line[--ll] = 0;
        if (line[0]) {
            bool one_failed = false;
            uint64_t freed_one = sb_uninstall_do_one(line, first_err, SB_WNAME, &one_failed);
            if (one_failed) failed++;
            else { trashed++; freed += freed_one; }
            if (trashed >= SB_UNINSTALL_MAX_ITEMS) break;
        }
        if (!nl) break;
        line = nl + 1;
    }

    SbU8 out;
    memset(&out, 0, sizeof(out));
    sb_u8_cstr(&out, "UNINSTALL_DONE_V1\nDONE\t");
    sb_u8_u64(&out, trashed); sb_u8_ch(&out, '\t');
    sb_u8_u64(&out, failed); sb_u8_ch(&out, '\t');
    sb_u8_u64(&out, freed); sb_u8_ch(&out, '\t');
    sb_u8_wide(&out, first_err);
    sb_u8_ch(&out, '\n');
    sb_u8_ch(&out, '\0');
    sb_slot_store((const char *)out.p);
    free(out.p);
    if (host != 0u) (void)blood_ui_post_event(host, SB_EV_MENU, 0u, SB_MENU_UNINSTALL_DONE, 0);
    sb_com_leave(&com);
}

static DWORD WINAPI sb_uninstall_exec_thread(LPVOID lp) {
    SbUninstExecJob *job = (SbUninstExecJob *)lp;
    if (job) {
        sb_uninstall_exec_work(job->host, job->payload);
        free(job->payload);
        free(job);
    }
    return 0u;
}

uint64_t switchblade_mac_uninstall_exec(uint64_t host, const uint8_t *paths_tsv, uint64_t paths_len) {
    if (!paths_tsv || paths_len == 0u || paths_len > SB_UNINSTALL_CAP) return 0u;
    wchar_t *payload = sb_wide_alloc(paths_tsv, paths_len);
    if (!payload) return 0u;
    SbUninstExecJob *job = (SbUninstExecJob *)calloc(1, sizeof(SbUninstExecJob));
    if (!job) { free(payload); return 0u; }
    job->host = host;
    job->payload = payload;
    HANDLE th = CreateThread(NULL, 0, sb_uninstall_exec_thread, job, 0, NULL);
    if (!th) { free(job->payload); free(job); return 0u; }
    CloseHandle(th);
    return 1u;
}

#ifdef APPS_WIN_TEST_HOOKS
bool sb_apps_win_test_scheme_denied(const wchar_t *url) { return sb_scheme_denied(url); }
size_t sb_apps_win_test_wpath(void) { return (size_t)SB_WPATH; }
bool sb_apps_win_test_pack_fileop_from(const wchar_t *item) {
    wchar_t from[SB_WPATH + 2u];
    memset(from, 0x5A, sizeof(from));
    if (!sb_pack_fileop_from(item, from)) return false;
    size_t n = wcslen(item);
    return from[n] == 0 && from[n + 1u] == 0;
}
bool sb_apps_win_test_uninstall_rejects_overlong(const wchar_t *item) {
    if (!item || wcslen(item) < SB_WPATH) return false;
    wchar_t err[64] = {0};
    bool failed = false;
    return sb_uninstall_do_one(item, err, 64u, &failed) == 0u && failed;
}
void sb_apps_win_test_normalize_slashes(wchar_t *p) { sb_normalize_slashes(p); }
bool sb_apps_win_test_link_is_junk(const wchar_t *lnk, const wchar_t *target, const wchar_t *args) {
    return sb_link_is_junk(lnk, target, args);
}
bool sb_apps_win_test_squirrel_extract(const wchar_t *args, wchar_t *out, size_t cap) {
    return sb_squirrel_extract_exe(args, out, cap);
}
bool sb_apps_win_test_squirrel_resolve(const wchar_t *update_exe, const wchar_t *proc_exe, wchar_t *out, size_t cap) {
    return sb_squirrel_resolve_exe(update_exe, proc_exe, out, cap);
}
void sb_apps_win_test_compute_bid(
    const wchar_t *target, const wchar_t *args, const wchar_t *workdir,
    const wchar_t *aumid, wchar_t *out, size_t cap
) {
    sb_compute_bid_lc(target, args, workdir, aumid, out, cap);
}
bool sb_apps_win_test_is_game_url(const wchar_t *url) { return sb_game_url_launcher(url) != NULL; }
bool sb_apps_win_test_is_crisp_alt(const wchar_t *s, const wchar_t *title) { return sb_is_crisp_alt(s, title); }
bool sb_apps_win_test_is_generic_host(const wchar_t *exe) { return sb_is_generic_host_exe(exe); }
const wchar_t *sb_apps_win_test_match_sys_tool_title(const wchar_t *target, const wchar_t *args, const wchar_t *aumid) {
    const SbSysTool *t = sb_match_sys_tool(target, args, aumid);
    return t ? t->title : NULL;
}
bool sb_apps_win_test_is_protected_proc(const wchar_t *exe) { return sb_is_protected_process_name(exe); }
bool sb_apps_win_test_is_runas_allowed(const wchar_t *path) { return sb_is_runas_target_allowed(path); }
bool sb_apps_win_test_resolve_appsfolder_alias(
    const wchar_t *win_apps_dir, const wchar_t *target, wchar_t *out, size_t cap
) {
    return sb_resolve_appsfolder_runas_alias_in(win_apps_dir, target, out, cap);
}
bool sb_apps_win_test_split_uninstall_cmd(const wchar_t *cmd, wchar_t *exe, size_t ecap, wchar_t *params, size_t pcap) {
    return sb_split_uninstall_cmd(cmd, exe, ecap, params, pcap);
}
uint32_t sb_apps_win_test_cpu_delta(DWORD pid, uint64_t cur100, uint64_t wall100) {
    return sb_cpu_delta(pid, cur100, wall100);
}
size_t sb_apps_win_test_cpu_count(void) {
    AcquireSRWLockShared(&g_cpu_lock);
    size_t n = g_cpu_prev_n;
    ReleaseSRWLockShared(&g_cpu_lock);
    return n;
}
void sb_apps_win_test_hidden_add(HWND h) { sb_hidden_add(h); }
bool sb_apps_win_test_hidden_has(HWND h) { return sb_hidden_has(h); }
bool sb_apps_win_test_hidden_remove(HWND h) { return sb_hidden_remove(h); }
void sb_apps_win_test_hidden_clear_mem(void) {
    AcquireSRWLockExclusive(&g_hidden_lock);
    free(g_hidden_hwnds);
    g_hidden_hwnds = NULL;
    g_hidden_n = 0u;
    g_hidden_cap = 0u;
    ReleaseSRWLockExclusive(&g_hidden_lock);
}
size_t sb_apps_win_test_hidden_count(void) {
    sb_hidden_prune();
    AcquireSRWLockShared(&g_hidden_lock);
    size_t n = g_hidden_n;
    ReleaseSRWLockShared(&g_hidden_lock);
    return n;
}
int sb_apps_win_test_close_hwnd(HWND h) {
    DWORD pid = 0u;
    if (!h || !GetWindowThreadProcessId(h, &pid)) return 0;
    SbWinAct a = { pid, false, 0, 0 };
    (void)sb_close_win_cb(h, (LPARAM)&a);
    return a.acted;
}
int sb_apps_win_test_unhide_show_cmd(void) { return SB_UNHIDE_SHOW_CMD; }
bool sb_apps_win_test_assoc_key(const wchar_t *file, wchar_t *out, size_t cap, bool *is_dir) {
    return sb_assoc_key_w(file, out, cap, is_dir);
}
bool sb_apps_win_test_resolve_app_paths_exe(const wchar_t *raw, wchar_t *out, size_t cap) {
    return sb_resolve_app_paths_exe(raw, out, cap);
}
long sb_apps_win_test_proc_snapshot_calls(void) {
    return (long)InterlockedCompareExchange(&g_sb_proc_snapshot_calls, 0, 0);
}
bool sb_apps_win_test_query_proc_image(DWORD pid, wchar_t *exe, size_t exe_cap,
                                       wchar_t *aumid, size_t aumid_cap) {
    return sb_query_proc_image(pid, true, exe, exe_cap, aumid, aumid_cap);
}
size_t sb_apps_win_test_running_from_pids(const DWORD *pids, size_t npids,
                                          const DWORD *cab_pids, size_t ncab,
                                          SbProcQueryFn query, void *ctx,
                                          wchar_t *out_tsv, size_t out_cap) {
    SbRunScan scan;
    memset(&scan, 0, sizeof(scan));
    for (size_t i = 0; i < npids; i++) (void)sb_pidset_add(&scan.pids, pids[i]);
    for (size_t i = 0; i < ncab; i++) (void)sb_pidset_add(&scan.cabinet_pids, cab_pids[i]);
    SbRunSet run;
    sb_running_set_from_scan(&scan, query, ctx, &run);
    if (out_tsv && out_cap > 0u) {
        size_t pos = 0u;
        out_tsv[0] = 0;
        for (size_t i = 0; i < run.n && pos + 1u < out_cap; i++) {
            int w = swprintf(out_tsv + pos, out_cap - pos, L"%ls\t%ls\n",
                             run.v[i].path, run.v[i].aumid);
            if (w <= 0) break;
            pos += (size_t)w;
        }
    }
    size_t count = run.n;
    sb_runset_free(&run);
    free(scan.pids.pids);
    free(scan.cabinet_pids.pids);
    return count;
}
bool sb_apps_win_test_cat_cache_write(
    const wchar_t *cpath, uint64_t fp,
    const wchar_t *guard_target, bool guard_is_msi, bool guard_exists,
    const char *body_tsv
) {
    if (!cpath || !body_tsv) return false;
    SbScanSeen seen;
    memset(&seen, 0, sizeof(seen));
    seen.record_guards = true;
    if (guard_target && guard_target[0]) {
        sb_scan_record_guard(&seen, guard_target, guard_is_msi, guard_exists);
    }
    SbU8 body;
    memset(&body, 0, sizeof(body));
    sb_u8_cstr(&body, body_tsv);
    bool ok = !seen.guards_overflow && body.len > 0u;
    if (ok) sb_cat_cache_write(cpath, fp, &seen.guards, &body);
    free(body.p);
    sb_scan_seen_free(&seen);
    return ok;
}
bool sb_apps_win_test_cat_cache_read(
    const wchar_t *cpath, uint64_t want_fp, char *out, size_t out_cap, size_t *out_len
) {
    if (out_len) *out_len = 0u;
    if (out && out_cap > 0u) out[0] = 0;
    SbU8 b;
    memset(&b, 0, sizeof(b));
    bool ok = sb_cat_cache_read(cpath, want_fp, NULL, &b);
    if (ok) {
        if (out_len) *out_len = b.len;
        if (out && out_cap > 0u) {
            size_t n = b.len < out_cap - 1u ? b.len : out_cap - 1u;
            if (n > 0u && b.p) memcpy(out, b.p, n);
            out[n] = 0;
        }
    }
    free(b.p);
    return ok;
}
#endif
