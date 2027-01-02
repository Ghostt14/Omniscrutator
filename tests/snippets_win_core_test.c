// clang -std=c23 -Wall -Wextra -Werror tests/snippets_win_core_test.c -o .build/snippets_win_core_test.exe
// Pure policy checks for the Windows global snippet expander: executable denylist, password-manager
// skips, bounded caret-local matching, and TSV escaping. No Win32, UIA, desktop or live input.
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

#include "../libs/switchblade_host/win/snippets_win_core.h"

static void test_exe_policy(void) {
    // Classic editors and previously unlisted desktop apps are permitted by the denylist.
    const char *const supported_exes[] = {
        "notepad.exe",
        "C:\\Program Files\\Microsoft VS Code\\Code.exe",
        "chrome.exe",
        "C:\\Users\\Example\\AppData\\Local\\imput\\Helium\\Application\\chrome.exe",
        "winword.exe",
        "zen.exe",
        "C:\\Program Files\\Zen Browser\\ZEN.EXE",
        "helium.exe",
        "telegram.exe",
        "signal.exe",
        "linear.exe",
        "figma.exe",
        "librewolf.exe",
        "C:/Program Files/LibreWolf/librewolf.exe",
        // Exact basename matching: names containing "pass" are not treated as pass.exe.
        "compass.exe",
        "passport.exe",
    };
    for (size_t i = 0; i < sizeof(supported_exes) / sizeof(supported_exes[0]); i++) {
        assert(snip_exe_class(supported_exes[i]) == SNIP_EXE_SUPPORTED);
    }

    // Multiline Enter injection stays limited to known plain/rich multiline editors.
    assert(snip_multiline_editor("notepad.exe"));
    assert(snip_multiline_editor("C:\\Windows\\System32\\NOTEPAD.EXE"));
    assert(!snip_multiline_editor("chrome.exe") && !snip_multiline_editor("slack.exe"));
    assert(!snip_multiline_editor("telegram.exe") && !snip_multiline_editor("zen.exe"));

    // Fail closed on NULL, empty, trailing-separator, and non-.exe names.
    assert(snip_exe_class(NULL) == SNIP_EXE_UNSUPPORTED);
    assert(snip_exe_class("") == SNIP_EXE_UNSUPPORTED);
    assert(snip_exe_class("C:\\Windows\\System32\\") == SNIP_EXE_UNSUPPORTED);
    assert(snip_exe_class("C:/Apps/") == SNIP_EXE_UNSUPPORTED);
    assert(snip_exe_class(".exe") == SNIP_EXE_UNSUPPORTED);
    assert(snip_exe_class("System") == SNIP_EXE_UNSUPPORTED);
    assert(snip_exe_class("notepad") == SNIP_EXE_UNSUPPORTED);
    assert(snip_exe_class("scrnsave.scr") == SNIP_EXE_UNSUPPORTED);

    // Self.
    assert(snip_exe_class("switchblade.exe") == SNIP_EXE_SELF);
    assert(snip_exe_class("C:\\Apps\\Switchblade-Dev.exe") == SNIP_EXE_SELF);
    assert(snip_exe_class("C:\\Apps\\Switchblade Dev.EXE") == SNIP_EXE_SELF);

    // Password managers and auth/key tools.
    const char *const pw_exes[] = {
        "1password.exe", "1password7.exe", "1password8.exe", "1password-beta.exe",
        "keepass.exe", "keepass2.exe", "KeePassXC.exe", "keepassxc-proxy.exe",
        "bitwarden.exe", "lastpass.exe", "dashlane.exe", "enpass.exe",
        "keeper.exe", "keepersecurity.exe", "roboform.exe", "stickypassword.exe",
        "sticky_password.exe", "sticky-password.exe", "passwords.exe", "passwordsafe.exe",
        "deadbolt.exe", "C:\\Program Files\\Deadbolt\\Deadbolt.EXE",
        "protonpass.exe", "nordpass.exe", "buttercup.exe", "pass.exe",
        "authy desktop.exe", "ente_auth.exe", "yubico-authenticator.exe",
        "pinentry.exe", "pinentry-w32.exe", "pinentry-qt.exe", "pinentry-gtk-2.exe",
        "C:\\Program Files (x86)\\Gpg4win\\bin\\PINENTRY.EXE",
        "kleopatra.exe", "pageant.exe",
    };
    for (size_t i = 0; i < sizeof(pw_exes) / sizeof(pw_exes[0]); i++) {
        assert(snip_exe_class(pw_exes[i]) == SNIP_EXE_PASSWORD_MANAGER);
    }

    // Windows credential/security/lock UI and remote desktop/VM consoles.
    const char *const cred_and_remote_exes[] = {
        "credentialuibroker.exe", "C:\\Windows\\System32\\CredentialUIBroker.exe",
        "credentialui.exe", "consent.exe", "logonui.exe", "lockapp.exe",
        "useraccountbroker.exe", "lsass.exe", "winlogon.exe", "sihost.exe",
        "securityhealthsystray.exe", "smartscreen.exe",
        "mstsc.exe", "C:\\Windows\\System32\\MSTSC.EXE", "vmconnect.exe", "msrdcw.exe",
    };
    for (size_t i = 0; i < sizeof(cred_and_remote_exes) / sizeof(cred_and_remote_exes[0]); i++) {
        assert(snip_exe_class(cred_and_remote_exes[i]) == SNIP_EXE_UNSUPPORTED);
    }

    // Terminals, shells, and console hosts.
    const char *const terminal_exes[] = {
        "windowsterminal.exe", "C:\\Program Files\\WindowsApps\\WindowsTerminal.exe",
        "wt.exe", "openconsole.exe", "conhost.exe",
        "cmd.exe", "C:\\Windows\\System32\\CMD.EXE",
        "powershell.exe", "pwsh.exe", "bash.exe", "wsl.exe", "wslhost.exe",
        "mintty.exe", "alacritty.exe", "wezterm-gui.exe", "wezterm.exe",
        "kitty.exe", "ghostty.exe", "hyper.exe", "tabby.exe", "terminus.exe",
        "conemu.exe", "conemu64.exe", "cmder.exe", "putty.exe", "kitty_portable.exe",
        "mobaxterm.exe", "warp.exe", "rio.exe", "contour.exe", "termius.exe",
        "securecrt.exe", "xshell.exe", "fluentterminal.systemtray.exe",
        "git-bash.exe", "sh.exe",
    };
    for (size_t i = 0; i < sizeof(terminal_exes) / sizeof(terminal_exes[0]); i++) {
        assert(snip_exe_class(terminal_exes[i]) == SNIP_EXE_UNSUPPORTED);
    }
}

