// Windows panel lifecycle for the DesktopHost extension points macOS implements in ObjC.
// Window placement, glass knobs and camera/QuickLook sync are owned by libs/ui/win; these
// entry points keep the app's lifecycle calls meaningful (height changes, key focus, text
// measurement) instead of falling through to the weak "unavailable" stubs.
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <wchar.h>
#include "switchblade_abi.h"
#include <stdint.h>
#include <string.h>

#include "../../ui/ui_host_abi.h"
#include "../../ui/win/focus_win_core.h"
#include "panel_win_core.h"

extern void *ui_win_hwnd_for_host(uint64_t host);
extern uint64_t blood_win_present_diag(uint64_t host, uint8_t *buf, uint64_t cap);
extern uint64_t blood_ui_set_theme(uint64_t host, uint64_t light);
extern void switchblade_win_http_shutdown(uint64_t host);
extern void switchblade_win_capture_target(HWND panel);
extern uint64_t switchblade_win_camera_sync(uint64_t host);
extern void switchblade_win_camera_shutdown(uint64_t host);
extern void switchblade_win_preview_close(void);
extern void switchblade_win_thumbs_release_previews(void);
extern void switchblade_win_icons_set_light_theme(bool light);
extern void switchblade_win_preview_destroy(void);
extern void switchblade_win_preview_set_panel(void *panel);

static uint64_t g_active_host = 0u;
// The window that was foreground when the panel was last shown: the one app the key retry may
// activate over. NULL means the panel was launched visible (its summon target is unknown).
static HWND g_show_foreground = NULL;
static bool g_show_fg_is_shell_launcher = false;
static ULONGLONG g_show_tick_ms = 0u;
static ULONGLONG g_last_unsuppressed_blur_ms = 0u;
static volatile LONG g_suppress_focus_restore = 0;

uint64_t switchblade_win_active_host(void) {
    return g_active_host;
}
static bool g_aumid_set = false;
static HWND g_panel_hwnd = NULL;
static WNDPROC g_prev_wndproc = NULL;

// Suppress the next g_show_foreground restore in switchblade_mac_on_set_visible(0) when an action
// (window switch, browser tab focus, or app launch) is intentionally handing focus elsewhere.
void switchblade_win_suppress_focus_restore(void) {
    (void)InterlockedExchange(&g_suppress_focus_restore, 1);
}

// Clear an unused suppression when a launch attempt fails without hiding the panel.
void switchblade_win_clear_focus_restore_suppression(void) {
    (void)InterlockedExchange(&g_suppress_focus_restore, 0);
}

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_DONOTROUND
#define DWMWCP_DONOTROUND 1
#define DWMWCP_ROUND 2
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWA_COLOR_NONE
#define DWMWA_COLOR_NONE 0xFFFFFFFEu
#endif

typedef HRESULT (WINAPI *PanelGetDpiForMonitorFn)(HMONITOR, int, UINT *, UINT *);
static PanelGetDpiForMonitorFn g_panel_get_dpi = NULL;
static INIT_ONCE g_panel_dpi_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK panel_dpi_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    HMODULE shcore = LoadLibraryExW(L"shcore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (shcore) g_panel_get_dpi = (PanelGetDpiForMonitorFn)(void *)GetProcAddress(shcore, "GetDpiForMonitor");
    return TRUE;
}

static float panel_monitor_scale(HMONITOR mon, float fallback) {
    (void)InitOnceExecuteOnce(&g_panel_dpi_once, panel_dpi_init, NULL, NULL);
    if (mon && g_panel_get_dpi) {
        UINT dx = 96u, dy = 96u;
        if (SUCCEEDED(g_panel_get_dpi(mon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx >= 48u) {
            return (float)dx / 96.0f;
        }
    }
    return fallback > 0.0f ? fallback : 1.0f;
}

static bool window_is_ours(HWND hwnd) {
    DWORD pid = 0u;
    if (!hwnd) return false;
    (void)GetWindowThreadProcessId(hwnd, &pid);
    return pid != 0u && pid == GetCurrentProcessId();
}

static bool is_shell_desktop_window(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64];
    cls[0] = 0;
    if (GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0]))) <= 0) return false;
    return _wcsicmp(cls, L"Progman") == 0 ||
           _wcsicmp(cls, L"WorkerW") == 0 ||
           _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
           _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

