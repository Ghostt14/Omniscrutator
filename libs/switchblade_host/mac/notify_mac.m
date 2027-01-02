// Switchblade's native notification seam: UserNotifications banners with sound for finished timers,
// plus a crisp macOS Glass chime fallback when running unbundled or when notification sound is
// unavailable. Strictly silent when headless is true.
#import <Cocoa/Cocoa.h>
#import <UserNotifications/UserNotifications.h>
#include <stdatomic.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

/// True while the system's notification-permission sheet is up: the shell holds off blur-hide so the
/// panel does not vanish under the user while they answer it.
static _Atomic bool g_notify_prompt_active = false;

/// One banner sequence number per request, so two timers finishing together both post.
static _Atomic uint64_t g_notify_seq = 0;

/// The meeting banners the app last asked for, as { id, content, at } records (`at` is the wall
/// time each should appear). Retained so the plan can be applied again once notification
/// permission is granted. Meeting-queue only.
static NSArray<NSDictionary *> *g_meeting_plan = nil;
/// True when the last apply had banners to add but no permission to add them. Meeting-queue only.
static bool g_meeting_deferred = false;
/// Counts sync calls so a superseded plan is stored but not applied.
static _Atomic uint64_t g_meeting_gen = 0;

/// Statically retained for the process lifetime: UNUserNotificationCenter keeps its delegate weakly,
/// so without this a banner would never be presented while Switchblade is frontmost.
static id g_notify_delegate = nil;

@interface SwitchbladeNotifyDelegate : NSObject <UNUserNotificationCenterDelegate>
@end

@implementation SwitchbladeNotifyDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    (void)center;
    (void)notification;
    completionHandler(UNNotificationPresentationOptionBanner |
                      UNNotificationPresentationOptionList |
                      UNNotificationPresentationOptionSound);
}

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
didReceiveNotificationResponse:(UNNotificationResponse *)response
         withCompletionHandler:(void (^)(void))completionHandler {
    (void)center;
    NSString *category = response.notification.request.content.categoryIdentifier;
    NSString *action = response.actionIdentifier;
    bool join = [category isEqualToString:@"switchblade.meeting"] &&
                ([action isEqualToString:@"switchblade.meeting.join"] ||
                 [action isEqualToString:UNNotificationDefaultActionIdentifier]);
    NSString *urlStr = response.notification.request.content.userInfo[@"url"];
    if (join && [urlStr isKindOfClass:[NSString class]] && urlStr.length > 0) {
        NSString *lower = urlStr.lowercaseString;
        NSArray<NSString *> *allowed = @[@"https://", @"http://", @"zoommtg://", @"zoomus://", @"msteams://", @"facetime://", @"facetime-audio://"];
        bool ok_scheme = false;
        for (NSString *p in allowed) {
            if ([lower hasPrefix:p]) { ok_scheme = true; break; }
        }
        if (ok_scheme && [NSURL URLWithString:urlStr]) {
            NSURL *url = [NSURL URLWithString:urlStr];
            dispatch_async(dispatch_get_main_queue(), ^{
                [[NSWorkspace sharedWorkspace] openURL:url];
            });
        }
    }
    completionHandler();
}
@end

/// The actionable meeting-notification category: a foreground Join button (no auth needed).
static UNNotificationCategory *switchblade_meeting_category(void) {
    UNNotificationAction *join = [UNNotificationAction actionWithIdentifier:@"switchblade.meeting.join"
                                                                      title:@"Join"
                                                                    options:0];
    return [UNNotificationCategory categoryWithIdentifier:@"switchblade.meeting"
                                                  actions:@[join]
                                        intentIdentifiers:@[]
                                                  options:0];
}

/// Play a crisp system Glass chime on the main thread when a banner cannot carry sound itself.
static void switchblade_play_timer_chime(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSSound *s = [NSSound soundNamed:@"Glass"];
        if (s) [s play];
    });
}

/// Whether this process is a real .app: only then does it have a bundle identifier and a
/// notification identity of its own.
static bool switchblade_notify_bundled(void) {
    NSBundle *bundle = [NSBundle mainBundle];
    if (bundle.bundleIdentifier.length == 0) return false;
    return [bundle.bundleURL.pathExtension isEqualToString:@"app"];
}

