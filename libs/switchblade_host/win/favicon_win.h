// Async Windows website favicon fetcher and disk cache for icons_win.c.
// Included once by icons_win.c after Win32/WinHTTP/WIC headers and local helpers:
//   sbw_utf8_to_wide, sbw_is_cloud_only_attrs, sbw_wic_decode_source,
//   sbw_wic_thread_enable_cache, sbw_wic_thread_release, ui_win_hwnd_for_host.
// Mirrors libs/switchblade_host/mac/thumb_mac.m (DuckDuckGo primary, Google fallback,
// favicons-v2/<host>.img disk cache, strict TLS, no cookies, 30 s negative-cache TTL).
#pragma once

#include "favicon_win_core.h"

#ifndef IDN_USE_STD3_ASCII_RULES
#define IDN_USE_STD3_ASCII_RULES 0x02
#endif

#define SBW_FAV_WORKERS   2u
#define SBW_FAV_JOB_CAP   64u
#define SBW_FAV_PATH_CAP  1024u

// Takes ownership of `rgba` (must always enqueue or free it).
typedef void (*SbwFavCommitFn)(void *ctx, uint64_t host, uint64_t key,
                               uint16_t pw, uint16_t ph, uint8_t *rgba);

typedef struct {
    uint64_t host;
    uint64_t key;
    uint16_t pw;
    uint16_t ph;
    uint8_t *spec;
    uint32_t spec_len;
} SbwFavJob;

typedef struct SbwFavPool SbwFavPool;

typedef struct {
    SbwFavPool *pool;
    uint32_t    worker_ix;
} SbwFavWorkerArg;

struct SbwFavPool {
    SRWLOCK            lock;
    CONDITION_VARIABLE cv;
    volatile LONG      shutdown;
    volatile LONG      tmp_seq;
    HANDLE             threads[SBW_FAV_WORKERS];
    SbwFavWorkerArg    args[SBW_FAV_WORKERS];
    uint32_t           started;
    HINTERNET          active_req[SBW_FAV_WORKERS];
    SbwFavTracker      tracker;
    SbwFavJob          jobs[SBW_FAV_JOB_CAP];
    uint32_t           head;
    uint32_t           count;
    SbwFavCommitFn     commit;
    void              *commit_ctx;
};

static INIT_ONCE g_sbw_fav_argv_once = INIT_ONCE_STATIC_INIT;
static bool g_sbw_fav_argv_no_net = false;

static BOOL CALLBACK sbw_fav_check_argv(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return TRUE;
    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"--demo") == 0 ||
            wcscmp(argv[i], L"--headless-daemon") == 0 ||
            wcscmp(argv[i], L"--headless-render") == 0) {
            g_sbw_fav_argv_no_net = true;
            break;
        }
    }
    LocalFree(argv);
    return TRUE;
}

