#pragma once

#include "FileSystem/FileFacts.h"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

/// A terrain data file that a save writes or deletes, although another program wrote it after the editor last read or
/// wrote it. The save replaces what that program wrote.
struct ChangedTerrainFile
{
    std::filesystem::path Path;
    std::string Owner;         ///< the name of the terrain modifier or the planet whose changes the save writes
    bool StaysAtSaveAs = true; ///< a Save As to a new path writes these changes into a new file
    FileSystem::FileFacts Facts; ///< of the file on the disk now

    bool operator==(const ChangedTerrainFile& other) const = default;
};

/// Adds `file` to `files`. Of two entries with one path, the first one stays.
void AddChangedTerrainFile(std::vector<ChangedTerrainFile>& files, ChangedTerrainFile file);

/// The owners and the paths of `files` for a sentence, as "Hill" (Levels/House_Zones/a.tzone). A long list ends with
/// the count of the others.
std::string DescribeChangedTerrainFiles(std::span<const ChangedTerrainFile> files);

} // namespace GameEngine::Editor
