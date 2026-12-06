#include "Memory/AllocationCountScope.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/PathBuffer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <thread>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

namespace
{

GridSettings MakeDefaultSettings(uint32 width = 16, uint32 depth = 16, float32 cellSize = 1.0f)
{
    GridSettings settings;
    settings.Type = GridType::Square;
    settings.CellSize = cellSize;
    settings.Origin.X = 0.0f;
    settings.Origin.Y = 0.0f;
    settings.Origin.Z = 0.0f;
    settings.Width = width;
    settings.Depth = depth;
    settings.MaxSlope = 45.0f;
    settings.MaxStepHeight = 0.4f;
    return settings;
}

// The nearest that the segment from `a` to `b` comes to the unit cell square [minX, minX + 1] x [minZ, minZ + 1],
// sampled every millimeter.
float32 SegmentApproach(const Mathematics::Vector3& a, const Mathematics::Vector3& b, float32 minX, float32 minZ)
{
    float32 nearest = std::numeric_limits<float32>::max();
    const uint32 samples = 1 + static_cast<uint32>(std::hypot(b.x - a.x, b.z - a.z) * 1000.0f);
    for (uint32 s = 0; s <= samples; ++s)
    {
        const float32 t = static_cast<float32>(s) / static_cast<float32>(samples);
        const float32 dx = std::max({minX - (a.x + (b.x - a.x) * t), 0.0f, a.x + (b.x - a.x) * t - (minX + 1.0f)});
        const float32 dz = std::max({minZ - (a.z + (b.z - a.z) * t), 0.0f, a.z + (b.z - a.z) * t - (minZ + 1.0f)});
        nearest = std::min(nearest, std::hypot(dx, dz));
    }
    return nearest;
}

// The nearest that the route of `path` comes to the unit cell square at (minX, minZ).
float32 RouteApproach(const PathBuffer& pathBuffer, PathHandle path, float32 minX, float32 minZ)
{
    float32 nearest = std::numeric_limits<float32>::max();
    for (uint32 i = 1; i < pathBuffer.GetPointCount(path); ++i)
        nearest = std::min(nearest, SegmentApproach(pathBuffer.GetPoint(path, i - 1) - Mathematics::WorldPosition{},
                                                    pathBuffer.GetPoint(path, i) - Mathematics::WorldPosition{}, minX, minZ));
    return nearest;
}

} // namespace

class GridMapTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Map = std::make_unique<GridMap>(MakeDefaultSettings());
    }

    std::unique_ptr<GridMap> m_Map;
};

TEST_F(GridMapTest, ConstructionInitializesCorrectSizes)
{
    EXPECT_EQ(m_Map->GetSettings().Width, 16u);
    EXPECT_EQ(m_Map->GetSettings().Depth, 16u);
    EXPECT_EQ(m_Map->GetCellCount(), 256u);
}

// A NaN cell size is replaced as a cell size at or below zero is.
TEST_F(GridMapTest, ConstructionReplacesANaNCellSize)
{
    const GridMap map(MakeDefaultSettings(4, 4, std::numeric_limits<float32>::quiet_NaN()));
    EXPECT_EQ(map.GetSettings().CellSize, 1.0f);
}

TEST_F(GridMapTest, ConstructionReplacesAnInfiniteCellSize)
{
    const GridMap map(MakeDefaultSettings(4, 4, std::numeric_limits<float32>::infinity()));
    EXPECT_EQ(map.GetSettings().CellSize, 1.0f);
}

TEST_F(GridMapTest, LocalToCellAndCellCenterRoundTrip)
{
    m_Map->SetCellLocalHeight(3, 5, 1.25f);
    const Mathematics::Vector3 center = m_Map->CellCenter(3, 5);

    EXPECT_FLOAT_EQ(center.x, 3.5f);
    EXPECT_FLOAT_EQ(center.y, 1.25f);
    EXPECT_FLOAT_EQ(center.z, 5.5f);

    uint32 cellX = 0, cellZ = 0;
    EXPECT_TRUE(m_Map->LocalToCell(center, cellX, cellZ));
    EXPECT_EQ(cellX, 3u);
    EXPECT_EQ(cellZ, 5u);
}

TEST_F(GridMapTest, LocalToCellReturnsFalseForOutOfBounds)
{
    uint32 cellX = 0, cellZ = 0;

    EXPECT_FALSE(m_Map->LocalToCell({-1.0f, 0.0f, 0.0f}, cellX, cellZ));
    EXPECT_FALSE(m_Map->LocalToCell({0.0f, 0.0f, -1.0f}, cellX, cellZ));
    EXPECT_FALSE(m_Map->LocalToCell({100.0f, 0.0f, 0.0f}, cellX, cellZ));
    EXPECT_FALSE(m_Map->LocalToCell({0.0f, 0.0f, 100.0f}, cellX, cellZ));
    // The last column and row of the 16 by 16 grid are on it; the first past them is not.
    EXPECT_TRUE(m_Map->LocalToCell({15.5f, 0.0f, 15.5f}, cellX, cellZ));
    EXPECT_FALSE(m_Map->LocalToCell({16.5f, 0.0f, 0.0f}, cellX, cellZ));
    EXPECT_FALSE(m_Map->LocalToCell({0.0f, 0.0f, 16.5f}, cellX, cellZ));
}

