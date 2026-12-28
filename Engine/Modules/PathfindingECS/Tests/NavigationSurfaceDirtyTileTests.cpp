// A baked mesh NavigationSurface's dirty queue: a terrain edit, a carving obstacle and MarkDirty each
// rebake exactly the tiles they touch whose content changed, a few an update, every other tile
// keeping its bytes; agents whose path crosses a rebaked tile replan.
#include "NavigationTestSurfaces.h"

#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"

#include "ECS/Component/ComponentRegistry.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/PathBuffer.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "TerrainECS/TerrainService.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;

namespace
{

namespace TE = GameEngine::TerrainECS;
using Components::NavigationBakePhase;
using Components::NavigationSurface;

using TileBytes = std::map<std::pair<int32, int32>, std::pair<std::vector<uint8>, uint64>>;

class NavigationSurfaceDirtyTileTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        TE::TerrainService::Initialize();
        NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
    }

    void TearDown() override
    {
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
        TE::TerrainService::Shutdown();
    }

    // Places `entity` at world (x, y, z).
    void PlaceAt(ECS::Entity& entity, float64 x, float64 y, float64 z)
    {
        Components::WorldTransform placed{};
        placed.Position = Mathematics::WorldPosition{x, y, z};
        placed.Version = 1u;
        entity.Set(placed);
        world->ProcessCommands();
    }

    // A mesh surface over the box of half size `extent` about the origin: tiles of 32 m from
    // (-extent, -extent).
    ECS::Entity CreateSurface(float32 extent)
    {
        auto entity = world->Create();
        NavigationSurface surface{};
        surface.FitBounds = false;
        surface.Extent = {extent, 20.0f, extent};
        entity.Set(surface);
        world->ProcessCommands();
        return entity;
    }

    // A static 1 m high box of half size halfX x halfZ about (x, z) on the ground: geometry the
    // surface does not watch, which a game reports with MarkDirty.
    void CreateCrate(float64 x, float64 z, float32 halfX, float32 halfZ, float32 halfY = 0.5f)
    {
        auto entity = world->Create();
        Components::PhysicsBody body{};
        body.motionType = Physics::MotionType::Static;
        entity.Set(body);
        entity.Set(Components::PhysicsCollider{});
        Components::BoxColliderShape box{};
        box.halfExtentsX = halfX;
        box.halfExtentsY = halfY;
        box.halfExtentsZ = halfZ;
        entity.Set(box);
        entity.Set(Components::Transform{});
        PlaceAt(entity, x, halfY, z);
    }

    // One update of the surface system this test keeps, as a frame runs it.
    void Update()
    {
        system.Update(*world, 1.0f / 60.0f);
        world->ProcessCommands();
    }

    void BakeAndSettle(ECS::Entity& surface)
    {
        for (int i = 0; i < 64; ++i)
        {
            Update();
            const NavigationSurface& state = *surface.Get<NavigationSurface>();
            if (state.BakePhase == NavigationBakePhase::Baked && state.TilesDirty == 0 && state.TilesBaking == 0)
                return;
        }
        FAIL() << Navigation::FormatBakeStatus(*surface.Get<NavigationSurface>());
    }

    Pathfinding::DetourNavMap& Mesh(ECS::Entity& surface)
    {
        return *ResolveNavigationSurfaceMesh(*world, *surface.Get<NavigationSurface>());
    }

    TileBytes Tiles(ECS::Entity& surface)
    {
        std::vector<Pathfinding::NavMeshTileData> tiles;
        Mesh(surface).CopyTiles(tiles);
        TileBytes out;
        for (const auto& tile : tiles)
            out[{tile.Key.X, tile.Key.Z}] = {tile.Data, tile.ContentHash};
        return out;
    }

    // The tiles whose bytes or hash differ between the two copies.
    static std::vector<std::pair<int32, int32>> Changed(const TileBytes& before, const TileBytes& after)
    {
        std::vector<std::pair<int32, int32>> changed;
        for (const auto& [key, tile] : after)
        {
            const auto old = before.find(key);
            if (old == before.end() || old->second != tile)
                changed.push_back(key);
        }
        return changed;
    }

    using Keys = std::vector<std::pair<int32, int32>>;

    std::unique_ptr<ECS::World> world;
    NavigationSurfaceSystem system;
};

} // namespace

