// Standalone headless unit tests for libs/switchblade_host/mac/camera_mac.m (#1879).
// Verifies that device disconnect, session runtime error, and session interruption clear the
// latest frame, clear the external texture slot on next sync, switch status to NoCamera (4),
// ignore unrelated devices and stale epochs, and leave stop/destroy clean.
// Never opens real camera hardware or requests camera permission.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror -mmacosx-version-min=15.0 \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework AVFoundation -framework CoreMedia -framework CoreVideo \
//     -framework IOSurface -framework ImageIO -framework UniformTypeIdentifiers -framework Vision \
//     tests/camera_mac_test.m -o /tmp/sb_camera_mac_test && /tmp/sb_camera_mac_test
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static _Atomic int g_set_tex_calls = 0;
static _Atomic int g_upload_calls = 0;
static _Atomic int g_clear_tex_calls = 0;
static _Atomic int g_frame_cb_calls = 0;

uint64_t blood_mac_set_external_texture(uint64_t host, uint64_t slot, uint64_t kind, uint64_t object, uint64_t flags) {
    (void)host; (void)slot; (void)kind; (void)object; (void)flags;
    atomic_fetch_add(&g_set_tex_calls, 1);
    return 1;
}

uint64_t blood_ui_upload_external_pixels(
    uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len,
    uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order
) {
    (void)host; (void)slot; (void)pixels; (void)pixels_len;
    (void)w; (void)h; (void)row_bytes; (void)order;
    atomic_fetch_add(&g_upload_calls, 1);
    return 1;
}

uint64_t blood_ui_clear_external_texture(uint64_t host, uint64_t slot) {
    (void)host; (void)slot;
    atomic_fetch_add(&g_clear_tex_calls, 1);
    return 1;
}

uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len, const uint8_t *data, uint64_t data_len) {
    (void)path; (void)path_len; (void)data; (void)data_len;
    return 0;
}

#include "camera_mac.m"

static void on_test_frame(void *ctx) {
    (void)ctx;
    atomic_fetch_add(&g_frame_cb_calls, 1);
}

@interface Gui2CameraBridge (TestHooks)
- (uint64_t)testBeginSession:(AVCaptureSession *)sess
                      output:(AVCaptureVideoDataOutput *)out
                      device:(AVCaptureDevice *)dev
                        name:(const char *)name;
- (bool)testHasLatestFrame;
- (void)testDrainQueue;
@end

@implementation Gui2CameraBridge (TestHooks)
- (uint64_t)testBeginSession:(AVCaptureSession *)sess
                      output:(AVCaptureVideoDataOutput *)out
                      device:(AVCaptureDevice *)dev
                        name:(const char *)name {
    CVPixelBufferRef prev = NULL;
    pthread_mutex_lock(&_mu);
    uint64_t ep = atomic_fetch_add(&_epoch, 1uLL) + 1uLL;
    [self clearFrameBufferLocked:&prev];
    snprintf(_device_name, sizeof(_device_name), "%s", name);
    [self setStatus:5u]; // Starting
    atomic_store(&_active, true);
    // Avoid kicking background Vision barcode scans on synthetic frames during the test.
    atomic_store(&_meta_has_barcodes, true);
    pthread_mutex_unlock(&_mu);
    if (prev) CVPixelBufferRelease(prev);

    camera_set_output_epoch(out, ep);
    dispatch_sync(self.queue, ^{
        [self teardownSessionOnQueue];
        atomic_store(&self->_meta_has_barcodes, true);
        self->_session = sess;
        self->_output = out;
        self->_session_epoch = ep;
        [self observeSession:sess device:dev epoch:ep];
    });
    return ep;
}

- (bool)testHasLatestFrame {
    pthread_mutex_lock(&_mu);
    bool has = (_latest_pb != NULL);
    pthread_mutex_unlock(&_mu);
    return has;
}

- (void)testDrainQueue {
    dispatch_sync(self.queue, ^{});
    dispatch_sync(self.metaQueue, ^{});
}
@end

static CMSampleBufferRef make_sample_buffer(void) {
    CVPixelBufferRef pb = NULL;
    CVReturn cr = CVPixelBufferCreate(kCFAllocatorDefault, 16, 16, kCVPixelFormatType_32BGRA, NULL, &pb);
    assert(cr == kCVReturnSuccess && pb != NULL);
    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus st = CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fmt);
    assert(st == noErr && fmt != NULL);
    CMSampleTimingInfo timing = {
        .duration = CMTimeMake(1, 30),
        .presentationTimeStamp = kCMTimeZero,
        .decodeTimeStamp = kCMTimeInvalid,
    };
    CMSampleBufferRef sb = NULL;
    st = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, NULL, NULL, fmt, &timing, &sb);
    assert(st == noErr && sb != NULL);
    CFRelease(fmt);
    CVPixelBufferRelease(pb);
    return sb;
}

