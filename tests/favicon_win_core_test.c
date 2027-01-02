// clang -std=c23 -O2 -Wall -Wextra -Werror tests/favicon_win_core_test.c -lm -o .build/favicon_win_core_test
// Pure C23 tests for Windows favicon host validation, cache filenames, URLs,
// HTTP/redirect guards, in-flight/negative-cache tracker, and RGBA8 rasterizer.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../libs/switchblade_host/win/favicon_win_core.h"

static void test_precheck_utf8(void) {
    bool non_ascii = true;
    assert(!sbw_fav_precheck_utf8(NULL, 0u, &non_ascii));
    assert(!sbw_fav_precheck_utf8((const uint8_t *)"", 0u, &non_ascii));

    assert(sbw_fav_precheck_utf8((const uint8_t *)"Example-1.COM", 13u, &non_ascii));
    assert(!non_ascii);

    // Valid UTF-8 IDN hosts (2-byte and 3-byte sequences).
    const char *de = "b\xC3\xBC" "cher.example";
    assert(sbw_fav_precheck_utf8((const uint8_t *)de, strlen(de), &non_ascii));
    assert(non_ascii);

    const char *ru = "\xD0\xBF\xD1\x80\xD0\xB8\xD0\xBC\xD0\xB5\xD1\x80.\xD1\x80\xD1\x84";
    assert(sbw_fav_precheck_utf8((const uint8_t *)ru, strlen(ru), &non_ascii));
    assert(non_ascii);

    const char *jp = "\xE4\xBE\x8B.jp";
    assert(sbw_fav_precheck_utf8((const uint8_t *)jp, strlen(jp), &non_ascii));
    assert(non_ascii);

    // Invalid ASCII bytes must be rejected, never stripped (including with non-ASCII present).
    const char *bad_ascii[] = {
        "my_team.example.com", "{query}.example.com", "user@example.com",
        "example.com/path", "example.com\\path", "example.com:8080",
        "a%20b.example.com", "a b.example.com", "a\tb.example.com",
        "a\nb.example.com", "a\rb.example.com", "a\x7f.example.com",
        "https://example.com", "[::1]", ("b\xC3\xBC" "cher_1.example"),
    };
    for (size_t i = 0u; i < sizeof(bad_ascii) / sizeof(bad_ascii[0]); i++) {
        assert(!sbw_fav_precheck_utf8((const uint8_t *)bad_ascii[i], strlen(bad_ascii[i]), &non_ascii));
    }

    // Embedded NUL.
    const uint8_t with_nul[] = { 'a', '.', 'c', 'o', 0u, 'm' };
    assert(!sbw_fav_precheck_utf8(with_nul, sizeof(with_nul), &non_ascii));

    // Malformed UTF-8: truncated, lone continuation, overlong, surrogate, > U+10FFFF.
    const uint8_t trunc2[] = { 0xC3u };
    const uint8_t lone[] = { 0x80u, '.', 'c', 'o' };
    const uint8_t overlong2[] = { 0xC0u, 0xAFu };
    const uint8_t overlong3[] = { 0xE0u, 0x80u, 0xAFu };
    const uint8_t surr[] = { 0xEDu, 0xA0u, 0x80u };
    const uint8_t overlong4[] = { 0xF0u, 0x80u, 0x80u, 0xAFu };
    const uint8_t too_high[] = { 0xF4u, 0x90u, 0x80u, 0x80u };
    assert(!sbw_fav_precheck_utf8(trunc2, sizeof(trunc2), &non_ascii));
    assert(!sbw_fav_precheck_utf8(lone, sizeof(lone), &non_ascii));
    assert(!sbw_fav_precheck_utf8(overlong2, sizeof(overlong2), &non_ascii));
    assert(!sbw_fav_precheck_utf8(overlong3, sizeof(overlong3), &non_ascii));
    assert(!sbw_fav_precheck_utf8(surr, sizeof(surr), &non_ascii));
    assert(!sbw_fav_precheck_utf8(overlong4, sizeof(overlong4), &non_ascii));
    assert(!sbw_fav_precheck_utf8(too_high, sizeof(too_high), &non_ascii));

    // UTF-16 code unit cap: 180 ASCII ok, 181 rejected.
    uint8_t ascii181[181];
    memset(ascii181, 'a', sizeof(ascii181));
    assert(sbw_fav_precheck_utf8(ascii181, 180u, &non_ascii));
    assert(!sbw_fav_precheck_utf8(ascii181, 181u, &non_ascii));

    // 90 supplementary-plane code points = 180 UTF-16 units (ok); 91 = 182 (rejected).
    uint8_t supp[91 * 4];
    for (size_t i = 0u; i < 91u; i++) {
        supp[i * 4u + 0u] = 0xF0u;
        supp[i * 4u + 1u] = 0x90u;
        supp[i * 4u + 2u] = 0x8Cu;
        supp[i * 4u + 3u] = 0xB0u;
    }
    assert(sbw_fav_precheck_utf8(supp, 90u * 4u, &non_ascii) && non_ascii);
    assert(!sbw_fav_precheck_utf8(supp, 91u * 4u, &non_ascii));
}