namespace
{

// Coordinates no cell holds: NaN, both infinities and finite values past the int32 range.
constexpr float32 kUnconvertible[] = {std::numeric_limits<float32>::quiet_NaN(), std::numeric_limits<float32>::infinity(),
                                      -std::numeric_limits<float32>::infinity(), 1.0e30f, -1.0e30f};

// Each coordinate in turn on X and on Z, the other one inside the map: LocalToCell refuses it and
// leaves the out values as they were.
void ExpectLocalToCellRefusesUnconvertible(const GridMap& map)
{
    for (const float32 bad : kUnconvertible)
    {
        for (const bool onX : {true, false})
        {
            const Mathematics::Vector3 local = onX ? Mathematics::Vector3(bad, 0.0f, 2.5f) : Mathematics::Vector3(2.5f, 0.0f, bad);
            uint32 cellX = 77, cellZ = 88;
            EXPECT_FALSE(map.LocalToCell(local, cellX, cellZ)) << (onX ? "x = " : "z = ") << bad;
            EXPECT_EQ(cellX, 77u) << (onX ? "x = " : "z = ") << bad;
            EXPECT_EQ(cellZ, 88u) << (onX ? "x = " : "z = ") << bad;
        }
    }
}

// A segment from an open cell toward a point no cell holds, or toward a finite point off the grid, is not
// clear at a radius above zero (the disc's test) and at a zero radius (Raycast's line).
void ExpectSegmentTowardNoCellIsNotClear(const GridMap& map)
{
    const Mathematics::Vector3 start{5.5f, 0.0f, 5.5f};
    for (const float32 radius : {0.45f, 0.0f})
    {
        for (const float32 bad : kUnconvertible)
        {
            EXPECT_FALSE(map.IsSegmentClear(start, {bad, 0.0f, 5.5f}, radius)) << "end x = " << bad << ", radius " << radius;
            EXPECT_FALSE(map.IsSegmentClear(start, {5.5f, 0.0f, bad}, radius)) << "end z = " << bad << ", radius " << radius;
        }
        EXPECT_FALSE(map.IsSegmentClear(start, {-0.5f, 0.0f, 5.5f}, radius)) << "end x = -0.5, radius " << radius;
        EXPECT_FALSE(map.IsSegmentClear(start, {5.5f, 0.0f, 100.0f}, radius)) << "end z = 100, radius " << radius;
    }
}

} // namespace

TEST_F(GridMapTest, LocalToCellRefusesPositionsItCannotConvert)
{
    ExpectLocalToCellRefusesUnconvertible(*m_Map);
}

TEST_F(GridMapTest, LocalToCellRefusesPositionsItCannotConvertOnAHexGrid)
{
    GridSettings settings = MakeDefaultSettings();
    settings.Type = GridType::Hex;
    ExpectLocalToCellRefusesUnconvertible(GridMap(settings));
}

TEST_F(GridMapTest, IsSegmentClearRefusesAnEndItCannotConvert)
{
    ExpectSegmentTowardNoCellIsNotClear(*m_Map);
}

// The radius the make-way passes on a hex grid is zero.
TEST_F(GridMapTest, IsSegmentClearRefusesAnEndItCannotConvertOnAHexGrid)
{
    GridSettings settings = MakeDefaultSettings();
    settings.Type = GridType::Hex;
    ExpectSegmentTowardNoCellIsNotClear(GridMap(settings));
}

// A radius that reaches past the int32 range of rows, or that is NaN, gives no rows to walk.
TEST_F(GridMapTest, IsSegmentClearRefusesARadiusItCannotConvert)
{
    const Mathematics::Vector3 start{5.5f, 0.0f, 5.5f};
    const Mathematics::Vector3 end{6.5f, 0.0f, 5.5f};
    EXPECT_FALSE(m_Map->IsSegmentClear(start, end, std::numeric_limits<float32>::quiet_NaN()));
    EXPECT_FALSE(m_Map->IsSegmentClear(start, end, std::numeric_limits<float32>::infinity()));
    EXPECT_FALSE(m_Map->IsSegmentClear(start, end, 1.0e30f));
}

TEST_F(GridMapTest, SetCellCostAndGetCellCost)
{
    m_Map->SetCellCost(2, 3, 5.0f);
    EXPECT_FLOAT_EQ(m_Map->GetCellCost(2, 3), 5.0f);

    EXPECT_FLOAT_EQ(m_Map->GetCellCost(0, 0), 1.0f);
}

TEST_F(GridMapTest, SetCellBlockedAndIsCellBlocked)
{
    EXPECT_FALSE(m_Map->IsCellBlocked(4, 4));

    m_Map->SetCellBlocked(4, 4, true);
    EXPECT_TRUE(m_Map->IsCellBlocked(4, 4));

    m_Map->SetCellBlocked(4, 4, false);
    EXPECT_FALSE(m_Map->IsCellBlocked(4, 4));
}

// A cell's local height is an offset from the origin's height, in and out; the world height adds the origin's.
TEST(GridMapLocalHeight, CellLocalHeightIsAnOffsetFromTheOriginHeight)
{
    GridSettings settings = MakeDefaultSettings();
    settings.Origin.Y = 250.0;
    GridMap map(settings);

    map.SetCellLocalHeight(1, 1, 3.5f);

    EXPECT_FLOAT_EQ(map.GetCellLocalHeight(1, 1), 3.5f);
    EXPECT_FLOAT_EQ(map.GetCellLocalHeight(0, 0), 0.0f);
    EXPECT_FLOAT_EQ(map.CellCenter(1, 1).y, 3.5f);
    EXPECT_DOUBLE_EQ(settings.ToWorld(map.CellCenter(1, 1)).Y, 253.5);
}

