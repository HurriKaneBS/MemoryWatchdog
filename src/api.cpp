#include "watchdog/watchdog.h"
#include "internal.hpp"

#include <cstring>

extern "C" __attribute__((visibility("default"))) uint32_t watchdog_api_version(void) {
    return WATCHDOG_API_VERSION;
}

extern "C" __attribute__((visibility("default"))) watchdog_handle watchdog_register_mod(const char* mod_name) {
    return MemoryWatchdog::heap::registerMod(mod_name);
}

extern "C" __attribute__((visibility("default"))) void* watchdog_alloc(watchdog_handle handle, size_t size) {
    return MemoryWatchdog::heap::alloc(handle, size);
}

extern "C" __attribute__((visibility("default"))) void* watchdog_calloc(watchdog_handle handle, size_t count, size_t size) {
    if (size != 0 && count > (static_cast<size_t>(-1) / size)) return nullptr;
    const size_t total = count * size;
    void* ptr = MemoryWatchdog::heap::alloc(handle, total);
    if (ptr && total != 0) std::memset(ptr, 0, total);
    return ptr;
}

extern "C" __attribute__((visibility("default"))) void* watchdog_realloc(watchdog_handle handle, void* ptr, size_t size) {
    return MemoryWatchdog::heap::realloc(handle, ptr, size);
}

extern "C" __attribute__((visibility("default"))) void watchdog_free(watchdog_handle handle, void* ptr) {
    MemoryWatchdog::heap::free(handle, ptr);
}

extern "C" __attribute__((visibility("default"))) int watchdog_set_limits(watchdog_handle handle, size_t soft_bytes, size_t hard_bytes) {
    return MemoryWatchdog::heap::setLimits(handle, soft_bytes, hard_bytes);
}

extern "C" __attribute__((visibility("default"))) int watchdog_get_stats(watchdog_handle handle, watchdog_stats* out) {
    return MemoryWatchdog::heap::getStats(handle, out);
}

extern "C" __attribute__((visibility("default"))) int watchdog_owner_of(const void* ptr, char* out_name, size_t out_size) {
    return MemoryWatchdog::heap::ownerOf(ptr, out_name, out_size);
}
