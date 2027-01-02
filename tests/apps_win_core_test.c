// clang -std=c23 -O2 -Wall -Wextra -Werror tests/apps_win_core_test.c -o .build/apps_win_core_test
// Pure checks for Windows AppsFolder AUMID and APPEXECLINK v3 parsing (apps_win_core.h).
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../libs/switchblade_host/win/apps_win_core.h"

static void awc_put_u16le(uint8_t *buf, size_t *pos, uint16_t v) {
    buf[(*pos)++] = (uint8_t)(v & 0xFFu);
    buf[(*pos)++] = (uint8_t)((v >> 8) & 0xFFu);
}

static void awc_put_u32le(uint8_t *buf, size_t *pos, uint32_t v) {
    buf[(*pos)++] = (uint8_t)(v & 0xFFu);
    buf[(*pos)++] = (uint8_t)((v >> 8) & 0xFFu);
    buf[(*pos)++] = (uint8_t)((v >> 16) & 0xFFu);
    buf[(*pos)++] = (uint8_t)((v >> 24) & 0xFFu);
}

static void awc_put_ascii_u16z(uint8_t *buf, size_t *pos, const char *s) {
    for (const char *p = s; *p; p++) awc_put_u16le(buf, pos, (uint16_t)(uint8_t)*p);
    awc_put_u16le(buf, pos, 0u);
}

static SbWinUtf16LeSpan awc_make_u16(uint8_t *buf, const char *s) {
    size_t pos = 0u;
    for (const char *p = s; *p; p++) awc_put_u16le(buf, &pos, (uint16_t)(uint8_t)*p);
    return (SbWinUtf16LeSpan){ buf, pos / 2u };
}

static size_t awc_build_reparse(
    uint8_t *buf, uint32_t tag, uint32_t version,
    const char *pkg, const char *aumid, const char *target, const char *extra
) {
    size_t pos = 0u;
    awc_put_u32le(buf, &pos, tag);
    awc_put_u16le(buf, &pos, 0u); // patched below
    awc_put_u16le(buf, &pos, 0u); // reserved
    awc_put_u32le(buf, &pos, version);
    awc_put_ascii_u16z(buf, &pos, pkg);
    awc_put_ascii_u16z(buf, &pos, aumid);
    awc_put_ascii_u16z(buf, &pos, target);
    if (extra) awc_put_ascii_u16z(buf, &pos, extra);
    uint16_t data_len = (uint16_t)(pos - SB_WIN_REPARSE_HEADER_SIZE);
    size_t dpos = 4u;
    awc_put_u16le(buf, &dpos, data_len);
    return pos;
}

static void test_apps_win_core_parse_aumid(void) {
    SbWinAppsFolderAumid a;
    assert(sb_win_parse_appsfolder_aumid(
        "shell:AppsFolder\\Microsoft.WindowsTerminal_8wekyb3d8bbwe!App", &a));
    assert(a.pfn_len == strlen("Microsoft.WindowsTerminal_8wekyb3d8bbwe"));
    assert(memcmp(a.pfn, "Microsoft.WindowsTerminal_8wekyb3d8bbwe", a.pfn_len) == 0);
    assert(a.app_id_len == 3u && memcmp(a.app_id, "App", 3u) == 0);
    assert(a.aumid_len == strlen("Microsoft.WindowsTerminal_8wekyb3d8bbwe!App"));

    assert(sb_win_parse_appsfolder_aumid(
        "SHELL:appsfolder\\Microsoft.PowerShell_8wekyb3d8bbwe!App", &a));
    assert(a.pfn_len == strlen("Microsoft.PowerShell_8wekyb3d8bbwe"));
    assert(memcmp(a.app_id, "App", 3u) == 0);

    assert(sb_win_parse_appsfolder_aumid(
        "shell:AppsFolder\\Publisher.App-1_8wekyb3d8bbwe!My.App_2-x", &a));
    assert(a.app_id_len == strlen("My.App_2-x"));

    // Exact length boundary: 256 allowed, 257 rejected.
    char bound[260];
    const char *head = "shell:AppsFolder\\Pkg_";
    size_t hlen = strlen(head);
    memcpy(bound, head, hlen);
    size_t fill = SB_WIN_APPSFOLDER_TARGET_MAX - hlen - 2u; // leave "!A"
    memset(bound + hlen, 'a', fill);
    bound[hlen + fill] = '!';
    bound[hlen + fill + 1u] = 'A';
    bound[SB_WIN_APPSFOLDER_TARGET_MAX] = '\0';
    assert(strlen(bound) == 256u);
    assert(sb_win_parse_appsfolder_aumid(bound, &a));

    bound[SB_WIN_APPSFOLDER_TARGET_MAX] = 'B';
    bound[SB_WIN_APPSFOLDER_TARGET_MAX + 1u] = '\0';
    assert(strlen(bound) == 257u);
    assert(!sb_win_parse_appsfolder_aumid(bound, &a));
    assert(a.pfn == NULL && a.aumid == NULL);

    assert(!sb_win_parse_appsfolder_aumid(NULL, &a));
    assert(!sb_win_parse_appsfolder_aumid("shell:AppsFolder\\Pkg_1!App", NULL));

    static const char *const kBad[] = {
        "",
        "shell:AppsFolder",
        "shell:AppsFolder\\",
        "shell:AppsFolder/Microsoft.WindowsTerminal_8wekyb3d8bbwe!App",
        " shell:AppsFolder\\Pkg_1!App",
        "shell:AppsFolder\\Pkg_1!App ",
        "shell:AppsFolder\\Pkg_1!App\n",
        "shell:AppsFolder\\Pkg_1!App\r",
        "shell:AppsFolder\\Pkg_1!App\t",
        "shell:ControlPanelFolder\\Pkg_1!App",
        "shell:::{20D04FE0-3AEA-1069-A2D8-08002B30309D}",
        "shell:Startup",
        "https://example.com/Pkg_1!App",
        "C:\\Windows\\System32\\cmd.exe",
        "Microsoft.WindowsTerminal_8wekyb3d8bbwe!App",
        "shell:AppsFolder\\Microsoft.WindowsTerminal_8wekyb3d8bbwe",
        "shell:AppsFolder\\!App",
        "shell:AppsFolder\\Pkg_1!",
        "shell:AppsFolder\\Pkg_1!App!Extra",
        "shell:AppsFolder\\PkgNoSep!App",
        "shell:AppsFolder\\PkgNoSep!App_1",
        "shell:AppsFolder\\_Pkg!App",
        "shell:AppsFolder\\Pkg_!App",
        "shell:AppsFolder\\Pkg_1_!App",
        "shell:AppsFolder\\.._1!App",
        "shell:AppsFolder\\Pkg..Name_1!App",
        "shell:AppsFolder\\Pkg_1!App..2",
        "shell:AppsFolder\\.Pkg_1!App",
        "shell:AppsFolder\\Pkg_1.!App",
        "shell:AppsFolder\\Pkg_1!.",
        "shell:AppsFolder\\..\\..\\Windows\\System32\\cmd.exe",
        "shell:AppsFolder\\Pkg_1\\sub!App",
        "shell:AppsFolder\\Pkg_1/sub!App",
        "shell:AppsFolder\\Pkg_1!App\\sub",
        "shell:AppsFolder\\Pkg_1!App/sub",
        "shell:AppsFolder\\Pkg_1:ads!App",
        "shell:AppsFolder\\Pkg_1!App:ads",
        "shell:AppsFolder\\Pkg_1!App\"x",
        "shell:AppsFolder\\Pkg_1!App'x",
        "shell:AppsFolder\\Pkg_1!App x",
        "shell:AppsFolder\\Pkg_1!App\x01",
        "shell:AppsFolder\\Pkg_1!App\x7f",
        "shell:AppsFolder\\Pkg_1!App\x80",
    };
    for (size_t i = 0u; i < sizeof(kBad) / sizeof(kBad[0]); i++) {
        assert(!sb_win_parse_appsfolder_aumid(kBad[i], &a));
    }
}

