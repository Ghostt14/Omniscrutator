// Native macOS AVFoundation webcam capture, device enumeration, and unmirrored PNG snap for Switchblade.
// Binds live IOSurface-backed CVPixelBufferRef frames zero-copy onto libs/ui external texture slot 1
// (blood_mac_set_external_texture), and uploads synthesized BGRA8 previews in headless mode
// (blood_ui_upload_external_pixels). Never activates hardware in headless mode.
#import <Cocoa/Cocoa.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "camera_helpers.h"

static _Atomic bool g_camera_perm_prompt_active = false;
static const int64_t kCameraScanStaleMs = 1500LL;

bool gui2_camera_perm_prompt_active(void) {
    return atomic_load(&g_camera_perm_prompt_active);
}

@interface Gui2CameraBridge : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate, AVCaptureMetadataOutputObjectsDelegate> {
    pthread_mutex_t _mu;
    CVPixelBufferRef _latest_pb;
    uint8_t *_headless_buf;
    size_t _headless_cap;
    uint32_t _w;
    uint32_t _h;
    uint32_t _bpr;
    uint64_t _frame_gen;
    uint64_t _uploaded_gen;
    bool _clear_tex;
    // 0=Idle, 1=Live, 2=PermissionNeeded (system prompt up), 3=Denied, 4=NoCamera, 5=Starting,
    // 6=NeedsPermission (not determined; Switchblade shows its own primer first). Read without _mu.
    _Atomic uint32_t _atomic_status;
    NSInteger _device_idx;
    char _device_name[128];
    _Atomic bool _active;
    _Atomic bool _invalidated;
    _Atomic uint64_t _epoch;
    uint64_t _session_epoch; // accessed only on _queue
    NSArray<id<NSObject>> *_observers; // accessed only on _queue
    NSString *_scan_tsv;
    NSString *_scan_kind;
    NSString *_scan_payload;
    CGRect _scan_bounds;
    int64_t _scan_seen_ms;
    _Atomic bool _meta_has_barcodes;
    _Atomic bool _vision_busy;
    _Atomic int64_t _vision_last_ms;
    Gui2CameraFrameCb _frameCb;
    Gui2CameraPermCb _permCb;
    void *_cbCtx;
}
@property (nonatomic, strong) AVCaptureSession *session;
@property (nonatomic, strong) AVCaptureVideoDataOutput *output;
@property (nonatomic, strong) AVCaptureMetadataOutput *metaOutput;
@property (nonatomic, strong) dispatch_queue_t queue;
@property (nonatomic, strong) dispatch_queue_t metaQueue;
@end

@implementation Gui2CameraBridge

- (instancetype)initWithCallback:(Gui2CameraFrameCb)cb ctx:(void *)ctx {
    self = [super init];
    if (!self) return nil;
    pthread_mutex_init(&_mu, NULL);
    _frameCb = cb;
    _cbCtx = ctx;
    _queue = g2_serial_queue("switchblade.camera.frames", QOS_CLASS_UNSPECIFIED);
    _metaQueue = g2_serial_queue("switchblade.camera.meta", QOS_CLASS_USER_INITIATED);
    [self resetScanLocked];
    atomic_store(&_meta_has_barcodes, false);
    atomic_store(&_vision_busy, false);
    atomic_store(&_vision_last_ms, 0LL);
    atomic_store(&_atomic_status, 0u);
    _device_name[0] = 0;
    atomic_store(&_active, false);
    atomic_store(&_invalidated, false);
    atomic_store(&_epoch, 0uLL);
    _session_epoch = 0uLL;
    return self;
}

- (void)resetScanLocked {
    _scan_tsv = @"";
    _scan_kind = @"";
    _scan_payload = @"";
    _scan_bounds = CGRectZero;
    _scan_seen_ms = 0;
}

- (void)setStatus:(uint32_t)st {
    atomic_store(&_atomic_status, st);
}

- (void)setPermissionCallback:(Gui2CameraPermCb)cb {
    pthread_mutex_lock(&_mu);
    _permCb = cb;
    pthread_mutex_unlock(&_mu);
}