static bool is_shell_launcher_window(HWND hwnd) {
    if (!hwnd) return false;
    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0u) return false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    wchar_t path[512];
    DWORD len = (DWORD)(sizeof(path) / sizeof(path[0]));
    BOOL ok = QueryFullProcessImageNameW(proc, 0u, path, &len);
    CloseHandle(proc);
    if (!ok || len == 0u) return false;
    const wchar_t *base = path;
    for (DWORD i = 0u; i < len; i++) {
        if (path[i] == L'\\' || path[i] == L'/') base = path + i + 1u;
    }
    char ascii[64];
    size_t n = 0u;
    while (base[n] != 0) {
        if (n + 1u >= sizeof(ascii) || base[n] > 0x7Fu) return false;
        ascii[n] = (char)base[n];
        n++;
    }
    ascii[n] = '\0';
    return sb_panel_is_shell_launcher_exe(ascii);
}

static bool is_ime_window(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64];
    cls[0] = 0;
    if (GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0]))) <= 0) return false;
    return _wcsicmp(cls, L"IME") == 0 ||
           _wcsicmp(cls, L"MSCTFIME UI") == 0 ||
           _wcsicmp(cls, L"Microsoft.IME.UIManager.CandidateWindow.Host") == 0;
}

// Compute the panel's physical placement on `work` at `target_scale`, matching
// libs/switchblade_host/mac/panel_placement.h: reserve the expanded 460 pt height even for a
// compact one-line panel so expanding keeps the exact same top edge without jumping.
static bool panel_compute_placement(RECT work, int cur_w, int cur_h,
                                    double cur_scale, double target_scale,
                                    int *out_x, int *out_y, int *out_w, int *out_h) {
    int mw = (int)(work.right - work.left);
    int mh = (int)(work.bottom - work.top);
    if (cur_w <= 0 || cur_h <= 0 || mw <= 0 || mh <= 0) return false;
    if (!(cur_scale > 0.0)) cur_scale = 1.0;
    if (!(target_scale > 0.0)) target_scale = cur_scale;
    double ratio = target_scale / cur_scale;
    int tw = (int)llround((double)cur_w * ratio);
    int th = (int)llround((double)cur_h * ratio);
    if (tw <= 0 || th <= 0) return false;
    double free_x = fmax(0.0, (double)mw - (double)tw);
    double free_y = fmax(0.0, (double)mh - round(460.0 * target_scale));
    double top_gap = round(fmin(free_y * 0.40, (double)mh * 0.22));
    int x = (int)work.left + (int)llround(free_x / 2.0);
    int y = (int)work.top + (int)llround(top_gap);
    if (y + th > (int)work.bottom) y = (int)work.bottom - th;
    if (y < (int)work.top) y = (int)work.top;
    if (x + tw > (int)work.right) x = (int)work.right - tw;
    if (x < (int)work.left) x = (int)work.left;
    if (out_x) *out_x = x;
    if (out_y) *out_y = y;
    if (out_w) *out_w = tw;
    if (out_h) *out_h = th;
    return true;
}

static void center_panel_on_active_monitor(uint64_t host, HWND hwnd, HWND ref_fg) {
    if (!hwnd) return;
    HMONITOR mon = NULL;
    POINT cur = { 0, 0 };
    if (ref_fg && IsWindow(ref_fg) && !window_is_ours(ref_fg) && !is_shell_desktop_window(ref_fg)) {
        mon = MonitorFromWindow(ref_fg, MONITOR_DEFAULTTONULL);
    }
    if (!mon && GetCursorPos(&cur)) mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
    if (!mon) mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return;
    RECT wr = { 0 };
    if (!GetWindowRect(hwnd, &wr)) return;
    UINT cur_dpi = GetDpiForWindow(hwnd);
    float cur_scale = cur_dpi >= 48u ? (float)cur_dpi / 96.0f : 1.0f;
    float target_scale = panel_monitor_scale(mon, cur_scale);
    int x = 0, y = 0, tw = 0, th = 0;
    if (!panel_compute_placement(mi.rcWork, (int)(wr.right - wr.left), (int)(wr.bottom - wr.top),
                                 (double)cur_scale, (double)target_scale, &x, &y, &tw, &th)) {
        return;
    }
    // Route through blood_ui_set_panel_origin so cross-DPI moves resize atomically with
    // WM_DPICHANGED's suggested rect suppressed (preventing double-scaling or drift).
    if (host != 0u) {
        float lx = (float)mi.rcMonitor.left + (float)(x - (int)mi.rcMonitor.left) / target_scale;
        float ly = (float)mi.rcMonitor.top + (float)(y - (int)mi.rcMonitor.top) / target_scale;
        if (blood_ui_set_panel_origin(host, lx, ly) != 0u) return;
    }
    bool dpi_diff = fabsf(target_scale - cur_scale) > 0.001f;
    UINT flags = (dpi_diff ? 0u : SWP_NOSIZE) | SWP_NOZORDER | SWP_NOACTIVATE;
    (void)SetWindowPos(hwnd, NULL, x, y, tw, th, flags);
}

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#ifndef DWMSBT_MAINWINDOW
#define DWMSBT_MAINWINDOW 2
#define DWMSBT_TRANSIENTWINDOW 3
#define DWMSBT_TABBEDWINDOW 4
#define DWMSBT_NONE 1
#endif

