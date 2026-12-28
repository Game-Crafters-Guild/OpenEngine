// The range a tiled heightmap terrain is created with comes from the heightmap's decode: the lowest and
// highest finite sample of a .r32 file, read once. Over a live registry and the terrain service, as the
// editor resolves a terrain's base.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "TerrainECS/TerrainService.h"

#include "../TestTempDir.h"
#include "SharedEditorEngineTest.h"

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <thread>

using namespace GameEngine;

namespace
{

class HeightmapDecodeRangeTests : public ::testing::Test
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
        if (!TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Initialize();

        s_Root = TestUtils::MakeUniqueTempDirectory("heightmap_decode_range");
        std::filesystem::create_directories(s_Root);
        AssetSourceDesc source{};
        source.Alias = "heightmapdecoderange";
        source.Root = s_Root;
        source.AuthoritativeDbFile = s_Root / "AssetDatabase.assetdb";
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
    }

    static void TearDownTestSuite()
    {
        EditorTesting::UnmountAssetSource("heightmapdecoderange");
        std::error_code ec;
        std::filesystem::remove_all(s_Root, ec);
    }

    static std::filesystem::path s_Root;
};

std::filesystem::path HeightmapDecodeRangeTests::s_Root;

constexpr std::size_t kSampleCount = 16; // a square 4 x 4 grid: no grid settings needed

// A 4 x 4 .r32 heightmap from 0 to 1200 (samples are i * 80): heights far above the [0, 1] band.
std::array<float32, kSampleCount> RampSamples()
{
    std::array<float32, kSampleCount> samples{};
    for (std::size_t i = 0; i < kSampleCount; ++i)
        samples[i] = static_cast<float32>(i) * 80.0f;
    return samples;
}

// Writes `samples` as a .r32 file named `name` and returns its asset's GUID.
GUID WriteRawFloatHeightmap(const std::filesystem::path& root, const std::string& name,
                            const std::array<float32, kSampleCount>& samples)
{
    const std::filesystem::path path = root / name;
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(samples.data()), sizeof(samples));
    }
    return EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(path);
}

// The tiled base of the heightmap `guid` after its decode ends: a raw file decodes off the calling thread,
// so the base is asked for until it decoded or failed, at most 10 s.
TerrainECS::TiledTerrainBase DecodedBase(TerrainECS::TerrainService& terrain, const GUID& guid)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!terrain.ResolveHeightmapAsset(guid) && terrain.GetHeightmapDecodeError(guid).empty() &&
           std::chrono::steady_clock::now() < end)
        std::this_thread::yield();
    return terrain.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, guid);
}

TEST_F(HeightmapDecodeRangeTests, ATiledHeightmapBaseCarriesTheRangeOfTheDecodedSamples)
{
    const GUID guid = WriteRawFloatHeightmap(s_Root, "summits.r32", RampSamples());
    ASSERT_FALSE(guid.IsNull());

    auto& terrain = TerrainECS::TerrainService::Get();
    const TerrainECS::TiledTerrainBase base = DecodedBase(terrain, guid);
    ASSERT_NE(base.Heightmap, nullptr) << terrain.GetHeightmapDecodeError(guid);
    EXPECT_EQ(base.NormalizedHeightmapRange.Min, 0.0f);
    EXPECT_EQ(base.NormalizedHeightmapRange.Max, 1200.0f);
}

TEST_F(HeightmapDecodeRangeTests, ASampleThatIsNotFiniteIsLeftOutOfTheRange)
{
    // The replaced sample (400) is neither the lowest nor the highest, so the range stays 0 to 1200.
    constexpr std::size_t kReplacedSample = 5;
    const std::array<float32, 3> notFinite = {std::numeric_limits<float32>::infinity(),
                                              -std::numeric_limits<float32>::infinity(),
                                              std::numeric_limits<float32>::quiet_NaN()};
    auto& terrain = TerrainECS::TerrainService::Get();
    for (std::size_t caseIndex = 0; caseIndex < notFinite.size(); ++caseIndex)
    {
        std::array<float32, kSampleCount> samples = RampSamples();
        samples[kReplacedSample] = notFinite[caseIndex];
        const std::string name = "not_finite_" + std::to_string(caseIndex) + ".r32";
        const GUID guid = WriteRawFloatHeightmap(s_Root, name, samples);
        ASSERT_FALSE(guid.IsNull());

        const TerrainECS::TiledTerrainBase base = DecodedBase(terrain, guid);
        ASSERT_NE(base.Heightmap, nullptr) << terrain.GetHeightmapDecodeError(guid);
        EXPECT_EQ(base.NormalizedHeightmapRange.Min, 0.0f) << "replaced sample = " << notFinite[caseIndex];
        EXPECT_EQ(base.NormalizedHeightmapRange.Max, 1200.0f) << "replaced sample = " << notFinite[caseIndex];
    }
}

// The suite's set-up and tear-down, for a test of the suite itself.
class HeightmapDecodeRangeSuiteAccess : public HeightmapDecodeRangeTests
{
  public:
    using HeightmapDecodeRangeTests::s_Root;
    using HeightmapDecodeRangeTests::SetUpTestSuite;
    using HeightmapDecodeRangeTests::TearDownTestSuite;
};

// After the suite's tear-down, the asset manager writes nothing into the suite's folder: no source of the suite
// stays mounted with its database in that folder. The registry writes a changed database at most every 750 ms.
TEST(HeightmapDecodeRangeSuite, NoUpdateAfterTheTearDownMakesTheSuitesFolderAgain)
{
    HeightmapDecodeRangeSuiteAccess::SetUpTestSuite();
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    const std::filesystem::path folder = HeightmapDecodeRangeSuiteAccess::s_Root;
    ASSERT_FALSE(WriteRawFloatHeightmap(folder, "tear_down.r32", RampSamples()).IsNull());

    HeightmapDecodeRangeSuiteAccess::TearDownTestSuite();
    // Four times the registry's flush interval.
    constexpr std::chrono::seconds kWatch{3};
    constexpr std::chrono::milliseconds kUpdateInterval{10};
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const auto end = std::chrono::steady_clock::now() + kWatch;
    while (std::chrono::steady_clock::now() < end && !std::filesystem::exists(folder))
    {
        assets.Update();
        std::this_thread::sleep_for(kUpdateInterval);
    }

    EXPECT_FALSE(std::filesystem::exists(folder)) << "an update made " << folder << " again";
}

} // namespace
