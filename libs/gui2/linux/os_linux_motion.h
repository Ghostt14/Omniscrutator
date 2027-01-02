// Linux reduced-motion preference lookup (included by os_linux.c).
// Checks GTK_ENABLE_ANIMATIONS, then (cached with a short bounded timeout, no new .so deps):
//   1. XDG Desktop Portal org.freedesktop.appearance reduced-motion (via busctl or gdbus)
//   2. GNOME gsettings org.gnome.desktop.interface enable-animations
//   3. GTK 4 / GTK 3 settings.ini gtk-enable-animations
#pragma once

#include "os_linux_internal.h"

#define OS_LIN_MOTION_TTL_NS      5000000000uLL
#define OS_LIN_MOTION_BACKOFF_NS  30000000000uLL
#define OS_LIN_MOTION_TIMEOUT_MS  100

static inline bool os_lin_motion_has_session_bus(void) {
    const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (addr && addr[0]) return true;
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) return false;
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/bus", rt);
    struct stat st;
    return n > 0 && (size_t)n < sizeof(path) && stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

// Parse `busctl` ("v v u 1" / "v u 0") or `gdbus` ("(<<uint32 1>>,)" / "(<uint32 0>,)") output.
static inline bool os_lin_motion_parse_portal_u32(const char *s, uint32_t *out) {
    if (!s || !out) return false;
    const char *g = strstr(s, "uint32");
    if (g) {
        const char *p = g + 6;
        while (*p == ' ' || *p == '\t') p++;
        if (*p < '0' || *p > '9') return false;
        *out = (uint32_t)gui2_parse_u64(p, NULL);
        return true;
    }
    const char *p = s;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (p[0] == 'u' && (p[1] == ' ' || p[1] == '\t')) {
            p++;
            while (*p == ' ' || *p == '\t') p++;
            if (*p < '0' || *p > '9') return false;
            *out = (uint32_t)gui2_parse_u64(p, NULL);
            return true;
        }
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    }
    return false;
}

// Parse a boolean string ("0"/"false" -> false, "1"/"true" -> true).
static inline bool os_lin_motion_parse_bool(const char *s, bool *out) {
    if (!s || !out) return false;
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    if ((n == 1u && s[0] == '0') || (n == 5u && strncasecmp(s, "false", 5u) == 0)) {
        *out = false;
        return true;
    }
    if ((n == 1u && s[0] == '1') || (n == 4u && strncasecmp(s, "true", 4u) == 0)) {
        *out = true;
        return true;
    }
    return false;
}

static inline bool os_lin_motion_read_gtk_ini(const char *rel, bool *out_reduced) {
    char path[512];
    const char *cfg = getenv("XDG_CONFIG_HOME");
    int w = -1;
    if (cfg && cfg[0]) {
        w = snprintf(path, sizeof(path), "%s/%s", cfg, rel);
    } else {
        const char *home = getenv("HOME");
        if (!home || !home[0]) return false;
        w = snprintf(path, sizeof(path), "%s/.config/%s", home, rel);
    }
    if (w <= 0 || (size_t)w >= sizeof(path)) return false;
    FILE *fp = fopen(path, "r");
    if (!fp) return false;
    char line[256];
    bool in_settings = false, found = false;
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[') {
            in_settings = (strncmp(p, "[Settings]", 10u) == 0);
            continue;
        }
        if (!in_settings || *p == '#' || *p == ';') continue;
        if (strncmp(p, "gtk-enable-animations", 21u) != 0) continue;
        p += 21;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '=') continue;
        bool enabled = true;
        if (os_lin_motion_parse_bool(p + 1, &enabled)) {
            *out_reduced = !enabled;
            found = true;
            break;
        }
    }
    fclose(fp);
    return found;
}

