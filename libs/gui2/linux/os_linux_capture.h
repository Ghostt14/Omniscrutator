// Async Linux screen capture (region or active window) to a private 0600 PNG for Ask AI (#748).
// Included by os_linux_scripts_tools.c right after Screen OCR to reuse socr_capture_region_for.
#pragma once
#include <time.h>

static pthread_mutex_t g_scap_mu = PTHREAD_MUTEX_INITIALIZER;
static bool            g_scap_busy = false;
static uint64_t        g_scap_seq = 1uLL;
static char            g_scap_buf[4096];
static size_t          g_scap_len = 0;

typedef struct {
    uint64_t host;
    uint64_t mode;
    uint64_t seq;
    char     dir[512];
} LinuxScreenCapJob;

static void scap_finish(uint64_t host, const char *prefix, const char *msg) {
    pthread_mutex_lock(&g_scap_mu);
    if (msg && msg[0]) snprintf(g_scap_buf, sizeof(g_scap_buf), "%s%s", prefix, msg);
    else snprintf(g_scap_buf, sizeof(g_scap_buf), "%s", prefix);
    g_scap_len = strlen(g_scap_buf);
    g_scap_busy = false;
    pthread_mutex_unlock(&g_scap_mu);
    gui2_linux_shell_post_menu(host, GUI2_MENU_SCREEN_CAPTURE_READY, 0);
}

static const char *scap_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

// Parses a JSON `"key": [a, b]` integer pair (used for `hyprctl activewindow -j` without jq).
static bool scap_parse_json_pair(const char *json, const char *quoted_key, long *a, long *b) {
    const char *p = strstr(json, quoted_key);
    if (!p) return false;
    p = scap_skip_ws(p + strlen(quoted_key));
    if (*p != ':') return false;
    p = scap_skip_ws(p + 1);
    if (*p != '[') return false;
    p = scap_skip_ws(p + 1);
    char *end = NULL;
    long v0 = strtol(p, &end, 10);
    if (end == p) return false;
    p = scap_skip_ws(end);
    if (*p != ',') return false;
    p = scap_skip_ws(p + 1);
    long v1 = strtol(p, &end, 10);
    if (end == p) return false;
    p = scap_skip_ws(end);
    if (*p != ']') return false;
    *a = v0;
    *b = v1;
    return true;
}

static SocrCapStatus scap_hyprland_window(const char *png_path, char *err, size_t err_sz) {
    char json[4096] = { 0 };
    char *hargv[] = { (char *)"hyprctl", (char *)"activewindow", (char *)"-j", NULL };
    Gui2LinuxChildOpts hopts = { .timeout_ms = 2000, .merge_stderr = false, .drain_to_eof = true };
    int hcode = 127;
    (void)gui2_linux_run_child(hargv, &hopts, json, sizeof(json), &hcode);
    long x = 0, y = 0, w = 0, h = 0;
    if (hcode != 0 || !scap_parse_json_pair(json, "\"at\"", &x, &y) ||
        !scap_parse_json_pair(json, "\"size\"", &w, &h) ||
        w <= 0 || h <= 0 || w > 32768 || h > 32768 ||
        x < -32768 || x > 32768 || y < -32768 || y > 32768) {
        snprintf(err, err_sz, "No active window to capture");
        return SOCR_ERR;
    }
    char geom[64];
    snprintf(geom, sizeof(geom), "%ld,%ld %ldx%ld", x, y, w, h);
    char *gargv[] = { (char *)"grim", (char *)"-g", geom, (char *)png_path, NULL };
    Gui2LinuxChildOpts gopts = { .timeout_ms = 5000, .merge_stderr = false, .drain_to_eof = true };
    char sink[64];
    int gcode = 127;
    (void)gui2_linux_run_child(gargv, &gopts, sink, sizeof(sink), &gcode);
    if (gcode == 0 && socr_file_nonempty(png_path)) return SOCR_OK;
    snprintf(err, err_sz, "Active window capture failed (grim)");
    return SOCR_ERR;
}

