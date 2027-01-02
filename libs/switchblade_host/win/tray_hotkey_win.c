// Windows native slice: tray icon, permissions and misc DesktopHost services.
//
// Drop-in replacements for the symbols declared by libs/switchblade_host/host.blood (they keep the
// switchblade_mac_* C names on every OS). Semantics follow libs/switchblade_host/mac/*.m:
// - set_menu_bar_visible / set_menu_bar_title own Switchblade's status item. Windows has no menu
//   bar, so the equivalent is a notification-area (tray) icon on a hidden top-level window owned by
//   a dedicated message thread. The countdown title becomes the icon tooltip.
// - A tray left click posts UI_EV_HOTKEY / HOTKEY_TOGGLE, exactly like the mac status item; the
//   right click menu posts the same SWITCHBLADE_MENU_STATUS_* / SWITCHBLADE_EV_QUIT codes.
// - Camera privacy and desktop permissions use native Windows settings.
//
// Threading: nothing here blocks the UI thread on slow work. The tray window lives on its
// own message thread (CreateThread) and all shared state is guarded by an SRWLOCK.
//
// libs: user32.lib shell32.lib gdi32.lib ole32.lib uuid.lib windowscodecs.lib advapi32.lib
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define COBJMACROS
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <objbase.h>
#include <wincodec.h>
#include <appmodel.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "keys_win_core.h"
#include "tray_notify_win_core.h"

// libs/ui/win shell_win.c posts into the same UI inbox on any thread (it takes the inbox lock).
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

// libs/ui/shell_core.blood HostEvent kinds and menu codes (switchblade_abi.h).
#define SB_EV_MENU            9u
#define SB_EV_QUIT            10u
#define SB_EV_HOTKEY          11u
// Matches UI_QUIT_APP in libs/ui/win/compat/ui_host_abi.h (passed in HostEvent.mods).
#define SB_QUIT_APP           1u
#define SB_HOTKEY_TOGGLE      1
#define SB_MENU_STATUS_OPEN   105
#define SB_MENU_STATUS_SETTINGS 106
#define SB_MENU_TOGGLE_MENUBAR 107

#define SB_WEAK __attribute__((weak))

#define SB_TRAY_CLASS     L"SwitchbladeHiddenTray"
#define SBWM_TRAY          (WM_APP + 1u)
#define SBWM_TRAY_REFRESH  (WM_APP + 2u)
#define SBWM_TRAY_NOTIFY   (WM_APP + 3u)
#define SBWM_TRAY_SHUTDOWN (WM_APP + 4u)
#define SB_TRAY_UID        1u
#define SB_TIP_MAX       127u
#define SB_PATH_MAX      1024u

// Copied under g_tray_mu; window messages never carry a caller-supplied pointer.
static TrayNotifyQueue g_pending_balloons;
// One click URL per balloon accepted by Shell_NotifyIconW, in FIFO order (tray thread only).
static TrayLinkQueue g_balloon_links;
// Guarded by g_tray_mu: prevents a tray click that blurred and hid the panel from
// immediately reopening it on mouse release (#1334).
static TrayToggleGuard g_tray_toggle;

static SRWLOCK g_tray_init = SRWLOCK_INIT;
static SRWLOCK g_tray_mu = SRWLOCK_INIT;

static HANDLE  g_tray_thread;
static DWORD   g_tray_thread_id;
static HANDLE  g_tray_ready;
static bool    g_tray_atexit;
static HWND    g_tray_hwnd;
static UINT    g_tray_taskbar_msg;
static bool    g_tray_added;
static bool    g_tray_hidden;
static bool    g_tray_v4;
static uint64_t g_tray_host;
static bool    g_tray_visible;
static wchar_t g_tray_tip[SB_TIP_MAX + 1u] = L"Switchblade";
static wchar_t g_tray_meeting[SB_TIP_MAX + 1u];
static HICON   g_default_icon;
static UINT    g_default_icon_dpi;
static bool    g_default_icon_owned;
static HICON   g_app_big;
static HICON   g_app_small;
static wchar_t g_app_icon_path[SB_PATH_MAX];
static int     g_app_big_sz;
static int     g_app_sm_sz;

void switchblade_win_tray_shutdown(void);

void switchblade_win_tray_note_panel_visible(bool visible, bool from_blur) {
    uint64_t now_ms = (uint64_t)GetTickCount64();
    AcquireSRWLockExclusive(&g_tray_mu);
    tray_toggle_note_panel(&g_tray_toggle, visible, from_blur, now_ms);
    ReleaseSRWLockExclusive(&g_tray_mu);
}

static void tray_note_down(void) {
    uint64_t now_ms = (uint64_t)GetTickCount64();
    AcquireSRWLockExclusive(&g_tray_mu);
    tray_toggle_note_down(&g_tray_toggle, now_ms);
    ReleaseSRWLockExclusive(&g_tray_mu);
}

static void tray_post_toggle(bool from_mouse) {
    uint64_t now_ms = (uint64_t)GetTickCount64();
    AcquireSRWLockExclusive(&g_tray_mu);
    bool post = tray_toggle_should_post(&g_tray_toggle, from_mouse, now_ms);
    uint64_t host = g_tray_host;
    ReleaseSRWLockExclusive(&g_tray_mu);
    if (post && host != 0u) {
        (void)blood_ui_post_event(host, (uint64_t)SB_EV_HOTKEY, 0u, SB_HOTKEY_TOGGLE, 0);
    }
}

static UINT tray_dpi(HWND hwnd) {
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", NULL);
    UINT dpi = taskbar ? GetDpiForWindow(taskbar) : 0u;
    if (dpi == 0u && hwnd) dpi = GetDpiForWindow(hwnd);
    if (dpi == 0u) dpi = GetDpiForSystem();
    return dpi != 0u ? dpi : 96u;
}

static void tray_remove_icon(HWND hwnd) {
    if (!g_tray_added) return;
    NOTIFYICONDATAW del;
    memset(&del, 0, sizeof(del));
    del.cbSize = sizeof(del);
    del.hWnd = hwnd;
    del.uID = SB_TRAY_UID;
    (void)Shell_NotifyIconW(NIM_DELETE, &del);
    g_tray_added = false;
    g_tray_hidden = false;
    g_tray_v4 = false;
    tray_link_clear(&g_balloon_links);
}

static void tray_post(uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    uint64_t host;
    AcquireSRWLockShared(&g_tray_mu);
    host = g_tray_host;
    ReleaseSRWLockShared(&g_tray_mu);
    if (host != 0u) (void)blood_ui_post_event(host, kind, mods, a, b);
}

typedef int (WINAPI *SbSetPreferredAppModeFn)(int);
typedef void (WINAPI *SbFlushMenuThemesFn)(void);

static bool tray_system_is_dark(void) {
    static const wchar_t key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
    DWORD val = 1u;
    DWORD cb = (DWORD)sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &val, &cb) == ERROR_SUCCESS) {
        return val == 0u;
    }
    cb = (DWORD)sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &val, &cb) == ERROR_SUCCESS) {
        return val == 0u;
    }
    return false;
}

