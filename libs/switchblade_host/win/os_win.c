// libs: advapi32.lib winhttp.lib wintrust.lib crypt32.lib shell32.lib user32.lib
//
// Windows x64 native implementations for the "misc OS" DesktopHost slice, mirroring
// libs/gui2/linux/{os_linux.c,os_linux_updater.c,notify_linux.c,dict_linux.c}:
//
//   - private file write with an owner-only DACL (Linux 0600 equivalent), unlink, tz offset, stdin line;
//   - OpenCode password in Windows Credential Manager (target "Switchblade/OpenCode", read by the
//     OpenCode lane), never in plaintext on disk;
//   - Anomaly Release Protocol v1 updater: WinHTTP fetch (240 KiB cap, ETag), SHA-256 verified staging
//     (PE64 / .tar.gz), running-exe -> .exe.old swap install with relaunch, stale .old cleanup at start;
//   - timer and meeting notifications share the main tray icon.
//
// Slow work (network, install) always runs on a worker thread and reports through a bounded TSV ring
// drained by update_drain, exactly like the Linux implementation. The shell wake-up is a weak symbol so
// this slice links before/without the Windows shell and lights up when switchblade_win_shell_post_menu
// is provided by the window-host lane.
#define _WIN32_WINNT 0x0601
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <winhttp.h>
#include <wincred.h>
#include <sddl.h>
#include <shellapi.h>
#include <process.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "update_win_core.h"

// ============================================================================
// Shared helpers
// ============================================================================

// The shared Windows UI wake, exactly like every other win slice (libs/ui shell_win.c owns the
// strong definition). Declared weak so this file still links stand-alone; events queue regardless.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) __attribute__((weak));
extern uint64_t switchblade_mac_ctl_stop(uint64_t host) __attribute__((weak));
extern uint64_t switchblade_mac_set_menu_bar_visible(uint64_t host, uint64_t visible) __attribute__((weak));
extern void switchblade_win_keys_shutdown(void) __attribute__((weak));
extern void switchblade_win_tray_shutdown(void) __attribute__((weak));

#define SB_EV_MENU 9u
#define SB_MENU_UPDATE_READY 306
#define SB_MENU_DICT_READY   309

// One weak reference to the UI shell for every service slice: a slice with its own weak extern
// would collide with this one in test binaries that omit the strong shell definition.
void switchblade_win_post_menu(uint64_t host, int32_t code) {
    if (host != 0u && blood_ui_post_event) (void)blood_ui_post_event(host, SB_EV_MENU, 0u, (int64_t)code, 0);
}

#define SB_UPD_URL_MAX   2048u
#define SB_UPD_PATH_MAX  4096u
#define SB_UPD_MANIFEST_MAX (240u * 1024u)
#define SB_UPD_ARTIFACT_MAX (256uLL * 1024uLL * 1024uLL)
#define SB_UPD_Q_CAP     32u
#define SB_TMP_PATH_CAP  4096u

static bool sb_is_headless(uint64_t host) {
    if (!host) return true;
    wchar_t v[16];
    DWORD n = GetEnvironmentVariableW(L"SWITCHBLADE_HEADLESS", v, (DWORD)(sizeof(v) / sizeof(v[0])));
    if (n == 0 || n >= sizeof(v) / sizeof(v[0])) return false;
    return v[0] != L'\0' && wcscmp(v, L"0") != 0;
}

static wchar_t *sb_wide_from_utf8(const uint8_t *s, uint64_t n) {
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

static bool sb_cstr_from_slice(char *dst, size_t cap, const uint8_t *src, uint64_t len) {
    if (!dst || cap == 0u) return false;
    dst[0] = '\0';
    if (!src || len == 0u) return true;
    if (len >= cap) return false;
    memcpy(dst, src, (size_t)len);
    dst[len] = '\0';
    return true;
}

static uint64_t sb_utf8_from_wide(const wchar_t *w, char *out, size_t cap) {
    if (!w || !out || cap < 2u) return 0u;
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 1) return 0u;
    size_t n = (size_t)(need - 1);
    if (n > cap - 1u) n = cap - 1u;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n + 1, NULL, NULL) <= 0) return 0u;
    out[n] = '\0';
    return (uint64_t)n;
}

// Heap-allocated GetEnvironmentVariableW wrapper so SetEnvironmentVariableW updates are
// visible (unlike CRT getenv) and callers never place 32768-wchar buffers on the stack.
static wchar_t *sb_get_env_wide_alloc(const wchar_t *name) {
    DWORD need = GetEnvironmentVariableW(name, NULL, 0);
    if (need == 0) return NULL;
    wchar_t *buf = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!buf) return NULL;
    DWORD got = GetEnvironmentVariableW(name, buf, need);
    if (got == 0 || got >= need) {
        free(buf);
        return NULL;
    }
    return buf;
}

static bool sb_get_env_utf8(const wchar_t *name, char *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    wchar_t *w = sb_get_env_wide_alloc(name);
    if (!w) return false;
    uint64_t n = sb_utf8_from_wide(w, out, cap);
    free(w);
    return n > 0u;
}

static void sb_normalize_slashes(wchar_t *p) {
    if (!p) return;
    for (; *p; p++) {
        if (*p == L'/') *p = L'\\';
    }
}

// Longest UTF-8 prefix that fits max_len, never splitting a code point (mirrors gui2_linux_utf8_floor).
static size_t sb_utf8_floor(const uint8_t *bytes, size_t len, size_t max_len) {
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0u && (bytes[n] & 0xC0u) == 0x80u) n--;
    return n;
}

// ============================================================================
// Owner-only DACL private files (Linux 0600/0700 equivalent)
// ============================================================================

// SDDL DACL with a single full-access ACE for the current user, protected from inheritance. Files get
// it directly; directories get object+container inherit so anything created inside stays private.
static PSECURITY_DESCRIPTOR sb_owner_sd(bool dir) {
    HANDLE tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return NULL;
    DWORD need = 0;
    (void)GetTokenInformation(tok, TokenUser, NULL, 0, &need);
    if (need == 0) {
        CloseHandle(tok);
        return NULL;
    }
    TOKEN_USER *tu = (TOKEN_USER *)malloc(need);
    if (!tu) {
        CloseHandle(tok);
        return NULL;
    }
    bool ok = GetTokenInformation(tok, TokenUser, tu, need, &need) != 0;
    CloseHandle(tok);
    if (!ok) {
        free(tu);
        return NULL;
    }
    LPWSTR sidstr = NULL;
    if (!ConvertSidToStringSidW(tu->User.Sid, &sidstr)) {
        free(tu);
        return NULL;
    }
    wchar_t sddl[768];
    wcscpy(sddl, dir ? L"D:P(A;OICI;FA;;;" : L"D:P(A;;FA;;;");
    wcsncat(sddl, sidstr, 192);
    wcscat(sddl, L")");
    LocalFree(sidstr);
    free(tu);

    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL)) return NULL;
    return sd;
}

PSECURITY_DESCRIPTOR switchblade_win_owner_sd(bool dir) {
    return sb_owner_sd(dir);
}

static bool sb_mkdir_one(const wchar_t *dir, const SECURITY_ATTRIBUTES *sa) {
    if (CreateDirectoryW(dir, (LPSECURITY_ATTRIBUTES)sa)) return true;
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) return true;
    DWORD attr = GetFileAttributesW(dir);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// Create every missing component with the private directory DACL. path is mutable scratch.
static bool sb_mkdirs(wchar_t *path) {
    if (!path || !path[0]) return false;
    PSECURITY_DESCRIPTOR sd = sb_owner_sd(true);
    if (!sd) return false;
    SECURITY_ATTRIBUTES sa;
    sa.nLength = (DWORD)sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    // Skip extended-length (\\?\), UNC (\\server\share), and drive-root (C:\) prefixes so we
    // never call CreateDirectoryW on "C:", "\\?\C:", "\\server", or "\\server\share".
    wchar_t *start = path;
    if (wcsncmp(start, L"\\\\?\\UNC\\", 8) == 0) {
        start += 8;
        while (*start && *start != L'\\') start++;
        if (*start == L'\\') start++;
        while (*start && *start != L'\\') start++;
        if (*start == L'\\') start++;
    } else if (wcsncmp(start, L"\\\\?\\", 4) == 0) {
        start += 4;
        if (start[0] && start[1] == L':') {
            start += 2;
            if (*start == L'\\') start++;
        }
    } else if (start[0] == L'\\' && start[1] == L'\\') {
        start += 2;
        while (*start && *start != L'\\') start++;
        if (*start == L'\\') start++;
        while (*start && *start != L'\\') start++;
        if (*start == L'\\') start++;
    } else if (start[0] && start[1] == L':') {
        start += 2;
        if (*start == L'\\') start++;
    } else if (start[0] == L'\\') {
        start++;
    }
    bool ok = true;
    for (wchar_t *p = start; ok && *p; p++) {
        if (*p != L'\\') continue;
        if (p == start || p[-1] == L'\\') continue;
        *p = 0;
        if (path[0] && !sb_mkdir_one(path, &sa)) ok = false;
        *p = L'\\';
    }
    if (ok) {
        if (*start) {
            ok = sb_mkdir_one(path, &sa);
        } else {
            DWORD attr = GetFileAttributesW(path);
            ok = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
        }
    }
    LocalFree(sd);
    return ok;
}

// Retry transient sharing/lock errors while Windows Defender or Search Indexer briefly scans
// a freshly closed file. Preserves the final GetLastError() on failure.
static bool sb_move_file_retry(const wchar_t *src, const wchar_t *dst, DWORD flags) {
    static const DWORD kDelaysMs[] = { 10u, 20u, 40u, 80u, 120u, 160u };
    const size_t n = sizeof(kDelaysMs) / sizeof(kDelaysMs[0]);
    for (size_t attempt = 0;; attempt++) {
        if (MoveFileExW(src, dst, flags)) return true;
        DWORD err = GetLastError();
        if (attempt >= n ||
            (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED && err != ERROR_LOCK_VIOLATION)) {
            SetLastError(err);
            return false;
        }
        Sleep(kDelaysMs[attempt]);
    }
}

static HANDLE sb_create_private_file(const wchar_t *path) {
    PSECURITY_DESCRIPTOR sd = sb_owner_sd(false);
    if (!sd) return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES sa;
    sa.nLength = (DWORD)sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    LocalFree(sd);
    return h;
}

static volatile LONG64 g_win_tmp_seq = 1;

static bool sb_write_private_wide(const wchar_t *path, const uint8_t *data, uint64_t len) {
    if (!path || !path[0]) return false;
    wchar_t *copy = _wcsdup(path);
    if (!copy) return false;
    sb_normalize_slashes(copy);

    wchar_t *slash = wcsrchr(copy, L'\\');
    bool ok = true;
    if (slash && !(slash == copy + 2 && copy[1] == L':')) {
        *slash = 0;
        ok = sb_mkdirs(copy);
        *slash = L'\\';
    }
    if (!ok) {
        free(copy);
        return false;
    }

    LONG64 seq = InterlockedIncrement64(&g_win_tmp_seq);
    wchar_t tmp[SB_TMP_PATH_CAP];
    int w = swprintf(tmp, SB_TMP_PATH_CAP, L"%s.tmp.%lu.%lld", copy,
                     (unsigned long)GetCurrentProcessId(), (long long)seq);
    free(copy);
    if (w < 0 || w >= (int)SB_TMP_PATH_CAP) return false;

    HANDLE h = sb_create_private_file(tmp);
    if (h == INVALID_HANDLE_VALUE) return false;

    bool wrote = true;
    uint64_t off = 0;
    while (off < len) {
        DWORD chunk = (len - off) > 0x40000000uLL ? 0x40000000u : (DWORD)(len - off);
        DWORD put = 0;
        if (!WriteFile(h, data + off, chunk, &put, NULL) || put != chunk) {
            wrote = false;
            break;
        }
        off += put;
    }
    if (wrote && !FlushFileBuffers(h)) wrote = false;
    CloseHandle(h);
    if (!wrote) {
        DeleteFileW(tmp);
        return false;
    }
    if (!sb_move_file_retry(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp);
        return false;
    }
    return true;
}

uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len, const uint8_t *data, uint64_t data_len) {
    if (!path || path_len == 0u) return 0u;
    wchar_t *wp = sb_wide_from_utf8(path, path_len);
    if (!wp) return 0u;
    bool ok = sb_write_private_wide(wp, data, data_len);
    free(wp);
    return ok ? 1u : 0u;
}

uint64_t switchblade_mac_unlink_file(const uint8_t *path, uint64_t path_len) {
    if (!path || path_len == 0u) return 0u;
    wchar_t *wp = sb_wide_from_utf8(path, path_len);
    if (!wp) return 0u;
    BOOL ok = DeleteFileW(wp);
    free(wp);
    return ok ? 1u : 0u;
}

// Local time offset in seconds east of UTC, DST included (mirrors Linux tm_gmtoff; Blood expects i64).
int64_t switchblade_mac_tz_offset_s(void) {
    TIME_ZONE_INFORMATION tz;
    DWORD state = GetTimeZoneInformation(&tz);
    if (state == TIME_ZONE_ID_INVALID) return 0;
    LONG bias = tz.Bias;
    if (state == TIME_ZONE_ID_DAYLIGHT) bias += tz.DaylightBias;
    else if (state == TIME_ZONE_ID_STANDARD) bias += tz.StandardBias;
    return -(int64_t)bias * 60;
}

// One newline-terminated line from stdin; returns length + 1 (0 only on EOF), exactly like Linux/macOS.
uint64_t switchblade_mac_stdin_readline(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    size_t len = 0;
    int ch = 0;
    bool got_any = false;
    while ((ch = fgetc(stdin)) != EOF) {
        got_any = true;
        if (ch == '\n') break;
        if (ch != '\r' && len < (size_t)cap) buf[len++] = (uint8_t)ch;
    }
    if (!got_any && ch == EOF) return 0u;
    return (uint64_t)len + 1u;
}

// ============================================================================
// Updater: bounded TSV ring + shell wake
// ============================================================================
static SRWLOCK g_upd_lock = SRWLOCK_INIT;
static char   *g_upd_items[SB_UPD_Q_CAP];
static size_t  g_upd_head = 0;
static size_t  g_upd_tail = 0;
static size_t  g_upd_count = 0;

static void sb_ring_push(char *rec) {
    if (!rec) return;
    AcquireSRWLockExclusive(&g_upd_lock);
    if (g_upd_count >= SB_UPD_Q_CAP) {
        free(g_upd_items[g_upd_head]);
        g_upd_items[g_upd_head] = NULL;
        g_upd_head = (g_upd_head + 1u) % SB_UPD_Q_CAP;
        g_upd_count--;
    }
    g_upd_items[g_upd_tail] = rec;
    g_upd_tail = (g_upd_tail + 1u) % SB_UPD_Q_CAP;
    g_upd_count++;
    ReleaseSRWLockExclusive(&g_upd_lock);
}

static uint64_t sb_ring_drain(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    AcquireSRWLockExclusive(&g_upd_lock);
    if (g_upd_count == 0) {
        ReleaseSRWLockExclusive(&g_upd_lock);
        return 0u;
    }
    char *rec = g_upd_items[g_upd_head];
    g_upd_items[g_upd_head] = NULL;
    g_upd_head = (g_upd_head + 1u) % SB_UPD_Q_CAP;
    g_upd_count--;
    ReleaseSRWLockExclusive(&g_upd_lock);
    if (!rec) return 0u;
    size_t len = strlen(rec);
    if (len >= (size_t)cap) {
        free(rec);
        return 0u;
    }
    size_t n = sb_utf8_floor((const uint8_t *)rec, len, (size_t)cap);
    if (n > 0u) memcpy(buf, rec, n);
    if (n < (size_t)cap) buf[n] = 0;
    free(rec);
    return (uint64_t)n;
}

static size_t sb_tsv_escape_len(const char *s) {
    if (!s) return 0u;
    size_t n = 0;
    for (size_t i = 0; s[i]; i++) {
        char c = s[i];
        n += (c == '\\' || c == '\t' || c == '\n' || c == '\r') ? 2u : 1u;
    }
    return n;
}

static size_t sb_tsv_escape_write(char *dst, size_t cap, size_t off, const char *s) {
    if (!s || off >= cap) return off;
    for (size_t i = 0; s[i] && off + 1u < cap; i++) {
        char c = s[i];
        if (c == '\\' || c == '\t' || c == '\n' || c == '\r') {
            if (off + 2u >= cap) break;
            dst[off++] = '\\';
            dst[off++] = (c == '\\') ? '\\' : (c == '\t') ? 't' : (c == '\n') ? 'n' : 'r';
        } else {
            dst[off++] = c;
        }
    }
    dst[off] = 0;
    return off;
}

static void sb_upd_notify_fields(uint64_t host, const char *const *fields, size_t nfields) {
    if (nfields == 0 || !fields[0]) return;
    size_t cap = strlen(fields[0]) + 2u;
    for (size_t i = 1; i < nfields; i++) cap += sb_tsv_escape_len(fields[i]) + 2u;
    char *rec = (char *)malloc(cap);
    if (!rec) return;
    size_t off = (size_t)snprintf(rec, cap, "%s", fields[0]);
    for (size_t i = 1; i < nfields; i++) {
        if (off + 1u < cap) rec[off++] = '\t';
        rec[off] = 0;
        off = sb_tsv_escape_write(rec, cap, off, fields[i] ? fields[i] : "");
    }
    sb_ring_push(rec);
    if (blood_ui_post_event) (void)blood_ui_post_event(host, SB_EV_MENU, 0u, SB_MENU_UPDATE_READY, 0);
}

// ============================================================================
// FIPS 180-4 SHA-256 (no external hasher; same digest as the Linux updater)
// ============================================================================
typedef struct {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t  buffer[64];
    size_t   buflen;
} SbSha256Ctx;

static uint32_t sb_rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static void sb_sha256_block(SbSha256Ctx *ctx, const uint8_t b[64]) {
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) |
               ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sb_rotr32(w[i - 15], 7) ^ sb_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = sb_rotr32(w[i - 2], 17) ^ sb_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], bb = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = sb_rotr32(e, 6) ^ sb_rotr32(e, 11) ^ sb_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = sb_rotr32(a, 2) ^ sb_rotr32(a, 13) ^ sb_rotr32(a, 22);
        uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = bb; bb = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += bb; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f;  ctx->state[6] += g; ctx->state[7] += h;
}

static void sb_sha256_init(SbSha256Ctx *ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitcount = 0;
    ctx->buflen = 0;
}

static void sb_sha256_update(SbSha256Ctx *ctx, const uint8_t *data, size_t len) {
    ctx->bitcount += (uint64_t)len * 8uLL;
    while (len > 0) {
        size_t take = 64u - ctx->buflen;
        if (take > len) take = len;
        memcpy(ctx->buffer + ctx->buflen, data, take);
        ctx->buflen += take;
        data += take;
        len -= take;
        if (ctx->buflen == 64u) {
            sb_sha256_block(ctx, ctx->buffer);
            ctx->buflen = 0;
        }
    }
}

static void sb_sha256_final_hex(SbSha256Ctx *ctx, char out_hex[65]) {
    ctx->buffer[ctx->buflen++] = 0x80u;
    if (ctx->buflen > 56u) {
        memset(ctx->buffer + ctx->buflen, 0, 64u - ctx->buflen);
        sb_sha256_block(ctx, ctx->buffer);
        ctx->buflen = 0;
    }
    memset(ctx->buffer + ctx->buflen, 0, 56u - ctx->buflen);
    for (int i = 0; i < 8; i++) {
        ctx->buffer[56 + i] = (uint8_t)(ctx->bitcount >> ((7 - i) * 8));
    }
    sb_sha256_block(ctx, ctx->buffer);
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        uint32_t v = ctx->state[i];
        for (int b = 0; b < 4; b++) {
            uint8_t byte = (uint8_t)(v >> ((3 - b) * 8));
            out_hex[i * 8 + b * 2]     = kHex[(byte >> 4) & 0xFu];
            out_hex[i * 8 + b * 2 + 1] = kHex[byte & 0xFu];
        }
    }
    out_hex[64] = 0;
}

static bool sb_read_file_head(const wchar_t *path, uint8_t *out, DWORD want, DWORD *got) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    BOOL ok = ReadFile(h, out, want, &n, NULL);
    CloseHandle(h);
    if (got) *got = n;
    return ok != 0;
}

static bool sb_sha256_file_wide(const wchar_t *path, char out_hex[65], uint64_t *size_out) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0) {
        CloseHandle(h);
        return false;
    }
    SbSha256Ctx ctx;
    sb_sha256_init(&ctx);
    uint8_t buf[32768];
    uint64_t total = 0;
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf, (DWORD)sizeof(buf), &got, NULL)) {
            ok = false;
            break;
        }
        if (got == 0) break;
        sb_sha256_update(&ctx, buf, got);
        total += got;
    }
    CloseHandle(h);
    if (!ok) return false;
    sb_sha256_final_hex(&ctx, out_hex);
    if (size_out) *size_out = total;
    return true;
}

static int sb_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// PE32+ x86-64 executable check (mirrors the Linux updater's ELF64 arch check).
static bool sb_is_pe64_file(const wchar_t *path) {
    uint8_t hdr[4096];
    DWORD got = 0;
    if (!sb_read_file_head(path, hdr, (DWORD)sizeof(hdr), &got) || got < 64u) return false;
    if (hdr[0] != 'M' || hdr[1] != 'Z') return false;
    uint32_t pe_off = (uint32_t)hdr[0x3c] | ((uint32_t)hdr[0x3d] << 8) |
                      ((uint32_t)hdr[0x3e] << 16) | ((uint32_t)hdr[0x3f] << 24);
    if (pe_off < 64u || pe_off > got - 26u) return false;
    const uint8_t *pe = hdr + pe_off;
    if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0) return false;
    uint16_t machine = (uint16_t)pe[4] | ((uint16_t)pe[5] << 8);
    uint16_t magic = (uint16_t)pe[24] | ((uint16_t)pe[25] << 8);
    return machine == 0x8664u && magic == 0x20bu;
}

// Exact leaf CN and O issued by Anomaly's Azure Artifact Signing Public Trust profile.
#define SB_AUTHENTICODE_PUBLISHER L"Anomaly Innovations, Inc https://anoma.ly/"