static SocrCapStatus scap_x11_maim_window(const char *png_path, char *err, size_t err_sz) {
    char wid[64] = { 0 };
    char *xargv[] = { (char *)"xdotool", (char *)"getactivewindow", NULL };
    Gui2LinuxChildOpts xopts = { .timeout_ms = 2000, .merge_stderr = false, .drain_to_eof = true };
    int xcode = 127;
    (void)gui2_linux_run_child(xargv, &xopts, wid, sizeof(wid), &xcode);
    os_lin_trim_clean(wid);
    bool digits = wid[0] != '\0';
    for (size_t i = 0; wid[i]; i++) {
        if (wid[i] < '0' || wid[i] > '9') { digits = false; break; }
    }
    if (xcode != 0 || !digits || strcmp(wid, "0") == 0) {
        snprintf(err, err_sz, "No active window to capture");
        return SOCR_ERR;
    }
    char *margv[] = { (char *)"maim", (char *)"-i", wid, (char *)png_path, NULL };
    return socr_run_file_tool(margv, png_path, err, err_sz);
}

static SocrCapStatus scap_capture_window(const char *png_path, char *err, size_t err_sz) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *st = getenv("XDG_SESSION_TYPE");
    const char *x11 = getenv("DISPLAY");
    const char *de = getenv("XDG_CURRENT_DESKTOP");
    const char *hypr = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    bool is_wl = (wl && wl[0]) || (st && strcmp(st, "wayland") == 0);
    bool is_x11 = !is_wl && x11 && x11[0];
    if (!is_wl && !is_x11) {
        snprintf(err, err_sz, "Screen capture needs an active Wayland or X11 display");
        return SOCR_ERR;
    }
    bool is_kde = de && strcasestr(de, "KDE") != NULL;
    bool is_gnome = de && (strcasestr(de, "GNOME") != NULL || strcasestr(de, "Unity") != NULL ||
                           strcasestr(de, "Pantheon") != NULL || strcasestr(de, "Budgie") != NULL);
    char *a_spec[]  = { (char *)"spectacle", (char *)"-b", (char *)"-n", (char *)"-a", (char *)"-o", (char *)png_path, NULL };
    char *a_gnome[] = { (char *)"gnome-screenshot", (char *)"-w", (char *)"-f", (char *)png_path, NULL };
    char *a_scrot[] = { (char *)"scrot", (char *)"-u", (char *)png_path, NULL };
    char *a_xfce[]  = { (char *)"xfce4-screenshooter", (char *)"-w", (char *)"-s", (char *)png_path, NULL };

    unlink(png_path);
    if (is_wl) {
        if (hypr && hypr[0] && os_lin_has_cmd("hyprctl") && os_lin_has_cmd("grim")) {
            return scap_hyprland_window(png_path, err, err_sz);
        }
        bool tried = false;
        if (is_kde && os_lin_has_cmd("spectacle")) {
            tried = true;
            SocrCapStatus rc = socr_run_file_tool(a_spec, png_path, err, err_sz);
            if (rc != SOCR_ERR) return rc;
        }
        if (is_gnome && os_lin_has_cmd("gnome-screenshot")) {
            tried = true;
            SocrCapStatus rc = socr_run_file_tool(a_gnome, png_path, err, err_sz);
            if (rc != SOCR_ERR) return rc;
        }
        if (!is_kde && os_lin_has_cmd("spectacle")) {
            tried = true;
            SocrCapStatus rc = socr_run_file_tool(a_spec, png_path, err, err_sz);
            if (rc != SOCR_ERR) return rc;
        }
        if (!is_gnome && os_lin_has_cmd("gnome-screenshot")) {
            tried = true;
            SocrCapStatus rc = socr_run_file_tool(a_gnome, png_path, err, err_sz);
            if (rc != SOCR_ERR) return rc;
        }
        if (!tried) {
            snprintf(err, err_sz, "Active window capture needs hyprctl + grim, spectacle, or gnome-screenshot on Wayland");
        }
        return SOCR_ERR;
    }

    bool tried = false;
    if (os_lin_has_cmd("maim") && os_lin_has_cmd("xdotool")) {
        tried = true;
        SocrCapStatus rc = scap_x11_maim_window(png_path, err, err_sz);
        if (rc != SOCR_ERR) return rc;
    }
    if (os_lin_has_cmd("scrot")) {
        tried = true;
        SocrCapStatus rc = socr_run_file_tool(a_scrot, png_path, err, err_sz);
        if (rc != SOCR_ERR) return rc;
    }
    if (os_lin_has_cmd("spectacle")) {
        tried = true;
        SocrCapStatus rc = socr_run_file_tool(a_spec, png_path, err, err_sz);
        if (rc != SOCR_ERR) return rc;
    }
    if (os_lin_has_cmd("gnome-screenshot")) {
        tried = true;
        SocrCapStatus rc = socr_run_file_tool(a_gnome, png_path, err, err_sz);
        if (rc != SOCR_ERR) return rc;
    }
    if (os_lin_has_cmd("xfce4-screenshooter")) {
        tried = true;
        SocrCapStatus rc = socr_run_file_tool(a_xfce, png_path, err, err_sz);
        if (rc != SOCR_ERR) return rc;
    }
    if (!tried) {
        snprintf(err, err_sz, "Install scrot, maim + xdotool, or spectacle for active window capture");
    }
    return SOCR_ERR;
}

