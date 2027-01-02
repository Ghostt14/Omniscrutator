// Focused Linux unit tests for lazy/growable glyph atlas, generation-gated clipboard polling,
// PipeWire/PulseAudio audio reads without a default source (#202), and reduced-motion (#205).
//
// Build and run (no display or network required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror -DSB_CLIP_WATCH_TEST_HOOK \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/perf_audio_linux_test.c libs/gui2/linux/os_linux.c libs/gui2/linux/os_linux_clip.c \
//     libs/gui2/linux/os_linux_scripts_tools.c libs/gui2/linux/text_linux.c \
//     libs/gui2/linux/text_linux_fallback.c libs/gui2/linux/icon_linux.c \
//     $(pkg-config --cflags --libs freetype2 harfbuzz fontconfig cairo xcb wayland-client) \
//     -lpthread -lm -o .build/perf_audio_linux_test && .build/perf_audio_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_motion.h"
#include "text_linux_atlas.h"
#include "icon_linux_internal.h"
#include <fontconfig/fontconfig.h>
#include <math.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

// Minimal stubs for shell/wm/http symbols referenced by os_linux*.c.
static bool g_test_headless = true;
bool gui2_linux_shell_is_headless(uint64_t host) { (void)host; return g_test_headless; }
uint64_t gui2_linux_shell_set_panel_height(uint64_t host, uint64_t h_pt, bool sync_tx) {
    (void)host; (void)h_pt; (void)sync_tx; return 1uLL;
}
void gui2_linux_shell_post_menu(uint64_t host, int32_t a, int32_t b) { (void)host; (void)a; (void)b; }
void switchblade_http_shutdown(uint64_t host) { (void)host; }
bool os_lin_active_app(char *id, size_t id_sz, char *name, size_t name_sz) {
    if (id && id_sz) id[0] = 0;
    if (name && name_sz) name[0] = 0;
    return false;
}
bool os_lin_active_target(OsLinActiveTarget *out) { if (out) memset(out, 0, sizeof(*out)); return false; }

// Minimal deterministic stubs for icon_linux_render.c symbols used by icon_linux.c.
void sb_icon_cairo_rrect(cairo_t *cr, double x, double y, double w, double h, double r) {
    (void)r; cairo_rectangle(cr, x, y, w, h);
}
static uint32_t g_icon_rasters = 0u;
void sb_icon_draw_sf_symbol(cairo_t *cr, const char *name, uint32_t px_w, uint32_t px_h, uint8_t weight) {
    g_icon_rasters++;
    (void)weight;
    double v = (name && name[1]) ? ((double)((unsigned char)name[1] & 0x0Fu) / 16.0) : 0.5;
    cairo_set_source_rgba(cr, 0.2 + 0.5 * v, 0.4, 0.8, 1.0);
    cairo_rectangle(cr, 0, 0, (double)px_w, (double)px_h);
    cairo_fill(cr);
}
void sb_icon_draw_app_tile(cairo_t *cr, const char *p, uint32_t w, uint32_t h) { (void)cr; (void)p; (void)w; (void)h; }
bool sb_icon_try_draw_svg_or_png(cairo_t *cr, const char *p, uint32_t w, uint32_t h) { (void)cr; (void)p; (void)w; (void)h; return false; }
bool sb_icon_draw_thumb_png_cover(cairo_t *cr, const char *p, uint32_t w, uint32_t h, double r) { (void)cr; (void)p; (void)w; (void)h; (void)r; return false; }

static uint64_t g_test_gen = 0;
static bool     g_test_exact = false;
static bool     g_test_wl_no_dc = false;
uint64_t sb_test_clip_sel_gen(bool is_wl, bool is_x11, bool *out_exact) {
    (void)is_wl; (void)is_x11;
    if (out_exact) *out_exact = g_test_exact;
    return g_test_gen;
}
bool sb_test_clip_wl_no_data_control(void) { return g_test_wl_no_dc; }

static void sleep_ms(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static void write_file(const char *path, const char *body, mode_t mode) {
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL);
    size_t n = strlen(body);
    CHECK(fwrite(body, 1, n, fp) == n);
    CHECK(fclose(fp) == 0);
    CHECK(chmod(path, mode) == 0);
}

static void write_script(const char *dir, const char *name, const char *body) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    write_file(p, body, 0700);
}

static int count_lines(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    int n = 0, c;
    while ((c = fgetc(fp)) != EOF) if (c == '\n') n++;
    fclose(fp);
    return n;
}

static void write_fake_png(const char *path, uint32_t w, uint32_t h) {
    uint8_t buf[64] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    buf[16] = (uint8_t)(w >> 24); buf[17] = (uint8_t)(w >> 16);
    buf[18] = (uint8_t)(w >> 8);  buf[19] = (uint8_t)w;
    buf[20] = (uint8_t)(h >> 24); buf[21] = (uint8_t)(h >> 16);
    buf[22] = (uint8_t)(h >> 8);  buf[23] = (uint8_t)h;
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL);
    CHECK(fwrite(buf, 1, sizeof(buf), fp) == sizeof(buf));
    CHECK(fclose(fp) == 0);
}

