// Pure helpers for http_win.c: public-IP SSRF guard, UTF-8/UTF-16 conversion,
// spec/header/redirect parsing, and WIC raster-to-PNG transcoding.
#pragma once

#include "http_win_core.h"

static bool http_ipv4_public(const uint8_t ip[4]) {
    uint32_t a = ip[0], b = ip[1], c = ip[2];
    if (a == 0u || a == 10u || a == 127u || a >= 224u) return false;
    if (a == 100u && (b & 0xC0u) == 64u) return false;
    if (a == 169u && b == 254u) return false;
    if (a == 172u && b >= 16u && b <= 31u) return false;
    if (a == 192u && b == 0u && (c == 0u || c == 2u)) return false;
    if (a == 192u && b == 88u && c == 99u) return false;
    if (a == 192u && b == 168u) return false;
    if (a == 198u && (b == 18u || b == 19u)) return false;
    if (a == 198u && b == 51u && c == 100u) return false;
    if (a == 203u && b == 0u && c == 113u) return false;
    return true;
}

static bool http_ipv6_public(const uint8_t ip[16]) {
    bool v4m = true;
    for (int i = 0; i < 10; i++) {
        if (ip[i] != 0u) { v4m = false; break; }
    }
    if (v4m && ip[10] == 0xFFu && ip[11] == 0xFFu) return http_ipv4_public(ip + 12);
    if (ip[0] == 0x00u && ip[1] == 0x64u && ip[2] == 0xFFu && ip[3] == 0x9Bu) {
        for (int i = 4; i < 12; i++) { if (ip[i] != 0u) return false; }
        return http_ipv4_public(ip + 12);
    }
    // Require 2000::/3 global unicast (rejects ::/8, 100::/64, fc00::/7, fe80::/10, fec0::/10, ff00::/8).
    if ((ip[0] & 0xE0u) != 0x20u) return false;
    if (ip[0] == 0x20u && ip[1] == 0x02u) return false;
    if (ip[0] == 0x20u && ip[1] == 0x01u) {
        if (ip[2] == 0x00u && ip[3] == 0x00u) return false;
        if (ip[2] == 0x00u && ip[3] == 0x02u && ip[4] == 0x00u && ip[5] == 0x00u) return false;
        if (ip[2] == 0x00u && (ip[3] & 0xF0u) == 0x20u) return false;
        if (ip[2] == 0x0Du && ip[3] == 0xB8u) return false;
    }
    return true;
}

static bool http_sockaddr_public(const struct sockaddr *sa, char *ip_out, size_t ip_cap) {
    if (ip_out && ip_cap > 0u) ip_out[0] = '\0';
    if (!sa) return false;
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)sa;
        if (ip_out && ip_cap > 0u) (void)inet_ntop(AF_INET, &s4->sin_addr, ip_out, ip_cap);
        return http_ipv4_public((const uint8_t *)&s4->sin_addr);
    }
    if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)sa;
        if (s6->sin6_scope_id != 0u) return false;
        if (ip_out && ip_cap > 0u) (void)inet_ntop(AF_INET6, &s6->sin6_addr, ip_out, ip_cap);
        return http_ipv6_public((const uint8_t *)&s6->sin6_addr);
    }
    return false;
}

static bool http_host_resolves_public(const wchar_t *whost) {
    if (!whost || !whost[0] || wcschr(whost, L'%')) return false;
    if (!InitOnceExecuteOnce(&g_wsa_once, http_wsa_init, NULL, NULL)) return false;
    wchar_t bare[256];
    size_t len = wcslen(whost);
    if (len >= 2u && whost[0] == L'[' && whost[len - 1u] == L']') {
        if (len - 2u >= 256u) return false;
        memcpy(bare, whost + 1, (len - 2u) * sizeof(wchar_t));
        bare[len - 2u] = L'\0';
        whost = bare;
    }
    ADDRINFOW hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    ADDRINFOW *res = NULL;
    if (GetAddrInfoW(whost, NULL, &hints, &res) != 0 || !res) return false;
    bool ok = true;
    size_t count = 0u;
    for (ADDRINFOW *it = res; it; it = it->ai_next) {
        count++;
        if (!http_sockaddr_public(it->ai_addr, NULL, 0u)) { ok = false; break; }
    }
    FreeAddrInfoW(res);
    return ok && count > 0u;
}

