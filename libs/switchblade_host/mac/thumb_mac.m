// Async & headless image/favicon/thumbnail loader for Switchblade (libs/switchblade_host/mac/thumb_mac.m).
// Decodes straight-alpha sRGB RGBA8 rasters off the main thread and uploads them into libs/ui's
// image slots 1..240 via blood_ui_image (unpremultiplying CGBitmapContext output so image_fs's
// straight-alpha premultiply produces zero dark fringes on antialiased rounded corners).
#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

#include "clip_blob_mem_mac.h"
#include "thumb_cache.h"

// Converts premultiplied RGBA8 (from CGBitmapContext kCGImageAlphaPremultipliedLast) to straight-alpha RGBA8.
static void unpremultiply_rgba8(uint8_t *rgba, uint32_t w, uint32_t h) {
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) {
        uint8_t *px = rgba + i * 4u;
        uint8_t a = px[3];
        if (a == 0u) {
            px[0] = 0u; px[1] = 0u; px[2] = 0u;
        } else if (a < 255u) {
            uint32_t r = ((uint32_t)px[0] * 255u + (uint32_t)(a >> 1)) / (uint32_t)a;
            uint32_t g = ((uint32_t)px[1] * 255u + (uint32_t)(a >> 1)) / (uint32_t)a;
            uint32_t b = ((uint32_t)px[2] * 255u + (uint32_t)(a >> 1)) / (uint32_t)a;
            px[0] = (uint8_t)(r > 255u ? 255u : r);
            px[1] = (uint8_t)(g > 255u ? 255u : g);
            px[2] = (uint8_t)(b > 255u ? 255u : b);
        }
    }
}

static bool favicon_is_ascii_host_char(unichar c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '-';
}

static NSString *favicon_sanitize_host(NSString *raw) {
    if (raw.length == 0 || raw.length > 180) return nil;
    bool has_non_ascii = false;
    for (NSUInteger i = 0; i < raw.length; i++) {
        unichar c = [raw characterAtIndex:i];
        if (c >= 0x80) {
            has_non_ascii = true;
        } else if (!favicon_is_ascii_host_char(c)) {
            // Reject invalid ASCII (such as '_', '{', '}', '/', '@', ':', '%') instead of
            // stripping it, which would fetch and cache a different site's icon.
            return nil;
        }
    }
    NSString *ascii = raw;
    if (has_non_ascii) {
        NSURLComponents *comp = [[NSURLComponents alloc] init];
        comp.scheme = @"https";
        comp.host = raw;
        ascii = comp.encodedHost;
        if (ascii.length == 0) return nil;
    }
    NSString *out = ascii.lowercaseString;
    if (out.length < 4 || out.length > 240) return nil;
    if (![out containsString:@"."] || [out containsString:@".."] ||
        [out hasPrefix:@"."] || [out hasSuffix:@"."]) return nil;
    NSUInteger label_start = 0;
    for (NSUInteger i = 0; i <= out.length; i++) {
        unichar c = (i < out.length) ? [out characterAtIndex:i] : '.';
        if (c == '.') {
            NSUInteger label_len = i - label_start;
            if (label_len == 0 || label_len > 63) return nil;
            if ([out characterAtIndex:label_start] == '-' || [out characterAtIndex:i - 1] == '-') {
                return nil;
            }
            label_start = i + 1;
        } else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return nil;
        }
    }
    NSRange lastDot = [out rangeOfString:@"." options:NSBackwardsSearch];
    if (lastDot.location == NSNotFound) return nil;
    NSString *tld = [out substringFromIndex:lastDot.location + 1];
    if (tld.length < 2) return nil;
    if ([tld hasPrefix:@"xn--"]) {
        if (tld.length < 5 || [tld characterAtIndex:4] == '-') return nil;
    } else {
        for (NSUInteger i = 0; i < tld.length; i++) {
            unichar c = [tld characterAtIndex:i];
            if (c < 'a' || c > 'z') return nil;
        }
    }
    NSArray<NSString *> *bad = @[
        @".local", @".localhost", @".localdomain", @".internal", @".intranet",
        @".lan", @".home", @".corp", @".private", @".onion", @".ts.net", @".nip.io", @".sslip.io",
    ];
    for (NSString *suf in bad) {
        if ([out hasSuffix:suf]) return nil;
    }
    return out;
}

