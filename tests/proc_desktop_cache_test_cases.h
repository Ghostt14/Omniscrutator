// .desktop target cache and OsLinProcIndex parity tests included by tests/proc_desktop_linux_test.c.
#pragma once

static void set_old_mtime(const char *path, time_t sec) {
    struct timespec ts[2] = { { sec, 123456L }, { sec, 123456L } }, sl = { 0, 5000000L };
    for (int i = 0; i < 4; i++) {
        struct stat st;
        assert(utimensat(AT_FDCWD, path, ts, 0) == 0 && stat(path, &st) == 0);
        if (st.st_ctim.tv_nsec != 0) return;
        nanosleep(&sl, NULL);
    }
    sl = (struct timespec){ 2, 50000000L };
    nanosleep(&sl, NULL);
}

static uint64_t run_scan_expect(const char *proc, const Gui2LinuxAppDir *dir, uint8_t *buf, size_t cap,
                                uint64_t want_hits, uint64_t want_misses) {
    uint64_t h0, m0, h1, m1;
    os_lin_desktop_cache_stats(&h0, &m0, NULL);
    memset(buf, 0, cap);
    uint64_t n = os_lin_running_apps_from(proc, dir, 1, geteuid(), getpid(), buf, cap);
    os_lin_desktop_cache_stats(&h1, &m1, NULL);
    assert(h1 - h0 == want_hits && m1 - m0 == want_misses);
    return n;
}

