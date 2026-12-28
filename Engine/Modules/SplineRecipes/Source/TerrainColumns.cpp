#include "TerrainColumns.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "SplineSurfaceConformInternal.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"

namespace GameEngine::SplineRecipes
{

TerrainColumns::TerrainColumns() = default;
TerrainColumns::~TerrainColumns() = default;

bool TerrainColumns::Collect(ECS::World& world)
{
    m_Terrains.clear();
    auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!terrainService)
        return true;
    bool allPlanar = true;
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [this, terrainService, &allPlanar](ECS::EntityHandle, const Components::Terrain& terrain,
                                           const Components::WorldTransform& transform)
        {
            if (terrain.Domain == Components::TerrainDomain::Spherical)
                allPlanar = false;
            else
                m_Terrains.push_back(terrainService->SurfaceQuery(terrain, transform));
        });
    return allPlanar;
}

std::optional<float32> TerrainColumns::HeightUnder(const Mathematics::WorldPosition& anchor,
                                                   const Mathematics::Vector3& sample, ConformMissTally& tally) const
{
    ConformColumn column(sample);
    const Mathematics::WorldPosition point = anchor + sample;
    for (const TerrainECS::SurfaceHeightQuery& terrain : m_Terrains)
    {
        TerrainECS::SurfaceHeightSample ground;
        if (terrain.SampleHeight(point, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, ground))
            column.Add(FrameHeight(ground.Height, anchor.Y), ground.Detail == TerrainECS::SurfaceHeightDetail::Coarse);
    }
    return column.Landing(tally);
}

} // namespace GameEngine::SplineRecipes
