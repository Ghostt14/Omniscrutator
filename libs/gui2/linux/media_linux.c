// Linux media transport and Now Playing (libs/gui2/linux/media_linux.c): playerctl first, then
// MPRIS2 players on the session bus through busctl, preferring Playing > Paused (with title) >
// Paused > Stopped with a deterministic bus-name tie-break. Every read runs on its own detached
// thread with bounded deadlines, waitpid reaping, SIGKILL cleanup on timeout, and zero shell usage.
// Results land as one NOW row, last-wins, then post GUI2_MENU_MEDIA_READY.
#define _GNU_SOURCE
#include "media_linux_art.h"

#define MEDIA_TSV_CAP     4096u
#define MEDIA_TIMEOUT_MS  250
#define MEDIA_FIELD_MAX   192u
#define MEDIA_NAME_MAX    256u
#define MEDIA_META_MAX    16384u
#define MEDIA_LIST_MAX    65536u
#define MEDIA_MAX_PLAYERS 16u
#define MEDIA_SEP         ((char)0x1f)
#define MEDIA_BUS_PREFIX  "org.mpris.MediaPlayer2."
#define MEDIA_CMD_QUEUED  2u

static pthread_mutex_t g_media_mu = PTHREAD_MUTEX_INITIALIZER;
static char            g_media_tsv[MEDIA_TSV_CAP];
static size_t          g_media_len = 0;
static uint64_t        g_media_seq = 0;
// Bus name of the latest stored snapshot, promoted to g_media_active_bus once the UI reads it
// so visible transport commands target the player actually shown by the Now Playing widget.
static char            g_media_pending_bus[MEDIA_NAME_MAX];
static char            g_media_active_bus[MEDIA_NAME_MAX];
static char            g_media_art_dir[MEDIA_ART_PATH_MAX];

// Run argv with stdout captured and stderr dropped, killing and reaping the child on timeout_ms.
static size_t media_capture(char *const argv[], char *out, size_t cap, int timeout_ms) {
    if (!argv || !argv[0] || !out || cap < 2u) return 0;
    Gui2LinuxChildOpts opts = { .timeout_ms = timeout_ms, .merge_stderr = false, .drain_to_eof = false };
    int code = -1;
    size_t got = gui2_linux_run_child(argv, &opts, out, cap, &code);
    if (code == 124) {
        out[0] = '\0';
        return 0;
    }
    return got;
}

// Returns the child's exit code (0 = ok, 124 = timed out after kill/reap), or -1 on invalid argv.
static int media_run_cmd(char *const argv[]) {
    if (!argv || !argv[0]) return -1;
    Gui2LinuxChildOpts opts = { .timeout_ms = MEDIA_TIMEOUT_MS, .merge_stderr = false, .drain_to_eof = false };
    char sink[16];
    int code = -1;
    (void)gui2_linux_run_child(argv, &opts, sink, sizeof(sink), &code);
    return code;
}

static void media_trim(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1u] == '\n' || s[n - 1u] == '\r' || s[n - 1u] == ' ' || s[n - 1u] == '\t')) {
        s[--n] = 0;
    }
    size_t start = 0;
    while (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r') start++;
    if (start > 0) memmove(s, s + start, n - start + 1u);
}

#include "media_linux_rate.h"

// Byte length of a valid non-NUL UTF-8 scalar starting at s (with rem bytes left), or 0.
static size_t media_utf8_seq_len(const uint8_t *s, size_t rem) {
    uint8_t b0 = s[0];
    if (b0 == 0u) return 0u;
    if (b0 < 0x80u) return 1u;
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (rem < 2u || (s[1] & 0xC0u) != 0x80u) return 0u;
        return 2u;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (rem < 3u || (s[1] & 0xC0u) != 0x80u || (s[2] & 0xC0u) != 0x80u) return 0u;
        if (b0 == 0xE0u && s[1] < 0xA0u) return 0u;
        if (b0 == 0xEDu && s[1] >= 0xA0u) return 0u;
        return 3u;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (rem < 4u || (s[1] & 0xC0u) != 0x80u ||
            (s[2] & 0xC0u) != 0x80u || (s[3] & 0xC0u) != 0x80u) return 0u;
        if (b0 == 0xF0u && s[1] < 0x90u) return 0u;
        if (b0 == 0xF4u && s[1] >= 0x90u) return 0u;
        return 4u;
    }
    return 0u;
}

