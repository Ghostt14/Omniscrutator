// Shared 16-slot generation-tagged, borrow-counted window handle table for native UI shells.
// Handles pack ((gen << 32) | (slot + 1)) with gen != 0 so 0 is always invalid/full and stale
// handles cannot alias reopened windows (ABA-safe). Every cross-thread entry point acquires a
// scoped borrow; closing marks the slot closing, optionally wakes any thread blocked in poll,
// and drains all active borrows before returning the owned pointer for teardown and free.
#pragma once
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef UI_MAX_WINDOWS
#define UI_MAX_WINDOWS 16u
#endif

_Static_assert(UI_MAX_WINDOWS >= 1u && UI_MAX_WINDOWS <= 0xFFFFu, "UI_MAX_WINDOWS out of range");

typedef void (*UiHostWakeFn)(void *ptr);

typedef struct UiHostTable {
#ifdef _WIN32
    SRWLOCK            mu;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t    mu;
    pthread_cond_t     cv;
#endif
    void              *slots[UI_MAX_WINDOWS];
    uint64_t           handles[UI_MAX_WINDOWS];
    uint32_t           in_flight[UI_MAX_WINDOWS];
    bool               closing[UI_MAX_WINDOWS];
    uint32_t           next_gen;
} UiHostTable;

#ifdef _WIN32
#define UI_HOST_TABLE_INIT {       \
    .mu = SRWLOCK_INIT,            \
    .cv = CONDITION_VARIABLE_INIT, \
    .slots = { 0 },                \
    .handles = { 0 },              \
    .in_flight = { 0 },            \
    .closing = { 0 },              \
    .next_gen = 1u,                \
}
#else
#define UI_HOST_TABLE_INIT {           \
    .mu = PTHREAD_MUTEX_INITIALIZER,   \
    .cv = PTHREAD_COND_INITIALIZER,    \
    .slots = { 0 },                    \
    .handles = { 0 },                  \
    .in_flight = { 0 },                \
    .closing = { 0 },                  \
    .next_gen = 1u,                    \
}
#endif

static inline void ui_host_table_lock(UiHostTable *t) {
#ifdef _WIN32
    AcquireSRWLockExclusive(&t->mu);
#else
    pthread_mutex_lock(&t->mu);
#endif
}

static inline void ui_host_table_unlock(UiHostTable *t) {
#ifdef _WIN32
    ReleaseSRWLockExclusive(&t->mu);
#else
    pthread_mutex_unlock(&t->mu);
#endif
}

static inline void ui_host_table_wait(UiHostTable *t) {
#ifdef _WIN32
    (void)SleepConditionVariableSRW(&t->cv, &t->mu, INFINITE, 0);
#else
    pthread_cond_wait(&t->cv, &t->mu);
#endif
}

static inline void ui_host_table_wake_all(UiHostTable *t) {
#ifdef _WIN32
    WakeAllConditionVariable(&t->cv);
#else
    pthread_cond_broadcast(&t->cv);
#endif
}

static inline bool ui_host_table_decode(uint64_t handle, uint32_t *slot_out) {
    uint32_t gen = (uint32_t)(handle >> 32);
    uint32_t low = (uint32_t)(handle & 0xFFFFFFFFuLL);
    if (gen == 0u || low == 0u || low > UI_MAX_WINDOWS) return false;
    if (slot_out) *slot_out = low - 1u;
    return true;
}

static inline uint64_t ui_host_table_alloc(UiHostTable *t, void *ptr) {
    if (!t || !ptr) return 0uLL;
    uint64_t handle = 0uLL;
    ui_host_table_lock(t);
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS; i++) {
        if (!t->slots[i] && !t->closing[i] && t->in_flight[i] == 0u) {
            uint32_t gen = t->next_gen++;
            if (gen == 0u) gen = t->next_gen++;
            handle = ((uint64_t)gen << 32) | (uint64_t)(i + 1u);
            t->slots[i] = ptr;
            t->handles[i] = handle;
            t->in_flight[i] = 0u;
            t->closing[i] = false;
            break;
        }
    }
    ui_host_table_unlock(t);
    return handle;
}

static inline void *ui_host_table_borrow(UiHostTable *t, uint64_t handle) {
    uint32_t slot = 0u;
    if (!t || !ui_host_table_decode(handle, &slot)) return NULL;
    ui_host_table_lock(t);
    void *ptr = t->slots[slot];
    if (ptr && t->handles[slot] == handle && !t->closing[slot] && t->in_flight[slot] < UINT32_MAX) {
        t->in_flight[slot]++;
    } else {
        ptr = NULL;
    }
    ui_host_table_unlock(t);
    return ptr;
}

static inline void ui_host_table_end_borrow(UiHostTable *t, uint64_t handle) {
    uint32_t slot = 0u;
    if (!t || !ui_host_table_decode(handle, &slot)) return;
    ui_host_table_lock(t);
    if (t->handles[slot] == handle && t->in_flight[slot] > 0u) {
        t->in_flight[slot]--;
        if (t->in_flight[slot] == 0u && t->closing[slot]) {
            ui_host_table_wake_all(t);
        }
    }
    ui_host_table_unlock(t);
}

// Atomically marks `handle` closing, invokes optional `wake_fn(ptr)` without holding `t->mu`
// when any borrow is active, waits for all active borrows to drain, clears the slot, and returns
// the owned pointer once. Concurrent or repeat releases return NULL.
static inline void *ui_host_table_release(UiHostTable *t, uint64_t handle, UiHostWakeFn wake_fn) {
    uint32_t slot = 0u;
    if (!t || !ui_host_table_decode(handle, &slot)) return NULL;
    ui_host_table_lock(t);
    void *ptr = t->slots[slot];
    if (!ptr || t->handles[slot] != handle || t->closing[slot]) {
        ui_host_table_unlock(t);
        return NULL;
    }
    t->closing[slot] = true;
    if (wake_fn && t->in_flight[slot] > 0u) {
        ui_host_table_unlock(t);
        wake_fn(ptr);
        ui_host_table_lock(t);
    }
    while (t->in_flight[slot] > 0u) {
        ui_host_table_wait(t);
    }
    t->slots[slot] = NULL;
    t->handles[slot] = 0uLL;
    t->closing[slot] = false;
    ui_host_table_unlock(t);
    return ptr;
}

typedef struct UiHostBorrow {
    UiHostTable *table;
    uint64_t     handle;
    void        *ptr;
} UiHostBorrow;

static inline void ui_host_borrow_end(UiHostBorrow *b) {
    if (b && b->ptr && b->table) {
        ui_host_table_end_borrow(b->table, b->handle);
        b->ptr = NULL;
        b->handle = 0uLL;
    }
}

#define UI_HOST_BORROW(Type, var, table_ptr, host_handle)                       \
    UiHostBorrow var##_borrow_ __attribute__((cleanup(ui_host_borrow_end))) = { \
        .table = (table_ptr),                                                   \
        .handle = (host_handle),                                                \
        .ptr = ui_host_table_borrow((table_ptr), (host_handle)),                \
    };                                                                          \
    Type *var = (Type *)var##_borrow_.ptr

#define UI_HOST_END_BORROW(var)             \
    do {                                    \
        ui_host_borrow_end(&var##_borrow_); \
        var = NULL;                         \
    } while (0)