// Verify an embedded Authenticode signature, RFC 3161/countersignature timestamp, and exact
// Anomaly publisher identity on `path`. Never bypassed for SWITCHBLADE_UPDATE_SERVICE.
static bool sb_verify_authenticode(const wchar_t *path, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!path || !path[0]) {
        if (err) snprintf(err, err_cap, "Authenticode signature verification failed: empty path");
        return false;
    }

    WINTRUST_FILE_INFO file_info;
    ZeroMemory(&file_info, sizeof(file_info));
    file_info.cbStruct = (DWORD)sizeof(file_info);
    file_info.pcwszFilePath = path;

    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;

    WINTRUST_DATA wtd;
    ZeroMemory(&wtd, sizeof(wtd));
    wtd.cbStruct = (DWORD)sizeof(wtd);
    wtd.dwUIChoice = WTD_UI_NONE;
    wtd.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
    wtd.dwUnionChoice = WTD_CHOICE_FILE;
    wtd.pFile = &file_info;
    wtd.dwStateAction = WTD_STATEACTION_VERIFY;
    // Do NOT set WTD_LIFETIME_SIGNING_FLAG: Azure Artifact Signing issues ~3-day leaf
    // certificates that remain valid past expiry via their RFC 3161 timestamp.
    wtd.dwProvFlags = WTD_SAFER_FLAG | WTD_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT | WTD_DISABLE_MD2_MD4;

    bool ok = false;
    LONG status = WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &policy, &wtd);
    if (status != ERROR_SUCCESS) {
        if (err) {
            snprintf(err, err_cap, "Authenticode signature verification failed (0x%08lx)",
                     (unsigned long)(DWORD)status);
        }
        goto done;
    }

    CRYPT_PROVIDER_DATA *prov = WTHelperProvDataFromStateData(wtd.hWVTStateData);
    CRYPT_PROVIDER_SGNR *sgnr = prov ? WTHelperGetProvSignerFromChain(prov, 0, FALSE, 0) : NULL;
    CRYPT_PROVIDER_CERT *cert = sgnr ? WTHelperGetProvCertFromChain(sgnr, 0) : NULL;
    if (!cert || !cert->pCert) {
        if (err) snprintf(err, err_cap, "Authenticode signature has no signer certificate");
        goto done;
    }

    if (sgnr->csCounterSigners == 0 || !WTHelperGetProvSignerFromChain(prov, 0, TRUE, 0)) {
        if (err) snprintf(err, err_cap, "Authenticode signature is missing a timestamp");
        goto done;
    }

    wchar_t org[256] = {0};
    wchar_t cn[256] = {0};
    DWORD org_len = CertGetNameStringW(cert->pCert, CERT_NAME_ATTR_TYPE, 0,
                                       (void *)szOID_ORGANIZATION_NAME, org,
                                       (DWORD)(sizeof(org) / sizeof(org[0])));
    DWORD cn_len = CertGetNameStringW(cert->pCert, CERT_NAME_ATTR_TYPE, 0,
                                      (void *)szOID_COMMON_NAME, cn,
                                      (DWORD)(sizeof(cn) / sizeof(cn[0])));
    if (org_len <= 1u || cn_len <= 1u ||
        wcscmp(org, SB_AUTHENTICODE_PUBLISHER) != 0 ||
        wcscmp(cn, SB_AUTHENTICODE_PUBLISHER) != 0) {
        char got_utf8[256] = {0};
        const wchar_t *shown = (org_len > 1u) ? org : ((cn_len > 1u) ? cn : L"(missing)");
        (void)sb_utf8_from_wide(shown, got_utf8, sizeof(got_utf8));
        if (err) {
            snprintf(err, err_cap, "Authenticode signature has unexpected publisher (%s)",
                     got_utf8[0] ? got_utf8 : "unknown");
        }
        goto done;
    }

    ok = true;

done:
    if (wtd.hWVTStateData) {
        wtd.dwStateAction = WTD_STATEACTION_CLOSE;
        (void)WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &policy, &wtd);
    }
    return ok;
}

// ============================================================================
// WinHTTP GET with redirect validation, size cap, incremental SHA-256
// ============================================================================
typedef struct {
    bool       to_file;
    HANDLE     file;
    char      *mem;
    size_t     mem_len;
    size_t     mem_cap;
    SbSha256Ctx *sha;
    uint64_t   received;
} SbUpdSink;

static bool sb_sink_write(SbUpdSink *s, const uint8_t *p, size_t n) {
    if (s->to_file) {
        size_t off = 0;
        while (off < n) {
            DWORD put = 0;
            DWORD chunk = (n - off) > 0x40000000u ? 0x40000000u : (DWORD)(n - off);
            if (!WriteFile(s->file, p + off, chunk, &put, NULL) || put != chunk) return false;
            off += put;
        }
    } else {
        if (s->mem_len + n > s->mem_cap) return false;
        memcpy(s->mem + s->mem_len, p, n);
        s->mem_len += n;
    }
    s->received += n;
    if (s->sha) sb_sha256_update(s->sha, p, n);
    return true;
}

static bool sb_url_allowed(const char *url, bool *out_allow_http) {
    if (out_allow_http) *out_allow_http = false;
    if (!url || !url[0] || url[0] == '-') return false;
    for (size_t i = 0; url[i]; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c < 0x20u || c == 0x7fu || c == ' ') return false;
    }
    if (strncmp(url, "https://", 8) == 0 && url[8] && url[8] != '/') return true;
    char ov[SB_UPD_URL_MAX];
    if (!sb_get_env_utf8(L"SWITCHBLADE_UPDATE_SERVICE", ov, sizeof(ov))) return false;
    if (strncmp(ov, "http://127.0.0.1", 16) != 0 && strncmp(ov, "http://localhost", 16) != 0) return false;
    if (strncmp(url, "http://127.0.0.1:", 17) == 0 || strncmp(url, "http://127.0.0.1/", 17) == 0 ||
        strncmp(url, "http://localhost:", 17) == 0 || strncmp(url, "http://localhost/", 17) == 0) {
        if (out_allow_http) *out_allow_http = true;
        return true;
    }
    return false;
}

static bool sb_is_valid_utf8(const uint8_t *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t b0 = s[i];
        if (b0 == 0) return false;
        if (b0 < 0x80u) { i++; continue; }
        if ((b0 & 0xE0u) == 0xC0u) {
            if (i + 1 >= n || b0 < 0xC2u || (s[i + 1] & 0xC0u) != 0x80u) return false;
            i += 2;
        } else if ((b0 & 0xF0u) == 0xE0u) {
            if (i + 2 >= n || (s[i + 1] & 0xC0u) != 0x80u || (s[i + 2] & 0xC0u) != 0x80u) return false;
            uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(s[i + 1] & 0x3Fu) << 6) | (s[i + 2] & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
            i += 3;
        } else if ((b0 & 0xF8u) == 0xF0u) {
            if (i + 3 >= n || b0 > 0xF4u || (s[i + 1] & 0xC0u) != 0x80u ||
                (s[i + 2] & 0xC0u) != 0x80u || (s[i + 3] & 0xC0u) != 0x80u) return false;
            uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(s[i + 1] & 0x3Fu) << 12) |
                          ((uint32_t)(s[i + 2] & 0x3Fu) << 6) | (s[i + 3] & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

static HINTERNET sb_winhttp_session(const wchar_t *ua) {
    HINTERNET s = WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) {
        s = WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (s) (void)WinHttpSetTimeouts(s, 10000, 10000, 30000, 30000);
    return s;
}

static void sb_close_http(HINTERNET req, HINTERNET conn) {
    if (req) (void)WinHttpCloseHandle(req);
    if (conn) (void)WinHttpCloseHandle(conn);
}

// Resolves an absolute or relative redirect Location against the current URL. Relative hops are
// re-validated by sb_url_allowed on the next loop iteration.
static bool sb_resolve_location(const char *current, const wchar_t *locw, char *out, size_t cap) {
    char loc[SB_UPD_URL_MAX];
    if (sb_utf8_from_wide(locw, loc, sizeof(loc)) == 0u) return false;
    if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0) {
        int w = snprintf(out, cap, "%s", loc);
        return w > 0 && (size_t)w < cap;
    }
    const char *scheme = strstr(current, "://");
    if (!scheme) return false;
    const char *authority = scheme + 3;
    const char *slash = strchr(authority, '/');
    size_t authority_len = slash ? (size_t)(slash - current) : strlen(current);
    int w;
    if (loc[0] == '/') {
        w = snprintf(out, cap, "%.*s%s", (int)authority_len, current, loc);
        return w > 0 && (size_t)w < cap;
    }
    if (loc[0] == '?') {
        const char *q = strchr(current, '?');
        size_t path_len = q ? (size_t)(q - current) : strlen(current);
        w = snprintf(out, cap, "%.*s%s", (int)path_len, current, loc);
        return w > 0 && (size_t)w < cap;
    }
    if (!slash) return false;
    const char *last = strrchr(authority, '/');
    if (!last) return false;
    size_t dir_len = (size_t)(last - current) + 1u;
    w = snprintf(out, cap, "%.*s%s", (int)dir_len, current, loc);
    return w > 0 && (size_t)w < cap;
}

// Returns the final HTTP status (200/304/...) or -1 with err set. Only a 200 body is read.
static int sb_http_get(const char *url, const char *ua, const char *etag, bool allow_http,
                       uint64_t max_bytes, uint64_t timeout_ms, SbUpdSink *sink,
                       char *etag_out, size_t etag_cap, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (etag_out && etag_cap) etag_out[0] = '\0';
    char current[SB_UPD_URL_MAX];
    if (strlen(url) >= sizeof(current)) return -1;
    strcpy(current, url);

    wchar_t wua[320];
    uint64_t ua_len = ua ? (uint64_t)strlen(ua) : 0u;
    if (ua_len == 0 || ua_len > 255u) {
        wcscpy(wua, L"switchblade/windows/0.1.0");
    } else {
        wchar_t *tmp = sb_wide_from_utf8((const uint8_t *)ua, ua_len);
        if (!tmp) {
            if (err) snprintf(err, err_cap, "invalid user agent");
            return -1;
        }
        if (wcslen(tmp) >= sizeof(wua) / sizeof(wua[0])) {
            free(tmp);
            if (err) snprintf(err, err_cap, "invalid user agent");
            return -1;
        }
        wcscpy(wua, tmp);
        free(tmp);
    }

    wchar_t wetag[600];
    wetag[0] = 0;
    if (etag && etag[0]) {
        wchar_t *tmp = sb_wide_from_utf8((const uint8_t *)etag, (uint64_t)strlen(etag));
        if (!tmp || wcslen(tmp) + 20u >= sizeof(wetag) / sizeof(wetag[0])) {
            free(tmp);
            if (err) snprintf(err, err_cap, "invalid etag");
            return -1;
        }
        wcscpy(wetag, tmp);
        free(tmp);
    }

    HINTERNET session = sb_winhttp_session(wua);
    if (!session) {
        if (err) snprintf(err, err_cap, "could not open WinHTTP session");
        return -1;
    }

    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    int status = -1;
    for (int hop = 0; hop <= 5; hop++) {
        if (GetTickCount64() >= deadline) {
            if (err) snprintf(err, err_cap, "network timeout");
            break;
        }
        bool http_now = false;
        if (!sb_url_allowed(current, &http_now) || (http_now && !allow_http)) {
            if (err) snprintf(err, err_cap, "redirect to disallowed URL");
            break;
        }
        wchar_t *wurl = sb_wide_from_utf8((const uint8_t *)current, (uint64_t)strlen(current));
        if (!wurl) {
            if (err) snprintf(err, err_cap, "invalid URL");
            break;
        }
        URL_COMPONENTS uc;
        ZeroMemory(&uc, sizeof(uc));
        uc.dwStructSize = (DWORD)sizeof(uc);
        uc.dwHostNameLength = (DWORD)-1;
        uc.dwUrlPathLength = (DWORD)-1;
        uc.dwExtraInfoLength = (DWORD)-1;
        if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || !uc.lpszHostName || uc.dwHostNameLength == 0) {
            free(wurl);
            if (err) snprintf(err, err_cap, "invalid URL");
            break;
        }
        wchar_t target[SB_UPD_PATH_MAX];
        target[0] = 0;
        size_t plen = uc.dwUrlPathLength < 2048u ? uc.dwUrlPathLength : 2048u;
        if (plen > 0) wcsncpy(target, uc.lpszUrlPath, plen);
        target[plen] = 0;
        size_t elen = uc.dwExtraInfoLength < 1024u ? uc.dwExtraInfoLength : 1024u;
        if (elen > 0) wcsncat(target, uc.lpszExtraInfo, elen);
        if (target[0] == 0) wcscpy(target, L"/");

        wchar_t host[256];
        size_t hlen = uc.dwHostNameLength < 255u ? uc.dwHostNameLength : 255u;
        if (hlen == 0) {
            free(wurl);
            if (err) snprintf(err, err_cap, "invalid URL");
            break;
        }
        wcsncpy(host, uc.lpszHostName, hlen);
        host[hlen] = 0;

        bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
        HINTERNET conn = WinHttpConnect(session, host, uc.nPort, 0);
        free(wurl);
        if (!conn) {
            if (err) snprintf(err, err_cap, "could not connect (%lu)", (unsigned long)GetLastError());
            break;
        }
        HINTERNET req = WinHttpOpenRequest(conn, L"GET", target, NULL, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           secure ? WINHTTP_FLAG_SECURE : 0);
        if (!req) {
            if (err) snprintf(err, err_cap, "could not open request (%lu)", (unsigned long)GetLastError());
            sb_close_http(NULL, conn);
            break;
        }
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        (void)WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy, (DWORD)sizeof(policy));
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
        (void)WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &decomp, (DWORD)sizeof(decomp));

        if (wetag[0]) {
            wchar_t hdr[768];
            int hw = swprintf(hdr, sizeof(hdr) / sizeof(hdr[0]), L"If-None-Match: %s", wetag);
            if (hw > 0 && (size_t)hw < sizeof(hdr) / sizeof(hdr[0])) {
                (void)WinHttpAddRequestHeaders(req, hdr, (DWORD)-1,
                                               WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
            }
        }

        BOOL sent = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
        if (!sent || !WinHttpReceiveResponse(req, NULL)) {
            DWORD e = GetLastError();
            if (err) snprintf(err, err_cap, "network error (%lu)", (unsigned long)e);
            sb_close_http(req, conn);
            break;
        }

        DWORD code = 0;
        DWORD clen = (DWORD)sizeof(code);
        if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &code, &clen, WINHTTP_NO_HEADER_INDEX)) {
            if (err) snprintf(err, err_cap, "could not read HTTP status");
            sb_close_http(req, conn);
            break;
        }

        if (code == 301u || code == 302u || code == 303u || code == 307u || code == 308u) {
            wchar_t loc[SB_UPD_URL_MAX];
            DWORD lsz = (DWORD)sizeof(loc);
            if (hop == 5 || !WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                                 loc, &lsz, WINHTTP_NO_HEADER_INDEX)) {
                if (err) snprintf(err, err_cap, "too many redirects");
                sb_close_http(req, conn);
                break;
            }
            char next[SB_UPD_URL_MAX];
            if (!sb_resolve_location(current, loc, next, sizeof(next)) || strlen(next) >= sizeof(current)) {
                if (err) snprintf(err, err_cap, "redirect to disallowed URL");
                sb_close_http(req, conn);
                break;
            }
            strcpy(current, next);
            sb_close_http(req, conn);
            continue;
        }

        status = (int)code;
        if (etag_out && etag_cap > 0) {
            wchar_t we[512];
            DWORD esz = (DWORD)sizeof(we);
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_ETAG, WINHTTP_HEADER_NAME_BY_INDEX,
                                    we, &esz, WINHTTP_NO_HEADER_INDEX)) {
                (void)sb_utf8_from_wide(we, etag_out, etag_cap);
            }
        }

        if (status == 200 && sink) {
            bool body_ok = true;
            for (;;) {
                if (GetTickCount64() >= deadline) {
                    if (err) snprintf(err, err_cap, "network timeout");
                    body_ok = false;
                    break;
                }
                uint8_t chunk[65536];
                DWORD got = 0;
                if (!WinHttpReadData(req, chunk, (DWORD)sizeof(chunk), &got)) {
                    if (err) snprintf(err, err_cap, "network error (%lu)", (unsigned long)GetLastError());
                    body_ok = false;
                    break;
                }
                if (got == 0) break;
                if (sink->received + got > max_bytes) {
                    if (err) snprintf(err, err_cap, "response exceeds size limit");
                    body_ok = false;
                    break;
                }
                if (!sb_sink_write(sink, chunk, got)) {
                    if (err) snprintf(err, err_cap, "disk write failed");
                    body_ok = false;
                    break;
                }
            }
            if (!body_ok) status = -1;
        }
        sb_close_http(req, conn);
        break;
    }

    (void)WinHttpCloseHandle(session);
    if (status < 0 && err && err[0] == '\0') snprintf(err, err_cap, "too many redirects");
    return status;
}

