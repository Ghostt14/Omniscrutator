// Partial glyph and icon atlas uploads must render exactly like a fresh, fully uploaded atlas.
// Included by tests/frost_linux_test.c.
#pragma once

#define AG_W 480u
#define AG_H 360u
#define AG_BYTES ((size_t)AG_W * AG_H * 4u)

typedef struct {
    char    text[4096];
    uint32_t len;
    IconRun icons[40];
    uint32_t icon_n;
    TextRun runs[4];
    uint32_t run_n;
} AgFrame;

static uint32_t ag_push(AgFrame *f, const char *s) {
    uint32_t off = f->len, n = (uint32_t)strlen(s);
    CHECK(off + n < sizeof(f->text));
    memcpy(f->text + off, s, n);
    f->len += n;
    return off;
}

// Frame `k` of a scroll through app tiles: each step brings in one new row of 8 and a new label.
static void ag_build(AgFrame *f, uint32_t k, float tile) {
    static const char alpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    memset(f, 0, sizeof(*f));
    for (uint32_t i = 0; i < 33u; i++) {
        char name[32];
        bool ov = i == 32u;
        snprintf(name, sizeof(name), "%ctile%u", alpha[(k * 8u + i) % 26u], k * 8u + i);
        IconRun *r = &f->icons[f->icon_n++];
        r->kind = (uint8_t)(GUI2_ICON_FILE_PATH | (ov ? GUI2_RUN_OV : 0u));
        r->rect = (blood_f32x4){ (float)(i % 8u) * 60.0f, (float)(i / 8u) * 60.0f, ov ? 24.0f : tile, ov ? 24.0f : tile };
        r->byte_off = ag_push(f, name);
        r->byte_len = (uint32_t)strlen(name);
        r->rgba[3] = 255u;
    }
    for (uint32_t i = 0; i < 2u; i++) {
        char label[16];
        snprintf(label, sizeof(label), "Row %u %.6s", k, alpha + (k * 5u + i * 7u) % 50u);
        TextRun *t = &f->runs[f->run_n++];
        t->rect = (blood_f32x4){ 80.0f + (float)i * 200.0f, 300.0f, 190.0f, 40.0f };
        t->byte_off = ag_push(f, label);
        t->byte_len = (uint32_t)strlen(label);
        t->size_milli = (uint16_t)((14u + k % 9u) * 16u);
        t->align = i ? GUI2_RUN_OV : 0u;
        memset(t->rgba, 255, 4);
    }
}

static void ag_render(Gui2LinuxGpu *g, const AgFrame *f, uint8_t *out) {
    CHECK(gui2_linux_gpu_render(g, NULL, 0, NULL, 0, f->icons, f->icon_n, f->runs, f->run_n, (const uint8_t *)f->text,
                                f->len, NULL, 0, NULL, 0, NULL, 0, false) > 0u);
    if (out) CHECK(gui2_linux_gpu_read_pixels(g, out, AG_BYTES) == AG_BYTES);
}

static void ag_check(const char *what, const uint8_t *got, const uint8_t *ref) {
    size_t lit = 0;
    for (size_t i = 0; i < AG_BYTES; i++) {
        if (iabs((int)got[i] - (int)ref[i]) > 2) {
            fprintf(stderr, "FAIL: atlas %s differs at (%zu,%zu): %u vs %u\n", what, (i / 4u) % AG_W, (i / 4u) / AG_W, got[i], ref[i]);
            exit(1);
        }
        if (i % 4u == 3u && got[i] > 0u) lit++;
    }
    CHECK(lit > 20000u);
}

static void test_atlas_partial_upload(void) {
    Gui2LinuxSurfaceDesc hd = { .kind = GUI2_LINUX_SURFACE_HEADLESS };
    Gui2LinuxGpu *g = gui2_linux_gpu_create(&hd, AG_W, AG_H, 1.0f, false);
    Gui2LinuxGpu *ref_g = gui2_linux_gpu_create(&hd, AG_W, AG_H, 1.0f, false);
    uint8_t *got = (uint8_t *)malloc(AG_BYTES), *ref = (uint8_t *)malloc(AG_BYTES);
    CHECK(g && ref_g && got && ref);
    static AgFrame f;

    // 40 steps x 8 tiles of 56 px pass the 1x soft cap, so the atlas compacts along the way.
    for (uint32_t k = 0; k < 40u; k++) {
        ag_build(&f, k, 56.0f);
        bool check = k == 1u || k == 6u || k >= 18u;
        ag_render(g, &f, check ? got : NULL);
        if (!check) continue;
        gui2_linux_gpu_invalidate_all_icons(ref_g);
        ag_render(ref_g, &f, ref);
        ag_check("scroll", got, ref);
    }

    // A reset reuses the texture's texels for differently sized icons.
    gui2_linux_gpu_invalidate_all_icons(g);
    ag_build(&f, 100u, 44.0f);
    ag_render(g, &f, got);
    gui2_linux_gpu_invalidate_all_icons(ref_g);
    ag_render(ref_g, &f, ref);
    ag_check("reset", got, ref);

    // Hiding trims the CPU atlas and drops both textures; the next frame must match.
    gui2_linux_gpu_release_hidden(g);
    ag_render(g, &f, got);
    ag_check("reshow", got, ref);

    // A prewarm-only frame before any icon texture exists must still reach the GPU later.
    gui2_linux_gpu_invalidate_all_icons(g);
    gui2_linux_gpu_release_hidden(g);
    ag_build(&f, 200u, 64.0f);
    AgFrame warm = f;
    for (uint32_t i = 0; i < warm.icon_n; i++) warm.icons[i].kind = GUI2_ICON_PREWARM;
    ag_render(g, &warm, NULL);
    f.icon_n = 32u;
    ag_render(g, &f, got);
    gui2_linux_gpu_invalidate_all_icons(ref_g);
    ag_render(ref_g, &f, ref);
    ag_check("prewarm", got, ref);

    free(got);
    free(ref);
    gui2_linux_gpu_destroy(g);
    gui2_linux_gpu_destroy(ref_g);
}
