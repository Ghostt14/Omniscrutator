// Additional unit tests included by tests/os_linux_test.c (#113, #114, #115, #133, #143, #144).
#pragma once

static int     g_color_events = 0;
static int32_t g_color_menu   = 0;
static int32_t g_color_val    = 0;

static void wait_color_event(int prev, int32_t *menu_out, int32_t *val_out) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    pthread_mutex_lock(&g_ev_mu);
    while (g_color_events <= prev) {
        int rc = pthread_cond_timedwait(&g_ev_cv, &g_ev_mu, &ts);
        CHECK(rc == 0);
    }
    *menu_out = g_color_menu;
    *val_out = g_color_val;
    pthread_mutex_unlock(&g_ev_mu);
}

// ---- #113 & #133: Clipboard MIME priority & dedup hash resets ----
static void test_clip_mime_and_recopy(const char *root) {
    char bin[256], imgs[256], png[256], logp[256], script[1024];
    snprintf(bin, sizeof(bin), "%s/mbin", root);
    snprintf(imgs, sizeof(imgs), "%s/mimgs", root);
    snprintf(png, sizeof(png), "%s/small.png", root);
    snprintf(logp, sizeof(logp), "%s/wl.log", root);
    CHECK(mkdir(bin, 0700) == 0);
    CHECK(mkdir(imgs, 0700) == 0);
    write_fake_png(png, 64u, 12, 34);

    // Fake wl-paste driven by SB_TYPES, SB_TEXT, SB_PNG, SB_EMPTY.
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ \"$1\" = \"--list-types\" ]; then\n"
             "  if [ -n \"$SB_EMPTY\" ]; then exit 1; fi\n"
             "  printf '%%b' \"$SB_TYPES\"\n"
             "  exit 0\n"
             "fi\n"
             "printf '%%s\\n' \"$*\" >> '%s'\n"
             "case \"$*\" in\n"
             "  *image/png*) exec /bin/cat \"$SB_PNG\" ;;\n"
             "  *text/plain*|*UTF8_STRING*) printf '%%s' \"$SB_TEXT\" ;;\n"
             "  *) printf '<img src=bad>' ;;\n"
             "esac\n", logp);
    write_script(bin, "wl-paste", script);
    setenv("PATH", bin, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-none", 1);
    unsetenv("DISPLAY");
    unsetenv("SB_EMPTY");
    setenv("SB_PNG", png, 1);

    uint8_t buf[512], out[512];
    char logbuf[1024];

    // #113: image/png + text/html (no text/plain) is NOT read as text; image poll records the PNG.
    setenv("SB_TYPES", "text/html\\ntext/_moz_htmlcontext\\nimage/png\\n", 1);
    setenv("SB_TEXT", "", 1);
    unlink(logp);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) == 0u);
    uint64_t n = switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out));
    CHECK(n > 0);
    out[n] = '\0';
    CHECK(strstr((char *)out, "\t12\t34\t64") != NULL);

    // #113: text/plain;charset=utf-8 + text/html requests explicit plain-text MIME type.
    setenv("SB_TYPES", "text/html\\ntext/plain\\ntext/plain;charset=utf-8\\n", 1);
    setenv("SB_TEXT", "first", 1);
    unlink(logp);
    sleep_ms(140);
    n = switchblade_mac_clipboard_poll(1, buf, sizeof(buf));
    CHECK(n == 5u && memcmp(buf, "first", 5) == 0);
    CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) > 0);
    CHECK(strstr(logbuf, "--type text/plain;charset=utf-8") != NULL);

    // Same text without any intervening change is deduplicated.
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);

    // #133: text -> image -> same text records the text again (and the image again!).
    setenv("SB_TYPES", "image/png\\n", 1);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) > 0u);

    setenv("SB_TYPES", "text/plain\\n", 1);
    setenv("SB_TEXT", "first", 1);
    sleep_ms(140);
    n = switchblade_mac_clipboard_poll(1, buf, sizeof(buf));
    CHECK(n == 5u && memcmp(buf, "first", 5) == 0);

    // #133: text -> empty clipboard -> same text records the text again.
    setenv("SB_EMPTY", "1", 1);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    unsetenv("SB_EMPTY");
    sleep_ms(140);
    n = switchblade_mac_clipboard_poll(1, buf, sizeof(buf));
    CHECK(n == 5u && memcmp(buf, "first", 5) == 0);

    // #133: text -> concealed secret -> same text records the text again (never the secret).
    setenv("SB_TYPES", "text/plain\\nx-kde-passwordManagerHint\\n", 1);
    setenv("SB_TEXT", "top-secret", 1);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    setenv("SB_TYPES", "text/plain\\n", 1);
    setenv("SB_TEXT", "first", 1);
    sleep_ms(140);
    n = switchblade_mac_clipboard_poll(1, buf, sizeof(buf));
    CHECK(n == 5u && memcmp(buf, "first", 5) == 0);

    // #113 + #133: simultaneous text/plain + image/png does not ping-pong or double-record.
    setenv("SB_TYPES", "text/plain\\nimage/png\\n", 1);
    setenv("SB_TEXT", "cell", 1);
    sleep_ms(140);
    n = switchblade_mac_clipboard_poll(1, buf, sizeof(buf));
    CHECK(n == 4u && memcmp(buf, "cell", 4) == 0);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);

    // Empty text/plain alongside image/png falls through to the PNG.
    setenv("SB_TEXT", "", 1);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) > 0u);

    // #113: text/uri-list alone is not recorded as plain text.
    setenv("SB_TYPES", "text/uri-list\\n", 1);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);

    // Truncated TARGETS (>= 4096 bytes) fails closed so a trailing concealment marker is never missed.
    {
        char big_types[4300];
        size_t pos = (size_t)snprintf(big_types, sizeof(big_types), "text/plain\n");
        while (pos + 40u < 4160u) {
            pos += (size_t)snprintf(big_types + pos, sizeof(big_types) - pos, "application/x-pad-target-0123456789\n");
        }
        snprintf(big_types + pos, sizeof(big_types) - pos, "x-kde-passwordManagerHint\n");
        setenv("SB_TYPES", big_types, 1);
        setenv("SB_TEXT", "hidden-secret", 1);
        unlink(logp);
        sleep_ms(140);
        CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
        CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) == 0u);
    }

    unsetenv("SB_TYPES");
    unsetenv("SB_TEXT");
    unsetenv("SB_PNG");
    printf("PASS test_clip_mime_and_recopy\n");
}