static void test_validate_ascii_host(void) {
    char out[SBW_FAV_HOST_MAX + 1u];

    struct { const char *in; const char *want; } valid[] = {
        { "example.com", "example.com" },
        { "Example.COM", "example.com" },
        { "a.co", "a.co" },
        { "sub-1.example-2.org", "sub-1.example-2.org" },
        { "xn--bcher-kva.example", "xn--bcher-kva.example" },
        { "XN--BCHER-KVA.EXAMPLE", "xn--bcher-kva.example" },
        { "xn--e1afmkfd.xn--p1ai", "xn--e1afmkfd.xn--p1ai" },
        { "notlocal.com", "notlocal.com" },
        { "myts.net", "myts.net" },
        { "123.example.com", "123.example.com" },
    };
    for (size_t i = 0u; i < sizeof(valid) / sizeof(valid[0]); i++) {
        assert(sbw_fav_validate_ascii_host(valid[i].in, strlen(valid[i].in), out, sizeof(out)));
        assert(strcmp(out, valid[i].want) == 0);
    }

    // Small output buffer rejected.
    char tiny[8];
    assert(!sbw_fav_validate_ascii_host("example.com", 11u, tiny, sizeof(tiny)));
    assert(tiny[0] == '\0');

    const char *invalid[] = {
        "", "a.b", "localhost", "intranet",
        "example.com.", ".example.com", "a..b.com",
        "-bad.example.com", "bad-.example.com", "a.-b.com", "a.b-.com",
        "example.c", "example.123", "example.c1",
        "example.xn--", "example.xn---a", "example.xn--a-",
        "my_team.example.com", "{query}.example.com",
        "user@example.com", "example.com/path", "example.com:8080",
        "https://example.com", "../etc/passwd", "..\\windows\\win.ini",
        "a%20b.example.com", "a b.com", ("b\xC3\xBC" "cher.example"),
        "127.0.0.1", "10.0.0.1", "192.168.1.1", "169.254.169.254", "0.0.0.0",
        "[::1]", "::1", "fe80::1",
        "foo.local", "foo.localhost", "foo.localdomain", "foo.internal",
        "foo.intranet", "foo.lan", "foo.home", "foo.corp", "foo.private",
        "foo.onion", "foo.ts.net", "foo.nip.io", "foo.sslip.io",
        "FOO.LOCAL", "box.TS.NET",
    };
    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        assert(!sbw_fav_validate_ascii_host(invalid[i], strlen(invalid[i]), out, sizeof(out)));
        assert(out[0] == '\0');
    }

    // Label length: 63 ok, 64 rejected.
    char lbl[80];
    memset(lbl, 'a', 63u);
    memcpy(lbl + 63u, ".com", 5u);
    assert(sbw_fav_validate_ascii_host(lbl, strlen(lbl), out, sizeof(out)));
    memset(lbl, 'a', 64u);
    memcpy(lbl + 64u, ".com", 5u);
    assert(!sbw_fav_validate_ascii_host(lbl, strlen(lbl), out, sizeof(out)));

    // Total length: 240 ok (60 + '.' + 60 + '.' + 60 + '.' + 53 + ".com" = 240), 241 rejected.
    char big[256];
    size_t pos = 0u;
    for (int k = 0; k < 3; k++) {
        memset(big + pos, 'a', 60u);
        pos += 60u;
        big[pos++] = '.';
    }
    memset(big + pos, 'b', 53u);
    pos += 53u;
    memcpy(big + pos, ".com", 5u);
    pos += 4u;
    assert(pos == 240u);
    assert(sbw_fav_validate_ascii_host(big, pos, out, sizeof(out)));

    memmove(big + 1u, big, pos + 1u);
    big[0] = 'a';
    assert(strlen(big) == 241u);
    assert(!sbw_fav_validate_ascii_host(big, 241u, out, sizeof(out)));
}