static bool sbw_fav_env_truthy(const wchar_t *name) {
    wchar_t buf[16];
    DWORD n = GetEnvironmentVariableW(name, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    if (n == 0u) return false;
    if (n >= (DWORD)(sizeof(buf) / sizeof(buf[0]))) return true;
    return buf[0] != L'\0' && wcscmp(buf, L"0") != 0;
}

// Skips both disk cache and network in headless or --demo runs, matching thumb_mac.m.
static bool sbw_fav_no_network(uint64_t host) {
    if (host == 0u || ui_win_hwnd_for_host(host) == NULL) return true;
    if (sbw_fav_env_truthy(L"SWITCHBLADE_DEMO") || sbw_fav_env_truthy(L"SWITCHBLADE_HEADLESS")) {
        return true;
    }
    InitOnceExecuteOnce(&g_sbw_fav_argv_once, sbw_fav_check_argv, NULL, NULL);
    return g_sbw_fav_argv_no_net;
}

static bool sbw_fav_sanitize_host(const uint8_t *raw, size_t raw_len, char *out, size_t out_cap) {
    if (out && out_cap > 0u) out[0] = '\0';
    bool has_non_ascii = false;
    if (!sbw_fav_precheck_utf8(raw, raw_len, &has_non_ascii)) return false;
    if (!has_non_ascii) {
        return sbw_fav_validate_ascii_host((const char *)raw, raw_len, out, out_cap);
    }
    wchar_t *wraw = sbw_utf8_to_wide(raw, (uint64_t)raw_len);
    if (!wraw) return false;
    size_t wlen = wcslen(wraw);
    if (wlen == 0u || wlen > SBW_FAV_RAW_MAX_UTF16) {
        free(wraw);
        return false;
    }
    wchar_t wascii[SBW_FAV_HOST_MAX + 2u];
    int alen = IdnToAscii(IDN_USE_STD3_ASCII_RULES, wraw, (int)wlen,
                          wascii, (int)(sizeof(wascii) / sizeof(wascii[0])));
    free(wraw);
    if (alen <= 0 || (size_t)alen > SBW_FAV_HOST_MAX) return false;
    char ascii[SBW_FAV_HOST_MAX + 1u];
    for (int i = 0; i < alen; i++) {
        if (wascii[i] == 0 || wascii[i] >= 0x80) return false;
        ascii[i] = (char)wascii[i];
    }
    ascii[alen] = '\0';
    return sbw_fav_validate_ascii_host(ascii, (size_t)alen, out, out_cap);
}

static void sbw_fav_trim_slashes(wchar_t *p) {
    for (size_t i = 0u; p[i] != L'\0'; i++) {
        if (p[i] == L'/') p[i] = L'\\';
    }
    size_t len = wcslen(p);
    while (len > 3u && p[len - 1u] == L'\\') p[--len] = L'\0';
}

static bool sbw_fav_cache_dir(wchar_t *out, size_t cap) {
    if (!out || cap < 64u) return false;
    out[0] = L'\0';
    wchar_t base[SBW_FAV_PATH_CAP];
    DWORD n = GetEnvironmentVariableW(L"SWITCHBLADE_HOME", base, (DWORD)(sizeof(base) / sizeof(base[0])));
    if (n >= (DWORD)(sizeof(base) / sizeof(base[0]))) return false;
    if (n > 0u) {
        sbw_fav_trim_slashes(base);
        int w = swprintf(out, cap, L"%ls\\cache\\favicons-v2", base);
        return w > 0 && (size_t)w < cap;
    }
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, (DWORD)(sizeof(base) / sizeof(base[0])));
    if (n > 0u && n < (DWORD)(sizeof(base) / sizeof(base[0]))) {
        sbw_fav_trim_slashes(base);
        int w = swprintf(out, cap, L"%ls\\Switchblade\\favicons-v2", base);
        return w > 0 && (size_t)w < cap;
    }
    PWSTR known = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, KF_FLAG_CREATE, NULL, &known)) && known) {
        int w = swprintf(out, cap, L"%ls\\Switchblade\\favicons-v2", known);
        CoTaskMemFree(known);
        return w > 0 && (size_t)w < cap;
    }
    return false;
}

static bool sbw_fav_cache_paths(const char *host, wchar_t *dir, size_t dir_cap,
                                wchar_t *file, size_t file_cap) {
    char fname[SBW_FAV_HOST_MAX + 8u];
    if (!sbw_fav_cache_filename(host, fname, sizeof(fname))) return false;
    if (!sbw_fav_cache_dir(dir, dir_cap)) return false;
    wchar_t wname[SBW_FAV_HOST_MAX + 8u];
    size_t flen = strlen(fname);
    for (size_t i = 0u; i <= flen; i++) wname[i] = (wchar_t)(uint8_t)fname[i];
    int w = swprintf(file, file_cap, L"%ls\\%ls", dir, wname);
    return w > 0 && (size_t)w < file_cap;
}

