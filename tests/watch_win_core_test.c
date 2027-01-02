// clang -std=c23 -O2 -Wall -Wextra -Werror tests/watch_win_core_test.c -o .build/watch_win_core_test
// Pure unit tests for Windows file-watcher root limits and case-only rename checks (#1329, #1330).
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "../libs/switchblade_host/win/watch_win_core.h"

typedef struct {
    const wchar_t *prefix;
    const wchar_t *disk_name;
    bool missing;
    bool denied;
} FakeEntry;

static bool wcs_eq_ci_ascii(const wchar_t *a, const wchar_t *b) {
    while (*a && *b) {
        wchar_t ca = (*a >= L'A' && *a <= L'Z') ? (wchar_t)(*a + 32) : *a;
        wchar_t cb = (*b >= L'A' && *b <= L'Z') ? (wchar_t)(*b + 32) : *b;
        if (ca != cb) return false;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static bool fake_find_leaf(
    const wchar_t *prefix, wchar_t *out_name, size_t cap, bool *out_missing, void *ctx
) {
    const FakeEntry *tbl = (const FakeEntry *)ctx;
    if (out_missing) *out_missing = false;
    for (size_t i = 0u; tbl[i].prefix != NULL; i++) {
        if (!wcs_eq_ci_ascii(prefix, tbl[i].prefix)) continue;
        if (tbl[i].missing) {
            if (out_missing) *out_missing = true;
            return false;
        }
        if (tbl[i].denied) return false;
        size_t n = wcslen(tbl[i].disk_name);
        if (n + 1u > cap) return false;
        memcpy(out_name, tbl[i].disk_name, (n + 1u) * sizeof(wchar_t));
        return true;
    }
    if (out_missing) *out_missing = true;
    return false;
}

static bool check_case(const wchar_t *path, size_t segs, const FakeEntry *tbl) {
    wchar_t buf[256];
    size_t n = wcslen(path);
    assert(n < sizeof(buf) / sizeof(buf[0]));
    memcpy(buf, path, (n + 1u) * sizeof(wchar_t));
    return ww_path_matches_disk_with(buf, segs, fake_find_leaf, (void *)tbl);
}

int main(void) {
    // #1330: room for 6 app roots (4 Start Menu + 2 Desktop) + 5 Known Folders + profile + 64 Included Folders + many siblings.
    assert(WW_MAX_CUSTOM_ROOTS >= 65);
    assert(WW_MAX_ROOTS >= 6 + 6 + 64 + 64);

    // Relative segment counting (exact root prefix, mixed separators).
    assert(ww_rel_segment_count("C:\\users\\u/Documents/readme.md", 30u, "C:\\users\\u/Documents", 20u) == 1u);
    assert(ww_rel_segment_count("C:\\users\\u/Documents/a/b.txt", 28u, "C:\\users\\u/Documents", 20u) == 2u);
    assert(ww_rel_segment_count("C:\\Work\\sub/file.txt", 20u, "C:\\Work\\", 8u) == 2u);
    assert(ww_rel_segment_count("C:\\Work2\\file.txt", 17u, "C:\\Work", 7u) == 0u);
    assert(ww_rel_segment_count("C:\\Work", 7u, "C:\\Work", 7u) == 0u);

    // Leaf matching edge cases.
    assert(ww_leaf_matches_disk_w(L"C:\\", 3u, L""));
    assert(ww_leaf_matches_disk_w(L"C:\\a\\README.md", 14u, L"README.md"));
    assert(!ww_leaf_matches_disk_w(L"C:\\a\\readme.md", 14u, L"README.md"));
    assert(ww_leaf_matches_disk_w(L"C:\\a\\Docs\\", 10u, L"Docs"));
    assert(ww_has_wildcard_w(L"C:\\a\\*.md"));
    assert(!ww_has_wildcard_w(L"C:\\a\\readme.md"));

    // #1329: case-only file and folder renames while ignoring caller root casing.
    static const FakeEntry tbl[] = {
        { L"C:\\Users\\u", L"U", false, false },
        { L"C:\\Users\\u\\Documents", L"Documents", false, false },
        { L"C:\\Users\\u\\Documents\\README.md", L"README.md", false, false },
        { L"C:\\Users\\u\\Documents\\Docs", L"Docs", false, false },
        { L"C:\\Users\\u\\Documents\\Docs\\note.txt", L"note.txt", false, false },
        { L"C:\\Users\\u\\Documents\\locked.txt", NULL, false, true },
        { L"C:\\Users\\u\\Documents\\gone.txt", NULL, true, false },
        { NULL, NULL, false, false },
    };
    assert(!check_case(L"C:\\users\\u/Documents/readme.md", 1u, tbl));
    assert(check_case(L"C:\\users\\u/Documents/README.md", 1u, tbl));
    // Caller root "C:\users\u" differs from disk "U", so only the 2 relative segments are checked.
    assert(check_case(L"C:\\users\\u/Documents/README.md", 2u, tbl));
    // Folder case-only rename: docs -> Docs invalidates both "docs" and "docs/note.txt".
    assert(!check_case(L"C:\\users\\u/Documents/docs", 1u, tbl));
    assert(check_case(L"C:\\users\\u/Documents/Docs", 1u, tbl));
    assert(!check_case(L"C:\\users\\u/Documents/docs/note.txt", 2u, tbl));
    assert(check_case(L"C:\\users\\u/Documents/Docs/note.txt", 2u, tbl));
    // Access denied stays alive; missing emits tombstone.
    assert(check_case(L"C:\\users\\u/Documents/locked.txt", 1u, tbl));
    assert(!check_case(L"C:\\users\\u/Documents/gone.txt", 1u, tbl));

    // #1572: drive-root path joining, segment counting, and Windows system exclusions.
    char joined[64];
    assert(ww_join_path(joined, sizeof(joined), "D:\\", "foo.txt"));
    assert(strcmp(joined, "D:\\foo.txt") == 0);
    assert(ww_join_path(joined, sizeof(joined), "D:\\", "sub/foo.txt"));
    assert(strcmp(joined, "D:\\sub/foo.txt") == 0);
    assert(ww_join_path(joined, sizeof(joined), "D:/", "foo.txt"));
    assert(strcmp(joined, "D:/foo.txt") == 0);
    assert(ww_join_path(joined, sizeof(joined), "C:\\Users\\Demo", "Documents"));
    assert(strcmp(joined, "C:\\Users\\Demo/Documents") == 0);
    assert(!ww_join_path(joined, 10u, "D:\\", "foo.txt"));
    assert(ww_join_path(joined, 11u, "D:\\", "foo.txt"));

    assert(ww_rel_segment_count("D:\\foo.txt", 10u, "D:\\", 3u) == 1u);
    assert(ww_rel_segment_count("D:\\sub/foo.txt", 14u, "D:\\", 3u) == 2u);
    assert(ww_rel_segment_count("E:\\foo.txt", 10u, "D:\\", 3u) == 0u);

    assert(ww_is_drive_root_u8("D:\\"));
    assert(ww_is_drive_root_u8("d:/"));
    assert(!ww_is_drive_root_u8("D:"));
    assert(!ww_is_drive_root_u8("D:\\Work"));
    assert(!ww_is_drive_root_u8("1:\\"));

    assert(ww_excluded_file_u8("pagefile.sys", 12u));
    assert(ww_excluded_file_u8("PAGEFILE.SYS", 12u));
    assert(ww_excluded_file_u8("hiberfil.sys", 12u));
    assert(ww_excluded_file_u8("SwapFile.Sys", 12u));
    assert(!ww_excluded_file_u8("pagefile.txt", 12u));

    assert(ww_is_drive_root_excluded_rel("Recovery", true));
    assert(ww_is_drive_root_excluded_rel("RECOVERY", true));
    assert(!ww_is_drive_root_excluded_rel("Recovery", false));
    assert(ww_is_drive_root_excluded_rel("recovery/Logs/a.txt", false));
    assert(!ww_is_drive_root_excluded_rel("Notes/Recovery", true));
    assert(!ww_is_drive_root_excluded_rel("Recovery2", true));

    // #2118: Desktop app-watch roots only dirty the app catalog for top-level shortcuts/desktop.ini.
    assert(ww_is_desktop_app_entry_u8("Game.lnk", 8u));
    assert(ww_is_desktop_app_entry_u8("GAME.LNK", 8u));
    assert(ww_is_desktop_app_entry_u8("Steam Game.url", 14u));
    assert(ww_is_desktop_app_entry_u8("desktop.ini", 11u));
    assert(ww_is_desktop_app_entry_u8("DESKTOP.INI", 11u));
    assert(!ww_is_desktop_app_entry_u8(NULL, 0u));
    assert(!ww_is_desktop_app_entry_u8("", 0u));
    assert(!ww_is_desktop_app_entry_u8(".lnk", 4u));
    assert(!ww_is_desktop_app_entry_u8(".url", 4u));
    assert(!ww_is_desktop_app_entry_u8("sub/Game.lnk", 12u));
    assert(!ww_is_desktop_app_entry_u8("sub\\Game.lnk", 12u));
    assert(!ww_is_desktop_app_entry_u8("sub/desktop.ini", 15u));
    assert(!ww_is_desktop_app_entry_u8("screenshot.png", 14u));
    assert(!ww_is_desktop_app_entry_u8("notes.txt", 9u));
    assert(!ww_is_desktop_app_entry_u8("app.appref-ms", 13u));
    assert(!ww_is_desktop_app_entry_u8("Game.lnk.tmp", 12u));

    printf("watch_win_core_test: ok\n");
    return 0;
}
