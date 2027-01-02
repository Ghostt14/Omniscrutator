// Linux image/thumbnail decoder, LRU cache, and optional headless wgpu ImageInst render tests.
// CPU-only:
//   clang -std=c11 -O2 -Wall -Wextra -Werror -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     $(pkg-config --cflags cairo libpng) tests/image_linux_test.c libs/gui2/linux/image_linux.c \
//     libs/switchblade_host/mac/clip_blob_mem.c $(pkg-config --libs cairo libpng) -lpthread -ldl -lm \
//     -o .build/image_linux_test && .build/image_linux_test
// With headless wgpu (requires libgui2linux.a, libwgpu_native.a, and a Vulkan ICD such as lavapipe):
//   clang -std=c11 -O2 -Wall -Wextra -Werror -DSB_TEST_WGPU \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac $(pkg-config --cflags cairo libpng) \
//     tests/image_linux_test.c libs/ui/.build/linux/libgui2linux.a libs/ui/.build/linux/libwgpu_native.a \
//     $(pkg-config --libs freetype2 harfbuzz fontconfig libpng cairo wayland-client xkbcommon xcb) \
//     -lpthread -ldl -lm -o .build/image_linux_wgpu_test && .build/image_linux_wgpu_test
#define _GNU_SOURCE
#include "image_linux.h"
#include "image_linux_png.h"
#include "malloc_linux.h"
#include "switchblade_abi.h"

#ifdef SB_TEST_WGPU
#include "gui2_linux.h"
#endif

#include <cairo/cairo.h>
#include <dlfcn.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s:%d %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static void write_solid_png(const char *path, int w, int h, double r, double g, double b, double a) {
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    CHECK(s && cairo_surface_status(s) == CAIRO_STATUS_SUCCESS);
    cairo_t *cr = cairo_create(s);
    CHECK(cr && cairo_status(cr) == CAIRO_STATUS_SUCCESS);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_paint(cr);
    cairo_destroy(cr);
    CHECK(cairo_surface_write_to_png(s, path) == CAIRO_STATUS_SUCCESS);
    cairo_surface_destroy(s);
}

static void write_bytes(const char *path, const uint8_t *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL);
    CHECK(fwrite(data, 1, len, fp) == len);
    CHECK(fclose(fp) == 0);
}

static void write_fake_png_ihdr(const char *path, uint32_t w, uint32_t h) {
    uint8_t buf[40];
    memset(buf, 0, sizeof(buf));
    static const uint8_t sig[8] = { 0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au };
    memcpy(buf, sig, 8);
    buf[11] = 13u;
    memcpy(buf + 12, "IHDR", 4);
    buf[16] = (uint8_t)(w >> 24); buf[17] = (uint8_t)(w >> 16);
    buf[18] = (uint8_t)(w >> 8);  buf[19] = (uint8_t)w;
    buf[20] = (uint8_t)(h >> 24); buf[21] = (uint8_t)(h >> 16);
    buf[22] = (uint8_t)(h >> 8);  buf[23] = (uint8_t)h;
    buf[24] = 8u; buf[25] = 6u;
    write_bytes(path, buf, sizeof(buf));
}

typedef struct {
    uint32_t     uploads;
    uint32_t     releases;
    uint32_t     destroy_now_releases;
    uint32_t     last_released_slot;
    uint32_t     last_w;
    uint32_t     last_h;
    bool         live[SB_THUMB_SLOT_CAP + 1u];
    _Atomic int  wakes;
} MockGpu;

static uint32_t mock_upload(void *ctx, uint32_t slot, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h) {
    MockGpu *m = (MockGpu *)ctx;
    CHECK(slot >= 1u && slot <= SB_THUMB_SLOT_CAP);
    CHECK(rgba != NULL && len == (uint64_t)w * (uint64_t)h * 4u);
    m->uploads++;
    m->last_w = w;
    m->last_h = h;
    m->live[slot] = true;
    return slot;
}

static void mock_release(void *ctx, uint32_t slot, bool destroy_now) {
    MockGpu *m = (MockGpu *)ctx;
    CHECK(slot >= 1u && slot <= SB_THUMB_SLOT_CAP);
    m->releases++;
    if (destroy_now) m->destroy_now_releases++;
    m->last_released_slot = slot;
    m->live[slot] = false;
}

static void mock_wake(void *ctx) {
    MockGpu *m = (MockGpu *)ctx;
    atomic_fetch_add(&m->wakes, 1);
}

