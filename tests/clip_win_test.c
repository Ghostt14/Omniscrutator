// Hermetic unit tests for libs/switchblade_host/win/clip_win.c.
// All Win32 clipboard, focus, input, and sleep calls are redirected to in-memory stubs:
// zero real clipboard access, zero SendInput, zero visible windows, zero wall-clock sleeps.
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

#define SB_CLIP_WIN_CORE_TEST_EMBED
#include "clip_win_core_test.c"

// ---- Fake clipboard & Win32 state ----
#define FAKE_FMT_BASE 0xC100u
#define FAKE_FMT_MAX  64u
#define FAKE_SLOT_MAX 32u

typedef struct {
    wchar_t name[128];
    UINT id;
} FakeFmt;

typedef struct {
    UINT fmt;
    HGLOBAL data;
} FakeSlot;

static FakeFmt g_fmts[FAKE_FMT_MAX];
static size_t g_fmt_count = 0u;
static FakeSlot g_slots[FAKE_SLOT_MAX];
static size_t g_slot_count = 0u;

static DWORD g_fake_seq = 1u;
static DWORD g_fake_seq_bump_on_get = 0u;
static int g_fake_open_fail_remaining = 0;
static int g_fake_open_calls = 0;
static HWND g_fake_last_open_owner = NULL;
static HWND g_fake_clip_owner = NULL;
static HWND g_fake_panel_hwnd = (HWND)(uintptr_t)0x12340u;
static DWORD g_fake_slept_ms = 0u;
static int g_fake_sleep_calls = 0;
static int g_fake_send_input_calls = 0;
static int g_fake_private_writes = 0;
static char g_fake_private_path[512] = { 0 };
static size_t g_fake_private_len = 0u;

static void fake_clear_slots(void) {
    for (size_t i = 0u; i < g_slot_count; i++) {
        if (g_slots[i].data) GlobalFree(g_slots[i].data);
    }
    g_slot_count = 0u;
}

static UINT fake_RegisterClipboardFormatW(LPCWSTR name) {
    for (size_t i = 0u; i < g_fmt_count; i++) {
        if (wcscmp(g_fmts[i].name, name) == 0) return g_fmts[i].id;
    }
    if (g_fmt_count >= FAKE_FMT_MAX) return 0u;
    UINT id = FAKE_FMT_BASE + (UINT)g_fmt_count;
    wcsncpy(g_fmts[g_fmt_count].name, name, 127u);
    g_fmts[g_fmt_count].name[127u] = 0;
    g_fmts[g_fmt_count].id = id;
    g_fmt_count++;
    return id;
}

static BOOL fake_OpenClipboard(HWND owner) {
    g_fake_open_calls++;
    g_fake_last_open_owner = owner;
    if (g_fake_open_fail_remaining > 0) {
        g_fake_open_fail_remaining--;
        return FALSE;
    }
    return TRUE;
}

static BOOL fake_CloseClipboard(void) { return TRUE; }

static BOOL fake_EmptyClipboard(void) {
    fake_clear_slots();
    g_fake_clip_owner = g_fake_last_open_owner;
    g_fake_seq++;
    return TRUE;
}

static BOOL fake_IsClipboardFormatAvailable(UINT fmt) {
    for (size_t i = 0u; i < g_slot_count; i++) {
        if (g_slots[i].fmt == fmt) return TRUE;
    }
    return FALSE;
}

static UINT fake_EnumClipboardFormats(UINT fmt) {
    if (g_slot_count == 0u) return 0u;
    if (fmt == 0u) return g_slots[0].fmt;
    for (size_t i = 0u; i + 1u < g_slot_count; i++) {
        if (g_slots[i].fmt == fmt) return g_slots[i + 1u].fmt;
    }
    return 0u;
}

static int fake_GetClipboardFormatNameW(UINT fmt, LPWSTR buf, int cap) {
    if (!buf || cap <= 0) return 0;
    for (size_t i = 0u; i < g_fmt_count; i++) {
        if (g_fmts[i].id == fmt) {
            size_t n = wcslen(g_fmts[i].name);
            if (n >= (size_t)cap) n = (size_t)cap - 1u;
            memcpy(buf, g_fmts[i].name, n * sizeof(wchar_t));
            buf[n] = 0;
            return (int)n;
        }
    }
    return 0;
}

static HANDLE fake_GetClipboardData(UINT fmt) {
    if (g_fake_seq_bump_on_get != 0u) {
        g_fake_seq += g_fake_seq_bump_on_get;
        g_fake_seq_bump_on_get = 0u;
    }
    for (size_t i = 0u; i < g_slot_count; i++) {
        if (g_slots[i].fmt == fmt) return g_slots[i].data;
    }
    return NULL;
}

static HANDLE fake_SetClipboardData(UINT fmt, HANDLE h) {
    for (size_t i = 0u; i < g_slot_count; i++) {
        if (g_slots[i].fmt == fmt) {
            if (g_slots[i].data) GlobalFree(g_slots[i].data);
            g_slots[i].data = h;
            return h;
        }
    }
    if (g_slot_count >= FAKE_SLOT_MAX) return NULL;
    g_slots[g_slot_count].fmt = fmt;
    g_slots[g_slot_count].data = h;
    g_slot_count++;
    return h;
}

static DWORD fake_GetClipboardSequenceNumber(void) { return g_fake_seq; }
static HWND fake_GetClipboardOwner(void) { return g_fake_clip_owner; }
static HWND fake_GetForegroundWindow(void) { return NULL; }
static BOOL fake_IsWindow(HWND w) { return w == g_fake_panel_hwnd; }

static VOID fake_Sleep(DWORD ms) {
    g_fake_slept_ms += ms;
    g_fake_sleep_calls++;
}

static UINT fake_SendInput(UINT n, LPINPUT in, int cb) {
    (void)n; (void)in; (void)cb;
    g_fake_send_input_calls++;
    return 0u;
}

static void fake_put_bytes(UINT fmt, const void *data, size_t len) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, len ? len : 1u);
    void *p = GlobalLock(h);
    if (len) memcpy(p, data, len);
    else *(uint8_t *)p = 0;
    GlobalUnlock(h);
    (void)fake_SetClipboardData(fmt, h);
}

static void fake_put_text(const wchar_t *s) {
    fake_put_bytes(CF_UNICODETEXT, s, (wcslen(s) + 1u) * sizeof(wchar_t));
}

static bool fake_get_dword(const wchar_t *fmt_name, DWORD *out) {
    UINT fmt = fake_RegisterClipboardFormatW(fmt_name);
    for (size_t i = 0u; i < g_slot_count; i++) {
        if (g_slots[i].fmt == fmt && GlobalSize(g_slots[i].data) >= sizeof(DWORD)) {
            const DWORD *p = (const DWORD *)GlobalLock(g_slots[i].data);
            if (!p) return false;
            *out = *p;
            GlobalUnlock(g_slots[i].data);
            return true;
        }
    }
    return false;
}

