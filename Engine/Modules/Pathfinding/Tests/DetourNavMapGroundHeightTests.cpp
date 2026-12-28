#include <gtest/gtest.h>
#include "GroundDetail/NavStepHeights.h"
#include "Memory/AllocationCountScope.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "Pathfinding/PathBuffer.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <DetourCommon.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

TEST(NavStepHeightsTest, TheHighestStepInTheClippedSquareIncludesBothEnds)
{
    NavStepHeights steps;
    for (const int32 reach : {1, 3, 12})
    {
        steps.BeginPatch(9, 6, reach);
        steps.Mark(2, 1, 0.75f);
        steps.Mark(2, 1, 0.25f);
        steps.Mark(7, 4, 0.5f);
        for (int32 z = 0; z < 6; ++z)
        {
            for (int32 x = 0; x < 9; ++x)
            {
                const bool high = std::abs(x - 2) <= reach && std::abs(z - 1) <= reach;
                const bool low = std::abs(x - 7) <= reach && std::abs(z - 4) <= reach;
                EXPECT_EQ(steps.Reaches(x, z, 0.75f), high);
                EXPECT_EQ(steps.Reaches(x, z, 0.5f), high || low);
                EXPECT_FALSE(steps.Reaches(x, z, 0.76f));
            }
        }
    }
}

TEST(NavStepHeightsTest, AFlatPatchNeedsNoGridAndASteppedPatchReusesItsStorage)
{
    NavStepHeights steps;
    steps.BeginPatch(6, 4, 1);
    steps.Mark(3, 2, 0.5f);

    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    steps.BeginPatch(32, 16, 3);
    const bool stale = steps.Reaches(3, 2, 0.5f);
    steps.BeginPatch(6, 4, 1);
    steps.Mark(0, 0, 0.25f);
    const bool reused = steps.Reaches(1, 1, 0.25f);
    const bool retained = steps.Reaches(3, 2, 0.5f);
    EXPECT_EQ(scope.Count(), 0u);
    EXPECT_FALSE(stale);
    EXPECT_TRUE(reused);
    EXPECT_FALSE(retained);
}

namespace
{

// Meters. Every scene lies inside [0, kSceneSide] on X and Z, in the chart's own frame.
constexpr float32 kSceneSide = 28.0f;
// Meters. A probe reads the mesh within this distance of the ground, less than the room under the bridge.
constexpr float32 kProbeReach = 0.9f;
// Meters. A mesh point this near a probe on X and Z is the mesh under the probe.
constexpr float32 kUnderProbe = 0.002f;
constexpr float32 kSlopeRise = 0.36397023f; // tan(20 degrees)
constexpr float32 kStepRise = 0.2f;
constexpr float32 kStepRun = 0.5f;
constexpr int32 kStepCount = 10;
constexpr float32 kStairStart = 10.2f;
constexpr float32 kStairMinZ = 9.0f;
constexpr float32 kStairMaxZ = 17.0f;
constexpr float32 kDeckTop = 3.0f;
// Meters. The bridge deck's lowest X and Z; the deck is 16 m by 6 m.
constexpr float32 kDeckMinX = 6.0f;
constexpr float32 kDeckMinZ = 11.0f;
// The detail triangles that the bake gives one polygon at most. A height read tests no more than these.
constexpr uint32 kMostDetailTriangles = 128;

// The triangles of a test scene in the chart's frame: the input of DetourNavMap::BuildTile.
struct Scene
{
    std::vector<float32> Vertices;
    std::vector<uint32> Indices;

    DetourNavMap::InputGeometry Input() const
    {
        DetourNavMap::InputGeometry input;
        input.Vertices = Vertices.data();
        input.VertexCount = static_cast<uint32>(Vertices.size() / 3);
        input.Indices = Indices.data();
        input.TriangleCount = static_cast<uint32>(Indices.size() / 3);
        return input;
    }

