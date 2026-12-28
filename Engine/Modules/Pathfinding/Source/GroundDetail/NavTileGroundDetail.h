#pragma once

#include "Types/Types.h"

#include <vector>

struct dtNavMeshCreateParams;
struct rcCompactHeightfield;
struct rcPolyMesh;

namespace GameEngine::Pathfinding
{

class NavGroundTriangles;

// The heights of one tile's polygons, read from the triangles that the tile is built from: each polygon corner
// is on the ground under it, and each detail mesh is within 2 cm of the ground or holds 128 triangles. Below a
// step (two faces that do not meet, or a face steeper than Max Slope) the surface rises to the step's edge.
class NavTileGroundDetail
{
public:
    // What the surface's settings allow, in meters.
    struct Limits
    {
        // How far below the top of a cell's span the ground of that cell can lie.
        float32 ReachDown = 0.0f;
        // The rise for each meter of a Max Slope slope: a steeper face is the side of a step.
        float32 MaxRise = 0.0f;
        // How far before a step the surface starts to rise to the step's edge.
        float32 StepReach = 0.0f;
    };

    // `cells` is the compact heightfield that `polygons` was built from, with its regions.
    NavTileGroundDetail(const rcPolyMesh& polygons, const rcCompactHeightfield& cells,
                        const NavGroundTriangles& ground, const Limits& limits);

    // Points `params` at the polygon vertices and the detail mesh, and sets the unit that the vertex heights
    // count in above the lowest height of `params`. `params` reads this object's arrays: it must not outlive it.
    void DescribeHeights(dtNavMeshCreateParams& params) const;

private:
    // Each polygon vertex as Detour takes it: X and Z in cells, and Y in m_HeightStep above the tile's lowest height.
    std::vector<uint16> m_PolygonVertices;
    float32 m_HeightStep = 0.0f;
    // For each polygon: its first detail vertex, its vertex count, its first triangle, its triangle count.
    std::vector<uint32> m_DetailMeshes;
    // X, Y, Z of each detail vertex in the chart's frame: a polygon's corners first, in the polygon's order.
    std::vector<float32> m_DetailVertices;
    // For each triangle: three vertices of its polygon's detail mesh, and its sides' boundary flags.
    std::vector<uint8> m_DetailTriangles;
};

} // namespace GameEngine::Pathfinding
