#include "Scene/TerrainPicking.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/TerrainProvisioning.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Engine/Rendering/RenderServices.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"

namespace GameEngine::Scene
{

namespace
{

using Mathematics::Vector3;
using Mathematics::WorldPosition;
using Mathematics::WorldRay;

// The nearest planar terrain hit so far.
struct PlanarPickBest
{
    float32 Distance = 0.0f;
    WorldPosition Position{};
    Vector3 Normal{0.0f, 1.0f, 0.0f};
    ECS::EntityHandle Entity{};
    bool CoarseHeight = false;
    bool Hit = false;
};

// Marches a pick past its first hit at most this many more times: each march after the first reads
// the finest page fetched under the previous hit, which can move the hit onto a neighboring page.
constexpr uint32 kPickRefinements = 2;

// Height of `surface` at `origin` + (offsetX, 0, offsetZ), added in double, relative to origin.Y. It reads
// AcceptCoarse (the finest page on the CPU there, else a coarser one), so a pick lands where the terrain is
// drawn. False outside the footprint and where no page is on the CPU yet.
bool SamplePickHeight(const TerrainECS::SurfaceHeightQuery& surface, const WorldPosition& origin, float32 offsetX,
                      float32 offsetZ, float32& outY)
{
    TerrainECS::SurfaceHeightSample sample;
    if (!surface.SampleHeight(origin + Vector3(offsetX, 0.0f, offsetZ), TerrainECS::SurfaceHeightPolicy::AcceptCoarse,
                              sample))
        return false;
    outY = static_cast<float32>(static_cast<float64>(sample.Height) - origin.Y);
    return true;
}

// Whether `surface`'s answer at `point` comes from a coarser level than the terrain's finest there.
bool ReadsCoarse(const TerrainECS::SurfaceHeightQuery& surface, const WorldPosition& point)
{
    TerrainECS::SurfaceHeightSample sample;
    return surface.SampleHeight(point, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, sample) &&
           sample.Detail == TerrainECS::SurfaceHeightDetail::Coarse;
}

// Central-difference normal of `surface` at `point`, stepped at the terrain's own sample spacing
// (`samplesPerMeter`). +Y wherever a tap has no height.
Vector3 PickSurfaceNormal(const TerrainECS::SurfaceHeightQuery& surface, float32 samplesPerMeter,
                          const WorldPosition& point)
{
    const float32 step = 1.0f / std::clamp(samplesPerMeter, 0.05f, 20.0f);
    float32 heightPlusX = 0.0f, heightMinusX = 0.0f, heightPlusZ = 0.0f, heightMinusZ = 0.0f;
    if (!SamplePickHeight(surface, point, step, 0.0f, heightPlusX) ||
        !SamplePickHeight(surface, point, -step, 0.0f, heightMinusX) ||
        !SamplePickHeight(surface, point, 0.0f, step, heightPlusZ) ||
        !SamplePickHeight(surface, point, 0.0f, -step, heightMinusZ))
        return Vector3(0.0f, 1.0f, 0.0f);
    // Heightfield y = h(x, z) has normal along (-dh/dx, 1, -dh/dz).
    const float32 inverseSpan = 1.0f / (2.0f * step);
    const Vector3 normal((heightMinusX - heightPlusX) * inverseSpan, 1.0f, (heightMinusZ - heightPlusZ) * inverseSpan);
    return normal * (1.0f / std::sqrt(Vector3::Dot(normal, normal)));
}

// Marches `ray` against one planar terrain and keeps the hit in `best` when it is nearer.
//
// A paged terrain is marched on its CPU pages. Where the hit read a coarse page (no CPU window
// reaches it), the finest page under the hit is fetched now (TerrainService::FetchFinestHeightPage:
// one page's read and decode for the click) and the ray marched again, so a pick lands on the finest
// height the terrain has, as far from the camera as it is.
void PickPlanarTerrain(TerrainECS::TerrainService& service, const WorldRay& ray, ECS::EntityHandle entity,
                       const Components::Terrain& terrain, const Components::WorldTransform& worldTransform,
                       PlanarPickBest& best)
{
    if (terrain.Domain != Components::TerrainDomain::Planar)
        return;
    // No query: the terrain has no height data yet (extraction has not run for it), so there is no
    // surface to hit and nothing drawn to click.
    TerrainECS::SurfaceHeightQuery surface = service.SurfaceQuery(terrain, worldTransform);
    if (!surface.IsValid())
        return;

    // Terrain world AABB: XZ is the footprint; Y spans the range the field holds (HeightRange: a
    // modifier volume drives samples outside the nominal band and the renderer draws them there). A
    // small Y margin keeps a ray grazing the exact peak or trough from being clipped out by rounding.
    // The marcher reach is this box regardless of size, so far-side hits on large terrains land.
    constexpr float32 kHeightMargin = 1.0f;
    float32 lowY = 0.0f;
    float32 highY = 0.0f;
    surface.HeightRange(lowY, highY);
    const WorldPosition boxMin{surface.FootprintOriginX(), lowY - kHeightMargin, surface.FootprintOriginZ()};
    const WorldPosition boxMax{surface.FootprintOriginX() + static_cast<float64>(surface.FootprintSizeX()),
                               highY + kHeightMargin,
                               surface.FootprintOriginZ() + static_cast<float64>(surface.FootprintSizeZ())};

    // The march runs in the frame of the ray's origin: the ray starts at 0, and the box, each sample and
    // the hit are offsets from the origin. So far from the world origin it keeps the precision of its reach.
    const WorldPosition& origin = ray.Origin;
    const Mathematics::Ray3D originRay{Vector3{}, ray.Direction};
    const Vector3 aabbMin = boxMin - origin;
    const Vector3 aabbMax = boxMax - origin;

    float32 hitT = 0.0f;
    WorldPosition hitPoint{};
    bool coarse = false;
    for (uint32 march = 0; march <= kPickRefinements; ++march)
    {
        const auto sampleHeight = [&surface, &origin](float32 offsetX, float32 offsetZ, float32& outY) {
            return SamplePickHeight(surface, origin, offsetX, offsetZ, outY);
        };
        Vector3 hitOffset{};
        if (!MarchTerrainSurface(originRay, aabbMin, aabbMax, best.Distance, sampleHeight, hitT, hitOffset))
            return;
        hitPoint = origin + hitOffset;
        coarse = ReadsCoarse(surface, hitPoint);
        if (march == kPickRefinements || !coarse || !service.FetchFinestHeightPage(terrain, hitPoint))
            break;
        surface = service.SurfaceQuery(terrain, worldTransform);
    }
    if (hitT >= best.Distance)
        return;
    best.Distance = hitT;
    best.Position = hitPoint;
    best.Normal = PickSurfaceNormal(surface, terrain.SamplesPerMeter, hitPoint);
    best.Entity = entity;
    best.CoarseHeight = coarse;
    best.Hit = true;
}

// Ray -> every planar terrain's heightfield footprint, nearest hit. The march walks geometry
// only the planar domain draws: a spherical terrain retains its heightfield but renders a
// displaced sphere instead, so marching it would offer a phantom flat target at the entity
// origin. Spherical terrains are handled by RaycastActivePlanet against what is drawn.
bool RaycastPlanarTerrains(const WorldRay& ray,
                           GameEngine::ECS::World& world,
                           float32 maxDistance,
                           TerrainPickHit& outHit)
{
    // The service owns the heightfields, so without it there is nothing planar to march.
    auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!terrainService)
        return false;

