// clang -std=c23 -O2 -Wall -Wextra -Werror tests/text_bidi_win_core_test.c -o .build/text_bidi_win_core_test
// Pure unit tests for Windows DirectWrite BiDi helpers and UAX #9 L2 reordering (#1343).
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../libs/ui/win/text_bidi_win_core.h"

typedef struct {
    char  id;
    float adv;
    float dx;
} FakeGlyph;

typedef struct {
    uint32_t cl;
    float    adv;
} FakeClusterGlyph;

static bool near_f(float a, float b) {
    return fabsf(a - b) < 1e-4f;
}

static void test_bidi_caret_offsets(void) {
    const uint32_t flag_mask = 0x3FFFFFFFu;

    // Pure RTL Arabic "مرحبا" (10 UTF-8 bytes, 5 UTF-16 units) with whole-line
    // shaped widths where medial beh (3.0) + final alef (2.5) is narrower than
    // an isolated prefix's final beh (~9.0). Visual order: [4, 3, 2, 1, 0].
    {
        const uint8_t text[] = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7";
        const uint64_t stops[] = { 0, 2, 4, 6, 8, 10 };
        const uint8_t levels[] = { 1, 1, 1, 1, 1 };
        FakeClusterGlyph g[] = {
            { 0u, 5.0f }, { 1u, 6.0f }, { 2u, 7.0f }, { 3u, 3.0f }, { 4u, 2.5f },
        };
        uint8_t gl[5] = { 1, 1, 1, 1, 1 };
        FakeClusterGlyph tmp;
        ui_win_bidi_reorder_l2(g, sizeof(g[0]), gl, 5u, &tmp);
        float x0[5], x1[5], out[6];
        assert(ui_win_bidi_cluster_spans(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 5u, 5u, 23.5f, x0, x1));
        assert(ui_win_bidi_caret_offsets(
            text, 10u, 5u, levels, true, x0, x1, 23.5f, 1.0f, stops, 6u, out));
        assert(near_f(out[0], 23.5f));
        assert(near_f(out[1], 18.5f));
        assert(near_f(out[2], 12.5f));
        assert(near_f(out[3], 5.5f));
        assert(near_f(out[4], 2.5f));
        assert(near_f(out[5], 0.0f));
        for (size_t i = 0; i < 5; i++) assert(out[i] > out[i + 1]);

        // Scale = 2.0 converts px to pt.
        assert(ui_win_bidi_caret_offsets(
            text, 10u, 5u, levels, true, x0, x1, 23.5f, 2.0f, stops, 6u, out));
        assert(near_f(out[0], 11.75f) && near_f(out[4], 1.25f) && near_f(out[5], 0.0f));

        // Fail-closed invalid stops: duplicate, non-monotonic, past end, continuation byte.
        const uint64_t dup[] = { 0, 4, 4, 10 };
        const uint64_t bad[] = { 0, 6, 4, 10 };
        const uint64_t past[] = { 0, 2, 11 };
        const uint64_t cont[] = { 0, 1, 10 };
        assert(!ui_win_bidi_caret_offsets(text, 10u, 5u, levels, true, x0, x1, 23.5f, 1.0f, dup, 4u, out));
        assert(!ui_win_bidi_caret_offsets(text, 10u, 5u, levels, true, x0, x1, 23.5f, 1.0f, bad, 4u, out));
        assert(!ui_win_bidi_caret_offsets(text, 10u, 5u, levels, true, x0, x1, 23.5f, 1.0f, past, 3u, out));
        assert(!ui_win_bidi_caret_offsets(text, 10u, 5u, levels, true, x0, x1, 23.5f, 1.0f, cont, 3u, out));
    }

    // Arabic lam-alef ligature "لا" (2 UTF-16 units mapped to 1 glyph cluster).
    {
        const uint8_t text[] = "\xD9\x84\xD8\xA7";
        const uint64_t stops[] = { 0, 2, 4 };
        const uint8_t levels[] = { 1, 1 };
        const FakeClusterGlyph g[] = { { 0u, 8.0f } };
        float x0[2], x1[2], out[3];
        assert(ui_win_bidi_cluster_spans(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 1u, 2u, 8.0f, x0, x1));
        assert(ui_win_bidi_caret_offsets(
            text, 4u, 2u, levels, true, x0, x1, 8.0f, 1.0f, stops, 3u, out));
        assert(near_f(out[0], 8.0f) && near_f(out[1], 4.0f) && near_f(out[2], 0.0f));
    }

    // Multi-glyph RTL cluster (base + zero-width combining mark) + high flag bits masked.
    {
        const uint8_t text[] = "\xD7\xA9\xD6\xB8\xD7\x9C"; // shin + qamats, lamed
        const uint64_t stops[] = { 0, 4, 6 };
        const uint8_t levels[] = { 1, 1, 1 };
        FakeClusterGlyph g[] = {
            { 0u | 0x40000000u, 10.0f }, { 0u, 0.0f }, { 2u | 0x80000000u, 7.0f },
        };
        uint8_t gl[3] = { 1, 1, 1 };
        FakeClusterGlyph tmp;
        ui_win_bidi_reorder_l2(g, sizeof(g[0]), gl, 3u, &tmp);
        float x0[3], x1[3], out[3];
        assert(ui_win_bidi_cluster_spans(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 3u, 3u, 17.0f, x0, x1));
        assert(ui_win_bidi_caret_offsets(
            text, 6u, 3u, levels, true, x0, x1, 17.0f, 1.0f, stops, 3u, out));
        assert(near_f(out[0], 17.0f) && near_f(out[1], 7.0f) && near_f(out[2], 0.0f));
    }

    // Mixed LTR + RTL + EN "b.ש21": levels [0, 0, 1, 2, 2], visual [b][.][2][1][ש].
    // Matches libs/ui/field_offsets_tests.blood exact table stops.
    {
        const uint8_t text[] = "b.\xD7\xA9" "21";
        const uint64_t stops[] = { 0, 1, 2, 4, 5, 6 };
        const uint8_t levels[] = { 0, 0, 1, 2, 2 };
        FakeClusterGlyph g[] = {
            { 0u, 8.5f }, { 1u, 2.875f }, { 2u, 10.25f }, { 3u, 6.875f }, { 4u, 6.0f },
        };
        uint8_t gl[5] = { 0, 0, 1, 2, 2 };
        FakeClusterGlyph tmp;
        ui_win_bidi_reorder_l2(g, sizeof(g[0]), gl, 5u, &tmp);
        float x0[5], x1[5], out[6];
        assert(ui_win_bidi_cluster_spans(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 5u, 5u, 34.5f, x0, x1));
        assert(ui_win_bidi_caret_offsets(
            text, 6u, 5u, levels, false, x0, x1, 34.5f, 1.0f, stops, 6u, out));
        assert(near_f(out[0], 0.0f) && near_f(out[1], 8.5f) && near_f(out[2], 11.375f));
        assert(near_f(out[3], 24.25f) && near_f(out[4], 18.25f) && near_f(out[5], 34.5f));
    }

    // RTL paragraph bracketed by digits "12 ש 34": levels [2,2, 1, 1, 1, 2,2],
    // visual [3][4][ ][ש][ ][1][2].
    {
        const uint8_t text[] = "12 \xD7\xA9 34";
        const uint64_t stops[] = { 0, 1, 2, 3, 5, 6, 7, 8 };
        const uint8_t levels[] = { 2, 2, 1, 1, 1, 2, 2 };
        FakeClusterGlyph g[] = {
            { 0u, 6.0f }, { 1u, 6.0f }, { 2u, 4.0f }, { 3u, 10.0f },
            { 4u, 4.0f }, { 5u, 6.0f }, { 6u, 6.0f },
        };
        uint8_t gl[7] = { 2, 2, 1, 1, 1, 2, 2 };
        FakeClusterGlyph tmp;
        ui_win_bidi_reorder_l2(g, sizeof(g[0]), gl, 7u, &tmp);
        float x0[7], x1[7], out[8];
        assert(ui_win_bidi_cluster_spans(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 7u, 7u, 42.0f, x0, x1));
        assert(ui_win_bidi_caret_offsets(
            text, 8u, 7u, levels, true, x0, x1, 42.0f, 1.0f, stops, 8u, out));
        assert(near_f(out[0], 42.0f) && near_f(out[1], 36.0f) && near_f(out[2], 30.0f));
        assert(near_f(out[3], 26.0f) && near_f(out[4], 16.0f) && near_f(out[5], 12.0f));
        assert(near_f(out[6], 6.0f) && near_f(out[7], 0.0f));
    }

    // Surrogate-pair RTL scalar U+10800 (4 UTF-8 bytes, 2 UTF-16 units) + U+05D0.
    {
        const uint8_t text[] = "\xF0\x90\xA0\x80\xD7\x90";
        const uint64_t stops[] = { 0, 4, 6 };
        const uint8_t levels[] = { 1, 1, 1 };
        const FakeClusterGlyph g[] = { { 2u, 9.0f }, { 0u, 11.0f } };
        float x0[3], x1[3], out[3];
        assert(ui_win_bidi_cluster_spans(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 2u, 3u, 20.0f, x0, x1));
        assert(ui_win_bidi_caret_offsets(
            text, 6u, 3u, levels, true, x0, x1, 20.0f, 1.0f, stops, 3u, out));
        assert(near_f(out[0], 20.0f) && near_f(out[1], 9.0f) && near_f(out[2], 0.0f));
    }

    // Fail-closed cluster span checks: missing 0, non-contiguous duplicate, OOB, NaN, level cross.
    {
        float x0[3], x1[3], out[2];
        const FakeClusterGlyph no_zero[] = { { 1u, 5.0f } };
        const FakeClusterGlyph split[] = { { 0u, 5.0f }, { 1u, 4.0f }, { 0u, 2.0f } };
        const FakeClusterGlyph oob[] = { { 0u, 5.0f }, { 3u, 4.0f } };
        const FakeClusterGlyph nan_g[] = { { 0u, NAN } };
        assert(!ui_win_bidi_cluster_spans(no_zero, sizeof(no_zero[0]), 0u, flag_mask, sizeof(uint32_t), 1u, 2u, 5.0f, x0, x1));
        assert(!ui_win_bidi_cluster_spans(split, sizeof(split[0]), 0u, flag_mask, sizeof(uint32_t), 3u, 2u, 11.0f, x0, x1));
        assert(!ui_win_bidi_cluster_spans(oob, sizeof(oob[0]), 0u, flag_mask, sizeof(uint32_t), 2u, 2u, 9.0f, x0, x1));
        assert(!ui_win_bidi_cluster_spans(nan_g, sizeof(nan_g[0]), 0u, flag_mask, sizeof(uint32_t), 1u, 1u, 5.0f, x0, x1));

        const FakeClusterGlyph cross[] = { { 0u, 5.0f } };
        const uint8_t cross_lvl[] = { 0, 1 };
        const uint8_t text[] = "a\xD7\x90";
        const uint64_t stops[] = { 0, 1 };
        assert(ui_win_bidi_cluster_spans(cross, sizeof(cross[0]), 0u, flag_mask, sizeof(uint32_t), 1u, 2u, 5.0f, x0, x1));
        assert(!ui_win_bidi_caret_offsets(text, 3u, 2u, cross_lvl, false, x0, x1, 5.0f, 1.0f, stops, 2u, out));
    }
}

