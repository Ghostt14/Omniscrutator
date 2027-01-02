// Private ZIP/Zip64 bounds validator and unpacked-tree verifier for update_mac.m:
// - Pre-extraction central-directory scan enforcing entry count, total unpacked bytes,
//   relative paths without traversal or embedded NULs, and rejecting symlinks/special files.
// - Post-extraction staging-tree walk enforcing total unpacked bytes, rejecting FIFOs/devices/
//   sockets and absolute/dangling symlinks, and keeping internal symlinks inside the .app bundle.
#pragma once
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define UPD_MAX_UNPACKED_BYTES  (256uLL * 1024uLL * 1024uLL)
#define UPD_MAX_ZIP_ENTRIES     65536u

static uint16_t upd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t upd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t upd_le64(const uint8_t *p) {
    return (uint64_t)upd_le32(p) | ((uint64_t)upd_le32(p + 4) << 32);
}

static bool upd_pread_all(int fd, uint8_t *dst, size_t len, uint64_t off) {
    size_t got = 0;
    while (got < len) {
        ssize_t r = pread(fd, dst + got, len - got, (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

// Inspects the ZIP / Zip64 central directory before extraction so oversized uncompressed totals,
// excessive file counts, or traversal paths are rejected before ditto writes anything to disk.
static BOOL upd_verify_zip_bounds(const char *zip_fs, NSString **err_out) {
    if (!zip_fs) { if (err_out) *err_out = @"invalid update archive path"; return NO; }
    int zfd = open(zip_fs, O_RDONLY | O_NOFOLLOW);
    if (zfd < 0) { if (err_out) *err_out = @"could not read update archive"; return NO; }
    struct stat st;
    if (fstat(zfd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 22 || (uint64_t)st.st_size > UPD_MAX_UNPACKED_BYTES) {
        close(zfd);
        if (err_out) *err_out = @"invalid update archive size";
        return NO;
    }
    uint64_t fsz = (uint64_t)st.st_size;
    size_t tail_len = fsz < 65577u ? (size_t)fsz : 65577u;
    uint64_t tail_off = fsz - (uint64_t)tail_len;
    uint8_t *tail = (uint8_t *)malloc(tail_len);
    if (!tail || !upd_pread_all(zfd, tail, tail_len, tail_off)) {
        free(tail);
        close(zfd);
        if (err_out) *err_out = @"could not read update archive directory";
        return NO;
    }
    ssize_t eocd_pos = -1;
    for (ssize_t i = (ssize_t)tail_len - 22; i >= 0; i--) {
        if (upd_le32(tail + i) == 0x06054b50u) {
            uint16_t cmt_len = upd_le16(tail + i + 20);
            if ((size_t)i + 22u + (size_t)cmt_len == tail_len) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos < 0 || upd_le16(tail + eocd_pos + 4) != 0 || upd_le16(tail + eocd_pos + 6) != 0) {
        free(tail);
        close(zfd);
        if (err_out) *err_out = @"malformed update archive directory";
        return NO;
    }
    uint64_t cd_entries = upd_le16(tail + eocd_pos + 10);
    uint64_t cd_size    = upd_le32(tail + eocd_pos + 12);
    uint64_t cd_offset  = upd_le32(tail + eocd_pos + 16);
    if (eocd_pos >= 20 && upd_le32(tail + eocd_pos - 20) == 0x07064b50u) {
        uint64_t z64_off = upd_le64(tail + eocd_pos - 12);
        uint8_t z64[56];
        if (z64_off > fsz || fsz - z64_off < sizeof(z64) || !upd_pread_all(zfd, z64, sizeof(z64), z64_off) ||
            upd_le32(z64) != 0x06064b50u || upd_le32(z64 + 16) != 0 || upd_le32(z64 + 20) != 0) {
            free(tail);
            close(zfd);
            if (err_out) *err_out = @"malformed Zip64 update archive";
            return NO;
        }
        cd_entries = upd_le64(z64 + 32);
        cd_size    = upd_le64(z64 + 40);
        cd_offset  = upd_le64(z64 + 48);
    } else if (cd_entries == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) {
        free(tail);
        close(zfd);
        if (err_out) *err_out = @"incomplete Zip64 update archive";
        return NO;
    }
    free(tail);

    if (cd_entries == 0 || cd_entries > UPD_MAX_ZIP_ENTRIES ||
        cd_size == 0 || cd_size > (16uLL * 1024uLL * 1024uLL) ||
        cd_offset > fsz || cd_size > fsz - cd_offset) {
        close(zfd);
        if (err_out) *err_out = @"update archive directory exceeds bounds";
        return NO;
    }
    uint8_t *cd = (uint8_t *)malloc((size_t)cd_size);
    bool read_ok = cd && upd_pread_all(zfd, cd, (size_t)cd_size, cd_offset);
    close(zfd);
    if (!read_ok) {
        free(cd);
        if (err_out) *err_out = @"could not read update central directory";
        return NO;
    }

    size_t pos = 0;
    uint64_t seen = 0;
    uint64_t total_unpacked = 0;
    while (pos < (size_t)cd_size) {
        if ((size_t)cd_size - pos < 46u || upd_le32(cd + pos) != 0x02014b50u) {
            free(cd);
            if (err_out) *err_out = @"corrupt update archive entry";
            return NO;
        }
        uint64_t uncomp_sz = upd_le32(cd + pos + 24);
        uint16_t name_len  = upd_le16(cd + pos + 28);
        uint16_t extra_len = upd_le16(cd + pos + 30);
        uint16_t cmt_len   = upd_le16(cd + pos + 32);
        size_t rec_len = 46u + (size_t)name_len + (size_t)extra_len + (size_t)cmt_len;
        if (name_len == 0 || rec_len > (size_t)cd_size - pos) {
            free(cd);
            if (err_out) *err_out = @"truncated update archive entry";
            return NO;
        }
        const char *nm = (const char *)(cd + pos + 46u);
        bool bad_path = (nm[0] == '/' || memchr(nm, '\0', name_len) != NULL);
        for (uint16_t i = 0; !bad_path && i + 1u < name_len; i++) {
            if ((i == 0 || nm[i - 1u] == '/') && nm[i] == '.' && nm[i + 1u] == '.' &&
                (i + 2u == name_len || nm[i + 2u] == '/')) {
                bad_path = true;
            }
        }
        if (bad_path) {
            free(cd);
            if (err_out) *err_out = @"update archive contains unsafe path";
            return NO;
        }
        uint16_t ver_made_by = upd_le16(cd + pos + 4u);
        uint8_t host_os = (uint8_t)(ver_made_by >> 8);
        uint32_t ext_attr = upd_le32(cd + pos + 38u);
        mode_t unix_type = (mode_t)((ext_attr >> 16) & S_IFMT);
        if (unix_type == S_IFLNK) {
            free(cd);
            if (err_out) *err_out = @"update archive contains symlink entry";
            return NO;
        }
        if ((host_os == 3u || host_os == 19u) &&
            unix_type != 0 && unix_type != S_IFREG && unix_type != S_IFDIR) {
            free(cd);
            if (err_out) *err_out = @"update archive contains unsupported special file";
            return NO;
        }
        if (uncomp_sz == 0xFFFFFFFFu) {
            bool got_z64 = false;
            const uint8_t *ef = cd + pos + 46u + name_len;
            size_t epos = 0;
            while (epos + 4u <= (size_t)extra_len) {
                uint16_t tag = upd_le16(ef + epos);
                uint16_t dlen = upd_le16(ef + epos + 2u);
                if (epos + 4u + (size_t)dlen > (size_t)extra_len) break;
                if (tag == 0x0001u && dlen >= 8u) {
                    uncomp_sz = upd_le64(ef + epos + 4u);
                    got_z64 = true;
                    break;
                }
                epos += 4u + (size_t)dlen;
            }
            if (!got_z64) {
                free(cd);
                if (err_out) *err_out = @"missing Zip64 entry size";
                return NO;
            }
        }
        if (uncomp_sz > UPD_MAX_UNPACKED_BYTES || total_unpacked > UPD_MAX_UNPACKED_BYTES - uncomp_sz) {
            free(cd);
            if (err_out) *err_out = @"unpacked update exceeds maximum allowed size";
            return NO;
        }
        total_unpacked += uncomp_sz;
        seen++;
        pos += rec_len;
    }
    free(cd);
    if (seen != cd_entries) {
        if (err_out) *err_out = @"update archive entry count mismatch";
        return NO;
    }
    return YES;
}

static bool upd_path_is_within(const char *child_real, const char *root_real) {
    if (!child_real || !root_real || root_real[0] != '/') return false;
    size_t rlen = strlen(root_real);
    while (rlen > 1u && root_real[rlen - 1u] == '/') rlen--;
    if (rlen == 1u) return child_real[0] == '/';
    if (strncmp(child_real, root_real, rlen) != 0) return false;
    return child_real[rlen] == '\0' || child_real[rlen] == '/';
}

// Verifies the unpacked staging directory after ditto extraction and before codesign:
// enforces total byte bounds, rejects FIFOs/devices/sockets, rejects absolute or dangling
// symlinks, and requires any internal bundle symlink's realpath to stay strictly inside both
// stageDir and the single unpacked .app bundle.
static BOOL upd_verify_unpacked_tree(NSString *stageDir, NSString *unpackedDir, NSString *appPath, NSString **err_out) {
    if (!stageDir || !unpackedDir || !appPath) {
        if (err_out) *err_out = @"invalid unpacked update path";
        return NO;
    }
    const char *stage_fs = stageDir.fileSystemRepresentation;
    const char *app_fs = appPath.fileSystemRepresentation;
    if (!stage_fs || !app_fs) {
        if (err_out) *err_out = @"invalid unpacked update filesystem path";
        return NO;
    }
    struct stat app_st;
    if (lstat(app_fs, &app_st) != 0 || !S_ISDIR(app_st.st_mode)) {
        if (err_out) *err_out = @"unpacked .app bundle is not a directory";
        return NO;
    }
    char stage_real[PATH_MAX];
    char app_real[PATH_MAX];
    if (!realpath(stage_fs, stage_real) || !realpath(app_fs, app_real) ||
        !upd_path_is_within(app_real, stage_real)) {
        if (err_out) *err_out = @"unpacked .app bundle escapes staging directory";
        return NO;
    }

    NSFileManager *fm = [NSFileManager defaultManager];
    uint64_t total_unpacked = 0;
    NSDirectoryEnumerator *en = [fm enumeratorAtPath:unpackedDir];
    NSString *rel = nil;
    while ((rel = [en nextObject]) != nil) {
        NSString *full = [unpackedDir stringByAppendingPathComponent:rel];
        const char *full_fs = full.fileSystemRepresentation;
        struct stat st;
        if (!full_fs || lstat(full_fs, &st) != 0) {
            if (err_out) *err_out = @"could not inspect unpacked update entry";
            return NO;
        }
        if (S_ISREG(st.st_mode)) {
            uint64_t sz = (uint64_t)st.st_size;
            if (sz > UPD_MAX_UNPACKED_BYTES || total_unpacked > UPD_MAX_UNPACKED_BYTES - sz) {
                if (err_out) *err_out = @"unpacked update exceeds maximum allowed size";
                return NO;
            }
            total_unpacked += sz;
        } else if (S_ISDIR(st.st_mode)) {
            continue;
        } else if (S_ISLNK(st.st_mode)) {
            char link_target[PATH_MAX];
            ssize_t llen = readlink(full_fs, link_target, sizeof(link_target) - 1u);
            if (llen <= 0) {
                if (err_out) *err_out = @"unpacked update contains unreadable symlink";
                return NO;
            }
            link_target[llen] = '\0';
            if (link_target[0] == '/') {
                if (err_out) *err_out = @"unpacked update contains absolute symlink";
                return NO;
            }
            char target_real[PATH_MAX];
            if (!realpath(full_fs, target_real) ||
                !upd_path_is_within(target_real, stage_real) ||
                !upd_path_is_within(target_real, app_real)) {
                if (err_out) *err_out = @"unpacked update symlink escapes staging bundle";
                return NO;
            }
        } else {
            if (err_out) *err_out = @"unpacked update contains unsupported special file";
            return NO;
        }
    }
    return YES;
}
