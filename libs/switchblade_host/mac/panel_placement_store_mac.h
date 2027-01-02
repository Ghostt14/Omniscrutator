// Local atomic persistence for the dragged macOS launcher placement.
// Stored at $SWITCHBLADE_HOME/share/panel-placement.tsv (or ~/.local/share/switchblade/panel-placement.tsv)
// with 0600 permissions inside a 0700 directory. Disabled in demo, headless, and test runs unless
// an explicit path is provided.
#pragma once
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xlocale.h>
#include "panel_placement.h"

#define SB_PANEL_STORE_MAX_BYTES 256u

static inline bool panel_placement_env_truthy(const char *name) {
    const char *v = getenv(name);
    return v && v[0] != '\0' && strcmp(v, "0") != 0;
}

static inline bool panel_placement_store_is_isolated_arg(NSString *arg) {
    return [arg isEqualToString:@"--demo"] ||
           [arg isEqualToString:@"--headless"] ||
           [arg isEqualToString:@"--headless-daemon"] ||
           [arg isEqualToString:@"--headless-render"] ||
           [arg isEqualToString:@"--motion-trace"];
}

// Resolve the live store path into `out`. Always clears `out` on failure or when disabled.
static inline bool panel_placement_store_resolve_path(char *out, size_t cap, bool headless) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (headless) return false;
    if (panel_placement_env_truthy("SWITCHBLADE_HEADLESS") ||
        panel_placement_env_truthy("SWITCHBLADE_DEMO")) {
        return false;
    }
    @autoreleasepool {
        for (NSString *arg in [NSProcessInfo processInfo].arguments) {
            if (panel_placement_store_is_isolated_arg(arg)) return false;
        }
        const char *sb_home = getenv("SWITCHBLADE_HOME");
        NSString *path = nil;
        if (sb_home && sb_home[0] != '\0') {
            NSString *root = [NSString stringWithUTF8String:sb_home];
            if (root.length == 0) return false;
            path = [root stringByAppendingPathComponent:@"share/panel-placement.tsv"];
        } else {
            NSString *home = NSHomeDirectory();
            if (home.length == 0) return false;
            path = [home stringByAppendingPathComponent:@".local/share/switchblade/panel-placement.tsv"];
        }
        const char *fs = path.fileSystemRepresentation;
        if (!fs || fs[0] == '\0') return false;
        size_t len = strlen(fs);
        if (len + 1 > cap) return false;
        memcpy(out, fs, len + 1);
        return true;
    }
}

// Strict plain-decimal parser in the C locale (rejects NaN, Inf, hex floats, exponents, whitespace).
static inline bool panel_placement_parse_decimal(const char *s, size_t len, double *out) {
    if (!s || len == 0 || len > 32 || !out) return false;
    size_t i = (s[0] == '-') ? 1u : 0u;
    bool saw_digit = false;
    bool saw_dot = false;
    for (; i < len; i++) {
        char c = s[i];
        if (c >= '0' && c <= '9') {
            saw_digit = true;
        } else if (c == '.' && !saw_dot) {
            saw_dot = true;
        } else {
            return false;
        }
    }
    if (!saw_digit) return false;
    char tmp[33];
    memcpy(tmp, s, len);
    tmp[len] = '\0';
    errno = 0;
    char *end = NULL;
    double v = strtod_l(tmp, &end, NULL);
    if (errno != 0 || end != tmp + len || !isfinite(v)) return false;
    *out = (v == 0.0) ? 0.0 : v;
    return true;
}

static inline bool panel_placement_store_encode(
    const SBPanelSavedPlacement *p, char *out, size_t cap
) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!panel_placement_saved_is_valid(p)) return false;
    double ox = (p->offset_x == 0.0) ? 0.0 : (double)p->offset_x;
    double ti = (p->top_inset == 0.0) ? 0.0 : (double)p->top_inset;
    double ah = (double)p->anchor_h;
    int n = snprintf_l(out, cap, NULL, "v1\t%d\t%u\t%.2f\t%.2f\t%.2f\n",
                       p->snap_x ? 1 : 0, (unsigned)p->snap_y, ox, ti, ah);
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static inline bool panel_placement_store_decode(
    const char *text, size_t len, SBPanelSavedPlacement *out
) {
    if (!out) return false;
    *out = (SBPanelSavedPlacement){ 0 };
    if (!text || len == 0 || len > SB_PANEL_STORE_MAX_BYTES) return false;
    if (memchr(text, '\0', len) != NULL) return false;
    if (text[len - 1] == '\n') {
        len--;
        if (len > 0 && text[len - 1] == '\r') len--;
    }
    if (len == 0) return false;

    const char *fields[6];
    size_t flens[6];
    size_t count = 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || text[i] == '\t') {
            if (count >= 6) return false;
            fields[count] = text + start;
            flens[count] = i - start;
            count++;
            start = i + 1;
        }
    }
    if (count != 6) return false;
    if (flens[0] != 2 || fields[0][0] != 'v' || fields[0][1] != '1') return false;
    if (flens[1] != 1 || (fields[1][0] != '0' && fields[1][0] != '1')) return false;
    if (flens[2] != 1 || fields[2][0] < '0' || fields[2][0] > '2') return false;

    double ox = 0.0, ti = 0.0, ah = 0.0;
    if (!panel_placement_parse_decimal(fields[3], flens[3], &ox) ||
        !panel_placement_parse_decimal(fields[4], flens[4], &ti) ||
        !panel_placement_parse_decimal(fields[5], flens[5], &ah)) {
        return false;
    }
    SBPanelSavedPlacement parsed = {
        .valid = true,
        .snap_x = (fields[1][0] == '1'),
        .snap_y = (uint8_t)(fields[2][0] - '0'),
        .offset_x = (CGFloat)ox,
        .top_inset = (CGFloat)ti,
        .anchor_h = (CGFloat)ah,
    };
    if (!panel_placement_saved_is_valid(&parsed)) return false;
    *out = parsed;
    return true;
}