// Drop invalid or truncated UTF-8 bytes in place and return the resulting length.
static size_t media_clean_utf8(char *s, size_t len) {
    size_t r = 0u, w = 0u;
    while (r < len) {
        size_t slen = media_utf8_seq_len((const uint8_t *)(s + r), len - r);
        if (slen == 0u) {
            r++;
            continue;
        }
        if (w != r) memmove(s + w, s + r, slen);
        r += slen;
        w += slen;
    }
    s[w] = '\0';
    return w;
}

static void media_sanitize(char *s) {
    size_t len = 0u;
    for (char *q = s; *q; q++, len++) {
        unsigned char c = (unsigned char)*q;
        if (c < 0x20u || c == 0x7fu) *q = ' ';
    }
    (void)media_clean_utf8(s, len);
}

static size_t media_split_sep(char *s, char **fields, size_t max) {
    size_t n = 0;
    char *p = s;
    while (n < max) {
        fields[n++] = p;
        char *sep = strchr(p, MEDIA_SEP);
        if (!sep) break;
        *sep = 0;
        p = sep + 1;
    }
    return n;
}

static void media_status(const char *raw, char *out, size_t cap) {
    if (!raw) raw = "";
    if (strcasecmp(raw, "playing") == 0 || strcasecmp(raw, "fast forwarding") == 0 || strcasecmp(raw, "rewinding") == 0) {
        snprintf(out, cap, "%s", "playing");
    } else if (strcasecmp(raw, "paused") == 0) {
        snprintf(out, cap, "%s", "paused");
    } else {
        snprintf(out, cap, "%s", "stopped");
    }
}

// Higher rank wins: playing+title (4) > playing (3) > paused+title (2) > paused (1) > stopped (0).
static int media_player_rank(const char *status, bool has_title) {
    if (strcmp(status, "playing") == 0) return has_title ? 4 : 3;
    if (strcmp(status, "paused") == 0) return has_title ? 2 : 1;
    return 0;
}

static void media_emit(char *out, size_t cap, const char *status, const char *app, const char *bundle,
                       const char *title, const char *artist, const char *album,
                       int64_t pos_ms, int64_t dur_ms, const char *art_path, int64_t rate_x1000) {
    char a[MEDIA_FIELD_MAX], b[MEDIA_FIELD_MAX], t[MEDIA_FIELD_MAX], ar[MEDIA_FIELD_MAX], al[MEDIA_FIELD_MAX];
    snprintf(a, sizeof(a), "%s", app ? app : "");
    snprintf(b, sizeof(b), "%s", bundle ? bundle : "");
    snprintf(t, sizeof(t), "%s", title ? title : "");
    snprintf(ar, sizeof(ar), "%s", artist ? artist : "");
    snprintf(al, sizeof(al), "%s", album ? album : "");
    media_sanitize(a);
    media_sanitize(b);
    media_sanitize(t);
    media_sanitize(ar);
    media_sanitize(al);
    if (pos_ms < 0) pos_ms = 0;
    if (dur_ms < 0) dur_ms = 0;
    if (rate_x1000 <= 0) rate_x1000 = MEDIA_RATE_DEFAULT;
    if (rate_x1000 > MEDIA_RATE_MAX) rate_x1000 = MEDIA_RATE_MAX;
    const char *art = (art_path && art_path[0] && !media_art_has_ctrl(art_path)) ? art_path : "";
    snprintf(out, cap, "NOW\t%s\t%s\t%s\t%s\t%s\t%s\t%lld\t%lld\t%s\t%lld\n",
        status, a, b, t, ar, al, (long long)pos_ms, (long long)dur_ms, art, (long long)rate_x1000);
}

