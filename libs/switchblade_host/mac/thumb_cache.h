// Private in-memory thumbnail slots and key rules for thumb_mac.m.
#pragma once
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include "thumb_budget_core.h"

// Contact keys occupy a disjoint range. One fixed raster per snapshot token
// serves list, detail and palette, with no path, disk cache or network fallback.
#define CONTACT_KEY (UINT64_C(1) << 63)
#define CONTACT_DEMO_TOKEN 1u

// Slots 241..256 are reserved for animated GIF playback (src/gif/gif_anim.blood).
#define THUMB_SLOT_CAP     240u
#define THUMB_READY_CAP    128u
#define THUMB_INFLIGHT_CAP 256u
// Bound staged-blob bytes retained by queued async decode jobs so evicted blobs held by pending
// work cannot grow unboundedly.
#define THUMB_PENDING_BLOB_MAX_BYTES SB_CLIP_BLOB_MAX_TOTAL
// Retry failed favicon fetches after a cooldown so offline misses recover without per-frame loops.
#define THUMB_FAVICON_RETRY_NS (30uLL * 1000000000uLL)
// Short retry cooldown for missing/evicted encrypted clipboard blobs; re-staging clears it immediately.
#define THUMB_BLOB_RETRY_NS (100uLL * 1000000uLL)
// Re-stat cached file thumbnails at most once per cooldown so in-place edits refresh cleanly.
#define THUMB_STAT_COOLDOWN_NS (250uLL * 1000000uLL)

typedef struct {
    bool     used;
    uint64_t key;
    uint64_t path_hash;
    uint64_t file_sig;
    uint64_t stat_ns;
    SbThumbUse use; // LRU stamp and texture bytes
    uint16_t w;     // logical size reported in the handle
    uint16_t h;
} ThumbSlot;

// Texture size plus the logical size reported to callers; they differ only for previews.
typedef struct {
    uint16_t w, h;
    uint16_t logical_w, logical_h;
} ThumbDims;

typedef struct {
    uint64_t key;
    uint64_t path_hash;
    uint64_t file_sig;
    uint16_t w;
    uint16_t h;
    uint16_t logical_w;
    uint16_t logical_h;
    uint8_t *rgba; // NULL marks a negative/failed load so we don't retry-loop every frame
} ReadyThumb;

typedef struct {
    uint64_t key;
    uint64_t path_hash;
    uint64_t retry_after_ns; // 0 = no expiry (evicted by path, re-stage, or contact generation)
    uint64_t blob_seq;       // sb_clip_blob_put_seq observed when decoded (0 if not staged)
} FailedThumb;

struct SwitchbladeThumbCache {
    uint64_t         host;
    bool             headless;
    bool             no_network;
    _Atomic bool     shutdown;
    dispatch_queue_t q;
    dispatch_group_t favicon_grp;
    NSURLSession    *favicon_sess;
    pthread_mutex_t  mu;
    uint64_t         lru_clock;
    uint64_t         contact_generation;
    ThumbSlot        slots[THUMB_SLOT_CAP]; // index i -> blood_ui_image id (i + 1)
    FailedThumb      failed[THUMB_INFLIGHT_CAP];
    uint32_t         failed_count;
    uint32_t         failed_next;
    uint64_t         inflight_keys[THUMB_INFLIGHT_CAP];
    uint64_t         inflight_phashes[THUMB_INFLIGHT_CAP];
    bool             inflight_has_blob[THUMB_INFLIGHT_CAP];
    uint32_t         inflight_count;
    size_t           pending_blob_bytes;
    bool             blob_budget_deferred;
    ReadyThumb       ready[THUMB_READY_CAP];
    uint32_t         ready_count;
};

static uint64_t thumb_cache_key(uint64_t kind, uint16_t pw, uint16_t ph, uint16_t rad_milli, const uint8_t *spec, size_t len) {
    uint64_t h = g2_fnv1a64_nonzero(spec, len);
    h = (h ^ kind) * G2_FNV1A64_PRIME;
    h = (h ^ pw) * G2_FNV1A64_PRIME;
    h = (h ^ ph) * G2_FNV1A64_PRIME;
    h = (h ^ rad_milli) * G2_FNV1A64_PRIME;
    h &= ~CONTACT_KEY;
    return h ? h : 1uLL;
}

