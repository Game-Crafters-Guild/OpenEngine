#include <gtest/gtest.h>
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/SolverScratchStatistics.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

TEST(NavigationWorldTests, AddRemoveGridMap)
{
    NavigationWorld world;
    GridSettings settings;
    settings.Width = 10;
    settings.Depth = 10;
    NavMapHandle handle = world.AddGridMap(settings);
    ASSERT_TRUE(handle.IsValid());
    EXPECT_NE(world.GetGridMap(handle), nullptr);
    EXPECT_NE(world.GetMap(handle), nullptr);

    world.RemoveMap(handle);
    EXPECT_EQ(world.GetGridMap(handle), nullptr);
    EXPECT_EQ(world.GetMap(handle), nullptr);
}

TEST(NavigationWorldTests, AddRemoveDetourNavMap)
{
    NavigationWorld world;
    NavMapHandle handle = world.AddDetourNavMap();
    ASSERT_TRUE(handle.IsValid());
    EXPECT_NE(world.GetDetourNavMap(handle), nullptr);

    world.RemoveMap(handle);
    EXPECT_EQ(world.GetDetourNavMap(handle), nullptr);
}

TEST(NavigationWorldTests, FindPathSync)
{
    NavigationWorld world;
    GridSettings settings;
    settings.Width = 10;
    settings.Depth = 10;
    settings.CellSize = 1.0f;
    NavMapHandle handle = world.AddGridMap(settings);

    PathRequest request;
    request.Start.X = 0.5f; request.Start.Z = 0.5f;
    request.End.X = 9.5f; request.End.Z = 9.5f;

    PathHandle outPath;
    PathStatus status = world.FindPath(handle, request, outPath);
    EXPECT_EQ(status, PathStatus::Complete);
    EXPECT_TRUE(outPath.IsValid());
    EXPECT_GT(world.GetPathBuffer().GetPointCount(outPath), 0u);
}

TEST(NavigationWorldTests, NavLinkBasic)
{
    NavigationWorld world;
    GridSettings s1, s2;
    s1.Width = 5; s1.Depth = 5; s1.CellSize = 1.0f;
    s2.Width = 5; s2.Depth = 5; s2.CellSize = 1.0f; s2.Origin.X = 5.0f;

    NavMapHandle h1 = world.AddGridMap(s1);
    NavMapHandle h2 = world.AddGridMap(s2);

    NavLink link;
    link.SourceMap = h1;
    link.Source.X = 4.5f; link.Source.Z = 2.5f;
    link.TargetMap = h2;
    link.Target.X = 5.5f; link.Target.Z = 2.5f;
    link.Bidirectional = true;

    NavLinkId id = world.AddNavLink(link);
    EXPECT_TRUE(id.IsValid());

    world.RemoveNavLink(id);
    // After removal, the link slot should be freed (no crash on removal)
}

TEST(NavigationWorldTests, MultipleMapSlotReuse)
{
    NavigationWorld world;
    GridSettings settings;
    settings.Width = 5;
    settings.Depth = 5;

    NavMapHandle h1 = world.AddGridMap(settings);
    NavMapHandle h2 = world.AddGridMap(settings);
    world.RemoveMap(h1);

    NavMapHandle h3 = world.AddGridMap(settings);
    // h3 should reuse h1's slot
    EXPECT_EQ(h3.Index, h1.Index);
    // But different generation
    EXPECT_NE(h3.Generation, h1.Generation);
}

class NavigationWorldTest : public ::testing::Test
{
protected:
    NavigationWorld m_World;
};

TEST_F(NavigationWorldTest, GetNavLinkReturnsNullForInvalidId)
{
    NavLinkId invalidId;
    EXPECT_EQ(m_World.GetNavLink(invalidId), nullptr);

    NavLinkId outOfRange{999, 1};
    EXPECT_EQ(m_World.GetNavLink(outOfRange), nullptr);
}