static void test_decode_and_guards(const char *dir) {
    char p_red[512], p_semi[512], p_big[512], p_link[512], p_fifo[512];
    char p_wide[512], p_mp[512], p_svg[512], p_gif[512], p_gif_big[512];
    snprintf(p_red, sizeof(p_red), "%s/red.png", dir);
    snprintf(p_semi, sizeof(p_semi), "%s/semi.png", dir);
    snprintf(p_big, sizeof(p_big), "%s/big.png", dir);
    snprintf(p_link, sizeof(p_link), "%s/link.png", dir);
    snprintf(p_fifo, sizeof(p_fifo), "%s/pipe.png", dir);
    snprintf(p_wide, sizeof(p_wide), "%s/wide.png", dir);
    snprintf(p_mp, sizeof(p_mp), "%s/mp.png", dir);
    snprintf(p_svg, sizeof(p_svg), "%s/fake.svg", dir);
    snprintf(p_gif, sizeof(p_gif), "%s/tiny.gif", dir);
    snprintf(p_gif_big, sizeof(p_gif_big), "%s/huge.gif", dir);

    write_solid_png(p_red, 200, 100, 1.0, 0.0, 0.0, 1.0);
    write_solid_png(p_semi, 64, 64, 200.0 / 255.0, 100.0 / 255.0, 50.0 / 255.0, 128.0 / 255.0);
    write_solid_png(p_big, 2048, 1024, 0.0, 0.5, 1.0, 1.0);
    CHECK(symlink(p_red, p_link) == 0);
    CHECK(mkfifo(p_fifo, 0600) == 0);
    write_fake_png_ihdr(p_wide, 9000u, 16u);
    write_fake_png_ihdr(p_mp, 6000u, 6000u);
    static const uint8_t svg[] = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\"/>";
    write_bytes(p_svg, svg, sizeof(svg) - 1u);

    // 1. THUMB_MINI: 64x64, rounded transparent corner, opaque red center.
    uint16_t ow = 0, oh = 0;
    uint8_t *px = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_MINI, (const uint8_t *)p_red, strlen(p_red), 64, 64, 0, 2.0f, &ow, &oh);
    CHECK(px && ow == 64 && oh == 64);
    CHECK(px[3] == 0u); // top-left corner clipped
    const uint8_t *mid = px + (32u * 64u + 32u) * 4u;
    CHECK(mid[0] == 255u && mid[1] == 0u && mid[2] == 0u && mid[3] == 255u);
    free(px);

    // 2. Straight-alpha unpremultiply on semi-transparent PNG.
    px = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p_semi, strlen(p_semi), 300, 200, 128, 1.0f, &ow, &oh);
    CHECK(px && ow == 64 && oh == 64);
    mid = px + (32u * 64u + 32u) * 4u;
    CHECK(abs((int)mid[0] - 200) <= 2 && abs((int)mid[1] - 100) <= 2 &&
          abs((int)mid[2] - 50) <= 2 && abs((int)mid[3] - 128) <= 2);
    free(px);

    // 3. THUMB_PREVIEW never upscales, fits the stage at device scale, and caps at 1536 px.
    px = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p_red, strlen(p_red), 340, 192, 144, 2.0f, &ow, &oh);
    CHECK(px && ow == 200 && oh == 100 && px[3] == 0u);
    free(px);

    px = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p_big, strlen(p_big), 340, 192, 144, 2.0f, &ow, &oh);
    CHECK(px && ow == 640 && oh == 320 && px[3] == 0u);
    free(px);

    px = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p_big, strlen(p_big), 2000, 2000, 144, 2.0f, &ow, &oh);
    CHECK(px && ow == 1536 && oh == 768 && px[3] == 0u);
    free(px);

    // 4. THUMB_CARD with fractional scale and rounded corners.
    px = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_CARD, (const uint8_t *)p_red, strlen(p_red), 120, 90, 128, 1.5f, &ow, &oh);
    CHECK(px && ow == 120 && oh == 90 && px[3] == 0u);
    mid = px + (45u * 120u + 60u) * 4u;
    CHECK(mid[0] == 255u && mid[1] == 0u && mid[2] == 0u && mid[3] == 255u);
    free(px);

    // 5. Safety guards: symlink, directory, FIFO, embedded NUL, oversized IHDR, SVG, bad kind.
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_MINI, (const uint8_t *)p_link, strlen(p_link), 64, 64, 0, 1.0f, &ow, &oh));
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_MINI, (const uint8_t *)dir, strlen(dir), 64, 64, 0, 1.0f, &ow, &oh));
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_MINI, (const uint8_t *)p_fifo, strlen(p_fifo), 64, 64, 0, 1.0f, &ow, &oh));
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_MINI, (const uint8_t *)p_red, strlen(p_red) + 1u, 64, 64, 0, 1.0f, &ow, &oh));
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p_wide, strlen(p_wide), 300, 200, 0, 1.0f, &ow, &oh));
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p_mp, strlen(p_mp), 300, 200, 0, 1.0f, &ow, &oh));
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_MINI, (const uint8_t *)p_svg, strlen(p_svg), 64, 64, 0, 1.0f, &ow, &oh));
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_FAVICON, (const uint8_t *)p_red, strlen(p_red), 64, 64, 0, 1.0f, &ow, &oh));
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_CONTACT, (const uint8_t *)p_red, strlen(p_red), 64, 64, 0, 1.0f, &ow, &oh));

    // 6. Optional gdk-pixbuf GIF decode + oversized dimension rejection.
    // Minimal 1x1 solid green GIF89a (35 bytes).
    static const uint8_t gif1x1[] = {
        'G','I','F','8','9','a', 0x01,0x00, 0x01,0x00, 0x80, 0x00, 0x00,
        0x00,0xFF,0x00, 0x00,0x00,0x00,
        0x2C, 0x00,0x00, 0x00,0x00, 0x01,0x00, 0x01,0x00, 0x00,
        0x02, 0x02, 0x44, 0x01, 0x00, 0x3B
    };
    write_bytes(p_gif, gif1x1, sizeof(gif1x1));
    uint8_t gif_huge[sizeof(gif1x1)];
    memcpy(gif_huge, gif1x1, sizeof(gif1x1));
    gif_huge[6] = 0x10; gif_huge[7] = 0x27; // 10000
    gif_huge[8] = 0x10; gif_huge[9] = 0x27; // 10000
    write_bytes(p_gif_big, gif_huge, sizeof(gif_huge));
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_MINI, (const uint8_t *)p_gif_big, strlen(p_gif_big), 64, 64, 0, 1.0f, &ow, &oh));

    void *pb_dl = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    const char *pb_env = getenv("SWITCHBLADE_GDK_PIXBUF");
    if (pb_dl && (!pb_env || strcmp(pb_env, "0") != 0)) {
        px = sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_MINI, (const uint8_t *)p_gif, strlen(p_gif), 64, 64, 0, 1.0f, &ow, &oh);
        CHECK(px && ow == 64 && oh == 64);
        mid = px + (32u * 64u + 32u) * 4u;
        CHECK(mid[0] == 0u && mid[1] == 255u && mid[2] == 0u && mid[3] == 255u);
        free(px);
    }

    unlink(p_red); unlink(p_semi); unlink(p_big); unlink(p_link); unlink(p_fifo);
    unlink(p_wide); unlink(p_mp); unlink(p_svg); unlink(p_gif); unlink(p_gif_big);
}

