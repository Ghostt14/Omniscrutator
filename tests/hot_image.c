// Tiny image for testing transactional native loading, independent of the Blood compiler.
#include <stdint.h>
extern uint64_t hot_test_exported, hot_test_dropped;
uint64_t sb_hot_init(uint64_t host, uint64_t reuse) {
    (void)host; (void)reuse;
    return (uint64_t)(uintptr_t)"resident rodata";
}
uint64_t sb_hot_tick(uint64_t raw, uint64_t host, uint64_t flags) {
    (void)raw; (void)host; (void)flags;
    return HOT_TEST_GENERATION;
}
void sb_hot_export_session(uint64_t raw, uint64_t host) {
    (void)raw; (void)host;
    hot_test_exported = HOT_TEST_GENERATION;
}
#ifndef HOT_TEST_INCOMPLETE
void sb_hot_shutdown(uint64_t raw, uint64_t host, uint64_t close_host) {
    (void)raw; (void)host; (void)close_host;
    hot_test_dropped = HOT_TEST_GENERATION;
}
#endif