// Included by tests/clip_paste_linux_test.c (keeps clip_paste_linux_test.c under 800 lines).
// Regression tests for #1595: Linux AI Commands target pinning and fail-closed paste-back.

bool os_lin_active_target(OsLinActiveTarget *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&g_mu);
    if (g_self_first_count > 0) {
        g_self_first_count--;
        snprintf(out->app_id, sizeof(out->app_id), "switchblade");
        snprintf(out->app_name, sizeof(out->app_name), "Switchblade");
        out->pid = (uint64_t)getpid();
        pthread_mutex_unlock(&g_mu);
        return true;
    }
    bool ok = g_active_ok;
    if (ok) {
        snprintf(out->app_id, sizeof(out->app_id), "%s", g_active_id);
        snprintf(out->app_name, sizeof(out->app_name), "%s", g_active_name);
        out->pid = g_active_pid;
        out->window_id = g_active_win;
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

static void set_active_target(const char *id, const char *name,
                              uint64_t pid, uint64_t win, int self_first) {
    pthread_mutex_lock(&g_mu);
    g_self_first_count = self_first;
    g_active_pid = pid;
    g_active_win = win;
    if (id) {
        g_active_ok = true;
        snprintf(g_active_id, sizeof(g_active_id), "%s", id);
        snprintf(g_active_name, sizeof(g_active_name), "%s", name ? name : id);
    } else {
        g_active_ok = false;
        g_active_id[0] = '\0';
        g_active_name[0] = '\0';
    }
    pthread_mutex_unlock(&g_mu);
}

static void wait_ctx_event(int prev_count, int timeout_ms) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_REALTIME, &ts) == 0);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&g_mu);
    while (g_ctx_events == prev_count) {
        int rc = pthread_cond_timedwait(&g_cv, &g_mu, &ts);
        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&g_mu);
            fprintf(stderr, "FAIL: timed out waiting for CONTEXT_READY event\n");
            exit(1);
        }
    }
    pthread_mutex_unlock(&g_mu);
}

