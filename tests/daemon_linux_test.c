// Unit and socket tests for the Linux pre-main daemon client (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/daemon_linux_test.c libs/gui2/linux/shell_linux_daemon.c \
//     $(pkg-config --cflags xcb) -o .build/daemon_linux_test && .build/daemon_linux_test
//
// Optional two-socket check against a built switchblade binary (no display or GPU required):
//   .build/daemon_linux_test --bin .build/switchblade
#define _GNU_SOURCE
#include "shell_linux_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define EXIT_FALLTHROUGH 42
#define EXIT_DOCTOR      43

// Run before shell_linux_daemon.c's default-priority constructor so the parent test runner
// never contacts a real Switchblade daemon running in the caller's XDG_RUNTIME_DIR.
__attribute__((constructor(101)))
static void guard_parent_from_live_daemon(void) {
    const char *child = getenv("SB_DAEMON_TEST_CHILD");
    if (!child || strcmp(child, "1") != 0) {
        setenv("SWITCHBLADE_CONTROL_SOCK", "/nonexistent-daemon-test-guard", 1);
    }
}

void sb_sh_push_ev(LinuxShell *s, HostEvent ev) {
    (void)s;
    (void)ev;
}

void sb_sh_wake(LinuxShell *s) {
    (void)s;
}

void gui2_linux_run_doctor(void) {
    _exit(EXIT_DOCTOR);
}

static int bind_unix_listener(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("socket");
        exit(1);
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "socket path too long: %s\n", path);
        exit(1);
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        chmod(path, 0600) != 0 ||
        listen(fd, 8) != 0) {
        perror("bind/listen");
        exit(1);
    }
    return fd;
}

static void accept_one_and_reply(int lfd, const char *reply, char *out, size_t out_sz, int *count) {
    int cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    if (cfd < 0) return;
    (*count)++;
    size_t got = 0;
    while (got + 1 < out_sz) {
        struct pollfd pfd = { .fd = cfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 250);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) break;
        ssize_t r = recv(cfd, out + got, out_sz - 1 - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
        out[got] = '\0';
        if (memchr(out, '\n', got) != NULL) break;
    }
    if (reply && reply[0]) {
        ssize_t ig = send(cfd, reply, strlen(reply), MSG_NOSIGNAL);
        (void)ig;
    }
    close(cfd);
}

typedef struct {
    int  exit_code;
    int  daemon_hits;
    char daemon_msg[128];
    int  ctl_hits;
    char ctl_msg[512];
} RunResult;

