#pragma once

#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine::Editor
{

/// A part of the user settings that an export writes and an import takes or leaves.
struct UserSettingsGroup
{
    const char* Label;
    std::string_view Store; // the object of the file that has the settings
    std::vector<std::string_view> Keys;
    bool HasWholeKeys = false; // else Keys has the starts of keys
};

/// The content of an exported settings file: the settings of the groups, from the preferences of the editor and, when
/// `workspaceRoot` is not empty, from those of the user in that project. A setting that no group names is not in it.
nlohmann::json MakeUserSettingsDocument(const std::filesystem::path& workspaceRoot);

/// The groups that `document`, the content of a settings file, has a setting of.
std::vector<const UserSettingsGroup*> FindUserSettingsGroups(const nlohmann::json& document);

/// Saves the settings of `groups` from `document` where MakeUserSettingsDocument reads them. Those of the project need
/// a `workspaceRoot`.
void ImportUserSettings(const nlohmann::json& document, std::span<const UserSettingsGroup* const> groups,
                        const std::filesystem::path& workspaceRoot);

} // namespace GameEngine::Editor
