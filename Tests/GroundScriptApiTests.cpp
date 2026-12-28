// The Ground script API (TerrainECS/GroundScriptApi.h) on streamed terrains with no device: the height is exact or it
// is no height, a place that nobody looks at loads its page because of the question, one page serves every place on
// it, a page stays between two questions and goes after them, more places than the table holds get their heights in
// turn, and no answer makes a script wait for ever.

#include "TerrainECS/AskedHeightPages.h"
#include "TerrainECS/GroundScriptApi.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainHeightPageDriver.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "PagedTiledTerrain.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/Height/HeightStoreCache.h"
#include "PageStreaming/PageStore/PageStoreReader.h"
#include "TerrainPagedField.h"
#include "TerrainTestService.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::TerrainECS;
using Script::GroundHeight;
using Script::GroundHeightState;
using Script::TryGetHeight;
namespace Fixtures = GameEngine::TerrainECS::Test; // inside a gtest fixture, `Test` names its base

namespace
{

constexpr float32 kSize = 2048.0f;
constexpr float32 kHeightScale = 4.0f;
constexpr float32 kFrameSeconds = 1.0f / 60.0f;
// A page that nothing holds up lands in a few frames; a wait of this many frames has no end.
constexpr uint32 kMostFrames = 2000;
constexpr float64 kPageMeters = PageStreaming::kPageOwnedSamples;
const Mathematics::Vector3 kCamera(100.0f, 30.0f, 100.0f);
// On a page that no camera keeps.
const Mathematics::WorldPosition kFarPlace{1500.25, 700.0, 1300.75};

ECS::EntityHandle AddTerrain(ECS::World& world, const Components::Terrain& terrain,
                             const Mathematics::WorldPosition& position)
{
    Components::WorldTransform transform;
    transform.Position = position;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, terrain);
    world.AddComponentImmediate(entity, transform);
    return entity;
}

GroundHeightState AskState(ECS::World& world, const Mathematics::WorldPosition& place)
{
    GroundHeight ground;
    const bool isReady = TryGetHeight(world, place, ground);
    EXPECT_EQ(isReady, ground.State == GroundHeightState::Ready);
    if (ground.State != GroundHeightState::Ready)
    {
        EXPECT_EQ(ground.Height, 0.0f) << "an answer without the height carries one";
        EXPECT_EQ(ground.Point, Mathematics::WorldPosition{});
    }
    return ground.State;
}

