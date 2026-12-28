// A raw heightmap is read on the file read queue and decoded on the job system: the terrain's frame never reads the file.
// Each read of the suite's files is held after its bytes are read until the test releases it.
// Runs over a live registry and the terrain service, as the extraction system provisions a tiled terrain. The
// out-of-memory test runs one RawHeightmapDecodes on an inline job system, so its decode runs on the test's thread.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Components/Terrain/Terrain.h"
#include "Core/Engine.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "RawHeightmap/RawHeightmapDecodes.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "TerrainECS/TerrainService.h"

#include "../TestTempDir.h"
#include "SceneLoadTrackerTestAccess.h"
#include "SharedEditorEngineTest.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace GameEngine;

namespace
{

// A held read waits at most this long, so a test that never releases it still ends.
constexpr std::chrono::seconds kHoldBound{5};
// How long a test waits for a held read to arrive or for a released decode to end.
constexpr std::chrono::seconds kWaitBound{10};
constexpr uint32 kSide = 33;

// Steps `tracker` one frame. True when its "terrain.heightmap" row then holds ready to show.
bool HeightmapRowHoldsReady(SceneLoadTracker& tracker)
{
    SceneLoadTrackerTestAccess::Tick(tracker, std::chrono::steady_clock::now());
    const std::vector<SceneLoadTracker::CategoryStatus>& rows = tracker.GetStatus().Categories;
    const auto row = std::ranges::find(rows, std::string("terrain.heightmap"), &SceneLoadTracker::CategoryStatus::Id);
    return row != rows.end() && row->HoldsReady();
}

// The reads of the files in one folder, each held after its bytes are read until the test releases it.
class HeldReads
{
  public:
    explicit HeldReads(std::filesystem::path folder) : m_Folder(std::move(folder)) {}

    // The read queue's after-read hook: holds a read of a file in the folder. The folder is compared as a file,
    // not as text, because the folder for temporary files can have two spellings.
    void OnRead(const FileSystem::FileRead& read)
    {
        std::error_code ec;
        if (read.Path == nullptr || !std::filesystem::equivalent(read.Path->parent_path(), m_Folder, ec))
            return;
        std::unique_lock lock(m_Mutex);
        const std::size_t index = m_Readers.size();
        m_Readers.push_back(std::this_thread::get_id());
        m_Released.push_back(false);
        m_Changed.notify_all();
        m_Changed.wait_for(lock, kHoldBound, [&] { return m_Released[index]; });
        m_Returned.push_back(index);
        m_Changed.notify_all();
    }

    // True when the hook of read `index` returned within kWaitBound: its decode is then queued.
    bool WaitForReturn(std::size_t index)
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, kWaitBound, [&] { return std::ranges::find(m_Returned, index) != m_Returned.end(); });
    }

    // True when `count` reads arrived within kWaitBound.
    bool WaitForReads(std::size_t count)
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, kWaitBound, [&] { return m_Readers.size() >= count; });
    }

    void Release(std::size_t index)
    {
        std::lock_guard lock(m_Mutex);
        m_Released[index] = true;
        m_Changed.notify_all();
    }

    void ReleaseAll()
    {
        std::lock_guard lock(m_Mutex);
        m_Released.assign(m_Released.size(), true);
        m_Changed.notify_all();
    }

    std::size_t ReadCount()
    {
        std::lock_guard lock(m_Mutex);
        return m_Readers.size();
    }

    std::thread::id Reader(std::size_t index)
    {
        std::lock_guard lock(m_Mutex);
        return m_Readers[index];
    }

  private:
    std::filesystem::path m_Folder;
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    std::vector<std::thread::id> m_Readers;
    std::vector<bool> m_Released;
    std::vector<std::size_t> m_Returned;
};

