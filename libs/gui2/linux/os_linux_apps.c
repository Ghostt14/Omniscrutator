// Linux .desktop application catalog scanner, launcher, doctor diagnostics, and /proc lifecycle.
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_desktop.h"
#include "os_linux_scope.h"

// ============================================================================
// URL / App launching & .desktop scanning + /proc processes
// ============================================================================
// Undo the Freedesktop Desktop Entry general string-value escapes (\s, \n, \t, \r, \\).
size_t os_lin_unescape_desktop_string(const char *src, char *dst, size_t dst_sz) {
    return os_lin_desktop_unescape_string(src, dst, dst_sz);
}

// Fixed-buffer wrapper around os_lin_parse_desktop_exec_argv_alloc (no Bourne shell).
// Returns 0 with argv[0] = NULL if the parsed arguments do not fit in pool_sz / max_args,
// rather than silently dropping trailing arguments or truncating tokens.
size_t os_lin_parse_desktop_exec_argv_ex(
    const char *exec_line, const char *name, const char *icon, const char *desktop_path,
    char *pool, size_t pool_sz, char **argv, size_t max_args
) {
    if (!argv || max_args == 0u) return 0u;
    argv[0] = NULL;
    if (!exec_line || !pool || pool_sz == 0u) return 0u;
    OsLinExecArgv parsed = { 0 };
    if (!os_lin_parse_desktop_exec_argv_alloc(exec_line, name, icon, desktop_path, &parsed)) return 0u;
    if (parsed.argc + 1u > max_args || parsed.pool_len > pool_sz) {
        os_lin_exec_argv_free(&parsed);
        return 0u;
    }
    if (parsed.pool_len > 0u) memcpy(pool, parsed.pool, parsed.pool_len);
    for (size_t i = 0u; i < parsed.argc; i++) {
        argv[i] = pool + (size_t)(parsed.argv[i] - parsed.pool);
    }
    argv[parsed.argc] = NULL;
    size_t argc = parsed.argc;
    os_lin_exec_argv_free(&parsed);
    return argc;
}

size_t os_lin_parse_desktop_exec_argv(const char *exec_line, char *pool, size_t pool_sz, char **argv, size_t max_args) {
    return os_lin_parse_desktop_exec_argv_ex(exec_line, NULL, NULL, NULL, pool, pool_sz, argv, max_args);
}

static bool linux_desktop_cmd_ok(const char *cmd, const char *cwd,
                                 bool path_override, const char *path_val) {
    if (!cmd || !cmd[0]) return false;
    char buf[4096];
    if (strchr(cmd, '/') != NULL) {
        if (cmd[0] == '/' || !cwd || !cwd[0]) return os_lin_has_cmd(cmd);
        int w = snprintf(buf, sizeof(buf), "%s/%s", cwd, cmd);
        return w > 0 && (size_t)w < sizeof(buf) && os_lin_file_is_regular_exec(buf);
    }
    if (!path_override) return os_lin_has_cmd(cmd);
    char def_path[256];
    if (!path_val) {
        size_t n = confstr(_CS_PATH, def_path, sizeof(def_path));
        path_val = (n > 0u && n <= sizeof(def_path)) ? def_path : "/bin:/usr/bin";
    }
    for (const char *p = path_val; *p; ) {
        const char *col = strchr(p, ':');
        size_t l = col ? (size_t)(col - p) : strlen(p);
        if (l > 0u && l < sizeof(buf)) {
            int w = (p[0] == '/' || !cwd || !cwd[0])
                ? snprintf(buf, sizeof(buf), "%.*s/%s", (int)l, p, cmd)
                : snprintf(buf, sizeof(buf), "%s/%.*s/%s", cwd, (int)l, p, cmd);
            if (w > 0 && (size_t)w < sizeof(buf) && os_lin_file_is_regular_exec(buf)) return true;
        }
        if (!col) break;
        p = col + 1;
    }
    return false;
}

