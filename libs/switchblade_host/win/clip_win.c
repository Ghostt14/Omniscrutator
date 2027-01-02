// libs: user32.lib ole32.lib windowscodecs.lib dwmapi.lib advapi32.lib
// Windows x64 clipboard service for Switchblade (libs/switchblade_host/win/clip_win.c).
// Drop-in replacement for libs/gui2/linux/os_linux_clip.c and libs/switchblade_host/mac/desktop_clip_mac.m:
// CF_UNICODETEXT read/write, password-manager/concealed marker guard + secret tagging, sequence-number
// polling, CF_DIB/"PNG" image capture through WIC, CF_HDROP file copy, owner-process source provenance,
// and focus-restoring Ctrl+V paste-back on a detached thread.
#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <dwmapi.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "switchblade_abi.h"
#include "clip_blob_mem.h"
#include "clip_win_core.h"

// ============================================================================
// Limits (mirroring os_linux_clip.c / desktop_clip_mac.m)
// ============================================================================
#define CLIP_TEXT_CAP        (64u * 1024u * 1024u)
#define CLIP_IMAGE_CAP       (16u * 1024u * 1024u)
#define CLIP_DIB_CAP         (96u * 1024u * 1024u)
#define CLIP_PATH_CAP        2048u
#define CLIP_LEFT_KEYS_MAX   1024u
#define CLIP_LEFT_CHUNK      32u
#define CLIP_PASTE_DELAY_MS   90u
#define CLIP_ARROW_DELAY_MS   50u
#define CLIP_FOCUS_WAIT_STEPS 10u
#define CLIP_FOCUS_WAIT_MS    15u
// Unassigned virtual key sent before releasing held Alt/Win so Windows does not open the
// Start menu or focus the target window's menu bar.
#define CLIP_VK_MASK          0xE8u

// Global poll state (same role as macOS pb_last_change_count / Linux g_last_*_hash).
static SRWLOCK g_clip_lock = SRWLOCK_INIT;
static uint64_t g_seen_seq = 0u;
// Sequence numbers whose text read failed transiently (busy / TOCTOU) so the immediate
// fallback clipboard_poll_image call in app_poll_clipboard cannot mark a text-only copy seen.
static uint64_t g_defer_img_seq = 0u;
// Sequence number already verified to have no usable text while an image format was present.
static uint64_t g_text_empty_seq = 0u;
static uint64_t g_last_text_hash = 0u;
static uint64_t g_last_img_hash = 0u;
static HWND g_owner_hwnd = NULL;
static char g_src_bundle[256] = { 0 };
static char g_src_name[256] = { 0 };

extern void *ui_win_hwnd_for_host(uint64_t host);
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern HWND switchblade_win_previous_window(void);
extern int switchblade_win_has_previous_window(void);
extern uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len,
                                                   const uint8_t *data, uint64_t data_len);

// ============================================================================
// Small text helpers (UTF-8 <-> UTF-16 at the ABI boundary)
// ============================================================================
static size_t clip_wcsnlen(const wchar_t *w, size_t max_len) {
    size_t n = 0u;
    while (n < max_len && w[n] != 0) n++;
    return n;
}

static size_t clip_utf8_floor(const uint8_t *bytes, size_t len, size_t max_len) {
    if (!bytes || len == 0u || max_len == 0u) return 0u;
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0u && (bytes[n] & 0xC0u) == 0x80u) n--;
    return n;
}

static uint64_t clip_fnv1a_bytes(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037uLL;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211uLL;
    }
    return h ? h : 1uLL;
}

static wchar_t *clip_wide_from_utf8(const uint8_t *s, size_t n) {
    if (!s || n == 0u || n > 0x7fffffffu) return NULL;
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

static bool clip_slice_to_cstr(char *dst, size_t cap, const uint8_t *src, uint64_t len) {
    if (!dst || cap == 0u || !src || len == 0u) return false;
    size_t n = (size_t)len;
    if (n > cap - 1u) n = cap - 1u;
    size_t out = 0u;
    while (out < n && src[out] != 0u) out++;
    memcpy(dst, src, out);
    dst[out] = 0;
    return out > 0u;
}

// Chunked UTF-16 -> UTF-8, never splitting a surrogate pair or a UTF-8 scalar; NUL terminates.
static uint64_t clip_utf8_from_utf16(const wchar_t *w, size_t wchars, uint8_t *out, uint64_t cap) {
    if (!w || !out || cap < 2u) return 0u;
    char tmp[4096];
    size_t off = 0u;
    size_t o = 0u;
    size_t max_out = (size_t)cap - 1u;
    while (off < wchars && o < max_out) {
        size_t take = wchars - off;
        if (take > 1024u) take = 1024u;
        if (off + take < wchars) {
            wchar_t last = w[off + take - 1u];
            if (last >= 0xD800 && last <= 0xDBFF) take--;
        }
        if (take == 0u) break;
        int need = WideCharToMultiByte(CP_UTF8, 0, w + off, (int)take, tmp, (int)sizeof(tmp), NULL, NULL);
        if (need <= 0) break;
        size_t room = max_out - o;
        size_t copy = (size_t)need;
        bool truncated = false;
        if (copy > room) {
            copy = clip_utf8_floor((const uint8_t *)tmp, (size_t)need, room);
            truncated = true;
        }
        if (copy > 0u) {
            memcpy(out + o, tmp, copy);
            o += copy;
        }
        if (truncated) break;
        off += take;
    }
    out[o] = 0;
    return (uint64_t)o;
}

// ============================================================================
// Window / process helpers (clipboard source provenance + password-manager guard)
// ============================================================================
static bool clip_exe_for_pid(DWORD pid, char *out, size_t cap) {
    if (!out || cap == 0u || pid == 0u) return false;
    out[0] = 0;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    wchar_t wpath[1024];
    DWORD wn = (DWORD)(sizeof(wpath) / sizeof(wpath[0]));
    BOOL ok = QueryFullProcessImageNameW(p, 0, wpath, &wn);
    CloseHandle(p);
    if (!ok || wn == 0u) return false;
    const wchar_t *base = wcsrchr(wpath, L'\\');
    base = base ? base + 1 : wpath;
    int n = WideCharToMultiByte(CP_UTF8, 0, base, -1, out, (int)cap, NULL, NULL);
    if (n <= 1) {
        out[0] = 0;
        return false;
    }
    return true;
}

static bool clip_ascii_ieq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

typedef struct {
    DWORD frame_pid;
    DWORD app_pid;
} ClipHostedPid;

static BOOL CALLBACK clip_core_window_cb(HWND hwnd, LPARAM lp) {
    ClipHostedPid *s = (ClipHostedPid *)lp;
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0]))) == 0) return TRUE;
    if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") != 0) return TRUE;
    DWORD pid = 0u;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0u && pid != s->frame_pid) {
        s->app_pid = pid;
        return FALSE;
    }
    return TRUE;
}

// Store/UWP windows are hosted by ApplicationFrameHost.exe; the real app owns a CoreWindow child.
static DWORD clip_hosted_app_pid(HWND w, DWORD frame_pid) {
    ClipHostedPid s = { frame_pid, 0u };
    EnumChildWindows(w, clip_core_window_cb, (LPARAM)&s);
    if (s.app_pid == 0u) {
        HWND root = GetAncestor(w, GA_ROOT);
        if (root && root != w) EnumChildWindows(root, clip_core_window_cb, (LPARAM)&s);
    }
    return s.app_pid;
}

// Keep *pid_out as the window's own PID so callers (switchblade_win_source ->
// switchblade_win_app_identity / switchblade_win_paste_current) still match GetWindowThreadProcessId,
// while resolving `out` to the hosted UWP executable when `w` belongs to ApplicationFrameHost.exe.
static bool clip_exe_for_window(HWND w, char *out, size_t cap, DWORD *pid_out) {
    if (!w) return false;
    DWORD pid = 0u;
    GetWindowThreadProcessId(w, &pid);
    if (pid_out) *pid_out = pid;
    if (!clip_exe_for_pid(pid, out, cap)) return false;
    if (clip_ascii_ieq(out, "ApplicationFrameHost.exe")) {
        DWORD app_pid = clip_hosted_app_pid(w, pid);
        if (app_pid != 0u) {
            char app_exe[256];
            if (clip_exe_for_pid(app_pid, app_exe, sizeof(app_exe))) {
                size_t n = strlen(app_exe);
                if (n < cap) memcpy(out, app_exe, n + 1u);
            }
        }
    }
    return true;
}

// Keep aligned with default_clip_ignored_apps() in src/clipboard/clip_policy.blood.
static bool clip_exe_is_password_manager(const char *exe) {
    static const char *const kDeny[] = {
        "1password.exe", "1password7.exe", "1password8.exe", "1password-beta.exe",
        "keepass.exe", "keepass2.exe", "keepassxc.exe", "keepassxc-proxy.exe",
        "bitwarden.exe", "lastpass.exe", "dashlane.exe", "enpass.exe",
        "keeper.exe", "keepersecurity.exe", "roboform.exe", "stickypassword.exe",
        "sticky_password.exe", "passwords.exe", "deadbolt.exe", "protonpass.exe",
        "nordpass.exe", "buttercup.exe", "pass.exe",
        NULL
    };
    if (!exe || !exe[0]) return false;
    for (int i = 0; kDeny[i]; i++) {
        if (clip_ascii_ieq(exe, kDeny[i])) return true;
    }
    return false;
}

// Shared by the Windows accessibility clients. Fail closed if process identity is unknown.
bool switchblade_win_source(HWND window, char *exe, size_t cap, DWORD *pid) {
    return clip_exe_for_window(window, exe, cap, pid) && *pid != GetCurrentProcessId() &&
           !clip_exe_is_password_manager(exe);
}

static void clip_exe_stem(const char *exe, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    size_t n = strlen(exe);
    if (n >= 4u && clip_ascii_ieq(exe + n - 4u, ".exe")) n -= 4u;
    if (n >= cap) n = cap - 1u;
    memcpy(out, exe, n);
    out[n] = 0;
}

// ============================================================================
// Concealed-secret formats (Windows 10/11 clipboard history + cross-platform markers)
// ============================================================================
static bool clip_can_include_history_allows(void) {
    UINT fmt = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    if (!fmt || !IsClipboardFormatAvailable(fmt)) return true;
    HANDLE h = GetClipboardData(fmt);
    if (!h || GlobalSize(h) < sizeof(DWORD)) return false;
    const DWORD *p = (const DWORD *)GlobalLock(h);
    bool allows = true;
    if (p) {
        allows = (*p != 0u);
        GlobalUnlock(h);
    } else {
        allows = false;
    }
    return allows;
}

