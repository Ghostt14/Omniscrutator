// Linux HTTP spec parser, origin/URL validation, header parser, redirects, and curl config.
#define _GNU_SOURCE
#include "os_linux_http.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

void sb_http_memzero(void *p, size_t n) {
    if (!p || n == 0u) return;
    volatile uint8_t *vp = (volatile uint8_t *)p;
    for (size_t i = 0u; i < n; i++) vp[i] = 0u;
}

void sb_http_job_free(SbHttpJob *j) {
    if (!j) return;
    for (size_t i = 0u; i < j->header_count; i++) {
        free(j->headers[i].name);
        if (j->headers[i].val) {
            sb_http_memzero(j->headers[i].val, j->headers[i].val_len);
            free(j->headers[i].val);
        }
    }
    if (j->body) {
        sb_http_memzero(j->body, j->body_len);
        free(j->body);
    }
    sb_http_memzero(j->url, sizeof(j->url));
    free(j);
}

void sb_http_drop_header(SbHttpHdr *h) {
    if (!h || h->dropped) return;
    if (h->val) sb_http_memzero(h->val, h->val_len);
    h->dropped = true;
}

static bool sb_http_parse_u64_strict(const uint8_t *p, size_t len, uint64_t *out) {
    if (!p || len == 0u || !out) return false;
    uint64_t v = 0uLL;
    for (size_t i = 0u; i < len; i++) {
        if (p[i] < '0' || p[i] > '9') return false;
        uint64_t d = (uint64_t)(p[i] - '0');
        if (v > (UINT64_MAX - d) / 10uLL) return false;
        v = v * 10uLL + d;
    }
    *out = v;
    return true;
}

static bool sb_http_valid_method(const uint8_t *p, size_t len, char out[8]) {
    static const char *const kMethods[6] = { "GET", "POST", "PUT", "PATCH", "DELETE", "HEAD" };
    if (!p || len == 0u || len >= 8u) return false;
    for (int i = 0; i < 6; i++) {
        if (strlen(kMethods[i]) == len && memcmp(p, kMethods[i], len) == 0) {
            memcpy(out, kMethods[i], len + 1u);
            return true;
        }
    }
    return false;
}

bool sb_http_parse_origin(const char *url, SbHttpOrigin *out) {
    if (!url || !out) return false;
    memset(out, 0, sizeof(*out));
    const char *p = NULL;
    if (strncmp(url, "https://", 8) == 0) {
        out->https = true;
        out->port = 443u;
        p = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        out->https = false;
        out->port = 80u;
        p = url + 7;
    } else {
        return false;
    }
    const char *auth_end = p;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') auth_end++;
    if (auth_end <= p) return false;

    const char *hp = p;
    for (const char *q = p; q < auth_end; q++) {
        if (*q == '@') hp = q + 1;
    }
    if (hp >= auth_end) return false;

    const char *hstart = hp;
    const char *hend = NULL;
    const char *pstr = NULL;
    if (*hp == '[') {
        const char *rb = (const char *)memchr(hp + 1, ']', (size_t)(auth_end - (hp + 1)));
        if (!rb || rb <= hp + 1) return false;
        hstart = hp + 1;
        hend = rb;
        if (rb + 1 < auth_end) {
            if (rb[1] != ':') return false;
            pstr = rb + 2;
        }
    } else {
        const char *col = (const char *)memchr(hp, ':', (size_t)(auth_end - hp));
        hend = col ? col : auth_end;
        if (col) pstr = col + 1;
        if (memchr(hstart, ']', (size_t)(hend - hstart)) != NULL) return false;
    }

    size_t hlen = (size_t)(hend - hstart);
    if (hlen == 0u || hlen >= sizeof(out->host)) return false;
    for (size_t i = 0u; i < hlen; i++) {
        out->host[i] = (char)tolower((unsigned char)hstart[i]);
    }
    out->host[hlen] = '\0';

    if (pstr) {
        size_t plen = (size_t)(auth_end - pstr);
        uint64_t pv = 0uLL;
        if (plen == 0u || plen > 5u || !sb_http_parse_u64_strict((const uint8_t *)pstr, plen, &pv)) return false;
        if (pv == 0uLL || pv > 65535uLL) return false;
        out->port = (uint16_t)pv;
    }
    return true;
}