// ---- #114: Session-aware Color Picker & fallback ----
static void test_color_picker(const char *root) {
    char bin[256], rt[256], hdir[256], hsock[256], logp[256], script[512];
    snprintf(bin, sizeof(bin), "%s/cpbin", root);
    snprintf(rt, sizeof(rt), "%s/cprt", root);
    snprintf(hdir, sizeof(hdir), "%s/hypr/inst1", rt);
    snprintf(hsock, sizeof(hsock), "%s/.socket.sock", hdir);
    snprintf(logp, sizeof(logp), "%s/cp.log", root);
    CHECK(mkdir(bin, 0700) == 0);
    CHECK(os_lin_mkdir_p_0700(hdir));

    snprintf(script, sizeof(script),
             "#!/bin/sh\nprintf 'hp:%%s\\n' \"$*\" >> '%s'\n"
             "if [ -n \"$SB_HP_OK\" ]; then echo '#112233'; exit 0; fi\n"
             "if [ -n \"$SB_HP_CANCEL\" ]; then exit 0; fi\n"
             "if [ -n \"$SB_HP_CANCEL_2\" ]; then exit 2; fi\n"
             "exit 1\n", logp);
    write_script(bin, "hyprpicker", script);
    snprintf(script, sizeof(script),
             "#!/bin/sh\nprintf 'zn\\n' >> '%s'\n"
             "if [ -n \"$SB_ZN_CANCEL\" ]; then exit 1; fi\n"
             "echo 'rgb(17, 34, 51)'\n", logp);
    write_script(bin, "zenity", script);

    setenv("PATH", bin, 1);
    setenv("XDG_RUNTIME_DIR", rt, 1);
    unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
    unsetenv("XDG_CURRENT_DESKTOP");
    unsetenv("SB_HP_OK");
    unsetenv("SB_HP_CANCEL");
    unsetenv("SB_HP_CANCEL_2");
    unsetenv("SB_ZN_CANCEL");

    int32_t menu = 0, val = 0;
    char logbuf[256];

    // Non-Hyprland Wayland: skips hyprpicker, uses zenity, parses rgb(r, g, b).
    setenv("WAYLAND_DISPLAY", "wayland-0", 1);
    unsetenv("DISPLAY");
    unlink(logp);
    int prev = g_color_events;
    CHECK(switchblade_mac_pick_color(1) == 1u);
    wait_color_event(prev, &menu, &val);
    CHECK(menu == GUI2_MENU_COLOR_PICKED && val == 0x112233);
    CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) > 0);
    CHECK(strcmp(logbuf, "zn\n") == 0);

    // X11 with stale HYPRLAND_INSTANCE_SIGNATURE (no socket, no Wayland): skips hyprpicker.
    unsetenv("WAYLAND_DISPLAY");
    setenv("XDG_SESSION_TYPE", "x11", 1);
    setenv("DISPLAY", ":99", 1);
    setenv("HYPRLAND_INSTANCE_SIGNATURE", "inst1", 1);
    unlink(logp);
    prev = g_color_events;
    CHECK(switchblade_mac_pick_color(1) == 1u);
    wait_color_event(prev, &menu, &val);
    CHECK(menu == GUI2_MENU_COLOR_PICKED && val == 0x112233);
    CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) > 0 && strcmp(logbuf, "zn\n") == 0);

    // Hyprland with real socket: runs hyprpicker WITHOUT -n; if it fails (exit 1), falls back to zenity.
    int sfd = bind_unix(hsock);
    setenv("WAYLAND_DISPLAY", "wayland-0", 1);
    setenv("XDG_SESSION_TYPE", "wayland", 1);
    unlink(logp);
    prev = g_color_events;
    CHECK(switchblade_mac_pick_color(1) == 1u);
    wait_color_event(prev, &menu, &val);
    CHECK(menu == GUI2_MENU_COLOR_PICKED && val == 0x112233);
    CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) > 0);
    CHECK(strcmp(logbuf, "hp:\nzn\n") == 0);

    // Hyprland success: uses hyprpicker directly without -n and does not invoke zenity.
    setenv("SB_HP_OK", "1", 1);
    unlink(logp);
    prev = g_color_events;
    CHECK(switchblade_mac_pick_color(1) == 1u);
    wait_color_event(prev, &menu, &val);
    CHECK(menu == GUI2_MENU_COLOR_PICKED && val == 0x112233);
    CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) > 0 && strcmp(logbuf, "hp:\n") == 0);
    unsetenv("SB_HP_OK");

    // Hyprland user cancel (exit 0, empty stdout, hyprpicker <= 0.4.5): does NOT fall through to zenity.
    setenv("SB_HP_CANCEL", "1", 1);
    unlink(logp);
    prev = g_color_events;
    CHECK(switchblade_mac_pick_color(1) == 1u);
    wait_color_event(prev, &menu, &val);
    CHECK(menu == GUI2_MENU_COLOR_CANCELLED);
    CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) > 0 && strcmp(logbuf, "hp:\n") == 0);
    unsetenv("SB_HP_CANCEL");

    // #809: Hyprland user cancel (exit 2, hyprpicker >= 0.4.6): does NOT fall through to zenity.
    setenv("SB_HP_CANCEL_2", "1", 1);
    unlink(logp);
    prev = g_color_events;
    CHECK(switchblade_mac_pick_color(1) == 1u);
    wait_color_event(prev, &menu, &val);
    CHECK(menu == GUI2_MENU_COLOR_CANCELLED);
    CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) > 0 && strcmp(logbuf, "hp:\n") == 0);
    unsetenv("SB_HP_CANCEL_2");

    // Dialog cancel (zenity exit 1): stops and does not launch gpick.
    close(sfd);
    unlink(hsock);
    unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf 'gp\\n' >> '%s'\necho '#abcdef'\n", logp);
    write_script(bin, "gpick", script);
    setenv("SB_ZN_CANCEL", "1", 1);
    unlink(logp);
    prev = g_color_events;
    CHECK(switchblade_mac_pick_color(1) == 1u);
    wait_color_event(prev, &menu, &val);
    CHECK(menu == GUI2_MENU_COLOR_CANCELLED);
    CHECK(read_file_str(logp, logbuf, sizeof(logbuf)) > 0 && strcmp(logbuf, "zn\n") == 0);
    unsetenv("SB_ZN_CANCEL");
    unsetenv("XDG_SESSION_TYPE");
    printf("PASS test_color_picker\n");
}

