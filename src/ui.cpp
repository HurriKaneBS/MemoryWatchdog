#include "ui.hpp"
#include "internal.hpp"
#include "main.hpp"

#include "bsml/shared/BSML.hpp"
#include "HMUI/CurvedTextMeshPro.hpp"
#include "TMPro/FontStyles.hpp"
#include "UnityEngine/GameObject.hpp"
#include "UnityEngine/RectTransform.hpp"
#include "UnityEngine/UI/LayoutElement.hpp"

#include <fmt/format.h>
#include <string>
#include <vector>

namespace {

HMUI::CurvedTextMeshPro* g_apiText = nullptr;
HMUI::CurvedTextMeshPro* g_limitsText = nullptr;
HMUI::CurvedTextMeshPro* g_countText = nullptr;
HMUI::CurvedTextMeshPro* g_modsText = nullptr;

std::string buildModsText() {
    std::vector<MemoryWatchdog::heap::ModSnapshot> mods;
    MemoryWatchdog::heap::listMods(mods);
    if (mods.empty()) {
        return "No mods tracked yet. Mods must opt in with watchdog_alloc to be tracked.";
    }
    std::string out = fmt::format("Tracked mods ({}):", mods.size());
    for (const auto& m : mods) {
        out += fmt::format("\n{}: {:.1f} / {:.1f} MiB, peak {:.1f} MiB, denied {}, suspect {}",
                           m.name, m.stats.current_bytes / 1048576.0, m.stats.hard_limit_bytes / 1048576.0,
                           m.stats.peak_bytes / 1048576.0, m.stats.denied_allocs, m.stats.suspect ? "yes" : "no");
    }
    return out;
}

void setLayoutHeight(UnityEngine::GameObject* go, float height) {
    if (!go) return;
    auto* rect = go->GetComponent<UnityEngine::RectTransform*>();
    if (rect) {
        auto size = rect->get_sizeDelta();
        rect->set_sizeDelta({size.x, height});
    }
    auto* layout = go->GetComponent<UnityEngine::UI::LayoutElement*>();
    if (!layout) return;
    layout->set_preferredHeight(height);
    layout->set_minHeight(height);
    layout->set_flexibleHeight(0.0f);
}

void addSpacer(UnityEngine::GameObject* container, float height) {
    auto* text = BSML::Lite::CreateText(container, "", TMPro::FontStyles::Normal, 4.0f);
    if (!text) return;
    setLayoutHeight(text->get_gameObject(), height);
}

HMUI::CurvedTextMeshPro* addLine(UnityEngine::GameObject* container, float height) {
    auto* text = BSML::Lite::CreateText(container, "", TMPro::FontStyles::Normal, 4.0f);
    if (text) setLayoutHeight(text->get_gameObject(), height);
    return text;
}

void refreshInfo() {
    const size_t soft = MemoryWatchdog::heap::getDefaultSoftLimit();
    const size_t hard = MemoryWatchdog::heap::getDefaultHardLimit();
    const uint32_t count = MemoryWatchdog::g_sharedModCount.load(std::memory_order_acquire);
    if (g_apiText) {
        g_apiText->set_text(fmt::format("API v{} | mod subheap: 4096 MiB virtual, songcore: 32768 MiB virtual", WATCHDOG_API_VERSION));
    }
    if (g_limitsText) {
        g_limitsText->set_text(
            fmt::format("Default limits: soft {:.0f} MiB, hard {:.0f} MiB", soft / 1048576.0, hard / 1048576.0));
    }
    if (g_countText) {
        g_countText->set_text(fmt::format("Tracked mods: {}", count));
    }
    if (g_modsText) {
        logger.info("ui: building mods text");
        const std::string mods = buildModsText();
        logger.info("ui: mods text built ({} bytes)", mods.size());
        g_modsText->set_text(mods);
        logger.info("ui: mods text set");
        size_t lines = 1;
        for (char c : mods) {
            if (c == '\n') ++lines;
        }
        setLayoutHeight(g_modsText->get_gameObject(), static_cast<float>(lines) * 6.0f);
        logger.info("ui: mods text height set ({} lines)", lines);
    }
}

}  // namespace

void DidActivate(HMUI::ViewController* self, bool firstActivation, bool, bool) {
    if (!self) return;
    logger.info("ui: DidActivate first={}", firstActivation ? 1 : 0);

    if (firstActivation) {
        auto* container = BSML::Lite::CreateScrollableSettingsContainer(self);

        g_apiText = addLine(container, 6.0f);
        addSpacer(container, 1.0f);
        g_limitsText = addLine(container, 6.0f);
        addSpacer(container, 1.0f);
        g_countText = addLine(container, 6.0f);
        addSpacer(container, 3.0f);

        BSML::Lite::CreateIncrementSetting(container, "Soft limit (MiB)", 0, 1.0f,
                                           static_cast<float>(MemoryWatchdog::heap::getDefaultSoftLimit() / 1048576.0),
                                           1.0f, 4095.0f, [](float value) {
                                               const size_t bytes = static_cast<size_t>(value) * 1048576;
                                               MemoryWatchdog::heap::setDefaultLimits(bytes, 0);
                                               refreshInfo();
                                           });
        addSpacer(container, 2.0f);

        BSML::Lite::CreateIncrementSetting(container, "Hard limit (MiB)", 0, 1.0f,
                                           static_cast<float>(MemoryWatchdog::heap::getDefaultHardLimit() / 1048576.0),
                                           1.0f, 4095.0f, [](float value) {
                                               const size_t bytes = static_cast<size_t>(value) * 1048576;
                                               MemoryWatchdog::heap::setDefaultLimits(0, bytes);
                                               refreshInfo();
                                           });

        addSpacer(container, 3.0f);
        g_modsText = addLine(container, 9.0f);
        logger.info("ui: controls created");
    }

    refreshInfo();
    logger.info("ui: DidActivate done");
}
