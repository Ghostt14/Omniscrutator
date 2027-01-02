// Focused tests for Linux inotify watcher memory/scan optimizations:
// ancestor next-component filtering, O(1) slot free list + d_type walk, and
// lazy TSV/pending buffer + eviction list lifecycle. Included by watch_linux_test.c.
#pragma once

static void test_ancestor_filter_and_symlink_root(void) {
    assert(sb_watch_anc_matches("/h/.local/share", "/h/.local/share/flatpak/exports/share/applications", "flatpak"));
    assert(!sb_watch_anc_matches("/h/.local/share", "/h/.local/share/flatpak/exports/share/applications", "flat"));
    assert(!sb_watch_anc_matches("/h/.local/share", "/h/.local/share/flatpak/exports/share/applications", "flatpak2"));
    assert(!sb_watch_anc_matches("/h/.local/share", "/h/.local/share/flatpak/exports/share/applications", "recently-used.xbel"));
    assert(sb_watch_anc_matches("/h/.local/share/", "/h/.local/share/applications", "applications"));
    assert(!sb_watch_anc_matches("/h/.local/share", "/h/.local/share/applications", "applications.bak"));
    assert(sb_watch_anc_matches("/", "/var/lib/flatpak/exports/share/applications", "var"));
    assert(!sb_watch_anc_matches("/", "/var/lib/flatpak/exports/share/applications", "tmp"));
    // Non-prefix shared inode (e.g. symlinked parent) falls back conservatively.
    assert(sb_watch_anc_matches("/h/dotfiles/share", "/h/.local/share/applications", "anything"));

    char base[] = "/tmp/sb_watch_anc_XXXXXX";
    assert(mkdtemp(base) != NULL);
    char share[512], dot_apps[512], apps[640], fp_apps[640], fp_dir[640], p[WL_PATH_CAP];
    snprintf(share, sizeof(share), "%s/share", base);
    snprintf(dot_apps, sizeof(dot_apps), "%s/dot_apps", base);
    snprintf(apps, sizeof(apps), "%s/applications", share);
    snprintf(fp_dir, sizeof(fp_dir), "%s/flatpak", share);
    snprintf(fp_apps, sizeof(fp_apps), "%s/flatpak/exports/share/applications", share);
    assert(mkdir(share, 0700) == 0 && mkdir(dot_apps, 0700) == 0);

    LinuxWatch *w = make_test_watch(NULL, true);
    snprintf(w->app_dir[0], WL_PATH_CAP, "%s", fp_apps);
    snprintf(w->app_dir[1], WL_PATH_CAP, "%s", apps);
    w->app_dir_count = 2;
    sb_watch_app_attach(w, 0);
    sb_watch_app_attach(w, 1);
    assert(w->app_anchor_wd[0] > 0 && w->app_anchor_wd[0] == w->app_anchor_wd[1]);

    // Unrelated creates in share/ must not trigger an app rescan.
    snprintf(p, sizeof(p), "%s/recently-used.xbel", share);
    write_file(p, "x");
    snprintf(p, sizeof(p), "%s/flatpak-tmp", share);
    assert(mkdir(p, 0700) == 0);
    sb_watch_read_events(w);
    assert(!w->apps_dirty && w->app_wd[0] < 0 && w->app_wd[1] < 0);

    // Symlinked applications/ root (no IN_ISDIR) still attaches and marks apps_dirty.
    assert(symlink(dot_apps, apps) == 0);
    sb_watch_read_events(w);
    assert(w->apps_dirty && w->app_wd[1] > 0 && w->app_anchor_wd[1] < 0);
    assert(w->app_wd[0] < 0 && w->app_anchor_wd[0] > 0);

    // Creating the next intermediate component advances the flatpak ancestor watch.
    w->apps_dirty = false;
    int old_anc = w->app_anchor_wd[0];
    assert(mkdir(fp_dir, 0700) == 0);
    sb_watch_read_events(w);
    assert(w->apps_dirty && w->app_anchor_wd[0] > 0 && w->app_anchor_wd[0] != old_anc);
    int fp_ix = sb_watch_wd_find(w, w->app_anchor_wd[0]);
    assert(fp_ix >= 0 && strcmp(w->ents[fp_ix].path, fp_dir) == 0);

    free_test_watch(w);
    rm_rf(base);
}

