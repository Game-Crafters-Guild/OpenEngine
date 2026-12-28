#include "Assets/FollowedAsset.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"

namespace GameEngine::Editor
{

FollowedAsset::FollowedAsset(Asset& asset, AssetManager* assets)
    : m_File(asset.GetPath(), assets)
    , m_Guid(asset.GetGUID())
    , m_TypeId(asset.GetTypeId())
    , m_Assets(assets)
    , m_Unmanaged(assets && assets->GetAsset(m_Guid).get() == &asset ? nullptr : &asset)
    , m_UnmanagedLives(asset.Liveness())
{
}

std::shared_ptr<Asset> FollowedAsset::Loaded() const
{
    if (m_Assets)
    {
        std::shared_ptr<Asset> asset = m_Assets->GetAsset(m_Assets->GetRegistry().GetAssetGUID(m_File.Get()));
        if (asset && asset->GetTypeId() == m_TypeId)
            return asset;
        // A model publishes its rig under a GUID that the registry does not make from the path of the rig's file. After
        // a move, the GUID of the first asset can be the one of another file.
        asset = m_Assets->GetAsset(m_Guid);
        if (asset && asset->GetTypeId() == m_TypeId && m_File.IsFor(asset->GetPath()))
            return asset;
    }
    const bool isThere = m_Unmanaged && !m_UnmanagedLives.expired();
    return isThere ? std::shared_ptr<Asset>(std::shared_ptr<Asset>(), m_Unmanaged) : nullptr;
}

} // namespace GameEngine::Editor
