// Tests for libs/switchblade_host/mac/summon_keys_core.h: scripted summons, a randomized check
// against a reference model, and a two-thread run (tap thread vs main thread) for TSan.
// Run with scripts/test-summon-keys.sh.
#include "../libs/switchblade_host/mac/summon_keys_core.h"
#include "../libs/switchblade_host/mac/tap_guard.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS 1000000uLL
#define KEY_SPACE 49u
#define KEY_ESC 53u
#define KEY_A 0u
#define KEY_S 1u
#define KEY_D 2u

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

// ---------------------------------------------------------------------------------------------
// A tiny world around the core: where each event ended up.

enum { DEST_NONE, DEST_ORIGIN, DEST_PANEL, DEST_DROPPED };

typedef struct {
    SkCore core;
    bool panel_visible, panel_key, app_active, secure;
    uint64_t now;
    uintptr_t next_id;
    // Per event id: where it went and in which order.
    int dest[8192];
    uint32_t order[8192];
    uint32_t seq;
    uint32_t to_panel[8192], n_panel;
    uint32_t to_origin[8192], n_origin;
    uint32_t started, canceled, spills;
    bool held[8192]; // the core swallowed it
} World;

static void world_init(World *w) {
    memset(w, 0, sizeof(*w));
    sk_init(&w->core);
    sk_arm(&w->core, KEY_SPACE, SK_MOD_CMD);
    w->now = 1000 * MS;
    w->next_id = 1;
}

static void land(World *w, uintptr_t id, int dest) {
    assert(id < 8192);
    // Exactly once: an event never lands twice.
    CHECK(w->dest[id] == DEST_NONE);
    w->dest[id] = dest;
    w->order[id] = w->seq++;
    if (dest == DEST_PANEL) w->to_panel[w->n_panel++] = (uint32_t)id;
    if (dest == DEST_ORIGIN) w->to_origin[w->n_origin++] = (uint32_t)id;
}

static void drain(World *w, int dest) {
    uintptr_t id;
    while (sk_take(&w->core, &id)) land(w, id, dest);
}

static void plan(World *w) {
    switch (sk_plan(&w->core, w->now, w->panel_visible, w->panel_key, w->app_active)) {
    case SK_PLAN_NONE:
    case SK_PLAN_WAIT:
        break;
    case SK_PLAN_DELIVER:
    case SK_PLAN_DELIVER_FINISH:
        drain(w, DEST_PANEL);
        break;
    case SK_PLAN_REPOST_FINISH:
        // Reposted keys reach whatever has focus now.
        drain(w, w->panel_key && w->app_active ? DEST_PANEL : DEST_ORIGIN);
        break;
    }
}

// Where a passed-through event goes: macOS routes keys to the active app's key window.
static int system_dest(const World *w) {
    return (w->app_active && w->panel_key) ? DEST_PANEL : DEST_ORIGIN;
}

static uintptr_t feed(World *w, SkInputKind kind, uint16_t key, uint32_t mods, bool repeat, bool synthetic) {
    uintptr_t id = w->next_id++;
    SkInput in = { .kind = kind, .keycode = key, .mods = mods, .autorepeat = repeat, .synthetic = synthetic, .t_ns = w->now };
    uint32_t fx = 0;
    SkVerdict v = sk_on_input(&w->core, &in, w->panel_visible, w->secure, id, &fx);
    if (fx & SK_FX_STARTED) w->started++;
    if (fx & SK_FX_CANCELED) { w->canceled++; drain(w, DEST_DROPPED); }
    if (fx & SK_FX_SPILL) {
        w->spills++;
        CHECK(v == SK_SWALLOW);
        drain(w, DEST_ORIGIN);
        land(w, id, DEST_ORIGIN);
        return id;
    }
    w->held[id] = v == SK_SWALLOW;
    if (v == SK_PASS) {
        land(w, id, system_dest(w));
    } else if (fx & SK_FX_PUMP) {
        plan(w);
    }
    if (fx & SK_FX_PUMP && v == SK_PASS) plan(w);
    return id;
}

static uintptr_t down(World *w, uint16_t key) { return feed(w, SK_IN_KEY_DOWN, key, 0, false, false); }
static uintptr_t up(World *w, uint16_t key) { return feed(w, SK_IN_KEY_UP, key, 0, false, false); }
static uintptr_t tap(World *w, uint16_t key) { uintptr_t d = down(w, key); up(w, key); return d; }
static void hotkey(World *w) {
    feed(w, SK_IN_FLAGS, 55, SK_MOD_CMD, false, false);
    feed(w, SK_IN_KEY_DOWN, KEY_SPACE, SK_MOD_CMD, false, false);
    feed(w, SK_IN_KEY_UP, KEY_SPACE, SK_MOD_CMD, false, false);
    feed(w, SK_IN_FLAGS, 55, 0, false, false);
}
static void show(World *w) { w->panel_visible = true; plan(w); }
static void become_key(World *w) { w->panel_key = true; plan(w); }
static void activate(World *w) { w->app_active = true; plan(w); }
// A non-activating key panel owns the keyboard without its app ever becoming active:
// summon_keys_mac.m reports key as active for it, so both flip in one step.
static void become_key_nonactivating(World *w) { w->panel_key = true; w->app_active = true; plan(w); }
static void hide(World *w) {
    w->panel_visible = w->panel_key = w->app_active = false;
    if (sk_cancel(&w->core)) drain(w, DEST_DROPPED);
}

static bool before(const World *w, uintptr_t a, uintptr_t b) { return w->order[a] < w->order[b]; }

// ---------------------------------------------------------------------------------------------
// Scripted summons.

static void test_slow_activation_keeps_every_key_in_order(void) {
    World w; world_init(&w);
    hotkey(&w);
    CHECK(w.started == 1 && w.core.capturing);
    uintptr_t s = tap(&w, KEY_S), a = tap(&w, KEY_A), f = tap(&w, KEY_D);
    CHECK(w.dest[s] == DEST_NONE && w.dest[a] == DEST_NONE && w.dest[f] == DEST_NONE);
    w.now += 300 * MS;
    show(&w);
    CHECK(w.n_panel == 0);
    become_key(&w);
    // Delivered to the panel as soon as it is key, before macOS finished activating Switchblade.
    CHECK(w.dest[s] == DEST_PANEL && w.dest[a] == DEST_PANEL && w.dest[f] == DEST_PANEL);
    CHECK(before(&w, s, a) && before(&w, a, f));
    CHECK(w.n_panel == 6); // three downs, three ups
    CHECK(w.core.capturing);
    uintptr_t g = tap(&w, KEY_A);
    CHECK(w.dest[g] == DEST_PANEL);
    activate(&w);
    CHECK(!w.core.capturing);
    uintptr_t h = tap(&w, KEY_S);
    CHECK(w.dest[h] == DEST_PANEL);
    CHECK(w.n_origin == 4); // only the hotkey's own flags and space down/up
}

static void test_hotkey_and_modifiers_always_pass(void) {
    World w; world_init(&w);
    hotkey(&w);
    for (uint32_t i = 1; i < w.next_id; i++) CHECK(w.dest[i] == DEST_ORIGIN);
    uintptr_t fl = feed(&w, SK_IN_FLAGS, 56, SK_MOD_SHIFT, false, false);
    CHECK(w.dest[fl] == DEST_ORIGIN);
    uintptr_t synth = feed(&w, SK_IN_KEY_DOWN, KEY_A, 0, false, true);
    CHECK(w.dest[synth] == DEST_ORIGIN);
    uintptr_t m = feed(&w, SK_IN_MOUSE_DOWN, 0, 0, false, false);
    CHECK(w.dest[m] == DEST_ORIGIN);
}

