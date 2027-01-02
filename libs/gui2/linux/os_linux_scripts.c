// Linux POSIX script commands and Tier 0 declarative extensions.
#define _GNU_SOURCE
#include "os_linux_internal.h"

// ============================================================================
// POSIX Script Commands (scan + async 15s watchdog runner + TSV result queue)
// ============================================================================
static int cmp_str_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

#define LINUX_SCAN_SCRIPTS_MAX 8192u

uint64_t switchblade_mac_scan_scripts(const uint8_t *d, uint64_t dl, uint8_t *b, uint64_t c) {
    if (!d || dl == 0 || !b || c == 0) return 0;
    char dir[1024]; os_lin_cstr_from_slice(dir, sizeof(dir), d, dl);
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    size_t cap_paths = 256u;
    char **paths = (char **)malloc(cap_paths * sizeof(char *));
    if (!paths) {
        closedir(dp);
        return 0;
    }
    size_t count = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL && count < LINUX_SCAN_SCRIPTS_MAX) {
        if (de->d_name[0] == '.' || strpbrk(de->d_name, "\t\r\n") != NULL) continue;
        if (de->d_type == DT_DIR || de->d_type == DT_FIFO || de->d_type == DT_SOCK || de->d_type == DT_CHR || de->d_type == DT_BLK) continue;
        char full[1024];
        int fn = snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        if (fn <= 0 || (size_t)fn >= sizeof(full) || strpbrk(full, "\t\r\n") != NULL) continue;
        if (os_lin_file_is_regular_exec(full)) {
            if (count == cap_paths) {
                size_t next_cap = cap_paths * 2u;
                if (next_cap > LINUX_SCAN_SCRIPTS_MAX) next_cap = LINUX_SCAN_SCRIPTS_MAX;
                char **grown = (char **)realloc(paths, next_cap * sizeof(char *));
                if (!grown) break;
                paths = grown;
                cap_paths = next_cap;
            }
            char *dup = strdup(full);
            if (dup) paths[count++] = dup;
        }
    }
    closedir(dp);
    if (count > 1u) qsort(paths, count, sizeof(char *), cmp_str_ptr);
    size_t off = 0;
    for (size_t i = 0; i < count; i++) {
        if (off + 1u < (size_t)c) {
            int w = snprintf((char *)b + off, (size_t)c - off, "%s\n", paths[i]);
            if (w > 0 && off + (size_t)w < (size_t)c) off += (size_t)w;
        }
        free(paths[i]);
    }
    free(paths);
    return (uint64_t)off;
}

#define SCRIPT_Q_CAP               16
#define SCRIPT_OUT_MAX             (32u * 1024u)
#define SCRIPT_STDIN_MAX           (256u * 1024u)
#define SCRIPT_ENV_MAX             (64u * 1024u)
#define LINUX_SCRIPT_TRUNCATED_BIT 4096u
#ifndef LINUX_SCRIPT_TIMEOUT_MS
#define LINUX_SCRIPT_TIMEOUT_MS    15000
#endif
#ifndef LINUX_SCRIPT_KILL_GRACE_MS
#define LINUX_SCRIPT_KILL_GRACE_MS 800
#endif
static char        *g_script_items[SCRIPT_Q_CAP];
static OsLinStrRing g_script_ring = {
    .mu = PTHREAD_MUTEX_INITIALIZER, .items = g_script_items, .cap = SCRIPT_Q_CAP,
};

#define LINUX_SCRIPT_MAX_ARGS 3u

static void script_free_args(char *args[LINUX_SCRIPT_MAX_ARGS], size_t n) {
    for (size_t i = 0; i < n && i < LINUX_SCRIPT_MAX_ARGS; i++) {
        free(args[i]);
        args[i] = NULL;
    }
}

typedef struct {
    uint64_t host;
    uint64_t mode;
    char     path[1024];
    char    *args[LINUX_SCRIPT_MAX_ARGS];
    size_t   argc;
    char    *cwd;
    char    *sel;
    uint8_t *stdin_buf;
    size_t   stdin_len;
} ScriptJob;

