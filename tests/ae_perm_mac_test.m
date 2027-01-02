// Deterministic unit tests for the bounded Automation (Apple Events) permission preflight pool
// (libs/switchblade_host/mac/ae_perm_mac.h). Uses an injectable probe callback and never calls
// TCC or touches any running app.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework ApplicationServices -framework CoreServices \
//     tests/ae_perm_mac_test.m -o /tmp/sb_ae_perm_mac_test && /tmp/sb_ae_perm_mac_test
#import <Cocoa/Cocoa.h>
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "ae_perm_mac.h"

#define MAX_FAKE_TARGETS 8u

typedef struct {
    char     id[64];
    OSStatus status;
    bool     hold;
    uint32_t delay_ms;
    uint32_t calls;
    uint32_t entered;
    bool     last_ask;
    bool     last_on_main;
} FakeTarget;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    FakeTarget      targets[MAX_FAKE_TARGETS];
    size_t          count;
    uint32_t        total_calls;
    uint32_t        timeout_logs;
    uint32_t        cap_logs;
    char            last_logged[64];
} FakeState;

static G2AePermPool g_pool = G2_AE_PERM_POOL_INIT;
static FakeState g_state = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
};

static void fake_reset(void) {
    pthread_mutex_lock(&g_state.mu);
    memset(g_state.targets, 0, sizeof(g_state.targets));
    g_state.count = 0u;
    g_state.total_calls = 0u;
    g_state.timeout_logs = 0u;
    g_state.cap_logs = 0u;
    g_state.last_logged[0] = '\0';
    pthread_mutex_unlock(&g_state.mu);
}

static FakeTarget *fake_find_locked(const char *id) {
    for (size_t i = 0; i < g_state.count; i++) {
        if (strcmp(g_state.targets[i].id, id) == 0) return &g_state.targets[i];
    }
    return NULL;
}

static void fake_set(const char *id, OSStatus status, bool hold, uint32_t delay_ms) {
    pthread_mutex_lock(&g_state.mu);
    FakeTarget *t = fake_find_locked(id);
    if (!t) {
        assert(g_state.count < MAX_FAKE_TARGETS);
        t = &g_state.targets[g_state.count++];
        snprintf(t->id, sizeof(t->id), "%s", id);
    }
    t->status = status;
    t->hold = hold;
    t->delay_ms = delay_ms;
    pthread_cond_broadcast(&g_state.cv);
    pthread_mutex_unlock(&g_state.mu);
}

static uint32_t fake_calls(const char *id) {
    pthread_mutex_lock(&g_state.mu);
    FakeTarget *t = fake_find_locked(id);
    uint32_t n = t ? t->calls : 0u;
    pthread_mutex_unlock(&g_state.mu);
    return n;
}

static void fake_wait_entered(const char *id, uint32_t want) {
    uint64_t deadline = g2_mono_ns() + 2000000000uLL;
    pthread_mutex_lock(&g_state.mu);
    for (;;) {
        FakeTarget *t = fake_find_locked(id);
        if (t && t->entered >= want) break;
        uint64_t now = g2_mono_ns();
        assert(now < deadline && "timed out waiting for fake probe entry");
        uint64_t rem = deadline - now;
        struct timespec rel = {
            .tv_sec = (time_t)(rem / 1000000000uLL),
            .tv_nsec = (long)(rem % 1000000000uLL),
        };
        int rc = pthread_cond_timedwait_relative_np(&g_state.cv, &g_state.mu, &rel);
        assert(rc == 0 || rc == EINTR);
    }
    pthread_mutex_unlock(&g_state.mu);
}

static void wait_pool_idle(G2AePermPool *pool) {
    uint64_t deadline = g2_mono_ns() + 2000000000uLL;
    pthread_mutex_lock(&pool->mu);
    for (;;) {
        bool busy = false;
        for (size_t i = 0; i < G2_AE_PERM_MAX_INFLIGHT; i++) {
            if (pool->slots[i].in_flight || pool->slots[i].waiters > 0u) {
                busy = true;
                break;
            }
        }
        if (!busy) break;
        uint64_t now = g2_mono_ns();
        assert(now < deadline && "timed out waiting for pool to drain");
        uint64_t rem = deadline - now;
        struct timespec rel = {
            .tv_sec = (time_t)(rem / 1000000000uLL),
            .tv_nsec = (long)(rem % 1000000000uLL),
        };
        int rc = pthread_cond_timedwait_relative_np(&pool->cv, &pool->mu, &rel);
        assert(rc == 0 || rc == EINTR);
    }
    pthread_mutex_unlock(&pool->mu);
}