    Mathematics::Vector3 Vertex(uint32 index) const
    {
        return {Vertices[index * 3], Vertices[index * 3 + 1], Vertices[index * 3 + 2]};
    }
};

// Appends the quad a, b, c, d: b is beside a, and c and d are across from a and b. The quad faces up when b is
// toward +X and c toward +Z, and down when c is toward -Z.
void AppendQuad(Scene& scene, const Mathematics::Vector3& a, const Mathematics::Vector3& b,
                const Mathematics::Vector3& c, const Mathematics::Vector3& d)
{
    const uint32 base = static_cast<uint32>(scene.Vertices.size() / 3);
    for (const Mathematics::Vector3& corner : {a, b, c, d})
        scene.Vertices.insert(scene.Vertices.end(), corner.v, corner.v + 3);
    scene.Indices.insert(scene.Indices.end(), {base, base + 2, base + 1, base + 1, base + 2, base + 3});
}

void AppendLevel(Scene& scene, float32 minX, float32 maxX, float32 minZ, float32 maxZ, float32 height)
{
    AppendQuad(scene, {minX, height, minZ}, {maxX, height, minZ}, {minX, height, maxZ}, {maxX, height, maxZ});
}

// A slab: its top at `top` and its underside at `bottom`. The underside sets the lowest height of the scene.
void AppendSlab(Scene& scene, float32 minX, float32 maxX, float32 minZ, float32 maxZ, float32 bottom, float32 top)
{
    AppendLevel(scene, minX, maxX, minZ, maxZ, top);
    AppendQuad(scene, {minX, bottom, maxZ}, {maxX, bottom, maxZ}, {minX, bottom, minZ}, {maxX, bottom, minZ});
}

// The cell height of a surface with this cell size: 0.4 of the cell size, at most 0.2 m.
float32 CellHeightOf(float32 cellSize)
{
    return std::min(0.2f, 0.4f * cellSize);
}

// A flat slab whose top is at height 0, `fraction` of a cell height above a line of the bake's height grid. The
// grid starts at the lowest height of the scene, which is the slab's underside.
Scene FlatSlab(float32 cellSize, float32 fraction)
{
    Scene scene;
    AppendSlab(scene, 2.0f, 26.0f, 2.0f, 26.0f, -(5.0f + fraction) * CellHeightOf(cellSize), 0.0f);
    return scene;
}

// Level ground, a 20 degree slope from X = 10 to X = 20, and a level platform at the slope's top.
Scene SlopeScene()
{
    Scene scene;
    const float32 top = 10.0f * kSlopeRise;
    AppendLevel(scene, 2.0f, 10.0f, 2.0f, 26.0f, 0.0f);
    AppendQuad(scene, {10.0f, 0.0f, 2.0f}, {20.0f, top, 2.0f}, {10.0f, 0.0f, 26.0f}, {20.0f, top, 26.0f});
    AppendLevel(scene, 20.0f, 26.0f, 2.0f, 26.0f, top);
    return scene;
}

// Level ground, a stair 8 m wide of kStepCount steps that starts at kStairStart, and a level platform at its top.
Scene StairScene()
{
    Scene scene;
    AppendLevel(scene, 2.0f, kStairStart, 2.0f, 26.0f, 0.0f);
    for (int32 step = 0; step < kStepCount; ++step)
    {
        const float32 x = kStairStart + kStepRun * static_cast<float32>(step);
        const float32 below = kStepRise * static_cast<float32>(step);
        const float32 tread = below + kStepRise;
        AppendQuad(scene, {x, below, kStairMinZ}, {x, tread, kStairMinZ}, {x, below, kStairMaxZ}, {x, tread, kStairMaxZ});
        AppendLevel(scene, x, x + kStepRun, kStairMinZ, kStairMaxZ, tread);
    }
    const float32 end = kStairStart + kStepRun * static_cast<float32>(kStepCount);
    AppendLevel(scene, end, 26.0f, 2.0f, 26.0f, kStepRise * static_cast<float32>(kStepCount));
    return scene;
}

// A ground slab with its top at height 0, and a bridge deck over it with 2.7 m of room under the deck.
Scene BridgeScene()
{
    Scene scene;
    AppendSlab(scene, 2.0f, 26.0f, 2.0f, 26.0f, -1.0f, 0.0f);
    AppendSlab(scene, kDeckMinX, kDeckMinX + 16.0f, kDeckMinZ, kDeckMinZ + 6.0f, kDeckTop - 0.3f, kDeckTop);
    return scene;
}

// Rolling ground on a 1 m lattice, as a terrain gives the bake: slopes up to 30 degrees.
Scene HillScene()
{
    constexpr int32 kFirst = 2;
    constexpr int32 kLast = 26;
    constexpr int32 kSide = kLast - kFirst + 1;
    Scene scene;
    for (int32 z = kFirst; z <= kLast; ++z)
    {
        for (int32 x = kFirst; x <= kLast; ++x)
        {
            const float32 fx = static_cast<float32>(x);
            const float32 fz = static_cast<float32>(z);
            const float32 height =
                4.0f + 1.2f * std::sin(0.3f * fx) * std::cos(0.25f * fz) + 0.3f * std::sin(0.5f * (fx + fz));
            scene.Vertices.insert(scene.Vertices.end(), {fx, height, fz});
        }
    }
    for (int32 z = 0; z + 1 < kSide; ++z)
    {
        for (int32 x = 0; x + 1 < kSide; ++x)
        {
            const uint32 a = static_cast<uint32>(z * kSide + x);
            const uint32 c = a + static_cast<uint32>(kSide);
            scene.Indices.insert(scene.Indices.end(), {a, c, a + 1, a + 1, c, c + 1});
        }
    }
    return scene;
}

// The height of the highest scene surface at (probe.x, probe.z) that is not above probe.y: the ground under the
// probe. False when no surface is there.
bool GroundUnder(const Scene& scene, const Mathematics::Vector3& probe, float32& outHeight)
{
    bool found = false;
    for (size_t triangle = 0; triangle + 2 < scene.Indices.size(); triangle += 3)
    {
        const Mathematics::Vector3 a = scene.Vertex(scene.Indices[triangle]);
        const Mathematics::Vector3 b = scene.Vertex(scene.Indices[triangle + 1]);
        const Mathematics::Vector3 c = scene.Vertex(scene.Indices[triangle + 2]);
        const float32 doubledArea = (b.x - a.x) * (c.z - a.z) - (c.x - a.x) * (b.z - a.z);
        if (std::abs(doubledArea) < 1.0e-6f)
            continue;
        const float32 u = ((probe.x - a.x) * (c.z - a.z) - (c.x - a.x) * (probe.z - a.z)) / doubledArea;
        const float32 v = ((b.x - a.x) * (probe.z - a.z) - (probe.x - a.x) * (b.z - a.z)) / doubledArea;
        if (u < 0.0f || v < 0.0f || u + v > 1.0f)
            continue;
        const float32 height = a.y + u * (b.y - a.y) + v * (c.y - a.y);
        if (height > probe.y || (found && height <= outHeight))
            continue;
        outHeight = height;
        found = true;
    }
    return found;
}

// Probes on a lattice over the X and Z ranges, each from height `fromY` down.
std::vector<Mathematics::Vector3> ProbeLattice(float32 minX, float32 maxX, float32 stepX, float32 minZ, float32 maxZ,
                                               float32 stepZ, float32 fromY)
{
    std::vector<Mathematics::Vector3> probes;
    for (float32 z = minZ; z <= maxZ; z += stepZ)
        for (float32 x = minX; x <= maxX; x += stepX)
            probes.push_back({x, fromY, z});
    return probes;
}

// How far the mesh is above the ground (below it when negative) over a set of probes, in meters.
struct Lift
{
    float32 Smallest = std::numeric_limits<float32>::max();
    float32 Largest = std::numeric_limits<float32>::lowest();
    float64 Sum = 0.0;
    uint32 Count = 0;
    // Probes with no ground under them, or with no mesh within kProbeReach of that ground.
    uint32 Missed = 0;
    // The detail triangles that a height read tests at a probe: over all probes, and the most at one probe.
    uint32 TrianglesTested = 0;
    uint32 MostTrianglesTested = 0;

