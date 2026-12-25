#pragma once

#include "watchdog/watchdog.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace MemoryWatchdog {

inline constexpr size_t kMaxMods = 64;
inline constexpr size_t kPageSize = 4096;

// Shared with the crash handler. The heap publishes these fields at
// registration, and the signal handler reads them without locks.
struct SharedModInfo {
    std::atomic<uintptr_t> mapStart{0};     // first guard page
    std::atomic<uintptr_t> mapEnd{0};       // end of trailing guard page
    std::atomic<uintptr_t> usableStart{0};  // first usable byte
    std::atomic<uintptr_t> usableEnd{0};    // last usable byte
    char name[64]{};
};

inline SharedModInfo g_sharedMods[kMaxMods];
inline std::atomic<uint32_t> g_sharedModCount{0};

namespace heap {
    struct ModSnapshot {
        char name[64];
        watchdog_stats stats;
    };
    void init();
    void tick();
    watchdog_handle registerMod(const char* name);
    void* alloc(watchdog_handle handle, size_t size);
    void* realloc(watchdog_handle handle, void* ptr, size_t size);
    void free(watchdog_handle handle, void* ptr);
    int setLimits(watchdog_handle handle, size_t softBytes, size_t hardBytes);
    int getStats(watchdog_handle handle, watchdog_stats* out);
    int ownerOf(const void* ptr, char* outName, size_t outSize);
    watchdog_handle ownerHandle(const void* ptr);
    void debugPointerInfo(const void* ptr, char* out, size_t outCap);
    size_t getDefaultSoftLimit();
    size_t getDefaultHardLimit();
    void setDefaultLimits(size_t softBytes, size_t hardBytes);
    void listMods(std::vector<ModSnapshot>& out);
}  // namespace heap

namespace crash {
    void install();
    void refreshModuleTable();
}  // namespace crash

namespace intercept {
    void init();
    void scan();
    void reportTick();
}  // namespace intercept

namespace logfile {
    // Builds /sdcard/ModData/<app id>/logs2/MemoryWatchdog/<fileName> and makes the folder.
    bool buildPath(const char* fileName, char* out, size_t outCap);
    // Opens the file for append. Returns -1 on failure.
    int openAppend(const char* fileName);
    // Signal-safe single write.
    void writeLine(int fd, const char* data, size_t len);
}  // namespace logfile

void startMonitor();

}  // namespace MemoryWatchdog