- (void)invalidate {
    if (atomic_exchange(&_invalidated, true)) return;
    pthread_mutex_lock(&_mu);
    atomic_fetch_add(&_epoch, 1uLL);
    atomic_store(&_active, false);
    _frameCb = NULL;
    _permCb = NULL;
    _cbCtx = NULL;
    [self setStatus:0u];
    pthread_mutex_unlock(&_mu);
    dispatch_queue_t q = _queue;
    __block AVCaptureSession *sess = nil;
    __block AVCaptureVideoDataOutput *out = nil;
    __block AVCaptureMetadataOutput *metaOut = nil;
    __block NSArray<id<NSObject>> *obs = nil;
    if (q) {
        dispatch_sync(q, ^{
            sess = self->_session;
            out = self->_output;
            metaOut = self->_metaOutput;
            obs = self->_observers;
            self->_session = nil;
            self->_output = nil;
            self->_metaOutput = nil;
            self->_observers = nil;
            self->_session_epoch = 0uLL;
            if (out) [out setSampleBufferDelegate:nil queue:NULL];
            if (metaOut) [metaOut setMetadataObjectsDelegate:nil queue:NULL];
        });
    } else {
        sess = _session; out = _output; metaOut = _metaOutput; obs = _observers;
        _session = nil; _output = nil; _metaOutput = nil; _observers = nil;
        _session_epoch = 0uLL;
    }
    camera_remove_observers(obs);
    if (_metaQueue) dispatch_sync(_metaQueue, ^{});
    camera_detach_session(q, sess, out, metaOut);
    [self clearFrameBuffer];
}

- (void)dealloc {
    if (!atomic_load(&_invalidated)) {
        atomic_store(&_invalidated, true);
        atomic_fetch_add(&_epoch, 1uLL);
        atomic_store(&_active, false);
        AVCaptureSession *sess = _session;
        AVCaptureVideoDataOutput *out = _output;
        AVCaptureMetadataOutput *metaOut = _metaOutput;
        _session = nil;
        _output = nil;
        _metaOutput = nil;
        camera_detach_session(_queue, sess, out, metaOut);
    }
    camera_remove_observers(_observers); _observers = nil;
    if (_latest_pb) {
        CVPixelBufferRelease(_latest_pb);
        _latest_pb = NULL;
    }
    free(_headless_buf);
    _headless_buf = NULL;
    pthread_mutex_destroy(&_mu);
}

- (void)clearFrameBufferLocked:(CVPixelBufferRef *)outPrev {
    *outPrev = _latest_pb;
    if (*outPrev) _clear_tex = true;
    _latest_pb = NULL;
    free(_headless_buf);
    _headless_buf = NULL;
    _headless_cap = 0;
    _w = 0; _h = 0; _bpr = 0;
    _uploaded_gen = _frame_gen;
    [self resetScanLocked];
}

- (void)clearFrameBuffer {
    CVPixelBufferRef prev = NULL;
    pthread_mutex_lock(&_mu);
    [self clearFrameBufferLocked:&prev];
    pthread_mutex_unlock(&_mu);
    if (prev) CVPixelBufferRelease(prev);
}

- (BOOL)deactivateIfEpoch:(uint64_t)ep status:(uint32_t)st clearName:(BOOL)clearName clearFrames:(BOOL)clearFrames {
    CVPixelBufferRef prev = NULL;
    BOOL matched = NO;
    pthread_mutex_lock(&_mu);
    if (atomic_load(&_epoch) == ep) {
        atomic_store(&_active, false);
        if (clearName) _device_name[0] = 0;
        if (clearFrames) [self clearFrameBufferLocked:&prev];
        [self setStatus:st];
        matched = YES;
    }
    pthread_mutex_unlock(&_mu);
    if (prev) CVPixelBufferRelease(prev);
    return matched;
}