class HeightmapDecodeJobTests : public ::testing::Test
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

        s_Root = TestUtils::MakeUniqueTempDirectory("heightmap_decode_job");
        std::filesystem::create_directories(s_Root);
        AssetSourceDesc source{};
        source.Alias = "heightmapdecodejob";
        source.Root = s_Root;
        source.AuthoritativeDbFile = s_Root / "AssetDatabase.assetdb";
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
    }

    static void TearDownTestSuite()
    {
        EditorTesting::UnmountAssetSource("heightmapdecodejob");
        std::error_code ec;
        std::filesystem::remove_all(s_Root, ec);
    }

    // The hook holds the reads by a shared reference: a read that copied the hook before TearDown cleared it
    // still finds them.
    void SetUp() override
    {
        m_Held = std::make_shared<HeldReads>(s_Root);
        Reads().SetAfterReadHookForTests([held = m_Held](const FileSystem::FileRead& read,
                                                         const FileSystem::FileReadResult&) { held->OnRead(read); });
    }

    void TearDown() override
    {
        m_Held->ReleaseAll();
        Reads().SetAfterReadHookForTests({});
    }

    static FileSystem::FileReadQueue& Reads() { return *EngineCore::GetInstance().GetFileReadQueue(); }

    // Writes `side` x `side` .r16 samples `sample(i)` as `name` and returns its asset's GUID.
    static GUID WriteR16(const std::string& name, uint16 (*sample)(std::size_t))
    {
        const std::filesystem::path path = s_Root / name;
        std::vector<uint16> samples(static_cast<std::size_t>(kSide) * kSide);
        for (std::size_t i = 0; i < samples.size(); ++i)
            samples[i] = sample(i);
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(samples.data()),
                      static_cast<std::streamsize>(samples.size() * sizeof(uint16)));
        }
        return EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(path);
    }

    static uint16 Ramp(std::size_t i) { return static_cast<uint16>(i * 61u); }
    static uint16 Reloaded(std::size_t i) { return static_cast<uint16>(65535u - i * 37u); }

    static Components::Terrain HeightmapTerrain(const GUID& heightmap, float32 size = 256.0f)
    {
        Components::Terrain terrain;
        terrain.SizeX = size;
        terrain.SizeZ = size;
        terrain.HeightScale = 100.0f;
        terrain.SamplesPerMeter = 1.0f;
        terrain.Domain = Components::TerrainDomain::Planar;
        terrain.BaseSource = Components::TerrainBaseSource::HeightmapAsset;
        terrain.TerrainAssetGuid.Set(heightmap);
        return terrain;
    }

    // Asks for the terrain's base, as the extraction system does each frame, until it is ready or kWaitBound
    // passes. True when it became ready.
    static bool AskUntilReady(const Components::Terrain& terrain)
    {
        auto& service = TerrainECS::TerrainService::Get();
        const auto end = std::chrono::steady_clock::now() + kWaitBound;
        while (!service.IsTiledTerrainBaseReady(terrain))
        {
            if (std::chrono::steady_clock::now() > end)
                return false;
            std::this_thread::yield();
        }
        return true;
    }

    static SceneLoadTracker& Tracker() { return EngineCore::GetInstance().GetSceneLoadTracker(); }

    // Steps the engine's load tracker one frame. True when its "terrain.heightmap" row then holds ready to show.
    static bool HeightmapGateHolds() { return HeightmapRowHoldsReady(Tracker()); }

    // Steps the load tracker until the "terrain.heightmap" row lets go or kWaitBound passes. True when it let go.
    static bool WaitUntilHeightmapGateClears()
    {
        const auto end = std::chrono::steady_clock::now() + kWaitBound;
        while (HeightmapGateHolds())
        {
            if (std::chrono::steady_clock::now() > end)
                return false;
            std::this_thread::yield();
        }
        return true;
    }

    // True when the config's base holds the samples `sample(i)` normalized to [0, 1].
    static ::testing::AssertionResult HoldsSamples(const TerrainECS::TiledTerrainConfig& config,
                                                   uint16 (*sample)(std::size_t))
    {
        const std::shared_ptr<const Terrain::HeightfieldData>& heightmap = config.Base.Heightmap;
        if (!heightmap || heightmap->GetWidth() != kSide || heightmap->GetHeight() != kSide)
            return ::testing::AssertionFailure() << "the base has no " << kSide << " x " << kSide << " heightmap";
        for (uint32 z = 0; z < kSide; ++z)
            for (uint32 x = 0; x < kSide; ++x)
            {
                // The decode's own normalization (HeightfieldData::LoadFromRawUInt16), bit for bit.
                const float32 expected =
                    static_cast<float32>(sample(static_cast<std::size_t>(z) * kSide + x)) * (1.0f / 65535.0f);
                if (heightmap->GetSample(x, z) != expected)
                    return ::testing::AssertionFailure() << "sample (" << x << ", " << z << ") is "
                                                         << heightmap->GetSample(x, z) << ", not " << expected;
            }
        return ::testing::AssertionSuccess();
    }

    static std::filesystem::path s_Root;
    std::shared_ptr<HeldReads> m_Held;
};

std::filesystem::path HeightmapDecodeJobTests::s_Root;