    PlanarPickBest best;
    best.Distance = maxDistance;
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [terrainService, &ray, &best](ECS::EntityHandle entity, const Components::Terrain& terrain,
                                      const Components::WorldTransform& worldTransform) {
            PickPlanarTerrain(*terrainService, ray, entity, terrain, worldTransform, best);
        });
    if (!best.Hit)
        return false;

    outHit.Entity        = best.Entity;
    outHit.Point = best.Position;
    outHit.WorldNormal   = best.Normal;
    outHit.Distance      = best.Distance;
    outHit.CoarseHeight  = best.CoarseHeight;
    return true;
}

// The CBT render feature when it draws a spherical planet, else null. Its PlanetRadius and
// SampleSphereSurfaceHeight are the drawn planet, so a pick lands on the ground the user sees.
const CBTTerrainECS::CBTRenderFeature* ActivePlanetFeature()
{
    auto* renderServices = EngineCore::GetInstance().GetRenderServices();
    if (!renderServices)
        return nullptr;
    const auto* feature = renderServices->GetFeature<CBTTerrainECS::CBTRenderFeature>();
    if (!feature)
        return nullptr;
    const auto& domain = feature->GetDomainConfig();
    if (domain.DomainMode != CBTTerrain::kDomainSpherical || !(domain.PlanetRadius > 0.0f))
        return nullptr;
    return feature;
}

