// Summon key capture: the platform-free state machine behind summon_keys_mac.m.
//
// The summon hotkey shows the panel only after the Blood loop handles it, encodes frame 0 and macOS
// finishes activating Switchblade; keys typed in that gap used to land in the app the user came
// from. A keyboard event tap feeds every event to `sk_on_input` from its own thread. From the
// moment it sees the summon hotkey with the panel hidden, it holds the keys typed after it (their
// matching key-ups too) in arrival order, and the main thread plans what happens to them with
// `sk_plan`:
// - the panel is the key window: deliver them to it, and once Switchblade owns the keyboard too
//   (it is the active app, or the panel is a non-activating key panel), stop capturing
//   (`SK_PLAN_DELIVER_FINISH`), so later keys reach the panel through macOS itself;
// - a click, the panel not on screen after `SK_SOFT_NS`, or on screen but still not key after
//   `SK_HARD_NS`: post them back to the system in order (`SK_PLAN_REPOST_FINISH`), wherever focus
//   is, so nothing is lost; a tap macOS switched off ends capture too, delivering to the panel if
//   it is key and posting back otherwise;
// - the hotkey again before the panel took them, or the panel hiding: drop them (`sk_cancel`),
//   since they were typed for a launcher the user dismissed.
// The tap thread never waits on the main thread: when held keys go unclaimed for `SK_HARD_NS` (a
// hung main thread) or the buffer fills, it posts them back itself (`SK_SPILL`).
//
// The hotkey itself, modifier changes, keys already down when capture began (and their repeats
// and key-ups) and Switchblade's own synthetic events always pass through untouched.
//
// Hyperkey: with it on, the key Hyperkey remaps (`hidutil` turns Caps Lock or any left/right modifier into
// F18) becomes ⌃⌥⌘ (optionally ⇧). Its down and up are swallowed; while it is held every other key,
// modifier change and click carries those flags (`SK_FX_HYPER_MODS`: the caller adds
// `sk_hyper_mods`), and the summon hotkey and the ⌘Tab switcher see them too. Pressed and released
// alone within `SK_HYPER_QUICK_NS` it asks for its quick-press action (`SK_FX_HYPER_QUICK`: Escape,
// a Caps Lock toggle, or toggling Switchblade). Under Secure Event Input F18 passes through untouched; a tap macOS switched
// off, or a release the tap never saw (`SkInput.hyper_released`), lets go of the flags.
//
// Not thread-safe: the caller serializes every call (summon_keys_mac.m holds one mutex). Payloads
// are opaque to the core; it hands each one back exactly once, through `sk_take`, `sk_cancel` or a
// spill, and never touches what they point to.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SK_CAP          512u
#define SK_SOFT_NS      1000000000uLL // Panel not on screen this long after the hotkey: post keys back.
#define SK_HARD_NS      2000000000uLL // Panel not key this long, or a held key unclaimed this long: post keys back.
#define SK_MAX_NS      10000000000uLL // Capture never outlives this; later keys reach macOS directly.
#define SK_NO_KEY       0xFFFFu

// UI_MOD_* bits (libs/ui/mac/ui_abi.h), as the summon hotkey was registered with.
#define SK_MOD_CMD   1u
#define SK_MOD_SHIFT 2u
#define SK_MOD_OPT   4u
#define SK_MOD_CTRL  8u
#define SK_MOD_MASK  (SK_MOD_CMD | SK_MOD_SHIFT | SK_MOD_OPT | SK_MOD_CTRL)

// macOS virtual keycodes for the opt-in Cmd+Tab / Cmd+` window switcher.
#define SK_KEY_TAB    48u
#define SK_KEY_GRAVE  50u
#define SK_KEY_ESCAPE 53u
#define SK_KEY_DOWN   125u
#define SK_KEY_UP     126u
// kVK_F18: what Hyperkey's `hidutil` remap turns its key into.
#define SK_KEY_F18    79u

// A Hyperkey press released alone within this long runs its quick-press action.
#define SK_HYPER_QUICK_NS 1000000000uLL

// What a quick Hyperkey press does (matches SWITCHBLADE_HYPERKEY_QUICK_* >> 2).
typedef enum {
    SK_QUICK_NONE = 0,
    SK_QUICK_ESCAPE = 1,
    SK_QUICK_CAPS_LOCK = 2,
    SK_QUICK_SUMMON = 3,
} SkQuick;

