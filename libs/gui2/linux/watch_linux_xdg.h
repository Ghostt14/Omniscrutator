// Localized XDG user-dir priority lookup for the Linux inotify home walk.
// Included only by watch_linux_scan.c; mirrors src/search/latest_download.blood.
#pragma once

#include "watch_linux_internal.h"
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WL_XDG_USER_DIRS_MAX 65536u

static bool sb_watch_xdg_has_ctrl(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b < 0x20u || b == 0x7Fu) return true;
    }
    return false;
}

static bool sb_watch_xdg_unescape(const char *p, const char *end, char *out, size_t cap) {
    size_t o = 0;
    while (p < end) {
        char c = *p++;
        if (c == '"') {
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
            if (p < end && *p != '#') return false;
            out[o] = '\0';
            return !sb_watch_xdg_has_ctrl(out, o);
        }
        if (c == '\\') {
            if (p >= end) return false;
            c = *p++;
        }
        if (o + 1u >= cap) return false;
        out[o++] = c;
    }
    return false;
}

static void sb_watch_xdg_trim_slash(char *s) {
    size_t n = strlen(s);
    while (n > 1u && s[n - 1u] == '/') s[--n] = '\0';
}

static bool sb_watch_xdg_parse_line(
    const char *line, const char *end, const char *home,
    char resolved[3][WL_PATH_CAP]
) {
    static const char *const kKeys[3] = {
        "XDG_DESKTOP_DIR", "XDG_DOWNLOAD_DIR", "XDG_DOCUMENTS_DIR",
    };
    while (line < end && (*line == ' ' || *line == '\t')) line++;
    if (line >= end || *line == '#') return false;
    const char *eq = (const char *)memchr(line, '=', (size_t)(end - line));
    if (!eq) return false;
    const char *ke = eq;
    while (ke > line && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
    size_t klen = (size_t)(ke - line);
    int slot = -1;
    for (int i = 0; i < 3; i++) {
        if (strlen(kKeys[i]) == klen && memcmp(line, kKeys[i], klen) == 0) { slot = i; break; }
    }
    if (slot < 0) return false;

    const char *rhs = eq + 1;
    while (rhs < end && (*rhs == ' ' || *rhs == '\t')) rhs++;
    if (rhs >= end || *rhs != '"') return false;
    const char *after = rhs + 1;
    size_t rem = (size_t)(end - after);
    bool home_rel = false;
    const char *body = after;
    if (rem >= 6u && memcmp(after, "$HOME/", 6u) == 0) { home_rel = true; body = after + 6; }
    else if (rem >= 8u && memcmp(after, "${HOME}/", 8u) == 0) { home_rel = true; body = after + 8; }
    else if (rem >= 6u && memcmp(after, "$HOME\"", 6u) == 0) { home_rel = true; body = after + 5; }
    else if (rem >= 8u && memcmp(after, "${HOME}\"", 8u) == 0) { home_rel = true; body = after + 7; }
    else if (rem >= 1u && after[0] == '/') { home_rel = false; body = after; }
    else return false;

    char dec[WL_PATH_CAP];
    if (!sb_watch_xdg_unescape(body, end, dec, sizeof(dec))) return false;
    char full[WL_PATH_CAP];
    if (home_rel) {
        if (!dec[0]) {
            snprintf(full, sizeof(full), "%s", home);
        } else {
            int n = snprintf(full, sizeof(full), "%s/%s", home, dec);
            if (n <= 0 || (size_t)n >= sizeof(full)) return false;
        }
    } else {
        snprintf(full, sizeof(full), "%s", dec);
    }
    sb_watch_xdg_trim_slash(full);
    if (!full[0] || strcmp(full, "/") == 0 || strcmp(full, home) == 0) {
        resolved[slot][0] = '\0';
    } else {
        snprintf(resolved[slot], WL_PATH_CAP, "%s", full);
    }
    return true;
}

static bool sb_watch_in_list(const char *name, char list[3][WL_PATH_CAP], int count) {
    for (int i = 0; i < count; i++) {
        if (strcmp(name, list[i]) == 0) return true;
    }
    return false;
}

// Collects up to 3 direct-child folder names of `dir_path` configured via XDG_DESKTOP_DIR,
// XDG_DOWNLOAD_DIR, XDG_DOCUMENTS_DIR, and user-dirs.dirs. Environment overrides apply only
// when `use_env` is true (i.e. `dir_path` is the user's configured home directory).
static int sb_watch_collect_xdg_priority(const char *dir_path, bool use_env, char out[3][WL_PATH_CAP]) {
    if (!dir_path || !dir_path[0]) return 0;
    char home[WL_PATH_CAP];
    snprintf(home, sizeof(home), "%s", dir_path);
    sb_watch_xdg_trim_slash(home);
    if (strcmp(home, "/") == 0) return 0;

    char resolved[3][WL_PATH_CAP] = { { 0 }, { 0 }, { 0 } };
    char cfg_path[WL_PATH_CAP];
    const char *cfg_env = use_env ? getenv("XDG_CONFIG_HOME") : NULL;
    int pn = 0;
    if (cfg_env && cfg_env[0] == '/' && !sb_watch_xdg_has_ctrl(cfg_env, strlen(cfg_env))) {
        char cfg[WL_PATH_CAP];
        snprintf(cfg, sizeof(cfg), "%s", cfg_env);
        sb_watch_xdg_trim_slash(cfg);
        pn = snprintf(cfg_path, sizeof(cfg_path), "%s/user-dirs.dirs", cfg);
    } else {
        pn = snprintf(cfg_path, sizeof(cfg_path), "%s/.config/user-dirs.dirs", home);
    }
    if (pn > 0 && (size_t)pn < sizeof(cfg_path)) {
        int fd = open(cfg_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
                (uint64_t)st.st_size <= WL_XDG_USER_DIRS_MAX) {
                size_t sz = (size_t)st.st_size;
                char *buf = (char *)malloc(sz + 1u);
                if (buf) {
                    ssize_t rd = read(fd, buf, sz);
                    if (rd > 0) {
                        buf[rd] = '\0';
                        const char *cur = buf, *stop = buf + rd;
                        while (cur < stop) {
                            const char *nl = (const char *)memchr(cur, '\n', (size_t)(stop - cur));
                            const char *le = nl ? nl : stop;
                            (void)sb_watch_xdg_parse_line(cur, le, home, resolved);
                            cur = nl ? (nl + 1) : stop;
                        }
                    }
                    free(buf);
                }
            }
            close(fd);
        }
    }

    if (use_env) {
        static const char *const kEnv[3] = {
            "XDG_DESKTOP_DIR", "XDG_DOWNLOAD_DIR", "XDG_DOCUMENTS_DIR",
        };
        for (int i = 0; i < 3; i++) {
            const char *v = getenv(kEnv[i]);
            if (!v || v[0] != '/') continue;
            size_t vl = strlen(v);
            if (vl >= WL_PATH_CAP || sb_watch_xdg_has_ctrl(v, vl)) continue;
            char tmp[WL_PATH_CAP];
            memcpy(tmp, v, vl + 1u);
            sb_watch_xdg_trim_slash(tmp);
            if (strcmp(tmp, "/") != 0 && strcmp(tmp, home) != 0) {
                snprintf(resolved[i], WL_PATH_CAP, "%s", tmp);
            }
        }
    }

    size_t hlen = strlen(home);
    int count = 0;
    for (int i = 0; i < 3; i++) {
        const char *r = resolved[i];
        if (!r[0]) continue;
        if (strncmp(r, home, hlen) != 0 || r[hlen] != '/') continue;
        const char *leaf = r + hlen + 1u;
        if (!leaf[0] || strchr(leaf, '/') != NULL) continue;
        if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) continue;
        if (sb_watch_in_list(leaf, out, count)) continue;
        snprintf(out[count++], WL_PATH_CAP, "%s", leaf);
    }
    return count;
}
