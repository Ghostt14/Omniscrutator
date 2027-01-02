// Linux audio (pactl), color picker, OCR (tesseract), and ctl socket.
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_audio.h"
#include "ctl_framing.h"
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

// ============================================================================
// PipeWire / PulseAudio Audio Device Switcher & Volume (pactl)
// ============================================================================
uint64_t switchblade_mac_audio_read(uint8_t *buf, uint64_t cap) {
    return os_lin_audio_read(buf, cap);
}

uint64_t switchblade_mac_audio_read_passive(uint8_t *buf, uint64_t cap) {
    return switchblade_mac_audio_read(buf, cap);
}

static uint64_t spawn_detached_pactl(const char *subcmd, const char *arg1, const char *arg2) {
    char *argv[5] = { (char *)"pactl", (char *)subcmd, (char *)arg1, (char *)arg2, NULL };
    return gui2_linux_spawn_detached(argv) ? 1u : 0u;
}

static bool run_pactl(const char *subcmd, const char *arg1, const char *arg2) {
    char *argv[5] = { (char *)"pactl", (char *)subcmd, (char *)arg1, (char *)arg2, NULL };
    Gui2LinuxChildOpts opts = { .timeout_ms = 200, .merge_stderr = false, .drain_to_eof = false, .force_c_locale = true };
    char out[64] = { 0 };
    int code = 127;
    (void)gui2_linux_run_child(argv, &opts, out, sizeof(out), &code);
    return code == 0;
}

uint64_t switchblade_mac_audio_set_default(uint64_t id, uint64_t inp) {
    if (id == 0 || id > UINT32_MAX || !os_lin_has_cmd("pactl")) return 0;
    const char *name = NULL;
    for (uint32_t i = 0; i < g_audio_dev_count; i++) {
        if (g_audio_devs[i].id == id && g_audio_devs[i].is_input == (inp != 0)) {
            name = g_audio_devs[i].pactl_name;
            break;
        }
    }
    if (!name) return 0;
    return spawn_detached_pactl(inp ? "set-default-source" : "set-default-sink", name, NULL);
}

uint64_t switchblade_mac_audio_set_volume(uint64_t pct) {
    if (!os_lin_has_cmd("pactl")) return 0;
    if (pct > 100) pct = 100;
    char arg[32]; snprintf(arg, sizeof(arg), "%llu%%", (unsigned long long)pct);
    // Wait for the volume write so unmuting never precedes it (and the caller's reload sees both).
    if (!run_pactl("set-sink-volume", "@DEFAULT_SINK@", arg)) return 0;
    if (pct > 0) (void)run_pactl("set-sink-mute", "@DEFAULT_SINK@", "0");
    return 1u;
}

uint64_t switchblade_mac_audio_set_mute(uint64_t m) {
    if (!os_lin_has_cmd("pactl")) return 0;
    return spawn_detached_pactl("set-sink-mute", "@DEFAULT_SINK@", m ? "1" : "0");
}

// System commands: only the default-input mute toggle has a portable Linux equivalent (pactl).
// Keep Awake, Finder hidden files, disk eject, and notification dismissal stay macOS-only (0).
uint64_t switchblade_mac_system_command(uint64_t op) {
    if (op != SWITCHBLADE_SYS_OP_MIC_MUTE_TOGGLE) return 0;
    if (!os_lin_has_cmd("pactl")) return 0;
    if (!run_pactl("set-source-mute", "@DEFAULT_SOURCE@", "toggle")) return 0;
    char mute_s[128] = { 0 };
    if (!read_pactl_one_line_argv("get-source-mute", "@DEFAULT_SOURCE@", mute_s, sizeof(mute_s), NULL)) return 0;
    if (strstr(mute_s, "yes")) return 2uLL;
    if (strstr(mute_s, "no")) return 1uLL;
    return 0;
}

// ============================================================================
// Color Picker (session-aware) & Screen OCR (grim + slurp + tesseract)
// ============================================================================
static bool color_pick_is_hyprland(bool is_wl) {
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!is_wl || !sig || !sig[0] || strchr(sig, '/')) return false;
    char path[512];
    struct stat st;
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && rt[0]) {
        int n = snprintf(path, sizeof(path), "%s/hypr/%s/.socket.sock", rt, sig);
        if (n > 0 && (size_t)n < sizeof(path) && stat(path, &st) == 0 && S_ISSOCK(st.st_mode)) return true;
    }
    int n = snprintf(path, sizeof(path), "/tmp/hypr/%s/.socket.sock", sig);
    return n > 0 && (size_t)n < sizeof(path) && stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

