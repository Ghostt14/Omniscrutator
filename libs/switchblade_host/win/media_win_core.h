// Pure timeline, playback-rate, and NOW TSV row helpers for the Windows SMTC media host.
// No Win32 headers, so tests/media_win_core_test.c can compile and run on any host.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// WinRT TimeSpan and FILETIME both count 100 ns ticks.
#define SB_MEDIA_TICKS_PER_MS   10000LL
// 7 days keeps the 100 ns span arithmetic well inside int64 for any real track/podcast.
#define SB_MEDIA_MS_MAX         (7LL * 24LL * 3600LL * 1000LL)
// Matches src/audio/now_playing.blood (1000 = 1.0x, capped at 100.0x).
#define SB_MEDIA_RATE_DEFAULT   1000LL
#define SB_MEDIA_RATE_MAX       100000LL

typedef struct {
    int64_t pos_ms;
    int64_t dur_ms;
} SbMediaTimelineMs;

static inline int64_t sb_media_rate_clamp(int64_t rate_x1000) {
    if (rate_x1000 <= 0) return SB_MEDIA_RATE_DEFAULT;
    return rate_x1000 > SB_MEDIA_RATE_MAX ? SB_MEDIA_RATE_MAX : rate_x1000;
}

// Convert a WinRT PlaybackRate (1.0 = normal speed) to thousandths.
// Non-finite, non-positive, or sub-0.0005 values fall back to 1.0x.
static inline int64_t sb_media_rate_x1000(double rate) {
    if (!isfinite(rate) || rate <= 0.0) return SB_MEDIA_RATE_DEFAULT;
    const double max_rate = (double)SB_MEDIA_RATE_MAX / 1000.0;
    if (rate >= max_rate) return SB_MEDIA_RATE_MAX;
    int64_t scaled = (int64_t)(rate * 1000.0 + 0.5);
    return sb_media_rate_clamp(scaled);
}

// Convert SMTC timeline properties (all in 100 ns ticks) into elapsed position and duration in ms.
// When start >= 0, position is measured relative to start and clamped at 0 for pos <= start.
// While playing, a valid sample (0 < updated <= now) advances by age scaled by rate_x1000,
// saturating on overflow and clamping to duration when known.
static inline SbMediaTimelineMs sb_media_timeline_compute(int64_t start, int64_t end, int64_t pos,
                                                          int64_t updated, int64_t now,
                                                          bool playing, int64_t rate_x1000) {
    SbMediaTimelineMs out = { 0, 0 };
    int64_t span = (start >= 0 && end > start) ? end - start : 0;
    if (span > 0 && span / SB_MEDIA_TICKS_PER_MS <= SB_MEDIA_MS_MAX) {
        out.dur_ms = span / SB_MEDIA_TICKS_PER_MS;
    }

    int64_t rel = 0;
    if (start >= 0) {
        rel = pos > start ? pos - start : 0;
    } else if (pos > 0) {
        rel = pos;
    }

    if (out.dur_ms > 0) {
        int64_t limit = out.dur_ms * SB_MEDIA_TICKS_PER_MS;
        if (rel > limit) rel = limit;
    }

    if (playing && updated > 0 && updated <= now) {
        int64_t age = now - updated;
        int64_t rate = sb_media_rate_clamp(rate_x1000);
        // Split age by 1000 so (age * rate) / 1000 never overflows int64_t for arbitrarily old
        // samples (rate is in [1, 100000], r is in [0, 999]).
        int64_t q = age / 1000LL;
        int64_t r = age % 1000LL;
        int64_t adv = INT64_MAX;
        if (q <= INT64_MAX / rate) {
            int64_t hi = q * rate;
            int64_t lo = (r * rate) / 1000LL;
            adv = hi <= INT64_MAX - lo ? hi + lo : INT64_MAX;
        }
        rel = rel <= INT64_MAX - adv ? rel + adv : INT64_MAX;
    }

    if (out.dur_ms > 0) {
        int64_t limit = out.dur_ms * SB_MEDIA_TICKS_PER_MS;
        if (rel > limit) rel = limit;
    }

    out.pos_ms = rel / SB_MEDIA_TICKS_PER_MS;
    return out;
}

