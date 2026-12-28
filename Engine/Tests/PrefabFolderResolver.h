#pragma once

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Scene/SceneAssetResolver.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::TestUtils
{

// The asset database of one folder, for a save of a scene with prefab instances. It knows the prefabs only. The GUID of
// a prefab follows from its path, and the path stays known when the file is gone.
class PrefabFolderResolver final : public Scene::ISceneAssetResolver
{
  public:
    explicit PrefabFolderResolver(std::filesystem::path folder) : m_Folder(std::move(folder)) {}

    std::filesystem::path GetAssetRoot() const override { return m_Folder; }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {m_Folder}; }
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override
    {
        return (m_Folder / authoredPath).lexically_normal();
    }
    GUID ResolveGuid(const GUID& guid) const override { return guid; }
    GUID GetOrCreateAssetGuid(const std::filesystem::path& absolutePath) override
    {
        GUID guid;
        AssetType type{};
        return TryGetGuidAndType(absolutePath, guid, type) ? guid : GUID::Null();
    }
    bool TryGetGuidAndType(const std::filesystem::path& absolutePath, GUID& outGuid, AssetType& outType) const override
    {
        if (absolutePath.extension() != ".prefab")
            return false;
        outGuid = GUID::Derive(GUID::Null(), PathToUtf8(absolutePath.lexically_normal()));
        outType = AssetType::Prefab;
        m_PathByGuid.insert_or_assign(outGuid.ToString(), absolutePath.lexically_normal());
        return true;
    }
    bool TryGetPathAndType(const GUID& guid, std::filesystem::path& outPath, AssetType& outType) const override
    {
        const auto prefab = m_PathByGuid.find(guid.ToString());
        if (prefab == m_PathByGuid.end())
            return false;
        outPath = prefab->second;
        outType = AssetType::Prefab;
        return true;
    }

  private:
    std::filesystem::path m_Folder;
    mutable std::map<std::string, std::filesystem::path> m_PathByGuid;
};

} // namespace GameEngine::TestUtils
