// Script Commands & shared subtask runner (libs/switchblade_host/mac/scripts_mac.m):
// - Scan one folder (non-recursive) for executable files, one full path per line, sorted.
// - Run child commands through NSTask with scrubbed environment, combined stdout/stderr capture
//   (32 KiB kept, UTF-8-safe truncation), optional non-blocking POLLOUT stdin (up to 256 KiB),
//   and a wall-clock SIGTERM -> SIGKILL watchdog so a child can never hang Switchblade.
// - Queue each result as "<exit_code>\t<mode_code>\t<path>\t<output>" (TSV-escaped)
//   and wake Blood with SWITCHBLADE_MENU_SCRIPT_DONE.
#import <Foundation/Foundation.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <util.h>

#define SCRIPT_OUTPUT_MAX   (32u * 1024u)
#define SCRIPT_TIMEOUT_S    15.0
#define SCRIPT_KILL_GRACE_S 0.8
#define SCRIPT_RESULTS_MAX  16u
#define SCRIPT_PATH_MAX     4096u
#define SCRIPT_DETACHED_BIT  512uLL
#define SCRIPT_ARGV_NUL_BIT  2048uLL
#define SCRIPT_TRUNCATED_BIT 4096uLL
#define SCRIPT_MAX_ARGS      3u

static G2TsvFifo g_script_fifo = G2_TSV_FIFO_INIT(SCRIPT_RESULTS_MAX);

// A slow consumer may skip a sample, but progress must never evict a completion.
static G2TsvFifo g_progress_fifo = G2_TSV_FIFO_INIT(1);

void gui2_scripts_push_progress(NSString *tag, uint64_t mode_code, NSString *lines) {
    NSString *rec = [NSString stringWithFormat:@"0\t%llu\t%@:live\t%@", (unsigned long long)mode_code, g2_tsv_escape(tag), g2_tsv_escape(lines)];
    g2_tsv_fifo_push(&g_progress_fifo, rec);
}

static bool script_is_runnable(const char *fs) {
    struct stat st;
    return fs && stat(fs, &st) == 0 && S_ISREG(st.st_mode) && !g2_flags_dataless(st.st_flags) && access(fs, X_OK) == 0;
}