// Requires an open clipboard.
static bool clip_clipboard_blocked_for_locked(bool for_paste) {
    SbWinClipSignals sig = {
        .has_paste_block_format = false,
        .has_monitor_exclude_format = false,
        .history_allows = true,
        .owner_is_self = false,
        .owner_is_password_manager = false,
    };
    UINT fmt = 0u;
    while ((fmt = EnumClipboardFormats(fmt)) != 0u) {
        if (fmt < 0xC000u) continue;
        wchar_t wname[128];
        int n = GetClipboardFormatNameW(fmt, wname, (int)(sizeof(wname) / sizeof(wname[0])));
        if (n <= 0 || (size_t)n >= sizeof(wname) / sizeof(wname[0])) continue;
        char name[128];
        int i = 0;
        for (; i < n && wname[i] != 0; i++) {
            name[i] = (unsigned int)wname[i] <= 0x7Fu ? (char)wname[i] : '?';
        }
        name[i] = 0;
        if (sb_win_clip_format_blocks_paste(name)) {
            sig.has_paste_block_format = true;
            break;
        }
        if (!for_paste && sb_win_clip_format_excludes_monitor(name)) {
            sig.has_monitor_exclude_format = true;
            break;
        }
    }
    // CanUploadToCloudClipboard == 0 alone is intentionally not blocked here: per Microsoft's
    // clipboard-format contract it opts out of cloud sync while still permitting local history,
    // and Switchblade's clipboard history stays strictly local.
    if (!for_paste && !sig.has_paste_block_format && !sig.has_monitor_exclude_format) {
        sig.history_allows = clip_can_include_history_allows();
    }
    if (sb_win_clip_should_block(sig, for_paste)) return true;

    HWND owner = GetClipboardOwner();
    if (!owner) owner = GetForegroundWindow();
    char exe[256];
    DWORD pid = 0u;
    if (clip_exe_for_window(owner, exe, sizeof(exe), &pid)) {
        sig.owner_is_self = (pid == GetCurrentProcessId());
        if (!sig.owner_is_self) {
            sig.owner_is_password_manager = clip_exe_is_password_manager(exe);
        }
    }
    return sb_win_clip_should_block(sig, for_paste);
}

// Requires an open clipboard.
static bool clip_clipboard_blocked_locked(void) {
    return clip_clipboard_blocked_for_locked(false);
}

static void clip_note_source_from_owner(void) {
    HWND owner = GetClipboardOwner();
    if (!owner) owner = GetForegroundWindow();
    char exe[256];
    DWORD pid = 0u;
    if (!clip_exe_for_window(owner, exe, sizeof(exe), &pid)) return;
    if (pid == GetCurrentProcessId()) return;
    char stem[256];
    clip_exe_stem(exe, stem, sizeof(stem));
    AcquireSRWLockExclusive(&g_clip_lock);
    memcpy(g_src_bundle, exe, sizeof(g_src_bundle));
    g_src_bundle[sizeof(g_src_bundle) - 1u] = 0;
    memcpy(g_src_name, stem, sizeof(g_src_name));
    g_src_name[sizeof(g_src_name) - 1u] = 0;
    ReleaseSRWLockExclusive(&g_clip_lock);
}

static bool clip_owner_is_self(void) {
    HWND owner = GetClipboardOwner();
    if (!owner) return false;
    AcquireSRWLockShared(&g_clip_lock);
    HWND self_hwnd = g_owner_hwnd;
    ReleaseSRWLockShared(&g_clip_lock);
    if (self_hwnd && owner == self_hwnd) return true;
    DWORD pid = 0u;
    return GetWindowThreadProcessId(owner, &pid) != 0u && pid == GetCurrentProcessId();
}

static void clip_mark_seen_locked(uint64_t seq, uint64_t text_hash, uint64_t img_hash) {
    g_seen_seq = seq;
    g_last_text_hash = text_hash;
    g_last_img_hash = img_hash;
    if (g_defer_img_seq == seq) g_defer_img_seq = 0u;
    if (g_text_empty_seq == seq) g_text_empty_seq = 0u;
}

static void clip_mark_seen(uint64_t seq) {
    AcquireSRWLockExclusive(&g_clip_lock);
    clip_mark_seen_locked(seq, 0u, 0u);
    ReleaseSRWLockExclusive(&g_clip_lock);
}

static uint64_t clip_seen_seq(void) {
    AcquireSRWLockShared(&g_clip_lock);
    uint64_t seq = g_seen_seq;
    ReleaseSRWLockShared(&g_clip_lock);
    return seq;
}

static void clip_set_defer_img_seq(uint64_t seq) {
    AcquireSRWLockExclusive(&g_clip_lock);
    g_defer_img_seq = seq;
    ReleaseSRWLockExclusive(&g_clip_lock);
}

// ============================================================================
// Event-driven clipboard format listener (HWND_MESSAGE + WM_CLIPBOARDUPDATE)
// ============================================================================
// Wakes the Blood event loop immediately via SWITCHBLADE_TICK_CLIPBOARD even while the
// panel is hidden (including --background launches), keeping 0% idle CPU between copies.
#define CLIP_LISTENER_CLASS    L"SwitchbladeClipListener"
#define CLIP_RETRY_TIMER_ID    1u
#define CLIP_RETRY_DELAY_MS    50u
#define CLIP_RETRY_MAX         6u
#define CLIP_WM_SCHEDULE_RETRY (WM_APP + 1u)
#define CLIP_LISTENER_READY_MS 1000u
#define CLIP_LISTENER_STOP_MS  2000u

static SRWLOCK  g_listener_lock = SRWLOCK_INIT;
static uint64_t g_listener_host = 0u;
static HWND     g_listener_hwnd = NULL;
static bool     g_listener_stopping = false;
static uint64_t g_retry_seq = 0u;
static uint32_t g_retry_count = 0u;
#ifndef CLIP_WIN_TEST_HOOKS
static HANDLE   g_listener_thread = NULL;
static HANDLE   g_listener_ready = NULL;
static DWORD    g_listener_tid = 0u;
static bool     g_listener_started = false;
static bool     g_listener_atexit_registered = false;
#endif

static void clip_listener_reset_retry(void) {
    AcquireSRWLockExclusive(&g_listener_lock);
    g_retry_seq = 0u;
    g_retry_count = 0u;
    ReleaseSRWLockExclusive(&g_listener_lock);
}

static bool clip_listener_post_wake(void) {
    AcquireSRWLockShared(&g_listener_lock);
    uint64_t host = g_listener_stopping ? 0u : g_listener_host;
    ReleaseSRWLockShared(&g_listener_lock);
    if (host == 0u) return false;
    return blood_ui_post_event(host, (uint64_t)SWITCHBLADE_EV_TICK, 0u,
                               (int64_t)SWITCHBLADE_TICK_CLIPBOARD, 0) != 0u;
}

static void clip_listener_schedule_retry(uint64_t seq) {
    HWND hwnd = NULL;
    bool arm = false;
    AcquireSRWLockExclusive(&g_listener_lock);
    if (!g_listener_stopping) {
        if (seq != g_retry_seq) {
            g_retry_seq = seq;
            g_retry_count = 0u;
        }
        if (g_retry_count < CLIP_RETRY_MAX) {
            g_retry_count++;
            hwnd = g_listener_hwnd;
            arm = true;
        }
    }
    ReleaseSRWLockExclusive(&g_listener_lock);
    if (arm && hwnd) {
        (void)PostMessageW(hwnd, CLIP_WM_SCHEDULE_RETRY, 0u, 0);
    }
}

static LRESULT CALLBACK clip_listener_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLIPBOARDUPDATE: {
            (void)KillTimer(hwnd, CLIP_RETRY_TIMER_ID);
            uint64_t seq = GetClipboardSequenceNumber();
            if (seq != 0u && seq == clip_seen_seq()) return 0;
            clip_listener_reset_retry();
            if (!clip_listener_post_wake()) {
                clip_listener_schedule_retry(seq);
            }
            return 0;
        }
        case CLIP_WM_SCHEDULE_RETRY: {
            AcquireSRWLockShared(&g_listener_lock);
            bool stopping = g_listener_stopping;
            ReleaseSRWLockShared(&g_listener_lock);
            if (!stopping) {
                (void)SetTimer(hwnd, CLIP_RETRY_TIMER_ID, CLIP_RETRY_DELAY_MS, NULL);
            }
            return 0;
        }
        case WM_TIMER:
            if (wp == CLIP_RETRY_TIMER_ID) {
                (void)KillTimer(hwnd, CLIP_RETRY_TIMER_ID);
                uint64_t seq = GetClipboardSequenceNumber();
                if (seq == 0u || seq != clip_seen_seq()) {
                    if (!clip_listener_post_wake()) {
                        clip_listener_schedule_retry(seq);
                    }
                }
                return 0;
            }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            (void)KillTimer(hwnd, CLIP_RETRY_TIMER_ID);
            (void)RemoveClipboardFormatListener(hwnd);
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

#ifndef CLIP_WIN_TEST_HOOKS
static DWORD WINAPI clip_listener_thread_fn(LPVOID arg) {
    (void)arg;
    // Create the thread message queue before signaling ready so PostThreadMessageW(WM_QUIT) succeeds.
    MSG msg;
    (void)PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);

    HINSTANCE hinst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = clip_listener_wndproc;
    wc.hInstance = hinst;
    wc.lpszClassName = CLIP_LISTENER_CLASS;
    (void)RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0u, CLIP_LISTENER_CLASS, L"", 0u, 0, 0, 0, 0,
                                HWND_MESSAGE, NULL, hinst, NULL);
    if (hwnd && !AddClipboardFormatListener(hwnd)) {
        DestroyWindow(hwnd);
        hwnd = NULL;
    }

    AcquireSRWLockExclusive(&g_listener_lock);
    bool stopping = g_listener_stopping;
    if (hwnd && !stopping) g_listener_hwnd = hwnd;
    HANDLE ready = g_listener_ready;
    ReleaseSRWLockExclusive(&g_listener_lock);

    if (ready) (void)SetEvent(ready);
    if (!hwnd) return 0u;
    if (stopping) {
        DestroyWindow(hwnd);
        return 0u;
    }

    while (GetMessageW(&msg, NULL, 0u, 0u) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    AcquireSRWLockExclusive(&g_listener_lock);
    if (g_listener_hwnd == hwnd) g_listener_hwnd = NULL;
    ReleaseSRWLockExclusive(&g_listener_lock);
    if (IsWindow(hwnd)) DestroyWindow(hwnd);
    return 0u;
}

static void clip_listener_shutdown(void) {
    AcquireSRWLockExclusive(&g_listener_lock);
    g_listener_stopping = true;
    g_listener_host = 0u;
    HANDLE thread = g_listener_thread;
    HANDLE ready = g_listener_ready;
    DWORD tid = g_listener_tid;
    HWND hwnd = g_listener_hwnd;
    ReleaseSRWLockExclusive(&g_listener_lock);

    if (!thread) {
        if (ready) {
            CloseHandle(ready);
            AcquireSRWLockExclusive(&g_listener_lock);
            g_listener_ready = NULL;
            ReleaseSRWLockExclusive(&g_listener_lock);
        }
        return;
    }
    // Skip self-join if process exit was triggered from the listener thread.
    if (tid != 0u && tid == GetCurrentThreadId()) return;

    if (!hwnd && ready) {
        (void)WaitForSingleObject(ready, CLIP_LISTENER_READY_MS);
        AcquireSRWLockShared(&g_listener_lock);
        hwnd = g_listener_hwnd;
        ReleaseSRWLockShared(&g_listener_lock);
    }
    if (hwnd) {
        (void)PostMessageW(hwnd, WM_CLOSE, 0u, 0);
    } else if (tid != 0u) {
        (void)PostThreadMessageW(tid, WM_QUIT, 0u, 0);
    }
    if (WaitForSingleObject(thread, CLIP_LISTENER_STOP_MS) == WAIT_OBJECT_0) {
        CloseHandle(thread);
        if (ready) CloseHandle(ready);
        AcquireSRWLockExclusive(&g_listener_lock);
        g_listener_thread = NULL;
        g_listener_ready = NULL;
        g_listener_hwnd = NULL;
        g_listener_tid = 0u;
        ReleaseSRWLockExclusive(&g_listener_lock);
    }
}
#endif

