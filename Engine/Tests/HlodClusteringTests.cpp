#include "Assets/HlodClustering.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <random>

using namespace GameEngine;
using namespace GameEngine::Hlod;

namespace {

// A member centered at (cx,cy,cz) with a cube AABB of the given full extent.
// StableId is derived from `tag` so tests can identify members after a permute.
MemberInput MakeMember(uint32 tag, float cx, float cy, float cz, float extent) {
    MemberInput m;
    m.StableId = GUID::Derive(GUID::Null(), "hlod/test/member/" + std::to_string(tag));
    m.MeshContentHash = 0x1000u + tag;
    const float h = extent * 0.5f;
    m.Position = Mathematics::WorldPosition{cx, cy, cz};
    m.LocalBounds = Mathematics::BoundingBox{{0.0f, 0.0f, 0.0f}, {h, h, h}};
    return m;
}

// A unit cube member at an exact world position.
MemberInput MemberAt(uint32 tag, const Mathematics::WorldPosition& position) {
    MemberInput member = MakeMember(tag, 0.0f, 0.0f, 0.0f, 1.0f);
    member.Position = position;
    return member;
}

GridConfig DefaultConfig(float cellSize = 10.0f) {
    GridConfig c;
    c.CellSize = cellSize;
    return c;
}

const Cluster* FindClusterByCell(const ClusterTable& t, CellCoord cell) {
    for (const Cluster& c : t.Clusters)
        if (c.Cell == cell)
            return &c;
    return nullptr;
}

} // namespace

TEST(HlodClustering, SingleMemberFormsOneCluster) {
    MemberInput members[] = {MakeMember(0, 3.0f, 0.0f, 3.0f, 2.0f)};
    ClusterTable t = BuildClusters(members, DefaultConfig());
    ASSERT_EQ(t.Clusters.size(), 1u);
    EXPECT_TRUE(t.OversizedMembers.empty());
    EXPECT_EQ(t.Clusters[0].MemberIndices.size(), 1u);
    EXPECT_EQ(t.Clusters[0].MemberIndices[0], 0u);
    EXPECT_EQ((t.Clusters[0].Cell), (CellCoord{0, 0, 0}));
}

// Members in one cell on different layers never share a proxy: a shared proxy would draw a layer-2 member
// in a view that draws only layer 0. Each cluster carries its members' layers.
TEST(HlodClustering, MembersInOneCellOnDifferentLayersFormTwoClusters) {
    MemberInput members[] = {
        MakeMember(0, 1.0f, 1.0f, 1.0f, 1.0f),
        MakeMember(1, 8.0f, 8.0f, 8.0f, 1.0f),
        MakeMember(2, 5.0f, 5.0f, 5.0f, 1.0f),
    };
    members[1].RenderLayers = Rendering::RenderLayerMask::FromLayer(2);
    ClusterTable t = BuildClusters(members, DefaultConfig());
    ASSERT_EQ(t.Clusters.size(), 2u);
    for (const Cluster& c : t.Clusters) {
        EXPECT_EQ((c.Cell), (CellCoord{0, 0, 0}));
        for (uint32 mi : c.MemberIndices)
            EXPECT_EQ(members[mi].RenderLayers, c.RenderLayers) << "member " << mi;
    }
    EXPECT_EQ(t.Clusters[0].RenderLayers, Rendering::RenderLayerMask::Default());
    EXPECT_EQ(t.Clusters[0].MemberIndices, (std::vector<uint32>{0u, 2u}));
    EXPECT_EQ(t.Clusters[1].RenderLayers, Rendering::RenderLayerMask::FromLayer(2));
    EXPECT_EQ(t.Clusters[1].MemberIndices, (std::vector<uint32>{1u}));
}

TEST(HlodClustering, MembersInSameCellCluster) {
    // Both centers within cell (0,0,0) of a 10-unit grid.
    MemberInput members[] = {
        MakeMember(0, 1.0f, 1.0f, 1.0f, 1.0f),
        MakeMember(1, 8.0f, 8.0f, 8.0f, 1.0f),
    };
    ClusterTable t = BuildClusters(members, DefaultConfig());
    ASSERT_EQ(t.Clusters.size(), 1u);
    EXPECT_EQ(t.Clusters[0].MemberIndices.size(), 2u);
    EXPECT_EQ(t.Clusters[0].MemberIndices[0], 0u);
    EXPECT_EQ(t.Clusters[0].MemberIndices[1], 1u);
}