static void test_cache_filename_and_urls(void) {
    char buf[512];
    assert(sbw_fav_cache_filename("GitHub.COM", buf, sizeof(buf)));
    assert(strcmp(buf, "github.com.img") == 0);

    // Reserved Windows DOS device names in the first label get a non-colliding '_' prefix.
    struct { const char *host; const char *want; } dos[] = {
        { "con.com", "_con.com.img" },
        { "PRN.org", "_prn.org.img" },
        { "aux.io", "_aux.io.img" },
        { "nul.net", "_nul.net.img" },
        { "com1.example", "_com1.example.img" },
        { "lpt9.example", "_lpt9.example.img" },
        { "com0.example", "com0.example.img" },
        { "console.com", "console.com.img" },
        { "sub.con.com", "sub.con.com.img" },
    };
    for (size_t i = 0u; i < sizeof(dos) / sizeof(dos[0]); i++) {
        assert(sbw_fav_cache_filename(dos[i].host, buf, sizeof(buf)));
        assert(strcmp(buf, dos[i].want) == 0);
    }

    assert(!sbw_fav_cache_filename("../evil.com", buf, sizeof(buf)));
    assert(!sbw_fav_cache_filename("evil.com\\..\\x", buf, sizeof(buf)));
    assert(!sbw_fav_cache_filename("foo.local", buf, sizeof(buf)));
    assert(!sbw_fav_cache_filename("github.com", buf, 10u));

    assert(sbw_fav_build_ddg_url("xn--bcher-kva.example", buf, sizeof(buf)));
    assert(strcmp(buf, "https://icons.duckduckgo.com/ip3/xn--bcher-kva.example.ico") == 0);
    assert(sbw_fav_build_google_url("Example.COM", buf, sizeof(buf)));
    assert(strcmp(buf, "https://www.google.com/s2/favicons?domain=example.com&sz=64") == 0);

    assert(!sbw_fav_build_ddg_url("example.com/x", buf, sizeof(buf)));
    assert(!sbw_fav_build_google_url("127.0.0.1", buf, sizeof(buf)));
    assert(!sbw_fav_build_ddg_url("example.com", buf, 16u));
    assert(!sbw_fav_build_google_url("example.com", buf, 16u));
}