static void test_cache_lru_and_async(const char *dir) {
    char pa[512], pb[512], pc[512], pmiss[512];
    snprintf(pa, sizeof(pa), "%s/a.png", dir);
    snprintf(pb, sizeof(pb), "%s/b.png", dir);
    snprintf(pc, sizeof(pc), "%s/c.png", dir);
    snprintf(pmiss, sizeof(pmiss), "%s/miss.png", dir);
    write_solid_png(pa, 32, 32, 1.0, 0.0, 0.0, 1.0);
    write_solid_png(pb, 32, 32, 0.0, 1.0, 0.0, 1.0);
    write_solid_png(pc, 32, 32, 0.0, 0.0, 1.0, 1.0);

    // Budget fits exactly two 64x64 RGBA8 mini thumbnails (32 KiB).
    MockGpu mg = { 0 };
    SbThumbOps ops = { .ctx = &mg, .upload = mock_upload, .release = mock_release, .wake = mock_wake };
    const size_t one_mini = 64u * 64u * 4u;
    SbThumbCache *tc = sb_thumb_create(&ops, true, 2u * one_mini);
    CHECK(tc != NULL);

    uint64_t ha = sb_thumb_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)pa, strlen(pa), 320, 320, 0, 2.0f);
    uint64_t hb = sb_thumb_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)pb, strlen(pb), 320, 320, 0, 2.0f);
    CHECK((ha & 0xFFFFFFFFu) == 1u && ((ha >> 32) & 0xFFFFu) == 64u && ((ha >> 48) & 0xFFFFu) == 64u);
    CHECK((hb & 0xFFFFFFFFu) == 2u);
    CHECK(mg.uploads == 2u && sb_thumb_used_slots(tc) == 2u && sb_thumb_used_bytes(tc) == 2u * one_mini);

    // Touch A (cache hit, no upload), then insert C -> B (slot 2) must be LRU-evicted.
    CHECK(sb_thumb_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)pa, strlen(pa), 320, 320, 0, 2.0f) == ha);
    CHECK(mg.uploads == 2u);
    uint64_t hc = sb_thumb_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)pc, strlen(pc), 320, 320, 0, 2.0f);
    CHECK((hc & 0xFFFFFFFFu) == 2u);
    CHECK(mg.releases == 1u && mg.last_released_slot == 2u && mg.destroy_now_releases == 0u);
    CHECK(sb_thumb_used_slots(tc) == 2u && sb_thumb_used_bytes(tc) == 2u * one_mini);

    // Negative cache cleared by evict(path).
    CHECK(sb_thumb_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)pmiss, strlen(pmiss), 320, 320, 0, 1.0f) == 0u);
    write_solid_png(pmiss, 16, 16, 1.0, 1.0, 0.0, 1.0);
    CHECK(sb_thumb_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)pmiss, strlen(pmiss), 320, 320, 0, 1.0f) == 0u);
    (void)sb_thumb_evict(tc, (const uint8_t *)pmiss, strlen(pmiss));
    CHECK(sb_thumb_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)pmiss, strlen(pmiss), 320, 320, 0, 1.0f) != 0u);

    // Hidden-window release drops all slots immediately with destroy_now = true.
    sb_thumb_release_hidden(tc);
    CHECK(sb_thumb_used_slots(tc) == 0u && sb_thumb_used_bytes(tc) == 0u);
    CHECK(mg.destroy_now_releases == 2u);
    CHECK(!mg.live[1] && !mg.live[2]);

    // Re-resolving after hide re-uploads cleanly.
    uint32_t before = mg.uploads;
    CHECK(sb_thumb_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)pa, strlen(pa), 320, 320, 0, 2.0f) != 0u);
    CHECK(mg.uploads == before + 1u);
    CHECK(sb_thumb_evict(tc, (const uint8_t *)pa, strlen(pa)) == 1u);
    CHECK(sb_thumb_used_slots(tc) == 0u);
    sb_thumb_destroy(tc);

    // Async (live) worker: miss returns 0, worker wakes, sync uploads, next resolve hits.
    MockGpu ag = { 0 };
    SbThumbOps aops = { .ctx = &ag, .upload = mock_upload, .release = mock_release, .wake = mock_wake };
    SbThumbCache *atc = sb_thumb_create(&aops, false, 0u);
    CHECK(atc != NULL);
    CHECK(sb_thumb_resolve(atc, SWITCHBLADE_THUMB_CARD, (const uint8_t *)pa, strlen(pa), 80u * 16u, 60u * 16u, 8u * 16u, 1.5f) == 0u);
    for (int i = 0; i < 2000 && atomic_load(&ag.wakes) == 0; i++) usleep(1000);
    CHECK(atomic_load(&ag.wakes) >= 1);
    sb_thumb_sync(atc);
    uint64_t hcard = sb_thumb_resolve(atc, SWITCHBLADE_THUMB_CARD, (const uint8_t *)pa, strlen(pa), 80u * 16u, 60u * 16u, 8u * 16u, 1.5f);
    CHECK((hcard & 0xFFFFFFFFu) == 1u);
    CHECK(((hcard >> 32) & 0xFFFFu) == 120u && ((hcard >> 48) & 0xFFFFu) == 90u);
    sb_thumb_release_hidden(atc);
    CHECK(sb_thumb_used_slots(atc) == 0u && ag.destroy_now_releases == 1u);
    sb_thumb_destroy(atc);

    unlink(pa); unlink(pb); unlink(pc); unlink(pmiss);
}

static uint64_t resolve_preview(SbThumbCache *tc, const char *path, uint32_t w, uint32_t h, float scale) {
    return sb_thumb_resolve(tc, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)path, strlen(path),
                            w * 16u, h * 16u, 10u * 16u, scale);
}

static bool handle_is(uint64_t h, uint32_t w, uint32_t ht) {
    return (h & 0xFFFFFFFFu) != 0u && ((h >> 32) & 0xFFFFu) == w && ((h >> 48) & 0xFFFFu) == ht;
}

// On-screen corner radius in points, estimated from the transparent area of the top-left corner.
static double corner_radius_pt(const char *path, float scale, double drawn_w) {
    uint16_t w = 0, h = 0;
    uint8_t *px = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)path, strlen(path), 385, 192, 160, scale, &w, &h);
    CHECK(px != NULL);
    double empty = 0.0;
    for (uint32_t y = 0; y < h / 2u; y++) {
        for (uint32_t x = 0; x < w / 2u; x++) empty += 1.0 - px[((size_t)y * w + x) * 4u + 3u] / 255.0;
    }
    free(px);
    return sqrt(empty / (1.0 - 3.14159265358979 / 4.0)) * drawn_w / w;
}