static void test_bidi_truncate_span(void) {
    const uint32_t flag_mask = 0x3FFFFFFFu;

    // LTR: keeps visual-left prefix [0, 3) and puts ellipsis on the right.
    {
        const FakeClusterGlyph g[] = {
            { 0u, 10.0f }, { 1u, 10.0f }, { 2u, 10.0f }, { 3u, 10.0f }, { 4u, 10.0f },
        };
        UiWinTruncSpan s = ui_win_bidi_truncate_span(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 5u, 35.0f, false);
        assert(!s.ell_left && s.start == 0u && s.end == 3u && near_f(s.kept_w, 30.0f));
    }

    // Pure RTL after L2 reorder: logical [0..5] -> visual [5, 4, 3, 2, 1, 0].
    // Truncating to 35 px keeps logical start {0, 1, 2} (visual [3, 6)) with ellipsis on the left.
    {
        FakeClusterGlyph g[] = {
            { 0u, 10.0f }, { 1u, 10.0f }, { 2u, 10.0f },
            { 3u, 10.0f }, { 4u, 10.0f }, { 5u, 10.0f },
        };
        uint8_t lv[6] = { 1, 1, 1, 1, 1, 1 };
        FakeClusterGlyph tmp;
        ui_win_bidi_reorder_l2(g, sizeof(g[0]), lv, 6u, &tmp);
        UiWinTruncSpan s = ui_win_bidi_truncate_span(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 6u, 35.0f, true);
        assert(s.ell_left && s.start == 3u && s.end == 6u && near_f(s.kept_w, 30.0f));
        assert(g[s.start].cl == 2u && g[s.end - 1u].cl == 0u);
    }

    // RTL multi-glyph cluster (base + zero-width combining mark) with high flag bits set:
    // logical [base(cl=0,10), mark(cl=0,0), base(cl=2,8), mark(cl=2,0), base(cl=4,9)]
    // -> visual [cl=4, mark2, base2, mark0, base0]. Never splits a mark from its base.
    {
        FakeClusterGlyph g[] = {
            { 0u | 0x40000000u, 10.0f }, { 0u, 0.0f },
            { 2u, 8.0f }, { 2u | 0x80000000u, 0.0f },
            { 4u, 9.0f },
        };
        uint8_t lv[5] = { 1, 1, 1, 1, 1 };
        FakeClusterGlyph tmp;
        ui_win_bidi_reorder_l2(g, sizeof(g[0]), lv, 5u, &tmp);

        UiWinTruncSpan fit_two = ui_win_bidi_truncate_span(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 5u, 18.0f, true);
        assert(fit_two.ell_left && fit_two.start == 1u && fit_two.end == 5u && near_f(fit_two.kept_w, 18.0f));

        UiWinTruncSpan fit_one = ui_win_bidi_truncate_span(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 5u, 17.5f, true);
        assert(fit_one.ell_left && fit_one.start == 3u && fit_one.end == 5u && near_f(fit_one.kept_w, 10.0f));
    }

    // Mixed RTL paragraph "12 ש 34" (levels [2,2,1,1,1,2,2]): visual [3][4][ ][ש][ ][1][2].
    // Keeping 22 px retains the leading "12 " (6 + 6 + 4 = 16 px) on the visual right.
    {
        FakeClusterGlyph g[] = {
            { 0u, 6.0f }, { 1u, 6.0f }, { 2u, 4.0f }, { 3u, 10.0f },
            { 4u, 4.0f }, { 5u, 6.0f }, { 6u, 6.0f },
        };
        uint8_t lv[7] = { 2, 2, 1, 1, 1, 2, 2 };
        FakeClusterGlyph tmp;
        ui_win_bidi_reorder_l2(g, sizeof(g[0]), lv, 7u, &tmp);
        UiWinTruncSpan s = ui_win_bidi_truncate_span(
            g, sizeof(g[0]), offsetof(FakeClusterGlyph, cl), flag_mask,
            offsetof(FakeClusterGlyph, adv), 7u, 22.0f, true);
        assert(s.ell_left && s.start == 4u && s.end == 7u && near_f(s.kept_w, 16.0f));
    }

    // Degenerate / fail-closed inputs: zero/negative/NaN width, empty, NULL, NaN advance.
    {
        const FakeClusterGlyph g[] = { { 0u, 10.0f }, { 1u, NAN } };
        UiWinTruncSpan z_ltr = ui_win_bidi_truncate_span(
            g, sizeof(g[0]), 0u, flag_mask, sizeof(uint32_t), 2u, 0.0f, false);
        assert(!z_ltr.ell_left && z_ltr.start == 0u && z_ltr.end == 0u && z_ltr.kept_w == 0.0f);
        UiWinTruncSpan z_rtl = ui_win_bidi_truncate_span(
            g, sizeof(g[0]), 0u, flag_mask, sizeof(uint32_t), 2u, -5.0f, true);
        assert(z_rtl.ell_left && z_rtl.start == 2u && z_rtl.end == 2u && z_rtl.kept_w == 0.0f);
        UiWinTruncSpan nan_w = ui_win_bidi_truncate_span(
            g, sizeof(g[0]), 0u, flag_mask, sizeof(uint32_t), 2u, NAN, true);
        assert(nan_w.start == 2u && nan_w.end == 2u);
        UiWinTruncSpan nan_adv = ui_win_bidi_truncate_span(
            g, sizeof(g[0]), 0u, flag_mask, sizeof(uint32_t), 2u, 50.0f, true);
        assert(nan_adv.start == 2u && nan_adv.end == 2u);
        UiWinTruncSpan nul = ui_win_bidi_truncate_span(
            NULL, sizeof(g[0]), 0u, flag_mask, sizeof(uint32_t), 0u, 50.0f, false);
        assert(nul.start == 0u && nul.end == 0u);
    }
}

