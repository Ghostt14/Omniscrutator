// AI commands (libs/switchblade_host/mac/ai_commands_mac.m):
// - Captures the frontmost app's Accessibility selection while the panel stays hidden, so a global
//   hotkey can rewrite selected text without summoning Switchblade (posts MENU_CONTEXT_READY).
// - Pins the app a paste run started over and pastes its answer back only into that app, while it is
//   still frontmost, no newer summon replaced the Accessibility target and it is not a password manager.
// - Shows running progress (with a spinner when ttl_ms == 0), confirmations, errors and clipboard
//   fallbacks in a floating HUD pill without taking key or mouse focus.
#include "desktop_internal.h"

static NSPanel *g_ai_toast_panel;
static NSTextField *g_ai_toast_label;
static NSProgressIndicator *g_ai_toast_spinner;
static uint64_t g_ai_toast_gen;
static bool g_ai_toast_persistent;
static pthread_mutex_t g_ai_pin_mu = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_ai_pin_pid;
static uint64_t g_ai_pin_seq;
static uint64_t g_ai_pin_gen;
// Holds the caller's confirmation toast while an async selection-verified paste-back is in flight,
// so a partial paste or clipboard fallback replaces the running HUD without flashing confirmation.
static bool g_ai_paste_pending;
static uint64_t g_ai_paste_pending_gen;
static NSString *g_ai_paste_confirm_text;
static uint64_t g_ai_paste_confirm_ttl;

static void ai_paste_pending_clear_locked(void) {
    g_ai_paste_pending = false;
    g_ai_paste_pending_gen = 0;
    g_ai_paste_confirm_text = nil;
    g_ai_paste_confirm_ttl = 0;
}

static NSString *ai_paste_pending_take(uint64_t pin_gen, uint64_t *out_ttl) {
    NSString *text = nil;
    uint64_t ttl = 0;
    pthread_mutex_lock(&g_ai_pin_mu);
    if (g_ai_paste_pending && g_ai_paste_pending_gen == pin_gen) {
        text = g_ai_paste_confirm_text;
        ttl = g_ai_paste_confirm_ttl;
        ai_paste_pending_clear_locked();
    }
    pthread_mutex_unlock(&g_ai_pin_mu);
    if (out_ttl) *out_ttl = ttl;
    return text;
}

static void ai_toast_ensure(void) {
    if (g_ai_toast_panel) return;
    NSWindowStyleMask mask = NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel;
    NSPanel *p = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 160.0, 36.0)
                                            styleMask:mask
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
    g2_hud_panel_configure(p, NSStatusWindowLevel, YES);
    p.ignoresMouseEvents = YES;
    p.hasShadow = YES;

    NSVisualEffectView *bg = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, 160.0, 36.0)];
    bg.material = NSVisualEffectMaterialHUDWindow;
    bg.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    bg.state = NSVisualEffectStateActive;
    bg.wantsLayer = YES;
    bg.layer.cornerRadius = 18.0;
    bg.layer.cornerCurve = kCACornerCurveContinuous;
    bg.layer.masksToBounds = YES;
    bg.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    NSProgressIndicator *spinner = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(0, 0, 16.0, 16.0)];
    spinner.style = NSProgressIndicatorStyleSpinning;
    spinner.controlSize = NSControlSizeSmall;
    spinner.indeterminate = YES;
    spinner.displayedWhenStopped = NO;
    spinner.hidden = YES;
    [bg addSubview:spinner];

    NSTextField *label = [NSTextField labelWithString:@""];
    label.font = [NSFont systemFontOfSize:13.0 weight:NSFontWeightMedium];
    label.textColor = [NSColor labelColor];
    label.alignment = NSTextAlignmentCenter;
    label.lineBreakMode = NSLineBreakByTruncatingTail;
    [bg addSubview:label];

    p.contentView = bg;
    g_ai_toast_panel = p;
    g_ai_toast_label = label;
    g_ai_toast_spinner = spinner;
}