static void push_frame(Gui2CameraBridge *b, AVCaptureVideoDataOutput *out) {
    CMSampleBufferRef sb = make_sample_buffer();
    AVCaptureConnection *conn = (AVCaptureConnection *)[[NSObject alloc] init];
    dispatch_sync(b.queue, ^{
        [b captureOutput:out didOutputSampleBuffer:sb fromConnection:conn];
    });
    CFRelease(sb);
}

static void reset_counts(void) {
    atomic_store(&g_set_tex_calls, 0);
    atomic_store(&g_upload_calls, 0);
    atomic_store(&g_clear_tex_calls, 0);
    atomic_store(&g_frame_cb_calls, 0);
}

static void test_disconnect_clears_frame_and_ignores_unrelated_device(void) {
    reset_counts();
    void *h = gui2_camera_create(on_test_frame, NULL);
    assert(h != NULL);
    Gui2CameraBridge *b = (__bridge Gui2CameraBridge *)h;
    AVCaptureSession *sess = [[AVCaptureSession alloc] init];
    AVCaptureVideoDataOutput *out = [[AVCaptureVideoDataOutput alloc] init];
    AVCaptureDevice *dev = (AVCaptureDevice *)[[NSObject alloc] init];
    AVCaptureDevice *otherDev = (AVCaptureDevice *)[[NSObject alloc] init];

    (void)[b testBeginSession:sess output:out device:dev name:"USB Camera"];
    assert(gui2_camera_status_code(h) == 5u);
    assert(![b testHasLatestFrame]);

    push_frame(b, out);
    assert(gui2_camera_status_code(h) == 1u);
    assert([b testHasLatestFrame]);
    gui2_camera_sync_to_host(h, 1, false);
    assert(atomic_load(&g_set_tex_calls) + atomic_load(&g_upload_calls) == 1);
    assert(atomic_load(&g_clear_tex_calls) == 0);

    // Unplugging a different camera must not affect the active session.
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    [nc postNotificationName:AVCaptureDeviceWasDisconnectedNotification object:otherDev];
    [b testDrainQueue];
    assert(gui2_camera_status_code(h) == 1u);
    assert([b testHasLatestFrame]);

    // Unplugging the active camera transitions to NoCamera (4), clears the frame and name, and notifies.
    int cb_before = atomic_load(&g_frame_cb_calls);
    [nc postNotificationName:AVCaptureDeviceWasDisconnectedNotification object:dev];
    [b testDrainQueue];
    char name[128] = "stale";
    assert(gui2_camera_status(h, name, sizeof(name)) == 4u);
    assert(name[0] == '\0');
    assert(![b testHasLatestFrame]);
    assert(atomic_load(&g_frame_cb_calls) > cb_before);

    // Snap has no frame to save or copy.
    uint8_t out_path[256] = {0};
    assert(gui2_camera_snap(h, (const uint8_t *)"", 0, false, out_path, sizeof(out_path)) == 0uLL);

    // Next sync clears the external texture slot once, not repeatedly.
    gui2_camera_sync_to_host(h, 1, false);
    gui2_camera_sync_to_host(h, 1, false);
    assert(atomic_load(&g_clear_tex_calls) == 1);

    // A late frame from the disconnected session must not revive Live status.
    push_frame(b, out);
    assert(gui2_camera_status_code(h) == 4u);
    assert(![b testHasLatestFrame]);

    // Leaving Camera view still ends in Idle (0).
    gui2_camera_stop(h);
    [b testDrainQueue];
    assert(gui2_camera_status_code(h) == 0u);

    gui2_camera_destroy(h);
}