static bool linux_desktop_argv_ok(char *const *argv, size_t argc, const char *work_dir) {
    if (!argv || argc == 0u || !argv[0] || !argv[0][0]) return false;
    char cwd[4096] = { 0 };
    if (work_dir && work_dir[0]) {
        int w = snprintf(cwd, sizeof(cwd), "%s", work_dir);
        if (w <= 0 || (size_t)w >= sizeof(cwd)) return false;
    }
    bool path_override = false;
    const char *path_val = NULL;
    size_t i = 0u;
    for (;;) {
        if (i >= argc || !linux_desktop_cmd_ok(argv[i], cwd, path_override, path_val)) return false;
        const char *sl = strrchr(argv[i], '/');
        const char *base = sl ? sl + 1 : argv[i];
        if (strcmp(base, "env") != 0) return true;
        OsLinEnvStep step;
        if (!os_lin_skip_env_args_ex(argv, argc, &i, &step)) return false;
        if (step.chdir_to) {
            if (!step.chdir_to[0]) return false;
            char next[4096];
            int w = (step.chdir_to[0] == '/' || !cwd[0])
                ? snprintf(next, sizeof(next), "%s", step.chdir_to)
                : snprintf(next, sizeof(next), "%s/%s", cwd, step.chdir_to);
            if (w <= 0 || (size_t)w >= sizeof(next)) return false;
            struct stat st;
            if (stat(next, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
            memcpy(cwd, next, (size_t)w + 1u);
        }
        if (step.path_changed) {
            path_override = true;
            path_val = step.path_value;
        }
    }
}

static bool linux_is_executable_shebang(const char *p, const struct stat *st) {
    if (!p || !st || !S_ISREG(st->st_mode)) return false;
    if ((st->st_mode & 0111) == 0 || access(p, X_OK) != 0) return false;
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    unsigned char hdr[2] = { 0, 0 };
    ssize_t n;
    do {
        n = read(fd, hdr, 2);
    } while (n < 0 && errno == EINTR);
    close(fd);
    return n == 2 && hdr[0] == '#' && hdr[1] == '!';
}

static bool linux_has_appimage_ext(const char *p) {
    if (!p) return false;
    const char *sl = strrchr(p, '/');
    const char *base = sl ? sl + 1 : p;
    size_t blen = strlen(base);
    static const char ext[] = ".appimage";
    const size_t elen = sizeof(ext) - 1u;
    if (blen <= elen) return false;
    const char *tail = base + blen - elen;
    for (size_t i = 0u; i < elen; i++) {
        unsigned char c = (unsigned char)tail[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if (c != (unsigned char)ext[i]) return false;
    }
    return true;
}

// Matches an executable regular file ending in .AppImage (ASCII case-insensitive) whose ELF
// header carries the AppImage Type 1 (AI\x01) or Type 2 (AI\x02) signature at offset 8.
static bool linux_is_executable_appimage(const char *p, const struct stat *st) {
    if (!p || !st || !S_ISREG(st->st_mode)) return false;
    if (!linux_has_appimage_ext(p)) return false;
    if ((st->st_mode & 0111) == 0 || access(p, X_OK) != 0) return false;
    int fd = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat fst;
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || (fst.st_mode & 0111) == 0) {
        close(fd);
        return false;
    }
    unsigned char hdr[11] = { 0 };
    size_t got = 0u;
    while (got < sizeof(hdr)) {
        ssize_t n = read(fd, hdr + got, sizeof(hdr) - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got < sizeof(hdr)) return false;
    return hdr[0] == 0x7fu && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F' &&
           hdr[8] == 'A' && hdr[9] == 'I' && (hdr[10] == 0x01u || hdr[10] == 0x02u);
}

// Detached launcher for xdg-open / gio launch / AppImages that watches up to `watch_ms` (350 ms)
// for immediate non-zero exit (e.g. missing MIME handler or missing libfuse) while keeping
// surviving processes detached with zero zombies. When `exact_path` is non-empty, uses execv so
// PATH is never searched and ENOEXEC never falls back to /bin/sh.
static bool linux_spawn_detached_watched(const char *exact_path, char *const argv[],
                                         const char *work_dir, int watch_ms,
                                         const char *scope_hint) {
    if (!argv || !argv[0] || !argv[0][0]) return false;
    int status_pipe[2];
    if (pipe2(status_pipe, O_CLOEXEC) != 0) return false;
    OsLinScopeGate gate;
    os_lin_scope_gate_open(&gate, scope_hint, argv, 0u, false);

    pid_t mid = fork();
    if (mid < 0) {
        os_lin_scope_gate_close_all(&gate);
        close(status_pipe[0]);
        close(status_pipe[1]);
        return false;
    }
    if (mid == 0) {
        close(status_pipe[0]);
        os_lin_scope_gate_mid_enter(&gate);
        pid_t watcher = fork();
        if (watcher < 0) {
            os_lin_scope_gate_mid_report(&gate, -1);
            uint8_t ok = 0;
            os_lin_write_all_fd(status_pipe[1], &ok, 1);
            close(status_pipe[1]);
            _exit(1);
        }
        if (watcher > 0) {
            os_lin_scope_gate_mid_report(&gate, watcher);
            close(status_pipe[1]);
            _exit(0);
        }
        int sfd = os_lin_move_fd_above_stdio_cloexec(status_pipe[1]);
        int gfd = os_lin_scope_gate_child_take(&gate);
        os_lin_detach_stdio();
        os_lin_scope_gate_child_wait(gfd);

        int exec_pipe[2];
        if (pipe2(exec_pipe, O_CLOEXEC) != 0) {
            uint8_t ok = 0;
            os_lin_write_all_fd(sfd, &ok, 1);
            close(sfd);
            _exit(1);
        }
        pid_t worker = fork();
        if (worker < 0) {
            close(exec_pipe[0]);
            close(exec_pipe[1]);
            uint8_t ok = 0;
            os_lin_write_all_fd(sfd, &ok, 1);
            close(sfd);
            _exit(1);
        }
        if (worker == 0) {
            close(sfd);
            close(exec_pipe[0]);
            int efd = os_lin_move_fd_above_stdio_cloexec(exec_pipe[1]);
            if (work_dir && work_dir[0] && chdir(work_dir) != 0) {
                int err = errno ? errno : ENOENT;
                os_lin_write_all_fd(efd, &err, sizeof(err));
                close(efd);
                _exit(126);
            }
            if (exact_path && exact_path[0]) {
                execv(exact_path, argv);
            } else {
                execvp(argv[0], argv);
            }
            int err = errno ? errno : ENOENT;
            os_lin_write_all_fd(efd, &err, sizeof(err));
            close(efd);
            _exit(127);
        }

        close(exec_pipe[1]);
        int exec_err = 0;
        ssize_t enr;
        do {
            enr = read(exec_pipe[0], &exec_err, sizeof(exec_err));
        } while (enr < 0 && errno == EINTR);
        close(exec_pipe[0]);
        if (enr != 0 || exec_err != 0) {
            int wst = 0;
            (void)os_lin_waitpid_nointr(worker, &wst, 0);
            uint8_t ok = 0;
            os_lin_write_all_fd(sfd, &ok, 1);
            close(sfd);
            _exit(0);
        }

        uint64_t deadline_ns = os_lin_mono_ns() + (uint64_t)(watch_ms > 0 ? watch_ms : 0) * 1000000uLL;
        uint8_t ok = 1u;
        for (;;) {
            int wst = 0;
            pid_t wp = os_lin_waitpid_nointr(worker, &wst, WNOHANG);
            if (wp == worker) {
                ok = (WIFEXITED(wst) && WEXITSTATUS(wst) == 0) ? 1u : 0u;
                break;
            }
            if (wp < 0) {
                ok = 0u;
                break;
            }
            uint64_t now = os_lin_mono_ns();
            if (now >= deadline_ns) {
                ok = 1u;
                break;
            }
            uint64_t rem_ns = deadline_ns - now;
            uint64_t step_ns = rem_ns < 5000000uLL ? rem_ns : 5000000uLL;
            struct timespec req = {
                .tv_sec = (time_t)(step_ns / 1000000000uLL),
                .tv_nsec = (long)(step_ns % 1000000000uLL),
            };
            (void)nanosleep(&req, NULL);
        }
        os_lin_write_all_fd(sfd, &ok, 1);
        close(sfd);
        _exit(0);
    }

    close(status_pipe[1]);
    os_lin_scope_gate_parent_enter(&gate);
    int mid_st = -1;
    pid_t wr = os_lin_waitpid_nointr(mid, &mid_st, 0);
    bool mid_ok = (wr == mid && WIFEXITED(mid_st) && WEXITSTATUS(mid_st) == 0);
    (void)os_lin_scope_gate_parent_finish(&gate, mid_ok);
    uint8_t ok = 0;
    struct pollfd pfd = { .fd = status_pipe[0], .events = POLLIN };
    int poll_timeout = (watch_ms > 0 ? watch_ms : 0) + 150;
    int pr;
    do {
        pr = poll(&pfd, 1, poll_timeout);
    } while (pr < 0 && errno == EINTR);
    if (pr > 0) {
        ssize_t nr;
        do {
            nr = read(status_pipe[0], &ok, 1);
        } while (nr < 0 && errno == EINTR);
        if (nr != 1) ok = 0;
    }
    close(status_pipe[0]);
    return mid_ok && ok == 1u;
}

// Match macOS and Windows: reject empty, NUL-containing, truncated-UTF-8, or >=4096-byte URLs
// instead of silently shortening them before passing to xdg-open / gio.
#define OS_LIN_OPEN_URL_MAX_BYTES 4096u

uint64_t switchblade_mac_open_url(const uint8_t *url, uint64_t url_len) {
    if (!url || url_len == 0 || url_len >= OS_LIN_OPEN_URL_MAX_BYTES) return 0u;
    if (memchr(url, '\0', (size_t)url_len) != NULL) return 0u;
    if (gui2_linux_utf8_floor(url, (size_t)url_len, (size_t)url_len) != (size_t)url_len) return 0u;
    char u[OS_LIN_OPEN_URL_MAX_BYTES];
    memcpy(u, url, (size_t)url_len);
    u[url_len] = '\0';
    if (os_lin_debug_on()) fprintf(stderr, "[switchblade] open_url: %s\n", u);
    if (os_lin_has_cmd("xdg-open")) {
        char *argv[] = { (char *)"xdg-open", u, NULL };
        return linux_spawn_detached_watched(NULL, argv, NULL, 350, "xdg-open") ? 1u : 0u;
    }
    if (os_lin_has_cmd("gio")) {
        char *argv[] = { (char *)"gio", (char *)"open", u, NULL };
        return linux_spawn_detached_watched(NULL, argv, NULL, 350, "gio-open") ? 1u : 0u;
    }
    return 0u;
}

uint64_t switchblade_mac_open_app_url(const uint8_t *path, uint64_t path_len) {
    char p[1024]; os_lin_cstr_from_slice(p, sizeof(p), path, path_len);
    if (!p[0]) return 0u;
    char *exec_line = NULL;
    bool exec_too_long = false;
    char try_exec[512] = { 0 };
    char work_dir[1024] = { 0 };
    char app_name[256] = { 0 };
    int app_name_rank = 0;
    char app_icon[256] = { 0 };
    int app_icon_rank = 0;
    bool in_terminal = false;
    bool dbus_activatable = false;
    size_t plen = strlen(p);
    if (plen > 8 && strcmp(p + plen - 8, ".desktop") == 0) {
        FILE *f = fopen(p, "r");
        if (!f) return 0u;
        char *line = NULL;
        size_t line_cap = 0u;
        ssize_t nread;
        bool in_entry = false;
        OsLinDesktopLocale loc;
        os_lin_desktop_locale_from_env(&loc);
        while ((nread = getline(&line, &line_cap, f)) >= 0) {
            size_t ll = (size_t)nread;
            while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) line[--ll] = 0;
            if (line[0] == '[') { in_entry = (strcmp(line, "[Desktop Entry]") == 0); continue; }
            if (!in_entry) continue;
            const char *key = NULL, *val = NULL;
            if (!gui2_linux_desktop_split_kv(line, &key, &val)) continue;
            if (strcmp(key, "Exec") == 0 && !exec_line && !exec_too_long && val[0]) {
                if (strlen(val) > OS_LIN_DESKTOP_EXEC_MAX_BYTES) exec_too_long = true;
                else { exec_line = strdup(val); if (!exec_line) exec_too_long = true; }
            } else if (strcmp(key, "TryExec") == 0 && !try_exec[0]) {
                (void)os_lin_unescape_desktop_string(val, try_exec, sizeof(try_exec));
            } else if (strcmp(key, "Path") == 0 && !work_dir[0]) {
                (void)os_lin_unescape_desktop_string(val, work_dir, sizeof(work_dir));
            } else if (os_lin_desktop_pick_localized(key, "Name", val, &loc, &app_name_rank, app_name, sizeof(app_name))) {
                // Handled by locale precedence.
            } else if (os_lin_desktop_pick_localized(key, "Icon", val, &loc, &app_icon_rank, app_icon, sizeof(app_icon))) {
                // Handled by locale precedence.
            } else if (strcmp(key, "Terminal") == 0 && strcmp(val, "true") == 0) {
                in_terminal = true;
            } else if (strcmp(key, "DBusActivatable") == 0 && strcmp(val, "true") == 0) {
                dbus_activatable = true;
            }
        }
        free(line);
        fclose(f);
        if (os_lin_debug_on()) {
            fprintf(stderr, "[switchblade] open_app: path=%s terminal=%d exec=%s\n",
                    p, in_terminal ? 1 : 0, exec_line ? exec_line : "");
        }
        if (exec_too_long || (try_exec[0] && !os_lin_has_cmd(try_exec))) {
            free(exec_line);
            return 0u;
        }
        if (work_dir[0]) {
            struct stat wd_st;
            if (stat(work_dir, &wd_st) != 0 || !S_ISDIR(wd_st.st_mode)) {
                free(exec_line);
                return 0u;
            }
        }
        if (exec_line) {
            OsLinExecArgv parsed = { 0 };
            bool ok = os_lin_parse_desktop_exec_argv_alloc(exec_line, app_name, app_icon, p, &parsed);
            free(exec_line);
            if (!ok || !linux_desktop_argv_ok(parsed.argv, parsed.argc, work_dir) ||
                (in_terminal && !os_lin_has_terminal())) {
                os_lin_exec_argv_free(&parsed);
                return 0u;
            }
            bool spawned = os_lin_spawn_detached_exec_scoped(NULL, parsed.argv, work_dir, in_terminal, parsed.argc, p);
            os_lin_exec_argv_free(&parsed);
            return spawned ? 1u : 0u;
        }
        if (p[0] != '-' && os_lin_has_cmd("gio")) {
            char *gio_argv[] = { (char *)"gio", (char *)"launch", p, NULL };
            return linux_spawn_detached_watched(NULL, gio_argv, work_dir, 350, p) ? 1u : 0u;
        }
        char dbus_id[256];
        if (dbus_activatable && os_lin_has_cmd("gtk-launch") &&
            os_lin_desktop_path_dbus_id(p, dbus_id, sizeof(dbus_id))) {
            char *gtk_argv[] = { (char *)"gtk-launch", dbus_id, NULL };
            return linux_spawn_detached_watched(NULL, gtk_argv, work_dir, 350, p) ? 1u : 0u;
        }
        return 0u;
    }

    if (os_lin_debug_on()) {
        fprintf(stderr, "[switchblade] open_app: path=%s\n", p);
    }
    if (strstr(p, "://") == NULL) {
        struct stat st;
        if (stat(p, &st) != 0) return 0u;
        if (linux_is_executable_shebang(p, &st)) {
            char *argv[] = { p, NULL };
            return os_lin_spawn_detached_exec_scoped(p, argv, NULL, false, 1u, p) ? 1u : 0u;
        }
        if (linux_is_executable_appimage(p, &st)) {
            char *argv[] = { p, NULL };
            return linux_spawn_detached_watched(p, argv, NULL, 350, p) ? 1u : 0u;
        }
    }
    if (!os_lin_has_cmd("xdg-open")) return 0u;
    char *xdg_argv[] = { (char *)"xdg-open", p, NULL };
    return linux_spawn_detached_watched(NULL, xdg_argv, NULL, 350, "xdg-open") ? 1u : 0u;
}

static void linux_apps_add_dir(Gui2LinuxAppDir *dirs, int *nd, int max_d,
                               const char *dir, int prio, bool existing_only) {
    if (!dir || dir[0] != '/' || *nd >= max_d) return;
    if (strlen(dir) >= sizeof(dirs[0].dir)) return;
    if (existing_only) {
        struct stat st;
        if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    }
    for (int i = 0; i < *nd; i++) {
        if (strcmp(dirs[i].dir, dir) == 0) return;
    }
    snprintf(dirs[*nd].dir, sizeof(dirs[*nd].dir), "%s", dir);
    dirs[*nd].prio = prio;
    (*nd)++;
}

static void linux_apps_add_joined(Gui2LinuxAppDir *dirs, int *nd, int max_d,
                                  const char *base, size_t base_len, const char *suffix,
                                  int prio, bool existing_only) {
    if (!base || base_len == 0 || base[0] != '/') return;
    while (base_len > 1u && base[base_len - 1u] == '/') base_len--;
    char tmp[1024];
    int w = (base_len == 1u)
        ? snprintf(tmp, sizeof(tmp), "/%s", suffix)
        : snprintf(tmp, sizeof(tmp), "%.*s/%s", (int)base_len, base, suffix);
    if (w <= 0 || (size_t)w >= sizeof(tmp)) return;
    linux_apps_add_dir(dirs, nd, max_d, tmp, prio, existing_only);
}

int gui2_linux_collect_app_dirs(const char *home_override, bool existing_only,
                                Gui2LinuxAppDir *dirs, int max_dirs) {
    if (!dirs || max_dirs <= 0) return 0;
    int nd = 0;
    const char *home = (home_override && home_override[0]) ? home_override : getenv("HOME");
    const char *xdg_home = getenv("XDG_DATA_HOME");
    if (xdg_home && xdg_home[0] == '/') {
        linux_apps_add_joined(dirs, &nd, max_dirs, xdg_home, strlen(xdg_home), "applications", 3, existing_only);
    } else if (home && home[0] == '/') {
        linux_apps_add_joined(dirs, &nd, max_dirs, home, strlen(home), ".local/share/applications", 3, existing_only);
    }
    const char *xdg_dirs = getenv("XDG_DATA_DIRS");
    if (!xdg_dirs || !xdg_dirs[0]) xdg_dirs = "/usr/local/share:/usr/share";
    const char *xp = xdg_dirs;
    while (*xp) {
        const char *col = strchr(xp, ':');
        size_t l = col ? (size_t)(col - xp) : strlen(xp);
        if (l > 0 && xp[0] == '/') {
            linux_apps_add_joined(dirs, &nd, max_dirs, xp, l, "applications", 2, existing_only);
        }
        if (!col) break;
        xp = col + 1;
    }
    if (xdg_home && xdg_home[0] == '/') {
        linux_apps_add_joined(dirs, &nd, max_dirs, xdg_home, strlen(xdg_home),
                              "flatpak/exports/share/applications", 2, existing_only);
    } else if (home && home[0] == '/') {
        linux_apps_add_joined(dirs, &nd, max_dirs, home, strlen(home),
                              ".local/share/flatpak/exports/share/applications", 2, existing_only);
    }
    linux_apps_add_dir(dirs, &nd, max_dirs, "/var/lib/flatpak/exports/share/applications", 2, existing_only);
    linux_apps_add_dir(dirs, &nd, max_dirs, "/usr/local/share/applications", 2, existing_only);
    linux_apps_add_dir(dirs, &nd, max_dirs, "/usr/share/applications", 1, existing_only);
    linux_apps_add_dir(dirs, &nd, max_dirs, "/var/lib/snapd/desktop/applications", 1, existing_only);
    return nd;
}

// One TSV field: tabs/CR/LF become spaces (the wire format is line oriented).
// Keywords list separators are already turned into spaces while unescaping so literal '\;' stays ';'.
static void linux_tsv_field(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    size_t o = 0;
    if (!src) src = "";
    for (size_t i = 0; src[i] && o + 1u < cap; i++) {
        char ch = src[i];
        if (ch == '\t' || ch == '\n' || ch == '\r') ch = ' ';
        dst[o++] = ch;
    }
    dst[o] = 0;
}

static size_t linux_apps_append(
    uint8_t *buf, size_t cap, size_t off,
    const char *full, const char *canon, const char *parent, const char *desktop_id,
    const char *name, const char *generic, const char *keywords, int prio,
    bool has_icon, bool is_running, long long mtime_s
) {
    if (off >= cap) return off;
    char f_name[512], f_generic[512], f_kws[1024];
    linux_tsv_field(f_name, sizeof(f_name), name);
    linux_tsv_field(f_generic, sizeof(f_generic), generic);
    linux_tsv_field(f_kws, sizeof(f_kws), keywords);
    int w = snprintf(
        (char *)buf + off, cap - off, "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%d\t%d\t%d\t%lld\n",
        full, canon, parent, desktop_id, f_name, f_generic, f_kws, prio,
        has_icon ? 1 : 0, is_running ? 1 : 0, mtime_s
    );
    if (w > 0 && (size_t)w < cap - off) return off + (size_t)w;
    return off;
}

typedef struct {
    dev_t dev;
    ino_t ino;
} DesktopDirIno;

static bool walk_desktop_rec(
    const char *dir, const char *prefix, int depth,
    DesktopDirIno *anc, int *dirs_left,
    OsLinDesktopVisitFn fn, void *ctx
) {
    DIR *d = opendir(dir);
    if (!d) return true;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char full[1024];
        int fl = snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        if (fl <= 0 || (size_t)fl >= sizeof(full)) continue;
        char rel_id[512];
        int rl = prefix[0]
            ? snprintf(rel_id, sizeof(rel_id), "%s-%s", prefix, de->d_name)
            : snprintf(rel_id, sizeof(rel_id), "%s", de->d_name);
        if (rl <= 0 || (size_t)rl >= sizeof(rel_id)) continue;
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth >= OS_LIN_APP_SCAN_MAX_DEPTH || *dirs_left <= 0) continue;
            bool loop = false;
            for (int k = 0; k <= depth; k++) {
                if (anc[k].dev == st.st_dev && anc[k].ino == st.st_ino) { loop = true; break; }
            }
            if (loop) continue;
            (*dirs_left)--;
            anc[depth + 1] = (DesktopDirIno){ .dev = st.st_dev, .ino = st.st_ino };
            if (!walk_desktop_rec(full, rel_id, depth + 1, anc, dirs_left, fn, ctx)) {
                closedir(d);
                return false;
            }
            continue;
        }
        size_t nl = strlen(de->d_name);
        if (S_ISREG(st.st_mode) && nl > 8u && strcmp(de->d_name + nl - 8u, ".desktop") == 0) {
            if (!fn(full, rel_id, (size_t)rl, &st, ctx)) {
                closedir(d);
                return false;
            }
        }
    }
    closedir(d);
    return true;
}

