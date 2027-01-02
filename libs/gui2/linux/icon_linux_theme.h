// User icon-theme discovery and index.theme Inherits= parsing for Linux
// (included by libs/gui2/linux/icon_linux.c).
#pragma once

#include "gui2_linux.h"
#include "icon_linux_internal.h"
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SB_ICON_GSETTINGS_TIMEOUT_MS 250
#define SB_ICON_INHERITS_MAX_BYTES   4096u

static inline bool sb_icon_theme_name_safe(const char *s, size_t len) {
    if (!s || len == 0u || len >= 128u) return false;
    if ((len == 1u && s[0] == '.') || (len == 2u && s[0] == '.' && s[1] == '.')) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c == 0x7Fu || c == '/' || c == '\\') return false;
    }
    return true;
}

static inline bool sb_icon_copy_theme_name(const char *s, size_t len, char *out, size_t out_sz) {
    if (!out || out_sz == 0u || len >= out_sz || !sb_icon_theme_name_safe(s, len)) return false;
    memcpy(out, s, len);
    out[len] = '\0';
    return true;
}

// Parse a GVariant string returned by `gsettings get` (for example `'breeze'\n`).
static inline bool sb_icon_parse_gsettings_str(const char *raw, char *out, size_t out_sz) {
    if (!raw || !out || out_sz == 0u) return false;
    const char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    size_t len = strlen(p);
    while (len > 0u && (p[len - 1u] == ' ' || p[len - 1u] == '\t' ||
                        p[len - 1u] == '\r' || p[len - 1u] == '\n')) {
        len--;
    }
    if (len < 2u) return false;
    char q = p[0];
    if ((q != '\'' && q != '"') || p[len - 1u] != q) return false;
    p++;
    len -= 2u;
    for (size_t i = 0; i < len; i++) {
        if (p[i] == q) return false;
    }
    return sb_icon_copy_theme_name(p, len, out, out_sz);
}

static inline void sb_icon_read_gtk_theme_file(const char *path, char *out, size_t out_sz) {
    if (out[0]) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    bool in_settings = false;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[') {
            in_settings = (strncmp(p, "[Settings]", 10u) == 0);
            continue;
        }
        if (!in_settings || *p == '#' || *p == ';') continue;
        if (strncmp(p, "gtk-icon-theme-name", 19u) != 0) continue;
        p += 19;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '=') continue;
        p++;
        while (*p == ' ' || *p == '\t') p++;
        size_t l = strlen(p);
        while (l > 0u && (p[l - 1u] == '\n' || p[l - 1u] == '\r' ||
                          p[l - 1u] == ' ' || p[l - 1u] == '\t')) {
            l--;
        }
        if (sb_icon_copy_theme_name(p, l, out, out_sz)) break;
    }
    fclose(f);
}

static inline void sb_icon_read_kde_theme_file(const char *path, char *out, size_t out_sz) {
    if (out[0]) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    bool in_icons = false;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '[') {
            in_icons = (strncmp(line, "[Icons]", 7u) == 0);
            continue;
        }
        if (in_icons && strncmp(line, "Theme=", 6u) == 0) {
            char *v = line + 6;
            while (*v == ' ' || *v == '\t') v++;
            size_t l = strlen(v);
            while (l > 0u && (v[l - 1u] == '\n' || v[l - 1u] == '\r' ||
                              v[l - 1u] == ' ' || v[l - 1u] == '\t')) {
                l--;
            }
            if (sb_icon_copy_theme_name(v, l, out, out_sz)) break;
        }
    }
    fclose(f);
}

static inline void sb_icon_read_gsettings_theme(char *out, size_t out_sz) {
    if (out[0] || !gui2_linux_has_cmd("gsettings")) return;
    char *argv[] = {
        (char *)"gsettings", (char *)"get",
        (char *)"org.gnome.desktop.interface", (char *)"icon-theme",
        NULL
    };
    Gui2LinuxChildOpts opts = {
        .timeout_ms = SB_ICON_GSETTINGS_TIMEOUT_MS,
        .merge_stderr = false,
        .drain_to_eof = false,
        .force_c_locale = true,
    };
    char buf[256] = { 0 };
    int code = 127;
    size_t n = gui2_linux_run_child(argv, &opts, buf, sizeof(buf), &code);
    if (code != 0 || n == 0u) return;
    buf[n < sizeof(buf) ? n : sizeof(buf) - 1u] = '\0';
    (void)sb_icon_parse_gsettings_str(buf, out, out_sz);
}

