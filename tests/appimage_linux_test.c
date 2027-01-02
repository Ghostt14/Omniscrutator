// Focused regression tests for launching executable AppImages on Linux (#617) (no display required):
//   clang-23 -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/appimage_linux_test.c \
//     libs/gui2/linux/os_linux.c \
//     libs/gui2/linux/os_linux_apps.c \
//     libs/gui2/linux/os_linux_procs.c \
//     -lpthread -o .build/appimage_linux_test && .build/appimage_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include <assert.h>

// Minimal link stubs for unrelated shell, clipboard, and icon modules.
uint64_t gui2_linux_shell_set_panel_height(uint64_t host, uint64_t h_pt, bool sync_tx) {
    (void)host; (void)h_pt; (void)sync_tx; return 1uLL;
}
void gui2_linux_shell_post_menu(uint64_t host, int32_t menu_id, int32_t val) {
    (void)host; (void)menu_id; (void)val;
}
uint64_t switchblade_mac_ax_paste_back(uint64_t h, const uint8_t *b, uint64_t l, uint64_t cb) {
    (void)h; (void)b; (void)l; (void)cb; return 0u;
}
bool gui2_linux_find_desktop_icon(const char *p, char *o, uint64_t sz) {
    (void)p; (void)o; (void)sz; return false;
}

static void write_bytes(const char *path, const void *data, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0u;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        assert(w > 0);
        off += (size_t)w;
    }
    assert(fchmod(fd, mode) == 0);
    assert(close(fd) == 0);
}

static void copy_self_as_elf(const char *dst, uint8_t appimage_type, mode_t mode) {
    int src = open("/proc/self/exe", O_RDONLY);
    assert(src >= 0);
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(out >= 0);
    uint8_t buf[65536];
    bool first = true;
    for (;;) {
        ssize_t r = read(src, buf, sizeof(buf));
        if (r < 0 && errno == EINTR) continue;
        assert(r >= 0);
        if (r == 0) break;
        if (first) {
            assert(r >= 16);
            assert(buf[0] == 0x7fu && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F');
            if (appimage_type != 0u) {
                // AppImage Type 1/2 signature sits at e_ident[8..10].
                buf[8] = 'A';
                buf[9] = 'I';
                buf[10] = appimage_type;
            }
            first = false;
        }
        size_t off = 0u;
        while (off < (size_t)r) {
            ssize_t w = write(out, buf + off, (size_t)r - off);
            if (w < 0 && errno == EINTR) continue;
            assert(w > 0);
            off += (size_t)w;
        }
    }
    assert(close(src) == 0);
    assert(fchmod(out, mode) == 0);
    assert(close(out) == 0);
}

static bool wait_read_file(const char *path, char *out, size_t cap, int timeout_ms) {
    out[0] = '\0';
    int waited = 0;
    while (waited <= timeout_ms) {
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            ssize_t n = read(fd, out, cap - 1u);
            close(fd);
            if (n > 0) {
                out[n] = '\0';
                return true;
            }
        }
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };
        (void)nanosleep(&ts, NULL);
        waited += 10;
    }
    return false;
}

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char child[1024];
            int w = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
            if (w > 0 && (size_t)w < sizeof(child)) rm_rf(child);
        }
        closedir(d);
    }
    (void)rmdir(path);
}

static uint64_t open_path(const char *p) {
    return switchblade_mac_open_app_url((const uint8_t *)p, (uint64_t)strlen(p));
}

static int run_stub_child(const char *mode, const char *argv0) {
    const char *logp = getenv("SB_TEST_APPIMAGE_LOG");
    if (logp && logp[0]) {
        char tmp[1024];
        snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", logp, (long)getpid());
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            char line[1024];
            int n = snprintf(
                line, sizeof(line), "argv0=%s|APPIMAGE=%s|APPDIR=%s|ARGV0=%s|OWD=%s\n",
                argv0 ? argv0 : "",
                getenv("APPIMAGE") ? getenv("APPIMAGE") : "",
                getenv("APPDIR") ? getenv("APPDIR") : "",
                getenv("ARGV0") ? getenv("ARGV0") : "",
                getenv("OWD") ? getenv("OWD") : ""
            );
            if (n > 0) {
                size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1u;
                (void)!write(fd, line, len);
            }
            close(fd);
            (void)rename(tmp, logp);
        }
    }
    if (strcmp(mode, "fail") == 0) return 127;
    if (strcmp(mode, "stay") == 0) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 450000000L };
        (void)nanosleep(&ts, NULL);
        return 0;
    }
    return 0;
}

static void assert_ran_directly(const char *logp, const char *xdg_log, const char *expected_path) {
    char got[1024], want[1024];
    assert(wait_read_file(logp, got, sizeof(got), 1000));
    snprintf(want, sizeof(want), "argv0=%s|APPIMAGE=|APPDIR=|ARGV0=|OWD=\n", expected_path);
    assert(strcmp(got, want) == 0);
    assert(access(xdg_log, F_OK) != 0);
    (void)unlink(logp);
}

