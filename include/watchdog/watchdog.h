#pragma once

// Opt-in API for MemoryWatchdog (libmemorywatchdog.so).
//
// Any mod can call these functions directly (the symbols are exported from
// libmemorywatchdog.so), or dlsym them from that library. Allocations made
// through this API come from the calling mod's own subheap, carry a redzone,
// and are counted for that mod only.
//
// Crash attribution and leak reports work without the API, but memory
// tracking and redzones only cover allocations made through it.

#include <stddef.h>
#include <stdint.h>

#define WATCHDOG_API_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif

typedef struct watchdog_handle_s* watchdog_handle;

typedef struct watchdog_stats {
    size_t current_bytes;      // bytes currently allocated (live, not quarantined)
    size_t peak_bytes;         // highest current_bytes seen
    size_t soft_limit_bytes;   // over this, the mod becomes a suspect
    size_t hard_limit_bytes;   // suspect mods cannot allocate past this
    uint64_t total_allocs;     // successful allocations
    uint64_t total_frees;      // frees
    uint64_t denied_allocs;    // allocations refused by the watchdog
    int suspect;               // 1 when marked suspect, 0 otherwise
} watchdog_stats;

// Register a mod name and create (or return) its subheap.
// Returns NULL on failure. Calling it again with the same name returns the same handle.
__attribute__((visibility("default"))) watchdog_handle watchdog_register_mod(const char* mod_name);

// Allocate / free / reallocate from the mod's subheap.
// Returns NULL on failure (out of space, or denied because the mod is a suspect over its hard limit).
__attribute__((visibility("default"))) void* watchdog_alloc(watchdog_handle handle, size_t size);
__attribute__((visibility("default"))) void* watchdog_calloc(watchdog_handle handle, size_t count, size_t size);
__attribute__((visibility("default"))) void* watchdog_realloc(watchdog_handle handle, void* ptr, size_t size);
__attribute__((visibility("default"))) void watchdog_free(watchdog_handle handle, void* ptr);

// Change the soft/hard limits for a mod. Pass 0 to keep the current value.
// Hard limit is clamped to the subheap size.
__attribute__((visibility("default"))) int watchdog_set_limits(watchdog_handle handle, size_t soft_bytes, size_t hard_bytes);

// Fill stats for a mod. Returns 1 on success, 0 on a bad handle.
__attribute__((visibility("default"))) int watchdog_get_stats(watchdog_handle handle, watchdog_stats* out);

// Find which registered mod owns an address (inside its subheap).
// Copies the mod name into out_name (NUL terminated) and returns 1 if found, 0 otherwise.
__attribute__((visibility("default"))) int watchdog_owner_of(const void* ptr, char* out_name, size_t out_size);

// API version of the loaded watchdog library (compare with WATCHDOG_API_VERSION).
__attribute__((visibility("default"))) uint32_t watchdog_api_version(void);

#ifdef __cplusplus
}  // extern "C"
#endif
