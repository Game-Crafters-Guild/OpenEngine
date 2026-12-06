#pragma once

#include "Engine/Settings/PlayerQualitySettings.h"

#include <string>

namespace GameEngine::Settings
{

/// A named table of quality values that a player chooses in one step. Display values are never
/// part of a preset. The name is a label for the screen; the API identifies a preset by its index.
struct PlayerSettingsPreset
{
    std::string Name;
    PlayerQualitySettings Quality;

    bool operator==(const PlayerSettingsPreset&) const = default;
};

} // namespace GameEngine::Settings