// A 2 km noise terrain on [0, kSize] whose pages stream around one camera near its corner.
class GroundScriptApiTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Paged = Fixtures::CreatePagedTiledTerrain(Service(), kSize, kSize, kHeightScale);
        m_Paged.Request.GpuPages = false; // only the CPU windows and the questions want level 0
        Service().SetHeightModifiersPresent(false); // most tests run no modifier system
    }

    void StreamTheCamera()
    {
        AddTerrain(m_World, m_Paged.Component, {0.5 * kSize, 0.0, 0.5 * kSize});
        ASSERT_TRUE(Fixtures::StreamPagesUntilTheCameraPageLands(Service(), m_Paged, kCamera));
    }

    // One frame of the terrain's pages, and time for its loads.
    void RunFrame(float32 seconds = kFrameSeconds)
    {
        const Mathematics::WorldPosition eye = Mathematics::WorldPosition::FromVector3(kCamera);
        TerrainPages& pages = Service().GetTerrainPages();
        pages.Request(m_Paged.Request, {&eye, 1}, PageLevelView{});
        pages.Update(m_Frame++, seconds, false, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // The same as the extraction does it, with no camera: the page driver picks the source and the overlay.
    void RunDriverFrame()
    {
        TiledTerrainData& tiled = *Service().GetTiledTerrainData(m_Paged.Tiled);
        RequestTiledTerrainPages(Service(), nullptr, tiled, ComputeTiledRenderExtent(tiled.Config),
                                 TerrainHandle{m_Paged.Request.Terrain, m_Paged.Request.TerrainGeneration}, "terrain",
                                 0.0f, kHeightScale, 8.0f, {}, {}, 0.0f);
        Service().GetTerrainPages().Update(m_Frame++, kFrameSeconds, false, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Asks on each frame, as a script does, until the answer is not Loading.
    GroundHeightState AskUntilItEnds(const Mathematics::WorldPosition& place)
    {
        GroundHeightState state = AskState(m_World, place);
        for (uint32 frame = 0; frame < kMostFrames && state == GroundHeightState::Loading; ++frame)
        {
            RunFrame();
            state = AskState(m_World, place);
        }
        return state;
    }

    // The level-0 pages of the terrain that are on the CPU.
    uint32 FinestPagesOnCpu()
    {
        const PageStreaming::PageResidencyManager& residency = Service().GetTerrainPages().Residency();
        uint32 count = 0;
        const uint32 pagesPerSide = static_cast<uint32>(kSize / kPageMeters) + 1u;
        for (uint32 z = 0; z < pagesPerSide; ++z)
            for (uint32 x = 0; x < pagesPerSide; ++x)
                count += residency.Bytes(kStream, PageStreaming::PageAddress{0, 0, x, z}) != nullptr ? 1u : 0u;
        return count;
    }

    static TerrainService& Service() { return TerrainService::Get(); }

    static constexpr uint32 kStream = 1; // the first stream of a new TerrainPages

    TestUtils::ScopedTerrainService m_Service;
    ECS::World m_World;
    Fixtures::PagedTiledTerrain m_Paged;
    uint64 m_Frame = 100000; // past the frames of StreamPagesUntilTheCameraPageLands
};

} // namespace

TEST_F(GroundScriptApiTest, APlaceWhosePageIsThereHasItsHeightAtOnce)
{
    StreamTheCamera();
    const Mathematics::WorldPosition place{100.5, 900.0, 100.25};
    SurfaceHeightSample exact;
    ASSERT_TRUE(ResolveSurfaceHeightQuery(m_World, place).SampleHeight(place, SurfaceHeightPolicy::RequireFinest, exact));
    GroundHeight ground;
    ASSERT_TRUE(TryGetHeight(m_World, place, ground));
    EXPECT_EQ(ground.State, GroundHeightState::Ready);
    EXPECT_EQ(ground.Height, exact.Height);
    EXPECT_EQ(ground.Point, (Mathematics::WorldPosition{place.X, exact.Height, place.Z}));
}

TEST_F(GroundScriptApiTest, APlaceThatNobodyLooksAtLoadsItsPageBecauseOfTheQuestion)
{
    StreamTheCamera();
    SurfaceHeightSample coarse;
    ASSERT_TRUE(ResolveSurfaceHeightQuery(m_World, kFarPlace)
                    .SampleHeight(kFarPlace, SurfaceHeightPolicy::AcceptCoarse, coarse));
    ASSERT_EQ(coarse.Detail, SurfaceHeightDetail::Coarse) << "the page is there: the case is void";
    for (uint32 frame = 0; frame < 10; ++frame)
        RunFrame();
    ASSERT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Loading) << "the page came with no question";
    ASSERT_EQ(AskUntilItEnds(kFarPlace), GroundHeightState::Ready);
    GroundHeight ground;
    ASSERT_TRUE(TryGetHeight(m_World, kFarPlace, ground));
    SurfaceHeightSample exact;
    ASSERT_TRUE(ResolveSurfaceHeightQuery(m_World, kFarPlace)
                    .SampleHeight(kFarPlace, SurfaceHeightPolicy::RequireFinest, exact));
    EXPECT_EQ(ground.Height, exact.Height);
}

TEST_F(GroundScriptApiTest, AHundredPlacesOnOnePageLoadThatPageAndNoOther)
{
    StreamTheCamera();
    for (uint32 frame = 0; frame < 10; ++frame)
        RunFrame();
    const uint32 before = FinestPagesOnCpu();
    std::vector<Mathematics::WorldPosition> places;
    for (uint32 index = 0; index < 100; ++index)
        places.push_back({10.0 * kPageMeters + 10.0 * (index % 10u) + 5.0, 0.0,
                          9.0 * kPageMeters + 10.0 * (index / 10u) + 5.0});
    for (const Mathematics::WorldPosition& place : places)
        EXPECT_EQ(AskState(m_World, place), GroundHeightState::Loading);
    ASSERT_EQ(AskUntilItEnds(places.front()), GroundHeightState::Ready);
    for (const Mathematics::WorldPosition& place : places)
        EXPECT_EQ(AskState(m_World, place), GroundHeightState::Ready);
    EXPECT_EQ(FinestPagesOnCpu(), before + 1u);
}

// Twice as many pages as the table holds, each asked for until it answers. They all answer long before the first
// pages pass their keep time, so a page that has answered gives its place to one that waits.
TEST_F(GroundScriptApiTest, MorePagesThanTheTableHoldsAnswerInTurn)
{
    StreamTheCamera();
    std::vector<Mathematics::WorldPosition> waiting;
    for (uint32 z = 0; z < 16u; ++z)
        for (uint32 x = 0; x < 16u; ++x)
            waiting.push_back({(x + 0.5) * kPageMeters, 0.0, (z + 0.5) * kPageMeters});
    ASSERT_GE(waiting.size(), 2u * AskedHeightPages::kMaxPages);
    // The frames take no time: no page goes because of its age.
    for (uint32 frame = 0; frame < kMostFrames && !waiting.empty(); ++frame)
    {
        std::erase_if(waiting, [this](const Mathematics::WorldPosition& place)
                      { return AskState(m_World, place) == GroundHeightState::Ready; });
        RunFrame(0.0f);
    }
    EXPECT_TRUE(waiting.empty()) << waiting.size() << " places wait for ever";
}

TEST_F(GroundScriptApiTest, OutsideTheTerrainAndAtNoRealPlaceThereIsNoGroundAndNoLogLine)
{
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Trace);
        EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::NoGround) << "a world with no terrain";
        Logger::Log::Flush();
        capture.Clear();
    }
    StreamTheCamera();
    constexpr float64 kNan = std::numeric_limits<float64>::quiet_NaN();
    constexpr float64 kInfinity = std::numeric_limits<float64>::infinity();
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Trace);
    for (const Mathematics::WorldPosition& place :
         {Mathematics::WorldPosition{-1.0, 0.0, 100.0}, Mathematics::WorldPosition{100.0, 0.0, kSize + 1.0},
          Mathematics::WorldPosition{kNan, 0.0, 100.0}, Mathematics::WorldPosition{100.0, kNan, 100.0},
          Mathematics::WorldPosition{100.0, 0.0, kInfinity}, Mathematics::WorldPosition{-kInfinity, 0.0, 100.0}})
        EXPECT_EQ(AskState(m_World, place), GroundHeightState::NoGround)
            << place.X << ", " << place.Y << ", " << place.Z;
    Logger::Log::Flush();
    EXPECT_TRUE(lines.empty()) << lines.front();
}

