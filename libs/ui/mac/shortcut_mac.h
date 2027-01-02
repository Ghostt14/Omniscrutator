// Shared conversion for the keyboard tap, the panel and Carbon registrations.
// No keyboard state queries: modifiers belong to the individual event.
#pragma once
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>
#include "ui_abi.h"

uint64_t blood_mac_set_shortcut_capture(uint64_t host, uint64_t enabled);

static inline uint32_t translate_mods(NSEventModifierFlags flags) {
    uint32_t m = 0;
    if (flags & NSEventModifierFlagCommand) m |= UI_MOD_CMD;
    if (flags & NSEventModifierFlagShift)   m |= UI_MOD_SHIFT;
    if (flags & NSEventModifierFlagOption)  m |= UI_MOD_OPT;
    if (flags & NSEventModifierFlagControl) m |= UI_MOD_CTRL;
    return m;
}

// Modifier bits for an NSEventTypeKeyDown HostEvent, marking held-key auto-repeats.
static inline uint32_t ui_key_event_mods(NSEvent *e) {
    return translate_mods(e.modifierFlags) | (e.isARepeat ? UI_MOD_REPEAT : 0u);
}

static inline CGEventFlags ui_shortcut_flags(uint32_t mods) {
    CGEventFlags f = 0;
    if (mods & UI_MOD_CMD) f |= kCGEventFlagMaskCommand;
    if (mods & UI_MOD_SHIFT) f |= kCGEventFlagMaskShift;
    if (mods & UI_MOD_OPT) f |= kCGEventFlagMaskAlternate;
    if (mods & UI_MOD_CTRL) f |= kCGEventFlagMaskControl;
    return f;
}

static inline UInt32 ui_shortcut_carbon(uint32_t mods) {
    UInt32 carbon = 0;
    if (mods & UI_MOD_CMD) carbon |= cmdKey;
    if (mods & UI_MOD_SHIFT) carbon |= shiftKey;
    if (mods & UI_MOD_OPT) carbon |= optionKey;
    if (mods & UI_MOD_CTRL) carbon |= controlKey;
    return carbon;
}

// Preserve the hardware key even for a chord with no printable character.
// A held key must never become a second binding or a bare Return confirmation.
static inline bool ui_shortcut_event(NSEvent *e, int32_t named, uint64_t ts, HostEvent *out) {
    if (e.isARepeat) return false;
    NSString *plain = named ? nil : [e charactersByApplyingModifiers:0];
    if (!plain.length) plain = e.charactersIgnoringModifiers;
    int32_t ch = plain.length ? [plain characterAtIndex:0] : 0;
    *out = (HostEvent){ .kind = 7u, .mods = translate_mods(e.modifierFlags),
                        .a = named ? named : ch, .b = e.keyCode, .t_ns = ts };
    return true;
}
// Apple Silicon Globe key virtual keycode (not yet named in Carbon Events.h).
#define UI_MAC_KEY_GLOBE 0xB3u

// Dedicated input-source / modifier keys that must pass through to AppKit/TSM
// rather than being dropped by the custom event pump.
static inline bool ui_is_input_source_key(unsigned short key_code) {
    switch (key_code) {
        case kVK_CapsLock:
        case kVK_Function:
        case UI_MAC_KEY_GLOBE:
        case kVK_JIS_Eisu:
        case kVK_JIS_Kana:
            return true;
        default:
            return false;
    }
}

// True when a keyDown event should be handed to AppKit instead of the panel's
// own key queue: dedicated input-source keys always, plus the default macOS
// input-source switching chords (Ctrl+Space, Ctrl+Option+Space) unless a
// shortcut recorder currently owns keyboard input.
static inline bool ui_should_forward_key_to_appkit(unsigned short key_code, uint32_t mods, bool shortcut_capture) {
    if (ui_is_input_source_key(key_code)) return true;
    if (!shortcut_capture && key_code == kVK_Space &&
        (mods == UI_MOD_CTRL || mods == (UI_MOD_CTRL | UI_MOD_OPT))) {
        return true;
    }
    return false;
}

static inline uint32_t ui_ascii_lower(uint32_t ch) {
    return (ch >= 'A' && ch <= 'Z') ? (ch + 32u) : ch;
}