// Recursively visits .desktop files under an XDG applications/ directory up to
// OS_LIN_APP_SCAN_MAX_DEPTH, skipping symlink loops and forming the Freedesktop
// desktop-file ID by replacing '/' with '-' (e.g. wine/Programs/Foo.desktop -> wine-Programs-Foo.desktop).
bool os_lin_walk_desktop_dir(const char *root_dir, OsLinDesktopVisitFn fn, void *ctx) {
    if (!root_dir || !root_dir[0] || !fn) return true;
    struct stat rst;
    if (stat(root_dir, &rst) != 0 || !S_ISDIR(rst.st_mode)) return true;
    DesktopDirIno anc[OS_LIN_APP_SCAN_MAX_DEPTH + 1];
    anc[0] = (DesktopDirIno){ .dev = rst.st_dev, .ino = rst.st_ino };
    int dirs_left = OS_LIN_APP_SCAN_MAX_DIRS;
    return walk_desktop_rec(root_dir, "", 0, anc, &dirs_left, fn, ctx);
}

typedef struct {
    uint8_t             *buf;
    size_t               cap;
    size_t               off;
    uint32_t             found;
    const char          *root_dir;
    int                  prio;
    const char          *cur_desktop;
    OsLinDesktopLocale   locale;
    const OsLinProcName *procs;
    size_t               nprocs;
    OsLinDesktopIdSet    seen_ids;
} AppScanCtx;