// The terrain's data comes some frames after its entity. Until then a script waits, also where a planet covers the
// same place.
TEST_F(GroundScriptApiTest, ATerrainThatStillLoadsIsOnItsWay)
{
    Components::Terrain unloaded;
    unloaded.SizeX = kSize;
    unloaded.SizeZ = kSize;
    AddTerrain(m_World, unloaded, {0.5 * kSize, 0.0, 0.5 * kSize});
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Loading);
    EXPECT_EQ(AskState(m_World, {-1.0, 0.0, 100.0}), GroundHeightState::NoGround);

    PlanetPagedRequest planet = Fixtures::FlatPlanetRequest(false);
    Components::Terrain sphere;
    sphere.Domain = Components::TerrainDomain::Spherical;
    sphere.PlanetRadius = static_cast<float32>(planet.Shape.ReferenceRadius);
    planet.Center = {0.0, -5000.0, 0.0};
    planet.Planet = AddTerrain(m_World, sphere, planet.Center);
    TerrainPages& pages = Service().GetTerrainPages();
    const auto askUntilItEnds = [&](const Mathematics::WorldPosition& place)
    {
        GroundHeightState state = GroundHeightState::Loading;
        for (uint32 frame = 0; frame < kMostFrames && state == GroundHeightState::Loading; ++frame)
        {
            pages.RequestPlanet(planet, {}, PageLevelView{});
            pages.Update(++m_Frame, kFrameSeconds, false, 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            state = AskState(m_World, place);
        }
        return state;
    };
    // Two meters apart on one page of the planet, on the two sides of the flat terrain's edge.
    ASSERT_EQ(askUntilItEnds({-1.0, 0.0, 100.0}), GroundHeightState::Ready) << "the planet does not answer";
    EXPECT_EQ(AskState(m_World, {1.0, 0.0, 100.0}), GroundHeightState::Loading)
        << "the planet answers for the terrain that still loads";
}

