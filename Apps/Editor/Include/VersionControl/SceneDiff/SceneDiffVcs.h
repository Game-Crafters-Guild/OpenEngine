#pragma once

#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "FileSystem/FileFacts.h"
#include "VCSIntegration/VCSFileStatus.h"
#include "VersionControl/SceneDiff/SceneDiff.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace GameEngine::Editor
{

// What a loaded scene diff was made from. While all of it stays the same, the diff stays valid. A base revision that
// moves with none of it changing keeps the old diff; most commits show as a status change, such as Modified to Clean.
struct SceneDiffSource
{
    std::string ProviderTypeId;
    VCSFileStatus Status = VCSFileStatus::Clean;
    // Empty when the file cannot be read.
    std::optional<FileSystem::FileFacts> File;

    bool operator==(const SceneDiffSource&) const = default;
};

struct SceneChangesInputs
{
    EditorVcsProviderDescriptor Provider;
    std::filesystem::path ScenePath;
    // The source of the diff that the caller has, and whether that diff names a change. The load reads no content
    // when that diff is still valid.
    std::optional<SceneDiffSource> Known;
    bool KnownNamesChanges = false;
};

struct LoadedSceneChanges
{
    // The scene path in the spelling of the disk.
    std::filesystem::path FilePath;
    SceneDiffSource Source;
    // Null when the known diff is still valid, with Source as it is now, and when the load was aborted.
    std::unique_ptr<const SceneChanges> Changes;
};

// `scenePath` with the names of the disk and with its links resolved: version control compares it with the real root
// of the repository.
std::filesystem::path ResolveSceneFilePath(const std::filesystem::path& scenePath);

// Compares the scene file with its base revision in the active provider. Starts a provider process, and reads and
// parses the whole file: for a job. `abort` stops the process and ends the load at its next step.
LoadedSceneChanges LoadSceneChanges(const SceneChangesInputs& inputs, const std::atomic<bool>& abort);

} // namespace GameEngine::Editor