// ============================================================================
// playerctl: one exec across all players, ranked identically to busctl
// ============================================================================
static bool media_playerctl_row(const char *art_dir, char *out, size_t cap,
                                char *bus_out, size_t bus_cap) {
    if (bus_out && bus_cap > 0u) bus_out[0] = '\0';
    if (!gui2_linux_has_cmd("playerctl")) return false;
    char fmt[256];
    snprintf(fmt, sizeof(fmt),
        "{{status}}%c{{playerName}}%c{{playerInstance}}%c{{xesam:title}}%c{{xesam:artist}}%c{{xesam:album}}%c{{position}}%c{{mpris:length}}%c{{mpris:artUrl}}",
        MEDIA_SEP, MEDIA_SEP, MEDIA_SEP, MEDIA_SEP, MEDIA_SEP, MEDIA_SEP, MEDIA_SEP, MEDIA_SEP);
    char *argv[] = {
        (char *)"playerctl", (char *)"--all-players", (char *)"metadata",
        (char *)"--format", fmt, NULL,
    };

    char *buf = (char *)malloc(MEDIA_META_MAX);
    if (!buf) return false;
    if (media_capture(argv, buf, MEDIA_META_MAX, MEDIA_TIMEOUT_MS) == 0) {
        free(buf);
        return false;
    }

    int best_rank = -1;
    char best_status[16] = { 0 };
    char best_app[MEDIA_FIELD_MAX] = { 0 };
    char best_bus[MEDIA_NAME_MAX] = { 0 };
    char best_title[MEDIA_FIELD_MAX] = { 0 };
    char best_artist[MEDIA_FIELD_MAX] = { 0 };
    char best_album[MEDIA_FIELD_MAX] = { 0 };
    char best_art_url[MEDIA_ART_URL_MAX] = { 0 };
    int64_t best_pos_us = 0, best_dur_us = 0;

    char *cur = buf;
    while (*cur) {
        char *line = cur;
        char *nl = strchr(cur, '\n');
        if (nl) { *nl = '\0'; cur = nl + 1; }
        else { cur += strlen(cur); }
        size_t ll = strlen(line);
        while (ll > 0u && line[ll - 1u] == '\r') line[--ll] = '\0';
        if (ll == 0u) continue;

        char *f[9];
        size_t nf = media_split_sep(line, f, 9u);
        if (nf < 8u || f[1][0] == 0) continue;

        char status[16];
        media_status(f[0], status, sizeof(status));
        char bus[MEDIA_NAME_MAX];
        media_playerctl_bus(f[1], f[2], bus, sizeof(bus));

        int rank = media_player_rank(status, f[3][0] != 0);
        if (best_rank < 0 || rank > best_rank || (rank == best_rank && strcmp(bus, best_bus) < 0)) {
            best_rank = rank;
            snprintf(best_status, sizeof(best_status), "%s", status);
            snprintf(best_app, sizeof(best_app), "%s", f[1]);
            snprintf(best_bus, sizeof(best_bus), "%s", bus);
            snprintf(best_title, sizeof(best_title), "%s", f[3]);
            snprintf(best_artist, sizeof(best_artist), "%s", f[4]);
            snprintf(best_album, sizeof(best_album), "%s", f[5]);
            best_pos_us = gui2_parse_i64(f[6], NULL);
            best_dur_us = gui2_parse_i64(f[7], NULL);
            snprintf(best_art_url, sizeof(best_art_url), "%s", (nf >= 9u) ? f[8] : "");
            media_trim(best_art_url);
        }
    }
    free(buf);
    if (best_rank < 0 || best_app[0] == 0 || best_title[0] == 0) return false;

    int64_t rate_x1000 = (strcmp(best_status, "playing") == 0)
        ? media_read_rate_x1000(best_bus) : MEDIA_RATE_DEFAULT;
    char art_path[MEDIA_ART_PATH_MAX] = { 0 };
    media_art_resolve(best_art_url, art_dir, art_path, sizeof(art_path));
    media_emit(out, cap, best_status, best_app, best_bus, best_title, best_artist, best_album,
               best_pos_us / 1000, best_dur_us / 1000, art_path, rate_x1000);
    if (bus_out && bus_cap > 0u && strcmp(best_status, "stopped") != 0) {
        snprintf(bus_out, bus_cap, "%s", best_bus);
    }
    return true;
}

