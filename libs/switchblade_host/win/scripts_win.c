// libs: kernel32.lib user32.lib advapi32.lib shell32.lib ws2_32.lib gdi32.lib winhttp.lib
//
// Windows implementation of the Switchblade DesktopHost "scripts / extensions / control socket /
// system commands / color picker" slice. Mirrors libs/gui2/linux/os_linux_scripts.c:
//   - script scan + async 15 s watchdog runner + TSV result ring (SWITCHBLADE_MENU_SCRIPT_DONE)
//   - Tier 0 extension manifest / exec resolution / direct-argv async runner
//   - AF_UNIX control socket (ctl_start / take / reply / stop / call) with the same request framing
//   - system_command (keep awake, Explorer hidden files, mic mute, eject/dismiss no-ops + Windows extras)
//   - screen pixel color picker (GDI)
//   - image and region OCR live in ocr_win.c (Windows.Media.Ocr)
// Text crosses the ABI as UTF-8 and is converted to UTF-16 at the Win32 boundary.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <aclapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <exdisp.h>
#include <servprov.h>
#include <winioctl.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <objbase.h>
#include <oleauto.h>
#include <winhttp.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#include "ctl_framing.h"
#include "switchblade_abi.h"
#include "scripts_win_core.h"

// libs/ui/win/shell_win.c exports the event queue; kept as a plain extern so this slice stays
// linkable in a standalone harness. A weak host->HWND hook lets us refuse work in headless mode
// exactly like the Linux/macOS shims without hard-coupling to the renderer.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern void *ui_win_hwnd_for_host(uint64_t host) __attribute__((weak));

#define WB_SCRIPT_OUT_MAX      (32u * 1024u)
#define WB_SCRIPT_TIMEOUT_MS   15000u
#define WB_EXT_NET_TIMEOUT_MS  120000u
#define WB_SCRIPT_DETACHED_BIT  512u
#define WB_SCRIPT_ARGV_NUL_BIT  2048u
#define WB_SCRIPT_TRUNCATED_BIT 4096u
#define WB_SCRIPT_MAX_ARGS     3
#define WB_SCRIPT_RING_CAP     16
#define WB_SCRIPT_PATH_MAX     1024u
#define WB_EXT_PATH_MAX        4096u
#define WB_ENV_MAX             (64u * 1024u)
#define WB_STDIN_MAX           (256u * 1024u)
#define WB_EXT_MANIFEST_MAX    (256u * 1024u)
#define WB_EXT_MAX_ARGS        64
#define WB_CTL_SLOTS           16

// switchblade_mac_system_command ops 1..7 mirror SWITCHBLADE_SYS_OP_*; the Windows build also
// accepts these app-command extensions for the launcher's session commands (the DesktopHost op
// parameter is an untyped u64, so no ABI change is required).
#define WB_SYS_OP_LOCK           8u
#define WB_SYS_OP_SLEEP          9u
#define WB_SYS_OP_RESTART        10u
#define WB_SYS_OP_SHUTDOWN       11u
#define WB_SYS_OP_LOGOUT         12u
#define WB_SYS_OP_EMPTY_TRASH    13u
#define WB_SYS_OP_SLEEP_DISPLAYS 14u
#define WB_SYS_OP_SCREENSAVER    15u
#define WB_SYS_OP_DARK_MODE      16u
#define WB_SYS_OP_SHOW_DESKTOP   17u

// ---------------------------------------------------------------------------
// UTF-8 <-> UTF-16 and small string helpers
// ---------------------------------------------------------------------------
static wchar_t *wb_wcsdup(const wchar_t *s) {
    if (!s) return NULL;
    size_t n = wcslen(s);
    wchar_t *out = (wchar_t *)malloc((n + 1u) * sizeof(wchar_t));
    if (!out) return NULL;
    memcpy(out, s, (n + 1u) * sizeof(wchar_t));
    return out;
}

static wchar_t *wb_wide_n(const uint8_t *s, uint64_t n) {
    if (!s || n == 0u || n > 0x7fffffffu) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *out = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!out) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, out, need) != need) {
        free(out);
        return NULL;
    }
    out[need] = 0;
    return out;
}

static char *wb_utf8_alloc(const wchar_t *w) {
    if (!w) return NULL;
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 0) return NULL;
    char *out = (char *)malloc((size_t)need);
    if (!out) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, need, NULL, NULL) <= 0) {
        free(out);
        return NULL;
    }
    return out;
}

static size_t wb_utf8_floor(const uint8_t *bytes, size_t len, size_t max_len) {
    if (!bytes || len == 0u || max_len == 0u) return 0u;
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0u && (bytes[n] & 0xC0u) == 0x80u) n--;
    return n;
}

static uint64_t wb_copy_utf8_out(const char *s, uint8_t *out, uint64_t cap) {
    if (!s || !out || cap == 0u) return 0u;
    size_t n = wb_utf8_floor((const uint8_t *)s, strlen(s), (size_t)cap);
    if (n > 0u) memcpy(out, s, n);
    if (n < (size_t)cap) out[n] = 0u;
    return (uint64_t)n;
}

static bool wb_is_dir(const wchar_t *path) {
    if (!path || !path[0]) return false;
    DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0u;
}

// Regular file; reparse-point (cloud placeholder) contents are followed.
static bool wb_file_regular(const wchar_t *path) {
    if (!path || !path[0]) return false;
    DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

// Regular file that is not itself a reparse point (manifest checks).
static bool wb_file_plain(const wchar_t *path) {
    if (!path || !path[0]) return false;
    DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES &&
           (a & FILE_ATTRIBUTE_DIRECTORY) == 0u &&
           (a & FILE_ATTRIBUTE_REPARSE_POINT) == 0u;
}

static wchar_t *wb_parent(const wchar_t *path) {
    if (!path) return NULL;
    wchar_t *d = wb_wcsdup(path);
    if (!d) return NULL;
    wchar_t *slash = wcsrchr(d, L'\\');
    wchar_t *fwd = wcsrchr(d, L'/');
    if (fwd && (!slash || fwd > slash)) slash = fwd;
    if (!slash) {
        free(d);
        return wb_wcsdup(L".");
    }
    if (slash == d + 2 && d[1] == L':') {
        slash[1] = 0; // "C:\file" -> "C:\"
    } else {
        *slash = 0;
    }
    return d;
}

static wchar_t *wb_env_dup(const wchar_t *name) {
    DWORD n = GetEnvironmentVariableW(name, NULL, 0);
    if (n == 0u) return NULL;
    wchar_t *buf = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!buf) return NULL;
    DWORD got = GetEnvironmentVariableW(name, buf, n);
    if (got == 0u || got >= n) {
        free(buf);
        return NULL;
    }
    return buf;
}

static wchar_t *wb_expand_tilde(const wchar_t *path) {
    if (!path) return NULL;
    if (path[0] != L'~' || (path[1] != 0 && path[1] != L'\\' && path[1] != L'/')) return wb_wcsdup(path);
    wchar_t *home = wb_env_dup(L"USERPROFILE");
    if (!home) home = wb_env_dup(L"HOME");
    if (!home) return NULL;
    wchar_t *out;
    if (path[1] == 0) {
        out = wb_wcsdup(home);
    } else {
        out = wb_join(home, path + 2);
    }
    free(home);
    return out;
}

static bool wb_script_ext_ok(const wchar_t *path) {
    const wchar_t *ext = wcsrchr(path, L'.');
    if (!ext) return false;
    return _wcsicmp(ext, L".ps1") == 0 || _wcsicmp(ext, L".cmd") == 0 ||
           _wcsicmp(ext, L".bat") == 0 || _wcsicmp(ext, L".exe") == 0 ||
           _wcsicmp(ext, L".com") == 0;
}

static int wb_cmp_wstrptr(const void *a, const void *b) {
    const wchar_t *const *pa = (const wchar_t *const *)a;
    const wchar_t *const *pb = (const wchar_t *const *)b;
    return _wcsicmp(*pa, *pb);
}

static uint64_t wb_post_menu(uint64_t host, int32_t a, int32_t b) {
    if (host == 0u) return 0u;
    return blood_ui_post_event(host, SWITCHBLADE_EV_MENU, 0u, (int64_t)a, (int64_t)b);
}

static bool wb_headless(uint64_t host) {
    if (host == 0u) return true;
    if (!ui_win_hwnd_for_host) return false;
    return ui_win_hwnd_for_host(host) == NULL;
}

// ---------------------------------------------------------------------------
// Script result ring (16 slots, mirrors OsLinStrRing with SRWLOCK)
// ---------------------------------------------------------------------------
typedef struct {
    SRWLOCK lock;
    char *items[WB_SCRIPT_RING_CAP];
    int head;
    int tail;
    int count;
} WbStrRing;

static WbStrRing g_script_ring = { SRWLOCK_INIT, { 0 }, 0, 0, 0 };

static void wb_ring_push(WbStrRing *r, char *rec) {
    if (!rec) return;
    AcquireSRWLockExclusive(&r->lock);
    if (r->count >= WB_SCRIPT_RING_CAP) {
        ReleaseSRWLockExclusive(&r->lock);
        free(rec);
        return;
    }
    r->items[r->tail] = rec;
    r->tail = (r->tail + 1) % WB_SCRIPT_RING_CAP;
    r->count++;
    ReleaseSRWLockExclusive(&r->lock);
}

static uint64_t wb_ring_drain(WbStrRing *r, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    AcquireSRWLockExclusive(&r->lock);
    if (r->count <= 0) {
        ReleaseSRWLockExclusive(&r->lock);
        return 0u;
    }
    char *rec = r->items[r->head];
    r->items[r->head] = NULL;
    r->head = (r->head + 1) % WB_SCRIPT_RING_CAP;
    r->count--;
    ReleaseSRWLockExclusive(&r->lock);
    if (!rec) return 0u;
    size_t len = strlen(rec);
    size_t n = wb_utf8_floor((const uint8_t *)rec, len, (size_t)cap);
    if (n > 0u) memcpy(buf, rec, n);
    if (n < (size_t)cap) buf[n] = 0u;
    free(rec);
    return (uint64_t)n;
}

// exit\tmode\t<escaped tag>\t<escaped raw> - identical escaping to os_linux_scripts.c.
static char *wb_record(int exit_code, uint64_t mode, const char *tag, const char *raw) {
    size_t tag_len = strlen(tag);
    size_t raw_len = strlen(raw);
    size_t cap = raw_len * 2u + tag_len * 2u + 64u;
    char *rec = (char *)malloc(cap);
    if (!rec) return NULL;
    size_t o = (size_t)snprintf(rec, cap, "%d\t%llu\t", exit_code, (unsigned long long)mode);
    for (size_t i = 0; i < tag_len && o + 3u < cap; i++) {
        char ch = tag[i];
        if (ch == '\\') { rec[o++] = '\\'; rec[o++] = '\\'; }
        else if (ch == '\t' || ch == '\r' || ch == '\n') { rec[o++] = ' '; }
        else { rec[o++] = ch; }
    }
    if (o + 1u < cap) rec[o++] = '\t';
    for (size_t i = 0; i < raw_len && o + 2u < cap; i++) {
        char ch = raw[i];
        if (ch == '\\') { rec[o++] = '\\'; rec[o++] = '\\'; }
        else if (ch == '\n') { rec[o++] = '\\'; rec[o++] = 'n'; }
        else if (ch == '\t') { rec[o++] = '\\'; rec[o++] = 't'; }
        else if (ch != '\r' && ch != '\0') { rec[o++] = ch; }
    }
    rec[o] = '\0';
    return rec;
}

// ---------------------------------------------------------------------------
// Script scanning
// ---------------------------------------------------------------------------
uint64_t switchblade_mac_scan_scripts(const uint8_t *d, uint64_t dl, uint8_t *b, uint64_t c) {
    if (!d || dl == 0u || dl >= WB_SCRIPT_PATH_MAX || !b || c == 0u) return 0u;
    wchar_t *dir = wb_wide_n(d, dl);
    if (!dir) return 0u;
    wchar_t *pattern = wb_join(dir, L"*");
    if (!pattern) {
        free(dir);
        return 0u;
    }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    free(pattern);
    if (h == INVALID_HANDLE_VALUE) {
        free(dir);
        return 0u;
    }
    wchar_t **items = (wchar_t **)malloc(256u * sizeof(wchar_t *));
    if (!items) {
        FindClose(h);
        free(dir);
        return 0u;
    }
    size_t count = 0u, cap_items = 256u;
    do {
        if (fd.cFileName[0] == 0 || fd.cFileName[0] == L'.') continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) continue;
        if (!wb_script_ext_ok(fd.cFileName)) continue;
        if (wcspbrk(fd.cFileName, L"\t\r\n") != NULL) continue;
        if (count >= 8192u) break;
        if (count == cap_items) {
            size_t next = cap_items * 2u;
            if (next > 8192u) next = 8192u;
            wchar_t **grown = (wchar_t **)realloc(items, next * sizeof(wchar_t *));
            if (!grown) break;
            items = grown;
            cap_items = next;
        }
        wchar_t *full = wb_join(dir, fd.cFileName);
        if (!full) break;
        items[count++] = full;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    free(dir);
    if (count > 1u) qsort(items, count, sizeof(wchar_t *), wb_cmp_wstrptr);
    size_t off = 0u;
    for (size_t i = 0; i < count; i++) {
        char *u = wb_utf8_alloc(items[i]);
        if (u) {
            size_t ulen = strlen(u);
            if (ulen > 0u && off + ulen + 1u < (size_t)c) {
                memcpy(b + off, u, ulen);
                off += ulen;
                b[off++] = '\n';
            }
            free(u);
        }
        free(items[i]);
    }
    free(items);
    return (uint64_t)off;
}

// ---------------------------------------------------------------------------
// Command line builder
// ---------------------------------------------------------------------------
typedef struct {
    wchar_t *p;
    size_t len;
    size_t cap;
    bool oom;
} WbWStr;

static void wb_wstr_reserve(WbWStr *s, size_t add) {
    if (s->oom) return;
    size_t need = s->len + add + 1u;
    if (need <= s->cap) return;
    size_t next = s->cap ? s->cap : 128u;
    while (next < need) next *= 2u;
    wchar_t *grown = (wchar_t *)realloc(s->p, next * sizeof(wchar_t));
    if (!grown) {
        s->oom = true;
        return;
    }
    s->p = grown;
    s->cap = next;
}

static void wb_wstr_puts(WbWStr *s, const wchar_t *text) {
    if (!text || s->oom) return;
    size_t n = wcslen(text);
    wb_wstr_reserve(s, n);
    if (s->oom) return;
    memcpy(s->p + s->len, text, (n + 1u) * sizeof(wchar_t));
    s->len += n;
}

static void wb_wstr_putc(WbWStr *s, wchar_t ch) {
    wb_wstr_reserve(s, 1u);
    if (s->oom) return;
    s->p[s->len++] = ch;
    s->p[s->len] = 0;
}

// MSVCRT argv quoting: wrap in quotes, escape embedded quotes, double trailing backslashes.
static void wb_wstr_quoted(WbWStr *s, const wchar_t *arg) {
    if (!arg || s->oom) return;
    wb_wstr_putc(s, L'"');
    size_t backslashes = 0u;
    for (const wchar_t *p = arg; *p; p++) {
        if (*p == L'\\') {
            backslashes++;
        } else if (*p == L'"') {
            for (size_t i = 0; i < backslashes * 2u + 1u; i++) wb_wstr_putc(s, L'\\');
            wb_wstr_putc(s, L'"');
            backslashes = 0u;
        } else {
            for (size_t i = 0; i < backslashes; i++) wb_wstr_putc(s, L'\\');
            backslashes = 0u;
            wb_wstr_putc(s, *p);
        }
    }
    for (size_t i = 0; i < backslashes * 2u; i++) wb_wstr_putc(s, L'\\');
    wb_wstr_putc(s, L'"');
}

// Leaves simple argv tokens bare so cmd.exe still sees switches like /c unquoted.
static bool wb_arg_needs_quote(const wchar_t *arg) {
    if (!arg[0]) return true;
    for (const wchar_t *p = arg; *p; p++) {
        if (*p == L' ' || *p == L'\t' || *p == L'"' || *p == L'&' || *p == L'|' ||
            *p == L'<' || *p == L'>' || *p == L'^' || *p == L'(' || *p == L')') return true;
    }
    return false;
}

static void wb_wstr_arg(WbWStr *s, const wchar_t *arg) {
    if (!arg || s->oom) return;
    if (wb_arg_needs_quote(arg)) wb_wstr_quoted(s, arg);
    else wb_wstr_puts(s, arg);
}

static wchar_t *wb_wstr_finish(WbWStr *s) {
    if (s->oom || !s->p) {
        free(s->p);
        s->p = NULL;
        return NULL;
    }
    return s->p;
}

static wchar_t *wb_comspec(void) {
    // Strictly resolve cmd.exe from System32 (never ComSpec or an unqualified PATH lookup).
    wchar_t sys[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n > 0u && n < MAX_PATH) {
        wchar_t *exe = wb_join(sys, L"cmd.exe");
        if (exe && wb_file_regular(exe)) return exe;
        free(exe);
    }
    return NULL;
}

// True when `path` ends with .bat or .cmd after trimming trailing dots/spaces (Win32 path folding).
static bool wb_is_batch_path(const wchar_t *path) {
    if (!path) return false;
    size_t n = wcslen(path);
    while (n > 0u && (path[n - 1u] == L'.' || path[n - 1u] == L' ')) n--;
    if (n < 4u) return false;
    const wchar_t *tail = path + (n - 4u);
    return _wcsnicmp(tail, L".cmd", 4u) == 0 || _wcsnicmp(tail, L".bat", 4u) == 0;
}

// Fail closed on characters cmd.exe cannot safely keep literal inside "..." (BatBadBut).
static bool wb_cmd_token_safe(const wchar_t *s) {
    if (!s) return false;
    for (const wchar_t *p = s; *p; p++) {
        if (*p == L'"' || *p == L'%' || *p == L'\r' || *p == L'\n') return false;
    }
    return true;
}

static bool wb_cmd_arg_needs_quote(const wchar_t *arg) {
    if (!arg[0]) return true;
    for (const wchar_t *p = arg; *p; p++) {
        wchar_t c = *p;
        if (iswspace(c) || c == L'&' || c == L'|' || c == L'<' || c == L'>' ||
            c == L'^' || c == L'(' || c == L')' || c == L';' || c == L',' || c == L'=') {
            return true;
        }
    }
    return false;
}

// Wrap a validated (quote/percent/CR/LF-free) token in literal double quotes for cmd.exe /s /c.
// Never uses backslash-quote escaping because cmd.exe does not treat backslash as an escape.
static void wb_wstr_cmd_quoted(WbWStr *s, const wchar_t *arg) {
    wb_wstr_putc(s, L'"');
    wb_wstr_puts(s, arg);
    wb_wstr_putc(s, L'"');
}

static void wb_wstr_cmd_arg(WbWStr *s, const wchar_t *arg) {
    if (wb_cmd_arg_needs_quote(arg)) wb_wstr_cmd_quoted(s, arg);
    else wb_wstr_puts(s, arg);
}

