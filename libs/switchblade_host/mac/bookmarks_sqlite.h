// Shared read-only Firefox places.sqlite query and row-aligned TSV serializer.
// Loaded dynamically at runtime (dlopen / LoadLibraryExW) with minimal SQLite
// typedefs so Switchblade carries zero new build-time or link-time dependencies.
#ifndef SWITCHBLADE_BOOKMARKS_SQLITE_H
#define SWITCHBLADE_BOOKMARKS_SQLITE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SB_BM_MAX_DB_BYTES    (128u * 1024u * 1024u)
#define SB_BM_MAX_WAL_BYTES   (64u * 1024u * 1024u)
#define SB_BM_MAX_PATH_BYTES  4096u
#define SB_BM_MAX_TITLE_BYTES 256u
#define SB_BM_MAX_FOLDER_BYTES 256u
#define SB_BM_MAX_URL_BYTES   2048u
#define SB_BM_MAX_ROWS        6000u

#define SB_SQLITE_OK             0
#define SB_SQLITE_READONLY       8
#define SB_SQLITE_CANTOPEN       14
#define SB_SQLITE_ROW            100
#define SB_SQLITE_DONE           101
#define SB_SQLITE_OPEN_READONLY  0x00000001
#define SB_SQLITE_OPEN_READWRITE 0x00000002
#define SB_SQLITE_OPEN_NOMUTEX   0x00008000

typedef struct sb_sqlite3 sb_sqlite3;
typedef struct sb_sqlite3_stmt sb_sqlite3_stmt;

typedef int (*sb_sqlite3_open_v2_fn)(const char *filename, sb_sqlite3 **ppDb, int flags, const char *zVfs);
typedef int (*sb_sqlite3_close_fn)(sb_sqlite3 *db);
typedef int (*sb_sqlite3_busy_timeout_fn)(sb_sqlite3 *db, int ms);
typedef int (*sb_sqlite3_exec_fn)(sb_sqlite3 *db, const char *sql, int (*cb)(void *, int, char **, char **), void *arg, char **errmsg);
typedef int (*sb_sqlite3_prepare_v2_fn)(sb_sqlite3 *db, const char *zSql, int nByte, sb_sqlite3_stmt **ppStmt, const char **pzTail);
typedef int (*sb_sqlite3_step_fn)(sb_sqlite3_stmt *stmt);
typedef int (*sb_sqlite3_finalize_fn)(sb_sqlite3_stmt *stmt);
typedef const unsigned char *(*sb_sqlite3_column_text_fn)(sb_sqlite3_stmt *stmt, int iCol);
typedef int (*sb_sqlite3_column_bytes_fn)(sb_sqlite3_stmt *stmt, int iCol);

typedef struct SbSqliteApi {
    sb_sqlite3_open_v2_fn      open_v2;
    sb_sqlite3_close_fn        close;
    sb_sqlite3_busy_timeout_fn busy_timeout;
    sb_sqlite3_exec_fn         exec;
    sb_sqlite3_prepare_v2_fn   prepare_v2;
    sb_sqlite3_step_fn         step;
    sb_sqlite3_finalize_fn     finalize;
    sb_sqlite3_column_text_fn  column_text;
    sb_sqlite3_column_bytes_fn column_bytes;
} SbSqliteApi;

static inline bool sb_sqlite_api_ready(const SbSqliteApi *api) {
    return api->open_v2 && api->close && api->busy_timeout && api->exec &&
           api->prepare_v2 && api->step && api->finalize &&
           api->column_text && api->column_bytes;
}

// Clamp a UTF-8 byte length to <= max_bytes without splitting a multi-byte sequence.
static inline size_t sb_bm_utf8_floor(const uint8_t *s, size_t n, size_t max_bytes) {
    if (n <= max_bytes) return n;
    size_t end = max_bytes;
    while (end > 0 && (s[end] & 0xC0u) == 0x80u) {
        end--;
    }
    return end;
}

// Copy a sanitized single-line TSV field (ASCII control bytes replaced with spaces).
static inline size_t sb_bm_clean_text(const uint8_t *src, size_t src_len, uint8_t *dst, size_t max_bytes) {
    if (!src || src_len == 0 || max_bytes == 0) return 0;
    size_t take = sb_bm_utf8_floor(src, src_len, max_bytes);
    size_t out = 0;
    bool prev_space = true;
    for (size_t i = 0; i < take; i++) {
        uint8_t b = src[i];
        if (b < 0x20u || b == 0x7Fu) {
            b = ' ';
        }
        if (b == ' ') {
            if (prev_space) continue;
            prev_space = true;
        } else {
            prev_space = false;
        }
        dst[out++] = b;
    }
    while (out > 0 && dst[out - 1] == ' ') {
        out--;
    }
    return out;
}