static void release_thumb_slot(SwitchbladeThumbCache *tc, uint32_t i) {
    if (tc->host != 0) (void)blood_ui_image_release(tc->host, (uint64_t)(i + 1u));
    tc->slots[i] = (ThumbSlot){ 0 };
}

// Evicts least recently used slots until `need` bytes fit the slot cap and the byte budget.
static uint32_t alloc_or_evict_slot(SwitchbladeThumbCache *tc, uint32_t need) {
    const SbThumbUse *use = &tc->slots[0].use;
    uint32_t victim;
    while ((victim = sb_tcache_victim(use, sizeof(ThumbSlot), THUMB_SLOT_CAP, need, SB_TCACHE_BUDGET_BYTES)) < THUMB_SLOT_CAP) {
        release_thumb_slot(tc, victim);
    }
    return sb_tcache_free_slot(use, sizeof(ThumbSlot), THUMB_SLOT_CAP);
}

static uint64_t thumb_file_sig(uint64_t kind, const uint8_t *spec, size_t len) {
    if (kind == SWITCHBLADE_THUMB_FAVICON || kind == SWITCHBLADE_THUMB_CONTACT) return 0uLL;
    if (!spec || len == 0 || len >= PATH_MAX || memchr(spec, 0, len) != NULL) return 0uLL;
    char path[PATH_MAX];
    memcpy(path, spec, len);
    path[len] = '\0';
    struct stat st;
    if (stat(path, &st) != 0) return 0uLL;
    uint64_t h = G2_FNV1A64_INIT;
    h = (h ^ (uint64_t)st.st_dev) * G2_FNV1A64_PRIME;
    h = (h ^ (uint64_t)st.st_ino) * G2_FNV1A64_PRIME;
    h = (h ^ (uint64_t)st.st_size) * G2_FNV1A64_PRIME;
    h = (h ^ (uint64_t)st.st_mtimespec.tv_sec) * G2_FNV1A64_PRIME;
    h = (h ^ (uint64_t)st.st_mtimespec.tv_nsec) * G2_FNV1A64_PRIME;
    return h ? h : 1uLL;
}

// Returns packed slot|w|h on a fresh hit, or 0 on a miss. Sets *out_stale when a cached
// file thumbnail changed on disk so the caller evicts it before re-decoding.
static uint64_t thumb_lookup_slot(SwitchbladeThumbCache *tc, uint64_t key, uint64_t kind,
                                  const uint8_t *spec, size_t len, bool *out_stale) {
    *out_stale = false;
    for (uint32_t i = 0; i < THUMB_SLOT_CAP; i++) {
        ThumbSlot *s = &tc->slots[i];
        if (!s->used || s->key != key) continue;
        if (s->file_sig != 0uLL) {
            uint64_t now = g2_mono_ns();
            if (now >= s->stat_ns && (now - s->stat_ns) >= THUMB_STAT_COOLDOWN_NS) {
                s->stat_ns = now;
                if (thumb_file_sig(kind, spec, len) != s->file_sig) {
                    *out_stale = true;
                    return 0;
                }
            }
        }
        s->use.lru = ++tc->lru_clock;
        return (uint64_t)(i + 1u) | ((uint64_t)s->w << 32) | ((uint64_t)s->h << 48);
    }
    return 0;
}

static uint32_t upload_into_cache(SwitchbladeThumbCache *tc, uint64_t key, uint64_t phash,
                                  uint64_t file_sig, ThumbDims d, const uint8_t *rgba) {
    if (d.w == 0 || d.h == 0) return 0;
    uint32_t need = sb_tcache_bytes(d.w, d.h);
    if (sb_tcache_release_on_hide(key)) {
        // A cancelled decode and its replacement can both land; keep one copy.
        for (uint32_t i = 0; i < THUMB_SLOT_CAP; i++) {
            if (tc->slots[i].used && tc->slots[i].key == key) release_thumb_slot(tc, i);
        }
    }
    uint32_t ix = alloc_or_evict_slot(tc, need);
    if (ix >= THUMB_SLOT_CAP) return 0;
    uint64_t got = blood_ui_image(tc->host, (uint64_t)(ix + 1u), rgba, (uint64_t)need, d.w, d.h);
    if (got == 0) return 0;
    tc->slots[ix] = (ThumbSlot){
        .used = true,
        .key = key,
        .path_hash = phash,
        .file_sig = file_sig,
        .stat_ns = file_sig ? g2_mono_ns() : 0uLL,
        .use = { .lru = ++tc->lru_clock, .bytes = need },
        .w = d.logical_w,
        .h = d.logical_h,
    };
    return (uint32_t)got;
}

