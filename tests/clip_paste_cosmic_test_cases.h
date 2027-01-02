// Included by tests/clip_paste_linux_test.c (keeps clip_paste_linux_test.c under 800 lines).
// Regression tests for #1207 and #1567: single-connection COSMIC focus-return wait against a fake
// AF_UNIX Wayland wire server, terminal Ctrl+Shift+V, XTerm Shift+Insert (#1454), and image Ctrl+V.

typedef struct {
    const char *app_id;
    bool        activated;
    bool        defer_app_id;
} CpCosmicWin;

typedef struct {
    int          lfd;
    int          wake_r;
    int          wake_w;
    pthread_t    th;
    char         path[256];
    uint32_t     info_ver;
    bool         omit_ext_list;
    bool         send_info_done;
    bool         never_send_state;
    uint32_t     state_delay_ms;
    uint32_t     app_id_after_state_ms;
    uint32_t     switch_delay_ms;
    CpCosmicWin  wins[4];
    uint32_t     n_wins;
    _Atomic int  accept_count;
    _Atomic bool sync_before_state;
} CpCosmicSrv;

static void cpwl_put_u32(uint8_t *buf, size_t *off, uint32_t v) {
    memcpy(buf + *off, &v, 4u);
    *off += 4u;
}

static void cpwl_put_str(uint8_t *buf, size_t *off, const char *s) {
    uint32_t len = (uint32_t)strlen(s) + 1u;
    cpwl_put_u32(buf, off, len);
    memcpy(buf + *off, s, len);
    *off += len;
    while ((*off & 3u) != 0u) buf[(*off)++] = 0u;
}

