// Linux MPRIS playback-rate and playerctl instance helpers (libs/gui2/linux/media_linux_rate.h).
// Included by media_linux.c after media_capture and media_trim.

#define MEDIA_RATE_DEFAULT 1000
#define MEDIA_RATE_MAX     100000

// Build a full MPRIS2 bus name from playerctl's playerName and playerInstance.
// playerInstance preserves per-instance suffixes (e.g. "vlc.instance2") that playerName strips.
static void media_playerctl_bus(const char *name, const char *inst, char *out, size_t cap) {
    const char *id = (inst && inst[0]) ? inst : (name ? name : "");
    size_t plen = strlen(MEDIA_BUS_PREFIX);
    if (strncmp(id, MEDIA_BUS_PREFIX, plen) == 0) snprintf(out, cap, "%s", id);
    else snprintf(out, cap, "%s%s", MEDIA_BUS_PREFIX, id);
}

// Parse a busctl ("d 1.5") or gdbus ("(<1.5>,)") MPRIS Rate into thousandths (1000 = 1.0x)
// without depending on LC_NUMERIC. Missing, invalid, or non-positive values return 1000.
static int64_t media_parse_rate_x1000(const char *p) {
    if (!p) return MEDIA_RATE_DEFAULT;
    while (*p == ' ' || *p == '\t' || *p == '(' || *p == '<') p++;
    if (*p == 'd' && (p[1] == ' ' || p[1] == '\t')) {
        p++;
        while (*p == ' ' || *p == '\t') p++;
    }
    if (*p < '0' || *p > '9') return MEDIA_RATE_DEFAULT;
    int64_t whole = 0;
    while (*p >= '0' && *p <= '9') {
        if (whole <= MEDIA_RATE_MAX / 1000) whole = whole * 10 + (*p - '0');
        p++;
    }
    int64_t frac = 0, scale = 100;
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            if (scale > 0) { frac += (*p - '0') * scale; scale /= 10; }
            else if (scale == 0) { if (*p >= '5') frac++; scale = -1; }
            p++;
        }
    }
    if (*p && *p != ' ' && *p != '\t' && *p != '>' && *p != ',' && *p != ')') {
        return MEDIA_RATE_DEFAULT;
    }
    int64_t rate = whole * 1000 + frac;
    if (rate <= 0) return MEDIA_RATE_DEFAULT;
    return rate > MEDIA_RATE_MAX ? MEDIA_RATE_MAX : rate;
}

static bool media_bus_prop(const char *name, const char *prop, char *out, size_t cap) {
    if (cap == 0) return false;
    out[0] = 0;
    char *argv[] = {
        (char *)"busctl", (char *)"--user", (char *)"get-property",
        (char *)name, (char *)"/org/mpris/MediaPlayer2",
        (char *)"org.mpris.MediaPlayer2.Player", (char *)prop, NULL,
    };
    size_t n = media_capture(argv, out, cap, MEDIA_TIMEOUT_MS);
    if (n == 0) return false;
    media_trim(out);
    return out[0] != 0;
}

// playerctl does not expose MPRIS Rate in --format, so read it from the session bus for the
// selected playing player (busctl first, then gdbus).
static int64_t media_read_rate_x1000(const char *bus) {
    if (!bus || !bus[0]) return MEDIA_RATE_DEFAULT;
    char buf[64] = { 0 };
    if (gui2_linux_has_cmd("busctl") && media_bus_prop(bus, "Rate", buf, sizeof(buf))) {
        return media_parse_rate_x1000(buf);
    }
    if (gui2_linux_has_cmd("gdbus")) {
        char *argv[] = {
            (char *)"gdbus", (char *)"call", (char *)"--session",
            (char *)"--dest", (char *)bus,
            (char *)"--object-path", (char *)"/org/mpris/MediaPlayer2",
            (char *)"--method", (char *)"org.freedesktop.DBus.Properties.Get",
            (char *)"org.mpris.MediaPlayer2.Player", (char *)"Rate", NULL,
        };
        if (media_capture(argv, buf, sizeof(buf), MEDIA_TIMEOUT_MS) > 0) {
            media_trim(buf);
            return media_parse_rate_x1000(buf);
        }
    }
    return MEDIA_RATE_DEFAULT;
}
