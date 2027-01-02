// Hidden-panel Metal trim and delayed timer regression tests for libs/ui/mac/{metal_mac,shell_mac}.m.
// Included by tests/shell_mac_test.m (after shell_mac_quit_test_cases.h) to stay under 800 lines.
#include <unistd.h>

extern uint32_t ui_metal_test_icon_atlas_height(UiMetal *m);
extern dispatch_semaphore_t ui_metal_test_inflight(UiMetal *m);

static void render_trim_scene(UiMetal *m, uint32_t w_pt, uint32_t h_pt,
                              const char *emoji, float emoji_pt, const char *label) {
    QuadInst quads[3];
    memset(quads, 0, sizeof(quads));
    // Base solid quad.
    quads[0].rect = (blood_f32x4){ 0.0f, 0.0f, (float)w_pt, (float)h_pt };
    quads[0].clip = quads[0].rect;
    quads[0].fill = (blood_f16x4){ (_Float16)0.2f, (_Float16)0.3f, (_Float16)0.5f, (_Float16)1.0f };
    // Overlay QUAD_FROST panel (allocates blur_tex_a / blur_tex_b).
    quads[1].rect = (blood_f32x4){ 8.0f, 8.0f, 40.0f, 40.0f };
    quads[1].clip = quads[0].rect;
    quads[1].flags = 4u | 16u;
    quads[1].border = (blood_f16x4){ (_Float16)0.0f, (_Float16)0.0f, (_Float16)0.0f, (_Float16)0.8f };
    // Overlay scroll-edge QUAD_FROST band (allocates scroll_tex via bits 8..9 -> squircle & 6).
    quads[2].rect = (blood_f32x4){ 0.0f, 0.0f, (float)w_pt, 16.0f };
    quads[2].clip = quads[0].rect;
    quads[2].flags = 4u | 16u | 0x100u;
    quads[2].border = (blood_f16x4){ (_Float16)0.0f, (_Float16)0.0f, (_Float16)0.0f, (_Float16)0.8f };

    uint32_t elen = (uint32_t)strlen(emoji);
    uint32_t llen = (uint32_t)strlen(label);
    char text[64];
    assert((size_t)elen + (size_t)llen < sizeof(text));
    memcpy(text, emoji, elen);
    memcpy(text + elen, label, llen);

    IconRun ic;
    memset(&ic, 0, sizeof(ic));
    ic.rect = (blood_f32x4){ 4.0f, 4.0f, emoji_pt, emoji_pt };
    ic.byte_off = 0u;
    ic.byte_len = elen;
    ic.kind = UI_ICON_EMOJI;
    ic.rgba[3] = 255u;

    TextRun tr;
    memset(&tr, 0, sizeof(tr));
    tr.rect = (blood_f32x4){ 8.0f, 68.0f, 80.0f, 20.0f };
    tr.clip = quads[0].rect;
    tr.byte_off = elen;
    tr.byte_len = llen;
    tr.size_milli = 14u * 16u;
    tr.rgba[0] = tr.rgba[1] = tr.rgba[2] = tr.rgba[3] = 255u;

    uint64_t ok = ui_metal_render_frame(
        m, quads, 3u, NULL, 0u, &ic, 1u, &tr, 1u,
        (const uint8_t *)text, (uint64_t)(elen + llen),
        NULL, 0u, NULL, 0u, NULL, 0u, false, 0.0f, UI_METAL_OFFSCREEN);
    assert(ok != 0u);
}