// ---- 1. Lazy & growable glyph atlas ----
static void test_glyph_atlas_grow(void) {
    uint8_t *px = NULL;
    uint32_t dim = 0, pen_x = 1, pen_y = 1, sh = 0, ox = 0, oy = 0, osh = 0;
    bool grew = false, full = false;

    CHECK(sb_r8_atlas_reserve(&px, &dim, 2048u, pen_x, pen_y, sh, 200u, 200u, &ox, &oy, &osh, &grew, &full));
    CHECK(grew && !full && dim == 512u && ox == 1u && oy == 1u);
    px[(size_t)(oy + 10u) * dim + (ox + 15u)] = 0xABu;
    px[(size_t)(oy + 199u) * dim + (ox + 199u)] = 0xCDu;
    pen_x = ox + 202u; pen_y = oy; sh = 200u;

    // Force growth 512 -> 1024 and verify existing pixels stay at exact (x, y).
    CHECK(sb_r8_atlas_reserve(&px, &dim, 2048u, pen_x, pen_y, sh, 400u, 400u, &ox, &oy, &osh, &grew, &full));
    CHECK(grew && !full && dim == 1024u);
    CHECK(px[(size_t)11u * dim + 16u] == 0xABu);
    CHECK(px[(size_t)200u * dim + 200u] == 0xCDu);

    // Force growth 1024 -> 2048.
    CHECK(sb_r8_atlas_reserve(&px, &dim, 2048u, 1u, 900u, 100u, 100u, 200u, &ox, &oy, &osh, &grew, &full));
    CHECK(grew && !full && dim == 2048u);
    CHECK(px[(size_t)11u * dim + 16u] == 0xABu);
    CHECK(px[(size_t)200u * dim + 200u] == 0xCDu);

    // Full at 2048 reports full without exceeding max_dim.
    CHECK(!sb_r8_atlas_reserve(&px, &dim, 2048u, 1u, 1900u, 100u, 100u, 200u, &ox, &oy, &osh, &grew, &full));
    CHECK(!grew && full && dim == 2048u);
    // Oversized glyph rejected cleanly without marking full.
    CHECK(!sb_r8_atlas_reserve(&px, &dim, 2048u, 1u, 1u, 0u, 2048u, 10u, &ox, &oy, &osh, &grew, &full));
    CHECK(!full);
    free(px);

    // Exact binary16 UV rescaling across power-of-two ratios.
    GlyphInst gi = { 0 };
    gi.uv_pos = (blood_f16x2){ (_Float16)(17.0f / 512.0f), (_Float16)(33.0f / 512.0f) };
    gi.uv_size = (blood_f16x2){ (_Float16)(12.0f / 512.0f), (_Float16)(24.0f / 512.0f) };
    sb_atlas_rescale_uvs(&gi, 0u, 1u, 0.5f, 0.5f);
    CHECK((float)gi.uv_pos[0] == 17.0f / 1024.0f && (float)gi.uv_pos[1] == 33.0f / 1024.0f);
    CHECK((float)gi.uv_size[0] == 12.0f / 1024.0f && (float)gi.uv_size[1] == 24.0f / 1024.0f);
    sb_atlas_rescale_uvs(&gi, 0u, 1u, 0.5f, 0.5f);
    CHECK((float)gi.uv_pos[0] == 17.0f / 2048.0f && (float)gi.uv_size[1] == 24.0f / 2048.0f);
    sb_atlas_rescale_uvs(&gi, 0u, 1u, 4.0f, 8.0f);
    CHECK((float)gi.uv_pos[0] == 17.0f / 512.0f && (float)gi.uv_size[1] == 24.0f / 256.0f);

    // Gui2LinuxText stays at 0 atlas bytes on create and measure, then grows 512 -> >=1024.
    Gui2LinuxText *t = gui2_linux_text_create();
    CHECK(t != NULL);
    CHECK(sb_text_atlas_dim(t) == 0u && gui2_linux_text_atlas_pixels(t) == NULL);
    float m[4] = { 0 };
    CHECK(gui2_linux_text_metrics(t, 14u * 16u, 0u, 2.0f, m));
    CHECK(gui2_linux_text_measure_milli(t, (const uint8_t *)"Hello", 5u, 14u * 16u, 0u, 2.0f) > 0u);
    CHECK(sb_text_atlas_dim(t) == 0u && gui2_linux_text_atlas_pixels(t) == NULL);

    const char *alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    uint32_t alen = (uint32_t)strlen(alpha);
    GlyphInst out[2048];
    ClipRect clips[128];
    uint32_t cn = 0;
    bool dirty = false;
    TextRun r0 = { 0 };
    r0.rect = (blood_f32x4){ 0, 0, 2000, 100 };
    r0.byte_off = 0; r0.byte_len = 5; r0.size_milli = 16u * 16u;
    r0.rgba[0] = r0.rgba[1] = r0.rgba[2] = r0.rgba[3] = 255;
    uint32_t n0 = gui2_linux_text_shape_runs(t, &r0, 1u, (const uint8_t *)alpha, alen, false, 2.0f,
                                             out, 0u, 2048u, clips, &cn, 128u, 0u, &dirty);
    CHECK(n0 == 5u && dirty && sb_text_atlas_dim(t) == 512u);
    uint32_t u0_px = (uint32_t)lroundf((float)out[0].uv_pos[0] * 512.0f);
    uint32_t v0_px = (uint32_t)lroundf((float)out[0].uv_pos[1] * 512.0f);
    uint32_t w0_px = (uint32_t)lroundf((float)out[0].uv_size[0] * 512.0f);
    uint32_t h0_px = (uint32_t)lroundf((float)out[0].uv_size[1] * 512.0f);
    uint8_t saved[4096];
    CHECK(w0_px * h0_px <= sizeof(saved) && w0_px > 0 && h0_px > 0);
    const uint8_t *ap = gui2_linux_text_atlas_pixels(t);
    for (uint32_t r = 0; r < h0_px; r++) {
        memcpy(saved + r * w0_px, ap + (size_t)(v0_px + r) * 512u + u0_px, w0_px);
    }

    // Shape r0 plus several huge font sizes in ONE call so the atlas grows mid-batch.
    TextRun runs[6];
    runs[0] = r0;
    for (int i = 1; i < 6; i++) {
        runs[i] = r0;
        runs[i].byte_len = alen;
        runs[i].size_milli = (uint16_t)((48 + i * 12) * 16);
        runs[i].rect = (blood_f32x4){ 0, 0, 8000, 400 };
    }
    cn = 0; dirty = false;
    uint32_t n1 = gui2_linux_text_shape_runs(t, runs, 6u, (const uint8_t *)alpha, alen, false, 2.0f,
                                             out, 0u, 2048u, clips, &cn, 128u, 0u, &dirty);
    uint32_t new_dim = sb_text_atlas_dim(t);
    CHECK(n1 > 100u && dirty && new_dim >= 1024u);
    // Earlier glyph out[0] emitted before growth must still map to the exact same pixel rect.
    CHECK((uint32_t)lroundf((float)out[0].uv_pos[0] * (float)new_dim) == u0_px);
    CHECK((uint32_t)lroundf((float)out[0].uv_pos[1] * (float)new_dim) == v0_px);
    CHECK((uint32_t)lroundf((float)out[0].uv_size[0] * (float)new_dim) == w0_px);
    CHECK((uint32_t)lroundf((float)out[0].uv_size[1] * (float)new_dim) == h0_px);
    ap = gui2_linux_text_atlas_pixels(t);
    for (uint32_t r = 0; r < h0_px; r++) {
        CHECK(memcmp(saved + r * w0_px, ap + (size_t)(v0_px + r) * new_dim + u0_px, w0_px) == 0);
    }
    gui2_linux_text_destroy(t);
    printf("PASS test_glyph_atlas_grow (0 -> 512 -> %u)\n", new_dim);
}