// Read `key` from the desktop portal's org.freedesktop.appearance settings (via busctl or gdbus).
static inline size_t os_lin_portal_appearance_read(const char *key, const Gui2LinuxChildOpts *opts, char *buf, size_t cap, int *code) {
    if (gui2_linux_has_cmd("busctl")) {
        char *argv[] = {
            (char *)"busctl", (char *)"--user", (char *)"call",
            (char *)"org.freedesktop.portal.Desktop",
            (char *)"/org/freedesktop/portal/desktop",
            (char *)"org.freedesktop.portal.Settings",
            (char *)"Read", (char *)"ss",
            (char *)"org.freedesktop.appearance", (char *)key,
            NULL
        };
        return gui2_linux_run_child(argv, opts, buf, cap, code);
    }
    if (gui2_linux_has_cmd("gdbus")) {
        char *argv[] = {
            (char *)"gdbus", (char *)"call", (char *)"--session",
            (char *)"--dest", (char *)"org.freedesktop.portal.Desktop",
            (char *)"--object-path", (char *)"/org/freedesktop/portal/desktop",
            (char *)"--method", (char *)"org.freedesktop.portal.Settings.Read",
            (char *)"org.freedesktop.appearance", (char *)key,
            NULL
        };
        return gui2_linux_run_child(argv, opts, buf, cap, code);
    }
    return 0;
}

static inline bool os_lin_motion_probe(bool *out_timed_out) {
    if (out_timed_out) *out_timed_out = false;
    Gui2LinuxChildOpts opts = {
        .timeout_ms = OS_LIN_MOTION_TIMEOUT_MS,
        .merge_stderr = false,
        .drain_to_eof = false,
        .force_c_locale = true,
    };
    char buf[128];
    int code = 127;

    if (os_lin_motion_has_session_bus()) {
        size_t n = os_lin_portal_appearance_read("reduced-motion", &opts, buf, sizeof(buf), &code);
        if (code == 124) {
            if (out_timed_out) *out_timed_out = true;
            return false;
        }
        uint32_t val = 0;
        if (code == 0 && n > 0 && os_lin_motion_parse_portal_u32(buf, &val)) {
            return val == 1u;
        }
    }

    if (gui2_linux_has_cmd("gsettings")) {
        char *argv[] = {
            (char *)"gsettings", (char *)"get",
            (char *)"org.gnome.desktop.interface", (char *)"enable-animations",
            NULL
        };
        code = 127;
        size_t n = gui2_linux_run_child(argv, &opts, buf, sizeof(buf), &code);
        if (code == 124) {
            if (out_timed_out) *out_timed_out = true;
            return false;
        }
        bool enabled = true;
        if (code == 0 && n > 0 && os_lin_motion_parse_bool(buf, &enabled)) {
            return !enabled;
        }
    }

    bool reduced = false;
    if (os_lin_motion_read_gtk_ini("gtk-4.0/settings.ini", &reduced)) return reduced;
    if (os_lin_motion_read_gtk_ini("gtk-3.0/settings.ini", &reduced)) return reduced;
    return false;
}

static inline uint64_t os_lin_should_reduce_motion(void) {
    const char *env = getenv("GTK_ENABLE_ANIMATIONS");
    if (env && env[0]) {
        bool enabled = true;
        if (os_lin_motion_parse_bool(env, &enabled)) return enabled ? 0uLL : 1uLL;
    }
    static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t        s_until_ns = 0;
    static uint64_t        s_cached = 0;

    uint64_t now = os_lin_mono_ns();
    pthread_mutex_lock(&s_mu);
    if (s_until_ns > now) {
        uint64_t v = s_cached;
        pthread_mutex_unlock(&s_mu);
        return v;
    }
    bool timed_out = false;
    bool reduced = os_lin_motion_probe(&timed_out);
    s_cached = reduced ? 1uLL : 0uLL;
    s_until_ns = os_lin_mono_ns() + (timed_out ? OS_LIN_MOTION_BACKOFF_NS : OS_LIN_MOTION_TTL_NS);
    uint64_t v = s_cached;
    pthread_mutex_unlock(&s_mu);
    return v;
}
