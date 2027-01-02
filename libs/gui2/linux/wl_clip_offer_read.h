// Explicit user-paste reads from the focused wl_data_device selection offer.
// Included only by os_linux_clip.c after SB_WL_CLIP_OFFER_POLL.
// Unlike polling, these never consult or mutate g_wl_offer_gate or dedup hashes so
// repeated Ctrl+V works after Clipboard History has already recorded the same offer.
#pragma once

// Returns true when a focused offer snapshot handled the request (even if empty or concealed,
// in which case *out_n is 0); returns false when no focused offer is active (gen == 0).
static bool linux_clip_offer_read_explicit_text(uint8_t *buf, uint64_t cap, uint64_t *out_n) {
    *out_n = 0;
    OsLinWlOfferSnap osnap = { 0 };
    if (!g_wl_offer_ops || !g_wl_offer_ops->snapshot(g_wl_offer_ctx, &osnap) || osnap.gen == 0) {
        return false;
    }
    if (!osnap.has_offer || osnap.overflow) return true;
    osnap.mimes[sizeof(osnap.mimes) - 1u] = '\0';
    ClipTypesSnap snap = { 0 };
    clip_parse_types(osnap.mimes, &snap);
    if (!snap.valid || snap.concealed || !snap.has_text || !snap.text_type[0]) return true;
    uint64_t n = 0;
    bool trunc = false, changed = false;
    if (linux_clip_offer_read_text(osnap.gen, snap.text_type, buf, cap, &n, &trunc, &changed)) {
        *out_n = n;
    }
    return true;
}

// Same contract as linux_clip_offer_read_explicit_text for PNG image paste.
// linux_clip_offer_read_png re-checks the offer for TOCTOU concealment before returning.
static bool linux_clip_offer_read_explicit_png(
    uint8_t **out_img, size_t *out_len, bool *out_oversize, bool *out_timeout
) {
    *out_img = NULL;
    *out_len = 0;
    *out_oversize = false;
    *out_timeout = false;
    OsLinWlOfferSnap osnap = { 0 };
    if (!g_wl_offer_ops || !g_wl_offer_ops->snapshot(g_wl_offer_ctx, &osnap) || osnap.gen == 0) {
        return false;
    }
    if (!osnap.has_offer || osnap.overflow) return true;
    osnap.mimes[sizeof(osnap.mimes) - 1u] = '\0';
    ClipTypesSnap snap = { 0 };
    clip_parse_types(osnap.mimes, &snap);
    if (!snap.valid || snap.concealed || !snap.has_png) return true;
    bool bad_png = false, changed = false;
    *out_img = linux_clip_offer_read_png(
        osnap.gen, snap.png_type, out_len, out_oversize, out_timeout, &bad_png, &changed);
    return true;
}
