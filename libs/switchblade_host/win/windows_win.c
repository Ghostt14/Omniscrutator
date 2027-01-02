// libs: dwmapi.lib user32.lib version.lib
// Windows window switcher (WINS_V1), monitor geometry and native window placement.
//
// Real symbols: switchblade_mac_windows_request / windows_read / windows_action,
// set_cmd_tab_switcher, and window_metrics_read / window_set_frame (WINFRAME_V1 display facts and
// frame placement for the Blood window planner). Every other symbol here is a strong override of
// stubs_win.c that reports unavailable (0 bytes / 0) so Blood shows its Unsupported state instead
// of inventing rows.
//
// ABI parity: signatures come from libs/switchblade_host/mac/switchblade_abi.h and the C symbol names
// stay switchblade_mac_* on every OS. Enumeration and window actions run on a CreateThread worker
// (never the UI thread) and publish the latest payload through an SRWLOCK-guarded last-wins slot
// with a non-destructive, row-aligned read, mirroring G2TsvSlot from the macOS shim.

#define WIN32_LEAN_AND_MEAN 1
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <appmodel.h>
#include <dwmapi.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "switchblade_abi.h"
#include "windows_win_core.h"
#include "windows_win_seq.h"

// libs/ui/win/shell_win.c (the Windows WindowHost): queues a HostEvent for the Blood event loop.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern void *ui_win_hwnd_for_host(uint64_t host);
// libs/switchblade_host/win/panel_win.c: prevents the next panel hide from restoring the old window.
extern void switchblade_win_suppress_focus_restore(void);
HWND switchblade_win_previous_window(void);

#define WINS_MAX_BYTES       (128u * 1024u)
#define WINS_MAX_ROWS        256u
#define WINS_FLAG_ON_SCREEN  1u
#define WINS_FLAG_MINIMIZED  2u
#define WINS_FLAG_FRONTMOST  4u
#define WINS_FLAG_HIDDEN_APP 8u

// The most bytes one WINS_V1 row can occupy (all four fields worst-case UTF-8 plus separators).
#define WINS_ROW_BUDGET      4096u

// ---------------------------------------------------------------------------------------------
// Last-wins TSV slot (non-destructive read, row-aligned + UTF-8-floored on read).
// ---------------------------------------------------------------------------------------------

static SRWLOCK     g_wins_lock = SRWLOCK_INIT;
static char        g_wins_buf[WINS_MAX_BYTES];
static size_t      g_wins_len = 0u;
static WmScanState g_wins_scan;

static size_t win_utf8_floor(const char *bytes, size_t len, size_t max_len) {
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0 && (((unsigned char)bytes[n]) & 0xC0u) == 0x80u) n--;
    return n;
}

static size_t win_utf8_floor_rows(const char *bytes, size_t len, size_t max_len) {
    size_t n = win_utf8_floor(bytes, len, max_len);
    if (n < len) {
        size_t nl = n;
        while (nl > 0 && bytes[nl - 1u] != '\n') nl--;
        if (nl > 0) n = nl;
    }
    return n;
}

static int win_host_is_live(uint64_t host) {
    if (host == 0u) return 0;
    HWND hwnd = (HWND)ui_win_hwnd_for_host(host);
    return (hwnd != NULL && IsWindow(hwnd)) ? 1 : 0;
}

static int win_slot_is_current(uint64_t seq) {
    AcquireSRWLockShared(&g_wins_lock);
    int cur = wm_scan_seq_is_current(g_wins_scan.seq, seq);
    ReleaseSRWLockShared(&g_wins_lock);
    return cur;
}

static int win_slot_finish(uint64_t seq, const char *payload, size_t len) {
    AcquireSRWLockExclusive(&g_wins_lock);
    int notify = wm_scan_slot_finish(&g_wins_scan, seq, g_wins_buf, sizeof(g_wins_buf),
                                     &g_wins_len, payload, len);
    ReleaseSRWLockExclusive(&g_wins_lock);
    return notify;
}

// ---------------------------------------------------------------------------------------------
// Small wide-string / TSV helpers. Fields become one NUL-terminated UTF-8 TSV cell: C0 controls
// (including tab and line breaks) become spaces and the value is cut on a code-point boundary.
// ---------------------------------------------------------------------------------------------

static void win_wcopy(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!src) return;
    size_t n = wcslen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n * sizeof(wchar_t));
    dst[n] = 0;
}

static void win_trim(wchar_t *s) {
    if (!s) return;
    size_t n = wcslen(s);
    while (n > 0u) {
        wchar_t c = s[n - 1u];
        if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n') break;
        s[--n] = 0;
    }
    size_t lead = 0u;
    while (s[lead] == L' ' || s[lead] == L'\t') lead++;
    if (lead > 0u) memmove(s, s + lead, (n + 1u - lead) * sizeof(wchar_t));
}

static void win_stem(const wchar_t *path, wchar_t *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    if (!path || !path[0]) return;
    const wchar_t *base = path;
    for (const wchar_t *p = path; *p; p++) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    win_wcopy(out, cap, base);
    wchar_t *dot = wcsrchr(out, L'.');
    if (dot && dot != out) *dot = 0;
}

static void win_tsv_field(const wchar_t *src, char *dst, size_t cap) {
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
    if (n > max) n = win_utf8_floor(tmp, n, max);
    for (size_t i = 0u; i < n; i++) {
        unsigned char c = (unsigned char)tmp[i];
        dst[i] = (c < 0x20u || c == 0x7Fu) ? ' ' : (char)c;
    }
    dst[n] = 0;
}

// ---------------------------------------------------------------------------------------------
// Window enumeration (Alt-Tab-like filter)
// ---------------------------------------------------------------------------------------------

typedef struct {
    HWND     hwnd;
    DWORD    pid;
    uint32_t flags;
    wchar_t  exe[1024];
    wchar_t  app[128];
    wchar_t  bundle[256];
    wchar_t  title[256];
} WinEntry;

typedef struct {
    WinEntry *rows;
    size_t    n;
    size_t    cap;
    DWORD     self_pid;
} WinEnumCtx;

static BOOL CALLBACK win_core_child_cb(HWND hwnd, LPARAM lp) {
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
        *(HWND *)lp = hwnd;
        return FALSE;
    }
    return TRUE;
}

// UWP windows are hosted by ApplicationFrameHost.exe; the real app owns the CoreWindow child.
static HWND win_core_child(HWND frame) {
    HWND found = NULL;
    EnumChildWindows(frame, win_core_child_cb, (LPARAM)&found);
    return found;
}

static SRWLOCK g_frame_cache_lock = SRWLOCK_INIT;
static WmAppFrameCache g_frame_cache;

static void win_remember_app_frame(HWND hwnd, DWORD frame_pid, DWORD core_pid) {
    if (!hwnd || frame_pid == 0u || core_pid == 0u || core_pid == frame_pid) return;
    AcquireSRWLockExclusive(&g_frame_cache_lock);
    wm_app_frame_cache_put(&g_frame_cache, (uint64_t)(uintptr_t)hwnd,
                           (uint32_t)frame_pid, (uint32_t)core_pid);
    ReleaseSRWLockExclusive(&g_frame_cache_lock);
}

static uint32_t win_recall_app_frame(HWND hwnd, DWORD frame_pid) {
    if (!hwnd || frame_pid == 0u) return 0u;
    AcquireSRWLockShared(&g_frame_cache_lock);
    uint32_t core = wm_app_frame_cache_get(&g_frame_cache, (uint64_t)(uintptr_t)hwnd,
                                           (uint32_t)frame_pid);
    ReleaseSRWLockShared(&g_frame_cache_lock);
    return core;
}

static void win_forget_app_frame(HWND hwnd) {
    if (!hwnd) return;
    AcquireSRWLockExclusive(&g_frame_cache_lock);
    wm_app_frame_cache_remove(&g_frame_cache, (uint64_t)(uintptr_t)hwnd);
    ReleaseSRWLockExclusive(&g_frame_cache_lock);
}

static DWORD win_effective_pid(HWND hwnd) {
    if (!hwnd) return 0u;
    DWORD pid = 0u;
    GetWindowThreadProcessId(hwnd, &pid);
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (_wcsicmp(cls, L"ApplicationFrameWindow") == 0) {
        HWND core = win_core_child(hwnd);
        if (core) {
            DWORD core_pid = 0u;
            GetWindowThreadProcessId(core, &core_pid);
            if (core_pid != 0u && core_pid != pid) {
                win_remember_app_frame(hwnd, pid, core_pid);
                pid = core_pid;
            }
        }
    }
    return pid;
}

DWORD switchblade_win_effective_pid(HWND hwnd) {
    return win_effective_pid(hwnd);
}

static int win_skip_class(const wchar_t *cls) {
    static const wchar_t *const skip[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
        L"$$$Secure UAP Dummy Window Class For Interim Dialog",
        L"MultitaskingViewFrame", L"ForegroundStaging", L"ApplicationManager_DesktopShellWindow",
        L"Windows.UI.Core.CoreWindow", L"SysShadow",
    };
    for (size_t i = 0u; i < sizeof(skip) / sizeof(skip[0]); i++) {
        if (_wcsicmp(cls, skip[i]) == 0) return 1;
    }
    return 0;
}

