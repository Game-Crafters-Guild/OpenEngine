#pragma once

#include "Types/Types.h"

namespace GameEngine::Settings
{

/// The display values a player can change. Presets never change them.
struct PlayerDisplaySettings
{
    /// The game window's size in screen coordinates. Applied only to a window in windowed mode.
    uint32 WindowWidth = 1920;
    uint32 WindowHeight = 1080;

    bool operator==(const PlayerDisplaySettings&) const = default;
};

} // namespace GameEngine::Settings
