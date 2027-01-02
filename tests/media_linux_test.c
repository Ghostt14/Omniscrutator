// Focused Linux unit and integration tests for busctl (systemd cescape) string decoding,
// UTF-8 validation/truncation, and TSV sanitization in Now Playing (#455).
//
// Build and run (no display or network required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/media_linux_test.c libs/gui2/linux/os_linux.c \
//     libs/gui2/linux/os_linux_image.c libs/gui2/linux/os_linux_http_parse.c \
//     $(pkg-config --cflags --libs cairo) -lpthread -lm \
//     -o .build/media_linux_test && .build/media_linux_test
#include "media_linux.c"

bool gui2_linux_shell_is_headless(uint64_t host) { (void)host; return false; }
bool gui2_linux_shell_is_visible(uint64_t host) { (void)host; return true; }
uint64_t gui2_linux_shell_set_panel_height(uint64_t host, uint64_t h_pt, bool sync_tx) {
    (void)host; (void)h_pt; (void)sync_tx; return 1uLL;
}
void gui2_linux_shell_post_menu(uint64_t host, int32_t menu_id, int32_t val) {
    (void)host; (void)menu_id; (void)val;
}
void switchblade_http_shutdown(uint64_t host) { (void)host; }
uint64_t switchblade_mac_ax_paste_back(uint64_t host, const uint8_t *buf, uint64_t len, uint64_t cursor_back) {
    (void)host; (void)buf; (void)len; (void)cursor_back; return 0uLL;
}

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define CHECK_STR(got, exp) do { \
    if (strcmp((got), (exp)) != 0) { \
        fprintf(stderr, "FAIL %s:%d: got \"%s\", expected \"%s\"\n", __FILE__, __LINE__, (got), (exp)); \
        exit(1); \
    } \
} while (0)

static bool is_valid_utf8(const char *s) {
    size_t len = strlen(s), i = 0u;
    while (i < len) {
        size_t n = media_utf8_seq_len((const uint8_t *)(s + i), len - i);
        if (n == 0u) return false;
        i += n;
    }
    return true;
}

static void test_octal_utf8(void) {
    char out[256];

    // Exact #455 repro: U+2019 right single quotation mark (\342\200\231).
    CHECK(media_bus_string("s \"Don\\342\\200\\231t Leave Me on the Dance Floor\"", out, sizeof(out)));
    CHECK_STR(out, "Don\xe2\x80\x99t Leave Me on the Dance Floor");

    // 2-byte UTF-8: e-acute (U+00E9).
    CHECK(media_bus_string("s \"Caf\\303\\251\"", out, sizeof(out)));
    CHECK_STR(out, "Caf\xc3\xa9");

    // 3-byte UTF-8: em-dash (U+2014) and CJK (U+591C U+66F2).
    CHECK(media_bus_string("as 1 \"A \\342\\200\\224 B\"", out, sizeof(out)));
    CHECK_STR(out, "A \xe2\x80\x94 B");
    CHECK(media_bus_string("s \"\\345\\244\\234\\346\\233\\262\"", out, sizeof(out)));
    CHECK_STR(out, "\xe5\xa4\x9c\xe6\x9b\xb2");

    // 4-byte UTF-8: musical note (U+1F3B5).
    CHECK(media_bus_string("s \"Track \\360\\237\\216\\265!\"", out, sizeof(out)));
    CHECK_STR(out, "Track \xf0\x9f\x8e\xb5!");

    // Mixed 1/2/3/4-byte and hex escapes (\xHH).
    CHECK(media_bus_string("s \"\\x43af\\xc3\\xA9 \\342\\200\\231 \\360\\237\\216\\265\"", out, sizeof(out)));
    CHECK_STR(out, "Caf\xc3\xa9 \xe2\x80\x99 \xf0\x9f\x8e\xb5");
}

