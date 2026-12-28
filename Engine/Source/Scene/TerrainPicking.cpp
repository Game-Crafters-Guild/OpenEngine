#include "Scene/TerrainPicking.h"

#include <algorithm>
#include <array>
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

// Casts a pick again past its first hit at most this many times: each cast after the first reads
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

// The normal of a hit. Coarse: one of the heights it reads came from a coarser level than the terrain's finest.
struct PickNormal
{
    Vector3 Normal{0.0f, 1.0f, 0.0f};
    bool Coarse = false;
};

// Reads the height at `point`. Where it comes from a coarse page and `heights` is Finest, it loads the finest page
// there, if there is one, and reads the height again. False where no page is on the CPU or `point` is off the footprint.
bool ReadPickHeight(TerrainECS::TerrainService& service, const Components::Terrain& terrain,
                    const Components::WorldTransform& worldTransform, TerrainPickHeights heights,
                    const WorldPosition& point, TerrainECS::SurfaceHeightQuery& surface,
                    TerrainECS::SurfaceHeightSample& out)
{
    if (!surface.SampleHeight(point, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, out))
        return false;
    if (out.Detail == TerrainECS::SurfaceHeightDetail::Finest || heights == TerrainPickHeights::Loaded)
        return true;
    service.FetchFinestHeightPage(terrain, point);
    surface = service.SurfaceQuery(terrain, worldTransform);
    return surface.SampleHeight(point, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, out);
}

// The central-difference normal at `point`, from the heights one terrain sample away on +X, -X, +Z and -Z. Near a
// page's edge they lie on the next page too. +Y where one of them has no height.
PickNormal ReadPickNormal(TerrainECS::TerrainService& service, const Components::Terrain& terrain,
                          const Components::WorldTransform& worldTransform, TerrainPickHeights heights,
                          const WorldPosition& point, TerrainECS::SurfaceHeightQuery& surface)
{
    const float32 step = 1.0f / std::clamp(terrain.SamplesPerMeter, 0.05f, 20.0f);
    const std::array<Vector3, 4> offsets{Vector3(step, 0.0f, 0.0f), Vector3(-step, 0.0f, 0.0f),
                                         Vector3(0.0f, 0.0f, step), Vector3(0.0f, 0.0f, -step)};
    std::array<float32, 4> heightAt{};
    PickNormal result;
    bool complete = true;
    for (std::size_t i = 0; i < offsets.size(); ++i)
    {
        TerrainECS::SurfaceHeightSample sample;
        if (!ReadPickHeight(service, terrain, worldTransform, heights, point + offsets[i], surface, sample))
        {
            complete = false;
            continue;
        }
        heightAt[i] = static_cast<float32>(static_cast<float64>(sample.Height) - point.Y);
        result.Coarse = result.Coarse || sample.Detail == TerrainECS::SurfaceHeightDetail::Coarse;
    }
    if (!complete)
        return result;
    // Heightfield y = h(x, z) has normal along (-dh/dx, 1, -dh/dz).
    const float32 inverseSpan = 1.0f / (2.0f * step);
    const Vector3 normal((heightAt[1] - heightAt[0]) * inverseSpan, 1.0f, (heightAt[3] - heightAt[2]) * inverseSpan);
    result.Normal = normal * (1.0f / std::sqrt(Vector3::Dot(normal, normal)));
    return result;
}

