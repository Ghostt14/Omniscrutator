// Helper predicates for Linux .desktop process matching (os_linux_procs.c):
// Chromium web-app (PWA) exclusion and launcher-script -> binary path aliases.
#pragma once

#include "os_linux_internal.h"

#ifndef OS_LIN_COMM_MAX
#define OS_LIN_COMM_MAX 15u // Linux TASK_COMM_LEN - 1
#endif

// Inspects the process-wide .desktop target cache in os_linux_procs.c (for tests/diagnostics).
void os_lin_desktop_cache_stats(uint64_t *hits, uint64_t *misses, size_t *entries);

static inline void os_lin_copy_exe_tail(const char *exe, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0u) return;
    if (!exe || !exe[0]) { dst[0] = '\0'; return; }
    size_t len = strlen(exe);
    if (len < dst_sz) memcpy(dst, exe, len + 1u);
    else memcpy(dst, exe + (len - (dst_sz - 1u)), dst_sz);
}

static inline bool os_lin_str_ends_with(const char *s, const char *suffix) {
    size_t sl = strlen(s), xl = strlen(suffix);
    return sl >= xl && memcmp(s + sl - xl, suffix, xl) == 0;
}

static inline int os_lin_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Decode systemd unit-name \xHH escapes (e.g. \x2d for '-' in Flatpak scope IDs).
// Returns decoded length excluding NUL, or 0 on overflow, NUL byte, or malformed escape.
static inline size_t os_lin_unescape_systemd_id(const char *src, size_t len, char *dst, size_t dst_sz) {
    if (!src || !dst || dst_sz == 0u) return 0u;
    size_t o = 0u;
    for (size_t i = 0u; i < len; ) {
        char ch = src[i];
        if (ch == '\\') {
            if (i + 3u >= len || src[i + 1u] != 'x') return 0u;
            int hi = os_lin_hex_digit(src[i + 2u]);
            int lo = os_lin_hex_digit(src[i + 3u]);
            if (hi < 0 || lo < 0) return 0u;
            unsigned char b = (unsigned char)((hi << 4) | lo);
            if (b == 0u) return 0u;
            ch = (char)b;
            i += 4u;
        } else {
            i++;
        }
        if (o + 1u >= dst_sz) return 0u;
        dst[o++] = ch;
    }
    dst[o] = '\0';
    return o;
}

static inline bool os_lin_is_chromium_bin_name(const char *name) {
    if (!name || !name[0]) return false;
    if (strcasecmp(name, "chrome") == 0 || strcasecmp(name, "msedge") == 0) return true;
    static const char *const k_prefixes[] = {
        "chromium", "ungoogled-chromium", "google-chrome", "brave",
        "microsoft-edge", "vivaldi", "opera", "thorium-browser",
        "iridium", "cromite", "helium-browser", "yandex-browser",
        "slimjet", "sidekick-browser",
    };
    for (size_t i = 0; i < sizeof(k_prefixes) / sizeof(k_prefixes[0]); i++) {
        size_t pl = strlen(k_prefixes[i]);
        if (strncasecmp(name, k_prefixes[i], pl) == 0 &&
            (name[pl] == '\0' || name[pl] == '-')) {
            return true;
        }
    }
    return false;
}

static inline bool os_lin_is_chromium_flatpak_id(const char *id) {
    if (!id || !id[0]) return false;
    static const char *const k_ids[] = {
        "org.chromium.Chromium",
        "org.chromium.ChromiumDev",
        "com.google.Chrome",
        "com.google.ChromeDev",
        "com.brave.Browser",
        "com.microsoft.Edge",
        "com.microsoft.EdgeDev",
        "com.vivaldi.Vivaldi",
        "com.opera.Opera",
        "io.github.ungoogled_software.ungoogled_chromium",
        "ru.yandex.Browser",
    };
    for (size_t i = 0; i < sizeof(k_ids) / sizeof(k_ids[0]); i++) {
        if (strcasecmp(id, k_ids[i]) == 0) return true;
    }
    const char *dot = strrchr(id, '.');
    return dot && os_lin_is_chromium_bin_name(dot + 1);
}

static inline bool os_lin_is_crx_app_id(const char *val) {
    for (size_t i = 0; i < 32u; i++) {
        if (val[i] < 'a' || val[i] > 'p') return false;
    }
    return val[32] == '\0';
}

static inline bool os_lin_is_webapp_url(const char *val) {
    return strncasecmp(val, "https://", 8) == 0 ||
           strncasecmp(val, "http://", 7) == 0 ||
           strncasecmp(val, "file://", 7) == 0 ||
           strncasecmp(val, "data:", 5) == 0;
}