static void test_c_escapes_and_literals(void) {
    char out[256];
    const char *end = NULL;

    // Standard C escapes.
    CHECK(media_bus_string("s \"\\\"a\\\\b\\'c\\nd\\re\\tf\\ag\\bh\\fi\\vj\"", out, sizeof(out)));
    CHECK_STR(out, "\"a\\b'c\nd\re\tf\ag\bh\fi\vj");

    // Escaped literal backslash before octal digits must not decode as octal.
    CHECK(media_bus_string("s \"\\\\342\\\\200\\\\231\"", out, sizeof(out)));
    CHECK_STR(out, "\\342\\200\\231");

    // Escaped backslash right before the closing quote ends the string cleanly.
    const char *trail = "s \"abc\\\\\" \"next\"";
    CHECK(media_bus_string_scan(trail, out, sizeof(out), &end));
    CHECK_STR(out, "abc\\");
    CHECK_STR(end, " \"next\"");

    // Out-of-range and short octal escapes stay literal and never swallow the closing quote.
    CHECK(media_bus_string("s \"\\400\"", out, sizeof(out)));
    CHECK_STR(out, "\\400");
    CHECK(media_bus_string("s \"\\77\"", out, sizeof(out)));
    CHECK_STR(out, "\\77");
    const char *short_oct = "s \"\\34\" tail";
    CHECK(media_bus_string_scan(short_oct, out, sizeof(out), &end));
    CHECK_STR(out, "\\34");
    CHECK_STR(end, " tail");
    const char *one_oct = "s \"\\3\" tail";
    CHECK(media_bus_string_scan(one_oct, out, sizeof(out), &end));
    CHECK_STR(out, "\\3");
    CHECK_STR(end, " tail");

    // Short or non-hex \x stays literal.
    CHECK(media_bus_string("s \"\\xZZ \\x4\"", out, sizeof(out)));
    CHECK_STR(out, "\\xZZ \\x4");

    // Embedded NUL (\000 and \x00) is dropped instead of truncating the string.
    CHECK(media_bus_string("s \"a\\000b\\x00c\"", out, sizeof(out)));
    CHECK_STR(out, "abc");
    CHECK(!media_bus_string("s \"\\000\"", out, sizeof(out)));
    CHECK_STR(out, "");

    // Dangling trailing backslash in unterminated input does not read past NUL.
    CHECK(media_bus_string("s \"abc\\", out, sizeof(out)));
    CHECK_STR(out, "abc");
    CHECK(!media_bus_string("s \"\"", out, sizeof(out)));
    CHECK(!media_bus_string(NULL, out, sizeof(out)));
    CHECK(!media_bus_string("s \"x\"", NULL, sizeof(out)));
    CHECK(!media_bus_string("s \"x\"", out, 0u));
}

static void test_invalid_utf8_and_truncation(void) {
    char out[64];
    const char *end = NULL;

    // Invalid raw bytes, truncated sequences, overlong encodings, surrogates, > U+10FFFF.
    CHECK(media_bus_string("s \"a\\377b\"", out, sizeof(out)));
    CHECK_STR(out, "ab");
    CHECK(media_bus_string("s \"a\\342\\200b\"", out, sizeof(out)));
    CHECK_STR(out, "ab");
    CHECK(media_bus_string("s \"a\\300\\257b\"", out, sizeof(out)));
    CHECK_STR(out, "ab");
    CHECK(media_bus_string("s \"a\\355\\240\\200b\"", out, sizeof(out)));
    CHECK_STR(out, "ab");
    CHECK(media_bus_string("s \"a\\364\\220\\200\\200b\"", out, sizeof(out)));
    CHECK_STR(out, "ab");
    CHECK(!media_bus_string("s \"\\377\\342\\200\"", out, sizeof(out)));
    CHECK_STR(out, "");

    // Truncation mid-3-byte UTF-8 sequence (cap includes NUL).
    const char *src = "s \"Don\\342\\200\\231t \\\"quoted\\\" end\\\\\" \"after\"";
    CHECK(media_bus_string_scan(src, out, 5u, &end)); // 4 bytes: "Don" + 0xE2 -> "Don"
    CHECK_STR(out, "Don");
    CHECK(is_valid_utf8(out));
    CHECK_STR(end, " \"after\"");

    CHECK(media_bus_string_scan(src, out, 6u, &end)); // 5 bytes: "Don" + 0xE2 0x80 -> "Don"
    CHECK_STR(out, "Don");
    CHECK(is_valid_utf8(out));
    CHECK_STR(end, " \"after\"");

    CHECK(media_bus_string_scan(src, out, 7u, &end)); // 6 bytes: "Don’" fits cleanly
    CHECK_STR(out, "Don\xe2\x80\x99");
    CHECK(is_valid_utf8(out));
    CHECK_STR(end, " \"after\"");

    // Truncation mid-4-byte UTF-8 sequence.
    const char *emoji = "s \"X\\360\\237\\216\\265Y\" rest";
    for (size_t cap = 3u; cap <= 5u; cap++) {
        CHECK(media_bus_string_scan(emoji, out, cap, &end));
        CHECK_STR(out, "X");
        CHECK_STR(end, " rest");
    }
    CHECK(media_bus_string_scan(emoji, out, 6u, &end));
    CHECK_STR(out, "X\xf0\x9f\x8e\xb5");
    CHECK_STR(end, " rest");

    // cap == 1 still writes NUL and advances past the closing quote.
    CHECK(!media_bus_string_scan(src, out, 1u, &end));
    CHECK_STR(out, "");
    CHECK_STR(end, " \"after\"");
}