TEST_F(NavigationWorldTest, ForEachNavLinkVisitsAllActiveLinks)
{
    GridSettings s1;
    s1.Width = 5; s1.Depth = 5; s1.CellSize = 1.0f;
    GridSettings s2 = s1;
    s2.Origin.X = 5.0f;

    NavMapHandle h1 = m_World.AddGridMap(s1);
    NavMapHandle h2 = m_World.AddGridMap(s2);

    NavLink linkA;
    linkA.SourceMap = h1; linkA.Source.X = 4.5f; linkA.Source.Z = 1.5f;
    linkA.TargetMap = h2; linkA.Target.X = 5.5f; linkA.Target.Z = 1.5f;
    linkA.Bidirectional = true;

    NavLink linkB;
    linkB.SourceMap = h1; linkB.Source.X = 4.5f; linkB.Source.Z = 3.5f;
    linkB.TargetMap = h2; linkB.Target.X = 5.5f; linkB.Target.Z = 3.5f;
    linkB.Bidirectional = false;

    NavLinkId idA = m_World.AddNavLink(linkA);
    NavLinkId idB = m_World.AddNavLink(linkB);

    EXPECT_EQ(m_World.GetActiveNavLinkCount(), 2u);

    uint32 visitCount = 0;
    m_World.ForEachNavLink([&](NavLinkId /*id*/, const NavLink& /*link*/)
    {
        ++visitCount;
        return true;
    });
    EXPECT_EQ(visitCount, 2u);

    // Remove one and verify count drops
    m_World.RemoveNavLink(idA);
    EXPECT_EQ(m_World.GetActiveNavLinkCount(), 1u);

    visitCount = 0;
    m_World.ForEachNavLink([&](NavLinkId /*id*/, const NavLink& /*link*/)
    {
        ++visitCount;
        return true;
    });
    EXPECT_EQ(visitCount, 1u);
}

TEST_F(NavigationWorldTest, CrossMapPathfindingViaNavLinks)
{
    // Grid A: origin (0,0), 8x8
    GridSettings settingsA;
    settingsA.Width = 8;
    settingsA.Depth = 8;
    settingsA.CellSize = 1.0f;
    settingsA.Origin.X = 0.0f;
    settingsA.Origin.Z = 0.0f;

    // Grid B: origin (8,0), 8x8
    GridSettings settingsB;
    settingsB.Width = 8;
    settingsB.Depth = 8;
    settingsB.CellSize = 1.0f;
    settingsB.Origin.X = 8.0f;
    settingsB.Origin.Z = 0.0f;

    NavMapHandle mapA = m_World.AddGridMap(settingsA);
    NavMapHandle mapB = m_World.AddGridMap(settingsB);
    ASSERT_TRUE(mapA.IsValid());
    ASSERT_TRUE(mapB.IsValid());

    // Add bidirectional NavLink connecting A's right edge to B's left edge
    NavLink link;
    link.SourceMap = mapA;
    link.Source.X = 7.5f; link.Source.Y = 0.0f; link.Source.Z = 4.5f;
    link.TargetMap = mapB;
    link.Target.X = 8.5f; link.Target.Y = 0.0f; link.Target.Z = 4.5f;
    link.TraversalCost = 1.0f;
    link.Bidirectional = true;

    NavLinkId linkId = m_World.AddNavLink(link);
    ASSERT_TRUE(linkId.IsValid());

    // Verify GetNavLink returns the correct link
    const NavLink* retrieved = m_World.GetNavLink(linkId);
    ASSERT_NE(retrieved, nullptr);
    EXPECT_EQ(retrieved->SourceMap, mapA);
    EXPECT_EQ(retrieved->TargetMap, mapB);
    EXPECT_DOUBLE_EQ(retrieved->Source.X, 7.5f);
    EXPECT_DOUBLE_EQ(retrieved->Target.X, 8.5f);
    EXPECT_TRUE(retrieved->Bidirectional);

    // Verify ForEachNavLink enumerates the link
    uint32 enumCount = 0;
    m_World.ForEachNavLink([&](NavLinkId id, const NavLink& /*visited*/)
    {
        EXPECT_EQ(id.Index, linkId.Index);
        EXPECT_EQ(id.Generation, linkId.Generation);
        ++enumCount;
        return true;
    });
    EXPECT_EQ(enumCount, 1u);

    // FindPath within grid A works
    PathRequest reqA;
    reqA.Start.X = 1.5f; reqA.Start.Y = 0.0f; reqA.Start.Z = 4.5f;
    reqA.End.X = 7.5f; reqA.End.Y = 0.0f; reqA.End.Z = 4.5f;
    PathHandle pathA;
    PathStatus statusA = m_World.FindPath(mapA, reqA, pathA);
    EXPECT_EQ(statusA, PathStatus::Complete);
    EXPECT_TRUE(pathA.IsValid());

    // FindPath within grid B works
    PathRequest reqB;
    reqB.Start.X = 8.5f; reqB.Start.Y = 0.0f; reqB.Start.Z = 4.5f;
    reqB.End.X = 14.5f; reqB.End.Y = 0.0f; reqB.End.Z = 4.5f;
    PathHandle pathB;
    PathStatus statusB = m_World.FindPath(mapB, reqB, pathB);
    EXPECT_EQ(statusB, PathStatus::Complete);
    EXPECT_TRUE(pathB.IsValid());

    // Verify the link conceptually connects the two maps
    EXPECT_EQ(retrieved->SourceMap, mapA);
    EXPECT_EQ(retrieved->TargetMap, mapB);
}