static void test_preview_sizing(const char *dir) {
    char p_hd[512], p_small[512], p_sq[512];
    snprintf(p_hd, sizeof(p_hd), "%s/hd.png", dir);
    snprintf(p_small, sizeof(p_small), "%s/small.png", dir);
    snprintf(p_sq, sizeof(p_sq), "%s/square.png", dir);
    write_solid_png(p_hd, 1920, 1080, 0.2, 0.4, 0.6, 1.0);
    write_solid_png(p_small, 120, 80, 0.2, 0.4, 0.6, 1.0);
    write_solid_png(p_sq, 1600, 1600, 0.2, 0.4, 0.6, 1.0);

    MockGpu mg = { 0 };
    SbThumbOps ops = { .ctx = &mg, .upload = mock_upload, .release = mock_release, .wake = mock_wake };
    SbThumbCache *tc = sb_thumb_create(&ops, true, SB_THUMB_MAX_BYTES);
    CHECK(tc != NULL);

    // The 385x192 clipboard card draws a 1536x864 image at 305x172 pt.
    uint64_t h1 = resolve_preview(tc, p_hd, 385, 192, 1.0f);
    CHECK(handle_is(h1, 1536, 864));
    CHECK(mg.last_w == 305u && mg.last_h == 172u);
    CHECK(sb_thumb_used_bytes(tc) == 305u * 172u * 4u);
    CHECK(resolve_preview(tc, p_hd, 385, 192, 1.0f) == h1 && mg.uploads == 1u);

    // A different scale gets its own texture and the same logical size.
    CHECK(handle_is(resolve_preview(tc, p_hd, 385, 192, 2.0f), 1536, 864));
    CHECK(mg.uploads == 2u && mg.last_w == 610u && mg.last_h == 344u);
    CHECK(sb_thumb_used_bytes(tc) == 5u * 305u * 172u * 4u);
    CHECK(sb_thumb_max_bytes(tc) == SB_THUMB_MAX_BYTES);

    // Never upscaled past the source.
    CHECK(handle_is(resolve_preview(tc, p_small, 385, 192, 2.0f), 120, 80));
    CHECK(mg.last_w == 120u && mg.last_h == 80u);

    // Above 2x the default budget grows, within its ceiling.
    CHECK(handle_is(resolve_preview(tc, p_hd, 385, 192, 2.5f), 1536, 864));
    CHECK(sb_thumb_max_bytes(tc) > SB_THUMB_MAX_BYTES && sb_thumb_max_bytes(tc) < SB_THUMB_MAX_BYTES_HIDPI);
    CHECK(handle_is(resolve_preview(tc, p_hd, 385, 192, 4.0f), 1536, 864));
    CHECK(sb_thumb_max_bytes(tc) == SB_THUMB_MAX_BYTES_HIDPI);

    // One maximum-size preview fits the default budget, evicting older entries.
    CHECK(handle_is(resolve_preview(tc, p_sq, 2000, 2000, 1.0f), 1536, 1536));
    CHECK(mg.last_w == 1536u && mg.last_h == 1536u);
    CHECK(handle_is(resolve_preview(tc, p_sq, 2001, 2000, 1.0f), 1536, 1536));
    CHECK(sb_thumb_used_slots(tc) == 1u && sb_thumb_used_bytes(tc) == 1536u * 1536u * 4u);
    sb_thumb_destroy(tc);

    // An explicit budget stays fixed.
    tc = sb_thumb_create(&ops, true, 1024u * 1024u);
    CHECK(tc && resolve_preview(tc, p_small, 385, 192, 4.0f) != 0u);
    CHECK(sb_thumb_max_bytes(tc) == 1024u * 1024u);
    sb_thumb_destroy(tc);

    // Corners keep their 10 pt radius at every scale (8x decodes at the full 1536 px).
    CHECK(fabs(corner_radius_pt(p_hd, 1.0f, 305.0) - 10.0) < 0.5);
    CHECK(fabs(corner_radius_pt(p_hd, 2.0f, 305.0) - 10.0) < 0.5);
    CHECK(fabs(corner_radius_pt(p_hd, 8.0f, 305.0) - 10.0) < 0.5);

    // The async path reports the logical size too.
    MockGpu ag = { 0 };
    SbThumbOps aops = { .ctx = &ag, .upload = mock_upload, .release = mock_release, .wake = mock_wake };
    SbThumbCache *atc = sb_thumb_create(&aops, false, 0u);
    CHECK(atc && resolve_preview(atc, p_hd, 385, 192, 1.0f) == 0u);
    for (int i = 0; i < 5000 && atomic_load(&ag.wakes) == 0; i++) usleep(1000);
    sb_thumb_sync(atc);
    CHECK(handle_is(resolve_preview(atc, p_hd, 385, 192, 1.0f), 1536, 864));
    CHECK(ag.last_w == 305u && ag.last_h == 172u && sb_thumb_used_bytes(atc) == 305u * 172u * 4u);
    sb_thumb_destroy(atc);

    unlink(p_hd); unlink(p_small); unlink(p_sq);
}

static void load_sym(void *dl, const char *name, void *out) {
    void *sym = dlsym(dl, name);
    memcpy(out, &sym, sizeof(sym));
}

