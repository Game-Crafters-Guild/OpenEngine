#include "SplineRecipes/PlacementGroundGap.h"

#include "Components/HierarchyQueries.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Transform.h"
#include "ECS/World.h"
#include "Mathematics/Matrix4x4.h"
#include "TerrainECS/SurfaceHeightQuery.h"

#include <algorithm>
#include <limits>

namespace GameEngine::SplineRecipes
{

namespace
{

using Mathematics::Vector3;

// How far off horizontal the underside may lean before its height above a world
// XZ stops being a measurement: cos(87 degrees). At that lean a centimetre of XZ
// is nineteen centimetres of height, so a gap would report where the probe was
// put rather than how the piece sits.
constexpr float32 kMinUndersideNormalYCosine = 0.05f;

// A world matrix column scaled by the box's half extent along it — the oriented
// box's half-axis, carrying rotation, scale, mirroring and shear alike.
Vector3 HalfAxis(const Mathematics::Matrix4x4& worldMatrix, int32 column, float32 halfExtent)
{
    const glm::vec4& axis = worldMatrix[column];
    return Vector3{axis.x * halfExtent, axis.y * halfExtent, axis.z * halfExtent};
}

} // namespace

void MeasurePieceGroundGap(const TerrainECS::SurfaceHeightQuery& ground,
                           const Mathematics::BoundingBox& localBox,
                           const Components::WorldTransform& transform, PieceGroundGap& out)
{
    // The underside is built in offsets from the piece's exact position; each probe's ground is read
    // at the position plus its offset, added in double.
    const Mathematics::WorldPosition position = transform.GetPosition();
    const Mathematics::Matrix4x4 worldMatrix = transform.ToMatrix4x4(Vector3{});
    out.Status = GroundGapStatus::NoGroundSampled;
    out.UndersideCenterY = 0.0f;
    out.Probes = {};
    out.MinGap = 0.0f;
    out.MaxGap = 0.0f;
    out.CenterGap = 0.0f;
    out.ProbesSampled = 0u;
    out.ProbesRequested = 0u;

    const Vector3 center = worldMatrix.TransformPoint(localBox.center);
    const Vector3 halfX = HalfAxis(worldMatrix, 0, localBox.halfExtents.x);
    const Vector3 halfY = HalfAxis(worldMatrix, 1, localBox.halfExtents.y);
    const Vector3 halfZ = HalfAxis(worldMatrix, 2, localBox.halfExtents.z);

    // The underside's plane normal is the cross product of the two half-axes that
    // span it — the actual edge vectors, so a non-uniform scale needs no inverse
    // transpose and a mirrored transform needs no special case.
    const Vector3 normal = Vector3::Cross(halfX, halfZ);
    const float32 normalLengthSq = Vector3::Dot(normal, normal);
    if (normalLengthSq <= 0.0f)
    {
        out.Status = GroundGapStatus::DegenerateFootprint;
        return;
    }
    if (normal.y * normal.y <=
        kMinUndersideNormalYCosine * kMinUndersideNormalYCosine * normalLengthSq)
    {
        out.Status = GroundGapStatus::UndersideNearVertical;
        return;
    }

    // Which local-Y face is the underside: the one that lies below the other at
    // EVERY XZ. Both faces are offsets of the box's mid-plane, so the sign of the
    // vertical offset to the +Y face names the lower one — and it names it
    // correctly for a mirrored transform, where the authored bottom face points
    // up.
    const float32 verticalOffsetToPositiveFace = Vector3::Dot(normal, halfY) / normal.y;
    const Vector3 undersideCenter =
        verticalOffsetToPositiveFace >= 0.0f ? center - halfY : center + halfY;

    // Probe 0 is the underside centre; 1..4 are its corners. Each probe is a
    // VERTEX of the underside quad (or its centre), so its height is the point's
    // own Y — nothing is extrapolated off the quad, and every probe XZ lies
    // inside the piece's true footprint.
    const Vector3 probePoints[kGroundGapProbeCount] = {
        undersideCenter, undersideCenter - halfX - halfZ, undersideCenter + halfX - halfZ,
        undersideCenter - halfX + halfZ, undersideCenter + halfX + halfZ};

    out.UndersideCenterY = static_cast<float32>(position.Y + undersideCenter.y);
    out.ProbesRequested = kGroundGapProbeCount;

    float32 minGap = std::numeric_limits<float32>::max();
    float32 maxGap = std::numeric_limits<float32>::lowest();
    for (uint32 i = 0u; i < kGroundGapProbeCount; ++i)
    {
        const Mathematics::WorldPosition point = position + probePoints[i];
        const Vector3 reported = point - Mathematics::WorldPosition{};
        GroundGapProbe& probe = out.Probes[i];
        probe.X = reported.x;
        probe.Z = reported.z;
        probe.UndersideY = reported.y;

        // A gap is a precision reading: a coarse level's height would report a gap the drawn ground
        // does not have, so a probe without the finest height there is left unsampled.
        TerrainECS::SurfaceHeightSample sample;
        if (!ground.SampleHeight(Mathematics::WorldPosition{point.X, 0.0, point.Z},
                                 TerrainECS::SurfaceHeightPolicy::RequireFinest, sample))
            continue;

        probe.GroundY = sample.Height;
        probe.Gap = static_cast<float32>(point.Y - static_cast<float64>(sample.Height));
        probe.Sampled = true;
        minGap = std::min(minGap, probe.Gap);
        maxGap = std::max(maxGap, probe.Gap);
        if (i == 0u)
            out.CenterGap = probe.Gap;
        ++out.ProbesSampled;
    }

    if (out.ProbesSampled == 0u)
        return;

    out.Status = GroundGapStatus::Measured;
    out.MinGap = minGap;
    out.MaxGap = maxGap;
}

void MeasureRouteGroundGaps(ECS::World& world, ECS::EntityHandle route,
                            const TerrainECS::SurfaceHeightQuery& ground,
                            std::vector<PieceGroundGap>& out)
{
    out.clear();

    std::vector<ECS::EntityHandle> children;
    Components::ChildrenOf(world, route, children);

    for (const ECS::EntityHandle child : children)
    {
        const auto* bounds = world.GetComponent<Components::LocalBounds>(child);
        const auto* worldTransform = world.GetComponent<Components::WorldTransform>(child);
        if (!bounds || !worldTransform)
            continue;

        PieceGroundGap gap{};
        gap.Piece = child;
        MeasurePieceGroundGap(ground, bounds->Box, *worldTransform, gap);
        out.push_back(gap);
    }
}

} // namespace GameEngine::SplineRecipes