static void test_keyword_ascii(void) {
    assert(snip_keyword_ascii(L";sig", 4));
    assert(snip_keyword_ascii(L"omw", 3));
    assert(!snip_keyword_ascii(L"x", 1));
    assert(!snip_keyword_ascii(L";sig\n", 5));
    assert(!snip_keyword_ascii(L";s\u00e9g", 4));
}

static void test_tail_match(void) {
    // Punctuation-led keywords match wherever they end, including after a word.
    assert(snip_tail_matches(L"hello ;sig", 10, L";sig", 4, false));
    assert(snip_tail_matches(L"x;sig", 5, L";sig", 4, false));
    assert(!snip_tail_matches(L"hello ;sigx", 11, L";sig", 4, false));
    assert(!snip_tail_matches(L"sig", 3, L";sig", 4, false));

    // Alphanumeric keywords need a word boundary before them.
    assert(snip_tail_matches(L"omw", 3, L"omw", 3, true));
    assert(snip_tail_matches(L"say omw", 7, L"omw", 3, false));
    assert(!snip_tail_matches(L"sayomw", 6, L"omw", 3, false));
    assert(!snip_tail_matches(L"xomw", 4, L"omw", 3, false));
    assert(!snip_tail_matches(L"omw!", 4, L"omw", 3, false));

    // Non-ASCII letters, combining marks, and digits are word characters (#1003).
    assert(snip_tail_matches(L" me", 3, L"me", 2, true));
    assert(!snip_tail_matches(L"same", 4, L"me", 2, true));
    assert(!snip_tail_matches(L"m\u00eame", 4, L"me", 2, true));
    assert(!snip_tail_matches(L"me\u0302me", 5, L"me", 2, true));
    assert(!snip_tail_matches(L"\u043fme", 3, L"me", 2, true));
    assert(!snip_tail_matches(L"\u03b1me", 3, L"me", 2, true));
    assert(!snip_tail_matches(L"\u0639me", 3, L"me", 2, true));
    assert(!snip_tail_matches(L"\u4e2dme", 3, L"me", 2, true));
    assert(!snip_tail_matches(L"\u3042me", 3, L"me", 2, true));
    assert(!snip_tail_matches(L"\ud55cme", 3, L"me", 2, true));
    assert(!snip_tail_matches(L"\uff21me", 3, L"me", 2, true));
    assert(!snip_tail_matches(L"\ufd50me", 3, L"me", 2, true));

    // Non-ASCII spaces, punctuation, math operators, and emoji remain boundaries.
    assert(snip_tail_matches(L"\u00abme", 3, L"me", 2, true));
    assert(snip_tail_matches(L"\u2019me", 3, L"me", 2, true));
    assert(snip_tail_matches(L"\u2014me", 3, L"me", 2, true));
    assert(snip_tail_matches(L"\u00a0me", 3, L"me", 2, true));
    assert(snip_tail_matches(L"\u00d7me", 3, L"me", 2, true));
    assert(snip_tail_matches(L"\u3000me", 3, L"me", 2, true));
    assert(snip_tail_matches(L"\u3002me", 3, L"me", 2, true));
    assert(snip_tail_matches(L"\uff0cme", 3, L"me", 2, true));
    const wchar_t emoji_me[] = { 0xD83Du, 0xDE00u, L'm', L'e' };
    assert(snip_tail_matches(emoji_me, 4, L"me", 2, true));
    const wchar_t math_a_me[] = { 0xD835u, 0xDC1Au, L'm', L'e' };
    assert(!snip_tail_matches(math_a_me, 4, L"me", 2, true));

    // The bounded tail only ever matches at the caret, never in the middle.
    assert(snip_tail_matches(L"prefix ;sig", 11, L";sig", 4, false));
    assert(snip_tail_matches(L";sig", 4, L";sig", 4, true));
    assert(snip_tail_matches(L";sig", 4, L";sig", 4, false));
    assert(!snip_tail_matches(L"omw", 3, L"omw", 3, false));
}

