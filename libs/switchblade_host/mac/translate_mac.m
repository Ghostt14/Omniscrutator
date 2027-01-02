// Offline on-device Apple Translation host bridge (libs/switchblade_host/mac/translate_mac.m).
// Validates inputs, tracks a monotonic epoch to drop stale or cancelled completions, and stores
// the latest `TR_V1\t<seq>\t<STATUS>\n<payload>` record for `switchblade_mac_translate_read`.

#import <Foundation/Foundation.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "switchblade_abi.h"
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

#define SB_TR_MAX_LANG 16u
#define SB_TR_MAX_TEXT 6000u
#define SB_TR_SLOT_CAP 65536u

enum {
    SB_TR_STATUS_OK            = 0u,
    SB_TR_STATUS_NOT_INSTALLED = 1u,
    SB_TR_STATUS_UNSUPPORTED   = 2u,
    SB_TR_STATUS_UNAVAILABLE   = 3u,
    SB_TR_STATUS_ERROR         = 4u,
    SB_TR_STATUS_CANCELLED     = 5u,
};

typedef void (*sb_apple_translate_done_fn)(uint64_t epoch, uint32_t status, const uint8_t *text, uint64_t text_len);

extern uint64_t sb_apple_translate_available(void);
extern void sb_apple_translate_cancel(void);
extern void sb_apple_translate_start(
    uint64_t epoch,
    const uint8_t *src, uint64_t src_len,
    const uint8_t *dst, uint64_t dst_len,
    const uint8_t *text, uint64_t text_len,
    sb_apple_translate_done_fn done);

static pthread_mutex_t g_tr_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_tr_epoch = 0;
static uint64_t g_tr_caller_seq = 0;
static uint64_t g_tr_host = 0;
static char g_tr_buf[SB_TR_SLOT_CAP];
static size_t g_tr_len = 0;

static bool sb_tr_lang_valid(const uint8_t *s, uint64_t len) {
    if (!s || len == 0 || len > SB_TR_MAX_LANG) return false;
    for (uint64_t i = 0; i < len; i++) {
        uint8_t c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-';
        if (!ok) return false;
    }
    if (len == 4 && (s[0] == 'a' || s[0] == 'A') && (s[1] == 'u' || s[1] == 'U') &&
        (s[2] == 't' || s[2] == 'T') && (s[3] == 'o' || s[3] == 'O')) {
        return false;
    }
    return true;
}

static const char *sb_tr_status_tag(uint32_t status) {
    switch (status) {
        case SB_TR_STATUS_OK:            return "OK";
        case SB_TR_STATUS_NOT_INSTALLED: return "NOT_INSTALLED";
        case SB_TR_STATUS_UNSUPPORTED:   return "UNSUPPORTED";
        case SB_TR_STATUS_UNAVAILABLE:   return "UNAVAILABLE";
        default:                         return "ERROR";
    }
}

static void sb_tr_on_done(uint64_t epoch, uint32_t status, const uint8_t *text, uint64_t text_len) {
    if (status == SB_TR_STATUS_CANCELLED) return;
    if (status == SB_TR_STATUS_OK && (!text || text_len == 0)) {
        status = SB_TR_STATUS_ERROR;
    }
    uint64_t notify_host = 0;
    pthread_mutex_lock(&g_tr_mu);
    if (epoch != 0 && epoch == g_tr_epoch && g_tr_caller_seq != 0 && g_tr_host != 0) {
        char hdr[64];
        int hlen = snprintf(hdr, sizeof(hdr), "TR_V1\t%llu\t%s\n",
                            (unsigned long long)g_tr_caller_seq, sb_tr_status_tag(status));
        if (hlen > 0 && (size_t)hlen < sizeof(g_tr_buf)) {
            size_t pos = (size_t)hlen;
            memcpy(g_tr_buf, hdr, pos);
            if (status == SB_TR_STATUS_OK && text && text_len > 0) {
                size_t room = (sizeof(g_tr_buf) - 1u) - pos;
                size_t body = g2_utf8_floor_rows(text, (size_t)text_len, room, false);
                if (body > 0) {
                    memcpy(g_tr_buf + pos, text, body);
                    pos += body;
                }
            }
            g_tr_buf[pos] = '\0';
            g_tr_len = pos;
            notify_host = g_tr_host;
        }
        g_tr_caller_seq = 0;
    }
    pthread_mutex_unlock(&g_tr_mu);
    if (notify_host != 0) {
        switchblade_desktop_notify_host(notify_host, SWITCHBLADE_MENU_TRANSLATE_READY);
    }
}

static void sb_tr_cancel_internal(void) {
    pthread_mutex_lock(&g_tr_mu);
    g_tr_epoch++;
    if (g_tr_epoch == 0) g_tr_epoch = 1;
    g_tr_caller_seq = 0;
    g_tr_host = 0;
    g_tr_len = 0;
    pthread_mutex_unlock(&g_tr_mu);
    sb_apple_translate_cancel();
}

uint64_t switchblade_mac_translate_available(void) {
    return sb_apple_translate_available() ? 1u : 0u;
}

uint64_t switchblade_mac_translate_request(
    uint64_t host, uint64_t seq,
    const uint8_t *src, uint64_t src_len,
    const uint8_t *dst, uint64_t dst_len,
    const uint8_t *text, uint64_t text_len) {
    if (seq == 0) {
        sb_tr_cancel_internal();
        return 1u;
    }
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h || !sb_tr_lang_valid(src, src_len) || !sb_tr_lang_valid(dst, dst_len)) return 0u;
    if (!text || text_len == 0 || text_len > SB_TR_MAX_TEXT) return 0u;
    @autoreleasepool {
        if (!g2_ns_from_utf8(text, text_len)) return 0u;
    }
    if (!sb_apple_translate_available()) return 0u;

    pthread_mutex_lock(&g_tr_mu);
    g_tr_epoch++;
    if (g_tr_epoch == 0) g_tr_epoch = 1;
    uint64_t epoch = g_tr_epoch;
    g_tr_caller_seq = seq;
    g_tr_host = h;
    g_tr_len = 0;
    pthread_mutex_unlock(&g_tr_mu);

    sb_apple_translate_start(epoch, src, src_len, dst, dst_len, text, text_len, sb_tr_on_done);
    return 1u;
}

uint64_t switchblade_mac_translate_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0) return 0u;
    pthread_mutex_lock(&g_tr_mu);
    size_t n = g2_utf8_floor_rows((const uint8_t *)g_tr_buf, g_tr_len, (size_t)cap, false);
    if (n > 0) memcpy(buf, g_tr_buf, n);
    g_tr_len = 0;
    pthread_mutex_unlock(&g_tr_mu);
    return (uint64_t)n;
}