TEST_F(NavigationWorldTest, FindPathAcrossLinksJoinsTheSegments)
{
    GridSettings settingsA;
    settingsA.Width = 8; settingsA.Depth = 8; settingsA.CellSize = 1.0f;
    GridSettings settingsB = settingsA;
    settingsB.Origin.X = 8.0f;
    const NavMapHandle mapA = m_World.AddGridMap(settingsA);
    const NavMapHandle mapB = m_World.AddGridMap(settingsB);

    NavLink link;
    link.SourceMap = mapA;
    link.Source.X = 7.5f; link.Source.Z = 4.5f;
    link.TargetMap = mapB;
    link.Target.X = 8.5f; link.Target.Z = 4.5f;
    const NavLinkId linkId = m_World.AddNavLink(link);
    ASSERT_TRUE(linkId.IsValid());

    PathRequest request;
    request.Start.X = 1.5f; request.Start.Z = 4.5f;
    request.End.X = 14.5f; request.End.Z = 4.5f;
    PathHandle path;
    ASSERT_EQ(m_World.FindPathAcrossLinks(request, path), PathStatus::Complete);
    const PathBuffer& buffer = m_World.GetPathBuffer();
    const uint32 count = buffer.GetPointCount(path);
    ASSERT_GE(count, 2u);
    EXPECT_DOUBLE_EQ(buffer.GetPoint(path, 0).X, 1.5f);
    EXPECT_DOUBLE_EQ(buffer.GetPoint(path, count - 1).X, 14.5f);
    // Map A's segment ends at the link's source; map B's starts at its target
    // and drops that first point when the segments are joined.
    bool reachesTheLink = false;
    for (uint32 i = 0; i < count; ++i)
        reachesTheLink = reachesTheLink || buffer.GetPoint(path, i).X == 7.5f;
    EXPECT_TRUE(reachesTheLink) << "the path does not leave map A at the link's source";

    m_World.RemoveNavLink(linkId);
    PathHandle unlinked;
    EXPECT_EQ(m_World.FindPathAcrossLinks(request, unlinked), PathStatus::Failed);
}

// The map a path starts and ends on is the one that holds the point: an agent standing closer to a
// wall or to its map's edge than its radius still finds its map and leaves (#4044 review).
TEST_F(NavigationWorldTest, FindPathAcrossLinksStartsBesideAWallOrAMapEdge)
{
    GridSettings settingsA;
    settingsA.Width = 8; settingsA.Depth = 8; settingsA.CellSize = 1.0f;
    GridSettings settingsB = settingsA;
    settingsB.Origin.X = 8.0f;
    const NavMapHandle mapA = m_World.AddGridMap(settingsA);
    const NavMapHandle mapB = m_World.AddGridMap(settingsB);
    m_World.GetGridMap(mapA)->SetCellBlocked(2, 4, true); // [2, 3] x [4, 5]

    NavLink link;
    link.SourceMap = mapA;
    link.Source.X = 7.5f; link.Source.Z = 4.5f;
    link.TargetMap = mapB;
    link.Target.X = 8.5f; link.Target.Z = 4.5f;
    ASSERT_TRUE(m_World.AddNavLink(link).IsValid());

    const float32 starts[][2] = {{1.8f, 4.5f}, {7.8f, 6.5f}}; // 0.2 m from the wall; from map A's edge
    for (const auto& start : starts)
    {
        PathRequest request;
        request.Start.X = start[0]; request.Start.Z = start[1];
        request.End.X = 14.5f; request.End.Z = 4.5f;
        request.AgentRadius = 0.5f;
        PathHandle path;
        EXPECT_EQ(m_World.FindPathAcrossLinks(request, path), PathStatus::Complete) << start[0] << ", " << start[1];
    }
}