static void test_http_and_redirect_guards(void) {
    assert(sbw_fav_status_ok(200u) && sbw_fav_status_ok(299u));
    assert(!sbw_fav_status_ok(199u) && !sbw_fav_status_ok(301u) && !sbw_fav_status_ok(404u));

    assert(sbw_fav_is_redirect_status(301u));
    assert(sbw_fav_is_redirect_status(302u));
    assert(sbw_fav_is_redirect_status(303u));
    assert(sbw_fav_is_redirect_status(307u));
    assert(sbw_fav_is_redirect_status(308u));
    assert(!sbw_fav_is_redirect_status(304u) && !sbw_fav_is_redirect_status(200u));

    assert(!sbw_fav_size_ok(0u) && !sbw_fav_size_ok(31u));
    assert(sbw_fav_size_ok(32u) && sbw_fav_size_ok(262144u));
    assert(!sbw_fav_size_ok(262145u) && !sbw_fav_size_ok(UINT64_MAX));

    assert(sbw_fav_content_type_allowed(NULL));
    assert(sbw_fav_content_type_allowed(""));
    assert(sbw_fav_content_type_allowed("   "));
    assert(sbw_fav_content_type_allowed("image/x-icon"));
    assert(sbw_fav_content_type_allowed("IMAGE/PNG; charset=binary"));
    assert(sbw_fav_content_type_allowed(" image/vnd.microsoft.icon "));
    assert(sbw_fav_content_type_allowed("application/octet-stream"));
    assert(!sbw_fav_content_type_allowed("image/svg+xml"));
    assert(!sbw_fav_content_type_allowed("image/svg+xml; charset=utf-8"));
    assert(!sbw_fav_content_type_allowed("text/html; charset=utf-8"));
    assert(!sbw_fav_content_type_allowed("application/json"));
    assert(!sbw_fav_content_type_allowed("image/"));

    assert(sbw_fav_redirect_target_allowed(true, "icons.duckduckgo.com", 20u, 443u));
    assert(sbw_fav_redirect_target_allowed(true, "www.google.com", 14u, 443u));
    assert(sbw_fav_redirect_target_allowed(true, "t0.gstatic.com", 14u, 443u));
    assert(sbw_fav_redirect_target_allowed(true, "T2.GSTATIC.COM", 14u, 0u));
    assert(sbw_fav_redirect_target_allowed(true, "lh3.googleusercontent.com", 25u, 443u));
    assert(!sbw_fav_redirect_target_allowed(false, "t0.gstatic.com", 14u, 443u));
    assert(!sbw_fav_redirect_target_allowed(true, "t0.gstatic.com", 14u, 8443u));
    assert(!sbw_fav_redirect_target_allowed(true, "evilgstatic.com", 15u, 443u));
    assert(!sbw_fav_redirect_target_allowed(true, "gstatic.com.evil.com", 20u, 443u));
    assert(!sbw_fav_redirect_target_allowed(true, "127.0.0.1", 9u, 443u));
    assert(!sbw_fav_redirect_target_allowed(true, "foo.local", 9u, 443u));

    char next[SBW_FAV_URL_MAX];
    assert(sbw_fav_resolve_redirect_url("www.google.com",
        " https://t1.gstatic.com/faviconV2?url=https://example.com ", next, sizeof(next)));
    assert(strcmp(next, "https://t1.gstatic.com/faviconV2?url=https://example.com") == 0);
    assert(sbw_fav_resolve_redirect_url("www.google.com", "/favicon.ico", next, sizeof(next)));
    assert(strcmp(next, "https://www.google.com/favicon.ico") == 0);
    assert(!sbw_fav_resolve_redirect_url("www.google.com", "http://t1.gstatic.com/a", next, sizeof(next)));
    assert(!sbw_fav_resolve_redirect_url("www.google.com", "//t1.gstatic.com/a", next, sizeof(next)));
    assert(!sbw_fav_resolve_redirect_url("www.google.com", "/a\\b", next, sizeof(next)));
    assert(!sbw_fav_resolve_redirect_url("www.google.com", "https://t1.gstatic.com/a b", next, sizeof(next)));
    assert(!sbw_fav_resolve_redirect_url("www.google.com", "https://t1.gstatic.com/a\r\n", next, sizeof(next)));
    assert(!sbw_fav_resolve_redirect_url("evil.com", "/favicon.ico", next, sizeof(next)));
}

