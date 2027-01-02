// Switchblade Confetti: the Flood, blood on a transparent, click-through, non-activating full-screen panel
// above everything. A flood's instances are uploaded once; every display-link tick then draws them twice on
// the GPU (confetti_shaders.metal): one instanced pass adds the particles into a fluid field, and one
// full-screen pass shades that field as wet blood. Firing again while a flood is still up layers the new
// one into the same window. When the last flood's lifetime is up the display link is invalidated and the
// window, its drawables, its field and its buffers are released, so nothing ticks or lingers afterwards.
// Headless runs open no window: a proof frame is drawn onto the offscreen target through libs/ui's
// post-pass hook instead.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <string.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"
#include "confetti_shaders_msl.h"

// Mirrors CONFETTI_MAX_PARTICLES and the CONFETTI_FLAG_* bits in libs/switchblade_host/confetti.blood.
#define CONFETTI_MAX_INSTANCES 4096u
#define CONFETTI_REDUCED_FLAG  1u
#define CONFETTI_PROOF_FLAG    2u
// Floods layered in one window share one buffer of this many instances.
#define CONFETTI_LAYER_INSTANCES (3u * CONFETTI_MAX_INSTANCES)
// No flood outlives this many seconds, whatever its uniforms say.
#define CONFETTI_MAX_TOTAL_S   8.0f
// Past this many drawable pixels the fluid field is kept at half resolution.
#define CONFETTI_FULL_FIELD_PIXELS 9600000.0

// The two pipelines and the field sampler, built once per Metal device.
@interface SwitchbladeConfettiGPU : NSObject
@property(nonatomic, readonly) id<MTLDevice> device;
@property(nonatomic, readonly) id<MTLRenderPipelineState> field;
@property(nonatomic, readonly) id<MTLRenderPipelineState> composite;
@property(nonatomic, readonly) id<MTLSamplerState> sampler;
- (instancetype)initWithDevice:(id<MTLDevice>)dev;
- (id<MTLTexture>)fieldTextureForWidth:(NSUInteger)w height:(NSUInteger)h;
@end

@implementation SwitchbladeConfettiGPU

static id<MTLRenderPipelineState> confetti_pso(
    id<MTLDevice> dev,
    id<MTLLibrary> lib,
    NSString *vs_name,
    NSString *fs_name,
    MTLPixelFormat format,
    MTLBlendFactor dst_factor
) {
    id<MTLFunction> vs = [lib newFunctionWithName:vs_name];
    id<MTLFunction> fs = [lib newFunctionWithName:fs_name];
    if (!vs || !fs) return nil;
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.colorAttachments[0].pixelFormat = format;
    pd.colorAttachments[0].blendingEnabled = YES;
    pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    pd.colorAttachments[0].destinationRGBBlendFactor = dst_factor;
    pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    pd.colorAttachments[0].destinationAlphaBlendFactor = dst_factor;
    NSError *err = nil;
    return [dev newRenderPipelineStateWithDescriptor:pd error:&err];
}

- (instancetype)initWithDevice:(id<MTLDevice>)dev {
    self = [super init];
    if (!self || !dev) return nil;
    NSString *src = [[NSString alloc] initWithBytes:switchblade_confetti_shaders_msl
                                             length:sizeof(switchblade_confetti_shaders_msl) - 1
                                           encoding:NSUTF8StringEncoding];
    if (!src) return nil;
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) return nil;
    _device = dev;
    // The field adds up (one + one); the screen pass blends premultiplied color over what is there.
    _field = confetti_pso(dev, lib, @"confetti_field_vs", @"confetti_field_fs", MTLPixelFormatRG16Float, MTLBlendFactorOne);
    _composite = confetti_pso(dev, lib, @"confetti_screen_vs", @"confetti_composite_fs", MTLPixelFormatBGRA8Unorm_sRGB,
                              MTLBlendFactorOneMinusSourceAlpha);
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToZero;
    sd.tAddressMode = MTLSamplerAddressModeClampToZero;
    _sampler = [dev newSamplerStateWithDescriptor:sd];
    if (!_field || !_composite || !_sampler) return nil;
    return self;
}

