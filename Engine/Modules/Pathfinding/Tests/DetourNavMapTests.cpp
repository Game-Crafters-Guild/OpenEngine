#include <gtest/gtest.h>
#include "CrowdBypassSearch.h"
#include "GroundDetail/NavGroundTriangles.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/ScratchScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "Pathfinding/PathBuffer.h"

#include <DetourCommon.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

// ---------------------------------------------------------------------------
// Test geometry: a subdivided 20x20 flat plane at Y=0, centered at origin.
// Grid of triangles to give Recast enough spans to work with.
// ---------------------------------------------------------------------------
namespace DetourTestHelpers
{
namespace
{

constexpr uint32 kGridRes = 10; // 10x10 quads = 200 triangles
static constexpr float32 kPlaneSize = 20.0f;
static constexpr float32 kPlaneHalf = kPlaneSize * 0.5f;

struct PlaneGeometry
{
    std::vector<float32> Vertices;
    std::vector<uint32> Indices;
    uint32 VertexCount = 0;
    uint32 TriangleCount = 0;
};

PlaneGeometry BuildPlane()
{
    PlaneGeometry g;
    const uint32 vertsPerSide = kGridRes + 1;
    g.VertexCount = vertsPerSide * vertsPerSide;
    g.Vertices.resize(g.VertexCount * 3);

    for (uint32 z = 0; z <= kGridRes; ++z)
    {
        for (uint32 x = 0; x <= kGridRes; ++x)
        {
            uint32 idx = (z * vertsPerSide + x) * 3;
            g.Vertices[idx + 0] = -kPlaneHalf + static_cast<float32>(x) * (kPlaneSize / kGridRes);
            g.Vertices[idx + 1] = 0.0f;
            g.Vertices[idx + 2] = -kPlaneHalf + static_cast<float32>(z) * (kPlaneSize / kGridRes);
        }
    }

    g.TriangleCount = kGridRes * kGridRes * 2;
    g.Indices.resize(g.TriangleCount * 3);
    uint32 ti = 0;
    for (uint32 z = 0; z < kGridRes; ++z)
    {
        for (uint32 x = 0; x < kGridRes; ++x)
        {
            uint32 topLeft = z * vertsPerSide + x;
            uint32 topRight = topLeft + 1;
            uint32 botLeft = topLeft + vertsPerSide;
            uint32 botRight = botLeft + 1;

            g.Indices[ti++] = topLeft;
            g.Indices[ti++] = botLeft;
            g.Indices[ti++] = topRight;

            g.Indices[ti++] = topRight;
            g.Indices[ti++] = botLeft;
            g.Indices[ti++] = botRight;
        }
    }
    return g;
}

// Appends an axis-aligned box to `geometry` so navmesh tests can place a wall obstacle.
void AppendBox(PlaneGeometry& geometry, const Mathematics::Vector3& minimum, const Mathematics::Vector3& maximum)
{
    const uint32 base = geometry.VertexCount;
    const std::array<Mathematics::Vector3, 8> corners{{
        {minimum.x, minimum.y, minimum.z}, {maximum.x, minimum.y, minimum.z},
        {maximum.x, minimum.y, maximum.z}, {minimum.x, minimum.y, maximum.z},
        {minimum.x, maximum.y, minimum.z}, {maximum.x, maximum.y, minimum.z},
        {maximum.x, maximum.y, maximum.z}, {minimum.x, maximum.y, maximum.z},
    }};
    for (const Mathematics::Vector3& corner : corners)
    {
        geometry.Vertices.push_back(corner.x);
        geometry.Vertices.push_back(corner.y);
        geometry.Vertices.push_back(corner.z);
    }
    constexpr std::array<std::array<uint32, 3>, 12> kFaces{{
        {0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7},
        {0, 1, 5}, {0, 5, 4}, {2, 3, 7}, {2, 7, 6},
        {1, 2, 6}, {1, 6, 5}, {3, 0, 4}, {3, 4, 7},
    }};
    for (const auto& face : kFaces)
    {
        geometry.Indices.push_back(base + face[0]);
        geometry.Indices.push_back(base + face[1]);
        geometry.Indices.push_back(base + face[2]);
    }
    geometry.VertexCount += static_cast<uint32>(corners.size());
    geometry.TriangleCount += static_cast<uint32>(kFaces.size());
}

NavMeshSettings MakeDetourSettings()
{
    NavMeshSettings s;
    s.CellSize = 0.3f;
    s.AgentRadius = 0.6f;
    s.AgentHeight = 2.0f;
    s.StepHeight = 0.9f;
    s.MaxSlope = 45.0f;
    return s;
}

// A chart whose tiles (0, 0) to (1, 1) meet at the plane's centre: 64 cells of 0.3 m is 19.2 m, so
// each tile holds a 10 m half of the 20 m plane and every path across it crosses a tile edge.
NavMeshChart MakePlaneChart(const NavMeshSettings& settings)
{
    const float32 tileSize = DetourNavMap::GetTileSize(settings);
    NavMeshChart chart;
    chart.Origin = Mathematics::WorldPosition{-tileSize, -1.0, -tileSize};
    chart.Span = 2.0f * tileSize;
    return chart;
}

// The plane's vertices moved into `chart`'s frame, the input BuildTile reads.
PlaneGeometry InChart(const PlaneGeometry& plane, const NavMeshChart& chart)
{
    PlaneGeometry local = plane;
    for (size_t i = 0; i < local.Vertices.size(); i += 3)
    {
        const Mathematics::Vector3 point =
            chart.ToChart(Mathematics::WorldPosition{plane.Vertices[i], plane.Vertices[i + 1], plane.Vertices[i + 2]});
        local.Vertices[i] = point.x;
        local.Vertices[i + 1] = point.y;
        local.Vertices[i + 2] = point.z;
    }
    return local;
}

DetourNavMap::InputGeometry MakePlaneInput(const PlaneGeometry& plane)
{
    DetourNavMap::InputGeometry geo;
    geo.Vertices = plane.Vertices.data();
    geo.VertexCount = plane.VertexCount;
    geo.Indices = plane.Indices.data();
    geo.TriangleCount = plane.TriangleCount;
    return geo;
}

// Initializes `navMap` with the plane's chart and builds and adds its four tiles from `plane`.
bool BuildAllTiles(DetourNavMap& navMap, const NavMeshSettings& settings, const PlaneGeometry& plane)
{
    const NavMeshChart chart = MakePlaneChart(settings);
    if (!navMap.Initialize(settings, chart))
        return false;
    const PlaneGeometry local = InChart(plane, chart);
    for (int32 tz = 0; tz < 2; ++tz)
    {
        for (int32 tx = 0; tx < 2; ++tx)
        {
            NavMeshTileData tile;
            std::string error;
            if (!DetourNavMap::BuildTile(settings, {chart.Id, tx, tz}, MakePlaneInput(local), tile, error) ||
                !navMap.AddTile(tile))
                return false;
        }
    }
    return navMap.GetTileCount() > 0;
}

} // anonymous namespace
} // namespace DetourTestHelpers

TEST(NavGroundTrianglesTests, RebuildingAndQueryingAWarmGridAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    const auto plane = DetourTestHelpers::BuildPlane();
    const auto buildAndQuery = [&plane]()
    {
        Memory::ScratchScope scratch;
        const NavGroundTriangles grid(scratch, plane.Vertices, plane.Indices, {-10.0f, 0.0f, -10.0f}, 1.0f, 20, 20);
        NavGroundTriangles::Ground ground;
        return grid.FindHighest(0.0f, 0.0f, -1.0f, 1.0f, ground);
    };

    ASSERT_TRUE(buildAndQuery());
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    const bool found = buildAndQuery();
    EXPECT_EQ(scope.Count(), 0u);
    EXPECT_TRUE(found);
}

TEST(NavGroundTrianglesTests, AnEmptyGridHasNoSurfaceInEitherQuery)
{
    Memory::ScratchScope scratch;
    const NavGroundTriangles grid(scratch, {}, {}, {}, 1.0f, 2, 2);
    NavGroundTriangles::Ground ground;
    EXPECT_FALSE(grid.FindHighest(0.25f, 0.25f, -1.0f, 1.0f, ground));
    float32 height = 0.0f;
    EXPECT_FALSE(grid.FindNearest({0.25f, 0.0f, 0.25f}, 1.0f, height));
}

