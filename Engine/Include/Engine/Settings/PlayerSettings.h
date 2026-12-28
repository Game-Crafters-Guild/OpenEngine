#pragma once

#include "Engine/Settings/PlayerDisplaySettings.h"
#include "Engine/Settings/PlayerQualitySettings.h"
#include "Engine/Settings/PlayerSettingRow.h"
#include "Engine/Settings/PlayerSettingsPreset.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::Settings
{

struct PlayerSettingsHost;
struct PlayerSettingsTargets;

/// The player's quality and display settings: one object a game's settings screen reads, changes
/// and applies. EngineCore owns it (EngineCore::GetPlayerSettings). Main thread only.
class PlayerSettings
{
public:
    PlayerSettings();
    PlayerSettings(const PlayerSettings&) = delete;
    PlayerSettings& operator=(const PlayerSettings&) = delete;

    /// Every setting's key, label, description, unit, and choices or range.
    static std::span<const PlayerSettingRow> GetRows();

    /// The quality values as last set (not necessarily applied).
    const PlayerQualitySettings& GetQuality() const { return m_Quality; }
    /// The values set and not yet applied, else the last applied values with the game window's size now.
    PlayerDisplaySettings GetDisplay() const;

    /// Store new values, each clamped and snapped by its row, MSAA samples to the device. A value
    /// that names no choice keeps the current value and logs a warning. Nothing reaches the engine
    /// before Apply.
    void SetQuality(const PlayerQualitySettings& quality);
    void SetDisplay(const PlayerDisplaySettings& display);

    /// Send the values to the engine. Only the steps whose values changed run, and the display values
    /// reach the window only when SetDisplay or ResetToDefaults gave some since the last Apply.
    void Apply();

    /// Quality values become the default preset's table and display values the shipped values.
    void ResetToDefaults();
    /// Quality values become the preset's table, and the preset becomes the chosen preset. Returns
    /// false and changes nothing for an index outside the list.
    bool ChoosePreset(std::size_t index);
    /// The preset last chosen. ResetToDefaults and SetPresets choose the default preset.
    std::size_t GetChosenPresetIndex() const { return m_ChosenPresetIndex; }
    /// True when the row is in effect and its value differs from the chosen preset's table.
    bool IsOverridden(const PlayerSettingRow& row) const;

    /// The reference is valid until the presets change.
    const std::vector<PlayerSettingsPreset>& GetPresets() const { return m_Presets; }
    std::size_t GetDefaultPresetIndex() const { return m_DefaultPresetIndex; }
    /// Replace the presets; each table is clamped as SetQuality does. Returns false and changes
    /// nothing for an empty list, a default index outside it, or a value that names no choice.
    bool SetPresets(std::vector<PlayerSettingsPreset> presets, std::size_t defaultIndex);

private:
    // RuntimeHost and the editor give the shipped values and the targets through PlayerSettingsHost.
    friend struct PlayerSettingsHost;

    PlayerSettingsTargets CollectTargets() const;

    PlayerQualitySettings m_Quality;
    // The quality values the targets have now: the shipped values, then the values of each Apply.
    PlayerQualitySettings m_AppliedQuality;
    // The display values of the last apply. A window target's own size wins over them.
    PlayerDisplaySettings m_Display;
    // Display values set since the last apply, which Apply gives to the window and the loop.
    std::optional<PlayerDisplaySettings> m_WantedDisplay;
    PlayerQualitySettings m_ShippedQuality;
    PlayerDisplaySettings m_ShippedDisplay;
    uint32 m_MaxMsaaSamples = 8u;
    std::vector<PlayerSettingsPreset> m_Presets;
    std::size_t m_DefaultPresetIndex = 0;
    std::size_t m_ChosenPresetIndex = 0;
    // Fills the targets at each use; a reference keeps PlayerSettingsTargets out of this header.
    std::function<void(PlayerSettingsTargets&)> m_CollectTargets;
};

} // namespace GameEngine::Settings