static int win_is_pure_toolwindow(HWND hwnd) {
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    return (ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0;
}

// Classic Windows Alt+Tab owner walk: start at GA_ROOTOWNER and follow GetLastActivePopup to the
// first visible non-toolwindow popup. Keeps a visible root owner if its last popup is hidden or a
// floating tool palette, and keeps a visible window owned by a hidden owner (Delphi/WinForms).
static HWND win_alt_tab_root(HWND hwnd) {
    if (!hwnd) return NULL;
    HWND walk = GetAncestor(hwnd, GA_ROOTOWNER);
    if (!walk) walk = hwnd;
    HWND last_visible = (IsWindowVisible(walk) && !win_is_pure_toolwindow(walk)) ? walk : NULL;
    for (int depth = 0; depth < 32; depth++) {
        HWND next = GetLastActivePopup(walk);
        if (!next || next == walk) break;
        walk = next;
        if (IsWindowVisible(walk) && !win_is_pure_toolwindow(walk)) {
            last_visible = walk;
            break;
        }
    }
    return last_visible;
}

static int win_is_alt_tab_root(HWND hwnd) {
    return hwnd != NULL && win_alt_tab_root(hwnd) == hwnd;
}

static int win_is_candidate(HWND hwnd, DWORD self_pid, DWORD *out_pid) {
    if (!IsWindowVisible(hwnd)) return 0;
    if (hwnd == GetDesktopWindow() || hwnd == GetShellWindow()) return 0;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) return 0;
    if ((ex & WS_EX_APPWINDOW) == 0 && !win_is_alt_tab_root(hwnd)) return 0;
    DWORD cloaked = 0u;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0u) return 0;
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (win_skip_class(cls)) return 0;
    int is_iconic = IsIconic(hwnd) != 0;
    DWORD pid = 0u;
    if (_wcsicmp(cls, L"ApplicationFrameWindow") == 0) {
        // Drop empty non-minimized ApplicationFrameWindow ghosts, but keep minimized Store frames
        // whose CoreWindow child Windows detaches while minimized (#1045).
        DWORD frame_pid = 0u;
        DWORD core_pid = 0u;
        GetWindowThreadProcessId(hwnd, &frame_pid);
        HWND core = win_core_child(hwnd);
        if (core) GetWindowThreadProcessId(core, &core_pid);
        win_remember_app_frame(hwnd, frame_pid, core_pid);
        pid = (DWORD)wm_resolve_app_frame_pid((uint32_t)frame_pid, (uint32_t)core_pid, is_iconic);
        if (pid == 0u) return 0;
    } else {
        GetWindowThreadProcessId(hwnd, &pid);
    }
    if (pid == 0u || pid == self_pid) return 0;
    if (!is_iconic) {
        RECT r;
        if (GetWindowRect(hwnd, &r) &&
            (r.right - r.left < 48 || r.bottom - r.top < 36)) return 0;
    }
    *out_pid = pid;
    return 1;
}

static int win_ends_i(const wchar_t *s, const wchar_t *suffix) {
    if (!s || !suffix) return 0;
    size_t sl = wcslen(s), fl = wcslen(suffix);
    return sl >= fl && _wcsicmp(s + sl - fl, suffix) == 0;
}

static int win_skip_exe(const wchar_t *exe) {
    if (!exe || !exe[0]) return 0;
    const wchar_t *base = exe;
    for (const wchar_t *p = exe; *p; p++) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    // UAC dummy/prompt host windows must not appear in the Window Switcher.
    return _wcsicmp(base, L"consent.exe") == 0;
}

#define WIN_NAME_CACHE_CAP 64u
typedef struct {
    wchar_t exe[512];
    wchar_t name[128];
} WinNameCacheEntry;

static SRWLOCK           g_name_cache_lock = SRWLOCK_INIT;
static WinNameCacheEntry g_name_cache[WIN_NAME_CACHE_CAP];
static size_t            g_name_cache_n = 0u;
static size_t            g_name_cache_next = 0u;

static int win_ver_name_ok(const wchar_t *s) {
    if (!s || !s[0]) return 0;
    size_t n = wcslen(s);
    if (n > 64u || win_ends_i(s, L".exe")) return 0;
    if (wcsstr(s, L"Operating System") != NULL) return 0;
    return 1;
}

// Resolve a friendly display name for a packaged/UWP executable (e.g. CalculatorApp -> Calculator,
// WindowsTerminal -> Windows Terminal) from its version resource, cached by exe path.
static int win_packaged_display_name(const wchar_t *exe, wchar_t *out, size_t cap) {
    if (!exe || !exe[0] || !out || cap == 0u) return 0;
    size_t elen = wcslen(exe);
    if (elen < 512u) {
        AcquireSRWLockShared(&g_name_cache_lock);
        for (size_t i = 0u; i < g_name_cache_n; i++) {
            if (_wcsicmp(g_name_cache[i].exe, exe) == 0) {
                int hit = g_name_cache[i].name[0] != 0;
                if (hit) win_wcopy(out, cap, g_name_cache[i].name);
                ReleaseSRWLockShared(&g_name_cache_lock);
                return hit;
            }
        }
        ReleaseSRWLockShared(&g_name_cache_lock);
    }

    wchar_t chosen[128] = {0};
    DWORD dummy = 0u;
    DWORD sz = GetFileVersionInfoSizeW(exe, &dummy);
    if (sz > 0u && sz <= (4u * 1024u * 1024u)) {
        void *block = malloc(sz);
        if (block) {
            if (GetFileVersionInfoW(exe, 0u, sz, block)) {
                struct { WORD lang; WORD cp; } *tr = NULL;
                UINT tr_len = 0u;
                if (VerQueryValueW(block, L"\\VarFileInfo\\Translation", (void **)&tr, &tr_len) &&
                    tr && tr_len >= sizeof(*tr)) {
                    wchar_t key[96], desc[128] = {0}, prod[128] = {0};
                    wchar_t *val = NULL;
                    UINT vlen = 0u;
                    swprintf(key, 96, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
                    if (VerQueryValueW(block, key, (void **)&val, &vlen) && val) {
                        win_wcopy(desc, sizeof(desc) / sizeof(desc[0]), val);
                        win_trim(desc);
                    }
                    val = NULL;
                    vlen = 0u;
                    swprintf(key, 96, L"\\StringFileInfo\\%04x%04x\\ProductName", tr->lang, tr->cp);
                    if (VerQueryValueW(block, key, (void **)&val, &vlen) && val) {
                        win_wcopy(prod, sizeof(prod) / sizeof(prod[0]), val);
                        win_trim(prod);
                    }
                    int desc_ok = win_ver_name_ok(desc);
                    int prod_ok = win_ver_name_ok(prod);
                    if (desc_ok && win_ends_i(desc, L" Host") && prod_ok && wcslen(prod) < wcslen(desc)) {
                        win_wcopy(chosen, sizeof(chosen) / sizeof(chosen[0]), prod);
                    } else if (desc_ok) {
                        win_wcopy(chosen, sizeof(chosen) / sizeof(chosen[0]), desc);
                    } else if (prod_ok) {
                        win_wcopy(chosen, sizeof(chosen) / sizeof(chosen[0]), prod);
                    }
                }
            }
            free(block);
        }
    }

    if (elen < 512u) {
        AcquireSRWLockExclusive(&g_name_cache_lock);
        size_t slot = g_name_cache_next;
        g_name_cache_next = (g_name_cache_next + 1u) % WIN_NAME_CACHE_CAP;
        if (g_name_cache_n < WIN_NAME_CACHE_CAP) g_name_cache_n++;
        win_wcopy(g_name_cache[slot].exe, sizeof(g_name_cache[slot].exe) / sizeof(wchar_t), exe);
        win_wcopy(g_name_cache[slot].name, sizeof(g_name_cache[slot].name) / sizeof(wchar_t), chosen);
        ReleaseSRWLockExclusive(&g_name_cache_lock);
    }
    if (!chosen[0]) return 0;
    win_wcopy(out, cap, chosen);
    return 1;
}

static void win_lookup_app(DWORD pid, WinEntry *e) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return;
    DWORD n = (DWORD)(sizeof(e->exe) / sizeof(e->exe[0]));
    if (!QueryFullProcessImageNameW(h, 0, e->exe, &n)) e->exe[0] = 0;
    UINT32 alen = (UINT32)(sizeof(e->bundle) / sizeof(e->bundle[0]));
    if (GetApplicationUserModelId(h, &alen, e->bundle) != ERROR_SUCCESS) e->bundle[0] = 0;
    CloseHandle(h);
    win_trim(e->exe);
    win_trim(e->bundle);
    win_stem(e->exe, e->app, sizeof(e->app) / sizeof(e->app[0]));
    if (_wcsicmp(e->app, L"ApplicationFrameHost") == 0 && e->title[0]) {
        win_wcopy(e->app, sizeof(e->app) / sizeof(e->app[0]), e->title);
    }
    if (e->bundle[0]) {
        wchar_t friendly[128] = {0};
        if (win_packaged_display_name(e->exe, friendly, sizeof(friendly) / sizeof(friendly[0]))) {
            win_wcopy(e->app, sizeof(e->app) / sizeof(e->app[0]), friendly);
        }
    } else {
        win_wcopy(e->bundle, sizeof(e->bundle) / sizeof(e->bundle[0]), e->app);
    }
}

static BOOL CALLBACK win_enum_cb(HWND hwnd, LPARAM lp) {
    WinEnumCtx *c = (WinEnumCtx *)lp;
    if (c->n >= c->cap) return FALSE;
    DWORD pid = 0u;
    if (!win_is_candidate(hwnd, c->self_pid, &pid)) return TRUE;
    WinEntry *e = &c->rows[c->n];
    memset(e, 0, sizeof(*e));
    e->hwnd = hwnd;
    e->pid = pid;
    // Cross-process GetWindowTextW reads the cached caption without sending WM_GETTEXT, so a hung
    // app cannot stall enumeration (self_pid windows are already excluded by win_is_candidate).
    (void)GetWindowTextW(hwnd, e->title, (int)(sizeof(e->title) / sizeof(e->title[0])));
    win_trim(e->title);
    if (!e->title[0]) return TRUE;
    win_lookup_app(pid, e);
    if (win_skip_exe(e->exe)) return TRUE;
    e->flags = IsIconic(hwnd) ? WINS_FLAG_MINIMIZED : WINS_FLAG_ON_SCREEN;
    c->n++;
    return TRUE;
}