static size_t split_tsv_row(char *row, char **fields, size_t max) {
    size_t len = strlen(row);
    CHECK(len > 0u && row[len - 1u] == '\n');
    row[--len] = '\0';
    // No embedded newlines or carriage returns allowed anywhere in the row.
    CHECK(strchr(row, '\n') == NULL);
    CHECK(strchr(row, '\r') == NULL);
    size_t n = 0u;
    char *p = row;
    while (n < max) {
        fields[n++] = p;
        char *tab = strchr(p, '\t');
        if (!tab) break;
        *tab = '\0';
        p = tab + 1;
    }
    return n;
}

static void test_tsv_safety_and_bus_row(void) {
    // Decoded \t, \n, \r, \011, \012, \015, and \177 must not inject TSV columns or rows.
    char title[MEDIA_FIELD_MAX], artist[MEDIA_FIELD_MAX], album[MEDIA_FIELD_MAX];
    CHECK(media_bus_string("s \"A\\tB\\nC\\rD\"", title, sizeof(title)));
    CHECK(media_bus_string("as 1 \"E\\011F\\012G\\015H\\177I\"", artist, sizeof(artist)));
    CHECK(media_bus_string("s \"J\\x09K\\x0aL\\000M\"", album, sizeof(album)));

    char row[MEDIA_TSV_CAP];
    media_emit(row, sizeof(row), "playing", "mpv", "org.mpris.MediaPlayer2.mpv",
               title, artist, album, 1200, 3400, "", MEDIA_RATE_DEFAULT);
    CHECK(is_valid_utf8(row));
    char *f[12];
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[10], "1000");
    CHECK_STR(f[4], "A B C D");
    CHECK_STR(f[5], "E F G H I");
    CHECK_STR(f[6], "J K LM");

    // End-to-end media_bus_row with a fake busctl emitting literal octal and C escapes.
    char tmp[] = "/tmp/sb-media-test-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    char script[512];
    snprintf(script, sizeof(script), "%s/busctl", tmp);
    const char *body =
        "#!/bin/sh\n"
        "if [ \"$2\" = \"list\" ]; then\n"
        "  printf 'org.mpris.MediaPlayer2.mpv 1 mpv u :1.1\\n'\n"
        "  exit 0\n"
        "fi\n"
        "if [ \"$2\" = \"get-property\" ]; then\n"
        "  case \"$6\" in\n"
        "    PlaybackStatus) printf 's \"Playing\"\\n' ;;\n"
        "    Position) printf 'x 2000000\\n' ;;\n"
        "    Metadata)\n"
        "      /bin/cat <<'EOF'\n"
        "a{sv} 4 \"xesam:title\" s \"Don\\342\\200\\231t Leave Me on the Dance Floor\" \"xesam:artist\" as 1 \"Caf\\303\\251\\011Duo\" \"xesam:album\" s \"\\345\\244\\234\\n\\360\\237\\216\\265\" \"mpris:length\" x 180000000\n"
        "EOF\n"
        "      ;;\n"
        "  esac\n"
        "fi\n";
    int fd = open(script, O_WRONLY | O_CREAT | O_TRUNC, 0700);
    CHECK(fd >= 0);
    CHECK(write(fd, body, strlen(body)) == (ssize_t)strlen(body));
    CHECK(close(fd) == 0);

    const char *p = getenv("PATH");
    char *orig_path = strdup(p ? p : "/usr/bin:/bin");
    CHECK(orig_path != NULL);
    CHECK(setenv("PATH", tmp, 1) == 0);

    char bus[MEDIA_NAME_MAX] = { 0 };
    CHECK(media_bus_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK_STR(bus, "org.mpris.MediaPlayer2.mpv");
    CHECK(is_valid_utf8(row));
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[0], "NOW");
    CHECK_STR(f[1], "playing");
    CHECK_STR(f[4], "Don\xe2\x80\x99t Leave Me on the Dance Floor");
    CHECK_STR(f[5], "Caf\xc3\xa9 Duo");
    CHECK_STR(f[6], "\xe5\xa4\x9c \xf0\x9f\x8e\xb5");
    CHECK_STR(f[7], "2000");
    CHECK_STR(f[8], "180000");
    CHECK_STR(f[10], "1000");

    CHECK(setenv("PATH", orig_path, 1) == 0);
    free(orig_path);
    unlink(script);
    rmdir(tmp);
}