// JPEG previews decode below full size but report the same upright logical size as before.
static void test_jpeg_preview(const char *dir) {
    const char *env = getenv("SWITCHBLADE_GDK_PIXBUF");
    if (env && strcmp(env, "0") == 0) return;
    void *dl = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!dl) return;
    void *(*pb_new)(int, int, int, int, int);
    void (*pb_fill)(void *, uint32_t);
    int (*pb_save)(void *, char **, size_t *, const char *, char **, char **, void **);
    void (*pb_unref)(void *);
    void (*g_free_fn)(void *);
    load_sym(dl, "gdk_pixbuf_new", &pb_new);
    load_sym(dl, "gdk_pixbuf_fill", &pb_fill);
    load_sym(dl, "gdk_pixbuf_save_to_bufferv", &pb_save);
    load_sym(dl, "g_object_unref", &pb_unref);
    load_sym(dl, "g_free", &g_free_fn);
    if (!pb_new || !pb_fill || !pb_save || !pb_unref || !g_free_fn) return;

    void *pb = pb_new(0, 0, 8, 2000, 1000);
    CHECK(pb != NULL);
    pb_fill(pb, 0xFF0000FFu);
    char *jpg = NULL;
    size_t len = 0;
    int saved = pb_save(pb, &jpg, &len, "jpeg", NULL, NULL, NULL);
    pb_unref(pb);
    if (!saved) return; // no JPEG encoder in this gdk-pixbuf build

    char p_jpg[512], p_rot[512];
    snprintf(p_jpg, sizeof(p_jpg), "%s/wide.jpg", dir);
    snprintf(p_rot, sizeof(p_rot), "%s/rotated.jpg", dir);
    write_bytes(p_jpg, (const uint8_t *)jpg, len);
    uint16_t w = 0, h = 0;
    uint8_t *px = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_MINI, (const uint8_t *)p_jpg, strlen(p_jpg), 64, 64, 0, 1.0f, &w, &h);
    if (!px) { // no usable JPEG decoder
        g_free_fn(jpg);
        unlink(p_jpg);
        return;
    }
    free(px);
    // Same file with an EXIF APP1 segment asking for a 90 degree rotation (orientation 6).
    static const uint8_t exif[] = {
        0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0, 'M', 'M', 0x00, 0x2A, 0, 0, 0, 8,
        0x00, 0x01, 0x01, 0x12, 0x00, 0x03, 0, 0, 0, 1, 0x00, 0x06, 0, 0, 0, 0, 0, 0,
    };
    uint8_t *rot = (uint8_t *)malloc(len + sizeof(exif));
    CHECK(rot != NULL);
    memcpy(rot, jpg, 2);
    memcpy(rot + 2, exif, sizeof(exif));
    memcpy(rot + 2 + sizeof(exif), jpg + 2, len - 2);
    write_bytes(p_rot, rot, len + sizeof(exif));
    free(rot);
    g_free_fn(jpg);

    MockGpu mg = { 0 };
    SbThumbOps ops = { .ctx = &mg, .upload = mock_upload, .release = mock_release, .wake = mock_wake };
    SbThumbCache *tc = sb_thumb_create(&ops, true, 0u);
    CHECK(tc != NULL);
    CHECK(handle_is(resolve_preview(tc, p_jpg, 385, 192, 1.0f), 1536, 768));
    CHECK(mg.last_w == 344u && mg.last_h == 172u);
    // An oversized stage decodes without reduction and gives the reference orientation.
    uint64_t full = resolve_preview(tc, p_rot, 2000, 2000, 1.0f);
    uint32_t fw = mg.last_w, fh = mg.last_h;
    CHECK(handle_is(full, fw, fh) && ((fw == 768u && fh == 1536u) || (fw == 1536u && fh == 768u)));
    CHECK(handle_is(resolve_preview(tc, p_rot, 385, 192, 1.0f), fw, fh));
    CHECK(mg.last_w == (fw < fh ? 86u : 344u) && mg.last_h == 172u);
    sb_thumb_destroy(tc);

    px = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p_rot, strlen(p_rot), 385, 192, 160, 1.0f, &w, &h);
    CHECK(px && w == mg.last_w && h == 172);
    const uint8_t *mid = px + ((size_t)(h / 2u) * w + w / 2u) * 4u;
    CHECK(mid[0] >= 250u && mid[1] <= 5u && mid[2] <= 5u && mid[3] == 255u);
    free(px);
    unlink(p_jpg); unlink(p_rot);
}

// Sanitizers replace malloc, so glibc's tuning can't be observed under them.
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define SB_TEST_SANITIZED 1
#endif
#endif
#if !defined(SB_TEST_SANITIZED) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#define SB_TEST_REAL_MALLOC 1
#endif

static void test_malloc_tune(void) {
#ifdef __GLIBC__
    static const char *const vars[] = {
        "MALLOC_MMAP_THRESHOLD_", "MALLOC_TRIM_THRESHOLD_", "MALLOC_TOP_PAD_", "MALLOC_MMAP_MAX_",
        "GLIBC_TUNABLES",
    };
    for (size_t i = 0; i < 5; i++) unsetenv(vars[i]);
    for (size_t i = 0; i < 5; i++) {
        CHECK(setenv(vars[i], i == 4 ? "glibc.malloc.mmap_threshold=1048576" : "1048576", 1) == 0);
        CHECK(!sb_malloc_tune());
        unsetenv(vars[i]);
    }
    CHECK(setenv("GLIBC_TUNABLES", "glibc.cpu.hwcaps=-AVX2", 1) == 0);
    bool tuned = sb_malloc_tune();
    unsetenv("GLIBC_TUNABLES");
#if defined(SB_TEST_REAL_MALLOC) && __GLIBC_PREREQ(2, 33)
    CHECK(tuned);
    // Freeing a large block must not move later medium blocks onto the heap.
    void *volatile big = malloc(8u << 20);
    CHECK(big != NULL);
    free(big);
    void *volatile mid = malloc(1u << 20);
    CHECK(mid != NULL);
    CHECK(mallinfo2().hblkhd >= (1u << 20));
    free(mid);
#else
    (void)tuned;
#endif
#else
    CHECK(!sb_malloc_tune());
#endif
}