// The last knobs Blood pushed, mirrored for host_read_glass. preset_id bits 14..16 hold the
// Windows backdrop: 0 Auto, 1 Mica, 2 Acrylic, 3 Tabbed, 4 None.
static SwitchbladeGlassKnobs g_last_knobs;
static uint64_t g_knobs_host = 0u;

static_assert(SB_PANEL_BACKDROP_NONE == DWMSBT_NONE &&
              SB_PANEL_BACKDROP_MAINWINDOW == DWMSBT_MAINWINDOW &&
              SB_PANEL_BACKDROP_TRANSIENTWINDOW == DWMSBT_TRANSIENTWINDOW &&
              SB_PANEL_BACKDROP_TABBEDWINDOW == DWMSBT_TABBEDWINDOW &&
              SB_PANEL_CORNER_DONOTROUND == DWMWCP_DONOTROUND &&
              SB_PANEL_CORNER_ROUND == DWMWCP_ROUND,
              "panel_win_core.h DWM constants must match dwmapi.h");

static uint64_t apply_glass_backdrop(HWND hwnd, const SwitchbladeGlassKnobs *knobs) {
    if (!hwnd || !knobs) return 1u;
    // Auto (0) uses transparent DComp (DWMSBT_NONE) so the 22 pt continuous-corner squircle
    // floats cleanly without DWM's 8 px corner box; explicit Mica/Acrylic/Tabbed opts into DWM.
    int backdrop = DWMSBT_NONE;
    if (!sb_panel_decode_backdrop(knobs->preset_id, &backdrop)) return 1u;
    // Apply DWMWA_SYSTEMBACKDROP_TYPE (Windows 11 22H2+) before extending the frame so
    // E_INVALIDARG on Windows 10 or Windows 11 21H2 keeps margins at 0 and preserves the
    // panel's own backing and rounded corners.
    HRESULT hr = DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
    bool ok = SUCCEEDED(hr);
    SbPanelBackdropFrame frame = sb_panel_backdrop_frame(backdrop, ok);
    COLORREF no_border = (COLORREF)DWMWA_COLOR_NONE;
    // DWMWA_WINDOW_CORNER_PREFERENCE and DWMWA_BORDER_COLOR are Windows 11+; E_INVALIDARG on
    // Windows 10 is harmless and intentionally ignored.
    (void)DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &frame.corner, sizeof(frame.corner));
    (void)DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &no_border, sizeof(no_border));
    MARGINS m = { frame.frame_margin, frame.frame_margin, frame.frame_margin, frame.frame_margin };
    (void)DwmExtendFrameIntoClientArea(hwnd, &m);
    return ok ? 1u : 0u;
}

// libs/ui/win/shell_win.c resets panel DWM backdrop/corner attributes on WM_SETTINGCHANGE
// (ImmersiveColorSet / SPI_SETHIGHCONTRAST). Re-apply g_last_knobs right after so an explicit
// Mica/Acrylic/Tabbed selection survives even when the app's light/dark theme did not change.
// Re-center a visible panel horizontally in its current monitor's work area when a size-only
// SetWindowPos (such as blood_ui_set_ui_scale's SWP_NOMOVE resize) changes its width. Keeps the
// top edge anchored (clamped to rcWork) and avoids a one-frame jump by editing WINDOWPOS in place.
static void panel_recenter_on_width_change(HWND hwnd, WINDOWPOS *pos) {
    if (!hwnd || !pos || !IsWindowVisible(hwnd)) return;
    if ((pos->flags & SWP_NOSIZE) != 0 || (pos->flags & SWP_NOMOVE) == 0) return;
    if (pos->cx <= 0) return;
    RECT wr = { 0 };
    if (!GetWindowRect(hwnd, &wr)) return;
    if (pos->cx == (int)(wr.right - wr.left)) return;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return;
    int mw = (int)(mi.rcWork.right - mi.rcWork.left);
    if (mw <= 0) return;
    int x = (int)mi.rcWork.left + (mw > pos->cx ? (int)llround((double)(mw - pos->cx) / 2.0) : 0);
    if (x + pos->cx > (int)mi.rcWork.right) x = (int)mi.rcWork.right - pos->cx;
    if (x < (int)mi.rcWork.left) x = (int)mi.rcWork.left;
    int y = (int)wr.top;
    if (pos->cy > 0 && y + pos->cy > (int)mi.rcWork.bottom) y = (int)mi.rcWork.bottom - pos->cy;
    if (y < (int)mi.rcWork.top) y = (int)mi.rcWork.top;
    pos->x = x;
    pos->y = y;
    pos->flags &= ~SWP_NOMOVE;
}

