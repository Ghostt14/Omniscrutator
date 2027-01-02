// Regression tests for #1455 (Wayland-only foot fallback on X11) and #1456 (ctl socket stealing).
#pragma once

static void test_terminal_foot_x11_vs_wayland(const char *root) {
    char bin[256], outp[256], script[512], buf[256];
    snprintf(bin, sizeof(bin), "%s/footbin", root);
    snprintf(outp, sizeof(outp), "%s/foot_out.txt", root);
    CHECK(mkdir(bin, 0700) == 0);
    snprintf(script, sizeof(script),
             "#!/bin/sh\n{ printf '%%s' \"${0##*/}\"; for a in \"$@\"; do printf '[%%s]' \"$a\"; done; } > '%s.tmp'\n"
             "/bin/mv '%s.tmp' '%s'\n", outp, outp, outp);
    write_script(bin, "foot", script);

    const char *old_path = getenv("PATH");
    char saved_path[4096] = { 0 };
    if (old_path) snprintf(saved_path, sizeof(saved_path), "%s", old_path);
    setenv("PATH", bin, 1);
    unsetenv("TERMINAL");
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("XDG_SESSION_TYPE");
    setenv("DISPLAY", ":99", 1);

    // Only foot installed on X11: no usable fallback terminal.
    CHECK(!os_lin_has_terminal());

    // Add xterm: X11 (unset or x11 XDG_SESSION_TYPE) skips foot and picks xterm.
    write_script(bin, "xterm", script);
    char *cargv[] = { (char *)"htop", NULL };
    CHECK(os_lin_has_terminal());
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, cargv, NULL, true, 1u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strcmp(buf, "xterm[-e][htop]") == 0);

    setenv("XDG_SESSION_TYPE", "x11", 1);
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, cargv, NULL, true, 1u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strcmp(buf, "xterm[-e][htop]") == 0);

    // Wayland via WAYLAND_DISPLAY still picks foot before xterm.
    unsetenv("XDG_SESSION_TYPE");
    setenv("WAYLAND_DISPLAY", "wayland-0", 1);
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, cargv, NULL, true, 1u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strcmp(buf, "foot[htop]") == 0);

    // Wayland via XDG_SESSION_TYPE=wayland also keeps foot.
    unsetenv("WAYLAND_DISPLAY");
    setenv("XDG_SESSION_TYPE", "wayland", 1);
    unlink(outp);
    CHECK(os_lin_spawn_detached_exec(NULL, cargv, NULL, true, 1u));
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strcmp(buf, "foot[htop]") == 0);

    unsetenv("WAYLAND_DISPLAY");
    unsetenv("XDG_SESSION_TYPE");
    unsetenv("DISPLAY");
    if (saved_path[0]) setenv("PATH", saved_path, 1);
    printf("PASS test_terminal_foot_x11_vs_wayland\n");
}

static void test_ctl_no_steal_live_socket(const char *root) {
    char sock[256];
    snprintf(sock, sizeof(sock), "%s/live_ctl.sock", root);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    CHECK(strlen(sock) < sizeof(addr.sun_path));
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);

    // Live listener representing the already-running instance.
    int owner = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(owner >= 0);
    CHECK(bind(owner, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(listen(owner, 8) == 0);
    struct stat st_before, st_after;
    CHECK(lstat(sock, &st_before) == 0 && S_ISSOCK(st_before.st_mode));

    // A second instance (such as `switchblade --onboarding`) must not steal or unlink it.
    CHECK(switchblade_mac_ctl_start(2, (const uint8_t *)sock, strlen(sock)) == 0u);
    CHECK(lstat(sock, &st_after) == 0 && st_after.st_ino == st_before.st_ino);
    CHECK(switchblade_mac_ctl_stop(2) == 1u);
    CHECK(lstat(sock, &st_after) == 0 && st_after.st_ino == st_before.st_ino);

    // The original listener still receives new client connections.
    int cli = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(cli >= 0 && connect(cli, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(send(cli, "hi", 2, MSG_NOSIGNAL) == 2);
    close(cli);
    bool got_hi = false;
    for (int i = 0; i < 4 && !got_hi; i++) {
        int acc = accept4(owner, NULL, NULL, SOCK_CLOEXEC);
        CHECK(acc >= 0);
        char rb[8] = { 0 };
        ssize_t r = recv(acc, rb, sizeof(rb), 0);
        close(acc);
        if (r == 2 && memcmp(rb, "hi", 2) == 0) got_hi = true;
    }
    CHECK(got_hi);

    // Simulate a crash: close listener without unlinking. Stale socket must be replaced.
    close(owner);
    CHECK(lstat(sock, &st_after) == 0 && S_ISSOCK(st_after.st_mode));
    CHECK(switchblade_mac_ctl_start(2, (const uint8_t *)sock, strlen(sock)) == 1u);
    CHECK(lstat(sock, &st_after) == 0 && S_ISSOCK(st_after.st_mode));
    CHECK(switchblade_mac_ctl_stop(2) == 1u);
    CHECK(lstat(sock, &st_after) != 0 && errno == ENOENT);

    // Non-socket file at the path must never be removed.
    char reg[256];
    snprintf(reg, sizeof(reg), "%s/not_a_sock", root);
    write_file(reg, "keep", 0600);
    CHECK(switchblade_mac_ctl_start(2, (const uint8_t *)reg, strlen(reg)) == 0u);
    CHECK(lstat(reg, &st_after) == 0 && S_ISREG(st_after.st_mode));

    printf("PASS test_ctl_no_steal_live_socket\n");
}