static void clip_listener_ensure(uint64_t host) {
    if (host == 0u) return;
#ifdef CLIP_WIN_TEST_HOOKS
    if (!ui_win_hwnd_for_host(host)) return;
    AcquireSRWLockExclusive(&g_listener_lock);
    if (!g_listener_stopping) g_listener_host = host;
    ReleaseSRWLockExclusive(&g_listener_lock);
#else
    AcquireSRWLockShared(&g_listener_lock);
    bool already = g_listener_stopping || (g_listener_started && g_listener_host == host);
    ReleaseSRWLockShared(&g_listener_lock);
    if (already) return;

    // Never attach a real clipboard listener to headless or invalid hosts.
    if (!ui_win_hwnd_for_host(host)) return;

    HANDLE wait_ready = NULL;
    bool register_atexit = false;
    AcquireSRWLockExclusive(&g_listener_lock);
    if (!g_listener_stopping) {
        g_listener_host = host;
        if (!g_listener_started) {
            HANDLE ready = CreateEventW(NULL, TRUE, FALSE, NULL);
            g_listener_ready = ready;
            DWORD tid = 0u;
            HANDLE thread = CreateThread(NULL, 0u, clip_listener_thread_fn, NULL, 0u, &tid);
            if (thread) {
                g_listener_thread = thread;
                g_listener_tid = tid;
                g_listener_started = true;
                wait_ready = ready;
                if (!g_listener_atexit_registered) {
                    g_listener_atexit_registered = true;
                    register_atexit = true;
                }
            } else {
                g_listener_ready = NULL;
                if (ready) CloseHandle(ready);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_listener_lock);

    if (register_atexit) (void)atexit(clip_listener_shutdown);
    if (wait_ready) (void)WaitForSingleObject(wait_ready, CLIP_LISTENER_READY_MS);
#endif
}

// ============================================================================
// Text clipboard
// ============================================================================
// Resolve the panel HWND so EmptyClipboard assigns a real owner instead of NULL.
// Also caches the latest live panel HWND for hostless callers such as clipboard_set_secret.
static HWND clip_owner_hwnd(uint64_t host) {
    HWND w = NULL;
    if (host != 0u) {
        w = (HWND)ui_win_hwnd_for_host(host);
        if (w && IsWindow(w)) {
            AcquireSRWLockExclusive(&g_clip_lock);
            g_owner_hwnd = w;
            ReleaseSRWLockExclusive(&g_clip_lock);
            return w;
        }
        return NULL;
    }
    AcquireSRWLockShared(&g_clip_lock);
    w = g_owner_hwnd;
    ReleaseSRWLockShared(&g_clip_lock);
    return (w && IsWindow(w)) ? w : NULL;
}

// 11 sleeps (12 attempts total), 140 ms cumulative backoff.
static const DWORD kClipOpenBackoffMs[] = { 2u, 4u, 6u, 8u, 10u, 12u, 16u, 18u, 20u, 22u, 22u };

// Another process (clipboard manager, browser, shell) can hold the clipboard open briefly.
static bool clip_open_clipboard(HWND owner) {
    if (OpenClipboard(owner)) return true;
    for (size_t i = 0u; i < sizeof(kClipOpenBackoffMs) / sizeof(kClipOpenBackoffMs[0]); i++) {
        Sleep(kClipOpenBackoffMs[i]);
        if (OpenClipboard(owner)) return true;
    }
    return false;
}

typedef enum {
    CLIP_TEXT_EMPTY = 0,
    CLIP_TEXT_OK = 1,
    CLIP_TEXT_BLOCKED = 2,
    CLIP_TEXT_BUSY = 3,
} ClipTextResult;

static uint64_t clip_read_text(uint8_t *buf, uint64_t cap, ClipTextResult *status, bool *has_image,
                               bool for_paste) {
    if (status) *status = CLIP_TEXT_EMPTY;
    if (has_image) *has_image = false;
    if (!buf || cap < 2u) return 0u;
    if (!clip_open_clipboard(NULL)) {
        if (status) *status = CLIP_TEXT_BUSY;
        return 0u;
    }
    if (clip_clipboard_blocked_for_locked(for_paste)) {
        if (status) *status = CLIP_TEXT_BLOCKED;
        CloseClipboard();
        return 0u;
    }
    if (has_image) {
        UINT png = RegisterClipboardFormatW(L"PNG");
        *has_image = IsClipboardFormatAvailable(CF_DIB) || IsClipboardFormatAvailable(CF_DIBV5) ||
                     (png != 0u && IsClipboardFormatAvailable(png));
    }
    uint64_t n = 0u;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        SIZE_T bytes = GlobalSize(h);
        const wchar_t *w = (const wchar_t *)GlobalLock(h);
        if (w) {
            size_t wchars = clip_wcsnlen(w, (size_t)(bytes / sizeof(wchar_t)));
            n = clip_utf8_from_utf16(w, wchars, buf, cap);
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    if (n > 0u && status) *status = CLIP_TEXT_OK;
    return n;
}

uint64_t switchblade_mac_read_clipboard(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap < 2u) return 0u;
    return clip_read_text(buf, cap, NULL, NULL, false);
}

uint64_t switchblade_mac_read_clipboard_for_paste(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap < 2u) return 0u;
    return clip_read_text(buf, cap, NULL, NULL, true);
}

static HGLOBAL clip_hglobal(const void *data, size_t len) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, len ? len : 1u);
    if (!h) return NULL;
    void *p = GlobalLock(h);
    if (!p) {
        GlobalFree(h);
        return NULL;
    }
    if (len && data) memcpy(p, data, len);
    else *(uint8_t *)p = 0;
    GlobalUnlock(h);
    return h;
}

// Requires an open clipboard whose contents were just emptied.
static bool clip_put_format_locked(UINT fmt, const void *data, size_t len) {
    if (!fmt) return false;
    HGLOBAL h = clip_hglobal(data, len);
    if (!h) return false;
    if (!SetClipboardData(fmt, h)) {
        GlobalFree(h);
        return false;
    }
    return true;
}

static void clip_put_secret_markers_locked(void) {
    static const uint8_t kEmpty[1] = { 0 };
    static const wchar_t *const kMac[] = {
        L"org.nspasteboard.ConcealedType",
        L"org.nspasteboard.TransientType",
        L"org.nspasteboard.AutoGeneratedType",
    };
    DWORD zero = 0u;
    UINT f = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    (void)clip_put_format_locked(f, kEmpty, sizeof(kEmpty));
    f = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    (void)clip_put_format_locked(f, &zero, sizeof(zero));
    f = RegisterClipboardFormatW(L"CanUploadToCloudClipboard");
    (void)clip_put_format_locked(f, &zero, sizeof(zero));
    f = RegisterClipboardFormatW(L"Clipboard Viewer Ignore");
    (void)clip_put_format_locked(f, kEmpty, sizeof(kEmpty));
    for (size_t i = 0; i < sizeof(kMac) / sizeof(kMac[0]); i++) {
        f = RegisterClipboardFormatW(kMac[i]);
        (void)clip_put_format_locked(f, kEmpty, sizeof(kEmpty));
    }
    f = RegisterClipboardFormatW(L"x-kde-passwordManagerHint");
    (void)clip_put_format_locked(f, "secret", 7u);
}

// Keep the complete native CF_HTML header: its offsets are relative to the start of the payload.
#define CLIP_RICH_CAP (256u * 1024u)
static UINT clip_rich_format(uint64_t fmt) {
    return RegisterClipboardFormatW(fmt == 0 ? L"Rich Text Format" : L"HTML Format");
}

uint64_t switchblade_mac_clipboard_read_rich(uint64_t host, uint64_t fmt, uint8_t *out, uint64_t cap) {
    if (!host || fmt > 1 || !out || !cap) return 0;
    uint64_t seq = clip_seen_seq();
    if (!seq || seq != GetClipboardSequenceNumber() || !clip_open_clipboard(NULL)) return 0;
    size_t n = 0;
    UINT type = clip_rich_format(fmt);
    if (type && seq == GetClipboardSequenceNumber() && !clip_clipboard_blocked_locked()) {
        HANDLE data = GetClipboardData(type);
        SIZE_T size = data ? GlobalSize(data) : 0;
        const uint8_t *p = size ? GlobalLock(data) : NULL;
        if (p) {
            // GlobalSize includes allocation padding; an oversized flavor is dropped whole.
            size_t limit = cap < CLIP_RICH_CAP ? (size_t)cap : CLIP_RICH_CAP;
            const uint8_t *end = memchr(p, 0, size > limit ? limit + 1 : size);
            size_t len = end ? (size_t)(end - p) : size;
            if (len <= limit && seq == GetClipboardSequenceNumber()) {
                memcpy(out, p, len);
                n = len;
            }
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return n;
}

static void clip_put_rich_locked(uint64_t fmt, const uint8_t *data, uint64_t len) {
    if (!data || !len || len > CLIP_RICH_CAP || memchr(data, 0, (size_t)len)) return;
    UINT type = clip_rich_format(fmt);
    if (!type) return;
    bool wrap_html = (fmt == 1u) && !sb_win_clip_has_cf_html_header(data, (size_t)len);
    size_t out_len = wrap_html ? sb_win_clip_cf_html_size((size_t)len) : (size_t)len;
    if (out_len == 0u) return;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, out_len + 1u);
    if (!h) return;
    void *p = GlobalLock(h);
    if (p) {
        bool ok = true;
        if (wrap_html) {
            ok = sb_win_clip_format_cf_html(data, (size_t)len, (uint8_t *)p, out_len + 1u) == out_len;
        } else {
            memcpy(p, data, (size_t)len);
        }
        GlobalUnlock(h);
        if (ok && SetClipboardData(type, h)) return;
    }
    GlobalFree(h);
}

// CF_UNICODETEXT requires CRLF line endings; expand bare LF bytes to CRLF without
// doubling existing CRLF pairs. Returns NULL with *failed == false when no bare LF
// is present so the caller can reuse `text` without allocating.
static uint8_t *clip_normalize_crlf_utf8(const uint8_t *text, size_t text_len,
                                         size_t *out_len, bool *failed) {
    *out_len = 0u;
    *failed = false;
    size_t extra = 0u;
    for (size_t i = 0u; i < text_len; i++) {
        if (text[i] == '\n' && (i == 0u || text[i - 1u] != '\r')) extra++;
    }
    if (extra == 0u) return NULL;
    if (extra > (size_t)INT32_MAX - text_len) {
        *failed = true;
        return NULL;
    }
    size_t total = text_len + extra;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) {
        *failed = true;
        return NULL;
    }
    size_t o = 0u;
    for (size_t i = 0u; i < text_len; i++) {
        if (text[i] == '\n' && (i == 0u || text[i - 1u] != '\r')) buf[o++] = '\r';
        buf[o++] = text[i];
    }
    *out_len = o;
    return buf;
}

