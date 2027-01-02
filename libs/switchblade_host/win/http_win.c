// Shared async HTTP transport (WinHTTP) and bounded off-thread WIC image-to-PNG transcoder
// for Windows x64, matching the 20-byte LE frame ABI of http_mac.m and os_linux_http.c.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <objbase.h>
#include <wincodec.h>

#include <ctype.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "switchblade_abi.h"

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

#define SB_HTTP_MAX_INFLIGHT      16u
#define SB_IMG_MAX_INFLIGHT       8u
#define SB_HTTP_MAX_SPEC          (64u * 1024u)
#define SB_HTTP_MAX_URL           8192u
#define SB_HTTP_MAX_HEADERS       32u
#define SB_HTTP_MAX_HDR_NAME      256u
#define SB_HTTP_MAX_HDR_VAL       8192u
#define SB_HTTP_MAX_REDIRS        5u
#define SB_HTTP_MAX_CHUNK         65536u
#define SB_HTTP_DEF_MAX_BYTES     (1024u * 1024u)
#define SB_HTTP_CAP_MAX_BYTES     (16u * 1024u * 1024u)
#define SB_HTTP_MAX_REQ_BODY      (32u * 1024u * 1024u)
#define SB_HTTP_DEF_TIMEOUT_MS    10000uLL
#define SB_HTTP_CAP_TIMEOUT_MS    300000uLL
#define SB_HTTP_MAX_META_LOC      2048u
#define SB_HTTP_Q_MAX_FRAMES      512u
#define SB_HTTP_Q_ERR_SLACK       64u
#define SB_HTTP_Q_ERR_SLACK_BYTES (SB_HTTP_Q_ERR_SLACK * 256u)
#define SB_HTTP_Q_MAX_BYTES       (64u * 1024u * 1024u)
#define SB_HTTP_STREAM_WAIT_MS    5000uLL
#define SB_HTTP_IMG_MAX_IN        (16u * 1024u * 1024u)
#define SB_HTTP_IMG_MAX_OUT       (32u * 1024u * 1024u)
#define SB_HTTP_IMG_MAX_DIM       4096u
#define SB_HTTP_IMG_MAX_PIXELS    16777216uLL
#define SB_HTTP_RFLAG_TRUNCATED   1u
#define SB_HTTP_RFLAG_METRICS     4u
#define SB_HTTP_VALID_FLAGS ((uint64_t)( \
    SWITCHBLADE_HTTP_NO_REDIRECT | SWITCHBLADE_HTTP_STREAM | \
    SWITCHBLADE_HTTP_STOP_HEAD | SWITCHBLADE_HTTP_PUBLIC_ONLY | \
    SWITCHBLADE_HTTP_RETAIN_METRICS))

typedef struct {
    bool        active;
    atomic_bool cancelled;
    uint64_t    host;
    uint64_t    req_id;
    HINTERNET   hreq;
} SbHttpSlot;

typedef struct {
    char  *name;
    char  *val;
    size_t val_len;
    bool   dropped;
} SbHttpHdr;

typedef struct {
    uint64_t  host;
    uint64_t  req_id;
    uint64_t  flags;
    uint64_t  timeout_ms;
    size_t    max_bytes;
    uint32_t  slot_idx;
    char      method[8];
    char      url[SB_HTTP_MAX_URL + 1u];
    SbHttpHdr headers[SB_HTTP_MAX_HEADERS];
    size_t    header_count;
    uint8_t  *body;
    size_t    body_len;
} SbHttpJob;

typedef struct SbHttpFrame {
    struct SbHttpFrame *next;
    uint64_t            host;
    uint64_t            req_id;
    size_t              total_len;
    uint8_t             data[];
} SbHttpFrame;

typedef struct SbImgJob {
    struct SbImgJob *next;
    uint64_t         host;
    uint64_t         req_id;
    uint64_t         max_w;
    uint64_t         max_h;
    uint8_t         *data;
    size_t           data_len;
    char            *dest;
    size_t           dest_len;
    atomic_bool      cancelled;
} SbImgJob;

static SRWLOCK            g_mu = SRWLOCK_INIT;
static CONDITION_VARIABLE g_q_cv = CONDITION_VARIABLE_INIT;
static SbHttpSlot         g_slots[SB_HTTP_MAX_INFLIGHT];
static SbHttpFrame       *g_q_head = NULL;
static SbHttpFrame       *g_q_tail = NULL;
static size_t             g_q_count = 0u;
static size_t             g_q_bytes = 0u;
static bool               g_wake_pending = false;
static uint64_t           g_wake_host = 0u;

static CONDITION_VARIABLE g_img_cv = CONDITION_VARIABLE_INIT;
static SbImgJob          *g_img_head = NULL;
static SbImgJob          *g_img_tail = NULL;
static SbImgJob          *g_img_running = NULL;
static size_t             g_img_inflight = 0u;
static bool               g_img_started = false;
static INIT_ONCE          g_wsa_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK http_wsa_init(PINIT_ONCE o, PVOID p, PVOID *c) {
    (void)o; (void)p; (void)c;
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
}

