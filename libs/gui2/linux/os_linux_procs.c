// Linux /proc running-app detection, app lifecycle (quit/force-quit/restart), and process listing
// with listening TCP port resolution via /proc/net/tcp{,6} socket inodes.
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_desktop.h"
#include "os_linux_procs.h"
#include "os_linux_procs_cache.h"

#define OS_LIN_MAX_RUNNING_PROCS 512u
#define OS_LIN_CMDLINE_MAX       4096u

static const char *path_base(const char *p) {
    const char *sl = strrchr(p, '/');
    return sl ? (sl + 1) : p;
}

static bool is_self_bin(const char *name) {
    if (!name || !name[0]) return false;
    return strcasecmp(name, "switchblade") == 0 || strcasecmp(name, "switchblade-dev") == 0;
}

bool os_lin_is_generic_bin(const char *name) {
    if (!name || !name[0] || is_self_bin(name)) return true;
    static const char *const k_generic[] = {
        "env", "sh", "bash", "dash", "zsh", "fish", "ksh", "ash", "csh", "tcsh", "mksh",
        "perl", "ruby", "node", "nodejs", "bun", "deno", "electron", "java", "javaw",
        "lua", "php", "tclsh", "wish", "awk", "gawk",
        "flatpak", "flatpak-spawn", "snap", "snapctl", "bwrap", "firejail",
        "gio", "xdg-open", "dbus-send", "dbus-launch", "dbus-run-session",
        "gtk-launch", "gapplication", "systemd-run", "nohup", "nice", "ionice",
        "setsid", "stdbuf", "timeout", "taskset", "chrt", "exec",
        "pkexec", "sudo", "doas", "wine", "wine64", "proton",
        "gamemoderun", "prime-run", "mangohud", "uwsm", "app2unit", "dex",
    };
    for (size_t i = 0; i < sizeof(k_generic) / sizeof(k_generic[0]); i++) {
        if (strcasecmp(name, k_generic[i]) == 0) return true;
    }
    if (strncasecmp(name, "python", 6) == 0 && isdigit((unsigned char)name[6])) return true;
    if (strcasecmp(name, "python") == 0) return true;
    if (strncasecmp(name, "electron", 8) == 0 && isdigit((unsigned char)name[8])) return true;
    return false;
}

static bool is_valid_id_chars(const char *s, size_t len, int min_dots) {
    if (!s || len == 0 || s[0] == '-' || s[0] == '.' || s[len - 1u] == '.') return false;
    int dots = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.') { if (i > 0 && s[i - 1u] == '.') return false; dots++; }
        else if (!(isalnum(c) || c == '_' || c == '-')) return false;
    }
    return dots >= min_dots;
}

static bool str_in(const char *s, const char *const *list, size_t n) {
    for (size_t i = 0; i < n; i++) if (strcmp(s, list[i]) == 0) return true;
    return false;
}

static bool parse_flatpak_run_id(char *const *argv, size_t argc, size_t i, char *out, size_t out_sz, size_t *next_out) {
    static const char *const k_glob[] = { "--user", "--system", "-v", "--verbose", "--ostree-verbose" };
    static const char *const k_bool[] = {
        "--user", "--system", "-v", "--verbose", "--ostree-verbose", "-d", "--devel",
        "--file-forwarding", "--die-with-parent", "--no-a11y-bus", "--no-documents-portal",
        "--sandbox", "--parent-expose-pids", "--parent-share-pids",
        "--log-session-bus", "--log-system-bus", "--log-a11y-bus", "--no-session-bus-proxy",
    };
    while (i < argc && argv[i] && argv[i][0] == '-') {
        if (str_in(argv[i], k_glob, sizeof(k_glob) / sizeof(k_glob[0])) ||
            strncmp(argv[i], "--installation=", 15) == 0) i++;
        else return false;
    }
    if (i >= argc || !argv[i] || strcmp(argv[i], "run") != 0) return false;
    i++;
    while (i < argc && argv[i] && argv[i][0] == '-') {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; break; }
        if (str_in(a, k_bool, sizeof(k_bool) / sizeof(k_bool[0])) ||
            (a[1] == '-' && strchr(a, '=') != NULL)) {
            i++;
        } else {
            return false; // unknown flag that may consume the next token; fail closed
        }
    }
    if (i >= argc || !argv[i]) return false;
    size_t len = strlen(argv[i]);
    if (len >= out_sz || !is_valid_id_chars(argv[i], len, 2)) return false;
    memcpy(out, argv[i], len + 1u);
    if (next_out) *next_out = i + 1u;
    return true;
}

static bool copy_snap_pkg(const char *tok, char *out, size_t out_sz) {
    if (!tok || !tok[0]) return false;
    size_t len = strcspn(tok, ".");
    if (len == 0 || len >= out_sz || !is_valid_id_chars(tok, len, 0)) return false;
    memcpy(out, tok, len);
    out[len] = 0;
    return true;
}