static uint64_t clip_write_text_internal(HWND owner, const uint8_t *text, uint64_t text_len, bool secret,
                                         const uint8_t *rtf, uint64_t rtf_len,
                                         const uint8_t *html, uint64_t html_len) {
    if (!text || text_len == 0u || text_len > CLIP_TEXT_CAP) return 0u;
    size_t norm_len = 0u;
    bool norm_failed = false;
    uint8_t *norm = clip_normalize_crlf_utf8(text, (size_t)text_len, &norm_len, &norm_failed);
    if (norm_failed) return 0u;
    const uint8_t *src = norm ? norm : text;
    size_t src_len = norm ? norm_len : (size_t)text_len;

    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)src_len, NULL, 0);
    HGLOBAL h = NULL;
    if (need > 0) {
        h = GlobalAlloc(GMEM_MOVEABLE, ((size_t)need + 1u) * sizeof(wchar_t));
        if (h) {
            wchar_t *w = (wchar_t *)GlobalLock(h);
            if (!w || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)src_len, w, need) != need) {
                if (w) GlobalUnlock(h);
                GlobalFree(h);
                h = NULL;
            } else {
                w[need] = 0;
                GlobalUnlock(h);
            }
        }
    }
    uint64_t hash = h ? clip_fnv1a_bytes(src, src_len) : 0u;
    if (norm) {
        if (secret) SecureZeroMemory(norm, norm_len);
        free(norm);
    }
    if (!h) return 0u;

    if (!clip_open_clipboard(owner)) {
        GlobalFree(h);
        return 0u;
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        GlobalFree(h);
        return 0u;
    }
    bool ok = SetClipboardData(CF_UNICODETEXT, h) != NULL;
    if (!ok) GlobalFree(h);
    if (ok && secret) clip_put_secret_markers_locked();
    if (ok && !secret) {
        clip_put_rich_locked(0, rtf, rtf_len);
        clip_put_rich_locked(1, html, html_len);
    }
    uint64_t seq = GetClipboardSequenceNumber();
    CloseClipboard();
    if (!ok) return 0u;
    // CloseClipboard may synthesize CF_TEXT/CF_OEMTEXT/CF_LOCALE and bump the sequence number.
    if (GetClipboardOwner() == owner) {
        uint64_t post_seq = GetClipboardSequenceNumber();
        if (post_seq != 0u) seq = post_seq;
    }
    AcquireSRWLockExclusive(&g_clip_lock);
    clip_mark_seen_locked(seq, hash, 0u);
    ReleaseSRWLockExclusive(&g_clip_lock);
    return 1u;
}

uint64_t switchblade_mac_write_clipboard(uint64_t host, const uint8_t *text, uint64_t text_len) {
    return clip_write_text_internal(clip_owner_hwnd(host), text, text_len, false, NULL, 0, NULL, 0);
}

uint64_t switchblade_mac_write_clipboard_rich(uint64_t host, const uint8_t *text, uint64_t text_len,
                                             const uint8_t *rtf, uint64_t rtf_len,
                                             const uint8_t *html, uint64_t html_len) {
    if (!host) return 0;
    return clip_write_text_internal(clip_owner_hwnd(host), text, text_len, false, rtf, rtf_len, html, html_len);
}

uint64_t switchblade_mac_clipboard_set_secret(const uint8_t *text, uint64_t text_len) {
    return clip_write_text_internal(clip_owner_hwnd(0u), text, text_len, true, NULL, 0, NULL, 0);
}

uint64_t switchblade_mac_clipboard_sync(uint64_t host) {
    (void)clip_owner_hwnd(host);
    // Start the listener before snapshotting the sequence number so copies during --background
    // boot cannot slip between the initial sync and AddClipboardFormatListener registration.
    clip_listener_ensure(host);
    uint8_t tmp[4096];
    uint64_t n = clip_read_text(tmp, sizeof(tmp), NULL, NULL, false);
    uint64_t hash = n > 0u ? clip_fnv1a_bytes(tmp, (size_t)n) : 0u;
    uint64_t seq = GetClipboardSequenceNumber();
    AcquireSRWLockExclusive(&g_clip_lock);
    clip_mark_seen_locked(seq, hash, 0u);
    ReleaseSRWLockExclusive(&g_clip_lock);
    clip_listener_reset_retry();
    return 1u;
}

uint64_t switchblade_mac_clipboard_poll(uint64_t host, uint8_t *buf, uint64_t cap) {
    clip_listener_ensure(host);
    if (!buf || cap < 2u) return 0u;
    uint64_t seq = GetClipboardSequenceNumber();
    uint64_t seen = clip_seen_seq();
    if (seq != 0u && seq == seen) return 0u;

    ClipTextResult status = CLIP_TEXT_EMPTY;
    bool has_image = false;
    uint64_t n = clip_read_text(buf, cap, &status, &has_image, false);
    // Leave seq unseen when another process holds the clipboard and schedule a short retry.
    if (status == CLIP_TEXT_BUSY) {
        clip_set_defer_img_seq(seq);
        clip_listener_schedule_retry(seq);
        return 0u;
    }
    if (status == CLIP_TEXT_BLOCKED) {
        clip_mark_seen(seq);
        clip_listener_reset_retry();
        return 0u;
    }
    if (n == 0u) {
        if (!has_image) {
            clip_mark_seen(seq);
            clip_listener_reset_retry();
        } else {
            AcquireSRWLockExclusive(&g_clip_lock);
            if (g_defer_img_seq == seq) g_defer_img_seq = 0u;
            g_text_empty_seq = seq;
            ReleaseSRWLockExclusive(&g_clip_lock);
        }
        return 0u;
    }
    bool self_owned = clip_owner_is_self();
    // TOCTOU guard: the owner may have republished inside the read window.
    // Leave seq2 unseen and schedule a retry so the next poll captures the newer copy.
    uint64_t seq2 = GetClipboardSequenceNumber();
    if (seq2 != seq) {
        clip_set_defer_img_seq(seq2);
        clip_listener_schedule_retry(seq2);
        return 0u;
    }
    uint64_t h = clip_fnv1a_bytes(buf, (size_t)n);
    bool fresh = false;
    AcquireSRWLockExclusive(&g_clip_lock);
    if (seq == 0u || seq != g_seen_seq) {
        // Every new sequence from another app is a fresh copy (even if identical to the last
        // text, e.g. after a delete, an image clip, or copying from a second app). Fall back to
        // hash dedup only for self-owned echoes or when the sequence number is unavailable (0).
        fresh = (seq != 0u && !self_owned) || h != g_last_text_hash;
    }
    clip_mark_seen_locked(seq, h, 0u);
    ReleaseSRWLockExclusive(&g_clip_lock);
    clip_listener_reset_retry();
    if (!fresh) return 0u;
    clip_note_source_from_owner();
    return n;
}

// ============================================================================
// WIC helpers (CF_DIB/"PNG" -> PNG bytes, PNG file -> CF_DIB + "PNG")
// ============================================================================
typedef struct {
    IWICImagingFactory *factory;
    bool com_uninit;
} ClipWic;

static bool clip_wic_open(ClipWic *c) {
    memset(c, 0, sizeof(*c));
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (hr == RPC_E_CHANGED_MODE) {
        // Another apartment (MTA) already owns the thread; WIC works there too.
    } else if (FAILED(hr)) {
        return false;
    } else {
        c->com_uninit = true;
    }
    hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IWICImagingFactory, (void **)&c->factory);
    if (FAILED(hr) || !c->factory) {
        c->factory = NULL;
        if (c->com_uninit) {
            CoUninitialize();
            c->com_uninit = false;
        }
        return false;
    }
    return true;
}

static void clip_wic_close(ClipWic *c) {
    if (c->factory) {
        c->factory->lpVtbl->Release(c->factory);
        c->factory = NULL;
    }
    if (c->com_uninit) {
        CoUninitialize();
        c->com_uninit = false;
    }
}

static IStream *clip_stream_from_bytes(const uint8_t *data, size_t len) {
    if (!data || len == 0u) return NULL;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, len);
    if (!h) return NULL;
    void *p = GlobalLock(h);
    if (!p) {
        GlobalFree(h);
        return NULL;
    }
    memcpy(p, data, len);
    GlobalUnlock(h);
    IStream *stream = NULL;
    if (FAILED(CreateStreamOnHGlobal(h, TRUE, &stream))) {
        GlobalFree(h);
        return NULL;
    }
    return stream;
}

typedef struct {
    IStream *stream;
    IWICBitmapDecoder *decoder;
    IWICBitmapFrameDecode *frame;
} ClipWicFrame;

static void clip_wic_frame_close(ClipWicFrame *f) {
    if (f->frame) {
        f->frame->lpVtbl->Release(f->frame);
        f->frame = NULL;
    }
    if (f->decoder) {
        f->decoder->lpVtbl->Release(f->decoder);
        f->decoder = NULL;
    }
    if (f->stream) {
        f->stream->lpVtbl->Release(f->stream);
        f->stream = NULL;
    }
}

static bool clip_wic_frame_open(ClipWic *wic, const uint8_t *data, size_t len, ClipWicFrame *out) {
    memset(out, 0, sizeof(*out));
    out->stream = clip_stream_from_bytes(data, len);
    if (!out->stream) return false;
    HRESULT hr = wic->factory->lpVtbl->CreateDecoderFromStream(
        wic->factory, out->stream, NULL, WICDecodeMetadataCacheOnDemand, &out->decoder);
    if (FAILED(hr)) {
        clip_wic_frame_close(out);
        return false;
    }
    hr = out->decoder->lpVtbl->GetFrame(out->decoder, 0, &out->frame);
    if (FAILED(hr)) {
        clip_wic_frame_close(out);
        return false;
    }
    return true;
}

static bool clip_wic_encode_png(IWICImagingFactory *factory, IWICBitmapSource *src, uint8_t **out, size_t *out_len,
                                bool *out_too_large) {
    *out = NULL;
    *out_len = 0u;
    if (out_too_large) *out_too_large = false;
    IStream *mem = NULL;
    if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &mem)) || !mem) return false;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *fr = NULL;
    bool ok = false;
    if (SUCCEEDED(factory->lpVtbl->CreateEncoder(factory, &GUID_ContainerFormatPng, NULL, &enc)) && enc) {
        if (SUCCEEDED(enc->lpVtbl->Initialize(enc, mem, WICBitmapEncoderNoCache))) {
            if (SUCCEEDED(enc->lpVtbl->CreateNewFrame(enc, &fr, NULL)) && fr) {
                if (SUCCEEDED(fr->lpVtbl->Initialize(fr, NULL))) {
                    UINT w = 0u;
                    UINT h = 0u;
                    if (SUCCEEDED(src->lpVtbl->GetSize(src, &w, &h)) && w > 0u && h > 0u) {
                        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                        if (SUCCEEDED(fr->lpVtbl->SetSize(fr, w, h)) &&
                            SUCCEEDED(fr->lpVtbl->SetPixelFormat(fr, &fmt)) &&
                            SUCCEEDED(fr->lpVtbl->WriteSource(fr, src, NULL)) &&
                            SUCCEEDED(fr->lpVtbl->Commit(fr)) &&
                            SUCCEEDED(enc->lpVtbl->Commit(enc))) {
                            ok = true;
                        }
                    }
                }
            }
        }
    }
    if (fr) fr->lpVtbl->Release(fr);
    if (enc) enc->lpVtbl->Release(enc);
    if (ok) {
        STATSTG st;
        memset(&st, 0, sizeof(st));
        HGLOBAL hg = NULL;
        ok = false;
        bool got_stat = SUCCEEDED(mem->lpVtbl->Stat(mem, &st, STATFLAG_NONAME));
        if (got_stat && st.cbSize.QuadPart > (ULONGLONG)CLIP_IMAGE_CAP && out_too_large) {
            *out_too_large = true;
        }
        if (got_stat &&
            st.cbSize.QuadPart > 0 &&
            st.cbSize.QuadPart <= (ULONGLONG)CLIP_IMAGE_CAP &&
            SUCCEEDED(GetHGlobalFromStream(mem, &hg)) && hg) {
            void *d = GlobalLock(hg);
            if (d) {
                size_t n = (size_t)st.cbSize.QuadPart;
                uint8_t *buf = (uint8_t *)malloc(n);
                if (buf) {
                    memcpy(buf, d, n);
                    *out = buf;
                    *out_len = n;
                    ok = true;
                }
                GlobalUnlock(hg);
            }
        }
    }
    mem->lpVtbl->Release(mem);
    return ok;
}

