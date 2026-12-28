// Gives a test program the cache of the asset database, as Apps/Editor/Source/main.cpp gives it to the editor. The
// engine library has no SQL, so each program registers the factory itself. A project opens its cache only when its
// database file is there: EarlierProjectSession.h.
#include "Assets/AssetRegistry.h"
#include "AssetDatabase/AssetDbCache_Sqlite.h"

#include <gtest/gtest.h>

#include <memory>

namespace
{

struct AssetDbCacheFactoryEnvironment : ::testing::Environment
{
    void SetUp() override
    {
        GameEngine::AssetRegistry::SetAssetDbCacheFactory(
            [] { return std::make_unique<GameEngine::AssetDatabase::AssetDbCache_Sqlite>(); });
    }
};

// GTest takes ownership and runs SetUp() before RUN_ALL_TESTS().
[[maybe_unused]] const ::testing::Environment* const g_assetDbCacheFactoryEnv =
    ::testing::AddGlobalTestEnvironment(new AssetDbCacheFactoryEnvironment());

} // namespace