static bool parse_snap_run_pkg(char *const *argv, size_t argc, size_t i, char *out, size_t out_sz, size_t *next_out) {
    if (i >= argc || !argv[i] || strcmp(argv[i], "run") != 0) return false;
    i++;
    while (i < argc && argv[i] && argv[i][0] == '-') {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; break; }
        if (strcmp(a, "--trace-exec") == 0 || strcmp(a, "--debug-log") == 0 ||
            strncmp(a, "--timer=", 8) == 0 || strncmp(a, "--strace=", 9) == 0) {
            i++;
        } else {
            return false;
        }
    }
    if (i >= argc || !argv[i] || !copy_snap_pkg(argv[i], out, out_sz)) return false;
    if (next_out) *next_out = i + 1u;
    return true;
}

// Unwrap transparent prefix wrappers (env, nohup, nice, setsid, dbus-launch, systemd-run, etc.),
// identify flatpak run <app-id> and snap run <pkg> / /snap/bin/<pkg>, and fail closed on generic
// interpreters/wrappers so Quit/Restart never signals unrelated wrapper processes.
static void parse_exec_target_argv(char *const *argv, size_t argc, OsLinAppTarget *out) {
    size_t i = 0;
    while (i < argc && argv[i] && argv[i][0]) {
        const char *b = path_base(argv[i]);
        if (strcmp(b, "env") == 0) {
            if (!os_lin_skip_env_args(argv, argc, &i)) return;
        } else if (strcmp(b, "nohup") == 0 || strcmp(b, "gamemoderun") == 0 ||
                   strcmp(b, "prime-run") == 0 || strcmp(b, "mangohud") == 0) {
            i++;
            if (i < argc && argv[i] && strcmp(argv[i], "--") == 0) i++;
        } else if (strcmp(b, "setsid") == 0) {
            i++;
            while (i < argc && argv[i] && argv[i][0] == '-') {
                const char *a = argv[i];
                if (strcmp(a, "--") == 0) { i++; break; }
                if (strcmp(a, "-f") == 0 || strcmp(a, "-w") == 0 || strcmp(a, "-c") == 0 ||
                    strcmp(a, "--fork") == 0 || strcmp(a, "--wait") == 0 || strcmp(a, "--ctty") == 0) i++;
                else return;
            }
        } else if (strcmp(b, "nice") == 0) {
            i++;
            while (i < argc && argv[i] && argv[i][0] == '-') {
                const char *a = argv[i];
                if (strcmp(a, "--") == 0) { i++; break; }
                if (strcmp(a, "-n") == 0 && i + 1u < argc) i += 2u;
                else if (strncmp(a, "--adjustment=", 13) == 0 || isdigit((unsigned char)a[1])) i++;
                else return;
            }
        } else if (strcmp(b, "dbus-launch") == 0) {
            i++;
            while (i < argc && argv[i] && argv[i][0] == '-') {
                const char *a = argv[i];
                if (strcmp(a, "--") == 0) { i++; break; }
                if (strcmp(a, "--exit-with-session") == 0 || strcmp(a, "--exit-with-x11") == 0) i++;
                else return;
            }
        } else if (strcmp(b, "systemd-run") == 0) {
            static const char *const k_sr[] = { "--user", "--scope", "--quiet", "-q", "--collect", "--same-dir" };
            i++;
            while (i < argc && argv[i] && argv[i][0] == '-') {
                const char *a = argv[i];
                if (strcmp(a, "--") == 0) { i++; break; }
                if (str_in(a, k_sr, sizeof(k_sr) / sizeof(k_sr[0])) || (a[1] == '-' && strchr(a, '=') != NULL)) i++;
                else if ((strcmp(a, "-u") == 0 || strcmp(a, "-p") == 0) && i + 1u < argc) i += 2u;
                else return;
            }
        } else {
            break;
        }
    }
    if (i >= argc || !argv[i] || !argv[i][0]) return;
    const char *tok = argv[i];
    const char *base = path_base(tok);
    size_t next = 0u;
    if (strcmp(base, "flatpak") == 0) {
        out->is_sandbox_wrapper = true;
        out->wm_class[0] = 0;
        if (parse_flatpak_run_id(argv, argc, i + 1u, out->value, sizeof(out->value), &next)) {
            if (os_lin_is_chromium_webapp_argv(out->value, true, argv, argc, next)) out->value[0] = 0;
            else out->kind = OS_LIN_TARGET_FLATPAK;
        }
        return;
    }
    if (strcmp(base, "snap") == 0) {
        out->is_sandbox_wrapper = true;
        out->wm_class[0] = 0;
        if (parse_snap_run_pkg(argv, argc, i + 1u, out->value, sizeof(out->value), &next)) {
            if (is_self_bin(out->value)) { out->is_self = true; out->value[0] = 0; }
            else if (os_lin_is_chromium_webapp_argv(out->value, false, argv, argc, next)) out->value[0] = 0;
            else out->kind = OS_LIN_TARGET_SNAP;
        }
        return;
    }
    if (strncmp(tok, "/snap/bin/", 10) == 0 && tok[10] != '\0') {
        out->is_sandbox_wrapper = true;
        out->wm_class[0] = 0;
        if (copy_snap_pkg(tok + 10, out->value, sizeof(out->value))) {
            if (is_self_bin(out->value)) { out->is_self = true; out->value[0] = 0; }
            else if (os_lin_is_chromium_webapp_argv(out->value, false, argv, argc, i + 1u)) out->value[0] = 0;
            else out->kind = OS_LIN_TARGET_SNAP;
        }
        return;
    }
    if (is_self_bin(base)) { out->is_self = true; out->wm_class[0] = 0; return; }
    if (os_lin_is_chromium_webapp_argv(base, false, argv, argc, i + 1u)) { out->wm_class[0] = 0; return; }
    if (!os_lin_is_generic_bin(base)) {
        out->kind = OS_LIN_TARGET_BIN;
        snprintf(out->value, sizeof(out->value), "%s", base);
    }
}

