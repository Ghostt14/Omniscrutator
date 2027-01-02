// libs: kernel32.lib shell32.lib ole32.lib advapi32.lib user32.lib uuid.lib
// Live application & file discovery for Windows (libs/switchblade_host/win/watch_win.c).
//
// Drop-in replacement for libs/gui2/linux/watch_linux.c: the same five switchblade_mac_watch_*
// symbols, the same 300 ms trailing debounce, and the same drained wire formats.
//  - apps:  the two Start Menu "Programs" trees (common + per-user), watched recursively with
//           ReadDirectoryChangesW; a settled batch calls switchblade_mac_scan_apps and publishes
//           the catalog TSV, then posts SWITCHBLADE_MENU_APPS_READY.
//  - files: the requested index root (custom_root, else home), watched recursively and filtered by
//           the same non-hidden / non-build / non-bundle rules as src/index.blood; every queued path
//           is re-stat'ed at flush time and published as "U\t<path>" / "D\t<path>" rows, or "F\t"
//           when the kernel coalesced events or the delta would overflow.
//
// One IOCP, one worker thread, one outstanding overlapped ReadDirectoryChangesW per root. The
// thread waits in GetQueuedCompletionStatus (INFINITE while clean), so idle CPU stays at 0.00%.
// Roots that do not exist yet (a fresh per-user Start Menu) are retried every 5 s without polling
// any watcher that is already armed.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include "switchblade_abi.h"
#include "watch_win_core.h"

#ifndef REG_NOTIFY_THREAD_AGNOSTIC
#define REG_NOTIFY_THREAD_AGNOSTIC 0x10000000L
#endif

#define WW_PATH_CAP            1024u
#define WW_PENDING_CAP         (64u * 1024u)
#define WW_APPS_TSV_CAP        (1024u * 1024u)
#define WW_FILES_TSV_CAP       (128u * 1024u)
#define WW_DEBOUNCE_MS         300u
#define WW_RUNNING_DEBOUNCE_MS 200u
#define WW_RETRY_MS            5000u
#define WW_MAX_DEPTH           7u
#define WW_NOTIFY_BYTES        (63u * 1024u)   // stays under the 64 KiB SMB notify cap
#define WW_SET_CAP             1024u

#define WW_KIND_APPS  0
#define WW_KIND_FILES 1

#define WW_KEY_STOP  0u
#define WW_KEY_WAKE  1u
#define WW_KEY_REG   2u
#define WW_KEY_BASE  3u

// FILE_NOTIFY_CHANGE_FILE_NAME | DIR_NAME | ATTRIBUTES | SIZE | LAST_WRITE | CREATION.
#define WW_NOTIFY_FILTER 0x0000005Fu

// HostEvent posts and icon-atlas eviction go through the owning Windows shell (libs/ui/win/shell_win.c).
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern uint64_t blood_ui_evict_icon(uint64_t host, const uint8_t *key, uint64_t key_len);

typedef struct {
    HANDLE     dir;
    OVERLAPPED ov;
    wchar_t   *wpath;
    char       path[WW_PATH_CAP];   // UTF-8 root, trailing separators trimmed
    uint8_t   *buf;
    DWORD      buf_bytes;
    int        kind;
    ULONG_PTR  key;
    bool       recursive;
    bool       profile_root;
    bool       desktop_apps; // WW_KIND_APPS: only top-level .lnk, .url, and desktop.ini dirty apps
    bool       listening;
    bool       dead;
} WinRoot;

typedef struct {
    HANDLE           iocp;
    HANDLE           thread;
    HKEY             reg_key;
    HANDLE           reg_event;
    HANDLE           reg_wait;
    HANDLE           shell_thread;
    HANDLE           shell_ready;
    atomic_uintptr_t shell_hwnd;
    DWORD            shell_tid;
    atomic_bool      running;
    atomic_bool      stopping;
    uint64_t         host;

    char         home[WW_PATH_CAP];
    char         custom_roots[WW_MAX_CUSTOM_ROOTS][WW_PATH_CAP];
    int          custom_root_count;
    bool         has_custom_roots;
    char         cache[WW_PATH_CAP];

    WinRoot      roots[WW_MAX_ROOTS];
    int          root_count;

    SRWLOCK      mu;                // publishes apps/files deltas to the drain functions
    uint8_t     *apps_buf;
    size_t       apps_len;
    uint8_t     *files_buf;
    size_t       files_len;

    // Worker-thread scratch.
    uint8_t     *apps_scratch;
    uint8_t     *files_scratch;
    uint8_t     *pending;
    size_t       pending_len;
    uint32_t     set_off[WW_SET_CAP];   // offsets into pending; one entry per unique path
    uint32_t     set_count;
    bool         apps_dirty;
    bool         files_dirty;
    bool         files_full;

    atomic_bool  rescan;
    atomic_bool  rescan_discard;
} WinWatch;

static WinWatch   *g_watch = NULL;
static SRWLOCK     g_life_mu = SRWLOCK_INIT;
static atomic_bool g_apps_wake_pending  = false;
static atomic_bool g_files_wake_pending = false;

static uint64_t ww_mono_ms(void) {
    return (uint64_t)GetTickCount64();
}

// ============================================================================
// UTF-8 <-> UTF-16 at the boundary
// ============================================================================
static wchar_t *ww_utf8_to_wide(const uint8_t *s, uint64_t n) {
    if (!s || n == 0u || n > 0x7fffffffu) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, w, need) != need) {
        free(w);
        return NULL;
    }
    w[need] = 0;
    return w;
}

static size_t ww_wide_to_utf8(const wchar_t *w, int n, char *out, size_t cap) {
    if (!w || n <= 0 || !out || cap < 2u || cap > 0x7fffffffu) return 0u;
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, n, NULL, 0, NULL, NULL);
    if (need <= 0 || (size_t)need + 1u > cap) return 0u;
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, n, out, need, NULL, NULL) != need) return 0u;
    out[need] = 0;
    return (size_t)need;
}

// "C:\Users\x\" -> "C:\Users\x", but keep a drive/UNC root intact.
static void ww_trim_in_place(char *path) {
    size_t n = strlen(path);
    while (n > 1u && (path[n - 1u] == '/' || path[n - 1u] == '\\')) {
        if (n == 3u && path[1] == ':') break;
        if (n == 2u && path[0] == '\\' && path[1] == '\\') break;
        n--;
        path[n] = 0;
    }
}

static bool ww_copy_trim_path(char *dst, size_t cap, const uint8_t *src, uint64_t len) {
    if (!dst || cap == 0u || !src || len == 0u || len >= cap) return false;
    memcpy(dst, src, (size_t)len);
    dst[len] = 0;
    ww_trim_in_place(dst);
    return dst[0] != 0;
}

static wchar_t *ww_env_dir(const wchar_t *var, const wchar_t *suffix) {
    DWORD cap = GetEnvironmentVariableW(var, NULL, 0);
    if (cap == 0u) return NULL;
    wchar_t *base = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
    if (!base) return NULL;
    DWORD got = GetEnvironmentVariableW(var, base, cap);
    if (got == 0u || got >= cap) {
        free(base);
        return NULL;
    }
    size_t bl = wcslen(base);
    size_t sl = wcslen(suffix);
    wchar_t *full = (wchar_t *)malloc((bl + sl + 1u) * sizeof(wchar_t));
    if (!full) {
        free(base);
        return NULL;
    }
    memcpy(full, base, bl * sizeof(wchar_t));
    memcpy(full + bl, suffix, (sl + 1u) * sizeof(wchar_t));
    free(base);
    return full;
}

// root + "/" + relative (no extra '/' after a drive root like "D:\\") to match SearchIndex paths.
static bool ww_join(char *dst, size_t cap, const char *base, const char *rel) {
    return ww_join_path(dst, cap, base, rel);
}

// ============================================================================
// Name filters (exact port of src/index.blood's is_excluded_dir + idx_is_bundle)
// ============================================================================
static bool ww_name_plain(const char *s) {
    return s[0] != 0 && strpbrk(s, "\t\r\n") == NULL;
}