static void evict_failed_path_locked(SwitchbladeThumbCache *tc, uint64_t phash);

static void mark_failed_ex_locked(SwitchbladeThumbCache *tc, uint64_t key, uint64_t phash,
                                  uint64_t retry_ns, uint64_t blob_seq) {
    // Favicons carry path_hash == 0; expire their negative entry after THUMB_FAVICON_RETRY_NS.
    uint64_t retry_after = 0uLL;
    if (retry_ns != 0uLL) {
        retry_after = g2_mono_ns() + retry_ns;
    } else if (phash == 0uLL && !(key & CONTACT_KEY)) {
        retry_after = g2_mono_ns() + THUMB_FAVICON_RETRY_NS;
    }
    for (uint32_t i = 0; i < tc->failed_count; i++) {
        if (tc->failed[i].key == key) {
            tc->failed[i].path_hash = phash;
            tc->failed[i].retry_after_ns = retry_after;
            tc->failed[i].blob_seq = blob_seq;
            return;
        }
    }
    FailedThumb entry = { .key = key, .path_hash = phash, .retry_after_ns = retry_after, .blob_seq = blob_seq };
    if (tc->failed_count < THUMB_INFLIGHT_CAP) {
        tc->failed[tc->failed_count++] = entry;
    } else {
        uint32_t slot = tc->failed_next % THUMB_INFLIGHT_CAP;
        tc->failed[slot] = entry;
        tc->failed_next = (slot + 1u) % THUMB_INFLIGHT_CAP;
    }
}

static bool is_failed_for_blob_locked(SwitchbladeThumbCache *tc, uint64_t key, uint64_t cur_blob_seq) {
    for (uint32_t i = 0; i < tc->failed_count; i++) {
        if (tc->failed[i].key != key) continue;
        // A newly staged or re-staged in-memory blob clears prior negative entries for that path.
        if (cur_blob_seq != 0uLL && tc->failed[i].blob_seq != cur_blob_seq) {
            uint64_t phash = tc->failed[i].path_hash;
            if (phash != 0uLL) {
                evict_failed_path_locked(tc, phash);
            } else {
                tc->failed_count--;
                tc->failed[i] = tc->failed[tc->failed_count];
                if (tc->failed_next >= tc->failed_count) tc->failed_next = 0u;
            }
            return false;
        }
        uint64_t retry_after = tc->failed[i].retry_after_ns;
        if (retry_after != 0uLL && g2_mono_ns() >= retry_after) {
            tc->failed_count--;
            tc->failed[i] = tc->failed[tc->failed_count];
            if (tc->failed_next >= tc->failed_count) tc->failed_next = 0u;
            return false;
        }
        return true;
    }
    return false;
}

static void evict_failed_path_locked(SwitchbladeThumbCache *tc, uint64_t phash) {
    uint32_t w = 0, next = 0;
    for (uint32_t i = 0; i < tc->failed_count; i++) {
        if (tc->failed[i].path_hash != phash) {
            if (i < tc->failed_next) next++;
            tc->failed[w++] = tc->failed[i];
        }
    }
    tc->failed_count = w;
    tc->failed_next = (w > 0u) ? (next % w) : 0u;
}

// Non-zero peek result with slot 0 (never a drawable ImageId) indicating an in-flight or
// pending-upload decode already retains a staged blob.
#define THUMB_PEEK_INFLIGHT_BLOB (UINT64_C(1) << 63)

