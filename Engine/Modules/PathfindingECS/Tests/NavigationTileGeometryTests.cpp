// A mesh tile's static geometry: what AppendOverlapping copies into the tile's input after its terrain
// lattice, and the memory the copy asks for.
#include "NavigationSourceCollector.h"

#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/ScratchScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Types/Fnv1a.h"

#include <gtest/gtest.h>

#include <atomic>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;

namespace GameEngine::PathfindingECS
{

struct NavigationStaticGeometryTestAccess
{
    struct ScopedQueryCounters : NavigationStaticGeometry::QueryCounters
    {
        ScopedQueryCounters() { NavigationStaticGeometry::SetQueryCounters(this); }
        ~ScopedQueryCounters() { NavigationStaticGeometry::SetQueryCounters(nullptr); }

        ScopedQueryCounters(const ScopedQueryCounters&) = delete;
        ScopedQueryCounters& operator=(const ScopedQueryCounters&) = delete;
    };

    static size_t LargeItemCount(const NavigationStaticGeometry& geometry)
    {
        return geometry.m_SpatialIndex.LargeItems.size();
    }

    static size_t IndexedItemCount(const NavigationStaticGeometry& geometry)
    {
        return geometry.m_SpatialIndex.IndexedItemCount;
    }
};

} // namespace GameEngine::PathfindingECS

namespace
{

// The tile's world XZ rectangle, in meters.
constexpr float32 kTileMin = 0.0f;
constexpr float32 kTileMax = 32.0f;
// The patch mesh: a grid of quads 0.5 m wide, 8 m along each side.
constexpr uint32 kPatchQuads = 16;
constexpr float32 kPatchSpacing = 0.5f;
constexpr float32 kPatchSize = 8.0f;
// Patches along each side of the tile.
constexpr uint32 kPatchesAlong = 4;
// The requests a copy makes once the thread's scratch holds its remap: the vertex list and the index
// list each grow once.
constexpr uint64 kRequestsPerTileCopy = 2;
// The copy's vertices: 4 of the lattice, 17 x 17 of each of the 16 patches in the tile, 5 of each fan.
constexpr uint32 kCopyVertexCount = 4 + 16 * 289 + 4 * 5;
// The copy's indices: 6 of the lattice, 6 for each of the 256 quads of a patch, 9 for each fan.
constexpr size_t kCopyIndexCount = 6 + 16 * 1536 + 4 * 9;
// The FNV-1a hashes of the bytes of this fixture's copy: its vertex list and its index list.
constexpr uint64 kCopyVertexHash = 14413260356363114224ull;
constexpr uint64 kCopyIndexHash = 9449248621999618408ull;

// A flat grid of quads in its own space, then one vertex that no index reads. The first triangle of
// each quad reads its corners from the highest index down.
NavigationTriangles MakePatchMesh()
{
    NavigationTriangles mesh;
    const uint32 side = kPatchQuads + 1;
    for (uint32 z = 0; z < side; ++z)
    {
        for (uint32 x = 0; x < side; ++x)
        {
            mesh.Vertices.insert(mesh.Vertices.end(), {static_cast<float32>(x) * kPatchSpacing, 0.0f,
                                                       static_cast<float32>(z) * kPatchSpacing});
        }
    }
    mesh.Vertices.insert(mesh.Vertices.end(), {0.0f, 1.0f, 0.0f});
    for (uint32 z = 0; z < kPatchQuads; ++z)
    {
        for (uint32 x = 0; x < kPatchQuads; ++x)
        {
            const uint32 a = z * side + x;
            const uint32 b = a + 1;
            const uint32 c = a + side + 1;
            const uint32 d = a + side;
            mesh.Indices.insert(mesh.Indices.end(), {c, b, a, a, d, c});
        }
    }
    return mesh;
}

// Three triangles around vertex 1; no index reads vertex 0.
NavigationTriangles MakeFanMesh()
{
    NavigationTriangles mesh;
    mesh.Vertices = {0.0f, 2.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                     1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, -0.5f, 0.0f, 0.5f};
    mesh.Indices = {3, 1, 2, 1, 3, 4, 5, 1, 4};
    return mesh;
}

NavigationTriangles MakeQuadMesh(float32 width, float32 depth)
{
    NavigationTriangles quad;
    quad.Vertices = {0.0f, 0.0f, 0.0f, width, 0.0f, 0.0f, width, 0.0f, depth, 0.0f, 0.0f, depth};
    quad.Indices = {0, 2, 1, 0, 3, 2};
    return quad;
}

// A source mesh whose triangles the snapshot copied.
NavigationGeometrySources::SourceMesh Copied(NavigationTriangles triangles)
{
    NavigationGeometrySources::SourceMesh mesh;
    mesh.Triangles = std::move(triangles);
    return mesh;
}

NavigationGeometrySources::Instance MakeInstance(uint32 mesh, const Mathematics::Vector3& translation)
{
    NavigationGeometrySources::Instance instance;
    instance.Mesh = mesh;
    instance.Pose.Position = Mathematics::WorldPosition::FromVector3(translation);
    return instance;
}

// For each row: four patches across the tile, one patch east of it and one fan inside it. Each
// instance moves by whole meters, so every world vertex is exact on any compiler.
NavigationStaticGeometry MakeTileGeometry()
{
    NavigationGeometrySources sources;
    sources.Meshes = {Copied(MakePatchMesh()), Copied(MakeFanMesh())};
    for (uint32 row = 0; row < kPatchesAlong; ++row)
    {
        const float32 z = static_cast<float32>(row) * kPatchSize;
        for (uint32 column = 0; column < kPatchesAlong; ++column)
            sources.Instances.push_back(MakeInstance(0, {static_cast<float32>(column) * kPatchSize, 0.0f, z}));
        sources.Instances.push_back(MakeInstance(0, {kTileMax + kPatchSize, 0.0f, z}));
        sources.Instances.push_back(MakeInstance(1, {z + 1.0f, 3.0f, z + 2.0f}));
    }
    return BuildNavigationStaticGeometry(sources, Mathematics::WorldPosition{}, nullptr, nullptr);
}

// The tile's terrain lattice, which the tile job puts in the input before the static geometry.
NavigationTriangles MakeTileLattice()
{
    NavigationTriangles lattice;
    lattice.Vertices = {kTileMin, 0.0f, kTileMin, kTileMax, 0.0f, kTileMin,
                        kTileMax, 0.0f, kTileMax, kTileMin, 0.0f, kTileMax};
    lattice.Indices = {0, 2, 1, 0, 3, 2};
    return lattice;
}

} // namespace