// Sync Win32 popup menu theming with the Windows taskbar theme (uxtheme ordinals 135/136:
// SetPreferredAppMode 0=Default, 1=AllowDark, 2=ForceDark, 3=ForceLight; FlushMenuThemes).
// Runs on the tray thread only; safe no-op when uxtheme.dll or either ordinal is unavailable.
static void tray_apply_menu_theme(void) {
    static bool resolved = false;
    static SbSetPreferredAppModeFn set_mode = NULL;
    static SbFlushMenuThemesFn flush_menus = NULL;
    if (!resolved) {
        resolved = true;
        HMODULE ux = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (ux) {
            set_mode = (SbSetPreferredAppModeFn)(uintptr_t)GetProcAddress(ux, MAKEINTRESOURCEA(135));
            flush_menus = (SbFlushMenuThemesFn)(uintptr_t)GetProcAddress(ux, MAKEINTRESOURCEA(136));
        }
    }
    if (set_mode) (void)set_mode(tray_system_is_dark() ? 2 : 3);
    if (flush_menus) flush_menus();
}

static void tray_context_menu(HWND hwnd, POINT anchor, bool has_anchor) {
    POINT pt = anchor;
    bool valid = has_anchor && (pt.x != 0 || pt.y != 0) && (pt.x != -1 || pt.y != -1);
    if (!valid && !GetCursorPos(&pt)) { pt.x = 0; pt.y = 0; }
    tray_apply_menu_theme();
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    (void)AppendMenuW(menu, MF_STRING, 1u, L"Open Switchblade");
    (void)AppendMenuW(menu, MF_STRING, 2u, L"Settings");
    (void)AppendMenuW(menu, MF_STRING, 3u, L"Hide Tray Icon");
    (void)AppendMenuW(menu, MF_SEPARATOR, 0u, NULL);
    (void)AppendMenuW(menu, MF_STRING, 4u, L"Quit Switchblade");
    (void)SetForegroundWindow(hwnd);
    int cmd = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
    (void)DestroyMenu(menu);
    (void)PostMessageW(hwnd, WM_NULL, 0u, 0u);
    switch (cmd) {
    case 1: tray_post((uint64_t)SB_EV_MENU, 0u, SB_MENU_STATUS_OPEN, 0); break;
    case 2: tray_post((uint64_t)SB_EV_MENU, 0u, SB_MENU_STATUS_SETTINGS, 0); break;
    case 3: tray_post((uint64_t)SB_EV_MENU, 0u, SB_MENU_TOGGLE_MENUBAR, 0); break;
    case 4: tray_post((uint64_t)SB_EV_QUIT, (uint64_t)SB_QUIT_APP, 0, 0); break;
    default: break;
    }
}

static void tray_ensure_default_icon(HWND hwnd) {
    UINT dpi = tray_dpi(hwnd);
    if (g_default_icon && g_default_icon_dpi == dpi) return;
    int cx = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    int cy = GetSystemMetricsForDpi(SM_CYSMICON, dpi);
    if (cx <= 0) cx = 16;
    if (cy <= 0) cy = 16;
    HINSTANCE inst = GetModuleHandleW(NULL);
    HICON loaded = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR);
    bool owned = loaded != NULL;
    if (!loaded) {
        loaded = (HICON)LoadImageW(NULL, IDI_APPLICATION, IMAGE_ICON, cx, cy,
                                   LR_DEFAULTCOLOR | LR_SHARED);
        owned = false;
    }
    if (loaded) {
        if (g_default_icon && g_default_icon_owned) (void)DestroyIcon(g_default_icon);
        g_default_icon = loaded;
        g_default_icon_owned = owned;
        g_default_icon_dpi = dpi;
    }
}

// Only the tray thread updates balloon contents and the matching click target.
// When Show Tray Icon is off, register a temporary NIS_HIDDEN icon so Windows still
// delivers the notification without showing an icon in the notification area.
static void tray_balloon(HWND hwnd, const wchar_t *title, const wchar_t *body, const wchar_t *url, bool sound) {
    if (!hwnd || !title || !title[0]) return;
    if (!g_tray_added) {
        tray_ensure_default_icon(hwnd);
        NOTIFYICONDATAW add;
        ZeroMemory(&add, sizeof(add));
        add.cbSize = (DWORD)sizeof(add);
        add.hWnd = hwnd;
        add.uID = SB_TRAY_UID;
        add.uFlags = NIF_MESSAGE | NIF_STATE | NIF_TIP;
        if (g_default_icon) add.uFlags |= NIF_ICON;
        add.uCallbackMessage = SBWM_TRAY;
        add.hIcon = g_default_icon;
        add.dwState = NIS_HIDDEN;
        add.dwStateMask = NIS_HIDDEN;
        lstrcpynW(add.szTip, L"Switchblade", ARRAYSIZE(add.szTip));
        if (!Shell_NotifyIconW(NIM_ADD, &add)) return;
        g_tray_added = true;
        g_tray_hidden = true;
        NOTIFYICONDATAW ver;
        ZeroMemory(&ver, sizeof(ver));
        ver.cbSize = (DWORD)sizeof(ver);
        ver.hWnd = hwnd;
        ver.uID = SB_TRAY_UID;
        ver.uVersion = NOTIFYICON_VERSION_4;
        g_tray_v4 = Shell_NotifyIconW(NIM_SETVERSION, &ver) != FALSE;
    }
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = (DWORD)sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = SB_TRAY_UID;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | (sound ? 0u : NIIF_NOSOUND);
    // Shell_NotifyIconW treats an empty szInfo as removing any active balloon.
    if (body && body[0]) {
        lstrcpynW(nid.szInfoTitle, title, ARRAYSIZE(nid.szInfoTitle));
        lstrcpynW(nid.szInfo, body, ARRAYSIZE(nid.szInfo));
    } else {
        lstrcpynW(nid.szInfoTitle, L"Switchblade", ARRAYSIZE(nid.szInfoTitle));
        lstrcpynW(nid.szInfo, title, ARRAYSIZE(nid.szInfo));
    }
    if (Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        tray_link_push(&g_balloon_links, url);
    } else if (g_tray_hidden && g_balloon_links.count == 0u) {
        tray_remove_icon(hwnd);
    }
}