    float32 Mean() const { return Count > 0 ? static_cast<float32>(Sum / Count) : 0.0f; }
    float32 Farthest() const { return std::max(std::abs(Smallest), std::abs(Largest)); }
};

// How far apart the two polygons of a shared side are at one point of it, at most, in meters.
struct Crack
{
    float32 Largest = 0.0f;
    uint32 Reads = 0;
    // The reads on sides that two tiles share.
    uint32 BorderReads = 0;
};
// The `side` of a Detour link between two polygons of one tile.
constexpr uint8 kInsideATile = 0xff;

std::string OneDecimal(float64 value)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f", value);
    return text;
}

std::string Millimeters(float32 meters)
{
    return OneDecimal(static_cast<float64>(meters) * 1000.0);
}

class NavMeshGroundHeightTest : public ::testing::TestWithParam<float32>
{
protected:
    // Bakes every tile that the scene's square touches, each from the whole scene, as a surface bakes them.
    void Bake(const Scene& scene)
    {
        m_Settings.CellSize = GetParam();
        NavMeshChart chart;
        chart.Span = static_cast<float32>(kNavChartTilesPerSide) * DetourNavMap::GetTileSize(m_Settings);
        ASSERT_TRUE(m_Map.Initialize(m_Settings, chart));
        const int32 tiles = static_cast<int32>(std::ceil(kSceneSide / DetourNavMap::GetTileSize(m_Settings)));
        for (int32 z = 0; z < tiles; ++z)
        {
            for (int32 x = 0; x < tiles; ++x)
            {
                NavMeshTileData tile;
                std::string error;
                ASSERT_TRUE(DetourNavMap::BuildTile(m_Settings, {chart.Id, x, z}, scene.Input(), tile, error)) << error;
                ASSERT_TRUE(m_Map.AddTile(tile));
            }
        }
        RecordMeshSize();
    }