TEST(NavigationTileGeometryTests, TileCullingKeepsCrossingsAndBorderContactsInOrderWithoutChangingTheHeightRange)
{
    NavigationTriangles input;
    input.Vertices = {
        -4, -9,  3, -3, 0,  4, -2, 8,  1, // left of the tile, both height extremes
        -2,  0,  1,  3, 0, -2,  3, 0,  3, // crosses with no corner inside
         2,  0,  1,  3, 0,  1,  3, 0,  2, // touches the right border
         1,  0,  0,  0, 0,  1,  1, 0,  2, // touches the other three borders
         0,  0, -1,  1, 0, -3,  0, 0, -2, // below the tile on Z
    };
    input.Indices = {0, 1, 2, 3, 4, 5, 4, 5, 7, 6, 7, 8, 5, 1, 0, 11, 10, 9, 12, 13, 14};
    const auto vertices = input.Vertices;
    const std::vector<uint32> expected = {3, 4, 5, 6, 7, 8, 11, 10, 9};

    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    input.CullOutsideXZ(0.0f, 0.0f, 2.0f, 2.0f);
    EXPECT_EQ(scope.Count(), 0u);
    EXPECT_EQ(input.Indices, expected);
    EXPECT_EQ(input.Vertices, vertices);

    input.CullOutsideXZ(10.0f, 10.0f, 12.0f, 12.0f);
    EXPECT_TRUE(input.Indices.empty());
    EXPECT_EQ(input.Vertices, vertices);
}

// The copy asks for no memory per vertex: once the thread's scratch is warm, the tile's two lists
// each grow once.
TEST(NavigationTileGeometryTests, ATileCopyGrowsEachListOnceWhateverItsVertexCount)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const NavigationStaticGeometry geometry = MakeTileGeometry();
    NavigationTriangles warm = MakeTileLattice();
    geometry.AppendOverlapping(kTileMin, kTileMin, kTileMax, kTileMax, warm);
    ASSERT_EQ(warm.VertexCount(), kCopyVertexCount);

    NavigationTriangles input = MakeTileLattice();
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    geometry.AppendOverlapping(kTileMin, kTileMin, kTileMax, kTileMax, input);
    EXPECT_LE(scope.Count(), kRequestsPerTileCopy);
}