TEST(HlodClustering, MembersInDifferentCellsSeparate) {
    MemberInput members[] = {
        MakeMember(0, 1.0f, 0.0f, 1.0f, 1.0f),   // cell (0,0,0)
        MakeMember(1, 25.0f, 0.0f, 1.0f, 1.0f),  // cell (2,0,0)
        MakeMember(2, 1.0f, 0.0f, 25.0f, 1.0f),  // cell (0,0,2)
    };
    ClusterTable t = BuildClusters(members, DefaultConfig());
    ASSERT_EQ(t.Clusters.size(), 3u);
    // Ascending cell-coord order: (0,0,0), (0,0,2), (2,0,0).
    EXPECT_EQ((t.Clusters[0].Cell), (CellCoord{0, 0, 0}));
    EXPECT_EQ((t.Clusters[1].Cell), (CellCoord{0, 0, 2}));
    EXPECT_EQ((t.Clusters[2].Cell), (CellCoord{2, 0, 0}));
}

TEST(HlodClustering, OwnerByAabbCenterNotCorner) {
    // Center at 11 (cell 1), but the AABB straddles the 10-unit boundary
    // (min 9 in cell 0). Single-owner must place it in cell 1 (the center),
    // not cell 0 (a corner).
    MemberInput members[] = {MakeMember(0, 11.0f, 5.0f, 5.0f, 4.0f)};
    ClusterTable t = BuildClusters(members, DefaultConfig());
    ASSERT_EQ(t.Clusters.size(), 1u);
    EXPECT_EQ((t.Clusters[0].Cell), (CellCoord{1, 0, 0}));
}

TEST(HlodClustering, OversizedMemberExcluded) {
    MemberInput members[] = {
        MakeMember(0, 5.0f, 5.0f, 5.0f, 2.0f),   // fits
        MakeMember(1, 50.0f, 5.0f, 5.0f, 12.0f), // extent 12 > cell 10 → oversized
    };
    ClusterTable t = BuildClusters(members, DefaultConfig());
    ASSERT_EQ(t.Clusters.size(), 1u);
    EXPECT_EQ(t.Clusters[0].MemberIndices[0], 0u);
    ASSERT_EQ(t.OversizedMembers.size(), 1u);
    EXPECT_EQ(t.OversizedMembers[0], 1u);
}

TEST(HlodClustering, NegativeCoordinatesNoSeamAtOrigin) {
    MemberInput members[] = {
        MakeMember(0, -1.0f, 0.0f, 0.0f, 1.0f),  // cell (-1,0,0)
        MakeMember(1, -11.0f, 0.0f, 0.0f, 1.0f), // cell (-2,0,0)
        MakeMember(2, 1.0f, 0.0f, 0.0f, 1.0f),   // cell (0,0,0)
    };
    ClusterTable t = BuildClusters(members, DefaultConfig());
    ASSERT_EQ(t.Clusters.size(), 3u);
    EXPECT_EQ((t.Clusters[0].Cell), (CellCoord{-2, 0, 0}));
    EXPECT_EQ((t.Clusters[1].Cell), (CellCoord{-1, 0, 0}));
    EXPECT_EQ((t.Clusters[2].Cell), (CellCoord{0, 0, 0}));
}

TEST(HlodClustering, ClusterBoundsAndSphere) {
    // Two members spanning x [0..10], centered so the union AABB is [0,0,0]..[10,2,2].
    MemberInput members[] = {
        MakeMember(0, 1.0f, 1.0f, 1.0f, 2.0f),  // [0..2]^3
        MakeMember(1, 9.0f, 1.0f, 1.0f, 2.0f),  // [8..10] x, [0..2] y,z
    };
    ClusterTable t = BuildClusters(members, DefaultConfig());
    ASSERT_EQ(t.Clusters.size(), 1u);
    const Cluster& c = t.Clusters[0];
    EXPECT_FLOAT_EQ(c.BoundsMin.x, 0.0f);
    EXPECT_FLOAT_EQ(c.BoundsMax.x, 10.0f);
    EXPECT_FLOAT_EQ(c.BoundsMin.y, 0.0f);
    EXPECT_FLOAT_EQ(c.BoundsMax.y, 2.0f);
    EXPECT_FLOAT_EQ(c.SphereCenter.x, 5.0f);
    EXPECT_FLOAT_EQ(c.SphereCenter.y, 1.0f);
    // Half-diagonal of a 10x2x2 box: sqrt(5^2 + 1^2 + 1^2).
    EXPECT_NEAR(c.SphereRadius, std::sqrt(25.0f + 1.0f + 1.0f), 1e-4f);
}