static bool ww_ci_ends_with(const char *s, size_t n, const char *suffix, size_t sn) {
    if (n < sn) return false;
    const char *p = s + (n - sn);
    for (size_t i = 0; i < sn; i++) {
        char a = p[i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

static bool ww_ci_eq(const char *s, size_t n, const char *lit) {
    for (size_t i = 0; i < n; i++) {
        char a = s[i];
        char b = lit[i];
        if (!b) return false;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return lit[n] == 0;
}

static bool ww_is_link_reparse_tag(DWORD tag) {
    // Name-surrogate tags (symlinks, junctions/mount points) act like POSIX symlinks and are
    // skipped; non-surrogate tags such as IO_REPARSE_TAG_CLOUD* (OneDrive placeholders) stay live.
    return IsReparseTagNameSurrogate(tag) ||
           tag == IO_REPARSE_TAG_SYMLINK ||
           tag == IO_REPARSE_TAG_MOUNT_POINT;
}

static bool ww_paths_equal_ci(const wchar_t *a, const wchar_t *b) {
    if (!a || !b) return false;
    size_t na = wcslen(a), nb = wcslen(b);
    while (na > 1u && (a[na - 1u] == L'\\' || a[na - 1u] == L'/')) {
        if (na == 3u && a[1] == L':') break;
        na--;
    }
    while (nb > 1u && (b[nb - 1u] == L'\\' || b[nb - 1u] == L'/')) {
        if (nb == 3u && b[1] == L':') break;
        nb--;
    }
    if (na != nb) return false;
    for (size_t i = 0; i < na; i++) {
        wchar_t ca = a[i] == L'/' ? L'\\' : (wchar_t)towlower(a[i]);
        wchar_t cb = b[i] == L'/' ? L'\\' : (wchar_t)towlower(b[i]);
        if (ca != cb) return false;
    }
    return true;
}

static INIT_ONCE g_ww_kf_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK ww_export_known_folders_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    static const struct {
        const wchar_t *env;
        const KNOWNFOLDERID *id;
    } kfs[] = {
        { L"SWITCHBLADE_KNOWN_DESKTOP",   &FOLDERID_Desktop },
        { L"SWITCHBLADE_KNOWN_DOCUMENTS", &FOLDERID_Documents },
        { L"SWITCHBLADE_KNOWN_DOWNLOADS", &FOLDERID_Downloads },
        { L"SWITCHBLADE_KNOWN_PICTURES",  &FOLDERID_Pictures },
        { L"SWITCHBLADE_KNOWN_MUSIC",     &FOLDERID_Music },
        { L"SWITCHBLADE_KNOWN_VIDEOS",    &FOLDERID_Videos },
    };
    for (size_t i = 0; i < sizeof(kfs) / sizeof(kfs[0]); i++) {
        if (GetEnvironmentVariableW(kfs[i].env, NULL, 0) > 0u) continue;
        PWSTR p = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(kfs[i].id, KF_FLAG_DONT_VERIFY, NULL, &p)) && p) {
            if (p[0]) (void)SetEnvironmentVariableW(kfs[i].env, p);
            CoTaskMemFree(p);
        }
    }
    return TRUE;
}

static void ww_export_known_folders_once(void) {
    (void)InitOnceExecuteOnce(&g_ww_kf_once, ww_export_known_folders_cb, NULL, NULL);
}

static bool ww_excluded_dir(const char *s, size_t n) {
    if (n == 0u || s[0] == '.') return true;
    if (n >= 8u && ww_ci_ends_with(s, n, ".noindex", 8u)) return true;
    switch (n) {
        case 4:  return ww_ci_eq(s, 4, "pods") || ww_ci_eq(s, 4, "dist") ||
                        ww_ci_eq(s, 4, "objs") || ww_ci_eq(s, 4, "venv");
        case 5:  return ww_ci_eq(s, 5, "build") || ww_ci_eq(s, 5, "packs") ||
                        ww_ci_eq(s, 5, "music") || ww_ci_eq(s, 5, "cache");
        case 6:  return ww_ci_eq(s, 6, "target") || ww_ci_eq(s, 6, "caches") ||
                        ww_ci_eq(s, 6, "vendor") || ww_ci_eq(s, 6, "movies") ||
                        ww_ci_eq(s, 6, "videos");
        case 7:  return ww_ci_eq(s, 7, "library") || ww_ci_eq(s, 7, "derived") ||
                        ww_ci_eq(s, 7, "appdata");
        case 8:  return ww_ci_eq(s, 8, "pictures") || ww_ci_eq(s, 8, "gpucache") ||
                        ww_ci_eq(s, 8, "carthage");
        case 9:  return ww_ci_eq(s, 9, "worktrees") || ww_ci_eq(s, 9, "zig-cache") ||
                        ww_ci_eq(s, 9, "elm-stuff") || ww_ci_eq(s, 9, "artifacts");
        case 10: return ww_ci_eq(s, 10, "code cache") || ww_ci_eq(s, 10, "xcuserdata") ||
                        ww_ci_eq(s, 10, "config.msi");
        case 11: return ww_ci_eq(s, 11, "deriveddata") || ww_ci_eq(s, 11, "__pycache__") ||
                        ww_ci_eq(s, 11, "$winreagent");
        case 12: return ww_ci_eq(s, 12, "applications") || ww_ci_eq(s, 12, "node_modules") ||
                        ww_ci_eq(s, 12, "$recycle.bin") || ww_ci_eq(s, 12, "onedrivetemp");
        case 13: return ww_ci_eq(s, 13, "site-packages") || ww_ci_eq(s, 13, "oss-harnesses");
        case 14: return ww_ci_eq(s, 14, "__pypackages__");
        case 16: return ww_ci_eq(s, 16, "bower_components");
        case 17: return ww_ci_eq(s, 17, "cmake-build-debug");
        case 19: return ww_ci_eq(s, 19, "cmake-build-release");
        case 25: return ww_ci_eq(s, 25, "system volume information");
        default: return false;
    }
}

static bool ww_bundle_suffix(const char *s, size_t n) {
    return ww_ci_ends_with(s, n, ".xcodeproj", 10u) || ww_ci_ends_with(s, n, ".xcworkspace", 12u) ||
           ww_ci_ends_with(s, n, ".framework", 10u) || ww_ci_ends_with(s, n, ".bundle", 7u) ||
           ww_ci_ends_with(s, n, ".pkg", 4u) || ww_ci_ends_with(s, n, ".photoslibrary", 14u) ||
           ww_ci_ends_with(s, n, ".screenstudio", 13u) || ww_ci_ends_with(s, n, ".mindnode", 9u);
}

static bool ww_attrs_hidden_system(DWORD attrs) {
    return (attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0u;
}

// True when a parent of the normalized in-root path is hidden or system. The watched
// root itself is never checked, so an explicit --root (even an AppData subtree) stays live.
static bool ww_rel_hidden_ancestor(const char *root, const char *rel) {
    char prefix[WW_PATH_CAP];
    size_t pl = 0u;
    for (size_t i = 0u;; i++) {
        char c = rel[i];
        if (!c) break;
        if (c == '/') {
            if (pl > 0u) {
                prefix[pl] = 0;
                char full[WW_PATH_CAP];
                if (!ww_join(full, sizeof(full), root, prefix)) return true;
                wchar_t *wp = ww_utf8_to_wide((const uint8_t *)full, (uint64_t)strlen(full));
                DWORD attrs = wp ? GetFileAttributesW(wp) : INVALID_FILE_ATTRIBUTES;
                free(wp);
                if (attrs != INVALID_FILE_ATTRIBUTES && ww_attrs_hidden_system(attrs)) return true;
            }
            if (pl + 1u >= sizeof(prefix)) return true;
            prefix[pl++] = '/';
        } else {
            if (pl + 1u >= sizeof(prefix)) return true;
            prefix[pl++] = c;
        }
    }
    return false;
}

// The relative name arrives with '\' separators normalized to '/'; only plain, in-root,
// non-hidden, non-bundle paths at most WW_MAX_DEPTH deep are reported.
static bool ww_rel_allowed(const char *rel, bool is_dir) {
    if (!ww_name_plain(rel)) return false;
    const char *c = rel;
    uint32_t depth = 0u;
    for (;;) {
        const char *slash = strchr(c, '/');
        size_t sn = slash ? (size_t)(slash - c) : strlen(c);
        if (sn == 0u || c[0] == '.') return false;
        if (ww_ci_ends_with(c, sn, ".app", 4u)) return false;
        depth++;
        if (depth > WW_MAX_DEPTH) return false;
        if (!slash) {
            if (is_dir && ww_excluded_dir(c, sn)) return false;
            if (!is_dir && ww_excluded_file_u8(c, sn)) return false;
            return true;
        }
        if (ww_bundle_suffix(c, sn) || ww_excluded_dir(c, sn)) return false;
        c = slash + 1;
    }
}

// ============================================================================
// Delta accumulation (worker thread, except the *_buf publications under mu)
// ============================================================================
static uint32_t ww_hash_path(const char *s) {
    uint64_t h = 1469598103934665603u;
    for (const unsigned char *p = (const unsigned char *)s; *p != 0; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211u;
    }
    return (uint32_t)(h ^ (h >> 32));
}

// One delta window carries each path once: a create arrives as ADDED + MODIFIED + LAST_WRITE on
// Windows, and SearchIndex only needs one stat per unique path. The open-addressed set compares
// full strings, so a hash collision can never drop a real path; a full set escalates to "F\t".
static void ww_queue_path(WinWatch *w, const char *path) {
    size_t l = strlen(path);
    if (l == 0u || l >= WW_PATH_CAP || !ww_name_plain(path)) return;
    if (w->set_count >= WW_SET_CAP) {
        w->files_full = true;
        w->files_dirty = true;
        return;
    }
    uint32_t mask = WW_SET_CAP - 1u;
    uint32_t start = ww_hash_path(path) & mask;
    for (uint32_t k = 0; k < WW_SET_CAP; k++) {
        uint32_t ix = (start + k) & mask;
        uint32_t off = w->set_off[ix];
        if (off == UINT32_MAX) {
            if (w->pending_len + l + 1u > WW_PENDING_CAP) {
                w->files_full = true;
                w->files_dirty = true;
                return;
            }
            off = (uint32_t)w->pending_len;
            memcpy(w->pending + off, path, l);
            w->pending[off + l] = (uint8_t)'\n';
            w->pending_len += l + 1u;
            w->set_off[ix] = off;
            w->set_count++;
            w->files_dirty = true;
            return;
        }
        if ((size_t)off < w->pending_len) {
            const char *e = (const char *)(w->pending + off);
            const char *nl = (const char *)memchr(e, '\n', w->pending_len - (size_t)off);
            size_t el = nl ? (size_t)(nl - e) : w->pending_len - (size_t)off;
            if (el == l && memcmp(e, path, l) == 0) return;
        }
    }
}

static void ww_post_menu(uint64_t host, int32_t code) {
    if (host == 0u) return;
    (void)blood_ui_post_event(host, (uint64_t)SWITCHBLADE_EV_MENU, 0u, (int64_t)code, 0);
}

static void ww_scan_apps(WinWatch *w) {
    uint64_t n = switchblade_mac_scan_apps(
        (const uint8_t *)w->cache, (uint64_t)strlen(w->cache),
        w->apps_scratch, (uint64_t)WW_APPS_TSV_CAP
    );
    if (n > (uint64_t)WW_APPS_TSV_CAP) n = (uint64_t)WW_APPS_TSV_CAP;

    AcquireSRWLockExclusive(&w->mu);
    if (n > 0u) memcpy(w->apps_buf, w->apps_scratch, (size_t)n);
    w->apps_len = (size_t)n;
    ReleaseSRWLockExclusive(&w->mu);

    if (!atomic_exchange(&g_apps_wake_pending, true)) ww_post_menu(w->host, SWITCHBLADE_MENU_APPS_READY);
}

static bool ww_is_link_reparse_path(const wchar_t *wp, DWORD attrs) {
    if (!wp || attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0u) {
        return false;
    }
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(wp, &fd);
    if (fh == INVALID_HANDLE_VALUE) return true;
    bool is_link = ww_is_link_reparse_tag(fd.dwReserved0);
    FindClose(fh);
    return is_link;
}

static bool ww_find_leaf_cb(
    const wchar_t *prefix, wchar_t *out_name, size_t cap, bool *out_missing, void *ctx
) {
    (void)ctx;
    if (out_missing) *out_missing = false;
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(prefix, &fd);
    if (fh == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (out_missing && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
            *out_missing = true;
        }
        return false;
    }
    FindClose(fh);
    size_t n = wcslen(fd.cFileName);
    if (n + 1u > cap) return false;
    memcpy(out_name, fd.cFileName, (n + 1u) * sizeof(wchar_t));
    return true;
}

// Check the relative components of `wp` (below its matching watched root) against the
// exact on-disk casing so the stale spelling of a case-only rename emits 'D' (#1329).
// Modifies `wp` in place.
static bool ww_path_matches_disk_case(const WinWatch *w, const char *path, size_t path_len, wchar_t *wp) {
    if (!wp || !wp[0]) return false;
    size_t best_root_len = 0u;
    size_t segs = 1u;
    if (w && path) {
        for (int i = 0; i < w->root_count; i++) {
            if (w->roots[i].kind != WW_KIND_FILES) continue;
            size_t rl = strlen(w->roots[i].path);
            if (rl <= best_root_len) continue;
            size_t s = ww_rel_segment_count(path, path_len, w->roots[i].path, rl);
            if (s > 0u) {
                best_root_len = rl;
                segs = s;
            }
        }
    }
    return ww_path_matches_disk_with(wp, segs, ww_find_leaf_cb, NULL);
}

static void ww_flush_files(WinWatch *w) {
    bool full = w->files_full;
    size_t rec = 0u;
    size_t off = 0u;

    while (!full && off < w->pending_len) {
        uint8_t *nl = (uint8_t *)memchr(w->pending + off, '\n', w->pending_len - off);
        if (!nl) break;
        size_t l = (size_t)(nl - (w->pending + off));
        if (l > 0u && l + 4u < WW_PATH_CAP) {
            char path[WW_PATH_CAP];
            memcpy(path, w->pending + off, l);
            path[l] = 0;
            wchar_t *wp = ww_utf8_to_wide((const uint8_t *)path, (uint64_t)l);
            DWORD attrs = wp ? GetFileAttributesW(wp) : INVALID_FILE_ATTRIBUTES;
            bool is_link = ww_is_link_reparse_path(wp, attrs);
            bool alive = attrs != INVALID_FILE_ATTRIBUTES && !ww_attrs_hidden_system(attrs) && !is_link;
            if (alive && !ww_path_matches_disk_case(w, path, l, wp)) alive = false;
            free(wp);
            // Missing paths, stale-case spellings after a rename, hidden/system files, and
            // symlinks/junctions emit 'D'; OneDrive cloud placeholders (IO_REPARSE_TAG_CLOUD*) stay 'U'.
            char tag = alive ? 'U' : 'D';
            if (rec + l + 3u > WW_FILES_TSV_CAP) {
                full = true;
                break;
            }
            w->files_scratch[rec++] = (uint8_t)tag;
            w->files_scratch[rec++] = (uint8_t)'\t';
            memcpy(w->files_scratch + rec, path, l);
            rec += l;
            w->files_scratch[rec++] = (uint8_t)'\n';
        }
        off += l + 1u;
    }

    w->pending_len = 0u;
    for (uint32_t i = 0; i < WW_SET_CAP; i++) w->set_off[i] = UINT32_MAX;
    w->set_count = 0u;
    w->files_full = false;
    w->files_dirty = false;

    AcquireSRWLockExclusive(&w->mu);
    if (full) {
        memcpy(w->files_buf, "F\t\n", 3);
        w->files_len = 3u;
    } else if (rec > 0u) {
        if (w->files_len + rec > WW_FILES_TSV_CAP) {
            memcpy(w->files_buf, "F\t\n", 3);
            w->files_len = 3u;
        } else {
            memcpy(w->files_buf + w->files_len, w->files_scratch, rec);
            w->files_len += rec;
        }
    }
    bool have = w->files_len > 0u;
    ReleaseSRWLockExclusive(&w->mu);

    if (have && !atomic_exchange(&g_files_wake_pending, true)) {
        ww_post_menu(w->host, SWITCHBLADE_MENU_FILES_CHANGED);
    }
}

// ============================================================================
// Roots + overlapped ReadDirectoryChangesW
// ============================================================================
static void ww_root_close(WinRoot *r) {
    if (r->dir != INVALID_HANDLE_VALUE) CloseHandle(r->dir);
    r->dir = INVALID_HANDLE_VALUE;
    r->listening = false;
}

static void ww_root_arm(WinRoot *r) {
    if (r->dir == INVALID_HANDLE_VALUE || r->listening) return;
    memset(&r->ov, 0, sizeof(r->ov));
    DWORD bytes = 0u;
    if (!ReadDirectoryChangesW(r->dir, r->buf, r->buf_bytes, r->recursive ? TRUE : FALSE,
                               WW_NOTIFY_FILTER, &bytes, &r->ov, NULL)) {
        if (GetLastError() != ERROR_IO_PENDING) {
            r->dead = true;
            ww_root_close(r);
            return;
        }
    }
    r->listening = true;
    r->dead = false;
}

static bool ww_root_open(WinWatch *w, WinRoot *r) {
    if (r->dir != INVALID_HANDLE_VALUE) return true;
    DWORD attrs = GetFileAttributesW(r->wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        r->dead = true;
        return false;
    }
    HANDLE h = CreateFileW(r->wpath, FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        r->dead = true;
        return false;
    }
    if (CreateIoCompletionPort(h, w->iocp, r->key, 0u) == NULL) {
        CloseHandle(h);
        r->dead = true;
        return false;
    }
    r->dir = h;
    r->dead = false;
    ww_root_arm(r);
    if (!r->listening) {
        ww_root_close(r);
        r->dead = true;
        return false;
    }
    return true;
}

static bool ww_root_add(WinWatch *w, const wchar_t *wpath, const char *utf8, int kind, bool recursive) {
    if (!wpath || !wpath[0] || w->root_count >= WW_MAX_ROOTS) return false;
    for (int i = 0; i < w->root_count; i++) {
        if (w->roots[i].kind == kind && ww_paths_equal_ci(w->roots[i].wpath, wpath)) return false;
    }
    size_t wl = wcslen(wpath);
    wchar_t *wcopy = (wchar_t *)malloc((wl + 1u) * sizeof(wchar_t));
    if (!wcopy) return false;
    memcpy(wcopy, wpath, (wl + 1u) * sizeof(wchar_t));

    char path[WW_PATH_CAP];
    if (utf8 && utf8[0]) {
        if (!ww_copy_trim_path(path, sizeof(path), (const uint8_t *)utf8, (uint64_t)strlen(utf8))) {
            free(wcopy);
            return false;
        }
    } else {
        if (ww_wide_to_utf8(wpath, (int)wl, path, sizeof(path)) == 0u) {
            free(wcopy);
            return false;
        }
        ww_trim_in_place(path);
    }

    WinRoot *r = &w->roots[w->root_count];
    memset(r, 0, sizeof(*r));
    r->dir = INVALID_HANDLE_VALUE;
    r->wpath = wcopy;
    r->kind = kind;
    r->recursive = recursive;
    r->key = (ULONG_PTR)(WW_KEY_BASE + (unsigned)w->root_count);
    r->buf_bytes = (DWORD)WW_NOTIFY_BYTES;
    r->buf = (uint8_t *)malloc(WW_NOTIFY_BYTES);
    if (!r->buf) {
        free(wcopy);
        r->wpath = NULL;
        return false;
    }
    memcpy(r->path, path, strlen(path) + 1u);
    w->root_count++;
    return true;
}

static bool ww_root_add_known(WinWatch *w, const KNOWNFOLDERID *id, int kind, bool recursive) {
    PWSTR p = NULL;
    if (FAILED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, NULL, &p)) || !p) return false;
    bool ok = p[0] ? ww_root_add(w, p, NULL, kind, recursive) : false;
    CoTaskMemFree(p);
    return ok;
}