static void cpwl_send(int fd, uint32_t obj, uint16_t op, const uint8_t *payload, size_t plen) {
    uint8_t msg[512];
    size_t total = 8u + plen;
    CHECK(total <= sizeof(msg) && (total & 3u) == 0u);
    size_t off = 0u;
    cpwl_put_u32(msg, &off, obj);
    cpwl_put_u32(msg, &off, ((uint32_t)total << 16) | (uint32_t)op);
    if (plen > 0u) memcpy(msg + off, payload, plen);
    size_t sent = 0u;
    while (sent < total) {
        ssize_t w = send(fd, msg + sent, total - sent, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        sent += (size_t)w;
    }
}

static void cpwl_send_state(int fd, uint32_t cid, bool activated) {
    uint8_t pl[16];
    size_t o = 0u;
    if (activated) {
        cpwl_put_u32(pl, &o, 4u);
        cpwl_put_u32(pl, &o, 2u);
    } else {
        cpwl_put_u32(pl, &o, 0u);
    }
    cpwl_send(fd, cid, 8u, pl, o);
}

static void cpwl_send_app_id(int fd, uint32_t eid, const char *app_id) {
    uint8_t pl[256];
    size_t o = 0u;
    cpwl_put_str(pl, &o, app_id);
    cpwl_send(fd, eid, 3u, pl, o);
}

static bool cpwl_read_exact(int fd, uint8_t *buf, size_t n) {
    size_t got = 0u;
    while (got < n) {
        ssize_t r = recv(fd, buf + got, n - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static void cpwl_clamp_timeout(int *timeout_ms, uint64_t now_ns, uint64_t due_ns) {
    if (due_ns == 0u) return;
    int rem = 0;
    if (due_ns > now_ns) {
        uint64_t ms = (due_ns - now_ns + 999999uLL) / 1000000uLL;
        rem = ms > 1000uLL ? 1000 : (int)ms;
    }
    if (*timeout_ms < 0 || rem < *timeout_ms) *timeout_ms = rem;
}

static void *cp_cosmic_thread(void *arg) {
    CpCosmicSrv *s = (CpCosmicSrv *)arg;
    int cfd = -1;
    uint32_t reg_id = 0u, info_id = 0u, list_id = 0u, got_cosmic = 0u;
    uint32_t ext_ids[4] = { 0 }, cos_ids[4] = { 0 };
    uint64_t state_due_ns = 0u, app_id_due_ns = 0u, switch_due_ns = 0u;
    bool sent_state = false, sent_app_id = false, sent_switch = false;
    uint8_t hdr[8], body[512], pl[256];

    for (;;) {
        uint64_t now = os_lin_mono_ns();
        if (cfd >= 0) {
            if (!sent_state && !s->never_send_state && state_due_ns != 0u && now >= state_due_ns) {
                for (uint32_t i = 0u; i < s->n_wins; i++) {
                    if (cos_ids[i] != 0u) cpwl_send_state(cfd, cos_ids[i], s->wins[i].activated);
                }
                if (s->send_info_done && info_id != 0u) cpwl_send(cfd, info_id, 2u, NULL, 0u);
                sent_state = true;
                if (s->app_id_after_state_ms > 0u) {
                    app_id_due_ns = now + (uint64_t)s->app_id_after_state_ms * 1000000uLL;
                }
                if (s->switch_delay_ms > 0u) {
                    switch_due_ns = now + (uint64_t)s->switch_delay_ms * 1000000uLL;
                }
            }
            if (!sent_app_id && app_id_due_ns != 0u && now >= app_id_due_ns) {
                for (uint32_t i = 0u; i < s->n_wins; i++) {
                    if (s->wins[i].defer_app_id) cpwl_send_app_id(cfd, ext_ids[i], s->wins[i].app_id);
                }
                sent_app_id = true;
            }
            if (!sent_switch && switch_due_ns != 0u && now >= switch_due_ns && s->n_wins >= 2u) {
                if (cos_ids[0] != 0u) cpwl_send_state(cfd, cos_ids[0], false);
                if (cos_ids[1] != 0u) cpwl_send_state(cfd, cos_ids[1], true);
                sent_switch = true;
            }
        }

        int timeout_ms = 1000;
        if (cfd >= 0) {
            if (!sent_state && !s->never_send_state) cpwl_clamp_timeout(&timeout_ms, now, state_due_ns);
            if (!sent_app_id) cpwl_clamp_timeout(&timeout_ms, now, app_id_due_ns);
            if (!sent_switch) cpwl_clamp_timeout(&timeout_ms, now, switch_due_ns);
        }

        struct pollfd pfds[3] = {
            { .fd = s->wake_r, .events = POLLIN },
            { .fd = s->lfd,    .events = POLLIN },
            { .fd = cfd,       .events = POLLIN },
        };
        int pr = poll(pfds, cfd >= 0 ? 3u : 2u, timeout_ms);
        if (pr < 0 && errno == EINTR) continue;
        if (pr < 0) break;
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) break;

        if (pfds[1].revents & POLLIN) {
            int nfd = accept4(s->lfd, NULL, NULL, SOCK_CLOEXEC);
            if (nfd >= 0) {
                atomic_fetch_add(&s->accept_count, 1);
                if (cfd >= 0) close(cfd);
                cfd = nfd;
                reg_id = info_id = list_id = got_cosmic = 0u;
                memset(ext_ids, 0, sizeof(ext_ids));
                memset(cos_ids, 0, sizeof(cos_ids));
                state_due_ns = app_id_due_ns = switch_due_ns = 0u;
                sent_state = sent_app_id = sent_switch = false;
                continue;
            }
        }

        if (cfd < 0 || !(pfds[2].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        if (!cpwl_read_exact(cfd, hdr, 8u)) { close(cfd); cfd = -1; continue; }
        uint32_t obj = 0u, szop = 0u;
        memcpy(&obj, hdr, 4u);
        memcpy(&szop, hdr + 4u, 4u);
        uint32_t sz = szop >> 16;
        uint16_t op = (uint16_t)(szop & 0xFFFFu);
        if (sz < 8u || sz - 8u > sizeof(body) ||
            (sz > 8u && !cpwl_read_exact(cfd, body, sz - 8u))) {
            close(cfd);
            cfd = -1;
            continue;
        }

        if (obj == 1u && op == 0u && sz >= 12u) {
            if (s->n_wins > 0u && got_cosmic == s->n_wins && !sent_state) {
                atomic_store(&s->sync_before_state, true);
            }
            uint32_t cb = 0u;
            memcpy(&cb, body, 4u);
            size_t o = 0u;
            cpwl_put_u32(pl, &o, 1u);
            cpwl_send(cfd, cb, 0u, pl, o);
            o = 0u;
            cpwl_put_u32(pl, &o, cb);
            cpwl_send(cfd, 1u, 1u, pl, o);
        } else if (obj == 1u && op == 1u && sz >= 12u) {
            memcpy(&reg_id, body, 4u);
            if (!s->omit_ext_list) {
                size_t o = 0u;
                cpwl_put_u32(pl, &o, 10u);
                cpwl_put_str(pl, &o, "ext_foreign_toplevel_list_v1");
                cpwl_put_u32(pl, &o, 1u);
                cpwl_send(cfd, reg_id, 0u, pl, o);
            }
            if (s->info_ver > 0u) {
                size_t o = 0u;
                cpwl_put_u32(pl, &o, 11u);
                cpwl_put_str(pl, &o, "zcosmic_toplevel_info_v1");
                cpwl_put_u32(pl, &o, s->info_ver);
                cpwl_send(cfd, reg_id, 0u, pl, o);
            }
        } else if (obj == reg_id && op == 0u && sz >= 20u) {
            uint32_t name = 0u, slen = 0u, ver = 0u, nid = 0u;
            memcpy(&name, body, 4u);
            memcpy(&slen, body + 4u, 4u);
            size_t pad = (slen + 3u) & ~3u;
            if (8u + pad + 8u > sz - 8u) { close(cfd); cfd = -1; continue; }
            memcpy(&ver, body + 8u + pad, 4u);
            memcpy(&nid, body + 8u + pad + 4u, 4u);
            if (name == 11u) {
                CHECK(ver == 2u);
                info_id = nid;
            } else if (name == 10u) {
                CHECK(ver == 1u);
                list_id = nid;
                for (uint32_t i = 0u; i < s->n_wins; i++) {
                    ext_ids[i] = 0xFF000000u + i;
                    size_t o = 0u;
                    cpwl_put_u32(pl, &o, ext_ids[i]);
                    cpwl_send(cfd, list_id, 0u, pl, o);
                    if (!s->wins[i].defer_app_id) {
                        cpwl_send_app_id(cfd, ext_ids[i], s->wins[i].app_id);
                        cpwl_send(cfd, ext_ids[i], 1u, NULL, 0u);
                    }
                }
            }
        } else if (obj == info_id && op == 1u && sz >= 16u) {
            uint32_t cid = 0u, eid = 0u;
            memcpy(&cid, body, 4u);
            memcpy(&eid, body + 4u, 4u);
            for (uint32_t i = 0u; i < s->n_wins; i++) {
                if (ext_ids[i] == eid) { cos_ids[i] = cid; break; }
            }
            got_cosmic++;
            if (got_cosmic == s->n_wins && !s->never_send_state) {
                state_due_ns = os_lin_mono_ns() + (uint64_t)s->state_delay_ms * 1000000uLL;
            }
        }
    }
    if (cfd >= 0) close(cfd);
    return NULL;
}

static void cp_cosmic_start(CpCosmicSrv *s, const char *rt, const char *sock_name) {
    snprintf(s->path, sizeof(s->path), "%s/%s", rt, sock_name);
    unlink(s->path);
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(lfd >= 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    CHECK(strlen(s->path) < sizeof(sa.sun_path));
    strcpy(sa.sun_path, s->path);
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    CHECK(listen(lfd, 8) == 0);
    int wake[2];
    CHECK(pipe2(wake, O_CLOEXEC | O_NONBLOCK) == 0);
    s->lfd = lfd;
    s->wake_r = wake[0];
    s->wake_w = wake[1];
    atomic_store(&s->accept_count, 0);
    atomic_store(&s->sync_before_state, false);
    setenv("WAYLAND_DISPLAY", sock_name, 1);
    CHECK(pthread_create(&s->th, NULL, cp_cosmic_thread, s) == 0);
}

static void cp_cosmic_stop(CpCosmicSrv *s) {
    uint8_t b = 1u;
    ssize_t wr = write(s->wake_w, &b, 1u);
    (void)wr;
    pthread_join(s->th, NULL);
    close(s->wake_r);
    close(s->wake_w);
    close(s->lfd);
    unlink(s->path);
}

static void test_cosmic_focus_wait_and_chords(const char *root) {
    char bin[256], rt[256], sock_path[256], ylog[256], plog[256], img_path[256], script[512], out[256];
    snprintf(bin, sizeof(bin), "%s/bin_cf", root);
    snprintf(rt, sizeof(rt), "%s/rt_cf", root);
    snprintf(sock_path, sizeof(sock_path), "%s/yd_cf.sock", root);
    snprintf(ylog, sizeof(ylog), "%s/cf_yd.log", root);
    snprintf(plog, sizeof(plog), "%s/cf_prim.log", root);
    snprintf(img_path, sizeof(img_path), "%s/cf.png", root);
    CHECK(mkdir(bin, 0700) == 0);
    CHECK(mkdir(rt, 0700) == 0);

    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ \"$1\" = \"--help\" ]; then echo '  --sensitive  hint'; exit 0; fi\n"
             "case \" $* \" in\n"
             "  *' --primary '*) /bin/cat > '%s' ;;\n"
             "  *) /bin/cat >/dev/null ;;\n"
             "esac\n", plog);
    write_script(bin, "wl-copy", script);
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$*\" > '%s'\n", ylog);
    write_script(bin, "ydotool", script);

    static const uint8_t kPng[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    int ifd = open(img_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(ifd >= 0 && write(ifd, kPng, sizeof(kPng)) == (ssize_t)sizeof(kPng));
    close(ifd);

    int dfd = bind_unix_sock(sock_path, SOCK_DGRAM);
    setenv("PATH", bin, 1);
    unsetenv("DISPLAY");
    setenv("XDG_CURRENT_DESKTOP", "COSMIC", 1);
    unsetenv("XDG_SESSION_DESKTOP");
    setenv("XDG_RUNTIME_DIR", rt, 1);
    setenv("YDOTOOL_SOCKET", sock_path, 1);
    set_active_app(NULL, NULL, 0);

    // 1. Slow focus return (~260 ms after sync, no done) -> 1 connection, sends Ctrl+Shift+V.
    CpCosmicSrv s1 = {
        .info_ver = 2u, .state_delay_ms = 260u, .n_wins = 1u,
        .wins = { { .app_id = "com.mitchellh.ghostty", .activated = true } },
    };
    cp_cosmic_start(&s1, rt, "wl-cf-1");
    unlink(ylog);
    int prev = reset_paste_events();
    uint64_t t0 = os_lin_mono_ns();
    uint64_t t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hello", 5u, 0u);
    CHECK(t >= 2u && wait_paste_event(prev, 2000) == (int32_t)t);
    uint64_t elapsed = os_lin_mono_ns() - t0;
    cp_cosmic_stop(&s1);
    CHECK(atomic_load(&s1.accept_count) == 1 && atomic_load(&s1.sync_before_state));
    CHECK(elapsed >= 260000000uLL);
    read_file_str(ylog, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 42:1 47:1 47:0 42:0 29:0") == 0);

    // 2. #1567: delayed state (~50 ms after sync, no done) settles ~30 ms and pastes before 220 ms.
    CpCosmicSrv s2 = {
        .info_ver = 2u, .state_delay_ms = 50u, .n_wins = 1u,
        .wins = { { .app_id = "com.mitchellh.ghostty", .activated = true } },
    };
    cp_cosmic_start(&s2, rt, "wl-cf-2");
    unlink(ylog);
    prev = reset_paste_events();
    t0 = os_lin_mono_ns();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"fast", 4u, 0u);
    CHECK(t >= 2u && wait_paste_event(prev, 2000) == (int32_t)t);
    elapsed = os_lin_mono_ns() - t0;
    cp_cosmic_stop(&s2);
    CHECK(atomic_load(&s2.accept_count) == 1 && atomic_load(&s2.sync_before_state));
    CHECK(elapsed >= 70000000uLL && elapsed < 220000000uLL);
    read_file_str(ylog, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 42:1 47:1 47:0 42:0 29:0") == 0);

    // 3. #1567: self activated first (with done), then Ghostty ~60 ms later (no done), 1 connection.
    CpCosmicSrv s3 = {
        .info_ver = 2u, .send_info_done = true,
        .state_delay_ms = 20u, .switch_delay_ms = 60u, .n_wins = 2u,
        .wins = {
            { .app_id = "switchblade", .activated = true },
            { .app_id = "com.mitchellh.ghostty", .activated = false },
        },
    };
    cp_cosmic_start(&s3, rt, "wl-cf-3");
    unlink(ylog);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"sw", 2u, 0u);
    CHECK(t >= 2u && wait_paste_event(prev, 2000) == (int32_t)t);
    cp_cosmic_stop(&s3);
    CHECK(atomic_load(&s3.accept_count) == 1);
    read_file_str(ylog, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 42:1 47:1 47:0 42:0 29:0") == 0);

    // 4. #1567: app_id arriving after state(activated) resolves to Ghostty on 1 connection.
    CpCosmicSrv s4 = {
        .info_ver = 2u, .state_delay_ms = 20u, .app_id_after_state_ms = 30u, .n_wins = 1u,
        .wins = { { .app_id = "com.mitchellh.ghostty", .activated = true, .defer_app_id = true } },
    };
    cp_cosmic_start(&s4, rt, "wl-cf-4");
    unlink(ylog);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"late", 4u, 0u);
    CHECK(t >= 2u && wait_paste_event(prev, 2000) == (int32_t)t);
    cp_cosmic_stop(&s4);
    CHECK(atomic_load(&s4.accept_count) == 1);
    read_file_str(ylog, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 42:1 47:1 47:0 42:0 29:0") == 0);

    // 5. Image paste into Ghostty stays on plain Ctrl+V (#1207).
    CpCosmicSrv s5 = {
        .info_ver = 2u, .state_delay_ms = 40u, .n_wins = 1u,
        .wins = { { .app_id = "com.mitchellh.ghostty", .activated = true } },
    };
    cp_cosmic_start(&s5, rt, "wl-cf-5");
    unlink(ylog);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back_image(1u, (const uint8_t *)img_path, strlen(img_path));
    CHECK(t >= 2u && wait_paste_event(prev, 2000) == (int32_t)t);
    cp_cosmic_stop(&s5);
    CHECK(atomic_load(&s5.accept_count) == 1);
    read_file_str(ylog, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 47:1 47:0 29:0") == 0);

    // 6. XTerm on COSMIC still mirrors PRIMARY and sends Shift+Insert (#1454).
    CpCosmicSrv s6 = {
        .info_ver = 2u, .state_delay_ms = 40u, .n_wins = 1u,
        .wins = { { .app_id = "xterm", .activated = true } },
    };
    cp_cosmic_start(&s6, rt, "wl-cf-6");
    unlink(ylog);
    unlink(plog);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"xt", 2u, 0u);
    CHECK(t >= 2u && wait_paste_event(prev, 2000) == (int32_t)t);
    cp_cosmic_stop(&s6);
    CHECK(atomic_load(&s6.accept_count) == 1);
    read_file_str(plog, out, sizeof(out));
    CHECK(strcmp(out, "xt") == 0);
    read_file_str(ylog, out, sizeof(out));
    CHECK(strcmp(out, "key 42:1 110:1 110:0 42:0") == 0);

    // 7. Secret paste into XTerm on COSMIC fails closed without writing PRIMARY (#1454).
    CpCosmicSrv s7 = {
        .info_ver = 2u, .state_delay_ms = 20u, .n_wins = 1u,
        .wins = { { .app_id = "xterm", .activated = true } },
    };
    cp_cosmic_start(&s7, rt, "wl-cf-7");
    unlink(ylog);
    unlink(plog);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back_secret(1u, (const uint8_t *)"pw", 2u);
    CHECK(t >= 2u && wait_paste_event(prev, 2000) == -(int32_t)t);
    cp_cosmic_stop(&s7);
    CHECK(atomic_load(&s7.accept_count) == 1);
    CHECK(access(plog, F_OK) != 0 && access(ylog, F_OK) != 0);

    // 8. No window ever activates -> bounded 450 ms fallback on 1 connection sends Ctrl+V.
    CpCosmicSrv s8 = {
        .info_ver = 2u, .never_send_state = true, .n_wins = 1u,
        .wins = { { .app_id = "com.mitchellh.ghostty", .activated = false } },
    };
    cp_cosmic_start(&s8, rt, "wl-cf-8");
    unlink(ylog);
    prev = reset_paste_events();
    t0 = os_lin_mono_ns();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"fb", 2u, 0u);
    CHECK(t >= 2u && wait_paste_event(prev, 2000) == (int32_t)t);
    elapsed = os_lin_mono_ns() - t0;
    cp_cosmic_stop(&s8);
    CHECK(atomic_load(&s8.accept_count) == 1);
    CHECK(elapsed >= (uint64_t)OS_LIN_COSMIC_FOCUS_WAIT_NS && elapsed < 1500000000uLL);
    read_file_str(ylog, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 47:1 47:0 29:0") == 0);

    // 9. Missing protocol globals -> returns immediately without waiting 450 ms, sends Ctrl+V.
    CpCosmicSrv s9 = { .info_ver = 0u };
    cp_cosmic_start(&s9, rt, "wl-cf-9");
    unlink(ylog);
    prev = reset_paste_events();
    t0 = os_lin_mono_ns();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"ng", 2u, 0u);
    CHECK(t >= 2u && wait_paste_event(prev, 2000) == (int32_t)t);
    elapsed = os_lin_mono_ns() - t0;
    cp_cosmic_stop(&s9);
    CHECK(atomic_load(&s9.accept_count) == 1 && elapsed < 200000000uLL);
    read_file_str(ylog, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 47:1 47:0 29:0") == 0);

    close(dfd);
    unlink(sock_path);
    unsetenv("YDOTOOL_SOCKET");
    unsetenv("XDG_CURRENT_DESKTOP");
    unsetenv("WAYLAND_DISPLAY");
    assert_no_children();
    printf("PASS test_cosmic_focus_wait_and_chords\n");
}