TEST(HlodClustering, DeterministicUnderPermutation) {
    std::vector<MemberInput> members;
    for (uint32 i = 0; i < 40; ++i) {
        const float cx = static_cast<float>((i % 7) * 13);
        const float cy = static_cast<float>(((i / 7) % 3) * 13);
        const float cz = static_cast<float>((i * 5) % 40);
        members.push_back(MakeMember(i, cx, cy, cz, 2.0f));
    }

    ClusterTable a = BuildClusters(members, DefaultConfig());

    std::vector<MemberInput> shuffled = members;
    std::mt19937 rng(12345);
    std::shuffle(shuffled.begin(), shuffled.end(), rng);
    ClusterTable b = BuildClusters(shuffled, DefaultConfig());

    // Same set of occupied cells, same ascending order.
    ASSERT_EQ(a.Clusters.size(), b.Clusters.size());
    for (size_t i = 0; i < a.Clusters.size(); ++i)
        EXPECT_EQ(a.Clusters[i].Cell, b.Clusters[i].Cell);

    // Same member StableId set per cell regardless of input order.
    for (const Cluster& ca : a.Clusters) {
        const Cluster* cb = FindClusterByCell(b, ca.Cell);
        ASSERT_NE(cb, nullptr);
        std::vector<GUID> idsA, idsB;
        for (uint32 mi : ca.MemberIndices) idsA.push_back(members[mi].StableId);
        for (uint32 mi : cb->MemberIndices) idsB.push_back(shuffled[mi].StableId);
        std::sort(idsA.begin(), idsA.end());
        std::sort(idsB.begin(), idsB.end());
        EXPECT_EQ(idsA, idsB);
    }
}

TEST(HlodClustering, EmptyOnNonPositiveCellSize) {
    MemberInput members[] = {MakeMember(0, 1.0f, 1.0f, 1.0f, 1.0f)};
    EXPECT_TRUE(BuildClusters(members, DefaultConfig(0.0f)).Clusters.empty());
    EXPECT_TRUE(BuildClusters(members, DefaultConfig(-5.0f)).Clusters.empty());
}

TEST(HlodClustering, MemberIndicesAscendingWithinCluster) {
    // Interleave two cells so within-cluster member indices are non-contiguous
    // but must still be ascending.
    MemberInput members[] = {
        MakeMember(0, 1.0f, 0.0f, 0.0f, 1.0f),   // cell A
        MakeMember(1, 25.0f, 0.0f, 0.0f, 1.0f),  // cell B
        MakeMember(2, 2.0f, 0.0f, 0.0f, 1.0f),   // cell A
        MakeMember(3, 26.0f, 0.0f, 0.0f, 1.0f),  // cell B
    };
    ClusterTable t = BuildClusters(members, DefaultConfig());
    ASSERT_EQ(t.Clusters.size(), 2u);
    const Cluster* a = FindClusterByCell(t, CellCoord{0, 0, 0});
    const Cluster* b = FindClusterByCell(t, CellCoord{2, 0, 0});
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(a->MemberIndices, (std::vector<uint32>{0u, 2u}));
    EXPECT_EQ(b->MemberIndices, (std::vector<uint32>{1u, 3u}));
}

// 300 km out a cluster builds in the frame of its cell's sector: its center is a small frame value, and the
// anchor plus that value is the members' exact center.
TEST(HlodClustering, FarClusterBuildsInTheFrameOfItsCell) {
    const Mathematics::WorldPosition p{300000.012, 2.0, 299999.987};
    MemberInput members[] = {MemberAt(0, p)};
    ClusterTable t = BuildClusters(members, DefaultConfig(64.0f));
    ASSERT_EQ(t.Clusters.size(), 1u);
    const Cluster& c = t.Clusters[0];
    EXPECT_EQ(c.AnchorSector.x, 293);
    EXPECT_EQ(c.AnchorSector.y, 0);
    EXPECT_EQ(c.AnchorSector.z, 293);
    const Mathematics::Vector3F64 error =
        Mathematics::WorldPosition::FromSector(c.AnchorSector, c.SphereCenter).ExactOffsetFrom(p);
    EXPECT_LT(error.Length(), 1.0e-4) << "the composed center is " << error.Length() * 1000.0 << " mm off";
}

// The cell comes from the exact center: 299,999.99 m is in cell 29,999 of a 10 m grid, though its
// 32-bit value 300,000.0 is on the next cell's face.
TEST(HlodClustering, CellComesFromTheExactCenter) {
    MemberInput members[] = {MemberAt(0, Mathematics::WorldPosition{299999.99, 0.5, 0.5})};
    ClusterTable t = BuildClusters(members, DefaultConfig(10.0f));
    ASSERT_EQ(t.Clusters.size(), 1u);
    EXPECT_EQ(t.Clusters[0].Cell.X, 29999);
}

// A cell that reaches into the band keeps the anchor 0, so its members keep their 32-bit world values, though
// the cell's center (16,392 m) is past the band.
TEST(HlodClustering, CellReachingIntoTheBandKeepsTheAnchorZero) {
    GridConfig config = DefaultConfig(64.0f);
    config.GridOrigin = Mathematics::WorldPosition{40.0, 0.0, 0.0};
    MemberInput members[] = {MemberAt(0, Mathematics::WorldPosition{16370.25, 0.5, 0.5})};
    ClusterTable t = BuildClusters(members, config);
    ASSERT_EQ(t.Clusters.size(), 1u);
    EXPECT_EQ(t.Clusters[0].AnchorSector.x, 0);
    EXPECT_EQ(t.Clusters[0].SphereCenter.x, 16370.25f);
}
