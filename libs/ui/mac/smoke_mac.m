// A headless end-to-end judge of the Mac host (libs/ui/mac/smoke_mac.m), linked against
// shell_mac.m and metal_mac.m and run by libs/ui/mac_smoke_tests.blood:
//   smoke_mac --metal-startup (UI_METAL_TEST: compiled library, live reload and staging growth)
//   smoke_mac --headless-render out.png --frames 180
//   smoke_mac --headless-render out.png --large-glyphs (per-glyph ink and bounded cache pressure)
// It drives every blood_ui_* entry the way WindowShell does: the generic input script through
// blood_ui_poll, a registered family and a font file, an uploaded, replaced and released RGBA
// image, a full-screen toggle, a hotkey registered, replaced and dropped (the headless script fires
// the one left once), animated strokes, quads and text runs at 120 Hz through
// blood_ui_present_frame, then blood_ui_close (which writes the PNG). Native glass knobs are set, and
// five external texture slots are bound: uploaded BGRA pixels, an id<MTLTexture>, an IOSurface, a
// CVPixelBuffer, and one cleared again, beside a lit glass quad and a QUAD_FROST overlay over fine
// stripes. It reads the PNG back and exits 0 only when the image, the text, the strokes, each
// external slot's colour, the glass rim and the blur all landed in it. A second host checks text in
// motion: a shifted run moves by whole and by fractional pixels (TextRun.shift, TextRun.loose).
#if !__has_feature(objc_arc)
#error "libs/ui/mac requires -fobjc-arc"
#endif
#import <Foundation/Foundation.h>
#import <AppKit/NSAccessibilityElement.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "ui_abi.h"
#ifdef UI_METAL_TEST
#include "shaders_msl.h"
#endif

static uint64_t smoke_present_basic(
    uint64_t host,
    const QuadInst *quads, uint64_t quad_count,
    const TextRun *runs, uint64_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint64_t stroke_count,
    const ImageInst *images, uint64_t image_count,
    uint64_t flags, uint64_t sidebar_w_milli
) {
    return blood_ui_present_frame(
        host, quads, quad_count, NULL, 0, NULL, 0,
        runs, run_count, text_bytes, text_len,
        strokes, stroke_count, images, image_count, NULL, 0,
        flags, sidebar_w_milli
    );
}

#define W_PT 480u
#define H_PT 320u

static QuadInst quad(float x, float y, float w, float h, float r, float g, float b) {
    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ x, y, w, h };
    q.radii = (blood_f16x4){ 8, 8, 8, 8 };
    q.fill = (blood_f16x4){ (_Float16)r, (_Float16)g, (_Float16)b, 1 };
    return q;
}

static TextRun run(float x, float y, float w, float h, uint32_t off, uint32_t len, uint16_t size_pt, uint8_t face) {
    TextRun t;
    memset(&t, 0, sizeof(t));
    t.rect = (blood_f32x4){ x, y, w, h };
    t.byte_off = off;
    t.byte_len = len;
    t.size_milli = (uint16_t)(size_pt * 16u);
    t.face = face;
    t.rgba[0] = 255; t.rgba[1] = 255; t.rgba[2] = 255; t.rgba[3] = 255;
    return t;
}

// A pulse window [s0, s1] sliding along a Bezier wire, and an arc turned by angle.
static StrokeInst wire(float s0, float s1) {
    StrokeInst s;
    memset(&s, 0, sizeof(s));
    s.ctrl = (blood_f32x4){ 24, 300, 200, 230 };
    s.end_w = (blood_f32x4){ 456, 300, 3, 450 };
    s.arc = (blood_f16x4){ (_Float16)s0, (_Float16)s1, 16, 0 };
    s.ink = (blood_f16x4){ 0.8f, 0.5f, 0.05f, 1 };
    s.meta = (blood_u32x4){ 0xFFFFFFFFu, 255, 1, 1 };
    return s;
}

static StrokeInst arc(float a0) {
    StrokeInst s;
    memset(&s, 0, sizeof(s));
    s.ctrl = (blood_f32x4){ 400, 180, a0, a0 + 2.0f };
    s.end_w = (blood_f32x4){ 30, 0, 3, 60 };
    s.arc = (blood_f16x4){ 0, 1, 0, 0 };
    s.ink = (blood_f16x4){ 0.8f, 0.5f, 0.05f, 1 };
    s.meta = (blood_u32x4){ 0xFFFFFFFFu, 255, 1, 2 };
    return s;
}

// A lit glass surface (QUAD_GLASS): a faint fill, a white rim, glow and sheen.
static QuadInst glass(float x, float y, float w, float h) {
    QuadInst q = quad(x, y, w, h, 0.03f, 0.03f, 0.04f);
    q.kind = 2u;
    q.fill = (blood_f16x4){ 0.02f, 0.02f, 0.03f, 0.6f };
    q.border = (blood_f16x4){ 1, 14, 0.08f, 0 };
    q.second_ink = (blood_f16x4){ 0.3f, 0.3f, 0.3f, 0.3f };
    q.shadow = (blood_f16x4){ 0.6f, 0.5f, 0.03f, 0 };
    return q;
}

// An external slot's image box.
static ImageInst ext_tile(uint32_t slot, float x) {
    ImageInst t;
    memset(&t, 0, sizeof(t));
    t.rect = (blood_f32x4){ x, 180, 32, 32 };
    t.uv = (blood_f32x4){ 0, 0, 1, 1 };
    t.tint = (blood_f16x4){ 1, 1, 1, 1 };
    t.image = UI_IMAGE_EXTERNAL | slot;
    return t;
}

// 8x8 BGRA texels of one colour into an IOSurface (or the one under a CVPixelBuffer).
static void fill_surface(IOSurfaceRef surf, uint8_t b, uint8_t g, uint8_t r) {
    IOSurfaceLock(surf, 0, NULL);
    uint8_t *base = IOSurfaceGetBaseAddress(surf);
    size_t row = IOSurfaceGetBytesPerRow(surf);
    for (size_t y = 0; y < 8; y++) for (size_t x = 0; x < 8; x++) {
        uint8_t *c = base + y * row + x * 4;
        c[0] = b; c[1] = g; c[2] = r; c[3] = 255;
    }
    IOSurfaceUnlock(surf, 0, NULL);
}

// Binds four slots by every route (pixels red, a Metal texture green, an IOSurface blue, a
// CVPixelBuffer yellow), binds and clears a fifth, and refuses the bad calls; 1 when all of it went right.
static bool bind_externals(uint64_t host) {
    static uint8_t red[8 * 40];
    for (uint32_t y = 0; y < 8; y++) for (uint32_t x = 0; x < 8; x++) {
        uint8_t *c = red + y * 40 + x * 4;
        c[0] = 0; c[1] = 0; c[2] = 255; c[3] = 255;
    }
    bool ok = blood_ui_upload_external_pixels(host, 1, red, sizeof(red), 8, 8, 40, PixelOrder_Bgra8) == 1;

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB width:8 height:8 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> green = [dev newTextureWithDescriptor:td];
    static uint8_t gpx[8 * 8 * 4];
    for (uint32_t i = 0; i < 64; i++) { gpx[i * 4] = 0; gpx[i * 4 + 1] = 255; gpx[i * 4 + 2] = 0; gpx[i * 4 + 3] = 255; }
    [green replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:gpx bytesPerRow:32];
    ok = ok && green && blood_mac_set_external_texture(host, 2, ExternalSource_MetalTexture, (uint64_t)(uintptr_t)(__bridge void *)green, 0) == 1;

    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @8, (id)kIOSurfaceHeight: @8, (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @((uint32_t)kCVPixelFormatType_32BGRA),
    };
    IOSurfaceRef blue = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (blue) fill_surface(blue, 255, 0, 0);
    ok = ok && blue && blood_mac_set_external_texture(host, 3, ExternalSource_Surface, (uint64_t)(uintptr_t)blue, 0) == 1;
    if (blue) CFRelease(blue);

    CVPixelBufferRef yellow = NULL;
    NSDictionary *pb_attrs = @{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{} };
    CVPixelBufferCreate(NULL, 8, 8, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)pb_attrs, &yellow);
    IOSurfaceRef ysurf = yellow ? CVPixelBufferGetIOSurface(yellow) : NULL;
    if (ysurf) {
        CFRetain(ysurf);
        fill_surface(ysurf, 0, 255, 255);
    }
    ok = ok && yellow && blood_mac_set_external_texture(host, 4, ExternalSource_PixelBuffer, (uint64_t)(uintptr_t)yellow, 0) == 1;
    if (yellow) CVPixelBufferRelease(yellow);
    // Releasing the CVPixelBuffer right after bind must leave its IOSurface marked in-use so a
    // CVPixelBufferPool cannot recycle it while the slot or an in-flight command buffer samples it.
    ok = ok && ysurf && IOSurfaceIsInUse(ysurf);
    if (ysurf) CFRelease(ysurf);

    // Clearing a bound CVPixelBuffer slot before any frame samples it must release the owner and
    // decrement the IOSurface use-count back to idle.
    CVPixelBufferRef temp_pb = NULL;
    CVPixelBufferCreate(NULL, 8, 8, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)pb_attrs, &temp_pb);
    IOSurfaceRef tsurf = temp_pb ? CVPixelBufferGetIOSurface(temp_pb) : NULL;
    if (tsurf) CFRetain(tsurf);
    ok = ok && temp_pb && blood_mac_set_external_texture(host, 6, ExternalSource_PixelBuffer, (uint64_t)(uintptr_t)temp_pb, 0) == 1;
    if (temp_pb) CVPixelBufferRelease(temp_pb);
    ok = ok && tsurf && IOSurfaceIsInUse(tsurf);
    ok = ok && blood_ui_clear_external_texture(host, 6) == 1;
    ok = ok && tsurf && !IOSurfaceIsInUse(tsurf);
    if (tsurf) CFRelease(tsurf);

    ok = ok && blood_ui_upload_external_pixels(host, 5, red, sizeof(red), 8, 8, 40, PixelOrder_Bgra8) == 1;
    ok = ok && blood_ui_clear_external_texture(host, 5) == 1 && blood_ui_clear_external_texture(host, 5) == 0;

    NSString *not_texture = @"not a texture";
    ok = ok && blood_mac_set_external_texture(host, 6, ExternalSource_MetalTexture, (uint64_t)(uintptr_t)(__bridge void *)not_texture, 0) == 0;
    ok = ok && blood_mac_set_external_texture(host, 0, ExternalSource_MetalTexture, (uint64_t)(uintptr_t)(__bridge void *)green, 0) == 0;
    ok = ok && blood_ui_upload_external_pixels(host, UI_MAX_EXTERNAL + 1, red, sizeof(red), 8, 8, 40, PixelOrder_Rgba8) == 0;
    ok = ok && blood_ui_upload_external_pixels(host, 7, red, 16, 8, 8, 40, PixelOrder_Rgba8) == 0;
    ok = ok && blood_ui_upload_external_pixels(host, 7, red, sizeof(red), 8, 8, 40, 9) == 0;
    // Overflowing row_bytes ((h - 1) * row_bytes wraps 2^64 into <= sizeof(red)) must be rejected.
    uint64_t wrap_stride = (UINT64_MAX / 7u) + 8u;
    ok = ok && blood_ui_upload_external_pixels(host, 7, red, sizeof(red), 8, 8, wrap_stride, PixelOrder_Rgba8) == 0;
    ok = ok && blood_ui_upload_external_pixels(host, 7, red, UINT64_MAX, 8, 8, (1uLL << 28) + 4u, PixelOrder_Rgba8) == 0;
    ok = ok && blood_ui_upload_external_pixels(host, 7, red, sizeof(red), 8, 8, 28, PixelOrder_Rgba8) == 0;
    return ok;
}

// Pixel (x, y) of the PNG, as straight 8-bit RGBA in the image's own space.
typedef struct { uint8_t *px; size_t w, h; } Png;

static bool load_png(const char *path, Png *out) {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    CGImageSourceRef src = url ? CGImageSourceCreateWithURL(url, NULL) : NULL;
    CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
    bool ok = false;
    if (img) {
        out->w = CGImageGetWidth(img);
        out->h = CGImageGetHeight(img);
        out->px = calloc(out->w * out->h, 4);
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef ctx = out->px ? CGBitmapContextCreate(out->px, out->w, out->h, 8, out->w * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast) : NULL;
        if (ctx) {
            CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)out->w, (CGFloat)out->h), img);
            CGContextRelease(ctx);
            ok = true;
        } else {
            free(out->px);
            out->px = NULL;
            out->w = 0;
            out->h = 0;
        }
        CGColorSpaceRelease(cs);
        CGImageRelease(img);
    }
    if (src) CFRelease(src);
    if (url) CFRelease(url);
    return ok;
}

// How many pixels of the point rect (x, y, w, h) at 2x have channel `hi` (0 r, 1 g, 2 b; 3 r and g)
// above 150 and the rest under 90.
static size_t tinted(const Png *p, float x, float y, float w, float h, int hi) {
    size_t n = 0;
    for (size_t py = (size_t)(y * 2); py < (size_t)((y + h) * 2) && py < p->h; py++) {
        for (size_t px = (size_t)(x * 2); px < (size_t)((x + w) * 2) && px < p->w; px++) {
            const uint8_t *c = p->px + (py * p->w + px) * 4;
            bool r = c[0] > 150, g = c[1] > 150, b = c[2] > 150;
            bool r0 = c[0] < 90, g0 = c[1] < 90, b0 = c[2] < 90;
            if ((hi == 0 && r && g0 && b0) || (hi == 1 && g && r0 && b0) || (hi == 2 && b && r0 && g0) || (hi == 3 && r && g && b0)) n++;
        }
    }
    return n;
}