// The solver's walkable-neighbor rule round (2, 2) on a 5x5 grid with (2, 1) blocked: no diagonal cuts the
// blocked cell's corners, a footprint of radius 1 leaves out the cells whose square holds it, and a step
// higher than MaxStepHeight is left out.
TEST(GridMapWalkableNeighbors, ADiagonalCutsNoCornerAFootprintFitsAndAStepIsWithinTheLimits)
{
    GridMap map(MakeDefaultSettings(5, 5));
    map.SetCellBlocked(2, 1, true);
    const auto cellsOf = [&](uint32 agentCellRadius) {
        uint32 cells[8];
        float32 costs[8];
        const uint32 count = map.GetWalkableNeighbors(map.CellIndex(2, 2), agentCellRadius, cells, costs);
        std::vector<uint32> sorted(cells, cells + count);
        std::sort(sorted.begin(), sorted.end());
        return sorted;
    };
    const std::vector<uint32> open = {map.CellIndex(1, 2), map.CellIndex(3, 2), map.CellIndex(1, 3), map.CellIndex(2, 3),
                                      map.CellIndex(3, 3)};
    EXPECT_EQ(cellsOf(0), open) << "the cardinals but the blocked one, and the two diagonals away from it";
    const std::vector<uint32> wide = {map.CellIndex(1, 3), map.CellIndex(2, 3), map.CellIndex(3, 3)};
    EXPECT_EQ(cellsOf(1), wide) << "a 3x3 footprint fits only on the cells whose square leaves out (2, 1)";
    map.SetCellLocalHeight(2, 3, 0.5f);
    const std::vector<uint32> lower = {map.CellIndex(1, 2), map.CellIndex(3, 2), map.CellIndex(1, 3), map.CellIndex(3, 3)};
    EXPECT_EQ(cellsOf(0), lower) << "a step of 0.5 m is over MaxStepHeight 0.4 m";
}

TEST_F(GridMapTest, IsPointNavigableReturnsFalseForBlockedCells)
{
    m_Map->SetCellBlocked(5, 5, true);

    EXPECT_FALSE(m_Map->IsPointNavigable({5.5f, 0.0f, 5.5f}, 0.5f));
}

TEST_F(GridMapTest, IsPointNavigableReturnsTrueForOpenCells)
{
    EXPECT_TRUE(m_Map->IsPointNavigable({5.5f, 0.0f, 5.5f}, 0.5f));
}

// #4044: a body of the radius around the point keeps clear of every blocked cell's rectangle,
// wherever in its cell the point lies and on both sides of half a cell. Cell (3, 3) is [3, 4] x [3, 4].
TEST_F(GridMapTest, IsPointNavigableKeepsTheRadiusFromBlockedCells)
{
    m_Map->SetCellBlocked(3, 3, true);

    EXPECT_FALSE(m_Map->IsPointNavigable({2.9f, 0.0f, 3.5f}, 0.45f)) << "0.1 m from the cell";
    EXPECT_TRUE(m_Map->IsPointNavigable({2.5f, 0.0f, 3.5f}, 0.45f)) << "0.5 m from the cell";
    EXPECT_FALSE(m_Map->IsPointNavigable({3.5f, 0.0f, 3.5f}, 0.45f)) << "inside the cell";
    EXPECT_TRUE(m_Map->IsPointNavigable({2.9f, 0.0f, 3.5f}, 0.0f)) << "a point needs only its own cell open";
    EXPECT_FALSE(m_Map->IsPointNavigable({2.8f, 0.0f, 2.8f}, 0.3f)) << "0.28 m from the cell's corner";
    EXPECT_TRUE(m_Map->IsPointNavigable({2.4f, 0.0f, 3.5f}, 0.55f)) << "0.6 m from the cell";
    EXPECT_FALSE(m_Map->IsPointNavigable({2.5f, 0.0f, 3.5f}, 0.55f)) << "0.5 m from the cell";
}

// Blocked cells inside `openCells` count as open, the start's own cell included;
// outside it they are walls.
TEST_F(GridMapTest, IsSegmentClearCountsTheOpenCellsAsOpen)
{
    m_Map->SetCellBlocked(5, 5, true); // the rectangle [5, 6] x [5, 6]
    const GridMap::CellRange aroundTheCell{4, 4, 6, 6};
    const GridMap::CellRange elsewhere{10, 10, 12, 12};

    EXPECT_TRUE(m_Map->IsSegmentClear({5.5f, 0.0f, 5.5f}, {9.5f, 0.0f, 5.5f}, 0.45f, &aroundTheCell))
        << "a start inside a blocked cell of the range";
    EXPECT_FALSE(m_Map->IsSegmentClear({5.5f, 0.0f, 5.5f}, {9.5f, 0.0f, 5.5f}, 0.45f, &elsewhere))
        << "a start inside a blocked cell outside the range";
    // Along z = 4.8 the segment passes the cell 0.2 m away.
    EXPECT_TRUE(m_Map->IsSegmentClear({2.5f, 0.0f, 4.8f}, {9.5f, 0.0f, 4.8f}, 0.45f, &aroundTheCell));
    EXPECT_FALSE(m_Map->IsSegmentClear({2.5f, 0.0f, 4.8f}, {9.5f, 0.0f, 4.8f}, 0.45f, &elsewhere));
}

// Cells off the grid inside `openCells` count as open: a segment that ends 0.16 m from the grid's
// edge is clear for a radius of 0.45 m only when the range holds the column off the grid.
TEST_F(GridMapTest, IsSegmentClearCountsTheOpenCellsOffTheGridAsOpen)
{
    const GridMap::CellRange pastTheEdge{-1, 4, 1, 6};

    EXPECT_TRUE(m_Map->IsSegmentClear({3.5f, 0.0f, 5.5f}, {0.16f, 0.0f, 5.5f}, 0.45f, &pastTheEdge));
    EXPECT_FALSE(m_Map->IsSegmentClear({3.5f, 0.0f, 5.5f}, {0.16f, 0.0f, 5.5f}, 0.45f));
}

// #4044: off the grid counts as blocked, so a body near the grid's edge does not fit.
TEST_F(GridMapTest, IsPointNavigableKeepsTheRadiusFromTheGridEdge)
{
    EXPECT_FALSE(m_Map->IsPointNavigable({0.3f, 0.0f, 5.5f}, 0.45f)) << "0.3 m from the edge";
    EXPECT_TRUE(m_Map->IsPointNavigable({0.5f, 0.0f, 5.5f}, 0.45f)) << "0.5 m from the edge";
}

