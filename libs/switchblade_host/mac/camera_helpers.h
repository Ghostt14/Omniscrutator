// Cohesive static helpers for Switchblade's macOS webcam capture (libs/switchblade_host/mac/camera_mac.m):
// output epoch tagging, barcode symbology mapping, session teardown, headless preview synthesis,
// pixel buffer upload/copy, and private PNG/TIFF snapshot encoding.
#pragma once
#import <Cocoa/Cocoa.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <Vision/Vision.h>
#import <objc/runtime.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

static const uint8_t kCameraOutputEpochKey = 0;

static inline int64_t camera_now_ms(void) {
    return (int64_t)(g2_mono_ns() / 1000000uLL);
}

static inline void camera_set_output_epoch(AVCaptureOutput *output, uint64_t ep) {
    if (!output) return;
    objc_setAssociatedObject(output, &kCameraOutputEpochKey, @(ep), OBJC_ASSOCIATION_COPY_NONATOMIC);
}

static inline uint64_t camera_output_epoch(AVCaptureOutput *output) {
    if (!output) return 0uLL;
    NSNumber *boxed = objc_getAssociatedObject(output, &kCameraOutputEpochKey);
    return boxed ? boxed.unsignedLongLongValue : 0uLL;
}

typedef struct {
    AVMetadataObjectType const __unsafe_unretained *av;
    VNBarcodeSymbology const __unsafe_unretained *vn;
    const char *kind;
} CameraBarcodeSym;

static const CameraBarcodeSym kCameraBarcodes[] = {
    { &AVMetadataObjectTypeQRCode,         &VNBarcodeSymbologyQR,         "QR" },
    { &AVMetadataObjectTypeEAN13Code,      &VNBarcodeSymbologyEAN13,      "EAN-13" },
    { &AVMetadataObjectTypeEAN8Code,       &VNBarcodeSymbologyEAN8,       "EAN-8" },
    { &AVMetadataObjectTypeUPCECode,       &VNBarcodeSymbologyUPCE,       "UPC-E" },
    { &AVMetadataObjectTypeCode128Code,    &VNBarcodeSymbologyCode128,    "CODE-128" },
    { &AVMetadataObjectTypeCode39Code,     &VNBarcodeSymbologyCode39,     "CODE-39" },
    { &AVMetadataObjectTypePDF417Code,     &VNBarcodeSymbologyPDF417,     "PDF417" },
    { &AVMetadataObjectTypeDataMatrixCode, &VNBarcodeSymbologyDataMatrix, "DATA-MATRIX" },
    { &AVMetadataObjectTypeAztecCode,      &VNBarcodeSymbologyAztec,      "AZTEC" },
};
#define CAMERA_BARCODE_COUNT (sizeof(kCameraBarcodes) / sizeof(kCameraBarcodes[0]))

static inline NSString *camera_kind_from_av(AVMetadataObjectType t) {
    for (size_t i = 0; i < CAMERA_BARCODE_COUNT; i++) {
        if ([t isEqualToString:*kCameraBarcodes[i].av]) return @(kCameraBarcodes[i].kind);
    }
    return @"CODE";
}

static inline NSString *camera_kind_from_vn(VNBarcodeSymbology s) {
    for (size_t i = 0; i < CAMERA_BARCODE_COUNT; i++) {
        if ([s isEqualToString:*kCameraBarcodes[i].vn]) return @(kCameraBarcodes[i].kind);
    }
    return @"CODE";
}

static inline NSArray<AVMetadataObjectType> *camera_supported_av_barcodes(NSArray<AVMetadataObjectType> *avail) {
    NSMutableArray<AVMetadataObjectType> *supported = [NSMutableArray arrayWithCapacity:CAMERA_BARCODE_COUNT];
    for (size_t i = 0; i < CAMERA_BARCODE_COUNT; i++) {
        AVMetadataObjectType t = *kCameraBarcodes[i].av;
        if ([avail containsObject:t]) [supported addObject:t];
    }
    return supported;
}