uint64_t switchblade_mac_scan_scripts(const uint8_t *dir, uint64_t dir_len, uint8_t *buf, uint64_t cap) {
    if (dir_len > SCRIPT_PATH_MAX || !buf || cap == 0) return 0;
    @autoreleasepool {
        NSString *d = g2_ns_from_utf8(dir, dir_len);
        if (!d || g2_path_is_dataless(d.fileSystemRepresentation)) return 0;
        G2DatalessGuard dl = g2_dataless_enter();
        NSArray<NSString *> *names = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:d error:nil];
        g2_dataless_leave(dl);
        if (!names) return 0;
        NSCharacterSet *breaks = [NSCharacterSet newlineCharacterSet];
        uint64_t n = 0;
        for (NSString *name in [names sortedArrayUsingSelector:@selector(compare:)]) {
            if (name.length == 0 || [name hasPrefix:@"."]) continue;
            if ([name rangeOfCharacterFromSet:breaks].location != NSNotFound) continue;
            NSString *full = [d stringByAppendingPathComponent:name];
            if (!script_is_runnable(full.fileSystemRepresentation)) continue;
            NSData *line = [[full stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
            if (!line || n + line.length > cap) break;
            memcpy(buf + n, line.bytes, line.length);
            n += line.length;
        }
        return n;
    }
}

static double subtask_now_s(void) {
    return (double)g2_mono_ns() * 1e-9;
}

void gui2_scripts_push_result_record(NSString *tag, int exit_code, uint64_t mode_code, NSString *text) {
    NSString *rec = [NSString stringWithFormat:@"%d\t%llu\t%@\t%@", exit_code, (unsigned long long)mode_code, g2_tsv_escape(tag), g2_tsv_escape(text)];
    g2_tsv_fifo_push(&g_script_fifo, rec);
}

static bool subtask_should_strip_env(NSString *key) {
    if (!key || key.length == 0) return true;
    NSString *up = key.uppercaseString;
    return [up isEqualToString:@"SSH_AUTH_SOCK"] ||
           [up isEqualToString:@"SSH_AGENT_PID"] ||
           [up hasSuffix:@"_PASSWORD"] ||
           [up hasSuffix:@"_PASSWD"] ||
           [up hasSuffix:@"_SECRET"] ||
           [up hasSuffix:@"_TOKEN"] ||
           [up hasSuffix:@"_API_KEY"] ||
           [up hasSuffix:@"_APIKEY"] ||
           [up hasSuffix:@"_KEY"] ||
           [up hasPrefix:@"OPENCODE_"] ||
           [up isEqualToString:@"SWITCHBLADE_ARG"] ||
           [up isEqualToString:@"SWITCHBLADE_SELECTION"];
}

static NSDictionary<NSString *, NSString *> *subtask_build_env_from(
    NSDictionary<NSString *, NSString *> *base,
    NSDictionary<NSString *, NSString *> *extra_env
) {
    NSMutableDictionary<NSString *, NSString *> *env =
        [NSMutableDictionary dictionaryWithCapacity:base.count + extra_env.count];
    for (NSString *k in base) {
        if (!subtask_should_strip_env(k)) env[k] = base[k];
    }
    if (extra_env.count > 0) [env addEntriesFromDictionary:extra_env];
    return env;
}

static NSDictionary<NSString *, NSString *> *subtask_build_env(NSDictionary<NSString *, NSString *> *extra_env) {
    NSDictionary<NSString *, NSString *> *built =
        subtask_build_env_from(NSProcessInfo.processInfo.environment, extra_env);
    if (extra_env[@"PATH"] != nil) return built;
    NSString *aug = ext_augmented_path_string();
    if (aug.length == 0) return built;
    NSMutableDictionary<NSString *, NSString *> *env = [built mutableCopy];
    env[@"PATH"] = aug;
    return env;
}

static NSString *subtask_resolve_cwd(NSString *cwd_str, NSString *fallback_cwd) {
    NSFileManager *fm = [NSFileManager defaultManager];
    if (cwd_str && cwd_str.length > 0) {
        NSString *expanded = [cwd_str stringByExpandingTildeInPath];
        BOOL is_dir = NO;
        if ([fm fileExistsAtPath:expanded isDirectory:&is_dir] && is_dir) return expanded;
    }
    if (fallback_cwd && fallback_cwd.length > 0) {
        BOOL is_dir = NO;
        if ([fm fileExistsAtPath:fallback_cwd isDirectory:&is_dir] && is_dir) return fallback_cwd;
    }
    NSString *home = NSHomeDirectory();
    if (home && home.length > 0) {
        BOOL is_dir = NO;
        if ([fm fileExistsAtPath:home isDirectory:&is_dir] && is_dir) return home;
    }
    return @"/tmp";
}

static void subtask_reap_detached_async(pid_t child) {
    if (child <= 0) return;
    int st = 0;
    if (waitpid(child, &st, WNOHANG) == child) return;
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    dispatch_source_t src = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)child, DISPATCH_PROC_EXIT, q);
    if (!src) {
        dispatch_async(q, ^{
            int wst = 0;
            while (waitpid(child, &wst, 0) < 0 && errno == EINTR) {}
        });
        return;
    }
    dispatch_source_set_event_handler(src, ^{
        int wst = 0;
        (void)waitpid(child, &wst, WNOHANG);
        dispatch_source_cancel(src);
    });
    dispatch_source_set_cancel_handler(src, ^{
        int wst = 0;
        (void)waitpid(child, &wst, WNOHANG);
    });
    dispatch_resume(src);
    if (waitpid(child, &st, WNOHANG) == child) {
        dispatch_source_cancel(src);
    }
}

