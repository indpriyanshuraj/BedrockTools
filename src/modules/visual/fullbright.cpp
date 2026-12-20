#include "fullbright.hpp"
#include "core/Runtime.hpp"
#include <bedrocktools/events/EventBus.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/Memory.hpp>
#include <bedrocktools/sdk/world/Actor.hpp>
#include <bedrocktools/sdk/world/BlockSource.hpp>
#include <bedrocktools/sdk/world/Dimension.hpp>
#include <pl/Logger.hpp>
#include <pl/ModMenu.hpp>
#include <pl/ModMenuConfig.hpp>
#include <algorithm>
#include <bit>
#include <cstring>
#include <string_view>

namespace {

constexpr std::size_t PatchSize = 12;
constexpr std::size_t WordSize = sizeof(std::uint32_t);

// Only the first instruction carries the value; the other two are constant.
constexpr std::uint32_t ConvertAndReturn[2] = {0x1E270000u, 0xD65F03C0u};

// movz carries 16 bits shifted by 16, so the low half of the mantissa is dropped.
constexpr std::uint32_t encodeLightWord(float light) {
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(light) & 0xFFFF0000u;
    return 0x52A00000u | ((bits >> 16) << 5);
}

// 0x52A88F40 is what the module shipped with, i.e. 1000.0f. Keeping it as the top
// of the range means max strength writes the same bytes as before.
constexpr float StockLight = 1000.0f;
constexpr std::uint32_t StockLightWord = encodeLightWord(StockLight);
static_assert(StockLightWord == 0x52A88F40u, "strength encoding drifted from the shipped stub");

// Cubic so the slider ends exactly on the stock word: 2..15 maps to ~2..1000 with
// no jump at the top, and a low enough floor for the fade to be visible.
constexpr float lightForStrength(float strength) {
    const float t = std::clamp(strength, 0.0f, FullbrightModule::MaxStrength) / FullbrightModule::MaxStrength;
    return StockLight * t * t * t;
}

// The getter is replaced, not added to, so a low constant is darker than vanilla.
// Below this the module leaves the game alone.
constexpr float MinApplyStrength = 2.0f;

// Below this the ramp has no range left, so the slider does not offer it.
constexpr float MinNightStrength = 3.0f;

// Only the Nether and the End lack a day cycle. Custom dimensions run a clock, so
// this stays an exclusion list and needs no knowledge of them.
constexpr int OverworldDimensionId = 0;
constexpr int NetherDimensionId = 1;
constexpr int EndDimensionId = 2;

constexpr int TicksPerDay = 24000;
constexpr int TicksPerSecond = 20;



// The sky is still bright at 12000 (sunset) and from 23000 (sunrise), so the fade
// runs inside the dark window and never replaces a bright sky.
constexpr int NightStart = 13000;
constexpr int NightEnd = 23000;
constexpr int MaxRampTicks = (NightEnd - NightStart) / 2;

using TimeFn = int (*)(void* level);
std::atomic<TimeFn> g_getTime{nullptr};

// 0.0 during the day, 1.0 at deep night, linear across the fade at both edges.
float nightFactor(int dayTicks, int rampTicks) {
    if (dayTicks < 0) return 0.0f;
    int ticks = dayTicks % TicksPerDay;
    if (ticks < 0) ticks += TicksPerDay;
    if (ticks <= NightStart || ticks >= NightEnd) return 0.0f;
    const int ramp = std::clamp(rampTicks, 0, MaxRampTicks);
    if (ramp <= 0) return 1.0f;
    if (ticks < NightStart + ramp) return static_cast<float>(ticks - NightStart) / static_cast<float>(ramp);
    if (ticks > NightEnd - ramp) return static_cast<float>(NightEnd - ticks) / static_cast<float>(ramp);
    return 1.0f;
}

// A hand-edited config must not throw out of loadConfig; the launcher calls it unguarded.
float readNumber(const nlohmann::json& j, const char* key, float fallback) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return fallback;
    const float value = it->get<float>();
    // NaN survives std::clamp, and would end up encoded into the patch.
    return std::isfinite(value) ? value : fallback;
}