static void test_no_capture_when_idle_or_disarmed_or_visible_or_secure(void) {
    World w; world_init(&w);
    uintptr_t a = tap(&w, KEY_A);
    CHECK(w.dest[a] == DEST_ORIGIN && w.started == 0);

    world_init(&w);
    w.panel_visible = true; w.panel_key = true; w.app_active = true;
    hotkey(&w); // hides the panel: nothing to capture
    CHECK(w.started == 0);

    world_init(&w);
    w.secure = true;
    hotkey(&w);
    CHECK(w.started == 0);
    a = tap(&w, KEY_A);
    CHECK(w.dest[a] == DEST_ORIGIN);

    world_init(&w);
    sk_arm(&w.core, SK_NO_KEY, 0);
    hotkey(&w);
    CHECK(w.started == 0);

    // A different modifier set is not the hotkey.
    world_init(&w);
    feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, SK_MOD_OPT, false, false);
    feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, SK_MOD_CMD | SK_MOD_SHIFT, false, false);
    feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, 0, false, false);
    CHECK(w.started == 0);

    // Opt+Space arms on Opt alone.
    world_init(&w);
    sk_arm(&w.core, KEY_SPACE, SK_MOD_OPT);
    feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, SK_MOD_OPT, false, false);
    CHECK(w.started == 1);

    // Out-of-range keycodes never arm.
    world_init(&w);
    sk_arm(&w.core, 200, SK_MOD_CMD);
    CHECK(!w.core.armed);
}

static void test_second_hotkey_drops_held_keys_and_lets_later_keys_through(void) {
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t a = tap(&w, KEY_A);
    hotkey(&w);
    CHECK(w.canceled == 1 && !w.core.capturing);
    CHECK(w.dest[a] == DEST_DROPPED);
    uintptr_t b = tap(&w, KEY_D);
    CHECK(w.dest[b] == DEST_ORIGIN);
    // The panel the first press staged now hides; nothing is left to drop.
    hide(&w);
    CHECK(w.canceled == 1);
}

static void test_hide_before_key_drops_held_keys(void) {
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t esc = tap(&w, KEY_ESC);
    show(&w);
    hide(&w);
    CHECK(w.dest[esc] == DEST_DROPPED);
    uintptr_t a = tap(&w, KEY_A);
    CHECK(w.dest[a] == DEST_ORIGIN);
}

static void test_escape_typed_early_reaches_the_panel(void) {
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t esc = tap(&w, KEY_ESC);
    show(&w); become_key(&w); activate(&w);
    CHECK(w.dest[esc] == DEST_PANEL);
}

static void test_panel_never_key_posts_keys_back_after_soft_deadline(void) {
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t a = tap(&w, KEY_A), s = tap(&w, KEY_S);
    w.now += SK_SOFT_NS - 1;
    plan(&w);
    CHECK(w.core.capturing && w.dest[a] == DEST_NONE);
    w.now += 1;
    plan(&w);
    CHECK(!w.core.capturing);
    CHECK(w.dest[a] == DEST_ORIGIN && w.dest[s] == DEST_ORIGIN && before(&w, a, s));
    uintptr_t d = tap(&w, KEY_D);
    CHECK(w.dest[d] == DEST_ORIGIN && before(&w, s, d));
}

static void test_shown_panel_gets_longer_to_take_focus(void) {
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t a = tap(&w, KEY_A);
    w.now += 50 * MS;
    show(&w);
    w.now += SK_SOFT_NS;
    plan(&w);
    CHECK(w.core.capturing && w.dest[a] == DEST_NONE);
    w.now += SK_HARD_NS - SK_SOFT_NS - 50 * MS - 1;
    plan(&w);
    CHECK(w.core.capturing);
    w.now += 1;
    plan(&w);
    CHECK(!w.core.capturing && w.dest[a] == DEST_ORIGIN);

    // Taking focus late but in time still delivers everything.
    world_init(&w);
    hotkey(&w);
    a = tap(&w, KEY_A);
    show(&w);
    w.now += SK_HARD_NS - 1;
    become_key(&w); activate(&w);
    CHECK(w.dest[a] == DEST_PANEL);
}

static void test_nonactivating_panel_finishes_capture_on_key(void) {
    World w; world_init(&w);
    hotkey(&w);
    CHECK(w.started == 1 && w.core.capturing);
    uintptr_t c = tap(&w, KEY_S), a = tap(&w, KEY_A), l = tap(&w, KEY_D);
    CHECK(w.dest[c] == DEST_NONE && w.dest[a] == DEST_NONE && w.dest[l] == DEST_NONE);
    w.now += 40 * MS;
    show(&w);
    CHECK(w.n_panel == 0 && w.core.capturing);
    become_key_nonactivating(&w);
    // Key alone delivers and ends the capture: nothing waits for an activation that never comes.
    CHECK(w.dest[c] == DEST_PANEL && w.dest[a] == DEST_PANEL && w.dest[l] == DEST_PANEL);
    CHECK(before(&w, c, a) && before(&w, a, l));
    CHECK(w.n_panel == 6);
    CHECK(!w.core.capturing);
    uintptr_t later = tap(&w, KEY_A);
    CHECK(w.dest[later] == DEST_PANEL && !w.held[later]);
    CHECK(w.n_origin == 4); // only the hotkey's own flags and space down/up

    // Shown but never key: held keys still go back to the app in order at SK_HARD_NS.
    world_init(&w);
    hotkey(&w);
    uintptr_t x = tap(&w, KEY_A), y = tap(&w, KEY_S);
    w.now += 40 * MS;
    show(&w);
    w.now += SK_HARD_NS - 40 * MS - 1;
    plan(&w);
    CHECK(w.core.capturing && w.dest[x] == DEST_NONE);
    w.now += 1;
    plan(&w);
    CHECK(!w.core.capturing);
    CHECK(w.dest[x] == DEST_ORIGIN && w.dest[y] == DEST_ORIGIN && before(&w, x, y));
}

static void test_click_ends_capture(void) {
    // Not key yet: keys go back where focus is.
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t a = tap(&w, KEY_A);
    feed(&w, SK_IN_MOUSE_DOWN, 0, 0, false, false);
    CHECK(!w.core.capturing && w.dest[a] == DEST_ORIGIN);

    // Key in-app: the click finishes delivery to the panel.
    world_init(&w);
    hotkey(&w);
    show(&w); become_key(&w);
    a = tap(&w, KEY_A);
    CHECK(w.dest[a] == DEST_PANEL);
    feed(&w, SK_IN_MOUSE_DOWN, 0, 0, false, false);
    CHECK(!w.core.capturing);
}

static void test_tap_disabled_ends_capture(void) {
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t a = tap(&w, KEY_A);
    feed(&w, SK_IN_TAP_DISABLED, 0, 0, false, false);
    CHECK(!w.core.capturing && w.dest[a] == DEST_ORIGIN);

    world_init(&w);
    hotkey(&w);
    a = down(&w, KEY_A);
    show(&w); w.panel_key = true;
    feed(&w, SK_IN_TAP_DISABLED, 0, 0, false, false);
    CHECK(!w.core.capturing && w.dest[a] == DEST_PANEL);
}