// ---- #115, #143, #144: $TERMINAL splitting, AppImage ARGV0 stripping, and open_url length ----
static void test_spawn_env_terminal_and_url(const char *root) {
    char bin[256], outp[256], script[512], buf[8192];
    snprintf(bin, sizeof(bin), "%s/tbin", root);
    snprintf(outp, sizeof(outp), "%s/out.txt", root);
    CHECK(mkdir(bin, 0700) == 0);

    // #143: ARGV0/APPIMAGE/APPDIR/OWD are stripped from spawned children, while parent keeps APPIMAGE.
    setenv("ARGV0", "/tmp/sb.AppImage", 1);
    setenv("APPIMAGE", "/tmp/sb.AppImage", 1);
    setenv("APPDIR", "/tmp/.mount_sb", 1);
    setenv("OWD", "/tmp", 1);

    snprintf(script, sizeof(script),
             "#!/bin/sh\nprintf 'A=%%s|I=%%s|D=%%s|O=%%s' \"${ARGV0-}\" \"${APPIMAGE-}\" \"${APPDIR-}\" \"${OWD-}\" > '%s'\n",
             outp);
    write_script(bin, "dump-env", script);
    setenv("PATH", bin, 1);

    char *dargv[] = { (char *)"dump-env", NULL };
    unlink(outp);
    CHECK(gui2_linux_spawn_detached(dargv));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strcmp(buf, "A=|I=|D=|O=") == 0);

    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, dargv, NULL, false, 1u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strcmp(buf, "A=|I=|D=|O=") == 0);

    char *rargv[] = { (char *)"/bin/sh", (char *)"-c",
                      (char *)"printf 'A=%s|I=%s' \"${ARGV0-}\" \"${APPIMAGE-}\"", NULL };
    Gui2LinuxChildOpts opts = { .timeout_ms = 2000 };
    int code = 127;
    CHECK(gui2_linux_run_child(rargv, &opts, buf, sizeof(buf), &code) > 0 && code == 0);
    CHECK(strcmp(buf, "A=|I=") == 0);
    CHECK(getenv("APPIMAGE") && strcmp(getenv("APPIMAGE"), "/tmp/sb.AppImage") == 0);
    unsetenv("ARGV0");
    unsetenv("APPIMAGE");
    unsetenv("APPDIR");
    unsetenv("OWD");

    // #115: os_lin_has_terminal and exec_in_terminal split $TERMINAL args cleanly and fall back.
    snprintf(script, sizeof(script),
             "#!/bin/sh\nfor a in \"$@\"; do printf '[%%s]' \"$a\"; done > '%s'\n", outp);
    write_script(bin, "myterm", script);
    setenv("TERMINAL", "myterm --single-instance --title 'hello world'", 1);
    CHECK(os_lin_has_terminal());
    char *cargv[] = { (char *)"htop", NULL };
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, cargv, NULL, true, 1u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0);
    CHECK(strcmp(buf, "[--single-instance][--title][hello world][-e][htop]") == 0);

    // Invalid $TERMINAL (and shell metacharacters) falls back to foot without running a shell.
    char pwn[256];
    snprintf(pwn, sizeof(pwn), "%s/pwned", root);
    write_script(bin, "foot", script);
    setenv("WAYLAND_DISPLAY", "wayland-0", 1);
    char bad_term[384];
    snprintf(bad_term, sizeof(bad_term), "/nonexistent/term; /bin/touch %s", pwn);
    setenv("TERMINAL", bad_term, 1);
    CHECK(os_lin_has_terminal());
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, cargv, NULL, true, 1u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strcmp(buf, "[htop]") == 0);
    CHECK(access(pwn, F_OK) != 0);
    unsetenv("TERMINAL");

    // #874: xfce4-terminal uses -x so multi-word argv is not rejected as unknown options.
    write_script(bin, "xfce4-terminal", script);
    char *xargv[] = { (char *)"tool", (char *)"--tree", NULL };
    setenv("TERMINAL", "xfce4-terminal", 1);
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, xargv, NULL, true, 2u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0);
    CHECK(strcmp(buf, "[-x][tool][--tree]") == 0);
    char xfce_full[384];
    snprintf(xfce_full, sizeof(xfce_full), "%s/xfce4-terminal --disable-server", bin);
    setenv("TERMINAL", xfce_full, 1);
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, xargv, NULL, true, 2u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0);
    CHECK(strcmp(buf, "[--disable-server][-x][tool][--tree]") == 0);
    unsetenv("TERMINAL");

    // #1057: mate-terminal and terminator also take -x for multi-word argv.
    const char *xterms[2] = { "mate-terminal", "terminator" };
    for (int i = 0; i < 2; i++) {
        write_script(bin, xterms[i], script);
        setenv("TERMINAL", xterms[i], 1);
        unlink(outp);
        CHECK(os_lin_spawn_detached_exec(NULL, xargv, NULL, true, 2u));
        CHECK(wait_for_file(outp, 2000));
        CHECK(read_file_str(outp, buf, sizeof(buf)) > 0);
        CHECK(strcmp(buf, "[-x][tool][--tree]") == 0);
    }
    unsetenv("TERMINAL");

    // #1056: ptyxis is discovered when it is the only terminal on PATH and uses -- before argv.
    char pbin[256];
    snprintf(pbin, sizeof(pbin), "%s/pbin", root);
    CHECK(mkdir(pbin, 0700) == 0);
    write_script(pbin, "ptyxis", script);
    setenv("PATH", pbin, 1);
    CHECK(os_lin_has_terminal());
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, xargv, NULL, true, 2u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0);
    CHECK(strcmp(buf, "[--][tool][--tree]") == 0);
    setenv("TERMINAL", "ptyxis --new-window", 1);
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, xargv, NULL, true, 2u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0);
    CHECK(strcmp(buf, "[--new-window][--][tool][--tree]") == 0);
    unsetenv("TERMINAL");

    // #1271: xfce4-terminal, mate-terminal, terminator, and x-terminal-emulator are discovered when alone on PATH.
    const char *solo_terms[4] = { "xfce4-terminal", "mate-terminal", "terminator", "x-terminal-emulator" };
    const char *solo_want[4] = { "[-x][tool][--tree]", "[-x][tool][--tree]", "[-x][tool][--tree]", "[-e][tool][--tree]" };
    for (int i = 0; i < 4; i++) {
        char sbin[256];
        snprintf(sbin, sizeof(sbin), "%s/sbin%d", root, i);
        CHECK(mkdir(sbin, 0700) == 0);
        write_script(sbin, solo_terms[i], script);
        setenv("PATH", sbin, 1);
        CHECK(os_lin_has_terminal());
        unlink(outp);
        CHECK(os_lin_spawn_detached_exec(NULL, xargv, NULL, true, 2u));
        CHECK(wait_for_file(outp, 2000));
        CHECK(read_file_str(outp, buf, sizeof(buf)) > 0);
        CHECK(strcmp(buf, solo_want[i]) == 0);
    }
    setenv("PATH", bin, 1);

    // #144: switchblade_mac_open_url passes URLs up to 4095 bytes intact and rejects >=4096 / NUL.
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$1\" > '%s'\n", outp);
    write_script(bin, "xdg-open", script);
    char url[4200];
    const char *prefix = "https://example.com/search?q=";
    size_t plen = strlen(prefix);
    memcpy(url, prefix, plen);
    memset(url + plen, 'a', 4095u - plen);
    url[4095] = '\0';

    unlink(outp);
    CHECK(switchblade_mac_open_url((const uint8_t *)url, 1500u) == 1u);
    CHECK(wait_for_file(outp, 2000));
    sleep_ms(30);
    CHECK(read_file_str(outp, buf, sizeof(buf)) == 1500u && memcmp(buf, url, 1500u) == 0);

    unlink(outp);
    CHECK(switchblade_mac_open_url((const uint8_t *)url, 4095u) == 1u);
    CHECK(wait_for_file(outp, 2000));
    sleep_ms(30);
    CHECK(read_file_str(outp, buf, sizeof(buf)) == 4095u && memcmp(buf, url, 4095u) == 0);

    url[4095] = 'b';
    unlink(outp);
    CHECK(switchblade_mac_open_url((const uint8_t *)url, 4096u) == 0u);
    CHECK(switchblade_mac_open_url((const uint8_t *)"https://a\0b", 11u) == 0u);
    CHECK(switchblade_mac_open_url((const uint8_t *)"", 0u) == 0u);
    sleep_ms(50);
    CHECK(access(outp, F_OK) != 0);

    // #880: switchblade_mac_open_url reports immediate non-zero xdg-open / gio exits as 0,
    // while keeping a long-running opener (e.g. a browser that stays open) as 1.
    write_script(bin, "xdg-open", "#!/bin/sh\nexit 4\n");
    CHECK(switchblade_mac_open_url((const uint8_t *)"foo://x", 7u) == 0u);
    write_script(bin, "xdg-open", "#!/bin/sh\nexit 3\n");
    CHECK(switchblade_mac_open_url((const uint8_t *)"foo://x", 7u) == 0u);
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$1\" > '%s'\n/bin/sleep 0.6\nexit 0\n", outp);
    write_script(bin, "xdg-open", script);
    unlink(outp);
    CHECK(switchblade_mac_open_url((const uint8_t *)"https://example.com", 19u) == 1u);
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) == 19u && strcmp(buf, "https://example.com") == 0);
    char xdg_path[384];
    snprintf(xdg_path, sizeof(xdg_path), "%s/xdg-open", bin);
    unlink(xdg_path);
    write_script(bin, "gio", "#!/bin/sh\nexit 4\n");
    CHECK(switchblade_mac_open_url((const uint8_t *)"foo://x", 7u) == 0u);
    write_script(bin, "gio", "#!/bin/sh\nexit 0\n");
    CHECK(switchblade_mac_open_url((const uint8_t *)"https://example.com", 19u) == 1u);

    printf("PASS test_spawn_env_terminal_and_url\n");
}

