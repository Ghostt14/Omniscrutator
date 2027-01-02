// Native Windows Contacts source: the Windows Contacts folder (known folder FOLDERID_Contacts)
// with its .vcf vCards and .contact XML cards, read into the same lossless TSV feed the macOS
// CNContactStore slice emits. No UI automation and no clicks: local files only, with an honest
// "unsupported" status when the folder is absent.
//
// WinRT ContactManager needs package identity and a contacts capability this unpackaged app cannot
// hold, and Outlook COM automation launches (or attaches to) the mail client and can block on a
// profile prompt, so neither is read here. Outlook users can still put exported vCards in the
// Windows Contacts folder.
//
// ABI parity: symbol names stay switchblade_mac_* on every OS (libs/switchblade_host/mac/
// switchblade_abi.h). Enumeration runs on a worker thread and publishes through an SRWLOCK-guarded
// last-wins slot with a non-destructive, row-aligned read, mirroring G2TsvSlot from the macOS shim.
//
// For hermetic tests only, SWITCHBLADE_CONTACTS_DIR may point the reader at a synthetic folder.

#define WIN32_LEAN_AND_MEAN 1
#define _WIN32_WINNT 0x0A00
#define _CRT_SECURE_NO_WARNINGS 1
#include <windows.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <process.h>
#include <shlobj.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#include "switchblade_abi.h"
#include "contacts_win_core.h"

// os_win.c owns the single weak reference to the Windows UI shell's event inbox.
extern void switchblade_win_post_menu(uint64_t host, int32_t code);

static char *sb_utf8_from_wide(const wchar_t *w) {
    if (!w) return NULL;
    int n = (int)wcslen(w);
    if (n <= 0) return NULL;
    int need = WideCharToMultiByte(CP_UTF8, 0, w, n, NULL, 0, NULL, NULL);
    if (need <= 0) return NULL;
    char *out = (char *)malloc((size_t)need + 1u);
    if (!out) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, n, out, need, NULL, NULL) != need) {
        free(out);
        return NULL;
    }
    out[need] = 0;
    return out;
}

// ---------------------------------------------------------------------------------------------
// File reading (UTF-8, UTF-16 BOM, or the active ANSI code page as a fallback)
// ---------------------------------------------------------------------------------------------

#define SB_CONTACTS_READ_ALL_MAX (8 * 1024 * 1024)

static char *sb_read_text_handle(HANDLE f, size_t n, size_t *out_len) {
    if (out_len) *out_len = 0u;
    char *raw = (char *)malloc(n + 2u);
    if (!raw) return NULL;
    size_t got = 0u;
    while (got < n) {
        DWORD chunk = 0;
        DWORD want = (DWORD)((n - got > 0x40000000u) ? 0x40000000u : (n - got));
        if (!ReadFile(f, raw + got, want, &chunk, NULL) || chunk == 0u) break;
        got += chunk;
    }
    raw[got] = 0;
    raw[got + 1u] = 0;

    // UTF-16LE/BE BOM -> UTF-8.
    if (got >= 2u && (((unsigned char)raw[0] == 0xFFu && (unsigned char)raw[1] == 0xFEu) ||
                      ((unsigned char)raw[0] == 0xFEu && (unsigned char)raw[1] == 0xFFu))) {
        bool big_endian = (unsigned char)raw[0] == 0xFEu;
        size_t units = (got - 2u) / 2u;
        wchar_t *w = (wchar_t *)malloc((units + 1u) * sizeof(wchar_t));
        if (!w) {
            free(raw);
            return NULL;
        }
        memcpy(w, raw + 2u, units * sizeof(wchar_t));
        if (big_endian) {
            for (size_t i = 0u; i < units; i++) {
                wchar_t c = w[i];
                w[i] = (wchar_t)((c >> 8) | (c << 8));
            }
        }
        w[units] = 0;
        char *u = sb_utf8_from_wide(w);
        free(w);
        free(raw);
        if (!u) return NULL;
        if (out_len) *out_len = strlen(u);
        return u;
    }

    size_t off = 0u;
    if (got >= 3u && (unsigned char)raw[0] == 0xEFu && (unsigned char)raw[1] == 0xBBu && (unsigned char)raw[2] == 0xBFu) off = 3u;
    char *text = (char *)malloc(got - off + 1u);
    if (!text) {
        free(raw);
        return NULL;
    }
    memcpy(text, raw + off, got - off);
    text[got - off] = 0;
    free(raw);

    // Validate UTF-8; fall back to the active code page for older ANSI vCards.
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0)) {
        int wn = MultiByteToWideChar(CP_ACP, 0, text, -1, NULL, 0);
        if (wn > 0) {
            wchar_t *w = (wchar_t *)malloc((size_t)wn * sizeof(wchar_t));
            if (w && MultiByteToWideChar(CP_ACP, 0, text, -1, w, wn) == wn) {
                char *u = sb_utf8_from_wide(w);
                if (u) {
                    free(text);
                    free(w);
                    if (out_len) *out_len = strlen(u);
                    return u;
                }
            }
            free(w);
        }
    }
    if (out_len) *out_len = strlen(text);
    return text;
}