// Format the 11-column NOW TSV row (empty art column, trailing rate_x1000).
static inline size_t sb_media_format_row(char *out, size_t cap, const char *status,
                                         const char *app, const char *app_id, const char *title,
                                         const char *artist, const char *album,
                                         int64_t pos_ms, int64_t dur_ms, int64_t rate_x1000) {
    if (!out || cap == 0u) return 0u;
    int64_t pos = pos_ms > 0 ? pos_ms : 0;
    int64_t dur = dur_ms > 0 ? dur_ms : 0;
    int64_t rate = sb_media_rate_clamp(rate_x1000);
    int n = snprintf(out, cap, "NOW\t%s\t%s\t%s\t%s\t%s\t%s\t%lld\t%lld\t\t%lld\n",
                     status ? status : "", app ? app : "", app_id ? app_id : "",
                     title ? title : "", artist ? artist : "", album ? album : "",
                     (long long)pos, (long long)dur, (long long)rate);
    if (n < 0) {
        out[0] = 0;
        return 0u;
    }
    return (size_t)n < cap ? (size_t)n : cap - 1u;
}

#define SB_AUDIO_GROUP_HEX 32u

static inline uint64_t sb_audio_splitmix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15uLL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9uLL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBuLL;
    return x ^ (x >> 31);
}

// Hash a Windows DEVPKEY_Device_ContainerId GUID into a 32-char lowercase hex group fingerprint
// (matching audio_is_uid_hash in src/audio/audio.blood) so render and capture endpoints of the same
// physical headset pair without exposing raw GUIDs. Rejects the null GUID and the local-computer
// container GUID ({00000000-0000-0000-FFFF-FFFFFFFFFFFF}), which unrelated built-in devices share.
static inline bool sb_audio_container_group_hash(uint32_t d1, uint16_t d2, uint16_t d3,
                                                 const uint8_t d4[8],
                                                 char out_hex[SB_AUDIO_GROUP_HEX + 1u]) {
    if (!d4 || !out_hex) return false;
    out_hex[0] = '\0';
    if (d1 == 0u && d2 == 0u && d3 == 0u) {
        bool all_zero = true;
        bool all_ff = true;
        for (size_t i = 0u; i < 8u; i++) {
            if (d4[i] != 0x00u) all_zero = false;
            if (d4[i] != 0xFFu) all_ff = false;
        }
        if (all_zero || all_ff) return false;
    }
    uint8_t raw[16] = {
        (uint8_t)(d1 >> 24), (uint8_t)(d1 >> 16), (uint8_t)(d1 >> 8), (uint8_t)d1,
        (uint8_t)(d2 >> 8),  (uint8_t)d2,
        (uint8_t)(d3 >> 8),  (uint8_t)d3,
        d4[0], d4[1], d4[2], d4[3], d4[4], d4[5], d4[6], d4[7],
    };
    static const char k_domain[] = "switchblade:audio-group:v1:";
    uint64_t h0 = 0xCBF29CE484222325uLL;
    uint64_t h1 = 0x84222325CBF29CE4uLL;
    for (size_t i = 0u; i < sizeof(k_domain) - 1u; i++) {
        uint8_t b = (uint8_t)k_domain[i];
        h0 = (h0 ^ (uint64_t)b) * 0x100000001B3uLL;
        h1 = (h1 ^ (uint64_t)(b ^ 0x5Au)) * 0x100000001B3uLL;
    }
    for (size_t i = 0u; i < sizeof(raw); i++) {
        h0 = (h0 ^ (uint64_t)raw[i]) * 0x100000001B3uLL;
        h1 = (h1 ^ (uint64_t)raw[15u - i]) * 0x100000001B3uLL;
    }
    h0 = sb_audio_splitmix64(h0 ^ h1);
    h1 = sb_audio_splitmix64(h1 ^ 0xD1B54A32D192ED03uLL);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 16u; i++) {
        out_hex[i] = hex[(h0 >> ((15u - i) * 4u)) & 0x0Fu];
        out_hex[16u + i] = hex[(h1 >> ((15u - i) * 4u)) & 0x0Fu];
    }
    out_hex[SB_AUDIO_GROUP_HEX] = '\0';
    return true;
}
