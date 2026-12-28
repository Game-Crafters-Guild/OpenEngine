#include "TerrainECS/GroundScriptApi.h"

#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"

#include "Components/Terrain/Terrain.h"
#include "ECS/World.h"
#include "Mathematics/Vector3F64.h"
#include "PageStreaming/PageResidency.h"

#include <cmath>

namespace GameEngine::TerrainECS::Script
{

namespace
{

bool IsFinite(const Mathematics::WorldPosition& place)
{
    return std::isfinite(place.X) && std::isfinite(place.Y) && std::isfinite(place.Z);
}

// Asks for the page of `terrain` that holds the exact height at `place`. Ready when the page has it, Loading while it
// can still come, Failed when it cannot.
GroundHeightState AskForHeight(TerrainService& service, const SurfaceHeightTerrain& terrain,
                               const SurfaceHeightQuery& query, const Mathematics::WorldPosition& place)
{
    const bool spherical = terrain.Terrain->Domain == Components::TerrainDomain::Spherical;
    const TiledTerrainData* tiled = spherical ? nullptr
                                              : service.GetTiledTerrainData(TiledTerrainHandle{
                                                    terrain.Terrain->TiledTerrainHandle,
                                                    terrain.Terrain->TiledTerrainGeneration});
    if (!spherical && !tiled)
        return GroundHeightState::Ready; // one heightfield, with no pages
    TerrainPages& pages = service.GetTerrainPages();
    PageStreaming::PageAddress page;
    if (!query.FinestSourcePageAt(place, page))
    {
        const bool neverComes = spherical ? pages.IsPlanetRefused(terrain.Entity) : tiled->HeightPagesFailed;
        return neverComes ? GroundHeightState::Failed : GroundHeightState::Loading;
    }
    const PageStreaming::PageLoadProgress progress =
        spherical ? pages.AskForPage(terrain.Entity, page)
                  : pages.AskForPage(TerrainHandle{tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration}, page);
    if (tiled && service.PagesLackModifiers(*tiled))
        return tiled->AwaitsPageOverlay() ? GroundHeightState::Loading : GroundHeightState::Failed;
    if (progress.HoldsReader())
        return GroundHeightState::Loading;
    return progress.State == PageStreaming::PageLoadState::OnCpu ? GroundHeightState::Ready : GroundHeightState::Failed;
}

// The place moved onto the ground, which is `height` meters above the planet's radius or, on a flat terrain, at Y.
Mathematics::WorldPosition PointOnGround(const SurfaceHeightQuery& query, const Mathematics::WorldPosition& place,
                                         float32 height)
{
    if (!query.IsSpherical())
        return Mathematics::WorldPosition{place.X, height, place.Z};
    const SurfaceHeightSphere& sphere = query.Sphere();
    const Mathematics::Vector3F64 direction = place.ExactOffsetFrom(sphere.Center);
    return sphere.Center + direction * ((sphere.ReferenceRadius + height) / direction.Length());
}

} // namespace

bool TryGetHeight(ECS::World& world, Mathematics::WorldPosition place, GroundHeight& ground)
{
    ground = GroundHeight{};
    TerrainService* service = TerrainService::TryGet();
    if (!service || !IsFinite(place))
    {
        ground.State = GroundHeightState::NoGround;
        return false;
    }
    const SurfaceHeightTerrain terrain = FindSurfaceHeightTerrain(world, place);
    const bool planar = terrain.Terrain && terrain.Terrain->Domain == Components::TerrainDomain::Planar;
    // A planet covers every place, also one under a flat terrain that still loads.
    if (!planar && IsLoadingTerrainAt(world, place))
        return false;
    if (!terrain.Terrain)
    {
        ground.State = GroundHeightState::NoGround;
        return false;
    }

    const SurfaceHeightQuery query = SurfaceHeightQueryOf(terrain);
    const GroundHeightState asked = AskForHeight(*service, terrain, query, place);
    SurfaceHeightSample sample;
    if (asked == GroundHeightState::Ready && query.SampleHeight(place, SurfaceHeightPolicy::RequireFinest, sample))
    {
        ground.State = GroundHeightState::Ready;
        ground.Height = sample.Height;
        ground.Point = PointOnGround(query, place, sample.Height);
        return true;
    }
    ground.State = asked == GroundHeightState::Loading ? GroundHeightState::Loading : GroundHeightState::Failed;
    return false;
}

} // namespace GameEngine::TerrainECS::Script