static void test_unescape(void) {
    char out[64];
    size_t n = 0u;
    assert(snip_unescape("a\\tb\\nc\\\\d\\r", 12u, out, sizeof(out), &n));
    assert(n == 8u);
    assert(memcmp(out, "a\tb\nc\\d\r", 8u) == 0);
    assert(snip_unescape("no escapes", 10u, out, sizeof(out), &n) && n == 10u && memcmp(out, "no escapes", 10u) == 0);
    assert(snip_unescape("bad\\q", 5u, out, sizeof(out), &n) && n == 5u && memcmp(out, "bad\\q", 5u) == 0);
    assert(!snip_unescape("abc", 3u, out, 2u, &n));
}

static void test_text_supported(void) {
    assert(snip_text_supported("plain text", 10u, false));
    assert(snip_text_supported("plain text", 10u, true));
    assert(!snip_text_supported("line\nbreak", 10u, false));
    assert(snip_text_supported("line\nbreak", 10u, true));
    assert(!snip_text_supported("line\rbreak", 10u, false));
    assert(snip_text_supported("line\rbreak", 10u, true));
    assert(!snip_text_supported("tab\there", 8u, true));
    assert(!snip_text_supported("bell\a", 5u, true));
    assert(!snip_text_supported("del\x7f", 4u, true));
    assert(snip_text_supported(NULL, 0u, false));
    assert(!snip_text_supported(NULL, 1u, false));
}

static void test_template_needle(void) {
    assert(snip_mem_contains("x {clipboard} y", 15u, "{clipboard}"));
    assert(!snip_mem_contains("x {cursor} y", 12u, "{clipboard}"));
    assert(!snip_mem_contains("", 0u, "{clipboard}"));
}

