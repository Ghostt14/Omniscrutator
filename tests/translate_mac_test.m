// Deterministic unit tests for libs/switchblade_host/mac/translate_mac.m.
// Run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Foundation tests/translate_mac_test.m -o /tmp/translate_mac_test \
//     && /tmp/translate_mac_test
#include "translate_mac.m"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static uint64_t g_mock_avail = 1;
static uint64_t g_mock_cancels = 0;
static uint64_t g_mock_starts = 0;
static uint64_t g_mock_last_epoch = 0;
static char g_mock_src[32];
static char g_mock_dst[32];
static char g_mock_text[SB_TR_MAX_TEXT + 8];
static sb_apple_translate_done_fn g_mock_done = NULL;
static uint64_t g_notify_count = 0;
static uint64_t g_notify_host = 0;
static int32_t g_notify_menu = 0;

uint64_t switchblade_desktop_live_host(uint64_t host) { return host; }

void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) {
    g_notify_count++;
    g_notify_host = host;
    g_notify_menu = menu_a;
}

uint64_t sb_apple_translate_available(void) { return g_mock_avail; }

void sb_apple_translate_cancel(void) { g_mock_cancels++; }

void sb_apple_translate_start(
    uint64_t epoch,
    const uint8_t *src, uint64_t src_len,
    const uint8_t *dst, uint64_t dst_len,
    const uint8_t *text, uint64_t text_len,
    sb_apple_translate_done_fn done) {
    g_mock_starts++;
    g_mock_last_epoch = epoch;
    assert(src_len < sizeof(g_mock_src));
    assert(dst_len < sizeof(g_mock_dst));
    assert(text_len < sizeof(g_mock_text));
    memcpy(g_mock_src, src, (size_t)src_len);
    g_mock_src[src_len] = '\0';
    memcpy(g_mock_dst, dst, (size_t)dst_len);
    g_mock_dst[dst_len] = '\0';
    memcpy(g_mock_text, text, (size_t)text_len);
    g_mock_text[text_len] = '\0';
    g_mock_done = done;
}

static void reset_mocks(void) {
    (void)switchblade_mac_translate_request(0, 0, NULL, 0, NULL, 0, NULL, 0);
    g_mock_avail = 1;
    g_mock_cancels = 0;
    g_mock_starts = 0;
    g_mock_last_epoch = 0;
    g_mock_src[0] = '\0';
    g_mock_dst[0] = '\0';
    g_mock_text[0] = '\0';
    g_mock_done = NULL;
    g_notify_count = 0;
    g_notify_host = 0;
    g_notify_menu = 0;
}

static uint64_t req_cstr(uint64_t host, uint64_t seq, const char *src, const char *dst, const char *text) {
    return switchblade_mac_translate_request(
        host, seq,
        (const uint8_t *)src, src ? strlen(src) : 0,
        (const uint8_t *)dst, dst ? strlen(dst) : 0,
        (const uint8_t *)text, text ? strlen(text) : 0);
}

static void expect_read(const char *want) {
    uint8_t buf[1024];
    uint64_t n = switchblade_mac_translate_read(42, buf, sizeof(buf) - 1);
    buf[n] = '\0';
    assert(n == strlen(want));
    assert(strcmp((const char *)buf, want) == 0);
    // Consume-once: a second read returns 0.
    assert(switchblade_mac_translate_read(42, buf, sizeof(buf)) == 0);
}

static void test_availability_and_validation(void) {
    reset_mocks();
    g_mock_avail = 0;
    assert(switchblade_mac_translate_available() == 0);
    assert(req_cstr(42, 1, "en", "es", "Hello.") == 0);
    assert(g_mock_starts == 0);

    g_mock_avail = 1;
    assert(switchblade_mac_translate_available() == 1);
    assert(req_cstr(0, 1, "en", "es", "Hello.") == 0);
    assert(req_cstr(42, 1, "", "es", "Hello.") == 0);
    assert(req_cstr(42, 1, "en", "", "Hello.") == 0);
    assert(req_cstr(42, 1, "auto", "es", "Hello.") == 0);
    assert(req_cstr(42, 1, "AUTO", "es", "Hello.") == 0);
    assert(req_cstr(42, 1, "en", "auto", "Hello.") == 0);
    assert(req_cstr(42, 1, "en_US", "es", "Hello.") == 0);
    assert(req_cstr(42, 1, "en/es", "es", "Hello.") == 0);
    assert(req_cstr(42, 1, "abcdefghijklmnopq", "es", "Hello.") == 0);
    assert(req_cstr(42, 1, "en", "es", "") == 0);
    assert(req_cstr(42, 1, "en", "es", NULL) == 0);

    // Invalid UTF-8 rejected.
    const uint8_t bad_utf8[2] = { 0xffu, 0xfeu };
    assert(switchblade_mac_translate_request(42, 1, (const uint8_t *)"en", 2, (const uint8_t *)"es", 2, bad_utf8, 2) == 0);

    // Overlong input rejected; exact SB_TR_MAX_TEXT accepted.
    char *big = malloc(SB_TR_MAX_TEXT + 2);
    assert(big != NULL);
    memset(big, 'a', SB_TR_MAX_TEXT + 1);
    big[SB_TR_MAX_TEXT + 1] = '\0';
    assert(req_cstr(42, 1, "en", "es", big) == 0);
    assert(g_mock_starts == 0);
    big[SB_TR_MAX_TEXT] = '\0';
    assert(req_cstr(42, 1, "en", "es", big) == 1);
    assert(g_mock_starts == 1);
    free(big);

    // Null / zero-cap read is safe.
    uint8_t b[4];
    assert(switchblade_mac_translate_read(42, NULL, 4) == 0);
    assert(switchblade_mac_translate_read(42, b, 0) == 0);
}