// Chromium web apps (--app-id= / --app=) share the main browser process, so matching or
// signaling them by binary/sandbox ID would mark closed PWAs as running and close every
// unrelated browser window on Quit, Force Quit, or Restart.
static inline bool os_lin_is_chromium_webapp_argv(const char *target, bool is_flatpak_id,
                                                  char *const *argv, size_t argc, size_t start) {
    bool is_chromium = is_flatpak_id ? os_lin_is_chromium_flatpak_id(target)
                                     : os_lin_is_chromium_bin_name(target);
    for (size_t j = start; j < argc; j++) {
        const char *a = argv[j];
        if (!a) continue;
        if (strcmp(a, "--") == 0) break;
        if (strncmp(a, "--app-id=", 9) == 0) {
            const char *val = a + 9;
            if (val[0] && (is_chromium || os_lin_is_crx_app_id(val))) return true;
        } else if (strncmp(a, "--app=", 6) == 0) {
            const char *val = a + 6;
            if (val[0] && (is_chromium || os_lin_is_webapp_url(val))) return true;
        }
    }
    return false;
}

static inline bool os_lin_is_libreoffice_launcher(const char *bin) {
    static const char *const k_lo[] = {
        "libreoffice", "soffice", "lowriter", "localc",
        "loimpress", "lodraw", "lomath", "lobase",
    };
    for (size_t i = 0; i < sizeof(k_lo) / sizeof(k_lo[0]); i++) {
        if (strcmp(bin, k_lo[i]) == 0) return true;
    }
    if (strncmp(bin, "libreoffice", 11) == 0 && isdigit((unsigned char)bin[11])) {
        for (const char *p = bin + 11; *p; p++) {
            if (!isdigit((unsigned char)*p) && *p != '.') return false;
        }
        return true;
    }
    return false;
}

static inline bool os_lin_exe_is_libreoffice_soffice(const char *exe_path) {
    static const char k_suf[] = "/program/soffice.bin";
    size_t sl = strlen(exe_path), xl = sizeof(k_suf) - 1u;
    if (sl <= xl || memcmp(exe_path + sl - xl, k_suf, xl) != 0) return false;
    size_t dir_end = sl - xl;
    size_t dir_start = dir_end;
    while (dir_start > 0u && exe_path[dir_start - 1u] != '/') dir_start--;
    if (dir_start == 0u) return false;
    size_t clen = dir_end - dir_start;
    const char *comp = exe_path + dir_start;
    if (clen < 11u || memcmp(comp, "libreoffice", 11u) != 0) return false;
    if (clen == 11u) return true;
    unsigned char next = (unsigned char)comp[11];
    return isdigit(next) || next == '.' || next == '-';
}

typedef enum {
    OS_LIN_ALIAS_NONE = 0,
    OS_LIN_ALIAS_CHROME_STABLE,
    OS_LIN_ALIAS_CHROME_BETA,
    OS_LIN_ALIAS_CHROME_UNSTABLE,
    OS_LIN_ALIAS_CHROME_CANARY,
    OS_LIN_ALIAS_LIBREOFFICE,
    OS_LIN_ALIAS_COUNT,
} OsLinLauncherAlias;

// Classifies a launcher-script basename once per target so callers do not repeat
// the ~14 string comparisons for every (app, proc) pair.
static inline OsLinLauncherAlias os_lin_classify_launcher_alias(const char *bin) {
    if (!bin || !bin[0]) return OS_LIN_ALIAS_NONE;
    if (bin[0] == 'g') {
        if (strcmp(bin, "google-chrome") == 0 || strcmp(bin, "google-chrome-stable") == 0) {
            return OS_LIN_ALIAS_CHROME_STABLE;
        }
        if (strcmp(bin, "google-chrome-beta") == 0) return OS_LIN_ALIAS_CHROME_BETA;
        if (strcmp(bin, "google-chrome-unstable") == 0) return OS_LIN_ALIAS_CHROME_UNSTABLE;
        if (strcmp(bin, "google-chrome-canary") == 0) return OS_LIN_ALIAS_CHROME_CANARY;
        return OS_LIN_ALIAS_NONE;
    }
    if ((bin[0] == 'l' || bin[0] == 's') && os_lin_is_libreoffice_launcher(bin)) {
        return OS_LIN_ALIAS_LIBREOFFICE;
    }
    return OS_LIN_ALIAS_NONE;
}

