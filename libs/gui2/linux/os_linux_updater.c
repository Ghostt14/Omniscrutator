// Linux self-updater: notification ring, async fetch/stage/install flow, and exported ABI entrypoints.
#define _GNU_SOURCE
#include "os_linux_updater_internal.h"

// ============================================================================
// Linux Automatic Self-Updater (Anomaly Release Protocol v1)
// - Pure C11 FIPS 180-4 SHA-256 (zero external hasher subprocesses)
// - Safe fork/execvp("curl", ...) HTTPS client (zero shell interpolation)
// - Raw ELF64 executable + .tar.gz staging with strict symlink & size caps
// - Same-filesystem .switchblade-update-<pid> atomic rename() + daemon relaunch
// ============================================================================

static char        *g_upd_items[LINUX_UPD_Q_CAP];
static OsLinStrRing g_upd_ring = {
    .mu = PTHREAD_MUTEX_INITIALIZER, .items = g_upd_items, .cap = LINUX_UPD_Q_CAP,
};

static size_t upd_tsv_escape_len(const char *s) {
    if (!s) return 0;
    size_t n = 0;
    for (size_t i = 0; s[i]; i++) {
        char c = s[i];
        n += (c == '\\' || c == '\t' || c == '\n' || c == '\r') ? 2u : 1u;
    }
    return n;
}

static size_t upd_tsv_escape_write(char *dst, size_t cap, size_t off, const char *s) {
    if (!s || off >= cap) return off;
    for (size_t i = 0; s[i] && off + 1u < cap; i++) {
        char c = s[i];
        if (c == '\\' || c == '\t' || c == '\n' || c == '\r') {
            if (off + 2u >= cap) break;
            dst[off++] = '\\';
            dst[off++] = (c == '\\') ? '\\' : (c == '\t') ? 't' : (c == '\n') ? 'n' : 'r';
        } else {
            dst[off++] = c;
        }
    }
    dst[off] = 0;
    return off;
}

static void upd_notify_fields(uint64_t host, const char *const *fields, size_t nfields) {
    if (nfields == 0 || !fields[0]) return;
    size_t cap = strlen(fields[0]) + 2u;
    for (size_t i = 1; i < nfields; i++) cap += upd_tsv_escape_len(fields[i]) + 2u;
    char *rec = (char *)malloc(cap);
    if (!rec) return;
    size_t off = (size_t)snprintf(rec, cap, "%s", fields[0]);
    for (size_t i = 1; i < nfields; i++) {
        if (off + 1u < cap) rec[off++] = '\t';
        rec[off] = 0;
        off = upd_tsv_escape_write(rec, cap, off, fields[i] ? fields[i] : "");
    }
    os_lin_ring_push(&g_upd_ring, rec, true);
    gui2_linux_shell_post_menu(host, GUI2_MENU_UPDATE_READY, 0);
}

typedef struct {
    uint64_t host;
    bool     allow_http;
    char     url[LINUX_UPD_URL_MAX];
    char     ua[256];
    char     etag[512];
} LinuxUpdFetchJob;

