/*
 * cli_shim.c - Console-subsystem (.com) launcher beside a GUI-subsystem .exe.
 *
 * On Windows, switchblade.exe uses /SUBSYSTEM:WINDOWS so launching from Explorer,
 * the Start menu, or autostart never flashes a console window. Because PATHEXT
 * checks .COM before .EXE, placing this binary as switchblade.com next to
 * switchblade.exe gives terminals working stdout/stderr, stdin, Ctrl+C, and exit
 * codes without changing how GUI launches behave.
 *
 * With no arguments, the sibling .exe starts as a resident GUI app and this
 * shim exits 0 immediately. With arguments, it
 * forwards the raw UTF-16 argument tail and deduplicated standard handles,
 * bridges real console stdout/stderr through anonymous pipes (Windows strips
 * inherited condrv handles in /SUBSYSTEM:WINDOWS children), binds the child to
 * a kill-on-close job object, waits, and returns its exact exit code.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define MAX_MODULE_PATH 65536u
#define MAX_CMDLINE_LEN 32767u /* includes terminating NUL */

typedef struct {
    HANDLE src_con;   /* original console handle (not owned) */
    HANDLE read_end;  /* owned by pump thread once started */
    HANDLE write_end; /* closed in parent right after CreateProcessW */
    HANDLE thread;
} PipePump;

static SRWLOCK g_child_lock = SRWLOCK_INIT;
static DWORD g_child_pid = 0;
static HANDLE g_child_proc = NULL;
static bool g_child_in_job = false;

static bool child_attached_to_console(DWORD pid) {
    for (DWORD cap = 16; cap <= 4096; ) {
        DWORD *pids = (DWORD *)malloc(cap * sizeof(DWORD));
        if (!pids) return false;
        DWORD count = GetConsoleProcessList(pids, cap);
        if (count == 0) { free(pids); return false; }
        if (count <= cap) {
            bool found = false;
            for (DWORD i = 0; i < count; i++) {
                if (pids[i] == pid) { found = true; break; }
            }
            free(pids);
            return found;
        }
        free(pids);
        cap = count + 8;
    }
    return false;
}

static void set_child_state(DWORD pid, HANDLE proc, bool in_job) {
    AcquireSRWLockExclusive(&g_child_lock);
    g_child_pid = pid;
    g_child_proc = proc;
    g_child_in_job = in_job;
    ReleaseSRWLockExclusive(&g_child_lock);
}

static BOOL WINAPI on_console_ctrl(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    AcquireSRWLockShared(&g_child_lock);
    DWORD pid = g_child_pid;
    ReleaseSRWLockShared(&g_child_lock);
    if (pid == 0) return FALSE;
    /* Stay alive if the GUI child called AttachConsole so we report its exit
     * code; otherwise let default termination close the kill-on-close job. */
    if (child_attached_to_console(pid)) return TRUE;
    AcquireSRWLockShared(&g_child_lock);
    if (!g_child_in_job && g_child_proc) {
        TerminateProcess(g_child_proc, STATUS_CONTROL_C_EXIT);
    }
    ReleaseSRWLockShared(&g_child_lock);
    return FALSE;
}

/* Return the length (0..3) of an incomplete UTF-8 sequence at the end of buf. */
static DWORD utf8_incomplete_tail(const unsigned char *buf, DWORD len) {
    DWORD limit = len < 3 ? len : 3;
    for (DWORD i = 1; i <= limit; i++) {
        unsigned char b = buf[len - i];
        if ((b & 0x80u) == 0) return 0;
        if ((b & 0xC0u) == 0x80u) continue;
        DWORD need = 0;
        if (b >= 0xC2u && b <= 0xDFu) need = 2;
        else if ((b & 0xF0u) == 0xE0u) need = 3;
        else if (b >= 0xF0u && b <= 0xF4u) need = 4;
        else return 0;
        return i < need ? i : 0;
    }
    return 0;
}

static void write_console_utf8(HANDLE dst, const char *buf, DWORD len, wchar_t *wbuf, int wcap) {
    if (len == 0) return;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, (int)len, wbuf, wcap);
    if (wlen <= 0) return;
    for (DWORD off = 0, wr = 0; off < (DWORD)wlen; off += wr) {
        if (!WriteConsoleW(dst, wbuf + off, (DWORD)wlen - off, &wr, NULL) || wr == 0) break;
    }
}