// Format a child root located under `profile` as "<trimmed profile_u8>/<rel with '/'>" so
// ww_join emits paths matching SearchIndex's own walk format (idx_rel_of / remove_path).
static bool ww_format_profile_child_u8(
    const wchar_t *profile, const char *profile_u8, const wchar_t *child, char *out, size_t cap
) {
    if (!profile || !profile_u8 || !profile_u8[0] || !child || !out || cap < 2u) return false;
    size_t pl = wcslen(profile);
    while (pl > 0u && (profile[pl - 1u] == L'\\' || profile[pl - 1u] == L'/')) pl--;
    if (pl == 0u) return false;
    size_t cl = wcslen(child);
    if (cl <= pl) return false;
    for (size_t i = 0; i < pl; i++) {
        wchar_t ca = profile[i] == L'/' ? L'\\' : (wchar_t)towlower(profile[i]);
        wchar_t cb = child[i] == L'/' ? L'\\' : (wchar_t)towlower(child[i]);
        if (ca != cb) return false;
    }
    if (child[pl] != L'\\' && child[pl] != L'/') return false;
    const wchar_t *rel = child + pl;
    while (*rel == L'\\' || *rel == L'/') rel++;
    size_t rwl = wcslen(rel);
    while (rwl > 0u && (rel[rwl - 1u] == L'\\' || rel[rwl - 1u] == L'/')) rwl--;
    if (rwl == 0u) return false;

    char rel_u8[WW_PATH_CAP];
    size_t rl = ww_wide_to_utf8(rel, (int)rwl, rel_u8, sizeof(rel_u8));
    if (rl == 0u) return false;
    for (size_t i = 0; i < rl; i++) {
        if (rel_u8[i] == '\\') rel_u8[i] = '/';
    }
    char base[WW_PATH_CAP];
    if (!ww_copy_trim_path(base, sizeof(base), (const uint8_t *)profile_u8, (uint64_t)strlen(profile_u8))) {
        return false;
    }
    return ww_join(out, cap, base, rel_u8);
}