// Runs on the tray thread only.
static void tray_apply(void) {
    wchar_t base[SB_TIP_MAX + 1u];
    wchar_t meeting[SB_TIP_MAX + 1u];
    wchar_t tip[SB_TIP_MAX + 1u];
    HICON icon_copy = NULL;
    bool want;
    HWND hwnd;
    AcquireSRWLockShared(&g_tray_mu);
    hwnd = g_tray_hwnd;
    want = g_tray_visible;
    // Copy under the lock so switchblade_mac_set_app_icon can destroy replaced HICONs safely.
    HICON app_icon = g_app_small ? g_app_small : g_app_big;
    if (app_icon) icon_copy = CopyIcon(app_icon);
    memcpy(base, g_tray_tip, sizeof(base));
    memcpy(meeting, g_tray_meeting, sizeof(meeting));
    ReleaseSRWLockShared(&g_tray_mu);
    if (!hwnd) {
        if (icon_copy) (void)DestroyIcon(icon_copy);
        return;
    }
    if (meeting[0] == L'\0') {
        memcpy(tip, base, sizeof(tip));
    } else if (base[0] == L'\0' || wcscmp(base, L"Switchblade") == 0) {
        (void)_snwprintf_s(tip, SB_TIP_MAX + 1u, _TRUNCATE, L"Switchblade · %ls", meeting);
    } else {
        (void)_snwprintf_s(tip, SB_TIP_MAX + 1u, _TRUNCATE, L"%ls · %ls", base, meeting);
    }
    tip[SB_TIP_MAX] = L'\0';

    tray_ensure_default_icon(hwnd);
    HICON icon = icon_copy ? icon_copy : g_default_icon;

    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = SB_TRAY_UID;
    // NOTIFYICON_VERSION_4 suppresses the standard szTip tooltip unless NIF_SHOWTIP is set.
    nid.uFlags = NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP | NIF_STATE;
    if (icon) nid.uFlags |= NIF_ICON;
    nid.uCallbackMessage = SBWM_TRAY;
    nid.hIcon = icon;
    nid.dwState = 0u;
    nid.dwStateMask = NIS_HIDDEN;
    memcpy(nid.szTip, tip, sizeof(nid.szTip));
    nid.szTip[SB_TIP_MAX] = L'\0';

    if (want) {
        if (!g_tray_added) {
            if (Shell_NotifyIconW(NIM_ADD, &nid)) {
                g_tray_added = true;
                g_tray_hidden = false;
                NOTIFYICONDATAW ver;
                memset(&ver, 0, sizeof(ver));
                ver.cbSize = sizeof(ver);
                ver.hWnd = hwnd;
                ver.uID = SB_TRAY_UID;
                ver.uVersion = NOTIFYICON_VERSION_4;
                g_tray_v4 = Shell_NotifyIconW(NIM_SETVERSION, &ver) != FALSE;
            }
        } else if (Shell_NotifyIconW(NIM_MODIFY, &nid)) {
            g_tray_hidden = false;
        }
    } else if (g_tray_added && !g_tray_hidden) {
        NOTIFYICONDATAW del;
        memset(&del, 0, sizeof(del));
        del.cbSize = sizeof(del);
        del.hWnd = hwnd;
        del.uID = SB_TRAY_UID;
        if (Shell_NotifyIconW(NIM_DELETE, &del)) {
            g_tray_added = false;
            g_tray_hidden = false;
            g_tray_v4 = false;
            tray_link_clear(&g_balloon_links);
        }
    }
    if (icon_copy) (void)DestroyIcon(icon_copy);
}

static LRESULT CALLBACK tray_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case SBWM_TRAY_REFRESH:
        tray_apply();
        return 0;
    case SBWM_TRAY_SHUTDOWN:
        (void)DestroyWindow(hwnd);
        return 0;
    case SBWM_TRAY_NOTIFY: {
        for (;;) {
            TrayNotifyText t;
            AcquireSRWLockExclusive(&g_tray_mu);
            bool have = tray_notify_pop(&g_pending_balloons, &t);
            ReleaseSRWLockExclusive(&g_tray_mu);
            if (!have) break;
            tray_balloon(hwnd, t.title, t.body, t.url, t.sound);
            SecureZeroMemory(&t, sizeof(t));
        }
        return 0;
    }
    case SBWM_TRAY: {
        UINT ev = g_tray_v4 ? LOWORD(lp) : (UINT)lp;
        if (ev == NIN_BALLOONUSERCLICK || ev == NIN_BALLOONTIMEOUT || ev == NIN_BALLOONHIDE) {
            wchar_t link[SB_TRAY_URL_CAP];
            bool have_link = tray_link_pop(&g_balloon_links, link, ARRAYSIZE(link));
            if (ev == NIN_BALLOONUSERCLICK && have_link && link[0]) {
                ShellExecuteW(NULL, L"open", link, NULL, NULL, SW_SHOWNORMAL);
            }
            SecureZeroMemory(link, sizeof(link));
            if (g_tray_hidden && g_balloon_links.count == 0u) {
                AcquireSRWLockShared(&g_tray_mu);
                bool keep = g_tray_visible;
                ReleaseSRWLockShared(&g_tray_mu);
                if (!keep) tray_remove_icon(hwnd);
            }
        } else if (ev == WM_LBUTTONDOWN) {
            tray_note_down();
        } else if (g_tray_v4) {
            // Under NOTIFYICON_VERSION_4, WM_LBUTTONUP fires alongside NIN_SELECT and
            // WM_RBUTTONUP fires alongside WM_CONTEXTMENU; handle only the v4 events.
            if (ev == NIN_SELECT || ev == NIN_KEYSELECT) {
                tray_post_toggle(ev == NIN_SELECT);
            } else if (ev == WM_CONTEXTMENU) {
                POINT pt = { GET_X_LPARAM(wp), GET_Y_LPARAM(wp) };
                tray_context_menu(hwnd, pt, true);
            }
        } else if (ev == WM_LBUTTONUP) {
            tray_post_toggle(true);
        } else if (ev == WM_RBUTTONUP) {
            POINT pt = { 0, 0 };
            tray_context_menu(hwnd, pt, false);
        }
        return 0;
    }
    case WM_DPICHANGED:
        tray_apply();
        return 0;
    case WM_SETTINGCHANGE:
        if (lp && wcscmp((const wchar_t *)lp, L"ImmersiveColorSet") == 0) {
            tray_apply();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_ENDSESSION:
        if (wp) tray_remove_icon(hwnd);
        return 0;
    case WM_DESTROY:
        tray_remove_icon(hwnd);
        if (g_default_icon && g_default_icon_owned) (void)DestroyIcon(g_default_icon);
        g_default_icon = NULL;
        g_default_icon_owned = false;
        g_default_icon_dpi = 0u;
        AcquireSRWLockExclusive(&g_tray_mu);
        g_tray_hwnd = NULL;
        tray_notify_clear(&g_pending_balloons);
        ReleaseSRWLockExclusive(&g_tray_mu);
        PostQuitMessage(0);
        return 0;
    default:
        if (g_tray_taskbar_msg != 0u && msg == g_tray_taskbar_msg) {
            // Explorer restarted: the shell dropped every tray icon, so add ours again.
            g_tray_added = false;
            g_tray_hidden = false;
            g_tray_v4 = false;
            tray_link_clear(&g_balloon_links);
            tray_apply();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static DWORD WINAPI tray_thread_proc(LPVOID param) {
    HANDLE ready = (HANDLE)param;
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = tray_wndproc;
    wc.hInstance = inst;
    wc.lpszClassName = SB_TRAY_CLASS;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        if (ready) (void)SetEvent(ready);
        return 0;
    }
    // A hidden top-level window (never shown) receives tray callbacks and the TaskbarCreated
    // broadcast; a HWND_MESSAGE window would miss the latter.
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, SB_TRAY_CLASS, L"Switchblade", WS_POPUP,
                                0, 0, 0, 0, NULL, NULL, inst, NULL);
    if (!hwnd) {
        if (ready) (void)SetEvent(ready);
        return 0;
    }
    g_tray_taskbar_msg = RegisterWindowMessageW(L"TaskbarCreated");
    AcquireSRWLockExclusive(&g_tray_mu);
    g_tray_hwnd = hwnd;
    ReleaseSRWLockExclusive(&g_tray_mu);
    if (ready) (void)SetEvent(ready);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0u, 0u) > 0) {
        (void)TranslateMessage(&msg);
        (void)DispatchMessageW(&msg);
    }
    (void)UnregisterClassW(SB_TRAY_CLASS, inst);
    return 0;
}

