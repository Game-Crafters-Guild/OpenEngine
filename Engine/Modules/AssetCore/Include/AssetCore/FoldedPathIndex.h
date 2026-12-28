#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>

namespace GameEngine::AssetPaths
{

// Map every file under `root` from its ASCII-folded relative path to its real
// on-disk path.
//
// A package manifest is a git-committed artifact whose record paths can be in
// lower case, while the files it names keep the author's case. On a
// case-sensitive filesystem such a path names nothing on disk. This index maps
// the folded spelling back to the real one.
//
// Keys are the relative path in generic form, ASCII-lowercased. Two files
// differing only in case collide; the first one the directory walk reaches
// wins, which matches the manifest's own one-record-per-folded-path shape. An
// unreadable root yields an empty index.
std::unordered_map<std::string, std::filesystem::path> BuildFoldedPathIndex(
    const std::filesystem::path& root);

} // namespace GameEngine::AssetPaths