#ifdef SB_TEST_WGPU
static void test_wgpu_render(const char *dir) {
    Gui2LinuxSurfaceDesc sd = { .kind = GUI2_LINUX_SURFACE_HEADLESS };
    Gui2LinuxGpu *g = gui2_linux_gpu_create(&sd, 64u, 64u, 2.0f, false);
    CHECK(g != NULL);

    uint8_t red[4 * 4 * 4], blue[4 * 4 * 4];
    for (int i = 0; i < 16; i++) {
        red[i * 4 + 0] = 255; red[i * 4 + 1] = 0; red[i * 4 + 2] = 0; red[i * 4 + 3] = 255;
        blue[i * 4 + 0] = 0; blue[i * 4 + 1] = 0; blue[i * 4 + 2] = 255; blue[i * 4 + 3] = 255;
    }
    CHECK(gui2_linux_gpu_upload_image(g, 0, red, 8, 4, 4) == 0u); // short buffer rejected
    uint32_t id_red = gui2_linux_gpu_upload_image(g, 0, red, sizeof(red), 4, 4);
    uint32_t id_blue = gui2_linux_gpu_upload_image(g, 0, blue, sizeof(blue), 4, 4);
    CHECK(id_red == 1u && id_blue == 2u);

    ClipRect rclip = {
        .rect = (blood_f32x4){ 8.0f, 8.0f, 40.0f, 40.0f },
        .radii = (blood_f32x4){ 12.0f, 12.0f, 12.0f, 12.0f },
    };
    ImageInst insts[4];
    memset(insts, 0, sizeof(insts));
    // 0: base red with rounded clip at (8,8,40,40) r=12
    insts[0].rect = (blood_f32x4){ 8.0f, 8.0f, 40.0f, 40.0f };
    insts[0].uv = (blood_f32x4){ 0.0f, 0.0f, 1.0f, 1.0f };
    insts[0].tint = (blood_f16x4){ (_Float16)1.0f, (_Float16)1.0f, (_Float16)1.0f, (_Float16)1.0f };
    insts[0].image = id_red;
    insts[0].flags = 32u | (0u << 16);
    // 1: out-of-bounds clip index -> must fail closed (never drawn)
    insts[1] = insts[0];
    insts[1].rect = (blood_f32x4){ 0.0f, 0.0f, 64.0f, 64.0f };
    insts[1].flags = 32u | (9u << 16);
    // 2: overlay blue at (24,24,16,16) clipped to (24,24,8,16) -> draws over red on left half only
    insts[2].rect = (blood_f32x4){ 24.0f, 24.0f, 16.0f, 16.0f };
    insts[2].clip = (blood_f32x4){ 24.0f, 24.0f, 8.0f, 16.0f };
    insts[2].uv = (blood_f32x4){ 0.0f, 0.0f, 1.0f, 1.0f };
    insts[2].tint = (blood_f16x4){ (_Float16)1.0f, (_Float16)1.0f, (_Float16)1.0f, (_Float16)1.0f };
    insts[2].image = id_blue;
    insts[2].flags = 4u; // QUAD_OVERLAY
    // 3: semi-transparent red at (52,52,8,8) with tint alpha 0.5
    insts[3].rect = (blood_f32x4){ 52.0f, 52.0f, 8.0f, 8.0f };
    insts[3].uv = (blood_f32x4){ 0.0f, 0.0f, 1.0f, 1.0f };
    insts[3].tint = (blood_f16x4){ (_Float16)0.5f, (_Float16)0.5f, (_Float16)0.5f, (_Float16)0.5f };
    insts[3].image = id_red;

    CHECK(gui2_linux_gpu_render(g, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, insts, 4, &rclip, 1, false) > 0u);
    uint8_t *bgra = (uint8_t *)calloc(128u * 128u * 4u, 1u);
    CHECK(bgra && gui2_linux_gpu_read_pixels(g, bgra, 128u * 128u * 4u) == 128u * 128u * 4u);

    // At 2x scale: (9,9) pt -> (18,18) px is inside AABB but outside r=12 corner -> transparent.
    const uint8_t *corner = bgra + (18u * 128u + 18u) * 4u;
    CHECK(corner[3] == 0u);
    // (20,20) pt -> (40,40) px is solid red (BGRA: B=0, G=0, R=255, A=255).
    const uint8_t *p_red = bgra + (40u * 128u + 40u) * 4u;
    CHECK(p_red[2] >= 250u && p_red[1] <= 5u && p_red[0] <= 5u && p_red[3] >= 250u);
    // (28,30) pt -> (56,60) px is overlay blue.
    const uint8_t *p_blue = bgra + (60u * 128u + 56u) * 4u;
    CHECK(p_blue[0] >= 250u && p_blue[1] <= 5u && p_blue[2] <= 5u && p_blue[3] >= 250u);
    // (36,30) pt -> (72,60) px is outside overlay clip -> still base red.
    const uint8_t *p_clipped = bgra + (60u * 128u + 72u) * 4u;
    CHECK(p_clipped[2] >= 250u && p_clipped[0] <= 5u && p_clipped[3] >= 250u);
    // (56,56) pt -> (112,112) px has alpha ~128.
    const uint8_t *p_half = bgra + (112u * 128u + 112u) * 4u;
    CHECK(p_half[3] >= 120u && p_half[3] <= 136u);

    // End-to-end resolve_thumb -> render -> release_hidden -> re-resolve.
    char pg[512];
    snprintf(pg, sizeof(pg), "%s/green.png", dir);
    write_solid_png(pg, 256, 256, 0.0, 1.0, 0.0, 1.0);
    uint64_t ht = gui2_linux_gpu_resolve_thumb(g, 1u, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)pg, strlen(pg), 64u * 16u, 64u * 16u, 0u, 2.0f);
    CHECK(handle_is(ht, 256, 256)); // logical size, backed by an 88x88 texture
    ImageInst ti = { 0 };
    ti.rect = (blood_f32x4){ 16.0f, 16.0f, 32.0f, 32.0f };
    ti.uv = (blood_f32x4){ 0.0f, 0.0f, 1.0f, 1.0f };
    ti.tint = (blood_f16x4){ (_Float16)1.0f, (_Float16)1.0f, (_Float16)1.0f, (_Float16)1.0f };
    ti.image = (uint32_t)(ht & 0xFFFFFFFFu);
    CHECK(gui2_linux_gpu_render(g, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ti, 1, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, 128u * 128u * 4u) == 128u * 128u * 4u);
    const uint8_t *p_grn = bgra + (64u * 128u + 64u) * 4u;
    CHECK(p_grn[1] >= 250u && p_grn[0] <= 5u && p_grn[2] <= 5u && p_grn[3] >= 250u);

    gui2_linux_gpu_release_hidden(g);
    CHECK(gui2_linux_gpu_render(g, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ti, 1, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, 128u * 128u * 4u) == 128u * 128u * 4u);
    CHECK(bgra[(64u * 128u + 64u) * 4u + 3u] == 0u); // freed thumb slot draws nothing

    ht = gui2_linux_gpu_resolve_thumb(g, 1u, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)pg, strlen(pg), 64u * 16u, 64u * 16u, 0u, 2.0f);
    CHECK((ht & 0xFFFFFFFFu) != 0u);
    ti.image = (uint32_t)(ht & 0xFFFFFFFFu);
    CHECK(gui2_linux_gpu_render(g, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ti, 1, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, bgra, 128u * 128u * 4u) == 128u * 128u * 4u);
    CHECK(bgra[(64u * 128u + 64u) * 4u + 1u] >= 250u);

    unlink(pg);
    free(bgra);
    gui2_linux_gpu_destroy(g);
}
#endif

enum { PNG_PAT_GRAD = 0, PNG_PAT_FRINGE, PNG_PAT_STRIPES, PNG_PAT_PAL_TRNS, PNG_PAT_SOLID };