// #4044: a hex grid's odd rows are shifted half a cell along X; the clearance test reads the
// shifted rectangle LocalToCell maps to the cell.
TEST_F(GridMapTest, IsPointNavigableReadsTheHexRowShift)
{
    GridSettings settings = MakeDefaultSettings();
    settings.Type = GridType::Hex;
    GridMap hex(settings);
    hex.SetCellBlocked(4, 5, true); // an odd row
    const Mathematics::Vector3 centre = hex.CellCenter(4, 5);

    EXPECT_FALSE(hex.IsPointNavigable({centre.x + 0.7f, 0.0f, centre.z}, 0.3f)) << "0.2 m right of the cell";
    EXPECT_TRUE(hex.IsPointNavigable({centre.x - 0.9f, 0.0f, centre.z}, 0.3f)) << "0.4 m left of the cell";
}

// #4044: smoothing keeps the agent's radius from blocked cells. The unsmoothed route from cell
// (0, 0) to cell (5, 3) passes the blocked cell (3, 3) at 0.71 m; the straight shortcut passes its
// corner at 0.34 m, inside a 0.45 m body.
TEST_F(GridMapTest, SmoothedPathKeepsTheAgentRadiusFromBlockedCells)
{
    m_Map->SetCellBlocked(3, 3, true);
    PathRequest request;
    request.Start.X = 0.5f;
    request.Start.Z = 0.5f;
    request.End.X = 5.5f;
    request.End.Z = 3.5f;
    request.AgentRadius = 0.45f;

    for (const bool smooth : {false, true})
    {
        request.SmoothPath = smooth;
        PathBuffer pathBuffer;
        PathHandle path;
        ASSERT_EQ(m_Map->FindPath(request, pathBuffer, path), PathStatus::Complete);
        EXPECT_GE(RouteApproach(pathBuffer, path, 3.0f, 3.0f), 0.45f - 1.0e-3f) << (smooth ? "smoothed" : "unsmoothed");
    }
}

// On open ground of equal cost the solve need not read a cell two or more cells off its path. A standing body
// there, on the straight line from start to goal, still keeps the smoothed route its radius away.
TEST_F(GridMapTest, SmoothedPathKeepsTheAgentRadiusFromAStandingBodyFarFromTheSolvedPath)
{
    PathRequest request;
    request.AgentRadius = 0.45f;
    request.ExcludeAgentId = 1;
    request.SmoothPath = false;
    // Of eight start and goal pairs across the map, the pair and the cell where the straight line from start to
    // goal passes within the radius of a cell farthest, in cells, from the path.
    const float32 kPairs[8][4] = {{0.5f, 0.5f, 14.5f, 7.5f},  {0.5f, 0.5f, 7.5f, 14.5f},  {15.5f, 0.5f, 1.5f, 7.5f},
                                  {15.5f, 0.5f, 8.5f, 14.5f}, {0.5f, 15.5f, 14.5f, 8.5f}, {0.5f, 15.5f, 7.5f, 1.5f},
                                  {15.5f, 15.5f, 1.5f, 8.5f}, {15.5f, 15.5f, 8.5f, 1.5f}};
    uint32 pair = 0, bodyX = 0, bodyZ = 0, farthest = 0;
    for (uint32 p = 0; p < 8; ++p)
    {
        request.Start = Mathematics::WorldPosition{kPairs[p][0], 0.0, kPairs[p][1]};
        request.End = Mathematics::WorldPosition{kPairs[p][2], 0.0, kPairs[p][3]};
        PathBuffer cellsBuffer;
        PathHandle cells;
        ASSERT_EQ(m_Map->FindPath(request, cellsBuffer, cells), PathStatus::Complete);
        const Mathematics::Vector3 start = request.Start - Mathematics::WorldPosition{};
        const Mathematics::Vector3 end = request.End - Mathematics::WorldPosition{};
        for (uint32 x = 0; x < 16; ++x)
            for (uint32 z = 0; z < 16; ++z)
            {
                if (SegmentApproach(start, end, static_cast<float32>(x), static_cast<float32>(z)) >= request.AgentRadius)
                    continue;
                uint32 cellsOff = std::numeric_limits<uint32>::max();
                for (uint32 i = 0; i < cellsBuffer.GetPointCount(cells); ++i)
                {
                    const Mathematics::WorldPosition& point = cellsBuffer.GetPoint(cells, i);
                    const int32 dx = std::abs(static_cast<int32>(std::floor(point.X)) - static_cast<int32>(x));
                    const int32 dz = std::abs(static_cast<int32>(std::floor(point.Z)) - static_cast<int32>(z));
                    cellsOff = std::min(cellsOff, static_cast<uint32>(std::max(dx, dz)));
                }
                if (cellsOff > farthest)
                {
                    farthest = cellsOff;
                    pair = p;
                    bodyX = x;
                    bodyZ = z;
                }
            }
    }
    ASSERT_GE(farthest, 2u) << "a straight line must pass a cell two or more cells from its path";
    request.Start = Mathematics::WorldPosition{kPairs[pair][0], 0.0, kPairs[pair][1]};
    request.End = Mathematics::WorldPosition{kPairs[pair][2], 0.0, kPairs[pair][3]};
    m_Map->ReserveCell(bodyX, bodyZ, 2, CellStamp::StandingBody, 0.0f, 100.0f);
    request.SmoothPath = true;
    PathBuffer pathBuffer;
    PathHandle path;
    ASSERT_EQ(m_Map->FindPath(request, pathBuffer, path), PathStatus::Complete);
    EXPECT_GE(RouteApproach(pathBuffer, path, static_cast<float32>(bodyX), static_cast<float32>(bodyZ)), 0.45f - 1.0e-3f)
        << "pair " << pair << ": the body stands in cell (" << bodyX << ", " << bodyZ << "), " << farthest
        << " cells from the path";
}