// The frame asks for the base while the read is held: the ask returns at once with the terrain pending, and
// the file is read on another thread. A later ask after the release finds the decode and builds the config
// with the file's heights. A frame that asks after that allocates nothing.
TEST_F(HeightmapDecodeJobTests, AFrameDoesNotWaitForTheReadAndALaterFrameBuildsTheHeights)
{
    const GUID guid = WriteR16("ramp.r16", Ramp);
    ASSERT_FALSE(guid.IsNull());
    auto& service = TerrainECS::TerrainService::Get();
    const Components::Terrain terrain = HeightmapTerrain(guid);

    ASSERT_FALSE(service.IsTiledTerrainBaseReady(terrain)) << "the frame read the heightmap on its own thread";
    ASSERT_TRUE(m_Held->WaitForReads(1)) << "no read of the heightmap reached the file read queue";
    EXPECT_NE(m_Held->Reader(0), std::this_thread::get_id());
    EXPECT_FALSE(service.IsTiledTerrainBaseReady(terrain)) << "the base is ready while its read is held";

    m_Held->Release(0);
    ASSERT_TRUE(AskUntilReady(terrain)) << service.GetHeightmapDecodeError(guid);
    EXPECT_TRUE(HoldsSamples(service.BuildTiledTerrainConfig(terrain, "", std::nullopt), Ramp));
    EXPECT_EQ(m_Held->ReadCount(), 1u);

    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    for (int frame = 0; frame < 100; ++frame)
        ASSERT_TRUE(service.IsTiledTerrainBaseReady(terrain));
    EXPECT_EQ(scope.Count(), 0u) << "a frame that asks for a decoded base allocates";
}

// Two terrains name one file: one read serves both, and both bases share the decoded field.
TEST_F(HeightmapDecodeJobTests, TwoTerrainsOnOneFileReadItOnce)
{
    const GUID guid = WriteR16("shared.r16", Ramp);
    ASSERT_FALSE(guid.IsNull());
    auto& service = TerrainECS::TerrainService::Get();
    const Components::Terrain first = HeightmapTerrain(guid, 256.0f);
    const Components::Terrain second = HeightmapTerrain(guid, 512.0f);

    ASSERT_FALSE(service.IsTiledTerrainBaseReady(first));
    ASSERT_FALSE(service.IsTiledTerrainBaseReady(second));
    ASSERT_TRUE(m_Held->WaitForReads(1));
    m_Held->Release(0);
    ASSERT_TRUE(AskUntilReady(first)) << service.GetHeightmapDecodeError(guid);
    ASSERT_TRUE(service.IsTiledTerrainBaseReady(second));

    EXPECT_EQ(m_Held->ReadCount(), 1u);
    const TerrainECS::TiledTerrainConfig firstConfig = service.BuildTiledTerrainConfig(first, "", std::nullopt);
    const TerrainECS::TiledTerrainConfig secondConfig = service.BuildTiledTerrainConfig(second, "", std::nullopt);
    EXPECT_TRUE(HoldsSamples(firstConfig, Ramp));
    EXPECT_EQ(firstConfig.Base.Heightmap, secondConfig.Base.Heightmap);
}

// The heightmap changes on disk while its first read is held (a hot reload): the newest content wins. The
// first read ends after the second, and its old heights never reach the cache.
TEST_F(HeightmapDecodeJobTests, AHeightmapThatChangesWhileItsReadIsHeldDecodesTheNewContent)
{
    const GUID guid = WriteR16("reloaded.r16", Ramp);
    ASSERT_FALSE(guid.IsNull());
    auto& service = TerrainECS::TerrainService::Get();
    const Components::Terrain terrain = HeightmapTerrain(guid);

    ASSERT_FALSE(service.IsTiledTerrainBaseReady(terrain));
    ASSERT_TRUE(m_Held->WaitForReads(1)) << "the first read did not start";

    // The asset reload lane's eviction, after the file changed.
    ASSERT_EQ(WriteR16("reloaded.r16", Reloaded), guid);
    ASSERT_TRUE(service.EvictDecodedHeightmap(guid));
    ASSERT_FALSE(service.IsTiledTerrainBaseReady(terrain));
    ASSERT_TRUE(m_Held->WaitForReads(2)) << "the changed file was not read again";

    m_Held->Release(1);
    ASSERT_TRUE(AskUntilReady(terrain)) << service.GetHeightmapDecodeError(guid);
    m_Held->Release(0);
    ASSERT_TRUE(m_Held->WaitForReturn(0)) << "the first read did not end";

    EXPECT_TRUE(service.IsTiledTerrainBaseReady(terrain));
    EXPECT_TRUE(HoldsSamples(service.BuildTiledTerrainConfig(terrain, "", std::nullopt), Reloaded));
    EXPECT_EQ(m_Held->ReadCount(), 2u);
    EXPECT_TRUE(WaitUntilHeightmapGateClears()) << Tracker().Describe();
}

