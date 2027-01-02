// Pure C23 helpers for Windows in-app updater registry synchronization.
// Kept free of Windows headers so it can be unit-tested on any host.
#pragma once

#include <stddef.h>
#include <string.h>

// Matches AppId in packaging/windows/switchblade.iss (per-user HKCU Inno Setup entry).
#define SB_UPD_UNINSTALL_SUBKEY_W \
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{ED225D52-2EE4-4894-BD77-660D50F641D0}_is1"

#define SB_UPD_DISPLAY_VERSION_MAX 128u

static inline bool sb_upd_valid_display_version(const char *ver) {
    if (!ver || ver[0] < '0' || ver[0] > '9') return false;
    size_t i = 0u;
    for (; ver[i] != '\0'; i++) {
        if (i + 1u >= SB_UPD_DISPLAY_VERSION_MAX) return false;
        unsigned char c = (unsigned char)ver[i];
        bool ok = (c >= '0' && c <= '9') ||
                  (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  c == '.' || c == '-' || c == '+';
        if (!ok) return false;
    }
    return i > 0u;
}

static inline size_t sb_upd_trimmed_dir_len(const char *p) {
    size_t n = strlen(p);
    while (n > 0u && (p[n - 1u] == '\\' || p[n - 1u] == '/')) {
        // Keep the trailing separator on a bare drive root such as "C:\".
        if (n == 3u && p[1] == ':') break;
        n--;
    }
    return n;
}

static inline bool sb_upd_same_install_dir_utf8(const char *a, const char *b) {
    if (!a || !b || !a[0] || !b[0]) return false;
    size_t na = sb_upd_trimmed_dir_len(a);
    size_t nb = sb_upd_trimmed_dir_len(b);
    if (na == 0u || na != nb) return false;
    for (size_t i = 0u; i < na; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca == '/') ca = '\\';
        if (cb == '/') cb = '\\';
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}