// The spread (max - min) of the red channel along row y from x0 to x1, in points at 2x.
static int spread(const Png *p, float y, float x0, float x1) {
    int lo = 255, hi = 0;
    size_t py = (size_t)(y * 2);
    for (size_t px = (size_t)(x0 * 2); px < (size_t)(x1 * 2) && px < p->w && py < p->h; px++) {
        int v = p->px[(py * p->w + px) * 4];
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    return hi - lo;
}

// How many pixels of the point rect (x, y, w, h) are lit (any channel above 40), at 2x.
static size_t lit(const Png *p, float x, float y, float w, float h) {
    size_t n = 0;
    for (size_t py = (size_t)(y * 2); py < (size_t)((y + h) * 2) && py < p->h; py++) {
        for (size_t px = (size_t)(x * 2); px < (size_t)((x + w) * 2) && px < p->w; px++) {
            const uint8_t *c = p->px + (py * p->w + px) * 4;
            if (c[0] > 40 || c[1] > 40 || c[2] > 40) n++;
        }
    }
    return n;
}

#ifdef UI_METAL_TEST
extern uint64_t ui_metal_test_device_id(UiMetal *);
extern uint64_t ui_metal_test_glyph_uploads(UiMetal *);
extern uint32_t ui_metal_test_large_glyph_count(UiMetal *);
extern uint64_t ui_metal_test_instance_grows(UiMetal *);
extern bool ui_metal_test_app_icon(void);
extern bool ui_shell_test_frost(void);
extern bool ui_shell_test_panel_level_behavior(void);
extern bool ui_shell_test_mouse_moved_routing(void);
extern bool ui_metal_test_used_metallib(UiMetal *);
extern uint32_t ui_metal_test_pipeline_count(UiMetal *);
extern bool ui_metal_test_has_glyph_pipeline(UiMetal *, bool reel_blur);
extern uint64_t ui_metal_test_frame_builds(UiMetal *);
extern uint64_t ui_metal_test_label_builds(UiMetal *);
extern uint64_t ui_metal_test_label_trunc_builds(UiMetal *);
extern uint64_t ui_metal_test_raster_grows(UiMetal *);
extern bool ui_metal_test_cached_frame_probe(UiMetal *, double *out_trunc_w);
extern uint32_t ui_metal_test_size_milli(float size_pt);
extern bool ui_metal_test_tabular_colon(UiMetal *m, float size_pt, float *colon_center, float *zero_center);

static void signal_reload(void *ctx) {
    dispatch_semaphore_signal((__bridge dispatch_semaphore_t)ctx);
}

// One solid patch and a dark horizontal ramp. Constant columns of the ramp
// need dither, while a constant background must have exactly one colour.
static bool verify_shader_startup(void) {
    UiMetal *m = ui_metal_create(NULL, 64, 32, 1, true);
    if (!m) return false;
    QuadInst q[] = {quad(0, 0, 32, 32, 0.01, 0.01, 0.01), quad(32, 0, 32, 32, 0.01, 0.01, 0.01)};
    q[1].kind = 5;
    q[1].second_ink = (blood_f16x4){0.05, 0.05, 0.05, 1};
    uint8_t before[32][64][4] = {0}, after[32][64][4] = {0};
    bool ok = ui_metal_test_device_id(m) == MTLCreateSystemDefaultDevice().registryID &&
        ui_metal_test_used_metallib(m) && ui_metal_test_instance_grows(m) == 0 &&
        ui_metal_render(m, q, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false, 0) > 0 &&
        ui_metal_read_pixels(m, &before[0][0][0], sizeof(before)) == sizeof(before) &&
        ui_metal_test_pipeline_count(m) == 1;
    int lo = 255, hi = 0;
    for (int y = 4; y < 28; y++) {
        for (int x = 4; x < 28; x++) ok = ok && before[y][x][0] == before[16][16][0];
        int b = before[y][42][0];
        if (b < lo) lo = b;
        if (b > hi) hi = b;
    }
    ok = ok && before[16][16][0] > 12 && hi > lo && before[16][58][0] > hi;

    // A valid MSL library missing an unused stage must not replace the working set.
    char diag[512];
    NSString *bad = [NSString stringWithFormat:@"#define fs_blur missing_blur\n%s", ui_shaders_msl];
    ok = ok && !ui_metal_reload_shaders_from_source(m, bad.UTF8String, strlen(bad.UTF8String), diag, sizeof(diag)) &&
        strstr(diag, "entrypoint") && ui_metal_test_pipeline_count(m) == 1;

    // Replaying the last submission with the source-compiled shader must match
    // the embedded library. Then an actual edit must change the replay.
    ok = ok && ui_metal_reload_shaders_from_source(m, ui_shaders_msl, sizeof(ui_shaders_msl) - 1, diag, sizeof(diag)) &&
        ui_metal_test_pipeline_count(m) == 10 &&
        ui_metal_read_pixels(m, &after[0][0][0], sizeof(after)) == sizeof(after) &&
        memcmp(before, after, sizeof(before)) == 0;
    NSString *green = [NSString stringWithFormat:@"#define quad_fs old_quad_fs\n%s\n#undef quad_fs\n"
        "fragment QuadFOut quad_fs(QuadVOut in [[stage_in]]) { return quad_over(float4(0, 1, 0, 1)); }\n",
        ui_shaders_msl];
    __attribute__((objc_precise_lifetime)) dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    ui_metal_set_shader_ready_cb(m, signal_reload, (__bridge void *)ready);
    ok = ok && ui_metal_reload_shaders_async(m, (const uint8_t *)green.UTF8String, strlen(green.UTF8String)) &&
        dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0 &&
        ((ui_metal_shader_reload_status(m, NULL, 0) >> 32) & 15u) == 2 &&
        ui_metal_read_pixels(m, &after[0][0][0], sizeof(after)) == sizeof(after) &&
        after[16][16][1] == 255 && after[16][16][0] == 0;
    ui_metal_set_shader_ready_cb(m, NULL, NULL);
    ui_metal_destroy(m);
    return ok;
}

// Ordinary text, stationary drums, sub-LSB drums and whitespace-only drums stay on the plain
// glyph pipeline; the 17-tap blur pipeline is compiled only when a moving drum glyph emits.
static bool verify_glyph_blur_specialization(void) {
    UiMetal *m = ui_metal_create(NULL, 120, 48, 2.0f, true);
    if (!m) return false;
    static const uint8_t text[] = "0123   ";
    uint8_t still[96][240][4] = {0}, blurred[96][240][4] = {0}, reloaded[96][240][4] = {0};

    TextRun plain = run(8, 8, 100, 32, 0, 4, 20, 0);
    bool ok = ui_metal_render(m, NULL, 0, &plain, 1, text, sizeof(text) - 1, NULL, 0, NULL, 0, false, 0) > 0 &&
              ui_metal_test_has_glyph_pipeline(m, false) &&
              !ui_metal_test_has_glyph_pipeline(m, true) &&
              ui_metal_test_pipeline_count(m) == 2;

    // Stationary drum (fade_y == 0), sub-LSB drum (rounds to 0 at 2x), and whitespace-only drum.
    TextRun drum = plain;
    drum.clip = drum.rect;
    drum.align = 4u;
    drum.fade_y = 0.0f;
    ok = ok && ui_metal_render(m, NULL, 0, &drum, 1, text, sizeof(text) - 1, NULL, 0, NULL, 0, false, 0) > 0 &&
         ui_metal_read_pixels(m, &still[0][0][0], sizeof(still)) == sizeof(still) &&
         !ui_metal_test_has_glyph_pipeline(m, true);

    drum.fade_y = 0.0005f;
    ok = ok && ui_metal_render(m, NULL, 0, &drum, 1, text, sizeof(text) - 1, NULL, 0, NULL, 0, false, 0) > 0 &&
         !ui_metal_test_has_glyph_pipeline(m, true);

    TextRun spaces = drum;
    spaces.byte_off = 4;
    spaces.byte_len = 3;
    spaces.fade_y = 2.0f;
    ok = ok && ui_metal_render(m, NULL, 0, &spaces, 1, text, sizeof(text) - 1, NULL, 0, NULL, 0, false, 0) > 0 &&
         !ui_metal_test_has_glyph_pipeline(m, true);

    // Moving drum glyph lazily compiles the blur pipeline and visibly differs from still.
    drum.fade_y = 2.0f;
    ok = ok && ui_metal_render(m, NULL, 0, &drum, 1, text, sizeof(text) - 1, NULL, 0, NULL, 0, false, 0) > 0 &&
         ui_metal_test_has_glyph_pipeline(m, true) &&
         ui_metal_test_pipeline_count(m) == 3 &&
         ui_metal_read_pixels(m, &blurred[0][0][0], sizeof(blurred)) == sizeof(blurred) &&
         memcmp(still, blurred, sizeof(still)) != 0;

    // Live reload from source preserves both pipelines and matches the blurred replay.
    char diag[512];
    ok = ok && ui_metal_reload_shaders_from_source(m, ui_shaders_msl, sizeof(ui_shaders_msl) - 1, diag, sizeof(diag)) &&
         ui_metal_test_has_glyph_pipeline(m, false) &&
         ui_metal_test_has_glyph_pipeline(m, true) &&
         ui_metal_read_pixels(m, &reloaded[0][0][0], sizeof(reloaded)) == sizeof(reloaded) &&
         memcmp(blurred, reloaded, sizeof(blurred)) == 0;

    // Reloading a custom shader without glyph_fs_plain falls back cleanly to glyph_fs.
    NSString *custom = [NSString stringWithFormat:@"#define glyph_fs_plain hidden_glyph_fs_plain\n%s\n",
        ui_shaders_msl];
    ok = ok && ui_metal_reload_shaders_from_source(m, custom.UTF8String, strlen(custom.UTF8String), diag, sizeof(diag)) &&
         ui_metal_test_has_glyph_pipeline(m, false) &&
         ui_metal_test_has_glyph_pipeline(m, true);

    ui_metal_destroy(m);
    return ok;
}

// Flat inset scroll-edge frost bands (h <= 28, radius == 0) share a hard AABB clip edge with
// scrolled content. The boundary physical pixel row must keep full 1.0 coverage across integer
// and fractional scales without leaking sharp ink, while preserving the soft fade and rounded
// frost overlays.
static bool verify_inset_frost_seam(void) {
    static const float scales[] = { 1.0f, 1.25f, 1.33f, 1.5f, 1.75f, 2.0f, 3.0f };
    static const float tops[] = { 24.0f, 25.0f };
    static const uint8_t label[] = "MMMM";
    const uint32_t W = 120, H = 120;
    for (size_t si = 0; si < sizeof(scales) / sizeof(scales[0]); si++) {
        float sc = scales[si];
        uint32_t pw = (uint32_t)llround((double)W * (double)sc);
        uint32_t ph = (uint32_t)llround((double)H * (double)sc);
        size_t bytes = (size_t)pw * ph * 4u;
        uint8_t *px = calloc(bytes, 1u);
        UiMetal *m = ui_metal_create(NULL, W, H, sc, true);
        if (!px || !m) { free(px); if (m) ui_metal_destroy(m); return false; }

        for (size_t ti = 0; ti < sizeof(tops) / sizeof(tops[0]); ti++) {
            float top_y = tops[ti];
            float bot_y = 90.0f + (float)ti;
            QuadInst bg = quad(0, 0, (float)W, (float)H, 0.01f, 0.01f, 0.01f);
            bg.radii = (blood_f16x4){ 0, 0, 0, 0 };

            // Upward inset band (22 pt) over a bright quad and text clipped flush to top_y.
            QuadInst bar_up = quad(24, top_y - 10, 32, 40, 1.0f, 1.0f, 1.0f);
            bar_up.radii = (blood_f16x4){ 0, 0, 0, 0 };
            bar_up.clip = (blood_f32x4){ 24, top_y, 32, 40 };
            QuadInst frost_up = quad(2, top_y, 116, 22, 0, 0, 0);
            frost_up.radii = (blood_f16x4){ 0, 0, 0, 0 };
            frost_up.fill = (blood_f16x4){ 0, 0, 0, 0 };
            frost_up.flags = 4u | 16u | 512u;
            frost_up.border = (blood_f16x4){ 0, 0, 0, 1 };

            // Downward inset band (20 pt) over a bright quad clipped flush to bot_y.
            QuadInst bar_dn = quad(24, bot_y - 30, 72, 40, 1.0f, 1.0f, 1.0f);
            bar_dn.radii = (blood_f16x4){ 0, 0, 0, 0 };
            bar_dn.clip = (blood_f32x4){ 24, bot_y - 30, 72, 30 };
            QuadInst frost_dn = quad(2, bot_y - 20, 116, 20, 0, 0, 0);
            frost_dn.radii = (blood_f16x4){ 0, 0, 0, 0 };
            frost_dn.fill = (blood_f16x4){ 0, 0, 0, 0 };
            frost_dn.flags = 4u | 16u | 256u;
            frost_dn.border = (blood_f16x4){ 0, 0, 0, 1 };

            QuadInst qs[5] = { bg, bar_up, bar_dn, frost_up, frost_dn };
            TextRun tr = run(60, top_y - 8, 44, 24, 0, 4, 18, 0);
            tr.clip = (blood_f32x4){ 60, top_y, 44, 30 };
            tr.rgba[0] = 255; tr.rgba[1] = 255; tr.rgba[2] = 255; tr.rgba[3] = 255;

            if (ui_metal_render(m, qs, 5, &tr, 1, label, 4, NULL, 0, NULL, 0, false, 0) == 0 ||
                ui_metal_read_pixels(m, px, bytes) != bytes) {
                free(px); ui_metal_destroy(m); return false;
            }
            int bg_g = px[((size_t)(10.0f * sc) * pw + (size_t)(10.0f * sc)) * 4u + 1u];
            uint32_t x0 = (uint32_t)ceilf(28.0f * sc), x1 = (uint32_t)floorf(94.0f * sc);
            // Check every row across the top seam (1 pt above to 1.5 pt inside, where veil == 1)
            // and across the bottom seam (1.5 pt inside to 1 pt below, where veil == 1).
            for (uint32_t py = 0; py < ph; py++) {
                float y_pt = ((float)py + 0.5f) * ((float)H / (float)ph);
                bool in_top_seam = (y_pt >= top_y - 1.5f && y_pt <= top_y + 1.8f);
                bool in_bot_seam = (y_pt >= bot_y - 1.8f && y_pt <= bot_y + 1.5f);
                if (!in_top_seam && !in_bot_seam) continue;
                for (uint32_t x = x0; x < x1; x++) {
                    int g = px[((size_t)py * pw + x) * 4u + 1u];
                    if (abs(g - bg_g) > 1) {
                        fprintf(stderr, "frost_seam: bleed sc=%.2f top=%.1f py=%u x=%u g=%d bg=%d\n",
                                sc, top_y, py, x, g, bg_g);
                        free(px); ui_metal_destroy(m); return false;
                    }
                }
            }
            // Soft fade stays intact: mid-band is between bg and the bright unblurred end.
            uint32_t xm = (uint32_t)floorf(40.0f * sc);
            int up_mid = px[((size_t)floorf((top_y + 11.0f) * sc) * pw + xm) * 4u + 1u];
            int up_end = px[((size_t)floorf((top_y + 21.0f) * sc) * pw + xm) * 4u + 1u];
            int dn_mid = px[((size_t)floorf((bot_y - 10.0f) * sc) * pw + xm) * 4u + 1u];
            int dn_end = px[((size_t)floorf((bot_y - 19.0f) * sc) * pw + xm) * 4u + 1u];
            if (!(up_mid > bg_g + 10 && up_mid < up_end && up_end > 200 &&
                  dn_mid > bg_g + 10 && dn_mid < dn_end && dn_end > 200)) {
                fprintf(stderr, "frost_seam: fade sc=%.2f bg=%d up=%d/%d dn=%d/%d\n",
                        sc, bg_g, up_mid, up_end, dn_mid, dn_end);
                free(px); ui_metal_destroy(m); return false;
            }
        }

        // Rounded frost overlay keeps its rounded corner un-frosted, and a rounded inset band
        // retains its original antialiased edge coverage.
        if (sc == 2.0f) {
            QuadInst bg = quad(0, 0, (float)W, (float)H, 0.01f, 0.01f, 0.01f);
            bg.radii = (blood_f16x4){ 0, 0, 0, 0 };
            QuadInst dot = quad(20, 60, 4, 4, 1.0f, 1.0f, 1.0f);
            dot.radii = (blood_f16x4){ 0, 0, 0, 0 };
            QuadInst rpanel = quad(20, 60, 80, 40, 0, 0, 0);
            rpanel.radii = (blood_f16x4){ 16, 16, 16, 16 };
            rpanel.fill = (blood_f16x4){ 0, 0, 0, 0 };
            rpanel.flags = 1u | 4u | 16u;
            rpanel.border = (blood_f16x4){ 0, 0, 0, 1 };
            QuadInst bar = quad(24, 14, 32, 40, 1.0f, 1.0f, 1.0f);
            bar.radii = (blood_f16x4){ 0, 0, 0, 0 };
            bar.clip = (blood_f32x4){ 24, 24, 32, 40 };
            QuadInst rband = quad(2, 24, 116, 22, 0, 0, 0);
            rband.radii = (blood_f16x4){ 10, 10, 10, 10 };
            rband.fill = (blood_f16x4){ 0, 0, 0, 0 };
            rband.flags = 4u | 16u | 512u;
            rband.border = (blood_f16x4){ 0, 0, 0, 1 };
            QuadInst rqs[5] = { bg, dot, bar, rpanel, rband };
            if (ui_metal_render(m, rqs, 5, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false, 0) == 0 ||
                ui_metal_read_pixels(m, px, bytes) != bytes) {
                free(px); ui_metal_destroy(m); return false;
            }
            int bg_g = px[(20u * pw + 20u) * 4u + 1u];
            int corner_g = px[(122u * pw + 42u) * 4u + 1u];
            int rband_edge_g = px[(48u * pw + 80u) * 4u + 1u];
            if (!(corner_g > 200 && rband_edge_g > bg_g + 40)) {
                fprintf(stderr, "frost_seam: rounded bg=%d corner=%d edge=%d\n", bg_g, corner_g, rband_edge_g);
                free(px); ui_metal_destroy(m); return false;
            }
        }
        free(px);
        ui_metal_destroy(m);
    }
    return true;
}

static QuadInst make_scroll_frost(float x, float y, float w, float h, bool up) {
    QuadInst q = quad(x, y, w, h, 0, 0, 0);
    q.radii = (blood_f16x4){ 0, 0, 0, 0 };
    q.fill = (blood_f16x4){ 0, 0, 0, 0 };
    q.flags = 4u | 16u | (up ? 512u : 256u);
    q.border = (blood_f16x4){ 0, 0, 0, 1 };
    return q;
}

static int max_px_diff(const uint8_t *a, const uint8_t *b, uint32_t pw,
                       uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1,
                       uint32_t *wx, uint32_t *wy, int *wc) {
    int best = 0;
    for (uint32_t y = y0; y < y1; y++) {
        for (uint32_t x = x0; x < x1; x++) {
            size_t off = ((size_t)y * pw + x) * 4u;
            for (int c = 0; c < 4; c++) {
                int d = abs((int)a[off + (size_t)c] - (int)b[off + (size_t)c]);
                if (d > best) { best = d; *wx = x; *wy = y; *wc = c; }
            }
        }
    }
    return best;
}

// Raising QUAD_GLASS Edge Glow (border.z) and Edge Width (border.y) must not smear the
// bright left-gutter glow across scroll-edge frost bands (top/bottom chrome or inset),
// and must not cut a dark notch into the panel's real edge glow at the sides or top/bottom.
static bool verify_frost_edge_glow(void) {
    const uint32_t W = 320, H = 260;
    const float sc = 2.0f;
    const uint32_t pw = W * 2u, ph = H * 2u;
    const size_t bytes = (size_t)pw * ph * 4u;
    uint8_t *ref = calloc(bytes, 1u);
    uint8_t *got = calloc(bytes, 1u);
    UiMetal *m = ui_metal_create(NULL, W, H, sc, true);
    if (!ref || !got || !m) {
        free(ref); free(got);
        if (m) ui_metal_destroy(m);
        return false;
    }

    typedef struct {
        const char *name;
        float glow, spread, wash, corner;
        bool backed, light, subpane, opaque_cover;
        int center_tol, veil_tol, edge_tol;
        double mean_tol;
    } Case;
    static const Case cases[] = {
        { "mist_translucent", 0.074f,  8.5f, 0.0f,   0.0f,  false, false, false, false, 2, 1, 2, 0.6 },
        { "mist_backed",      0.074f,  8.5f, 0.0f,   0.0f,  true,  false, false, false, 2, 1, 2, 0.6 },
        { "wide_translucent", 0.20f,  28.0f, 0.0f,   0.0f,  false, false, false, false, 3, 1, 2, 0.6 },
        { "wide_backed_wash", 0.20f,  28.0f, 0.012f, 0.27f, true,  false, false, false, 2, 1, 2, 0.6 },
        { "light_wide",       0.12f,  28.0f, 0.005f, 0.15f, true,  true,  false, false, 1, 1, 2, 0.75 },
        { "subpane_fallback", 0.12f,  20.0f, 0.0f,   0.0f,  true,  false, true,  false, 3, 3, 3, 2.5 },
        { "opaque_cover",     0.20f,  28.0f, 0.0f,   0.0f,  true,  false, false, true,  1, 1, 1, 0.5 },
        { "zero_glow",        0.0f,    8.5f, 0.0f,   0.0f,  true,  false, false, false, 2, 2, 2, 0.8 },
    };

    bool ok = true;
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        const Case *tc = &cases[ci];
        QuadInst qs[8];
        uint32_t nb = 0;
        if (tc->backed) {
            float bv = tc->light ? 0.72f : 0.013f;
            QuadInst back = quad(0, 0, (float)W, (float)H, bv, bv, tc->light ? 0.75f : bv);
            back.flags = 2u;
            back.radii = (blood_f16x4){ 22, 22, 22, 22 };
            qs[nb++] = back;
        }
        QuadInst panel = quad(0, 0, (float)W, (float)H, 0, 0, 0);
        panel.kind = 2u;
        panel.flags = 1u | 2u;
        panel.radii = (blood_f16x4){ 22, 22, 22, 22 };
        panel.fill = tc->light
            ? (blood_f16x4){ 0.45f, 0.45f, 0.47f, 0.55f }
            : (blood_f16x4){ 0.0016f, 0.0016f, 0.0016f, 0.36f };
        panel.border = (blood_f16x4){ 1.0f, (_Float16)tc->spread, (_Float16)tc->glow, 0.0f };
        panel.second_ink = tc->corner > 0.0f
            ? (blood_f16x4){ 0.06f, 0.05f, 0.04f, 0.06f }
            : (blood_f16x4){ 0.06f, 0.06f, 0.06f, 0.06f };
        panel.shadow = (blood_f16x4){ (_Float16)(tc->corner > 0.0f ? 0.6f : 0.0f),
                                      (_Float16)tc->corner, (_Float16)tc->wash, 0.0f };
        qs[nb++] = panel;
        if (tc->subpane) {
            QuadInst tint = quad(0, 0, (float)W, (float)H, 0, 0, 0);
            tint.radii = (blood_f16x4){ 0, 0, 0, 0 };
            tint.fill = (blood_f16x4){ 0.002f, 0.004f, 0.006f, 0.06f };
            qs[nb++] = tint;
        }
        if (tc->opaque_cover) {
            QuadInst cov = quad(0, 0, (float)W, (float)H, 0.04f, 0.04f, 0.05f);
            cov.radii = (blood_f16x4){ 0, 0, 0, 0 };
            qs[nb++] = cov;
        }

        if (ui_metal_render(m, qs, nb, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false, 0) == 0 ||
            ui_metal_read_pixels(m, ref, bytes) != bytes) {
            ok = false; break;
        }
        // Sanity check: when glow is active and uncovered, the 7 pt gutter is visibly brighter than center.
        if (tc->glow > 0.0f && !tc->opaque_cover) {
            int g_edge = ref[((size_t)(135u * 2u) * pw + 14u) * 4u + 2u];
            int g_mid  = ref[((size_t)(135u * 2u) * pw + W) * 4u + 2u];
            if (g_edge <= g_mid + (tc->light ? 1 : 4)) {
                fprintf(stderr, "frost_edge_glow[%s]: expected edge > mid (%d vs %d)\n", tc->name, g_edge, g_mid);
                ok = false; break;
            }
        }

        uint32_t nf = nb;
        qs[nf++] = make_scroll_frost(2, 2, (float)W - 4, 68, true);           // top chrome
        qs[nf++] = make_scroll_frost(2, 100, (float)W - 4, 22, true);         // top inset
        qs[nf++] = make_scroll_frost(2, 150, (float)W - 4, 20, false);        // bottom inset
        qs[nf++] = make_scroll_frost(2, (float)H - 58, (float)W - 4, 38, false); // bottom chrome
        if (ui_metal_render(m, qs, nf, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false, 0) == 0 ||
            ui_metal_read_pixels(m, got, bytes) != bytes) {
            ok = false; break;
        }

        uint32_t wx = 0, wy = 0;
        int wc = 0;
        uint32_t cx0 = (W / 2u - 20u) * 2u, cx1 = (W / 2u + 20u) * 2u;
        // Center column across the entire height (covers all four bands, outer seams, and top/bottom glow).
        // Per-pixel tolerance allows scroll_filter smoothing of quad_fs's ign_dither where 0 < veil < 1;
        // the 80-pixel row-mean check catches even a 1-LSB uniform horizontal band.
        int cd = max_px_diff(got, ref, pw, cx0, cx1, 4u, ph - 4u, &wx, &wy, &wc);
        if (cd > tc->center_tol) {
            size_t off = ((size_t)wy * pw + wx) * 4u;
            fprintf(stderr, "frost_edge_glow[%s]: center diff=%d (tol=%d) at (%u,%u) ch=%d got=%u ref=%u\n",
                    tc->name, cd, tc->center_tol, wx, wy, wc, got[off + (size_t)wc], ref[off + (size_t)wc]);
            ok = false;
        }
        double worst_mean = 0.0;
        uint32_t worst_my = 0;
        for (uint32_t y = 4u; y < ph - 4u; y++) {
            for (int c = 0; c < 4; c++) {
                long sum = 0;
                for (uint32_t x = cx0; x < cx1; x++) {
                    size_t off = ((size_t)y * pw + x) * 4u + (size_t)c;
                    sum += (long)got[off] - (long)ref[off];
                }
                double md = fabs((double)sum / (double)(cx1 - cx0));
                if (md > worst_mean) { worst_mean = md; worst_my = y; }
            }
        }
        if (worst_mean > tc->mean_tol) {
            fprintf(stderr, "frost_edge_glow[%s]: center row-mean diff=%.2f (tol=%.2f) at py=%u\n",
                    tc->name, worst_mean, tc->mean_tol, worst_my);
            ok = false;
        }
        // Full-veil rows of all four bands: exact center match and unbroken left/right edge glow.
        static const uint32_t y_ranges[4][2] = { { 12, 36 }, { 101, 106 }, { 165, 169 }, { 228, 236 } };
        for (int ri = 0; ri < 4; ri++) {
            uint32_t y0 = y_ranges[ri][0] * 2u, y1 = y_ranges[ri][1] * 2u;
            int vd = max_px_diff(got, ref, pw, cx0, cx1, y0, y1, &wx, &wy, &wc);
            if (vd > tc->veil_tol) {
                fprintf(stderr, "frost_edge_glow[%s]: veil band %d diff=%d (tol=%d) at (%u,%u)\n",
                        tc->name, ri, vd, tc->veil_tol, wx, wy);
                ok = false;
            }
            int ld = max_px_diff(got, ref, pw, 8u, 48u, y0, y1, &wx, &wy, &wc);
            int rd = max_px_diff(got, ref, pw, pw - 48u, pw - 8u, y0, y1, &wx, &wy, &wc);
            int ed = ld > rd ? ld : rd;
            if (ed > tc->edge_tol) {
                fprintf(stderr, "frost_edge_glow[%s]: edge band %d diff=%d (tol=%d) ld=%d rd=%d\n",
                        tc->name, ri, ed, tc->edge_tol, ld, rd);
                ok = false;
            }
        }
    }

    // Right-hand split pane (gutter in panel center, right edge inside panel glow) and ink fade check.
    if (ok) {
        QuadInst panel = quad(0, 0, (float)W, (float)H, 0, 0, 0);
        panel.kind = 2u;
        panel.flags = 1u | 2u;
        panel.radii = (blood_f16x4){ 22, 22, 22, 22 };
        panel.fill = (blood_f16x4){ 0.0016f, 0.0016f, 0.0016f, 0.36f };
        panel.border = (blood_f16x4){ 1.0f, 28.0f, 0.20f, 0.0f };
        panel.second_ink = (blood_f16x4){ 0.06f, 0.06f, 0.06f, 0.06f };
        QuadInst split_band = make_scroll_frost(140, (float)H - 58, (float)W - 142, 38, false);
        QuadInst sq[2] = { panel, split_band };
        uint32_t wx = 0, wy = 0; int wc = 0;
        if (ui_metal_render(m, &panel, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false, 0) == 0 ||
            ui_metal_read_pixels(m, ref, bytes) != bytes ||
            ui_metal_render(m, sq, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false, 0) == 0 ||
            ui_metal_read_pixels(m, got, bytes) != bytes) {
            ok = false;
        } else {
            int rd = max_px_diff(got, ref, pw, pw - 48u, pw - 8u, 228u * 2u, 236u * 2u, &wx, &wy, &wc);
            if (rd > 2) {
                fprintf(stderr, "frost_edge_glow[split_right]: diff=%d at (%u,%u)\n", rd, wx, wy);
                ok = false;
            }
        }
        // Bright row ink inside the bottom chrome band still dissolves into the panel glass.
        QuadInst bar = quad(120, (float)H - 58, 80, 30, 1.0f, 1.0f, 1.0f);
        bar.radii = (blood_f16x4){ 0, 0, 0, 0 };
        QuadInst bot = make_scroll_frost(2, (float)H - 58, (float)W - 4, 38, false);
        QuadInst iq[3] = { panel, bar, bot };
        if (ok && (ui_metal_render(m, iq, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, false, 0) == 0 ||
                   ui_metal_read_pixels(m, got, bytes) != bytes)) {
            ok = false;
        } else if (ok) {
            int fade_d = max_px_diff(got, ref, pw, 140u * 2u, 180u * 2u, 231u * 2u, 233u * 2u, &wx, &wy, &wc);
            int top_g = got[((size_t)(204u * 2u) * pw + 160u * 2u) * 4u + 1u];
            if (fade_d > 1 || top_g < 200) {
                fprintf(stderr, "frost_edge_glow[ink_fade]: fade_d=%d top_g=%d\n", fade_d, top_g);
                ok = false;
            }
        }
    }

    free(ref);
    free(got);
    ui_metal_destroy(m);
    return ok;
}