// ---- 1b. Lazy & growable BGRA8 CPU icon atlas ----
static void test_icon_atlas_grow(void) {
    uint8_t *px = NULL;
    uint32_t w = 0, h = 0, ox = 0, oy = 0, osh = 0;
    bool grew = false, full = false;

    // First small icon allocates 512x256 (512 KiB instead of 16 MiB).
    CHECK(sb_bgra_atlas_reserve(&px, &w, &h, 2048u, 1u, 1u, 0u, 64u, 64u, &ox, &oy, &osh, &grew, &full));
    CHECK(grew && !full && w == 512u && h == 256u && ox == 1u && oy == 1u);
    const uint8_t sentinel_a[4] = { 0x11u, 0x22u, 0x33u, 0xFFu };
    const uint8_t sentinel_b[4] = { 0xAAu, 0xBBu, 0xCCu, 0xDDu };
    memcpy(px + ((size_t)5u * w + 7u) * 4u, sentinel_a, 4u);
    memcpy(px + ((size_t)64u * w + 64u) * 4u, sentinel_b, 4u);

    // Fits inside 512x256 without growing.
    CHECK(sb_bgra_atlas_reserve(&px, &w, &h, 2048u, 67u, 1u, 64u, 100u, 100u, &ox, &oy, &osh, &grew, &full));
    CHECK(!grew && !full && w == 512u && h == 256u && ox == 67u && oy == 1u);

    // Overflow height: 512x256 -> 512x512, preserving exact (x, y) BGRA pixels.
    CHECK(sb_bgra_atlas_reserve(&px, &w, &h, 2048u, 450u, 100u, 100u, 128u, 128u, &ox, &oy, &osh, &grew, &full));
    CHECK(grew && !full && w == 512u && h == 512u && ox == 1u && oy == 202u);
    CHECK(memcmp(px + ((size_t)5u * w + 7u) * 4u, sentinel_a, 4u) == 0);
    CHECK(memcmp(px + ((size_t)64u * w + 64u) * 4u, sentinel_b, 4u) == 0);

    // Wide 512x512 thumbnail forces width + height growth to 1024x1024 in one step.
    CHECK(sb_bgra_atlas_reserve(&px, &w, &h, 2048u, 131u, 202u, 128u, 512u, 512u, &ox, &oy, &osh, &grew, &full));
    CHECK(grew && !full && w == 1024u && h == 1024u);
    CHECK(memcmp(px + ((size_t)5u * w + 7u) * 4u, sentinel_a, 4u) == 0);
    CHECK(memcmp(px + ((size_t)64u * w + 64u) * 4u, sentinel_b, 4u) == 0);

    // Grow to 2048x2048 and verify full/oversized handling.
    CHECK(sb_bgra_atlas_reserve(&px, &w, &h, 2048u, 1u, 900u, 100u, 100u, 200u, &ox, &oy, &osh, &grew, &full));
    CHECK(grew && !full && w == 2048u && h == 2048u);
    CHECK(memcmp(px + ((size_t)5u * w + 7u) * 4u, sentinel_a, 4u) == 0);
    CHECK(!sb_bgra_atlas_reserve(&px, &w, &h, 2048u, 1u, 1900u, 100u, 100u, 200u, &ox, &oy, &osh, &grew, &full));
    CHECK(!grew && full && w == 2048u && h == 2048u);
    CHECK(!sb_bgra_atlas_reserve(&px, &w, &h, 2048u, 1u, 1u, 0u, 2048u, 16u, &ox, &oy, &osh, &grew, &full));
    CHECK(!full);
    sb_bgra_atlas_free(px, w, h);

    // Gui2LinuxIcon starts at 0x0 (NULL), grows 512x256 -> >=1024x512, and keeps pixel rects valid.
    Gui2LinuxIcon *ic = gui2_linux_icon_create();
    CHECK(ic != NULL);
    uint32_t iw = 99u, ih = 99u;
    sb_icon_atlas_size(ic, &iw, &ih);
    CHECK(iw == 0u && ih == 0u && gui2_linux_icon_atlas_pixels(ic) == NULL);
    gui2_linux_icon_invalidate_all(ic); // safe before first allocation
    sb_icon_atlas_size(ic, &iw, &ih);
    CHECK(iw == 0u && ih == 0u && gui2_linux_icon_atlas_pixels(ic) == NULL);

    const char *names = "a0a1a2a3a4a5a6a7";
    IconRun ir[8];
    memset(ir, 0, sizeof(ir));
    for (uint32_t i = 0; i < 8u; i++) {
        ir[i].kind = GUI2_ICON_SF_SYMBOL;
        ir[i].rect = (blood_f32x4){ 0, 0, i == 0 ? 32.0f : 200.0f, i == 0 ? 32.0f : 200.0f };
        ir[i].byte_off = i * 2u;
        ir[i].byte_len = 2u;
        ir[i].rgba[0] = ir[i].rgba[1] = ir[i].rgba[2] = ir[i].rgba[3] = 255u;
    }
    GlyphInst out[16];
    ClipRect clips[32];
    uint32_t cn = 0u;
    bool dirty = false;
    CHECK(gui2_linux_icon_shape_runs(ic, ir, 1u, (const uint8_t *)names, 16u, false, 1.0f,
                                     out, 0u, 16u, clips, &cn, 32u, 0u, &dirty) == 1u);
    sb_icon_atlas_size(ic, &iw, &ih);
    CHECK(dirty && iw == 512u && ih == 256u && gui2_linux_icon_atlas_pixels(ic) != NULL);
    uint32_t u0 = (uint32_t)lroundf((float)out[0].uv_pos[0] * (float)GUI2_LINUX_ICON_ATLAS_DIM);
    uint32_t v0 = (uint32_t)lroundf((float)out[0].uv_pos[1] * (float)GUI2_LINUX_ICON_ATLAS_DIM);
    uint8_t saved[32u * 32u * 4u];
    const uint8_t *ap = gui2_linux_icon_atlas_pixels(ic);
    for (uint32_t r = 0; r < 32u; r++) {
        memcpy(saved + r * 128u, ap + ((size_t)(v0 + r) * iw + u0) * 4u, 128u);
    }

    cn = 0u; dirty = false;
    CHECK(gui2_linux_icon_shape_runs(ic, ir, 8u, (const uint8_t *)names, 16u, false, 1.0f,
                                     out, 0u, 16u, clips, &cn, 32u, 0u, &dirty) == 8u);
    sb_icon_atlas_size(ic, &iw, &ih);
    CHECK(dirty && iw >= 1024u && ih >= 512u);
    CHECK((uint32_t)lroundf((float)out[0].uv_pos[0] * (float)GUI2_LINUX_ICON_ATLAS_DIM) == u0);
    CHECK((uint32_t)lroundf((float)out[0].uv_pos[1] * (float)GUI2_LINUX_ICON_ATLAS_DIM) == v0);
    ap = gui2_linux_icon_atlas_pixels(ic);
    for (uint32_t r = 0; r < 32u; r++) {
        CHECK(memcmp(saved + r * 128u, ap + ((size_t)(v0 + r) * iw + u0) * 4u, 128u) == 0);
    }
    gui2_linux_icon_invalidate_all(ic);
    CHECK(gui2_linux_icon_atlas_pixels(ic) == NULL); // reset releases the atlas
    gui2_linux_icon_destroy(ic);
    printf("PASS test_icon_atlas_grow (0x0 -> 512x256 -> %ux%u)\n", iw, ih);
}