static wchar_t *wb_find_powershell(void) {
    wchar_t sys[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n > 0u && n < MAX_PATH) {
        wchar_t *dir = wb_join(sys, L"WindowsPowerShell");
        if (dir) {
            wchar_t *v = wb_join(dir, L"v1.0");
            free(dir);
            if (v) {
                wchar_t *exe = wb_join(v, L"powershell.exe");
                free(v);
                if (exe && wb_file_regular(exe)) return exe;
                free(exe);
            }
        }
    }
    wchar_t *path = wb_env_dup(L"PATH");
    if (path) {
        wchar_t *cursor = path;
        while (*cursor) {
            wchar_t *semi = wcschr(cursor, L';');
            size_t len = semi ? (size_t)(semi - cursor) : wcslen(cursor);
            if (len > 0u && len < 1024u) {
                wchar_t *dir = (wchar_t *)malloc((len + 1u) * sizeof(wchar_t));
                if (dir) {
                    memcpy(dir, cursor, len * sizeof(wchar_t));
                    dir[len] = 0;
                    wchar_t *exe = wb_join(dir, L"powershell.exe");
                    free(dir);
                    if (exe && wb_file_regular(exe)) {
                        free(path);
                        return exe;
                    }
                    free(exe);
                }
            }
            if (!semi) break;
            cursor = semi + 1;
        }
        free(path);
    }
    return NULL;
}

// Build (lpApplicationName, lpCommandLine) for a script path + optional single argument.
static bool wb_build_script_cmd(const wchar_t *script, const wchar_t *arg,
                                wchar_t **app_out, wchar_t **cmd_out) {
    *app_out = NULL;
    *cmd_out = NULL;
    const wchar_t *ext = wcsrchr(script, L'.');
    WbWStr s;
    memset(&s, 0, sizeof(s));
    wchar_t *app = NULL;
    if (ext && _wcsicmp(ext, L".ps1") == 0) {
        app = wb_find_powershell();
        if (!app) return false;
        wb_wstr_quoted(&s, app);
        wb_wstr_puts(&s, L" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File ");
        wb_wstr_quoted(&s, script);
        if (arg && arg[0]) {
            wb_wstr_putc(&s, L' ');
            wb_wstr_quoted(&s, arg);
        }
    } else if (wb_is_batch_path(script)) {
        if (!wb_cmd_token_safe(script) || (arg && !wb_cmd_token_safe(arg))) return false;
        app = wb_comspec();
        if (!app) return false;
        wb_wstr_cmd_quoted(&s, app);
        wb_wstr_puts(&s, L" /d /v:off /s /c \"");
        wb_wstr_cmd_quoted(&s, script);
        if (arg && arg[0]) {
            wb_wstr_putc(&s, L' ');
            wb_wstr_cmd_arg(&s, arg);
        }
        wb_wstr_putc(&s, L'"');
    } else {
        app = wb_wcsdup(script);
        if (!app) return false;
        wb_wstr_quoted(&s, script);
        if (arg && arg[0]) {
            wb_wstr_putc(&s, L' ');
            wb_wstr_quoted(&s, arg);
        }
    }
    wchar_t *cmd = wb_wstr_finish(&s);
    if (!cmd) {
        free(app);
        return false;
    }
    *app_out = app;
    *cmd_out = cmd;
    return true;
}

// Build (lpApplicationName, lpCommandLine) for a resolved executable + argv tail. .cmd/.bat/.ps1
// are wrapped with their interpreter just like wb_build_script_cmd.
static bool wb_build_argv_command(const wchar_t *exe, wchar_t *const *tail, int tail_count,
                                  wchar_t **app_out, wchar_t **cmd_out) {
    *app_out = NULL;
    *cmd_out = NULL;
    const wchar_t *ext = wcsrchr(exe, L'.');
    bool is_cmd = wb_is_batch_path(exe);
    bool is_ps1 = ext && _wcsicmp(ext, L".ps1") == 0;
    WbWStr s;
    memset(&s, 0, sizeof(s));
    wchar_t *app = NULL;
    if (is_cmd) {
        if (!wb_cmd_token_safe(exe)) return false;
        for (int i = 0; i < tail_count; i++) {
            if (!tail || !wb_cmd_token_safe(tail[i])) return false;
        }
        app = wb_comspec();
        if (!app) return false;
        wb_wstr_cmd_quoted(&s, app);
        wb_wstr_puts(&s, L" /d /v:off /s /c \"");
        wb_wstr_cmd_quoted(&s, exe);
        for (int i = 0; i < tail_count; i++) {
            wb_wstr_putc(&s, L' ');
            wb_wstr_cmd_arg(&s, tail[i]);
        }
        wb_wstr_putc(&s, L'"');
    } else if (is_ps1) {
        app = wb_find_powershell();
        if (!app) return false;
        wb_wstr_quoted(&s, app);
        wb_wstr_puts(&s, L" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File ");
        wb_wstr_quoted(&s, exe);
        for (int i = 0; i < tail_count; i++) {
            wb_wstr_putc(&s, L' ');
            wb_wstr_arg(&s, tail[i]);
        }
    } else {
        app = wb_wcsdup(exe);
        if (!app) return false;
        wb_wstr_quoted(&s, exe);
        for (int i = 0; i < tail_count; i++) {
            wb_wstr_putc(&s, L' ');
            wb_wstr_arg(&s, tail[i]);
        }
    }
    wchar_t *cmd = wb_wstr_finish(&s);
    if (!cmd) {
        free(app);
        return false;
    }
    *app_out = app;
    *cmd_out = cmd;
    return true;
}

// ---------------------------------------------------------------------------
// Working directory + environment block
// ---------------------------------------------------------------------------
static wchar_t *wb_home_dir(void) {
    wchar_t *home = wb_env_dup(L"USERPROFILE");
    if (home && wb_is_dir(home)) return home;
    free(home);
    return NULL;
}

static wchar_t *wb_choose_cwd(const wchar_t *raw, const wchar_t *file, bool detached) {
    if (raw && raw[0]) {
        wchar_t *cwd = wb_expand_tilde(raw);
        if (cwd && wb_is_dir(cwd)) return cwd;
        free(cwd);
    }
    if (!detached && file) {
        wchar_t *parent = wb_parent(file);
        if (parent && wb_is_dir(parent)) return parent;
        free(parent);
    }
    return wb_home_dir();
}

static int wb_cmp_envptr(const void *a, const void *b) {
    const wchar_t *const *pa = (const wchar_t *const *)a;
    const wchar_t *const *pb = (const wchar_t *const *)b;
    return _wcsicmp(*pa, *pb);
}

static bool wb_wkey_eq(const wchar_t *k, size_t kn, const wchar_t *lit) {
    size_t ln = wcslen(lit);
    return kn == ln && _wcsnicmp(k, lit, ln) == 0;
}

static bool wb_wkey_prefix(const wchar_t *k, size_t kn, const wchar_t *lit) {
    size_t ln = wcslen(lit);
    return kn >= ln && _wcsnicmp(k, lit, ln) == 0;
}

static bool wb_wkey_suffix(const wchar_t *k, size_t kn, const wchar_t *lit) {
    size_t ln = wcslen(lit);
    return kn >= ln && _wcsnicmp(k + (kn - ln), lit, ln) == 0;
}

// Mirrors subtask_should_strip_env in libs/switchblade_host/mac/scripts_mac.m.
static bool wb_env_should_strip(const wchar_t *entry) {
    if (!entry || !entry[0]) return true;
    // Preserve Windows hidden per-drive cwd entries such as "=C:=C:\...".
    if (entry[0] == L'=') return false;
    const wchar_t *eq = wcschr(entry, L'=');
    size_t kn = eq ? (size_t)(eq - entry) : wcslen(entry);
    if (kn == 0u) return true;
    return wb_wkey_eq(entry, kn, L"SSH_AUTH_SOCK") ||
           wb_wkey_eq(entry, kn, L"SSH_AGENT_PID") ||
           wb_wkey_suffix(entry, kn, L"_PASSWORD") ||
           wb_wkey_suffix(entry, kn, L"_PASSWD") ||
           wb_wkey_suffix(entry, kn, L"_SECRET") ||
           wb_wkey_suffix(entry, kn, L"_TOKEN") ||
           wb_wkey_suffix(entry, kn, L"_API_KEY") ||
           wb_wkey_suffix(entry, kn, L"_APIKEY") ||
           wb_wkey_suffix(entry, kn, L"_KEY") ||
           wb_wkey_prefix(entry, kn, L"OPENCODE_") ||
           wb_wkey_eq(entry, kn, L"SWITCHBLADE_ARG") ||
           wb_wkey_eq(entry, kn, L"SWITCHBLADE_SELECTION");
}

static wchar_t *wb_env_pair(const wchar_t *name, const wchar_t *value) {
    size_t nl = wcslen(name), vl = wcslen(value);
    wchar_t *out = (wchar_t *)malloc((nl + vl + 2u) * sizeof(wchar_t));
    if (!out) return NULL;
    memcpy(out, name, nl * sizeof(wchar_t));
    out[nl] = L'=';
    memcpy(out + nl + 1u, value, (vl + 1u) * sizeof(wchar_t));
    return out;
}

// Sorted, scrubbed CREATE_UNICODE_ENVIRONMENT block with SWITCHBLADE_ARG / SWITCHBLADE_SELECTION replaced.
static wchar_t *wb_build_env_from(const wchar_t *base, const wchar_t *arg, const wchar_t *sel) {
    if (!base) return NULL;
    size_t cap = 64u, count = 0u;
    const wchar_t **items = (const wchar_t **)malloc(cap * sizeof(const wchar_t *));
    if (!items) return NULL;
    for (const wchar_t *p = base; *p; p += wcslen(p) + 1u) {
        if (wb_env_should_strip(p)) continue;
        if (count == cap) {
            const wchar_t **grown = (const wchar_t **)realloc(items, cap * 2u * sizeof(const wchar_t *));
            if (!grown) {
                free(items);
                return NULL;
            }
            items = grown;
            cap *= 2u;
        }
        items[count++] = p;
    }
    wchar_t *extra_arg = (arg && arg[0]) ? wb_env_pair(L"SWITCHBLADE_ARG", arg) : NULL;
    wchar_t *extra_sel = (sel && sel[0]) ? wb_env_pair(L"SWITCHBLADE_SELECTION", sel) : NULL;
    if ((arg && arg[0] && !extra_arg) || (sel && sel[0] && !extra_sel)) {
        free(extra_arg);
        free(extra_sel);
        free(items);
        return NULL;
    }
    if ((extra_arg || extra_sel) && count + 2u > cap) {
        const wchar_t **grown = (const wchar_t **)realloc(items, (count + 2u) * sizeof(const wchar_t *));
        if (!grown) {
            free(extra_arg);
            free(extra_sel);
            free(items);
            return NULL;
        }
        items = grown;
        cap = count + 2u;
    }
    if (extra_arg) items[count++] = extra_arg;
    if (extra_sel) items[count++] = extra_sel;
    if (count > 1u) qsort(items, count, sizeof(const wchar_t *), wb_cmp_envptr);
    size_t total = count == 0u ? 2u : 1u;
    for (size_t i = 0; i < count; i++) total += wcslen(items[i]) + 1u;
    wchar_t *block = (wchar_t *)malloc(total * sizeof(wchar_t));
    if (block) {
        wchar_t *o = block;
        for (size_t i = 0; i < count; i++) {
            size_t n = wcslen(items[i]) + 1u;
            memcpy(o, items[i], n * sizeof(wchar_t));
            o += n;
        }
        *o++ = 0;
        if (count == 0u) *o = 0;
    }
    free(extra_arg);
    free(extra_sel);
    free(items);
    return block;
}

static wchar_t *wb_build_env(const wchar_t *arg, const wchar_t *sel) {
    LPWCH base = GetEnvironmentStringsW();
    if (!base) return NULL;
    wchar_t *block = wb_build_env_from(base, arg, sel);
    FreeEnvironmentStringsW(base);
    return block;
}

// ---------------------------------------------------------------------------
// Process execution
// ---------------------------------------------------------------------------
typedef struct {
    HANDLE h;
    size_t len;
    uint8_t data[];
} WbStdinWriter;

static DWORD WINAPI wb_stdin_thread(LPVOID ptr) {
    WbStdinWriter *w = (WbStdinWriter *)ptr;
    size_t off = 0u;
    while (off < w->len) {
        DWORD chunk = (w->len - off) > 65536u ? 65536u : (DWORD)(w->len - off);
        DWORD wrote = 0u;
        if (!WriteFile(w->h, w->data + off, chunk, &wrote, NULL) || wrote == 0u) break;
        off += (size_t)wrote;
    }
    CloseHandle(w->h);
    free(w);
    return 0u;
}

static char *wb_last_error_utf8(DWORD err) {
    LPWSTR msg = NULL;
    DWORD n = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), (LPWSTR)&msg, 0u, NULL);
    if (n == 0u || !msg) {
        char tmp[96];
        snprintf(tmp, sizeof(tmp), "Windows error %lu", (unsigned long)err);
        size_t len = strlen(tmp);
        char *out = (char *)malloc(len + 1u);
        if (out) memcpy(out, tmp, len + 1u);
        return out;
    }
    size_t len = wcslen(msg);
    while (len > 0u && (msg[len - 1u] == L'\r' || msg[len - 1u] == L'\n' || msg[len - 1u] == L' ')) msg[--len] = 0;
    char *out = wb_utf8_alloc(msg);
    LocalFree(msg);
    return out;
}

// Decode captured bytes: UTF-16LE BOM, valid UTF-8, else the OEM console code page (cmd.exe).
// When `truncated` is true, a single incomplete trailing UTF-8 scalar (or lone UTF-16LE high
// surrogate) split by the capture cap is dropped so the whole buffer is not misread as OEM text.
static char *wb_decode_output(const uint8_t *raw, size_t n, bool truncated) {
    if (!raw || n == 0u) {
        char *empty = (char *)malloc(1u);
        if (empty) empty[0] = 0;
        return empty;
    }
    if (n >= 2u && raw[0] == 0xFFu && raw[1] == 0xFEu) {
        size_t units = (n - 2u) / 2u;
        wchar_t *w = (wchar_t *)malloc((units + 1u) * sizeof(wchar_t));
        if (w) {
            for (size_t i = 0; i < units; i++) {
                w[i] = (wchar_t)((uint16_t)raw[2u + i * 2u] | ((uint16_t)raw[3u + i * 2u] << 8));
            }
            if (truncated && units > 0u &&
                (uint16_t)w[units - 1u] >= 0xD800u && (uint16_t)w[units - 1u] <= 0xDBFFu) {
                units--;
            }
            w[units] = 0;
            char *out = wb_utf8_alloc(w);
            free(w);
            if (out) return out;
        }
    }
    size_t utf8_n = 0u;
    if (wb_utf8_valid_prefix(raw, n, truncated, &utf8_n)) {
        char *out = (char *)malloc(utf8_n + 1u);
        if (!out) return NULL;
        if (utf8_n > 0u) memcpy(out, raw, utf8_n);
        out[utf8_n] = 0;
        return out;
    }
    static const UINT kPages[3] = { CP_OEMCP, CP_ACP, 437u };
    for (size_t pi = 0; pi < 3u; pi++) {
        UINT page = kPages[pi];
        if ((int)n > 0x7fffffff) break;
        int need = MultiByteToWideChar(page, 0, (const char *)raw, (int)n, NULL, 0);
        if (need <= 0) continue;
        wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
        if (!w) continue;
        if (MultiByteToWideChar(page, 0, (const char *)raw, (int)n, w, need) == need) {
            w[need] = 0;
            char *out = wb_utf8_alloc(w);
            free(w);
            if (out) return out;
        } else {
            free(w);
        }
    }
    char *out = (char *)malloc(n + 1u);
    if (!out) return NULL;
    memcpy(out, raw, n);
    out[n] = 0;
    return out;
}

// Deduplicates valid handles because PROC_THREAD_ATTRIBUTE_HANDLE_LIST rejects duplicates with
// ERROR_INVALID_PARAMETER (for example when stdout and stderr share one pipe or NUL handle).
static size_t wb_dedup_handles(HANDLE *dst, size_t dst_cap, const HANDLE *src, size_t src_n) {
    size_t n = 0u;
    for (size_t i = 0u; i < src_n && n < dst_cap; i++) {
        HANDLE h = src[i];
        if (!h || h == INVALID_HANDLE_VALUE) continue;
        bool dup = false;
        for (size_t j = 0u; j < n; j++) {
            if (dst[j] == h) { dup = true; break; }
        }
        if (!dup) dst[n++] = h;
    }
    return n;
}

// `inherit` must outlive CreateProcessW: UpdateProcThreadAttribute stores the pointer, not a copy.
static LPPROC_THREAD_ATTRIBUTE_LIST wb_make_handle_attrs(HANDLE *inherit, size_t count) {
    if (!inherit || count == 0u) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    SIZE_T attr_size = 0u;
    (void)InitializeProcThreadAttributeList(NULL, 1u, 0u, &attr_size);
    if (attr_size == 0u) return NULL;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs =
        (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0u, attr_size);
    if (!attrs) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    if (!InitializeProcThreadAttributeList(attrs, 1u, 0u, &attr_size)) {
        DWORD err = GetLastError();
        HeapFree(GetProcessHeap(), 0u, attrs);
        SetLastError(err);
        return NULL;
    }
    if (!UpdateProcThreadAttribute(attrs, 0u, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherit, count * sizeof(HANDLE), NULL, NULL)) {
        DWORD err = GetLastError();
        DeleteProcThreadAttributeList(attrs);
        HeapFree(GetProcessHeap(), 0u, attrs);
        SetLastError(err);
        return NULL;
    }
    return attrs;
}

static void wb_free_handle_attrs(LPPROC_THREAD_ATTRIBUTE_LIST attrs) {
    if (!attrs) return;
    DeleteProcThreadAttributeList(attrs);
    HeapFree(GetProcessHeap(), 0u, attrs);
}

static void wb_kill_captured(HANDLE job, HANDLE proc, UINT code) {
    if (!job || !TerminateJobObject(job, code)) {
        (void)TerminateProcess(proc, code);
    }
}

