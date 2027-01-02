// Accessibility context snapshot, TIS keyboard layout cache, layout-aware paste-back & snippet expansion
// (libs/switchblade_host/mac/desktop_ax_mac.m).
#include "desktop_internal.h"
#include "ax_selection.h"
#include "open_dialog.h"
#include <os/log.h>
#include <sys/stat.h>

@implementation SBAXSelection
@end
static void ax_open_dialog_clear(SwitchbladeDesktop *d);
static void ax_probe_open_dialog(SwitchbladeDesktop *d, pid_t pid, uint64_t my_seq);
#include <stdio.h>
#include <string.h>
#include <unistd.h>

void ax_init_global_timeout(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        AXUIElementRef sysWide = AXUIElementCreateSystemWide();
        if (sysWide) {
            AXUIElementSetMessagingTimeout(sysWide, 0.05f);
            CFRelease(sysWide);
        }
    });
}

dispatch_queue_t ax_serial_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = g2_serial_queue("com.kitlangton.switchblade.ax", QOS_CLASS_UNSPECIFIED);
    });
    return q;
}

bool ax_is_password_manager_bundle(NSString *bid) {
    return g2_is_password_manager_app_id(bid);
}

static void ax_copy_attr_str(AXUIElementRef el, CFStringRef attr, char *dst, size_t dst_cap) {
    g2_copy_tsv_field(g2_ax_copy_nsstring(el, attr), dst, dst_cap);
}

uint64_t ax_capture_metadata(SwitchbladeDesktop *d) {
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    pid_t self_pid = getpid();
    pid_t pid = front ? front.processIdentifier : 0;
    NSString *bundle = front.bundleIdentifier;
    if (pid <= 0 || pid == self_pid || [bundle isEqualToString:@"com.apple.loginwindow"]) {
        pid_t fallback = (pid_t)atomic_load(&d->last_external_pid);
        if (fallback > 0 && fallback != self_pid) {
            NSRunningApplication *prev = [NSRunningApplication runningApplicationWithProcessIdentifier:fallback];
            if (prev && !prev.terminated && ![prev.bundleIdentifier isEqualToString:@"com.apple.loginwindow"]) {
                front = prev;
                pid = fallback;
                bundle = prev.bundleIdentifier;
            }
        }
    } else {
        atomic_store(&d->last_external_pid, (int32_t)pid);
    }
    pthread_mutex_lock(&d->ax_mu);
    uint64_t seq = d->ax.seq + 1uLL;
    if (d->ax.selection) CFRelease(d->ax.selection);
    memset(&d->ax, 0, sizeof(d->ax));
    d->ax.seq = seq;
    ax_open_dialog_clear(d);
    if (pid > 0 && pid != self_pid && ![bundle isEqualToString:@"com.apple.loginwindow"]) {
        d->ax.pid = pid;
        d->ax.status = ax_is_password_manager_bundle(bundle) ? AxSecure : AxPending;
        g2_copy_tsv_field(bundle, d->ax.bundle, sizeof(d->ax.bundle));
        g2_copy_tsv_field(front.localizedName, d->ax.app, sizeof(d->ax.app));
    }
    pthread_mutex_unlock(&d->ax_mu);
    return seq;
}

// Only fixed labels and the result code enter the unified log. No app, window,
// command, content, lengths, paths, PIDs or element descriptions.
static void ax_report(const char *launch, const char *stage, AxResult result) {
    if (result == AxReady || result == AxEmpty) return;
    static os_log_t log;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ log = os_log_create("com.anomaly.switchblade", "ai-selection"); });
    os_log(log, "ai-selection launch=%{public}s stage=%{public}s result=%{public}u",
           launch, stage, (unsigned)result);
}

// Reserve a new generation before Blood orders the palette out. Never join
// the passive summon read: even fast Return requires fresh post-handoff focus.
uint64_t switchblade_mac_ai_capture_selection(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless) {
        ax_report("command", "start", 0);
        return 0;
    }
    bool palette = atomic_load(&d->visible);
    if (!palette) ax_capture_metadata(d);
    pthread_mutex_lock(&d->ax_mu);
    if (palette) {
        d->ax.parent_seq = d->ax.seq;
        d->ax.seq++;
        if (d->ax.pid && d->ax.status != AxSecure && d->ax.status != AxChanged)
            d->ax.status = AxPending;
    }
    d->ax.command = true;
    uint64_t seq = d->ax.seq;
    pthread_mutex_unlock(&d->ax_mu);
    ax_capture_after_show(d, seq);
    return seq;
}