- (void)synthesizeHeadlessPreviewForIndex:(NSInteger)idx epoch:(uint64_t)ep {
    uint32_t w = 0, h = 0, bpr = 0;
    size_t need = 0;
    uint8_t *buf = camera_synthesize_headless_bgra(idx, &w, &h, &bpr, &need);
    if (!buf) {
        [self deactivateIfEpoch:ep status:4u clearName:NO clearFrames:YES];
        return;
    }
    CVPixelBufferRef prev = NULL;
    pthread_mutex_lock(&_mu);
    if (atomic_load(&_epoch) == ep && atomic_load(&_active)) {
        prev = _latest_pb;
        _latest_pb = NULL;
        free(_headless_buf);
        _headless_buf = buf;
        _headless_cap = need;
        _w = w; _h = h; _bpr = bpr;
        _frame_gen++;
        [self resetScanLocked];
        _device_idx = idx % 2;
        snprintf(_device_name, sizeof(_device_name), "%s",
                 (_device_idx == 0) ? "Built-in Camera (Preview)" : "Continuity Camera (Preview)");
        [self setStatus:1u];
        buf = NULL;
    }
    pthread_mutex_unlock(&_mu);
    free(buf);
    if (prev) CVPixelBufferRelease(prev);
}

- (void)handleSessionLostForEpoch:(uint64_t)ep {
    if (!atomic_load(&_active)) return;
    if ([self deactivateIfEpoch:ep status:4u clearName:YES clearFrames:YES]) {
        [self scheduleTeardown];
        [self notifyFrame];
    }
}

- (void)observeSession:(AVCaptureSession *)sess device:(AVCaptureDevice *)dev epoch:(uint64_t)ep {
    camera_remove_observers(_observers);
    __weak Gui2CameraBridge *weakSelf = self;
    _observers = camera_observe_session_loss(sess, dev, ^{ [weakSelf handleSessionLostForEpoch:ep]; });
}

- (void)teardownSessionOnQueue {
    camera_remove_observers(_observers); _observers = nil;
    _session_epoch = 0uLL;
    if (_output) {
        [_output setSampleBufferDelegate:nil queue:NULL];
        _output = nil;
    }
    if (_metaOutput) {
        [_metaOutput setMetadataObjectsDelegate:nil queue:NULL];
        _metaOutput = nil;
    }
    atomic_store(&_meta_has_barcodes, false);
    if (_session) {
        if (_session.isRunning) [_session stopRunning];
        for (AVCaptureInput *inp in [_session.inputs copy]) [_session removeInput:inp];
        for (AVCaptureOutput *out in [_session.outputs copy]) [_session removeOutput:out];
        _session = nil;
    }
}

- (void)scheduleTeardown {
    if (!_queue) return;
    __weak Gui2CameraBridge *weakSelf = self;
    dispatch_async(_queue, ^{
        Gui2CameraBridge *s = weakSelf;
        if (!s) return;
        if (!atomic_load(&s->_active) || s->_session_epoch != atomic_load(&s->_epoch)) {
            [s teardownSessionOnQueue];
        }
    });
}

- (void)notifyFrame {
    Gui2CameraFrameCb cb = NULL;
    void *ctx = NULL;
    pthread_mutex_lock(&_mu);
    cb = _frameCb;
    ctx = _cbCtx;
    pthread_mutex_unlock(&_mu);
    if (cb) cb(ctx);
}

- (void)notifyPermission:(BOOL)granted {
    Gui2CameraPermCb cb = NULL;
    void *ctx = NULL;
    pthread_mutex_lock(&_mu);
    cb = _permCb;
    ctx = _cbCtx;
    pthread_mutex_unlock(&_mu);
    if (cb) cb(ctx, granted ? true : false);
}