static void script_job_free(ScriptJob *j) {
    if (!j) return;
    script_free_args(j->args, j->argc);
    free(j->cwd);
    free(j->sel);
    free(j->stdin_buf);
    free(j);
}

static char *script_dup_slice(const uint8_t *src, uint64_t len, uint64_t cap) {
    size_t n = gui2_linux_utf8_floor(src, (size_t)len, (size_t)cap);
    if (n == 0) return NULL;
    char *out = (char *)malloc(n + 1u);
    if (!out) return NULL;
    memcpy(out, src, n);
    out[n] = '\0';
    return out;
}

static bool script_dup_stdin(const uint8_t *src, uint64_t len, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (!src || len == 0) return true;
    size_t n = gui2_linux_utf8_floor(src, (size_t)len, SCRIPT_STDIN_MAX);
    if (n == 0) return true;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) return false;
    memcpy(buf, src, n);
    *out_buf = buf;
    *out_len = n;
    return true;
}

static void linux_push_script_rec(uint64_t host, uint64_t mode, int exit_code, const char *tag, const char *raw, size_t raw_n) {
    size_t tag_len = strlen(tag);
    size_t cap = raw_n * 2u + tag_len * 2u + 64u;
    char *rec = (char *)malloc(cap);
    if (!rec) return;
    size_t o = (size_t)snprintf(rec, cap, "%d\t%llu\t", exit_code, (unsigned long long)mode);
    for (size_t i = 0; i < tag_len && o + 3u < cap; i++) {
        char ch = tag[i];
        if (ch == '\\') { rec[o++] = '\\'; rec[o++] = '\\'; }
        else if (ch == '\t' || ch == '\r' || ch == '\n') { rec[o++] = ' '; }
        else { rec[o++] = ch; }
    }
    if (o + 1u < cap) rec[o++] = '\t';
    for (size_t i = 0; i < raw_n && o + 2u < cap; i++) {
        char ch = raw[i];
        if (ch == '\\') { rec[o++] = '\\'; rec[o++] = '\\'; }
        else if (ch == '\n') { rec[o++] = '\\'; rec[o++] = 'n'; }
        else if (ch == '\t') { rec[o++] = '\\'; rec[o++] = 't'; }
        else if (ch != '\r') { rec[o++] = ch; }
    }
    rec[o] = '\0';
    os_lin_ring_push(&g_script_ring, rec, false);
    gui2_linux_shell_post_menu(host, GUI2_MENU_SCRIPT_DONE, 0);
}

static void linux_run_and_push_script(
    uint64_t host, uint64_t mode, const char *tag,
    char *const argv[], const Gui2LinuxChildOpts *opts
) {
    // +1 probe byte detects output past 32 KiB; +1 byte for gui2_linux_run_child's NUL.
    char raw[SCRIPT_OUT_MAX + 2u];
    int exit_code = 127;
    bool timed_out = false;
    Gui2LinuxChildOpts run_opts = *opts;
    run_opts.out_timed_out = &timed_out;
    size_t raw_n = gui2_linux_run_child(argv, &run_opts, raw, sizeof(raw), &exit_code);
    if (raw_n > SCRIPT_OUT_MAX) {
        raw_n = gui2_linux_utf8_floor((const uint8_t *)raw, raw_n, SCRIPT_OUT_MAX);
        mode |= LINUX_SCRIPT_TRUNCATED_BIT;
    }
    if (timed_out) {
        char prefix[64];
        int tms = run_opts.timeout_ms > 0 ? run_opts.timeout_ms : LINUX_SCRIPT_TIMEOUT_MS;
        int pn = (tms % 1000 == 0)
            ? snprintf(prefix, sizeof(prefix), "Timed out after %d s\n", tms / 1000)
            : snprintf(prefix, sizeof(prefix), "Timed out after %.1f s\n", (double)tms / 1000.0);
        size_t plen = (pn > 0 && (size_t)pn < sizeof(prefix)) ? (size_t)pn : 0u;
        char *joined = (char *)malloc(plen + raw_n + 1u);
        if (joined) {
            if (plen > 0) memcpy(joined, prefix, plen);
            if (raw_n > 0) memcpy(joined + plen, raw, raw_n);
            joined[plen + raw_n] = '\0';
            linux_push_script_rec(host, mode, exit_code, tag, joined, plen + raw_n);
            free(joined);
            return;
        }
    }
    linux_push_script_rec(host, mode, exit_code, tag, raw, raw_n);
}