// Raising the ground under (0, 0) changes tile (1, 1) and no other: only it rebakes.
TEST_F(NavigationSurfaceDirtyTileTest, ATerrainEditRebakesExactlyItsTiles)
{
    TE::TerrainData* terrain = Testing::CreateFlatTerrain(*world);
    auto surface = CreateSurface(48.0f);
    BakeAndSettle(surface);
    const TileBytes before = Tiles(surface);
    const uint32 builtBefore = surface.Get<NavigationSurface>()->TilesBuilt;

    // Samples 60 to 68 are world -4 to 4 m on the 1 m lattice from -64.
    for (uint32 z = 60; z <= 68; ++z)
        for (uint32 x = 60; x <= 68; ++x)
            terrain->Heightfield.SetSample(x, z, 0.1f);
    terrain->MarkRegionDirty(60, 60, 69, 69);
    Update();

    EXPECT_EQ(surface.Get<NavigationSurface>()->TilesBuilt - builtBefore, 1u);
    EXPECT_EQ(Changed(before, Tiles(surface)), (Keys{{1, 1}}));
}

// A heightfield marked dirty without a height changing, as a terrain re-provision or a tile's
// modifier bake does, queues the tiles under it; each one's hash matches the tile it holds, so none
// is rebuilt or replaced.
TEST_F(NavigationSurfaceDirtyTileTest, ADirtyTileWhoseContentDidNotChangeIsNotRebuilt)
{
    TE::TerrainData* terrain = Testing::CreateFlatTerrain(*world);
    auto surface = CreateSurface(48.0f);
    BakeAndSettle(surface);
    const NavigationSurface start = *surface.Get<NavigationSurface>();

    terrain->MarkFullDirty();
    Update(); // 8 of the 9 tiles, the cap
    Update();

    const NavigationSurface& state = *surface.Get<NavigationSurface>();
    EXPECT_EQ(state.TilesBuilt, start.TilesBuilt);
    EXPECT_EQ(state.BakeVersion, start.BakeVersion);
    EXPECT_EQ(state.TilesDirty, 0u);
}

// A carving obstacle added on a baked surface cuts its cylinder out in the update that sees it, and
// leaves every other tile as it was.
TEST_F(NavigationSurfaceDirtyTileTest, ACarvingObstacleCutsWithinOneApply)
{
    Testing::CreateGroundPlane(*world);
    auto surface = CreateSurface(48.0f);
    BakeAndSettle(surface);
    ASSERT_TRUE(Mesh(surface).IsPointNavigable({0.0f, 0.0f, 0.0f}, 0.5f));
    const TileBytes before = Tiles(surface);

    auto obstacle = world->Create();
    obstacle.Set(Components::NavigationObstacle{1.5f, 2.0f, true});
    PlaceAt(obstacle, 0.0, 0.0, 0.0);
    Update();

    EXPECT_FALSE(Mesh(surface).IsPointNavigable({0.0f, 0.0f, 0.0f}, 0.5f));
    EXPECT_TRUE(Mesh(surface).IsPointNavigable({6.0f, 0.0f, 0.0f}, 0.5f));
    EXPECT_EQ(Changed(before, Tiles(surface)), (Keys{{1, 1}}));
}

// The bake cuts a carve in the chart's frame. So the same ground and carve give the same tile bytes
// with the surface at the origin and 300 km out, where two adjacent 32-bit values are 31.25 mm apart.
TEST_F(NavigationSurfaceDirtyTileTest, ACarveCutsTheSameTileBytesAtTheOriginAnd300KilometersOut)
{
    constexpr float64 kFar = 300000.0;
    // A center on the 1/32 m grid, which a 32-bit world value holds exactly 300 km out. With this
    // center and radius, cell centers lie within 15.6 mm of the polygon's edges.
    constexpr float64 kCarveX = 3.5625;
    constexpr float64 kCarveZ = -1.5;
    constexpr float32 kCarveRadius = 7.1f;
    std::vector<TileBytes> carved;
    for (const float64 offset : {0.0, kFar})
    {
        auto ground = Testing::CreateGroundPlane(*world);
        PlaceAt(ground, offset, 0.0, offset);
        auto surface = CreateSurface(48.0f);
        PlaceAt(surface, offset, 0.0, offset);
        BakeAndSettle(surface);

        auto obstacle = world->Create();
        obstacle.Set(Components::NavigationObstacle{kCarveRadius, 2.0f, true});
        PlaceAt(obstacle, offset + kCarveX, 0.0, offset + kCarveZ);
        BakeAndSettle(surface);
        EXPECT_FALSE(Mesh(surface).IsPointNavigable({offset + kCarveX, 0.0, offset + kCarveZ}, 0.5f));
        EXPECT_FALSE(Mesh(surface).IsPointNavigable({offset + kCarveX, 0.0, offset + kCarveZ - 5.0}, 0.5f));
        carved.push_back(Tiles(surface));
    }

    ASSERT_EQ(carved[0].size(), carved[1].size());
    for (const auto& [key, tile] : carved[0])
    {
        const auto far = carved[1].find(key);
        ASSERT_NE(far, carved[1].end());
        EXPECT_EQ(tile.first, far->second.first) << "tile " << key.first << ", " << key.second;
    }
}

