#pragma once

#include "AssetCore/GUID.h"

namespace GameEngine
{
class AssetRegistry;
struct AssetManifestEntry;
namespace AssetDatabase
{
class IAssetStore;
}

/// Writes to `store` a redirect from each other GUID of the asset of `entry`, and of its parts, to `stagedGuid`, which
/// is the GUID that the game has for the asset. Shipped files and scripts from before a rename name the asset by them.
void StageAssetRedirects(const AssetRegistry& registry, const AssetManifestEntry& entry, const GUID& stagedGuid,
                         AssetDatabase::IAssetStore& store);
} // namespace GameEngine