static bool mark_inflight_ex_locked(SwitchbladeThumbCache *tc, uint64_t key, uint64_t phash, bool has_blob) {
    for (uint32_t i = 0; i < tc->inflight_count; i++) {
        if (tc->inflight_keys[i] == key) return false;
    }
    if (tc->inflight_count >= THUMB_INFLIGHT_CAP) return false;
    tc->inflight_keys[tc->inflight_count] = key;
    tc->inflight_phashes[tc->inflight_count] = phash;
    tc->inflight_has_blob[tc->inflight_count] = has_blob;
    tc->inflight_count++;
    return true;
}

static inline bool mark_inflight_locked(SwitchbladeThumbCache *tc, uint64_t key, uint64_t phash) {
    return mark_inflight_ex_locked(tc, key, phash, false);
}

static bool is_inflight_locked(const SwitchbladeThumbCache *tc, uint64_t key) {
    for (uint32_t i = 0; i < tc->inflight_count; i++) {
        if (tc->inflight_keys[i] == key) return true;
    }
    return false;
}

static bool is_inflight_with_blob_locked(const SwitchbladeThumbCache *tc, uint64_t key) {
    for (uint32_t i = 0; i < tc->inflight_count; i++) {
        if (tc->inflight_keys[i] == key) return tc->inflight_has_blob[i];
    }
    return false;
}

static void clear_inflight_locked(SwitchbladeThumbCache *tc, uint64_t key) {
    for (uint32_t i = 0; i < tc->inflight_count; i++) {
        if (tc->inflight_keys[i] == key) {
            tc->inflight_count--;
            tc->inflight_keys[i] = tc->inflight_keys[tc->inflight_count];
            tc->inflight_phashes[i] = tc->inflight_phashes[tc->inflight_count];
            tc->inflight_has_blob[i] = tc->inflight_has_blob[tc->inflight_count];
            return;
        }
    }
}

static bool current_thumb(uint64_t key, uint64_t generation) {
    if (!(key & CONTACT_KEY)) return true;
    uint64_t token = key & ~CONTACT_KEY;
    return token == CONTACT_DEMO_TOKEN || (generation && token / CONTACTS_MAX_CARDS == generation);
}

static uint64_t contact_thumb_token(const uint8_t *spec, uint64_t spec_len, bool synthetic) {
    uint64_t token = 0;
    if (spec_len > 19) return 0;
    for (uint64_t i = 0; i < spec_len; i++) {
        if (spec[i] < '0' || spec[i] > '9') return 0;
        token = token * 10 + spec[i] - '0';
    }
    if (!token || token >= CONTACT_KEY || (synthetic != (token == CONTACT_DEMO_TOKEN)) ||
        !current_thumb(CONTACT_KEY | token, switchblade_contacts_generation())) return 0;
    return token;
}

static void discard_stale_contacts(SwitchbladeThumbCache *tc, uint64_t generation) {
    if (tc->contact_generation == generation) return;
    tc->contact_generation = generation;
    for (uint32_t i = 0; i < THUMB_SLOT_CAP; i++) {
        if (tc->slots[i].used && !current_thumb(tc->slots[i].key, generation)) {
            (void)blood_ui_image_release(tc->host, i + 1u);
            tc->slots[i] = (ThumbSlot){ 0 };
        }
    }
    pthread_mutex_lock(&tc->mu);
    uint32_t w = 0, next = 0;
    for (uint32_t i = 0; i < tc->failed_count; i++) {
        if (current_thumb(tc->failed[i].key, generation)) {
            if (i < tc->failed_next) next++;
            tc->failed[w++] = tc->failed[i];
        }
    }
    tc->failed_count = w;
    tc->failed_next = (w > 0u) ? (next % w) : 0u;
    pthread_mutex_unlock(&tc->mu);
}

// Synthetic portrait for offscreen/demo mode. Exercise the same ImageIO
// decoder as real thumbnails without consulting Contacts or a filesystem.
static NSData *demo_contact_image(void) {
    NSImage *image = [NSImage imageWithSize:NSMakeSize(96, 96) flipped:NO drawingHandler:^BOOL(NSRect rect) {
        [NSColor.systemOrangeColor setFill];
        NSRectFill(rect);
        [@"👩🏽‍💻" drawAtPoint:NSMakePoint(6, 5) withAttributes:@{NSFontAttributeName:[NSFont systemFontOfSize:76]}];
        return YES;
    }];
    return image.TIFFRepresentation;
}