TEST_F(NavigationWorldTest, AutoGenerateBoundaryLinksCreatesLinks)
{
    GridSettings settingsA;
    settingsA.Width = 4; settingsA.Depth = 4; settingsA.CellSize = 1.0f;
    settingsA.Origin.X = 0.0f; settingsA.Origin.Z = 0.0f;

    GridSettings settingsB;
    settingsB.Width = 4; settingsB.Depth = 4; settingsB.CellSize = 1.0f;
    settingsB.Origin.X = 3.0f; settingsB.Origin.Z = 0.0f; // B overlaps A's last column — boundary cell centers coincide at X=3.5

    NavMapHandle mapA = m_World.AddGridMap(settingsA);
    NavMapHandle mapB = m_World.AddGridMap(settingsB);
    ASSERT_TRUE(mapA.IsValid());
    ASSERT_TRUE(mapB.IsValid());

    EXPECT_EQ(m_World.GetActiveNavLinkCount(), 0u);
    m_World.AutoGenerateBoundaryLinks(mapA, mapB);

    EXPECT_GE(m_World.GetActiveNavLinkCount(), 1u);

    bool foundValidLink = false;
    m_World.ForEachNavLink([&](NavLinkId /*id*/, const NavLink& link)
    {
        EXPECT_TRUE(link.Bidirectional);
        foundValidLink = true;
        return true;
    });
    EXPECT_TRUE(foundValidLink);
}

// Two grids that meet 300 km out generate their links where the same grids generate them at the origin,
// to the millimeter. The corner is 6.8 mm short of 300 km, and two adjacent 32-bit values there are
// 31.25 mm apart.
TEST(NavigationWorldTests, BoundaryLinksOfTwoGrids300KilometersOutLieWhereTheyLieAtTheOrigin)
{
    constexpr float64 kFar = 300000.0 - 7.0 / 1024.0;
    std::vector<std::vector<std::pair<Mathematics::Vector3F64, Mathematics::Vector3F64>>> links;
    for (const float64 offset : {0.0, kFar})
    {
        NavigationWorld world;
        GridSettings settingsA;
        settingsA.Width = 4; settingsA.Depth = 4; settingsA.CellSize = 0.5f;
        settingsA.Origin = Mathematics::WorldPosition{offset - 1.5, 0.0, offset};
        GridSettings settingsB = settingsA;
        settingsB.Origin.X = offset; // B overlaps A's last column: their centers meet
        const NavMapHandle mapA = world.AddGridMap(settingsA);
        const NavMapHandle mapB = world.AddGridMap(settingsB);
        world.AutoGenerateBoundaryLinks(mapA, mapB);

        // Each link's ends as offsets from (offset, 0, offset).
        const Mathematics::WorldPosition layout{offset, 0.0, offset};
        std::vector<std::pair<Mathematics::Vector3F64, Mathematics::Vector3F64>> generated;
        world.ForEachNavLink([&](NavLinkId, const NavLink& link) {
            generated.push_back({link.Source.ExactOffsetFrom(layout), link.Target.ExactOffsetFrom(layout)});
            return true;
        });
        links.push_back(generated);
    }

    ASSERT_FALSE(links[0].empty());
    ASSERT_EQ(links[0].size(), links[1].size());
    for (size_t i = 0; i < links[0].size(); ++i)
    {
        EXPECT_NEAR(links[1][i].first.X, links[0][i].first.X, 0.001) << "link " << i;
        EXPECT_NEAR(links[1][i].first.Z, links[0][i].first.Z, 0.001) << "link " << i;
        EXPECT_NEAR(links[1][i].second.X, links[0][i].second.X, 0.001) << "link " << i;
        EXPECT_NEAR(links[1][i].second.Z, links[0][i].second.Z, 0.001) << "link " << i;
    }
}