static char *sb_read_text_file(const wchar_t *path, size_t *out_len) {
    if (out_len) *out_len = 0u;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(f, &size) || size.QuadPart <= 0 || size.QuadPart > SB_CONTACTS_READ_ALL_MAX) {
        CloseHandle(f);
        return NULL;
    }
    char *text = sb_read_text_handle(f, (size_t)size.QuadPart, out_len);
    CloseHandle(f);
    return text;
}

static size_t sb_win_read_cb(void *ctx, char *buf, size_t cap) {
    HANDLE f = (HANDLE)ctx;
    DWORD want = (DWORD)(cap > 0x40000000u ? 0x40000000u : cap);
    DWORD got = 0u;
    if (!ReadFile(f, buf, want, &got, NULL)) return 0u;
    return (size_t)got;
}

static void sb_parse_vcard_file(const wchar_t *path, const char *open_path, SbOut *out) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(f, &size) || size.QuadPart <= 0) {
        CloseHandle(f);
        return;
    }
    if (size.QuadPart <= SB_CONTACTS_READ_ALL_MAX) {
        size_t text_len = 0u;
        char *text = sb_read_text_handle(f, (size_t)size.QuadPart, &text_len);
        CloseHandle(f);
        if (text && text_len > 0u) sb_vcard_parse(text, open_path, out);
        free(text);
        return;
    }
    // Stream large vCard exports (such as multi-card files with embedded photos) in bounded chunks.
    sb_vcard_parse_stream(sb_win_read_cb, f, open_path, out);
    CloseHandle(f);
}

// ---------------------------------------------------------------------------------------------
// Contacts folder enumeration
// ---------------------------------------------------------------------------------------------

typedef struct {
    wchar_t **paths;
    size_t    n;
    size_t    cap;
} SbPaths;

static void sb_paths_free(SbPaths *v) {
    if (!v) return;
    for (size_t i = 0u; i < v->n; i++) free(v->paths[i]);
    free(v->paths);
    v->paths = NULL;
    v->n = 0u;
    v->cap = 0u;
}

static bool sb_paths_push(SbPaths *v, const wchar_t *path) {
    if (v->n == v->cap) {
        size_t cap = v->cap ? v->cap * 2u : 32u;
        wchar_t **p = (wchar_t **)realloc(v->paths, cap * sizeof(wchar_t *));
        if (!p) return false;
        v->paths = p;
        v->cap = cap;
    }
    size_t n = wcslen(path);
    wchar_t *copy = (wchar_t *)malloc((n + 1u) * sizeof(wchar_t));
    if (!copy) return false;
    memcpy(copy, path, (n + 1u) * sizeof(wchar_t));
    v->paths[v->n++] = copy;
    return true;
}