// The same text bytes can be lent at a new address, overwritten in place,
// truncated to a new width or drawn with a different binding of the same face.
static bool label_pixels(UiMetal *m, const TextRun *t, const uint8_t *text, uint8_t *pixels, size_t bytes) {
    return ui_metal_render(m, NULL, 0, t, 1, text, t->byte_len, NULL, 0, NULL, 0, false, 0) > 0 &&
           ui_metal_read_pixels(m, pixels, bytes) == bytes;
}

typedef struct FontRaceArg {
    UiMetal *m;
    uint32_t kind;
    bool ok;
} FontRaceArg;

static void *font_race_worker(void *raw) {
    FontRaceArg *arg = (FontRaceArg *)raw;
    const uint8_t sample[] = "WWWiii Café 0123", mono[] = "Menlo", next[] = "Avenir Next";
    const uint64_t stops[5] = { 0, 3, 6, 12, sizeof(sample) - 1 };
    bool ok = true;
    @autoreleasepool {
        for (uint32_t it = 0; it < 320 && ok; it++) {
            float pt = 9.0f + (float)(it % 300) * 0.125f;
            uint32_t face = (it & 1u) ? 16u : 0u;
            if (arg->kind == 0) {
                const uint8_t *spec = (it & 1u) ? mono : next;
                uint64_t slen = (it & 1u) ? (sizeof(mono) - 1) : (sizeof(next) - 1);
                ok = ui_metal_register_face(arg->m, 16, spec, slen, it & 3u);
            } else if (arg->kind == 1) {
                float w = ui_metal_measure_text(arg->m, sample, sizeof(sample) - 1, pt, face, NULL, 0);
                ok = isfinite(w) && w > 4.0f;
            } else if (arg->kind == 2) {
                float fm[4] = { 0 };
                ok = ui_metal_font_metrics(arg->m, pt, face, fm) &&
                     isfinite(fm[0]) && fm[0] > 0.0f && isfinite(fm[1]) && fm[1] > 0.0f;
            } else {
                float xs[5] = { 0 };
                ok = ui_metal_field_offsets(arg->m, sample, sizeof(sample) - 1, pt, face, stops, 5, xs, 5) == 5 &&
                     isfinite(xs[4]) && xs[4] > xs[0];
            }
        }
    }
    arg->ok = ok;
    return NULL;
}

static bool verify_font_concurrency(void) {
    UiMetal *m = ui_metal_create(NULL, 64, 32, 1, true);
    if (!m) return false;
    const uint8_t mono[] = "Menlo";
    if (!ui_metal_register_face(m, 16, mono, sizeof(mono) - 1, 0)) {
        ui_metal_destroy(m);
        return false;
    }
    pthread_t th[4];
    FontRaceArg args[4];
    for (uint32_t i = 0; i < 4; i++) {
        args[i] = (FontRaceArg){ .m = m, .kind = i, .ok = false };
        if (pthread_create(&th[i], NULL, font_race_worker, &args[i]) != 0) {
            for (uint32_t j = 0; j < i; j++) pthread_join(th[j], NULL);
            ui_metal_destroy(m);
            return false;
        }
    }
    bool ok = true;
    for (uint32_t i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        ok = ok && args[i].ok;
    }
    ui_metal_destroy(m);
    return ok;
}

static bool verify_label_changes(void) {
    UiMetal *m = ui_metal_create(NULL, 240, 48, 1, true);
    if (!m) return false;
    const uint8_t original[] = "WWWiii Café", mono[] = "Menlo", next[] = "Avenir Next";
    uint8_t buffer[sizeof(original)], before[240 * 48 * 4], after[sizeof(before)];
    memcpy(buffer, original, sizeof(original));
    TextRun t = run(8, 4, 224, 40, 0, sizeof(buffer) - 1, 22, 16);
    bool ok = ui_metal_register_face(m, 16, mono, sizeof(mono) - 1, 0) &&
              label_pixels(m, &t, buffer, before, sizeof(before));
    memcpy(buffer, "iii", 3);
    ok = ok && label_pixels(m, &t, buffer, after, sizeof(after)) && memcmp(before, after, sizeof(before)) != 0;
    t.rect[2] = 56;
    ok = ok && label_pixels(m, &t, original, after, sizeof(after)) && memcmp(before, after, sizeof(before)) != 0;
    t.rect[2] = 224;
    ok = ok && label_pixels(m, &t, original, after, sizeof(after)) && memcmp(before, after, sizeof(before)) == 0;
    ok = ok && ui_metal_register_face(m, 16, next, sizeof(next) - 1, 0) &&
         label_pixels(m, &t, original, after, sizeof(after)) && memcmp(before, after, sizeof(before)) != 0;
    ok = ok && ui_metal_register_face(m, 16, mono, sizeof(mono) - 1, 0) &&
         label_pixels(m, &t, original, after, sizeof(after)) && memcmp(before, after, sizeof(before)) == 0;
    // Horizontally scrolled field run (shift.x < 0 with non-empty clip) must NOT pre-truncate to rect.w
    // before shifting; scrolling identical prefixes with different tails ("...WWWW" vs "...iiii") must render
    // distinct tail pixels inside the clipped viewport.
    const uint8_t tail_w[] = "0123456789WWWW", tail_i[] = "0123456789iiii";
    TextRun st_run = run(8, 4, 56, 40, 0, sizeof(tail_w) - 1, 22, 16);
    st_run.clip = (blood_f32x4){ 8, 4, 56, 40 };
    st_run.shift = (blood_f32x2){ -132.0f, 0.0f };
    ok = ok && label_pixels(m, &st_run, tail_w, before, sizeof(before)) &&
         label_pixels(m, &st_run, tail_i, after, sizeof(after)) &&
         memcmp(before, after, sizeof(before)) != 0;
    ui_metal_destroy(m);
    return ok;
}