// A carve moved by 5 mm rebakes the tiles under it, 300 km out as at the origin: there a 32-bit world
// value of its center, 31.25 mm from the next one, would not move.
TEST_F(NavigationSurfaceDirtyTileTest, ACarveMoved5Millimeters300KilometersOutRebakesItsTiles)
{
    constexpr float64 kFar = 300000.0;
    constexpr float64 kCarveX = 3.5625;
    constexpr float64 kCarveZ = -1.5;
    std::vector<uint32> rebuilt;
    for (const float64 offset : {0.0, kFar})
    {
        auto ground = Testing::CreateGroundPlane(*world);
        PlaceAt(ground, offset, 0.0, offset);
        auto surface = CreateSurface(48.0f);
        PlaceAt(surface, offset, 0.0, offset);
        auto obstacle = world->Create();
        obstacle.Set(Components::NavigationObstacle{2.0f, 2.0f, true});
        PlaceAt(obstacle, offset + kCarveX, 0.0, offset + kCarveZ);
        BakeAndSettle(surface);
        const uint32 builtBefore = surface.Get<NavigationSurface>()->TilesBuilt;

        PlaceAt(obstacle, offset + kCarveX + 0.005, 0.0, offset + kCarveZ);
        BakeAndSettle(surface);
        rebuilt.push_back(surface.Get<NavigationSurface>()->TilesBuilt - builtBefore);
    }
    EXPECT_GT(rebuilt[0], 0u);
    EXPECT_EQ(rebuilt[0], rebuilt[1]);
}

// The bake reads a collider in the chart's frame. So the same ground and box give the same tile bytes
// and content hashes with the surface at the origin and 300 km out, where two adjacent 32-bit values
// are 31.25 mm apart.
TEST_F(NavigationSurfaceDirtyTileTest, ABoxColliderBakesTheSameTilesAtTheOriginAnd300KilometersOut)
{
    // 6.8 mm short of 300 km, so no 32-bit world value holds the surface's corner there.
    constexpr float64 kFar = 300000.0 - 7.0 / 1024.0;
    // The box's +X face is at chart-local X 51 m + 2.9 mm: just past a cell boundary of the 0.5 m
    // lattice. Rounded to 32-bit world values 300 km out, the face is 31.25 mm lower, before it.
    constexpr float64 kBoxX = -1.0 + 21.0 / 1024.0;
    constexpr float32 kBoxHalfX = 3.96875f + 14.0f / 1024.0f;
    constexpr float64 kBoxZ = 2.0;
    constexpr float32 kBoxHalfZ = 3.0f;
    std::vector<TileBytes> baked;
    for (const float64 offset : {0.0, kFar})
    {
        auto ground = Testing::CreateGroundPlane(*world);
        PlaceAt(ground, offset, 0.0, offset);
        CreateCrate(offset + kBoxX, offset + kBoxZ, kBoxHalfX, kBoxHalfZ);
        auto surface = CreateSurface(48.0f);
        PlaceAt(surface, offset, 0.0, offset);
        BakeAndSettle(surface);
        baked.push_back(Tiles(surface));
    }

    ASSERT_EQ(baked[0].size(), 9u);
    ASSERT_EQ(baked[0].size(), baked[1].size());
    for (const auto& [key, tile] : baked[0])
    {
        const auto far = baked[1].find(key);
        ASSERT_NE(far, baked[1].end());
        EXPECT_EQ(tile.first, far->second.first) << "the bytes of tile " << key.first << ", " << key.second;
        EXPECT_EQ(tile.second, far->second.second) << "the hash of tile " << key.first << ", " << key.second;
    }
}