static bool sb_is_vcard_path(const wchar_t *name) {
    size_t n = wcslen(name);
    return n > 4u && _wcsicmp(name + n - 4u, L".vcf") == 0;
}

static bool sb_is_contact_path(const wchar_t *name) {
    size_t n = wcslen(name);
    return n > 8u && _wcsicmp(name + n - 8u, L".contact") == 0;
}

static int __cdecl sb_path_cmp(const void *a, const void *b) {
    return _wcsicmp(*(const wchar_t *const *)a, *(const wchar_t *const *)b);
}

static bool sb_contacts_dir(wchar_t *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = 0;
    const wchar_t *override = _wgetenv(L"SWITCHBLADE_CONTACTS_DIR");
    if (override && override[0]) {
        if (wcslen(override) >= cap) return false;
        wcscpy(out, override);
        return true;
    }
    PWSTR known = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Contacts, KF_FLAG_DEFAULT, NULL, &known)) && known) {
        bool ok = wcslen(known) < cap;
        if (ok) wcscpy(out, known);
        CoTaskMemFree(known);
        if (ok) return true;
    }
    wchar_t profile[SB_CONTACTS_PATH_MAX];
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, (DWORD)(sizeof(profile) / sizeof(profile[0])));
    if (n > 0u && n < (DWORD)(sizeof(profile) / sizeof(profile[0]))) {
        if (swprintf(out, cap, L"%ls\\Contacts", profile) < 0) out[0] = 0;
        return out[0] != 0;
    }
    return false;
}

static bool sb_enum_contacts(const wchar_t *dir, SbPaths *paths, bool *truncated) {
    if (truncated) *truncated = false;
    wchar_t pattern[SB_CONTACTS_PATH_MAX];
    if (swprintf(pattern, SB_CONTACTS_PATH_MAX, L"%ls\\*", dir) < 0) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (!sb_is_vcard_path(fd.cFileName) && !sb_is_contact_path(fd.cFileName)) continue;
        if (paths->n >= SB_CONTACTS_MAX_FILES) {
            if (truncated) *truncated = true;
            break;
        }
        wchar_t full[SB_CONTACTS_PATH_MAX];
        if (swprintf(full, SB_CONTACTS_PATH_MAX, L"%ls\\%ls", dir, fd.cFileName) < 0) continue;
        if (!sb_paths_push(paths, full)) {
            if (truncated) *truncated = true;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (paths->n > 1u) qsort(paths->paths, paths->n, sizeof(wchar_t *), sb_path_cmp);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Last-wins slot + worker
// ---------------------------------------------------------------------------------------------

static SRWLOCK g_contacts_lock = SRWLOCK_INIT;
static char   *g_contacts_buf = NULL;
static size_t  g_contacts_len = 0u;
static volatile LONG g_contacts_busy = 0;

static size_t sb_utf8_floor(const char *bytes, size_t len, size_t max_len) {
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0u && (((unsigned char)bytes[n]) & 0xC0u) == 0x80u) n--;
    return n;
}

static size_t sb_utf8_floor_rows(const char *bytes, size_t len, size_t max_len) {
    size_t n = sb_utf8_floor(bytes, len, max_len);
    if (n < len) {
        size_t nl = n;
        while (nl > 0u && bytes[nl - 1u] != '\n') nl--;
        if (nl > 0u) n = nl;
    }
    return n;
}

static void sb_contacts_store(const char *payload, size_t len) {
    if (!payload || len == 0u || len >= SB_CONTACTS_MAX_BYTES) return;
    char *copy = (char *)malloc(len + 1u);
    if (!copy) return;
    memcpy(copy, payload, len);
    copy[len] = 0;
    AcquireSRWLockExclusive(&g_contacts_lock);
    char *old = g_contacts_buf;
    g_contacts_buf = copy;
    g_contacts_len = len;
    ReleaseSRWLockExclusive(&g_contacts_lock);
    free(old);
}

static unsigned __stdcall sb_contacts_thread(void *arg) {
    uint64_t host = (uint64_t)(uintptr_t)arg;
    SbOut out;
    sb_out_init(&out);

    wchar_t dir[SB_CONTACTS_PATH_MAX];
    bool known = sb_contacts_dir(dir, sizeof(dir) / sizeof(dir[0]));
    bool have_dir = false;
    bool denied = false;
    if (known) {
        DWORD attrs = GetFileAttributesW(dir);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            have_dir = true;
        }
    }
    if (!have_dir) {
        sb_out_cstr(&out, "STATUS\tunsupported\n");
    } else {
        SbPaths paths = {0};
        bool files_truncated = false;
        if (!sb_enum_contacts(dir, &paths, &files_truncated)) {
            denied = (GetLastError() == ERROR_ACCESS_DENIED);
            if (!denied) {
                sb_out_cstr(&out, "STATUS\tunsupported\n");
            }
        }
        if (!denied && !out.overflow && out.n == 0u) {
            sb_out_cstr(&out, "STATUS\tok\n");
            for (size_t i = 0u; i < paths.n && !out.overflow && !out.truncated; i++) {
                char *open_path = sb_utf8_from_wide(paths.paths[i]);
                if (!open_path) continue;
                if (sb_is_contact_path(paths.paths[i])) {
                    size_t text_len = 0u;
                    char *text = sb_read_text_file(paths.paths[i], &text_len);
                    if (text && text_len > 0u) sb_contact_from_xml(text, open_path, &out);
                    free(text);
                } else {
                    sb_parse_vcard_file(paths.paths[i], open_path, &out);
                }
                free(open_path);
            }
            if (files_truncated) out.truncated = true;
            sb_out_mark_truncated(&out);
        }
        if (denied) {
            out.n = 0u;
            if (out.p) out.p[0] = 0;
            out.overflow = false;
            out.truncated = false;
            sb_out_cstr(&out, "STATUS\tdenied\n");
        }
        sb_paths_free(&paths);
    }

    if (!out.p) sb_out_cstr(&out, "STATUS\tunsupported\n");
    if (out.p && out.n > 0u) sb_contacts_store(out.p, out.n);
    free(out.p);
    InterlockedExchange(&g_contacts_busy, 0);
    switchblade_win_post_menu(host, SWITCHBLADE_MENU_CONTACTS_READY);
    return 0u;
}

