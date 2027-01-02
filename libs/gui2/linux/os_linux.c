// Core Linux process/spawn utilities, thread-safe string rings, private file I/O, and macOS stubs.
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_desktop.h"
#include "os_linux_motion.h"
#include "os_linux_theme.h"
#include "os_linux_term.h"
#include "os_linux_scope.h"

bool gui2_linux_has_cmd(const char *cmd) {
    if (!cmd || !cmd[0]) return false;
    if (strchr(cmd, '/') != NULL) return os_lin_file_is_regular_exec(cmd);
    const char *path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    const char *home = getenv("HOME");
    char buf[1024];
    const char *p = path;
    while (*p) {
        const char *col = strchr(p, ':');
        size_t l = col ? (size_t)(col - p) : strlen(p);
        if (l > 0) {
            int w = -1;
            if (p[0] == '~' && (l == 1u || p[1] == '/') && home && home[0]) {
                w = snprintf(buf, sizeof(buf), "%s%.*s/%s", home, (int)(l - 1u), p + 1, cmd);
            } else if (p[0] == '/') {
                w = snprintf(buf, sizeof(buf), "%.*s/%s", (int)l, p, cmd);
            }
            if (w > 0 && (size_t)w < sizeof(buf) && os_lin_file_is_regular_exec(buf)) return true;
        }
        if (!col) break;
        p = col + 1;
    }
    return false;
}

// AppImage's type2-runtime exports ARGV0, which zsh uses as argv[0] for every external command.
// Clear ARGV0 once at startup (covering std.sys.Process children too); keep APPIMAGE in the parent
// because the updater checks it, and strip the AppImage runtime vars from forked external children.
__attribute__((constructor))
static void os_lin_clear_appimage_argv0(void) {
    unsetenv("ARGV0");
}

static void os_lin_strip_appimage_env(void) {
    unsetenv("ARGV0");
    unsetenv("APPIMAGE");
    unsetenv("APPDIR");
    unsetenv("OWD");
}

void os_lin_detach_stdio(void) {
    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    os_lin_strip_appimage_env();
    setsid();
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, 0); dup2(devnull, 1); dup2(devnull, 2);
        if (devnull > 2) close(devnull);
    }
}

