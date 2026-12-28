#include "GroundDetail/NavTileGroundDetail.h"

#include "GroundDetail/NavGroundTriangles.h"
#include "GroundDetail/NavPolygonGroundDetail.h"
#include "Mathematics/Vector3.h"

#include <algorithm>
#include <array>
#include <cmath>

#if GE_PATHFINDING_BACKEND_DETOUR
#include <Recast.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#endif

namespace GameEngine::Pathfinding
{

#if GE_PATHFINDING_BACKEND_DETOUR

namespace
{

using Mathematics::Vector3;

// Cells. A corner with no triangle under it takes the height of the nearest triangle point this near.
constexpr float32 kNearestReachCells = 2.0f;
// Meters. The finest unit of a polygon vertex's height; a tile with more than 6.5 m of height takes a coarser one.
constexpr float32 kFinestHeightStep = 1.0e-4f;
// The largest height, in units, that Detour's 16-bit polygon vertex holds.
constexpr float32 kMaxVertexHeightUnits = 65535.0f;

} // namespace

NavTileGroundDetail::NavTileGroundDetail(const rcPolyMesh& polygons, const rcCompactHeightfield& cells,
                                         const NavGroundTriangles& ground, const Limits& limits)
{
    // Each polygon vertex stands on the highest triangle under it that its voxel height can come from; a
    // vertex past the rim of its ground takes the height of the nearest triangle point; else its voxel height.
    std::vector<float32> vertexHeights(static_cast<size_t>(polygons.nverts));
    const float32 joined = static_cast<float32>(NavPolygonGroundDetail::kJoinedCornerCells) * polygons.ch;
    float32 highest = polygons.bmin[1];
    for (size_t vertex = 0; vertex < vertexHeights.size(); ++vertex)
    {
        const uint16* cell = &polygons.verts[vertex * 3];
        const Vector3 voxel(polygons.bmin[0] + static_cast<float32>(cell[0]) * polygons.cs,
                            polygons.bmin[1] + static_cast<float32>(cell[1]) * polygons.ch,
                            polygons.bmin[2] + static_cast<float32>(cell[2]) * polygons.cs);
        NavGroundTriangles::Ground under;
        float32& height = vertexHeights[vertex];
        if (ground.FindHighest(voxel.x, voxel.z, voxel.y - limits.ReachDown - joined, voxel.y + joined, under))
            height = under.Height;
        else if (!ground.FindNearest(voxel, kNearestReachCells * polygons.cs, height))
            height = voxel.y;
        highest = std::max(highest, height);
    }

    NavPolygonGroundDetail detail(polygons, cells, ground, limits, vertexHeights);
    m_DetailMeshes.reserve(static_cast<size_t>(polygons.npolys) * 4);
    for (int32 polygon = 0; polygon < polygons.npolys; ++polygon)
    {
        detail.Build(polygon);
        const std::vector<Vector3>& points = detail.GetPoints();
        const std::vector<std::array<uint32, 3>>& triangles = detail.GetTriangles();
        m_DetailMeshes.insert(m_DetailMeshes.end(),
                              {static_cast<uint32>(m_DetailVertices.size() / 3), static_cast<uint32>(points.size()),
                               static_cast<uint32>(m_DetailTriangles.size() / 4), static_cast<uint32>(triangles.size())});
        for (const Vector3& point : points)
            m_DetailVertices.insert(m_DetailVertices.end(), point.v, point.v + 3);
        for (size_t triangle = 0; triangle < triangles.size(); ++triangle)
        {
            uint8 boundarySides = 0;
            for (uint32 side = 0; side < 3; ++side)
            {
                m_DetailTriangles.push_back(static_cast<uint8>(triangles[triangle][side]));
                if (detail.IsOutlineSide(triangle, side))
                    boundarySides |= static_cast<uint8>(DT_DETAIL_EDGE_BOUNDARY << (side * 2));
            }
            m_DetailTriangles.push_back(boundarySides);
        }
    }

    // The vertex heights count from the lowest height of the tile's geometry, which the tile keeps as its own
    // lowest height: Detour clamps a query's box to it.
    const float32 lowest = polygons.bmin[1];
    m_HeightStep = std::max((highest - lowest) / kMaxVertexHeightUnits, kFinestHeightStep);
    m_PolygonVertices.assign(polygons.verts, polygons.verts + vertexHeights.size() * 3);
    for (size_t vertex = 0; vertex < vertexHeights.size(); ++vertex)
    {
        const float32 units = std::round((vertexHeights[vertex] - lowest) / m_HeightStep);
        m_PolygonVertices[vertex * 3 + 1] = static_cast<uint16>(std::clamp(units, 0.0f, kMaxVertexHeightUnits));
    }
}

void NavTileGroundDetail::DescribeHeights(dtNavMeshCreateParams& params) const
{
    params.verts = m_PolygonVertices.data();
    params.ch = m_HeightStep;
    params.detailMeshes = m_DetailMeshes.data();
    params.detailVerts = m_DetailVertices.data();
    params.detailVertsCount = static_cast<int32>(m_DetailVertices.size() / 3);
    params.detailTris = m_DetailTriangles.data();
    params.detailTriCount = static_cast<int32>(m_DetailTriangles.size() / 4);
}

#endif // GE_PATHFINDING_BACKEND_DETOUR

} // namespace GameEngine::Pathfinding