// The extraction refuses such a terrain on each frame, so its heights never come.
TEST_F(GroundScriptApiTest, ATerrainRefusedForItsSizeIsNoGround)
{
    Components::Terrain refused;
    refused.SizeX = 1.0e7f;
    refused.SizeZ = 1.0e7f;
    AddTerrain(m_World, refused, {0.0, 0.0, 0.0});
    ASSERT_EQ(AskState(m_World, kFarPlace), GroundHeightState::NoGround);
    Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    GroundHeight ground;
    TryGetHeight(m_World, kFarPlace, ground);
    EXPECT_EQ(allocations.Count(), 0u);
}

// The modifiers of a streamed terrain come onto its pages after the first pages are there, or never when they are
// refused. The heights of the pages are not the ground until then.
TEST_F(GroundScriptApiTest, AHeightWithoutTheModifiersOfTheTerrainIsNoAnswer)
{
    constexpr float32 kFlattened = 30.0f; // above each height of the noise
    EnableTerrainModifierLifecycleEvents(m_World);
    AddTerrain(m_World, m_Paged.Component, {0.5 * kSize, 0.0, 0.5 * kSize});
    Components::TerrainModifierVolume volume;
    volume.Radius = 25.0f;
    Components::TerrainFlattenEffect flatten;
    flatten.UseVolumeHeight = false;
    flatten.TargetHeight = kFlattened;
    Components::WorldTransform transform;
    transform.Position = kFarPlace;
    const ECS::EntityHandle modifier = m_World.CreateEntity();
    m_World.AddComponentImmediate(modifier, volume);
    m_World.AddComponentImmediate(modifier, flatten);
    m_World.AddComponentImmediate(modifier, transform);

    TerrainModifierSystem modifiers;
    modifiers.Update(m_World, kFrameSeconds); // the terrain has no pages, so nothing is baked for them
    const TerrainHandle terrain{m_Paged.Request.Terrain, m_Paged.Request.TerrainGeneration};
    const PageStreaming::PageAddress page{0, 0, static_cast<uint32>(kFarPlace.X / kPageMeters),
                                          static_cast<uint32>(kFarPlace.Z / kPageMeters)};
    const auto isOnCpu = [&]
    { return Service().GetTerrainPages().LoadProgress(terrain, page).State == PageStreaming::PageLoadState::OnCpu; };
    for (uint32 frame = 0; frame < kMostFrames && !isOnCpu(); ++frame)
    {
        RunDriverFrame();
        ASSERT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Loading);
    }
    ASSERT_TRUE(isOnCpu());

    modifiers.Update(m_World, kFrameSeconds);
    RunDriverFrame();
    GroundHeight ground;
    ASSERT_TRUE(TryGetHeight(m_World, kFarPlace, ground));
    EXPECT_NEAR(ground.Height, kFlattened, 0.01f);

    TiledTerrainData& tiled = *Service().GetTiledTerrainData(m_Paged.Tiled);
    tiled.PageOverlayCurrent = false;
    tiled.PageOverlayOffGrid = true; // the pages lie on another grid than the modifiers
    modifiers.Update(m_World, kFrameSeconds);
    ASSERT_TRUE(tiled.PageOverlayRefusedOffGrid);
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Failed);
}

// Scripts run before the transform hierarchy, so in the first frame of a terrain its world pose is still the origin.
TEST_F(GroundScriptApiTest, ATerrainWithNoWorldPoseYetIsOnItsWayAtEachPlace)
{
    const auto addUnplaced = [](ECS::World& world, const Components::Terrain& terrain,
                                const Mathematics::WorldPosition& position)
    {
        Components::Transform transform;
        transform.Position = position;
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, transform);
        world.AddComponentImmediate(entity, terrain);
        const auto* pose = world.GetComponent<Components::WorldTransform>(entity);
        ASSERT_NE(pose, nullptr);
        ASSERT_FALSE(pose->HoldsPose(true)) << "the case is void";
    };
    const auto runHierarchy = [](ECS::World& world)
    {
        Engine::Renderer::TransformHierarchySystem hierarchy;
        hierarchy.Update(world, kFrameSeconds);
    };
    Components::Terrain flat;
    flat.SizeX = kSize;
    flat.SizeZ = kSize;
    const Mathematics::WorldPosition beside{-1.0, 0.0, 100.0};
    ASSERT_NO_FATAL_FAILURE(addUnplaced(m_World, flat, {0.5 * kSize, 0.0, 0.5 * kSize}));
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Loading);
    EXPECT_EQ(AskState(m_World, beside), GroundHeightState::Loading);
    runHierarchy(m_World);
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Loading);
    EXPECT_EQ(AskState(m_World, beside), GroundHeightState::NoGround);

    // The place is the center of the planet while the planet has no world pose, and a center has no ground.
    Components::Terrain sphere;
    sphere.Domain = Components::TerrainDomain::Spherical;
    sphere.PlanetRadius = 2000.0f;
    ECS::World space;
    ASSERT_NO_FATAL_FAILURE(addUnplaced(space, sphere, {0.0, -2000.0, 0.0}));
    EXPECT_EQ(AskState(space, {0.0, 0.0, 0.0}), GroundHeightState::Loading);
    runHierarchy(space);
    EXPECT_EQ(AskState(space, {0.0, 0.0, 0.0}), GroundHeightState::Loading);
    EXPECT_EQ(AskState(space, {0.0, -2000.0, 0.0}), GroundHeightState::NoGround);
}

