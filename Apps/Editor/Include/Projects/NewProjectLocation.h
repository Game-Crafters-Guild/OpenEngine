#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace GameEngine::Editor
{

// Editor preferences key: the parent folder the last project was created or imported in. Distinct from
// lastProjectPath, which is the opened project's own folder.
inline constexpr const char* kNewProjectLocationPrefKey = "newProjectLocation";

// The folder the project picker's Location field opens at: the parent folder of the last project
// created or imported, while that folder exists; `fallback` otherwise.
std::filesystem::path LoadNewProjectLocation(const std::filesystem::path& fallback);

// Remembers `parent` as the folder the next new project starts in.
void SaveNewProjectLocation(const std::filesystem::path& parent);

// The folder in `parent` of a new project with the typed name `name`, which keeps every letter. Empty when a folder
// cannot have the name; `problem` then says why (DescribeAssetNameProblem).
std::filesystem::path NewProjectFolder(const std::filesystem::path& parent, const std::string& name,
                                       std::string& problem);

// The name of a project from an archive or a repository with the name `source`. Nobody can type another name there, so
// '_' stands for what a folder name cannot have, and a name with nothing left becomes "Untitled Project".
std::string ImportedProjectName(std::string_view source);

} // namespace GameEngine::Editor
