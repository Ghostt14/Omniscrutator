// Included by tests/wm_linux_test.c (keeps wm_linux_test.c under 800 lines).
// Fake Wayland wire-protocol tests for COSMIC active-app detection (#1207, #1567).
#include "os_linux_wm_cosmic.h"

typedef struct {
    const char *app_id;
    uint32_t    states[4];
    uint32_t    n_states;
    bool        closed;
    bool        defer_app_id;
    bool        omit_ext_done;
} FakeCosmicWin;

typedef struct {
    int           lfd;
    int           wake_r;
    uint32_t      info_ver;
    bool          omit_ext_list;
    bool          send_info_done;
    bool          stall;
    bool          never_send_state;
    bool          clear_before_app_id;
    uint32_t      state_delay_ms;
    uint32_t      app_id_after_state_ms;
    uint32_t      switch_delay_ms;
    uint32_t      late_win_delay_ms;
    const char   *late_win_app_id;
    FakeCosmicWin wins[4];
    uint32_t      n_wins;
    _Atomic int   accept_count;
    _Atomic bool  sync_before_state;
    _Atomic bool  late_win_requested;
} FakeCosmicSrv;

static void fwl_put_u32(uint8_t *buf, size_t *off, uint32_t v) {
    memcpy(buf + *off, &v, 4u);
    *off += 4u;
}

static void fwl_put_str(uint8_t *buf, size_t *off, const char *s) {
    uint32_t len = (uint32_t)strlen(s) + 1u;
    fwl_put_u32(buf, off, len);
    memcpy(buf + *off, s, len);
    *off += len;
    while ((*off & 3u) != 0u) buf[(*off)++] = 0u;
}