// Double-fork detached launcher: intermediate child exits immediately and is reaped via waitpid so
// SIGCHLD stays SIG_DFL process-wide with zero zombies and zero frame-thread stalls.
// Returns 0 in the detached grandchild, 1 in the parent on success, -1 on failure.
int gui2_linux_fork_detached(void) {
    pid_t mid = fork();
    if (mid < 0) return -1;
    if (mid == 0) {
        pid_t grand = fork();
        if (grand < 0) _exit(1);
        if (grand > 0) _exit(0);
        os_lin_detach_stdio();
        return 0;
    }
    int st = -1;
    pid_t wr = os_lin_waitpid_nointr(mid, &st, 0);
    return (wr == mid && WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 1 : -1;
}

bool gui2_linux_spawn_detached(char *const argv[]) {
    if (!argv || !argv[0]) return false;
    int r = gui2_linux_fork_detached();
    if (r == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    return r > 0;
}

static void script_chdir_target(const char *script_path, const char *cwd) {
    char expanded[2048];
    const char *cand = NULL;
    if (cwd && cwd[0]) {
        if (cwd[0] == '~' && (cwd[1] == '\0' || cwd[1] == '/')) {
            const char *home = getenv("HOME");
            if (home && home[0]) {
                int w = snprintf(expanded, sizeof(expanded), "%s%s", home, cwd + 1);
                if (w > 0 && (size_t)w < sizeof(expanded)) cand = expanded;
            }
        } else {
            cand = cwd;
        }
        struct stat st;
        if (cand && stat(cand, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (chdir(cand) == 0) return;
        }
    }
    if (!script_path) return;
    const char *slash = strrchr(script_path, '/');
    if (slash && slash > script_path) {
        size_t dlen = (size_t)(slash - script_path);
        if (dlen < sizeof(expanded)) {
            memcpy(expanded, script_path, dlen);
            expanded[dlen] = '\0';
            if (chdir(expanded) != 0) { /* best-effort: a failed chdir is non-fatal */ }
        }
    }
}

static void os_lin_stop_timed_out(pid_t pid, int grace_ms, int *status_out) {
    if (grace_ms > 0) {
        (void)kill(pid, SIGTERM);
        uint64_t end_ns = os_lin_mono_ns() + (uint64_t)grace_ms * 1000000uLL;
        for (;;) {
            pid_t wp = os_lin_waitpid_nointr(pid, status_out, WNOHANG);
            if (wp == pid || wp < 0) return;
            if (os_lin_mono_ns() >= end_ns) break;
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000L };
            nanosleep(&ts, NULL);
        }
    }
    (void)kill(pid, SIGKILL);
    (void)os_lin_waitpid_nointr(pid, status_out, 0);
}

size_t gui2_linux_run_child(
    char *const argv[],
    const Gui2LinuxChildOpts *opts,
    char *out,
    size_t cap,
    int *out_exit_code
) {
    if (out_exit_code) *out_exit_code = 127;
    if (opts && opts->out_timed_out) *opts->out_timed_out = false;
    if (out && cap > 0) out[0] = '\0';
    if (!argv || !argv[0] || !out || cap == 0) return 0;

    Gui2LinuxChildOpts def = { 0 };
    const Gui2LinuxChildOpts *o = opts ? opts : &def;
    bool has_stdin = (o->stdin_buf != NULL && o->stdin_len > 0);

    int pfd[2];
    if (pipe(pfd) != 0) return 0;
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

    int in_pfd[2] = { -1, -1 };
    if (has_stdin) {
        if (pipe(in_pfd) != 0) {
            close(pfd[0]);
            close(pfd[1]);
            return 0;
        }
        (void)fcntl(in_pfd[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(in_pfd[1], F_SETFD, FD_CLOEXEC);
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        if (has_stdin) { close(in_pfd[0]); close(in_pfd[1]); }
        return 0;
    }
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        close(pfd[0]);
        if (dup2(pfd[1], STDOUT_FILENO) < 0) _exit(127);
        if (o->merge_stderr) {
            if (dup2(pfd[1], STDERR_FILENO) < 0) _exit(127);
        } else {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                (void)dup2(dn, STDERR_FILENO);
                if (dn > STDERR_FILENO) close(dn);
            }
        }
        close(pfd[1]);
        if (has_stdin) {
            close(in_pfd[1]);
            if (dup2(in_pfd[0], STDIN_FILENO) < 0) _exit(127);
            close(in_pfd[0]);
        } else {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) {
                (void)dup2(dn, STDIN_FILENO);
                if (dn > STDIN_FILENO) close(dn);
            }
        }
        if ((o->cwd && o->cwd[0]) || (o->chdir_script && o->chdir_script[0])) {
            script_chdir_target(o->chdir_script, o->cwd);
        }
        if (o->scrub_env) os_lin_scrub_child_env();
        if (o->env_arg) {
            if (o->env_arg[0]) setenv("SWITCHBLADE_ARG", o->env_arg, 1);
            else unsetenv("SWITCHBLADE_ARG");
        }
        if (o->env_sel) {
            if (o->env_sel[0]) setenv("SWITCHBLADE_SELECTION", o->env_sel, 1);
            else unsetenv("SWITCHBLADE_SELECTION");
        }
        if (o->force_c_locale) setenv("LC_ALL", "C", 1);
        os_lin_strip_appimage_env();
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    (void)fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    int in_wfd = -1;
    size_t in_off = 0;
    if (has_stdin) {
        close(in_pfd[0]);
        in_wfd = in_pfd[1];
        (void)fcntl(in_wfd, F_SETFL, O_NONBLOCK);
    }

    uint64_t deadline_ns = (o->timeout_ms > 0) ? (os_lin_mono_ns() + (uint64_t)o->timeout_ms * 1000000uLL) : 0uLL;
    size_t got = 0;
    int status = -1;
    bool reaped = false, eof_seen = false, cap_full = false, timed_out = false;
    char sink[4096];

    for (;;) {
        if (in_wfd >= 0) {
            while (in_off < o->stdin_len) {
                size_t rem = o->stdin_len - in_off;
                ssize_t w = write(in_wfd, o->stdin_buf + in_off, rem > 16384u ? 16384u : rem);
                if (w > 0) {
                    in_off += (size_t)w;
                } else if (w < 0 && errno == EINTR) {
                    continue;
                } else {
                    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                    close(in_wfd);
                    in_wfd = -1;
                    break;
                }
            }
            if (in_wfd >= 0 && in_off >= o->stdin_len) {
                close(in_wfd);
                in_wfd = -1;
            }
        }

        for (;;) {
            char *dst = NULL;
            size_t want = 0;
            if (got + 1u < cap) {
                dst = out + got;
                want = cap - 1u - got;
            } else if (o->drain_to_eof) {
                dst = sink;
                want = sizeof(sink);
            } else {
                cap_full = true;
                break;
            }
            ssize_t r = read(pfd[0], dst, want);
            if (r > 0) {
                if (dst != sink) got += (size_t)r;
            } else if (r == 0) {
                eof_seen = true;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) eof_seen = true;
                break;
            }
        }

        if (eof_seen || cap_full) break;

        pid_t wp = os_lin_waitpid_nointr(pid, &status, WNOHANG);
        if (wp == pid) {
            reaped = true;
            while (got + 1u < cap) {
                ssize_t r = read(pfd[0], out + got, cap - 1u - got);
                if (r > 0) got += (size_t)r;
                else if (r < 0 && errno == EINTR) continue;
                else break;
            }
            break;
        }
        if (wp < 0) {
            reaped = true;
            status = -1;
            break;
        }

        int wait_slice_ms = 25;
        if (deadline_ns > 0uLL) {
            uint64_t now = os_lin_mono_ns();
            if (now >= deadline_ns) {
                timed_out = true;
                break;
            }
            int rem_ms = (int)((deadline_ns - now + 999999uLL) / 1000000uLL);
            if (rem_ms < wait_slice_ms) wait_slice_ms = rem_ms;
        }

        struct pollfd pfds[2];
        nfds_t nfds = 0;
        pfds[nfds++] = (struct pollfd){ .fd = pfd[0], .events = POLLIN };
        if (in_wfd >= 0) pfds[nfds++] = (struct pollfd){ .fd = in_wfd, .events = POLLOUT };
        int pr = poll(pfds, nfds, wait_slice_ms);
        if (pr < 0 && errno == EINTR) continue;
    }

    if (in_wfd >= 0) close(in_wfd);

    int exit_code = 127;
    if (!reaped) {
        if (timed_out) {
            os_lin_stop_timed_out(pid, o->term_grace_ms, &status);
            exit_code = 124;
        } else if (cap_full) {
            pid_t wp = os_lin_waitpid_nointr(pid, &status, WNOHANG);
            if (wp == 0) {
                (void)kill(pid, SIGKILL);
                wp = os_lin_waitpid_nointr(pid, &status, 0);
            }
            if (wp == pid) reaped = true;
        } else if (deadline_ns > 0uLL) {
            for (;;) {
                pid_t wp = os_lin_waitpid_nointr(pid, &status, WNOHANG);
                if (wp == pid) { reaped = true; break; }
                if (wp < 0) break;
                if (os_lin_mono_ns() >= deadline_ns) {
                    os_lin_stop_timed_out(pid, o->term_grace_ms, &status);
                    timed_out = true;
                    exit_code = 124;
                    break;
                }
                struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000L };
                nanosleep(&ts, NULL);
            }
        } else {
            if (os_lin_waitpid_nointr(pid, &status, 0) == pid) reaped = true;
        }
    }
    // Close after reaping so a SIGTERM cleanup trap that prints does not die from SIGPIPE first.
    close(pfd[0]);

    if (!timed_out && reaped && status != -1) {
        if (WIFEXITED(status)) exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) exit_code = 128 + WTERMSIG(status);
    }

    out[got] = '\0';
    if (out_exit_code) *out_exit_code = exit_code;
    if (o->out_timed_out) *o->out_timed_out = timed_out;
    return got;
}