TEST(NavGroundTrianglesTests, TheLastTriangleSurvivesEitherSideOfTheIndexWidthBoundary)
{
    const std::vector<float32> vertices{0.0f, 2.0f, 0.0f, 2.0f, 2.0f, 0.0f, 0.0f, 2.0f, 2.0f};
    for (const uint32 last : {65535u, 65536u})
    {
        std::vector<uint32> indices(3 * last, 0u);
        indices.insert(indices.end(), {0u, 1u, 2u});
        Memory::ScratchScope scratch;
        const NavGroundTriangles grid(scratch, vertices, indices, {}, 1.0f, 4, 4);
        NavGroundTriangles::Ground ground;
        ASSERT_TRUE(grid.FindHighest(1.25f, 0.25f, 1.0f, 3.0f, ground));
        EXPECT_EQ(ground.Height, 2.0f);
        EXPECT_FALSE(grid.FindHighest(3.25f, 3.25f, 1.0f, 3.0f, ground));
    }
}

TEST(NavGroundTrianglesTests, EqualHeightsKeepTheFirstSlopeAndEqualDistancesKeepTheLastSurface)
{
    const std::vector<uint32> indices{0, 1, 2, 3, 4, 5};
    const std::vector<float32> slopes{0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, -1, 1};
    Memory::ScratchScope scratch;
    const NavGroundTriangles crossing(scratch, slopes, indices, {}, 1.0f, 1, 1);
    NavGroundTriangles::Ground ground;
    ASSERT_TRUE(crossing.FindHighest(0.25f, 0.25f, -1.0f, 1.0f, ground));
    EXPECT_EQ(ground.RiseX, 0.0f);

    const std::vector<float32> layers{0, -1, 0, 1, -1, 0, 0, -1, 1, 0, 1, 0, 1, 1, 0, 0, 1, 1};
    const NavGroundTriangles parallel(scratch, layers, indices, {}, 1.0f, 1, 1);
    float32 height = 0.0f;
    ASSERT_TRUE(parallel.FindNearest({0.25f, 0.0f, 0.25f}, 1.0f, height));
    EXPECT_EQ(height, 1.0f);
}

// ---------------------------------------------------------------------------
// Fixture: builds a navmesh once for tests that need it
// ---------------------------------------------------------------------------
class DetourNavMapBuiltTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Plane = DetourTestHelpers::BuildPlane();
        auto settings = DetourTestHelpers::MakeDetourSettings();
        ASSERT_TRUE(DetourTestHelpers::BuildAllTiles(m_NavMap, settings, m_Plane))
            << "Failed to build navmesh from test plane geometry ("
            << m_Plane.VertexCount << " verts, " << m_Plane.TriangleCount << " tris)";
    }

    DetourTestHelpers::PlaneGeometry m_Plane;
    DetourNavMap m_NavMap;
    PathBuffer m_PathBuffer;
};

// ===========================================================================
// Unbuilt / stub tests (existing)
// ===========================================================================

TEST(DetourNavMapTests, ConstructAndDestroy)
{
    DetourNavMap navMap;
    // Should not crash on destruction
}

TEST(DetourNavMapTests, IsBuiltReturnsFalseInitially)
{
    DetourNavMap navMap;
    EXPECT_FALSE(navMap.IsBuilt());
}

TEST(DetourNavMapTests, FindPathReturnsFailedWhenNotBuilt)
{
    DetourNavMap navMap;
    PathBuffer pathBuffer;
    PathHandle outPath;

    PathRequest request;
    request.Start.X = 0.0f; request.Start.Z = 0.0f;
    request.End.X = 5.0f; request.End.Z = 5.0f;

    PathStatus status = navMap.FindPath(request, pathBuffer, outPath);
    EXPECT_EQ(status, PathStatus::Failed);
}

TEST(DetourNavMapTests, IsPointNavigableReturnsFalseWhenNotBuilt)
{
    DetourNavMap navMap;
    EXPECT_FALSE(navMap.IsPointNavigable({1.0f, 0.0f, 1.0f}, 0.5f));
}

TEST(DetourNavMapTests, GetClosestNavigablePointReturnsFalseWhenNotBuilt)
{
    DetourNavMap navMap;
    Mathematics::WorldPosition out;
    EXPECT_FALSE(navMap.GetClosestNavigablePoint({1.0f, 0.0f, 1.0f}, 5.0f, out));
}

TEST(DetourNavMapTests, RaycastReturnsFalseWhenNotBuilt)
{
    DetourNavMap navMap;
    Mathematics::WorldPosition hitPoint;
    EXPECT_FALSE(navMap.Raycast({0.0f, 0.0f, 0.0f}, {5.0f, 0.0f, 5.0f}, hitPoint));
}

TEST(DetourNavMapTests, GetDebugCountsReturnZeroWhenNotBuilt)
{
    DetourNavMap navMap;
    EXPECT_EQ(navMap.GetDebugVertexCount(), 0u);
    EXPECT_EQ(navMap.GetDebugTriangleCount(), 0u);
}

// ===========================================================================
// Build tests
// ===========================================================================

TEST(DetourNavMapTests, BuildWithValidGeometrySucceeds)
{
    DetourNavMap navMap;
    auto plane = DetourTestHelpers::BuildPlane();
    auto settings = DetourTestHelpers::MakeDetourSettings();
    EXPECT_TRUE(DetourTestHelpers::BuildAllTiles(navMap, settings, plane));
    EXPECT_TRUE(navMap.IsBuilt());
    EXPECT_EQ(navMap.GetTileCount(), 4u);
}

TEST(DetourNavMapTests, TileWithoutGeometryBuildsEmpty)
{
    const auto settings = DetourTestHelpers::MakeDetourSettings();
    NavMeshTileData tile;
    std::string error;
    EXPECT_TRUE(DetourNavMap::BuildTile(settings, {0, 1, 0}, DetourNavMap::InputGeometry{}, tile, error)) << error;
    EXPECT_TRUE(tile.Data.empty());
    EXPECT_EQ(tile.Key, (NavTileKey{0, 1, 0}));
}

TEST(DetourNavMapTests, BuildProducesDebugMesh)
{
    DetourNavMap navMap;
    auto plane = DetourTestHelpers::BuildPlane();
    auto settings = DetourTestHelpers::MakeDetourSettings();
    ASSERT_TRUE(DetourTestHelpers::BuildAllTiles(navMap, settings, plane));

    EXPECT_GT(navMap.GetDebugVertexCount(), 0u);
    EXPECT_GT(navMap.GetDebugTriangleCount(), 0u);
    EXPECT_NE(navMap.GetDebugVertices(), nullptr);
    EXPECT_NE(navMap.GetDebugIndices(), nullptr);
}

TEST(DetourNavMapTests, RebuildReplacesNavMesh)
{
    DetourNavMap navMap;
    auto plane = DetourTestHelpers::BuildPlane();
    auto settings = DetourTestHelpers::MakeDetourSettings();

    ASSERT_TRUE(DetourTestHelpers::BuildAllTiles(navMap, settings, plane));
    EXPECT_GT(navMap.GetDebugVertexCount(), 0u);

    // A coarser cell builds the same four tiles over a larger area.
    settings.CellSize = 0.5f;
    ASSERT_TRUE(DetourTestHelpers::BuildAllTiles(navMap, settings, plane));
    EXPECT_TRUE(navMap.IsBuilt());
    EXPECT_EQ(navMap.GetTileCount(), 4u);
    EXPECT_GT(navMap.GetDebugVertexCount(), 0u);
}

TEST(DetourNavMapTests, BuildTileAddTileRemoveTileRoundTrip)
{
    const auto settings = DetourTestHelpers::MakeDetourSettings();
    const auto chart = DetourTestHelpers::MakePlaneChart(settings);
    const auto plane = DetourTestHelpers::InChart(DetourTestHelpers::BuildPlane(), chart);
    DetourNavMap navMap;
    ASSERT_TRUE(navMap.Initialize(settings, chart));
    EXPECT_EQ(navMap.GetTileCount(), 0u);

    NavMeshTileData tile;
    std::string error;
    ASSERT_TRUE(DetourNavMap::BuildTile(settings, {chart.Id, 1, 1}, DetourTestHelpers::MakePlaneInput(plane), tile,
                                        error))
        << error;
    ASSERT_FALSE(tile.Data.empty());
    EXPECT_GT(tile.PolygonCount, 0u);

    ASSERT_TRUE(navMap.AddTile(tile));
    EXPECT_EQ(navMap.GetTileCount(), 1u);
    EXPECT_EQ(navMap.GetPolygonCount(), tile.PolygonCount);
    EXPECT_EQ(navMap.GetTileDataBytes(), tile.Data.size());

    // Adding the same coordinates again replaces the tile rather than stacking a second one.
    ASSERT_TRUE(navMap.AddTile(tile));
    EXPECT_EQ(navMap.GetTileCount(), 1u);

    EXPECT_TRUE(navMap.RemoveTile({chart.Id, 1, 1}));
    EXPECT_EQ(navMap.GetTileCount(), 0u);
    EXPECT_FALSE(navMap.RemoveTile({chart.Id, 1, 1}));
}