static bool scan_app_visit(const char *full, const char *file_id, size_t file_id_len,
                           const struct stat *st, void *ud) {
    AppScanCtx *c = (AppScanCtx *)ud;
    uint64_t id_hash = os_lin_fnv1a_bytes((const uint8_t *)file_id, file_id_len);
    OsLinDesktopIdStatus id_st = os_lin_desktop_id_set_add(&c->seen_ids, id_hash);
    if (id_st == OS_LIN_DESKTOP_ID_SEEN) return true;
    if (id_st == OS_LIN_DESKTOP_ID_FULL) return false; // fail closed so unrecorded masks cannot leak
    FILE *f = fopen(full, "r");
    if (!f) return true;
    char line[1024];
    char name[256] = { 0 }, generic[256] = { 0 }, keywords[1024] = { 0 }, icon[256] = { 0 }, try_exec[512] = { 0 };
    int name_rank = 0, generic_rank = 0, keywords_rank = 0, icon_rank = 0;
    char only_in[256] = { 0 }, not_in[256] = { 0 }, exec_line[512] = { 0 }, wm_class[128] = { 0 };
    bool nodisp = false, has_exec = false, dbus_act = false, has_only_in = false, bad_type = false, in_entry = false;
    while (os_lin_desktop_read_line(f, line, sizeof(line))) {
        if (line[0] == '[') { in_entry = (strcmp(line, "[Desktop Entry]") == 0); continue; }
        if (!in_entry) continue;
        const char *key = NULL, *val = NULL;
        if (!gui2_linux_desktop_split_kv(line, &key, &val)) continue;
        if (os_lin_desktop_pick_localized(key, "Name", val, &c->locale, &name_rank, name, sizeof(name))) {}
        else if (os_lin_desktop_pick_localized(key, "GenericName", val, &c->locale, &generic_rank, generic, sizeof(generic))) {}
        else if (os_lin_desktop_pick_localized_list(key, "Keywords", val, &c->locale, &keywords_rank, keywords, sizeof(keywords), ' ')) {}
        else if (os_lin_desktop_pick_localized(key, "Icon", val, &c->locale, &icon_rank, icon, sizeof(icon))) {}
        else if (strcmp(key, "Exec") == 0 && val[0]) {
            has_exec = true;
            if (!exec_line[0]) snprintf(exec_line, sizeof(exec_line), "%s", val);
        }
        else if (strcmp(key, "StartupWMClass") == 0 && !wm_class[0]) snprintf(wm_class, sizeof(wm_class), "%s", val);
        else if (strcmp(key, "TryExec") == 0 && !try_exec[0]) (void)os_lin_unescape_desktop_string(val, try_exec, sizeof(try_exec));
        else if (strcmp(key, "DBusActivatable") == 0 && strcmp(val, "true") == 0) dbus_act = true;
        else if (strcmp(key, "OnlyShowIn") == 0 && !has_only_in) { has_only_in = true; snprintf(only_in, sizeof(only_in), "%s", val); }
        else if (strcmp(key, "NotShowIn") == 0 && !not_in[0]) snprintf(not_in, sizeof(not_in), "%s", val);
        else if (strcmp(key, "Type") == 0 && strcmp(val, "Application") != 0) bad_type = true;
        else if ((strcmp(key, "NoDisplay") == 0 || strcmp(key, "Hidden") == 0) && strcmp(val, "true") == 0) nodisp = true;
    }
    fclose(f);
    bool dbus_ok = dbus_act && file_id_len > 8u && os_lin_is_valid_dbus_name(file_id, file_id_len - 8u);
    if (nodisp || bad_type || !name[0] || (!has_exec && !dbus_ok)) return true;
    if (!os_lin_desktop_should_show(has_only_in, only_in, not_in, c->cur_desktop)) return true;
    if (try_exec[0] && !os_lin_has_cmd(try_exec)) return true;

    char desktop_id[256];
    size_t dl = file_id_len - 8u;
    if (dl >= sizeof(desktop_id)) dl = sizeof(desktop_id) - 1u;
    memcpy(desktop_id, file_id, dl);
    desktop_id[dl] = 0;

    char canon[4096];
    if (!realpath(full, canon)) snprintf(canon, sizeof(canon), "%s", full);

    long long mtime_s = st ? (long long)st->st_mtime : 0LL;
    bool is_running = false;
    if (c->nprocs > 0u) {
        OsLinAppTarget tgt;
        os_lin_parse_exec_target(exec_line, wm_class, &tgt);
        is_running = os_lin_any_proc_matches_target(c->procs, c->nprocs, &tgt);
    }
    c->off = linux_apps_append(
        c->buf, c->cap, c->off, full, canon, c->root_dir, desktop_id,
        name, generic, keywords, c->prio, icon[0] != 0, is_running, mtime_s
    );
    c->found++;
    return c->off + 1024u < c->cap;
}

