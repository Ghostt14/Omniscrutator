// clang -std=c23 -O2 -Wall -Wextra -Werror tests/media_win_core_test.c -o .build/media_win_core_test
// Pure checks for Windows SMTC timeline conversion, playback rate scaling, and NOW TSV formatting.
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../libs/switchblade_host/win/media_win_core.h"

#define SEC (1000LL * SB_MEDIA_TICKS_PER_MS)

static void test_nonzero_start_time(void) {
    // #716: paused item spanning [30s, 150s] starts at 0 ms, not 30,000 ms, and advances to 1,000 ms.
    SbMediaTimelineMs at_start = sb_media_timeline_compute(
        30 * SEC, 150 * SEC, 30 * SEC, 97 * SEC, 100 * SEC, false, 1000);
    assert(at_start.pos_ms == 0 && at_start.dur_ms == 120000);

    SbMediaTimelineMs plus_one = sb_media_timeline_compute(
        30 * SEC, 150 * SEC, 31 * SEC, 97 * SEC, 100 * SEC, false, 1000);
    assert(plus_one.pos_ms == 1000 && plus_one.dur_ms == 120000);

    // Position slightly before a positive StartTime clamps to 0 instead of jumping to raw pos.
    SbMediaTimelineMs before_start = sb_media_timeline_compute(
        30 * SEC, 150 * SEC, 29 * SEC, 97 * SEC, 100 * SEC, false, 1000);
    assert(before_start.pos_ms == 0 && before_start.dur_ms == 120000);

    // Position past EndTime clamps to duration.
    SbMediaTimelineMs past_end = sb_media_timeline_compute(
        30 * SEC, 150 * SEC, 200 * SEC, 97 * SEC, 100 * SEC, false, 1000);
    assert(past_end.pos_ms == 120000 && past_end.dur_ms == 120000);

    // Zero-based control matches the nonzero-start item.
    SbMediaTimelineMs z0 = sb_media_timeline_compute(
        0, 120 * SEC, 0, 97 * SEC, 100 * SEC, false, 1000);
    SbMediaTimelineMs z1 = sb_media_timeline_compute(
        0, 120 * SEC, 1 * SEC, 97 * SEC, 100 * SEC, false, 1000);
    assert(z0.pos_ms == 0 && z0.dur_ms == 120000);
    assert(z1.pos_ms == 1000 && z1.dur_ms == 120000);

    // Negative start leaves duration unknown and keeps non-negative position.
    SbMediaTimelineMs neg_start = sb_media_timeline_compute(
        -10 * SEC, 120 * SEC, 5 * SEC, 0, 100 * SEC, false, 1000);
    assert(neg_start.pos_ms == 5000 && neg_start.dur_ms == 0);

    SbMediaTimelineMs neg_pos = sb_media_timeline_compute(
        -10 * SEC, 120 * SEC, -5 * SEC, 0, 100 * SEC, false, 1000);
    assert(neg_pos.pos_ms == 0 && neg_pos.dur_ms == 0);

    // Spans above 7 days leave duration unknown (0).
    int64_t huge_end = (SB_MEDIA_MS_MAX + 1) * SB_MEDIA_TICKS_PER_MS;
    SbMediaTimelineMs huge = sb_media_timeline_compute(
        0, huge_end, 10 * SEC, 0, 100 * SEC, false, 1000);
    assert(huge.pos_ms == 10000 && huge.dur_ms == 0);
}

static void test_playback_rate_conversion(void) {
    assert(sb_media_rate_x1000(1.0) == 1000);
    assert(sb_media_rate_x1000(2.0) == 2000);
    assert(sb_media_rate_x1000(0.5) == 500);
    assert(sb_media_rate_x1000(1.25) == 1250);
    assert(sb_media_rate_x1000(1.5) == 1500);
    assert(sb_media_rate_x1000(1.0006) == 1001);
    assert(sb_media_rate_x1000(100.0) == SB_MEDIA_RATE_MAX);
    assert(sb_media_rate_x1000(250.0) == SB_MEDIA_RATE_MAX);
    assert(sb_media_rate_x1000(1e300) == SB_MEDIA_RATE_MAX);

    // Non-positive, sub-rounding, and non-finite values default to 1.0x.
    assert(sb_media_rate_x1000(0.0) == SB_MEDIA_RATE_DEFAULT);
    assert(sb_media_rate_x1000(-0.0) == SB_MEDIA_RATE_DEFAULT);
    assert(sb_media_rate_x1000(-2.0) == SB_MEDIA_RATE_DEFAULT);
    assert(sb_media_rate_x1000(0.0004) == SB_MEDIA_RATE_DEFAULT);
    assert(sb_media_rate_x1000(NAN) == SB_MEDIA_RATE_DEFAULT);
    assert(sb_media_rate_x1000(INFINITY) == SB_MEDIA_RATE_DEFAULT);
    assert(sb_media_rate_x1000(-INFINITY) == SB_MEDIA_RATE_DEFAULT);
}