static DWORD WINAPI pump_proc(LPVOID param) {
    PipePump *p = (PipePump *)param;
    HANDLE rd = p->read_end, dst = p->src_con;
    DWORD mode = 0;
    bool is_console = GetConsoleMode(dst, &mode) != 0;
    char buf[4096];
    wchar_t wbuf[4096]; /* each UTF-8 byte produces at most one UTF-16 code unit */
    DWORD carry = 0, n = 0;
    while (ReadFile(rd, buf + carry, (DWORD)sizeof(buf) - carry, &n, NULL) && n > 0) {
        DWORD total = carry + n;
        if (is_console) {
            DWORD tail = utf8_incomplete_tail((const unsigned char *)buf, total);
            DWORD ready = total - tail;
            write_console_utf8(dst, buf, ready, wbuf, (int)(sizeof(wbuf) / sizeof(wbuf[0])));
            if (tail > 0) memmove(buf, buf + ready, tail);
            carry = tail;
        } else {
            for (DWORD off = 0, wr = 0; off < total; off += wr) {
                if (!WriteFile(dst, buf + off, total - off, &wr, NULL) || wr == 0) break;
            }
            carry = 0;
        }
    }
    if (is_console && carry > 0) {
        write_console_utf8(dst, buf, carry, wbuf, (int)(sizeof(wbuf) / sizeof(wbuf[0])));
    }
    CloseHandle(rd);
    return 0;
}

static wchar_t *get_self_path(void) {
    for (DWORD cap = 512; cap <= MAX_MODULE_PATH; cap *= 2) {
        wchar_t *buf = (wchar_t *)malloc(cap * sizeof(wchar_t));
        if (!buf) return NULL;
        DWORD n = GetModuleFileNameW(NULL, buf, cap);
        if (n == 0) { free(buf); return NULL; }
        if (n < cap) return buf;
        free(buf);
    }
    return NULL;
}

static wchar_t *sibling_exe_path(const wchar_t *self_path) {
    size_t len = wcslen(self_path);
    size_t base = 0;
    for (size_t i = 0; i < len; i++) {
        if (self_path[i] == L'\\' || self_path[i] == L'/') base = i + 1;
    }
    size_t stem_end = len;
    for (size_t i = len; i > base; i--) {
        if (self_path[i - 1] == L'.') { stem_end = i - 1; break; }
    }
    if (stem_end == base) return NULL;
    wchar_t *out = (wchar_t *)malloc((stem_end + 5) * sizeof(wchar_t));
    if (!out) return NULL;
    memcpy(out, self_path, stem_end * sizeof(wchar_t));
    memcpy(out + stem_end, L".exe", 5 * sizeof(wchar_t));
    return out;
}

static const wchar_t *skip_argv0(const wchar_t *cmd) {
    const wchar_t *p = cmd ? cmd : L"";
    while (*p == L' ' || *p == L'\t') p++;
    if (*p == L'"') {
        p++;
        while (*p && *p != L'"') p++;
        if (*p == L'"') p++;
    } else {
        bool in_quote = false;
        while (*p && (in_quote || (*p != L' ' && *p != L'\t'))) {
            if (*p == L'"') in_quote = !in_quote;
            p++;
        }
    }
    while (*p == L' ' || *p == L'\t') p++;
    return p;
}

static wchar_t *build_cmdline(const wchar_t *exe_path, const wchar_t *tail) {
    size_t exe_len = wcslen(exe_path);
    size_t tail_len = wcslen(tail);
    size_t total = exe_len + 2 + (tail_len ? (1 + tail_len) : 0);
    if (total >= MAX_CMDLINE_LEN) return NULL;
    wchar_t *buf = (wchar_t *)malloc((total + 1) * sizeof(wchar_t));
    if (!buf) return NULL;
    size_t off = 0;
    buf[off++] = L'"';
    memcpy(buf + off, exe_path, exe_len * sizeof(wchar_t));
    off += exe_len;
    buf[off++] = L'"';
    if (tail_len) {
        buf[off++] = L' ';
        memcpy(buf + off, tail, tail_len * sizeof(wchar_t));
        off += tail_len;
    }
    buf[off] = L'\0';
    return buf;
}

