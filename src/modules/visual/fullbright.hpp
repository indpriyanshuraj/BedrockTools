#pragma once

#include "../Module.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>

namespace bedrocktools::sdk { class Player; }

class FullbrightModule : public Module {
public:
    FullbrightModule();

    void onInit() override;
    void onEnable() override;
    void onDisable() override;
    void onMenuRegistered() override;
    void loadConfig(const nlohmann::json& j) override;
    void saveConfig(nlohmann::json& j) override;

    // Light scale 0..15. At MaxStrength the stock stub is written back byte for
    // byte, so the default behaves as it did before there was any configuration.
    static constexpr float MaxStrength = 15.0f;
    static constexpr int MaxRampSeconds = 50;

private:
    bool daylightApplies(int dimensionId) const;
    float brightnessFor(int dimensionId) const;
    float effectiveStrength() const;
    void applyStrength(float strength);
    void restore();
    void updateOverlayButton();
    void syncModuleState();
    void refreshClockState(bedrocktools::sdk::Player* player);

    bool    m_patched = false;
    // Mirror of the module's switch, checked under m_patchMutex so a concurrent
    // onDisable cannot be overtaken by an in-flight apply.
    std::atomic<bool> m_active{false};
    std::atomic<bool> m_overlayToggle{false};
    std::atomic<bool> m_buttonRegistered{false};

    // Written by loadConfig on the UI thread and read by the tick callback on the game
    // thread, so these are atomics rather than plain fields.
    std::atomic<bool>  m_autoTime{false};
    std::atomic<float> m_brightOverworld{MaxStrength};
    std::atomic<float> m_brightNether{MaxStrength};
    std::atomic<float> m_brightEnd{MaxStrength};
    std::atomic<float> m_brightCustom{MaxStrength};
    std::atomic<int>   m_currentDimension{0};
    std::atomic<float> m_nightStrength{MaxStrength};
    std::atomic<int>   m_rampSeconds{MaxRampSeconds};
    std::atomic<bool>  m_dimOverworld{true};
    std::atomic<bool>  m_dimNether{false};
    std::atomic<bool>  m_dimEnd{false};
    std::atomic<bool>  m_dimCustom{true};

    void*   m_patchTarget = nullptr;
    std::uint32_t m_currentWord = 0;
    std::uint8_t  m_originalBytes[12] = {};

    std::atomic<int> m_dayTicks{-1};
    std::atomic<bool> m_daylightApplies{true};
    bool m_initialised = false;
    std::mutex m_patchMutex;
};