static void test_tracker_state_machine(void) {
    SbwFavTracker t;
    memset(&t, 0, sizeof(t));

    assert(!sbw_fav_tracker_try_begin(&t, 0u, 1000u));
    assert(sbw_fav_tracker_try_begin(&t, 42u, 1000u));
    assert(sbw_fav_tracker_is_inflight(&t, 42u));
    // Duplicate while in-flight is rejected.
    assert(!sbw_fav_tracker_try_begin(&t, 42u, 1001u));

    // Cancel clears in-flight without adding a negative-cache entry.
    assert(sbw_fav_tracker_cancel(&t, 42u));
    assert(!sbw_fav_tracker_is_inflight(&t, 42u));
    assert(sbw_fav_tracker_try_begin(&t, 42u, 1002u));

    // Failure blocks retries until now_ms >= 1002 + SBW_FAV_RETRY_MS.
    sbw_fav_tracker_finish(&t, 42u, false, 1000u, SBW_FAV_RETRY_MS);
    assert(!sbw_fav_tracker_is_inflight(&t, 42u));
    assert(sbw_fav_tracker_is_failed(&t, 42u, 1000u + SBW_FAV_RETRY_MS - 1u));
    assert(!sbw_fav_tracker_try_begin(&t, 42u, 1000u + SBW_FAV_RETRY_MS - 1u));
    assert(sbw_fav_tracker_try_begin(&t, 42u, 1000u + SBW_FAV_RETRY_MS));

    // Success clears in-flight without negative caching.
    sbw_fav_tracker_finish(&t, 42u, true, 50000u, SBW_FAV_RETRY_MS);
    assert(!sbw_fav_tracker_is_failed(&t, 42u, 50000u));

    // Finishing a key that was cleared while in-flight does not record a stale failure.
    assert(sbw_fav_tracker_try_begin(&t, 99u, 100u));
    sbw_fav_tracker_clear(&t);
    sbw_fav_tracker_finish(&t, 99u, false, 200u, SBW_FAV_RETRY_MS);
    assert(!sbw_fav_tracker_is_failed(&t, 99u, 200u));

    // Saturating retry_after_ms near UINT64_MAX.
    assert(sbw_fav_tracker_try_begin(&t, 7u, UINT64_MAX - 5u));
    sbw_fav_tracker_finish(&t, 7u, false, UINT64_MAX - 5u, SBW_FAV_RETRY_MS);
    assert(sbw_fav_tracker_is_failed(&t, 7u, UINT64_MAX - 1u));

    // In-flight cap.
    sbw_fav_tracker_clear(&t);
    for (uint64_t k = 1u; k <= SBW_FAV_INFLIGHT_CAP; k++) {
        assert(sbw_fav_tracker_try_begin(&t, k, 0u));
    }
    assert(!sbw_fav_tracker_try_begin(&t, SBW_FAV_INFLIGHT_CAP + 1u, 0u));

    // Failed ring-buffer eviction when exceeding SBW_FAV_FAILED_CAP.
    sbw_fav_tracker_clear(&t);
    for (uint64_t k = 1u; k <= SBW_FAV_FAILED_CAP + 4u; k++) {
        assert(sbw_fav_tracker_try_begin(&t, k, 0u));
        sbw_fav_tracker_finish(&t, k, false, 0u, SBW_FAV_RETRY_MS);
    }
    assert(t.failed_count == SBW_FAV_FAILED_CAP);
    assert(!sbw_fav_tracker_is_failed(&t, 1u, 10u));
    assert(sbw_fav_tracker_is_failed(&t, SBW_FAV_FAILED_CAP + 4u, 10u));
}