static HWND g_fake_listener_hwnd = (HWND)(uintptr_t)0x56780u;
static int g_fake_post_event_calls = 0;
static uint64_t g_fake_post_event_ret = 1u;
static uint64_t g_fake_last_ev_host = 0u;
static uint64_t g_fake_last_ev_kind = 0u;
static int64_t g_fake_last_ev_a = 0;
static int g_fake_post_msg_calls = 0;
static HWND g_fake_last_post_hwnd = NULL;
static UINT g_fake_last_post_msg = 0u;
static int g_fake_set_timer_calls = 0;
static UINT_PTR g_fake_last_timer_id = 0u;
static UINT g_fake_last_timer_ms = 0u;
static int g_fake_kill_timer_calls = 0;
static int g_fake_remove_listener_calls = 0;
static int g_fake_destroy_window_calls = 0;
static int g_fake_post_quit_calls = 0;

static BOOL fake_PostMessageW(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    (void)wp; (void)lp;
    g_fake_post_msg_calls++;
    g_fake_last_post_hwnd = hwnd;
    g_fake_last_post_msg = msg;
    return TRUE;
}

static UINT_PTR fake_SetTimer(HWND hwnd, UINT_PTR id, UINT elapse, TIMERPROC cb) {
    (void)hwnd; (void)cb;
    g_fake_set_timer_calls++;
    g_fake_last_timer_id = id;
    g_fake_last_timer_ms = elapse;
    return id;
}

static BOOL fake_KillTimer(HWND hwnd, UINT_PTR id) {
    (void)hwnd; (void)id;
    g_fake_kill_timer_calls++;
    return TRUE;
}

static BOOL fake_RemoveClipboardFormatListener(HWND hwnd) {
    (void)hwnd;
    g_fake_remove_listener_calls++;
    return TRUE;
}

static BOOL fake_DestroyWindow(HWND hwnd) {
    (void)hwnd;
    g_fake_destroy_window_calls++;
    return TRUE;
}

static VOID fake_PostQuitMessage(int code) {
    (void)code;
    g_fake_post_quit_calls++;
}

// Host seams linked by clip_win.c in the full binary.
void *ui_win_hwnd_for_host(uint64_t host) {
    return host == 42u ? (void *)g_fake_panel_hwnd : NULL;
}

uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)mods; (void)b;
    g_fake_post_event_calls++;
    g_fake_last_ev_host = host;
    g_fake_last_ev_kind = kind;
    g_fake_last_ev_a = a;
    return g_fake_post_event_ret;
}

static int g_fake_has_prev_window = 0;

HWND switchblade_win_previous_window(void) {
    return NULL;
}

int switchblade_win_has_previous_window(void) {
    return g_fake_has_prev_window;
}

uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len,
                                            const uint8_t *data, uint64_t data_len) {
    (void)data;
    g_fake_private_writes++;
    size_t n = path_len < sizeof(g_fake_private_path) - 1u ? (size_t)path_len : sizeof(g_fake_private_path) - 1u;
    memcpy(g_fake_private_path, path, n);
    g_fake_private_path[n] = 0;
    g_fake_private_len = (size_t)data_len;
    return 1u;
}

#define OpenClipboard              fake_OpenClipboard
#define CloseClipboard             fake_CloseClipboard
#define EmptyClipboard             fake_EmptyClipboard
#define IsClipboardFormatAvailable fake_IsClipboardFormatAvailable
#define EnumClipboardFormats       fake_EnumClipboardFormats
#define GetClipboardFormatNameW    fake_GetClipboardFormatNameW
#define GetClipboardData           fake_GetClipboardData
#define SetClipboardData           fake_SetClipboardData
#define RegisterClipboardFormatW   fake_RegisterClipboardFormatW
#define GetClipboardSequenceNumber fake_GetClipboardSequenceNumber
#define GetClipboardOwner          fake_GetClipboardOwner
#define GetForegroundWindow        fake_GetForegroundWindow
#define IsWindow                   fake_IsWindow
#define Sleep                         fake_Sleep
#define SendInput                     fake_SendInput
#define PostMessageW                  fake_PostMessageW
#define SetTimer                      fake_SetTimer
#define KillTimer                     fake_KillTimer
#define RemoveClipboardFormatListener fake_RemoveClipboardFormatListener
#define DestroyWindow                 fake_DestroyWindow
#define PostQuitMessage               fake_PostQuitMessage
#define CLIP_WIN_TEST_HOOKS

#include "clip_blob_mem.c"
#include "clip_win.c"

static int g_failures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void reset_all(void) {
    g_fake_has_prev_window = 0;
    fake_clear_slots();
    g_fake_seq = 10u;
    g_fake_seq_bump_on_get = 0u;
    g_fake_open_fail_remaining = 0;
    g_fake_open_calls = 0;
    g_fake_last_open_owner = NULL;
    g_fake_clip_owner = NULL;
    g_fake_slept_ms = 0u;
    g_fake_sleep_calls = 0;
    g_fake_send_input_calls = 0;
    g_fake_private_writes = 0;
    g_fake_private_path[0] = 0;
    g_fake_private_len = 0u;
    g_seen_seq = 0u;
    g_defer_img_seq = 0u;
    g_text_empty_seq = 0u;
    g_last_text_hash = 0u;
    g_last_img_hash = 0u;
    g_owner_hwnd = NULL;
    g_listener_host = 0u;
    g_listener_hwnd = NULL;
    g_listener_stopping = false;
    g_retry_seq = 0u;
    g_retry_count = 0u;
    g_fake_post_event_calls = 0;
    g_fake_post_event_ret = 1u;
    g_fake_last_ev_host = 0u;
    g_fake_last_ev_kind = 0u;
    g_fake_last_ev_a = 0;
    g_fake_post_msg_calls = 0;
    g_fake_last_post_hwnd = NULL;
    g_fake_last_post_msg = 0u;
    g_fake_set_timer_calls = 0;
    g_fake_last_timer_id = 0u;
    g_fake_last_timer_ms = 0u;
    g_fake_kill_timer_calls = 0;
    g_fake_remove_listener_calls = 0;
    g_fake_destroy_window_calls = 0;
    g_fake_post_quit_calls = 0;
}

static uint32_t mod_bit(WORD vk) {
    for (size_t i = 0u; i < sizeof(kClipMods) / sizeof(kClipMods[0]); i++) {
        if (kClipMods[i].vk == vk) return 1u << i;
    }
    return 0u;
}