static void test_ai_pin_target_and_paste_back(const char *root) {
    char bin[256], clog[256], plog[256], wlog[256], script[640], out[256];
    snprintf(bin, sizeof(bin), "%s/bin_ai_pin", root);
    snprintf(clog, sizeof(clog), "%s/ai_clip.log", root);
    snprintf(plog, sizeof(plog), "%s/ai_primary.log", root);
    snprintf(wlog, sizeof(wlog), "%s/ai_wtype.log", root);
    CHECK(mkdir(bin, 0700) == 0);

    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "case \" $* \" in\n"
             "  *\" --primary \"*) /bin/cat > '%s' ;;\n"
             "  *) /bin/cat > '%s' ;;\n"
             "esac\n"
             "exit 0\n", plog, clog);
    write_script(bin, "wl-copy", script);
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$*\" > '%s'\n", wlog);
    write_script(bin, "wtype", script);

    unsetenv("XDG_CURRENT_DESKTOP");
    unsetenv("XDG_SESSION_DESKTOP");
    unsetenv("DISPLAY");
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    setenv("PATH", bin, 1);

    // 1. Unpinned / host 0 / unknown / empty / self / password manager all fail closed.
    set_active_target("code", "Code", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u) == 0u);
    CHECK(switchblade_mac_ai_paste_back(0u, (const uint8_t *)"hi", 2u) == 0u);
    CHECK(switchblade_mac_ai_pin_target(0u) == 0u);
    set_active_target(NULL, NULL, 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 0u);
    set_active_target("", "", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 0u);
    set_active_target("switchblade", "Switchblade", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 0u);
    set_active_target("code", "Code", (uint64_t)getpid(), 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 0u);
    set_active_target("org.keepassxc.KeePassXC", "KeePassXC", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 0u);
    CHECK(access(clog, F_OK) != 0 && access(wlog, F_OK) != 0);

    // 2. Pin code -> stay on code -> pastes Ctrl+V and succeeds; pin is consumed.
    set_active_target("code", "Code", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    // Wrong host ID does not paste or touch clipboard, and does not steal host 1's pin.
    CHECK(switchblade_mac_ai_paste_back(2u, (const uint8_t *)"no", 2u) == 0u);
    CHECK(access(clog, F_OK) != 0 && access(wlog, F_OK) != 0);
    int prev = reset_paste_events();
    uint64_t t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    read_file_str(wlog, out, sizeof(out));
    CHECK(strcmp(out, "-M ctrl -s 50 -k v -m ctrl") == 0);
    unlink(clog);
    unlink(wlog);
    // Consumed pin cannot be reused.
    CHECK(switchblade_mac_ai_paste_back(1u, (const uint8_t *)"again", 5u) == 0u);
    CHECK(access(clog, F_OK) != 0 && access(wlog, F_OK) != 0);

    // 3. A failed ai_pin_target clears any previous valid pin.
    set_active_target("code", "Code", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    set_active_target(NULL, NULL, 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 0u);
    set_active_target("code", "Code", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_paste_back(1u, (const uint8_t *)"stale", 5u) == 0u);
    CHECK(access(clog, F_OK) != 0 && access(wlog, F_OK) != 0);

    // 4. Pin code -> switch to foot before ai_paste_back -> rejected without clipboard write.
    set_active_target("code", "Code", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    set_active_target("foot", "foot", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u) == 0u);
    CHECK(access(clog, F_OK) != 0 && access(wlog, F_OK) != 0);

    // 5. Pin code -> schedule ai_paste_back -> switch to foot before dispatch -> -ticket, no key.
    set_active_target("code", "Code", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    prev = reset_paste_events();
    t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
    CHECK(t >= 2u);
    set_active_target("foot", "foot", 0u, 0u, 0);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)t);
    CHECK(access(wlog, F_OK) != 0);
    unlink(clog);

    // 6. Switching to a Shift+Insert terminal after scheduling must not leak into PRIMARY.
    set_active_target("code", "Code", 0u, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    prev = reset_paste_events();
    t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
    CHECK(t >= 2u);
    set_active_target("xterm", "XTerm", 0u, 0u, 0);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)t);
    CHECK(access(plog, F_OK) != 0 && access(wlog, F_OK) != 0);
    unlink(clog);

    // 7. Same app_id with different pid or window_id is rejected; matching values succeed.
    uint64_t p1 = (uint64_t)getpid() + 1000u;
    uint64_t p2 = p1 + 1u;
    set_active_target("code", "Code", p1, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    set_active_target("code", "Code", p2, 0u, 0);
    CHECK(switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u) == 0u);
    CHECK(access(clog, F_OK) != 0 && access(wlog, F_OK) != 0);

    set_active_target("code", "Code", p1, 0x101u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    set_active_target("code", "Code", p1, 0x202u, 0);
    CHECK(switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u) == 0u);
    CHECK(access(clog, F_OK) != 0 && access(wlog, F_OK) != 0);

    set_active_target("code", "Code", p1, 0x101u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    prev = reset_paste_events();
    t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    read_file_str(wlog, out, sizeof(out));
    CHECK(strcmp(out, "-M ctrl -s 50 -k v -m ctrl") == 0);
    unlink(clog);
    unlink(wlog);

    // 8. Switchblade temporarily focused at ai_paste_back while hiding:
    //    a) returns to code -> pastes.
    set_active_target("code", "Code", p1, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    set_active_target("code", "Code", p1, 0u, 2);
    prev = reset_paste_events();
    t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    CHECK(access(wlog, F_OK) == 0);
    unlink(clog);
    unlink(wlog);

    //    b) returns to foot -> no keystroke, -ticket.
    set_active_target("code", "Code", p1, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    set_active_target("foot", "foot", p2, 0u, 1);
    prev = reset_paste_events();
    t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)t);
    CHECK(access(wlog, F_OK) != 0);
    unlink(clog);

    //    c) stays on Switchblade -> no keystroke, -ticket.
    set_active_target("code", "Code", p1, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    set_active_target("switchblade", "Switchblade", (uint64_t)getpid(), 0u, 0);
    prev = reset_paste_events();
    t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)t);
    CHECK(access(wlog, F_OK) != 0);
    unlink(clog);

    //    d) becomes unknown -> no keystroke, -ticket.
    set_active_target("code", "Code", p1, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    set_active_target(NULL, NULL, 0u, 0u, 1);
    prev = reset_paste_events();
    t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)t);
    CHECK(access(wlog, F_OK) != 0);
    unlink(clog);

    // 9. Newer ai_pin_target while a paste is in flight invalidates the older dispatch.
    set_active_target("code", "Code", p1, 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    prev = reset_paste_events();
    t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"old", 3u);
    CHECK(t >= 2u);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)t);
    CHECK(access(wlog, F_OK) != 0);
    unlink(clog);

    // 10. Pre-summon capture: pinning while Switchblade is focused uses the captured target,
    //     and a newer capture invalidates an existing pin.
    set_active_target("code", "Code", p1, 0x303u, 0);
    pthread_mutex_lock(&g_mu);
    int cprev = g_ctx_events;
    pthread_mutex_unlock(&g_mu);
    CHECK(switchblade_mac_ai_capture_selection(1u) != 0u);
    wait_ctx_event(cprev, 2000);

    set_active_target("switchblade", "Switchblade", (uint64_t)getpid(), 0u, 0);
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    set_active_target("code", "Code", p1, 0x303u, 0);
    prev = reset_paste_events();
    t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"ok", 2u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    CHECK(access(wlog, F_OK) == 0);
    unlink(clog);
    unlink(wlog);

    // Newer capture invalidates the pin.
    CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
    pthread_mutex_lock(&g_mu);
    cprev = g_ctx_events;
    pthread_mutex_unlock(&g_mu);
    CHECK(switchblade_mac_ai_capture_selection(1u) != 0u);
    wait_ctx_event(cprev, 2000);
    CHECK(switchblade_mac_ai_paste_back(1u, (const uint8_t *)"stale", 5u) == 0u);
    CHECK(access(clog, F_OK) != 0 && access(wlog, F_OK) != 0);

    // 11. COSMIC single-connection focus wait verifies the pinned target before dispatching.
    {
        char rt[256], sock_path[256], ylog[256];
        snprintf(rt, sizeof(rt), "%s/ai_cosmic_rt", root);
        snprintf(sock_path, sizeof(sock_path), "%s/yd.sock", rt);
        snprintf(ylog, sizeof(ylog), "%s/ai_yd.log", root);
        CHECK(mkdir(rt, 0700) == 0);
        snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$*\" > '%s'\n", ylog);
        write_script(bin, "ydotool", script);
        int dfd = bind_unix_sock(sock_path, SOCK_DGRAM);
        setenv("XDG_CURRENT_DESKTOP", "COSMIC", 1);
        setenv("XDG_RUNTIME_DIR", rt, 1);
        setenv("YDOTOOL_SOCKET", sock_path, 1);

        // Mismatched app activates -> skip keystroke, -ticket.
        set_active_target("code", "code", 0u, 0u, 0);
        CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
        set_active_target(NULL, NULL, 0u, 0u, 0);
        CpCosmicSrv sm = {
            .info_ver = 2u, .state_delay_ms = 40u, .n_wins = 1u,
            .wins = { { .app_id = "foot", .activated = true } },
        };
        cp_cosmic_start(&sm, rt, "wl-ai-1");
        prev = reset_paste_events();
        t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
        CHECK(t >= 2u && wait_paste_event(prev, 2000) == -(int32_t)t);
        cp_cosmic_stop(&sm);
        CHECK(atomic_load(&sm.accept_count) == 1 && access(ylog, F_OK) != 0);
        unlink(clog);

        // Matching app activates -> pastes Ctrl+V, +ticket.
        set_active_target("code", "code", 0u, 0u, 0);
        CHECK(switchblade_mac_ai_pin_target(1u) == 1u);
        set_active_target(NULL, NULL, 0u, 0u, 0);
        CpCosmicSrv so = {
            .info_ver = 2u, .state_delay_ms = 40u, .n_wins = 1u,
            .wins = { { .app_id = "code", .activated = true } },
        };
        cp_cosmic_start(&so, rt, "wl-ai-2");
        prev = reset_paste_events();
        t = switchblade_mac_ai_paste_back(1u, (const uint8_t *)"hi", 2u);
        CHECK(t >= 2u && wait_paste_event(prev, 2000) == (int32_t)t);
        cp_cosmic_stop(&so);
        CHECK(atomic_load(&so.accept_count) == 1 && access(ylog, F_OK) == 0);
        unlink(clog);
        unlink(ylog);

        close(dfd);
        unsetenv("XDG_CURRENT_DESKTOP");
        unsetenv("YDOTOOL_SOCKET");
        unsetenv("XDG_RUNTIME_DIR");
    }

    // Clear active target & pin state.
    set_active_target(NULL, NULL, 0u, 0u, 0);
    (void)switchblade_mac_ai_pin_target(1u);
    assert_no_children();
    printf("PASS test_ai_pin_target_and_paste_back\n");
}
