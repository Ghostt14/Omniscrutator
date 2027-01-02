// Linux light/dark detection: portal and GSettings answers, the Dark default, and telling the panel
// once per change, including when it opens while the launch probe is still running.
//   clang -std=c11 -O2 -Wall -Wextra -Werror -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/theme_linux_test.c -lpthread -o .build/theme_linux_test && .build/theme_linux_test
#define _GNU_SOURCE
#include "os_linux_theme.h"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL: %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

static const char  *g_portal = NULL;    // what busctl prints; NULL when it fails
static const char  *g_gsettings = NULL; // what gsettings prints; NULL when it fails
static _Atomic bool g_hold = false;
static _Atomic int  g_posts = 0;
static _Atomic int  g_last = -1;

bool gui2_linux_has_cmd(const char *cmd) { return strcmp(cmd, "busctl") == 0 || strcmp(cmd, "gsettings") == 0; }

size_t gui2_linux_run_child(char *const argv[], const Gui2LinuxChildOpts *opts, char *out, size_t cap, int *out_exit_code) {
    CHECK(opts->timeout_ms > 0);
    while (atomic_load(&g_hold)) usleep(1000);
    const char *text = strcmp(argv[0], "busctl") == 0 ? g_portal : g_gsettings;
    *out_exit_code = text ? 0 : 1;
    return text ? (size_t)snprintf(out, cap, "%s", text) : 0u;
}

void gui2_linux_shell_post_menu(uint64_t host, int32_t a, int32_t b) {
    CHECK(host == 7u && a == SWITCHBLADE_MENU_APPEARANCE_CHANGED);
    atomic_store(&g_last, b);
    atomic_fetch_add(&g_posts, 1);
}

static void settle(void) {
    for (int i = 0; i < 2000 && atomic_load(&g_theme_busy); i++) usleep(1000);
    CHECK(!atomic_load(&g_theme_busy));
}

static bool probed_dark(const char *portal, const char *gsettings) {
    g_portal = portal;
    g_gsettings = gsettings;
    os_lin_theme_probe();
    settle();
    return atomic_load(&g_theme_dark);
}

int main(void) {
    CHECK(setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/dev/null", 1) == 0);
    // Launch on a light desktop: the answer is not in yet, so Dark stands and nothing waits for it.
    g_portal = "v v u 2\n";
    atomic_store(&g_hold, true);
    CHECK(os_lin_theme_at_launch());
    gui2_linux_theme_refresh(7u); // the panel opens while that probe is still running
    CHECK(atomic_load(&g_posts) == 0);
    atomic_store(&g_hold, false);
    settle();
    CHECK(atomic_load(&g_posts) == 1 && atomic_load(&g_last) == 0);

    // No change, no message. A change arrives once.
    gui2_linux_theme_refresh(7u);
    settle();
    CHECK(atomic_load(&g_posts) == 1);
    g_portal = "v v u 1\n";
    gui2_linux_theme_refresh(7u);
    settle();
    CHECK(atomic_load(&g_posts) == 2 && atomic_load(&g_last) == 1);

    CHECK(!probed_dark("v v u 2\n", NULL) && probed_dark("v v u 1\n", "'prefer-light'\n"));
    CHECK(!probed_dark(NULL, "'prefer-light'\n") && probed_dark(NULL, "'prefer-dark'\n"));
    CHECK(!probed_dark("v v u 0\n", "'prefer-light'\n"));
    CHECK(probed_dark("v v u 0\n", "'default'\n") && probed_dark(NULL, NULL) && probed_dark("garbage", ""));
    CHECK(!probed_dark("(<<uint32 2>>,)\n", NULL)); // gdbus spelling
    printf("ALL PASS\n");
    return 0;
}
