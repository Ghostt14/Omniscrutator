// Headless regression tests for libs/ui/mac/shell_mac.m and metal_mac.m:
//   - #1383: applicationShouldHandleReopen always posts summon hotkey id 1
//   - #1384: NSTextInputClient replacementRange deletes replaced text before preedit/commit
//   - #1385: Control chords reach the IME while composing, and the app when not composing
//   - #1386: color emoji glyphs in text runs preserve luminance polarity in light appearance
//   - #1515: 1:1 glyph projection on rounded drawable sizes and UV clamping against gutter bleed
//   - subpixel glyph atlas: 4 distinct bins at 2.0x/2.6x and nearest-quarter-pixel rounding with carry
#import <Carbon/Carbon.h>
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static OSStatus test_register_hotkey(UInt32 k, UInt32 m, EventHotKeyID id,
                                     EventTargetRef t, OptionBits o, EventHotKeyRef *r) {
    (void)k; (void)m; (void)t; (void)o;
    *r = (EventHotKeyRef)(uintptr_t)(0x1000u + id.id);
    return noErr;
}
static OSStatus test_unregister_hotkey(EventHotKeyRef r) { (void)r; return noErr; }

#define RegisterEventHotKey test_register_hotkey
#define UnregisterEventHotKey test_unregister_hotkey
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "shell_mac.m"
#pragma clang diagnostic pop
#undef RegisterEventHotKey
#undef UnregisterEventHotKey

static MacShell *shell_for_handle(uint64_t h) {
    uint32_t slot = (uint32_t)(h & 0xFFFFFFFFu) - 1u;
    return g_shells[slot];
}

static int32_t reopen_hotkey_id(uint64_t h) {
    HostEvent ev[16];
    while (blood_ui_poll(h, 0, ev, 16) > 0) {}
    BOOL handled = [[UiAppDelegate new] applicationShouldHandleReopen:NSApp hasVisibleWindows:NO];
    assert(handled == YES);
    int32_t got = -1;
    uint64_t n = blood_ui_poll(h, 0, ev, 16);
    for (uint64_t i = 0; i < n; i++) {
        if (ev[i].kind == UI_EV_HOTKEY) {
            assert(got == -1);
            got = ev[i].a;
        }
    }
    return got;
}