// The copy keeps the lattice, then holds each vertex that an overlapping item reads, once, in the
// order the item's indices first read it, renumbered after the lattice. The hashes are this
// fixture's copy.
TEST(NavigationTileGeometryTests, ATileCopyHoldsEachReadVertexOnceInTheOrderItIsFirstRead)
{
    const NavigationStaticGeometry geometry = MakeTileGeometry();
    NavigationTriangles input = MakeTileLattice();
    geometry.AppendOverlapping(kTileMin, kTileMin, kTileMax, kTileMax, input);

    EXPECT_EQ(input.VertexCount(), kCopyVertexCount);
    ASSERT_EQ(input.Indices.size(), kCopyIndexCount);
    // The first quad of the first patch reads its corners c, b, a, then a, d, c: vertex 4, the first
    // after the lattice, is its corner c.
    const std::vector<uint32> firstQuad(input.Indices.begin() + 6, input.Indices.begin() + 12);
    EXPECT_EQ(firstQuad, (std::vector<uint32>{4, 5, 6, 6, 7, 4}));
    const std::vector<float32> cornerC(input.Vertices.begin() + 12, input.Vertices.begin() + 15);
    EXPECT_EQ(cornerC, (std::vector<float32>{0.5f, 0.0f, 0.5f}));
    EXPECT_EQ(Hashing::Fnv1a64(input.Vertices.data(), input.Vertices.size() * sizeof(float32)), kCopyVertexHash);
    EXPECT_EQ(Hashing::Fnv1a64(input.Indices.data(), input.Indices.size() * sizeof(uint32)), kCopyIndexHash);
}

// Over a grid of 64 tiles with 64 disjoint one-tile items, pins that per-tile source collection
// and hashing match the unindexed scan while bounding total item-bounds tests across all tiles.
TEST(NavigationTileGeometryTests, PerTileQueriesVisitOnlyOverlappingStaticItems)
{
    constexpr uint32 kTilesPerSide = 8;
    constexpr float32 kTileSpan = 32.0f;
    constexpr uint32 kPatchVertexCount = (kPatchQuads + 1) * (kPatchQuads + 1);
    constexpr size_t kPatchIndexCount = static_cast<size_t>(kPatchQuads) * kPatchQuads * 6;
    constexpr uint64 kMaxIndexedBoundsTests = 128;

    NavigationGeometrySources sources;
    sources.Meshes = {Copied(MakePatchMesh())};
    for (uint32 tileZ = 0; tileZ < kTilesPerSide; ++tileZ)
    {
        for (uint32 tileX = 0; tileX < kTilesPerSide; ++tileX)
        {
            const float32 originX = static_cast<float32>(tileX) * kTileSpan + 12.0f;
            const float32 originZ = static_cast<float32>(tileZ) * kTileSpan + 12.0f;
            sources.Instances.push_back(MakeInstance(0, {originX, 0.0f, originZ}));
        }
    }
    const NavigationStaticGeometry geometry =
        BuildNavigationStaticGeometry(sources, Mathematics::WorldPosition{}, nullptr, nullptr);

    NavigationStaticGeometry reference;
    reference.Triangles = geometry.Triangles;
    reference.Items = geometry.Items;
    reference.Bounds = geometry.Bounds;

    uint64 appendBoundsTests = 0;
    uint64 hashBoundsTests = 0;
    for (uint32 tileZ = 0; tileZ < kTilesPerSide; ++tileZ)
    {
        for (uint32 tileX = 0; tileX < kTilesPerSide; ++tileX)
        {
            const float32 minX = static_cast<float32>(tileX) * kTileSpan;
            const float32 minZ = static_cast<float32>(tileZ) * kTileSpan;
            const float32 maxX = minX + kTileSpan;
            const float32 maxZ = minZ + kTileSpan;

            NavigationTriangles indexedTriangles;
            {
                NavigationStaticGeometryTestAccess::ScopedQueryCounters counter;
                geometry.AppendOverlapping(minX, minZ, maxX, maxZ, indexedTriangles);
                appendBoundsTests += counter.BoundsTests;
            }
            uint64 indexedHash = 0;
            {
                NavigationStaticGeometryTestAccess::ScopedQueryCounters counter;
                indexedHash = geometry.HashOverlapping(minX, minZ, maxX, maxZ);
                hashBoundsTests += counter.BoundsTests;
            }

            NavigationTriangles expectedTriangles;
            reference.AppendOverlapping(minX, minZ, maxX, maxZ, expectedTriangles);
            const uint64 expectedHash = reference.HashOverlapping(minX, minZ, maxX, maxZ);

            EXPECT_EQ(indexedTriangles.VertexCount(), kPatchVertexCount);
            EXPECT_EQ(indexedTriangles.Indices.size(), kPatchIndexCount);
            EXPECT_EQ(indexedTriangles.Vertices, expectedTriangles.Vertices);
            EXPECT_EQ(indexedTriangles.Indices, expectedTriangles.Indices);
            EXPECT_EQ(indexedHash, expectedHash);
        }
    }

    EXPECT_LE(appendBoundsTests, kMaxIndexedBoundsTests);
    EXPECT_LE(hashBoundsTests, kMaxIndexedBoundsTests);
}

