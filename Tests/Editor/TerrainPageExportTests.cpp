// The export of a terrain heightmap's cooked pages: one terrain container per shipped heightmap,
// cooked in the project's TerrainPages cache, over a live registry as the build pipeline runs it.

#include <gtest/gtest.h>

#include "Core/ApplicationPaths.h"
#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/TerrainPageExport.h"
#include "AssetCore/GUID.h"
#include "PageStreaming/PageStore/PageStoreReader.h"
#include "PageStreaming/PageStore/PageStoreWriter.h"
#include "PageStreaming/TerrainPageContainer.h"
#include "Types/PathUtils.h"

#include "../TestTempDir.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

using namespace GameEngine;

namespace
{

class TerrainPageExportTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        if (!s_Root.empty())
            return; // registered on the first run of the suite (--gtest_repeat)
        s_Root = TestUtils::MakeUniqueTempDirectory("terrain_page_export");
        std::filesystem::create_directories(s_Root / "Assets");
        AssetSourceDesc source{};
        source.Alias = "terrainpageexport";
        source.Root = s_Root / "Assets";
        source.AuthoritativeDbFile = s_Root / "Assets" / "AssetDatabase.assetdb";
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
    }

    // The source stays registered for the process (an asset source cannot be re-registered under its
    // alias, and --gtest_repeat runs the suite again); each test writes its own files under it. The
    // folder is removed once, after the last repeat, by TerrainPageExportFolderEnvironment.

    static std::filesystem::path s_Root;
    friend class TerrainPageExportFolderEnvironment;
};

std::filesystem::path TerrainPageExportTests::s_Root;

// Global environments tear down once, after the last --gtest_repeat iteration.
class TerrainPageExportFolderEnvironment : public ::testing::Environment
{
  public:
    void TearDown() override
    {
        if (TerrainPageExportTests::s_Root.empty())
            return;
        std::error_code ec;
        std::filesystem::remove_all(TerrainPageExportTests::s_Root, ec);
        EXPECT_FALSE(ec) << "could not remove " << TerrainPageExportTests::s_Root << ": " << ec.message();
    }
};

const ::testing::Environment* const s_TerrainPageExportFolderEnvironment =
    ::testing::AddGlobalTestEnvironment(new TerrainPageExportFolderEnvironment);

// A file of `bytes` filler bytes at `file`: a stand-in for a store that the export only copies.
void WriteFillerFile(const std::filesystem::path& file, std::size_t bytes)
{
    const std::vector<char> data(bytes, 'p');
    std::ofstream(file, std::ios::binary).write(data.data(), std::streamsize(data.size()));
}

TEST_F(TerrainPageExportTests, EachShippedHeightmapShipsOneContainerOfItsCookedPages)
{
    // A square 257 x 257 .r32: no import grid needed.
    const std::filesystem::path heightmap = s_Root / "Assets" / "hills.r32";
    {
        std::vector<float> samples(257 * 257);
        for (std::size_t i = 0; i < samples.size(); ++i)
            samples[i] = 100.0f + 20.0f * std::sin(0.05f * float(i % 257)) * std::cos(0.07f * float(i / 257));
        std::ofstream(heightmap, std::ios::binary)
            .write(reinterpret_cast<const char*>(samples.data()), std::streamsize(samples.size() * sizeof(float)));
    }
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID guid = assets.ResolveAssetGuid(heightmap);
    ASSERT_FALSE(guid.IsNull());

    AssetManifest manifest;
    AssetManifestEntry entry;
    entry.guid = guid;
    entry.type = AssetType::TerrainHeightmap;
    entry.sourcePath = heightmap;
    manifest.entries.push_back(entry);

    const std::filesystem::path content = s_Root / "Package";
    const TerrainPageExportResult result =
        ExportTerrainPages(s_Root, content, manifest, assets.GetRegistry(), &EngineCore::GetInstance().GetJobSystem(),
                           nullptr);
    ASSERT_TRUE(result.Warnings.empty()) << result.Warnings.front();
    ASSERT_EQ(result.Containers.size(), 1u);
    // Where the Player opens it: under the asset root of a package whose executable sits in `content`.
    EXPECT_EQ(result.Containers.front(),
              ApplicationPaths::InstallAssetsRootFor(content) / "Cooked" / "Terrain" / (guid.ToString() + ".geterrain"));

    PageStreaming::PageStoreReader reader;
    ASSERT_EQ(PageStreaming::OpenTerrainContainerField(result.Containers.front(), PageStreaming::PageFieldKind::Height,
                                                       reader),
              "");
    EXPECT_EQ(reader.Layout().Header.SamplesX, 257u);
    std::size_t stores = 0;
    for (const auto& file : std::filesystem::directory_iterator(s_Root / ".Cache" / "TerrainPages"))
        stores += file.path().extension() == ".gepage" ? 1u : 0u;
    EXPECT_EQ(stores, 1u) << "the store is cooked once, in the project's cache";
}

