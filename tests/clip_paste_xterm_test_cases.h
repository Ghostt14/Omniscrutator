// Included by tests/clip_paste_linux_test.c (keeps clip_paste_linux_test.c under 800 lines).
// Regression tests for #1454 (XTerm and urxvt Shift+Insert paste + PRIMARY mirroring) and
// #1452 (missing clipboard tool returns 0 on both X11 and Wayland).

static void check_chord_argv(PasteTool tool, PasteChord chord, const char *const *want, size_t want_n) {
    char *got[OS_LIN_PASTE_ARGV_CAP];
    memset(got, 0, sizeof(got));
    size_t n = os_lin_build_paste_chord_argv(tool, chord, got, OS_LIN_PASTE_ARGV_CAP);
    CHECK(n == want_n);
    CHECK(got[n] == NULL);
    for (size_t i = 0; i < want_n; i++) {
        CHECK(strcmp(got[i], want[i]) == 0);
    }
    CHECK(os_lin_build_paste_chord_argv(tool, chord, got, want_n) == 0u);
}

static void test_primary_paste_terminals(const char *root) {
    static const char *const kPrimary[] = {
        "xterm", "XTerm", "xterm.desktop", "uxterm", "UXTerm",
        "rxvt", "urxvt", "URxvt", "urxvtc", "urxvt.DESKTOP",
    };
    for (size_t i = 0; i < sizeof(kPrimary) / sizeof(kPrimary[0]); i++) {
        CHECK(os_lin_is_primary_paste_terminal(kPrimary[i]));
        CHECK(os_lin_is_terminal_app(kPrimary[i]));
    }
    static const char *const kNotPrimary[] = {
        "", "st", "st-256color", "foot", "kitty", "Alacritty",
        "org.kde.konsole", "xfce4-terminal", "mate-terminal", "firefox", "xterm-docs",
    };
    CHECK(!os_lin_is_primary_paste_terminal(NULL));
    for (size_t i = 0; i < sizeof(kNotPrimary) / sizeof(kNotPrimary[0]); i++) {
        CHECK(!os_lin_is_primary_paste_terminal(kNotPrimary[i]));
    }

    static const char *const wt_ins[] = {
        "wtype", "-M", "shift", "-s", "50", "-k", "Insert", "-m", "shift"
    };
    static const char *const yd_ins[] = { "ydotool", "key", "42:1", "110:1", "110:0", "42:0" };
    static const char *const xd_ins[] = { "xdotool", "key", "--clearmodifiers", "shift+Insert" };
    check_chord_argv(PASTE_TOOL_WTYPE, PASTE_CHORD_SHIFT_INSERT, wt_ins, 9u);
    check_chord_argv(PASTE_TOOL_YDOTOOL, PASTE_CHORD_SHIFT_INSERT, yd_ins, 6u);
    check_chord_argv(PASTE_TOOL_XDOTOOL, PASTE_CHORD_SHIFT_INSERT, xd_ins, 4u);

    char bin[256], bin_empty[256], clog[256], plog[256], klog[256], script[640], out[256];
    snprintf(bin, sizeof(bin), "%s/bin_xterm", root);
    snprintf(bin_empty, sizeof(bin_empty), "%s/bin_empty", root);
    snprintf(clog, sizeof(clog), "%s/xclip_clip.log", root);
    snprintf(plog, sizeof(plog), "%s/xclip_prim.log", root);
    snprintf(klog, sizeof(klog), "%s/xdotool_xterm.log", root);
    CHECK(mkdir(bin, 0700) == 0);
    CHECK(mkdir(bin_empty, 0700) == 0);

    // #1452: with no wl-copy/xclip/xsel on PATH, clipboard writes return 0 on X11 and Wayland.
    setenv("PATH", bin_empty, 1);
    unsetenv("WAYLAND_DISPLAY");
    setenv("DISPLAY", ":99", 1);
    CHECK(switchblade_mac_write_clipboard(1u, (const uint8_t *)"23", 2u) == 0u);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");
    CHECK(switchblade_mac_write_clipboard(1u, (const uint8_t *)"23", 2u) == 0u);

    // Fake xclip logs CLIPBOARD and PRIMARY writes separately; fake xdotool records PRIMARY state.
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "case \" $* \" in\n"
             "  *' -selection primary '*) /bin/cat > '%s' ;;\n"
             "  *) /bin/cat > '%s' ;;\n"
             "esac\n", plog, clog);
    write_script(bin, "xclip", script);
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ -f '%s' ]; then p=yes; else p=no; fi\n"
             "printf 'PRIM:%%s ARGS:%%s' \"$p\" \"$*\" > '%s'\n", plog, klog);
    write_script(bin, "xdotool", script);

    setenv("PATH", bin, 1);
    unsetenv("WAYLAND_DISPLAY");
    setenv("DISPLAY", ":99", 1);

    // XTerm and URxvt receive PRIMARY before Shift+Insert, and CLIPBOARD is also populated.
    const char *const targets[2][2] = { { "xterm", "XTerm" }, { "urxvt", "URxvt" } };
    for (int i = 0; i < 2; i++) {
        unlink(clog); unlink(plog); unlink(klog);
        set_active_app(targets[i][0], targets[i][1], 0);
        int prev = reset_paste_events();
        const char *msg = "pasted from Switchblade";
        uint64_t t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)msg, strlen(msg), 0u);
        CHECK(t >= 2u);
        CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
        read_file_str(clog, out, sizeof(out));
        CHECK(strcmp(out, msg) == 0);
        read_file_str(plog, out, sizeof(out));
        CHECK(strcmp(out, msg) == 0);
        read_file_str(klog, out, sizeof(out));
        CHECK(strcmp(out, "PRIM:yes ARGS:key --clearmodifiers shift+Insert") == 0);
    }

    // st still uses Ctrl+Shift+V and leaves PRIMARY untouched.
    unlink(clog); unlink(plog); unlink(klog);
    set_active_app("st-256color", "st-256color", 0);
    int prev = reset_paste_events();
    uint64_t t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hello", 5u, 0u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    CHECK(access(plog, F_OK) != 0);
    read_file_str(klog, out, sizeof(out));
    CHECK(strcmp(out, "PRIM:no ARGS:key --clearmodifiers ctrl+shift+v") == 0);

    // When writing PRIMARY fails, fail closed without sending Shift+Insert (no stale mouse paste).
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "case \" $* \" in\n"
             "  *' -selection primary '*) /bin/cat >/dev/null; exit 1 ;;\n"
             "  *) /bin/cat > '%s' ;;\n"
             "esac\n", clog);
    write_script(bin, "xclip", script);
    unlink(clog); unlink(plog); unlink(klog);
    set_active_app("xterm", "XTerm", 0);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"nope", 4u, 0u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)t);
    CHECK(access(klog, F_OK) != 0);

    // Secrets are never mirrored unconcealed to PRIMARY; XTerm fails closed instead.
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ \"$1\" = \"--help\" ]; then echo '  --sensitive  hint'; exit 0; fi\n"
             "case \" $* \" in\n"
             "  *' --primary '*) /bin/cat > '%s' ;;\n"
             "  *) /bin/cat > '%s' ;;\n"
             "esac\n", plog, clog);
    write_script(bin, "wl-copy", script);
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$*\" > '%s'\n", klog);
    write_script(bin, "wtype", script);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");
    unlink(clog); unlink(plog); unlink(klog);
    set_active_app("xterm", "XTerm", 0);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back_secret(1u, (const uint8_t *)"s3cr3t", 6u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)t);
    CHECK(access(plog, F_OK) != 0);
    CHECK(access(klog, F_OK) != 0);

    unsetenv("WAYLAND_DISPLAY");
    assert_no_children();
    printf("PASS test_primary_paste_terminals\n");
}