static HWND win_resolve_enum_fg(HWND snap_fg, DWORD snap_fg_pid, DWORD self_pid) {
    DWORD snap_live_pid = 0u;
    if (snap_fg && IsWindow(snap_fg)) {
        (void)GetWindowThreadProcessId(snap_fg, &snap_live_pid);
    }
    HWND live_fg = GetForegroundWindow();
    DWORD live_pid = 0u;
    if (live_fg) (void)GetWindowThreadProcessId(live_fg, &live_pid);
    uint64_t picked = wm_pick_foreground_hwnd(
        (uint64_t)(uintptr_t)snap_fg, (uint32_t)snap_fg_pid, (uint32_t)snap_live_pid,
        (uint64_t)(uintptr_t)live_fg, (uint32_t)live_pid,
        0u, (uint32_t)self_pid);
    if (picked != 0u) return (HWND)(uintptr_t)picked;
    return switchblade_win_previous_window();
}

static size_t win_enum_rows(WinEntry *rows, size_t cap, HWND snap_fg, DWORD snap_fg_pid) {
    WinEnumCtx c;
    memset(&c, 0, sizeof(c));
    c.rows = rows;
    c.cap = cap;
    c.self_pid = GetCurrentProcessId();
    HWND fg = win_resolve_enum_fg(snap_fg, snap_fg_pid, c.self_pid);
    HWND fg_root = fg ? GetAncestor(fg, GA_ROOT) : NULL;
    if (!fg_root) fg_root = fg;
    HWND fg_alt_tab = fg_root ? win_alt_tab_root(fg_root) : NULL;
    HWND fg_owner = fg_root ? GetAncestor(fg_root, GA_ROOTOWNER) : NULL;
    EnumWindows(win_enum_cb, (LPARAM)&c);
    if (fg_root && c.n > 0u) {
        uint64_t wids[WINS_MAX_ROWS];
        size_t count = c.n < WINS_MAX_ROWS ? c.n : WINS_MAX_ROWS;
        for (size_t i = 0u; i < count; i++) {
            wids[i] = (uint64_t)(uintptr_t)rows[i].hwnd;
        }
        size_t hit = wm_match_foreground_row(
            wids, count,
            (uint64_t)(uintptr_t)fg_root,
            (uint64_t)(uintptr_t)fg_alt_tab,
            (uint64_t)(uintptr_t)fg_owner);
        if (hit < count) rows[hit].flags |= WINS_FLAG_FRONTMOST;
    }
    return c.n;
}

// ---------------------------------------------------------------------------------------------
// WINS_V1 encoding
// ---------------------------------------------------------------------------------------------

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} WinSb;

static void win_sb_add(WinSb *s, const char *text) {
    if (!s || !s->buf || !text) return;
    size_t n = strlen(text);
    if (s->len + n >= s->cap) n = (s->cap > s->len + 1u) ? s->cap - s->len - 1u : 0u;
    if (n > 0u) memcpy(s->buf + s->len, text, n);
    s->len += n;
    s->buf[s->len] = 0;
}

static void win_sb_u64(WinSb *s, uint64_t v) {
    char t[32];
    int n = snprintf(t, sizeof(t), "%llu", (unsigned long long)v);
    if (n > 0) win_sb_add(s, t);
}

static void win_sb_u32(WinSb *s, uint32_t v) {
    char t[16];
    int n = snprintf(t, sizeof(t), "%u", (unsigned)v);
    if (n > 0) win_sb_add(s, t);
}

static void win_encode_row(WinSb *s, const WinEntry *e, uint32_t rank) {
    char bundle[129];
    char app[129];
    char path[513];
    char title[257];
    win_tsv_field(e->bundle, bundle, sizeof(bundle));
    win_tsv_field(e->app, app, sizeof(app));
    win_tsv_field(e->exe, path, sizeof(path));
    win_tsv_field(e->title, title, sizeof(title));
    win_sb_add(s, "WIN\t");
    win_sb_u64(s, (uint64_t)(uintptr_t)e->hwnd);
    win_sb_add(s, "\t");
    win_sb_u64(s, (uint64_t)e->pid);
    win_sb_add(s, "\t");
    win_sb_add(s, bundle);
    win_sb_add(s, "\t");
    win_sb_add(s, app);
    win_sb_add(s, "\t");
    win_sb_add(s, path);
    win_sb_add(s, "\t");
    win_sb_add(s, title);
    win_sb_add(s, "\t");
    win_sb_u32(s, e->flags);
    win_sb_add(s, "\t");
    win_sb_u32(s, rank);
    win_sb_add(s, "\n");
}

// Pin the active non-minimized window to rank 0 (ahead of any unrelated WS_EX_TOPMOST window),
// then emit other non-minimized windows in EnumWindows' front-to-back z-order, then minimized
// windows in z-order. Always emits the header so a zero-window pass is still a valid payload and
// the app leaves its Loading state.
static size_t win_encode(const WinEntry *rows, size_t n, char *out, size_t out_cap) {
    if (!out || out_cap < 16u) return 0u;
    WinSb s;
    s.buf = out;
    s.cap = out_cap;
    s.len = 0u;
    out[0] = 0;
    win_sb_add(&s, "WINS_V1\n");
    uint32_t rank = 0u;
    for (int pass = 0; pass < 3; pass++) {
        for (size_t i = 0u; i < n && rank < WINS_MAX_ROWS; i++) {
            int frontmost = (rows[i].flags & WINS_FLAG_FRONTMOST) != 0u;
            int minimized = (rows[i].flags & WINS_FLAG_MINIMIZED) != 0u;
            if (wm_win_encode_pass(frontmost, minimized) != pass) continue;
            if (s.cap - s.len < WINS_ROW_BUDGET) return s.len;
            win_encode_row(&s, &rows[i], rank);
            rank++;
        }
    }
    return s.len;
}

// ---------------------------------------------------------------------------------------------
// Async enumeration
// ---------------------------------------------------------------------------------------------

typedef struct {
    uint64_t host;
    uint64_t seq;
    HWND     fg_hwnd;
    DWORD    fg_pid;
} WinRequest;

static void win_publish_snapshot_seq(uint64_t host, uint64_t seq, HWND snap_fg, DWORD snap_fg_pid) {
    if (!win_slot_is_current(seq)) return;
    WinEntry *rows = (WinEntry *)calloc(WINS_MAX_ROWS, sizeof(WinEntry));
    char *out = (char *)malloc(WINS_MAX_BYTES);
    size_t len = 0u;
    if (rows && out) {
        size_t n = win_enum_rows(rows, WINS_MAX_ROWS, snap_fg, snap_fg_pid);
        len = win_encode(rows, n, out, WINS_MAX_BYTES);
    }
    int notify = win_slot_finish(seq, (rows && out) ? out : NULL, len);
    free(out);
    free(rows);
    if (notify && host != 0u) {
        (void)blood_ui_post_event(host, (uint64_t)SWITCHBLADE_EV_MENU, 0u,
                                  (int64_t)SWITCHBLADE_MENU_WINDOWS_READY,
                                  (int64_t)wm_scan_seq_tag(seq));
    }
}

static void win_publish_snapshot(uint64_t host, HWND snap_fg, DWORD snap_fg_pid) {
    if (!win_host_is_live(host)) return;
    uint64_t fg_hwnd = (uint64_t)(uintptr_t)snap_fg;
    uint32_t fg_pid = (uint32_t)snap_fg_pid;
    AcquireSRWLockExclusive(&g_wins_lock);
    uint64_t seq = wm_scan_begin_mutation(&g_wins_scan, &fg_hwnd, &fg_pid);
    ReleaseSRWLockExclusive(&g_wins_lock);
    win_publish_snapshot_seq(host, seq, (HWND)(uintptr_t)fg_hwnd, (DWORD)fg_pid);
}

static DWORD WINAPI win_enum_thread(LPVOID param) {
    WinRequest *req = (WinRequest *)param;
    uint64_t host = req ? req->host : 0u;
    HWND fg_hwnd = req ? req->fg_hwnd : NULL;
    DWORD fg_pid = req ? req->fg_pid : 0u;
    uint64_t seq = req ? req->seq : 0u;
    free(req);
    win_publish_snapshot_seq(host, seq, fg_hwnd, fg_pid);
    return 0u;
}

uint64_t switchblade_mac_windows_request(uint64_t host) {
    if (!win_host_is_live(host)) return 0u;
    WinRequest *req = (WinRequest *)malloc(sizeof(WinRequest));
    if (!req) return 0u;
    // Snapshot the foreground window synchronously on the UI thread before app_present shows and
    // activates the panel; GetForegroundWindow() can return NULL or our panel once the worker runs.
    HWND fg_hwnd = GetForegroundWindow();
    DWORD fg_pid = 0u;
    if (fg_hwnd) (void)GetWindowThreadProcessId(fg_hwnd, &fg_pid);
    req->host = host;
    req->fg_hwnd = fg_hwnd;
    req->fg_pid = fg_pid;
    // Hold g_wins_lock across CreateThread so a failed spawn never invalidates the prior sequence,
    // and the worker's initial win_slot_is_current waits until the tentative sequence is published.
    AcquireSRWLockExclusive(&g_wins_lock);
    uint64_t seq = wm_scan_peek_next(&g_wins_scan);
    req->seq = seq;
    HANDLE t = CreateThread(NULL, 0u, win_enum_thread, req, 0u, NULL);
    if (t) {
        wm_scan_commit_request(&g_wins_scan, seq, (uint64_t)(uintptr_t)fg_hwnd, (uint32_t)fg_pid);
    }
    ReleaseSRWLockExclusive(&g_wins_lock);
    if (!t) {
        free(req);
        return 0u;
    }
    CloseHandle(t);
    return (uint64_t)wm_scan_seq_tag(seq);
}