#define SB_PANEL_DISMISS_TIMER_ID ((UINT_PTR)0x53420546u)
static void panel_dismiss_cancel(void);
static bool panel_dismiss_start(HWND hwnd, ULONGLONG now_ms);
static void panel_dismiss_tick(HWND hwnd);
static bool panel_dismiss_suppresses_blur(ULONGLONG now_ms);

static LRESULT CALLBACK panel_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER && wp == SB_PANEL_DISMISS_TIMER_ID && hwnd == g_panel_hwnd) {
        panel_dismiss_tick(hwnd);
        return 0;
    }
    if ((msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) &&
        wp == VK_ESCAPE && (ULONG_PTR)GetMessageExtraInfo() == (ULONG_PTR)SB_PANEL_ESC_INJECT_TAG) {
        return 0;
    }
    if (msg == WM_WINDOWPOSCHANGING && lp != 0) {
        panel_recenter_on_width_change(hwnd, (WINDOWPOS *)lp);
    }
    WNDPROC prev = (hwnd == g_panel_hwnd) ? g_prev_wndproc : NULL;
    bool destroying = (msg == WM_NCDESTROY && hwnd == g_panel_hwnd);
    if (destroying) panel_dismiss_cancel();
    if (destroying && prev && (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_WNDPROC) == panel_wndproc) {
        (void)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)prev);
    }
    LRESULT res = prev ? CallWindowProcW(prev, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    if (destroying) {
        g_panel_hwnd = NULL;
        g_prev_wndproc = NULL;
        return res;
    }
    if (msg == WM_SETTINGCHANGE &&
        (wp == SPI_SETHIGHCONTRAST || (lp != 0 && wcscmp((const wchar_t *)lp, L"ImmersiveColorSet") == 0))) {
        if (g_active_host != 0u && g_knobs_host == g_active_host && IsWindow(hwnd)) {
            (void)apply_glass_backdrop(hwnd, &g_last_knobs);
        }
    }
    return res;
}

static void panel_detach_wndproc(void) {
    panel_dismiss_cancel();
    if (!g_panel_hwnd) return;
    if (!IsWindow(g_panel_hwnd)) {
        g_panel_hwnd = NULL;
        g_prev_wndproc = NULL;
        return;
    }
    if (g_prev_wndproc && (WNDPROC)GetWindowLongPtrW(g_panel_hwnd, GWLP_WNDPROC) == panel_wndproc) {
        (void)SetWindowLongPtrW(g_panel_hwnd, GWLP_WNDPROC, (LONG_PTR)g_prev_wndproc);
        g_panel_hwnd = NULL;
        g_prev_wndproc = NULL;
    }
    // If an outer subclass sits above panel_wndproc, keep g_panel_hwnd/g_prev_wndproc intact so
    // later WM_DESTROY/WM_NCDESTROY still chain to shell_win.c until WM_NCDESTROY clears them.
}

static void panel_attach_wndproc(HWND hwnd) {
    if (hwnd == g_panel_hwnd) return;
    panel_detach_wndproc();
    if (g_panel_hwnd || !hwnd || !IsWindow(hwnd)) return;
    WNDPROC prev = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)panel_wndproc);
    if (prev && prev != panel_wndproc) {
        g_panel_hwnd = hwnd;
        g_prev_wndproc = prev;
    }
}

extern void switchblade_confetti_shutdown(uint64_t host);
extern void switchblade_win_tray_shutdown(void);
extern void switchblade_win_tray_note_panel_visible(bool visible, bool from_blur);
extern void switchblade_win_keys_shutdown(void);

// Feed Switchblade's requested capture instead of the generic UI shell's test keystrokes.
typedef struct {
    LPWSTR *argv;
    const wchar_t *query, *filter;
    int downs, ticks, elapsed;
    bool pin, actions;
} Capture;

static Capture capture;

static void capture_reset(void) {
    if (capture.argv) LocalFree(capture.argv);
    capture = (Capture){0};
}

static int capture_count(const wchar_t *s) {
    long n = wcstol(s, NULL, 10);
    return n < 0 ? 0 : n > 100000 ? 100000 : (int)n;
}