static bool favicon_px_is_white(const uint8_t *rgba, size_t iw, size_t x, size_t y) {
    const uint8_t *px = rgba + (y * iw + x) * 4u;
    return px[3] >= 200u && px[0] >= 240u && px[1] >= 240u && px[2] >= 240u;
}

static uint8_t *raster_favicon_straight_rgba(NSData *data, uint16_t pw, uint16_t ph) {
    if (!data || data.length < 32 || pw < 8u || ph < 8u) return NULL;
    NSDictionary *no_cache = @{ (__bridge NSString *)kCGImageSourceShouldCache: @NO, (__bridge NSString *)kCGImageSourceShouldCacheImmediately: @NO };
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, (__bridge CFDictionaryRef)no_cache);
    if (!src) return NULL;
    if (CGImageSourceGetCount(src) == 0) {
        CFRelease(src);
        return NULL;
    }
    size_t best_idx = select_icon_frame(src, 0);
    NSDictionary *opts = @{
        (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
        (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform: @YES,
        (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @(128),
        (__bridge NSString *)kCGImageSourceShouldCache: @NO,
        (__bridge NSString *)kCGImageSourceShouldCacheImmediately: @NO,
    };
    CGImageRef cg = CGImageSourceCreateThumbnailAtIndex(src, best_idx, (__bridge CFDictionaryRef)opts);
    if (!cg) cg = CGImageSourceCreateImageAtIndex(src, best_idx, (__bridge CFDictionaryRef)no_cache);
    CFRelease(src);
    if (!cg) return NULL;
    size_t iw = CGImageGetWidth(cg);
    size_t ih = CGImageGetHeight(cg);
    if (iw < 8 || ih < 8 || iw > 1024 || ih > 1024) {
        CGImageRelease(cg);
        return NULL;
    }

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) {
        CGImageRelease(cg);
        return NULL;
    }
    size_t src_bpr = iw * 4u;
    uint8_t *src_rgba = calloc(ih, src_bpr);
    if (!src_rgba) {
        CGColorSpaceRelease(cs);
        CGImageRelease(cg);
        return NULL;
    }
    CGContextRef sctx = CGBitmapContextCreate(
        src_rgba, iw, ih, 8, src_bpr, cs,
        (CGBitmapInfo)(kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast)
    );
    if (!sctx) {
        free(src_rgba);
        CGColorSpaceRelease(cs);
        CGImageRelease(cg);
        return NULL;
    }
    CGContextSetInterpolationQuality(sctx, kCGInterpolationHigh);
    CGContextDrawImage(sctx, CGRectMake(0.0, 0.0, (CGFloat)iw, (CGFloat)ih), cg);
    CGContextRelease(sctx);
    unpremultiply_rgba8(src_rgba, (uint32_t)iw, (uint32_t)ih);

    size_t total = iw * ih;
    size_t trans_n = 0;
    double lum_sum = 0.0;
    double chr_sum = 0.0;
    double wt_sum = 0.0;
    for (size_t i = 0; i < total; i++) {
        const uint8_t *px = src_rgba + i * 4u;
        uint8_t a = px[3];
        if (a < 24u) {
            trans_n++;
        } else {
            double fa = (double)a / 255.0;
            double r_s = (double)px[0] / 255.0;
            double g_s = (double)px[1] / 255.0;
            double b_s = (double)px[2] / 255.0;
            double mx = fmax(r_s, fmax(g_s, b_s));
            double mn = fmin(r_s, fmin(g_s, b_s));
            lum_sum += fa * (0.2126 * r_s + 0.7152 * g_s + 0.0722 * b_s);
            chr_sum += fa * (mx - mn);
            wt_sum += fa;
        }
    }
    if (wt_sum < 1.0) {
        free(src_rgba);
        CGColorSpaceRelease(cs);
        CGImageRelease(cg);
        return NULL;
    }

    size_t bpr = (size_t)pw * 4u;
    uint8_t *rgba = calloc((size_t)ph, bpr);
    if (!rgba) {
        free(src_rgba);
        CGColorSpaceRelease(cs);
        CGImageRelease(cg);
        return NULL;
    }
    CGContextRef ctx = CGBitmapContextCreate(
        rgba, pw, ph, 8, bpr, cs,
        (CGBitmapInfo)(kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast)
    );
    if (!ctx) {
        free(rgba);
        free(src_rgba);
        CGColorSpaceRelease(cs);
        CGImageRelease(cg);
        return NULL;
    }
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGFloat w = (CGFloat)pw, h = (CGFloat)ph;

    if (trans_n > total / 16u) {
        // Case 1: Transparent mark — lift dark monochrome marks to crisp light ink (242, 244, 249)
        // while keeping exact alpha and zero white background fill; center with 18% pad.
        bool dark_on_alpha = (lum_sum / wt_sum) < 0.26 && (chr_sum / wt_sum) < 0.30;
        CGImageRef mark_cg = NULL;
        if (dark_on_alpha) {
            for (size_t i = 0; i < total; i++) {
                uint8_t *px = src_rgba + i * 4u;
                uint8_t a = px[3];
                if (a == 0u) continue;
                double y_lum = (0.2126 * (double)px[0] + 0.7152 * (double)px[1] + 0.0722 * (double)px[2]) / 255.0;
                double k = 1.0 - 0.28 * fmin(fmax(y_lum, 0.0), 1.0);
                uint32_t nr = (uint32_t)lround(242.0 * k);
                uint32_t ng = (uint32_t)lround(244.0 * k);
                uint32_t nb = (uint32_t)lround(249.0 * k);
                px[0] = (uint8_t)((nr * (uint32_t)a + 127u) / 255u);
                px[1] = (uint8_t)((ng * (uint32_t)a + 127u) / 255u);
                px[2] = (uint8_t)((nb * (uint32_t)a + 127u) / 255u);
            }
            CGContextRef tctx = CGBitmapContextCreate(
                src_rgba, iw, ih, 8, src_bpr, cs,
                (CGBitmapInfo)(kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast)
            );
            if (tctx) {
                mark_cg = CGBitmapContextCreateImage(tctx);
                CGContextRelease(tctx);
            }
        }
        CGFloat pad = w * 0.18;
        CGFloat bw = w - pad * 2.0, bh = h - pad * 2.0;
        CGFloat fit = fmin(bw / (CGFloat)iw, bh / (CGFloat)ih);
        CGFloat dw = (CGFloat)iw * fit, dh = (CGFloat)ih * fit;
        CGContextDrawImage(ctx, CGRectMake((w - dw) * 0.5, (h - dh) * 0.5, dw, dh), mark_cg ? mark_cg : cg);
        if (mark_cg) CGImageRelease(mark_cg);
        CGContextRelease(ctx);
        unpremultiply_rgba8(rgba, pw, ph);
    } else {
        int white_corners = 0;
        if (favicon_px_is_white(src_rgba, iw, 0u, 0u)) white_corners++;
        if (favicon_px_is_white(src_rgba, iw, iw - 1u, 0u)) white_corners++;
        if (favicon_px_is_white(src_rgba, iw, 0u, ih - 1u)) white_corners++;
        if (favicon_px_is_white(src_rgba, iw, iw - 1u, ih - 1u)) white_corners++;

        if (white_corners >= 3) {
            // Case 2a: Artificial white-matted square — inset as a 14%-padded rounded inner badge.
            CGFloat pad = w * 0.14;
            CGFloat bw = w - pad * 2.0, bh = h - pad * 2.0;
            CGFloat r_in = bw * 0.22;
            CGPathRef clip = CGPathCreateWithRoundedRect(CGRectMake(pad, pad, bw, bh), r_in, r_in, NULL);
            CGContextSaveGState(ctx);
            CGContextAddPath(ctx, clip);
            CGContextClip(ctx);
            CGFloat sc = fmax(bw / (CGFloat)iw, bh / (CGFloat)ih);
            CGFloat dw = (CGFloat)iw * sc, dh = (CGFloat)ih * sc;
            CGContextDrawImage(ctx, CGRectMake((w - dw) * 0.5, (h - dh) * 0.5, dw, dh), cg);
            CGContextRestoreGState(ctx);
            CGPathRelease(clip);
            CGContextRelease(ctx);
            unpremultiply_rgba8(rgba, pw, ph);
        } else {
            // Case 2b: Full-bleed colored/dark brand tile — clip to a concentric p=4.4 Tahoe
            // superellipse inset inside the outer specular glass rim so even pure-black tiles keep a crisp rim.
            CGFloat sc = fmax(w / (CGFloat)iw, h / (CGFloat)ih);
            CGFloat dw = (CGFloat)iw * sc, dh = (CGFloat)ih * sc;
            CGContextDrawImage(ctx, CGRectMake((w - dw) * 0.5, (h - dh) * 0.5, dw, dh), cg);
            CGContextRelease(ctx);
            unpremultiply_rgba8(rgba, pw, ph);

            double cx = (double)pw * 0.5;
            double cy = (double)ph * 0.5;
            double rx = fmax(cx - 1.75, 2.0);
            double ry = fmax(cy - 1.75, 2.0);
            double rmin = fmin(rx, ry);
            for (uint16_t y = 0; y < ph; y++) {
                double uy = fabs(((double)y + 0.5 - cy) / ry);
                double py44 = pow(uy, 4.4);
                for (uint16_t x = 0; x < pw; x++) {
                    double ux = fabs(((double)x + 0.5 - cx) / rx);
                    double pnorm = pow(pow(ux, 4.4) + py44, 1.0 / 4.4);
                    double sdf_px = (pnorm - 1.0) * rmin;
                    double cov = fmin(fmax(0.5 - sdf_px, 0.0), 1.0);
                    uint8_t *px = rgba + ((size_t)y * (size_t)pw + (size_t)x) * 4u;
                    if (cov <= 0.0) {
                        px[0] = 0u; px[1] = 0u; px[2] = 0u; px[3] = 0u;
                    } else if (cov < 1.0) {
                        px[3] = (uint8_t)lround((double)px[3] * cov);
                        if (px[3] == 0u) { px[0] = 0u; px[1] = 0u; px[2] = 0u; }
                    }
                }
            }
        }
    }

    free(src_rgba);
    CGColorSpaceRelease(cs);
    CGImageRelease(cg);
    return rgba;
}

static bool thumb_is_demo_process(void) {
    const char *env = getenv("SWITCHBLADE_DEMO");
    if (env && env[0] != '\0' && strcmp(env, "0") != 0) return true;
    for (NSString *arg in [NSProcessInfo processInfo].arguments) {
        if ([arg isEqualToString:@"--demo"]) return true;
    }
    return false;
}

SwitchbladeThumbCache *switchblade_thumbs_create(uint64_t host, bool headless) {
    SwitchbladeThumbCache *tc = calloc(1, sizeof(SwitchbladeThumbCache));
    if (!tc) return NULL;
    tc->host = host;
    tc->headless = headless;
    tc->no_network = headless || thumb_is_demo_process();
    atomic_init(&tc->shutdown, false);
    pthread_mutex_init(&tc->mu, NULL);
    tc->q = g2_serial_queue("com.kitlangton.switchblade.thumbs", QOS_CLASS_USER_INITIATED);
    tc->favicon_grp = dispatch_group_create();
    if (!tc->no_network) {
        NSOperationQueue *oq = [[NSOperationQueue alloc] init];
        oq.maxConcurrentOperationCount = 1;
        oq.underlyingQueue = tc->q;
        NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.timeoutIntervalForRequest = 4.0;
        cfg.timeoutIntervalForResource = 6.0;
        cfg.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;
        cfg.HTTPCookieStorage = nil;
        cfg.URLCache = nil;
        tc->favicon_sess = [NSURLSession sessionWithConfiguration:cfg delegate:nil delegateQueue:oq];
    }
    return tc;
}

void switchblade_thumbs_sync(SwitchbladeThumbCache *tc) {
    if (!tc || tc->host == 0) return;
    uint64_t generation = switchblade_contacts_generation();
    discard_stale_contacts(tc, generation);
    for (;;) {
        ReadyThumb rt = { 0 };
        bool have = false;
        pthread_mutex_lock(&tc->mu);
        if (tc->ready_count > 0) {
            rt = tc->ready[--tc->ready_count];
            tc->ready[tc->ready_count].rgba = NULL;
            clear_inflight_locked(tc, rt.key);
            have = true;
        }
        pthread_mutex_unlock(&tc->mu);
        if (!have) break;
        if (rt.rgba && rt.w > 0 && rt.h > 0 && current_thumb(rt.key, generation)) {
            ThumbDims d = { .w = rt.w, .h = rt.h, .logical_w = rt.logical_w, .logical_h = rt.logical_h };
            (void)upload_into_cache(tc, rt.key, rt.path_hash, rt.file_sig, d, rt.rgba);
        }
        free(rt.rgba);
    }
}

uint64_t switchblade_thumbs_resolve(
    SwitchbladeThumbCache *tc,
    uint64_t kind,
    const uint8_t *spec,
    uint64_t spec_len,
    uint64_t w_pt_milli,
    uint64_t h_pt_milli,
    uint64_t radius_milli,
    float scale
) {
    if (!tc || tc->host == 0 || !spec || spec_len == 0 || spec_len > 2048) return 0;
    bool peek = (kind & SWITCHBLADE_THUMB_PEEK) != 0u;
    kind &= ~(uint64_t)SWITCHBLADE_THUMB_PEEK;
    // sync_frame drains uploads before resolving any icons. Draining here
    // could recycle a slot already referenced by an earlier icon this frame.
    uint64_t token = 0;
    float sc = scale >= 1.0f ? scale : 2.0f;
    float w_pt = (float)w_pt_milli / 16.0f;
    float h_pt = (float)h_pt_milli / 16.0f;
    uint16_t pw = 64u, ph = 64u;
    uint16_t rad_key = (uint16_t)(radius_milli > 65535u ? 65535u : radius_milli);

    if (kind == SWITCHBLADE_THUMB_CONTACT) {
        token = contact_thumb_token(spec, spec_len, tc->no_network);
        if (!token) return 0;
        spec = (const uint8_t *)&token;
        spec_len = sizeof(token);
        pw = 96; ph = 96; rad_key = 0;
    } else if (kind == SWITCHBLADE_THUMB_MINI || kind == SWITCHBLADE_THUMB_FAVICON) {
        pw = 64u; ph = 64u; rad_key = 0u;
    } else if (kind == SWITCHBLADE_THUMB_CARD) {
        int rw = (int)roundf(w_pt * sc);
        int rh = (int)roundf(h_pt * sc);
        if (rw < 8) rw = 8;
        if (rh < 8) rh = 8;
        int mx = rw > rh ? rw : rh;
        if (mx > 512) {
            float k = 512.0f / (float)mx;
            rw = (int)fmaxf(8.0f, roundf((float)rw * k));
            rh = (int)fmaxf(8.0f, roundf((float)rh * k));
        }
        pw = (uint16_t)rw;
        ph = (uint16_t)rh;
    } else if (kind == SWITCHBLADE_THUMB_PREVIEW) {
        pw = (uint16_t)fmaxf(16.0f, fminf(4096.0f, roundf(w_pt)));
        ph = (uint16_t)fmaxf(16.0f, fminf(4096.0f, roundf(h_pt)));
    } else {
        return 0;
    }

    uint64_t key = token ? CONTACT_KEY | token
        : sb_tcache_tag_key(thumb_cache_key(kind, pw, ph, rad_key, spec, (size_t)spec_len), kind, sc);
    bool stale = false;
    uint64_t hit = thumb_lookup_slot(tc, key, kind, spec, (size_t)spec_len, &stale);
    if (hit != 0) return hit;
    if (stale) (void)switchblade_thumbs_evict(tc, spec, spec_len);
    if (peek) {
        if (stale) return 0;
        pthread_mutex_lock(&tc->mu);
        bool held = is_inflight_with_blob_locked(tc, key);
        pthread_mutex_unlock(&tc->mu);
        return held ? THUMB_PEEK_INFLIGHT_BLOB : 0;
    }

    if (kind == SWITCHBLADE_THUMB_FAVICON && tc->no_network) {
        return 0;
    }

    uint64_t phash = (kind != SWITCHBLADE_THUMB_FAVICON) ? g2_fnv1a64_nonzero(spec, (size_t)spec_len) : 0uLL;

    if (tc->headless) {
        ThumbDims d = { 0 };
        uint64_t fsig = thumb_file_sig(kind, spec, (size_t)spec_len);
        uint8_t *rgba = decode_thumb_dims(kind, spec, (size_t)spec_len, pw, ph, rad_key, sc, &d);
        if (!rgba) return 0;
        uint32_t slot = upload_into_cache(tc, key, phash, fsig, d, rgba);
        free(rgba);
        if (slot == 0) return 0;
        return (uint64_t)slot | ((uint64_t)d.logical_w << 32) | ((uint64_t)d.logical_h << 48);
    }

    // Retain any staged decrypted blob and its generation atomically before queuing so a later
    // frame's cache eviction cannot pull the plaintext bytes out from under the background decoder.
    bool can_use_blob = (kind != SWITCHBLADE_THUMB_FAVICON && kind != SWITCHBLADE_THUMB_CONTACT);
    const uint8_t *blob_bytes = NULL;
    size_t blob_len = 0u;
    uint64_t blob_seq = 0uLL;
    SbClipBlobRef *blob_ref = can_use_blob
        ? sb_clip_blob_retain((const char *)spec, (size_t)spec_len, &blob_bytes, &blob_len, &blob_seq)
        : NULL;
    pthread_mutex_lock(&tc->mu);
    bool over_blob_budget = (blob_len > 0u &&
                             (blob_len > THUMB_PENDING_BLOB_MAX_BYTES ||
                              tc->pending_blob_bytes > THUMB_PENDING_BLOB_MAX_BYTES - blob_len));
    if (is_failed_for_blob_locked(tc, key, blob_seq)) {
        pthread_mutex_unlock(&tc->mu);
        sb_clip_blob_release(blob_ref);
        return 0;
    }
    if (over_blob_budget) {
        tc->blob_budget_deferred = true;
        pthread_mutex_unlock(&tc->mu);
        sb_clip_blob_release(blob_ref);
        return 0;
    }
    if (!mark_inflight_ex_locked(tc, key, phash, blob_ref != NULL)) {
        pthread_mutex_unlock(&tc->mu);
        sb_clip_blob_release(blob_ref);
        return 0;
    }
    tc->pending_blob_bytes += blob_len;
    pthread_mutex_unlock(&tc->mu);
    NSData *staged_blob = nil;
    if (blob_ref) {
        staged_blob = sb_clip_blob_wrap_ref(blob_ref, blob_bytes, blob_len);
        if (!staged_blob) {
            pthread_mutex_lock(&tc->mu);
            clear_inflight_locked(tc, key);
            tc->pending_blob_bytes = (tc->pending_blob_bytes >= blob_len) ? (tc->pending_blob_bytes - blob_len) : 0u;
            pthread_mutex_unlock(&tc->mu);
            return 0;
        }
    }

    NSData *spec_copy = [NSData dataWithBytes:spec length:(NSUInteger)spec_len];
    if (kind == SWITCHBLADE_THUMB_FAVICON) {
        dispatch_async(tc->q, ^{
            @autoreleasepool {
                NSURLSession *sess = tc->favicon_sess;
                dispatch_group_t grp = tc->favicon_grp;
                if (atomic_load(&tc->shutdown) || !sess || !grp) return;
                NSString *raw_host = [[NSString alloc] initWithData:spec_copy encoding:NSUTF8StringEncoding];
                NSString *host = favicon_sanitize_host(raw_host);
                if (!host) {
                    commit_ready_thumb(tc, key, 0, 0, 0, 0, NULL);
                    return;
                }
                const char *sb_home = getenv("SWITCHBLADE_HOME");
                NSString *dir = (sb_home && sb_home[0])
                    ? [[NSString stringWithUTF8String:sb_home] stringByAppendingPathComponent:@"cache/favicons-v2"]
                    : [NSHomeDirectory() stringByAppendingPathComponent:@".cache/switchblade/favicons-v2"];
                NSString *file = [dir stringByAppendingPathComponent:[host stringByAppendingString:@".img"]];
                NSData *cached = [NSData dataWithContentsOfFile:file];
                if (cached.length >= 32) {
                    uint8_t *rgba = raster_favicon_straight_rgba(cached, pw, ph);
                    if (rgba) {
                        commit_ready_thumb(tc, key, 0, 0, pw, ph, rgba);
                        return;
                    }
                }
                NSURL *ddgUrl = [NSURL URLWithString:[NSString stringWithFormat:@"https://icons.duckduckgo.com/ip3/%@.ico", host]];
                NSURL *gUrl = [NSURL URLWithString:[NSString stringWithFormat:@"https://www.google.com/s2/favicons?domain=%@&sz=64", host]];
                if (!ddgUrl && !gUrl) {
                    commit_ready_thumb(tc, key, 0, 0, 0, 0, NULL);
                    return;
                }
                dispatch_group_enter(grp);
                __block bool finished = false;
                void (^persistAndFinish)(NSData *, uint8_t *) = ^(NSData *raw, uint8_t *rgba) {
                    if (finished) return;
                    finished = true;
                    if (!atomic_load(&tc->shutdown) && rgba && raw.length >= 32) {
                        [[NSFileManager defaultManager] createDirectoryAtPath:dir
                                                  withIntermediateDirectories:YES
                                                                   attributes:@{ NSFilePosixPermissions: @0700 }
                                                                        error:nil];
                        [raw writeToFile:file atomically:YES];
                    }
                    commit_ready_thumb(tc, key, 0, 0, pw, ph, rgba);
                    dispatch_group_leave(grp);
                };
                void (^fetchGoogleFallback)(void) = ^{
                    if (!gUrl || atomic_load(&tc->shutdown)) {
                        persistAndFinish(nil, NULL);
                        return;
                    }
                    NSURLSessionDataTask *gtask = [sess dataTaskWithURL:gUrl completionHandler:^(NSData *gdata, NSURLResponse *gresp, NSError *gerr) {
                        @autoreleasepool {
                            uint8_t *rgba = NULL;
                            if (!atomic_load(&tc->shutdown)) {
                                NSInteger gcode = [gresp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)gresp).statusCode : 0;
                                if (!gerr && gcode >= 200 && gcode < 300 && gdata.length >= 32 && gdata.length <= 262144) {
                                    rgba = raster_favicon_straight_rgba(gdata, pw, ph);
                                }
                            }
                            persistAndFinish(gdata, rgba);
                        }
                    }];
                    if (!gtask) {
                        persistAndFinish(nil, NULL);
                        return;
                    }
                    [gtask resume];
                };
                if (ddgUrl) {
                    NSURLSessionDataTask *dtask = [sess dataTaskWithURL:ddgUrl completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
                        @autoreleasepool {
                            if (atomic_load(&tc->shutdown)) {
                                persistAndFinish(nil, NULL);
                                return;
                            }
                            uint8_t *rgba = NULL;
                            NSInteger code = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
                            if (!err && code >= 200 && code < 300 && data.length >= 32 && data.length <= 262144) {
                                rgba = raster_favicon_straight_rgba(data, pw, ph);
                            }
                            if (rgba) {
                                persistAndFinish(data, rgba);
                            } else {
                                fetchGoogleFallback();
                            }
                        }
                    }];
                    if (!dtask) {
                        fetchGoogleFallback();
                    } else {
                        [dtask resume];
                    }
                } else {
                    fetchGoogleFallback();
                }
            }
        });
    } else {
        dispatch_async(tc->q, ^{
            @autoreleasepool {
                if (atomic_load(&tc->shutdown)) {
                    thumb_release_pending_blob_bytes(tc, blob_len);
                    return;
                }
                if (sb_tcache_release_on_hide(key)) {
                    // Skip previews and cards cancelled (e.g. by hiding the panel) while still queued.
                    pthread_mutex_lock(&tc->mu);
                    bool wanted = is_inflight_locked(tc, key);
                    pthread_mutex_unlock(&tc->mu);
                    if (!wanted) {
                        thumb_release_pending_blob_bytes(tc, blob_len);
                        return;
                    }
                }
                ThumbDims d = { 0 };
                bool blob_miss = false;
                uint64_t fsig = thumb_file_sig(kind, (const uint8_t *)spec_copy.bytes, (size_t)spec_copy.length);
                uint8_t *rgba = decode_thumb_dims_ex(
                    kind,
                    (const uint8_t *)spec_copy.bytes,
                    (size_t)spec_copy.length,
                    pw, ph, rad_key, sc, staged_blob, &d, &blob_miss
                );
                thumb_release_pending_blob_bytes(tc, blob_len);
                commit_ready_dims_ex(tc, key, phash, fsig, d, rgba, blob_miss, blob_seq);
            }
        });
    }
    return 0;
}

