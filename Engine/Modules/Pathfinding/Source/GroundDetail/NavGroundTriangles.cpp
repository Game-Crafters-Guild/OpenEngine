#include "GroundDetail/NavGroundTriangles.h"

#include "Mathematics/Geometry.h"
#include "Memory/ScratchScope.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine::Pathfinding
{

namespace
{

// Square meters. A triangle with less than this doubled area on X and Z is a vertical face: it has no one
// height at a point.
constexpr float32 kMinDoubledArea = 1.0e-10f;
// A point this far outside a side, as a share of the triangle, is on the side: the two triangles that share
// a side both hold the points on it.
constexpr float32 kSideSlack = 1.0e-4f;

// Triangle abc at (x, z). False when (x, z) is outside the triangle, or the triangle is a vertical face.
bool FindGroundOnTriangle(const Mathematics::Vector3& a, const Mathematics::Vector3& b, const Mathematics::Vector3& c,
                          float32 x, float32 z, NavGroundTriangles::Ground& outGround)
{
    const float32 abX = b.x - a.x;
    const float32 abZ = b.z - a.z;
    const float32 acX = c.x - a.x;
    const float32 acZ = c.z - a.z;
    const float32 doubledArea = abX * acZ - acX * abZ;
    if (std::abs(doubledArea) < kMinDoubledArea)
        return false;
    const float32 towardB = ((x - a.x) * acZ - acX * (z - a.z)) / doubledArea;
    const float32 towardC = (abX * (z - a.z) - (x - a.x) * abZ) / doubledArea;
    if (towardB < -kSideSlack || towardC < -kSideSlack || towardB + towardC > 1.0f + kSideSlack)
        return false;
    const float32 abY = b.y - a.y;
    const float32 acY = c.y - a.y;
    outGround.Height = a.y + towardB * abY + towardC * acY;
    outGround.RiseX = (abY * acZ - acY * abZ) / doubledArea;
    outGround.RiseZ = (acY * abX - abY * acX) / doubledArea;
    return true;
}

} // namespace

NavGroundTriangles::NavGroundTriangles(Memory::ScratchScope& scratch, std::span<const float32> coordinates,
                                       std::span<const uint32> indices,
                                       const Mathematics::Vector3& gridMin, float32 cellSize, int32 width, int32 depth)
    : m_Coordinates(coordinates), m_Indices(indices), m_GridMin(gridMin), m_InverseCellSize(1.0f / cellSize),
      m_Width(width), m_Depth(depth)
{
    // Count into each cell's own slot. The prefix sum gives its exclusive end, plus the total in the final slot.
    m_CellStarts = scratch.AllocateArray<std::size_t>(static_cast<size_t>(width) * depth + 1);
    const uint32 triangleCount = static_cast<uint32>(indices.size() / 3);
    CellRange cells;
    for (uint32 triangle = 0; triangle < triangleCount; ++triangle)
    {
        if (!FindCells(triangle, cells))
            continue;
        for (int32 z = cells.MinZ; z < cells.EndZ; ++z)
            for (int32 x = cells.MinX; x < cells.EndX; ++x)
                ++m_CellStarts[static_cast<size_t>(x) + static_cast<size_t>(z) * width];
    }
    for (size_t cell = 1; cell < m_CellStarts.size(); ++cell)
        m_CellStarts[cell] += m_CellStarts[cell - 1];

    if (m_CellStarts.back() == 0)
        return;
    if (triangleCount - 1 <= std::numeric_limits<uint16>::max())
        m_CompactTriangles = scratch.AllocateArrayForOverwrite<uint16>(m_CellStarts.back());
    else
        m_WideTriangles = scratch.AllocateArrayForOverwrite<uint32>(m_CellStarts.back());
    // Fill backward to turn each end into a start while preserving input order for equal heights and distances.
    for (uint32 remaining = triangleCount; remaining > 0; --remaining)
    {
        const uint32 triangle = remaining - 1;
        if (!FindCells(triangle, cells))
            continue;
        for (int32 z = cells.MinZ; z < cells.EndZ; ++z)
            for (int32 x = cells.MinX; x < cells.EndX; ++x)
            {
                const size_t entry = --m_CellStarts[static_cast<size_t>(x) + static_cast<size_t>(z) * width];
                if (!m_CompactTriangles.empty())
                    m_CompactTriangles[entry] = static_cast<uint16>(triangle);
                else
                    m_WideTriangles[entry] = triangle;
            }
    }
}

template <typename Visitor>
void NavGroundTriangles::VisitCell(std::size_t cell, Visitor visit) const
{
    const std::size_t first = m_CellStarts[cell];
    const std::size_t end = m_CellStarts[cell + 1];
    if (!m_CompactTriangles.empty())
    {
        for (std::size_t i = first; i < end; ++i)
            visit(m_CompactTriangles[i]);
    }
    else
    {
        for (std::size_t i = first; i < end; ++i)
            visit(m_WideTriangles[i]);
    }
}

bool NavGroundTriangles::FindHighest(float32 x, float32 z, float32 minY, float32 maxY, Ground& outGround) const
{
    int32 cellX = 0;
    int32 cellZ = 0;
    if (!FindCell(x, z, cellX, cellZ))
        return false;
    const size_t cell = static_cast<size_t>(cellX) + static_cast<size_t>(cellZ) * m_Width;
    bool found = false;
    VisitCell(cell, [this, x, z, minY, maxY, &outGround, &found](uint32 triangle)
    {
        Ground ground;
        if (!FindGroundOnTriangle(Corner(triangle, 0), Corner(triangle, 1), Corner(triangle, 2), x, z, ground) ||
            ground.Height < minY || ground.Height > maxY || (found && ground.Height <= outGround.Height))
            return;
        outGround = ground;
        found = true;
    });
    return found;
}

bool NavGroundTriangles::FindNearest(const Mathematics::Vector3& point, float32 reach, float32& outHeight) const
{
    int32 cellX = 0;
    int32 cellZ = 0;
    if (!FindCell(point.x, point.z, cellX, cellZ))
        return false;
    float32 nearestSquared = reach * reach;
    bool found = false;
    for (int32 z = std::max(cellZ - 1, 0); z < std::min(cellZ + 2, m_Depth); ++z)
    {
        for (int32 x = std::max(cellX - 1, 0); x < std::min(cellX + 2, m_Width); ++x)
        {
            const size_t cell = static_cast<size_t>(x) + static_cast<size_t>(z) * m_Width;
            VisitCell(cell, [this, &point, &nearestSquared, &outHeight, &found](uint32 triangle)
            {
                const Mathematics::Vector3 onTriangle = Mathematics::ClosestPointOnTriangle(
                    point, Corner(triangle, 0), Corner(triangle, 1), Corner(triangle, 2));
                const float32 distanceSquared = (onTriangle - point).LengthSquared();
                if (distanceSquared > nearestSquared)
                    return;
                nearestSquared = distanceSquared;
                outHeight = onTriangle.y;
                found = true;
            });
        }
    }
    return found;
}

Mathematics::Vector3 NavGroundTriangles::Corner(uint32 triangle, uint32 corner) const
{
    const size_t first = static_cast<size_t>(m_Indices[static_cast<size_t>(triangle) * 3 + corner]) * 3;
    return {m_Coordinates[first], m_Coordinates[first + 1], m_Coordinates[first + 2]};
}

bool NavGroundTriangles::FindCells(uint32 triangle, CellRange& outCells) const
{
    const Mathematics::Vector3 a = Corner(triangle, 0);
    const Mathematics::Vector3 b = Corner(triangle, 1);
    const Mathematics::Vector3 c = Corner(triangle, 2);
    if (std::abs((b.x - a.x) * (c.z - a.z) - (c.x - a.x) * (b.z - a.z)) < kMinDoubledArea)
        return false;
    const float32 minX = (std::min({a.x, b.x, c.x}) - m_GridMin.x) * m_InverseCellSize;
    const float32 maxX = (std::max({a.x, b.x, c.x}) - m_GridMin.x) * m_InverseCellSize;
    const float32 minZ = (std::min({a.z, b.z, c.z}) - m_GridMin.z) * m_InverseCellSize;
    const float32 maxZ = (std::max({a.z, b.z, c.z}) - m_GridMin.z) * m_InverseCellSize;
    const float32 width = static_cast<float32>(m_Width);
    const float32 depth = static_cast<float32>(m_Depth);
    // A corner that is not a number fails each comparison, so its triangle is left out.
    if (!(maxX >= 0.0f && minX < width && maxZ >= 0.0f && minZ < depth))
        return false;
    outCells.MinX = static_cast<int32>(std::max(minX, 0.0f));
    outCells.MinZ = static_cast<int32>(std::max(minZ, 0.0f));
    outCells.EndX = static_cast<int32>(std::min(maxX, width - 1.0f)) + 1;
    outCells.EndZ = static_cast<int32>(std::min(maxZ, depth - 1.0f)) + 1;
    return true;
}

bool NavGroundTriangles::FindCell(float32 x, float32 z, int32& outCellX, int32& outCellZ) const
{
    const float32 cellX = std::floor((x - m_GridMin.x) * m_InverseCellSize);
    const float32 cellZ = std::floor((z - m_GridMin.z) * m_InverseCellSize);
    if (!(cellX >= 0.0f && cellX < static_cast<float32>(m_Width) && cellZ >= 0.0f &&
          cellZ < static_cast<float32>(m_Depth)))
        return false;
    outCellX = static_cast<int32>(cellX);
    outCellZ = static_cast<int32>(cellZ);
    return true;
}

} // namespace GameEngine::Pathfinding