static void write_exec_file(const char *path, const char *body) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0700);
    CHECK(fd >= 0);
    CHECK(write(fd, body, strlen(body)) == (ssize_t)strlen(body));
    CHECK(close(fd) == 0);
}

static void write_text_file(const char *path, const char *body) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, body, strlen(body)) == (ssize_t)strlen(body));
    CHECK(close(fd) == 0);
}

static void read_text_file(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    ssize_t n = read(fd, out, cap - 1u);
    CHECK(n >= 0);
    out[n] = '\0';
    CHECK(close(fd) == 0);
}

static void test_playback_rate(void) {
    // Locale-independent MPRIS Rate parsing (#691).
    CHECK(media_parse_rate_x1000("d 2") == 2000);
    CHECK(media_parse_rate_x1000("d 2.0") == 2000);
    CHECK(media_parse_rate_x1000("d 1.5") == 1500);
    CHECK(media_parse_rate_x1000("d 0.5") == 500);
    CHECK(media_parse_rate_x1000("d 1.25") == 1250);
    CHECK(media_parse_rate_x1000("d 1.2506") == 1251);
    CHECK(media_parse_rate_x1000("(<2.0>,)") == 2000);
    CHECK(media_parse_rate_x1000("(<0.75>,)") == 750);
    CHECK(media_parse_rate_x1000("d 0") == 1000);
    CHECK(media_parse_rate_x1000("d 0.0") == 1000);
    CHECK(media_parse_rate_x1000("d -1.5") == 1000);
    CHECK(media_parse_rate_x1000("d nan") == 1000);
    CHECK(media_parse_rate_x1000("d inf") == 1000);
    CHECK(media_parse_rate_x1000("d 2abc") == 1000);
    CHECK(media_parse_rate_x1000("d 2e1") == 1000);
    CHECK(media_parse_rate_x1000("d 250") == MEDIA_RATE_MAX);
    CHECK(media_parse_rate_x1000("") == 1000);
    CHECK(media_parse_rate_x1000(NULL) == 1000);

    char tmp[] = "/tmp/sb-media-rate-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    char bus_path[512], gdbus_path[512], pctl_path[512], mode_path[512], rate_hit[512];
    snprintf(bus_path, sizeof(bus_path), "%s/busctl", tmp);
    snprintf(gdbus_path, sizeof(gdbus_path), "%s/gdbus", tmp);
    snprintf(pctl_path, sizeof(pctl_path), "%s/playerctl", tmp);
    snprintf(mode_path, sizeof(mode_path), "%s/mode", tmp);
    snprintf(rate_hit, sizeof(rate_hit), "%s/rate_hit", tmp);

    char bus_body[2048];
    snprintf(bus_body, sizeof(bus_body),
             "#!/bin/sh\n"
             "MODE=$(/bin/cat '%s')\n"
             "if [ \"$2\" = \"list\" ]; then\n"
             "  printf 'org.mpris.MediaPlayer2.mpv 1 mpv u :1.1\\n'\n"
             "  exit 0\n"
             "fi\n"
             "if [ \"$2\" = \"get-property\" ]; then\n"
             "  case \"$6\" in\n"
             "    PlaybackStatus)\n"
             "      if [ \"$MODE\" = \"paused\" ]; then printf 's \"Paused\"\\n'; else printf 's \"Playing\"\\n'; fi ;;\n"
             "    Position) printf 'x 30000000\\n' ;;\n"
             "    Metadata) printf 'a{sv} 2 \"xesam:title\" s \"A\" \"mpris:length\" x 120000000\\n' ;;\n"
             "    Rate)\n"
             "      printf '%%s\\n' \"$3\" > '%s'\n"
             "      if [ \"$MODE\" = \"one\" ]; then printf 'd 1\\n'; else printf 'd 2.0\\n'; fi ;;\n"
             "  esac\n"
             "fi\n",
             mode_path, rate_hit);
    write_exec_file(bus_path, bus_body);

    const char *p = getenv("PATH");
    char *orig_path = strdup(p ? p : "/usr/bin:/bin");
    CHECK(orig_path != NULL);
    CHECK(setenv("PATH", tmp, 1) == 0);

    char row[MEDIA_TSV_CAP], bus[MEDIA_NAME_MAX], *f[12], hit[256];
    // busctl fallback: 2x playing, 1x playing, and paused (skips Rate query).
    write_text_file(mode_path, "two");
    unlink(rate_hit);
    CHECK(media_bus_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[7], "30000");
    CHECK_STR(f[8], "120000");
    CHECK_STR(f[10], "2000");

    write_text_file(mode_path, "one");
    CHECK(media_bus_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[10], "1000");

    write_text_file(mode_path, "paused");
    unlink(rate_hit);
    CHECK(media_bus_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[1], "paused");
    CHECK_STR(f[10], "1000");
    CHECK(access(rate_hit, F_OK) != 0);

    // playerctl path reads Rate for the winning instance via busctl, then gdbus, else defaults to 1000.
    const char *pctl_body =
        "#!/bin/sh\n"
        "printf 'Playing\\037vlc\\037vlc.instance2\\037A\\037\\037\\03730000000\\037120000000\\037\\n'\n";
    write_exec_file(pctl_path, pctl_body);
    write_text_file(mode_path, "two");
    unlink(rate_hit);
    CHECK(media_playerctl_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[10], "2000");
    read_text_file(rate_hit, hit, sizeof(hit));
    CHECK_STR(hit, "org.mpris.MediaPlayer2.vlc.instance2\n");

    unlink(bus_path);
    write_exec_file(gdbus_path, "#!/bin/sh\nprintf '(<1.5>,)\\n'\n");
    CHECK(media_playerctl_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[10], "1500");

    unlink(gdbus_path);
    CHECK(media_playerctl_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[10], "1000");

    CHECK(setenv("PATH", orig_path, 1) == 0);
    free(orig_path);
    unlink(pctl_path);
    unlink(mode_path);
    unlink(rate_hit);
    rmdir(tmp);
}

