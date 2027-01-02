// System light/dark preference for Linux (included only by os_linux.c).
// Asks the XDG desktop portal, then GSettings, on a detached thread so the frame thread never waits.
// The last answer is cached; Dark stands until one arrives and when the desktop has no preference.
#pragma once

#include "os_linux_motion.h"

#define OS_LIN_THEME_TIMEOUT_MS 700

static _Atomic bool g_theme_dark = true;
static _Atomic bool g_theme_told = true; // what the app last heard
static _Atomic bool g_theme_busy = false;
static _Atomic uint64_t g_theme_host = 0; // set by the first summon; a launch probe still running then reports to it

// The portal answers 1 for dark and 2 for light; 0 is no preference.
static bool os_lin_theme_portal(bool *dark) {
    if (!os_lin_motion_has_session_bus()) return false;
    Gui2LinuxChildOpts opts = { .timeout_ms = OS_LIN_THEME_TIMEOUT_MS, .force_c_locale = true };
    char out[128] = { 0 };
    int code = 127;
    size_t n = os_lin_portal_appearance_read("color-scheme", &opts, out, sizeof(out), &code);
    uint32_t v = 0;
    if (code != 0 || n == 0 || !os_lin_motion_parse_portal_u32(out, &v) || (v != 1u && v != 2u)) return false;
    *dark = v == 1u;
    return true;
}

static bool os_lin_theme_gsettings(bool *dark) {
    if (!os_lin_has_cmd("gsettings")) return false;
    char *argv[] = { (char *)"gsettings", (char *)"get", (char *)"org.gnome.desktop.interface", (char *)"color-scheme", NULL };
    Gui2LinuxChildOpts opts = { .timeout_ms = OS_LIN_THEME_TIMEOUT_MS, .force_c_locale = true };
    char out[128] = { 0 };
    int code = 127;
    (void)gui2_linux_run_child(argv, &opts, out, sizeof(out), &code);
    if (code != 0) return false;
    if (strstr(out, "prefer-light")) { *dark = false; return true; }
    if (strstr(out, "prefer-dark")) { *dark = true; return true; }
    return false;
}

static void os_lin_theme_tell(void) {
    uint64_t host = atomic_load(&g_theme_host);
    bool dark = atomic_load(&g_theme_dark);
    if (host && atomic_exchange(&g_theme_told, dark) != dark) {
        gui2_linux_shell_post_menu(host, SWITCHBLADE_MENU_APPEARANCE_CHANGED, dark ? 1 : 0);
    }
}

static void *os_lin_theme_thread(void *arg) {
    (void)arg;
    bool dark = true;
    if (!os_lin_theme_portal(&dark)) (void)os_lin_theme_gsettings(&dark);
    atomic_store(&g_theme_dark, dark);
    os_lin_theme_tell();
    atomic_store(&g_theme_busy, false);
    return NULL;
}

static void os_lin_theme_probe(void) {
    if (atomic_exchange(&g_theme_busy, true)) return;
    pthread_t th;
    if (pthread_create(&th, NULL, os_lin_theme_thread, NULL) != 0) {
        atomic_store(&g_theme_busy, false);
        return;
    }
    pthread_detach(th);
}

// Each summon hands over the latest answer at once, then asks again for the next change.
void gui2_linux_theme_refresh(uint64_t host) {
    atomic_store(&g_theme_host, host);
    os_lin_theme_tell();
    os_lin_theme_probe();
}

// Called once at launch, before the host exists: the first summon delivers what this probe finds.
static bool os_lin_theme_at_launch(void) {
    os_lin_theme_probe();
    bool dark = atomic_load(&g_theme_dark);
    atomic_store(&g_theme_told, dark);
    return dark;
}