static void capture_init(void) {
    capture_reset();
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return;
    Capture c = { .query = L"", .filter = L"", .ticks = 36 };
    for (int i = 1; i < argc; i++) {
        const wchar_t *arg = argv[i];
        if (!wcscmp(arg, L"--headless-daemon")) { LocalFree(argv); return; }
        if (!wcscmp(arg, L"--headless-pin")) c.pin = true;
        else if (!wcscmp(arg, L"--headless-actions")) c.actions = true;
        else if (i + 1 < argc) {
            if (!wcscmp(arg, L"--headless-render")) { c.argv = argv; i++; }
            else if (!wcscmp(arg, L"--headless-query")) c.query = argv[++i];
            else if (!wcscmp(arg, L"--headless-downs")) c.downs = capture_count(argv[++i]);
            else if (!wcscmp(arg, L"--headless-ticks")) c.ticks = capture_count(argv[++i]);
            else if (!wcscmp(arg, L"--headless-actions-query")) {
                c.actions = true;
                c.filter = argv[++i];
            }
        }
    }
    if (c.argv) capture = c;
    else LocalFree(argv);
}

static uint64_t capture_char(uint64_t host, const wchar_t **text) {
    uint32_t ch = *(*text)++;
    if (IS_HIGH_SURROGATE(ch) && IS_LOW_SURROGATE(**text)) {
        ch = 0x10000u + ((ch - 0xD800u) << 10) + (*(*text)++ - 0xDC00u);
    } else if (IS_HIGH_SURROGATE(ch) || IS_LOW_SURROGATE(ch)) {
        ch = 0xFFFDu;
    }
    if (ch == ' ') return blood_ui_post_event(host, SWITCHBLADE_EV_KEY, 0, UI_KEY_SPACE, 49);
    return blood_ui_post_event(host, SWITCHBLADE_EV_TEXT, 0, 0, ch);
}

/// One main-runloop turn after a show, ask the app to confirm the panel took key (the Windows
/// counterpart of macOS's desktop_schedule_focus_check).
static void schedule_focus_check(uint64_t host) {
    if (host == 0u || !ui_win_hwnd_for_host(host)) return;
    (void)blood_ui_post_event(host, SWITCHBLADE_EV_MENU, 0, SWITCHBLADE_MENU_FOCUS_CHECK, 0);
}

uint64_t switchblade_mac_attach_panel(uint64_t host, uint64_t corner_radius_q4, uint64_t start_hidden) {
    (void)corner_radius_q4;
    if (!g_aumid_set) {
        g_aumid_set = true;
        (void)SetCurrentProcessExplicitAppUserModelID(L"Anomaly.Switchblade");
    }
    if (host != 0u) {
        g_active_host = host;
        (void)InterlockedExchange(&g_suppress_focus_restore, 0);
        capture_init();
        // A visible launch is already on screen; a hidden one schedules its check from
        // on_set_visible (the Windows show_after_attach path opens the shell hidden first).
        HWND hwnd = ui_win_hwnd_for_host(host);
        panel_attach_wndproc(hwnd);
        if ((start_hidden & 1u) == 0u && hwnd && IsWindowVisible(hwnd)) {
            switchblade_win_tray_note_panel_visible(true, false);
            schedule_focus_check(host);
        }
        switchblade_win_preview_set_panel(hwnd);
    }
    return 1u;
}

uint64_t switchblade_mac_on_set_visible(uint64_t host, uint64_t visible) {
    if (host != 0u) {
        if (visible != 0u) {
            g_active_host = host;
            (void)InterlockedExchange(&g_suppress_focus_restore, 0);
            HWND hwnd = ui_win_hwnd_for_host(host);
            if (hwnd) {
                panel_attach_wndproc(hwnd);
                // Capture before the Win32 show activates: this is the window the user summoned
                // the panel over, and the only foreign window the key retry may activate over.
                // A show over an already visible panel has no fresh summon target, so never retry.
                panel_dismiss_cancel();
                bool was_hidden = !IsWindowVisible(hwnd);
                if (was_hidden) {
                    g_show_foreground = GetForegroundWindow();
                    g_show_fg_is_shell_launcher = is_shell_launcher_window(g_show_foreground);
                    center_panel_on_active_monitor(host, hwnd, g_show_foreground);
                } else if (GetForegroundWindow() != hwnd) {
                    g_show_foreground = NULL;
                    g_show_fg_is_shell_launcher = false;
                }
                g_show_tick_ms = GetTickCount64();
                g_last_unsuppressed_blur_ms = 0u;
                switchblade_win_tray_note_panel_visible(true, false);
                switchblade_win_capture_target(hwnd);
                if (!(was_hidden && g_show_fg_is_shell_launcher &&
                      panel_dismiss_start(hwnd, g_show_tick_ms))) {
                    schedule_focus_check(host);
                }
            }
        } else if (g_active_host == host) {
            panel_dismiss_cancel();
            LONG suppressed = InterlockedExchange(&g_suppress_focus_restore, 0);
            HWND prev = g_show_foreground;
            bool prev_is_shell_launcher = g_show_fg_is_shell_launcher;
            HWND hwnd = ui_win_hwnd_for_host(host);
            ULONGLONG now = GetTickCount64();
            bool from_blur = g_last_unsuppressed_blur_ms != 0u &&
                             now >= g_last_unsuppressed_blur_ms &&
                             (now - g_last_unsuppressed_blur_ms) <= 1000u;
            g_last_unsuppressed_blur_ms = 0u;
            g_show_foreground = NULL;
            g_show_fg_is_shell_launcher = false;
            g_show_tick_ms = 0u;
            switchblade_win_tray_note_panel_visible(false, from_blur);
            switchblade_win_preview_close();
            switchblade_win_camera_shutdown(host);
            if (hwnd) switchblade_win_thumbs_release_previews();
            HWND cur_fg = GetForegroundWindow();
            SbPanelRestoreState restore = {
                .suppressed = (suppressed != 0),
                .prev_hwnd = (uintptr_t)prev,
                .prev_is_valid = (prev != NULL && IsWindow(prev) != FALSE),
                .prev_is_ours = window_is_ours(prev),
                .prev_is_shell_launcher = prev_is_shell_launcher,
                .cur_fg = (uintptr_t)cur_fg,
                .panel_hwnd = (uintptr_t)hwnd,
                .cur_fg_is_ours = window_is_ours(cur_fg),
            };
            if (sb_panel_should_restore_foreground(restore)) {
                (void)SetForegroundWindow(prev);
            }
        }
    }
    return 1u;
}