static void test_reopen_summon_hotkey(void) {
    uint64_t h = blood_ui_open(120, 60, (const uint8_t *)"reopen", 6,
                               UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
    assert(h != 0);
    MacShell *s = shell_for_handle(h);
    s->headless = false;
    s->is_panel = true;
    s->visible = false;

    // Summon (1) + custom (100).
    assert(blood_ui_register_hotkey(h, 1, kVK_Space, UI_MOD_OPT) == 1);
    assert(blood_ui_register_hotkey(h, 100, kVK_ANSI_Q, UI_MOD_OPT) == 1);
    assert(reopen_hotkey_id(h) == 1);

    // Double-tap summon unregisters id 1, leaving only custom hotkey 100.
    assert(blood_ui_unregister_hotkey(h, 1) == 1);
    assert(reopen_hotkey_id(h) == 1);

    // Custom hotkey 100 in slot 0 before summon 1 in slot 1.
    assert(blood_ui_unregister_hotkey(h, 100) == 1);
    assert(blood_ui_register_hotkey(h, 100, kVK_ANSI_Q, UI_MOD_OPT) == 1);
    assert(blood_ui_register_hotkey(h, 1, kVK_Space, UI_MOD_OPT) == 1);
    assert(reopen_hotkey_id(h) == 1);

    s->headless = true;
    blood_ui_close(h);
}

static void drain_into_text(uint64_t h, NSMutableString *out, int *out_backspaces) {
    HostEvent ev[16];
    for (uint64_t n; (n = blood_ui_poll(h, 0, ev, 16)) > 0;) {
        for (uint64_t i = 0; i < n; i++) {
            if (ev[i].kind == 7u && ev[i].a == UI_KEY_BACKSPACE) {
                if (out_backspaces) (*out_backspaces)++;
                if (out.length > 0) {
                    NSRange last = [out rangeOfComposedCharacterSequenceAtIndex:out.length - 1];
                    [out deleteCharactersInRange:last];
                }
            } else if (ev[i].kind == UI_EV_COMMIT) {
                uint8_t buf[64] = { 0 };
                uint64_t len = blood_ui_ime_commit(h, buf, sizeof(buf) - 1u);
                if (len > 0) {
                    NSString *s = [[NSString alloc] initWithBytes:buf length:(NSUInteger)len encoding:NSUTF8StringEncoding];
                    if (s) [out appendString:s];
                }
            }
        }
    }
}

static void test_accent_replacement_range(void) {
    const NSRange none = NSMakeRange(NSNotFound, 0);
    uint64_t h = blood_ui_open(120, 60, (const uint8_t *)"accent", 6,
                               UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
    assert(h != 0);
    UiMetalView *v = [[UiMetalView alloc] initWithFrame:NSMakeRect(0, 0, 120, 60)];
    v.shellHandle = h;
    UiImeCursor cur = { .w = 1.0f, .h = 16.0f, .active = 1u };

    // Case 1: number key in accent menu (insertText with replacementRange).
    NSMutableString *t1 = [NSMutableString string];
    int bs1 = 0;
    blood_ui_set_ime_cursor(h, &cur, 1);
    [v insertText:@"o" replacementRange:none];
    cur.sel_start = cur.sel_end = 1u;
    blood_ui_set_ime_cursor(h, &cur, 1);
    [v insertText:@"ò" replacementRange:NSMakeRange(0, 1)];
    drain_into_text(h, t1, &bs1);
    assert(bs1 == 1 && [t1 isEqualToString:@"ò"]);

    // Case 2: arrow keys then Return (setMarkedText with replacementRange, step, then insertText).
    NSMutableString *t2 = [NSMutableString string];
    int bs2 = 0;
    cur.sel_start = cur.sel_end = 0u;
    blood_ui_set_ime_cursor(h, &cur, 1);
    [v insertText:@"o" replacementRange:none];
    cur.sel_start = cur.sel_end = 1u;
    blood_ui_set_ime_cursor(h, &cur, 1);
    [v setMarkedText:@"ò" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(0, 1)];
    assert([v markedRange].location == 0u && [v markedRange].length == 1u);
    // Stepping to a second candidate while marked must not emit another Backspace.
    [v setMarkedText:@"ó" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(0, 1)];
    [v insertText:@"ó" replacementRange:none];
    drain_into_text(h, t2, &bs2);
    assert(bs2 == 1 && [t2 isEqualToString:@"ó"]);

    // Case 3: end of a longer word ("hello" -> "hellò").
    NSMutableString *t3 = [NSMutableString stringWithString:@"hello"];
    int bs3 = 0;
    cur.sel_start = cur.sel_end = 5u;
    blood_ui_set_ime_cursor(h, &cur, 1);
    [v insertText:@"ò" replacementRange:NSMakeRange(4, 1)];
    drain_into_text(h, t3, &bs3);
    assert(bs3 == 1 && [t3 isEqualToString:@"hellò"]);

    // Case 4: dead key (Option-E then e) passes NSNotFound and emits no Backspace.
    NSMutableString *t4 = [NSMutableString stringWithString:@"caf"];
    int bs4 = 0;
    cur.sel_start = cur.sel_end = 3u;
    blood_ui_set_ime_cursor(h, &cur, 1);
    [v setMarkedText:@"´" selectedRange:NSMakeRange(0, 1) replacementRange:none];
    [v insertText:@"é" replacementRange:none];
    drain_into_text(h, t4, &bs4);
    assert(bs4 == 0 && [t4 isEqualToString:@"café"]);

    // Case 5: active non-empty selection and empty-field caret do not emit Backspace.
    NSMutableString *t5 = [NSMutableString string];
    int bs5 = 0;
    cur.sel_start = 0u; cur.sel_end = 1u;
    blood_ui_set_ime_cursor(h, &cur, 1);
    [v insertText:@"ò" replacementRange:NSMakeRange(0, 1)];
    cur.sel_start = 0u; cur.sel_end = 0u;
    blood_ui_set_ime_cursor(h, &cur, 1);
    [v insertText:@"à" replacementRange:NSMakeRange(0, 1)];
    drain_into_text(h, t5, &bs5);
    assert(bs5 == 0 && [t5 isEqualToString:@"òà"]);

    blood_ui_close(h);
}

@interface TestRecMetalView : UiMetalView
@property (nonatomic, strong) NSMutableArray<NSString *> *seen;
@end
@implementation TestRecMetalView
- (void)interpretKeyEvents:(NSArray<NSEvent *> *)events {
    for (NSEvent *e in events) {
        [self.seen addObject:(e.charactersIgnoringModifiers ?: @"")];
    }
}
@end

static int32_t send_key(uint64_t h, NSWindow *w, NSEventModifierFlags mods,
                        unsigned short code, NSString *ch, NSString *plain,
                        uint32_t *out_mods, int32_t *out_kc) {
    NSEvent *ev = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                   location:NSZeroPoint
                              modifierFlags:mods
                                  timestamp:0
                               windowNumber:w.windowNumber
                                    context:nil
                                 characters:ch
                charactersIgnoringModifiers:plain
                                  isARepeat:NO
                                    keyCode:code];
    [NSApp postEvent:ev atStart:YES];
    HostEvent buf[16];
    int32_t got = 0;
    if (out_kc) *out_kc = -1;
    for (int k = 0; k < 4; k++) {
        uint64_t n = blood_ui_poll(h, 0, buf, 16);
        for (uint64_t i = 0; i < n; i++) {
            if (buf[i].kind == 7u) {
                got = buf[i].a;
                if (out_mods) *out_mods = buf[i].mods;
                if (out_kc) *out_kc = buf[i].b;
            }
        }
    }
    return got;
}

static void test_ime_ctrl_while_composing(void) {
    uint64_t h = blood_ui_open(120, 60, (const uint8_t *)"imectrl", 7,
                               UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
    assert(h != 0);
    MacShell *s = shell_for_handle(h);
    NSPanel *p = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 120, 60)
                                            styleMask:NSWindowStyleMaskBorderless
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
    p.releasedWhenClosed = NO;
    TestRecMetalView *v = [[TestRecMetalView alloc] initWithFrame:NSMakeRect(0, 0, 120, 60)];
    v.seen = [NSMutableArray array];
    v.shellHandle = h;
    [p.contentView addSubview:v];
    s->headless = false;
    s->is_panel = true;
    s->window = p;
    s->metal_view = v;

    UiImeCursor cur = { .w = 1.0f, .h = 16.0f, .active = 1u };
    blood_ui_set_ime_cursor(h, &cur, 1);

    // Not composing: Ctrl+V goes to the app, not the IME. Check the hardware keycode rather than
    // a hardcoded ASCII letter so the test passes under non-QWERTY host layouts (such as Dvorak).
    uint32_t mods = 0;
    int32_t kc = -1;
    assert(send_key(h, p, NSEventModifierFlagControl, kVK_ANSI_V, @"\x16", @"v", &mods, &kc) != 0);
    assert(kc == kVK_ANSI_V && (mods & UI_MOD_CTRL) != 0u && v.seen.count == 0u);

    // Composing: plain key and Ctrl+V / Ctrl+K go to the IME; Cmd+V still goes to the app.
    [v setMarkedText:@"かんじ" selectedRange:NSMakeRange(0, 3) replacementRange:NSMakeRange(NSNotFound, 0)];
    HostEvent drain[8];
    while (blood_ui_poll(h, 0, drain, 8) > 0) {}

    assert(send_key(h, p, 0, kVK_ANSI_V, @"v", @"v", &mods, &kc) == 0);
    assert(send_key(h, p, NSEventModifierFlagControl, kVK_ANSI_V, @"\x16", @"v", &mods, &kc) == 0);
    assert(send_key(h, p, NSEventModifierFlagControl, kVK_ANSI_K, @"\x0b", @"k", &mods, &kc) == 0);
    assert(v.seen.count == 3u);
    assert([v.seen[0] isEqualToString:@"v"]);
    assert([v.seen[1] isEqualToString:@"v"]);
    assert([v.seen[2] isEqualToString:@"k"]);

    mods = 0;
    kc = -1;
    assert(send_key(h, p, NSEventModifierFlagCommand, kVK_ANSI_V, @"v", @"v", &mods, &kc) != 0);
    assert(kc == kVK_ANSI_V && (mods & UI_MOD_CMD) != 0u && v.seen.count == 3u);

    s->window = nil;
    s->metal_view = nil;
    s->headless = true;
    [v removeFromSuperview];
    blood_ui_close(h);
}

static double render_glyph_mean_luma(uint64_t h, const char *utf8, bool light_bg, uint8_t pol_flag,
                                     uint32_t *out_changed_px) {
    const uint32_t W = 48u, H = 48u;
    float bg = light_bg ? 1.0f : 0.0f;
    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ 0.0f, 0.0f, (float)W, (float)H };
    q.clip = q.rect;
    q.fill = (blood_f16x4){ (_Float16)bg, (_Float16)bg, (_Float16)bg, (_Float16)1.0f };

    TextRun tr;
    memset(&tr, 0, sizeof(tr));
    tr.rect = (blood_f32x4){ 8.0f, 8.0f, 32.0f, 32.0f };
    tr.clip = q.rect;
    tr.byte_off = 0u;
    tr.byte_len = (uint32_t)strlen(utf8);
    tr.size_milli = 24u * 16u;
    tr.align = pol_flag;
    uint8_t ink = light_bg ? 0x10u : 0xF0u;
    tr.rgba[0] = ink; tr.rgba[1] = ink; tr.rgba[2] = ink; tr.rgba[3] = 0xFFu;

    uint64_t ok = blood_ui_present_frame(
        h, &q, 1, NULL, 0, NULL, 0, &tr, 1,
        (const uint8_t *)utf8, tr.byte_len,
        NULL, 0, NULL, 0, NULL, 0, UI_PRESENT_OFFSCREEN, 0);
    assert(ok != 0);

    uint8_t px[48 * 48 * 4];
    memset(px, 0, sizeof(px));
    uint64_t got = blood_ui_read_pixels(h, px, sizeof(px));
    assert(got == sizeof(px));

    uint8_t bg_u8 = light_bg ? 255u : 0u;
    double sum = 0.0;
    uint32_t changed = 0u;
    for (uint32_t i = 0; i < W * H; i++) {
        uint8_t r = px[i * 4u + 0u];
        uint8_t g = px[i * 4u + 1u];
        uint8_t b = px[i * 4u + 2u];
        double l = 0.2126 * r + 0.7152 * g + 0.0722 * b;
        sum += l;
        if (abs((int)g - (int)bg_u8) > 4) changed++;
    }
    if (out_changed_px) *out_changed_px = changed;
    return sum / (double)(W * H);
}