// Read explicit GTK/KDE config files first so a schema-default `gsettings` answer
// (typically 'Adwaita') does not shadow settings.ini or kdeglobals on other desktops.
static inline void sb_icon_read_user_theme(char *out, size_t out_sz) {
    if (!out || out_sz == 0u) return;
    out[0] = '\0';
    const char *cfg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    char cfg_dir[512] = { 0 };
    int cw = -1;
    if (cfg && cfg[0]) {
        cw = snprintf(cfg_dir, sizeof(cfg_dir), "%s", cfg);
    } else if (home && home[0]) {
        cw = snprintf(cfg_dir, sizeof(cfg_dir), "%s/.config", home);
    }
    if (cw > 0 && (size_t)cw < sizeof(cfg_dir)) {
        char p[640];
        if ((size_t)snprintf(p, sizeof(p), "%s/gtk-4.0/settings.ini", cfg_dir) < sizeof(p)) {
            sb_icon_read_gtk_theme_file(p, out, out_sz);
        }
        if ((size_t)snprintf(p, sizeof(p), "%s/gtk-3.0/settings.ini", cfg_dir) < sizeof(p)) {
            sb_icon_read_gtk_theme_file(p, out, out_sz);
        }
        if (!out[0] && (size_t)snprintf(p, sizeof(p), "%s/kdeglobals", cfg_dir) < sizeof(p)) {
            sb_icon_read_kde_theme_file(p, out, out_sz);
        }
    }
    if (!out[0]) sb_icon_read_gsettings_theme(out, out_sz);
}

// Return a heap-allocated copy of the `Inherits=` value from the first matching
// `<base>/<theme>/index.theme` `[Icon Theme]` section, or NULL when absent.
static inline char *sb_icon_read_theme_inherits(char bases[][512], int base_count, const char *theme) {
    if (!theme || !sb_icon_theme_name_safe(theme, strlen(theme))) return NULL;
    FILE *f = NULL;
    for (int bi = 0; bi < base_count && !f; bi++) {
        char idx[768];
        int w = snprintf(idx, sizeof(idx), "%s/%s/index.theme", bases[bi], theme);
        if (w <= 0 || (size_t)w >= sizeof(idx)) continue;
        int fd = open(idx, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
            st.st_size <= 0 || st.st_size > ICON_MAX_FILE_BYTES) {
            close(fd);
            continue;
        }
        f = fdopen(fd, "r");
        if (!f) close(fd);
    }
    if (!f) return NULL;

    char *line = NULL;
    size_t lcap = 0u;
    ssize_t ln;
    bool in_header = false;
    char *result = NULL;
    while ((ln = getline(&line, &lcap, f)) >= 0) {
        while (ln > 0 && (line[ln - 1] == '\n' || line[ln - 1] == '\r')) line[--ln] = '\0';
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[') {
            if (in_header) break;
            char *rb = strchr(p + 1, ']');
            if (rb && (size_t)(rb - (p + 1)) == 10u && memcmp(p + 1, "Icon Theme", 10u) == 0) {
                in_header = true;
            }
            continue;
        }
        if (!in_header || *p == '#' || *p == '\0') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        char *ke = eq;
        while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        if ((size_t)(ke - p) != 8u || memcmp(p, "Inherits", 8u) != 0) continue;
        char *val = eq + 1;
        while (*val == ' ' || *val == '\t') val++;
        size_t vlen = strlen(val);
        while (vlen > 0u && (val[vlen - 1u] == ' ' || val[vlen - 1u] == '\t')) vlen--;
        if (vlen > 0u && vlen <= SB_ICON_INHERITS_MAX_BYTES) {
            result = (char *)malloc(vlen + 1u);
            if (result) {
                memcpy(result, val, vlen);
                result[vlen] = '\0';
            }
        }
        break;
    }
    free(line);
    fclose(f);
    return result;
}
