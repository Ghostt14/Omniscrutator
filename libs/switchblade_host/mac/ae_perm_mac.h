// Bounded macOS Automation (Apple Events) permission preflight.
//
// AEDeterminePermissionToAutomateTarget can block indefinitely on a semaphore when a target app is
// wedged, even with askUserIfNeeded = false. Silent preflights (ask_user == false) therefore run on
// a detached pthread from a fixed-size slot table (at most one in-flight probe per target and
// G2_AE_PERM_MAX_INFLIGHT overall) so wedged apps can neither stall caller queues nor exhaust
// libdispatch's thread pool. Interactive prompts (ask_user == true) stay unbounded on the caller's
// thread so a user reading a TCC dialog is never cut off.
#pragma once
#import <Cocoa/Cocoa.h>
#import <CoreServices/CoreServices.h>
#include <errno.h>
#include <os/log.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "switchblade_mac_util.h"

#define G2_AE_PERM_MAX_INFLIGHT 4u
#define G2_AE_PERM_TARGET_CAP   256u
#define G2_AE_PERM_TIMEOUT_MS   350u

typedef OSStatus (*G2AeProbeFn)(const char *target_id, bool ask_user, void *ctx);
typedef void (*G2AeTimeoutLogFn)(const char *target_id, uint32_t timeout_ms, bool cap_full, void *ctx);

typedef struct G2AePermPool G2AePermPool;

typedef struct {
    G2AePermPool *pool;
    char          target_id[G2_AE_PERM_TARGET_CAP];
    G2AeProbeFn   probe_fn;
    void         *probe_ctx;
    OSStatus      result;
    uint32_t      waiters;
    bool          in_flight;
    bool          done;
    bool          timed_out;
    bool          logged_timeout;
} G2AePermSlot;

// Keep instances alive for as long as any probe thread may still be running (static storage in
// production); sync primitives live here rather than on a caller's stack to avoid use-after-free.
struct G2AePermPool {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            logged_cap_full;
    G2AePermSlot    slots[G2_AE_PERM_MAX_INFLIGHT];
};

#define G2_AE_PERM_POOL_INIT { \
    .mu = PTHREAD_MUTEX_INITIALIZER, \
    .cv = PTHREAD_COND_INITIALIZER, \
    .logged_cap_full = false, \
}

static inline void g2_ae_perm_reset_slot_locked(G2AePermSlot *slot) {
    slot->target_id[0] = '\0';
    slot->probe_fn = NULL;
    slot->probe_ctx = NULL;
    slot->result = errAETimeout;
    slot->done = false;
    slot->timed_out = false;
    slot->logged_timeout = false;
}

static inline void *g2_ae_perm_worker(void *arg) {
    G2AePermSlot *slot = (G2AePermSlot *)arg;
    G2AePermPool *pool = slot->pool;
    (void)pthread_setname_np("switchblade.ae-perm");
    OSStatus st = errAETimeout;
    @autoreleasepool {
        st = slot->probe_fn(slot->target_id, false, slot->probe_ctx);
    }
    pthread_mutex_lock(&pool->mu);
    slot->result = st;
    slot->done = true;
    slot->in_flight = false;
    pool->logged_cap_full = false;
    if (slot->waiters == 0u) {
        g2_ae_perm_reset_slot_locked(slot);
    }
    pthread_cond_broadcast(&pool->cv);
    pthread_mutex_unlock(&pool->mu);
    return NULL;
}