static void test_desktop_target_cache(void) {
    char base[] = "/tmp/sb-desktop-cache-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char apps[320], proc[320], pdir[360], pcomm[400], file[400], hid[400], tmp[400];
    snprintf(apps, sizeof(apps), "%s/applications", base);
    snprintf(proc, sizeof(proc), "%s/proc", base);
    snprintf(pdir, sizeof(pdir), "%s/5150", proc);
    snprintf(pcomm, sizeof(pcomm), "%s/comm", pdir);
    snprintf(file, sizeof(file), "%s/org.example.Alpha.desktop", apps);
    snprintf(hid, sizeof(hid), "%s/org.example.Hidden.desktop", apps);
    snprintf(tmp, sizeof(tmp), "%s/.tmp.desktop", apps);
    assert(mkdir(apps, 0700) == 0 && mkdir(proc, 0700) == 0 && mkdir(pdir, 0700) == 0);
    write_file(pcomm, "sbalpha\n");

    struct timespec now;
    assert(clock_gettime(CLOCK_REALTIME, &now) == 0);
    time_t old1 = now.tv_sec - 120, old2 = now.tv_sec - 60;
    const char *b_alpha = "[Desktop Entry]\nType=Application\nName=A\nExec=/usr/bin/sbalpha\n";
    const char *b_beta  = "[Desktop Entry]\nType=Application\nName=A\nExec=/usr/bin/sbbeta1\n";
    const char *b_hide  = "[Desktop Entry]\nType=Application\nName=A\nExec=/usr/bin/sbalpha\nHidden=true\n";
    assert(strlen(b_alpha) == strlen(b_beta));
    Gui2LinuxAppDir dir = { .prio = 0 };
    snprintf(dir.dir, sizeof(dir.dir), "%s", apps);
    uint8_t buf[4096];

    // 1. Cold miss then warm hit for both positive and negative (Hidden=true) entries.
    write_file(file, b_alpha); set_old_mtime(file, old1);
    write_file(hid, b_hide);   set_old_mtime(hid, old1);
    assert(run_scan_expect(proc, &dir, buf, sizeof(buf), 0u, 2u) > 0u);
    assert(strstr((char *)buf, "Alpha.desktop") && !strstr((char *)buf, "Hidden.desktop"));
    assert(run_scan_expect(proc, &dir, buf, sizeof(buf), 2u, 0u) > 0u);
    assert(strstr((char *)buf, "Alpha.desktop") && !strstr((char *)buf, "Hidden.desktop"));
    // 2. Size change (same old mtime), 3. same-size mtime change, 4. inode change (rename).
    write_file(file, b_hide); set_old_mtime(file, old1);
    assert(run_scan_expect(proc, &dir, buf, sizeof(buf), 1u, 1u) == 0u);
    write_file(file, b_beta); set_old_mtime(file, old1);
    assert(run_scan_expect(proc, &dir, buf, sizeof(buf), 1u, 1u) == 0u);
    write_file(file, b_alpha); set_old_mtime(file, old2);
    assert(run_scan_expect(proc, &dir, buf, sizeof(buf), 1u, 1u) > 0u);
    write_file(tmp, b_beta); set_old_mtime(tmp, old2);
    assert(rename(tmp, file) == 0);
    assert(run_scan_expect(proc, &dir, buf, sizeof(buf), 1u, 1u) == 0u);
    // 5. Recent in-place rewrites (mtime within 2 s) are never cached.
    write_file(file, b_alpha);
    assert(run_scan_expect(proc, &dir, buf, sizeof(buf), 1u, 1u) > 0u);
    write_file(file, b_beta);
    assert(run_scan_expect(proc, &dir, buf, sizeof(buf), 1u, 1u) == 0u);
    rm_rf(base);

    // 6. Settle predicate, 2,048-entry bound, LRU eviction, and clean free.
    struct timespec ref = { 1000, 500 };
    struct stat st = { .st_mode = S_IFREG | 0644, .st_dev = 1, .st_ino = 1, .st_size = 10,
                       .st_mtim = { 990, 0 }, .st_ctim = { 990, 0 } };
    assert(os_lin_stat_is_cacheable(&st, &ref));
    st.st_mtim = (struct timespec){ 999, 0 };  assert(!os_lin_stat_is_cacheable(&st, &ref));
    st.st_mtim = (struct timespec){ 1005, 0 }; assert(!os_lin_stat_is_cacheable(&st, &ref));
    st.st_mtim = (struct timespec){ 990, 0 };
    st.st_ctim = (struct timespec){ 999, 0 };  assert(!os_lin_stat_is_cacheable(&st, &ref));
    st.st_ctim = (struct timespec){ 999, 1 };  assert(os_lin_stat_is_cacheable(&st, &ref));
    st.st_ctim = (struct timespec){ 1001, 1 }; assert(!os_lin_stat_is_cacheable(&st, &ref));

    OsLinDesktopCache dc = OS_LIN_DESKTOP_CACHE_INIT;
    OsLinAppTarget tgt = { .kind = OS_LIN_TARGET_BIN, .value = "app", .wm_class = "App" }, out;
    char key[64];
    bool valid = false;
    for (size_t i = 0; i < OS_LIN_DESKTOP_CACHE_CAP; i++) {
        size_t kl = (size_t)snprintf(key, sizeof(key), "/usr/share/applications/a%zu.desktop", i);
        os_lin_desktop_cache_put(&dc, key, kl, os_lin_fnv1a_bytes((uint8_t *)key, kl), &st, true, &tgt, OS_LIN_ALIAS_NONE);
    }
    const char *k0 = "/usr/share/applications/a0.desktop", *k1 = "/usr/share/applications/a1.desktop";
    const char *kx = "/usr/share/applications/extra.desktop";
    assert(os_lin_desktop_cache_lookup(&dc, k0, strlen(k0), os_lin_fnv1a_bytes((const uint8_t *)k0, strlen(k0)), &st, &out, NULL, &valid) && valid && strcmp(out.value, "app") == 0);
    os_lin_desktop_cache_put(&dc, kx, strlen(kx), os_lin_fnv1a_bytes((const uint8_t *)kx, strlen(kx)), &st, false, NULL, OS_LIN_ALIAS_NONE);
    assert(dc.count == OS_LIN_DESKTOP_CACHE_CAP);
    assert(!os_lin_desktop_cache_lookup(&dc, k1, strlen(k1), os_lin_fnv1a_bytes((const uint8_t *)k1, strlen(k1)), &st, &out, NULL, &valid));
    assert(os_lin_desktop_cache_lookup(&dc, k0, strlen(k0), os_lin_fnv1a_bytes((const uint8_t *)k0, strlen(k0)), &st, &out, NULL, &valid) && valid);
    os_lin_desktop_cache_clear(&dc);
    assert(dc.count == 0u && dc.buckets == NULL);

    // 7. Parity: OsLinProcIndex and os_lin_any_proc_matches_target match os_lin_proc_matches_app.
    OsLinProcName procs[] = {
        { .exe_base = "chrome", .exe_path = "/opt/google/chrome/chrome", .comm = "chrome" },
        { .exe_base = "chrome", .exe_path = "/opt/google/chrome-beta/chrome", .flatpak_id = "com.google.ChromeDev" },
        { .comm = "soffice.bin" },
        { .comm = "123456789012345", .cmd_base = "123456789012345_full" },
        { .exe_base = "MyTool", .snap_pkg = "mytool-snap" },
    };
    OsLinAppTarget tgts[] = {
        { .kind = OS_LIN_TARGET_BIN, .value = "google-chrome-stable" },
        { .kind = OS_LIN_TARGET_BIN, .value = "google-chrome-beta" },
        { .kind = OS_LIN_TARGET_BIN, .value = "libreoffice24.8" },
        { .kind = OS_LIN_TARGET_BIN, .value = "123456789012345" },
        { .kind = OS_LIN_TARGET_BIN, .value = "123456789012345_full" },
        { .kind = OS_LIN_TARGET_NONE, .wm_class = "mytool" },
        { .kind = OS_LIN_TARGET_NONE, .wm_class = "mytool", .is_sandbox_wrapper = true },
        { .kind = OS_LIN_TARGET_BIN, .value = "chrome", .is_self = true },
        { .kind = OS_LIN_TARGET_FLATPAK, .value = "com.google.ChromeDev" },
        { .kind = OS_LIN_TARGET_SNAP, .value = "mytool-snap" },
        { .kind = OS_LIN_TARGET_SNAP, .value = "other" },
    };
    OsLinProcIndex idx;
    size_t np = sizeof(procs) / sizeof(procs[0]);
    assert(os_lin_proc_index_init(&idx, procs, np));
    for (size_t i = 0; i < sizeof(tgts) / sizeof(tgts[0]); i++) {
        bool want = false;
        for (size_t j = 0; j < np; j++) if (os_lin_proc_matches_app(&procs[j], &tgts[i])) want = true;
        OsLinLauncherAlias al = tgts[i].kind == OS_LIN_TARGET_BIN ? os_lin_classify_launcher_alias(tgts[i].value) : OS_LIN_ALIAS_NONE;
        assert(os_lin_any_proc_matches_target(procs, np, &tgts[i]) == want);
        assert(os_lin_proc_index_matches(&idx, &tgts[i], al) == want);
    }
}