static bool tray_ensure(void) {
    AcquireSRWLockExclusive(&g_tray_init);
    if (!g_tray_thread) {
        g_tray_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (g_tray_ready) {
            g_tray_thread = CreateThread(NULL, 0u, tray_thread_proc, g_tray_ready, 0u, &g_tray_thread_id);
            if (!g_tray_thread) {
                (void)CloseHandle(g_tray_ready);
                g_tray_ready = NULL;
                g_tray_thread_id = 0u;
            } else {
                if (!g_tray_atexit) {
                    g_tray_atexit = true;
                    (void)atexit(switchblade_win_tray_shutdown);
                }
                (void)WaitForSingleObject(g_tray_ready, 5000u);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_tray_init);
    bool ok;
    AcquireSRWLockShared(&g_tray_mu);
    ok = g_tray_hwnd != NULL;
    ReleaseSRWLockShared(&g_tray_mu);
    return ok;
}

void switchblade_win_tray_shutdown(void) {
    AcquireSRWLockExclusive(&g_tray_init);
    HANDLE thread = g_tray_thread;
    DWORD tid = g_tray_thread_id;
    HANDLE ready = g_tray_ready;
    g_tray_thread = NULL;
    g_tray_thread_id = 0u;
    g_tray_ready = NULL;
    ReleaseSRWLockExclusive(&g_tray_init);

    if (thread) {
        HWND hwnd;
        AcquireSRWLockShared(&g_tray_mu);
        hwnd = g_tray_hwnd;
        ReleaseSRWLockShared(&g_tray_mu);
        if (GetCurrentThreadId() == tid) {
            if (hwnd) (void)DestroyWindow(hwnd);
        } else {
            if (hwnd) {
                (void)PostMessageW(hwnd, SBWM_TRAY_SHUTDOWN, 0u, 0);
            } else if (tid != 0u) {
                (void)PostThreadMessageW(tid, WM_QUIT, 0u, 0);
            }
            if (WaitForSingleObject(thread, 3000u) == WAIT_TIMEOUT && hwnd) {
                NOTIFYICONDATAW del;
                memset(&del, 0, sizeof(del));
                del.cbSize = sizeof(del);
                del.hWnd = hwnd;
                del.uID = SB_TRAY_UID;
                (void)Shell_NotifyIconW(NIM_DELETE, &del);
            }
        }
        (void)CloseHandle(thread);
    }
    if (ready) (void)CloseHandle(ready);

    AcquireSRWLockExclusive(&g_tray_mu);
    HICON old_big = g_app_big;
    HICON old_sm = g_app_small;
    g_app_big = NULL;
    g_app_small = NULL;
    g_app_icon_path[0] = L'\0';
    g_app_big_sz = 0;
    g_app_sm_sz = 0;
    g_tray_host = 0u;
    g_tray_visible = false;
    tray_notify_clear(&g_pending_balloons);
    ReleaseSRWLockExclusive(&g_tray_mu);
    if (old_big) (void)DestroyIcon(old_big);
    if (old_sm && old_sm != old_big) (void)DestroyIcon(old_sm);
}

// Post through the tray icon, registering a temporary NIS_HIDDEN icon when Show Tray Icon
// is off so notifications still appear without adding a visible tray icon.
uint64_t switchblade_win_tray_balloon(const wchar_t *title, const wchar_t *body, const wchar_t *url, bool sound) {
    if (!title || !title[0] || !tray_ensure()) return 0u;

    TrayNotifyText t = { .sound = sound };
    lstrcpynW(t.title, title, ARRAYSIZE(t.title));
    if (body) lstrcpynW(t.body, body, ARRAYSIZE(t.body));
    if (url && wcslen(url) < ARRAYSIZE(t.url)) wcscpy_s(t.url, ARRAYSIZE(t.url), url);
    AcquireSRWLockExclusive(&g_tray_mu);
    HWND hwnd = g_tray_hwnd;
    bool ok = hwnd && tray_notify_push(&g_pending_balloons, &t);
    if (ok && !PostMessageW(hwnd, SBWM_TRAY_NOTIFY, 0u, 0)) {
        tray_notify_pop_back(&g_pending_balloons);
        ok = false;
    }
    ReleaseSRWLockExclusive(&g_tray_mu);
    SecureZeroMemory(&t, sizeof(t));
    return ok;
}

// ---------------------------------------------------------------------------
// UTF-8 <-> UTF-16 and path helpers (UTF-8 at the ABI, wide Win32 APIs inside).
// ---------------------------------------------------------------------------

static bool w_append(wchar_t *dst, size_t cap, const wchar_t *src) {
    size_t d = wcslen(dst);
    size_t n = wcslen(src);
    if (d + n >= cap) return false;
    memcpy(dst + d, src, (n + 1u) * sizeof(wchar_t));
    return true;
}

static void w_dirname(wchar_t *path) {
    wchar_t *slash = wcsrchr(path, L'\\');
    if (slash) *slash = L'\0';
}

static bool w_is_file(const wchar_t *path) {
    DWORD attrs = GetFileAttributesW(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

static void exe_dir(wchar_t *out, size_t cap) {
    DWORD n = GetModuleFileNameW(NULL, out, (DWORD)cap);
    if (n == 0u || (size_t)n >= cap) {
        out[0] = L'\0';
        return;
    }
    w_dirname(out);
}

static bool path_under(const wchar_t *base, const wchar_t *rel, const wchar_t *stem,
                       const wchar_t *ext, wchar_t *out, size_t cap) {
    if (!base[0] || !cap) return false;
    wchar_t tmp[SB_PATH_MAX];
    if (cap > ARRAYSIZE(tmp)) cap = ARRAYSIZE(tmp);
    tmp[0] = L'\0';
    if (!w_append(tmp, cap, base) || !w_append(tmp, cap, L"\\") ||
        (rel[0] && (!w_append(tmp, cap, rel) || !w_append(tmp, cap, L"\\"))) ||
        !w_append(tmp, cap, stem) || !w_append(tmp, cap, ext)) {
        return false;
    }
    if (!w_is_file(tmp)) return false;
    return wcscpy_s(out, cap, tmp) == 0;
}

static bool find_icon_stem(const wchar_t *stem, wchar_t *out, size_t cap) {
    wchar_t dir[SB_PATH_MAX];
    exe_dir(dir, SB_PATH_MAX);
    if (!dir[0]) return false;
    if (path_under(dir, L"icons", stem, L".png", out, cap)) return true;
    if (path_under(dir, L"assets\\icons", stem, L".png", out, cap)) return true;
    if (path_under(dir, L"..\\Resources\\icons", stem, L".png", out, cap)) return true;
    wchar_t walk[SB_PATH_MAX];
    wcscpy_s(walk, ARRAYSIZE(walk), dir);
    for (int up = 0; up < 5; up++) {
        w_dirname(walk);
        if (!walk[0]) break;
        if (path_under(walk, L"assets\\icons", stem, L".png", out, cap)) return true;
    }
    wchar_t cwd[SB_PATH_MAX];
    DWORD n = GetCurrentDirectoryW((DWORD)SB_PATH_MAX, cwd);
    if (n > 0u && (size_t)n < SB_PATH_MAX && path_under(cwd, L"assets\\icons", stem, L".png", out, cap)) {
        return true;
    }
    return false;
}

static bool icon_stem(const uint8_t *slug, uint64_t len, wchar_t *stem, size_t cap, wchar_t *legacy,
                      size_t legacy_cap) {
    if (!slug || len == 0u || len > 32u) return false;
    char raw[33];
    memcpy(raw, slug, (size_t)len);
    raw[len] = '\0';
    char clean[33];
    size_t s = 0u;
    size_t e = (size_t)len;
    while (s < e && isspace((unsigned char)raw[s])) s++;
    while (e > s && isspace((unsigned char)raw[e - 1u])) e--;
    size_t n = e - s;
    if (n == 0u || n >= sizeof(clean)) return false;
    for (size_t i = 0u; i < n; i++) {
        unsigned char c = (unsigned char)raw[s + i];
        clean[i] = (char)tolower(c);
    }
    clean[n] = '\0';

    legacy[0] = L'\0';
    const char *base = clean;
    bool blood = false;
    if (strcmp(clean, "blood") == 0) {
        base = "titanium";
        blood = true;
    } else if (n > 6u && strcmp(clean + n - 6u, "-blood") == 0) {
        clean[n - 6u] = '\0';
        base = clean;
        blood = true;
    }
    static const char *const known[] = { "titanium", "silver", "stealth", "copper", "amber" };
    bool ok = false;
    for (size_t i = 0u; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcmp(base, known[i]) == 0) { ok = true; break; }
    }
    if (!ok) return false;

    size_t bn = strlen(base);
    if (bn >= cap) return false;
    for (size_t i = 0u; i < bn; i++) stem[i] = (wchar_t)(unsigned char)base[i];
    stem[bn] = L'\0';
    if (blood) {
        if (!w_append(stem, cap, L"-blood")) return false;
        if (strcmp(base, "titanium") == 0 && legacy_cap >= ARRAYSIZE(L"blood")) {
            wcscpy_s(legacy, legacy_cap, L"blood");
        }
    }
    return true;
}

static bool resolve_app_icon(const uint8_t *slug, uint64_t slug_len, wchar_t *out, size_t cap) {
    wchar_t stem[64];
    wchar_t legacy[32];
    if (!icon_stem(slug, slug_len, stem, sizeof(stem) / sizeof(stem[0]), legacy,
                   sizeof(legacy) / sizeof(legacy[0]))) {
        return false;
    }
    if (find_icon_stem(stem, out, cap)) return true;
    if (legacy[0] && find_icon_stem(legacy, out, cap)) return true;
    return false;
}

// ---------------------------------------------------------------------------
// PNG/ICO -> HICON (the shipped art is PNG; LoadImageW only understands ICO/BMP, so WIC decodes).
// ---------------------------------------------------------------------------

static HICON hicon_from_wic_source(IWICImagingFactory *fac, IWICBitmapSource *base,
                                   UINT sw, UINT sh, int size) {
    HICON icon = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICBitmap *bmp = NULL;
    IWICBitmapLock *lock = NULL;
    IWICBitmapSource *src = base;

    if (size > 0 && size <= 4096 && (sw != (UINT)size || sh != (UINT)size)) {
        if (FAILED(IWICImagingFactory_CreateBitmapScaler(fac, &scaler))) goto done;
        if (FAILED(IWICBitmapScaler_Initialize(scaler, base, (UINT)size, (UINT)size,
                                               WICBitmapInterpolationModeHighQualityCubic))) {
            goto done;
        }
        src = (IWICBitmapSource *)scaler;
    }
    if (FAILED(IWICImagingFactory_CreateBitmapFromSource(fac, src, WICBitmapCacheOnLoad, &bmp))) {
        goto done;
    }
    UINT w = 0u;
    UINT h = 0u;
    if (FAILED(IWICBitmap_GetSize(bmp, &w, &h)) || w == 0u || h == 0u || w > 4096u || h > 4096u) goto done;
    WICRect rect;
    rect.X = 0;
    rect.Y = 0;
    rect.Width = (INT)w;
    rect.Height = (INT)h;
    if (FAILED(IWICBitmap_Lock(bmp, &rect, WICBitmapLockRead, &lock))) goto done;
    UINT stride = 0u;
    UINT cb = 0u;
    BYTE *pixels = NULL;
    if (FAILED(IWICBitmapLock_GetStride(lock, &stride)) || stride < w * 4u) goto done;
    if (FAILED(IWICBitmapLock_GetDataPointer(lock, &cb, &pixels)) || !pixels) goto done;

    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = (LONG)w;
    bi.bmiHeader.biHeight = -(LONG)h;
    bi.bmiHeader.biPlanes = 1u;
    bi.bmiHeader.biBitCount = 32u;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    HBITMAP color = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0u);
    if (!color || !bits) {
        if (color) (void)DeleteObject(color);
        goto done;
    }
    for (UINT y = 0u; y < h; y++) {
        memcpy((BYTE *)bits + (size_t)y * (size_t)w * 4u, pixels + (size_t)y * stride, (size_t)w * 4u);
    }

    size_t mask_row = (((size_t)w + 31u) / 32u) * 4u;
    BYTE *mask_bits = (BYTE *)calloc(mask_row, h);
    HBITMAP mask = mask_bits ? CreateBitmap((int)w, (int)h, 1u, 1u, mask_bits) : NULL;
    free(mask_bits);
    if (!mask) {
        (void)DeleteObject(color);
        goto done;
    }
    ICONINFO ii;
    memset(&ii, 0, sizeof(ii));
    ii.fIcon = TRUE;
    ii.hbmColor = color;
    ii.hbmMask = mask;
    icon = CreateIconIndirect(&ii);
    (void)DeleteObject(color);
    (void)DeleteObject(mask);

done:
    if (lock) IWICBitmapLock_Release(lock);
    if (bmp) IWICBitmap_Release(bmp);
    if (scaler) IWICBitmapScaler_Release(scaler);
    return icon;
}

// Decode a PNG once through one WIC factory/decoder/frame, cache the 32bpp BGRA pixels in memory,
// and scale that single decoded bitmap to both requested icon sizes.
static void hicons_from_wic(const wchar_t *path, int big_sz, int sm_sz,
                            HICON *out_big, HICON *out_sm) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool uninit = (hr == S_OK || hr == S_FALSE);
    IWICImagingFactory *fac = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *conv = NULL;
    IWICBitmap *cached = NULL;

    if (!(hr == S_OK || hr == S_FALSE || hr == RPC_E_CHANGED_MODE)) return;
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IWICImagingFactory, (void **)&fac))) {
        goto done;
    }
    if (FAILED(IWICImagingFactory_CreateDecoderFromFilename(fac, path, NULL, GENERIC_READ,
                                                            WICDecodeMetadataCacheOnDemand, &dec))) {
        goto done;
    }
    if (FAILED(IWICBitmapDecoder_GetFrame(dec, 0u, &frame))) goto done;
    if (FAILED(IWICImagingFactory_CreateFormatConverter(fac, &conv))) goto done;
    if (FAILED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)frame,
                                              &GUID_WICPixelFormat32bppBGRA,
                                              WICBitmapDitherTypeNone, NULL, 0.0,
                                              WICBitmapPaletteTypeCustom))) {
        goto done;
    }
    UINT sw = 0u;
    UINT sh = 0u;
    if (FAILED(IWICFormatConverter_GetSize(conv, &sw, &sh)) || sw == 0u || sh == 0u) goto done;
    IWICBitmapSource *base = (IWICBitmapSource *)conv;
    if (sw <= 4096u && sh <= 4096u
        && SUCCEEDED(IWICImagingFactory_CreateBitmapFromSource(fac, base, WICBitmapCacheOnLoad, &cached))) {
        base = (IWICBitmapSource *)cached;
    }
    *out_big = hicon_from_wic_source(fac, base, sw, sh, big_sz);
    if (sm_sz != big_sz) *out_sm = hicon_from_wic_source(fac, base, sw, sh, sm_sz);