// Runs app/cmdline, captures merged stdout+stderr (<= 32 KiB), writes stdin, enforces timeout_ms.
// Returns false only when the process could not be started; *out_text then holds the error.
static bool wb_run_capture_timeout(const wchar_t *app, wchar_t *cmdline, const wchar_t *cwd,
                                   const wchar_t *env, const uint8_t *stdin_buf, size_t stdin_len,
                                   DWORD timeout_ms, char **out_text, int *out_code,
                                   bool *out_truncated) {
    *out_text = NULL;
    *out_code = 127;
    if (out_truncated) *out_truncated = false;
    // Fail closed so CreateProcessW never inherits the unscrubbed parent environment.
    if (!env) {
        *out_text = wb_last_error_utf8(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    HANDLE in_r = INVALID_HANDLE_VALUE, in_w = INVALID_HANDLE_VALUE;
    HANDLE out_r = INVALID_HANDLE_VALUE, out_w = INVALID_HANDLE_VALUE;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&in_r, &in_w, &sa, 0u) || !CreatePipe(&out_r, &out_w, &sa, 0u)) {
        DWORD err = GetLastError();
        if (in_r != INVALID_HANDLE_VALUE) CloseHandle(in_r);
        if (in_w != INVALID_HANDLE_VALUE) CloseHandle(in_w);
        if (out_r != INVALID_HANDLE_VALUE) CloseHandle(out_r);
        if (out_w != INVALID_HANDLE_VALUE) CloseHandle(out_w);
        *out_text = wb_last_error_utf8(err);
        return false;
    }
    (void)SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0u);
    (void)SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0u);

    HANDLE raw_inherit[3] = { in_r, out_w, out_w };
    HANDLE inherit[3] = { NULL, NULL, NULL };
    size_t inherit_n = wb_dedup_handles(inherit, 3u, raw_inherit, 3u);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = wb_make_handle_attrs(inherit, inherit_n);
    if (!attrs) {
        DWORD err = GetLastError();
        CloseHandle(in_r);
        CloseHandle(in_w);
        CloseHandle(out_r);
        CloseHandle(out_w);
        *out_text = wb_last_error_utf8(err);
        return false;
    }

    // Keep the script tree in a job so timeout and spawn-failure paths can terminate it via
    // TerminateJobObject. Omit JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE so apps launched by a script
    // that exits normally (e.g. Start-Process or `start ""`) stay alive after CloseHandle(job).
    HANDLE job = CreateJobObjectW(NULL, NULL);

    STARTUPINFOEXW si;
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = out_w;
    si.lpAttributeList = attrs;
    DWORD flags = CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | CREATE_SUSPENDED |
                  EXTENDED_STARTUPINFO_PRESENT;
    BOOL ok = CreateProcessW(app, cmdline, NULL, NULL, TRUE, flags, (LPVOID)env, cwd,
                             (LPSTARTUPINFOW)&si, &pi);
    DWORD spawn_err = ok ? 0u : GetLastError();
    wb_free_handle_attrs(attrs);
    if (!ok) {
        if (job) CloseHandle(job);
        CloseHandle(in_r);
        CloseHandle(in_w);
        CloseHandle(out_r);
        CloseHandle(out_w);
        *out_text = wb_last_error_utf8(spawn_err);
        return false;
    }
    if (job && !AssignProcessToJobObject(job, pi.hProcess)) {
        // Nested jobs work on Windows 8+, but fall back to single-process termination if an
        // enclosing job policy forbids assignment.
        CloseHandle(job);
        job = NULL;
    }
    if (ResumeThread(pi.hThread) == (DWORD)-1) {
        DWORD err = GetLastError();
        wb_kill_captured(job, pi.hProcess, 127u);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (job) CloseHandle(job);
        CloseHandle(in_r);
        CloseHandle(in_w);
        CloseHandle(out_r);
        CloseHandle(out_w);
        *out_text = wb_last_error_utf8(err);
        return false;
    }
    CloseHandle(in_r);
    CloseHandle(out_w);
    CloseHandle(pi.hThread);
    pi.hThread = NULL;

    HANDLE writer = NULL;
    if (stdin_len > 0u && stdin_buf && stdin_len <= SIZE_MAX - sizeof(WbStdinWriter)) {
        WbStdinWriter *w = (WbStdinWriter *)malloc(sizeof(WbStdinWriter) + stdin_len);
        if (w) {
            w->h = in_w;
            w->len = stdin_len;
            memcpy(w->data, stdin_buf, stdin_len);
            writer = CreateThread(NULL, 0u, wb_stdin_thread, w, 0u, NULL);
            if (writer) {
                in_w = INVALID_HANDLE_VALUE;
            } else {
                free(w);
            }
        }
    }
    if (in_w != INVALID_HANDLE_VALUE) CloseHandle(in_w);

    uint8_t *raw = (uint8_t *)malloc(WB_SCRIPT_OUT_MAX);
    size_t got = 0u;
    bool truncated = false;
    bool timed_out = false;
    uint64_t deadline = GetTickCount64() + (uint64_t)timeout_ms;
    for (;;) {
        DWORD avail = 0u;
        if (raw && PeekNamedPipe(out_r, NULL, 0u, NULL, &avail, NULL) && avail > 0u) {
            char tmp[4096];
            DWORD want = avail > (DWORD)sizeof(tmp) ? (DWORD)sizeof(tmp) : avail;
            DWORD read_n = 0u;
            if (!ReadFile(out_r, tmp, want, &read_n, NULL) || read_n == 0u) break;
            size_t room = got < WB_SCRIPT_OUT_MAX ? WB_SCRIPT_OUT_MAX - got : 0u;
            size_t copy = (size_t)read_n < room ? (size_t)read_n : room;
            if (copy > 0u) {
                memcpy(raw + got, tmp, copy);
                got += copy;
            }
            if ((size_t)read_n > copy) truncated = true;
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, 0u) == WAIT_OBJECT_0) {
            if (!raw || !PeekNamedPipe(out_r, NULL, 0u, NULL, &avail, NULL) || avail == 0u) break;
            continue;
        }
        if (GetTickCount64() >= deadline) {
            timed_out = true;
            wb_kill_captured(job, pi.hProcess, 124u);
            (void)WaitForSingleObject(pi.hProcess, 2000u);
            break;
        }
        Sleep(10u);
    }
    CloseHandle(out_r);

    DWORD exit_code = 124u;
    if (!timed_out && WaitForSingleObject(pi.hProcess, 2000u) != WAIT_OBJECT_0) {
        wb_kill_captured(job, pi.hProcess, 124u);
        (void)WaitForSingleObject(pi.hProcess, 2000u);
        timed_out = true;
    }
    (void)GetExitCodeProcess(pi.hProcess, &exit_code);
    if (timed_out) exit_code = 124u;
    CloseHandle(pi.hProcess);
    // On normal exit, closing the job handle leaves launched child apps running; timeout paths
    // already called wb_kill_captured above. If a surviving grandchild still holds the stdin pipe
    // open without reading, cancel the writer thread's synchronous WriteFile so we never hang.
    if (job) CloseHandle(job);
    if (writer) {
        if (WaitForSingleObject(writer, 200u) == WAIT_TIMEOUT) {
            for (int attempt = 0; attempt < 10; attempt++) {
                (void)CancelSynchronousIo(writer);
                if (WaitForSingleObject(writer, 200u) != WAIT_TIMEOUT) break;
            }
        }
        CloseHandle(writer);
    }

    char *text = wb_decode_output(raw, got, truncated);
    free(raw);
    if (!text) {
        text = (char *)malloc(1u);
        if (text) text[0] = 0;
    }
    if (timed_out && text) {
        const char prefix[] = "Timed out after 15 s\n";
        size_t plen = sizeof(prefix) - 1u;
        size_t tlen = strlen(text);
        char *joined = (char *)malloc(plen + tlen + 1u);
        if (joined) {
            memcpy(joined, prefix, plen);
            memcpy(joined + plen, text, tlen + 1u);
            free(text);
            text = joined;
        }
    }
    *out_text = text;
    *out_code = (int)exit_code;
    if (out_truncated) *out_truncated = truncated;
    return true;
}

static bool wb_run_capture(const wchar_t *app, wchar_t *cmdline, const wchar_t *cwd,
                           const wchar_t *env, const uint8_t *stdin_buf, size_t stdin_len,
                           char **out_text, int *out_code, bool *out_truncated) {
    return wb_run_capture_timeout(app, cmdline, cwd, env, stdin_buf, stdin_len,
                                  WB_SCRIPT_TIMEOUT_MS, out_text, out_code, out_truncated);
}

static bool wb_spawn_detached(const wchar_t *app, wchar_t *cmdline, const wchar_t *cwd,
                              const wchar_t *env) {
    if (!env) return false;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    bool nul_inherit = false;
    if (nul != INVALID_HANDLE_VALUE &&
        SetHandleInformation(nul, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
        nul_inherit = true;
    }
    HANDLE inherit[3] = { NULL, NULL, NULL };
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof(si));
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT;
    BOOL inherit_handles = FALSE;
    if (nul_inherit) {
        HANDLE raw_inherit[3] = { nul, nul, nul };
        size_t inherit_n = wb_dedup_handles(inherit, 3u, raw_inherit, 3u);
        attrs = wb_make_handle_attrs(inherit, inherit_n);
        if (!attrs) {
            CloseHandle(nul);
            return false;
        }
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nul;
        si.StartupInfo.hStdOutput = nul;
        si.StartupInfo.hStdError = nul;
        si.lpAttributeList = attrs;
        flags |= EXTENDED_STARTUPINFO_PRESENT;
        inherit_handles = TRUE;
    } else {
        si.StartupInfo.cb = sizeof(STARTUPINFOW);
    }
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(app, cmdline, NULL, NULL, inherit_handles,
                             flags | CREATE_BREAKAWAY_FROM_JOB,
                             (LPVOID)env, cwd, (LPSTARTUPINFOW)&si, &pi);
    if (!ok && GetLastError() == ERROR_ACCESS_DENIED) {
        // Parent job forbids breakaway; retry inside the current job.
        ok = CreateProcessW(app, cmdline, NULL, NULL, inherit_handles, flags,
                            (LPVOID)env, cwd, (LPSTARTUPINFOW)&si, &pi);
    }
    wb_free_handle_attrs(attrs);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    return ok != FALSE;
}

// ---------------------------------------------------------------------------
// Async run job
// ---------------------------------------------------------------------------
typedef struct {
    uint64_t host;
    uint64_t mode;
    char tag[WB_SCRIPT_PATH_MAX];
    wchar_t *app;
    wchar_t *cmdline;
    wchar_t *cwd;
    wchar_t *env;
    uint8_t *stdin_buf;
    size_t stdin_len;
} WbScriptJob;

static void wb_job_free(WbScriptJob *j) {
    if (!j) return;
    free(j->app);
    free(j->cmdline);
    free(j->cwd);
    free(j->env);
    free(j->stdin_buf);
    free(j);
}

static uint8_t *wb_dup_stdin(const uint8_t *src, uint64_t len, size_t *out_len) {
    *out_len = 0u;
    if (!src || len == 0u) return NULL;
    size_t n = wb_utf8_floor(src, (size_t)len, WB_STDIN_MAX);
    if (n == 0u) return NULL;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) return NULL;
    memcpy(buf, src, n);
    *out_len = n;
    return buf;
}

static DWORD WINAPI wb_script_thread(LPVOID ptr) {
    WbScriptJob *j = (WbScriptJob *)ptr;
    char *text = NULL;
    int code = 127;
    bool truncated = false;
    if (!wb_run_capture(j->app, j->cmdline, j->cwd, j->env, j->stdin_buf, j->stdin_len,
                        &text, &code, &truncated)) {
        code = 127;
        if (!text) text = wb_utf8_alloc(L"Could not start command");
    }
    if (!text) text = wb_utf8_alloc(L"Out of memory");
    uint64_t mode = j->mode | (truncated ? WB_SCRIPT_TRUNCATED_BIT : 0u);
    char *rec = wb_record(code, mode, j->tag, text ? text : "");
    wb_ring_push(&g_script_ring, rec);
    wb_post_menu(j->host, SWITCHBLADE_MENU_SCRIPT_DONE, 0);
    free(text);
    wb_job_free(j);
    return 0u;
}

static bool wb_start_job_thread(WbScriptJob *j) {
    HANDLE th = CreateThread(NULL, 0u, wb_script_thread, j, 0u, NULL);
    if (!th) {
        wb_job_free(j);
        return false;
    }
    CloseHandle(th);
    return true;
}

// ---------------------------------------------------------------------------
// Script runner
// ---------------------------------------------------------------------------
uint64_t switchblade_mac_run_script(
    uint64_t host,
    const uint8_t *p, uint64_t pl,
    uint64_t m,
    const uint8_t *arg, uint64_t arg_len,
    const uint8_t *stdin_text, uint64_t stdin_len,
    const uint8_t *cwd, uint64_t cwd_len,
    const uint8_t *sel, uint64_t sel_len
) {
    if (wb_headless(host) || !p || pl == 0u || pl >= WB_SCRIPT_PATH_MAX || cwd_len >= WB_SCRIPT_PATH_MAX) return 0u;
    wchar_t *wpath = wb_wide_n(p, pl);
    if (!wpath) return 0u;
    if (!wb_script_ext_ok(wpath) || !wb_file_regular(wpath)) {
        free(wpath);
        return 0u;
    }
    bool argv_nul = (m & WB_SCRIPT_ARGV_NUL_BIT) != 0u;
    wchar_t *wargs[WB_SCRIPT_MAX_ARGS] = { NULL, NULL, NULL };
    int wargc = 0;
    wchar_t *warg = NULL;
    if (argv_nul) {
        if (arg_len > WB_ENV_MAX || (arg_len > 0u && !arg)) {
            free(wpath);
            return 0u;
        }
        uint64_t start = 0u;
        for (uint64_t i = 0u; i <= arg_len && wargc < WB_SCRIPT_MAX_ARGS; i++) {
            if (i == arg_len || arg[i] == 0u) {
                if (i == arg_len && start == arg_len) break;
                uint64_t seg = i - start;
                wchar_t *item = seg > 0u ? wb_wide_n(arg + start, seg) : wb_wcsdup(L"");
                if (!item) {
                    for (int k = 0; k < wargc; k++) free(wargs[k]);
                    free(wpath);
                    return 0u;
                }
                wargs[wargc++] = item;
                start = i + 1u;
            }
        }
    } else if (arg && arg_len > 0u) {
        warg = wb_wide_n(arg, wb_utf8_floor(arg, (size_t)arg_len, WB_ENV_MAX));
    }
    const wchar_t *env_arg = argv_nul ? ((wargc > 0 && wargs[0][0]) ? wargs[0] : NULL) : warg;
    wchar_t *wcwd = (cwd && cwd_len > 0u) ? wb_wide_n(cwd, cwd_len) : NULL;
    wchar_t *wsel = (sel && sel_len > 0u) ? wb_wide_n(sel, wb_utf8_floor(sel, (size_t)sel_len, WB_ENV_MAX)) : NULL;
    bool detached = (m & WB_SCRIPT_DETACHED_BIT) != 0u;
    wchar_t *app = NULL, *cmdline = NULL;
    bool built = argv_nul
        ? wb_build_argv_command(wpath, wargs, wargc, &app, &cmdline)
        : wb_build_script_cmd(wpath, warg, &app, &cmdline);
    if (!built) {
        for (int k = 0; k < wargc; k++) free(wargs[k]);
        free(wpath); free(warg); free(wcwd); free(wsel);
        return 0u;
    }
    wchar_t *job_cwd = wb_choose_cwd(wcwd, wpath, detached);
    wchar_t *env = wb_build_env(env_arg, wsel);
    for (int k = 0; k < wargc; k++) free(wargs[k]);
    free(warg);
    if (!env) {
        free(app); free(cmdline); free(job_cwd);
        free(wpath); free(wcwd); free(wsel);
        return 0u;
    }

    if (detached) {
        bool ok = wb_spawn_detached(app, cmdline, job_cwd, env);
        free(app); free(cmdline); free(job_cwd); free(env);
        free(wpath); free(wcwd); free(wsel);
        return ok ? 1u : 0u;
    }

    WbScriptJob *j = (WbScriptJob *)calloc(1u, sizeof(WbScriptJob));
    if (!j) {
        free(app); free(cmdline); free(job_cwd); free(env);
        free(wpath); free(wcwd); free(wsel);
        return 0u;
    }
    j->host = host;
    j->mode = m;
    char *tag_utf8 = wb_utf8_alloc(wpath);
    if (tag_utf8) {
        size_t n = wb_utf8_floor((const uint8_t *)tag_utf8, strlen(tag_utf8), sizeof(j->tag) - 1u);
        memcpy(j->tag, tag_utf8, n);
        j->tag[n] = 0;
        free(tag_utf8);
    }
    j->app = app;
    j->cmdline = cmdline;
    j->cwd = job_cwd;
    j->env = env;
    j->stdin_buf = wb_dup_stdin(stdin_text, stdin_len, &j->stdin_len);
    free(wpath);
    free(wcwd);
    free(wsel);
    return wb_start_job_thread(j) ? 1u : 0u;
}

uint64_t switchblade_mac_script_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return wb_ring_drain(&g_script_ring, buf, cap);
}

// ---------------------------------------------------------------------------
// Tier 0 extensions
// ---------------------------------------------------------------------------
uint64_t switchblade_mac_ext_read_manifest(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap) {
    if (!path || path_len == 0u || path_len >= WB_EXT_PATH_MAX || !out || out_cap == 0u) return 0u;
    wchar_t *wpath = wb_wide_n(path, path_len);
    if (!wpath) return 0u;
    if (!wb_file_plain(wpath)) {
        free(wpath);
        return 0u;
    }
    HANDLE h = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) return 0u;
    FILE_ATTRIBUTE_TAG_INFO info;
    memset(&info, 0, sizeof(info));
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &info, sizeof(info)) ||
        (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u ||
        (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u ||
        (info.FileAttributes & FILE_ATTRIBUTE_DEVICE) != 0u) {
        CloseHandle(h);
        return 0u;
    }
    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 ||
        (uint64_t)size.QuadPart > WB_EXT_MANIFEST_MAX || (uint64_t)size.QuadPart > out_cap) {
        CloseHandle(h);
        return 0u;
    }
    uint64_t want = (uint64_t)size.QuadPart;
    uint64_t got = 0u;
    while (got < want) {
        DWORD chunk = (want - got) > 0x40000000u ? 0x40000000u : (DWORD)(want - got);
        DWORD read_n = 0u;
        if (!ReadFile(h, out + got, chunk, &read_n, NULL)) {
            CloseHandle(h);
            return 0u;
        }
        if (read_n == 0u) break;
        got += read_n;
    }
    CloseHandle(h);
    return got;
}

