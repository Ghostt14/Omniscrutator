// Linux AI Commands target pinning and verified paste-back (#1595).
// Included at the bottom of os_linux_clip.c after os_linux_selection.h so it reuses
// g_sel, os_lin_sel_is_password_manager, linux_write_clipboard_text, and os_linux_paste.h
// while keeping os_linux_clip.c and os_linux.c under the 800-line cap.
#pragma once

typedef struct {
    bool              valid;
    uint64_t          host;
    uint64_t          sel_seq;
    uint64_t          gen;
    OsLinActiveTarget target;
} OsLinAiPin;

static pthread_mutex_t g_ai_pin_mu = PTHREAD_MUTEX_INITIALIZER;
static OsLinAiPin      g_ai_pin    = { 0 };

static void os_lin_ai_normalize_target(OsLinActiveTarget *t) {
    if (!t) return;
    os_lin_trim_clean(t->app_id);
    os_lin_trim_clean(t->app_name);
    if (!t->app_id[0] && t->app_name[0]) {
        snprintf(t->app_id, sizeof(t->app_id), "%s", t->app_name);
    }
    if (!t->app_name[0] && t->app_id[0]) {
        snprintf(t->app_name, sizeof(t->app_name), "%s", t->app_id);
    }
}

static bool os_lin_ai_app_eq(const char *a, const char *b) {
    if (!a || !b || !a[0] || !b[0]) return false;
    size_t la = os_lin_strip_desktop_suffix(a);
    size_t lb = os_lin_strip_desktop_suffix(b);
    return la > 0u && la == lb && strncasecmp(a, b, la) == 0;
}

static bool os_lin_ai_target_usable(const OsLinActiveTarget *t) {
    if (!t || (!t->app_id[0] && !t->app_name[0])) return false;
    if (os_lin_target_is_self(t)) return false;
    if (os_lin_sel_is_password_manager(t->app_id) ||
        os_lin_sel_is_password_manager(t->app_name)) {
        return false;
    }
    return true;
}

static bool os_lin_ai_target_matches(const OsLinActiveTarget *pin,
                                     const OsLinActiveTarget *raw_cur) {
    if (!pin || !raw_cur) return false;
    OsLinActiveTarget cur = *raw_cur;
    os_lin_ai_normalize_target(&cur);
    if (!os_lin_ai_target_usable(pin) || !os_lin_ai_target_usable(&cur)) return false;
    if (!os_lin_ai_app_eq(pin->app_id, cur.app_id)) return false;
    if (pin->app_name[0] && cur.app_name[0] &&
        !os_lin_ai_app_eq(pin->app_name, cur.app_name)) {
        return false;
    }
    if (pin->pid > 0u && cur.pid > 0u && pin->pid != cur.pid) return false;
    if (pin->window_id != 0u && cur.window_id != 0u && pin->window_id != cur.window_id) {
        return false;
    }
    return true;
}

static bool os_lin_ai_pin_verify(const OsLinActiveTarget *pin,
                                 const OsLinActiveTarget *cur,
                                 uint64_t gen, uint64_t sel_seq) {
    pthread_mutex_lock(&g_ai_pin_mu);
    bool same_gen = (g_ai_pin.gen == gen);
    pthread_mutex_unlock(&g_ai_pin_mu);
    if (!same_gen) return false;

    pthread_mutex_lock(&g_sel_mu);
    bool same_sel = (g_sel.seq == sel_seq);
    pthread_mutex_unlock(&g_sel_mu);
    if (!same_sel) return false;

    return os_lin_ai_target_matches(pin, cur);
}

static void os_lin_ai_clear_pin_locked(void) {
    g_ai_pin.valid = false;
    g_ai_pin.host = 0uLL;
    g_ai_pin.sel_seq = 0uLL;
    memset(&g_ai_pin.target, 0, sizeof(g_ai_pin.target));
}