namespace
{

// Where a built tile's sections start, as Detour lays them out.
struct TileLayout
{
    dtMeshHeader Header;
    size_t Polys = 0;
    size_t DetailMeshes = 0;
    size_t DetailTris = 0;
    size_t BvTree = 0;
};

TileLayout LayoutOf(const std::vector<uint8>& data)
{
    TileLayout layout;
    std::memcpy(&layout.Header, data.data(), sizeof(dtMeshHeader));
    const dtMeshHeader& h = layout.Header;
    layout.Polys = dtAlign4(sizeof(dtMeshHeader)) + dtAlign4(sizeof(float) * 3 * h.vertCount);
    layout.DetailMeshes = layout.Polys + dtAlign4(sizeof(dtPoly) * h.polyCount) + dtAlign4(sizeof(dtLink) * h.maxLinkCount);
    layout.DetailTris = layout.DetailMeshes + dtAlign4(sizeof(dtPolyDetail) * h.detailMeshCount) +
                        dtAlign4(sizeof(float) * 3 * h.detailVertCount);
    layout.BvTree = layout.DetailTris + dtAlign4(4 * h.detailTriCount);
    return layout;
}

template <typename T, typename Change>
NavMeshTileData Patched(const NavMeshTileData& tile, size_t at, Change change)
{
    NavMeshTileData patched = tile;
    T value;
    std::memcpy(&value, patched.Data.data() + at, sizeof(T));
    change(value);
    std::memcpy(patched.Data.data() + at, &value, sizeof(T));
    return patched;
}

} // namespace

// Detour reads a tile's bytes as its header describes them, without bounds checks: AddTile refuses
// bytes whose header does not match them or the key, or whose indices leave their arrays, and keeps
// the tile it holds.
TEST(DetourNavMapTests, AddTileRefusesBytesDetourCannotHold)
{
    const auto settings = DetourTestHelpers::MakeDetourSettings();
    const auto chart = DetourTestHelpers::MakePlaneChart(settings);
    const auto plane = DetourTestHelpers::InChart(DetourTestHelpers::BuildPlane(), chart);
    NavMeshTileData tile;
    std::string error;
    ASSERT_TRUE(DetourNavMap::BuildTile(settings, {chart.Id, 1, 1}, DetourTestHelpers::MakePlaneInput(plane), tile,
                                        error))
        << error;
    const TileLayout layout = LayoutOf(tile.Data);
    ASSERT_GT(layout.Header.bvNodeCount, 0);
    ASSERT_GT(layout.Header.detailTriCount, 0);

    // The bytes of tile (1, 1) under the key of tile (0, 1), into an empty map.
    {
        DetourNavMap empty;
        ASSERT_TRUE(empty.Initialize(settings, chart));
        NavMeshTileData wrongKey = tile;
        wrongKey.Key = {chart.Id, 0, 1};
        std::string refusal;
        EXPECT_FALSE(empty.AddTile(wrongKey, &refusal));
        EXPECT_EQ(refusal, "the tile's coordinates are not its key's");
        EXPECT_EQ(empty.GetTileCount(), 0u);
    }

    DetourNavMap navMap;
    ASSERT_TRUE(navMap.Initialize(settings, chart));
    ASSERT_TRUE(navMap.AddTile(tile));
    const uint32 polygons = navMap.GetPolygonCount();
    const int32 polyCount = layout.Header.polyCount;
    const int32 vertCount = layout.Header.vertCount;
    const int32 detailVertCount = layout.Header.detailVertCount;
    const auto expectRefused = [&](const NavMeshTileData& bad, const char* reason) {
        std::string refusal;
        EXPECT_FALSE(navMap.AddTile(bad, &refusal)) << reason;
        EXPECT_EQ(refusal, reason);
    };

    NavMeshTileData headerOnly = tile;
    headerOnly.Data.resize(sizeof(dtMeshHeader));
    expectRefused(headerOnly, "the tile's sections do not add up to its size");
    expectRefused(Patched<dtMeshHeader>(tile, 0,
                                        [](dtMeshHeader& h) { h.polyCount = int(DetourNavMap::kMaxPolygonsPerTile) + 1; }),
                  "the tile's header does not describe a tile this engine builds");
    expectRefused(Patched<dtPoly>(tile, layout.Polys, [&](dtPoly& p) { p.verts[0] = uint16(vertCount); }),
                  "a polygon of the tile names a vertex it does not have");
    expectRefused(Patched<dtPoly>(tile, layout.Polys, [&](dtPoly& p) { p.neis[0] = uint16(polyCount + 1); }),
                  "a polygon of the tile names a neighbor it does not have");
    expectRefused(Patched<dtPolyDetail>(tile, layout.DetailMeshes,
                                        [&](dtPolyDetail& d) { d.vertBase = uint32(detailVertCount); d.vertCount = 1; }),
                  "a detail mesh of the tile lies outside its arrays");
    expectRefused(Patched<uint8>(tile, layout.DetailTris, [](uint8& corner) { corner = 255; }),
                  "a detail triangle of the tile names a vertex it does not have");
    expectRefused(Patched<dtBVNode>(tile, layout.BvTree, [&](dtBVNode& n) { n.i = polyCount; }),
                  "a bounding-volume node of the tile names a polygon it does not have");

    EXPECT_EQ(navMap.GetTileCount(), 1u);
    EXPECT_EQ(navMap.GetPolygonCount(), polygons);
}

TEST(DetourNavMapTests, InitializeRefusesARotatedChart)
{
    const auto settings = DetourTestHelpers::MakeDetourSettings();
    NavMeshChart chart = DetourTestHelpers::MakePlaneChart(settings);
    chart.Rotation = Mathematics::Quaternion(0.70710678f, 0.0f, 0.70710678f, 0.0f);
    DetourNavMap navMap;
    EXPECT_FALSE(navMap.Initialize(settings, chart));
    EXPECT_FALSE(navMap.IsBuilt());
}

namespace
{

using NamedSettings = std::vector<std::pair<const char*, NavMeshSettings>>;

// The test settings with no agent size, step or slope: only the cell size gives a count of cells.
NavMeshSettings AgentlessSettings()
{
    NavMeshSettings settings = DetourTestHelpers::MakeDetourSettings();
    settings.AgentRadius = 0.0f;
    settings.AgentHeight = 0.0f;
    settings.StepHeight = 0.0f;
    settings.MaxSlope = 0.0f;
    return settings;
}

// Settings with a NaN setting, a negative agent radius, or a cell that is infinite or too small, each named
// with the setting that Recast takes no configuration of.
NamedSettings SettingsWithANaNOrATinyCell()
{
    const float32 nan = std::numeric_limits<float32>::quiet_NaN();
    NamedSettings cases;
    NavMeshSettings settings = DetourTestHelpers::MakeDetourSettings();
    settings.AgentRadius = -1.0f;
    cases.emplace_back("a negative agent radius (a negative border)", settings);
    settings = AgentlessSettings();
    settings.CellSize = std::numeric_limits<float32>::infinity();
    cases.emplace_back("an infinite cell and Max Slope 0 (every count is 0 cells)", settings);
    settings = DetourTestHelpers::MakeDetourSettings();
    settings.AgentRadius = nan;
    cases.emplace_back("a NaN agent radius (the radius in cells)", settings);
    settings = DetourTestHelpers::MakeDetourSettings();
    settings.AgentHeight = nan;
    cases.emplace_back("a NaN agent height (the height in cells)", settings);
    settings = DetourTestHelpers::MakeDetourSettings();
    settings.StepHeight = nan;
    cases.emplace_back("a NaN step height (the climb and the ledge climb in cells)", settings);
    settings = AgentlessSettings();
    settings.CellSize = 1.0e-9f;
    cases.emplace_back("a cell of a nanometer and no agent (the edge length, 1.2e10 cells)", settings);
    return cases;
}

// Settings with an agent radius past int32 cells, or within int32 cells with a tile heightfield past
// Recast's int32 cell indices.
NamedSettings SettingsWithARadiusTooLarge()
{
    NamedSettings cases;
    NavMeshSettings settings = DetourTestHelpers::MakeDetourSettings();
    settings.AgentRadius = 1.0e30f;
    cases.emplace_back("an agent radius of 1e30 m (the radius in cells)", settings);
    settings.AgentRadius = 1.0e9f * settings.CellSize;
    cases.emplace_back("an agent radius of 1e9 cells (the cells of the tile heightfield)", settings);
    settings.AgentRadius = 2.0e9f * settings.CellSize;
    cases.emplace_back("an agent radius of 2e9 cells (the tile heightfield's side squared, past int64)", settings);
    return cases;
}

} // namespace

