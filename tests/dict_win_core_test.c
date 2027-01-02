// clang -std=c23 -O2 -Wall -Wextra -Werror tests/dict_win_core_test.c -o .build/dict_win_core_test
// Pure checks for Windows dictionary word sanitization, case-safe slugs, and URL encoding.
#include <assert.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../libs/switchblade_host/win/dict_win_core.h"

static bool clean(const char *q, char *word, size_t wcap, char *slug, size_t scap) {
    return dict_clean_word((const uint8_t *)q, (uint64_t)strlen(q), word, wcap, slug, scap);
}

static bool ascii_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void test_case_preserved_and_ntfs_safe_slugs(void) {
    char w[96], s[256], w2[96], s2[256], enc[256];

    // #1869: preserve caller case for case-sensitive Wiktionary titles.
    assert(clean("January", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "January") == 0 && strcmp(s, "%4aanuary") == 0);
    dict_urlencode(w, enc, sizeof(enc));
    assert(strcmp(enc, "January") == 0);

    assert(clean("Paris", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "Paris") == 0 && strcmp(s, "%50aris") == 0);

    assert(clean("  Ephemeral ", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "Ephemeral") == 0 && strcmp(s, "%45phemeral") == 0);

    assert(clean("New   York", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "New York") == 0 && strcmp(s, "%4eew_%59ork") == 0);

    // Distinct slugs even under case-insensitive NTFS comparison.
    assert(clean("German", w, sizeof(w), s, sizeof(s)));
    assert(clean("german", w2, sizeof(w2), s2, sizeof(s2)));
    assert(strcmp(w, "German") == 0 && strcmp(w2, "german") == 0);
    assert(strcmp(s, "%47erman") == 0 && strcmp(s2, "german") == 0);
    assert(!ascii_eq_ci(s, s2));

    // Non-ASCII uppercase is also preserved and distinct from lowercase in slugs.
    assert(clean("CAF\xC3\x89", w, sizeof(w), s, sizeof(s)));
    assert(clean("caf\xC3\xA9", w2, sizeof(w2), s2, sizeof(s2)));
    assert(strcmp(w, "CAF\xC3\x89") == 0 && strcmp(s, "%43%41%46%c3%89") == 0);
    assert(strcmp(w2, "caf\xC3\xA9") == 0 && strcmp(s2, "caf%c3%a9") == 0);
    assert(!ascii_eq_ci(s, s2));

    // Ordinary lowercase words keep their existing slugs.
    assert(clean("dog", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "dog") == 0 && strcmp(s, "dog") == 0);
    assert(clean("don't", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "don't") == 0 && strcmp(s, "don_t") == 0);

    // Maximum-length (80-byte) all-uppercase query fits in DICT_SLUG_CAP (256).
    char big[81];
    memset(big, 'A', 80);
    big[80] = '\0';
    assert(clean(big, w, sizeof(w), s, sizeof(s)));
    assert(strlen(w) == 80u && strlen(s) == 240u);
    assert(!dict_clean_word((const uint8_t *)big, 80u, w, sizeof(w), s, 240u));
}

static void test_abbreviations_and_rejections(void) {
    char w[96], s[256], enc[256];

    // #1932: abbreviations with periods are accepted and percent-encoded in slugs.
    assert(clean("e.g.", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "e.g.") == 0 && strcmp(s, "e%2eg%2e") == 0);
    dict_urlencode(w, enc, sizeof(enc));
    assert(strcmp(enc, "e.g.") == 0);

    assert(clean("i.e.", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "i.e.") == 0 && strcmp(s, "i%2ee%2e") == 0);

    assert(clean("a.m.", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "a.m.") == 0 && strcmp(s, "a%2em%2e") == 0);

    assert(clean("U.S.", w, sizeof(w), s, sizeof(s)));
    assert(strcmp(w, "U.S.") == 0 && strcmp(s, "%55%2e%53%2e") == 0);

    // Punctuation-only, dot-segment, path-separator, and invalid UTF-8 inputs stay rejected.
    const char *bad[] = { "", "   ", ".", "..", "...", ". .", "-", "---", "'", "foo/bar", "a\\b", "..\\x" };
    for (size_t i = 0u; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(!clean(bad[i], w, sizeof(w), s, sizeof(s)));
    }
    assert(!dict_clean_word((const uint8_t *)"bad\xFF", 4u, w, sizeof(w), s, sizeof(s)));
    assert(!dict_clean_word((const uint8_t *)"\xC0\xAF", 2u, w, sizeof(w), s, sizeof(s)));
    assert(!dict_clean_word((const uint8_t *)"\xED\xA0\x80", 3u, w, sizeof(w), s, sizeof(s)));
    assert(!dict_clean_word((const uint8_t *)"\xC3\x97", 2u, w, sizeof(w), s, sizeof(s)));
}

int main(void) {
    test_case_preserved_and_ntfs_safe_slugs();
    test_abbreviations_and_rejections();
    printf("dict_win_core_test: ok\n");
    return 0;
}