uint64_t switchblade_mac_ext_verify_app_bundle(const uint8_t *app_path, uint64_t app_len) {
    if (!app_path || app_len == 0u || app_len >= WB_EXT_PATH_MAX) return 0u;
    wchar_t *wpath = wb_wide_n(app_path, app_len);
    if (!wpath) return 0u;
    DWORD a = GetFileAttributesW(wpath);
    free(wpath);
    if (a == INVALID_FILE_ATTRIBUTES) return 0u;
    if ((a & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) return 0u;
    if ((a & FILE_ATTRIBUTE_DEVICE) != 0u) return 0u;
    return 1u;
}

static bool wb_file_regular_cb(const wchar_t *path, void *ctx) {
    (void)ctx;
    return wb_file_regular(path);
}

static wchar_t *wb_try_candidate(const wchar_t *dir, const wchar_t *name, const wchar_t *pathext) {
    return wb_try_candidate_with(dir, name, pathext, wb_file_regular_cb, NULL);
}

// Regular-file PATH + PATHEXT resolution (used by ext_check_exec and ext_run_argv).
static wchar_t *wb_resolve_exec(const wchar_t *bin, const wchar_t *app_path) {
    if (!bin || !bin[0] || wcscmp(bin, L".") == 0 || wcscmp(bin, L"..") == 0) return NULL;
    bool explicit_path = wcschr(bin, L'\\') != NULL || wcschr(bin, L'/') != NULL || bin[0] == L'~' ||
                         (bin[1] == L':' && ((bin[0] >= L'A' && bin[0] <= L'Z') ||
                                             (bin[0] >= L'a' && bin[0] <= L'z')));
    if (explicit_path) {
        wchar_t *cand = wb_expand_tilde(bin);
        if (cand && wb_file_regular(cand)) return cand;
        free(cand);
        return NULL;
    }
    wchar_t *pathext = wb_env_dup(L"PATHEXT");
    if (!pathext) pathext = wb_wcsdup(L".COM;.EXE;.BAT;.CMD;.PS1");
    wchar_t *found = NULL;
    if (app_path && app_path[0]) {
        if (wb_is_dir(app_path)) {
            found = wb_try_candidate(app_path, bin, pathext);
            if (!found) {
                wchar_t *appbin = wb_join(app_path, L"bin");
                if (appbin) {
                    found = wb_try_candidate(appbin, bin, pathext);
                    free(appbin);
                }
            }
        } else if (wb_file_regular(app_path)) {
            wchar_t *parent = wb_parent(app_path);
            if (parent) {
                found = wb_try_candidate(parent, bin, pathext);
                free(parent);
            }
        }
    }
    if (!found) {
        wchar_t *path = wb_env_dup(L"PATH");
        if (path) {
            wchar_t *cursor = path;
            while (*cursor && !found) {
                wchar_t *semi = wcschr(cursor, L';');
                size_t len = semi ? (size_t)(semi - cursor) : wcslen(cursor);
                if (len > 0u && len < 4096u) {
                    wchar_t *dir = (wchar_t *)malloc((len + 1u) * sizeof(wchar_t));
                    if (dir) {
                        memcpy(dir, cursor, len * sizeof(wchar_t));
                        dir[len] = 0;
                        found = wb_try_candidate(dir, bin, pathext);
                        free(dir);
                    }
                }
                if (!semi) break;
                cursor = semi + 1;
            }
            free(path);
        }
    }
    free(pathext);
    return found;
}

uint64_t switchblade_mac_ext_check_exec(
    const uint8_t *bin, uint64_t bin_len,
    const uint8_t *app_path, uint64_t app_len,
    uint8_t *resolved_out, uint64_t out_cap
) {
    if (!bin || bin_len == 0u || bin_len >= 1024u) return 0u;
    wchar_t *b = wb_wide_n(bin, bin_len);
    if (!b) return 0u;
    wchar_t *a = (app_path && app_len > 0u && app_len < WB_EXT_PATH_MAX) ? wb_wide_n(app_path, app_len) : NULL;
    wchar_t *found = wb_resolve_exec(b, a);
    free(b);
    free(a);
    if (!found) return 0u;
    if (!resolved_out || out_cap == 0u) {
        free(found);
        return 1u;
    }
    char *u = wb_utf8_alloc(found);
    free(found);
    if (!u) return 0u;
    uint64_t n = wb_copy_utf8_out(u, resolved_out, out_cap);
    free(u);
    return n;
}

typedef struct {
    uint64_t host;
    uint64_t mode;
    char tag[512];
    wchar_t **argv;
    int argc;
    wchar_t *cwd;
    wchar_t *sel;
    wchar_t *app_path;
    uint8_t *stdin_buf;
    size_t stdin_len;
} WbExtJob;

static void wb_ext_job_free(WbExtJob *j) {
    if (!j) return;
    if (j->argv) {
        for (int i = 0; i < j->argc; i++) free(j->argv[i]);
        free(j->argv);
    }
    free(j->cwd);
    free(j->sel);
    free(j->app_path);
    free(j->stdin_buf);
    free(j);
}

static void wb_push_not_found(const char *tag, uint64_t mode, const wchar_t *name, uint64_t host) {
    char *u = wb_utf8_alloc(name);
    size_t cap = (u ? strlen(u) : 0u) + 32u;
    char *text = (char *)malloc(cap);
    if (text) snprintf(text, cap, "Command not found: %s", u ? u : "");
    char *rec = wb_record(127, mode, tag, text ? text : "Command not found");
    wb_ring_push(&g_script_ring, rec);
    wb_post_menu(host, SWITCHBLADE_MENU_SCRIPT_DONE, 0);
    free(text);
    free(u);
}

// ---------------------------------------------------------------------------
// Built-in native WinHTTP speed test (fallback when Ookla `speedtest` is absent)
// ---------------------------------------------------------------------------
#define WB_SPEED_HOST          L"speed.cloudflare.com"
#define WB_SPEED_ENDPOINT      "speed.cloudflare.com"
#define WB_SPEED_CHUNK_BYTES    65536u
#define WB_SPEED_UP_SMALL_BYTES 500000u
#define WB_SPEED_UP_BYTES       5000000u
#define WB_SPEED_MIN_BYTES      262144u
#define WB_SPEED_PING_COUNT    5
#define WB_SPEED_PHASE_S       15.0
#define WB_SPEED_TOTAL_S       45.0

static volatile LONG g_speedtest_gen = 0;

static bool wb_speed_cancelled(LONG gen) {
    return InterlockedCompareExchange(&g_speedtest_gen, 0, 0) != gen;
}

static double wb_speed_now_s(double inv_freq) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * inv_freq;
}

static void wb_speed_push_live(uint64_t host, uint64_t mode, const char *tag, const char *json) {
    char live_tag[528];
    int n = snprintf(live_tag, sizeof(live_tag), "%s:live", tag);
    if (n <= 0 || (size_t)n >= sizeof(live_tag)) return;
    char *rec = wb_record(0, mode, live_tag, json);
    if (!rec) return;
    wb_ring_push(&g_script_ring, rec);
    wb_post_menu(host, SWITCHBLADE_MENU_SCRIPT_DONE, 0);
}

static HINTERNET wb_speed_open_req(HINTERNET hconn, const wchar_t *verb, const wchar_t *path) {
    HINTERNET hreq = WinHttpOpenRequest(hconn, verb, path, NULL, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hreq) return NULL;
    DWORD disable = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES;
    DWORD autologon = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
    if (!WinHttpSetOption(hreq, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable)) ||
        !WinHttpSetOption(hreq, WINHTTP_OPTION_AUTOLOGON_POLICY, &autologon, sizeof(autologon))) {
        WinHttpCloseHandle(hreq);
        return NULL;
    }
    return hreq;
}

static bool wb_speed_status_ok(HINTERNET hreq) {
    DWORD status = 0u;
    DWORD sz = sizeof(status);
    if (!WinHttpQueryHeaders(hreq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX)) {
        return false;
    }
    return status >= 200u && status < 300u;
}

static bool wb_speed_ping_once(HINTERNET hconn, double inv_freq, double *out_ms, bool *out_timeout) {
    HINTERNET hreq = wb_speed_open_req(hconn, L"GET", L"/__down?bytes=0");
    if (!hreq) return false;
    double t0 = wb_speed_now_s(inv_freq);
    BOOL ok = WinHttpSendRequest(hreq, WINHTTP_NO_ADDITIONAL_HEADERS, 0u,
                                 WINHTTP_NO_REQUEST_DATA, 0u, 0u, 0u) &&
              WinHttpReceiveResponse(hreq, NULL);
    double t1 = wb_speed_now_s(inv_freq);
    if (!ok) {
        if (GetLastError() == ERROR_WINHTTP_TIMEOUT) *out_timeout = true;
        WinHttpCloseHandle(hreq);
        return false;
    }
    bool good = wb_speed_status_ok(hreq);
    uint8_t drain[256];
    DWORD got = 0u;
    while (good && WinHttpReadData(hreq, drain, sizeof(drain), &got) && got > 0u) {}
    WinHttpCloseHandle(hreq);
    if (!good) return false;
    double ms = (t1 - t0) * 1000.0;
    if (!(ms > 0.0)) return false;
    *out_ms = ms;
    return true;
}

static bool wb_speed_download(HINTERNET hconn, const wchar_t *path, uint8_t *buf, LONG gen,
                              double inv_freq, double deadline_s, double *out_mbps,
                              double *out_elapsed_s, bool *out_timeout) {
    HINTERNET hreq = wb_speed_open_req(hconn, L"GET", path);
    if (!hreq) return false;
    double t_send = wb_speed_now_s(inv_freq);
    BOOL ok = WinHttpSendRequest(hreq, WINHTTP_NO_ADDITIONAL_HEADERS, 0u,
                                 WINHTTP_NO_REQUEST_DATA, 0u, 0u, 0u) &&
              WinHttpReceiveResponse(hreq, NULL);
    if (!ok) {
        if (GetLastError() == ERROR_WINHTTP_TIMEOUT) *out_timeout = true;
        WinHttpCloseHandle(hreq);
        return false;
    }
    if (!wb_speed_status_ok(hreq)) {
        WinHttpCloseHandle(hreq);
        return false;
    }
    double t_start = wb_speed_now_s(inv_freq);
    double phase_end = t_start + WB_SPEED_PHASE_S;
    if (deadline_s < phase_end) phase_end = deadline_s;
    uint64_t total = 0u;
    while (!wb_speed_cancelled(gen)) {
        DWORD got = 0u;
        if (!WinHttpReadData(hreq, buf, WB_SPEED_CHUNK_BYTES, &got)) {
            if (GetLastError() == ERROR_WINHTTP_TIMEOUT) *out_timeout = true;
            break;
        }
        if (got == 0u) break;
        total += (uint64_t)got;
        if (wb_speed_now_s(inv_freq) >= phase_end) break;
    }
    double t_end = wb_speed_now_s(inv_freq);
    WinHttpCloseHandle(hreq);
    if (wb_speed_cancelled(gen) || total < WB_SPEED_MIN_BYTES) return false;
    double elapsed = t_end - t_start;
    if (elapsed < 0.005) elapsed = t_end - t_send;
    if (!(elapsed > 0.0)) return false;
    *out_mbps = ((double)total * 8.0) / (elapsed * 1000000.0);
    *out_elapsed_s = elapsed;
    return *out_mbps > 0.0;
}

static bool wb_speed_upload_once(HINTERNET hconn, const uint8_t *chunk, DWORD total_bytes,
                                 bool allow_partial, LONG gen, double inv_freq, double deadline_s,
                                 double *out_mbps, double *out_elapsed_s, bool *out_completed_ok,
                                 bool *out_timeout) {
    if (out_elapsed_s) *out_elapsed_s = 0.0;
    if (out_completed_ok) *out_completed_ok = false;
    HINTERNET hreq = wb_speed_open_req(hconn, L"POST", L"/__up");
    if (!hreq) return false;
    static const wchar_t hdr[] = L"Content-Type: application/octet-stream\r\n";
    double t_start = wb_speed_now_s(inv_freq);
    double phase_end = t_start + WB_SPEED_PHASE_S;
    if (deadline_s < phase_end) phase_end = deadline_s;
    if (!WinHttpSendRequest(hreq, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0u,
                            total_bytes, 0u)) {
        if (GetLastError() == ERROR_WINHTTP_TIMEOUT) *out_timeout = true;
        WinHttpCloseHandle(hreq);
        return false;
    }
    DWORD sent_total = 0u;
    bool hit_deadline = false;
    while (sent_total < total_bytes) {
        if (wb_speed_cancelled(gen)) {
            WinHttpCloseHandle(hreq);
            return false;
        }
        if (wb_speed_now_s(inv_freq) >= phase_end) {
            hit_deadline = true;
            break;
        }
        DWORD rem = total_bytes - sent_total;
        DWORD want = rem > WB_SPEED_CHUNK_BYTES ? WB_SPEED_CHUNK_BYTES : rem;
        DWORD wrote = 0u;
        if (!WinHttpWriteData(hreq, chunk, want, &wrote) || wrote == 0u) {
            if (GetLastError() == ERROR_WINHTTP_TIMEOUT) *out_timeout = true;
            WinHttpCloseHandle(hreq);
            return false;
        }
        sent_total += wrote;
    }
    if (hit_deadline) {
        double elapsed = wb_speed_now_s(inv_freq) - t_start;
        WinHttpCloseHandle(hreq);
        if (out_elapsed_s) *out_elapsed_s = elapsed;
        return wb_speed_upload_mbps((uint64_t)sent_total, elapsed, WB_SPEED_MIN_BYTES,
                                    false, false, allow_partial, wb_speed_cancelled(gen), out_mbps);
    }
    BOOL recvd = WinHttpReceiveResponse(hreq, NULL);
    double t_end = wb_speed_now_s(inv_freq);
    if (!recvd) {
        if (GetLastError() == ERROR_WINHTTP_TIMEOUT) *out_timeout = true;
        WinHttpCloseHandle(hreq);
        return false;
    }
    bool good = wb_speed_status_ok(hreq);
    uint8_t drain[256];
    DWORD got = 0u;
    while (good && WinHttpReadData(hreq, drain, sizeof(drain), &got) && got > 0u) {}
    WinHttpCloseHandle(hreq);
    double elapsed = t_end - t_start;
    if (out_elapsed_s) *out_elapsed_s = elapsed;
    if (out_completed_ok) *out_completed_ok = good && !wb_speed_cancelled(gen);
    return wb_speed_upload_mbps((uint64_t)sent_total, elapsed, WB_SPEED_MIN_BYTES,
                                true, good, false, wb_speed_cancelled(gen), out_mbps);
}

// Start with a 500 KB upload so slow uplinks (e.g. 1 Mbps) finish and get an HTTP 2xx
// inside the 15 s phase window, then step up to 5 MB on faster lines (#1341).
static bool wb_speed_upload(HINTERNET hconn, const uint8_t *chunk, LONG gen, double inv_freq,
                            double deadline_s, double *out_mbps, bool *out_timeout) {
    double u1 = 0.0, e1 = 0.0;
    bool ok1_done = false;
    bool have = wb_speed_upload_once(hconn, chunk, WB_SPEED_UP_SMALL_BYTES, true, gen, inv_freq,
                                     deadline_s, &u1, &e1, &ok1_done, out_timeout);
    double best = have ? u1 : 0.0;
    double rem_s = deadline_s - wb_speed_now_s(inv_freq);
    if (!wb_speed_cancelled(gen) && wb_speed_should_step_up_upload(ok1_done, e1, rem_s)) {
        double u2 = 0.0;
        if (wb_speed_upload_once(hconn, chunk, WB_SPEED_UP_BYTES, false, gen, inv_freq,
                                 deadline_s, &u2, NULL, NULL, out_timeout) && u2 > best) {
            best = u2;
            have = true;
        }
    }
    if (have) *out_mbps = best;
    return have;
}

static char *wb_speed_format_json(const char *event_type, double latency_ms, double down_mbps, double up_mbps) {
    char buf[384];
    size_t o = (size_t)snprintf(buf, sizeof(buf),
                                "{\"event_type\":\"%s\",\"test_endpoint\":\"%s\"",
                                event_type, WB_SPEED_ENDPOINT);
    if (latency_ms > 0.0 && o < sizeof(buf)) {
        o += (size_t)snprintf(buf + o, sizeof(buf) - o, ",\"idle_latency_ms\":%.2f", latency_ms);
    }
    if (down_mbps > 0.0 && o < sizeof(buf)) {
        o += (size_t)snprintf(buf + o, sizeof(buf) - o, ",\"downlink_capacity_mbps\":%.2f", down_mbps);
    }
    if (up_mbps > 0.0 && o < sizeof(buf)) {
        o += (size_t)snprintf(buf + o, sizeof(buf) - o, ",\"uplink_capacity_mbps\":%.2f", up_mbps);
    }
    if (o + 2u < sizeof(buf)) {
        buf[o++] = '}';
        buf[o] = '\0';
    }
    char *out = (char *)malloc(o + 1u);
    if (out) memcpy(out, buf, o + 1u);
    return out;
}