bool sb_http_validate_public_url(const char *url, char *host_out, size_t host_cap) {
    if (!url || !host_out || host_cap == 0u) return false;
    host_out[0] = '\0';
    size_t ulen = strlen(url);
    if (ulen < 9u || ulen > SB_HTTP_MAX_URL || strncmp(url, "https://", 8) != 0) return false;
    for (size_t i = 0u; i < ulen; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c <= 0x20u || c == 0x7Fu || c == '\\' || c == '"' || c == '<' || c == '>' || c == 0x60u) {
            return false;
        }
    }
    const char *p = url + 8;
    const char *auth_end = p;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') auth_end++;
    if (auth_end <= p) return false;

    const char *col = NULL;
    for (const char *q = p; q < auth_end; q++) {
        if (*q == '@' || *q == '[' || *q == ']') return false;
        if (*q == ':') {
            if (col != NULL) return false;
            col = q;
        }
    }
    const char *hend = auth_end;
    if (col) {
        size_t plen = (size_t)(auth_end - (col + 1));
        if (plen != 3u || memcmp(col + 1, "443", 3) != 0) return false;
        hend = col;
    }
    size_t hlen = (size_t)(hend - p);
    if (hlen == 0u || hlen > 253u || hlen >= host_cap) return false;
    for (size_t i = 0u; i < hlen; i++) {
        unsigned char c = (unsigned char)p[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok) return false;
        host_out[i] = (char)tolower(c);
    }
    host_out[hlen] = '\0';
    return true;
}

bool sb_http_same_origin(const SbHttpOrigin *a, const SbHttpOrigin *b) {
    return a->https == b->https && a->port == b->port && strcmp(a->host, b->host) == 0;
}

static bool sb_http_has_header_ci(const SbHttpJob *j, const char *name) {
    for (size_t i = 0u; i < j->header_count; i++) {
        if (!j->headers[i].dropped && strcasecmp(j->headers[i].name, name) == 0) return true;
    }
    return false;
}