// Both Chromium and Electron debounce accessibility activation for two seconds.
// Ask only on a failed read, once per process, so another summon doesn't reset
// that timer. Don't change unrelated apps or disable another AX client's request.
static bool ax_warm_web_app(AXUIElementRef app, NSRunningApplication *target) {
    CFStringRef attr = ax_activation_attribute(target.bundleIdentifier);
    if (!attr) attr = ax_activation_attribute_for_app(target.bundleIdentifier, ax_is_electron_app_url(target.bundleURL));
    if (!attr) return false;
    static NSMapTable<NSRunningApplication *, NSNumber *> *requested;
    if (!requested) requested = [NSMapTable strongToStrongObjectsMapTable];
    for (NSRunningApplication *old in requested.keyEnumerator.allObjects)
        if (old.terminated) [requested removeObjectForKey:old];
    NSNumber *started = [requested objectForKey:target];
    double now = NSProcessInfo.processInfo.systemUptime;
    if (started) return now - started.doubleValue < 2.5;
    CFTypeRef enabled = NULL;
    AXUIElementCopyAttributeValue(app, attr, &enabled);
    if ([CFBridgingRelease(enabled) isEqual:@YES]) return false;
    AXError err = AXUIElementSetAttributeValue(app, attr, kCFBooleanTrue);
    if (err != kAXErrorSuccess) return false;
    [requested setObject:@(now) forKey:target];
    return true;
}

// A nonactivating panel can take key even while the source app stays frontmost.
static AxResult ax_validate_target(SwitchbladeDesktop *d, pid_t pid, uint64_t seq) {
    if (!AXIsProcessTrusted()) return AxNoGrant;
    if (IsSecureEventInputEnabled()) return AxSecure;
    pthread_mutex_lock(&d->ax_mu);
    bool current = d->ax.seq == seq && d->ax.pid == pid && !d->ax.displaced;
    bool command = d->ax.command;
    pthread_mutex_unlock(&d->ax_mu);
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (ax_is_password_manager_bundle(front.bundleIdentifier)) return AxSecure;
    return ax_front_state(pid, front.terminated ? 0 : front.processIdentifier, getpid(),
                          atomic_load(&d->last_external_pid), atomic_load(&d->visible), command, current);
}

static AxResult ax_sample(SwitchbladeDesktop *d, pid_t pid, uint64_t seq, SBAXSelection *prior,
                          AxProbe *probe, SBAXSelection **out) {
    probe->stage = "handoff";
    AxResult valid = ax_wait_for_front(^AxResult{
        return ax_validate_target(d, pid, seq);
    }, ^(unsigned ms) { usleep(ms * 1000); });
    if (valid != AxReady) return valid;
    probe->stage = "target";
    NSRunningApplication *target = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (!target || target.terminated) return AxNoFocus;
    if (ax_is_password_manager_bundle(target.bundleIdentifier)) return AxSecure;
    id app = CFBridgingRelease(AXUIElementCreateApplication(pid));
    if (!app) return AxNoFocus;
    double deadline = NSProcessInfo.processInfo.systemUptime + (prior.bytes.length ? 0.65 : 2.85);
    AxRead read = ^AXError(id node, CFStringRef attr, id parameter, id *value) {
        *value = nil;
        if (NSProcessInfo.processInfo.systemUptime >= deadline) return kAXErrorCannotComplete;
        if (!node) {
            // Never inspect a foreign element. The system link can point to the
            // disappearing panel for a turn even after orderOut has returned.
            AXUIElementRef system = AXUIElementCreateSystemWide();
            if (!system) return kAXErrorNoValue;
            CFTypeRef ref = NULL;
            AXError err = AXUIElementCopyAttributeValue(system, kAXFocusedUIElementAttribute, &ref);
            CFRelease(system);
            id focus = CFBridgingRelease(ref);
            if (err) return err;
            pid_t owner = 0;
            if (!ref || CFGetTypeID(ref) != AXUIElementGetTypeID() ||
                AXUIElementGetPid((AXUIElementRef)ref, &owner)) return kAXErrorInvalidUIElement;
            if (owner == getpid()) return kAXErrorCannotComplete;
            if (owner != pid) return kAXErrorInvalidUIElement;
            *value = focus;
            return kAXErrorSuccess;
        }
        AXUIElementRef element = (__bridge AXUIElementRef)node;
        pid_t owner = 0;
        if (!element || CFGetTypeID(element) != AXUIElementGetTypeID() ||
            AXUIElementGetPid(element, &owner) || owner != pid) return kAXErrorInvalidUIElement;
        AXUIElementSetMessagingTimeout(element, 0.08f);
        CFTypeRef ref = NULL;
        AXError err = parameter ?
            AXUIElementCopyParameterizedAttributeValue(element, attr, (__bridge CFTypeRef)parameter, &ref) :
            AXUIElementCopyAttributeValue(element, attr, &ref);
        *value = CFBridgingRelease(ref);
        return err;
    };
    AxResult result = ax_capture_selection(read, ax_live_settable(pid, deadline, 0.08f), app, prior, SWITCHBLADE_AX_SEL_CAP, ^bool{
        return ax_validate_target(d, pid, seq) == AxReady && ax_warm_web_app((__bridge AXUIElementRef)app, target);
    }, ^bool(unsigned ms) {
        if (NSProcessInfo.processInfo.systemUptime + ms / 1000.0 > deadline) return false;
        usleep(ms * 1000);
        return ax_validate_target(d, pid, seq) == AxReady;
    }, probe, out);
    valid = ax_validate_target(d, pid, seq);
    if (valid != AxReady) probe->stage = "foreground";
    return valid == AxReady ? result : valid;
}