static void write_png_pat(const char *path, uint32_t w, uint32_t h,
                          int depth, int ctype, int interlace, int pat) {
    FILE *fp = fopen(path, "wb");
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    CHECK(fp && png && info && setjmp(png_jmpbuf(png)) == 0);
    png_init_io(png, fp);
    png_set_IHDR(png, info, w, h, depth, ctype, interlace,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    if (ctype == PNG_COLOR_TYPE_PALETTE) {
        png_color pal[3] = { { 0, 200, 0 }, { 0, 0, 255 }, { 240, 80, 40 } };
        png_byte trns[3] = { 255, 0, 128 };
        png_set_PLTE(png, info, pal, 3);
        png_set_tRNS(png, info, trns, 3, NULL);
    }
    png_write_info(png, info);
    if (depth < 8) png_set_packing(png);
    uint8_t *row = (uint8_t *)calloc((size_t)w * 8u, 1u);
    CHECK(row != NULL);
    int passes = (interlace == PNG_INTERLACE_ADAM7) ? png_set_interlace_handling(png) : 1;
    for (int pass = 0; pass < passes; pass++) {
        for (uint32_t y = 0; y < h; y++) {
            uint8_t gy = (uint8_t)((y * 255u) / (h - 1u));
            for (uint32_t x = 0; x < w; x++) {
                uint8_t gx = (uint8_t)((x * 255u) / (w - 1u));
                if (ctype == PNG_COLOR_TYPE_RGB && depth == 8) {
                    uint8_t r = gx, g = gy, b = 120u;
                    if (pat == PNG_PAT_STRIPES) {
                        r = x < 500u ? 255u : 0u; g = (x >= 500u && x < 1100u) ? 255u : 0u; b = x >= 1100u ? 255u : 0u;
                    } else if (pat == PNG_PAT_SOLID) { r = 40u; g = 120u; b = 200u; }
                    row[x * 3u] = r; row[x * 3u + 1u] = g; row[x * 3u + 2u] = b;
                } else if (ctype == PNG_COLOR_TYPE_RGB && depth == 16) {
                    row[x * 6u] = row[x * 6u + 1u] = gx;
                    row[x * 6u + 2u] = row[x * 6u + 3u] = gy;
                    row[x * 6u + 4u] = row[x * 6u + 5u] = 90u;
                } else if (ctype == PNG_COLOR_TYPE_RGBA) {
                    // Alternate opaque white with transparent red/black to catch fringe/bleed.
                    bool on = ((x + y) & 1u) == 0u;
                    row[x * 4u] = (on || (x & 2u)) ? 255u : 0u;
                    row[x * 4u + 1u] = row[x * 4u + 2u] = row[x * 4u + 3u] = on ? 255u : 0u;
                } else if (ctype == PNG_COLOR_TYPE_PALETTE) {
                    row[x] = (x < w / 2u) ? (uint8_t)(x & 1u) : 2u;
                } else if (ctype == PNG_COLOR_TYPE_GRAY) {
                    row[x] = (depth == 4) ? (uint8_t)(gx >> 4) : gx;
                } else {
                    row[x * 2u] = gx; row[x * 2u + 1u] = (uint8_t)(64u + (gy >> 1));
                }
            }
            png_write_row(png, row);
        }
    }
    png_write_end(png, NULL); free(row); png_destroy_write_struct(&png, &info); CHECK(fclose(fp) == 0);
}

static uint8_t *slurp_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    CHECK(fp && fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    uint8_t *buf = sz > 0 ? (uint8_t *)malloc((size_t)sz) : NULL;
    CHECK(buf && fseek(fp, 0, SEEK_SET) == 0 && fread(buf, 1, (size_t)sz, fp) == (size_t)sz && fclose(fp) == 0);
    *out_len = (size_t)sz;
    return buf;
}

// Compare interior of a decoded PREVIEW against Cairo's full-resolution decode + CAIRO_FILTER_GOOD.
static void check_matches_cairo_preview(const char *tag, const char *path, uint16_t sw, uint16_t sh, int max_tol) {
    uint16_t ow = 0, oh = 0;
    uint8_t *got = sb_image_decode_thumb_rgba(
        SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)path, strlen(path), sw, sh, 16, 1.0f, &ow, &oh);
    CHECK(got && ow > 32 && oh > 32);
    cairo_surface_t *src = cairo_image_surface_create_from_png(path);
    cairo_surface_t *dst = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, ow, oh);
    CHECK(cairo_surface_status(src) == CAIRO_STATUS_SUCCESS && cairo_surface_status(dst) == CAIRO_STATUS_SUCCESS);
    cairo_t *cr = cairo_create(dst);
    cairo_scale(cr, (double)ow / cairo_image_surface_get_width(src), (double)oh / cairo_image_surface_get_height(src));
    cairo_set_source_surface(cr, src, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(dst);
    const uint8_t *ref = cairo_image_surface_get_data(dst);
    int stride = cairo_image_surface_get_stride(dst);
    for (uint32_t y = 12; y + 12 < oh; y++) {
        for (uint32_t x = 12; x + 12 < ow; x++) {
            uint32_t p;
            memcpy(&p, ref + (size_t)y * (size_t)stride + (size_t)x * 4u, 4u);
            uint32_t a = p >> 24, r = (p >> 16) & 255u, g = (p >> 8) & 255u, b = p & 255u;
            const uint8_t *gp = got + ((size_t)y * ow + x) * 4u;
            // Compare in premultiplied space so 1-LSB rounding isn't amplified by 255/a.
            int gr = (int)((gp[0] * gp[3] + 127u) / 255u), gg = (int)((gp[1] * gp[3] + 127u) / 255u);
            int gb = (int)((gp[2] * gp[3] + 127u) / 255u);
            if (abs(gr - (int)r) > max_tol || abs(gg - (int)g) > max_tol ||
                abs(gb - (int)b) > max_tol || abs((int)gp[3] - (int)a) > max_tol) {
                fprintf(stderr, "FAIL %s (%u,%u) got=(%d,%d,%d,%u) ref=(%u,%u,%u,%u)\n",
                        tag, x, y, gr, gg, gb, gp[3], r, g, b, a);
                exit(1);
            }
        }
    }
    cairo_surface_destroy(dst); cairo_surface_destroy(src); free(got);
}

