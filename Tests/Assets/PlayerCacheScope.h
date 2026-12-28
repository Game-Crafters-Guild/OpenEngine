#pragma once

#include "AssetDatabase/AssetDbCache_Sqlite.h"
#include "Assets/AssetRegistry.h"

#include <memory>

namespace GameEngine
{
// Clears the derived cache's factory, as a Player runs, and sets the factory of this binary again
// (AssetDbCacheFactoryTestEnv.cpp) when the scope ends.
class PlayerCacheScope
{
  public:
    PlayerCacheScope() { AssetRegistry::SetAssetDbCacheFactory({}); }
    ~PlayerCacheScope()
    {
        AssetRegistry::SetAssetDbCacheFactory([] { return std::make_unique<AssetDatabase::AssetDbCache_Sqlite>(); });
    }
    PlayerCacheScope(const PlayerCacheScope&) = delete;
    PlayerCacheScope& operator=(const PlayerCacheScope&) = delete;
};
} // namespace GameEngine