- (uint32_t)startSessionWithDeviceIndex:(NSInteger)idx epoch:(uint64_t)ep {
    NSArray<AVCaptureDevice *> *devs = camera_discover_video_devices();
    if (devs.count == 0) {
        [self deactivateIfEpoch:ep status:4u clearName:YES clearFrames:YES];
        [self scheduleTeardown];
        return 4u;
    }
    NSInteger pick = idx % (NSInteger)devs.count;
    if (pick < 0) pick += (NSInteger)devs.count;
    AVCaptureDevice *dev = devs[(NSUInteger)pick];
    NSString *nameStr = camera_display_name(devs, (NSUInteger)pick);

    CVPixelBufferRef prev = NULL;
    pthread_mutex_lock(&_mu);
    if (atomic_load(&_epoch) != ep || atomic_load(&_invalidated)) {
        uint32_t cur = atomic_load(&_atomic_status);
        pthread_mutex_unlock(&_mu);
        return cur;
    }
    [self clearFrameBufferLocked:&prev];
    _device_idx = pick;
    g2_copy_tsv_field(nameStr, _device_name, sizeof(_device_name));
    [self setStatus:5u];
    atomic_store(&_active, true);
    pthread_mutex_unlock(&_mu);
    if (prev) CVPixelBufferRelease(prev);

    __weak Gui2CameraBridge *weakSelf = self;
    dispatch_async(_queue, ^{
        Gui2CameraBridge *s = weakSelf;
        if (!s || atomic_load(&s->_epoch) != ep || !atomic_load(&s->_active)) return;
        [s teardownSessionOnQueue];
        if (atomic_load(&s->_epoch) != ep || !atomic_load(&s->_active)) return;

        NSError *err = nil;
        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
        if (!input) {
            if ([s deactivateIfEpoch:ep status:4u clearName:NO clearFrames:NO]) [s notifyFrame];
            return;
        }
        if (atomic_load(&s->_epoch) != ep || !atomic_load(&s->_active)) return;

        AVCaptureSession *sess = nil;
        AVCaptureVideoDataOutput *out = nil;
        AVCaptureMetadataOutput *metaOut = nil;
        bool addedMeta = false;
        if (!camera_configure_session(input, s, s->_queue, s, s->_metaQueue, ep, &sess, &out, &metaOut, &addedMeta)) {
            if ([s deactivateIfEpoch:ep status:4u clearName:NO clearFrames:NO]) [s notifyFrame];
            return;
        }

        if (atomic_load(&s->_epoch) != ep || !atomic_load(&s->_active)) {
            camera_discard_unattached_session(sess, out, metaOut);
            return;
        }

        bool hasBarcodes = camera_enable_av_barcodes(metaOut, addedMeta);
        if (!hasBarcodes) metaOut = nil;

        if (atomic_load(&s->_epoch) != ep || !atomic_load(&s->_active)) {
            camera_discard_unattached_session(sess, out, metaOut);
            return;
        }

        atomic_store(&s->_meta_has_barcodes, hasBarcodes);
        s->_session = sess;
        s->_output = out;
        s->_metaOutput = hasBarcodes ? metaOut : nil;
        s->_session_epoch = ep;
        [s observeSession:sess device:dev epoch:ep];
        [sess startRunning];
        if (atomic_load(&s->_epoch) != ep || !atomic_load(&s->_active)) {
            [s teardownSessionOnQueue];
        }
    });
    return 5u;
}

- (uint32_t)startIndex:(NSInteger)idx headless:(BOOL)headless {
    CVPixelBufferRef prev = NULL;
    pthread_mutex_lock(&_mu);
    if (atomic_load(&_invalidated)) {
        pthread_mutex_unlock(&_mu);
        return 0u;
    }
    uint64_t ep = atomic_fetch_add(&_epoch, 1uLL) + 1uLL;
    if (headless) {
        atomic_store(&_active, true);
    } else {
        atomic_store(&_active, false);
        [self clearFrameBufferLocked:&prev];
    }
    pthread_mutex_unlock(&_mu);
    if (prev) CVPixelBufferRelease(prev);

    if (headless) {
        [self scheduleTeardown];
        [self synthesizeHeadlessPreviewForIndex:idx epoch:ep];
        return atomic_load(&_atomic_status);
    }
    AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (auth == AVAuthorizationStatusDenied || auth == AVAuthorizationStatusRestricted) {
        [self deactivateIfEpoch:ep status:3u clearName:NO clearFrames:YES];
        [self scheduleTeardown];
        return 3u;
    }
    if (auth == AVAuthorizationStatusNotDetermined) {
        [self deactivateIfEpoch:ep status:6u clearName:NO clearFrames:YES];
        [self scheduleTeardown];
        return 6u;
    }
    return [self startSessionWithDeviceIndex:idx epoch:ep];
}

