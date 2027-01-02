// macOS `switchblade://` (and `switchblade-dev://`) Apple Event receiver.
//
// Installs a `kInternetEventClass` / `kAEGetURL` handler on `NSApplicationWillFinishLaunchingNotification`
// so cold-launch URLs are captured before AppKit finishes launching, without touching NSApp during
// CLI-only invocations (`--version`, `ctl`, `mcp`). Never activates NSApp or shows the panel here:
// Blood parses the URL and decides whether to reveal the panel or run in the background (`open -g`).
#import <Cocoa/Cocoa.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "switchblade_internal.h"

#define SWITCHBLADE_URL_MAX_BYTES 4096u

static _Atomic uint64_t g_url_host = 0uLL;

@interface SwitchbladeUrlReceiver : NSObject
- (void)handleGetURLEvent:(NSAppleEventDescriptor *)event
           withReplyEvent:(NSAppleEventDescriptor *)replyEvent;
@end

@implementation SwitchbladeUrlReceiver
- (void)handleGetURLEvent:(NSAppleEventDescriptor *)event
           withReplyEvent:(NSAppleEventDescriptor *)replyEvent {
    (void)replyEvent;
    @autoreleasepool {
        NSAppleEventDescriptor *direct = [event paramDescriptorForKeyword:keyDirectObject];
        NSString *urlStr = direct.stringValue;
        if (!urlStr || urlStr.length == 0) return;
        NSData *utf8 = [urlStr dataUsingEncoding:NSUTF8StringEncoding];
        if (!utf8 || utf8.length == 0 || utf8.length > SWITCHBLADE_URL_MAX_BYTES) return;
        if (memchr(utf8.bytes, 0, utf8.length) != NULL) return;

        NSDictionary *payload = @{ @"op": @"open_url", @"url": urlStr };
        NSData *data = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
        if (!data || data.length == 0) return;

        if (!switchblade_ctl_enqueue_url((const char *)data.bytes, (size_t)data.length)) return;
        uint64_t host = atomic_load(&g_url_host);
        if (host != 0uLL) {
            switchblade_desktop_notify_host(host, SWITCHBLADE_MENU_CONTROL_REQ);
        }
    }
}
@end

static SwitchbladeUrlReceiver *g_url_receiver = nil;

static void switchblade_url_install_handler(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        g_url_receiver = [[SwitchbladeUrlReceiver alloc] init];
        [[NSAppleEventManager sharedAppleEventManager]
            setEventHandler:g_url_receiver
                andSelector:@selector(handleGetURLEvent:withReplyEvent:)
              forEventClass:kInternetEventClass
                 andEventID:kAEGetURL];
    });
}

__attribute__((constructor))
static void switchblade_url_register_launch_observer(void) {
    @autoreleasepool {
        [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationWillFinishLaunchingNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification *note) {
            (void)note;
            switchblade_url_install_handler();
        }];
    }
}

void switchblade_url_attach(uint64_t host) {
    if (host == 0uLL) return;
    switchblade_url_install_handler();
    atomic_store(&g_url_host, host);
    if (switchblade_ctl_has_pending_url()) {
        switchblade_desktop_notify_host(host, SWITCHBLADE_MENU_CONTROL_REQ);
    }
}

void switchblade_url_detach(uint64_t host) {
    uint64_t expected = host;
    (void)atomic_compare_exchange_strong(&g_url_host, &expected, 0uLL);
}
