#include "Terrain/ChangedTerrainFile.h"

#include "AssetCore/PathNormalization.h"
#include "Assets/AssetPathKey.h"
#include "Core/Engine.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <utility>

namespace GameEngine::Editor
{
namespace
{

constexpr std::size_t kNamedFileLimit = 4;

std::string DescribeFile(const ChangedTerrainFile& file)
{
    std::string relative;
    const bool isInProject = AssetPaths::TryMakeCanonicalRelativePath(EngineCore::GetInstance().GetWorkspaceRoot(),
                                                                      file.Path, relative);
    return std::format("\"{}\" ({})", file.Owner, isInProject ? relative : PathToUtf8(file.Path));
}

} // namespace

void AddChangedTerrainFile(std::vector<ChangedTerrainFile>& files, ChangedTerrainFile file)
{
    const auto known = std::ranges::find(files, file.Path, &ChangedTerrainFile::Path);
    if (known == files.end())
        files.push_back(std::move(file));
    else
        known->StaysAtSaveAs = known->StaysAtSaveAs && file.StaysAtSaveAs;
}

std::string DescribeChangedTerrainFiles(std::span<const ChangedTerrainFile> files)
{
    std::vector<std::string> named;
    for (const ChangedTerrainFile& file : files.first(std::min(files.size(), kNamedFileLimit)))
        named.push_back(DescribeFile(file));
    return ListFileNames(named, files.size());
}

} // namespace GameEngine::Editor
