// The `surface` part of the ground-query replies (sample_ground_height, get_placement_ground_gap):
// the height bake path it reports is the path of the terrain under the point, from the bake report
// that get_terrain_stats reads, not the process-wide GPU bake switch.

#include <gtest/gtest.h>

#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "DebugServer/Terrain/TerrainStatsReport.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainGpuBake.h"
#include "TerrainECS/TerrainService.h"

namespace
{
namespace Components = GameEngine::Components;
namespace TerrainECS = GameEngine::TerrainECS;
using GameEngine::float32;
using GameEngine::ECS::Entity;
using GameEngine::ECS::World;
using GameEngine::Mathematics::WorldPosition;

// The side of each test terrain in meters.
constexpr float32 kTerrainSize = 1024.0f;

// Two tiled terrain entities side by side on X, with the GPU bake switch on. The second terrain starts
// one terrain size past the end of the first. The test writes each bake report as TerrainModifierSystem does.
class GroundSurfaceReport : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_OwnsService = !TerrainECS::TerrainService::IsInitialized();
        if (m_OwnsService)
            TerrainECS::TerrainService::Initialize();
        TerrainECS::SetGpuHeightBakeEnabledForTests(1);
        m_FirstHandle = CreateTerrain(0.0f);
        m_SecondHandle = CreateTerrain(kTerrainSize * 2.0f);
        m_World.ProcessCommands();
    }

    void TearDown() override
    {
        TerrainECS::TerrainService::Get().DestroyTiledTerrain(m_SecondHandle);
        TerrainECS::TerrainService::Get().DestroyTiledTerrain(m_FirstHandle);
        TerrainECS::SetGpuHeightBakeEnabledForTests(-1);
        if (m_OwnsService)
            TerrainECS::TerrainService::Shutdown();
    }

    TerrainECS::TiledTerrainHandle CreateTerrain(float32 worldOriginX)
    {
        TerrainECS::TiledTerrainConfig config{};
        config.WorldSizeX = kTerrainSize;
        config.WorldSizeZ = kTerrainSize;
        const TerrainECS::TiledTerrainHandle handle = TerrainECS::TerrainService::Get().CreateTiledTerrain(config);
        Components::Terrain terrain{};
        terrain.SizeX = kTerrainSize;
        terrain.SizeZ = kTerrainSize;
        terrain.TiledTerrainHandle = handle.Index;
        terrain.TiledTerrainGeneration = handle.Generation;
        terrain.HeightScale = 100.0f;
        // The transform holds the terrain's center, so tile (0, 0) has its corner at (worldOriginX, 0).
        Components::WorldTransform transform{};
        transform.Position.X = worldOriginX + 0.5 * kTerrainSize;
        transform.Position.Z = 0.5 * kTerrainSize;
        Tiled(handle).SetCorner(terrain, transform);
        Entity terrainEntity = m_World.Create();
        terrainEntity.Set(terrain);
        terrainEntity.Set(transform);
        return handle;
    }

    static TerrainECS::TiledTerrainData& Tiled(TerrainECS::TiledTerrainHandle handle)
    {
        return *TerrainECS::TerrainService::Get().GetTiledTerrainData(handle);
    }

    // The `surface.heightBakePath` of the ground-query reply at a point near the corner of the terrain.
    nlohmann::json HeightBakePathOn(TerrainECS::TiledTerrainHandle handle)
    {
        const TerrainECS::TerrainCorner& corner = Tiled(handle).Corner();
        const WorldPosition point{corner.ExactX() + 10.0, 0.0, corner.ExactZ() + 10.0};
        const TerrainECS::SurfaceHeightQuery query = TerrainECS::ResolveSurfaceHeightQuery(m_World, point);
        if (!query.IsValid())
            return "no planar query under the test point";
        const nlohmann::json surface = GameEngine::Editor::DescribeGroundSurface(m_World, point, query);
        return surface.value("heightBakePath", nlohmann::json{});
    }

    World m_World;
    TerrainECS::TiledTerrainHandle m_FirstHandle{};
    TerrainECS::TiledTerrainHandle m_SecondHandle{};
    bool m_OwnsService = false;
};

// The bake refused the first terrain for its texture layout while the switch is on, and baked the second
// on the GPU: the reply gives the path of the terrain under the point, as the stats do.
TEST_F(GroundSurfaceReport, HeightBakePathIsTheTerrainsPathNotTheSwitch)
{
    TerrainECS::TerrainHeightBakeReport& refused = Tiled(m_FirstHandle).HeightBakeReport;
    refused.Path = TerrainECS::TerrainHeightBakePath::Cpu;
    refused.TerrainRefusal = TerrainECS::GpuHeightBakeRefusalReason::TextureLayout;
    ++refused.Revision;
    TerrainECS::TerrainHeightBakeReport& baked = Tiled(m_SecondHandle).HeightBakeReport;
    baked.Path = TerrainECS::TerrainHeightBakePath::Gpu;
    ++baked.Revision;

    EXPECT_EQ(HeightBakePathOn(m_FirstHandle),
              nlohmann::json(TerrainECS::TerrainHeightBakePathName(TerrainECS::TerrainHeightBakePath::Cpu)));
    EXPECT_EQ(HeightBakePathOn(m_SecondHandle),
              nlohmann::json(TerrainECS::TerrainHeightBakePathName(TerrainECS::TerrainHeightBakePath::Gpu)));
}

} // namespace