static bool sbw_fav_dir_safe(const wchar_t *dir) {
    DWORD a = GetFileAttributesW(dir);
    if (a == INVALID_FILE_ATTRIBUTES) return false;
    return (a & FILE_ATTRIBUTE_DIRECTORY) != 0u && (a & FILE_ATTRIBUTE_REPARSE_POINT) == 0u;
}

static bool sbw_fav_read_cache(const wchar_t *dir, const wchar_t *file,
                               uint8_t **out_data, size_t *out_len) {
    *out_data = NULL;
    *out_len = 0u;
    if (!sbw_fav_dir_safe(dir)) return false;
    HANDLE h = CreateFileW(
        file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
            FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_NO_RECALL,
        NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    if (GetFileType(h) != FILE_TYPE_DISK) { CloseHandle(h); return false; }
    BY_HANDLE_FILE_INFORMATION info;
    memset(&info, 0, sizeof(info));
    if (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u ||
        sbw_is_cloud_only_attrs(info.dwFileAttributes) ||
        info.nFileSizeHigh != 0u || !sbw_fav_size_ok((uint64_t)info.nFileSizeLow)) {
        CloseHandle(h);
        return false;
    }
    size_t need = (size_t)info.nFileSizeLow;
    uint8_t *buf = (uint8_t *)malloc(need);
    if (!buf) { CloseHandle(h); return false; }
    size_t off = 0u;
    while (off < need) {
        DWORD got = 0u;
        if (!ReadFile(h, buf + off, (DWORD)(need - off), &got, NULL) || got == 0u) {
            free(buf);
            CloseHandle(h);
            return false;
        }
        off += (size_t)got;
    }
    CloseHandle(h);
    *out_data = buf;
    *out_len = need;
    return true;
}

static void sbw_fav_write_cache(SbwFavPool *pool, const wchar_t *dir, const wchar_t *file,
                                const uint8_t *data, size_t len) {
    if (!data || !sbw_fav_size_ok((uint64_t)len)) return;
    DWORD da = GetFileAttributesW(dir);
    if (da != INVALID_FILE_ATTRIBUTES) {
        if ((da & FILE_ATTRIBUTE_DIRECTORY) == 0u || (da & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) return;
    } else {
        (void)SHCreateDirectoryExW(NULL, dir, NULL);
        if (!sbw_fav_dir_safe(dir)) return;
    }
    DWORD fa = GetFileAttributesW(file);
    if (fa != INVALID_FILE_ATTRIBUTES &&
        (fa & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return;
    }
    LONG seq = InterlockedIncrement(&pool->tmp_seq);
    wchar_t tmp[SBW_FAV_PATH_CAP + 64u];
    int tw = swprintf(tmp, sizeof(tmp) / sizeof(tmp[0]), L"%ls.%lu.%lu.%ld.tmp",
                      file, (unsigned long)GetCurrentProcessId(),
                      (unsigned long)GetCurrentThreadId(), (long)seq);
    if (tw <= 0 || (size_t)tw >= sizeof(tmp) / sizeof(tmp[0])) return;
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0u, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    bool ok = (GetFileType(h) == FILE_TYPE_DISK);
    size_t off = 0u;
    while (ok && off < len) {
        DWORD chunk = (len - off > 65536u) ? 65536u : (DWORD)(len - off);
        DWORD wrote = 0u;
        if (!WriteFile(h, data + off, chunk, &wrote, NULL) || wrote == 0u) ok = false;
        else off += (size_t)wrote;
    }
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp, file, MOVEFILE_REPLACE_EXISTING)) {
        (void)DeleteFileW(tmp);
    }
}

static bool sbw_fav_set_active_req(SbwFavPool *pool, uint32_t ix, HINTERNET req) {
    AcquireSRWLockExclusive(&pool->lock);
    bool alive = (pool->shutdown == 0);
    if (alive) pool->active_req[ix] = req;
    ReleaseSRWLockExclusive(&pool->lock);
    return alive;
}

static void sbw_fav_close_active_req(SbwFavPool *pool, uint32_t ix) {
    AcquireSRWLockExclusive(&pool->lock);
    HINTERNET req = pool->active_req[ix];
    pool->active_req[ix] = NULL;
    ReleaseSRWLockExclusive(&pool->lock);
    if (req) (void)WinHttpCloseHandle(req);
}

static bool sbw_fav_query_header_utf8(HINTERNET req, DWORD info, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) return false;
    out[0] = '\0';
    wchar_t wbuf[SBW_FAV_URL_MAX];
    DWORD bytes = (DWORD)sizeof(wbuf);
    if (!WinHttpQueryHeaders(req, info, WINHTTP_HEADER_NAME_BY_INDEX,
                             wbuf, &bytes, WINHTTP_NO_HEADER_INDEX)) {
        return false;
    }
    wbuf[SBW_FAV_URL_MAX - 1u] = L'\0';
    int n = WideCharToMultiByte(CP_UTF8, 0u, wbuf, -1, out, (int)out_cap, NULL, NULL);
    if (n <= 0 || (size_t)n > out_cap) { out[0] = '\0'; return false; }
    return true;
}

