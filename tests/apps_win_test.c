// Standalone headless C23 unit tests for apps_win.c and watch_win.c.
// Zero visible windows, zero app launches, zero registry writes, zero real process kills.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define SB_APPS_WIN_CORE_TEST_EMBED
#include "apps_win_core_test.c"

// Stubs for libs/ui/win/shell_win.c and libs/switchblade_host/win/icons_win.c.
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b;
    return 1u;
}

static size_t g_icon_evict_calls = 0u;
static size_t g_icon_evict_all_calls = 0u;
static char   g_icon_evict_last[1024] = {0};
static size_t g_thumb_evict_calls = 0u;
static size_t g_thumb_evict_all_calls = 0u;
static char   g_thumb_evict_last[1024] = {0};

static void reset_evict_log(void) {
    g_icon_evict_calls = 0u;
    g_icon_evict_all_calls = 0u;
    g_icon_evict_last[0] = 0;
    g_thumb_evict_calls = 0u;
    g_thumb_evict_all_calls = 0u;
    g_thumb_evict_last[0] = 0;
}

uint64_t blood_ui_evict_icon(uint64_t host, const uint8_t *key, uint64_t key_len) {
    (void)host;
    if (!key || key_len == 0u) {
        g_icon_evict_all_calls++;
    } else {
        g_icon_evict_calls++;
        size_t n = key_len < sizeof(g_icon_evict_last) - 1u ? (size_t)key_len : sizeof(g_icon_evict_last) - 1u;
        memcpy(g_icon_evict_last, key, n);
        g_icon_evict_last[n] = 0;
    }
    return 1u;
}

uint64_t switchblade_mac_evict_thumb(uint64_t host, const uint8_t *path, uint64_t path_len) {
    (void)host;
    if (!path || path_len == 0u) {
        g_thumb_evict_all_calls++;
    } else {
        g_thumb_evict_calls++;
        size_t n = path_len < sizeof(g_thumb_evict_last) - 1u ? (size_t)path_len : sizeof(g_thumb_evict_last) - 1u;
        memcpy(g_thumb_evict_last, path, n);
        g_thumb_evict_last[n] = 0;
    }
    return 1u;
}

// Public ABI symbols under test.
extern uint64_t switchblade_mac_scan_apps(const uint8_t *cache_path, uint64_t cache_len, uint8_t *buf, uint64_t cap);
extern uint64_t switchblade_mac_running_apps(uint8_t *buf, uint64_t cap);
extern uint64_t switchblade_mac_open_url(const uint8_t *url, uint64_t url_len);
extern uint64_t switchblade_mac_open_app_url(const uint8_t *path, uint64_t path_len);
extern uint64_t switchblade_mac_open_file_with(const uint8_t *file_path, uint64_t file_len, const uint8_t *app_path, uint64_t app_len);
extern int64_t  switchblade_mac_app_lifecycle(const uint8_t *path_or_bid, uint64_t len, uint64_t op);
extern uint64_t switchblade_mac_kill_process(uint64_t host, uint64_t pid, uint64_t force);
extern uint64_t switchblade_mac_watch_start(uint64_t host, const uint8_t *home, uint64_t home_len,
                                            const uint8_t *custom_root, uint64_t root_len,
                                            const uint8_t *cache_path, uint64_t cache_len);
extern uint64_t switchblade_mac_watch_stop(uint64_t host);
extern uint64_t switchblade_mac_watch_drain_files(uint64_t host, uint8_t *buf, uint64_t cap);

// apps_win.c test hooks.
extern bool     sb_apps_win_test_scheme_denied(const wchar_t *url);
extern void     sb_apps_win_test_normalize_slashes(wchar_t *p);
extern bool     sb_apps_win_test_link_is_junk(const wchar_t *lnk, const wchar_t *target, const wchar_t *args);
extern bool     sb_apps_win_test_squirrel_extract(const wchar_t *args, wchar_t *out, size_t cap);
extern bool     sb_apps_win_test_squirrel_resolve(const wchar_t *update_exe, const wchar_t *proc_exe, wchar_t *out, size_t cap);
extern void     sb_apps_win_test_compute_bid(const wchar_t *target, const wchar_t *args, const wchar_t *workdir, const wchar_t *aumid, wchar_t *out, size_t cap);
extern bool     sb_apps_win_test_is_game_url(const wchar_t *url);
extern bool     sb_apps_win_test_is_crisp_alt(const wchar_t *s, const wchar_t *title);
extern bool     sb_apps_win_test_is_generic_host(const wchar_t *exe);
extern const wchar_t *sb_apps_win_test_match_sys_tool_title(const wchar_t *target, const wchar_t *args, const wchar_t *aumid);
extern bool     sb_apps_win_test_is_protected_proc(const wchar_t *exe);
extern bool     sb_apps_win_test_is_runas_allowed(const wchar_t *path);
extern bool     sb_apps_win_test_resolve_appsfolder_alias(const wchar_t *win_apps_dir, const wchar_t *target, wchar_t *out, size_t cap);
extern bool     sb_apps_win_test_split_uninstall_cmd(const wchar_t *cmd, wchar_t *exe, size_t ecap, wchar_t *params, size_t pcap);
extern bool     sb_apps_win_test_cat_cache_write(const wchar_t *cpath, uint64_t fp,
                                                 const wchar_t *guard_target, bool guard_is_msi,
                                                 bool guard_exists, const char *body_tsv);
extern bool     sb_apps_win_test_cat_cache_read(const wchar_t *cpath, uint64_t want_fp,
                                                char *out, size_t out_cap, size_t *out_len);
extern uint32_t sb_apps_win_test_cpu_delta(DWORD pid, uint64_t cur100, uint64_t wall100);
extern size_t   sb_apps_win_test_cpu_count(void);
extern void     sb_apps_win_test_hidden_add(HWND h);
extern bool     sb_apps_win_test_hidden_has(HWND h);
extern bool     sb_apps_win_test_hidden_remove(HWND h);
extern void     sb_apps_win_test_hidden_clear_mem(void);
extern size_t   sb_apps_win_test_hidden_count(void);
extern int      sb_apps_win_test_close_hwnd(HWND h);
extern int      sb_apps_win_test_unhide_show_cmd(void);
extern bool     sb_apps_win_test_assoc_key(const wchar_t *file, wchar_t *out, size_t cap, bool *is_dir);
extern bool     sb_apps_win_test_resolve_app_paths_exe(const wchar_t *raw, wchar_t *out, size_t cap);
typedef bool (*SbTestProcQueryFn)(DWORD pid, wchar_t *exe, size_t exe_cap,
                                  wchar_t *aumid, size_t aumid_cap, void *ctx);
extern long     sb_apps_win_test_proc_snapshot_calls(void);
extern bool     sb_apps_win_test_query_proc_image(DWORD pid, wchar_t *exe, size_t exe_cap,
                                                  wchar_t *aumid, size_t aumid_cap);
extern size_t   sb_apps_win_test_running_from_pids(const DWORD *pids, size_t npids,
                                                   const DWORD *cab_pids, size_t ncab,
                                                   SbTestProcQueryFn query, void *ctx,
                                                   wchar_t *out_tsv, size_t out_cap);

// watch_win.c test hooks.
extern size_t ww_test_apps_tsv_cap(void);
extern bool   ww_test_excluded_dir(const char *s);
extern bool   ww_test_rel_allowed(const char *rel, bool is_dir);
extern bool   ww_test_is_link_reparse_tag(DWORD tag);
extern bool   ww_test_paths_equal_ci(const wchar_t *a, const wchar_t *b);
extern bool   ww_test_format_profile_child_u8(const wchar_t *profile, const char *profile_u8,
                                              const wchar_t *child, char *out, size_t cap);
extern void   ww_test_mark_overflow(int kind, bool *apps_dirty, bool *files_dirty, bool *files_full);
extern void   ww_test_evict_drained_file_icons(uint64_t host, const uint8_t *buf, size_t len);
extern bool   ww_test_profile_child_entry(const wchar_t *profile, const char *profile_u8,
                                          const wchar_t *child_name, int *out_added, bool *out_recursive);
extern bool   ww_test_path_matches_disk_case(const wchar_t *wpath, size_t segs);
extern int    ww_test_max_roots(void);
extern int    ww_test_max_custom_roots(void);

static LRESULT CALLBACK ignore_close_wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) return 0;
    return DefWindowProcW(h, m, w, l);
}

static void touch_file(const wchar_t *path) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(h != INVALID_HANDLE_VALUE);
    CloseHandle(h);
}

static void check_norm(const wchar_t *in, const wchar_t *want) {
    wchar_t buf[512];
    wcscpy(buf, in);
    sb_apps_win_test_normalize_slashes(buf);
    assert(wcscmp(buf, want) == 0);
}

