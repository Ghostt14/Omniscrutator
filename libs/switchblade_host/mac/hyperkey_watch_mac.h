// Event-driven Hyperkey mapping repair triggers: keyboard HID service arrival
// (IOServiceAddMatchingNotification, no Input Monitoring TCC prompt) and
// system/display wake. All mutable state lives on the caller's serial queue;
// only g_hk_watch_queued is touched from notification-posting threads.
#pragma once
#import <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hid/IOHIDUsageTables.h>
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef HK_WATCH_RETRY_NS
#define HK_WATCH_RETRY_NS (150ULL * NSEC_PER_MSEC)
#endif

#ifndef HK_WATCH_RETRY_LEEWAY_NS
#define HK_WATCH_RETRY_LEEWAY_NS (15ULL * NSEC_PER_MSEC)
#endif

#ifndef HK_WATCH_CENTER
#define HK_WATCH_CENTER (NSWorkspace.sharedWorkspace.notificationCenter)
#endif

#define HK_WATCH_SERVICE_CLASS "IOHIDEventService"

static bool g_hk_watch_active;
static uint64_t g_hk_watch_token;
static dispatch_queue_t g_hk_watch_queue;
static void (*g_hk_watch_repair)(void);
static IONotificationPortRef g_hk_watch_port;
static io_iterator_t g_hk_watch_iter = IO_OBJECT_NULL;
static id g_hk_watch_wake_obs;
static id g_hk_watch_screens_obs;
static dispatch_source_t g_hk_watch_retry;
static _Atomic bool g_hk_watch_queued;

static size_t hk_watch_drain(io_iterator_t iter) {
    size_t count = 0;
    io_object_t svc = IO_OBJECT_NULL;
    while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        IOObjectRelease(svc);
        count++;
    }
    return count;
}

static void hk_watch_cancel_retry(void) {
    if (!g_hk_watch_retry) return;
    dispatch_source_cancel(g_hk_watch_retry);
    g_hk_watch_retry = nil;
}

// One bounded follow-up pass covers the short gap between IOHIDEventService
// publication and registration in IOHIDEventSystemClientCopyServices.
static void hk_watch_schedule_retry(void) {
    if (!g_hk_watch_active || !g_hk_watch_queue) return;
    dispatch_time_t when = dispatch_time(DISPATCH_TIME_NOW, (int64_t)HK_WATCH_RETRY_NS);
    if (g_hk_watch_retry) {
        dispatch_source_set_timer(g_hk_watch_retry, when, DISPATCH_TIME_FOREVER, HK_WATCH_RETRY_LEEWAY_NS);
        return;
    }
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_hk_watch_queue);
    if (!timer) return;
    uint64_t token = g_hk_watch_token;
    dispatch_source_set_timer(timer, when, DISPATCH_TIME_FOREVER, HK_WATCH_RETRY_LEEWAY_NS);
    dispatch_source_set_event_handler(timer, ^{
        @autoreleasepool {
            if (g_hk_watch_retry == timer) hk_watch_cancel_retry();
            if (!g_hk_watch_active || g_hk_watch_token != token || !g_hk_watch_repair) return;
            g_hk_watch_repair();
        }
    });
    g_hk_watch_retry = timer;
    dispatch_resume(timer);
}

static void hk_watch_trigger(void) {
    if (!g_hk_watch_active || !g_hk_watch_repair) return;
    uint64_t token = g_hk_watch_token;
    g_hk_watch_repair();
    if (g_hk_watch_active && g_hk_watch_token == token) hk_watch_schedule_retry();
}

static void hk_watch_enqueue(dispatch_queue_t queue, uint64_t token) {
    if (atomic_exchange(&g_hk_watch_queued, true)) return;
    dispatch_async(queue, ^{
        @autoreleasepool {
            atomic_store(&g_hk_watch_queued, false);
            if (!g_hk_watch_active || g_hk_watch_token != token) return;
            hk_watch_trigger();
        }
    });
}

static void hk_watch_on_match(void *refcon, io_iterator_t iter) {
    @autoreleasepool {
        if (!g_hk_watch_active || (uintptr_t)refcon != (uintptr_t)g_hk_watch_token || iter != g_hk_watch_iter) return;
        if (hk_watch_drain(iter) == 0) return;
        hk_watch_trigger();
    }
}

static void hk_watch_start(dispatch_queue_t queue, void (*on_repair)(void)) {
    if (g_hk_watch_active || !queue || !on_repair) return;
    uint64_t token = ++g_hk_watch_token;
    g_hk_watch_active = true;
    g_hk_watch_queue = queue;
    g_hk_watch_repair = on_repair;
    atomic_store(&g_hk_watch_queued, false);

    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    if (port) {
        IONotificationPortSetDispatchQueue(port, queue);
        CFMutableDictionaryRef matching = IOServiceMatching(HK_WATCH_SERVICE_CLASS);
        if (matching) {
            NSMutableDictionary *dict = (__bridge NSMutableDictionary *)matching;
            dict[@kIOHIDDeviceUsagePageKey] = @(kHIDPage_GenericDesktop);
            dict[@kIOHIDDeviceUsageKey] = @(kHIDUsage_GD_Keyboard);
            io_iterator_t iter = IO_OBJECT_NULL;
            // IOServiceAddMatchingNotification always consumes one reference to matching.
            kern_return_t kr = IOServiceAddMatchingNotification(
                port, kIOFirstMatchNotification, matching, hk_watch_on_match, (void *)(uintptr_t)token, &iter);
            if (kr == KERN_SUCCESS && iter != IO_OBJECT_NULL) {
                g_hk_watch_port = port;
                g_hk_watch_iter = iter;
                // Drain existing keyboards to arm future arrival notifications.
                (void)hk_watch_drain(iter);
            }
        }
        if (!g_hk_watch_port) IONotificationPortDestroy(port);
    }

    NSNotificationCenter *nc = HK_WATCH_CENTER;
    void (^on_wake)(NSNotification *) = ^(NSNotification *note) {
        (void)note;
        hk_watch_enqueue(queue, token);
    };
    g_hk_watch_wake_obs = [nc addObserverForName:NSWorkspaceDidWakeNotification object:nil queue:nil usingBlock:on_wake];
    g_hk_watch_screens_obs = [nc addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil queue:nil usingBlock:on_wake];
}

static void hk_watch_stop(void) {
    if (!g_hk_watch_active) return;
    g_hk_watch_active = false;
    g_hk_watch_token++;
    atomic_store(&g_hk_watch_queued, false);
    hk_watch_cancel_retry();
    NSNotificationCenter *nc = HK_WATCH_CENTER;
    if (g_hk_watch_wake_obs) {
        [nc removeObserver:g_hk_watch_wake_obs];
        g_hk_watch_wake_obs = nil;
    }
    if (g_hk_watch_screens_obs) {
        [nc removeObserver:g_hk_watch_screens_obs];
        g_hk_watch_screens_obs = nil;
    }
    if (g_hk_watch_iter != IO_OBJECT_NULL) {
        IOObjectRelease(g_hk_watch_iter);
        g_hk_watch_iter = IO_OBJECT_NULL;
    }
    if (g_hk_watch_port) {
        IONotificationPortDestroy(g_hk_watch_port);
        g_hk_watch_port = NULL;
    }
    g_hk_watch_repair = NULL;
    g_hk_watch_queue = nil;
}