static bool ax_capture_phase1(SwitchbladeDesktop *d, uint64_t my_seq) {
    pthread_mutex_lock(&d->ax_mu);
    bool current = d->ax.seq == my_seq;
    bool command = d->ax.command;
    const char *launch = d->ax.parent_seq ? "palette" : "hotkey";
    AxResult status = d->ax.status;
    pid_t pid = d->ax.pid;
    SBAXSelection *prior = (__bridge SBAXSelection *)d->ax.selection;
    pthread_mutex_unlock(&d->ax_mu);
    if (!current) return false;
    if (!pid || status != AxPending) {
        if (command) ax_report(launch, "metadata", pid ? status : AxNoFocus);
        return true;
    }

    ax_init_global_timeout();
    if (!command && atomic_load(&d->visible)) ax_probe_open_dialog(d, pid, my_seq);
    SBAXSelection *selection = nil;
    AxProbe probe = {0};
    status = ax_sample(d, pid, my_seq, prior, &probe, &selection);
    char title[256] = {0}, doc[512] = {0};
    // Optional context must not delay an explicit refresh or change its target.
    if (!command && atomic_load(&d->visible) && status != AxSecure && status != AxNoGrant &&
        status != AxChanged) {
        AXUIElementRef app = AXUIElementCreateApplication(pid);
        if (app) {
            AXUIElementSetMessagingTimeout(app, 0.05f);
            CFTypeRef win = NULL;
            if (!AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute, &win) && win) {
                AXUIElementSetMessagingTimeout((AXUIElementRef)win, 0.05f);
                ax_copy_attr_str((AXUIElementRef)win, kAXTitleAttribute, title, sizeof(title));
                ax_copy_attr_str((AXUIElementRef)win, kAXDocumentAttribute, doc, sizeof(doc));
                CFRelease(win);
            }
            CFRelease(app);
        }
    }
    pthread_mutex_lock(&d->ax_mu);
    current = d->ax.seq == my_seq;
    if (current || (!command && d->ax.parent_seq == my_seq)) {
        // The serial queue publishes any constraints from an interrupted
        // summon before its explicit refresh starts. Never publish old bytes
        // as a ready result or wake a newer command with a stale event.
        if (current) d->ax.status = status;
        if (current && !command) {
            strlcpy(d->ax.win_title, title, sizeof(d->ax.win_title));
            strlcpy(d->ax.doc_path, doc, sizeof(d->ax.doc_path));
        }
        if (d->ax.selection) CFRelease(d->ax.selection);
        SBAXSelection *keep = status == AxReady ? selection : nil;
        if (!command && status != AxSecure && status != AxNoGrant && !d->ax.displaced)
            keep = keep ?: probe.anchor;
        d->ax.selection = keep ? CFBridgingRetain(keep) : NULL;
    }
    pthread_mutex_unlock(&d->ax_mu);
    if (current && command) ax_report(launch, probe.stage, status);
    return current;
}

bool ax_selection_matches(SwitchbladeDesktop *d, pid_t pid, uint64_t seq) {
    pthread_mutex_lock(&d->ax_mu);
    SBAXSelection *original = d->ax.seq == seq && d->ax.status == AxReady ?
        (__bridge SBAXSelection *)d->ax.selection : nil;
    pthread_mutex_unlock(&d->ax_mu);
    SBAXSelection *current = nil;
    if (!ax_can_replace_selection(original)) return false;
    AxProbe probe = {0};
    AxResult result = ax_sample(d, pid, seq, original, &probe, &current);
    ax_report("paste", probe.stage, result);
    return result == AxReady;
}

void ax_capture_after_show(SwitchbladeDesktop *d, uint64_t seq) {
    dispatch_async(ax_serial_queue(), ^{
        @autoreleasepool {
            if (desktop_current() != d) return;
            if (ax_capture_phase1(d, seq)) on_async_data_ready(d, SWITCHBLADE_MENU_CONTEXT_READY);
        }
    });
}

static pthread_mutex_t g_kc_mu = PTHREAD_MUTEX_INITIALIZER;
static unichar g_kc_cache[128];
static unichar g_kc_cmd_cache[128];
static _Atomic uint64_t g_kc_gen = 1uLL;
static _Atomic uint64_t g_kc_built_gen = 0uLL;

static void on_tis_input_source_changed(CFNotificationCenterRef center, void *observer, CFNotificationName name, const void *obj, CFDictionaryRef info) {
    (void)center; (void)observer; (void)name; (void)obj; (void)info;
    atomic_fetch_add(&g_kc_gen, 1uLL);
}