TEST(NavigationTileGeometryTests, AdjacentTilesReuseOnlyTheSharedPositionsInThisSnapshot)
{
    NavigationGeometrySources sources;
    sources.Meshes = {Copied(MakeQuadMesh(4.0f, 1.0f))};
    sources.Instances = {MakeInstance(0, {0.0f, 0.0f, 0.0f}), MakeInstance(0, {5.0f, 1.0f, 0.0f})};
    const auto geometry = BuildNavigationStaticGeometry(sources, {}, nullptr, nullptr);

    NavigationStaticGeometryTestAccess::ScopedQueryCounters counter;
    const uint64 left = geometry.HashOverlapping(0.0f, 0.0f, 2.0f, 1.0f);
    EXPECT_EQ(counter.PositionsHashed, 6u);
    const uint64 right = geometry.HashOverlapping(2.0f, 0.0f, 6.0f, 1.0f);
    EXPECT_EQ(counter.PositionsHashed, 12u);
    EXPECT_NE(left, right);

    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        const uint64 repeat = geometry.HashOverlapping(2.0f, 0.0f, 6.0f, 1.0f);
        EXPECT_EQ(scope.Count(), 0u);
        EXPECT_EQ(repeat, right);
        EXPECT_EQ(counter.PositionsHashed, 12u);
    }

    sources.Meshes.front().Triangles.Vertices[1] = 0.125f;
    const auto changed = BuildNavigationStaticGeometry(sources, {}, nullptr, nullptr);
    const uint64 updated = changed.HashOverlapping(0.0f, 0.0f, 2.0f, 1.0f);
    EXPECT_NE(updated, left);

    // A linear scan can use copied item ranges with new triangles.
    NavigationStaticGeometry linear;
    linear.Items = geometry.Items;
    linear.Triangles = changed.Triangles;
    linear.Bounds = changed.Bounds;
    EXPECT_EQ(linear.HashOverlapping(0.0f, 0.0f, 2.0f, 1.0f), updated);
}

