// Small Windows DesktopHost entry points: OS appearance, reduce-motion, weather locale,
// ms-settings launchers, and POSIX setenv/unsetenv wrappers for tests.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#include "switchblade_abi.h"

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

static wchar_t *win_wide_n(const char *s, size_t n) {
    if (!s || n > 0x7fffffffu) return NULL;
    if (n == 0u) return (wchar_t *)calloc(1u, sizeof(wchar_t));
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, w, need) != need) {
        free(w);
        return NULL;
    }
    w[need] = 0;
    return w;
}

static uint64_t win_shell_open_uri(const wchar_t *uri) {
    if (!uri || !uri[0]) return 0u;
    HINSTANCE rc = ShellExecuteW(NULL, L"open", uri, NULL, NULL, SW_SHOWNORMAL);
    return ((INT_PTR)rc > 32) ? 1u : 0u;
}

uint64_t switchblade_mac_should_reduce_motion(void) {
    BOOL animations = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0)) return 0u;
    return animations ? 0u : 1u;
}

uint64_t switchblade_mac_system_is_dark(void) {
    DWORD val = 1u;
    DWORD sz = sizeof(val);
    LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD, NULL, &val, &sz);
    // Match shell_win.c / Windows default: AppsUseLightTheme defaults to 1 (light) when absent.
    if (st != ERROR_SUCCESS) return 0u;
    return val == 0u ? 1u : 0u;
}

// Invoked by libs/ui/win/shell_win.c on WM_SETTINGCHANGE (ImmersiveColorSet).
void blood_win_on_appearance_change(uint64_t host) {
    if (host == 0u) return;
    int64_t dark = (int64_t)switchblade_mac_system_is_dark();
    (void)blood_ui_post_event(host, SWITCHBLADE_EV_MENU, 0u, SWITCHBLADE_MENU_APPEARANCE_CHANGED, dark);
}

static bool win_region_is_fahrenheit(const char *r) {
    static const char *const f_regions[] = { "US", "BS", "BZ", "KY", "PW", "FM", "MH", "LR", "PR", "GU", "VI", "AS", "MP" };
    for (size_t i = 0u; i < sizeof(f_regions) / sizeof(f_regions[0]); i++) {
        if (strcmp(r, f_regions[i]) == 0) return true;
    }
    return false;
}

static char win_weather_unit_pref(wchar_t imeasure, const char *region) {
    if (imeasure == L'1') return 'F';
    if (imeasure == L'0') return 'C';
    if (region && region[0] && win_region_is_fahrenheit(region)) return 'F';
    return '-';
}

#ifdef HOST_WIN_TEST_HOOKS
char sb_test_win_weather_unit_pref(wchar_t imeasure, const char *region);
char sb_test_win_weather_unit_pref(wchar_t imeasure, const char *region) {
    return win_weather_unit_pref(imeasure, region);
}
#endif

uint64_t switchblade_mac_weather_locale(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    char pref = '-';
    char region[8] = {0};
    char loc_ascii[LOCALE_NAME_MAX_LENGTH] = {0};
    const char *clk = "-";
    wchar_t loc[LOCALE_NAME_MAX_LENGTH];
    if (GetUserDefaultLocaleName(loc, LOCALE_NAME_MAX_LENGTH) > 0) {
        size_t li = 0u;
        for (; loc[li] && li + 1u < sizeof(loc_ascii); li++) {
            if (loc[li] < 0x20 || loc[li] > 0x7e) { li = 0u; break; }
            loc_ascii[li] = (char)loc[li];
        }
        loc_ascii[li] = '\0';
        const wchar_t *dash = wcsrchr(loc, L'-');
        if (dash && dash[1] && dash[2] && !dash[3] && iswalpha(dash[1]) && iswalpha(dash[2])) {
            region[0] = (char)towupper(dash[1]);
            region[1] = (char)towupper(dash[2]);
            region[2] = '\0';
        }
        wchar_t meas[8] = {0};
        wchar_t imeas = L'\0';
        if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IMEASURE, meas, (int)(sizeof(meas) / sizeof(meas[0]))) > 0) {
            imeas = meas[0];
        }
        pref = win_weather_unit_pref(imeas, region);
        wchar_t itime[8];
        if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_ITIME, itime, (int)(sizeof(itime) / sizeof(itime[0]))) > 0) {
            if (itime[0] == L'1') clk = "24";
            else if (itime[0] == L'0') clk = "12";
        }
    }
    int n = snprintf((char *)buf, (size_t)cap, "%c\t%s\t%s\t%s", pref, region, loc_ascii, clk);
    if (n <= 0) return 0u;
    return (uint64_t)n < cap ? (uint64_t)n : cap - 1u;
}

uint64_t switchblade_mac_ax_is_trusted(void) { return 1u; }
uint64_t switchblade_mac_open_accessibility_settings(void) { return win_shell_open_uri(L"ms-settings:easeofaccess"); }
uint64_t switchblade_mac_open_camera_settings(void) { return win_shell_open_uri(L"ms-settings:privacy-webcam"); }
uint64_t switchblade_mac_open_calendar_settings(void) { return win_shell_open_uri(L"ms-settings:privacy-calendar"); }
uint64_t switchblade_mac_open_keyboard_shortcuts(void) { return win_shell_open_uri(L"ms-settings:keyboard"); }

// POSIX environment helpers referenced by src/package.blood for tests.
int setenv(const char *name, const char *value, int overwrite) {
    if (!name || name[0] == '\0' || strchr(name, '=') != NULL) return -1;
    if (!overwrite && GetEnvironmentVariableA(name, NULL, 0) > 0) return 0;
    wchar_t *wn = win_wide_n(name, strlen(name));
    const char *v = value ? value : "";
    wchar_t *wv = win_wide_n(v, strlen(v));
    if (!wn || !wv) { free(wn); free(wv); return -1; }
    BOOL ok = SetEnvironmentVariableW(wn, wv);
    free(wn);
    free(wv);
    return ok ? 0 : -1;
}

int unsetenv(const char *name) {
    if (!name || name[0] == '\0' || strchr(name, '=') != NULL) return -1;
    wchar_t *wn = win_wide_n(name, strlen(name));
    if (!wn) return -1;
    BOOL ok = SetEnvironmentVariableW(wn, NULL);
    free(wn);
    return ok ? 0 : -1;
}