// Matches desktop launcher scripts whose long-lived binary has a different basename.
// Uses /proc/<pid>/exe path suffixes (never bare "chrome") so Google Chrome does not
// match other Chromium-based browsers or other Chrome release channels.
static inline bool os_lin_proc_matches_alias_kind(const OsLinProcName *proc, OsLinLauncherAlias alias) {
    if (alias == OS_LIN_ALIAS_NONE || !proc || proc->flatpak_id[0] || proc->snap_pkg[0]) return false;
    switch (alias) {
        case OS_LIN_ALIAS_CHROME_STABLE:
            return proc->exe_path[0] && os_lin_str_ends_with(proc->exe_path, "/google/chrome/chrome");
        case OS_LIN_ALIAS_CHROME_BETA:
            return proc->exe_path[0] && os_lin_str_ends_with(proc->exe_path, "/google/chrome-beta/chrome");
        case OS_LIN_ALIAS_CHROME_UNSTABLE:
            return proc->exe_path[0] && os_lin_str_ends_with(proc->exe_path, "/google/chrome-unstable/chrome");
        case OS_LIN_ALIAS_CHROME_CANARY:
            return proc->exe_path[0] && os_lin_str_ends_with(proc->exe_path, "/google/chrome-canary/chrome");
        case OS_LIN_ALIAS_LIBREOFFICE:
            if (proc->exe_path[0]) return os_lin_exe_is_libreoffice_soffice(proc->exe_path);
            return strcmp(proc->comm, "soffice.bin") == 0;
        case OS_LIN_ALIAS_NONE:
        case OS_LIN_ALIAS_COUNT:
            break;
    }
    return false;
}

static inline bool os_lin_proc_matches_launcher_alias(const OsLinProcName *proc, const char *bin) {
    if (!proc || !bin || !bin[0] || proc->flatpak_id[0] || proc->snap_pkg[0]) return false;
    return os_lin_proc_matches_alias_kind(proc, os_lin_classify_launcher_alias(bin));
}

static inline void os_lin_str_tolower(const char *src, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0u) return;
    size_t i = 0u;
    while (i + 1u < dst_sz && src[i]) {
        dst[i] = (char)tolower((unsigned char)src[i]);
        i++;
    }
    dst[i] = '\0';
}

static inline bool os_lin_str_eq_lower(const char *s, const char *lower) {
    for (size_t i = 0u; ; i++) {
        unsigned char a = (unsigned char)tolower((unsigned char)s[i]);
        unsigned char b = (unsigned char)lower[i];
        if (a != b) return false;
        if (a == '\0') return true;
    }
}

// Linux truncates /proc/<pid>/comm at 15 bytes (TASK_COMM_LEN - 1). Trust comm directly only
// when strictly shorter; otherwise require the full basename confirmed from /proc/<pid>/cmdline.
static inline const char *os_lin_proc_comm_cand(const OsLinProcName *p) {
    if (!p->comm[0]) return NULL;
    const char *cand = strlen(p->comm) < OS_LIN_COMM_MAX ? p->comm : p->cmd_base;
    return cand[0] ? cand : NULL;
}

#ifndef OS_LIN_RESTART_WAIT_MS
#define OS_LIN_RESTART_WAIT_MS 60000u
#endif
#ifndef OS_LIN_RESTART_FAST_MS
#define OS_LIN_RESTART_FAST_MS 4000u
#endif

// Report a restart that stopped waiting for the app to quit (no shell, no sound hint).
static inline void os_lin_restart_notify_timeout(const char *spec) {
    if (!spec || !spec[0]) return;
    const char *sl = strrchr(spec, '/');
    const char *base = sl ? (sl + 1) : spec;
    size_t len = strlen(base);
    if (len > 8u && strcmp(base + len - 8u, ".desktop") == 0) len -= 8u;
    char name[128];
    size_t n = gui2_linux_utf8_floor((const uint8_t *)base, len, sizeof(name) - 1u);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)base[i];
        name[i] = (c < 0x20u || c == 0x7Fu) ? ' ' : (char)c;
    }
    name[n] = '\0';
    if (!name[0]) snprintf(name, sizeof(name), "App");
    char body[192];
    snprintf(body, sizeof(body), "%s is still running", name);
    fprintf(stderr, "switchblade: restart timed out: %s\n", body);
    if (!gui2_linux_has_cmd("notify-send")) return;
    char *argv[] = {
        (char *)"notify-send",
        (char *)"--app-name=Switchblade",
        (char *)"--",
        (char *)"Restart timed out",
        body,
        NULL,
    };
    (void)gui2_linux_spawn_detached(argv);
}