#include "http_win_util.h"

static void http_put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}
static void http_put_u32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
}
static void http_put_u64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
}

static bool http_push_raw_wait(
    uint64_t host, uint64_t req_id, int slot_idx,
    uint8_t kind, uint8_t rflags, uint16_t status,
    const uint8_t *meta, size_t meta_len,
    const uint8_t *body, size_t body_len,
    uint64_t wait_ms
) {
    if (meta_len > UINT32_MAX || body_len > UINT32_MAX) return false;
    size_t total = 20u + meta_len + body_len;
    if (total < 20u || total > SB_HTTP_CAP_MAX_BYTES + 16384u) return false;
    SbHttpFrame *f = (SbHttpFrame *)malloc(sizeof(SbHttpFrame) + total);
    if (!f) return false;
    f->next = NULL;
    f->host = host;
    f->req_id = req_id;
    f->total_len = total;
    f->data[0] = kind;
    f->data[1] = rflags;
    http_put_u16(f->data + 2, status);
    http_put_u64(f->data + 4, req_id);
    http_put_u32(f->data + 12, (uint32_t)meta_len);
    http_put_u32(f->data + 16, (uint32_t)body_len);
    if (meta_len > 0u && meta) memcpy(f->data + 20, meta, meta_len);
    if (body_len > 0u && body) memcpy(f->data + 20 + meta_len, body, body_len);

    bool is_err = (kind == 'E');
    size_t max_f = is_err ? (SB_HTTP_Q_MAX_FRAMES + SB_HTTP_Q_ERR_SLACK) : SB_HTTP_Q_MAX_FRAMES;
    size_t max_b = is_err ? (SB_HTTP_Q_MAX_BYTES + SB_HTTP_Q_ERR_SLACK_BYTES) : SB_HTTP_Q_MAX_BYTES;
    uint64_t deadline = wait_ms > 0u ? GetTickCount64() + wait_ms : 0u;
    bool wake = false;
    AcquireSRWLockExclusive(&g_mu);
    for (;;) {
        if (slot_idx >= 0 && atomic_load(&g_slots[slot_idx].cancelled)) {
            ReleaseSRWLockExclusive(&g_mu);
            free(f);
            return false;
        }
        if (g_q_count < max_f && g_q_bytes + total <= max_b) break;
        if (wait_ms == 0u) {
            ReleaseSRWLockExclusive(&g_mu);
            free(f);
            return false;
        }
        uint64_t now = GetTickCount64();
        if (now >= deadline) {
            ReleaseSRWLockExclusive(&g_mu);
            free(f);
            return false;
        }
        uint64_t rem = deadline - now;
        DWORD slice = rem > 250u ? 250u : (DWORD)rem;
        (void)SleepConditionVariableSRW(&g_q_cv, &g_mu, slice, 0u);
    }
    if (g_q_tail) g_q_tail->next = f; else g_q_head = f;
    g_q_tail = f;
    g_q_count++;
    g_q_bytes += total;
    if (!g_wake_pending || g_wake_host != host) {
        g_wake_pending = true;
        g_wake_host = host;
        wake = true;
    }
    ReleaseSRWLockExclusive(&g_mu);
    if (wake && host != 0u) {
        (void)blood_ui_post_event(host, SWITCHBLADE_EV_MENU, 0u, SWITCHBLADE_MENU_HTTP_READY, 0);
    }
    return true;
}

static bool http_push_raw(
    uint64_t host, uint64_t req_id, int slot_idx,
    uint8_t kind, uint8_t rflags, uint16_t status,
    const uint8_t *meta, size_t meta_len,
    const uint8_t *body, size_t body_len
) {
    return http_push_raw_wait(host, req_id, slot_idx, kind, rflags, status,
                              meta, meta_len, body, body_len, 0u);
}

static bool http_is_body_hdr(const char *name) {
    return _stricmp(name, "content-length") == 0 ||
           _stricmp(name, "content-type") == 0;
}

static void http_drop_body_for_redirect(SbHttpJob *j) {
    strcpy_s(j->method, sizeof(j->method), "GET");
    if (j->body) {
        SecureZeroMemory(j->body, j->body_len);
        free(j->body);
        j->body = NULL;
        j->body_len = 0u;
    }
    for (size_t i = 0u; i < j->header_count; i++) {
        if (http_is_body_hdr(j->headers[i].name)) j->headers[i].dropped = true;
    }
}