bool readFlag(const nlohmann::json& j, const char* key, bool fallback) {
    const auto it = j.find(key);
    return it != j.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

constexpr const char* ButtonId = "bedrocktools.DynamicBrightness.Button";

// Full-bleed: no frame, rays run to the edge of the viewBox.
const char* fullbrightOffSvg = R"svg(<svg viewBox="0 0 64 64" xmlns="http://www.w3.org/2000/svg">
    <g fill="#8B8B8B">
        <rect x="29" y="1" width="6" height="11"/>
        <rect x="29" y="52" width="6" height="11"/>
        <rect x="1" y="29" width="11" height="6"/>
        <rect x="52" y="29" width="11" height="6"/>
        <rect x="29" y="1" width="6" height="11" transform="rotate(45 32 32)"/>
        <rect x="29" y="1" width="6" height="11" transform="rotate(135 32 32)"/>
        <rect x="29" y="1" width="6" height="11" transform="rotate(225 32 32)"/>
        <rect x="29" y="1" width="6" height="11" transform="rotate(315 32 32)"/>
    </g>
    <circle cx="32" cy="32" r="14" fill="#8B8B8B" stroke="#373737" stroke-width="2"/>
    <path fill="#373737" d="M27,24 H37 V27 H30 V31 H35 V34 H30 V40 H27 Z"/>
</svg>)svg";

const char* fullbrightOnSvg = R"svg(<svg viewBox="0 0 64 64" xmlns="http://www.w3.org/2000/svg">
    <g fill="#FFD75E">
        <rect x="29" y="1" width="6" height="11"/>
        <rect x="29" y="52" width="6" height="11"/>
        <rect x="1" y="29" width="11" height="6"/>
        <rect x="52" y="29" width="11" height="6"/>
        <rect x="29" y="1" width="6" height="11" transform="rotate(45 32 32)"/>
        <rect x="29" y="1" width="6" height="11" transform="rotate(135 32 32)"/>
        <rect x="29" y="1" width="6" height="11" transform="rotate(225 32 32)"/>
        <rect x="29" y="1" width="6" height="11" transform="rotate(315 32 32)"/>
    </g>
    <circle cx="32" cy="32" r="14" fill="#FFD75E" stroke="#373737" stroke-width="2"/>
    <path fill="#373737" d="M27,24 H37 V27 H30 V31 H35 V34 H30 V40 H27 Z"/>
</svg>)svg";

}

FullbrightModule::FullbrightModule()
    : Module("Dynamic Brightness", "Adjusts world brightness with optional time-based control.") {}

void FullbrightModule::onInit() {
    updateOverlayButton();
    if (m_initialised) return;
    m_initialised = true;

    const std::uintptr_t addr = bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::Fullbright);
    if (addr == 0) {
        pl::log::Logger::getOrCreate("BedrockTools").error(
            "Fullbright: signature not resolved, module stays inactive");
        return;
    }
    {
        std::lock_guard lock(m_patchMutex);
        m_patchTarget = reinterpret_cast<void*>(addr);
        std::memcpy(m_originalBytes, m_patchTarget, PatchSize);
    }

    // The clock is only needed for adaptive mode, so a missing one must not stop the
    // subscription: the tick is also what tracks the player's dimension.
    g_getTime.store(reinterpret_cast<TimeFn>(bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::Time)));
    if (!g_getTime.load()) {
        pl::log::Logger::getOrCreate("BedrockTools").error(
            "Fullbright: time signature not resolved, adaptive mode unavailable");
    }

    bedrocktools::events::bus().subscribe<bedrocktools::events::LocalPlayerTickEvent>(
        [this](auto& event) {
            // Refreshed every tick, not only in adaptive mode: the per-dimension
            // brightness needs the current dimension even when the clock is ignored.
            refreshClockState(event.player);
            if (!m_active.load(std::memory_order_relaxed)) return;
            applyStrength(effectiveStrength());
        });
}

void FullbrightModule::onEnable() {
    m_active.store(true, std::memory_order_relaxed);
    applyStrength(effectiveStrength());
    syncModuleState();
}

void FullbrightModule::refreshClockState(bedrocktools::sdk::Player* player) {
    auto* level = player ? player->level() : nullptr;
    if (!level) {
        // Outside a world the dimension is unknown, so stop using the last one.
        m_currentDimension.store(-1, std::memory_order_relaxed);
        m_dayTicks.store(-1, std::memory_order_relaxed);
        return;
    }
    // The dimension is tracked even without a clock, so the per-dimension brightness
    // still follows the player when the time signature is missing.
    auto* dimension = player->dimension();
    auto* source = dimension ? dimension->blockSource() : nullptr;
    // -1: id unreadable, falls through to the "custom" setting.
    const int dimensionId = source ? source->dimensionId() : -1;
    m_currentDimension.store(dimensionId, std::memory_order_relaxed);
    const bool daylight = daylightApplies(dimensionId);
    m_daylightApplies.store(daylight, std::memory_order_relaxed);

    const auto getTime = g_getTime.load();
    if (!getTime || !m_autoTime.load(std::memory_order_relaxed)) {
        m_dayTicks.store(-1, std::memory_order_relaxed);
        return;
    }
    if (daylight) m_dayTicks.store(getTime(level), std::memory_order_relaxed);
}

