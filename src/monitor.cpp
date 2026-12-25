#include "internal.hpp"

#include <chrono>
#include <thread>

namespace MemoryWatchdog {

void startMonitor() {
    std::thread([] {
        int ticks = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            ++ticks;
            // /proc/self/maps scans and dl_iterate_phdr take system locks that
            // can stall the game UI. Late mods only appear during startup, so
            // scan often for the first 30 seconds and then rarely.
            if (ticks <= 30 || (ticks % 10) == 0) {
                crash::refreshModuleTable();
                intercept::scan();
            }
            heap::tick();
            intercept::reportTick();
        }
    }).detach();
}

}  // namespace MemoryWatchdog