    // Records the size of the baked mesh with the test's result: its bytes, its polygons, its detail triangles,
    // and the polygons that hold as many detail triangles as Detour allows.
    void RecordMeshSize()
    {
        const auto* mesh = static_cast<const dtNavMesh*>(m_Map.GetDetourNavMesh());
        int32 triangles = 0;
        int32 fullPolygons = 0;
        for (int32 slot = 0; slot < mesh->getMaxTiles(); ++slot)
        {
            const dtMeshTile* tile = mesh->getTile(slot);
            if (!tile || !tile->header)
                continue;
            for (int32 polygon = 0; polygon < tile->header->polyCount; ++polygon)
            {
                triangles += tile->detailMeshes[polygon].triCount;
                // A point adds two triangles, so a polygon one triangle under the most is full too.
                fullPolygons += tile->detailMeshes[polygon].triCount + 1u >= kMostDetailTriangles ? 1 : 0;
            }
        }
        RecordProperty("TileBytes", static_cast<int>(m_Map.GetTileDataBytes()));
        RecordProperty("Polygons", static_cast<int>(m_Map.GetPolygonCount()));
        RecordProperty("DetailTriangles", triangles);
        RecordProperty("FullPolygons", fullPolygons);
    }

    // Reads the mesh's height under each probe against the scene's ground there, and records the lift with the
    // test's result under `name`.
    Lift Measure(const Scene& scene, const std::vector<Mathematics::Vector3>& probes, const std::string& name)
    {
        Lift lift;
        for (const Mathematics::Vector3& probe : probes)
        {
            float32 ground = 0.0f;
            Mathematics::WorldPosition onMesh;
            if (!GroundUnder(scene, probe, ground) ||
                !m_Map.GetClosestNavigablePoint({probe.x, ground, probe.z}, kProbeReach, onMesh) ||
                std::abs(onMesh.X - probe.x) > kUnderProbe || std::abs(onMesh.Z - probe.z) > kUnderProbe)
            {
                ++lift.Missed;
                continue;
            }
            const float32 above = static_cast<float32>(onMesh.Y - ground);
            lift.Smallest = std::min(lift.Smallest, above);
            lift.Largest = std::max(lift.Largest, above);
            lift.Sum += above;
            ++lift.Count;
            const uint32 tested = CountTrianglesTested({probe.x, static_cast<float32>(onMesh.Y), probe.z});
            lift.TrianglesTested += tested;
            lift.MostTrianglesTested = std::max(lift.MostTrianglesTested, tested);
        }
        RecordProperty(name + "SmallestMm", Millimeters(lift.Smallest));
        RecordProperty(name + "MeanMm", Millimeters(lift.Mean()));
        RecordProperty(name + "LargestMm", Millimeters(lift.Largest));
        RecordProperty(name + "Probes", static_cast<int>(lift.Count));
        RecordProperty(name + "TrianglesTestedMean",
                       OneDecimal(lift.Count > 0 ? static_cast<float64>(lift.TrianglesTested) / lift.Count : 0.0));
        RecordProperty(name + "TrianglesTestedMost", static_cast<int>(lift.MostTrianglesTested));
        return lift;
    }

