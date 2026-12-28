#pragma once

#include "AssetCore/AssetTypeId.h"
#include "AssetCore/GUID.h"
#include "Assets/FollowedAssetPath.h"

#include <memory>

namespace GameEngine
{
class Asset;
class AssetManager;
} // namespace GameEngine

namespace GameEngine::Editor
{

/// The asset of a followed file, for a holder that lives longer than the loaded object: an undo step. A GUID does not
/// find it, because the registry can give the file another one after a move or a delete. Main thread only.
class FollowedAsset
{
  public:
    /// `assets` is null for an asset that no manager holds.
    FollowedAsset(Asset& asset, AssetManager* assets);

    const FollowedAssetPath& File() const { return m_File; }
    /// The asset that is loaded from the file now, of the type of the first one; null for none.
    std::shared_ptr<Asset> Loaded() const;

  private:
    FollowedAssetPath m_File;
    GUID m_Guid; // of the first asset
    AssetTypeId m_TypeId = 0;
    AssetManager* m_Assets = nullptr;
    Asset* m_Unmanaged = nullptr; // the first asset, when m_Assets did not hold it
    std::weak_ptr<const void> m_UnmanagedLives;
};

} // namespace GameEngine::Editor