// A surface fitted to its sources reads them about their own corner. So the same floor and box give the
// same tiles with the sources at the origin and 300 km out.
TEST_F(NavigationSurfaceDirtyTileTest, AFittedSurfaceBakesTheSameTilesAtTheOriginAnd300KilometersOut)
{
    constexpr float64 kFar = 300000.0 - 7.0 / 1024.0;
    // The fitted box starts at the floor's -X face, 20 m + 4.9 mm below the floor's center. The box's +X
    // face is at chart-local X 26 m + 7.8 mm: just past a cell boundary of the 0.5 m lattice.
    constexpr float32 kFloorHalfX = 20.0f + 5.0f / 1024.0f;
    constexpr float64 kBoxX = 3.0 + 21.0 / 1024.0;
    constexpr float32 kBoxHalfX = 2.96875f + 14.0f / 1024.0f;
    std::vector<TileBytes> baked;
    for (const float64 offset : {0.0, kFar})
    {
        // One world for each layout: a fitted surface covers every source of its world.
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        CreateCrate(offset, offset, kFloorHalfX, 20.0f);
        CreateCrate(offset + kBoxX, offset + 2.0, kBoxHalfX, 3.0f, 1.5f);
        auto surface = world->Create();
        surface.Set(NavigationSurface{});
        world->ProcessCommands();
        BakeAndSettle(surface);
        baked.push_back(Tiles(surface));
    }

    ASSERT_EQ(baked[0].size(), 4u);
    ASSERT_EQ(baked[0].size(), baked[1].size());
    for (const auto& [key, tile] : baked[0])
    {
        const auto far = baked[1].find(key);
        ASSERT_NE(far, baked[1].end());
        EXPECT_EQ(tile.first, far->second.first) << "the bytes of tile " << key.first << ", " << key.second;
        EXPECT_EQ(tile.second, far->second.second) << "the hash of tile " << key.first << ", " << key.second;
    }
}

// MarkDirty over a box queues the tiles under it, widened by the border a tile's build reads; they
// rebake and the version counts each one put into the map.
TEST_F(NavigationSurfaceDirtyTileTest, MarkDirtyRebakesTheTilesUnderTheBox)
{
    Testing::CreateGroundPlane(*world);
    auto surface = CreateSurface(48.0f);
    BakeAndSettle(surface);
    const NavigationSurface start = *surface.Get<NavigationSurface>();

    // A crate placed over world X -40 to -10, Z -40 to -30: chart-local X 8 to 38 (tiles 0 and 1),
    // Z 8 to 18 (tile 0).
    CreateCrate(-25.0f, -35.0f, 15.0f, 5.0f);
    Navigation::MarkDirty(*world, surface.GetHandle(), {-40.0f, 0.0f, -40.0f}, {-10.0f, 5.0f, -30.0f});
    Update();

    const NavigationSurface& state = *surface.Get<NavigationSurface>();
    EXPECT_EQ(state.TilesBuilt - start.TilesBuilt, 2u);
    EXPECT_EQ(state.BakeVersion - start.BakeVersion, 2u);
    EXPECT_EQ(state.TilesDirty, 0u);
}

// A tile rebaked after MarkDirty takes its heights from the ground, as a first bake does: the mesh on a crate
// that a game added is at the crate's top, and the mesh beside the crate is at the ground.
TEST_F(NavigationSurfaceDirtyTileTest, ATileRebakedAfterMarkDirtyIsAtTheGroundsHeight)
{
    Testing::CreateGroundPlane(*world);
    auto surface = CreateSurface(48.0f);
    BakeAndSettle(surface);

    // A crate 10 m on a side and 0.3 m high, a step that an agent climbs, about (-25, -25) in tile (0, 0).
    constexpr float32 kCrateTop = 0.3f;
    CreateCrate(-25.0, -25.0, 5.0f, 5.0f, 0.5f * kCrateTop);
    ASSERT_TRUE(Navigation::MarkDirty(*world, surface.GetHandle(), {-30.0, 0.0, -30.0}, {-20.0, 1.0, -20.0}));
    BakeAndSettle(surface);

    constexpr float64 kMillimeter = 1.0e-3;
    Mathematics::WorldPosition onCrate;
    ASSERT_TRUE(Mesh(surface).GetClosestNavigablePoint({-25.0, kCrateTop, -25.0}, 0.5f, onCrate));
    EXPECT_NEAR(onCrate.Y, kCrateTop, kMillimeter);
    Mathematics::WorldPosition beside;
    ASSERT_TRUE(Mesh(surface).GetClosestNavigablePoint({-10.0, 0.0, -25.0}, 0.5f, beside));
    EXPECT_NEAR(beside.Y, 0.0, kMillimeter);
}

