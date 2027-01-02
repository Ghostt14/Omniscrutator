// PipeWire / PulseAudio (pactl) helpers for os_linux_scripts_tools.c.
#pragma once

#include "os_linux_internal.h"

typedef struct {
    uint64_t id;
    bool     is_input;
    char     pactl_name[256];
} AudioDevMap;

static AudioDevMap g_audio_devs[64];
static uint32_t    g_audio_dev_count = 0;

// One line of `pactl <arg1> <arg2>`, forced to LC_ALL=C: pactl translates its own yes/no values,
// so a localized session would otherwise read "ja"/"nein" as neither. False on any failure or empty
// output; out_code receives the child exit status (124 on timeout).
static bool read_pactl_one_line_argv(const char *arg1, const char *arg2,
                                     char *out, size_t out_sz, int *out_code) {
    out[0] = 0;
    char *argv[4] = { (char *)"pactl", (char *)arg1, (char *)arg2, NULL };
    Gui2LinuxChildOpts opts = {
        .timeout_ms = 200, .merge_stderr = false, .drain_to_eof = false, .force_c_locale = true
    };
    int code = 127;
    size_t n = gui2_linux_run_child(argv, &opts, out, out_sz, &code);
    if (out_code) *out_code = code;
    if (code != 0 || n == 0) {
        out[0] = 0;
        return false;
    }
    char *nl = strchr(out, '\n');
    if (nl) *nl = 0;
    os_lin_trim_nl(out);
    return out[0] != 0;
}

// Map a PulseAudio/PipeWire index (0..UINT32_MAX-1; UINT32_MAX is PA_INVALID_INDEX) to a non-zero
// u32 wire ID (index + 1). The shared TSV parser and macOS/Windows hosts reserve 0 as invalid, and
// g_audio_devs resolves wire IDs back to pactl_name on switch.
static bool parse_pactl_wire_id(const char *s, uint64_t *out_id) {
    if (!s || *s < '0' || *s > '9') return false;
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10uLL + (uint64_t)(*s - '0');
        if (v >= (uint64_t)UINT32_MAX) return false;
        s++;
    }
    while (*s == ' ' || *s == '\t') s++;
    if (*s != '\0') return false;
    *out_id = v + 1uLL;
    return true;
}

static size_t emit_pactl_dev(
    bool is_input, uint64_t cur_id, const char *cur_name, const char *cur_desc,
    const char *def_name, uint8_t *buf, size_t off, size_t cap
) {
    if (!cur_name[0] || (is_input && strstr(cur_name, ".monitor") != NULL)) return off;
    int is_def = (def_name[0] && strcmp(cur_name, def_name) == 0) ? 1 : 0;
    const char *tr = strstr(cur_name, "bluez") ? "bluetooth" : (strstr(cur_name, "usb") ? "usb" : "builtin");
    const char *disp = cur_desc[0] ? cur_desc : cur_name;
    if (g_audio_dev_count < 64) {
        g_audio_devs[g_audio_dev_count].id = cur_id;
        g_audio_devs[g_audio_dev_count].is_input = is_input;
        snprintf(g_audio_devs[g_audio_dev_count].pactl_name, sizeof(g_audio_devs[0].pactl_name), "%s", cur_name);
        g_audio_dev_count++;
    }
    int w = snprintf((char *)buf + off, cap - off, "DEV\t%llu\t%s\t%d\t%s\t%s\n",
                     (unsigned long long)cur_id, is_input ? "in" : "out", is_def, tr, disp);
    if (w > 0 && off + (size_t)w < cap) off += (size_t)w;
    return off;
}