static bool sbw_fav_http_get(SbwFavPool *pool, uint32_t worker_ix, HINTERNET sess,
                             const char *start_url, uint8_t **out_data, size_t *out_len) {
    *out_data = NULL;
    *out_len = 0u;
    if (!sess || !start_url) return false;
    char url[SBW_FAV_URL_MAX];
    size_t ulen = strlen(start_url);
    if (ulen == 0u || ulen >= sizeof(url)) return false;
    memcpy(url, start_url, ulen + 1u);

    uint64_t deadline = GetTickCount64() + SBW_FAV_TOTAL_TIMEOUT_MS;
    for (uint32_t hop = 0u; hop <= SBW_FAV_MAX_REDIRECTS; hop++) {
        if (InterlockedCompareExchange(&pool->shutdown, 0, 0) != 0) return false;
        if (GetTickCount64() >= deadline) return false;

        wchar_t *wurl = sbw_utf8_to_wide((const uint8_t *)url, (uint64_t)strlen(url));
        if (!wurl) return false;
        URL_COMPONENTS uc;
        memset(&uc, 0, sizeof(uc));
        uc.dwStructSize = (DWORD)sizeof(uc);
        uc.dwHostNameLength = (DWORD)-1;
        uc.dwUrlPathLength = (DWORD)-1;
        uc.dwExtraInfoLength = (DWORD)-1;
        uc.dwUserNameLength = (DWORD)-1;
        uc.dwPasswordLength = (DWORD)-1;
        bool cracked = WinHttpCrackUrl(wurl, 0u, 0u, &uc) != FALSE;
        if (!cracked || uc.nScheme != INTERNET_SCHEME_HTTPS ||
            uc.dwUserNameLength != 0u || uc.dwPasswordLength != 0u ||
            !uc.lpszHostName || uc.dwHostNameLength == 0u ||
            uc.dwHostNameLength > SBW_FAV_HOST_MAX) {
            free(wurl);
            return false;
        }

        wchar_t whost[SBW_FAV_HOST_MAX + 1u];
        char host_u8[SBW_FAV_HOST_MAX + 1u];
        for (DWORD i = 0u; i < uc.dwHostNameLength; i++) {
            wchar_t ch = uc.lpszHostName[i];
            if (ch == 0 || ch >= 0x80) { free(wurl); return false; }
            whost[i] = ch;
            host_u8[i] = (char)ch;
        }
        whost[uc.dwHostNameLength] = L'\0';
        host_u8[uc.dwHostNameLength] = '\0';
        uint16_t port = (uint16_t)uc.nPort;
        if (!sbw_fav_redirect_target_allowed(true, host_u8, (size_t)uc.dwHostNameLength, port)) {
            free(wurl);
            return false;
        }

        size_t plen = (size_t)uc.dwUrlPathLength;
        size_t elen = (size_t)uc.dwExtraInfoLength;
        // Strip any #fragment from path or extra info.
        for (size_t i = 0u; i < plen; i++) {
            if (uc.lpszUrlPath[i] == L'#') { plen = i; elen = 0u; break; }
        }
        for (size_t i = 0u; i < elen; i++) {
            if (uc.lpszExtraInfo[i] == L'#') { elen = i; break; }
        }
        if (plen + elen + 2u > SBW_FAV_URL_MAX) { free(wurl); return false; }
        wchar_t wtarget[SBW_FAV_URL_MAX];
        size_t tpos = 0u;
        if (plen == 0u) {
            wtarget[tpos++] = L'/';
        } else {
            memcpy(wtarget, uc.lpszUrlPath, plen * sizeof(wchar_t));
            tpos = plen;
        }
        if (elen > 0u) {
            memcpy(wtarget + tpos, uc.lpszExtraInfo, elen * sizeof(wchar_t));
            tpos += elen;
        }
        wtarget[tpos] = L'\0';
        free(wurl);

        HINTERNET conn = WinHttpConnect(sess, whost, INTERNET_DEFAULT_HTTPS_PORT, 0u);
        if (!conn) return false;
        HINTERNET req = WinHttpOpenRequest(conn, L"GET", wtarget, NULL, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!req) { (void)WinHttpCloseHandle(conn); return false; }

        DWORD disable = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS;
        DWORD autologon = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
        if (!WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &disable, (DWORD)sizeof(disable)) ||
            !WinHttpSetOption(req, WINHTTP_OPTION_AUTOLOGON_POLICY, &autologon, (DWORD)sizeof(autologon))) {
            (void)WinHttpCloseHandle(req);
            (void)WinHttpCloseHandle(conn);
            return false;
        }
        (void)WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &decomp, (DWORD)sizeof(decomp));

        if (!sbw_fav_set_active_req(pool, worker_ix, req)) {
            (void)WinHttpCloseHandle(req);
            (void)WinHttpCloseHandle(conn);
            return false;
        }
        BOOL ok = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0u,
                                     WINHTTP_NO_REQUEST_DATA, 0u, 0u, 0u);
        if (ok) ok = WinHttpReceiveResponse(req, NULL);
        DWORD status = 0u, ssz = (DWORD)sizeof(status);
        if (ok) {
            ok = WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                     WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz,
                                     WINHTTP_NO_HEADER_INDEX);
        }
        if (!ok || InterlockedCompareExchange(&pool->shutdown, 0, 0) != 0) {
            sbw_fav_close_active_req(pool, worker_ix);
            (void)WinHttpCloseHandle(conn);
            return false;
        }

        if (sbw_fav_is_redirect_status((uint32_t)status)) {
            char loc[SBW_FAV_URL_MAX];
            char next[SBW_FAV_URL_MAX];
            bool have_loc = (hop < SBW_FAV_MAX_REDIRECTS) &&
                            sbw_fav_query_header_utf8(req, WINHTTP_QUERY_LOCATION, loc, sizeof(loc)) &&
                            sbw_fav_resolve_redirect_url(host_u8, loc, next, sizeof(next));
            sbw_fav_close_active_req(pool, worker_ix);
            (void)WinHttpCloseHandle(conn);
            if (!have_loc) return false;
            memcpy(url, next, strlen(next) + 1u);
            continue;
        }

        if (!sbw_fav_status_ok((uint32_t)status)) {
            sbw_fav_close_active_req(pool, worker_ix);
            (void)WinHttpCloseHandle(conn);
            return false;
        }

        DWORD clen = 0u, clsz = (DWORD)sizeof(clen);
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &clen, &clsz,
                                WINHTTP_NO_HEADER_INDEX) &&
            (uint64_t)clen > SBW_FAV_MAX_BYTES) {
            sbw_fav_close_active_req(pool, worker_ix);
            (void)WinHttpCloseHandle(conn);
            return false;
        }

        char ctype[128];
        if (sbw_fav_query_header_utf8(req, WINHTTP_QUERY_CONTENT_TYPE, ctype, sizeof(ctype)) &&
            !sbw_fav_content_type_allowed(ctype)) {
            sbw_fav_close_active_req(pool, worker_ix);
            (void)WinHttpCloseHandle(conn);
            return false;
        }

        uint8_t *buf = NULL;
        size_t len = 0u, cap = 0u;
        uint8_t chunk[16384];
        bool read_ok = true;
        for (;;) {
            if (InterlockedCompareExchange(&pool->shutdown, 0, 0) != 0 ||
                GetTickCount64() >= deadline) {
                read_ok = false;
                break;
            }
            DWORD got = 0u;
            if (!WinHttpReadData(req, chunk, (DWORD)sizeof(chunk), &got)) {
                read_ok = false;
                break;
            }
            if (got == 0u) break;
            if ((size_t)got > SBW_FAV_MAX_BYTES - len) {
                read_ok = false;
                break;
            }
            if (len + (size_t)got > cap) {
                size_t ncap = cap == 0u ? 16384u : cap * 2u;
                while (ncap < len + (size_t)got) ncap *= 2u;
                if (ncap > SBW_FAV_MAX_BYTES) ncap = SBW_FAV_MAX_BYTES;
                uint8_t *nb = (uint8_t *)realloc(buf, ncap);
                if (!nb) { read_ok = false; break; }
                buf = nb;
                cap = ncap;
            }
            memcpy(buf + len, chunk, (size_t)got);
            len += (size_t)got;
        }
        sbw_fav_close_active_req(pool, worker_ix);
        (void)WinHttpCloseHandle(conn);
        if (!read_ok || !sbw_fav_size_ok((uint64_t)len)) {
            free(buf);
            return false;
        }
        *out_data = buf;
        *out_len = len;
        return true;
    }
    return false;
}

