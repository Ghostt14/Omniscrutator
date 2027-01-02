// POSIX snapshot-and-query helper for Firefox places.sqlite (shared by macOS and Linux).
// Copies places.sqlite and optional places.sqlite-wal into a private 0700 temp directory
// with O_NOFOLLOW so Firefox's live database and profile directory are never locked or modified.
#ifndef SWITCHBLADE_BOOKMARKS_POSIX_H
#define SWITCHBLADE_BOOKMARKS_POSIX_H

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bookmarks_sqlite.h"

static pthread_once_t g_sb_sqlite_once = PTHREAD_ONCE_INIT;
static SbSqliteApi    g_sb_sqlite_api;
static bool           g_sb_sqlite_ok = false;

static void sb_bm_load_sym(void *dl, const char *name, void *dst, size_t dst_sz) {
    void *sym = dlsym(dl, name);
    memcpy(dst, &sym, dst_sz);
}

static void sb_bm_sqlite_init(void) {
#ifdef __APPLE__
    static const char *const k_libs[] = { "/usr/lib/libsqlite3.dylib", "libsqlite3.dylib" };
#else
    static const char *const k_libs[] = { "libsqlite3.so.0", "libsqlite3.so" };
#endif
    void *dl = NULL;
    for (size_t i = 0; i < sizeof(k_libs) / sizeof(k_libs[0]); i++) {
        dl = dlopen(k_libs[i], RTLD_LAZY | RTLD_LOCAL);
        if (dl) break;
    }
    if (!dl) return;

    SbSqliteApi api;
    memset(&api, 0, sizeof(api));
    sb_bm_load_sym(dl, "sqlite3_open_v2", &api.open_v2, sizeof(api.open_v2));
    sb_bm_load_sym(dl, "sqlite3_close", &api.close, sizeof(api.close));
    sb_bm_load_sym(dl, "sqlite3_busy_timeout", &api.busy_timeout, sizeof(api.busy_timeout));
    sb_bm_load_sym(dl, "sqlite3_exec", &api.exec, sizeof(api.exec));
    sb_bm_load_sym(dl, "sqlite3_prepare_v2", &api.prepare_v2, sizeof(api.prepare_v2));
    sb_bm_load_sym(dl, "sqlite3_step", &api.step, sizeof(api.step));
    sb_bm_load_sym(dl, "sqlite3_finalize", &api.finalize, sizeof(api.finalize));
    sb_bm_load_sym(dl, "sqlite3_column_text", &api.column_text, sizeof(api.column_text));
    sb_bm_load_sym(dl, "sqlite3_column_bytes", &api.column_bytes, sizeof(api.column_bytes));
    if (!sb_sqlite_api_ready(&api)) {
        (void)dlclose(dl);
        return;
    }
    g_sb_sqlite_api = api;
    g_sb_sqlite_ok = true;
}

typedef enum {
    SB_BM_COPY_OK = 0,
    SB_BM_COPY_MISSING = 1,
    SB_BM_COPY_ERR = 2,
} SbBmCopyStatus;

static SbBmCopyStatus sb_bm_copy_regular(const char *src, const char *dst, uint64_t max_bytes) {
    int in_fd = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in_fd < 0) {
        return errno == ENOENT ? SB_BM_COPY_MISSING : SB_BM_COPY_ERR;
    }
    struct stat st;
    if (fstat(in_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > max_bytes) {
        (void)close(in_fd);
        return SB_BM_COPY_ERR;
    }
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out_fd < 0) {
        (void)close(in_fd);
        return SB_BM_COPY_ERR;
    }

    uint8_t chunk[65536];
    uint64_t total = 0;
    SbBmCopyStatus status = SB_BM_COPY_OK;
    for (;;) {
        ssize_t nr = read(in_fd, chunk, sizeof(chunk));
        if (nr == 0) break;
        if (nr < 0) {
            if (errno == EINTR) continue;
            status = SB_BM_COPY_ERR;
            break;
        }
        if ((uint64_t)nr > max_bytes - total) {
            status = SB_BM_COPY_ERR;
            break;
        }
        total += (uint64_t)nr;
        size_t off = 0;
        while (off < (size_t)nr) {
            ssize_t nw = write(out_fd, chunk + off, (size_t)nr - off);
            if (nw < 0) {
                if (errno == EINTR) continue;
                status = SB_BM_COPY_ERR;
                break;
            }
            off += (size_t)nw;
        }
        if (status != SB_BM_COPY_OK) break;
    }

    (void)close(in_fd);
    if (close(out_fd) != 0) status = SB_BM_COPY_ERR;
    if (status != SB_BM_COPY_OK) (void)unlink(dst);
    return status;
}

