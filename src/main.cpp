#include "main.hpp"
#include "internal.hpp"
#include "ui.hpp"

#include "scotland2/shared/modloader.h"
#include "beatsaber-hook/shared/utils/il2cpp-functions.hpp"
#include "bsml/shared/BSML.hpp"

static modloader::ModInfo modInfo{MOD_ID, VERSION, 0};

extern "C" __attribute__((visibility("default"))) void setup(CModInfo* info) noexcept {
    *info = modInfo.to_c();
    logger.info("MemoryWatchdog setup");
}

extern "C" __attribute__((visibility("default"))) void late_load() noexcept {
    MemoryWatchdog::heap::init();
    MemoryWatchdog::intercept::init();
    MemoryWatchdog::crash::install();
    MemoryWatchdog::crash::refreshModuleTable();
    MemoryWatchdog::startMonitor();

    il2cpp_functions::Init();
    BSML::Init();
    BSML::Register::RegisterMainMenuViewControllerMethod(
        "MemoryWatchdog", "MemoryWatchdog", "Memory watchdog settings and stats", DidActivate);

    logger.info("MemoryWatchdog loaded (api v{})", WATCHDOG_API_VERSION);
}