uint64_t switchblade_mac_windows_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    uint64_t n = 0u;
    AcquireSRWLockShared(&g_wins_lock);
    if (g_wins_len > 0u) {
        size_t want = (g_wins_len > (size_t)cap) ? (size_t)cap : g_wins_len;
        size_t take = win_utf8_floor_rows(g_wins_buf, g_wins_len, want);
        if (take > 0u) {
            memcpy(buf, g_wins_buf, take);
            n = (uint64_t)take;
        }
    }
    ReleaseSRWLockShared(&g_wins_lock);
    return n;
}

// ---------------------------------------------------------------------------------------------
// Window actions (focus / close / minimize toggle / quit app), on a worker thread.
// ---------------------------------------------------------------------------------------------

#define WIN_CLOSE_POLL_MS    25u
#define WIN_CLOSE_POLL_STEPS 20u

typedef struct {
    uint64_t host;
    uint64_t wid;
    uint64_t pid;
    uint64_t op;
} WinAction;

static int win_apply_focus(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd) || IsHungAppWindow(hwnd)) return 0;
    DWORD target_pid = 0u;
    DWORD target_tid = GetWindowThreadProcessId(hwnd, &target_pid);
    if (target_pid != 0u) (void)AllowSetForegroundWindow(target_pid);
    DWORD eff_pid = win_effective_pid(hwnd);
    if (eff_pid != 0u && eff_pid != target_pid) (void)AllowSetForegroundWindow(eff_pid);
    // Restore a minimized window before handing it the foreground. Never call SetFocus on the
    // top-level HWND, which would clobber the target's focused child control.
    if (IsIconic(hwnd)) (void)ShowWindowAsync(hwnd, SW_RESTORE);
    if (SetForegroundWindow(hwnd)) return 1;
    HWND fg = GetForegroundWindow();
    DWORD fg_tid = (fg && !IsHungAppWindow(fg)) ? GetWindowThreadProcessId(fg, NULL) : 0u;
    DWORD self_tid = GetCurrentThreadId();
    BOOL attached_fg = FALSE;
    BOOL attached_target = FALSE;
    if (fg_tid != 0u && fg_tid != self_tid) attached_fg = AttachThreadInput(self_tid, fg_tid, TRUE);
    if (target_tid != 0u && target_tid != self_tid && target_tid != fg_tid && !IsHungAppWindow(hwnd)) {
        attached_target = AttachThreadInput(self_tid, target_tid, TRUE);
    }
    (void)BringWindowToTop(hwnd);
    BOOL ok = SetForegroundWindow(hwnd);
    if (attached_target) (void)AttachThreadInput(self_tid, target_tid, FALSE);
    if (attached_fg) (void)AttachThreadInput(self_tid, fg_tid, FALSE);
    if (!ok && !IsHungAppWindow(hwnd)) SwitchToThisWindow(hwnd, TRUE);
    return 1;
}

typedef struct {
    DWORD pid;
    HWND  found;
} WinFindCtx;

// True when `hwnd` is an ApplicationFrameWindow whose host frame process matches `pid` (the shared
// ApplicationFrameHost.exe PID reported for minimized Store apps whose CoreWindow is detached).
static int win_is_app_frame_owned_by(HWND hwnd, DWORD pid) {
    if (!hwnd || pid == 0u || !IsWindow(hwnd)) return 0;
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (_wcsicmp(cls, L"ApplicationFrameWindow") != 0) return 0;
    DWORD frame_pid = 0u;
    GetWindowThreadProcessId(hwnd, &frame_pid);
    return frame_pid == pid;
}

static BOOL CALLBACK win_find_cb(HWND hwnd, LPARAM lp) {
    WinFindCtx *f = (WinFindCtx *)lp;
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (win_effective_pid(hwnd) != f->pid) return TRUE;
    // Never redirect a stale minimized Store frame to an unrelated Store app sharing the host PID.
    if (win_is_app_frame_owned_by(hwnd, f->pid)) return TRUE;
    f->found = hwnd;
    return FALSE;
}

// True when `hwnd` is a live ApplicationFrameWindow matching `pid` across minimize/restore
// CoreWindow detach/reattach transitions (#1863).
static int win_app_frame_matches_pid(HWND hwnd, DWORD pid) {
    if (!hwnd || pid == 0u || !IsWindow(hwnd)) return 0;
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (_wcsicmp(cls, L"ApplicationFrameWindow") != 0) return 0;
    DWORD frame_pid = 0u;
    DWORD core_pid = 0u;
    GetWindowThreadProcessId(hwnd, &frame_pid);
    HWND core = win_core_child(hwnd);
    if (core) GetWindowThreadProcessId(core, &core_pid);
    if (core_pid != 0u && core_pid != frame_pid) {
        win_remember_app_frame(hwnd, frame_pid, core_pid);
    }
    int is_iconic = IsIconic(hwnd) != 0;
    uint32_t remembered = (is_iconic && (core_pid == 0u || core_pid == frame_pid))
        ? win_recall_app_frame(hwnd, frame_pid) : 0u;
    return wm_app_frame_matches_pid((uint32_t)pid, (uint32_t)frame_pid, (uint32_t)core_pid,
                                    is_iconic, remembered);
}

// Resolve a Switch Window target for `op`. Close and Minimize require the exact live (wid, pid)
// handle; only Focus may fall back to the process's first visible top-level window.
static HWND win_find_window_for_op(DWORD pid, uint64_t wid, uint64_t op) {
    HWND hwnd = (HWND)(uintptr_t)wid;
    int alive = (hwnd && IsWindow(hwnd)) ? 1 : 0;
    if (hwnd && !alive) win_forget_app_frame(hwnd);
    DWORD live_pid = alive ? win_effective_pid(hwnd) : 0u;
    if (alive && live_pid != pid && win_app_frame_matches_pid(hwnd, pid)) {
        // The Store frame was restored or minimized since the snapshot (CoreWindow attached/detached).
        live_pid = pid;
    }
    uint64_t exact = wm_resolve_action_target(op, wid, (uint32_t)pid, alive, (uint32_t)live_pid, 0u);
    if (exact != 0u) return (HWND)(uintptr_t)exact;
    if (!wm_action_allows_pid_fallback(op)) return NULL;
    WinFindCtx f;
    memset(&f, 0, sizeof(f));
    f.pid = pid;
    EnumWindows(win_find_cb, (LPARAM)&f);
    uint64_t picked = wm_resolve_action_target(op, wid, (uint32_t)pid, alive, (uint32_t)live_pid,
                                               (uint64_t)(uintptr_t)f.found);
    return (HWND)(uintptr_t)picked;
}

static int win_is_quit_target(HWND hwnd, DWORD pid) {
    if (!IsWindowVisible(hwnd)) return 0;
    if (win_effective_pid(hwnd) != pid) return 0;
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (win_skip_class(cls)) return 0;
    // Never broadcast Quit across minimized Store frames sharing ApplicationFrameHost.exe's PID;
    // win_action_run closes only the selected frame.
    if (_wcsicmp(cls, L"ApplicationFrameWindow") == 0) {
        DWORD frame_pid = 0u;
        GetWindowThreadProcessId(hwnd, &frame_pid);
        if (frame_pid == pid) return 0;
    }
    return 1;
}

typedef struct {
    DWORD pid;
    int   count;
} WinQuitCtx;

static BOOL CALLBACK win_quit_cb(HWND hwnd, LPARAM lp) {
    WinQuitCtx *q = (WinQuitCtx *)lp;
    if (!win_is_quit_target(hwnd, q->pid)) return TRUE;
    if (PostMessageW(hwnd, WM_CLOSE, 0u, 0)) q->count++;
    return TRUE;
}

static BOOL CALLBACK win_pid_open_cb(HWND hwnd, LPARAM lp) {
    WinQuitCtx *q = (WinQuitCtx *)lp;
    if (!win_is_quit_target(hwnd, q->pid)) return TRUE;
    q->count++;
    return FALSE;
}

static int win_window_still_open(HWND hwnd, DWORD pid) {
    return hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd) && win_effective_pid(hwnd) == pid;
}

static int win_pid_has_open_window(DWORD pid) {
    WinQuitCtx q = { pid, 0 };
    EnumWindows(win_pid_open_cb, (LPARAM)&q);
    return q.count > 0;
}

static void win_wait_window_gone(HWND hwnd, DWORD pid) {
    for (uint32_t i = 0u; i < WIN_CLOSE_POLL_STEPS; i++) {
        if (!win_window_still_open(hwnd, pid)) return;
        Sleep(WIN_CLOSE_POLL_MS);
    }
}

static void win_wait_pid_gone(DWORD pid) {
    for (uint32_t i = 0u; i < WIN_CLOSE_POLL_STEPS; i++) {
        if (!win_pid_has_open_window(pid)) return;
        Sleep(WIN_CLOSE_POLL_MS);
    }
}