// Pin the focused non-self, non-password-manager application for a pending AI paste run.
// When Switchblade itself is focused (command started from the open panel), reuse the
// pre-summon selection-capture target for the same host if one completed cleanly.
// Returns 0 (fail closed) whenever no verifiable target is available.
uint64_t switchblade_mac_ai_pin_target(uint64_t host) {
    pthread_mutex_lock(&g_ai_pin_mu);
    os_lin_ai_clear_pin_locked();
    g_ai_pin.gen++;
    pthread_mutex_unlock(&g_ai_pin_mu);

    if (host == 0uLL || gui2_linux_shell_is_headless(host)) return 0uLL;

    pthread_mutex_lock(&g_sel_mu);
    uint64_t sel_host = g_sel.host;
    uint64_t sel_seq = g_sel.seq;
    uint8_t sel_status = g_sel.status;
    OsLinActiveTarget sel_target = { 0 };
    snprintf(sel_target.app_id, sizeof(sel_target.app_id), "%s", g_sel.app_id);
    snprintf(sel_target.app_name, sizeof(sel_target.app_name), "%s", g_sel.app_name);
    sel_target.pid = g_sel.pid;
    sel_target.window_id = g_sel.window_id;
    pthread_mutex_unlock(&g_sel_mu);

    OsLinActiveTarget cand = { 0 };
    if (!os_lin_active_target(&cand)) return 0uLL;
    os_lin_ai_normalize_target(&cand);

    if (os_lin_target_is_self(&cand)) {
        if (sel_host != host ||
            (sel_status != OS_LIN_AX_READY && sel_status != OS_LIN_AX_EMPTY)) {
            return 0uLL;
        }
        cand = sel_target;
        os_lin_ai_normalize_target(&cand);
    }
    if (!os_lin_ai_target_usable(&cand)) return 0uLL;

    pthread_mutex_lock(&g_ai_pin_mu);
    g_ai_pin.valid = true;
    g_ai_pin.host = host;
    g_ai_pin.sel_seq = sel_seq;
    g_ai_pin.target = cand;
    g_ai_pin.gen++;
    pthread_mutex_unlock(&g_ai_pin_mu);
    return 1uLL;
}

// Consume the pinned target for `host` and paste `text` only if the same target is still
// focused both before scheduling and on the worker right before sending the keystroke.
// Returns 0 without touching the clipboard when the pin is missing/mismatched, a newer
// selection capture occurred, or focus already moved to a different non-self app.
uint64_t switchblade_mac_ai_paste_back(uint64_t host, const uint8_t *text, uint64_t text_len) {
    if (host == 0uLL) return 0uLL;

    pthread_mutex_lock(&g_ai_pin_mu);
    if (!g_ai_pin.valid || g_ai_pin.host != host) {
        pthread_mutex_unlock(&g_ai_pin_mu);
        return 0uLL;
    }
    OsLinAiPin pin = g_ai_pin;
    os_lin_ai_clear_pin_locked();
    pthread_mutex_unlock(&g_ai_pin_mu);

    if (!text || text_len == 0uLL || gui2_linux_shell_is_headless(host)) return 0uLL;

    pthread_mutex_lock(&g_sel_mu);
    bool same_sel = (g_sel.seq == pin.sel_seq);
    pthread_mutex_unlock(&g_sel_mu);
    if (!same_sel) return 0uLL;

    PasteTool tool = pick_paste_tool();
    if (tool == PASTE_TOOL_NONE) return 0uLL;

    const char *wl = getenv("WAYLAND_DISPLAY");
    bool is_cosmic = (wl && wl[0] && os_lin_is_cosmic_desktop());
    OsLinActiveTarget cur = { 0 };
    if (os_lin_active_target(&cur)) {
        os_lin_ai_normalize_target(&cur);
        // If Switchblade itself is still focused while hiding, let the worker's focus
        // wait settle onto the returning app and verify the pin before dispatching.
        if (!os_lin_target_is_self(&cur) && !os_lin_ai_target_matches(&pin.target, &cur)) {
            return 0uLL;
        }
    } else if (!is_cosmic) {
        // On COSMIC no toplevel reports activated while the panel is closing; the worker
        // waits on a single Wayland connection and fails closed if the target does not match.
        return 0uLL;
    }

    pid_t writer_pid = -1;
    if (!linux_write_clipboard_text(text, text_len, &writer_pid)) return 0uLL;
    return spawn_delayed_pinned_paste(host, tool, writer_pid, text, (size_t)text_len,
                                      &pin.target, os_lin_ai_pin_verify,
                                      pin.gen, pin.sel_seq);
}