TEST_F(GroundScriptApiTest, WhereTheFinestPageDoesNotExistTheFinestOneThatDoesAnswers)
{
    PageStreaming::GeneratedHeightLattice lattice;
    lattice.Source = PageStreaming::GeneratedHeightSource::Function;
    lattice.FunctionRow = Fixtures::FlatHeightsWithNoFinestPageInTheEast;
    const TiledTerrainData* tiled = Service().GetTiledTerrainData(m_Paged.Tiled);
    lattice.TerrainOriginX = tiled->Corner().Float32X();
    lattice.TerrainOriginZ = tiled->Corner().Float32Z();
    lattice.TileWorldSize = tiled->Config.TileWorldSize;
    lattice.TileSamples = tiled->Config.TileConfig.HeightmapWidth;
    lattice.TilesX = tiled->Config.TilesPerAxisX;
    lattice.TilesZ = tiled->Config.TilesPerAxisZ;
    m_Paged.Request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    StreamTheCamera();
    const Mathematics::WorldPosition east{Fixtures::kNoFinestPageFromX + 300.0, 0.0, 1000.0};
    ASSERT_EQ(AskUntilItEnds(east), GroundHeightState::Ready);
    SurfaceHeightSample sample;
    ASSERT_TRUE(ResolveSurfaceHeightQuery(m_World, east).SampleHeight(east, SurfaceHeightPolicy::RequireFinest, sample));
    EXPECT_GT(sample.Level, 0u) << "the finest page exists: the case is void";
}

TEST_F(GroundScriptApiTest, APageThatCannotBeReadEndsTheWait)
{
    const TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("ground_script_api"));
    const uint32 samples = static_cast<uint32>(kSize) + 1u;
    const std::filesystem::path heightmap = dir.Path() / "relief.r32";
    {
        const std::vector<float32> heights(static_cast<std::size_t>(samples) * samples, 0.5f);
        std::ofstream out(heightmap, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(heights.data()), static_cast<std::streamsize>(heights.size() * 4u));
    }
    const PageStreaming::HeightStoreCache stores(dir.Path() / "TerrainPages");
    const PageStreaming::HeightStoreCache::Result store =
        stores.Ensure(GUID::Generate(), heightmap, samples, samples, nullptr, nullptr);
    ASSERT_EQ(store.Error, "");
    auto reader = std::make_shared<PageStreaming::PageStoreReader>();
    ASSERT_EQ(reader->Open(store.Store, PageStreaming::PageFieldKind::Height), "");
    m_Paged.Request.Source = PageStreaming::PageSource{reader, nullptr};
    StreamTheCamera();
    std::error_code error;
    std::filesystem::resize_file(store.Store, 64, error); // each read past the header fails
    ASSERT_FALSE(error) << error.message();
    EXPECT_EQ(AskUntilItEnds(kFarPlace), GroundHeightState::Failed);
}

// A heightmap that did not decode: the driver finds no source for the pages, and none is on its way.
TEST_F(GroundScriptApiTest, ATerrainWhoseHeightmapDidNotDecodeEndsTheWait)
{
    AddTerrain(m_World, m_Paged.Component, {0.5 * kSize, 0.0, 0.5 * kSize});
    TiledTerrainData* tiled = Service().GetTiledTerrainData(m_Paged.Tiled);
    tiled->Config.Base = {};
    tiled->Config.Base.Source = Components::TerrainBaseSource::HeightmapAsset;
    tiled->Config.Base.HeightmapGuid = GUID::Generate();
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Loading) << "no frame of the terrain has run";
    tiled->Config.Base.Heightmap = std::make_shared<const Terrain::HeightfieldData>(33, 33);
    RunDriverFrame();
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Loading)
        << "its decode is replaced and comes with the next one";
    tiled->Config.Base.Heightmap = nullptr;
    RunDriverFrame();
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Failed);
}