static inline NSArray<VNBarcodeSymbology> *camera_vn_barcodes(void) {
    static NSArray<VNBarcodeSymbology> *vnSyms = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSMutableArray<VNBarcodeSymbology> *arr = [NSMutableArray arrayWithCapacity:CAMERA_BARCODE_COUNT];
        for (size_t i = 0; i < CAMERA_BARCODE_COUNT; i++) [arr addObject:*kCameraBarcodes[i].vn];
        vnSyms = [arr copy];
    });
    return vnSyms;
}

static inline void camera_discard_unattached_session(
    AVCaptureSession *sess,
    AVCaptureVideoDataOutput *out,
    AVCaptureMetadataOutput *metaOut
) {
    if (out) [out setSampleBufferDelegate:nil queue:NULL];
    if (metaOut) [metaOut setMetadataObjectsDelegate:nil queue:NULL];
    if (!sess) return;
    for (AVCaptureInput *inp in [sess.inputs copy]) [sess removeInput:inp];
    for (AVCaptureOutput *o in [sess.outputs copy]) [sess removeOutput:o];
}

static inline void camera_detach_session(
    dispatch_queue_t q,
    AVCaptureSession *sess,
    AVCaptureVideoDataOutput *out,
    AVCaptureMetadataOutput *metaOut
) {
    if (out) [out setSampleBufferDelegate:nil queue:NULL];
    if (metaOut) [metaOut setMetadataObjectsDelegate:nil queue:NULL];
    if (!sess) return;
    dispatch_block_t stop = ^{
        if (sess.isRunning) [sess stopRunning];
        for (AVCaptureInput *inp in [sess.inputs copy]) [sess removeInput:inp];
        for (AVCaptureOutput *o in [sess.outputs copy]) [sess removeOutput:o];
    };
    dispatch_async(q ?: dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), stop);
}

static inline NSArray<id<NSObject>> *camera_observe_session_loss(
    AVCaptureSession *sess,
    AVCaptureDevice *dev,
    void (^on_loss)(void)
) {
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    NSMutableArray<id<NSObject>> *tokens = [NSMutableArray arrayWithCapacity:3];
    void (^handler)(NSNotification *) = ^(NSNotification *note) {
        (void)note;
        if (on_loss) on_loss();
    };
    if (dev) {
        [tokens addObject:[nc addObserverForName:AVCaptureDeviceWasDisconnectedNotification
                                          object:dev queue:nil usingBlock:handler]];
    }
    if (sess) {
        [tokens addObject:[nc addObserverForName:AVCaptureSessionRuntimeErrorNotification
                                          object:sess queue:nil usingBlock:handler]];
        [tokens addObject:[nc addObserverForName:AVCaptureSessionWasInterruptedNotification
                                          object:sess queue:nil usingBlock:handler]];
    }
    return [tokens copy];
}

static inline void camera_remove_observers(NSArray<id<NSObject>> *tokens) {
    if (tokens.count == 0) return;
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    for (id<NSObject> tok in tokens) [nc removeObserver:tok];
}