static bool verify_exact_size(void) {
    return ui_metal_test_size_milli(20.3f) == 325u &&
           ui_metal_test_size_milli(13.0f) == 208u &&
           ui_metal_test_size_milli(0.01f) == 1u &&
           ui_metal_test_size_milli(4095.9375f) == 65535u &&
           ui_metal_test_size_milli(NAN) == 0u &&
           ui_metal_test_size_milli(-1.0f) == 0u;
}

static bool verify_tabular_colon(void) {
    UiMetal *m = ui_metal_create(NULL, 64, 64, 1, true);
    if (!m) return false;
    float colon = 0, zero = 0;
    bool ok = ui_metal_test_tabular_colon(m, 32.0f, &colon, &zero);
    ui_metal_destroy(m);
    return ok && fabsf(colon - zero) <= 0.5f;
}

// 64-line multiline text drawn twice: the second frame rebuilds no CTFrame even after the
// caller's lent buffer is scrubbed and freed. A larger glyph grows the persistent raster
// scratch once and never again for repeated frames.
static bool verify_text_caches(void) {
    UiMetal *m = ui_metal_create(NULL, 240, 2000, 1, true);
    if (!m) return false;
    char lines[144];
    memcpy(lines, "iiiiiiiiiiiiiiii\n", 17);
    for (uint32_t i = 0; i < 63; i++) {
        lines[17 + 2 * i] = 'H';
        lines[17 + 2 * i + 1] = i == 62 ? ' ' : '\n';
    }
    size_t text_n = 17 + 63 * 2;
    size_t px_n = 240u * 2000u * 4u;
    char *caller_buf = malloc(text_n);
    uint8_t *px_before = malloc(px_n);
    uint8_t *px_after = malloc(px_n);
    if (!caller_buf || !px_before || !px_after) {
        free(caller_buf); free(px_before); free(px_after);
        ui_metal_destroy(m);
        return false;
    }
    memcpy(caller_buf, lines, text_n);
    TextRun block = run(4, 4, 220, 1980, 0, (uint32_t)text_n, 10, 0);
    double trunc_before = 0.0, trunc_after = 0.0;
    bool ok = ui_metal_render(m, NULL, 0, &block, 1, (const uint8_t *)caller_buf, text_n, NULL, 0, NULL, 0, false, 0) > 0 &&
              ui_metal_read_pixels(m, px_before, px_n) == px_n &&
              ui_metal_test_cached_frame_probe(m, &trunc_before);
    uint64_t built1 = ui_metal_test_frame_builds(m);
    // Scrub and free the caller buffer immediately after presentation returns.
    memset(caller_buf, 'W', text_n);
    free(caller_buf);
    ok = ok && built1 >= 1 &&
         ui_metal_test_cached_frame_probe(m, &trunc_after) &&
         trunc_before == trunc_after &&
         ui_metal_render(m, NULL, 0, &block, 1, (const uint8_t *)lines, text_n, NULL, 0, NULL, 0, false, 0) > 0 &&
         ui_metal_test_frame_builds(m) == built1 &&
         ui_metal_read_pixels(m, px_after, px_n) == px_n &&
         memcmp(px_before, px_after, px_n) == 0;
    free(px_before);
    free(px_after);
    uint64_t raster1 = ui_metal_test_raster_grows(m);
    ok = ok && raster1 >= 1 && ui_metal_render(m, NULL, 0, &block, 1, (const uint8_t *)lines, sizeof(lines), NULL, 0, NULL, 0, false, 0) > 0 &&
         ui_metal_test_raster_grows(m) == raster1;
    static const uint8_t big[] = "W";
    TextRun large = run(4, 4, 220, 120, 0, 1, 96, 0);
    ok = ok && ui_metal_render(m, NULL, 0, &large, 1, big, 1, NULL, 0, NULL, 0, false, 0) > 0;
    uint64_t raster2 = ui_metal_test_raster_grows(m);
    ok = ok && ui_metal_render(m, NULL, 0, &large, 1, big, 1, NULL, 0, NULL, 0, false, 0) > 0 &&
         ui_metal_test_raster_grows(m) == raster2;
    ui_metal_destroy(m);
    return ok;
}

// A static 300-byte label truncated to its box shapes once: the second frame builds neither its
// CTLine nor its ellipsis cut, and draws the same pixels. A new width cuts again exactly once.
static bool verify_label_cache(void) {
    UiMetal *m = ui_metal_create(NULL, 240, 48, 1, true);
    if (!m) return false;
    uint8_t text[300];
    for (size_t i = 0; i < sizeof(text); i++) text[i] = (uint8_t)(i % 7 == 6 ? ' ' : 'a' + (i % 23));
    uint8_t before[240 * 48 * 4], after[sizeof(before)];
    // 30 pt tall at 16 pt stays a single-line label (the CTFrame path starts above 2.2x size).
    TextRun t = run(8, 4, 200, 30, 0, sizeof(text), 16, 0);
    bool ok = label_pixels(m, &t, text, before, sizeof(before));
    uint64_t lines = ui_metal_test_label_builds(m), cuts = ui_metal_test_label_trunc_builds(m);
    ok = ok && lines == 1 && cuts == 1 &&
         label_pixels(m, &t, text, after, sizeof(after)) && memcmp(before, after, sizeof(before)) == 0 &&
         ui_metal_test_label_builds(m) == lines && ui_metal_test_label_trunc_builds(m) == cuts;
    t.rect[2] = 120;
    ok = ok && label_pixels(m, &t, text, after, sizeof(after)) && memcmp(before, after, sizeof(before)) != 0 &&
         label_pixels(m, &t, text, after, sizeof(after)) &&
         ui_metal_test_label_builds(m) == lines && ui_metal_test_label_trunc_builds(m) == cuts + 1;
    ui_metal_destroy(m);
    return ok;
}

// A 100-line paragraph draws every line: ink lands well past where a 64-line cap stopped.
static bool verify_long_paragraph(void) {
    enum { PW = 120, PH = 1600 };
    UiMetal *m = ui_metal_create(NULL, PW, PH, 1, true);
    if (!m) return false;
    uint8_t text[199];
    for (size_t i = 0; i < sizeof(text); i++) text[i] = (uint8_t)((i % 2) ? '\n' : 'H');
    size_t n = (size_t)PW * PH * 4u;
    uint8_t *px = malloc(n);
    TextRun t = run(4, 4, 100, 1590, 0, sizeof(text), 10, 0);
    bool ok = px && ui_metal_render(m, NULL, 0, &t, 1, text, sizeof(text), NULL, 0, NULL, 0, false, 0) > 0 &&
              ui_metal_read_pixels(m, px, n) == n;
    size_t inked = 0;
    if (ok) {
        const uint8_t *bg = px + ((size_t)(PH - 2) * PW + (PW - 2)) * 4u;
        for (size_t y = 900; y < 1300; y++) {
            for (size_t x = 0; x < PW; x++) {
                const uint8_t *q = px + (y * PW + x) * 4u;
                if (abs(q[0] - bg[0]) + abs(q[1] - bg[1]) + abs(q[2] - bg[2]) > 60) inked++;
            }
        }
    }
    free(px);
    ui_metal_destroy(m);
    return ok && inked > 50;
}

// Seed the first shelf, then force both atlases and the upload buffers to grow.
// The first tiles must survive the blit, and new UVs must match a warm redraw.
static bool verify_atlas_growth(void) {
    enum { W = 256, H = 128, N = 24 };
    UiMetal *m = ui_metal_create(NULL, W, H, 1, true);
    if (!m) return false;
    const uint8_t text[] = "switchblade.markABCDEFGHIJKLMNOPQRSTUVWXYZ";
    IconRun icons[N] = {0};
    TextRun runs[N];
    for (int i = 0; i < N; i++) {
        float side = i ? 128 - i : 48;
        icons[i].rect = (blood_f32x4){i ? 128 : 0, 0, side, side};
        icons[i].kind = UI_ICON_SYMBOL;
        icons[i].byte_len = 16;
        icons[i].rgba[0] = icons[i].rgba[3] = 255;
        runs[i] = i ? run(128, 0, 4096, H, 16, 26, 64 + i, 0) : run(0, 56, 120, 64, 16, 3, 36, 0);
    }
    uint8_t frames[3][H][W][4];
    bool ok = ui_metal_render_frame(m, NULL, 0, NULL, 0, icons, 1, runs, 1, text, sizeof(text) - 1,
                                    NULL, 0, NULL, 0, NULL, 0, false, 0, UI_METAL_PREWARM) &&
              ui_metal_test_pipeline_count(m) == 1 && ui_metal_test_glyph_uploads(m) > 0;
    uint64_t primed = ui_metal_test_glyph_uploads(m);
    for (int f = 0; ok && f < 3; f++) {
        uint32_t n = f ? N : 1;
        ok = ui_metal_render_frame(m, NULL, 0, NULL, 0, icons, n, runs, n, text, sizeof(text) - 1,
                                   NULL, 0, NULL, 0, NULL, 0, false, 0, UI_METAL_OFFSCREEN) &&
             (f || ui_metal_test_glyph_uploads(m) == primed) &&
             ui_metal_read_pixels(m, &frames[f][0][0][0], sizeof(frames[f])) == sizeof(frames[f]);
    }
    ui_metal_destroy(m);
    if (!ok || memcmp(frames[1], frames[2], sizeof(frames[1]))) return false;
    unsigned symbol = 0, glyphs = 0;
    for (int y = 0; y < H; y++) {
        if (memcmp(frames[0][y], frames[1][y], 120 * 4)) return false;
        for (int x = 0; x < 120; x++) {
            if (y < 52) symbol += frames[0][y][x][3] > 128;
            else glyphs += frames[0][y][x][3] > 128;
        }
    }
    return symbol > 50 && glyphs > 50;
}

// Mark the start and end of a glyph stream that must grow while shaping. A
// final overlay stroke and quad expose truncation after the old static limits.
static bool verify_instance_growth(void) {
    enum { NQ = 20000, NS = 5000, NR = 66 };
    UiMetal *m = ui_metal_create(NULL, 200, 100, 1, true);
    QuadInst *qs = calloc(NQ, sizeof(*qs));
    StrokeInst *ss = calloc(NS, sizeof(*ss));
    bool ok = m && qs && ss;
    for (unsigned i = 0; ok && i < NQ; i++) {
        qs[i].rect = (blood_f32x4){i % 200, i / 200, 1, 1};
        qs[i].fill = (blood_f16x4){1, 0, 0, 1};
    }
    for (unsigned i = 0; ok && i < NS; i++) {
        ss[i].ctrl = (blood_f32x4){120, 8, 124, 8};
        ss[i].end_w = (blood_f32x4){128, 8, 1, 8};
        ss[i].arc = (blood_f16x4){0, 1, 0, 0};
        ss[i].ink = (blood_f16x4){0, 1, 0, 1};
        ss[i].meta = (blood_u32x4){UINT32_MAX, 255, 0, 1};
    }
    if (ok) {
        qs[NQ - 1].flags = 4;
        qs[NQ - 1].fill = (blood_f16x4){0, 0, 1, 1};
        ss[NS - 1].meta[2] = 4;
        ss[NS - 1].ctrl = (blood_f32x4){4, 8, 16, 8};
        ss[NS - 1].end_w = (blood_f32x4){28, 8, 2, 24};
    }
    uint8_t text[512];
    memset(text, 'H', sizeof(text));
    TextRun runs[NR];
    runs[0] = run(4, 20, 32, 20, 0, 1, 16, 0);
    for (unsigned i = 1; i < NR - 1; i++)
        runs[i] = run(64, 16 + (i % 7) * 10, 4096, 10, 0, sizeof(text), 7, 0);
    runs[NR - 1] = run(4, 56, 32, 20, 0, 1, 16, 0);
    runs[NR - 1].align = 0x80;
    uint64_t grows = 0;
    for (unsigned i = 0; ok && i < 6; i++) {
        ok = ui_metal_render(m, qs, NQ, runs, NR, text, sizeof(text), ss, NS, NULL, 0, false, 0) > 0;
        if (i == 2) grows = ui_metal_test_instance_grows(m);
    }
    uint8_t px[100][200][4];
    ok = ok && ui_metal_dropped_frames(m) == 0 && ui_metal_dropped_quads(m) == 0 &&
        ui_metal_test_pipeline_count(m) == 3 && grows > 0 && grows == ui_metal_test_instance_grows(m) &&
        ui_metal_read_pixels(m, &px[0][0][0], sizeof(px)) == sizeof(px) &&
        px[99][199][0] == 255 && px[8][16][1] > 240;
    unsigned front = 0, back = 0;
    for (int y = 20; ok && y < 40; y++) for (int x = 4; x < 36; x++) {
        front += px[y][x][1] > 128;
        back += px[y + 36][x][1] > 128;
    }
    free(qs);
    free(ss);
    ui_metal_destroy(m);
    return ok && front > 10 && front == back;
}
#endif

static bool glyph_frame(UiMetal *m, const TextRun *runs, uint32_t n, const uint8_t *text, size_t len, const char *png, Png *p) {
    ui_metal_render(m, NULL, 0, runs, n, text, len, NULL, 0, NULL, 0, false, 0);
    return ui_metal_save_png(m, png) && load_png(png, p);
}

// SF substitutes a higher colon between figures. A separate clock cell must put the
// same ink there, even though its string has no surrounding digits for Core Text.
static bool verify_tabular_colon_pixels(const char *png, uint16_t pt, uint8_t face) {
    UiMetal *m = ui_metal_create(NULL, 128, 56, 2, true);
    if (!m) return false;
    const uint8_t time[] = "0:0";
    float h = pt + 8;
    TextRun t = run(0, 0, 128, h, 0, 3, pt, face);
    t.align = 1; // Both strings put the colon in the middle.
    Png clock = {0}, cell = {0};
    bool ok = glyph_frame(m, &t, 1, time, 3, png, &clock);
    t.byte_len = 1;
    ok = ok && glyph_frame(m, &t, 1, time + 1, 1, png, &cell) &&
         clock.w == cell.w && clock.h == cell.h && clock.w == 256;
    size_t ink = 0;
    for (size_t y = 0; ok && y < clock.h; y++) {
        for (size_t x = 128 - pt / 6; x < 128u + pt / 6; x++) {
            size_t a = 4 * (y * clock.w + x) + 3;
            if (clock.px[a]) ink++;
            if (clock.px[a] != cell.px[a]) ok = false;
        }
    }
    if (!ok || !ink) fprintf(stderr, "tabular colon differs at %u pt (face %u)\n", pt, face);
    free(clock.px);
    free(cell.px);
    ui_metal_destroy(m);
    return ok && ink > 0;
}