static inline uint8_t sb_bm_ascii_lower(uint8_t b) {
    return (b >= 'A' && b <= 'Z') ? (uint8_t)(b + ('a' - 'A')) : b;
}

static inline bool sb_bm_has_http_prefix(const uint8_t *s, size_t n, size_t *after_scheme) {
    static const char k_https[] = "https://";
    static const char k_http[] = "http://";
    if (n > 8) {
        bool ok = true;
        for (size_t i = 0; i < 8; i++) {
            if (sb_bm_ascii_lower(s[i]) != (uint8_t)k_https[i]) { ok = false; break; }
        }
        if (ok) { *after_scheme = 8; return true; }
    }
    if (n > 7) {
        bool ok = true;
        for (size_t i = 0; i < 7; i++) {
            if (sb_bm_ascii_lower(s[i]) != (uint8_t)k_http[i]) { ok = false; break; }
        }
        if (ok) { *after_scheme = 7; return true; }
    }
    return false;
}

static inline bool sb_bm_url_valid(const uint8_t *s, size_t n) {
    if (!s || n == 0 || n > SB_BM_MAX_URL_BYTES) return false;
    size_t after = 0;
    if (!sb_bm_has_http_prefix(s, n, &after)) return false;
    if (s[after] == '/' || s[after] == '?' || s[after] == '#') return false;
    for (size_t i = 0; i < n; i++) {
        uint8_t b = s[i];
        if (b <= 0x20u || b == 0x7Fu) return false;
    }
    return true;
}

static const char SB_BM_QUERY_SQL[] =
    "WITH RECURSIVE folders(id, path, is_tag, depth) AS ("
    "  SELECT id,"
    "    CASE WHEN COALESCE(guid, '') IN ('root________','menu________','toolbar_____','unfiled_____','mobile______','tags________')"
    "      THEN '' ELSE COALESCE(title, '') END,"
    "    CASE WHEN COALESCE(guid, '') = 'tags________' THEN 1 ELSE 0 END,"
    "    0"
    "  FROM moz_bookmarks"
    "  WHERE type = 2 AND (parent = 0 OR parent IS NULL OR NOT EXISTS ("
    "    SELECT 1 FROM moz_bookmarks r WHERE r.id = moz_bookmarks.parent AND r.type = 2"
    "  ))"
    "  UNION ALL"
    "  SELECT c.id,"
    "    CASE"
    "      WHEN COALESCE(c.guid, '') IN ('root________','menu________','toolbar_____','unfiled_____','mobile______','tags________') THEN ''"
    "      WHEN f.path = '' THEN COALESCE(c.title, '')"
    "      WHEN COALESCE(c.title, '') = '' THEN f.path"
    "      ELSE f.path || ' / ' || c.title"
    "    END,"
    "    CASE WHEN f.is_tag = 1 OR COALESCE(c.guid, '') = 'tags________' THEN 1 ELSE 0 END,"
    "    f.depth + 1"
    "  FROM moz_bookmarks c"
    "  JOIN folders f ON c.parent = f.id"
    "  WHERE c.type = 2 AND f.depth < 16"
    ")"
    " SELECT COALESCE(b.title, ''), p.url, COALESCE(f.path, ''), COALESCE(p.title, '')"
    " FROM moz_bookmarks b"
    " JOIN moz_places p ON p.id = b.fk"
    " LEFT JOIN folders f ON f.id = b.parent"
    " WHERE b.type = 1"
    "   AND COALESCE(f.is_tag, 0) = 0"
    "   AND (p.url LIKE 'https://%' OR p.url LIKE 'http://%')"
    " ORDER BY COALESCE(b.lastModified, b.dateAdded, 0) DESC, b.id DESC"
    " LIMIT 6000;";

static inline int sb_bm_open_and_prepare(
    const SbSqliteApi *api,
    const char *utf8_copy_path,
    int flags,
    sb_sqlite3 **out_db,
    sb_sqlite3_stmt **out_stmt
) {
    sb_sqlite3 *db = NULL;
    int rc = api->open_v2(utf8_copy_path, &db, flags | SB_SQLITE_OPEN_NOMUTEX, NULL);
    if (rc != SB_SQLITE_OK || !db) {
        if (db) api->close(db);
        return rc != SB_SQLITE_OK ? rc : SB_SQLITE_CANTOPEN;
    }
    (void)api->busy_timeout(db, 200);
    (void)api->exec(db, "PRAGMA query_only = ON;", NULL, NULL, NULL);
    sb_sqlite3_stmt *stmt = NULL;
    rc = api->prepare_v2(db, SB_BM_QUERY_SQL, -1, &stmt, NULL);
    if (rc != SB_SQLITE_OK || !stmt) {
        if (stmt) api->finalize(stmt);
        api->close(db);
        return rc != SB_SQLITE_OK ? rc : SB_SQLITE_CANTOPEN;
    }
    *out_db = db;
    *out_stmt = stmt;
    return SB_SQLITE_OK;
}