static void test_emoji_text_polarity(void) {
    uint64_t h = blood_ui_open(48, 48, (const uint8_t *)"emoji", 5,
                               UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
    assert(h != 0);

    // Light appearance (explicit UI_RUN_ON_LIGHT): white emoji stay lighter than black emoji,
    // and all four remain visible against the white background.
    uint32_t ch_wc = 0, ch_wh = 0, ch_bc = 0, ch_bh = 0;
    double l_wc = render_glyph_mean_luma(h, "\xE2\x9A\xAA", true, UI_RUN_ON_LIGHT, &ch_wc); // U+26AA
    double l_wh = render_glyph_mean_luma(h, "\xF0\x9F\xA4\x8D", true, UI_RUN_ON_LIGHT, &ch_wh); // U+1F90D
    double l_bc = render_glyph_mean_luma(h, "\xE2\x9A\xAB", true, UI_RUN_ON_LIGHT, &ch_bc); // U+26AB
    double l_bh = render_glyph_mean_luma(h, "\xF0\x9F\x96\xA4", true, UI_RUN_ON_LIGHT, &ch_bh); // U+1F5A4
    assert(ch_wc > 0u && ch_wh > 0u && ch_bc > 0u && ch_bh > 0u);
    assert(l_wc > l_bc + 10.0);
    assert(l_wh > l_bh + 10.0);

    // Auto polarity (0) with dark ink on light background also preserves polarity.
    double a_wc = render_glyph_mean_luma(h, "\xE2\x9A\xAA", true, 0u, NULL);
    double a_bc = render_glyph_mean_luma(h, "\xE2\x9A\xAB", true, 0u, NULL);
    assert(a_wc > a_bc + 10.0);

    // Dark appearance on the same shell (separate cache key bit): white emoji stay lighter than black.
    double d_wc = render_glyph_mean_luma(h, "\xE2\x9A\xAA", false, UI_RUN_ON_DARK, NULL);
    double d_wh = render_glyph_mean_luma(h, "\xF0\x9F\xA4\x8D", false, UI_RUN_ON_DARK, NULL);
    double d_bc = render_glyph_mean_luma(h, "\xE2\x9A\xAB", false, UI_RUN_ON_DARK, NULL);
    double d_bh = render_glyph_mean_luma(h, "\xF0\x9F\x96\xA4", false, UI_RUN_ON_DARK, NULL);
    assert(d_wc > d_bc + 10.0);
    assert(d_wh > d_bh + 10.0);

    // Ordinary non-color letter glyphs are unaffected in both appearances.
    uint32_t ch_al = 0, ch_ad = 0;
    double l_a = render_glyph_mean_luma(h, "A", true, UI_RUN_ON_LIGHT, &ch_al);
    double d_a = render_glyph_mean_luma(h, "A", false, UI_RUN_ON_DARK, &ch_ad);
    assert(ch_al > 10u && l_a < 254.0);
    assert(ch_ad > 10u && d_a > 1.0);

    blood_ui_close(h);
}

typedef struct {
    id<MTLBuffer> buf;
    dispatch_semaphore_t done;
    uint32_t w;
    uint32_t h;
    bool ok;
} GlyphCapCtx;

static void glyph_cap_post_pass(void *ctx, void *dev_p, void *cb_p, void *tex_p,
                                uint32_t w_pt, uint32_t h_pt, float scale) {
    (void)dev_p; (void)w_pt; (void)h_pt; (void)scale;
    GlyphCapCtx *c = (GlyphCapCtx *)ctx;
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)cb_p;
    id<MTLTexture> tex = (__bridge id<MTLTexture>)tex_p;
    if (!c->buf || tex.width != c->w || tex.height != c->h) return;
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    if (!bl) return;
    [bl copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(c->w, c->h, 1)
               toBuffer:c->buf destinationOffset:0
  destinationBytesPerRow:(NSUInteger)c->w * 4u
destinationBytesPerImage:(NSUInteger)c->w * (NSUInteger)c->h * 4u];
    [bl endEncoding];
    dispatch_semaphore_t done = c->done;
    c->ok = true;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull fin) {
        (void)fin;
        dispatch_semaphore_signal(done);
    }];
}