void os_lin_parse_exec_target(const char *exec_line, const char *wm_class, OsLinAppTarget *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (wm_class && wm_class[0]) {
        if (is_self_bin(wm_class)) { out->is_self = true; return; }
        if (!os_lin_is_generic_bin(wm_class)) snprintf(out->wm_class, sizeof(out->wm_class), "%s", wm_class);
    }
    if (!exec_line || !exec_line[0]) return;
    OsLinExecArgv parsed = { 0 };
    if (!os_lin_parse_desktop_exec_argv_alloc(exec_line, NULL, NULL, NULL, &parsed)) return;
    parse_exec_target_argv(parsed.argv, parsed.argc, out);
    os_lin_exec_argv_free(&parsed);
}

void os_lin_exec_line_basename(const char *exec_line, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    OsLinAppTarget t;
    os_lin_parse_exec_target(exec_line, NULL, &t);
    if (t.kind == OS_LIN_TARGET_BIN) snprintf(out, out_sz, "%s", t.value);
    else out[0] = 0;
}

static bool parse_pid_dir_name(const char *name, uint64_t *pid_out) {
    if (!name || name[0] < '0' || name[0] > '9') return false;
    const char *end = NULL;
    uint64_t p = gui2_parse_u64(name, &end);
    if (!end || *end != '\0') return false;
    *pid_out = p;
    return true;
}

static void read_proc_comm(const char *proc_root, uint64_t pid, char *out, size_t out_sz) {
    out[0] = 0;
    char cpath[1024];
    int n = snprintf(cpath, sizeof(cpath), "%s/%llu/comm", proc_root, (unsigned long long)pid);
    if (n <= 0 || (size_t)n >= sizeof(cpath)) return;
    FILE *cf = fopen(cpath, "r");
    if (!cf) return;
    if (fgets(out, (int)out_sz, cf)) {
        size_t cl = strlen(out);
        while (cl > 0 && (out[cl - 1] == '\n' || out[cl - 1] == '\r')) out[--cl] = 0;
    }
    fclose(cf);
}

static void read_proc_sandbox_cgroup(const char *proc_root, uint64_t pid, OsLinProcName *cur) {
    char path[1024], line[512];
    int n = snprintf(path, sizeof(path), "%s/%llu/cgroup", proc_root, (unsigned long long)pid);
    if (n <= 0 || (size_t)n >= sizeof(path)) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        if (!cur->flatpak_id[0]) {
            const char *fp = strstr(line, "/app-flatpak-");
            if (fp) {
                fp += 13;
                const char *end = strstr(fp, ".scope");
                if (end) {
                    const char *dash = end;
                    while (dash > fp && dash[-1] != '-') dash--;
                    if (dash > fp + 1) {
                        char id[sizeof(cur->flatpak_id)];
                        size_t ulen = os_lin_unescape_systemd_id(fp, (size_t)(dash - 1 - fp), id, sizeof(id));
                        if (ulen > 0u && is_valid_id_chars(id, ulen, 2)) {
                            memcpy(cur->flatpak_id, id, ulen + 1u);
                        }
                    }
                }
            }
        }
        if (!cur->snap_pkg[0]) {
            const char *sp = strstr(line, "/snap.");
            if (sp) (void)copy_snap_pkg(sp + 6, cur->snap_pkg, sizeof(cur->snap_pkg));
        }
    }
    fclose(f);
}

static void read_proc_flatpak_info(const char *proc_root, uint64_t pid, char *out, size_t out_sz) {
    char path[1024], line[256];
    int n = snprintf(path, sizeof(path), "%s/%llu/root/.flatpak-info", proc_root, (unsigned long long)pid);
    if (n <= 0 || (size_t)n >= sizeof(path)) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    bool in_app = false;
    while (fgets(line, sizeof(line), f)) {
        size_t ll = strlen(line);
        while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r')) line[--ll] = 0;
        if (line[0] == '[') { in_app = (strcmp(line, "[Application]") == 0); continue; }
        if (in_app && strncmp(line, "name=", 5) == 0) {
            size_t len = strlen(line + 5);
            if (len < out_sz && is_valid_id_chars(line + 5, len, 2)) memcpy(out, line + 5, len + 1u);
            break;
        }
    }
    fclose(f);
}

