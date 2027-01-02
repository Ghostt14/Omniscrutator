// Child environment scrubbing for Linux user scripts and extension subtasks.
// Mirrors subtask_should_strip_env (libs/switchblade_host/mac/scripts_mac.m) and
// wb_env_should_strip (libs/switchblade_host/win/scripts_win.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

extern char **environ;

static inline unsigned char os_lin_ascii_upper(unsigned char c) {
    return (c >= 'a' && c <= 'z') ? (unsigned char)(c - ('a' - 'A')) : c;
}

static inline bool os_lin_env_key_eq(const char *k, size_t kn, const char *lit) {
    size_t ln = strlen(lit);
    if (kn != ln) return false;
    for (size_t i = 0u; i < ln; i++) {
        if (os_lin_ascii_upper((unsigned char)k[i]) != (unsigned char)lit[i]) return false;
    }
    return true;
}

static inline bool os_lin_env_key_prefix(const char *k, size_t kn, const char *lit) {
    size_t ln = strlen(lit);
    if (kn < ln) return false;
    for (size_t i = 0u; i < ln; i++) {
        if (os_lin_ascii_upper((unsigned char)k[i]) != (unsigned char)lit[i]) return false;
    }
    return true;
}

static inline bool os_lin_env_key_suffix(const char *k, size_t kn, const char *lit) {
    size_t ln = strlen(lit);
    if (kn < ln) return false;
    const char *tail = k + (kn - ln);
    for (size_t i = 0u; i < ln; i++) {
        if (os_lin_ascii_upper((unsigned char)tail[i]) != (unsigned char)lit[i]) return false;
    }
    return true;
}

// True when a "KEY=VALUE" (or bare "KEY") entry must be stripped before running user code.
static inline bool os_lin_env_should_strip(const char *entry) {
    if (!entry || !entry[0]) return true;
    const char *eq = strchr(entry, '=');
    size_t kn = eq ? (size_t)(eq - entry) : strlen(entry);
    if (kn == 0u) return true;
    return os_lin_env_key_eq(entry, kn, "SSH_AUTH_SOCK") ||
           os_lin_env_key_eq(entry, kn, "SSH_AGENT_PID") ||
           os_lin_env_key_suffix(entry, kn, "_PASSWORD") ||
           os_lin_env_key_suffix(entry, kn, "_PASSWD") ||
           os_lin_env_key_suffix(entry, kn, "_SECRET") ||
           os_lin_env_key_suffix(entry, kn, "_TOKEN") ||
           os_lin_env_key_suffix(entry, kn, "_API_KEY") ||
           os_lin_env_key_suffix(entry, kn, "_APIKEY") ||
           os_lin_env_key_suffix(entry, kn, "_KEY") ||
           os_lin_env_key_prefix(entry, kn, "OPENCODE_") ||
           os_lin_env_key_eq(entry, kn, "SWITCHBLADE_ARG") ||
           os_lin_env_key_eq(entry, kn, "SWITCHBLADE_SELECTION");
}

// Compact environ in place in a forked child before exec: zero heap allocation, no key-length cap.
static inline void os_lin_scrub_child_env(void) {
    if (!environ) return;
    size_t w = 0u;
    for (size_t r = 0u; environ[r] != NULL; r++) {
        if (!os_lin_env_should_strip(environ[r])) {
            environ[w++] = environ[r];
        }
    }
    environ[w] = NULL;
}

// Scrub inherited secrets and stale SWITCHBLADE_* vars, then export this run's non-empty values.
static inline void os_lin_apply_subtask_env(const char *env_arg, const char *env_sel) {
    os_lin_scrub_child_env();
    if (env_arg && env_arg[0]) (void)setenv("SWITCHBLADE_ARG", env_arg, 1);
    if (env_sel && env_sel[0]) (void)setenv("SWITCHBLADE_SELECTION", env_sel, 1);
}