static RunResult run_child(const char *exe, const char *const *args,
                           const char *rt_dir, const char *sb_home, const char *env_ctl,
                           int daemon_lfd, int ctl_lfd, bool is_self, bool quiet_stdio) {
    RunResult res;
    memset(&res, 0, sizeof(res));
    res.exit_code = -1;

    char *argv[16];
    int argc = 0;
    argv[argc++] = (char *)"switchblade";
    for (int i = 0; args && args[i]; i++) {
        if (argc + 1 >= (int)(sizeof(argv) / sizeof(argv[0]))) {
            fprintf(stderr, "too many test args\n");
            exit(1);
        }
        argv[argc++] = (char *)args[i];
    }
    argv[argc] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        exit(1);
    }
    if (pid == 0) {
        if (is_self) setenv("SB_DAEMON_TEST_CHILD", "1", 1);
        else unsetenv("SB_DAEMON_TEST_CHILD");
        setenv("XDG_RUNTIME_DIR", rt_dir, 1);
        if (sb_home) setenv("SWITCHBLADE_HOME", sb_home, 1);
        else unsetenv("SWITCHBLADE_HOME");
        if (env_ctl) setenv("SWITCHBLADE_CONTROL_SOCK", env_ctl, 1);
        else unsetenv("SWITCHBLADE_CONTROL_SOCK");
        if (quiet_stdio) {
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) close(devnull);
            }
        }
        execv(exe, argv);
        _exit(127);
    }

    int status = 0;
    bool exited = false;
    for (int iter = 0; iter < 500; iter++) {
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        if (daemon_lfd >= 0) pfds[nfds++] = (struct pollfd){ .fd = daemon_lfd, .events = POLLIN };
        if (ctl_lfd >= 0) pfds[nfds++] = (struct pollfd){ .fd = ctl_lfd, .events = POLLIN };
        int pr = poll(pfds, nfds, 10);
        if (pr > 0) {
            if (daemon_lfd >= 0) {
                accept_one_and_reply(daemon_lfd, "ok\n", res.daemon_msg, sizeof(res.daemon_msg), &res.daemon_hits);
            }
            if (ctl_lfd >= 0) {
                accept_one_and_reply(ctl_lfd, "{\"ok\":true}\n", res.ctl_msg, sizeof(res.ctl_msg), &res.ctl_hits);
            }
        }
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            exited = true;
            break;
        }
    }
    if (!exited) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        fprintf(stderr, "FAIL: child timed out\n");
        exit(1);
    }
    // Drain any connection queued right before the child exited.
    if (daemon_lfd >= 0) {
        accept_one_and_reply(daemon_lfd, "ok\n", res.daemon_msg, sizeof(res.daemon_msg), &res.daemon_hits);
    }
    if (ctl_lfd >= 0) {
        accept_one_and_reply(ctl_lfd, "{\"ok\":true}\n", res.ctl_msg, sizeof(res.ctl_msg), &res.ctl_hits);
    }
    if (WIFEXITED(status)) res.exit_code = WEXITSTATUS(status);
    return res;
}

typedef struct {
    const char *label;
    const char *args[8];
    const char *env_ctl;
    int         want_exit;
    const char *want_msg; // NULL means no daemon socket connection expected.
} Case;

static void check_parse_argv(void) {
    LinuxShell s;
    bool want_quit = false;

    memset(&s, 0, sizeof(s));
    const char *const dl_argv[] = { "switchblade", "switchblade://mode/emoji" };
    sb_sh_parse_argv(&s, 2, dl_argv, NULL, &want_quit);
    if (!s.single_instance || !s.daemon_mode || want_quit) {
        fprintf(stderr, "FAIL [parse_argv cold deep link]: single_instance=%d daemon_mode=%d want_quit=%d\n",
                s.single_instance, s.daemon_mode, want_quit);
        exit(1);
    }

    memset(&s, 0, sizeof(s));
    const char *const res_argv[] = { "switchblade", "--demo", "--resident" };
    sb_sh_parse_argv(&s, 3, res_argv, NULL, &want_quit);
    if (s.single_instance || !s.daemon_mode || want_quit) {
        fprintf(stderr, "FAIL [parse_argv demo resident]: single_instance=%d daemon_mode=%d\n",
                s.single_instance, s.daemon_mode);
        exit(1);
    }

    memset(&s, 0, sizeof(s));
    const char *const val_argv[] = { "switchblade", "--hotkey", "ctl" };
    sb_sh_parse_argv(&s, 3, val_argv, NULL, &want_quit);
    if (!s.single_instance || !s.daemon_mode) {
        fprintf(stderr, "FAIL [parse_argv option value]: single_instance=%d daemon_mode=%d\n",
                s.single_instance, s.daemon_mode);
        exit(1);
    }
}

