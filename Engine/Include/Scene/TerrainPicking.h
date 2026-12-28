#pragma once

#include "CBTTerrain/CBTPlanetShading.h" // RefinePlanetHit (analytic hit -> displaced surface)
#include "ECS/ECS.h"
#include "Mathematics/Ray.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"
#include "Scene/SceneRaycast.h"
#include "Types/Types.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace GameEngine::ECS { class World; }
namespace GameEngine::CBTTerrainECS { class CBTRenderFeature; }

namespace GameEngine::Scene
{

struct TerrainPickHit
{
    GameEngine::ECS::EntityHandle Entity{};
    // The hit in world meters. On a planar terrain it is the ray's origin plus the hit's offset,
    // added in double. On a planet it is the planet's center plus the offset solved in double.
    Mathematics::WorldPosition    Point{};
    Mathematics::Vector3          WorldNormal{};
    // The distance along the ray, in units of the direction's length, measured from the ray's exact origin.
    float32                       Distance = 0.0f;
    // The height or the normal came from a page coarser than the finest: a finest page there was not on the CPU.
    bool                          CoarseHeight = false;
};

// The march takes kTerrainMarchSteps + 1 coarse samples over the ray's span inside the terrain's box, so
// it reaches the whole terrain at any size. kTerrainMarchRefineIters halvings then leave an interval of
// span / 131,072, whose midpoint is the hit: within 3.8 mm of the crossing for a 1 km span.
inline constexpr uint32 kTerrainMarchSteps = 512u;
inline constexpr uint32 kTerrainMarchRefineIters = 8u;

namespace Detail
{
// The first t of [tEnter, tExit] where a vertical ray is at or below the ground: `tEnter` when it starts there,
// up or down, else the crossing of a ray that comes down. One height answers for the whole ray, so the crossing
// is exact.
template <typename SampleHeightFn>
inline bool IntersectGroundUnderVerticalRay(const Mathematics::Ray3D& ray, float32 tEnter, float32 tExit,
                                            SampleHeightFn& sampleHeight, float32& outT, Mathematics::Vector3& outPos)
{
    float32 groundY = 0.0f;
    if (!sampleHeight(ray.origin.x, ray.origin.z, groundY))
        return false;
    float32 t = tEnter;
    if (ray.origin.y + ray.direction.y * tEnter > groundY)
    {
        if (!(ray.direction.y < 0.0f))
            return false;
        t = (groundY - ray.origin.y) / ray.direction.y;
        if (t > tExit)
            return false;
    }
    outT = t;
    outPos = ray.origin + ray.direction * t;
    return true;
}
} // namespace Detail

// Finds the first crossing of a heightfield inside its AABB: `outT` in the ray's own units, at most `tMax`, and
// `outPos`. A vertical ray reads the one height under it, any other ray marches. The ray, the AABB, `outPos` and
// sampleHeight(x, z, outY) are in one frame; sampleHeight is false where the terrain has no height.
template <typename SampleHeightFn>
inline bool MarchTerrainSurface(const Mathematics::Ray3D& ray,
                                const Mathematics::Vector3& aabbMin,
                                const Mathematics::Vector3& aabbMax,
                                float32 tMax, SampleHeightFn&& sampleHeight,
                                float32& outT, Mathematics::Vector3& outPos)
{
    // Ray-AABB slab clip -> [tEnter, tExit], clamped to [0, tMax].
    constexpr float32 kParallelEps = 1e-8f;
    float32 tEnter = 0.0f;
    float32 tExit = tMax;
    for (std::size_t a = 0; a < 3; ++a)
    {
        if (std::abs(ray.direction[a]) < kParallelEps)
        {
            if (ray.origin[a] < aabbMin[a] || ray.origin[a] > aabbMax[a])
                return false; // parallel to this slab and outside it: no intersection
            continue;
        }
        float32 t0 = (aabbMin[a] - ray.origin[a]) / ray.direction[a];
        float32 t1 = (aabbMax[a] - ray.origin[a]) / ray.direction[a];
        if (t0 > t1)
            std::swap(t0, t1);
        tEnter = std::max(tEnter, t0);
        tExit = std::min(tExit, t1);
    }
    if (tEnter > tExit)
        return false; // ray misses the terrain's bounding box entirely

    // Only exact zeros count as vertical: a slope of any size moves the ray over ground of other heights.
    if (ray.direction.x == 0.0f && ray.direction.z == 0.0f)
        return Detail::IntersectGroundUnderVerticalRay(ray, tEnter, tExit, sampleHeight, outT, outPos);

    const float32 span = tExit - tEnter;
    const float32 stepSize = span / static_cast<float32>(kTerrainMarchSteps);

    // Coarse march: first sample whose ray height is at/below the surface brackets the hit.
    for (uint32 i = 0; i <= kTerrainMarchSteps; ++i)
    {
        const float32 t = tEnter + stepSize * static_cast<float32>(i);
        if (t > tExit)
            break;

        const Mathematics::Vector3 p = ray.origin + ray.direction * t;
        float32 surfY;
        if (!sampleHeight(p.x, p.z, surfY))
            continue; // outside the footprint / non-resident tile: not a crossing here
        if (p.y > surfY)
            continue; // above the surface: keep marching

        // Crossed at or before `t`. Bracket [loT, hiT] with loT above, hiT at/below.
        float32 loT = (i > 0) ? (tEnter + stepSize * static_cast<float32>(i - 1)) : tEnter;
        float32 hiT = t;
        for (uint32 r = 0; r < kTerrainMarchRefineIters; ++r)
        {
            const float32 mid = (loT + hiT) * 0.5f;
            const Mathematics::Vector3 m = ray.origin + ray.direction * mid;
            float32 mh;
            if (!sampleHeight(m.x, m.z, mh))
            {
                hiT = mid; // treat an out-of-footprint sample as above the surface
                continue;
            }
            if (m.y > mh)
                loT = mid;
            else
                hiT = mid;
        }
        outT = (loT + hiT) * 0.5f;
        outPos = ray.origin + ray.direction * outT;
        return true;
    }
    return false;
}

// The chord march takes 512 coarse samples inside the reference sphere, then halves the first bracket. A coarse step
// is up to min(2 radius, reach) / 512, so the march can step over a feature narrower than that. 32 halvings in
// double close the bracket to 6 micrometers for a chord of 2 Earth radii.
inline constexpr uint32 kPlanetChordMarchSteps = 512u;
inline constexpr uint32 kPlanetChordRefineIters = 32u;

namespace Detail
{
// The signed gap |p| - (radius + height(p)) at p = origin + direction * t, in double: positive above the displaced
// ground. The height takes p, rounded to 32 bits, as its direction from the center.
template <typename HeightFn>
inline float64 PlanetSurfaceGap(const Mathematics::Vector3F64& origin, const Mathematics::Vector3F64& direction,
                                float64 radius, HeightFn& heightAboveRadius, float64 t)
{
    const Mathematics::Vector3F64 point = origin + direction * t;
    const Mathematics::Vector3 heightDirection(point);
    return point.Length() - (radius + heightAboveRadius(heightDirection.x, heightDirection.y, heightDirection.z));
}
} // namespace Detail

// The first crossing of the displaced planet surface along [0, tEnd], in double about the planet's center: the first
// coarse sample on or below the ground brackets it, and bisection closes it. `direction` is unit and `outT` is in units
// of `direction`. False when the span stays above the ground, or when the origin is already below the ground.
template <typename HeightFn>
inline bool MarchPlanetChordSurface(const Mathematics::Vector3F64& origin, const Mathematics::Vector3F64& direction,
                                    float64 radius, float64 tEnd, HeightFn& heightAboveRadius,
                                    float64& outT)
{
    if (!(tEnd > 0.0))
        return false;

    if (Detail::PlanetSurfaceGap(origin, direction, radius, heightAboveRadius, 0.0) <= 0.0)
        return false;

    const float64 stepSize = tEnd / static_cast<float64>(kPlanetChordMarchSteps);
    float64 loT = 0.0;
    for (uint32 i = 1; i <= kPlanetChordMarchSteps; ++i)
    {
        const float64 t = stepSize * static_cast<float64>(i);
        if (Detail::PlanetSurfaceGap(origin, direction, radius, heightAboveRadius, t) > 0.0)
        {
            loT = t; // still above the surface: keep marching
            continue;
        }

        float64 hiT = t;
        for (uint32 r = 0; r < kPlanetChordRefineIters; ++r)
        {
            const float64 mid = (loT + hiT) * 0.5;
            if (Detail::PlanetSurfaceGap(origin, direction, radius, heightAboveRadius, mid) > 0.0)
                loT = mid;
            else
                hiT = mid;
        }
        outT = (loT + hiT) * 0.5;
        return true;
    }
    return false;
}

// Ray -> the displaced surface of a planet of `radius`, in double about its center: `origin` is from the center and
// `direction` is not zero. Outside the reference sphere it refines the near root; inside, it marches the chord.
// `outT` is in the ray's units and below `tMax`; `outOffset` is the hit from the center.
template <typename HeightFn>
inline bool SolvePlanetSurfaceHit(const Mathematics::Vector3F64& origin, const Mathematics::Vector3& direction,
                                  float32 radius, float32 tMax, HeightFn&& heightAboveRadius, float32& outT,
                                  Mathematics::Vector3F64& outOffset, Mathematics::Vector3& outNormal)
{
    if (!(radius > 0.0f))
        return false;
    const Mathematics::Vector3F64 rayDirection(direction);
    const float64 directionLength = rayDirection.Length();
    if (!(directionLength > 0.0))
        return false;

    const Mathematics::Vector3F64 unitDirection = rayDirection / directionLength;
    const float64 sphereRadius = radius;
    const float64 halfB = Mathematics::Vector3F64::Dot(origin, unitDirection);
    const float64 offsetSquaredBeyondRadius =
        Mathematics::Vector3F64::Dot(origin, origin) - sphereRadius * sphereRadius;
    const float64 discriminant = halfB * halfB - offsetSquaredBeyondRadius;
    if (discriminant < 0.0)
        return false;
    const float64 root = std::sqrt(discriminant);

    float64 tUnit = 0.0;
    if (offsetSquaredBeyondRadius > 0.0)
    {
        // Outside the reference sphere. A negative near root here means the whole sphere is
        // behind the origin (root < |halfB| outside the sphere, so the far root is negative too).
        tUnit = -halfB - root;
        if (tUnit < 0.0)
            return false;
        CBTTerrain::RefinePlanetHit(origin, unitDirection, sphereRadius, heightAboveRadius, tUnit);
    }
    else
    {
        // Inside (or on) the reference sphere: march the chord up to where the ray leaves it,
        // capped by the caller's reach so the walk is never longer than the useful range.
        const float64 tExit = -halfB + root;
        const float64 tEnd = std::min(tExit, static_cast<float64>(tMax) * directionLength);
        if (!MarchPlanetChordSurface(origin, unitDirection, sphereRadius, tEnd, heightAboveRadius, tUnit))
            return false;
    }

    // The solve ran on a unit direction; report t in the caller's ray units so it is
    // comparable with `tMax` and with the planar march's t.
    const float64 t = tUnit / directionLength;
    if (t < 0.0 || t >= tMax)
        return false;

    outT = static_cast<float32>(t);
    outOffset = origin + unitDirection * tUnit;
    outNormal = Mathematics::Vector3(outOffset.Normalize());
    return true;
}

/// SolvePlanetSurfaceHit for a planet centered at `center` (world meters): the ray's origin is taken from the center
/// in double, and `outPos` is the center plus the solved offset, added in double. `heightAboveRadius` takes directions
/// from the center, rounded to 32 bits. `outNormal` is the outward radial direction at the hit.
template <typename HeightFn>
inline bool SolvePlanetWorldHit(const Mathematics::WorldRay& ray, const Mathematics::WorldPosition& center,
                                float32 radius, float32 tMax, HeightFn&& heightAboveRadius, float32& outT,
                                Mathematics::WorldPosition& outPos, Mathematics::Vector3& outNormal)
{
    Mathematics::Vector3F64 offset;
    if (!SolvePlanetSurfaceHit(ray.Origin.ExactOffsetFrom(center), ray.Direction, radius, tMax, heightAboveRadius,
                               outT, offset, outNormal))
        return false;
    outPos = center + offset;
    return true;
}

/// The drawn planet's height above its radius by direction (CBTRenderFeature::SampleSphereSurfaceHeight),
/// as SolvePlanetSurfaceHit and the planet gizmos call it. A direction with no page on the CPU answers 0
/// and sets Missed: the caller then reports no hit.
struct DrawnPlanetHeight
{
    const CBTTerrainECS::CBTRenderFeature& Feature;
    bool Missed = false;

    float32 operator()(float32 dx, float32 dy, float32 dz);
};

// Casts `ray` at the terrain and returns the closest hit within `maxDistance`. A planar terrain is tested in the frame
// of the ray's exact origin; `heights` is what a planar hit on a coarse height page does. A planet is solved in the
// frame of its center against the displaced sphere it draws, never against its residual heightfield.
bool RaycastTerrain(const Mathematics::WorldRay& ray,
                    GameEngine::ECS::World& world,
                    float32 maxDistance,
                    TerrainPickHeights heights,
                    TerrainPickHit& outHit);

}
