#pragma once

// The triangles of one index list in a tree, for the questions of the LOD generator about near triangles
// (MeshLODGenerator.cpp): the contact seams, and the measured distance of a level to LOD0.

#include "Mathematics/Vector3.h"
#include "SceneBvh/ThreadedBvh.h"
#include "Types/Types.h"

#include <span>

namespace GameEngine {

struct Vertex;

// A question costs the triangles near its point, however many there are and however far one lies from the others.
class MeshTriangleTree {
public:
    MeshTriangleTree(std::span<const Vertex> vertices, std::span<const uint32> indices);

    // Whether `point` lies within `distance` of a triangle of another part than `part`. `partOfVertex` holds the part of
    // each vertex.
    bool TouchesAnotherPart(const Mathematics::Vector3& point, std::span<const uint32> partOfVertex, uint32 part,
                            float distance);

    // The squared distance from `point` to the nearest triangle. The search stops at the first triangle within
    // `closeEnoughSquared` and gives its distance. The largest float when there is no triangle.
    float NearestDistanceSquared(const Mathematics::Vector3& point, float closeEnoughSquared);

    // How many distances to a triangle all questions so far measured.
    uint64 MeasuredTriangleCountForTest() const { return m_MeasuredTriangleCount; }

private:
    // `triangle` is a place in the order of the tree.
    const uint32* CornersOf(uint32 triangle) const;
    float DistanceSquared(const Mathematics::Vector3& point, uint32 triangle);
    // Calls `visit(triangle)` for each triangle whose box comes within `reach` of `point`, until it returns true. `visit`
    // may make `reach` smaller.
    template <typename Visit>
    void VisitNear(const Mathematics::Vector3& point, const float& reach, const Visit& visit) const;

    SceneBvh::ThreadedBvh m_Tree;
    // More than the rounding of a position. The box of a node may lie this much farther than its triangles.
    float m_BoxSlack = 0.0f;
    // The triangle that answered the last question. The next point is often its neighbor, so it asks this one first.
    uint32 m_LastTriangle = 0;
    uint64 m_MeasuredTriangleCount = 0;
};

} // namespace GameEngine