int main(void) {
    // Detection (ASCII, Hebrew, Arabic, surrogate-pair RTL U+10800, emoji).
    const uint16_t ascii[] = { 'h', 'e', 'l', 'l', 'o' };
    const uint16_t shalom[] = { 0x05E9u, 0x05DCu, 0x05D5u, 0x05DDu }; // shin, lamed, vav, final-mem
    const uint16_t marhaba[] = { 0x0645u, 0x0631u, 0x062Du, 0x0628u, 0x0627u };
    const uint16_t cypriot[] = { 0xD802u, 0xDC00u }; // U+10800 (R)
    const uint16_t emoji[] = { 0xD83Du, 0xDE00u };   // U+1F600 (ON)
    assert(!ui_win_u16_has_bidi(ascii, 5u));
    assert(ui_win_u16_has_bidi(shalom, 4u));
    assert(ui_win_u16_has_bidi(marhaba, 5u));
    assert(ui_win_u16_has_bidi(cypriot, 2u));
    assert(!ui_win_u16_has_bidi(emoji, 2u));

    // UAX #9 P2/P3 base paragraph direction.
    const uint16_t mix_ltr[] = { 'h', 'i', ' ', 0x05E9u, 0x05DCu, 0x05D5u, 0x05DDu, ' ', '1', '2', '3' };
    const uint16_t lead_num_rtl[] = { '1', '2', ' ', '(', 0x05E9u, ')', ' ', 'a' };
    const uint16_t lead_emoji_rtl[] = { 0xD83Du, 0xDE00u, ' ', 0x0645u };
    const uint16_t lead_lrm_rtl[] = { 0x200Eu, 0x05E9u };
    const uint16_t lead_rlm_ltr[] = { 0x200Fu, 'a' };
    const uint16_t neutral[] = { '1', '2', '3', '!' };
    assert(!ui_win_u16_base_is_rtl(ascii, 5u));
    assert(ui_win_u16_base_is_rtl(shalom, 4u));
    assert(ui_win_u16_base_is_rtl(marhaba, 5u));
    assert(!ui_win_u16_base_is_rtl(mix_ltr, 11u));
    assert(ui_win_u16_base_is_rtl(lead_num_rtl, 8u));
    assert(ui_win_u16_base_is_rtl(lead_emoji_rtl, 4u));
    assert(!ui_win_u16_base_is_rtl(lead_lrm_rtl, 2u));
    assert(ui_win_u16_base_is_rtl(lead_rlm_ltr, 2u));
    assert(!ui_win_u16_base_is_rtl(neutral, 4u));

    // Level-run splitting.
    const uint8_t lv[] = { 0, 0, 1, 1, 1, 2, 2, 0 };
    assert(ui_win_bidi_run_len(lv, 0u, 8u) == 2u);
    assert(ui_win_bidi_run_len(lv, 2u, 6u) == 3u);
    assert(ui_win_bidi_run_len(lv, 2u, 2u) == 2u);
    assert(ui_win_bidi_run_len(lv, 5u, 3u) == 2u);

    // Pure RTL "shalom": logical [S, L, V, M] -> visual [M, V, L, S].
    {
        char g[] = { 'S', 'L', 'V', 'M' };
        uint8_t l[] = { 1, 1, 1, 1 };
        char tmp = 0;
        ui_win_bidi_reorder_l2(g, sizeof(char), l, 4u, &tmp);
        assert(memcmp(g, "MVLS", 4u) == 0);
    }

    // Mixed LTR + RTL + number: "hi SLVM 123" with UAX #9 levels [0,0,0, 1,1,1,1,1, 2,2,2]
    // -> visual "hi 123 MVLS" (English and number stay LTR, Hebrew reverses to RTL).
    {
        char g[] = "hi SLVM 123";
        uint8_t l[] = { 0, 0, 0, 1, 1, 1, 1, 1, 2, 2, 2 };
        char tmp = 0;
        ui_win_bidi_reorder_l2(g, sizeof(char), l, 11u, &tmp);
        assert(memcmp(g, "hi 123 MVLS", 11u) == 0);
    }

    // Pure LTR (no odd level): untouched.
    {
        char g[] = "abcdef";
        uint8_t l[] = { 0, 0, 0, 0, 0, 0 };
        char tmp = 0;
        ui_win_bidi_reorder_l2(g, sizeof(char), l, 6u, &tmp);
        assert(memcmp(g, "abcdef", 6u) == 0);
    }

    // Nested level 3 inside level 2 inside level 1: "A bc DE f G" -> [1, 2,2, 3,3, 2, 1].
    {
        char g[] = { 'A', 'b', 'c', 'D', 'E', 'f', 'G' };
        uint8_t l[] = { 1, 2, 2, 3, 3, 2, 1 };
        char tmp = 0;
        ui_win_bidi_reorder_l2(g, sizeof(char), l, 7u, &tmp);
        assert(memcmp(g, "GbcEDfA", 7u) == 0);
    }

    // RTL base glyph + zero-width combining mark: reversed LTR placement with negated
    // advanceOffset matches DirectWrite's right-to-left pen (x -= adv; draw at x - off).
    {
        const float off_b = 1.5f, off_m = -3.0f;
        FakeGlyph g[2] = {
            { 'B', 10.0f, ui_win_bidi_glyph_dx(off_b, true) },
            { 'M', 0.0f,  ui_win_bidi_glyph_dx(off_m, true) },
        };
        uint8_t l[2] = { 1, 1 };
        FakeGlyph tmp;
        ui_win_bidi_reorder_l2(g, sizeof(FakeGlyph), l, 2u, &tmp);
        assert(g[0].id == 'M' && g[1].id == 'B');
        float pen = 100.0f;
        float x_m = pen + g[0].dx; pen += g[0].adv;
        float x_b = pen + g[1].dx; pen += g[1].adv;
        assert(fabsf(x_b - (100.0f - off_b)) < 1e-5f);
        assert(fabsf(x_m - (100.0f - off_m)) < 1e-5f);
        assert(fabsf(pen - 110.0f) < 1e-5f);
        assert(fabsf(ui_win_bidi_glyph_dx(2.5f, false) - 2.5f) < 1e-5f);
    }

    test_bidi_caret_offsets();
    test_bidi_truncate_span();

    printf("text_bidi_win_core_test: ok\n");
    return 0;
}
