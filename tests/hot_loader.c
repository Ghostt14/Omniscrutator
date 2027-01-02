#include "../libs/switchblade_host/mac/switchblade_abi.h"
#include <assert.h>
#include <stdio.h>
#include <sched.h>
#include <time.h>
#include <string.h>
#include <unistd.h>

uint64_t hot_test_exported, hot_test_dropped;
static int load(const char *path, const char *abi) {
    uint8_t error[1024] = {0};
    return switchblade_hot_load((const uint8_t *)path, strlen(path),
                               (const uint8_t *)abi, strlen(abi), error, sizeof(error));
}

int main(int argc, char **argv) {
    assert(argc == 5);
    const char *a = "11111111111111111111111111111111";
    const char *b = "22222222222222222222222222222222";
    const uint8_t empty[] = "";
    uint8_t path[64] = {0};
    assert(!switchblade_mac_hot_request(9, empty, 0));
    assert(load(argv[1], "invalid") == 0 && access(argv[1], F_OK) == 0);
    assert(load(argv[1], a) == 1 && access(argv[1], F_OK) != 0);
    uint64_t raw = switchblade_hot_call_init(0, 0);
    assert(switchblade_hot_call_tick(raw, 0, 0, 0) == 1);
    assert(switchblade_hot_active_gen() == 1);
    assert(switchblade_mac_hot_request(9, empty, 0));
    assert(!switchblade_mac_hot_request(10, empty, 0));
    assert(switchblade_hot_take_request(path, sizeof(path)) == 9 && path[0] == 0);
    assert(switchblade_hot_take_request(path, sizeof(path)) == 0);
    assert(load(argv[2], a) == 1 && access(argv[2], F_OK) != 0);
    assert(switchblade_hot_call_tick(raw, 0, 0, 0) == 2);
    assert(switchblade_hot_call_tick(raw, 0, 0, 1) == 1);
    assert(strcmp((const char *)(uintptr_t)raw, "resident rodata") == 0);
    // A missing export must leave both active and previous pointers unchanged.
    assert(load(argv[3], a) == 0 && access(argv[3], F_OK) != 0);
    assert(switchblade_hot_active_gen() == 2);
    assert(switchblade_hot_call_tick(raw, 0, 0, 0) == 2);
    assert(switchblade_hot_call_tick(raw, 0, 0, 1) == 1);
    uint8_t err[1024] = {0};
    assert(switchblade_hot_prepare((const uint8_t *)argv[4], strlen(argv[4]),
                                  (const uint8_t *)b, strlen(b), err, sizeof(err)) == 1);
    assert(switchblade_hot_prepare((const uint8_t *)argv[4], strlen(argv[4]),
                                  (const uint8_t *)b, strlen(b), err, sizeof(err)) == 0);
    int result = -1;
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (result == -1) {
        assert(switchblade_hot_call_tick(raw, 0, 0, 0) == 2);
        result = switchblade_hot_finish(err, sizeof(err));
        sched_yield();
        clock_gettime(CLOCK_MONOTONIC, &now);
        assert(now.tv_sec - start.tv_sec < 5);
    }
    assert(result == 2 && access(argv[4], F_OK) != 0);
    switchblade_hot_call_export_session(raw, 0, 1);
    switchblade_hot_call_shutdown(raw, 0, 0, 1);
    assert(hot_test_exported == 2 && hot_test_dropped == 2);
    assert(switchblade_hot_call_tick(raw, 0, 0, 0) == 3);
    assert(strcmp((const char *)(uintptr_t)raw, "resident rodata") == 0);
    puts("hot loader: transactional load, old-generation cleanup, retained rodata, request barrier PASS");
}