static void test_slot_freelist_and_dtype_walk(void) {
    assert(sizeof(WatchEnt) <= 64u);
    char base[] = "/tmp/sb_watch_slot_XXXXXX";
    assert(mkdtemp(base) != NULL);
    char root[512], ext[512], d1[640], d2[640], d3[640], lnk[640], file[640];
    snprintf(root, sizeof(root), "%s/root", base);
    snprintf(ext, sizeof(ext), "%s/ext", base);
    snprintf(d1, sizeof(d1), "%s/a", root);
    snprintf(d2, sizeof(d2), "%s/b", root);
    snprintf(d3, sizeof(d3), "%s/c", root);
    snprintf(lnk, sizeof(lnk), "%s/linkdir", root);
    snprintf(file, sizeof(file), "%s/plain.txt", root);
    assert(mkdir(root, 0700) == 0 && mkdir(ext, 0700) == 0);
    assert(mkdir(d1, 0700) == 0 && mkdir(d2, 0700) == 0);
    assert(symlink(ext, lnk) == 0);
    write_file(file, "hello");

    LinuxWatch *w = make_test_watch(root, true);
    sb_watch_walk_root(w);
    assert(w->live_file_watches == 3 && w->ent_high == 3);
    assert(find_ent_by_path(w, lnk) < 0 && find_ent_by_path(w, file) < 0);

    // Dropping d1 puts its slot on the free list and frees its path; d3 reuses it without raising ent_high.
    int ix1 = find_ent_by_path(w, d1);
    assert(ix1 >= 0);
    assert(rmdir(d1) == 0);
    sb_watch_read_events(w);
    assert(w->ents[ix1].wd == 0 && w->ents[ix1].path == NULL && w->ent_free_head == ix1 + 1);
    assert(mkdir(d3, 0700) == 0);
    sb_watch_read_events(w);
    assert(find_ent_by_path(w, d3) == ix1 && w->ent_high == 3 && w->ent_free_head == 0);

    // Exhausting a tiny table returns -1 cleanly without touching past ent_cap.
    LinuxWatch *tiny = make_test_watch(NULL, false);
    tiny->ent_cap = 2;
    assert(watch_slot(tiny) == 0 && watch_slot(tiny) == 1 && watch_slot(tiny) == -1);
    watch_slot_release(tiny, 0);
    assert(watch_slot(tiny) == 0 && watch_slot(tiny) == -1);
    free_test_watch(tiny);

    free_test_watch(w);
    rm_rf(base);
}

static void test_lazy_buffers_and_evict_lifecycle(void) {
    char base[] = "/tmp/sb_watch_lazy_XXXXXX";
    assert(mkdtemp(base) != NULL);
    char f[WL_PATH_CAP];
    snprintf(f, sizeof(f), "%s/note.txt", base);
    write_file(f, "ok");

    // Idle watcher keeps all TSV and pending buffers unallocated.
    assert(switchblade_mac_watch_start(1u, (const uint8_t *)base, strlen(base), NULL, 0, NULL, 0) == 1u);
    pthread_mutex_lock(&g_life_mu);
    assert(g_watch != NULL);
    pthread_mutex_lock(&g_watch->mu);
    assert(g_watch->apps_buf == NULL && g_watch->files_buf == NULL);
    pthread_mutex_unlock(&g_watch->mu);
    pthread_mutex_unlock(&g_life_mu);
    uint8_t out[1024];
    assert(switchblade_mac_watch_drain_apps(1u, out, sizeof(out)) == 0u);
    assert(switchblade_mac_watch_drain_files(1u, out, sizeof(out)) == 0u);
    assert(switchblade_mac_watch_stop(1u) == 1u);

    // Direct scan_apps / flush_files / evict / purge_all with lazy allocation and overflow.
    LinuxWatch *w = make_test_watch(NULL, false);
    w->host = 1u;
    assert(!w->apps_buf && !w->apps_scratch && !w->files_buf && !w->files_scratch && !w->pending);
    g_stub_apps_tsv = "";
    scan_apps(w);
    assert(w->apps_scratch != NULL && w->apps_buf == NULL && w->apps_pending && w->apps_len == 0);

    g_stub_apps_tsv = "app\tDemo\n";
    scan_apps(w);
    assert(w->apps_buf != NULL && w->apps_len == strlen(g_stub_apps_tsv));
    evict_record(w, "/tmp/a.desktop");
    g_stub_evict_calls = 0;
    g_stub_evict_all = 0;
    g_watch = w;
    assert(switchblade_mac_watch_drain_apps(1u, out, sizeof(out)) == strlen(g_stub_apps_tsv));
    assert(g_stub_evict_calls == 1 && g_stub_evict_all == 0 && strcmp(g_stub_last_evict, "/tmp/a.desktop") == 0);
    assert(w->evict_count == 0 && w->evict[0] == NULL);

    // Overflowing evict list latches purge_all and frees all queued strings on drain.
    for (int i = 0; i <= WL_EVICT_PATHS; i++) evict_record(w, "/tmp/b.desktop");
    assert(w->purge_all && w->evict_count == WL_EVICT_PATHS);
    w->apps_pending = true;
    (void)switchblade_mac_watch_drain_apps(1u, out, sizeof(out));
    assert(g_stub_evict_all == 1 && w->evict_count == 0 && !w->purge_all);

    // Lazy pending + files_scratch + files_buf, then full-rescan record.
    queue_path(w, f);
    assert(w->pending != NULL && w->files_scratch == NULL && w->files_buf == NULL);
    flush_files(w);
    assert(w->files_scratch != NULL && w->files_buf != NULL && w->files_len > 0);
    uint64_t fn = switchblade_mac_watch_drain_files(1u, out, sizeof(out));
    assert(fn == strlen(f) + 3u && out[0] == 'U' && out[1] == '\t');
    latch_files_full(w);
    flush_files(w);
    fn = switchblade_mac_watch_drain_files(1u, out, sizeof(out));
    assert(fn == 3u && memcmp(out, "F\t\n", 3) == 0);
    g_watch = NULL;

    free_test_watch(w);
    rm_rf(base);
}