static void test_key_held_across_the_hotkey_stays_with_its_app(void) {
    World w; world_init(&w);
    uintptr_t d0 = down(&w, KEY_D); // held before the hotkey
    hotkey(&w);
    uintptr_t rep = feed(&w, SK_IN_KEY_DOWN, KEY_D, 0, true, false);
    uintptr_t u = up(&w, KEY_D);
    CHECK(w.dest[d0] == DEST_ORIGIN && w.dest[rep] == DEST_ORIGIN && w.dest[u] == DEST_ORIGIN);
    // The hotkey's space key-up and its repeats pass too.
    world_init(&w);
    feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, SK_MOD_CMD, false, false);
    uintptr_t srep = feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, SK_MOD_CMD, true, false);
    uintptr_t sup = feed(&w, SK_IN_KEY_UP, KEY_SPACE, SK_MOD_CMD, false, false);
    CHECK(w.dest[srep] == DEST_ORIGIN && w.dest[sup] == DEST_ORIGIN);
    // A fresh press of a key held before capture is the user's again: it is held.
    world_init(&w);
    down(&w, KEY_D);
    hotkey(&w);
    up(&w, KEY_D);
    uintptr_t again = down(&w, KEY_D);
    CHECK(w.dest[again] == DEST_NONE);
}

static void test_held_key_repeats_and_key_up_follow_their_down(void) {
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t d = down(&w, KEY_A);
    uintptr_t r1 = feed(&w, SK_IN_KEY_DOWN, KEY_A, 0, true, false);
    uintptr_t r2 = feed(&w, SK_IN_KEY_DOWN, KEY_A, 0, true, false);
    show(&w); become_key(&w); activate(&w);
    CHECK(w.dest[d] == DEST_PANEL && w.dest[r1] == DEST_PANEL && w.dest[r2] == DEST_PANEL);
    // Capture is over; the key-up travels through macOS to the now-active panel.
    uintptr_t u = up(&w, KEY_A);
    CHECK(w.dest[u] == DEST_PANEL);
}

static void test_key_up_without_held_down_passes(void) {
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t u = up(&w, KEY_S);
    CHECK(w.dest[u] == DEST_ORIGIN);
    // A held key's one key-up is held; a stray second one is not.
    uintptr_t d = down(&w, KEY_A), u1 = up(&w, KEY_A), u2 = up(&w, KEY_A);
    CHECK(w.dest[d] == DEST_NONE && w.dest[u1] == DEST_NONE && w.dest[u2] == DEST_ORIGIN);
}

static void test_holding_the_hotkey_does_not_cancel(void) {
    World w; world_init(&w);
    feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, SK_MOD_CMD, false, false);
    for (int i = 0; i < 5; i++) feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, SK_MOD_CMD, true, false);
    CHECK(w.core.capturing && w.canceled == 0);
    feed(&w, SK_IN_KEY_UP, KEY_SPACE, SK_MOD_CMD, false, false);
    uintptr_t a = tap(&w, KEY_A);
    CHECK(w.dest[a] == DEST_NONE);
}

static void test_hung_main_thread_spills_from_the_tap(void) {
    World w; world_init(&w);
    hotkey(&w);
    // Main never plans (hung): no show, no plan on the pump.
    SkInput in = { .kind = SK_IN_KEY_DOWN, .keycode = KEY_A, .t_ns = w.now };
    uint32_t fx;
    CHECK(sk_on_input(&w.core, &in, false, false, 900, &fx) == SK_SWALLOW && fx == SK_FX_PUMP);
    w.now += SK_HARD_NS;
    uintptr_t b = down(&w, KEY_S);
    CHECK(w.spills == 1 && !w.core.capturing);
    CHECK(w.dest[900 % 8192] == DEST_ORIGIN && w.dest[b] == DEST_ORIGIN && before(&w, 900, b));
    uintptr_t c = up(&w, KEY_S);
    CHECK(w.dest[c] == DEST_ORIGIN);
}

static void test_buffer_full_spills_in_order(void) {
    World w; world_init(&w);
    hotkey(&w);
    uintptr_t first = 0, last = 0;
    for (uint32_t i = 0; i < SK_CAP; i++) {
        uintptr_t id = feed(&w, SK_IN_KEY_DOWN, (uint16_t)(i % 40u), 0, false, false);
        if (i == 0) first = id;
        CHECK(w.dest[id] == DEST_NONE);
    }
    last = feed(&w, SK_IN_KEY_DOWN, KEY_A, 0, false, false);
    CHECK(w.spills == 1);
    CHECK(w.n_origin == 4 + SK_CAP + 1);
    CHECK(before(&w, first, last));
    for (uint32_t i = 5; i < w.n_origin; i++) CHECK(w.to_origin[i - 1] < w.to_origin[i]);
}

static void test_delivered_keys_never_fill_the_buffer(void) {
    World w; world_init(&w);
    hotkey(&w);
    show(&w); become_key(&w);
    for (uint32_t i = 0; i < 4 * SK_CAP; i++) tap(&w, (uint16_t)(i % 40u));
    CHECK(w.spills == 0 && w.core.capturing && sk_pending(&w.core) == 0);
    CHECK(w.n_panel == 8 * SK_CAP);
}

static void test_capture_has_a_hard_ceiling(void) {
    World w; world_init(&w);
    hotkey(&w);
    show(&w); become_key(&w); // key in-app but activation never finishes
    w.now += SK_MAX_NS;
    uintptr_t a = down(&w, KEY_A);
    CHECK(!w.core.capturing && w.dest[a] == DEST_ORIGIN);
}

static void test_compaction_keeps_order(void) {
    SkCore c; sk_init(&c);
    for (uintptr_t i = 0; i < SK_CAP; i++) sk_push(&c, i, 0);
    uintptr_t out;
    for (uintptr_t i = 0; i < 10; i++) { CHECK(sk_take(&c, &out) && out == i); }
    sk_push(&c, 9999, 0);
    CHECK(sk_pending(&c) == SK_CAP - 9);
    for (uintptr_t i = 10; i < SK_CAP; i++) { CHECK(sk_take(&c, &out) && out == i); }
    CHECK(sk_take(&c, &out) && out == 9999);
    CHECK(!sk_take(&c, &out));
}

static void test_set_last_payload_and_drop_last(void) {
    SkCore c; sk_init(&c);
    sk_push(&c, 0, 10);
    sk_set_last_payload(&c, 42);
    sk_push(&c, 0, 20);
    sk_drop_last(&c);
    CHECK(sk_pending(&c) == 1 && c.held_total == 1);
    uintptr_t out = 0;
    CHECK(sk_take(&c, &out) && out == 42);
    CHECK(!sk_take(&c, &out));
}