static bool subtask_spawn_detached(
    NSString *exe_path,
    NSArray<NSString *> *args,
    NSString *cwd_str,
    NSString *fallback_cwd,
    NSDictionary<NSString *, NSString *> *extra_env
) {
    const char *exe_fs = exe_path ? exe_path.fileSystemRepresentation : NULL;
    if (!exe_fs || exe_fs[0] == '\0') return false;
    NSString *work_dir = subtask_resolve_cwd(cwd_str, fallback_cwd);
    const char *wd_fs = work_dir.fileSystemRepresentation;

    NSUInteger argc = 1u + (args ? args.count : 0u);
    char **argv_c = (char **)calloc(argc + 1u, sizeof(char *));
    if (!argv_c) return false;
    argv_c[0] = strdup(exe_fs);
    bool argv_ok = (argv_c[0] != NULL);
    for (NSUInteger i = 0; argv_ok && i < (args ? args.count : 0u); i++) {
        const char *s = args[i].UTF8String;
        argv_c[i + 1u] = strdup(s ? s : "");
        if (!argv_c[i + 1u]) argv_ok = false;
    }

    NSDictionary<NSString *, NSString *> *env_dict = subtask_build_env(extra_env);
    char **envp_c = (char **)calloc(env_dict.count + 1u, sizeof(char *));
    NSUInteger env_n = 0;
    bool env_ok = (envp_c != NULL);
    for (NSString *k in env_dict) {
        if (!env_ok) break;
        if ([k containsString:@"="]) continue;
        NSString *kv = [NSString stringWithFormat:@"%@=%@", k, env_dict[k] ?: @""];
        const char *kvs = kv.UTF8String;
        if (!kvs) continue;
        envp_c[env_n] = strdup(kvs);
        if (!envp_c[env_n]) { env_ok = false; break; }
        env_n++;
    }

    int sp = -1;
    pid_t child = 0;
    if (argv_ok && env_ok) {
        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID | POSIX_SPAWN_CLOEXEC_DEFAULT);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        if (wd_fs && wd_fs[0] != '\0') {
#if __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
            posix_spawn_file_actions_addchdir(&fa, wd_fs);
#else
            posix_spawn_file_actions_addchdir_np(&fa, wd_fs);
#endif
        }
        sp = posix_spawn(&child, exe_fs, &fa, &attr, argv_c, envp_c);
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&attr);
    }

    for (NSUInteger i = 0; i <= argc; i++) free(argv_c[i]);
    free(argv_c);
    if (envp_c) {
        for (NSUInteger i = 0; i < env_n; i++) free(envp_c[i]);
        free(envp_c);
    }
    if (sp != 0 || child <= 0) return false;
    subtask_reap_detached_async(child);
    return true;
}

static void subtask_append_output(NSMutableData *out, const uint8_t *chunk, ssize_t got,
                                  bool keep_tail, bool track_lines,
                                  NSUInteger *sent, NSUInteger *complete, bool *out_truncated) {
    // Speedtest progress can fill the buffer before the final summary. Continue draining
    // the pipe either way, retaining the usual prefix for other commands.
    if (out.length + (NSUInteger)got > SCRIPT_OUTPUT_MAX) {
        if (out_truncated) *out_truncated = true;
        if (keep_tail) {
            NSUInteger drop = out.length + (NSUInteger)got - SCRIPT_OUTPUT_MAX;
            [out replaceBytesInRange:NSMakeRange(0, drop) withBytes:NULL length:0];
            *sent = *sent > drop ? *sent - drop : 0;
            *complete = *complete > drop ? *complete - drop : 0;
        }
    }
    if (track_lines) {
        for (ssize_t i = got; i > 0; i--) {
            if (chunk[i - 1] == '\r' || chunk[i - 1] == '\n') {
                *complete = out.length + (NSUInteger)i;
                break;
            }
        }
    }
    if (out.length < SCRIPT_OUTPUT_MAX) {
        NSUInteger room = SCRIPT_OUTPUT_MAX - out.length;
        [out appendBytes:chunk length:(NSUInteger)got < room ? (NSUInteger)got : room];
    }
}

