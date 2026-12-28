// The editor's side of the terrain modifiers (Terrain/TerrainEditorHooks.h): the frame's modifier system measures the
// flatten walls while the world is in Edit, and a world in Play measures none.

#include <gtest/gtest.h>

#include "Editor/Registries/EditorServiceRegistry.h"
#include "EditorChangeNotifications.h"
#include "Terrain/TerrainEditorHooks.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "TerrainECS/FlattenWall/FlattenWall.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"

#include <memory>
#include <optional>

namespace
{
using namespace GameEngine;

constexpr float32 kTerrainSize = 1024.0f;
constexpr float32 kHeightScale = 64.0f;

// A flat tiled terrain of 1024 m at 1 sample a meter, with its corner at the origin, and a circle in its middle that
// fills the ground to a world height with an 8 m falloff: a wall. The service is shut down only when the scope
// started it.
class FlattenFillScene
{
  public:
    FlattenFillScene()
        : m_OwnsService(!TerrainECS::TerrainService::IsInitialized())
    {
        if (m_OwnsService)
            TerrainECS::TerrainService::Initialize();
        TerrainECS::TiledTerrainConfig config{};
        config.WorldSizeX = kTerrainSize;
        config.WorldSizeZ = kTerrainSize;
        config.HeightScale = kHeightScale;
        config.SamplesPerMeter = 1.0f;
        m_Handle = TerrainECS::TerrainService::Get().CreateTiledTerrain(config);

        TerrainECS::EnableTerrainModifierLifecycleEvents(World);
        Components::Terrain terrain{};
        terrain.SizeX = kTerrainSize;
        terrain.SizeZ = kTerrainSize;
        terrain.HeightScale = kHeightScale;
        terrain.TiledTerrainHandle = m_Handle.Index;
        terrain.TiledTerrainGeneration = m_Handle.Generation;
        Components::WorldTransform terrainXf{};
        terrainXf.Position.X = 0.5 * kTerrainSize;
        terrainXf.Position.Z = 0.5 * kTerrainSize;
        TerrainECS::TerrainService::Get().GetTiledTerrainData(m_Handle)->SetCorner(terrain, terrainXf);
        const ECS::EntityHandle terrainEntity = World.CreateEntity();
        World.AddComponentImmediate(terrainEntity, terrain);
        World.AddComponentImmediate(terrainEntity, terrainXf);

        Volume = World.CreateEntity();
        Components::TerrainModifierVolume circle{};
        circle.Shape = Components::TerrainVolumeShape::Circle;
        circle.Radius = 25.0f;
        circle.Falloff = 8.0f;
        World.AddComponentImmediate(Volume, circle);
        Components::TerrainFlattenEffect fill{};
        fill.UseVolumeHeight = false;
        fill.TargetHeight = 128.0f;
        World.AddComponentImmediate(Volume, fill);
        Components::WorldTransform volumeXf{};
        volumeXf.Position.X = 0.5 * kTerrainSize;
        volumeXf.Position.Z = 0.5 * kTerrainSize;
        World.AddComponentImmediate(Volume, volumeXf);
    }
    ~FlattenFillScene()
    {
        TerrainECS::TerrainService::Get().DestroyTiledTerrain(m_Handle);
        if (m_OwnsService)
            TerrainECS::TerrainService::Shutdown();
    }
    FlattenFillScene(const FlattenFillScene&) = delete;
    FlattenFillScene& operator=(const FlattenFillScene&) = delete;

    // Fills to `targetMeters`, as an edit that the next modifier update gathers.
    void SetFillTarget(float32 targetMeters)
    {
        World.GetComponentForWrite<Components::TerrainFlattenEffect>(Volume)->TargetHeight = targetMeters;
    }

    // The volume's wall after `modifiers` took the scene's edits; with no pool, a measure lands in its update.
    std::optional<TerrainECS::FlattenWall> WallAfterUpdates(TerrainECS::TerrainModifierSystem& modifiers)
    {
        for (int update = 0; update < 3; ++update)
        {
            World.SwapLifecycleEvents();
            modifiers.Update(World, 1.0f / 60.0f);
        }
        return TerrainECS::FindFlattenWall(World, Volume);
    }

    ECS::World World;
    ECS::EntityHandle Volume{};

  private:
    bool m_OwnsService = false;
    TerrainECS::TiledTerrainHandle m_Handle{};
};

} // namespace

// The Editor measures the flatten walls of its world in Edit. From PlayBegan to PlayEnded an edit is not measured; at
// the end of Play the measure follows the world again.
TEST(TerrainEditorHooks, AWorldInPlayMeasuresNoFlattenWall)
{
    FlattenFillScene scene;
    ECS::SystemManager systems;
    auto* modifiers = systems.AddSystem<TerrainECS::TerrainModifierSystem>();
    Editor::EditorChangeNotifications notifications;
    const std::unique_ptr<Editor::IEditorService> hooks =
        Editor::TerrainEditorHooks::Create({nullptr, systems, nullptr, nullptr, &notifications});
    ASSERT_NE(hooks, nullptr);
    const std::optional<TerrainECS::FlattenWall> edit = scene.WallAfterUpdates(*modifiers);
    ASSERT_TRUE(edit.has_value()) << "the world in Edit measured no wall";
    EXPECT_NEAR(edit->DropMeters, 128.0f, 0.01f);

    Editor::NotifyWorldStructure(&notifications, &scene.World,
                                 Editor::EditorChangeNotifications::StructureChange::PlayBegan);
    const uint64 revision = TerrainECS::FlattenWallRevision();
    scene.SetFillTarget(192.0f);
    scene.WallAfterUpdates(*modifiers);
    EXPECT_EQ(TerrainECS::FlattenWallRevision(), revision) << "the world in Play measured its walls";

    Editor::NotifyWorldStructure(&notifications, &scene.World,
                                 Editor::EditorChangeNotifications::StructureChange::PlayEnded);
    scene.SetFillTarget(160.0f);
    const std::optional<TerrainECS::FlattenWall> after = scene.WallAfterUpdates(*modifiers);
    ASSERT_TRUE(after.has_value());
    EXPECT_NEAR(after->DropMeters, 160.0f, 0.01f) << "the world back in Edit did not measure its walls";
}