// Each letter owns a cell: total ink alone would miss holes in a title. A tiny fallback box
// cannot satisfy these thresholds. Small-text pixels must also survive the first big upload.
static bool verify_large_glyphs(const char *png) {
    const uint8_t text[] = "How(jQ|)work";
    bool ok = true;
    for (uint32_t si = 0; si < 3; si++) {
        uint16_t size = (uint16_t[]){76, 200, 512}[si];
        uint32_t cell = size + 48, row = size + 96;
        UiMetal *m = ui_metal_create(NULL, cell * 4, row * 3 + 40, 2, true);
        if (!m) return false;
        TextRun runs[13];
        runs[0] = run(8.125f, 0, 300, 36, 0, sizeof(text) - 1, 16, 0);
        Png small = {0}, big = {0}, shifted = {0};
        bool drawn = glyph_frame(m, runs, 1, text, sizeof(text) - 1, png, &small);
        for (uint32_t i = 0; i < 12; i++) {
            runs[i + 1] = run((i % 4) * cell + 16, 40 + (i / 4) * row, cell - 32, row, i, 1, size, 0);
            if (i & 1) runs[i + 1].align = 0x80; // Exercise the overlay glyph draw as well.
        }
        drawn = glyph_frame(m, runs, 13, text, sizeof(text) - 1, png, &big) && drawn;
        bool ink = drawn;
        if (drawn) {
            for (uint32_t i = 0; i < 12; i++) {
                size_t pixels = lit(&big, (i % 4) * cell, 40 + (i / 4) * row, cell, row);
                if (pixels < (size_t)size * 4) {
                    fprintf(stderr, "large glyph %c at %u pt: only %zu ink pixels\n", text[i], size, pixels);
                    ink = false;
                }
            }
            ink = ink && memcmp(small.px, big.px, small.w * 80 * 4) == 0;
        }
#ifdef UI_METAL_TEST
        uint64_t uploads = ui_metal_test_glyph_uploads(m);
        uint32_t textures = ui_metal_test_large_glyph_count(m);
#endif
        // All these sizes exceed 128 pixels/em. A quarter-pixel move must hit the same bin and
        // still draw at the same integer origin, not add a quarter-pixel twice.
        for (uint32_t i = 1; i < 13; i++) runs[i].rect[0] += 0.125f;
        bool stable = glyph_frame(m, runs, 13, text, sizeof(text) - 1, png, &shifted);
        stable = stable && drawn && big.w == shifted.w && big.h == shifted.h &&
                 memcmp(big.px, shifted.px, big.w * big.h * 4) == 0;
#ifdef UI_METAL_TEST
        stable = stable && uploads == ui_metal_test_glyph_uploads(m) &&
                 textures == ui_metal_test_large_glyph_count(m);
#endif
        printf("large_glyphs: size=%u scale=2 every_glyph=%s small_pixels=%s single_bin=%s\n",
               size, ink ? "ok" : "FAILED", drawn && memcmp(small.px, big.px, small.w * 80 * 4) == 0 ? "ok" : "FAILED", stable ? "ok" : "FAILED");
        ok = ok && ink && stable;
        free(small.px); free(big.px); free(shifted.px);
        ui_metal_destroy(m);
    }

    // More distinct large glyphs than fit, all requested in one frame. The tail must draw a
    // visible box and repeating this overfull frame must neither rebuild nor upload again.
    UiMetal *m = ui_metal_create(NULL, 400, 500, 2, true);
    if (!m) return false;
    TextRun pressure[140];
    for (uint32_t i = 0; i < 140; i++) pressure[i] = run(0, 0, 400, 500, 0, 1, (uint16_t)(200 + i), 0);
    Png first = {0}, again = {0}, box = {0};
    const uint8_t q[] = "Q";
    bool stable = glyph_frame(m, pressure, 140, q, 1, png, &first);
#ifdef UI_METAL_TEST
    uint64_t uploads = ui_metal_test_glyph_uploads(m);
    stable = stable && ui_metal_test_large_glyph_count(m) == 128;
#endif
    for (uint32_t frame = 0; frame < 5; frame++) {
        free(again.px); again = (Png){0};
        bool rendered = glyph_frame(m, pressure, 140, q, 1, png, &again);
        stable = stable && rendered && first.w == again.w && first.h == again.h &&
                 memcmp(first.px, again.px, first.w * first.h * 4) == 0;
#ifdef UI_METAL_TEST
        stable = stable && uploads == ui_metal_test_glyph_uploads(m);
#endif
    }
    bool fallback = glyph_frame(m, &pressure[139], 1, q, 1, png, &box);
    size_t pixels = fallback ? lit(&box, 0, 0, 400, 500) : 0;
    fallback = fallback && pixels > 40 && pixels < 384;
    printf("large_glyphs: pressure=%s fallback=%s ink=%zu\n", stable ? "ok" : "FAILED", fallback ? "ok" : "FAILED", pixels);
    ok = ok && stable && fallback;
    free(first.px); free(again.px); free(box.px);
    ui_metal_destroy(m);

    // A raster taller than the supported path still produces a box, never an empty cache entry.
    // A narrow clip avoids allocating a giant target; width <= 20 disables line truncation.
    m = ui_metal_create(NULL, 80, 2400, 2, true);
    if (!m) return false;
    TextRun huge = run(8, 0, 20, 2400, 0, 1, 2000, 0);
    Png oversized = {0};
    bool visible = glyph_frame(m, &huge, 1, (const uint8_t *)"|", 1, png, &oversized);
    pixels = visible ? lit(&oversized, 0, 0, 80, 2400) : 0;
    visible = visible && pixels > 40 && pixels < 384;
    printf("large_glyphs: oversized=%s ink=%zu\n", visible ? "ok" : "FAILED", pixels);
    free(oversized.px);
    ui_metal_destroy(m);
    return ok && visible;
}

typedef struct {
    uint32_t calls;
    bool     args_ok;
} PostPassProbe;

static void smoke_post_pass(
    void *ctx,
    void *mtl_device,
    void *mtl_cmd_buf,
    void *mtl_target_tex,
    uint32_t w_pt,
    uint32_t h_pt,
    float scale
) {
    PostPassProbe *p = (PostPassProbe *)ctx;
    if (!p) return;
    p->calls++;
    if (!mtl_device || !mtl_cmd_buf || !mtl_target_tex || w_pt != W_PT || h_pt != H_PT || fabsf(scale - 2.0f) > 0.01f) {
        p->args_ok = false;
        return;
    }
    id<MTLDevice> dev = (__bridge id<MTLDevice>)mtl_device;
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)mtl_cmd_buf;
    id<MTLTexture> tex = (__bridge id<MTLTexture>)mtl_target_tex;
    // Blit a 32x32 px magenta patch at (800, 520) px = (400, 260) pt @ 2x onto the target texture.
    uint8_t patch[32 * 32 * 4];
    for (size_t i = 0; i < 32 * 32; i++) {
        patch[i * 4 + 0] = 240; // B
        patch[i * 4 + 1] = 20;  // G
        patch[i * 4 + 2] = 240; // R
        patch[i * 4 + 3] = 255; // A
    }
    id<MTLBuffer> stage = [dev newBufferWithBytes:patch length:sizeof(patch) options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (stage && blit && tex.width >= 832 && tex.height >= 552) {
        [blit copyFromBuffer:stage
                sourceOffset:0
           sourceBytesPerRow:32 * 4
         sourceBytesPerImage:sizeof(patch)
                  sourceSize:MTLSizeMake(32, 32, 1)
                   toTexture:tex
            destinationSlice:0
            destinationLevel:0
           destinationOrigin:MTLOriginMake(800, 520, 0)];
    }
    [blit endEncoding];
}

typedef struct {
    uint64_t host;
    uint32_t calls;
    uint32_t max_depth;
    uint32_t cur_depth;
    bool     guard_ok;
    int32_t  last_a;
    int32_t  last_b;
} LiveResizeProbe;

static uint64_t smoke_on_live_resize(uint64_t target_host, const HostEvent *ev, uint64_t raw) {
    LiveResizeProbe *p = (LiveResizeProbe *)(uintptr_t)raw;
    if (!p || !ev) return 0u;
    p->calls++;
    p->cur_depth++;
    if (p->cur_depth > p->max_depth) p->max_depth = p->cur_depth;
    if (target_host != p->host || ev->kind != 2u) p->guard_ok = false;
    p->last_a = ev->a;
    p->last_b = ev->b;

    // Re-entrant poll / poll_live inside a live-resize callback must short-circuit to 0;
    // a nested EV_RESIZE post must queue for the next turn rather than re-entering synchronously.
    HostEvent nested[2];
    if (blood_ui_poll(target_host, 0, nested, 2) != 0u) p->guard_ok = false;
    if (blood_ui_poll_live(target_host, 0, nested, 2, smoke_on_live_resize, raw) != 0u) p->guard_ok = false;
    if (p->calls == 1u) {
        if (blood_ui_post_event(target_host, 2u, 0, 260 * 16, 150 * 16) != 1u) p->guard_ok = false;
        if (p->calls != 1u) p->guard_ok = false;
    }

    float w_pt = (float)ev->a / 16.0f;
    float h_pt = (float)ev->b / 16.0f;
    QuadInst qs[2];
    qs[0] = quad(0, 0, w_pt, h_pt, 0.01f, 0.01f, 0.01f);
    qs[0].radii = (blood_f16x4){ 0, 0, 0, 0 };
    // Capsule pill (80x28, r=14) with QUAD_SQUIRCLE (bit 0): sdf_rrect must render a true circular
    // capsule rather than a squared-off p=4.4 box.
    qs[1] = quad(20.0f, 20.0f, 80.0f, 28.0f, 0.1f, 0.9f, 0.3f);
    qs[1].flags = 1u;
    qs[1].radii = (blood_f16x4){ 14, 14, 14, 14 };
    smoke_present_basic(target_host, qs, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, 2u | UI_PRESENT_OFFSCREEN, 0);

    p->cur_depth--;
    return 1u;
}

typedef struct {
    uint64_t host;
    bool     ok;
} PosterArg;

static void smoke_close_in_post_pass(
    void *ctx, void *mtl_device, void *mtl_cmd_buf, void *mtl_target_tex,
    uint32_t w_pt, uint32_t h_pt, float scale
) {
    (void)mtl_device; (void)mtl_cmd_buf; (void)mtl_target_tex;
    (void)w_pt; (void)h_pt; (void)scale;
    uint64_t *hp = (uint64_t *)ctx;
    if (hp && *hp != 0uLL) blood_ui_close(*hp);
}

static uint64_t smoke_close_in_live_cb(uint64_t target_host, const HostEvent *ev, uint64_t raw) {
    (void)ev;
    uint32_t *calls = (uint32_t *)(uintptr_t)raw;
    if (calls) (*calls)++;
    blood_ui_close(target_host);
    return 0u;
}

static UiA11yNode make_ax_node(
    uint64_t id, uint64_t parent, uint8_t role, uint8_t flags,
    uint32_t lat, uint32_t llen, uint32_t vat, uint32_t vlen,
    uint32_t pos, uint32_t sz
) {
    return (UiA11yNode){
        .id = id, .parent = parent,
        .x = 0.0f, .y = 0.0f, .w = 40.0f, .h = 20.0f,
        .label_at = lat, .label_len = llen,
        .value_at = vat, .value_len = vlen,
        .pos_in_set = pos, .set_size = sz,
        .role = role, .flags = flags,
    };
}

static bool ax_parent_chain_acyclic(id el, int max_steps) {
    id cur = el;
    for (int i = 0; i < max_steps && cur; i++) {
        cur = [(NSAccessibilityElement *)cur accessibilityParent];
    }
    return cur == nil;
}

// Removing a row must preserve the identity and order of the other rows, even
// when its parent disappears for one partial update and then arrives late.
static bool verify_a11y_row_updates(void) {
    UiMacA11y *ax = ui_mac_a11y_create(NULL, NULL, NULL);
    if (!ax) return false;
    UiA11yNode tree[] = {
        {.id = 1, .role = UI_A11Y_ROLE_GROUP},
        {.id = 2, .parent = 1, .role = UI_A11Y_ROLE_LIST},
        {.id = 3, .parent = 2, .role = UI_A11Y_ROLE_LIST_ITEM},
        {.id = 4, .parent = 2, .role = UI_A11Y_ROLE_LIST_ITEM, .flags = UI_A11Y_FLAG_SELECTED},
        {.id = 5, .parent = 1, .role = UI_A11Y_ROLE_BUTTON},
        {.id = 6, .role = UI_A11Y_ROLE_GROUP}
    };
    bool ok = ui_mac_a11y_update(ax, tree, 6, NULL, 0, NULL, 0, 4, true);
    NSArray *roots = (__bridge NSArray *)ui_mac_a11y_root_children(ax);
    NSAccessibilityElement *group = roots.firstObject;
    NSArray *children = group.accessibilityChildren;
    NSAccessibilityElement *list = children.firstObject;
    NSAccessibilityElement *button = children.lastObject;
    NSAccessibilityElement *focused = (__bridge id)ui_mac_a11y_focused_element(ax);
    ok = ok && roots.count == 2 && children.count == 2 && list.accessibilityChildren.count == 2 &&
        focused && list.accessibilityChildren.lastObject == focused && focused.accessibilityParent == list;

    // Non-contiguous deletion, duplicate removal, missing id, plus a new row before focus.
    uint64_t gone[] = {6, 3, 3, 99};
    UiA11yNode next[] = {{.id = 7, .parent = 2, .role = UI_A11Y_ROLE_LIST_ITEM}, tree[3]};
    ok = ok && ui_mac_a11y_update(ax, next, 2, gone, 4, NULL, 0, 0, false);
    roots = (__bridge NSArray *)ui_mac_a11y_root_children(ax);
    ok = ok && roots.count == 1 && roots.firstObject == group && group.accessibilityChildren.lastObject == button &&
        list.accessibilityChildren.count == 2 && list.accessibilityChildren.lastObject == focused &&
        ui_mac_a11y_focused_element(ax) == (__bridge void *)focused;
    NSAccessibilityElement *first = list.accessibilityChildren.firstObject;

    uint64_t orphan = 2;
    ok = ok && ui_mac_a11y_update(ax, NULL, 0, &orphan, 1, NULL, 0, 0, false);
    roots = (__bridge NSArray *)ui_mac_a11y_root_children(ax);
    ok = ok && roots.count == 3 && roots[1] == first && roots[2] == focused && !focused.accessibilityParent &&
        list.accessibilityChildren.count == 0 && ![list accessibilityPerformPress];
    ok = ok && ui_mac_a11y_update(ax, &tree[1], 1, NULL, 0, NULL, 0, 0, false);
    roots = (__bridge NSArray *)ui_mac_a11y_root_children(ax);
    NSAccessibilityElement *late = focused.accessibilityParent;
    ok = ok && roots.count == 1 && late && late != list && late.accessibilityParent == group &&
        late.accessibilityChildren.count == 2 && late.accessibilityChildren.firstObject == first &&
        late.accessibilityChildren.lastObject == focused;

    // A complete reordered declaration restores preorder. No duplicate after fallback.
    UiA11yNode full[] = {tree[0], tree[1], tree[3], next[0], tree[4]};
    ok = ok && ui_mac_a11y_update(ax, full, 5, NULL, 0, NULL, 0, 0, false) &&
        group.accessibilityChildren.count == 2 && group.accessibilityChildren.firstObject == late &&
        late.accessibilityChildren.count == 2 && late.accessibilityChildren.firstObject == focused;
    // Replace the focused object with a new generation of the same id.
    uint64_t old = 4;
    ok = ok && [focused isAccessibilitySelected] && [focused isAccessibilityFocused] &&
        ui_mac_a11y_update(ax, full, 5, &old, 1, NULL, 0, 4, true);
    NSAccessibilityElement *replacement = (__bridge id)ui_mac_a11y_focused_element(ax);
    ok = ok && replacement && replacement != focused && [replacement isAccessibilityFocused] &&
        ![focused isAccessibilitySelected] && ![focused isAccessibilityFocused] &&
        ![focused accessibilityPerformPress] && !focused.accessibilityParent;
    uint64_t rest[] = {4, 5, 2, 1, 7};
    ok = ok && ui_mac_a11y_update(ax, NULL, 0, rest, 5, NULL, 0, 0, false) &&
        ui_mac_a11y_node_count(ax) == 0 && !ui_mac_a11y_focused_element(ax) &&
        [(__bridge NSArray *)ui_mac_a11y_root_children(ax) count] == 0 &&
        ![button accessibilityPerformPress] && ![replacement isAccessibilityFocused] &&
        ![replacement accessibilityPerformPress] && group.accessibilityChildren.count == 0;
    ui_mac_a11y_destroy(ax);
    return ok;
}

