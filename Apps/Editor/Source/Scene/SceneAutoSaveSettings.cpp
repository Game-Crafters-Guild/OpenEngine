#include "Scene/SceneAutoSaveSettings.h"

#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/SettingsStore.h"

#include <algorithm>
#include <string>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr const char* kSceneAutoSaveEnabledPrefKey = "editor.autoSaveEnabled";
constexpr const char* kSceneAutoSaveIntervalPrefKey = "editor.autoSaveIntervalSeconds";
constexpr double kSceneAutoSaveIntervalMinSeconds = 30.0;
constexpr double kSceneAutoSaveIntervalMaxSeconds = 300.0;
constexpr double kSceneAutoSaveIntervalDefaultSeconds = 120.0;

float StoredAutoSaveIntervalSeconds()
{
    return ReadSceneAutoSavePreferences().IntervalSeconds;
}
} // namespace

SceneAutoSavePreferences ReadSceneAutoSavePreferences()
{
    SettingsStore prefs = OpenEditorPreferences();
    std::string error;
    (void)prefs.Load(&error);
    SceneAutoSavePreferences result;
    prefs.TryGetBool(kSceneAutoSaveEnabledPrefKey, result.Enabled);
    double seconds = kSceneAutoSaveIntervalDefaultSeconds;
    prefs.TryGetDouble(kSceneAutoSaveIntervalPrefKey, seconds);
    result.IntervalSeconds = ClampSceneAutoSaveIntervalSeconds(seconds);
    return result;
}

float ClampSceneAutoSaveIntervalSeconds(double seconds)
{
    return static_cast<float>(std::clamp(seconds, kSceneAutoSaveIntervalMinSeconds, kSceneAutoSaveIntervalMaxSeconds));
}

void RegisterSceneAutoSaveSettingsCategory(std::function<void(bool)> onEnabledChanged,
                                           std::function<void(float)> onIntervalChanged)
{
    SettingsCategoryDescriptor scene;
    scene.CategoryId = "sceneAutoSave";
    scene.Title = "Scene";
    scene.Group = SettingsCategoryGroup::ProjectSettings;
    scene.TreeRowClass = "scene-row";
    scene.SearchKeywords = "autosave auto save backup scene interval seconds";
    scene.Description =
        "While editing, saves a backup copy in the project's .Editor/Backups folder, one folder for each scene "
        "(between 30 seconds and 5 minutes). Requires the scene to be saved to disk at least "
        "once. Disabled during Play Mode.";

    SettingsFieldDescriptor enabled;
    enabled.Label = "Autosave Backup Copy";
    enabled.Tooltip = "While a saved scene has unsaved changes, writes a backup of it in the project's "
                      ".Editor/Backups folder at each interval in which something changed, and at least every ten "
                      "minutes. After a crash, the next open offers to restore it.";
    enabled.SectionHeader = "Autosave";
    enabled.PrefKey = kSceneAutoSaveEnabledPrefKey;
    SettingsFieldDescriptor::ToggleField toggle;
    toggle.DefaultValue = true;
    toggle.Set = std::move(onEnabledChanged);
    enabled.Control = std::move(toggle);
    scene.Fields.push_back(std::move(enabled));

    SettingsFieldDescriptor interval;
    interval.Label = "Interval (seconds)";
    interval.Tooltip = "How often autosave looks for changes and writes the backup.";
    interval.PrefKey = kSceneAutoSaveIntervalPrefKey;
    SettingsFieldDescriptor::SliderField slider;
    slider.DefaultValue = static_cast<float>(kSceneAutoSaveIntervalDefaultSeconds);
    slider.MinValue = static_cast<float>(kSceneAutoSaveIntervalMinSeconds);
    slider.MaxValue = static_cast<float>(kSceneAutoSaveIntervalMaxSeconds);
    slider.Step = 1.0f;
    slider.Get = StoredAutoSaveIntervalSeconds;
    slider.Set = std::move(onIntervalChanged);
    interval.Control = std::move(slider);
    scene.Fields.push_back(std::move(interval));

    EditorSettingsRegistry::Get().RegisterCategory(std::move(scene));
}

} // namespace GameEngine::Editor