static inline bool panel_placement_store_load(const char *path, SBPanelSavedPlacement *out) {
    if (!out) return false;
    *out = (SBPanelSavedPlacement){ 0 };
    if (!path || path[0] == '\0') return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || (uint64_t)st.st_size > SB_PANEL_STORE_MAX_BYTES) {
        close(fd);
        return false;
    }
    char buf[SB_PANEL_STORE_MAX_BYTES + 1];
    size_t total = 0;
    while (total <= SB_PANEL_STORE_MAX_BYTES) {
        ssize_t rd = read(fd, buf + total, (SB_PANEL_STORE_MAX_BYTES + 1) - total);
        if (rd < 0 && errno == EINTR) continue;
        if (rd < 0) { close(fd); return false; }
        if (rd == 0) break;
        total += (size_t)rd;
    }
    close(fd);
    if (total == 0 || total > SB_PANEL_STORE_MAX_BYTES) return false;
    return panel_placement_store_decode(buf, total, out);
}

static inline bool panel_placement_store_save(const char *path, const SBPanelSavedPlacement *p) {
    if (!path || path[0] == '\0') return false;
    char encoded[SB_PANEL_STORE_MAX_BYTES];
    if (!panel_placement_store_encode(p, encoded, sizeof(encoded))) return false;
    size_t data_len = strlen(encoded);

    @autoreleasepool {
        NSString *full = [[NSFileManager defaultManager]
            stringWithFileSystemRepresentation:path length:strlen(path)];
        if (full.length == 0) return false;
        NSString *dir = [full stringByDeletingLastPathComponent];
        if (dir.length > 0) {
            NSFileManager *fm = [NSFileManager defaultManager];
            BOOL is_dir = NO;
            BOOL existed = [fm fileExistsAtPath:dir isDirectory:&is_dir];
            if (existed && !is_dir) return false;
            if (!existed) {
                NSError *err = nil;
                if (![fm createDirectoryAtPath:dir
                   withIntermediateDirectories:YES
                                    attributes:@{ NSFilePosixPermissions: @(0700) }
                                         error:&err]) {
                    return false;
                }
                if (chmod(dir.fileSystemRepresentation, 0700) != 0) return false;
            }
        }
        char tmp[PATH_MAX + 32];
        int fd = -1;
        for (int attempt = 0; attempt < 4; attempt++) {
            int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%d.%08x", path, (int)getpid(), arc4random());
            if (tn <= 0 || (size_t)tn >= sizeof(tmp)) return false;
            fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0 || errno != EEXIST) break;
        }
        if (fd < 0) return false;
        if (fchmod(fd, 0600) != 0) { close(fd); unlink(tmp); return false; }
        size_t off = 0;
        bool ok = true;
        while (off < data_len) {
            ssize_t wr = write(fd, encoded + off, data_len - off);
            if (wr < 0 && errno == EINTR) continue;
            if (wr <= 0) { ok = false; break; }
            off += (size_t)wr;
        }
        while (ok && fsync(fd) != 0) { if (errno != EINTR) ok = false; }
        if (close(fd) != 0) ok = false;
        if (!ok || rename(tmp, path) != 0) {
            unlink(tmp);
            return false;
        }
        return true;
    }
}

static inline bool panel_placement_store_clear(const char *path) {
    if (!path || path[0] == '\0') return false;
    return unlink(path) == 0 || errno == ENOENT;
}

static inline NSRect panel_placement_store_apply(
    NSRect screen_frame, NSRect work, NSSize logical, CGFloat scale,
    NSRect current, NSRect *automatic,
    SBPanelSavedPlacement *saved, bool *loaded, const char *path
) {
    if (saved && loaded && !*loaded) {
        *loaded = true;
        if (!saved->valid && path && path[0] != '\0') {
            (void)panel_placement_store_load(path, saved);
        }
    }
    if (saved && saved->valid) {
        return panel_placement_resolve_saved(screen_frame, work, logical, scale, saved, automatic);
    }
    return panel_placement(work, logical, scale, current, automatic);
}

static inline void panel_placement_store_reset(
    NSRect *automatic, SBPanelSavedPlacement *saved, bool *loaded, const char *path
) {
    if (automatic) panel_placement_reset(automatic);
    if (saved) *saved = (SBPanelSavedPlacement){ 0 };
    if (loaded) *loaded = true;
    if (path && path[0] != '\0') (void)panel_placement_store_clear(path);
}