static inline bool ui_is_printable_ascii(uint32_t ch) {
    return ch >= 32u && ch < 127u;
}

// Last-resort physical ANSI mapping used when an ASCII-capable UCKeyboardLayout
// is unavailable or yields no printable ASCII scalar for a Cmd/Ctrl chord.
static inline uint32_t ui_ansi_keycode_ascii(unsigned short key_code) {
    switch (key_code) {
        case kVK_ANSI_A: return 'a';
        case kVK_ANSI_B: return 'b';
        case kVK_ANSI_C: return 'c';
        case kVK_ANSI_D: return 'd';
        case kVK_ANSI_E: return 'e';
        case kVK_ANSI_F: return 'f';
        case kVK_ANSI_G: return 'g';
        case kVK_ANSI_H: return 'h';
        case kVK_ANSI_I: return 'i';
        case kVK_ANSI_J: return 'j';
        case kVK_ANSI_K: return 'k';
        case kVK_ANSI_L: return 'l';
        case kVK_ANSI_M: return 'm';
        case kVK_ANSI_N: return 'n';
        case kVK_ANSI_O: return 'o';
        case kVK_ANSI_P: return 'p';
        case kVK_ANSI_Q: return 'q';
        case kVK_ANSI_R: return 'r';
        case kVK_ANSI_S: return 's';
        case kVK_ANSI_T: return 't';
        case kVK_ANSI_U: return 'u';
        case kVK_ANSI_V: return 'v';
        case kVK_ANSI_W: return 'w';
        case kVK_ANSI_X: return 'x';
        case kVK_ANSI_Y: return 'y';
        case kVK_ANSI_Z: return 'z';
        case kVK_ANSI_0: case kVK_ANSI_Keypad0: return '0';
        case kVK_ANSI_1: case kVK_ANSI_Keypad1: return '1';
        case kVK_ANSI_2: case kVK_ANSI_Keypad2: return '2';
        case kVK_ANSI_3: case kVK_ANSI_Keypad3: return '3';
        case kVK_ANSI_4: case kVK_ANSI_Keypad4: return '4';
        case kVK_ANSI_5: case kVK_ANSI_Keypad5: return '5';
        case kVK_ANSI_6: case kVK_ANSI_Keypad6: return '6';
        case kVK_ANSI_7: case kVK_ANSI_Keypad7: return '7';
        case kVK_ANSI_8: case kVK_ANSI_Keypad8: return '8';
        case kVK_ANSI_9: case kVK_ANSI_Keypad9: return '9';
        case kVK_ANSI_Equal: case kVK_ANSI_KeypadEquals: return '=';
        case kVK_ANSI_Minus: case kVK_ANSI_KeypadMinus: return '-';
        case kVK_ANSI_RightBracket: return ']';
        case kVK_ANSI_LeftBracket: return '[';
        case kVK_ANSI_Quote: return '\'';
        case kVK_ANSI_Semicolon: return ';';
        case kVK_ANSI_Backslash: return '\\';
        case kVK_ANSI_Comma: return ',';
        case kVK_ANSI_Slash: case kVK_ANSI_KeypadDivide: return '/';
        case kVK_ANSI_Period: case kVK_ANSI_KeypadDecimal: return '.';
        case kVK_ANSI_Grave: return '`';
        case kVK_ANSI_KeypadMultiply: return '*';
        case kVK_ANSI_KeypadPlus: return '+';
        default: return 0u;
    }
}

static inline uint32_t ui_translate_layout_ascii(const UCKeyboardLayout *layout, UInt32 kbd_type,
                                                 unsigned short key_code, UInt32 mod_state) {
    if (!layout) return 0u;
    UInt32 dead = 0u;
    UniChar chars[4] = { 0, 0, 0, 0 };
    UniCharCount actual_len = 0u;
    OSStatus st = UCKeyTranslate(layout, key_code, kUCKeyActionDown, mod_state, kbd_type,
                                 1u << kUCKeyTranslateNoDeadKeysBit, &dead, 4u, &actual_len, chars);
    if (st != noErr || actual_len == 0u) return 0u;
    uint32_t cp = (uint32_t)chars[0];
    return ui_is_printable_ascii(cp) ? ui_ascii_lower(cp) : 0u;
}