static bool color_pick_parse_rgb(const char *out, int32_t *packed_out) {
    const char *h = strchr(out, '#');
    if (h && strlen(h) >= 7) {
        int r1 = os_lin_hex_val(h[1]), r2 = os_lin_hex_val(h[2]);
        int g1 = os_lin_hex_val(h[3]), g2 = os_lin_hex_val(h[4]);
        int b1 = os_lin_hex_val(h[5]), b2 = os_lin_hex_val(h[6]);
        if (r1 >= 0 && r2 >= 0 && g1 >= 0 && g2 >= 0 && b1 >= 0 && b2 >= 0) {
            *packed_out = ((r1 * 16 + r2) << 16) | ((g1 * 16 + g2) << 8) | (b1 * 16 + b2);
            return true;
        }
    }
    // GTK3/GTK4 zenity --color-selection prints rgb(r,g,b) or rgba(r,g,b,a).
    const char *p = strstr(out, "rgb");
    if (p) {
        int r = -1, g = -1, b = -1;
        if ((sscanf(p, "rgb(%d , %d , %d)", &r, &g, &b) == 3 ||
             sscanf(p, "rgba(%d , %d , %d ,", &r, &g, &b) == 3) &&
            r >= 0 && r <= 255 && g >= 0 && g <= 255 && b >= 0 && b <= 255) {
            *packed_out = (r << 16) | (g << 8) | b;
            return true;
        }
    }
    return false;
}

static void *color_pick_thread(void *arg) {
    uint64_t host = (uint64_t)(uintptr_t)arg;
    // Omit hyprpicker's -n (--notify) so it does not double-notify alongside Switchblade.
    char *argv_hp[] = { (char *)"hyprpicker", NULL };
    char *argv_xc[] = { (char *)"xcolor", NULL };
    char *argv_kd[] = { (char *)"kdialog", (char *)"--getcolor", NULL };
    char *argv_kc[] = { (char *)"kcolorchooser", (char *)"--print", NULL };
    char *argv_zn[] = { (char *)"zenity", (char *)"--color-selection", NULL };
    char *argv_gp[] = { (char *)"gpick", (char *)"-p", (char *)"-s", (char *)"-o", NULL };

    const char *wl = getenv("WAYLAND_DISPLAY"), *st = getenv("XDG_SESSION_TYPE");
    const char *x11 = getenv("DISPLAY"), *de = getenv("XDG_CURRENT_DESKTOP");
    bool is_wl = (wl && wl[0]) || (st && strcmp(st, "wayland") == 0);
    bool is_gnome = de && (strcasestr(de, "GNOME") || strcasestr(de, "Unity") ||
                           strcasestr(de, "Pantheon") || strcasestr(de, "Budgie"));
    typedef struct { char *const *argv; int cancel_code; } PickerCand;
    PickerCand cands[6];
    size_t nc = 0;
    // hyprpicker >= 0.4.6 exits 2 on Escape (older releases exit 0) and 1 on errors.
    if (color_pick_is_hyprland(is_wl)) cands[nc++] = (PickerCand){ argv_hp, 2 };
    if (!is_wl && x11 && x11[0]) cands[nc++] = (PickerCand){ argv_xc, 1 };
    if (is_gnome) cands[nc++] = (PickerCand){ argv_zn, 1 };
    cands[nc++] = (PickerCand){ argv_kd, 1 };
    cands[nc++] = (PickerCand){ argv_kc, 1 };
    if (!is_gnome) cands[nc++] = (PickerCand){ argv_zn, 1 };
    cands[nc++] = (PickerCand){ argv_gp, 1 };

    Gui2LinuxChildOpts opts = { .timeout_ms = 120000, .merge_stderr = false, .drain_to_eof = true };
    for (size_t i = 0; i < nc; i++) {
        if (!os_lin_has_cmd(cands[i].argv[0])) continue;
        char out[128] = { 0 };
        int code = 127;
        size_t got = gui2_linux_run_child(cands[i].argv, &opts, out, sizeof(out), &code);
        if (got > 0 && code == 0) {
            os_lin_trim_nl(out);
            int32_t packed = 0;
            if (color_pick_parse_rgb(out, &packed)) {
                gui2_linux_shell_post_menu(host, GUI2_MENU_COLOR_PICKED, packed);
                return NULL;
            }
        }
        // Stop on user cancel (exit 0 with no color, or the picker's cancel exit code) and timeout;
        // fall through when hyprpicker or a broken backend fails to run.
        if (code == 0 || code == 124 || (cands[i].cancel_code > 0 && code == cands[i].cancel_code)) break;
    }
    gui2_linux_shell_post_menu(host, GUI2_MENU_COLOR_CANCELLED, 0);
    return NULL;
}

uint64_t switchblade_mac_pick_color(uint64_t h) {
    pthread_t th;
    if (pthread_create(&th, NULL, color_pick_thread, (void *)(uintptr_t)h) != 0) return 0;
    pthread_detach(th);
    return 1;
}

static pthread_mutex_t g_socr_mu = PTHREAD_MUTEX_INITIALIZER;
static char            g_socr_buf[32768];
static size_t          g_socr_len = 0;