static size_t append_pactl_devs(bool is_input, const char *def_name,
                                uint8_t *buf, size_t off, size_t cap, bool *out_timed_out) {
    if (out_timed_out) *out_timed_out = false;
    char *raw = (char *)malloc(65536u);
    if (!raw) return off;
    char *argv[4] = { (char *)"pactl", (char *)"list", (char *)(is_input ? "sources" : "sinks"), NULL };
    Gui2LinuxChildOpts opts = {
        .timeout_ms = 200, .merge_stderr = false, .drain_to_eof = false, .force_c_locale = true
    };
    int code = 127;
    size_t n = gui2_linux_run_child(argv, &opts, raw, 65536u, &code);
    if (code == 124) {
        if (out_timed_out) *out_timed_out = true;
        free(raw);
        return off;
    }
    if (n == 0 || (code != 0 && n + 1u < 65536u)) {
        free(raw);
        return off;
    }
    uint64_t cur_id = 0;
    char cur_name[256] = { 0 };
    char cur_desc[256] = { 0 };
    bool have = false;
    char *cursor = raw;
    while (*cursor) {
        char *line = cursor;
        char *nl = strchr(cursor, '\n');
        if (nl) { *nl = '\0'; cursor = nl + 1; }
        else { cursor += strlen(cursor); }
        os_lin_trim_nl(line);
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(line, is_input ? "Source #" : "Sink #", is_input ? 8 : 6) == 0) {
            if (have) off = emit_pactl_dev(is_input, cur_id, cur_name, cur_desc, def_name, buf, off, cap);
            cur_name[0] = 0; cur_desc[0] = 0;
            have = parse_pactl_wire_id(line + (is_input ? 8 : 6), &cur_id);
        } else if (have && strncmp(p, "Name: ", 6) == 0) {
            snprintf(cur_name, sizeof(cur_name), "%s", p + 6);
        } else if (have && strncmp(p, "Description: ", 13) == 0) {
            snprintf(cur_desc, sizeof(cur_desc), "%s", p + 13);
        }
    }
    if (have) off = emit_pactl_dev(is_input, cur_id, cur_name, cur_desc, def_name, buf, off, cap);
    free(raw);
    return off;
}

static uint64_t os_lin_audio_read(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    g_audio_dev_count = 0;
    if (!os_lin_has_cmd("pactl")) {
        int w = snprintf((char *)buf, (size_t)cap, "ERROR\tInstall pactl to control audio\n");
        return (w > 0 && (size_t)w < (size_t)cap) ? (uint64_t)w : 0;
    }
    char def_sink[256] = { 0 }, def_src[256] = { 0 }, vol_s[256] = { 0 }, mute_s[128] = { 0 };
    int code = 0;
    // Read sink and source defaults independently (a desktop without a mic has no default source),
    // while bailing immediately on timeout (124) so an unresponsive daemon never stalls 6 calls.
    (void)read_pactl_one_line_argv("get-default-sink", NULL, def_sink, sizeof(def_sink), &code);
    if (code == 124) return 0;
    if (strcmp(def_sink, "@DEFAULT_SINK@") == 0) def_sink[0] = 0;

    (void)read_pactl_one_line_argv("get-default-source", NULL, def_src, sizeof(def_src), &code);
    if (code == 124) return 0;
    if (strcmp(def_src, "@DEFAULT_SOURCE@") == 0) def_src[0] = 0;

    uint64_t pct = 0;
    int muted = 0, has_vol = 0;
    if (def_sink[0]) {
        has_vol = 1;
        pct = 50;
        (void)read_pactl_one_line_argv("get-sink-volume", "@DEFAULT_SINK@", vol_s, sizeof(vol_s), &code);
        if (code == 124) return 0;
        (void)read_pactl_one_line_argv("get-sink-mute", "@DEFAULT_SINK@", mute_s, sizeof(mute_s), &code);
        if (code == 124) return 0;
        char *pc = strchr(vol_s, '%');
        if (pc) {
            char *q = pc;
            while (q > vol_s && q[-1] >= '0' && q[-1] <= '9') q--;
            pct = gui2_parse_u64(q, NULL);
            if (pct > 100) pct = 100;
        }
        muted = strstr(mute_s, "yes") ? 1 : 0;
    }

    size_t off = 0;
    int w = snprintf((char *)buf, (size_t)cap, "VOL\t%llu\t%d\t%d\n",
                     (unsigned long long)pct, muted, has_vol);
    if (w > 0 && (size_t)w < cap) off = (size_t)w;
    bool timed_out = false;
    off = append_pactl_devs(false, def_sink, buf, off, (size_t)cap, &timed_out);
    if (timed_out) return 0;
    off = append_pactl_devs(true, def_src, buf, off, (size_t)cap, &timed_out);
    if (timed_out) return 0;
    if (!def_sink[0] && !def_src[0] && g_audio_dev_count == 0) return 0;
    return (uint64_t)off;
}