// ---- 1c. Fontconfig FC_INDEX for .ttc fallback faces (#153) ----
int    sb_text_fc_read_face_index(const FcPattern *pat);
int8_t sb_text_dyn_fb_intern(char (*paths)[512], int *indices, uint32_t *io_count, uint32_t cap,
                             const char *path, int face_index);
bool   sb_text_fc_find_for_cp(uint32_t cp, char *out, size_t out_sz, int *out_face_index);

static void test_fc_face_index(void) {
    CHECK(sb_text_fc_read_face_index(NULL) == 0);
    FcPattern *p = FcPatternCreate();
    CHECK(p != NULL);
    CHECK(sb_text_fc_read_face_index(p) == 0);
    FcPatternAddInteger(p, FC_INDEX, 3);
    CHECK(sb_text_fc_read_face_index(p) == 3);
    FcPatternDel(p, FC_INDEX);
    FcPatternAddInteger(p, FC_INDEX, -4);
    CHECK(sb_text_fc_read_face_index(p) == 0);
    FcPatternDestroy(p);

    char paths[3][512] = { { 0 } };
    int indices[3] = { 0 };
    uint32_t count = 0u;
    const char *ttc = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
    CHECK(sb_text_dyn_fb_intern(paths, indices, &count, 3u, ttc, 0) == 0);
    CHECK(sb_text_dyn_fb_intern(paths, indices, &count, 3u, ttc, 2) == 1);
    CHECK(sb_text_dyn_fb_intern(paths, indices, &count, 3u, ttc, 0) == 0);
    CHECK(sb_text_dyn_fb_intern(paths, indices, &count, 3u, ttc, -7) == 0);
    CHECK(sb_text_dyn_fb_intern(paths, indices, &count, 3u, ttc, 2) == 1);
    CHECK(sb_text_dyn_fb_intern(paths, indices, &count, 3u, ttc, 4) == 2);
    CHECK(sb_text_dyn_fb_intern(paths, indices, &count, 3u, ttc, 5) == -1);
    CHECK(count == 3u && indices[0] == 0 && indices[1] == 2 && indices[2] == 4);

    char found[512] = { 0 };
    int fidx = -1;
    CHECK(sb_text_fc_find_for_cp('A', found, sizeof(found), &fidx));
    CHECK(found[0] != '\0' && fidx >= 0);
    printf("PASS test_fc_face_index\n");
}

