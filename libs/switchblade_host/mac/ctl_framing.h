// Shared control-socket size bounds, error envelopes, and chunked line framing
// for macOS, Linux, and Windows. Pure C11/C23 with no platform socket headers.
#ifndef SWITCHBLADE_CTL_FRAMING_H
#define SWITCHBLADE_CTL_FRAMING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Keep in sync with CTL_MAX_REQ_BYTES / CTL_MAX_RESP_BYTES in src/host/control_service.blood.
#define SB_CTL_MAX_REQ     (1u * 1024u * 1024u)
#define SB_CTL_MAX_RESP    (4u * 1024u * 1024u)
#define SB_CTL_MAX_URL_REQ (64u * 1024u)
#define SB_CTL_INIT_BUF    4096u
#define SB_CTL_READ_CHUNK  8192u

#define SB_CTL_ERR_REQ_TOO_LARGE \
    "{\"ok\":false,\"error\":\"control request exceeds maximum size (1048576 bytes)\"}"
#define SB_CTL_ERR_RESP_TOO_LARGE \
    "{\"ok\":false,\"error\":\"control response exceeds maximum size (4194304 bytes)\"}"
#define SB_CTL_ERR_REQ_TOO_LARGE_NL  SB_CTL_ERR_REQ_TOO_LARGE "\n"

// Returns > 0 bytes read, 0 on EOF, -2 on EINTR/WSAEINTR (retry), or -1 on error.
typedef ptrdiff_t (*SbCtlRecvFn)(void *ctx, char *buf, size_t len);

typedef enum {
    SB_CTL_READ_OK = 0,
    SB_CTL_READ_EOF_OR_ERR = 1,
    SB_CTL_READ_TOO_LARGE = 2,
    SB_CTL_READ_OOM = 3,
} SbCtlReadStatus;

static inline bool sb_ctl_looks_complete_json(const char *buf, size_t len) {
    size_t a = 0u, b = len;
    while (a < b && (buf[a] == ' ' || buf[a] == '\t')) a++;
    while (b > a && (buf[b - 1u] == ' ' || buf[b - 1u] == '\t')) b--;
    return (b - a >= 2u) && buf[a] == '{' && buf[b - 1u] == '}';
}

static inline uint64_t sb_ctl_copy_err(uint8_t *out, uint64_t out_cap, const char *msg, size_t msg_len) {
    if (!out || out_cap <= (uint64_t)msg_len) return 0u;
    memcpy(out, msg, msg_len);
    out[msg_len] = '\0';
    return (uint64_t)msg_len;
}

// Read one '\n'-terminated (or EOF-terminated complete JSON) line up to max_len
// payload bytes (excluding '\r', '\n', and the trailing NUL). Allocates lazily
// on the first payload byte and doubles from SB_CTL_INIT_BUF up to max_len + 1.
// Caller frees the returned buffer when non-NULL.
static inline char *sb_ctl_read_line_alloc(
    SbCtlRecvFn recv_fn, void *ctx, size_t max_len,
    size_t *out_len, SbCtlReadStatus *out_status
) {
    if (out_len) *out_len = 0u;
    if (out_status) *out_status = SB_CTL_READ_EOF_OR_ERR;
    if (!recv_fn || max_len == 0u || max_len >= SIZE_MAX - 1u) return NULL;

    char *buf = NULL;
    size_t cap = 0u;
    size_t len = 0u;
    char chunk[SB_CTL_READ_CHUNK];
    const size_t limit = max_len + 1u;

    for (;;) {
        ptrdiff_t r = recv_fn(ctx, chunk, sizeof(chunk));
        if (r == -2) continue;
        if (r < 0) {
            free(buf);
            return NULL;
        }
        if (r == 0) {
            if (len > 0u && sb_ctl_looks_complete_json(buf, len)) {
                buf[len] = '\0';
                if (out_len) *out_len = len;
                if (out_status) *out_status = SB_CTL_READ_OK;
                return buf;
            }
            free(buf);
            return NULL;
        }
        for (size_t i = 0u; i < (size_t)r; i++) {
            char ch = chunk[i];
            if (ch == '\n') {
                if (len == 0u) {
                    free(buf);
                    return NULL;
                }
                buf[len] = '\0';
                if (out_len) *out_len = len;
                if (out_status) *out_status = SB_CTL_READ_OK;
                return buf;
            }
            if (ch == '\r') continue;
            if (len >= max_len) {
                free(buf);
                if (out_status) *out_status = SB_CTL_READ_TOO_LARGE;
                return NULL;
            }
            if (len + 1u >= cap) {
                size_t next_cap = (cap == 0u) ? SB_CTL_INIT_BUF
                    : (cap > limit / 2u ? limit : cap * 2u);
                if (next_cap > limit) next_cap = limit;
                char *nb = (char *)realloc(buf, next_cap);
                if (!nb) {
                    free(buf);
                    if (out_status) *out_status = SB_CTL_READ_OOM;
                    return NULL;
                }
                buf = nb;
                cap = next_cap;
            }
            buf[len++] = ch;
        }
    }
}

// Read one '\n'-terminated (or EOF-terminated complete JSON) line into a
// caller-owned buffer of size cap (at most cap - 1 payload bytes plus NUL).
// Never returns a truncated line: sets SB_CTL_READ_TOO_LARGE and returns 0.
static inline size_t sb_ctl_read_line_into(
    SbCtlRecvFn recv_fn, void *ctx, char *buf, size_t cap,
    SbCtlReadStatus *out_status
) {
    if (out_status) *out_status = SB_CTL_READ_EOF_OR_ERR;
    if (!recv_fn || !buf || cap < 2u) return 0u;

    const size_t max_len = cap - 1u;
    size_t len = 0u;
    char chunk[SB_CTL_READ_CHUNK];

    for (;;) {
        ptrdiff_t r = recv_fn(ctx, chunk, sizeof(chunk));
        if (r == -2) continue;
        if (r < 0) {
            buf[0] = '\0';
            return 0u;
        }
        if (r == 0) {
            if (len > 0u && sb_ctl_looks_complete_json(buf, len)) {
                buf[len] = '\0';
                if (out_status) *out_status = SB_CTL_READ_OK;
                return len;
            }
            buf[0] = '\0';
            return 0u;
        }
        for (size_t i = 0u; i < (size_t)r; i++) {
            char ch = chunk[i];
            if (ch == '\n') {
                buf[len] = '\0';
                if (len > 0u && out_status) *out_status = SB_CTL_READ_OK;
                return len;
            }
            if (ch == '\r') continue;
            if (len >= max_len) {
                buf[0] = '\0';
                if (out_status) *out_status = SB_CTL_READ_TOO_LARGE;
                return 0u;
            }
            buf[len++] = ch;
        }
    }
}

#endif