// ============================================================================
// Small filesystem helpers used by the updater
// ============================================================================
static bool sb_rm_rf(const wchar_t *path, int depth) {
    if (!path || !path[0] || depth > 12) return false;
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        if (attr & FILE_ATTRIBUTE_READONLY) (void)SetFileAttributesW(path, attr & ~FILE_ATTRIBUTE_READONLY);
        return DeleteFileW(path) != 0;
    }
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) return RemoveDirectoryW(path) != 0;

    wchar_t pattern[SB_UPD_PATH_MAX];
    int w = swprintf(pattern, SB_UPD_PATH_MAX, L"%s\\*", path);
    if (w < 0 || w >= (int)SB_UPD_PATH_MAX) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    bool ok = true;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            wchar_t child[SB_UPD_PATH_MAX];
            int cw = swprintf(child, SB_UPD_PATH_MAX, L"%s\\%s", path, fd.cFileName);
            if (cw < 0 || cw >= (int)SB_UPD_PATH_MAX || !sb_rm_rf(child, depth + 1)) ok = false;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
        ok = false;
    }
    if (ok && !RemoveDirectoryW(path)) ok = false;
    return ok;
}


static bool sb_exe_replaceable(const wchar_t *exe, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!exe || !exe[0]) {
        if (err) snprintf(err, err_cap, "could not resolve running executable");
        return false;
    }
    wchar_t dir[SB_UPD_PATH_MAX];
    int w = swprintf(dir, SB_UPD_PATH_MAX, L"%s", exe);
    if (w < 0 || w >= (int)SB_UPD_PATH_MAX) {
        if (err) snprintf(err, err_cap, "invalid executable path");
        return false;
    }
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (!slash) {
        if (err) snprintf(err, err_cap, "invalid executable path");
        return false;
    }
    if (slash == dir + 2 && dir[1] == L':') slash[1] = 0;
    else *slash = 0;

    LONG64 seq = InterlockedIncrement64(&g_win_tmp_seq);
    wchar_t probe[SB_UPD_PATH_MAX];
    int pw = swprintf(probe, SB_UPD_PATH_MAX, L"%s\\.switchblade-update-probe-%lu-%lld.tmp",
                      dir, (unsigned long)GetCurrentProcessId(), (long long)seq);
    if (pw < 0 || pw >= (int)SB_UPD_PATH_MAX) {
        if (err) snprintf(err, err_cap, "invalid executable path");
        return false;
    }
    HANDLE ph = CreateFileW(probe, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                            FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (ph == INVALID_HANDLE_VALUE) {
        char dir_utf8[SB_UPD_PATH_MAX];
        (void)sb_utf8_from_wide(dir, dir_utf8, sizeof(dir_utf8));
        if (err) snprintf(err, err_cap, "%s is not writable", dir_utf8);
        return false;
    }
    CloseHandle(ph);
    (void)DeleteFileW(probe);

    DWORD attr = GetFileAttributesW(exe);
    if (attr != INVALID_FILE_ATTRIBUTES) {
        if (attr & FILE_ATTRIBUTE_DIRECTORY) {
            char exe_utf8[SB_UPD_PATH_MAX];
            (void)sb_utf8_from_wide(exe, exe_utf8, sizeof(exe_utf8));
            if (err) snprintf(err, err_cap, "%s is a directory", exe_utf8);
            return false;
        }
        HANDLE eh = CreateFileW(exe, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (eh == INVALID_HANDLE_VALUE) {
            char exe_utf8[SB_UPD_PATH_MAX];
            (void)sb_utf8_from_wide(exe, exe_utf8, sizeof(exe_utf8));
            if (err) snprintf(err, err_cap, "%s is not writable", exe_utf8);
            return false;
        }
        CloseHandle(eh);
    }
    return true;
}

static bool sb_resolve_self_exe(wchar_t *out, size_t cap) {
    if (!out || cap < 4u) return false;
    DWORD n = GetModuleFileNameW(NULL, out, (DWORD)cap);
    if (n == 0 || n >= cap) {
        out[0] = 0;
        return false;
    }
    out[n] = 0;
    return true;
}

static bool sb_copy_verified(const wchar_t *src, const wchar_t *dst_tmp, const char expected[65],
                             char out_sha[65], char *err, size_t err_cap) {
    HANDLE in = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (in == INVALID_HANDLE_VALUE) {
        if (err) snprintf(err, err_cap, "could not open staged executable");
        return false;
    }
    HANDLE out = sb_create_private_file(dst_tmp);
    if (out == INVALID_HANDLE_VALUE) {
        CloseHandle(in);
        if (err) snprintf(err, err_cap, "could not create temporary executable in destination directory");
        return false;
    }
    SbSha256Ctx ctx;
    sb_sha256_init(&ctx);
    uint8_t buf[32768];
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(in, buf, (DWORD)sizeof(buf), &got, NULL)) {
            ok = false;
            break;
        }
        if (got == 0) break;
        sb_sha256_update(&ctx, buf, got);
        size_t off = 0;
        while (off < got) {
            DWORD put = 0;
            if (!WriteFile(out, buf + off, got - (DWORD)off, &put, NULL) || put == 0) {
                ok = false;
                break;
            }
            off += put;
        }
        if (!ok) break;
    }
    CloseHandle(in);
    char sha[65];
    sb_sha256_final_hex(&ctx, sha);
    if (ok && !FlushFileBuffers(out)) ok = false;
    CloseHandle(out);
    if (!ok) {
        DeleteFileW(dst_tmp);
        if (err) snprintf(err, err_cap, "failed to stage verified executable in destination directory");
        return false;
    }
    if (strcmp(sha, expected) != 0) {
        DeleteFileW(dst_tmp);
        if (err) snprintf(err, err_cap, "staged executable failed SHA-256 verification during copy");
        return false;
    }
    if (out_sha) memcpy(out_sha, sha, 65);
    return true;
}

// ============================================================================
// update_env
// ============================================================================
static uint64_t sb_idle_secs(void) {
    LASTINPUTINFO li;
    li.cbSize = (UINT)sizeof(li);
    if (!GetLastInputInfo(&li)) return 0u;
    DWORD now32 = (DWORD)GetTickCount64();
    DWORD delta = now32 - li.dwTime;
    return (uint64_t)(delta / 1000u);
}

// Treat full-screen apps, D3D full-screen, and presentation mode as display-sleep-prevented
// so unattended update restarts do not interrupt presentations, video, or games.
static bool sb_display_sleep_prevented(void) {
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (FAILED(SHQueryUserNotificationState(&state))) return false;
    return state == QUNS_BUSY ||
           state == QUNS_RUNNING_D3D_FULL_SCREEN ||
           state == QUNS_PRESENTATION_MODE;
}