static bool ww_root_add_profile_child(
    WinWatch *w, const wchar_t *profile, const char *profile_u8, const wchar_t *wpath, bool recursive
) {
    char child_u8[WW_PATH_CAP];
    const char *u8 = ww_format_profile_child_u8(profile, profile_u8, wpath, child_u8, sizeof(child_u8))
        ? child_u8 : NULL;
    return ww_root_add(w, wpath, u8, WW_KIND_FILES, recursive);
}

static int ww_scan_profile_children(WinWatch *w, const wchar_t *profile, const char *profile_u8, bool open_now) {
    int added = 0;
    size_t pl = wcslen(profile);
    while (pl > 0u && (profile[pl - 1u] == L'\\' || profile[pl - 1u] == L'/')) pl--;
    if (pl == 0u || pl + 3u >= WW_PATH_CAP) return 0;
    wchar_t pat[WW_PATH_CAP];
    memcpy(pat, profile, pl * sizeof(wchar_t));
    pat[pl] = L'\\';
    pat[pl + 1u] = L'*';
    pat[pl + 2u] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (w->root_count >= WW_MAX_ROOTS) break;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (ww_attrs_hidden_system(fd.dwFileAttributes)) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u &&
            ww_is_link_reparse_tag(fd.dwReserved0)) continue;
        char name_u8[WW_PATH_CAP];
        size_t nl = ww_wide_to_utf8(fd.cFileName, (int)wcslen(fd.cFileName), name_u8, sizeof(name_u8));
        if (nl == 0u || ww_excluded_dir(name_u8, nl)) continue;
        size_t cl = wcslen(fd.cFileName);
        if (pl + 1u + cl + 1u > WW_PATH_CAP) continue;
        wchar_t sub[WW_PATH_CAP];
        memcpy(sub, profile, pl * sizeof(wchar_t));
        sub[pl] = L'\\';
        memcpy(sub + pl + 1u, fd.cFileName, (cl + 1u) * sizeof(wchar_t));
        if (ww_root_add_profile_child(w, profile, profile_u8, sub, true)) {
            if (open_now && w->iocp) (void)ww_root_open(w, &w->roots[w->root_count - 1]);
            added++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return added;
}

static bool ww_watch_profile_child(WinWatch *w, const WinRoot *profile, const wchar_t *child, DWORD attrs) {
    if (!w || !profile || !child || !child[0]) return false;
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) return false;
    if (ww_attrs_hidden_system(attrs) || ww_is_link_reparse_path(child, attrs)) return false;
    for (int i = 0; i < w->root_count; i++) {
        WinRoot *cur = &w->roots[i];
        if (cur->kind == WW_KIND_FILES && ww_paths_equal_ci(cur->wpath, child)) {
            if (cur->dead && w->iocp) {
                ww_root_close(cur);
                cur->dead = false;
                (void)ww_root_open(w, cur);
            }
            return false;
        }
    }
    if (!ww_root_add_profile_child(w, profile->wpath, profile->path, child, true)) return false;
    if (w->iocp) (void)ww_root_open(w, &w->roots[w->root_count - 1]);
    return true;
}

static int ww_add_userprofile_base(WinWatch *w, const wchar_t *profile, const char *profile_u8) {
    // Watch resolved Known Folders (handles OneDrive Known Folder Move and redirected drives)
    // plus %USERPROFILE% non-recursively so constant AppData writes never wake the watcher thread.
    static const KNOWNFOLDERID *const kfs[] = {
        &FOLDERID_Desktop, &FOLDERID_Documents, &FOLDERID_Downloads,
        &FOLDERID_Pictures, &FOLDERID_Music,
    };
    int added = 0;
    for (size_t i = 0; i < sizeof(kfs) / sizeof(kfs[0]); i++) {
        PWSTR p = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(kfs[i], KF_FLAG_DONT_VERIFY, NULL, &p)) && p) {
            if (p[0] && ww_root_add_profile_child(w, profile, profile_u8, p, true)) added++;
            CoTaskMemFree(p);
        }
    }
    if (ww_root_add(w, profile, profile_u8, WW_KIND_FILES, false)) {
        w->roots[w->root_count - 1].profile_root = true;
    }
    return added;
}