// Reads NUL-separated /proc/<pid>/cmdline into buf and drops a trailing token that lacks a NUL
// when the buffer filled completely, so callers never mistake a truncated argument for a full name.
static size_t read_proc_cmdline_argv(const char *proc_root, uint64_t pid,
                                     char *buf, size_t buf_sz, char **argv, size_t max_args) {
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%llu/cmdline", proc_root, (unsigned long long)pid);
    if (n <= 0 || (size_t)n >= sizeof(path)) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    size_t total = 0;
    while (total < buf_sz) {
        ssize_t nr = read(fd, buf + total, buf_sz - total);
        if (nr < 0) { if (errno == EINTR) continue; close(fd); return 0; }
        if (nr == 0) break;
        total += (size_t)nr;
    }
    close(fd);
    if (total == 0) return 0;
    size_t argc = 0, off = 0;
    while (off < total && argc < max_args) {
        const char *nul = (const char *)memchr(buf + off, '\0', total - off);
        if (!nul) {
            if (total < buf_sz) { buf[total] = '\0'; argv[argc++] = buf + off; }
            break;
        }
        argv[argc++] = buf + off;
        off = (size_t)(nul - buf) + 1u;
    }
    return argc;
}

static bool accept_cmd_base(const char *arg, const char *comm, char *out, size_t out_sz) {
    if (!arg || !arg[0]) return false;
    const char *base = path_base(arg);
    size_t blen = strlen(base);
    if (blen < OS_LIN_COMM_MAX || blen >= out_sz || strncmp(base, comm, OS_LIN_COMM_MAX) != 0) return false;
    memcpy(out, base, blen + 1u);
    return true;
}

// Resolves the full basename for a 15-byte (possibly truncated) /proc/<pid>/comm from argv[0],
// or from the first non-option script operand of a known interpreter (after optional env wrappers).
// Fails closed on inline-code flags, unknown long options, or mismatched comm prefixes.
static void resolve_proc_cmd_base(char *const *argv, size_t argc, const char *comm,
                                  char *out, size_t out_sz) {
    if (argc == 0) return;
    if (accept_cmd_base(argv[0], comm, out, out_sz)) return;
    size_t i = 0;
    while (i < argc && strcmp(path_base(argv[i]), "env") == 0) {
        if (!os_lin_skip_env_args(argv, argc, &i)) return;
    }
    if (i >= argc) return;
    if (i > 0 && accept_cmd_base(argv[i], comm, out, out_sz)) return;

    static const char *const k_shells[] = {
        "sh", "bash", "dash", "zsh", "fish", "ksh", "ash", "csh", "tcsh", "mksh",
    };
    static const char *const k_other[] = {
        "perl", "ruby", "node", "nodejs", "bun", "deno", "lua", "php", "tclsh", "wish",
    };
    const char *ib = path_base(argv[i]);
    bool is_shell = str_in(ib, k_shells, sizeof(k_shells) / sizeof(k_shells[0]));
    bool is_py = !is_shell && (strcmp(ib, "python") == 0 ||
                               (strncmp(ib, "python", 6) == 0 && isdigit((unsigned char)ib[6])));
    bool is_other = !is_shell && !is_py && str_in(ib, k_other, sizeof(k_other) / sizeof(k_other[0]));
    if (!is_shell && !is_py && !is_other) return;

    i++;
    while (i < argc) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; break; }
        if (strcmp(a, "-") == 0) return;
        if (is_shell && a[0] == '+') {
            if (strcmp(a, "+o") == 0 && i + 1u < argc) { i += 2u; continue; }
            return;
        }
        if (a[0] != '-') break;
        if (a[1] == '-') {
            if (is_shell && strcmp(a, "--command") != 0 && strncmp(a, "--command=", 10) != 0 &&
                (strcmp(a, "--norc") == 0 || strcmp(a, "--noprofile") == 0 ||
                 strcmp(a, "--posix") == 0 || strcmp(a, "--login") == 0 || strchr(a, '=') != NULL)) {
                i++;
                continue;
            }
            return;
        }
        if (is_shell) {
            if (strchr(a + 1, 'c') || strchr(a + 1, 's')) return;
            if (a[strlen(a) - 1u] == 'o') { if (i + 1u >= argc) return; i += 2u; continue; }
        } else if (is_py) {
            if (strspn(a + 1, "bBdEhiIOqRsSuvVx") != strlen(a + 1)) return;
        } else if (strpbrk(a + 1, "ceEmprI") != NULL) return;
        i++;
    }
    if (i < argc) (void)accept_cmd_base(argv[i], comm, out, out_sz);
}