TEST_F(TerrainPageExportTests, ACancelledExportCooksNothingAndSaysSo)
{
    const std::filesystem::path heightmap = s_Root / "Assets" / "cancelled.r32";
    {
        std::vector<float> samples(129 * 129, 5.0f);
        std::ofstream(heightmap, std::ios::binary)
            .write(reinterpret_cast<const char*>(samples.data()), std::streamsize(samples.size() * sizeof(float)));
    }
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    AssetManifest manifest;
    AssetManifestEntry entry;
    entry.guid = assets.ResolveAssetGuid(heightmap);
    entry.type = AssetType::TerrainHeightmap;
    entry.sourcePath = heightmap;
    manifest.entries.push_back(entry);

    const std::atomic<bool> cancelled{true};
    const TerrainPageExportResult result = ExportTerrainPages(s_Root, s_Root / "CancelledPackage", manifest,
                                                              assets.GetRegistry(), nullptr, &cancelled);
    EXPECT_TRUE(result.Containers.empty());
    ASSERT_EQ(result.Warnings.size(), 1u);
    EXPECT_NE(result.Warnings.front().find("cancelled"), std::string::npos);
}

// A shipped scene's terrain ships its surface stores in one container, and never the samples cache
// beside its Normal store.
TEST_F(TerrainPageExportTests, ASceneTerrainShipsItsSurfaceStoresAndNeverTheSamplesCache)
{
    const std::filesystem::path cache = s_Root / ".Cache" / "TerrainPages";
    std::filesystem::create_directories(cache);
    const GUID scene = GUID::Generate();
    const std::string stem = scene.ToString() + "-0123456789abcdef-";
    constexpr std::size_t kSplatBytes = 1000;
    constexpr std::size_t kNormalBytes = 2000;
    constexpr std::size_t kSamplesBytes = 50000;
    WriteFillerFile(cache / (stem + "splat-00000000000000aa.gepage"), kSplatBytes);
    WriteFillerFile(cache / (stem + "normal-00000000000000bb.gepage"), kNormalBytes);
    WriteFillerFile(cache / (stem + "normal-00000000000000bb.samples.gepage"), kSamplesBytes);

    AssetManifest manifest;
    AssetManifestEntry entry;
    entry.guid = scene;
    entry.type = AssetType::Scene;
    manifest.entries.push_back(entry);
    const std::filesystem::path content = s_Root / "SurfacePackage";
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const TerrainPageExportResult result =
        ExportTerrainPages(s_Root, content, manifest, assets.GetRegistry(), &EngineCore::GetInstance().GetJobSystem(),
                           nullptr);
    ASSERT_TRUE(result.Warnings.empty()) << result.Warnings.front();
    ASSERT_EQ(result.Containers.size(), 1u);
    EXPECT_EQ(result.Containers.front().filename().string(), scene.ToString() + "-0123456789abcdef.geterrain");
    // The two stores and the container's field table: the samples cache would add 50,000 bytes.
    const uint64 bytes = std::filesystem::file_size(result.Containers.front());
    EXPECT_GE(bytes, kSplatBytes + kNormalBytes);
    EXPECT_LT(bytes, kSplatBytes + kNormalBytes + 256u);
}

