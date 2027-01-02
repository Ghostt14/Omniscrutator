// Linux Now Playing artwork loader (libs/gui2/linux/media_linux_art.h).
// Resolves MPRIS mpris:artUrl (safe local file:// and SSRF-guarded https://) into a cached
// <= 128x128 0600 PNG under art_dir, matching media_mac.m without adding required .so libraries.
#pragma once

#include "os_linux_http.h"
#include "net_public_ip.h"

#define MEDIA_ART_MAX_PX     128u
#define MEDIA_ART_MAX_BYTES  (4u * 1024u * 1024u)
#define MEDIA_ART_URL_MAX    2048u
#define MEDIA_ART_PATH_MAX   1024u
#define MEDIA_ART_CURL_MS    4000
#define MEDIA_ART_CONV_MS    2000

static inline bool media_art_has_ctrl(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20u || *p == 0x7Fu) return true;
    }
    return false;
}

static inline bool media_art_is_png(const uint8_t *data, size_t len) {
    static const uint8_t sig[8] = { 0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au };
    return data && len >= 33u && memcmp(data, sig, sizeof(sig)) == 0;
}

static inline const char *media_art_raster_ext(const uint8_t *data, size_t len) {
    if (!data) return NULL;
    if (len >= 3u && data[0] == 0xFFu && data[1] == 0xD8u && data[2] == 0xFFu) return "jpg";
    if (len >= 12u && memcmp(data, "RIFF", 4u) == 0 && memcmp(data + 8u, "WEBP", 4u) == 0) return "webp";
    return NULL;
}

static inline bool media_art_cache_path(const char *art_dir, uint64_t hash, char *out, size_t cap) {
    size_t dlen = strlen(art_dir);
    while (dlen > 1u && art_dir[dlen - 1u] == '/') dlen--;
    int w = snprintf(out, cap, "%.*s/np-%016llx.png", (int)dlen, art_dir, (unsigned long long)hash);
    return w > 0 && (size_t)w < cap;
}