/// The shared notification center with Switchblade's delegate installed, or nil when this process cannot
/// post at all. currentNotificationCenter is wrapped so an unbundled or partly registered app
/// returns nil instead of raising.
static UNUserNotificationCenter *switchblade_notify_center(void) {
    if (!switchblade_notify_bundled()) return nil;
    UNUserNotificationCenter *center = nil;
    @try {
        center = [UNUserNotificationCenter currentNotificationCenter];
    } @catch (NSException *e) {
        (void)e;
        center = nil;
    }
    if (!center) return nil;
    if (!g_notify_delegate) {
        SwitchbladeNotifyDelegate *del = [[SwitchbladeNotifyDelegate alloc] init];
        g_notify_delegate = del;
        center.delegate = del;
        [center setNotificationCategories:[NSSet setWithObject:switchblade_meeting_category()]];
    }
    return center;
}

/// One serial queue for every meeting-banner reconciliation, so back-to-back syncs and the
/// re-apply after a permission grant run strictly one after another.
static dispatch_queue_t switchblade_meeting_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = g2_serial_queue("com.anomaly.switchblade.meeting-notices", QOS_CLASS_UTILITY);
    });
    return q;
}

/// Meeting-queue only. Make the pending meeting banners match the retained plan: remove pending
/// ones the plan no longer names, then add every planned one (a request with the same identifier
/// replaces the pending one in place). Each banner's delay is measured from now, so a plan applied
/// late (after the permission sheet) still fires on time; one whose meeting has already started
/// is dropped. Waits for the notification center before returning, so the next sync on this queue
/// can never interleave with this one. Without permission nothing is added and the plan is marked
/// deferred for switchblade_mac_notify_ask's completion to apply.
static void switchblade_meeting_apply(void) {
    UNUserNotificationCenter *center = switchblade_notify_center();
    if (!center) return;
    NSArray<NSDictionary *> *plan = g_meeting_plan ?: @[];
    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC));
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block BOOL authorized = NO;
    [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
        authorized = settings.authorizationStatus == UNAuthorizationStatusAuthorized ||
                     settings.authorizationStatus == UNAuthorizationStatusProvisional;
        dispatch_semaphore_signal(done);
    }];
    if (dispatch_semaphore_wait(done, deadline) != 0) {
        g_meeting_deferred = plan.count > 0;
        return;
    }
    g_meeting_deferred = !authorized && plan.count > 0;
    NSDate *now = [NSDate date];
    NSMutableArray<UNNotificationRequest *> *requests = [NSMutableArray array];
    NSMutableSet<NSString *> *keep = [NSMutableSet set];
    if (authorized) {
        for (NSDictionary *item in plan) {
            NSTimeInterval wait = [(NSDate *)item[@"at"] timeIntervalSinceDate:now];
            if (wait < -60.0) continue;
            UNNotificationTrigger *trigger = wait < 1.0 ? nil
                : [UNTimeIntervalNotificationTrigger triggerWithTimeInterval:wait repeats:NO];
            [requests addObject:[UNNotificationRequest requestWithIdentifier:item[@"id"] content:item[@"content"] trigger:trigger]];
            [keep addObject:item[@"id"]];
        }
    }
    [center getPendingNotificationRequestsWithCompletionHandler:^(NSArray<UNNotificationRequest *> *pending) {
        NSMutableArray<NSString *> *stale = [NSMutableArray array];
        for (UNNotificationRequest *req in pending) {
            if ([req.identifier hasPrefix:@"switchblade-meeting-"] && ![keep containsObject:req.identifier]) {
                [stale addObject:req.identifier];
            }
        }
        if (stale.count > 0) [center removePendingNotificationRequestsWithIdentifiers:stale];
        dispatch_group_t adds = dispatch_group_create();
        for (UNNotificationRequest *req in requests) {
            dispatch_group_enter(adds);
            [center addNotificationRequest:req withCompletionHandler:^(NSError *error) {
                (void)error;
                dispatch_group_leave(adds);
            }];
        }
        dispatch_group_notify(adds, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            dispatch_semaphore_signal(done);
        });
    }];
    (void)dispatch_semaphore_wait(done, deadline);
}

/// Ask once for alert and sound permission; 0 when headless, unbundled, or already asking. A
/// meeting plan that arrived before the user answered is applied as soon as they allow it.
uint64_t switchblade_mac_notify_ask(uint64_t host) {
    if (!switchblade_desktop_live_host(host)) return 0;
    @autoreleasepool {
        UNUserNotificationCenter *center = switchblade_notify_center();
        if (!center) return 0;
        if (atomic_exchange(&g_notify_prompt_active, true)) return 1;
        [center requestAuthorizationWithOptions:(UNAuthorizationOptionAlert | UNAuthorizationOptionSound)
                              completionHandler:^(BOOL granted, NSError *error) {
                                  (void)error;
                                  atomic_store(&g_notify_prompt_active, false);
                                  if (!granted) return;
                                  dispatch_async(switchblade_meeting_queue(), ^{
                                      @autoreleasepool {
                                          if (g_meeting_deferred) switchblade_meeting_apply();
                                      }
                                  });
                              }];
    }
    return 1;
}