static void *upd_fetch_thread(void *arg) {
    LinuxUpdFetchJob *j = (LinuxUpdFetchJob *)arg;
    char tmp_dir[256];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    int tw = -1;
    if (rt && rt[0] == '/' && access(rt, W_OK | X_OK) == 0) {
        tw = snprintf(tmp_dir, sizeof(tmp_dir), "%s/switchblade-fetch-XXXXXX", rt);
    }
    if (tw <= 0 || (size_t)tw >= sizeof(tmp_dir)) {
        snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/switchblade-fetch-XXXXXX");
    }
    if (!mkdtemp(tmp_dir)) {
        const char *f[] = { "FETCH_ERR", "could not create temporary directory" };
        upd_notify_fields(j->host, f, 2);
        free(j);
        return NULL;
    }
    (void)chmod(tmp_dir, 0700);
    char hdr_path[320], body_path[320], resp_etag[512], err_msg[512];
    snprintf(hdr_path, sizeof(hdr_path), "%s/hdr", tmp_dir);
    snprintf(body_path, sizeof(body_path), "%s/body", tmp_dir);

    int status = sb_upd_run_curl(
        j->url, j->ua, j->etag, j->allow_http, 20, LINUX_UPD_MANIFEST_MAX,
        hdr_path, body_path, resp_etag, sizeof(resp_etag), err_msg, sizeof(err_msg)
    );
    if (status < 0) {
        const char *f[] = { "FETCH_ERR", err_msg[0] ? err_msg : "network error" };
        upd_notify_fields(j->host, f, 2);
    } else if (status == 304) {
        const char *f[] = { "NOT_MODIFIED" };
        upd_notify_fields(j->host, f, 1);
    } else if (status == 200) {
        struct stat st;
        int bfd = open(body_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (bfd >= 0 && (fstat(bfd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > LINUX_UPD_MANIFEST_MAX)) {
            close(bfd);
            bfd = -1;
        }
        if (bfd < 0) {
            const char *f[] = { "FETCH_ERR", "could not read manifest response" };
            upd_notify_fields(j->host, f, 2);
        } else {
            size_t cap = (size_t)st.st_size;
            char *body = (char *)malloc(cap + 1u);
            size_t got = 0;
            if (body) {
                while (got < cap) {
                    ssize_t r = read(bfd, body + got, cap - got);
                    if (r < 0) { if (errno == EINTR) continue; break; }
                    if (r == 0) break;
                    got += (size_t)r;
                }
                body[got] = 0;
            }
            close(bfd);
            if (!body || got != cap) {
                const char *f[] = { "FETCH_ERR", "incomplete manifest read" };
                upd_notify_fields(j->host, f, 2);
            } else if (!sb_upd_is_valid_utf8((const uint8_t *)body, got)) {
                const char *f[] = { "FETCH_ERR", "manifest is not valid UTF-8" };
                upd_notify_fields(j->host, f, 2);
            } else {
                const char *f[] = { "MANIFEST", resp_etag, body };
                upd_notify_fields(j->host, f, 3);
            }
            free(body);
        }
    } else {
        char msg[64];
        snprintf(msg, sizeof(msg), "HTTP %d", status);
        const char *f[] = { "FETCH_ERR", msg };
        upd_notify_fields(j->host, f, 2);
    }
    (void)sb_upd_rm_rf_nofollow(tmp_dir, 0);
    free(j);
    return NULL;
}

typedef struct {
    uint64_t host;
    bool     allow_http;
    uint64_t expected_size;
    char     url[LINUX_UPD_URL_MAX];
    char     ua[256];
    char     sha_lower[65];
    char     ver[128];
    char     work_root[1024];
} LinuxUpdStageJob;

static void *upd_stage_thread(void *arg) {
    LinuxUpdStageJob *j = (LinuxUpdStageJob *)arg;
    if (!os_lin_mkdir_p_0700(j->work_root)) {
        const char *f[] = { "STAGE_ERR", "could not create update cache directory" };
        upd_notify_fields(j->host, f, 2);
        free(j);
        return NULL;
    }
    char clean_ver[64];
    size_t cv = 0;
    for (size_t i = 0; j->ver[i] && cv + 1u < sizeof(clean_ver); i++) {
        unsigned char c = (unsigned char)j->ver[i];
        clean_ver[cv++] = (isalnum(c) || c == '.' || c == '-' || c == '_') ? (char)c : '_';
    }
    clean_ver[cv] = 0;

    char stage_dir[1280];
    int sw = snprintf(stage_dir, sizeof(stage_dir), "%s/stage-%s-XXXXXX", j->work_root, clean_ver[0] ? clean_ver : "next");
    if (sw <= 0 || (size_t)sw >= sizeof(stage_dir) || !mkdtemp(stage_dir)) {
        const char *f[] = { "STAGE_ERR", "could not create staging directory" };
        upd_notify_fields(j->host, f, 2);
        free(j);
        return NULL;
    }
    (void)chmod(stage_dir, 0700);

    char hdr_path[1400], dl_path[1400], staged_bin[1400], sha_marker[1400], err_msg[512];
    snprintf(hdr_path, sizeof(hdr_path), "%s/headers.txt", stage_dir);
    snprintf(dl_path, sizeof(dl_path), "%s/download.part", stage_dir);
    snprintf(staged_bin, sizeof(staged_bin), "%s/switchblade", stage_dir);
    snprintf(sha_marker, sizeof(sha_marker), "%s/.sha256", stage_dir);

    const char *fail = NULL;
    char fail_buf[512] = {0};
    int status = sb_upd_run_curl(
        j->url, j->ua, NULL, j->allow_http, 300, j->expected_size,
        hdr_path, dl_path, NULL, 0, err_msg, sizeof(err_msg)
    );
    unlink(hdr_path);

    if (status < 0) {
        snprintf(fail_buf, sizeof(fail_buf), "%s", err_msg[0] ? err_msg : "download failed");
        fail = fail_buf;
    } else if (status != 200) {
        snprintf(fail_buf, sizeof(fail_buf), "download HTTP %d", status);
        fail = fail_buf;
    }

    char dl_sha[65] = {0};
    uint64_t dl_size = 0;
    if (!fail) {
        if (!sb_upd_sha256_file(dl_path, dl_sha, &dl_size)) {
            fail = "could not hash downloaded update";
        } else if (dl_size != j->expected_size) {
            snprintf(fail_buf, sizeof(fail_buf), "size mismatch (%llu vs %llu)",
                     (unsigned long long)dl_size, (unsigned long long)j->expected_size);
            fail = fail_buf;
        } else if (strcmp(dl_sha, j->sha_lower) != 0) {
            fail = "SHA-256 verification failed";
        }
    }

    char bin_sha[65] = {0};
    if (!fail) {
        uint8_t magic[4] = {0};
        int mfd = open(dl_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        ssize_t mr = mfd >= 0 ? read(mfd, magic, sizeof(magic)) : -1;
        if (mfd >= 0) close(mfd);

        if (mr == 4 && magic[0] == 0x7fu && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F') {
            if (!sb_upd_is_elf64_bin(dl_path)) {
                fail = "downloaded ELF binary has unsupported architecture";
            } else if (rename(dl_path, staged_bin) != 0 || chmod(staged_bin, 0755) != 0) {
                fail = "could not finalize staged executable";
            } else {
                memcpy(bin_sha, dl_sha, 65);
            }
        } else if (mr >= 2 && magic[0] == 0x1fu && magic[1] == 0x8bu) {
            if (!os_lin_has_cmd("tar")) {
                fail = "tar is required to unpack .tar.gz update";
            } else {
                char unpack_dir[1400];
                snprintf(unpack_dir, sizeof(unpack_dir), "%s/unpacked", stage_dir);
                if (mkdir(unpack_dir, 0700) != 0) {
                    fail = "could not create unpack directory";
                } else {
                    pid_t tpid = fork();
                    if (tpid == 0) {
                        int dn = open("/dev/null", O_RDWR);
                        if (dn >= 0) {
                            dup2(dn, STDIN_FILENO); dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO);
                            if (dn > 2) close(dn);
                        }
                        char *targv[] = {
                            (char *)"tar", (char *)"-xzf", dl_path, (char *)"-C", unpack_dir,
                            (char *)"--no-same-owner", (char *)"--no-same-permissions", NULL
                        };
                        execvp("tar", targv);
                        _exit(127);
                    }
                    int tst = -1;
                    if (tpid < 0) {
                        fail = "could not fork tar";
                    } else {
                        pid_t twr = os_lin_waitpid_nointr(tpid, &tst, 0);
                        unlink(dl_path);
                        if (twr != tpid || !WIFEXITED(tst) || WEXITSTATUS(tst) != 0) {
                            fail = "could not unpack .tar.gz update";
                        } else {
                            uint64_t total_unpacked = 0;
                            char found_elf[LINUX_UPD_PATH_MAX] = {0};
                            int elf_count = 0;
                            if (!sb_upd_scan_unpacked_tree(unpack_dir, 0, &total_unpacked, found_elf, sizeof(found_elf), &elf_count) ||
                                elf_count != 1 || !found_elf[0]) {
                                fail = "update archive must contain a single safe ELF64 binary";
                            } else if (rename(found_elf, staged_bin) != 0 || chmod(staged_bin, 0755) != 0 ||
                                       !sb_upd_sha256_file(staged_bin, bin_sha, NULL)) {
                                fail = "could not stage unpacked executable";
                            }
                        }
                    }
                    (void)sb_upd_rm_rf_nofollow(unpack_dir, 0);
                }
            }
        } else {
            fail = "downloaded update is neither an ELF binary nor a .tar.gz archive";
        }
    }

    if (!fail && !sb_upd_write_hex_marker(sha_marker, bin_sha)) {
        fail = "could not record staged binary digest";
    }

    if (fail) {
        (void)sb_upd_rm_rf_nofollow(stage_dir, 0);
        const char *f[] = { "STAGE_ERR", fail };
        upd_notify_fields(j->host, f, 2);
    } else {
        const char *f[] = { "STAGED", j->ver, j->sha_lower, stage_dir, staged_bin };
        upd_notify_fields(j->host, f, 5);
    }
    free(j);
    return NULL;
}

typedef struct {
    uint64_t host;
    char     staged_bin[LINUX_UPD_PATH_MAX];
    char     staged_dir[LINUX_UPD_PATH_MAX];
    char     dest_exe[LINUX_UPD_PATH_MAX];
    char     ver[128];
    char     sha_lower[65];
} LinuxUpdInstallJob;

static bool upd_relaunch_linux_and_exit(uint64_t host, const char *dest_exe, char *err_out, size_t err_sz) {
    pid_t self_pid = getpid();
    gui2_linux_shell_prepare_relaunch(host);
    pid_t child = fork();
    if (child < 0) {
        if (err_out) snprintf(err_out, err_sz, "fork failed (%s)", strerror(errno));
        return false;
    }
    if (child == 0) {
        os_lin_detach_stdio();
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000L };
        for (int i = 0; i < 250; i++) {
            if (kill(self_pid, 0) != 0) break;
            nanosleep(&ts, NULL);
        }
        char *argv[] = { (char *)dest_exe, (char *)"--background", NULL };
        execv(dest_exe, argv);
        _exit(127);
    }
    _exit(0);
}

static void *upd_install_thread(void *arg) {
    LinuxUpdInstallJob *j = (LinuxUpdInstallJob *)arg;
    char expected_bin_sha[65];
    memcpy(expected_bin_sha, j->sha_lower, 65);
    if (j->staged_dir[0]) {
        char marker_path[LINUX_UPD_PATH_MAX + 32];
        snprintf(marker_path, sizeof(marker_path), "%s/.sha256", j->staged_dir);
        char marker_sha[65];
        if (sb_upd_read_hex_marker(marker_path, marker_sha)) {
            memcpy(expected_bin_sha, marker_sha, 65);
        }
    }

    char actual_sha[65] = {0};
    if (!sb_upd_is_elf64_bin(j->staged_bin) || !sb_upd_sha256_file(j->staged_bin, actual_sha, NULL) ||
        strcmp(actual_sha, expected_bin_sha) != 0) {
        if (j->staged_dir[0]) (void)sb_upd_rm_rf_nofollow(j->staged_dir, 0);
        const char *f[] = { "INSTALL_ERR", j->sha_lower, "staged executable failed SHA-256 or ELF verification" };
        upd_notify_fields(j->host, f, 3);
        free(j);
        return NULL;
    }

    char rep_err[256] = {0};
    if (!sb_upd_check_exe_replaceable(j->dest_exe, rep_err, sizeof(rep_err))) {
        const char *f[] = { "INSTALL_ERR", j->sha_lower, rep_err[0] ? rep_err : "destination is not writable" };
        upd_notify_fields(j->host, f, 3);
        free(j);
        return NULL;
    }

    char dest_dir[LINUX_UPD_PATH_MAX];
    snprintf(dest_dir, sizeof(dest_dir), "%s", j->dest_exe);
    char *slash = strrchr(dest_dir, '/');
    if (!slash) {
        const char *f[] = { "INSTALL_ERR", j->sha_lower, "invalid destination executable path" };
        upd_notify_fields(j->host, f, 3);
        free(j);
        return NULL;
    }
    if (slash == dest_dir) strcpy(dest_dir, "/");
    else *slash = 0;

    char tmp_dest[LINUX_UPD_PATH_MAX + 64];
    snprintf(tmp_dest, sizeof(tmp_dest), "%s/.switchblade-update-%d",
             strcmp(dest_dir, "/") == 0 ? "" : dest_dir, (int)getpid());
    unlink(tmp_dest);

    int in_fd = open(j->staged_bin, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in_fd < 0) {
        const char *f[] = { "INSTALL_ERR", j->sha_lower, "could not open staged executable" };
        upd_notify_fields(j->host, f, 3);
        free(j);
        return NULL;
    }
    int out_fd = open(tmp_dest, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0700);
    if (out_fd < 0) {
        close(in_fd);
        const char *f[] = { "INSTALL_ERR", j->sha_lower, "could not create temporary executable in destination directory" };
        upd_notify_fields(j->host, f, 3);
        free(j);
        return NULL;
    }

    LinuxSha256Ctx copy_ctx;
    sb_upd_sha256_init(&copy_ctx);
    uint8_t buf[32768];
    bool copy_ok = true;
    for (;;) {
        ssize_t r = read(in_fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            copy_ok = false;
            break;
        }
        if (r == 0) break;
        sb_upd_sha256_update(&copy_ctx, buf, (size_t)r);
        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(out_fd, buf + off, (size_t)r - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                copy_ok = false;
                break;
            }
            off += (size_t)w;
        }
        if (!copy_ok) break;
    }
    close(in_fd);

    char copy_sha[65];
    sb_upd_sha256_final_hex(&copy_ctx, copy_sha);
    if (!copy_ok || strcmp(copy_sha, expected_bin_sha) != 0 || fchmod(out_fd, 0755) != 0 || fsync(out_fd) != 0) {
        close(out_fd);
        unlink(tmp_dest);
        const char *f[] = { "INSTALL_ERR", j->sha_lower, "failed to stage verified executable in destination directory" };
        upd_notify_fields(j->host, f, 3);
        free(j);
        return NULL;
    }
    close(out_fd);

    if (rename(tmp_dest, j->dest_exe) != 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "atomic rename failed (%s)", strerror(errno));
        unlink(tmp_dest);
        const char *f[] = { "INSTALL_ERR", j->sha_lower, msg };
        upd_notify_fields(j->host, f, 3);
        free(j);
        return NULL;
    }
    if (j->staged_dir[0]) (void)sb_upd_rm_rf_nofollow(j->staged_dir, 0);

    char rel_err[256] = {0};
    if (!upd_relaunch_linux_and_exit(j->host, j->dest_exe, rel_err, sizeof(rel_err))) {
        char msg[384];
        snprintf(msg, sizeof(msg), "Switchblade %s is installed; quit and reopen (%s)",
                 j->ver, rel_err[0] ? rel_err : "relaunch failed");
        const char *f[] = { "INSTALL_ERR", j->sha_lower, msg };
        upd_notify_fields(j->host, f, 3);
    }
    free(j);
    return NULL;
}