static void test_runtime_error_and_interruption(void) {
    reset_counts();
    void *h = gui2_camera_create(on_test_frame, NULL);
    Gui2CameraBridge *b = (__bridge Gui2CameraBridge *)h;
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];

    // Runtime error while Starting (e.g. startRunning failure) must not hang on Starting.
    AVCaptureSession *s1 = [[AVCaptureSession alloc] init];
    AVCaptureVideoDataOutput *o1 = [[AVCaptureVideoDataOutput alloc] init];
    AVCaptureDevice *d1 = (AVCaptureDevice *)[[NSObject alloc] init];
    (void)[b testBeginSession:s1 output:o1 device:d1 name:"Cam 1"];
    NSError *err = [NSError errorWithDomain:AVFoundationErrorDomain code:AVErrorDeviceWasDisconnected userInfo:nil];
    [nc postNotificationName:AVCaptureSessionRuntimeErrorNotification
                      object:s1
                    userInfo:@{ AVCaptureSessionErrorKey: err }];
    [b testDrainQueue];
    assert(gui2_camera_status_code(h) == 4u);
    assert(![b testHasLatestFrame]);

    // Runtime error while Live clears the frame and sets NoCamera.
    AVCaptureSession *s2 = [[AVCaptureSession alloc] init];
    AVCaptureVideoDataOutput *o2 = [[AVCaptureVideoDataOutput alloc] init];
    AVCaptureDevice *d2 = (AVCaptureDevice *)[[NSObject alloc] init];
    (void)[b testBeginSession:s2 output:o2 device:d2 name:"Cam 2"];
    push_frame(b, o2);
    assert(gui2_camera_status_code(h) == 1u);
    [nc postNotificationName:AVCaptureSessionRuntimeErrorNotification object:s2];
    [b testDrainQueue];
    assert(gui2_camera_status_code(h) == 4u);
    assert(![b testHasLatestFrame]);

    // Interruption while Live clears the frame and sets NoCamera.
    AVCaptureSession *s3 = [[AVCaptureSession alloc] init];
    AVCaptureVideoDataOutput *o3 = [[AVCaptureVideoDataOutput alloc] init];
    AVCaptureDevice *d3 = (AVCaptureDevice *)[[NSObject alloc] init];
    (void)[b testBeginSession:s3 output:o3 device:d3 name:"Cam 3"];
    push_frame(b, o3);
    assert(gui2_camera_status_code(h) == 1u);
    [nc postNotificationName:AVCaptureSessionWasInterruptedNotification object:s3];
    [b testDrainQueue];
    assert(gui2_camera_status_code(h) == 4u);
    assert(![b testHasLatestFrame]);

    gui2_camera_destroy(h);
}

static void test_stale_epoch_and_destroy_cleanup(void) {
    reset_counts();
    __weak Gui2CameraBridge *weak_b = nil;
    @autoreleasepool {
        void *h = gui2_camera_create(on_test_frame, NULL);
        Gui2CameraBridge *b = (__bridge Gui2CameraBridge *)h;
        weak_b = b;
        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];

        AVCaptureSession *s1 = [[AVCaptureSession alloc] init];
        AVCaptureVideoDataOutput *o1 = [[AVCaptureVideoDataOutput alloc] init];
        AVCaptureDevice *d1 = (AVCaptureDevice *)[[NSObject alloc] init];
        (void)[b testBeginSession:s1 output:o1 device:d1 name:"Old Cam"];
        push_frame(b, o1);

        // Stop first, then post disconnect immediately before draining teardown: status must stay Idle.
        gui2_camera_stop(h);
        [nc postNotificationName:AVCaptureDeviceWasDisconnectedNotification object:d1];
        [nc postNotificationName:AVCaptureSessionRuntimeErrorNotification object:s1];
        [b testDrainQueue];
        assert(gui2_camera_status_code(h) == 0u);

        // Switch from s1 to s2; late notifications for s1/d1 must not disrupt s2.
        (void)[b testBeginSession:s1 output:o1 device:d1 name:"Old Cam"];
        AVCaptureSession *s2 = [[AVCaptureSession alloc] init];
        AVCaptureVideoDataOutput *o2 = [[AVCaptureVideoDataOutput alloc] init];
        AVCaptureDevice *d2 = (AVCaptureDevice *)[[NSObject alloc] init];
        (void)[b testBeginSession:s2 output:o2 device:d2 name:"New Cam"];
        push_frame(b, o2);
        [nc postNotificationName:AVCaptureDeviceWasDisconnectedNotification object:d1];
        [nc postNotificationName:AVCaptureSessionRuntimeErrorNotification object:s1];
        [b testDrainQueue];
        assert(gui2_camera_status_code(h) == 1u);
        assert([b testHasLatestFrame]);

        b = nil;
        gui2_camera_destroy(h);
        // Posting after destroy must be a harmless no-op.
        [nc postNotificationName:AVCaptureDeviceWasDisconnectedNotification object:d2];
        [nc postNotificationName:AVCaptureSessionRuntimeErrorNotification object:s2];
    }
    assert(weak_b == nil);
}

int main(void) {
    @autoreleasepool {
        test_disconnect_clears_frame_and_ignores_unrelated_device();
        test_runtime_error_and_interruption();
        test_stale_epoch_and_destroy_cleanup();
        printf("camera_mac_test: ok\n");
    }
    return 0;
}