static bool clip_wic_to_bgra(IWICImagingFactory *factory, IWICBitmapSource *src,
                             uint8_t **out, uint32_t *out_w, uint32_t *out_h) {
    UINT w = 0u;
    UINT h = 0u;
    if (FAILED(src->lpVtbl->GetSize(src, &w, &h)) || w == 0u || h == 0u || w > 16384u || h > 16384u) return false;
    uint64_t stride = (uint64_t)w * 4u;
    uint64_t n = stride * (uint64_t)h;
    if (n == 0u || n > CLIP_DIB_CAP) return false;
    IWICFormatConverter *conv = NULL;
    if (FAILED(factory->lpVtbl->CreateFormatConverter(factory, &conv)) || !conv) return false;
    bool ok = false;
    if (SUCCEEDED(conv->lpVtbl->Initialize(conv, src, &GUID_WICPixelFormat32bppBGRA,
                                           WICBitmapDitherTypeNone, NULL, 0.0,
                                           WICBitmapPaletteTypeCustom))) {
        uint8_t *buf = (uint8_t *)malloc((size_t)n);
        if (buf) {
            if (SUCCEEDED(conv->lpVtbl->CopyPixels(conv, NULL, (UINT)stride, (UINT)n, buf))) {
                *out = buf;
                *out_w = (uint32_t)w;
                *out_h = (uint32_t)h;
                ok = true;
            } else {
                free(buf);
            }
        }
    }
    conv->lpVtbl->Release(conv);
    return ok;
}

// ============================================================================
// Image bitmaps
// ============================================================================
static const uint8_t kClipPngSig[8] = { 0x89u, 'P', 'N', 'G', '\r', '\n', 0x1Au, '\n' };

static bool clip_png_dims(const uint8_t *png, size_t len, uint32_t *w, uint32_t *h) {
    if (!png || len < 33u || memcmp(png, kClipPngSig, sizeof(kClipPngSig)) != 0) return false;
    if (memcmp(png + 12u, "IHDR", 4u) != 0) return false;
    uint32_t pw = ((uint32_t)png[16] << 24) | ((uint32_t)png[17] << 16) | ((uint32_t)png[18] << 8) | (uint32_t)png[19];
    uint32_t ph = ((uint32_t)png[20] << 24) | ((uint32_t)png[21] << 16) | ((uint32_t)png[22] << 8) | (uint32_t)png[23];
    if (pw == 0u || ph == 0u || pw > 16384u || ph > 16384u) return false;
    *w = pw;
    *h = ph;
    return true;
}

static uint8_t *clip_bgra_to_dib(const uint8_t *bgra, uint32_t w, uint32_t h, size_t *out_len) {
    *out_len = 0u;
    uint64_t stride = (uint64_t)w * 4u;
    uint64_t pixels = stride * (uint64_t)h;
    uint64_t total = (uint64_t)sizeof(BITMAPV4HEADER) + pixels;
    if (w == 0u || h == 0u || total > CLIP_DIB_CAP) return NULL;
    uint8_t *mem = (uint8_t *)malloc((size_t)total);
    if (!mem) return NULL;
    BITMAPV4HEADER *v4 = (BITMAPV4HEADER *)mem;
    memset(v4, 0, sizeof(*v4));
    v4->bV4Size = (DWORD)sizeof(BITMAPV4HEADER);
    v4->bV4Width = (LONG)w;
    v4->bV4Height = (LONG)h; // positive height: bottom-up rows, like CF_DIB
    v4->bV4Planes = 1u;
    v4->bV4BitCount = 32u;
    v4->bV4V4Compression = BI_BITFIELDS;
    v4->bV4SizeImage = (DWORD)pixels;
    v4->bV4RedMask = 0x00FF0000u;
    v4->bV4GreenMask = 0x0000FF00u;
    v4->bV4BlueMask = 0x000000FFu;
    v4->bV4AlphaMask = 0xFF000000u;
    v4->bV4CSType = LCS_WINDOWS_COLOR_SPACE;
    uint8_t *dst = mem + sizeof(BITMAPV4HEADER);
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *row = bgra + (size_t)(h - 1u - y) * (size_t)stride;
        memcpy(dst + (size_t)y * (size_t)stride, row, (size_t)stride);
    }
    *out_len = (size_t)total;
    return mem;
}

static bool clip_dib_dims_ok(const BITMAPINFOHEADER *bih, bool *out_too_large) {
    if (bih->biWidth <= 0 || bih->biWidth > 16384) return false;
    if (bih->biHeight == 0 || bih->biHeight < -16384 || bih->biHeight > 16384) return false;
    uint64_t bw = (uint64_t)bih->biWidth;
    uint64_t bh = (uint64_t)(bih->biHeight < 0 ? -bih->biHeight : bih->biHeight);
    if (bw * 4u * bh > CLIP_DIB_CAP) {
        if (out_too_large) *out_too_large = true;
        return false;
    }
    return true;
}

static uint8_t *clip_bmp_from_dib(const uint8_t *dib, size_t len, size_t *out_len) {
    *out_len = 0u;
    if (!dib || len < sizeof(BITMAPINFOHEADER) || len > CLIP_DIB_CAP) return NULL;
    BITMAPINFOHEADER bih;
    memcpy(&bih, dib, sizeof(bih));
    if (bih.biSize < sizeof(BITMAPINFOHEADER) || (uint64_t)bih.biSize > (uint64_t)len) return NULL;
    if (bih.biCompression == BI_JPEG || bih.biCompression == BI_PNG) return NULL;
    if (!clip_dib_dims_ok(&bih, NULL)) return NULL;
    uint64_t extra = 0u;
    if (bih.biSize == sizeof(BITMAPINFOHEADER) && bih.biCompression == BI_BITFIELDS) extra += 12u;
    uint32_t colors = bih.biClrUsed;
    if (colors == 0u && bih.biBitCount <= 8u) colors = 1u << bih.biBitCount;
    extra += (uint64_t)colors * 4u;
    uint64_t off = (uint64_t)sizeof(BITMAPFILEHEADER) + (uint64_t)bih.biSize + extra;
    if (off > (uint64_t)len) return NULL;
    uint8_t *bmp = (uint8_t *)malloc(sizeof(BITMAPFILEHEADER) + len);
    if (!bmp) return NULL;
    BITMAPFILEHEADER fh;
    memset(&fh, 0, sizeof(fh));
    fh.bfType = 0x4D42u;
    fh.bfSize = (DWORD)(sizeof(BITMAPFILEHEADER) + len);
    fh.bfOffBits = (DWORD)off;
    memcpy(bmp, &fh, sizeof(fh));
    memcpy(bmp + sizeof(fh), dib, len);
    *out_len = sizeof(BITMAPFILEHEADER) + len;
    return bmp;
}

static uint8_t *clip_png_from_dib_bytes(const uint8_t *dib, size_t len, size_t *out_len, bool *out_too_large) {
    *out_len = 0u;
    if (out_too_large) *out_too_large = false;
    if (!dib || len < sizeof(BITMAPINFOHEADER)) return NULL;
    if (len > CLIP_DIB_CAP) {
        if (out_too_large) *out_too_large = true;
        return NULL;
    }
    BITMAPINFOHEADER bih;
    memcpy(&bih, dib, sizeof(bih));
    if (bih.biSize < sizeof(BITMAPINFOHEADER) || (uint64_t)bih.biSize > (uint64_t)len) return NULL;
    if (bih.biCompression == BI_PNG) {
        for (size_t i = (size_t)bih.biSize; i + sizeof(kClipPngSig) <= len; i++) {
            if (memcmp(dib + i, kClipPngSig, sizeof(kClipPngSig)) == 0) {
                size_t n = len - i;
                if (n > CLIP_IMAGE_CAP) {
                    if (out_too_large) *out_too_large = true;
                    return NULL;
                }
                uint8_t *png = (uint8_t *)malloc(n);
                if (!png) return NULL;
                memcpy(png, dib + i, n);
                uint32_t w = 0u;
                uint32_t h = 0u;
                if (!clip_png_dims(png, n, &w, &h)) {
                    free(png);
                    return NULL;
                }
                *out_len = n;
                return png;
            }
        }
        return NULL;
    }
    if (!clip_dib_dims_ok(&bih, out_too_large)) return NULL;
    size_t bmp_len = 0u;
    uint8_t *bmp = clip_bmp_from_dib(dib, len, &bmp_len);
    if (!bmp) return NULL;
    ClipWic wic;
    if (!clip_wic_open(&wic)) {
        free(bmp);
        return NULL;
    }
    ClipWicFrame fr;
    uint8_t *png = NULL;
    size_t png_len = 0u;
    if (clip_wic_frame_open(&wic, bmp, bmp_len, &fr)) {
        if (!clip_wic_encode_png(wic.factory, (IWICBitmapSource *)fr.frame, &png, &png_len, out_too_large)) png = NULL;
        clip_wic_frame_close(&fr);
    }
    clip_wic_close(&wic);
    free(bmp);
    if (!png) return NULL;
    uint32_t w = 0u;
    uint32_t h = 0u;
    if (!clip_png_dims(png, png_len, &w, &h)) {
        free(png);
        return NULL;
    }
    *out_len = png_len;
    return png;
}

typedef enum {
    CLIP_IMG_NONE = 0,
    CLIP_IMG_OK = 1,
    CLIP_IMG_BLOCKED = 2,
    CLIP_IMG_BUSY = 3,
    CLIP_IMG_TOO_LARGE = 4,
} ClipImgResult;