bool sb_http_parse_spec(const uint8_t *spec, uint64_t spec_len, SbHttpJob *j) {
    if (!spec || spec_len == 0uLL || spec_len > SB_HTTP_MAX_SPEC || !j) return false;
    size_t slen = (size_t)spec_len;
    if (memchr(spec, '\0', slen) != NULL || memchr(spec, '\r', slen) != NULL) return false;

    const uint8_t *nl = (const uint8_t *)memchr(spec, '\n', slen);
    if (!nl) return false;
    size_t l1_len = (size_t)(nl - spec);

    const uint8_t *f_ptr[5];
    size_t         f_len[5];
    size_t         fc = 0u;
    const uint8_t *cur = spec;
    const uint8_t *l1_end = spec + l1_len;
    while (fc < 5u) {
        const uint8_t *tab = (const uint8_t *)memchr(cur, '\t', (size_t)(l1_end - cur));
        f_ptr[fc] = cur;
        f_len[fc] = tab ? (size_t)(tab - cur) : (size_t)(l1_end - cur);
        fc++;
        if (!tab) break;
        cur = tab + 1;
        if (fc == 5u) return false;
    }
    if (fc != 5u) return false;

    if (!sb_http_valid_method(f_ptr[0], f_len[0], j->method)) return false;

    if (f_len[1] == 0u || f_len[1] > SB_HTTP_MAX_URL) return false;
    for (size_t i = 0u; i < f_len[1]; i++) {
        if (f_ptr[1][i] <= 0x20u || f_ptr[1][i] == 0x7Fu) return false;
    }
    memcpy(j->url, f_ptr[1], f_len[1]);
    j->url[f_len[1]] = '\0';

    SbHttpOrigin orig;
    if (!sb_http_parse_origin(j->url, &orig)) return false;

    uint64_t raw_max = 0uLL;
    if (!sb_http_parse_u64_strict(f_ptr[2], f_len[2], &j->flags)) return false;
    if ((j->flags & ~SB_HTTP_VALID_FLAGS) != 0uLL) return false;
    if ((j->flags & (uint64_t)(SWITCHBLADE_HTTP_STREAM | SWITCHBLADE_HTTP_PUBLIC_ONLY)) ==
        (uint64_t)(SWITCHBLADE_HTTP_STREAM | SWITCHBLADE_HTTP_PUBLIC_ONLY)) {
        return false;
    }
    if (!sb_http_parse_u64_strict(f_ptr[3], f_len[3], &j->timeout_ms)) return false;
    if (!sb_http_parse_u64_strict(f_ptr[4], f_len[4], &raw_max)) return false;

    if ((j->flags & SWITCHBLADE_HTTP_PUBLIC_ONLY) != 0uLL) {
        char host_tmp[256];
        if (!sb_http_validate_public_url(j->url, host_tmp, sizeof(host_tmp))) return false;
    }

    if ((j->flags & SWITCHBLADE_HTTP_STREAM) != 0uLL) {
        j->max_bytes_set = false;
        j->max_bytes = 0u;
    } else {
        j->max_bytes_set = true;
        if (raw_max == 0uLL) j->max_bytes = SB_HTTP_DEF_MAX_BYTES;
        else if (raw_max > SB_HTTP_CAP_MAX_BYTES) j->max_bytes = SB_HTTP_CAP_MAX_BYTES;
        else j->max_bytes = (size_t)raw_max;
    }

    const uint8_t *p = nl + 1;
    const uint8_t *end = spec + slen;
    while (p < end) {
        if (j->header_count >= SB_HTTP_MAX_HEADERS) return false;
        const uint8_t *hnl = (const uint8_t *)memchr(p, '\n', (size_t)(end - p));
        if (!hnl) return false;
        const uint8_t *col = (const uint8_t *)memchr(p, ':', (size_t)(hnl - p));
        if (!col) return false;
        size_t nlen = (size_t)(col - p);
        if (nlen == 0u || nlen > SB_HTTP_MAX_HDR_NAME) return false;
        for (size_t i = 0u; i < nlen; i++) {
            unsigned char c = p[i];
            bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '-';
            if (!ok) return false;
        }
        const uint8_t *vp = col + 1;
        if (vp < hnl && *vp == ' ') vp++;
        size_t vlen = (size_t)(hnl - vp);
        if (vlen > SB_HTTP_MAX_HDR_VAL) return false;
        for (size_t i = 0u; i < vlen; i++) {
            unsigned char c = vp[i];
            if (c == '\0' || c == '\r' || c == '\n' || (c < 0x20u && c != '\t') || c == 0x7Fu) {
                return false;
            }
        }
        char *nm = (char *)malloc(nlen + 1u);
        char *vl = (char *)malloc(vlen + 1u);
        if (!nm || !vl) {
            free(nm);
            free(vl);
            return false;
        }
        memcpy(nm, p, nlen);
        nm[nlen] = '\0';
        if (vlen > 0u) memcpy(vl, vp, vlen);
        vl[vlen] = '\0';
        j->headers[j->header_count].name = nm;
        j->headers[j->header_count].val = vl;
        j->headers[j->header_count].val_len = vlen;
        j->headers[j->header_count].dropped = false;
        j->header_count++;
        p = hnl + 1;
    }
    return true;
}

static void sb_http_copy_hdr_val(char *dst, size_t cap, const uint8_t *src, size_t len) {
    if (!dst || cap == 0u) return;
    size_t o = 0u;
    size_t safe = gui2_linux_utf8_floor(src, len, cap - 1u);
    for (size_t i = 0u; i < safe; i++) {
        unsigned char c = src[i];
        if (c == '\0' || c == '\r' || c == '\n' || c == 0x7Fu) continue;
        if (c == '\t') dst[o++] = ' ';
        else if (c >= 0x20u) dst[o++] = (char)c;
    }
    dst[o] = '\0';
}