done:
    if (cached) IWICBitmap_Release(cached);
    if (conv) IWICFormatConverter_Release(conv);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (fac) IWICImagingFactory_Release(fac);
    if (uninit) CoUninitialize();
}

static bool path_has_png_ext(const wchar_t *path) {
    if (!path) return false;
    size_t n = wcslen(path);
    if (n < 4u || path[n - 4u] != L'.') return false;
    wchar_t c0 = path[n - 3u];
    wchar_t c1 = path[n - 2u];
    wchar_t c2 = path[n - 1u];
    return (c0 == L'p' || c0 == L'P') && (c1 == L'n' || c1 == L'N') && (c2 == L'g' || c2 == L'G');
}

static void load_app_icon_pair(const wchar_t *path, int big_sz, int sm_sz,
                               HICON *out_big, HICON *out_sm) {
    *out_big = NULL;
    *out_sm = NULL;
    if (!path || !path[0]) return;
    if (path_has_png_ext(path)) {
        hicons_from_wic(path, big_sz, sm_sz, out_big, out_sm);
        return;
    }
    *out_big = (HICON)LoadImageW(NULL, path, IMAGE_ICON, big_sz, big_sz, LR_LOADFROMFILE);
    if (sm_sz != big_sz) {
        *out_sm = (HICON)LoadImageW(NULL, path, IMAGE_ICON, sm_sz, sm_sz, LR_LOADFROMFILE);
    }
}

