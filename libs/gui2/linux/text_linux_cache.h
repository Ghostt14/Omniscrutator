// Bounded, exact 4-way set-associative pixel-width cache for gui2_linux_text_measure_milli.
// Keyed by (px_q4, wkey, exact UTF-8 bytes) with no hash-only hits and no FontSlot* pointers.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define SB_TEXT_WIDTH_CACHE_SLOTS 2048u
#define SB_TEXT_WIDTH_CACHE_WAYS  4u
#define SB_TEXT_WIDTH_CACHE_SETS  (SB_TEXT_WIDTH_CACHE_SLOTS / SB_TEXT_WIDTH_CACHE_WAYS)
#define SB_TEXT_WIDTH_MAX_BYTES   96u

typedef struct {
    uint32_t hash;
    uint32_t px_q4;
    float    width_px;
    uint8_t  wkey;
    uint8_t  len; // 0 = empty; valid entries hold 1..SB_TEXT_WIDTH_MAX_BYTES.
    uint8_t  bytes[SB_TEXT_WIDTH_MAX_BYTES];
} SbTextWidthEntry;

typedef struct {
    SbTextWidthEntry entries[SB_TEXT_WIDTH_CACHE_SLOTS];
    uint8_t          hand[SB_TEXT_WIDTH_CACHE_SETS];
} SbTextWidthCache;

_Static_assert(sizeof(SbTextWidthCache) < 256u * 1024u, "width cache must stay under 256 KiB");

static inline float sb_text_norm_scale(float scale) {
    return (isfinite(scale) && scale > 0.0f) ? scale : 1.0f;
}

// Quarter-pixel font size (16 q4 = 4 px floor so 1x and 0.9x UI text keeps its real pt size).
static inline uint32_t sb_text_font_px_q4(uint16_t size_milli, float norm_scale) {
    float pt = (float)size_milli / 16.0f;
    if (pt < 6.0f) pt = 6.0f;
    return (uint32_t)fmaxf(16.0f, roundf(pt * norm_scale * 4.0f));
}

static inline uint32_t sb_text_width_hash(uint32_t px_q4, uint8_t wkey, const uint8_t *utf8, uint32_t len) {
    uint64_t h = 14695981039346656037uLL;
    for (uint32_t i = 0u; i < len; i++) {
        h = (h ^ utf8[i]) * 1099511628211uLL;
    }
    h = (h ^ px_q4) * 1099511628211uLL;
    h = (h ^ wkey) * 1099511628211uLL;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccduLL;
    h ^= h >> 33;
    return (uint32_t)h;
}

static inline bool sb_text_width_lookup(
    const SbTextWidthCache *c, uint32_t px_q4, uint8_t wkey,
    const uint8_t *utf8, uint32_t len, uint32_t *out_hash, float *out_px
) {
    if (len == 0u || len > SB_TEXT_WIDTH_MAX_BYTES) return false;
    uint32_t h = sb_text_width_hash(px_q4, wkey, utf8, len);
    if (out_hash) *out_hash = h;
    const SbTextWidthEntry *set = &c->entries[(h & (SB_TEXT_WIDTH_CACHE_SETS - 1u)) * SB_TEXT_WIDTH_CACHE_WAYS];
    for (uint32_t w = 0u; w < SB_TEXT_WIDTH_CACHE_WAYS; w++) {
        const SbTextWidthEntry *e = &set[w];
        if (e->len == 0u) return false;
        if (e->hash == h && e->px_q4 == px_q4 && e->wkey == wkey &&
            e->len == len && memcmp(e->bytes, utf8, len) == 0) {
            *out_px = e->width_px;
            return true;
        }
    }
    return false;
}

static inline void sb_text_width_store(
    SbTextWidthCache *c, uint32_t hash, uint32_t px_q4, uint8_t wkey,
    const uint8_t *utf8, uint32_t len, float width_px
) {
    if (len == 0u || len > SB_TEXT_WIDTH_MAX_BYTES) return;
    uint32_t si = hash & (SB_TEXT_WIDTH_CACHE_SETS - 1u);
    SbTextWidthEntry *set = &c->entries[si * SB_TEXT_WIDTH_CACHE_WAYS];
    uint32_t dst = SB_TEXT_WIDTH_CACHE_WAYS;
    for (uint32_t w = 0u; w < SB_TEXT_WIDTH_CACHE_WAYS; w++) {
        SbTextWidthEntry *e = &set[w];
        if (e->len == 0u) { dst = w; break; }
        if (e->hash == hash && e->px_q4 == px_q4 && e->wkey == wkey &&
            e->len == len && memcmp(e->bytes, utf8, len) == 0) {
            e->width_px = width_px;
            return;
        }
    }
    if (dst == SB_TEXT_WIDTH_CACHE_WAYS) {
        dst = c->hand[si] & (SB_TEXT_WIDTH_CACHE_WAYS - 1u);
        c->hand[si] = (uint8_t)((dst + 1u) & (SB_TEXT_WIDTH_CACHE_WAYS - 1u));
    }
    SbTextWidthEntry *e = &set[dst];
    e->hash = hash;
    e->px_q4 = px_q4;
    e->width_px = width_px;
    e->wkey = wkey;
    e->len = (uint8_t)len;
    memcpy(e->bytes, utf8, len);
}