void os_lin_ring_push(OsLinStrRing *r, char *rec, bool drop_oldest) {
    if (!rec) return;
    pthread_mutex_lock(&r->mu);
    if (r->count >= r->cap) {
        if (!drop_oldest) {
            pthread_mutex_unlock(&r->mu);
            free(rec);
            return;
        }
        free(r->items[r->head]);
        r->items[r->head] = NULL;
        r->head = (r->head + 1) % r->cap;
        r->count--;
    }
    r->items[r->tail] = rec;
    r->tail = (r->tail + 1) % r->cap;
    r->count++;
    pthread_mutex_unlock(&r->mu);
}

uint64_t os_lin_ring_drain(OsLinStrRing *r, uint8_t *buf, uint64_t cap, bool reject_trunc) {
    if (!buf || cap == 0) return 0;
    pthread_mutex_lock(&r->mu);
    if (r->count <= 0) {
        pthread_mutex_unlock(&r->mu);
        return 0;
    }
    char *rec = r->items[r->head];
    r->items[r->head] = NULL;
    r->head = (r->head + 1) % r->cap;
    r->count--;
    pthread_mutex_unlock(&r->mu);
    if (!rec) return 0;
    size_t len = strlen(rec);
    if (reject_trunc && len >= (size_t)cap) {
        free(rec);
        return 0;
    }
    size_t n = gui2_linux_utf8_floor((const uint8_t *)rec, len, (size_t)cap);
    if (n > 0) memcpy(buf, rec, n);
    if (n < (size_t)cap) buf[n] = 0;
    free(rec);
    return (uint64_t)n;
}