static wchar_t *http_to_wide(const char *s, size_t n) {
    if (!s || n > 0x7fffffffu) return NULL;
    if (n == 0u) {
        wchar_t *z = (wchar_t *)calloc(1u, sizeof(wchar_t));
        return z;
    }
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, w, need) != need) {
        free(w);
        return NULL;
    }
    w[need] = L'\0';
    return w;
}

static size_t http_to_utf8(const wchar_t *w, char *out, size_t cap) {
    if (!out || cap == 0u) return 0u;
    out[0] = '\0';
    if (!w || !w[0]) return 0u;
    int n = WideCharToMultiByte(CP_UTF8, 0u, w, -1, out, (int)cap, NULL, NULL);
    if (n <= 0) { out[0] = '\0'; return 0u; }
    return (size_t)(n - 1);
}

static void http_job_free(SbHttpJob *j) {
    if (!j) return;
    for (size_t i = 0u; i < j->header_count; i++) {
        if (j->headers[i].val) {
            SecureZeroMemory(j->headers[i].val, j->headers[i].val_len);
            free(j->headers[i].val);
        }
        free(j->headers[i].name);
    }
    if (j->body) {
        SecureZeroMemory(j->body, j->body_len);
        free(j->body);
    }
    free(j);
}

static bool http_parse_u64(const char *s, size_t n, uint64_t *out) {
    if (n == 0u || n > 20u) return false;
    uint64_t v = 0u;
    for (size_t i = 0u; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        uint64_t d = (uint64_t)(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10u) return false;
        v = v * 10u + d;
    }
    *out = v;
    return true;
}

static bool http_method_ok(const char *m) {
    static const char *const ok[] = { "GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", "OPTIONS" };
    for (size_t i = 0u; i < sizeof(ok) / sizeof(ok[0]); i++) {
        if (strcmp(m, ok[i]) == 0) return true;
    }
    return false;
}

static bool http_parse_spec(const uint8_t *spec, uint64_t spec_len, SbHttpJob *j) {
    if (!spec || spec_len == 0u || spec_len > SB_HTTP_MAX_SPEC) return false;
    if (memchr(spec, 0, (size_t)spec_len) != NULL) return false;
    const char *p = (const char *)spec;
    const char *end = p + (size_t)spec_len;
    const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
    if (!nl) return false;
    const char *fields[5];
    size_t flens[5];
    const char *cur = p;
    for (int i = 0; i < 5; i++) {
        fields[i] = cur;
        if (i < 4) {
            const char *tab = (const char *)memchr(cur, '\t', (size_t)(nl - cur));
            if (!tab) return false;
            flens[i] = (size_t)(tab - cur);
            cur = tab + 1;
        } else {
            if (memchr(cur, '\t', (size_t)(nl - cur)) != NULL) return false;
            flens[i] = (size_t)(nl - cur);
        }
    }
    if (flens[0] == 0u || flens[0] >= sizeof(j->method)) return false;
    memcpy(j->method, fields[0], flens[0]);
    j->method[flens[0]] = '\0';
    if (!http_method_ok(j->method)) return false;
    if (flens[1] < 8u || flens[1] > SB_HTTP_MAX_URL) return false;
    memcpy(j->url, fields[1], flens[1]);
    j->url[flens[1]] = '\0';
    if (_strnicmp(j->url, "http://", 7) != 0 && _strnicmp(j->url, "https://", 8) != 0) return false;
    for (size_t i = 0u; i < flens[1]; i++) {
        unsigned char c = (unsigned char)j->url[i];
        if (c <= ' ' || c == 0x7Fu) return false;
    }
    uint64_t flags = 0u, tmo = 0u, maxb = 0u;
    if (!http_parse_u64(fields[2], flens[2], &flags) || (flags & ~SB_HTTP_VALID_FLAGS) != 0u) return false;
    if (!http_parse_u64(fields[3], flens[3], &tmo)) return false;
    if (!http_parse_u64(fields[4], flens[4], &maxb)) return false;
    j->flags = flags;
    j->timeout_ms = tmo == 0u ? SB_HTTP_DEF_TIMEOUT_MS : (tmo > SB_HTTP_CAP_TIMEOUT_MS ? SB_HTTP_CAP_TIMEOUT_MS : tmo);
    if (maxb == 0u) maxb = (flags & SWITCHBLADE_HTTP_STREAM) ? SB_HTTP_CAP_MAX_BYTES : SB_HTTP_DEF_MAX_BYTES;
    if (maxb > SB_HTTP_CAP_MAX_BYTES) maxb = SB_HTTP_CAP_MAX_BYTES;
    j->max_bytes = (size_t)maxb;

    cur = nl + 1;
    while (cur < end) {
        const char *ln = (const char *)memchr(cur, '\n', (size_t)(end - cur));
        if (!ln) return false;
        size_t llen = (size_t)(ln - cur);
        if (llen > 0u) {
            if (j->header_count >= SB_HTTP_MAX_HEADERS) return false;
            const char *col = (const char *)memchr(cur, ':', llen);
            if (!col) return false;
            size_t nlen = (size_t)(col - cur);
            if (nlen == 0u || nlen > SB_HTTP_MAX_HDR_NAME) return false;
            for (size_t i = 0u; i < nlen; i++) {
                unsigned char c = (unsigned char)cur[i];
                if (!isalnum(c) && c != '-') return false;
            }
            const char *vp = col + 1;
            while (vp < ln && *vp == ' ') vp++;
            size_t vlen = (size_t)(ln - vp);
            if (vlen > SB_HTTP_MAX_HDR_VAL || memchr(vp, '\r', vlen) != NULL) return false;
            char *nm = (char *)malloc(nlen + 1u);
            char *vl = (char *)malloc(vlen + 1u);
            if (!nm || !vl) { free(nm); free(vl); return false; }
            memcpy(nm, cur, nlen); nm[nlen] = '\0';
            if (vlen > 0u) memcpy(vl, vp, vlen);
            vl[vlen] = '\0';
            j->headers[j->header_count++] = (SbHttpHdr){ nm, vl, vlen, false };
        }
        cur = ln + 1;
    }
    return true;
}