TEST_F(GridMapTest, GetClosestNavigablePointFindsAdjacentCell)
{
    for (int32 dx = -1; dx <= 1; ++dx)
    {
        for (int32 dz = -1; dz <= 1; ++dz)
        {
            m_Map->SetCellBlocked(static_cast<uint32>(5 + dx), static_cast<uint32>(5 + dz), true);
        }
    }
    m_Map->SetCellBlocked(6, 4, false);

    Mathematics::WorldPosition out;
    bool found = m_Map->GetClosestNavigablePoint({5.5f, 0.0f, 5.5f}, 10.0f, out);

    EXPECT_TRUE(found);
    EXPECT_DOUBLE_EQ(out.X, 6.5f);
    EXPECT_DOUBLE_EQ(out.Z, 4.5f);
}

// A search radius that no cell count holds searches the whole grid. A NaN search radius finds nothing.
TEST_F(GridMapTest, GetClosestNavigablePointOfARadiusNoCellCountHoldsSearchesTheWholeGrid)
{
    for (int32 dx = -2; dx <= 2; ++dx)
        for (int32 dz = -2; dz <= 2; ++dz)
            m_Map->SetCellBlocked(static_cast<uint32>(5 + dx), static_cast<uint32>(5 + dz), true);

    for (const float32 searchRadius : {std::numeric_limits<float32>::infinity(), 1.0e30f})
    {
        Mathematics::WorldPosition out;
        ASSERT_TRUE(m_Map->GetClosestNavigablePoint({5.5f, 0.0f, 5.5f}, searchRadius, out)) << searchRadius;
        const uint32 cellX = static_cast<uint32>(out.X);
        const uint32 cellZ = static_cast<uint32>(out.Z);
        EXPECT_FALSE(m_Map->IsCellBlocked(cellX, cellZ)) << searchRadius;
        EXPECT_EQ(std::max(cellX > 5u ? cellX - 5u : 5u - cellX, cellZ > 5u ? cellZ - 5u : 5u - cellZ), 3u)
            << searchRadius;
    }
    Mathematics::WorldPosition untouched{-1.0, -1.0, -1.0};
    EXPECT_FALSE(m_Map->GetClosestNavigablePoint({5.5f, 0.0f, 5.5f}, std::numeric_limits<float32>::quiet_NaN(),
                                                 untouched));
    EXPECT_DOUBLE_EQ(untouched.X, -1.0);
}

// A search radius of 65536 cells has a square that no uint32 holds: the free cell next to a blocked start is
// still inside it.
TEST_F(GridMapTest, GetClosestNavigablePointOfARadiusOf65536CellsFindsTheNextCell)
{
    GridMap map(MakeDefaultSettings(70000, 1));
    map.SetCellBlocked(0, 0, true);
    Mathematics::WorldPosition out;
    ASSERT_TRUE(map.GetClosestNavigablePoint({0.5f, 0.0f, 0.5f}, 65536.0f, out));
    EXPECT_EQ(static_cast<uint32>(out.X), 1u);
}

// A radius that no cell count holds gives a footprint past every edge of the grid (Width + Depth cells), so
// no cell is clear for it. A NaN radius gives no footprint.
TEST_F(GridMapTest, FootprintRadiusInCellsOfARadiusNoCellCountHoldsReachesPastTheGrid)
{
    EXPECT_EQ(m_Map->FootprintRadiusInCells(2.5f), 3u);
    // A finite radius past Width + Depth cells takes Width + Depth: 100 cells on the 16 x 16 grid.
    EXPECT_EQ(m_Map->FootprintRadiusInCells(100.0f), 32u);
    EXPECT_EQ(m_Map->FootprintRadiusInCells(std::numeric_limits<float32>::infinity()), 32u);
    EXPECT_EQ(m_Map->FootprintRadiusInCells(1.0e30f), 32u);
    EXPECT_EQ(m_Map->FootprintRadiusInCells(std::numeric_limits<float32>::quiet_NaN()), 0u);
}

TEST_F(GridMapTest, GetClosestNavigablePointReturnsStartIfAlreadyNavigable)
{
    Mathematics::WorldPosition out;
    bool found = m_Map->GetClosestNavigablePoint({5.5f, 0.0f, 5.5f}, 10.0f, out);

    EXPECT_TRUE(found);
    EXPECT_DOUBLE_EQ(out.X, 5.5f);
    EXPECT_DOUBLE_EQ(out.Z, 5.5f);
}

TEST_F(GridMapTest, RaycastThroughOpenGridReturnsFalse)
{
    Mathematics::WorldPosition hitPoint;
    bool hit = m_Map->Raycast({0.5f, 0.0f, 0.5f}, {15.5f, 0.0f, 15.5f}, hitPoint);

    EXPECT_FALSE(hit);
}

TEST_F(GridMapTest, RaycastHittingBlockedCellReturnsTrue)
{
    m_Map->SetCellBlocked(8, 8, true);

    Mathematics::WorldPosition hitPoint;
    bool hit = m_Map->Raycast({0.5f, 0.0f, 0.5f}, {15.5f, 0.0f, 15.5f}, hitPoint);

    EXPECT_TRUE(hit);
    EXPECT_DOUBLE_EQ(hitPoint.X, 8.5f);
    EXPECT_DOUBLE_EQ(hitPoint.Z, 8.5f);
}

TEST_F(GridMapTest, FindPathOnOpenGridReturnsComplete)
{
    PathBuffer pathBuffer;
    PathHandle outPath;

    PathRequest request;
    request.Start.X = 0.5f;
    request.Start.Z = 0.5f;
    request.End.X = 10.5f;
    request.End.Z = 10.5f;

    PathStatus status = m_Map->FindPath(request, pathBuffer, outPath);

    EXPECT_EQ(status, PathStatus::Complete);
    EXPECT_TRUE(outPath.IsValid());
    EXPECT_GT(pathBuffer.GetPointCount(outPath), 0u);
}

TEST_F(GridMapTest, FindPathWhenBlockedReturnsFailed)
{
    for (uint32 z = 0; z < 16; ++z)
    {
        m_Map->SetCellBlocked(8, z, true);
    }

    PathBuffer pathBuffer;
    PathHandle outPath;

    PathRequest request;
    request.Start.X = 0.5f;
    request.Start.Z = 0.5f;
    request.End.X = 15.5f;
    request.End.Z = 0.5f;

    PathStatus status = m_Map->FindPath(request, pathBuffer, outPath);

    EXPECT_EQ(status, PathStatus::Failed);
}

