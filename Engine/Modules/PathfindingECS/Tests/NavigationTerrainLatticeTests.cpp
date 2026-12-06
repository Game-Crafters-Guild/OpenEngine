// The terrain lattice a navigation bake reads (AppendTerrainLattice) stands on the terrain's own
// samples: each vertex is at its sample and reads its height, at the origin and 300 km out.
#include "NavigationSourceCollector.h"
#include "TerrainECS/PageLevelRule.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainCorner.h"
#include "TerrainECS/TerrainService.h"
#include "Mathematics/WorldPosition.h"
#include <gtest/gtest.h>

#include <limits>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;

namespace
{

namespace TE = GameEngine::TerrainECS;

// 65 samples 0.3 m apart along X and 2 samples 1 m apart along Z. Sample i along X has height
// i mod 2: a zigzag of slope 1 per sample, so a point 15 mm off its sample reads 50 mm off its height.
constexpr uint32 kSamplesX = 65;
constexpr float32 kSpacingX = 0.3f;
constexpr float32 kLatticeSizeX = kSpacingX * static_cast<float32>(kSamplesX - 1u);

// The zigzag as one heightfield.
TE::TerrainData Zigzag()
{
    TE::TerrainData map;
    map.Heightfield = Terrain::HeightfieldData(kSamplesX, 2u);
    for (uint32 z = 0; z < 2u; ++z)
        for (uint32 x = 0; x < kSamplesX; ++x)
            map.Heightfield.SetSample(x, z, static_cast<float32>(x % 2u));
    return map;
}

// The zigzag's query, centered at (centerX, 0.5): its minimum corner is half the lattice west of centerX, at Z 0.
TE::SurfaceHeightQuery ZigzagQuery(const TE::TerrainData& map, float64 centerX)
{
    TE::PageRequestTerrain shape;
    shape.Corner = TE::TerrainCorner(Mathematics::WorldPosition{centerX, 0.0, 0.5}, kLatticeSizeX, 1.0f);
    shape.LatticeSizeX = kLatticeSizeX;
    shape.LatticeSizeZ = 1.0f;
    shape.SamplesX = kSamplesX;
    shape.SamplesZ = 2u;
    shape.MaxHeight = 1.0f;
    return TE::SurfaceHeightQuery(map, TE::TerrainHandle{1, 1}, shape, 0.0f, 1.0f);
}

} // namespace

TEST(NavigationTerrainLattice, EachVertexReadsTheHeightOfItsSampleAtTheOriginAnd300KilometersOut)
{
    const TE::TerrainData map = Zigzag();
    // 299,488 m is a 32-bit float exactly; a 32-bit world value there has a step of 1/32 m.
    for (const float64 cornerX : {0.0, 299488.0})
    {
        NavigationTerrainSource terrain;
        terrain.Query = ZigzagQuery(map, cornerX + 0.5 * static_cast<float64>(kLatticeSizeX));
        ASSERT_TRUE(terrain.Query.IsValid());
        // The lattice is stored in a frame whose origin is the terrain's corner.
        const Mathematics::WorldPosition chartOrigin{cornerX, 0.0, 0.0};
        NavigationTriangles lattice;
        Mathematics::WorldPosition waitPoint{};
        ASSERT_TRUE(AppendTerrainLattice(terrain, chartOrigin, -1.0f, -1.0f, 20.0f, 2.0f, 1u, lattice, waitPoint));
        ASSERT_EQ(lattice.VertexCount(), 2u * kSamplesX) << "corner " << cornerX;
        for (uint32 vertex = 0; vertex < lattice.VertexCount(); ++vertex)
        {
            const uint32 sampleX = vertex % kSamplesX;
            EXPECT_NEAR(lattice.Vertices[3u * vertex], static_cast<float32>(sampleX) * kSpacingX, 0.001f)
                << "corner " << cornerX << ": the vertex of sample " << sampleX << " stands off its sample";
            EXPECT_NEAR(lattice.Vertices[3u * vertex + 1u], static_cast<float32>(sampleX % 2u), 0.001f)
                << "corner " << cornerX << ": the vertex of sample " << sampleX << " read the height off its sample";
        }
    }
}