- (uint32_t)requestPermission {
    if (atomic_load(&_invalidated)) return 0u;
    AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (auth != AVAuthorizationStatusNotDetermined) {
        uint32_t st = [self startHeadless:NO];
        [self notifyPermission:(auth == AVAuthorizationStatusAuthorized)];
        return st;
    }
    CVPixelBufferRef prev = NULL;
    pthread_mutex_lock(&_mu);
    if (atomic_load(&_invalidated)) {
        pthread_mutex_unlock(&_mu);
        return 0u;
    }
    uint64_t ep = atomic_fetch_add(&_epoch, 1uLL) + 1uLL;
    atomic_store(&_active, true);
    [self clearFrameBufferLocked:&prev];
    [self setStatus:2u];
    NSInteger idx = _device_idx;
    pthread_mutex_unlock(&_mu);
    if (prev) CVPixelBufferRelease(prev);
    [self scheduleTeardown];
    atomic_store(&g_camera_perm_prompt_active, true);
    __weak Gui2CameraBridge *weakSelf = self;
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
        dispatch_async(dispatch_get_main_queue(), ^{
            atomic_store(&g_camera_perm_prompt_active, false);
            Gui2CameraBridge *s = weakSelf;
            if (!s) return;
            BOOL startNow = NO;
            pthread_mutex_lock(&s->_mu);
            BOOL sameEpoch = (atomic_load(&s->_epoch) == ep);
            if (sameEpoch && atomic_load(&s->_active)) {
                if (granted) {
                    startNow = YES;
                } else {
                    atomic_store(&s->_active, false);
                    [s setStatus:3u];
                }
            } else if (!granted && sameEpoch) {
                [s setStatus:3u];
            }
            pthread_mutex_unlock(&s->_mu);
            if (startNow) [s startSessionWithDeviceIndex:idx epoch:ep];
            [s notifyPermission:granted];
            [s notifyFrame];
        });
    }];
    return 2u;
}

- (uint32_t)startHeadless:(BOOL)headless {
    pthread_mutex_lock(&_mu);
    NSInteger idx = _device_idx;
    pthread_mutex_unlock(&_mu);
    return [self startIndex:idx headless:headless];
}

- (void)stopAsync {
    CVPixelBufferRef prev = NULL;
    pthread_mutex_lock(&_mu);
    atomic_fetch_add(&_epoch, 1uLL);
    atomic_store(&_active, false);
    [self clearFrameBufferLocked:&prev];
    [self setStatus:0u];
    pthread_mutex_unlock(&_mu);
    if (prev) CVPixelBufferRelease(prev);
    [self scheduleTeardown];
}

- (uint32_t)switchDevice:(BOOL)headless {
    pthread_mutex_lock(&_mu);
    NSInteger next = _device_idx + 1;
    pthread_mutex_unlock(&_mu);
    return [self startIndex:next headless:headless];
}

- (uint32_t)selectDevice:(NSInteger)idx headless:(BOOL)headless {
    return [self startIndex:idx headless:headless];
}

- (uint64_t)listDevicesHeadless:(BOOL)headless out:(uint8_t *)out cap:(uint64_t)cap {
    if (!out || cap == 0) return 0uLL;
    NSArray<AVCaptureDevice *> *devs = headless ? @[] : camera_discover_video_devices();
    return g2_copy_utf8_out(camera_format_device_list(devs, headless), out, cap, false);
}