static bool http_query_hdr(HINTERNET hreq, DWORD info, char *out, size_t cap) {
    out[0] = '\0';
    DWORD bytes = 0u;
    if (WinHttpQueryHeaders(hreq, info, WINHTTP_HEADER_NAME_BY_INDEX, NULL, &bytes, WINHTTP_NO_HEADER_INDEX)) return false;
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes == 0u || bytes > 32768u) return false;
    wchar_t *wb = (wchar_t *)malloc(bytes + sizeof(wchar_t));
    if (!wb) return false;
    bool ok = WinHttpQueryHeaders(hreq, info, WINHTTP_HEADER_NAME_BY_INDEX, wb, &bytes, WINHTTP_NO_HEADER_INDEX) != FALSE;
    if (ok) {
        wb[bytes / sizeof(wchar_t)] = L'\0';
        size_t n = http_to_utf8(wb, out, cap);
        for (size_t i = 0u; i < n; i++) {
            if (out[i] == '\r' || out[i] == '\n') { out[i] = '\0'; break; }
        }
    }
    free(wb);
    return ok && out[0] != '\0';
}

static size_t http_format_meta(char *out, size_t cap, const char *loc, const char *ct, const char *etag, const char *peers) {
    const char *keys[4] = { "location", "content-type", "etag", "peers" };
    const char *vals[4] = { loc, ct, etag, peers };
    size_t pos = 0u;
    for (int i = 0; i < 4; i++) {
        if (!vals[i] || !vals[i][0]) continue;
        if (i == 0 && strlen(vals[i]) > SB_HTTP_MAX_META_LOC) continue;
        int w = snprintf(out + pos, cap - pos, "%s=%s\n", keys[i], vals[i]);
        if (w <= 0 || (size_t)w >= cap - pos) break;
        pos += (size_t)w;
    }
    out[pos] = '\0';
    return pos;
}

static bool http_has_end_head(const uint8_t *buf, size_t len, size_t from) {
    if (len < 7u) return false;
    size_t start = from > 7u ? from - 7u : 0u;
    for (size_t i = start; i + 7u <= len; i++) {
        if (buf[i] == '<' && buf[i + 1] == '/' &&
            tolower(buf[i + 2]) == 'h' && tolower(buf[i + 3]) == 'e' &&
            tolower(buf[i + 4]) == 'a' && tolower(buf[i + 5]) == 'd' &&
            buf[i + 6] == '>') return true;
    }
    return false;
}