/// Post one audible notification banner (falling back to a Glass chime if unbundled or sound is denied).
/// Returns 0 immediately without playing sound when headless is true.
uint64_t switchblade_mac_notify(uint64_t host, const uint8_t *title, uint64_t title_len, const uint8_t *body, uint64_t body_len) {
    if (!switchblade_desktop_live_host(host) || !title || title_len == 0 || title_len > 512u || body_len > 2048u) return 0;
    @autoreleasepool {
        UNUserNotificationCenter *center = switchblade_notify_center();
        if (!center) {
            switchblade_play_timer_chime();
            return 0;
        }
        NSString *text = g2_ns_from_utf8(title, title_len);
        if (text.length == 0) return 0;
        NSString *detail = g2_ns_from_utf8(body, body_len);
        UNMutableNotificationContent *content = [[UNMutableNotificationContent alloc] init];
        content.title = text;
        if (detail.length > 0) content.body = detail;
        content.sound = [UNNotificationSound defaultSound];
        uint64_t seq = atomic_fetch_add(&g_notify_seq, 1u);
        NSString *ident = [NSString stringWithFormat:@"switchblade-timer-%llu", (unsigned long long)seq];
        UNNotificationRequest *req = [UNNotificationRequest requestWithIdentifier:ident content:content trigger:nil];
        [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
            BOOL can_sound = settings.authorizationStatus == UNAuthorizationStatusAuthorized &&
                             settings.soundSetting == UNNotificationSettingEnabled;
            [center addNotificationRequest:req withCompletionHandler:^(NSError *error) {
                if (error != nil || !can_sound) {
                    switchblade_play_timer_chime();
                }
            }];
        }];
    }
    return 1;
}

/// True while the permission sheet is up, so the shell does not blur-hide the panel under it.
bool gui2_notify_perm_prompt_active(void) {
    return atomic_load(&g_notify_prompt_active);
}

/// Install the UNUserNotificationCenter delegate + meeting category at app startup so the Join
/// action can answer a banner even before the panel first appears.
void gui2_notify_install_delegate(void) {
    (void)switchblade_notify_center();
}

/// Reconcile pending actionable meeting notifications with a newline-delimited TSV plan
/// (<key>\t<fire_in_s>\t<title>\t<body>\t<url>); an empty plan cancels every pending meeting
/// banner. The plan is retained and applied on the serial meeting queue, newest plan only.
uint64_t switchblade_mac_notify_meetings_sync(uint64_t host, const uint8_t *tsv, uint64_t tsv_len) {
    if (!switchblade_desktop_live_host(host)) return 0;
    @autoreleasepool {
        if (!switchblade_notify_center()) return 0;
        NSString *raw = (tsv && tsv_len > 0) ? g2_ns_from_utf8(tsv, tsv_len) : @"";
        NSArray<NSString *> *lines = raw.length > 0 ? [raw componentsSeparatedByString:@"\n"] : @[];
        NSDate *now = [NSDate date];
        NSMutableArray<NSDictionary *> *plan = [NSMutableArray array];
        for (NSString *line in lines) {
            if (line.length == 0) continue;
            NSArray<NSString *> *cols = [line componentsSeparatedByString:@"\t"];
            if (cols.count < 5 || cols[0].length == 0 || cols[2].length == 0) continue;
            long long fire = cols[1].longLongValue;
            if (fire < 0) fire = 0;
            UNMutableNotificationContent *content = [[UNMutableNotificationContent alloc] init];
            content.title = cols[2];
            if (cols[3].length > 0) content.body = cols[3];
            content.sound = [UNNotificationSound defaultSound];
            content.categoryIdentifier = @"switchblade.meeting";
            content.userInfo = @{ @"url": cols[4] };
            [plan addObject:@{
                @"id": [NSString stringWithFormat:@"switchblade-meeting-%@", cols[0]],
                @"content": content,
                @"at": [now dateByAddingTimeInterval:(NSTimeInterval)fire],
            }];
        }
        uint64_t gen = atomic_fetch_add(&g_meeting_gen, 1u) + 1u;
        dispatch_async(switchblade_meeting_queue(), ^{
            @autoreleasepool {
                g_meeting_plan = plan;
                if (gen == atomic_load(&g_meeting_gen)) switchblade_meeting_apply();
            }
        });
    }
    return 1;
}