static void refresh_keycode_cache(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        CFNotificationCenterAddObserver(
            CFNotificationCenterGetDistributedCenter(), NULL,
            on_tis_input_source_changed, kTISNotifySelectedKeyboardInputSourceChanged,
            NULL, CFNotificationSuspensionBehaviorDeliverImmediately
        );
    });
    uint64_t target_gen = atomic_load(&g_kc_gen);
    unichar local_kc[128] = {0};
    unichar local_cmd[128] = {0};
    TISInputSourceRef src = TISCopyCurrentKeyboardLayoutInputSource();
    CFDataRef data = src ? (CFDataRef)TISGetInputSourceProperty(src, kTISPropertyUnicodeKeyLayoutData) : NULL;
    if (!data) {
        if (src) CFRelease(src);
        src = TISCopyCurrentASCIICapableKeyboardLayoutInputSource();
        data = src ? (CFDataRef)TISGetInputSourceProperty(src, kTISPropertyUnicodeKeyLayoutData) : NULL;
    }
    if (data) {
        const UCKeyboardLayout *layout = (const UCKeyboardLayout *)CFDataGetBytePtr(data);
        UInt32 kbd_type = LMGetKbdType();
        UInt32 cmd_mods = (UInt32)(cmdKey >> 8);
        for (unsigned short kc = 0; kc < 128; kc++) {
            UInt32 dead = 0;
            UniChar chars[4] = {0, 0, 0, 0};
            UniCharCount actual_len = 0;
            if (UCKeyTranslate(layout, kc, kUCKeyActionDown, 0, kbd_type,
                               1u << kUCKeyTranslateNoDeadKeysBit, &dead, 4, &actual_len, chars) == noErr && actual_len > 0) {
                unichar c = chars[0];
                if (c >= 'A' && c <= 'Z') c = (unichar)(c + 32);
                local_kc[kc] = c;
            }
            dead = 0;
            actual_len = 0;
            if (UCKeyTranslate(layout, kc, kUCKeyActionDown, cmd_mods, kbd_type,
                               1u << kUCKeyTranslateNoDeadKeysBit, &dead, 4, &actual_len, chars) == noErr && actual_len > 0) {
                unichar c = chars[0];
                if (c >= 'A' && c <= 'Z') c = (unichar)(c + 32);
                local_cmd[kc] = c;
            }
        }
    }
    if (src) CFRelease(src);
    pthread_mutex_lock(&g_kc_mu);
    memcpy(g_kc_cache, local_kc, sizeof(g_kc_cache));
    memcpy(g_kc_cmd_cache, local_cmd, sizeof(g_kc_cmd_cache));
    if (atomic_load(&g_kc_gen) == target_gen) {
        atomic_store(&g_kc_built_gen, target_gen);
    }
    pthread_mutex_unlock(&g_kc_mu);
}

CGKeyCode layout_cmd_keycode_for_char(unichar target, CGKeyCode fallback) {
    if (atomic_load(&g_kc_built_gen) != atomic_load(&g_kc_gen)) refresh_keycode_cache();
    CGKeyCode found = fallback;
    pthread_mutex_lock(&g_kc_mu);
    for (unsigned short kc = 0; kc < 128; kc++) {
        if (g_kc_cmd_cache[kc] == target) { found = (CGKeyCode)kc; goto done; }
    }
    for (unsigned short kc = 0; kc < 128; kc++) {
        if (g_kc_cache[kc] == target) { found = (CGKeyCode)kc; goto done; }
    }
done:
    pthread_mutex_unlock(&g_kc_mu);
    return found;
}

uint64_t switchblade_mac_ax_read_context(uint64_t host, uint8_t *buf, uint64_t cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !buf || cap == 0 || d->headless) return 0;
    // A hidden system command needs live app metadata. Reading a ContextReady event
    // must not start another capture and erase the hotkey's completed selection.
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    bool visible = atomic_load(&d->visible);
    pthread_mutex_lock(&d->ax_mu);
    if (!visible && !(d->ax.command && d->ax.status == AxPending) &&
        (!front || front.processIdentifier != d->ax.pid)) {
        pthread_mutex_unlock(&d->ax_mu);
        char name[128], bundle[128];
        g2_copy_tsv_field(front.localizedName, name, sizeof(name));
        g2_copy_tsv_field(front.bundleIdentifier, bundle, sizeof(bundle));
        int n = snprintf((char *)buf, cap, "9\t%d\t%s\t%s\t\t\t0\n", front.processIdentifier, name, bundle);
        return n > 0 && (uint64_t)n < cap ? (uint64_t)n : 0;
    }
    SBAXSelection *selection = (__bridge SBAXSelection *)d->ax.selection;
    uint8_t status = d->ax.status;
    if (status == AxReady) {
        if (d->ax.displaced || (d->ax.command && visible)) status = AxChanged;
        else if (!AXIsProcessTrusted()) status = AxNoGrant;
        else if (IsSecureEventInputEnabled() || ax_is_password_manager_bundle(front.bundleIdentifier)) status = AxSecure;
        else if (front.processIdentifier != d->ax.pid && !(visible && front.processIdentifier == getpid() &&
                 atomic_load(&d->last_external_pid) == d->ax.pid)) status = AxChanged;
    }
    NSData *bytes = status == AxReady ? selection.bytes : nil;
    uint32_t sel_len = (uint32_t)bytes.length;
    int hdr_len = snprintf(
        (char *)buf,
        (size_t)cap,
        "%u\t%d\t%s\t%s\t%s\t%s\t%u\t%llu\n",
        (unsigned)status,
        (int)d->ax.pid,
        d->ax.app,
        d->ax.bundle,
        d->ax.win_title,
        d->ax.doc_path,
        (unsigned)sel_len, (unsigned long long)d->ax.seq
    );
    uint64_t total = 0;
    if (hdr_len > 0) {
        uint64_t h = ((uint64_t)hdr_len < cap) ? (uint64_t)hdr_len : cap;
        total = h;
        if (sel_len > 0 && total < cap) {
            uint64_t copy_n = g2_utf8_floor((const uint8_t *)bytes.bytes, sel_len, (size_t)(cap - total));
            memcpy(buf + total, bytes.bytes, (size_t)copy_n);
            total += copy_n;
        }
    }
    pthread_mutex_unlock(&d->ax_mu);
    return total;
}