static void seed_atlas_with_glyph(UiMetal *m, const char *utf8, float pt_start, int count) {
    uint32_t len = (uint32_t)strlen(utf8);
    TextRun runs[16];
    assert(count <= 16);
    for (int i = 0; i < count; i++) {
        memset(&runs[i], 0, sizeof(runs[i]));
        runs[i].rect = (blood_f32x4){ 4.0f, 4.0f, 200.0f, 120.0f };
        runs[i].byte_len = len;
        runs[i].size_milli = (uint16_t)lroundf((pt_start + (float)i) * 16.0f);
        runs[i].rgba[0] = runs[i].rgba[1] = runs[i].rgba[2] = runs[i].rgba[3] = 255u;
    }
    uint64_t ok = ui_metal_render_frame(
        m, NULL, 0, NULL, 0, NULL, 0, runs, (uint32_t)count,
        (const uint8_t *)utf8, len, NULL, 0, NULL, 0, NULL, 0,
        false, 0.0f, UI_METAL_OFFSCREEN);
    assert(ok != 0);
}

static void render_layer_capture(UiMetal *m, CAMetalLayer *layer, uint32_t dw, uint32_t dh,
                                 const TextRun *runs, uint32_t run_count,
                                 const char *text, uint8_t *out) {
    layer.framebufferOnly = NO;
    layer.drawableSize = CGSizeMake(dw, dh);
    size_t nb = (size_t)dw * (size_t)dh * 4u;
    GlyphCapCtx cap = {
        .buf = [layer.device newBufferWithLength:nb options:MTLResourceStorageModeShared],
        .done = dispatch_semaphore_create(0),
        .w = dw,
        .h = dh,
        .ok = false,
    };
    assert(cap.buf && cap.done);
    ui_metal_set_post_pass(m, glyph_cap_post_pass, &cap);
    uint64_t us = ui_metal_render_frame(
        m, NULL, 0, NULL, 0, NULL, 0, runs, run_count,
        (const uint8_t *)text, strlen(text), NULL, 0, NULL, 0, NULL, 0,
        false, 0.0f, UI_METAL_WINDOW);
    ui_metal_set_post_pass(m, NULL, NULL);
    assert(us != 0 && cap.ok);
    long waited = dispatch_semaphore_wait(cap.done, dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC));
    assert(waited == 0);
    memcpy(out, cap.buf.contents, nb);
}