// The fluid field for a w x h pixel target: full resolution, or half on very large targets.
- (id<MTLTexture>)fieldTextureForWidth:(NSUInteger)w height:(NSUInteger)h {
    if (w == 0 || h == 0) return nil;
    NSUInteger div = ((double)w * (double)h > CONFETTI_FULL_FIELD_PIXELS) ? 2 : 1;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Float
                                                                                  width:MAX(w / div, (NSUInteger)1)
                                                                                 height:MAX(h / div, (NSUInteger)1)
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    return [_device newTextureWithDescriptor:td];
}
@end

// One frame: the instanced field pass into "field_pass"'s texture, then the composite into "screen_pass"'s.
static void confetti_encode(
    SwitchbladeConfettiGPU *gpu,
    id<MTLCommandBuffer> cb,
    MTLRenderPassDescriptor *field_pass,
    MTLRenderPassDescriptor *screen_pass,
    id<MTLBuffer> instances,
    NSUInteger count,
    ConfettiUniforms u
) {
    id<MTLTexture> field = field_pass.colorAttachments[0].texture;
    u.field_du = 1.0f / (float)field.width;
    u.field_dv = 1.0f / (float)field.height;
    id<MTLRenderCommandEncoder> fe = [cb renderCommandEncoderWithDescriptor:field_pass];
    if (!fe) return;
    [fe setRenderPipelineState:gpu.field];
    [fe setCullMode:MTLCullModeNone];
    [fe setVertexBuffer:instances offset:0 atIndex:0];
    [fe setVertexBytes:&u length:sizeof(u) atIndex:1];
    [fe drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:count];
    [fe endEncoding];

    id<MTLRenderCommandEncoder> se = [cb renderCommandEncoderWithDescriptor:screen_pass];
    if (!se) return;
    [se setCullMode:MTLCullModeNone];
    [se setRenderPipelineState:gpu.composite];
    [se setFragmentBytes:&u length:sizeof(u) atIndex:1];
    [se setFragmentTexture:field atIndex:0];
    [se setFragmentSamplerState:gpu.sampler atIndex:0];
    [se drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [se endEncoding];
}

static MTLRenderPassDescriptor *confetti_pass(id<MTLTexture> target, MTLClearColor clear) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = target;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = clear;
    return rpd;
}

// ---------------------------------------------------------------------------------------------
// Live overlay (main thread only).

@interface SwitchbladeConfettiPanel : NSPanel
@end

@implementation SwitchbladeConfettiPanel
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

@interface SwitchbladeConfettiView : NSView
@end

@implementation SwitchbladeConfettiView
- (CALayer *)makeBackingLayer { return [CAMetalLayer layer]; }
- (BOOL)wantsUpdateLayer { return YES; }
- (NSView *)hitTest:(NSPoint)point {
    (void)point;
    return nil;
}
@end

@interface SwitchbladeConfettiCtrl : NSObject
- (BOOL)startOnScreen:(NSScreen *)screen particles:(NSData *)particles uniforms:(ConfettiUniforms)u;
- (void)stopNow;
@end

static SwitchbladeConfettiCtrl *g_confetti_live;
static SwitchbladeConfettiGPU  *g_confetti_gpu;

@implementation SwitchbladeConfettiCtrl {
    SwitchbladeConfettiPanel *_panel;
    CAMetalLayer             *_layer;
    CADisplayLink            *_link;
    id<MTLCommandQueue>       _queue;
    id<MTLBuffer>             _instances;
    MTLRenderPassDescriptor  *_fieldPass;
    MTLRenderPassDescriptor  *_screenPass;
    NSUInteger                _count;
    ConfettiUniforms          _u;
    NSRect                    _frame;
    CFTimeInterval            _start;
    float                     _elapsed;
    uint64_t                  _gen;
}