bool sb_http_parse_hdr_block(const uint8_t *buf, size_t len, SbHttpJob *j, SbHttpHdrInfo *info) {
    memset(info, 0, sizeof(*info));
    j->resp_location[0] = '\0';
    j->resp_ctype[0] = '\0';
    j->resp_etag[0] = '\0';
    if (!buf || len < 10u || memcmp(buf, "HTTP/", 5) != 0) return false;

    const uint8_t *end = buf + len;
    const uint8_t *nl = (const uint8_t *)memchr(buf, '\n', len);
    const uint8_t *l1_end = nl ? nl : end;
    if (l1_end > buf && l1_end[-1] == '\r') l1_end--;

    const uint8_t *sp = (const uint8_t *)memchr(buf + 5, ' ', (size_t)(l1_end - (buf + 5)));
    if (!sp) return false;
    while (sp < l1_end && *sp == ' ') sp++;
    if (l1_end - sp < 3) return false;
    if (sp[0] < '0' || sp[0] > '9' || sp[1] < '0' || sp[1] > '9' || sp[2] < '0' || sp[2] > '9') {
        return false;
    }
    if (l1_end - sp > 3 && sp[3] != ' ' && sp[3] != '\t') return false;
    uint16_t st = (uint16_t)((sp[0] - '0') * 100 + (sp[1] - '0') * 10 + (sp[2] - '0'));
    if (st < 100u || st > 999u) return false;
    info->status = st;

    if (st == 200u && l1_end - sp > 3) {
        const uint8_t *rp = sp + 3;
        while (rp < l1_end && (*rp == ' ' || *rp == '\t')) rp++;
        if ((size_t)(l1_end - rp) >= 22u && strncasecmp((const char *)rp, "connection established", 22) == 0) {
            info->is_connect_ok = true;
        }
    }

    if (!nl) return true;
    const uint8_t *p = nl + 1;
    while (p < end) {
        const uint8_t *lnl = (const uint8_t *)memchr(p, '\n', (size_t)(end - p));
        const uint8_t *lend = lnl ? lnl : end;
        if (lend > p && lend[-1] == '\r') lend--;
        if (lend > p) {
            const uint8_t *col = (const uint8_t *)memchr(p, ':', (size_t)(lend - p));
            if (col && col > p) {
                size_t nlen = (size_t)(col - p);
                const uint8_t *vp = col + 1;
                const uint8_t *ve = lend;
                while (vp < ve && (*vp == ' ' || *vp == '\t')) vp++;
                while (ve > vp && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
                size_t vlen = (size_t)(ve - vp);
                if (nlen == 8u && strncasecmp((const char *)p, "location", 8) == 0) {
                    if (vlen >= sizeof(j->resp_location)) {
                        j->resp_location[0] = '\0';
                        info->has_location = false;
                    } else {
                        sb_http_copy_hdr_val(j->resp_location, sizeof(j->resp_location), vp, vlen);
                        info->has_location = (j->resp_location[0] != '\0');
                    }
                } else if (nlen == 12u && strncasecmp((const char *)p, "content-type", 12) == 0) {
                    sb_http_copy_hdr_val(j->resp_ctype, sizeof(j->resp_ctype), vp, vlen);
                } else if (nlen == 4u && strncasecmp((const char *)p, "etag", 4) == 0) {
                    sb_http_copy_hdr_val(j->resp_etag, sizeof(j->resp_etag), vp, vlen);
                }
            }
        }
        if (!lnl) break;
        p = lnl + 1;
    }
    return true;
}

size_t sb_http_find_hdr_end(const uint8_t *buf, size_t start, size_t len, size_t *dlen_out) {
    for (size_t i = start; i + 1u < len; i++) {
        if (buf[i] == '\r' && i + 3u < len && buf[i + 1u] == '\n' &&
            buf[i + 2u] == '\r' && buf[i + 3u] == '\n') {
            *dlen_out = 4u;
            return i;
        }
        if (buf[i] == '\n' && buf[i + 1u] == '\n') {
            *dlen_out = 2u;
            return i;
        }
    }
    return SIZE_MAX;
}

size_t sb_http_find_end_head(const uint8_t *buf, size_t start, size_t len) {
    static const char tag[8] = "</head>";
    if (!buf || len < 7u) return 0u;
    for (size_t i = start; i + 7u <= len; i++) {
        if (buf[i] != '<') continue;
        bool match = true;
        for (size_t j = 1u; j < 7u; j++) {
            unsigned char c = buf[i + j];
            if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + ('a' - 'A'));
            if (c != (unsigned char)tag[j]) { match = false; break; }
        }
        if (match) return i + 7u;
    }
    return 0u;
}