static bool subtask_io_loop(int out_fd, NSFileHandle **in_write_io, NSData *stdin_data,
                            double deadline, bool keep_tail, NSMutableData *out,
                            Gui2Progress progress, dispatch_semaphore_t exited, bool *saw_exit,
                            bool *out_truncated) {
    if (out_truncated) *out_truncated = false;
    NSUInteger sent = 0, complete = 0;
    double next_update = 0;
    uint8_t chunk[4096];
    NSUInteger in_off = 0;
    NSUInteger in_total = stdin_data ? stdin_data.length : 0;
    const uint8_t *in_bytes = stdin_data ? (const uint8_t *)stdin_data.bytes : NULL;
    int rfl = fcntl(out_fd, F_GETFL, 0);
    if (rfl >= 0) (void)fcntl(out_fd, F_SETFL, rfl | O_NONBLOCK);
    NSFileHandle *in_write = in_write_io ? *in_write_io : nil;
    if (in_write) {
        int wfd = in_write.fileDescriptor;
        (void)fcntl(wfd, F_SETNOSIGPIPE, 1);
        int fl = fcntl(wfd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(wfd, F_SETFL, fl | O_NONBLOCK);
        if (in_total == 0) {
            [in_write closeFile];
            in_write = nil;
            *in_write_io = nil;
        }
    }
    for (;;) {
        // Once the direct child exits, drain bytes already buffered and stop without waiting
        // for EOF; a background descendant may keep stdout/stderr open.
        if (exited && dispatch_semaphore_wait(exited, DISPATCH_TIME_NOW) == 0) {
            if (saw_exit) *saw_exit = true;
            size_t drained = 0;
            const size_t drain_cap = (size_t)SCRIPT_OUTPUT_MAX * 4u;
            while (drained < drain_cap) {
                ssize_t got = read(out_fd, chunk, sizeof chunk);
                if (got > 0) {
                    drained += (size_t)got;
                    subtask_append_output(out, chunk, got, keep_tail, progress != nil, &sent, &complete, out_truncated);
                    continue;
                }
                if (got < 0 && errno == EINTR) continue;
                break;
            }
            return true;
        }
        double left = deadline - subtask_now_s();
        if (left <= 0.0) return false;
        // Report only complete CR redraws / LF lines, including across split UTF-8
        // reads. Batch noisy terminals and flush pending lines even on a quiet poll.
        if (progress && complete > sent && subtask_now_s() >= next_update) {
            @autoreleasepool {
                NSString *lines = [[NSString alloc] initWithBytes:(const uint8_t *)out.bytes + sent
                    length:complete - sent encoding:NSUTF8StringEncoding];
                if (lines.length) progress(lines);
            }
            sent = complete;
            next_update = subtask_now_s() + 0.25;
        }
        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0] = (struct pollfd){ .fd = out_fd, .events = POLLIN, .revents = 0 };
        if (in_write) {
            pfds[1] = (struct pollfd){ .fd = in_write.fileDescriptor, .events = POLLOUT, .revents = 0 };
            nfds = 2;
        }
        double slice = exited ? 0.025 : 0.25;
        int wait_ms = left > slice ? (int)(slice * 1000.0) : (int)(left * 1000.0) + 1;
        int r = poll(pfds, nfds, wait_ms);
        if (r < 0) {
            if (errno == EINTR) continue;
            return true;
        }
        if (r == 0) continue;
        if (in_write && (pfds[1].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            NSUInteger rem = in_total - in_off;
            size_t step = rem > 16384u ? 16384u : (size_t)rem;
            ssize_t w = write(in_write.fileDescriptor, in_bytes + in_off, step);
            if (w > 0) {
                in_off += (NSUInteger)w;
                if (in_off >= in_total) {
                    [in_write closeFile];
                    in_write = nil;
                    *in_write_io = nil;
                }
            } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                [in_write closeFile];
                in_write = nil;
                *in_write_io = nil;
            }
        }
        if ((pfds[0].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0) {
            ssize_t got = read(out_fd, chunk, sizeof chunk);
            if (got <= 0) {
                if (got < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                return true;
            }
            subtask_append_output(out, chunk, got, keep_tail, progress != nil, &sent, &complete, out_truncated);
        }
    }
}

static NSString *subtask_decode_output(NSData *data) {
    const uint8_t *bytes = (const uint8_t *)data.bytes;
    for (NSUInteger trim = 0; trim < 4 && trim <= data.length; trim++) {
        NSString *s = [[NSString alloc] initWithBytes:bytes length:data.length - trim encoding:NSUTF8StringEncoding];
        if (s) return s;
    }
    NSString *latin = [[NSString alloc] initWithBytes:bytes length:data.length encoding:NSISOLatin1StringEncoding];
    return latin ?: @"";
}

NSString *gui2_subtask_run_blocking(
    NSString *exe_path,
    NSArray<NSString *> *args,
    NSData *stdin_data,
    NSString *cwd_str,
    NSString *fallback_cwd,
    NSDictionary<NSString *, NSString *> *extra_env,
    double timeout_s,
    int *exit_code
) {
    return gui2_subtask_run_streaming(exe_path, args, stdin_data, cwd_str, fallback_cwd, extra_env, nil, timeout_s, exit_code);
}

static NSString *subtask_run_streaming_ex(
    NSString *exe_path, NSArray<NSString *> *args, NSData *stdin_data, NSString *cwd_str,
    NSString *fallback_cwd, NSDictionary<NSString *, NSString *> *extra_env, Gui2Progress progress,
    double timeout_s, int *exit_code, bool *out_truncated
) {
    if (out_truncated) *out_truncated = false;
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:exe_path];
    task.arguments = args ?: @[];
    NSString *work_dir = subtask_resolve_cwd(cwd_str, fallback_cwd);
    task.currentDirectoryURL = [NSURL fileURLWithPath:work_dir isDirectory:YES];
    task.environment = subtask_build_env(extra_env);

    // A pipe can suppress progress or block-buffer stdout until exit. Give only
    // streaming jobs a terminal for output; stdin remains non-interactive.
    NSFileHandle *reader, *writer;
    int master, slave;
    struct winsize size = { .ws_row = 24, .ws_col = 160 };
    if (progress && openpty(&master, &slave, NULL, NULL, &size) == 0) {
        reader = [[NSFileHandle alloc] initWithFileDescriptor:master closeOnDealloc:YES];
        writer = [[NSFileHandle alloc] initWithFileDescriptor:slave closeOnDealloc:YES];
    } else {
        NSPipe *pipe = [NSPipe pipe];
        reader = pipe.fileHandleForReading;
        writer = pipe.fileHandleForWriting;
    }
    task.standardOutput = writer;
    task.standardError = writer;
    NSPipe *in_pipe = (stdin_data && stdin_data.length > 0) ? [NSPipe pipe] : nil;
    task.standardInput = in_pipe ? (id)in_pipe : (id)[NSFileHandle fileHandleWithNullDevice];

    dispatch_semaphore_t exited = dispatch_semaphore_create(0);
    task.terminationHandler = ^(NSTask *t) {
        (void)t;
        dispatch_semaphore_signal(exited);
    };
    NSError *err = nil;
    if (![task launchAndReturnError:&err]) {
        [reader closeFile];
        [writer closeFile];
        if (in_pipe) {
            [in_pipe.fileHandleForReading closeFile];
            [in_pipe.fileHandleForWriting closeFile];
        }
        *exit_code = GUI2_SUBTASK_EXIT_NOT_FOUND;
        return err.localizedDescription ?: @"Could not launch command";
    }
    [writer closeFile];
    NSFileHandle *in_write = in_pipe ? in_pipe.fileHandleForWriting : nil;
    double deadline = subtask_now_s() + timeout_s;
    NSMutableData *out = [NSMutableData data];
    bool keep_tail = progress || [exe_path.lastPathComponent isEqualToString:@"speedtest"];
    bool saw_exit = false;
    bool timed_out = !subtask_io_loop(reader.fileDescriptor, &in_write, stdin_data, deadline,
                                      keep_tail, out, progress, exited, &saw_exit, out_truncated);
    if (in_write) {
        [in_write closeFile];
        in_write = nil;
    }
    if (!timed_out && !saw_exit) {
        double left = deadline - subtask_now_s();
        int64_t wait_ns = left > 0.0 ? (int64_t)(left * NSEC_PER_SEC) : 0;
        timed_out = dispatch_semaphore_wait(exited, dispatch_time(DISPATCH_TIME_NOW, wait_ns)) != 0;
    }
    if (timed_out && task.isRunning) {
        [task terminate];
        dispatch_time_t grace = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(SCRIPT_KILL_GRACE_S * NSEC_PER_SEC));
        if (dispatch_semaphore_wait(exited, grace) != 0 && task.isRunning) {
            kill(task.processIdentifier, SIGKILL);
        }
        // NSTask owns reaping. Don't hold the worker (and the completion) indefinitely
        // waiting for a late termination callback after the deadline.
    }
    [reader closeFile];
    NSString *text = subtask_decode_output(out);
    if (timed_out) {
        *exit_code = GUI2_SUBTASK_EXIT_TIMED_OUT;
        return floor(timeout_s) == timeout_s
            ? [NSString stringWithFormat:@"Timed out after %.0f s\n%@", timeout_s, text]
            : [NSString stringWithFormat:@"Timed out after %.1f s\n%@", timeout_s, text];
    }
    int status = task.terminationStatus;
    *exit_code = task.terminationReason == NSTaskTerminationReasonUncaughtSignal ? 128 + status : status;
    return text;
}