- (BOOL)buildPanel {
    SwitchbladeConfettiPanel *p = [[SwitchbladeConfettiPanel alloc]
        initWithContentRect:NSMakeRect(0, 0, 64, 64)
                  styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                    backing:NSBackingStoreBuffered
                      defer:NO];
    if (!p) return NO;
    g2_hud_panel_configure(p, NSScreenSaverWindowLevel, YES);
    p.hasShadow = NO;
    p.ignoresMouseEvents = YES;
    p.movable = NO;
    p.movableByWindowBackground = NO;
    p.restorable = NO;

    SwitchbladeConfettiView *view = [[SwitchbladeConfettiView alloc] initWithFrame:NSMakeRect(0, 0, 64, 64)];
    view.wantsLayer = YES;
    if (![view.layer isKindOfClass:[CAMetalLayer class]]) return NO;
    CAMetalLayer *layer = (CAMetalLayer *)view.layer;
    layer.device = g_confetti_gpu.device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
    layer.framebufferOnly = YES;
    layer.opaque = NO;
    layer.maximumDrawableCount = 2;
    CGColorSpaceRef p3 = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    if (p3) {
        layer.colorspace = p3;
        CGColorSpaceRelease(p3);
    }
    p.contentView = view;
    _panel = p;
    _layer = layer;
    return YES;
}

// The instances a new flood draws from: the ones still alive from the floods already on screen (when
// "layer" is set), then the new ones shifted to start now. Nil when they do not all fit.
- (id<MTLBuffer>)bufferAdding:(NSData *)particles count:(NSUInteger)n layer:(BOOL)layer total:(NSUInteger *)total {
    id<MTLBuffer> buf = [g_confetti_gpu.device newBufferWithLength:CONFETTI_LAYER_INSTANCES * sizeof(ConfettiParticle)
                                                           options:MTLResourceStorageModeShared];
    if (!buf) return nil;
    ConfettiParticle *dst = (ConfettiParticle *)buf.contents;
    NSUInteger kept = 0;
    if (layer) {
        const ConfettiParticle *old = (const ConfettiParticle *)_instances.contents;
        for (NSUInteger i = 0; i < _count; i++) {
            if (old[i].delay_s + old[i].life_s > _elapsed) dst[kept++] = old[i];
        }
        if (kept + n > CONFETTI_LAYER_INSTANCES) return nil;
    }
    memcpy(dst + kept, particles.bytes, n * sizeof(ConfettiParticle));
    if (layer) {
        for (NSUInteger i = kept; i < kept + n; i++) dst[i].delay_s += _elapsed;
    }
    *total = kept + n;
    return buf;
}