// A box with a NaN corner marks no tile, and a box far past the mesh on every side marks every tile: no int32
// holds the tile index of a corner 1e30 m out. Only a marked tile whose content changed rebakes.
TEST_F(NavigationSurfaceDirtyTileTest, MarkDirtyOfANaNBoxRebakesNoTileAndOfABoxPastTheMeshEveryChangedTile)
{
    Testing::CreateGroundPlane(*world);
    auto surface = CreateSurface(48.0f);
    BakeAndSettle(surface);
    const NavigationSurface start = *surface.Get<NavigationSurface>();

    // The crate of MarkDirtyRebakesTheTilesUnderTheBox changes tiles (0, 0) and (1, 0).
    CreateCrate(-25.0f, -35.0f, 15.0f, 5.0f);
    const float64 nan = std::numeric_limits<float64>::quiet_NaN();
    ASSERT_TRUE(Navigation::MarkDirty(*world, surface.GetHandle(), {nan, 0.0, nan}, {nan, 5.0, nan}));
    Update();
    BakeAndSettle(surface);
    EXPECT_EQ(surface.Get<NavigationSurface>()->TilesBuilt, start.TilesBuilt);

    ASSERT_TRUE(
        Navigation::MarkDirty(*world, surface.GetHandle(), {-1.0e30, 0.0, -1.0e30}, {1.0e30, 5.0, 1.0e30}));
    Update();
    BakeAndSettle(surface);
    EXPECT_EQ(surface.Get<NavigationSurface>()->TilesBuilt - start.TilesBuilt, 2u);
}

// A box that ends 5 mm inside a tile's edge minus the border does not reach the next tile's build:
// MarkDirty rebakes that tile only, at the origin and 300 km out.
TEST_F(NavigationSurfaceDirtyTileTest, MarkDirtyOfABox5MillimetersInsideATileBorderRebakesThatTileOnly)
{
    constexpr float64 kFar = 300000.0;
    for (const float64 offset : {0.0, kFar})
    {
        auto ground = Testing::CreateGroundPlane(*world);
        PlaceAt(ground, offset, 0.0, offset);
        auto surface = CreateSurface(48.0f);
        PlaceAt(surface, offset, 0.0, offset);
        BakeAndSettle(surface);
        const TileBytes before = Tiles(surface);
        const uint32 builtBefore = surface.Get<NavigationSurface>()->TilesBuilt;

        // A crate over chart-local X 8 to 38 (tiles 0 and 1), Z 8 to 18 (tile 0). The chart's corner is
        // 48 m below the surface. The box the game reports ends 5 mm before tile 1's build starts to read.
        CreateCrate(offset - 25.0, offset - 35.0, 15.0f, 5.0f);
        const float64 border = Pathfinding::DetourNavMap::GetTileBorder(Mesh(surface).GetSettings());
        const float64 boxMaxX = offset - 48.0 + 32.0 - border - 0.005;
        ASSERT_TRUE(Navigation::MarkDirty(*world, surface.GetHandle(), {offset - 40.0, 0.0, offset - 40.0},
                                          {boxMaxX, 5.0, offset - 30.0}));
        Update();

        EXPECT_EQ(surface.Get<NavigationSurface>()->TilesBuilt - builtBefore, 1u) << "offset " << offset;
        EXPECT_EQ(Changed(before, Tiles(surface)), (Keys{{0, 0}})) << "offset " << offset;
    }
}

// At most kTileRebakesPerUpdate dirty tiles start rebaking per update; the rest wait, counted.
TEST_F(NavigationSurfaceDirtyTileTest, TheRebakeCapHolds)
{
    Testing::CreateGroundPlane(*world);
    auto surface = CreateSurface(80.0f); // 5 x 5 tiles
    BakeAndSettle(surface);
    const uint32 builtBefore = surface.Get<NavigationSurface>()->TilesBuilt;

    CreateCrate(0.0f, 0.0f, 80.0f, 80.0f);
    Navigation::MarkDirty(*world, surface.GetHandle(), {-80.0f, 0.0f, -80.0f}, {80.0f, 0.0f, 80.0f});
    Update();

    const NavigationSurface& state = *surface.Get<NavigationSurface>();
    EXPECT_EQ(state.TilesBuilt - builtBefore, NavigationSurfaceSystem::kTileRebakesPerUpdate);
    EXPECT_EQ(state.TilesDirty, 25u - NavigationSurfaceSystem::kTileRebakesPerUpdate);
    EXPECT_EQ(Navigation::FormatBakeStatus(state).substr(Navigation::FormatBakeStatus(state).rfind(". ")),
              ". Rebaking: 17 tiles");
    for (int i = 0; i < 3; ++i)
        Update();
    EXPECT_EQ(surface.Get<NavigationSurface>()->TilesBuilt - builtBefore, 25u);
    EXPECT_EQ(surface.Get<NavigationSurface>()->TilesDirty, 0u);
}