static void test_cmd_tab_off_by_default_and_roundtrip(void) {
    SkCore c; sk_init(&c);
    uint32_t fx = 0;
    SkInput tab_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_TAB, .mods = SK_MOD_CMD, .t_ns = 100 };
    // Off by default: Cmd+Tab passes untouched.
    CHECK(sk_on_input(&c, &tab_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);

    // Enable opt-in Cmd+Tab switcher.
    sk_set_cmd_tab(&c, true, true);
    // Secure input bypasses interception.
    CHECK(sk_on_input(&c, &tab_dn, false, true, 0, &fx) == SK_PASS && fx == SK_FX_NONE && !c.cmd_tab_active);

    // Normal Cmd+Tab swallows Tab and fires NEXT, without pushing into payload[].
    CHECK(sk_on_input(&c, &tab_dn, false, false, 0, &fx) == SK_SWALLOW);
    CHECK((fx & SK_FX_CMD_TAB_NEXT) && (fx & SK_FX_CMD_TAB_SWALLOW) && c.cmd_tab_active && sk_pending(&c) == 0);

    // Matching Tab key-up is swallowed cleanly.
    SkInput tab_up = { .kind = SK_IN_KEY_UP, .keycode = SK_KEY_TAB, .mods = SK_MOD_CMD, .t_ns = 120 };
    CHECK(sk_on_input(&c, &tab_up, false, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_SWALLOW));

    // Cmd+Shift+Tab steps backward; autorepeat is allowed.
    SkInput stab_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_TAB, .mods = SK_MOD_CMD | SK_MOD_SHIFT, .autorepeat = true, .t_ns = 140 };
    CHECK(sk_on_input(&c, &stab_dn, false, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_PREV));

    // Releasing Cmd emits COMMIT and ends the gesture.
    SkInput cmd_up = { .kind = SK_IN_FLAGS, .keycode = 55, .mods = 0, .t_ns = 160 };
    CHECK(sk_on_input(&c, &cmd_up, true, false, 0, &fx) == SK_PASS && (fx & SK_FX_CMD_TAB_COMMIT) && !c.cmd_tab_active);

    // Another Cmd release when idle does NOT re-emit COMMIT.
    CHECK(sk_on_input(&c, &cmd_up, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);

    // Cmd+` opens same-app switcher, and Esc cancels without committing on later Cmd release.
    SkInput grave_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_GRAVE, .mods = SK_MOD_CMD, .t_ns = 200 };
    CHECK(sk_on_input(&c, &grave_dn, false, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_APP) && c.cmd_tab_active);
    SkInput esc_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_ESCAPE, .mods = SK_MOD_CMD, .t_ns = 220 };
    CHECK(sk_on_input(&c, &esc_dn, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_CANCEL) && !c.cmd_tab_active);
    SkInput esc_up = { .kind = SK_IN_KEY_UP, .keycode = SK_KEY_ESCAPE, .mods = SK_MOD_CMD, .t_ns = 230 };
    CHECK(sk_on_input(&c, &esc_up, false, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_SWALLOW));
    CHECK(sk_on_input(&c, &cmd_up, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);

    // Mouse click disarms Cmd-release commit.
    CHECK(sk_on_input(&c, &tab_dn, false, false, 0, &fx) == SK_SWALLOW && c.cmd_tab_active);
    SkInput click = { .kind = SK_IN_MOUSE_DOWN, .t_ns = 260 };
    CHECK(sk_on_input(&c, &click, true, false, 0, &fx) == SK_PASS && !c.cmd_tab_active);
    CHECK(sk_on_input(&c, &cmd_up, true, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);

    // Disabling returns to full passthrough.
    sk_set_cmd_tab(&c, false, false);
    CHECK(sk_on_input(&c, &tab_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);
}

static void test_cmd_tab_arrows_step_and_preserve_same_app(void) {
    SkCore c; sk_init(&c);
    uint32_t fx = 0;
    sk_set_cmd_tab(&c, true, true);
    SkInput down_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_DOWN, .mods = SK_MOD_CMD, .t_ns = 10 };
    SkInput down_up = { .kind = SK_IN_KEY_UP, .keycode = SK_KEY_DOWN, .mods = SK_MOD_CMD, .t_ns = 20 };
    SkInput up_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_UP, .mods = SK_MOD_CMD, .autorepeat = true, .t_ns = 30 };
    SkInput up_up = { .kind = SK_IN_KEY_UP, .keycode = SK_KEY_UP, .mods = SK_MOD_CMD, .t_ns = 40 };
    // Idle: Cmd+Up/Down pass through untouched.
    CHECK(sk_on_input(&c, &down_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);
    CHECK(sk_on_input(&c, &up_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);

    // Held Cmd+Tab: Cmd+Down/Up step forward/backward and swallow matching key-ups.
    SkInput tab_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_TAB, .mods = SK_MOD_CMD, .t_ns = 50 };
    CHECK(sk_on_input(&c, &tab_dn, false, false, 0, &fx) == SK_SWALLOW && c.cmd_tab_active && !c.cmd_tab_same_app);
    CHECK(sk_on_input(&c, &down_dn, false, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_NEXT) && (fx & SK_FX_CMD_TAB_SWALLOW));
    CHECK(sk_on_input(&c, &down_up, false, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_SWALLOW));
    CHECK(sk_on_input(&c, &up_dn, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_PREV) && (fx & SK_FX_CMD_TAB_SWALLOW));
    CHECK(sk_on_input(&c, &up_up, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_SWALLOW));
    CHECK(sk_pending(&c) == 0);

    // Extra modifiers (e.g. Cmd+Opt+Down for PageDown) and secure input pass through.
    SkInput opt_down = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_DOWN, .mods = SK_MOD_CMD | SK_MOD_OPT, .t_ns = 60 };
    SkInput shift_down = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_DOWN, .mods = SK_MOD_CMD | SK_MOD_SHIFT, .t_ns = 70 };
    CHECK(sk_on_input(&c, &opt_down, true, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);
    CHECK(sk_on_input(&c, &shift_down, true, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);
    CHECK(sk_on_input(&c, &down_dn, true, true, 0, &fx) == SK_PASS && fx == SK_FX_NONE);

    // Switching to Cmd+` keeps Cmd+Down/Up in same-app mode; switching back to Cmd+Tab exits it.
    SkInput grave_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_GRAVE, .mods = SK_MOD_CMD, .t_ns = 80 };
    CHECK(sk_on_input(&c, &grave_dn, true, false, 0, &fx) == SK_SWALLOW && c.cmd_tab_same_app);
    CHECK(sk_on_input(&c, &down_dn, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_APP));
    CHECK(sk_on_input(&c, &up_dn, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_APP_PREV));
    CHECK(sk_on_input(&c, &tab_dn, true, false, 0, &fx) == SK_SWALLOW && !c.cmd_tab_same_app);
    CHECK(sk_on_input(&c, &down_dn, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_NEXT));

    // Releasing Cmd commits and returns Cmd+Down to passthrough.
    SkInput cmd_up = { .kind = SK_IN_FLAGS, .keycode = 55, .mods = 0, .t_ns = 90 };
    CHECK(sk_on_input(&c, &cmd_up, true, false, 0, &fx) == SK_PASS && (fx & SK_FX_CMD_TAB_COMMIT) && !c.cmd_tab_active);
    CHECK(sk_on_input(&c, &down_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);
}

static void test_cmd_grave_passthrough_when_disabled(void) {
    SkCore c; sk_init(&c);
    uint32_t fx = 0;
    SkInput tab_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_TAB, .mods = SK_MOD_CMD, .t_ns = 10 };
    SkInput tab_up = { .kind = SK_IN_KEY_UP, .keycode = SK_KEY_TAB, .mods = SK_MOD_CMD, .t_ns = 20 };
    SkInput stab_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_TAB, .mods = SK_MOD_CMD | SK_MOD_SHIFT, .t_ns = 30 };
    SkInput grave_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_GRAVE, .mods = SK_MOD_CMD, .t_ns = 40 };
    SkInput grave_up = { .kind = SK_IN_KEY_UP, .keycode = SK_KEY_GRAVE, .mods = SK_MOD_CMD, .t_ns = 50 };
    SkInput sgrave_dn = { .kind = SK_IN_KEY_DOWN, .keycode = SK_KEY_GRAVE, .mods = SK_MOD_CMD | SK_MOD_SHIFT, .t_ns = 60 };
    SkInput sgrave_up = { .kind = SK_IN_KEY_UP, .keycode = SK_KEY_GRAVE, .mods = SK_MOD_CMD | SK_MOD_SHIFT, .t_ns = 70 };
    SkInput cmd_up = { .kind = SK_IN_FLAGS, .keycode = 55, .mods = 0, .t_ns = 80 };

    // grave=true without enabled=true keeps both Cmd+Tab and Cmd+` disabled.
    sk_set_cmd_tab(&c, false, true);
    CHECK(!c.cmd_tab_enabled && !c.cmd_grave_enabled);
    CHECK(sk_on_input(&c, &tab_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);
    CHECK(sk_on_input(&c, &grave_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);

    // Cmd+Tab on, Cmd+` off: standalone Cmd+` and Cmd+Shift+` pass straight through to macOS.
    sk_set_cmd_tab(&c, true, false);
    CHECK(c.cmd_tab_enabled && !c.cmd_grave_enabled);
    CHECK(sk_on_input(&c, &grave_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE && !c.cmd_tab_active);
    CHECK(sk_on_input(&c, &grave_up, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);
    CHECK(sk_on_input(&c, &sgrave_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE && !c.cmd_tab_active);
    CHECK(sk_on_input(&c, &sgrave_up, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);
    CHECK(sk_on_input(&c, &cmd_up, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);

    // Cmd+Tab and Cmd+Shift+Tab remain intercepted.
    CHECK(sk_on_input(&c, &tab_dn, false, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_NEXT) && c.cmd_tab_active);
    CHECK(sk_on_input(&c, &tab_up, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_SWALLOW));
    CHECK(sk_on_input(&c, &stab_dn, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_PREV));
    CHECK(sk_on_input(&c, &tab_up, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_SWALLOW));

    // While the Cmd+Tab overlay is already open, ` and Shift+` stay in the active hold instead of leaking.
    CHECK(sk_on_input(&c, &grave_dn, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_APP) && c.cmd_tab_same_app);
    CHECK(sk_on_input(&c, &grave_up, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_SWALLOW));
    CHECK(sk_on_input(&c, &sgrave_dn, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_APP_PREV) && c.cmd_tab_same_app);
    CHECK(sk_on_input(&c, &sgrave_up, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_SWALLOW));

    // Releasing Cmd commits and returns standalone Cmd+` to passthrough.
    CHECK(sk_on_input(&c, &cmd_up, true, false, 0, &fx) == SK_PASS && (fx & SK_FX_CMD_TAB_COMMIT) && !c.cmd_tab_active);
    CHECK(sk_on_input(&c, &grave_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE && !c.cmd_tab_active);
    CHECK(sk_on_input(&c, &grave_up, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);

    // Turning grave off mid-hold still swallows the matching key-up for an already-swallowed key-down.
    sk_set_cmd_tab(&c, true, true);
    CHECK(sk_on_input(&c, &grave_dn, false, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_APP) && c.cmd_tab_active);
    sk_set_cmd_tab(&c, true, false);
    CHECK(sk_on_input(&c, &grave_up, true, false, 0, &fx) == SK_SWALLOW && (fx & SK_FX_CMD_TAB_SWALLOW));
    CHECK(sk_on_input(&c, &cmd_up, true, false, 0, &fx) == SK_PASS && (fx & SK_FX_CMD_TAB_COMMIT) && !c.cmd_tab_active);
    CHECK(sk_on_input(&c, &grave_dn, false, false, 0, &fx) == SK_PASS && fx == SK_FX_NONE);
}
static void test_stats(void) {
    World w; world_init(&w);
    hotkey(&w);
    uint64_t t0 = w.now;
    tap(&w, KEY_A);
    w.now += 40 * MS;
    show(&w); become_key(&w);
    CHECK(w.core.first_delivery_ns - t0 == 40 * MS);
    CHECK(w.core.held_total == 2 && w.core.gen == 1);
    w.now += 10 * MS;
    tap(&w, KEY_S);
    CHECK(w.core.first_delivery_ns - t0 == 40 * MS && w.core.held_total == 4);
}

// ---------------------------------------------------------------------------------------------
// Randomized: drive the world with random events and check invariants on every step.

static uint64_t rng = 0x9E3779B97F4A7C15uLL;
static uint32_t rnd(uint32_t n) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (uint32_t)(rng % n);
}

static void test_randomized(void) {
    for (int round = 0; round < 3000; round++) {
        World w; world_init(&w);
        if (rnd(4) == 0) sk_arm(&w.core, KEY_SPACE, SK_MOD_OPT);
        int steps = 20 + (int)rnd(200);
        bool physically_down[128] = {0};
        for (int i = 0; i < steps && w.next_id < 8000; i++) {
            uint32_t r = rnd(100);
            w.now += rnd(4) == 0 ? rnd(1500) * MS : rnd(30) * MS;
            if (r < 8) {
                feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, w.core.hot_mods, false, false);
            } else if (r < 45) {
                uint16_t k = (uint16_t)rnd(20);
                bool rep = physically_down[k] && rnd(3) == 0;
                feed(&w, SK_IN_KEY_DOWN, k, rnd(10) == 0 ? SK_MOD_SHIFT : 0, rep, rnd(30) == 0);
                physically_down[k] = true;
            } else if (r < 75) {
                uint16_t k = (uint16_t)rnd(20);
                if (k == KEY_SPACE) k = KEY_A;
                feed(&w, SK_IN_KEY_UP, k, 0, false, false);
                physically_down[k] = false;
            } else if (r < 78) {
                feed(&w, SK_IN_FLAGS, 55, rnd(2) ? SK_MOD_CMD : 0, false, false);
            } else if (r < 80) {
                feed(&w, SK_IN_MOUSE_DOWN, 0, 0, false, false);
            } else if (r < 81) {
                feed(&w, SK_IN_TAP_DISABLED, 0, 0, false, false);
            } else if (r < 86) {
                show(&w);
            } else if (r < 90) {
                if (w.panel_visible) become_key(&w);
            } else if (r < 94) {
                if (w.panel_key) activate(&w);
            } else if (r < 96) {
                hide(&w);
            } else {
                plan(&w);
            }
            // Never more than the buffer holds; nothing held while not capturing.
            CHECK(sk_pending(&w.core) <= SK_CAP);
            if (!w.core.capturing) CHECK(sk_pending(&w.core) == 0);
            // A plan past its deadline with the panel not key holds nothing.
            if (w.core.capturing && !w.panel_key && w.now - w.core.start_ns >= (w.panel_visible ? SK_HARD_NS : SK_SOFT_NS)) {
                plan(&w);
                CHECK(!w.core.capturing && sk_pending(&w.core) == 0);
            }
        }
        // End of the round: hide, which resolves everything.
        hide(&w);
        for (uintptr_t id = 1; id < w.next_id; id++) CHECK(w.dest[id] != DEST_NONE);
        // Held keys keep their order wherever they land, and so do keys macOS routed itself.
        // (Only the two kinds interleave: a key-up or repeat of a key held before the hotkey goes
        // straight to its app while keys typed after the hotkey wait.)
        for (int held = 0; held <= 1; held++) {
            uint32_t last_p = 0, last_o = 0;
            for (uint32_t i = 0; i < w.n_panel; i++) if (w.held[w.to_panel[i]] == held) { CHECK(w.to_panel[i] > last_p); last_p = w.to_panel[i]; }
            for (uint32_t i = 0; i < w.n_origin; i++) if (w.held[w.to_origin[i]] == held) { CHECK(w.to_origin[i] > last_o); last_o = w.to_origin[i]; }
        }
        if (failures) { fprintf(stderr, "randomized round %d failed\n", round); return; }
    }
}

// ---------------------------------------------------------------------------------------------
// Two threads, one lock, as summon_keys_mac.m runs it: the tap thread feeds keys, the main thread
// plans and shows/hides. Every swallowed payload must come back exactly once, in order.

typedef struct {
    pthread_mutex_t mu;
    SkCore core;
    bool panel_visible, panel_key, app_active;
    uint64_t now;
    int dest[200000];
    uint32_t seq[200000], next_seq;
    uint32_t last_panel_seq_id, last_origin_id;
    bool order_ok;
    atomic_int done;
} Shared;

static Shared sh;

static void sh_land(uintptr_t id, int dest) {
    if (sh.dest[id] != 0) sh.order_ok = false;
    sh.dest[id] = dest;
    if (dest == DEST_PANEL) { if (id < sh.last_panel_seq_id) sh.order_ok = false; sh.last_panel_seq_id = (uint32_t)id; }
    if (dest == DEST_ORIGIN) { if (id < sh.last_origin_id) sh.order_ok = false; sh.last_origin_id = (uint32_t)id; }
}

static void *tap_thread(void *arg) {
    (void)arg;
    uint64_t local_rng = 12345;
    for (uintptr_t id = 1; id < 200000; id++) {
        local_rng ^= local_rng << 13; local_rng ^= local_rng >> 7; local_rng ^= local_rng << 17;
        pthread_mutex_lock(&sh.mu);
        sh.now += 1 * MS;
        bool hk = local_rng % 50 == 0;
        SkInput in = {
            .kind = (local_rng >> 8) % 2 ? SK_IN_KEY_DOWN : SK_IN_KEY_UP,
            .keycode = hk ? KEY_SPACE : (uint16_t)((local_rng >> 16) % 20u),
            .mods = hk ? SK_MOD_CMD : 0,
            .t_ns = sh.now,
        };
        if (hk) in.kind = SK_IN_KEY_DOWN;
        if (!hk && in.keycode == KEY_SPACE) in.keycode = KEY_A;
        uint32_t fx;
        SkVerdict v = sk_on_input(&sh.core, &in, sh.panel_visible, false, id, &fx);
        uintptr_t out;
        if (fx & SK_FX_CANCELED) while (sk_take(&sh.core, &out)) sh_land(out, DEST_DROPPED);
        if (fx & SK_FX_SPILL) { while (sk_take(&sh.core, &out)) sh_land(out, DEST_ORIGIN); sh_land(id, DEST_ORIGIN); }
        else if (v == SK_PASS) sh_land(id, sh.app_active && sh.panel_key ? DEST_PANEL : DEST_ORIGIN);
        pthread_mutex_unlock(&sh.mu);
    }
    atomic_store(&sh.done, 1);
    return NULL;
}

static void *main_thread(void *arg) {
    (void)arg;
    uint64_t local_rng = 999;
    while (!atomic_load(&sh.done)) {
        local_rng ^= local_rng << 13; local_rng ^= local_rng >> 7; local_rng ^= local_rng << 17;
        pthread_mutex_lock(&sh.mu);
        uint32_t r = (uint32_t)(local_rng % 10);
        if (r == 0) { sh.panel_visible = true; }
        else if (r == 1 && sh.panel_visible) { sh.panel_key = true; }
        else if (r == 2 && sh.panel_key) { sh.app_active = true; }
        else if (r == 3) {
            sh.panel_visible = sh.panel_key = sh.app_active = false;
            uintptr_t out;
            if (sk_cancel(&sh.core)) while (sk_take(&sh.core, &out)) sh_land(out, DEST_DROPPED);
        }
        SkPlan p = sk_plan(&sh.core, sh.now, sh.panel_visible, sh.panel_key, sh.app_active);
        uintptr_t out;
        if (p == SK_PLAN_DELIVER || p == SK_PLAN_DELIVER_FINISH) while (sk_take(&sh.core, &out)) sh_land(out, DEST_PANEL);
        if (p == SK_PLAN_REPOST_FINISH) while (sk_take(&sh.core, &out)) sh_land(out, DEST_ORIGIN);
        pthread_mutex_unlock(&sh.mu);
    }
    return NULL;
}

static void test_two_threads(void) {
    memset(&sh, 0, sizeof(sh));
    pthread_mutex_init(&sh.mu, NULL);
    sk_init(&sh.core);
    sk_arm(&sh.core, KEY_SPACE, SK_MOD_CMD);
    sh.order_ok = true;
    sh.now = 1000 * MS;
    pthread_t a, b;
    pthread_create(&a, NULL, tap_thread, NULL);
    pthread_create(&b, NULL, main_thread, NULL);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    pthread_mutex_lock(&sh.mu);
    uintptr_t out;
    if (sk_cancel(&sh.core)) while (sk_take(&sh.core, &out)) sh_land(out, DEST_DROPPED);
    pthread_mutex_unlock(&sh.mu);
    for (uintptr_t id = 1; id < 200000; id++) CHECK(sh.dest[id] != 0);
    CHECK(sh.order_ok);
}

// ---------------------------------------------------------------------------------------------
// Hyperkey: the remapped key (F18) turns into ⌃⌥⌘ (optionally ⇧) while held.

#define KEY_F18 SK_KEY_F18
#define HYPER (SK_MOD_CMD | SK_MOD_OPT | SK_MOD_CTRL)

typedef struct {
    SkVerdict v;
    uint32_t fx;
} HkOut;

static HkOut hk_send(SkCore *c, SkInputKind kind, uint16_t key, uint32_t mods, bool repeat, uint64_t t, bool secure) {
    SkInput in = { .kind = kind, .keycode = key, .mods = mods, .autorepeat = repeat, .t_ns = t };
    HkOut o = { SK_PASS, 0u };
    o.v = sk_on_input(c, &in, false, secure, 0u, &o.fx);
    return o;
}

static void hk_core(SkCore *c, bool shift, SkQuick quick) {
    sk_init(c);
    sk_set_hyper(c, true, shift, quick);
}

static void test_hyper_off_by_default_and_f18_passes(void) {
    SkCore c;
    sk_init(&c);
    CHECK(!c.hyper_on);
    HkOut d = hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 1 * MS, false);
    HkOut k = hk_send(&c, SK_IN_KEY_DOWN, KEY_A, 0, false, 2 * MS, false);
    HkOut u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 3 * MS, false);
    CHECK(d.v == SK_PASS && k.v == SK_PASS && u.v == SK_PASS);
    CHECK(((d.fx | k.fx | u.fx) & (SK_FX_HYPER_MODS | SK_FX_HYPER_QUICK)) == 0u);
}

static void test_hyper_key_down_up_is_swallowed_and_lends_its_flags(void) {
    SkCore c;
    hk_core(&c, false, SK_QUICK_NONE);
    HkOut d = hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 10 * MS, false);
    CHECK(d.v == SK_SWALLOW && c.hyper_held);
    CHECK((d.fx & SK_FX_HYPER_MODS) == 0u);
    CHECK(sk_hyper_mods(&c) == HYPER);
    // The chord key and its key-up carry ⌃⌥⌘ and reach macOS.
    HkOut kd = hk_send(&c, SK_IN_KEY_DOWN, KEY_A, 0, false, 20 * MS, false);
    HkOut ku = hk_send(&c, SK_IN_KEY_UP, KEY_A, 0, false, 30 * MS, false);
    CHECK(kd.v == SK_PASS && (kd.fx & SK_FX_HYPER_MODS));
    CHECK(ku.v == SK_PASS && (ku.fx & SK_FX_HYPER_MODS));
    // Modifier changes and clicks while held carry them too.
    HkOut fl = hk_send(&c, SK_IN_FLAGS, 56, SK_MOD_SHIFT, false, 31 * MS, false);
    HkOut ck = hk_send(&c, SK_IN_MOUSE_DOWN, 0, 0, false, 32 * MS, false);
    CHECK(fl.v == SK_PASS && (fl.fx & SK_FX_HYPER_MODS));
    CHECK(ck.v == SK_PASS && (ck.fx & SK_FX_HYPER_MODS));
    // Holding it repeats F18; the repeats are swallowed.
    HkOut rp = hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, true, 40 * MS, false);
    CHECK(rp.v == SK_SWALLOW);
    HkOut u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 50 * MS, false);
    CHECK(u.v == SK_SWALLOW && !c.hyper_held);
    CHECK((u.fx & SK_FX_HYPER_QUICK) == 0u);
    // Released: later keys are plain again.
    HkOut after = hk_send(&c, SK_IN_KEY_DOWN, KEY_S, 0, false, 60 * MS, false);
    CHECK(after.v == SK_PASS && (after.fx & SK_FX_HYPER_MODS) == 0u);
}

static void test_hyper_release_never_overwrites_a_queued_key(void) {
    SkCore c;
    hk_core(&c, false, SK_QUICK_ESCAPE);
    sk_arm(&c, KEY_SPACE, HYPER);
    HkOut d = hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, MS, false);
    CHECK(!sk_queued_payload(d.v, d.fx));
    hk_send(&c, SK_IN_KEY_DOWN, KEY_SPACE, 0, false, 2 * MS, false);
    HkOut a = hk_send(&c, SK_IN_KEY_DOWN, KEY_A, 0, false, 3 * MS, false);
    CHECK(sk_queued_payload(a.v, a.fx));
    sk_set_last_payload(&c, 42);
    HkOut u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 4 * MS, false);
    CHECK(u.v == SK_SWALLOW && !sk_queued_payload(u.v, u.fx));
    uintptr_t p;
    CHECK(sk_take(&c, &p) && p == 42 && !sk_take(&c, &p));
}

