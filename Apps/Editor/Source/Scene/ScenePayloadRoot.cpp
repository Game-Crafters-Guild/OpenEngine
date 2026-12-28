#include "Scene/ScenePayloadRoot.h"

#include "Assets/AssetPathKey.h"
#include "Scene/SceneBackupRecovery.h"
#include "Terrain/GroundFile.h"

#include "AssetCore/GUID.h"

#include <algorithm>

namespace GameEngine::Editor
{

ScenePayloadRoot::ScenePayloadRoot(const std::filesystem::path& savedScenePath,
                                   const std::optional<std::filesystem::path>& openScenePath,
                                   std::span<const std::filesystem::path> formerZonesFolders)
    : m_SavedScenePath(savedScenePath)
    , m_ZonesFolder(SceneZonesFolderFor(savedScenePath))
    , m_MovedFolders(formerZonesFolders.begin(), formerZonesFolders.end())
{
    if (openScenePath.has_value() && !openScenePath->empty())
        m_MovedFolders.push_back(SceneZonesFolderFor(*openScenePath));
    const std::string savedKey = AssetPathKey(m_ZonesFolder);
    std::erase_if(m_MovedFolders,
                  [&savedKey](const std::filesystem::path& folder) { return AssetPathKey(folder) == savedKey; });
}

std::filesystem::path ScenePayloadRoot::FileFor(const std::filesystem::path& currentFile,
                                                const std::filesystem::path& newFileName) const
{
    if (currentFile.empty())
        return m_ZonesFolder / newFileName;
    if (Moves(currentFile))
        return m_ZonesFolder
               / std::filesystem::path(GUID::Generate().ToString()).replace_extension(currentFile.extension());
    return currentFile;
}

bool ScenePayloadRoot::Moves(const std::filesystem::path& currentFile) const
{
    return !currentFile.empty()
        && std::ranges::any_of(m_MovedFolders, [&currentFile](const std::filesystem::path& folder)
                               { return IsUnderAssetDir(folder, currentFile); });
}

bool ScenePayloadRoot::Leaves(const std::filesystem::path& currentFile) const
{
    return std::ranges::find(m_FilesToLeave, currentFile) != m_FilesToLeave.end();
}

bool ScenePayloadRoot::IsInZonesFolder(const std::filesystem::path& currentFile) const
{
    return !currentFile.empty() && IsUnderAssetDir(m_ZonesFolder, currentFile);
}

bool ScenePayloadRoot::BelongsToPackage(const std::filesystem::path& currentFile) const
{
    return IsFileOfPackage(currentFile) && !IsInZonesFolder(currentFile);
}

} // namespace GameEngine::Editor
