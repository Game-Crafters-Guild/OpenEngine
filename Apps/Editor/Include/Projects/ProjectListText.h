#pragma once

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace GameEngine::Editor
{

/// A project of the project picker's list: the title of its card, and its folder as the card shows it.
struct ListedProject
{
    std::string Title;
    std::string Folder;
};

/// The title of the card of the project in `projectRoot`: the name in its settings, else the name of its folder. Reads
/// the file without SettingsStore, which would ask the user to repair the file of a project that is not open.
std::string ReadProjectTitle(const std::filesystem::path& projectRoot);

/// The second line of the card of `projects[index]`: `facts` ("edited 5 minutes ago"), after the project's folder when
/// another project of the list has the same title.
std::string ProjectCardMeta(std::span<const ListedProject> projects, std::size_t index, std::string_view facts);

/// The context menu path of the item that deletes the project in `project`. The item that deletes names the folder.
std::string DeleteProjectItemPath(const std::filesystem::path& project);

} // namespace GameEngine::Editor