static void test_playerctl_multi_instance(void) {
    // Two MPRIS instances sharing playerName must keep distinct playerInstance identities (#693).
    char bus[MEDIA_NAME_MAX];
    media_playerctl_bus("vlc", "vlc.instance2", bus, sizeof(bus));
    CHECK_STR(bus, "org.mpris.MediaPlayer2.vlc.instance2");
    media_playerctl_bus("spotify", "spotify", bus, sizeof(bus));
    CHECK_STR(bus, "org.mpris.MediaPlayer2.spotify");
    media_playerctl_bus("vlc", "", bus, sizeof(bus));
    CHECK_STR(bus, "org.mpris.MediaPlayer2.vlc");
    media_playerctl_bus("vlc", "org.mpris.MediaPlayer2.vlc.instance2", bus, sizeof(bus));
    CHECK_STR(bus, "org.mpris.MediaPlayer2.vlc.instance2");

    char tmp[] = "/tmp/sb-media-inst-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    char pctl_path[512], mode_path[512], cmd_log[512];
    snprintf(pctl_path, sizeof(pctl_path), "%s/playerctl", tmp);
    snprintf(mode_path, sizeof(mode_path), "%s/mode", tmp);
    snprintf(cmd_log, sizeof(cmd_log), "%s/cmd.log", tmp);

    // Mirror playerctl v2.4.1: {{playerInstance}} carries the suffix; {{playerBusName}} is empty.
    char pctl_body[2048];
    snprintf(pctl_body, sizeof(pctl_body),
             "#!/bin/sh\n"
             "MODE=$(/bin/cat '%s')\n"
             "if [ \"$1\" = \"--all-players\" ] && [ \"$2\" = \"metadata\" ]; then\n"
             "  case \"$4\" in\n"
             "    *playerBusName*) I1=''; I2='' ;;\n"
             "    *playerInstance*) I1='vlc.instance1'; I2='vlc.instance2' ;;\n"
             "    *) exit 1 ;;\n"
             "  esac\n"
             "  if [ \"$MODE\" = \"b_playing\" ]; then S1=Paused; S2=Playing; else S1=Playing; S2=Paused; fi\n"
             "  case \"$4\" in\n"
             "    *artUrl*)\n"
             "      printf '%%s\\037vlc\\037%%s\\037A\\037\\037\\0371000000\\0379000000\\037\\n' \"$S1\" \"$I1\"\n"
             "      printf '%%s\\037vlc\\037%%s\\037B\\037\\037\\0372000000\\0379000000\\037\\n' \"$S2\" \"$I2\" ;;\n"
             "    *)\n"
             "      printf '%%s\\037vlc\\037%%s\\037A\\n' \"$S1\" \"$I1\"\n"
             "      printf '%%s\\037vlc\\037%%s\\037B\\n' \"$S2\" \"$I2\" ;;\n"
             "  esac\n"
             "  exit 0\n"
             "fi\n"
             "printf '%%s\\n' \"$*\" > '%s'\n",
             mode_path, cmd_log);
    write_exec_file(pctl_path, pctl_body);

    const char *p = getenv("PATH");
    char *orig_path = strdup(p ? p : "/usr/bin:/bin");
    CHECK(orig_path != NULL);
    CHECK(setenv("PATH", tmp, 1) == 0);

    char row[MEDIA_TSV_CAP], *f[12], got[256];
    // A (instance1) paused first, B (instance2) playing second -> displays and toggles instance2.
    write_text_file(mode_path, "b_playing");
    CHECK(media_playerctl_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK_STR(bus, "org.mpris.MediaPlayer2.vlc.instance2");
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[2], "vlc");
    CHECK_STR(f[3], "org.mpris.MediaPlayer2.vlc.instance2");
    CHECK_STR(f[4], "B");

    unlink(cmd_log);
    CHECK(media_dispatch_command(1u, bus));
    read_text_file(cmd_log, got, sizeof(got));
    CHECK_STR(got, "--player=vlc.instance2 play-pause\n");

    // Hidden transport (no preferred bus) also picks the playing instance2.
    unlink(cmd_log);
    CHECK(media_dispatch_command(1u, NULL));
    read_text_file(cmd_log, got, sizeof(got));
    CHECK_STR(got, "--player=vlc.instance2 play-pause\n");

    // Swapped states: A (instance1) playing, B (instance2) paused.
    write_text_file(mode_path, "a_playing");
    // While instance2 is still the displayed card, a visible click still targets instance2.
    unlink(cmd_log);
    CHECK(media_dispatch_command(1u, "org.mpris.MediaPlayer2.vlc.instance2"));
    read_text_file(cmd_log, got, sizeof(got));
    CHECK_STR(got, "--player=vlc.instance2 play-pause\n");

    // After reading the fresh snapshot, displays and toggles instance1.
    CHECK(media_playerctl_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK_STR(bus, "org.mpris.MediaPlayer2.vlc.instance1");
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[4], "A");
    unlink(cmd_log);
    CHECK(media_dispatch_command(1u, bus));
    read_text_file(cmd_log, got, sizeof(got));
    CHECK_STR(got, "--player=vlc.instance1 play-pause\n");

    CHECK(setenv("PATH", orig_path, 1) == 0);
    free(orig_path);
    unlink(pctl_path);
    unlink(mode_path);
    unlink(cmd_log);
    rmdir(tmp);
}