// Minimal Wayland server that answers wl_display.sync and advertises no data-control globals
// (matching GNOME/Mutter) to test the real libwayland-client focus-steal guard in os_linux_clip_watch.h.
static void *nodc_wl_server_main(void *arg) {
    int lfd = *(int *)arg;
    struct pollfd pfd = { .fd = lfd, .events = POLLIN };
    if (poll(&pfd, 1, 2000) <= 0) return NULL;
    int cfd = accept(lfd, NULL, NULL);
    if (cfd < 0) return NULL;
    uint8_t buf[256];
    size_t have = 0;
    for (;;) {
        struct pollfd cp = { .fd = cfd, .events = POLLIN };
        if (poll(&cp, 1, 1000) <= 0) break;
        ssize_t n = recv(cfd, buf + have, sizeof(buf) - have, 0);
        if (n <= 0) break;
        have += (size_t)n;
        size_t off = 0;
        while (have - off >= 8u) {
            uint32_t obj = 0, sz_op = 0;
            memcpy(&obj, buf + off, 4);
            memcpy(&sz_op, buf + off + 4, 4);
            uint32_t sz = sz_op >> 16, op = sz_op & 0xFFFFu;
            if (sz < 8u || sz > sizeof(buf) || have - off < sz) break;
            if (obj == 1u && op == 0u && sz >= 12u) { // wl_display.sync(new_id callback)
                uint32_t cb = 0;
                memcpy(&cb, buf + off + 8, 4);
                uint32_t rep[6] = {
                    cb, (12u << 16) | 0u, 0u, // wl_callback.done
                    1u, (12u << 16) | 1u, cb, // wl_display.delete_id
                };
                (void)send(cfd, rep, sizeof(rep), MSG_NOSIGNAL);
            }
            off += sz;
        }
        if (off > 0 && off < have) memmove(buf, buf + off, have - off);
        have -= off;
    }
    close(cfd);
    return NULL;
}