static void test_paste_inputs(void) {
    INPUT in[16];

    // Plain Ctrl+V
    size_t n = clip_build_paste_inputs(0u, false, in, 16u);
    CHECK(n == 4u);
    CHECK(in[0].ki.wVk == VK_LCONTROL && in[0].ki.dwFlags == 0u);
    CHECK(in[1].ki.wVk == 'V' && in[1].ki.dwFlags == 0u);
    CHECK(in[2].ki.wVk == 'V' && in[2].ki.dwFlags == KEYEVENTF_KEYUP);
    CHECK(in[3].ki.wVk == VK_LCONTROL && in[3].ki.dwFlags == KEYEVENTF_KEYUP);

    // Legacy console Shift+Insert (extended VK_INSERT)
    n = clip_build_paste_inputs(0u, true, in, 16u);
    CHECK(n == 4u);
    CHECK(in[0].ki.wVk == VK_LSHIFT && in[0].ki.dwFlags == 0u);
    CHECK(in[1].ki.wVk == VK_INSERT && in[1].ki.dwFlags == KEYEVENTF_EXTENDEDKEY);
    CHECK(in[2].ki.wVk == VK_INSERT && in[2].ki.dwFlags == (KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP));
    CHECK(in[3].ki.wVk == VK_LSHIFT && in[3].ki.dwFlags == KEYEVENTF_KEYUP);

    // Held Shift only: no mask key, RSHIFT is not extended.
    n = clip_build_paste_inputs(mod_bit(VK_LSHIFT) | mod_bit(VK_RSHIFT), false, in, 16u);
    CHECK(n == 6u);
    CHECK(in[0].ki.wVk == VK_LSHIFT && in[0].ki.dwFlags == KEYEVENTF_KEYUP);
    CHECK(in[1].ki.wVk == VK_RSHIFT && in[1].ki.dwFlags == KEYEVENTF_KEYUP);
    CHECK(in[2].ki.wVk == VK_LCONTROL && in[2].ki.dwFlags == 0u);

    // Held Alt + Win + RCtrl: 0xE8 mask down/up precedes keyups; extended flags preserved.
    uint32_t mask = mod_bit(VK_RCONTROL) | mod_bit(VK_LMENU) | mod_bit(VK_RMENU) |
                    mod_bit(VK_LWIN) | mod_bit(VK_RWIN);
    n = clip_build_paste_inputs(mask, true, in, 16u);
    CHECK(n == 11u);
    CHECK(in[0].ki.wVk == CLIP_VK_MASK && in[0].ki.dwFlags == 0u);
    CHECK(in[1].ki.wVk == CLIP_VK_MASK && in[1].ki.dwFlags == KEYEVENTF_KEYUP);
    CHECK(in[2].ki.wVk == VK_RCONTROL && in[2].ki.dwFlags == (KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP));
    CHECK(in[3].ki.wVk == VK_LMENU && in[3].ki.dwFlags == KEYEVENTF_KEYUP);
    CHECK(in[4].ki.wVk == VK_RMENU && in[4].ki.dwFlags == (KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP));
    CHECK(in[5].ki.wVk == VK_LWIN && in[5].ki.dwFlags == (KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP));
    CHECK(in[6].ki.wVk == VK_RWIN && in[6].ki.dwFlags == (KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP));
    CHECK(in[7].ki.wVk == VK_LSHIFT && in[7].ki.dwFlags == 0u);
    CHECK(in[8].ki.wVk == VK_INSERT && in[8].ki.dwFlags == KEYEVENTF_EXTENDEDKEY);

    // Undersized output buffer fails cleanly.
    CHECK(clip_build_paste_inputs(mask, false, in, 10u) == 0u);
    CHECK(clip_build_paste_inputs(0u, false, NULL, 16u) == 0u);
}

static void test_password_managers_and_shell_classes(void) {
    static const char *const kExpected[] = {
        "1password.exe", "1password7.exe", "1password8.exe", "1password-beta.exe",
        "keepass.exe", "keepass2.exe", "keepassxc.exe", "keepassxc-proxy.exe",
        "bitwarden.exe", "lastpass.exe", "dashlane.exe", "enpass.exe",
        "keeper.exe", "keepersecurity.exe", "roboform.exe", "stickypassword.exe",
        "sticky_password.exe", "passwords.exe", "deadbolt.exe", "protonpass.exe",
        "nordpass.exe", "buttercup.exe", "pass.exe",
    };
    for (size_t i = 0u; i < sizeof(kExpected) / sizeof(kExpected[0]); i++) {
        CHECK(clip_exe_is_password_manager(kExpected[i]));
    }
    CHECK(clip_exe_is_password_manager("StickyPassword.EXE"));
    CHECK(clip_exe_is_password_manager("Deadbolt.exe"));
    CHECK(!clip_exe_is_password_manager("notepad.exe"));
    CHECK(!clip_exe_is_password_manager("ApplicationFrameHost.exe"));
    CHECK(!clip_exe_is_password_manager(""));
    CHECK(!clip_exe_is_password_manager(NULL));

    CHECK(clip_is_shell_class(L"Progman"));
    CHECK(clip_is_shell_class(L"workerw"));
    CHECK(clip_is_shell_class(L"Shell_TrayWnd"));
    CHECK(clip_is_shell_class(L"Shell_SecondaryTrayWnd"));
    CHECK(!clip_is_shell_class(L"ConsoleWindowClass"));
    CHECK(!clip_is_shell_class(L"CASCADIA_HOSTING_WINDOW_CLASS"));
    CHECK(!clip_is_shell_class(L"Notepad"));
}

static void test_open_backoff_busy_and_toctou(void) {
    reset_all();
    fake_put_text(L"hello");

    // Exhaust all 12 attempts -> 140 ms backoff, seq stays unseen.
    g_fake_open_fail_remaining = 100;
    uint8_t buf[64] = { 0 };
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    CHECK(g_fake_open_calls == 12);
    CHECK(g_fake_sleep_calls == 11);
    CHECK(g_fake_slept_ms == 140u);
    CHECK(clip_seen_seq() == 0u);

    // Succeeds on retry (after 3 transient failures) and captures the clip.
    g_fake_open_fail_remaining = 3;
    g_fake_open_calls = 0;
    uint64_t n = switchblade_mac_clipboard_poll(42u, buf, sizeof(buf));
    CHECK(n == 5u && strcmp((const char *)buf, "hello") == 0);
    CHECK(g_fake_open_calls == 4);
    CHECK(clip_seen_seq() == 10u);

    // TOCTOU: seq changes from 11 -> 12 mid-read; seq 12 MUST remain unseen.
    g_fake_seq = 11u;
    fake_put_text(L"stale");
    g_fake_seq_bump_on_get = 1u;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    CHECK(clip_seen_seq() != 12u);

    // Next poll captures seq 12.
    fake_put_text(L"fresh");
    n = switchblade_mac_clipboard_poll(42u, buf, sizeof(buf));
    CHECK(n == 5u && strcmp((const char *)buf, "fresh") == 0);
    CHECK(clip_seen_seq() == 12u);
}

