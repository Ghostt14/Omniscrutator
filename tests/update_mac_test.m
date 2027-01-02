// Standalone test for the macOS updater relaunch/rollback script (kUpdRelaunchScript)
// in libs/switchblade_host/mac/update_mac.m.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Foundation -framework Security -framework CoreGraphics -framework IOKit \
//     tests/update_mac_test.m -o /tmp/update_mac_test && /tmp/update_mac_test
#if !__has_feature(objc_arc)
#error "update_mac_test.m requires -fobjc-arc"
#endif

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "update_mac.m"
#pragma clang diagnostic pop

#include <assert.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <sys/wait.h>

bool switchblade_desktop_is_headless(void) { return true; }
uint64_t switchblade_mac_ctl_stop(uint64_t host) { (void)host; return 1uLL; }
uint64_t switchblade_desktop_live_host(uint64_t host) { (void)host; return 0uLL; }
void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) { (void)host; (void)menu_a; }

static NSString *self_exe_path(void) {
    char buf[PATH_MAX];
    uint32_t sz = (uint32_t)sizeof(buf);
    assert(_NSGetExecutablePath(buf, &sz) == 0);
    char real_buf[PATH_MAX];
    assert(realpath(buf, real_buf) != NULL);
    return [[NSFileManager defaultManager] stringWithFileSystemRepresentation:real_buf length:strlen(real_buf)];
}

static NSString *read_trimmed(NSString *path) {
    NSString *s = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
    assert(s != nil);
    return [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
}

static int run_relaunch_script(NSString *app, NSString *open_stub, NSString *prev, NSString *exe) {
    // Use a PID that is guaranteed not to be running by spawning and reaping a quick child.
    pid_t dead = 0;
    char *true_argv[] = { "/usr/bin/true", NULL };
    assert(posix_spawn(&dead, "/usr/bin/true", NULL, NULL, true_argv, environ) == 0);
    int st = 0;
    assert(waitpid(dead, &st, 0) == dead);

    char pid_str[32];
    snprintf(pid_str, sizeof(pid_str), "%d", (int)dead);
    char *argv[] = {
        "/bin/sh", "-c", (char *)kUpdRelaunchScript, "switchblade-relaunch",
        pid_str,
        (char *)app.fileSystemRepresentation,
        (char *)open_stub.fileSystemRepresentation,
        "1",
        (char *)prev.fileSystemRepresentation,
        (char *)exe.fileSystemRepresentation,
        NULL,
    };
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t child = 0;
    int sp = posix_spawn(&child, "/bin/sh", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    assert(sp == 0);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status));
    return WEXITSTATUS(status);
}