static CGImageSourceRef contact_image_source(NSData *data) {
    if (!data.length || data.length > 1024 * 1024) return NULL;
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data,
        (__bridge CFDictionaryRef)@{ (__bridge NSString *)kCGImageSourceShouldCache: @NO });
    if (src && (CGImageSourceGetStatus(src) != kCGImageStatusComplete || !CGImageSourceGetCount(src))) {
        CFRelease(src);
        return NULL;
    }
    return src;
}

static CGImageSourceRef contact_thumb_source(const uint8_t *bytes, size_t len) {
    uint64_t token;
    if (len != sizeof(token)) return NULL;
    memcpy(&token, bytes, sizeof(token));
    return contact_image_source(token == CONTACT_DEMO_TOKEN ? demo_contact_image() : switchblade_contact_thumbnail(token));
}

// Drops cached, ready and in-flight previews and cards when the panel hides. Row icons, favicons
// and contacts stay warm. Later requests decode normally: the next summon resolves its first frame
// before the panel is marked visible again.
void switchblade_thumbs_release_previews(SwitchbladeThumbCache *tc) {
    if (!tc || tc->headless) return;
    for (uint32_t i = 0; i < THUMB_SLOT_CAP; i++) {
        if (tc->slots[i].used && sb_tcache_release_on_hide(tc->slots[i].key)) release_thumb_slot(tc, i);
    }
    pthread_mutex_lock(&tc->mu);
    for (uint32_t i = 0; i < tc->ready_count; ) {
        if (sb_tcache_release_on_hide(tc->ready[i].key)) {
            free(tc->ready[i].rgba);
            tc->ready_count--;
            tc->ready[i] = tc->ready[tc->ready_count];
            tc->ready[tc->ready_count].rgba = NULL;
        } else {
            i++;
        }
    }
    for (uint32_t i = 0; i < tc->inflight_count; ) {
        if (sb_tcache_release_on_hide(tc->inflight_keys[i])) clear_inflight_locked(tc, tc->inflight_keys[i]);
        else i++;
    }
    pthread_mutex_unlock(&tc->mu);
}

static void unpremultiply_rgba8(uint8_t *rgba, uint32_t w, uint32_t h);

// Favicons use the largest frame. Small ICNS cards prefer their optically sized Retina artwork.
static size_t select_icon_frame(CGImageSourceRef src, uint64_t preferred_width) {
    size_t count = CGImageSourceGetCount(src);
    if (count <= 1) return 0;
    size_t best_idx = 0;
    uint64_t best_score = 0;
    NSDictionary *no_cache = @{ (__bridge NSString *)kCGImageSourceShouldCache: @NO };
    for (size_t i = 0; i < count; i++) {
        CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, i, (__bridge CFDictionaryRef)no_cache);
        if (!props) continue;
        NSDictionary *dict = (__bridge NSDictionary *)props;
        NSNumber *wn = dict[(__bridge NSString *)kCGImagePropertyPixelWidth];
        NSNumber *hn = dict[(__bridge NSString *)kCGImagePropertyPixelHeight];
        NSNumber *dn = dict[(__bridge NSString *)kCGImagePropertyDepth];
        uint64_t w = wn && wn.integerValue > 0 ? (uint64_t)wn.integerValue : 0u;
        uint64_t h = hn && hn.integerValue > 0 ? (uint64_t)hn.integerValue : 0u;
        uint64_t d = dn && dn.integerValue > 0 ? (uint64_t)dn.integerValue : 8u;
        BOOL match = preferred_width && w == preferred_width && [dict[(__bridge NSString *)kCGImagePropertyDPIWidth] intValue] == 144;
        CFRelease(props);
        if (match) return i;
        uint64_t score = (w * h) * 64u + d;
        if (score >= best_score) {
            best_score = score;
            best_idx = i;
        }
    }
    return best_idx;
}