static void test_secret_markers_and_owner_hwnd(void) {
    reset_all();
    // Normal write passes the panel HWND to OpenClipboard and caches it.
    CHECK(switchblade_mac_write_clipboard(42u, (const uint8_t *)"abc", 3u) == 1u);
    CHECK(g_fake_last_open_owner == g_fake_panel_hwnd);

    // Hostless secret write reuses the cached panel HWND and writes all exclusion markers.
    g_fake_last_open_owner = NULL;
    CHECK(switchblade_mac_clipboard_set_secret((const uint8_t *)"pw", 2u) == 1u);
    CHECK(g_fake_last_open_owner == g_fake_panel_hwnd);
    CHECK(fake_IsClipboardFormatAvailable(fake_RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing")));
    CHECK(fake_IsClipboardFormatAvailable(fake_RegisterClipboardFormatW(L"Clipboard Viewer Ignore")));
    DWORD hist = 99u, cloud = 99u;
    CHECK(fake_get_dword(L"CanIncludeInClipboardHistory", &hist) && hist == 0u);
    CHECK(fake_get_dword(L"CanUploadToCloudClipboard", &cloud) && cloud == 0u);

    // CanIncludeInClipboardHistory == 0 blocks local capture.
    reset_all();
    fake_put_text(L"secret");
    DWORD zero = 0u;
    fake_put_bytes(fake_RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"), &zero, sizeof(zero));
    uint8_t buf[64] = { 0 };
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    CHECK(clip_seen_seq() == 10u);

    // CanUploadToCloudClipboard == 0 alone still permits strictly local history.
    reset_all();
    fake_put_text(L"local-only");
    fake_put_bytes(fake_RegisterClipboardFormatW(L"CanUploadToCloudClipboard"), &zero, sizeof(zero));
    uint64_t n = switchblade_mac_clipboard_poll(42u, buf, sizeof(buf));
    CHECK(n == 10u && strcmp((const char *)buf, "local-only") == 0);
}

static void test_read_clipboard_for_paste_markers(void) {
    static const uint8_t kEmpty[1] = { 0 };
    DWORD zero = 0u;
    uint8_t buf[64] = { 0 };
    uint8_t src[128] = { 0 };

    // Null buffer and cap < 2 guards stay intact.
    reset_all();
    fake_put_text(L"hello");
    CHECK(switchblade_mac_read_clipboard_for_paste(42u, NULL, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_read_clipboard_for_paste(42u, buf, 0u) == 0u);
    CHECK(switchblade_mac_read_clipboard_for_paste(42u, buf, 1u) == 0u);

    // Dictation-style paste: ExcludeClipboardContentFromMonitorProcessing +
    // CanIncludeInClipboardHistory == 0 + CanUploadToCloudClipboard == 0.
    reset_all();
    fake_put_text(L"hello from dictation");
    fake_put_bytes(fake_RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"), kEmpty, sizeof(kEmpty));
    fake_put_bytes(fake_RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"), &zero, sizeof(zero));
    fake_put_bytes(fake_RegisterClipboardFormatW(L"CanUploadToCloudClipboard"), &zero, sizeof(zero));
    CHECK(switchblade_mac_read_clipboard(42u, buf, sizeof(buf)) == 0u);
    uint64_t n = switchblade_mac_read_clipboard_for_paste(42u, buf, sizeof(buf));
    CHECK(n == 20u && strcmp((const char *)buf, "hello from dictation") == 0);
    // Explicit paste must not record into history or mutate clipboard source provenance.
    CHECK(clip_seen_seq() == 0u);
    CHECK(g_last_text_hash == 0u);
    CHECK(switchblade_mac_clipboard_source(42u, src, sizeof(src)) == 0u);
    // History polling still rejects the same entry and marks its sequence seen.
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    CHECK(clip_seen_seq() == 10u);

    // Clipboard Viewer Ignore, TransientType, and AutoGeneratedType combinations.
    static const wchar_t *const kAllowedOnPaste[] = {
        L"Clipboard Viewer Ignore",
        L"org.nspasteboard.TransientType",
    };
    for (size_t i = 0u; i < sizeof(kAllowedOnPaste) / sizeof(kAllowedOnPaste[0]); i++) {
        reset_all();
        fake_put_text(L"transient");
        fake_put_bytes(fake_RegisterClipboardFormatW(kAllowedOnPaste[i]), kEmpty, sizeof(kEmpty));
        CHECK(switchblade_mac_read_clipboard(42u, buf, sizeof(buf)) == 0u);
        n = switchblade_mac_read_clipboard_for_paste(42u, buf, sizeof(buf));
        CHECK(n == 9u && strcmp((const char *)buf, "transient") == 0);
    }

    reset_all();
    fake_put_text(L"auto-gen");
    fake_put_bytes(fake_RegisterClipboardFormatW(L"org.nspasteboard.AutoGeneratedType"), kEmpty, sizeof(kEmpty));
    fake_put_bytes(fake_RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"), kEmpty, sizeof(kEmpty));
    CHECK(switchblade_mac_read_clipboard(42u, buf, sizeof(buf)) == 0u);
    n = switchblade_mac_read_clipboard_for_paste(42u, buf, sizeof(buf));
    CHECK(n == 8u && strcmp((const char *)buf, "auto-gen") == 0);

    // Malformed (short) CanIncludeInClipboardHistory blocks strict reads, allows explicit paste.
    reset_all();
    fake_put_text(L"short-hist");
    fake_put_bytes(fake_RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"), kEmpty, sizeof(kEmpty));
    CHECK(switchblade_mac_read_clipboard(42u, buf, sizeof(buf)) == 0u);
    n = switchblade_mac_read_clipboard_for_paste(42u, buf, sizeof(buf));
    CHECK(n == 10u && strcmp((const char *)buf, "short-hist") == 0);

    // Rich reads stay strict on monitor-excluded entries.
    reset_all();
    fake_put_text(L"rich");
    fake_put_bytes(fake_RegisterClipboardFormatW(L"Rich Text Format"), "{\\rtf1 hi}", 11u);
    fake_put_bytes(fake_RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"), kEmpty, sizeof(kEmpty));
    g_seen_seq = g_fake_seq;
    CHECK(switchblade_mac_clipboard_read_rich(42u, 0u, buf, sizeof(buf)) == 0u);

    // Concealed, restored, and password-manager markers stay blocked even when paired with transient markers.
    static const wchar_t *const kBlockedOnPaste[] = {
        L"org.nspasteboard.ConcealedType",
        L"org.nspasteboard.RestoredType",
        L"org.keepassxc.ClipboardEntry",
        L"com.agilebits.onepassword",
        L"COM.AGILEBITS.ONEPASSWORD.secret",
        L"com.lastpass.entry",
    };
    for (size_t i = 0u; i < sizeof(kBlockedOnPaste) / sizeof(kBlockedOnPaste[0]); i++) {
        reset_all();
        fake_put_text(L"top-secret");
        fake_put_bytes(fake_RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"), kEmpty, sizeof(kEmpty));
        fake_put_bytes(fake_RegisterClipboardFormatW(L"org.nspasteboard.TransientType"), kEmpty, sizeof(kEmpty));
        fake_put_bytes(fake_RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"), &zero, sizeof(zero));
        fake_put_bytes(fake_RegisterClipboardFormatW(kBlockedOnPaste[i]), kEmpty, sizeof(kEmpty));
        CHECK(switchblade_mac_read_clipboard(42u, buf, sizeof(buf)) == 0u);
        CHECK(switchblade_mac_read_clipboard_for_paste(42u, buf, sizeof(buf)) == 0u);
    }

    // Switchblade's own secret write marks ConcealedType and stays blocked on explicit paste.
    reset_all();
    CHECK(switchblade_mac_clipboard_set_secret((const uint8_t *)"pw", 2u) == 1u);
    CHECK(switchblade_mac_read_clipboard(42u, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_read_clipboard_for_paste(42u, buf, sizeof(buf)) == 0u);
}

// Minimal 1x1 PNG header (signature + IHDR) matching clip_png_dims.
static const uint8_t kTinyPng[33] = {
    0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
    0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R',
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89,
};

static void test_image_poll_busy_toctou_and_private_write(void) {
    reset_all();
    UINT png_fmt = fake_RegisterClipboardFormatW(L"PNG");
    fake_put_bytes(png_fmt, kTinyPng, sizeof(kTinyPng));

    uint8_t out[512] = { 0 };
    const char *dir = "C:/tmp/clip-images";

    // Busy clipboard leaves seq unseen and writes nothing.
    g_fake_open_fail_remaining = 100;
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 0u);
    CHECK(clip_seen_seq() == 0u);
    CHECK(g_fake_private_writes == 0);

    // TOCTOU during image read leaves the newer seq unseen and writes nothing.
    g_fake_open_fail_remaining = 0;
    g_fake_seq_bump_on_get = 1u;
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 0u);
    CHECK(clip_seen_seq() != 11u);
    CHECK(g_fake_private_writes == 0);

    // Clean read routes through switchblade_mac_write_private_file.
    uint64_t n = switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out));
    CHECK(n > 0u);
    CHECK(g_fake_private_writes == 1);
    CHECK(g_fake_private_len == sizeof(kTinyPng));
    CHECK(strstr(g_fake_private_path, "C:/tmp/clip-images/clip-") == g_fake_private_path);
    CHECK(clip_seen_seq() == 11u);
}

static void test_integrity_helper(void) {
    DWORD il = 0u;
    bool uia = false;
    CHECK(clip_process_integrity(GetCurrentProcess(), &il, &uia));
    CHECK(il > 0u);
    CHECK(!clip_target_blocked_by_uipi(NULL));
}

static void test_listener_wake_retry_and_teardown(void) {
    reset_all();
    // host == 0 and headless/unknown hosts never bind the listener.
    CHECK(switchblade_mac_clipboard_sync(0u) == 1u);
    CHECK(g_listener_host == 0u);
    CHECK(switchblade_mac_clipboard_sync(999u) == 1u);
    CHECK(g_listener_host == 0u);

    // Boot-time clipboard_sync with a valid host binds the listener (covers --background start).
    CHECK(switchblade_mac_clipboard_sync(42u) == 1u);
    CHECK(g_listener_host == 42u);
    CHECK(clip_seen_seq() == 10u);
    g_listener_hwnd = g_fake_listener_hwnd;

    // WM_CLIPBOARDUPDATE for an already-seen sequence is ignored (no spurious wake).
    (void)clip_listener_wndproc(g_fake_listener_hwnd, WM_CLIPBOARDUPDATE, 0u, 0);
    CHECK(g_fake_post_event_calls == 0);

    // New sequence posts SWITCHBLADE_EV_TICK / SWITCHBLADE_TICK_CLIPBOARD immediately.
    g_fake_seq = 11u;
    (void)clip_listener_wndproc(g_fake_listener_hwnd, WM_CLIPBOARDUPDATE, 0u, 0);
    CHECK(g_fake_post_event_calls == 1);
    CHECK(g_fake_last_ev_host == 42u);
    CHECK(g_fake_last_ev_kind == SWITCHBLADE_EV_TICK);
    CHECK(g_fake_last_ev_a == SWITCHBLADE_TICK_CLIPBOARD);

    // Saturated inbox (post returns 0) schedules a 50 ms one-shot retry timer.
    g_fake_post_event_ret = 0u;
    g_fake_seq = 12u;
    (void)clip_listener_wndproc(g_fake_listener_hwnd, WM_CLIPBOARDUPDATE, 0u, 0);
    CHECK(g_fake_post_msg_calls == 1);
    CHECK(g_fake_last_post_hwnd == g_fake_listener_hwnd);
    CHECK(g_fake_last_post_msg == CLIP_WM_SCHEDULE_RETRY);
    (void)clip_listener_wndproc(g_fake_listener_hwnd, CLIP_WM_SCHEDULE_RETRY, 0u, 0);
    CHECK(g_fake_set_timer_calls == 1);
    CHECK(g_fake_last_timer_id == CLIP_RETRY_TIMER_ID);
    CHECK(g_fake_last_timer_ms == CLIP_RETRY_DELAY_MS);

    // WM_TIMER re-posts the wake once the inbox accepts it.
    g_fake_post_event_ret = 1u;
    g_fake_post_event_calls = 0;
    (void)clip_listener_wndproc(g_fake_listener_hwnd, WM_TIMER, CLIP_RETRY_TIMER_ID, 0);
    CHECK(g_fake_post_event_calls == 1);
    CHECK(g_fake_last_ev_a == SWITCHBLADE_TICK_CLIPBOARD);

    // Retry count is bounded by CLIP_RETRY_MAX per sequence and resets on a new sequence.
    reset_all();
    g_listener_host = 42u;
    g_listener_hwnd = g_fake_listener_hwnd;
    fake_put_text(L"busy-clip");
    uint8_t buf[64] = { 0 };
    for (uint32_t i = 0u; i < CLIP_RETRY_MAX + 3u; i++) {
        g_fake_open_fail_remaining = 100;
        CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    }
    CHECK(g_fake_post_msg_calls == (int)CLIP_RETRY_MAX);

    g_fake_seq = 11u;
    g_fake_open_fail_remaining = 100;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    CHECK(g_fake_post_msg_calls == (int)CLIP_RETRY_MAX + 1);

    // Stopping suppresses wakes and timer arming; WM_DESTROY removes listener and quits.
    g_listener_stopping = true;
    g_fake_post_event_calls = 0;
    g_fake_set_timer_calls = 0;
    (void)clip_listener_wndproc(g_fake_listener_hwnd, CLIP_WM_SCHEDULE_RETRY, 0u, 0);
    (void)clip_listener_wndproc(g_fake_listener_hwnd, WM_TIMER, CLIP_RETRY_TIMER_ID, 0);
    CHECK(g_fake_set_timer_calls == 0);
    CHECK(g_fake_post_event_calls == 0);

    (void)clip_listener_wndproc(g_fake_listener_hwnd, WM_CLOSE, 0u, 0);
    CHECK(g_fake_destroy_window_calls == 1);
    (void)clip_listener_wndproc(g_fake_listener_hwnd, WM_DESTROY, 0u, 0);
    CHECK(g_fake_remove_listener_calls == 1);
    CHECK(g_fake_post_quit_calls == 1);
}

static void test_busy_text_not_swallowed_by_image_poll(void) {
    reset_all();
    g_listener_hwnd = g_fake_listener_hwnd;
    fake_put_text(L"keep-me");
    uint8_t buf[64] = { 0 };
    uint8_t out[256] = { 0 };
    const char *dir = "C:/tmp/clip-images";

    // Busy text poll schedules a retry and defers the immediate image poll for the same seq.
    g_fake_open_fail_remaining = 100;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    CHECK(g_fake_post_msg_calls == 1);
    g_fake_open_fail_remaining = 0;
    g_fake_open_calls = 0;
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 0u);
    CHECK(g_fake_open_calls == 0);
    CHECK(clip_seen_seq() == 0u);

    // Next text poll captures the text cleanly.
    uint64_t n = switchblade_mac_clipboard_poll(42u, buf, sizeof(buf));
    CHECK(n == 7u && strcmp((const char *)buf, "keep-me") == 0);
    CHECK(clip_seen_seq() == 10u);

    // A new text-only sequence arriving right before clipboard_poll_image is also left unseen.
    g_fake_seq = 11u;
    fake_put_text(L"raced-text");
    g_fake_post_msg_calls = 0;
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 0u);
    CHECK(clip_seen_seq() == 10u);
    CHECK(g_fake_post_msg_calls == 1);
    n = switchblade_mac_clipboard_poll(42u, buf, sizeof(buf));
    CHECK(n == 10u && strcmp((const char *)buf, "raced-text") == 0);
    CHECK(clip_seen_seq() == 11u);
}

static bool fake_text_equals(const wchar_t *expected) {
    HANDLE h = fake_GetClipboardData(CF_UNICODETEXT);
    if (!h) return false;
    size_t want_bytes = (wcslen(expected) + 1u) * sizeof(wchar_t);
    if ((size_t)GlobalSize(h) < want_bytes) return false;
    const wchar_t *w = (const wchar_t *)GlobalLock(h);
    if (!w) return false;
    bool eq = memcmp(w, expected, want_bytes) == 0;
    GlobalUnlock(h);
    return eq;
}

static void test_write_normalizes_lf_to_crlf(void) {
    static const struct {
        const char *in;
        const wchar_t *want;
    } kCases[] = {
        { "one\ntwo", L"one\r\ntwo" },
        { "- one\n- two", L"- one\r\n- two" },
        { "one\r\ntwo", L"one\r\ntwo" },
        { "\na\r\nb\n\nc\r\nd\n", L"\r\na\r\nb\r\n\r\nc\r\nd\r\n" },
        { "plain", L"plain" },
        { "a\rb", L"a\rb" },
        { "caf\xC3\xA9\n\xE2\x9C\x93", L"caf\u00E9\r\n\u2713" },
    };
    for (size_t i = 0u; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
        reset_all();
        const uint8_t *in = (const uint8_t *)kCases[i].in;
        CHECK(switchblade_mac_write_clipboard(42u, in, (uint64_t)strlen(kCases[i].in)) == 1u);
        CHECK(fake_text_equals(kCases[i].want));
    }

    // Stored hash matches the normalized UTF-8 read back from CF_UNICODETEXT, so a
    // self-owned sequence bump with identical content is not re-captured as fresh,
    // while another app copying the same text is recorded.
    reset_all();
    CHECK(switchblade_mac_write_clipboard(42u, (const uint8_t *)"one\ntwo", 7u) == 1u);
    CHECK(g_last_text_hash == clip_fnv1a_bytes((const uint8_t *)"one\r\ntwo", 8u));
    g_fake_seq++;
    uint8_t buf[64] = { 0 };
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    g_fake_clip_owner = (HWND)(uintptr_t)0x99990u;
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 8u);

    // Secret writes also emit CRLF, and invalid UTF-8 with a bare LF fails cleanly.
    reset_all();
    CHECK(switchblade_mac_clipboard_set_secret((const uint8_t *)"s1\ns2", 5u) == 1u);
    CHECK(fake_text_equals(L"s1\r\ns2"));
    CHECK(switchblade_mac_write_clipboard(42u, (const uint8_t *)"\xFF\n", 2u) == 0u);
}

static void test_recopy_after_delete_and_other_kind(void) {
    const char *dir = "C:/tmp/clip-images";
    const HWND other_app = (HWND)(uintptr_t)0x99990u;
    const HWND second_app = (HWND)(uintptr_t)0x999A0u;
    uint8_t buf[64] = { 0 };
    uint8_t out[256] = { 0 };
    UINT png_fmt = fake_RegisterClipboardFormatW(L"PNG");

    // Same text twice (e.g. deleted in between or from a second app); untouched seq stays ignored.
    reset_all();
    g_fake_clip_owner = other_app;
    fake_put_text(L"hello");
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 5u);
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 5u);
    g_fake_clip_owner = second_app;
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 5u);

    // Text -> image -> same text -> same image (and untouched image seq stays ignored).
    fake_clear_slots();
    fake_put_bytes(png_fmt, kTinyPng, sizeof(kTinyPng));
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) > 0u);
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 0u);
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) > 0u);

    fake_clear_slots();
    fake_put_text(L"hello");
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 5u);

    fake_clear_slots();
    fake_put_bytes(png_fmt, kTinyPng, sizeof(kTinyPng));
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) > 0u);

    // Self-owned image sequence bump with identical PNG is ignored; another app's copy is recorded.
    g_owner_hwnd = g_fake_panel_hwnd;
    g_fake_clip_owner = g_fake_panel_hwnd;
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 0u);
    g_fake_clip_owner = other_app;
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) > 0u);

    // Initial sync skips existing text, but a fresh copy of the same text is recorded.
    reset_all();
    g_fake_clip_owner = other_app;
    fake_put_text(L"boot");
    CHECK(switchblade_mac_clipboard_sync(42u) == 1u);
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    g_fake_seq++;
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 4u);

    // seq == 0 fallback still deduplicates consecutive identical polls, but resets across kinds/empty.
    reset_all();
    g_fake_seq = 0u;
    fake_put_text(L"no-seq");
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 6u);
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    fake_clear_slots();
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    fake_put_text(L"no-seq");
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 6u);
    fake_clear_slots();
    fake_put_bytes(png_fmt, kTinyPng, sizeof(kTinyPng));
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) > 0u);
    fake_clear_slots();
    fake_put_text(L"no-seq");
    CHECK(switchblade_mac_clipboard_poll(42u, buf, sizeof(buf)) == 6u);
}

