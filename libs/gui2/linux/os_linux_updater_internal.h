// Internal shared declarations for the Linux self-updater (os_linux_updater*.c).
// Cross-TU helpers use the sb_upd_* prefix to avoid collisions across libs/gui2/linux/.
#pragma once

#include "os_linux_internal.h"

#define LINUX_UPD_MANIFEST_MAX (240u * 1024u)
#define LINUX_UPD_ARTIFACT_MAX (256uLL * 1024uLL * 1024uLL)
#define LINUX_UPD_URL_MAX      2048u
#define LINUX_UPD_PATH_MAX     4096u
#define LINUX_UPD_Q_CAP        32

typedef struct {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t  buffer[64];
    size_t   buflen;
} LinuxSha256Ctx;

// os_linux_updater_verify.c
void sb_upd_sha256_init(LinuxSha256Ctx *ctx);
void sb_upd_sha256_update(LinuxSha256Ctx *ctx, const uint8_t *data, size_t len);
void sb_upd_sha256_final_hex(LinuxSha256Ctx *ctx, char out_hex[65]);
bool sb_upd_sha256_file(const char *path, char out_hex[65], uint64_t *size_out);
bool sb_upd_no_crlf(const char *s);
bool sb_upd_url_allowed(const char *url, bool *out_allow_http);
bool sb_upd_is_valid_utf8(const uint8_t *s, size_t n);
bool sb_upd_rm_rf_nofollow(const char *path, int depth);
bool sb_upd_resolve_self_exe(char *out, size_t out_sz);
bool sb_upd_check_exe_replaceable(const char *exe_path, char *err_out, size_t err_sz);
int  sb_upd_run_curl(
    const char *url,
    const char *ua,
    const char *etag,
    bool allow_http,
    int max_time_s,
    uint64_t max_bytes,
    const char *hdr_path,
    const char *body_path,
    char *etag_out,
    size_t etag_sz,
    char *err_out,
    size_t err_sz
);
bool sb_upd_is_elf64_bin(const char *path);
bool sb_upd_scan_unpacked_tree(
    const char *dir, int depth, uint64_t *io_bytes, char *elf_out, size_t elf_sz, int *io_elf_count
);
bool sb_upd_write_hex_marker(const char *path, const char hex[65]);
bool sb_upd_read_hex_marker(const char *path, char out_hex[65]);
