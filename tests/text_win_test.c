// Headless DirectWrite unit test for libs/ui/win/text_win.c caret offsets (#1585).
// Verifies whole-line RTL Arabic/Hebrew and mixed-bidi caret stops directly
// against DirectWrite shaping, including shape-cache hits and fail-closed inputs.
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ui_win.h"

static void check_strictly_decreasing(const float *xs, size_t n, const char *label) {
    for (size_t i = 0; i + 1u < n; i++) {
        if (!(xs[i] > xs[i + 1u])) {
            fprintf(stderr, "text_win_test: %s stop[%zu]=%.4f <= stop[%zu]=%.4f\n",
                    label, i, xs[i], i + 1u, xs[i + 1u]);
            assert(xs[i] > xs[i + 1u]);
        }
    }
}

int main(void) {
    UiText *t = ui_text_create(1.0f);
    assert(t != NULL);

    // 1. Pure RTL Arabic "مرحبا": final beh in prefix "مرحب" is wider than
    // medial beh + final alef in the full word; whole-line shaping must keep
    // all 6 caret stops strictly decreasing from W down to 0.
    {
        const uint8_t arb[] = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7";
        const uint64_t stops[] = { 0, 2, 4, 6, 8, 10 };
        float out[6] = { 0 };
        assert(ui_text_field_offsets(t, 1.0f, arb, 10u, 13.0f, 0u, stops, 6u, out, 6u) == 6u);
        assert(out[0] > 10.0f);
        assert(fabsf(out[5]) < 0.01f);
        check_strictly_decreasing(out, 6u, "marhaba-miss");

        // Clobber internal UTF-16 scratch with another string, then re-query to
        // verify the shape-cache-hit path re-decodes UTF-16 for AnalyzeBidi.
        const uint8_t other[] = "hello world";
        assert(ui_text_measure(t, 1.0f, other, 11u, 13.0f, 0u, NULL, 0u) > 10.0f);
        float hit[6] = { 0 };
        assert(ui_text_field_offsets(t, 1.0f, arb, 10u, 13.0f, 0u, stops, 6u, hit, 6u) == 6u);
        for (size_t i = 0; i < 6u; i++) {
            assert(fabsf(hit[i] - out[i]) < 1e-4f);
        }
    }

    // 2. Arabic lam-alef ligature "لا": proportional split inside a 1-glyph cluster.
    {
        const uint8_t la[] = "\xD9\x84\xD8\xA7";
        const uint64_t stops[] = { 0, 2, 4 };
        float out[3] = { 0 };
        assert(ui_text_field_offsets(t, 1.0f, la, 4u, 13.0f, 0u, stops, 3u, out, 3u) == 3u);
        assert(out[0] > 1.0f && fabsf(out[2]) < 0.01f);
        check_strictly_decreasing(out, 3u, "lam-alef");
    }

    // 3. Pure RTL Hebrew "שלום".
    {
        const uint8_t heb[] = "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
        const uint64_t stops[] = { 0, 2, 4, 6, 8 };
        float out[5] = { 0 };
        assert(ui_text_field_offsets(t, 1.0f, heb, 8u, 13.0f, 0u, stops, 5u, out, 5u) == 5u);
        assert(out[0] > 10.0f && fabsf(out[4]) < 0.01f);
        check_strictly_decreasing(out, 5u, "shalom");

        // Fail-closed invalid inputs.
        const uint64_t dup[] = { 0, 4, 4, 8 };
        const uint64_t bad[] = { 0, 6, 4, 8 };
        const uint64_t cont[] = { 0, 1, 8 };
        assert(ui_text_field_offsets(t, 1.0f, heb, 8u, 0.0f, 0u, stops, 5u, out, 5u) == 0u);
        assert(ui_text_field_offsets(t, 1.0f, heb, 8u, -4.0f, 0u, stops, 5u, out, 5u) == 0u);
        assert(ui_text_field_offsets(t, 1.0f, heb, 8u, 13.0f, 0u, dup, 4u, out, 5u) == 0u);
        assert(ui_text_field_offsets(t, 1.0f, heb, 8u, 13.0f, 0u, bad, 4u, out, 5u) == 0u);
        assert(ui_text_field_offsets(t, 1.0f, heb, 8u, 13.0f, 0u, cont, 3u, out, 5u) == 0u);
    }

    // 4. Mixed Arabic + two separated digit runs: "مرحبا 12 34".
    {
        const uint8_t s[] = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 12 34";
        const uint64_t stops[] = { 0, 2, 4, 6, 8, 10, 11, 12, 13, 14, 15, 16 };
        float out[12] = { 0 };
        assert(ui_text_field_offsets(t, 1.0f, s, 16u, 13.0f, 0u, stops, 12u, out, 12u) == 12u);
        check_strictly_decreasing(out, 6u, "marhaba-mixed-word");
        assert(out[5] > out[7] && out[7] > out[10] && out[10] > 0.0f);
        assert(fabsf(out[11]) < 0.01f);
    }

    // 5. Mixed LTR + RTL "hi שלום", LTR + RTL + EN "b.ש21", and "12 שלום 34".
    {
        const uint8_t mix[] = "hi \xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
        const uint64_t stops[] = { 0, 1, 2, 3, 5, 7, 9, 11 };
        float out[8] = { 0 };
        assert(ui_text_field_offsets(t, 1.0f, mix, 11u, 13.0f, 0u, stops, 8u, out, 8u) == 8u);
        assert(fabsf(out[0]) < 0.01f && out[0] < out[1] && out[1] < out[2] && out[2] < out[3]);
        assert(out[4] > out[5] && out[5] > out[6] && out[6] > out[3] && out[4] < out[7]);
    }
    {
        const uint8_t en[] = "b.\xD7\xA9" "21";
        const uint64_t stops[] = { 0, 1, 2, 4, 5, 6 };
        float out[6] = { 0 };
        assert(ui_text_field_offsets(t, 1.0f, en, 6u, 13.0f, 0u, stops, 6u, out, 6u) == 6u);
        assert(fabsf(out[0]) < 0.01f && out[0] < out[1] && out[1] < out[2]);
        assert(out[2] < out[4] && out[4] < out[3] && out[3] < out[5]);
    }
    {
        const uint8_t d[] = "12 \xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D 34";
        const uint64_t stops[] = { 0, 1, 2, 3, 5, 7, 9, 11, 12, 13, 14 };
        float out[11] = { 0 };
        assert(ui_text_field_offsets(t, 1.0f, d, 14u, 13.0f, 0u, stops, 11u, out, 11u) == 11u);
        assert(out[0] > out[1] && out[1] > out[2] && out[2] > out[8]);
        assert(out[8] > out[9] && out[9] > 0.0f && fabsf(out[10]) < 0.01f);
    }

    ui_text_destroy(t);
    printf("text_win_test: ok\n");
    return 0;
}
