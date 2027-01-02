// Linux Firefox bookmarks reader (runtime-loaded libsqlite3.so.0, read-only snapshot).
#define _POSIX_C_SOURCE 200809L
#include "switchblade_abi.h"
#include "bookmarks_posix.h"

uint64_t switchblade_mac_firefox_bookmarks_read(const uint8_t *db_path, uint64_t db_path_len, uint8_t *buf, uint64_t cap) {
    return sb_bm_read_posix(db_path, db_path_len, buf, cap);
}
