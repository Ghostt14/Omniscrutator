// Thin Objective-C adapters over `clip_blob_mem.h` for `sys_media_mac.m` and `thumb_mac.m`.
#pragma once

#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include <stdlib.h>
#include <string.h>
#include "clip_blob_mem.h"
#include "switchblade_abi.h"

static inline bool sb_clip_blob_save_or_write(const char *full_fs, const void *bytes, size_t len) {
    if (!full_fs || !bytes || len == 0u) return false;
    size_t plen = strlen(full_fs);
    if (sb_clip_blob_capture_enabled() && sb_clip_blob_is_clip_image_path(full_fs, plen)) {
        return sb_clip_blob_put(full_fs, plen, (const uint8_t *)bytes, len);
    }
    return switchblade_mac_write_private_file((const uint8_t *)full_fs, (uint64_t)plen,
                                              (const uint8_t *)bytes, (uint64_t)len) != 0u;
}

// Takes ownership of `ref` and returns a read-only, no-copy NSData that releases `ref` on dealloc.
// Releases `ref` immediately and returns nil if NSData allocation fails.
static inline NSData *sb_clip_blob_wrap_ref(SbClipBlobRef *ref, const uint8_t *bytes, size_t len) {
    if (!ref) return nil;
    if (!bytes || len == 0u) {
        sb_clip_blob_release(ref);
        return nil;
    }
    NSData *data = [[NSData alloc] initWithBytesNoCopy:(void *)bytes
                                                length:(NSUInteger)len
                                           deallocator:^(void *p, NSUInteger n) {
        (void)p;
        (void)n;
        sb_clip_blob_release(ref);
    }];
    if (!data) {
        sb_clip_blob_release(ref);
        return nil;
    }
    return data;
}

static inline NSData *sb_clip_blob_retain_data(const uint8_t *path, size_t path_len, uint64_t *out_seq) {
    const uint8_t *bytes = NULL;
    size_t len = 0u;
    uint64_t seq = 0u;
    SbClipBlobRef *ref = sb_clip_blob_retain((const char *)path, path_len, &bytes, &len, &seq);
    if (!ref) {
        if (out_seq) *out_seq = 0u;
        return nil;
    }
    NSData *data = sb_clip_blob_wrap_ref(ref, bytes, len);
    if (out_seq) *out_seq = data ? seq : 0u;
    return data;
}

static inline NSData *sb_clip_blob_copy_ns(NSString *path) {
    if (!path || path.length == 0) return nil;
    const char *fs = path.fileSystemRepresentation;
    if (!fs) return nil;
    return sb_clip_blob_retain_data((const uint8_t *)fs, strlen(fs), NULL);
}

static inline CGImageSourceRef sb_clip_blob_image_source(const uint8_t *path, size_t path_len) {
    NSData *data = sb_clip_blob_retain_data(path, path_len, NULL);
    if (!data) return NULL;
    NSDictionary *opts = @{ (__bridge NSString *)kCGImageSourceShouldCache: @NO };
    return CGImageSourceCreateWithData((__bridge CFDataRef)data, (__bridge CFDictionaryRef)opts);
}