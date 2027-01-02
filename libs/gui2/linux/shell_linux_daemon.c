#define _GNU_SOURCE
#include "shell_linux_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static bool peer_uid_matches(int fd) {
    struct ucred cred;
    socklen_t len = (socklen_t)sizeof(cred);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
           len == (socklen_t)sizeof(cred) &&
           cred.uid == geteuid();
}

bool sb_sh_resolve_daemon_sock_path(char *out, size_t out_sz, bool create_dir) {
    if (!out || out_sz == 0) return false;
    out[0] = '\0';
    uid_t uid = geteuid();
    size_t sun_cap = sizeof(((struct sockaddr_un *)0)->sun_path);
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    struct stat st;
    if (xdg && xdg[0] == '/' && lstat(xdg, &st) == 0 &&
        S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode) &&
        st.st_uid == uid && (st.st_mode & 0077) == 0) {
        int w = snprintf(out, out_sz, "%s/switchblade.sock", xdg);
        if (w > 0 && (size_t)w < out_sz && (size_t)w < sun_cap) return true;
    }
    char dir[128];
    snprintf(dir, sizeof(dir), "/tmp/switchblade-%u", (unsigned)uid);
    if (create_dir) (void)mkdir(dir, 0700);
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode) || st.st_uid != uid) {
        out[0] = '\0';
        return false;
    }
    if ((st.st_mode & 0077) != 0) {
        if (!create_dir || chmod(dir, 0700) != 0) {
            out[0] = '\0';
            return false;
        }
    }
    int w = snprintf(out, out_sz, "%s/daemon.sock", dir);
    if (w <= 0 || (size_t)w >= out_sz || (size_t)w >= sun_cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static bool errno_is_busy(int err) {
    return err == EAGAIN || err == EWOULDBLOCK || err == ETIMEDOUT || err == EINPROGRESS;
}

SbDaemonCmdStatus sb_sh_send_daemon_cmd_status(const char *sock_path, const char *cmd) {
    struct sockaddr_un addr;
    if (!sock_path || !sock_path[0] || !cmd || strlen(sock_path) >= sizeof(addr.sun_path)) {
        return SB_DAEMON_CMD_ERROR;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return SB_DAEMON_CMD_ERROR;
    struct timeval stv = { .tv_sec = 0, .tv_usec = 250000 };
    struct timeval rtv = { .tv_sec = 0, .tv_usec = 500000 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int cerr = errno;
        close(fd);
        if (cerr == ECONNREFUSED || cerr == ENOENT) return SB_DAEMON_CMD_UNREACHABLE;
        return errno_is_busy(cerr) ? SB_DAEMON_CMD_BUSY : SB_DAEMON_CMD_ERROR;
    }
    if (!peer_uid_matches(fd)) {
        close(fd);
        return SB_DAEMON_CMD_ERROR;
    }
    size_t len = strlen(cmd);
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, cmd + off, len - off, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            int werr = errno;
            close(fd);
            return errno_is_busy(werr) ? SB_DAEMON_CMD_BUSY : SB_DAEMON_CMD_ERROR;
        }
        if (w == 0) {
            close(fd);
            return SB_DAEMON_CMD_ERROR;
        }
        off += (size_t)w;
    }
    char ack[16] = { 0 };
    ssize_t r = 0;
    int rerr = 0;
    do {
        r = recv(fd, ack, sizeof(ack) - 1u, 0);
        if (r < 0) rerr = errno;
    } while (r < 0 && rerr == EINTR);
    close(fd);
    if (r < 0) return errno_is_busy(rerr) ? SB_DAEMON_CMD_BUSY : SB_DAEMON_CMD_ERROR;
    return (r >= 2 && strncmp(ack, "ok", 2) == 0) ? SB_DAEMON_CMD_OK : SB_DAEMON_CMD_ERROR;
}

bool sb_sh_send_daemon_cmd(const char *sock_path, const char *cmd) {
    return sb_sh_send_daemon_cmd_status(sock_path, cmd) == SB_DAEMON_CMD_OK;
}

static bool cli_arg_takes_value(const char *a) {
    static const char *const kValFlags[] = {
        "--explain", "--root", "--glass", "--hotkey", "--mode", "--headless-mode", "--socket",
        "--dev-session", "--shader-dir",
        "--headless-render", "--headless-query", "--headless-downs",
        "--headless-actions-query", "--headless-card", "--headless-timers", "--headless-camera-scan",
        "--widgets", "--fallbacks", "--headless-ticks", "--accent", "--icon",
        "--settings-tab", "--settings-page", "--onboarding-step",
        "--weather-units", "--headless-weather", "--headless-monitor",
        "--headless-confetti", "--confetti-seed",
        NULL
    };
    for (int i = 0; kValFlags[i]; i++) {
        if (strcmp(a, kValFlags[i]) == 0) return true;
    }
    return false;
}