static bool http_crack_url_checked(
    const char *url, bool pub_only,
    wchar_t whost[256], INTERNET_PORT *port_out, bool *https_out,
    wchar_t *wpath, wchar_t *wextra
) {
    wchar_t *wurl = http_to_wide(url, strlen(url));
    if (!wurl) return false;
    URL_COMPONENTSW uc;
    memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    wchar_t wuser[64] = {0};
    wchar_t wpass[64] = {0};
    uc.lpszHostName = whost; uc.dwHostNameLength = 255u;
    uc.lpszUserName = wuser; uc.dwUserNameLength = 63u;
    uc.lpszPassword = wpass; uc.dwPasswordLength = 63u;
    uc.lpszUrlPath = wpath; uc.dwUrlPathLength = SB_HTTP_MAX_URL;
    uc.lpszExtraInfo = wextra; uc.dwExtraInfoLength = SB_HTTP_MAX_URL;
    bool cracked = WinHttpCrackUrl(wurl, 0u, 0u, &uc) != FALSE;
    SecureZeroMemory(wuser, sizeof(wuser));
    SecureZeroMemory(wpass, sizeof(wpass));
    free(wurl);
    bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    if (!cracked || (!is_https && uc.nScheme != INTERNET_SCHEME_HTTP) || uc.dwHostNameLength == 0u ||
        (pub_only && (!is_https || uc.dwUserNameLength > 0u || uc.dwPasswordLength > 0u))) {
        return false;
    }
    if (port_out) *port_out = uc.nPort;
    if (https_out) *https_out = is_https;
    return true;
}

static void http_push_err(const SbHttpJob *j, const char *code) {
    (void)http_push_raw(j->host, j->req_id, (int)j->slot_idx, 'E', 0u, 0u,
                        (const uint8_t *)code, strlen(code), NULL, 0u);
}

static void http_slot_set_req(uint32_t idx, HINTERNET hreq) {
    AcquireSRWLockExclusive(&g_mu);
    g_slots[idx].hreq = hreq;
    ReleaseSRWLockExclusive(&g_mu);
}

static void http_slot_close_req(uint32_t idx) {
    AcquireSRWLockExclusive(&g_mu);
    HINTERNET h = g_slots[idx].hreq;
    g_slots[idx].hreq = NULL;
    ReleaseSRWLockExclusive(&g_mu);
    if (h) WinHttpCloseHandle(h);
}