static void fwl_send(int fd, uint32_t obj, uint16_t op, const uint8_t *payload, size_t plen) {
    uint8_t msg[512];
    size_t total = 8u + plen;
    assert(total <= sizeof(msg) && (total & 3u) == 0u);
    size_t off = 0u;
    fwl_put_u32(msg, &off, obj);
    fwl_put_u32(msg, &off, ((uint32_t)total << 16) | (uint32_t)op);
    if (plen > 0u) memcpy(msg + off, payload, plen);
    size_t sent = 0u;
    while (sent < total) {
        ssize_t w = send(fd, msg + sent, total - sent, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        sent += (size_t)w;
    }
}

static void fwl_send_state(int fd, uint32_t cid, const uint32_t *states, uint32_t n_states) {
    uint8_t pl[64];
    size_t o = 0u;
    fwl_put_u32(pl, &o, n_states * 4u);
    for (uint32_t k = 0u; k < n_states; k++) fwl_put_u32(pl, &o, states[k]);
    fwl_send(fd, cid, 8u, pl, o);
}

static void fwl_send_app_id(int fd, uint32_t eid, const char *app_id, bool send_done) {
    uint8_t pl[256];
    size_t o = 0u;
    fwl_put_str(pl, &o, app_id);
    fwl_send(fd, eid, 3u, pl, o);
    if (send_done) fwl_send(fd, eid, 1u, NULL, 0u);
}

static bool fwl_read_exact(int fd, uint8_t *buf, size_t n) {
    size_t got = 0u;
    while (got < n) {
        ssize_t r = recv(fd, buf + got, n - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static void fwl_clamp_timeout(int *timeout_ms, uint64_t now_ns, uint64_t due_ns) {
    if (due_ns == 0u) return;
    int rem = 0;
    if (due_ns > now_ns) {
        uint64_t ms = (due_ns - now_ns + 999999uLL) / 1000000uLL;
        rem = ms > 1000uLL ? 1000 : (int)ms;
    }
    if (*timeout_ms < 0 || rem < *timeout_ms) *timeout_ms = rem;
}

static void *fake_cosmic_thread(void *arg) {
    FakeCosmicSrv *s = (FakeCosmicSrv *)arg;
    int cfd = -1;
    uint32_t reg_id = 0u, info_id = 0u, list_id = 0u;
    uint32_t ext_ids[4] = { 0 }, cos_ids[4] = { 0 };
    uint32_t late_ext_id = 0u, got_cosmic = 0u;
    uint64_t state_due_ns = 0u, app_id_due_ns = 0u, switch_due_ns = 0u, late_due_ns = 0u;
    bool sent_state = false, sent_app_id = false, sent_switch = false, sent_late = false;
    uint8_t hdr[8], body[512], pl[256];

    for (;;) {
        uint64_t now = os_lin_mono_ns();
        if (cfd >= 0 && !s->stall) {
            if (!sent_state && !s->never_send_state && state_due_ns != 0u && now >= state_due_ns) {
                for (uint32_t i = 0u; i < s->n_wins; i++) {
                    if (cos_ids[i] != 0u) {
                        fwl_send_state(cfd, cos_ids[i], s->wins[i].states, s->wins[i].n_states);
                    }
                }
                if (s->send_info_done && info_id != 0u) fwl_send(cfd, info_id, 2u, NULL, 0u);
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
                    if (!s->wins[i].defer_app_id) continue;
                    if (s->clear_before_app_id && cos_ids[i] != 0u) {
                        fwl_send_state(cfd, cos_ids[i], NULL, 0u);
                    }
                    fwl_send_app_id(cfd, ext_ids[i], s->wins[i].app_id, !s->wins[i].omit_ext_done);
                }
                sent_app_id = true;
            }
            if (!sent_switch && switch_due_ns != 0u && now >= switch_due_ns && s->n_wins >= 2u) {
                // Deactivate win 0 and activate win 1 without sending a trailing info.done.
                uint32_t act = 2u;
                if (cos_ids[0] != 0u) fwl_send_state(cfd, cos_ids[0], NULL, 0u);
                if (cos_ids[1] != 0u) fwl_send_state(cfd, cos_ids[1], &act, 1u);
                sent_switch = true;
            }
            if (!sent_late && late_due_ns != 0u && now >= late_due_ns && list_id != 0u) {
                late_ext_id = 0xFF000000u + s->n_wins;
                size_t o = 0u;
                fwl_put_u32(pl, &o, late_ext_id);
                fwl_send(cfd, list_id, 0u, pl, o);
                fwl_send_app_id(cfd, late_ext_id, s->late_win_app_id, false);
                sent_late = true;
            }
        }

        int timeout_ms = 1000;
        if (cfd >= 0 && !s->stall) {
            if (!sent_state && !s->never_send_state) fwl_clamp_timeout(&timeout_ms, now, state_due_ns);
            if (!sent_app_id) fwl_clamp_timeout(&timeout_ms, now, app_id_due_ns);
            if (!sent_switch) fwl_clamp_timeout(&timeout_ms, now, switch_due_ns);
            if (!sent_late) fwl_clamp_timeout(&timeout_ms, now, late_due_ns);
        }

        struct pollfd pfds[3] = {
            { .fd = s->wake_r, .events = POLLIN },
            { .fd = s->lfd,    .events = POLLIN },
            { .fd = cfd,       .events = POLLIN },
        };
        nfds_t nfds = cfd >= 0 ? 3u : 2u;
        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0 && errno == EINTR) continue;
        if (pr < 0) break;
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) break;

        if (pfds[1].revents & POLLIN) {
            int nfd = accept4(s->lfd, NULL, NULL, SOCK_CLOEXEC);
            if (nfd >= 0) {
                atomic_fetch_add(&s->accept_count, 1);
                if (cfd >= 0) close(cfd);
                cfd = nfd;
                reg_id = info_id = list_id = late_ext_id = got_cosmic = 0u;
                memset(ext_ids, 0, sizeof(ext_ids));
                memset(cos_ids, 0, sizeof(cos_ids));
                state_due_ns = app_id_due_ns = switch_due_ns = late_due_ns = 0u;
                sent_state = sent_app_id = sent_switch = sent_late = false;
                continue;
            }
        }

        if (cfd < 0 || !(pfds[2].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        if (s->stall) {
            uint8_t sink[64];
            if (recv(cfd, sink, sizeof(sink), 0) <= 0) { close(cfd); cfd = -1; }
            continue;
        }
        if (!fwl_read_exact(cfd, hdr, 8u)) { close(cfd); cfd = -1; continue; }
        uint32_t obj = 0u, szop = 0u;
        memcpy(&obj, hdr, 4u);
        memcpy(&szop, hdr + 4u, 4u);
        uint32_t sz = szop >> 16;
        uint16_t op = (uint16_t)(szop & 0xFFFFu);
        if (sz < 8u || sz - 8u > sizeof(body) ||
            (sz > 8u && !fwl_read_exact(cfd, body, sz - 8u))) {
            close(cfd);
            cfd = -1;
            continue;
        }

        if (obj == 1u && op == 0u && sz >= 12u) {
            // wl_display.sync(cb): reply immediately, even when state is delayed (#1567).
            if (s->n_wins > 0u && got_cosmic == s->n_wins && !sent_state) {
                atomic_store(&s->sync_before_state, true);
            }
            uint32_t cb = 0u;
            memcpy(&cb, body, 4u);
            size_t o = 0u;
            fwl_put_u32(pl, &o, 1u);
            fwl_send(cfd, cb, 0u, pl, o);
            o = 0u;
            fwl_put_u32(pl, &o, cb);
            fwl_send(cfd, 1u, 1u, pl, o);
        } else if (obj == 1u && op == 1u && sz >= 12u) {
            // wl_display.get_registry(reg)
            memcpy(&reg_id, body, 4u);
            if (!s->omit_ext_list) {
                size_t o = 0u;
                fwl_put_u32(pl, &o, 10u);
                fwl_put_str(pl, &o, "ext_foreign_toplevel_list_v1");
                fwl_put_u32(pl, &o, 1u);
                fwl_send(cfd, reg_id, 0u, pl, o);
            }
            if (s->info_ver > 0u) {
                size_t o = 0u;
                fwl_put_u32(pl, &o, 11u);
                fwl_put_str(pl, &o, "zcosmic_toplevel_info_v1");
                fwl_put_u32(pl, &o, s->info_ver);
                fwl_send(cfd, reg_id, 0u, pl, o);
            }
        } else if (obj == reg_id && op == 0u && sz >= 20u) {
            // wl_registry.bind(name, iface, version, new_id)
            uint32_t name = 0u, slen = 0u, ver = 0u, nid = 0u;
            memcpy(&name, body, 4u);
            memcpy(&slen, body + 4u, 4u);
            size_t pad = (slen + 3u) & ~3u;
            if (8u + pad + 8u > sz - 8u) { close(cfd); cfd = -1; continue; }
            memcpy(&ver, body + 8u + pad, 4u);
            memcpy(&nid, body + 8u + pad + 4u, 4u);
            if (name == 11u) {
                assert(ver == 2u);
                info_id = nid;
            } else if (name == 10u) {
                assert(ver == 1u);
                list_id = nid;
                for (uint32_t i = 0u; i < s->n_wins; i++) {
                    ext_ids[i] = 0xFF000000u + i;
                    size_t o = 0u;
                    fwl_put_u32(pl, &o, ext_ids[i]);
                    fwl_send(cfd, list_id, 0u, pl, o);
                    if (!s->wins[i].defer_app_id) {
                        fwl_send_app_id(cfd, ext_ids[i], s->wins[i].app_id, !s->wins[i].omit_ext_done);
                    }
                    if (s->wins[i].closed) fwl_send(cfd, ext_ids[i], 0u, NULL, 0u);
                }
                if (s->late_win_delay_ms > 0u && s->late_win_app_id) {
                    late_due_ns = os_lin_mono_ns() + (uint64_t)s->late_win_delay_ms * 1000000uLL;
                }
            }
        } else if (obj == info_id && op == 1u && sz >= 16u) {
            // zcosmic_toplevel_info_v1.get_cosmic_toplevel(new_id, ext_id)
            uint32_t cid = 0u, eid = 0u;
            memcpy(&cid, body, 4u);
            memcpy(&eid, body + 4u, 4u);
            if (late_ext_id != 0u && eid == late_ext_id) {
                atomic_store(&s->late_win_requested, true);
                uint32_t act = 2u;
                fwl_send_state(cfd, cid, &act, 1u);
                continue;
            }
            for (uint32_t i = 0u; i < s->n_wins; i++) {
                if (ext_ids[i] == eid) { cos_ids[i] = cid; break; }
            }
            got_cosmic++;
            if (got_cosmic == s->n_wins && !s->never_send_state) {
                if (s->state_delay_ms == 0u) {
                    state_due_ns = os_lin_mono_ns();
                } else {
                    state_due_ns = os_lin_mono_ns() + (uint64_t)s->state_delay_ms * 1000000uLL;
                }
            }
        }
    }
    if (cfd >= 0) close(cfd);
    return NULL;
}

static bool test_cosmic_is_self(const char *app_id) {
    return app_id && strcasecmp(app_id, "switchblade") == 0;
}

static bool run_fake_cosmic_ex(const char *dir, const char *sock_name, FakeCosmicSrv *srv,
                               bool use_wait, uint32_t wait_ms, WmCosmicIgnoreFn ignore_fn,
                               char *id_out, size_t id_sz, char *name_out, size_t name_sz,
                               uint64_t *elapsed_ns_out) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, sock_name);
    unlink(path);
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(lfd >= 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    assert(strlen(path) < sizeof(sa.sun_path));
    strcpy(sa.sun_path, path);
    assert(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(lfd, 8) == 0);
    int wake[2];
    assert(pipe2(wake, O_CLOEXEC | O_NONBLOCK) == 0);

    srv->lfd = lfd;
    srv->wake_r = wake[0];
    atomic_store(&srv->accept_count, 0);
    atomic_store(&srv->sync_before_state, false);
    atomic_store(&srv->late_win_requested, false);

    setenv("XDG_RUNTIME_DIR", dir, 1);
    setenv("WAYLAND_DISPLAY", sock_name, 1);
    pthread_t th;
    assert(pthread_create(&th, NULL, fake_cosmic_thread, srv) == 0);
    uint64_t t0 = os_lin_mono_ns();
    bool ok = use_wait
        ? wm_cosmic_wait_active_app(t0 + (uint64_t)wait_ms * 1000000uLL, ignore_fn, true,
                                    id_out, id_sz, name_out, name_sz)
        : os_lin_active_app(id_out, id_sz, name_out, name_sz);
    uint64_t elapsed = os_lin_mono_ns() - t0;
    if (elapsed_ns_out) *elapsed_ns_out = elapsed;

    uint8_t b = 1u;
    ssize_t wr = write(wake[1], &b, 1u);
    (void)wr;
    pthread_join(th, NULL);
    close(wake[0]);
    close(wake[1]);
    close(lfd);
    unlink(path);
    return ok;
}

static bool run_fake_cosmic_case(const char *dir, const char *sock_name, FakeCosmicSrv *srv,
                                 char *id_out, size_t id_sz, char *name_out, size_t name_sz) {
    return run_fake_cosmic_ex(dir, sock_name, srv, false, 0u, NULL,
                              id_out, id_sz, name_out, name_sz, NULL);
}

static void test_cosmic_active_app(void) {
    char dir[] = "/tmp/sb-wm-cosmic-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
    unsetenv("SWAYSOCK");
    unsetenv("DISPLAY");
    unsetenv("XDG_SESSION_DESKTOP");
    setenv("XDG_CURRENT_DESKTOP", "COSMIC", 1);

    char id[128], name[128];
    uint64_t elapsed = 0u;

    // 1. Two toplevels, v3 advertised (client binds v2), Ghostty activated (state [0, 2]).
    FakeCosmicSrv s1 = {
        .info_ver = 3u, .send_info_done = true, .n_wins = 2u,
        .wins = {
            { .app_id = "firefox", .states = { 0u }, .n_states = 1u },
            { .app_id = "com.mitchellh.ghostty", .states = { 0u, 2u }, .n_states = 2u },
        },
    };
    assert(run_fake_cosmic_case(dir, "wl-1", &s1, id, sizeof(id), name, sizeof(name)));
    assert(strcmp(id, "com.mitchellh.ghostty") == 0 && strcmp(name, "com.mitchellh.ghostty") == 0);
    assert(atomic_load(&s1.accept_count) == 1);

    // 2. State sent without trailing info.done still resolves the activated window.
    s1.send_info_done = false;
    assert(run_fake_cosmic_case(dir, "wl-2", &s1, id, sizeof(id), name, sizeof(name)));
    assert(strcmp(id, "com.mitchellh.ghostty") == 0);
    assert(atomic_load(&s1.accept_count) == 1);

    // 3. No toplevel activated (all open toplevels reported state) -> false without waiting.
    FakeCosmicSrv s3 = {
        .info_ver = 2u, .send_info_done = true, .n_wins = 1u,
        .wins = { { .app_id = "com.mitchellh.ghostty", .states = { 0u, 4u }, .n_states = 2u } },
    };
    assert(!run_fake_cosmic_ex(dir, "wl-3", &s3, false, 0u, NULL,
                               id, sizeof(id), name, sizeof(name), &elapsed));
    assert(elapsed < 100000000uLL && atomic_load(&s3.accept_count) == 1);

    // 4. Activated toplevel already closed -> ignored without waiting.
    FakeCosmicSrv s4 = {
        .info_ver = 2u, .send_info_done = true, .n_wins = 1u,
        .wins = { { .app_id = "com.mitchellh.ghostty", .states = { 2u }, .n_states = 1u, .closed = true } },
    };
    assert(!run_fake_cosmic_ex(dir, "wl-4", &s4, false, 0u, NULL,
                               id, sizeof(id), name, sizeof(name), &elapsed));
    assert(elapsed < 100000000uLL && atomic_load(&s4.accept_count) == 1);

    // 5. Missing or v1-only protocol globals -> false immediately without waiting (both modes).
    FakeCosmicSrv s5 = { .info_ver = 1u, .send_info_done = true };
    assert(!run_fake_cosmic_ex(dir, "wl-5", &s5, false, 0u, NULL,
                               id, sizeof(id), name, sizeof(name), &elapsed));
    assert(elapsed < 100000000uLL && atomic_load(&s5.accept_count) == 1);

    FakeCosmicSrv s5b = { .info_ver = 0u };
    assert(!run_fake_cosmic_ex(dir, "wl-5b", &s5b, true, 450u, test_cosmic_is_self,
                               id, sizeof(id), name, sizeof(name), &elapsed));
    assert(elapsed < 100000000uLL && atomic_load(&s5b.accept_count) == 1);

    FakeCosmicSrv s5c = { .info_ver = 2u, .omit_ext_list = true };
    assert(!run_fake_cosmic_ex(dir, "wl-5c", &s5c, true, 450u, test_cosmic_is_self,
                               id, sizeof(id), name, sizeof(name), &elapsed));
    assert(elapsed < 100000000uLL && atomic_load(&s5c.accept_count) == 1);

    // 6. Stalled compositor -> bounded timeout, returns false without hanging.
    FakeCosmicSrv s6 = { .info_ver = 2u, .stall = true };
    assert(!run_fake_cosmic_ex(dir, "wl-6", &s6, false, 0u, NULL,
                               id, sizeof(id), name, sizeof(name), &elapsed));
    assert(elapsed >= 150000000uLL && elapsed < 1000000000uLL && atomic_load(&s6.accept_count) == 1);

    // 7. #1567: sync replies immediately with NO state; state(activated) arrives 50 ms later, no done.
    FakeCosmicSrv s7 = {
        .info_ver = 2u, .send_info_done = false, .state_delay_ms = 50u, .n_wins = 2u,
        .wins = {
            { .app_id = "firefox", .states = { 0u }, .n_states = 1u },
            { .app_id = "com.mitchellh.ghostty", .states = { 2u }, .n_states = 1u },
        },
    };
    assert(run_fake_cosmic_ex(dir, "wl-7", &s7, false, 0u, NULL,
                              id, sizeof(id), name, sizeof(name), &elapsed));
    assert(strcmp(id, "com.mitchellh.ghostty") == 0);
    assert(atomic_load(&s7.accept_count) == 1 && atomic_load(&s7.sync_before_state));
    assert(elapsed >= 40000000uLL && elapsed < 1000000000uLL);

    // 8. #1567: app_id arrives after state(activated) (without ext.done or info.done).
    FakeCosmicSrv s8 = {
        .info_ver = 2u, .send_info_done = false,
        .state_delay_ms = 25u, .app_id_after_state_ms = 30u, .n_wins = 1u,
        .wins = { {
            .app_id = "com.mitchellh.ghostty", .states = { 2u }, .n_states = 1u,
            .defer_app_id = true, .omit_ext_done = true,
        } },
    };
    assert(run_fake_cosmic_ex(dir, "wl-8", &s8, false, 0u, NULL,
                              id, sizeof(id), name, sizeof(name), &elapsed));
    assert(strcmp(id, "com.mitchellh.ghostty") == 0);
    assert(atomic_load(&s8.accept_count) == 1 && elapsed >= 45000000uLL);

    // 9. #1567: state clearing activated before app_id arrives is not picked.
    FakeCosmicSrv s9 = s8;
    s9.clear_before_app_id = true;
    assert(!run_fake_cosmic_ex(dir, "wl-9", &s9, false, 0u, NULL,
                               id, sizeof(id), name, sizeof(name), &elapsed));
    assert(atomic_load(&s9.accept_count) == 1 && elapsed < 180000000uLL);

    // 10. #1567: self activated first (with info.done), then Ghostty activated 60 ms later (no done)
    // on the same single Wayland connection.
    FakeCosmicSrv s10 = {
        .info_ver = 2u, .send_info_done = true,
        .state_delay_ms = 20u, .switch_delay_ms = 60u, .n_wins = 2u,
        .wins = {
            { .app_id = "switchblade", .states = { 2u }, .n_states = 1u },
            { .app_id = "com.mitchellh.ghostty", .states = { 0u }, .n_states = 1u },
        },
    };
    assert(run_fake_cosmic_ex(dir, "wl-10", &s10, true, 450u, test_cosmic_is_self,
                              id, sizeof(id), name, sizeof(name), &elapsed));
    assert(strcmp(id, "com.mitchellh.ghostty") == 0);
    assert(atomic_load(&s10.accept_count) == 1 && elapsed >= 70000000uLL);

    // 11. #1567: toplevel created mid-wait triggers immediate get_cosmic_toplevel + flush.
    FakeCosmicSrv s11 = {
        .info_ver = 2u, .send_info_done = false,
        .late_win_delay_ms = 40u, .late_win_app_id = "com.mitchellh.ghostty",
        .n_wins = 1u,
        .wins = { { .app_id = "switchblade", .states = { 2u }, .n_states = 1u } },
    };
    assert(run_fake_cosmic_ex(dir, "wl-11", &s11, true, 450u, test_cosmic_is_self,
                              id, sizeof(id), name, sizeof(name), &elapsed));
    assert(strcmp(id, "com.mitchellh.ghostty") == 0);
    assert(atomic_load(&s11.accept_count) == 1 && atomic_load(&s11.late_win_requested));

    // 12. Non-COSMIC desktop returns false without probing.
    setenv("XDG_CURRENT_DESKTOP", "GNOME", 1);
    setenv("WAYLAND_DISPLAY", "wl-missing", 1);
    assert(!os_lin_active_app(id, sizeof(id), name, sizeof(name)));

    unsetenv("XDG_CURRENT_DESKTOP");
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("XDG_RUNTIME_DIR");
    rmdir(dir);
}