static uint8_t *make_rgb32_dib(uint32_t w, uint32_t h, bool noisy, size_t *out_len) {
    size_t hdr = sizeof(BITMAPINFOHEADER);
    size_t px = (size_t)w * (size_t)h * 4u;
    uint8_t *dib = (uint8_t *)calloc(1u, hdr + px);
    if (!dib) return NULL;
    BITMAPINFOHEADER bih = { 0 };
    bih.biSize = (DWORD)hdr;
    bih.biWidth = (LONG)w;
    bih.biHeight = (LONG)h;
    bih.biPlanes = 1u;
    bih.biBitCount = 32u;
    bih.biCompression = BI_RGB;
    memcpy(dib, &bih, hdr);
    if (noisy) {
        uint32_t r = 0x12345678u;
        uint8_t *p = dib + hdr;
        for (size_t i = 0u; i < px; i++) {
            r ^= r << 13; r ^= r >> 17; r ^= r << 5;
            p[i] = (i & 3u) == 3u ? 0xFFu : (uint8_t)(r >> 24);
        }
    }
    *out_len = hdr + px;
    return dib;
}

static void test_image_size_cap_matches_write_limit(void) {
    const char *dir = "C:/tmp/clip-images";
    const size_t cap = (size_t)CLIP_IMAGE_CAP;
    const size_t hdr = sizeof(BITMAPINFOHEADER);
    uint8_t out[256] = { 0 };
    UINT png_fmt = fake_RegisterClipboardFormatW(L"PNG");

    // BI_PNG CF_DIB boundary: exact CLIP_IMAGE_CAP succeeds; CLIP_IMAGE_CAP + 1 is rejected.
    uint8_t *bi_png = (uint8_t *)calloc(1u, hdr + cap + 1u);
    CHECK(bi_png != NULL);
    if (bi_png) {
        BITMAPINFOHEADER bih = { 0 };
        bih.biSize = (DWORD)hdr;
        bih.biWidth = 1;
        bih.biHeight = 1;
        bih.biPlanes = 1u;
        bih.biCompression = BI_PNG;
        memcpy(bi_png, &bih, hdr);
        memcpy(bi_png + hdr, kTinyPng, sizeof(kTinyPng));
        size_t png_len = 0u;
        uint8_t *exact = clip_png_from_dib_bytes(bi_png, hdr + cap, &png_len, NULL);
        CHECK(exact != NULL && png_len == cap);
        free(exact);
        bool too_large = false;
        CHECK(clip_png_from_dib_bytes(bi_png, hdr + cap + 1u, &png_len, &too_large) == NULL && too_large);

        reset_all();
        fake_put_bytes(png_fmt, bi_png + hdr, cap + 1u);
        fake_put_bytes(CF_DIB, bi_png, hdr + cap + 1u);
        CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 0u);
        CHECK(g_fake_private_writes == 0 && clip_seen_seq() == 10u);
        CHECK(switchblade_mac_read_clipboard_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 10u);
        CHECK(memcmp(out, "!too_large", 10u) == 0);
        CHECK(switchblade_mac_read_clipboard_image(42u, (const uint8_t *)dir, strlen(dir), out, 10u) == 0u);
        reset_all();
        fake_put_bytes(CF_DIB, bi_png, hdr + cap + 1u);
        CHECK(switchblade_mac_read_clipboard_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 10u);
        CHECK(memcmp(out, "!too_large", 10u) == 0);
        free(bi_png);
    }

    // WIC-encoded CF_DIB: small bitmap succeeds; 2560x2560 noisy RGB (>16 MiB PNG) is skipped.
    size_t small_len = 0u, png_len = 0u;
    uint8_t *small_dib = make_rgb32_dib(16u, 16u, false, &small_len);
    CHECK(small_dib != NULL);
    if (small_dib) {
        uint8_t *png = clip_png_from_dib_bytes(small_dib, small_len, &png_len, NULL);
        CHECK(png != NULL && png_len > 0u && png_len <= cap);
        free(png);
        free(small_dib);
    }
    size_t big_len = 0u;
    uint8_t *big_dib = make_rgb32_dib(2560u, 2560u, true, &big_len);
    CHECK(big_dib != NULL);
    if (big_dib) {
        reset_all();
        fake_put_bytes(CF_DIB, big_dib, big_len);
        CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 0u);
        CHECK(g_fake_private_writes == 0 && clip_seen_seq() == 10u);
        CHECK(switchblade_mac_read_clipboard_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) == 10u);
        CHECK(memcmp(out, "!too_large", 10u) == 0);
        free(big_dib);
    }

    // Invalid or oversized CF_DIB dimensions are rejected before WIC (including LONG_MIN height).
    const LONG bad_dims[][2] = {
        { 0, 16 }, { -1, 16 }, { 16385, 16 },
        { 16, 0 }, { 16, 16385 }, { 16, -16385 },
        { 16, (LONG)(-2147483647 - 1) }, { 8192, 8192 },
    };
    for (size_t i = 0u; i < sizeof(bad_dims) / sizeof(bad_dims[0]); i++) {
        uint8_t raw[128] = { 0 };
        BITMAPINFOHEADER bih = { 0 };
        bih.biSize = (DWORD)hdr;
        bih.biWidth = bad_dims[i][0];
        bih.biHeight = bad_dims[i][1];
        bih.biPlanes = 1u;
        bih.biBitCount = 32u;
        bih.biCompression = BI_RGB;
        memcpy(raw, &bih, hdr);
        size_t bmp_len = 0u;
        CHECK(clip_bmp_from_dib(raw, sizeof(raw), &bmp_len) == NULL);
        CHECK(clip_png_from_dib_bytes(raw, sizeof(raw), &png_len, NULL) == NULL);
    }
}