static void test_wayland_no_data_control_guard(const char *root) {
    char rt[256], bin[256], imgs[256], logp[256], sockp[256], script[512];
    snprintf(rt, sizeof(rt), "%s/wlrt", root);
    snprintf(bin, sizeof(bin), "%s/wlbin", root);
    snprintf(imgs, sizeof(imgs), "%s/wlimgs", root);
    snprintf(logp, sizeof(logp), "%s/wlp.log", root);
    snprintf(sockp, sizeof(sockp), "%s/wayland-nodc", rt);
    CHECK(mkdir(rt, 0700) == 0 && mkdir(bin, 0700) == 0 && mkdir(imgs, 0700) == 0);

    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "printf '%%s\\n' \"$*\" >> '%s'\n"
             "if [ \"$1\" = \"--list-types\" ]; then printf 'text/plain;charset=utf-8\\n'; exit 0; fi\n"
             "printf '%%s' \"$SB_NODC_TEXT\"\n", logp);
    write_script(bin, "wl-paste", script);

    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    struct sockaddr_un sun = { 0 };
    sun.sun_family = AF_UNIX;
    CHECK(strlen(sockp) < sizeof(sun.sun_path));
    memcpy(sun.sun_path, sockp, strlen(sockp) + 1);
    CHECK(bind(lfd, (struct sockaddr *)&sun, sizeof(sun)) == 0 && listen(lfd, 2) == 0);

    pthread_t th;
    CHECK(pthread_create(&th, NULL, nodc_wl_server_main, &lfd) == 0);

    setenv("PATH", bin, 1);
    setenv("XDG_RUNTIME_DIR", rt, 1);
    setenv("WAYLAND_DISPLAY", "wayland-nodc", 1);
    unsetenv("DISPLAY");
    unsetenv("SWITCHBLADE_WL_PASTE_POLL");
    setenv("SB_NODC_TEXT", "nodc-hello", 1);

    uint8_t buf[128], out[256];
    unlink(logp);
    sleep_ms(135);
    // Initial probe + second tick inside the 30s backoff must both skip spawning wl-paste.
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(access(logp, F_OK) != 0);

    // Explicit user-triggered read still works.
    CHECK(switchblade_mac_read_clipboard(1, buf, sizeof(buf)) == 10u && memcmp(buf, "nodc-hello", 10) == 0);

    // Explicit opt-in re-enables periodic polling.
    setenv("SWITCHBLADE_WL_PASTE_POLL", "1", 1);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 10u && memcmp(buf, "nodc-hello", 10) == 0);
    unsetenv("SWITCHBLADE_WL_PASTE_POLL");

    // Nonexistent Wayland socket (no live compositor) still falls back to wl-paste polling.
    setenv("WAYLAND_DISPLAY", "wayland-missing-sock", 1);
    setenv("SB_NODC_TEXT", "fallback-ok", 1);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 11u && memcmp(buf, "fallback-ok", 11) == 0);

    pthread_join(th, NULL);
    close(lfd);
    unlink(sockp);
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("XDG_RUNTIME_DIR");
    printf("PASS test_wayland_no_data_control_guard\n");
}