static HANDLE prepare_std_handle(DWORD id, bool is_output, HANDLE list[3], size_t *count,
                                 PipePump pumps[2], size_t *npumps) {
    HANDLE h = GetStdHandle(id);
    if (!h || h == INVALID_HANDLE_VALUE) return NULL;
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) {
        /* Windows clears condrv handles passed to a GUI-subsystem child, and
         * UCRT binds fds 0-2 before main() could call AttachConsole. Relay
         * console stdout/stderr via a pipe; leave console stdin NULL so we
         * never steal keystrokes from the parent shell. */
        if (!is_output) return NULL;
        for (size_t i = 0; i < *npumps; i++) {
            if (pumps[i].src_con == h) return pumps[i].write_end; /* e.g. 2>&1 */
        }
        SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
        HANDLE rd = NULL, wr = NULL;
        if (!CreatePipe(&rd, &wr, &sa, 0)) return NULL;
        if (!SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0)) {
            CloseHandle(rd);
            CloseHandle(wr);
            return NULL;
        }
        pumps[(*npumps)++] = (PipePump){ h, rd, wr, NULL };
        list[(*count)++] = wr;
        return wr;
    }
    for (size_t i = 0; i < *count; i++) {
        if (list[i] == h) return h; /* already inheritable and listed */
    }
    if (!SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) return NULL;
    list[(*count)++] = h;
    return h;
}

static void close_pump_writes(PipePump pumps[2], size_t npumps) {
    for (size_t i = 0; i < npumps; i++) {
        if (pumps[i].write_end) { CloseHandle(pumps[i].write_end); pumps[i].write_end = NULL; }
    }
}

static void finish_pumps(PipePump pumps[2], size_t npumps) {
    for (size_t i = 0; i < npumps; i++) {
        if (pumps[i].thread) {
            if (WaitForSingleObject(pumps[i].thread, 2000) == WAIT_TIMEOUT) {
                CancelSynchronousIo(pumps[i].thread);
                WaitForSingleObject(pumps[i].thread, 1000);
            }
            CloseHandle(pumps[i].thread);
        } else if (pumps[i].read_end) {
            CloseHandle(pumps[i].read_end);
        }
    }
}

static HANDLE create_kill_job(void) {
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job) return NULL;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    memset(&info, 0, sizeof(info));
    info.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
            CloseHandle(job);
            return NULL;
        }
    }
    return job;
}