typedef enum {
    SK_IN_KEY_DOWN = 1,
    SK_IN_KEY_UP = 2,
    SK_IN_FLAGS = 3,
    SK_IN_MOUSE_DOWN = 4,
    SK_IN_TAP_DISABLED = 5,
} SkInputKind;

typedef struct {
    SkInputKind kind;
    uint16_t    keycode;
    uint32_t    mods;       // SK_MOD_* held with the event
    bool        autorepeat;
    bool        synthetic;  // posted by Switchblade itself
    bool        hyper_down; // physical state for a remapped F18 flagsChanged event
    bool        hyper_released; // the caller saw the Hyperkey physically up, though no key-up arrived
    uint64_t    t_ns;
} SkInput;

typedef enum {
    SK_PASS = 0,     // hand the event on to macOS
    SK_SWALLOW = 1,  // the core holds it (or, after SK_SPILL, the caller posts it back)
} SkVerdict;

// Side effects the caller performs after `sk_on_input`, still under its lock.
enum {
    SK_FX_NONE = 0,
    SK_FX_STARTED = 1u << 0,  // capture began: schedule main-thread plans at SK_SOFT_NS and SK_HARD_NS
    SK_FX_PUMP = 1u << 1,     // held keys changed (or a click / disabled tap): run a main-thread plan
    SK_FX_CANCELED = 1u << 2, // capture ended by the hotkey: release what `sk_take` now yields, unposted
    SK_FX_SPILL = 1u << 3,    // capture ended unclaimed: post `sk_take`'s payloads back in order, this event last
    SK_FX_CMD_TAB_NEXT = 1u << 4,     // opt-in Cmd+Tab pressed
    SK_FX_CMD_TAB_PREV = 1u << 5,     // opt-in Cmd+Shift+Tab pressed
    SK_FX_CMD_TAB_APP = 1u << 6,      // opt-in Cmd+` pressed (current app's windows)
    SK_FX_CMD_TAB_APP_PREV = 1u << 7, // opt-in Cmd+Shift+` pressed
    SK_FX_CMD_TAB_COMMIT = 1u << 8,   // Cmd released while Cmd+Tab switcher gesture is active
    SK_FX_CMD_TAB_CANCEL = 1u << 9,   // Esc pressed while Cmd+Tab switcher gesture is active
    SK_FX_CMD_TAB_SWALLOW = 1u << 10, // event was swallowed by Cmd+Tab (not pushed into `payload[]`)
    SK_FX_HYPER_MODS = 1u << 11,      // Hyperkey held: add `sk_hyper_mods` to this event's flags first
    SK_FX_HYPER_QUICK = 1u << 12,     // Hyperkey pressed alone: run `c->hyper_quick` (Escape, Caps Lock, or summon)
};

typedef enum {
    SK_PLAN_NONE = 0,          // not capturing
    SK_PLAN_WAIT = 1,          // keep holding
    SK_PLAN_DELIVER = 2,       // deliver `sk_take`'s payloads to the panel; keep capturing
    SK_PLAN_DELIVER_FINISH = 3,// deliver them; capture is over
    SK_PLAN_REPOST_FINISH = 4, // post them back to the system in order; capture is over
} SkPlan;

typedef struct {
    bool      capturing;
    bool      armed;
    bool      cmd_tab_enabled;
    bool      cmd_grave_enabled;
    bool      cmd_tab_active;
    bool      cmd_tab_same_app;
    uint16_t  hot_key;
    uint32_t  hot_mods;
    uint64_t  down[2];          // keycodes (< 128) physically down, as the tap has seen them
    uint64_t  owned[2];         // keycodes whose key-down this capture holds or delivered
    uint64_t  cmd_tab_owned[2]; // keycodes swallowed by the opt-in Cmd+Tab switcher
    uint64_t  start_ns;
    bool      click;
    bool      tap_lost;
    uint32_t  head, len;
    uintptr_t payload[SK_CAP];
    uint64_t  held_ns[SK_CAP];
    // Stats for the current or last capture.
    uint64_t  gen;
    uint32_t  held_total;
    uint64_t  first_delivery_ns;
    // Hyperkey.
    bool      hyper_on;
    bool      hyper_shift;
    SkQuick   hyper_quick;
    bool      hyper_held;      // its key-down was swallowed and its key-up not seen yet
    bool      hyper_chorded;   // another key or a click came while it was held
    bool      hyper_passed;    // its key-down passed through untouched (Secure Event Input)
    uint64_t  hyper_down_ns;
} SkCore;