// A planet with a slope along X, whose center is far from the origin. No camera is near the place.
TEST_F(GroundScriptApiTest, OnAPlanetThePointLiesOnTheGroundUnderThePlace)
{
    constexpr float32 kSlope = 25.0f;
    PlanetPagedRequest planet = Fixtures::FlatPlanetRequest(false);
    PageStreaming::GeneratedPlanetLattice lattice;
    lattice.ReferenceRadius = planet.Shape.ReferenceRadius;
    lattice.FaceSamples = planet.Shape.FaceSamples;
    lattice.HeightRow = [](std::span<const Mathematics::Vector3> directions, float32, std::span<float32> outHeights)
    {
        for (std::size_t index = 0; index < directions.size(); ++index)
            outHeights[index] = kSlope * directions[index].Normalize().x;
    };
    lattice.HeightRange = [](const Mathematics::Vector3&, float32, float32)
    { return PageStreaming::PageHeightRange{-kSlope, kSlope}; };
    planet.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    planet.Center = {1.0e6, 0.0, 0.0};
    Components::Terrain sphere;
    sphere.Domain = Components::TerrainDomain::Spherical;
    sphere.PlanetRadius = static_cast<float32>(lattice.ReferenceRadius);
    planet.Planet = AddTerrain(m_World, sphere, planet.Center);
    EXPECT_EQ(AskState(m_World, {0.0, 0.0, 0.0}), GroundHeightState::Loading) << "its pages have not started";

    const Mathematics::Vector3F64 direction = Mathematics::Vector3F64(0.6, 0.64, 0.48);
    const Mathematics::WorldPosition place = planet.Center + direction * 2500.0;
    TerrainPages& pages = Service().GetTerrainPages();
    GroundHeight ground;
    for (uint32 frame = 1; frame < kMostFrames && !TryGetHeight(m_World, place, ground); ++frame)
    {
        ASSERT_EQ(ground.State, GroundHeightState::Loading);
        pages.RequestPlanet(planet, {}, PageLevelView{});
        pages.Update(frame, kFrameSeconds, false, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(ground.State, GroundHeightState::Ready);
    EXPECT_NEAR(ground.Height, kSlope * direction.X, 0.01);
    const Mathematics::Vector3F64 onGround = ground.Point.ExactOffsetFrom(planet.Center);
    EXPECT_NEAR(onGround.Length(), lattice.ReferenceRadius + ground.Height, 1.0e-6);
    EXPECT_NEAR((onGround * (1.0 / onGround.Length()) - direction).Length(), 0.0, 1.0e-9);
    EXPECT_EQ(AskState(m_World, planet.Center), GroundHeightState::NoGround) << "the center has no direction";
}

// A planet past the page store's size streams no pages: the log says how to repair it.
TEST_F(GroundScriptApiTest, APlanetThatCannotStreamEndsTheWait)
{
    Components::Terrain sphere;
    sphere.Domain = Components::TerrainDomain::Spherical;
    sphere.PlanetRadius = 1.0e9f;
    sphere.SamplesPerMeter = 4.0f;
    const ECS::EntityHandle planet = AddTerrain(m_World, sphere, {0.0, 0.0, 0.0});
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Loading);
    RequestPlanetHeightPages(Service(), nullptr, planet, {0.0, 0.0, 0.0}, kNoRenderTerrain, "planet", sphere,
                             Components::TerrainPlanetRelief{}, {}, {}, 0.0f);
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Failed);

    // It is repaired, it streams, and it stops for a time: its pages come again.
    PlanetPagedRequest repaired = Fixtures::FlatPlanetRequest(false);
    repaired.Planet = planet;
    TerrainPages& pages = Service().GetTerrainPages();
    pages.Update(++m_Frame, kFrameSeconds, false, 2);
    pages.RequestPlanet(repaired, {}, PageLevelView{});
    pages.Update(++m_Frame, kFrameSeconds, false, 2);
    pages.Update(++m_Frame, kFrameSeconds, false, 2);
    EXPECT_EQ(AskState(m_World, kFarPlace), GroundHeightState::Loading);
}