// Drops a stale "<exe>.old" left by a previous in-place update now that the old image is unmapped.
static void sb_cleanup_old_exe(void) {
    wchar_t exe[SB_UPD_PATH_MAX];
    if (!sb_resolve_self_exe(exe, sizeof(exe) / sizeof(exe[0]))) return;
    size_t n = wcslen(exe);
    if (n + 5u > sizeof(exe) / sizeof(exe[0])) return;
    wcscat(exe, L".old");
    if (!DeleteFileW(exe)) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED || err == ERROR_FILE_NOT_FOUND || err == ERROR_SHARING_VIOLATION) {
            return;
        }
    }
}

uint64_t switchblade_mac_update_env(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    sb_cleanup_old_exe();

    wchar_t exe_w[SB_UPD_PATH_MAX];
    char exe[SB_UPD_PATH_MAX];
    if (!sb_resolve_self_exe(exe_w, sizeof(exe_w) / sizeof(exe_w[0])) ||
        sb_utf8_from_wide(exe_w, exe, sizeof(exe)) == 0u) {
        exe[0] = '\0';
    }

    char rep_err[512] = {0};
    bool rep_ok = exe[0] != '\0' && sb_exe_replaceable(exe_w, rep_err, sizeof(rep_err));

    char dis[32];
    int disabled = (sb_get_env_utf8(L"SWITCHBLADE_DISABLE_UPDATES", dis, sizeof(dis)) &&
                    strcmp(dis, "0") != 0 && _stricmp(dis, "false") != 0) ? 1 : 0;

    uint64_t idle_s = sb_idle_secs();
    char idle_env[32];
    if (sb_get_env_utf8(L"SWITCHBLADE_UPDATE_IDLE_SECS", idle_env, sizeof(idle_env)) &&
        idle_env[0] >= '0' && idle_env[0] <= '9') {
        idle_s = strtoull(idle_env, NULL, 10);
    }

    char svc[SB_UPD_URL_MAX];
    (void)sb_get_env_utf8(L"SWITCHBLADE_UPDATE_SERVICE", svc, sizeof(svc));
    int display_busy = sb_display_sleep_prevented() ? 1 : 0;

    const size_t rec_cap = 131072u;
    char *rec = (char *)malloc(rec_cap);
    if (!rec) return 0u;
    size_t off = (size_t)snprintf(rec, rec_cap, "windows\t");
    off = sb_tsv_escape_write(rec, rec_cap, off, exe);
    int w = snprintf(rec + off, rec_cap - off, "\t%d\t%llu\t%d\t",
                     disabled, (unsigned long long)idle_s, rep_ok ? 1 : 0);
    if (w <= 0 || off + (size_t)w >= rec_cap) {
        free(rec);
        return 0u;
    }
    off += (size_t)w;
    off = sb_tsv_escape_write(rec, rec_cap, off, rep_err);
    if (off + 1u >= rec_cap) {
        free(rec);
        return 0u;
    }
    rec[off++] = '\t';
    rec[off] = 0;
    off = sb_tsv_escape_write(rec, rec_cap, off, svc);
    int dw = snprintf(rec + off, rec_cap - off, "\t%d", display_busy);
    if (dw <= 0 || off + (size_t)dw >= rec_cap) {
        free(rec);
        return 0u;
    }
    off += (size_t)dw;
    uint64_t out = 0;
    if (off < (size_t)cap && off < rec_cap) {
        memcpy(buf, rec, off);
        buf[off] = 0;
        out = (uint64_t)off;
    }
    free(rec);
    return out;
}

// ============================================================================
// update_fetch
// ============================================================================
typedef struct {
    uint64_t host;
    bool     allow_http;
    char     url[SB_UPD_URL_MAX];
    char     ua[256];
    char     etag[512];
} SbUpdFetchJob;

static unsigned __stdcall sb_upd_fetch_thread(void *arg) {
    SbUpdFetchJob *j = (SbUpdFetchJob *)arg;
    sb_cleanup_old_exe();
    char *body = (char *)malloc(SB_UPD_MANIFEST_MAX + 1u);
    char err[512];
    char etag[512];
    if (!body) {
        const char *f[] = { "FETCH_ERR", "out of memory" };
        sb_upd_notify_fields(j->host, f, 2);
        free(j);
        return 0;
    }
    SbUpdSink sink;
    ZeroMemory(&sink, sizeof(sink));
    sink.mem = body;
    sink.mem_cap = SB_UPD_MANIFEST_MAX;

    int status = sb_http_get(j->url, j->ua, j->etag, j->allow_http, SB_UPD_MANIFEST_MAX,
                             20000, &sink, etag, sizeof(etag), err, sizeof(err));
    if (status < 0) {
        const char *f[] = { "FETCH_ERR", err[0] ? err : "network error" };
        sb_upd_notify_fields(j->host, f, 2);
    } else if (status == 304) {
        const char *f[] = { "NOT_MODIFIED" };
        sb_upd_notify_fields(j->host, f, 1);
    } else if (status == 200) {
        body[sink.mem_len] = 0;
        if (!sb_is_valid_utf8((const uint8_t *)body, sink.mem_len)) {
            const char *f[] = { "FETCH_ERR", "manifest is not valid UTF-8" };
            sb_upd_notify_fields(j->host, f, 2);
        } else {
            const char *f[] = { "MANIFEST", etag, body };
            sb_upd_notify_fields(j->host, f, 3);
        }
    } else {
        char msg[64];
        snprintf(msg, sizeof(msg), "HTTP %d", status);
        const char *f[] = { "FETCH_ERR", msg };
        sb_upd_notify_fields(j->host, f, 2);
    }
    free(body);
    free(j);
    return 0;
}

uint64_t switchblade_mac_update_fetch(uint64_t host, const uint8_t *u, uint64_t ul,
                                      const uint8_t *ua, uint64_t ual,
                                      const uint8_t *e, uint64_t el) {
    if (sb_is_headless(host) || !u || ul == 0u || ul >= SB_UPD_URL_MAX || ual >= 256u || el >= 512u) return 0u;
    SbUpdFetchJob *j = (SbUpdFetchJob *)calloc(1, sizeof(SbUpdFetchJob));
    if (!j) return 0u;
    j->host = host;
    if (!sb_cstr_from_slice(j->url, sizeof(j->url), u, ul) ||
        (ua && ual > 0u && !sb_cstr_from_slice(j->ua, sizeof(j->ua), ua, ual)) ||
        (e && el > 0u && !sb_cstr_from_slice(j->etag, sizeof(j->etag), e, el))) {
        free(j);
        return 0u;
    }
    if (j->ua[0] == '\0') snprintf(j->ua, sizeof(j->ua), "switchblade/windows/0.1.0");
    for (size_t i = 0; j->ua[i]; i++) {
        if ((unsigned char)j->ua[i] < 0x20u) { free(j); return 0u; }
    }
    for (size_t i = 0; j->etag[i]; i++) {
        if ((unsigned char)j->etag[i] < 0x20u) { free(j); return 0u; }
    }
    if (!sb_url_allowed(j->url, &j->allow_http)) {
        free(j);
        return 0u;
    }
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, sb_upd_fetch_thread, j, 0, NULL);
    if (!th) {
        free(j);
        return 0u;
    }
    CloseHandle(th);
    return 1u;
}

// ============================================================================
// update_stage
// ============================================================================
typedef struct {
    uint64_t host;
    bool     allow_http;
    uint64_t expected_size;
    char     url[SB_UPD_URL_MAX];
    char     ua[256];
    char     sha[65];
    char     ver[128];
    char     root[1024];
} SbUpdStageJob;

