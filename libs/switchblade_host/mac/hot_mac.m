// Images stay mapped: live Blood values can reference old rodata/runtime slabs.
// Only dlopen/dlsym run on the preparation thread. Blood exports, native UI and
// active/previous image commits run exclusively on the main frame thread.
#define _POSIX_C_SOURCE 200809L
#include "switchblade_abi.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint64_t (*init)(uint64_t, uint64_t);
    uint64_t (*tick)(uint64_t, uint64_t, uint64_t);
    void (*export_session)(uint64_t, uint64_t);
    void (*shutdown)(uint64_t, uint64_t, uint64_t);
} HotImage;
typedef struct {
    HotImage image;
    char path[4096], abi[33], error[4096];
    uint64_t load_us;
} HotLoad;

static HotImage active, previous;
static char state_abi[33], request_path[4096], message[8192];
static uint64_t generation, request_id, last_load_us;
static HotLoad pending;
// 0 idle, 1 preparing, 2 ready, 3 failed. Release/acquire publishes all task data.
static atomic_int preparation;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + (uint64_t)ts.tv_nsec;
}
static int inputs(HotLoad *load, const uint8_t *path, uint64_t len,
                  const uint8_t *abi, uint64_t abi_len, uint8_t *err, uint64_t cap) {
    if (!len || len >= sizeof(load->path) || memchr(path, 0, len) || abi_len != 32) {
        if (cap) snprintf((char *)err, cap, "invalid dylib path or state ABI");
        return 0;
    }
    for (uint64_t i = 0; i < abi_len; ++i) {
        if (!((abi[i] >= '0' && abi[i] <= '9') || (abi[i] >= 'a' && abi[i] <= 'f'))) {
            if (cap) snprintf((char *)err, cap, "invalid state ABI hex");
            return 0;
        }
    }
    memcpy(load->path, path, len); load->path[len] = 0;
    memcpy(load->abi, abi, 32); load->abi[32] = 0;
    return 1;
}
static int open_image(HotLoad *load) {
    uint64_t start = now_ns();
    void *image = dlopen(load->path, RTLD_NOW | RTLD_LOCAL);
    if (!image) {
        snprintf(load->error, sizeof(load->error), "%s", dlerror());
        return 0;
    }
    // Remove immediately after dlopen, even if an export is missing.
    if (unlink(load->path) != 0) {
        dlclose(image);
        snprintf(load->error, sizeof(load->error), "loaded image but unlink failed");
        return 0;
    }
    load->image = (HotImage) {
        .init = dlsym(image, "sb_hot_init"),
        .tick = dlsym(image, "sb_hot_tick"),
        .export_session = dlsym(image, "sb_hot_export_session"),
        .shutdown = dlsym(image, "sb_hot_shutdown"),
    };
    load->load_us = (now_ns() - start) / 1000;
    if (!load->image.init || !load->image.tick || !load->image.export_session || !load->image.shutdown) {
        load->image = (HotImage){0};
        dlclose(image);
        snprintf(load->error, sizeof(load->error), "missing sb_hot export");
        return 0;
    }
    return 1;
}
static int32_t commit_image(const HotLoad *load) {
    int32_t result = generation && memcmp(state_abi, load->abi, 32) != 0 ? 2 : 1;
    previous = active; active = load->image;
    memcpy(state_abi, load->abi, sizeof(state_abi));
    last_load_us = load->load_us;
    ++generation;
    return result;
}
// Initial load, before there is an application frame to keep responsive.
int32_t switchblade_hot_load(const uint8_t *path, uint64_t len, const uint8_t *abi,
                            uint64_t abi_len, uint8_t *err, uint64_t cap) {
    HotLoad load = {0};
    if (!inputs(&load, path, len, abi, abi_len, err, cap)) return 0;
    if (!open_image(&load)) {
        if (cap) snprintf((char *)err, cap, "%s", load.error);
        return 0;
    }
    return commit_image(&load);
}
static void *prepare_image(void *unused) {
    (void)unused;
    int result = open_image(&pending);
    atomic_store_explicit(&preparation, result ? 2 : 3, memory_order_release);
    return NULL; // No access to pending after publishing it.
}
int32_t switchblade_hot_prepare(const uint8_t *path, uint64_t len, const uint8_t *abi,
                               uint64_t abi_len, uint8_t *err, uint64_t cap) {
    if (atomic_load_explicit(&preparation, memory_order_acquire) != 0) {
        if (cap) snprintf((char *)err, cap, "image preparation already pending");
        return 0;
    }
    if (!inputs(&pending, path, len, abi, abi_len, err, cap)) return 0;
    atomic_store_explicit(&preparation, 1, memory_order_release);
    pthread_t thread;
    if (pthread_create(&thread, NULL, prepare_image, NULL) != 0) {
        atomic_store_explicit(&preparation, 0, memory_order_release);
        if (cap) snprintf((char *)err, cap, "could not start image preparation");
        return 0;
    }
    pthread_detach(thread);
    return 1;
}
// Nonblocking main-thread commit. -1 means the old image should keep ticking.
int32_t switchblade_hot_finish(uint8_t *err, uint64_t cap) {
    int state = atomic_load_explicit(&preparation, memory_order_acquire);
    if (state == 1) return -1;
    if (state == 0) return 0;
    int32_t result = 0;
    if (state == 2) result = commit_image(&pending);
    else if (cap) snprintf((char *)err, cap, "%s", pending.error);
    atomic_store_explicit(&preparation, 0, memory_order_release);
    return result;
}
uint64_t switchblade_hot_load_us(void) { return last_load_us; }
uint64_t switchblade_hot_call_init(uint64_t host, uint64_t reuse) { return active.init(host, reuse); }
uint64_t switchblade_hot_call_tick(uint64_t raw, uint64_t host, uint64_t flags, uint64_t old) {
    return (old ? previous : active).tick(raw, host, flags);
}
void switchblade_hot_call_export_session(uint64_t raw, uint64_t host, uint64_t old) {
    (old ? previous : active).export_session(raw, host);
}
void switchblade_hot_call_shutdown(uint64_t raw, uint64_t host, uint64_t close_host, uint64_t old) {
    (old ? previous : active).shutdown(raw, host, close_host);
}
uint64_t switchblade_hot_active_gen(void) { return generation; }
uint64_t switchblade_mac_hot_request(uint64_t id, const uint8_t *path, uint64_t len) {
    if (!generation || request_id || len >= sizeof(request_path) || (len && memchr(path, 0, len))) return 0;
    if (len) memcpy(request_path, path, len);
    request_path[len] = 0;
    request_id = id;
    return 1;
}
uint64_t switchblade_hot_take_request(uint8_t *path, uint64_t cap) {
    if (!request_id || cap <= strlen(request_path)) return 0;
    memcpy(path, request_path, strlen(request_path) + 1);
    uint64_t id = request_id; request_id = 0;
    return id;
}
void switchblade_hot_set_message(const uint8_t *text, uint64_t len) {
    if (len >= sizeof(message)) len = sizeof(message) - 1;
    if (len) memcpy(message, text, len);
    message[len] = 0;
}
uint64_t switchblade_hot_get_message(uint8_t *out, uint64_t cap) {
    uint64_t len = strlen(message);
    if (len > cap) len = cap;
    memcpy(out, message, len);
    return len;
}