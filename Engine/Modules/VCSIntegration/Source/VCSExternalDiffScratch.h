#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string_view>

namespace GameEngine::VCS
{

/// Default per-user cache directory for external diff scratch files, or empty when the user cache folder
/// cannot be resolved.
std::filesystem::path DefaultExternalDiffScratchDirectory();

/// Removes diff scratch files in `scratchDirectory` whose owning process has exited.
/// Skips directories, symlinks, non-matching names, and files owned by live processes or this process.
std::size_t SweepOrphanedExternalDiffFiles(const std::filesystem::path& scratchDirectory);

/// Writes `originalContent` as raw bytes to a new private scratch file in `scratchDirectory`
/// (or DefaultExternalDiffScratchDirectory() when empty) without following symlinks or overwriting
/// existing entries. Returns nullopt on error.
std::optional<std::filesystem::path> WriteExternalDiffOriginal(
    const std::filesystem::path& workingFile,
    std::string_view originalContent,
    const std::filesystem::path& scratchDirectory = std::filesystem::path());

/// Writes `originalContent` to a new private scratch file in `scratchDirectory` and starts
/// `externalDiffTool` with (scratch file, workingFile). Removes the file when the write or start fails.
bool OpenExternalDiff(const std::filesystem::path& externalDiffTool,
                      const std::filesystem::path& workingFile,
                      std::string_view originalContent,
                      const std::filesystem::path& scratchDirectory);

} // namespace GameEngine::VCS
