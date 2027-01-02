// Standalone native test for switchblade_mac_firefox_bookmarks_read (POSIX).
// Creates a synthetic places.sqlite in a private temp dir, inserts bookmarks in
// WAL mode (kept open without checkpointing, plus EXCLUSIVE locking), and checks
// that the reader sees live WAL rows, folder breadcrumbs, excludes tags and
// non-http(s) URLs, sanitizes control chars, rejects symlinks, and never writes
// to the source directory.
//
// Linux: clang -std=c11 -O2 -Wall -Wextra -Werror -Ilibs/switchblade_host/mac \
//          tests/bookmarks_sqlite_test.c libs/gui2/linux/bookmarks_linux.c -ldl -lpthread -o /tmp/bm_test && /tmp/bm_test
// macOS: xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror -Ilibs/switchblade_host/mac \
//          tests/bookmarks_sqlite_test.c libs/switchblade_host/mac/bookmarks_mac.m -o /tmp/bm_test && /tmp/bm_test
#ifndef __APPLE__
#define _POSIX_C_SOURCE 200809L
#endif
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "switchblade_abi.h"
#include "bookmarks_sqlite.h"

#define SB_SQLITE_OPEN_CREATE 0x00000004

static void load_sym(void *dl, const char *name, void *dst, size_t sz) {
    void *s = dlsym(dl, name);
    memcpy(dst, &s, sz);
}

static void must_exec(const SbSqliteApi *api, sb_sqlite3 *db, const char *sql) {
    int rc = api->exec(db, sql, NULL, NULL, NULL);
    if (rc != SB_SQLITE_OK) {
        fprintf(stderr, "sqlite exec failed (%d): %s\n", rc, sql);
        exit(1);
    }
}