TEST(DetourNavMapTests, InitializeRefusesSettingsWithACellCountNoIntegerHolds)
{
    const NavMeshChart chart = DetourTestHelpers::MakePlaneChart(DetourTestHelpers::MakeDetourSettings());
    DetourNavMap navMap;
    // Controls: the test settings, and the agentless ones at the test cell size.
    EXPECT_TRUE(navMap.Initialize(DetourTestHelpers::MakeDetourSettings(), chart));
    EXPECT_TRUE(navMap.Initialize(AgentlessSettings(), chart));
    for (const NamedSettings& cases : {SettingsWithANaNOrATinyCell(), SettingsWithARadiusTooLarge()})
        for (const auto& [name, settings] : cases)
        {
            EXPECT_FALSE(navMap.Initialize(settings, chart)) << name;
            EXPECT_FALSE(navMap.IsBuilt()) << name;
        }
}

// BuildTile is static and does not pass through Initialize: it refuses the same settings with an error.
TEST(DetourNavMapTests, BuildTileRefusesSettingsWithACellCountNoIntegerHolds)
{
    const NavMeshSettings good = DetourTestHelpers::MakeDetourSettings();
    const NavMeshChart chart = DetourTestHelpers::MakePlaneChart(good);
    const auto plane = DetourTestHelpers::InChart(DetourTestHelpers::BuildPlane(), chart);
    for (const NamedSettings& cases : {SettingsWithANaNOrATinyCell(), SettingsWithARadiusTooLarge()})
        for (const auto& [name, settings] : cases)
        {
            NavMeshTileData tile;
            std::string error;
            EXPECT_FALSE(DetourNavMap::BuildTile(settings, {chart.Id, 1, 1}, DetourTestHelpers::MakePlaneInput(plane),
                                                 tile, error))
                << name;
            EXPECT_FALSE(error.empty()) << name;
        }
}

// ===========================================================================
// Pathfinding tests (on built navmesh)
// ===========================================================================

// The boundary of a flat square is its rim, inset by the agent radius: no tile border and no edge
// between two polygons inside it is a boundary edge.
TEST_F(DetourNavMapBuiltTest, BoundaryEdgesOutlineOnlyTheRim)
{
    const uint32 edges = m_NavMap.GetDebugBoundaryEdgeCount();
    ASSERT_GT(edges, 0u);
    const float32* vertices = m_NavMap.GetDebugVertices();
    const uint32* indices = m_NavMap.GetDebugBoundaryIndices();
    ASSERT_NE(indices, nullptr);
    for (uint32 i = 0; i < edges * 2; ++i)
    {
        const float32* v = &vertices[static_cast<size_t>(indices[i]) * 3];
        EXPECT_GT(std::max(std::abs(v[0]), std::abs(v[2])), DetourTestHelpers::kPlaneHalf - 2.0f)
            << "boundary vertex inside the plane at (" << v[0] << ", " << v[2] << ")";
    }
}

TEST_F(DetourNavMapBuiltTest, FindPathOnFlatPlaneReturnsComplete)
{
    PathHandle outPath;
    PathRequest request;
    request.Start.X = -5.0f; request.Start.Y = 0.0f; request.Start.Z = -5.0f;
    request.End.X = 5.0f; request.End.Y = 0.0f; request.End.Z = 5.0f;
    request.AgentRadius = 0.6f;
    request.AgentHeight = 2.0f;

    PathStatus status = m_NavMap.FindPath(request, m_PathBuffer, outPath);
    ASSERT_EQ(status, PathStatus::Complete);
    ASSERT_TRUE(outPath.IsValid());

    uint32 pointCount = m_PathBuffer.GetPointCount(outPath);
    ASSERT_GE(pointCount, 2u) << "Path should have at least start and end";

    // First waypoint should be near start
    Mathematics::WorldPosition first = m_PathBuffer.GetPoint(outPath, 0);
    EXPECT_NEAR(first.X, -5.0f, 2.0f);
    EXPECT_NEAR(first.Z, -5.0f, 2.0f);

    // Last waypoint should be near end
    Mathematics::WorldPosition last = m_PathBuffer.GetPoint(outPath, pointCount - 1);
    EXPECT_NEAR(last.X, 5.0f, 2.0f);
    EXPECT_NEAR(last.Z, 5.0f, 2.0f);
}

TEST_F(DetourNavMapBuiltTest, PathCrossesTileBordersComplete)
{
    // (-8, -8) and (8, 8) sit in opposite tiles of the 2 x 2 layout.
    PathHandle outPath;
    PathRequest request;
    request.Start.X = -8.0f;
    request.Start.Z = -8.0f;
    request.End.X = 8.0f;
    request.End.Z = 8.0f;
    request.AgentRadius = 0.6f;
    request.AgentHeight = 2.0f;
    EXPECT_EQ(m_NavMap.FindPath(request, m_PathBuffer, outPath), PathStatus::Complete);
}

// The searches of one crowd step share its nodes: a search that gets fewer than its route has polygons ends out of
// nodes, with no route and no node over its limit.
TEST_F(DetourNavMapBuiltTest, ABypassSearchEndsOutOfNodesAtItsLimit)
{
    constexpr int32 kMaxNodes = 64;
    const auto& mesh = *static_cast<const dtNavMesh*>(m_NavMap.GetDetourNavMesh());
    const dtQueryFilter filter;
    dtNavMeshQuery query;
    ASSERT_TRUE(dtStatusSucceed(query.init(&mesh, kMaxNodes)));
    const Mathematics::Vector3 extent{1.0f, 2.0f, 1.0f};
    const Mathematics::Vector3 from = m_NavMap.GetChart().ToChart(Mathematics::WorldPosition{-8.0, 0.0, -8.0});
    const Mathematics::Vector3 to = m_NavMap.GetChart().ToChart(Mathematics::WorldPosition{8.0, 0.0, 8.0});
    dtPolyRef startPolygon = 0;
    dtPolyRef endPolygon = 0;
    Mathematics::Vector3 start;
    Mathematics::Vector3 end;
    ASSERT_TRUE(dtStatusSucceed(query.findNearestPoly(from.v, extent.v, &filter, &startPolygon, start.v)));
    ASSERT_TRUE(dtStatusSucceed(query.findNearestPoly(to.v, extent.v, &filter, &endPolygon, end.v)));

    CrowdBypassSearch search;
    search.Initialize(kMaxNodes);
    const HeldBody noBody;
    std::array<dtPolyRef, kMaxNodes> route{};
    int32 polygonCount = 0;
    const BypassRouteSearch whole =
        search.FindRoute(mesh, filter, startPolygon, start, endPolygon, end, noBody, kMaxNodes, route, polygonCount);
    ASSERT_EQ(whole.Status, BypassRouteStatus::Found);
    ASSERT_GE(polygonCount, 3) << "the route crosses the tiles of the plane";

    for (int32 limit = 0; limit < polygonCount; ++limit)
    {
        int32 cutCount = 0;
        const BypassRouteSearch cut =
            search.FindRoute(mesh, filter, startPolygon, start, endPolygon, end, noBody, limit, route, cutCount);
        EXPECT_EQ(cut.Status, BypassRouteStatus::OutOfNodes) << "limit " << limit;
        EXPECT_EQ(cut.Nodes, limit);
        EXPECT_EQ(cutCount, 0);
    }
}