static void win_action_run(WinAction *a) {
    DWORD pid = (DWORD)a->pid;
    if (a->op == SWITCHBLADE_WIN_OP_QUIT) {
        HWND target = (HWND)(uintptr_t)a->wid;
        if (win_is_app_frame_owned_by(target, pid)) {
            if (IsWindowVisible(target)) {
                DWORD wait_pid = win_effective_pid(target);
                if (PostMessageW(target, WM_CLOSE, 0u, 0)) win_wait_window_gone(target, wait_pid);
            }
            win_publish_snapshot(a->host, NULL, 0u);
            return;
        }
        if (target && IsWindow(target) && IsWindowVisible(target) &&
            win_effective_pid(target) != pid && win_app_frame_matches_pid(target, pid)) {
            // Selected Store frame was minimized after the snapshot, detaching its CoreWindow.
            DWORD wait_pid = win_effective_pid(target);
            if (PostMessageW(target, WM_CLOSE, 0u, 0)) win_wait_window_gone(target, wait_pid);
        }
        WinQuitCtx q = { pid, 0 };
        EnumWindows(win_quit_cb, (LPARAM)&q);
        if (q.count > 0) win_wait_pid_gone(pid);
        win_publish_snapshot(a->host, NULL, 0u);
        return;
    }
    HWND hwnd = win_find_window_for_op(pid, a->wid, a->op);
    if (!hwnd) {
        if (a->op == SWITCHBLADE_WIN_OP_CLOSE || a->op == SWITCHBLADE_WIN_OP_MINIMIZE) {
            win_publish_snapshot(a->host, NULL, 0u);
        }
        return;
    }
    if (a->op == SWITCHBLADE_WIN_OP_FOCUS) {
        (void)win_apply_focus(hwnd);
    } else if (a->op == SWITCHBLADE_WIN_OP_CLOSE) {
        DWORD wait_pid = win_effective_pid(hwnd);
        if (PostMessageW(hwnd, WM_CLOSE, 0u, 0)) win_wait_window_gone(hwnd, wait_pid);
        win_publish_snapshot(a->host, NULL, 0u);
    } else if (a->op == SWITCHBLADE_WIN_OP_MINIMIZE) {
        ShowWindowAsync(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_MINIMIZE);
    }
}

static DWORD WINAPI win_action_thread(LPVOID param) {
    WinAction *a = (WinAction *)param;
    if (a) {
        win_action_run(a);
        free(a);
    }
    return 0u;
}

uint64_t switchblade_mac_windows_action(uint64_t host, uint64_t wid, uint64_t pid, uint64_t op) {
    if (pid == 0u || pid > 0xFFFFFFFFULL) return 0u;
    if (op < SWITCHBLADE_WIN_OP_FOCUS || op > SWITCHBLADE_WIN_OP_QUIT) return 0u;
    if (pid == (uint64_t)GetCurrentProcessId()) return 0u;
    if (op == SWITCHBLADE_WIN_OP_FOCUS) {
        // Suppress panel focus restore and transfer foreground now, while Switchblade still owns
        // it and before app_hide runs ShowWindow(SW_HIDE) + on_set_visible(0).
        HWND hwnd = win_find_window_for_op((DWORD)pid, wid, op);
        if (!hwnd || IsHungAppWindow(hwnd)) return 0u;
        switchblade_win_suppress_focus_restore();
        return win_apply_focus(hwnd) ? 1u : 0u;
    }
    if ((op == SWITCHBLADE_WIN_OP_CLOSE || op == SWITCHBLADE_WIN_OP_MINIMIZE) &&
        !win_find_window_for_op((DWORD)pid, wid, op)) {
        return 0u;
    }
    WinAction *a = (WinAction *)malloc(sizeof(WinAction));
    if (!a) return 0u;
    a->host = host;
    a->wid = wid;
    a->pid = pid;
    a->op = op;
    HANDLE t = CreateThread(NULL, 0u, win_action_thread, a, 0u, NULL);
    if (!t) {
        free(a);
        return 0u;
    }
    CloseHandle(t);
    return 1u;
}

// The opt-in Alt+Tab hook lives in keys_win.c with Hyperkey, so both share one low-level hook and
// one message thread; this is the ABI-named entry point boot.blood and Settings call.
extern uint64_t switchblade_win_keys_set_cmd_tab(uint64_t host, uint64_t enabled);
uint64_t switchblade_mac_set_cmd_tab_switcher(uint64_t host, uint64_t enabled) {
    return switchblade_win_keys_set_cmd_tab(host, enabled);
}

// ---------------------------------------------------------------------------------------------
// Window management (WINFRAME_V1): display facts, the externally focused target, and in-place
// frame/fullscreen changes for the shared Blood planner (src/window_frames.blood).
//
// Coordinates are the physical pixels GetWindowRect/SetWindowPos use in this process: libs/ui/win
// sets DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2, so Win32 never virtualizes them. Each SCR
// reports its effective DPI scale (dpi / 96) so Blood converts every point-valued planner constant;
// the SCR frame/visible rects are emitted in the same bottom-left (AppKit) orientation as macOS so
// win_geometry_parse_tsv is the reusable parser on every platform.
//
// Frame changes post with ShowWindowAsync/SWP_ASYNCWINDOWPOS without blocking on the target's input
// queue. Maximized/minimized restores and cross-DPI moves of resizable windows run on a worker
// gated by a per-window sequence number so a delayed worker cannot override a newer command for
// the same window.
//
// Keep only the target we were summoned over, not a system-wide foreground history. The target is
// HWND plus process, thread and class, never its user-mutable title.
#define WM_MAX_MONITORS 32
#define WM_COORD_MAX    32767.0f
#define WM_METRICS_MAX  16384u

// A real third-party window commands may read: the Alt-Tab filter minus its tile-size rule, and
// never our own panel, shell surfaces, tool windows, or DWM-cloaked (other virtual desktop) windows.
static int wm_target_window(HWND hwnd, DWORD *out_pid) {
    if (!hwnd || !IsWindow(hwnd)) return 0;
    if (!IsWindowVisible(hwnd)) return 0;
    if (hwnd == GetDesktopWindow() || hwnd == GetShellWindow()) return 0;
    if (GetAncestor(hwnd, GA_ROOT) != hwnd) return 0;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) return 0;
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (win_skip_class(cls)) return 0;
    DWORD cloaked = 0u;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0u) return 0;
    DWORD pid = win_effective_pid(hwnd);
    if (pid == 0u || pid == GetCurrentProcessId()) return 0;
    if (out_pid) *out_pid = pid;
    return 1;
}

typedef struct {
    HWND    hwnd;
    DWORD   pid;
    DWORD   tid;
    wchar_t cls[64];
} WmWindowId;

// Guards wm_panel and wm_previous, which are written on the panel thread in
// switchblade_win_capture_target and read from win_enum_thread via switchblade_win_previous_window.
static SRWLOCK g_wm_target_lock = SRWLOCK_INIT;
static HWND wm_panel;
static WmWindowId wm_previous;
// The window the last metrics read planned for: the frame command that follows reuses this exact
// identity instead of trusting a handle that may have been recycled in the meantime.
static WmWindowId wm_last_target;

static int wm_ident_capture(HWND hwnd, WmWindowId *out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    DWORD pid = 0u;
    if (!wm_target_window(hwnd, &pid)) return 0;
    out->hwnd = hwnd;
    out->pid = pid;
    out->tid = GetWindowThreadProcessId(hwnd, NULL);
    GetClassNameW(hwnd, out->cls, (int)(sizeof(out->cls) / sizeof(out->cls[0])));
    return 1;
}