static void test_empty_artist_array(void) {
    // #720: an empty busctl string array ("as 0") must not consume the next metadata key.
    const char *meta_empty =
        "a{sv} 3 \"mpris:trackid\" o \"/track/1\" \"xesam:artist\" as 0 \"xesam:title\" s \"Morning\"";
    char out[64];
    const char *end = NULL;
    const char *after_artist = media_bus_after_key(meta_empty, "xesam:artist");
    CHECK(after_artist != NULL);
    CHECK(!media_bus_string_scan(after_artist, out, sizeof(out), &end));
    CHECK_STR(out, "");
    CHECK(end != NULL && strncmp(end, " \"xesam:title\"", 14u) == 0);
    CHECK(media_bus_string(media_bus_after_key(meta_empty, "xesam:title"), out, sizeof(out)));
    CHECK_STR(out, "Morning");

    // Empty/malformed array counts return false; non-empty arrays and scalar "0" still decode.
    CHECK(!media_bus_string("as 0", out, sizeof(out)));
    CHECK_STR(out, "");
    CHECK(!media_bus_string("as 00 \"xesam:title\"", out, sizeof(out)));
    CHECK_STR(out, "");
    CHECK(!media_bus_string("as \"xesam:title\"", out, sizeof(out)));
    CHECK_STR(out, "");
    CHECK(media_bus_string("as 1 \"Duo\" \"xesam:title\" s \"Morning\"", out, sizeof(out)));
    CHECK_STR(out, "Duo");
    CHECK(media_bus_string("as 2 \"First\" \"Second\"", out, sizeof(out)));
    CHECK_STR(out, "First");
    CHECK(media_bus_string("as 99999999999999999999999 \"Big\"", out, sizeof(out)));
    CHECK_STR(out, "Big");
    CHECK(media_bus_string("s \"0\"", out, sizeof(out)));
    CHECK_STR(out, "0");

    // End-to-end media_bus_row with a fake busctl: "as 0" leaves artist empty, "as 1" sets it.
    char tmp[] = "/tmp/sb-media-empty-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    char script[512], meta_file[512];
    snprintf(script, sizeof(script), "%s/busctl", tmp);
    snprintf(meta_file, sizeof(meta_file), "%s/meta", tmp);
    char body[1024];
    snprintf(body, sizeof(body),
        "#!/bin/sh\n"
        "if [ \"$2\" = \"list\" ]; then\n"
        "  printf 'org.mpris.MediaPlayer2.mpv 1 mpv u :1.1\\n'\n"
        "  exit 0\n"
        "fi\n"
        "if [ \"$2\" = \"get-property\" ]; then\n"
        "  case \"$6\" in\n"
        "    PlaybackStatus) printf 's \"Playing\"\\n' ;;\n"
        "    Position) printf 'x 0\\n' ;;\n"
        "    Metadata) /bin/cat '%s' ;;\n"
        "  esac\n"
        "fi\n", meta_file);
    write_exec_file(script, body);
    write_exec_file(meta_file,
        "a{sv} 3 \"mpris:trackid\" o \"/track/1\" \"xesam:artist\" as 0 \"xesam:title\" s \"Morning\"\n");

    const char *p = getenv("PATH");
    char *orig_path = strdup(p ? p : "/usr/bin:/bin");
    CHECK(orig_path != NULL);
    CHECK(setenv("PATH", tmp, 1) == 0);

    char row[2048], bus[MEDIA_NAME_MAX] = { 0 };
    char *f[12];
    CHECK(media_bus_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[4], "Morning");
    CHECK_STR(f[5], "");

    write_exec_file(meta_file,
        "a{sv} 3 \"mpris:trackid\" o \"/track/1\" \"xesam:artist\" as 1 \"Duo\" \"xesam:title\" s \"Morning\"\n");
    CHECK(media_bus_row("", row, sizeof(row), bus, sizeof(bus)));
    CHECK(split_tsv_row(row, f, 12u) == 11u);
    CHECK_STR(f[4], "Morning");
    CHECK_STR(f[5], "Duo");

    CHECK(setenv("PATH", orig_path, 1) == 0);
    free(orig_path);
    unlink(meta_file);
    unlink(script);
    rmdir(tmp);
}