// SolveGridPaths solves every request before it returns, on a pool or on the
// caller, writes each solve's points without touching the PathBuffer, and
// leaves HasActivePathJobs false.
TEST(NavigationWorldTests, SolveGridPathsMatchesFindPathAndLeavesNoActiveJobs)
{
    NavigationWorld world;
    GridSettings settings;
    settings.Width = 24; settings.Depth = 24; settings.CellSize = 1.0f;
    const NavMapHandle handle = world.AddGridMap(settings);
    for (uint32 z = 2; z < 22; ++z)
        world.GetGridMap(handle)->SetCellBlocked(12, z, true);

    std::vector<GridPathSolve> solves(6);
    for (uint32 i = 0; i < solves.size(); ++i)
    {
        solves[i].Map = handle;
        solves[i].Request.Start.X = 1.5f; solves[i].Request.Start.Z = 1.5f + 4.0f * static_cast<float32>(i);
        solves[i].Request.End.X = 22.5f; solves[i].Request.End.Z = 22.5f - 4.0f * static_cast<float32>(i);
    }
    solves.back().Map = NavMapHandle{};

    JobSystem::WorkStealingThreadPool pool(4);
    for (JobSystem::WorkStealingThreadPool* poolArm : {static_cast<JobSystem::WorkStealingThreadPool*>(nullptr), &pool})
    {
        EXPECT_FALSE(world.HasActivePathJobs());
        world.SolveGridPaths(poolArm, solves);
        EXPECT_FALSE(world.HasActivePathJobs());
        EXPECT_EQ(world.GetPathBuffer().GetPointCount({0, 1}), 0u) << "a solve allocated in the PathBuffer";
        for (uint32 i = 0; i + 1 < solves.size(); ++i)
        {
            PathHandle expected;
            ASSERT_EQ(world.FindPath(handle, solves[i].Request, expected), PathStatus::Complete);
            ASSERT_EQ(solves[i].Status, PathStatus::Complete) << "solve " << i;
            std::vector<Mathematics::WorldPosition> points(world.GetPathBuffer().GetPointCount(expected));
            world.GetPathBuffer().CopyPoints(expected, points.data(), static_cast<uint32>(points.size()));
            world.GetPathBuffer().FreePath(expected);
            ASSERT_EQ(solves[i].Points.size(), points.size()) << "solve " << i;
            for (std::size_t p = 0; p < points.size(); ++p)
            {
                EXPECT_EQ(solves[i].Points[p].X, points[p].X);
                EXPECT_EQ(solves[i].Points[p].Z, points[p].Z);
            }
        }
        EXPECT_EQ(solves.back().Status, PathStatus::Failed) << "a handle naming no grid map solves to Failed";
        EXPECT_TRUE(solves.back().Points.empty());
    }
    pool.Shutdown();
}

TEST(NavigationWorldTests, MapHandlesNeverAliasAcrossInstances)
{
    GridSettings settings;
    settings.Width = 4;
    settings.Depth = 4;
    NavMapHandle stale;
    {
        NavigationWorld first;
        stale = first.AddGridMap(settings);
    }
    NavigationWorld second;
    const NavMapHandle fresh = second.AddGridMap(settings);
    EXPECT_EQ(fresh.Index, stale.Index);
    EXPECT_NE(fresh.Generation, stale.Generation);
    EXPECT_EQ(second.GetGridMap(stale), nullptr);
    EXPECT_NE(second.GetGridMap(fresh), nullptr);
}

namespace
{

// A grid A* solver's scratch per cell: g score, parent, closed flag and visit stamp.
constexpr uint64 kSolverBytesPerCell = sizeof(float32) + sizeof(uint32) + sizeof(uint8) + sizeof(uint16);

GridSettings SquareGrid(uint32 size)
{
    GridSettings settings;
    settings.Width = size;
    settings.Depth = size;
    settings.CellSize = 1.0f;
    return settings;
}

// A request from one corner of a square grid of `size` cells to the opposite one.
PathRequest CornerToCorner(uint32 size)
{
    PathRequest request;
    request.Start.X = 0.5f; request.Start.Z = 0.5f;
    request.End.X = static_cast<float32>(size) - 0.5f; request.End.Z = static_cast<float32>(size) - 0.5f;
    return request;
}

} // namespace