static bool media_playerctl_pick(const char *preferred_bus, char *inst_out, size_t cap) {
    if (!inst_out || cap == 0u) return false;
    inst_out[0] = '\0';
    char fmt[128];
    snprintf(fmt, sizeof(fmt), "{{status}}%c{{playerName}}%c{{playerInstance}}%c{{xesam:title}}",
             MEDIA_SEP, MEDIA_SEP, MEDIA_SEP);
    char *argv[] = {
        (char *)"playerctl", (char *)"--all-players", (char *)"metadata",
        (char *)"--format", fmt, NULL,
    };
    char buf[MEDIA_TSV_CAP];
    if (media_capture(argv, buf, sizeof(buf), MEDIA_TIMEOUT_MS) == 0) return false;

    int best_rank = -1;
    char best_bus[MEDIA_NAME_MAX] = { 0 };
    char best_inst[MEDIA_NAME_MAX] = { 0 };
    char pref_inst[MEDIA_NAME_MAX] = { 0 };
    bool have_pref = false;
    size_t plen = strlen(MEDIA_BUS_PREFIX);
    char *cur = buf;
    while (*cur) {
        char *line = cur;
        char *nl = strchr(cur, '\n');
        if (nl) { *nl = '\0'; cur = nl + 1; }
        else { cur += strlen(cur); }
        size_t ll = strlen(line);
        while (ll > 0u && line[ll - 1u] == '\r') line[--ll] = '\0';
        if (ll == 0u) continue;
        char *f[4];
        if (media_split_sep(line, f, 4u) < 4u || f[1][0] == 0) continue;
        char status[16];
        media_status(f[0], status, sizeof(status));
        char bus[MEDIA_NAME_MAX];
        media_playerctl_bus(f[1], f[2], bus, sizeof(bus));
        const char *inst = (strncmp(bus, MEDIA_BUS_PREFIX, plen) == 0 && bus[plen])
            ? (bus + plen) : f[1];
        int rank = media_player_rank(status, f[3][0] != 0);
        if (preferred_bus && preferred_bus[0] && rank >= 1 && strcmp(bus, preferred_bus) == 0) {
            snprintf(pref_inst, sizeof(pref_inst), "%s", inst);
            have_pref = pref_inst[0] != '\0';
        }
        if (best_rank < 0 || rank > best_rank || (rank == best_rank && strcmp(bus, best_bus) < 0)) {
            best_rank = rank;
            snprintf(best_bus, sizeof(best_bus), "%s", bus);
            snprintf(best_inst, sizeof(best_inst), "%s", inst);
        }
    }
    const char *chosen = have_pref ? pref_inst : (best_rank >= 0 ? best_inst : "");
    if (!chosen[0] || strlen(chosen) >= cap) return false;
    snprintf(inst_out, cap, "%s", chosen);
    return true;
}

// ============================================================================
// busctl: rank MPRIS2 players by PlaybackStatus and title, then read properties
// ============================================================================
static const char *media_skip_spaces(const char *p) {
    while (*p == ' ') p++;
    return p;
}

// The pointer just past "key" in a busctl value dump, or NULL.
static const char *media_bus_after_key(const char *meta, const char *key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(meta, pat);
    return p ? p + strlen(pat) : NULL;
}

static int media_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

// Decode one byte inside a busctl (systemd cescape) quoted string and advance *pp.
// Returns false only at end-of-input, including a dangling trailing backslash.
static bool media_bus_next_byte(const char **pp, uint8_t *out) {
    const char *p = *pp;
    if (*p == '\0') return false;
    if (*p != '\\') {
        *out = (uint8_t)*p;
        *pp = p + 1;
        return true;
    }
    char c = p[1];
    if (c == '\0') {
        *pp = p + 1;
        return false;
    }
    if (c >= '0' && c <= '3' && p[2] >= '0' && p[2] <= '7' && p[3] >= '0' && p[3] <= '7') {
        *out = (uint8_t)(((c - '0') << 6) | ((p[2] - '0') << 3) | (p[3] - '0'));
        *pp = p + 4;
        return true;
    }
    if (c == 'x') {
        int hi = media_hex_val(p[2]);
        int lo = hi >= 0 ? media_hex_val(p[3]) : -1;
        if (lo >= 0) {
            *out = (uint8_t)((hi << 4) | lo);
            *pp = p + 4;
            return true;
        }
    }
    switch (c) {
        case '"':  *out = '"';  break;
        case '\\': *out = '\\'; break;
        case '\'': *out = '\''; break;
        case 'a':  *out = '\a'; break;
        case 'b':  *out = '\b'; break;
        case 'f':  *out = '\f'; break;
        case 'n':  *out = '\n'; break;
        case 'r':  *out = '\r'; break;
        case 't':  *out = '\t'; break;
        case 'v':  *out = '\v'; break;
        default:
            // Keep unrecognized, short, or out-of-range escapes literal (e.g. \400, \77, \34).
            *out = '\\';
            *pp = p + 1;
            return true;
    }
    *pp = p + 2;
    return true;
}

