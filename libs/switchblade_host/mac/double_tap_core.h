// Pure double-tap modifier summon state machine shared by macOS (summon_keys_mac.m)
// and Windows (keys_win_core.h / keys_win.c). No OS headers so unit tests run anywhere.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Sentinel keycode passed to switchblade_mac_set_summon_keys for double-tap modifier summon.
// Mirrors SUMMON_KEY_DOUBLE_TAP in src/host/host_surface.blood; outside Carbon keycodes (0..127)
// and disjoint from SUMMON_KEYS_OFF (0xFFFF) and SUMMON_KEY_COPILOT (0xFFFE).
#define SB_SUMMON_KEY_DOUBLE_TAP 0xFFFDu

// Portable modifier bits matching UI_MOD_* / SK_MOD_* / src/ui/ui_helpers.blood.
#define SB_DT_MOD_CMD   1u
#define SB_DT_MOD_SHIFT 2u
#define SB_DT_MOD_ALT   4u
#define SB_DT_MOD_CTRL  8u
#define SB_DT_MOD_MASK  (SB_DT_MOD_CMD | SB_DT_MOD_SHIFT | SB_DT_MOD_ALT | SB_DT_MOD_CTRL)

// Maximum duration of each bare modifier tap (press to release), and maximum gap from
// the first tap's release to the second tap's press.
#define SB_DT_MAX_TAP_MS 250u
#define SB_DT_MAX_GAP_MS 300u

typedef enum {
    SB_DT_IDLE = 0,
    SB_DT_FIRST_DOWN,
    SB_DT_WAIT_SECOND,
    SB_DT_SECOND_DOWN,
    // Target modifier is still held after a chord or cancel; ignore repeats and
    // companion-modifier releases until the target itself is released.
    SB_DT_WAIT_RELEASE,
} SbDoubleTapPhase;

typedef struct {
    SbDoubleTapPhase phase;
    uint64_t down_ms;
    uint64_t up_ms;
} SbDoubleTapState;

static inline bool sb_double_tap_is_single_mod(uint32_t mods) {
    return mods == SB_DT_MOD_CMD || mods == SB_DT_MOD_SHIFT
        || mods == SB_DT_MOD_ALT || mods == SB_DT_MOD_CTRL;
}

// Returns the single portable modifier bit selected by set_summon_keys(key_code, mods),
// or 0 when the call does not select a valid double-tap modifier summon.
static inline uint32_t sb_double_tap_target(uint64_t key_code, uint64_t mods) {
    if (key_code != (uint64_t)SB_SUMMON_KEY_DOUBLE_TAP) return 0u;
    uint32_t m = (uint32_t)(mods & (uint64_t)SB_DT_MOD_MASK);
    return sb_double_tap_is_single_mod(m) ? m : 0u;
}

// Hard reset (disable, target change, desktop/console switch, or Secure Event Input).
static inline void sb_double_tap_reset(SbDoubleTapState *st) {
    st->phase = SB_DT_IDLE;
    st->down_ms = 0u;
    st->up_ms = 0u;
}

// Cancel an in-progress tap or gap because another key, mouse button, or injected event
// occurred. If the target modifier is currently held, wait for its release so a later
// auto-repeat or release cannot start a fresh tap.
static inline void sb_double_tap_cancel(SbDoubleTapState *st) {
    if (st->phase == SB_DT_FIRST_DOWN || st->phase == SB_DT_SECOND_DOWN
        || st->phase == SB_DT_WAIT_RELEASE) {
        st->phase = SB_DT_WAIT_RELEASE;
    } else {
        st->phase = SB_DT_IDLE;
    }
    st->down_ms = 0u;
    st->up_ms = 0u;
}