// Removing the world's only grid map frees the scratch of every solver its solves used, the pool
// workers' included, and keeps the solvers for the next solve.
TEST(NavigationWorldTests, RemovingTheOnlyGridMapFreesEverySolversScratch)
{
    constexpr uint32 kSize = 256;
    NavigationWorld world;
    const NavMapHandle handle = world.AddGridMap(SquareGrid(kSize));
    std::vector<GridPathSolve> solves(16);
    for (GridPathSolve& solve : solves)
    {
        solve.Map = handle;
        solve.Request = CornerToCorner(kSize);
    }
    JobSystem::WorkStealingThreadPool pool(4);
    world.SolveGridPaths(&pool, solves);
    for (const GridPathSolve& solve : solves)
        ASSERT_EQ(solve.Status, PathStatus::Complete);

    const SolverScratchStatistics before = world.GetSolverScratchStatistics();
    EXPECT_GE(before.Solvers, 1u);
    EXPECT_EQ(before.SolversHoldingScratch, before.Solvers);
    EXPECT_EQ(before.HeldBytes, before.Solvers * kSolverBytesPerCell * kSize * kSize);

    world.RemoveMap(handle);
    const SolverScratchStatistics after = world.GetSolverScratchStatistics();
    EXPECT_EQ(after.Solvers, before.Solvers);
    EXPECT_EQ(after.SolversHoldingScratch, 0u);
    EXPECT_EQ(after.HeldBytes, 0u);
}

// Removing a grid map keeps the scratch the largest grid map left needs; replacing a grid map with
// a smaller one frees a solver's scratch beyond the new largest grid map. The high-water mark keeps
// the most one solver held.
TEST(NavigationWorldTests, SolverScratchShrinksToTheLargestGridMapLeft)
{
    constexpr uint32 kLarge = 512;
    constexpr uint32 kSmall = 64;
    NavigationWorld world;
    const NavMapHandle large = world.AddGridMap(SquareGrid(kLarge));
    const NavMapHandle small = world.AddGridMap(SquareGrid(kSmall));
    PathHandle path;
    ASSERT_EQ(world.FindPath(large, CornerToCorner(kLarge), path), PathStatus::Complete);
    world.GetPathBuffer().FreePath(path);
    const uint64 largeBytes = kSolverBytesPerCell * kLarge * kLarge;
    EXPECT_EQ(world.GetSolverScratchStatistics().SolverHighWaterBytes, largeBytes);

    world.RemoveMap(small);
    EXPECT_EQ(world.GetSolverScratchStatistics().HeldBytes, largeBytes) << "the large grid map is still in the world";

    ASSERT_NE(world.ReplaceGridMap(large, std::make_unique<GridMap>(SquareGrid(kSmall))), nullptr);
    const SolverScratchStatistics replaced = world.GetSolverScratchStatistics();
    EXPECT_EQ(replaced.HeldBytes, 0u);
    EXPECT_EQ(replaced.SolverHighWaterBytes, largeBytes);
}

// A solver's scratch is no larger than the largest grid it solved on, so removing a map smaller than
// a grid still in the world keeps it, whatever order the solver grew in. The sizes overshoot under
// both doubling and 1.5x vector growth.
TEST(NavigationWorldTests, SolverScratchGrownTwiceIsKeptForTheLargestGridMapLeft)
{
    NavigationWorld world;
    const NavMapHandle medium = world.AddGridMap(SquareGrid(100));
    const NavMapHandle large = world.AddGridMap(SquareGrid(110));
    const NavMapHandle tiny = world.AddGridMap(SquareGrid(8));
    PathHandle path;
    ASSERT_EQ(world.FindPath(medium, CornerToCorner(100), path), PathStatus::Complete);
    world.GetPathBuffer().FreePath(path);
    ASSERT_EQ(world.FindPath(large, CornerToCorner(110), path), PathStatus::Complete);
    world.GetPathBuffer().FreePath(path);
    const uint64 heldBefore = world.GetSolverScratchStatistics().HeldBytes;
    world.RemoveMap(tiny);
    const uint64 heldAfter = world.GetSolverScratchStatistics().HeldBytes;
    EXPECT_EQ(heldAfter, kSolverBytesPerCell * 110 * 110) << "before " << heldBefore << " after " << heldAfter;
}