static void test_rate_scaled_interpolation(void) {
    // #717: 3 s sample age at 2x advances 10 s -> 16 s; 1x -> 13 s; paused -> 10 s.
    SbMediaTimelineMs r2 = sb_media_timeline_compute(
        0, 120 * SEC, 10 * SEC, 97 * SEC, 100 * SEC, true, 2000);
    assert(r2.pos_ms == 16000 && r2.dur_ms == 120000);

    SbMediaTimelineMs r1 = sb_media_timeline_compute(
        0, 120 * SEC, 10 * SEC, 97 * SEC, 100 * SEC, true, 1000);
    assert(r1.pos_ms == 13000 && r1.dur_ms == 120000);

    SbMediaTimelineMs paused = sb_media_timeline_compute(
        0, 120 * SEC, 10 * SEC, 97 * SEC, 100 * SEC, false, 2000);
    assert(paused.pos_ms == 10000 && paused.dur_ms == 120000);

    // Fractional speeds and combined nonzero start + 2x playback.
    SbMediaTimelineMs half = sb_media_timeline_compute(
        0, 120 * SEC, 10 * SEC, 97 * SEC, 100 * SEC, true, 500);
    assert(half.pos_ms == 11500 && half.dur_ms == 120000);

    SbMediaTimelineMs one_half = sb_media_timeline_compute(
        0, 120 * SEC, 10 * SEC, 97 * SEC, 100 * SEC, true, 1500);
    assert(one_half.pos_ms == 14500 && one_half.dur_ms == 120000);

    SbMediaTimelineMs shifted = sb_media_timeline_compute(
        30 * SEC, 150 * SEC, 30 * SEC, 97 * SEC, 100 * SEC, true, 2000);
    assert(shifted.pos_ms == 6000 && shifted.dur_ms == 120000);

    // Unset/non-positive rate defaults to 1x; extrapolated position clamps to duration.
    SbMediaTimelineMs def_rate = sb_media_timeline_compute(
        0, 120 * SEC, 10 * SEC, 97 * SEC, 100 * SEC, true, 0);
    assert(def_rate.pos_ms == 13000);

    SbMediaTimelineMs clamped = sb_media_timeline_compute(
        0, 120 * SEC, 118 * SEC, 97 * SEC, 100 * SEC, true, 2000);
    assert(clamped.pos_ms == 120000);

    // #825: samples 5 s or older still advance by rate-scaled age and clamp to duration.
    const int64_t now = 1000000 * SEC;
    SbMediaTimelineMs a49 = sb_media_timeline_compute(
        0, 240 * SEC, 10 * SEC, now - 4900 * SB_MEDIA_TICKS_PER_MS, now, true, 1000);
    assert(a49.pos_ms == 14900);

    SbMediaTimelineMs a5 = sb_media_timeline_compute(
        0, 240 * SEC, 10 * SEC, now - 5 * SEC, now, true, 1000);
    assert(a5.pos_ms == 15000);

    SbMediaTimelineMs a5_2x = sb_media_timeline_compute(
        0, 240 * SEC, 10 * SEC, now - 5 * SEC, now, true, 2000);
    assert(a5_2x.pos_ms == 20000);

    SbMediaTimelineMs a60 = sb_media_timeline_compute(
        0, 240 * SEC, 10 * SEC, now - 60 * SEC, now, true, 1000);
    assert(a60.pos_ms == 70000);

    SbMediaTimelineMs a60_15x = sb_media_timeline_compute(
        0, 240 * SEC, 10 * SEC, now - 60 * SEC, now, true, 1500);
    assert(a60_15x.pos_ms == 100000);

    SbMediaTimelineMs a120 = sb_media_timeline_compute(
        0, 240 * SEC, 10 * SEC, now - 120 * SEC, now, true, 1000);
    assert(a120.pos_ms == 130000);

    SbMediaTimelineMs a60_paused = sb_media_timeline_compute(
        0, 240 * SEC, 10 * SEC, now - 60 * SEC, now, false, 1000);
    assert(a60_paused.pos_ms == 10000);

    SbMediaTimelineMs a300 = sb_media_timeline_compute(
        0, 240 * SEC, 10 * SEC, now - 300 * SEC, now, true, 1000);
    assert(a300.pos_ms == 240000);

    // Huge sample age at max rate saturates without signed overflow.
    SbMediaTimelineMs huge_age_dur = sb_media_timeline_compute(
        0, 240 * SEC, 10 * SEC, 1, INT64_MAX, true, SB_MEDIA_RATE_MAX);
    assert(huge_age_dur.pos_ms == 240000);

    SbMediaTimelineMs huge_age_open = sb_media_timeline_compute(
        0, 0, 10 * SEC, 1, INT64_MAX, true, SB_MEDIA_RATE_MAX);
    assert(huge_age_open.pos_ms == INT64_MAX / SB_MEDIA_TICKS_PER_MS);

    // Missing (0) and future timestamps do not advance.
    SbMediaTimelineMs missing = sb_media_timeline_compute(
        0, 120 * SEC, 10 * SEC, 0, 100 * SEC, true, 2000);
    assert(missing.pos_ms == 10000);

    SbMediaTimelineMs future = sb_media_timeline_compute(
        0, 120 * SEC, 10 * SEC, 101 * SEC, 100 * SEC, true, 2000);
    assert(future.pos_ms == 10000);

    // Near-INT64_MAX position with unknown duration and max rate does not overflow.
    SbMediaTimelineMs max_pos = sb_media_timeline_compute(
        0, 0, INT64_MAX, 97 * SEC, 100 * SEC, true, 999999);
    assert(max_pos.pos_ms == INT64_MAX / SB_MEDIA_TICKS_PER_MS && max_pos.dur_ms == 0);
}

