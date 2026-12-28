#include "Projects/ProjectListText.h"

#include "Engine/Build/GameConfig.h"
#include "FileSystem/SharedFileRead.h"
#include "Serialization/JsonRead.h"
#include "Types/PathUtils.h"

#include <nlohmann/json.hpp>

#include <algorithm>

namespace GameEngine::Editor
{

std::string ReadProjectTitle(const std::filesystem::path& projectRoot)
{
    String text;
    nlohmann::json settings;
    std::string error;
    if (ReadFileTextShared(ProjectSettingsFilePath(projectRoot), text) &&
        Serialization::ParseJson(text, settings, error, Serialization::JsonComments::Ignored) && settings.is_object())
    {
        const auto name = settings.find("project.displayName");
        if (name != settings.end() && name->is_string() && !name->get_ref<const std::string&>().empty())
            return name->get<std::string>();
    }
    return PathToUtf8(projectRoot.filename().empty() ? projectRoot : projectRoot.filename());
}

std::string ProjectCardMeta(std::span<const ListedProject> projects, std::size_t index, std::string_view facts)
{
    const ListedProject& project = projects[index];
    const auto sameTitle =
        std::ranges::count_if(projects, [&](const ListedProject& other) { return other.Title == project.Title; });
    return sameTitle > 1 ? project.Folder + " · " + std::string(facts) : std::string(facts);
}

std::string DeleteProjectItemPath(const std::filesystem::path& project)
{
    return "Delete project/Delete '" + PathToUtf8(project.filename()) + "'";
}

} // namespace GameEngine::Editor