- (BOOL)startOnScreen:(NSScreen *)screen particles:(NSData *)particles uniforms:(ConfettiUniforms)u {
    NSUInteger n = particles.length / sizeof(ConfettiParticle);
    if (!screen || n == 0 || !g_confetti_gpu || !(u.total_s > 0.0f)) return NO;
    if (u.total_s > CONFETTI_MAX_TOTAL_S) u.total_s = CONFETTI_MAX_TOTAL_S;
    if (n > CONFETTI_MAX_INSTANCES) n = CONFETTI_MAX_INSTANCES;
    if (!_queue) _queue = [g_confetti_gpu.device newCommandQueue];
    if (!_queue) return NO;
    if (!_panel && ![self buildPanel]) return NO;

    // A flood fired while one is still up on the same screen joins it; anything else starts over.
    NSRect frame = screen.frame;
    BOOL layer = _link && _instances && _start > 0.0 && _elapsed < _u.total_s
        && NSEqualRects(frame, _frame) && ((u.flags | _u.flags) & CONFETTI_REDUCED_FLAG) == 0u;
    NSUInteger total = 0;
    id<MTLBuffer> buf = [self bufferAdding:particles count:n layer:layer total:&total];
    if (!buf && layer) {
        layer = NO;
        buf = [self bufferAdding:particles count:n layer:NO total:&total];
    }
    if (!buf) return NO;
    _instances = buf;
    _count = total;
    _gen++;
    if (layer) {
        // u.total_s is already capped to CONFETTI_MAX_TOTAL_S; extend the shared clock so this flood runs to completion.
        _u.total_s = fmaxf(_u.total_s, _elapsed + u.total_s);
        return YES;
    }
    _u = u;
    _start = 0.0;
    _elapsed = 0.0f;
    _frame = frame;

    CGFloat scale = fmin(fmax(screen.backingScaleFactor, 1.0), 2.0);
    [_panel setFrame:frame display:NO];
    _layer.contentsScale = scale;
    _layer.drawableSize = CGSizeMake(round(frame.size.width * scale), round(frame.size.height * scale));
    _u.scale = (float)(_layer.drawableSize.width / fmax((double)u.viewport_w, 1.0));
    id<MTLTexture> field = [g_confetti_gpu fieldTextureForWidth:(NSUInteger)_layer.drawableSize.width
                                                         height:(NSUInteger)_layer.drawableSize.height];
    if (!field) return NO;
    _fieldPass = confetti_pass(field, MTLClearColorMake(0.0, 0.0, 0.0, 0.0));
    _screenPass = confetti_pass(nil, MTLClearColorMake(0.0, 0.0, 0.0, 0.0));
    [_panel orderFrontRegardless];

    if (!_link) {
        _link = [_panel displayLinkWithTarget:self selector:@selector(onDisplayLink:)];
        _link.preferredFrameRateRange = CAFrameRateRangeMake(80.0f, 120.0f, 120.0f);
        [_link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
        NSNotificationCenter *ws = [[NSWorkspace sharedWorkspace] notificationCenter];
        [ws addObserver:self selector:@selector(onInterrupted:) name:NSWorkspaceScreensDidSleepNotification object:nil];
        [ws addObserver:self selector:@selector(onInterrupted:) name:NSWorkspaceWillSleepNotification object:nil];
        [[NSNotificationCenter defaultCenter] addObserver:self
                                                 selector:@selector(onInterrupted:)
                                                     name:NSApplicationDidChangeScreenParametersNotification
                                                   object:nil];
    }
    return YES;
}

- (void)onInterrupted:(NSNotification *)note {
    (void)note;
    [self finish];
}

- (void)onDisplayLink:(CADisplayLink *)link {
    CFTimeInterval now = link.targetTimestamp > 0.0 ? link.targetTimestamp : CACurrentMediaTime();
    if (_start <= 0.0) _start = now;
    float elapsed = (float)(now - _start);
    if (!(elapsed >= 0.0f) || elapsed >= _u.total_s) {
        [self finish];
        return;
    }
    _elapsed = elapsed;
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [_layer nextDrawable];
        id<MTLCommandBuffer> cb = drawable ? [_queue commandBuffer] : nil;
        if (!cb) return;
        ConfettiUniforms u = _u;
        u.elapsed_s = elapsed;
        _screenPass.colorAttachments[0].texture = drawable.texture;
        confetti_encode(g_confetti_gpu, cb, _fieldPass, _screenPass, _instances, _count, u);
        _screenPass.colorAttachments[0].texture = nil;
        [cb presentDrawable:drawable];
        [cb commit];
    }
}

- (void)stopTicking {
    @autoreleasepool {
        if (_link) {
            [_link invalidate];
            _link = nil;
        }
        [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self];
        [[NSNotificationCenter defaultCenter] removeObserver:self];
        [_panel orderOut:nil];
    }
}