// An agent whose path crosses a rebaked tile is asked to replan and keeps its path meanwhile; one
// whose path does not is left alone.
TEST_F(NavigationSurfaceDirtyTileTest, AnAgentWhosePathCrossesARebakedTileReplans)
{
    Testing::CreateGroundPlane(*world);
    auto surface = CreateSurface(48.0f);
    BakeAndSettle(surface);
    const Pathfinding::NavMapHandle map = Testing::SurfaceMap(*world, surface);
    auto& paths = NavigationService::Get().GetPathBuffer();

    const auto createAgent = [&](std::vector<Mathematics::WorldPosition> points) {
        auto entity = world->Create();
        Components::NavigationAgent agent{};
        entity.Set(agent);
        Components::NavigationAgentState state{};
        state.NavMapIndex = map.Index;
        state.NavMapGeneration = map.Generation;
        state.HasDestination = true;
        state.PathDirty = false;
        const Pathfinding::PathHandle path = paths.AllocatePath(points.data(), static_cast<uint32>(points.size()));
        state.PathIndex = path.Index;
        state.PathGeneration = path.Generation;
        entity.Set(state);
        world->ProcessCommands();
        return entity;
    };
    // Through tile (0, 0) (world -48 to -16) and on into tile (1, 0); the other stays in tile (2, 2).
    auto crossing = createAgent({{-40.0f, 0.0f, -40.0f}, {0.0f, 0.0f, -40.0f}});
    auto away = createAgent({{25.0f, 0.0f, 25.0f}, {40.0f, 0.0f, 40.0f}});

    CreateCrate(-35.0f, -35.0f, 5.0f, 5.0f);
    Navigation::MarkDirty(*world, surface.GetHandle(), {-40.0f, 0.0f, -40.0f}, {-30.0f, 0.0f, -30.0f});
    Update();

    const auto& crossingState = *crossing.Get<Components::NavigationAgentState>();
    EXPECT_TRUE(crossingState.ReplanRequested);
    EXPECT_FALSE(crossingState.PathDirty) << "the agent keeps walking its path until the new one lands";
    EXPECT_FALSE(away.Get<Components::NavigationAgentState>()->ReplanRequested);
}

// A box marked while the surface is still baking is kept until the bake completes: the tiles the
// bake built before the crate was placed rebake with it.
TEST_F(NavigationSurfaceDirtyTileTest, MarkDirtyDuringABakeIsKept)
{
    Testing::CreateGroundPlane(*world);
    auto surface = CreateSurface(240.0f); // 15 x 15 tiles: 4 updates at 64 a frame
    Update();
    ASSERT_EQ(surface.Get<NavigationSurface>()->BakePhase, NavigationBakePhase::Baking);

    // A 3 m crate on tile (2, 0), which the first update already built.
    CreateCrate(-160.0f, -224.0f, 4.0f, 4.0f, 1.5f);
    EXPECT_TRUE(Navigation::MarkDirty(*world, surface.GetHandle(), {-164.0f, 0.0f, -228.0f}, {-156.0f, 3.0f, -220.0f}));
    BakeAndSettle(surface);

    EXPECT_TRUE(Mesh(surface).IsPointNavigable({-160.0f, 3.0f, -224.0f}, 0.5f)) << "the crate's top is not in the mesh";
}

// A grid surface has no tiles to mark: MarkDirty says so.
TEST_F(NavigationSurfaceDirtyTileTest, MarkDirtyRefusesAGridSurface)
{
    auto grid = Testing::CreateFlatGridSurface(*world, 8, 8, 1.0f);
    EXPECT_FALSE(Navigation::MarkDirty(*world, grid.GetHandle(), {0.0f, 0.0f, 0.0f}, {4.0f, 0.0f, 4.0f}));
}