static uint8_t *make_solid_png(UINT w, UINT h, size_t *out_len) {
    *out_len = 0u;
    ClipWic wic;
    if (!clip_wic_open(&wic)) return NULL;
    IStream *mem = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *fr = NULL;
    uint8_t *out = NULL;
    bool ok = SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &mem)) && mem &&
              SUCCEEDED(wic.factory->lpVtbl->CreateEncoder(wic.factory, &GUID_ContainerFormatPng, NULL, &enc)) && enc &&
              SUCCEEDED(enc->lpVtbl->Initialize(enc, mem, WICBitmapEncoderNoCache)) &&
              SUCCEEDED(enc->lpVtbl->CreateNewFrame(enc, &fr, NULL)) && fr &&
              SUCCEEDED(fr->lpVtbl->Initialize(fr, NULL)) &&
              SUCCEEDED(fr->lpVtbl->SetSize(fr, w, h));
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (ok) ok = SUCCEEDED(fr->lpVtbl->SetPixelFormat(fr, &fmt));
    if (ok) {
        UINT stride = w * 3u;
        BYTE *row = (BYTE *)calloc(1u, stride);
        if (!row) {
            ok = false;
        } else {
            for (UINT y = 0u; y < h && ok; y++) {
                ok = SUCCEEDED(fr->lpVtbl->WritePixels(fr, 1u, stride, stride, row));
            }
            free(row);
        }
    }
    if (ok) ok = SUCCEEDED(fr->lpVtbl->Commit(fr)) && SUCCEEDED(enc->lpVtbl->Commit(enc));
    if (fr) fr->lpVtbl->Release(fr);
    if (enc) enc->lpVtbl->Release(enc);
    if (ok) {
        STATSTG st;
        memset(&st, 0, sizeof(st));
        HGLOBAL hg = NULL;
        if (SUCCEEDED(mem->lpVtbl->Stat(mem, &st, STATFLAG_NONAME)) &&
            st.cbSize.QuadPart > 0 && st.cbSize.QuadPart <= (ULONGLONG)CLIP_IMAGE_CAP &&
            SUCCEEDED(GetHGlobalFromStream(mem, &hg)) && hg) {
            void *d = GlobalLock(hg);
            if (d) {
                size_t n = (size_t)st.cbSize.QuadPart;
                out = (uint8_t *)malloc(n);
                if (out) {
                    memcpy(out, d, n);
                    *out_len = n;
                }
                GlobalUnlock(hg);
            }
        }
    }
    if (mem) mem->lpVtbl->Release(mem);
    clip_wic_close(&wic);
    return out;
}