static DWORD WINAPI http_worker(LPVOID param) {
    SbHttpJob *j = (SbHttpJob *)param;
    bool pub_only = (j->flags & SWITCHBLADE_HTTP_PUBLIC_ONLY) != 0u;
    bool no_redir = (j->flags & SWITCHBLADE_HTTP_NO_REDIRECT) != 0u;
    bool streaming = (j->flags & SWITCHBLADE_HTTP_STREAM) != 0u;
    bool stop_head = (j->flags & SWITCHBLADE_HTTP_STOP_HEAD) != 0u;
    bool want_metrics = pub_only || (j->flags & SWITCHBLADE_HTTP_RETAIN_METRICS) != 0u;

    DWORD access = pub_only ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    HINTERNET hsess = WinHttpOpen(L"Switchblade/1.0", access, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0u);
    if (!hsess && !pub_only) {
        hsess = WinHttpOpen(L"Switchblade/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0u);
    }
    if (!hsess) { http_push_err(j, "internal"); goto done; }
    int tmo = (int)(j->timeout_ms > 0x7fffffffuLL ? 0x7fffffff : j->timeout_ms);
    (void)WinHttpSetTimeouts(hsess, tmo, tmo, tmo, tmo);

    wchar_t prev_host[256] = {0};
    INTERNET_PORT prev_port = 0;
    bool prev_https = false;
    char peers[512] = {0};

    for (uint32_t hop = 0u; hop <= SB_HTTP_MAX_REDIRS; hop++) {
        if (atomic_load(&g_slots[j->slot_idx].cancelled)) goto done;
        wchar_t whost[256] = {0};
        wchar_t *wpath = (wchar_t *)calloc(SB_HTTP_MAX_URL + 2u, sizeof(wchar_t));
        wchar_t *wextra = (wchar_t *)calloc(SB_HTTP_MAX_URL + 2u, sizeof(wchar_t));
        if (!wpath || !wextra) { free(wpath); free(wextra); http_push_err(j, "oom"); goto done; }
        INTERNET_PORT port = 0;
        bool is_https = false;
        if (!http_crack_url_checked(j->url, pub_only, whost, &port, &is_https, wpath, wextra)) {
            free(wpath); free(wextra);
            http_push_err(j, pub_only ? "ssrf_blocked" : "bad_url");
            goto done;
        }
        if (hop > 0u) {
            if (pub_only && prev_https && !is_https) {
                free(wpath); free(wextra); http_push_err(j, "ssrf_blocked"); goto done;
            }
            if (prev_https != is_https || prev_port != port || _wcsicmp(prev_host, whost) != 0) {
                for (size_t i = 0u; i < j->header_count; i++) {
                    if (http_is_sensitive_hdr(j->headers[i].name)) j->headers[i].dropped = true;
                }
            }
        }
        wcscpy_s(prev_host, 256u, whost);
        prev_port = port;
        prev_https = is_https;

        if (pub_only && !http_host_resolves_public(whost)) {
            free(wpath); free(wextra); http_push_err(j, "ssrf_blocked"); goto done;
        }
        wchar_t *wobj = sb_http_build_request_target_w(wpath, wextra);
        free(wpath); free(wextra);
        if (!wobj) { http_push_err(j, "oom"); goto done; }

        HINTERNET hconn = WinHttpConnect(hsess, whost, port, 0u);
        wchar_t *wmeth = http_to_wide(j->method, strlen(j->method));
        HINTERNET hreq = (hconn && wmeth)
            ? WinHttpOpenRequest(hconn, wmeth, wobj, NULL, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES, is_https ? WINHTTP_FLAG_SECURE : 0u)
            : NULL;
        free(wmeth); free(wobj);
        if (!hreq) {
            if (hconn) WinHttpCloseHandle(hconn);
            http_push_err(j, "network_error");
            goto done;
        }
        DWORD disable = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES;
        DWORD autologon = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
        if (!WinHttpSetOption(hreq, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable)) ||
            !WinHttpSetOption(hreq, WINHTTP_OPTION_AUTOLOGON_POLICY, &autologon, sizeof(autologon))) {
            WinHttpCloseHandle(hreq);
            WinHttpCloseHandle(hconn);
            http_push_err(j, "internal");
            goto done;
        }
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
        (void)WinHttpSetOption(hreq, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
        for (size_t i = 0u; i < j->header_count; i++) {
            if (j->headers[i].dropped) continue;
            size_t hl = strlen(j->headers[i].name) + 2u + j->headers[i].val_len;
            char *line = (char *)malloc(hl + 1u);
            if (!line) continue;
            snprintf(line, hl + 1u, "%s: %s", j->headers[i].name, j->headers[i].val);
            wchar_t *wl = http_to_wide(line, hl);
            SecureZeroMemory(line, hl);
            free(line);
            if (wl) {
                (void)WinHttpAddRequestHeaders(hreq, wl, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
                SecureZeroMemory(wl, wcslen(wl) * sizeof(wchar_t));
                free(wl);
            }
        }
        http_slot_set_req(j->slot_idx, hreq);
        if (atomic_load(&g_slots[j->slot_idx].cancelled)) {
            http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn); goto done;
        }
        DWORD blen = (DWORD)j->body_len;
        BOOL sent = WinHttpSendRequest(hreq, WINHTTP_NO_ADDITIONAL_HEADERS, 0u,
                                       blen > 0u ? j->body : WINHTTP_NO_REQUEST_DATA, blen, blen, 0u);
        BOOL recvd = sent ? WinHttpReceiveResponse(hreq, NULL) : FALSE;
        if (!recvd) {
            DWORD err = GetLastError();
            http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn);
            if (!atomic_load(&g_slots[j->slot_idx].cancelled)) {
                http_push_err(j, err == ERROR_WINHTTP_TIMEOUT ? "timeout" : "network_error");
            }
            goto done;
        }

        uint8_t rflags = 0u;
        if (want_metrics) {
            WINHTTP_CONNECTION_INFO ci;
            DWORD cisz = sizeof(ci);
            memset(&ci, 0, sizeof(ci));
            char ip[64] = {0};
            if (WinHttpQueryOption(hreq, WINHTTP_OPTION_CONNECTION_INFO, &ci, &cisz)) {
                bool peer_pub = http_sockaddr_public((const struct sockaddr *)&ci.RemoteAddress, ip, sizeof(ip));
                if (pub_only && !peer_pub) {
                    http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn);
                    http_push_err(j, "ssrf_blocked"); goto done;
                }
                if (ip[0]) {
                    size_t pl = strlen(peers);
                    if (pl + strlen(ip) + 2u < sizeof(peers)) {
                        snprintf(peers + pl, sizeof(peers) - pl, "%s%s", pl ? "," : "", ip);
                    }
                    rflags |= SB_HTTP_RFLAG_METRICS;
                }
            } else if (pub_only) {
                http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn);
                http_push_err(j, "ssrf_blocked"); goto done;
            }
        }

        DWORD status = 0u, ssz = sizeof(status);
        if (!WinHttpQueryHeaders(hreq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX)) {
            http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn);
            http_push_err(j, "bad_response"); goto done;
        }
        char loc[SB_HTTP_MAX_URL + 1u], ctype[256], etag[256], meta[4096];
        bool has_loc = http_query_hdr(hreq, WINHTTP_QUERY_LOCATION, loc, sizeof(loc));
        (void)http_query_hdr(hreq, WINHTTP_QUERY_CONTENT_TYPE, ctype, sizeof(ctype));
        (void)http_query_hdr(hreq, WINHTTP_QUERY_ETAG, etag, sizeof(etag));

        bool is_redir = (status == 301u || status == 302u || status == 303u || status == 307u || status == 308u);
        if (is_redir && has_loc && !no_redir) {
            http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn);
            if (hop == SB_HTTP_MAX_REDIRS) { http_push_err(j, "too_many_redirects"); goto done; }
            char next_url[SB_HTTP_MAX_URL + 1u];
            if (!http_resolve_redirect(j->url, loc, next_url, sizeof(next_url))) {
                http_push_err(j, pub_only ? "ssrf_blocked" : "network_error"); goto done;
            }
            snprintf(j->url, sizeof(j->url), "%s", next_url);
            if ((status == 301u || status == 302u || status == 303u) && strcmp(j->method, "HEAD") != 0) {
                http_drop_body_for_redirect(j);
            }
            continue;
        }

        size_t mlen = http_format_meta(meta, sizeof(meta), has_loc ? loc : NULL, ctype, etag, peers);
        if (streaming) {
            uint64_t bp_ms = (j->timeout_ms > 0u && j->timeout_ms < SB_HTTP_STREAM_WAIT_MS)
                ? j->timeout_ms : SB_HTTP_STREAM_WAIT_MS;
            if (!http_push_raw_wait(j->host, j->req_id, (int)j->slot_idx, 'H', rflags, (uint16_t)status,
                                    (const uint8_t *)meta, mlen, NULL, 0u, bp_ms)) {
                http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn);
                if (!atomic_load(&g_slots[j->slot_idx].cancelled)) http_push_err(j, "timeout");
                goto done;
            }
            uint8_t *chunk = (uint8_t *)malloc(SB_HTTP_MAX_CHUNK);
            if (!chunk) { http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn); http_push_err(j, "oom"); goto done; }
            size_t seen = 0u;
            bool ok = true;
            bool bp_timeout = false;
            while (!atomic_load(&g_slots[j->slot_idx].cancelled)) {
                DWORD avail = 0u;
                if (!WinHttpQueryDataAvailable(hreq, &avail)) { ok = false; break; }
                if (avail == 0u) break;
                DWORD want = avail > SB_HTTP_MAX_CHUNK ? SB_HTTP_MAX_CHUNK : avail;
                DWORD got = 0u;
                if (!WinHttpReadData(hreq, chunk, want, &got)) { ok = false; break; }
                if (got == 0u) break;
                if (seen + got > j->max_bytes) {
                    size_t take = j->max_bytes - seen;
                    if (take > 0u &&
                        !http_push_raw_wait(j->host, j->req_id, (int)j->slot_idx, 'C', 0u,
                                            (uint16_t)status, NULL, 0u, chunk, take, bp_ms)) {
                        ok = false;
                        bp_timeout = true;
                        break;
                    }
                    rflags |= SB_HTTP_RFLAG_TRUNCATED;
                    break;
                }
                seen += got;
                if (!http_push_raw_wait(j->host, j->req_id, (int)j->slot_idx, 'C', 0u,
                                        (uint16_t)status, NULL, 0u, chunk, got, bp_ms)) {
                    ok = false;
                    bp_timeout = true;
                    break;
                }
            }
            DWORD err = GetLastError();
            free(chunk);
            http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn);
            if (!atomic_load(&g_slots[j->slot_idx].cancelled)) {
                if (ok) {
                    if (!http_push_raw_wait(j->host, j->req_id, (int)j->slot_idx, 'D', rflags,
                                            (uint16_t)status, NULL, 0u, NULL, 0u, bp_ms) &&
                        !atomic_load(&g_slots[j->slot_idx].cancelled)) {
                        http_push_err(j, "timeout");
                    }
                } else {
                    http_push_err(j, (bp_timeout || err == ERROR_WINHTTP_TIMEOUT) ? "timeout" : "network_error");
                }
            }
            goto done;
        }

        uint8_t *buf = NULL;
        size_t bcap = 0u, blen_out = 0u;
        uint8_t tmp[16384];
        bool ok = true;
        while (!atomic_load(&g_slots[j->slot_idx].cancelled)) {
            DWORD got = 0u;
            if (!WinHttpReadData(hreq, tmp, sizeof(tmp), &got)) { ok = false; break; }
            if (got == 0u) break;
            size_t take = got;
            bool hit_cap = false;
            if (blen_out + take > j->max_bytes) {
                take = j->max_bytes - blen_out;
                rflags |= SB_HTTP_RFLAG_TRUNCATED;
                hit_cap = true;
            }
            if (take > 0u) {
                if (blen_out + take > bcap) {
                    size_t ncap = bcap ? bcap * 2u : 16384u;
                    while (ncap < blen_out + take) ncap *= 2u;
                    if (ncap > j->max_bytes) ncap = j->max_bytes;
                    uint8_t *nb = (uint8_t *)realloc(buf, ncap);
                    if (!nb) { free(buf); http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn); http_push_err(j, "oom"); goto done; }
                    buf = nb; bcap = ncap;
                }
                size_t prev = blen_out;
                memcpy(buf + blen_out, tmp, take);
                blen_out += take;
                if (stop_head && http_has_end_head(buf, blen_out, prev)) {
                    rflags |= SB_HTTP_RFLAG_TRUNCATED;
                    break;
                }
            }
            if (hit_cap) break;
        }
        DWORD err = GetLastError();
        http_slot_close_req(j->slot_idx); WinHttpCloseHandle(hconn);
        if (!atomic_load(&g_slots[j->slot_idx].cancelled)) {
            if (ok) {
                if (!http_push_raw(j->host, j->req_id, (int)j->slot_idx, 'R', rflags, (uint16_t)status,
                                   (const uint8_t *)meta, mlen, buf, blen_out)) {
                    http_push_err(j, "queue_overflow");
                }
            } else {
                http_push_err(j, err == ERROR_WINHTTP_TIMEOUT ? "timeout" : "network_error");
            }
        }
        free(buf);
        goto done;
    }