static void test_glyph_target_px_and_gutter_clamp(void) {
    // Part 1: 750x460 at ui_scale = 1.15 on 2x Retina produces phys_w = round(750 * 1.15f) = 862,
    // so drawableSize is 1724x1058 while viewport_pt * scale is 1725x1058. Glyphs crossing the
    // midpoint seam must stay 1:1 with the 1725x1058 reference and never bleed stale gutter ink.
    const uint32_t W = 750u, H = 460u;
    const float sc = 2.0f * 1.15f;
    const uint32_t rw = 1725u, rh = 1058u;
    const char *sample = "copenhagen theme";
    TextRun runs[3];
    memset(runs, 0, sizeof(runs));
    const float xs[3] = { 360.0f, 328.0f, 374.0f };
    const float ys[3] = { 100.0f, 140.0f, 220.0f };
    for (int i = 0; i < 3; i++) {
        runs[i].rect = (blood_f32x4){ xs[i], ys[i], 200.0f, 21.0f };
        runs[i].byte_len = (uint32_t)strlen(sample);
        runs[i].size_milli = 14u * 16u;
        runs[i].rgba[0] = runs[i].rgba[1] = runs[i].rgba[2] = runs[i].rgba[3] = 255u;
    }

    size_t rnb = (size_t)rw * rh * 4u;
    uint8_t *ref = malloc(rnb);
    assert(ref);
    UiMetal *mref = ui_metal_create(NULL, W, H, sc, true);
    assert(mref);
    assert(ui_metal_render_frame(mref, NULL, 0, NULL, 0, NULL, 0, runs, 3,
                                 (const uint8_t *)sample, strlen(sample),
                                 NULL, 0, NULL, 0, NULL, 0, false, 0.0f, UI_METAL_OFFSCREEN) != 0);
    assert(ui_metal_read_pixels(mref, ref, rnb) == rnb);
    ui_metal_destroy(mref);

    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.frame = CGRectMake(0, 0, W, H);
    UiMetal *m = ui_metal_create((__bridge void *)layer, W, H, 2.0f, false);
    assert(m);
    // Coat the first atlas shelf with solid full-block ink (U+2588), then trigger a scale reset
    // so the uncleared private atlas gutters retain stale non-zero coverage.
    seed_atlas_with_glyph(m, "\xE2\x96\x88", 28.0f, 16);
    ui_metal_resize(m, W, H, sc);

    bool part1_ok = true;
    const uint32_t dims[3][2] = { { 1724u, 1058u }, { 1726u, 1058u }, { 1724u, 1057u } };
    for (int d = 0; d < 3; d++) {
        uint32_t dw = dims[d][0], dh = dims[d][1];
        uint8_t *got = malloc((size_t)dw * dh * 4u);
        assert(got);
        render_layer_capture(m, layer, dw, dh, runs, 3, sample, got);
        uint32_t cw = rw < dw ? rw : dw;
        uint32_t ch = rh < dh ? rh : dh;
        uint64_t lit = 0, diff = 0;
        for (uint32_t y = 0; y < ch; y++) {
            for (uint32_t x = 0; x < cw; x++) {
                const uint8_t *a = ref + ((size_t)y * rw + x) * 4u;
                const uint8_t *b = got + ((size_t)y * dw + x) * 4u;
                if (a[3] > 0) lit++;
                if (memcmp(a, b, 4u) != 0) diff++;
            }
        }
        if (diff != 0) {
            fprintf(stderr, "target_px %ux%u mismatch: lit=%llu diff=%llu\n",
                    dw, dh, (unsigned long long)lit, (unsigned long long)diff);
        }
        if (!(lit > 1000u && diff == 0u)) part1_ok = false;
        free(got);
    }
    ui_metal_destroy(m);
    free(ref);

    // Part 2: A divergent mid-resize drawable (1490 vs 1500, beyond rounding tolerance) keeps
    // viewport_pt * scale projection, yet glyph_fs UV clamping must still prevent stale gutter
    // ink from bleeding into any glyph edge.
    const uint32_t dw = 1490u, dh = 920u;
    const char *padded = "  copenhagen theme  ";
    enum { NR = 120 };
    TextRun sweep[NR];
    memset(sweep, 0, sizeof(sweep));
    for (int i = 0; i < NR; i++) {
        sweep[i].rect = (blood_f32x4){ 10.0f + (float)i * 4.37f, 10.0f + (float)(i % 20) * 21.0f, 200.0f, 21.0f };
        sweep[i].byte_len = (uint32_t)strlen(padded);
        sweep[i].size_milli = 14u * 16u;
        sweep[i].rgba[0] = sweep[i].rgba[1] = sweep[i].rgba[2] = 255u;
        sweep[i].rgba[3] = 64u;
    }
    size_t dnb = (size_t)dw * dh * 4u;
    uint8_t *dirty_px = malloc(dnb);
    uint8_t *hollow_px = malloc(dnb);
    assert(dirty_px && hollow_px);

    CAMetalLayer *ld = [CAMetalLayer layer];
    ld.frame = CGRectMake(0, 0, W, H);
    UiMetal *md = ui_metal_create((__bridge void *)ld, W, H, 1.5f, false);
    assert(md);
    seed_atlas_with_glyph(md, "\xE2\x96\x88", 30.0f, 16); // solid U+2588
    ui_metal_resize(md, W, H, 2.0f);
    render_layer_capture(md, ld, dw, dh, sweep, NR, padded, dirty_px);
    ui_metal_destroy(md);

    CAMetalLayer *lh = [CAMetalLayer layer];
    lh.frame = CGRectMake(0, 0, W, H);
    UiMetal *mh = ui_metal_create((__bridge void *)lh, W, H, 1.5f, false);
    assert(mh);
    seed_atlas_with_glyph(mh, "\xE2\x96\xA1", 40.0f, 16); // hollow U+25A1
    ui_metal_resize(mh, W, H, 2.0f);
    render_layer_capture(mh, lh, dw, dh, sweep, NR, padded, hollow_px);
    ui_metal_destroy(mh);

    uint64_t bleed = 0, dlit = 0;
    for (size_t i = 0; i < dnb; i += 4u) {
        if (dirty_px[i + 3u] > 0) dlit++;
        if (memcmp(dirty_px + i, hollow_px + i, 4u) != 0) bleed++;
    }
    if (bleed != 0) {
        fprintf(stderr, "divergent drawable gutter bleed: lit=%llu bleed=%llu\n",
                (unsigned long long)dlit, (unsigned long long)bleed);
    }
    assert(part1_ok && dlit > 5000u && bleed == 0u);
    free(dirty_px);
    free(hollow_px);
}
static double render_subpx_glyph(UiMetal *m, float x_pt, float shift_pt, float loose,
                                 uint32_t pw, uint32_t ph, uint8_t *out, double *out_mass) {
    size_t nb = (size_t)pw * ph * 4u;
    TextRun tr = { .rect = { x_pt, 4.0f, 24.0f, 24.0f }, .byte_len = 1u, .size_milli = 14u * 16u,
                   .rgba = { 255u, 255u, 255u, 255u }, .shift = { shift_pt, 0.0f }, .loose = loose };
    assert(ui_metal_render_frame(m, NULL, 0, NULL, 0, NULL, 0, &tr, 1, (const uint8_t *)"n", 1u,
                                 NULL, 0, NULL, 0, NULL, 0, false, 0.0f, UI_METAL_OFFSCREEN) != 0);
    assert(ui_metal_read_pixels(m, out, nb) == nb);
    double sx = 0.0, sw = 0.0;
    for (uint32_t y = 0; y < ph; y++) {
        for (uint32_t x = 0; x < pw; x++) {
            uint8_t r = out[((size_t)y * pw + x) * 4u + 2u];
            if (r > 0u) { sx += (double)x * r; sw += r; }
        }
    }
    if (out_mass) *out_mass = sw;
    return sw > 0.0 ? sx / sw : -1.0;
}