typedef enum { SOCR_OK = 0, SOCR_CANCEL = 1, SOCR_ERR = 2 } SocrCapStatus;
typedef enum {
    SOCR_TOOL_GRIM,
    SOCR_TOOL_SPECTACLE,
    SOCR_TOOL_GNOME,
    SOCR_TOOL_FLAMESHOT,
    SOCR_TOOL_MAIM,
    SOCR_TOOL_SCROT,
    SOCR_TOOL_XFCE,
    SOCR_TOOL_IMPORT,
} SocrTool;

static void socr_finish(uint64_t host, const char *prefix, const char *msg) {
    pthread_mutex_lock(&g_socr_mu);
    if (msg && msg[0]) snprintf(g_socr_buf, sizeof(g_socr_buf), "%s%s", prefix, msg);
    else snprintf(g_socr_buf, sizeof(g_socr_buf), "%s", prefix);
    g_socr_len = strlen(g_socr_buf);
    pthread_mutex_unlock(&g_socr_mu);
    gui2_linux_shell_post_menu(host, GUI2_MENU_SCREEN_OCR_READY, 0);
}

static bool socr_file_nonempty(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static bool socr_looks_cancelled(const char *msg) {
    return !msg[0] || strcasestr(msg, "cancel") != NULL || strcasestr(msg, "abort") != NULL;
}

static bool socr_tool_available(SocrTool t) {
    switch (t) {
        case SOCR_TOOL_GRIM:      return os_lin_has_cmd("grim") && os_lin_has_cmd("slurp");
        case SOCR_TOOL_SPECTACLE: return os_lin_has_cmd("spectacle");
        case SOCR_TOOL_GNOME:     return os_lin_has_cmd("gnome-screenshot");
        case SOCR_TOOL_FLAMESHOT: return os_lin_has_cmd("flameshot");
        case SOCR_TOOL_MAIM:      return os_lin_has_cmd("maim");
        case SOCR_TOOL_SCROT:     return os_lin_has_cmd("scrot");
        case SOCR_TOOL_XFCE:      return os_lin_has_cmd("xfce4-screenshooter");
        case SOCR_TOOL_IMPORT:    return os_lin_has_cmd("import");
    }
    return false;
}

static SocrCapStatus socr_run_file_tool(char *const argv[], const char *png_path, char *err, size_t err_sz) {
    char out[256] = { 0 };
    Gui2LinuxChildOpts opts = { .timeout_ms = 60000, .merge_stderr = true, .drain_to_eof = true };
    int code = 127;
    (void)gui2_linux_run_child(argv, &opts, out, sizeof(out), &code);
    os_lin_trim_clean(out);
    if (code == 0 && socr_file_nonempty(png_path)) return SOCR_OK;
    if (code == 0 || (code == 1 && socr_looks_cancelled(out))) return SOCR_CANCEL;
    snprintf(err, err_sz, "Screen capture failed (%s)", argv[0]);
    return SOCR_ERR;
}

static SocrCapStatus socr_run_tool(SocrTool t, const char *png_path, char *err, size_t err_sz) {
    unlink(png_path);
    if (t == SOCR_TOOL_GRIM) {
        char geom[256] = { 0 };
        char *slurp_argv[] = { (char *)"slurp", NULL };
        Gui2LinuxChildOpts sopts = { .timeout_ms = 60000, .merge_stderr = true, .drain_to_eof = true };
        int scode = 127;
        (void)gui2_linux_run_child(slurp_argv, &sopts, geom, sizeof(geom), &scode);
        os_lin_trim_clean(geom);
        if (scode != 0 || !geom[0]) {
            if (scode == 0 || (scode == 1 && socr_looks_cancelled(geom))) return SOCR_CANCEL;
            snprintf(err, err_sz, "Region selection failed (slurp unsupported on this compositor)");
            return SOCR_ERR;
        }
        char *grim_argv[] = { (char *)"grim", (char *)"-g", geom, (char *)png_path, NULL };
        Gui2LinuxChildOpts gopts = { .timeout_ms = 5000, .merge_stderr = false, .drain_to_eof = true };
        char sink[64];
        int gcode = 127;
        (void)gui2_linux_run_child(grim_argv, &gopts, sink, sizeof(sink), &gcode);
        if (gcode == 0 && socr_file_nonempty(png_path)) return SOCR_OK;
        snprintf(err, err_sz, "Screen capture failed (grim)");
        return SOCR_ERR;
    }
    if (t == SOCR_TOOL_FLAMESHOT) {
        const size_t cap = 16u * 1024u * 1024u + 1u;
        uint8_t *buf = (uint8_t *)malloc(cap);
        if (!buf) { snprintf(err, err_sz, "Out of memory during screen capture"); return SOCR_ERR; }
        char *argv[] = { (char *)"flameshot", (char *)"gui", (char *)"--raw", NULL };
        Gui2LinuxChildOpts opts = { .timeout_ms = 60000, .merge_stderr = false, .drain_to_eof = false };
        int code = 127;
        size_t n = gui2_linux_run_child(argv, &opts, (char *)buf, cap, &code);
        bool is_png = (code == 0 && n >= 24u && buf[0] == 0x89u && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G');
        bool wrote = is_png && gui2_linux_write_private_bytes(png_path, buf, n);
        free(buf);
        if (wrote) return SOCR_OK;
        if (n == 0 && (code == 0 || code == 1)) return SOCR_CANCEL;
        snprintf(err, err_sz, "Screen capture failed (flameshot)");
        return SOCR_ERR;
    }
    char *a_spec[]  = { (char *)"spectacle", (char *)"-b", (char *)"-n", (char *)"-r", (char *)"-o", (char *)png_path, NULL };
    char *a_gnome[] = { (char *)"gnome-screenshot", (char *)"-a", (char *)"-f", (char *)png_path, NULL };
    char *a_maim[]  = { (char *)"maim", (char *)"-s", (char *)png_path, NULL };
    char *a_scrot[] = { (char *)"scrot", (char *)"-s", (char *)png_path, NULL };
    char *a_xfce[]  = { (char *)"xfce4-screenshooter", (char *)"-r", (char *)"-s", (char *)png_path, NULL };
    char *a_imp[]   = { (char *)"import", (char *)png_path, NULL };
    switch (t) {
        case SOCR_TOOL_SPECTACLE: return socr_run_file_tool(a_spec, png_path, err, err_sz);
        case SOCR_TOOL_GNOME:     return socr_run_file_tool(a_gnome, png_path, err, err_sz);
        case SOCR_TOOL_MAIM:      return socr_run_file_tool(a_maim, png_path, err, err_sz);
        case SOCR_TOOL_SCROT:     return socr_run_file_tool(a_scrot, png_path, err, err_sz);
        case SOCR_TOOL_XFCE:      return socr_run_file_tool(a_xfce, png_path, err, err_sz);
        case SOCR_TOOL_IMPORT:    return socr_run_file_tool(a_imp, png_path, err, err_sz);
        default: break;
    }
    return SOCR_ERR;
}

static SocrCapStatus socr_capture_region_for(const char *png_path, const char *label, char *err, size_t err_sz) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *st = getenv("XDG_SESSION_TYPE");
    const char *x11 = getenv("DISPLAY");
    const char *de = getenv("XDG_CURRENT_DESKTOP");
    bool is_wl = (wl && wl[0]) || (st && strcmp(st, "wayland") == 0);
    bool is_x11 = !is_wl && x11 && x11[0];
    if (!is_wl && !is_x11) {
        snprintf(err, err_sz, "%s needs an active Wayland or X11 display", label[0] == 's' ? "Screen capture" : label);
        return SOCR_ERR;
    }
    bool is_kde = de && strcasestr(de, "KDE") != NULL;
    bool is_gnome = de && (strcasestr(de, "GNOME") != NULL || strcasestr(de, "Unity") != NULL ||
                           strcasestr(de, "Pantheon") != NULL || strcasestr(de, "Budgie") != NULL);

    static const SocrTool kWlKde[]   = { SOCR_TOOL_SPECTACLE, SOCR_TOOL_FLAMESHOT, SOCR_TOOL_GRIM, SOCR_TOOL_GNOME };
    static const SocrTool kWlGnome[] = { SOCR_TOOL_GNOME, SOCR_TOOL_FLAMESHOT, SOCR_TOOL_SPECTACLE, SOCR_TOOL_GRIM };
    static const SocrTool kWlOther[] = { SOCR_TOOL_GRIM, SOCR_TOOL_SPECTACLE, SOCR_TOOL_GNOME, SOCR_TOOL_FLAMESHOT };
    static const SocrTool kX11[]     = { SOCR_TOOL_MAIM, SOCR_TOOL_SCROT, SOCR_TOOL_FLAMESHOT, SOCR_TOOL_SPECTACLE,
                                         SOCR_TOOL_GNOME, SOCR_TOOL_XFCE, SOCR_TOOL_IMPORT };
    const SocrTool *order = is_x11 ? kX11 : (is_kde ? kWlKde : (is_gnome ? kWlGnome : kWlOther));
    size_t count = is_x11 ? (sizeof(kX11) / sizeof(kX11[0])) : 4u;

    bool tried = false;
    for (size_t i = 0; i < count; i++) {
        if (!socr_tool_available(order[i])) continue;
        tried = true;
        SocrCapStatus rc = socr_run_tool(order[i], png_path, err, err_sz);
        if (rc != SOCR_ERR) return rc;
    }
    if (!tried) {
        if (is_x11) snprintf(err, err_sz, "Install maim, scrot, or flameshot for %s", label);
        else if (is_kde) snprintf(err, err_sz, "Install spectacle or flameshot for %s", label);
        else if (is_gnome) snprintf(err, err_sz, "Install gnome-screenshot or flameshot for %s", label);
        else snprintf(err, err_sz, "Install grim and slurp (or spectacle/gnome-screenshot) for %s", label);
    }
    return SOCR_ERR;
}

#include "os_linux_ocr.h"

static void *screen_ocr_thread(void *arg) {
    uint64_t host = (uint64_t)(uintptr_t)arg;
    if (!os_lin_has_cmd("tesseract")) {
        socr_finish(host, "ERROR\t", "Install tesseract to use Screen OCR");
        return NULL;
    }

    char tmp_dir[256] = "/tmp/switchblade-socr-XXXXXX";
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && rt[0] == '/' && access(rt, W_OK | X_OK) == 0) {
        int tw = snprintf(tmp_dir, sizeof(tmp_dir), "%s/switchblade-socr-XXXXXX", rt);
        if (tw <= 0 || (size_t)tw >= sizeof(tmp_dir)) snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/switchblade-socr-XXXXXX");
    }
    if (mkdtemp(tmp_dir) == NULL) {
        socr_finish(host, "ERROR\t", "Could not create temporary directory for Screen OCR");
        return NULL;
    }
    (void)chmod(tmp_dir, 0700);
    char png_path[320];
    snprintf(png_path, sizeof(png_path), "%s/crop.png", tmp_dir);

    char err[256] = { 0 };
    SocrCapStatus cap_rc = socr_capture_region_for(png_path, "Screen OCR", err, sizeof(err));
    if (cap_rc != SOCR_OK) {
        unlink(png_path);
        rmdir(tmp_dir);
        if (cap_rc == SOCR_CANCEL) socr_finish(host, "CANCEL\n", NULL);
        else socr_finish(host, "ERROR\t", err[0] ? err : "Screen capture failed");
        return NULL;
    }

    char lang_spec[OS_LIN_OCR_SPEC_CAP] = { 0 };
    bool have_langs = os_lin_ocr_detect_langs(lang_spec, sizeof(lang_spec));
    char raw[30000] = { 0 };
    char *tess_argv[6] = { (char *)"tesseract", png_path, (char *)"stdout", NULL, NULL, NULL };
    if (have_langs) { tess_argv[3] = (char *)"-l"; tess_argv[4] = lang_spec; }
    Gui2LinuxChildOpts tess_opts = { .timeout_ms = 10000, .merge_stderr = false, .drain_to_eof = true };
    int tess_code = 127;
    size_t n = gui2_linux_run_child(tess_argv, &tess_opts, raw, sizeof(raw), &tess_code);
    unlink(png_path);
    rmdir(tmp_dir);
    if (tess_code != 0) {
        socr_finish(host, "ERROR\t", "Tesseract failed; check that OCR language data is installed");
        return NULL;
    }

    while (n > 0 && (raw[n - 1] == '\n' || raw[n - 1] == '\r' || raw[n - 1] == ' ')) raw[--n] = 0;
    if (n == 0) socr_finish(host, "EMPTY\n", NULL);
    else socr_finish(host, "OK\t", raw);
    return NULL;
}