static uint8_t *sbw_fav_decode_and_raster(uint8_t *raw, size_t raw_len, uint16_t pw, uint16_t ph) {
    if (!raw || !sbw_fav_size_ok((uint64_t)raw_len)) return NULL;
    uint32_t iw = 0u, ih = 0u;
    uint8_t *src = sbw_wic_decode_source(NULL, raw, raw_len, SBW_FAV_DECODE_MAX_DIM, &iw, &ih);
    if (!src) return NULL;
    uint8_t *rgba = sbw_fav_raster_rgba(src, iw, ih, pw, ph);
    free(src);
    return rgba;
}

static HINTERNET sbw_fav_open_session(void) {
    HINTERNET s = WinHttpOpen(L"Switchblade/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0u);
    if (!s) {
        s = WinHttpOpen(L"Switchblade/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0u);
    }
    if (s) {
        int t = SBW_FAV_REQ_TIMEOUT_MS;
        (void)WinHttpSetTimeouts(s, t, t, t, t);
    }
    return s;
}

static uint8_t *sbw_fav_run_job(SbwFavPool *pool, uint32_t worker_ix, HINTERNET *sess,
                                const SbwFavJob *job) {
    char host[SBW_FAV_HOST_MAX + 1u];
    if (!sbw_fav_sanitize_host(job->spec, (size_t)job->spec_len, host, sizeof(host))) return NULL;

    wchar_t dir[SBW_FAV_PATH_CAP];
    wchar_t file[SBW_FAV_PATH_CAP];
    bool have_path = sbw_fav_cache_paths(host, dir, SBW_FAV_PATH_CAP, file, SBW_FAV_PATH_CAP);
    if (have_path) {
        uint8_t *cached = NULL;
        size_t cached_len = 0u;
        if (sbw_fav_read_cache(dir, file, &cached, &cached_len)) {
            uint8_t *rgba = sbw_fav_decode_and_raster(cached, cached_len, job->pw, job->ph);
            free(cached);
            if (rgba) return rgba;
        }
    }

    if (InterlockedCompareExchange(&pool->shutdown, 0, 0) != 0) return NULL;
    if (!*sess) *sess = sbw_fav_open_session();
    if (!*sess) return NULL;

    char urls[2][SBW_FAV_HOST_MAX + 96u];
    bool has_url[2] = {
        sbw_fav_build_ddg_url(host, urls[0], sizeof(urls[0])),
        sbw_fav_build_google_url(host, urls[1], sizeof(urls[1])),
    };
    for (size_t i = 0u; i < 2u; i++) {
        if (!has_url[i]) continue;
        if (InterlockedCompareExchange(&pool->shutdown, 0, 0) != 0) return NULL;
        uint8_t *raw = NULL;
        size_t raw_len = 0u;
        if (!sbw_fav_http_get(pool, worker_ix, *sess, urls[i], &raw, &raw_len)) continue;
        uint8_t *rgba = sbw_fav_decode_and_raster(raw, raw_len, job->pw, job->ph);
        if (rgba) {
            if (have_path && InterlockedCompareExchange(&pool->shutdown, 0, 0) == 0) {
                sbw_fav_write_cache(pool, dir, file, raw, raw_len);
            }
            free(raw);
            return rgba;
        }
        free(raw);
    }
    return NULL;
}

static DWORD WINAPI sbw_fav_worker(LPVOID param) {
    SbwFavWorkerArg *arg = (SbwFavWorkerArg *)param;
    SbwFavPool *pool = arg->pool;
    uint32_t ix = arg->worker_ix;
    HRESULT chr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool uninit = (chr == S_OK || chr == S_FALSE);
    if (uninit) sbw_wic_thread_enable_cache();
    HINTERNET sess = NULL;

    for (;;) {
        SbwFavJob job;
        memset(&job, 0, sizeof(job));
        AcquireSRWLockExclusive(&pool->lock);
        while (pool->shutdown == 0 && pool->count == 0u) {
            (void)SleepConditionVariableSRW(&pool->cv, &pool->lock, INFINITE, 0u);
        }
        if (pool->shutdown != 0) {
            ReleaseSRWLockExclusive(&pool->lock);
            break;
        }
        job = pool->jobs[pool->head];
        memset(&pool->jobs[pool->head], 0, sizeof(pool->jobs[pool->head]));
        pool->head = (pool->head + 1u) % SBW_FAV_JOB_CAP;
        pool->count--;
        ReleaseSRWLockExclusive(&pool->lock);

        uint8_t *rgba = sbw_fav_run_job(pool, ix, &sess, &job);
        free(job.spec);

        bool ok = (rgba != NULL);
        bool alive = (InterlockedCompareExchange(&pool->shutdown, 0, 0) == 0);
        if (alive && ok && pool->commit) {
            pool->commit(pool->commit_ctx, job.host, job.key, job.pw, job.ph, rgba);
        } else {
            free(rgba);
        }
        AcquireSRWLockExclusive(&pool->lock);
        if (pool->shutdown == 0) {
            sbw_fav_tracker_finish(&pool->tracker, job.key, ok,
                                   GetTickCount64(), SBW_FAV_RETRY_MS);
        }
        ReleaseSRWLockExclusive(&pool->lock);
    }

    if (sess) (void)WinHttpCloseHandle(sess);
    sbw_wic_thread_release();
    if (uninit) CoUninitialize();
    return 0u;
}

static void sbw_fav_init(SbwFavPool *pool, SbwFavCommitFn commit, void *commit_ctx) {
    memset(pool, 0, sizeof(*pool));
    InitializeSRWLock(&pool->lock);
    InitializeConditionVariable(&pool->cv);
    pool->commit = commit;
    pool->commit_ctx = commit_ctx;
}

static void sbw_fav_reset(SbwFavPool *pool) {
    AcquireSRWLockExclusive(&pool->lock);
    while (pool->count > 0u) {
        free(pool->jobs[pool->head].spec);
        memset(&pool->jobs[pool->head], 0, sizeof(pool->jobs[pool->head]));
        pool->head = (pool->head + 1u) % SBW_FAV_JOB_CAP;
        pool->count--;
    }
    sbw_fav_tracker_clear(&pool->tracker);
    ReleaseSRWLockExclusive(&pool->lock);
}

static void sbw_fav_request(SbwFavPool *pool, uint64_t host, uint64_t key,
                            uint16_t pw, uint16_t ph, const uint8_t *spec, uint32_t spec_len) {
    if (!pool || !spec || spec_len == 0u) return;
    AcquireSRWLockExclusive(&pool->lock);
    if (pool->shutdown != 0 || pool->count >= SBW_FAV_JOB_CAP ||
        !sbw_fav_tracker_try_begin(&pool->tracker, key, GetTickCount64())) {
        ReleaseSRWLockExclusive(&pool->lock);
        return;
    }
    uint8_t *copy = (uint8_t *)malloc((size_t)spec_len);
    if (!copy) {
        (void)sbw_fav_tracker_cancel(&pool->tracker, key);
        ReleaseSRWLockExclusive(&pool->lock);
        return;
    }
    memcpy(copy, spec, (size_t)spec_len);
    uint32_t slot = (pool->head + pool->count) % SBW_FAV_JOB_CAP;
    pool->jobs[slot] = (SbwFavJob){
        .host = host, .key = key, .pw = pw, .ph = ph, .spec = copy, .spec_len = spec_len,
    };
    pool->count++;
    if (pool->started < SBW_FAV_WORKERS && (pool->started == 0u || pool->count > 1u)) {
        uint32_t ix = pool->started;
        pool->args[ix].pool = pool;
        pool->args[ix].worker_ix = ix;
        HANDLE th = CreateThread(NULL, 0u, sbw_fav_worker, &pool->args[ix], 0u, NULL);
        if (th) {
            pool->threads[ix] = th;
            pool->started++;
        }
    }
    if (pool->started == 0u) {
        pool->count--;
        free(pool->jobs[slot].spec);
        memset(&pool->jobs[slot], 0, sizeof(pool->jobs[slot]));
        (void)sbw_fav_tracker_cancel(&pool->tracker, key);
        ReleaseSRWLockExclusive(&pool->lock);
        return;
    }
    ReleaseSRWLockExclusive(&pool->lock);
    WakeConditionVariable(&pool->cv);
}

static void sbw_fav_shutdown(SbwFavPool *pool) {
    if (!pool) return;
    HINTERNET to_close[SBW_FAV_WORKERS];
    HANDLE threads[SBW_FAV_WORKERS];
    uint32_t n_threads = 0u;
    AcquireSRWLockExclusive(&pool->lock);
    InterlockedExchange(&pool->shutdown, 1);
    for (uint32_t i = 0u; i < SBW_FAV_WORKERS; i++) {
        to_close[i] = pool->active_req[i];
        pool->active_req[i] = NULL;
        threads[i] = pool->threads[i];
    }
    n_threads = pool->started;
    while (pool->count > 0u) {
        free(pool->jobs[pool->head].spec);
        memset(&pool->jobs[pool->head], 0, sizeof(pool->jobs[pool->head]));
        pool->head = (pool->head + 1u) % SBW_FAV_JOB_CAP;
        pool->count--;
    }
    sbw_fav_tracker_clear(&pool->tracker);
    ReleaseSRWLockExclusive(&pool->lock);

    WakeAllConditionVariable(&pool->cv);
    for (uint32_t i = 0u; i < SBW_FAV_WORKERS; i++) {
        if (to_close[i]) (void)WinHttpCloseHandle(to_close[i]);
    }
    for (uint32_t i = 0u; i < n_threads; i++) {
        if (!threads[i]) continue;
        if (WaitForSingleObject(threads[i], 2000u) == WAIT_OBJECT_0) {
            CloseHandle(threads[i]);
            AcquireSRWLockExclusive(&pool->lock);
            pool->threads[i] = NULL;
            ReleaseSRWLockExclusive(&pool->lock);
        }
    }
}