void sb_http_append_peer(char *peers, size_t cap, const char *ip) {
    if (!peers || cap == 0u || !ip || !ip[0]) return;
    size_t ilen = strlen(ip);
    if (ilen >= 64u) return;
    for (size_t i = 0u; i < ilen; i++) {
        char c = ip[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F') || c == '.' || c == ':';
        if (!ok) return;
    }
    const char *p = peers;
    while (*p) {
        const char *cm = strchr(p, ',');
        size_t tlen = cm ? (size_t)(cm - p) : strlen(p);
        if (tlen == ilen && memcmp(p, ip, ilen) == 0) return;
        if (!cm) break;
        p = cm + 1;
    }
    size_t plen = strlen(peers);
    size_t need = (plen > 0u ? 1u : 0u) + ilen;
    if (need >= cap - plen) return;
    if (plen > 0u) peers[plen++] = ',';
    memcpy(peers + plen, ip, ilen + 1u);
}

bool sb_http_ip_str_valid(const char *s) {
    if (!s || !s[0]) return false;
    struct in_addr a4;
    struct in6_addr a6;
    return inet_pton(AF_INET, s, &a4) == 1 || inet_pton(AF_INET6, s, &a6) == 1;
}

size_t sb_http_format_meta(
    char *out,
    size_t cap,
    const char *location,
    const char *ctype,
    const char *etag,
    const char *peers
) {
    size_t pos = 0u;
    const char *keys[4] = { "location", "content-type", "etag", "peers" };
    const char *vals[4] = { location, ctype, etag, peers };
    for (int i = 0; i < 4; i++) {
        if (!vals[i] || !vals[i][0]) continue;
        if (i == 0 && strlen(vals[i]) > SB_HTTP_MAX_META_LOC) continue;
        int w = snprintf(out + pos, cap - pos, "%s=%s\n", keys[i], vals[i]);
        if (w <= 0 || (size_t)w >= cap - pos) break;
        pos += (size_t)w;
    }
    if (pos < cap) out[pos] = '\0';
    return pos;
}

static bool sb_http_cfg_append_raw(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {
    if (n > SIZE_MAX - *len) return false;
    if (*len + n + 1u > *cap) {
        size_t ncap = *cap ? (*cap * 2u) : 1024u;
        while (ncap < *len + n + 1u) {
            if (ncap > SIZE_MAX / 2u) return false;
            ncap *= 2u;
        }
        char *nb = (char *)malloc(ncap);
        if (!nb) return false;
        if (*buf) {
            memcpy(nb, *buf, *len);
            sb_http_memzero(*buf, *len);
            free(*buf);
        }
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
    return true;
}

static bool sb_http_cfg_append_quoted(char **buf, size_t *len, size_t *cap, const char *s) {
    for (const char *p = s; *p; p++) {
        if (*p == '\\' || *p == '"') {
            char esc[2] = { '\\', *p };
            if (!sb_http_cfg_append_raw(buf, len, cap, esc, 2u)) return false;
        } else if (*p == '\t') {
            if (!sb_http_cfg_append_raw(buf, len, cap, "\\t", 2u)) return false;
        } else {
            if (!sb_http_cfg_append_raw(buf, len, cap, p, 1u)) return false;
        }
    }
    return true;
}

char *sb_http_build_curl_cfg(const SbHttpJob *j, bool has_body, size_t *out_len) {
    char *buf = NULL;
    size_t len = 0u, cap = 0u;
    if (!sb_http_cfg_append_raw(&buf, &len, &cap, "url = \"", 7u) ||
        !sb_http_cfg_append_quoted(&buf, &len, &cap, j->url) ||
        !sb_http_cfg_append_raw(&buf, &len, &cap, "\"\n", 2u)) {
        goto fail;
    }
    for (size_t i = 0u; i < j->header_count; i++) {
        if (j->headers[i].dropped) continue;
        if (!sb_http_cfg_append_raw(&buf, &len, &cap, "header = \"", 10u) ||
            !sb_http_cfg_append_raw(&buf, &len, &cap, j->headers[i].name, strlen(j->headers[i].name))) {
            goto fail;
        }
        if (j->headers[i].val_len > 0u) {
            if (!sb_http_cfg_append_raw(&buf, &len, &cap, ": ", 2u) ||
                !sb_http_cfg_append_quoted(&buf, &len, &cap, j->headers[i].val)) {
                goto fail;
            }
        } else {
            if (!sb_http_cfg_append_raw(&buf, &len, &cap, ";", 1u)) goto fail;
        }
        if (!sb_http_cfg_append_raw(&buf, &len, &cap, "\"\n", 2u)) goto fail;
    }
    if (!has_body &&
        (strcmp(j->method, "POST") == 0 || strcmp(j->method, "PUT") == 0 || strcmp(j->method, "PATCH") == 0) &&
        !sb_http_has_header_ci(j, "Content-Length")) {
        if (!sb_http_cfg_append_raw(&buf, &len, &cap, "header = \"Content-Length: 0\"\n", 29u)) goto fail;
    }
    *out_len = len;
    return buf;
fail:
    if (buf) {
        sb_http_memzero(buf, len);
        free(buf);
    }
    *out_len = 0u;
    return NULL;
}

bool sb_http_resolve_redirect(const char *base, const char *loc, char *out, size_t out_cap) {
    if (!base || !loc || !out || out_cap == 0u) return false;
    size_t llen = strlen(loc);
    if (llen == 0u || llen > SB_HTTP_MAX_URL) return false;
    for (size_t i = 0u; i < llen; i++) {
        if ((unsigned char)loc[i] <= 0x20u || (unsigned char)loc[i] == 0x7Fu) return false;
    }
    if (strncmp(loc, "https://", 8) == 0 || strncmp(loc, "http://", 7) == 0) {
        if (llen >= out_cap) return false;
        memcpy(out, loc, llen + 1u);
        return true;
    }
    const char *scheme_end = strstr(base, "://");
    if (!scheme_end) return false;
    const char *auth_start = scheme_end + 3;
    const char *auth_end = auth_start;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') auth_end++;

    int w = -1;
    if (loc[0] == '/' && loc[1] == '/') {
        w = snprintf(out, out_cap, "%.*s:%s", (int)(scheme_end - base), base, loc);
    } else if (loc[0] == '/') {
        w = snprintf(out, out_cap, "%.*s%s", (int)(auth_end - base), base, loc);
    } else {
        for (size_t i = 0u; i < llen; i++) {
            char c = loc[i];
            if (c == '/' || c == '?' || c == '#') break;
            if (c == ':') return false; // non-http(s) scheme
        }
        if (loc[0] == '?') {
            const char *q = strpbrk(auth_end, "?#");
            size_t blen = q ? (size_t)(q - base) : strlen(base);
            w = snprintf(out, out_cap, "%.*s%s", (int)blen, base, loc);
        } else {
            const char *pend = strpbrk(auth_end, "?#");
            if (!pend) pend = base + strlen(base);
            const char *slash = pend;
            while (slash > auth_end && slash[-1] != '/') slash--;
            if (slash > auth_end) {
                w = snprintf(out, out_cap, "%.*s%s", (int)(slash - base), base, loc);
            } else {
                w = snprintf(out, out_cap, "%.*s/%s", (int)(auth_end - base), base, loc);
            }
        }
    }
    return w > 0 && (size_t)w < out_cap && (size_t)w <= SB_HTTP_MAX_URL;
}