TEST_F(GroundScriptApiTest, AskingAllocatesNothingWhileTheHeightsLoadAndOnceTheyAreThere)
{
    StreamTheCamera();
    ASSERT_EQ(AskState(m_World, {-1.0, 0.0, 100.0}), GroundHeightState::NoGround); // the world's first query of terrains
    std::vector<Mathematics::WorldPosition> places;
    for (uint32 index = 0; index < 100; ++index)
        places.push_back({(index % 10u + 2.5) * kPageMeters, 0.0, (index / 10u + 2.5) * kPageMeters});
    GroundHeight ground;
    const auto countReady = [&]
    {
        uint32 ready = 0;
        for (const Mathematics::WorldPosition& place : places)
            ready += TryGetHeight(m_World, place, ground) ? 1u : 0u;
        return ready;
    };
    {
        Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        const uint32 ready = countReady();
        EXPECT_EQ(allocations.Count(), 0u);
        EXPECT_LT(ready, places.size()) << "every page is there: the case is void";
    }
    for (const Mathematics::WorldPosition& place : places)
        ASSERT_EQ(AskUntilItEnds(place), GroundHeightState::Ready);
    for (uint32 frame = 0; frame < 3; ++frame)
    {
        countReady();
        RunFrame();
    }
    Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    const uint32 ready = countReady();
    RunFrame();
    EXPECT_EQ(allocations.Count(), 0u) << "in the questions or in the terrain's frame that keeps their pages";
    EXPECT_EQ(ready, places.size());
}