static inline bool sk_bit(const uint64_t set[2], uint16_t k) {
    return k < 128u && ((set[k >> 6] >> (k & 63u)) & 1uLL) != 0uLL;
}
static inline void sk_set(uint64_t set[2], uint16_t k, bool on) {
    if (k >= 128u) return;
    uint64_t m = 1uLL << (k & 63u);
    if (on) set[k >> 6] |= m;
    else set[k >> 6] &= ~m;
}

static inline void sk_init(SkCore *c) {
    *c = (SkCore){ .hot_key = SK_NO_KEY };
}

static inline uint32_t sk_pending(const SkCore *c) {
    return c->len - c->head;
}

static inline void sk_end(SkCore *c) {
    c->capturing = false;
    c->click = false;
    c->tap_lost = false;
    c->owned[0] = c->owned[1] = 0uLL;
}

// Arms capture on `key` + exactly `mods` (SK_MOD_*); SK_NO_KEY disarms. A capture in flight keeps
// running to its normal end.
static inline void sk_arm(SkCore *c, uint16_t key, uint32_t mods) {
    c->armed = key != SK_NO_KEY && key < 128u;
    c->hot_key = c->armed ? key : SK_NO_KEY;
    c->hot_mods = mods & SK_MOD_MASK;
}

// Enables or disables opt-in Cmd+Tab (and optionally Cmd+`) window switcher interception (off by default).
static inline void sk_set_cmd_tab(SkCore *c, bool enabled, bool grave) {
    c->cmd_tab_enabled = enabled;
    c->cmd_grave_enabled = enabled && grave;
    if (!enabled) {
        c->cmd_tab_active = false;
        c->cmd_tab_same_app = false;
        c->cmd_tab_owned[0] = c->cmd_tab_owned[1] = 0uLL;
    }
}

static inline void sk_hyper_reset(SkCore *c) {
    c->hyper_held = false;
    c->hyper_chorded = false;
    c->hyper_passed = false;
}

// Turns Hyperkey on or off, with ⇧ in its chord or not, and what a quick press does. Off lets go of a
// held Hyperkey at once.
static inline void sk_set_hyper(SkCore *c, bool on, bool shift, SkQuick quick) {
    if (c->hyper_held && (shift != c->hyper_shift || quick != c->hyper_quick)) c->hyper_chorded = true;
    c->hyper_on = on;
    c->hyper_shift = shift;
    c->hyper_quick = quick;
    if (!on) sk_hyper_reset(c);
}

// The SK_MOD_* flags Hyperkey adds: ⌃⌥⌘, plus ⇧ when configured.
static inline uint32_t sk_hyper_mods(const SkCore *c) {
    return SK_MOD_CMD | SK_MOD_OPT | SK_MOD_CTRL | (c->hyper_shift ? SK_MOD_SHIFT : 0u);
}