// ---------------------------------------------------------------------------
// Tray icon (mac NSStatusItem) and app icon (mac NSApp.applicationIconImage).
// ---------------------------------------------------------------------------

uint64_t switchblade_mac_set_menu_bar_visible(uint64_t host, uint64_t visible) {
    if (visible > 1u) return 0u;
    if (!tray_ensure()) return 0u;
    HWND hwnd;
    AcquireSRWLockExclusive(&g_tray_mu);
    if (host != 0u) g_tray_host = host;
    g_tray_visible = visible != 0u;
    hwnd = g_tray_hwnd;
    ReleaseSRWLockExclusive(&g_tray_mu);
    if (hwnd) (void)PostMessageW(hwnd, SBWM_TRAY_REFRESH, 0u, 0u);
    return 1u;
}

uint64_t switchblade_mac_set_menu_bar_title(uint64_t host, const uint8_t *title, uint64_t title_len) {
    (void)host;
    wchar_t tip[SB_TIP_MAX + 1u];
    tip[0] = L'\0';
    if (title && title_len > 0u) {
        uint64_t n = title_len > 0x7fffffffu ? 0x7fffffffu : title_len;
        int need = MultiByteToWideChar(CP_UTF8, 0, (const char *)title, (int)n, NULL, 0);
        if (need > 0) {
            wchar_t *wide = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
            if (wide) {
                if (MultiByteToWideChar(CP_UTF8, 0, (const char *)title, (int)n, wide, need) > 0) {
                    size_t k = (size_t)need;
                    if (k > SB_TIP_MAX) k = SB_TIP_MAX;
                    memcpy(tip, wide, k * sizeof(wchar_t));
                    tip[k] = L'\0';
                }
                free(wide);
            }
        }
    }
    if (tip[0] == L'\0') wcscpy_s(tip, ARRAYSIZE(tip), L"Switchblade");
    HWND hwnd;
    AcquireSRWLockExclusive(&g_tray_mu);
    memcpy(g_tray_tip, tip, sizeof(g_tray_tip));
    hwnd = g_tray_hwnd;
    ReleaseSRWLockExclusive(&g_tray_mu);
    if (hwnd) (void)PostMessageW(hwnd, SBWM_TRAY_REFRESH, 0u, 0u);
    return 1u;
}