static void ai_toast_show_on_main(NSString *text, uint64_t ttl_ms) {
    if (text.length == 0) {
        // Empty text only dismisses a persistent running HUD (ttl_ms == 0); leave a newer timed
        // toast and its auto-hide timer untouched.
        if (!g_ai_toast_persistent) return;
        ++g_ai_toast_gen;
        g_ai_toast_persistent = false;
        [g_ai_toast_spinner stopAnimation:nil];
        g_ai_toast_spinner.hidden = YES;
        [g_ai_toast_panel orderOut:nil];
        return;
    }
    uint64_t gen = ++g_ai_toast_gen;
    g_ai_toast_persistent = (ttl_ms == 0);
    ai_toast_ensure();
    BOOL spinning = (ttl_ms == 0);
    // Set alignment before sizeToFit: centered NSTextField cells measure 4 pt wider than
    // left-aligned ones, so flipping after sizing truncates the confirmation after a spinner.
    g_ai_toast_label.alignment = spinning ? NSTextAlignmentLeft : NSTextAlignmentCenter;
    g_ai_toast_label.stringValue = text;
    [g_ai_toast_label sizeToFit];
    CGFloat lw = ceil(g_ai_toast_label.frame.size.width);
    CGFloat lh = ceil(g_ai_toast_label.frame.size.height);
    CGFloat pad_x = 18.0;
    CGFloat spin_sz = 16.0;
    CGFloat gap = 8.0;
    CGFloat lead = spinning ? (spin_sz + gap) : 0.0;
    CGFloat w = lead + lw + pad_x * 2.0;
    if (w < 120.0) w = 120.0;
    if (w > 420.0) w = 420.0;
    CGFloat h = 36.0;
    CGFloat avail_w = w - pad_x * 2.0;
    if (spinning) {
        CGFloat max_lw = avail_w - lead;
        CGFloat draw_lw = lw < max_lw ? lw : max_lw;
        CGFloat start_x = floor((w - (lead + draw_lw)) * 0.5);
        g_ai_toast_spinner.frame = NSMakeRect(start_x, (h - spin_sz) * 0.5, spin_sz, spin_sz);
        g_ai_toast_label.frame = NSMakeRect(start_x + lead, (h - lh) * 0.5, draw_lw, lh);
        g_ai_toast_spinner.hidden = NO;
        [g_ai_toast_spinner startAnimation:nil];
    } else {
        [g_ai_toast_spinner stopAnimation:nil];
        g_ai_toast_spinner.hidden = YES;
        g_ai_toast_label.frame = NSMakeRect(pad_x, (h - lh) * 0.5, avail_w, lh);
    }

    NSScreen *screen = NSScreen.mainScreen ?: NSScreen.screens.firstObject;
    NSRect vis = screen ? screen.visibleFrame : NSMakeRect(0, 0, 1280.0, 800.0);
    NSRect frame = NSMakeRect(NSMidX(vis) - w * 0.5, NSMinY(vis) + 96.0, w, h);
    [g_ai_toast_panel setFrame:frame display:YES];
    [g_ai_toast_panel orderFrontRegardless];

    if (ttl_ms > 0) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ttl_ms * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
            if (g_ai_toast_gen == gen) {
                g_ai_toast_persistent = false;
                [g_ai_toast_panel orderOut:nil];
            }
        });
    }
}

uint64_t switchblade_mac_ai_toast(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t ttl_ms) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless) return 0;
    NSString *msg = (text && text_len > 0) ? g2_ns_from_utf8(text, text_len) : @"";
    if (!msg) msg = @"";
    bool deferred = false;
    pthread_mutex_lock(&g_ai_pin_mu);
    if (g_ai_paste_pending) {
        if (msg.length > 0 && ttl_ms > 0 && !g_ai_paste_confirm_text) {
            g_ai_paste_confirm_text = [msg copy];
            g_ai_paste_confirm_ttl = ttl_ms;
            deferred = true;
        } else {
            ai_paste_pending_clear_locked();
        }
    }
    pthread_mutex_unlock(&g_ai_pin_mu);
    if (deferred) return 1uLL;
    if ([NSThread isMainThread]) {
        ai_toast_show_on_main(msg, ttl_ms);
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{ ai_toast_show_on_main(msg, ttl_ms); });
    }
    return 1uLL;
}