// True while the captured id still names the same live top-level window, not a recycled HWND that
// happens to carry the same numeric value or process id.
static int wm_ident_alive(const WmWindowId *id) {
    if (!id || !id->hwnd || id->pid == 0u) return 0;
    DWORD pid = 0u;
    if (!wm_target_window(id->hwnd, &pid) || pid != id->pid) return 0;
    if (GetWindowThreadProcessId(id->hwnd, NULL) != id->tid) return 0;
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(id->hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    return _wcsicmp(cls, id->cls) == 0;
}

// Called on the panel thread just before ShowWindow. Invalid targets clear old state.
void switchblade_win_capture_target(HWND panel) {
    HWND fg = GetForegroundWindow();
    if (panel && fg == panel) {
        AcquireSRWLockShared(&g_wm_target_lock);
        HWND cur_panel = wm_panel;
        ReleaseSRWLockShared(&g_wm_target_lock);
        if (panel == cur_panel) return;
    }
    WmWindowId captured;
    memset(&captured, 0, sizeof(captured));
    if (panel) (void)wm_ident_capture(fg, &captured);
    AcquireSRWLockExclusive(&g_wm_target_lock);
    wm_panel = panel;
    wm_previous = captured;
    ReleaseSRWLockExclusive(&g_wm_target_lock);
    if (!panel) memset(&wm_last_target, 0, sizeof(wm_last_target));
}

// The exact top-level window the panel was summoned over, for Search Menu Items. Prefer a foreign
// foreground window (the old app while the panel is still hidden), else the identity captured just
// before the panel was shown. Both paths validate again so a recycled HWND is never handed to UIA.
int switchblade_win_menu_target(uint64_t *out_pid, uint64_t *out_hwnd) {
    AcquireSRWLockShared(&g_wm_target_lock);
    HWND panel = wm_panel;
    WmWindowId prev = wm_previous;
    ReleaseSRWLockShared(&g_wm_target_lock);
    HWND fg = GetForegroundWindow();
    if (fg && fg != panel) {
        WmWindowId id;
        if (wm_ident_capture(fg, &id)) {
            if (out_pid) *out_pid = (uint64_t)id.pid;
            if (out_hwnd) *out_hwnd = (uint64_t)(uintptr_t)id.hwnd;
            return 1;
        }
    }
    if (!wm_ident_alive(&prev)) return 0;
    if (out_pid) *out_pid = (uint64_t)prev.pid;
    if (out_hwnd) *out_hwnd = (uint64_t)(uintptr_t)prev.hwnd;
    return 1;
}

static HWND wm_resolve_target(WmWindowId *out) {
    if (!out) return NULL;
    memset(out, 0, sizeof(*out));
    AcquireSRWLockShared(&g_wm_target_lock);
    HWND panel = wm_panel;
    WmWindowId prev = wm_previous;
    ReleaseSRWLockShared(&g_wm_target_lock);
    HWND fg = GetForegroundWindow();
    DWORD fg_pid = 0u;
    if (fg) (void)GetWindowThreadProcessId(fg, &fg_pid);
    int panel_visible = (panel && IsWindowVisible(panel)) ? 1 : 0;
    if (!wm_should_use_previous_target(
            (uint64_t)(uintptr_t)fg, (uint32_t)fg_pid,
            (uint64_t)(uintptr_t)panel, panel_visible,
            (uint32_t)GetCurrentProcessId())) {
        return (fg && wm_ident_capture(fg, out)) ? fg : NULL;
    }
    if (!wm_ident_alive(&prev)) return NULL;
    *out = prev;
    return out->hwnd;
}

// ---- Monitors & per-monitor DPI ----

typedef HRESULT (WINAPI *WmGetDpiForMonitorFn)(HMONITOR, int, UINT *, UINT *);

static WmGetDpiForMonitorFn g_wm_get_dpi = NULL;
static INIT_ONCE g_wm_dpi_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK wm_dpi_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    HMODULE shcore = LoadLibraryExW(L"shcore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (shcore) g_wm_get_dpi = (WmGetDpiForMonitorFn)(void *)GetProcAddress(shcore, "GetDpiForMonitor");
    return TRUE;
}

typedef struct {
    RECT  frame;
    RECT  work;
    float scale;
} WmMonitor;

typedef struct {
    WmMonitor items[WM_MAX_MONITORS];
    int       n;
    int       primary_ix;
} WmMonitors;

static float wm_monitor_scale(HMONITOR mon) {
    (void)InitOnceExecuteOnce(&g_wm_dpi_once, wm_dpi_init, NULL, NULL);
    if (mon && g_wm_get_dpi) {
        UINT dx = 96u, dy = 96u;
        if (SUCCEEDED(g_wm_get_dpi(mon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx >= 48u) {
            return (float)dx / 96.0f;
        }
    }
    return 1.0f;
}

static BOOL CALLBACK wm_monitor_cb(HMONITOR mon, HDC dc, LPRECT rect, LPARAM lp) {
    (void)dc;
    (void)rect;
    WmMonitors *m = (WmMonitors *)lp;
    if (m->n >= WM_MAX_MONITORS) return FALSE;
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return TRUE;
    if (mi.rcMonitor.right <= mi.rcMonitor.left || mi.rcMonitor.bottom <= mi.rcMonitor.top) return TRUE;
    WmMonitor *it = &m->items[m->n];
    it->frame = mi.rcMonitor;
    it->work = mi.rcWork;
    it->scale = wm_monitor_scale(mon);
    if ((mi.dwFlags & MONITORINFOF_PRIMARY) != 0 && m->primary_ix < 0) m->primary_ix = m->n;
    m->n++;
    return TRUE;
}

static void wm_collect_monitors(WmMonitors *m) {
    memset(m, 0, sizeof(*m));
    m->primary_ix = -1;
    EnumDisplayMonitors(NULL, NULL, wm_monitor_cb, (LPARAM)m);
    if (m->n > 0) return;
    RECT screen;
    screen.left = 0;
    screen.top = 0;
    screen.right = GetSystemMetrics(SM_CXSCREEN);
    screen.bottom = GetSystemMetrics(SM_CYSCREEN);
    RECT work = screen;
    (void)SystemParametersInfoW(SPI_GETWORKAREA, 0u, &work, 0u);
    if (screen.right <= 0 || screen.bottom <= 0) return;
    m->items[0].frame = screen;
    m->items[0].work = work;
    m->items[0].scale = 1.0f;
    m->n = 1;
    m->primary_ix = 0;
}

// ---- WINFRAME_V1 encoding ----

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    int    ok;
} WmOut;

static void wm_put(WmOut *o, const char *fmt, ...) {
    if (!o->ok) return;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof(line) || o->len + (size_t)n >= o->cap) {
        o->ok = 0;
        return;
    }
    memcpy(o->buf + o->len, line, (size_t)n);
    o->len += (size_t)n;
    o->buf[o->len] = 0;
}

static LONG wm_clamp_inset(LONG v) {
    if (v < 0) return 0;
    if (v > WM_FRAME_INSET_MAX) return WM_FRAME_INSET_MAX;
    return v;
}

static RECT wm_compute_frame_inset(const RECT *wr, const RECT *ext) {
    RECT inset = { 0, 0, 0, 0 };
    if (!wr || !ext) return inset;
    if (ext->right <= ext->left || ext->bottom <= ext->top) return inset;
    inset.left   = wm_clamp_inset(ext->left - wr->left);
    inset.top    = wm_clamp_inset(ext->top - wr->top);
    inset.right  = wm_clamp_inset(wr->right - ext->right);
    inset.bottom = wm_clamp_inset(wr->bottom - ext->bottom);
    return inset;
}

static RECT wm_scale_inset(RECT inset, float src_scale, float dst_scale) {
    if (!wm_scales_differ(src_scale, dst_scale)) return inset;
    double ratio = (double)dst_scale / (double)src_scale;
    inset.left   = wm_clamp_inset((LONG)((double)inset.left * ratio + 0.5));
    inset.top    = wm_clamp_inset((LONG)((double)inset.top * ratio + 0.5));
    inset.right  = wm_clamp_inset((LONG)((double)inset.right * ratio + 0.5));
    inset.bottom = wm_clamp_inset((LONG)((double)inset.bottom * ratio + 0.5));
    return inset;
}

static RECT wm_expand_by_inset(int32_t x, int32_t y, int32_t w, int32_t h, RECT inset) {
    WmWorkRect vis = { x, y, x + w, y + h };
    WmWorkRect ins = { (int32_t)inset.left, (int32_t)inset.top,
                       (int32_t)inset.right, (int32_t)inset.bottom };
    WmWorkRect expanded = wm_expand_rect_by_inset(vis, ins);
    RECT out = { (LONG)expanded.left, (LONG)expanded.top,
                 (LONG)expanded.right, (LONG)expanded.bottom };
    return out;
}

// Standard Win32 windows carry ~7 px (at 100% DPI) invisible DWM resize borders on left, right,
// and bottom. Query DWMWA_EXTENDED_FRAME_BOUNDS on restored windows so tiling reads and writes
// the visible frame without gaps.
static int wm_query_visible_frame(HWND hwnd, RECT *out_ext, RECT *out_inset) {
    if (out_inset) memset(out_inset, 0, sizeof(*out_inset));
    if (!hwnd || IsIconic(hwnd) || IsZoomed(hwnd)) return 0;
    RECT wr, ext;
    if (!GetWindowRect(hwnd, &wr)) return 0;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext))) ||
        ext.right <= ext.left || ext.bottom <= ext.top) {
        return 0;
    }
    if (out_ext) *out_ext = ext;
    if (out_inset) *out_inset = wm_compute_frame_inset(&wr, &ext);
    return 1;
}

static int wm_monitor_work_rect(HMONITOR mon, WmWorkRect *out);

// Minimized windows report their restored outer frame from GetWindowPlacement (workspace
// coordinates, which differ from the screen when the taskbar is on the top or left edge).
// Restored windows report their visible DWM extended frame bounds so invisible resize borders do
// not show up as tiling gaps. Maximized windows clip GetWindowRect to their monitor's work area so
// the overhanging invisible resize border does not spill onto an adjacent monitor.
static int wm_window_frame(HWND hwnd, const WmMonitors *mons, RECT *out) {
    if (!hwnd || !out) return 0;
    if (IsIconic(hwnd)) {
        WINDOWPLACEMENT wp;
        memset(&wp, 0, sizeof(wp));
        wp.length = sizeof(wp);
        if (!GetWindowPlacement(hwnd, &wp)) return 0;
        *out = wp.rcNormalPosition;
        if (mons && mons->primary_ix >= 0) {
            const RECT *w = &mons->items[mons->primary_ix].work;
            if (w->left != 0 || w->top != 0) {
                out->left += w->left;
                out->right += w->left;
                out->top += w->top;
                out->bottom += w->top;
            }
        }
        return 1;
    }
    if (!IsZoomed(hwnd)) {
        RECT ext;
        if (wm_query_visible_frame(hwnd, &ext, NULL)) {
            *out = ext;
            return 1;
        }
        return GetWindowRect(hwnd, out) != 0;
    }
    if (!GetWindowRect(hwnd, out)) return 0;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    WmWorkRect work = { 0, 0, 0, 0 };
    if (wm_monitor_work_rect(mon, &work)) {
        WmWorkRect raw = { (int32_t)out->left, (int32_t)out->top,
                           (int32_t)out->right, (int32_t)out->bottom };
        WmWorkRect clipped = wm_clip_maximized_frame(raw, work);
        out->left = (LONG)clipped.left;
        out->top = (LONG)clipped.top;
        out->right = (LONG)clipped.right;
        out->bottom = (LONG)clipped.bottom;
    }
    return 1;
}

// Windows' only native fullscreen state for a top-level window is maximized (WS_MAXIMIZE). A
// borderless window that merely covers its monitor cannot be left with SW_RESTORE, so reporting it
// as fullscreen made Toggle Fullscreen a silent no-op; it now enters maximize instead and exits
// back to its restored frame.
static int wm_window_fullscreen(HWND hwnd) {
    return hwnd && IsZoomed(hwnd) ? 1 : 0;
}

static void wm_target_app(DWORD pid, HWND hwnd, char *out, size_t cap) {
    WinEntry e;
    memset(&e, 0, sizeof(e));
    win_lookup_app(pid, &e);
    if (!e.app[0] && hwnd) {
        (void)GetWindowTextW(hwnd, e.title, (int)(sizeof(e.title) / sizeof(e.title[0])));
        win_trim(e.title);
    }
    win_tsv_field(e.app[0] ? e.app : e.title, out, cap);
}