// The first quoted string of the value at p: type "s"/"o", or an array "as 1 \"x\"".
// Decodes busctl/cescape sequences, drops NUL and invalid/truncated UTF-8 bytes, and
// stores the pointer just past the closing quote in *end_out when non-NULL.
static bool media_bus_string_scan(const char *p, char *out, size_t cap, const char **end_out) {
    if (end_out) *end_out = p;
    if (!p || !out || cap == 0u) return false;
    out[0] = '\0';
    p = media_skip_spaces(p);
    bool is_array = (*p == 'a');
    while (*p >= 'a' && *p <= 'z') p++;
    p = media_skip_spaces(p);
    bool has_count = false, nonzero = false;
    while (*p >= '0' && *p <= '9') {
        has_count = true;
        if (*p != '0') nonzero = true;
        p++;
    }
    if ((is_array || has_count) && !nonzero) {
        if (end_out) *end_out = p;
        return false;
    }
    p = media_skip_spaces(p);
    if (*p != '"') return false;
    p++;
    size_t i = 0u;
    while (*p && *p != '"') {
        uint8_t b = 0u;
        if (!media_bus_next_byte(&p, &b)) break;
        if (b != 0u && i + 1u < cap) out[i++] = (char)b;
    }
    if (*p == '"') p++;
    if (end_out) *end_out = p;
    i = media_clean_utf8(out, i);
    return i > 0u;
}

static bool media_bus_string(const char *p, char *out, size_t cap) {
    return media_bus_string_scan(p, out, cap, NULL);
}

static bool media_bus_i64(const char *p, int64_t *out) {
    if (!p) return false;
    p = media_skip_spaces(p);
    while (*p >= 'a' && *p <= 'z') p++;
    p = media_skip_spaces(p);
    if ((*p < '0' || *p > '9') && *p != '-') return false;
    *out = gui2_parse_i64(p, NULL);
    return true;
}

static int media_cmp_name(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}

static bool media_bus_select(const char *preferred_bus, char *out, size_t cap,
                             char *status_out, size_t status_cap,
                             char *meta_out, size_t meta_cap) {
    if (status_out && status_cap > 0u) status_out[0] = '\0';
    if (meta_out && meta_cap > 0u) meta_out[0] = '\0';
    if (!gui2_linux_has_cmd("busctl") || !out || cap == 0u) return false;
    out[0] = '\0';

    char *argv[] = { (char *)"busctl", (char *)"--user", (char *)"list", (char *)"--no-legend", NULL };
    char *list = (char *)malloc(MEDIA_LIST_MAX);
    if (!list) return false;
    size_t n = media_capture(argv, list, MEDIA_LIST_MAX, MEDIA_TIMEOUT_MS);

    char names[MEDIA_MAX_PLAYERS][MEDIA_NAME_MAX];
    size_t count = 0u;
    size_t plen = strlen(MEDIA_BUS_PREFIX);
    if (n > 0u) {
        const char *p = list;
        while (*p && count < MEDIA_MAX_PLAYERS) {
            const char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            if (len > plen && strncmp(p, MEDIA_BUS_PREFIX, plen) == 0) {
                size_t nl = 0u;
                while (nl < len && p[nl] != ' ' && p[nl] != '\t' && p[nl] != '\r') nl++;
                if (nl > plen && nl < MEDIA_NAME_MAX && nl < cap) {
                    memcpy(names[count], p, nl);
                    names[count][nl] = '\0';
                    count++;
                }
            }
            if (!eol) break;
            p = eol + 1;
        }
    }
    free(list);
    if (count == 0u) return false;
    if (count == 1u) {
        snprintf(out, cap, "%s", names[0]);
        return true;
    }

    qsort(names, count, sizeof(names[0]), media_cmp_name);
    if (preferred_bus && preferred_bus[0]) {
        for (size_t i = 0u; i < count; i++) {
            if (strcmp(names[i], preferred_bus) != 0) continue;
            char sbuf[64] = { 0 };
            char sraw[32] = { 0 };
            char st[16] = "stopped";
            bool have_st = media_bus_prop(names[i], "PlaybackStatus", sbuf, sizeof(sbuf));
            if (have_st && media_bus_string(sbuf, sraw, sizeof(sraw))) {
                media_status(sraw, st, sizeof(st));
            }
            if (media_player_rank(st, false) >= 1) {
                if (status_out && status_cap > 0u) snprintf(status_out, status_cap, "%s", sbuf);
                snprintf(out, cap, "%s", names[i]);
                return true;
            }
            break;
        }
    }
    char *meta_tmp = (char *)malloc(MEDIA_META_MAX);
    int best_rank = -1;
    size_t best_idx = 0u;
    for (size_t i = 0u; i < count; i++) {
        char sbuf[64] = { 0 };
        char sraw[32] = { 0 };
        char st[16] = "stopped";
        bool have_st = media_bus_prop(names[i], "PlaybackStatus", sbuf, sizeof(sbuf));
        if (have_st && media_bus_string(sbuf, sraw, sizeof(sraw))) {
            media_status(sraw, st, sizeof(st));
        }
        int base_rank = media_player_rank(st, false);
        bool has_title = false;
        bool have_meta = false;
        // Only fetch Metadata when a non-empty title could beat the current best player.
        if (meta_tmp && base_rank > 0 && base_rank + 1 > best_rank) {
            have_meta = media_bus_prop(names[i], "Metadata", meta_tmp, MEDIA_META_MAX);
            if (have_meta) {
                char title[MEDIA_FIELD_MAX];
                has_title = media_bus_string(media_bus_after_key(meta_tmp, "xesam:title"),
                                             title, sizeof(title));
            }
        }
        int rank = media_player_rank(st, has_title);
        if (rank > best_rank) {
            best_rank = rank;
            best_idx = i;
            if (status_out && status_cap > 0u) {
                snprintf(status_out, status_cap, "%s", have_st ? sbuf : "");
            }
            if (meta_out && meta_cap > 0u) {
                snprintf(meta_out, meta_cap, "%s", have_meta ? meta_tmp : "");
            }
            if (rank == 4) break;
        }
    }
    free(meta_tmp);
    snprintf(out, cap, "%s", names[best_idx]);
    return true;
}