static void test_apps_win_core_parse_appexeclink_v3(void) {
    uint8_t buf[1024];
    const char *pkg = "Microsoft.WindowsTerminal_1.21.1272.0_x64__8wekyb3d8bbwe";
    const char *aumid = "Microsoft.WindowsTerminal_8wekyb3d8bbwe!App";
    const char *exe = "C:\\Program Files\\WindowsApps\\Microsoft.WindowsTerminal_1.21\\WindowsTerminal.exe";

    size_t n = awc_build_reparse(buf, SB_WIN_IO_REPARSE_TAG_APPEXECLINK, 3u, pkg, aumid, exe, "0");
    SbWinAppExecLinkV3 link;
    assert(sb_win_parse_appexeclink_v3(buf, n, &link));
    assert(sb_win_utf16le_eq_ascii_ci(link.pkg_full_name, pkg, strlen(pkg)));
    assert(sb_win_utf16le_eq_ascii_ci(link.aumid, "microsoft.windowsterminal_8wekyb3d8bbwe!app", strlen(aumid)));
    assert(!sb_win_utf16le_eq_ascii_ci(link.aumid, "Microsoft.PowerShell_8wekyb3d8bbwe!App", 38u));
    assert(sb_win_utf16le_eq_ascii_ci(link.target_exe, exe, strlen(exe)));
    SbWinUtf16LeSpan base = sb_win_utf16le_basename(link.target_exe);
    assert(sb_win_utf16le_eq_ascii_ci(base, "windowsterminal.exe", strlen("windowsterminal.exe")));

    // Trailing slack in caller's buffer beyond 8 + data_len is ignored.
    buf[n] = 0xFFu;
    assert(sb_win_parse_appexeclink_v3(buf, n + 1u, &link));

    // Exact 3 strings (no optional 4th string) is also valid.
    size_t n3 = awc_build_reparse(buf, SB_WIN_IO_REPARSE_TAG_APPEXECLINK, 3u, pkg, aumid, exe, NULL);
    assert(sb_win_parse_appexeclink_v3(buf, n3, &link));

    // Unaligned input buffer must still parse cleanly under UBSan.
    uint8_t unaligned[1025];
    memcpy(unaligned + 1u, buf, n3);
    assert(sb_win_parse_appexeclink_v3(unaligned + 1u, n3, &link));

    // Null and too-short buffers.
    assert(!sb_win_parse_appexeclink_v3(NULL, n3, &link));
    assert(!sb_win_parse_appexeclink_v3(buf, n3, NULL));
    assert(!sb_win_parse_appexeclink_v3(buf, 0u, &link));
    assert(!sb_win_parse_appexeclink_v3(buf, 11u, &link));

    // Truncated buffer (len < 8 + data_len).
    assert(!sb_win_parse_appexeclink_v3(buf, n3 - 1u, &link));

    // Wrong reparse tags (symlink, mount point, zero).
    size_t nw = awc_build_reparse(buf, 0xA000000Cu, 3u, pkg, aumid, exe, "0");
    assert(!sb_win_parse_appexeclink_v3(buf, nw, &link));
    nw = awc_build_reparse(buf, 0xA0000003u, 3u, pkg, aumid, exe, "0");
    assert(!sb_win_parse_appexeclink_v3(buf, nw, &link));
    nw = awc_build_reparse(buf, 0u, 3u, pkg, aumid, exe, "0");
    assert(!sb_win_parse_appexeclink_v3(buf, nw, &link));

    // Wrong versions.
    for (uint32_t v = 0u; v <= 5u; v++) {
        if (v == 3u) continue;
        nw = awc_build_reparse(buf, SB_WIN_IO_REPARSE_TAG_APPEXECLINK, v, pkg, aumid, exe, "0");
        assert(!sb_win_parse_appexeclink_v3(buf, nw, &link));
    }

    // Empty strings rejected.
    nw = awc_build_reparse(buf, SB_WIN_IO_REPARSE_TAG_APPEXECLINK, 3u, "", aumid, exe, "0");
    assert(!sb_win_parse_appexeclink_v3(buf, nw, &link));
    nw = awc_build_reparse(buf, SB_WIN_IO_REPARSE_TAG_APPEXECLINK, 3u, pkg, "", exe, "0");
    assert(!sb_win_parse_appexeclink_v3(buf, nw, &link));
    nw = awc_build_reparse(buf, SB_WIN_IO_REPARSE_TAG_APPEXECLINK, 3u, pkg, aumid, "", "0");
    assert(!sb_win_parse_appexeclink_v3(buf, nw, &link));

    // data_len < 4, odd data_len, and oversized data_len rejected.
    n3 = awc_build_reparse(buf, SB_WIN_IO_REPARSE_TAG_APPEXECLINK, 3u, "P", "P_1!A", "C:\\a.exe", NULL);
    size_t dpos = 4u;
    awc_put_u16le(buf, &dpos, 2u);
    assert(!sb_win_parse_appexeclink_v3(buf, n3, &link));
    dpos = 4u;
    awc_put_u16le(buf, &dpos, (uint16_t)(n3 - 8u - 1u));
    assert(!sb_win_parse_appexeclink_v3(buf, n3, &link));
    // NUL terminator sits outside data_len even though inside caller's buf: must reject.
    dpos = 4u;
    awc_put_u16le(buf, &dpos, (uint16_t)(n3 - 8u - 2u));
    assert(!sb_win_parse_appexeclink_v3(buf, n3, &link));
    dpos = 4u;
    awc_put_u16le(buf, &dpos, 16380u);
    assert(!sb_win_parse_appexeclink_v3(buf, sizeof(buf), &link));

    // Unterminated 1st and 2nd strings.
    size_t pos = 0u;
    awc_put_u32le(buf, &pos, SB_WIN_IO_REPARSE_TAG_APPEXECLINK);
    awc_put_u16le(buf, &pos, 6u);
    awc_put_u16le(buf, &pos, 0u);
    awc_put_u32le(buf, &pos, 3u);
    awc_put_u16le(buf, &pos, (uint16_t)'P');
    assert(!sb_win_parse_appexeclink_v3(buf, pos, &link));

    // Valid surrogate pair accepted; unpaired high/low surrogates rejected.
    pos = 0u;
    awc_put_u32le(buf, &pos, SB_WIN_IO_REPARSE_TAG_APPEXECLINK);
    awc_put_u16le(buf, &pos, 0u);
    awc_put_u16le(buf, &pos, 0u);
    awc_put_u32le(buf, &pos, 3u);
    awc_put_ascii_u16z(buf, &pos, "P");
    awc_put_ascii_u16z(buf, &pos, "P_1!A");
    size_t sur_pos = pos;
    awc_put_u16le(buf, &pos, 0xD83Du);
    awc_put_u16le(buf, &pos, 0xDE00u);
    awc_put_u16le(buf, &pos, 0u);
    dpos = 4u;
    awc_put_u16le(buf, &dpos, (uint16_t)(pos - 8u));
    assert(sb_win_parse_appexeclink_v3(buf, pos, &link));
    assert(link.target_exe.units == 2u);

    size_t sp = sur_pos + 2u;
    awc_put_u16le(buf, &sp, (uint16_t)'x'); // unpaired high surrogate
    assert(!sb_win_parse_appexeclink_v3(buf, pos, &link));

    sp = sur_pos;
    awc_put_u16le(buf, &sp, 0xDC00u); // unpaired low surrogate
    awc_put_u16le(buf, &sp, (uint16_t)'x');
    assert(!sb_win_parse_appexeclink_v3(buf, pos, &link));
}