static inline NSString *camera_display_name(NSArray<AVCaptureDevice *> *devs, NSUInteger idx) {
    NSString *raw = (idx < devs.count && devs[idx].localizedName.length > 0)
        ? devs[idx].localizedName : @"Camera";
    NSString *base = [raw stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
    NSUInteger total = 0, occ = 0;
    for (NSUInteger i = 0; i < devs.count; i++) {
        NSString *other = (devs[i].localizedName.length > 0) ? devs[i].localizedName : @"Camera";
        other = [other stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
        if ([other isEqualToString:base]) {
            total++;
            if (i <= idx) occ++;
        }
    }
    return (total > 1) ? [NSString stringWithFormat:@"%@ (%lu)", base, (unsigned long)occ] : base;
}

static inline uint8_t *camera_synthesize_headless_bgra(
    NSInteger idx,
    uint32_t *out_w,
    uint32_t *out_h,
    uint32_t *out_bpr,
    size_t *out_cap
) {
    const uint32_t w = 640u, h = 360u, bpr = w * 4u;
    size_t need = (size_t)bpr * h;
    uint8_t *buf = malloc(need);
    if (!buf) return NULL;
    float tint_r = (idx % 2 == 0) ? 1.00f : 1.06f;
    float tint_b = (idx % 2 == 0) ? 1.08f : 0.98f;
    for (uint32_t y = 0; y < h; y++) {
        float ny = (float)y / (float)(h - 1u);
        for (uint32_t x = 0; x < w; x++) {
            float nx = (float)x / (float)(w - 1u);
            float dx = (nx - 0.5f) * 1.77f;
            float dy = ny - 0.44f;
            float r2 = dx * dx + dy * dy;
            float glow = expf(-r2 * 2.3f);
            float head = expf(-((dx * dx) + (ny - 0.38f) * (ny - 0.38f)) * 42.0f);
            float sh = expf(-((dx * dx * 0.35f) + (ny - 0.88f) * (ny - 0.88f)) * 12.0f);
            float luma = 20.0f + glow * 38.0f + head * 26.0f + sh * 20.0f;
            bool grid = (x == w / 3 || x == (w * 2) / 3 || y == h / 3 || y == (h * 2) / 3);
            if (grid) luma += 10.0f;
            uint8_t b = (uint8_t)fminf(255.0f, luma * tint_b);
            uint8_t g = (uint8_t)fminf(255.0f, luma * 1.02f);
            uint8_t r = (uint8_t)fminf(255.0f, luma * tint_r);
            size_t off = (size_t)y * bpr + (size_t)x * 4u;
            buf[off + 0] = b;
            buf[off + 1] = g;
            buf[off + 2] = r;
            buf[off + 3] = 255u;
        }
    }
    *out_w = w;
    *out_h = h;
    *out_bpr = bpr;
    *out_cap = need;
    return buf;
}

static inline void camera_upload_pixel_buffer(uint64_t host, CVPixelBufferRef pb) {
    bool bound = false;
    if (CVPixelBufferGetIOSurface(pb) != NULL) {
        bound = blood_mac_set_external_texture(
            host,
            SWITCHBLADE_CAMERA_EXTERNAL_SLOT,
            ExternalSource_PixelBuffer,
            (uint64_t)(uintptr_t)pb,
            0u
        ) == 1u;
    }
    if (!bound && CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
        size_t bpr = CVPixelBufferGetBytesPerRow(pb);
        size_t w = CVPixelBufferGetWidth(pb);
        size_t h = CVPixelBufferGetHeight(pb);
        if (base && w > 0 && h > 0 && bpr >= w * 4u) {
            (void)blood_ui_upload_external_pixels(
                host,
                SWITCHBLADE_CAMERA_EXTERNAL_SLOT,
                base,
                (uint64_t)bpr * (uint64_t)h,
                (uint64_t)w,
                (uint64_t)h,
                (uint64_t)bpr,
                PixelOrder_Bgra8
            );
        }
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    }
}

static inline uint8_t *camera_copy_pixel_buffer_bgra(
    CVPixelBufferRef pb,
    uint32_t *out_w,
    uint32_t *out_h,
    uint32_t *out_bpr
) {
    uint8_t *copy = NULL;
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
        uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
        size_t src_bpr = CVPixelBufferGetBytesPerRow(pb);
        const uint8_t *src = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
        uint32_t bpr = w * 4u;
        if (src && w > 0 && h > 0 && src_bpr >= (size_t)bpr) {
            copy = malloc((size_t)bpr * h);
            if (copy) {
                for (uint32_t y = 0; y < h; y++) {
                    memcpy(copy + (size_t)y * bpr, src + (size_t)y * src_bpr, bpr);
                }
                *out_w = w;
                *out_h = h;
                *out_bpr = bpr;
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    }
    return copy;
}

static inline NSString *camera_snap_encode_and_save(
    const uint8_t *copy,
    uint32_t w,
    uint32_t h,
    uint32_t bpr,
    NSString *dir,
    BOOL headless
) {
    size_t sz = (size_t)bpr * h;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, copy, sz, NULL);
    CGImageRef cg = CGImageCreate(
        w, h, 8, 32, bpr, cs,
        (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst),
        prov, NULL, false, kCGRenderingIntentDefault
    );

    NSMutableData *pngData = g2_encode_cgimage(cg, (__bridge CFStringRef)UTTypePNG.identifier);
    NSMutableData *tiffData = g2_encode_cgimage(cg, (__bridge CFStringRef)UTTypeTIFF.identifier);
    if (cg) CGImageRelease(cg);
    if (prov) CGDataProviderRelease(prov);
    if (cs) CGColorSpaceRelease(cs);

    if (pngData.length == 0) return nil;

    if (!headless) {
        NSPasteboard *pb_sys = [NSPasteboard generalPasteboard];
        [pb_sys clearContents];
        [pb_sys setData:pngData forType:NSPasteboardTypePNG];
        if (tiffData.length > 0) [pb_sys setData:tiffData forType:NSPasteboardTypeTIFF];
    }

    NSString *fullPath = @"clipboard";
    if (!headless && dir.length > 0) {
        NSFileManager *fm = [NSFileManager defaultManager];
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        char base[64];
        snprintf(base, sizeof(base), "Switchblade-%04d-%02d-%02d-%02d%02d%02d",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        NSString *candidate = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.png", base]];
        for (int suffix = 2; suffix <= 999 && [fm fileExistsAtPath:candidate]; suffix++) {
            candidate = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%s-%d.png", base, suffix]];
        }
        const char *fs_path = candidate.fileSystemRepresentation;
        if (!fs_path || fs_path[0] == '\0') return nil;
        uint64_t wrote = switchblade_mac_write_private_file(
            (const uint8_t *)fs_path, (uint64_t)strlen(fs_path),
            (const uint8_t *)pngData.bytes, (uint64_t)pngData.length);
        if (wrote != 1uLL) return nil;
        fullPath = candidate;
    }
    return fullPath;
}

static inline NSArray<AVCaptureDevice *> *camera_discover_video_devices(void) {
    NSMutableArray<AVCaptureDeviceType> *types = [NSMutableArray arrayWithObjects:
        AVCaptureDeviceTypeBuiltInWideAngleCamera,
        AVCaptureDeviceTypeExternal,
        nil];
    if (@available(macOS 14.0, *)) {
        [types addObject:AVCaptureDeviceTypeContinuityCamera];
    }
    AVCaptureDeviceDiscoverySession *disc =
        [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
                                                               mediaType:AVMediaTypeVideo
                                                                position:AVCaptureDevicePositionUnspecified];
    return disc.devices ?: @[];
}

static inline NSString *camera_format_device_list(NSArray<AVCaptureDevice *> *devs, BOOL headless) {
    if (headless) return @"Built-in Camera (Preview)\nContinuity Camera (Preview)";
    NSMutableString *joined = [NSMutableString string];
    for (NSUInteger i = 0; i < devs.count; i++) {
        if (i > 0) [joined appendString:@"\n"];
        [joined appendString:camera_display_name(devs, i)];
    }
    return joined;
}

static inline bool camera_configure_session(
    AVCaptureDeviceInput *input,
    id<AVCaptureVideoDataOutputSampleBufferDelegate> vidDelegate,
    dispatch_queue_t vidQueue,
    id<AVCaptureMetadataOutputObjectsDelegate> metaDelegate,
    dispatch_queue_t metaQueue,
    uint64_t ep,
    AVCaptureSession * __strong *outSess,
    AVCaptureVideoDataOutput * __strong *outVid,
    AVCaptureMetadataOutput * __strong *outMeta,
    bool *outAddedMeta
) {
    AVCaptureSession *sess = [[AVCaptureSession alloc] init];
    [sess beginConfiguration];
    if ([sess canSetSessionPreset:AVCaptureSessionPreset1280x720]) {
        sess.sessionPreset = AVCaptureSessionPreset1280x720;
    }
    BOOL addedIn = [sess canAddInput:input];
    if (addedIn) [sess addInput:input];

    AVCaptureVideoDataOutput *out = [[AVCaptureVideoDataOutput alloc] init];
    out.alwaysDiscardsLateVideoFrames = YES;
    out.videoSettings = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    camera_set_output_epoch(out, ep);
    [out setSampleBufferDelegate:vidDelegate queue:vidQueue];
    BOOL addedOut = [sess canAddOutput:out];
    if (addedOut) [sess addOutput:out];

    AVCaptureMetadataOutput *metaOut = [[AVCaptureMetadataOutput alloc] init];
    camera_set_output_epoch(metaOut, ep);
    [metaOut setMetadataObjectsDelegate:metaDelegate queue:metaQueue];
    BOOL addedMeta = [sess canAddOutput:metaOut];
    if (addedMeta) [sess addOutput:metaOut];
    [sess commitConfiguration];

    if (!addedIn || !addedOut) {
        camera_discard_unattached_session(sess, out, metaOut);
        return false;
    }
    *outSess = sess;
    *outVid = out;
    *outMeta = metaOut;
    *outAddedMeta = addedMeta ? true : false;
    return true;
}

static inline bool camera_bounds_moved(CGRect prev, double bx, double by, double bw, double bh) {
    return fabsf((float)(prev.origin.x - bx)) > 0.005f ||
           fabsf((float)(prev.origin.y - by)) > 0.005f ||
           fabsf((float)(prev.size.width - bw)) > 0.005f ||
           fabsf((float)(prev.size.height - bh)) > 0.005f;
}

static inline bool camera_first_av_barcode(
    NSArray<__kindof AVMetadataObject *> *objects,
    NSString * __strong *outKind,
    NSString * __strong *outPayload,
    CGRect *outBounds
) {
    for (AVMetadataObject *obj in objects) {
        if ([obj isKindOfClass:[AVMetadataMachineReadableCodeObject class]]) {
            AVMetadataMachineReadableCodeObject *code = (AVMetadataMachineReadableCodeObject *)obj;
            NSString *val = code.stringValue;
            if (val.length > 0) {
                *outKind = camera_kind_from_av(code.type);
                *outPayload = val;
                *outBounds = code.bounds;
                return true;
            }
        }
    }
    return false;
}

static inline bool camera_detect_vision_barcode(
    CVPixelBufferRef pb,
    NSString * __strong *outKind,
    NSString * __strong *outPayload,
    CGRect *outBounds
) {
    VNDetectBarcodesRequest *req = [[VNDetectBarcodesRequest alloc] init];
    req.symbologies = camera_vn_barcodes();
    VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCVPixelBuffer:pb options:@{}];
    NSError *err = nil;
    if (![handler performRequests:@[req] error:&err]) return false;
    for (VNBarcodeObservation *obs in req.results) {
        NSString *val = obs.payloadStringValue;
        if (val.length > 0) {
            CGRect bb = obs.boundingBox;
            *outKind = camera_kind_from_vn(obs.symbology);
            *outPayload = val;
            *outBounds = CGRectMake(bb.origin.x, 1.0 - bb.origin.y - bb.size.height, bb.size.width, bb.size.height);
            return true;
        }
    }
    return false;
}

static inline bool camera_enable_av_barcodes(AVCaptureMetadataOutput *metaOut, bool addedMeta) {
    if (addedMeta) {
        NSArray<AVMetadataObjectType> *supported =
            camera_supported_av_barcodes(metaOut.availableMetadataObjectTypes ?: @[]);
        if (supported.count > 0) {
            metaOut.metadataObjectTypes = supported;
            return true;
        }
    }
    [metaOut setMetadataObjectsDelegate:nil queue:NULL];
    return false;
}

static inline NSString *camera_format_scan_tsv(NSString *kind, NSString *payload, CGRect bounds, CGRect *outClamped) {
    double bx = g2_clamp01(bounds.origin.x);
    double by = g2_clamp01(bounds.origin.y);
    double bw = g2_clamp01(bounds.size.width);
    double bh = g2_clamp01(bounds.size.height);
    *outClamped = CGRectMake(bx, by, bw, bh);
    return [NSString stringWithFormat:@"%@\t%@\t%.4f\t%.4f\t%.4f\t%.4f",
            kind, g2_tsv_escape(payload), bx, by, bw, bh];
}