static bool script_decode_args(
    const uint8_t *arg, uint64_t arg_len, bool argv_nul,
    char *out[LINUX_SCRIPT_MAX_ARGS], size_t *out_n
) {
    *out_n = 0;
    for (size_t i = 0; i < LINUX_SCRIPT_MAX_ARGS; i++) out[i] = NULL;
    if (!argv_nul) {
        char *one = script_dup_slice(arg, arg_len, SCRIPT_ENV_MAX);
        if (one && one[0]) {
            out[0] = one;
            *out_n = 1u;
        } else {
            free(one);
        }
        return true;
    }
    if (arg_len == 0) return true;
    if (!arg || arg_len > SCRIPT_ENV_MAX) return false;
    uint64_t start = 0;
    for (uint64_t i = 0; i <= arg_len && *out_n < LINUX_SCRIPT_MAX_ARGS; i++) {
        if (i == arg_len || arg[i] == 0) {
            if (i == arg_len && start == arg_len) break;
            uint64_t seg_len = i - start;
            char *item = (char *)malloc((size_t)seg_len + 1u);
            if (!item) { script_free_args(out, *out_n); *out_n = 0; return false; }
            if (seg_len > 0) memcpy(item, arg + start, (size_t)seg_len);
            item[seg_len] = '\0';
            out[(*out_n)++] = item;
            start = i + 1;
        }
    }
    return true;
}

static void *script_thread(void *arg) {
    ScriptJob *j = (ScriptJob *)arg;
    char *argv[LINUX_SCRIPT_MAX_ARGS + 2u] = { j->path, NULL, NULL, NULL, NULL };
    for (size_t i = 0; i < j->argc && i < LINUX_SCRIPT_MAX_ARGS; i++) argv[i + 1u] = j->args[i];
    const char *first_arg = (j->argc > 0 && j->args[0] && j->args[0][0]) ? j->args[0] : "";
    Gui2LinuxChildOpts opts = {
        .stdin_buf = j->stdin_buf,
        .stdin_len = j->stdin_len,
        .chdir_script = j->path,
        .cwd = j->cwd,
        .env_arg = first_arg,
        .env_sel = j->sel ? j->sel : "",
        .timeout_ms = LINUX_SCRIPT_TIMEOUT_MS,
        .term_grace_ms = LINUX_SCRIPT_KILL_GRACE_MS,
        .merge_stderr = true,
        .drain_to_eof = true,
        .scrub_env = true,
    };
    linux_run_and_push_script(j->host, j->mode, j->path, argv, &opts);
    script_job_free(j);
    return NULL;
}

#define LINUX_SCRIPT_DETACHED_BIT 512u
#define LINUX_SCRIPT_ARGV_NUL_BIT 2048u