// Pure WINFRAME_V1 encoding over collected facts, so a scratch harness can feed fabricated
// monitors/targets and verify the exact wire coordinates without a real desktop.
static size_t wm_encode_metrics(const WmMonitors *mons, DWORD pid, uint64_t wid,
                                const RECT *target_frame, int fullscreen, int minimized,
                                int resizable, const char *app, char *out, size_t cap) {
    if (!mons || mons->n <= 0 || !out || cap < 32u) return 0u;
    int primary = mons->primary_ix >= 0 ? mons->primary_ix : 0;
    if (primary >= mons->n) primary = 0;
    LONG primary_h = mons->items[primary].frame.bottom - mons->items[primary].frame.top;
    if (primary_h <= 0) return 0u;
    WmOut o = { out, cap, 0u, 1 };
    wm_put(&o, "WINFRAME_V1\n");
    wm_put(&o, "PRIMARY\t%.2f\n", (double)primary_h);
    for (int i = 0; i < mons->n; i++) {
        const RECT *f = &mons->items[i].frame;
        RECT v = mons->items[i].work;
        if (v.right - v.left < 1 || v.bottom - v.top < 1) v = *f;
        // Bottom-left orientation: the shared parser flips back to top-left with PRIMARY.
        wm_put(&o, "SCR\t%d\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\t%.2f\n",
               i,
               (double)f->left,
               (double)primary_h - (double)f->bottom,
               (double)(f->right - f->left),
               (double)(f->bottom - f->top),
               (double)v.left,
               (double)primary_h - (double)v.bottom,
               (double)(v.right - v.left),
               (double)(v.bottom - v.top),
               (double)mons->items[i].scale);
    }
    if (pid != 0u && wid != 0u && target_frame) {
        double w = (double)(target_frame->right - target_frame->left);
        double h = (double)(target_frame->bottom - target_frame->top);
        if (w >= 1.0 && h >= 1.0) {
            wm_put(&o, "TARGET\t%u\t%llu\t%.2f\t%.2f\t%.2f\t%.2f\t%d\t%d\t%s\t%d\n",
                   (unsigned)pid,
                   (unsigned long long)wid,
                   (double)target_frame->left,
                   (double)target_frame->top,
                   w,
                   h,
                   fullscreen ? 1 : 0,
                   minimized ? 1 : 0,
                   app ? app : "",
                   resizable ? 1 : 0);
        }
    }
    if (!o.ok || o.len == 0u) return 0u;
    return o.len;
}

uint64_t switchblade_mac_window_metrics_read(uint64_t host, uint64_t scan, uint8_t *buf, uint64_t cap) {
    (void)host;
    (void)scan;
    if (!buf || cap < 32u) return 0u;
    WmMonitors mons;
    wm_collect_monitors(&mons);
    if (mons.n == 0) return 0u;

    WmWindowId target_id;
    HWND target = wm_resolve_target(&target_id);
    DWORD pid = target ? target_id.pid : 0u;
    RECT fr;
    int have_target = target && wm_window_frame(target, &mons, &fr);
    char app[129];
    app[0] = 0;
    if (have_target) {
        wm_target_app(pid, target, app, sizeof(app));
        wm_last_target = target_id;
    } else {
        memset(&wm_last_target, 0, sizeof(wm_last_target));
    }

    char out[WM_METRICS_MAX];
    int resizable = have_target ? ((GetWindowLongPtrW(target, GWL_STYLE) & WS_THICKFRAME) != 0 ? 1 : 0) : 1;
    size_t len = wm_encode_metrics(
        &mons, pid, (uint64_t)(uintptr_t)target,
        have_target ? &fr : NULL,
        have_target ? wm_window_fullscreen(target) : 0,
        have_target ? (IsIconic(target) ? 1 : 0) : 0,
        resizable, app, out, sizeof(out));
    if (len == 0u || len > (size_t)cap) return 0u;
    memcpy(buf, out, len);
    return (uint64_t)len;
}

// ---- Frame / fullscreen application ----

static int wm_rect_ok(float x, float y, float w, float h) {
    return x >= -WM_COORD_MAX && x <= WM_COORD_MAX && y >= -WM_COORD_MAX && y <= WM_COORD_MAX &&
           w >= 1.0f && w <= WM_COORD_MAX && h >= 1.0f && h <= WM_COORD_MAX;
}

static int32_t wm_round(float v) {
    return (int32_t)(v < 0.0f ? v - 0.5f : v + 0.5f);
}

typedef struct {
    WmWindowId id;
    int32_t    x;
    int32_t    y;
    int32_t    w;
    int32_t    h;
    uint64_t   op;
    uint64_t   seq;
} WmFrameJob;

static int wm_monitor_work_rect(HMONITOR mon, WmWorkRect *out) {
    if (!mon || !out) return 0;
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return 0;
    RECT work = mi.rcWork;
    if (work.right <= work.left || work.bottom <= work.top) work = mi.rcMonitor;
    if (work.right <= work.left || work.bottom <= work.top) return 0;
    out->left = (int32_t)work.left;
    out->top = (int32_t)work.top;
    out->right = (int32_t)work.right;
    out->bottom = (int32_t)work.bottom;
    return 1;
}

static int wm_job_is_cross_dpi(const WmFrameJob *job, HWND hwnd, int hung) {
    if (!job || !hwnd || hung || IsIconic(hwnd) || IsZoomed(hwnd)) return 0;
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    int resizable = (style & WS_THICKFRAME) != 0 ? 1 : 0;
    if (!resizable) return 0;
    RECT target_vis = { (LONG)job->x, (LONG)job->y,
                        (LONG)job->x + (LONG)job->w, (LONG)job->y + (LONG)job->h };
    HMONITOR src_mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    HMONITOR dst_mon = MonitorFromRect(&target_vis, MONITOR_DEFAULTTONEAREST);
    int diff_mon = (src_mon && dst_mon && src_mon != dst_mon) ? 1 : 0;
    if (!diff_mon) return 0;
    return wm_is_cross_dpi_move(diff_mon, wm_monitor_scale(src_mon),
                                wm_monitor_scale(dst_mon), resizable, hung);
}

static int wm_set_restored_frame(const WmFrameJob *job, int hung, int async_pos) {
    if (!job || !IsWindow(job->id.hwnd) || !wm_ident_alive(&job->id)) return 0;
    HWND hwnd = job->id.hwnd;
    RECT target_vis = { (LONG)job->x, (LONG)job->y, (LONG)job->x + (LONG)job->w, (LONG)job->y + (LONG)job->h };
    HMONITOR dst_mon = MonitorFromRect(&target_vis, MONITOR_DEFAULTTONEAREST);
    RECT cur_vis = { 0, 0, 0, 0 };
    int have_cur_vis = 0;
    RECT inset = { 0, 0, 0, 0 };
    if (!hung && !IsIconic(hwnd) && !IsZoomed(hwnd)) {
        have_cur_vis = wm_query_visible_frame(hwnd, &cur_vis, &inset);
        HMONITOR src_mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if (src_mon && dst_mon && src_mon != dst_mon) {
            inset = wm_scale_inset(inset, wm_monitor_scale(src_mon), wm_monitor_scale(dst_mon));
        }
    }
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    UINT flags = SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE;
    if (async_pos || hung) flags |= SWP_ASYNCWINDOWPOS;
    int32_t x = job->x;
    int32_t y = job->y;
    int32_t w = job->w;
    int32_t h = job->h;
    if ((style & WS_THICKFRAME) == 0) {
        flags |= SWP_NOSIZE;
        if (!have_cur_vis && !IsIconic(hwnd) && !IsZoomed(hwnd)) {
            RECT wr;
            if (GetWindowRect(hwnd, &wr) && wr.right > wr.left && wr.bottom > wr.top) {
                cur_vis = wr;
                have_cur_vis = 1;
            }
        }
        if (have_cur_vis) {
            POINT origin = { (LONG)job->x, (LONG)job->y };
            HMONITOR origin_mon = MonitorFromPoint(origin, MONITOR_DEFAULTTONEAREST);
            WmWorkRect rect_work = { 0, 0, 0, 0 };
            WmWorkRect origin_work = { 0, 0, 0, 0 };
            int have_rect = wm_monitor_work_rect(dst_mon, &rect_work);
            int have_origin = (origin_mon && origin_mon != dst_mon)
                ? wm_monitor_work_rect(origin_mon, &origin_work)
                : 0;
            if (have_rect || have_origin) {
                int32_t cur_w = (int32_t)(cur_vis.right - cur_vis.left);
                int32_t cur_h = (int32_t)(cur_vis.bottom - cur_vis.top);
                wm_clamp_fixed_origin_best(&x, &y, cur_w, cur_h, origin_work, rect_work);
                w = cur_w;
                h = cur_h;
            }
        }
    }
    RECT outer = wm_expand_by_inset(x, y, w, h, inset);
    return SetWindowPos(hwnd, NULL, (int)outer.left, (int)outer.top,
                        (int)(outer.right - outer.left), (int)(outer.bottom - outer.top),
                        flags) != 0;
}