static void test_hyper_modifier_edges_and_mid_hold_changes(void) {
    SkCore c;
    hk_core(&c, false, SK_QUICK_ESCAPE);
    SkInput flags = { .kind = SK_IN_FLAGS, .keycode = KEY_F18, .hyper_down = true, .t_ns = MS };
    uint32_t fx;
    CHECK(sk_on_input(&c, &flags, false, false, 0, &fx) == SK_SWALLOW && c.hyper_held);
    sk_set_hyper(&c, true, true, SK_QUICK_CAPS_LOCK);
    flags.hyper_down = false;
    flags.t_ns = 10 * MS;
    CHECK(sk_on_input(&c, &flags, false, false, 0, &fx) == SK_SWALLOW && !c.hyper_held);
    CHECK(!(fx & SK_FX_HYPER_QUICK));
    flags.hyper_down = true;
    CHECK(sk_on_input(&c, &flags, false, true, 0, &fx) == SK_PASS && !c.hyper_held);
    CHECK(sk_on_input(&c, &flags, false, false, 0, &fx) == SK_SWALLOW && c.hyper_held);
    HkOut a = hk_send(&c, SK_IN_KEY_DOWN, KEY_A, 0, false, 11 * MS, false);
    CHECK((a.fx & SK_FX_HYPER_MODS) && sk_hyper_mods(&c) == (HYPER | SK_MOD_SHIFT));
}