static void ww_add_userprofile_children(
    WinWatch *w, const wchar_t *profile, const char *profile_u8, int base_added
) {
    int added = base_added + ww_scan_profile_children(w, profile, profile_u8, false);
    if (added == 0) {
        for (int i = 0; i < w->root_count; i++) {
            if (w->roots[i].kind == WW_KIND_FILES && ww_paths_equal_ci(w->roots[i].wpath, profile)) {
                w->roots[i].recursive = true;
                w->roots[i].profile_root = false;
                break;
            }
        }
    }
}

static void ww_roots_init(WinWatch *w) {
    bool got_common = ww_root_add_known(w, &FOLDERID_CommonPrograms, WW_KIND_APPS, true);
    bool got_user = ww_root_add_known(w, &FOLDERID_Programs, WW_KIND_APPS, true);
    (void)ww_root_add_known(w, &FOLDERID_CommonStartMenu, WW_KIND_APPS, false);
    (void)ww_root_add_known(w, &FOLDERID_StartMenu, WW_KIND_APPS, false);
    if (ww_root_add_known(w, &FOLDERID_Desktop, WW_KIND_APPS, false)) {
        w->roots[w->root_count - 1].desktop_apps = true;
    }
    if (ww_root_add_known(w, &FOLDERID_PublicDesktop, WW_KIND_APPS, false)) {
        w->roots[w->root_count - 1].desktop_apps = true;
    }

    const wchar_t *suffix = L"\\Microsoft\\Windows\\Start Menu\\Programs";
    if (!got_common) {
        wchar_t *common = ww_env_dir(L"ProgramData", suffix);
        if (!common) common = ww_env_dir(L"ALLUSERSPROFILE", suffix);
        if (common) {
            (void)ww_root_add(w, common, NULL, WW_KIND_APPS, true);
            free(common);
        }
    }
    if (!got_user) {
        wchar_t *user = ww_env_dir(L"APPDATA", suffix);
        if (user) {
            (void)ww_root_add(w, user, NULL, WW_KIND_APPS, true);
            free(user);
        }
    }

    // Reserve slots for Known Folders, %USERPROFILE%, and every explicit Included Folder
    // before scanning extra top-level profile subdirectories so a crowded home directory
    // can never starve user-configured Included Folders (#1330).
    int n_file_roots = w->has_custom_roots ? w->custom_root_count : (w->home[0] ? 1 : 0);
    wchar_t *up = n_file_roots > 0 ? ww_env_dir(L"USERPROFILE", L"") : NULL;
    int profile_idx = -1;
    int profile_base_added = 0;
    for (int i = 0; i < n_file_roots; i++) {
        const char *file_root = w->has_custom_roots ? w->custom_roots[i] : w->home;
        if (!file_root[0]) continue;
        wchar_t *wr = ww_utf8_to_wide((const uint8_t *)file_root, (uint64_t)strlen(file_root));
        if (!wr) continue;
        if (up && ww_paths_equal_ci(wr, up)) {
            if (profile_idx < 0) {
                profile_idx = i;
                profile_base_added = ww_add_userprofile_base(w, wr, file_root);
            }
        } else {
            const char *prof_u8 = profile_idx >= 0
                ? (w->has_custom_roots ? w->custom_roots[profile_idx] : w->home)
                : NULL;
            char child_u8[WW_PATH_CAP];
            const char *u8 = (up && prof_u8 &&
                              ww_format_profile_child_u8(up, prof_u8, wr, child_u8, sizeof(child_u8)))
                ? child_u8 : file_root;
            (void)ww_root_add(w, wr, u8, WW_KIND_FILES, true);
        }
        free(wr);
    }
    if (profile_idx >= 0) {
        const char *file_root = w->has_custom_roots ? w->custom_roots[profile_idx] : w->home;
        wchar_t *wr = ww_utf8_to_wide((const uint8_t *)file_root, (uint64_t)strlen(file_root));
        if (wr) {
            ww_add_userprofile_children(w, wr, file_root, profile_base_added);
            free(wr);
        }
    }
    free(up);
}

// ============================================================================
// Store/MSIX package registry watcher (RegNotifyChangeKeyValue -> IOCP)
// ============================================================================
static void CALLBACK ww_reg_wait_cb(PVOID param, BOOLEAN timed_out) {
    (void)timed_out;
    WinWatch *w = (WinWatch *)param;
    if (!w || atomic_load(&w->stopping) || !w->iocp) return;
    (void)PostQueuedCompletionStatus(w->iocp, 0u, (ULONG_PTR)WW_KEY_REG, NULL);
}

static void ww_reg_arm(WinWatch *w) {
    if (!w->reg_key || !w->reg_event) return;
    LONG rc = RegNotifyChangeKeyValue(
        w->reg_key, FALSE, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_THREAD_AGNOSTIC, w->reg_event, TRUE);
    if (rc == ERROR_INVALID_PARAMETER) {
        (void)RegNotifyChangeKeyValue(w->reg_key, FALSE, REG_NOTIFY_CHANGE_NAME, w->reg_event, TRUE);
    }
}

static void ww_reg_init(WinWatch *w) {
    static const wchar_t *k_pkg_key =
        L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\Repository\\Packages";
    if (RegOpenKeyExW(HKEY_CURRENT_USER, k_pkg_key, 0, KEY_NOTIFY, &w->reg_key) != ERROR_SUCCESS) {
        w->reg_key = NULL;
        return;
    }
    w->reg_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!w->reg_event) {
        RegCloseKey(w->reg_key);
        w->reg_key = NULL;
        return;
    }
    if (!RegisterWaitForSingleObject(&w->reg_wait, w->reg_event, ww_reg_wait_cb, w, INFINITE, WT_EXECUTEDEFAULT)) {
        CloseHandle(w->reg_event);
        w->reg_event = NULL;
        RegCloseKey(w->reg_key);
        w->reg_key = NULL;
        return;
    }
    ww_reg_arm(w);
}

// ============================================================================
// Live running-apps watcher (message-only RegisterShellHookWindow, 200 ms debounce)
// ============================================================================
static UINT g_shell_hook_msg = 0u;
#define WW_SHELL_TIMER_ID 1u
#define WW_SHELL_CLASS L"SwitchbladeWatchShellHook"