// Ray -> the one spherical terrain, resolved through the SAME active-terrain resolver the
// renderer tunes from and the sculpt brush routes by, so pick, sculpt and draw can never
// disagree about which terrain is the planet. CBT is single-active-terrain by design, so
// this runs once per cast rather than once per entity.
bool RaycastActivePlanet(const WorldRay& ray,
                         GameEngine::ECS::World& world,
                         float32 maxDistance,
                         TerrainPickHit& outHit)
{
    const CBTTerrainECS::CBTRenderFeature* feature = ActivePlanetFeature();
    if (!feature)
        return false;

    const ECS::EntityHandle entity = CBTTerrainECS::FindActiveTerrainEntity(world);
    if (!entity.IsValid())
        return false;
    const auto* terrain = world.GetComponent<Components::Terrain>(entity);
    if (!terrain || terrain->Domain != Components::TerrainDomain::Spherical)
        return false;

    // The planet is solved in the frame of the drawn planet's center, its entity's exact position.
    const CBTTerrainECS::CBTRenderFeature::DomainConfig& domain = feature->GetDomainConfig();
    float32 t = 0.0f;
    WorldPosition pos{};
    Vector3 normal{};
    DrawnPlanetHeight height{*feature};
    if (!SolvePlanetWorldHit(ray, domain.PlanetCenter, domain.PlanetRadius, maxDistance, height, t, pos, normal) ||
        height.Missed)
        return false;

    outHit.Entity        = entity;
    outHit.Point = pos;
    outHit.WorldNormal   = normal;
    outHit.Distance      = t;
    outHit.CoarseHeight  = false;
    return true;
}

} // namespace

float32 DrawnPlanetHeight::operator()(float32 dx, float32 dy, float32 dz)
{
    float32 height = 0.0f;
    Missed |= !Feature.SampleSphereSurfaceHeight(Mathematics::Vector3(dx, dy, dz), height);
    return height;
}

bool RaycastTerrain(const Mathematics::WorldRay& ray,
                    GameEngine::ECS::World& world,
                    float32 maxDistance,
                    TerrainPickHit& outHit)
{
    bool    anyHit = false;
    float32 bestT  = std::min(maxDistance, std::numeric_limits<float32>::max());
    TerrainPickHit best{};
    TerrainPickHit hit{};

    if (RaycastPlanarTerrains(ray, world, bestT, hit))
    {
        best   = hit;
        bestT  = hit.Distance;
        anyHit = true;
    }
    // Capped at bestT, so a planar terrain (or, through RaycastScene, a mesh) in front of the
    // planet still wins.
    if (RaycastActivePlanet(ray, world, bestT, hit))
    {
        best   = hit;
        bestT  = hit.Distance;
        anyHit = true;
    }

    if (!anyHit)
        return false;

    outHit = best;
    return true;
}

}