static bool desktop_can_type_unicode_inline(NSString *text) {
    NSUInteger n = text ? text.length : 0u;
    if (n == 0u || n > 256u) return false;
    for (NSUInteger i = 0; i < n; i++) {
        unichar c = [text characterAtIndex:i];
        if (c < 0x20u || c == 0x7Fu) return false;
    }
    return true;
}

bool desktop_target_still_focused(pid_t target_pid) {
    if (target_pid <= 0 || target_pid == getpid()) return false;
    if (IsSecureEventInputEnabled()) return false;
    if ([NSRunningApplication currentApplication].active) return false;
    NSRunningApplication *cur = [NSWorkspace sharedWorkspace].frontmostApplication;
    if (!cur || cur.terminated || cur.processIdentifier != target_pid) return false;
    if (ax_is_password_manager_bundle(cur.bundleIdentifier)) return false;
    return true;
}

static PasteDispatch desktop_post_unicode_chunks(CGEventSourceRef src, pid_t target_pid, NSString *text) {
    NSUInteger n = text.length;
    NSUInteger off = 0u;
    while (off < n) {
        if (!desktop_target_still_focused(target_pid)) return off ? PastePartial : PasteCancelled;
        NSUInteger step = (n - off) > 16u ? 16u : (n - off);
        if (step > 1u) {
            unichar last = [text characterAtIndex:(off + step - 1u)];
            if (last >= 0xD800u && last <= 0xDBFFu) step--;
        }
        UniChar chunk[16];
        [text getCharacters:chunk range:NSMakeRange(off, step)];
        if (!desktop_post_synth_key(src, (CGKeyCode)0, 0, chunk, (UniCharCount)step)) return off ? PastePartial : PasteCancelled;
        off += step;
    }
    return PasteSent;
}

// Step the caret `cursor_back` extended grapheme clusters left with kVK_LeftArrow. Every 8 presses
// re-checks that the target app still holds focus, so switching apps mid-burst stops immediately.
// flags = 0 keeps a held Command from turning the arrows into line navigation, and the synthetic tag
// makes the snippet event tap ignore them.
bool desktop_post_left_arrows(CGEventSourceRef src, pid_t target_pid, uint64_t cursor_back) {
    if (!src || cursor_back == 0uLL || cursor_back > DESKTOP_CURSOR_BACK_MAX) return true;
    const CGKeyCode kLeftArrow = (CGKeyCode)123; // kVK_LeftArrow
    for (uint64_t i = 0uLL; i < cursor_back; i++) {
        if ((i & 7uLL) == 0uLL && !desktop_target_still_focused(target_pid)) return false;
        desktop_post_synth_key(src, kLeftArrow, 0, NULL, 0);
    }
    return true;
}

PasteDispatch desktop_paste_verified(SwitchbladeDesktop *d, pid_t pid, uint64_t seq, NSString *answer) {
    if (atomic_load(&d->visible) || !desktop_target_still_focused(pid) ||
        !ax_can_post_events()) return PasteCancelled;
    if (desktop_can_type_unicode_inline(answer) && pasteboard_has_lazy_promises(NSPasteboard.generalPasteboard)) {
        CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
        if (!src) return PasteCancelled;
        PasteDispatch outcome = desktop_post_unicode_chunks(src, pid, answer);
        CFRelease(src);
        return outcome;
    }
    return desktop_paste_verified_text(d, pid, seq, answer) ? PasteSent : PasteCancelled;
}