static int launch_detached(const wchar_t *exe_path, wchar_t *cmdline) {
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);
    if (!CreateProcessW(exe_path, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        fwprintf(stderr, L"switchblade: failed to start '%ls' (err=%lu)\n", exe_path, GetLastError());
        return 1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

static int launch_and_wait(const wchar_t *exe_path, wchar_t *cmdline) {
    STARTUPINFOEXW si = {0};
    si.StartupInfo.cb = sizeof(STARTUPINFOW);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;

    HANDLE list[3] = { NULL, NULL, NULL };
    PipePump pumps[2] = { {0}, {0} };
    size_t nlist = 0, npumps = 0;
    si.StartupInfo.hStdInput = prepare_std_handle(STD_INPUT_HANDLE, false, list, &nlist, pumps, &npumps);
    si.StartupInfo.hStdOutput = prepare_std_handle(STD_OUTPUT_HANDLE, true, list, &nlist, pumps, &npumps);
    si.StartupInfo.hStdError = prepare_std_handle(STD_ERROR_HANDLE, true, list, &nlist, pumps, &npumps);

    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    DWORD flags = 0;
    BOOL inherit = FALSE;
    if (nlist > 0) {
        SIZE_T sz = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &sz);
        attrs = sz ? (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(sz) : NULL;
        bool init = attrs && InitializeProcThreadAttributeList(attrs, 1, 0, &sz);
        if (!init || !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                list, nlist * sizeof(HANDLE), NULL, NULL)) {
            DWORD err = GetLastError();
            if (init) DeleteProcThreadAttributeList(attrs);
            free(attrs);
            close_pump_writes(pumps, npumps);
            finish_pumps(pumps, npumps);
            fwprintf(stderr, L"switchblade: failed to configure handle list (err=%lu)\n", err);
            return 1;
        }
        si.StartupInfo.cb = sizeof(si);
        si.lpAttributeList = attrs;
        flags |= EXTENDED_STARTUPINFO_PRESENT;
        inherit = TRUE;
    }

    HANDLE job = create_kill_job();
    if (job) flags |= CREATE_SUSPENDED;
    SetConsoleCtrlHandler(on_console_ctrl, TRUE);

    PROCESS_INFORMATION pi = {0};
    BOOL created = CreateProcessW(exe_path, cmdline, NULL, NULL, inherit, flags,
                                  NULL, NULL, &si.StartupInfo, &pi);
    DWORD create_err = created ? 0 : GetLastError();
    if (attrs) { DeleteProcThreadAttributeList(attrs); free(attrs); }
    close_pump_writes(pumps, npumps);
    if (!created) {
        SetConsoleCtrlHandler(on_console_ctrl, FALSE);
        finish_pumps(pumps, npumps);
        if (job) CloseHandle(job);
        fwprintf(stderr, L"switchblade: failed to start '%ls' (err=%lu)\n", exe_path, create_err);
        return 1;
    }

    bool in_job = false;
    if (job) {
        if (AssignProcessToJobObject(job, pi.hProcess)) in_job = true;
        else { CloseHandle(job); job = NULL; } /* non-breakaway outer job */
    }
    for (size_t i = 0; i < npumps; i++) {
        pumps[i].thread = CreateThread(NULL, 0, pump_proc, &pumps[i], 0, NULL);
        if (!pumps[i].thread) { CloseHandle(pumps[i].read_end); pumps[i].read_end = NULL; }
    }
    set_child_state(pi.dwProcessId, pi.hProcess, in_job);

    if ((flags & CREATE_SUSPENDED) && ResumeThread(pi.hThread) == (DWORD)-1) {
        DWORD err = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        set_child_state(0, NULL, false);
        SetConsoleCtrlHandler(on_console_ctrl, FALSE);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (job) CloseHandle(job);
        finish_pumps(pumps, npumps);
        fwprintf(stderr, L"switchblade: failed to resume '%ls' (err=%lu)\n", exe_path, err);
        return 1;
    }
    CloseHandle(pi.hThread);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    if (!GetExitCodeProcess(pi.hProcess, &exit_code)) exit_code = 1;

    set_child_state(0, NULL, false);
    SetConsoleCtrlHandler(on_console_ctrl, FALSE);
    CloseHandle(pi.hProcess);
    if (job) CloseHandle(job); /* release any non-breakaway grandchild before draining pipes */
    finish_pumps(pumps, npumps);
    return (int)exit_code;
}

int wmain(void) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
    int rc = 1;
    wchar_t *self_path = get_self_path();
    wchar_t *exe_path = self_path ? sibling_exe_path(self_path) : NULL;
    wchar_t *cmdline = NULL;
    if (!self_path || !exe_path) {
        fwprintf(stderr, L"switchblade: failed to resolve executable path\n");
        goto done;
    }
    if (_wcsicmp(self_path, exe_path) == 0) {
        fwprintf(stderr, L"switchblade: shim must be named .com beside its .exe ('%ls')\n", self_path);
        rc = 2;
        goto done;
    }
    DWORD attr = GetFileAttributesW(exe_path);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        fwprintf(stderr, L"switchblade: could not find '%ls'\n", exe_path);
        goto done;
    }
    const wchar_t *tail = skip_argv0(GetCommandLineW());
    cmdline = build_cmdline(exe_path, tail);
    if (!cmdline) {
        fwprintf(stderr, L"switchblade: command line too long\n");
        goto done;
    }
    rc = (*tail == L'\0') ? launch_detached(exe_path, cmdline)
                           : launch_and_wait(exe_path, cmdline);
done:
    free(cmdline);
    free(exe_path);
    free(self_path);
    return rc;
}