// The calendar feature's macOS menu bar meeting line has no separate status item on Windows;
// join it to the tray tooltip so the next meeting remains visible while Switchblade is hidden.
uint64_t switchblade_mac_set_menu_bar_meeting(uint64_t host, const uint8_t *line, uint64_t line_len) {
    (void)host;
    wchar_t meeting[SB_TIP_MAX + 1u];
    meeting[0] = L'\0';
    if (line && line_len > 0u) {
        uint64_t n = line_len > 0x7fffffffu ? 0x7fffffffu : line_len;
        int need = MultiByteToWideChar(CP_UTF8, 0, (const char *)line, (int)n, NULL, 0);
        if (need > 0) {
            wchar_t *wide = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
            if (wide) {
                if (MultiByteToWideChar(CP_UTF8, 0, (const char *)line, (int)n, wide, need) > 0) {
                    size_t k = (size_t)need;
                    if (k > SB_TIP_MAX) k = SB_TIP_MAX;
                    memcpy(meeting, wide, k * sizeof(wchar_t));
                    meeting[k] = L'\0';
                }
                free(wide);
            }
        }
    }
    HWND hwnd;
    AcquireSRWLockExclusive(&g_tray_mu);
    memcpy(g_tray_meeting, meeting, sizeof(g_tray_meeting));
    hwnd = g_tray_hwnd;
    ReleaseSRWLockExclusive(&g_tray_mu);
    if (hwnd) (void)PostMessageW(hwnd, SBWM_TRAY_REFRESH, 0u, 0u);
    return 1u;
}

// icons_win.c owns the strong app-icon resolver; this copy keeps the tray slice self-contained.
SB_WEAK uint64_t switchblade_mac_app_icon_path(const uint8_t *slug, uint64_t slug_len, uint8_t *out,
                                       uint64_t out_cap) {
    if (!out || out_cap == 0u) return 0u;
    wchar_t path[SB_PATH_MAX];
    if (!resolve_app_icon(slug, slug_len, path, SB_PATH_MAX)) return 0u;
    int wlen = (int)wcslen(path);
    int need = WideCharToMultiByte(CP_UTF8, 0, path, wlen, NULL, 0, NULL, NULL);
    if (need <= 0 || (uint64_t)need > out_cap) return 0u;
    if (WideCharToMultiByte(CP_UTF8, 0, path, wlen, (char *)out, need, NULL, NULL) != need) return 0u;
    return (uint64_t)need;
}

typedef struct {
    HICON big;
    HICON sm;
    HWND tray_hwnd;
    DWORD pid;
    DWORD tid;
} IconApply;

static BOOL CALLBACK apply_icon_window(HWND hwnd, LPARAM lp) {
    const IconApply *ia = (const IconApply *)lp;
    // The tray window is hidden and receives its icon through Shell_NotifyIconW (SBWM_TRAY_REFRESH).
    if (hwnd == ia->tray_hwnd) return TRUE;
    DWORD pid = 0u;
    DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ia->pid) return TRUE;
    if (tid == ia->tid) {
        // Same-thread windows dispatch directly without waiting on a message pump, including the
        // launcher window while hidden before its first summon.
        if (ia->big) (void)SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)ia->big);
        if (ia->sm) (void)SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)ia->sm);
        return TRUE;
    }
    // Skip hidden or tool-only cross-thread windows (COM/IME/GDI+ helpers, overlays) so a busy or
    // non-pumping worker thread cannot stall the UI thread for 100 ms per WM_SETICON.
    if (!IsWindowVisible(hwnd)) return TRUE;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) return TRUE;
    // Keep cross-thread delivery synchronous so replaced HICONs can be destroyed after EnumWindows.
    if (ia->big) {
        (void)SendMessageTimeoutW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)ia->big,
                                  SMTO_ABORTIFHUNG, 100u, NULL);
    }
    if (ia->sm) {
        (void)SendMessageTimeoutW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)ia->sm,
                                  SMTO_ABORTIFHUNG, 100u, NULL);
    }
    return TRUE;
}

uint64_t switchblade_mac_set_app_icon(const uint8_t *slug, uint64_t len) {
    uint8_t resolved[SB_PATH_MAX];
    uint64_t n = switchblade_mac_app_icon_path(slug, len, resolved, sizeof(resolved));
    if (n == 0u || n >= sizeof(resolved)) return 0u;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)resolved, (int)n, NULL, 0);
    if (wlen <= 0 || (size_t)wlen >= SB_PATH_MAX) return 0u;
    wchar_t path[SB_PATH_MAX];
    if (MultiByteToWideChar(CP_UTF8, 0, (const char *)resolved, (int)n, path, wlen) != wlen) return 0u;
    path[wlen] = L'\0';
    HWND tray_hwnd;
    AcquireSRWLockShared(&g_tray_mu);
    tray_hwnd = g_tray_hwnd;
    ReleaseSRWLockShared(&g_tray_mu);
    UINT dpi = tray_dpi(tray_hwnd);
    int big_sz = GetSystemMetricsForDpi(SM_CXICON, dpi);
    int sm_sz = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    if (big_sz <= 0) big_sz = 32;
    if (sm_sz <= 0) sm_sz = 16;

    AcquireSRWLockShared(&g_tray_mu);
    bool already_applied = (g_app_big != NULL || g_app_small != NULL)
        && g_app_big_sz == big_sz
        && g_app_sm_sz == sm_sz
        && wcscmp(g_app_icon_path, path) == 0;
    ReleaseSRWLockShared(&g_tray_mu);
    if (already_applied) return 1u;

    HICON big = NULL;
    HICON sm = NULL;
    load_app_icon_pair(path, big_sz, sm_sz, &big, &sm);
    if (!big && !sm) return 0u;
    IconApply ia;
    ia.big = big ? big : sm;
    ia.sm = sm ? sm : big;
    ia.tray_hwnd = tray_hwnd;
    ia.pid = GetCurrentProcessId();
    ia.tid = GetCurrentThreadId();
    (void)EnumWindows(apply_icon_window, (LPARAM)&ia);

    HWND hwnd;
    AcquireSRWLockExclusive(&g_tray_mu);
    HICON old_big = g_app_big;
    HICON old_sm = g_app_small;
    g_app_big = ia.big;
    g_app_small = ia.sm;
    wcscpy_s(g_app_icon_path, ARRAYSIZE(g_app_icon_path), path);
    g_app_big_sz = big_sz;
    g_app_sm_sz = sm_sz;
    hwnd = g_tray_hwnd;
    ReleaseSRWLockExclusive(&g_tray_mu);
    if (hwnd) (void)PostMessageW(hwnd, SBWM_TRAY_REFRESH, 0u, 0u);
    if (old_big) (void)DestroyIcon(old_big);
    if (old_sm && old_sm != old_big) (void)DestroyIcon(old_sm);
    return 1u;
}

// ---------------------------------------------------------------------------
extern uint64_t switchblade_win_keys_set_summon(uint64_t host, uint64_t copilot, uint32_t double_tap_mod);

// The UI window owns RegisterHotKey for normal summon and custom shortcuts.
// Windows reserves Win+Shift+F23 (the Copilot key; error 1409) and cannot bind bare
// double-tap modifiers via RegisterHotKey, so those sentinels route to the opt-in
// WH_KEYBOARD_LL hook in keys_win.c instead.
uint64_t switchblade_mac_set_summon_keys(uint64_t host, uint64_t key_code, uint64_t mods) {
    bool copilot = sb_win_is_copilot_summon(key_code, mods);
    uint32_t dt_mod = sb_win_double_tap_target(key_code, mods);
    return switchblade_win_keys_set_summon(host, copilot ? 1u : 0u, dt_mod);
}