static void test_apps_win_core_alias_name_and_ranking(void) {
    uint8_t b1[64], b2[64], b3[64], b4[64];
    SbWinUtf16LeSpan wt = awc_make_u16(b1, "wt.exe");
    SbWinUtf16LeSpan wtd = awc_make_u16(b2, "wtd.exe");
    SbWinUtf16LeSpan pwsh = awc_make_u16(b3, "pwsh.EXE");
    SbWinUtf16LeSpan aa = awc_make_u16(b4, "aa.exe");

    assert(sb_win_is_alias_exe_name(wt));
    assert(sb_win_is_alias_exe_name(pwsh));

    uint8_t bad[64];
    assert(!sb_win_is_alias_exe_name(awc_make_u16(bad, ".exe")));
    assert(!sb_win_is_alias_exe_name(awc_make_u16(bad, "wt.cmd")));
    assert(!sb_win_is_alias_exe_name(awc_make_u16(bad, "sub\\wt.exe")));
    assert(!sb_win_is_alias_exe_name(awc_make_u16(bad, "sub/wt.exe")));
    assert(!sb_win_is_alias_exe_name(awc_make_u16(bad, "wt.exe:ads.exe")));
    assert(!sb_win_is_alias_exe_name((SbWinUtf16LeSpan){ NULL, 0u }));

    SbWinUtf16LeSpan empty = { NULL, 0u };
    assert(sb_win_alias_is_better(wt, false, empty, false));
    // Target-basename match beats shorter non-matching alias.
    assert(sb_win_alias_is_better(pwsh, true, wt, false));
    assert(!sb_win_alias_is_better(wt, false, pwsh, true));
    // Shorter alias beats longer alias when target match ties.
    assert(sb_win_alias_is_better(wt, false, wtd, false));
    assert(!sb_win_alias_is_better(wtd, false, wt, false));
    // Case-insensitive lexicographical tie-break.
    assert(sb_win_alias_is_better(aa, false, wt, false));
    assert(!sb_win_alias_is_better(wt, false, aa, false));
    // Exact code-unit tie-break when equal ignoring case.
    uint8_t b5[64];
    SbWinUtf16LeSpan wt_up = awc_make_u16(b5, "WT.exe");
    assert(sb_win_utf16le_eq_ci(wt, wt_up));
    assert(sb_win_alias_is_better(wt_up, false, wt, false));
    assert(!sb_win_alias_is_better(wt, false, wt_up, false));
    assert(!sb_win_alias_is_better(wt, false, wt, false));
}