uint64_t switchblade_mac_screen_ocr(uint64_t host) {
    pthread_t th;
    if (pthread_create(&th, NULL, screen_ocr_thread, (void *)(uintptr_t)host) != 0) return 0;
    pthread_detach(th);
    return 1;
}

uint64_t switchblade_mac_screen_ocr_read(uint64_t host, uint8_t *b, uint64_t c) {
    (void)host;
    if (!b || c == 0) return 0;
    pthread_mutex_lock(&g_socr_mu);
    size_t n = gui2_linux_utf8_floor((const uint8_t *)g_socr_buf, g_socr_len, (size_t)c);
    if (n > 0) memcpy(b, g_socr_buf, n);
    g_socr_len = 0;
    pthread_mutex_unlock(&g_socr_mu);
    return (uint64_t)n;
}

#include "os_linux_capture.h"

uint64_t switchblade_mac_screen_capture(uint64_t host, uint64_t mode, const uint8_t *dir, uint64_t dir_len) {
    return scap_start(host, mode, dir, dir_len);
}

uint64_t switchblade_mac_screen_capture_read(uint64_t host, uint8_t *b, uint64_t c) {
    (void)host;
    return scap_read(b, c);
}

uint64_t switchblade_mac_translate_available(void) {
    return 0u;
}

