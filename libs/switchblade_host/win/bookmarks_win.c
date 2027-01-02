// Windows Firefox bookmarks reader using System32 winsqlite3.dll (loaded at runtime).
// Copies places.sqlite and optional places.sqlite-wal into a unique temp directory with
// shared read/write/delete access and reparse-point rejection so Firefox is never blocked.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1
#endif

#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "switchblade_abi.h"
#include "bookmarks_sqlite.h"

static INIT_ONCE   g_sb_sqlite_once = INIT_ONCE_STATIC_INIT;
static SbSqliteApi g_sb_sqlite_api;
static bool        g_sb_sqlite_ok = false;
static LONG        g_sb_bm_seq = 0;

static void sb_bm_load_proc(HMODULE mod, const char *name, void *dst, size_t dst_sz) {
    FARPROC sym = GetProcAddress(mod, name);
    memcpy(dst, &sym, dst_sz);
}

static BOOL CALLBACK sb_bm_sqlite_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    HMODULE mod = LoadLibraryExW(L"winsqlite3.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return TRUE;

    SbSqliteApi api;
    memset(&api, 0, sizeof(api));
    sb_bm_load_proc(mod, "sqlite3_open_v2", &api.open_v2, sizeof(api.open_v2));
    sb_bm_load_proc(mod, "sqlite3_close", &api.close, sizeof(api.close));
    sb_bm_load_proc(mod, "sqlite3_busy_timeout", &api.busy_timeout, sizeof(api.busy_timeout));
    sb_bm_load_proc(mod, "sqlite3_exec", &api.exec, sizeof(api.exec));
    sb_bm_load_proc(mod, "sqlite3_prepare_v2", &api.prepare_v2, sizeof(api.prepare_v2));
    sb_bm_load_proc(mod, "sqlite3_step", &api.step, sizeof(api.step));
    sb_bm_load_proc(mod, "sqlite3_finalize", &api.finalize, sizeof(api.finalize));
    sb_bm_load_proc(mod, "sqlite3_column_text", &api.column_text, sizeof(api.column_text));
    sb_bm_load_proc(mod, "sqlite3_column_bytes", &api.column_bytes, sizeof(api.column_bytes));
    if (!sb_sqlite_api_ready(&api)) {
        (void)FreeLibrary(mod);
        return TRUE;
    }
    g_sb_sqlite_api = api;
    g_sb_sqlite_ok = true;
    return TRUE;
}

typedef enum {
    SB_BM_COPY_OK = 0,
    SB_BM_COPY_MISSING = 1,
    SB_BM_COPY_ERR = 2,
} SbBmCopyStatus;

