#include "DebugServer/Terrain/TerrainStatsReport.h"

#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTTreeAudit.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/PageLevelRule.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"

#include <gtest/gtest.h>

#include <cstdint>

using namespace GameEngine;

namespace
{
// A planar tree of one visible leaf whose three corners sit at height `cornerY`, 10 m into the terrain.
CBTTerrain::CBTTreeSnapshot OneVisibleLeaf(float cornerY)
{
    constexpr uint64_t kLeafHeapId = 4u;
    CBTTerrain::CBTTreeSnapshot snapshot;
    snapshot.PoolSize = 1u;
    snapshot.DomainMode = CBTTerrain::kDomainPlanar;
    snapshot.HeapIds = {kLeafHeapId};
    CBTTerrain::CBTVertexData leaf;
    for (float* corner : {leaf.Corner0, leaf.Corner1, leaf.Corner2})
    {
        corner[0] = 10.0f;
        corner[1] = cornerY;
        corner[2] = 10.0f;
    }
    snapshot.Vertices = {leaf};
    snapshot.IndicesVisible = {0u};
    snapshot.VisibleCount = 1u;
    return snapshot;
}
} // namespace

// With no finest height under any corner, the audit compared nothing: its error figures are null and it says why,
// instead of zeros that read as a clean result.
TEST(CornerHeightAudit, NoFinestHeightReadsNotMeasured)
{
    const TerrainECS::SurfaceHeightQuery noTerrain;
    const nlohmann::json heights = Editor::CornerHeightAudit(OneVisibleLeaf(5.0f), noTerrain);

    EXPECT_EQ(heights.at("sampled").get<uint32_t>(), 0u);
    EXPECT_EQ(heights.at("unsampled").get<uint32_t>(), 3u);
    EXPECT_TRUE(heights.at("maxAbsErrM").is_null()) << heights.dump();
    EXPECT_TRUE(heights.at("p99AbsErrM").is_null()) << heights.dump();
    EXPECT_TRUE(heights.at("over1m").is_null()) << heights.dump();
    EXPECT_TRUE(heights.at("over2m").is_null()) << heights.dump();
    ASSERT_TRUE(heights.contains("notMeasured")) << heights.dump();
    EXPECT_FALSE(heights.at("notMeasured").get<std::string>().empty());
}

// A tree that is not planar has no planar corners to compare, so the audit says so before it samples a corner.
TEST(CornerHeightAudit, NonPlanarTreeReadsNotMeasured)
{
    CBTTerrain::CBTTreeSnapshot sphere = OneVisibleLeaf(5.0f);
    sphere.DomainMode = CBTTerrain::kDomainSpherical;
    const TerrainECS::SurfaceHeightQuery noTerrain;
    const nlohmann::json heights = Editor::CornerHeightAudit(sphere, noTerrain);

    EXPECT_EQ(heights.at("unsampled").get<uint32_t>(), 0u);
    EXPECT_TRUE(heights.at("maxAbsErrM").is_null()) << heights.dump();
    EXPECT_EQ(heights.value("notMeasured", std::string{}), "the terrain is not planar") << heights.dump();
}

// With corners but none visible, the reason says that no corner is visible, not that a height is missing.
TEST(CornerHeightAudit, NoVisibleCornerReadsNotMeasured)
{
    CBTTerrain::CBTTreeSnapshot hidden = OneVisibleLeaf(5.0f);
    hidden.IndicesVisible.clear();
    hidden.VisibleCount = 0u;
    const TerrainECS::SurfaceHeightQuery noTerrain;
    const nlohmann::json heights = Editor::CornerHeightAudit(hidden, noTerrain);

    EXPECT_EQ(heights.at("unsampled").get<uint32_t>(), 0u);
    EXPECT_EQ(heights.value("notMeasured", std::string{}), "no visible corner at this pose") << heights.dump();
}

// A snapshot without corners gives nothing to compare, and the reason names the missing corners.
TEST(CornerHeightAudit, SnapshotWithoutCornersReadsNotMeasured)
{
    const TerrainECS::SurfaceHeightQuery noTerrain;
    const nlohmann::json heights = Editor::CornerHeightAudit(CBTTerrain::CBTTreeSnapshot{}, noTerrain);

    EXPECT_TRUE(heights.at("maxAbsErrM").is_null()) << heights.dump();
    EXPECT_EQ(heights.value("notMeasured", std::string{}), "the tree read back no corners") << heights.dump();
}

// A corner 3 m above the CPU height is measured: the figures are numbers and nothing says "not measured".
TEST(CornerHeightAudit, MeasuredCornersReportTheirError)
{
    TerrainECS::TerrainData flat;
    flat.Heightfield = Terrain::HeightfieldData(2u, 2u, 0.5f);
    TerrainECS::PageRequestTerrain shape;
    shape.LatticeSizeX = 100.0f;
    shape.LatticeSizeZ = 100.0f;
    shape.SamplesX = 2u;
    shape.SamplesZ = 2u;
    constexpr float kHeightScale = 10.0f; // a sample of 0.5 is 5 m
    const TerrainECS::SurfaceHeightQuery query(flat, TerrainECS::TerrainHandle{}, shape, 0.0f, kHeightScale);

    const nlohmann::json heights = Editor::CornerHeightAudit(OneVisibleLeaf(8.0f), query);

    EXPECT_EQ(heights.at("sampled").get<uint32_t>(), 3u);
    EXPECT_FLOAT_EQ(heights.at("maxAbsErrM").get<float>(), 3.0f);
    EXPECT_EQ(heights.at("over2m").get<uint32_t>(), 3u);
    EXPECT_FALSE(heights.contains("notMeasured")) << heights.dump();
}