// A swap to a heightmap that is not decoded, and a reload of the live one, keep the old ground while the new
// heights decode: the live config's base reads as unchanged until the decode ends. Then the base changes, and a
// rebuilt config holds the new heights.
TEST_F(HeightmapDecodeJobTests, ASwapOrAReloadKeepsTheOldGroundUntilTheNewHeightmapDecodes)
{
    const GUID live = WriteR16("live.r16", Ramp);
    const GUID swapTarget = WriteR16("swaptarget.r16", Reloaded);
    ASSERT_FALSE(live.IsNull());
    ASSERT_FALSE(swapTarget.IsNull());
    auto& service = TerrainECS::TerrainService::Get();
    const Components::Terrain terrain = HeightmapTerrain(live);
    ASSERT_FALSE(service.IsTiledTerrainBaseReady(terrain));
    ASSERT_TRUE(m_Held->WaitForReads(1));
    m_Held->Release(0);
    ASSERT_TRUE(AskUntilReady(terrain)) << service.GetHeightmapDecodeError(live);
    const TerrainECS::TiledTerrainConfig config = service.BuildTiledTerrainConfig(terrain, "", std::nullopt);
    ASSERT_TRUE(HoldsSamples(config, Ramp));

    const Components::Terrain swapped = HeightmapTerrain(swapTarget);
    ASSERT_FALSE(service.IsTiledTerrainBaseReady(swapped));
    ASSERT_TRUE(m_Held->WaitForReads(2)) << "the swap target was not read";
    EXPECT_FALSE(service.CompareTiledTerrainConfig(config, swapped, std::nullopt).BaseChanged)
        << "a swap drops the old ground while the new heightmap decodes";
    m_Held->Release(1);
    ASSERT_TRUE(AskUntilReady(swapped)) << service.GetHeightmapDecodeError(swapTarget);
    EXPECT_TRUE(service.CompareTiledTerrainConfig(config, swapped, std::nullopt).BaseChanged);
    EXPECT_TRUE(HoldsSamples(service.BuildTiledTerrainConfig(swapped, "", std::nullopt), Reloaded));

    // The asset reload lane's eviction, after the live file changed.
    ASSERT_EQ(WriteR16("live.r16", Reloaded), live);
    ASSERT_TRUE(service.EvictDecodedHeightmap(live));
    ASSERT_FALSE(service.IsTiledTerrainBaseReady(terrain));
    ASSERT_TRUE(m_Held->WaitForReads(3)) << "the changed file was not read again";
    EXPECT_FALSE(service.CompareTiledTerrainConfig(config, terrain, std::nullopt).BaseChanged)
        << "a reload drops the old ground while the new heights decode";
    m_Held->Release(2);
    ASSERT_TRUE(AskUntilReady(terrain)) << service.GetHeightmapDecodeError(live);
    EXPECT_TRUE(service.CompareTiledTerrainConfig(config, terrain, std::nullopt).BaseChanged);
    EXPECT_TRUE(HoldsSamples(service.BuildTiledTerrainConfig(terrain, "", std::nullopt), Reloaded));
}

// A heightmap that decodes holds the scene from ready to show, so the world does not show with no ground. Its
// end alone lets the scene go: no ask follows the release, as when the terrain is destroyed or another scene opens.
TEST_F(HeightmapDecodeJobTests, ADecodeHoldsTheSceneFromReadyToShowUntilItEnds)
{
    const GUID guid = WriteR16("gated.r16", Ramp);
    ASSERT_FALSE(guid.IsNull());
    ASSERT_FALSE(TerrainECS::TerrainService::Get().IsTiledTerrainBaseReady(HeightmapTerrain(guid)));
    ASSERT_TRUE(m_Held->WaitForReads(1));
    EXPECT_TRUE(HeightmapGateHolds()) << "the scene can show while its heightmap is read";
    EXPECT_FALSE(Tracker().IsReadyToShow());

    m_Held->Release(0);
    EXPECT_TRUE(WaitUntilHeightmapGateClears()) << Tracker().Describe();
    EXPECT_TRUE(Tracker().IsReadyToShow()) << Tracker().Describe();
}

