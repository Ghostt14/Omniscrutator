// clang -std=c23 -O2 -Wall -Wextra -Werror tests/update_win_core_test.c -o .build/update_win_core_test
// Pure C23 tests for Windows updater DisplayVersion validation and InstallLocation matching.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "../libs/switchblade_host/win/update_win_core.h"

int main(void) {
    // Uninstall subkey matches the Inno Setup AppId in packaging/windows/switchblade.iss.
    assert(wcscmp(SB_UPD_UNINSTALL_SUBKEY_W,
                  L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{ED225D52-2EE4-4894-BD77-660D50F641D0}_is1") == 0);

    // DisplayVersion validation.
    assert(sb_upd_valid_display_version("0.1.21"));
    assert(sb_upd_valid_display_version("0.9.0-dev.2"));
    assert(sb_upd_valid_display_version("1.2.3+build.4"));
    assert(!sb_upd_valid_display_version(NULL));
    assert(!sb_upd_valid_display_version(""));
    assert(!sb_upd_valid_display_version("v0.1.21"));
    assert(!sb_upd_valid_display_version("0.1.21\n"));
    assert(!sb_upd_valid_display_version("0.1.21 "));
    assert(!sb_upd_valid_display_version("0.1.21;bad"));
    char too_long[SB_UPD_DISPLAY_VERSION_MAX + 1u];
    memset(too_long, '1', SB_UPD_DISPLAY_VERSION_MAX);
    too_long[SB_UPD_DISPLAY_VERSION_MAX] = '\0';
    assert(!sb_upd_valid_display_version(too_long));
    too_long[SB_UPD_DISPLAY_VERSION_MAX - 1u] = '\0';
    assert(sb_upd_valid_display_version(too_long));

    // InstallLocation matching (guards portable copies from overwriting an installed entry).
    assert(sb_upd_same_install_dir_utf8(
        "C:\\Users\\alex\\AppData\\Local\\Programs\\Switchblade\\",
        "C:\\Users\\alex\\AppData\\Local\\Programs\\Switchblade"));
    assert(sb_upd_same_install_dir_utf8(
        "c:/users/alex/appdata/local/programs/switchblade/",
        "C:\\Users\\Alex\\AppData\\Local\\Programs\\Switchblade\\\\"));
    assert(sb_upd_same_install_dir_utf8("C:\\", "c:/"));
    assert(!sb_upd_same_install_dir_utf8(
        "C:\\Users\\alex\\AppData\\Local\\Programs\\Switchblade\\",
        "D:\\Portable\\Switchblade"));
    assert(!sb_upd_same_install_dir_utf8(
        "C:\\Users\\alex\\AppData\\Local\\Programs\\Switchblade",
        "C:\\Users\\alex\\AppData\\Local\\Programs\\Switchblade2"));
    assert(!sb_upd_same_install_dir_utf8(NULL, "C:\\Switchblade"));
    assert(!sb_upd_same_install_dir_utf8("C:\\Switchblade", NULL));
    assert(!sb_upd_same_install_dir_utf8("", "C:\\Switchblade"));
    assert(!sb_upd_same_install_dir_utf8("\\\\", "\\"));

    printf("update_win_core_test: ok\n");
    return 0;
}