void FullbrightModule::onDisable() {
    m_active.store(false, std::memory_order_relaxed);
    restore();
    syncModuleState();
}

void FullbrightModule::syncModuleState() {
    // Skip when only the keybind changed: the call echoes into onToggle, which would
    // clear masterEnabled and strand the keybind.
    if (enabled == masterEnabled) pl::modmenu::setModuleEnabled(moduleId, enabled);
}

bool FullbrightModule::daylightApplies(int dimensionId) const {
    if (dimensionId == OverworldDimensionId) return m_dimOverworld.load(std::memory_order_relaxed);
    if (dimensionId == NetherDimensionId) return m_dimNether.load(std::memory_order_relaxed);
    if (dimensionId == EndDimensionId) return m_dimEnd.load(std::memory_order_relaxed);
    return m_dimCustom.load(std::memory_order_relaxed);
}

float FullbrightModule::brightnessFor(int dimensionId) const {
    if (dimensionId == OverworldDimensionId) return m_brightOverworld.load(std::memory_order_relaxed);
    if (dimensionId == NetherDimensionId) return m_brightNether.load(std::memory_order_relaxed);
    if (dimensionId == EndDimensionId) return m_brightEnd.load(std::memory_order_relaxed);
    return m_brightCustom.load(std::memory_order_relaxed);
}

float FullbrightModule::effectiveStrength() const {
    const float fallback = brightnessFor(m_currentDimension.load(std::memory_order_relaxed));
    // Without a clock there is nothing to follow, so this dimension's brightness applies.
    if (!m_autoTime.load(std::memory_order_relaxed) || !g_getTime.load()) return fallback;
    // No day cycle here: use this dimension's brightness rather than going inactive.
    if (!m_daylightApplies.load(std::memory_order_relaxed)) return fallback;

    const int rampTicks = std::clamp(m_rampSeconds.load(std::memory_order_relaxed), 0, MaxRampSeconds) * TicksPerSecond;
    const float factor = nightFactor(m_dayTicks.load(std::memory_order_relaxed), rampTicks);
    if (factor <= 0.0f) return 0.0f;
    // The ramp spans floor..night strength rather than being pinned to the floor, so
    // the whole transition is a fade and never drops below what the module can write.
    const float night = m_nightStrength.load(std::memory_order_relaxed);
    const float floor = std::min(MinApplyStrength, night);
    // Quantised to the slider's 0.5 step: the encoded word is unchanged inside a step, so
    // a fade patches the code page a few dozen times instead of once per tick.
    const float ramped = floor + (night - floor) * factor;
    return static_cast<float>(static_cast<int>(ramped * 2.0f + 0.5f)) * 0.5f;
}

void FullbrightModule::applyStrength(float strength) {
    if (!m_patchTarget) return;
    std::lock_guard lock(m_patchMutex);
    // Re-checked under the lock: an onDisable on another thread may already have
    // restored the patch after the caller's own check passed.
    if (!m_active.load(std::memory_order_relaxed)) return;

    const float clamped = std::clamp(strength, 0.0f, MaxStrength);
    if (clamped < MinApplyStrength) {
        if (!m_patched) return;
        if (bedrocktools::sdk::patchMemory(m_patchTarget, m_originalBytes, PatchSize)) {
            m_patched = false;
            m_currentWord = 0;
        }
        return;
    }

    const std::uint32_t word = encodeLightWord(lightForStrength(clamped));
    if (m_patched && word == m_currentWord) return;

    if (!m_patched) {
        const std::uint32_t stub[3] = {word, ConvertAndReturn[0], ConvertAndReturn[1]};
        if (bedrocktools::sdk::patchMemory(m_patchTarget, stub, PatchSize)) {
            m_patched = true;
            m_currentWord = word;
        }
        return;
    }

    // Only the leading movz changes; one aligned store keeps the cache flush small.
    if (bedrocktools::sdk::patchMemory(m_patchTarget, &word, WordSize)) {
        m_currentWord = word;
    }
}

void FullbrightModule::restore() {
    if (!m_patchTarget) return;
    std::lock_guard lock(m_patchMutex);
    if (!m_patched) return;
    if (bedrocktools::sdk::patchMemory(m_patchTarget, m_originalBytes, PatchSize)) {
        m_patched = false;
        m_currentWord = 0;
    }
}