uint64_t switchblade_mac_translate_request(
    uint64_t host, uint64_t seq,
    const uint8_t *src, uint64_t src_len,
    const uint8_t *dst, uint64_t dst_len,
    const uint8_t *text, uint64_t text_len) {
    (void)host; (void)seq; (void)src; (void)src_len;
    (void)dst; (void)dst_len; (void)text; (void)text_len;
    return 0u;
}

uint64_t switchblade_mac_translate_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return 0u;
}

// ============================================================================
// Local POSIX Unix Control Socket (ctl_start / take / reply / stop / call)
// ============================================================================
static pthread_mutex_t g_ctl_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int     g_ctl_listen = -1;
static char            g_ctl_path[512];
static _Atomic bool    g_ctl_stop_flag = false;
static uint64_t        g_ctl_host = 0;
static int             g_ctl_req_fds[16] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
static uint64_t        g_ctl_req_ids[16];
static char           *g_ctl_req_body[16];
static int             g_ctl_q_head = 0, g_ctl_q_tail = 0;
static uint64_t        g_ctl_next_id = 1;

static bool linux_ctl_write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        off += (size_t)w;
    }
    return true;
}

static ptrdiff_t linux_ctl_recv_cb(void *ctx, char *buf, size_t len) {
    ssize_t r = recv(*(const int *)ctx, buf, len, 0);
    if (r < 0) return errno == EINTR ? -2 : -1;
    return (ptrdiff_t)r;
}