static bool write_temp_bytes(const wchar_t *path, const uint8_t *data, size_t len) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0u;
    BOOL ok = WriteFile(h, data, (DWORD)len, &wrote, NULL);
    CloseHandle(h);
    return ok && (size_t)wrote == len;
}

static void test_tall_png_copies_back_without_oversized_dib(void) {
    wchar_t base[MAX_PATH] = { 0 };
    DWORD bn = GetTempPathW(MAX_PATH, base);
    CHECK(bn > 0u && bn < MAX_PATH);
    if (bn == 0u || bn >= MAX_PATH) return;

    UINT png_fmt = fake_RegisterClipboardFormatW(L"PNG");
    const char *dir = "C:/tmp/clip-images";
    uint8_t out[256] = { 0 };

    // 1920x14000 exceeds CLIP_DIB_CAP (96 MiB) when unpacked to 32bpp BGRA, yet is a tiny PNG:
    // it must record and copy back as PNG without allocating an oversized CF_DIB.
    size_t tall_len = 0u;
    uint8_t *tall = make_solid_png(1920u, 14000u, &tall_len);
    CHECK(tall != NULL && tall_len > 0u && tall_len < CLIP_IMAGE_CAP);
    if (tall) {
        reset_all();
        fake_put_bytes(png_fmt, tall, tall_len);
        CHECK(switchblade_mac_clipboard_poll_image(42u, (const uint8_t *)dir, strlen(dir), out, sizeof(out)) > 0u);
        CHECK(g_fake_private_writes == 1);

        wchar_t wpath[MAX_PATH] = { 0 };
        swprintf(wpath, MAX_PATH, L"%lssb-clip-tall-%lu.png", base, (unsigned long)GetCurrentProcessId());
        CHECK(write_temp_bytes(wpath, tall, tall_len));
        char upath[MAX_PATH * 3] = { 0 };
        int un = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, upath, (int)sizeof(upath), NULL, NULL);
        CHECK(un > 1);

        reset_all();
        CHECK(switchblade_mac_write_clipboard_image(42u, (const uint8_t *)upath, (uint64_t)(un - 1)) == 1u);
        CHECK(fake_IsClipboardFormatAvailable(png_fmt) == TRUE);
        CHECK(fake_IsClipboardFormatAvailable(CF_DIB) == FALSE);
        DeleteFileW(wpath);
        free(tall);
    }

    // Small PNG still publishes both CF_DIB and PNG.
    size_t small_len = 0u;
    uint8_t *small_png = make_solid_png(16u, 16u, &small_len);
    CHECK(small_png != NULL && small_len > 0u);
    if (small_png) {
        wchar_t spath[MAX_PATH] = { 0 };
        swprintf(spath, MAX_PATH, L"%lssb-clip-small-%lu.png", base, (unsigned long)GetCurrentProcessId());
        CHECK(write_temp_bytes(spath, small_png, small_len));
        char supath[MAX_PATH * 3] = { 0 };
        int sn = WideCharToMultiByte(CP_UTF8, 0, spath, -1, supath, (int)sizeof(supath), NULL, NULL);
        CHECK(sn > 1);
        reset_all();
        CHECK(switchblade_mac_write_clipboard_image(42u, (const uint8_t *)supath, (uint64_t)(sn - 1)) == 1u);
        CHECK(fake_IsClipboardFormatAvailable(png_fmt) == TRUE);
        CHECK(fake_IsClipboardFormatAvailable(CF_DIB) == TRUE);
        DeleteFileW(spath);
        free(small_png);
    }
}