static bool sb_scan_tree(const wchar_t *dir, int depth, uint64_t *io_bytes,
                         wchar_t *found, size_t found_cap, int *io_count) {
    if (depth > 4) return false;
    wchar_t pattern[SB_UPD_PATH_MAX];
    int w = swprintf(pattern, SB_UPD_PATH_MAX, L"%s\\*", dir);
    if (w < 0 || w >= (int)SB_UPD_PATH_MAX) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool ok = true;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        wchar_t full[SB_UPD_PATH_MAX];
        int cw = swprintf(full, SB_UPD_PATH_MAX, L"%s\\%s", dir, fd.cFileName);
        if (cw < 0 || cw >= (int)SB_UPD_PATH_MAX) { ok = false; break; }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { ok = false; break; }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!sb_scan_tree(full, depth + 1, io_bytes, found, found_cap, io_count)) { ok = false; break; }
        } else {
            uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            if (sz > SB_UPD_ARTIFACT_MAX - *io_bytes) { ok = false; break; }
            *io_bytes += sz;
            if (sb_is_pe64_file(full)) {
                (*io_count)++;
                bool prefer = (wcsncmp(fd.cFileName, L"switchblade", 11) == 0);
                if (*io_count == 1 || prefer) {
                    int cpy = swprintf(found, found_cap, L"%s", full);
                    if (cpy < 0 || (size_t)cpy >= found_cap) { ok = false; break; }
                }
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

static bool sb_untar_gz(const wchar_t *gz, const wchar_t *out_dir, char *err, size_t err_cap) {
    wchar_t sysroot[MAX_PATH];
    UINT n = GetSystemWindowsDirectoryW(sysroot, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        if (err) snprintf(err, err_cap, "could not locate tar.exe");
        return false;
    }
    wchar_t tar[MAX_PATH];
    int tw = swprintf(tar, MAX_PATH, L"%s\\System32\\tar.exe", sysroot);
    if (tw < 0 || tw >= MAX_PATH || GetFileAttributesW(tar) == INVALID_FILE_ATTRIBUTES) {
        if (err) snprintf(err, err_cap, "tar is required to unpack .tar.gz update");
        return false;
    }
    wchar_t cmd[SB_UPD_PATH_MAX * 3u];
    int cw = swprintf(cmd, SB_UPD_PATH_MAX * 3u, L"\"%s\" -xzf \"%s\" -C \"%s\"", tar, gz, out_dir);
    if (cw < 0 || cw >= (int)(SB_UPD_PATH_MAX * 3u)) {
        if (err) snprintf(err, err_cap, "invalid update archive path");
        return false;
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = (DWORD)sizeof(si);
    if (!CreateProcessW(tar, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        if (err) snprintf(err, err_cap, "could not run tar (%lu)", (unsigned long)GetLastError());
        return false;
    }
    DWORD wr = WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    if (wr == WAIT_OBJECT_0) (void)GetExitCodeProcess(pi.hProcess, &code);
    else (void)TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (wr != WAIT_OBJECT_0 || code != 0) {
        if (err) snprintf(err, err_cap, "could not unpack .tar.gz update");
        return false;
    }
    return true;
}

static unsigned __stdcall sb_upd_stage_thread(void *arg) {
    SbUpdStageJob *j = (SbUpdStageJob *)arg;
    wchar_t clean_ver[64];
    size_t cv = 0;
    for (size_t i = 0; j->ver[i] && cv + 1u < sizeof(clean_ver) / sizeof(clean_ver[0]); i++) {
        unsigned char c = (unsigned char)j->ver[i];
        wchar_t wc = (isalnum((int)c) || c == '.' || c == '-' || c == '_') ? (wchar_t)c : L'_';
        clean_ver[cv++] = wc;
    }
    clean_ver[cv] = 0;

    wchar_t *wroot = sb_wide_from_utf8((const uint8_t *)j->root, (uint64_t)strlen(j->root));
    if (!wroot) {
        const char *f[] = { "STAGE_ERR", "invalid update cache directory" };
        sb_upd_notify_fields(j->host, f, 2);
        free(j);
        return 0;
    }
    sb_normalize_slashes(wroot);
    wchar_t root[SB_UPD_PATH_MAX];
    int rw = swprintf(root, SB_UPD_PATH_MAX, L"%s", wroot);
    free(wroot);
    if (rw < 0 || rw >= (int)SB_UPD_PATH_MAX || !sb_mkdirs(root)) {
        const char *f[] = { "STAGE_ERR", "could not create update cache directory" };
        sb_upd_notify_fields(j->host, f, 2);
        free(j);
        return 0;
    }

    wchar_t stage[SB_UPD_PATH_MAX];
    bool made = false;
    for (int attempt = 0; attempt < 8 && !made; attempt++) {
        LONG64 seq = InterlockedIncrement64(&g_win_tmp_seq);
        int sw = swprintf(stage, SB_UPD_PATH_MAX, L"%s\\stage-%s-%lu-%lld", root,
                          clean_ver[0] ? clean_ver : L"next",
                          (unsigned long)GetCurrentProcessId(), (long long)seq);
        if (sw < 0 || sw >= (int)SB_UPD_PATH_MAX) break;
        PSECURITY_DESCRIPTOR sd = sb_owner_sd(true);
        if (!sd) break;
        SECURITY_ATTRIBUTES sa;
        sa.nLength = (DWORD)sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        if (CreateDirectoryW(stage, &sa)) made = true;
        LocalFree(sd);
    }
    if (!made) {
        const char *f[] = { "STAGE_ERR", "could not create staging directory" };
        sb_upd_notify_fields(j->host, f, 2);
        free(j);
        return 0;
    }

    wchar_t dl[SB_UPD_PATH_MAX];
    wchar_t bin[SB_UPD_PATH_MAX];
    int dw = swprintf(dl, SB_UPD_PATH_MAX, L"%s\\download.part", stage);
    int bw = swprintf(bin, SB_UPD_PATH_MAX, L"%s\\switchblade.exe", stage);
    if (dw < 0 || dw >= (int)SB_UPD_PATH_MAX || bw < 0 || bw >= (int)SB_UPD_PATH_MAX) {
        (void)sb_rm_rf(stage, 0);
        const char *f[] = { "STAGE_ERR", "update cache path is too long" };
        sb_upd_notify_fields(j->host, f, 2);
        free(j);
        return 0;
    }

    const char *fail = NULL;
    char fail_buf[512] = {0};
    HANDLE out = sb_create_private_file(dl);
    if (out == INVALID_HANDLE_VALUE) {
        (void)sb_rm_rf(stage, 0);
        const char *f[] = { "STAGE_ERR", "could not create update download" };
        sb_upd_notify_fields(j->host, f, 2);
        free(j);
        return 0;
    }
    SbSha256Ctx ctx;
    sb_sha256_init(&ctx);
    SbUpdSink sink;
    ZeroMemory(&sink, sizeof(sink));
    sink.to_file = true;
    sink.file = out;
    sink.sha = &ctx;

    char err[512];
    int status = sb_http_get(j->url, j->ua, NULL, j->allow_http, j->expected_size,
                             300000, &sink, NULL, 0, err, sizeof(err));
    CloseHandle(out);
    if (status < 0) {
        snprintf(fail_buf, sizeof(fail_buf), "%s", err[0] ? err : "download failed");
        fail = fail_buf;
    } else if (status != 200) {
        snprintf(fail_buf, sizeof(fail_buf), "download HTTP %d", status);
        fail = fail_buf;
    }

    char dl_sha[65] = {0};
    if (!fail) {
        uint64_t dl_size = 0;
        if (!sb_sha256_file_wide(dl, dl_sha, &dl_size)) {
            fail = "could not hash downloaded update";
        } else if (dl_size != j->expected_size) {
            snprintf(fail_buf, sizeof(fail_buf), "size mismatch (%llu vs %llu)",
                     (unsigned long long)dl_size, (unsigned long long)j->expected_size);
            fail = fail_buf;
        } else if (strcmp(dl_sha, j->sha) != 0) {
            fail = "SHA-256 verification failed";
        }
    }

    if (!fail) {
        uint8_t magic[4] = {0};
        DWORD got = 0;
        if (!sb_read_file_head(dl, magic, 4u, &got)) {
            fail = "could not read downloaded update";
        } else if (got == 4u && magic[0] == 'M' && magic[1] == 'Z') {
            if (!sb_is_pe64_file(dl)) {
                fail = "downloaded Windows binary has unsupported architecture";
            } else if (!sb_move_file_retry(dl, bin, MOVEFILE_REPLACE_EXISTING)) {
                fail = "could not finalize staged executable";
            }
        } else if (got >= 2u && magic[0] == 0x1fu && magic[1] == 0x8bu) {
            wchar_t unpack[SB_UPD_PATH_MAX];
            int uw = swprintf(unpack, SB_UPD_PATH_MAX, L"%s\\unpacked", stage);
            PSECURITY_DESCRIPTOR sd = sb_owner_sd(true);
            bool dir_ok = false;
            if (uw > 0 && uw < (int)SB_UPD_PATH_MAX && sd) {
                SECURITY_ATTRIBUTES sa;
                sa.nLength = (DWORD)sizeof(sa);
                sa.lpSecurityDescriptor = sd;
                sa.bInheritHandle = FALSE;
                dir_ok = CreateDirectoryW(unpack, &sa) != 0;
            }
            LocalFree(sd);
            if (!dir_ok) {
                fail = "could not create unpack directory";
            } else if (!sb_untar_gz(dl, unpack, err, sizeof(err))) {
                snprintf(fail_buf, sizeof(fail_buf), "%s", err);
                fail = fail_buf;
            } else {
                (void)DeleteFileW(dl);
                uint64_t total = 0;
                wchar_t found[SB_UPD_PATH_MAX];
                found[0] = 0;
                int count = 0;
                if (!sb_scan_tree(unpack, 0, &total, found, SB_UPD_PATH_MAX, &count) ||
                    count != 1 || !found[0]) {
                    fail = "update archive must contain a single safe PE64 binary";
                } else if (!sb_move_file_retry(found, bin, MOVEFILE_REPLACE_EXISTING)) {
                    fail = "could not stage unpacked executable";
                }
            }
            (void)sb_rm_rf(unpack, 0);
        } else {
            fail = "downloaded update is neither a PE binary nor a .tar.gz archive";
        }
    }
    if (!fail && !sb_verify_authenticode(bin, fail_buf, sizeof(fail_buf))) {
        fail = fail_buf[0] ? fail_buf : "Authenticode signature verification failed";
    }

    if (fail) {
        (void)sb_rm_rf(stage, 0);
        const char *f[] = { "STAGE_ERR", fail };
        sb_upd_notify_fields(j->host, f, 2);
    } else {
        char stage_utf8[SB_UPD_PATH_MAX];
        char bin_utf8[SB_UPD_PATH_MAX];
        if (sb_utf8_from_wide(stage, stage_utf8, sizeof(stage_utf8)) == 0u ||
            sb_utf8_from_wide(bin, bin_utf8, sizeof(bin_utf8)) == 0u) {
            (void)sb_rm_rf(stage, 0);
            const char *f[] = { "STAGE_ERR", "could not encode staging path" };
            sb_upd_notify_fields(j->host, f, 2);
        } else {
            const char *f[] = { "STAGED", j->ver, j->sha, stage_utf8, bin_utf8 };
            sb_upd_notify_fields(j->host, f, 5);
        }
    }
    free(j);
    return 0;
}

uint64_t switchblade_mac_update_stage(uint64_t h, const uint8_t *u, uint64_t ul,
                                      const uint8_t *ua, uint64_t ual,
                                      const uint8_t *sh, uint64_t shl, uint64_t es,
                                      const uint8_t *v, uint64_t vl,
                                      const uint8_t *w, uint64_t wl) {
    if (sb_is_headless(h) || !u || ul == 0u || ul >= SB_UPD_URL_MAX || ual >= 256u ||
        !sh || shl != 64u || es == 0u || es > SB_UPD_ARTIFACT_MAX ||
        !v || vl == 0u || vl >= 128u || !w || wl == 0u || wl >= 1024u) return 0u;
    SbUpdStageJob *j = (SbUpdStageJob *)calloc(1, sizeof(SbUpdStageJob));
    if (!j) return 0u;
    j->host = h;
    j->expected_size = es;
    if (!sb_cstr_from_slice(j->url, sizeof(j->url), u, ul) ||
        (ua && ual > 0u && !sb_cstr_from_slice(j->ua, sizeof(j->ua), ua, ual)) ||
        !sb_cstr_from_slice(j->ver, sizeof(j->ver), v, vl) ||
        !sb_cstr_from_slice(j->root, sizeof(j->root), w, wl)) {
        free(j);
        return 0u;
    }
    if (j->ua[0] == '\0') snprintf(j->ua, sizeof(j->ua), "switchblade/windows/0.1.0");
    for (int i = 0; i < 64; i++) {
        int hv = sb_hex_val((char)sh[i]);
        if (hv < 0) { free(j); return 0u; }
        j->sha[i] = (char)((hv < 10) ? ('0' + hv) : ('a' + (hv - 10)));
    }
    j->sha[64] = 0;
    if (strstr(j->root, "..") != NULL || !sb_url_allowed(j->url, &j->allow_http)) {
        free(j);
        return 0u;
    }
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, sb_upd_stage_thread, j, 0, NULL);
    if (!th) {
        free(j);
        return 0u;
    }
    CloseHandle(th);
    return 1u;
}

// ============================================================================
// update_install
// ============================================================================
typedef struct {
    uint64_t host;
    char     staged_bin[SB_UPD_PATH_MAX];
    char     staged_dir[SB_UPD_PATH_MAX];
    char     dest_exe[SB_UPD_PATH_MAX];
    char     ver[128];
    char     sha[65];
} SbUpdInstallJob;

static bool sb_relaunch(const wchar_t *dest, char *err, size_t err_cap) {
    wchar_t cmd[SB_UPD_PATH_MAX + 64u];
    int cw = swprintf(cmd, SB_UPD_PATH_MAX + 64u, L"\"%s\" --background", dest);
    if (cw < 0 || cw >= (int)(SB_UPD_PATH_MAX + 64u)) {
        if (err) snprintf(err, err_cap, "invalid executable path");
        return false;
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = (DWORD)sizeof(si);
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    BOOL ok = CreateProcessW(dest, cmd, NULL, NULL, FALSE,
                             flags | CREATE_BREAKAWAY_FROM_JOB, NULL, NULL, &si, &pi);
    if (!ok && GetLastError() == ERROR_ACCESS_DENIED) {
        // Parent job objects without JOB_OBJECT_LIMIT_BREAKAWAY_OK deny breakaway; retry without it.
        ZeroMemory(&pi, sizeof(pi));
        ok = CreateProcessW(dest, cmd, NULL, NULL, FALSE, flags, NULL, NULL, &si, &pi);
    }
    if (!ok) {
        if (err) snprintf(err, err_cap, "CreateProcess failed (%lu)", (unsigned long)GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// Updates DisplayVersion in the per-user Inno Setup uninstall entry when the
// swapped executable lives in that entry's InstallLocation. Portable builds
// have no key (RegOpenKeyExW never creates one) and are left untouched.
static void sb_upd_sync_uninstall_version(const wchar_t *dest_dir, const char *ver) {
    if (!dest_dir || !dest_dir[0] || !sb_upd_valid_display_version(ver)) return;
    HKEY key = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, SB_UPD_UNINSTALL_SUBKEY_W, 0u,
                      KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS) {
        return;
    }
    wchar_t loc_w[SB_UPD_PATH_MAX];
    DWORD type = 0u;
    DWORD cb = (DWORD)((SB_UPD_PATH_MAX - 1u) * sizeof(wchar_t));
    LSTATUS q = RegQueryValueExW(key, L"InstallLocation", NULL, &type, (LPBYTE)loc_w, &cb);
    if (q == ERROR_SUCCESS && type == REG_SZ && cb >= sizeof(wchar_t)) {
        loc_w[cb / sizeof(wchar_t)] = L'\0';
        char loc_u8[SB_UPD_PATH_MAX];
        char dst_u8[SB_UPD_PATH_MAX];
        if (sb_utf8_from_wide(loc_w, loc_u8, sizeof(loc_u8)) > 0u &&
            sb_utf8_from_wide(dest_dir, dst_u8, sizeof(dst_u8)) > 0u &&
            sb_upd_same_install_dir_utf8(loc_u8, dst_u8)) {
            wchar_t *wver = sb_wide_from_utf8((const uint8_t *)ver, (uint64_t)strlen(ver));
            if (wver) {
                DWORD vcb = (DWORD)((wcslen(wver) + 1u) * sizeof(wchar_t));
                (void)RegSetValueExW(key, L"DisplayVersion", 0u, REG_SZ, (const BYTE *)wver, vcb);
                free(wver);
            }
        }
    }
    (void)RegCloseKey(key);
}

static unsigned __stdcall sb_upd_install_thread(void *arg) {
    SbUpdInstallJob *j = (SbUpdInstallJob *)arg;
    char expected[65];
    memcpy(expected, j->sha, 65);
    // Always verify strictly against the caller-supplied SHA-256; never trust a digest file on disk.
    wchar_t *wdir = NULL;
    if (j->staged_dir[0]) {
        wdir = sb_wide_from_utf8((const uint8_t *)j->staged_dir, (uint64_t)strlen(j->staged_dir));
        if (wdir) sb_normalize_slashes(wdir);
    }
    if (strlen(expected) != 64u) {
        if (wdir) (void)sb_rm_rf(wdir, 0);
        free(wdir);
        const char *f[] = { "INSTALL_ERR", j->sha, "missing expected SHA-256 digest" };
        sb_upd_notify_fields(j->host, f, 3);
        free(j);
        return 0;
    }
    wchar_t *wbin = sb_wide_from_utf8((const uint8_t *)j->staged_bin, (uint64_t)strlen(j->staged_bin));
    wchar_t *wdest = sb_wide_from_utf8((const uint8_t *)j->dest_exe, (uint64_t)strlen(j->dest_exe));
    if (!wbin || !wdest) {
        free(wbin);
        free(wdest);
        free(wdir);
        const char *f[] = { "INSTALL_ERR", j->sha, "invalid update path" };
        sb_upd_notify_fields(j->host, f, 3);
        free(j);
        return 0;
    }
    sb_normalize_slashes(wbin);
    sb_normalize_slashes(wdest);

    char actual[65] = {0};
    if (!sb_is_pe64_file(wbin) || !sb_sha256_file_wide(wbin, actual, NULL) || strcmp(actual, expected) != 0) {
        if (wdir) (void)sb_rm_rf(wdir, 0);
        const char *f[] = { "INSTALL_ERR", j->sha, "staged executable failed SHA-256 or PE verification" };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }

    char sig_err[256] = {0};
    if (!sb_verify_authenticode(wbin, sig_err, sizeof(sig_err))) {
        if (wdir) (void)sb_rm_rf(wdir, 0);
        const char *f[] = { "INSTALL_ERR", j->sha, sig_err[0] ? sig_err : "Authenticode signature verification failed" };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }

    char rep_err[256];
    if (!sb_exe_replaceable(wdest, rep_err, sizeof(rep_err))) {
        const char *f[] = { "INSTALL_ERR", j->sha, rep_err[0] ? rep_err : "destination is not writable" };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }

    wchar_t dest_dir[SB_UPD_PATH_MAX];
    int dw = swprintf(dest_dir, SB_UPD_PATH_MAX, L"%s", wdest);
    if (dw < 0 || dw >= (int)SB_UPD_PATH_MAX) {
        const char *f[] = { "INSTALL_ERR", j->sha, "invalid destination executable path" };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }
    wchar_t *slash = wcsrchr(dest_dir, L'\\');
    if (!slash) {
        const char *f[] = { "INSTALL_ERR", j->sha, "invalid destination executable path" };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }
    if (slash == dest_dir + 2 && dest_dir[1] == L':') slash[1] = 0;
    else *slash = 0;

    LONG64 seq = InterlockedIncrement64(&g_win_tmp_seq);
    wchar_t tmp[SB_UPD_PATH_MAX];
    int tw = swprintf(tmp, SB_UPD_PATH_MAX, L"%s\\.switchblade-update-%lu-%lld.exe",
                      dest_dir, (unsigned long)GetCurrentProcessId(), (long long)seq);
    if (tw < 0 || tw >= (int)SB_UPD_PATH_MAX) {
        const char *f[] = { "INSTALL_ERR", j->sha, "destination path is too long" };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }
    (void)DeleteFileW(tmp);

    char copy_sha[65] = {0};
    char copy_err[256];
    if (!sb_copy_verified(wbin, tmp, expected, copy_sha, copy_err, sizeof(copy_err))) {
        const char *f[] = { "INSTALL_ERR", j->sha, copy_err[0] ? copy_err : "could not stage executable" };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }
    (void)copy_sha;

    // Re-verify the owner-only copy in the destination directory before swapping to close TOCTOU.
    if (!sb_verify_authenticode(tmp, sig_err, sizeof(sig_err))) {
        (void)DeleteFileW(tmp);
        if (wdir) (void)sb_rm_rf(wdir, 0);
        const char *f[] = { "INSTALL_ERR", j->sha, sig_err[0] ? sig_err : "Authenticode signature verification failed" };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }

    wchar_t old[SB_UPD_PATH_MAX];
    int ow = swprintf(old, SB_UPD_PATH_MAX, L"%s.old", wdest);
    if (ow < 0 || ow >= (int)SB_UPD_PATH_MAX) {
        (void)DeleteFileW(tmp);
        const char *f[] = { "INSTALL_ERR", j->sha, "destination path is too long" };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }
    (void)DeleteFileW(old);
    DWORD dest_attr = GetFileAttributesW(wdest);
    if (dest_attr != INVALID_FILE_ATTRIBUTES && !sb_move_file_retry(wdest, old, MOVEFILE_REPLACE_EXISTING)) {
        DWORD err = GetLastError();
        (void)DeleteFileW(tmp);
        char msg[128];
        snprintf(msg, sizeof(msg), "could not move running executable aside (%lu)", (unsigned long)err);
        const char *f[] = { "INSTALL_ERR", j->sha, msg };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }
    if (!sb_move_file_retry(tmp, wdest, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        if (dest_attr != INVALID_FILE_ATTRIBUTES) (void)sb_move_file_retry(old, wdest, MOVEFILE_REPLACE_EXISTING);
        (void)DeleteFileW(tmp);
        char msg[128];
        snprintf(msg, sizeof(msg), "could not swap new executable into place (%lu)", (unsigned long)err);
        const char *f[] = { "INSTALL_ERR", j->sha, msg };
        sb_upd_notify_fields(j->host, f, 3);
        free(wbin);
        free(wdest);
        free(wdir);
        free(j);
        return 0;
    }
    sb_upd_sync_uninstall_version(dest_dir, j->ver);
    if (wdir) (void)sb_rm_rf(wdir, 0);

    // Tear down the control socket, low-level keyboard hook, and tray icon before spawning the
    // replacement so it can bind cleanly and no ghost icon lingers.
    if (switchblade_mac_ctl_stop) (void)switchblade_mac_ctl_stop(j->host);
    if (switchblade_win_keys_shutdown) switchblade_win_keys_shutdown();
    if (switchblade_win_tray_shutdown) switchblade_win_tray_shutdown();

    char rel_err[256];
    if (!sb_relaunch(wdest, rel_err, sizeof(rel_err))) {
        if (j->host != 0u && switchblade_mac_set_menu_bar_visible) {
            (void)switchblade_mac_set_menu_bar_visible(j->host, 1u);
        }
        char msg[384];
        snprintf(msg, sizeof(msg), "Switchblade %s is installed; quit and reopen (%s)",
                 j->ver, rel_err[0] ? rel_err : "relaunch failed");
        const char *f[] = { "INSTALL_ERR", j->sha, msg };
        sb_upd_notify_fields(j->host, f, 3);
    } else {
        // Terminate immediately (not exit(), which would run atexit handlers on this worker
        // thread while the UI thread is active) so the OS releases UI-thread RegisterHotKey
        // bindings before the new process registers its own.
        ExitProcess(0);
    }
    free(wbin);
    free(wdest);
    free(wdir);
    free(j);
    return 0;
}

uint64_t switchblade_mac_update_install(uint64_t h, const uint8_t *sa, uint64_t sal,
                                        const uint8_t *sd, uint64_t sdl,
                                        const uint8_t *da, uint64_t dal,
                                        const uint8_t *v, uint64_t vl,
                                        const uint8_t *sh, uint64_t shl) {
    if (sb_is_headless(h) || !sa || sal == 0u || sal >= SB_UPD_PATH_MAX || sdl >= SB_UPD_PATH_MAX ||
        !da || dal == 0u || dal >= SB_UPD_PATH_MAX || !v || vl == 0u || vl >= 128u ||
        !sh || shl != 64u) return 0u;
    SbUpdInstallJob *j = (SbUpdInstallJob *)calloc(1, sizeof(SbUpdInstallJob));
    if (!j) return 0u;
    j->host = h;
    if (!sb_cstr_from_slice(j->staged_bin, sizeof(j->staged_bin), sa, sal) ||
        !sb_cstr_from_slice(j->dest_exe, sizeof(j->dest_exe), da, dal) ||
        !sb_cstr_from_slice(j->ver, sizeof(j->ver), v, vl) ||
        (sd && sdl > 0u && !sb_cstr_from_slice(j->staged_dir, sizeof(j->staged_dir), sd, sdl))) {
        free(j);
        return 0u;
    }
    for (int i = 0; i < 64; i++) {
        int hv = sb_hex_val((char)sh[i]);
        if (hv < 0) { free(j); return 0u; }
        j->sha[i] = (char)((hv < 10) ? ('0' + hv) : ('a' + (hv - 10)));
    }
    j->sha[64] = 0;
    if (strstr(j->staged_bin, "..") != NULL ||
        (j->staged_dir[0] && strstr(j->staged_dir, "..") != NULL)) {
        free(j);
        return 0u;
    }
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, sb_upd_install_thread, j, 0, NULL);
    if (!th) {
        free(j);
        return 0u;
    }
    CloseHandle(th);
    return 1u;
}

// ============================================================================
// update_remove_dir
// ============================================================================
static bool sb_expected_update_parent(wchar_t *out, size_t cap) {
    wchar_t *home = sb_get_env_wide_alloc(L"SWITCHBLADE_HOME");
    if (home) {
        sb_normalize_slashes(home);
        size_t len = wcslen(home);
        while (len > 3u && home[len - 1u] == L'\\') home[--len] = 0;
        int w = swprintf(out, cap, L"%s\\cache\\updates", home);
        free(home);
        return w > 0 && (size_t)w < cap;
    }
    wchar_t *local = sb_get_env_wide_alloc(L"LOCALAPPDATA");
    if (!local) return false;
    sb_normalize_slashes(local);
    size_t len = wcslen(local);
    while (len > 3u && local[len - 1u] == L'\\') local[--len] = 0;
    int w = swprintf(out, cap, L"%s\\switchblade\\updates", local);
    free(local);
    return w > 0 && (size_t)w < cap;
}

uint64_t switchblade_mac_update_remove_dir(const uint8_t *p, uint64_t pl) {
    if (!p || pl == 0u || pl >= SB_UPD_PATH_MAX) return 0u;
    wchar_t *wraw = sb_wide_from_utf8(p, pl);
    if (!wraw) return 0u;
    sb_normalize_slashes(wraw);
    size_t rlen = wcslen(wraw);
    while (rlen > 1u && wraw[rlen - 1u] == L'\\') wraw[--rlen] = 0;
    if (wcsstr(wraw, L"..") != NULL) {
        free(wraw);
        return 0u;
    }
    wchar_t parent[SB_UPD_PATH_MAX];
    if (!sb_expected_update_parent(parent, SB_UPD_PATH_MAX)) {
        free(wraw);
        return 0u;
    }
    size_t plen = wcslen(parent);
    if (wcslen(wraw) <= plen + 1u || _wcsnicmp(wraw, parent, plen) != 0 || wraw[plen] != L'\\') {
        free(wraw);
        return 0u;
    }
    const wchar_t *base = wraw + plen + 1u;
    if (wcsncmp(base, L"stage-", 6) != 0 && wcsncmp(base, L"switchblade-update-", 19) != 0) {
        free(wraw);
        return 0u;
    }
    bool ok = sb_rm_rf(wraw, 0);
    free(wraw);
    return ok ? 1u : 0u;
}

uint64_t switchblade_mac_update_drain(uint64_t h, uint8_t *b, uint64_t c) {
    (void)h;
    return sb_ring_drain(b, c);
}

// ============================================================================
// Timers and scheduled meeting reminders share the launcher's one tray icon.
extern uint64_t switchblade_win_tray_balloon(const wchar_t *title, const wchar_t *body, const wchar_t *url, bool sound);
#define SB_NOTIFY_URL_CAP 512u
#define SB_MEETING_MAX 16u
#define SB_MEETING_HORIZON_S 86400u

typedef struct {
    uint64_t fire_ms;
    char title[128];
    char body[544];
    char url[SB_NOTIFY_URL_CAP];
} SbMeeting;

static SbMeeting g_meetings[SB_MEETING_MAX];
static size_t g_meeting_count;
static uint64_t g_meeting_host;
static SRWLOCK g_meeting_lock = SRWLOCK_INIT;
static HANDLE g_meeting_wake = NULL;
static INIT_ONCE g_meeting_once = INIT_ONCE_STATIC_INIT;

static bool sb_notify_url_allowed(const wchar_t *url) {
    if (!url || url[0] == L'\0') return false;
    static const wchar_t *schemes[] = {
        L"https://", L"http://", L"zoommtg://", L"zoomus://", L"msteams://",
        L"webex://", L"slack://", L"discord://",
        L"facetime://", L"facetime-audio://"
    };
    for (size_t i = 0; i < sizeof(schemes) / sizeof(schemes[0]); i++) {
        size_t n = wcslen(schemes[i]);
        if (_wcsnicmp(url, schemes[i], n) == 0) return true;
    }
    return false;
}


static void sb_notify_sanitize(const uint8_t *src, uint64_t len, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = '\0';
    if (!src || len == 0u) return;
    size_t n = sb_utf8_floor(src, (size_t)len, cap - 1u);
    for (size_t i = 0; i < n; i++) {
        uint8_t c = src[i];
        dst[i] = (c < 0x20u || c == 0x7Fu) ? ' ' : (char)c;
    }
    dst[n] = '\0';
}

uint64_t switchblade_mac_notify_ask(uint64_t host) {
    return sb_is_headless(host) ? 0u : 1u;
}

// Post one balloon. The url makes it clickable (Join) and sound lets the shell play its
// default notification sound (matching macOS UNNotificationSound.defaultSound).
static uint64_t sb_notify_post(const char *title, const char *body, const char *url, bool sound) {
    if (!title || title[0] == '\0') return 0u;
    wchar_t *wt = sb_wide_from_utf8((const uint8_t *)title, (uint64_t)strlen(title));
    if (!wt) return 0u;
    wchar_t *wb = sb_wide_from_utf8((const uint8_t *)(body ? body : ""), (uint64_t)strlen(body ? body : ""));
    wchar_t *wu = url && *url ? sb_wide_from_utf8((const uint8_t *)url, strlen(url)) : NULL;
    uint64_t shown = switchblade_win_tray_balloon(wt, wb, sb_notify_url_allowed(wu) ? wu : NULL, sound);
    free(wu);
    free(wt);
    free(wb);
    return shown;
}

uint64_t switchblade_mac_notify(uint64_t host, const uint8_t *title, uint64_t title_len,
                                const uint8_t *body, uint64_t body_len) {
    if (sb_is_headless(host) || !title || title_len == 0u || title_len > 96u || body_len > 512u) return 0u;
    char title_buf[128];
    char body_buf[544];
    sb_notify_sanitize(title, title_len, title_buf, sizeof(title_buf));
    sb_notify_sanitize(body, body_len, body_buf, sizeof(body_buf));
    return sb_notify_post(title_buf, body_buf, "", true);
}

// Wall-clock UTC in milliseconds (FILETIME 100 ns ticks since 1601-01-01 / 10000).
// Unlike GetTickCount64(), this advances across sleep and hibernate.
static uint64_t sb_utc_now_ms(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (uint64_t)(u.QuadPart / 10000uLL);
}

#define SB_MEETING_WAIT_CAP_MS 30000u

static unsigned __stdcall sb_meeting_thread(void *arg) {
    (void)arg;
    HANDLE timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    for (;;) {
        uint64_t host;
        uint64_t now;
        uint64_t next_fire_ms = 0u;
        DWORD wait_ms = INFINITE;
        SbMeeting due;
        bool fire = false;
        bool has_next = false;

        AcquireSRWLockExclusive(&g_meeting_lock);
        host = g_meeting_host;
        now = sb_utc_now_ms();
        size_t best = (size_t)-1;
        if (g_meeting_count > 0u) {
            best = 0u;
            for (size_t i = 1u; i < g_meeting_count; i++) {
                if (g_meetings[i].fire_ms < g_meetings[best].fire_ms) best = i;
            }
        }
        if (best != (size_t)-1) {
            if (g_meetings[best].fire_ms <= now) {
                due = g_meetings[best];
                g_meeting_count--;
                if (best != g_meeting_count) g_meetings[best] = g_meetings[g_meeting_count];
                fire = true;
            } else {
                has_next = true;
                next_fire_ms = g_meetings[best].fire_ms;
                uint64_t rem = next_fire_ms - now;
                wait_ms = rem > SB_MEETING_WAIT_CAP_MS ? SB_MEETING_WAIT_CAP_MS : (DWORD)rem;
            }
        }
        ReleaseSRWLockExclusive(&g_meeting_lock);

        if (!fire) {
            if (has_next && timer) {
                // Positive due time is an absolute UTC FILETIME; cap the wait too so clock jumps
                // and sleep/hibernate wakeups re-evaluate promptly without waking the PC.
                LARGE_INTEGER due_ft;
                due_ft.QuadPart = (LONGLONG)(next_fire_ms * 10000uLL);
                if (SetWaitableTimer(timer, &due_ft, 0, NULL, NULL, FALSE)) {
                    HANDLE handles[2] = { g_meeting_wake, timer };
                    (void)WaitForMultipleObjects(2, handles, FALSE, wait_ms);
                    (void)CancelWaitableTimer(timer);
                    continue;
                }
            }
            (void)WaitForSingleObject(g_meeting_wake, wait_ms);
            continue;
        }
        if (host != 0u) (void)sb_notify_post(due.title, due.body, due.url, true);
    }
    return 0u;
}

static BOOL CALLBACK sb_meeting_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_meeting_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_meeting_wake) return FALSE;
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, sb_meeting_thread, NULL, 0, NULL);
    if (!th) {
        CloseHandle(g_meeting_wake);
        g_meeting_wake = NULL;
        return FALSE;
    }
    CloseHandle(th);
    return TRUE;
}

static bool sb_meeting_parse_tsv(const uint8_t *tsv, uint64_t tsv_len, SbMeeting *out, size_t cap,
                                 size_t *count) {
    *count = 0u;
    if (!tsv || tsv_len == 0u) return true;
    if (tsv_len > 65536u) return false;
    char *raw = (char *)malloc((size_t)tsv_len + 1u);
    if (!raw) return false;
    memcpy(raw, tsv, (size_t)tsv_len);
    raw[tsv_len] = '\0';
    uint64_t now = sb_utc_now_ms();
    char *p = raw;
    while (*p != '\0' && *count < cap) {
        char *line = p;
        char *nl = strchr(p, '\n');
        if (nl) {
            *nl = '\0';
            p = nl + 1;
        } else {
            p += strlen(p);
        }
        if (line[0] == '\0') continue;
        char *col[5];
        size_t ncol = 0u;
        char *q = line;
        while (ncol < 5u) {
            col[ncol++] = q;
            char *tab = strchr(q, '\t');
            if (!tab) break;
            *tab = '\0';
            q = tab + 1;
        }
        if (ncol < 5u || col[0][0] == '\0' || col[1][0] == '\0' || col[2][0] == '\0') continue;
        char *fire_end = NULL;
        long long fire_s = strtoll(col[1], &fire_end, 10);
        if (!fire_end || *fire_end != '\0') continue;
        if (fire_s < 0) fire_s = 0;
        if (fire_s > (long long)SB_MEETING_HORIZON_S) continue;
        SbMeeting m;
        ZeroMemory(&m, sizeof(m));
        m.fire_ms = now + (uint64_t)fire_s * 1000u;
        sb_notify_sanitize((const uint8_t *)col[2], (uint64_t)strlen(col[2]), m.title, sizeof(m.title));
        sb_notify_sanitize((const uint8_t *)col[3], (uint64_t)strlen(col[3]), m.body, sizeof(m.body));
        sb_notify_sanitize((const uint8_t *)col[4], (uint64_t)strlen(col[4]), m.url, sizeof(m.url));
        if (m.title[0] == '\0') continue;
        out[(*count)++] = m;
    }
    free(raw);
    return true;
}

uint64_t switchblade_mac_notify_meetings_sync(uint64_t host, const uint8_t *tsv, uint64_t tsv_len) {
    if (sb_is_headless(host)) return 0u;
    SbMeeting plan[SB_MEETING_MAX];
    size_t count = 0u;
    if (!sb_meeting_parse_tsv(tsv, tsv_len, plan, SB_MEETING_MAX, &count)) return 0u;
    if (!InitOnceExecuteOnce(&g_meeting_once, sb_meeting_init, NULL, NULL) || !g_meeting_wake) {
        return 0u;
    }
    AcquireSRWLockExclusive(&g_meeting_lock);
    g_meeting_host = host;
    g_meeting_count = count;
    if (count > 0u) memcpy(g_meetings, plan, count * sizeof(SbMeeting));
    ReleaseSRWLockExclusive(&g_meeting_lock);
    (void)SetEvent(g_meeting_wake);
    return 1u;
}