uint64_t switchblade_mac_run_script(
    uint64_t host,
    const uint8_t *p, uint64_t pl,
    uint64_t m,
    const uint8_t *arg, uint64_t arg_len,
    const uint8_t *stdin_text, uint64_t stdin_len,
    const uint8_t *cwd, uint64_t cwd_len,
    const uint8_t *sel, uint64_t sel_len
) {
    if (gui2_linux_shell_is_headless(host) || pl == 0 || pl >= 1024 || cwd_len >= 1024) return 0;
    char path[1024]; os_lin_cstr_from_slice(path, sizeof(path), p, pl);
    if (!os_lin_file_is_regular_exec(path)) return 0;
    if ((m & LINUX_SCRIPT_DETACHED_BIT) != 0) {
        char expanded_cwd[2048] = { 0 };
        const char *wd = NULL;
        if (cwd && cwd_len > 0) {
            char raw_cwd[1024]; os_lin_cstr_from_slice(raw_cwd, sizeof(raw_cwd), cwd, cwd_len);
            if (raw_cwd[0] == '~' && (raw_cwd[1] == '\0' || raw_cwd[1] == '/')) {
                const char *home = getenv("HOME");
                if (home && home[0]) {
                    int w = snprintf(expanded_cwd, sizeof(expanded_cwd), "%s%s", home, raw_cwd + 1);
                    if (w > 0 && (size_t)w < sizeof(expanded_cwd)) wd = expanded_cwd;
                }
            } else if (raw_cwd[0]) {
                snprintf(expanded_cwd, sizeof(expanded_cwd), "%s", raw_cwd);
                wd = expanded_cwd;
            }
        } else {
            const char *home = getenv("HOME");
            struct stat hst;
            if (home && home[0] && stat(home, &hst) == 0 && S_ISDIR(hst.st_mode)) wd = home;
        }
        char *args[LINUX_SCRIPT_MAX_ARGS];
        size_t n_args = 0;
        if (!script_decode_args(arg, arg_len, (m & LINUX_SCRIPT_ARGV_NUL_BIT) != 0, args, &n_args)) return 0;
        char *sel_str = script_dup_slice(sel, sel_len, SCRIPT_ENV_MAX);
        char *argv[LINUX_SCRIPT_MAX_ARGS + 2u] = { path, NULL, NULL, NULL, NULL };
        for (size_t i = 0; i < n_args; i++) argv[i + 1u] = args[i];
        const char *first_arg = (n_args > 0 && args[0] && args[0][0]) ? args[0] : NULL;
        bool ok = os_lin_spawn_detached_exec_env(path, argv, wd, false, 1u + n_args, true, first_arg, sel_str);
        script_free_args(args, n_args);
        free(sel_str);
        return ok ? 1u : 0u;
    }
    ScriptJob *j = (ScriptJob *)calloc(1, sizeof(ScriptJob));
    if (!j) return 0;
    j->host = host; j->mode = m; snprintf(j->path, sizeof(j->path), "%s", path);
    if (!script_decode_args(arg, arg_len, (m & LINUX_SCRIPT_ARGV_NUL_BIT) != 0, j->args, &j->argc)) {
        script_job_free(j);
        return 0;
    }
    j->cwd = script_dup_slice(cwd, cwd_len, 1023u);
    j->sel = script_dup_slice(sel, sel_len, SCRIPT_ENV_MAX);
    if (!script_dup_stdin(stdin_text, stdin_len, &j->stdin_buf, &j->stdin_len)) {
        script_job_free(j);
        return 0;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, script_thread, j) != 0) { script_job_free(j); return 0; }
    pthread_detach(th);
    return 1;
}

uint64_t switchblade_mac_script_read(uint64_t host, uint8_t *b, uint64_t c) {
    (void)host;
    return os_lin_ring_drain(&g_script_ring, b, c, false);
}

// ============================================================================
// Tier 0 Declarative Extensions (manifest reader, exec check, direct-argv runner)
// ============================================================================
#define EXT_LINUX_MANIFEST_MAX (256u * 1024u)
#define EXT_LINUX_MAX_ARGS     64

static bool ext_linux_stat_safe(const struct stat *st) {
    if (!st) return false;
    uid_t uid = getuid();
    gid_t gid = getgid();
    if (st->st_uid != uid && st->st_uid != 0) return false;
    if ((st->st_mode & S_IWOTH) != 0) return false;
    if ((st->st_mode & S_IWGRP) != 0 && st->st_gid != gid && st->st_gid != 0) return false;
    return true;
}

