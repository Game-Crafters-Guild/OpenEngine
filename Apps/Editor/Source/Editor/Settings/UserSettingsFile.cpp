#include "Editor/Settings/UserSettingsFile.h"

#include "Editor/Settings/SettingsStore.h"

#include <algorithm>
#include <array>

namespace GameEngine::Editor
{
namespace
{
// The two objects of the file: the preferences of the editor, and those of the user in the project.
constexpr std::string_view kEditorPreferencesInFile = "editorPreferences";
constexpr std::string_view kUserProjectSettingsInFile = "userProjectSettings";

// A setting travels only when a group names it. A key without a group stays on its computer: it can be a sign-in, a
// program that the editor starts, or a path.
const std::array<UserSettingsGroup, 9> kGroups{{
    {"UI Appearance", kEditorPreferencesInFile, {"ui.", "curveEditor."}},
    {"Scene View", kEditorPreferencesInFile, {"sceneView."}},
    {"Gizmo Settings", kEditorPreferencesInFile, {"gizmo."}},
    {"Node Graph", kEditorPreferencesInFile, {"nodeGraph."}},
    {"Keyboard Shortcuts", kEditorPreferencesInFile, {"shortcuts."}},
    {"Script Editor", kEditorPreferencesInFile, {"script."}},
    {"Tooltips & Text", kEditorPreferencesInFile, {"tooltip.", "text.", "graphics."}},
    {"General", kEditorPreferencesInFile, {"startup.", "editor.", "onlineAssets."}},
    {"Camera Bookmarks", kUserProjectSettingsInFile, {"cameraBookmarks", "defaultCameraBookmark"}, true},
}};

// Keys that a group names by their start and that stay too. The address of a web page can hold a key.
constexpr std::array kOfThisComputer{std::string_view{"ui.webpanel.lastUrl"}};

bool Has(const UserSettingsGroup& group, std::string_view key)
{
    return std::ranges::any_of(group.Keys, [&](std::string_view known)
                               { return group.HasWholeKeys ? key == known : key.starts_with(known); });
}

// Null for a setting that stays on its computer.
const UserSettingsGroup* GroupOf(std::string_view store, std::string_view key)
{
    if (std::ranges::find(kOfThisComputer, key) != kOfThisComputer.end())
        return nullptr;
    const auto group = std::ranges::find_if(kGroups, [&](const UserSettingsGroup& candidate)
                                            { return candidate.Store == store && Has(candidate, key); });
    return group == kGroups.end() ? nullptr : &*group;
}

bool HasSettingOf(const nlohmann::json& document, const UserSettingsGroup& group)
{
    const auto settings = document.find(group.Store);
    if (settings == document.end() || !settings->is_object())
        return false;
    for (const auto& [key, value] : settings->items())
        if (GroupOf(group.Store, key) == &group)
            return true;
    return false;
}

nlohmann::json SettingsThatTravel(std::string_view storeInFile, SettingsStore store)
{
    store.Load();
    nlohmann::json settings = nlohmann::json::object();
    for (const auto& [key, value] : store.Json().items())
        if (GroupOf(storeInFile, key))
            settings[key] = value;
    return settings;
}

void TakeSettings(const nlohmann::json& document, std::span<const UserSettingsGroup* const> groups,
                  std::string_view storeInFile, SettingsStore store)
{
    const auto settings = document.find(storeInFile);
    if (settings == document.end() || !settings->is_object())
        return;
    store.Load();
    bool taken = false;
    for (const auto& [key, value] : settings->items())
    {
        const UserSettingsGroup* group = GroupOf(storeInFile, key);
        if (!group || std::ranges::find(groups, group) == groups.end())
            continue;
        store.SetJson(key, value);
        taken = true;
    }
    if (taken)
        store.Save();
}
} // namespace

nlohmann::json MakeUserSettingsDocument(const std::filesystem::path& workspaceRoot)
{
    nlohmann::json document = {{"exportVersion", 1}};
    document[kEditorPreferencesInFile] = SettingsThatTravel(kEditorPreferencesInFile, OpenEditorPreferences());
    if (!workspaceRoot.empty())
        document[kUserProjectSettingsInFile] =
            SettingsThatTravel(kUserProjectSettingsInFile, OpenUserProjectSettings(workspaceRoot));
    return document;
}

std::vector<const UserSettingsGroup*> FindUserSettingsGroups(const nlohmann::json& document)
{
    std::vector<const UserSettingsGroup*> groups;
    for (const UserSettingsGroup& group : kGroups)
        if (HasSettingOf(document, group))
            groups.push_back(&group);
    return groups;
}

void ImportUserSettings(const nlohmann::json& document, std::span<const UserSettingsGroup* const> groups,
                        const std::filesystem::path& workspaceRoot)
{
    TakeSettings(document, groups, kEditorPreferencesInFile, OpenEditorPreferences());
    if (!workspaceRoot.empty())
        TakeSettings(document, groups, kUserProjectSettingsInFile, OpenUserProjectSettings(workspaceRoot));
}

} // namespace GameEngine::Editor