// Hyperkey's own key and the flags it lends to every other event. True when it decided the event
// (the Hyperkey's own down, repeat or up) and `*v` holds the verdict; otherwise `*in` may have gained
// the Hyperkey flags and normal handling goes on.
static inline bool sk_hyper_input(SkCore *c, SkInput *in, bool secure_input, SkVerdict *v, uint32_t *fx) {
    if (in->kind == SK_IN_TAP_DISABLED) {
        sk_hyper_reset(c);
        return false;
    }
    if (c->hyper_held && in->hyper_released && in->keycode != SK_KEY_F18) sk_hyper_reset(c);
    if (in->kind == SK_IN_FLAGS && in->keycode == SK_KEY_F18) {
        in->kind = in->hyper_down ? SK_IN_KEY_DOWN : SK_IN_KEY_UP;
        in->autorepeat = in->hyper_down && c->hyper_held;
    }
    bool key = in->kind == SK_IN_KEY_DOWN || in->kind == SK_IN_KEY_UP;
    if (key && in->keycode == SK_KEY_F18) {
        if (in->kind == SK_IN_KEY_DOWN) {
            if (in->autorepeat) {
                *v = c->hyper_held ? SK_SWALLOW : SK_PASS;
                return true;
            }
            if (secure_input) {
                // A password field: F18 goes on as itself and nothing turns into Hyper.
                sk_hyper_reset(c);
                c->hyper_passed = true;
                *v = SK_PASS;
                return true;
            }
            c->hyper_held = true;
            c->hyper_chorded = false;
            c->hyper_passed = false;
            c->hyper_down_ns = in->t_ns;
            *v = SK_SWALLOW;
            return true;
        }
        if (c->hyper_held) {
            bool quick = !c->hyper_chorded && c->hyper_quick != SK_QUICK_NONE
                && in->t_ns - c->hyper_down_ns < SK_HYPER_QUICK_NS;
            sk_hyper_reset(c);
            if (quick) *fx |= SK_FX_HYPER_QUICK;
            *v = SK_SWALLOW;
            return true;
        }
        c->hyper_passed = false;
        *v = SK_PASS;
        return true;
    }
    if (!c->hyper_held) return false;
    if (in->kind == SK_IN_KEY_DOWN || in->kind == SK_IN_MOUSE_DOWN) c->hyper_chorded = true;
    in->mods |= sk_hyper_mods(c);
    *fx |= SK_FX_HYPER_MODS;
    return false;
}

// F18 itself never reaches AppKit. Publish the effective modifier mask on both
// edges (including a lost release), but never synthesize a key or a quick press.
static inline bool sk_recorder_edge(const SkCore *c, bool was_held, const SkInput *in, uint32_t *mods) {
    if (was_held == c->hyper_held) return false;
    *mods = in->mods | (c->hyper_held ? sk_hyper_mods(c) : 0u);
    return true;
}

// Clears an in-flight Cmd+Tab gesture (e.g. when the panel hides or switches out of Windows mode).
static inline void sk_cmd_tab_reset(SkCore *c) {
    c->cmd_tab_active = false;
    c->cmd_tab_same_app = false;
}

static inline bool sk_is_hotkey(const SkCore *c, const SkInput *in) {
    return c->armed && in->kind == SK_IN_KEY_DOWN && in->keycode == c->hot_key
        && (in->mods & SK_MOD_MASK) == c->hot_mods && !in->autorepeat;
}

static inline void sk_push(SkCore *c, uintptr_t payload, uint64_t t_ns) {
    if (c->len == SK_CAP) {
        uint32_t n = sk_pending(c);
        for (uint32_t i = 0u; i < n; i++) {
            c->payload[i] = c->payload[c->head + i];
            c->held_ns[i] = c->held_ns[c->head + i];
        }
        c->head = 0u;
        c->len = n;
    }
    c->payload[c->len] = payload;
    c->held_ns[c->len] = t_ns;
    c->len++;
    c->held_total++;
}

// Only a capture pushed a placeholder. F18 down/repeat/up also return SWALLOW,
// but copying those would leak an event or overwrite the last captured key.
static inline bool sk_queued_payload(SkVerdict verdict, uint32_t fx) {
    return verdict == SK_SWALLOW && (fx & SK_FX_PUMP) != 0u && !(fx & SK_FX_SPILL);
}

// Replaces the payload of the most recently pushed held entry (used when copying after swallow).
static inline void sk_set_last_payload(SkCore *c, uintptr_t payload) {
    if (c->len > c->head) c->payload[c->len - 1u] = payload;
}

// Removes the most recently pushed held entry (fallback if copying the event failed).
static inline void sk_drop_last(SkCore *c) {
    if (c->len > c->head) {
        c->len--;
        if (c->held_total > 0u) c->held_total--;
    }
}

// Takes the oldest held payload; false once none remain.
static inline bool sk_take(SkCore *c, uintptr_t *out) {
    if (c->head == c->len) {
        c->head = c->len = 0u;
        return false;
    }
    *out = c->payload[c->head++];
    return true;
}

static inline bool sk_should_spill(const SkCore *c, uint64_t now_ns) {
    if (sk_pending(c) == SK_CAP) return true;
    return sk_pending(c) > 0u && now_ns - c->held_ns[c->head] >= SK_HARD_NS;
}