namespace
{

// A wall across the middle column of a square grid with one gap at the far edge, so a path between
// the two near corners detours around it and the solve expands most of the grid.
void WallWithFarGap(GridMap& grid, uint32 size)
{
    for (uint32 z = 0; z + 1 < size; ++z)
        grid.SetCellBlocked(size / 2, z, true);
}

// A request between the two near corners of a square grid of `size` cells, across the wall,
// unsmoothed so the path keeps one point per cell it crosses.
PathRequest AcrossTheWall(uint32 size)
{
    PathRequest request;
    request.Start.X = 0.5f; request.Start.Z = 0.5f;
    request.End.X = static_cast<float32>(size) - 0.5f; request.End.Z = 0.5f;
    request.SmoothPath = false;
    return request;
}

// The point count of a Complete path, or 0 when the solve did not complete; frees the path.
uint32 PointCount(PathStatus status, PathBuffer& pathBuffer, PathHandle path)
{
    const uint32 points = status == PathStatus::Complete ? pathBuffer.GetPointCount(path) : 0;
    pathBuffer.FreePath(path);
    return points;
}

// Solves `solves` paths through the world's FindPath on `handle` and as many on the standalone
// grid, counting those whose point count matches `expectedPoints`, then sets `done`.
void SolveWhileOtherWorldsChurn(NavigationWorld& world, NavMapHandle handle, const GridMap& standalone,
                                const PathRequest& request, uint32 solves, uint32 expectedPoints,
                                std::atomic<uint32>& matched, std::atomic<bool>& done)
{
    PathBuffer standalonePathBuffer;
    for (uint32 i = 0; i < solves; ++i)
    {
        PathHandle worldPath;
        const PathStatus worldStatus = world.FindPath(handle, request, worldPath);
        if (PointCount(worldStatus, world.GetPathBuffer(), worldPath) == expectedPoints)
            matched.fetch_add(1, std::memory_order_relaxed);
        PathHandle standalonePath;
        const PathStatus standaloneStatus = standalone.FindPath(request, standalonePathBuffer, standalonePath);
        if (PointCount(standaloneStatus, standalonePathBuffer, standalonePath) == expectedPoints)
            matched.fetch_add(1, std::memory_order_relaxed);
    }
    done.store(true, std::memory_order_release);
}

} // namespace

// A world's grid map removal and its destruction touch only that world's solver scratch: solves
// through another world's FindPath and on a standalone grid map run on another thread meanwhile and
// find the same path as a solve alone does.
TEST(NavigationWorldTests, AWorldsScratchReleaseLeavesOtherSolvesRunning)
{
    constexpr uint32 kSize = 512;
    constexpr uint32 kSolves = 3;
    NavigationWorld solving;
    const NavMapHandle handle = solving.AddGridMap(SquareGrid(kSize));
    WallWithFarGap(*solving.GetGridMap(handle), kSize);
    GridMap standalone(SquareGrid(kSize));
    WallWithFarGap(standalone, kSize);
    const PathRequest request = AcrossTheWall(kSize);
    PathHandle alone;
    const PathStatus aloneStatus = standalone.FindPath(request, solving.GetPathBuffer(), alone);
    const uint32 expectedPoints = PointCount(aloneStatus, solving.GetPathBuffer(), alone);
    ASSERT_GT(expectedPoints, kSize) << "the path detours around the wall";

    std::atomic<uint32> matched{0};
    std::atomic<bool> done{false};
    std::thread solver(SolveWhileOtherWorldsChurn, std::ref(solving), handle, std::cref(standalone),
                       std::cref(request), kSolves, expectedPoints, std::ref(matched), std::ref(done));
    do
    {
        NavigationWorld other;
        const NavMapHandle otherHandle = other.AddGridMap(SquareGrid(8));
        PathHandle otherPath;
        other.FindPath(otherHandle, CornerToCorner(8), otherPath);
        other.GetPathBuffer().FreePath(otherPath);
        other.RemoveMap(otherHandle);
    } while (!done.load(std::memory_order_acquire));
    solver.join();
    EXPECT_EQ(matched.load(), 2 * kSolves);
}