// Rasterize distinct 128x128 px symbol tiles (at 2x scale) in batches that fit one 2 MiB staging
// buffer. Each 2048 px shelf holds 15 tiles (132 px stride with the 4 px gutter).
static void fill_icon_atlas_tiles(UiMetal *m, uint32_t first_id, uint32_t count) {
    static const char k_mark[] = "switchblade.mark";
    const uint32_t k_len = (uint32_t)(sizeof(k_mark) - 1u);
    uint32_t done = 0u;
    while (done < count) {
        uint32_t batch = count - done;
        if (batch > 15u) batch = 15u;
        IconRun icons[15];
        memset(icons, 0, sizeof(icons));
        for (uint32_t i = 0u; i < batch; i++) {
            icons[i].rect = (blood_f32x4){ 0.0f, 0.0f, 64.0f, 64.0f };
            icons[i].byte_off = 0u;
            icons[i].byte_len = k_len;
            icons[i].kind = UI_ICON_SYMBOL;
            icons[i].size_milli = (uint16_t)(100u + first_id + done + i);
            icons[i].rgba[3] = 255u;
        }
        uint64_t ok = ui_metal_render_frame(
            m, NULL, 0u, NULL, 0u, icons, batch, NULL, 0u,
            (const uint8_t *)k_mark, (uint64_t)k_len,
            NULL, 0u, NULL, 0u, NULL, 0u, false, 0.0f, UI_METAL_OFFSCREEN);
        assert(ok != 0u);
        done += batch;
    }
}

static void make_trim_tmp_png(char *buf, size_t cap) {
    NSString *name = [NSString stringWithFormat:@"sb-metal-trim-%d.png", (int)getpid()];
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:name];
    int n = snprintf(buf, cap, "%s", path.UTF8String);
    assert(n > 0 && (size_t)n < cap);
    unlink(buf);
}

static void wait_for_trim_timer_clear(MacShell *s) {
    double deadline = quit_test_now_ms() + 2000.0;
    while (s->hide_trim_timer != nil && quit_test_now_ms() < deadline) {
        CFRunLoopRunResult rc = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
        if (rc == kCFRunLoopRunFinished) usleep(5000);
    }
    assert(s->hide_trim_timer == nil);
}