NSString *gui2_subtask_run_streaming(
    NSString *exe_path, NSArray<NSString *> *args, NSData *stdin_data, NSString *cwd_str,
    NSString *fallback_cwd, NSDictionary<NSString *, NSString *> *extra_env, Gui2Progress progress,
    double timeout_s, int *exit_code
) {
    return subtask_run_streaming_ex(exe_path, args, stdin_data, cwd_str, fallback_cwd, extra_env, progress, timeout_s, exit_code, NULL);
}

static NSArray<NSString *> *script_decode_args(const uint8_t *arg, uint64_t arg_len, bool argv_nul, bool *ok) {
    *ok = true;
    if (!argv_nul) {
        size_t a_cap = arg ? g2_utf8_floor(arg, (size_t)arg_len, GUI2_SUBTASK_ENV_MAX) : 0;
        NSString *s = a_cap > 0 ? g2_ns_from_utf8(arg, a_cap) : nil;
        return s.length > 0 ? @[ s ] : @[];
    }
    if (arg_len == 0) return @[];
    if (!arg || arg_len > GUI2_SUBTASK_ENV_MAX) { *ok = false; return nil; }
    NSMutableArray<NSString *> *out = [NSMutableArray arrayWithCapacity:SCRIPT_MAX_ARGS];
    uint64_t start = 0;
    for (uint64_t i = 0; i <= arg_len && out.count < SCRIPT_MAX_ARGS; i++) {
        if (i == arg_len || arg[i] == 0) {
            if (i == arg_len && start == arg_len) break;
            uint64_t seg_len = i - start;
            if (seg_len == 0) {
                [out addObject:@""];
            } else {
                NSString *item = g2_ns_from_utf8(arg + start, seg_len);
                if (!item) { *ok = false; return nil; }
                [out addObject:item];
            }
            start = i + 1;
        }
    }
    return [out copy];
}

