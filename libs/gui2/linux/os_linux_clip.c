// Linux clipboard polling, write (text/PNG/file URI), paste-back, and password-manager guards.
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_clip_secret.h"
#include "os_linux_clip_file.h"
#include "os_linux_clip_watch.h"
#include "os_linux_paste.h"
#include "wl_clip_offer.h"
#include "clip_blob_mem.h"

// ============================================================================
// Clipboard (wl-clipboard -> xclip -> xsel) + PNG image clipboard + auto paste-back
// Bounded direct fork+execvp (zero popen / zero /bin/sh, single --list-types pass per poll tick)
// ============================================================================
typedef enum {
    CLIP_BACKEND_NONE  = 0,
    CLIP_BACKEND_WL    = 1,
    CLIP_BACKEND_XCLIP = 2,
    CLIP_BACKEND_XSEL  = 3,
} ClipBackend;

static ClipBackend pick_clip_read_backend(void) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    if (wl && wl[0] && os_lin_has_cmd("wl-paste")) return CLIP_BACKEND_WL;
    if (x11 && x11[0] && os_lin_has_cmd("xclip")) return CLIP_BACKEND_XCLIP;
    // xsel cannot query X11 TARGETS (-t is a timeout in ms), so it cannot check password-manager
    // concealed markers; keep xsel for writes only and fail closed for reads/polling.
    return CLIP_BACKEND_NONE;
}

static ClipBackend pick_clip_write_backend(void) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    if (wl && wl[0] && os_lin_has_cmd("wl-copy")) return CLIP_BACKEND_WL;
    if (x11 && x11[0] && os_lin_has_cmd("xclip")) return CLIP_BACKEND_XCLIP;
    if (x11 && x11[0] && os_lin_has_cmd("xsel")) return CLIP_BACKEND_XSEL;
    return CLIP_BACKEND_NONE;
}

static ClipTypesSnap g_clip_snap = { 0 };