- (void)captureOutput:(AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection *)connection {
    (void)connection;
    uint64_t ep = camera_output_epoch(output);
    if (ep == 0uLL || !atomic_load(&_active) || atomic_load(&_epoch) != ep) return;
    CVImageBufferRef img = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!img) return;
    uint32_t w = (uint32_t)CVPixelBufferGetWidth(img);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(img);
    if (w == 0 || h == 0) return;

    CVPixelBufferRef retained = CVPixelBufferRetain(img);
    CVPixelBufferRef prev = NULL;
    bool published = false;
    pthread_mutex_lock(&_mu);
    if (atomic_load(&_active) && atomic_load(&_epoch) == ep) {
        prev = _latest_pb;
        _latest_pb = retained;
        _w = w;
        _h = h;
        _bpr = w * 4u;
        _frame_gen++;
        [self setStatus:1u];
        published = true;
    } else {
        prev = retained;
    }
    pthread_mutex_unlock(&_mu);
    if (prev) CVPixelBufferRelease(prev);

    if (published) {
        [self notifyFrame];
        if (!atomic_load(&_meta_has_barcodes) && atomic_load(&_active) && atomic_load(&_epoch) == ep) {
            int64_t now_ms = camera_now_ms();
            if (now_ms - atomic_load(&_vision_last_ms) >= 160 && !atomic_exchange(&_vision_busy, true)) {
                atomic_store(&_vision_last_ms, now_ms);
                CVPixelBufferRef vpb = CVPixelBufferRetain(img);
                __weak Gui2CameraBridge *weakSelf = self;
                dispatch_async(_metaQueue, ^{
                    @autoreleasepool {
                        Gui2CameraBridge *s = weakSelf;
                        if (s && atomic_load(&s->_active) && atomic_load(&s->_epoch) == ep) {
                            [s scanPixelBufferWithVision:vpb epoch:ep];
                        }
                        CVPixelBufferRelease(vpb);
                        if (s) atomic_store(&s->_vision_busy, false);
                    }
                });
            }
        }
    }
}

- (void)recordScanKind:(NSString *)kind payload:(NSString *)payload bounds:(CGRect)bounds epoch:(uint64_t)ep {
    if (kind.length == 0 || payload.length == 0 || !atomic_load(&_active) || atomic_load(&_epoch) != ep) return;
    CGRect clamped = CGRectZero;
    NSString *tsv = camera_format_scan_tsv(kind, payload, bounds, &clamped);
    bool wake = false;
    int64_t now_ms = camera_now_ms();
    pthread_mutex_lock(&_mu);
    if (atomic_load(&_active) && atomic_load(&_epoch) == ep) {
        bool was_stale = (_scan_tsv.length == 0 || _scan_seen_ms <= 0 || (now_ms - _scan_seen_ms) > kCameraScanStaleMs);
        bool text_changed = ![_scan_kind isEqualToString:kind] || ![_scan_payload isEqualToString:payload];
        bool box_moved = camera_bounds_moved(_scan_bounds, clamped.origin.x, clamped.origin.y, clamped.size.width, clamped.size.height);
        _scan_kind = [kind copy];
        _scan_payload = [payload copy];
        _scan_bounds = clamped;
        _scan_tsv = tsv;
        _scan_seen_ms = now_ms;
        wake = was_stale || text_changed || box_moved;
    }
    pthread_mutex_unlock(&_mu);
    if (wake) [self notifyFrame];
}

- (void)expireScanIfStaleForEpoch:(uint64_t)ep {
    bool cleared = false;
    int64_t now_ms = camera_now_ms();
    pthread_mutex_lock(&_mu);
    if (atomic_load(&_active) && atomic_load(&_epoch) == ep &&
        _scan_tsv.length > 0 && _scan_seen_ms > 0 && (now_ms - _scan_seen_ms) >= kCameraScanStaleMs) {
        [self resetScanLocked];
        cleared = true;
    }
    pthread_mutex_unlock(&_mu);
    if (cleared) [self notifyFrame];
}

- (void)captureOutput:(AVCaptureOutput *)output
didOutputMetadataObjects:(NSArray<__kindof AVMetadataObject *> *)metadataObjects
       fromConnection:(AVCaptureConnection *)connection {
    (void)connection;
    uint64_t ep = camera_output_epoch(output);
    if (ep == 0uLL || !atomic_load(&_active) || atomic_load(&_epoch) != ep) return;
    NSString *kind = nil, *val = nil;
    CGRect bounds = CGRectZero;
    if (camera_first_av_barcode(metadataObjects, &kind, &val, &bounds)) {
        [self recordScanKind:kind payload:val bounds:bounds epoch:ep];
    } else {
        [self expireScanIfStaleForEpoch:ep];
    }
}

- (void)scanPixelBufferWithVision:(CVPixelBufferRef)pb epoch:(uint64_t)ep {
    NSString *kind = nil, *val = nil;
    CGRect bounds = CGRectZero;
    if (camera_detect_vision_barcode(pb, &kind, &val, &bounds)) {
        [self recordScanKind:kind payload:val bounds:bounds epoch:ep];
    } else {
        [self expireScanIfStaleForEpoch:ep];
    }
}