TEST_F(DetourNavMapBuiltTest, RemovedTileLeavesItsNeighboursPathable)
{
    ASSERT_TRUE(m_NavMap.RemoveTile({0, 1, 1}));

    PathHandle outPath;
    PathRequest request;
    request.AgentRadius = 0.6f;
    request.AgentHeight = 2.0f;
    // Tile (0, 0) to tile (1, 0): both still present.
    request.Start.X = -8.0f;
    request.Start.Z = -8.0f;
    request.End.X = 8.0f;
    request.End.Z = -8.0f;
    EXPECT_EQ(m_NavMap.FindPath(request, m_PathBuffer, outPath), PathStatus::Complete);

    // A destination inside the removed tile has no polygon to land on.
    request.End.X = 8.0f;
    request.End.Z = 8.0f;
    EXPECT_EQ(m_NavMap.FindPath(request, m_PathBuffer, outPath), PathStatus::Failed);
}

TEST_F(DetourNavMapBuiltTest, FindPathSameStartAndEndProducesPath)
{
    PathHandle outPath;
    PathRequest request;
    request.Start.X = 0.0f; request.Start.Y = 0.0f; request.Start.Z = 0.0f;
    request.End.X = 0.0f; request.End.Y = 0.0f; request.End.Z = 0.0f;
    request.AgentRadius = 0.6f;
    request.AgentHeight = 2.0f;

    PathStatus status = m_NavMap.FindPath(request, m_PathBuffer, outPath);
    EXPECT_NE(status, PathStatus::Failed);
}

TEST_F(DetourNavMapBuiltTest, FindPathToUnreachablePointFails)
{
    PathHandle outPath;
    PathRequest request;
    // Point far outside the navmesh bounds
    request.Start.X = 0.0f; request.Start.Y = 0.0f; request.Start.Z = 0.0f;
    request.End.X = 500.0f; request.End.Y = 0.0f; request.End.Z = 500.0f;
    request.AgentRadius = 0.6f;
    request.AgentHeight = 2.0f;

    PathStatus status = m_NavMap.FindPath(request, m_PathBuffer, outPath);
    // Should fail or return partial — the end point is off the mesh
    EXPECT_NE(status, PathStatus::Complete);
}

// ===========================================================================
// Point query tests
// ===========================================================================

TEST_F(DetourNavMapBuiltTest, IsPointNavigableOnMeshReturnsTrue)
{
    // Center of the plane should be navigable
    EXPECT_TRUE(m_NavMap.IsPointNavigable({0.0f, 0.0f, 0.0f}, 0.5f));
}

TEST_F(DetourNavMapBuiltTest, IsPointNavigableOffMeshReturnsFalse)
{
    // Way outside the mesh
    EXPECT_FALSE(m_NavMap.IsPointNavigable({100.0f, 0.0f, 100.0f}, 0.5f));
}

TEST_F(DetourNavMapBuiltTest, GetClosestNavigablePointOnMesh)
{
    Mathematics::WorldPosition out;
    bool found = m_NavMap.GetClosestNavigablePoint({3.0f, 0.0f, 3.0f}, 5.0f, out);
    EXPECT_TRUE(found);
    // Should snap to a point on the navmesh near the query
    EXPECT_NEAR(out.X, 3.0f, 1.5f);
    EXPECT_NEAR(out.Z, 3.0f, 1.5f);
}

TEST_F(DetourNavMapBuiltTest, GetClosestNavigablePointFarOffMesh)
{
    Mathematics::WorldPosition out;
    // Query point very far away with small search radius
    bool found = m_NavMap.GetClosestNavigablePoint({500.0f, 0.0f, 500.0f}, 1.0f, out);
    EXPECT_FALSE(found);
}

// ===========================================================================
// Raycast tests
// ===========================================================================

TEST_F(DetourNavMapBuiltTest, RaycastOnOpenPlaneReturnsNoHit)
{
    Mathematics::WorldPosition hitPoint;
    // Ray across the open plane — no obstacle, should reach end
    bool hit = m_NavMap.Raycast({-3.0f, 0.0f, 0.0f}, {3.0f, 0.0f, 0.0f}, hitPoint);
    EXPECT_FALSE(hit) << "Open plane raycast should not hit anything";
}

TEST_F(DetourNavMapBuiltTest, RaycastToEdgeOfMeshHits)
{
    Mathematics::WorldPosition hitPoint;
    // Ray from center to well beyond the mesh boundary
    bool hit = m_NavMap.Raycast({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 50.0f}, hitPoint);
    // Should hit the mesh boundary (ray leaves navigable area)
    EXPECT_TRUE(hit);
    // Hit point Z should be near the mesh edge (~9.4 after agent radius erosion)
    EXPECT_GT(hitPoint.Z, 5.0f);
    EXPECT_LT(hitPoint.Z, 11.0f);
}

// ===========================================================================
// CrowdManager tests
// ===========================================================================

TEST_F(DetourNavMapBuiltTest, CrowdManagerInitializesWithBuiltNavMesh)
{
    CrowdManager crowd;
    EXPECT_TRUE(crowd.Initialize(m_NavMap, 32));
    EXPECT_TRUE(crowd.IsInitialized());
    crowd.Shutdown();
    EXPECT_FALSE(crowd.IsInitialized());
}

TEST_F(DetourNavMapBuiltTest, CrowdManagerFailsWithUnbuiltNavMesh)
{
    DetourNavMap unbuilt;
    CrowdManager crowd;
    EXPECT_FALSE(crowd.Initialize(unbuilt, 32));
    EXPECT_FALSE(crowd.IsInitialized());
}

TEST_F(DetourNavMapBuiltTest, CrowdAgentAddRemoveLifecycle)
{
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(m_NavMap, 32));

    CrowdAgentParams params;
    params.Radius = 0.5f;
    params.Height = 2.0f;
    params.MaxSpeed = 3.5f;
    params.MaxAcceleration = 8.0f;

    CrowdAgentHandle agent = crowd.AddAgent({0.0f, 0.0f, 0.0f}, params);
    EXPECT_NE(agent, kInvalidCrowdAgent);
    EXPECT_TRUE(crowd.IsAgentActive(agent));

    crowd.RemoveAgent(agent);
    EXPECT_FALSE(crowd.IsAgentActive(agent));

    crowd.Shutdown();
}

TEST_F(DetourNavMapBuiltTest, CrowdAgentMovesTowardTarget)
{
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(m_NavMap, 32));

    CrowdAgentParams params;
    params.Radius = 0.5f;
    params.Height = 2.0f;
    params.MaxSpeed = 5.0f;
    params.MaxAcceleration = 10.0f;

    CrowdAgentHandle agent = crowd.AddAgent({-3.0f, 0.0f, 0.0f}, params);
    ASSERT_NE(agent, kInvalidCrowdAgent);

    Mathematics::WorldPosition init;
    init = crowd.GetAgentPosition(agent);

    crowd.SetAgentTarget(agent, {5.0f, 0.0f, 0.0f});

    // 3 seconds at 60fps
    for (int i = 0; i < 180; ++i)
        crowd.Update(1.0f / 60.0f);

    Mathematics::WorldPosition pos;
    pos = crowd.GetAgentPosition(agent);
    EXPECT_TRUE(crowd.IsAgentActive(agent));

    // Agent should have moved significantly toward target at X=5
    EXPECT_GT(pos.X, 3.0f)
        << "Agent should have reached near target. Start=" << init.X << " End=" << pos.X;

    crowd.Shutdown();
}

TEST_F(DetourNavMapBuiltTest, CrowdManagerSetAgentParamsUpdatesAgent)
{
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(m_NavMap, 32));

    CrowdAgentParams params;
    params.Radius = 0.5f;
    params.Height = 2.0f;
    params.MaxSpeed = 3.5f;
    params.MaxAcceleration = 8.0f;

    CrowdAgentHandle agent = crowd.AddAgent({0.0f, 0.0f, 0.0f}, params);
    ASSERT_NE(agent, kInvalidCrowdAgent);

    CrowdAgentParams newParams = params;
    newParams.Radius = 1.0f;
    newParams.MaxSpeed = 5.0f;
    newParams.AvoidanceQuality = ObstacleAvoidanceQuality::Low;

    crowd.SetAgentParams(agent, newParams);
    EXPECT_TRUE(crowd.IsAgentActive(agent));
    const CrowdAgentParams held = crowd.GetAgentParams(agent);
    EXPECT_EQ(held.Radius, 1.0f);
    EXPECT_EQ(held.MaxSpeed, 5.0f);
    EXPECT_EQ(held.AvoidanceQuality, ObstacleAvoidanceQuality::Low);
    EXPECT_EQ(held.CollisionQueryRange, 12.0f) << "0 resolves to 12 radii";

    // Verify agent still functions after param update
    crowd.SetAgentTarget(agent, {3.0f, 0.0f, 0.0f});
    for (int i = 0; i < 60; ++i)
        crowd.Update(1.0f / 60.0f);

    Mathematics::WorldPosition pos;
    pos = crowd.GetAgentPosition(agent);
    EXPECT_GT(pos.X, 0.5f) << "Agent should move after SetAgentParams";

    crowd.Shutdown();
}