    // Reads, 1 cm apart along every side that two polygons share, inside a tile and across a tile border, the
    // height that each of the two polygons gives at the same point of the side, and records the largest
    // difference with the test's result under `name`.
    Crack MeasureCrack(const std::string& name)
    {
        constexpr float32 kReadGap = 0.01f;
        const auto* mesh = static_cast<const dtNavMesh*>(m_Map.GetDetourNavMesh());
        const auto* query = static_cast<const dtNavMeshQuery*>(m_Map.GetDetourNavMeshQuery());
        Crack crack;
        for (int32 slot = 0; slot < mesh->getMaxTiles(); ++slot)
        {
            const dtMeshTile* tile = mesh->getTile(slot);
            if (!tile || !tile->header)
                continue;
            for (int32 index = 0; index < tile->header->polyCount; ++index)
            {
                const dtPoly& polygon = tile->polys[index];
                const dtPolyRef own = mesh->getPolyRefBase(tile) | static_cast<dtPolyRef>(index);
                for (uint32 link = polygon.firstLink; link != DT_NULL_LINK; link = tile->links[link].next)
                {
                    const dtLink& shared = tile->links[link];
                    const float32* first = &tile->verts[polygon.verts[shared.edge] * 3];
                    const float32* second = &tile->verts[polygon.verts[(shared.edge + 1) % polygon.vertCount] * 3];
                    const Mathematics::Vector3 from(first[0], first[1], first[2]);
                    const Mathematics::Vector3 to(second[0], second[1], second[2]);
                    const int32 reads = static_cast<int32>(std::ceil(std::hypot(to.x - from.x, to.z - from.z) / kReadGap));
                    for (int32 read = 1; read < reads; ++read)
                    {
                        const Mathematics::Vector3 place =
                            from + (to - from) * (static_cast<float32>(read) / static_cast<float32>(reads));
                        Mathematics::Vector3 onOwn;
                        Mathematics::Vector3 onOther;
                        // A side at a tile border can reach past the other tile's polygon: no read there.
                        if (dtStatusFailed(query->closestPointOnPoly(own, place.v, onOwn.v, nullptr)) ||
                            dtStatusFailed(query->closestPointOnPoly(shared.ref, place.v, onOther.v, nullptr)) ||
                            std::hypot(onOwn.x - place.x, onOwn.z - place.z) > kUnderProbe ||
                            std::hypot(onOther.x - place.x, onOther.z - place.z) > kUnderProbe)
                            continue;
                        crack.Largest = std::max(crack.Largest, std::abs(onOwn.y - onOther.y));
                        ++crack.Reads;
                        crack.BorderReads += shared.side != kInsideATile ? 1u : 0u;
                    }
                }
            }
        }
        RecordProperty(name + "LargestCrackMicrometers", static_cast<int>(std::lround(crack.Largest * 1.0e6f)));
        RecordProperty(name + "SharedSideReads", static_cast<int>(crack.Reads));
        RecordProperty(name + "TileBorderReads", static_cast<int>(crack.BorderReads));
        return crack;
    }

    // The detail triangles that Detour tests to read the mesh's height at `place`, a point on the mesh. Detour
    // tests the detail triangles of the polygon under the point in their order, until one holds the point
    // (dtNavMesh::getPolyHeight): a crowd agent pays this once in each step that it walks.
    uint32 CountTrianglesTested(const Mathematics::Vector3& place) const
    {
        const auto* mesh = static_cast<const dtNavMesh*>(m_Map.GetDetourNavMesh());
        const auto* query = static_cast<const dtNavMeshQuery*>(m_Map.GetDetourNavMeshQuery());
        const Mathematics::Vector3 reach(kProbeReach, kProbeReach, kProbeReach);
        const dtQueryFilter filter;
        dtPolyRef polygonRef = 0;
        Mathematics::Vector3 nearest;
        if (dtStatusFailed(query->findNearestPoly(place.v, reach.v, &filter, &polygonRef, nearest.v)) || polygonRef == 0)
            return 0;
        const dtMeshTile* tile = nullptr;
        const dtPoly* polygon = nullptr;
        mesh->getTileAndPolyByRefUnsafe(polygonRef, &tile, &polygon);
        const dtPolyDetail& detail = tile->detailMeshes[polygon - tile->polys];
        uint32 tested = 0;
        for (uint32 triangle = 0; triangle < detail.triCount; ++triangle)
        {
            const uint8* corners = &tile->detailTris[(detail.triBase + triangle) * 4];
            std::array<const float32*, 3> points{};
            for (uint32 corner = 0; corner < 3; ++corner)
            {
                points[corner] = corners[corner] < polygon->vertCount
                                     ? &tile->verts[polygon->verts[corners[corner]] * 3]
                                     : &tile->detailVerts[(detail.vertBase + corners[corner] - polygon->vertCount) * 3];
            }
            float32 height = 0.0f;
            ++tested;
            if (dtClosestHeightPointTriangle(place.v, points[0], points[1], points[2], height))
                break;
        }
        return tested;
    }

    NavMeshSettings m_Settings;
    DetourNavMap m_Map;
};

// Meters. The mesh holds a plane's height to this, the rounding of 32-bit heights a few meters up.
constexpr float32 kOnPlane = 0.002f;
// Meters. Where the ground folds, the mesh is fitted to it within 2 cm at its samples; between two samples a
// probe reads up to 1 cm more.
constexpr float32 kOnFittedGround = 0.03f;
// Meters. The two polygons of a shared side read heights at one point of it that differ by less than this. The
// scenes of these tests read no difference; a side whose points one polygon does not take is centimeters apart.
constexpr float32 kNoCrack = 0.001f;