- (void)releaseWindow {
    @autoreleasepool {
        CAMetalLayer *layer = _layer;
        _layer = nil;
        NSView *view = _panel.contentView;
        _panel.contentView = nil;
        if (layer) {
            // Drop the drawable pool right away even if AppKit or CoreAnimation briefly retains
            // the panel, view, or layer across a transaction.
            layer.contents = nil;
            layer.drawableSize = CGSizeMake(1.0, 1.0);
            layer.device = nil;
            [layer removeFromSuperlayer];
        }
        if (view) {
            view.wantsLayer = NO;
            view.layer = nil;
        }
        [_panel close];
        _panel = nil;
        _instances = nil;
        _fieldPass = nil;
        _screenPass = nil;
        _queue = nil;
        _count = 0;
        _start = 0.0;
        _elapsed = 0.0f;
    }
}

// The flood is over: stop ticking now, and release the window on the next main-queue turn, because
// AppKit must not lose a window from inside that window's own display-link callback.
- (void)finish {
    [self stopTicking];
    uint64_t gen = _gen;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            if (self->_gen != gen || self->_link) return;
            [self releaseWindow];
            if (g_confetti_live == self) g_confetti_live = nil;
        }
    });
}

- (void)stopNow {
    [self stopTicking];
    _gen++;
    [self releaseWindow];
}
@end

// The launcher's screen while it is showing, else the screen under the pointer, else the main screen.
static NSScreen *confetti_target_screen(uint64_t host) {
    NSWindow *win = (__bridge NSWindow *)blood_mac_nswindow(host);
    NSScreen *screen = win.isVisible ? win.screen : nil;
    if (!screen) {
        NSPoint mouse = [NSEvent mouseLocation];
        for (NSScreen *s in [NSScreen screens]) {
            if (NSMouseInRect(mouse, s.frame, NO)) {
                screen = s;
                break;
            }
        }
    }
    return screen ? screen : [NSScreen mainScreen];
}