static inline OSStatus g2_ae_perm_check(
    G2AePermPool    *pool,
    const char      *target_id,
    bool             ask_user,
    uint32_t         timeout_ms,
    G2AeProbeFn      probe_fn,
    void            *probe_ctx,
    G2AeTimeoutLogFn log_fn,
    void            *log_ctx
) {
    if (!target_id || target_id[0] == '\0' || !probe_fn) return paramErr;
    size_t len = strlen(target_id);
    if (len >= G2_AE_PERM_TARGET_CAP) return paramErr;
    if (ask_user) return probe_fn(target_id, true, probe_ctx);
    if (!pool) return paramErr;

    pthread_mutex_lock(&pool->mu);
    G2AePermSlot *slot = NULL;
    G2AePermSlot *free_slot = NULL;
    for (size_t i = 0; i < G2_AE_PERM_MAX_INFLIGHT; i++) {
        G2AePermSlot *cand = &pool->slots[i];
        if (cand->in_flight && strcmp(cand->target_id, target_id) == 0) {
            slot = cand;
            break;
        }
        if (!free_slot && !cand->in_flight && cand->waiters == 0u) {
            free_slot = cand;
        }
    }

    if (slot) {
        if (slot->timed_out) {
            pthread_mutex_unlock(&pool->mu);
            return errAETimeout;
        }
        slot->waiters++;
    } else if (free_slot) {
        slot = free_slot;
        slot->pool = pool;
        memcpy(slot->target_id, target_id, len + 1u);
        slot->probe_fn = probe_fn;
        slot->probe_ctx = probe_ctx;
        slot->result = errAETimeout;
        slot->waiters = 1u;
        slot->in_flight = true;
        slot->done = false;
        slot->timed_out = false;
        slot->logged_timeout = false;

        pthread_attr_t attr;
        int rc = pthread_attr_init(&attr);
        if (rc == 0) {
            (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            (void)pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INITIATED, 0);
            pthread_t tid;
            rc = pthread_create(&tid, &attr, g2_ae_perm_worker, slot);
            (void)pthread_attr_destroy(&attr);
        }
        if (rc != 0) {
            slot->in_flight = false;
            slot->waiters = 0u;
            g2_ae_perm_reset_slot_locked(slot);
            pthread_mutex_unlock(&pool->mu);
            return errAETimeout;
        }
    } else {
        bool should_log_cap = !pool->logged_cap_full;
        pool->logged_cap_full = true;
        pthread_mutex_unlock(&pool->mu);
        if (should_log_cap && log_fn) log_fn(target_id, timeout_ms, true, log_ctx);
        return errAETimeout;
    }

    uint64_t start_ns = g2_mono_ns();
    uint64_t budget_ns = (uint64_t)timeout_ms * 1000000uLL;
    uint64_t deadline_ns = start_ns + budget_ns;
    while (!slot->done && timeout_ms > 0u) {
        uint64_t now_ns = g2_mono_ns();
        if (now_ns >= deadline_ns) break;
        uint64_t rem_ns = deadline_ns - now_ns;
        struct timespec rel = {
            .tv_sec = (time_t)(rem_ns / 1000000000uLL),
            .tv_nsec = (long)(rem_ns % 1000000000uLL),
        };
        int rc = pthread_cond_timedwait_relative_np(&pool->cv, &pool->mu, &rel);
        if (rc != 0 && rc != EINTR) break;
    }

    OSStatus out = errAETimeout;
    bool should_log = false;
    if (slot->done) {
        out = slot->result;
    } else {
        slot->timed_out = true;
        if (!slot->logged_timeout) {
            slot->logged_timeout = true;
            should_log = true;
        }
    }
    slot->waiters--;
    if (!slot->in_flight && slot->waiters == 0u) {
        g2_ae_perm_reset_slot_locked(slot);
    }
    pthread_mutex_unlock(&pool->mu);
    if (should_log && log_fn) log_fn(target_id, timeout_ms, false, log_ctx);
    return out;
}

static inline uint32_t g2_ae_perm_in_flight_count(G2AePermPool *pool) {
    if (!pool) return 0u;
    uint32_t n = 0u;
    pthread_mutex_lock(&pool->mu);
    for (size_t i = 0; i < G2_AE_PERM_MAX_INFLIGHT; i++) {
        if (pool->slots[i].in_flight) n++;
    }
    pthread_mutex_unlock(&pool->mu);
    return n;
}

static inline os_log_t g2_ae_perm_log(void) {
    static os_log_t log;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        log = os_log_create("com.anomaly.switchblade", "automation");
    });
    return log;
}

static inline void g2_ae_perm_default_log(const char *target_id, uint32_t timeout_ms,
                                          bool cap_full, void *ctx) {
    (void)ctx;
    if (cap_full) {
        os_log_error(g2_ae_perm_log(),
                     "automation: skipping permission check for %{public}s (%{public}u probes already in flight)",
                     target_id ? target_id : "?", (unsigned)G2_AE_PERM_MAX_INFLIGHT);
        return;
    }
    os_log_error(g2_ae_perm_log(),
                 "automation: permission check for %{public}s timed out after %{public}u ms; skipping until it returns",
                 target_id ? target_id : "?", (unsigned)timeout_ms);
}

static inline OSStatus g2_ae_perm_system_probe(const char *target_id, bool ask_user, void *ctx) {
    (void)ctx;
    NSString *ns_id = [NSString stringWithUTF8String:target_id];
    if (!ns_id || ns_id.length == 0) return paramErr;
    NSAppleEventDescriptor *target = [NSAppleEventDescriptor descriptorWithBundleIdentifier:ns_id];
    if (!target || !target.aeDesc) return paramErr;
    return AEDeterminePermissionToAutomateTarget(
        target.aeDesc, typeWildCard, typeWildCard, (Boolean)(ask_user ? 1 : 0));
}
