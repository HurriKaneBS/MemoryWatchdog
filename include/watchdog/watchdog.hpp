#pragma once

// C++ convenience wrapper around watchdog.h for mods that use the opt-in API.
// Example:
//   Watchdog::Allocator heap("MyMod");
//   auto* data = heap.alloc(1024);
//   heap.free(data);

#include "watchdog.h"

#include <new>
#include <utility>

namespace Watchdog {
class Allocator {
public:
    explicit Allocator(const char* modName) : handle(watchdog_register_mod(modName)) {}
    Allocator(const Allocator&) = delete;
    Allocator& operator=(const Allocator&) = delete;

    explicit operator bool() const { return handle != nullptr; }
    watchdog_handle get() const { return handle; }

    void* alloc(size_t size) { return watchdog_alloc(handle, size); }
    void* calloc(size_t count, size_t size) { return watchdog_calloc(handle, count, size); }
    void* realloc(void* ptr, size_t size) { return watchdog_realloc(handle, ptr, size); }
    void free(void* ptr) { watchdog_free(handle, ptr); }

    template <typename T, typename... Args>
    T* make(Args&&... args) {
        void* mem = alloc(sizeof(T));
        if (!mem) return nullptr;
        return new (mem) T(std::forward<Args>(args)...);
    }

    template <typename T>
    void destroy(T* ptr) {
        if (!ptr) return;
        ptr->~T();
        free(ptr);
    }

private:
    watchdog_handle handle;
};
}  // namespace Watchdog