static LRESULT CALLBACK ww_shell_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return TRUE;
    }
    WinWatch *w = (WinWatch *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (g_shell_hook_msg != 0u && msg == g_shell_hook_msg) {
        if (wp == HSHELL_WINDOWCREATED || wp == HSHELL_WINDOWDESTROYED) {
            if (w && !atomic_load(&w->stopping)) {
                (void)SetTimer(hwnd, WW_SHELL_TIMER_ID, WW_RUNNING_DEBOUNCE_MS, NULL);
            }
        }
        return 0;
    }
    if (msg == WM_TIMER && wp == WW_SHELL_TIMER_ID) {
        (void)KillTimer(hwnd, WW_SHELL_TIMER_ID);
        if (w && !atomic_load(&w->stopping)) {
            ww_post_menu(w->host, SWITCHBLADE_MENU_RUNNING_APPS_CHANGED);
        }
        return 0;
    }
    if (msg == WM_CLOSE) {
        DestroyWindow(hwnd);
        return 0;
    }
    if (msg == WM_DESTROY) {
        (void)KillTimer(hwnd, WW_SHELL_TIMER_ID);
        (void)DeregisterShellHookWindow(hwnd);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI ww_shell_thread_fn(LPVOID arg) {
    WinWatch *w = (WinWatch *)arg;
    HINSTANCE hinst = GetModuleHandleW(NULL);
    if (g_shell_hook_msg == 0u) g_shell_hook_msg = RegisterWindowMessageW(L"SHELLHOOK");
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ww_shell_wndproc;
    wc.hInstance = hinst;
    wc.lpszClassName = WW_SHELL_CLASS;
    (void)RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, WW_SHELL_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, hinst, w);
    if (hwnd) {
        (void)RegisterShellHookWindow(hwnd);
        atomic_store(&w->shell_hwnd, (uintptr_t)hwnd);
    }
    if (w->shell_ready) SetEvent(w->shell_ready);
    if (!hwnd) return 0u;

    if (atomic_load(&w->stopping)) {
        DestroyWindow(hwnd);
        return 0u;
    }
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    atomic_store(&w->shell_hwnd, 0u);
    return 0u;
}

// Returns true when at least one missing root came back (the caller must rescan/flush).
static bool ww_retry_dead(WinWatch *w) {
    bool recovered = false;
    for (int i = 0; i < w->root_count; i++) {
        WinRoot *r = &w->roots[i];
        if (!r->dead) continue;
        ww_root_close(r);
        r->dead = false;
        if (ww_root_open(w, r)) {
            recovered = true;
            if (r->kind == WW_KIND_FILES) {
                w->files_full = true;
                w->files_dirty = true;
            } else {
                w->apps_dirty = true;
            }
        }
    }
    return recovered;
}

// ============================================================================
// FILE_NOTIFY_INFORMATION handling
// ============================================================================
static void ww_handle_entry(WinWatch *w, WinRoot *r, const wchar_t *name, DWORD name_chars) {
    if (name_chars == 0u || name_chars > 0x7fffu) return;
    char rel[WW_PATH_CAP];
    size_t rl = ww_wide_to_utf8(name, (int)name_chars, rel, sizeof(rel));
    if (rl == 0u) return;
    for (size_t i = 0; i < rl; i++) {
        if (rel[i] == '\\') rel[i] = '/';
    }
    if (r->kind == WW_KIND_APPS) {
        if (!r->desktop_apps || ww_is_desktop_app_entry_u8(rel, rl)) {
            w->apps_dirty = true;
        }
        return;
    }
    // Filter excluded names, dotfiles, bundles, and excessive depth before touching the disk.
    if (!ww_rel_allowed(rel, false)) return;
    bool drive_root = ww_is_drive_root_u8(r->path);
    if (drive_root && ww_is_drive_root_excluded_rel(rel, false)) return;
    char full[WW_PATH_CAP];
    if (!ww_join(full, sizeof(full), r->path, rel)) return;
    wchar_t *fw = ww_utf8_to_wide((const uint8_t *)full, (uint64_t)strlen(full));
    DWORD attrs = fw ? GetFileAttributesW(fw) : INVALID_FILE_ATTRIBUTES;
    bool is_dir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    if (is_dir && (!ww_rel_allowed(rel, true) || (drive_root && ww_is_drive_root_excluded_rel(rel, true)))) {
        free(fw);
        return;
    }
    // Queue the leaf even when it just became hidden: flush emits a tombstone.
    if (ww_rel_hidden_ancestor(r->path, rel)) {
        free(fw);
        return;
    }
    // %USERPROFILE% itself is watched non-recursively so AppData stays ignored; attach a recursive
    // watch when a new non-excluded top-level folder appears after launch.
    if (is_dir && r->profile_root && !r->recursive && fw && strchr(rel, '/') == NULL) {
        for (wchar_t *p = fw; *p; p++) {
            if (*p == L'/') *p = L'\\';
        }
        (void)ww_watch_profile_child(w, r, fw, attrs);
    }
    free(fw);
    ww_queue_path(w, full);
}

static void ww_mark_overflow(WinWatch *w, int kind) {
    if (kind == WW_KIND_APPS) {
        w->apps_dirty = true;
    } else {
        w->files_full = true;
        w->files_dirty = true;
    }
}

static void ww_mark_root_overflow(WinWatch *w, WinRoot *r) {
    ww_mark_overflow(w, r->kind);
    if (r->kind == WW_KIND_FILES && r->profile_root && !r->recursive) {
        (void)ww_scan_profile_children(w, r->wpath, r->path, true);
    }
}

static void ww_handle_buffer(WinWatch *w, WinRoot *r, DWORD bytes) {
    const size_t header = offsetof(FILE_NOTIFY_INFORMATION, FileName);
    if (bytes < header + sizeof(WCHAR)) {
        ww_mark_root_overflow(w, r);
        return;
    }
    uint8_t *base = r->buf;
    DWORD off = 0u;
    for (;;) {
        if ((size_t)off + header > (size_t)bytes) break;
        FILE_NOTIFY_INFORMATION *fni = (FILE_NOTIFY_INFORMATION *)(void *)(base + off);
        if ((size_t)fni->FileNameLength > (size_t)bytes - (size_t)off - header) break;
        ww_handle_entry(w, r, fni->FileName, fni->FileNameLength / sizeof(WCHAR));
        if (fni->NextEntryOffset == 0u) break;
        if (fni->NextEntryOffset > bytes - off) break;
        off += fni->NextEntryOffset;
    }
}

// ============================================================================
// Rescan, cancellation and the worker loop
// ============================================================================
static void ww_handle_rescan(WinWatch *w) {
    if (!atomic_exchange(&w->rescan, false)) return;
    bool discard = atomic_exchange(&w->rescan_discard, false);
    if (discard && w->cache[0]) {
        wchar_t *cw = ww_utf8_to_wide((const uint8_t *)w->cache, (uint64_t)strlen(w->cache));
        if (cw) {
            (void)DeleteFileW(cw);
            free(cw);
        }
    }
    (void)ww_retry_dead(w);
    ww_scan_apps(w);
}

static void ww_drain_cancelled(WinWatch *w) {
    bool any = false;
    for (int i = 0; i < w->root_count; i++) {
        WinRoot *r = &w->roots[i];
        if (r->listening && r->dir != INVALID_HANDLE_VALUE) {
            (void)CancelIoEx(r->dir, &r->ov);
            any = true;
        }
    }
    if (!any) return;
    uint64_t until = ww_mono_ms() + 2000u;
    while (ww_mono_ms() < until) {
        bool left = false;
        for (int i = 0; i < w->root_count; i++) {
            if (w->roots[i].listening) left = true;
        }
        if (!left) break;
        DWORD bytes = 0u;
        ULONG_PTR key = 0u;
        LPOVERLAPPED pov = NULL;
        BOOL ok = GetQueuedCompletionStatus(w->iocp, &bytes, &key, &pov, 50u);
        if (!ok && pov == NULL && GetLastError() != WAIT_TIMEOUT) break;
        if (pov != NULL && key >= (ULONG_PTR)WW_KEY_BASE) {
            int ix = (int)(key - (ULONG_PTR)WW_KEY_BASE);
            if (ix >= 0 && ix < w->root_count && pov == &w->roots[ix].ov) {
                w->roots[ix].listening = false;
            }
        }
    }
}

static DWORD WINAPI ww_thread(LPVOID arg) {
    WinWatch *w = (WinWatch *)arg;

    ww_roots_init(w);
    for (int i = 0; i < w->root_count; i++) (void)ww_root_open(w, &w->roots[i]);
    ww_reg_init(w);

    uint64_t retry_at = ww_mono_ms() + WW_RETRY_MS;
    uint64_t deadline = 0u;
    bool dirty = false;

    for (;;) {
        if (atomic_load(&w->stopping)) {
            ww_drain_cancelled(w);
            break;
        }

        uint64_t now = ww_mono_ms();
        DWORD timeout = INFINITE;
        if (dirty) {
            uint64_t wait = deadline > now ? deadline - now : 0u;
            if (wait > 0x7fffffffu) wait = 0x7fffffffu;
            timeout = (DWORD)wait;
        }
        bool missing = false;
        for (int i = 0; i < w->root_count; i++) {
            if (w->roots[i].dead) missing = true;
        }
        if (missing) {
            uint64_t wait = retry_at > now ? retry_at - now : 0u;
            if (wait > 0x7fffffffu) wait = 0x7fffffffu;
            if ((DWORD)wait < timeout) timeout = (DWORD)wait;
        }

        DWORD bytes = 0u;
        ULONG_PTR key = 0u;
        LPOVERLAPPED pov = NULL;
        BOOL ok = GetQueuedCompletionStatus(w->iocp, &bytes, &key, &pov, timeout);
        DWORD err = ok ? 0u : GetLastError();
        now = ww_mono_ms();

        if (ok) {
            if (key == (ULONG_PTR)WW_KEY_STOP) {
                ww_drain_cancelled(w);
                break;
            }
            if (key == (ULONG_PTR)WW_KEY_WAKE) {
                ww_handle_rescan(w);
                continue;
            }
            if (key == (ULONG_PTR)WW_KEY_REG) {
                w->apps_dirty = true;
                dirty = true;
                deadline = now + WW_DEBOUNCE_MS;
                if (!atomic_load(&w->stopping)) ww_reg_arm(w);
                continue;
            }
            if (pov != NULL && key >= (ULONG_PTR)WW_KEY_BASE) {
                int ix = (int)(key - (ULONG_PTR)WW_KEY_BASE);
                if (ix >= 0 && ix < w->root_count) {
                    WinRoot *r = &w->roots[ix];
                    if (pov == &r->ov) {
                        r->listening = false;
                        if (bytes > 0u) {
                            ww_handle_buffer(w, r, bytes);
                        } else {
                            ww_mark_root_overflow(w, r);
                        }
                        if (!atomic_load(&w->stopping)) ww_root_arm(r);
                        if (w->apps_dirty || w->files_dirty) {
                            dirty = true;
                            deadline = now + WW_DEBOUNCE_MS;
                        }
                    }
                }
            }
        } else if (pov != NULL && key >= (ULONG_PTR)WW_KEY_BASE) {
            int ix = (int)(key - (ULONG_PTR)WW_KEY_BASE);
            if (ix >= 0 && ix < w->root_count) {
                WinRoot *r = &w->roots[ix];
                if (pov == &r->ov) {
                    r->listening = false;
                    if (err == ERROR_OPERATION_ABORTED) {
                        // Cancellation (stop): nothing to report.
                    } else if (err == ERROR_NOTIFY_ENUM_DIR) {
                        // Buffer overflow: handle stays healthy, request a full rescan and re-arm.
                        ww_mark_root_overflow(w, r);
                        dirty = true;
                        deadline = now + WW_DEBOUNCE_MS;
                        if (!atomic_load(&w->stopping)) ww_root_arm(r);
                    } else {
                        // Deleted, denied, unsupported, or disconnected/unmounted drive (such as
                        // ERROR_NOT_READY, ERROR_DEVICE_NOT_CONNECTED, ERROR_NO_MEDIA_IN_DRIVE, or
                        // ERROR_NETNAME_DELETED): close and retry on WW_RETRY_MS instead of spinning.
                        ww_root_close(r);
                        r->dead = true;
                        if (retry_at <= now) retry_at = now + WW_RETRY_MS;
                        if (r->kind == WW_KIND_APPS) {
                            w->apps_dirty = true;
                            dirty = true;
                            deadline = now + WW_DEBOUNCE_MS;
                        }
                    }
                }
            }
        } else if (!ok && pov == NULL && err != WAIT_TIMEOUT) {
            ww_drain_cancelled(w);
            break;  // the completion port is gone; never spin
        }

        now = ww_mono_ms();
        bool any_dead = false;
        for (int i = 0; i < w->root_count; i++) {
            if (w->roots[i].dead) any_dead = true;
        }
        if (any_dead && now >= retry_at) {
            if (ww_retry_dead(w)) {
                dirty = true;
                deadline = ww_mono_ms() + WW_DEBOUNCE_MS;
            }
            retry_at = ww_mono_ms() + WW_RETRY_MS;
        }
        if (dirty && ww_mono_ms() >= deadline) {
            if (w->apps_dirty) {
                w->apps_dirty = false;
                ww_scan_apps(w);
            }
            if (w->files_dirty || w->files_full || w->pending_len > 0u) ww_flush_files(w);
            dirty = false;
        }
    }

    atomic_store(&w->running, false);
    return 0u;
}

// ============================================================================
// Lifecycle
// ============================================================================
static void ww_free(WinWatch *w) {
    if (w->reg_wait) (void)UnregisterWaitEx(w->reg_wait, INVALID_HANDLE_VALUE);
    if (w->reg_key) RegCloseKey(w->reg_key);
    if (w->reg_event) CloseHandle(w->reg_event);
    for (int i = 0; i < w->root_count; i++) {
        ww_root_close(&w->roots[i]);
        free(w->roots[i].wpath);
        free(w->roots[i].buf);
    }
    if (w->shell_thread) CloseHandle(w->shell_thread);
    if (w->shell_ready) CloseHandle(w->shell_ready);
    if (w->thread) CloseHandle(w->thread);
    if (w->iocp) CloseHandle(w->iocp);
    free(w->apps_buf);
    free(w->files_buf);
    free(w->apps_scratch);
    free(w->files_scratch);
    free(w->pending);
    free(w);
}

static uint64_t ww_shutdown(WinWatch *w) {
    atomic_store(&w->stopping, true);
    if (w->shell_thread) {
        if (w->shell_ready) (void)WaitForSingleObject(w->shell_ready, 2000u);
        HWND sh = (HWND)atomic_load(&w->shell_hwnd);
        if (sh) (void)PostMessageW(sh, WM_CLOSE, 0, 0);
        else if (w->shell_tid) (void)PostThreadMessageW(w->shell_tid, WM_QUIT, 0, 0);
        if (WaitForSingleObject(w->shell_thread, 5000u) != WAIT_OBJECT_0) return 1u;
    }
    if (w->iocp) (void)PostQueuedCompletionStatus(w->iocp, 0u, (ULONG_PTR)WW_KEY_STOP, NULL);
    if (w->thread) {
        DWORD wr = WaitForSingleObject(w->thread, 15000u);
        if (wr != WAIT_OBJECT_0) {
            // The worker is still inside a kernel call; keep every allocation alive so it can
            // never touch freed memory. Leaking beats a use-after-free.
            return 1u;
        }
    }
    if (w->reg_wait) {
        (void)UnregisterWaitEx(w->reg_wait, INVALID_HANDLE_VALUE);
        w->reg_wait = NULL;
    }
    atomic_store(&w->running, false);
    bool pending_io = false;
    for (int i = 0; i < w->root_count; i++) {
        if (w->roots[i].listening) {
            if (w->roots[i].dir != INVALID_HANDLE_VALUE) {
                (void)CancelIoEx(w->roots[i].dir, &w->roots[i].ov);
            }
            pending_io = true;
        }
    }
    if (pending_io) {
        // A ReadDirectoryChangesW request is still pending after cancellation; keep WinWatch
        // (including each root's OVERLAPPED and buffer) alive so the kernel cannot write to
        // freed memory.
        if (w->thread) {
            CloseHandle(w->thread);
            w->thread = NULL;
        }
        return 1u;
    }
    ww_free(w);
    return 1u;
}

uint64_t switchblade_mac_watch_start(
    uint64_t host,
    const uint8_t *home, uint64_t home_len,
    const uint8_t *custom_root, uint64_t root_len,
    const uint8_t *cache_path, uint64_t cache_len
) {
    ww_export_known_folders_once();
    if (host == 0u) return 0u;

    AcquireSRWLockExclusive(&g_life_mu);
    if (g_watch) {
        if (atomic_load(&g_watch->running)) {
            ReleaseSRWLockExclusive(&g_life_mu);
            return 1u;
        }
        WinWatch *dead = g_watch;
        g_watch = NULL;
        (void)ww_shutdown(dead);
    }

    WinWatch *w = (WinWatch *)calloc(1u, sizeof(WinWatch));
    if (!w) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    InitializeSRWLock(&w->mu);
    atomic_init(&w->running, false);
    atomic_init(&w->stopping, false);
    atomic_init(&w->rescan, false);
    atomic_init(&w->rescan_discard, false);
    atomic_init(&w->shell_hwnd, 0u);
    for (uint32_t i = 0; i < WW_SET_CAP; i++) w->set_off[i] = UINT32_MAX;
    w->host = host;
    if (home && home_len > 0u) (void)ww_copy_trim_path(w->home, sizeof(w->home), home, home_len);
    if (custom_root && root_len > 0u) {
        w->has_custom_roots = true;
        for (uint64_t off = 0u; off < root_len && w->custom_root_count < WW_MAX_CUSTOM_ROOTS; ) {
            const uint8_t *nul = (const uint8_t *)memchr(custom_root + off, 0, (size_t)(root_len - off));
            uint64_t slen = nul ? (uint64_t)(nul - (custom_root + off)) : (root_len - off);
            if (slen > 0u && ww_copy_trim_path(w->custom_roots[w->custom_root_count], WW_PATH_CAP, custom_root + off, slen)) {
                w->custom_root_count++;
            }
            off += slen + (nul ? 1u : 0u);
        }
    }
    if (cache_path && cache_len > 0u) (void)ww_copy_trim_path(w->cache, sizeof(w->cache), cache_path, cache_len);

    w->apps_buf = (uint8_t *)malloc(WW_APPS_TSV_CAP);
    w->files_buf = (uint8_t *)malloc(WW_FILES_TSV_CAP);
    w->apps_scratch = (uint8_t *)malloc(WW_APPS_TSV_CAP);
    w->files_scratch = (uint8_t *)malloc(WW_FILES_TSV_CAP);
    w->pending = (uint8_t *)malloc(WW_PENDING_CAP);
    w->iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0u, 1u);
    if (!w->apps_buf || !w->files_buf || !w->apps_scratch || !w->files_scratch ||
        !w->pending || !w->iocp) {
        ww_free(w);
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }

    atomic_store(&w->running, true);
    w->thread = CreateThread(NULL, 0u, ww_thread, w, 0u, NULL);
    if (!w->thread) {
        atomic_store(&w->running, false);
        ww_free(w);
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    w->shell_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (w->shell_ready) {
        w->shell_thread = CreateThread(NULL, 0u, ww_shell_thread_fn, w, 0u, &w->shell_tid);
    }
    g_watch = w;
    ReleaseSRWLockExclusive(&g_life_mu);
    return 1u;
}

uint64_t switchblade_mac_watch_stop(uint64_t host) {
    (void)host;
    AcquireSRWLockExclusive(&g_life_mu);
    WinWatch *w = g_watch;
    if (!w) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    g_watch = NULL;
    ReleaseSRWLockExclusive(&g_life_mu);
    return ww_shutdown(w);
}

uint64_t switchblade_mac_apps_request_rescan(uint64_t host, uint64_t discard_cache) {
    if (host == 0u) return 0u;
    AcquireSRWLockExclusive(&g_life_mu);
    WinWatch *w = g_watch;
    if (!w || !atomic_load(&w->running)) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    atomic_store(&w->rescan_discard, discard_cache != 0u);
    atomic_store(&w->rescan, true);
    if (w->iocp) (void)PostQueuedCompletionStatus(w->iocp, 0u, (ULONG_PTR)WW_KEY_WAKE, NULL);
    ReleaseSRWLockExclusive(&g_life_mu);
    return 1u;
}

static size_t ww_copy_records(uint8_t *dst, size_t dst_cap, uint8_t *src, size_t *src_len) {
    size_t n = *src_len;
    if (n == 0u) return 0u;
    if (n > dst_cap) {
        size_t cut = dst_cap;
        while (cut > 0u && src[cut - 1u] != (uint8_t)'\n') cut--;
        if (cut == 0u) return 0u;
        n = cut;
    }
    memcpy(dst, src, n);
    if (n < *src_len) {
        memmove(src, src + n, *src_len - n);
        *src_len -= n;
    } else {
        *src_len = 0u;
    }
    return n;
}

uint64_t switchblade_mac_watch_drain_apps(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    AcquireSRWLockExclusive(&g_life_mu);
    WinWatch *w = g_watch;
    if (!w) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    // Clear the coalesced wake latch before reading: a scan that publishes afterwards posts again.
    atomic_store(&g_apps_wake_pending, false);
    AcquireSRWLockExclusive(&w->mu);
    size_t out = ww_copy_records(buf, (size_t)cap, w->apps_buf, &w->apps_len);
    ReleaseSRWLockExclusive(&w->mu);
    ReleaseSRWLockExclusive(&g_life_mu);
    return (uint64_t)out;
}

// Evict cached icon-atlas tiles and async thumbnails for drained file-delta rows on the main
// thread (after releasing watcher locks) so overwritten images refresh while untouched ones stay.
static void ww_evict_drained_file_icons(uint64_t host, const uint8_t *buf, size_t len) {
    if (host == 0u || !buf || len == 0u) return;
    size_t off = 0u;
    while (off < len) {
        const uint8_t *nl = (const uint8_t *)memchr(buf + off, '\n', len - off);
        size_t line_len = nl ? (size_t)(nl - (buf + off)) : (len - off);
        const uint8_t *line = buf + off;
        if (line_len >= 2u && line[1] == (uint8_t)'\t') {
            if (line[0] == (uint8_t)'F') {
                (void)blood_ui_evict_icon(host, NULL, 0u);
                (void)switchblade_mac_evict_thumb(host, NULL, 0u);
                return;
            }
            if ((line[0] == (uint8_t)'U' || line[0] == (uint8_t)'D') && line_len > 2u) {
                const uint8_t *path = line + 2u;
                uint64_t plen = (uint64_t)(line_len - 2u);
                (void)blood_ui_evict_icon(host, path, plen);
                (void)switchblade_mac_evict_thumb(host, path, plen);
            }
        }
        off += line_len + (nl ? 1u : 0u);
    }
}

uint64_t switchblade_mac_watch_drain_files(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    AcquireSRWLockExclusive(&g_life_mu);
    WinWatch *w = g_watch;
    if (!w) {
        ReleaseSRWLockExclusive(&g_life_mu);
        return 0u;
    }
    atomic_store(&g_files_wake_pending, false);
    AcquireSRWLockExclusive(&w->mu);
    size_t out = ww_copy_records(buf, (size_t)cap, w->files_buf, &w->files_len);
    ReleaseSRWLockExclusive(&w->mu);
    ReleaseSRWLockExclusive(&g_life_mu);
    ww_evict_drained_file_icons(host, buf, out);
    return (uint64_t)out;
}

#ifdef WATCH_WIN_TEST_HOOKS
size_t ww_test_apps_tsv_cap(void) { return (size_t)WW_APPS_TSV_CAP; }
bool ww_test_excluded_dir(const char *s) { return s ? ww_excluded_dir(s, strlen(s)) : true; }
bool ww_test_rel_allowed(const char *rel, bool is_dir) { return rel ? ww_rel_allowed(rel, is_dir) : false; }
bool ww_test_is_link_reparse_tag(DWORD tag) { return ww_is_link_reparse_tag(tag); }
bool ww_test_paths_equal_ci(const wchar_t *a, const wchar_t *b) { return ww_paths_equal_ci(a, b); }
bool ww_test_format_profile_child_u8(const wchar_t *profile, const char *profile_u8,
                                     const wchar_t *child, char *out, size_t cap) {
    return ww_format_profile_child_u8(profile, profile_u8, child, out, cap);
}
void ww_test_mark_overflow(int kind, bool *apps_dirty, bool *files_dirty, bool *files_full) {
    WinWatch *w = (WinWatch *)calloc(1u, sizeof(WinWatch));
    if (!w) return;
    ww_mark_overflow(w, kind);
    if (apps_dirty) *apps_dirty = w->apps_dirty;
    if (files_dirty) *files_dirty = w->files_dirty;
    if (files_full) *files_full = w->files_full;
    free(w);
}
bool ww_test_path_matches_disk_case(const wchar_t *wpath, size_t segs) {
    if (!wpath) return false;
    size_t n = wcslen(wpath);
    wchar_t *copy = (wchar_t *)malloc((n + 1u) * sizeof(wchar_t));
    if (!copy) return false;
    memcpy(copy, wpath, (n + 1u) * sizeof(wchar_t));
    bool ok = ww_path_matches_disk_with(copy, segs, ww_find_leaf_cb, NULL);
    free(copy);
    return ok;
}
int ww_test_max_roots(void) { return WW_MAX_ROOTS; }
int ww_test_max_custom_roots(void) { return WW_MAX_CUSTOM_ROOTS; }
void ww_test_evict_drained_file_icons(uint64_t host, const uint8_t *buf, size_t len) {
    ww_evict_drained_file_icons(host, buf, len);
}
bool ww_test_profile_child_entry(const wchar_t *profile, const char *profile_u8,
                                 const wchar_t *child_name, int *out_added, bool *out_recursive) {
    WinWatch *w = (WinWatch *)calloc(1u, sizeof(WinWatch));
    if (!w) return false;
    for (uint32_t i = 0; i < WW_SET_CAP; i++) w->set_off[i] = UINT32_MAX;
    w->pending = (uint8_t *)malloc(WW_PENDING_CAP);
    if (!w->pending) { free(w); return false; }
    bool ok = ww_root_add(w, profile, profile_u8, WW_KIND_FILES, false);
    if (ok) {
        w->roots[0].profile_root = true;
        ww_handle_entry(w, &w->roots[0], child_name, (DWORD)wcslen(child_name));
        // Duplicate notification must not add a second root.
        ww_handle_entry(w, &w->roots[0], child_name, (DWORD)wcslen(child_name));
        if (out_added) *out_added = w->root_count - 1;
        if (out_recursive) *out_recursive = (w->root_count > 1) && w->roots[1].recursive;
    }
    ww_free(w);
    return ok;
}
#endif