// Casts `ray` at one planar terrain on its CPU pages and keeps the hit in `best` when it is nearer.
// Where the hit read a coarse page and `heights` is Finest, the finest page under it is fetched now
// (TerrainService::FetchFinestHeightPage) and the ray cast again; the pages that the normal reads are fetched
// too. With Loaded the hit keeps the coarse height.
void PickPlanarTerrain(TerrainECS::TerrainService& service, const WorldRay& ray, ECS::EntityHandle entity,
                       const Components::Terrain& terrain, const Components::WorldTransform& worldTransform,
                       TerrainPickHeights heights, PlanarPickBest& best)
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
    // The ray's reach is this box regardless of size, so far-side hits on large terrains land.
    constexpr float32 kHeightMargin = 1.0f;
    float32 lowY = 0.0f;
    float32 highY = 0.0f;
    surface.HeightRange(lowY, highY);
    const WorldPosition boxMin{surface.FootprintOriginX(), lowY - kHeightMargin, surface.FootprintOriginZ()};
    const WorldPosition boxMax{surface.FootprintOriginX() + static_cast<float64>(surface.FootprintSizeX()),
                               highY + kHeightMargin,
                               surface.FootprintOriginZ() + static_cast<float64>(surface.FootprintSizeZ())};

    // The cast runs in the frame of the ray's origin: the ray starts at 0, and the box, each sample and
    // the hit are offsets from the origin. So far from the world origin it keeps the precision of its reach.
    const WorldPosition& origin = ray.Origin;
    const Mathematics::Ray3D originRay{Vector3{}, ray.Direction};
    const Vector3 aabbMin = boxMin - origin;
    const Vector3 aabbMax = boxMax - origin;

    float32 hitT = 0.0f;
    WorldPosition hitPoint{};
    bool coarse = false;
    for (uint32 cast = 0; cast <= kPickRefinements; ++cast)
    {
        const auto sampleHeight = [&surface, &origin](float32 offsetX, float32 offsetZ, float32& outY) {
            return SamplePickHeight(surface, origin, offsetX, offsetZ, outY);
        };
        Vector3 hitOffset{};
        if (!MarchTerrainSurface(originRay, aabbMin, aabbMax, best.Distance, sampleHeight, hitT, hitOffset))
            return;
        hitPoint = origin + hitOffset;
        coarse = ReadsCoarse(surface, hitPoint);
        if (cast == kPickRefinements || !coarse || heights == TerrainPickHeights::Loaded ||
            !service.FetchFinestHeightPage(terrain, hitPoint))
            break;
        surface = service.SurfaceQuery(terrain, worldTransform);
    }
    // The first terrain can answer at the pick's farthest distance; a later one must be nearer than the best.
    if (best.Hit && hitT >= best.Distance)
        return;
    const PickNormal normal = ReadPickNormal(service, terrain, worldTransform, heights, hitPoint, surface);
    best.Distance = hitT;
    best.Position = hitPoint;
    best.Normal = normal.Normal;
    best.Entity = entity;
    best.CoarseHeight = coarse || normal.Coarse;
    best.Hit = true;
}

// Ray -> every planar terrain's heightfield footprint, nearest hit. The march walks geometry
// only the planar domain draws: a spherical terrain retains its heightfield but renders a
// displaced sphere instead, so marching it would offer a phantom flat target at the entity
// origin. Spherical terrains are handled by RaycastActivePlanet against what is drawn.
bool RaycastPlanarTerrains(const WorldRay& ray,
                           GameEngine::ECS::World& world,
                           float32 maxDistance,
                           TerrainPickHeights heights,
                           TerrainPickHit& outHit)
{
    // The service owns the heightfields, so without it there is nothing planar to march.
    auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!terrainService)
        return false;

    PlanarPickBest best;
    best.Distance = maxDistance;
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [terrainService, &ray, heights, &best](ECS::EntityHandle entity, const Components::Terrain& terrain,
                                               const Components::WorldTransform& worldTransform) {
            PickPlanarTerrain(*terrainService, ray, entity, terrain, worldTransform, heights, best);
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
                    TerrainPickHeights heights,
                    TerrainPickHit& outHit)
{
    bool    anyHit = false;
    float32 bestT  = std::min(maxDistance, std::numeric_limits<float32>::max());
    TerrainPickHit best{};
    TerrainPickHit hit{};

    if (RaycastPlanarTerrains(ray, world, bestT, heights, hit))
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