uint64_t gui2_scripts_run_async(
    void *ctx, Gui2AsyncNotifyCb cb, bool headless,
    const uint8_t *path, uint64_t path_len, uint64_t mode_code,
    const uint8_t *arg, uint64_t arg_len,
    const uint8_t *stdin_text, uint64_t stdin_len,
    const uint8_t *cwd, uint64_t cwd_len,
    const uint8_t *sel, uint64_t sel_len
) {
    if (headless || path_len > SCRIPT_PATH_MAX || cwd_len > SCRIPT_PATH_MAX) return 0;
    NSString *p = g2_ns_from_utf8(path, path_len);
    if (!p || !p.isAbsolutePath || !script_is_runnable(p.fileSystemRepresentation)) return 0;
    bool args_ok = false;
    NSArray<NSString *> *args = script_decode_args(arg, arg_len, (mode_code & SCRIPT_ARGV_NUL_BIT) != 0uLL, &args_ok);
    if (!args_ok || !args) return 0;
    NSString *first_arg = (args.count > 0 && args[0].length > 0) ? args[0] : nil;
    size_t s_cap = sel ? g2_utf8_floor(sel, (size_t)sel_len, GUI2_SUBTASK_ENV_MAX) : 0;
    size_t in_cap = stdin_text ? g2_utf8_floor(stdin_text, (size_t)stdin_len, GUI2_SUBTASK_STDIN_MAX) : 0;
    NSString *sel_str = s_cap > 0 ? g2_ns_from_utf8(sel, s_cap) : nil;
    NSString *cwd_str = cwd_len > 0 ? g2_ns_from_utf8(cwd, cwd_len) : nil;
    if ((mode_code & SCRIPT_DETACHED_BIT) != 0uLL) {
        @autoreleasepool {
            NSMutableDictionary<NSString *, NSString *> *extra = [NSMutableDictionary dictionaryWithCapacity:2];
            if (first_arg.length > 0) extra[@"SWITCHBLADE_ARG"] = first_arg;
            if (sel_str.length > 0) extra[@"SWITCHBLADE_SELECTION"] = sel_str;
            NSString *home = NSHomeDirectory();
            NSString *fallback = (home && home.length > 0) ? home : [p stringByDeletingLastPathComponent];
            return subtask_spawn_detached(p, args, cwd_str, fallback, extra) ? 1uLL : 0uLL;
        }
    }
    NSData *in_data = (stdin_text && in_cap > 0) ? [NSData dataWithBytes:stdin_text length:in_cap] : nil;

    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0);
        queue = dispatch_queue_create("com.anomaly.switchblade.scripts", attr);
    });
    dispatch_async(queue, ^{
        @autoreleasepool {
            NSMutableDictionary<NSString *, NSString *> *extra = [NSMutableDictionary dictionaryWithCapacity:2];
            if (first_arg.length > 0) extra[@"SWITCHBLADE_ARG"] = first_arg;
            if (sel_str.length > 0) extra[@"SWITCHBLADE_SELECTION"] = sel_str;
            int code = 0;
            bool truncated = false;
            NSString *text = subtask_run_streaming_ex(p, args, in_data, cwd_str, [p stringByDeletingLastPathComponent], extra, nil, SCRIPT_TIMEOUT_S, &code, &truncated);
            uint64_t out_mode = mode_code | (truncated ? SCRIPT_TRUNCATED_BIT : 0uLL);
            gui2_scripts_push_result_record(p, code, out_mode, text);
            if (cb) cb(ctx, SWITCHBLADE_MENU_SCRIPT_DONE);
        }
    });
    return 1;
}

uint64_t switchblade_mac_script_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    uint64_t n = g2_tsv_fifo_drain(&g_script_fifo, buf, cap);
    return n ? n : g2_tsv_fifo_drain(&g_progress_fifo, buf, cap);
}