uint64_t switchblade_mac_ext_read_manifest(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap) {
    if (!path || path_len == 0 || path_len >= 4096u || !out || out_cap == 0) return 0;
    char p[4096];
    os_lin_cstr_from_slice(p, sizeof(p), path, path_len);
    int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || !ext_linux_stat_safe(&st) ||
        st.st_size <= 0 || (uint64_t)st.st_size > EXT_LINUX_MANIFEST_MAX || (uint64_t)st.st_size > out_cap) {
        close(fd);
        return 0;
    }
    size_t want = (size_t)st.st_size;
    size_t got = 0;
    while (got < want) {
        ssize_t r = read(fd, out + got, want - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return 0;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    return (uint64_t)got;
}

uint64_t switchblade_mac_ext_verify_app_bundle(const uint8_t *app_path, uint64_t app_len) {
    if (!app_path || app_len == 0 || app_len >= 4096u) return 0;
    char p[4096];
    os_lin_cstr_from_slice(p, sizeof(p), app_path, app_len);
    struct stat st;
    if (lstat(p, &st) != 0 || S_ISLNK(st.st_mode) || !ext_linux_stat_safe(&st)) return 0;
    return (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode)) ? 1u : 0u;
}

static bool ext_linux_resolve_bin(const char *bin, char *out, size_t out_sz) {
    if (!bin || !bin[0] || strcmp(bin, ".") == 0 || strcmp(bin, "..") == 0) return false;
    struct stat st;
    if (strchr(bin, '/') != NULL) {
        if (bin[0] == '~' && bin[1] == '/') {
            const char *home = getenv("HOME");
            if (!home || !home[0]) return false;
            int w = snprintf(out, out_sz, "%s%s", home, bin + 1);
            if (w <= 0 || (size_t)w >= out_sz) return false;
        } else {
            int w = snprintf(out, out_sz, "%s", bin);
            if (w <= 0 || (size_t)w >= out_sz) return false;
        }
        return stat(out, &st) == 0 && S_ISREG(st.st_mode) && access(out, X_OK) == 0;
    }
    const char *env_path = getenv("PATH");
    const char *home = getenv("HOME");
    char aug[4096];
    snprintf(aug, sizeof(aug), "%s%s%s/bin:%s/.local/bin:%s/.cargo/bin:/usr/local/bin:/usr/bin:/bin",
             env_path && env_path[0] ? env_path : "",
             env_path && env_path[0] ? ":" : "",
             home ? home : "", home ? home : "", home ? home : "");
    const char *p = aug;
    while (*p) {
        const char *col = strchr(p, ':');
        size_t l = col ? (size_t)(col - p) : strlen(p);
        if (l > 0 && l + strlen(bin) + 2 < out_sz) {
            memcpy(out, p, l);
            out[l] = '/';
            strcpy(out + l + 1, bin);
            if (stat(out, &st) == 0 && S_ISREG(st.st_mode) && access(out, X_OK) == 0) return true;
        }
        if (!col) break;
        p = col + 1;
    }
    return false;
}

uint64_t switchblade_mac_ext_check_exec(
    const uint8_t *bin, uint64_t bin_len,
    const uint8_t *app_path, uint64_t app_len,
    uint8_t *resolved_out, uint64_t out_cap
) {
    (void)app_path;
    (void)app_len;
    if (!bin || bin_len == 0 || bin_len >= 1024u) return 0;
    char b[1024], found[2048];
    os_lin_cstr_from_slice(b, sizeof(b), bin, bin_len);
    if (!ext_linux_resolve_bin(b, found, sizeof(found))) return 0;
    if (!resolved_out || out_cap == 0) return 1;
    size_t flen = gui2_linux_utf8_floor((const uint8_t *)found, strlen(found), (size_t)out_cap);
    if (flen > 0) memcpy(resolved_out, found, flen);
    return (uint64_t)flen;
}

typedef struct {
    uint64_t host;
    uint64_t mode;
    char     tag[512];
    char    *argv[EXT_LINUX_MAX_ARGS + 1];
    int      argc;
    char    *cwd;
    char    *sel;
    uint8_t *stdin_buf;
    size_t   stdin_len;
} ExtArgvJob;

static void ext_argv_job_free(ExtArgvJob *j) {
    if (!j) return;
    for (int i = 0; i < j->argc; i++) free(j->argv[i]);
    free(j->cwd);
    free(j->sel);
    free(j->stdin_buf);
    free(j);
}

