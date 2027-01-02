// Internal shared declarations for the Linux async HTTP client and async PNG worker.
#pragma once

#include "os_linux_internal.h"

#ifndef SWITCHBLADE_MENU_HTTP_READY
#define SWITCHBLADE_MENU_HTTP_READY 414
#endif
#ifndef SWITCHBLADE_HTTP_NO_REDIRECT
#define SWITCHBLADE_HTTP_NO_REDIRECT    1u
#endif
#ifndef SWITCHBLADE_HTTP_STREAM
#define SWITCHBLADE_HTTP_STREAM         2u
#endif
#ifndef SWITCHBLADE_HTTP_STOP_HEAD
#define SWITCHBLADE_HTTP_STOP_HEAD      4u
#endif
#ifndef SWITCHBLADE_HTTP_PUBLIC_ONLY
#define SWITCHBLADE_HTTP_PUBLIC_ONLY    8u
#endif
#ifndef SWITCHBLADE_HTTP_RETAIN_METRICS
#define SWITCHBLADE_HTTP_RETAIN_METRICS 16u
#endif

#define SB_HTTP_MAX_INFLIGHT      16
#define SB_IMG_MAX_INFLIGHT       8u
#define SB_HTTP_MAX_SPEC          (64u * 1024u)
#define SB_HTTP_MAX_URL           8192u
#define SB_HTTP_MAX_HEADERS       32u
#define SB_HTTP_MAX_HDR_NAME      256u
#define SB_HTTP_MAX_HDR_VAL       8192u
#define SB_HTTP_MAX_HDR_BYTES     (64u * 1024u)
#define SB_HTTP_MAX_REDIRS        5
#define SB_HTTP_MAX_CHUNK         65536u
#define SB_HTTP_DEF_MAX_BYTES     (1024u * 1024u)
#define SB_HTTP_CAP_MAX_BYTES     (16u * 1024u * 1024u)
#define SB_HTTP_MAX_REQ_BODY      (32u * 1024u * 1024u)
#define SB_HTTP_DEF_TIMEOUT_MS    10000uLL
#define SB_HTTP_CAP_TIMEOUT_MS    300000uLL
#define SB_HTTP_MAX_META_LOC      2048u
#define SB_HTTP_VALID_FLAGS       ((uint64_t)(SWITCHBLADE_HTTP_NO_REDIRECT | SWITCHBLADE_HTTP_STREAM | \
                                   SWITCHBLADE_HTTP_STOP_HEAD | SWITCHBLADE_HTTP_PUBLIC_ONLY | \
                                   SWITCHBLADE_HTTP_RETAIN_METRICS))
#define SB_HTTP_Q_MAX_FRAMES      512u
#define SB_HTTP_Q_ERR_SLACK       64u
#define SB_HTTP_Q_ERR_SLACK_BYTES (SB_HTTP_Q_ERR_SLACK * 256u)
#define SB_HTTP_Q_MAX_BYTES       (64u * 1024u * 1024u)
#define SB_HTTP_IMG_MAX_IN        (16u * 1024u * 1024u)
#define SB_HTTP_IMG_MAX_OUT       (32u * 1024u * 1024u)
#define SB_HTTP_IMG_MAX_DIM       4096u
#define SB_HTTP_IMG_MAX_PIXELS    16777216uLL

typedef struct {
    bool         active;
    _Atomic bool cancelled;
    uint64_t     host;
    uint64_t     req_id;
    pid_t        child_pid;
} SbHttpSlot;

typedef struct {
    char  *name;
    char  *val;
    size_t val_len;
    bool   dropped;
} SbHttpHdr;

typedef struct {
    bool     https;
    char     host[256];
    uint16_t port;
} SbHttpOrigin;

typedef struct {
    uint64_t  host;
    uint64_t  req_id;
    uint64_t  flags;
    uint64_t  timeout_ms;
    size_t    max_bytes;
    bool      max_bytes_set;
    int       slot_idx;
    char      method[8];
    char      url[SB_HTTP_MAX_URL + 1u];
    SbHttpHdr headers[SB_HTTP_MAX_HEADERS];
    size_t    header_count;
    uint8_t  *body;
    size_t    body_len;
    char      resp_location[SB_HTTP_MAX_URL + 1u];
    char      resp_ctype[256];
    char      resp_etag[256];
    char      peers[512];
    char      meta_buf[10240];
    uint8_t   hdr_buf[SB_HTTP_MAX_HDR_BYTES];
    uint8_t   io_tmp[16384];
} SbHttpJob;

typedef struct {
    uint16_t status;
    bool     is_connect_ok;
    bool     has_location;
} SbHttpHdrInfo;

typedef enum {
    SB_HOP_DONE = 0,
    SB_HOP_REDIRECT,
    SB_HOP_CANCELLED,
} SbHttpHopResult;

extern pthread_mutex_t g_http_mu;
extern SbHttpSlot      g_http_slots[SB_HTTP_MAX_INFLIGHT];

// os_linux_http_parse.c
void   sb_http_memzero(void *p, size_t n);
void   sb_http_job_free(SbHttpJob *j);
void   sb_http_drop_header(SbHttpHdr *h);
bool   sb_http_parse_origin(const char *url, SbHttpOrigin *out);
bool   sb_http_validate_public_url(const char *url, char *host_out, size_t host_cap);
bool   sb_http_same_origin(const SbHttpOrigin *a, const SbHttpOrigin *b);
bool   sb_http_parse_spec(const uint8_t *spec, uint64_t spec_len, SbHttpJob *j);
bool   sb_http_parse_hdr_block(const uint8_t *buf, size_t len, SbHttpJob *j, SbHttpHdrInfo *info);
size_t sb_http_find_hdr_end(const uint8_t *buf, size_t start, size_t len, size_t *dlen_out);
size_t sb_http_find_end_head(const uint8_t *buf, size_t start, size_t len);
void   sb_http_append_peer(char *peers, size_t cap, const char *ip);
bool   sb_http_ip_str_valid(const char *s);
size_t sb_http_format_meta(
    char *out,
    size_t cap,
    const char *location,
    const char *ctype,
    const char *etag,
    const char *peers
);
char  *sb_http_build_curl_cfg(const SbHttpJob *j, bool has_body, size_t *out_len);
bool   sb_http_resolve_redirect(const char *base, const char *loc, char *out, size_t out_cap);

// os_linux_http_curl.c
SbHttpHopResult sb_http_run_hop(SbHttpJob *j, const char *resolve_arg, uint64_t deadline_ns, uint16_t *redir_status_out);

// os_linux_http.c
bool sb_http_push_frame(
    const SbHttpJob *j,
    uint8_t kind,
    uint8_t rflags,
    uint16_t status,
    const uint8_t *meta,
    size_t meta_len,
    const uint8_t *body,
    size_t body_len
);
void sb_http_push_err(const SbHttpJob *j, const char *code);

// os_linux_image.c
bool sb_linux_image_encode_png(
    const uint8_t *data,
    size_t data_len,
    uint64_t max_w,
    uint64_t max_h,
    uint8_t **out_buf,
    size_t *out_len
);