// Meters. How near the mesh is to rolling ground with bumps a few meters across: the detail triangles of one
// polygon do not hold such ground closer.
float32 RoughGroundTolerance(float32 cellSize)
{
    return cellSize < 0.5f ? 0.04f : 0.15f;
}

// Probes over the inside of the 24 m square that the flat, bridge and hill scenes cover.
std::vector<Mathematics::Vector3> SquareProbes(float32 fromY)
{
    return ProbeLattice(4.3f, 23.7f, 1.37f, 4.3f, 23.7f, 1.37f, fromY);
}

void ExpectOnGround(const Lift& lift, float32 tolerance)
{
    EXPECT_EQ(lift.Missed, 0u);
    EXPECT_GT(lift.Count, 0u);
    EXPECT_LE(lift.Farthest(), tolerance) << "the mesh is from " << Millimeters(lift.Smallest) << " mm to "
                                          << Millimeters(lift.Largest) << " mm above the ground, mean "
                                          << Millimeters(lift.Mean()) << " mm";
}

} // namespace

TEST_P(NavMeshGroundHeightTest, AFlatTopOnALineOfTheHeightGridIsAtItsOwnHeight)
{
    const Scene scene = FlatSlab(GetParam(), 0.0f);
    Bake(scene);
    ExpectOnGround(Measure(scene, SquareProbes(1.0f), "Lift"), kOnPlane);
}

TEST_P(NavMeshGroundHeightTest, AFlatTopAQuarterCellAboveALineIsAtItsOwnHeight)
{
    const Scene scene = FlatSlab(GetParam(), 0.25f);
    Bake(scene);
    ExpectOnGround(Measure(scene, SquareProbes(1.0f), "Lift"), kOnPlane);
}

TEST_P(NavMeshGroundHeightTest, AFlatTopHalfACellAboveALineIsAtItsOwnHeight)
{
    const Scene scene = FlatSlab(GetParam(), 0.5f);
    Bake(scene);
    ExpectOnGround(Measure(scene, SquareProbes(1.0f), "Lift"), kOnPlane);
}

TEST_P(NavMeshGroundHeightTest, AFlatTopThreeQuartersOfACellAboveALineIsAtItsOwnHeight)
{
    const Scene scene = FlatSlab(GetParam(), 0.75f);
    Bake(scene);
    ExpectOnGround(Measure(scene, SquareProbes(1.0f), "Lift"), kOnPlane);
}

TEST_P(NavMeshGroundHeightTest, ASlopeIsAtItsOwnHeight)
{
    const Scene scene = SlopeScene();
    Bake(scene);
    // The inside of the slope, then the 1.5 m on each side of its foot and of its top.
    ExpectOnGround(Measure(scene, ProbeLattice(12.0f, 18.0f, 0.43f, 5.2f, 22.8f, 4.4f, 10.0f), "InsideLift"),
                   kOnFittedGround);
    std::vector<Mathematics::Vector3> ends = ProbeLattice(8.5f, 11.5f, 0.21f, 5.2f, 22.8f, 4.4f, 10.0f);
    const std::vector<Mathematics::Vector3> top = ProbeLattice(18.5f, 21.5f, 0.21f, 5.2f, 22.8f, 4.4f, 10.0f);
    ends.insert(ends.end(), top.begin(), top.end());
    ExpectOnGround(Measure(scene, ends, "EndsLift"), kOnFittedGround);
}

// On a stair the mesh runs along the edges of the steps: it is never under a tread, and at the back of a
// tread it is no more than one step above it.
TEST_P(NavMeshGroundHeightTest, OnAStairTheMeshIsOnATreadOrLessThanOneStepAboveIt)
{
    const Scene scene = StairScene();
    Bake(scene);
    // Five probes along each tread, from just behind its front edge to just before the next step.
    std::vector<Mathematics::Vector3> probes;
    for (int32 step = 0; step < kStepCount; ++step)
        for (const float32 along : {0.04f, 0.25f, 0.5f, 0.75f, 0.96f})
            for (const float32 z : {10.6f, 11.9f, 13.3f, 14.4f, 15.7f})
                probes.push_back({kStairStart + kStepRun * (static_cast<float32>(step) + along), 10.0f, z});
    const Lift lift = Measure(scene, probes, "Lift");
    EXPECT_EQ(lift.Missed, 0u);
    EXPECT_GE(lift.Smallest, -kOnFittedGround) << "the mesh is under a tread";
    EXPECT_LE(lift.Largest, kStepRise + kOnFittedGround) << "the mesh is more than one step above a tread";
}