static void parse_proc_wrapper_cmdline(char *const *argv, size_t argc, OsLinProcName *cur) {
    if (argc < 3u) return;
    const char *b0 = path_base(argv[0]);
    if (!cur->flatpak_id[0] && strcmp(b0, "flatpak") == 0) {
        (void)parse_flatpak_run_id(argv, argc, 1u, cur->flatpak_id, sizeof(cur->flatpak_id), NULL);
    } else if (!cur->snap_pkg[0] && strcmp(b0, "snap") == 0) {
        (void)parse_snap_run_pkg(argv, argc, 1u, cur->snap_pkg, sizeof(cur->snap_pkg), NULL);
    }
}

static void read_proc_identity(const char *proc_root, uint64_t pid, OsLinProcName *cur) {
    memset(cur, 0, sizeof(*cur));
    char epath[1024], exe[1024] = { 0 };
    int n = snprintf(epath, sizeof(epath), "%s/%llu/exe", proc_root, (unsigned long long)pid);
    if (n > 0 && (size_t)n < sizeof(epath)) {
        ssize_t el = readlink(epath, exe, sizeof(exe) - 1u);
        if (el > 0) {
            exe[el] = 0;
            static const char k_del[] = " (deleted)";
            size_t dlen = sizeof(k_del) - 1u;
            if ((size_t)el > dlen && strcmp(exe + (size_t)el - dlen, k_del) == 0) exe[(size_t)el - dlen] = 0;
            snprintf(cur->exe_base, sizeof(cur->exe_base), "%s", path_base(exe));
            os_lin_copy_exe_tail(exe, cur->exe_path, sizeof(cur->exe_path));
            const char *sp = NULL;
            if (strncmp(exe, "/snap/", 6) == 0) sp = exe + 6;
            else if (strncmp(exe, "/var/lib/snapd/snap/", 20) == 0) sp = exe + 20;
            if (sp) {
                size_t sl = strcspn(sp, "/");
                if (sl > 0 && sl < sizeof(cur->snap_pkg) && is_valid_id_chars(sp, sl, 0) &&
                    !(sl == 3u && memcmp(sp, "bin", 3) == 0)) {
                    memcpy(cur->snap_pkg, sp, sl);
                    cur->snap_pkg[sl] = 0;
                }
            }
        }
    }
    read_proc_comm(proc_root, pid, cur->comm, sizeof(cur->comm));
    read_proc_sandbox_cgroup(proc_root, pid, cur);
    if (!cur->flatpak_id[0] && !cur->snap_pkg[0]) {
        read_proc_flatpak_info(proc_root, pid, cur->flatpak_id, sizeof(cur->flatpak_id));
    }
    bool need_wrapper =
        (!cur->flatpak_id[0] && (strcmp(cur->exe_base, "flatpak") == 0 || strcmp(cur->comm, "flatpak") == 0)) ||
        (!cur->snap_pkg[0] && (strcmp(cur->exe_base, "snap") == 0 || strcmp(cur->comm, "snap") == 0));
    bool need_full_comm = (strlen(cur->comm) == OS_LIN_COMM_MAX);
    if (need_wrapper || need_full_comm) {
        char cmd_buf[OS_LIN_CMDLINE_MAX];
        char *argv[64];
        size_t argc = read_proc_cmdline_argv(proc_root, pid, cmd_buf, sizeof(cmd_buf), argv, 64u);
        if (need_wrapper) parse_proc_wrapper_cmdline(argv, argc, cur);
        if (need_full_comm) resolve_proc_cmd_base(argv, argc, cur->comm, cur->cmd_base, sizeof(cur->cmd_base));
    }
}

static bool proc_matches_name(const OsLinProcName *p, const char *name, bool ignore_case) {
    if (!name || !name[0]) return false;
    if (p->exe_base[0] && (ignore_case ? strcasecmp(p->exe_base, name) == 0 : strcmp(p->exe_base, name) == 0)) {
        return true;
    }
    // Linux truncates /proc/<pid>/comm at 15 bytes (TASK_COMM_LEN - 1). Trust comm directly only
    // when strictly shorter; otherwise require the full basename confirmed from /proc/<pid>/cmdline.
    if (p->comm[0]) {
        const char *cand = strlen(p->comm) < OS_LIN_COMM_MAX ? p->comm : p->cmd_base;
        if (cand[0] && (ignore_case ? strcasecmp(cand, name) == 0 : strcmp(cand, name) == 0)) {
            return true;
        }
    }
    return false;
}