// A goal walled off from the start fails without a search. AStarSolver::Solve sizes its scratch
// before it expands the first cell, so a world whose solvers hold no scratch after the solve
// expanded nothing; a solve that does search then holds the scratch for the grid.
TEST(NavigationWorldTests, AGoalInAnotherRegionFailsWithoutASearch)
{
    constexpr uint32 kSize = 64;
    NavigationWorld world;
    const NavMapHandle handle = world.AddGridMap(SquareGrid(kSize));
    GridMap& grid = *world.GetGridMap(handle);
    // One open cell at (40, 40), walled by the eight cells around it.
    for (uint32 z = 39; z <= 41; ++z)
        for (uint32 x = 39; x <= 41; ++x)
            grid.SetCellBlocked(x, z, x != 40 || z != 40);

    std::vector<GridPathSolve> solves(1);
    solves[0].Map = handle;
    solves[0].Request.Start.X = 0.5f;
    solves[0].Request.Start.Z = 0.5f;
    solves[0].Request.End.X = 40.5f;
    solves[0].Request.End.Z = 40.5f;
    world.SolveGridPaths(nullptr, solves);
    EXPECT_EQ(solves[0].Status, PathStatus::Failed);
    EXPECT_EQ(world.GetSolverScratchStatistics().HeldBytes, 0u) << "the solve to the walled cell searched";

    PathHandle path;
    ASSERT_EQ(world.FindPath(handle, CornerToCorner(kSize), path), PathStatus::Complete);
    world.GetPathBuffer().FreePath(path);
    EXPECT_EQ(world.GetSolverScratchStatistics().HeldBytes, kSolverBytesPerCell * kSize * kSize);
}

namespace
{

// A solve on `handle` from cell (5, 5) to the centre of cell (goalX, goalZ) for an agent one cell
// in radius, so its footprint is the 3 x 3 cells around it.
GridPathSolve WideAgentSolve(NavMapHandle handle, uint32 goalX, uint32 goalZ)
{
    GridPathSolve solve;
    solve.Map = handle;
    solve.Request.Start.X = 5.5f;
    solve.Request.Start.Z = 5.5f;
    solve.Request.End.X = static_cast<float32>(goalX) + 0.5f;
    solve.Request.End.Z = static_cast<float32>(goalZ) + 0.5f;
    solve.Request.AgentRadius = 1.0f;
    return solve;
}

} // namespace

// A one-cell gap in the wall at x = 32 keeps one region, but a footprint three cells wide cannot pass it.
// The search closes the cells the footprint fits on the start's side (x 1 to 30, z 1 to 62), and the flood
// from the goal adds one cell for each after the first 256. With the gap closed, no search runs.
TEST(NavigationWorldTests, AGoalTheFootprintCannotReachRecordsAnUnreachableSearch)
{
    constexpr uint32 kSize = 64;
    constexpr uint32 kWallX = 32;
    constexpr uint32 kGapZ = 32;
    NavigationWorld world;
    const NavMapHandle handle = world.AddGridMap(SquareGrid(kSize));
    GridMap& grid = *world.GetGridMap(handle);
    for (uint32 z = 0; z < kSize; ++z)
        grid.SetCellBlocked(kWallX, z, z != kGapZ);

    std::vector<GridPathSolve> solves{WideAgentSolve(handle, 50, 50), WideAgentSolve(handle, 20, 20)};
    world.SolveGridPaths(nullptr, solves);
    const GridSolveRecord& unreachable = solves[0].Record;
    const GridSolveRecord& reached = solves[1].Record;

    EXPECT_EQ(solves[0].Status, PathStatus::Failed);
    EXPECT_EQ(unreachable.End, GridSolveEnd::Unreachable);
    constexpr uint32 kStartSideCells = 30u * 62u;
    constexpr uint32 kStartSideOnlyExpansions = 256u; // AStarSolver closes these before the goal side starts
    EXPECT_EQ(unreachable.Expansions, kStartSideCells + (kStartSideCells - kStartSideOnlyExpansions));
    EXPECT_EQ(unreachable.StartX, 5u);
    EXPECT_EQ(unreachable.StartZ, 5u);
    EXPECT_EQ(unreachable.GoalX, 50u);
    EXPECT_EQ(unreachable.GoalZ, 50u);
    EXPECT_EQ(unreachable.AgentCellRadius, 1u);

    EXPECT_EQ(solves[1].Status, PathStatus::Complete);
    EXPECT_EQ(reached.End, GridSolveEnd::Reached);
    EXPECT_GT(reached.Expansions, 0u);
    EXPECT_GT(unreachable.Expansions, reached.Expansions);

    grid.SetCellBlocked(kWallX, kGapZ, true);
    std::vector<GridPathSolve> walled{WideAgentSolve(handle, 50, 50)};
    world.SolveGridPaths(nullptr, walled);
    EXPECT_EQ(walled[0].Status, PathStatus::Failed);
    EXPECT_EQ(walled[0].Record.End, GridSolveEnd::OtherRegion);
    EXPECT_EQ(walled[0].Record.Expansions, 0u);
}