// Indexed queries produce bit-for-bit identical geometry and hashes to an unindexed scan across
// multi-tile items, grid-spanning items, boundary-touching items, empty tiles and outside queries.
TEST(NavigationTileGeometryTests, SpatialIndexMatchesLinearScanAcrossEdgeCases)
{
    constexpr uint32 kTilesPerSide = 6;
    constexpr float32 kTileSpan = 16.0f;

    NavigationGeometrySources sources;
    sources.Meshes = {Copied(MakePatchMesh()), Copied(MakeFanMesh()), Copied(MakeQuadMesh(1.0f, 1.0f)),
                      Copied(MakeQuadMesh(24.0f, 24.0f)), Copied(MakeQuadMesh(540.0f, 540.0f))};

    // Disjoint items inside selected tiles, leaving other tiles empty.
    for (uint32 tileZ = 0; tileZ < kTilesPerSide; ++tileZ)
    {
        for (uint32 tileX = 0; tileX < kTilesPerSide; ++tileX)
        {
            if ((tileX + tileZ) % 2 == 0)
                sources.Instances.push_back(
                    MakeInstance(1, {static_cast<float32>(tileX) * kTileSpan + 4.0f, 0.0f,
                                     static_cast<float32>(tileZ) * kTileSpan + 4.0f}));
        }
    }
    // Item spanning 2 x 2 tiles across the interior seam.
    sources.Instances.push_back(MakeInstance(3, {12.0f, 1.0f, 12.0f}));

    // Item touching the exact tile boundary at x = 32, z = 48.
    sources.Instances.push_back(MakeInstance(2, {32.0f, 2.0f, 48.0f}));

    // Large ground-plane item spanning the entire queried grid.
    sources.Instances.push_back(MakeInstance(4, {-32.0f, -1.0f, -32.0f}));

    // Item far outside the queried tile grid.
    sources.Instances.push_back(MakeInstance(0, {500.0f, 0.0f, 500.0f}));

    const NavigationStaticGeometry geometry =
        BuildNavigationStaticGeometry(sources, Mathematics::WorldPosition{}, nullptr, nullptr);
    ASSERT_EQ(NavigationStaticGeometryTestAccess::LargeItemCount(geometry), 1u);

    NavigationStaticGeometry reference;
    reference.Triangles = geometry.Triangles;
    reference.Items = geometry.Items;
    reference.Bounds = geometry.Bounds;

    // Query every tile plus one ring outside the populated grid and one tile far outside all items.
    for (int32 tileZ = -1; tileZ <= static_cast<int32>(kTilesPerSide); ++tileZ)
    {
        for (int32 tileX = -1; tileX <= static_cast<int32>(kTilesPerSide); ++tileX)
        {
            const float32 minX = static_cast<float32>(tileX) * kTileSpan;
            const float32 minZ = static_cast<float32>(tileZ) * kTileSpan;
            const float32 maxX = minX + kTileSpan;
            const float32 maxZ = minZ + kTileSpan;

            NavigationTriangles indexedTriangles;
            NavigationTriangles expectedTriangles;
            geometry.AppendOverlapping(minX, minZ, maxX, maxZ, indexedTriangles);
            reference.AppendOverlapping(minX, minZ, maxX, maxZ, expectedTriangles);

            EXPECT_EQ(indexedTriangles.Vertices, expectedTriangles.Vertices) << "tile (" << tileX << ", " << tileZ << ")";
            EXPECT_EQ(indexedTriangles.Indices, expectedTriangles.Indices) << "tile (" << tileX << ", " << tileZ << ")";
            EXPECT_EQ(geometry.HashOverlapping(minX, minZ, maxX, maxZ),
                      reference.HashOverlapping(minX, minZ, maxX, maxZ))
                << "tile (" << tileX << ", " << tileZ << ")";
        }
    }

    NavigationTriangles outsideTriangles;
    geometry.AppendOverlapping(-500.0f, -500.0f, -450.0f, -450.0f, outsideTriangles);
    EXPECT_TRUE(outsideTriangles.Vertices.empty());
    EXPECT_TRUE(outsideTriangles.Indices.empty());
    EXPECT_EQ(geometry.HashOverlapping(-500.0f, -500.0f, -450.0f, -450.0f),
              reference.HashOverlapping(-500.0f, -500.0f, -450.0f, -450.0f));
}

// A build that reads its cancel flag set keeps nothing: no triangle, no item and no spatial index over the
// instances it skipped. The same sources with the flag clear build every item, so the empty result is the cancel's.
TEST(NavigationTileGeometryTests, ACancelledBuildKeepsNoItemAndIndexesNone)
{
    NavigationGeometrySources sources;
    sources.Meshes = {Copied(MakePatchMesh())};
    for (uint32 instance = 0; instance < kPatchesAlong; ++instance)
        sources.Instances.push_back(MakeInstance(0, {static_cast<float32>(instance) * kPatchSize, 0.0f, 0.0f}));

    std::atomic<bool> cancelled{false};
    const NavigationStaticGeometry built =
        BuildNavigationStaticGeometry(sources, Mathematics::WorldPosition{}, nullptr, &cancelled);
    ASSERT_EQ(built.Items.size(), sources.Instances.size());
    ASSERT_EQ(NavigationStaticGeometryTestAccess::IndexedItemCount(built), sources.Instances.size());

    cancelled.store(true, std::memory_order_relaxed);
    const NavigationStaticGeometry skipped =
        BuildNavigationStaticGeometry(sources, Mathematics::WorldPosition{}, nullptr, &cancelled);
    EXPECT_TRUE(skipped.Items.empty());
    EXPECT_EQ(NavigationStaticGeometryTestAccess::IndexedItemCount(skipped), 0u);
    EXPECT_TRUE(skipped.Triangles.Vertices.empty());
    EXPECT_TRUE(skipped.Triangles.Indices.empty());
    EXPECT_TRUE(skipped.Bounds.IsEmpty());
}