static void test_format_row(void) {
    char out[256];
    size_t n = sb_media_format_row(out, sizeof(out), "playing", "test", "test.exe",
                                   "A", "", "", 16000, 120000, 2000);
    const char *expected = "NOW\tplaying\ttest\ttest.exe\tA\t\t\t16000\t120000\t\t2000\n";
    assert(n == strlen(expected));
    assert(strcmp(out, expected) == 0);

    // Negative pos/dur clamp to 0; invalid rate defaults to 1000; huge rate caps at 100000.
    (void)sb_media_format_row(out, sizeof(out), "paused", "test", "", "fixture", "", "",
                              -5, -10, 0);
    assert(strcmp(out, "NOW\tpaused\ttest\t\tfixture\t\t\t0\t0\t\t1000\n") == 0);

    (void)sb_media_format_row(out, sizeof(out), "playing", "test", "", "A", "", "",
                              0, 60000, 999999);
    assert(strcmp(out, "NOW\tplaying\ttest\t\tA\t\t\t0\t60000\t\t100000\n") == 0);

    // Small and empty buffers stay safe.
    char tiny[8];
    size_t tn = sb_media_format_row(tiny, sizeof(tiny), "playing", "t", "", "A", "", "",
                                    0, 0, 1000);
    assert(tn == sizeof(tiny) - 1u && tiny[sizeof(tiny) - 1u] == '\0');
    assert(sb_media_format_row(NULL, 0u, "stopped", "", "", "", "", "", 0, 0, 1000) == 0u);
    assert(sb_media_format_row(tiny, 0u, "stopped", "", "", "", "", "", 0, 0, 1000) == 0u);
}

static void test_audio_container_group_hash(void) {
    char h1[SB_AUDIO_GROUP_HEX + 1u];
    char h2[SB_AUDIO_GROUP_HEX + 1u];
    const uint8_t zero[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    const uint8_t local_pc[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    const uint8_t a[8] = { 0x80, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
    const uint8_t b[8] = { 0x80, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x78 };

    assert(!sb_audio_container_group_hash(0u, 0u, 0u, zero, h1));
    assert(h1[0] == '\0');
    assert(!sb_audio_container_group_hash(0u, 0u, 0u, local_pc, h1));
    assert(h1[0] == '\0');
    assert(!sb_audio_container_group_hash(1u, 2u, 3u, NULL, h1));
    assert(!sb_audio_container_group_hash(1u, 2u, 3u, a, NULL));

    assert(sb_audio_container_group_hash(0x12345678u, 0x9ABCu, 0xDEF0u, a, h1));
    assert(sb_audio_container_group_hash(0x12345678u, 0x9ABCu, 0xDEF0u, a, h2));
    assert(strlen(h1) == SB_AUDIO_GROUP_HEX && strcmp(h1, h2) == 0);
    for (size_t i = 0u; i < SB_AUDIO_GROUP_HEX; i++) {
        char c = h1[i];
        assert((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }

    assert(sb_audio_container_group_hash(0x12345678u, 0x9ABCu, 0xDEF0u, b, h2));
    assert(strcmp(h1, h2) != 0);
}

int main(void) {
    test_nonzero_start_time();
    test_playback_rate_conversion();
    test_rate_scaled_interpolation();
    test_format_row();
    test_audio_container_group_hash();
    printf("media_win_core_test: ok\n");
    return 0;
}