// Switchblade's panel width is constant in logical points; the host only resizes the height.
#define SB_PANEL_W_PT 750u

uint64_t switchblade_mac_set_panel_height(uint64_t host, uint64_t h_pt, uint64_t sync_tx) {
    (void)sync_tx;
    if (h_pt < 56u) h_pt = 56u;
    if (h_pt > 460u) h_pt = 460u;
    blood_ui_set_logical_size(host, SB_PANEL_W_PT, (uint32_t)h_pt);
    return 1u;
}

uint64_t switchblade_mac_set_panel_resizable(uint64_t host, uint64_t enabled) {
    (void)host;
    (void)enabled;
    return 0u;
}

uint64_t switchblade_mac_detach_panel(uint64_t host) {
    switchblade_win_camera_shutdown(host);
    switchblade_win_preview_destroy();
    switchblade_confetti_shutdown(host);
    switchblade_win_http_shutdown(host);
    switchblade_win_keys_shutdown();
    switchblade_win_tray_shutdown();
    if (g_active_host == host) {
        panel_detach_wndproc();
        capture_reset();
        switchblade_win_capture_target(NULL);
        g_active_host = 0u;
        g_show_foreground = NULL;
        g_show_fg_is_shell_launcher = false;
        (void)InterlockedExchange(&g_suppress_focus_restore, 0);
    }
    return 1u;
}

uint64_t switchblade_mac_should_suppress_blur(uint64_t host) {
    if (host == 0u || host != g_active_host) return 0u;
    HWND fg = GetForegroundWindow();
    if (fg && (window_is_ours(fg) || is_ime_window(fg))) return 1u;
    ULONGLONG now = GetTickCount64();
    if ((g_show_tick_ms != 0u && now >= g_show_tick_ms && (now - g_show_tick_ms) < 180u) ||
        panel_dismiss_suppresses_blur(now)) {
        return 1u;
    }
    g_last_unsuppressed_blur_ms = now;
    return 0u;
}

static HWND panel_thread_focus(HWND hwnd, DWORD owner_tid, DWORD self_tid) {
    if (!hwnd || owner_tid == 0u) return NULL;
    if (owner_tid == self_tid) return GetFocus();
    GUITHREADINFO gti;
    memset(&gti, 0, sizeof(gti));
    gti.cbSize = (DWORD)sizeof(gti);
    return GetGUIThreadInfo(owner_tid, &gti) ? gti.hwndFocus : NULL;
}