static void test_raster_rgba(void) {
    // Bounds and blank rejection.
    uint8_t *blank = (uint8_t *)calloc(16u * 16u, 4u);
    assert(blank != NULL);
    assert(sbw_fav_raster_rgba(NULL, 16u, 16u, 64u, 64u) == NULL);
    assert(sbw_fav_raster_rgba(blank, 7u, 16u, 64u, 64u) == NULL);
    assert(sbw_fav_raster_rgba(blank, 16u, 1025u, 64u, 64u) == NULL);
    assert(sbw_fav_raster_rgba(blank, 16u, 16u, 4u, 64u) == NULL);
    assert(sbw_fav_raster_rgba(blank, 16u, 16u, 64u, 64u) == NULL);

    // Case 1a: Dark monochrome mark on transparent background -> lifted to (242, 244, 249).
    for (uint32_t y = 4u; y < 12u; y++) {
        for (uint32_t x = 4u; x < 12u; x++) {
            uint8_t *p = blank + (y * 16u + x) * 4u;
            p[0] = 0u; p[1] = 0u; p[2] = 0u; p[3] = 255u;
        }
    }
    uint8_t *r1 = sbw_fav_raster_rgba(blank, 16u, 16u, 64u, 64u);
    assert(r1 != NULL);
    assert(r1[3] == 0u); // outer corner stays transparent
    const uint8_t *c1 = r1 + (32u * 64u + 32u) * 4u;
    assert(c1[0] == 242u && c1[1] == 244u && c1[2] == 249u && c1[3] == 255u);
    free(r1);

    // Case 1b: Colorful mark on transparent background -> preserves color.
    for (uint32_t y = 4u; y < 12u; y++) {
        for (uint32_t x = 4u; x < 12u; x++) {
            uint8_t *p = blank + (y * 16u + x) * 4u;
            p[0] = 220u; p[1] = 40u; p[2] = 30u; p[3] = 255u;
        }
    }
    uint8_t *r1b = sbw_fav_raster_rgba(blank, 16u, 16u, 64u, 64u);
    assert(r1b != NULL);
    const uint8_t *c1b = r1b + (32u * 64u + 32u) * 4u;
    assert(c1b[0] == 220u && c1b[1] == 40u && c1b[2] == 30u && c1b[3] == 255u);
    free(r1b);
    free(blank);

    // Case 2a: White-matted square -> 14%-padded rounded inner badge.
    uint8_t *white = (uint8_t *)malloc(32u * 32u * 4u);
    assert(white != NULL);
    memset(white, 255, 32u * 32u * 4u);
    uint8_t *r2a = sbw_fav_raster_rgba(white, 32u, 32u, 64u, 64u);
    assert(r2a != NULL);
    assert(r2a[(4u * 64u + 32u) * 4u + 3u] == 0u);   // inside 14% (~9 px) pad
    assert(r2a[(32u * 64u + 32u) * 4u + 3u] == 255u); // center opaque white
    assert(r2a[(32u * 64u + 32u) * 4u + 0u] == 255u);
    free(r2a);
    free(white);

    // Case 2b: Full-bleed dark/colored tile (128x128 downscale) -> superellipse clipped.
    uint8_t *tile = (uint8_t *)malloc(128u * 128u * 4u);
    assert(tile != NULL);
    for (size_t i = 0u; i < 128u * 128u; i++) {
        tile[i * 4u + 0u] = 20u;
        tile[i * 4u + 1u] = 90u;
        tile[i * 4u + 2u] = 200u;
        tile[i * 4u + 3u] = 255u;
    }
    uint8_t *r2b = sbw_fav_raster_rgba(tile, 128u, 128u, 64u, 64u);
    assert(r2b != NULL);
    assert(r2b[3] == 0u);                             // corner clipped
    assert(r2b[(0u * 64u + 32u) * 4u + 3u] == 0u);    // 1.75 px rim inset
    assert(r2b[(4u * 64u + 32u) * 4u + 3u] == 255u);  // edge inside rim
    const uint8_t *c2b = r2b + (32u * 64u + 32u) * 4u;
    assert(c2b[0] == 20u && c2b[1] == 90u && c2b[2] == 200u && c2b[3] == 255u);
    free(r2b);
    free(tile);
}

int main(void) {
    test_precheck_utf8();
    test_validate_ascii_host();
    test_cache_filename_and_urls();
    test_http_and_redirect_guards();
    test_tracker_state_machine();
    test_raster_rgba();
    printf("favicon_win_core_test: ok\n");
    return 0;
}