static OSStatus fake_probe(const char *target_id, bool ask_user, void *ctx) {
    FakeState *st = (FakeState *)ctx;
    pthread_mutex_lock(&st->mu);
    FakeTarget *t = fake_find_locked(target_id);
    assert(t != NULL);
    t->calls++;
    t->entered++;
    t->last_ask = ask_user;
    t->last_on_main = (pthread_main_np() != 0);
    st->total_calls++;
    uint32_t delay_ms = t->delay_ms;
    pthread_cond_broadcast(&st->cv);
    while (t->hold) {
        pthread_cond_wait(&st->cv, &st->mu);
    }
    OSStatus out = t->status;
    pthread_mutex_unlock(&st->mu);
    if (delay_ms > 0u) {
        struct timespec ts = {
            .tv_sec = (time_t)(delay_ms / 1000u),
            .tv_nsec = (long)((delay_ms % 1000u) * 1000000u),
        };
        nanosleep(&ts, NULL);
    }
    return out;
}

static void fake_log(const char *target_id, uint32_t timeout_ms, bool cap_full, void *ctx) {
    (void)timeout_ms;
    FakeState *st = (FakeState *)ctx;
    pthread_mutex_lock(&st->mu);
    if (cap_full) st->cap_logs++;
    else st->timeout_logs++;
    snprintf(st->last_logged, sizeof(st->last_logged), "%s", target_id ? target_id : "");
    pthread_mutex_unlock(&st->mu);
}

static OSStatus run_check(const char *id, bool ask_user, uint32_t timeout_ms) {
    return g2_ae_perm_check(&g_pool, id, ask_user, timeout_ms, fake_probe, &g_state, fake_log, &g_state);
}

static void test_fast_statuses_and_invalid_inputs(void) {
    fake_reset();
    fake_set("com.example.allowed", noErr, false, 0u);
    fake_set("com.example.denied", errAEEventNotPermitted, false, 0u);
    fake_set("com.example.ask", errAEEventWouldRequireUserConsent, false, 0u);

    OSStatus s1 = run_check("com.example.allowed", false, 200u);
    assert(s1 == noErr);
    assert(g2_ae_decide(s1, false) == G2AeRun);

    OSStatus s2 = run_check("com.example.denied", false, 200u);
    assert(s2 == errAEEventNotPermitted);
    assert(g2_ae_decide(s2, false) == G2AeSkip);
    assert(g2_ae_decide(s2, true) == G2AeSkip);

    OSStatus s3 = run_check("com.example.ask", false, 200u);
    assert(s3 == errAEEventWouldRequireUserConsent);
    assert(g2_ae_decide(s3, false) == G2AeSkip);
    assert(g2_ae_decide(s3, true) == G2AeAsk);

    // Silent probes run off the caller's (main) thread and never ask.
    pthread_mutex_lock(&g_state.mu);
    for (size_t i = 0; i < g_state.count; i++) {
        assert(!g_state.targets[i].last_ask);
        assert(!g_state.targets[i].last_on_main);
    }
    assert(g_state.timeout_logs == 0u);
    assert(g_state.cap_logs == 0u);
    pthread_mutex_unlock(&g_state.mu);

    // Invalid inputs fail cleanly without invoking the probe.
    assert(run_check(NULL, false, 50u) == paramErr);
    assert(run_check("", false, 50u) == paramErr);
    char too_long[G2_AE_PERM_TARGET_CAP + 8u];
    memset(too_long, 'a', sizeof(too_long) - 1u);
    too_long[sizeof(too_long) - 1u] = '\0';
    assert(run_check(too_long, false, 50u) == paramErr);
    assert(g2_ae_perm_in_flight_count(&g_pool) == 0u);
}

static void test_hung_target_dedup_isolation_and_recovery(void) {
    fake_reset();
    fake_set("com.example.wedged", noErr, true, 0u);
    fake_set("com.example.healthy", noErr, false, 0u);

    // First call waits for the short timeout, returns errAETimeout -> G2AeSkip, and logs once.
    OSStatus first = run_check("com.example.wedged", false, 40u);
    assert(first == errAETimeout);
    assert(g2_ae_decide(first, false) == G2AeSkip);
    assert(g2_ae_decide(first, true) == G2AeSkip);
    fake_wait_entered("com.example.wedged", 1u);
    assert(g2_ae_perm_in_flight_count(&g_pool) == 1u);
    assert(fake_calls("com.example.wedged") == 1u);
    assert(g_state.timeout_logs == 1u);
    assert(strcmp(g_state.last_logged, "com.example.wedged") == 0);

    // Repeat calls while still stuck return immediately without spawning or logging again.
    uint64_t t0 = g2_mono_ns();
    for (int i = 0; i < 5; i++) {
        OSStatus rep = run_check("com.example.wedged", false, 500u);
        assert(rep == errAETimeout);
        assert(g2_ae_decide(rep, false) == G2AeSkip);
    }
    uint64_t elapsed_ms = (g2_mono_ns() - t0) / 1000000uLL;
    assert(elapsed_ms < 100uLL);
    assert(fake_calls("com.example.wedged") == 1u);
    assert(g_state.timeout_logs == 1u);
    assert(g2_ae_perm_in_flight_count(&g_pool) == 1u);

    // An unrelated healthy target still succeeds while the first target remains hung.
    OSStatus ok = run_check("com.example.healthy", false, 200u);
    assert(ok == noErr);
    assert(g2_ae_decide(ok, false) == G2AeRun);
    assert(fake_calls("com.example.healthy") == 1u);
    assert(g2_ae_perm_in_flight_count(&g_pool) == 1u);

    // Late completion (even returning a stale error from a dying process) clears the slot cleanly
    // with no use-after-free, and the next call runs a fresh probe that succeeds.
    fake_set("com.example.wedged", procNotFound, false, 0u);
    wait_pool_idle(&g_pool);
    assert(g2_ae_perm_in_flight_count(&g_pool) == 0u);

    fake_set("com.example.wedged", noErr, false, 0u);
    OSStatus recovered = run_check("com.example.wedged", false, 200u);
    assert(recovered == noErr);
    assert(g2_ae_decide(recovered, false) == G2AeRun);
    assert(fake_calls("com.example.wedged") == 2u);
    assert(g2_ae_perm_in_flight_count(&g_pool) == 0u);
}