static void wb_run_builtin_speedtest(uint64_t host, uint64_t mode, const char *tag,
                                     char **out_text, int *out_code) {
    LONG gen = InterlockedIncrement(&g_speedtest_gen);
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    double inv_freq = freq.QuadPart > 0 ? 1.0 / (double)freq.QuadPart : 1e-7;
    double deadline_s = wb_speed_now_s(inv_freq) + WB_SPEED_TOTAL_S;

    HINTERNET hsess = WinHttpOpen(L"Switchblade/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0u);
    if (!hsess) {
        hsess = WinHttpOpen(L"Switchblade/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0u);
    }
    if (!hsess) {
        *out_code = 127;
        *out_text = wb_utf8_alloc(L"Could not open WinHTTP session");
        return;
    }
    (void)WinHttpSetTimeouts(hsess, 5000, 5000, 15000, 15000);
    HINTERNET hconn = WinHttpConnect(hsess, WB_SPEED_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0u);
    uint8_t *buf = (uint8_t *)malloc(WB_SPEED_CHUNK_BYTES);
    if (!hconn || !buf) {
        free(buf);
        if (hconn) WinHttpCloseHandle(hconn);
        WinHttpCloseHandle(hsess);
        *out_code = 1;
        *out_text = wb_utf8_alloc(L"The Internet connection appears to be offline.");
        return;
    }

    bool saw_timeout = false;
    double warmup_ms = 0.0;
    (void)wb_speed_ping_once(hconn, inv_freq, &warmup_ms, &saw_timeout);

    double samples[WB_SPEED_PING_COUNT];
    int n_samples = 0;
    for (int i = 0; i < WB_SPEED_PING_COUNT && !wb_speed_cancelled(gen); i++) {
        if (wb_speed_now_s(inv_freq) >= deadline_s) break;
        double ms = 0.0;
        if (wb_speed_ping_once(hconn, inv_freq, &ms, &saw_timeout)) {
            samples[n_samples++] = ms;
        }
    }
    double latency_ms = 0.0;
    if (n_samples > 0) {
        for (int i = 1; i < n_samples; i++) {
            double key = samples[i];
            int k = i - 1;
            while (k >= 0 && samples[k] > key) { samples[k + 1] = samples[k]; k--; }
            samples[k + 1] = key;
        }
        latency_ms = samples[n_samples / 2];
        char *prog = wb_speed_format_json("progress", latency_ms, 0.0, 0.0);
        if (prog) { wb_speed_push_live(host, mode, tag, prog); free(prog); }
    }

    double down_mbps = 0.0;
    if (latency_ms > 0.0 && !wb_speed_cancelled(gen) && wb_speed_now_s(inv_freq) < deadline_s) {
        double d1 = 0.0, e1 = 0.0;
        if (wb_speed_download(hconn, L"/__down?bytes=10000000", buf, gen, inv_freq, deadline_s,
                              &d1, &e1, &saw_timeout)) {
            down_mbps = d1;
            if (e1 < 1.5 && !wb_speed_cancelled(gen) && wb_speed_now_s(inv_freq) < deadline_s) {
                double d2 = 0.0, e2 = 0.0;
                if (wb_speed_download(hconn, L"/__down?bytes=25000000", buf, gen, inv_freq, deadline_s,
                                      &d2, &e2, &saw_timeout) && d2 > down_mbps) {
                    down_mbps = d2;
                }
            }
            char *prog = wb_speed_format_json("progress", latency_ms, down_mbps, 0.0);
            if (prog) { wb_speed_push_live(host, mode, tag, prog); free(prog); }
        }
    }

    double up_mbps = 0.0;
    if (latency_ms > 0.0 && !wb_speed_cancelled(gen) && wb_speed_now_s(inv_freq) < deadline_s) {
        // Fill the reusable 64 KB upload block with incompressible pseudo-random bytes.
        uint32_t x = 0x9E3779B9u;
        for (size_t i = 0u; i < WB_SPEED_CHUNK_BYTES; i += 4u) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            memcpy(buf + i, &x, 4u);
        }
        (void)wb_speed_upload(hconn, buf, gen, inv_freq, deadline_s, &up_mbps, &saw_timeout);
    }

    free(buf);
    WinHttpCloseHandle(hconn);
    WinHttpCloseHandle(hsess);

    if (latency_ms > 0.0 || down_mbps > 0.0 || up_mbps > 0.0) {
        *out_code = 0;
        *out_text = wb_speed_format_json("final", latency_ms, down_mbps, up_mbps);
    } else if (saw_timeout) {
        *out_code = 124;
        *out_text = wb_utf8_alloc(L"Timed out");
    } else {
        *out_code = 1;
        *out_text = wb_utf8_alloc(L"The Internet connection appears to be offline.");
    }
}

static DWORD WINAPI wb_ext_thread(LPVOID ptr) {
    WbExtJob *j = (WbExtJob *)ptr;
    bool is_speedtest = strncmp(j->tag, "speedtest:", 10u) == 0;
    wchar_t *exe = wb_resolve_exec(j->argv[0], j->app_path);
    char *text = NULL;
    int code = 127;
    if (!exe) {
        if (is_speedtest && _wcsicmp(j->argv[0], L"speedtest") == 0) {
            wb_run_builtin_speedtest(j->host, j->mode, j->tag, &text, &code);
            if (!text) text = wb_utf8_alloc(L"Out of memory");
            char *rec = wb_record(code, j->mode, j->tag, text ? text : "");
            wb_ring_push(&g_script_ring, rec);
            wb_post_menu(j->host, SWITCHBLADE_MENU_SCRIPT_DONE, 0);
            free(text);
            wb_ext_job_free(j);
            return 0u;
        }
        wb_push_not_found(j->tag, j->mode, j->argv[0], j->host);
        wb_ext_job_free(j);
        return 0u;
    }
    wchar_t *app = NULL, *cmd = NULL;
    bool truncated = false;
    if (!wb_build_argv_command(exe, j->argv + 1, j->argc - 1, &app, &cmd)) {
        text = wb_utf8_alloc(L"Could not build command line");
        code = 127;
    } else {
        wchar_t *cwd = wb_choose_cwd(j->cwd, exe, false);
        wchar_t *env = wb_build_env(NULL, j->sel);
        uint32_t timeout_ms = is_speedtest ? WB_EXT_NET_TIMEOUT_MS : WB_SCRIPT_TIMEOUT_MS;
        if (!wb_run_capture_timeout(app, cmd, cwd, env, j->stdin_buf, j->stdin_len,
                                    timeout_ms, &text, &code, &truncated)) {
            code = 127;
        }
        free(cwd);
        free(env);
    }
    free(app);
    free(cmd);
    free(exe);
    if (!text) text = wb_utf8_alloc(L"Out of memory");
    uint64_t mode = j->mode | (truncated ? WB_SCRIPT_TRUNCATED_BIT : 0u);
    char *rec = wb_record(code, mode, j->tag, text ? text : "");
    wb_ring_push(&g_script_ring, rec);
    wb_post_menu(j->host, SWITCHBLADE_MENU_SCRIPT_DONE, 0);
    free(text);
    wb_ext_job_free(j);
    return 0u;
}

uint64_t switchblade_mac_ext_run_argv(
    uint64_t host,
    const uint8_t *tag, uint64_t tag_len,
    const uint8_t *argv_nul, uint64_t argv_len,
    uint64_t mode_code,
    const uint8_t *stdin_text, uint64_t stdin_len,
    const uint8_t *cwd, uint64_t cwd_len,
    const uint8_t *sel, uint64_t sel_len,
    const uint8_t *app_path, uint64_t app_len
) {
    if (wb_headless(host) || !tag || tag_len == 0u || tag_len >= 512u || !argv_nul || argv_len == 0u ||
        argv_len > WB_ENV_MAX || cwd_len >= WB_EXT_PATH_MAX) return 0u;
    WbExtJob *j = (WbExtJob *)calloc(1u, sizeof(WbExtJob));
    if (!j) return 0u;
    j->host = host;
    j->mode = mode_code;
    size_t tn = wb_utf8_floor(tag, (size_t)tag_len, sizeof(j->tag) - 1u);
    memcpy(j->tag, tag, tn);
    j->tag[tn] = 0;
    j->argv = (wchar_t **)calloc((size_t)WB_EXT_MAX_ARGS + 1u, sizeof(wchar_t *));
    if (!j->argv) {
        wb_ext_job_free(j);
        return 0u;
    }
    uint64_t start = 0u;
    for (uint64_t i = 0u; i <= argv_len && j->argc < WB_EXT_MAX_ARGS; i++) {
        if (i == argv_len || argv_nul[i] == 0u) {
            if (i == argv_len && start == argv_len) break;
            size_t seg = (size_t)(i - start);
            wchar_t *item = seg > 0u ? wb_wide_n(argv_nul + start, seg) : wb_wcsdup(L"");
            if (!item) {
                wb_ext_job_free(j);
                return 0u;
            }
            j->argv[j->argc++] = item;
            start = i + 1u;
        }
    }
    if (j->argc == 0 || !j->argv[0][0]) {
        wb_ext_job_free(j);
        return 0u;
    }
    j->cwd = (cwd && cwd_len > 0u) ? wb_wide_n(cwd, cwd_len) : NULL;
    j->sel = (sel && sel_len > 0u) ? wb_wide_n(sel, wb_utf8_floor(sel, (size_t)sel_len, WB_ENV_MAX)) : NULL;
    j->app_path = (app_path && app_len > 0u && app_len < WB_EXT_PATH_MAX) ? wb_wide_n(app_path, app_len) : NULL;
    j->stdin_buf = wb_dup_stdin(stdin_text, stdin_len, &j->stdin_len);
    HANDLE th = CreateThread(NULL, 0u, wb_ext_thread, j, 0u, NULL);
    if (!th) {
        wb_ext_job_free(j);
        return 0u;
    }
    CloseHandle(th);
    return 1u;
}

// ---------------------------------------------------------------------------
// Color picker (frozen virtual-screen overlay + zoomed magnifier loupe)
// ---------------------------------------------------------------------------
#define WB_LOUPE_CELLS   11
#define WB_LOUPE_ZOOM    10
#define WB_LOUPE_SIZE    (WB_LOUPE_CELLS * WB_LOUPE_ZOOM)
#define WB_LOUPE_PAD     2
#define WB_LOUPE_GAP     6
#define WB_LOUPE_PILL_H  24
#define WB_LOUPE_OFFSET  18
#define WB_LOUPE_BOX_W   (WB_LOUPE_SIZE + WB_LOUPE_PAD * 2)
#define WB_LOUPE_BOX_H   (WB_LOUPE_SIZE + WB_LOUPE_PAD * 2 + WB_LOUPE_GAP + WB_LOUPE_PILL_H)

static volatile LONG g_color_picker_busy = 0;

typedef struct {
    uint64_t host;
} WbColorJob;

typedef struct {
    int vx, vy, vw, vh;
    int cx, cy;
    RECT loupe_rect;
    const uint8_t *bits;
    HDC cap_dc;
    HDC loupe_dc;
    HFONT font;
    uint32_t picked_rgb;
    bool shown;
    bool pressing;
    bool accepted;
    bool done;
} WbColorPick;

// Sample a top-down 32-bit BGRA DIBSection as packed 0x00RRGGBB, clamping to bounds.
static uint32_t wb_color_sample_bgra(const uint8_t *bits, int w, int h, int x, int y) {
    if (!bits || w <= 0 || h <= 0) return 0u;
    if (x < 0) x = 0;
    else if (x >= w) x = w - 1;
    if (y < 0) y = 0;
    else if (y >= h) y = h - 1;
    const uint8_t *px = bits + (((size_t)y * (size_t)w + (size_t)x) * 4u);
    return ((uint32_t)px[2] << 16) | ((uint32_t)px[1] << 8) | (uint32_t)px[0];
}

// Position the loupe + hex pill beside the cursor, flipping away from virtual-screen edges.
static RECT wb_color_loupe_rect(int cx, int cy, int vw, int vh) {
    int x = cx + WB_LOUPE_OFFSET;
    if (x + WB_LOUPE_BOX_W > vw) x = cx - WB_LOUPE_OFFSET - WB_LOUPE_BOX_W;
    int y = cy + WB_LOUPE_OFFSET;
    if (y + WB_LOUPE_BOX_H > vh) y = cy - WB_LOUPE_OFFSET - WB_LOUPE_BOX_H;
    int max_x = vw > WB_LOUPE_BOX_W ? vw - WB_LOUPE_BOX_W : 0;
    int max_y = vh > WB_LOUPE_BOX_H ? vh - WB_LOUPE_BOX_H : 0;
    if (x < 0) x = 0;
    else if (x > max_x) x = max_x;
    if (y < 0) y = 0;
    else if (y > max_y) y = max_y;
    RECT r = { x, y, x + WB_LOUPE_BOX_W, y + WB_LOUPE_BOX_H };
    return r;
}

static void wb_color_format_hex(uint32_t rgb, wchar_t out[8]) {
    static const wchar_t hex[] = L"0123456789ABCDEF";
    out[0] = L'#';
    out[1] = hex[(rgb >> 20) & 0xFu];
    out[2] = hex[(rgb >> 16) & 0xFu];
    out[3] = hex[(rgb >> 12) & 0xFu];
    out[4] = hex[(rgb >> 8) & 0xFu];
    out[5] = hex[(rgb >> 4) & 0xFu];
    out[6] = hex[rgb & 0xFu];
    out[7] = L'\0';
}

static void wb_color_fill_rect(HDC dc, const RECT *r, COLORREF c) {
    SetBkColor(dc, c);
    (void)ExtTextOutW(dc, 0, 0, ETO_OPAQUE, r, NULL, 0u, NULL);
}

static void wb_color_render_loupe(const WbColorPick *p, RECT lr) {
    HDC dc = p->loupe_dc;
    (void)BitBlt(dc, 0, 0, WB_LOUPE_BOX_W, WB_LOUPE_BOX_H, p->cap_dc, lr.left, lr.top, SRCCOPY);

    // Outer dark border + inner white border around the 11x11 zoomed grid.
    RECT outer = { 0, 0, WB_LOUPE_BOX_W, WB_LOUPE_BOX_W };
    RECT inner = { 1, 1, WB_LOUPE_BOX_W - 1, WB_LOUPE_BOX_W - 1 };
    wb_color_fill_rect(dc, &outer, RGB(24, 24, 27));
    wb_color_fill_rect(dc, &inner, RGB(255, 255, 255));

    int half = WB_LOUPE_CELLS / 2;
    for (int gy = 0; gy < WB_LOUPE_CELLS; gy++) {
        for (int gx = 0; gx < WB_LOUPE_CELLS; gx++) {
            uint32_t rgb = wb_color_sample_bgra(p->bits, p->vw, p->vh,
                                                p->cx + (gx - half), p->cy + (gy - half));
            RECT cell = {
                WB_LOUPE_PAD + gx * WB_LOUPE_ZOOM,
                WB_LOUPE_PAD + gy * WB_LOUPE_ZOOM,
                WB_LOUPE_PAD + (gx + 1) * WB_LOUPE_ZOOM,
                WB_LOUPE_PAD + (gy + 1) * WB_LOUPE_ZOOM,
            };
            COLORREF c = RGB((rgb >> 16) & 0xFFu, (rgb >> 8) & 0xFFu, rgb & 0xFFu);
            wb_color_fill_rect(dc, &cell, c);
        }
    }

    // Double-ring crosshair around the center pixel so it reads on light and dark surfaces.
    int c0 = WB_LOUPE_PAD + half * WB_LOUPE_ZOOM;
    RECT ring_out = { c0 - 1, c0 - 1, c0 + WB_LOUPE_ZOOM + 1, c0 + WB_LOUPE_ZOOM + 1 };
    RECT ring_in = { c0, c0, c0 + WB_LOUPE_ZOOM, c0 + WB_LOUPE_ZOOM };
    (void)FrameRect(dc, &ring_out, (HBRUSH)GetStockObject(BLACK_BRUSH));
    (void)FrameRect(dc, &ring_in, (HBRUSH)GetStockObject(WHITE_BRUSH));

    // #RRGGBB pill with live color swatch underneath the loupe.
    int py = WB_LOUPE_BOX_W + WB_LOUPE_GAP;
    HBRUSH pill_br = CreateSolidBrush(RGB(24, 24, 27));
    HPEN pill_pen = CreatePen(PS_SOLID, 1, RGB(82, 82, 91));
    if (pill_br && pill_pen) {
        HGDIOBJ old_br = SelectObject(dc, pill_br);
        HGDIOBJ old_pen = SelectObject(dc, pill_pen);
        (void)RoundRect(dc, 0, py, WB_LOUPE_BOX_W, py + WB_LOUPE_PILL_H, 8, 8);
        if (old_br) SelectObject(dc, old_br);
        if (old_pen) SelectObject(dc, old_pen);
    }
    if (pill_br) DeleteObject(pill_br);
    if (pill_pen) DeleteObject(pill_pen);

    uint32_t center = wb_color_sample_bgra(p->bits, p->vw, p->vh, p->cx, p->cy);
    RECT sw_frame = { 8, py + 5, 22, py + 19 };
    RECT sw_fill = { 9, py + 6, 21, py + 18 };
    wb_color_fill_rect(dc, &sw_frame, RGB(212, 212, 216));
    wb_color_fill_rect(dc, &sw_fill, RGB((center >> 16) & 0xFFu, (center >> 8) & 0xFFu, center & 0xFFu));

    wchar_t label[8];
    wb_color_format_hex(center, label);
    RECT tr = { 26, py, WB_LOUPE_BOX_W - 6, py + WB_LOUPE_PILL_H };
    HGDIOBJ old_font = p->font ? SelectObject(dc, p->font) : NULL;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(250, 250, 250));
    (void)DrawTextW(dc, label, 7, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (old_font) SelectObject(dc, old_font);
}

// Wake GetMessageW on the dedicated picker thread even when cancelling from a non-queued
// message (WM_ACTIVATE, WM_ACTIVATEAPP, WM_CAPTURECHANGED, WM_CANCELMODE, WM_DISPLAYCHANGE,
// or a sent WM_CLOSE), which GetMessageW dispatches synchronously without returning.
static void wb_color_finish(WbColorPick *p) {
    if (!p->done) {
        p->done = true;
        PostQuitMessage(0);
    }
}

static LRESULT CALLBACK wb_color_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    WbColorPick *p = (WbColorPick *)GetWindowLongPtrW(w, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        p = (WbColorPick *)((CREATESTRUCTW *)lp)->lpCreateParams;
        SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)p);
    }
    if (!p) return DefWindowProcW(w, msg, wp, lp);
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEMOVE: {
            POINT pt;
            if (GetCursorPos(&pt)) {
                int nx = pt.x - p->vx;
                int ny = pt.y - p->vy;
                if (nx != p->cx || ny != p->cy) {
                    RECT old_r = p->loupe_rect;
                    p->cx = nx;
                    p->cy = ny;
                    p->loupe_rect = wb_color_loupe_rect(nx, ny, p->vw, p->vh);
                    (void)InvalidateRect(w, &old_r, FALSE);
                    (void)InvalidateRect(w, &p->loupe_rect, FALSE);
                }
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            POINT pt;
            if (!GetCursorPos(&pt)) {
                wb_color_finish(p);
                return 0;
            }
            p->cx = pt.x - p->vx;
            p->cy = pt.y - p->vy;
            p->picked_rgb = wb_color_sample_bgra(p->bits, p->vw, p->vh, p->cx, p->cy);
            p->pressing = true;
            // Hold capture until WM_LBUTTONUP so neither down nor up leaks to the app below.
            SetCapture(w);
            if (GetCapture() != w) {
                p->accepted = true;
                wb_color_finish(p);
            }
            return 0;
        }
        case WM_LBUTTONUP:
            if (p->pressing) {
                p->accepted = true;
                wb_color_finish(p);
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (p->pressing && !p->accepted) wb_color_finish(p);
            return 0;
        case WM_KEYDOWN:
            if (wp != VK_ESCAPE) break;
            wb_color_finish(p);
            return 0;
        case WM_ACTIVATE:
            if (p->shown && LOWORD(wp) == WA_INACTIVE) {
                wb_color_finish(p);
                return 0;
            }
            break;
        case WM_ACTIVATEAPP:
            if (p->shown && !wp) {
                wb_color_finish(p);
                return 0;
            }
            break;
        case WM_RBUTTONDOWN:
        case WM_CANCELMODE:
        case WM_DISPLAYCHANGE:
        case WM_CLOSE:
        case WM_TIMER:
            wb_color_finish(p);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(w, &ps);
            RECT lr = p->loupe_rect;
            RECT inter;
            bool draw_loupe = IntersectRect(&inter, &ps.rcPaint, &lr) != FALSE;
            int saved = SaveDC(dc);
            if (draw_loupe) (void)ExcludeClipRect(dc, lr.left, lr.top, lr.right, lr.bottom);
            (void)BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top,
                         ps.rcPaint.right - ps.rcPaint.left,
                         ps.rcPaint.bottom - ps.rcPaint.top,
                         p->cap_dc, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
            if (saved) (void)RestoreDC(dc, saved);
            if (draw_loupe) {
                wb_color_render_loupe(p, lr);
                (void)BitBlt(dc, inter.left, inter.top,
                             inter.right - inter.left, inter.bottom - inter.top,
                             p->loupe_dc, inter.left - lr.left, inter.top - lr.top, SRCCOPY);
            }
            EndPaint(w, &ps);
            return 0;
        }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static bool wb_color_pick(int32_t *out_rgb) {
    (void)SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return false;

    HDC screen_dc = GetDC(NULL);
    if (!screen_dc) return false;
    HDC cap_dc = CreateCompatibleDC(screen_dc);
    HDC loupe_dc = CreateCompatibleDC(screen_dc);
    HBITMAP cap_bmp = NULL, loupe_bmp = NULL;
    HGDIOBJ old_cap = NULL, old_loupe = NULL;
    void *bits = NULL;
    bool captured = false;

    if (cap_dc && loupe_dc) {
        BITMAPINFO bmi;
        memset(&bmi, 0, sizeof(bmi));
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = (LONG)vw;
        bmi.bmiHeader.biHeight = -(LONG)vh;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        cap_bmp = CreateDIBSection(cap_dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0u);
        loupe_bmp = CreateCompatibleBitmap(screen_dc, WB_LOUPE_BOX_W, WB_LOUPE_BOX_H);
        if (cap_bmp && bits && loupe_bmp) {
            old_cap = SelectObject(cap_dc, cap_bmp);
            old_loupe = SelectObject(loupe_dc, loupe_bmp);
            if (old_cap && old_loupe &&
                BitBlt(cap_dc, 0, 0, vw, vh, screen_dc, vx, vy, SRCCOPY | CAPTUREBLT)) {
                GdiFlush();
                captured = true;
            }
        }
    }
    ReleaseDC(NULL, screen_dc);

    bool ok = false;
    HFONT font = NULL;
    if (captured) {
        font = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
        HINSTANCE inst = GetModuleHandleW(NULL);
        WNDCLASSW cls = {
            .lpfnWndProc = wb_color_proc,
            .hInstance = inst,
            .hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32515)),
            .lpszClassName = L"Switchblade.ColorPicker",
        };
        if (RegisterClassW(&cls) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            POINT pt = { vx + vw / 2, vy + vh / 2 };
            (void)GetCursorPos(&pt);
            WbColorPick p;
            memset(&p, 0, sizeof(p));
            p.vx = vx; p.vy = vy; p.vw = vw; p.vh = vh;
            p.cx = pt.x - vx;
            p.cy = pt.y - vy;
            p.loupe_rect = wb_color_loupe_rect(p.cx, p.cy, vw, vh);
            p.bits = (const uint8_t *)bits;
            p.cap_dc = cap_dc;
            p.loupe_dc = loupe_dc;
            p.font = font;

            HWND w = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                cls.lpszClassName, L"Switchblade - Pick color (Esc to cancel)",
                WS_POPUP, vx, vy, vw, vh, NULL, NULL, inst, &p);
            if (w) {
                if (SetTimer(w, 1u, 120000u, NULL)) {
                    ShowWindow(w, SW_SHOW);
                    (void)UpdateWindow(w);
                    if (!SetForegroundWindow(w) && GetForegroundWindow() != w) {
                        p.done = true;
                    } else {
                        (void)SetFocus(w);
                        p.shown = true;
                    }
                    MSG msg;
                    while (!p.done && GetMessageW(&msg, NULL, 0u, 0u) > 0) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                }
                if (GetCapture() == w) ReleaseCapture();
                DestroyWindow(w);
                if (p.accepted) {
                    *out_rgb = (int32_t)p.picked_rgb;
                    ok = true;
                }
            }
        }
    }

    if (font) DeleteObject(font);
    if (old_loupe) SelectObject(loupe_dc, old_loupe);
    if (old_cap) SelectObject(cap_dc, old_cap);
    if (loupe_bmp) DeleteObject(loupe_bmp);
    if (cap_bmp) DeleteObject(cap_bmp);
    if (loupe_dc) DeleteDC(loupe_dc);
    if (cap_dc) DeleteDC(cap_dc);
    return ok;
}