uint64_t switchblade_mac_ax_paste_back(uint64_t host, const uint8_t *buf, uint64_t len, uint64_t cursor_back) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !buf || len == 0 || d->headless) return 0;
    @autoreleasepool {
        NSString *text = g2_ns_from_utf8(buf, len);
        if (text.length == 0) return 0;
        if (desktop_can_type_unicode_inline(text) && pasteboard_has_lazy_promises([NSPasteboard generalPasteboard])) {
            pid_t prev_pid = 0;
            uint64_t expected_seq = 0;
            bool panel_visible = false;
            if (!desktop_prepare_paste_target(d, &prev_pid, &expected_seq, &panel_visible)) return 0;
            if (panel_visible) {
                (void)switchblade_mac_on_set_visible(host, 0uLL);
                (void)blood_ui_hide_to_app(host, (int32_t)prev_pid);
            }
            NSString *copied = [text copy];
            int32_t ticket = desktop_paste_ticket();
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(70 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
                if (desktop_current() != d) return;
                pthread_mutex_lock(&d->ax_mu);
                bool same_ctx = (d->ax.seq == expected_seq);
                pthread_mutex_unlock(&d->ax_mu);
                PasteDispatch sent = PasteCancelled;
                if (same_ctx && desktop_target_still_focused(prev_pid)) {
                    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
                    if (src) {
                        sent = desktop_post_unicode_chunks(src, prev_pid, copied);
                        if (sent == PasteSent) (void)desktop_post_left_arrows(src, prev_pid, cursor_back);
                        CFRelease(src);
                    }
                }
                int32_t event = sent == PastePartial ? SWITCHBLADE_MENU_PASTE_PARTIAL : SWITCHBLADE_MENU_PASTE_DISPATCHED;
                desktop_post_menu(d, event, sent == PasteSent ? ticket : -ticket);
            });
            return (uint64_t)ticket;
        }
        return desktop_run_paste_back_tx(host, d, true, cursor_back, ^bool(NSPasteboard *pb) {
            [pb clearContents];
            return [pb setString:text forType:NSPasteboardTypeString] ? true : false;
        });
    }
}

uint64_t switchblade_mac_ax_paste_back_image(uint64_t host, const uint8_t *path, uint64_t path_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !path || path_len == 0 || d->headless) return 0;
    @autoreleasepool {
        return desktop_run_paste_back_tx(host, d, false, 0uLL, ^bool(NSPasteboard *pb) {
            (void)pb;
            return gui2_sys_write_pasteboard_image(path, path_len) != 0;
        });
    }
}

void switchblade_desktop_expand_snippet_for_pid(pid_t expected_pid, NSUInteger backspace_utf16_count, NSString *expanded_text, uint64_t cursor_back) {
    if (!expanded_text || expanded_text.length == 0) return;
    SwitchbladeDesktop *d = desktop_current();
    if (!d || d->headless) return;
    if (!ax_can_post_events()) return;

    NSRunningApplication *front = [NSWorkspace sharedWorkspace].frontmostApplication;
    if (!front || front.terminated || front.processIdentifier == getpid()) return;
    pid_t target_pid = (expected_pid > 0) ? expected_pid : front.processIdentifier;
    if (front.processIdentifier != target_pid) return;
    if (!desktop_target_still_focused(target_pid)) return;

    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (!src) return;

    if (backspace_utf16_count > 0 && backspace_utf16_count <= 64) {
        // Recheck frontmost target_pid before the first synthetic Delete and every 8 backspaces so
        // switching focus mid-expansion aborts immediately without deleting in another app.
        const CGKeyCode kDeleteKey = (CGKeyCode)51; // kVK_Delete
        for (NSUInteger i = 0; i < backspace_utf16_count; i++) {
            if ((i & 7u) == 0u && !desktop_target_still_focused(target_pid)) {
                CFRelease(src);
                return;
            }
            desktop_post_synth_key(src, kDeleteKey, 0, NULL, 0);
        }
    }

    if (!desktop_target_still_focused(target_pid)) {
        CFRelease(src);
        return;
    }

    if (desktop_can_type_unicode_inline(expanded_text) && pasteboard_has_lazy_promises([NSPasteboard generalPasteboard])) {
        PasteDispatch sent = desktop_post_unicode_chunks(src, target_pid, expanded_text);
        if (sent == PasteSent) {
            (void)desktop_post_left_arrows(src, target_pid, cursor_back);
        } else if (sent == PastePartial) {
            // A global snippet has no queue ticket. Surface the warning without consuming a card.
            desktop_post_menu(d, SWITCHBLADE_MENU_PASTE_PARTIAL, 0);
        }
        CFRelease(src);
        return;
    }

    NSInteger written_cc = -1;
    bool wrote = desktop_paste_tx_write(d, false, &written_cc, ^bool(NSPasteboard *pb) {
        [pb clearContents];
        if (![pb setString:expanded_text forType:NSPasteboardTypeString]) return false;
        [pb setString:@"" forType:@"org.nspasteboard.AutoGeneratedType"];
        return true;
    });
    if (!wrote) {
        CFRelease(src);
        return;
    }

    NSRunningApplication *front_now = [NSWorkspace sharedWorkspace].frontmostApplication;
    if (IsSecureEventInputEnabled() || !front_now || front_now.processIdentifier != target_pid) {
        CFRelease(src);
        pasteboard_restore_if_unchanged(d, written_cc);
        return;
    }

    CGKeyCode v_kc = layout_cmd_keycode_for_char((unichar)'v', (CGKeyCode)0x09);
    desktop_post_synth_key(src, v_kc, kCGEventFlagMaskCommand, NULL, 0);
    CFRelease(src);

    if (cursor_back > 0uLL && cursor_back <= DESKTOP_CURSOR_BACK_MAX) {
        // Step back well after ⌘V has inserted the text and well before the pasteboard restore.
        dispatch_after(
            dispatch_time(DISPATCH_TIME_NOW, (int64_t)(DESKTOP_CURSOR_ARROW_DELAY_MS * NSEC_PER_MSEC)),
            dispatch_get_main_queue(),
            ^{
                if (desktop_current() != d || !desktop_target_still_focused(target_pid)) return;
                CGEventSourceRef arrow_src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
                if (!arrow_src) return;
                (void)desktop_post_left_arrows(arrow_src, target_pid, cursor_back);
                CFRelease(arrow_src);
            }
        );
    }

    dispatch_after(
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)(250 * NSEC_PER_MSEC)),
        dispatch_get_main_queue(),
        ^{
            pasteboard_restore_if_unchanged(d, written_cc);
        }
    );
}

