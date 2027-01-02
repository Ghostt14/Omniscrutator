// Explicit unavailable stubs for macOS-only DesktopHost entry points that are capability-gated
// out on Windows (Spotlight screenshot search, Storage scanner, Raycast/Alfred modal import,
// macOS Open-dialog injection, and out-of-process Vision OCR worker).
#include "switchblade_abi.h"

uint64_t switchblade_mac_ocr_worker(const uint8_t *path, uint64_t path_len, uint64_t join_newline) {
    (void)path; (void)path_len; (void)join_newline;
    return 0u;
}

uint64_t switchblade_mac_screenshots_search(uint64_t host, uint64_t seq, const uint8_t *query, uint64_t query_len) {
    (void)host; (void)seq; (void)query; (void)query_len;
    return 0u;
}

uint64_t switchblade_mac_screenshots_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return 0u;
}

int64_t switchblade_mac_pick_import(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return -1;
}

uint64_t switchblade_mac_import_review(uint64_t host, const uint8_t *text, uint64_t len,
                                       uint64_t ready, uint64_t skipped, uint64_t expanding) {
    (void)host; (void)text; (void)len; (void)ready; (void)skipped; (void)expanding;
    return 0u;
}

int64_t switchblade_mac_import_password(uint64_t host, uint64_t retry, uint8_t *buf, uint64_t cap) {
    (void)host; (void)retry; (void)buf; (void)cap;
    return 0;
}

uint64_t switchblade_mac_open_dialog_status(uint64_t host) {
    (void)host;
    return 0u;
}

uint64_t switchblade_mac_open_dialog_use(uint64_t host, uint64_t expected_seq, const uint8_t *path, uint64_t path_len) {
    (void)host; (void)expected_seq; (void)path; (void)path_len;
    return 0u;
}


uint64_t switchblade_mac_read_summon_hotkey(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return 0u;
}

uint64_t switchblade_mac_read_hotkey_trigger(uint64_t host, uint64_t id, uint8_t *buf, uint64_t cap) {
    (void)host; (void)id; (void)buf; (void)cap;
    return 0u;
}

uint64_t switchblade_mac_clipboard_watch(uint64_t host, uint64_t enabled) {
    (void)host; (void)enabled;
    return 0u;
}

uint64_t switchblade_mac_storage_scan(uint64_t host, const uint8_t *path, uint64_t len, uint64_t refresh) {
    (void)host; (void)path; (void)len; (void)refresh;
    return 0u;
}

uint64_t switchblade_mac_storage_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return 0u;
}

uint64_t switchblade_mac_storage_trash(uint64_t host, const uint8_t *bytes, uint64_t len) {
    (void)host; (void)bytes; (void)len;
    return 0u;
}

uint64_t switchblade_mac_screen_capture(uint64_t host, uint64_t mode, const uint8_t *dir, uint64_t dir_len) {
    (void)host; (void)mode; (void)dir; (void)dir_len;
    return 0u;
}

uint64_t switchblade_mac_screen_capture_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return 0u;
}

uint64_t switchblade_mac_translate_available(void) {
    return 0u;
}

uint64_t switchblade_mac_translate_request(
    uint64_t host, uint64_t seq,
    const uint8_t *src, uint64_t src_len,
    const uint8_t *dst, uint64_t dst_len,
    const uint8_t *text, uint64_t text_len) {
    (void)host; (void)seq; (void)src; (void)src_len;
    (void)dst; (void)dst_len; (void)text; (void)text_len;
    return 0u;
}

uint64_t switchblade_mac_translate_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return 0u;
}

uint64_t switchblade_mac_set_floating_timer(
    uint64_t host, uint64_t timer_id, uint64_t state,
    const uint8_t *clock, uint64_t clock_len) {
    (void)host; (void)timer_id; (void)state; (void)clock; (void)clock_len;
    return 0u;
}