static void test_hyper_shift_option_adds_shift(void) {
    SkCore c;
    hk_core(&c, true, SK_QUICK_NONE);
    CHECK(sk_hyper_mods(&c) == (HYPER | SK_MOD_SHIFT));
    sk_set_hyper(&c, true, false, SK_QUICK_NONE);
    CHECK(sk_hyper_mods(&c) == HYPER);
}

static void test_hyper_quick_press_escape_and_caps_lock(void) {
    SkCore c;
    hk_core(&c, false, SK_QUICK_ESCAPE);
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 100 * MS, false);
    HkOut u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 180 * MS, false);
    CHECK(u.v == SK_SWALLOW && (u.fx & SK_FX_HYPER_QUICK));
    CHECK(c.hyper_quick == SK_QUICK_ESCAPE);

    hk_core(&c, false, SK_QUICK_CAPS_LOCK);
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 100 * MS, false);
    // Its own repeats don't count as a chord.
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, true, 150 * MS, false);
    u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 200 * MS, false);
    CHECK((u.fx & SK_FX_HYPER_QUICK) && c.hyper_quick == SK_QUICK_CAPS_LOCK);

    // Quick press set to Nothing: no action.
    hk_core(&c, false, SK_QUICK_NONE);
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 100 * MS, false);
    u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 120 * MS, false);
    CHECK(u.v == SK_SWALLOW && (u.fx & SK_FX_HYPER_QUICK) == 0u);
}

