#pragma once

// The part of a directional cascade that its readers can sample, as a convex outline in the cascade's light NDC.
// An orthographic light casts each shadow along its own column, so a caster whose column misses the outline changes
// no reader's value. OnScheduleCulling keeps only the casters whose column reaches the outline.

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"

#include <array>
#include <cstdint>
#include <span>

namespace GameEngine::Mathematics
{
struct Matrix4x4;
struct Vector4;
} // namespace GameEngine::Mathematics

namespace GameEngine::Engine::Renderer
{

// A convex region of a cascade's light NDC (x, y), bounded by at most kMaxEdges edges. Edge i keeps the points p with
// Edges[i].x * p.x + Edges[i].y * p.y + Edges[i].z >= 0, where (Edges[i].x, Edges[i].y) is a unit normal that points
// in. All zero (EdgeCount 0) when the cascade culls to its side planes only.
struct CascadeCasterOutline
{
    // The cull has six planes per cascade: the far plane stays, and the outline takes the other five.
    static constexpr uint32_t kMaxEdges = 5;
    // The most reader points of one camera pose: the slice corners and two eye squares.
    static constexpr uint32_t kMaxPosePoints = 16;
    // The most camera poses that one outline holds: the pose that draws and the poses of the frames it may serve.
    static constexpr uint32_t kMaxReaderPoses = 3;
    // The most reader points that BuildCascadeCasterOutline takes.
    static constexpr uint32_t kMaxReaderPoints = kMaxPosePoints * kMaxReaderPoses;

    std::array<Mathematics::Vector3, kMaxEdges> Edges{};
    // Bit i set: edge i bounds the readers' hull. Clear: edge i is a side of the caster rectangle.
    uint32_t ReaderEdgeMask = 0;
    uint32_t EdgeCount = 0;
};

// The convex hull of `readerPointsNdc`, moved out by `reachNdc` and cut to `rectNdc` (xMin, yMin, xMax, yMax). Above
// kMaxEdges edges, it removes the edge whose removal adds the least area, so the outline only grows. Empty when the
// points enclose no area or the hull misses the rectangle. Allocates nothing.
CascadeCasterOutline BuildCascadeCasterOutline(std::span<const Mathematics::Vector2> readerPointsNdc, float reachNdc,
                                               const Mathematics::Vector4& rectNdc);

// True when each place within `reachNdc` of the hull of `readerPointsNdc` that lies in `rectNdc` lies inside each reader
// edge of `outline`, or outside it by `toleranceNdc` at most. The outline's rectangle edges are not tested: the
// footprint planes of every fit cull past them. True for an empty outline. Allocates nothing.
bool CascadeCasterOutlineHolds(const CascadeCasterOutline& outline,
                               std::span<const Mathematics::Vector2> readerPointsNdc, float reachNdc,
                               const Mathematics::Vector4& rectNdc, float toleranceNdc);

// Writes the edges of a non-empty `outline` as cull planes of the orthographic `lightVP` into planes[0, kMaxEdges). The
// slots after EdgeCount pass every caster. planes[5] (far) does not change.
void WriteCascadeCasterOutlinePlanes(const CascadeCasterOutline& outline, const Mathematics::Matrix4x4& lightVP,
                                     Mathematics::Vector4 planes[6]);

/// True only when the GPU cull also rejects the sphere at `center` with `radius` (the cull's margin applied) by a side
/// plane 0..3 of a cascade's cull `planes`, in the planes' space. It grows the sphere by half a meter and the dot
/// product roundoff. The depth clamps, so the near and far planes do not exclude.
bool OutsideCascadeCasterSides(const Mathematics::Vector3& center, float radius,
                               std::span<const Mathematics::Vector4, 6> planes);

} // namespace GameEngine::Engine::Renderer
