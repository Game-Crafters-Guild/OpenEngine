#pragma once

#include "Scene/SceneAssetResolver.h"

#include <filesystem>
#include <optional>
#include <vector>

namespace GameEngine
{
class AssetManager;
class AssetRegistry;
} // namespace GameEngine

namespace GameEngine::Scene
{

/// The scene asset resolver backed by the engine's AssetManager and its registry: paths resolve
/// through the mounts, GUIDs through the registry's redirects.
class AssetManagerSceneResolver final : public ISceneAssetResolver
{
  public:
    /// What GetOrCreateAssetGuid does with a file the registry does not know.
    enum class UnknownFile
    {
        Register,  ///< registers it as an asset (the editor: the file is then listed and watched)
        AssignGuid ///< derives a GUID for it without listing it (the runtime)
    };

    AssetManagerSceneResolver(AssetManager& assetManager, std::filesystem::path assetRoot, UnknownFile unknownFile);

    std::filesystem::path GetAssetRoot() const override { return m_AssetRoot; }
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override;
    GUID ResolveGuid(const GUID& guid) const override;
    GUID GetOrCreateAssetGuid(const std::filesystem::path& absolutePath) override;
    bool TryGetPathAndType(const GUID& guid, std::filesystem::path& outPath, AssetType& outType) const override;
    bool TryGetGuidAndType(const std::filesystem::path& absolutePath, GUID& outGuid, AssetType& outType) const override;
    std::vector<std::filesystem::path> GetSourceRoots() const override;
    void NoteReferenceFoundByPath(ReferenceFoundByPath reference) const override;
    void ForgetReferencesFoundByPath(const std::filesystem::path& userFile) const override;

    /// Takes the root of each mounted source now; GetSourceRoots then gives these. Call it on the main thread
    /// before a read on a job worker: the AssetManager's source list has no lock, and the main thread mounts sources.
    void HoldSourceRoots();

  private:
    // The GUID that the file has or gets as an asset, so it stays the same when the file is registered. Null for an
    // empty path.
    GUID GuidOfUser(const std::filesystem::path& userFile) const;

    AssetManager& m_AssetManager;
    AssetRegistry& m_Registry;
    std::filesystem::path m_AssetRoot;
    UnknownFile m_UnknownFile;
    std::optional<std::vector<std::filesystem::path>> m_HeldSourceRoots;
};

} // namespace GameEngine::Scene