static void test_glyph_subpixel_bins_and_rounding(void) {
    const uint32_t W = 40u, H = 32u;
    const float scales[2] = { 2.0f, 2.6f };
    for (int s = 0; s < 2; s++) {
        float sc = scales[s];
        uint32_t pw = (uint32_t)llround((double)W * sc), ph = (uint32_t)llround((double)H * sc);
        size_t nb = (size_t)pw * ph * 4u;
        UiMetal *m = ui_metal_create(NULL, W, H, sc, true);
        assert(m);
        uint8_t *bins[5] = { 0 };
        double cx[5] = { 0 }, mass[5] = { 0 };
        for (int b = 0; b < 5; b++) {
            bins[b] = malloc(nb);
            assert(bins[b]);
            float x_pt = (16.0f + 0.25f * (float)b + (s == 0 ? 0.0f : 0.01f)) / sc;
            cx[b] = render_subpx_glyph(m, x_pt, 0.0f, 0.0f, pw, ph, bins[b], &mass[b]);
            assert(mass[b] > 0.0 && fabs(mass[b] - mass[0]) < 0.15 * mass[0]);
        }
        int distinct = 0;
        for (int i = 0; i < 4; i++)
            for (int j = i + 1; j < 4; j++)
                if (memcmp(bins[i], bins[j], nb) != 0) distinct++;
        assert(distinct == 6);
        for (int b = 0; b < 4; b++) assert(cx[b + 1] > cx[b] + 0.05);
        assert(cx[3] - cx[0] > 0.50 && cx[3] - cx[0] < 0.95);
        for (uint32_t y = 0; y < ph; y++) // 17.0 px equals 16.0 px shifted right by 1 px
            assert(memcmp(bins[0] + (size_t)y * pw * 4u, bins[4] + ((size_t)y * pw + 1u) * 4u,
                          (size_t)(pw - 1u) * 4u) == 0);
        if (s == 0) {
            uint8_t *got = malloc(nb);
            assert(got);
            const struct { float x, sh; int want; } cases[] = {
                { 8.025f, 0.0f, 0 }, { 8.0625f, 0.0f, 1 }, { 8.10f, 0.0f, 1 },
                { 8.43f, 0.0f, 3 },  { 8.4375f, 0.0f, 4 }, { 8.45f, 0.0f, 4 },
                { -0.05f, 8.0f, 0 }, { -1e-20f, 8.0f, 0 }, { -0.10f, 8.5f, 3 },
            };
            for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
                (void)render_subpx_glyph(m, cases[i].x, cases[i].sh, 0.0f, pw, ph, got, NULL);
                assert(memcmp(got, bins[cases[i].want], nb) == 0);
            }
            double lcx = render_subpx_glyph(m, 8.45f, 0.0f, 1.0f, pw, ph, got, NULL);
            assert(fabs((lcx - cx[4]) - (-0.10)) < 0.08);
            double hm = 1.0;
            (void)render_subpx_glyph(m, 1e38f, 0.0f, 0.0f, pw, ph, got, &hm);
            assert(hm == 0.0);
            (void)render_subpx_glyph(m, -1e38f, 0.0f, 0.0f, pw, ph, got, &hm);
            assert(hm == 0.0);
            free(got);
        }
        for (int b = 0; b < 5; b++) free(bins[b]);
        ui_metal_destroy(m);
    }
}