static void test_apps_win_core_normalize_workdir(void) {
    wchar_t out[256];

    // Empty, NULL, whitespace, and empty-quote inputs collapse to empty.
    assert(sb_win_normalize_workdir_w(NULL, out, 256u) == 0u && out[0] == 0);
    assert(sb_win_normalize_workdir_w(L"", out, 256u) == 0u && out[0] == 0);
    assert(sb_win_normalize_workdir_w(L"  \t\r\n ", out, 256u) == 0u && out[0] == 0);
    assert(sb_win_normalize_workdir_w(L"\"\"", out, 256u) == 0u && out[0] == 0);
    assert(sb_win_normalize_workdir_w(L"  \"  \t \"  ", out, 256u) == 0u && out[0] == 0);
    assert(sb_win_normalize_workdir_w(L"C:\\Work", NULL, 256u) == 0u);
    assert(sb_win_normalize_workdir_w(L"C:\\Work", out, 0u) == 0u);

    // Case, slash direction, repeated separators, trailing separators, and outer quotes.
    assert(sb_win_normalize_workdir_w(L"C:\\Work\\One", out, 256u) == wcslen(L"c:\\work\\one"));
    assert(wcscmp(out, L"c:\\work\\one") == 0);
    assert(sb_win_normalize_workdir_w(L"  \" c:/WORK///One\\\\/ \"  ", out, 256u) == wcslen(L"c:\\work\\one"));
    assert(wcscmp(out, L"c:\\work\\one") == 0);

    // Roots keep their trailing separator; drive-relative `C:` stays distinct from `C:\`.
    assert(sb_win_normalize_workdir_w(L"C:\\", out, 256u) == 3u && wcscmp(out, L"c:\\") == 0);
    assert(sb_win_normalize_workdir_w(L"c:///", out, 256u) == 3u && wcscmp(out, L"c:\\") == 0);
    assert(sb_win_normalize_workdir_w(L"C:", out, 256u) == 2u && wcscmp(out, L"c:") == 0);
    assert(sb_win_normalize_workdir_w(L"\\\\?\\C:\\", out, 256u) == 7u && wcscmp(out, L"\\\\?\\c:\\") == 0);
    assert(sb_win_normalize_workdir_w(L"\\\\?\\C:\\Proj\\", out, 256u) == 11u && wcscmp(out, L"\\\\?\\c:\\proj") == 0);
    assert(sb_win_normalize_workdir_w(L"\\", out, 256u) == 1u && wcscmp(out, L"\\") == 0);
    assert(sb_win_normalize_workdir_w(L"\\\\", out, 256u) == 2u && wcscmp(out, L"\\\\") == 0);

    // UNC paths keep the leading `\\` and drop trailing separators.
    assert(sb_win_normalize_workdir_w(L"\\\\Server\\Share\\Repo\\", out, 256u) > 0u);
    assert(wcscmp(out, L"\\\\server\\share\\repo") == 0);
    assert(sb_win_normalize_workdir_w(L"//server/share//repo///", out, 256u) > 0u);
    assert(wcscmp(out, L"\\\\server\\share\\repo") == 0);

    // Small output buffer truncates cleanly with NUL termination.
    wchar_t tiny[5];
    assert(sb_win_normalize_workdir_w(L"C:\\Work\\One", tiny, 5u) == 4u);
    assert(wcscmp(tiny, L"c:\\w") == 0);
}

static void test_apps_win_core_compute_bid(void) {
    const wchar_t *cmd = L"C:\\Windows\\System32\\cmd.exe";
    wchar_t a[512], b[512], c[512];

    // Explicit AUMID wins regardless of args or working directory.
    sb_win_compute_bid_lc_w(cmd, L"/k dir", L"C:\\ProjA", L"  Vendor.App  ", a, 512u);
    assert(wcscmp(a, L"vendor.app") == 0);

    // Empty, NULL, whitespace, and target-parent working directories keep the base key.
    sb_win_compute_bid_lc_w(L"C:\\Program Files\\Editor\\edit.exe", L"", L"", L"", a, 512u);
    assert(wcscmp(a, L"c:\\program files\\editor\\edit.exe") == 0);
    sb_win_compute_bid_lc_w(L"C:\\Program Files\\Editor\\edit.exe", NULL, NULL, L"   ", b, 512u);
    assert(wcscmp(a, b) == 0);
    sb_win_compute_bid_lc_w(L"C:\\Program Files\\Editor\\edit.exe", L"  ", L"  \"c:/program files/editor/\" ", L"", c, 512u);
    assert(wcscmp(a, c) == 0);

    // Drive-root executable with drive-root working directory also keeps the base key.
    sb_win_compute_bid_lc_w(L"C:\\tool.exe", L"", L"c:/", L"", a, 512u);
    assert(wcscmp(a, L"c:\\tool.exe") == 0);

    // Same target and args with distinct working directories stay distinct.
    sb_win_compute_bid_lc_w(cmd, L"/d /k cd", L"C:\\Repos\\First", L"", a, 512u);
    sb_win_compute_bid_lc_w(cmd, L"/d /k cd", L"C:\\Repos\\Second", L"", b, 512u);
    assert(wcscmp(a, L"c:\\windows\\system32\\cmd.exe|/d /k cd|cwd=c:\\repos\\first") == 0);
    assert(wcscmp(b, L"c:\\windows\\system32\\cmd.exe|/d /k cd|cwd=c:\\repos\\second") == 0);
    assert(wcscmp(a, b) != 0);

    // Equivalent working directories and padded args deduplicate to the exact same key.
    sb_win_compute_bid_lc_w(cmd, L"  /D /K CD  ", L" \"c:/repos//first\\\\\" ", L"", c, 512u);
    assert(wcscmp(a, c) == 0);

    // Distinct drive roots stay distinct, and equivalent drive roots match.
    sb_win_compute_bid_lc_w(cmd, L"/k", L"C:\\", L"", a, 512u);
    sb_win_compute_bid_lc_w(cmd, L"/k", L"c:/", L"", b, 512u);
    sb_win_compute_bid_lc_w(cmd, L"/k", L"D:\\", L"", c, 512u);
    assert(wcscmp(a, b) == 0);
    assert(wcscmp(a, c) != 0);

    // Empty args with a custom working directory stays distinct from empty workdir and from args.
    sb_win_compute_bid_lc_w(cmd, L"", L"C:\\Repos\\First", L"", a, 512u);
    sb_win_compute_bid_lc_w(cmd, L"", L"C:\\Repos\\Second", L"", b, 512u);
    sb_win_compute_bid_lc_w(cmd, L"C:\\Repos\\First", L"", L"", c, 512u);
    assert(wcscmp(a, L"c:\\windows\\system32\\cmd.exe||cwd=c:\\repos\\first") == 0);
    assert(wcscmp(a, b) != 0);
    assert(wcscmp(a, c) != 0);

    // Custom working directory also stays distinct from a target-parent working directory.
    sb_win_compute_bid_lc_w(cmd, L"/d /k cd", L"C:\\Windows\\System32", L"", a, 512u);
    sb_win_compute_bid_lc_w(cmd, L"/d /k cd", L"C:\\Repos\\First", L"", b, 512u);
    assert(wcscmp(a, L"c:\\windows\\system32\\cmd.exe|/d /k cd") == 0);
    assert(wcscmp(a, b) != 0);

    // Pipe inside args does not collide with a working directory suffix.
    sb_win_compute_bid_lc_w(cmd, L"/k dir | c:\\repos\\first", L"", L"", a, 512u);
    sb_win_compute_bid_lc_w(cmd, L"/k dir", L"C:\\Repos\\First", L"", b, 512u);
    assert(wcscmp(a, b) != 0);

    // Tight buffers never overflow or leave a dangling `|cwd=` tag.
    wchar_t small[16];
    sb_win_compute_bid_lc_w(L"C:\\a.exe", L"", L"D:\\x", L"", small, 15u);
    assert(wcscmp(small, L"c:\\a.exe") == 0); // 8 + 6 ("||cwd=") + 1 + NUL = 16 needed
    sb_win_compute_bid_lc_w(L"C:\\a.exe", L"", L"D:\\x", L"", small, 16u);
    assert(wcscmp(small, L"c:\\a.exe||cwd=d") == 0);
    sb_win_compute_bid_lc_w(L"C:\\a.exe", L"", L"D:\\x", L"", NULL, 16u);
    sb_win_compute_bid_lc_w(L"C:\\a.exe", L"", L"D:\\x", L"", small, 0u);

    // Lifecycle args extraction strips trailing `|cwd=<dir>` while preserving embedded pipes.
    wchar_t args[256];
    sb_win_bid_extract_args_w(L"--processstart demo.exe|cwd=c:\\app\\app-1.0", args, 256u);
    assert(wcscmp(args, L"--processstart demo.exe") == 0);
    sb_win_bid_extract_args_w(L"--processstart demo.exe", args, 256u);
    assert(wcscmp(args, L"--processstart demo.exe") == 0);
    sb_win_bid_extract_args_w(L"|cwd=c:\\repos\\first", args, 256u);
    assert(wcscmp(args, L"") == 0);
    sb_win_bid_extract_args_w(L"/k dir | more|cwd=c:\\repos\\first", args, 256u);
    assert(wcscmp(args, L"/k dir | more") == 0);
}

