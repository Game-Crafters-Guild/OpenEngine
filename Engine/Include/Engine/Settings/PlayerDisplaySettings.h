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
    /// Each frame waits for a refresh of the display. Off, a frame can show sooner and can tear.
    bool VerticalSync = true;
    /// The most frames per second the game draws; 0 is no limit. With VerticalSync on, the lower of
    /// this and the display's refresh rate holds. SetDisplay takes only a value that its row lists. The
    /// web has no such row and no limit.
    uint32 FrameRateLimit = 0;

    bool operator==(const PlayerDisplaySettings&) const = default;
};

} // namespace GameEngine::Settings