static inline uint32_t ui_number_row_digit(unsigned short key_code) {
    switch (key_code) {
        case kVK_ANSI_0: return '0';
        case kVK_ANSI_1: return '1';
        case kVK_ANSI_2: return '2';
        case kVK_ANSI_3: return '3';
        case kVK_ANSI_4: return '4';
        case kVK_ANSI_5: return '5';
        case kVK_ANSI_6: return '6';
        case kVK_ANSI_7: return '7';
        case kVK_ANSI_8: return '8';
        case kVK_ANSI_9: return '9';
        default: return 0u;
    }
}

// Resolve a chord's lowercase key scalar. For Cmd/Ctrl chords without Option,
// number-row keys resolve to their ASCII digit (so AZERTY/Czech Cmd+1 yields '1'
// instead of '&' or '+'). Other printable ASCII stays untouched so US, Dvorak,
// AZERTY, QWERTZ, and Command-mapped layouts keep their own keys. When Cmd or
// Ctrl is held and the active layout produced a non-ASCII or empty character
// (e.g. Cyrillic, Greek, Hebrew, Arabic, Korean), translate the hardware keycode
// through `ascii_layout` (with ANSI fallback). Plain, Shift, and Option-only
// input is never remapped.
static inline uint32_t ui_resolve_shortcut_scalar(uint32_t ch, uint32_t mods, unsigned short key_code,
                                                  const UCKeyboardLayout *ascii_layout, UInt32 kbd_type) {
    ch = ui_ascii_lower(ch);
    if ((mods & (UI_MOD_CMD | UI_MOD_CTRL)) == 0u) return ch;
    if (ch >= 0xF700u && ch <= 0xF8FFu) return ch;
    uint32_t num_digit = ((mods & UI_MOD_OPT) == 0u) ? ui_number_row_digit(key_code) : 0u;
    if (num_digit != 0u) {
        if (ch >= '0' && ch <= '9') return ch;
        if (ascii_layout) {
            uint32_t shifted = ui_translate_layout_ascii(ascii_layout, kbd_type, key_code, (UInt32)(shiftKey >> 8));
            if (shifted >= '0' && shifted <= '9') return shifted;
        }
        return num_digit;
    }
    if (ui_is_printable_ascii(ch)) return ch;
    if (ascii_layout) {
        if ((mods & UI_MOD_CMD) != 0u) {
            uint32_t cmd_ch = ui_translate_layout_ascii(ascii_layout, kbd_type, key_code, (UInt32)(cmdKey >> 8));
            if (cmd_ch != 0u) return cmd_ch;
        }
        uint32_t plain_ch = ui_translate_layout_ascii(ascii_layout, kbd_type, key_code, 0u);
        if (plain_ch != 0u) return plain_ch;
    }
    uint32_t ansi = ui_ansi_keycode_ascii(key_code);
    return ansi != 0u ? ansi : ch;
}

// Main-thread wrapper that queries the current ASCII-capable layout only when a
// Cmd/Ctrl chord actually needs a fallback or number-row digit resolution.
static inline uint32_t ui_resolve_shortcut_scalar_current(uint32_t ch, uint32_t mods, unsigned short key_code) {
    uint32_t lowered = ui_ascii_lower(ch);
    if ((mods & (UI_MOD_CMD | UI_MOD_CTRL)) == 0u ||
        (lowered >= 0xF700u && lowered <= 0xF8FFu)) {
        return lowered;
    }
    bool needs_digit = (mods & UI_MOD_OPT) == 0u &&
                       ui_number_row_digit(key_code) != 0u &&
                       (lowered < '0' || lowered > '9');
    if (!needs_digit && ui_is_printable_ascii(lowered)) {
        return lowered;
    }
    TISInputSourceRef src = TISCopyCurrentASCIICapableKeyboardLayoutInputSource();
    CFDataRef data = src ? (CFDataRef)TISGetInputSourceProperty(src, kTISPropertyUnicodeKeyLayoutData) : NULL;
    const UCKeyboardLayout *layout = data ? (const UCKeyboardLayout *)CFDataGetBytePtr(data) : NULL;
    UInt32 kbd_type = layout ? LMGetKbdType() : 0u;
    uint32_t resolved = ui_resolve_shortcut_scalar(lowered, mods, key_code, layout, kbd_type);
    if (src) CFRelease(src);
    return resolved;
}