static ClipImgResult clip_read_clipboard_png(uint8_t **out_png, size_t *out_len, uint32_t *out_w, uint32_t *out_h,
                                             bool *has_text) {
    *out_png = NULL;
    *out_len = 0u;
    *out_w = 0u;
    *out_h = 0u;
    if (has_text) *has_text = false;
    if (!clip_open_clipboard(NULL)) return CLIP_IMG_BUSY;
    if (clip_clipboard_blocked_locked()) {
        CloseClipboard();
        return CLIP_IMG_BLOCKED;
    }
    if (has_text) *has_text = IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE;
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    bool raw_is_png = false;
    bool too_large = false;
    UINT png_fmt = RegisterClipboardFormatW(L"PNG");
    if (png_fmt && IsClipboardFormatAvailable(png_fmt)) {
        HANDLE h = GetClipboardData(png_fmt);
        if (h) {
            SIZE_T n = GlobalSize(h);
            const void *p = GlobalLock(h);
            if (p && n > CLIP_IMAGE_CAP) {
                too_large = true;
            } else if (p && n >= sizeof(kClipPngSig)) {
                raw = (uint8_t *)malloc((size_t)n);
                if (raw) {
                    memcpy(raw, p, (size_t)n);
                    raw_len = (size_t)n;
                    raw_is_png = true;
                }
            }
            if (p) GlobalUnlock(h);
        }
    }
    if (!raw && !too_large) {
        // Windows may advertise a synthesizable CF_DIBV5 that GetClipboardData still returns NULL for.
        HANDLE h = NULL;
        if (IsClipboardFormatAvailable(CF_DIBV5)) h = GetClipboardData(CF_DIBV5);
        if (!h && IsClipboardFormatAvailable(CF_DIB)) h = GetClipboardData(CF_DIB);
        if (h) {
            SIZE_T n = GlobalSize(h);
            const void *p = GlobalLock(h);
            if (p && n > CLIP_DIB_CAP) {
                too_large = true;
            } else if (p && n >= sizeof(BITMAPINFOHEADER)) {
                raw = (uint8_t *)malloc((size_t)n);
                if (raw) {
                    memcpy(raw, p, (size_t)n);
                    raw_len = (size_t)n;
                }
            }
            if (p) GlobalUnlock(h);
        }
    }
    CloseClipboard();
    if (!raw) return too_large ? CLIP_IMG_TOO_LARGE : CLIP_IMG_NONE;

    uint32_t w = 0u;
    uint32_t h = 0u;
    if (raw_is_png) {
        if (!clip_png_dims(raw, raw_len, &w, &h)) {
            free(raw);
            return CLIP_IMG_NONE;
        }
        *out_png = raw;
        *out_len = raw_len;
        *out_w = w;
        *out_h = h;
        return CLIP_IMG_OK;
    }
    size_t png_len = 0u;
    bool dib_too_large = false;
    uint8_t *png = clip_png_from_dib_bytes(raw, raw_len, &png_len, &dib_too_large);
    free(raw);
    if (!png) return dib_too_large ? CLIP_IMG_TOO_LARGE : CLIP_IMG_NONE;
    if (png_len > CLIP_IMAGE_CAP) {
        free(png);
        return CLIP_IMG_TOO_LARGE;
    }
    if (png_len == 0u || !clip_png_dims(png, png_len, &w, &h)) {
        free(png);
        return CLIP_IMG_NONE;
    }
    *out_png = png;
    *out_len = png_len;
    *out_w = w;
    *out_h = h;
    return CLIP_IMG_OK;
}


static uint8_t *clip_read_file_bytes(const wchar_t *path, size_t cap, size_t *out_len) {
    *out_len = 0u;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || (uint64_t)size.QuadPart > (uint64_t)cap) {
        CloseHandle(h);
        return NULL;
    }
    size_t n = (size_t)size.QuadPart;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) {
        CloseHandle(h);
        return NULL;
    }
    size_t off = 0u;
    bool ok = true;
    while (off < n) {
        DWORD chunk = (n - off) > 0x40000000u ? 0x40000000u : (DWORD)(n - off);
        DWORD got = 0u;
        if (!ReadFile(h, buf + off, chunk, &got, NULL) || got == 0u) {
            ok = false;
            break;
        }
        off += got;
    }
    CloseHandle(h);
    if (!ok || off != n) {
        free(buf);
        return NULL;
    }
    *out_len = n;
    return buf;
}

typedef struct {
    uint8_t *png;
    size_t png_len;
    uint8_t *bgra;
    uint32_t w;
    uint32_t h;
} ClipDecoded;

static void clip_decoded_free(ClipDecoded *d) {
    free(d->png);
    free(d->bgra);
    memset(d, 0, sizeof(*d));
}

static bool clip_decode_image(const uint8_t *data, size_t len, ClipDecoded *out) {
    memset(out, 0, sizeof(*out));
    ClipWic wic;
    if (!clip_wic_open(&wic)) return false;
    ClipWicFrame fr;
    if (!clip_wic_frame_open(&wic, data, len, &fr)) {
        clip_wic_close(&wic);
        return false;
    }
    UINT w = 0u;
    UINT h = 0u;
    bool ok = false;
    if (SUCCEEDED(fr.frame->lpVtbl->GetSize(fr.frame, &w, &h)) && w > 0u && h > 0u && w <= 16384u && h <= 16384u) {
        bool png_in = (len >= sizeof(kClipPngSig) && memcmp(data, kClipPngSig, sizeof(kClipPngSig)) == 0);
        if (png_in) {
            out->png = (uint8_t *)malloc(len);
            if (out->png) {
                memcpy(out->png, data, len);
                out->png_len = len;
            }
        }
        if (!out->png) {
            if (!clip_wic_encode_png(wic.factory, (IWICBitmapSource *)fr.frame, &out->png, &out->png_len, NULL)) out->png = NULL;
        }
        if (out->png) {
            uint64_t dib_total = (uint64_t)sizeof(BITMAPV4HEADER) + (uint64_t)w * 4u * (uint64_t)h;
            if (dib_total > CLIP_DIB_CAP) {
                // Keep the 96 MiB uncompressed CF_DIB cap while still allowing PNG-only copy-back
                // for recorded large or tall images (such as scrolling screenshots).
                out->w = (uint32_t)w;
                out->h = (uint32_t)h;
                ok = true;
            } else if (clip_wic_to_bgra(wic.factory, (IWICBitmapSource *)fr.frame, &out->bgra, &out->w, &out->h)) {
                ok = true;
            }
        }
    }
    if (!ok) clip_decoded_free(out);
    clip_wic_frame_close(&fr);
    clip_wic_close(&wic);
    return ok;
}

static bool clip_write_image_to_clipboard(HWND owner, const uint8_t *dib, size_t dib_len, const uint8_t *png, size_t png_len) {
    if (!clip_open_clipboard(owner)) return false;
    if (!EmptyClipboard()) {
        CloseClipboard();
        return false;
    }
    bool ok = false;
    if (dib && dib_len) {
        HGLOBAL h = clip_hglobal(dib, dib_len);
        if (h) {
            if (SetClipboardData(CF_DIB, h)) ok = true;
            else GlobalFree(h);
        }
    }
    UINT png_fmt = RegisterClipboardFormatW(L"PNG");
    if (png_fmt && png && png_len) {
        HGLOBAL h = clip_hglobal(png, png_len);
        if (h) {
            if (SetClipboardData(png_fmt, h)) ok = true;
            else GlobalFree(h);
        }
    }
    CloseClipboard();
    return ok;
}

uint64_t switchblade_mac_read_clipboard_image(uint64_t host, const uint8_t *dir, uint64_t dir_len,
                                              uint8_t *out_buf, uint64_t out_cap) {
    (void)host;
    if (!dir || dir_len == 0u || dir_len > CLIP_PATH_CAP || !out_buf || out_cap == 0u) return 0u;
    if (memchr(dir, 0, (size_t)dir_len)) return 0u;
    uint8_t *png = NULL;
    size_t png_len = 0u;
    uint32_t pw = 0u, ph = 0u;
    bool has_text = false;
    ClipImgResult r = clip_read_clipboard_png(&png, &png_len, &pw, &ph, &has_text);
    if (r == CLIP_IMG_TOO_LARGE) {
        static const char kTag[] = "!too_large";
        size_t tlen = sizeof(kTag) - 1u;
        if (png) free(png);
        if (out_cap <= tlen) return 0u;
        memcpy(out_buf, kTag, tlen);
        return (uint64_t)tlen;
    }
    if (r != CLIP_IMG_OK || !png || png_len == 0u) {
        if (png) free(png);
        return 0u;
    }
    static uint64_t s_paste_seq = 1u;
    uint64_t seq = s_paste_seq++;
    size_t path_cap = (size_t)dir_len + 64u;
    char *path = (char *)malloc(path_cap);
    if (!path) { free(png); return 0u; }
    int pwrote = snprintf(path, path_cap, "%.*s/paste-%llu.png", (int)dir_len, (const char *)dir,
                          (unsigned long long)seq);
    uint64_t result = 0u;
    if (pwrote > 0 && (uint64_t)pwrote < (uint64_t)path_cap && (uint64_t)pwrote < out_cap) {
        if (switchblade_mac_write_private_file((const uint8_t *)path, (uint64_t)pwrote,
                                               png, (uint64_t)png_len) != 0u) {
            memcpy(out_buf, path, (size_t)pwrote);
            result = (uint64_t)pwrote;
        }
    }
    free(path);
    free(png);
    return result;
}

uint64_t switchblade_mac_drop_read(uint64_t host, uint8_t *out_buf, uint64_t out_cap) {
    (void)host; (void)out_buf; (void)out_cap;
    return 0u;
}

uint64_t switchblade_mac_clipboard_poll_image(uint64_t host, const uint8_t *dir, uint64_t dir_len,
                                              uint8_t *out_buf, uint64_t out_cap) {
    clip_listener_ensure(host);
    if (!dir || dir_len == 0u || dir_len > CLIP_PATH_CAP || !out_buf || out_cap == 0u) return 0u;
    if (memchr(dir, 0, (size_t)dir_len)) return 0u;

    uint64_t seq = GetClipboardSequenceNumber();
    AcquireSRWLockShared(&g_clip_lock);
    uint64_t seen = g_seen_seq;
    uint64_t defer_seq = g_defer_img_seq;
    uint64_t text_empty_seq = g_text_empty_seq;
    ReleaseSRWLockShared(&g_clip_lock);
    if (seq != 0u && (seq == seen || seq == defer_seq)) return 0u;

    uint8_t *png = NULL;
    size_t png_len = 0u;
    uint32_t pw = 0u;
    uint32_t ph = 0u;
    bool has_text = false;
    ClipImgResult r = clip_read_clipboard_png(&png, &png_len, &pw, &ph, &has_text);
    // Leave seq unseen when another process holds the clipboard and schedule a short retry.
    if (r == CLIP_IMG_BUSY) {
        clip_listener_schedule_retry(seq);
        return 0u;
    }
    if (r == CLIP_IMG_BLOCKED) {
        clip_mark_seen(seq);
        clip_listener_reset_retry();
        return 0u;
    }
    if (r != CLIP_IMG_OK || !png) {
        // Do not consume a text-only sequence that arrived after clipboard_poll ran.
        if (has_text && (seq == 0u || seq != text_empty_seq)) {
            clip_listener_schedule_retry(seq);
            return 0u;
        }
        clip_mark_seen(seq);
        clip_listener_reset_retry();
        return 0u;
    }
    bool self_owned = clip_owner_is_self();
    // TOCTOU guard: leave a newer sequence unseen and schedule a retry so the next poll captures it.
    uint64_t seq2 = GetClipboardSequenceNumber();
    if (seq2 != seq) {
        free(png);
        clip_listener_schedule_retry(seq2);
        return 0u;
    }
    uint64_t hash = clip_fnv1a_bytes(png, png_len);
    bool fresh = false;
    AcquireSRWLockExclusive(&g_clip_lock);
    if (seq == 0u || seq != g_seen_seq) {
        fresh = (seq != 0u && !self_owned) || hash != g_last_img_hash;
    }
    clip_mark_seen_locked(seq, 0u, hash);
    ReleaseSRWLockExclusive(&g_clip_lock);
    clip_listener_reset_retry();
    if (!fresh) {
        free(png);
        return 0u;
    }
    size_t path_cap = (size_t)dir_len + 64u;
    char *path = (char *)malloc(path_cap);
    if (!path) {
        free(png);
        return 0u;
    }
    int pwrote = snprintf(path, path_cap, "%.*s/clip-%016llx.png", (int)dir_len, (const char *)dir,
                          (unsigned long long)hash);
    if (pwrote <= 0 || (uint64_t)pwrote >= (uint64_t)path_cap) {
        free(path);
        free(png);
        return 0u;
    }
    bool wrote = (sb_clip_blob_capture_enabled() && sb_clip_blob_is_clip_image_path(path, (size_t)pwrote))
        ? sb_clip_blob_put(path, (size_t)pwrote, png, png_len)
        : (switchblade_mac_write_private_file((const uint8_t *)path, (uint64_t)pwrote,
                                              png, (uint64_t)png_len) != 0u);
    uint64_t result = 0u;
    if (wrote) {
        int out_wrote = snprintf((char *)out_buf, (size_t)out_cap, "%s\t%u\t%u\t%zu", path, pw, ph, png_len);
        if (out_wrote > 0 && (uint64_t)out_wrote < out_cap) result = (uint64_t)out_wrote;
    }
    if (result) clip_note_source_from_owner();
    free(path);
    free(png);
    return result;
}