// Scans XDG_DATA_HOME, XDG_DATA_DIRS, flatpak, and snap .desktop directories into the 11-column TSV:
//   full\tcanon\tparent\tdesktop_id\tname\tgeneric\tkeywords\tprio\thas_icon\trunning\tmtime
uint64_t gui2_linux_scan_apps_buf(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    Gui2LinuxAppDir dirs[GUI2_LINUX_MAX_APP_DIRS];
    int nd = gui2_linux_collect_app_dirs(NULL, true, dirs, GUI2_LINUX_MAX_APP_DIRS);

    OsLinProcName *procs = (OsLinProcName *)malloc(512u * sizeof(OsLinProcName));
    size_t nprocs = procs ? os_lin_collect_running_procs("/proc", geteuid(), getpid(), procs, 512u) : 0u;

    // Track seen desktop-file-ids in precedence order so a user Hidden=true/NoDisplay=true masks system entries.
    AppScanCtx ctx = {
        .buf = buf, .cap = (size_t)cap, .cur_desktop = getenv("XDG_CURRENT_DESKTOP"),
        .procs = procs, .nprocs = nprocs,
    };
    os_lin_desktop_locale_from_env(&ctx.locale);
    for (int di = 0; di < nd; di++) {
        ctx.root_dir = dirs[di].dir;
        ctx.prio = dirs[di].prio;
        if (!os_lin_walk_desktop_dir(dirs[di].dir, scan_app_visit, &ctx)) break;
    }
    os_lin_desktop_id_set_free(&ctx.seen_ids);
    free(procs);
    if (os_lin_debug_on()) fprintf(stderr, "[switchblade] scan_apps: dirs=%d apps=%u bytes=%zu\n", nd, ctx.found, ctx.off);
    return (uint64_t)ctx.off;
}