static void test_dispatch_timeout_no_busctl_fallback(void) {
    char tmp[] = "/tmp/sb-media-to-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    char pctl[512], bctl[512], logp[512], modep[512];
    snprintf(pctl, sizeof(pctl), "%s/playerctl", tmp);
    snprintf(bctl, sizeof(bctl), "%s/busctl", tmp);
    snprintf(logp, sizeof(logp), "%s/calls.log", tmp);
    snprintf(modep, sizeof(modep), "%s/mode", tmp);

    char body[1024];
    snprintf(body, sizeof(body),
        "#!/bin/sh\n"
        "if [ \"$1\" = \"--all-players\" ]; then\n"
        "  printf 'Playing\\037slowplayer\\037slowplayer\\037Track 1\\n'\n"
        "  exit 0\n"
        "fi\n"
        "printf 'playerctl:%%s\\n' \"$*\" >> '%s'\n"
        "mode=$(/bin/cat '%s')\n"
        "case \"$mode\" in\n"
        "  slow) /bin/sleep 0.6; exit 0 ;;\n"
        "  fail) exit 1 ;;\n"
        "  ok)   exit 0 ;;\n"
        "esac\n", logp, modep);
    write_exec_file(pctl, body);

    snprintf(body, sizeof(body),
        "#!/bin/sh\n"
        "if [ \"$2\" = \"list\" ]; then\n"
        "  printf 'org.mpris.MediaPlayer2.slowplayer 1 slow u :1.1\\n'\n"
        "  exit 0\n"
        "fi\n"
        "if [ \"$2\" = \"get-property\" ]; then\n"
        "  case \"$6\" in\n"
        "    PlaybackStatus) printf 's \"Playing\"\\n' ;;\n"
        "    Metadata) printf 'a{sv} 1 \"xesam:title\" s \"Track 1\"\\n' ;;\n"
        "  esac\n"
        "  exit 0\n"
        "fi\n"
        "if [ \"$2\" = \"call\" ]; then\n"
        "  printf 'busctl:%%s\\n' \"$6\" >> '%s'\n"
        "  exit 0\n"
        "fi\n", logp);
    write_exec_file(bctl, body);

    const char *p = getenv("PATH");
    char *orig_path = strdup(p ? p : "/usr/bin:/bin");
    CHECK(orig_path != NULL);
    CHECK(setenv("PATH", tmp, 1) == 0);

    char buf[512];
    FILE *f;
    size_t n;

    // 1. Slow playerctl (>250 ms) times out: must NOT resend via busctl (#846).
    write_exec_file(modep, "slow");
    unlink(logp);
    CHECK(!media_dispatch_command(4u, "")); // Next
    CHECK(!media_dispatch_command(1u, "")); // PlayPause
    f = fopen(logp, "r");
    CHECK(f != NULL);
    n = fread(buf, 1, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';
    CHECK_STR(buf, "playerctl:--player=slowplayer next\nplayerctl:--player=slowplayer play-pause\n");

    // 2. Fast failing playerctl (exit 1) still falls back to busctl once.
    write_exec_file(modep, "fail");
    unlink(logp);
    CHECK(media_dispatch_command(4u, ""));
    f = fopen(logp, "r");
    CHECK(f != NULL);
    n = fread(buf, 1, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';
    CHECK_STR(buf, "playerctl:--player=slowplayer next\nbusctl:Next\n");

    // 3. Fast succeeding playerctl (exit 0) does not invoke busctl.
    write_exec_file(modep, "ok");
    unlink(logp);
    CHECK(media_dispatch_command(4u, ""));
    f = fopen(logp, "r");
    CHECK(f != NULL);
    n = fread(buf, 1, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';
    CHECK_STR(buf, "playerctl:--player=slowplayer next\n");

    // 4. Missing playerctl uses busctl once.
    unlink(pctl);
    unlink(logp);
    CHECK(media_dispatch_command(4u, ""));
    f = fopen(logp, "r");
    CHECK(f != NULL);
    n = fread(buf, 1, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';
    CHECK_STR(buf, "busctl:Next\n");

    CHECK(setenv("PATH", orig_path, 1) == 0);
    free(orig_path);
    unlink(logp);
    unlink(modep);
    unlink(bctl);
    rmdir(tmp);
}

int main(void) {
    test_octal_utf8();
    test_c_escapes_and_literals();
    test_invalid_utf8_and_truncation();
    test_tsv_safety_and_bus_row();
    test_empty_artist_array();
    test_playback_rate();
    test_playerctl_multi_instance();
    test_dispatch_timeout_no_busctl_fallback();
    printf("media_linux_test: PASS\n");
    return 0;
}