bool os_lin_proc_matches_app(const OsLinProcName *proc, const OsLinAppTarget *t) {
    if (!proc || !t || t->is_self) return false;
    if (t->kind == OS_LIN_TARGET_FLATPAK) {
        return proc->flatpak_id[0] && strcmp(proc->flatpak_id, t->value) == 0;
    }
    if (t->kind == OS_LIN_TARGET_SNAP) {
        return proc->snap_pkg[0] && strcmp(proc->snap_pkg, t->value) == 0;
    }
    if (t->is_sandbox_wrapper) return false;
    if (t->kind == OS_LIN_TARGET_BIN &&
        (proc_matches_name(proc, t->value, false) || os_lin_proc_matches_launcher_alias(proc, t->value))) {
        return true;
    }
    if (t->wm_class[0] && proc_matches_name(proc, t->wm_class, true)) return true;
    return false;
}

size_t os_lin_collect_running_procs(const char *proc_root, uid_t uid, pid_t self_pid,
                                    OsLinProcName *out, size_t cap) {
    if (!proc_root || !out || cap == 0) return 0;
    DIR *d = opendir(proc_root);
    if (!d) return 0;
    size_t n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < cap) {
        uint64_t p64 = 0;
        if (!parse_pid_dir_name(de->d_name, &p64)) continue;
        if (p64 <= 1uLL || (self_pid > 0 && p64 == (uint64_t)self_pid)) continue;
        char pdir[1024];
        int pl = snprintf(pdir, sizeof(pdir), "%s/%llu", proc_root, (unsigned long long)p64);
        if (pl <= 0 || (size_t)pl >= sizeof(pdir)) continue;
        struct stat st;
        if (stat(pdir, &st) != 0 || st.st_uid != uid) continue;
        OsLinProcName cur;
        read_proc_identity(proc_root, p64, &cur);
        if (!cur.exe_base[0] && !cur.comm[0] && !cur.flatpak_id[0] && !cur.snap_pkg[0]) continue;
        bool dup = false;
        for (size_t i = 0; i < n; i++) {
            if (strcmp(out[i].exe_base, cur.exe_base) == 0 && strcmp(out[i].exe_path, cur.exe_path) == 0 &&
                strcmp(out[i].comm, cur.comm) == 0 && strcmp(out[i].cmd_base, cur.cmd_base) == 0 &&
                strcmp(out[i].flatpak_id, cur.flatpak_id) == 0 && strcmp(out[i].snap_pkg, cur.snap_pkg) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) out[n++] = cur;
    }
    closedir(d);
    return n;
}

static OsLinDesktopCache g_desktop_cache = OS_LIN_DESKTOP_CACHE_INIT;

void os_lin_desktop_cache_stats(uint64_t *hits, uint64_t *misses, size_t *entries) {
    pthread_mutex_lock(&g_desktop_cache.mu);
    if (hits) *hits = g_desktop_cache.hits;
    if (misses) *misses = g_desktop_cache.misses;
    if (entries) *entries = g_desktop_cache.count;
    pthread_mutex_unlock(&g_desktop_cache.mu);
}

bool os_lin_any_proc_matches_target(const OsLinProcName *procs, size_t nprocs, const OsLinAppTarget *t) {
    return os_lin_any_proc_matches_target_fast(procs, nprocs, t);
}

static void sanitize_tsv_inplace(char *s) {
    for (; *s; s++) {
        if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
    }
}

typedef struct {
    const OsLinProcName  *procs;
    size_t                nprocs;
    const OsLinProcIndex *pidx;
    const struct timespec *now;
    OsLinDesktopIdSet     seen_ids;
    uint8_t              *buf;
    size_t                cap;
    size_t                off;
} RunningAppsCtx;

static bool running_app_visit(const char *full, const char *file_id, size_t file_id_len,
                              const struct stat *st, void *ud) {
    RunningAppsCtx *c = (RunningAppsCtx *)ud;
    uint64_t id_hash = os_lin_fnv1a_bytes((const uint8_t *)file_id, file_id_len);
    OsLinDesktopIdStatus id_st = os_lin_desktop_id_set_add(&c->seen_ids, id_hash);
    if (id_st == OS_LIN_DESKTOP_ID_SEEN) return true;
    if (id_st == OS_LIN_DESKTOP_ID_FULL) return false;

    OsLinAppTarget tgt;
    OsLinLauncherAlias alias = OS_LIN_ALIAS_NONE;
    if (!os_lin_read_desktop_target_cached(&g_desktop_cache, full, st, c->now, &tgt, &alias)) return true;
    bool matched = c->pidx ? os_lin_proc_index_matches(c->pidx, &tgt, alias)
                           : os_lin_any_proc_matches_target(c->procs, c->nprocs, &tgt);
    if (!matched) return true;

    char desktop_id[256];
    size_t dl = file_id_len - 8u;
    if (dl >= sizeof(desktop_id)) dl = sizeof(desktop_id) - 1u;
    memcpy(desktop_id, file_id, dl);
    desktop_id[dl] = 0;
    sanitize_tsv_inplace(desktop_id);

    char canon[4096];
    if (!realpath(full, canon)) snprintf(canon, sizeof(canon), "%s", full);
    sanitize_tsv_inplace(canon);

    int w = snprintf((char *)c->buf + c->off, c->cap - c->off, "%s\t%s\n", canon, desktop_id);
    if (w > 0 && (size_t)w < c->cap - c->off) {
        c->off += (size_t)w;
        return true;
    }
    return false;
}