static void test_panel_resizable_bounds_and_edges(void) {
    NSRect vf = NSMakeRect(0, 25, 1440, 875);
    NSSize mn = NSZeroSize, mx = NSZeroSize;
    NSRect lim = NSZeroRect;

    panel_resize_bounds(vf, 750, 460, 1.0f, &mn, &mx, &lim);
    assert(mn.width == 750.0 && mn.height == 460.0);
    assert(mx.width == 1408.0 && mx.height == 843.0);
    assert(NSMinX(lim) == 16.0 && NSMinY(lim) == 41.0);
    assert(NSMaxX(lim) == 1424.0 && NSMaxY(lim) == 884.0);

    // UI scale presets (90%, 115%, 130%) scale minSize while keeping screen maxSize in screen pt.
    panel_resize_bounds(vf, 750, 460, 0.9f, &mn, &mx, NULL);
    assert(mn.width == 675.0 && mn.height == 414.0 && mx.width == 1408.0);
    panel_resize_bounds(vf, 750, 460, 1.15f, &mn, &mx, NULL);
    assert(mn.width == round(750.0 * (double)1.15f) && mn.height == round(460.0 * (double)1.15f));
    panel_resize_bounds(vf, 750, 460, 1.3f, &mn, &mx, NULL);
    assert(mn.width == round(750.0 * (double)1.3f) && mn.height == round(460.0 * (double)1.3f));

    // Tiny screen never produces max < min.
    panel_resize_bounds(NSMakeRect(0, 0, 600, 400), 750, 460, 1.0f, &mn, &mx, NULL);
    assert(mx.width == 750.0 && mx.height == 460.0);

    // L-shaped edge/corner hit-testing (unflipped window coords: y = 0 bottom, y = h top).
    NSSize sz = NSMakeSize(750, 460);
    assert(panel_resize_edge_at(sz, NSMakePoint(375, 230)) == 0u);
    assert(panel_resize_edge_at(sz, NSMakePoint(14, 14)) == 0u);
    assert(panel_resize_edge_at(sz, NSMakePoint(14, 446)) == 0u);
    assert(panel_resize_edge_at(sz, NSMakePoint(736, 14)) == 0u);
    assert(panel_resize_edge_at(sz, NSMakePoint(4, 230)) == UI_EDGE_LEFT);
    assert(panel_resize_edge_at(sz, NSMakePoint(746, 230)) == UI_EDGE_RIGHT);
    assert(panel_resize_edge_at(sz, NSMakePoint(375, 456)) == UI_EDGE_TOP);
    assert(panel_resize_edge_at(sz, NSMakePoint(375, 4)) == UI_EDGE_BOTTOM);
    assert(panel_resize_edge_at(sz, NSMakePoint(-4, 230)) == UI_EDGE_LEFT);
    assert(panel_resize_edge_at(sz, NSMakePoint(-12, 230)) == 0u);
    assert(panel_resize_edge_at(sz, NSMakePoint(4, 14)) == (UI_EDGE_LEFT | UI_EDGE_BOTTOM));
    assert(panel_resize_edge_at(sz, NSMakePoint(14, 4)) == (UI_EDGE_LEFT | UI_EDGE_BOTTOM));
    assert(panel_resize_edge_at(sz, NSMakePoint(746, 12)) == (UI_EDGE_RIGHT | UI_EDGE_BOTTOM));
    assert(panel_resize_edge_at(sz, NSMakePoint(4, 448)) == (UI_EDGE_LEFT | UI_EDGE_TOP));
    assert(panel_resize_edge_at(sz, NSMakePoint(746, 456)) == (UI_EDGE_RIGHT | UI_EDGE_TOP));

    // Drag clamping (inward to min, outward to screen limit, opposite edge pinned).
    panel_resize_bounds(vf, 750, 460, 1.0f, &mn, &mx, &lim);
    NSRect start = NSMakeRect(345, 300, 750, 460);
    NSRect shrunk = panel_resize_frame_for_drag(start, UI_EDGE_RIGHT | UI_EDGE_BOTTOM, -200, 200, mn, mx, lim);
    assert(NSEqualRects(shrunk, start));
    NSRect grown_br = panel_resize_frame_for_drag(start, UI_EDGE_RIGHT | UI_EDGE_BOTTOM, 900, -900, mn, mx, lim);
    assert(NSMinX(grown_br) == 345.0 && NSMaxY(grown_br) == 760.0);
    assert(NSMaxX(grown_br) == 1424.0 && NSMinY(grown_br) == 41.0);
    NSRect grown_tl = panel_resize_frame_for_drag(start, UI_EDGE_LEFT | UI_EDGE_TOP, -900, 900, mn, mx, lim);
    assert(NSMaxX(grown_tl) == 1095.0 && NSMinY(grown_tl) == 300.0);
    assert(NSMinX(grown_tl) == 16.0 && NSMaxY(grown_tl) == 884.0);

    // Restore keeps saved top-center anchor on the same screen, or current top-center on another.
    NSRect restored = panel_resize_restore_frame(start, grown_br, true, NSMakeSize(750, 460), vf);
    assert(NSEqualRects(restored, start));
    NSRect other_vf = NSMakeRect(1440, 0, 1920, 1080);
    NSRect on_other = NSMakeRect(1800, 200, 1000, 600);
    NSRect restored_other = panel_resize_restore_frame(start, on_other, true, NSMakeSize(750, 460), other_vf);
    assert(NSMidX(restored_other) == NSMidX(on_other) && NSMaxY(restored_other) == NSMaxY(on_other));
    assert(NSWidth(restored_other) == 750.0 && NSHeight(restored_other) == 460.0);
}