static uint64_t sb_bm_read_posix(const uint8_t *db_path, uint64_t db_path_len, uint8_t *buf, uint64_t cap) {
    if (!db_path || db_path_len == 0 || db_path_len >= SB_BM_MAX_PATH_BYTES - 8u || !buf || cap < 6u) {
        return 0;
    }
    if (memchr(db_path, '\0', (size_t)db_path_len) != NULL) return 0;

    (void)pthread_once(&g_sb_sqlite_once, sb_bm_sqlite_init);
    if (!g_sb_sqlite_ok) return 0;

    char src_db[SB_BM_MAX_PATH_BYTES];
    char src_wal[SB_BM_MAX_PATH_BYTES];
    memcpy(src_db, db_path, (size_t)db_path_len);
    src_db[db_path_len] = '\0';
    int wn = snprintf(src_wal, sizeof(src_wal), "%s-wal", src_db);
    if (wn <= 0 || (size_t)wn >= sizeof(src_wal)) return 0;

    struct stat st;
    if (lstat(src_db, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > SB_BM_MAX_DB_BYTES) {
        return 0;
    }

    const char *tmp_base = getenv("TMPDIR");
    if (!tmp_base || tmp_base[0] != '/' || strlen(tmp_base) >= 512u) {
        tmp_base = "/tmp";
    }
    size_t base_len = strlen(tmp_base);
    while (base_len > 1u && tmp_base[base_len - 1u] == '/') base_len--;

    char tmp_dir[600];
    int dn = snprintf(tmp_dir, sizeof(tmp_dir), "%.*s/sb-ffbm-XXXXXX", (int)base_len, tmp_base);
    if (dn <= 0 || (size_t)dn >= sizeof(tmp_dir)) return 0;
    if (!mkdtemp(tmp_dir)) return 0;

    char dst_db[640];
    char dst_wal[640];
    char dst_shm[640];
    char dst_jrn[640];
    (void)snprintf(dst_db, sizeof(dst_db), "%s/places.sqlite", tmp_dir);
    (void)snprintf(dst_wal, sizeof(dst_wal), "%s/places.sqlite-wal", tmp_dir);
    (void)snprintf(dst_shm, sizeof(dst_shm), "%s/places.sqlite-shm", tmp_dir);
    (void)snprintf(dst_jrn, sizeof(dst_jrn), "%s/places.sqlite-journal", tmp_dir);

    uint64_t written = 0;
    if (sb_bm_copy_regular(src_db, dst_db, SB_BM_MAX_DB_BYTES) == SB_BM_COPY_OK) {
        SbBmCopyStatus wal_rc = sb_bm_copy_regular(src_wal, dst_wal, SB_BM_MAX_WAL_BYTES);
        if (wal_rc == SB_BM_COPY_OK || wal_rc == SB_BM_COPY_MISSING) {
            written = sb_bm_query_snapshot(&g_sb_sqlite_api, dst_db, buf, (size_t)cap);
        }
    }

    (void)unlink(dst_shm);
    (void)unlink(dst_wal);
    (void)unlink(dst_jrn);
    (void)unlink(dst_db);
    (void)rmdir(tmp_dir);
    return written;
}

#endif // SWITCHBLADE_BOOKMARKS_POSIX_H