TEST_P(NavMeshGroundHeightTest, ABridgeAndTheGroundUnderItKeepTheirOwnHeights)
{
    const Scene scene = BridgeScene();
    Bake(scene);
    ExpectOnGround(Measure(scene, ProbeLattice(8.0f, 20.0f, 1.3f, 12.6f, 15.4f, 1.4f, kDeckTop + 0.5f), "DeckLift"),
                   kOnPlane);
    ExpectOnGround(Measure(scene, ProbeLattice(8.0f, 20.0f, 1.3f, 12.6f, 15.4f, 1.4f, 1.0f), "UnderDeckLift"), kOnPlane);
    ExpectOnGround(Measure(scene, SquareProbes(1.0f), "GroundLift"), kOnPlane);
}

// A polygon corner under the deck takes the ground's height, not the deck's: a corner on the wrong level lifts
// only the half cell around it. The reads are 5 mm apart on 25 lines under the whole deck, so none is missed.
TEST_P(NavMeshGroundHeightTest, EachPolygonCornerUnderABridgeIsAtTheGroundsHeight)
{
    constexpr float32 kReadGap = 0.005f;
    constexpr float32 kLineGap = 0.25f;
    constexpr int32 kReadsOnALine = 3200;
    constexpr int32 kLines = 24;
    const Scene scene = BridgeScene();
    Bake(scene);
    std::vector<Mathematics::Vector3> probes;
    probes.reserve(static_cast<size_t>(kReadsOnALine + 1) * (kLines + 1));
    for (int32 line = 0; line <= kLines; ++line)
        for (int32 read = 0; read <= kReadsOnALine; ++read)
            probes.push_back({kDeckMinX + kReadGap * static_cast<float32>(read), 1.0f,
                              kDeckMinZ + kLineGap * static_cast<float32>(line)});
    ExpectOnGround(Measure(scene, probes, "UnderDeckCornerLift"), kOnPlane);
}

// Rolling ground with bumps a few meters across needs more detail triangles than one polygon takes: the mesh is
// within 15 cm of it at 0.5 m cells and within 4 cm at 0.125 m cells, and its mean is within 2 cm. A height
// read tests no more triangles than one polygon takes.
TEST_P(NavMeshGroundHeightTest, RollingGroundIsNearItsOwnHeightWithinTheTrianglesOfAPolygon)
{
    const Scene scene = HillScene();
    Bake(scene);
    const Lift lift = Measure(scene, SquareProbes(20.0f), "Lift");
    ExpectOnGround(lift, RoughGroundTolerance(GetParam()));
    EXPECT_LT(std::abs(lift.Mean()), 0.02f) << "the mesh is to one side of the ground";
    EXPECT_LE(lift.MostTrianglesTested, kMostDetailTriangles);
}

// The debug mesh is the surface that an agent stands on: the middle of each of its triangles is near the
// ground, within the rough ground's tolerance and 5 cm more for the middles of the largest triangles.
TEST_P(NavMeshGroundHeightTest, TheDebugMeshLiesOnRollingGround)
{
    const Scene scene = HillScene();
    Bake(scene);
    const float32* vertices = m_Map.GetDebugVertices();
    const uint32* indices = m_Map.GetDebugIndices();
    ASSERT_NE(vertices, nullptr);
    ASSERT_NE(indices, nullptr);
    float32 farthest = 0.0f;
    for (uint32 triangle = 0; triangle < m_Map.GetDebugTriangleCount(); ++triangle)
    {
        Mathematics::Vector3 middle;
        for (uint32 corner = 0; corner < 3; ++corner)
        {
            const float32* vertex = &vertices[static_cast<size_t>(indices[triangle * 3 + corner]) * 3];
            middle = middle + Mathematics::Vector3(vertex[0], vertex[1], vertex[2]) * (1.0f / 3.0f);
        }
        float32 ground = 0.0f;
        ASSERT_TRUE(GroundUnder(scene, {middle.x, 20.0f, middle.z}, ground));
        farthest = std::max(farthest, std::abs(middle.y - ground));
    }
    EXPECT_GT(m_Map.GetDebugTriangleCount(), 0u);
    EXPECT_LE(farthest, RoughGroundTolerance(GetParam()) + 0.05f);
}