static DWORD WINAPI wb_color_thread(LPVOID ptr) {
    WbColorJob *j = (WbColorJob *)ptr;
    uint64_t host = j->host;
    free(j);
    int32_t packed = 0;
    bool picked = wb_color_pick(&packed);
    InterlockedExchange(&g_color_picker_busy, 0);
    if (picked) wb_post_menu(host, SWITCHBLADE_MENU_COLOR_PICKED, packed);
    else wb_post_menu(host, SWITCHBLADE_MENU_COLOR_CANCELLED, 0);
    return 0u;
}

uint64_t switchblade_mac_pick_color(uint64_t h) {
    if (h == 0u) return 0u;
    if (InterlockedCompareExchange(&g_color_picker_busy, 1, 0) != 0) return 0u;
    WbColorJob *j = (WbColorJob *)malloc(sizeof(WbColorJob));
    if (!j) {
        InterlockedExchange(&g_color_picker_busy, 0);
        return 0u;
    }
    j->host = h;
    HANDLE th = CreateThread(NULL, 0u, wb_color_thread, j, 0u, NULL);
    if (!th) {
        free(j);
        InterlockedExchange(&g_color_picker_busy, 0);
        return 0u;
    }
    CloseHandle(th);
    return 1u;
}

// ---------------------------------------------------------------------------
// OCR lives in ocr_win.c (Windows.Media.Ocr via the WinRT C ABI); this slice does not define it.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// system_command
// ---------------------------------------------------------------------------
static SRWLOCK g_sys_lock = SRWLOCK_INIT;
static bool g_keep_awake = false;

static uint64_t wb_keep_awake_status(void) {
    AcquireSRWLockShared(&g_sys_lock);
    bool on = g_keep_awake;
    ReleaseSRWLockShared(&g_sys_lock);
    return on ? 1u : 0u;
}

static uint64_t wb_keep_awake_toggle(void) {
    AcquireSRWLockExclusive(&g_sys_lock);
    uint64_t out = 0u;
    if (g_keep_awake) {
        if (SetThreadExecutionState(ES_CONTINUOUS)) {
            g_keep_awake = false;
            out = 1u;
        }
    } else {
        if (SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED) != 0u) {
            g_keep_awake = true;
            out = 2u;
        }
    }
    ReleaseSRWLockExclusive(&g_sys_lock);
    return out;
}

static bool wb_hidden_files_show(void) {
    HKEY key = NULL;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER,
                            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
                            0u, KEY_READ, &key);
    if (rc != ERROR_SUCCESS) return false;
    DWORD value = 2u, size = sizeof(value), type = 0u;
    rc = RegQueryValueExW(key, L"Hidden", NULL, &type, (LPBYTE)&value, &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || size != sizeof(value)) return false;
    return value == 1u;
}

static uint64_t wb_hidden_files_status(void) {
    return wb_hidden_files_show() ? 2u : 1u;
}

static void wb_refresh_explorer_windows(void) {
    HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool uninit = SUCCEEDED(init);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) return;

    IShellWindows *windows = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_ShellWindows, NULL, CLSCTX_ALL,
                                   &IID_IShellWindows, (void **)&windows)) && windows) {
        long count = 0;
        if (SUCCEEDED(windows->lpVtbl->get_Count(windows, &count))) {
            for (long i = 0; i < count; i++) {
                VARIANT idx;
                VariantInit(&idx);
                idx.vt = VT_I4;
                idx.lVal = i;
                IDispatch *disp = NULL;
                if (SUCCEEDED(windows->lpVtbl->Item(windows, idx, &disp)) && disp) {
                    IServiceProvider *sp = NULL;
                    if (SUCCEEDED(disp->lpVtbl->QueryInterface(disp, &IID_IServiceProvider, (void **)&sp)) && sp) {
                        IShellBrowser *browser = NULL;
                        if (SUCCEEDED(sp->lpVtbl->QueryService(sp, &SID_STopLevelBrowser,
                                                               &IID_IShellBrowser, (void **)&browser)) && browser) {
                            IShellView *view = NULL;
                            if (SUCCEEDED(browser->lpVtbl->QueryActiveShellView(browser, &view)) && view) {
                                (void)view->lpVtbl->Refresh(view);
                                view->lpVtbl->Release(view);
                            }
                            browser->lpVtbl->Release(browser);
                        }
                        sp->lpVtbl->Release(sp);
                    }
                    disp->lpVtbl->Release(disp);
                }
            }
        }
        windows->lpVtbl->Release(windows);
    }
    if (uninit) CoUninitialize();
}

static uint64_t wb_hidden_files_toggle(void) {
    bool show = !wb_hidden_files_show();
    HKEY key = NULL;
    LONG rc = RegCreateKeyExW(HKEY_CURRENT_USER,
                              L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
                              0u, NULL, 0u, KEY_SET_VALUE, NULL, &key, NULL);
    if (rc != ERROR_SUCCESS) return 0u;
    DWORD value = show ? 1u : 2u;
    rc = RegSetValueExW(key, L"Hidden", 0u, REG_DWORD, (const BYTE *)&value, sizeof(value));
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) return 0u;
    SHELLSTATE ss;
    memset(&ss, 0, sizeof(ss));
    // fShowAllObjects is a signed 1-bit BOOL bitfield; -1 sets the bit without truncation.
    ss.fShowAllObjects = show ? -1 : 0;
    SHGetSetSettings(&ss, SSF_SHOWALLOBJECTS, TRUE);
    (void)SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0u,
                              (LPARAM)L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
                              SMTO_ABORTIFHUNG, 1000u, NULL);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
    wb_refresh_explorer_windows();
    return show ? 2u : 1u;
}

// SetSuspendState lives in powrprof.dll; loaded dynamically so the portable link line stays small.
typedef BOOLEAN (WINAPI *WbSetSuspendStateFn)(BOOLEAN, BOOLEAN, BOOLEAN);

static BOOLEAN wb_set_suspend_state(void) {
    HMODULE mod = LoadLibraryExW(L"powrprof.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return FALSE;
    WbSetSuspendStateFn fn = (WbSetSuspendStateFn)(void *)GetProcAddress(mod, "SetSuspendState");
    BOOLEAN ok = fn ? fn(FALSE, TRUE, FALSE) : FALSE;
    FreeLibrary(mod);
    return ok;
}

static bool wb_shutdown_privilege(void) {
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    TOKEN_PRIVILEGES tp;
    memset(&tp, 0, sizeof(tp));
    tp.PrivilegeCount = 1u;
    if (!LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege", &tp.Privileges[0].Luid)) {
        CloseHandle(token);
        return false;
    }
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    SetLastError(ERROR_SUCCESS);
    BOOL ok = AdjustTokenPrivileges(token, FALSE, &tp, 0u, NULL, NULL);
    DWORD err = GetLastError();
    CloseHandle(token);
    return ok != FALSE && err == ERROR_SUCCESS;
}

extern uint64_t switchblade_win_toggle_mic_mute(void);
// ---------------------------------------------------------------------------
// Windows session actions: monitors, screen saver, theme, desktop and disk eject
// ---------------------------------------------------------------------------

// SC_MONITORPOWER turns the displays off; the shell handles it for a broadcast.
static bool wb_sleep_displays(void) {
    DWORD_PTR result = 0u;
    LRESULT sent = SendMessageTimeoutW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER,
                                       (LPARAM)2, SMTO_ABORTIFHUNG, 1500u, &result);
    return sent != 0;
}

// Ensure a REG_SZ / REG_EXPAND_SZ buffer returned by RegQueryValueExW is NUL-terminated without
// trimming the final character of an unterminated value. Returns false when empty or full without NUL.
static bool wb_reg_sz_terminate(wchar_t *buf, size_t cap_chars, DWORD byte_size) {
    if (!buf || cap_chars == 0u) return false;
    if (byte_size < sizeof(wchar_t)) {
        buf[0] = L'\0';
        return false;
    }
    size_t chars = (size_t)byte_size / sizeof(wchar_t);
    if (chars > cap_chars) {
        buf[0] = L'\0';
        return false;
    }
    while (chars > 0u && buf[chars - 1u] == L'\0') chars--;
    if (chars >= cap_chars) {
        buf[0] = L'\0';
        return false;
    }
    buf[chars] = L'\0';
    return chars > 0u;
}

// Start the user's configured .scr in screensaver mode; false when none is configured.
static bool wb_start_screensaver(void) {
    wchar_t path[1024];
    path[0] = 0;
    HKEY key = NULL;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", 0u, KEY_READ, &key);
    if (rc == ERROR_SUCCESS) {
        DWORD type = 0u, size = (DWORD)(sizeof(path) - sizeof(wchar_t));
        rc = RegQueryValueExW(key, L"SCRNSAVE.EXE", NULL, &type, (LPBYTE)path, &size);
        RegCloseKey(key);
        if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) ||
            !wb_reg_sz_terminate(path, sizeof(path) / sizeof(path[0]), size)) {
            path[0] = 0;
        } else if (type == REG_EXPAND_SZ) {
            wchar_t expanded[1024];
            DWORD n = ExpandEnvironmentStringsW(path, expanded, 1024u);
            if (n > 0u && n <= 1024u) {
                memcpy(path, expanded, (size_t)n * sizeof(wchar_t));
                path[1023] = 0;
            }
        }
    }
    if (path[0]) {
        DWORD attrs = GetFileAttributesW(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            SHELLEXECUTEINFOW ei;
            memset(&ei, 0, sizeof(ei));
            ei.cbSize = sizeof(ei);
            ei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
            ei.lpVerb = L"open";
            ei.lpFile = path;
            ei.lpParameters = L"/s";
            ei.nShow = SW_SHOWNORMAL;
            return ShellExecuteExW(&ei) != FALSE;
        }
    }
    return false;
}

static bool wb_personalize_read(const wchar_t *name, DWORD *out) {
    HKEY key = NULL;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER,
                            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                            0u, KEY_READ, &key);
    if (rc != ERROR_SUCCESS) return false;
    DWORD value = 0u, size = sizeof(value), type = 0u;
    rc = RegQueryValueExW(key, name, NULL, &type, (LPBYTE)&value, &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || size != sizeof(value)) return false;
    *out = value;
    return true;
}

static bool wb_personalize_write(const wchar_t *name, DWORD value) {
    HKEY key = NULL;
    LONG rc = RegCreateKeyExW(HKEY_CURRENT_USER,
                              L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                              0u, NULL, 0u, KEY_SET_VALUE, NULL, &key, NULL);
    if (rc != ERROR_SUCCESS) return false;
    rc = RegSetValueExW(key, name, 0u, REG_DWORD, (const BYTE *)&value, sizeof(value));
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

// Toggle app and system light mode together, then tell running apps the immersive theme changed.
static bool wb_toggle_dark_mode(void) {
    DWORD apps = 1u;
    bool have = wb_personalize_read(L"AppsUseLightTheme", &apps);
    bool dark = have && apps == 0u;
    DWORD light = dark ? 1u : 0u;
    if (!wb_personalize_write(L"AppsUseLightTheme", light)) return false;
    (void)wb_personalize_write(L"SystemUsesLightTheme", light);
    (void)SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0u,
                              (LPARAM)L"ImmersiveColorSet", SMTO_ABORTIFHUNG, 1500u, NULL);
    return true;
}

// Shell.Application.ToggleDesktop is the documented Show Desktop entry point; Win+D is the
// supported keyboard fallback when the shell's COM object is unavailable.
static bool wb_toggle_desktop_com(void) {
    HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool uninit = SUCCEEDED(init);
    CLSID clsid;
    IDispatch *dispatch = NULL;
    bool ok = false;
    if (SUCCEEDED(CLSIDFromProgID(L"Shell.Application", &clsid)) &&
        SUCCEEDED(CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &IID_IDispatch, (void **)&dispatch)) &&
        dispatch) {
        OLECHAR name[] = L"ToggleDesktop";
        LPOLESTR names[1] = { name };
        DISPID id = 0;
        if (SUCCEEDED(dispatch->lpVtbl->GetIDsOfNames(dispatch, &IID_NULL, names, 1, LOCALE_USER_DEFAULT, &id))) {
            DISPPARAMS args;
            VARIANT result;
            memset(&args, 0, sizeof(args));
            VariantInit(&result);
            ok = SUCCEEDED(dispatch->lpVtbl->Invoke(dispatch, id, &IID_NULL, LOCALE_USER_DEFAULT,
                                                    DISPATCH_METHOD, &args, &result, NULL, NULL));
            VariantClear(&result);
        }
        dispatch->lpVtbl->Release(dispatch);
    }
    if (uninit) CoUninitialize();
    return ok;
}

static bool wb_toggle_desktop_keys(void) {
    INPUT in[4];
    memset(in, 0, sizeof(in));
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = VK_LWIN;
    in[1].type = INPUT_KEYBOARD;
    in[1].ki.wVk = (WORD)'D';
    in[2].type = INPUT_KEYBOARD;
    in[2].ki.wVk = (WORD)'D';
    in[2].ki.dwFlags = KEYEVENTF_KEYUP;
    in[3].type = INPUT_KEYBOARD;
    in[3].ki.wVk = VK_LWIN;
    in[3].ki.dwFlags = KEYEVENTF_KEYUP;
    if (SendInput(4u, in, (int)sizeof(INPUT)) == 4u) return true;
    // A partial injection can leave Win or D down; release both before reporting failure.
    INPUT up[2];
    memset(up, 0, sizeof(up));
    up[0].type = INPUT_KEYBOARD;
    up[0].ki.wVk = (WORD)'D';
    up[0].ki.dwFlags = KEYEVENTF_KEYUP;
    up[1].type = INPUT_KEYBOARD;
    up[1].ki.wVk = VK_LWIN;
    up[1].ki.dwFlags = KEYEVENTF_KEYUP;
    (void)SendInput(2u, up, (int)sizeof(INPUT));
    return false;
}

static bool wb_toggle_desktop(void) {
    return wb_toggle_desktop_com() || wb_toggle_desktop_keys();
}

static bool wb_volume_is_usb(wchar_t letter) {
    wchar_t dev[7] = { L'\\', L'\\', L'.', L'\\', letter, L':', 0 };
    HANDLE h = CreateFileW(dev, 0u, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    STORAGE_PROPERTY_QUERY query;
    memset(&query, 0, sizeof(query));
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    BYTE desc[1024];
    DWORD bytes = 0u;
    bool usb = false;
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &query, (DWORD)sizeof(query),
                        desc, (DWORD)sizeof(desc), &bytes, NULL) &&
        bytes >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        const STORAGE_DEVICE_DESCRIPTOR *d = (const STORAGE_DEVICE_DESCRIPTOR *)(const void *)desc;
        usb = d->BusType == BusTypeUsb;
    }
    CloseHandle(h);
    return usb;
}

typedef HDEVINFO (WINAPI *WbSetupDiGetClassDevsWFn)(const GUID *, PCWSTR, HWND, DWORD);
typedef BOOL (WINAPI *WbSetupDiEnumDeviceInterfacesFn)(HDEVINFO, PSP_DEVINFO_DATA, const GUID *, DWORD, PSP_DEVICE_INTERFACE_DATA);
typedef BOOL (WINAPI *WbSetupDiGetDeviceInterfaceDetailWFn)(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_W, DWORD, PDWORD, PSP_DEVINFO_DATA);
typedef BOOL (WINAPI *WbSetupDiDestroyDeviceInfoListFn)(HDEVINFO);
typedef CONFIGRET (WINAPI *WbCmGetParentFn)(PDEVINST, DEVINST, ULONG);
typedef CONFIGRET (WINAPI *WbCmRequestDeviceEjectWFn)(DEVINST, PPNP_VETO_TYPE, PWSTR, ULONG, ULONG);

static bool wb_storage_device_number(const wchar_t *path, STORAGE_DEVICE_NUMBER *out) {
    HANDLE h = CreateFileW(path, 0u, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD bytes = 0u;
    memset(out, 0, sizeof(*out));
    bool ok = DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0u,
                              out, (DWORD)sizeof(*out), &bytes, NULL) != FALSE;
    CloseHandle(h);
    return ok;
}

// Safely eject a disk via CfgMgr32/SetupAPI so non-admin USB drives eject cleanly. Both DLLs are
// loaded from System32 at runtime to keep package.blood and standalone test link lines unchanged.
static bool wb_eject_volume_cm(wchar_t letter, bool is_usb) {
    static const GUID k_devinterface_disk = {
        0x53f56307u, 0xb6bfu, 0x11d0u, { 0x94u, 0xf2u, 0x00u, 0xa0u, 0xc9u, 0x1eu, 0xfbu, 0x8bu }
    };
    wchar_t dev[7] = { L'\\', L'\\', L'.', L'\\', letter, L':', 0 };
    STORAGE_DEVICE_NUMBER target;
    if (!wb_storage_device_number(dev, &target)) return false;

    HMODULE setupapi = LoadLibraryExW(L"setupapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE cfgmgr = LoadLibraryExW(L"cfgmgr32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!setupapi || !cfgmgr) {
        if (setupapi) FreeLibrary(setupapi);
        if (cfgmgr) FreeLibrary(cfgmgr);
        return false;
    }
    WbSetupDiGetClassDevsWFn get_devs =
        (WbSetupDiGetClassDevsWFn)(void *)GetProcAddress(setupapi, "SetupDiGetClassDevsW");
    WbSetupDiEnumDeviceInterfacesFn enum_if =
        (WbSetupDiEnumDeviceInterfacesFn)(void *)GetProcAddress(setupapi, "SetupDiEnumDeviceInterfaces");
    WbSetupDiGetDeviceInterfaceDetailWFn get_detail =
        (WbSetupDiGetDeviceInterfaceDetailWFn)(void *)GetProcAddress(setupapi, "SetupDiGetDeviceInterfaceDetailW");
    WbSetupDiDestroyDeviceInfoListFn destroy_devs =
        (WbSetupDiDestroyDeviceInfoListFn)(void *)GetProcAddress(setupapi, "SetupDiDestroyDeviceInfoList");
    WbCmGetParentFn cm_parent =
        (WbCmGetParentFn)(void *)GetProcAddress(cfgmgr, "CM_Get_Parent");
    WbCmRequestDeviceEjectWFn cm_eject =
        (WbCmRequestDeviceEjectWFn)(void *)GetProcAddress(cfgmgr, "CM_Request_Device_EjectW");

    bool ejected = false;
    if (get_devs && enum_if && get_detail && destroy_devs && cm_parent && cm_eject) {
        HDEVINFO devs = get_devs(&k_devinterface_disk, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (devs != INVALID_HANDLE_VALUE) {
            DEVINST devinst = 0u;
            SP_DEVICE_INTERFACE_DATA ifdata;
            memset(&ifdata, 0, sizeof(ifdata));
            ifdata.cbSize = (DWORD)sizeof(ifdata);
            for (DWORD i = 0u; enum_if(devs, NULL, &k_devinterface_disk, i, &ifdata); i++) {
                DWORD need = 0u;
                (void)get_detail(devs, &ifdata, NULL, 0u, &need, NULL);
                if (need < (DWORD)sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
                SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)malloc(need);
                if (!detail) break;
                detail->cbSize = (DWORD)sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
                SP_DEVINFO_DATA devinfo;
                memset(&devinfo, 0, sizeof(devinfo));
                devinfo.cbSize = (DWORD)sizeof(devinfo);
                STORAGE_DEVICE_NUMBER cand;
                if (get_detail(devs, &ifdata, detail, need, NULL, &devinfo) &&
                    wb_storage_device_number(detail->DevicePath, &cand) &&
                    cand.DeviceType == target.DeviceType &&
                    cand.DeviceNumber == target.DeviceNumber) {
                    devinst = devinfo.DevInst;
                    free(detail);
                    break;
                }
                free(detail);
            }
            (void)destroy_devs(devs);

            if (devinst != 0u) {
                DEVINST eject_inst = devinst;
                if (is_usb) {
                    DEVINST parent = 0u;
                    if (cm_parent(&parent, devinst, 0u) == CR_SUCCESS && parent != 0u) {
                        eject_inst = parent;
                    }
                }
                PNP_VETO_TYPE veto = PNP_VetoTypeUnknown;
                wchar_t veto_name[MAX_PATH] = { 0 };
                CONFIGRET cr = cm_eject(eject_inst, &veto, veto_name, MAX_PATH, 0u);
                ejected = (cr == CR_SUCCESS && veto == PNP_VetoTypeUnknown);
            }
        }
    }
    FreeLibrary(cfgmgr);
    FreeLibrary(setupapi);
    return ejected;
}

// Lock and dismount the volume so no file writes race the eject, request media ejection, then
// always unlock. Anything in use refuses the lock and is left untouched: no forced removal.
static bool wb_eject_volume(wchar_t letter, UINT drive_type, bool is_usb) {
    if (drive_type != DRIVE_CDROM && wb_eject_volume_cm(letter, is_usb)) return true;
    wchar_t dev[7] = { L'\\', L'\\', L'.', L'\\', letter, L':', 0 };
    HANDLE h = CreateFileW(dev, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileW(dev, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0u, NULL);
    }
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileW(dev, 0u, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0u, NULL);
    }
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD bytes = 0u;
    if (!DeviceIoControl(h, FSCTL_LOCK_VOLUME, NULL, 0u, NULL, 0u, &bytes, NULL)) {
        CloseHandle(h);
        return false;
    }
    bool ejected = false;
    if (DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, NULL, 0u, NULL, 0u, &bytes, NULL)) {
        ejected = DeviceIoControl(h, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0u, NULL, 0u, &bytes, NULL) != 0;
    }
    (void)DeviceIoControl(h, FSCTL_UNLOCK_VOLUME, NULL, 0u, NULL, 0u, &bytes, NULL);
    CloseHandle(h);
    return ejected;
}