void os_lin_write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w > 0) {
            off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

int os_lin_move_fd_above_stdio_cloexec(int fd) {
    if (fd > 2) return fd;
    int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (moved >= 3) {
        close(fd);
        return moved;
    }
    return fd;
}

// Double-fork detached launcher with CLOEXEC error pipe: reaps intermediate child synchronously
// (zero zombies) and propagates chdir/execve errno back so broken targets return false immediately.
static bool os_lin_spawn_detached_impl(const char *exact_path, char *const argv[], const char *work_dir, bool in_terminal, size_t argc, bool scrub_env, const char *env_arg, const char *env_sel, const char *scope_hint) {
    if (!argv || !argv[0] || !argv[0][0]) return false;
    int err_pipe[2];
    if (pipe2(err_pipe, O_CLOEXEC) != 0) return false;
    OsLinScopeGate gate;
    os_lin_scope_gate_open(&gate, scope_hint, argv, argc, in_terminal);

    pid_t mid = fork();
    if (mid < 0) {
        os_lin_scope_gate_close_all(&gate);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return false;
    }
    if (mid == 0) {
        close(err_pipe[0]);
        os_lin_scope_gate_mid_enter(&gate);
        pid_t grand = fork();
        if (grand < 0) {
            int err = errno ? errno : EAGAIN;
            os_lin_scope_gate_mid_report(&gate, -1);
            os_lin_write_all_fd(err_pipe[1], &err, sizeof(err));
            close(err_pipe[1]);
            _exit(1);
        }
        if (grand > 0) {
            os_lin_scope_gate_mid_report(&gate, grand);
            close(err_pipe[1]);
            _exit(0);
        }
        int efd = os_lin_move_fd_above_stdio_cloexec(err_pipe[1]);
        int gfd = os_lin_scope_gate_child_take(&gate);
        os_lin_detach_stdio();
        if (scrub_env) os_lin_apply_subtask_env(env_arg, env_sel);
        if (work_dir && work_dir[0] && chdir(work_dir) != 0) {
            int err = errno ? errno : ENOENT;
            if (gfd >= 0) close(gfd);
            os_lin_write_all_fd(efd, &err, sizeof(err));
            close(efd);
            _exit(126);
        }
        os_lin_scope_gate_child_wait(gfd);
        if (in_terminal) {
            exec_in_terminal(argv, argc);
        } else if (exact_path && exact_path[0]) {
            execv(exact_path, argv);
        } else {
            execvp(argv[0], argv);
        }
        int err = errno ? errno : ENOENT;
        os_lin_write_all_fd(efd, &err, sizeof(err));
        close(efd);
        _exit(127);
    }

    close(err_pipe[1]);
    os_lin_scope_gate_parent_enter(&gate);
    int mid_st = -1;
    pid_t wr = os_lin_waitpid_nointr(mid, &mid_st, 0);
    bool mid_ok = (wr == mid && WIFEXITED(mid_st) && WEXITSTATUS(mid_st) == 0);
    (void)os_lin_scope_gate_parent_finish(&gate, mid_ok);
    int child_err = 0;
    ssize_t nr;
    do {
        nr = read(err_pipe[0], &child_err, sizeof(child_err));
    } while (nr < 0 && errno == EINTR);
    close(err_pipe[0]);
    return mid_ok && nr == 0 && child_err == 0;
}

bool os_lin_spawn_detached_exec_env(const char *exact_path, char *const argv[], const char *work_dir, bool in_terminal, size_t argc, bool scrub_env, const char *env_arg, const char *env_sel) {
    return os_lin_spawn_detached_impl(exact_path, argv, work_dir, in_terminal, argc, scrub_env, env_arg, env_sel, NULL);
}

bool os_lin_spawn_detached_exec(const char *exact_path, char *const argv[], const char *work_dir, bool in_terminal, size_t argc) {
    return os_lin_spawn_detached_impl(exact_path, argv, work_dir, in_terminal, argc, false, NULL, NULL, NULL);
}

bool os_lin_spawn_detached_exec_scoped(const char *exact_path, char *const argv[], const char *work_dir, bool in_terminal, size_t argc, const char *scope_hint) {
    return os_lin_spawn_detached_impl(exact_path, argv, work_dir, in_terminal, argc, false, NULL, NULL, scope_hint);
}

// ============================================================================
// Basic platform & file ops
// ============================================================================
uint64_t blood_ui_set_dock_icon_visible(uint64_t host, uint64_t visible) { (void)host; (void)visible; return 1; }
uint64_t blood_ui_set_screen_share_private(uint64_t host, uint64_t hidden) { (void)host; (void)hidden; return 1; }
uint64_t blood_ui_haptic(uint64_t host, uint64_t kind) { (void)host; (void)kind; return 0; }
uint64_t switchblade_mac_set_glass_presets(uint64_t host, const uint8_t *tsv, uint64_t tsv_len) { (void)host; (void)tsv; (void)tsv_len; return 1; }
uint64_t switchblade_mac_read_glass_preset_name(uint64_t host, uint8_t *buf, uint64_t cap) { (void)host; (void)buf; (void)cap; return 0; }
uint64_t switchblade_mac_toggle_knobs(uint64_t host, uint64_t mode) { (void)host; (void)mode; return 0; }
uint64_t switchblade_mac_set_menu_bar_visible(uint64_t host, uint64_t visible) { (void)host; (void)visible; return 1; }
uint64_t switchblade_mac_set_menu_bar_title(uint64_t host, const uint8_t *title, uint64_t title_len) { (void)host; (void)title; (void)title_len; return 1; }
uint64_t switchblade_mac_set_menu_bar_meeting(uint64_t host, const uint8_t *line, uint64_t line_len) { (void)host; (void)line; (void)line_len; return 1; }
uint64_t switchblade_mac_set_floating_timer(uint64_t host, uint64_t timer_id, uint64_t state, const uint8_t *clock, uint64_t clock_len) { (void)host; (void)timer_id; (void)state; (void)clock; (void)clock_len; return 0; }
uint64_t switchblade_mac_should_reduce_motion(void) { return os_lin_should_reduce_motion(); }

bool os_lin_mkdir_p_0700(const char *dir) {
    if (!dir || !dir[0]) return false;
    char tmp[1024];
    size_t n = strlen(dir);
    if (n >= sizeof(tmp)) return false;
    memcpy(tmp, dir, n + 1);
    for (char *q = tmp + 1; *q; q++) {
        if (*q == '/') {
            *q = 0;
            if (mkdir(tmp, 0700) == 0) (void)chmod(tmp, 0700);
            *q = '/';
        }
    }
    if (mkdir(tmp, 0700) == 0) {
        (void)chmod(tmp, 0700);
        return true;
    }
    if (errno != EEXIST) return false;
    struct stat st;
    // Do not chmod an already-existing directory (e.g. /tmp when --socket /tmp/sb.sock is passed).
    return stat(tmp, &st) == 0 && S_ISDIR(st.st_mode);
}

bool os_lin_mkdir_parent_0700(const char *file_path) {
    if (!file_path || !file_path[0]) return false;
    char dir[1024];
    int w = snprintf(dir, sizeof(dir), "%s", file_path);
    if (w <= 0 || (size_t)w >= sizeof(dir)) return false;
    char *sl = strrchr(dir, '/');
    if (!sl || sl == dir) return true;
    *sl = '\0';
    return os_lin_mkdir_p_0700(dir);
}

bool gui2_linux_write_private_bytes(const char *path, const uint8_t *data, size_t data_len) {
    if (!path || !path[0] || !os_lin_mkdir_parent_0700(path)) return false;
    static _Atomic uint64_t g_tmp_seq = 1uLL;
    uint64_t seq = atomic_fetch_add(&g_tmp_seq, 1uLL);
    char tmp[1152];
    int tw = snprintf(tmp, sizeof(tmp), "%s.tmp.%d.%llu", path, (int)getpid(), (unsigned long long)seq);
    if (tw <= 0 || (size_t)tw >= sizeof(tmp)) return false;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    (void)fchmod(fd, 0600);
    size_t off = 0;
    while (off < data_len) {
        ssize_t w = write(fd, data + off, data_len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return false;
        }
        if (w == 0) {
            close(fd);
            unlink(tmp);
            return false;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len, const uint8_t *data, uint64_t data_len) {
    char p[1024];
    os_lin_cstr_from_slice(p, sizeof(p), path, path_len);
    return gui2_linux_write_private_bytes(p, data, (size_t)data_len) ? 1u : 0u;
}

uint64_t switchblade_mac_unlink_file(const uint8_t *path, uint64_t path_len) {
    char p[1024]; os_lin_cstr_from_slice(p, sizeof(p), path, path_len);
    return unlink(p) == 0 ? 1u : 0u;
}

int64_t switchblade_mac_tz_offset_s(void) {
    // localtime_r does not refresh glibc's cached zone when /etc/localtime or TZ changes.
    tzset();
    time_t now = time(NULL);
    struct tm lt = { 0 };
    if (!localtime_r(&now, &lt)) return 0;
    return (int64_t)lt.tm_gmtoff;
}

uint64_t switchblade_mac_stdin_readline(uint8_t *b, uint64_t c) {
    if (!b || c == 0) return 0;
    size_t len = 0;
    int ch = 0;
    bool got_any = false;
    while ((ch = fgetc(stdin)) != EOF) {
        got_any = true;
        if (ch == '\n') break;
        if (ch != '\r' && len < (size_t)c) b[len++] = (uint8_t)ch;
    }
    if (!got_any && ch == EOF) return 0;
    return (uint64_t)len + 1u;
}

// The locale the weather defaults to: LC_ALL, then LC_MEASUREMENT, then LANG (no temperature setting).
static void os_lin_read_tz(char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    char raw[PATH_MAX];
    const char *src = getenv("TZ");
    if (src && src[0] == ':') src++;
    if (!src || !src[0]) {
        ssize_t rl = readlink("/etc/localtime", raw, sizeof(raw) - 1u);
        if (rl > 0) {
            raw[rl] = '\0';
            const char *zi = strstr(raw, "zoneinfo/");
            src = zi ? zi + 9 : NULL;
        }
    }
    if (!src || !src[0]) {
        FILE *fp = fopen("/etc/timezone", "r");
        if (fp) {
            if (fgets(raw, (int)sizeof(raw), fp)) {
                size_t len = strlen(raw);
                while (len > 0 && (raw[len - 1u] == '\n' || raw[len - 1u] == '\r' || raw[len - 1u] == ' ')) raw[--len] = '\0';
                src = raw;
            }
            fclose(fp);
        }
    }
    if (!src || !src[0]) return;
    const char *zi = strstr(src, "zoneinfo/");
    if (zi) src = zi + 9;
    size_t i = 0;
    for (; src[i] && i + 1u < cap; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch < 0x20u || ch > 0x7eu) { out[0] = '\0'; return; }
        out[i] = (char)ch;
    }
    out[i] = '\0';
}

uint64_t switchblade_mac_weather_locale(uint8_t *b, uint64_t c) {
    if (!b || c == 0) return 0;
    const char *names[3] = { "LC_ALL", "LC_MEASUREMENT", "LANG" };
    const char *loc = "";
    for (int i = 0; i < 3; i++) {
        const char *v = getenv(names[i]);
        if (v && v[0] != 0) { loc = v; break; }
    }
    char tz[128];
    os_lin_read_tz(tz, sizeof(tz));
    int n = snprintf((char *)b, (size_t)c, "-\t%s\t\t\t%s", loc, tz);
    if (n <= 0) return 0;
    return (uint64_t)n < c ? (uint64_t)n : c - 1u;
}

// ============================================================================
// macOS-specific stubs (Camera / EventKit Schedule / TCC / Updater / OpenCode AX)
// ============================================================================
uint64_t switchblade_mac_read_active_browser_tab(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_schedule_request(uint64_t h, uint64_t d, uint64_t a) { (void)h;(void)d;(void)a; return 0; }
uint64_t switchblade_mac_schedule_read(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_schedule_create(uint64_t h, const uint8_t *t, uint64_t tl, int64_t y, uint64_t mo, uint64_t d, uint64_t hr, uint64_t mi, uint64_t dur, uint64_t r) { (void)h;(void)t;(void)tl;(void)y;(void)mo;(void)d;(void)hr;(void)mi;(void)dur;(void)r; return 0; }
uint64_t switchblade_mac_notify_meetings_sync(uint64_t h, const uint8_t *t, uint64_t tl) { (void)h;(void)t;(void)tl; return 0; }
uint64_t switchblade_mac_open_calendar_settings(void) { return 0; }
uint64_t switchblade_mac_open_calendar_app(void) { return 0; }
uint64_t switchblade_mac_contacts_request(uint64_t h, uint64_t a) { (void)h;(void)a; return 0; }
uint64_t switchblade_mac_contacts_read(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_open_contacts_settings(void) { return 0; }
uint64_t switchblade_mac_ax_is_trusted(void) { return 1; }
uint64_t switchblade_mac_permissions_status(void) { return 0; }
uint64_t switchblade_mac_request_permission(uint64_t h, uint64_t k) { (void)h;(void)k; return 0; }
uint64_t switchblade_mac_open_accessibility_settings(void) { return 0; }
uint64_t switchblade_mac_spotlight_cmd_space_active(void) { return 0; }
uint64_t switchblade_mac_set_spotlight_cmd_space(uint64_t enabled) { (void)enabled; return 0; }
uint64_t switchblade_mac_open_keyboard_shortcuts(void) { return 0; }
uint64_t switchblade_mac_set_panel_height(uint64_t host, uint64_t h_pt, uint64_t sync_tx) { return gui2_linux_shell_set_panel_height(host, h_pt, sync_tx != 0uLL); }
uint64_t switchblade_mac_set_panel_resizable(uint64_t host, uint64_t enabled) { (void)host; (void)enabled; return 0uLL; }
uint64_t switchblade_mac_set_app_icon(const uint8_t *slug, uint64_t len) { (void)slug; (void)len; return 0; }
uint64_t switchblade_mac_app_icon_path(const uint8_t *slug, uint64_t slug_len, uint8_t *out, uint64_t out_cap) { (void)slug; (void)slug_len; (void)out; (void)out_cap; return 0; }
uint64_t switchblade_mac_camera_start(uint64_t h) { (void)h; return 0; }
uint64_t switchblade_mac_camera_stop(uint64_t h) { (void)h; return 0; }
uint64_t switchblade_mac_camera_switch(uint64_t h) { (void)h; return 0; }
uint64_t switchblade_mac_camera_devices(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_camera_select(uint64_t h, uint64_t idx) { (void)h;(void)idx; return 0; }
uint64_t switchblade_mac_camera_snap(uint64_t h, const uint8_t *d, uint64_t dl, uint8_t *o, uint64_t oc) { (void)h;(void)d;(void)dl;(void)o;(void)oc; return 0; }
uint64_t switchblade_mac_camera_status(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_camera_size(uint64_t h) { (void)h; return 0; }
int64_t switchblade_mac_camera_scan_read(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_camera_request_permission(uint64_t h) { (void)h; return 0; }
uint64_t switchblade_mac_open_camera_settings(void) { return 0; }
uint64_t switchblade_mac_ax_read_context(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_ai_capture_selection(uint64_t host);
uint64_t switchblade_mac_ai_toast(uint64_t h, const uint8_t *t, uint64_t tl, uint64_t ttl) { (void)h;(void)t;(void)tl;(void)ttl; return 0; }
uint64_t switchblade_mac_ai_pin_target(uint64_t host);
uint64_t switchblade_mac_ai_paste_back(uint64_t host, const uint8_t *text, uint64_t text_len);
uint64_t switchblade_mac_emoji_semantic_init(uint64_t h, const uint8_t *t, uint64_t tl) { (void)h;(void)t;(void)tl; return 0; }
uint64_t switchblade_mac_emoji_semantic_query(const uint8_t *q, uint64_t ql, uint8_t *o, uint64_t oc) { (void)q;(void)ql;(void)o;(void)oc; return 0; }
uint64_t switchblade_mac_snippets_sync(uint64_t h, const uint8_t *t, uint64_t tl) { (void)h;(void)t;(void)tl; return 0; }
uint64_t switchblade_mac_snippets_pending(uint64_t h) { (void)h; return 0; }
uint64_t switchblade_mac_snippets_take(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_snippets_apply(uint64_t h, const uint8_t *t, uint64_t tl, uint64_t cb) { (void)h;(void)t;(void)tl;(void)cb; return 0; }
uint64_t switchblade_mac_set_hotkey_recorder(uint64_t host, uint64_t enabled);
uint64_t switchblade_mac_read_summon_hotkey(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_read_hotkey_trigger(uint64_t host, uint64_t id, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_set_summon_keys(uint64_t h, uint64_t k, uint64_t m) { (void)h;(void)k;(void)m; return 0; }
uint64_t switchblade_mac_set_double_tap_hotkey(uint64_t h, uint64_t id, uint64_t m) { (void)h;(void)id;(void)m; return 0; }
uint64_t switchblade_mac_set_cmd_tab_switcher(uint64_t h, uint64_t e) { (void)h;(void)e; return 0; }
uint64_t switchblade_mac_windows_request(uint64_t h) { (void)h; return 0; }
uint64_t switchblade_mac_windows_read(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_windows_action(uint64_t h, uint64_t w, uint64_t p, uint64_t o) { (void)h;(void)w;(void)p;(void)o; return 0; }
uint64_t switchblade_mac_storage_scan(uint64_t h, const uint8_t *p, uint64_t l, uint64_t r) { (void)h;(void)p;(void)l;(void)r; return 0; }
uint64_t switchblade_mac_import_review(uint64_t h, const uint8_t *p, uint64_t n, uint64_t r, uint64_t s, uint64_t e) {
    (void)h; (void)p; (void)n; (void)r; (void)s; (void)e;
    return 0;
}

uint64_t switchblade_mac_storage_trash(uint64_t h, const uint8_t *p, uint64_t l) { (void)h;(void)p;(void)l; return 0; }
uint64_t switchblade_mac_system_is_dark(void) { return os_lin_theme_at_launch() ? 1u : 0u; }
uint64_t switchblade_mac_storage_read(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_uninstall_scan(uint64_t h, const uint8_t *p, uint64_t l) { (void)h;(void)p;(void)l; return 0; }
uint64_t switchblade_mac_uninstall_read(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_uninstall_exec(uint64_t h, const uint8_t *p, uint64_t l) { (void)h;(void)p;(void)l; return 0; }
uint64_t switchblade_mac_reassert_panel_key(uint64_t h) { (void)h; return 0; }
uint64_t switchblade_mac_bluetooth_request(uint64_t h, uint64_t a) { (void)h;(void)a; return 0; }
uint64_t switchblade_mac_bluetooth_read(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_bluetooth_action(uint64_t h, uint64_t a, uint64_t o) { (void)h;(void)a;(void)o; return 0; }
uint64_t switchblade_mac_menu_items_request(uint64_t h, uint64_t reuse, uint64_t prefetch, uint8_t *b, uint64_t c) { (void)h;(void)reuse;(void)prefetch;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_menu_items_read(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_menu_items_press(uint64_t h, uint64_t p, const uint8_t *s, uint64_t l) { (void)h;(void)p;(void)s;(void)l; return 0; }
uint64_t switchblade_mac_hyperkey_set(uint64_t h, uint64_t c, const uint8_t *a, uint64_t al, const uint8_t *r, uint64_t rl, const uint8_t *m, uint64_t ml) { (void)h;(void)c;(void)a;(void)al;(void)r;(void)rl;(void)m;(void)ml; return 0; }
uint64_t switchblade_mac_hyperkey_read_mapping(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_confetti_fire(uint64_t h, const ConfettiParticle *p, uint64_t pc, const ConfettiUniforms *u, uint64_t uc) { (void)h;(void)p;(void)pc;(void)u;(void)uc; return 0; }
int64_t switchblade_mac_pick_import(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
int64_t switchblade_mac_import_password(uint64_t h, uint64_t r, uint8_t *b, uint64_t c) { (void)h;(void)r;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_screenshots_search(uint64_t h, uint64_t s, const uint8_t *q, uint64_t ql) { (void)h;(void)s;(void)q;(void)ql; return 0; }
uint64_t switchblade_mac_screenshots_read(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }
uint64_t switchblade_mac_open_dialog_status(uint64_t h) { (void)h; return 0; }
uint64_t switchblade_mac_open_dialog_use(uint64_t h, uint64_t s, const uint8_t *p, uint64_t l) { (void)h;(void)s;(void)p;(void)l; return 0; }
uint64_t switchblade_mac_clipboard_watch(uint64_t host, uint64_t enabled);
uint64_t switchblade_mac_present_diag(uint64_t h, uint8_t *b, uint64_t c) { (void)h;(void)b;(void)c; return 0; }

// Sibling-module ABI prototypes checked against switchblade_abi.h (os_linux_{clip,apps,scripts,sysmon,wm}.c).
uint64_t switchblade_mac_sysmon_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_window_metrics_read(uint64_t host, uint64_t scan, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_window_set_frame(uint64_t host, uint64_t wid, uint64_t pid, float x, float y, float w, float h, uint64_t op);
uint64_t switchblade_mac_write_clipboard_file(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_clipboard_read_rich(uint64_t host, uint64_t fmt, uint8_t *out_buf, uint64_t out_cap);
uint64_t switchblade_mac_write_clipboard_rich(uint64_t host, const uint8_t *text, uint64_t text_len, const uint8_t *rtf, uint64_t rtf_len, const uint8_t *html, uint64_t html_len);
uint64_t switchblade_mac_ax_paste_back_rich(uint64_t host, const uint8_t *text, uint64_t text_len, const uint8_t *rtf, uint64_t rtf_len, const uint8_t *html, uint64_t html_len);
uint64_t switchblade_mac_ax_paste_back_secret(uint64_t host, const uint8_t *buf, uint64_t len);
uint64_t switchblade_mac_ax_paste_back_file(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_apps_for_file(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap);
uint64_t switchblade_mac_open_file_with(const uint8_t *file_path, uint64_t file_len, const uint8_t *app_path, uint64_t app_len);
int64_t  switchblade_mac_app_lifecycle(const uint8_t *path_or_bid, uint64_t len, uint64_t op);
uint64_t switchblade_mac_system_command(uint64_t op);
uint64_t switchblade_mac_ext_read_manifest(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap);
uint64_t switchblade_mac_ext_verify_app_bundle(const uint8_t *app_path, uint64_t app_len);
uint64_t switchblade_mac_ext_check_exec(const uint8_t *bin, uint64_t bin_len, const uint8_t *app_path, uint64_t app_len, uint8_t *resolved_out, uint64_t out_cap);
uint64_t switchblade_mac_ext_run_argv(uint64_t host, const uint8_t *tag, uint64_t tag_len, const uint8_t *argv_nul, uint64_t argv_len, uint64_t mode_code, const uint8_t *stdin_text, uint64_t stdin_len, const uint8_t *cwd, uint64_t cwd_len, const uint8_t *sel, uint64_t sel_len, const uint8_t *app_path, uint64_t app_len);