uint64_t switchblade_mac_write_clipboard_image(uint64_t host, const uint8_t *p, uint64_t pl) {
    if (!p || pl == 0u || pl >= CLIP_PATH_CAP) return 0u;
    char path[CLIP_PATH_CAP];
    if (!clip_slice_to_cstr(path, sizeof(path), p, pl)) return 0u;
    size_t file_len = 0u;
    uint8_t *file = sb_clip_blob_copy(path, strlen(path), &file_len);
    if (!file) {
        wchar_t *wpath = clip_wide_from_utf8((const uint8_t *)path, strlen(path));
        if (!wpath) return 0u;
        file = clip_read_file_bytes(wpath, CLIP_IMAGE_CAP, &file_len);
        free(wpath);
        if (!file) return 0u;
    }

    ClipDecoded img;
    bool decoded = clip_decode_image(file, file_len, &img);
    free(file);
    if (!decoded) return 0u;

    size_t dib_len = 0u;
    uint8_t *dib = img.bgra ? clip_bgra_to_dib(img.bgra, img.w, img.h, &dib_len) : NULL;
    bool ok = false;
    if (dib || !img.bgra) {
        ok = clip_write_image_to_clipboard(clip_owner_hwnd(host), dib, dib_len, img.png, img.png_len);
    }
    free(dib);
    if (ok) {
        uint64_t hash = clip_fnv1a_bytes(img.png, img.png_len);
        uint64_t seq = GetClipboardSequenceNumber();
        AcquireSRWLockExclusive(&g_clip_lock);
        clip_mark_seen_locked(seq, 0u, hash);
        ReleaseSRWLockExclusive(&g_clip_lock);
    }
    clip_decoded_free(&img);
    return ok ? 1u : 0u;
}

// ============================================================================
// CF_HDROP file copy
// ============================================================================
typedef struct {
    DWORD pFiles;
    POINT pt;
    BOOL fNC;
    BOOL fWide;
} ClipDropFiles;

_Static_assert(sizeof(ClipDropFiles) == 20, "ClipDropFiles must match Win32 DROPFILES");

#ifndef DROPEFFECT_COPY
#define DROPEFFECT_COPY 1u
#endif

uint64_t switchblade_mac_write_clipboard_file(uint64_t host, const uint8_t *p, uint64_t pl) {
    if (!p || pl == 0u || pl >= CLIP_PATH_CAP) return 0u;
    char raw[CLIP_PATH_CAP];
    if (!clip_slice_to_cstr(raw, sizeof(raw), p, pl)) return 0u;
    wchar_t *wraw = clip_wide_from_utf8((const uint8_t *)raw, strlen(raw));
    if (!wraw) return 0u;

    DWORD need = GetFullPathNameW(wraw, 0u, NULL, NULL);
    if (need == 0u) {
        free(wraw);
        return 0u;
    }
    wchar_t *wabs = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!wabs) {
        free(wraw);
        return 0u;
    }
    DWORD got = GetFullPathNameW(wraw, need, wabs, NULL);
    free(wraw);
    if (got == 0u || got >= need) {
        free(wabs);
        return 0u;
    }
    if (GetFileAttributesW(wabs) == INVALID_FILE_ATTRIBUTES) {
        free(wabs);
        return 0u;
    }

    size_t chars = wcslen(wabs);
    size_t bytes = sizeof(ClipDropFiles) + (chars + 2u) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!h) {
        free(wabs);
        return 0u;
    }
    ClipDropFiles *df = (ClipDropFiles *)GlobalLock(h);
    if (!df) {
        GlobalFree(h);
        free(wabs);
        return 0u;
    }
    memset(df, 0, sizeof(*df));
    df->pFiles = (DWORD)sizeof(ClipDropFiles);
    df->fWide = TRUE;
    wchar_t *dst = (wchar_t *)(df + 1);
    memcpy(dst, wabs, (chars + 1u) * sizeof(wchar_t));
    dst[chars + 1u] = 0;
    GlobalUnlock(h);
    free(wabs);

    if (!clip_open_clipboard(clip_owner_hwnd(host))) {
        GlobalFree(h);
        return 0u;
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        GlobalFree(h);
        return 0u;
    }
    bool ok = SetClipboardData(CF_HDROP, h) != NULL;
    if (!ok) GlobalFree(h);
    UINT effect_fmt = RegisterClipboardFormatW(L"Preferred DropEffect");
    if (ok && effect_fmt) {
        DWORD effect = (DWORD)DROPEFFECT_COPY;
        (void)clip_put_format_locked(effect_fmt, &effect, sizeof(effect));
    }
    uint64_t seq = GetClipboardSequenceNumber();
    CloseClipboard();
    if (!ok) return 0u;
    clip_mark_seen(seq);
    return 1u;
}

// ============================================================================
// Source provenance
// ============================================================================
uint64_t switchblade_mac_clipboard_source(uint64_t host, uint8_t *out_buf, uint64_t out_cap) {
    (void)host;
    if (!out_buf || out_cap == 0u) return 0u;
    char bundle[sizeof(g_src_bundle)];
    char name[sizeof(g_src_name)];
    AcquireSRWLockShared(&g_clip_lock);
    memcpy(bundle, g_src_bundle, sizeof(bundle));
    memcpy(name, g_src_name, sizeof(name));
    ReleaseSRWLockShared(&g_clip_lock);
    if (bundle[0] == 0 && name[0] == 0) return 0u;
    int wrote = snprintf((char *)out_buf, (size_t)out_cap, "%s\t%s", bundle, name);
    if (wrote <= 0) return 0u;
    return (uint64_t)wrote < out_cap ? (uint64_t)wrote : (out_cap - 1u);
}

// ============================================================================
// Paste-back: reuse the window the panel was summoned over, restore it, send paste
// ============================================================================
static bool clip_is_shell_class(const wchar_t *cls) {
    static const wchar_t *const kSkip[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
    };
    if (!cls || !cls[0]) return false;
    for (size_t i = 0u; i < sizeof(kSkip) / sizeof(kSkip[0]); i++) {
        if (_wcsicmp(cls, kSkip[i]) == 0) return true;
    }
    return false;
}

static bool clip_window_is_foreign(HWND w) {
    if (!w || !IsWindow(w) || !IsWindowVisible(w)) return false;
    DWORD pid = 0u;
    GetWindowThreadProcessId(w, &pid);
    if (pid == 0u || pid == GetCurrentProcessId()) return false;
    wchar_t cls[64];
    cls[0] = 0;
    if (GetClassNameW(w, cls, (int)(sizeof(cls) / sizeof(cls[0]))) > 0 && clip_is_shell_class(cls)) {
        return false;
    }
    // UWP shell windows (search, action center, ...) stay "visible" while cloaked.
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    return true;
}

static bool clip_window_is_legacy_console(HWND w) {
    if (!w) return false;
    wchar_t cls[64];
    cls[0] = 0;
    return GetClassNameW(w, cls, (int)(sizeof(cls) / sizeof(cls[0]))) > 0 &&
           _wcsicmp(cls, L"ConsoleWindowClass") == 0;
}

static bool clip_process_integrity(HANDLE proc, DWORD *il_out, bool *ui_access_out) {
    HANDLE tok = NULL;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) return false;
    _Alignas(TOKEN_MANDATORY_LABEL) uint8_t buf[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
    DWORD need = 0u;
    bool ok = false;
    if (GetTokenInformation(tok, TokenIntegrityLevel, buf, (DWORD)sizeof(buf), &need)) {
        const TOKEN_MANDATORY_LABEL *tml = (const TOKEN_MANDATORY_LABEL *)buf;
        if (tml->Label.Sid && IsValidSid(tml->Label.Sid)) {
            UCHAR count = *GetSidSubAuthorityCount(tml->Label.Sid);
            if (count > 0u) {
                *il_out = *GetSidSubAuthority(tml->Label.Sid, (DWORD)(count - 1u));
                ok = true;
            }
        }
    }
    if (ok && ui_access_out) {
        DWORD uia = 0u;
        DWORD uia_len = 0u;
        *ui_access_out = GetTokenInformation(tok, TokenUIAccess, &uia, sizeof(uia), &uia_len) && uia != 0u;
    }
    CloseHandle(tok);
    return ok;
}

// SendInput silently drops events directed at a higher-integrity window without setting an error.
static bool clip_target_blocked_by_uipi(HWND target) {
    if (!target) return false;
    DWORD pid = 0u;
    GetWindowThreadProcessId(target, &pid);
    if (pid == 0u || pid == GetCurrentProcessId()) return false;
    DWORD self_il = 0u;
    bool self_uia = false;
    if (!clip_process_integrity(GetCurrentProcess(), &self_il, &self_uia) || self_uia) return false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    DWORD target_il = 0u;
    bool got = clip_process_integrity(proc, &target_il, NULL);
    CloseHandle(proc);
    return got && target_il > self_il;
}