static bool http_resolve_redirect(const char *base, const char *loc, char *out, size_t cap) {
    if (!loc || !loc[0]) return false;
    if (_strnicmp(loc, "http://", 7) == 0 || _strnicmp(loc, "https://", 8) == 0) {
        if (strlen(loc) >= cap) return false;
        snprintf(out, cap, "%s", loc);
        return true;
    }
    const char *scheme_end = strstr(base, "://");
    if (!scheme_end) return false;
    size_t slen = (size_t)(scheme_end - base);
    if (loc[0] == '/' && loc[1] == '/') {
        return (size_t)snprintf(out, cap, "%.*s:%s", (int)slen, base, loc) < cap;
    }
    const char *auth = scheme_end + 3;
    const char *path = strpbrk(auth, "/?#");
    size_t olen = path ? (size_t)(path - base) : strlen(base);
    if (loc[0] == '/') {
        return (size_t)snprintf(out, cap, "%.*s%s", (int)olen, base, loc) < cap;
    }
    if (loc[0] == '#') {
        const char *frag = path ? strchr(path, '#') : NULL;
        size_t flen = frag ? (size_t)(frag - base) : strlen(base);
        return (size_t)snprintf(out, cap, "%.*s%s", (int)flen, base, loc) < cap;
    }
    const char *q = path ? strpbrk(path, "?#") : NULL;
    size_t plen = q ? (size_t)(q - base) : strlen(base);
    if (loc[0] == '?') {
        return (size_t)snprintf(out, cap, "%.*s%s", (int)plen, base, loc) < cap;
    }
    while (plen > olen && base[plen - 1u] != '/') plen--;
    return (size_t)snprintf(out, cap, "%.*s%s%s", (int)plen, base, (plen == olen ? "/" : ""), loc) < cap;
}

static bool http_is_sensitive_hdr(const char *name) {
    return _stricmp(name, "authorization") == 0 ||
           _stricmp(name, "proxy-authorization") == 0 ||
           _stricmp(name, "cookie") == 0;
}

static uint16_t http_wic_read_orientation(IWICBitmapFrameDecode *frame) {
    static const wchar_t *const queries[] = {
        L"/app1/ifd/{ushort=274}",
        L"/ifd/{ushort=274}",
        L"System.Photo.Orientation",
    };
    IWICMetadataQueryReader *reader = NULL;
    uint16_t orient = 1u;
    if (SUCCEEDED(IWICBitmapFrameDecode_GetMetadataQueryReader(frame, &reader)) && reader) {
        for (size_t i = 0u; i < sizeof(queries) / sizeof(queries[0]); i++) {
            PROPVARIANT var;
            PropVariantInit(&var);
            bool found = SUCCEEDED(IWICMetadataQueryReader_GetMetadataByName(reader, queries[i], &var)) &&
                         var.vt == VT_UI2;
            if (found) orient = var.uiVal;
            PropVariantClear(&var);
            if (found) break;
        }
        IWICMetadataQueryReader_Release(reader);
    }
    return (orient >= 1u && orient <= 8u) ? orient : 1u;
}

