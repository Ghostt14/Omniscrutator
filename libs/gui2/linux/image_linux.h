// Linux image/thumbnail decoder and bounded LRU cache for switchblade_mac_resolve_thumb.
// Decodes PNG via Cairo (always available) and optionally JPEG/WebP/GIF via runtime-loaded
// libgdk_pixbuf-2.0.so.0 into straight-alpha sRGB RGBA8 rasters, matching thumb_mac.m.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SB_IMAGE_MAX_SPEC       2048u
#define SB_IMAGE_MAX_FILE_BYTES (16u * 1024u * 1024u)
#define SB_IMAGE_MAX_DIM        8192u
#define SB_IMAGE_MAX_PIXELS     25165824uLL

// Slots 241..256 are reserved for animated GIF playback (src/gif/gif_anim.blood).
#define SB_THUMB_SLOT_CAP       240u
// Longest edge of a preview, in both logical and texture pixels.
#define SB_THUMB_PREVIEW_MAX_PX 1536u
// Default budget for cached textures. Above 2x scale it grows with the pixel count, up to
// SB_THUMB_MAX_BYTES_HIDPI, so one frame of grid cards still fits without thrashing.
#define SB_THUMB_MAX_BYTES       (16u * 1024u * 1024u)
#define SB_THUMB_MAX_BYTES_HIDPI (32u * 1024u * 1024u)
#define SB_THUMB_QUEUE_CAP      64u
#define SB_THUMB_READY_CAP      64u
#define SB_THUMB_INFLIGHT_CAP   256u

typedef struct SbThumbCache SbThumbCache;

typedef struct {
    void     *ctx;
    uint32_t (*upload)(void *ctx, uint32_t slot, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h);
    void     (*release)(void *ctx, uint32_t slot, bool destroy_now);
    void     (*wake)(void *ctx);
} SbThumbOps;

// Decode and rasterize one local image file into a newly malloc'd straight-alpha RGBA8 buffer.
// Supports SWITCHBLADE_THUMB_MINI (1), SWITCHBLADE_THUMB_CARD (3), and SWITCHBLADE_THUMB_PREVIEW (4).
// Opens with O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC and enforces regular-file, byte, and dimension caps.
// For SWITCHBLADE_THUMB_PREVIEW, req_pw/req_ph are the stage box in points and the raster is the
// size that stage draws the image at, times `scale`. out_w/out_h are always the raster's size.
uint8_t *sb_image_decode_thumb_rgba(
    uint64_t kind,
    const uint8_t *spec,
    size_t spec_len,
    uint16_t req_pw,
    uint16_t req_ph,
    uint16_t rad_milli,
    float scale,
    uint16_t *out_w,
    uint16_t *out_h
);

// Create a thumbnail cache. When `headless` is true, misses decode synchronously inside
// sb_thumb_resolve; otherwise a single worker thread is started lazily on the first miss.
// `max_bytes == 0` or SB_THUMB_MAX_BYTES selects the default budget; other values are fixed.
SbThumbCache *sb_thumb_create(const SbThumbOps *ops, bool headless, size_t max_bytes);
void          sb_thumb_destroy(SbThumbCache *tc);

// Drain completed async decodes and upload them before resolving icons for the current frame.
void sb_thumb_sync(SbThumbCache *tc);

// Resolve a thumbnail into a packed (slot | (w << 32) | (h << 48)) handle, or 0 if pending/unsupported/failed.
// For previews w/h are the logical size (the source capped at SB_THUMB_PREVIEW_MAX_PX), which the
// UI lays out from; the uploaded texture may be smaller.
uint64_t sb_thumb_resolve(
    SbThumbCache *tc,
    uint64_t kind,
    const uint8_t *spec,
    uint64_t spec_len,
    uint64_t w_pt_milli,
    uint64_t h_pt_milli,
    uint64_t radius_milli,
    float scale
);

// Evict cached/pending/failed entries for `path` (or all entries when `path == NULL || path_len == 0`).
uint64_t sb_thumb_evict(SbThumbCache *tc, const uint8_t *path, uint64_t path_len);

// Release all cached GPU slots immediately (destroy_now = true) and drop queued/ready buffers on hide.
void sb_thumb_release_hidden(SbThumbCache *tc);

// Inspection helpers for tests.
size_t   sb_thumb_used_bytes(const SbThumbCache *tc);
size_t   sb_thumb_max_bytes(const SbThumbCache *tc);
uint32_t sb_thumb_used_slots(const SbThumbCache *tc);