uint64_t switchblade_mac_update_env(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    char exe[LINUX_UPD_PATH_MAX] = {0};
    bool have_exe = sb_upd_resolve_self_exe(exe, sizeof(exe));
    char rep_err[256] = {0};
    bool rep_ok = have_exe && sb_upd_check_exe_replaceable(exe, rep_err, sizeof(rep_err));

    const char *dis_env = getenv("SWITCHBLADE_DISABLE_UPDATES");
    int disabled = (dis_env && dis_env[0] && strcmp(dis_env, "0") != 0 && strcasecmp(dis_env, "false") != 0) ? 1 : 0;

    uint64_t idle_s = gui2_linux_shell_idle_secs();
    const char *idle_env = getenv("SWITCHBLADE_UPDATE_IDLE_SECS");
    if (idle_env && idle_env[0] >= '0' && idle_env[0] <= '9') {
        idle_s = gui2_parse_u64(idle_env, NULL);
    }

    const char *svc_env = getenv("SWITCHBLADE_UPDATE_SERVICE");
    const char *svc = (svc_env && svc_env[0]) ? svc_env : "";

    size_t off = (size_t)snprintf((char *)buf, (size_t)cap, "linux\t");
    if (off >= (size_t)cap) return 0;
    off = upd_tsv_escape_write((char *)buf, (size_t)cap, off, exe);
    int w = snprintf((char *)buf + off, (size_t)cap - off, "\t%d\t%llu\t%d\t",
                     disabled, (unsigned long long)idle_s, rep_ok ? 1 : 0);
    if (w <= 0 || off + (size_t)w >= (size_t)cap) return 0;
    off += (size_t)w;
    off = upd_tsv_escape_write((char *)buf, (size_t)cap, off, rep_err);
    if (off + 1u >= (size_t)cap) return 0;
    buf[off++] = '\t';
    buf[off] = 0;
    off = upd_tsv_escape_write((char *)buf, (size_t)cap, off, svc);
    return off < (size_t)cap ? (uint64_t)off : 0u;
}