done:
    if (hsess) WinHttpCloseHandle(hsess);
    AcquireSRWLockExclusive(&g_mu);
    g_slots[j->slot_idx].active = false;
    g_slots[j->slot_idx].hreq = NULL;
    ReleaseSRWLockExclusive(&g_mu);
    http_job_free(j);
    return 0u;
}

static DWORD WINAPI http_img_worker(LPVOID param) {
    (void)param;
    HRESULT chr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    for (;;) {
        AcquireSRWLockExclusive(&g_mu);
        while (!g_img_head) SleepConditionVariableSRW(&g_img_cv, &g_mu, INFINITE, 0u);
        SbImgJob *job = g_img_head;
        g_img_head = job->next;
        if (!g_img_head) g_img_tail = NULL;
        job->next = NULL;
        g_img_running = job;
        ReleaseSRWLockExclusive(&g_mu);

        uint8_t *png = NULL;
        size_t png_len = 0u;
        bool ok = !atomic_load(&job->cancelled) && http_wic_to_png(job->data, job->data_len, job->max_w, job->max_h, &png, &png_len);
        bool cancelled = atomic_load(&job->cancelled);
        if (ok && !cancelled) {
            ok = switchblade_mac_write_private_file((const uint8_t *)job->dest, job->dest_len, png, png_len) != 0u;
        }
        free(png);

        AcquireSRWLockExclusive(&g_mu);
        cancelled = atomic_load(&job->cancelled);
        g_img_running = NULL;
        if (g_img_inflight > 0u) g_img_inflight--;
        ReleaseSRWLockExclusive(&g_mu);

        if (!cancelled) {
            if (ok) (void)http_push_raw(job->host, job->req_id, -1, 'R', 0u, 200u, NULL, 0u, NULL, 0u);
            else (void)http_push_raw(job->host, job->req_id, -1, 'E', 0u, 0u, NULL, 0u, (const uint8_t *)"image_decode", 12u);
        }
        free(job->data); free(job->dest); free(job);
    }
    if (SUCCEEDED(chr)) CoUninitialize();
    return 0u;
}