uint64_t os_lin_running_apps_from(const char *proc_root, const Gui2LinuxAppDir *dirs, int ndirs,
                                  uid_t uid, pid_t self_pid, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0 || !dirs || ndirs <= 0) return 0;
    OsLinProcName *procs = (OsLinProcName *)malloc(OS_LIN_MAX_RUNNING_PROCS * sizeof(OsLinProcName));
    if (!procs) return 0;
    size_t nprocs = os_lin_collect_running_procs(proc_root, uid, self_pid, procs, OS_LIN_MAX_RUNNING_PROCS);
    if (nprocs == 0) { free(procs); return 0; }

    OsLinProcIndex *pidx = (OsLinProcIndex *)malloc(sizeof(OsLinProcIndex));
    if (pidx && !os_lin_proc_index_init(pidx, procs, nprocs)) { free(pidx); pidx = NULL; }
    struct timespec now_ts;
    const struct timespec *now = (clock_gettime(CLOCK_REALTIME, &now_ts) == 0) ? &now_ts : NULL;
    RunningAppsCtx ctx = {
        .procs = procs, .nprocs = nprocs, .pidx = pidx, .now = now,
        .buf = buf, .cap = (size_t)cap,
    };
    for (int di = 0; di < ndirs; di++) {
        if (!os_lin_walk_desktop_dir(dirs[di].dir, running_app_visit, &ctx)) break;
    }
    os_lin_desktop_id_set_free(&ctx.seen_ids);
    free(pidx);
    free(procs);
    return (uint64_t)ctx.off;
}

uint64_t switchblade_mac_running_apps(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    Gui2LinuxAppDir dirs[GUI2_LINUX_MAX_APP_DIRS];
    int nd = gui2_linux_collect_app_dirs(NULL, true, dirs, GUI2_LINUX_MAX_APP_DIRS);
    return os_lin_running_apps_from("/proc", dirs, nd, geteuid(), getpid(), buf, cap);
}

uint64_t switchblade_mac_kill_process(uint64_t host, uint64_t pid, uint64_t force) {
    (void)host;
    pid_t target = (pid_t)pid;
    if (pid <= 1uLL || target <= 1 || (uint64_t)target != pid || target == getpid()) return 0u;
    return kill(target, force ? SIGKILL : SIGTERM) == 0 ? 1u : 0u;
}

typedef struct {
    char  spec[1024];
    pid_t pids[32];
    int   npids;
} LinuxRestartJob;

static void *linux_restart_app_thread(void *arg) {
    LinuxRestartJob *job = (LinuxRestartJob *)arg;
    bool all_done = false;
    for (uint32_t elapsed = 0; ; ) {
        bool alive = false;
        for (int i = 0; i < job->npids; i++) {
            if (job->pids[i] > 1 && !(kill(job->pids[i], 0) != 0 && errno == ESRCH)) {
                alive = true;
                break;
            }
        }
        if (!alive) { all_done = true; break; }
        if (elapsed >= OS_LIN_RESTART_WAIT_MS) break;
        uint32_t step = elapsed < OS_LIN_RESTART_FAST_MS ? 50u : 250u;
        if (elapsed + step > OS_LIN_RESTART_WAIT_MS) step = OS_LIN_RESTART_WAIT_MS - elapsed;
        struct timespec ts = { .tv_sec = (time_t)(step / 1000u), .tv_nsec = (long)(step % 1000u) * 1000000L };
        nanosleep(&ts, NULL);
        elapsed += step;
    }
    if (all_done && job->spec[0]) {
        (void)switchblade_mac_open_app_url((const uint8_t *)job->spec, (uint64_t)strlen(job->spec));
    } else if (!all_done && job->spec[0]) {
        os_lin_restart_notify_timeout(job->spec);
    }
    free(job);
    return NULL;
}