static bool argv_bypasses_daemon(const char *a) {
    if (!a || !a[0]) return false;
    if (strncmp(a, "--headless-", 11) == 0) return true;
    static const char *const kBypass[] = {
        "--socket", "--allow-private", "--demo", "--no-daemon", "--oneshot",
        "--help", "-h", "--version", "-V",
        "--motion-trace", "--explain", "--bench", "--bench-summon", "--bench-json",
        "--bench-screens", "--bench-screens-json",
        "--light", "--dark", "--blood", "--icon", "--accent", "--widgets", "--fallbacks",
        "--settings-tab", "--settings-page", "--onboarding", "--onboarding-step",
        "--reduced-motion", "--lab-gif", "--ocr-worker",
        "--dev", "--pin-dev", "--dev-session", "--shader-dir", "--synthetic-catalog",
        "ctl", "mcp", "ext", "extensions", "gif", "ai-model", "opencode-url", "opencode-password",
        "status", "state", "inspect", "screenshot",
        "mode", "search", "run", "toast", "active-tab", "quicklinks", "snippets",
        "logs", "pin", "reload", "reload-shaders",
        NULL
    };
    for (int i = 0; kBypass[i]; i++) {
        if (strcmp(a, kBypass[i]) == 0) return true;
    }
    return false;
}

__attribute__((constructor))
static void switchblade_linux_early_daemon_client(void) {
    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (!f) return;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *argv[128];
    int argc = 0;
    size_t i = 0;
    while (i < n && argc < 128) {
        argv[argc++] = buf + i;
        while (i < n && buf[i] != 0) i++;
        i++;
    }
    const char *env_ctl = getenv("SWITCHBLADE_CONTROL_SOCK");
    bool want_quit = false, want_show = false, want_hide = false, want_toggle = false;
    bool want_doctor = false, start_hidden = false, has_subcmd_verb = false;
    bool bypass = (env_ctl != NULL && env_ctl[0] != '\0') || (i < n);
    for (int a = 1; a < argc; a++) {
        const char *arg = argv[a];
        if (strcmp(arg, "--") == 0) {
            if (a + 1 < argc) bypass = true;
            break;
        }
        bool takes_val = cli_arg_takes_value(arg);
        if (strcmp(arg, "--doctor") == 0) want_doctor = true;
        else if (strcmp(arg, "doctor") == 0) { want_doctor = true; has_subcmd_verb = true; }
        else if (strcmp(arg, "--quit") == 0) want_quit = true;
        else if (strcmp(arg, "quit") == 0) { want_quit = true; has_subcmd_verb = true; }
        else if (strcmp(arg, "--show") == 0) want_show = true;
        else if (strcmp(arg, "show") == 0) { want_show = true; has_subcmd_verb = true; }
        else if (strcmp(arg, "--hide") == 0) want_hide = true;
        else if (strcmp(arg, "hide") == 0) { want_hide = true; has_subcmd_verb = true; }
        else if (strcmp(arg, "--toggle") == 0) want_toggle = true;
        else if (strcmp(arg, "toggle") == 0) { want_toggle = true; has_subcmd_verb = true; }
        else if (strcmp(arg, "--hidden") == 0 || strcmp(arg, "--background") == 0) start_hidden = true;
        else if (strcmp(arg, "--resident") == 0 || strcmp(arg, "--knobs") == 0) { /* launch flag */ }
        else if (argv_bypasses_daemon(arg)) bypass = true;
        // Hand unknown flags, empty args, deep links, subcommands, and aliases to main()
        // instead of sending a daemon command. Keep this out of argv_bypasses_daemon() so
        // cold-launching a deep link stays single-instance.
        else if (!takes_val) bypass = true;
        if (takes_val) {
            if (a + 1 < argc) a++;
            else bypass = true;
        }
    }
    // Control subcommands and standalone --quit/--hide/--doctor take no extra arguments.
    if ((has_subcmd_verb || want_quit || want_hide || want_doctor) && argc != 2) bypass = true;
    if (want_doctor && !bypass) {
        gui2_linux_run_doctor();
        _exit(0);
    }
    if (bypass) return;
    char sp[256];
    if (!sb_sh_resolve_daemon_sock_path(sp, sizeof(sp), false)) {
        if ((want_quit || want_hide) && !has_subcmd_verb) _exit(0);
        return;
    }
    if (want_quit) {
        if (sb_sh_send_daemon_cmd(sp, "quit\n") || !has_subcmd_verb) _exit(0);
        return;
    }
    if (want_hide) {
        if (sb_sh_send_daemon_cmd(sp, "hide\n") || !has_subcmd_verb) _exit(0);
        return;
    }
    const char *msg = want_toggle ? "toggle\n" : (start_hidden ? "ping\n" : (want_show ? "show\n" : "toggle\n"));
    SbDaemonCmdStatus st = sb_sh_send_daemon_cmd_status(sp, msg);
    if (st == SB_DAEMON_CMD_OK || st == SB_DAEMON_CMD_BUSY) {
        _exit(0);
    }
}