// After a synchronous cross-DPI SetWindowPos returns, the target has handled WM_DPICHANGED and may
// have rescaled itself to Windows' suggested rectangle or changed its invisible DWM resize border.
// Re-measure once at the new DPI and post a single corrective SetWindowPos if the visible frame
// drifted beyond WM_CROSS_DPI_TOLERANCE_PX.
static int wm_reapply_cross_dpi_frame(const WmFrameJob *job) {
    if (!job || !IsWindow(job->id.hwnd) || !wm_ident_alive(&job->id)) return 0;
    HWND hwnd = job->id.hwnd;
    int hung = IsHungAppWindow(hwnd) ? 1 : 0;
    if (hung || IsIconic(hwnd) || IsZoomed(hwnd)) return 0;
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    int resizable = (style & WS_THICKFRAME) != 0 ? 1 : 0;
    if (!resizable) return 0;
    RECT after_vis = { 0, 0, 0, 0 };
    RECT after_inset = { 0, 0, 0, 0 };
    if (!wm_query_visible_frame(hwnd, &after_vis, &after_inset)) {
        if (!GetWindowRect(hwnd, &after_vis)) return 0;
        memset(&after_inset, 0, sizeof(after_inset));
    }
    WmWorkRect target = { job->x, job->y, job->x + job->w, job->y + job->h };
    WmWorkRect actual = { (int32_t)after_vis.left, (int32_t)after_vis.top,
                          (int32_t)after_vis.right, (int32_t)after_vis.bottom };
    WmWorkRect inset = { (int32_t)after_inset.left, (int32_t)after_inset.top,
                         (int32_t)after_inset.right, (int32_t)after_inset.bottom };
    WmWorkRect outer = { 0, 0, 0, 0 };
    if (!wm_plan_cross_dpi_reapply(1, resizable, hung, target, actual, inset,
                                   WM_CROSS_DPI_TOLERANCE_PX, &outer)) {
        return 0;
    }
    UINT flags = SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
    return SetWindowPos(hwnd, NULL, (int)outer.left, (int)outer.top,
                        (int)(outer.right - outer.left), (int)(outer.bottom - outer.top),
                        flags) != 0;
}

// Serializes per-window frame sequence checks with non-blocking SetWindowPos/ShowWindowAsync posts
// so a delayed worker cannot place a stale frame after a newer command for the same HWND.
// Never held across synchronous ShowWindow(SW_RESTORE) or synchronous SetWindowPos.
static SRWLOCK    g_wm_frame_lock = SRWLOCK_INIT;
static WmSeqTable g_wm_seq;

// Run cross-process ShowWindow(SW_RESTORE) and the synchronous first pass of a cross-DPI move off
// the UI thread so a target stalled for <5s (before IsHungAppWindow flips) or hanging inside
// WM_SIZE/WM_DPICHANGED cannot freeze Switchblade. Once restored (and, on cross-DPI moves, after
// WM_DPICHANGED settles), re-query DWMWA_EXTENDED_FRAME_BOUNDS so the actual resize-border inset
// is applied.
static DWORD WINAPI wm_restore_and_place_thread(LPVOID param) {
    WmFrameJob *job = (WmFrameJob *)param;
    if (!job) return 0u;
    HWND hwnd = job->id.hwnd;
    uint64_t key = (uint64_t)(uintptr_t)hwnd;
    AcquireSRWLockShared(&g_wm_frame_lock);
    int current = wm_seq_is_current(&g_wm_seq, key, job->seq);
    ReleaseSRWLockShared(&g_wm_frame_lock);
    if (current && IsWindow(hwnd) && wm_ident_alive(&job->id)) {
        int hung = IsHungAppWindow(hwnd) ? 1 : 0;
        if (IsIconic(hwnd) || IsZoomed(hwnd)) {
            if (hung) {
                (void)ShowWindowAsync(hwnd, SW_RESTORE);
            } else {
                (void)ShowWindow(hwnd, SW_RESTORE);
            }
        }
        AcquireSRWLockShared(&g_wm_frame_lock);
        current = wm_seq_is_current(&g_wm_seq, key, job->seq);
        ReleaseSRWLockShared(&g_wm_frame_lock);
        int cross_dpi = 0;
        int pass1_ok = 0;
        if (current && IsWindow(hwnd) && wm_ident_alive(&job->id)) {
            hung = hung || (IsHungAppWindow(hwnd) ? 1 : 0);
            cross_dpi = wm_job_is_cross_dpi(job, hwnd, hung);
            if (cross_dpi) {
                pass1_ok = wm_set_restored_frame(job, 0, 0);
            }
        }
        AcquireSRWLockExclusive(&g_wm_frame_lock);
        if (wm_seq_is_current(&g_wm_seq, key, job->seq) &&
            IsWindow(hwnd) && wm_ident_alive(&job->id)) {
            if (cross_dpi) {
                if (pass1_ok) (void)wm_reapply_cross_dpi_frame(job);
            } else {
                (void)wm_set_restored_frame(job, hung || IsHungAppWindow(hwnd), 1);
            }
        }
        wm_seq_release(&g_wm_seq, key, job->seq);
        ReleaseSRWLockExclusive(&g_wm_frame_lock);
    } else {
        AcquireSRWLockExclusive(&g_wm_frame_lock);
        wm_seq_release(&g_wm_seq, key, job->seq);
        ReleaseSRWLockExclusive(&g_wm_frame_lock);
    }
    free(job);
    return 0u;
}

// Expand the requested visible frame by the (DPI-scaled) invisible DWM resize-border inset and
// post the move/resize with SWP_ASYNCWINDOWPOS so the UI thread never blocks on the target.
// Non-hung maximized/minimized restores and cross-DPI moves of resizable windows run on a
// detached, sequence-gated worker so DWM insets are re-queried and WM_DPICHANGED rescaling gets
// one corrective pass.
static int wm_frame_apply(const WmFrameJob *job) {
    if (!job || !wm_ident_alive(&job->id)) return 0;
    HWND hwnd = job->id.hwnd;
    uint64_t key = (uint64_t)(uintptr_t)hwnd;
    if (job->op == 0u) {
        int hung = IsHungAppWindow(hwnd) ? 1 : 0;
        int needs_restore = (IsIconic(hwnd) || IsZoomed(hwnd)) ? 1 : 0;
        if (needs_restore && hung) {
            AcquireSRWLockExclusive(&g_wm_frame_lock);
            uint64_t seq = wm_seq_next(&g_wm_seq, key);
            (void)ShowWindowAsync(hwnd, SW_RESTORE);
            int ok = wm_set_restored_frame(job, 1, 1);
            wm_seq_release(&g_wm_seq, key, seq);
            ReleaseSRWLockExclusive(&g_wm_frame_lock);
            return ok;
        }
        if (!hung && (needs_restore || wm_job_is_cross_dpi(job, hwnd, 0))) {
            WmFrameJob *copy = (WmFrameJob *)malloc(sizeof(*copy));
            if (!copy) return 0;
            *copy = *job;
            AcquireSRWLockExclusive(&g_wm_frame_lock);
            copy->seq = wm_seq_next(&g_wm_seq, key);
            ReleaseSRWLockExclusive(&g_wm_frame_lock);
            HANDLE th = CreateThread(NULL, 0u, wm_restore_and_place_thread, copy, 0u, NULL);
            if (!th) {
                AcquireSRWLockExclusive(&g_wm_frame_lock);
                wm_seq_release(&g_wm_seq, key, copy->seq);
                ReleaseSRWLockExclusive(&g_wm_frame_lock);
                free(copy);
                return 0;
            }
            CloseHandle(th);
            return 1;
        }
        AcquireSRWLockExclusive(&g_wm_frame_lock);
        uint64_t seq = wm_seq_next(&g_wm_seq, key);
        int ok = wm_set_restored_frame(job, hung, 1);
        wm_seq_release(&g_wm_seq, key, seq);
        ReleaseSRWLockExclusive(&g_wm_frame_lock);
        return ok;
    }
    AcquireSRWLockExclusive(&g_wm_frame_lock);
    uint64_t seq = wm_seq_next(&g_wm_seq, key);
    int zoomed = IsZoomed(hwnd) ? 1 : 0;
    int enter = job->op == 3u ? !zoomed : (job->op == 2u ? 1 : 0);
    // Already in the requested state: keep the command idempotent (while still superseding any
    // in-flight restore worker for this window).
    int ok = (enter == zoomed) ? 1 : (ShowWindowAsync(hwnd, enter ? SW_MAXIMIZE : SW_RESTORE) != 0);
    wm_seq_release(&g_wm_seq, key, seq);
    ReleaseSRWLockExclusive(&g_wm_frame_lock);
    return ok;
}

uint64_t switchblade_mac_window_set_frame(uint64_t host, uint64_t wid, uint64_t pid_u,
                                          float x, float y, float w, float h, uint64_t op) {
    (void)host;
    if (pid_u == 0u || pid_u > 0xFFFFFFFFULL) return 0u;
    if (op > 3u) return 0u;
    if (op == 0u && !wm_rect_ok(x, y, w, h)) return 0u;
    DWORD pid = (DWORD)pid_u;
    if (pid == GetCurrentProcessId()) return 0u;
    HWND hwnd = (HWND)(uintptr_t)wid;
    WmFrameJob job;
    memset(&job, 0, sizeof(job));
    // Only apply a plan to the identity captured in its metrics snapshot. Never re-adopt
    // a recycled HWND if its thread or class changed (even if the PID is the same).
    if (!hwnd || wm_last_target.hwnd != hwnd || wm_last_target.pid != pid) return 0u;
    job.id = wm_last_target;
    job.x = wm_round(x);
    job.y = wm_round(y);
    job.w = wm_round(w);
    job.h = wm_round(h);
    job.op = op;
    return wm_frame_apply(&job) ? 1u : 0u;
}

// ---------------------------------------------------------------------------------------------
// Honest unsupported answers for macOS-only services (strong overrides of stubs_win.c).
// ---------------------------------------------------------------------------------------------

HWND switchblade_win_previous_window(void) {
    WmWindowId target;
    return wm_resolve_target(&target);
}

// True when a summon target was captured before showing the panel, even if it has since closed
// or had its HWND recycled. Lets paste-back distinguish an unrecorded target (e.g. a tool window)
// from a recorded target that disappeared while the panel stayed open.
int switchblade_win_has_previous_window(void) {
    AcquireSRWLockShared(&g_wm_target_lock);
    int had = wm_previous.hwnd != NULL && wm_previous.pid != 0u;
    ReleaseSRWLockShared(&g_wm_target_lock);
    return had;
}