// Near the origin, with a chart origin that is not the corner's 32-bit value: each vertex is its sample's exact
// point (the exact corner plus the lattice offset, in double) minus the chart origin, rounded once to 32 bits.
TEST(NavigationTerrainLattice, NearTheOriginEachVertexIsTheExactPointOfItsSampleInTheChartFrame)
{
    const TE::TerrainData map = Zigzag();
    NavigationTerrainSource terrain;
    constexpr float64 kCenterX = 19.9;
    terrain.Query = ZigzagQuery(map, kCenterX);
    ASSERT_TRUE(terrain.Query.IsValid());
    ASSERT_EQ(terrain.Query.FootprintOriginX(), kCenterX - 0.5 * static_cast<float64>(kLatticeSizeX));
    const Mathematics::WorldPosition chartOrigin{10.3, 0.0, 0.0};
    // Samples 1 to 62 along X: every point is inside the footprint, so each vertex is compared.
    constexpr uint32 kFirstSample = 1u;
    constexpr uint32 kSampleCount = 62u;
    NavigationTriangles lattice;
    Mathematics::WorldPosition waitPoint{};
    ASSERT_TRUE(AppendTerrainLattice(terrain, chartOrigin, 0.5f, -1.0f, 18.5f, 2.0f, 1u, lattice, waitPoint));
    ASSERT_EQ(lattice.VertexCount(), 2u * kSampleCount);
    for (uint32 vertex = 0; vertex < lattice.VertexCount(); ++vertex)
    {
        const uint32 sampleX = kFirstSample + vertex % kSampleCount;
        const float64 exactX =
            terrain.Query.FootprintOriginX() + static_cast<float64>(static_cast<float32>(sampleX) * kSpacingX);
        EXPECT_EQ(lattice.Vertices[3u * vertex], static_cast<float32>(exactX - chartOrigin.X))
            << "the vertex of sample " << sampleX << " is not its exact point in the chart frame";
    }
}

// A tile rectangle past either end of the lattice reads the whole lattice: the sample range is clamped
// before it becomes an integer.
TEST(NavigationTerrainLattice, ARectangleFarPastBothEndsReadsTheWholeLattice)
{
    const TE::TerrainData map = Zigzag();
    NavigationTerrainSource terrain;
    terrain.Query = ZigzagQuery(map, 0.5 * static_cast<float64>(kLatticeSizeX));
    ASSERT_TRUE(terrain.Query.IsValid());
    NavigationTriangles lattice;
    Mathematics::WorldPosition waitPoint{};
    ASSERT_TRUE(AppendTerrainLattice(terrain, Mathematics::WorldPosition{}, -1.0e30f, -1.0f, 1.0e30f, 2.0f, 1u,
                                     lattice, waitPoint));
    EXPECT_EQ(lattice.VertexCount(), 2u * kSamplesX);
}

// A bake cell that no stride count holds reads one sample per cell span: the largest stride.
TEST(NavigationTerrainLattice, ACellNoStrideHoldsTakesTheLargestStride)
{
    const TE::TerrainData map = Zigzag();
    NavigationTerrainSource terrain;
    terrain.Query = ZigzagQuery(map, 0.5 * static_cast<float64>(kLatticeSizeX));
    ASSERT_TRUE(terrain.Query.IsValid());
    EXPECT_EQ(TerrainLatticeStride(terrain, 1.0f), 3u);
    EXPECT_EQ(TerrainLatticeStride(terrain, 1.0e30f), std::numeric_limits<uint32>::max());
}

// A length that no cell count holds (NaN, an infinity, past the uint32 range) counts as the largest count,
// which the bake refuses as too large.
TEST(NavigationBakeExtent, ALengthNoCellCountHoldsIsTheLargestCount)
{
    constexpr uint32 kLargest = std::numeric_limits<uint32>::max();
    EXPECT_EQ(NavigationCellsAlong(2.5f, 1.0f), 3u);
    EXPECT_EQ(NavigationCellsAlong(0.0f, 1.0f), 1u);
    EXPECT_EQ(NavigationCellsAlong(-2.5f, 1.0f), 1u);
    EXPECT_EQ(NavigationCellsAlong(std::numeric_limits<float32>::quiet_NaN(), 1.0f), kLargest);
    EXPECT_EQ(NavigationCellsAlong(std::numeric_limits<float32>::infinity(), 1.0f), kLargest);
    EXPECT_EQ(NavigationCellsAlong(1.0e30f, 1.0e-3f), kLargest);
}