static bool media_bus_player(const char *preferred_bus, char *out, size_t cap) {
    return media_bus_select(preferred_bus, out, cap, NULL, 0u, NULL, 0u);
}

static bool media_bus_row(const char *art_dir, char *out, size_t cap,
                          char *bus_out, size_t bus_cap) {
    if (bus_out && bus_cap > 0u) bus_out[0] = '\0';
    char *meta = (char *)malloc(MEDIA_META_MAX);
    if (!meta) return false;
    char name[MEDIA_NAME_MAX];
    char status_buf[64] = { 0 };
    if (!media_bus_select(NULL, name, sizeof(name), status_buf, sizeof(status_buf), meta, MEDIA_META_MAX)) {
        free(meta);
        return false;
    }
    char pos_buf[64];
    bool have_status = status_buf[0] != '\0' ||
                       media_bus_prop(name, "PlaybackStatus", status_buf, sizeof(status_buf));
    bool have_meta = meta[0] != '\0' ||
                     media_bus_prop(name, "Metadata", meta, MEDIA_META_MAX);
    bool have_pos = media_bus_prop(name, "Position", pos_buf, sizeof(pos_buf));
    if (!have_status || !have_meta) {
        free(meta);
        return false;
    }

    char status_raw[32];
    char title[MEDIA_FIELD_MAX];
    char artist[MEDIA_FIELD_MAX];
    char album[MEDIA_FIELD_MAX];
    char art_url[MEDIA_ART_URL_MAX];
    media_bus_string(status_buf, status_raw, sizeof(status_raw));
    if (!media_bus_string(media_bus_after_key(meta, "xesam:title"), title, sizeof(title))) title[0] = 0;
    if (!media_bus_string(media_bus_after_key(meta, "xesam:artist"), artist, sizeof(artist))) artist[0] = 0;
    if (!media_bus_string(media_bus_after_key(meta, "xesam:album"), album, sizeof(album))) album[0] = 0;
    if (!media_bus_string(media_bus_after_key(meta, "mpris:artUrl"), art_url, sizeof(art_url))) art_url[0] = 0;
    int64_t dur_us = 0;
    int64_t pos_us = 0;
    if (!media_bus_i64(media_bus_after_key(meta, "mpris:length"), &dur_us)) dur_us = 0;
    if (!have_pos || !media_bus_i64(pos_buf, &pos_us)) pos_us = 0;
    free(meta);
    if (title[0] == 0) return false;

    char status[16];
    media_status(status_raw, status, sizeof(status));
    size_t plen = strlen(MEDIA_BUS_PREFIX);
    const char *app = strncmp(name, MEDIA_BUS_PREFIX, plen) == 0 ? name + plen : name;
    media_trim(art_url);
    int64_t rate_x1000 = (strcmp(status, "playing") == 0)
        ? media_read_rate_x1000(name) : MEDIA_RATE_DEFAULT;
    char art_path[MEDIA_ART_PATH_MAX] = { 0 };
    media_art_resolve(art_url, art_dir, art_path, sizeof(art_path));
    media_emit(out, cap, status, app, name, title, artist, album,
               pos_us / 1000, dur_us / 1000, art_path, rate_x1000);
    if (bus_out && bus_cap > 0u && strcmp(status, "stopped") != 0) {
        snprintf(bus_out, bus_cap, "%s", name);
    }
    return true;
}