@implementation SBOpenDialogSnap
@end

static pthread_mutex_t g_od_mu = PTHREAD_MUTEX_INITIALIZER;
static SwitchbladeDesktop *g_od_desktop = NULL;
static uint64_t g_od_host = 0, g_od_seq = 0;
static SBOpenDialogSnap *g_od_snap = nil;

static dispatch_queue_t ax_od_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ q = g2_serial_queue("com.kitlangton.switchblade.ax.dialog", QOS_CLASS_USER_INITIATED); });
    return q;
}

static void ax_open_dialog_clear(SwitchbladeDesktop *d) {
    SBOpenDialogSnap *old = nil;
    pthread_mutex_lock(&g_od_mu);
    if (!d || g_od_desktop == d) { old = g_od_snap; g_od_snap = nil; g_od_desktop = NULL; g_od_host = 0; g_od_seq = 0; }
    pthread_mutex_unlock(&g_od_mu);
    (void)old;
}

DESKTOP_INTERNAL void ax_open_dialog_shutdown(SwitchbladeDesktop *d) {
    ax_open_dialog_clear(d);
    dispatch_sync(ax_od_queue(), ^{});
    ax_open_dialog_clear(d);
}

static void ax_od_toast(uint64_t host, const char *msg, uint64_t ttl_ms) {
    if (atomic_load(&g_active_host) != host) return;
    (void)switchblade_mac_ai_toast(host, (const uint8_t *)msg, (uint64_t)strlen(msg), ttl_ms);
}

static AxResult ax_od_front_state(SwitchbladeDesktop *d, pid_t pid, uint64_t seq, NSString *bundle, bool require_hidden) {
    if (desktop_current() != d || atomic_load(&g_active_host) != d->host) return AxChanged;
    if (!AXIsProcessTrusted()) return AxNoGrant;
    if (IsSecureEventInputEnabled()) return AxSecure;
    pthread_mutex_lock(&d->ax_mu);
    bool current = (d->ax.seq == seq && d->ax.pid == pid && !d->ax.displaced);
    pthread_mutex_unlock(&d->ax_mu);
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (ax_is_password_manager_bundle(front.bundleIdentifier)) return AxSecure;
    if (front && !front.terminated && front.processIdentifier == pid &&
        bundle && ![(front.bundleIdentifier ?: @"") isEqualToString:bundle]) return AxChanged;
    return ax_front_state(pid, (front && !front.terminated) ? front.processIdentifier : 0,
                          getpid(), (pid_t)atomic_load(&d->last_external_pid),
                          atomic_load(&d->visible), require_hidden, current);
}

static SBOpenDialogSnap *ax_od_probe_once(pid_t pid, double deadline, float timeout_s, bool allow_main, bool *no_win) {
    if (no_win) *no_win = false;
    NSRunningApplication *target = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (!target || target.terminated || ax_is_password_manager_bundle(target.bundleIdentifier)) return nil;
    id app = CFBridgingRelease(AXUIElementCreateApplication(pid));
    if (!app) return nil;
    return od_probe(od_live_reader(pid, deadline, timeout_s), od_live_settable(pid, deadline, timeout_s),
                    od_live_wids(pid, deadline), app, pid, allow_main, no_win);
}

static void ax_probe_open_dialog(SwitchbladeDesktop *d, pid_t pid, uint64_t my_seq) {
    if (ax_od_front_state(d, pid, my_seq, nil, false) != AxReady) return;
    SBOpenDialogSnap *snap = ax_od_probe_once(pid, NSProcessInfo.processInfo.systemUptime + 0.12, 0.05f, true, NULL);
    if (!snap || snap.kind == SBOpenDialogNone || ax_od_front_state(d, pid, my_seq, nil, false) != AxReady) return;
    SBOpenDialogSnap *old = nil;
    pthread_mutex_lock(&d->ax_mu);
    if (d->ax.seq == my_seq && d->ax.pid == pid && !d->ax.displaced && !d->ax.command) {
        pthread_mutex_lock(&g_od_mu);
        old = g_od_snap; g_od_desktop = d; g_od_host = d->host; g_od_seq = my_seq; g_od_snap = snap;
        pthread_mutex_unlock(&g_od_mu);
    }
    pthread_mutex_unlock(&d->ax_mu);
    (void)old;
}