static bool panel_ensure_keyboard_focus(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    DWORD self_tid = GetCurrentThreadId();
    DWORD owner_tid = GetWindowThreadProcessId(hwnd, NULL);
    bool on_owner = (owner_tid != 0u && owner_tid == self_tid);
    HWND fg = GetForegroundWindow();
    HWND focus = panel_thread_focus(hwnd, owner_tid, self_tid);
    HWND active = on_owner ? GetActiveWindow() : NULL;
    UiWinFocusState st = {
        .on_owner_thread = on_owner,
        .non_activating = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) != 0,
        .hidden = false,
        .visible = IsWindowVisible(hwnd) != FALSE,
        .minimized = IsIconic(hwnd) != FALSE,
        .enabled = IsWindowEnabled(hwnd) != FALSE,
        .is_foreground = (fg == hwnd),
        .other_thread_window_active = (on_owner && active != NULL && active != hwnd),
        .has_focus = (focus == hwnd),
    };
    if (ui_win_should_claim_focus(st)) {
        if (active == NULL) (void)SetActiveWindow(hwnd);
        if (IsWindow(hwnd) && GetForegroundWindow() == hwnd && GetFocus() != hwnd) {
            (void)SetFocus(hwnd);
        }
        if (!IsWindow(hwnd)) return false;
        fg = GetForegroundWindow();
        focus = GetFocus();
    }
    return ui_win_has_key_focus((uintptr_t)hwnd, (uintptr_t)fg, (uintptr_t)focus);
}

// Retry key once for a shown panel, like makeKeyAndOrderFront: on macOS. Win32 cannot take key
// without the foreground, so only activate while the foreground is still the window the panel was
// summoned over (or one of our own windows): a user who moved to an unrelated app between the show
// and this check keeps it, and the panel's own blur handling dismisses instead.
static void panel_force_foreground(HWND hwnd, HWND fg, bool fg_is_shell_launcher) {
    (void)SetForegroundWindow(hwnd);
    if (GetForegroundWindow() == hwnd) return;

    // A zero-flag mouse input moves nothing, clicks nothing, and avoids keyboard-hook or Alt-state
    // side effects, while refreshing foreground-activation eligibility when the summon chord's
    // key-up went to the previous window or a Start/Search flyout holds the foreground lock.
    INPUT nudge = { 0 };
    nudge.type = INPUT_MOUSE;
    (void)SendInput(1u, &nudge, (int)sizeof(nudge));
    (void)SetForegroundWindow(hwnd);
    if (GetForegroundWindow() == hwnd) return;

    DWORD fg_tid = (fg && !IsHungAppWindow(fg)) ? GetWindowThreadProcessId(fg, NULL) : 0u;
    DWORD self_tid = GetCurrentThreadId();
    if (fg_tid != 0u && fg_tid != self_tid && AttachThreadInput(self_tid, fg_tid, TRUE)) {
        (void)BringWindowToTop(hwnd);
        (void)SetForegroundWindow(hwnd);
        (void)AttachThreadInput(self_tid, fg_tid, FALSE);
    }
    if (GetForegroundWindow() == hwnd) return;

    // Start/Search flyouts can still refuse SetForegroundWindow from an attached queue; request a
    // window switch without injecting Escape or Alt (which could combine with a held summon key).
    if (fg_is_shell_launcher && !IsHungAppWindow(hwnd)) {
        SwitchToThisWindow(hwnd, TRUE);
        if (GetForegroundWindow() != hwnd) (void)SetForegroundWindow(hwnd);
    }
}

#include "panel_win_dismiss.h"

uint64_t switchblade_mac_reassert_panel_key(uint64_t host) {
    if (host == 0u) return 0u;
    HWND hwnd = ui_win_hwnd_for_host(host);
    if (!hwnd || !IsWindowVisible(hwnd)) return 0u;
    HWND fg = GetForegroundWindow();
    if (fg == hwnd) return panel_ensure_keyboard_focus(hwnd) ? 1u : 0u;
    bool fg_is_ours = window_is_ours(fg);
    bool fg_is_shell_launcher = !fg_is_ours && is_shell_launcher_window(fg);
    bool fg_is_shell_handoff = fg_is_shell_launcher || (!fg_is_ours && is_shell_desktop_window(fg));
    SbPanelReassertState st = {
        .hwnd = (uintptr_t)hwnd,
        .fg_hwnd = (uintptr_t)fg,
        .show_fg_hwnd = (uintptr_t)g_show_foreground,
        .fg_is_ours = fg_is_ours,
        .show_fg_is_shell_launcher = g_show_fg_is_shell_launcher,
        .fg_is_shell_handoff = fg_is_shell_handoff,
    };
    if (!sb_panel_may_reassert_foreground(st)) return 0u;
    panel_force_foreground(hwnd, fg, fg_is_shell_launcher);
    // Claim keyboard focus after detaching: AttachThreadInput detach can leave
    // GetForegroundWindow() == hwnd and hwndActive == hwnd with hwndFocus == NULL.
    return panel_ensure_keyboard_focus(hwnd) ? 1u : 0u;
}

