// The terrain of the managed binding tests: one flat square with its heights, or one whose data has not come yet.
#include "BindingTestExports.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "TerrainECS/TerrainService.h"

using namespace GameEngine;
using GameEngine::BindingTests::SceneWorld;

namespace
{

ECS::EntityHandle s_Terrain;

} // namespace

/// Takes the terrain of the test before away, and puts a flat square of `size` meters at (0, height, 0). With
/// `hasHeights` 0 it is the entity alone, as a scene has it before the terrain's data loads. Starts the terrain service
/// that a terrain needs. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_SetTerrain(float size, float height, int hasHeights)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr)
        return -1;
    if (!TerrainECS::TerrainService::IsInitialized())
        TerrainECS::TerrainService::Initialize();
    if (world->IsValid(s_Terrain))
        world->DestroyEntityImmediate(s_Terrain);

    Components::Terrain terrain;
    terrain.SizeX = size;
    terrain.SizeZ = size;
    if (hasHeights != 0)
    {
        Terrain::TerrainConfig config;
        config.HeightmapWidth = 33;
        config.HeightmapHeight = 33;
        config.WorldSizeX = size;
        config.WorldSizeZ = size;
        const TerrainECS::TerrainHandle handle = TerrainECS::TerrainService::Get().CreateTerrain(config);
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
    }
    Components::WorldTransform transform;
    transform.Position = Mathematics::WorldPosition{0.0, height, 0.0};
    s_Terrain = world->CreateEntity();
    world->AddComponentImmediate(s_Terrain, terrain);
    world->AddComponentImmediate(s_Terrain, transform);
    return 0;
}

/// Takes the terrain away. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_RemoveTerrain()
{
    ECS::World* world = SceneWorld();
    if (world == nullptr)
        return -1;
    if (world->IsValid(s_Terrain))
        world->DestroyEntityImmediate(s_Terrain);
    s_Terrain = {};
    return 0;
}