static void test_statuses_and_payload(void) {
    reset_mocks();
    assert(req_cstr(7, 11, "en", "zh-CN", "Hello\tworld\nLine 2") == 1);
    assert(strcmp(g_mock_src, "en") == 0);
    assert(strcmp(g_mock_dst, "zh-CN") == 0);
    assert(strcmp(g_mock_text, "Hello\tworld\nLine 2") == 0);
    const char *out = "Hola\tmundo\nL\xc3\xadnea 2";
    g_mock_done(g_mock_last_epoch, SB_TR_STATUS_OK, (const uint8_t *)out, strlen(out));
    assert(g_notify_count == 1 && g_notify_host == 7 && g_notify_menu == SWITCHBLADE_MENU_TRANSLATE_READY);
    expect_read("TR_V1\t11\tOK\nHola\tmundo\nL\xc3\xadnea 2");

    // Empty OK is normalized to ERROR.
    assert(req_cstr(7, 12, "en", "es", "Hi") == 1);
    g_mock_done(g_mock_last_epoch, SB_TR_STATUS_OK, NULL, 0);
    expect_read("TR_V1\t12\tERROR\n");

    struct { uint32_t code; const char *want; } cases[] = {
        { SB_TR_STATUS_NOT_INSTALLED, "TR_V1\t13\tNOT_INSTALLED\n" },
        { SB_TR_STATUS_UNSUPPORTED,   "TR_V1\t14\tUNSUPPORTED\n" },
        { SB_TR_STATUS_UNAVAILABLE,   "TR_V1\t15\tUNAVAILABLE\n" },
        { SB_TR_STATUS_ERROR,         "TR_V1\t16\tERROR\n" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        assert(req_cstr(7, 13 + i, "en", "es", "Hi") == 1);
        g_mock_done(g_mock_last_epoch, cases[i].code, NULL, 0);
        expect_read(cases[i].want);
    }

    // CANCELLED never stores or notifies.
    uint64_t before = g_notify_count;
    assert(req_cstr(7, 20, "en", "es", "Hi") == 1);
    g_mock_done(g_mock_last_epoch, SB_TR_STATUS_CANCELLED, NULL, 0);
    assert(g_notify_count == before);
    uint8_t buf[64];
    assert(switchblade_mac_translate_read(7, buf, sizeof(buf)) == 0);
}

static void test_epoch_cancel_and_utf8_floor(void) {
    reset_mocks();
    assert(req_cstr(9, 1, "en", "es", "One") == 1);
    uint64_t ep1 = g_mock_last_epoch;
    sb_apple_translate_done_fn done1 = g_mock_done;

    assert(req_cstr(9, 2, "en", "es", "Two") == 1);
    uint64_t ep2 = g_mock_last_epoch;
    assert(ep2 != ep1);

    // Late completion for ep1 is dropped.
    done1(ep1, SB_TR_STATUS_OK, (const uint8_t *)"Uno", 3);
    assert(g_notify_count == 0);

    // Current completion for ep2 lands; duplicate callback for ep2 is ignored.
    g_mock_done(ep2, SB_TR_STATUS_OK, (const uint8_t *)"Dos", 3);
    assert(g_notify_count == 1);
    g_mock_done(ep2, SB_TR_STATUS_OK, (const uint8_t *)"Dup", 3);
    assert(g_notify_count == 1);

    // seq == 0 cancels and clears the unread reply slot.
    assert(switchblade_mac_translate_request(9, 0, NULL, 0, NULL, 0, NULL, 0) == 1);
    assert(g_mock_cancels == 1);
    uint8_t buf[64];
    assert(switchblade_mac_translate_read(9, buf, sizeof(buf)) == 0);

    // Late completion after cancel is dropped.
    assert(req_cstr(9, 3, "en", "es", "Three") == 1);
    uint64_t ep3 = g_mock_last_epoch;
    assert(switchblade_mac_translate_request(9, 0, NULL, 0, NULL, 0, NULL, 0) == 1);
    g_mock_done(ep3, SB_TR_STATUS_OK, (const uint8_t *)"Tres", 4);
    assert(g_notify_count == 1);
    assert(switchblade_mac_translate_read(9, buf, sizeof(buf)) == 0);

    // Short read buffer floors on a valid UTF-8 boundary (does not split 2-byte 'é').
    assert(req_cstr(9, 4, "en", "fr", "cafe") == 1);
    const char *cafe = "caf\xc3\xa9";
    g_mock_done(g_mock_last_epoch, SB_TR_STATUS_OK, (const uint8_t *)cafe, strlen(cafe));
    // Header "TR_V1\t4\tOK\n" is 11 bytes; "caf" is 3; cap 15 lands mid-'é' so must return 14.
    uint64_t n = switchblade_mac_translate_read(9, buf, 15);
    assert(n == 14);
    assert(memcmp(buf, "TR_V1\t4\tOK\ncaf", 14) == 0);
}

int main(void) {
    @autoreleasepool {
        test_availability_and_validation();
        test_statuses_and_payload();
        test_epoch_cancel_and_utf8_floor();
    }
    printf("translate_mac_test: all checks passed\n");
    return 0;
}