// CollectOverlappingSolidItems skips the spatial index when no solid volumes exist, returns only
// overlapping SolidVolume items otherwise, and HashOverlapping hashes solid colliders distinctly
// from identical-vertex hollow meshes without changing hollow-mesh hashes.
TEST(NavigationTileGeometryTests, SolidVolumeItemsFilterOverlapsAndHashDistinctlyFromHollowMeshes)
{
    NavigationGeometrySources hollowSources;
    hollowSources.Meshes = {Copied(MakeQuadMesh(4.0f, 4.0f))};
    hollowSources.Instances = {MakeInstance(0, {0.0f, 0.0f, 0.0f}), MakeInstance(0, {20.0f, 0.0f, 0.0f})};
    const NavigationStaticGeometry hollowGeometry =
        BuildNavigationStaticGeometry(hollowSources, Mathematics::WorldPosition{}, nullptr, nullptr);
    EXPECT_FALSE(hollowGeometry.HasSolidVolumes);

    {
        NavigationStaticGeometryTestAccess::ScopedQueryCounters counter;
        Memory::ScratchScope scratch;
        const auto solid = hollowGeometry.CollectOverlappingSolidItems(-2.0f, -2.0f, 6.0f, 6.0f, scratch);
        EXPECT_TRUE(solid.empty());
        EXPECT_EQ(counter.BoundsTests, 0u);
    }

    NavigationGeometrySources mixedSources = hollowSources;
    mixedSources.Instances[0].SolidVolume = true;
    NavigationGeometrySources::Instance farSolid = MakeInstance(0, {40.0f, 0.0f, 0.0f});
    farSolid.SolidVolume = true;
    mixedSources.Instances.push_back(farSolid);
    const NavigationStaticGeometry mixedGeometry =
        BuildNavigationStaticGeometry(mixedSources, Mathematics::WorldPosition{}, nullptr, nullptr);
    EXPECT_TRUE(mixedGeometry.HasSolidVolumes);

    // Indexed query returns only the overlapping solid item (index 0), skipping hollow (1) and distant solid (2).
    {
        Memory::ScratchScope scratch;
        const auto solid = mixedGeometry.CollectOverlappingSolidItems(-2.0f, -2.0f, 30.0f, 6.0f, scratch);
        ASSERT_EQ(solid.size(), 1u);
        EXPECT_EQ(solid[0], 0u);
    }
    {
        Memory::ScratchScope scratch;
        const auto solid = mixedGeometry.CollectOverlappingSolidItems(15.0f, -2.0f, 30.0f, 6.0f, scratch);
        EXPECT_TRUE(solid.empty());
    }
    // Unindexed linear fallback matches the indexed query.
    NavigationStaticGeometry unindexed;
    unindexed.Triangles = mixedGeometry.Triangles;
    unindexed.Items = mixedGeometry.Items;
    unindexed.Bounds = mixedGeometry.Bounds;
    unindexed.HasSolidVolumes = mixedGeometry.HasSolidVolumes;
    {
        Memory::ScratchScope scratch;
        const auto solid = unindexed.CollectOverlappingSolidItems(-2.0f, -2.0f, 30.0f, 6.0f, scratch);
        ASSERT_EQ(solid.size(), 1u);
        EXPECT_EQ(solid[0], 0u);
    }

    // Hollow item hash is unchanged; solid item hashes distinctly from identical-vertex hollow item.
    const uint64 hollowLeftHash = hollowGeometry.HashOverlapping(-2.0f, -2.0f, 6.0f, 6.0f);
    const uint64 solidLeftHash = mixedGeometry.HashOverlapping(-2.0f, -2.0f, 6.0f, 6.0f);
    EXPECT_NE(solidLeftHash, hollowLeftHash);

    const uint64 hollowRightHash = hollowGeometry.HashOverlapping(18.0f, -2.0f, 26.0f, 6.0f);
    const uint64 mixedRightHash = mixedGeometry.HashOverlapping(18.0f, -2.0f, 26.0f, 6.0f);
    EXPECT_EQ(mixedRightHash, hollowRightHash);

    // Repeat hash query hits the cached per-item hash with zero allocations and zero extra position hashing.
    NavigationStaticGeometryTestAccess::ScopedQueryCounters counter;
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    EXPECT_EQ(mixedGeometry.HashOverlapping(-2.0f, -2.0f, 6.0f, 6.0f), solidLeftHash);
    EXPECT_EQ(scope.Count(), 0u);
    EXPECT_EQ(counter.PositionsHashed, 0u);
}