// ---- 2. Event-driven clipboard polling ----
static void test_clip_gen_gate(const char *root) {
    char bin[256], imgs[256], png[256], logp[256], script[1024];
    snprintf(bin, sizeof(bin), "%s/cbin", root);
    snprintf(imgs, sizeof(imgs), "%s/cimgs", root);
    snprintf(png, sizeof(png), "%s/c.png", root);
    snprintf(logp, sizeof(logp), "%s/wl.log", root);
    CHECK(mkdir(bin, 0700) == 0 && mkdir(imgs, 0700) == 0);
    write_fake_png(png, 16u, 16u);

    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "printf '%%s\\n' \"$*\" >> '%s'\n"
             "if [ -n \"$SB_HANG\" ]; then /bin/sleep 1; exit 0; fi\n"
             "if [ \"$1\" = \"--list-types\" ]; then\n"
             "  printf '%%b' \"$SB_TYPES\"\n"
             "  exit 0\n"
             "fi\n"
             "case \"$*\" in\n"
             "  *image/png*) exec /bin/cat \"%s\" ;;\n"
             "  *) printf '%%s' \"$SB_TEXT\" ;;\n"
             "esac\n", logp, png);
    write_script(bin, "wl-paste", script);
    write_script(bin, "wl-copy", "#!/bin/sh\n/bin/cat >/dev/null\n");

    setenv("PATH", bin, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test", 1);
    unsetenv("DISPLAY");
    unsetenv("SB_HANG");
    setenv("SB_TYPES", "text/plain;charset=utf-8\\n", 1);
    setenv("SB_TEXT", "alpha", 1);

    uint8_t buf[256], out[512];

    // Baseline (no watcher: gen = 0): 5 idle ticks spaced past the 120ms inspect cache TTL.
    g_test_gen = 0; g_test_exact = false;
    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    unlink(logp);
    for (int i = 0; i < 5; i++) {
        sleep_ms(135);
        CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
        CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);
    }
    int spawns_no_watch = count_lines(logp);
    CHECK(spawns_no_watch >= 15);

    // Active authoritative watcher (gen = 1): 5 idle ticks past TTL + 15 fast ticks => 0 spawns!
    g_test_gen = 1; g_test_exact = true;
    CHECK(switchblade_mac_clipboard_sync(1) == 1u);
    unlink(logp);
    for (int i = 0; i < 5; i++) {
        sleep_ms(135);
        CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
        CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);
    }
    for (int i = 0; i < 15; i++) {
        CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
        CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);
    }
    int spawns_with_watch = count_lines(logp);
    CHECK(spawns_with_watch == 0);

    // Re-copy identical text after delete (gen = 2): read once, then 0 spawns on idle ticks.
    g_test_gen = 2;
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 5u && memcmp(buf, "alpha", 5) == 0);
    unlink(logp);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);
    CHECK(count_lines(logp) == 0);

    // Self-write suppression (gen = 3): suppressed, then 0 spawns on subsequent ticks.
    setenv("SB_TEXT", "self-val", 1);
    CHECK(switchblade_mac_write_clipboard(1, (const uint8_t *)"self-val", 8u) == 1u);
    g_test_gen = 3;
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    unlink(logp);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(count_lines(logp) == 0);

    // Image-only clip (gen = 4): text returns 0, image records once, then 0 spawns.
    setenv("SB_TYPES", "image/png\\n", 1);
    g_test_gen = 4;
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) > 0u);
    unlink(logp);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);
    CHECK(count_lines(logp) == 0);

    // Transient timeout (gen = 5): must NOT mark generation done; retries after 1s backoff.
    setenv("SB_TYPES", "text/plain;charset=utf-8\\n", 1);
    setenv("SB_TEXT", "recovered", 1);
    setenv("SB_HANG", "1", 1);
    g_test_gen = 5;
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    unsetenv("SB_HANG");
    sleep_ms(1050);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 9u && memcmp(buf, "recovered", 9) == 0);

    // Inexact X11 owner (no TIMESTAMP): continues polling even without a gen bump.
    g_test_gen = 6; g_test_exact = false;
    setenv("SB_TEXT", "one", 1);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 3u && memcmp(buf, "one", 3) == 0);
    setenv("SB_TEXT", "two", 1);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 3u && memcmp(buf, "two", 3) == 0);

    // Watcher drops (gen = 0) then returns (gen = 7).
    g_test_gen = 0;
    setenv("SB_TEXT", "three", 1);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 5u && memcmp(buf, "three", 5) == 0);
    g_test_gen = 7; g_test_exact = true;
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    unlink(logp);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(count_lines(logp) == 0);

    // Live Wayland compositor without data-control (e.g. GNOME/Mutter): skip periodic polls
    // so wl-paste never maps a focus-stealing popup, keep explicit reads working, and honor
    // SWITCHBLADE_WL_PASTE_POLL=1.
    g_test_gen = 0; g_test_exact = false; g_test_wl_no_dc = true;
    unsetenv("SWITCHBLADE_WL_PASTE_POLL");
    setenv("SB_TYPES", "text/plain;charset=utf-8\\n", 1);
    setenv("SB_TEXT", "mutter-clip", 1);
    unlink(logp);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 0u);
    CHECK(switchblade_mac_clipboard_poll_image(1, (const uint8_t *)imgs, strlen(imgs), out, sizeof(out)) == 0u);
    CHECK(count_lines(logp) == 0);
    CHECK(switchblade_mac_read_clipboard(1, buf, sizeof(buf)) == 11u && memcmp(buf, "mutter-clip", 11) == 0);
    setenv("SWITCHBLADE_WL_PASTE_POLL", "1", 1);
    sleep_ms(135);
    CHECK(switchblade_mac_clipboard_poll(1, buf, sizeof(buf)) == 11u && memcmp(buf, "mutter-clip", 11) == 0);
    unsetenv("SWITCHBLADE_WL_PASTE_POLL");
    g_test_wl_no_dc = false;

    printf("PASS test_clip_gen_gate (5 idle ticks: no-watcher=%d spawns, watcher=%d spawns)\n",
           spawns_no_watch, spawns_with_watch);
}

static void read_file_str(const char *path, char *out, size_t cap) {
    out[0] = 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    size_t n = fread(out, 1, cap - 1, fp);
    out[n] = 0;
    fclose(fp);
}