static void *ext_argv_thread(void *arg) {
    ExtArgvJob *j = (ExtArgvJob *)arg;
    char exe[2048];
    if (!ext_linux_resolve_bin(j->argv[0], exe, sizeof(exe))) {
        char msg[600];
        int n = snprintf(msg, sizeof(msg), "Command not found: %s", j->argv[0]);
        size_t mlen = n <= 0 ? 0u : ((size_t)n < sizeof(msg) ? (size_t)n : sizeof(msg) - 1u);
        linux_push_script_rec(j->host, j->mode, 127, j->tag, msg, mlen);
        ext_argv_job_free(j);
        return NULL;
    }
    char *resolved = strdup(exe);
    if (!resolved) {
        linux_push_script_rec(j->host, j->mode, 127, j->tag, "Out of memory", 13u);
        ext_argv_job_free(j);
        return NULL;
    }
    free(j->argv[0]);
    j->argv[0] = resolved;

    Gui2LinuxChildOpts opts = {
        .stdin_buf = j->stdin_buf,
        .stdin_len = j->stdin_len,
        .chdir_script = (j->cwd && j->cwd[0]) ? exe : NULL,
        .cwd = j->cwd,
        .env_arg = "",
        .env_sel = j->sel ? j->sel : "",
        .timeout_ms = strncmp(j->tag, "gif:", 4) == 0 ? 600000 : LINUX_SCRIPT_TIMEOUT_MS,
        .term_grace_ms = LINUX_SCRIPT_KILL_GRACE_MS,
        .merge_stderr = true,
        .drain_to_eof = true,
        .scrub_env = true,
    };
    linux_run_and_push_script(j->host, j->mode, j->tag, j->argv, &opts);
    ext_argv_job_free(j);
    return NULL;
}

uint64_t switchblade_mac_ext_run_argv(
    uint64_t host,
    const uint8_t *tag, uint64_t tag_len,
    const uint8_t *argv_nul, uint64_t argv_len,
    uint64_t mode_code,
    const uint8_t *stdin_text, uint64_t stdin_len,
    const uint8_t *cwd, uint64_t cwd_len,
    const uint8_t *sel, uint64_t sel_len,
    const uint8_t *app_path, uint64_t app_len
) {
    (void)app_path;
    (void)app_len;
    if (gui2_linux_shell_is_headless(host) || tag_len == 0 || tag_len >= 512 || argv_len == 0 || argv_len > SCRIPT_ENV_MAX || cwd_len >= 4096) return 0;
    ExtArgvJob *j = (ExtArgvJob *)calloc(1, sizeof(ExtArgvJob));
    if (!j) return 0;
    j->host = host;
    j->mode = mode_code;
    os_lin_cstr_from_slice(j->tag, sizeof(j->tag), tag, tag_len);
    uint64_t start = 0;
    for (uint64_t i = 0; i <= argv_len && j->argc < EXT_LINUX_MAX_ARGS; i++) {
        if (i == argv_len || argv_nul[i] == 0) {
            if (i == argv_len && start == argv_len) break;
            uint64_t seg_len = i - start;
            char *item = (char *)malloc((size_t)seg_len + 1);
            if (!item) { ext_argv_job_free(j); return 0; }
            if (seg_len > 0) memcpy(item, argv_nul + start, (size_t)seg_len);
            item[seg_len] = 0;
            j->argv[j->argc++] = item;
            start = i + 1;
        }
    }
    if (j->argc == 0 || !j->argv[0][0]) { ext_argv_job_free(j); return 0; }
    j->cwd = script_dup_slice(cwd, cwd_len, 4095u);
    j->sel = script_dup_slice(sel, sel_len, SCRIPT_ENV_MAX);
    if (!script_dup_stdin(stdin_text, stdin_len, &j->stdin_buf, &j->stdin_len)) {
        ext_argv_job_free(j);
        return 0;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, ext_argv_thread, j) != 0) { ext_argv_job_free(j); return 0; }
    pthread_detach(th);
    return 1;
}