static void test_normalize_slashes(void) {
    check_norm(L"C:\\/Users//demo/docs\\file.txt", L"C:\\Users\\demo\\docs\\file.txt");
    check_norm(L"C:/Windows/System32/notepad.exe", L"C:\\Windows\\System32\\notepad.exe");
    check_norm(L"C:\\/", L"C:\\");
    check_norm(L"\\\\server\\share/dir//file.txt", L"\\\\server\\share\\dir\\file.txt");
    check_norm(L"//server/share/dir/file.txt", L"\\\\server\\share\\dir\\file.txt");
    check_norm(L"\\\\?\\C:\\/Users/demo//a.txt", L"\\\\?\\C:\\Users\\demo\\a.txt");
    check_norm(L"\\\\?\\UNC\\server/share\\a.txt", L"\\\\?\\UNC\\server\\share\\a.txt");
    check_norm(L"https://example.com/a/b", L"https://example.com/a/b");
    check_norm(L"http://127.0.0.1:8080/x", L"http://127.0.0.1:8080/x");
    check_norm(L"ms-settings:display", L"ms-settings:display");
    check_norm(L"shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App",
               L"shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App");
    check_norm(L"steam://rungameid/570", L"steam://rungameid/570");
    check_norm(L"switchblade-runas:C:/Windows/System32/cmd.exe", L"switchblade-runas:C:/Windows/System32/cmd.exe");
}

static void test_junk_and_squirrel(const wchar_t *tmp) {
    // Squirrel shortcuts must be kept; bare Update.exe must be dropped.
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Discord.lnk", L"C:\\App\\Update.exe", L"--processStart Discord.exe"));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Slack.lnk", L"C:\\App\\Update.exe", L"--processStartAndWait=\"slack.exe\""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Discord.lnk", L"C:\\App\\Update.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Discord.lnk", L"C:\\App\\Update.exe", L"--checkForUpdate"));

    // msiexec.exe dropped only for /x or /uninstall.
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo.lnk", L"C:\\Windows\\System32\\msiexec.exe", L"/x {11111111-1111-1111-1111-111111111111}"));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo.lnk", L"C:\\Windows\\System32\\msiexec.exe", L"/X{11111111-1111-1111-1111-111111111111}"));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo.lnk", L"C:\\Windows\\System32\\msiexec.exe", L"/uninstall foo.msi"));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo.lnk", L"C:\\Windows\\System32\\msiexec.exe", L"/i foo.msi"));

    // Word-boundary name checks: keep SupportAssist / Helper, drop real junk.
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\SupportAssist.lnk", L"C:\\App\\sa.exe", L""));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Driver Helper.lnk", L"C:\\App\\dh.exe", L""));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\ManualMap.lnk", L"C:\\App\\mm.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Uninstall Foo.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\README.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Release Notes.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Documentation.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\License.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Website.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Check for Updates.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\User Manual.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Help.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Repair Foo.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Updater.lnk", L"C:\\App\\foo.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Guide.lnk", L"C:\\App\\guide.chm", L""));
    // #1161: keep "Updater" shortcuts that run a script or shell/script host with args;
    // keep hiding vendor updaters, bare hosts, and all other junk names.
    const wchar_t *ps = L"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
    const wchar_t *ps_args = L"-NoProfile -File C:\\Scripts\\update.ps1";
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\My Tool Updater.lnk", ps, ps_args));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\My Tool Updater.lnk", L"C:\\Program Files\\PowerShell\\7\\pwsh.exe", L"-File C:\\Scripts\\update.ps1"));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\My Tool Updater.lnk", L"C:\\Windows\\System32\\cmd.exe", L"/c C:\\Scripts\\update.cmd"));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\My Tool Updater.lnk", L"C:\\Scripts\\update.ps1", L""));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\My Tool Updater.lnk", L"C:\\Scripts\\update.bat", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\My Tool Updater.lnk", ps, L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\My Tool Updater.lnk", ps, L"   \t\r\n  "));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\My Tool Updater.lnk", ps, NULL));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Updater.lnk", L"C:\\App\\foo.exe", L"--check"));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Updater.lnk", L"C:\\App\\updater.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Updater.lnk", L"C:\\App\\Update.exe", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Updater.lnk", L"", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Updater.lnk", L"https://example.com/update.ps1", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Uninstall My Tool Updater.lnk", ps, ps_args));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Check for Updates.lnk", ps, ps_args));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\My Tool Help.lnk", ps, ps_args));
    // #804: keep web apps whose title is or ends with "Docs" while still dropping doc-file targets.
    const wchar_t *proxy = L"C:\\Program Files\\Google\\Chrome\\Application\\chrome_proxy.exe";
    const wchar_t *pwa_args = L"--profile-directory=Default --app-id=example";
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Docs.lnk", proxy, pwa_args));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Google Docs.lnk", proxy, pwa_args));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Sheets.lnk", proxy, pwa_args));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Google Sheets.lnk", proxy, pwa_args));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Slides.lnk", proxy, pwa_args));
    assert(!sb_apps_win_test_link_is_junk(L"C:\\SM\\Google Slides.lnk", proxy, pwa_args));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Docs.lnk", L"C:\\App\\docs.html", L""));
    assert(sb_apps_win_test_link_is_junk(L"C:\\SM\\Foo Docs.lnk", L"C:\\App\\docs.chm", L""));

    // Squirrel extraction and traversal rejection.
    wchar_t exe[256];
    assert(sb_apps_win_test_squirrel_extract(L"--processStart Discord.exe --process-start-args=--start-minimized", exe, 256));
    assert(wcscmp(exe, L"Discord.exe") == 0);
    assert(sb_apps_win_test_squirrel_extract(L"--processStartAndWait \"My App.exe\"", exe, 256));
    assert(wcscmp(exe, L"My App.exe") == 0);
    assert(!sb_apps_win_test_squirrel_extract(L"--processStart ..\\evil.exe", exe, 256));
    assert(!sb_apps_win_test_squirrel_extract(L"--processStart C:\\evil.exe", exe, 256));

    // Squirrel version resolution: app-1.0.10 must beat app-1.0.9.
    wchar_t sq[MAX_PATH], d2[MAX_PATH], d9[MAX_PATH], d10[MAX_PATH], upd[MAX_PATH], f[MAX_PATH], want[MAX_PATH], got[MAX_PATH];
    swprintf(sq, MAX_PATH, L"%ls\\sq", tmp);
    swprintf(d2, MAX_PATH, L"%ls\\app-1.0.2", sq);
    swprintf(d9, MAX_PATH, L"%ls\\app-1.0.9", sq);
    swprintf(d10, MAX_PATH, L"%ls\\app-1.0.10", sq);
    swprintf(upd, MAX_PATH, L"%ls\\Update.exe", sq);
    assert(CreateDirectoryW(sq, NULL));
    assert(CreateDirectoryW(d2, NULL));
    assert(CreateDirectoryW(d9, NULL));
    assert(CreateDirectoryW(d10, NULL));
    touch_file(upd);
    swprintf(f, MAX_PATH, L"%ls\\Demo.exe", d2); touch_file(f);
    swprintf(f, MAX_PATH, L"%ls\\Demo.exe", d9); touch_file(f);
    swprintf(want, MAX_PATH, L"%ls\\Demo.exe", d10); touch_file(want);
    assert(sb_apps_win_test_squirrel_resolve(upd, L"Demo.exe", got, MAX_PATH));
    assert(_wcsicmp(got, want) == 0);

    // Cleanup Squirrel fixture.
    DeleteFileW(want);
    swprintf(f, MAX_PATH, L"%ls\\Demo.exe", d9); DeleteFileW(f);
    swprintf(f, MAX_PATH, L"%ls\\Demo.exe", d2); DeleteFileW(f);
    DeleteFileW(upd);
    RemoveDirectoryW(d10);
    RemoveDirectoryW(d9);
    RemoveDirectoryW(d2);
    RemoveDirectoryW(sq);
}