int main(void) {
#ifdef __APPLE__
    void *dl = dlopen("/usr/lib/libsqlite3.dylib", RTLD_LAZY | RTLD_LOCAL);
#else
    void *dl = dlopen("libsqlite3.so.0", RTLD_LAZY | RTLD_LOCAL);
#endif
    assert(dl != NULL);
    SbSqliteApi api;
    memset(&api, 0, sizeof(api));
    load_sym(dl, "sqlite3_open_v2", &api.open_v2, sizeof(api.open_v2));
    load_sym(dl, "sqlite3_close", &api.close, sizeof(api.close));
    load_sym(dl, "sqlite3_exec", &api.exec, sizeof(api.exec));
    assert(api.open_v2 && api.close && api.exec);

    char dir[] = "/tmp/sb-bm-unit-XXXXXX";
    assert(mkdtemp(dir) != NULL);

    char db_path[256], wal_path[256], shm_path[256], link_path[256], empty_path[256];
    snprintf(db_path, sizeof(db_path), "%s/places.sqlite", dir);
    snprintf(wal_path, sizeof(wal_path), "%s/places.sqlite-wal", dir);
    snprintf(shm_path, sizeof(shm_path), "%s/places.sqlite-shm", dir);
    snprintf(link_path, sizeof(link_path), "%s/link.sqlite", dir);
    snprintf(empty_path, sizeof(empty_path), "%s/empty.sqlite", dir);

    sb_sqlite3 *db = NULL;
    assert(api.open_v2(db_path, &db, SB_SQLITE_OPEN_READWRITE | SB_SQLITE_OPEN_CREATE, NULL) == SB_SQLITE_OK);
    must_exec(&api, db, "PRAGMA journal_mode = WAL;");
    must_exec(&api, db, "PRAGMA wal_autocheckpoint = 0;");
    must_exec(&api, db, "PRAGMA locking_mode = EXCLUSIVE;");
    must_exec(&api, db,
        "CREATE TABLE moz_places (id INTEGER PRIMARY KEY, url TEXT, title TEXT);"
        "CREATE TABLE moz_bookmarks ("
        "  id INTEGER PRIMARY KEY, type INTEGER, fk INTEGER, parent INTEGER,"
        "  title TEXT, guid TEXT, dateAdded INTEGER, lastModified INTEGER"
        ");"
        "INSERT INTO moz_bookmarks VALUES (1, 2, NULL, 0, '', 'root________', 1, 1);"
        "INSERT INTO moz_bookmarks VALUES (2, 2, NULL, 1, 'menu', 'menu________', 1, 1);"
        "INSERT INTO moz_bookmarks VALUES (3, 2, NULL, 1, 'toolbar', 'toolbar_____', 1, 1);"
        "INSERT INTO moz_bookmarks VALUES (4, 2, NULL, 1, 'tags', 'tags________', 1, 1);"
        "INSERT INTO moz_bookmarks VALUES (10, 2, NULL, 3, 'Work', 'work00000001', 1, 1);"
        "INSERT INTO moz_bookmarks VALUES (11, 2, NULL, 10, 'Docs', 'docs00000001', 1, 1);"
        "INSERT INTO moz_bookmarks VALUES (20, 2, NULL, 4, 'rust', 'tag000000001', 1, 1);"
        "INSERT INTO moz_places VALUES (100, 'https://example.com/guide', 'Example Place Title');"
        "INSERT INTO moz_places VALUES (101, 'http://example.org/plain', 'Fallback Title');"
        "INSERT INTO moz_places VALUES (102, 'javascript:alert(1)', 'Bad JS');"
        "INSERT INTO moz_places VALUES (103, 'place:sort=8', 'Most Visited');"
        "INSERT INTO moz_places VALUES (104, 'file:///etc/passwd', 'Bad File');"
        "INSERT INTO moz_places VALUES (105, 'https://example.com/tagged-only', 'Tagged Only');"
        "INSERT INTO moz_bookmarks VALUES (30, 1, 100, 11, 'Line1' || char(9) || char(10) || 'Line2', 'bm0000000001', 10, 200);"
        "INSERT INTO moz_bookmarks VALUES (31, 1, 101, 3, '', 'bm0000000002', 10, 100);"
        "INSERT INTO moz_bookmarks VALUES (32, 1, 102, 3, 'Bad JS', 'bm0000000003', 10, 300);"
        "INSERT INTO moz_bookmarks VALUES (33, 1, 103, 2, 'Most Visited', 'bm0000000004', 10, 300);"
        "INSERT INTO moz_bookmarks VALUES (34, 1, 104, 2, 'Bad File', 'bm0000000005', 10, 300);"
        "INSERT INTO moz_bookmarks VALUES (35, 1, 105, 20, NULL, 'bm0000000006', 10, 400);"
    );

    // Ensure WAL exists and holds uncheckpointed rows while db stays open and exclusively locked.
    struct stat wst;
    assert(stat(wal_path, &wst) == 0 && wst.st_size > 0);

    uint8_t out[8192];
    memset(out, 0, sizeof(out));
    uint64_t n = switchblade_mac_firefox_bookmarks_read(
        (const uint8_t *)db_path, strlen(db_path), out, sizeof(out) - 1u);
    assert(n > 6);
    out[n] = '\0';
    const char *s = (const char *)out;
    const char *expected =
        "BM_V1\n"
        "Line1 Line2\thttps://example.com/guide\tWork / Docs\n"
        "Fallback Title\thttp://example.org/plain\t\n";
    if (strcmp(s, expected) != 0) {
        fprintf(stderr, "unexpected output:\n%s\nexpected:\n%s\n", s, expected);
        return 1;
    }

    // Small buffer stops cleanly on a row boundary without splitting a line.
    uint8_t tiny[64];
    memset(tiny, 0, sizeof(tiny));
    uint64_t tn = switchblade_mac_firefox_bookmarks_read(
        (const uint8_t *)db_path, strlen(db_path), tiny, 60);
    assert(tn == strlen("BM_V1\nLine1 Line2\thttps://example.com/guide\tWork / Docs\n"));

    // Symlink to places.sqlite is rejected.
    assert(symlink(db_path, link_path) == 0);
    assert(switchblade_mac_firefox_bookmarks_read(
        (const uint8_t *)link_path, strlen(link_path), out, sizeof(out)) == 0);

    // Close and verify reading a closed WAL DB never creates -shm in the source dir.
    assert(api.close(db) == SB_SQLITE_OK);
    (void)unlink(shm_path);
    n = switchblade_mac_firefox_bookmarks_read(
        (const uint8_t *)db_path, strlen(db_path), out, sizeof(out) - 1u);
    assert(n == strlen(expected));
    assert(stat(shm_path, &wst) != 0);

    // Valid empty DB returns just "BM_V1\n" (distinct from 0 on error).
    sb_sqlite3 *edb = NULL;
    assert(api.open_v2(empty_path, &edb, SB_SQLITE_OPEN_READWRITE | SB_SQLITE_OPEN_CREATE, NULL) == SB_SQLITE_OK);
    must_exec(&api, edb,
        "CREATE TABLE moz_places (id INTEGER PRIMARY KEY, url TEXT, title TEXT);"
        "CREATE TABLE moz_bookmarks (id INTEGER PRIMARY KEY, type INTEGER, fk INTEGER, parent INTEGER, title TEXT, guid TEXT, dateAdded INTEGER, lastModified INTEGER);"
    );
    assert(api.close(edb) == SB_SQLITE_OK);
    n = switchblade_mac_firefox_bookmarks_read(
        (const uint8_t *)empty_path, strlen(empty_path), out, sizeof(out) - 1u);
    assert(n == 6 && memcmp(out, "BM_V1\n", 6) == 0);

    // Missing file and embedded NUL return 0.
    assert(switchblade_mac_firefox_bookmarks_read((const uint8_t *)"/tmp/does-not-exist-sb-bm.sqlite", 32, out, sizeof(out)) == 0);
    const uint8_t nul_path[] = { '/', 't', 'm', 'p', '\0', 'x' };
    assert(switchblade_mac_firefox_bookmarks_read(nul_path, sizeof(nul_path), out, sizeof(out)) == 0);

    (void)unlink(link_path);
    (void)unlink(empty_path);
    (void)unlink(shm_path);
    (void)unlink(wal_path);
    (void)unlink(db_path);
    (void)rmdir(dir);
    (void)dlclose(dl);
    printf("bookmarks_sqlite_test: OK\n");
    return 0;
}