static void test_hyper_quick_press_summon(void) {
    SkCore c;
    hk_core(&c, false, SK_QUICK_SUMMON);
    // Tap alone within SK_HYPER_QUICK_NS requests SK_QUICK_SUMMON.
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 100 * MS, false);
    HkOut u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 180 * MS, false);
    CHECK(u.v == SK_SWALLOW && (u.fx & SK_FX_HYPER_QUICK) && c.hyper_quick == SK_QUICK_SUMMON);

    // Chorded Hyper+K (keycode 40) does not summon.
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 200 * MS, false);
    HkOut k = hk_send(&c, SK_IN_KEY_DOWN, 40, 0, false, 220 * MS, false);
    CHECK(k.v == SK_PASS && (k.fx & SK_FX_HYPER_MODS));
    hk_send(&c, SK_IN_KEY_UP, 40, 0, false, 230 * MS, false);
    u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 240 * MS, false);
    CHECK(u.v == SK_SWALLOW && (u.fx & SK_FX_HYPER_QUICK) == 0u);

    // Hyper-click does not summon.
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 300 * MS, false);
    hk_send(&c, SK_IN_MOUSE_DOWN, 0, 0, false, 310 * MS, false);
    u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 320 * MS, false);
    CHECK(u.v == SK_SWALLOW && (u.fx & SK_FX_HYPER_QUICK) == 0u);

    // Long hold at or past SK_HYPER_QUICK_NS does not summon.
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 1000 * MS, false);
    u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 1000 * MS + SK_HYPER_QUICK_NS, false);
    CHECK(u.v == SK_SWALLOW && (u.fx & SK_FX_HYPER_QUICK) == 0u);

    // Secure Event Input passes F18 through without summoning.
    HkOut d = hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 3000 * MS, true);
    u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 3020 * MS, true);
    CHECK(d.v == SK_PASS && u.v == SK_PASS && (u.fx & SK_FX_HYPER_QUICK) == 0u);
}

static void test_hyper_chord_or_long_hold_is_not_a_quick_press(void) {
    SkCore c;
    hk_core(&c, false, SK_QUICK_ESCAPE);
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 100 * MS, false);
    hk_send(&c, SK_IN_KEY_DOWN, KEY_A, 0, false, 120 * MS, false);
    hk_send(&c, SK_IN_KEY_UP, KEY_A, 0, false, 130 * MS, false);
    HkOut u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 140 * MS, false);
    CHECK((u.fx & SK_FX_HYPER_QUICK) == 0u);

    // A click while held is a chord too (Hyper-click).
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 200 * MS, false);
    hk_send(&c, SK_IN_MOUSE_DOWN, 0, 0, false, 210 * MS, false);
    u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 220 * MS, false);
    CHECK((u.fx & SK_FX_HYPER_QUICK) == 0u);

    // Held past SK_HYPER_QUICK_NS alone: nothing happens on release.
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 1000 * MS, false);
    u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 1000 * MS + SK_HYPER_QUICK_NS, false);
    CHECK(u.v == SK_SWALLOW && (u.fx & SK_FX_HYPER_QUICK) == 0u);

    // A plain modifier tap while held is not a chord (⇧ then release still counts as quick).
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 3000 * MS, false);
    hk_send(&c, SK_IN_FLAGS, 56, SK_MOD_SHIFT, false, 3010 * MS, false);
    hk_send(&c, SK_IN_FLAGS, 56, 0, false, 3020 * MS, false);
    u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 3030 * MS, false);
    CHECK((u.fx & SK_FX_HYPER_QUICK) != 0u);
}