static void test_metal_trim_resources(void) {
    assert(!ui_metal_trim(NULL));

    char tmp_png[1024];
    make_trim_tmp_png(tmp_png, sizeof(tmp_png));

    const uint32_t W = 96u, H = 96u;
    const float sc = 2.0f;
    const size_t nb = (size_t)(W * 2u) * (size_t)(H * 2u) * 4u;
    uint8_t *before = malloc(nb);
    uint8_t *after = malloc(nb);
    assert(before && after);

    // 1. Headless renderer is never trimmed.
    UiMetal *mh = ui_metal_create(NULL, W, H, sc, true);
    assert(mh);
    render_trim_scene(mh, W, H, "\xF0\x9F\x9A\x80", 24.0f, "Hi");
    assert(!ui_metal_trim(mh));
    assert(ui_metal_save_png(mh, tmp_png));
    unlink(tmp_png);
    ui_metal_destroy(mh);

    // 2. Non-headless renderer with initial-size icon atlas (24 pt @ 2x -> 80 px tile <= 128 rows):
    //    trim drops offscreen/blur/scroll/staging, keeps the icon atlas warm and last_frame valid,
    //    and subsequent readback lazily recreates offscreen/blur/scroll with identical pixels.
    const char *rocket = "\xF0\x9F\x9A\x80"; // U+1F680
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.frame = CGRectMake(0, 0, W, H);
    UiMetal *m = ui_metal_create((__bridge void *)layer, W, H, sc, false);
    assert(m);
    render_trim_scene(m, W, H, rocket, 24.0f, "Hi");
    assert(ui_metal_test_icon_atlas_height(m) == 128u);
    assert(ui_metal_save_png(m, tmp_png));
    unlink(tmp_png);
    assert(ui_metal_read_pixels(m, before, nb) == nb);

    assert(ui_metal_trim(m));
    assert(ui_metal_trim(m)); // idempotent
    assert(ui_metal_test_icon_atlas_height(m) == 128u);
    assert(!ui_metal_save_png(m, tmp_png));
    assert(ui_metal_read_pixels(m, after, nb) == nb);
    assert(memcmp(before, after, nb) == 0);
    assert(ui_metal_evict_icon(m, (const uint8_t *)rocket, 4u) == 1u);
    ui_metal_destroy(m);

    // 3. Icon atlas stays warm at 256 and 512 rows (up to 4 MiB) and is dropped past 512 rows
    //    (1024 rows), clearing icon_map and invalidating last_frame so stale UVs cannot replay.
    const char *fire = "\xF0\x9F\x94\xA5"; // U+1F525
    CAMetalLayer *layer2 = [CAMetalLayer layer];
    layer2.frame = CGRectMake(0, 0, W, H);
    UiMetal *m2 = ui_metal_create((__bridge void *)layer2, W, H, sc, false);
    assert(m2);

    // 3a. 1 tile of 128 px (y=2 + h=128 + 4 = 134) grows atlas to 256 rows: kept warm.
    render_trim_scene(m2, W, H, fire, 64.0f, "Z");
    assert(ui_metal_test_icon_atlas_height(m2) == 256u);
    assert(ui_metal_read_pixels(m2, before, nb) == nb);
    assert(ui_metal_trim(m2));
    assert(ui_metal_test_icon_atlas_height(m2) == 256u);
    assert(!ui_metal_save_png(m2, tmp_png));
    assert(ui_metal_read_pixels(m2, after, nb) == nb);
    assert(memcmp(before, after, nb) == 0);

    // 3b. +15 tiles (16 total -> shelf 2, y=134 + h=128 + 4 = 266) grows atlas to 512 rows: kept warm.
    fill_icon_atlas_tiles(m2, 0u, 15u);
    assert(ui_metal_test_icon_atlas_height(m2) == 512u);
    assert(ui_metal_trim(m2));
    assert(ui_metal_test_icon_atlas_height(m2) == 512u);
    assert(ui_metal_evict_icon(m2, (const uint8_t *)fire, 4u) == 1u);

    // 3c. +30 tiles plus re-rasterized fire (47 total -> shelf 4, y=398 + h=128 + 4 = 530) grows
    //     atlas to 1024 rows: dropped on trim, then cleanly recreated with exact pixel parity.
    fill_icon_atlas_tiles(m2, 15u, 30u);
    render_trim_scene(m2, W, H, fire, 64.0f, "Z");
    assert(ui_metal_test_icon_atlas_height(m2) == 1024u);
    assert(ui_metal_read_pixels(m2, before, nb) == nb);

    assert(ui_metal_trim(m2));
    assert(ui_metal_test_icon_atlas_height(m2) == 0u);
    assert(!ui_metal_save_png(m2, tmp_png));
    assert(ui_metal_read_pixels(m2, after, nb) == 0u);
    assert(ui_metal_evict_icon(m2, (const uint8_t *)fire, 4u) == 0u);

    render_trim_scene(m2, W, H, fire, 64.0f, "Z");
    assert(ui_metal_read_pixels(m2, after, nb) == nb);
    assert(memcmp(before, after, nb) == 0);
    // Also rasterize a previously unseen glyph to exercise lazy glyph_stage recreation.
    render_trim_scene(m2, W, H, fire, 64.0f, "Q");
    assert(ui_metal_read_pixels(m2, after, nb) == nb);
    ui_metal_destroy(m2);

    free(before);
    free(after);
}

static void test_metal_trim_nonblocking_inflight(void) {
    char tmp_png[1024];
    make_trim_tmp_png(tmp_png, sizeof(tmp_png));

    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.frame = CGRectMake(0, 0, 96, 96);
    UiMetal *m = ui_metal_create((__bridge void *)layer, 96u, 96u, 2.0f, false);
    assert(m);
    render_trim_scene(m, 96u, 96u, "\xF0\x9F\x9A\x80", 24.0f, "Hi");

    dispatch_semaphore_t sem = ui_metal_test_inflight(m);
    assert(sem != nil);

    // Hold 1 of 3 permits so ui_metal_trim acquires 2, fails immediately on the 3rd, and returns
    // both acquired permits without blocking or dropping transient textures.
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0);
    double t0 = quit_test_now_ms();
    assert(!ui_metal_trim(m));
    assert(quit_test_now_ms() - t0 < 250.0);
    assert(ui_metal_save_png(m, tmp_png));
    unlink(tmp_png);

    // Exactly 2 permits remain available (none leaked, none over-signaled).
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0);
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0);
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) != 0);

    // With all 3 permits held, trim still returns false immediately and leaves the count at 0.
    t0 = quit_test_now_ms();
    assert(!ui_metal_trim(m));
    assert(quit_test_now_ms() - t0 < 250.0);
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) != 0);

    for (int i = 0; i < 3; i++) dispatch_semaphore_signal(sem);

    // Once idle, trim succeeds and restores all 3 permits.
    assert(ui_metal_trim(m));
    assert(!ui_metal_save_png(m, tmp_png));
    for (int i = 0; i < 3; i++) assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0);
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) != 0);
    for (int i = 0; i < 3; i++) dispatch_semaphore_signal(sem);

    ui_metal_destroy(m);
}