static void clip_focus_window(HWND target) {
    if (!target || !IsWindow(target)) return;
    if (GetForegroundWindow() == target) return;
    if (IsIconic(target)) ShowWindowAsync(target, SW_RESTORE);
    // The caller is a thread of the process that owns the panel (the foreground process while the
    // panel is up), so a direct SetForegroundWindow is usually granted without any queue attach.
    SetForegroundWindow(target);
    if (GetForegroundWindow() == target) return;
    // Fallback for the foreground-lock case. Attaching only ever happens after the direct attempt
    // failed, so a UI thread that momentarily does not pump can no longer hang the paste.
    HWND fg = GetForegroundWindow();
    DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, NULL) : 0u;
    DWORD my_tid = GetCurrentThreadId();
    if (fg_tid != 0u && fg_tid != my_tid) {
        if (AttachThreadInput(my_tid, fg_tid, TRUE)) {
            SetForegroundWindow(target);
            AttachThreadInput(my_tid, fg_tid, FALSE);
        }
    }
}

typedef struct {
    WORD vk;
    DWORD flags;
    bool needs_mask;
} ClipModKey;

static const ClipModKey kClipMods[] = {
    { VK_LSHIFT,   0u,                    false },
    { VK_RSHIFT,   0u,                    false },
    { VK_LCONTROL, 0u,                    false },
    { VK_RCONTROL, KEYEVENTF_EXTENDEDKEY, false },
    { VK_LMENU,    0u,                    true  },
    { VK_RMENU,    KEYEVENTF_EXTENDEDKEY, true  },
    { VK_LWIN,     KEYEVENTF_EXTENDEDKEY, true  },
    { VK_RWIN,     KEYEVENTF_EXTENDEDKEY, true  },
};

static uint32_t clip_held_modifier_mask(void) {
    uint32_t mask = 0u;
    for (size_t i = 0u; i < sizeof(kClipMods) / sizeof(kClipMods[0]); i++) {
        if (((uint16_t)GetAsyncKeyState(kClipMods[i].vk) & 0x8000u) != 0u) {
            mask |= (1u << i);
        }
    }
    return mask;
}

static void clip_set_key_input(INPUT *in, WORD vk, DWORD flags) {
    memset(in, 0, sizeof(*in));
    in->type = INPUT_KEYBOARD;
    in->ki.wVk = vk;
    in->ki.dwFlags = flags;
}

// Build the keyboard event sequence that releases any held modifiers (masking Alt/Win first so
// the menu bar or Start menu does not pop) and then sends Shift+Insert (legacy conhost) or Ctrl+V.
static size_t clip_build_paste_inputs(uint32_t held_mask, bool use_shift_insert, INPUT *out, size_t cap) {
    if (!out) return 0u;
    bool need_mask = false;
    size_t held_count = 0u;
    for (size_t i = 0u; i < sizeof(kClipMods) / sizeof(kClipMods[0]); i++) {
        if ((held_mask & (1u << i)) == 0u) continue;
        held_count++;
        if (kClipMods[i].needs_mask) need_mask = true;
    }
    size_t total = (need_mask ? 2u : 0u) + held_count + 4u;
    if (total > cap) return 0u;

    size_t n = 0u;
    if (need_mask) {
        clip_set_key_input(&out[n++], (WORD)CLIP_VK_MASK, 0u);
        clip_set_key_input(&out[n++], (WORD)CLIP_VK_MASK, KEYEVENTF_KEYUP);
    }
    for (size_t i = 0u; i < sizeof(kClipMods) / sizeof(kClipMods[0]); i++) {
        if ((held_mask & (1u << i)) == 0u) continue;
        clip_set_key_input(&out[n++], kClipMods[i].vk, kClipMods[i].flags | KEYEVENTF_KEYUP);
    }
    if (use_shift_insert) {
        clip_set_key_input(&out[n++], (WORD)VK_LSHIFT, 0u);
        clip_set_key_input(&out[n++], (WORD)VK_INSERT, KEYEVENTF_EXTENDEDKEY);
        clip_set_key_input(&out[n++], (WORD)VK_INSERT, KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP);
        clip_set_key_input(&out[n++], (WORD)VK_LSHIFT, KEYEVENTF_KEYUP);
    } else {
        clip_set_key_input(&out[n++], (WORD)VK_LCONTROL, 0u);
        clip_set_key_input(&out[n++], (WORD)'V', 0u);
        clip_set_key_input(&out[n++], (WORD)'V', KEYEVENTF_KEYUP);
        clip_set_key_input(&out[n++], (WORD)VK_LCONTROL, KEYEVENTF_KEYUP);
    }
    return n;
}

static bool clip_send_paste(HWND target) {
    if (clip_target_blocked_by_uipi(target)) {
        OutputDebugStringA("switchblade: paste-back skipped (target has higher integrity level)\n");
        return false;
    }
    INPUT in[16];
    size_t n = clip_build_paste_inputs(clip_held_modifier_mask(), clip_window_is_legacy_console(target),
                                       in, sizeof(in) / sizeof(in[0]));
    if (n == 0u) return false;
    SetLastError(0u);
    UINT sent = SendInput((UINT)n, in, (int)sizeof(INPUT));
    if (sent != (UINT)n) {
        OutputDebugStringA("switchblade: paste-back SendInput blocked or incomplete\n");
        return false;
    }
    return true;
}

// AI paste-back may take seconds. Never restore focus after the user has moved on.
bool switchblade_win_paste_current(HWND window, HWND focus, DWORD pid, DWORD sequence) {
    GUITHREADINFO info = { .cbSize = sizeof(info) };
    DWORD owner = 0;
    DWORD thread = GetWindowThreadProcessId(window, &owner);
    return thread && owner == pid && GetGUIThreadInfo(thread, &info) && info.hwndFocus == focus &&
           sequence && sequence == clip_seen_seq() && sequence == GetClipboardSequenceNumber() &&
           GetForegroundWindow() == window && clip_send_paste(window);
}

static void clip_send_lefts(uint64_t n) {
    INPUT in[CLIP_LEFT_CHUNK * 2u];
    while (n > 0u) {
        uint64_t chunk = n > CLIP_LEFT_CHUNK ? CLIP_LEFT_CHUNK : n;
        memset(in, 0, sizeof(in));
        for (uint64_t i = 0u; i < chunk; i++) {
            in[i * 2u].type = INPUT_KEYBOARD;
            in[i * 2u].ki.wVk = (WORD)VK_LEFT;
            in[i * 2u + 1u].type = INPUT_KEYBOARD;
            in[i * 2u + 1u].ki.wVk = (WORD)VK_LEFT;
            in[i * 2u + 1u].ki.dwFlags = KEYEVENTF_KEYUP;
        }
        UINT want = (UINT)(chunk * 2u);
        if (SendInput(want, in, (int)sizeof(INPUT)) != want) break;
        n -= chunk;
        if (n > 0u) Sleep(10);
    }
}

typedef struct {
    HWND target;
    uint64_t cursor_back;
} ClipPasteJob;

static DWORD WINAPI clip_paste_thread(LPVOID param) {
    ClipPasteJob job = *(ClipPasteJob *)param;
    free(param);
    Sleep(CLIP_PASTE_DELAY_MS);
    HWND target = job.target;
    if (target) {
        if (!clip_window_is_foreign(target)) return 0u;
        HWND now = GetForegroundWindow();
        if (now != target) {
            // Never inject into a different app the user switched to after invoking the paste.
            if (now && clip_window_is_foreign(now)) return 0u;
            clip_focus_window(target);
            for (unsigned i = 0u; i < CLIP_FOCUS_WAIT_STEPS && GetForegroundWindow() != target; i++) {
                Sleep(CLIP_FOCUS_WAIT_MS);
                HWND cur = GetForegroundWindow();
                if (cur && cur != target && clip_window_is_foreign(cur)) return 0u;
            }
            if (GetForegroundWindow() != target) return 0u;
        }
    } else {
        // Fallback when no summon target was recorded (e.g. a WS_EX_TOOLWINDOW): wait briefly
        // for panel_win.c's hide to restore focus to a valid foreign window.
        for (unsigned i = 0u; i <= CLIP_FOCUS_WAIT_STEPS; i++) {
            HWND cur = GetForegroundWindow();
            if (clip_window_is_foreign(cur)) {
                target = cur;
                break;
            }
            if (i < CLIP_FOCUS_WAIT_STEPS) Sleep(CLIP_FOCUS_WAIT_MS);
        }
        if (!target) return 0u;
    }
    Sleep(20);
    if (!clip_window_is_foreign(target) || GetForegroundWindow() != target || !clip_send_paste(target)) return 0u;
    uint64_t back = job.cursor_back;
    if (back > CLIP_LEFT_KEYS_MAX) back = CLIP_LEFT_KEYS_MAX;
    if (back > 0u) {
        Sleep(CLIP_ARROW_DELAY_MS);
        clip_send_lefts(back);
    }
    return 0u;
}

static uint64_t clip_start_paste_back(uint64_t cursor_back) {
    HWND target = NULL;
    HWND fg = GetForegroundWindow();
    if (clip_window_is_foreign(fg)) {
        target = fg;
    } else {
        // Called on the UI thread; switchblade_win_previous_window() validates the identity
        // captured when the panel was shown, with no arbitrary timeout while the user browses.
        HWND prev = switchblade_win_previous_window();
        if (clip_window_is_foreign(prev)) {
            target = prev;
        } else if (switchblade_win_has_previous_window()) {
            // The recorded summon target closed (or was recycled) while the panel was open;
            // do not fall back to pasting into whichever window receives focus next.
            OutputDebugStringA("switchblade: paste-back skipped (recorded target window closed)\n");
            return 0u;
        }
    }
    if (target && clip_target_blocked_by_uipi(target)) {
        OutputDebugStringA("switchblade: paste-back skipped (target has higher integrity level)\n");
        return 0u;
    }
    ClipPasteJob *job = (ClipPasteJob *)malloc(sizeof(*job));
    if (!job) return 0u;
    job->target = target;
    job->cursor_back = cursor_back;
    HANDLE th = CreateThread(NULL, 0u, clip_paste_thread, job, 0u, NULL);
    if (!th) {
        free(job);
        return 0u;
    }
    CloseHandle(th);
    return 1u;
}

uint64_t switchblade_mac_ax_paste_back(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t cursor_back) {
    if (host == 0u || !switchblade_mac_write_clipboard(host, text, text_len)) return 0u;
    return clip_start_paste_back(cursor_back);
}

uint64_t switchblade_mac_ax_paste_back_secret(uint64_t host, const uint8_t *text, uint64_t text_len) {
    if (host == 0u || !clip_write_text_internal(clip_owner_hwnd(host), text, text_len, true, NULL, 0, NULL, 0)) return 0u;
    return clip_start_paste_back(0u);
}

uint64_t switchblade_mac_ax_paste_back_rich(uint64_t host, const uint8_t *text, uint64_t text_len,
                                          const uint8_t *rtf, uint64_t rtf_len,
                                          const uint8_t *html, uint64_t html_len) {
    if (!switchblade_mac_write_clipboard_rich(host, text, text_len, rtf, rtf_len, html, html_len)) return 0;
    return clip_start_paste_back(0);
}

uint64_t switchblade_mac_ax_paste_back_image(uint64_t host, const uint8_t *path, uint64_t path_len) {
    if (!switchblade_mac_write_clipboard_image(host, path, path_len)) return 0u;
    return clip_start_paste_back(0u);
}

uint64_t switchblade_mac_ax_paste_back_file(uint64_t host, const uint8_t *path, uint64_t path_len) {
    if (host == 0u || !switchblade_mac_write_clipboard_file(host, path, path_len)) return 0u;
    return clip_start_paste_back(0u);
}