static ClipTypesSnap linux_clipboard_inspect(ClipBackend be) {
    uint64_t now = os_lin_mono_ns();
    if (g_clip_snap.until_ns > now) return g_clip_snap;

    ClipTypesSnap snap = { 0 };
    char *argv_wl[] = { (char *)"wl-paste", (char *)"--list-types", NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-o", (char *)"-selection", (char *)"clipboard", (char *)"-t", (char *)"TARGETS", NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : (be == CLIP_BACKEND_XCLIP ? argv_xc : NULL);
    if (!argv) return snap;

    char lbuf[4096];
    Gui2LinuxChildOpts opts = { .timeout_ms = 150, .merge_stderr = false, .drain_to_eof = false };
    int code = 127;
    size_t ln = gui2_linux_run_child((char *const *)argv, &opts, lbuf, sizeof(lbuf), &code);
    if (code == 124) {
        // Back off for 1s after a hung clipboard owner so poll_clipboard + poll_image never double-stall.
        snap.until_ns = now + 1000000000uLL;
        g_clip_snap = snap;
        return snap;
    }
    // Fail closed when TARGETS fills lbuf so a trailing concealment marker is never missed.
    if (ln == 0 || code != 0 || ln + 1u >= sizeof(lbuf)) {
        // wl-paste and xclip exit 0/1 with empty stdout when nothing is copied.
        if (ln == 0 && (code == 0 || code == 1)) snap.empty = true;
        snap.until_ns = now + 120000000uLL;
        g_clip_snap = snap;
        return snap;
    }

    clip_parse_types(lbuf, &snap);
    snap.until_ns = now + 120000000uLL;
    g_clip_snap = snap;
    return snap;
}

static bool linux_write_clipboard_argv(char *const argv[], const uint8_t *data, size_t len,
                                       int timeout_ms, pid_t *out_pid) {
    g_clip_snap.until_ns = 0;
    return os_lin_write_clip_argv(argv, data, len, timeout_ms, 0uLL, out_pid);
}

// Convert ISO-8859-1 (ICCCM X11 STRING) bytes to UTF-8 into dst[0..max_out], never splitting a
// 2-byte sequence. Sets *out_truncated when any input byte does not fit in max_out.
static size_t clip_latin1_to_utf8(const uint8_t *src, size_t src_len,
                                  uint8_t *dst, size_t max_out, bool *out_truncated) {
    size_t o = 0;
    bool trunc = false;
    for (size_t i = 0; i < src_len; i++) {
        uint8_t b = src[i];
        if (b < 0x80u) {
            if (o >= max_out) { trunc = true; break; }
            dst[o++] = b;
        } else {
            if (max_out - o < 2u) { trunc = true; break; }
            dst[o++] = (uint8_t)(0xC0u | (b >> 6));
            dst[o++] = (uint8_t)(0x80u | (b & 0x3Fu));
        }
    }
    if (out_truncated) *out_truncated = trunc;
    return o;
}

// Read up to cap - 1 UTF-8 bytes (always NUL-terminated). Reads into a cap + 1 scratch buffer
// (one sentinel byte past cap - 1 plus NUL) so exact-fit clips are distinguished from truncation.
static uint64_t linux_read_clipboard_text(uint8_t *buf, uint64_t cap,
                                          bool *out_empty_ok, bool *out_truncated) {
    if (out_empty_ok) *out_empty_ok = false;
    if (out_truncated) *out_truncated = false;
    if (!buf || cap < 2u || cap > (uint64_t)(SIZE_MAX - 1u)) return 0;
    ClipBackend be = pick_clip_read_backend();
    if (be == CLIP_BACKEND_NONE) return 0;
    ClipTypesSnap snap = linux_clipboard_inspect(be);
    if (!snap.valid || snap.concealed || !snap.has_text || !snap.text_type[0]) return 0;

    char *argv_wl[] = { (char *)"wl-paste", (char *)"--no-newline", (char *)"--type", snap.text_type, NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-o", (char *)"-selection", (char *)"clipboard", (char *)"-t", snap.text_type, NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : argv_xc;

    size_t max_out = (size_t)cap - 1u;
    size_t raw_cap = (size_t)cap + 1u;
    uint8_t *raw = (uint8_t *)malloc(raw_cap);
    if (!raw) return 0;

    Gui2LinuxChildOpts opts = { .timeout_ms = 150, .merge_stderr = false, .drain_to_eof = false };
    int code = 127;
    size_t got = gui2_linux_run_child((char *const *)argv, &opts, (char *)raw, raw_cap, &code);
    if (code == 124 || (code != 0 && got + 1u < raw_cap)) {
        if (got > 0) explicit_bzero(raw, got);
        free(raw);
        return 0;
    }
    // TOCTOU guard: a password manager may have republished a concealed clip inside the 120 ms
    // inspect window. Re-read TARGETS now and discard the bytes rather than record a secret.
    g_clip_snap.until_ns = 0;
    ClipTypesSnap after = linux_clipboard_inspect(be);
    if (!after.valid || after.concealed) {
        if (got > 0) explicit_bzero(raw, got);
        free(raw);
        return 0;
    }

    bool raw_trunc = (got > max_out);
    bool truncated = raw_trunc;
    size_t n = 0;
    if (strcmp(snap.text_type, "STRING") == 0) {
        bool conv_trunc = false;
        n = clip_latin1_to_utf8(raw, got, buf, max_out, &conv_trunc);
        truncated = raw_trunc || conv_trunc;
    } else {
        n = gui2_linux_utf8_floor(raw, got, max_out);
        if (n > 0) memcpy(buf, raw, n);
        truncated = raw_trunc || (n < got);
    }
    buf[n] = '\0';
    if (got > 0) explicit_bzero(raw, got);
    free(raw);
    if (out_truncated) *out_truncated = truncated;
    if (got == 0 && code == 0 && out_empty_ok) *out_empty_ok = true;
    return (uint64_t)n;
}

// Matches CLIP_POLL_CAP in src/clipboard/clipboard.blood (262144 + 4 UTF-8 + 1 NUL).
#define OS_LIN_CLIP_POLL_CAP        262149u
// Matches macOS CLIP_IMG_MAX_COMPRESSED_BYTES and the write-side PNG limit.
#define OS_LIN_CLIP_IMG_MAX_BYTES   (16u * 1024u * 1024u)
#define OS_LIN_CLIP_IMG_TIMEOUT_MS  1500
#define OS_LIN_CLIP_IMG_BACKOFF_NS  2000000000uLL
#define OS_LIN_CLIP_SELF_ECHO_NS    2000000000uLL

static uint64_t g_last_clip_hash         = 0;
static bool     g_last_clip_oversize     = false;
static uint64_t g_last_img_hash          = 0;
static OsLinClipGenGate g_clip_gate      = { 0 };
static uint64_t g_self_text_hash         = 0;
static uint64_t g_self_img_hash          = 0;
static uint64_t g_self_write_until_ns    = 0;
static uint64_t g_img_backoff_until_ns   = 0;
static bool     g_img_oversize_logged    = false;

static bool linux_clip_begin_poll(ClipBackend be, bool is_img, uint64_t *out_gen) {
    bool changed = false;
    bool skip = os_lin_clip_gate_begin(&g_clip_gate, be == CLIP_BACKEND_WL, be == CLIP_BACKEND_XCLIP,
                                       is_img, &changed, out_gen);
    if (changed) {
        g_clip_snap.until_ns = 0;
        g_last_clip_hash = g_last_img_hash = g_img_backoff_until_ns = 0;
        g_last_clip_oversize = false;
        g_img_oversize_logged = false;
    }
    return skip;
}
static char     g_clip_src_id[128]       = { 0 };
static char     g_clip_src_name[128]     = { 0 };

static void linux_capture_clip_source(uint64_t host) {
    g_clip_src_id[0] = '\0';
    g_clip_src_name[0] = '\0';
    if (gui2_linux_shell_is_headless(host)) return;
    (void)os_lin_active_app(g_clip_src_id, sizeof(g_clip_src_id),
                            g_clip_src_name, sizeof(g_clip_src_name));
}

// Allocate max + 2 bytes (one sentinel byte past max plus NUL) so an exact 16 MiB PNG hits EOF
// cleanly while anything larger unambiguously triggers `n > OS_LIN_CLIP_IMG_MAX_BYTES`.
static uint8_t *linux_read_clipboard_png(ClipBackend be, const char *mime, size_t *out_len, bool *out_oversize, bool *out_timeout) {
    if (out_len) *out_len = 0;
    if (out_oversize) *out_oversize = false;
    if (out_timeout) *out_timeout = false;
    char *req_mime = (char *)((mime && mime[0]) ? mime : "image/png");
    char *argv_wl[] = { (char *)"wl-paste", (char *)"--type", req_mime, NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-o", (char *)"-selection", (char *)"clipboard", (char *)"-t", req_mime, NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : argv_xc;
    const size_t cap = OS_LIN_CLIP_IMG_MAX_BYTES + 2u;
    uint8_t *img = (uint8_t *)malloc(cap);
    if (!img) return NULL;
    Gui2LinuxChildOpts opts = { .timeout_ms = OS_LIN_CLIP_IMG_TIMEOUT_MS, .merge_stderr = false, .drain_to_eof = false };
    int code = 127;
    size_t n = gui2_linux_run_child(argv, &opts, (char *)img, cap, &code);
    if (n > OS_LIN_CLIP_IMG_MAX_BYTES) {
        if (out_oversize) *out_oversize = true;
        free(img);
        return NULL;
    }
    if (code == 124) {
        if (out_timeout) *out_timeout = true;
        free(img);
        return NULL;
    }
    if (code != 0 || n < 24u || img[0] != 0x89u || img[1] != 'P' || img[2] != 'N' || img[3] != 'G') {
        free(img);
        return NULL;
    }
    if (out_len) *out_len = n;
    return img;
}

static bool linux_write_clipboard_text(const uint8_t *text, uint64_t text_len, pid_t *out_pid) {
    if (out_pid) *out_pid = -1;
    ClipBackend be = pick_clip_write_backend();
    if (be == CLIP_BACKEND_NONE) return false;
    // Pass an explicit UTF-8 text MIME type so wl-copy skips spawning xdg-mime (~220ms) while
    // still advertising text/plain, TEXT, STRING, and UTF8_STRING.
    char *argv_wl[] = { (char *)"wl-copy", (char *)"--type", (char *)"text/plain;charset=utf-8", NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-i", (char *)"-selection", (char *)"clipboard", NULL };
    char *argv_xs[] = { (char *)"xsel", (char *)"-ib", NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : (be == CLIP_BACKEND_XCLIP ? argv_xc : argv_xs);
    bool ok = linux_write_clipboard_argv((char *const *)argv, text, (size_t)text_len, 250, out_pid);
    if (ok) {
        g_img_backoff_until_ns = 0;
        g_img_oversize_logged = false;
        g_last_img_hash = 0;
        g_self_img_hash = 0;
        g_last_clip_oversize = false;
        g_last_clip_hash = (text && text_len > 0) ? os_lin_fnv1a_bytes(text, (size_t)text_len) : 0;
        g_self_text_hash = g_last_clip_hash;
        g_self_write_until_ns = g_last_clip_hash ? (os_lin_mono_ns() + OS_LIN_CLIP_SELF_ECHO_NS) : 0;
    }
    return ok;
}

uint64_t switchblade_mac_write_clipboard(uint64_t host, const uint8_t *text, uint64_t text_len) {
    (void)host;
    return linux_write_clipboard_text(text, text_len, NULL) ? 1u : 0u;
}

static uint64_t linux_finish_polled_png(uint64_t host, uint8_t *img, size_t n,
                                        const uint8_t *d, uint64_t dl, uint8_t *o, uint64_t oc) {
    uint64_t h = os_lin_fnv1a_bytes(img, n);
    if (h == g_last_img_hash) { free(img); return 0; }
    if (g_self_img_hash != 0 && h == g_self_img_hash && os_lin_mono_ns() <= g_self_write_until_ns) {
        g_self_img_hash = 0;
        g_last_img_hash = h;
        free(img);
        return 0;
    }
    g_last_img_hash = h;

    char dir[512]; os_lin_cstr_from_slice(dir, sizeof(dir), d, dl);
    char out_path[768];
    snprintf(out_path, sizeof(out_path), "%s/clip-%016llx.png", dir, (unsigned long long)h);
    size_t out_plen = strlen(out_path);
    bool saved = (sb_clip_blob_capture_enabled() && sb_clip_blob_is_clip_image_path(out_path, out_plen))
        ? sb_clip_blob_put(out_path, out_plen, img, n)
        : gui2_linux_write_private_bytes(out_path, img, n);
    if (!saved) {
        free(img);
        return 0;
    }
    uint32_t pw = ((uint32_t)img[16] << 24) | ((uint32_t)img[17] << 16) | ((uint32_t)img[18] << 8) | img[19];
    uint32_t ph = ((uint32_t)img[20] << 24) | ((uint32_t)img[21] << 16) | ((uint32_t)img[22] << 8) | img[23];
    free(img);
    linux_capture_clip_source(host);
    int w = snprintf((char *)o, (size_t)oc, "%s\t%u\t%u\t%zu", out_path, pw, ph, n);
    return (w > 0 && (uint64_t)w < oc) ? (uint64_t)w : 0;
}

#define SB_WL_CLIP_OFFER_POLL
#include "wl_clip_offer.h"
#include "wl_clip_offer_read.h"

uint64_t switchblade_mac_read_clipboard(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap < 2u) return 0;
    ClipBackend be = pick_clip_read_backend();
    uint64_t n = 0;
    if (be != CLIP_BACKEND_WL && linux_clip_offer_active(true) &&
        linux_clip_offer_read_explicit_text(buf, cap, &n)) {
        return n;
    }
    return linux_read_clipboard_text(buf, cap, NULL, NULL);
}

uint64_t switchblade_mac_read_clipboard_for_paste(uint64_t host, uint8_t *buf, uint64_t cap) {
    return switchblade_mac_read_clipboard(host, buf, cap);
}

uint64_t switchblade_mac_clipboard_sync(uint64_t host) {
    (void)host;
    ClipBackend be = pick_clip_read_backend();
    g_last_clip_hash = 0;
    g_last_clip_oversize = false;
    g_last_img_hash = 0;
    g_self_text_hash = 0;
    g_self_img_hash = 0;
    g_self_write_until_ns = 0;
    bool exact = false;
    uint64_t gen = os_lin_clip_selection_gen(be == CLIP_BACKEND_WL, be == CLIP_BACKEND_XCLIP, &exact);
    g_clip_gate = (OsLinClipGenGate){ .last_gen = gen };
    g_wl_offer_gate = (OsLinClipGenGate){ 0 };
    g_wl_offer_backoff_until_ns = 0;
    if (linux_clip_offer_active(be != CLIP_BACKEND_WL)) {
        g_clip_snap = (ClipTypesSnap){ 0 };
        // Seed from the active offer when focused; when hidden (gen == 0), return without
        // spawning wl-paste so startup never maps a transient surface or flickers the dock.
        (void)linux_clip_sync_from_offer();
        return 1;
    }
    if (be == CLIP_BACKEND_WL && os_lin_clip_wl_lacks_data_control() &&
        !os_lin_clip_wl_paste_poll_forced()) {
        g_clip_snap = (ClipTypesSnap){ 0 };
        return 1;
    }
    // Match CLIP_POLL_CAP so paused or startup clips up to the poll limit hash identically to poll.
    const size_t sync_cap = OS_LIN_CLIP_POLL_CAP;
    uint8_t *tmp = (uint8_t *)malloc(sync_cap);
    if (tmp) {
        bool truncated = false;
        uint64_t n = linux_read_clipboard_text(tmp, sync_cap, NULL, &truncated);
        if (truncated) g_last_clip_oversize = true;
        else if (n > 0) g_last_clip_hash = os_lin_fnv1a_bytes(tmp, (size_t)n);
        explicit_bzero(tmp, sync_cap);
        free(tmp);
    }
    // Also seed g_last_img_hash so an existing PNG on the clipboard is skipped on startup.
    if (!g_last_clip_oversize && (be == CLIP_BACKEND_WL || be == CLIP_BACKEND_XCLIP)) {
        ClipTypesSnap snap = linux_clipboard_inspect(be);
        if (snap.valid && !snap.concealed && snap.has_png) {
            size_t n = 0;
            uint8_t *img = linux_read_clipboard_png(be, snap.png_type, &n, NULL, NULL);
            if (img) { g_last_img_hash = os_lin_fnv1a_bytes(img, n); free(img); }
        }
    }
    if (exact && gen != 0) os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
    return 1;
}

uint64_t switchblade_mac_clipboard_poll(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    ClipBackend be = pick_clip_read_backend();
    uint64_t gen = 0;
    if (be != CLIP_BACKEND_WL && linux_clip_offer_active(true)) {
        return linux_clip_poll_offer_text(host, buf, cap);
    }
    if (be == CLIP_BACKEND_NONE) return 0;
    if (linux_clip_begin_poll(be, false, &gen)) {
        return linux_clip_offer_active(false) ? linux_clip_poll_offer_text(host, buf, cap) : 0;
    }
    ClipTypesSnap snap = linux_clipboard_inspect(be);
    if (snap.empty || (snap.valid && snap.concealed)) {
        g_last_clip_hash = g_last_img_hash = 0;
        g_last_clip_oversize = false;
        os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
        return 0;
    }
    if (!snap.valid) return 0;
    if (!snap.has_text) {
        g_last_clip_hash = 0;
        g_last_clip_oversize = false;
        os_lin_clip_gate_done(&g_clip_gate, gen, true, !snap.has_png);
        return 0;
    }
    if (!snap.has_png) { g_last_img_hash = 0; os_lin_clip_gate_done(&g_clip_gate, gen, false, true); }
    bool empty_ok = false, truncated = false;
    uint64_t n = linux_read_clipboard_text(buf, cap, &empty_ok, &truncated);
    if (truncated) {
        // Never emit a truncated prefix as a complete clip; clear the hash so a later exact-cap
        // copy still records, and suppress the paired image fallback for this selection.
        buf[0] = '\0';
        g_last_clip_hash = 0;
        g_last_img_hash = 0;
        g_last_clip_oversize = true;
        os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
        return 0;
    }
    if (n == 0) {
        if (empty_ok) {
            g_last_clip_hash = 0;
            g_last_clip_oversize = false;
            os_lin_clip_gate_done(&g_clip_gate, gen, true, false);
        } else if (g_clip_snap.valid && g_clip_snap.concealed) {
            os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
        } else {
            g_clip_snap = (ClipTypesSnap){ .until_ns = os_lin_mono_ns() + 1000000000uLL };
        }
        return 0;
    }
    g_last_clip_oversize = false;
    os_lin_clip_gate_done(&g_clip_gate, gen, true, false);
    uint64_t h = os_lin_fnv1a_bytes(buf, (size_t)n);
    if (h == g_last_clip_hash) return 0;
    if (g_self_text_hash != 0 && h == g_self_text_hash && os_lin_mono_ns() <= g_self_write_until_ns) {
        g_self_text_hash = 0; g_last_clip_hash = h; return 0;
    }
    g_last_clip_hash = h;
    linux_capture_clip_source(host);
    return n;
}

uint64_t switchblade_mac_read_clipboard_image(uint64_t host, const uint8_t *d, uint64_t dl, uint8_t *o, uint64_t oc) {
    if (!d || dl == 0 || !o || oc == 0 || gui2_linux_shell_is_headless(host)) return 0;
    ClipBackend be = pick_clip_read_backend();
    size_t n = 0;
    bool oversize = false, timed_out = false;
    uint8_t *img = NULL;
    bool via_offer = (be != CLIP_BACKEND_WL && linux_clip_offer_active(true) &&
                      linux_clip_offer_read_explicit_png(&img, &n, &oversize, &timed_out));
    if (!via_offer) {
        if (be != CLIP_BACKEND_WL && be != CLIP_BACKEND_XCLIP) return 0;
        g_clip_snap.until_ns = 0;
        ClipTypesSnap snap = linux_clipboard_inspect(be);
        if (!snap.valid || snap.empty || snap.concealed || !snap.has_png) return 0;
        img = linux_read_clipboard_png(be, snap.png_type, &n, &oversize, &timed_out);
    }
    if (oversize) {
        static const char kTag[] = "!too_large";
        size_t tlen = sizeof(kTag) - 1u;
        if (oc <= tlen) return 0;
        memcpy(o, kTag, tlen);
        return (uint64_t)tlen;
    }
    if (timed_out || !img) return 0;
    if (!via_offer) {
        g_clip_snap.until_ns = 0;
        ClipTypesSnap after = linux_clipboard_inspect(be);
        if (!after.valid || after.concealed) { free(img); return 0; }
    }
    static uint64_t s_paste_seq = 1uLL;
    uint64_t seq = s_paste_seq++;
    char dir[512]; os_lin_cstr_from_slice(dir, sizeof(dir), d, dl);
    char out_path[768];
    int pw = snprintf(out_path, sizeof(out_path), "%s/paste-%llu.png", dir, (unsigned long long)seq);
    if (pw <= 0 || (size_t)pw >= sizeof(out_path) || (uint64_t)pw >= oc || !gui2_linux_write_private_bytes(out_path, img, n)) {
        free(img);
        return 0;
    }
    free(img);
    memcpy(o, out_path, (size_t)pw);
    return (uint64_t)pw;
}

uint64_t switchblade_mac_drop_read(uint64_t host, uint8_t *out_buf, uint64_t out_cap) {
    (void)host; (void)out_buf; (void)out_cap;
    return 0;
}

uint64_t switchblade_mac_clipboard_poll_image(uint64_t host, const uint8_t *d, uint64_t dl, uint8_t *o, uint64_t oc) {
    if (!d || dl == 0 || !o || oc == 0) return 0;
    ClipBackend be = pick_clip_read_backend();
    uint64_t gen = 0;
    if (be != CLIP_BACKEND_WL && linux_clip_offer_active(true)) {
        return linux_clip_poll_offer_image(host, d, dl, o, oc);
    }
    if (be != CLIP_BACKEND_WL && be != CLIP_BACKEND_XCLIP) return 0;
    if (linux_clip_begin_poll(be, true, &gen)) {
        return linux_clip_offer_active(false) ? linux_clip_poll_offer_image(host, d, dl, o, oc) : 0;
    }
    ClipTypesSnap snap = linux_clipboard_inspect(be);
    if (snap.empty || (snap.valid && snap.concealed)) {
        g_last_clip_hash = g_last_img_hash = 0;
        g_last_clip_oversize = false;
        os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
        return 0;
    }
    if (!snap.valid || !snap.has_png) {
        if (snap.valid) {
            g_last_img_hash = g_img_backoff_until_ns = 0; g_img_oversize_logged = false;
            os_lin_clip_gate_done(&g_clip_gate, gen, !snap.has_text, true);
        }
        return 0;
    }
    if (!snap.has_text) { g_last_clip_hash = 0; g_last_clip_oversize = false; }
    else if (g_last_clip_hash != 0 || g_last_clip_oversize) { os_lin_clip_gate_done(&g_clip_gate, gen, false, true); return 0; }
    if (g_img_backoff_until_ns > os_lin_mono_ns()) return 0;

    size_t n = 0;
    bool oversize = false, timed_out = false;
    uint8_t *img = linux_read_clipboard_png(be, snap.png_type, &n, &oversize, &timed_out);
    if (oversize) {
        g_last_img_hash = 0;
        g_img_backoff_until_ns = os_lin_mono_ns() + OS_LIN_CLIP_IMG_BACKOFF_NS;
        os_lin_clip_gate_done(&g_clip_gate, gen, false, true);
        if (!g_img_oversize_logged || os_lin_debug_on()) {
            g_img_oversize_logged = true;
            fprintf(stderr, "switchblade: skipping clipboard image larger than %u MiB\n",
                    (unsigned)(OS_LIN_CLIP_IMG_MAX_BYTES / (1024u * 1024u)));
        }
        return 0;
    }
    if (timed_out) { g_clip_snap = (ClipTypesSnap){ .until_ns = os_lin_mono_ns() + 1000000000uLL }; return 0; }
    if (!img) return 0;
    g_img_oversize_logged = false;

    g_clip_snap.until_ns = 0;
    ClipTypesSnap after = linux_clipboard_inspect(be);
    if (!after.valid || after.concealed) {
        if (after.valid) os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
        free(img); return 0;
    }
    os_lin_clip_gate_done(&g_clip_gate, gen, false, true);
    return linux_finish_polled_png(host, img, n, d, dl, o, oc);
}

uint64_t switchblade_mac_clipboard_source(uint64_t host, uint8_t *o, uint64_t oc) {
    if (!o || oc == 0 || gui2_linux_shell_is_headless(host)) return 0;
    if (g_clip_src_id[0] == '\0' && g_clip_src_name[0] == '\0') return 0;
    int w = snprintf((char *)o, (size_t)oc, "%s\t%s", g_clip_src_id, g_clip_src_name);
    if (w <= 0) return 0;
    size_t n = (uint64_t)w < oc ? (size_t)w : (size_t)(oc - 1u);
    return (uint64_t)gui2_linux_utf8_floor(o, n, (size_t)oc);
}

static uint64_t linux_write_clipboard_image(const uint8_t *p, uint64_t pl, pid_t *out_pid) {
    if (out_pid) *out_pid = -1;
    ClipBackend be = pick_clip_write_backend();
    if (be != CLIP_BACKEND_WL && be != CLIP_BACKEND_XCLIP) return 0;
    char path[1024]; os_lin_cstr_from_slice(path, sizeof(path), p, pl);
    size_t got = 0;
    uint8_t *buf = sb_clip_blob_copy(path, strlen(path), &got);
    if (!buf) {
        int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return 0;
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
            (uint64_t)st.st_size > OS_LIN_CLIP_IMG_MAX_BYTES) {
            close(fd);
            return 0;
        }
        size_t want = (size_t)st.st_size;
        buf = (uint8_t *)malloc(want);
        if (!buf) { close(fd); return 0; }
        while (got < want) {
            ssize_t r = read(fd, buf + got, want - got);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0) break;
            got += (size_t)r;
        }
        close(fd);
        if (got != want) { free(buf); return 0; }
    }
    char *argv_wl[] = { (char *)"wl-copy", (char *)"--type", (char *)"image/png", NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-i", (char *)"-selection", (char *)"clipboard", (char *)"-t", (char *)"image/png", NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : argv_xc;
    bool ok = linux_write_clipboard_argv((char *const *)argv, buf, got, 1000, out_pid);
    if (ok) {
        g_img_backoff_until_ns = 0;
        g_img_oversize_logged = false;
        g_last_clip_hash = 0;
        g_self_text_hash = 0;
        g_last_img_hash = os_lin_fnv1a_bytes(buf, got);
        g_self_img_hash = g_last_img_hash;
        g_self_write_until_ns = os_lin_mono_ns() + OS_LIN_CLIP_SELF_ECHO_NS;
    }
    free(buf);
    return ok ? 1u : 0u;
}

uint64_t switchblade_mac_write_clipboard_image(uint64_t host, const uint8_t *p, uint64_t pl) {
    (void)host;
    return linux_write_clipboard_image(p, pl, NULL);
}

static uint64_t linux_write_clipboard_file(const uint8_t *p, uint64_t pl, pid_t *out_pid) {
    if (out_pid) *out_pid = -1;
    if (!p || pl == 0 || pl >= 2048u) return 0;
    ClipBackend be = pick_clip_write_backend();
    const char *x11 = getenv("DISPLAY");
    bool can_x11 = (be != CLIP_BACKEND_WL && x11 && x11[0]);
    if (be != CLIP_BACKEND_WL && !can_x11) return 0;
    char raw_path[2048];
    os_lin_cstr_from_slice(raw_path, sizeof(raw_path), p, pl);
    if (raw_path[0] == '\0') return 0;
    struct stat st;
    if (stat(raw_path, &st) != 0) return 0;
    char abs_buf[PATH_MAX];
    const char *src_path = raw_path;
    if (raw_path[0] != '/') {
        if (!realpath(raw_path, abs_buf)) return 0;
        src_path = abs_buf;
    }

    char uri[OS_LIN_FILE_URI_CAP];
    char copied[OS_LIN_FILE_COPIED_CAP];
    size_t ulen = 0u, clen = 0u;
    if (!os_lin_build_file_clip_payloads(src_path, uri, sizeof(uri), &ulen,
                                         copied, sizeof(copied), &clen)) {
        return 0;
    }

    bool ok = false;
    if (be == CLIP_BACKEND_WL) {
        char *argv_wl[] = { (char *)"wl-copy", (char *)"--type", (char *)"text/uri-list", NULL };
        ok = linux_write_clipboard_argv(argv_wl, (const uint8_t *)uri, ulen, 250, out_pid);
    } else {
        // Serve text/uri-list plus GNOME/Nemo and MATE/Caja copied-files targets via libxcb.
        ok = os_lin_x11_set_file(uri, ulen, copied, clen);
        if (!ok && be == CLIP_BACKEND_XCLIP) {
            char *argv_xc[] = { (char *)"xclip", (char *)"-selection", (char *)"clipboard",
                                (char *)"-t", (char *)"text/uri-list", (char *)"-i", NULL };
            ok = linux_write_clipboard_argv(argv_xc, (const uint8_t *)uri, ulen, 250, out_pid);
        }
    }
    if (ok) { g_clip_snap.until_ns = 0; g_last_clip_hash = 0; g_last_img_hash = 0; }
    return ok ? 1u : 0u;
}

uint64_t switchblade_mac_write_clipboard_file(uint64_t host, const uint8_t *p, uint64_t pl) {
    (void)host;
    return linux_write_clipboard_file(p, pl, NULL);
}

uint64_t switchblade_mac_ax_paste_back(uint64_t h, const uint8_t *b, uint64_t l, uint64_t cursor_back) {
    if (h == 0uLL || gui2_linux_shell_is_headless(h)) return 0;
    PasteTool tool = pick_paste_tool();
    if (tool == PASTE_TOOL_NONE) return 0;
    pid_t writer_pid = -1;
    if (!linux_write_clipboard_text(b, l, &writer_pid)) return 0;
    return spawn_delayed_paste(h, tool, cursor_back, writer_pid, b, (size_t)l);
}

static bool linux_write_clipboard_secret(const uint8_t *text, uint64_t text_len, pid_t *out_pid) {
    if (out_pid) *out_pid = -1;
    if (!text || text_len == 0) return false;
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    bool ok = false;
    if (wl && wl[0]) {
        if (!os_lin_has_cmd("wl-copy") || !os_lin_wl_copy_supports_sensitive()) {
            fprintf(stderr, "switchblade: refusing to copy secret without concealment (requires wl-clipboard 2.3+ with wl-copy --sensitive)\n");
            return false;
        }
        char *argv[] = {
            (char *)"wl-copy", (char *)"--sensitive",
            (char *)"--type", (char *)"text/plain;charset=utf-8", NULL
        };
        ok = linux_write_clipboard_argv(argv, text, (size_t)text_len, 250, out_pid);
    } else if (x11 && x11[0]) {
        // xclip/xsel only advertise a single target; serve CLIPBOARD via libxcb with concealment hints.
        // Ownership is verified synchronously via xcb_get_selection_owner, so out_pid stays -1.
        ok = os_lin_x11_set_secret(text, (size_t)text_len);
    }
    if (ok) {
        g_clip_snap.until_ns = 0;
        g_last_clip_hash = os_lin_fnv1a_bytes(text, (size_t)text_len);
    }
    return ok;
}

uint64_t switchblade_mac_clipboard_set_secret(const uint8_t *text, uint64_t text_len) {
    return linux_write_clipboard_secret(text, text_len, NULL) ? 1u : 0u;
}

uint64_t switchblade_mac_ax_paste_back_image(uint64_t h, const uint8_t *p, uint64_t pl) {
    if (h == 0uLL || gui2_linux_shell_is_headless(h)) return 0;
    PasteTool tool = pick_paste_tool();
    if (tool == PASTE_TOOL_NONE) return 0;
    pid_t writer_pid = -1;
    if (!linux_write_clipboard_image(p, pl, &writer_pid)) return 0;
    return spawn_delayed_image_paste(h, tool, writer_pid);
}

uint64_t switchblade_mac_ax_paste_back_file(uint64_t h, const uint8_t *p, uint64_t pl) {
    if (h == 0uLL || gui2_linux_shell_is_headless(h)) return 0;
    PasteTool tool = pick_paste_tool();
    if (tool == PASTE_TOOL_NONE) return 0;
    pid_t writer_pid = -1;
    if (!linux_write_clipboard_file(p, pl, &writer_pid)) return 0;
    return spawn_delayed_ctrl_v(h, tool, 0uLL, writer_pid);
}

// Rich flavors (#182): Linux keeps plain text only, so nothing is read and writes and pastes carry the text alone.
uint64_t switchblade_mac_clipboard_read_rich(uint64_t h, uint64_t fmt, uint8_t *out, uint64_t cap) {
    (void)h; (void)fmt; (void)out; (void)cap;
    return 0;
}

uint64_t switchblade_mac_write_clipboard_rich(uint64_t h, const uint8_t *t, uint64_t tl, const uint8_t *r, uint64_t rl, const uint8_t *m, uint64_t ml) {
    (void)r; (void)rl; (void)m; (void)ml;
    return switchblade_mac_write_clipboard(h, t, tl);
}

uint64_t switchblade_mac_ax_paste_back_rich(uint64_t h, const uint8_t *t, uint64_t tl, const uint8_t *r, uint64_t rl, const uint8_t *m, uint64_t ml) {
    (void)r; (void)rl; (void)m; (void)ml;
    return switchblade_mac_ax_paste_back(h, t, tl, 0uLL);
}

uint64_t switchblade_mac_ax_paste_back_secret(uint64_t h, const uint8_t *b, uint64_t l) {
    if (h == 0uLL || gui2_linux_shell_is_headless(h)) return 0;
    PasteTool tool = pick_paste_tool();
    pid_t writer_pid = -1;
    if (tool == PASTE_TOOL_NONE || !linux_write_clipboard_secret(b, l, &writer_pid)) return 0;
    return spawn_delayed_ctrl_v(h, tool, 0uLL, writer_pid);
}

uint64_t switchblade_mac_clipboard_watch(uint64_t host, uint64_t enabled) { return os_lin_clip_watch_set(host, enabled != 0u); }
int os_lin_clip_watch_prepare(int *io_timeout_ms) { return os_lin_clip_watch_prepare_for(&g_clip_gate, io_timeout_ms); }
bool os_lin_clip_watch_finish(short revents) { return os_lin_clip_watch_finish_for(&g_clip_gate, revents); }

#include "os_linux_selection.h"
#include "os_linux_ai_pin.h"