// Observe a monotonic session key-down counter (e.g. CGEventSourceCounterForEventType on
// macOS when Accessibility is not granted). Cancels any active sequence if a key-down
// occurred since the previous modifier transition.
static inline void sb_double_tap_on_key_counter(SbDoubleTapState *st, uint32_t *last_count,
                                                uint32_t cur_count) {
    if (st->phase != SB_DT_IDLE && cur_count != *last_count) {
        sb_double_tap_cancel(st);
    }
    *last_count = cur_count;
}

// Step the double-tap state machine with the full current modifier mask (`SB_DT_MOD_MASK`).
// Returns true on the clean release of the second tap so the modifier is already up when
// the launcher opens and `tap, then mod+key` never false-triggers.
static inline bool sb_double_tap_on_mods(SbDoubleTapState *st, uint32_t target,
                                         uint32_t mods, uint64_t now_ms) {
    if (!sb_double_tap_is_single_mod(target)) {
        sb_double_tap_reset(st);
        return false;
    }
    uint32_t m = mods & SB_DT_MOD_MASK;
    bool target_down = (m & target) != 0u;
    bool other_down = (m & ~target) != 0u;
    if (other_down) {
        st->phase = target_down ? SB_DT_WAIT_RELEASE : SB_DT_IDLE;
        st->down_ms = 0u;
        st->up_ms = 0u;
        return false;
    }
    if (target_down) {
        switch (st->phase) {
        case SB_DT_IDLE:
            st->phase = SB_DT_FIRST_DOWN;
            st->down_ms = now_ms;
            break;
        case SB_DT_WAIT_SECOND:
            if (now_ms >= st->up_ms && (now_ms - st->up_ms) <= (uint64_t)SB_DT_MAX_GAP_MS) {
                st->phase = SB_DT_SECOND_DOWN;
            } else {
                st->phase = SB_DT_FIRST_DOWN;
            }
            st->down_ms = now_ms;
            break;
        case SB_DT_FIRST_DOWN:
        case SB_DT_SECOND_DOWN:
        case SB_DT_WAIT_RELEASE:
            // Ignore auto-repeat and pressing the opposite-side key while still held.
            break;
        }
        return false;
    }

    switch (st->phase) {
    case SB_DT_FIRST_DOWN:
        if (now_ms >= st->down_ms && (now_ms - st->down_ms) <= (uint64_t)SB_DT_MAX_TAP_MS) {
            st->phase = SB_DT_WAIT_SECOND;
            st->up_ms = now_ms;
        } else {
            st->phase = SB_DT_IDLE;
        }
        return false;
    case SB_DT_SECOND_DOWN: {
        bool fire = now_ms >= st->down_ms
            && (now_ms - st->down_ms) <= (uint64_t)SB_DT_MAX_TAP_MS;
        sb_double_tap_reset(st);
        return fire;
    }
    case SB_DT_WAIT_SECOND:
    case SB_DT_WAIT_RELEASE:
    case SB_DT_IDLE:
        sb_double_tap_reset(st);
        return false;
    }
    return false;
}

// Primary summon hotkey id (mirrors HOTKEY_TOGGLE_ID in src/main.blood).
#define SB_DT_SUMMON_ID 1u
#define SB_DT_SLOT_COUNT 4u

static inline int sb_double_tap_slot(uint32_t mod) {
    switch (mod) {
    case SB_DT_MOD_CMD:   return 0;
    case SB_DT_MOD_SHIFT: return 1;
    case SB_DT_MOD_ALT:   return 2;
    case SB_DT_MOD_CTRL:  return 3;
    default:              return -1;
    }
}

static inline uint32_t sb_double_tap_slot_mod(uint32_t slot) {
    return slot < SB_DT_SLOT_COUNT ? (1u << slot) : 0u;
}

// Per-modifier hotkey id map (0 = unbound). Slot i owns modifier bit (1u << i).
typedef struct {
    uint32_t ids[SB_DT_SLOT_COUNT];
} SbDoubleTapMap;