uint64_t switchblade_thumbs_evict(SwitchbladeThumbCache *tc, const uint8_t *path, uint64_t path_len) {
    if (!tc) return 0;
    uint64_t evicted = 0;
    if (!path || path_len == 0) {
        for (uint32_t i = 0; i < THUMB_SLOT_CAP; i++) {
            if (tc->slots[i].used) {
                release_thumb_slot(tc, i);
                evicted++;
            }
        }
        pthread_mutex_lock(&tc->mu);
        for (uint32_t i = 0; i < tc->ready_count; i++) {
            free(tc->ready[i].rgba);
            tc->ready[i].rgba = NULL;
        }
        tc->ready_count = 0;
        tc->inflight_count = 0;
        tc->failed_count = 0;
        tc->failed_next = 0;
        pthread_mutex_unlock(&tc->mu);
        return evicted;
    }

    uint64_t phash = g2_fnv1a64_nonzero(path, (size_t)path_len);
    for (uint32_t i = 0; i < THUMB_SLOT_CAP; i++) {
        if (tc->slots[i].used && tc->slots[i].path_hash == phash) {
            release_thumb_slot(tc, i);
            evicted++;
        }
    }
    pthread_mutex_lock(&tc->mu);
    for (uint32_t i = 0; i < tc->ready_count; ) {
        if (tc->ready[i].path_hash == phash) {
            free(tc->ready[i].rgba);
            tc->ready_count--;
            tc->ready[i] = tc->ready[tc->ready_count];
            tc->ready[tc->ready_count].rgba = NULL;
        } else {
            i++;
        }
    }
    for (uint32_t i = 0; i < tc->inflight_count; ) {
        if (tc->inflight_phashes[i] == phash) {
            tc->inflight_count--;
            tc->inflight_keys[i] = tc->inflight_keys[tc->inflight_count];
            tc->inflight_phashes[i] = tc->inflight_phashes[tc->inflight_count];
            tc->inflight_has_blob[i] = tc->inflight_has_blob[tc->inflight_count];
        } else {
            i++;
        }
    }
    evict_failed_path_locked(tc, phash);
    pthread_mutex_unlock(&tc->mu);
    return evicted;
}

void switchblade_thumbs_destroy(SwitchbladeThumbCache *tc) {
    if (!tc) return;
    atomic_store(&tc->shutdown, true);
    if (tc->q) {
        dispatch_sync(tc->q, ^{
            if (tc->favicon_sess) {
                [tc->favicon_sess invalidateAndCancel];
                tc->favicon_sess = nil;
            }
        });
    } else if (tc->favicon_sess) {
        [tc->favicon_sess invalidateAndCancel];
        tc->favicon_sess = nil;
    }
    if (tc->favicon_grp) {
        dispatch_group_wait(tc->favicon_grp, DISPATCH_TIME_FOREVER);
    }
    if (tc->q) {
        dispatch_sync(tc->q, ^{});
        tc->q = nil;
    }
    tc->favicon_grp = nil;
    (void)switchblade_thumbs_evict(tc, NULL, 0);
    pthread_mutex_destroy(&tc->mu);
    free(tc);
}