uint64_t switchblade_mac_ai_pin_target(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    pthread_mutex_lock(&g_ai_pin_mu);
    bool had_deferred = g_ai_paste_confirm_text != nil;
    ai_paste_pending_clear_locked();
    g_ai_pin_pid = 0;
    g_ai_pin_seq = 0;
    g_ai_pin_gen++;
    pthread_mutex_unlock(&g_ai_pin_mu);
    if (had_deferred && d && !d->headless) {
        if ([NSThread isMainThread]) {
            ai_toast_show_on_main(@"", 0);
        } else {
            dispatch_async(dispatch_get_main_queue(), ^{ ai_toast_show_on_main(@"", 0); });
        }
    }
    if (!d || d->headless) return 0;
    char bundle[128];
    pthread_mutex_lock(&d->ax_mu);
    pid_t pid = d->ax.pid;
    uint64_t seq = d->ax.seq;
    uint8_t status = d->ax.status;
    bool displaced = d->ax.displaced;
    strlcpy(bundle, d->ax.bundle, sizeof(bundle));
    pthread_mutex_unlock(&d->ax_mu);
    if (displaced || pid <= 0 || pid == getpid() || status == 4u) return 0;
    if (ax_is_password_manager_bundle([NSString stringWithUTF8String:bundle])) return 0;
    pthread_mutex_lock(&g_ai_pin_mu);
    g_ai_pin_pid = pid;
    g_ai_pin_seq = seq;
    g_ai_pin_gen++;
    pthread_mutex_unlock(&g_ai_pin_mu);
    return 1uLL;
}

// Consumes the pin. Refuses (so the caller copies instead) when the panel is showing, a newer summon or
// capture replaced the Accessibility target, or another app (or a password manager) is frontmost now.
uint64_t switchblade_mac_ai_paste_back(uint64_t host, const uint8_t *text, uint64_t text_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    pthread_mutex_lock(&g_ai_pin_mu);
    pid_t pin_pid = g_ai_pin_pid;
    uint64_t pin_seq = g_ai_pin_seq;
    uint64_t pin_gen = g_ai_pin_gen;
    g_ai_pin_pid = 0;
    g_ai_pin_seq = 0;
    pthread_mutex_unlock(&g_ai_pin_mu);
    if (!d || d->headless || !text || text_len == 0 || pin_pid <= 0) return 0;
    if (atomic_load(&d->visible)) return 0;
    pthread_mutex_lock(&d->ax_mu);
    uint64_t seq = d->ax.seq;
    bool selection = d->ax.status == 2;
    bool displaced = d->ax.displaced;
    pthread_mutex_unlock(&d->ax_mu);
    if (displaced || seq != pin_seq) return 0;
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (!front || front.processIdentifier != pin_pid || ax_is_password_manager_bundle(front.bundleIdentifier)) return 0;
    if (!selection) return switchblade_mac_ax_paste_back(host, text, text_len, 0);
    NSString *answer = g2_ns_from_utf8(text, text_len);
    if (!answer.length) return 0;
    pthread_mutex_lock(&g_ai_pin_mu);
    g_ai_paste_pending = true;
    g_ai_paste_pending_gen = pin_gen;
    g_ai_paste_confirm_text = nil;
    g_ai_paste_confirm_ttl = 0;
    pthread_mutex_unlock(&g_ai_pin_mu);
    dispatch_async(ax_serial_queue(), ^{
        if (desktop_current() != d) {
            (void)ai_paste_pending_take(pin_gen, NULL);
            return;
        }
        bool valid = ax_selection_matches(d, pin_pid, pin_seq);
        dispatch_async(dispatch_get_main_queue(), ^{
            uint64_t confirm_ttl = 0;
            NSString *confirm_text = ai_paste_pending_take(pin_gen, &confirm_ttl);
            if (desktop_current() != d) return;
            pthread_mutex_lock(&d->ax_mu);
            bool current = d->ax.seq == pin_seq;
            bool moved = d->ax.displaced;
            pthread_mutex_unlock(&d->ax_mu);
            pthread_mutex_lock(&g_ai_pin_mu);
            bool same_pin = g_ai_pin_gen == pin_gen;
            pthread_mutex_unlock(&g_ai_pin_mu);
            if (!current || !same_pin) {
                if (same_pin && confirm_text.length > 0) ai_toast_show_on_main(@"", 0);
                return;
            }
            if (!moved && valid) {
                PasteDispatch result = desktop_paste_verified(d, pin_pid, pin_seq, answer);
                if (result == PasteSent) {
                    if (confirm_text.length > 0) ai_toast_show_on_main(confirm_text, confirm_ttl);
                    return;
                }
                if (result == PastePartial) {
                    ai_toast_show_on_main(@"Partial paste · Check the text before retrying", 3500);
                    return;
                }
            }
            NSData *data = [answer dataUsingEncoding:NSUTF8StringEncoding];
            bool copied = switchblade_mac_write_clipboard(host, data.bytes, data.length) != 0;
            ai_toast_show_on_main(copied ? @"Response copied" : @"Couldn't paste the answer", 2400);
        });
    });
    return 1;
}