TEST_F(GridMapTest, FindPathFromAToBProducesValidWaypoints)
{
    PathBuffer pathBuffer;
    PathHandle outPath;

    PathRequest request;
    request.Start.X = 0.5f;
    request.Start.Z = 0.5f;
    request.End.X = 5.5f;
    request.End.Z = 0.5f;

    PathStatus status = m_Map->FindPath(request, pathBuffer, outPath);

    ASSERT_EQ(status, PathStatus::Complete);

    uint32 count = pathBuffer.GetPointCount(outPath);
    ASSERT_GT(count, 1u);

    Mathematics::WorldPosition first = pathBuffer.GetPoint(outPath, 0);
    Mathematics::WorldPosition last = pathBuffer.GetPoint(outPath, count - 1);

    EXPECT_NEAR(first.X, 0.5f, 1.0f);
    EXPECT_NEAR(first.Z, 0.5f, 1.0f);
    EXPECT_NEAR(last.X, 5.5f, 1.0f);
    EXPECT_NEAR(last.Z, 0.5f, 1.0f);
}

TEST_F(GridMapTest, ReserveCellAndGetCellReservation)
{
    m_Map->ReserveCell(3, 4, 42, CellStamp::Lookahead, 0.0f, 100.0f);

    CellReservation reservation = m_Map->GetCellReservation(3, 4);
    EXPECT_EQ(reservation.AgentId, 42u);
    EXPECT_FLOAT_EQ(reservation.ExpirationTime, 100.0f);
    EXPECT_TRUE(reservation.IsActive(50.0f));
    EXPECT_FALSE(reservation.IsActive(200.0f));
}

TEST_F(GridMapTest, ClearReservationsForAgentLeavesOtherAgents)
{
    m_Map->ReserveCell(1, 1, 10, CellStamp::Lookahead, 0.0f, 50.0f);
    m_Map->ReserveCell(2, 2, 20, CellStamp::Lookahead, 0.0f, 50.0f);

    m_Map->ClearReservationsForAgent(10);

    EXPECT_EQ(m_Map->GetCellReservation(1, 1).AgentId, 0u);
    EXPECT_EQ(m_Map->GetCellReservation(2, 2).AgentId, 20u);
}

TEST_F(GridMapTest, ClearThenReserveDropsCellsBehindTheAgent)
{
    m_Map->ReserveCell(1, 1, 10, CellStamp::Lookahead, 0.0f, 50.0f);
    m_Map->ReserveCell(2, 1, 10, CellStamp::Lookahead, 0.0f, 50.0f);
    m_Map->ClearReservationsForAgent(10);
    m_Map->ReserveCell(2, 1, 10, CellStamp::Lookahead, 0.0f, 50.0f);

    EXPECT_EQ(m_Map->GetCellReservation(1, 1).AgentId, 0u);
    EXPECT_EQ(m_Map->GetCellReservation(2, 1).AgentId, 10u);
}

TEST_F(GridMapTest, ClearReservationsForAgentSkipsCellsStolenByAnotherAgent)
{
    m_Map->ReserveCell(3, 3, 10, CellStamp::Lookahead, 0.0f, 50.0f);
    m_Map->ReserveCell(3, 3, 20, CellStamp::Lookahead, 0.0f, 50.0f);
    m_Map->ClearReservationsForAgent(10);

    EXPECT_EQ(m_Map->GetCellReservation(3, 3).AgentId, 20u);
}

TEST_F(GridMapTest, OccupancySticksWhenSameAgentRestampsSoft)
{
    m_Map->ReserveCell(4, 4, 7, CellStamp::MovingBody, 0.0f, 50.0f);
    m_Map->ReserveCell(4, 4, 7, CellStamp::Lookahead, 0.0f, 50.0f);
    EXPECT_NE(m_Map->GetCellReservation(4, 4).Occupancy, 0u);
}

TEST_F(GridMapTest, ClearedSlotCanBeReusedByAnotherAgent)
{
    m_Map->ReserveCell(1, 1, 10, CellStamp::Lookahead, 0.0f, 50.0f);
    m_Map->ClearReservationsForAgent(10);
    m_Map->ReserveCell(5, 5, 20, CellStamp::Lookahead, 0.0f, 50.0f);

    EXPECT_EQ(m_Map->GetCellReservation(1, 1).AgentId, 0u);
    EXPECT_EQ(m_Map->GetCellReservation(5, 5).AgentId, 20u);
}

TEST_F(GridMapTest, ClearExpiredReservationsRemovesOldReservations)
{
    m_Map->ReserveCell(1, 1, 10, CellStamp::Lookahead, 0.0f, 5.0f);
    m_Map->ReserveCell(2, 2, 20, CellStamp::Lookahead, 0.0f, 15.0f);

    m_Map->ClearExpiredReservations(10.0f);

    CellReservation r1 = m_Map->GetCellReservation(1, 1);
    CellReservation r2 = m_Map->GetCellReservation(2, 2);

    EXPECT_EQ(r1.AgentId, 0u);
    EXPECT_EQ(r2.AgentId, 20u);
    EXPECT_EQ(m_Map->GetReservedAgentCount(), 1u);
}

TEST_F(GridMapTest, ReservedAgentCountTracksLiveAgentsNotLifetime)
{
    EXPECT_EQ(m_Map->GetReservedAgentCount(), 0u);
    for (uint32 i = 1; i <= 200; ++i)
    {
        m_Map->ReserveCell(i % 16, (i / 16) % 16, i, CellStamp::Lookahead, 0.0f, 50.0f);
        m_Map->ClearReservationsForAgent(i);
    }
    EXPECT_EQ(m_Map->GetReservedAgentCount(), 0u);

    m_Map->ReserveCell(3, 3, 7, CellStamp::Lookahead, 0.0f, 50.0f);
    EXPECT_EQ(m_Map->GetReservedAgentCount(), 1u);
}