typedef struct {
    const char *path;
    SbWinCatProbe result;
} AwcProbeEntry;

typedef struct {
    const AwcProbeEntry *entries;
    size_t n;
    SbWinCatProbe fallback;
    size_t calls;
} AwcProbeCtx;

static SbWinCatProbe awc_probe_cb(const SbWinCatGuard *g, void *ctx) {
    AwcProbeCtx *pc = (AwcProbeCtx *)ctx;
    pc->calls++;
    assert(g != NULL && g->path != NULL && g->drive_index >= 0 && g->drive_index < 26);
    for (size_t i = 0u; i < pc->n; i++) {
        size_t elen = strlen(pc->entries[i].path);
        if (elen == g->path_len && memcmp(pc->entries[i].path, g->path, elen) == 0) {
            return pc->entries[i].result;
        }
    }
    return pc->fallback;
}

static void test_apps_win_core_cat_guard_paths(void) {
    assert(strcmp(SB_WIN_CAT_CACHE_MAGIC, "#SB_WIN_CAT_V5\t") == 0);

    // Local drive-rooted paths are eligible and return 0..25.
    assert(sb_win_cat_guard_drive_index_w(L"A:\\") == 0);
    assert(sb_win_cat_guard_drive_index_w(L"C:\\Apps\\Probe.exe") == 2);
    assert(sb_win_cat_guard_drive_index_w(L"c:/apps/probe.exe") == 2);
    assert(sb_win_cat_guard_drive_index_w(L"Z:\\Tools\\") == 25);
    assert(sb_win_cat_guard_drive_index_w(L"\\\\?\\C:\\Apps\\Probe.exe") == 2);
    assert(sb_win_cat_guard_drive_index_w(L"\\\\.\\d:\\tool.exe") == 3);
    assert(sb_win_cat_should_guard_lnk_target_w(L"C:\\Apps\\Probe.exe", false));

    // MSI advertised shortcuts are never guarded so missing components can still repair.
    assert(!sb_win_cat_should_guard_lnk_target_w(L"C:\\Apps\\Probe.exe", true));

    // Empty, relative, UNC, URI, shell/AUMID, and malformed extended paths are excluded.
    assert(sb_win_cat_guard_drive_index_w(NULL) == -1);
    assert(sb_win_cat_guard_drive_index_w(L"") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"C:") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"C:probe.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"apps\\probe.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"\\apps\\probe.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"1:\\probe.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"\\\\server\\share\\probe.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"\\\\?\\UNC\\server\\share\\probe.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"\\\\?\\C:/probe.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"\\\\?\\C:") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"shell:AppsFolder\\Vendor.Pkg_8wekyb3d8bbwe!App") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"https://example.com/app") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"ms-settings:display") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"steam://rungameid/440") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"file:///C:/probe.exe") == -1);
    assert(!sb_win_cat_should_guard_lnk_target_w(L"shell:AppsFolder\\Vendor.Pkg_8wekyb3d8bbwe!App", false));
    assert(!sb_win_cat_should_guard_lnk_target_w(L"\\\\server\\share\\probe.exe", false));

    // Control characters and unpaired UTF-16 surrogates are rejected; valid pairs pass.
    assert(sb_win_cat_guard_drive_index_w(L"C:\\a\tb.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"C:\\a\rb.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"C:\\a\nb.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"C:\\a\x01" L"b.exe") == -1);
    assert(sb_win_cat_guard_drive_index_w(L"C:\\a\x7f" L"b.exe") == -1);
    const wchar_t pair_ok[] = { L'C', L':', L'\\', (wchar_t)0xD83Du, (wchar_t)0xDE00u, 0 };
    const wchar_t lone_hi[] = { L'C', L':', L'\\', (wchar_t)0xD83Du, 0 };
    const wchar_t bad_hi[]  = { L'C', L':', L'\\', (wchar_t)0xD83Du, L'x', 0 };
    const wchar_t lone_lo[] = { L'C', L':', L'\\', (wchar_t)0xDE00u, 0 };
    assert(sb_win_cat_guard_drive_index_w(pair_ok) == 2);
    assert(sb_win_cat_guard_drive_index_w(lone_hi) == -1);
    assert(sb_win_cat_guard_drive_index_w(bad_hi) == -1);
    assert(sb_win_cat_guard_drive_index_w(lone_lo) == -1);

    // Overlong wide path is rejected; max-1 fits.
    wchar_t big[SB_WIN_BID_PATH_MAX + 1u];
    big[0] = L'C'; big[1] = L':'; big[2] = L'\\';
    for (size_t i = 3u; i < SB_WIN_BID_PATH_MAX; i++) big[i] = L'a';
    big[SB_WIN_BID_PATH_MAX] = 0;
    assert(sb_win_cat_guard_drive_index_w(big) == -1);
    big[SB_WIN_BID_PATH_MAX - 1u] = 0;
    assert(sb_win_cat_guard_drive_index_w(big) == 2);
}

static void test_apps_win_core_cat_guard_parse_and_validate(void) {
    SbWinCatGuard g;
    const char *ok1 = "#T\t1\tC:\\Apps\\Probe.exe";
    assert(sb_win_cat_parse_guard_line((const uint8_t *)ok1, strlen(ok1), &g));
    assert(g.expected_exists && g.drive_index == 2);
    assert(g.path_len == strlen("C:\\Apps\\Probe.exe"));
    assert(memcmp(g.path, "C:\\Apps\\Probe.exe", g.path_len) == 0);

    const char *ok0 = "#T\t0\t\\\\?\\e:\\\xE6\x97\xA5\xE6\x9C\xAC\\app.exe";
    assert(sb_win_cat_parse_guard_line((const uint8_t *)ok0, strlen(ok0), &g));
    assert(!g.expected_exists && g.drive_index == 4);

    static const char *const bad[] = {
        "",
        "#",
        "#T\t1\t",
        "#T\t1\tC:",
        "#X\t1\tC:\\a.exe",
        "#T\t2\tC:\\a.exe",
        "#T\t\tC:\\a.exe",
        "#T 1\tC:\\a.exe",
        "#T\t1\tC:\\a.exe\textra",
        "#T\t1\tC:\\a.exe\r",
        "#T\t1\tC:\\a\x7f.exe",
        "#T\t1\t\\\\server\\share\\a.exe",
        "#T\t1\t\\\\?\\UNC\\server\\share\\a.exe",
        "#T\t1\t\\\\?\\C:/a.exe",
        "#T\t1\tshell:AppsFolder\\Vendor.Pkg_1!App",
        "#T\t1\thttps://example.com",
    };
    for (size_t i = 0u; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(!sb_win_cat_parse_guard_line((const uint8_t *)bad[i], strlen(bad[i]), &g));
        assert(g.path == NULL && g.path_len == 0u && g.drive_index == -1);
    }
    const uint8_t nul_line[] = { '#', 'T', '\t', '1', '\t', 'C', ':', '\\', 'a', 0, 'b' };
    assert(!sb_win_cat_parse_guard_line(nul_line, sizeof(nul_line), &g));
    assert(!sb_win_cat_parse_guard_line(NULL, 10u, &g));
    assert(!sb_win_cat_parse_guard_line((const uint8_t *)ok1, strlen(ok1), NULL));

    // Overlong UTF-8 guard path is rejected.
    size_t u8_max = SB_WIN_BID_PATH_MAX * 4u;
    uint8_t *big_u8 = (uint8_t *)malloc(u8_max);
    assert(big_u8 != NULL);
    memset(big_u8, 'a', u8_max);
    big_u8[0] = 'C'; big_u8[1] = ':'; big_u8[2] = '\\';
    assert(sb_win_cat_guard_drive_index_u8(big_u8, u8_max) == -1);
    assert(sb_win_cat_guard_drive_index_u8(big_u8, u8_max - 1u) == 2);
    free(big_u8);

    // Validation: empty body and body without guards.
    size_t off = 99u;
    AwcProbeCtx ctx = { NULL, 0u, SB_WIN_CAT_PROBE_EXISTS, 0u };
    assert(sb_win_cat_validate_guards(NULL, 0u, awc_probe_cb, &ctx, &off) && off == 0u && ctx.calls == 0u);
    assert(!sb_win_cat_validate_guards(NULL, 1u, awc_probe_cb, &ctx, &off));
    assert(!sb_win_cat_validate_guards((const uint8_t *)"x", 1u, NULL, &ctx, &off));
    assert(!sb_win_cat_validate_guards((const uint8_t *)"x", 1u, awc_probe_cb, &ctx, NULL));

    const char *no_guards = "C:\\Keep.lnk\tc:\\keep.exe\n";
    assert(sb_win_cat_validate_guards((const uint8_t *)no_guards, strlen(no_guards), awc_probe_cb, &ctx, &off));
    assert(off == 0u && ctx.calls == 0u);

    // Matching guards (present, still-missing, and skipped remote drive) hit and strip preamble.
    const char *body =
        "#T\t1\tC:\\Apps\\Keep.exe\n"
        "#T\t0\tC:\\Apps\\Gone.exe\n"
        "#T\t1\tZ:\\Net\\Remote.exe\n"
        "C:\\Keep.lnk\tc:\\apps\\keep.exe\n";
    const AwcProbeEntry match_tbl[] = {
        { "C:\\Apps\\Keep.exe", SB_WIN_CAT_PROBE_EXISTS },
        { "C:\\Apps\\Gone.exe", SB_WIN_CAT_PROBE_MISSING },
        { "Z:\\Net\\Remote.exe", SB_WIN_CAT_PROBE_SKIP },
    };
    ctx = (AwcProbeCtx){ match_tbl, 3u, SB_WIN_CAT_PROBE_ERROR, 0u };
    assert(sb_win_cat_validate_guards((const uint8_t *)body, strlen(body), awc_probe_cb, &ctx, &off));
    assert(ctx.calls == 3u);
    assert(strcmp(body + off, "C:\\Keep.lnk\tc:\\apps\\keep.exe\n") == 0);

    // Deleted target (expected 1, now missing) invalidates and short-circuits.
    const AwcProbeEntry del_tbl[] = {
        { "C:\\Apps\\Keep.exe", SB_WIN_CAT_PROBE_MISSING },
    };
    ctx = (AwcProbeCtx){ del_tbl, 1u, SB_WIN_CAT_PROBE_EXISTS, 0u };
    assert(!sb_win_cat_validate_guards((const uint8_t *)body, strlen(body), awc_probe_cb, &ctx, &off));
    assert(ctx.calls == 1u);

    // Restored target (expected 0, now exists) invalidates and short-circuits.
    const AwcProbeEntry restore_tbl[] = {
        { "C:\\Apps\\Keep.exe", SB_WIN_CAT_PROBE_EXISTS },
        { "C:\\Apps\\Gone.exe", SB_WIN_CAT_PROBE_EXISTS },
    };
    ctx = (AwcProbeCtx){ restore_tbl, 2u, SB_WIN_CAT_PROBE_SKIP, 0u };
    assert(!sb_win_cat_validate_guards((const uint8_t *)body, strlen(body), awc_probe_cb, &ctx, &off));
    assert(ctx.calls == 2u);

    // Probe error invalidates; truncated/unknown/UNC guard lines fail without probing UNC.
    ctx = (AwcProbeCtx){ NULL, 0u, SB_WIN_CAT_PROBE_ERROR, 0u };
    assert(!sb_win_cat_validate_guards((const uint8_t *)body, strlen(body), awc_probe_cb, &ctx, &off));

    const char *trunc = "#T\t1\tC:\\Apps\\Keep.exe";
    ctx = (AwcProbeCtx){ NULL, 0u, SB_WIN_CAT_PROBE_EXISTS, 0u };
    assert(!sb_win_cat_validate_guards((const uint8_t *)trunc, strlen(trunc), awc_probe_cb, &ctx, &off));
    assert(ctx.calls == 0u);

    const char *unc = "#T\t1\t\\\\server\\share\\x.exe\nC:\\Keep.lnk\n";
    assert(!sb_win_cat_validate_guards((const uint8_t *)unc, strlen(unc), awc_probe_cb, &ctx, &off));
    assert(ctx.calls == 0u);

    const char *guards_only = "#T\t1\tC:\\\n";
    assert(sb_win_cat_validate_guards((const uint8_t *)guards_only, strlen(guards_only), awc_probe_cb, &ctx, &off));
    assert(off == strlen(guards_only) && ctx.calls == 1u);

    // Guard count cap: SB_WIN_CAT_GUARD_MAX passes, +1 fails.
    const char unit[] = "#T\t1\tC:\\\n";
    const size_t ulen = sizeof(unit) - 1u;
    size_t total = (SB_WIN_CAT_GUARD_MAX + 1u) * ulen;
    uint8_t *many = (uint8_t *)malloc(total);
    assert(many != NULL);
    for (size_t i = 0u; i <= SB_WIN_CAT_GUARD_MAX; i++) {
        memcpy(many + i * ulen, unit, ulen);
    }
    ctx = (AwcProbeCtx){ NULL, 0u, SB_WIN_CAT_PROBE_EXISTS, 0u };
    assert(sb_win_cat_validate_guards(many, SB_WIN_CAT_GUARD_MAX * ulen, awc_probe_cb, &ctx, &off));
    assert(off == SB_WIN_CAT_GUARD_MAX * ulen && ctx.calls == SB_WIN_CAT_GUARD_MAX);
    ctx.calls = 0u;
    assert(!sb_win_cat_validate_guards(many, total, awc_probe_cb, &ctx, &off));
    assert(ctx.calls == SB_WIN_CAT_GUARD_MAX);
    free(many);
}

static void test_apps_win_core_desktop_lnk_filter(void) {
    const wchar_t *win = L"C:\\Windows";

    // Accepted local .exe targets (games, portable apps, mixed case, slashes, extended prefix,
    // wt.exe, PWA proxies, Squirrel Update.exe, and sibling dirs near Windows/System32).
    static const wchar_t *const kAllow[] = {
        L"C:\\Games\\Indie\\Game.exe",
        L"D:\\Portable\\Tool\\tool.EXE",
        L"c:/Apps/My App/app.Exe",
        L"\\\\?\\C:\\Games\\Long\\Game.exe",
        L"C:\\Users\\Demo\\AppData\\Local\\Microsoft\\WindowsApps\\wt.exe",
        L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
        L"C:\\Program Files\\Google\\Chrome\\Application\\chrome_proxy.exe",
        L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge_proxy.exe",
        L"C:\\Users\\Demo\\AppData\\Local\\Discord\\Update.exe",
        L"C:\\Windows2\\System32\\CustomApp.exe",
        L"C:\\Windows\\System32Extra\\CustomApp.exe",
        L"C:\\Apps\\System32\\CustomApp.exe",
        L"C:\\Apps\\uninspired.exe",
        L"C:\\Apps\\cmdr.exe",
        L"C:\\Apps\\my-setup.exe",
        L"C:\\Apps\\a.exe",
        L"C:\\Apps\\dir.with.dots\\game.v2.exe",
    };
    for (size_t i = 0u; i < sizeof(kAllow) / sizeof(kAllow[0]); i++) {
        assert(sb_win_desktop_lnk_target_allowed_w(kAllow[i], win));
    }

    // Rejected non-local, malformed, non-.exe, script, document, folder, ADS, and traversal paths.
    static const wchar_t *const kRejectPath[] = {
        NULL, L"", L"C:", L"C:\\", L"C:app.exe", L"Apps\\app.exe", L"\\Apps\\app.exe",
        L"\\\\server\\share\\app.exe", L"\\\\?\\UNC\\server\\share\\app.exe",
        L"\\\\.\\C:\\Apps\\app.exe", L"\\\\?\\C:/Apps/app.exe",
        L"https://example.com/app.exe", L"steam://rungameid/440", L"file:///C:/Apps/app.exe",
        L"shell:AppsFolder\\Vendor.Pkg_8wekyb3d8bbwe!App",
        L"C:\\Apps\\Folder", L"C:\\Apps\\Folder\\", L"C:\\Apps\\Folder.exe\\",
        L"C:\\Apps\\.exe", L"C:\\Apps\\app.exe ", L"C:\\Apps\\app.exe.",
        L"C:\\Apps\\app.exe.txt", L"C:\\Apps\\notes.txt", L"C:\\Apps\\doc.pdf",
        L"C:\\Apps\\page.url", L"C:\\Apps\\pkg.msi", L"C:\\Apps\\app.appref-ms",
        L"C:\\Apps\\tool.msc", L"C:\\Apps\\tool.cpl", L"C:\\Apps\\lib.dll",
        L"C:\\Apps\\run.bat", L"C:\\Apps\\run.cmd", L"C:\\Apps\\run.ps1",
        L"C:\\Apps\\run.vbs", L"C:\\Apps\\run.js", L"C:\\Apps\\run.py",
        L"C:\\Apps\\run.wsf", L"C:\\Apps\\run.ahk", L"C:\\Apps\\run.sh",
        L"C:\\Apps\\note.txt:evil.exe", L"C:\\Apps\\app.exe:stream",
        L"C:\\Apps\\..\\Windows\\System32\\calc.exe",
        L"C:\\Windows\\.\\System32\\calc.exe",
        L"C:\\.\\Windows\\System32\\calc.exe",
        L"C:\\Apps\\sub\\..\\app.exe",
        L"C:\\Apps\\bad\tapp.exe",
    };
    for (size_t i = 0u; i < sizeof(kRejectPath) / sizeof(kRejectPath[0]); i++) {
        assert(!sb_win_desktop_lnk_target_allowed_w(kRejectPath[i], win));
    }

    // Rejected Windows system subdirectories (including trailing slash, mixed case, extended prefix,
    // repeated separators, and non-C: windir).
    static const wchar_t *const kRejectSys[] = {
        L"C:\\Windows\\System32\\notepad.exe",
        L"c:\\windows\\SYSTEM32\\WindowsPowerShell\\v1.0\\custom.exe",
        L"C:/Windows/SysWOW64/custom.exe",
        L"C:\\Windows\\\\SysArm32\\\\custom.exe",
        L"C:\\Windows\\Sysnative\\custom.exe",
        L"C:\\Windows\\WinSxS\\amd64_pkg\\custom.exe",
        L"C:\\Windows\\Installer\\{GUID}\\stub.exe",
        L"\\\\?\\C:\\Windows\\System32\\custom.exe",
    };
    for (size_t i = 0u; i < sizeof(kRejectSys) / sizeof(kRejectSys[0]); i++) {
        assert(!sb_win_desktop_lnk_target_allowed_w(kRejectSys[i], win));
        assert(!sb_win_desktop_lnk_target_allowed_w(kRejectSys[i], L"C:\\Windows\\"));
        assert(!sb_win_desktop_lnk_target_allowed_w(kRejectSys[i], L"\\\\?\\c:\\windows\\"));
    }
    assert(!sb_win_desktop_lnk_target_allowed_w(L"D:\\WINNT\\System32\\custom.exe", L"D:\\WINNT"));
    assert(sb_win_desktop_lnk_target_allowed_w(L"C:\\Windows\\System32\\custom.exe", L"D:\\WINNT"));
    assert(sb_win_desktop_lnk_target_allowed_w(L"C:\\Apps\\custom.exe", NULL));
    assert(sb_win_desktop_lnk_target_allowed_w(L"C:\\Apps\\custom.exe", L""));

    // Rejected shells, script hosts, system/host tools, and uninstallers even outside System32.
    static const wchar_t *const kRejectExe[] = {
        L"C:\\Tools\\cmd.exe", L"C:\\Tools\\CMD.EXE", L"C:\\Tools\\powershell.exe",
        L"C:\\Tools\\powershell_ise.exe", L"C:\\Program Files\\PowerShell\\7\\pwsh.exe",
        L"C:\\Tools\\conhost.exe", L"C:\\Tools\\openconsole.exe",
        L"C:\\Tools\\wscript.exe", L"C:\\Tools\\cscript.exe", L"C:\\Tools\\mshta.exe",
        L"C:\\Tools\\rundll32.exe", L"C:\\Tools\\regsvr32.exe", L"C:\\Tools\\msiexec.exe",
        L"C:\\Windows\\explorer.exe", L"C:\\Tools\\control.exe", L"C:\\Tools\\mmc.exe",
        L"C:\\Tools\\svchost.exe", L"C:\\Tools\\taskmgr.exe", L"C:\\Windows\\regedit.exe",
        L"C:\\Tools\\reg.exe", L"C:\\Windows\\hh.exe", L"C:\\Tools\\certutil.exe",
        L"C:\\Tools\\bitsadmin.exe", L"C:\\Tools\\schtasks.exe", L"C:\\Tools\\shutdown.exe",
        L"C:\\Tools\\dllhost.exe", L"C:\\Tools\\wmic.exe", L"C:\\Tools\\forfiles.exe",
        L"C:\\Tools\\pcalua.exe", L"C:\\Tools\\helpctr.exe", L"C:\\Tools\\iexplore.exe",
        L"C:\\Tools\\wsl.exe", L"C:\\Tools\\wslg.exe", L"C:\\Tools\\bash.exe", L"C:\\Tools\\sh.exe",
        L"C:\\Tools\\python.exe", L"C:\\Tools\\pythonw.exe", L"C:\\Tools\\py.exe",
        L"C:\\Tools\\pyw.exe", L"C:\\Tools\\node.exe", L"C:\\Tools\\bun.exe",
        L"C:\\Tools\\AutoHotkey64.exe",
        L"C:\\Games\\G\\uninstall.exe", L"C:\\Games\\G\\Uninstall_Game.exe",
        L"C:\\Games\\G\\uninstaller.exe", L"C:\\Games\\G\\unins000.exe",
        L"C:\\Games\\G\\UNINS012.EXE", L"C:\\Games\\G\\uninst.exe",
        L"C:\\Games\\G\\unwise.exe", L"C:\\Games\\G\\setup.exe",
        L"C:\\Games\\G\\install.exe", L"C:\\Games\\G\\updater.exe",
    };
    for (size_t i = 0u; i < sizeof(kRejectExe) / sizeof(kRejectExe[0]); i++) {
        assert(!sb_win_desktop_lnk_target_allowed_w(kRejectExe[i], win));
    }

    // Dedup: Start Menu / earlier entries win on bid, title, Squirrel target, or bare target;
    // a shortcut with distinct args, bid, and title (e.g. a second browser profile) is kept.
    assert(!sb_win_desktop_lnk_is_duplicate(false, false, false, false, false));
    assert(sb_win_desktop_lnk_is_duplicate(true, false, false, false, true));
    assert(sb_win_desktop_lnk_is_duplicate(false, true, false, false, true));
    assert(sb_win_desktop_lnk_is_duplicate(false, false, true, false, false));
    assert(!sb_win_desktop_lnk_is_duplicate(false, false, true, false, true));
    assert(sb_win_desktop_lnk_is_duplicate(false, false, false, true, true));
    assert(sb_win_desktop_lnk_is_duplicate(false, true, true, false, true));
}

static void run_apps_win_core_tests(void) {
    test_apps_win_core_parse_aumid();
    test_apps_win_core_parse_appexeclink_v3();
    test_apps_win_core_alias_name_and_ranking();
    test_apps_win_core_normalize_workdir();
    test_apps_win_core_compute_bid();
    test_apps_win_core_cat_guard_paths();
    test_apps_win_core_cat_guard_parse_and_validate();
    test_apps_win_core_desktop_lnk_filter();
}

#ifndef SB_APPS_WIN_CORE_TEST_EMBED
int main(void) {
    run_apps_win_core_tests();
    printf("apps_win_core_test: ok\n");
    return 0;
}
#endif