static void test_hyper_secure_input_passes_f18_untouched(void) {
    SkCore c;
    hk_core(&c, false, SK_QUICK_ESCAPE);
    HkOut d = hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 10 * MS, true);
    CHECK(d.v == SK_PASS && !c.hyper_held && c.hyper_passed);
    HkOut k = hk_send(&c, SK_IN_KEY_DOWN, KEY_A, 0, false, 20 * MS, true);
    CHECK(k.v == SK_PASS && (k.fx & SK_FX_HYPER_MODS) == 0u);
    HkOut rp = hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, true, 25 * MS, true);
    CHECK(rp.v == SK_PASS);
    HkOut u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 30 * MS, true);
    CHECK(u.v == SK_PASS && (u.fx & SK_FX_HYPER_QUICK) == 0u && !c.hyper_passed);
    // Out of the password field, Hyper works again.
    d = hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 40 * MS, false);
    CHECK(d.v == SK_SWALLOW && c.hyper_held);
}

static void test_hyper_lets_go_when_the_tap_is_lost_or_the_release_was_unseen(void) {
    SkCore c;
    hk_core(&c, false, SK_QUICK_ESCAPE);
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 10 * MS, false);
    hk_send(&c, SK_IN_TAP_DISABLED, 0, 0, false, 20 * MS, false);
    CHECK(!c.hyper_held);
    HkOut k = hk_send(&c, SK_IN_KEY_DOWN, KEY_A, 0, false, 30 * MS, false);
    CHECK((k.fx & SK_FX_HYPER_MODS) == 0u);
    // The key-up that follows a lost tap passes on and asks for nothing.
    HkOut u = hk_send(&c, SK_IN_KEY_UP, KEY_F18, 0, false, 40 * MS, false);
    CHECK(u.v == SK_PASS && (u.fx & SK_FX_HYPER_QUICK) == 0u);

    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 100 * MS, false);
    SkInput in = { .kind = SK_IN_KEY_DOWN, .keycode = KEY_S, .hyper_released = true, .t_ns = 110 * MS };
    uint32_t fx = 0;
    CHECK(sk_on_input(&c, &in, false, false, 0u, &fx) == SK_PASS);
    CHECK((fx & SK_FX_HYPER_MODS) == 0u && !c.hyper_held);

    // Turning Hyperkey off lets go at once.
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 200 * MS, false);
    sk_set_hyper(&c, false, false, SK_QUICK_NONE);
    CHECK(!c.hyper_held && !c.hyper_on);
}

static void test_hyper_synthetic_events_pass_untouched(void) {
    SkCore c;
    hk_core(&c, false, SK_QUICK_ESCAPE);
    SkInput in = { .kind = SK_IN_KEY_DOWN, .keycode = KEY_F18, .synthetic = true, .t_ns = 10 * MS };
    uint32_t fx = 0;
    CHECK(sk_on_input(&c, &in, false, false, 0u, &fx) == SK_PASS && !c.hyper_held && fx == 0u);
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 20 * MS, false);
    // The Escape a quick press posts is synthetic: it never picks up the flags or ends the press.
    SkInput esc = { .kind = SK_IN_KEY_DOWN, .keycode = KEY_ESC, .synthetic = true, .t_ns = 30 * MS };
    CHECK(sk_on_input(&c, &esc, false, false, 0u, &fx) == SK_PASS && fx == 0u && !c.hyper_chorded);
}

static void test_hyper_chord_arms_summon_capture_and_skips_cmd_tab(void) {
    // A ✦Space summon hotkey matches with the Hyperkey held and no real modifiers down.
    World w;
    world_init(&w);
    sk_arm(&w.core, KEY_SPACE, HYPER);
    sk_set_hyper(&w.core, true, false, SK_QUICK_NONE);
    feed(&w, SK_IN_KEY_DOWN, KEY_F18, 0, false, false);
    feed(&w, SK_IN_KEY_DOWN, KEY_SPACE, 0, false, false);
    CHECK(w.started == 1 && w.core.capturing);
    feed(&w, SK_IN_KEY_UP, KEY_SPACE, 0, false, false);
    feed(&w, SK_IN_KEY_UP, KEY_F18, 0, false, false);
    uintptr_t a = tap(&w, KEY_A);
    show(&w);
    become_key(&w);
    CHECK(w.dest[a] == DEST_PANEL);

    // ✦Tab is not ⌘Tab: the switcher stays out of it.
    SkCore c;
    hk_core(&c, false, SK_QUICK_NONE);
    sk_set_cmd_tab(&c, true, true);
    hk_send(&c, SK_IN_KEY_DOWN, KEY_F18, 0, false, 10 * MS, false);
    HkOut tb = hk_send(&c, SK_IN_KEY_DOWN, SK_KEY_TAB, 0, false, 20 * MS, false);
    CHECK(tb.v == SK_PASS && (tb.fx & SK_FX_CMD_TAB_SWALLOW) == 0u && (tb.fx & SK_FX_HYPER_MODS));
}

static void test_disabled_tap_cannot_spin(void) {
    uint64_t first = tap_retry_deadline(0, 1, true);
    CHECK(first == 1 + TAP_COOLDOWN_NS);
    CHECK(tap_retry_deadline(first, 2, true) == UINT64_MAX);
    CHECK(tap_retry_deadline(first, first + MS, true) == UINT64_MAX);
    CHECK(tap_retry_deadline(first, first + TAP_HEALTHY_NS, true) > first + TAP_HEALTHY_NS);
    CHECK(tap_retry_deadline(0, 1, false) == UINT64_MAX);
    CHECK(tap_retry_deadline(UINT64_MAX, first + TAP_HEALTHY_NS, true) == UINT64_MAX);
}

int main(void) {
    test_disabled_tap_cannot_spin();
    test_slow_activation_keeps_every_key_in_order();
    test_hotkey_and_modifiers_always_pass();
    test_no_capture_when_idle_or_disarmed_or_visible_or_secure();
    test_second_hotkey_drops_held_keys_and_lets_later_keys_through();
    test_hide_before_key_drops_held_keys();
    test_escape_typed_early_reaches_the_panel();
    test_panel_never_key_posts_keys_back_after_soft_deadline();
    test_shown_panel_gets_longer_to_take_focus();
    test_nonactivating_panel_finishes_capture_on_key();
    test_click_ends_capture();
    test_tap_disabled_ends_capture();
    test_key_held_across_the_hotkey_stays_with_its_app();
    test_held_key_repeats_and_key_up_follow_their_down();
    test_key_up_without_held_down_passes();
    test_holding_the_hotkey_does_not_cancel();
    test_hung_main_thread_spills_from_the_tap();
    test_buffer_full_spills_in_order();
    test_delivered_keys_never_fill_the_buffer();
    test_capture_has_a_hard_ceiling();
    test_compaction_keeps_order();
    test_set_last_payload_and_drop_last();
    test_cmd_tab_off_by_default_and_roundtrip();
    test_cmd_tab_arrows_step_and_preserve_same_app();
    test_cmd_grave_passthrough_when_disabled();
    test_stats();
    test_hyper_off_by_default_and_f18_passes();
    test_hyper_key_down_up_is_swallowed_and_lends_its_flags();
    test_hyper_release_never_overwrites_a_queued_key();
    test_hyper_modifier_edges_and_mid_hold_changes();
    test_hyper_shift_option_adds_shift();
    test_hyper_quick_press_escape_and_caps_lock();
    test_hyper_quick_press_summon();
    test_hyper_chord_or_long_hold_is_not_a_quick_press();
    test_hyper_secure_input_passes_f18_untouched();
    test_hyper_lets_go_when_the_tap_is_lost_or_the_release_was_unseen();
    test_hyper_synthetic_events_pass_untouched();
    test_hyper_chord_arms_summon_capture_and_skips_cmd_tab();
    test_randomized();
    test_two_threads();
    if (failures) {
        fprintf(stderr, "summon_keys_core: %d check(s) failed\n", failures);
        return 1;
    }
    printf("summon_keys_core: ok\n");
    return 0;
}