// ============================================================================
// Transport
// ============================================================================
static const char *media_verb(uint64_t cmd) {
    switch (cmd) {
        case 1u: return "play-pause";
        case 2u: return "play";
        case 3u: return "pause";
        case 4u: return "next";
        case 5u: return "previous";
        default: return NULL;
    }
}

static const char *media_method(uint64_t cmd) {
    switch (cmd) {
        case 1u: return "PlayPause";
        case 2u: return "Play";
        case 3u: return "Pause";
        case 4u: return "Next";
        case 5u: return "Previous";
        default: return NULL;
    }
}

static bool media_dispatch_command(uint64_t cmd, const char *preferred_bus) {
    const char *verb = media_verb(cmd);
    const char *method = media_method(cmd);
    if (!verb || !method) return false;
    if (gui2_linux_has_cmd("playerctl")) {
        char inst[MEDIA_NAME_MAX];
        int rc;
        if (media_playerctl_pick(preferred_bus, inst, sizeof(inst))) {
            char flag[MEDIA_NAME_MAX + 16u];
            snprintf(flag, sizeof(flag), "--player=%s", inst);
            char *argv[] = { (char *)"playerctl", flag, (char *)verb, NULL };
            rc = media_run_cmd(argv);
        } else {
            char *argv[] = { (char *)"playerctl", (char *)verb, NULL };
            rc = media_run_cmd(argv);
        }
        // On timeout (124), playerctl may already have sent the MPRIS call before being killed
        // waiting for the player's reply; do not resend it through busctl.
        if (rc == 0 || rc == 124) return rc == 0;
    }
    char name[MEDIA_NAME_MAX];
    if (!media_bus_player(preferred_bus, name, sizeof(name))) return false;
    char *argv[] = {
        (char *)"busctl", (char *)"--user", (char *)"call",
        name, (char *)"/org/mpris/MediaPlayer2",
        (char *)"org.mpris.MediaPlayer2.Player", (char *)method, NULL,
    };
    return media_run_cmd(argv) == 0;
}

// ============================================================================
// Request & queued transport: detached threads, last-wins row, MENU_MEDIA_READY
// ============================================================================
static bool media_store(uint64_t seq, const char *row, const char *bus) {
    size_t n = gui2_linux_utf8_floor((const uint8_t *)row, strlen(row), MEDIA_TSV_CAP - 1u);
    bool stored = false;
    pthread_mutex_lock(&g_media_mu);
    if (seq == g_media_seq) {
        if (n > 0) memcpy(g_media_tsv, row, n);
        g_media_tsv[n] = 0;
        g_media_len = n;
        snprintf(g_media_pending_bus, sizeof(g_media_pending_bus), "%s", bus ? bus : "");
        stored = true;
    }
    pthread_mutex_unlock(&g_media_mu);
    return stored;
}

static void media_fetch_and_publish(uint64_t host, uint64_t seq, const char *art_dir) {
    char *row = (char *)malloc(MEDIA_TSV_CAP);
    if (!row) return;
    row[0] = 0;
    char bus[MEDIA_NAME_MAX] = { 0 };
    if (!media_playerctl_row(art_dir, row, MEDIA_TSV_CAP, bus, sizeof(bus)) &&
        !media_bus_row(art_dir, row, MEDIA_TSV_CAP, bus, sizeof(bus))) {
        snprintf(row, MEDIA_TSV_CAP, "NOW\tstopped\t\t\t\t\t\t0\t0\t\n");
        bus[0] = '\0';
    }
    if (media_store(seq, row, bus)) {
        gui2_linux_shell_post_menu(host, GUI2_MENU_MEDIA_READY, 0);
    }
    free(row);
}