void FullbrightModule::updateOverlayButton() {
    // Register only: the launcher builds a module's buttons once and never rebuilds them,
    // so a runtime unregister leaves the widget on screen with no icon behind it.
    if (!m_overlayToggle.load(std::memory_order_relaxed)) return;
    if (m_buttonRegistered.exchange(true, std::memory_order_acq_rel)) return;

    // The launcher builds this button only while the module is enabled and starts it
    // inactive, so the inactive slot carries the on icon and "active" means off here.
    const bool registered = pl::modmenu::ButtonBuilder(ButtonId, "Dynamic Brightness")
            .moduleId(moduleId)
            .modId(bedrocktools::core::Runtime::get().modId())
            .behavior(pl::modmenu::ButtonBehavior::Toggle)
            .defaultVisible(true)
            .stylePreset(pl::modmenu::ButtonStylePreset::Accent)
            .styleColors(0x00000001, 0x00000001, 0x00000001)
            .sizeScale(1.0f, 1.0f)
            .svgIcon(fullbrightOnSvg)
            .activeSvgIcon(fullbrightOffSvg)
            .onEvent([this](std::string_view, pl::modmenu::ButtonEvent event, float value) {
                if (event != pl::modmenu::ButtonEvent::StateChanged) return;
                // Acts on the module's own state, not the button's value: the two can
                // start out of step, and this way every tap does something.
                if (m_active.load(std::memory_order_relaxed)) {
                    // Master first: onDisable then runs while the two still agree, so
                    // syncModuleState reaches the launcher and the config is saved.
                    setMasterEnabled(false);
                    setKeybindActive(false);
                } else {
                    setMasterEnabled(true);
                    setKeybindActive(true);
                }
            })
            .registerButton();

    if (!registered) {
        m_buttonRegistered.store(false, std::memory_order_relaxed);
        pl::log::Logger::getOrCreate("BedrockTools").error("Fullbright overlay button registration failed");
    }
}

void FullbrightModule::onMenuRegistered() {
    using namespace pl::modmenu;
    ConfigSchemaBuilder schema;
    schema.defaultCategory("brightness")
            .category("brightness", "Brightness", "How bright the world becomes")
            .category("adaptive", "Adaptive", "Follow the world clock instead of the per-dimension brightness")
            .category("interface", "Interface", "Overlay button and keybind");

    auto node = [](const char* key, const char* title, const char* category, ConfigControlTypeV2 type) {
        ConfigNodeV2 value;
        value.id = key;
        value.key = key;
        value.title = title;
        value.category = category;
        value.type = type;
        return value;
    };

    auto help = node("brightness_help", "How Brightness Works", "brightness", ConfigControlTypeV2::Info);
    help.key.clear();
    help.description = "A light level forced into the game's light getter. 15 is full brightness and matches the old behaviour; 2 is the dimmest value that is not darker than vanilla. Used whenever the clock is not followed for that dimension.";
    schema.node(std::move(help));

    const auto addBrightness = [&](const char* key, const char* title) {
        auto slider = node(key, title, "brightness", ConfigControlTypeV2::SliderFloat);
        slider.minValue = "2";
        slider.maxValue = "15";
        slider.step = "0.5";
        slider.defaultValue = "15";
        schema.node(std::move(slider));
    };
    addBrightness("m_brightOverworld", "Overworld");
    addBrightness("m_brightNether", "Nether");
    addBrightness("m_brightEnd", "The End");
    addBrightness("m_brightCustom", "Custom");

    auto adaptive = node("m_autoTime", "Adaptive Brightness", "adaptive", ConfigControlTypeV2::Toggle);
    adaptive.description = "Adjusts brightness according to the in-game clock and restores normal lighting during the day.";
    schema.node(std::move(adaptive));

    auto night = node("m_nightStrength", "Night Brightness", "adaptive", ConfigControlTypeV2::SliderFloat);
    night.minValue = "3";
    night.maxValue = "15";
    night.step = "0.5";
    night.description = "Brightness reached at deep night. The dimmest rampable value; anything lower has no range to fade across.";
    night.visibleWhen = {{"m_autoTime", ConfigConditionOpV2::Truthy, {}}};
    schema.node(std::move(night));

    auto ramp = node("m_rampSeconds", "Fade Duration", "adaptive", ConfigControlTypeV2::SliderInt);
    ramp.minValue = "0";
    ramp.maxValue = "50";
    ramp.step = "5";
    ramp.unit = " s";
    ramp.description = "How long the fade takes after sunset and before sunrise. 0 switches instantly.";
    ramp.visibleWhen = {{"m_autoTime", ConfigConditionOpV2::Truthy, {}}};
    schema.node(std::move(ramp));

    auto dimensions = node("dimensions", "Dimensions", "adaptive", ConfigControlTypeV2::ToggleGroup);
    dimensions.key.clear();
    dimensions.section = "dimensions";
    dimensions.choiceStyle = ConfigChoiceStyleV2::Chips;
    dimensions.description = "Where the clock is followed. Anywhere it is not, that dimension's own brightness applies instead.";
    dimensions.visibleWhen = {{"m_autoTime", ConfigConditionOpV2::Truthy, {}}};
    dimensions.options = {
        {"overworld", "Overworld", {}, "m_dimOverworld"},
        {"nether", "Nether", {}, "m_dimNether"},
        {"end", "The End", {}, "m_dimEnd"},
        {"custom", "Custom", {}, "m_dimCustom"},
    };
    schema.node(std::move(dimensions));

    auto overlay = node("m_overlayToggle", "Overlay Button", "interface", ConfigControlTypeV2::Toggle);
    overlay.description = "Adds a toggle button next to the other module buttons. Turning it off takes effect after restarting the game.";
    schema.node(std::move(overlay));

    schema.node(node("keybind", "Keybind", "interface", ConfigControlTypeV2::Keybind));

    pl::modmenu::setConfigSchemaJson(moduleId, schema.toJson());
    // The module is registered with the launcher by now, so the button can attach.
    updateOverlayButton();
}

void FullbrightModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    m_brightOverworld.store(std::clamp(readNumber(j, "m_brightOverworld", m_brightOverworld.load()),
                                       MinApplyStrength, MaxStrength), std::memory_order_relaxed);
    m_brightNether.store(std::clamp(readNumber(j, "m_brightNether", m_brightNether.load()),
                                    MinApplyStrength, MaxStrength), std::memory_order_relaxed);
    m_brightEnd.store(std::clamp(readNumber(j, "m_brightEnd", m_brightEnd.load()),
                                 MinApplyStrength, MaxStrength), std::memory_order_relaxed);
    m_brightCustom.store(std::clamp(readNumber(j, "m_brightCustom", m_brightCustom.load()),
                                    MinApplyStrength, MaxStrength), std::memory_order_relaxed);
    m_nightStrength.store(std::clamp(readNumber(j, "m_nightStrength", m_nightStrength.load()),
                                     MinNightStrength, MaxStrength),
                          std::memory_order_relaxed);
    m_rampSeconds.store(static_cast<int>(std::clamp(readNumber(j, "m_rampSeconds",
                                                              static_cast<float>(m_rampSeconds.load())),
                                                    0.0f, static_cast<float>(MaxRampSeconds))),
                        std::memory_order_relaxed);
    m_autoTime.store(readFlag(j, "m_autoTime", m_autoTime.load()), std::memory_order_relaxed);
    m_overlayToggle.store(readFlag(j, "m_overlayToggle", m_overlayToggle.load()), std::memory_order_relaxed);
    m_dimOverworld.store(readFlag(j, "m_dimOverworld", m_dimOverworld.load()), std::memory_order_relaxed);
    m_dimNether.store(readFlag(j, "m_dimNether", m_dimNether.load()), std::memory_order_relaxed);
    m_dimEnd.store(readFlag(j, "m_dimEnd", m_dimEnd.load()), std::memory_order_relaxed);
    m_dimCustom.store(readFlag(j, "m_dimCustom", m_dimCustom.load()), std::memory_order_relaxed);
    updateOverlayButton();
    applyStrength(effectiveStrength());
}

void FullbrightModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["m_brightOverworld"] = m_brightOverworld.load(std::memory_order_relaxed);
    j["m_brightNether"] = m_brightNether.load(std::memory_order_relaxed);
    j["m_brightEnd"] = m_brightEnd.load(std::memory_order_relaxed);
    j["m_brightCustom"] = m_brightCustom.load(std::memory_order_relaxed);
    j["m_nightStrength"] = m_nightStrength.load(std::memory_order_relaxed);
    j["m_rampSeconds"] = m_rampSeconds.load(std::memory_order_relaxed);
    j["m_autoTime"] = m_autoTime.load(std::memory_order_relaxed);
    j["m_overlayToggle"] = m_overlayToggle.load(std::memory_order_relaxed);
    j["m_dimOverworld"] = m_dimOverworld.load(std::memory_order_relaxed);
    j["m_dimNether"] = m_dimNether.load(std::memory_order_relaxed);
    j["m_dimEnd"] = m_dimEnd.load(std::memory_order_relaxed);
    j["m_dimCustom"] = m_dimCustom.load(std::memory_order_relaxed);
}