uint64_t switchblade_mac_update_fetch(
    uint64_t h, const uint8_t *u, uint64_t ul, const uint8_t *ua, uint64_t ual, const uint8_t *e, uint64_t el
) {
    if (!h || gui2_linux_shell_is_headless(h) || !u || ul == 0 || ul >= LINUX_UPD_URL_MAX || ual >= 256 || el >= 512) return 0;
    LinuxUpdFetchJob *j = (LinuxUpdFetchJob *)calloc(1, sizeof(LinuxUpdFetchJob));
    if (!j) return 0;
    j->host = h;
    os_lin_cstr_from_slice(j->url, sizeof(j->url), u, ul);
    if (ua && ual > 0) os_lin_cstr_from_slice(j->ua, sizeof(j->ua), ua, ual);
    else snprintf(j->ua, sizeof(j->ua), "switchblade/local/0.1.0");
    if (e && el > 0) os_lin_cstr_from_slice(j->etag, sizeof(j->etag), e, el);

    if (!sb_upd_url_allowed(j->url, &j->allow_http) || !sb_upd_no_crlf(j->ua) || !sb_upd_no_crlf(j->etag)) {
        free(j);
        return 0;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, upd_fetch_thread, j) != 0) {
        free(j);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

uint64_t switchblade_mac_update_stage(
    uint64_t h, const uint8_t *u, uint64_t ul, const uint8_t *ua, uint64_t ual,
    const uint8_t *sh, uint64_t shl, uint64_t es, const uint8_t *v, uint64_t vl, const uint8_t *w, uint64_t wl
) {
    if (!h || gui2_linux_shell_is_headless(h) || !u || ul == 0 || ul >= LINUX_UPD_URL_MAX ||
        ual >= 256 || !sh || shl != 64 || es == 0 || es > LINUX_UPD_ARTIFACT_MAX ||
        !v || vl == 0 || vl >= 128 || !w || wl == 0 || wl >= 1024) return 0;
    LinuxUpdStageJob *j = (LinuxUpdStageJob *)calloc(1, sizeof(LinuxUpdStageJob));
    if (!j) return 0;
    j->host = h;
    j->expected_size = es;
    os_lin_cstr_from_slice(j->url, sizeof(j->url), u, ul);
    if (ua && ual > 0) os_lin_cstr_from_slice(j->ua, sizeof(j->ua), ua, ual);
    else snprintf(j->ua, sizeof(j->ua), "switchblade/local/0.1.0");
    for (int i = 0; i < 64; i++) {
        int hv = os_lin_hex_val((char)sh[i]);
        if (hv < 0) { free(j); return 0; }
        j->sha_lower[i] = (char)((hv < 10) ? ('0' + hv) : ('a' + (hv - 10)));
    }
    j->sha_lower[64] = 0;
    os_lin_cstr_from_slice(j->ver, sizeof(j->ver), v, vl);
    os_lin_cstr_from_slice(j->work_root, sizeof(j->work_root), w, wl);

    if (!sb_upd_url_allowed(j->url, &j->allow_http) || !sb_upd_no_crlf(j->ua) || strstr(j->work_root, "..") != NULL) {
        free(j);
        return 0;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, upd_stage_thread, j) != 0) {
        free(j);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

uint64_t switchblade_mac_update_install(
    uint64_t h, const uint8_t *sa, uint64_t sal, const uint8_t *sd, uint64_t sdl,
    const uint8_t *da, uint64_t dal, const uint8_t *v, uint64_t vl, const uint8_t *sh, uint64_t shl
) {
    if (!h || gui2_linux_shell_is_headless(h) || !sa || sal == 0 || sal >= LINUX_UPD_PATH_MAX ||
        sdl >= LINUX_UPD_PATH_MAX || !da || dal == 0 || dal >= LINUX_UPD_PATH_MAX ||
        !v || vl == 0 || vl >= 128 || !sh || shl != 64) return 0;
    LinuxUpdInstallJob *j = (LinuxUpdInstallJob *)calloc(1, sizeof(LinuxUpdInstallJob));
    if (!j) return 0;
    j->host = h;
    os_lin_cstr_from_slice(j->staged_bin, sizeof(j->staged_bin), sa, sal);
    if (sd && sdl > 0) os_lin_cstr_from_slice(j->staged_dir, sizeof(j->staged_dir), sd, sdl);
    os_lin_cstr_from_slice(j->dest_exe, sizeof(j->dest_exe), da, dal);
    os_lin_cstr_from_slice(j->ver, sizeof(j->ver), v, vl);
    for (int i = 0; i < 64; i++) {
        int hv = os_lin_hex_val((char)sh[i]);
        if (hv < 0) { free(j); return 0; }
        j->sha_lower[i] = (char)((hv < 10) ? ('0' + hv) : ('a' + (hv - 10)));
    }
    j->sha_lower[64] = 0;
    if (strstr(j->staged_bin, "..") != NULL || (j->staged_dir[0] && strstr(j->staged_dir, "..") != NULL)) {
        free(j);
        return 0;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, upd_install_thread, j) != 0) {
        free(j);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

uint64_t switchblade_mac_update_remove_dir(const uint8_t *p, uint64_t pl) {
    if (!p || pl == 0 || pl >= LINUX_UPD_PATH_MAX) return 0;
    const char *home = getenv("HOME");
    if (!home || home[0] != '/') return 0;
    char raw[LINUX_UPD_PATH_MAX];
    os_lin_cstr_from_slice(raw, sizeof(raw), p, pl);
    size_t rlen = strlen(raw);
    while (rlen > 1 && raw[rlen - 1] == '/') raw[--rlen] = 0;
    if (strstr(raw, "..") != NULL) return 0;

    char expected_parent[LINUX_UPD_PATH_MAX];
    int ew = snprintf(expected_parent, sizeof(expected_parent), "%s/.cache/switchblade/updates", home);
    if (ew <= 0 || (size_t)ew >= sizeof(expected_parent)) return 0;

    const char *slash = strrchr(raw, '/');
    if (!slash || slash == raw) return 0;
    size_t plen = (size_t)(slash - raw);
    if (plen != (size_t)ew || strncmp(raw, expected_parent, plen) != 0) return 0;
    const char *base = slash + 1;
    if (strncmp(base, "stage-", 6) != 0 && strncmp(base, "switchblade-update-", 19) != 0) return 0;
    return sb_upd_rm_rf_nofollow(raw, 0) ? 1u : 0u;
}

uint64_t switchblade_mac_update_drain(uint64_t h, uint8_t *b, uint64_t c) {
    (void)h;
    return os_lin_ring_drain(&g_upd_ring, b, c, true);
}
