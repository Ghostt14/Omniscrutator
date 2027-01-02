// Startup tuning for glibc's allocator.
// By default glibc raises its mmap threshold (up to 32 MiB) each time a large mmapped block is
// freed. Later image decode buffers then come from the heap, where fragmentation can keep tens of
// MiB resident after free(). Pinning both thresholds at glibc's initial 128 KiB turns that off,
// so large buffers go back to the kernel when freed.
#pragma once

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#ifdef __GLIBC__
#include <malloc.h>

#define SB_MALLOC_THRESHOLD (128 * 1024)

// True when the user tuned glibc's allocator through the environment. Setting any of these
// legacy variables also disables glibc's dynamic thresholds.
static inline bool sb_malloc_user_tuned(void) {
    static const char *const vars[] = {
        "MALLOC_MMAP_THRESHOLD_", "MALLOC_TRIM_THRESHOLD_", "MALLOC_TOP_PAD_", "MALLOC_MMAP_MAX_",
    };
    for (size_t i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
        if (getenv(vars[i])) return true;
    }
    const char *tunables = getenv("GLIBC_TUNABLES");
    return tunables && strstr(tunables, "glibc.malloc.") != NULL;
}
#endif

// Pin glibc's mmap and trim thresholds. Returns false when skipped or unsupported.
static inline bool sb_malloc_tune(void) {
#ifdef __GLIBC__
    if (sb_malloc_user_tuned()) return false;
    bool mmap_ok = mallopt(M_MMAP_THRESHOLD, SB_MALLOC_THRESHOLD) != 0;
    bool trim_ok = mallopt(M_TRIM_THRESHOLD, SB_MALLOC_THRESHOLD) != 0;
    return mmap_ok && trim_ok;
#else
    return false;
#endif
}