static void *screen_capture_thread(void *arg) {
    LinuxScreenCapJob *job = (LinuxScreenCapJob *)arg;
    uint64_t host = job->host;
    uint64_t mode = job->mode;
    uint64_t seq = job->seq;
    char dir[512];
    memcpy(dir, job->dir, sizeof(dir));
    free(job);

    if (!os_lin_mkdir_p_0700(dir)) {
        scap_finish(host, "ERROR\t", "Couldn't create temporary capture folder");
        return NULL;
    }
    char png_path[768];
    int pw = snprintf(png_path, sizeof(png_path), "%s/capture-%d-%llu.png",
                      dir, (int)getpid(), (unsigned long long)seq);
    if (pw <= 0 || (size_t)pw >= sizeof(png_path)) {
        scap_finish(host, "ERROR\t", "Capture path is too long");
        return NULL;
    }
    unlink(png_path);
    // Let the compositor unmap the launcher panel and restore focus to the previous window.
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 120000000L };
    nanosleep(&delay, NULL);

    char err[256] = { 0 };
    SocrCapStatus rc = (mode == 1u)
        ? scap_capture_window(png_path, err, sizeof(err))
        : socr_capture_region_for(png_path, "screen capture", err, sizeof(err));
    struct stat st;
    if (rc == SOCR_OK && lstat(png_path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        (void)chmod(png_path, 0600);
        scap_finish(host, "OK\t", png_path);
        return NULL;
    }
    unlink(png_path);
    if (rc == SOCR_CANCEL) scap_finish(host, "CANCEL\n", NULL);
    else scap_finish(host, "ERROR\t", err[0] ? err : "Screen capture failed");
    return NULL;
}

static uint64_t scap_start(uint64_t host, uint64_t mode, const uint8_t *dir, uint64_t dir_len) {
    if (!host || !dir || dir_len == 0 || dir_len >= 512 || mode > 1u) return 0;
    if (gui2_linux_shell_is_headless(host)) return 0;
    pthread_mutex_lock(&g_scap_mu);
    if (g_scap_busy) { pthread_mutex_unlock(&g_scap_mu); return 0; }
    g_scap_busy = true;
    uint64_t seq = g_scap_seq++;
    pthread_mutex_unlock(&g_scap_mu);

    LinuxScreenCapJob *job = (LinuxScreenCapJob *)calloc(1, sizeof(*job));
    if (!job) {
        pthread_mutex_lock(&g_scap_mu);
        g_scap_busy = false;
        pthread_mutex_unlock(&g_scap_mu);
        return 0;
    }
    job->host = host;
    job->mode = mode;
    job->seq = seq;
    os_lin_cstr_from_slice(job->dir, sizeof(job->dir), dir, dir_len);
    pthread_t th;
    if (job->dir[0] == '\0' || pthread_create(&th, NULL, screen_capture_thread, job) != 0) {
        free(job);
        pthread_mutex_lock(&g_scap_mu);
        g_scap_busy = false;
        pthread_mutex_unlock(&g_scap_mu);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

static uint64_t scap_read(uint8_t *b, uint64_t c) {
    if (!b || c == 0) return 0;
    pthread_mutex_lock(&g_scap_mu);
    size_t n = gui2_linux_utf8_floor((const uint8_t *)g_scap_buf, g_scap_len, (size_t)c);
    if (n > 0) memcpy(b, g_scap_buf, n);
    g_scap_len = 0;
    pthread_mutex_unlock(&g_scap_mu);
    return (uint64_t)n;
}