// ---- 3. #202 / #657 / #658 Audio read, index-zero mapping, and volume unmute ----
static void test_audio_read(const char *root) {
    char bin[256], logp[256], script[2560], logbuf[1024];
    snprintf(bin, sizeof(bin), "%s/abin", root);
    snprintf(logp, sizeof(logp), "%s/pactl.log", root);
    CHECK(mkdir(bin, 0700) == 0);

    int sw = snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "printf '%%s\\n' \"$*\" >> '%s'\n"
             "case \"$1 $2\" in\n"
             "  'get-default-sink ')\n"
             "    [ \"$SB_SINK_HANG\" = 1 ] && { /bin/sleep 1; exit 0; }\n"
             "    [ \"$SB_SINK_FAIL\" = 1 ] && exit 1\n"
             "    printf '%%s\\n' \"$SB_SINK\" ;;\n"
             "  'get-default-source ')\n"
             "    [ \"$SB_SRC_HANG\" = 1 ] && { /bin/sleep 1; exit 0; }\n"
             "    [ \"$SB_SRC_FAIL\" = 1 ] && exit 1\n"
             "    printf '%%s\\n' \"$SB_SRC\" ;;\n"
             "  'get-sink-volume @DEFAULT_SINK@')\n"
             "    echo 'Volume: front-left: 47841 /  73%% / -8.20 dB' ;;\n"
             "  'get-sink-mute @DEFAULT_SINK@')\n"
             "    echo 'Mute: yes' ;;\n"
             "  'set-sink-volume @DEFAULT_SINK@')\n"
             "    [ \"$SB_VOL_FAIL\" = 1 ] && exit 1; exit 0 ;;\n"
             "  'list sinks')\n"
             "    [ \"$SB_NO_DEVS\" = 1 ] && exit 1\n"
             "    if [ \"$SB_ZERO_DEVS\" = 1 ]; then\n"
             "      printf 'Sink #0\\n\\tName: alsa_output.pci-spk\\n\\tDescription: Speakers\\n'\n"
             "      printf 'Sink #1\\n\\tName: alsa_output.usb-hs\\n\\tDescription: Headset\\n'\n"
             "      printf 'Sink #4294967294\\n\\tName: alsa_output.max\\n\\tDescription: Max\\n'\n"
             "      printf 'Sink #4294967295\\n\\tName: alsa_output.bad-max\\n\\tDescription: Bad Max\\n'\n"
             "      printf 'Sink #abc\\n\\tName: alsa_output.bad-str\\n\\tDescription: Bad Str\\n'\n"
             "    else\n"
             "      printf 'Sink #42\\n\\tName: alsa_output.usb-dac\\n\\tDescription: USB DAC\\n'\n"
             "    fi ;;\n"
             "  'list sources')\n"
             "    [ \"$SB_NO_DEVS\" = 1 ] && exit 1\n"
             "    if [ \"$SB_ZERO_DEVS\" = 1 ]; then\n"
             "      printf 'Source #0\\n\\tName: alsa_input.pci-mic\\n\\tDescription: Built-in Mic\\n'\n"
             "      printf 'Source #1\\n\\tName: alsa_output.pci-spk.monitor\\n\\tDescription: Monitor\\n'\n"
             "    else\n"
             "      printf 'Source #43\\n\\tName: alsa_output.usb-dac.monitor\\n\\tDescription: Monitor\\n'\n"
             "      [ \"$SB_HAS_MIC\" = 1 ] && printf 'Source #44\\n\\tName: alsa_input.usb-mic\\n\\tDescription: USB Mic\\n'\n"
             "    fi\n"
             "    exit 0 ;;\n"
             "esac\n", logp);
    CHECK(sw > 0 && (size_t)sw < sizeof(script));
    write_script(bin, "pactl", script);
    setenv("PATH", bin, 1);

    uint8_t buf[2048];

    // No default source (exit 1), monitor-only sources: outputs and volume still returned (wire ID = index + 1).
    setenv("SB_SINK", "alsa_output.usb-dac", 1);
    setenv("SB_SRC_FAIL", "1", 1);
    unsetenv("SB_SINK_FAIL"); unsetenv("SB_SINK_HANG"); unsetenv("SB_SRC_HANG");
    unsetenv("SB_NO_DEVS"); unsetenv("SB_HAS_MIC"); unsetenv("SB_SRC");
    unsetenv("SB_ZERO_DEVS"); unsetenv("SB_VOL_FAIL");
    uint64_t n = switchblade_mac_audio_read(buf, sizeof(buf));
    CHECK(n > 0);
    buf[n] = 0;
    CHECK(strcmp((char *)buf, "VOL\t73\t1\t1\nDEV\t43\tout\t1\tusb\tUSB DAC\n") == 0);

    // @DEFAULT_SOURCE@ alias treated as unset (mic listed with is_def=0).
    unsetenv("SB_SRC_FAIL");
    setenv("SB_SRC", "@DEFAULT_SOURCE@", 1);
    setenv("SB_HAS_MIC", "1", 1);
    n = switchblade_mac_audio_read(buf, sizeof(buf));
    CHECK(n > 0);
    buf[n] = 0;
    CHECK(strstr((char *)buf, "VOL\t73\t1\t1\n") != NULL);
    CHECK(strstr((char *)buf, "DEV\t43\tout\t1\tusb\tUSB DAC\n") != NULL);
    CHECK(strstr((char *)buf, "DEV\t45\tin\t0\tusb\tUSB Mic\n") != NULL);

    // @DEFAULT_SINK@ alias treated as unset: has_volume=0, skips volume/mute calls, keeps devices.
    setenv("SB_SINK", "@DEFAULT_SINK@", 1);
    setenv("SB_SRC", "alsa_input.usb-mic", 1);
    unlink(logp);
    n = switchblade_mac_audio_read(buf, sizeof(buf));
    CHECK(n > 0);
    buf[n] = 0;
    CHECK(strstr((char *)buf, "VOL\t0\t0\t0\n") != NULL);
    CHECK(strstr((char *)buf, "DEV\t43\tout\t0\tusb\tUSB DAC\n") != NULL);
    CHECK(strstr((char *)buf, "DEV\t45\tin\t1\tusb\tUSB Mic\n") != NULL);
    CHECK(count_lines(logp) == 4); // get-default-sink, get-default-source, list sinks, list sources

    // #658: index-0 sink/source map to non-zero wire ID 1, UINT32_MAX/malformed indices are skipped,
    // and switching resolves wire IDs back to the original pactl device names per direction.
    setenv("SB_ZERO_DEVS", "1", 1);
    setenv("SB_SINK", "alsa_output.pci-spk", 1);
    setenv("SB_SRC", "alsa_input.pci-mic", 1);
    n = switchblade_mac_audio_read(buf, sizeof(buf));
    CHECK(n > 0);
    buf[n] = 0;
    CHECK(strcmp((char *)buf,
                 "VOL\t73\t1\t1\n"
                 "DEV\t1\tout\t1\tbuiltin\tSpeakers\n"
                 "DEV\t2\tout\t0\tusb\tHeadset\n"
                 "DEV\t4294967295\tout\t0\tbuiltin\tMax\n"
                 "DEV\t1\tin\t1\tbuiltin\tBuilt-in Mic\n") == 0);
    CHECK(switchblade_mac_audio_set_default(0, 0) == 0u);
    CHECK(switchblade_mac_audio_set_default((uint64_t)UINT32_MAX + 1u, 0) == 0u);
    CHECK(switchblade_mac_audio_set_default(999, 0) == 0u);
    unlink(logp);
    CHECK(switchblade_mac_audio_set_default(2, 0) == 1u);
    for (int i = 0; i < 200 && count_lines(logp) < 1; i++) sleep_ms(5);
    CHECK(switchblade_mac_audio_set_default(1, 0) == 1u);
    for (int i = 0; i < 200 && count_lines(logp) < 2; i++) sleep_ms(5);
    CHECK(switchblade_mac_audio_set_default(1, 1) == 1u);
    for (int i = 0; i < 200 && count_lines(logp) < 3; i++) sleep_ms(5);
    read_file_str(logp, logbuf, sizeof(logbuf));
    CHECK(strcmp(logbuf,
                 "set-default-sink alsa_output.usb-hs\n"
                 "set-default-sink alsa_output.pci-spk\n"
                 "set-default-source alsa_input.pci-mic\n") == 0);
    unsetenv("SB_ZERO_DEVS");

    // #657: positive volume unmutes after setting level; 0% and failed writes leave mute untouched.
    unlink(logp);
    CHECK(switchblade_mac_audio_set_volume(55) == 1u);
    read_file_str(logp, logbuf, sizeof(logbuf));
    CHECK(strcmp(logbuf, "set-sink-volume @DEFAULT_SINK@ 55%\nset-sink-mute @DEFAULT_SINK@ 0\n") == 0);
    unlink(logp);
    CHECK(switchblade_mac_audio_set_volume(140) == 1u);
    read_file_str(logp, logbuf, sizeof(logbuf));
    CHECK(strcmp(logbuf, "set-sink-volume @DEFAULT_SINK@ 100%\nset-sink-mute @DEFAULT_SINK@ 0\n") == 0);
    unlink(logp);
    CHECK(switchblade_mac_audio_set_volume(0) == 1u);
    read_file_str(logp, logbuf, sizeof(logbuf));
    CHECK(strcmp(logbuf, "set-sink-volume @DEFAULT_SINK@ 0%\n") == 0);
    setenv("SB_VOL_FAIL", "1", 1);
    unlink(logp);
    CHECK(switchblade_mac_audio_set_volume(55) == 0u);
    read_file_str(logp, logbuf, sizeof(logbuf));
    CHECK(strcmp(logbuf, "set-sink-volume @DEFAULT_SINK@ 55%\n") == 0);
    unsetenv("SB_VOL_FAIL");

    // Daemon down (both fail, no devices): returns 0.
    setenv("SB_SINK_FAIL", "1", 1);
    setenv("SB_SRC_FAIL", "1", 1);
    setenv("SB_NO_DEVS", "1", 1);
    CHECK(switchblade_mac_audio_read(buf, sizeof(buf)) == 0u);

    // Timeout on get-default-sink bails immediately (1 call).
    unsetenv("SB_SINK_FAIL"); unsetenv("SB_SRC_FAIL"); unsetenv("SB_NO_DEVS");
    setenv("SB_SINK_HANG", "1", 1);
    unlink(logp);
    CHECK(switchblade_mac_audio_read(buf, sizeof(buf)) == 0u);
    CHECK(count_lines(logp) == 1);

    // Timeout on get-default-source bails immediately (2 calls).
    unsetenv("SB_SINK_HANG");
    setenv("SB_SINK", "alsa_output.usb-dac", 1);
    setenv("SB_SRC_HANG", "1", 1);
    unlink(logp);
    CHECK(switchblade_mac_audio_read(buf, sizeof(buf)) == 0u);
    CHECK(count_lines(logp) == 2);
    unsetenv("SB_SRC_HANG");

    // #1453: missing pactl reports an explicit ERROR row (not empty/loading) and rejects writes.
    char nobin[256];
    snprintf(nobin, sizeof(nobin), "%s/anobin", root);
    CHECK(mkdir(nobin, 0700) == 0);
    setenv("PATH", nobin, 1);
    n = switchblade_mac_audio_read(buf, sizeof(buf));
    CHECK(n > 0 && n < sizeof(buf));
    buf[n] = 0;
    CHECK(strcmp((char *)buf, "ERROR\tInstall pactl to control audio\n") == 0);
    CHECK(switchblade_mac_audio_set_volume(50) == 0u);
    CHECK(switchblade_mac_audio_set_mute(1) == 0u);
    CHECK(switchblade_mac_audio_set_default(1, 0) == 0u);
    setenv("PATH", bin, 1);

    printf("PASS test_audio_read\n");
}