static bool linux_ctl_peer_uid_ok(int fd) {
    struct ucred cred;
    socklen_t len = (socklen_t)sizeof(cred);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
           len == (socklen_t)sizeof(cred) &&
           cred.uid == geteuid();
}

uint64_t switchblade_mac_ctl_stop(uint64_t h);

static void *ctl_accept_thread(void *arg) {
    (void)arg;
    while (!atomic_load(&g_ctl_stop_flag)) {
        int lfd = atomic_load(&g_ctl_listen);
        if (lfd < 0) break;
        int cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (!linux_ctl_peer_uid_ok(cfd)) {
            close(cfd);
            continue;
        }
        struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
        (void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        size_t n = 0;
        SbCtlReadStatus rstat = SB_CTL_READ_EOF_OR_ERR;
        char *buf = sb_ctl_read_line_alloc(linux_ctl_recv_cb, &cfd, SB_CTL_MAX_REQ, &n, &rstat);
        if (!buf) {
            if (rstat == SB_CTL_READ_TOO_LARGE) {
                (void)linux_ctl_write_all(cfd, SB_CTL_ERR_REQ_TOO_LARGE_NL, sizeof(SB_CTL_ERR_REQ_TOO_LARGE_NL) - 1u);
                (void)shutdown(cfd, SHUT_WR);
            }
            close(cfd);
            continue;
        }
        pthread_mutex_lock(&g_ctl_mu);
        int next = (g_ctl_q_tail + 1) % 16;
        if (!atomic_load(&g_ctl_stop_flag) && next != g_ctl_q_head) {
            uint64_t id = g_ctl_next_id++;
            if (g_ctl_req_fds[g_ctl_q_tail] >= 0) {
                close(g_ctl_req_fds[g_ctl_q_tail]);
                g_ctl_req_fds[g_ctl_q_tail] = -1;
            }
            if (g_ctl_req_body[g_ctl_q_tail]) {
                free(g_ctl_req_body[g_ctl_q_tail]);
                g_ctl_req_body[g_ctl_q_tail] = NULL;
            }
            g_ctl_req_fds[g_ctl_q_tail] = cfd;
            g_ctl_req_ids[g_ctl_q_tail] = id;
            g_ctl_req_body[g_ctl_q_tail] = buf;
            g_ctl_q_tail = next;
            uint64_t host = g_ctl_host;
            pthread_mutex_unlock(&g_ctl_mu);
            gui2_linux_shell_post_menu(host, GUI2_MENU_CONTROL_REQ, 0);
        } else {
            pthread_mutex_unlock(&g_ctl_mu);
            free(buf);
            close(cfd);
        }
    }
    return NULL;
}

uint64_t switchblade_mac_ctl_start(uint64_t h, const uint8_t *p, uint64_t pl) {
    if (!p || pl == 0 || pl >= sizeof(g_ctl_path)) return 0;
    if (atomic_load(&g_ctl_listen) >= 0) (void)switchblade_mac_ctl_stop(h);
    char path[sizeof(g_ctl_path)];
    os_lin_cstr_from_slice(path, sizeof(path), p, pl);
    struct sockaddr_un addr; memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) return 0;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    (void)os_lin_mkdir_parent_0700(path);
    // Probe any existing socket with a non-blocking connect() so a live instance is never stolen;
    // only unlink stale socket files (ECONNREFUSED / ENOENT).
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) return 0;
        int pfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (pfd < 0) return 0;
        int cr = connect(pfd, (struct sockaddr *)&addr, sizeof(addr));
        int cerr = errno;
        close(pfd);
        if (cr == 0 || (cerr != ECONNREFUSED && cerr != ENOENT)) return 0;
        if (unlink(path) != 0 && errno != ENOENT) return 0;
    } else if (errno != ENOENT) {
        return 0;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    (void)fchmod(fd, 0600);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { close(fd); return 0; }
    (void)chmod(path, 0600);
    if (listen(fd, 8) != 0) { close(fd); unlink(path); return 0; }
    pthread_mutex_lock(&g_ctl_mu);
    snprintf(g_ctl_path, sizeof(g_ctl_path), "%s", path);
    for (int i = 0; i < 16; i++) {
        if (g_ctl_req_fds[i] >= 0) { close(g_ctl_req_fds[i]); g_ctl_req_fds[i] = -1; }
        if (g_ctl_req_body[i]) { free(g_ctl_req_body[i]); g_ctl_req_body[i] = NULL; }
        g_ctl_req_ids[i] = 0;
    }
    g_ctl_q_head = 0;
    g_ctl_q_tail = 0;
    g_ctl_host = h;
    atomic_store(&g_ctl_stop_flag, false);
    atomic_store(&g_ctl_listen, fd);
    pthread_mutex_unlock(&g_ctl_mu);
    pthread_t th;
    if (pthread_create(&th, NULL, ctl_accept_thread, NULL) != 0) {
        (void)switchblade_mac_ctl_stop(h);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

uint64_t switchblade_mac_ctl_take(uint64_t h, uint8_t *b, uint64_t c) {
    (void)h;
    if (!b || c == 0) return 0;
    pthread_mutex_lock(&g_ctl_mu);
    if (g_ctl_q_head == g_ctl_q_tail) { pthread_mutex_unlock(&g_ctl_mu); return 0; }
    int slot = g_ctl_q_head;
    uint64_t id = g_ctl_req_ids[slot];
    char *body = g_ctl_req_body[slot];
    size_t blen = body ? strlen(body) : 0u;
    char hbuf[32];
    int hdr = snprintf(hbuf, sizeof(hbuf), "%llu\t", (unsigned long long)id);
    if (hdr <= 0) { pthread_mutex_unlock(&g_ctl_mu); return 0; }
    uint64_t out_len = (uint64_t)hdr + (uint64_t)blen;
    if (out_len + 1u > c) {
        pthread_mutex_unlock(&g_ctl_mu);
        return out_len + 1u;
    }
    g_ctl_req_body[slot] = NULL;
    g_ctl_q_head = (slot + 1) % 16;
    memcpy(b, hbuf, (size_t)hdr);
    if (blen > 0u) memcpy(b + hdr, body, blen);
    b[out_len] = '\0';
    pthread_mutex_unlock(&g_ctl_mu);
    free(body);
    return out_len;
}

uint64_t switchblade_mac_ctl_reply(uint64_t h, uint64_t id, const uint8_t *r, uint64_t rl) {
    (void)h;
    pthread_mutex_lock(&g_ctl_mu);
    int fd = -1;
    for (int i = 0; i < 16; i++) {
        if (g_ctl_req_ids[i] == id && g_ctl_req_fds[i] >= 0) {
            fd = g_ctl_req_fds[i];
            g_ctl_req_fds[i] = -1;
            break;
        }
    }
    pthread_mutex_unlock(&g_ctl_mu);
    if (fd < 0) return 0;
    if (rl > SB_CTL_MAX_RESP) {
        r = (const uint8_t *)SB_CTL_ERR_RESP_TOO_LARGE;
        rl = sizeof(SB_CTL_ERR_RESP_TOO_LARGE) - 1u;
    }
    if (r && rl > 0) (void)linux_ctl_write_all(fd, (const char *)r, (size_t)rl);
    (void)linux_ctl_write_all(fd, "\n", 1);
    close(fd);
    return 1;
}

uint64_t switchblade_mac_ctl_stop(uint64_t h) {
    (void)h;
    atomic_store(&g_ctl_stop_flag, true);
    int lfd = atomic_exchange(&g_ctl_listen, -1);
    if (lfd >= 0) {
        (void)shutdown(lfd, SHUT_RDWR);
        close(lfd);
    }
    pthread_mutex_lock(&g_ctl_mu);
    if (g_ctl_path[0]) {
        unlink(g_ctl_path);
        g_ctl_path[0] = '\0';
    }
    for (int i = 0; i < 16; i++) {
        if (g_ctl_req_fds[i] >= 0) { close(g_ctl_req_fds[i]); g_ctl_req_fds[i] = -1; }
        if (g_ctl_req_body[i]) { free(g_ctl_req_body[i]); g_ctl_req_body[i] = NULL; }
        g_ctl_req_ids[i] = 0;
    }
    g_ctl_q_head = 0;
    g_ctl_q_tail = 0;
    pthread_mutex_unlock(&g_ctl_mu);
    return 1;
}

uint64_t switchblade_mac_ctl_call(const uint8_t *p, uint64_t pl, const uint8_t *r, uint64_t rl, uint8_t *o, uint64_t oc) {
    if (!p || pl == 0 || !r || !o || oc == 0) return 0;
    char path[512]; os_lin_cstr_from_slice(path, sizeof(path), p, pl);
    struct sockaddr_un addr; memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) return 0;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { close(fd); return 0; }
    if (rl > SB_CTL_MAX_REQ) {
        close(fd);
        return sb_ctl_copy_err(o, oc, SB_CTL_ERR_REQ_TOO_LARGE, sizeof(SB_CTL_ERR_REQ_TOO_LARGE) - 1u);
    }
    if (!linux_ctl_write_all(fd, (const char *)r, (size_t)rl) || !linux_ctl_write_all(fd, "\n", 1)) {
        close(fd);
        return 0;
    }
    SbCtlReadStatus rstat = SB_CTL_READ_EOF_OR_ERR;
    size_t total = sb_ctl_read_line_into(linux_ctl_recv_cb, &fd, (char *)o, (size_t)oc, &rstat);
    close(fd);
    if (rstat == SB_CTL_READ_TOO_LARGE) {
        return sb_ctl_copy_err(o, oc, SB_CTL_ERR_RESP_TOO_LARGE, sizeof(SB_CTL_ERR_RESP_TOO_LARGE) - 1u);
    }
    return (uint64_t)total;
}

// ============================================================================
// Linux Clipboard Image OCR (tesseract via gui2_linux_run_child, 256-record FIFO)
// ============================================================================
#define LINUX_OCR_CAP 256
static char        *g_ocr_items[LINUX_OCR_CAP];
static OsLinStrRing g_ocr_ring = {
    .mu = PTHREAD_MUTEX_INITIALIZER, .items = g_ocr_items, .cap = LINUX_OCR_CAP,
};

static void linux_ocr_push(const char *path, const char *text) {
    size_t pl = strlen(path), tl = strlen(text);
    char *rec = (char *)malloc(pl + tl + 2);
    if (!rec) return;
    for (size_t i = 0; i < pl; i++) {
        char c = path[i];
        rec[i] = (c == '\t' || c == '\n' || c == '\r') ? ' ' : c;
    }
    rec[pl] = '\t';
    memcpy(rec + pl + 1, text, tl + 1);
    os_lin_ring_push(&g_ocr_ring, rec, true);
}

typedef struct { uint64_t host; char path[1024]; } LinuxOcrJob;

static void *linux_ocr_thread(void *arg) {
    LinuxOcrJob *j = (LinuxOcrJob *)arg;
    char text[4096] = {0};
    if (os_lin_has_cmd("tesseract") && access(j->path, R_OK) == 0) {
        char lang_spec[OS_LIN_OCR_SPEC_CAP] = { 0 };
        bool have_langs = os_lin_ocr_detect_langs(lang_spec, sizeof(lang_spec));
        char *argv[8] = { (char *)"tesseract", j->path, (char *)"stdout", NULL, NULL, NULL, NULL, NULL };
        int ac = 3;
        if (have_langs) { argv[ac++] = (char *)"-l"; argv[ac++] = lang_spec; }
        argv[ac++] = (char *)"--psm";
        argv[ac++] = (char *)"6";
        Gui2LinuxChildOpts opts = { .timeout_ms = 10000, .merge_stderr = false, .drain_to_eof = true };
        int code = 127;
        if (gui2_linux_run_child(argv, &opts, text, sizeof(text), &code) > 0 && code == 0) {
            os_lin_trim_clean(text);
        } else {
            text[0] = 0;
        }
    }
    linux_ocr_push(j->path, text);
    gui2_linux_shell_post_menu(j->host, GUI2_MENU_CLIP_OCR_READY, 0);
    free(j);
    return NULL;
}

uint64_t switchblade_mac_ocr_image(uint64_t host, const uint8_t *p, uint64_t pl) {
    if (!host || !p || pl == 0 || pl >= 1024) return 0;
    LinuxOcrJob *j = (LinuxOcrJob *)calloc(1, sizeof(LinuxOcrJob));
    if (!j) return 0;
    j->host = host;
    os_lin_cstr_from_slice(j->path, sizeof(j->path), p, pl);
    pthread_t th;
    if (pthread_create(&th, NULL, linux_ocr_thread, j) != 0) { free(j); return 0; }
    pthread_detach(th);
    return 1;
}

uint64_t switchblade_mac_ocr_worker(const uint8_t *p, uint64_t pl, uint64_t nl) {
    (void)p; (void)pl; (void)nl;
    return 1;
}

uint64_t switchblade_mac_ocr_drain(uint64_t host, uint8_t *b, uint64_t c) {
    (void)host;
    return os_lin_ring_drain(&g_ocr_ring, b, c, false);
}