uint64_t switchblade_mac_http_send(uint64_t host, uint64_t req_id, const uint8_t *spec, uint64_t spec_len,
                                   const uint8_t *body, uint64_t body_len) {
    if (host == 0u || req_id == 0u || body_len > SB_HTTP_MAX_REQ_BODY) return 0u;
    if (body_len > 0u && !body) return 0u;
    SbHttpJob *j = (SbHttpJob *)calloc(1u, sizeof(SbHttpJob));
    if (!j) return 0u;
    j->host = host;
    j->req_id = req_id;
    if (!http_parse_spec(spec, spec_len, j)) { http_job_free(j); return 0u; }
    if (body_len > 0u) {
        j->body = (uint8_t *)malloc((size_t)body_len);
        if (!j->body) { http_job_free(j); return 0u; }
        memcpy(j->body, body, (size_t)body_len);
        j->body_len = (size_t)body_len;
    }
    int slot = -1;
    AcquireSRWLockExclusive(&g_mu);
    for (uint32_t i = 0u; i < SB_HTTP_MAX_INFLIGHT; i++) {
        if (!g_slots[i].active) { slot = (int)i; break; }
    }
    if (slot >= 0) {
        g_slots[slot].active = true;
        atomic_store(&g_slots[slot].cancelled, false);
        g_slots[slot].host = host;
        g_slots[slot].req_id = req_id;
        g_slots[slot].hreq = NULL;
    }
    ReleaseSRWLockExclusive(&g_mu);
    if (slot < 0) { http_job_free(j); return 0u; }
    j->slot_idx = (uint32_t)slot;
    HANDLE th = CreateThread(NULL, 0u, http_worker, j, 0u, NULL);
    if (!th) {
        AcquireSRWLockExclusive(&g_mu);
        g_slots[slot].active = false;
        ReleaseSRWLockExclusive(&g_mu);
        http_job_free(j);
        return 0u;
    }
    CloseHandle(th);
    return 1u;
}