// No vertex of the surface is a cell height above a flat top. The probes of the tests above can miss the half
// cell around a vertex, so this test reads each vertex of the debug mesh. The top is at height 0.
TEST_P(NavMeshGroundHeightTest, EachVertexOfTheDebugMeshIsAtAFlatTopsHeight)
{
    const Scene scene = FlatSlab(GetParam(), 0.0f);
    Bake(scene);
    const float32* vertices = m_Map.GetDebugVertices();
    const uint32* indices = m_Map.GetDebugIndices();
    ASSERT_NE(vertices, nullptr);
    ASSERT_NE(indices, nullptr);
    ASSERT_GT(m_Map.GetDebugTriangleCount(), 0u);
    float32 farthest = 0.0f;
    for (uint32 corner = 0; corner < m_Map.GetDebugTriangleCount() * 3; ++corner)
        farthest = std::max(farthest, std::abs(vertices[static_cast<size_t>(indices[corner]) * 3 + 1]));
    EXPECT_LE(farthest, kOnPlane) << "a vertex is " << Millimeters(farthest) << " mm from the top";
}

// Two polygons that share a side, and two tiles that share a border, take the same points of that side, so the
// mesh has no crack: at one point of the side the two polygons read the same height. At 0.125 m cells each
// scene covers several tiles.
TEST_P(NavMeshGroundHeightTest, TwoPolygonsReadTheSameHeightOnASideThatTheyShare)
{
    const std::array<std::pair<const char*, Scene>, 5> scenes{{{"Flat", FlatSlab(GetParam(), 0.0f)},
                                                               {"Slope", SlopeScene()},
                                                               {"Stair", StairScene()},
                                                               {"Bridge", BridgeScene()},
                                                               {"Hills", HillScene()}}};
    for (const auto& [name, scene] : scenes)
    {
        Bake(scene);
        const Crack crack = MeasureCrack(name);
        EXPECT_GT(crack.Reads, 0u) << name;
        if (GetParam() < 0.5f)
            EXPECT_GT(crack.BorderReads, 0u) << name;
        EXPECT_LE(crack.Largest, kNoCrack) << name << ": two polygons are " << Millimeters(crack.Largest)
                                           << " mm apart on a side that they share";
    }
}

// A crowd agent that walks 10 m across the flat top stands at the top's height at each step.
TEST_P(NavMeshGroundHeightTest, ACrowdAgentWalksAtTheGroundsHeight)
{
    const Scene scene = FlatSlab(GetParam(), 0.0f);
    Bake(scene);
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(m_Map, 4));
    CrowdAgentParams params;
    params.Radius = m_Settings.AgentRadius;
    params.Height = m_Settings.AgentHeight;
    const CrowdAgentHandle agent = crowd.AddAgent({9.0, 0.0, 14.0}, params);
    ASSERT_NE(agent, kInvalidCrowdAgent);
    crowd.SetAgentTarget(agent, {19.0, 0.0, 14.0});
    float64 farthest = 0.0;
    for (int32 step = 0; step < 240; ++step)
    {
        crowd.Update(1.0f / 60.0f);
        farthest = std::max(farthest, std::abs(crowd.GetAgentPosition(agent).Y));
    }
    EXPECT_GT(crowd.GetAgentPosition(agent).X, 14.0) << "the agent did not walk";
    EXPECT_LE(farthest, kOnPlane) << "the agent was " << farthest << " m from the ground";
}

// Each point of a path lies on the ground, also a point on a polygon's side that crosses the slope's foot: the
// ends are along Z = 16, where two tiles of 0.125 m cells meet and their polygons' sides run across the foot.
TEST_P(NavMeshGroundHeightTest, APathsPointsLieOnTheGroundWhereASideCrossesAFold)
{
    const Scene scene = SlopeScene();
    Bake(scene);
    PathBuffer paths;
    float32 farthest = 0.0f;
    for (float32 endX = 8.5f; endX <= 11.5f; endX += 0.25f)
    {
        PathRequest request;
        request.Start = {4.0, 0.0, 12.3};
        request.End = {endX, std::max(0.0f, (endX - 10.0f) * kSlopeRise), 16.0};
        PathHandle path;
        ASSERT_EQ(m_Map.FindPath(request, paths, path), PathStatus::Complete) << "to X " << endX;
        for (uint32 point = 0; point < paths.GetPointCount(path); ++point)
        {
            const Mathematics::WorldPosition place = paths.GetPoint(path, point);
            float32 ground = 0.0f;
            ASSERT_TRUE(GroundUnder(scene, {static_cast<float32>(place.X), 10.0f, static_cast<float32>(place.Z)}, ground));
            farthest = std::max(farthest, std::abs(static_cast<float32>(place.Y) - ground));
        }
        paths.FreePath(path);
    }
    EXPECT_LE(farthest, kOnFittedGround) << "a point of a path is " << farthest << " m from the ground";
}

INSTANTIATE_TEST_SUITE_P(CellSizes, NavMeshGroundHeightTest, ::testing::Values(0.5f, 0.125f));
