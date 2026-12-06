#include "PathSmoother.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/PathBuffer.h"

#include <gtest/gtest.h>

#include <memory>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

namespace
{

GridSettings MakeSmootherSettings(uint32 width = 16, uint32 depth = 16, float32 cellSize = 1.0f)
{
    GridSettings settings;
    settings.Type = GridType::Square;
    settings.CellSize = cellSize;
    settings.Origin.X = 0.0f;
    settings.Origin.Y = 0.0f;
    settings.Origin.Z = 0.0f;
    settings.Width = width;
    settings.Depth = depth;
    return settings;
}

Mathematics::WorldPosition MakePoint(float32 x, float32 y, float32 z)
{
    Mathematics::WorldPosition p;
    p.X = x;
    p.Y = y;
    p.Z = z;
    return p;
}

// Smooths inside a path-solve window on the map, as GridMap::FindPath does, for
// a point-sized agent.
uint32 SmoothInWindow(const GridMap& map, std::vector<Mathematics::WorldPosition>& points)
{
    map.OpenPathSolveWindow();
    const uint32 count = PathSmoother::Smooth(map.View(), points, 0.0f, 0, 0.0f);
    map.ClosePathSolveWindow();
    return count;
}

} // namespace

class PathSmootherTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Map = std::make_unique<GridMap>(MakeSmootherSettings());
    }

    std::unique_ptr<GridMap> m_Map;
};

TEST_F(PathSmootherTest, SmoothStraightLineRemovesIntermediatePoints)
{
    // 10 collinear points along a straight horizontal line (all in same row)
    std::vector<Mathematics::WorldPosition> points;
    for (uint32 i = 0; i < 10; ++i)
    {
        const Mathematics::Vector3 center = m_Map->CellCenter(i, 4);
        points.push_back(MakePoint(center.x, 0.0f, center.z));
    }

    uint32 count = SmoothInWindow(*m_Map, points);

    // Should reduce to just start and end
    EXPECT_EQ(count, 2u);
    EXPECT_EQ(points.size(), 2u);
}

TEST_F(PathSmootherTest, SmoothPreservesCornerPoints)
{
    // L-shaped path: right along row 2, then down along column 8
    std::vector<Mathematics::WorldPosition> points;

    // Horizontal segment (cells 2,2 to 8,2)
    for (uint32 x = 2; x <= 8; ++x)
    {
        const Mathematics::Vector3 center = m_Map->CellCenter(x, 2);
        points.push_back(MakePoint(center.x, 0.0f, center.z));
    }

    // Block cells that would allow a diagonal shortcut past the corner
    // Block a wall along the diagonal so the corner can't be cut
    m_Map->SetCellBlocked(7, 3, true);
    m_Map->SetCellBlocked(8, 3, true);
    m_Map->SetCellBlocked(9, 3, true);
    m_Map->SetCellBlocked(9, 4, true);
    m_Map->SetCellBlocked(9, 5, true);

    // Vertical segment (cells 8,3 to 8,8)
    for (uint32 z = 3; z <= 8; ++z)
    {
        const Mathematics::Vector3 center = m_Map->CellCenter(8, z);
        points.push_back(MakePoint(center.x, 0.0f, center.z));
    }

    uint32 count = SmoothInWindow(*m_Map, points);

    // Should be fewer than original but keep at least 3 points (start, corner area, end)
    EXPECT_GE(count, 3u);
    EXPECT_LT(count, static_cast<uint32>(13)); // less than original 13

    // First and last points must be preserved
    const Mathematics::Vector3 start = m_Map->CellCenter(2, 2);
    EXPECT_DOUBLE_EQ(points.front().X, start.x);
    EXPECT_DOUBLE_EQ(points.front().Z, start.z);

    const Mathematics::Vector3 end = m_Map->CellCenter(8, 8);
    EXPECT_DOUBLE_EQ(points.back().X, end.x);
    EXPECT_DOUBLE_EQ(points.back().Z, end.z);
}

TEST_F(PathSmootherTest, SmoothPathWithTwoPointsUnchanged)
{
    std::vector<Mathematics::WorldPosition> points;
    points.push_back(MakePoint(0.5f, 0.0f, 0.5f));
    points.push_back(MakePoint(5.5f, 0.0f, 5.5f));

    uint32 count = SmoothInWindow(*m_Map, points);

    EXPECT_EQ(count, 2u);
    EXPECT_EQ(points.size(), 2u);
}

TEST_F(PathSmootherTest, SmoothPathWithOnePointUnchanged)
{
    std::vector<Mathematics::WorldPosition> points;
    points.push_back(MakePoint(0.5f, 0.0f, 0.5f));

    uint32 count = SmoothInWindow(*m_Map, points);

    EXPECT_EQ(count, 1u);
    EXPECT_EQ(points.size(), 1u);
}

TEST_F(PathSmootherTest, SmoothAroundObstacle)
{
    // Create a wall of blocked cells across the middle of the grid
    // Block cells (3..12, 8) to force a path around
    for (uint32 x = 3; x <= 12; ++x)
    {
        m_Map->SetCellBlocked(x, 8, true);
    }

    // Build a path that goes around the obstacle: start at (5,5), go right to (13,5),
    // then down to (13,10), then left to (5,10)
    // This simulates what A* would produce to go from (5,5) to (5,10) around the wall
    std::vector<Mathematics::WorldPosition> points;

    // Go right along row 5
    for (uint32 x = 5; x <= 13; ++x)
    {
        const Mathematics::Vector3 center = m_Map->CellCenter(x, 5);
        points.push_back(MakePoint(center.x, 0.0f, center.z));
    }

    // Go down along column 13
    for (uint32 z = 6; z <= 10; ++z)
    {
        const Mathematics::Vector3 center = m_Map->CellCenter(13, z);
        points.push_back(MakePoint(center.x, 0.0f, center.z));
    }

    // Go left along row 10
    for (uint32 x = 12; x >= 5; --x)
    {
        const Mathematics::Vector3 center = m_Map->CellCenter(x, 10);
        points.push_back(MakePoint(center.x, 0.0f, center.z));
    }

    const auto originalSize = points.size();
    uint32 count = SmoothInWindow(*m_Map, points);

    // Should reduce the path
    EXPECT_LT(count, static_cast<uint32>(originalSize));

    // All remaining points must be on navigable cells
    for (const auto& point : points)
    {
        uint32 cellX = 0, cellZ = 0;
        const Mathematics::Vector3 local = m_Map->GetSettings().ToLocal(point);
        ASSERT_TRUE(m_Map->LocalToCell(local, cellX, cellZ));
        EXPECT_FALSE(m_Map->IsCellBlocked(cellX, cellZ))
            << "Smoothed path point at cell (" << cellX << ", " << cellZ << ") is blocked";
    }

    // Start and end preserved
    const Mathematics::Vector3 start = m_Map->CellCenter(5, 5);
    EXPECT_DOUBLE_EQ(points.front().X, start.x);
    EXPECT_DOUBLE_EQ(points.front().Z, start.z);

    const Mathematics::Vector3 end = m_Map->CellCenter(5, 10);
    EXPECT_DOUBLE_EQ(points.back().X, end.x);
    EXPECT_DOUBLE_EQ(points.back().Z, end.z);
}