static void write_raw_bytes(const char *path, const uint8_t *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        CHECK(w > 0);
        off += (size_t)w;
    }
    close(fd);
}

// ---- #653 & #654: 256 KiB poll boundary (no truncated prefix) and X11 STRING Latin-1 -> UTF-8 ----
static void test_clip_oversize_and_x11_string(const char *root) {
    char bin[256], imgs[256], png[256], payload[256], utf8p[256];
    snprintf(bin, sizeof(bin), "%s/xbin", root);
    snprintf(imgs, sizeof(imgs), "%s/ximgs", root);
    snprintf(png, sizeof(png), "%s/x.png", root);
    snprintf(payload, sizeof(payload), "%s/x.bin", root);
    snprintf(utf8p, sizeof(utf8p), "%s/x.utf8", root);
    CHECK(mkdir(bin, 0700) == 0);
    CHECK(mkdir(imgs, 0700) == 0);
    write_fake_png(png, 64u, 8, 8);

    const char *script =
        "#!/bin/sh\n"
        "case \"$*\" in\n"
        "  *\"-t TARGETS\"*) printf '%b' \"$SB_X_TARGETS\" ;;\n"
        "  *\"-t image/png\"*) exec /bin/cat \"$SB_X_PNG\" ;;\n"
        "  *\"-t UTF8_STRING\"*) exec /bin/cat \"$SB_X_UTF8_FILE\" ;;\n"
        "  *\"-t STRING\"*) exec /bin/cat \"$SB_X_FILE\" ;;\n"
        "  *) exit 1 ;;\n"
        "esac\n";
    write_script(bin, "xclip", script);
    setenv("PATH", bin, 1);
    unsetenv("WAYLAND_DISPLAY");
    setenv("DISPLAY", ":99", 1);
    setenv("SB_X_PNG", png, 1);
    setenv("SB_X_FILE", payload, 1);
    setenv("SB_X_UTF8_FILE", utf8p, 1);

    // #653: exact 256 KiB succeeds; 256 KiB + 1 is never returned as a 256 KiB prefix.
    const size_t max_bytes = 262144u;
    const size_t poll_cap = max_bytes + 5u; // matches CLIP_POLL_CAP
    uint8_t *src = (uint8_t *)malloc(poll_cap + 4u);
    uint8_t *buf = (uint8_t *)malloc(poll_cap);
    uint8_t out[256];
    CHECK(src != NULL && buf != NULL);
    memset(src, 'a', poll_cap + 4u);

    setenv("SB_X_TARGETS", "UTF8_STRING\\n", 1);
    write_raw_bytes(utf8p, src, max_bytes);
    sleep_ms(140);
    uint64_t n = switchblade_mac_clipboard_poll(1, buf, max_bytes + 1u);
    CHECK(n == max_bytes && buf[0] == 'a' && buf[max_bytes - 1u] == 'a' && buf[max_bytes] == '\0');

    // 256 KiB + 1 with cap = 262145 (max_out = 262144) is rejected without storing a prefix,
    // and paired image/png does not fall through to clipboard_poll_image.
    src[max_bytes] = 'Z';
    write_raw_bytes(utf8p, src, max_bytes + 1u);
    setenv("SB_X_TARGETS", "UTF8_STRING\\nimage/png\\n", 1);
    memset(buf, 'x', 8);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, max_bytes + 1u) == 0u);
    CHECK(buf[0] == '\0');
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);

    // Exact 256 KiB after an oversized copy still records (dedup hash was not poisoned).
    setenv("SB_X_TARGETS", "UTF8_STRING\\n", 1);
    write_raw_bytes(utf8p, src, max_bytes);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, max_bytes + 1u) == max_bytes);

    // With CLIP_POLL_CAP (262149), 1..4 trailing bytes past 256 KiB surface as > 262144 so Blood
    // rejects them, and anything past max_out (262148) is rejected directly by poll.
    src[max_bytes] = 'Z';
    write_raw_bytes(utf8p, src, max_bytes + 1u);
    sleep_ms(140);
    n = switchblade_mac_clipboard_poll(1, buf, poll_cap);
    CHECK(n == max_bytes + 1u && buf[max_bytes] == 'Z');

    src[max_bytes] = 0xC3u; src[max_bytes + 1u] = 0xA9u; // U+00E9
    write_raw_bytes(utf8p, src, max_bytes + 2u);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, poll_cap) == max_bytes + 2u);

    src[max_bytes] = 0xF0u; src[max_bytes + 1u] = 0x9Fu;
    src[max_bytes + 2u] = 0x98u; src[max_bytes + 3u] = 0x80u; // U+1F600
    write_raw_bytes(utf8p, src, max_bytes + 4u);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, poll_cap) == max_bytes + 4u);

    memset(src, 'a', poll_cap);
    write_raw_bytes(utf8p, src, poll_cap);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, poll_cap) == 0u);

    // Follow-up short copy still records.
    write_raw_bytes(utf8p, (const uint8_t *)"after", 5u);
    sleep_ms(140);
    n = switchblade_mac_clipboard_poll(1, buf, poll_cap);
    CHECK(n == 5u && memcmp(buf, "after", 5u) == 0);

    // #654: X11 STRING is ISO-8859-1 (Latin-1), converted to UTF-8 without splitting code points.
    const uint8_t cafe_l1[] = { 0x63u, 0x61u, 0x66u, 0xE9u };
    const uint8_t cafe_u8[] = { 0x63u, 0x61u, 0x66u, 0xC3u, 0xA9u };
    setenv("SB_X_TARGETS", "STRING\\n", 1);
    write_raw_bytes(payload, cafe_l1, sizeof(cafe_l1));
    uint8_t pbuf[4096];
    sleep_ms(140);
    n = switchblade_mac_read_clipboard_for_paste(1, pbuf, sizeof(pbuf));
    CHECK(n == sizeof(cafe_u8) && memcmp(pbuf, cafe_u8, sizeof(cafe_u8)) == 0 && pbuf[n] == '\0');

    // Capacity boundaries on "café": cap=6 fits all 5 UTF-8 bytes + NUL; cap=5 stops before é.
    sleep_ms(140);
    n = switchblade_mac_read_clipboard_for_paste(1, pbuf, 6u);
    CHECK(n == 5u && memcmp(pbuf, cafe_u8, 5u) == 0 && pbuf[5] == '\0');
    sleep_ms(140);
    n = switchblade_mac_read_clipboard_for_paste(1, pbuf, 5u);
    CHECK(n == 3u && memcmp(pbuf, "caf", 3u) == 0 && pbuf[3] == '\0');
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, pbuf, 5u) == 0u);
    sleep_ms(140);
    n = switchblade_mac_clipboard_poll(1, pbuf, 6u);
    CHECK(n == 5u && memcmp(pbuf, cafe_u8, 5u) == 0);

    // Single high byte with cap=2 (max_out=1) cannot fit 2-byte UTF-8.
    const uint8_t one_hi[] = { 0xE9u };
    write_raw_bytes(payload, one_hi, sizeof(one_hi));
    sleep_ms(140);
    CHECK(switchblade_mac_read_clipboard_for_paste(1, pbuf, 2u) == 0u && pbuf[0] == '\0');
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, pbuf, 2u) == 0u);

    // Latin-1 range edges: 0x80, 0xBF, 0xC0, 0xFF plus ASCII.
    const uint8_t edges_l1[] = { 'A', 0x80u, 0xBFu, 0xC0u, 0xFFu, 'Z' };
    const uint8_t edges_u8[] = { 'A', 0xC2u, 0x80u, 0xC2u, 0xBFu, 0xC3u, 0x80u, 0xC3u, 0xBFu, 'Z' };
    write_raw_bytes(payload, edges_l1, sizeof(edges_l1));
    sleep_ms(140);
    n = switchblade_mac_read_clipboard_for_paste(1, pbuf, sizeof(pbuf));
    CHECK(n == sizeof(edges_u8) && memcmp(pbuf, edges_u8, sizeof(edges_u8)) == 0);

    // UTF8_STRING takes priority over STRING and is not double-encoded.
    setenv("SB_X_TARGETS", "STRING\\nUTF8_STRING\\n", 1);
    write_raw_bytes(utf8p, cafe_u8, sizeof(cafe_u8));
    sleep_ms(140);
    n = switchblade_mac_read_clipboard_for_paste(1, pbuf, sizeof(pbuf));
    CHECK(n == sizeof(cafe_u8) && memcmp(pbuf, cafe_u8, sizeof(cafe_u8)) == 0);

    // STRING whose raw bytes fit in 256 KiB but expand past CLIP_POLL_CAP in UTF-8 is rejected.
    setenv("SB_X_TARGETS", "STRING\\n", 1);
    memset(src, 0xE9, 200000u);
    write_raw_bytes(payload, src, 200000u);
    sleep_ms(140);
    CHECK(switchblade_mac_clipboard_poll(1, buf, poll_cap) == 0u);

    free(src);
    free(buf);
    unsetenv("DISPLAY");
    unsetenv("SB_X_TARGETS");
    unsetenv("SB_X_FILE");
    unsetenv("SB_X_UTF8_FILE");
    unsetenv("SB_X_PNG");
    printf("PASS test_clip_oversize_and_x11_string\n");
}