// One event from the tap thread. `panel_visible` and `secure_input` are as of now. `payload` is
// the event's handle, held (SK_SWALLOW) or not; `*fx` gets SK_FX_* bits.
static inline SkVerdict sk_on_input(SkCore *c, const SkInput *raw, bool panel_visible, bool secure_input,
                                    uintptr_t payload, uint32_t *fx) {
    *fx = SK_FX_NONE;
    if (raw->synthetic) return SK_PASS;
    SkInput eff = *raw;
    const SkInput *in = &eff;
    if (c->hyper_on) {
        SkVerdict hv = SK_PASS;
        if (sk_hyper_input(c, &eff, secure_input, &hv, fx)) return hv;
    }
    switch (in->kind) {
    case SK_IN_FLAGS:
        if (c->cmd_tab_active && (in->mods & SK_MOD_CMD) == 0u) {
            sk_cmd_tab_reset(c);
            *fx |= SK_FX_CMD_TAB_COMMIT;
        }
        return SK_PASS;
    case SK_IN_MOUSE_DOWN:
        if (c->cmd_tab_active) sk_cmd_tab_reset(c);
        if (c->capturing) { c->click = true; *fx |= SK_FX_PUMP; }
        return SK_PASS;
    case SK_IN_TAP_DISABLED:
        // Events slipped past while the tap was off; what is held can no longer be ordered with them.
        c->down[0] = c->down[1] = 0uLL;
        sk_cmd_tab_reset(c);
        c->cmd_tab_owned[0] = c->cmd_tab_owned[1] = 0uLL;
        if (c->capturing) { c->tap_lost = true; *fx |= SK_FX_PUMP; }
        return SK_PASS;
    case SK_IN_KEY_DOWN:
    case SK_IN_KEY_UP:
        break;
    }

    const uint16_t k = in->keycode;
    if (c->cmd_tab_enabled) {
        if (in->kind == SK_IN_KEY_UP && sk_bit(c->cmd_tab_owned, k)) {
            sk_set(c->cmd_tab_owned, k, false);
            sk_set(c->down, k, false);
            *fx |= SK_FX_CMD_TAB_SWALLOW;
            return SK_SWALLOW;
        }
        if (in->kind == SK_IN_KEY_DOWN && !secure_input) {
            uint32_t m = in->mods & SK_MOD_MASK;
            bool cmd_only = (m == SK_MOD_CMD);
            bool cmd_shift = (m == (SK_MOD_CMD | SK_MOD_SHIFT));
            // When Cmd+` replacement is off, let standalone Cmd+` / Cmd+Shift+` reach macOS,
            // but keep handling it inside an already-open Cmd+Tab hold so it does not leak underneath.
            bool take_grave = (k == SK_KEY_GRAVE) && (c->cmd_grave_enabled || c->cmd_tab_active);
            if ((k == SK_KEY_TAB || take_grave) && (cmd_only || cmd_shift)) {
                sk_set(c->down, k, true);
                sk_set(c->cmd_tab_owned, k, true);
                if (c->capturing) {
                    sk_end(c);
                    *fx |= SK_FX_CANCELED;
                }
                c->cmd_tab_active = true;
                c->cmd_tab_same_app = (k == SK_KEY_GRAVE);
                if (k == SK_KEY_TAB) {
                    *fx |= cmd_shift ? SK_FX_CMD_TAB_PREV : SK_FX_CMD_TAB_NEXT;
                } else {
                    *fx |= cmd_shift ? SK_FX_CMD_TAB_APP_PREV : SK_FX_CMD_TAB_APP;
                }
                *fx |= SK_FX_CMD_TAB_SWALLOW;
                return SK_SWALLOW;
            }
            if (c->cmd_tab_active && (k == SK_KEY_UP || k == SK_KEY_DOWN) && cmd_only) {
                sk_set(c->down, k, true);
                sk_set(c->cmd_tab_owned, k, true);
                bool prev = (k == SK_KEY_UP);
                if (c->cmd_tab_same_app) {
                    *fx |= prev ? SK_FX_CMD_TAB_APP_PREV : SK_FX_CMD_TAB_APP;
                } else {
                    *fx |= prev ? SK_FX_CMD_TAB_PREV : SK_FX_CMD_TAB_NEXT;
                }
                *fx |= SK_FX_CMD_TAB_SWALLOW;
                return SK_SWALLOW;
            }
            if (c->cmd_tab_active && k == SK_KEY_ESCAPE && !in->autorepeat) {
                sk_set(c->down, k, true);
                sk_set(c->cmd_tab_owned, k, true);
                sk_cmd_tab_reset(c);
                *fx |= SK_FX_CMD_TAB_CANCEL | SK_FX_CMD_TAB_SWALLOW;
                return SK_SWALLOW;
            }
        }
    }
    if (in->kind == SK_IN_KEY_DOWN && sk_is_hotkey(c, in)) {
        sk_set(c->down, k, true);
        if (c->capturing) {
            // Pressed again before the panel took the keys: the user dismissed it.
            sk_end(c);
            *fx |= SK_FX_CANCELED;
        } else if (!panel_visible && !secure_input) {
            c->capturing = true;
            c->start_ns = in->t_ns;
            c->head = c->len = 0u;
            c->owned[0] = c->owned[1] = 0uLL;
            c->gen++;
            c->held_total = 0u;
            c->first_delivery_ns = 0uLL;
            *fx |= SK_FX_STARTED;
        }
        return SK_PASS;
    }

    if (c->capturing && in->t_ns - c->start_ns >= SK_MAX_NS) {
        if (sk_pending(c) > 0u) {
            *fx |= SK_FX_SPILL;
            sk_set(c->down, k, in->kind == SK_IN_KEY_DOWN);
            sk_end(c);
            return SK_SWALLOW;
        }
        sk_end(c);
    }

    if (in->kind == SK_IN_KEY_DOWN) {
        bool held_before = sk_bit(c->down, k) && !sk_bit(c->owned, k);
        sk_set(c->down, k, true);
        // Keys down before capture began, and their repeats, belong to where they started.
        if (!c->capturing || (held_before && in->autorepeat)) return SK_PASS;
        sk_set(c->owned, k, true);
    } else {
        sk_set(c->down, k, false);
        if (!c->capturing || !sk_bit(c->owned, k)) return SK_PASS;
        sk_set(c->owned, k, false);
    }

    if (sk_should_spill(c, in->t_ns)) {
        // Spill keeps order: the caller posts every held payload, then this one.
        sk_end(c);
        *fx |= SK_FX_SPILL;
        return SK_SWALLOW;
    }
    sk_push(c, payload, in->t_ns);
    *fx |= SK_FX_PUMP;
    return SK_SWALLOW;
}