// Query a private snapshot copy of places.sqlite (never Firefox's live file).
// Writes "BM_V1\n" followed by row-aligned "<title>\t<url>\t<folder>\n" lines.
// Returns 0 on failure (distinguishing read errors from a valid empty DB).
static inline uint64_t sb_bm_query_snapshot(
    const SbSqliteApi *api,
    const char *utf8_copy_path,
    uint8_t *buf,
    size_t cap
) {
    static const char k_hdr[] = "BM_V1\n";
    const size_t hdr_len = sizeof(k_hdr) - 1u;
    if (!api || !sb_sqlite_api_ready(api) || !utf8_copy_path || !buf || cap < hdr_len) {
        return 0;
    }

    sb_sqlite3 *db = NULL;
    sb_sqlite3_stmt *stmt = NULL;
    int rc = sb_bm_open_and_prepare(api, utf8_copy_path, SB_SQLITE_OPEN_READONLY, &db, &stmt);
    // Reconstructing -shm from a copied -wal file may require a read-write handle
    // on our private throwaway copy; PRAGMA query_only = ON still blocks SQL writes.
    if ((rc & 0xFF) == SB_SQLITE_READONLY || (rc & 0xFF) == SB_SQLITE_CANTOPEN) {
        rc = sb_bm_open_and_prepare(api, utf8_copy_path, SB_SQLITE_OPEN_READWRITE, &db, &stmt);
    }
    if (rc != SB_SQLITE_OK) return 0;

    memcpy(buf, k_hdr, hdr_len);
    size_t pos = hdr_len;
    size_t rows = 0;
    bool ok = true;

    uint8_t title_buf[SB_BM_MAX_TITLE_BYTES];
    uint8_t folder_buf[SB_BM_MAX_FOLDER_BYTES];

    while (rows < SB_BM_MAX_ROWS) {
        rc = api->step(stmt);
        if (rc == SB_SQLITE_DONE) break;
        if (rc != SB_SQLITE_ROW) {
            ok = false;
            break;
        }
        const uint8_t *url = (const uint8_t *)api->column_text(stmt, 1);
        int url_n_i = api->column_bytes(stmt, 1);
        if (!url || url_n_i <= 0) continue;
        size_t url_n = (size_t)url_n_i;
        if (!sb_bm_url_valid(url, url_n)) continue;

        const uint8_t *raw_title = (const uint8_t *)api->column_text(stmt, 0);
        int raw_title_i = api->column_bytes(stmt, 0);
        size_t title_n = raw_title_i > 0
            ? sb_bm_clean_text(raw_title, (size_t)raw_title_i, title_buf, sizeof(title_buf))
            : 0;
        if (title_n == 0) {
            const uint8_t *place_title = (const uint8_t *)api->column_text(stmt, 3);
            int place_title_i = api->column_bytes(stmt, 3);
            if (place_title_i > 0) {
                title_n = sb_bm_clean_text(place_title, (size_t)place_title_i, title_buf, sizeof(title_buf));
            }
        }

        const uint8_t *raw_folder = (const uint8_t *)api->column_text(stmt, 2);
        int raw_folder_i = api->column_bytes(stmt, 2);
        size_t folder_n = raw_folder_i > 0
            ? sb_bm_clean_text(raw_folder, (size_t)raw_folder_i, folder_buf, sizeof(folder_buf))
            : 0;

        size_t need = title_n + 1u + url_n + 1u + folder_n + 1u;
        if (need > cap - pos) break;

        if (title_n > 0) { memcpy(buf + pos, title_buf, title_n); pos += title_n; }
        buf[pos++] = '\t';
        memcpy(buf + pos, url, url_n);
        pos += url_n;
        buf[pos++] = '\t';
        if (folder_n > 0) { memcpy(buf + pos, folder_buf, folder_n); pos += folder_n; }
        buf[pos++] = '\n';
        rows++;
    }

    (void)api->finalize(stmt);
    (void)api->close(db);
    return ok ? (uint64_t)pos : 0;
}

#endif // SWITCHBLADE_BOOKMARKS_SQLITE_H