// ---- 4. #205 Reduced motion ----
static void test_reduced_motion(const char *root) {
    uint32_t v = 99;
    CHECK(os_lin_motion_parse_portal_u32("v v u 1\n", &v) && v == 1u);
    CHECK(os_lin_motion_parse_portal_u32("v u 0\n", &v) && v == 0u);
    CHECK(os_lin_motion_parse_portal_u32("(<<uint32 1>>,)\n", &v) && v == 1u);
    CHECK(os_lin_motion_parse_portal_u32("(<uint32 0>,)\n", &v) && v == 0u);
    CHECK(!os_lin_motion_parse_portal_u32("s \"hello\"\n", &v));
    CHECK(!os_lin_motion_parse_portal_u32("", &v));

    char bin[256], cfg[256], gtk4[256], gtk3[256], logp[256], script[512], p[512];
    snprintf(bin, sizeof(bin), "%s/mbin", root);
    snprintf(cfg, sizeof(cfg), "%s/cfg", root);
    snprintf(gtk4, sizeof(gtk4), "%s/gtk-4.0", cfg);
    snprintf(gtk3, sizeof(gtk3), "%s/gtk-3.0", cfg);
    snprintf(logp, sizeof(logp), "%s/motion.log", root);
    CHECK(mkdir(bin, 0700) == 0 && mkdir(cfg, 0700) == 0 && mkdir(gtk4, 0700) == 0 && mkdir(gtk3, 0700) == 0);

    setenv("PATH", bin, 1);
    setenv("XDG_CONFIG_HOME", cfg, 1);
    unsetenv("XDG_RUNTIME_DIR");
    unsetenv("DBUS_SESSION_BUS_ADDRESS");

    // Env override (uncached).
    setenv("GTK_ENABLE_ANIMATIONS", "0", 1);
    CHECK(switchblade_mac_should_reduce_motion() == 1u);
    setenv("GTK_ENABLE_ANIMATIONS", "false", 1);
    CHECK(switchblade_mac_should_reduce_motion() == 1u);
    setenv("GTK_ENABLE_ANIMATIONS", "1", 1);
    CHECK(switchblade_mac_should_reduce_motion() == 0u);
    unsetenv("GTK_ENABLE_ANIMATIONS");

    // GTK settings.ini fallback (gtk-3.0 then gtk-4.0 precedence).
    bool to = false;
    CHECK(!os_lin_motion_probe(&to) && !to);
    snprintf(p, sizeof(p), "%s/settings.ini", gtk3);
    write_file(p, "[Settings]\ngtk-enable-animations = false\n", 0600);
    CHECK(os_lin_motion_probe(&to) && !to);
    snprintf(p, sizeof(p), "%s/settings.ini", gtk4);
    write_file(p, "[Settings]\ngtk-enable-animations=true\n", 0600);
    CHECK(!os_lin_motion_probe(&to) && !to);

    // gsettings (no session bus => busctl skipped even if installed).
    snprintf(script, sizeof(script),
             "#!/bin/sh\necho busctl >> '%s'\n"
             "[ \"$SB_BUS_HANG\" = 1 ] && { /bin/sleep 1; exit 0; }\n"
             "[ \"$SB_BUS_FAIL\" = 1 ] && exit 1\n"
             "printf '%%s\\n' \"$SB_BUS_OUT\"\n", logp);
    write_script(bin, "busctl", script);
    snprintf(script, sizeof(script),
             "#!/bin/sh\necho gsettings >> '%s'\nprintf '%%s\\n' \"$SB_GS_OUT\"\n", logp);
    write_script(bin, "gsettings", script);

    setenv("SB_GS_OUT", "false", 1);
    unlink(logp);
    CHECK(os_lin_motion_probe(&to) && !to);
    CHECK(count_lines(logp) == 1); // only gsettings

    // Portal via busctl when session bus is set.
    setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/tmp/nonexistent-test-bus", 1);
    setenv("SB_BUS_OUT", "v v u 0", 1);
    unlink(logp);
    CHECK(!os_lin_motion_probe(&to) && !to);
    CHECK(count_lines(logp) == 1); // portal authoritative, skips gsettings

    setenv("SB_BUS_OUT", "v v u 1", 1);
    CHECK(os_lin_motion_probe(&to) && !to);

    // Portal error falls through to gsettings.
    setenv("SB_BUS_FAIL", "1", 1);
    setenv("SB_GS_OUT", "false", 1);
    CHECK(os_lin_motion_probe(&to) && !to);
    unsetenv("SB_BUS_FAIL");

    // Portal timeout returns false with timed_out=true and does not call gsettings.
    setenv("SB_BUS_HANG", "1", 1);
    unlink(logp);
    CHECK(!os_lin_motion_probe(&to) && to);
    CHECK(count_lines(logp) == 1);
    unsetenv("SB_BUS_HANG");

    // Caching via public ABI: 5 calls invoke busctl only once.
    setenv("SB_BUS_OUT", "v v u 1", 1);
    unlink(logp);
    for (int i = 0; i < 5; i++) CHECK(switchblade_mac_should_reduce_motion() == 1u);
    CHECK(count_lines(logp) == 1);

    // Portal via gdbus when busctl is absent.
    snprintf(p, sizeof(p), "%s/busctl", bin);
    unlink(p);
    write_script(bin, "gdbus", "#!/bin/sh\necho '(<<uint32 1>>,)'\n");
    CHECK(os_lin_motion_probe(&to) && !to);

    printf("PASS test_reduced_motion\n");
}

#include "atlas_linux_test_cases.h"
#include "clip_sync_cap_test_cases.h"
#include "wl_clip_offer_test_cases.h"

int main(void) {
    char root[] = "/tmp/sb-perf-audio-XXXXXX";
    CHECK(mkdtemp(root) != NULL);
    test_glyph_atlas_grow();
    test_icon_atlas_grow();
    test_atlas_memory();
    test_fc_face_index();
    test_clip_gen_gate(root);
    test_clip_sync_cap(root);
    test_wl_data_device_offer_poll(root);
    test_clip_watch_hidden_wake(root);
    test_audio_read(root);
    test_reduced_motion(root);
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "/bin/rm -rf '%s'", root);
    (void)system(cmd);
    printf("ALL PASS\n");
    return 0;
}