- (int64_t)readScanOut:(uint8_t *)out cap:(uint64_t)cap {
    if (!out || cap == 0) return 0;
    NSString *snap = nil;
    int64_t now_ms = camera_now_ms();
    pthread_mutex_lock(&_mu);
    if (_scan_tsv.length > 0 && _scan_seen_ms > 0 && (now_ms - _scan_seen_ms) <= kCameraScanStaleMs) {
        snap = _scan_tsv;
    } else if (_scan_tsv.length > 0) {
        [self resetScanLocked];
    }
    pthread_mutex_unlock(&_mu);
    if (!snap || snap.length == 0) return 0;
    return (int64_t)g2_copy_utf8_out(snap, out, cap, true);
}

- (void)syncToHost:(uint64_t)host headless:(BOOL)headless {
    if (host == 0) return;
    if (headless) {
        uint8_t *copy = NULL;
        uint32_t w = 0, h = 0, bpr = 0;
        uint64_t gen = 0;
        pthread_mutex_lock(&_mu);
        if (_headless_buf && _w > 0 && _h > 0 && _frame_gen != _uploaded_gen) {
            w = _w; h = _h; bpr = _bpr; gen = _frame_gen;
            size_t sz = (size_t)bpr * h;
            copy = malloc(sz);
            if (copy) memcpy(copy, _headless_buf, sz);
        }
        pthread_mutex_unlock(&_mu);
        if (copy) {
            (void)blood_ui_upload_external_pixels(host, SWITCHBLADE_CAMERA_EXTERNAL_SLOT, copy, (uint64_t)bpr * h, w, h, bpr, PixelOrder_Bgra8);
            free(copy);
            pthread_mutex_lock(&_mu);
            _uploaded_gen = gen;
            pthread_mutex_unlock(&_mu);
        }
        return;
    }

    CVPixelBufferRef pb = NULL;
    uint64_t gen = 0;
    bool clearTex = false;
    pthread_mutex_lock(&_mu);
    if (_latest_pb && _w > 0 && _h > 0 && _frame_gen != _uploaded_gen) {
        pb = CVPixelBufferRetain(_latest_pb);
        gen = _frame_gen;
        _clear_tex = false;
    } else if (!_latest_pb && _clear_tex) {
        clearTex = true;
        _clear_tex = false;
    }
    pthread_mutex_unlock(&_mu);
    if (!pb) {
        if (clearTex) (void)blood_ui_clear_external_texture(host, SWITCHBLADE_CAMERA_EXTERNAL_SLOT);
        return;
    }

    camera_upload_pixel_buffer(host, pb);
    CVPixelBufferRelease(pb);
    pthread_mutex_lock(&_mu);
    _uploaded_gen = gen;
    pthread_mutex_unlock(&_mu);
}

- (uint64_t)dimensionsPacked {
    pthread_mutex_lock(&_mu);
    uint32_t w = _w > 0 ? _w : 1280u;
    uint32_t h = _h > 0 ? _h : 720u;
    pthread_mutex_unlock(&_mu);
    return ((uint64_t)w << 32) | (uint64_t)h;
}

- (uint32_t)statusCode {
    return atomic_load(&_atomic_status);
}

- (uint32_t)statusWithName:(char *)out cap:(uint64_t)cap {
    uint32_t st = atomic_load(&_atomic_status);
    if (out && cap > 0) {
        pthread_mutex_lock(&_mu);
        size_t n = g2_utf8_floor((const uint8_t *)_device_name, strlen(_device_name), (size_t)cap - 1);
        memcpy(out, _device_name, n);
        out[n] = 0;
        pthread_mutex_unlock(&_mu);
    }
    return st;
}

