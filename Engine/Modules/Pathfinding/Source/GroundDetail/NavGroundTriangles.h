#pragma once

#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <cstddef>
#include <span>

namespace GameEngine::Memory
{
class ScratchScope;
}

namespace GameEngine::Pathfinding
{

// The triangles that a navigation mesh tile is built from, sorted into the cells of the tile's grid, so
// that the height of the ground at a point reads only the triangles of that point's cell. It keeps the
// views of the vertices and indices. Both inputs and the scratch scope must outlive the grid.
class NavGroundTriangles
{
public:
    // `coordinates` holds X, Y and Z of each vertex, and `indices` three vertices for each triangle. `gridMin`
    // is the minimum corner of the grid: `width` x `depth` cells of `cellSize` meters on X and Z.
    NavGroundTriangles(Memory::ScratchScope& scratch, std::span<const float32> coordinates,
                       std::span<const uint32> indices,
                       const Mathematics::Vector3& gridMin, float32 cellSize, int32 width, int32 depth);

    // The ground at a point: its height in meters, and the meters it rises for each meter along +X and +Z.
    struct Ground
    {
        float32 Height = 0.0f;
        float32 RiseX = 0.0f;
        float32 RiseZ = 0.0f;
    };

    // The highest triangle at (x, z) from `minY` to `maxY`. False when no triangle is there.
    bool FindHighest(float32 x, float32 z, float32 minY, float32 maxY, Ground& outGround) const;

    // The height of the triangle point nearest to `point`, among the triangles of the point's cell and of
    // the cells around it. False when that point is farther than `reach` meters.
    bool FindNearest(const Mathematics::Vector3& point, float32 reach, float32& outHeight) const;

private:
    // The cells that a triangle's box touches on X and Z, each range from its first cell to one past its last.
    struct CellRange
    {
        int32 MinX = 0;
        int32 MinZ = 0;
        int32 EndX = 0;
        int32 EndZ = 0;
    };

    template <typename Visitor>
    void VisitCell(std::size_t cell, Visitor visit) const;
    Mathematics::Vector3 Corner(uint32 triangle, uint32 corner) const;
    // False for a triangle with no area on X and Z (a vertical face), or outside the grid.
    bool FindCells(uint32 triangle, CellRange& outCells) const;
    // False for a point outside the grid.
    bool FindCell(float32 x, float32 z, int32& outCellX, int32& outCellZ) const;

    std::span<const float32> m_Coordinates;
    std::span<const uint32> m_Indices;
    Mathematics::Vector3 m_GridMin;
    float32 m_InverseCellSize = 0.0f;
    int32 m_Width = 0;
    int32 m_Depth = 0;
    // Cell (x, z) starts at m_CellStarts[x + z * m_Width] and ends at the next start.
    // A nonempty grid uses one index array, wide enough for the last input triangle.
    std::span<std::size_t> m_CellStarts;
    std::span<uint16> m_CompactTriangles;
    std::span<uint32> m_WideTriangles;
};

} // namespace GameEngine::Pathfinding