uint64_t switchblade_mac_contacts_request(uint64_t host, uint64_t ask_perm) {
    (void)ask_perm;
    if (InterlockedCompareExchange(&g_contacts_busy, 1, 0) != 0) return 1u;
    uintptr_t th = _beginthreadex(NULL, 0u, sb_contacts_thread, (void *)(uintptr_t)host, 0u, NULL);
    if (!th) {
        InterlockedExchange(&g_contacts_busy, 0);
        return 0u;
    }
    CloseHandle((HANDLE)th);
    return 1u;
}

uint64_t switchblade_mac_contacts_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    uint64_t got = 0u;
    AcquireSRWLockShared(&g_contacts_lock);
    if (g_contacts_buf && g_contacts_len > 0u) {
        size_t n = sb_utf8_floor_rows(g_contacts_buf, g_contacts_len, (size_t)cap);
        if (n > 0u) {
            memcpy(buf, g_contacts_buf, n);
            got = (uint64_t)n;
        }
    }
    ReleaseSRWLockShared(&g_contacts_lock);
    return got;
}

// The Windows "Contacts settings" action opens the real Contacts known folder, which is where this
// slice reads vCards and contact cards from (and follows a redirected library).
uint64_t switchblade_mac_open_contacts_settings(void) {
    static const wchar_t uri[] = L"shell:Contacts";
    HINSTANCE rc = ShellExecuteW(NULL, L"open", uri, NULL, NULL, SW_SHOWNORMAL);
    return ((INT_PTR)rc > 32) ? 1u : 0u;
}