uint64_t switchblade_mac_http_cancel(uint64_t host, uint64_t req_id) {
    HINTERNET to_close[SB_HTTP_MAX_INFLIGHT];
    uint32_t nc = 0u;
    uint64_t hits = 0u;
    SbImgJob *dropped = NULL;
    AcquireSRWLockExclusive(&g_mu);
    for (uint32_t i = 0u; i < SB_HTTP_MAX_INFLIGHT; i++) {
        if (g_slots[i].active && (host == 0u || g_slots[i].host == host) &&
            (req_id == 0u || g_slots[i].req_id == req_id)) {
            atomic_store(&g_slots[i].cancelled, true);
            if (g_slots[i].hreq) { to_close[nc++] = g_slots[i].hreq; g_slots[i].hreq = NULL; }
            hits++;
        }
    }
    if (g_img_running && !atomic_load(&g_img_running->cancelled) &&
        (host == 0u || g_img_running->host == host) && (req_id == 0u || g_img_running->req_id == req_id)) {
        atomic_store(&g_img_running->cancelled, true);
        hits++;
    }
    SbImgJob **ipp = &g_img_head, *iprev = NULL;
    while (*ipp) {
        SbImgJob *cur = *ipp;
        if ((host == 0u || cur->host == host) && (req_id == 0u || cur->req_id == req_id)) {
            *ipp = cur->next;
            if (g_img_tail == cur) g_img_tail = iprev;
            if (g_img_inflight > 0u) g_img_inflight--;
            cur->next = dropped; dropped = cur; hits++;
        } else { iprev = cur; ipp = &cur->next; }
    }
    SbHttpFrame **pp = &g_q_head, *prev = NULL;
    while (*pp) {
        SbHttpFrame *cur = *pp;
        if ((host == 0u || cur->host == host) && (req_id == 0u || cur->req_id == req_id)) {
            *pp = cur->next;
            if (g_q_tail == cur) g_q_tail = prev;
            g_q_count--; g_q_bytes -= cur->total_len;
            free(cur); hits++;
        } else { prev = cur; pp = &cur->next; }
    }
    ReleaseSRWLockExclusive(&g_mu);
    if (hits > 0u) WakeAllConditionVariable(&g_q_cv);
    for (uint32_t i = 0u; i < nc; i++) WinHttpCloseHandle(to_close[i]);
    while (dropped) { SbImgJob *nx = dropped->next; free(dropped->data); free(dropped->dest); free(dropped); dropped = nx; }
    return hits > 0u ? 1u : 0u;
}

uint64_t switchblade_mac_http_drain(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (host == 0u || !buf || cap == 0u) return 0u;
    AcquireSRWLockExclusive(&g_mu);
    SbHttpFrame **pp = &g_q_head, *prev = NULL;
    while (*pp && (*pp)->host != host) { prev = *pp; pp = &(*pp)->next; }
    SbHttpFrame *f = *pp;
    if (!f) {
        if (g_wake_host == host || !g_q_head) { g_wake_pending = false; g_wake_host = 0u; }
        ReleaseSRWLockExclusive(&g_mu);
        return 0u;
    }
    if ((uint64_t)f->total_len > cap) {
        uint64_t need = (uint64_t)f->total_len;
        ReleaseSRWLockExclusive(&g_mu);
        return need;
    }
    *pp = f->next;
    if (g_q_tail == f) g_q_tail = prev;
    g_q_count--;
    g_q_bytes -= f->total_len;
    if (!g_q_head) { g_wake_pending = false; g_wake_host = 0u; }
    ReleaseSRWLockExclusive(&g_mu);
    WakeAllConditionVariable(&g_q_cv);
    uint64_t n = (uint64_t)f->total_len;
    memcpy(buf, f->data, f->total_len);
    free(f);
    return n;
}

uint64_t switchblade_mac_image_to_png(uint64_t host, uint64_t req_id, const uint8_t *data, uint64_t data_len,
                                      uint64_t max_w, uint64_t max_h, const uint8_t *dest_path, uint64_t dest_len) {
    if (host == 0u || req_id == 0u || !data || data_len == 0u || data_len > SB_HTTP_IMG_MAX_IN) return 0u;
    if (!dest_path || dest_len == 0u || dest_len > 4096u || memchr(dest_path, 0, (size_t)dest_len)) return 0u;
    SbImgJob *job = (SbImgJob *)calloc(1u, sizeof(SbImgJob));
    if (!job) return 0u;
    job->data = (uint8_t *)malloc((size_t)data_len);
    job->dest = (char *)malloc((size_t)dest_len + 1u);
    if (!job->data || !job->dest) { free(job->data); free(job->dest); free(job); return 0u; }
    memcpy(job->data, data, (size_t)data_len);
    memcpy(job->dest, dest_path, (size_t)dest_len);
    job->dest[dest_len] = '\0';
    job->host = host; job->req_id = req_id; job->max_w = max_w; job->max_h = max_h;
    job->data_len = (size_t)data_len; job->dest_len = (size_t)dest_len;
    atomic_init(&job->cancelled, false);

    AcquireSRWLockExclusive(&g_mu);
    if (g_img_inflight >= SB_IMG_MAX_INFLIGHT) {
        ReleaseSRWLockExclusive(&g_mu);
        free(job->data); free(job->dest); free(job);
        return 0u;
    }
    if (!g_img_started) {
        HANDLE th = CreateThread(NULL, 0u, http_img_worker, NULL, 0u, NULL);
        if (!th) {
            ReleaseSRWLockExclusive(&g_mu);
            free(job->data); free(job->dest); free(job);
            return 0u;
        }
        CloseHandle(th);
        g_img_started = true;
    }
    if (g_img_tail) g_img_tail->next = job; else g_img_head = job;
    g_img_tail = job;
    g_img_inflight++;
    ReleaseSRWLockExclusive(&g_mu);
    WakeConditionVariable(&g_img_cv);
    return 1u;
}