TEST_F(DetourNavMapBuiltTest, CrowdManagerDoubleInitialize)
{
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(m_NavMap, 32));

    CrowdAgentParams params;
    params.Radius = 0.5f; params.Height = 2.0f;
    params.MaxSpeed = 5.0f; params.MaxAcceleration = 10.0f;

    CrowdAgentHandle firstAgent = crowd.AddAgent({0.0f, 0.0f, 0.0f}, params);
    EXPECT_NE(firstAgent, kInvalidCrowdAgent);

    // Re-initialize (should not leak, should reset)
    ASSERT_TRUE(crowd.Initialize(m_NavMap, 16));
    EXPECT_TRUE(crowd.IsInitialized());

    // Old agent should be gone
    EXPECT_FALSE(crowd.IsAgentActive(firstAgent));

    // New agent on re-initialized crowd should work
    CrowdAgentHandle newAgent = crowd.AddAgent({-2.0f, 0.0f, 0.0f}, params);
    ASSERT_NE(newAgent, kInvalidCrowdAgent);

    crowd.SetAgentTarget(newAgent, {4.0f, 0.0f, 0.0f});
    for (int i = 0; i < 120; ++i)
        crowd.Update(1.0f / 60.0f);

    Mathematics::WorldPosition pos;
    pos = crowd.GetAgentPosition(newAgent);
    EXPECT_GT(pos.X, 0.0f) << "Agent should move after double-init";

    crowd.Shutdown();
}

TEST_F(DetourNavMapBuiltTest, CrowdAgentVelocityAndTargetReadback)
{
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(m_NavMap, 32));

    CrowdAgentParams params;
    params.Radius = 0.5f; params.Height = 2.0f;
    params.MaxSpeed = 5.0f; params.MaxAcceleration = 10.0f;

    CrowdAgentHandle agent = crowd.AddAgent({-3.0f, 0.0f, 0.0f}, params);
    ASSERT_NE(agent, kInvalidCrowdAgent);

    crowd.SetAgentTarget(agent, {5.0f, 0.0f, 0.0f});

    // Read back target
    Mathematics::WorldPosition tgt;
    tgt = crowd.GetAgentTarget(agent);
    EXPECT_NEAR(tgt.X, 5.0f, 1.0f);

    // Simulate
    for (int i = 0; i < 60; ++i)
        crowd.Update(1.0f / 60.0f);

    // Check velocity is non-zero and in +X direction
    const Mathematics::Vector3 velocity = crowd.GetAgentVelocity(agent);
    EXPECT_GT(velocity.Length(), 0.1f) << "Agent should have non-zero velocity";
    EXPECT_GT(velocity.x, 0.0f) << "Velocity should be in +X direction";

    crowd.Shutdown();
}

TEST_F(DetourNavMapBuiltTest, GetClosestNavigablePointRejectsAABBCorner)
{
    Mathematics::WorldPosition out;

    // Query point far off navmesh corner -- XZ distance to nearest poly > searchRadius
    // even though each axis individually is within the AABB extent
    bool foundTight = m_NavMap.GetClosestNavigablePoint({14.0f, 0.0f, 14.0f}, 5.0f, out);
    EXPECT_FALSE(foundTight) << "Sphere check should reject AABB corner result";

    // Larger radius should succeed
    bool foundLarge = m_NavMap.GetClosestNavigablePoint({14.0f, 0.0f, 14.0f}, 10.0f, out);
    EXPECT_TRUE(foundLarge);
    EXPECT_GT(out.X, 7.0f);
    EXPECT_GT(out.Z, 7.0f);
}

TEST_F(DetourNavMapBuiltTest, CrowdManagerCountsHeldOffTimeAtAvoidanceStandOff)
{
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(m_NavMap, 16));

    CrowdAgentParams arrivedParams;
    arrivedParams.Radius = 0.5f;
    arrivedParams.Height = 2.0f;
    arrivedParams.MaxSpeed = 3.5f;
    arrivedParams.MaxAcceleration = 8.0f;
    const CrowdAgentHandle arrived = crowd.AddAgent({4.0f, 0.0f, 0.0f}, arrivedParams);
    ASSERT_NE(arrived, kInvalidCrowdAgent);
    crowd.SetAgentTarget(arrived, {4.0f, 0.0f, 0.0f});
    crowd.Update(1.0f / 60.0f);
    crowd.MarkAgentArrived(arrived);

    // High separation weight holds the second agent at rest more than 0.5 m past contact.
    CrowdAgentParams heldParams = arrivedParams;
    heldParams.SeparationWeight = 4.0f;
    const CrowdAgentHandle held = crowd.AddAgent({-2.0f, 0.0f, 0.0f}, heldParams);
    ASSERT_NE(held, kInvalidCrowdAgent);
    crowd.SetAgentTarget(held, {4.0f, 0.0f, 0.0f});

    // A stationary agent (MaxSpeed 0) beside the arrived one, off the second agent's line, is not held off by avoidance.
    CrowdAgentParams frozenParams = arrivedParams;
    frozenParams.MaxSpeed = 0.0f;
    const CrowdAgentHandle frozen = crowd.AddAgent({4.0f, 0.0f, 2.0f}, frozenParams);
    ASSERT_NE(frozen, kInvalidCrowdAgent);
    crowd.SetAgentTarget(frozen, {4.0f, 0.0f, 0.0f});

    float32 peakHeldOffSeconds = 0.0f;
    float32 peakFrozenHeldOffSeconds = 0.0f;
    for (int32 step = 0; step < 600; ++step)
    {
        crowd.Update(1.0f / 60.0f);
        peakHeldOffSeconds = std::max(peakHeldOffSeconds, crowd.GetAgentHeldOffSeconds(held));
        peakFrozenHeldOffSeconds = std::max(peakFrozenHeldOffSeconds, crowd.GetAgentHeldOffSeconds(frozen));
    }

    EXPECT_EQ(peakFrozenHeldOffSeconds, 0.0f);
    EXPECT_GE(peakHeldOffSeconds, 0.25f)
        << "second agent stood "
        << (crowd.GetAgentPosition(arrived) - crowd.GetAgentPosition(held)).Length()
        << " m from the arrived agent without accruing held-off time";

    crowd.Shutdown();
}

// A separation push of weight 10 holds the agent about 4.8 m from an arrived agent whose body covers the agent's goal:
// farther than the slow-down radius past touch, so that body does not hold it off its goal.
TEST_F(DetourNavMapBuiltTest, CrowdManagerCountsNoHeldOffTimeFarFromABodyOnTheGoal)
{
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(m_NavMap, 16));

    CrowdAgentParams params;
    params.Radius = 0.5f;
    params.Height = 2.0f;
    params.MaxSpeed = 3.5f;
    params.MaxAcceleration = 8.0f;
    const CrowdAgentHandle arrived = crowd.AddAgent({4.0f, 0.0f, 0.0f}, params);
    ASSERT_NE(arrived, kInvalidCrowdAgent);
    crowd.SetAgentTarget(arrived, {4.0f, 0.0f, 0.0f});
    crowd.Update(1.0f / 60.0f);
    crowd.MarkAgentArrived(arrived);

    CrowdAgentParams heldParams = params;
    heldParams.SeparationWeight = 10.0f;
    const CrowdAgentHandle held = crowd.AddAgent({-4.0f, 0.0f, 0.0f}, heldParams);
    ASSERT_NE(held, kInvalidCrowdAgent);
    crowd.SetAgentTarget(held, {4.0f, 0.0f, 0.3f});

    float32 peakHeldOffSeconds = 0.0f;
    float32 peakStalledSeconds = 0.0f;
    for (int32 step = 0; step < 600; ++step)
    {
        crowd.Update(1.0f / 60.0f);
        peakHeldOffSeconds = std::max(peakHeldOffSeconds, crowd.GetAgentHeldOffSeconds(held));
        peakStalledSeconds = std::max(peakStalledSeconds, crowd.GetAgentStalledSeconds(held));
    }

    const float32 standOff = (crowd.GetAgentPosition(arrived) - crowd.GetAgentPosition(held)).Length();
    EXPECT_GT(standOff, 2.25f) << "the separation push did not hold the agent off";
    EXPECT_GE(peakStalledSeconds, 0.25f) << "the agent did not stand " << standOff << " m from the arrived agent";
    EXPECT_EQ(peakHeldOffSeconds, 0.0f) << "the agent stood " << standOff << " m from the arrived agent";

    crowd.Shutdown();
}