static bool http_wic_to_png(const uint8_t *data, size_t len, uint64_t max_w, uint64_t max_h,
                            uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL; *out_len = 0u;
    if (!data || len == 0u || len > SB_HTTP_IMG_MAX_IN) return false;
    IWICImagingFactory *fac = NULL;
    IWICStream *in_st = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICFormatConverter *conv = NULL;
    IStream *out_st = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *eframe = NULL;
    bool ok = false;

    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IWICImagingFactory, (void **)&fac))) goto out;
    if (FAILED(IWICImagingFactory_CreateStream(fac, &in_st))) goto out;
    if (FAILED(IWICStream_InitializeFromMemory(in_st, (BYTE *)data, (DWORD)len))) goto out;
    if (FAILED(IWICImagingFactory_CreateDecoderFromStream(
            fac, (IStream *)in_st, NULL, WICDecodeMetadataCacheOnDemand, &dec))) goto out;
    if (FAILED(IWICBitmapDecoder_GetFrame(dec, 0u, &frame))) goto out;
    UINT w = 0u, h = 0u;
    if (FAILED(IWICBitmapFrameDecode_GetSize(frame, &w, &h)) || w == 0u || h == 0u) goto out;
    if (w > SB_HTTP_IMG_MAX_DIM || h > SB_HTTP_IMG_MAX_DIM || (uint64_t)w * (uint64_t)h > SB_HTTP_IMG_MAX_PIXELS) goto out;

    uint16_t orient = http_wic_read_orientation(frame);
    uint32_t tw = 0u, th = 0u, ow = 0u, oh = 0u;
    sb_http_oriented_dims((uint32_t)w, (uint32_t)h, orient, max_w, max_h, &tw, &th, &ow, &oh);
    IWICBitmapSource *src = (IWICBitmapSource *)frame;
    if (tw != (uint32_t)w || th != (uint32_t)h) {
        if (FAILED(IWICImagingFactory_CreateBitmapScaler(fac, &scaler))) goto out;
        if (FAILED(IWICBitmapScaler_Initialize(scaler, src, (UINT)tw, (UINT)th, WICBitmapInterpolationModeFant))) goto out;
        src = (IWICBitmapSource *)scaler;
    }
    if (FAILED(IWICImagingFactory_CreateFormatConverter(fac, &conv))) goto out;
    if (FAILED(IWICFormatConverter_Initialize(
            conv, src, &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) goto out;
    if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &out_st))) goto out;
    if (FAILED(IWICImagingFactory_CreateEncoder(fac, &GUID_ContainerFormatPng, NULL, &enc))) goto out;
    if (FAILED(IWICBitmapEncoder_Initialize(enc, out_st, WICBitmapEncoderNoCache))) goto out;
    if (FAILED(IWICBitmapEncoder_CreateNewFrame(enc, &eframe, NULL))) goto out;
    if (FAILED(IWICBitmapFrameEncode_Initialize(eframe, NULL))) goto out;
    if (FAILED(IWICBitmapFrameEncode_SetSize(eframe, (UINT)ow, (UINT)oh))) goto out;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(IWICBitmapFrameEncode_SetPixelFormat(eframe, &pf))) goto out;
    if (orient == 1u) {
        if (FAILED(IWICBitmapFrameEncode_WriteSource(eframe, (IWICBitmapSource *)conv, NULL))) goto out;
    } else {
        if (!IsEqualGUID(&pf, &GUID_WICPixelFormat32bppBGRA)) goto out;
        size_t src_stride = (size_t)tw * 4u;
        if (src_stride == 0u || (size_t)th > SIZE_MAX / src_stride) goto out;
        size_t px_bytes = src_stride * (size_t)th;
        if (px_bytes > (size_t)UINT32_MAX) goto out;
        uint8_t *raw_px = (uint8_t *)malloc(px_bytes);
        if (!raw_px) goto out;
        HRESULT chr = IWICFormatConverter_CopyPixels(conv, NULL, (UINT)src_stride, (UINT)px_bytes, raw_px);
        uint32_t rw = 0u, rh = 0u;
        uint8_t *rot_px = SUCCEEDED(chr)
            ? sb_http_apply_orientation_bgra(raw_px, tw, th, orient, &rw, &rh)
            : NULL;
        free(raw_px);
        if (!rot_px || rw != ow || rh != oh) { free(rot_px); goto out; }
        HRESULT whr = IWICBitmapFrameEncode_WritePixels(
            eframe, (UINT)oh, (UINT)((size_t)ow * 4u), (UINT)px_bytes, rot_px);
        free(rot_px);
        if (FAILED(whr)) goto out;
    }
    if (FAILED(IWICBitmapFrameEncode_Commit(eframe))) goto out;
    if (FAILED(IWICBitmapEncoder_Commit(enc))) goto out;

    STATSTG st;
    if (FAILED(IStream_Stat(out_st, &st, STATFLAG_NONAME))) goto out;
    if (st.cbSize.QuadPart == 0u || st.cbSize.QuadPart > SB_HTTP_IMG_MAX_OUT) goto out;
    HGLOBAL hg = NULL;
    if (FAILED(GetHGlobalFromStream(out_st, &hg)) || !hg) goto out;
    const void *raw = GlobalLock(hg);
    if (!raw) goto out;
    size_t sz = (size_t)st.cbSize.QuadPart;
    uint8_t *copy = (uint8_t *)malloc(sz);
    if (copy) { memcpy(copy, raw, sz); *out_buf = copy; *out_len = sz; ok = true; }
    GlobalUnlock(hg);

out:
    if (eframe) IWICBitmapFrameEncode_Release(eframe);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (out_st) IStream_Release(out_st);
    if (conv) IWICFormatConverter_Release(conv);
    if (scaler) IWICBitmapScaler_Release(scaler);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (in_st) IWICStream_Release(in_st);
    if (fac) IWICImagingFactory_Release(fac);
    return ok;
}