// Pages past a CPU budget of one page: only what someone asks for stays.
TEST(AskedHeightPagesTest, APageStaysBetweenTwoQuestionsAndGoesAfterTheLastOne)
{
    constexpr uint64 kOnePage = static_cast<uint64>(PageStreaming::kPageSampleCount) * sizeof(float32);
    TerrainPages pages(nullptr, HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kOnePage, 4u},
                       DesktopSurfacePageProfile());
    const PagedTerrainRequest request = []
    {
        PagedTerrainRequest flat = Fixtures::FlatTileRequest(1025u);
        flat.GpuPages = false;
        return flat;
    }();
    const TerrainHandle terrain{request.Terrain, request.TerrainGeneration};
    const Mathematics::WorldPosition camera{10.0, 10.0, 10.0};
    const PageStreaming::PageAddress page{0, 0, 6, 6};
    uint64 frame = 1;
    pages.Update(frame++, kFrameSeconds, false, 2);
    const auto runFrame = [&](float32 seconds)
    {
        pages.Request(request, {&camera, 1}, PageLevelView{});
        pages.Update(frame++, seconds, false, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    const auto isOnCpu = [&]
    { return pages.LoadProgress(terrain, page).State == PageStreaming::PageLoadState::OnCpu; };
    runFrame(kFrameSeconds);
    ASSERT_FALSE(isOnCpu());
    for (uint32 wait = 0; wait < kMostFrames && !isOnCpu(); ++wait)
    {
        EXPECT_TRUE(pages.AskForPage(terrain, page).HoldsReader());
        runFrame(kFrameSeconds);
    }
    ASSERT_TRUE(isOnCpu());

    constexpr float32 kBetweenQuestions = 1.0f;
    constexpr uint32 kStepsPerQuestion = 4;
    for (uint32 question = 0; question < 10u; ++question)
    {
        EXPECT_FALSE(pages.AskForPage(terrain, page).HoldsReader());
        for (uint32 step = 0; step < kStepsPerQuestion; ++step)
        {
            runFrame(kBetweenQuestions / kStepsPerQuestion);
            ASSERT_TRUE(isOnCpu()) << "the page went between two questions";
        }
    }
    float32 seconds = kBetweenQuestions;
    while (isOnCpu() && seconds < 10.0f * AskedHeightPages::kKeepSeconds)
    {
        runFrame(0.25f);
        seconds += 0.25f;
    }
    EXPECT_FALSE(isOnCpu()) << "a page stays that nobody asks for";
    EXPECT_GE(seconds, AskedHeightPages::kKeepSeconds);
    EXPECT_LE(seconds, AskedHeightPages::kKeepSeconds + 1.0f);
}

// The waiting pages of a terrain or a planet that is gone hold no place in a full table.
TEST(AskedHeightPagesTest, ATerrainOrAPlanetThatEndsGivesItsPlacesBack)
{
    TerrainPages pages(nullptr, kDesktopHeightPages, DesktopSurfacePageProfile());
    PagedTerrainRequest terrain = Fixtures::FlatTileRequest(2049u);
    terrain.GpuPages = false;
    const PlanetPagedRequest planet = Fixtures::FlatPlanetRequest(false);
    const TerrainHandle handle{terrain.Terrain, terrain.TerrainGeneration};
    constexpr uint32 kPagesPerSide = 12;
    ASSERT_GT((planet.Shape.FaceSamples - 2u) / PageStreaming::kPageOwnedSamples, kPagesPerSide - 2u);
    uint64 frame = 1;
    // The frames take no time: no page goes because of its age.
    const auto runTerrain = [&]
    {
        pages.Request(terrain, {}, PageLevelView{});
        pages.Update(frame++, 0.0f, false, 2);
    };
    const auto runPlanet = [&]
    {
        pages.RequestPlanet(planet, {}, PageLevelView{});
        pages.Update(frame++, 0.0f, false, 2);
    };
    const auto fillTable = [&](const auto& ground)
    {
        for (uint32 index = 0; index < AskedHeightPages::kMaxPages; ++index)
            pages.AskForPage(ground, PageStreaming::PageAddress{0, 0, index % kPagesPerSide, index / kPagesPerSide});
    };
    const auto lands = [&](const auto& ground, const auto& runFrame)
    {
        const PageStreaming::PageAddress page{0, 0, 0, 0};
        for (uint32 wait = 0; wait < kMostFrames; ++wait)
        {
            if (pages.AskForPage(ground, page).State == PageStreaming::PageLoadState::OnCpu)
                return true;
            runFrame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    pages.Update(frame++, 0.0f, false, 2);
    runTerrain();
    fillTable(handle);
    runPlanet();
    EXPECT_TRUE(lands(planet.Planet, runPlanet)) << "the terrain that is gone keeps the table full";
    fillTable(planet.Planet);
    runTerrain();
    EXPECT_TRUE(lands(handle, runTerrain)) << "the planet that is gone keeps the table full";
}

// The page that a script asked for lies outside the smaller source: the residency takes no such page.
TEST(AskedHeightPagesTest, ANewSourceOfATerrainOrAPlanetForgetsThePagesOfTheOldOne)
{
    TerrainPages pages(nullptr, kDesktopHeightPages, DesktopSurfacePageProfile());
    PagedTerrainRequest terrain = Fixtures::FlatTileRequest(1025u);
    PlanetPagedRequest planet = Fixtures::FlatPlanetRequest(false);
    terrain.GpuPages = false;
    uint64 frame = 1;
    pages.Update(frame++, kFrameSeconds, false, 2);
    const auto runFrames = [&](uint32 count)
    {
        for (uint32 index = 0; index < count; ++index)
        {
            pages.Request(terrain, {}, PageLevelView{});
            pages.RequestPlanet(planet, {}, PageLevelView{});
            pages.Update(frame++, kFrameSeconds, false, 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    runFrames(1);
    const TerrainHandle handle{terrain.Terrain, terrain.TerrainGeneration};
    const uint32 lastPlanetPage = (planet.Shape.FaceSamples - 2u) / PageStreaming::kPageOwnedSamples;
    EXPECT_TRUE(pages.AskForPage(handle, PageStreaming::PageAddress{0, 0, 7, 7}).HoldsReader());
    EXPECT_TRUE(pages.AskForPage(planet.Planet, PageStreaming::PageAddress{0, 0, lastPlanetPage, lastPlanetPage})
                    .HoldsReader());

    const PagedTerrainRequest smaller = Fixtures::FlatTileRequest(257u);
    terrain.Source = smaller.Source;
    terrain.Shape = smaller.Shape;
    ++terrain.SourceIdentity;
    const uint64 planetIdentity = planet.SourceIdentity + 1u;
    planet = Fixtures::FlatPlanetRequest(false, 500.0);
    planet.SourceIdentity = planetIdentity;
    ASSERT_LT(planet.Shape.FaceSamples, lastPlanetPage * PageStreaming::kPageOwnedSamples) << "the case is void";
    runFrames(100); // a page outside the pyramid stops the process here (PageResidencyManager::SetCpuEntry)
    EXPECT_EQ(pages.LoadProgress(handle, PageStreaming::PageAddress{0, 0, 0, 0}).State,
              PageStreaming::PageLoadState::OnCpu);
}