static inline uint32_t sb_double_tap_map_mask(const SbDoubleTapMap *map) {
    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < SB_DT_SLOT_COUNT; i++) {
        if (map->ids[i] != 0u) mask |= (1u << i);
    }
    return mask;
}

static inline void sb_double_tap_map_clear(SbDoubleTapMap *map) {
    for (uint32_t i = 0u; i < SB_DT_SLOT_COUNT; i++) map->ids[i] = 0u;
}

// Remove `hotkey_id` from whichever slot holds it. Returns true when a slot changed.
static inline bool sb_double_tap_map_unbind(SbDoubleTapMap *map, uint32_t hotkey_id) {
    if (hotkey_id == 0u) return false;
    bool changed = false;
    for (uint32_t i = 0u; i < SB_DT_SLOT_COUNT; i++) {
        if (map->ids[i] == hotkey_id) {
            map->ids[i] = 0u;
            changed = true;
        }
    }
    return changed;
}

// Bind non-zero `hotkey_id` to single modifier `mod`, releasing any prior slot held by
// `hotkey_id`. Returns false without mutating `map` when `mod` is invalid or already
// owned by a different `hotkey_id`.
static inline bool sb_double_tap_map_bind(SbDoubleTapMap *map, uint32_t hotkey_id, uint32_t mod) {
    int slot = sb_double_tap_slot(mod);
    if (hotkey_id == 0u || slot < 0) return false;
    uint32_t cur = map->ids[slot];
    if (cur != 0u && cur != hotkey_id) return false;
    (void)sb_double_tap_map_unbind(map, hotkey_id);
    map->ids[slot] = hotkey_id;
    return true;
}

// Independent double-tap state machine per portable modifier bit.
typedef struct {
    SbDoubleTapState slots[SB_DT_SLOT_COUNT];
} SbDoubleTapBank;

static inline void sb_double_tap_bank_reset(SbDoubleTapBank *b) {
    for (uint32_t i = 0u; i < SB_DT_SLOT_COUNT; i++) sb_double_tap_reset(&b->slots[i]);
}

static inline void sb_double_tap_bank_cancel(SbDoubleTapBank *b) {
    for (uint32_t i = 0u; i < SB_DT_SLOT_COUNT; i++) sb_double_tap_cancel(&b->slots[i]);
}

static inline void sb_double_tap_bank_on_key_counter(SbDoubleTapBank *b, uint32_t *last_count,
                                                     uint32_t cur_count) {
    if (cur_count != *last_count) {
        for (uint32_t i = 0u; i < SB_DT_SLOT_COUNT; i++) {
            if (b->slots[i].phase != SB_DT_IDLE) sb_double_tap_cancel(&b->slots[i]);
        }
    }
    *last_count = cur_count;
}

// Cancel held slots and reset released slots when an untracked modifier (such as Fn) is down.
static inline void sb_double_tap_bank_on_extra_mod(SbDoubleTapBank *b, uint32_t mods) {
    for (uint32_t i = 0u; i < SB_DT_SLOT_COUNT; i++) {
        if ((mods & (1u << i)) != 0u) sb_double_tap_cancel(&b->slots[i]);
        else sb_double_tap_reset(&b->slots[i]);
    }
}

// Step every slot in `b` against `map`; returns the hotkey id that fired, or 0.
static inline uint32_t sb_double_tap_bank_on_mods(SbDoubleTapBank *b, const SbDoubleTapMap *map,
                                                  uint32_t mods, uint64_t now_ms) {
    uint32_t fired = 0u;
    for (uint32_t i = 0u; i < SB_DT_SLOT_COUNT; i++) {
        uint32_t id = map->ids[i];
        if (id == 0u) {
            sb_double_tap_reset(&b->slots[i]);
            continue;
        }
        if (sb_double_tap_on_mods(&b->slots[i], sb_double_tap_slot_mod(i), mods, now_ms)
            && fired == 0u) {
            fired = id;
        }
    }
    return fired;
}