int64_t switchblade_mac_app_lifecycle(const uint8_t *path_or_bid, uint64_t len, uint64_t op) {
    if (!path_or_bid || len == 0 || len >= 1024) return 0;
    if (op < SWITCHBLADE_APP_OP_QUIT || op > SWITCHBLADE_APP_OP_QUIT_STATUS) return 0;
    bool tracked = op == SWITCHBLADE_APP_OP_TRACK_QUIT || op == SWITCHBLADE_APP_OP_TRACK_FORCE_QUIT;
    if (op == SWITCHBLADE_APP_OP_HIDE || op == SWITCHBLADE_APP_OP_UNHIDE) return 0;

    char spec[1024];
    os_lin_cstr_from_slice(spec, sizeof(spec), path_or_bid, len);
    // Poll only the original proc entries, not a new scan of every process on every tick.
    static char quit_spec[1024];
    static struct { char dir[64]; ino_t inode; } quitting[32];
    static int quit_count;
    if (op == SWITCHBLADE_APP_OP_QUIT_STATUS) {
        if (!quit_count || strcmp(quit_spec, spec) != 0) return 0;
        for (int i = 0; i < quit_count; i++) {
            struct stat st;
            if (stat(quitting[i].dir, &st) == 0) {
                if (st.st_ino == quitting[i].inode) return 1;
            } else if (errno != ENOENT) return 0;
        }
        quit_count = 0;
        return 2;
    }

    OsLinAppTarget tgt;
    size_t slen = strlen(spec);
    if (slen > 8u && strcmp(spec + slen - 8u, ".desktop") == 0) {
        if (!os_lin_read_desktop_target_file(spec, &tgt, false, NULL, NULL)) return 0;
    } else {
        os_lin_parse_exec_target(spec, NULL, &tgt);
        if (tgt.is_self || tgt.kind == OS_LIN_TARGET_NONE) return 0;
    }
    // Fail closed for Quit/Restart when Exec= only resolved to a generic wrapper/interpreter.
    if (tgt.is_self || tgt.kind == OS_LIN_TARGET_NONE) return 0;

    DIR *d = opendir("/proc");
    if (!d) return 0;
    pid_t self_pid = getpid();
    uid_t my_uid = geteuid();
    pid_t matched[32];
    int nmatched = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && nmatched < 32) {
        uint64_t p64 = 0;
        if (!parse_pid_dir_name(de->d_name, &p64)) continue;
        pid_t pid = (pid_t)p64;
        if (p64 <= 1uLL || pid <= 1 || (uint64_t)pid != p64 || pid == self_pid) continue;
        char pdir[64];
        snprintf(pdir, sizeof(pdir), "/proc/%llu", (unsigned long long)p64);
        struct stat st;
        if (stat(pdir, &st) != 0 || st.st_uid != my_uid) continue;
        OsLinProcName cur;
        read_proc_identity("/proc", p64, &cur);
        bool hit = os_lin_proc_matches_app(&cur, &tgt);
        if (hit && tracked) {
            snprintf(quitting[nmatched].dir, sizeof(quitting[nmatched].dir), "%s", pdir);
            quitting[nmatched].inode = st.st_ino;
        }
        if (hit) matched[nmatched++] = pid;
    }
    closedir(d);

    if (tracked) {
        quit_count = nmatched;
        snprintf(quit_spec, sizeof(quit_spec), "%s", spec);
        if (!nmatched && tgt.kind != OS_LIN_TARGET_FLATPAK) return 3;
        op = op == SWITCHBLADE_APP_OP_TRACK_QUIT ? SWITCHBLADE_APP_OP_QUIT : SWITCHBLADE_APP_OP_FORCE_QUIT;
    }
    if (op == SWITCHBLADE_APP_OP_QUIT || op == SWITCHBLADE_APP_OP_FORCE_QUIT) {
        if (tgt.kind == OS_LIN_TARGET_FLATPAK && (nmatched == 0 || op == SWITCHBLADE_APP_OP_FORCE_QUIT) &&
            os_lin_has_cmd("flatpak")) {
            char *fk_argv[] = { (char *)"flatpak", (char *)"kill", tgt.value, NULL };
            Gui2LinuxChildOpts opts = { .timeout_ms = 2000 };
            int rc = -1;
            (void)gui2_linux_run_child(fk_argv, &opts, NULL, 0, &rc);
            if (rc == 0) return tracked ? 2 : 1;
            if (nmatched == 0) return tracked ? 3 : 0;
        }
        if (nmatched == 0) return tracked ? 3 : 0;
        int sig = (op == SWITCHBLADE_APP_OP_FORCE_QUIT) ? SIGKILL : SIGTERM;
        int64_t acted = 0;
        for (int i = 0; i < nmatched; i++) {
            if (kill(matched[i], sig) == 0) acted = 1;
            else if (tracked && errno == EPERM) return -1;
        }
        return acted;
    }

    if (op == SWITCHBLADE_APP_OP_RESTART) {
        if (nmatched == 0) {
            struct stat st;
            if (stat(spec, &st) == 0) {
                return switchblade_mac_open_app_url(path_or_bid, len) ? 1 : 0;
            }
            return 0;
        }
        int64_t signaled = 0;
        for (int i = 0; i < nmatched; i++) {
            if (kill(matched[i], SIGTERM) == 0) signaled = 1;
        }
        if (!signaled) return 0;
        LinuxRestartJob *job = (LinuxRestartJob *)calloc(1, sizeof(LinuxRestartJob));
        if (!job) return 0;
        snprintf(job->spec, sizeof(job->spec), "%s", spec);
        job->npids = nmatched;
        memcpy(job->pids, matched, (size_t)nmatched * sizeof(pid_t));
        pthread_t th;
        if (pthread_create(&th, NULL, linux_restart_app_thread, job) == 0) {
            pthread_detach(th);
        } else {
            free(job);
            return 0;
        }
        return 1;
    }
    return 0;
}
