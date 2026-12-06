#pragma once

#include <functional>

namespace GameEngine::Editor
{

// The scene autosave settings as the editor preferences hold them.
struct SceneAutoSavePreferences
{
    bool Enabled = true;
    float IntervalSeconds = 120.0f; // clamped to the range of the Scene settings page
};

/// Reads the scene autosave settings from the editor preferences, the interval clamped to its range.
SceneAutoSavePreferences ReadSceneAutoSavePreferences();

/// Clamps an autosave interval to the range of the Scene settings page, in seconds.
float ClampSceneAutoSaveIntervalSeconds(double seconds);

/// Registers the Scene settings category (Project Settings > Scene): the autosave switch and its interval.
/// The page stores each change in the editor preferences and gives it to `onEnabledChanged` or
/// `onIntervalChanged`, also once with the stored value when the page opens, and the interval also while its
/// handle is dragged. Main thread, editor startup, once.
void RegisterSceneAutoSaveSettingsCategory(std::function<void(bool)> onEnabledChanged,
                                           std::function<void(float)> onIntervalChanged);

} // namespace GameEngine::Editor
