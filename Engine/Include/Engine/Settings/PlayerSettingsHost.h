#pragma once

#include "Engine/Rendering/AntiAliasing.h"
#include "Engine/Settings/PlayerDisplaySettings.h"
#include "Engine/Settings/PlayerQualitySettings.h"

#include <functional>
#include <vector>

namespace GameEngine::Rendering
{
struct AntiAliasingProjectSettings;
}

namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::Settings
{

class PlayerSettings;

/// What PlayerSettings::Apply changes, as the host gives it at each apply.
struct PlayerSettingsTargets
{
    std::vector<Engine::Renderer::RenderServices*> Renderers;
    /// The game window's size in screen coordinates. Both are empty when the host has no window
    /// the player sizes: the editor, or a game in a fullscreen mode.
    std::function<void(int& width, int& height)> GetWindowSize;
    std::function<void(int width, int height)> SetWindowSize;
    /// The presentation of the game's window and the pace of its loop. Empty in the editor, whose
    /// window and loop are not the game's.
    std::function<void(bool enabled)> SetVerticalSync;
    std::function<void(uint32 framesPerSecond)> SetFrameRateLimit;
};

/// The calls that only a host makes on PlayerSettings: RuntimeHost and the editor give the shipped
/// values and the targets, and the editor restores the shipped values when Play stops. A game
/// uses PlayerSettings.h only.
struct PlayerSettingsHost
{
    /// The quality values a game ships: its authored anti-aliasing and render scale, and the LOD
    /// budget in force. An unchosen anti-aliasing mode takes this device's default mode, and the
    /// MSAA count is capped to the device, as ApplyAntiAliasingTo and SetDefaultMSAASampleCount do.
    static PlayerQualitySettings QualityFromProjectSettings(
        const Rendering::AntiAliasingProjectSettings& renderQuality, float lodErrorBudgetPx,
        Engine::Renderer::AntiAliasingDeviceCaps caps);

    /// The values the game ships, which the host has already applied to its targets. The current
    /// values become these, and the engine presets are built from them.
    static void SetShippedValues(PlayerSettings& settings, const PlayerQualitySettings& quality,
                                 const PlayerDisplaySettings& display,
                                 Engine::Renderer::AntiAliasingDeviceCaps caps);
    /// The values, display values and engine presets go back to the last shipped values, which
    /// undoes every change a game made. Call Apply to send them to the targets.
    static void RestoreShippedValues(PlayerSettings& settings);
    /// Called at each Apply, so a target that closed is never changed. Empty clears the targets.
    static void SetTargets(PlayerSettings& settings, std::function<PlayerSettingsTargets()> provider);
};

} // namespace GameEngine::Settings
