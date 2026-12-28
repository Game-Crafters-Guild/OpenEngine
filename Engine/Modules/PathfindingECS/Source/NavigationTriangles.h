#pragma once

#include "Types/Types.h"

#include <algorithm>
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

    // Keep every vertex so the Y bounds that quantize the tile's heights stay the same.
    // Reject a triangle only when all three corners lie beyond the same side of the rectangle.
    void CullOutsideXZ(float32 minX, float32 minZ, float32 maxX, float32 maxZ)
    {
        size_t kept = 0;
        for (size_t first = 0; first + 2 < Indices.size(); first += 3)
        {
            const float32* a = Vertices.data() + static_cast<size_t>(Indices[first]) * 3;
            const float32* b = Vertices.data() + static_cast<size_t>(Indices[first + 1]) * 3;
            const float32* c = Vertices.data() + static_cast<size_t>(Indices[first + 2]) * 3;
            if ((a[0] < minX && b[0] < minX && c[0] < minX) || (a[0] > maxX && b[0] > maxX && c[0] > maxX) ||
                (a[2] < minZ && b[2] < minZ && c[2] < minZ) || (a[2] > maxZ && b[2] > maxZ && c[2] > maxZ))
                continue;
            if (first != kept)
                std::copy_n(Indices.data() + first, 3, Indices.data() + kept);
            kept += 3;
        }
        Indices.resize(kept);
    }
};

} // namespace GameEngine::PathfindingECS