// The main thread's decision, given whether the panel is on screen, whether it is the key window
// and whether Switchblade is the active app right now. DELIVER* and REPOST_FINISH want every
// `sk_take` payload handled before the lock drops; *_FINISH has already ended the capture. Keys wait
// `SK_SOFT_NS` for the panel to appear and, once it is on screen, up to `SK_HARD_NS` for it to take
// focus, since a slow activation is the case this exists for.
static inline SkPlan sk_plan(SkCore *c, uint64_t now_ns, bool panel_shown, bool panel_key, bool app_active) {
    if (!c->capturing) return SK_PLAN_NONE;
    if (c->tap_lost) {
        sk_end(c);
        return panel_key ? SK_PLAN_DELIVER_FINISH : SK_PLAN_REPOST_FINISH;
    }
    if (panel_key) {
        if (c->first_delivery_ns == 0uLL) c->first_delivery_ns = now_ns;
        if (app_active || c->click) {
            sk_end(c);
            return SK_PLAN_DELIVER_FINISH;
        }
        return SK_PLAN_DELIVER;
    }
    uint64_t waited = now_ns - c->start_ns;
    if (c->click || waited >= SK_HARD_NS || (!panel_shown && waited >= SK_SOFT_NS)) {
        sk_end(c);
        return SK_PLAN_REPOST_FINISH;
    }
    return SK_PLAN_WAIT;
}

// The panel hid or the hotkey went away: ends capture; `sk_take` then yields what to drop.
static inline bool sk_cancel(SkCore *c) {
    bool was = c->capturing;
    sk_end(c);
    return was;
}