static void test_utf16_batching(void) {
    SnipKeyEvent ev[8];
    uint32_t pos = 0u;
    uint32_t n = 0u;

    // Empty input and invalid arguments.
    assert(snip_next_utf16_batch(L"", 0u, &pos, ev, 4u, &n) && pos == 0u && n == 0u);
    assert(snip_next_utf16_batch(NULL, 0u, &pos, ev, 4u, &n) && pos == 0u && n == 0u);
    assert(!snip_next_utf16_batch(NULL, 1u, &pos, ev, 4u, &n));
    assert(!snip_next_utf16_batch(L"a", 1u, &pos, ev, 1u, &n));
    pos = 2u;
    assert(!snip_next_utf16_batch(L"a", 1u, &pos, ev, 4u, &n));

    // Surrogate pair sitting right on a batch boundary is deferred whole to the next batch.
    // "abc" (3) + U+1F600 (0xD83D 0xDE00) + "z" (1) with max_events = 4:
    // batch 1 must stop after "abc" (3), batch 2 emits [0xD83D, 0xDE00, 'z'].
    const wchar_t emoji_str[] = { L'a', L'b', L'c', 0xD83Du, 0xDE00u, L'z' };
    pos = 0u;
    assert(snip_next_utf16_batch(emoji_str, 6u, &pos, ev, 4u, &n));
    assert(n == 3u && pos == 3u);
    assert(ev[0].kind == SNIP_KEY_UNICODE && ev[0].u16 == L'a');
    assert(ev[1].kind == SNIP_KEY_UNICODE && ev[1].u16 == L'b');
    assert(ev[2].kind == SNIP_KEY_UNICODE && ev[2].u16 == L'c');
    assert(snip_next_utf16_batch(emoji_str, 6u, &pos, ev, 4u, &n));
    assert(n == 3u && pos == 6u);
    assert(ev[0].kind == SNIP_KEY_UNICODE && ev[0].u16 == 0xD83Du);
    assert(ev[1].kind == SNIP_KEY_UNICODE && ev[1].u16 == 0xDE00u);
    assert(ev[2].kind == SNIP_KEY_UNICODE && ev[2].u16 == L'z');

    // Minimum batch size (max_events = 2) still makes progress on back-to-back surrogate pairs.
    const wchar_t two_emoji[] = { 0xD83Du, 0xDE80u, 0xD83Cu, 0xDF89u };
    pos = 0u;
    assert(snip_next_utf16_batch(two_emoji, 4u, &pos, ev, 2u, &n));
    assert(n == 2u && pos == 2u && ev[0].u16 == 0xD83Du && ev[1].u16 == 0xDE80u);
    assert(snip_next_utf16_batch(two_emoji, 4u, &pos, ev, 2u, &n));
    assert(n == 2u && pos == 4u && ev[0].u16 == 0xD83Cu && ev[1].u16 == 0xDF89u);

    // Exact fit at the end of a 64-event (128-INPUT) batch keeps a pair together when starting at 63.
    wchar_t big[65];
    for (uint32_t i = 0u; i < 63u; i++) big[i] = L'x';
    big[63] = 0xD83Du;
    big[64] = 0xDE00u;
    SnipKeyEvent big_ev[64];
    pos = 0u;
    assert(snip_next_utf16_batch(big, 65u, &pos, big_ev, 64u, &n));
    assert(n == 63u && pos == 63u);
    assert(snip_next_utf16_batch(big, 65u, &pos, big_ev, 64u, &n));
    assert(n == 2u && pos == 65u && big_ev[0].u16 == 0xD83Du && big_ev[1].u16 == 0xDE00u);

    // CRLF, bare CR and bare LF each collapse to a single SNIP_KEY_RETURN, including at boundaries.
    const wchar_t nl[] = L"a\r\nb\nc\rd\r\n";
    pos = 0u;
    assert(snip_next_utf16_batch(nl, 10u, &pos, ev, 2u, &n));
    assert(n == 2u && pos == 3u);
    assert(ev[0].kind == SNIP_KEY_UNICODE && ev[0].u16 == L'a');
    assert(ev[1].kind == SNIP_KEY_RETURN);
    assert(snip_next_utf16_batch(nl, 10u, &pos, ev, 8u, &n));
    assert(n == 6u && pos == 10u);
    assert(ev[0].kind == SNIP_KEY_UNICODE && ev[0].u16 == L'b');
    assert(ev[1].kind == SNIP_KEY_RETURN);
    assert(ev[2].kind == SNIP_KEY_UNICODE && ev[2].u16 == L'c');
    assert(ev[3].kind == SNIP_KEY_RETURN);
    assert(ev[4].kind == SNIP_KEY_UNICODE && ev[4].u16 == L'd');
    assert(ev[5].kind == SNIP_KEY_RETURN);

    // Unpaired surrogates, C0 controls (including tab) and DEL are rejected.
    const wchar_t lone_hi[] = { 0xD83Du };
    const wchar_t hi_ascii[] = { 0xD83Du, L'a' };
    const wchar_t hi_hi[] = { 0xD83Du, 0xD83Du };
    const wchar_t lone_lo[] = { 0xDE00u };
    pos = 0u;
    assert(!snip_next_utf16_batch(lone_hi, 1u, &pos, ev, 4u, &n));
    assert(!snip_next_utf16_batch(hi_ascii, 2u, &pos, ev, 4u, &n));
    assert(!snip_next_utf16_batch(hi_hi, 2u, &pos, ev, 4u, &n));
    assert(!snip_next_utf16_batch(lone_lo, 1u, &pos, ev, 4u, &n));
    assert(!snip_next_utf16_batch(L"a\tb", 3u, &pos, ev, 4u, &n));
    assert(!snip_next_utf16_batch(L"a\x7f", 2u, &pos, ev, 4u, &n));
}
int main(void) {
    test_exe_policy();
    test_keyword_ascii();
    test_tail_match();
    test_unescape();
    test_text_supported();
    test_template_needle();
    test_utf16_batching();
    return 0;
}