// Client-area drag for the header/footer bands: hand the current left-button press to the
// DefWindowProc caption move loop, which owns snapping, DPI and the modal mouse handling.
uint64_t switchblade_mac_start_drag(uint64_t host) {
    if (host == 0u) return 0u;
    HWND hwnd = ui_win_hwnd_for_host(host);
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return 0u;
    if ((GetKeyState(VK_LBUTTON) & 0x8000) == 0) return 0u;
    POINT pt;
    if (!GetCursorPos(&pt)) return 0u;
    if (GetCapture() == hwnd) ReleaseCapture();
    (void)SendMessageW(hwnd, WM_NCLBUTTONDOWN, (WPARAM)HTCAPTION, MAKELPARAM(pt.x, pt.y));
    return 1u;
}

uint64_t switchblade_mac_start_file_drag(uint64_t host, const uint8_t *path, uint64_t path_len) {
    (void)host;
    (void)path;
    (void)path_len;
    return 0u;
}

// Re-center the panel at its default optical anchor on the active monitor (cursor, then window).
uint64_t switchblade_mac_reset_panel_position(uint64_t host) {
    if (host == 0u) return 0u;
    HWND hwnd = ui_win_hwnd_for_host(host);
    if (!hwnd || !IsWindow(hwnd)) return 0u;
    center_panel_on_active_monitor(host, hwnd, NULL);
    return 1u;
}

uint64_t switchblade_mac_headless_step(uint64_t host) {
    if (!capture.argv || !host || host != g_active_host) return 0;
    if (*capture.query) return capture_char(host, &capture.query);
    if (capture.downs > 0) {
        capture.downs--;
        return blood_ui_post_event(host, SWITCHBLADE_EV_KEY, 0, UI_KEY_DOWN, 125);
    }
    if (capture.pin) {
        capture.pin = false;
        return blood_ui_post_event(host, SWITCHBLADE_EV_KEY, UI_MOD_CMD, 'p', 35);
    }
    if (capture.actions) {
        capture.actions = false;
        return blood_ui_post_event(host, SWITCHBLADE_EV_KEY, UI_MOD_CMD, 'k', 40);
    }
    if (*capture.filter) return capture_char(host, &capture.filter);
    if (capture.elapsed < capture.ticks) {
        int tick = capture.elapsed++ < 2 ? SWITCHBLADE_TICK_ANIMATION : 0;
        return blood_ui_post_event(host, SWITCHBLADE_EV_TICK, 0, tick, 0);
    }
    return blood_ui_post_event(host, SWITCHBLADE_EV_QUIT, 0, 0, 0);
}

uint64_t switchblade_mac_sync_frame(uint64_t host) {
    return switchblade_win_camera_sync(host);
}

uint64_t switchblade_mac_present_diag(uint64_t host, uint8_t *buf, uint64_t cap) {
    return blood_win_present_diag(host, buf, cap);
}

uint64_t switchblade_mac_set_glass_knobs(uint64_t host, const SwitchbladeGlassKnobs *knobs, uint64_t count) {
    if (!knobs || count < 1u) return 0u;
    g_last_knobs = knobs[0];
    g_knobs_host = host;
    uint32_t rgb = g_last_knobs.fill_rgb;
    uint32_t r = (rgb >> 16) & 0xFFu, g = (rgb >> 8) & 0xFFu, b = rgb & 0xFFu;
    uint32_t luma = (r * 2126u + g * 7152u + b * 722u) / 10000u;
    (void)blood_ui_set_theme(host, luma >= 140u ? 1u : 0u);
    switchblade_win_icons_set_light_theme(sb_panel_decode_light_appearance(g_last_knobs.preset_id));
    HWND hwnd = (HWND)ui_win_hwnd_for_host(host);
    return apply_glass_backdrop(hwnd, &g_last_knobs);
}

uint64_t switchblade_mac_read_glass_knobs(uint64_t host, SwitchbladeGlassKnobs *knobs, uint64_t count) {
    if (!knobs || count < 1u || g_knobs_host != host) return 0u;
    knobs[0] = g_last_knobs;
    return 1u;
}

uint64_t switchblade_mac_set_glass_presets(uint64_t host, const uint8_t *tsv, uint64_t tsv_len) {
    (void)host; (void)tsv; (void)tsv_len;
    return 1u;
}

uint64_t switchblade_mac_read_glass_preset_name(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return 0u;
}

uint64_t switchblade_mac_toggle_knobs(uint64_t host, uint64_t mode) {
    (void)host;
    (void)mode;
    return 0u;
}

float switchblade_mac_measure_text_active(const uint8_t *text, uint64_t text_len, float size_pt, uint64_t weight) {
    if (g_active_host == 0u || !text) return 0.0f;
    return blood_ui_measure_text(g_active_host, text, text_len, size_pt, weight, NULL, 0u);
}

uint64_t switchblade_mac_hot_request(uint64_t id, const uint8_t *path, uint64_t path_len) {
    (void)id;
    (void)path;
    (void)path_len;
    return 0u;
}