// An agent that cannot move (MaxSpeed 0) counts stalled time for each step, and an arrival ends it. A walker on open
// ground counts stalled time only while it speeds up, and steers by corners whose last is its target.
TEST_F(DetourNavMapBuiltTest, CrowdManagerCountsStalledTimeAndGivesTheCornersAnAgentSteersBy)
{
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(m_NavMap, 16));
    CrowdAgentParams params;
    params.Radius = 0.5f;
    const CrowdAgentHandle walker = crowd.AddAgent({-2.0f, 0.0f, 0.0f}, params);
    CrowdAgentParams frozenParams = params;
    frozenParams.MaxSpeed = 0.0f;
    const CrowdAgentHandle frozen = crowd.AddAgent({0.0f, 0.0f, 4.0f}, frozenParams);
    ASSERT_NE(walker, kInvalidCrowdAgent);
    ASSERT_NE(frozen, kInvalidCrowdAgent);
    const Mathematics::WorldPosition target{4.0, 0.0, 0.0};
    crowd.SetAgentTarget(walker, target);
    crowd.SetAgentTarget(frozen, {4.0, 0.0, 4.0});

    constexpr int32 kSteps = 60;
    float32 peakWalkerStalledSeconds = 0.0f;
    std::array<Mathematics::WorldPosition, 4> corners;
    uint32 cornerCount = 0;
    for (int32 step = 0; step < kSteps; ++step)
    {
        crowd.Update(1.0f / 60.0f);
        peakWalkerStalledSeconds = std::max(peakWalkerStalledSeconds, crowd.GetAgentStalledSeconds(walker));
        if (step == 0)
            cornerCount = crowd.GetAgentCorners(walker, corners);
    }

    EXPECT_NEAR(crowd.GetAgentStalledSeconds(frozen), static_cast<float32>(kSteps) / 60.0f, 1.0e-3f);
    EXPECT_LT(peakWalkerStalledSeconds, 0.25f);
    ASSERT_GE(cornerCount, 1u);
    EXPECT_LT((corners[cornerCount - 1] - target).Length(), 0.05f) << "the last corner is not the walker's target";
    crowd.MarkAgentArrived(frozen);
    EXPECT_EQ(crowd.GetAgentStalledSeconds(frozen), 0.0f);
    EXPECT_EQ(crowd.GetAgentCorners(kInvalidCrowdAgent, corners), 0u);

    crowd.Shutdown();
}

// A walker detouring around a wall end past an arrived neighbor reduces its remaining corner-path
// distance on every step while its straight-line distance to the goal grows, so it accrues no
// held-off time while rounding the wall.
TEST(DetourNavMapTests, CrowdManagerDoesNotCountHeldOffTimeWhileDetouringAroundAWall)
{
    DetourTestHelpers::PlaneGeometry geometry = DetourTestHelpers::BuildPlane();
    // Keep the wall off the z = 0 tile seam so tiles link cleanly around the wall end.
    DetourTestHelpers::AppendBox(geometry, {-6.0f, 0.0f, 1.9f}, {2.0f, 3.0f, 2.1f});
    const NavMeshSettings settings = DetourTestHelpers::MakeDetourSettings();
    DetourNavMap navMap;
    ASSERT_TRUE(DetourTestHelpers::BuildAllTiles(navMap, settings, geometry));

    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(navMap, 16));

    const Mathematics::WorldPosition goal{0.0, 0.0, 0.5};
    CrowdAgentParams params;
    params.Radius = 0.6f;
    params.Height = 2.0f;
    params.MaxSpeed = 2.5f;
    params.MaxAcceleration = 8.0f;
    params.SeparationWeight = 0.5f;

    // An arrived neighbor stands beside the detour lane north of the wall; the detouring agent
    // passes within touch of it while heading east toward the wall end.
    const CrowdAgentHandle arrived = crowd.AddAgent({1.3f, 0.0f, 4.35f}, params);
    ASSERT_NE(arrived, kInvalidCrowdAgent);
    crowd.SetAgentTarget(arrived, goal);
    crowd.Update(1.0f / 60.0f);
    crowd.MarkAgentArrived(arrived);

    const CrowdAgentHandle detouring = crowd.AddAgent({-0.5f, 0.0f, 3.0f}, params);
    ASSERT_NE(detouring, kInvalidCrowdAgent);
    crowd.SetAgentTarget(detouring, goal);

    float32 peakHeldOffOnNorthSide = 0.0f;
    for (int32 step = 0; step < 600; ++step)
    {
        crowd.Update(1.0f / 60.0f);
        const Mathematics::WorldPosition position = crowd.GetAgentPosition(detouring);
        if (position.Z > 2.0)
            peakHeldOffOnNorthSide = std::max(peakHeldOffOnNorthSide, crowd.GetAgentHeldOffSeconds(detouring));
    }

    const Mathematics::WorldPosition endPosition = crowd.GetAgentPosition(detouring);
    EXPECT_LT(endPosition.Z, 2.0) << "agent did not round the wall onto the goal side: ("
                                  << endPosition.X << ", " << endPosition.Z << ")";
    EXPECT_LT((endPosition - goal).Length(), 1.0f) << "agent did not reach the goal: ("
                                                   << endPosition.X << ", " << endPosition.Z << ")";
    EXPECT_EQ(peakHeldOffOnNorthSide, 0.0f)
        << "agent accrued " << peakHeldOffOnNorthSide << " s of held-off time while detouring north of the wall";

    crowd.Shutdown();
}

namespace DetourTestHelpers
{
namespace
{

// One tile of a strip, `tileSize` meters square at (tileX * tileSize, 0), in chart coordinates: level
// ground and a staggered lattice of posts 0.3 m wide, 1.1 m apart. Each tile reads only its own posts
// and those within `border` meters of it.
PlaneGeometry PostLatticeTile(int32 tileX, float32 tileSize, float32 border)
{
    constexpr float32 kPostSpacing = 1.1f;
    constexpr float32 kPostHalf = 0.15f;
    const float32 minX = static_cast<float32>(tileX) * tileSize - border;
    const float32 maxX = minX + tileSize + 2.0f * border;
    PlaneGeometry tile;
    tile.VertexCount = 4;
    tile.TriangleCount = 2;
    tile.Vertices = {minX, 1.0f, -border, maxX, 1.0f, -border, maxX, 1.0f, tileSize + border, minX, 1.0f, tileSize + border};
    tile.Indices = {0, 2, 1, 0, 3, 2};
    int32 row = 0;
    for (float32 z = 1.0f; z < tileSize - 1.0f; z += kPostSpacing, ++row)
    {
        const float32 start = 2.0f + static_cast<float32>(row % 2) * 0.5f * kPostSpacing;
        const float32 first = start + std::max(0.0f, std::ceil((minX - start) / kPostSpacing)) * kPostSpacing;
        for (float32 x = first; x < maxX; x += kPostSpacing)
            AppendBox(tile, {x - kPostHalf, 1.0f, z - kPostHalf}, {x + kPostHalf, 2.0f, z + kPostHalf});
    }
    return tile;
}

} // anonymous namespace
} // namespace DetourTestHelpers