// True when the file at `bytes[0..len]` begins with the 6-byte `SBCE<ver>\0` encrypted clipboard
// envelope header (src/clipboard/clip_crypto.blood). Caller holds G2DatalessGuard.
static bool thumb_path_has_enc_magic(const uint8_t *bytes, size_t len) {
    if (!bytes || len == 0 || len >= PATH_MAX || memchr(bytes, 0, len) != NULL) return false;
    char path[PATH_MAX];
    memcpy(path, bytes, len);
    path[len] = '\0';
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return false;
    uint8_t hdr[6] = { 0 };
    ssize_t n = read(fd, hdr, sizeof(hdr));
    close(fd);
    return n == (ssize_t)sizeof(hdr) &&
           hdr[0] == 'S' && hdr[1] == 'B' && hdr[2] == 'C' && hdr[3] == 'E' && hdr[5] == 0u;
}

static uint8_t *decode_thumb_dims_ex(
    uint64_t kind,
    const uint8_t *bytes,
    size_t len,
    uint16_t req_pw,
    uint16_t req_ph,
    uint16_t rad_milli,
    float scale,
    NSData *staged_blob,
    ThumbDims *out,
    bool *out_blob_miss
) {
    if (out_blob_miss) *out_blob_miss = false;
    if (kind != SWITCHBLADE_THUMB_CONTACT && !staged_blob && g2_path_bytes_dataless(bytes, len)) return NULL;
    G2DatalessGuard dl = g2_dataless_enter();
    CGImageSourceRef src = NULL;
    bool from_disk_clip = false;
    if (kind == SWITCHBLADE_THUMB_CONTACT) {
        src = contact_thumb_source(bytes, len);
    } else if (staged_blob != nil) {
        src = CGImageSourceCreateWithData((__bridge CFDataRef)staged_blob,
            (__bridge CFDictionaryRef)@{ (__bridge NSString *)kCGImageSourceShouldCache: @NO });
    } else if ((src = sb_clip_blob_image_source(bytes, len)) == NULL) {
        bool is_clip = sb_clip_blob_is_clip_image_path((const char *)bytes, len);
        if (is_clip && thumb_path_has_enc_magic(bytes, len)) {
            if (out_blob_miss) *out_blob_miss = true;
            g2_dataless_leave(dl);
            return NULL;
        }
        from_disk_clip = is_clip;
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, bytes, (CFIndex)len, false);
        if (!url) { g2_dataless_leave(dl); return NULL; }
        src = CGImageSourceCreateWithURL(url, (__bridge CFDictionaryRef)@{ (__bridge NSString *)kCGImageSourceShouldCache: @NO });
        CFRelease(url);
    }
    if (!src) {
        if (from_disk_clip && sb_clip_blob_capture_enabled() && out_blob_miss) *out_blob_miss = true;
        g2_dataless_leave(dl);
        return NULL;
    }

    // Previews still decode at up to 1536 px here: that upright size is the logical size callers
    // lay out from. The cached texture below is resampled to the drawn size.
    NSInteger max_px = (kind == SWITCHBLADE_THUMB_PREVIEW) ? 1536 : ((kind == SWITCHBLADE_THUMB_CARD) ? 512 : 128);
    NSDictionary *opts = @{
        (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
        (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform: @YES,
        (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @(max_px),
        (__bridge NSString *)kCGImageSourceShouldCache: @NO,
        (__bridge NSString *)kCGImageSourceShouldCacheImmediately: @NO,
    };
    size_t frame = 0;
    CFStringRef type = CGImageSourceGetType(src);
    if (kind == SWITCHBLADE_THUMB_CARD && req_pw <= 32 * scale && type && CFEqual(type, CFSTR("com.apple.icns"))) {
        frame = select_icon_frame(src, req_pw <= 16 * scale ? 32 : 64);
    }
    CGImageRef cg = CGImageSourceCreateThumbnailAtIndex(src, frame, (__bridge CFDictionaryRef)opts);
    CFRelease(src);
    g2_dataless_leave(dl);
    if (!cg) {
        if (from_disk_clip && sb_clip_blob_capture_enabled() && out_blob_miss) *out_blob_miss = true;
        return NULL;
    }

    size_t sw = CGImageGetWidth(cg);
    size_t sh = CGImageGetHeight(cg);
    if (sw == 0 || sh == 0 || sw > 8192 || sh > 8192) {
        CGImageRelease(cg);
        return NULL;
    }

    uint16_t pw = req_pw;
    uint16_t ph = req_ph;
    SbPreviewPlan plan = { 0, 0, 0, 0, 0.0 };
    if (kind == SWITCHBLADE_THUMB_PREVIEW) {
        plan = sb_tcache_preview_plan((uint32_t)sw, (uint32_t)sh, req_pw, req_ph, rad_milli, scale);
        pw = plan.tex_w;
        ph = plan.tex_h;
    }
    if (pw == 0 || ph == 0) {
        CGImageRelease(cg);
        return NULL;
    }

    size_t bpr = (size_t)pw * 4u;
    uint8_t *rgba = calloc((size_t)ph, bpr);
    if (!rgba) {
        CGImageRelease(cg);
        return NULL;
    }

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(
        rgba, pw, ph, 8, bpr, cs,
        (CGBitmapInfo)(kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast)
    );
    CGColorSpaceRelease(cs);
    if (!ctx) {
        free(rgba);
        CGImageRelease(cg);
        return NULL;
    }

    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGRect bounds = CGRectMake(0.0, 0.0, (CGFloat)pw, (CGFloat)ph);
    CGFloat sc = fmax((CGFloat)pw / fmax((CGFloat)sw, 1.0), (CGFloat)ph / fmax((CGFloat)sh, 1.0));
    CGRect fill_rect = CGRectMake(((CGFloat)pw - (CGFloat)sw * sc) * 0.5, ((CGFloat)ph - (CGFloat)sh * sc) * 0.5, (CGFloat)sw * sc, (CGFloat)sh * sc);
    CGFloat clip_r = 0.0;
    CGRect draw_rect = fill_rect;
    if (kind == SWITCHBLADE_THUMB_MINI) {
        clip_r = (CGFloat)pw * 0.27;
    } else if (kind == SWITCHBLADE_THUMB_CONTACT) {
        clip_r = pw * 0.24;
    } else if (kind == SWITCHBLADE_THUMB_CARD) {
        CGFloat r_pt = (rad_milli > 0u) ? ((CGFloat)rad_milli / 16.0) : 8.0;
        clip_r = fmin(r_pt * (CGFloat)scale, fmin((CGFloat)pw, (CGFloat)ph) * 0.5);
    } else {
        // SWITCHBLADE_THUMB_PREVIEW: round proportionally to the target stage box so corners stay crisp.
        clip_r = (CGFloat)plan.radius;
        draw_rect = bounds;
    }
    CGPathRef clip_path = CGPathCreateWithRoundedRect(bounds, clip_r, clip_r, NULL);
    CGContextSaveGState(ctx);
    CGContextAddPath(ctx, clip_path);
    CGContextClip(ctx);
    CGContextDrawImage(ctx, draw_rect, cg);
    CGContextRestoreGState(ctx);
    CGPathRelease(clip_path);
    if (kind == SWITCHBLADE_THUMB_MINI) {
        CGPathRef rim_path = CGPathCreateWithRoundedRect(CGRectMake(0.75, 0.75, (CGFloat)pw - 1.5, (CGFloat)ph - 1.5), fmax(clip_r - 0.75, 1.0), fmax(clip_r - 0.75, 1.0), NULL);
        CGContextSetRGBStrokeColor(ctx, 1.0, 1.0, 1.0, 0.22);
        CGContextSetLineWidth(ctx, 1.5);
        CGContextAddPath(ctx, rim_path);
        CGContextStrokePath(ctx);
        CGPathRelease(rim_path);
    }

    CGContextRelease(ctx);
    CGImageRelease(cg);
    unpremultiply_rgba8(rgba, pw, ph);
    bool preview = (kind == SWITCHBLADE_THUMB_PREVIEW);
    *out = (ThumbDims){ .w = pw, .h = ph, .logical_w = preview ? plan.logical_w : pw, .logical_h = preview ? plan.logical_h : ph };
    return rgba;
}

static inline uint8_t *decode_thumb_dims(
    uint64_t kind, const uint8_t *bytes, size_t len, uint16_t req_pw, uint16_t req_ph,
    uint16_t rad_milli, float scale, ThumbDims *out
) {
    return decode_thumb_dims_ex(kind, bytes, len, req_pw, req_ph, rad_milli, scale, nil, out, NULL);
}

// Same decode, reporting only the texture size.
static inline uint8_t *decode_thumb_straight_rgba(
    uint64_t kind, const uint8_t *bytes, size_t len, uint16_t req_pw, uint16_t req_ph,
    uint16_t rad_milli, float scale, uint16_t *out_w, uint16_t *out_h
) {
    ThumbDims d = { 0 };
    uint8_t *rgba = decode_thumb_dims(kind, bytes, len, req_pw, req_ph, rad_milli, scale, &d);
    if (rgba) {
        *out_w = d.w;
        *out_h = d.h;
    }
    return rgba;
}

static void commit_ready_dims_ex(SwitchbladeThumbCache *tc, uint64_t key, uint64_t phash,
                                 uint64_t file_sig, ThumbDims d, uint8_t *rgba,
                                 bool blob_miss, uint64_t blob_seq) {
    bool wake = false;
    uint8_t *dropped = NULL;
    pthread_mutex_lock(&tc->mu);
    if (!atomic_load(&tc->shutdown)) {
        if (!current_thumb(key, switchblade_contacts_generation())) {
            clear_inflight_locked(tc, key);
        } else if (!is_inflight_locked(tc, key)) {
            // Evicted while decoding; discard stale pixels or failure.
        } else if (rgba) {
            if (tc->ready_count >= THUMB_READY_CAP) {
                dropped = tc->ready[0].rgba;
                clear_inflight_locked(tc, tc->ready[0].key);
                memmove(&tc->ready[0], &tc->ready[1], (THUMB_READY_CAP - 1u) * sizeof(ReadyThumb));
                tc->ready_count = THUMB_READY_CAP - 1u;
            }
            tc->ready[tc->ready_count++] = (ReadyThumb){
                .key = key, .path_hash = phash, .file_sig = file_sig, .w = d.w, .h = d.h,
                .logical_w = d.logical_w, .logical_h = d.logical_h, .rgba = rgba,
            };
            rgba = NULL;
            wake = true;
        } else {
            clear_inflight_locked(tc, key);
            mark_failed_ex_locked(tc, key, phash, blob_miss ? THUMB_BLOB_RETRY_NS : 0uLL, blob_miss ? 0uLL : blob_seq);
        }
    }
    pthread_mutex_unlock(&tc->mu);
    free(dropped);
    free(rgba);
    if (wake && tc->host != 0) {
        (void)blood_ui_post_event(tc->host, SWITCHBLADE_EV_TICK, 0u, SWITCHBLADE_TICK_ANIMATION, 0);
    }
}

static void thumb_release_pending_blob_bytes(SwitchbladeThumbCache *tc, size_t blob_len) {
    if (blob_len == 0u) return;
    bool wake = false;
    pthread_mutex_lock(&tc->mu);
    tc->pending_blob_bytes = (tc->pending_blob_bytes >= blob_len) ? (tc->pending_blob_bytes - blob_len) : 0u;
    if (tc->blob_budget_deferred && !atomic_load(&tc->shutdown)) {
        tc->blob_budget_deferred = false;
        wake = true;
    }
    pthread_mutex_unlock(&tc->mu);
    if (wake && tc->host != 0) {
        (void)blood_ui_post_event(tc->host, SWITCHBLADE_EV_TICK, 0u, SWITCHBLADE_TICK_ANIMATION, 0);
    }
}

static void commit_ready_thumb(SwitchbladeThumbCache *tc, uint64_t key, uint64_t phash, uint64_t file_sig, uint16_t w, uint16_t h, uint8_t *rgba) {
    commit_ready_dims_ex(tc, key, phash, file_sig, (ThumbDims){ .w = w, .h = h, .logical_w = w, .logical_h = h }, rgba, false, 0uLL);
}