TEST_F(GridMapTest, ManyAgentsStayAtConcurrentCount)
{
    constexpr uint32 kAgents = 512;
    for (uint32 i = 1; i <= kAgents; ++i)
    {
        const uint32 x = i % 16;
        const uint32 z = (i / 16) % 16;
        for (uint32 k = 0; k < 8; ++k)
            m_Map->ReserveCell((x + k) % 16, z, i, CellStamp::Lookahead, 0.0f, 50.0f);
    }
    EXPECT_EQ(m_Map->GetReservedAgentCount(), kAgents);
    for (uint32 i = 1; i <= kAgents; ++i)
        m_Map->ClearReservationsForAgent(i);
    EXPECT_EQ(m_Map->GetReservedAgentCount(), 0u);
}

namespace
{

constexpr float32 kStampLifetime = 1.5f;

// The cell agent `agent` stands on at `frame`: one row per agent, one cell further each frame.
uint32 StampCellX(uint32 agent, uint32 frame) { return 1 + (frame + agent) % 120; }
uint32 StampCellZ(uint32 agent) { return 1 + 3 * agent; }

// One frame of the navigation occupancy stamp: each agent clears its cells, then reserves the
// 3 x 3 cells around the cell it moved to.
void StampMovingAgents(GridMap& map, uint32 agentCount, uint32 frame, float32 now)
{
    map.ClearExpiredReservations(now);
    for (uint32 agent = 1; agent <= agentCount; ++agent)
    {
        const uint32 x = StampCellX(agent, frame);
        const uint32 z = StampCellZ(agent);
        map.ClearReservationsForAgent(agent);
        for (uint32 dz = 0; dz < 3; ++dz)
            for (uint32 dx = 0; dx < 3; ++dx)
                map.ReserveCell(x + dx - 1, z + dz - 1, agent, CellStamp::MovingBody, now, now + kStampLifetime);
    }
}

} // namespace

TEST(GridMapReservationMemory, AgentsMovingEveryFrameAskNoMemoryOnceWarm)
{
    for (uint32 agentCount : {8u, 32u})
    {
        SCOPED_TRACE(agentCount);
        GridMap map(MakeDefaultSettings(128, 128));
        uint32 frame = 0;
        for (; frame < 4; ++frame)
            StampMovingAgents(map, agentCount, frame, 0.1f * static_cast<float32>(frame));

        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (; frame < 20; ++frame)
            StampMovingAgents(map, agentCount, frame, 0.1f * static_cast<float32>(frame));
        EXPECT_EQ(scope.Count(), 0u);

        // Each agent holds the cell it moved to, and the cell it left is free.
        const float32 now = 0.1f * static_cast<float32>(frame - 1);
        for (uint32 agent = 1; agent <= agentCount; ++agent)
        {
            const uint32 z = StampCellZ(agent);
            EXPECT_EQ(map.GetCellReservation(StampCellX(agent, frame - 1) + 1, z).AgentId, agent);
            EXPECT_FALSE(map.IsOccupiedByOther(StampCellX(agent, frame - 2) - 1, z, 0, now));
        }
        EXPECT_EQ(map.GetReservedAgentCount(), agentCount);
    }
}

TEST(GridMapReservationMemory, AgentsThatStopUntilTheirCellsExpireAskNoMemoryWhenTheyMoveAgain)
{
    constexpr uint32 kAgents = 16;
    GridMap map(MakeDefaultSettings(128, 128));
    for (uint32 frame = 0; frame < 4; ++frame)
        StampMovingAgents(map, kAgents, frame, 0.1f * static_cast<float32>(frame));

    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    map.ClearExpiredReservations(10.0f);
    const uint32 stoppedCount = map.GetReservedAgentCount();
    for (uint32 frame = 4; frame < 8; ++frame)
        StampMovingAgents(map, kAgents, frame, 10.0f + 0.1f * static_cast<float32>(frame));
    EXPECT_EQ(scope.Count(), 0u);

    EXPECT_EQ(stoppedCount, 0u);
    EXPECT_EQ(map.GetReservedAgentCount(), kAgents);
    EXPECT_EQ(map.GetCellReservation(StampCellX(1, 7), StampCellZ(1)).AgentId, 1u);
}

TEST_F(GridMapTest, IsOccupiedByOtherIgnoresSelfAndExpired)
{
    m_Map->ReserveCell(2, 2, 9, CellStamp::MovingBody, 0.0f, 10.0f);
    EXPECT_TRUE(m_Map->IsOccupiedByOther(2, 2, 0, 0.0f));
    EXPECT_FALSE(m_Map->IsOccupiedByOther(2, 2, 9, 0.0f));
    EXPECT_FALSE(m_Map->IsOccupiedByOther(2, 2, 0, 20.0f));
    m_Map->ReserveCell(3, 3, 9, CellStamp::Lookahead, 0.0f, 10.0f);
    EXPECT_FALSE(m_Map->IsOccupiedByOther(3, 3, 0, 0.0f));
}

TEST_F(GridMapTest, LookaheadStampTakesAnotherAgentsBodyCellOnlyOnceTheBodyExpired)
{
    m_Map->ReserveCell(2, 2, 9, CellStamp::MovingBody, 0.0f, 10.0f);
    m_Map->ReserveCell(2, 2, 5, CellStamp::Lookahead, 1.0f, 11.0f);
    EXPECT_EQ(m_Map->GetCellReservation(2, 2).AgentId, 9u);
    EXPECT_NE(m_Map->GetCellReservation(2, 2).Occupancy, 0u);
    EXPECT_EQ(m_Map->GetReservedAgentCount(), 1u);

    m_Map->ReserveCell(2, 2, 5, CellStamp::Lookahead, 20.0f, 21.0f);
    EXPECT_EQ(m_Map->GetCellReservation(2, 2).AgentId, 5u);
    EXPECT_EQ(m_Map->GetCellReservation(2, 2).Occupancy, 0u);
}