void switchblade_win_http_shutdown(uint64_t host) {
    (void)switchblade_mac_http_cancel(host, 0u);
}

#ifdef HTTP_WIN_TEST_HOOKS
bool sb_http_win_test_ipv4_public(const uint8_t ip[4]) { return http_ipv4_public(ip); }
bool sb_http_win_test_ipv6_public(const uint8_t ip[16]) { return http_ipv6_public(ip); }
bool sb_http_win_test_parse_spec(const char *spec, char *method_out, char *url_out, uint64_t *flags_out) {
    SbHttpJob *j = (SbHttpJob *)calloc(1u, sizeof(SbHttpJob));
    if (!j) return false;
    bool ok = http_parse_spec((const uint8_t *)spec, (uint64_t)strlen(spec), j);
    if (ok) {
        if (method_out) strcpy(method_out, j->method);
        if (url_out) strcpy(url_out, j->url);
        if (flags_out) *flags_out = j->flags;
    }
    http_job_free(j);
    return ok;
}
bool sb_http_win_test_resolve_redirect(const char *base, const char *loc, char *out, size_t cap) {
    return http_resolve_redirect(base, loc, out, cap);
}
bool sb_http_win_test_wic_to_png(const uint8_t *d, size_t n, uint64_t mw, uint64_t mh, uint8_t **ob, size_t *ol) {
    return http_wic_to_png(d, n, mw, mh, ob, ol);
}
bool sb_http_win_test_url_allowed(const char *url, bool pub_only) {
    wchar_t whost[256] = {0};
    wchar_t *wpath = (wchar_t *)calloc(SB_HTTP_MAX_URL + 2u, sizeof(wchar_t));
    wchar_t *wextra = (wchar_t *)calloc(SB_HTTP_MAX_URL + 2u, sizeof(wchar_t));
    if (!wpath || !wextra) { free(wpath); free(wextra); return false; }
    bool ok = http_crack_url_checked(url, pub_only, whost, NULL, NULL, wpath, wextra);
    free(wpath);
    free(wextra);
    return ok;
}
bool sb_http_win_test_request_target(const char *url, wchar_t *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = L'\0';
    wchar_t whost[256] = {0};
    wchar_t *wpath = (wchar_t *)calloc(SB_HTTP_MAX_URL + 2u, sizeof(wchar_t));
    wchar_t *wextra = (wchar_t *)calloc(SB_HTTP_MAX_URL + 2u, sizeof(wchar_t));
    if (!wpath || !wextra) { free(wpath); free(wextra); return false; }
    bool ok = http_crack_url_checked(url, false, whost, NULL, NULL, wpath, wextra);
    wchar_t *wobj = ok ? sb_http_build_request_target_w(wpath, wextra) : NULL;
    free(wpath);
    free(wextra);
    if (!wobj) return false;
    size_t n = wcslen(wobj);
    bool fit = n < cap;
    if (fit) memcpy(out, wobj, (n + 1u) * sizeof(wchar_t));
    free(wobj);
    return fit;
}
bool sb_http_win_test_redirect_drop_body(const char *spec, const char *hdr_name, bool *dropped_out, char *method_out) {
    SbHttpJob *j = (SbHttpJob *)calloc(1u, sizeof(SbHttpJob));
    if (!j) return false;
    if (!http_parse_spec((const uint8_t *)spec, (uint64_t)strlen(spec), j)) {
        http_job_free(j);
        return false;
    }
    j->body = (uint8_t *)malloc(4u);
    if (j->body) { memcpy(j->body, "data", 4u); j->body_len = 4u; }
    http_drop_body_for_redirect(j);
    bool found = false;
    if (method_out) strcpy(method_out, j->method);
    for (size_t i = 0u; i < j->header_count; i++) {
        if (_stricmp(j->headers[i].name, hdr_name) == 0) {
            if (dropped_out) *dropped_out = j->headers[i].dropped;
            found = true;
        }
    }
    bool body_cleared = (j->body == NULL && j->body_len == 0u);
    http_job_free(j);
    return found && body_cleared;
}
bool sb_http_win_test_push_wait(uint64_t host, uint64_t req_id, uint8_t kind,
                                const uint8_t *body, size_t body_len, uint64_t wait_ms) {
    return http_push_raw_wait(host, req_id, -1, kind, 0u, 200u, NULL, 0u, body, body_len, wait_ms);
}
size_t sb_http_win_test_q_max_frames(void) { return SB_HTTP_Q_MAX_FRAMES; }
#endif