// Exercises a11y_mac.m strictly headless (hostView == NULL): declaration order (no hash sort),
// cycle parentId clearing, focus guard on deleted/unknown ids, row count, and single label speech.
static bool verify_a11y_headless(void) {
    @autoreleasepool {
        UiMacA11y *ax = ui_mac_a11y_create(NULL, NULL, NULL);
        if (!ax) return false;
        static const char txt[] = "Flag" "Hello" "Title" "Status" "Online" "Same" "Row";
        const uint8_t *tb = (const uint8_t *)txt;
        uint64_t tl = sizeof(txt) - 1u;

        // 1. Declaration order preserved despite non-monotonic hash-like node IDs.
        UiA11yNode init_nodes[3] = {
            make_ax_node(0x9000uLL, 0uLL, UI_A11Y_ROLE_BUTTON, 0u, 0u, 4u, 0u, 0u, 0u, 0u),
            make_ax_node(0x1000uLL, 0uLL, UI_A11Y_ROLE_LABEL,  0u, 4u, 5u, 0u, 0u, 0u, 0u),
            make_ax_node(0x5000uLL, 0uLL, UI_A11Y_ROLE_HEADING, 0u, 9u, 5u, 0u, 0u, 0u, 0u),
        };
        bool ok = ui_mac_a11y_update(ax, init_nodes, 3u, NULL, 0u, tb, tl, 0x9000uLL, true);
        NSArray<NSAccessibilityElement *> *roots = (__bridge NSArray *)ui_mac_a11y_root_children(ax);
        ok = ok && roots.count == 3
            && [[roots[0] accessibilityTitle] isEqualToString:@"Flag"]
            && [roots[0] accessibilityLabel] == nil
            && [roots[0] accessibilityValue] == nil
            && [[roots[1] accessibilityValue] isEqualToString:@"Hello"]
            && [roots[1] accessibilityLabel] == nil
            && [roots[1] accessibilityTitle] == nil
            && [[roots[2] accessibilityValue] isEqualToString:@"Title"]
            && [roots[2] accessibilityLabel] == nil
            && [roots[2] accessibilityTitle] == nil;

        // 2. Single-node property update preserves its declaration slot (middle stays middle).
        UiA11yNode upd_mid[1] = {
            make_ax_node(0x1000uLL, 0uLL, UI_A11Y_ROLE_LABEL, 0u, 14u, 6u, 20u, 6u, 0u, 0u),
        };
        ok = ok && ui_mac_a11y_update(ax, upd_mid, 1u, NULL, 0u, tb, tl, 0uLL, false);
        roots = (__bridge NSArray *)ui_mac_a11y_root_children(ax);
        ok = ok && roots.count == 3
            && [[roots[0] accessibilityTitle] isEqualToString:@"Flag"]
            && [[roots[1] accessibilityLabel] isEqualToString:@"Status"]
            && [[roots[1] accessibilityValue] isEqualToString:@"Online"]
            && [[roots[2] accessibilityValue] isEqualToString:@"Title"];

        // 3. Matching label == value speaks only once (for LABEL and BUTTON).
        UiA11yNode dup_speech[3] = {
            make_ax_node(0x1000uLL, 0uLL, UI_A11Y_ROLE_LABEL, 0u, 26u, 4u, 26u, 4u, 0u, 0u),
            make_ax_node(0x9000uLL, 0uLL, UI_A11Y_ROLE_BUTTON, 0u, 0u, 4u, 0u, 4u, 0u, 0u),
            make_ax_node(0x2000uLL, 0uLL, UI_A11Y_ROLE_LIST_ITEM, 0u, 30u, 3u, 0u, 0u, 1u, 19u),
        };
        ok = ok && ui_mac_a11y_update(ax, dup_speech, 3u, NULL, 0u, tb, tl, 0uLL, false);
        roots = (__bridge NSArray *)ui_mac_a11y_root_children(ax);
        // Existing nodes 0x1000 and 0x9000 swapped into slots {0, 1}; 0x5000 stays at 2; new 0x2000 at 3.
        ok = ok && roots.count == 4
            && [roots[0] accessibilityLabel] == nil && [[roots[0] accessibilityValue] isEqualToString:@"Same"]
            && [[roots[1] accessibilityTitle] isEqualToString:@"Flag"] && [roots[1] accessibilityValue] == nil
            && [[roots[2] accessibilityValue] isEqualToString:@"Title"]
            && [[roots[3] accessibilityLabel] isEqualToString:@"Row"] && [roots[3] accessibilityValue] == nil;

        // 4. Insert new node before existing node in same batch anchors it before that node.
        UiA11yNode ins_before[2] = {
            make_ax_node(0x7000uLL, 0uLL, UI_A11Y_ROLE_HEADING, 0u, 4u, 5u, 0u, 0u, 0u, 0u),
            make_ax_node(0x5000uLL, 0uLL, UI_A11Y_ROLE_HEADING, 0u, 9u, 5u, 0u, 0u, 0u, 0u),
        };
        ok = ok && ui_mac_a11y_update(ax, ins_before, 2u, NULL, 0u, tb, tl, 0uLL, false);
        roots = (__bridge NSArray *)ui_mac_a11y_root_children(ax);
        ok = ok && roots.count == 5
            && [[roots[2] accessibilityValue] isEqualToString:@"Hello"]
            && [[roots[3] accessibilityValue] isEqualToString:@"Title"];

        // 5. Focus guard: live focus returns element; unknown/removed focus clears to NULL.
        ok = ok && ui_mac_a11y_focused_element(ax) != NULL;
        ok = ok && ui_mac_a11y_update(ax, NULL, 0u, NULL, 0u, NULL, 0u, 0xDEADBEEFuLL, true);
        ok = ok && ui_mac_a11y_focused_element(ax) == NULL;
        ok = ok && ui_mac_a11y_update(ax, NULL, 0u, NULL, 0u, NULL, 0u, 0x7000uLL, true);
        ok = ok && ui_mac_a11y_focused_element(ax) != NULL;
        uint64_t rem_focus = 0x7000uLL;
        ok = ok && ui_mac_a11y_update(ax, NULL, 0u, &rem_focus, 1u, NULL, 0u, 0uLL, false);
        ok = ok && ui_mac_a11y_focused_element(ax) == NULL;

        // 6. List row count skips leading Heading (set_size == 0).
        UiA11yNode list_nodes[3] = {
            make_ax_node(0xA000uLL, 0uLL, UI_A11Y_ROLE_LIST, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
            make_ax_node(0xA001uLL, 0xA000uLL, UI_A11Y_ROLE_HEADING, 0u, 9u, 5u, 0u, 0u, 0u, 0u),
            make_ax_node(0xA002uLL, 0xA000uLL, UI_A11Y_ROLE_LIST_ITEM, 0u, 30u, 3u, 0u, 0u, 3u, 19u),
        };
        ok = ok && ui_mac_a11y_update(ax, list_nodes, 3u, NULL, 0u, tb, tl, 0uLL, false);
        roots = (__bridge NSArray *)ui_mac_a11y_root_children(ax);
        ok = ok && roots.count > 0 && [roots.lastObject accessibilityRowCount] == 19;

        ui_mac_a11y_destroy(ax);

        // 7. Parent cycles (2-node, 3-node + lasso, self-loop) clear parentId so accessibilityParent terminates.
        UiMacA11y *cax = ui_mac_a11y_create(NULL, NULL, NULL);
        if (!cax) return false;
        UiA11yNode cyc[7] = {
            make_ax_node(3uLL, 5uLL, UI_A11Y_ROLE_GROUP, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
            make_ax_node(5uLL, 3uLL, UI_A11Y_ROLE_GROUP, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
            make_ax_node(40uLL, 10uLL, UI_A11Y_ROLE_GROUP, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
            make_ax_node(10uLL, 20uLL, UI_A11Y_ROLE_GROUP, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
            make_ax_node(20uLL, 30uLL, UI_A11Y_ROLE_GROUP, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
            make_ax_node(30uLL, 10uLL, UI_A11Y_ROLE_GROUP, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
            make_ax_node(7uLL, 7uLL, UI_A11Y_ROLE_GROUP, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
        };
        ok = ok && ui_mac_a11y_update(cax, cyc, 7u, NULL, 0u, NULL, 0u, 0uLL, false);
        NSArray<NSAccessibilityElement *> *croots = (__bridge NSArray *)ui_mac_a11y_root_children(cax);
        // 3 disjoint cyclic components -> exactly 3 roots; traverse entire tree and verify parent chains end at nil.
        ok = ok && croots.count == 3;
        NSMutableArray<NSAccessibilityElement *> *stack = [croots mutableCopy];
        NSUInteger visited = 0;
        while (stack.count > 0 && visited <= 16) {
            NSAccessibilityElement *cur = stack.lastObject;
            [stack removeLastObject];
            visited++;
            if (!ax_parent_chain_acyclic(cur, 10)) ok = false;
            NSArray *kids = [cur accessibilityChildren];
            if (kids) [stack addObjectsFromArray:kids];
        }
        ok = ok && visited == 7;
        ui_mac_a11y_destroy(cax);
        return ok && verify_a11y_row_updates();
    }
}

static void *poster_thread(void *raw) {
    PosterArg *arg = (PosterArg *)raw;
    usleep(5000);
    bool ok = blood_ui_post_event(arg->host, UI_EV_FOCUS, 0, 0, 0) == 1;
    ok = ok && blood_ui_post_event(arg->host, UI_EV_BLUR, 0, 0, 0) == 1;
    ok = ok && blood_ui_post_event(arg->host, 200u, 5u, -42, 1234) == 1;
    ok = ok && blood_ui_post_event(arg->host, 10u, 0, 0, 0) == 1;
    arg->ok = ok;
    return NULL;
}

// Exercises custom headless inbox override, cross-thread blood_ui_post_event coalescing,
// blood_mac_nswindow (NULL when headless), UI_WINDOW_START_HIDDEN, and blood_mac_set_post_pass.
static bool verify_hooks_headless(const char *png) {
    static const char htitle[] = "Hooks";
    uint64_t h = blood_ui_open(W_PT, H_PT, (const uint8_t *)htitle, sizeof(htitle) - 1, UI_WINDOW_FLOATING_PANEL | UI_WINDOW_START_HIDDEN);
    if (!h) return false;
    bool ok = blood_mac_nswindow(h) == NULL && blood_mac_nswindow(0) == NULL;
    ok = ok && blood_ui_post_event(0, 1u, 0, 0, 0) == 0;

    // Three identical EV_TICKs coalesce to one; consecutive trailing EV_MOVEs with matching mods
    // coalesce to the latest position; EV_MOVEs across another event or different mods stay separate.
    ok = ok && blood_ui_post_event(h, 1u, 0, 0, 0) == 1;
    ok = ok && blood_ui_post_event(h, 1u, 0, 0, 0) == 1;
    ok = ok && blood_ui_post_event(h, 1u, 0, 0, 0) == 1;
    ok = ok && blood_ui_post_event(h, 3u, 0, -16, -16) == 1;
    ok = ok && blood_ui_post_event(h, 3u, 0, -16, -16) == 1;
    ok = ok && blood_ui_post_event(h, 3u, 0, 64, 96) == 1;
    ok = ok && blood_ui_post_event(h, 3u, 1, 16, 16) == 1;
    ok = ok && blood_ui_post_event(h, 7u, 0, 13, 36) == 1;
    ok = ok && blood_ui_post_event(h, 3u, 0, 128, 32) == 1;

    HostEvent ev[8];
    uint64_t n = blood_ui_poll(h, 0, ev, 8);
    ok = ok && n == 5
        && ev[0].kind == 1u && ev[0].t_ns > 0
        && ev[1].kind == 3u && ev[1].mods == 0u && ev[1].a == 64 && ev[1].b == 96
        && ev[2].kind == 3u && ev[2].mods == 1u && ev[2].a == 16 && ev[2].b == 16
        && ev[3].kind == 7u && ev[3].a == 13
        && ev[4].kind == 3u && ev[4].mods == 0u && ev[4].a == 128 && ev[4].b == 32;
    // Flooding >256 distinct EV_MOVEs must coalesce without overflowing or dropping EV_QUIT.
    for (int i = 0; i < 300; i++) {
        ok = ok && blood_ui_post_event(h, 3u, 0, (int64_t)i * 16, (int64_t)i * 8) == 1;
    }
    ok = ok && blood_ui_post_event(h, 10u, 0, 0, 0) == 1;
    uint64_t fn = blood_ui_poll(h, 0, ev, 8);
    ok = ok && fn == 2
        && ev[0].kind == 3u && ev[0].a == 299 * 16 && ev[0].b == 299 * 8
        && ev[1].kind == 10u;
    // Empty custom headless inbox returns 0 immediately rather than falling back to canned script.
    ok = ok && blood_ui_poll(h, 0, ev, 8) == 0;

    // Cross-thread wake + drain on blocking poll.
    PosterArg parg = { .host = h, .ok = false };
    pthread_t th;
    if (pthread_create(&th, NULL, poster_thread, &parg) != 0) {
        blood_ui_close(h);
        return false;
    }
    uint32_t seen = 0;
    HostEvent got[8];
    for (int tries = 0; tries < 16 && seen < 4; tries++) {
        uint64_t m = blood_ui_poll(h, 250, ev, 8);
        for (uint64_t i = 0; i < m && seen < 8; i++) got[seen++] = ev[i];
    }
    pthread_join(th, NULL);
    ok = ok && parg.ok && seen == 4
        && got[0].kind == UI_EV_FOCUS
        && got[1].kind == UI_EV_BLUR
        && got[2].kind == 200u && got[2].mods == 5u && got[2].a == -42 && got[2].b == 1234
        && got[3].kind == 10u;

    // Post-pass hook: NULL is a no-op; non-NULL runs right before commit on headless offscreen_tex.
    PostPassProbe pp = { .calls = 0, .args_ok = true };
    QuadInst bg = quad(0, 0, W_PT, H_PT, 0.02f, 0.02f, 0.03f);
    blood_mac_set_post_pass(h, NULL, &pp);
    smoke_present_basic(h, &bg, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, 2u, 0);
    ok = ok && pp.calls == 0;

    blood_mac_set_post_pass(h, smoke_post_pass, &pp);
    smoke_present_basic(h, &bg, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, 2u, 0);
    ok = ok && pp.calls == 1 && pp.args_ok;
    ok = ok && blood_ui_screenshot(0, (const uint8_t *)png, strlen(png)) == 0;
    ok = ok && blood_ui_screenshot(h, NULL, 0) == 0;
    ok = ok && blood_ui_screenshot(h, (const uint8_t *)png, strlen(png)) == 1;
    blood_ui_close(h);

    // UI_WINDOW_HEADLESS_DAEMON starts directly on the custom inbox (never firing canned demo steps).
    uint64_t hd = blood_ui_open(W_PT, H_PT, (const uint8_t *)htitle, sizeof(htitle) - 1, UI_WINDOW_FLOATING_PANEL | UI_WINDOW_HEADLESS_DAEMON);
    ok = ok && hd != 0 && blood_mac_nswindow(hd) == NULL && blood_ui_poll(hd, 0, ev, 8) == 0;
    // Before any frame is presented, screenshot must fail rather than saving an unrendered texture.
    ok = ok && blood_ui_screenshot(hd, (const uint8_t *)png, strlen(png)) == 0;
    // Minimum content size + EV_RESIZE coalescing + blood_ui_poll_live synchronous callback + re-entrancy guard.
    ok = ok && blood_ui_set_min_size(0, 200.0f, 120.0f) == 0;
    ok = ok && blood_ui_set_min_size(hd, NAN, 120.0f) == 0;
    ok = ok && blood_ui_set_min_size(hd, 200.0f, 120.0f) == 1;
    ok = ok && blood_ui_post_event(hd, 2u, 0, 140 * 16, 80 * 16) == 1;
    ok = ok && blood_ui_post_event(hd, 2u, 0, 160 * 16, 90 * 16) == 1;
    ok = ok && blood_ui_post_event(hd, 7u, 0, 13, 36) == 1;
    LiveResizeProbe lrp = { .host = hd, .guard_ok = true };
    uint64_t ln = blood_ui_poll_live(hd, 0, ev, 8, smoke_on_live_resize, (uint64_t)(uintptr_t)&lrp);
    // Coalesced EV_RESIZE clamped to (200, 120) pt was handled synchronously; EV_KEY stayed in ev[0];
    // nested EV_RESIZE (260, 150) queued during callback drains on the next turn without re-entry.
    ok = ok && ln == 1 && ev[0].kind == 7u && ev[0].a == 13
        && lrp.calls == 1u && lrp.max_depth == 1u && lrp.guard_ok
        && lrp.last_a == 200 * 16 && lrp.last_b == 120 * 16;
    char pill_png[512];
    snprintf(pill_png, sizeof(pill_png), "%s.pill.png", png);
    Png pill = { 0 };
    bool pill_saved = blood_ui_screenshot(hd, (const uint8_t *)pill_png, strlen(pill_png)) == 1 && load_png(pill_png, &pill);
    unlink(pill_png);
    bool pill_ok = pill_saved && pill.w == 400 && pill.h == 240;
    if (pill_ok) {
        // Pill at (20, 20, 80, 28) pt @ 2x: (22.5, 22.5) pt = (45, 45) px lies outside a circular r=14
        // capsule (+2.26 pt) where old p=4.4 squircle was inside (-0.52 pt); (26, 26) pt = (52, 52) px is inside.
        const uint8_t *out_px = pill.px + (45u * pill.w + 45u) * 4u;
        const uint8_t *in_px  = pill.px + (52u * pill.w + 52u) * 4u;
        pill_ok = out_px[1] < 30 && in_px[1] > 180;
    }
    free(pill.px);
    ok = ok && pill_ok;
    uint64_t ln2 = blood_ui_poll_live(hd, 0, ev, 8, smoke_on_live_resize, (uint64_t)(uintptr_t)&lrp);
    ok = ok && ln2 == 0 && lrp.calls == 2u && lrp.max_depth == 1u && lrp.guard_ok
        && lrp.last_a == 260 * 16 && lrp.last_b == 150 * 16;
    if (hd) blood_ui_close(hd);

    // Re-entrant close inside post_pass_fn (held BORROW_SHELL) must defer instead of self-deadlocking.
    uint64_t hpp = blood_ui_open(64u, 64u, (const uint8_t *)htitle, sizeof(htitle) - 1, UI_WINDOW_STANDARD | UI_WINDOW_HEADLESS_DAEMON);
    ok = ok && hpp != 0uLL;
    if (hpp != 0uLL) {
        blood_mac_set_post_pass(hpp, smoke_close_in_post_pass, &hpp);
        QuadInst q1 = quad(0, 0, 64, 64, 0.1f, 0.1f, 0.1f);
        smoke_present_basic(hpp, &q1, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, 2u | UI_PRESENT_OFFSCREEN, 0);
        ok = ok && blood_ui_post_event(hpp, 1u, 0, 0, 0) == 0uLL;
    }

    // Re-entrant close inside blood_ui_poll_live callback must not UAF when callback returns 0.
    uint64_t hlv = blood_ui_open(64u, 64u, (const uint8_t *)htitle, sizeof(htitle) - 1, UI_WINDOW_STANDARD | UI_WINDOW_HEADLESS_DAEMON);
    ok = ok && hlv != 0uLL;
    if (hlv != 0uLL) {
        uint32_t close_calls = 0u;
        ok = ok && blood_ui_post_event(hlv, 2u, 0, 120 * 16, 80 * 16) == 1uLL;
        ok = ok && blood_ui_post_event(hlv, 7u, 0, 13, 36) == 1uLL;
        (void)blood_ui_poll_live(hlv, 0, ev, 8, smoke_close_in_live_cb, (uint64_t)(uintptr_t)&close_calls);
        ok = ok && close_calls == 1u && blood_ui_post_event(hlv, 1u, 0, 0, 0) == 0uLL;
    }

    ok = ok && verify_a11y_headless();

    // Custom material slot registration, rendering, and clearing + document vs panel ui_scale clamp.
    uint64_t hmat = blood_ui_open(64u, 64u, (const uint8_t *)htitle, sizeof(htitle) - 1,
        UI_WINDOW_STANDARD | UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
    uint64_t hpan = blood_ui_open(64u, 64u, (const uint8_t *)htitle, sizeof(htitle) - 1,
        UI_WINDOW_FLOATING_PANEL | UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
    if (hmat != 0uLL && hpan != 0uLL) {
        ok = ok && blood_ui_set_ui_scale(hmat, 2500uLL) == 1uLL && fabsf(blood_ui_ui_scale(hmat) - 2.0f) < 0.001f;
        ok = ok && blood_ui_set_ui_scale(hmat, 1000uLL) == 1uLL && fabsf(blood_ui_ui_scale(hmat) - 1.0f) < 0.001f;
        ok = ok && blood_ui_set_ui_scale(hpan, 2500uLL) == 1uLL && fabsf(blood_ui_ui_scale(hpan) - 1.6f) < 0.001f;
        const char mat_src[] =
            "fragment QuadFOut smoke_cyan_mat(QuadVOut in [[stage_in]], device const QuadInst *quads [[buffer(0)]]) {\n"
            "    (void)in; (void)quads;\n"
            "    return quad_over(float4(0.0f, 1.0f, 1.0f, 1.0f));\n"
            "}\n";
        const char mat_fn[] = "smoke_cyan_mat";
        ok = ok && blood_mac_register_material(hmat, 0u, mat_src, sizeof(mat_src) - 1, mat_fn, sizeof(mat_fn) - 1) == 0u;
        ok = ok && blood_mac_register_material(hmat, UI_MAX_MATERIALS + 1u, mat_src, sizeof(mat_src) - 1, mat_fn, sizeof(mat_fn) - 1) == 0u;
        ok = ok && blood_mac_register_material(hmat, 1u, mat_src, sizeof(mat_src) - 1, mat_fn, sizeof(mat_fn) - 1) == 1u;
        QuadInst mqs[2];
        mqs[0] = quad(0, 0, 64, 64, 0.0f, 0.0f, 0.0f);
        mqs[1] = quad(16, 16, 32, 32, 1.0f, 0.0f, 0.0f);
        mqs[1].kind = UI_QUAD_MATERIAL_BASE + 1u;
        smoke_present_basic(hmat, mqs, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, 2u | UI_PRESENT_OFFSCREEN, 0);
        uint8_t mpx[64 * 64 * 4];
        memset(mpx, 0, sizeof(mpx));
        uint64_t mread = blood_ui_read_pixels(hmat, mpx, sizeof(mpx));
        size_t center_off = (32u * 64u + 32u) * 4u;
        // BGRA8: cyan is B>200, G>200, R<40.
        ok = ok && mread == sizeof(mpx) && mpx[center_off + 0] > 200 && mpx[center_off + 1] > 200 && mpx[center_off + 2] < 40;
        ok = ok && blood_mac_register_material(hmat, 1u, NULL, 0uLL, NULL, 0uLL) == 1u;
    } else {
        ok = false;
    }
    if (hpan != 0uLL) blood_ui_close(hpan);
    if (hmat != 0uLL) blood_ui_close(hmat);

    Png hp = { 0 };
    bool hloaded = load_png(png, &hp);
    size_t magenta = 0;
    if (hloaded) {
        for (size_t py = 520; py < 552 && py < hp.h; py++) {
            for (size_t px = 800; px < 832 && px < hp.w; px++) {
                const uint8_t *c = hp.px + (py * hp.w + px) * 4;
                if (c[0] > 180 && c[1] < 80 && c[2] > 180) magenta++;
            }
        }
    }
    free(hp.px);
    return ok && hloaded && magenta > 900;
}

// One white run of text on the cleared frame, drawn dx, dy points from its rest (TextRun.shift)
// holding `loose` of the rest's pixel rounding loosely (TextRun.loose), and read back.
static bool shifted_text(uint64_t h, const char *png, float y, float dx, float dy, float loose, Png *out) {
    static const char text[] = "Shift 0.25 px";
    TextRun t = run(60, y, 320, 40, 0, sizeof(text) - 1, 24, 0);
    t.shift = (blood_f32x2){ dx, dy };
    t.loose = loose;
    smoke_present_basic(h, NULL, 0, &t, 1, (const uint8_t *)text, sizeof(text) - 1, NULL, 0, NULL, 0, 2u, 0);
    return blood_ui_screenshot(h, (const uint8_t *)png, strlen(png)) == 1 && load_png(png, out);
}

static double undo_white_text_cov(double b) {
    if (b <= 0.002) return 0.0;
    const double bg_srgb = 0.06;
    const double bg_lin = 0.004776953480693729;
    double l = bg_lin + b * (1.0 - bg_lin);
    double s = (l <= 0.0031308) ? (12.92 * l) : (1.055 * pow(l, 1.0 / 2.4) - 0.055);
    double a = (s - bg_srgb) / (1.0 - bg_srgb);
    return a > 1.0 ? 1.0 : (a > 0.0 ? a : 0.0);
}

// Where the frame's text is: the centre of its coverage, in pixels, and how much there is. On a
// frame with nothing else in it a pixel's alpha is its glyph coverage after glyph_fs's sRGB-blend
// inverse transfer; undone, it is the coverage a glyph moved between pixels shares out linearly,
// so the centre moves by exactly the distance the glyph did.
static double ink_centre(const Png *p, double *cx, double *cy) {
    double sum = 0, sx = 0, sy = 0;
    for (size_t y = 0; y < p->h; y++) for (size_t x = 0; x < p->w; x++) {
        double cov = undo_white_text_cov(p->px[(y * p->w + x) * 4 + 3] / 255.0);
        sum += cov; sx += cov * ((double)x + 0.5); sy += cov * ((double)y + 0.5);
    }
    *cx = sum > 0 ? sx / sum : 0;
    *cy = sum > 0 ? sy / sum : 0;
    return sum;
}

// Text in motion: a run shifted by whole pixels is its rest moved, pixel for pixel; shifted by a
// fraction of a pixel, across or down, its ink moves by that fraction; and a fully loose run sits
// where its rect says rather than on the pixel its rest rounds to.
static bool verify_text_shift(const char *png) {
    static const char title[] = "Shift";
    uint64_t h = blood_ui_open(W_PT, H_PT, (const uint8_t *)title, sizeof(title) - 1, UI_WINDOW_FLOATING_PANEL | UI_WINDOW_START_HIDDEN);
    if (!h) return false;
    Png rest = { 0 }, at = { 0 };
    double rx = 0, ry = 0, x = 0, y = 0;
    bool ok = shifted_text(h, png, 100.3f, 0, 0, 0, &rest);
    double rink = ok ? ink_centre(&rest, &rx, &ry) : 0;
    ok = ok && rink > 500;

    // 1.5 points right and 1 up is 3 pixels and 2: the same pixels, 3 right and 2 up.
    ok = ok && shifted_text(h, png, 100.3f, 1.5f, -1.0f, 0, &at) && at.w == rest.w && at.h == rest.h;
    size_t moved = 0, wrong = 0;
    for (size_t py = 2; ok && py < rest.h; py++) for (size_t px = 0; px + 3 < rest.w; px++) {
        const uint8_t *a = rest.px + (py * rest.w + px) * 4, *b = at.px + ((py - 2) * at.w + px + 3) * 4;
        if (a[3] != 0) moved++;
        if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2] || a[3] != b[3]) wrong++;
    }
    ok = ok && moved > 500 && wrong == 0;
    free(at.px); at.px = NULL;

    static const float steps[8][2] = { { 0.125f, 0 }, { 0.25f, 0 }, { 0.4f, 0 }, { 0, 0.125f }, { 0, 0.3f }, { 0.3f, 0.2f }, { -0.3f, -0.45f }, { 2.3f, 1.7f } };
    for (int i = 0; ok && i < 8; i++) {
        ok = shifted_text(h, png, 100.3f, steps[i][0], steps[i][1], 0, &at);
        double ink = ok ? ink_centre(&at, &x, &y) : 0;
        ok = ok && fabs(x - rx - 2.0 * steps[i][0]) < 0.03 && fabs(y - ry - 2.0 * steps[i][1]) < 0.03 && fabs(ink - rink) < 0.01 * rink;
        free(at.px); at.px = NULL;
    }

    // Loose, the run is within the rest's rounding of it (a quarter pixel across, half down), and
    // follows its rect by an eighth and a quarter of a pixel, which no rest does.
    double lx = 0, ly = 0;
    ok = ok && shifted_text(h, png, 100.3f, 0, 0, 1, &at);
    ok = ok && ink_centre(&at, &lx, &ly) > 500 && fabs(lx - rx) < 0.30 && fabs(ly - ry) < 0.55;
    free(at.px); at.px = NULL;
    ok = ok && shifted_text(h, png, 100.3f + 0.125f, 0.0625f, 0, 1, &at);
    ok = ok && ink_centre(&at, &x, &y) > 500 && fabs(x - lx - 0.125) < 0.05 && fabs(y - ly - 0.25) < 0.03;
    free(at.px);
    free(rest.px);
    blood_ui_close(h);
    return ok;
}

int main(int argc, char **argv) {
#ifdef UI_METAL_TEST
    if (argc == 2 && strcmp(argv[1], "--metal-startup") == 0) {
        @autoreleasepool {
            bool shaders = verify_shader_startup() && verify_glyph_blur_specialization() && verify_inset_frost_seam() && verify_frost_edge_glow();
            bool growth = verify_instance_growth();
            bool atlas = verify_atlas_growth();
            printf("atlas_growth=%s\n", atlas ? "ok" : "FAILED");
            printf("metallib_reload=%s instance_growth=%s\n", shaders ? "ok" : "FAILED", growth ? "ok" : "FAILED");
            bool labels = verify_label_changes();
            bool fonts_mt = verify_font_concurrency();
            printf("label_changes=%s font_concurrency=%s\n", labels ? "ok" : "FAILED", fonts_mt ? "ok" : "FAILED");
            bool icon = ui_metal_test_app_icon();
            bool frost = ui_shell_test_frost();
            bool panel_level = ui_shell_test_panel_level_behavior();
            bool mouse_moved = ui_shell_test_mouse_moved_routing();
            printf("app_icon=%s native_frost=%s panel_level=%s mouse_moved=%s\n", icon ? "ok" : "FAILED", frost ? "ok" : "FAILED", panel_level ? "ok" : "FAILED", mouse_moved ? "ok" : "FAILED");
            return shaders && growth && atlas && labels && fonts_mt && icon && frost && panel_level && mouse_moved ? 0 : 1;
        }
    }
#endif
    const char *png = NULL;
    for (int i = 1; i + 1 < argc; i++) if (strcmp(argv[i], "--headless-render") == 0) png = argv[i + 1];
    if (!png) { fprintf(stderr, "usage: smoke_mac --headless-render out.png [--frames N]\n"); return 2; }
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--large-glyphs") == 0)
        return verify_large_glyphs(png) ? 0 : 1;
    bool hooks_ok = verify_hooks_headless(png);
    if (!verify_tabular_colon_pixels(png, 44, 13) || !verify_tabular_colon_pixels(png, 12, 6)) return 1;
    bool shift_ok = verify_text_shift(png);
    static const char title[] = "UI Smoke";
    uint64_t host = blood_ui_open(W_PT, H_PT, (const uint8_t *)title, sizeof(title) - 1, UI_WINDOW_STANDARD);
    if (!host) { fprintf(stderr, "smoke_mac: no host\n"); return 2; }

    static const char family[] = "Avenir Next";
    static const char file[] = "/System/Library/Fonts/Supplemental/Chalkduster.ttf";
    static const char missing[] = "No Such Family Anywhere";
    uint64_t fam_ok = blood_ui_font(host, 16, (const uint8_t *)family, sizeof(family) - 1, 2);
    uint64_t file_ok = blood_ui_font(host, 17, (const uint8_t *)file, sizeof(file) - 1, 0);
    uint64_t miss_ok = blood_ui_font(host, 18, (const uint8_t *)missing, sizeof(missing) - 1, 0);

    // A 64x64 checker of blue and green, opaque.
    static uint8_t rgba[64 * 64 * 4];
    for (uint32_t y = 0; y < 64; y++) for (uint32_t x = 0; x < 64; x++) {
        uint8_t *c = rgba + (y * 64 + x) * 4;
        bool on = ((x / 8) + (y / 8)) % 2 == 0;
        c[0] = on ? 30 : 20; c[1] = on ? 90 : 200; c[2] = on ? 230 : 60; c[3] = 255;
    }
    uint64_t image = blood_ui_image(host, 0, rgba, sizeof(rgba), 64, 64);
    uint64_t again = blood_ui_image(host, image, rgba, sizeof(rgba), 64, 64);
    uint64_t spare = blood_ui_image(host, 0, rgba, sizeof(rgba), 64, 64);
    uint64_t freed = blood_ui_image_release(host, spare);
    uint64_t short_ok = blood_ui_image(host, 0, rgba, 16, 64, 64);
    uint64_t full = blood_ui_toggle_fullscreen(host);
    uint64_t shown = blood_ui_set_visible(host, 1);
    uint64_t hk_add = blood_ui_register_hotkey(host, 7, 49, UI_MOD_CTRL | UI_MOD_OPT);
    uint64_t hk_swap = blood_ui_register_hotkey(host, 7, 40, UI_MOD_CMD);
    uint64_t hk_two = blood_ui_register_hotkey(host, 9, 49, UI_MOD_CMD);
    uint64_t hk_drop = blood_ui_unregister_hotkey(host, 9);
    uint64_t hk_gone = blood_ui_unregister_hotkey(host, 9);
    bool hk_ok = shown == 1 && hk_add == 1 && hk_swap == 1 && hk_two == 1 && hk_drop == 1 && hk_gone == 0;
    GlassKnobs knobs = { .glass_opacity = 1.0f, .frost_opacity = 0.4f, .tint_alpha = 0.2f, .corner_radius = 16.0f,
                         .tint_rgb = 0x203040u, .style = GlassStyle_Clear, .appearance = GlassAppearance_Dark };
    bool glass_ok = blood_ui_set_glass(host, &knobs, 1) == 1 && blood_ui_set_glass(host, NULL, 1) == 0 && blood_ui_set_glass(host, &knobs, 0) == 0;
    bool ext_ok = bind_externals(host);

    // Chrome helpers: CoreText measurement (proportional, scaled, mono, custom family/file), haptics,
    // screen-share privacy, and Dock icon visibility.
    static const char m_sample[] = "Blood UI";
    static const char m_narrow[] = "iiiiiiii";
    static const char m_wide[]   = "WWWWWWWW";
    static const char m_menlo[]  = "Menlo";
    float w16 = blood_ui_measure_text(host, (const uint8_t *)m_sample, sizeof(m_sample) - 1, 16.0f, 0, NULL, 0);
    float w32 = blood_ui_measure_text(host, (const uint8_t *)m_sample, sizeof(m_sample) - 1, 32.0f, 0, NULL, 0);
    float wi_prop = blood_ui_measure_text(host, (const uint8_t *)m_narrow, sizeof(m_narrow) - 1, 16.0f, 0, NULL, 0);
    float ww_prop = blood_ui_measure_text(host, (const uint8_t *)m_wide, sizeof(m_wide) - 1, 16.0f, 0, NULL, 0);
    float wi_mono = blood_ui_measure_text(host, (const uint8_t *)m_narrow, sizeof(m_narrow) - 1, 16.0f, 4, NULL, 0);
    float ww_mono = blood_ui_measure_text(host, (const uint8_t *)m_wide, sizeof(m_wide) - 1, 16.0f, 4, NULL, 0);
    float w_fam   = blood_ui_measure_text(host, (const uint8_t *)m_sample, sizeof(m_sample) - 1, 16.0f, 1, (const uint8_t *)m_menlo, sizeof(m_menlo) - 1);
    float w_file  = blood_ui_measure_text(host, (const uint8_t *)m_sample, sizeof(m_sample) - 1, 16.0f, 0, (const uint8_t *)file, sizeof(file) - 1);
    float w_zero  = blood_ui_measure_text(host, (const uint8_t *)m_sample, 0, 16.0f, 0, NULL, 0)
                  + blood_ui_measure_text(0, (const uint8_t *)m_sample, sizeof(m_sample) - 1, 16.0f, 0, NULL, 0);
    bool measure_ok = w16 > 25.0f && w32 > w16 * 1.7f && ww_prop > wi_prop * 1.8f
        && fabsf(ww_mono - wi_mono) < 0.25f && w_fam > 25.0f && w_file > 25.0f && w_zero == 0.0f;
    float fm13[4] = {0}, fm26[4] = {0}, fm256[4] = {0}, fm_bad[4] = {0};
    uint64_t fm13_n = blood_ui_font_metrics(host, 13.0f, 0, fm13, 4);
    uint64_t fm26_n = blood_ui_font_metrics(host, 26.0f, 0, fm26, 4);
    uint64_t fm256_n = blood_ui_font_metrics(host, 13.0f, 256, fm256, 4);
    uint64_t fm_bad_n = blood_ui_font_metrics(host, NAN, 0, fm_bad, 4)
                      + blood_ui_font_metrics(host, 0.0f, 0, fm_bad, 4)
                      + blood_ui_font_metrics(host, 13.0f, 0, fm_bad, 3);
    bool metrics_ok = fm13_n == 4 && fm26_n == 4 && fm_bad_n == 0 &&
        fm256_n == 4 && fm256[0] == fm13[0] &&
        fm13[0] > 0 && fm13[1] > 0 && fm13[3] < fm13[0] &&
        fm26[0] > 0 && fm26[1] > 0 && fm26[3] < fm26[0] &&
        fabsf(fm26[0] / fm13[0] - 2.0f) <= 0.2f &&
        fabsf(fm26[1] / fm13[1] - 2.0f) <= 0.2f &&
        fabsf(fm26[3] / fm13[3] - 2.0f) <= 0.2f;
#ifdef UI_METAL_TEST
    bool exact_size_ok = verify_exact_size();
    bool colon_ok = verify_tabular_colon();
    bool text_cache_ok = verify_text_caches();
    bool label_cache_ok = verify_label_cache() && verify_long_paragraph();
#else
    bool exact_size_ok = true, colon_ok = true, text_cache_ok = true, label_cache_ok = true;
#endif
    bool chrome_ok = measure_ok
        && blood_ui_haptic(host, UI_HAPTIC_ALIGNMENT) == 1
        && blood_ui_haptic(host, UI_HAPTIC_LEVEL_CHANGE) == 1
        && blood_ui_haptic(host, UI_HAPTIC_GENERIC) == 1
        && blood_ui_haptic(host, 99) == 0 && blood_ui_haptic(0, 0) == 0
        && blood_ui_set_screen_share_private(host, 1) == 1
        && blood_ui_set_screen_share_private(host, 0) == 1
        && blood_ui_set_screen_share_private(host, 2) == 0
        && blood_ui_set_dock_icon_visible(host, 0) == 1
        && blood_ui_set_dock_icon_visible(host, 1) == 1
        && blood_ui_set_dock_icon_visible(host, 2) == 0;

    // Text table: [0..17) "Blood UI on macOS", [17..22) "chalk", [22..31) "let x = 1",
    // [31..40) "star.fill", [40..46) "folder", [46..50) U+1F525 fire emoji, [50..53) "txt".
    static const char text[] = "Blood UI on macOS" "chalk" "let x = 1" "star.fill" "folder" "\xF0\x9F\x94\xA5" "txt";
    uint64_t evicted_prewarm = 0, evicted_miss = 99;
    uint32_t keys = 0, frames = 0, ticks = 0, hotkeys = 0;
    bool quit = false;
    HostEvent ev[8];
    while (!quit && frames < 100000) {
        uint64_t n = blood_ui_poll(host, 0, ev, 8);
        uint64_t t_ns = 0;
        for (uint64_t i = 0; i < n; i++) {
            if (ev[i].kind == 7 || ev[i].kind == 8) keys++;
            if (ev[i].kind == 1) ticks++;
            if (ev[i].kind == UI_EV_HOTKEY) hotkeys += ev[i].a == 7 ? 1u : 100u;
            if (ev[i].kind == 10) quit = true;
            t_ns = ev[i].t_ns;
        }
        if (quit) break;
        float phase = (float)(t_ns % 1000000000uLL) / 1e9f;
        // The backdrop, a glass surface, white stripes 4 pt wide every 8 pt, and over the right half
        // of the stripes a frosted overlay that draws nothing of its own.
        QuadInst quads[32];
        uint32_t qn = 0;
        quads[qn++] = quad(0, 0, W_PT, H_PT, 0.012f, 0.012f, 0.016f);
        quads[qn++] = glass(24, 100, 320, 60);
        for (float sx = 300; sx < 476 && qn < 31; sx += 8) {
            QuadInst st = quad(sx, 20, 4, 40, 1, 1, 1);
            st.radii = (blood_f16x4){ 0, 0, 0, 0 };
            quads[qn++] = st;
        }
        QuadInst frost = quad(384, 16, 84, 48, 0, 0, 0);
        frost.fill = (blood_f16x4){ 0, 0, 0, 0 };
        frost.flags = 1u | 4u | 16u;
        frost.border = (blood_f16x4){ 0, 0, 0, 1 };
        quads[qn++] = frost;
        QuadInst glow = quad(390, 96, 56, 56, 0.9f, 0.55f, 0.1f);
        glow.kind = 4u;
        glow.shadow = (blood_f16x4){ (_Float16)0.4f, 0, 0, 0 };
        if (qn < 32) quads[qn++] = glow;
        TriInst tris[1] = {{
            .a = { 356.0f, 100.0f }, .b = { 384.0f, 100.0f }, .c = { 370.0f, 144.0f },
            .ink_a = { (_Float16)0.9f, (_Float16)0.2f, (_Float16)0.3f, (_Float16)1.0f },
            .ink_b = { (_Float16)0.2f, (_Float16)0.9f, (_Float16)0.4f, (_Float16)1.0f },
            .ink_c = { (_Float16)0.2f, (_Float16)0.4f, (_Float16)1.0f, (_Float16)1.0f },
            .meta = { 0xFFFFFFFFu, 0u, 0u, 0u },
        }};
        TextRun runs[3] = { run(24, 20, 400, 40, 0, 17, 28, 16), run(24, 64, 300, 30, 17, 5, 20, 17), run(36, 110, 300, 40, 22, 9, 16, 4) };
        StrokeInst strokes[2] = { wire(phase * 1.25f - 0.25f, phase * 1.25f), arc(phase * 6.2831855f) };
        ImageInst img;
        memset(&img, 0, sizeof(img));
        img.rect = (blood_f32x4){ 24, 170, 128, 100 };
        img.uv = (blood_f32x4){ 0, 0, 1, 1 };
        img.tint = (blood_f16x4){ 1, 1, 1, 1 };
        img.image = (uint32_t)image;
        ImageInst imgs[6] = { img, ext_tile(1, 164), ext_tile(2, 200), ext_tile(3, 236), ext_tile(4, 272), ext_tile(5, 308) };
        IconRun icons[4];
        memset(icons, 0, sizeof(icons));
        icons[0].rect = (blood_f32x4){ 180, 64, 28, 28 };
        icons[0].byte_off = 31; icons[0].byte_len = 9;
        icons[0].size_milli = (uint16_t)(20u * 16u);
        icons[0].kind = UI_ICON_SYMBOL; icons[0].weight = 2;
        icons[0].rgba[0] = 40; icons[0].rgba[1] = 220; icons[0].rgba[2] = 255; icons[0].rgba[3] = 255;

        icons[1].rect = (blood_f32x4){ 220, 64, 28, 28 };
        icons[1].byte_off = 40; icons[1].byte_len = 6;
        icons[1].kind = UI_ICON_FILE; icons[1].rgba[3] = 255;

        icons[2].rect = (blood_f32x4){ 260, 64, 28, 28 };
        icons[2].byte_off = 46; icons[2].byte_len = 4;
        icons[2].kind = UI_ICON_EMOJI; icons[2].rgba[3] = 255;

        icons[3].byte_off = 50; icons[3].byte_len = 3;
        icons[3].kind = UI_ICON_PREWARM;

        if (frames == 0) {
            smoke_present_basic(host, quads, qn, runs, 3, (const uint8_t *)text, sizeof(text) - 1, strokes, 2, imgs, 6, 2u, 0);
        } else {
            blood_ui_present_frame(host, quads, qn, tris, 1, icons, 4, runs, 3, (const uint8_t *)text, sizeof(text) - 1, strokes, 2, imgs, 6, NULL, 0, 2u, 0);
        }
        if (frames == 10) {
            evicted_prewarm = blood_ui_evict_icon(host, (const uint8_t *)"txt", 3);
            evicted_miss = blood_ui_evict_icon(host, (const uint8_t *)"no_such_icon_key", 16);
        }
        frames++;
    }
    blood_ui_close(host);

    Png p = { 0 };
    bool loaded = load_png(png, &p);
    size_t pic = loaded ? lit(&p, 30, 176, 116, 88) : 0;
    size_t words = loaded ? lit(&p, 24, 20, 260, 40) : 0;
    size_t chalk = loaded ? lit(&p, 24, 64, 120, 30) : 0;
    size_t lines = loaded ? lit(&p, 360, 140, 80, 80) + lit(&p, 0, 228, 480, 80) : 0;
    // The checker is blue and green: its pixels must not be grey.
    size_t coloured = 0;
    if (loaded) {
        for (size_t py = 352; py < 528 && py < p.h; py++) for (size_t px = 60; px < 292 && px < p.w; px++) {
            const uint8_t *c = p.px + (py * p.w + px) * 4;
            int hi = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
            int lo = c[0] < c[1] ? (c[0] < c[2] ? c[0] : c[2]) : (c[1] < c[2] ? c[1] : c[2]);
            if (hi - lo > 60) coloured++;
        }
    }
    // Each bound slot shows its colour across its tile's middle (16x16 pt, 1024 px); the cleared one nothing.
    size_t ext_r = loaded ? tinted(&p, 172, 188, 16, 16, 0) : 0;
    size_t ext_g = loaded ? tinted(&p, 208, 188, 16, 16, 1) : 0;
    size_t ext_b = loaded ? tinted(&p, 244, 188, 16, 16, 2) : 0;
    size_t ext_y = loaded ? tinted(&p, 280, 188, 16, 16, 3) : 0;
    size_t ext_gone = loaded ? lit(&p, 308, 180, 32, 32) : 1;
    bool slots_ok = ext_ok && ext_r > 1000 && ext_g > 1000 && ext_b > 1000 && ext_y > 1000 && ext_gone == 0;
    // The bare stripes keep their full contrast; under the frost they blur nearly flat.
    int sharp = loaded ? spread(&p, 40, 304, 376) : 0;
    int soft = loaded ? spread(&p, 40, 396, 452) : 255;
    bool frost_ok = sharp > 180 && soft < 100;
    size_t rim = loaded ? lit(&p, 60, 99.5f, 220, 2) : 0;

    // Verify BGRA8 icon atlas runs: cyan SF Symbol (180,64), colored folder icon (220,64), and warm
    // full-color AppleColorEmoji (260,64).
    size_t sym_px = 0, file_px = 0, emoji_px = 0;
    if (loaded) {
        for (size_t py = 128; py < 184 && py < p.h; py++) {
            for (size_t px = 360; px < 416 && px < p.w; px++) {
                const uint8_t *c = p.px + (py * p.w + px) * 4;
                if (c[2] > 140 && c[1] > 110 && c[0] < 90) sym_px++;
            }
            for (size_t px = 440; px < 496 && px < p.w; px++) {
                const uint8_t *c = p.px + (py * p.w + px) * 4;
                int hi = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
                int lo = c[0] < c[1] ? (c[0] < c[2] ? c[0] : c[2]) : (c[1] < c[2] ? c[1] : c[2]);
                if (hi > 80 && hi - lo > 35) file_px++;
            }
            for (size_t px = 520; px < 576 && px < p.w; px++) {
                const uint8_t *c = p.px + (py * p.w + px) * 4;
                if (c[0] > 150 && c[0] > c[2] + 50) emoji_px++;
            }
        }
    }
    size_t tri_px = loaded ? lit(&p, 358, 102, 24, 38) : 0;
    size_t glow_px = loaded ? lit(&p, 404, 110, 28, 28) : 0;
    bool icons_ok = sym_px > 120 && file_px > 120 && emoji_px > 120 && evicted_prewarm >= 1 && evicted_miss == 0 && tri_px > 100 && glow_px > 100;
    free(p.px);
    bool ok = hooks_ok && shift_ok && fam_ok == 1 && file_ok == 1 && miss_ok == 0 && image == 1 && again == 1 && spare == 2 && freed == 1
        && short_ok == 0 && full == 0 && keys == 6 && hk_ok && hotkeys == 1 && ticks > 100 && frames > 100 && loaded
        && pic > 30000 && coloured > 30000 && words > 500 && chalk > 200 && lines > 500
        && glass_ok && slots_ok && frost_ok && rim > 200 && chrome_ok && icons_ok &&
        metrics_ok && exact_size_ok && colon_ok && text_cache_ok && label_cache_ok;
    printf("text_phase1: font_metrics=%s exact_size=%s tabular_colon=%s frame_cache=%s raster_scratch=%s label_cache=%s\n",
           metrics_ok ? "ok" : "FAILED", exact_size_ok ? "ok" : "FAILED", colon_ok ? "ok" : "FAILED",
           text_cache_ok ? "ok" : "FAILED", text_cache_ok ? "ok" : "FAILED", label_cache_ok ? "ok" : "FAILED");
    printf("smoke_mac: family=%llu file=%llu missing=%llu image=%llu replace=%llu spare=%llu freed=%llu short=%llu fullscreen=%llu hotkey_lifecycle=%s hotkeys=%u keys=%u ticks=%u frames=%u png=%zux%zu image_px=%zu coloured=%zu title_px=%zu chalk_px=%zu stroke_px=%zu glass_knobs=%s ext_slots=%s ext_px=%zu/%zu/%zu/%zu cleared_px=%zu frost=%s stripes=%d frosted=%d glass_rim_px=%zu chrome=%s icons=%s icon_px=%zu/%zu/%zu hooks=%s text_shift=%s evicted=%llu -> %s\n",
           fam_ok, file_ok, miss_ok, image, again, spare, freed, short_ok, full, hk_ok ? "ok" : "FAILED", hotkeys, keys, ticks, frames, p.w, p.h, pic, coloured, words, chalk, lines,
           glass_ok ? "ok" : "FAILED", slots_ok ? "ok" : "FAILED", ext_r, ext_g, ext_b, ext_y, ext_gone, frost_ok ? "ok" : "FAILED", sharp, soft, rim,
           chrome_ok ? "ok" : "FAILED", icons_ok ? "ok" : "FAILED", sym_px, file_px, emoji_px, hooks_ok ? "ok" : "FAILED", shift_ok ? "ok" : "FAILED", evicted_prewarm, ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