int sb_sh_bind_daemon_socket(const char *sock_path) {
    struct sockaddr_un addr;
    if (!sock_path || !sock_path[0] || strlen(sock_path) >= sizeof(addr.sun_path)) {
        errno = EINVAL;
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    struct stat st;
    if (lstat(sock_path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            errno = EEXIST;
            return -1;
        }
        if (st.st_uid != geteuid()) {
            errno = EACCES;
            return -1;
        }
        // Probe with a non-blocking connect() so a live (even busy or silent) daemon
        // is never unlinked; only remove genuinely stale sockets (ECONNREFUSED / ENOENT).
        int pfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (pfd < 0) return -1;
        int cr = connect(pfd, (struct sockaddr *)&addr, sizeof(addr));
        int cerr = errno;
        bool same_uid = (cr == 0) && peer_uid_matches(pfd);
        close(pfd);
        if (cr == 0) {
            errno = same_uid ? EADDRINUSE : EACCES;
            return -1;
        }
        if (errno_is_busy(cerr)) {
            errno = EADDRINUSE;
            return -1;
        }
        if (cerr != ECONNREFUSED && cerr != ENOENT) {
            errno = cerr;
            return -1;
        }
        if (unlink(sock_path) != 0 && errno != ENOENT) return -1;
    } else if (errno != ENOENT) {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    (void)fchmod(fd, 0600);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int berr = errno;
        close(fd);
        errno = berr;
        return -1;
    }
    (void)chmod(sock_path, 0600);
    if (listen(fd, 8) != 0) {
        int lerr = errno;
        close(fd);
        unlink(sock_path);
        errno = lerr;
        return -1;
    }
    return fd;
}

// Returns false when a live daemon already owns the socket and this process should exit
// instead of spawning a duplicate instance.
bool sb_sh_claim_daemon_socket(LinuxShell *s) {
    if (!s) return true;
    if (!sb_sh_resolve_daemon_sock_path(s->sock_path, sizeof(s->sock_path), true)) {
        return true;
    }
    const char *msg = s->start_hidden ? "ping\n" : "toggle\n";
    SbDaemonCmdStatus st = sb_sh_send_daemon_cmd_status(s->sock_path, msg);
    if (st == SB_DAEMON_CMD_OK || st == SB_DAEMON_CMD_BUSY) {
        s->sock_path[0] = '\0';
        return false;
    }
    int fd = sb_sh_bind_daemon_socket(s->sock_path);
    if (fd >= 0) {
        s->daemon_fd = fd;
        return true;
    }
    int berr = errno;
    if (berr == EADDRINUSE) {
        if (st == SB_DAEMON_CMD_UNREACHABLE) {
            (void)sb_sh_send_daemon_cmd_status(s->sock_path, msg);
        }
        s->sock_path[0] = '\0';
        return false;
    }
    s->sock_path[0] = '\0';
    return true;
}

void sb_sh_parse_argv(LinuxShell *s, int argc, const char *const *argv, const char *env_ctl, bool *want_quit) {
    if (want_quit) *want_quit = false;
    if (!s) return;
    bool single_instance = !(env_ctl && env_ctl[0]);
    bool resident = false;
    for (int a = 1; argv && a < argc; a++) {
        const char *arg = argv[a];
        if (!arg) continue;
        if (argv_bypasses_daemon(arg)) single_instance = false;
        if (strcmp(arg, "--headless-render") == 0 && a + 1 < argc) {
            s->headless = true;
            snprintf(s->png_path, sizeof(s->png_path), "%s", argv[++a]);
        } else if (strcmp(arg, "--headless-daemon") == 0) {
            s->headless = true;
            s->headless_daemon = true;
        } else if (strcmp(arg, "--headless-query") == 0 && a + 1 < argc) {
            snprintf(s->headless_query, sizeof(s->headless_query), "%s", argv[++a]);
        } else if (strcmp(arg, "--headless-downs") == 0 && a + 1 < argc) {
            s->headless_downs = (int)gui2_parse_i64(argv[++a], NULL);
        } else if (strcmp(arg, "--headless-pin") == 0) {
            s->headless_pin = true;
        } else if (strcmp(arg, "--headless-ticks") == 0 && a + 1 < argc) {
            s->has_headless_ticks = true;
            s->headless_ticks = (int)gui2_parse_i64(argv[++a], NULL);
        } else if (strcmp(arg, "--headless-actions") == 0) {
            s->headless_actions = true;
        } else if (strcmp(arg, "--headless-actions-query") == 0 && a + 1 < argc) {
            s->headless_actions = true;
            snprintf(s->headless_actions_query, sizeof(s->headless_actions_query), "%s", argv[++a]);
        } else if (strcmp(arg, "--light") == 0) {
            s->light_mode = true;
        } else if (strcmp(arg, "--hidden") == 0 || strcmp(arg, "--background") == 0) {
            s->start_hidden = true;
        } else if (strcmp(arg, "--show") == 0 || strcmp(arg, "--toggle") == 0) {
            s->start_hidden = false;
        } else if (strcmp(arg, "--resident") == 0) {
            resident = true;
        } else if (strcmp(arg, "--quit") == 0) {
            if (want_quit) *want_quit = true;
        } else if (cli_arg_takes_value(arg) && a + 1 < argc) {
            a++;
        }
    }
    s->single_instance = single_instance && !s->headless;
    s->daemon_mode = (single_instance || resident) && !s->headless;
}

void sb_sh_parse_cmdline(LinuxShell *s, bool *want_quit) {
    const char *env_ctl = getenv("SWITCHBLADE_CONTROL_SOCK");
    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (!f) {
        sb_sh_parse_argv(s, 0, NULL, env_ctl, want_quit);
        return;
    }
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;

    const char *argv[128];
    int argc = 0;
    size_t i = 0;
    while (i < n && argc < 128) {
        argv[argc++] = buf + i;
        while (i < n && buf[i] != 0) i++;
        i++;
    }
    sb_sh_parse_argv(s, argc, argv, env_ctl, want_quit);
}

void sb_sh_handle_daemon_clients(LinuxShell *s) {
    if (s->daemon_fd < 0) return;
    bool woke = false;
    for (;;) {
        int cfd = accept4(s->daemon_fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) break;
        if (!peer_uid_matches(cfd)) {
            close(cfd);
            continue;
        }
        int fl = fcntl(cfd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
        char cmd[64] = { 0 };
        size_t got = 0;
        uint64_t deadline_ns = sb_sh_mono_ns() + 50000000uLL;
        while (got + 1u < sizeof(cmd)) {
            ssize_t n = recv(cfd, cmd + got, sizeof(cmd) - 1u - got, 0);
            if (n > 0) {
                got += (size_t)n;
                cmd[got] = '\0';
                if (memchr(cmd, '\n', got) != NULL) break;
                continue;
            }
            if (n == 0) break;
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) break;
            uint64_t now = sb_sh_mono_ns();
            if (now >= deadline_ns) break;
            int rem_ms = (int)((deadline_ns - now + 999999uLL) / 1000000uLL);
            struct pollfd pfd = { .fd = cfd, .events = POLLIN };
            int pr = poll(&pfd, 1, rem_ms);
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0) break;
        }
        bool ok = false;
        if (got > 0) {
            if (strncmp(cmd, "toggle", 6) == 0) {
                sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_HOTKEY, .a = 0, .t_ns = sb_sh_mono_ns() });
                ok = true;
                woke = true;
            } else if (strncmp(cmd, "show", 4) == 0) {
                if (!s->visible) {
                    sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_HOTKEY, .a = 0, .t_ns = sb_sh_mono_ns() });
                    woke = true;
                }
                ok = true;
            } else if (strncmp(cmd, "hide", 4) == 0) {
                if (s->visible) {
                    sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_BLUR, .t_ns = sb_sh_mono_ns() });
                    woke = true;
                }
                ok = true;
            } else if (strncmp(cmd, "quit", 4) == 0) {
                s->closed = true;
                sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_QUIT, .t_ns = sb_sh_mono_ns() });
                ok = true;
                woke = true;
            } else if (strncmp(cmd, "ping", 4) == 0) {
                ok = true;
            }
        }
        if (ok) {
            ssize_t ig = send(cfd, "ok\n", 3, MSG_NOSIGNAL);
            (void)ig;
        }
        close(cfd);
    }
    if (woke) sb_sh_wake(s);
}