static int check_socket_bind_and_liveness(const char *self_exe) {
    char dir[] = "/tmp/sb-daemon-bind-XXXXXX";
    if (!mkdtemp(dir)) {
        perror("mkdtemp bind");
        exit(1);
    }
    int cases = 0;

    // 1. Stale/closed socket (ECONNREFUSED) is unlinked and replaced with a 0600 listener.
    {
        char path[128];
        snprintf(path, sizeof(path), "%s/stale.sock", dir);
        int old_fd = bind_unix_listener(path);
        struct stat before;
        if (lstat(path, &before) != 0 || !S_ISSOCK(before.st_mode)) {
            fprintf(stderr, "FAIL [stale setup]: lstat failed\n");
            exit(1);
        }
        // Pin the old inode with O_PATH so the filesystem cannot reuse its inode number after unlink.
        int pin_fd = open(path, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (pin_fd < 0) {
            perror("open O_PATH stale");
            exit(1);
        }
        close(old_fd);

        SbDaemonCmdStatus st = sb_sh_send_daemon_cmd_status(path, "ping\n");
        if (st != SB_DAEMON_CMD_UNREACHABLE) {
            fprintf(stderr, "FAIL [stale send]: got status=%d, want UNREACHABLE\n", (int)st);
            exit(1);
        }
        int new_fd = sb_sh_bind_daemon_socket(path);
        if (new_fd < 0) {
            fprintf(stderr, "FAIL [stale bind]: fd=%d errno=%d (%s)\n", new_fd, errno, strerror(errno));
            exit(1);
        }
        struct stat after;
        if (lstat(path, &after) != 0 || !S_ISSOCK(after.st_mode) ||
            (after.st_mode & 0777) != 0600 || after.st_ino == before.st_ino) {
            fprintf(stderr, "FAIL [stale replace]: mode=%o old_ino=%llu new_ino=%llu\n",
                    (unsigned)(after.st_mode & 0777),
                    (unsigned long long)before.st_ino, (unsigned long long)after.st_ino);
            exit(1);
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
        int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (probe < 0 || connect(probe, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            fprintf(stderr, "FAIL [stale reconnect]: errno=%d (%s)\n", errno, strerror(errno));
            exit(1);
        }
        int accepted = accept4(new_fd, NULL, NULL, SOCK_CLOEXEC);
        if (accepted < 0) {
            fprintf(stderr, "FAIL [stale accept]: errno=%d (%s)\n", errno, strerror(errno));
            exit(1);
        }
        close(accepted);
        close(probe);
        close(pin_fd);
        close(new_fd);
        unlink(path);
        cases++;
    }

    // 2. Live-but-silent listener (queues connection, never replies within timeout) is not unlinked,
    //    and both the pre-main constructor and sb_sh_claim_daemon_socket decline to start a duplicate.
    {
        char path[128];
        snprintf(path, sizeof(path), "%s/switchblade.sock", dir);
        int live_fd = bind_unix_listener(path);
        struct stat before;
        if (lstat(path, &before) != 0) {
            perror("lstat silent");
            exit(1);
        }

        SbDaemonCmdStatus st = sb_sh_send_daemon_cmd_status(path, "toggle\n");
        if (st != SB_DAEMON_CMD_BUSY) {
            fprintf(stderr, "FAIL [silent send]: got status=%d, want BUSY\n", (int)st);
            exit(1);
        }
        errno = 0;
        int dup_fd = sb_sh_bind_daemon_socket(path);
        int berr = errno;
        if (dup_fd != -1 || berr != EADDRINUSE) {
            fprintf(stderr, "FAIL [silent bind]: got fd=%d errno=%d, want -1/EADDRINUSE\n", dup_fd, berr);
            exit(1);
        }
        struct stat after;
        if (lstat(path, &after) != 0 || !S_ISSOCK(after.st_mode) || after.st_ino != before.st_ino) {
            fprintf(stderr, "FAIL [silent preserved]: socket was unlinked or replaced\n");
            exit(1);
        }

        // Constructor child must exit 0 instead of falling through to main() (EXIT_FALLTHROUGH).
        const char *const bare_args[] = { NULL };
        RunResult r = run_child(self_exe, bare_args, dir, NULL, NULL, -1, -1, true, false);
        if (r.exit_code != 0) {
            fprintf(stderr, "FAIL [silent ctor]: got exit=%d, want 0\n", r.exit_code);
            exit(1);
        }
        if (lstat(path, &after) != 0 || !S_ISSOCK(after.st_mode) || after.st_ino != before.st_ino) {
            fprintf(stderr, "FAIL [silent ctor preserved]: socket was unlinked or replaced\n");
            exit(1);
        }

        // sb_sh_claim_daemon_socket must return false while live, then reclaim once closed.
        const char *prev_xdg = getenv("XDG_RUNTIME_DIR");
        char saved_xdg[PATH_MAX] = { 0 };
        bool had_xdg = prev_xdg != NULL;
        if (had_xdg) snprintf(saved_xdg, sizeof(saved_xdg), "%s", prev_xdg);
        setenv("XDG_RUNTIME_DIR", dir, 1);

        LinuxShell s;
        memset(&s, 0, sizeof(s));
        s.daemon_fd = -1;
        if (sb_sh_claim_daemon_socket(&s) || s.daemon_fd != -1 || s.sock_path[0] != '\0') {
            fprintf(stderr, "FAIL [silent claim]: claimed live daemon (fd=%d path='%s')\n",
                    s.daemon_fd, s.sock_path);
            exit(1);
        }
        if (lstat(path, &after) != 0 || !S_ISSOCK(after.st_mode) || after.st_ino != before.st_ino) {
            fprintf(stderr, "FAIL [silent claim preserved]: socket was unlinked or replaced\n");
            exit(1);
        }

        close(live_fd);
        memset(&s, 0, sizeof(s));
        s.daemon_fd = -1;
        if (!sb_sh_claim_daemon_socket(&s) || s.daemon_fd < 0 || strcmp(s.sock_path, path) != 0) {
            fprintf(stderr, "FAIL [stale claim]: failed to reclaim stale socket (fd=%d path='%s')\n",
                    s.daemon_fd, s.sock_path);
            exit(1);
        }
        close(s.daemon_fd);
        unlink(path);

        if (had_xdg) setenv("XDG_RUNTIME_DIR", saved_xdg, 1);
        else unsetenv("XDG_RUNTIME_DIR");
        cases++;
    }

    // 3. Live listener with a full listen backlog (connect() -> EAGAIN) is not unlinked.
    {
        char path[128];
        snprintf(path, sizeof(path), "%s/full.sock", dir);
        int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
        if (lfd < 0 || bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
            chmod(path, 0600) != 0 || listen(lfd, 1) != 0) {
            perror("full.sock setup");
            exit(1);
        }
        struct stat before;
        if (lstat(path, &before) != 0) {
            perror("lstat full");
            exit(1);
        }
        int fillers[16];
        int nfill = 0;
        bool saw_eagain = false;
        while (nfill < (int)(sizeof(fillers) / sizeof(fillers[0]))) {
            int cfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (cfd < 0) break;
            if (connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                fillers[nfill++] = cfd;
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) saw_eagain = true;
            close(cfd);
            break;
        }
        if (!saw_eagain) {
            fprintf(stderr, "FAIL [full backlog setup]: did not hit EAGAIN after %d connects\n", nfill);
            exit(1);
        }
        errno = 0;
        int dup_fd = sb_sh_bind_daemon_socket(path);
        int berr = errno;
        struct stat after;
        if (dup_fd != -1 || berr != EADDRINUSE ||
            lstat(path, &after) != 0 || !S_ISSOCK(after.st_mode) || after.st_ino != before.st_ino) {
            fprintf(stderr, "FAIL [full backlog bind]: fd=%d errno=%d\n", dup_fd, berr);
            exit(1);
        }
        for (int i = 0; i < nfill; i++) close(fillers[i]);
        close(lfd);
        unlink(path);
        cases++;
    }

    // 4. Non-socket regular file, symlink to a stale socket, and dangling symlink are not unlinked.
    {
        char reg_path[128], target_path[128], sym_path[128], dang_path[128];
        snprintf(reg_path, sizeof(reg_path), "%s/regular.sock", dir);
        snprintf(target_path, sizeof(target_path), "%s/target.sock", dir);
        snprintf(sym_path, sizeof(sym_path), "%s/sym.sock", dir);
        snprintf(dang_path, sizeof(dang_path), "%s/dangling.sock", dir);

        int rfd = open(reg_path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (rfd < 0) {
            perror("open regular.sock");
            exit(1);
        }
        close(rfd);
        struct stat reg_before, reg_after;
        if (lstat(reg_path, &reg_before) != 0) exit(1);
        errno = 0;
        if (sb_sh_bind_daemon_socket(reg_path) != -1 || errno != EEXIST ||
            lstat(reg_path, &reg_after) != 0 || !S_ISREG(reg_after.st_mode) ||
            reg_after.st_ino != reg_before.st_ino) {
            fprintf(stderr, "FAIL [regular file]: errno=%d\n", errno);
            exit(1);
        }

        int tfd = bind_unix_listener(target_path);
        close(tfd);
        if (symlink(target_path, sym_path) != 0) {
            perror("symlink stale");
            exit(1);
        }
        struct stat sym_before, sym_after, tgt_after;
        if (lstat(sym_path, &sym_before) != 0) exit(1);
        errno = 0;
        if (sb_sh_bind_daemon_socket(sym_path) != -1 || errno != EEXIST ||
            lstat(sym_path, &sym_after) != 0 || !S_ISLNK(sym_after.st_mode) ||
            sym_after.st_ino != sym_before.st_ino ||
            lstat(target_path, &tgt_after) != 0 || !S_ISSOCK(tgt_after.st_mode)) {
            fprintf(stderr, "FAIL [symlink to stale socket]: errno=%d\n", errno);
            exit(1);
        }

        if (symlink("/nonexistent-switchblade-daemon-target", dang_path) != 0) {
            perror("symlink dangling");
            exit(1);
        }
        struct stat dang_after;
        errno = 0;
        if (sb_sh_bind_daemon_socket(dang_path) != -1 || errno != EEXIST ||
            lstat(dang_path, &dang_after) != 0 || !S_ISLNK(dang_after.st_mode)) {
            fprintf(stderr, "FAIL [dangling symlink]: errno=%d\n", errno);
            exit(1);
        }

        unlink(dang_path);
        unlink(sym_path);
        unlink(target_path);
        unlink(reg_path);
        cases++;
    }

    // 5. Socket that denies connect() (EACCES) is not unlinked when running unprivileged.
    if (geteuid() != 0) {
        char path[128];
        snprintf(path, sizeof(path), "%s/noperm.sock", dir);
        int lfd = bind_unix_listener(path);
        if (chmod(path, 0000) != 0) {
            perror("chmod 0000");
            exit(1);
        }
        struct stat before, after;
        if (lstat(path, &before) != 0) exit(1);
        errno = 0;
        int dup_fd = sb_sh_bind_daemon_socket(path);
        int berr = errno;
        if (dup_fd != -1 || berr != EACCES ||
            lstat(path, &after) != 0 || !S_ISSOCK(after.st_mode) || after.st_ino != before.st_ino) {
            fprintf(stderr, "FAIL [noperm socket]: fd=%d errno=%d\n", dup_fd, berr);
            exit(1);
        }
        close(lfd);
        unlink(path);
        cases++;
    }

    rmdir(dir);
    return cases;
}

static void check_real_binary(const char *bin, const char *rt_dir, const char *sb_home,
                              int daemon_lfd, int ctl_lfd) {
    {
        const char *const args[] = { NULL };
        RunResult r = run_child(bin, args, rt_dir, sb_home, NULL, daemon_lfd, ctl_lfd, false, true);
        if (r.exit_code != 0 || r.daemon_hits != 1 || strcmp(r.daemon_msg, "toggle\n") != 0 || r.ctl_hits != 0) {
            fprintf(stderr, "FAIL [bin bare]: exit=%d daemon_hits=%d msg='%s' ctl_hits=%d\n",
                    r.exit_code, r.daemon_hits, r.daemon_msg, r.ctl_hits);
            exit(1);
        }
    }
    {
        const char *const args[] = { "switchblade://mode/emoji", NULL };
        RunResult r = run_child(bin, args, rt_dir, sb_home, NULL, daemon_lfd, ctl_lfd, false, true);
        if (r.exit_code != 0 || r.daemon_hits != 0 || r.ctl_hits != 1 ||
            strstr(r.ctl_msg, "open_url") == NULL || strstr(r.ctl_msg, "switchblade://mode/emoji") == NULL) {
            fprintf(stderr, "FAIL [bin deep link]: exit=%d daemon_hits=%d daemon='%s' ctl_hits=%d ctl='%s'\n",
                    r.exit_code, r.daemon_hits, r.daemon_msg, r.ctl_hits, r.ctl_msg);
            exit(1);
        }
    }
    {
        const char *const args[] = { "switchblade://bogus", NULL };
        RunResult r = run_child(bin, args, rt_dir, sb_home, NULL, daemon_lfd, ctl_lfd, false, true);
        if (r.exit_code == 0 || r.daemon_hits != 0 || r.ctl_hits != 0) {
            fprintf(stderr, "FAIL [bin bogus url]: exit=%d daemon_hits=%d ctl_hits=%d\n",
                    r.exit_code, r.daemon_hits, r.ctl_hits);
            exit(1);
        }
    }
    {
        const char *const args[] = { "opencode_url", "get", NULL };
        RunResult r = run_child(bin, args, rt_dir, sb_home, NULL, daemon_lfd, ctl_lfd, false, true);
        if (r.exit_code != 0 || r.daemon_hits != 0 || r.ctl_hits != 1 ||
            strstr(r.ctl_msg, "opencode_url") == NULL) {
            fprintf(stderr, "FAIL [bin opencode_url get]: exit=%d daemon_hits=%d ctl_hits=%d ctl='%s'\n",
                    r.exit_code, r.daemon_hits, r.ctl_hits, r.ctl_msg);
            exit(1);
        }
    }
}

int main(int argc, char **argv) {
    const char *child = getenv("SB_DAEMON_TEST_CHILD");
    if (child && strcmp(child, "1") == 0) {
        return EXIT_FALLTHROUGH;
    }

    const char *bin_path = NULL;
    if (argc == 3 && strcmp(argv[1], "--bin") == 0) {
        bin_path = argv[2];
    } else if (argc != 1) {
        fprintf(stderr, "usage: %s [--bin PATH]\n", argv[0]);
        return 2;
    }

    char self_exe[PATH_MAX];
    ssize_t sl = readlink("/proc/self/exe", self_exe, sizeof(self_exe) - 1);
    if (sl <= 0) {
        perror("readlink /proc/self/exe");
        return 1;
    }
    self_exe[sl] = '\0';

    char rt_dir[] = "/tmp/sb-daemon-rt-XXXXXX";
    if (!mkdtemp(rt_dir)) {
        perror("mkdtemp rt");
        return 1;
    }
    char daemon_sock[128];
    snprintf(daemon_sock, sizeof(daemon_sock), "%s/switchblade.sock", rt_dir);
    int daemon_lfd = bind_unix_listener(daemon_sock);

    static const Case kCases[] = {
        { "bare summon",             { NULL },                                                   NULL, 0, "toggle\n" },
        { "--show",                  { "--show", NULL },                                         NULL, 0, "show\n" },
        { "show",                    { "show", NULL },                                           NULL, 0, "show\n" },
        { "--hide",                  { "--hide", NULL },                                         NULL, 0, "hide\n" },
        { "hide",                    { "hide", NULL },                                           NULL, 0, "hide\n" },
        { "--toggle",                { "--toggle", NULL },                                       NULL, 0, "toggle\n" },
        { "toggle",                  { "toggle", NULL },                                         NULL, 0, "toggle\n" },
        { "--quit",                  { "--quit", NULL },                                         NULL, 0, "quit\n" },
        { "quit",                    { "quit", NULL },                                           NULL, 0, "quit\n" },
        { "--hidden",                { "--hidden", NULL },                                       NULL, 0, "ping\n" },
        { "--background",            { "--background", NULL },                                   NULL, 0, "ping\n" },
        { "--doctor",                { "--doctor", NULL },                                       NULL, EXIT_DOCTOR, NULL },
        { "doctor",                  { "doctor", NULL },                                         NULL, EXIT_DOCTOR, NULL },
        { "--hotkey value",          { "--hotkey", "opt+space", NULL },                          NULL, 0, "toggle\n" },
        { "--mode value",            { "--mode", "emoji", NULL },                                NULL, 0, "toggle\n" },
        { "--hotkey verb value",     { "--hotkey", "show", NULL },                               NULL, 0, "toggle\n" },
        { "multi value + bg",        { "--root", "/tmp/x", "--glass", "dusk", "--background", NULL }, NULL, 0, "ping\n" },
        { "--hotkey missing value",  { "--hotkey", NULL },                                       NULL, EXIT_FALLTHROUGH, NULL },
        { "deep link mode",          { "switchblade://mode/emoji", NULL },                       NULL, EXIT_FALLTHROUGH, NULL },
        { "dev deep link",           { "switchblade-dev://mode/emoji", NULL },                   NULL, EXIT_FALLTHROUGH, NULL },
        { "bogus deep link",         { "switchblade://bogus", NULL },                            NULL, EXIT_FALLTHROUGH, NULL },
        { "flag value + deep link",  { "--hotkey", "opt+space", "switchblade://mode/emoji", NULL }, NULL, EXIT_FALLTHROUGH, NULL },
        { "-- then deep link",       { "--", "switchblade://mode/emoji", NULL },                 NULL, EXIT_FALLTHROUGH, NULL },
        { "-- then --show",          { "--", "--show", NULL },                                   NULL, EXIT_FALLTHROUGH, NULL },
        { "opencode_url alias",      { "opencode_url", "get", NULL },                            NULL, EXIT_FALLTHROUGH, NULL },
        { "opencode_password alias", { "opencode_password", "--clear", NULL },                   NULL, EXIT_FALLTHROUGH, NULL },
        { "open subcommand",         { "open", "switchblade://mode/emoji", NULL },               NULL, EXIT_FALLTHROUGH, NULL },
        { "commands subcommand",     { "commands", NULL },                                       NULL, EXIT_FALLTHROUGH, NULL },
        { "ctl status",              { "ctl", "status", NULL },                                  NULL, EXIT_FALLTHROUGH, NULL },
        { "ctl quit",                { "ctl", "quit", NULL },                                    NULL, EXIT_FALLTHROUGH, NULL },
        { "ctl doctor",              { "ctl", "doctor", NULL },                                  NULL, EXIT_FALLTHROUGH, NULL },
        { "mcp",                     { "mcp", NULL },                                            NULL, EXIT_FALLTHROUGH, NULL },
        { "ext list",                { "ext", "list", NULL },                                    NULL, EXIT_FALLTHROUGH, NULL },
        { "gif",                     { "gif", "https://example.com/a.mp4", NULL },               NULL, EXIT_FALLTHROUGH, NULL },
        { "show --help",             { "show", "--help", NULL },                                 NULL, EXIT_FALLTHROUGH, NULL },
        { "quit --help",             { "quit", "--help", NULL },                                 NULL, EXIT_FALLTHROUGH, NULL },
        { "quit --bogus",            { "quit", "--bogus", NULL },                                NULL, EXIT_FALLTHROUGH, NULL },
        { "quit -x",                 { "quit", "-x", NULL },                                     NULL, EXIT_FALLTHROUGH, NULL },
        { "quit empty arg",          { "quit", "", NULL },                                       NULL, EXIT_FALLTHROUGH, NULL },
        { "quit --",                 { "quit", "--", NULL },                                     NULL, EXIT_FALLTHROUGH, NULL },
        { "quit extra verb",         { "quit", "show", NULL },                                   NULL, EXIT_FALLTHROUGH, NULL },
        { "quit --hidden",           { "quit", "--hidden", NULL },                               NULL, EXIT_FALLTHROUGH, NULL },
        { "--quit --bogus",          { "--quit", "--bogus", NULL },                              NULL, EXIT_FALLTHROUGH, NULL },
        { "hide --bogus",            { "hide", "--bogus", NULL },                                NULL, EXIT_FALLTHROUGH, NULL },
        { "show --bogus",            { "show", "--bogus", NULL },                                NULL, EXIT_FALLTHROUGH, NULL },
        { "toggle --bogus",          { "toggle", "--bogus", NULL },                              NULL, EXIT_FALLTHROUGH, NULL },
        { "bare --bogus",            { "--bogus", NULL },                                        NULL, EXIT_FALLTHROUGH, NULL },
        { "--socket show",           { "--socket", "/tmp/other.sock", "show", NULL },            NULL, EXIT_FALLTHROUGH, NULL },
        { "env control sock",        { NULL },                                                   "/tmp/other.sock", EXIT_FALLTHROUGH, NULL },
    };

    size_t ncases = sizeof(kCases) / sizeof(kCases[0]);
    for (size_t i = 0; i < ncases; i++) {
        const Case *c = &kCases[i];
        RunResult r = run_child(self_exe, c->args, rt_dir, NULL, c->env_ctl, daemon_lfd, -1, true, false);
        int want_hits = c->want_msg ? 1 : 0;
        const char *want_msg = c->want_msg ? c->want_msg : "";
        if (r.exit_code != c->want_exit || r.daemon_hits != want_hits || strcmp(r.daemon_msg, want_msg) != 0) {
            fprintf(stderr, "FAIL [%s]: got exit=%d hits=%d msg='%s', want exit=%d hits=%d msg='%s'\n",
                    c->label, r.exit_code, r.daemon_hits, r.daemon_msg, c->want_exit, want_hits, want_msg);
            close(daemon_lfd);
            unlink(daemon_sock);
            rmdir(rt_dir);
            return 1;
        }
    }

    // Offline: bare `quit` and `hide` fall through to main() so the control CLI reports
    // the missing daemon (JSON error, exit 1), while legacy `--quit`/`--hide` exit 0.
    {
        char off_dir[] = "/tmp/sb-daemon-off-XXXXXX";
        if (!mkdtemp(off_dir)) {
            perror("mkdtemp off");
            return 1;
        }
        static const Case kOffline[] = {
            { "offline quit",   { "quit", NULL },   NULL, EXIT_FALLTHROUGH, NULL },
            { "offline hide",   { "hide", NULL },   NULL, EXIT_FALLTHROUGH, NULL },
            { "offline --quit", { "--quit", NULL }, NULL, 0, NULL },
            { "offline --hide", { "--hide", NULL }, NULL, 0, NULL },
        };
        for (size_t i = 0; i < sizeof(kOffline) / sizeof(kOffline[0]); i++) {
            const Case *c = &kOffline[i];
            RunResult r = run_child(self_exe, c->args, off_dir, NULL, NULL, -1, -1, true, false);
            if (r.exit_code != c->want_exit) {
                fprintf(stderr, "FAIL [%s]: got exit=%d, want %d\n", c->label, r.exit_code, c->want_exit);
                rmdir(off_dir);
                return 1;
            }
        }
        rmdir(off_dir);
    }

    check_parse_argv();
    int bind_cases = check_socket_bind_and_liveness(self_exe);

    if (bin_path) {
        char sb_home[] = "/tmp/sb-daemon-home-XXXXXX";
        if (!mkdtemp(sb_home)) {
            perror("mkdtemp home");
            return 1;
        }
        char ctl_sock[128];
        snprintf(ctl_sock, sizeof(ctl_sock), "%s/control.sock", sb_home);
        int ctl_lfd = bind_unix_listener(ctl_sock);
        check_real_binary(bin_path, rt_dir, sb_home, daemon_lfd, ctl_lfd);
        close(ctl_lfd);
        unlink(ctl_sock);
        rmdir(sb_home);
    }

    close(daemon_lfd);
    unlink(daemon_sock);
    rmdir(rt_dir);
    printf("daemon_linux_test: %zu constructor cases + 3 parse_argv cases + %d socket bind cases%s passed\n",
           ncases, bind_cases, bin_path ? " + 4 binary two-socket cases" : "");
    return 0;
}
