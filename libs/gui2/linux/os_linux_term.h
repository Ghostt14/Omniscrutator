// Linux terminal emulator discovery, $TERMINAL splitting, and argv-safe exec helpers.
// Included only by os_linux.c.
#pragma once

#include "os_linux_internal.h"
#include "os_linux_desktop.h"

static const char *const k_os_lin_fallback_terms[] = {
    "xdg-terminal-exec", "ghostty", "kitty", "alacritty", "foot",
    "wezterm", "konsole", "gnome-terminal", "ptyxis",
    "xfce4-terminal", "mate-terminal", "terminator",
    "x-terminal-emulator", "xterm",
};

// Return the flag(s) a terminal expects before a multi-word command argv.
static void os_lin_term_exec_flags(const char *base, const char **f1, const char **f2) {
    *f1 = "-e";
    *f2 = NULL;
    if (strcmp(base, "xdg-terminal-exec") == 0 || strcmp(base, "foot") == 0) {
        *f1 = NULL;
    } else if (strcmp(base, "wezterm") == 0) {
        *f1 = "start";
        *f2 = "--";
    } else if (strcmp(base, "gnome-terminal") == 0 || strcmp(base, "ptyxis") == 0) {
        *f1 = "--";
    } else if (strcmp(base, "xfce4-terminal") == 0 ||
               strcmp(base, "mate-terminal") == 0 ||
               strcmp(base, "terminator") == 0) {
        *f1 = "-x";
    }
}

// Split $TERMINAL on ASCII whitespace with single/double quotes (no shell, no expansion).
// Returns 0 on empty input, overflow, or unterminated quote.
static size_t os_lin_split_term_argv(const char *s, char *buf, size_t buf_sz, char **out, size_t max_out) {
    if (!s || !s[0] || !buf || buf_sz == 0 || max_out == 0) return 0;
    if (os_lin_has_cmd(s)) {
        size_t sl = strlen(s);
        if (sl < buf_sz) { memcpy(buf, s, sl + 1u); out[0] = buf; return 1u; }
    }
    size_t argc = 0, o = 0;
    while (*s) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        if (argc >= max_out) return 0;
        out[argc++] = buf + o;
        char q = 0;
        while (*s && (q || (*s != ' ' && *s != '\t'))) {
            if (!q && (*s == '\'' || *s == '"')) { q = *s++; continue; }
            if (q && *s == q) { q = 0; s++; continue; }
            if (*s == '\\' && q != '\'' && s[1]) s++;
            if (o + 1u >= buf_sz) return 0;
            buf[o++] = *s++;
        }
        if (q || o + 1u >= buf_sz) return 0;
        buf[o++] = '\0';
    }
    return argc;
}

static void exec_term_prefix(char *const *prefix, size_t npref, const char *flag1, const char *flag2,
                             char *const *cmd_argv, size_t cmd_argc) {
    enum { TERM_ARGV_CAP = OS_LIN_DESKTOP_EXEC_MAX_ARGS + 32u };
    if (npref > 28u || cmd_argc > OS_LIN_DESKTOP_EXEC_MAX_ARGS) { errno = E2BIG; return; }
    char *targv[TERM_ARGV_CAP];
    size_t n = 0;
    for (size_t i = 0; i < npref; i++) targv[n++] = prefix[i];
    if (flag1) targv[n++] = (char *)flag1;
    if (flag2) targv[n++] = (char *)flag2;
    for (size_t i = 0; i < cmd_argc; i++) targv[n++] = cmd_argv[i];
    targv[n] = NULL;
    execvp(prefix[0], targv);
}

static bool os_lin_fallback_term_supported(const char *term) {
    // foot is Wayland-only and exits immediately in an X11 session.
    if (strcmp(term, "foot") != 0) return true;
    const char *wl = getenv("WAYLAND_DISPLAY");
    if (wl && wl[0]) return true;
    const char *st = getenv("XDG_SESSION_TYPE");
    return st && strcmp(st, "wayland") == 0;
}

static void exec_in_terminal(char *const *cmd_argv, size_t cmd_argc) {
    char tbuf[1024];
    char *tparts[24];
    size_t nt = os_lin_split_term_argv(getenv("TERMINAL"), tbuf, sizeof(tbuf), tparts, 24u);
    if (nt > 0 && os_lin_has_cmd(tparts[0])) {
        const char *sl = strrchr(tparts[0], '/');
        const char *base = sl ? sl + 1 : tparts[0];
        const char *f1 = NULL, *f2 = NULL;
        os_lin_term_exec_flags(base, &f1, &f2);
        exec_term_prefix(tparts, nt, f1, f2, cmd_argv, cmd_argc);
    }
    for (size_t i = 0; i < sizeof(k_os_lin_fallback_terms) / sizeof(k_os_lin_fallback_terms[0]); i++) {
        const char *term = k_os_lin_fallback_terms[i];
        if (!os_lin_fallback_term_supported(term) || !os_lin_has_cmd(term)) continue;
        const char *f1 = NULL, *f2 = NULL;
        os_lin_term_exec_flags(term, &f1, &f2);
        char *p = (char *)term;
        exec_term_prefix(&p, 1u, f1, f2, cmd_argv, cmd_argc);
    }
}

bool os_lin_has_terminal(void) {
    char tbuf[1024];
    char *tparts[24];
    size_t nt = os_lin_split_term_argv(getenv("TERMINAL"), tbuf, sizeof(tbuf), tparts, 24u);
    if (nt > 0 && os_lin_has_cmd(tparts[0])) return true;
    for (size_t i = 0; i < sizeof(k_os_lin_fallback_terms) / sizeof(k_os_lin_fallback_terms[0]); i++) {
        const char *term = k_os_lin_fallback_terms[i];
        if (os_lin_fallback_term_supported(term) && os_lin_has_cmd(term)) return true;
    }
    return false;
}