static void assert_fell_back_to_xdg(const char *logp, const char *xdg_log, const char *expected_path) {
    char got[1024], want[1024];
    assert(wait_read_file(xdg_log, got, sizeof(got), 1000));
    snprintf(want, sizeof(want), "xdg:%s\n", expected_path);
    assert(strcmp(got, want) == 0);
    assert(access(logp, F_OK) != 0);
    (void)unlink(xdg_log);
}

int main(int argc, char **argv) {
    const char *mode = getenv("SB_TEST_APPIMAGE_MODE");
    if (mode && mode[0]) {
        return run_stub_child(mode, argc > 0 ? argv[0] : "");
    }

    char base[] = "/tmp/sb-appimage-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char bin_dir[256], xdg_bin[320], xdg_log[320], run_log[320], pwn_file[320];
    snprintf(bin_dir, sizeof(bin_dir), "%s/bin", base);
    snprintf(xdg_bin, sizeof(xdg_bin), "%s/xdg-open", bin_dir);
    snprintf(xdg_log, sizeof(xdg_log), "%s/xdg.log", base);
    snprintf(run_log, sizeof(run_log), "%s/run.log", base);
    snprintf(pwn_file, sizeof(pwn_file), "%s/pwned", base);
    assert(mkdir(bin_dir, 0700) == 0);

    // Fake xdg-open that records calls and returns exit 4 (no default MIME handler) so we can
    // distinguish direct AppImage execution from the xdg-open fallback.
    char xdg_script[512];
    snprintf(xdg_script, sizeof(xdg_script),
             "#!/bin/sh\nprintf 'xdg:%%s\\n' \"$1\" > '%s'\nexit 4\n", xdg_log);
    write_bytes(xdg_bin, xdg_script, strlen(xdg_script), 0700);

    char new_path[512];
    snprintf(new_path, sizeof(new_path), "%s:/usr/bin:/bin", bin_dir);
    assert(setenv("PATH", new_path, 1) == 0);
    assert(setenv("SB_TEST_APPIMAGE_LOG", run_log, 1) == 0);
    assert(setenv("SB_TEST_APPIMAGE_MODE", "ok", 1) == 0);
    // Simulate Switchblade itself running from an AppImage; launched children must not inherit these.
    assert(setenv("APPIMAGE", "/tmp/parent.AppImage", 1) == 0);
    assert(setenv("APPDIR", "/tmp/.mount_parent", 1) == 0);
    assert(setenv("ARGV0", "/tmp/parent.AppImage", 1) == 0);
    assert(setenv("OWD", "/tmp", 1) == 0);

    char path[512];

    // 1. Executable Type 2 .AppImage launches directly and strips parent AppImage env vars.
    snprintf(path, sizeof(path), "%s/Demo-x86_64.AppImage", base);
    copy_self_as_elf(path, 0x02u, 0755);
    assert(open_path(path) == 1u);
    assert_ran_directly(run_log, xdg_log, path);
    // Parent retains APPIMAGE for the self-updater check.
    assert(strcmp(getenv("APPIMAGE"), "/tmp/parent.AppImage") == 0);

    // 2. Executable Type 1 .AppImage with lowercase and uppercase extensions.
    snprintf(path, sizeof(path), "%s/demo-v1.appimage", base);
    copy_self_as_elf(path, 0x01u, 0755);
    assert(open_path(path) == 1u);
    assert_ran_directly(run_log, xdg_log, path);

    snprintf(path, sizeof(path), "%s/DEMO.APPIMAGE", base);
    copy_self_as_elf(path, 0x02u, 0755);
    assert(open_path(path) == 1u);
    assert_ran_directly(run_log, xdg_log, path);

    // 3. Spaces and shell metacharacters in path run via execv with no shell interpolation.
    char old_cwd[1024];
    assert(getcwd(old_cwd, sizeof(old_cwd)) != NULL);
    char meta_dir[320];
    snprintf(meta_dir, sizeof(meta_dir), "%s/dir with spaces; $HOME", base);
    assert(mkdir(meta_dir, 0700) == 0);
    snprintf(path, sizeof(path), "%s/My App $(touch pwned);`id`'\"&|*.AppImage", meta_dir);
    copy_self_as_elf(path, 0x02u, 0755);
    assert(chdir(base) == 0);
    assert(open_path(path) == 1u);
    assert(chdir(old_cwd) == 0);
    assert_ran_directly(run_log, xdg_log, path);
    assert(access(pwn_file, F_OK) != 0);

    // 4. Long-running AppImage surviving past the 350 ms watch window succeeds and stays detached.
    assert(setenv("SB_TEST_APPIMAGE_MODE", "stay", 1) == 0);
    snprintf(path, sizeof(path), "%s/Stay.AppImage", base);
    copy_self_as_elf(path, 0x02u, 0755);
    assert(open_path(path) == 1u);
    assert_ran_directly(run_log, xdg_log, path);

    // 5. Immediate non-zero exit (e.g. missing libfuse.so.2) reports failure (0).
    assert(setenv("SB_TEST_APPIMAGE_MODE", "fail", 1) == 0);
    snprintf(path, sizeof(path), "%s/NoFuse.AppImage", base);
    copy_self_as_elf(path, 0x02u, 0755);
    assert(open_path(path) == 0u);
    assert_ran_directly(run_log, xdg_log, path);
    assert(setenv("SB_TEST_APPIMAGE_MODE", "ok", 1) == 0);

    // 6. Corrupt/truncated ELF with AppImage magic fails execv (ENOEXEC) without /bin/sh fallback.
    snprintf(path, sizeof(path), "%s/Corrupt.AppImage", base);
    const uint8_t corrupt_hdr[] = {
        0x7fu, 'E', 'L', 'F', 0x02u, 0x01u, 0x01u, 0x00u, 'A', 'I', 0x02u, '\n'
    };
    char corrupt_buf[512];
    memcpy(corrupt_buf, corrupt_hdr, sizeof(corrupt_hdr));
    int tail = snprintf(corrupt_buf + sizeof(corrupt_hdr),
                        sizeof(corrupt_buf) - sizeof(corrupt_hdr),
                        "touch '%s'\n", pwn_file);
    assert(tail > 0);
    write_bytes(path, corrupt_buf, sizeof(corrupt_hdr) + (size_t)tail, 0755);
    assert(open_path(path) == 0u);
    assert(access(pwn_file, F_OK) != 0);
    assert(access(xdg_log, F_OK) != 0);

    // 7. Non-executable .AppImage is never executed directly; falls back to xdg-open.
    snprintf(path, sizeof(path), "%s/NotExec.AppImage", base);
    copy_self_as_elf(path, 0x02u, 0644);
    assert(open_path(path) == 0u);
    assert_fell_back_to_xdg(run_log, xdg_log, path);

    // 8. Directory named foo.AppImage and symlink to a directory fall back to xdg-open.
    char dir_ai[512], link_dir_ai[512];
    snprintf(dir_ai, sizeof(dir_ai), "%s/foo.AppImage", base);
    assert(mkdir(dir_ai, 0755) == 0);
    assert(open_path(dir_ai) == 0u);
    assert_fell_back_to_xdg(run_log, xdg_log, dir_ai);

    snprintf(link_dir_ai, sizeof(link_dir_ai), "%s/link-dir.AppImage", base);
    assert(symlink(dir_ai, link_dir_ai) == 0);
    assert(open_path(link_dir_ai) == 0u);
    assert_fell_back_to_xdg(run_log, xdg_log, link_dir_ai);

    // 9. Symlink to a valid executable .AppImage launches directly.
    char target_ai[512], link_ai[512];
    snprintf(target_ai, sizeof(target_ai), "%s/Demo-x86_64.AppImage", base);
    snprintf(link_ai, sizeof(link_ai), "%s/link-ok.AppImage", base);
    assert(symlink(target_ai, link_ai) == 0);
    assert(open_path(link_ai) == 1u);
    assert_ran_directly(run_log, xdg_log, link_ai);

    // 10. Plain ELF without AppImage magic, AppImage magic without .AppImage extension,
    //     and bare ".AppImage" dotfile are not executed directly.
    snprintf(path, sizeof(path), "%s/PlainElf.AppImage", base);
    copy_self_as_elf(path, 0x00u, 0755);
    assert(open_path(path) == 0u);
    assert_fell_back_to_xdg(run_log, xdg_log, path);

    snprintf(path, sizeof(path), "%s/no-ext.bin", base);
    copy_self_as_elf(path, 0x02u, 0755);
    assert(open_path(path) == 0u);
    assert_fell_back_to_xdg(run_log, xdg_log, path);

    snprintf(path, sizeof(path), "%s/.AppImage", base);
    copy_self_as_elf(path, 0x02u, 0755);
    assert(open_path(path) == 0u);
    assert_fell_back_to_xdg(run_log, xdg_log, path);

    // 11. Relative filename (no '/') uses execv (cwd), never PATH lookup.
    char decoy[512], decoy_script[512];
    snprintf(decoy, sizeof(decoy), "%s/Rel.AppImage", bin_dir);
    snprintf(decoy_script, sizeof(decoy_script), "#!/bin/sh\ntouch '%s'\nexit 0\n", pwn_file);
    write_bytes(decoy, decoy_script, strlen(decoy_script), 0700);
    snprintf(path, sizeof(path), "%s/Rel.AppImage", base);
    copy_self_as_elf(path, 0x02u, 0755);
    assert(chdir(base) == 0);
    assert(open_path("Rel.AppImage") == 1u);
    assert(chdir(old_cwd) == 0);
    assert_ran_directly(run_log, xdg_log, "Rel.AppImage");
    assert(access(pwn_file, F_OK) != 0);

    rm_rf(base);
    printf("appimage_linux_test: ok\n");
    return 0;
}