static void test_panel_resizable_toggle_and_restore(void) {
    NSRect vf = NSMakeRect(0, 25, 1440, 875);
    const NSWindowStyleMask pmask = NSWindowStyleMaskBorderless |
        NSWindowStyleMaskNonactivatingPanel | NSWindowStyleMaskFullSizeContentView;
    // Start from a compact 56 pt panel centered at x = 345, top = 760.
    NSRect compact = NSMakeRect(345, 704, 750, 56);
    UiPanel *panel = [[UiPanel alloc] initWithContentRect:compact styleMask:pmask
                                                 backing:NSBackingStoreBuffered defer:NO];
    panel.opaque = NO;
    panel.backgroundColor = [NSColor clearColor];
    NSView *root = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 750, 56)];
    root.wantsLayer = YES;
    panel.contentView = root;

    MacShell s = {0};
    pthread_mutex_init(&s.mu, NULL);
    pthread_cond_init(&s.cv, NULL);
    s.tb.numer = 1;
    s.tb.denom = 1;
    s.is_panel = true;
    s.scale = 2.0f;
    s.ui_scale = 1.0f;
    s.w_pt = 750u;
    s.h_pt = 56u;
    s.window = panel;

    // Non-panel and overlay shells reject panel resizing.
    s.is_panel = false;
    assert(apply_panel_resizable(&s, true, 750, 460, vf) == 0u);
    s.is_panel = true;
    s.is_overlay = true;
    assert(apply_panel_resizable(&s, true, 750, 460, vf) == 0u);
    s.is_overlay = false;

    // Enable: adds NSWindowStyleMaskResizable without a titlebar, expands compact -> 750x460.
    assert(apply_panel_resizable(&s, true, 750, 460, vf) == 1u);
    assert(s.panel_resizable && s.has_saved_panel_frame);
    assert((panel.styleMask & NSWindowStyleMaskResizable) != 0);
    assert((panel.styleMask & NSWindowStyleMaskTitled) == 0);
    assert(panel.opaque == NO);
    assert(panel.minSize.width == 750.0 && panel.minSize.height == 460.0);
    assert(panel.maxSize.width == 1408.0 && panel.maxSize.height == 843.0);
    assert(NSEqualRects(panel.frame, NSMakeRect(345, 300, 750, 460)));
    assert(s.w_pt == 750u && s.h_pt == 460u);

    // Drag bottom-right corner outward past screen edge: clamps and queues EV_RESIZE.
    s.left_drag_owner = 3u;
    s.resize_edges = UI_EDGE_RIGHT | UI_EDGE_BOTTOM;
    s.resize_start_mouse = NSMakePoint(1095, 300);
    s.resize_start_frame = panel.frame;
    panel_step_resize_drag(&s, NSMakePoint(1900, -200), vf);
    assert(NSMaxX(panel.frame) == 1424.0 && NSMinY(panel.frame) == 41.0);
    assert(s.w_pt == 1079u && s.h_pt == 719u);
    assert(s.inbox_head != s.inbox_tail);
    HostEvent ev = s.inbox[s.inbox_head];
    assert(ev.kind == 2u && ev.a == 1079 * 16 && ev.b == 719 * 16);

    // Disable (even mid-drag): clears mask, minSize, drag latch, and restores top-center anchor.
    assert(apply_panel_resizable(&s, false, 750, 460, vf) == 1u);
    assert(!s.panel_resizable && !s.has_saved_panel_frame);
    assert(s.resize_edges == 0u && s.left_drag_owner == 0u);
    assert(s.min_w_pt == 0.0f && s.min_h_pt == 0.0f);
    assert((panel.styleMask & NSWindowStyleMaskResizable) == 0);
    assert(panel.minSize.width == 0.0 && panel.minSize.height == 0.0);
    assert(NSEqualRects(panel.frame, NSMakeRect(345, 300, 750, 460)));
    assert(s.w_pt == 750u && s.h_pt == 460u);

    // Repeated disable is a no-op and does not disturb a compact 56 pt frame.
    [panel setFrame:compact display:NO];
    s.h_pt = 56u;
    assert(apply_panel_resizable(&s, false, 750, 460, vf) == 1u);
    assert(NSEqualRects(panel.frame, compact) && s.h_pt == 56u);

    // Scaled (115%) enable sets scaled minSize and restores scaled frame centered on saved anchor.
    s.ui_scale = 1.15f;
    CGFloat sw = round(750.0 * (double)1.15f);
    CGFloat sh = round(460.0 * (double)1.15f);
    NSRect scaled_start = NSMakeRect(round(720.0 - sw * 0.5), 760.0 - sh, sw, sh);
    [panel setFrame:scaled_start display:NO];
    s.w_pt = 750u;
    s.h_pt = 460u;
    assert(apply_panel_resizable(&s, true, 750, 460, vf) == 1u);
    assert(panel.minSize.width == sw && panel.minSize.height == sh);
    s.left_drag_owner = 3u;
    s.resize_edges = UI_EDGE_RIGHT;
    s.resize_start_mouse = NSMakePoint(NSMaxX(scaled_start), 500);
    s.resize_start_frame = scaled_start;
    panel_step_resize_drag(&s, NSMakePoint(NSMaxX(scaled_start) + 230, 500), vf);
    assert(s.w_pt == 950u && s.h_pt == 460u);
    assert(apply_panel_resizable(&s, false, 750, 460, vf) == 1u);
    assert(NSEqualRects(panel.frame, scaled_start) && s.w_pt == 750u && s.h_pt == 460u);

    s.window = nil;
    pthread_cond_destroy(&s.cv);
    pthread_mutex_destroy(&s.mu);
}

#include "shell_mac_quit_test_cases.h"
#include "shell_mac_trim_test_cases.h"
int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication].activationPolicy = NSApplicationActivationPolicyProhibited;
        test_quit_lifecycle();
        test_reopen_summon_hotkey();
        test_accent_replacement_range();
        test_ime_ctrl_while_composing();
        test_emoji_text_polarity();
        test_glyph_target_px_and_gutter_clamp();
        test_glyph_subpixel_bins_and_rounding();
        test_panel_resizable_bounds_and_edges();
        test_panel_resizable_toggle_and_restore();
        test_metal_trim_and_hide_timer();
        printf("shell_mac_test: ok\n");
    }
    return 0;
}