// #1055: switchblade_mac_tz_offset_s calls tzset() so runtime timezone changes take effect
// without restarting (glibc's localtime_r alone keeps the first-loaded zone).
static void test_tz_offset_refreshes(void) {
    const char *orig = getenv("TZ");
    char saved[256] = { 0 };
    bool had_orig = orig != NULL;
    if (had_orig) snprintf(saved, sizeof(saved), "%s", orig);

    if (access("/usr/share/zoneinfo/America/New_York", R_OK) == 0 &&
        access("/usr/share/zoneinfo/Asia/Tokyo", R_OK) == 0) {
        setenv("TZ", "America/New_York", 1);
        int64_t ny = switchblade_mac_tz_offset_s();
        CHECK(ny == -18000 || ny == -14400);

        setenv("TZ", "Asia/Tokyo", 1);
        int64_t tokyo = switchblade_mac_tz_offset_s();
        CHECK(tokyo == 32400);
    }
    // POSIX TZ strings work even without tzdata installed.
    setenv("TZ", "EST5", 1);
    CHECK(switchblade_mac_tz_offset_s() == -18000);
    setenv("TZ", "JST-9", 1);
    CHECK(switchblade_mac_tz_offset_s() == 32400);
    setenv("TZ", "UTC0", 1);
    CHECK(switchblade_mac_tz_offset_s() == 0);

    if (had_orig) setenv("TZ", saved, 1);
    else unsetenv("TZ");
    tzset();
    printf("PASS test_tz_offset_refreshes\n");
}
