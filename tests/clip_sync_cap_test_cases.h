// Regression tests for #1597: clipboard_sync must match CLIP_POLL_CAP (262,149) so paused
// copies at or above 64 KiB are not recorded as new entries when recording resumes.
// Included by tests/perf_audio_linux_test.c.

static void write_clip_payload(const char *path, const uint8_t *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL);
    if (len > 0) CHECK(fwrite(data, 1, len, fp) == len);
    CHECK(fclose(fp) == 0);
}

static void test_clip_sync_cap(const char *root) {
    const size_t poll_cap = 262149u; // Matches CLIP_POLL_CAP in src/clipboard/clipboard.blood.
    const size_t max_len = 300000u;

    char bin[256], imgs[256], png[256], payload_path[256], script[1024], old_path[1024] = { 0 };
    const char *ep = getenv("PATH");
    if (ep) snprintf(old_path, sizeof(old_path), "%s", ep);
    snprintf(bin, sizeof(bin), "%s/scbin", root);
    snprintf(imgs, sizeof(imgs), "%s/scimgs", root);
    snprintf(png, sizeof(png), "%s/sc.png", root);
    snprintf(payload_path, sizeof(payload_path), "%s/sc_payload.bin", root);
    CHECK(mkdir(bin, 0700) == 0 && mkdir(imgs, 0700) == 0);
    write_fake_png(png, 8u, 8u);

    // Serve large payloads from SB_TEXT_FILE to stay clear of Linux MAX_ARG_STRLEN (128 KiB).
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ \"$1\" = \"--list-types\" ]; then\n"
             "  printf '%%b' \"$SB_TYPES\"\n"
             "  exit 0\n"
             "fi\n"
             "case \"$*\" in\n"
             "  *image/png*) exec /bin/cat \"%s\" ;;\n"
             "  *) exec /bin/cat \"$SB_TEXT_FILE\" ;;\n"
             "esac\n", png);
    write_script(bin, "wl-paste", script);

    uint8_t *payload = (uint8_t *)malloc(max_len);
    uint8_t *after = (uint8_t *)malloc(poll_cap);
    uint8_t out[512];
    CHECK(payload != NULL && after != NULL);

    bool prev_headless = g_test_headless;
    g_test_headless = false;
    g_test_gen = 0;
    g_test_exact = false;
    g_test_wl_no_dc = false;
    setenv("PATH", bin, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-sync-cap", 1);
    unsetenv("DISPLAY");
    unsetenv("SWITCHBLADE_WL_PASTE_POLL");
    setenv("SB_TYPES", "text/plain;charset=utf-8\\n", 1);
    setenv("SB_TEXT_FILE", payload_path, 1);
    sleep_ms(135);

    // 1. Exact boundary parity between sync and poll across 64 KiB and CLIP_POLL_CAP.
    const size_t lens[] = { 65535u, 65536u, 262144u, 262148u, 262149u, 300000u };
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
        size_t len = lens[i];
        memset(payload, 'a', len);
        write_clip_payload(payload_path, payload, len);
        CHECK(switchblade_mac_clipboard_sync(1) == 1u);
        sleep_ms(135);
        CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 0u);
    }

    // 2. Subsequent new copy of the same 65,536-byte length is recorded.
    memset(payload, 'a', 65536u);
    write_clip_payload(payload_path, payload, 65536u);
    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 0u);
    memset(payload, 'b', 65536u);
    write_clip_payload(payload_path, payload, 65536u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 65536u);
    CHECK(memcmp(after, payload, 65536u) == 0);

    // 3. Subsequent new copy differing only at byte 65,536 or byte 200,000 is recorded.
    const size_t tail_len = 200001u;
    memset(payload, 'a', tail_len);
    write_clip_payload(payload_path, payload, tail_len);
    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 0u);

    payload[65536u] = 'b';
    write_clip_payload(payload_path, payload, tail_len);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == tail_len);
    CHECK(after[65536u] == 'b');

    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 0u);
    payload[200000u] = 'c';
    write_clip_payload(payload_path, payload, tail_len);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == tail_len);
    CHECK(after[200000u] == 'c');

    // 4. Embedded NUL parity: full byte length is hashed in both sync and poll.
    memset(payload, 'n', 65536u);
    payload[100u] = '\0';
    payload[65535u] = 'z';
    write_clip_payload(payload_path, payload, 65536u);
    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 0u);
    payload[65535u] = 'y';
    write_clip_payload(payload_path, payload, 65536u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 65536u);
    CHECK(after[100u] == '\0' && after[65535u] == 'y');

    // 5. Oversize paused copy (300,000) must not seed the hash of its 262,148-byte prefix.
    memset(payload, 'p', 300000u);
    write_clip_payload(payload_path, payload, 300000u);
    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    write_clip_payload(payload_path, payload, 262148u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 262148u);

    // 6. Oversize paused text paired with a PNG suppresses the image fallback too.
    setenv("SB_TYPES", "text/plain;charset=utf-8\\nimage/png\\n", 1);
    memset(payload, 'q', 300000u);
    write_clip_payload(payload_path, payload, 300000u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);

    // 7. Paused image-only copy is skipped after sync.
    setenv("SB_TYPES", "image/png\\n", 1);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);

    // 8. Paused 65,536-byte copy marked sensitive stays skipped across sync and poll.
    setenv("SB_TYPES", "text/plain;charset=utf-8\\nx-kde-passwordManagerHint\\n", 1);
    memset(payload, 's', 65536u);
    write_clip_payload(payload_path, payload, 65536u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, after, poll_cap) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);

    free(after);
    free(payload);
    unsetenv("SB_TEXT_FILE");
    unsetenv("SB_TYPES");
    unsetenv("WAYLAND_DISPLAY");
    if (old_path[0]) setenv("PATH", old_path, 1);
    g_test_headless = prev_headless;
    printf("PASS test_clip_sync_cap\n");
}
