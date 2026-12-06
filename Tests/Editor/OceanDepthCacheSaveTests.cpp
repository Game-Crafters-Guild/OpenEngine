// The depth cache bake's save over a real asset manager with a project source: a bake with no asset
// writes a new file in the project's Ocean folder and registers it; a bake into its asset rewrites that
// file, keeps the id and reports the write, so an ocean that uses the asset reloads it.

#include <gtest/gtest.h>

#include "AssetCore/AssetReloadInvalidator.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "FileSystem/SharedFileRead.h"
#include "Ocean/OceanDepthCacheAsset.h"
#include "Ocean/OceanDepthCacheSave.h"

#include "TestTempDir.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

using namespace GameEngine;
using namespace GameEngine::Editor;

namespace
{
// A 2 x 2 depth cache with one depth in every texel.
Ocean::OceanDepthCacheAsset UniformCache(float depth)
{
    Ocean::OceanDepthCacheAssetDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.SizeX = 2.0f;
    desc.SizeZ = 2.0f;
    Ocean::OceanDepthCacheAsset cache;
    EXPECT_TRUE(cache.Reset(desc, {depth, depth, depth, depth}));
    return cache;
}

// The depth at the cache's center as the file at `path` holds it; -1 when the file does not parse.
float SavedDepth(const std::filesystem::path& path)
{
    ByteBuffer bytes;
    Ocean::OceanDepthCacheAsset cache;
    float depth = -1.0f;
    if (!ReadFileBytesShared(path, bytes) || !cache.ParseBinary(std::span<const uint8>(bytes.Data(), bytes.Size())) ||
        !cache.SampleDepth(1.0f, 1.0f, depth))
        return -1.0f;
    return depth;
}

class OceanDepthCacheSaveTests : public ::testing::Test
{
  protected:
    std::filesystem::path Root;
    AssetManager Assets;

    void SetUp() override
    {
        Root = TestUtils::MakeUniqueTempDirectory("ge_ocean_depth_save");
        std::error_code ec;
        std::filesystem::create_directories(Root / "Project", ec);
        ASSERT_TRUE(Assets.Initialize(Root / "Project", nullptr, Root / "AssetDatabase.assetdb", Root / "Cache"));
    }

    void TearDown() override
    {
        Assets.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(Root, ec);
    }
};
} // namespace

TEST_F(OceanDepthCacheSaveTests, ABakeWithNoAssetSavesANewDepthCacheAssetInTheProjectsOceanFolder)
{
    std::string error;
    const OceanDepthCacheSaveResult saved = SaveOceanDepthCacheAsset(Assets, UniformCache(3.0f), GUID::Null(), error);
    ASSERT_FALSE(saved.Asset.IsNull()) << error;
    EXPECT_EQ(saved.Path.parent_path(), Root / "Project" / "Ocean");
    EXPECT_EQ(saved.Path.extension(), ".oceandepth");
    EXPECT_NEAR(SavedDepth(saved.Path), 3.0f, 1e-5f);

    AssetMetadata metadata{};
    ASSERT_TRUE(Assets.GetRegistry().TryGetAssetMetadata(saved.Asset, metadata));
    EXPECT_TRUE(std::filesystem::equivalent(metadata.Path, saved.Path));
}

TEST_F(OceanDepthCacheSaveTests, ABakeIntoItsAssetRewritesTheFileKeepsTheIdAndReportsTheWrite)
{
    std::string error;
    const OceanDepthCacheSaveResult first = SaveOceanDepthCacheAsset(Assets, UniformCache(3.0f), GUID::Null(), error);
    ASSERT_FALSE(first.Asset.IsNull()) << error;

    auto changes = std::make_shared<std::atomic<int>>(0);
    AssetReloadInvalidator notice(
        Assets.GetEventDispatcher(), AssetType::OceanDepthCache,
        [changes, id = first.Asset](const GUID& guid)
        {
            if (guid == id)
                changes->fetch_add(1);
        },
        AssetReloadInvalidator::EventSet::ContentEvents);

    const OceanDepthCacheSaveResult second = SaveOceanDepthCacheAsset(Assets, UniformCache(7.0f), first.Asset, error);
    ASSERT_FALSE(second.Asset.IsNull()) << error;
    EXPECT_EQ(second.Asset, first.Asset);
    EXPECT_TRUE(std::filesystem::equivalent(second.Path, first.Path));
    EXPECT_NEAR(SavedDepth(second.Path), 7.0f, 1e-5f);
    EXPECT_GE(changes->load(), 1);
}