static void test_global_inflight_cap(void) {
    fake_reset();
    char ids[G2_AE_PERM_MAX_INFLIGHT][32];
    for (uint32_t i = 0; i < G2_AE_PERM_MAX_INFLIGHT; i++) {
        snprintf(ids[i], sizeof(ids[i]), "com.example.stuck.%u", (unsigned)i);
        fake_set(ids[i], noErr, true, 0u);
        assert(run_check(ids[i], false, 25u) == errAETimeout);
        fake_wait_entered(ids[i], 1u);
    }
    assert(g2_ae_perm_in_flight_count(&g_pool) == G2_AE_PERM_MAX_INFLIGHT);

    // A fifth distinct target is skipped immediately without spawning another thread, logging once.
    fake_set("com.example.overflow", noErr, false, 0u);
    uint64_t t0 = g2_mono_ns();
    assert(run_check("com.example.overflow", false, 500u) == errAETimeout);
    assert(run_check("com.example.overflow", false, 500u) == errAETimeout);
    uint64_t elapsed_ms = (g2_mono_ns() - t0) / 1000000uLL;
    assert(elapsed_ms < 100uLL);
    assert(fake_calls("com.example.overflow") == 0u);
    assert(g_state.cap_logs == 1u);
    assert(g2_ae_perm_in_flight_count(&g_pool) == G2_AE_PERM_MAX_INFLIGHT);

    // Releasing one stuck slot frees capacity for the overflow target.
    fake_set(ids[0], noErr, false, 0u);
    uint64_t deadline = g2_mono_ns() + 2000000000uLL;
    while (g2_ae_perm_in_flight_count(&g_pool) == G2_AE_PERM_MAX_INFLIGHT) {
        assert(g2_mono_ns() < deadline);
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 2000000 };
        nanosleep(&ts, NULL);
    }
    assert(run_check("com.example.overflow", false, 200u) == noErr);
    assert(fake_calls("com.example.overflow") == 1u);

    // Release the remaining stuck slots before exiting.
    for (uint32_t i = 1; i < G2_AE_PERM_MAX_INFLIGHT; i++) {
        fake_set(ids[i], noErr, false, 0u);
    }
    wait_pool_idle(&g_pool);
}

typedef struct {
    OSStatus status;
} AskResult;

static void *ask_caller_thread(void *arg) {
    AskResult *res = (AskResult *)arg;
    // Timeout is 15 ms, probe delays 100 ms: ask_user == true must wait for completion.
    res->status = run_check("com.example.prompt", true, 15u);
    return NULL;
}

static void test_interactive_ask_unbounded(void) {
    fake_reset();
    fake_set("com.example.prompt", noErr, false, 100u);

    AskResult res = { .status = errAETimeout };
    pthread_t tid;
    assert(pthread_create(&tid, NULL, ask_caller_thread, &res) == 0);
    assert(pthread_join(tid, NULL) == 0);

    assert(res.status == noErr);
    assert(fake_calls("com.example.prompt") == 1u);
    pthread_mutex_lock(&g_state.mu);
    FakeTarget *t = fake_find_locked("com.example.prompt");
    assert(t && t->last_ask);
    assert(g_state.timeout_logs == 0u);
    pthread_mutex_unlock(&g_state.mu);
    assert(g2_ae_perm_in_flight_count(&g_pool) == 0u);
}

int main(void) {
    @autoreleasepool {
        test_fast_statuses_and_invalid_inputs();
        test_hung_target_dedup_isolation_and_recovery();
        test_global_inflight_cap();
        test_interactive_ask_unbounded();
        printf("ae_perm_mac_test: ok\n");
    }
    return 0;
}