// A route along a strip of 24 tiles through a lattice of posts crosses more than 256 polygons. The
// path reaches its goal and reads Complete; it is not cut after its first 256 polygons.
TEST(DetourNavMapTests, APathThroughHundredsOfPolygonsReachesItsGoal)
{
    NavMeshSettings settings = DetourTestHelpers::MakeDetourSettings();
    settings.CellSize = 0.2f;
    settings.AgentRadius = 0.2f;
    settings.StepHeight = 0.4f;
    constexpr int32 kTiles = 24;
    const float32 tileSize = DetourNavMap::GetTileSize(settings);
    NavMeshChart chart;
    chart.Origin = Mathematics::WorldPosition{0.0, -1.0, 0.0};
    chart.Span = tileSize * static_cast<float32>(kTiles);
    DetourNavMap navMap;
    ASSERT_TRUE(navMap.Initialize(settings, chart));
    for (int32 tileX = 0; tileX < kTiles; ++tileX)
    {
        const DetourTestHelpers::PlaneGeometry geometry = DetourTestHelpers::PostLatticeTile(tileX, tileSize, 2.0f);
        NavMeshTileData tile;
        std::string error;
        ASSERT_TRUE(
            DetourNavMap::BuildTile(settings, {chart.Id, tileX, 0}, DetourTestHelpers::MakePlaneInput(geometry), tile, error))
            << error;
        ASSERT_TRUE(navMap.AddTile(tile));
    }

    PathRequest request;
    request.Start = Mathematics::WorldPosition{0.8, 0.0, 0.5 * tileSize};
    request.End = Mathematics::WorldPosition{chart.Span - 0.8, 0.0, 0.5 * tileSize};
    request.AgentRadius = settings.AgentRadius;
    request.AgentHeight = settings.AgentHeight;

    // The scene holds the case: a search into 256 polygons runs out of room before the goal.
    auto* query = static_cast<dtNavMeshQuery*>(navMap.GetDetourNavMeshQuery());
    const dtQueryFilter filter;
    const Mathematics::Vector3 start = chart.ToChart(request.Start);
    const Mathematics::Vector3 end = chart.ToChart(request.End);
    const Mathematics::Vector3 extent{1.0f, 2.0f, 1.0f};
    dtPolyRef startRef = 0;
    dtPolyRef endRef = 0;
    Mathematics::Vector3 nearestStart;
    Mathematics::Vector3 nearestEnd;
    ASSERT_TRUE(dtStatusSucceed(query->findNearestPoly(start.v, extent.v, &filter, &startRef, nearestStart.v)));
    ASSERT_TRUE(dtStatusSucceed(query->findNearestPoly(end.v, extent.v, &filter, &endRef, nearestEnd.v)));
    constexpr std::size_t kPolygonsOfOneBuffer = 256;
    std::array<dtPolyRef, kPolygonsOfOneBuffer> firstPolygons{};
    int32 firstCount = 0;
    const dtStatus capped = query->findPath(startRef, endRef, nearestStart.v, nearestEnd.v, &filter, firstPolygons.data(),
                                            &firstCount, static_cast<int32>(firstPolygons.size()));
    ASSERT_TRUE(dtStatusDetail(capped, DT_BUFFER_TOO_SMALL)) << "the route fits in 256 polygons: the scene tests nothing";

    PathBuffer pathBuffer;
    PathHandle path;
    ASSERT_EQ(navMap.FindPath(request, pathBuffer, path), PathStatus::Complete);
    const Mathematics::WorldPosition last = pathBuffer.GetPoint(path, pathBuffer.GetPointCount(path) - 1);
    EXPECT_LE(std::hypot(last.X - request.End.X, last.Z - request.End.Z), settings.CellSize)
        << "the path ends at (" << last.X << ", " << last.Z << "), short of its goal";
}

// CopyTiles gives every held tile once, ordered by chart, then row (Z), then column (X), whatever
// the order the tiles were added in.
TEST(DetourNavMapTests, CopyTilesGivesEachTileInChartRowAndColumnOrder)
{
    const NavMeshSettings settings = DetourTestHelpers::MakeDetourSettings();
    DetourNavMap navMap;
    ASSERT_TRUE(navMap.Initialize(settings, DetourTestHelpers::MakePlaneChart(settings)));
    const std::array<NavTileKey, 5> added{{{0, 1, 1}, {1, 0, 0}, {0, 0, 1}, {0, 1, 0}, {0, 0, 0}}};
    for (const NavTileKey& key : added)
    {
        NavMeshTileData tile;
        tile.Key = key;
        tile.ContentHash = static_cast<uint64>(key.Chart * 100 + key.Z * 10 + key.X);
        ASSERT_TRUE(navMap.AddTile(tile));
    }

    std::vector<NavMeshTileData> tiles;
    navMap.CopyTiles(tiles);
    const std::array<NavTileKey, 5> expected{{{0, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 1, 1}, {1, 0, 0}}};
    ASSERT_EQ(tiles.size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index)
    {
        EXPECT_EQ(tiles[index].Key, expected[index]) << "tile " << index;
        EXPECT_EQ(tiles[index].ContentHash,
                  static_cast<uint64>(expected[index].Chart * 100 + expected[index].Z * 10 + expected[index].X));
    }
}

// Carves whose heights exceed the heightfield's span range are clamped before Recast's int cast;
// carves entirely outside the span range or with non-finite bounds leave the ground uncut.
TEST(DetourNavMapTests, BuildTileClampsOutOfRangeCarveHeights)
{
    const NavMeshSettings settings = DetourTestHelpers::MakeDetourSettings();
    const NavMeshChart chart = DetourTestHelpers::MakePlaneChart(settings);
    const DetourTestHelpers::PlaneGeometry plane = DetourTestHelpers::InChart(DetourTestHelpers::BuildPlane(), chart);
    DetourNavMap navMap;
    ASSERT_TRUE(navMap.Initialize(settings, chart));

    const auto makeSquare = [&](float32 worldX, float32 worldZ, float32 halfSize) {
        std::array<float32, 12> corners{};
        const std::array<std::pair<float32, float32>, 4> offsets{{
            {-halfSize, -halfSize}, {halfSize, -halfSize}, {halfSize, halfSize}, {-halfSize, halfSize},
        }};
        for (std::size_t i = 0; i < offsets.size(); ++i)
        {
            const Mathematics::Vector3 p =
                chart.ToChart({worldX + offsets[i].first, 0.0, worldZ + offsets[i].second});
            corners[i * 3 + 0] = p.x;
            corners[i * 3 + 1] = p.y;
            corners[i * 3 + 2] = p.z;
        }
        return corners;
    };

    const auto highMaxSquare = makeSquare(-4.0f, -4.0f, 1.5f);
    const auto bothExtremeSquare = makeSquare(4.0f, -4.0f, 1.5f);
    const auto belowGroundSquare = makeSquare(-4.0f, 4.0f, 1.5f);
    const auto aboveSpanSquare = makeSquare(4.0f, 4.0f, 1.5f);
    const auto nonFiniteSquare = makeSquare(0.0f, 0.0f, 1.5f);

    const std::array<DetourNavMap::CarvePrism, 5> carves{{
        {highMaxSquare.data(), 4u, 0.5f, 1.0e9f},
        {bothExtremeSquare.data(), 4u, -1.0e9f, 1.0e9f},
        {belowGroundSquare.data(), 4u, -1.0e9f, -10.0f},
        {aboveSpanSquare.data(), 4u, 1.0e8f, 1.0e9f},
        {nonFiniteSquare.data(), 4u, std::numeric_limits<float32>::quiet_NaN(), 10.0f},
    }};

    DetourNavMap::InputGeometry input = DetourTestHelpers::MakePlaneInput(plane);
    input.Carves = carves.data();
    input.CarveCount = static_cast<uint32>(carves.size());

    for (int32 tz = 0; tz < 2; ++tz)
    {
        for (int32 tx = 0; tx < 2; ++tx)
        {
            NavMeshTileData tile;
            std::string error;
            ASSERT_TRUE(DetourNavMap::BuildTile(settings, {chart.Id, tx, tz}, input, tile, error)) << error;
            ASSERT_TRUE(navMap.AddTile(tile));
        }
    }

    EXPECT_FALSE(navMap.IsPointNavigable({-4.0, 0.0, -4.0}, 0.5f));
    EXPECT_FALSE(navMap.IsPointNavigable({4.0, 0.0, -4.0}, 0.5f));
    EXPECT_TRUE(navMap.IsPointNavigable({-4.0, 0.0, 4.0}, 0.5f));
    EXPECT_TRUE(navMap.IsPointNavigable({4.0, 0.0, 4.0}, 0.5f));
    EXPECT_TRUE(navMap.IsPointNavigable({0.0, 0.0, 0.0}, 0.5f));
}