static void confetti_fire_live(uint64_t host, NSData *particles, ConfettiUniforms u) {
    // Commands can run outside the event poll's autorelease pool; drain AppKit's temporary
    // references here so the panel, view, and Metal layer can be freed once the flood ends.
    @autoreleasepool {
        if (!g_confetti_gpu) {
            g_confetti_gpu = [[SwitchbladeConfettiGPU alloc] initWithDevice:MTLCreateSystemDefaultDevice()];
            if (!g_confetti_gpu) return;
        }
        if (!g_confetti_live) g_confetti_live = [[SwitchbladeConfettiCtrl alloc] init];
        if (![g_confetti_live startOnScreen:confetti_target_screen(host) particles:particles uniforms:u]) {
            [g_confetti_live stopNow];
            g_confetti_live = nil;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Headless proof frame. The post-pass runs on libs/ui's render thread under its post_pass_mu, so this
// state is only written while no pass is installed (blood_mac_set_post_pass(NULL) waits a running one out).

static bool                     g_proof_armed;
static uint64_t                 g_proof_host;
static NSData                  *g_proof_particles;
static ConfettiUniforms         g_proof_u;
static SwitchbladeConfettiGPU  *g_proof_gpu;
static id<MTLBuffer>            g_proof_instances;
static id<MTLTexture>           g_proof_field;

static void confetti_headless_post_pass(
    void *ctx,
    void *mtl_device,
    void *mtl_cmd_buf,
    void *mtl_target_tex,
    uint32_t w_pt,
    uint32_t h_pt,
    float scale
) {
    (void)ctx;
    (void)w_pt;
    (void)h_pt;
    (void)scale;
    if (!mtl_device || !mtl_cmd_buf || !mtl_target_tex || !g_proof_particles) return;
    @autoreleasepool {
        id<MTLDevice> dev = (__bridge id<MTLDevice>)mtl_device;
        id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)mtl_cmd_buf;
        id<MTLTexture> target = (__bridge id<MTLTexture>)mtl_target_tex;
        if (g_proof_gpu.device != dev) {
            g_proof_gpu = [[SwitchbladeConfettiGPU alloc] initWithDevice:dev];
            g_proof_instances = [dev newBufferWithBytes:g_proof_particles.bytes
                                                 length:g_proof_particles.length
                                                options:MTLResourceStorageModeShared];
            g_proof_field = nil;
        }
        if (!g_proof_gpu || !g_proof_instances || target.pixelFormat != MTLPixelFormatBGRA8Unorm_sRGB) return;
        if (!g_proof_field) g_proof_field = [g_proof_gpu fieldTextureForWidth:target.width height:target.height];
        if (!g_proof_field) return;
        ConfettiUniforms u = g_proof_u;
        u.scale = (float)target.width / fmaxf(u.viewport_w, 1.0f);
        confetti_encode(g_proof_gpu, cb, confetti_pass(g_proof_field, MTLClearColorMake(0.0, 0.0, 0.0, 0.0)),
                        confetti_pass(target, MTLClearColorMake(0.0, 0.0, 0.0, 1.0)), g_proof_instances,
                        g_proof_particles.length / sizeof(ConfettiParticle), u);
    }
}

static void confetti_disarm_proof(void) {
    if (!g_proof_armed) return;
    blood_mac_set_post_pass(g_proof_host, NULL, NULL);
    g_proof_armed = false;
    g_proof_host = 0;
    g_proof_particles = nil;
    g_proof_gpu = nil;
    g_proof_instances = nil;
    g_proof_field = nil;
}

// ---------------------------------------------------------------------------------------------

uint64_t switchblade_mac_confetti_fire(
    uint64_t host,
    const ConfettiParticle *particles,
    uint64_t particle_count,
    const ConfettiUniforms *uniforms,
    uint64_t uniform_count
) {
    if (host == 0 || !particles || particle_count == 0 || !uniforms || uniform_count == 0) return 0;
    ConfettiUniforms u = uniforms[0];
    if (!(u.viewport_w > 1.0f) || !(u.viewport_h > 1.0f) || !(u.total_s > 0.0f)) return 0;
    if (u.total_s > CONFETTI_MAX_TOTAL_S) u.total_s = CONFETTI_MAX_TOTAL_S;
    if (particle_count > CONFETTI_MAX_INSTANCES) particle_count = CONFETTI_MAX_INSTANCES;
    @autoreleasepool {
        NSData *copy = [NSData dataWithBytes:particles length:(NSUInteger)particle_count * sizeof(ConfettiParticle)];
        if (!copy) return 0;

        if ((u.flags & CONFETTI_PROOF_FLAG) != 0u) {
            // A frozen frame over the offscreen target: only ever in a headless run, never a window.
            if (!switchblade_desktop_is_headless() || switchblade_desktop_attached_host(host) == 0) return 0;
            confetti_disarm_proof();
            g_proof_particles = copy;
            g_proof_u = u;
            g_proof_host = host;
            g_proof_armed = true;
            blood_mac_set_post_pass(host, confetti_headless_post_pass, NULL);
            return 1;
        }

        if (switchblade_desktop_live_host(host) == 0) return 0;
        if ([NSThread isMainThread]) {
            confetti_fire_live(host, copy, u);
            return g_confetti_live ? 1 : 0;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            if (switchblade_desktop_live_host(host) != 0) confetti_fire_live(host, copy, u);
        });
        return 1;
    }
}

void switchblade_confetti_shutdown(uint64_t host) {
    @autoreleasepool {
        if (g_proof_armed && g_proof_host == host) confetti_disarm_proof();
        void (^stop)(void) = ^{
            @autoreleasepool {
                SwitchbladeConfettiCtrl *live = g_confetti_live;
                g_confetti_live = nil;
                [live stopNow];
            }
        };
        if ([NSThread isMainThread]) {
            stop();
        } else {
            dispatch_async(dispatch_get_main_queue(), stop);
        }
    }
}