static void test_write_rich_wraps_bare_cf_html(void) {
    // Bare plugin HTML gets a valid CF_HTML header with exact fragment offsets (#1776).
    reset_all();
    const char *frag = "<b>bold</b>";
    CHECK(switchblade_mac_write_clipboard_rich(
        42u, (const uint8_t *)"bold", 4u, NULL, 0u,
        (const uint8_t *)frag, (uint64_t)strlen(frag)) == 1u);
    g_seen_seq = g_fake_seq;
    uint8_t buf[512] = { 0 };
    uint64_t got = switchblade_mac_clipboard_read_rich(42u, 1u, buf, sizeof(buf));
    size_t want_len = sb_win_clip_cf_html_size(strlen(frag));
    CHECK(got == (uint64_t)want_len);
    CHECK(sb_win_clip_has_cf_html_header(buf, (size_t)got));
    CHECK(memcmp(buf + SB_WIN_CF_HTML_HEADER_LEN + SB_WIN_CF_HTML_PREFIX_LEN,
                 frag, strlen(frag)) == 0);

    // Already-wrapped CF_HTML captured from another Windows app is preserved verbatim.
    reset_all();
    const char *native =
        "Version:1.0\r\nStartHTML:0000000055\r\nEndHTML:0000000075\r\n"
        "<html><b>hi</b></html>";
    size_t nlen = strlen(native);
    CHECK(switchblade_mac_write_clipboard_rich(
        42u, (const uint8_t *)"hi", 2u, NULL, 0u,
        (const uint8_t *)native, (uint64_t)nlen) == 1u);
    g_seen_seq = g_fake_seq;
    memset(buf, 0, sizeof(buf));
    got = switchblade_mac_clipboard_read_rich(42u, 1u, buf, sizeof(buf));
    CHECK(got == (uint64_t)nlen && memcmp(buf, native, nlen) == 0);
}

static void test_paste_back_skips_closed_recorded_target(void) {
    reset_all();
    g_fake_has_prev_window = 1;
    CHECK(clip_start_paste_back(0u) == 0u);
    CHECK(g_fake_send_input_calls == 0);
}

int main(void) {
    test_paste_inputs();
    test_password_managers_and_shell_classes();
    test_open_backoff_busy_and_toctou();
    run_clip_win_core_tests();
    test_secret_markers_and_owner_hwnd();
    test_read_clipboard_for_paste_markers();
    test_write_normalizes_lf_to_crlf();
    test_write_rich_wraps_bare_cf_html();
    test_image_poll_busy_toctou_and_private_write();
    test_recopy_after_delete_and_other_kind();
    test_image_size_cap_matches_write_limit();
    test_tall_png_copies_back_without_oversized_dib();
    test_listener_wake_retry_and_teardown();
    test_busy_text_not_swallowed_by_image_poll();
    test_integrity_helper();
    test_paste_back_skips_closed_recorded_target();
    CHECK(g_fake_send_input_calls == 0);
    fake_clear_slots();
    if (g_failures != 0) {
        fprintf(stderr, "clip_win_test: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("clip_win_test: ok\n");
    return 0;
}