static SbBmCopyStatus sb_bm_copy_regular_w(const wchar_t *src, const wchar_t *dst, uint64_t max_bytes) {
    HANDLE in_h = CreateFileW(
        src,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
        NULL
    );
    if (in_h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            ? SB_BM_COPY_MISSING
            : SB_BM_COPY_ERR;
    }
    if (GetFileType(in_h) != FILE_TYPE_DISK) {
        CloseHandle(in_h);
        return SB_BM_COPY_ERR;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(in_h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        CloseHandle(in_h);
        return SB_BM_COPY_ERR;
    }
    uint64_t sz = ((uint64_t)info.nFileSizeHigh << 32) | (uint64_t)info.nFileSizeLow;
    if (sz > max_bytes) {
        CloseHandle(in_h);
        return SB_BM_COPY_ERR;
    }

    HANDLE out_h = CreateFileW(
        dst,
        GENERIC_WRITE,
        0,
        NULL,
        CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY,
        NULL
    );
    if (out_h == INVALID_HANDLE_VALUE) {
        CloseHandle(in_h);
        return SB_BM_COPY_ERR;
    }

    uint8_t chunk[65536];
    uint64_t total = 0;
    SbBmCopyStatus status = SB_BM_COPY_OK;
    for (;;) {
        DWORD nr = 0;
        if (!ReadFile(in_h, chunk, (DWORD)sizeof(chunk), &nr, NULL)) {
            status = SB_BM_COPY_ERR;
            break;
        }
        if (nr == 0) break;
        if ((uint64_t)nr > max_bytes - total) {
            status = SB_BM_COPY_ERR;
            break;
        }
        total += (uint64_t)nr;
        DWORD off = 0;
        while (off < nr) {
            DWORD nw = 0;
            if (!WriteFile(out_h, chunk + off, nr - off, &nw, NULL) || nw == 0) {
                status = SB_BM_COPY_ERR;
                break;
            }
            off += nw;
        }
        if (status != SB_BM_COPY_OK) break;
    }

    CloseHandle(in_h);
    CloseHandle(out_h);
    if (status != SB_BM_COPY_OK) (void)DeleteFileW(dst);
    return status;
}

static bool sb_bm_make_temp_dir(wchar_t *out, size_t out_cap) {
    wchar_t base[MAX_PATH + 1];
    DWORD bn = GetTempPathW(MAX_PATH + 1, base);
    if (bn == 0 || bn > MAX_PATH) return false;
    while (bn > 0 && (base[bn - 1] == L'\\' || base[bn - 1] == L'/')) {
        base[--bn] = L'\0';
    }
    DWORD pid = GetCurrentProcessId();
    ULONGLONG tick = GetTickCount64();
    for (int attempt = 0; attempt < 16; attempt++) {
        LONG seq = InterlockedIncrement(&g_sb_bm_seq);
        int n = swprintf(out, out_cap, L"%ls\\sb-ffbm-%lu-%llx-%ld",
                          base, (unsigned long)pid, (unsigned long long)tick, (long)seq);
        if (n <= 0 || (size_t)n >= out_cap) return false;
        if (CreateDirectoryW(out, NULL)) return true;
        if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return false;
}

uint64_t switchblade_mac_firefox_bookmarks_read(const uint8_t *db_path, uint64_t db_path_len, uint8_t *buf, uint64_t cap) {
    if (!db_path || db_path_len == 0 || db_path_len >= SB_BM_MAX_PATH_BYTES - 8u || !buf || cap < 6u) {
        return 0;
    }
    if (memchr(db_path, '\0', (size_t)db_path_len) != NULL) return 0;

    (void)InitOnceExecuteOnce(&g_sb_sqlite_once, sb_bm_sqlite_init, NULL, NULL);
    if (!g_sb_sqlite_ok) return 0;

    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)db_path, (int)db_path_len, NULL, 0);
    if (wlen <= 0 || wlen >= 2000) return 0;
    wchar_t src_db[2048];
    wchar_t src_wal[2048];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)db_path, (int)db_path_len, src_db, wlen) != wlen) {
        return 0;
    }
    src_db[wlen] = L'\0';
    int wn = swprintf(src_wal, 2048, L"%ls-wal", src_db);
    if (wn <= 0 || wn >= 2048) return 0;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(src_db, GetFileExInfoStandard, &fad)) return 0;
    if ((fad.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) return 0;
    uint64_t db_sz = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
    if (db_sz == 0 || db_sz > SB_BM_MAX_DB_BYTES) return 0;

    wchar_t tmp_dir[MAX_PATH + 64];
    if (!sb_bm_make_temp_dir(tmp_dir, sizeof(tmp_dir) / sizeof(tmp_dir[0]))) return 0;

    wchar_t dst_db[MAX_PATH + 96];
    wchar_t dst_wal[MAX_PATH + 96];
    wchar_t dst_shm[MAX_PATH + 96];
    wchar_t dst_jrn[MAX_PATH + 96];
    (void)swprintf(dst_db, sizeof(dst_db) / sizeof(dst_db[0]), L"%ls\\places.sqlite", tmp_dir);
    (void)swprintf(dst_wal, sizeof(dst_wal) / sizeof(dst_wal[0]), L"%ls\\places.sqlite-wal", tmp_dir);
    (void)swprintf(dst_shm, sizeof(dst_shm) / sizeof(dst_shm[0]), L"%ls\\places.sqlite-shm", tmp_dir);
    (void)swprintf(dst_jrn, sizeof(dst_jrn) / sizeof(dst_jrn[0]), L"%ls\\places.sqlite-journal", tmp_dir);

    uint64_t written = 0;
    if (sb_bm_copy_regular_w(src_db, dst_db, SB_BM_MAX_DB_BYTES) == SB_BM_COPY_OK) {
        SbBmCopyStatus wal_rc = sb_bm_copy_regular_w(src_wal, dst_wal, SB_BM_MAX_WAL_BYTES);
        if (wal_rc == SB_BM_COPY_OK || wal_rc == SB_BM_COPY_MISSING) {
            char dst_utf8[SB_BM_MAX_PATH_BYTES];
            int ulen = WideCharToMultiByte(CP_UTF8, 0, dst_db, -1, dst_utf8, (int)sizeof(dst_utf8), NULL, NULL);
            if (ulen > 0) {
                written = sb_bm_query_snapshot(&g_sb_sqlite_api, dst_utf8, buf, (size_t)cap);
            }
        }
    }

    (void)DeleteFileW(dst_shm);
    (void)DeleteFileW(dst_wal);
    (void)DeleteFileW(dst_jrn);
    (void)DeleteFileW(dst_db);
    (void)RemoveDirectoryW(tmp_dir);
    return written;
}