static void test_bid_urls_alts_hosts(void) {
    wchar_t bid[512];
    sb_apps_win_test_compute_bid(L"C:\\Chrome\\chrome_proxy.exe", L"--app-id=AAA", L"", L"Chrome._crx_AAA", bid, 512);
    assert(wcscmp(bid, L"chrome._crx_aaa") == 0);

    sb_apps_win_test_compute_bid(L"C:\\Chrome\\chrome_proxy.exe", L"  --app-id=AAA  ", L"", L"", bid, 512);
    assert(wcscmp(bid, L"c:\\chrome\\chrome_proxy.exe|--app-id=aaa") == 0);

    wchar_t bid2[512];
    sb_apps_win_test_compute_bid(L"C:\\Chrome\\chrome_proxy.exe", L"--app-id=BBB", L"", L"", bid2, 512);
    assert(wcscmp(bid, bid2) != 0);

    sb_apps_win_test_compute_bid(L"C:\\Windows\\Notepad.exe", L"   ", L"C:\\Windows\\", L"", bid, 512);
    assert(wcscmp(bid, L"c:\\windows\\notepad.exe") == 0);

    sb_apps_win_test_compute_bid(L"C:\\Windows\\System32\\cmd.exe", L"/d /k cd", L"C:\\Work\\One", L"", bid, 512);
    sb_apps_win_test_compute_bid(L"C:\\Windows\\System32\\cmd.exe", L"/d /k cd", L"C:\\Work\\Two", L"", bid2, 512);
    assert(wcscmp(bid, bid2) != 0);

    // Game .url allowlist.
    assert(sb_apps_win_test_is_game_url(L"steam://rungameid/730"));
    assert(sb_apps_win_test_is_game_url(L"com.epicgames.launcher://apps/Foo?action=launch"));
    assert(sb_apps_win_test_is_game_url(L"uplay://launch/123/0"));
    assert(sb_apps_win_test_is_game_url(L"goggalaxy://openGameView/123"));
    assert(sb_apps_win_test_is_game_url(L"battlenet://Pro"));
    assert(sb_apps_win_test_is_game_url(L"origin://launchgame/123"));
    assert(sb_apps_win_test_is_game_url(L"origin2://game/launch?offerIds=123"));
    assert(!sb_apps_win_test_is_game_url(L"https://store.steampowered.com/"));
    assert(!sb_apps_win_test_is_game_url(L"http://example.com/"));
    assert(!sb_apps_win_test_is_game_url(L"steam://"));
    assert(!sb_apps_win_test_is_game_url(L"file:///C:/a.exe"));

    // Crisp alt filtering (prevents .lnk/version sentences from outranking Display Settings).
    assert(!sb_apps_win_test_is_crisp_alt(L"Displays files and folders on your computer", L"File Explorer"));
    assert(!sb_apps_win_test_is_crisp_alt(L"Displays a keyboard on screen", L"On-Screen Keyboard"));
    assert(!sb_apps_win_test_is_crisp_alt(L"Microsoft\x00AE Windows\x00AE Operating System", L"Notepad"));
    assert(!sb_apps_win_test_is_crisp_alt(L"Some tool.", L"Tool"));
    assert(!sb_apps_win_test_is_crisp_alt(L"Notepad", L"Notepad"));
    assert(sb_apps_win_test_is_crisp_alt(L"regedit", L"Registry Editor"));
    assert(sb_apps_win_test_is_crisp_alt(L"Visual Studio Code", L"Code"));

    // Generic host executables.
    assert(sb_apps_win_test_is_generic_host(L"C:\\Windows\\explorer.exe"));
    assert(sb_apps_win_test_is_generic_host(L"C:\\Windows\\System32\\cmd.exe"));
    assert(sb_apps_win_test_is_generic_host(L"C:\\Windows\\System32\\rundll32.exe"));
    assert(sb_apps_win_test_is_generic_host(L"C:\\Windows\\System32\\mmc.exe"));
    assert(sb_apps_win_test_is_generic_host(L"powershell.exe"));
    assert(!sb_apps_win_test_is_generic_host(L"C:\\Windows\\System32\\notepad.exe"));

    // System tool matching: parameterized control.exe (Windows Tools / Administrative Tools.lnk)
    // must NOT inherit Control Panel's alts/keywords, while bare control.exe and the virtual-PIDL
    // Control Panel.lnk AUMID must match Control Panel, and .msc /s shortcuts still match.
    assert(sb_apps_win_test_match_sys_tool_title(L"C:\\Windows\\System32\\control.exe", L"/name Microsoft.AdministrativeTools", L"Microsoft.Windows.AdministrativeTools") == NULL);
    assert(sb_apps_win_test_match_sys_tool_title(L"C:\\Windows\\System32\\control.exe", L"admintools", L"") == NULL);
    const wchar_t *cpl1 = sb_apps_win_test_match_sys_tool_title(L"C:\\Windows\\System32\\control.exe", L"", L"");
    assert(cpl1 && wcscmp(cpl1, L"Control Panel") == 0);
    const wchar_t *cpl2 = sb_apps_win_test_match_sys_tool_title(L"C:\\SM\\Control Panel.lnk", L"", L"Microsoft.Windows.ControlPanel");
    assert(cpl2 && wcscmp(cpl2, L"Control Panel") == 0);
    const wchar_t *cm = sb_apps_win_test_match_sys_tool_title(L"C:\\Windows\\System32\\compmgmt.msc", L"/s", L"");
    assert(cm && wcscmp(cm, L"Computer Management") == 0);
}

static void test_lifecycle_denylist_and_runas(void) {
    static const wchar_t *protected_names[] = {
        L"explorer.exe", L"dwm.exe", L"csrss.exe", L"winlogon.exe", L"wininit.exe",
        L"services.exe", L"lsass.exe", L"smss.exe", L"sihost.exe", L"ctfmon.exe",
        L"taskhostw.exe", L"ApplicationFrameHost.exe", L"StartMenuExperienceHost.exe",
        L"ShellExperienceHost.exe", L"SearchHost.exe", L"TextInputHost.exe",
        L"LockApp.exe", L"RuntimeBroker.exe", L"fontdrvhost.exe", L"conhost.exe",
    };
    for (size_t i = 0; i < sizeof(protected_names) / sizeof(protected_names[0]); i++) {
        assert(sb_apps_win_test_is_protected_proc(protected_names[i]));
    }
    assert(sb_apps_win_test_is_protected_proc(L"C:\\Windows\\EXPLORER.EXE"));
    assert(sb_apps_win_test_is_protected_proc(L"csrss"));
    assert(!sb_apps_win_test_is_protected_proc(L"notepad.exe"));

    // FORCE_QUIT (2) and TRACK_FORCE_QUIT (7) must never touch explorer.exe or system processes.
    const char *exp = "C:\\Windows\\explorer.exe";
    const char *csrss = "C:\\Windows\\System32\\csrss.exe";
    const char *dwm = "C:\\Windows\\System32\\dwm.exe";
    assert(switchblade_mac_app_lifecycle((const uint8_t *)exp, strlen(exp), 2u) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)exp, strlen(exp), 7u) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)exp, strlen(exp), 3u) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)csrss, strlen(csrss), 1u) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)csrss, strlen(csrss), 2u) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)dwm, strlen(dwm), 1u) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)dwm, strlen(dwm), 2u) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)"csrss", 5u, 2u) == 0);
    assert(switchblade_mac_kill_process(0u, (uint64_t)GetCurrentProcessId(), 1u) == 0u);
    assert(switchblade_mac_kill_process(0u, 4u, 1u) == 0u);

    // Self executable path must also be refused.
    char self_u8[MAX_PATH * 3] = {0};
    wchar_t self_w[MAX_PATH] = {0};
    DWORD sn = GetModuleFileNameW(NULL, self_w, MAX_PATH);
    assert(sn > 0u && sn < MAX_PATH);
    int un = WideCharToMultiByte(CP_UTF8, 0, self_w, (int)sn, self_u8, (int)sizeof(self_u8) - 1, NULL, NULL);
    assert(un > 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)self_u8, (uint64_t)un, 2u) == 0);

    // runas gating: never allowed from open_url; only local drive-abs .exe/.lnk/.msc/.cpl in open_app_url.
    assert(sb_apps_win_test_scheme_denied(L"switchblade-runas:C:\\Windows\\System32\\cmd.exe"));
    assert(sb_apps_win_test_scheme_denied(L"switchblade:reveal"));
    const char *bad_runas = "switchblade-runas:C:\\Windows\\System32\\cmd.exe";
    assert(switchblade_mac_open_url((const uint8_t *)bad_runas, strlen(bad_runas)) == 0u);
    assert(sb_apps_win_test_is_runas_allowed(L"C:\\Windows\\System32\\notepad.exe"));
    assert(sb_apps_win_test_is_runas_allowed(L"C:\\Windows\\System32\\devmgmt.msc"));
    assert(!sb_apps_win_test_is_runas_allowed(L"\\\\server\\share\\evil.exe"));
    assert(!sb_apps_win_test_is_runas_allowed(L"notepad.exe"));
    assert(!sb_apps_win_test_is_runas_allowed(L"C:\\Windows\\System32"));
    assert(!sb_apps_win_test_is_runas_allowed(L"C:\\Windows\\win.ini"));
    assert(!sb_apps_win_test_is_runas_allowed(L"C:\\Windows\\win.ini:evil.exe"));
    assert(!sb_apps_win_test_is_runas_allowed(L"C:\\Windows\\System32\\notepad.exe:stream.exe"));
    assert(!sb_apps_win_test_is_runas_allowed(L"C:\\Windows\\System32\\definitely_missing_sb.exe"));
    assert(!sb_apps_win_test_is_runas_allowed(L"shell:AppsFolder\\Microsoft.WindowsTerminal_8wekyb3d8bbwe!App"));

    // Packaged runas is never allowed from open_url, and missing/malformed AUMIDs fail closed
    // without launching anything unelevated.
    const char *pkg_runas = "switchblade-runas:shell:AppsFolder\\Microsoft.WindowsTerminal_8wekyb3d8bbwe!App";
    assert(switchblade_mac_open_url((const uint8_t *)pkg_runas, strlen(pkg_runas)) == 0u);
    const char *missing_pkg_runas = "switchblade-runas:shell:AppsFolder\\Switchblade.Missing_0000000000000!App";
    assert(switchblade_mac_open_app_url((const uint8_t *)missing_pkg_runas, strlen(missing_pkg_runas)) == 0u);
    const char *trav_pkg_runas = "switchblade-runas:shell:AppsFolder\\..\\..\\Windows\\System32\\cmd.exe";
    assert(switchblade_mac_open_app_url((const uint8_t *)trav_pkg_runas, strlen(trav_pkg_runas)) == 0u);
    const char *clsid_runas = "switchblade-runas:shell:::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
    assert(switchblade_mac_open_app_url((const uint8_t *)clsid_runas, strlen(clsid_runas)) == 0u);

    // reveal_file rejects shell:AppsFolder\... cleanly without opening Explorer.
    const char *aumid = "shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App";
    const char *rev = "switchblade:reveal";
    assert(switchblade_mac_open_file_with((const uint8_t *)aumid, strlen(aumid),
                                          (const uint8_t *)rev, strlen(rev)) == 0u);
}