// The kind of a stamp is a CellStamp: a call that passes a bool in its place does not compile.
template <typename Stamp>
concept ReservesACellAs = requires(GridMap& map, Stamp stamp) { map.ReserveCell(0u, 0u, 1u, stamp, 0.0f, 1.0f); };
static_assert(ReservesACellAs<CellStamp>);
static_assert(!ReservesACellAs<bool>);

TEST_F(GridMapTest, DynamicBlockingBlocksAndClears)
{
    // Cell (5,5) should not be dynamically blocked initially
    EXPECT_FALSE(m_Map->IsCellDynamicBlocked(5, 5));
    EXPECT_FALSE(m_Map->IsCellBlocked(5, 5));

    // Set dynamic blocking
    m_Map->SetCellDynamicBlocked(5, 5, true);
    EXPECT_TRUE(m_Map->IsCellDynamicBlocked(5, 5));

    // Block an entire column dynamically to test FindPath avoidance
    for (uint32 z = 0; z < 16; ++z)
        m_Map->SetCellDynamicBlocked(8, z, true);

    // FindPath through column 8 should fail
    {
        PathBuffer pathBuffer;
        PathHandle outPath;
        PathRequest request;
        request.Start.X = 0.5f; request.Start.Z = 0.5f;
        request.End.X = 15.5f;  request.End.Z = 0.5f;
        PathStatus status = m_Map->FindPath(request, pathBuffer, outPath);
        EXPECT_EQ(status, PathStatus::Failed);
    }

    // Clear all dynamic blocking
    m_Map->ClearAllDynamicBlocked();
    EXPECT_FALSE(m_Map->IsCellDynamicBlocked(5, 5));
    EXPECT_FALSE(m_Map->IsCellDynamicBlocked(8, 0));

    // Path should now succeed
    {
        PathBuffer pathBuffer;
        PathHandle outPath;
        PathRequest request;
        request.Start.X = 0.5f; request.Start.Z = 0.5f;
        request.End.X = 15.5f;  request.End.Z = 0.5f;
        PathStatus status = m_Map->FindPath(request, pathBuffer, outPath);
        EXPECT_EQ(status, PathStatus::Complete);
    }
}

TEST_F(GridMapTest, TopologyVersionIncrements)
{
    const uint32 v0 = m_Map->GetTopologyVersion();

    m_Map->SetCellCost(1, 1, 3.0f);
    const uint32 v1 = m_Map->GetTopologyVersion();
    EXPECT_GT(v1, v0);

    m_Map->SetCellBlocked(2, 2, true);
    const uint32 v2 = m_Map->GetTopologyVersion();
    EXPECT_GT(v2, v1);

    m_Map->SetCellLocalHeight(3, 3, 5.0f);
    const uint32 v3 = m_Map->GetTopologyVersion();
    EXPECT_GT(v3, v2);

    EXPECT_EQ(v3, v0 + 3u);
}

TEST_F(GridMapTest, ReadViewReadsTheMapsCells)
{
    m_Map->SetCellCost(2, 3, 4.0f);
    m_Map->SetCellLocalHeight(2, 3, 0.25f);
    m_Map->SetCellBlocked(5, 6, true);
    m_Map->SetCellDynamicBlocked(7, 8, true);
    m_Map->ReserveCell(2, 3, 42, CellStamp::MovingBody, 0.0f, 100.0f);

    m_Map->OpenPathSolveWindow();
    const GridMap::ReadView view = m_Map->View();
    EXPECT_FLOAT_EQ(view.GetCellCost(2, 3), 4.0f);
    EXPECT_FLOAT_EQ(view.GetCellLocalHeight(2, 3), 0.25f);
    EXPECT_TRUE(view.IsCellBlocked(5, 6));
    EXPECT_TRUE(view.IsCellBlocked(7, 8));
    EXPECT_FALSE(view.IsCellBlocked(2, 3));
    const CellReservation reservation = view.Reservation(2, 3);
    EXPECT_EQ(reservation.AgentId, 42u);
    EXPECT_FLOAT_EQ(reservation.ExpirationTime, 100.0f);
    EXPECT_EQ(reservation.Occupancy, 1u);
    m_Map->ClosePathSolveWindow();
}

#if !defined(NDEBUG)
TEST(GridMapReadView, WriterAssertsWhileViewOpen)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    GridMap map(MakeDefaultSettings());
    EXPECT_DEATH(
        {
            map.OpenPathSolveWindow();
            const GridMap::ReadView view = map.View();
            map.SetCellBlocked(1, 1, !view.IsCellBlocked(1, 1));
        },
        "while path solves read it");
    EXPECT_DEATH(
        {
            map.OpenPathSolveWindow();
            const GridMap::ReadView view = map.View();
            map.ReserveCell(1, 1, view.Reservation(1, 1).AgentId + 1, CellStamp::Lookahead, 0.0f, 10.0f);
        },
        "while path solves read it");
    EXPECT_DEATH(static_cast<void>(map.View()), "outside a path-solve window");
}
#endif

#if defined(NDEBUG)
// Release only: in asserting builds every writer asserts before it locks, so only Release can
// show that an open path-solve window holds the reservation lock a writer waits on.
TEST_F(GridMapTest, ReservationWriterWaitsForAnOpenPathSolveWindow)
{
    GridMap& map = *m_Map;
    map.OpenPathSolveWindow();
    std::atomic<bool> wrote{false};
    std::thread writer([&] {
        map.ReserveCell(1, 1, 7, CellStamp::Lookahead, 0.0f, 100.0f);
        wrote.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const bool wroteInsideWindow = wrote.load();
    map.ClosePathSolveWindow();
    writer.join();
    EXPECT_FALSE(wroteInsideWindow) << "a reservation write landed while a path-solve window was open";
    EXPECT_TRUE(wrote.load());
}
#endif