#ifdef SCRIPTS_WIN_TEST_HOOKS
static uint64_t wb_active_host(void) { return 0u; }
#else
// Defined by panel_win.c; plain strong extern so COFF/lld-link never resolves a weak-extern NULL.
extern uint64_t switchblade_win_active_host(void);
static uint64_t wb_active_host(void) { return switchblade_win_active_host(); }
#endif

// Count and eject every removable volume plus external USB fixed disks, never the system drive.
// Reports refused (e.g. in-use) drives via SWITCHBLADE_MENU_EJECT_FAILED, matching macOS (#1342).
static uint64_t wb_eject_all_disks(void) {
    DWORD mask = GetLogicalDrives();
    wchar_t windir[MAX_PATH];
    wchar_t system_letter = 0;
    if (GetWindowsDirectoryW(windir, MAX_PATH) > 0u) system_letter = (wchar_t)towupper(windir[0]);
    uint64_t ejected = 0u;
    uint64_t failed = 0u;
    for (wchar_t letter = L'A'; letter <= L'Z'; letter++) {
        if ((mask & (1u << (unsigned)(letter - L'A'))) == 0u) continue;
        if (letter == system_letter) continue;
        wchar_t root[4] = { letter, L':', L'\\', 0 };
        UINT type = GetDriveTypeW(root);
        bool is_usb = (type == DRIVE_REMOVABLE || type == DRIVE_FIXED) ? wb_volume_is_usb(letter) : false;
        bool candidate = type == DRIVE_REMOVABLE || type == DRIVE_CDROM || (type == DRIVE_FIXED && is_usb);
        if (!candidate) continue;
        if (wb_eject_volume(letter, type, is_usb)) ejected++;
        else failed++;
    }
    int32_t failed_ev = 0;
    uint64_t rc = wb_eject_summary(ejected, failed, &failed_ev);
    if (failed_ev > 0) {
        uint64_t live = wb_active_host();
        if (live != 0u) (void)wb_post_menu(live, SWITCHBLADE_MENU_EJECT_FAILED, failed_ev);
    }
    return rc;
}

static uint64_t wb_empty_recycle_bin(void) {
    SHQUERYRBINFO info;
    memset(&info, 0, sizeof(info));
    info.cbSize = (DWORD)sizeof(info);
    if (SUCCEEDED(SHQueryRecycleBinW(NULL, &info)) && info.i64NumItems == 0) {
        return 1u;
    }
    // Switchblade already prompts its own confirmation before invoking this op.
    HRESULT hr = SHEmptyRecycleBinW(NULL, NULL, SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI);
    if (SUCCEEDED(hr)) return 1u;
    if (hr == E_UNEXPECTED) {
        memset(&info, 0, sizeof(info));
        info.cbSize = (DWORD)sizeof(info);
        if (SUCCEEDED(SHQueryRecycleBinW(NULL, &info)) && info.i64NumItems == 0) {
            return 1u;
        }
    }
    return 0u;
}

#define WB_RUN_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define WB_STARTUP_APPROVED_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"
#define WB_RUN_VAL L"Switchblade"

// Windows Settings and Task Manager mark a StartupApproved\Run entry disabled by setting bit 0.
static bool wb_startup_approved_disabled(const uint8_t *data, size_t len) {
    return data != NULL && len >= 1u && (data[0] & 1u) != 0u;
}

static bool wb_run_cmd_matches_exe(const wchar_t *cmd, const wchar_t *exe) {
    if (!cmd || !exe || !exe[0]) return false;
    while (*cmd == L' ' || *cmd == L'\t') cmd++;
    if (!*cmd) return false;
    const wchar_t *start = cmd;
    size_t len = 0u;
    if (*cmd == L'"') {
        start = cmd + 1;
        const wchar_t *end = wcschr(start, L'"');
        if (!end || (end[1] != 0 && end[1] != L' ' && end[1] != L'\t')) return false;
        len = (size_t)(end - start);
    } else {
        const wchar_t *end = cmd;
        while (*end && *end != L' ' && *end != L'\t') end++;
        len = (size_t)(end - start);
    }
    size_t exe_len = wcslen(exe);
    if (len == 0u || len != exe_len) return false;
    for (size_t i = 0u; i < len; i++) {
        wchar_t a = start[i] == L'/' ? L'\\' : start[i];
        wchar_t b = exe[i] == L'/' ? L'\\' : exe[i];
        if (CompareStringOrdinal(&a, 1, &b, 1, TRUE) != CSTR_EQUAL) return false;
    }
    return true;
}

static bool wb_startup_approved_read_disabled(HKEY hk) {
    uint8_t stack[64];
    DWORD type = 0u, sz = (DWORD)sizeof(stack);
    LSTATUS st = RegQueryValueExW(hk, WB_RUN_VAL, NULL, &type, stack, &sz);
    if (st == ERROR_SUCCESS) {
        return type == REG_BINARY && wb_startup_approved_disabled(stack, (size_t)sz);
    }
    if (st == ERROR_MORE_DATA && type == REG_BINARY && sz > 0u) {
        uint8_t *buf = (uint8_t *)malloc(sz);
        if (!buf) return false;
        bool dis = RegQueryValueExW(hk, WB_RUN_VAL, NULL, &type, buf, &sz) == ERROR_SUCCESS &&
                   type == REG_BINARY && wb_startup_approved_disabled(buf, (size_t)sz);
        free(buf);
        return dis;
    }
    return false;
}

static uint64_t wb_login_item_status(void) {
    wchar_t cmd[MAX_PATH * 4 + 64];
    DWORD type = 0u, sz = (DWORD)sizeof(cmd);
    LSTATUS st = RegGetValueW(HKEY_CURRENT_USER, WB_RUN_KEY, WB_RUN_VAL, RRF_RT_REG_SZ, &type, cmd, &sz);
    if (st == ERROR_FILE_NOT_FOUND) return 1u; // Off
    if (st != ERROR_SUCCESS) return 0u;
    if (sz <= sizeof(wchar_t) || !cmd[0]) return 1u; // Off

    wchar_t exe[MAX_PATH * 4];
    DWORD en = GetModuleFileNameW(NULL, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
    if (en == 0u || en >= (DWORD)(sizeof(exe) / sizeof(exe[0]))) return 0u;
    if (!wb_run_cmd_matches_exe(cmd, exe)) return 1u; // Off (points at another executable)

    HKEY ahk = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, WB_STARTUP_APPROVED_KEY, 0u, KEY_QUERY_VALUE, &ahk) == ERROR_SUCCESS) {
        bool disabled = wb_startup_approved_read_disabled(ahk);
        RegCloseKey(ahk);
        if (disabled) return 1u; // Disabled in Windows Settings / Task Manager
    }
    return 2u; // On
}

static uint64_t wb_login_item_set(bool enable) {
    HKEY hk = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, WB_RUN_KEY, 0u, NULL, 0u, KEY_SET_VALUE | KEY_QUERY_VALUE,
                        NULL, &hk, NULL) != ERROR_SUCCESS) {
        return 0u;
    }
    uint64_t rc = 0u;
    if (!enable) {
        LSTATUS st = RegDeleteValueW(hk, WB_RUN_VAL);
        if (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND) rc = 1u;
    } else {
        wchar_t exe[MAX_PATH * 4];
        DWORD n = GetModuleFileNameW(NULL, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
        if (n > 0u && n < (DWORD)(sizeof(exe) / sizeof(exe[0])) - 20u) {
            wchar_t cmd[MAX_PATH * 4 + 24];
            int w = _snwprintf(cmd, sizeof(cmd) / sizeof(cmd[0]), L"\"%s\" --background", exe);
            if (w > 0 && (size_t)w < sizeof(cmd) / sizeof(cmd[0])) {
                DWORD bytes = (DWORD)(((size_t)w + 1u) * sizeof(wchar_t));
                if (RegSetValueExW(hk, WB_RUN_VAL, 0u, REG_SZ, (const BYTE *)cmd, bytes) == ERROR_SUCCESS) {
                    rc = 2u;
                    HKEY ahk = NULL;
                    LSTATUS ast = RegOpenKeyExW(HKEY_CURRENT_USER, WB_STARTUP_APPROVED_KEY, 0u,
                                                KEY_QUERY_VALUE | KEY_SET_VALUE, &ahk);
                    if (ast == ERROR_SUCCESS) {
                        if (wb_startup_approved_read_disabled(ahk)) {
                            LSTATUS dst = RegDeleteValueW(ahk, WB_RUN_VAL);
                            if (dst != ERROR_SUCCESS && dst != ERROR_FILE_NOT_FOUND) rc = 0u;
                        }
                        RegCloseKey(ahk);
                    }
                }
            }
        }
    }
    RegCloseKey(hk);
    return rc;
}

uint64_t switchblade_mac_system_command(uint64_t op) {
    switch (op) {
        case SWITCHBLADE_SYS_OP_KEEP_AWAKE_STATUS:
            return wb_keep_awake_status();
        case SWITCHBLADE_SYS_OP_KEEP_AWAKE_TOGGLE:
            return wb_keep_awake_toggle();
        case SWITCHBLADE_SYS_OP_HIDDEN_FILES_STATUS:
            return wb_hidden_files_status();
        case SWITCHBLADE_SYS_OP_HIDDEN_FILES_TOGGLE:
            return wb_hidden_files_toggle();
        case SWITCHBLADE_SYS_OP_MIC_MUTE_TOGGLE:
            return switchblade_win_toggle_mic_mute();
        case SWITCHBLADE_SYS_OP_EJECT_ALL_DISKS:
            return wb_eject_all_disks();
        case SWITCHBLADE_SYS_OP_DISMISS_NOTIFICATIONS:
            return 0u; // Windows has no supported toast-dismiss API
        case WB_SYS_OP_LOCK:
            return LockWorkStation() ? 1u : 0u;
        case WB_SYS_OP_SLEEP:
            (void)wb_shutdown_privilege();
            return wb_set_suspend_state() ? 1u : 0u;
        case WB_SYS_OP_RESTART:
            (void)wb_shutdown_privilege();
            return ExitWindowsEx(EWX_REBOOT | EWX_FORCEIFHUNG, 0u) ? 1u : 0u;
        case WB_SYS_OP_SHUTDOWN:
            (void)wb_shutdown_privilege();
            return ExitWindowsEx(EWX_POWEROFF | EWX_FORCEIFHUNG, 0u) ? 1u : 0u;
        case WB_SYS_OP_LOGOUT:
            (void)wb_shutdown_privilege();
            return ExitWindowsEx(EWX_LOGOFF | EWX_FORCEIFHUNG, 0u) ? 1u : 0u;
        case WB_SYS_OP_EMPTY_TRASH:
            return wb_empty_recycle_bin();
        case WB_SYS_OP_SLEEP_DISPLAYS:
            return wb_sleep_displays() ? 1u : 0u;
        case WB_SYS_OP_SCREENSAVER:
            return wb_start_screensaver() ? 1u : 0u;
        case WB_SYS_OP_DARK_MODE:
            return wb_toggle_dark_mode() ? 1u : 0u;
        case WB_SYS_OP_SHOW_DESKTOP:
            return wb_toggle_desktop() ? 1u : 0u;
        case SWITCHBLADE_SYS_OP_LOGIN_ITEM_STATUS:
            return wb_login_item_status();
        case SWITCHBLADE_SYS_OP_LOGIN_ITEM_ENABLE:
            return wb_login_item_set(true);
        case SWITCHBLADE_SYS_OP_LOGIN_ITEM_DISABLE:
            return wb_login_item_set(false);
        default:
            return 0u;
    }
}

// ---------------------------------------------------------------------------
// AF_UNIX control socket (ctl_start / take / reply / stop / call)
// ---------------------------------------------------------------------------
static SRWLOCK g_ctl_lock = SRWLOCK_INIT;
static SOCKET g_ctl_listen = INVALID_SOCKET;
static volatile LONG g_ctl_stop = 0;
static volatile LONG g_ctl_generation = 0;
static char g_ctl_path[512];
static uint64_t g_ctl_host = 0u;
static SOCKET g_ctl_fd[WB_CTL_SLOTS];
static bool g_ctl_fd_valid[WB_CTL_SLOTS];
static uint64_t g_ctl_id[WB_CTL_SLOTS];
static char *g_ctl_body[WB_CTL_SLOTS];
static int g_ctl_head = 0;
static int g_ctl_tail = 0;
static uint64_t g_ctl_next_id = 1u;

static INIT_ONCE g_wsa_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK wb_wsa_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}

static bool wb_wsa_ready(void) {
    return InitOnceExecuteOnce(&g_wsa_once, wb_wsa_init, NULL, NULL) != FALSE;
}

static bool wb_ctl_write_all(SOCKET s, const char *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        size_t left = len - off;
        int chunk = left > 0x40000000u ? 0x40000000 : (int)left;
        int n = send(s, buf + off, chunk, 0);
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
}

static ptrdiff_t wb_ctl_recv_cb(void *ctx, char *buf, size_t len) {
    SOCKET s = *(const SOCKET *)ctx;
    int want = len > 0x40000000u ? 0x40000000 : (int)len;
    int r = recv(s, buf, want, 0);
    if (r == SOCKET_ERROR) return WSAGetLastError() == WSAEINTR ? -2 : -1;
    return (ptrdiff_t)r;
}

static void wb_ctl_socket_timeouts(SOCKET s, DWORD ms) {
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof(ms));
    (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof(ms));
}

static void wb_ctl_clear_locked(void) {
    for (int i = 0; i < WB_CTL_SLOTS; i++) {
        if (g_ctl_fd_valid[i]) {
            (void)shutdown(g_ctl_fd[i], SD_BOTH);
            closesocket(g_ctl_fd[i]);
            g_ctl_fd_valid[i] = false;
        }
        free(g_ctl_body[i]);
        g_ctl_body[i] = NULL;
        g_ctl_id[i] = 0u;
    }
    g_ctl_head = 0;
    g_ctl_tail = 0;
}

#ifndef IO_REPARSE_TAG_AF_UNIX
#define IO_REPARSE_TAG_AF_UNIX 0x80000023L
#endif
#ifndef SIO_AF_UNIX_GETPEERPID
#define SIO_AF_UNIX_GETPEERPID _WSAIOR(IOC_VENDOR, 256)
#endif

extern PSECURITY_DESCRIPTOR switchblade_win_owner_sd(bool dir);

// Windows surfaces an AF_UNIX socket as a reparse-point file tagged IO_REPARSE_TAG_AF_UNIX.
// Only such an entry may be replaced/removed (never a symlink, junction, or regular file).
static bool wb_socket_file(const wchar_t *path) {
    if (!path || !path[0]) return false;
    if (wcschr(path, L'*') || wcschr(path, L'?')) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    return (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u &&
           (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u &&
           fd.dwReserved0 == (DWORD)IO_REPARSE_TAG_AF_UNIX;
}

static bool wb_apply_owner_dacl(const wchar_t *path) {
    if (!path || !path[0]) return false;
    PSECURITY_DESCRIPTOR sd = switchblade_win_owner_sd(false);
    if (!sd) return false;
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = NULL;
    bool ok = false;
    if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present && dacl) {
        HANDLE fh = CreateFileW(
            path, READ_CONTROL | WRITE_DAC,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD rc = SetSecurityInfo(
                fh, SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                NULL, NULL, dacl, NULL);
            ok = (rc == ERROR_SUCCESS);
            CloseHandle(fh);
        }
    }
    LocalFree(sd);
    return ok;
}

static TOKEN_USER *wb_process_token_user(HANDLE proc) {
    HANDLE tok = NULL;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) return NULL;
    DWORD need = 0u;
    (void)GetTokenInformation(tok, TokenUser, NULL, 0u, &need);
    if (need == 0u) { CloseHandle(tok); return NULL; }
    TOKEN_USER *tu = (TOKEN_USER *)malloc(need);
    if (!tu) { CloseHandle(tok); return NULL; }
    bool ok = GetTokenInformation(tok, TokenUser, tu, need, &need) != FALSE;
    CloseHandle(tok);
    if (!ok || !tu->User.Sid || !IsValidSid(tu->User.Sid)) { free(tu); return NULL; }
    return tu;
}

static bool wb_process_integrity_rid(HANDLE proc, DWORD *out_rid) {
    if (!out_rid) return false;
    *out_rid = 0u;
    HANDLE tok = NULL;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) return false;
    DWORD need = 0u;
    (void)GetTokenInformation(tok, TokenIntegrityLevel, NULL, 0u, &need);
    if (need == 0u) { CloseHandle(tok); return false; }
    TOKEN_MANDATORY_LABEL *tml = (TOKEN_MANDATORY_LABEL *)malloc(need);
    if (!tml) { CloseHandle(tok); return false; }
    bool ok = GetTokenInformation(tok, TokenIntegrityLevel, tml, need, &need) != FALSE;
    CloseHandle(tok);
    if (!ok || !tml->Label.Sid || !IsValidSid(tml->Label.Sid)) { free(tml); return false; }
    UCHAR count = *GetSidSubAuthorityCount(tml->Label.Sid);
    if (count == 0u) { free(tml); return false; }
    *out_rid = *GetSidSubAuthority(tml->Label.Sid, (DWORD)(count - 1u));
    free(tml);
    return true;
}

static bool wb_ctl_integrity_allowed(DWORD peer_rid, DWORD self_rid) {
    return peer_rid >= SECURITY_MANDATORY_MEDIUM_RID && peer_rid >= self_rid;
}