static inline bool media_art_cache_hit(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

// Decode a local file:// URL (empty or "localhost" authority only). Rejects invalid escapes,
// embedded NUL/control bytes, relative paths, ".." segments, and /proc, /sys, /dev trees.
static inline bool media_art_decode_file_url(const char *url, char *out, size_t cap) {
    if (!url || !out || cap < 2u) return false;
    out[0] = '\0';
    if (strncasecmp(url, "file://", 7u) != 0) return false;
    const char *p = url + 7u;
    if (p[0] == '/') {
        // file:///path
    } else if (strncasecmp(p, "localhost/", 10u) == 0) {
        p += 9u;
    } else {
        return false;
    }

    size_t o = 0u;
    while (*p && *p != '?' && *p != '#') {
        unsigned char ch = (unsigned char)*p++;
        if (ch == '%') {
            if (!p[0] || !p[1]) return false;
            int hi = os_lin_hex_val(p[0]);
            int lo = os_lin_hex_val(p[1]);
            if (hi < 0 || lo < 0) return false;
            ch = (unsigned char)((hi << 4) | lo);
            p += 2;
        }
        if (ch < 0x20u || ch == 0x7Fu) return false;
        if (o + 1u >= cap) return false;
        out[o++] = (char)ch;
    }
    out[o] = '\0';
    if (o < 2u || out[0] != '/') return false;

    const char *seg = out;
    while (*seg) {
        while (*seg == '/') seg++;
        const char *end = seg;
        while (*end && *end != '/') end++;
        if ((size_t)(end - seg) == 2u && seg[0] == '.' && seg[1] == '.') return false;
        seg = end;
    }
    if (strncmp(out, "/proc/", 6u) == 0 || strncmp(out, "/sys/", 5u) == 0 ||
        strncmp(out, "/dev/", 5u) == 0) {
        return false;
    }
    return true;
}

static inline uint8_t *media_art_read_regular_file(const char *path, size_t *out_len) {
    *out_len = 0u;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || (uint64_t)st.st_size > MEDIA_ART_MAX_BYTES) {
        close(fd);
        return NULL;
    }
    size_t want = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(want);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t got = 0u;
    while (got < want) {
        ssize_t r = read(fd, buf + got, want - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got == 0u) {
        free(buf);
        return NULL;
    }
    *out_len = got;
    return buf;
}

// Fetch an https:// artwork URL from a verified globally routable IP with DNS pinned via --resolve,
// no redirects, no proxy bypass, and a strict 4 MiB cap.
static inline uint8_t *media_art_fetch_https(const char *url, size_t *out_len) {
    *out_len = 0u;
    if (!gui2_linux_has_cmd("curl")) return NULL;
    char host[256];
    if (!sb_http_validate_public_url(url, host, sizeof(host))) return NULL;
    char ip[INET6_ADDRSTRLEN + 2u] = { 0 };
    if (!sb_host_all_ips_public(host, ip, sizeof(ip)) || !ip[0] || !sb_ip_str_is_public(ip)) {
        return NULL;
    }
    const char *clean_ip = ip;
    char unwrapped[INET6_ADDRSTRLEN] = { 0 };
    size_t ilen = strlen(ip);
    if (ilen >= 2u && ip[0] == '[' && ip[ilen - 1u] == ']' && ilen - 2u < sizeof(unwrapped)) {
        memcpy(unwrapped, ip + 1, ilen - 2u);
        clean_ip = unwrapped;
    }
    char resolve_arg[384];
    int rw = (strchr(clean_ip, ':') != NULL)
        ? snprintf(resolve_arg, sizeof(resolve_arg), "%s:443:[%s]", host, clean_ip)
        : snprintf(resolve_arg, sizeof(resolve_arg), "%s:443:%s", host, clean_ip);
    if (rw <= 0 || (size_t)rw >= sizeof(resolve_arg)) return NULL;

    char max_fs[32];
    snprintf(max_fs, sizeof(max_fs), "%u", (unsigned)MEDIA_ART_MAX_BYTES);
    char *argv[] = {
        (char *)"curl",
        (char *)"--silent",
        (char *)"--fail",
        (char *)"--proto", (char *)"=https",
        (char *)"--max-redirs", (char *)"0",
        (char *)"--noproxy", (char *)"*",
        (char *)"--connect-timeout", (char *)"2",
        (char *)"--max-time", (char *)"3",
        (char *)"--max-filesize", max_fs,
        (char *)"--resolve", resolve_arg,
        (char *)"-A", (char *)"Switchblade/0.2 (+https://github.com/anomalyco/switchblade)",
        (char *)"--", (char *)url,
        NULL,
    };

    size_t cap = MEDIA_ART_MAX_BYTES + 2u;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return NULL;
    Gui2LinuxChildOpts opts = {
        .timeout_ms = MEDIA_ART_CURL_MS,
        .merge_stderr = false,
        .drain_to_eof = false,
        .scrub_env = true,
    };
    int code = 127;
    size_t got = gui2_linux_run_child(argv, &opts, (char *)buf, cap, &code);
    if (code != 0 || got == 0u || got > MEDIA_ART_MAX_BYTES) {
        free(buf);
        return NULL;
    }
    *out_len = got;
    return buf;
}

// Convert JPEG/WebP bytes to a <= 128x128 PNG using an installed desktop helper when available,
// then re-validate and re-encode the resulting PNG through Cairo (sb_linux_image_encode_png).
static inline bool media_art_transcode_external(
    const uint8_t *data, size_t len, const char *ext, const char *art_dir,
    uint8_t **png_out, size_t *png_len_out
) {
    bool has_gdk = gui2_linux_has_cmd("gdk-pixbuf-thumbnailer");
    bool has_ff = !has_gdk && gui2_linux_has_cmd("ffmpeg");
    if (!has_gdk && !has_ff) return false;

    static _Atomic uint64_t g_art_tmp_seq = 1uLL;
    uint64_t seq = atomic_fetch_add(&g_art_tmp_seq, 1uLL);
    size_t dlen = strlen(art_dir);
    while (dlen > 1u && art_dir[dlen - 1u] == '/') dlen--;

    char tmp_in[MEDIA_ART_PATH_MAX];
    char tmp_out[MEDIA_ART_PATH_MAX];
    int wi = snprintf(tmp_in, sizeof(tmp_in), "%.*s/.np-in-%d-%llu.%s",
                      (int)dlen, art_dir, (int)getpid(), (unsigned long long)seq, ext);
    int wo = snprintf(tmp_out, sizeof(tmp_out), "%.*s/.np-out-%d-%llu.png",
                      (int)dlen, art_dir, (int)getpid(), (unsigned long long)seq);
    if (wi <= 0 || (size_t)wi >= sizeof(tmp_in) || wo <= 0 || (size_t)wo >= sizeof(tmp_out)) {
        return false;
    }
    if (!gui2_linux_write_private_bytes(tmp_in, data, len)) return false;

    char size_s[16];
    snprintf(size_s, sizeof(size_s), "%u", (unsigned)MEDIA_ART_MAX_PX);
    char *gdk_argv[] = {
        (char *)"gdk-pixbuf-thumbnailer", (char *)"-s", size_s, tmp_in, tmp_out, NULL,
    };
    char *ff_argv[] = {
        (char *)"ffmpeg", (char *)"-nostdin", (char *)"-v", (char *)"error",
        (char *)"-protocol_whitelist", (char *)"file", (char *)"-y",
        (char *)"-i", tmp_in, (char *)"-frames:v", (char *)"1",
        (char *)"-vf", (char *)"scale=128:128:force_original_aspect_ratio=decrease",
        (char *)"-f", (char *)"image2", (char *)"-c:v", (char *)"png", tmp_out, NULL,
    };
    Gui2LinuxChildOpts opts = {
        .timeout_ms = MEDIA_ART_CONV_MS,
        .merge_stderr = false,
        .drain_to_eof = true,
        .scrub_env = true,
    };
    char sink[64];
    int code = 127;
    (void)gui2_linux_run_child(has_gdk ? gdk_argv : ff_argv, &opts, sink, sizeof(sink), &code);

    bool ok = false;
    if (code == 0) {
        size_t raw_len = 0u;
        uint8_t *raw = media_art_read_regular_file(tmp_out, &raw_len);
        if (raw) {
            ok = sb_linux_image_encode_png(raw, raw_len, MEDIA_ART_MAX_PX, MEDIA_ART_MAX_PX,
                                           png_out, png_len_out);
            free(raw);
        }
    }
    (void)unlink(tmp_in);
    (void)unlink(tmp_out);
    return ok;
}

static inline bool media_art_save_png(
    const uint8_t *data, size_t len, const char *art_dir, const char *dest
) {
    uint8_t *png = NULL;
    size_t png_len = 0u;
    bool ok = false;
    if (media_art_is_png(data, len)) {
        ok = sb_linux_image_encode_png(data, len, MEDIA_ART_MAX_PX, MEDIA_ART_MAX_PX, &png, &png_len);
    } else {
        const char *ext = media_art_raster_ext(data, len);
        if (ext) ok = media_art_transcode_external(data, len, ext, art_dir, &png, &png_len);
    }
    if (ok && png && png_len > 0u) {
        ok = gui2_linux_write_private_bytes(dest, png, png_len);
    } else {
        ok = false;
    }
    free(png);
    return ok;
}

// Resolve mpris:artUrl into out (a cached PNG path under art_dir), or leave out empty on failure.
static inline void media_art_resolve(const char *art_url, const char *art_dir, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (!art_url || !art_url[0] || !art_dir || art_dir[0] != '/') return;
    if (strlen(art_url) >= MEDIA_ART_URL_MAX || media_art_has_ctrl(art_url) || media_art_has_ctrl(art_dir)) {
        return;
    }

    char dest[MEDIA_ART_PATH_MAX];
    if (strncasecmp(art_url, "file://", 7u) == 0) {
        char local[MEDIA_ART_PATH_MAX];
        if (!media_art_decode_file_url(art_url, local, sizeof(local))) return;
        size_t len = 0u;
        uint8_t *data = media_art_read_regular_file(local, &len);
        if (!data) return;
        uint64_t h = os_lin_fnv1a_bytes(data, len);
        bool ok = media_art_cache_path(art_dir, h, dest, sizeof(dest)) &&
                  (media_art_cache_hit(dest) || media_art_save_png(data, len, art_dir, dest));
        free(data);
        if (ok && strlen(dest) < cap) snprintf(out, cap, "%s", dest);
        return;
    }

    if (strncmp(art_url, "https://", 8u) == 0) {
        uint64_t h = os_lin_fnv1a_bytes((const uint8_t *)art_url, strlen(art_url));
        if (!media_art_cache_path(art_dir, h, dest, sizeof(dest))) return;
        if (media_art_cache_hit(dest)) {
            if (strlen(dest) < cap) snprintf(out, cap, "%s", dest);
            return;
        }
        size_t len = 0u;
        uint8_t *data = media_art_fetch_https(art_url, &len);
        if (!data) return;
        bool ok = media_art_save_png(data, len, art_dir, dest);
        free(data);
        if (ok && strlen(dest) < cap) snprintf(out, cap, "%s", dest);
    }
}
