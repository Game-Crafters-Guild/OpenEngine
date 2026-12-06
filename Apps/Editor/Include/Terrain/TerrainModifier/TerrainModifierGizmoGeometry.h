#pragma once

// Pure geometry for terrain-modifier volume gizmos (display-only, read-only).
//
// Produces world-space line-list outlines for a modifier's footprint on planar
// AND spherical (planet) terrains. There are no ECS / render / service
// dependencies here — the gizmo class feeds these outlines to
// GizmoRenderContext. Kept header-only and dependency-light so it is unit-
// testable in isolation, which is also what enforces the #530 lesson: gizmo
// geometry is a pure function of the modifier's parameters and can never reach
// the modifier system's bake / dirty path.
//
// The spherical projection inverts the sphere bake's tangent meters l0 = R*dot(dir, TangentX) and
// l1 = R*dot(dir, TangentZ) in the bake's own frame (TerrainECS::PlanetModifierFrame), so the ring
// is the set of surface directions that the bake weights.

#include <cmath>
#include <cstdint>
#include <iterator>
#include <vector>

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/YawRotation.h"
#include "TerrainECS/Planet/PlanetModifierFrame.h"

namespace GameEngine::Editor::SceneTools::ModifierGizmoGeometry
{

// The footprint outline the modifier stack weights against. Disc = circle
// (Radius); Rect = axis-aligned rectangle (RectHalfX/Z) rotated about +Y by yaw.
// Spline modifiers are drawn from their resolved path by the gizmo, not here.
enum class FootprintShape : std::uint8_t
{
    Disc,
    Rect,
};

// The footprint's ordered offsets (l0, l1) in meters: world XZ from the modifier on a plane, tangent-plane
// meters about the modifier direction on a sphere. Rect corners are turn.ToWorld(±halfX, ±halfZ): the
// inverse of the turn that ComputeWeight and SphereShapeWeight apply to a sample.
inline void ComputeFootprintLocalRing(std::vector<Mathematics::Vector2>& out,
                                      FootprintShape shape, float radius, float rectHalfX,
                                      float rectHalfZ, const Mathematics::YawRotation& turn,
                                      std::uint32_t segments)
{
    out.clear();
    if (shape == FootprintShape::Rect)
    {
        const Mathematics::Vector2 corners[] = {
            {rectHalfX, rectHalfZ},
            {-rectHalfX, rectHalfZ},
            {-rectHalfX, -rectHalfZ},
            {rectHalfX, -rectHalfZ},
        };
        out.reserve(std::size(corners));
        for (const Mathematics::Vector2& corner : corners)
            out.push_back(turn.ToWorld(corner.x, corner.y));
        return;
    }

    const std::uint32_t count = segments < 3u ? 3u : segments;
    out.reserve(count);
    constexpr float kTwoPi = 6.28318530717958647692f;
    for (std::uint32_t i = 0; i < count; ++i)
    {
        const float a = kTwoPi * static_cast<float>(i) / static_cast<float>(count);
        out.emplace_back(radius * std::cos(a), radius * std::sin(a));
    }
}

// Append a closed loop of line segments (consecutive from, to endpoint pairs, the
// layout GizmoRenderContext::DrawColoredLines consumes) connecting `points` in
// order, with the last point joined back to the first.
inline void AppendClosedLoopSegments(std::vector<Mathematics::Vector3>& out,
                                     const std::vector<Mathematics::Vector3>& points)
{
    const std::size_t n = points.size();
    if (n < 2u)
        return;
    out.reserve(out.size() + n * 2u);
    for (std::size_t i = 0; i < n; ++i)
    {
        out.push_back(points[i]);
        out.push_back(points[(i + 1u) % n]);
    }
}

// ---- planar footprint outline (XZ plane) -----------------------------------

// Ordered world-space ring points of a planar footprint at height `y`. The
// footprint-local offset (l0, l1) maps directly to a world XZ offset from the
// modifier position, turned with the entity: +yaw sends +Z toward +X.
inline void ComputePlanarRingPoints(std::vector<Mathematics::Vector3>& out, FootprintShape shape,
                                    float centerX, float y, float centerZ, float radius,
                                    float rectHalfX, float rectHalfZ, float yawRadians,
                                    std::uint32_t segments)
{
    std::vector<Mathematics::Vector2> local;
    ComputeFootprintLocalRing(local, shape, radius, rectHalfX, rectHalfZ,
                              Mathematics::YawRotation::FromRadians(yawRadians), segments);
    out.clear();
    out.reserve(local.size());
    for (const Mathematics::Vector2& p : local)
        out.emplace_back(centerX + p.x, y, centerZ + p.y);
}

// Closed planar footprint outline as a DrawColoredLines-ready line list.
inline void AppendPlanarFootprint(std::vector<Mathematics::Vector3>& out, FootprintShape shape, float centerX,
                                  float y, float centerZ, float radius, float rectHalfX,
                                  float rectHalfZ, float yawRadians, std::uint32_t segments)
{
    std::vector<Mathematics::Vector3> pts;
    ComputePlanarRingPoints(pts, shape, centerX, y, centerZ, radius, rectHalfX, rectHalfZ,
                            yawRadians, segments);
    AppendClosedLoopSegments(out, pts);
}

// ---- spherical (planet) projection -----------------------------------------

// The unit surface direction at the tangent offset (l0, l1) meters, found in double: the inverse of the
// bake's l0 = R*dot(dir, TangentX). A footprint wider than the hemisphere stops at the horizon (the
// radicand clamps at 0), and the result is normalized again.
inline Mathematics::Vector3 TangentOffsetToDirection(const TerrainECS::PlanetModifierFrame& frame, float radius,
                                                     float l0, float l1)
{
    const double inverseRadius = radius > 0.0f ? 1.0 / static_cast<double>(radius) : 0.0;
    const double alongX = l0 * inverseRadius;
    const double alongZ = l1 * inverseRadius;
    const double radicand = 1.0 - alongX * alongX - alongZ * alongZ;
    const double up = radicand > 0.0 ? std::sqrt(radicand) : 0.0;
    const Mathematics::Vector3F64 direction = frame.Direction * up + frame.TangentX * alongX + frame.TangentZ * alongZ;
    const double length = direction.Length();
    return length > 0.0 ? static_cast<Mathematics::Vector3>(direction / length) : Mathematics::Vector3{};
}

// Ordered world-space points of a footprint projected onto the sphere of
// `radius` centred at `planetCenter`. `heightAbove(dx, dy, dz)` lifts each point
// off the base sphere onto the visible relief / sculpt surface; pass a functor
// returning 0 for the base sphere. Each point is
// planetCenter + dir * (radius + heightAbove(dir)).
template <typename HeightFn>
inline void ComputeSphereProjectedRingPoints(std::vector<Mathematics::Vector3>& out,
                                             const Mathematics::Vector3& planetCenter,
                                             const TerrainECS::PlanetModifierFrame& frame, float radius,
                                             FootprintShape shape, float footprintRadius,
                                             float rectHalfX, float rectHalfZ, float yawRadians,
                                             std::uint32_t segments, HeightFn&& heightAbove)
{
    out.clear();
    if (!frame.Valid || radius <= 0.0f)
        return;
    // The frame (TangentX, Direction, TangentZ) has the other handedness to (X, Y, Z), so the sphere bake's turn by
    // yaw is a turn by -yaw in (l0, l1).
    std::vector<Mathematics::Vector2> local;
    ComputeFootprintLocalRing(local, shape, footprintRadius, rectHalfX, rectHalfZ,
                              Mathematics::YawRotation::FromRadians(-yawRadians), segments);
    out.reserve(local.size());
    for (const Mathematics::Vector2& p : local)
    {
        const Mathematics::Vector3 dir = TangentOffsetToDirection(frame, radius, p.x, p.y);
        const float h = static_cast<float>(heightAbove(dir.x, dir.y, dir.z));
        out.push_back(planetCenter + dir * (radius + h));
    }
}

// Closed spherical footprint outline as a DrawColoredLines-ready line list.
template <typename HeightFn>
inline void AppendSphereFootprint(std::vector<Mathematics::Vector3>& out,
                                  const Mathematics::Vector3& planetCenter,
                                  const TerrainECS::PlanetModifierFrame& frame,
                                  float radius, FootprintShape shape, float footprintRadius,
                                  float rectHalfX, float rectHalfZ, float yawRadians,
                                  std::uint32_t segments, HeightFn&& heightAbove)
{
    std::vector<Mathematics::Vector3> pts;
    ComputeSphereProjectedRingPoints(pts, planetCenter, frame, radius, shape, footprintRadius,
                                     rectHalfX, rectHalfZ, yawRadians, segments,
                                     std::forward<HeightFn>(heightAbove));
    AppendClosedLoopSegments(out, pts);
}

} // namespace GameEngine::Editor::SceneTools::ModifierGizmoGeometry