static bool wb_ctl_get_peer_pid(SOCKET s, DWORD *out_pid) {
    ULONG peer_pid = 0u;
    DWORD ret = 0u;
    // Note: Windows afunix.sys populates peer_pid on success while leaving lpcbBytesReturned as 0.
    if (WSAIoctl(s, SIO_AF_UNIX_GETPEERPID, NULL, 0u,
                 &peer_pid, (DWORD)sizeof(peer_pid), &ret, NULL, NULL) != 0 ||
        peer_pid == 0u) {
        return false;
    }
    *out_pid = (DWORD)peer_pid;
    return true;
}

static bool wb_ctl_peer_same_user(SOCKET cfd) {
    DWORD peer_pid = 0u;
    if (!wb_ctl_get_peer_pid(cfd, &peer_pid)) return false;
    HANDLE peer = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, peer_pid);
    if (!peer) return false;
    HANDLE self = GetCurrentProcess();
    TOKEN_USER *self_tu = wb_process_token_user(self);
    TOKEN_USER *peer_tu = wb_process_token_user(peer);
    bool same = self_tu && peer_tu && EqualSid(self_tu->User.Sid, peer_tu->User.Sid) != FALSE;
    free(self_tu);
    free(peer_tu);
    if (same) {
        DWORD self_rid = 0u, peer_rid = 0u;
        same = wb_process_integrity_rid(self, &self_rid) &&
               wb_process_integrity_rid(peer, &peer_rid) &&
               wb_ctl_integrity_allowed(peer_rid, self_rid);
    }
    CloseHandle(peer);
    return same;
}

static void wb_unlink_socket(const wchar_t *path) {
    if (wb_socket_file(path)) (void)DeleteFileW(path);
}

static bool wb_ctl_probe(const char *path, size_t path_len) {
    if (path_len >= sizeof(((struct sockaddr_un *)0)->sun_path)) return false;
    SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return false;
    (void)SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0u);
    wb_ctl_socket_timeouts(s, 250u);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, path_len + 1u);
    bool live = connect(s, (struct sockaddr *)&addr, (int)sizeof(addr)) == 0;
    closesocket(s);
    return live;
}

static DWORD WINAPI wb_ctl_accept_thread(LPVOID ptr) {
    LONG gen = (LONG)(intptr_t)ptr;
    for (;;) {
        if (InterlockedCompareExchange(&g_ctl_stop, 0, 0) != 0) break;
        if (gen != InterlockedCompareExchange(&g_ctl_generation, 0, 0)) break;
        AcquireSRWLockShared(&g_ctl_lock);
        SOCKET lfd = g_ctl_listen;
        ReleaseSRWLockShared(&g_ctl_lock);
        if (lfd == INVALID_SOCKET) break;
        SOCKET cfd = accept(lfd, NULL, NULL);
        if (cfd == INVALID_SOCKET) {
            if (InterlockedCompareExchange(&g_ctl_stop, 0, 0) != 0) break;
            if (gen != InterlockedCompareExchange(&g_ctl_generation, 0, 0)) break;
            if (WSAGetLastError() == WSAEINTR) continue;
            break;
        }
        (void)SetHandleInformation((HANDLE)cfd, HANDLE_FLAG_INHERIT, 0u);
        if (!wb_ctl_peer_same_user(cfd)) {
            closesocket(cfd);
            continue;
        }
        wb_ctl_socket_timeouts(cfd, 5000u);
        size_t n = 0u;
        SbCtlReadStatus rstat = SB_CTL_READ_EOF_OR_ERR;
        char *buf = sb_ctl_read_line_alloc(wb_ctl_recv_cb, &cfd, SB_CTL_MAX_REQ, &n, &rstat);
        if (!buf) {
            if (rstat == SB_CTL_READ_TOO_LARGE) {
                (void)wb_ctl_write_all(cfd, SB_CTL_ERR_REQ_TOO_LARGE_NL, sizeof(SB_CTL_ERR_REQ_TOO_LARGE_NL) - 1u);
                (void)shutdown(cfd, SD_SEND);
            }
            closesocket(cfd);
            continue;
        }
        AcquireSRWLockExclusive(&g_ctl_lock);
        int next = (g_ctl_tail + 1) % WB_CTL_SLOTS;
        bool queued = false;
        uint64_t host = 0u;
        if (InterlockedCompareExchange(&g_ctl_stop, 0, 0) == 0 &&
            next != g_ctl_head && !g_ctl_fd_valid[g_ctl_tail]) {
            uint64_t id = g_ctl_next_id++;
            if (g_ctl_fd_valid[g_ctl_tail]) {
                closesocket(g_ctl_fd[g_ctl_tail]);
                g_ctl_fd_valid[g_ctl_tail] = false;
            }
            free(g_ctl_body[g_ctl_tail]);
            g_ctl_body[g_ctl_tail] = NULL;
            g_ctl_fd[g_ctl_tail] = cfd;
            g_ctl_fd_valid[g_ctl_tail] = true;
            g_ctl_id[g_ctl_tail] = id;
            g_ctl_body[g_ctl_tail] = buf;
            g_ctl_tail = next;
            host = g_ctl_host;
            queued = true;
        }
        ReleaseSRWLockExclusive(&g_ctl_lock);
        if (queued) {
            wb_post_menu(host, SWITCHBLADE_MENU_CONTROL_REQ, 0);
        } else {
            free(buf);
            closesocket(cfd);
        }
    }
    return 0u;
}

static bool wb_mkdir_one_private(const wchar_t *dir, SECURITY_ATTRIBUTES *sa) {
    if (CreateDirectoryW(dir, sa)) return true;
    return wb_is_dir(dir);
}

static bool wb_mkdir_parent(const wchar_t *file) {
    wchar_t *buf = wb_wcsdup(file);
    if (!buf) return false;
    wchar_t *cut = wcsrchr(buf, L'\\');
    wchar_t *fwd = wcsrchr(buf, L'/');
    if (fwd && (!cut || fwd > cut)) cut = fwd;
    if (!cut) {
        free(buf);
        return true;
    }
    if (cut == buf + 2 && buf[1] == L':') {
        free(buf);
        return true;
    }
    *cut = 0;
    PSECURITY_DESCRIPTOR sd = switchblade_win_owner_sd(true);
    if (!sd) {
        free(buf);
        return false;
    }
    SECURITY_ATTRIBUTES sa;
    sa.nLength = (DWORD)sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    wchar_t *start = buf + 1;
    if (buf[0] && buf[1] == L':') start = buf + 3;
    bool ok = true;
    if (start < cut) {
        for (wchar_t *p = start; ok && *p; p++) {
            if (*p == L'\\' || *p == L'/') {
                wchar_t saved = *p;
                *p = 0;
                if (!wb_mkdir_one_private(buf, &sa)) ok = false;
                *p = saved;
            }
        }
    }
    if (ok) ok = wb_mkdir_one_private(buf, &sa);
    LocalFree(sd);
    free(buf);
    return ok;
}

uint64_t switchblade_mac_ctl_start(uint64_t h, const uint8_t *p, uint64_t pl) {
    if (!wb_wsa_ready() || !p || pl == 0u || pl >= sizeof(g_ctl_path)) return 0u;
    char path[sizeof(g_ctl_path)];
    size_t n = wb_utf8_floor(p, (size_t)pl, sizeof(path) - 1u);
    if (n == 0u || n != (size_t)pl) return 0u;
    memcpy(path, p, n);
    path[n] = 0;
    if (n >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        WSASetLastError(WSAENAMETOOLONG);
        return 0u;
    }
    wchar_t *wpath = wb_wide_n(p, pl);
    if (!wpath) return 0u;
    if (!wb_mkdir_parent(wpath)) {
        free(wpath);
        return 0u;
    }

    AcquireSRWLockShared(&g_ctl_lock);
    SOCKET existing = g_ctl_listen;
    ReleaseSRWLockShared(&g_ctl_lock);
    if (existing != INVALID_SOCKET) (void)switchblade_mac_ctl_stop(h);

    SOCKET fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET) {
        free(wpath);
        return 0u;
    }
    (void)SetHandleInformation((HANDLE)fd, HANDLE_FLAG_INHERIT, 0u);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, n + 1u);
    if (bind(fd, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0) {
        int err = WSAGetLastError();
        bool retry = false;
        if (err == WSAEADDRINUSE || err == WSAEACCES) {
            if (wb_ctl_probe(path, n)) {
                closesocket(fd);
                free(wpath);
                return 0u; // another live server owns it
            }
            DWORD attrs = GetFileAttributesW(wpath);
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                retry = true; // stale entry already gone
            } else if (wb_socket_file(wpath)) {
                (void)DeleteFileW(wpath);
                retry = true;
            }
        }
        if (!retry || bind(fd, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0) {
            closesocket(fd);
            free(wpath);
            return 0u;
        }
    }
    if (!wb_apply_owner_dacl(wpath) || listen(fd, 8) != 0) {
        closesocket(fd);
        wb_unlink_socket(wpath);
        free(wpath);
        return 0u;
    }
    free(wpath);
    AcquireSRWLockExclusive(&g_ctl_lock);
    wb_ctl_clear_locked();
    snprintf(g_ctl_path, sizeof(g_ctl_path), "%s", path);
    g_ctl_host = h;
    g_ctl_listen = fd;
    InterlockedExchange(&g_ctl_stop, 0);
    LONG gen = InterlockedIncrement(&g_ctl_generation);
    ReleaseSRWLockExclusive(&g_ctl_lock);

    HANDLE th = CreateThread(NULL, 0u, wb_ctl_accept_thread, (LPVOID)(intptr_t)gen, 0u, NULL);
    if (!th) {
        (void)switchblade_mac_ctl_stop(h);
        return 0u;
    }
    CloseHandle(th);
    return 1u;
}

uint64_t switchblade_mac_ctl_take(uint64_t h, uint8_t *b, uint64_t c) {
    (void)h;
    if (!b || c == 0u) return 0u;
    AcquireSRWLockExclusive(&g_ctl_lock);
    if (g_ctl_head == g_ctl_tail) {
        ReleaseSRWLockExclusive(&g_ctl_lock);
        return 0u;
    }
    int slot = g_ctl_head;
    uint64_t id = g_ctl_id[slot];
    char *body = g_ctl_body[slot];
    size_t blen = body ? strlen(body) : 0u;
    char hbuf[32];
    int hdr = snprintf(hbuf, sizeof(hbuf), "%llu\t", (unsigned long long)id);
    if (hdr <= 0) {
        ReleaseSRWLockExclusive(&g_ctl_lock);
        return 0u;
    }
    uint64_t out_len = (uint64_t)hdr + (uint64_t)blen;
    if (out_len + 1u > c) {
        ReleaseSRWLockExclusive(&g_ctl_lock);
        return out_len + 1u;
    }
    g_ctl_body[slot] = NULL;
    g_ctl_head = (slot + 1) % WB_CTL_SLOTS;
    memcpy(b, hbuf, (size_t)hdr);
    if (blen > 0u) memcpy(b + hdr, body, blen);
    b[out_len] = '\0';
    ReleaseSRWLockExclusive(&g_ctl_lock);
    free(body);
    return out_len;
}

uint64_t switchblade_mac_ctl_reply(uint64_t h, uint64_t id, const uint8_t *r, uint64_t rl) {
    (void)h;
    SOCKET fd = INVALID_SOCKET;
    AcquireSRWLockExclusive(&g_ctl_lock);
    for (int i = 0; i < WB_CTL_SLOTS; i++) {
        if (g_ctl_id[i] == id && g_ctl_fd_valid[i]) {
            fd = g_ctl_fd[i];
            g_ctl_fd_valid[i] = false;
            g_ctl_id[i] = 0u;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_ctl_lock);
    if (fd == INVALID_SOCKET) return 0u;
    if (rl > SB_CTL_MAX_RESP) {
        r = (const uint8_t *)SB_CTL_ERR_RESP_TOO_LARGE;
        rl = sizeof(SB_CTL_ERR_RESP_TOO_LARGE) - 1u;
    }
    if (r && rl > 0u) (void)wb_ctl_write_all(fd, (const char *)r, (size_t)rl);
    (void)wb_ctl_write_all(fd, "\n", 1u);
    (void)shutdown(fd, SD_SEND);
    closesocket(fd);
    return 1u;
}

uint64_t switchblade_mac_ctl_stop(uint64_t h) {
    (void)h;
    InterlockedExchange(&g_ctl_stop, 1);
    AcquireSRWLockExclusive(&g_ctl_lock);
    SOCKET lfd = g_ctl_listen;
    g_ctl_listen = INVALID_SOCKET;
    char path[sizeof(g_ctl_path)];
    memcpy(path, g_ctl_path, sizeof(path));
    g_ctl_path[0] = '\0';
    g_ctl_host = 0u;
    wb_ctl_clear_locked();
    ReleaseSRWLockExclusive(&g_ctl_lock);
    if (lfd != INVALID_SOCKET) {
        (void)shutdown(lfd, SD_BOTH);
        closesocket(lfd);
    }
    if (path[0]) {
        wchar_t *wpath = wb_wide_n((const uint8_t *)path, strlen(path));
        if (wpath) {
            wb_unlink_socket(wpath);
            free(wpath);
        }
    }
    return 1u;
}

uint64_t switchblade_mac_ctl_call(const uint8_t *p, uint64_t pl, const uint8_t *r, uint64_t rl,
                                  uint8_t *o, uint64_t oc) {
    if (!wb_wsa_ready() || !p || pl == 0u || pl >= sizeof(g_ctl_path) || !r || !o || oc == 0u) return 0u;
    if (pl >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        WSASetLastError(WSAENAMETOOLONG);
        return 0u;
    }
    char path[sizeof(g_ctl_path)];
    size_t n = wb_utf8_floor(p, (size_t)pl, sizeof(path) - 1u);
    if (n != (size_t)pl) return 0u;
    memcpy(path, p, n);
    path[n] = 0;
    SOCKET fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET) return 0u;
    (void)SetHandleInformation((HANDLE)fd, HANDLE_FLAG_INHERIT, 0u);
    wb_ctl_socket_timeouts(fd, 5000u);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, n + 1u);
    if (connect(fd, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0) {
        closesocket(fd);
        return 0u;
    }
    DWORD peer_pid = 0u;
    if (wb_ctl_get_peer_pid(fd, &peer_pid)) {
        (void)AllowSetForegroundWindow(peer_pid);
    }
    if (rl > SB_CTL_MAX_REQ) {
        closesocket(fd);
        return sb_ctl_copy_err(o, oc, SB_CTL_ERR_REQ_TOO_LARGE, sizeof(SB_CTL_ERR_REQ_TOO_LARGE) - 1u);
    }
    if (!wb_ctl_write_all(fd, (const char *)r, (size_t)rl) ||
        !wb_ctl_write_all(fd, "\n", 1u)) {
        closesocket(fd);
        return 0u;
    }
    SbCtlReadStatus rstat = SB_CTL_READ_EOF_OR_ERR;
    size_t total = sb_ctl_read_line_into(wb_ctl_recv_cb, &fd, (char *)o, (size_t)oc, &rstat);
    closesocket(fd);
    if (rstat == SB_CTL_READ_TOO_LARGE) {
        return sb_ctl_copy_err(o, oc, SB_CTL_ERR_RESP_TOO_LARGE, sizeof(SB_CTL_ERR_RESP_TOO_LARGE) - 1u);
    }
    return (uint64_t)total;
}

#ifdef SCRIPTS_WIN_TEST_HOOKS
bool sb_scripts_win_test_build_script_cmd(const wchar_t *script, const wchar_t *arg,
                                          wchar_t **app_out, wchar_t **cmd_out) {
    return wb_build_script_cmd(script, arg, app_out, cmd_out);
}
bool sb_scripts_win_test_build_argv_cmd(const wchar_t *exe, wchar_t *const *tail, int n,
                                        wchar_t **app_out, wchar_t **cmd_out) {
    return wb_build_argv_command(exe, tail, n, app_out, cmd_out);
}
bool sb_scripts_win_test_socket_file(const wchar_t *path) {
    return wb_socket_file(path);
}
size_t sb_scripts_win_test_dedup_handles(HANDLE *dst, size_t dst_cap, const HANDLE *src, size_t src_n) {
    return wb_dedup_handles(dst, dst_cap, src, src_n);
}
bool sb_scripts_win_test_env_should_strip(const wchar_t *entry) {
    return wb_env_should_strip(entry);
}
wchar_t *sb_scripts_win_test_build_env_from(const wchar_t *base, const wchar_t *arg, const wchar_t *sel) {
    return wb_build_env_from(base, arg, sel);
}
wchar_t *sb_scripts_win_test_build_env(const wchar_t *arg, const wchar_t *sel) {
    return wb_build_env(arg, sel);
}
bool sb_scripts_win_test_run_capture(const wchar_t *app, wchar_t *cmdline, const wchar_t *cwd,
                                     const wchar_t *env, DWORD timeout_ms,
                                     char **out_text, int *out_code) {
    return wb_run_capture_timeout(app, cmdline, cwd, env, NULL, 0u, timeout_ms, out_text, out_code, NULL);
}
bool sb_scripts_win_test_run_capture_ex(const wchar_t *app, wchar_t *cmdline, const wchar_t *cwd,
                                        const wchar_t *env, const uint8_t *stdin_buf, size_t stdin_len,
                                        DWORD timeout_ms, char **out_text, int *out_code,
                                        bool *out_truncated) {
    return wb_run_capture_timeout(app, cmdline, cwd, env, stdin_buf, stdin_len,
                                  timeout_ms, out_text, out_code, out_truncated);
}
wchar_t *sb_scripts_win_test_resolve_exec(const wchar_t *bin, const wchar_t *app_path) {
    return wb_resolve_exec(bin, app_path);
}
char *sb_scripts_win_test_decode_output(const uint8_t *raw, size_t n, bool truncated) {
    return wb_decode_output(raw, n, truncated);
}
bool sb_scripts_win_test_spawn_detached(const wchar_t *app, wchar_t *cmdline, const wchar_t *cwd,
                                        const wchar_t *env) {
    return wb_spawn_detached(app, cmdline, cwd, env);
}
bool sb_scripts_win_test_startup_approved_disabled(const uint8_t *data, size_t len) {
    return wb_startup_approved_disabled(data, len);
}
bool sb_scripts_win_test_run_cmd_matches_exe(const wchar_t *cmd, const wchar_t *exe) {
    return wb_run_cmd_matches_exe(cmd, exe);
}
bool sb_scripts_win_test_ctl_integrity_allowed(DWORD peer_rid, DWORD self_rid) {
    return wb_ctl_integrity_allowed(peer_rid, self_rid);
}
bool sb_scripts_win_test_self_integrity_rid(DWORD *out_rid) {
    return wb_process_integrity_rid(GetCurrentProcess(), out_rid);
}
bool sb_scripts_win_test_reg_sz_terminate(wchar_t *buf, size_t cap_chars, DWORD byte_size) {
    return wb_reg_sz_terminate(buf, cap_chars, byte_size);
}
uint32_t sb_scripts_win_test_color_sample_bgra(const uint8_t *bits, int w, int h, int x, int y) {
    return wb_color_sample_bgra(bits, w, h, x, y);
}
RECT sb_scripts_win_test_color_loupe_rect(int cx, int cy, int vw, int vh) {
    return wb_color_loupe_rect(cx, cy, vw, vh);
}
void sb_scripts_win_test_color_format_hex(uint32_t rgb, wchar_t out[8]) {
    wb_color_format_hex(rgb, out);
}
void sb_scripts_win_test_set_color_busy(LONG busy) {
    InterlockedExchange(&g_color_picker_busy, busy);
}
#endif