static void test_png_stream(const char *dir) {
    char p[512], p_bad[512];
    snprintf(p, sizeof(p), "%s/stream.png", dir);
    snprintf(p_bad, sizeof(p_bad), "%s/trunc.png", dir);

    // 1. RGB 8-bit (exact & odd remainder dims), truncated mid-IDAT, and lw/lh preservation.
    write_png_pat(p, 1024, 768, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_PAT_GRAD);
    size_t blen = 0;
    uint8_t *buf = slurp_file(p, &blen);
    cairo_surface_t *red = sb_png_decode_streamed(buf, blen, 1024, 768, 4);
    CHECK(red && cairo_image_surface_get_width(red) == 256 && cairo_image_surface_get_height(red) == 192);
    cairo_surface_destroy(red);
    write_bytes(p_bad, buf, blen / 2u);
    CHECK(sb_png_decode_streamed(buf, blen / 2u, 1024, 768, 4) == NULL);
    free(buf);
    uint16_t ow = 0, oh = 0;
    CHECK(!sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_MINI, (const uint8_t *)p_bad, strlen(p_bad), 64, 64, 0, 1.0f, &ow, &oh));
    check_matches_cairo_preview("rgb8", p, 276, 212, 3);

    write_png_pat(p, 1027, 771, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_PAT_GRAD);
    check_matches_cairo_preview("rgb8-odd", p, 276, 212, 4);
    MockGpu mg = { 0 };
    SbThumbOps ops = { .ctx = &mg, .upload = mock_upload, .release = mock_release, .wake = mock_wake };
    SbThumbCache *tc = sb_thumb_create(&ops, true, SB_THUMB_MAX_BYTES);
    CHECK(tc && handle_is(resolve_preview(tc, p, 276, 212, 1.0f), 1027, 771) && mg.last_w < 300u && mg.last_h < 200u);
    (void)sb_thumb_evict(tc, (const uint8_t *)p, strlen(p));
    write_png_pat(p, 3840, 2160, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_PAT_SOLID);
    CHECK(handle_is(resolve_preview(tc, p, 385, 192, 1.0f), 1536, 864) && mg.last_w == 305u && mg.last_h == 172u);
    CHECK(handle_is(resolve_preview(tc, p, 385, 192, 2.0f), 1536, 864) && mg.last_w == 610u && mg.last_h == 344u);
    sb_thumb_destroy(tc);

    // 2. 16-bit RGB, gray 8/4-bit, gray+alpha, and interlaced fallback.
    static const struct { const char *tag; int d, ct, tol; } cases[] = {
        { "rgb16", 16, PNG_COLOR_TYPE_RGB, 3 }, { "gray8", 8, PNG_COLOR_TYPE_GRAY, 3 },
        { "gray4", 4, PNG_COLOR_TYPE_GRAY, 3 }, { "ga8", 8, PNG_COLOR_TYPE_GRAY_ALPHA, 3 },
    };
    for (size_t i = 0; i < 4; i++) {
        write_png_pat(p, 640, 640, cases[i].d, cases[i].ct, PNG_INTERLACE_NONE, PNG_PAT_GRAD);
        check_matches_cairo_preview(cases[i].tag, p, 180, 180, cases[i].tol);
    }
    write_png_pat(p, 640, 640, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_ADAM7, PNG_PAT_GRAD);
    buf = slurp_file(p, &blen);
    CHECK(sb_png_decode_streamed(buf, blen, 640, 640, 4) == NULL);
    free(buf);
    check_matches_cairo_preview("adam7", p, 180, 180, 0);

    // 3. RGBA transparent-edge premultiplied averaging and palette + tRNS (no fringe/bleed).
    write_png_pat(p, 640, 640, 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE, PNG_PAT_FRINGE);
    uint8_t *px = sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p, strlen(p), 180, 180, 16, 1.0f, &ow, &oh);
    const uint8_t *mid = px ? px + (80u * 160u + 80u) * 4u : NULL;
    CHECK(px && ow == 160 && oh == 160 && mid[0] >= 253u && mid[1] >= 253u && mid[2] >= 253u && abs((int)mid[3] - 128) <= 2);
    free(px);

    write_png_pat(p, 640, 640, 8, PNG_COLOR_TYPE_PALETTE, PNG_INTERLACE_NONE, PNG_PAT_PAL_TRNS);
    px = sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p, strlen(p), 180, 180, 16, 1.0f, &ow, &oh);
    CHECK(px && ow == 160 && oh == 160);
    const uint8_t *pl = px + (80u * 160u + 40u) * 4u, *pr = px + (80u * 160u + 120u) * 4u;
    CHECK(pl[0] == 0u && abs((int)pl[1] - 200) <= 2 && pl[2] == 0u && abs((int)pl[3] - 128) <= 2);
    CHECK(abs((int)pr[0] - 240) <= 2 && abs((int)pr[1] - 80) <= 2 && abs((int)pr[2] - 40) <= 2 && abs((int)pr[3] - 128) <= 2);
    free(px);

    // 4. MINI cover-crop on wide 1600x600 keeps only the center 600x600 green band.
    write_png_pat(p, 1600, 600, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_PAT_STRIPES);
    px = sb_image_decode_thumb_rgba(SWITCHBLADE_THUMB_MINI, (const uint8_t *)p, strlen(p), 64, 64, 0, 1.0f, &ow, &oh);
    CHECK(px && ow == 64 && oh == 64);
    for (uint32_t x = 12; x <= 52; x += 20) {
        const uint8_t *c = px + (32u * 64u + x) * 4u;
        CHECK(c[0] <= 2u && c[1] >= 253u && c[2] <= 2u && c[3] == 255u);
    }
    free(px);
    unlink(p); unlink(p_bad);
}

int main(void) {
    char tmpl[] = "/tmp/sb-img-test-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL);
    test_malloc_tune();
    test_decode_and_guards(dir);
    test_cache_lru_and_async(dir);
    test_preview_sizing(dir);
    test_png_stream(dir);
    test_jpeg_preview(dir);
#ifdef SB_TEST_WGPU
    test_wgpu_render(dir);
#endif
    CHECK(rmdir(dir) == 0);
    printf("image_linux_test: ok\n");
    return 0;
}