// Permissions (mac TCC surface). Windows has no such grant gate for our use.
// ---------------------------------------------------------------------------

uint64_t switchblade_mac_spotlight_cmd_space_active(void) {
    return 0u; // No Spotlight on Windows: the shortcut never owns Cmd+Space here.
}

uint64_t switchblade_mac_set_spotlight_cmd_space(uint64_t enabled) {
    return enabled == 0u ? 1u : 0u; // Cannot hand Cmd+Space to a Spotlight that does not exist.
}

extern bool switchblade_win_camera_privacy_allows(void);

uint64_t switchblade_mac_permissions_status(void) {
    // Same 2-bit fields as mac: AX bit 0, camera bits 2-3, calendar bits 4-5; 1 = granted,
    // 2 = denied. Camera comes from the same policy/ConsentStore check the capture path uses, so
    // Settings can never report Granted while a group policy or per-app toggle denies capture.
    uint64_t camera_bits = switchblade_win_camera_privacy_allows() ? 1u : 2u;
    return 1u | (camera_bits << 2) | (1u << 4);
}

uint64_t switchblade_mac_request_permission(uint64_t host, uint64_t kind) {
    (void)host;
    if (kind == 1u) {
        // Camera: the Windows equivalent of the TCC primer is the Privacy & security pane. Report
        // the real policy/toggle state, never a fabricated grant just because the pane opened.
        (void)ShellExecuteW(NULL, L"open", L"ms-settings:privacy-webcam", NULL, NULL, SW_SHOWNORMAL);
        return switchblade_win_camera_privacy_allows() ? 1u : 0u;
    }
    return 1u; // Accessibility/calendar/contacts have no Windows grant gate for this port.
}

// ---------------------------------------------------------------------------
// Remaining empty backends (mirror the Linux fallbacks until native Windows services land).
// ---------------------------------------------------------------------------

uint64_t switchblade_mac_emoji_semantic_init(uint64_t host, const uint8_t *tsv, uint64_t tsv_len) {
    (void)host;
    (void)tsv;
    (void)tsv_len;
    return 0u;
}

uint64_t switchblade_mac_emoji_semantic_query(const uint8_t *query, uint64_t query_len, uint8_t *out,
                                              uint64_t out_cap) {
    (void)query;
    (void)query_len;
    (void)out;
    (void)out_cap;
    return 0u;
}

// ---------------------------------------------------------------------------
// Resolve the catalog identity for the exact window captured before summon.
static bool sb_process_exe(DWORD pid, wchar_t *out, DWORD cap) {
    if (!out || cap == 0u) return false;
    out[0] = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD size = cap;
    BOOL ok = QueryFullProcessImageNameW(h, 0u, out, &size);
    CloseHandle(h);
    if (!ok || !out[0]) out[0] = 0;
    return out[0] != 0;
}

typedef struct {
    DWORD frame_pid;
    DWORD app_pid;
} SbHostedPid;

static BOOL CALLBACK sb_core_window_cb(HWND hwnd, LPARAM lp) {
    SbHostedPid *s = (SbHostedPid *)lp;
    wchar_t cls[128];
    if (GetClassNameW(hwnd, cls, 128u) == 0) return TRUE;
    if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") != 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0u && pid != s->frame_pid) {
        s->app_pid = pid;
        return FALSE;
    }
    return TRUE;
}

// Store apps render inside ApplicationFrameHost; the real process owns a CoreWindow child.
static DWORD sb_hosted_app_pid(HWND frame, DWORD frame_pid) {
    wchar_t exe[1024];
    if (!sb_process_exe(frame_pid, exe, 1024u)) return 0u;
    const wchar_t *base = wcsrchr(exe, L'\\');
    base = base ? base + 1 : exe;
    if (_wcsicmp(base, L"ApplicationFrameHost.exe") != 0) return 0u;
    SbHostedPid s = { frame_pid, 0u };
    EnumChildWindows(frame, sb_core_window_cb, (LPARAM)&s);
    return s.app_pid;
}

static void sb_utf8_from_wide(const wchar_t *w, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    if (!w || !w[0]) return;
    int n = WideCharToMultiByte(CP_UTF8, 0u, w, -1, out, (int)cap, NULL, NULL);
    if (n <= 0) out[0] = 0;
    else out[cap - 1u] = 0;
}

bool switchblade_win_app_identity(HWND hwnd, DWORD pid, char *name, size_t namesz, char *bundle, size_t bundlesz) {
    DWORD current = 0;
    if (!GetWindowThreadProcessId(hwnd, &current) || !pid || current != pid) return false;
    DWORD app_pid = sb_hosted_app_pid(hwnd, pid);
    if (app_pid != 0u) pid = app_pid;
    wchar_t exe[1024];
    if (!sb_process_exe(pid, exe, 1024u)) return 0u;

    wchar_t aumid[256];
    aumid[0] = 0;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc) {
        UINT32 alen = (UINT32)(sizeof(aumid) / sizeof(aumid[0]));
        if (GetApplicationUserModelId(proc, &alen, aumid) != ERROR_SUCCESS) aumid[0] = 0;
        CloseHandle(proc);
    }

    const wchar_t *bid = aumid[0] ? aumid : exe;
    wchar_t stem[256];
    const wchar_t *base = wcsrchr(exe, L'\\');
    base = base ? base + 1 : exe;
    size_t stem_len = wcslen(base);
    if (stem_len >= 4u && _wcsicmp(base + stem_len - 4u, L".exe") == 0) stem_len -= 4u;
    if (stem_len >= 256u) stem_len = 255u;
    wmemcpy(stem, base, stem_len);
    stem[stem_len] = 0;
    if (_wcsicmp(stem, L"ApplicationFrameHost") == 0) return 0u;

    sb_utf8_from_wide(stem, name, namesz);
    sb_utf8_from_wide(bid, bundle, bundlesz);
    return name[0] && bundle[0] && !strpbrk(name, "\t\r\n") && !strpbrk(bundle, "\t\r\n");
}

uint64_t switchblade_mac_ai_toast(uint64_t host, const uint8_t *text, uint64_t len, uint64_t ttl_ms) {
    if (!host || len > 160 || (len && !text)) return 0;
    AcquireSRWLockShared(&g_tray_mu);
    bool active = tray_toast_allowed(g_tray_host, host);
    ReleaseSRWLockShared(&g_tray_mu);
    if (!active) return 0;
    // Skip empty dismiss requests and persistent (ttl_ms == 0) running HUDs;
    // Windows owns the timeout of queued tray balloons.
    if (!tray_toast_should_post(len, ttl_ms)) return 1;
    wchar_t body[161] = {0};
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)len,
                             body, ARRAYSIZE(body)-1)) return 0;
    return switchblade_win_tray_balloon(L"Switchblade", body, NULL, false);
}