typedef struct {
    uint64_t host;
    uint64_t cmd;
    char     preferred_bus[MEDIA_NAME_MAX];
    char     art_dir[MEDIA_ART_PATH_MAX];
} MediaCmdJob;

static void *media_cmd_thread(void *arg) {
    MediaCmdJob *job = (MediaCmdJob *)arg;
    (void)media_dispatch_command(job->cmd, job->preferred_bus);
    // Refresh only after the transport call completes so the read cannot race ahead of it.
    pthread_mutex_lock(&g_media_mu);
    uint64_t seq = ++g_media_seq;
    pthread_mutex_unlock(&g_media_mu);
    media_fetch_and_publish(job->host, seq, job->art_dir);
    free(job);
    return NULL;
}

uint64_t switchblade_mac_media_command(uint64_t host, uint64_t cmd) {
    if (gui2_linux_shell_is_headless(host)) return 0;
    if (!media_verb(cmd) || !media_method(cmd)) return 0;
    if (!gui2_linux_has_cmd("playerctl") && !gui2_linux_has_cmd("busctl")) return 0;
    MediaCmdJob *job = (MediaCmdJob *)calloc(1, sizeof(MediaCmdJob));
    if (!job) return 0;
    job->host = host;
    job->cmd = cmd;
    bool visible = gui2_linux_shell_is_visible(host);
    pthread_mutex_lock(&g_media_mu);
    if (visible && g_media_active_bus[0]) {
        snprintf(job->preferred_bus, sizeof(job->preferred_bus), "%s", g_media_active_bus);
    }
    snprintf(job->art_dir, sizeof(job->art_dir), "%s", g_media_art_dir);
    // Drop any unread or in-flight pre-command snapshot so it cannot overwrite the widget before
    // the post-command refresh arrives.
    g_media_seq++;
    g_media_len = 0;
    pthread_mutex_unlock(&g_media_mu);
    pthread_t thread;
    if (pthread_create(&thread, NULL, media_cmd_thread, job) != 0) {
        free(job);
        return 0;
    }
    pthread_detach(thread);
    return MEDIA_CMD_QUEUED;
}

typedef struct {
    uint64_t host;
    uint64_t seq;
    char     art_dir[MEDIA_ART_PATH_MAX];
} MediaJob;

static void *media_thread(void *arg) {
    MediaJob *job = (MediaJob *)arg;
    media_fetch_and_publish(job->host, job->seq, job->art_dir);
    free(job);
    return NULL;
}

uint64_t switchblade_mac_media_request(uint64_t host, const uint8_t *art_dir, uint64_t art_dir_len) {
    if (gui2_linux_shell_is_headless(host)) return 0;
    MediaJob *job = (MediaJob *)calloc(1, sizeof(MediaJob));
    if (!job) return 0;
    job->host = host;
    if (art_dir && art_dir_len > 0u && art_dir_len < sizeof(job->art_dir)) {
        os_lin_cstr_from_slice(job->art_dir, sizeof(job->art_dir), art_dir, art_dir_len);
    }
    pthread_mutex_lock(&g_media_mu);
    if (job->art_dir[0]) {
        snprintf(g_media_art_dir, sizeof(g_media_art_dir), "%s", job->art_dir);
    }
    job->seq = ++g_media_seq;
    pthread_mutex_unlock(&g_media_mu);
    pthread_t thread;
    if (pthread_create(&thread, NULL, media_thread, job) != 0) {
        free(job);
        return 0;
    }
    pthread_detach(thread);
    return 1;
}

uint64_t switchblade_mac_media_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0) return 0;
    pthread_mutex_lock(&g_media_mu);
    size_t n = gui2_linux_utf8_floor((const uint8_t *)g_media_tsv, g_media_len, (size_t)cap);
    if (n > 0) {
        memcpy(buf, g_media_tsv, n);
        snprintf(g_media_active_bus, sizeof(g_media_active_bus), "%s", g_media_pending_bus);
    }
    g_media_len = 0;
    pthread_mutex_unlock(&g_media_mu);
    return (uint64_t)n;
}