- (uint64_t)snapPhotoToDir:(NSString *)dir headless:(BOOL)headless outPath:(uint8_t *)out_path cap:(uint64_t)out_cap {
    uint32_t w = 0, h = 0, bpr = 0;
    uint8_t *copy = NULL;
    CVPixelBufferRef pb = NULL;

    pthread_mutex_lock(&_mu);
    if (headless) {
        if (_headless_buf && _w > 0 && _h > 0) {
            w = _w; h = _h; bpr = _bpr;
            size_t sz = (size_t)bpr * h;
            copy = malloc(sz);
            if (copy) memcpy(copy, _headless_buf, sz);
        }
    } else if (_latest_pb && _w > 0 && _h > 0) {
        pb = CVPixelBufferRetain(_latest_pb);
    }
    pthread_mutex_unlock(&_mu);

    if (pb) {
        copy = camera_copy_pixel_buffer_bgra(pb, &w, &h, &bpr);
        CVPixelBufferRelease(pb);
    }
    if (!copy || w == 0 || h == 0) {
        free(copy);
        return 0uLL;
    }

    NSString *fullPath = camera_snap_encode_and_save(copy, w, h, bpr, dir, headless);
    free(copy);
    return fullPath ? g2_copy_utf8_out(fullPath, out_path, out_cap, false) : 0uLL;
}

@end

void *gui2_camera_create(Gui2CameraFrameCb cb, void *ctx) {
    return (__bridge_retained void *)[[Gui2CameraBridge alloc] initWithCallback:cb ctx:ctx];
}

uint32_t gui2_camera_start(void *h, bool headless) {
    return h ? [(__bridge Gui2CameraBridge *)h startHeadless:headless ? YES : NO] : 0u;
}

void gui2_camera_stop(void *h) {
    if (h) [(__bridge Gui2CameraBridge *)h stopAsync];
}

uint32_t gui2_camera_switch(void *h, bool headless) {
    return h ? [(__bridge Gui2CameraBridge *)h switchDevice:headless ? YES : NO] : 0u;
}

uint32_t gui2_camera_select(void *h, uint64_t idx, bool headless) {
    return h ? [(__bridge Gui2CameraBridge *)h selectDevice:(NSInteger)idx headless:headless ? YES : NO] : 0u;
}

uint64_t gui2_camera_devices(void *h, bool headless, uint8_t *out, uint64_t cap) {
    return h ? [(__bridge Gui2CameraBridge *)h listDevicesHeadless:headless ? YES : NO out:out cap:cap] : 0uLL;
}

void gui2_camera_sync_to_host(void *h, uint64_t host, bool headless) {
    if (h && host != 0) [(__bridge Gui2CameraBridge *)h syncToHost:host headless:headless ? YES : NO];
}

uint32_t gui2_camera_status_code(void *h) {
    return h ? [(__bridge Gui2CameraBridge *)h statusCode] : 0u;
}

uint64_t gui2_camera_dimensions(void *h) {
    return h ? [(__bridge Gui2CameraBridge *)h dimensionsPacked] : ((1280uLL << 32) | 720uLL);
}

int64_t gui2_camera_scan_read(void *h, uint8_t *out, uint64_t cap) {
    return (h && out && cap > 0) ? [(__bridge Gui2CameraBridge *)h readScanOut:out cap:cap] : 0;
}

uint32_t gui2_camera_request_permission(void *h) {
    return h ? [(__bridge Gui2CameraBridge *)h requestPermission] : 0u;
}

void gui2_camera_set_permission_cb(void *h, Gui2CameraPermCb cb) {
    if (h) [(__bridge Gui2CameraBridge *)h setPermissionCallback:cb];
}

uint32_t gui2_camera_status(void *h, char *out, uint64_t cap) {
    return h ? [(__bridge Gui2CameraBridge *)h statusWithName:out cap:cap] : 0u;
}

uint64_t gui2_camera_snap(void *h, const uint8_t *dir, uint64_t dir_len, bool headless, uint8_t *out_path, uint64_t out_cap) {
    if (!h) return 0uLL;
    NSString *dirStr = g2_ns_from_utf8(dir, dir_len) ?: @"";
    return [(__bridge Gui2CameraBridge *)h snapPhotoToDir:dirStr headless:headless ? YES : NO outPath:out_path cap:out_cap];
}

void gui2_camera_destroy(void *h) {
    if (!h) return;
    Gui2CameraBridge *b = (__bridge_transfer Gui2CameraBridge *)h;
    [b invalidate];
}