static void test_shell_hide_trim_timer(void) {
    char tmp_png[1024];
    make_trim_tmp_png(tmp_png, sizeof(tmp_png));

    uint64_t h = blood_ui_open(96, 96, (const uint8_t *)"trim", 4,
                               UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X | UI_WINDOW_START_HIDDEN);
    assert(h != 0);
    MacShell *s = shell_for_handle(h);

    // Headless shell never arms the trim timer.
    assert(blood_ui_set_visible(h, 0) == 1u);
    assert(s->hide_trim_timer == nil);

    // Attach a non-headless UiMetal and stubbed panel (no_key avoids WindowServer activation).
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.frame = CGRectMake(0, 0, 96, 96);
    UiMetal *nm = ui_metal_create((__bridge void *)layer, 96, 96, 1.0f, false);
    assert(nm);
    ui_metal_destroy(s->metal);
    s->metal = nm;
    QuitSpyPanel *spy = make_quit_spy_panel();
    s->headless = false;
    s->is_panel = true;
    s->no_key = true;
    s->window = spy;

    // Hide arms the timer; re-show cancels it and advances the generation.
    assert(blood_ui_set_visible(h, 0) == 1u);
    assert(s->hide_trim_timer != nil);
    uint64_t gen1 = s->hide_trim_gen;
    assert(blood_ui_set_visible(h, 1) == 1u);
    assert(s->hide_trim_timer == nil && s->hide_trim_gen > gen1);

    // blood_ui_hide_to_app also arms the timer.
    assert(blood_ui_hide_to_app(h, 0) == 1u);
    assert(s->hide_trim_timer != nil);

    // If a GPU permit is still held when the timer fires, it skips without blocking and re-arms
    // exactly once (fire 1 cancel + retry cancel + fire 2 cancel = +3 generations).
    render_trim_scene(s->metal, 96u, 96u, "\xF0\x9F\x9A\x80", 24.0f, "Ok");
    dispatch_semaphore_t sem = ui_metal_test_inflight(s->metal);
    assert(dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0);
    schedule_hide_trim_ns(s, 10LL * (int64_t)NSEC_PER_MSEC, true);
    uint64_t retry_gen = s->hide_trim_gen;
    wait_for_trim_timer_clear(s);
    assert(s->hide_trim_gen == retry_gen + 3u);
    assert(ui_metal_save_png(s->metal, tmp_png));
    unlink(tmp_png);
    dispatch_semaphore_signal(sem);

    // A short-delay timer fires on the main queue and trims the hidden panel's offscreen texture.
    schedule_hide_trim_ns(s, 10LL * (int64_t)NSEC_PER_MSEC, true);
    assert(s->hide_trim_timer != nil);
    wait_for_trim_timer_clear(s);
    assert(!ui_metal_save_png(s->metal, tmp_png));

    // Closing while a trim timer is armed cancels it cleanly with no use-after-free.
    schedule_hide_trim_ns(s, 10LL * (int64_t)NSEC_PER_MSEC, true);
    assert(s->hide_trim_timer != nil);
    s->window = nil;
    s->headless = true;
    blood_ui_close(h);
    double settle = quit_test_now_ms() + 40.0;
    while (quit_test_now_ms() < settle) {
        CFRunLoopRunResult rc = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.015, false);
        if (rc == kCFRunLoopRunFinished) usleep(5000);
    }
}

static void test_metal_trim_and_hide_timer(void) {
    test_metal_trim_resources();
    test_metal_trim_nonblocking_inflight();
    test_shell_hide_trim_timer();
}