// A heightmap whose file is gone when it is read holds the scene only until its read fails.
TEST_F(HeightmapDecodeJobTests, AHeightmapWhoseReadFailsLetsTheSceneShow)
{
    const GUID guid = WriteR16("vanished.r16", Ramp);
    ASSERT_FALSE(guid.IsNull());
    ASSERT_TRUE(std::filesystem::remove(s_Root / "vanished.r16"));
    auto& service = TerrainECS::TerrainService::Get();
    const Components::Terrain terrain = HeightmapTerrain(guid);
    ASSERT_FALSE(service.IsTiledTerrainBaseReady(terrain));
    ASSERT_TRUE(m_Held->WaitForReads(1));
    EXPECT_TRUE(HeightmapGateHolds());

    m_Held->Release(0);
    ASSERT_TRUE(AskUntilReady(terrain));
    EXPECT_FALSE(service.GetHeightmapDecodeError(guid).empty()) << "a missing file decoded";
    EXPECT_TRUE(WaitUntilHeightmapGateClears()) << Tracker().Describe();
}

// The scene unloads with the terrain service (the rendering loop's shutdown) while the read is held. The read
// ends into storage its job holds, and a service made again reads the file again and builds its heights.
TEST_F(HeightmapDecodeJobTests, AServiceThatShutsDownWhileTheReadIsHeldLeavesNoReaderOfItsMemory)
{
    const GUID guid = WriteR16("unloaded.r16", Ramp);
    ASSERT_FALSE(guid.IsNull());
    const Components::Terrain terrain = HeightmapTerrain(guid);

    ASSERT_FALSE(TerrainECS::TerrainService::Get().IsTiledTerrainBaseReady(terrain));
    ASSERT_TRUE(m_Held->WaitForReads(1));
    TerrainECS::TerrainService::Shutdown();
    EXPECT_FALSE(HeightmapGateHolds()) << "a service that shut down holds the scene";
    m_Held->Release(0);
    ASSERT_TRUE(m_Held->WaitForReturn(0)) << "the held read did not end";

    TerrainECS::TerrainService::Initialize();
    auto& service = TerrainECS::TerrainService::Get();
    ASSERT_FALSE(service.IsTiledTerrainBaseReady(terrain)) << "a new service holds the old service's decode";
    ASSERT_TRUE(m_Held->WaitForReads(2));
    m_Held->Release(1);
    ASSERT_TRUE(AskUntilReady(terrain)) << service.GetHeightmapDecodeError(guid);
    EXPECT_TRUE(HoldsSamples(service.BuildTiledTerrainConfig(terrain, "", std::nullopt), Ramp));
}

// A decode whose field does not fit in memory ends as a decode error that names the memory it needs and the fix,
// and the scene is not held. The inline job system runs the read and the decode in Start, while the fault is armed.
TEST(RawHeightmapDecodesTests, ADecodeThatRunsOutOfMemoryEndsAsADecodeErrorAndLetsTheSceneShow)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    // 31 x 31 samples: no other request on the path asks for the field's 3,844 bytes. Below 4,096 bytes, because
    // MSVC adds alignment bytes to a larger vector request, which the fault then does not match.
    constexpr uint32 kOddSide = 31;
    constexpr std::size_t kSampleCount = static_cast<std::size_t>(kOddSide) * kOddSide;
    const std::filesystem::path folder = TestUtils::MakeUniqueTempDirectory("heightmap_decode_oom");
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "oom.r16";
    {
        const std::vector<uint16> samples(kSampleCount, 0);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(samples.data()),
                  static_cast<std::streamsize>(samples.size() * sizeof(uint16)));
    }
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileSystem::FileReadQueue reads(pool);
    SceneLoadTracker tracker;
    TerrainECS::RawHeightmapDecodes decodes;
    decodes.ReportLoadingWork(tracker);
    const GUID guid = GUID::Generate();

    std::uint32_t denied = 0;
    {
        Memory::Testing::ScopedAllocationFault fault{kSampleCount * sizeof(float32), 1,
                                                     Memory::Testing::FaultRepeat::Once};
        decodes.Start(guid, reads, path, sizeof(uint16), 0, 0);
        denied = fault.DeniedCount();
    }

    EXPECT_EQ(denied, 1u) << "the field's request was not denied";
    const std::optional<TerrainECS::RawHeightmapDecode> decode = decodes.TakeEnded(guid);
    ASSERT_TRUE(decode.has_value()) << "a decode that ran out of memory never ended";
    EXPECT_TRUE(decode->Heightfield.IsEmpty());
    EXPECT_NE(decode->Error.find("(0.0 MiB for 961 samples) does not fit in free memory; use a heightmap with fewer "
                                 "samples, or free memory and start the program again"),
              std::string::npos)
        << decode->Error;
    EXPECT_FALSE(HeightmapRowHoldsReady(tracker)) << tracker.Describe();

    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
}

} // namespace