// An export while a bake writes one plane of a terrain packs no container for that terrain, and says why.
TEST_F(TerrainPageExportTests, AnExportDuringABakePacksNoPartialContainer)
{
    const std::filesystem::path cache = s_Root / ".Cache" / "TerrainPages";
    std::filesystem::create_directories(cache);
    const GUID scene = GUID::Generate();
    const std::string stem = scene.ToString() + "-0123456789abcdef-";
    WriteFillerFile(cache / (stem + "splat-00000000000000aa.gepage"), 1000u);
    const std::filesystem::path normal = cache / (stem + "normal-00000000000000bb.gepage");
    WriteFillerFile(normal, 1000u);
    PageStreaming::PageStoreHeader header;
    header.Format = PageStreaming::PageFieldFormat::Bc5;
    header.Filter = PageStreaming::PageFieldFilter::NormalTent;
    header.SamplesX = 129u;
    header.SamplesZ = 129u;
    PageStreaming::PageStoreWriter bake;
    ASSERT_EQ(bake.OpenForPatch(normal, normal, PageStreaming::MakePageStoreLayout(header)), "");

    AssetManifest manifest;
    AssetManifestEntry entry;
    entry.guid = scene;
    entry.type = AssetType::Scene;
    manifest.entries.push_back(entry);
    const std::filesystem::path content = s_Root / "BakingPackage";
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const TerrainPageExportResult result =
        ExportTerrainPages(s_Root, content, manifest, assets.GetRegistry(), &EngineCore::GetInstance().GetJobSystem(),
                           nullptr);
    EXPECT_TRUE(result.Containers.empty());
    EXPECT_FALSE(std::filesystem::exists(content / "Assets" / "Cooked" / "Terrain" /
                                         (scene.ToString() + "-0123456789abcdef.geterrain")));
    ASSERT_EQ(result.Warnings.size(), 1u);
    EXPECT_NE(result.Warnings.front().find("normal"), std::string::npos) << result.Warnings.front();
}

// The temporary file of a writer that is gone is no bake in progress: the export removes it and ships the
// terrain's stores.
TEST_F(TerrainPageExportTests, ALeftoverOfAWriterThatNoLongerRunsDoesNotHoldBackTheTerrain)
{
    const std::filesystem::path cache = s_Root / ".Cache" / "TerrainPages";
    std::filesystem::create_directories(cache);
    const GUID scene = GUID::Generate();
    const std::string stem = scene.ToString() + "-0123456789abcdef-";
    WriteFillerFile(cache / (stem + "splat-00000000000000aa.gepage"), 1000u);
    WriteFillerFile(cache / (stem + "normal-00000000000000bb.gepage"), 1000u);
    // No process has this id (FileSystemTests uses the same one for a writer that is gone).
    const std::filesystem::path leftover = cache / (stem + "grass-00000000000000cc.gepage.ge-2147483600-77-0.tmp");
    WriteFillerFile(leftover, 1000u);

    AssetManifest manifest;
    AssetManifestEntry entry;
    entry.guid = scene;
    entry.type = AssetType::Scene;
    manifest.entries.push_back(entry);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const TerrainPageExportResult result =
        ExportTerrainPages(s_Root, s_Root / "LeftoverPackage", manifest, assets.GetRegistry(),
                           &EngineCore::GetInstance().GetJobSystem(), nullptr);
    EXPECT_TRUE(result.Warnings.empty()) << result.Warnings.front();
    ASSERT_EQ(result.Containers.size(), 1u);
    EXPECT_EQ(result.Containers.front().filename().string(), scene.ToString() + "-0123456789abcdef.geterrain");
    EXPECT_FALSE(std::filesystem::exists(leftover)) << "the leftover of a writer that is gone stays in the cache";
}

} // namespace
