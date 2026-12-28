#include "Projects/NewProjectLocation.h"

#include "Assets/AssetRename.h"
#include "Core/ApplicationPaths.h"
#include "Editor/Settings/SettingsStore.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace GameEngine::Editor
{

std::filesystem::path LoadNewProjectLocation(const std::filesystem::path& fallback)
{
    SettingsStore prefs = OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);
    std::string location;
    if (!prefs.TryGetString(kNewProjectLocationPrefKey, location) || location.empty())
        return fallback;
    const std::optional<std::filesystem::path> folder = PathFromUtf8IfValid(location);
    if (!folder)
        return fallback;
    std::error_code ec;
    return std::filesystem::is_directory(*folder, ec) ? *folder : fallback;
}

void SaveNewProjectLocation(const std::filesystem::path& parent)
{
    SettingsStore prefs = OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);
    prefs.SetString(kNewProjectLocationPrefKey, PathToUtf8(parent));
    if (!prefs.Save(&err))
        Logger::Log::Warning("Project picker: could not remember the new project location: {}", err);
}

std::filesystem::path NewProjectFolder(const std::filesystem::path& parent, const std::string& name,
                                       std::string& problem)
{
    problem = DescribeAssetNameProblem(name, {});
    return problem.empty() ? (parent / PathFromUtf8(name)).lexically_normal() : std::filesystem::path();
}

std::string ImportedProjectName(std::string_view source)
{
    // A dot at the start makes a hidden folder, and the name rule refuses it too.
    const std::size_t start = source.find_first_not_of(". ");
    return start == std::string_view::npos ? "Untitled Project"
                                           : ApplicationPaths::SanitizeForFolderName(source.substr(start));
}

} // namespace GameEngine::Editor