uint64_t switchblade_mac_open_dialog_status(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless || !atomic_load(&d->visible)) return 0uLL;
    uint64_t seq = 0; pid_t pid = 0; SBOpenDialogKind kind = SBOpenDialogNone;
    pthread_mutex_lock(&d->ax_mu);
    if (!d->ax.displaced && d->ax.seq != 0 && d->ax.pid > 0 && d->ax.status != AxSecure) {
        pthread_mutex_lock(&g_od_mu);
        if (g_od_desktop == d && g_od_host == d->host && g_od_seq == d->ax.seq && g_od_snap && g_od_snap.pid == d->ax.pid) {
            seq = g_od_seq; pid = g_od_snap.pid; kind = g_od_snap.kind;
        }
        pthread_mutex_unlock(&g_od_mu);
    }
    pthread_mutex_unlock(&d->ax_mu);
    return (seq && kind != SBOpenDialogNone && ax_od_front_state(d, pid, seq, nil, false) == AxReady) ? od_pack_target(seq, kind) : 0uLL;
}

uint64_t switchblade_mac_open_dialog_use(uint64_t host, uint64_t expected_seq, const uint8_t *path, uint64_t path_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    char cpath[4097]; struct stat st;
    if (!d || d->headless || expected_seq == 0 || !od_utf8_path_valid(path, path_len) ||
        !g2_copy_nul_bytes(cpath, sizeof(cpath), path, path_len) || stat(cpath, &st) != 0) return 0uLL;
    NSString *pathStr = [g2_ns_from_utf8(path, path_len) copy];
    if (!pathStr.length) return 0uLL;
    SBOpenDialogSnap *pin = nil;
    pthread_mutex_lock(&d->ax_mu);
    if (d->ax.seq == expected_seq && !d->ax.displaced && d->ax.pid > 0 && d->ax.status != AxSecure) {
        pthread_mutex_lock(&g_od_mu);
        if (g_od_desktop == d && g_od_host == d->host && g_od_seq == expected_seq &&
            g_od_snap && g_od_snap.kind == SBOpenDialogGoToSheet && g_od_snap.pid == d->ax.pid) {
            pin = g_od_snap; g_od_snap = nil; g_od_seq = 0;
        }
        pthread_mutex_unlock(&g_od_mu);
    }
    pthread_mutex_unlock(&d->ax_mu);
    if (!pin) return 0uLL;
    pid_t pid = pin.pid;
    NSRunningApplication *target = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (!target || target.terminated || ax_is_password_manager_bundle(target.bundleIdentifier)) return 0uLL;
    NSString *pinBundle = [target.bundleIdentifier copy] ?: @"";
    if (ax_od_front_state(d, pid, expected_seq, pinBundle, false) != AxReady) return 0uLL;
    if (atomic_load(&d->visible)) { (void)switchblade_mac_on_set_visible(host, 0uLL); (void)blood_ui_hide_to_app(host, (int32_t)pid); }
    dispatch_async(ax_od_queue(), ^{
        @autoreleasepool {
            AxResult wait = ax_wait_for_front(^AxResult{ return ax_od_front_state(d, pid, expected_seq, pinBundle, true); },
                                              ^(unsigned ms) { usleep(ms * 1000u); });
            if (wait != AxReady) { ax_od_toast(host, "Open dialog changed — use Copy Path and ⇧⌘G", 2600); return; }
            double deadline = NSProcessInfo.processInfo.systemUptime + 0.45;
            SBOpenDialogSnap *cur = nil;
            for (unsigned attempt = 0; attempt < 3u; attempt++) {
                if (attempt > 0) {
                    usleep(attempt * 30000u);
                    if (ax_od_front_state(d, pid, expected_seq, pinBundle, true) != AxReady) { cur = nil; break; }
                }
                bool no_win = false;
                cur = ax_od_probe_once(pid, deadline, 0.08f, false, &no_win);
                if (cur || !no_win || NSProcessInfo.processInfo.systemUptime >= deadline) break;
            }
            if (!cur || !od_same_target(pin, cur) || !desktop_target_still_focused(pid) ||
                ax_od_front_state(d, pid, expected_seq, pinBundle, true) != AxReady) {
                ax_od_toast(host, "Open dialog changed — use Copy Path and ⇧⌘G", 2600);
                return;
            }
            bool ok = od_apply_path(pin, cur, od_live_settable(pid, deadline, 0.08f), od_live_writer(pid, deadline, 0.08f), pathStr);
            ax_od_toast(host, ok ? "Path filled — press Return to go" : "Couldn't fill open dialog — use Copy Path and ⇧⌘G", ok ? 2200 : 2600);
        }
    });
    return 1uLL;
}