// Bounded, thread-safe in-memory PNG cache for encrypted clipboard images (shared across macOS,
// Linux, and Windows). When clipboard encryption is enabled, captured PNGs land here instead of
// touching disk in plaintext, and Blood stages decrypted PNGs here for thumbnails and paste-back.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SB_CLIP_BLOB_MAX_SLOTS      16u
#define SB_CLIP_BLOB_MAX_ITEM_BYTES (16u * 1024u * 1024u)
// Sized to hold a full 12-row visible page of ~5-8 MiB Retina screenshots without evicting
// earlier rows before their thumbnails decode.
#define SB_CLIP_BLOB_MAX_TOTAL      (96u * 1024u * 1024u)
#define SB_CLIP_BLOB_MAX_PATH       4096u
// On POSIX, payloads at or above this size use private anonymous mmap so trimming returns
// physical pages immediately instead of keeping them inside the heap allocator.
#define SB_CLIP_BLOB_MMAP_MIN_BYTES (1024u * 1024u)

// Opaque handle to an immutable, reference-counted staged payload.
typedef struct SbClipBlobRef SbClipBlobRef;

// Invoked outside the cache lock whenever a slot is inserted or marked as persisted on disk.
typedef void (*SbClipBlobPersistedCb)(void);

// True when newly polled clipboard-history images must stay in memory instead of writing to disk.
bool sb_clip_blob_capture_enabled(void);
void sb_clip_blob_set_capture(bool enabled);

// Register or clear the callback invoked after an entry becomes persisted.
void sb_clip_blob_set_persisted_cb(SbClipBlobPersistedCb cb);

// True when `path` targets the clipboard-history `clip-images` directory (not e.g. `chat-paste`).
bool sb_clip_blob_is_clip_image_path(const char *path, size_t path_len);

// Insert or replace `path` with a copy of `data[0..len]` (unpersisted), evicting LRU entries.
bool sb_clip_blob_put(const char *path, size_t path_len, const uint8_t *data, size_t len);

// Insert or replace `path` with a copy of `data[0..len]` already backed by an encrypted disk file.
bool sb_clip_blob_put_persisted(const char *path, size_t path_len, const uint8_t *data, size_t len);

// Atomically retain the immutable payload and its put sequence for `path` (or NULL if absent).
// Caller must release the returned handle with `sb_clip_blob_release`.
SbClipBlobRef *sb_clip_blob_retain(
    const char *path, size_t path_len,
    const uint8_t **out_data, size_t *out_len, uint64_t *out_seq
);

// Release a handle returned by `sb_clip_blob_retain`. On the final release, securely wipes and
// frees (or unmaps) the payload outside the cache lock. Safe to call with NULL.
void sb_clip_blob_release(SbClipBlobRef *ref);

// Return a malloc'd copy of the staged bytes for `path` (or NULL if absent). Caller frees.
uint8_t *sb_clip_blob_copy(const char *path, size_t path_len, size_t *out_len);

// Return the monotonic non-zero put sequence for `path` if currently staged, or 0 if absent.
uint64_t sb_clip_blob_put_seq(const char *path, size_t path_len);

// Mark `path` as durably persisted on disk only if its current put sequence equals `expected_seq`.
bool sb_clip_blob_mark_persisted(const char *path, size_t path_len, uint64_t expected_seq);

// Drop all persisted slots from lookup and release/wipe them outside the cache lock.
// Unpersisted captures are never trimmed; in-flight readers keep their retained bytes until release.
size_t sb_clip_blob_trim_persisted(void);

// Remove `path` if present and release it outside the cache lock. Returns true when removed.
bool sb_clip_blob_remove(const char *path, size_t path_len);

// Drop and release every staged entry outside the cache lock (leaves the capture flag unchanged).
void sb_clip_blob_clear(void);

// Secure byte wipe that compilers cannot dead-store-eliminate.
void sb_clip_blob_wipe(void *ptr, size_t len);

#ifdef __cplusplus
}
#endif