static void test_uninstall_split(const wchar_t *tmp) {
    // Plant a decoy "Program.exe" next to "Program Files\My App\uninstall.exe".
    wchar_t decoy[MAX_PATH], pf[MAX_PATH], app[MAX_PATH], uninst[MAX_PATH];
    swprintf(decoy, MAX_PATH, L"%ls\\Program.exe", tmp);
    swprintf(pf, MAX_PATH, L"%ls\\Program Files", tmp);
    swprintf(app, MAX_PATH, L"%ls\\My App", pf);
    swprintf(uninst, MAX_PATH, L"%ls\\uninstall.exe", app);
    touch_file(decoy);
    assert(CreateDirectoryW(pf, NULL));
    assert(CreateDirectoryW(app, NULL));
    touch_file(uninst);

    wchar_t cmd[1024], exe[MAX_PATH], params[512];
    swprintf(cmd, 1024, L"%ls /S --flag", uninst);
    assert(sb_apps_win_test_split_uninstall_cmd(cmd, exe, MAX_PATH, params, 512));
    assert(_wcsicmp(exe, uninst) == 0);
    assert(wcscmp(params, L"/S --flag") == 0);

    // Quoted path.
    swprintf(cmd, 1024, L"\"%ls\" /quiet", uninst);
    assert(sb_apps_win_test_split_uninstall_cmd(cmd, exe, MAX_PATH, params, 512));
    assert(_wcsicmp(exe, uninst) == 0);
    assert(wcscmp(params, L"/quiet") == 0);

    // Missing unquoted target must NOT fall back to the decoy Program.exe.
    swprintf(cmd, 1024, L"%ls\\Program Files\\Missing\\uninstall.exe /S", tmp);
    assert(!sb_apps_win_test_split_uninstall_cmd(cmd, exe, MAX_PATH, params, 512));

    // Bare system binary resolves into System32.
    assert(sb_apps_win_test_split_uninstall_cmd(L"MsiExec.exe /X{1234}", exe, MAX_PATH, params, 512));
    assert(_wcsicmp(exe, L"C:\\Windows\\System32\\MsiExec.exe") == 0);
    assert(wcscmp(params, L"/X{1234}") == 0);

    // Relative / non-system bare binary is rejected.
    assert(!sb_apps_win_test_split_uninstall_cmd(L"definitely_not_a_sys_binary_sb.exe /S", exe, MAX_PATH, params, 512));

    DeleteFileW(uninst);
    RemoveDirectoryW(app);
    RemoveDirectoryW(pf);
    DeleteFileW(decoy);
}

