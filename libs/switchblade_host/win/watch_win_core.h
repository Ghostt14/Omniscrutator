// Pure, OS-independent helpers for watch_win.c: watch-root limits and exact on-disk
// component case matching for case-only renames (#1329, #1330). No Win32 headers.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

// Settings accepts up to 64 Included Folders plus home. watch_win.c uses an IOCP
// (no 64-handle WaitForMultipleObjects cap), so keep room for 6 app roots (4 Start Menu + 2 Desktop),
// 64 Included Folders, 5 Known Folders, %USERPROFILE%, and many top-level folders.
#define WW_MAX_CUSTOM_ROOTS 128
#define WW_MAX_ROOTS        256

static inline bool ww_is_sep_w(wchar_t c) {
    return c == L'\\' || c == L'/';
}

static inline bool ww_ci_eq_u8(const char *s, size_t n, const char *lit) {
    if (!s || !lit) return false;
    for (size_t i = 0u; i < n; i++) {
        char a = s[i];
        char b = lit[i];
        if (b == '\0') return false;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return lit[n] == '\0';
}

// True when `path` is a 3-byte Windows drive root such as "D:\\" or "D:/".
static inline bool ww_is_drive_root_u8(const char *path) {
    if (!path) return false;
    char c0 = path[0];
    bool alpha = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z');
    return alpha && path[1] == ':' && (path[2] == '\\' || path[2] == '/') && path[3] == '\0';
}

// Join `base` and `rel` with '/' to match SearchIndex's walk paths, without inserting a
// duplicate separator when `base` already ends with '/' or '\\' (such as drive root "D:\\").
static inline bool ww_join_path(char *dst, size_t cap, const char *base, const char *rel) {
    if (!dst || !base || !rel) return false;
    size_t bl = strlen(base);
    size_t rl = strlen(rel);
    if (bl == 0u || rl == 0u) return false;
    bool has_sep = base[bl - 1u] == '/' || base[bl - 1u] == '\\';
    size_t sep = has_sep ? 0u : 1u;
    if (bl + sep + rl + 1u > cap) return false;
    memcpy(dst, base, bl);
    if (sep) dst[bl] = '/';
    memcpy(dst + bl + sep, rel, rl + 1u);
    return true;
}

// True when a '/'-normalized relative path in a non-recursive Desktop app-watch root can affect
// the app catalog (top-level `.lnk`, `.url`, or `desktop.ini`). Ignores subdirectories and
// unrelated Desktop file churn such as screenshots, documents, and temp files.
static inline bool ww_is_desktop_app_entry_u8(const char *rel, size_t len) {
    if (!rel || len == 0u) return false;
    for (size_t i = 0u; i < len; i++) {
        if (rel[i] == '/' || rel[i] == '\\') return false;
    }
    if (len == 11u && ww_ci_eq_u8(rel, 11u, "desktop.ini")) return true;
    if (len > 4u && (ww_ci_eq_u8(rel + (len - 4u), 4u, ".lnk") ||
                     ww_ci_eq_u8(rel + (len - 4u), 4u, ".url"))) {
        return true;
    }
    return false;
}

// Windows system paging and hibernation files skipped during indexing (case-insensitive).
static inline bool ww_excluded_file_u8(const char *s, size_t n) {
    return n == 12u && (ww_ci_eq_u8(s, 12u, "pagefile.sys") ||
                        ww_ci_eq_u8(s, 12u, "hiberfil.sys") ||
                        ww_ci_eq_u8(s, 12u, "swapfile.sys"));
}

// True when a '/'-normalized path relative to a Windows drive root enters the root-level
// `Recovery` directory (leaving deeper user folders such as `Notes/Recovery` visible).
static inline bool ww_is_drive_root_excluded_rel(const char *rel, bool is_dir) {
    if (!rel) return false;
    const char *slash = strchr(rel, '/');
    size_t n = slash ? (size_t)(slash - rel) : strlen(rel);
    if (n != 8u || !ww_ci_eq_u8(rel, 8u, "recovery")) return false;
    return slash != NULL || is_dir;
}

static inline bool ww_has_wildcard_w(const wchar_t *p) {
    if (!p) return false;
    for (; *p; p++) {
        if (*p == L'*' || *p == L'?') return true;
    }
    return false;
}

// True when the final path component of path[0..len) matches disk_name with exact case.
// Returns true for empty paths or bare drive roots (e.g. "C:\") which have no leaf name.
static inline bool ww_leaf_matches_disk_w(const wchar_t *path, size_t len, const wchar_t *disk_name) {
    if (!path || !disk_name) return false;
    while (len > 0u && ww_is_sep_w(path[len - 1u])) len--;
    if (len == 0u) return true;
    if (len == 2u && path[1] == L':') return true;
    size_t start = len;
    while (start > 0u && !ww_is_sep_w(path[start - 1u])) start--;
    size_t seg_len = len - start;
    if (seg_len == 0u) return true;
    size_t dlen = wcslen(disk_name);
    return seg_len == dlen && wmemcmp(path + start, disk_name, seg_len) == 0;
}

// Count the relative path segments of `path` strictly below `root` (exact byte prefix
// match, treating '/' and '\\' as separators). Returns 0 if `path` is not under `root`.
static inline size_t ww_rel_segment_count(
    const char *path, size_t path_len, const char *root, size_t root_len
) {
    if (!path || !root || root_len == 0u) return 0u;
    while (root_len > 0u && (root[root_len - 1u] == '/' || root[root_len - 1u] == '\\')) root_len--;
    if (root_len == 0u || path_len <= root_len) return 0u;
    if (memcmp(path, root, root_len) != 0) return 0u;
    if (path[root_len] != '/' && path[root_len] != '\\') return 0u;
    size_t i = root_len;
    size_t segs = 0u;
    while (i < path_len) {
        while (i < path_len && (path[i] == '/' || path[i] == '\\')) i++;
        if (i >= path_len) break;
        segs++;
        while (i < path_len && path[i] != '/' && path[i] != '\\') i++;
    }
    return segs;
}

// Callback used by ww_path_matches_disk_with: looks up the exact on-disk leaf name for `prefix`.
// Returns true and writes a NUL-terminated name into `out_name` on success; on failure, sets
// `*out_missing = true` only when the entry is absent (not-found), and false for other errors
// (such as access denied) so unreadable entries are not falsely tombstoned.
typedef bool (*WwFindLeafFn)(
    const wchar_t *prefix, wchar_t *out_name, size_t cap, bool *out_missing, void *ctx
);

// Check the trailing `seg_count` components of `buf` (at least 1) against their on-disk names.
// `buf` is modified in place to normalize '/' to '\\' and strip trailing segments while walking
// upward; stops before a drive root ("C:") or UNC prefix so caller-supplied root casing is kept.
static inline bool ww_path_matches_disk_with(
    wchar_t *buf, size_t seg_count, WwFindLeafFn find_leaf, void *ctx
) {
    if (!buf || !buf[0] || !find_leaf) return false;
    if (ww_has_wildcard_w(buf)) return true;
    size_t len = wcslen(buf);
    for (size_t i = 0u; i < len; i++) {
        if (buf[i] == L'/') buf[i] = L'\\';
    }
    if (seg_count == 0u) seg_count = 1u;
    for (size_t s = 0u; s < seg_count; s++) {
        while (len > 0u && buf[len - 1u] == L'\\') len--;
        if (len == 0u || (len == 2u && buf[1] == L':')) break;
        buf[len] = L'\0';
        wchar_t disk[260];
        disk[0] = L'\0';
        bool missing = false;
        if (!find_leaf(buf, disk, sizeof(disk) / sizeof(disk[0]), &missing, ctx)) {
            if (missing) return false;
            return true;
        }
        if (!ww_leaf_matches_disk_w(buf, len, disk)) return false;
        while (len > 0u && buf[len - 1u] != L'\\') len--;
    }
    return true;
}