static char *make_fake_apps_tsv(size_t rows, size_t *out_len) {
    const size_t row_max = 256u;
    size_t cap = rows * row_max + 1u;
    char *buf = (char *)malloc(cap);
    assert(buf != NULL);
    size_t used = 0u;
    for (size_t i = 0u; i < rows; i++) {
        int n = snprintf(
            buf + used, cap - used,
            "/usr/share/applications/org.example.App%04zu.desktop\t"
            "/usr/share/applications/org.example.App%04zu.desktop\t"
            "/usr/share/applications\torg.example.App%04zu\tSample App %04zu\t\t"
            "alpha beta gamma delta epsilon\t3\t1\t0\t1700000000\n",
            i, i, i, i
        );
        assert(n > 0 && (size_t)n < cap - used);
        used += (size_t)n;
    }
    *out_len = used;
    return buf;
}

static size_t count_tsv_rows(const uint8_t *buf, size_t len) {
    size_t rows = 0u;
    for (size_t i = 0u; i < len; i++) {
        if (buf[i] == (uint8_t)'\n') rows++;
    }
    return rows;
}

static void test_apps_scan_capacity_and_drain(void) {
    // Matches HostReadOp.ScanApps / WatchDrainApps in src/host/host_surface.blood (#2167).
    const size_t host_cap = 1048576u;
    assert(WL_APPS_TSV_CAP == host_cap);

    LinuxWatch *w = make_test_watch(NULL, false);
    w->host = 1u;
    g_watch = w;
    atomic_store(&g_apps_wake_pending, false);

    uint8_t *out = (uint8_t *)malloc(host_cap);
    assert(out != NULL);

    // Control (< 256 KiB) and large catalogs (256 KiB to 1 MiB) drain intact on both
    // watched scans and discard-cache reloads (Reload Applications).
    const size_t counts[] = { 100u, 2000u, 4500u };
    for (size_t ci = 0u; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        size_t rows = counts[ci];
        size_t len = 0u;
        char *tsv = make_fake_apps_tsv(rows, &len);
        if (rows == 100u) assert(len < 262144u);
        if (rows == 2000u) assert(len > 262144u && len < host_cap);
        if (rows == 4500u) assert(len > 786432u && len <= host_cap);

        g_stub_apps_tsv = tsv;
        for (int reload = 0; reload <= 1; reload++) {
            g_stub_last_apps_cap = 0u;
            g_stub_notify_apps = 0;
            g_stub_evict_all = 0;
            if (reload) {
                atomic_store(&w->rescan_discard, true);
                atomic_store(&w->rescan, true);
                handle_rescan(w);
            } else {
                scan_apps(w);
            }
            assert(g_stub_last_apps_cap == host_cap);
            assert(g_stub_notify_apps == 1);

            uint64_t drained = switchblade_mac_watch_drain_apps(1u, out, host_cap);
            assert(drained == (uint64_t)len);
            assert(out[drained - 1u] == (uint8_t)'\n');
            assert(count_tsv_rows(out, (size_t)drained) == rows);
            assert(memcmp(out, tsv, len) == 0);
            assert(g_stub_evict_all == reload);
            assert(switchblade_mac_watch_drain_apps(1u, out, host_cap) == 0u);
        }
        free(tsv);
    }

    // Over-capacity snapshot (> 1 MiB) stays within 1 MiB on a complete row boundary.
    size_t over_len = 0u;
    char *over = make_fake_apps_tsv(6000u, &over_len);
    assert(over_len > host_cap && over[host_cap - 1u] != '\n');
    g_stub_apps_tsv = over;
    scan_apps(w);
    uint64_t drained = switchblade_mac_watch_drain_apps(1u, out, host_cap);
    assert(drained > 0u && drained < host_cap && out[drained - 1u] == (uint8_t)'\n');
    assert(memcmp(out, over, (size_t)drained) == 0);
    assert(memchr(over + drained, '\n', host_cap - (size_t)drained) == NULL);

    // Smaller caller drain buffer also trims cleanly on a row boundary.
    scan_apps(w);
    uint64_t small = switchblade_mac_watch_drain_apps(1u, out, 500u);
    assert(small > 0u && small <= 500u && out[small - 1u] == (uint8_t)'\n');
    assert(memcmp(out, over, (size_t)small) == 0);

    g_stub_apps_tsv = "";
    free(over);
    free(out);
    g_watch = NULL;
    free_test_watch(w);
}