static void test_cpu_delta_and_hidden_and_assoc(const wchar_t *tmp) {
    size_t before = sb_apps_win_test_cpu_count();
    DWORD pid = 0x7ffffff1u;
    assert(sb_apps_win_test_cpu_delta(pid, 1000000ull, 10000000ull) == 0u);
    assert(sb_apps_win_test_cpu_count() == before + 1u);
    // +500 ms CPU over +1000 ms wall = 50.0% (500 x10).
    assert(sb_apps_win_test_cpu_delta(pid, 6000000ull, 20000000ull) == 500u);
    assert(sb_apps_win_test_cpu_count() == before + 1u);
    // +0 ms CPU over +1000 ms wall = 0.0% (proves in-place update of previous sample).
    assert(sb_apps_win_test_cpu_delta(pid, 6000000ull, 30000000ull) == 0u);
    assert(sb_apps_win_test_cpu_count() == before + 1u);

    // Hidden HWND tracking with an invisible message-only window.
    HWND msg = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    assert(msg != NULL);
    assert(!sb_apps_win_test_hidden_has(msg));
    assert(!sb_apps_win_test_hidden_remove(msg));
    sb_apps_win_test_hidden_add(msg);
    sb_apps_win_test_hidden_add(msg);
    assert(sb_apps_win_test_hidden_has(msg));
    assert(sb_apps_win_test_hidden_remove(msg));
    assert(!sb_apps_win_test_hidden_has(msg));

    // #1050: the window property tag survives losing the in-memory list (update or crash),
    // while untagged windows stay untracked.
    HWND other = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    assert(other != NULL);
    sb_apps_win_test_hidden_add(msg);
    sb_apps_win_test_hidden_clear_mem();
    assert(sb_apps_win_test_hidden_has(msg));
    assert(!sb_apps_win_test_hidden_has(other));
    assert(sb_apps_win_test_hidden_remove(msg));
    assert(!sb_apps_win_test_hidden_has(msg));
    assert(!sb_apps_win_test_hidden_remove(msg));
    DestroyWindow(other);
    DestroyWindow(msg);

    // #1049: unhide must preserve maximized/minimized state without activating.
    assert(sb_apps_win_test_unhide_show_cmd() == SW_SHOWNA);

    // #1335: posting WM_CLOSE to a hidden app window keeps it tracked if the app cancels
    // (ignores WM_CLOSE), so Unhide and a second graceful Quit still find it; once destroyed,
    // it is pruned from the hidden list.
    {
        WNDCLASSW wc = { 0 };
        wc.lpfnWndProc = ignore_close_wndproc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = L"SbTestIgnoreClose";
        assert(RegisterClassW(&wc) != 0);
        HWND ed = CreateWindowExW(0, wc.lpszClassName, L"Unsaved", WS_OVERLAPPEDWINDOW,
                                  0, 0, 100, 100, NULL, NULL, wc.hInstance, NULL);
        assert(ed != NULL);
        assert(!IsWindowVisible(ed));
        sb_apps_win_test_hidden_add(ed);
        assert(sb_apps_win_test_close_hwnd(ed) == 1);
        MSG m;
        while (PeekMessageW(&m, ed, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        assert(IsWindow(ed));
        assert(sb_apps_win_test_hidden_has(ed));
        assert(sb_apps_win_test_close_hwnd(ed) == 1);
        while (PeekMessageW(&m, ed, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        assert(sb_apps_win_test_hidden_has(ed));
        DestroyWindow(ed);
        assert(!sb_apps_win_test_hidden_has(ed));
        assert(sb_apps_win_test_hidden_count() == 0u);
        (void)UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }

    // #1329 & #1330: NTFS case-only rename check and raised watch-root limits.
    {
        assert(ww_test_max_custom_roots() >= 65);
        assert(ww_test_max_roots() >= 128);
        wchar_t lo[MAX_PATH], hi[MAX_PATH];
        swprintf(lo, MAX_PATH, L"%ls\\readme.md", tmp);
        swprintf(hi, MAX_PATH, L"%ls\\README.md", tmp);
        touch_file(lo);
        assert(ww_test_path_matches_disk_case(lo, 1u));
        assert(MoveFileW(lo, hi));
        assert(!ww_test_path_matches_disk_case(lo, 1u));
        assert(ww_test_path_matches_disk_case(hi, 1u));
        DeleteFileW(hi);
    }

    // Association keys: directory, dotfile, extensionless, normal extension.
    wchar_t key[64];
    bool is_dir = false;
    assert(sb_apps_win_test_assoc_key(tmp, key, 64, &is_dir) && is_dir && wcscmp(key, L"Folder") == 0);
    wchar_t f[MAX_PATH];
    swprintf(f, MAX_PATH, L"%ls\\.gitignore", tmp);
    touch_file(f);
    assert(sb_apps_win_test_assoc_key(f, key, 64, &is_dir) && !is_dir && wcscmp(key, L".") == 0);
    DeleteFileW(f);
    swprintf(f, MAX_PATH, L"%ls\\Makefile", tmp);
    touch_file(f);
    assert(sb_apps_win_test_assoc_key(f, key, 64, &is_dir) && !is_dir && wcscmp(key, L".") == 0);
    DeleteFileW(f);
    swprintf(f, MAX_PATH, L"%ls\\notes.txt", tmp);
    touch_file(f);
    assert(sb_apps_win_test_assoc_key(f, key, 64, &is_dir) && !is_dir && wcscmp(key, L".txt") == 0);
    DeleteFileW(f);
}

static void test_cat_cache_target_guards(const wchar_t *tmp) {
    wchar_t cpath[MAX_PATH], probe[MAX_PATH];
    swprintf(cpath, MAX_PATH, L"%ls\\guard-catalog.tsv", tmp);
    swprintf(probe, MAX_PATH, L"%ls\\probe.exe", tmp);
    const uint64_t fp = 0x0123456789abcdefull;
    const char *row_both =
        "C:\\Temp\\Probe.lnk\tc:\\temp\\probe.exe\tC:\\Temp\tc:\\temp\\probe.exe\tProbe\t\t\t3\t1\t0\t123\n"
        "C:\\Temp\\Keep.lnk\tc:\\temp\\keep.exe\tC:\\Temp\tc:\\temp\\keep.exe\tKeep\t\t\t3\t1\t0\t124\n";
    const char *row_keep =
        "C:\\Temp\\Keep.lnk\tc:\\temp\\keep.exe\tC:\\Temp\tc:\\temp\\keep.exe\tKeep\t\t\t3\t1\t0\t124\n";
    char out[1024];
    size_t out_len = 0u;

    // Existing target hits and strips the header and `#T` guard line.
    touch_file(probe);
    assert(sb_apps_win_test_cat_cache_write(cpath, fp, probe, false, true, row_both));
    assert(sb_apps_win_test_cat_cache_read(cpath, fp, out, sizeof(out), &out_len));
    assert(out_len == strlen(row_both) && strcmp(out, row_both) == 0);

    // Deleting the target invalidates the cached catalog without changing the fingerprint.
    assert(DeleteFileW(probe));
    assert(!sb_apps_win_test_cat_cache_read(cpath, fp, out, sizeof(out), &out_len));

    // A rewritten cache recording the missing target hits while it remains absent.
    assert(sb_apps_win_test_cat_cache_write(cpath, fp, probe, false, false, row_keep));
    assert(sb_apps_win_test_cat_cache_read(cpath, fp, out, sizeof(out), &out_len));
    assert(out_len == strlen(row_keep) && strcmp(out, row_keep) == 0);

    // Restoring the target invalidates the cache so the shortcut returns on the next scan.
    touch_file(probe);
    assert(!sb_apps_win_test_cat_cache_read(cpath, fp, out, sizeof(out), &out_len));

    // MSI advertised, shell/AUMID, and UNC targets are not guarded.
    assert(sb_apps_win_test_cat_cache_write(cpath, fp, probe, true, true, row_both));
    assert(DeleteFileW(probe));
    assert(sb_apps_win_test_cat_cache_read(cpath, fp, out, sizeof(out), &out_len));
    assert(out_len == strlen(row_both) && strcmp(out, row_both) == 0);

    assert(sb_apps_win_test_cat_cache_write(
        cpath, fp, L"shell:AppsFolder\\Demo.Pkg_8wekyb3d8bbwe!App", false, true, row_keep));
    assert(sb_apps_win_test_cat_cache_read(cpath, fp, out, sizeof(out), &out_len));

    assert(sb_apps_win_test_cat_cache_write(
        cpath, fp, L"\\\\server\\share\\probe.exe", false, true, row_keep));
    assert(sb_apps_win_test_cat_cache_read(cpath, fp, out, sizeof(out), &out_len));

    DeleteFileW(cpath);
}

static void test_scan_apps_contract(const wchar_t *tmp) {
    wchar_t cpath_w[MAX_PATH];
    swprintf(cpath_w, MAX_PATH, L"%ls\\catalog.tsv", tmp);
    char cpath_u8[MAX_PATH * 3] = {0};
    int cn = WideCharToMultiByte(CP_UTF8, 0, cpath_w, -1, cpath_u8, (int)sizeof(cpath_u8), NULL, NULL);
    assert(cn > 1);

    size_t cap = 1024u * 1024u;
    uint8_t *buf = (uint8_t *)malloc(cap);
    uint8_t *buf2 = (uint8_t *)malloc(cap);
    assert(buf != NULL && buf2 != NULL);
    uint64_t n = switchblade_mac_scan_apps((const uint8_t *)cpath_u8, (uint64_t)(cn - 1), buf, (uint64_t)cap);
    assert(GetFileAttributesW(cpath_w) != INVALID_FILE_ATTRIBUTES);
    // Warm cache hit must return the exact same byte length and rows (no header leaked).
    uint64_t n2 = switchblade_mac_scan_apps((const uint8_t *)cpath_u8, (uint64_t)(cn - 1), buf2, (uint64_t)cap);
    assert(n2 == n && buf2[0] != '#');
    // Corrupt/stale cache header must fall back to a fresh scan and rewrite the cache.
    {
        HANDLE hf = CreateFileW(cpath_w, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        assert(hf != INVALID_HANDLE_VALUE);
        const char *stale = "#SB_WIN_CAT_V4\t0000000000000000\nbad\n";
        DWORD wr = 0u;
        assert(WriteFile(hf, stale, (DWORD)strlen(stale), &wr, NULL));
        CloseHandle(hf);
    }
    uint64_t n3 = switchblade_mac_scan_apps((const uint8_t *)cpath_u8, (uint64_t)(cn - 1), buf2, (uint64_t)cap);
    assert(n3 == n && buf2[0] != '#');
    free(buf2);
    DeleteFileW(cpath_w);
    assert(n > 0u && n < cap);
    buf[n] = 0;

    // Known folders exported once.
    assert(GetEnvironmentVariableW(L"SWITCHBLADE_KNOWN_DESKTOP", NULL, 0) > 0u);
    assert(GetEnvironmentVariableW(L"SWITCHBLADE_KNOWN_DOCUMENTS", NULL, 0) > 0u);
    assert(GetEnvironmentVariableW(L"SWITCHBLADE_KNOWN_DOWNLOADS", NULL, 0) > 0u);

    bool saw_devmgmt = false, saw_env = false;
    size_t rows = 0u;
    char *line = (char *)buf;
    while (*line) {
        char *nl = strchr(line, '\n');
        assert(nl != NULL);
        *nl = 0;
        // Count 11 tab-separated columns (or 12 when optional can_runas=1 is present on a
        // packaged AppsFolder row) and inspect bid (col 3) + title (col 4).
        int col = 0;
        char *p = line;
        char *cols[12] = {0};
        cols[0] = p;
        for (; *p; p++) {
            if (*p == '\t') {
                *p = 0;
                col++;
                if (col < 12) cols[col] = p + 1;
            }
        }
        assert(col == 10 || col == 11);
        if (col == 11) {
            assert(strcmp(cols[11], "1") == 0);
            assert(_strnicmp(cols[0], "shell:AppsFolder\\", 17) == 0);
        }
        for (const char *q = cols[3]; *q; q++) {
            assert(!(*q >= 'A' && *q <= 'Z'));
        }
        if (strcmp(cols[4], "Device Manager") == 0) saw_devmgmt = true;
        if (strcmp(cols[4], "Environment Variables") == 0) saw_env = true;
        rows++;
        line = nl + 1;
    }
    assert(rows >= 20u);
    assert(saw_devmgmt);
    assert(saw_env);
    free(buf);
}

static void test_watch_win(const wchar_t *tmp) {
    assert(ww_test_apps_tsv_cap() == 1024u * 1024u);

    // Case-insensitive directory exclusions + Windows additions.
    assert(ww_test_excluded_dir("AppData"));
    assert(ww_test_excluded_dir("appdata"));
    assert(ww_test_excluded_dir("APPDATA"));
    assert(ww_test_excluded_dir("$Recycle.Bin"));
    assert(ww_test_excluded_dir("$RECYCLE.BIN"));
    assert(ww_test_excluded_dir("System Volume Information"));
    assert(ww_test_excluded_dir("OneDriveTemp"));
    assert(ww_test_excluded_dir("Videos"));
    assert(ww_test_excluded_dir("NODE_MODULES"));
    assert(ww_test_excluded_dir("Target"));
    assert(!ww_test_excluded_dir("Documents"));
    assert(!ww_test_excluded_dir("Projects"));

    assert(!ww_test_rel_allowed("AppData/Local/foo.txt", false));
    assert(!ww_test_rel_allowed("appdata/Roaming/bar.txt", false));
    assert(!ww_test_rel_allowed("node_modules/pkg/index.js", false));
    assert(ww_test_rel_allowed("Documents/report.pdf", false));
    assert(!ww_test_rel_allowed("AppData", true));
    assert(ww_test_rel_allowed("AppData", false));

    // Reparse tags: symlinks & junctions are links; OneDrive cloud placeholders are NOT.
    assert(ww_test_is_link_reparse_tag(IO_REPARSE_TAG_SYMLINK));
    assert(ww_test_is_link_reparse_tag(IO_REPARSE_TAG_MOUNT_POINT));
    assert(!ww_test_is_link_reparse_tag(0x9000001Au)); // IO_REPARSE_TAG_CLOUD
    assert(!ww_test_is_link_reparse_tag(0x9000101Au)); // IO_REPARSE_TAG_CLOUD_1
    assert(!ww_test_is_link_reparse_tag(0x9000F01Au)); // IO_REPARSE_TAG_CLOUD_F

    // Path equality ignoring case, slash direction, and trailing separators.
    assert(ww_test_paths_equal_ci(L"C:\\Users\\Demo\\", L"c:/users/demo"));
    assert(ww_test_paths_equal_ci(L"C:\\", L"c:/"));
    assert(!ww_test_paths_equal_ci(L"C:\\Users\\Demo", L"C:\\Users\\Other"));

    // %USERPROFILE% child roots keep <trimmed profile_u8>/<rel with '/'> for SearchIndex deltas.
    char child_u8[512] = {0};
    assert(ww_test_format_profile_child_u8(L"C:\\Users\\Demo", "C:\\Users\\Demo",
                                           L"C:\\Users\\Demo\\Documents", child_u8, sizeof(child_u8)));
    assert(strcmp(child_u8, "C:\\Users\\Demo/Documents") == 0);
    assert(ww_test_format_profile_child_u8(L"C:\\Users\\Demo\\", "C:\\Users\\Demo\\",
                                           L"c:\\users\\demo\\OneDrive\\Documents\\", child_u8, sizeof(child_u8)));
    assert(strcmp(child_u8, "C:\\Users\\Demo/OneDrive/Documents") == 0);
    assert(!ww_test_format_profile_child_u8(L"C:\\Users\\Demo", "C:\\Users\\Demo",
                                            L"D:\\Downloads", child_u8, sizeof(child_u8)));
    assert(!ww_test_format_profile_child_u8(L"C:\\Users\\Demo", "C:\\Users\\Demo",
                                            L"C:\\Users\\Demo2\\Documents", child_u8, sizeof(child_u8)));

    // Real NTFS alternate data stream (when supported on temp volume) must also be rejected by runas.
    wchar_t ads_host[MAX_PATH], ads_path[MAX_PATH];
    swprintf(ads_host, MAX_PATH, L"%ls\\ads_host.txt", tmp);
    swprintf(ads_path, MAX_PATH, L"%ls\\ads_host.txt:evil.exe", tmp);
    touch_file(ads_host);
    HANDLE ah = CreateFileW(ads_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (ah != INVALID_HANDLE_VALUE) {
        CloseHandle(ah);
        assert(!sb_apps_win_test_is_runas_allowed(ads_path));
    }
    DeleteFileW(ads_host);

    // Overflow scoping.
    bool ad = false, fd = false, ff = false;
    ww_test_mark_overflow(0 /* WW_KIND_APPS */, &ad, &fd, &ff);
    assert(ad && !fd && !ff);
    ww_test_mark_overflow(1 /* WW_KIND_FILES */, &ad, &fd, &ff);
    assert(!ad && fd && ff);

    // Clean start/stop on an isolated temp directory (message-only shell hook, zero visible windows).
    char tmp_u8[MAX_PATH * 3] = {0};
    int un = WideCharToMultiByte(CP_UTF8, 0, tmp, -1, tmp_u8, (int)sizeof(tmp_u8), NULL, NULL);
    assert(un > 1);
    assert(switchblade_mac_watch_start(1u, (const uint8_t *)tmp_u8, (uint64_t)(un - 1),
                                       (const uint8_t *)tmp_u8, (uint64_t)(un - 1), NULL, 0u) == 1u);
    Sleep(50);
    assert(switchblade_mac_watch_stop(1u) == 1u);

    // Draining file deltas evicts only changed/deleted paths, or wipes all on overflow (F\t).
    {
        reset_evict_log();
        static const char delta[] = "U\tC:\\Users\\Demo/shot.png\nD\tC:\\Users\\Demo/old.jpg\n";
        ww_test_evict_drained_file_icons(1u, (const uint8_t *)delta, sizeof(delta) - 1u);
        assert(g_icon_evict_calls == 2u && g_icon_evict_all_calls == 0u);
        assert(g_thumb_evict_calls == 2u && g_thumb_evict_all_calls == 0u);
        assert(strcmp(g_icon_evict_last, "C:\\Users\\Demo/old.jpg") == 0);
        assert(strcmp(g_thumb_evict_last, "C:\\Users\\Demo/old.jpg") == 0);

        reset_evict_log();
        ww_test_evict_drained_file_icons(0u, (const uint8_t *)delta, sizeof(delta) - 1u);
        assert(g_icon_evict_calls == 0u && g_thumb_evict_calls == 0u);

        reset_evict_log();
        static const char full_delta[] = "F\t\nU\tC:\\Users\\Demo/after.png\n";
        ww_test_evict_drained_file_icons(1u, (const uint8_t *)full_delta, sizeof(full_delta) - 1u);
        assert(g_icon_evict_all_calls == 1u && g_icon_evict_calls == 0u);
        assert(g_thumb_evict_all_calls == 1u && g_thumb_evict_calls == 0u);
    }

    // New non-excluded top-level folders inside %USERPROFILE% get a single recursive watch;
    // excluded, dotfile, hidden, and regular-file children do not.
    {
        wchar_t home[MAX_PATH], proj[MAX_PATH], appdata[MAX_PATH], dot[MAX_PATH], hid[MAX_PATH], file[MAX_PATH];
        swprintf(home, MAX_PATH, L"%ls\\ww-home", tmp);
        swprintf(proj, MAX_PATH, L"%ls\\NewProject", home);
        swprintf(appdata, MAX_PATH, L"%ls\\AppData", home);
        swprintf(dot, MAX_PATH, L"%ls\\.cache", home);
        swprintf(hid, MAX_PATH, L"%ls\\HiddenDir", home);
        swprintf(file, MAX_PATH, L"%ls\\note.txt", home);
        assert(CreateDirectoryW(home, NULL));
        assert(CreateDirectoryW(proj, NULL));
        assert(CreateDirectoryW(appdata, NULL));
        assert(CreateDirectoryW(dot, NULL));
        assert(CreateDirectoryW(hid, NULL));
        assert(SetFileAttributesW(hid, FILE_ATTRIBUTE_HIDDEN));
        touch_file(file);

        char home_u8[MAX_PATH * 3] = {0};
        int hn = WideCharToMultiByte(CP_UTF8, 0, home, -1, home_u8, (int)sizeof(home_u8), NULL, NULL);
        assert(hn > 1);

        int added = -1;
        bool rec = false;
        assert(ww_test_profile_child_entry(home, home_u8, L"NewProject", &added, &rec));
        assert(added == 1 && rec);
        assert(ww_test_profile_child_entry(home, home_u8, L"AppData", &added, &rec));
        assert(added == 0 && !rec);
        assert(ww_test_profile_child_entry(home, home_u8, L".cache", &added, &rec));
        assert(added == 0 && !rec);
        assert(ww_test_profile_child_entry(home, home_u8, L"HiddenDir", &added, &rec));
        assert(added == 0 && !rec);
        assert(ww_test_profile_child_entry(home, home_u8, L"note.txt", &added, &rec));
        assert(added == 0 && !rec);

        // Live check: a file added inside a subfolder of a folder created in USERPROFILE after
        // start is reported and triggers icon/thumbnail eviction on drain.
        wchar_t prev_up[MAX_PATH] = {0};
        DWORD prev_up_len = GetEnvironmentVariableW(L"USERPROFILE", prev_up, MAX_PATH);
        wchar_t old_proj[MAX_PATH], late_proj[MAX_PATH], late_src[MAX_PATH], late_file[MAX_PATH], probe[MAX_PATH];
        swprintf(old_proj, MAX_PATH, L"%ls\\OldProject", home);
        swprintf(probe, MAX_PATH, L"%ls\\ready.txt", old_proj);
        swprintf(late_proj, MAX_PATH, L"%ls\\LateProject", home);
        swprintf(late_src, MAX_PATH, L"%ls\\src", late_proj);
        swprintf(late_file, MAX_PATH, L"%ls\\new-notes.txt", late_src);
        assert(CreateDirectoryW(old_proj, NULL));
        assert(SetEnvironmentVariableW(L"USERPROFILE", home));
        assert(switchblade_mac_watch_start(1u, (const uint8_t *)home_u8, (uint64_t)(hn - 1),
                                           (const uint8_t *)home_u8, (uint64_t)(hn - 1), NULL, 0u) == 1u);

        static uint8_t rows[65536];
        bool armed = false;
        for (int i = 0; i < 16 && !armed; i++) {
            touch_file(probe);
            Sleep(500);
            uint64_t rn = switchblade_mac_watch_drain_files(1u, rows, sizeof(rows) - 1u);
            rows[rn] = 0;
            if (strstr((const char *)rows, "ready.txt") != NULL) armed = true;
            DeleteFileW(probe);
        }
        assert(armed);

        assert(CreateDirectoryW(late_proj, NULL));
        assert(CreateDirectoryW(late_src, NULL));
        bool saw_dir = false;
        for (int i = 0; i < 40 && !saw_dir; i++) {
            Sleep(100);
            uint64_t rn = switchblade_mac_watch_drain_files(1u, rows, sizeof(rows) - 1u);
            rows[rn] = 0;
            if (strstr((const char *)rows, "LateProject") != NULL) saw_dir = true;
        }
        assert(saw_dir);

        reset_evict_log();
        touch_file(late_file);
        bool saw_file = false;
        for (int i = 0; i < 40 && !saw_file; i++) {
            Sleep(100);
            uint64_t rn = switchblade_mac_watch_drain_files(1u, rows, sizeof(rows) - 1u);
            rows[rn] = 0;
            if (strstr((const char *)rows, "LateProject/src/new-notes.txt") != NULL) saw_file = true;
        }
        assert(saw_file);
        assert(g_icon_evict_calls > 0u && g_thumb_evict_calls > 0u);

        assert(switchblade_mac_watch_stop(1u) == 1u);
        (void)SetEnvironmentVariableW(L"USERPROFILE", (prev_up_len > 0u && prev_up_len < MAX_PATH) ? prev_up : NULL);

        DeleteFileW(late_file);
        RemoveDirectoryW(late_src);
        RemoveDirectoryW(late_proj);
        DeleteFileW(probe);
        RemoveDirectoryW(old_proj);
        DeleteFileW(file);
        (void)SetFileAttributesW(hid, FILE_ATTRIBUTE_NORMAL);
        RemoveDirectoryW(hid);
        RemoveDirectoryW(dot);
        RemoveDirectoryW(appdata);
        RemoveDirectoryW(proj);
        RemoveDirectoryW(home);
    }
}

static void test_app_paths_resolve(const wchar_t *tmp) {
    wchar_t notes_exe[MAX_PATH], notes_noext[MAX_PATH], notes_upper[MAX_PATH];
    wchar_t vdir[MAX_PATH], vapp_exe[MAX_PATH], vapp_noext[MAX_PATH];
    wchar_t plain[MAX_PATH], bat[MAX_PATH], bat_exe[MAX_PATH], bare_exe[MAX_PATH];
    wchar_t only_dir[MAX_PATH], dir_exe[MAX_PATH], dir_noext[MAX_PATH];
    wchar_t wa_dir[MAX_PATH], wa_exe[MAX_PATH], wa_noext[MAX_PATH];
    wchar_t in[MAX_PATH + 32], out[MAX_PATH + 32];

    swprintf(notes_exe, MAX_PATH, L"%ls\\Notes.exe", tmp);
    swprintf(notes_noext, MAX_PATH, L"%ls\\Notes", tmp);
    swprintf(notes_upper, MAX_PATH, L"%ls\\Notes.EXE", tmp);
    swprintf(vdir, MAX_PATH, L"%ls\\v1.2", tmp);
    swprintf(vapp_exe, MAX_PATH, L"%ls\\App.exe", vdir);
    swprintf(vapp_noext, MAX_PATH, L"%ls\\App", vdir);
    swprintf(plain, MAX_PATH, L"%ls\\PlainFile", tmp);
    swprintf(bat, MAX_PATH, L"%ls\\Script.bat", tmp);
    swprintf(bat_exe, MAX_PATH, L"%ls\\Script.bat.exe", tmp);
    swprintf(bare_exe, MAX_PATH, L"%ls\\.exe", tmp);
    swprintf(only_dir, MAX_PATH, L"%ls\\OnlyDir", tmp);
    swprintf(dir_exe, MAX_PATH, L"%ls\\DirExe.exe", tmp);
    swprintf(dir_noext, MAX_PATH, L"%ls\\DirExe", tmp);
    swprintf(wa_dir, MAX_PATH, L"%ls\\WindowsApps", tmp);
    swprintf(wa_exe, MAX_PATH, L"%ls\\PkgApp.exe", wa_dir);
    swprintf(wa_noext, MAX_PATH, L"%ls\\PkgApp", wa_dir);

    touch_file(notes_exe);
    assert(CreateDirectoryW(vdir, NULL));
    touch_file(vapp_exe);
    touch_file(plain);
    touch_file(bat);
    touch_file(bat_exe);
    touch_file(bare_exe);
    assert(CreateDirectoryW(only_dir, NULL));
    assert(CreateDirectoryW(dir_exe, NULL));
    assert(CreateDirectoryW(wa_dir, NULL));
    touch_file(wa_exe);

    // Explicit .exe (any case) and omitted .exe resolve to the same executable.
    assert(sb_apps_win_test_resolve_app_paths_exe(notes_exe, out, MAX_PATH + 32));
    assert(_wcsicmp(out, notes_exe) == 0);
    assert(sb_apps_win_test_resolve_app_paths_exe(notes_upper, out, MAX_PATH + 32));
    assert(_wcsicmp(out, notes_exe) == 0);
    assert(sb_apps_win_test_resolve_app_paths_exe(notes_noext, out, MAX_PATH + 32));
    assert(_wcsicmp(out, notes_exe) == 0);

    // Quoted, padded, forward-slash value omitting .exe.
    swprintf(in, MAX_PATH + 32, L"  \"  %ls  \"  ", notes_noext);
    for (wchar_t *p = in; *p; p++) if (*p == L'\\') *p = L'/';
    assert(sb_apps_win_test_resolve_app_paths_exe(in, out, MAX_PATH + 32));
    assert(_wcsicmp(out, notes_exe) == 0);

    // Dot in a parent directory does not count as a filename extension.
    assert(sb_apps_win_test_resolve_app_paths_exe(vapp_noext, out, MAX_PATH + 32));
    assert(_wcsicmp(out, vapp_exe) == 0);

    // Exact buffer boundary when appending ".exe" + NUL.
    size_t need = wcslen(notes_noext) + 5u;
    assert(!sb_apps_win_test_resolve_app_paths_exe(notes_noext, out, need - 1u) && out[0] == 0);
    assert(sb_apps_win_test_resolve_app_paths_exe(notes_noext, out, need));
    assert(_wcsicmp(out, notes_exe) == 0);

    // Missing targets, extensionless non-.exe files, other extensions, trailing dot, bare ".exe".
    swprintf(in, MAX_PATH + 32, L"%ls\\Missing", tmp);
    assert(!sb_apps_win_test_resolve_app_paths_exe(in, out, MAX_PATH + 32) && out[0] == 0);
    swprintf(in, MAX_PATH + 32, L"%ls\\Missing.exe", tmp);
    assert(!sb_apps_win_test_resolve_app_paths_exe(in, out, MAX_PATH + 32) && out[0] == 0);
    assert(!sb_apps_win_test_resolve_app_paths_exe(plain, out, MAX_PATH + 32) && out[0] == 0);
    assert(!sb_apps_win_test_resolve_app_paths_exe(bat, out, MAX_PATH + 32) && out[0] == 0);
    swprintf(in, MAX_PATH + 32, L"%ls\\Notes.", tmp);
    assert(!sb_apps_win_test_resolve_app_paths_exe(in, out, MAX_PATH + 32) && out[0] == 0);
    assert(!sb_apps_win_test_resolve_app_paths_exe(bare_exe, out, MAX_PATH + 32) && out[0] == 0);

    // Directories and trailing separator are rejected.
    assert(!sb_apps_win_test_resolve_app_paths_exe(only_dir, out, MAX_PATH + 32) && out[0] == 0);
    assert(!sb_apps_win_test_resolve_app_paths_exe(dir_exe, out, MAX_PATH + 32) && out[0] == 0);
    assert(!sb_apps_win_test_resolve_app_paths_exe(dir_noext, out, MAX_PATH + 32) && out[0] == 0);
    swprintf(in, MAX_PATH + 32, L"%ls\\", tmp);
    assert(!sb_apps_win_test_resolve_app_paths_exe(in, out, MAX_PATH + 32) && out[0] == 0);

    // Traversal, relative, UNC, ADS, and WindowsApps are rejected.
    swprintf(in, MAX_PATH + 32, L"%ls\\..\\Notes", vdir);
    assert(!sb_apps_win_test_resolve_app_paths_exe(in, out, MAX_PATH + 32) && out[0] == 0);
    swprintf(in, MAX_PATH + 32, L"%ls\\..\\Notes.exe", vdir);
    assert(!sb_apps_win_test_resolve_app_paths_exe(in, out, MAX_PATH + 32) && out[0] == 0);
    assert(!sb_apps_win_test_resolve_app_paths_exe(L"Notes", out, MAX_PATH + 32));
    assert(!sb_apps_win_test_resolve_app_paths_exe(L"Notes.exe", out, MAX_PATH + 32));
    assert(!sb_apps_win_test_resolve_app_paths_exe(L"\\\\server\\share\\Notes", out, MAX_PATH + 32));
    swprintf(in, MAX_PATH + 32, L"%ls:stream", notes_noext);
    assert(!sb_apps_win_test_resolve_app_paths_exe(in, out, MAX_PATH + 32));
    swprintf(in, MAX_PATH + 32, L"%ls:stream.exe", notes_exe);
    assert(!sb_apps_win_test_resolve_app_paths_exe(in, out, MAX_PATH + 32));
    assert(!sb_apps_win_test_resolve_app_paths_exe(wa_exe, out, MAX_PATH + 32));
    assert(!sb_apps_win_test_resolve_app_paths_exe(wa_noext, out, MAX_PATH + 32));

    DeleteFileW(wa_exe);
    RemoveDirectoryW(wa_dir);
    RemoveDirectoryW(dir_exe);
    RemoveDirectoryW(only_dir);
    DeleteFileW(bare_exe);
    DeleteFileW(bat_exe);
    DeleteFileW(bat);
    DeleteFileW(plain);
    DeleteFileW(vapp_exe);
    RemoveDirectoryW(vdir);
    DeleteFileW(notes_exe);
}

typedef struct {
    DWORD seen[16];
    size_t n;
} MockProcLog;

static bool mock_proc_query(DWORD pid, wchar_t *exe, size_t exe_cap,
                            wchar_t *aumid, size_t aumid_cap, void *ctx) {
    MockProcLog *log = (MockProcLog *)ctx;
    assert(log->n < 16u);
    log->seen[log->n++] = pid;
    (void)exe_cap;
    (void)aumid_cap;
    switch (pid) {
    case 100u:
        wcscpy(exe, L"C:\\Program Files\\WindowsApps\\Calc\\CalculatorApp.exe");
        wcscpy(aumid, L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App");
        return true;
    case 200u:
        wcscpy(exe, L"C:\\Windows\\System32\\ApplicationFrameHost.exe");
        return true;
    case 300u:
    case 400u:
        wcscpy(exe, L"C:\\Windows\\explorer.exe");
        return true;
    default:
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
}

static void test_running_apps_queries_only_windowed_pids(void) {
    const DWORD pids[] = { 100u, 200u, 100u, 0u, 300u, 400u, 500u, 300u };
    const DWORD cabs[] = { 400u };
    MockProcLog log = {0};
    wchar_t out[1024] = {0};
    size_t n = sb_apps_win_test_running_from_pids(
        pids, sizeof(pids) / sizeof(pids[0]),
        cabs, sizeof(cabs) / sizeof(cabs[0]),
        mock_proc_query, &log, out, 1024u);

    // Each unique non-zero windowed PID is queried once; unrelated PIDs are never opened.
    assert(log.n == 5u);
    assert(log.seen[0] == 100u && log.seen[1] == 200u && log.seen[2] == 300u
           && log.seen[3] == 400u && log.seen[4] == 500u);
    assert(n == 2u);
    const wchar_t *want =
        L"c:\\program files\\windowsapps\\calc\\calculatorapp.exe\t"
        L"microsoft.windowscalculator_8wekyb3d8bbwe!app\n"
        L"c:\\windows\\explorer.exe\t\n";
    assert(wcscmp(out, want) == 0);

    wchar_t self_exe[MAX_PATH] = {0};
    wchar_t self_aumid[256] = {0};
    assert(sb_apps_win_test_query_proc_image(GetCurrentProcessId(), self_exe, MAX_PATH, self_aumid, 256u));
    assert(self_exe[0] != 0);

    long before = sb_apps_win_test_proc_snapshot_calls();
    uint8_t buf[4096];
    (void)switchblade_mac_running_apps(buf, sizeof(buf));
    assert(sb_apps_win_test_proc_snapshot_calls() == before);
}

int main(void) {
    wchar_t base[MAX_PATH], tmp[MAX_PATH];
    DWORD bn = GetTempPathW(MAX_PATH, base);
    assert(bn > 0u && bn < MAX_PATH);
    swprintf(tmp, MAX_PATH, L"%lssb-apps-win-test-%lu", base, (unsigned long)GetCurrentProcessId());
    assert(CreateDirectoryW(tmp, NULL));

    run_apps_win_core_tests();
    {
        // Plain (non-APPEXECLINK) .exe files and directories under WindowsApps\<PFN>\ must never
        // be accepted as packaged runas aliases.
        wchar_t wa[MAX_PATH], pfn[MAX_PATH], fake_exe[MAX_PATH], fake_dir[MAX_PATH], out[MAX_PATH];
        swprintf(wa, MAX_PATH, L"%ls\\WindowsApps", tmp);
        swprintf(pfn, MAX_PATH, L"%ls\\Demo.Pkg_8wekyb3d8bbwe", wa);
        swprintf(fake_exe, MAX_PATH, L"%ls\\demo.exe", pfn);
        swprintf(fake_dir, MAX_PATH, L"%ls\\dir.exe", pfn);
        assert(CreateDirectoryW(wa, NULL));
        assert(CreateDirectoryW(pfn, NULL));
        touch_file(fake_exe);
        assert(CreateDirectoryW(fake_dir, NULL));
        assert(!sb_apps_win_test_resolve_appsfolder_alias(
            wa, L"shell:AppsFolder\\Demo.Pkg_8wekyb3d8bbwe!App", out, MAX_PATH));
        assert(out[0] == 0);
        assert(!sb_apps_win_test_resolve_appsfolder_alias(
            wa, L"shell:AppsFolder\\..\\Demo.Pkg_8wekyb3d8bbwe!App", out, MAX_PATH));
        assert(!sb_apps_win_test_resolve_appsfolder_alias(
            L"\\\\server\\share\\WindowsApps", L"shell:AppsFolder\\Demo.Pkg_8wekyb3d8bbwe!App", out, MAX_PATH));
        RemoveDirectoryW(fake_dir);
        DeleteFileW(fake_exe);
        RemoveDirectoryW(pfn);
        RemoveDirectoryW(wa);
    }
    test_normalize_slashes();
    test_junk_and_squirrel(tmp);
    test_bid_urls_alts_hosts();
    test_lifecycle_denylist_and_runas();
    test_uninstall_split(tmp);
    test_app_paths_resolve(tmp);
    test_cpu_delta_and_hidden_and_assoc(tmp);
    test_running_apps_queries_only_windowed_pids();
    test_cat_cache_target_guards(tmp);
    test_scan_apps_contract(tmp);
    test_watch_win(tmp);

    RemoveDirectoryW(tmp);
    printf("apps_win_test: all assertions passed\n");
    return 0;
}
