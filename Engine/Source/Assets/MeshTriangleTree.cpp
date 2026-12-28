#include "MeshTriangleTree.h"

#include "Assets/ModelAsset.h"
#include "Mathematics/Geometry.h"
#include "SceneBvh/ThreadedBvhBuilder.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine {

namespace {

Vector<float> PositionsOf(std::span<const Vertex> vertices) {
    Vector<float> positions;
    positions.reserve(vertices.size() * 3);
    for (const Vertex& vertex : vertices)
        positions.insert(positions.end(), vertex.Position, vertex.Position + 3);
    return positions;
}

float LargestCoordinate(const Mathematics::AABB& bounds) {
    float largest = 0.0f;
    for (const Mathematics::Vector3& corner : {bounds.min, bounds.max})
        largest = std::max({largest, std::abs(corner.x), std::abs(corner.y), std::abs(corner.z)});
    return largest;
}

} // namespace

MeshTriangleTree::MeshTriangleTree(std::span<const Vertex> vertices, std::span<const uint32> indices) {
    // The builder reads an empty index list as one triangle for each three vertices.
    if (indices.empty())
        return;
    // The nearest point of a triangle is a sum of its corners, so it leaves their box by a few roundings at most.
    constexpr float kRelativeRounding = 4.0e-6f;
    const Vector<float> positions = PositionsOf(vertices);
    SceneBvh::MeshGeometryView view;
    view.Positions = positions;
    view.Indices = indices;
    m_Tree = SceneBvh::ThreadedBvhBuilder::Build(view);
    m_BoxSlack = kRelativeRounding * LargestCoordinate(m_Tree.LocalBounds);
}

const uint32* MeshTriangleTree::CornersOf(uint32 triangle) const {
    return &m_Tree.TriangleIndices[static_cast<size_t>(triangle) * SceneBvh::kTriangleIndexStride];
}

float MeshTriangleTree::DistanceSquared(const Mathematics::Vector3& point, uint32 triangle) {
    ++m_MeasuredTriangleCount;
    const auto positionOf = [this](uint32 vertex) {
        const float* record = &m_Tree.VertexData[static_cast<size_t>(vertex) * SceneBvh::kVertexDataStrideFloats];
        return Mathematics::Vector3(record[0], record[1], record[2]);
    };
    const uint32* corners = CornersOf(triangle);
    const Mathematics::Vector3 nearest = Mathematics::ClosestPointOnTriangle(
        point, positionOf(corners[0]), positionOf(corners[1]), positionOf(corners[2]));
    return (nearest - point).LengthSquared();
}

template <typename Visit>
void MeshTriangleTree::VisitNear(const Mathematics::Vector3& point, const float& reach, const Visit& visit) const {
    const uint32* nodes = m_Tree.Nodes.data();
    const uint32 nodeCount = m_Tree.NodeCount();
    for (uint32 node = 0; node < nodeCount;) {
        const Mathematics::AABB box = SceneBvh::DecodeNodeBounds(nodes, node);
        const uint32 leaf = SceneBvh::DecodeNodeLeafWord(nodes, node);
        const bool isNear = (Mathematics::ClosestPointOnAABB(point, box) - point).LengthSquared() <= reach * reach;
        if (isNear && SceneBvh::IsInteriorLeafWord(leaf)) {
            ++node;
            continue;
        }
        node = SceneBvh::DecodeNodeMissLink(nodes, node);
        if (!isNear)
            continue;
        const uint32 first = SceneBvh::DecodeLeafTriangleOffset(leaf);
        const uint32 end = first + SceneBvh::DecodeLeafTriangleCount(leaf);
        for (uint32 triangle = first; triangle < end; ++triangle)
            if (visit(triangle))
                return;
    }
}

bool MeshTriangleTree::TouchesAnotherPart(const Mathematics::Vector3& point, std::span<const uint32> partOfVertex,
                                          uint32 part, float distance) {
    if (m_Tree.IsEmpty())
        return false;
    const auto touches = [&](uint32 triangle) {
        return partOfVertex[CornersOf(triangle)[0]] != part && DistanceSquared(point, triangle) <= distance * distance;
    };
    if (touches(m_LastTriangle))
        return true;
    bool isTouching = false;
    VisitNear(point, distance + m_BoxSlack, [&](uint32 triangle) {
        if (!touches(triangle))
            return false;
        m_LastTriangle = triangle;
        isTouching = true;
        return true;
    });
    return isTouching;
}

float MeshTriangleTree::NearestDistanceSquared(const Mathematics::Vector3& point, float closeEnoughSquared) {
    if (m_Tree.IsEmpty())
        return std::numeric_limits<float>::max();
    // A triangle with a corner that is no number has no distance, and every comparison with it is false.
    float nearest = std::min(std::numeric_limits<float>::max(), DistanceSquared(point, m_LastTriangle));
    if (nearest <= closeEnoughSquared)
        return nearest;
    float reach = std::sqrt(nearest) + m_BoxSlack;
    VisitNear(point, reach, [&](uint32 triangle) {
        const float distanceSquared = DistanceSquared(point, triangle);
        if (!(distanceSquared < nearest))
            return false;
        nearest = distanceSquared;
        reach = std::sqrt(nearest) + m_BoxSlack;
        m_LastTriangle = triangle;
        return nearest <= closeEnoughSquared;
    });
    return nearest;
}

} // namespace GameEngine