static void setup_case(NSString *root, NSString *name, NSString *self_exe,
                       NSString **dir_out, NSString **app_out, NSString **prev_out, NSString **exe_out) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *dir = [root stringByAppendingPathComponent:name];
    NSString *app = [dir stringByAppendingPathComponent:@"Switchblade.app"];
    NSString *prev = [dir stringByAppendingPathComponent:@".Switchblade.app.previous"];
    NSString *app_bin_dir = [app stringByAppendingPathComponent:@"Contents/MacOS"];
    NSString *prev_bin_dir = [prev stringByAppendingPathComponent:@"Contents/MacOS"];
    assert([fm createDirectoryAtPath:app_bin_dir withIntermediateDirectories:YES attributes:nil error:nil]);
    assert([fm createDirectoryAtPath:prev_bin_dir withIntermediateDirectories:YES attributes:nil error:nil]);
    assert([@"new\n" writeToFile:[app stringByAppendingPathComponent:@"version"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    assert([@"old\n" writeToFile:[prev stringByAppendingPathComponent:@"version"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    NSString *exe = [app_bin_dir stringByAppendingPathComponent:@"switchblade"];
    if (self_exe) {
        assert([fm copyItemAtPath:self_exe toPath:exe error:nil]);
        assert(chmod(exe.fileSystemRepresentation, 0755) == 0);
    }
    *dir_out = dir;
    *app_out = app;
    *prev_out = prev;
    *exe_out = exe;
}

static NSString *write_open_stub(NSString *dir, NSString *body) {
    NSString *p = [dir stringByAppendingPathComponent:@"open-stub"];
    assert([body writeToFile:p atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    assert(chmod(p.fileSystemRepresentation, 0755) == 0);
    return p;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--test-sleep") == 0) {
        sleep(15);
        return 0;
    }
    @autoreleasepool {
        NSFileManager *fm = [NSFileManager defaultManager];
        NSString *base = NSTemporaryDirectory() ?: @"/tmp";
        NSString *tmpl = [base stringByAppendingPathComponent:@"sb-upd-mac-XXXXXX"];
        char dir_buf[PATH_MAX];
        assert([tmpl getFileSystemRepresentation:dir_buf maxLength:sizeof(dir_buf)]);
        assert(mkdtemp(dir_buf) != NULL);
        char real_buf[PATH_MAX];
        assert(realpath(dir_buf, real_buf) != NULL);
        NSString *root = [fm stringWithFileSystemRepresentation:real_buf length:strlen(real_buf)];
        NSString *self_exe = self_exe_path();

        // 1. New app exits immediately after open succeeds: helper must roll back to previous app
        //    (must not match its own /bin/sh or grep command line).
        {
            NSString *dir = nil, *app = nil, *prev = nil, *exe = nil;
            setup_case(root, @"crash case", nil, &dir, &app, &prev, &exe);
            NSString *log = [dir stringByAppendingPathComponent:@"log"];
            NSString *stub = write_open_stub(dir, [NSString stringWithFormat:
                @"#!/bin/sh\nprintf 'open:%%s\\n' \"$(cat \"$3/version\")\" >> '%@'\nexit 0\n", log]);
            assert(run_relaunch_script(app, stub, prev, exe) == 0);
            assert([read_trimmed([app stringByAppendingPathComponent:@"version"]) isEqualToString:@"old"]);
            assert([read_trimmed(log) isEqualToString:@"open:new\nopen:old"]);
            assert(![fm fileExistsAtPath:prev]);
            assert(![fm fileExistsAtPath:[app stringByAppendingString:@".failed"]]);
        }

        // 2. New app stays running (path contains a space): helper must keep the new app in place.
        {
            NSString *dir = nil, *app = nil, *prev = nil, *exe = nil;
            setup_case(root, @"healthy case", self_exe, &dir, &app, &prev, &exe);
            NSString *log = [dir stringByAppendingPathComponent:@"log"];
            NSString *pidfile = [dir stringByAppendingPathComponent:@"child.pid"];
            NSString *stub = write_open_stub(dir, [NSString stringWithFormat:
                @"#!/bin/sh\n"
                "printf 'open:%%s\\n' \"$(cat \"$3/version\")\" >> '%@'\n"
                "\"$3/Contents/MacOS/switchblade\" --test-sleep </dev/null >/dev/null 2>&1 &\n"
                "printf '%%d\\n' \"$!\" > '%@'\n"
                "exit 0\n", log, pidfile]);
            int rc = run_relaunch_script(app, stub, prev, exe);
            pid_t sleeper = (pid_t)[read_trimmed(pidfile) intValue];
            if (sleeper > 1) {
                (void)kill(sleeper, SIGTERM);
            }
            assert(rc == 0);
            assert([read_trimmed([app stringByAppendingPathComponent:@"version"]) isEqualToString:@"new"]);
            assert([read_trimmed(log) isEqualToString:@"open:new"]);
            assert([fm fileExistsAtPath:prev]);
        }

        // 3. open itself fails on the new app: helper rolls back and opens the previous app.
        {
            NSString *dir = nil, *app = nil, *prev = nil, *exe = nil;
            setup_case(root, @"open-fail", nil, &dir, &app, &prev, &exe);
            NSString *log = [dir stringByAppendingPathComponent:@"log"];
            NSString *stub = write_open_stub(dir, [NSString stringWithFormat:
                @"#!/bin/sh\n"
                "v=$(cat \"$3/version\")\n"
                "printf 'open:%%s\\n' \"$v\" >> '%@'\n"
                "if [ \"$v\" = new ]; then exit 1; fi\n"
                "exit 0\n", log]);
            assert(run_relaunch_script(app, stub, prev, exe) == 0);
            assert([read_trimmed([app stringByAppendingPathComponent:@"version"]) isEqualToString:@"old"]);
            assert([read_trimmed(log) isEqualToString:@"open:new\nopen:old"]);
            assert(![fm fileExistsAtPath:prev]);
        }

        [fm removeItemAtPath:root error:nil];
        printf("update_mac_test: ok\n");
    }
    return 0;
}