void gui2_linux_run_doctor(void) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    const char *xdg = getenv("XDG_DATA_DIRS");
    const char *term = getenv("TERMINAL");
    const char *rt = getenv("XDG_RUNTIME_DIR");
    printf("switchblade linux doctor\n");
    printf("  WAYLAND_DISPLAY : %s\n", (wl && wl[0]) ? wl : "(unset)");
    printf("  DISPLAY         : %s\n", (x11 && x11[0]) ? x11 : "(unset)");
    printf("  XDG_RUNTIME_DIR : %s\n", (rt && rt[0]) ? rt : "(unset)");
    printf("  XDG_DATA_DIRS   : %s\n", (xdg && xdg[0]) ? xdg : "(default /usr/local/share:/usr/share)");
    printf("  TERMINAL        : %s\n", (term && term[0]) ? term : "(unset)");
    printf("  tools           : gio=%d xdg-open=%d wl-copy=%d wtype=%d xclip=%d xdotool=%d\n",
           os_lin_has_cmd("gio") ? 1 : 0, os_lin_has_cmd("xdg-open") ? 1 : 0,
           os_lin_has_cmd("wl-copy") ? 1 : 0, os_lin_has_cmd("wtype") ? 1 : 0,
           os_lin_has_cmd("xclip") ? 1 : 0, os_lin_has_cmd("xdotool") ? 1 : 0);
    uint8_t *buf = (uint8_t *)malloc(131072u);
    if (!buf) return;
    uint64_t n = gui2_linux_scan_apps_buf(buf, 131072u);
    buf[n < 131072u ? n : 131071u] = 0;
    uint32_t total = 0, icons_ok = 0, shown = 0;
    char *p = (char *)buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        if (*p) {
            total++;
            char *t1 = strchr(p, '\t');
            if (t1) *t1 = 0;
            char resolved[768] = { 0 };
            bool has_ic = gui2_linux_find_desktop_icon(p, resolved, sizeof(resolved));
            if (has_ic) icons_ok++;
            if (shown < 12) {
                printf("  app[%2u] %s -> icon=%s\n", shown, p, has_ic ? resolved : "(fallback tile)");
                shown++;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    printf("  summary         : %u apps scanned, %u/%u resolved real SVG/PNG icons\n", total, icons_ok, total);
    fflush(stdout);
    free(buf);
}

uint64_t switchblade_mac_scan_apps(const uint8_t *cache_path, uint64_t cache_len, uint8_t *buf, uint64_t cap) {
    (void)cache_path; (void)cache_len;
    return gui2_linux_scan_apps_buf(buf, cap);
}

uint64_t switchblade_mac_quicklook(uint64_t host, const uint8_t *p, uint64_t pl) { (void)host; return switchblade_mac_open_url(p, pl); }

uint64_t switchblade_mac_apps_for_file(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap) {
    (void)path; (void)path_len; (void)out; (void)out_cap;
    return 0u;
}

uint64_t switchblade_mac_open_file_with(const uint8_t *file_path, uint64_t file_len, const uint8_t *app_path, uint64_t app_len) {
    (void)file_path; (void)file_len; (void)app_path; (void)app_len;
    return 0u;
}
