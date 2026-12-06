#pragma once

#include "Types/Types.h"

#include <vector>

namespace GameEngine::PathfindingECS
{

// Triangles in one frame: the input a navigation mesh tile or a grid bake reads.
struct NavigationTriangles
{
    std::vector<float32> Vertices; // XYZ interleaved
    std::vector<uint32> Indices;   // three per triangle, into Vertices

    uint32 VertexCount() const { return static_cast<uint32>(Vertices.size() / 3); }
    uint32 TriangleCount() const { return static_cast<uint32>(Indices.size() / 3); }
    void Clear();
};

} // namespace GameEngine::PathfindingECS
