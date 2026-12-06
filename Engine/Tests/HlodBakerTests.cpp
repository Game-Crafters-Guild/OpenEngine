#include "Assets/HlodBaker.h"
#include "Assets/HlodCache.h"
#include "Assets/ModelAsset.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Hlod;

namespace {

// A unit triangle used as every member's geometry.
Mesh MakeBakerTriangle() {
    Mesh mesh;
    mesh.PrimitiveTopology = MeshPrimitiveTopology::Triangles;
    for (int i = 0; i < 3; ++i) {
        Vertex v;
        v.Position[0] = static_cast<float>(i);
        v.Normal[2] = 1.0f;
        v.Tangent[0] = 1.0f; v.Tangent[3] = 1.0f;
        mesh.Vertices.push_back(v);
    }
    mesh.Indices = {0, 1, 2};
    return mesh;
}

MemberInput Member(uint32 tag, float cx, float cy, float cz, uint64 meshHash,
                   const char* material) {
    MemberInput m;
    m.StableId = GUID::Derive(GUID::Null(), "hlod/bake/" + std::to_string(tag));
    m.MeshContentHash = meshHash;
    m.MaterialGuid = GUID::Derive(GUID::Null(), material);
    m.VertexCount = 3u;
    m.ChosenLod = 0u;
    m.CastsShadow = true;
    m.Position = Mathematics::WorldPosition{cx, cy, cz};
    m.LocalBounds = Mathematics::BoundingBox{{0.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}};
    return m;
}

GridConfig Config() {
    GridConfig c;
    c.CellSize = 1000.0f;
    c.MaxInstancingRatio = 4.0f;
    c.MinMembers = 8u;
    c.VbBudgetBytes = 1ull << 30;
    return c;
}

} // namespace

TEST(HlodBaker, BakesAdmittedClusterWithProxyGeometry) {
    Mesh tri = MakeBakerTriangle();
    std::vector<MemberInput> members;
    std::vector<const Mesh*> geometry;
    // 12 distinct meshes, 3 materials → admitted (r = 1).
    for (uint32 i = 0; i < 12; ++i) {
        members.push_back(Member(i, static_cast<float>(i), 0.0f, 0.0f, 0x1000 + i,
                                 ("m/" + std::to_string(i % 3)).c_str()));
        geometry.push_back(&tri);
    }

    BakeStats stats;
    HlodBakedScene scene = BakeScene(members, geometry, Config(), &stats);

    EXPECT_EQ(stats.ClusterCount, 1u);
    EXPECT_EQ(stats.AdmittedCount, 1u);
    ASSERT_EQ(scene.Clusters.size(), 1u);

    const BakedCluster& c = scene.Clusters[0];
    EXPECT_EQ(c.Members.size(), 12u);
    // 3 distinct materials → 3 proxy submeshes.
    EXPECT_EQ(c.Submeshes.size(), 3u);
    // Each material bucketed 4 members × 3 verts = 12 verts, 12 indices.
    for (const BakedSubmesh& sm : c.Submeshes) {
        EXPECT_EQ(sm.Vertices.size(), 12u);
        EXPECT_EQ(sm.Indices.size(), 12u);
    }
    EXPECT_NE(scene.Key.SourceHash, 0u);
    EXPECT_EQ(scene.Key.ConfigHash, ComputeHlodConfigHash(Config()));
}

TEST(HlodBaker, HighInstancingClusterProducesNoProxy) {
    Mesh tri = MakeBakerTriangle();
    std::vector<MemberInput> members;
    std::vector<const Mesh*> geometry;
    for (uint32 i = 0; i < 20; ++i) {
        members.push_back(Member(i, 1.0f, 0.0f, 0.0f, 0xAAAA, "m/shared")); // one mesh
        geometry.push_back(&tri);
    }
    BakeStats stats;
    HlodBakedScene scene = BakeScene(members, geometry, Config(), &stats);
    EXPECT_EQ(stats.SkippedHighInstancing, 1u);
    EXPECT_EQ(stats.AdmittedCount, 0u);
    EXPECT_TRUE(scene.Clusters.empty());
}

TEST(HlodBaker, InvalidOwnLevelColourRejectsEntireClusterBeforePublication) {
    Mesh bad = MakeBakerTriangle();
    bad.Color0.assign(12, 1.0f);
    bad.ExtraLODVertices = {bad.Vertices};
    bad.ExtraLODs = {{0, 1, 2}};
    bad.ExtraLODColor0 = {Vector<float>(11, 0.25f)};
    bad.AuthoredLODs = true;
    Mesh sibling = MakeBakerTriangle();
    std::vector<MemberInput> members{Member(0, 50, 50, 50, 1, "bad"), Member(1, 52, 50, 50, 2, "good")};
    members[0].ChosenLod = 1;
    std::vector<const Mesh*> geometry{&bad, &sibling};
    auto config = Config(); config.MinMembers = 2;
    BakeStats stats;
    auto rejected = BakeScene(members, geometry, config, &stats);
    EXPECT_EQ(stats.ClusterCount, 1u);
    EXPECT_EQ(stats.AdmittedCount, 0u);
    EXPECT_EQ(stats.ProxyVertexBytes, 0u);
    EXPECT_TRUE(rejected.Clusters.empty()) << "Neither an empty nor a partial proxy may replace both originals";
    EXPECT_EQ(rejected.Key.SourceHash, 0u);

    // Same cluster and admission inputs with repaired data must actually bake.
    bad.ExtraLODColor0[0].push_back(0.25f);
    auto accepted = BakeScene(members, geometry, config, &stats);
    ASSERT_EQ(accepted.Clusters.size(), 1u);
    EXPECT_EQ(stats.AdmittedCount, 1u);
    ASSERT_EQ(accepted.Clusters[0].Submeshes.size(), 2u);
    bool found = false;
    for (const auto& submesh : accepted.Clusters[0].Submeshes)
        if (submesh.MaterialGuid == members[0].MaterialGuid) {
            found = true;
            EXPECT_EQ(submesh.Color0, bad.ExtraLODColor0[0]);
        }
    EXPECT_TRUE(found);
    EXPECT_NE(accepted.Key.SourceHash, 0u);
}

TEST(HlodBaker, ClusterRelativeBakePreservesSmallVertexMagnitude) {
    Mesh tri = MakeBakerTriangle();
    std::vector<MemberInput> members;
    std::vector<const Mesh*> geometry;
    // Members far from origin (~10000): cluster-relative bake must keep baked
    // vertices near the cluster center, not at 10000.
    for (uint32 i = 0; i < 10; ++i) {
        members.push_back(Member(i, 10000.0f + static_cast<float>(i), 0.0f, 0.0f,
                                 0x1000 + i, ("m/" + std::to_string(i)).c_str()));
        geometry.push_back(&tri);
    }
    HlodBakedScene scene = BakeScene(members, geometry, Config(), nullptr);
    ASSERT_EQ(scene.Clusters.size(), 1u);
    const BakedCluster& c = scene.Clusters[0];
    // Cluster center is ~10004.5; baked vertices must be within a cell of it.
    for (const BakedSubmesh& sm : c.Submeshes)
        for (const Vertex& v : sm.Vertices)
            EXPECT_LT(std::abs(v.Position[0]), 100.0f);
    // The proxy origin (SphereCenter) carries the world offset.
    EXPECT_GT(c.SphereCenter.x, 9000.0f);
}

TEST(HlodBaker, FullBakeWriteReadRoundTrip) {
    Mesh tri = MakeBakerTriangle();
    std::vector<MemberInput> members;
    std::vector<const Mesh*> geometry;
    for (uint32 i = 0; i < 12; ++i) {
        members.push_back(Member(i, static_cast<float>(i), 0.0f, 0.0f, 0x1000 + i,
                                 ("m/" + std::to_string(i % 2)).c_str()));
        geometry.push_back(&tri);
    }
    HlodBakedScene scene = BakeScene(members, geometry, Config(), nullptr);

    const auto file = std::filesystem::temp_directory_path() / "hlod_baker_roundtrip.gehlod";
    ASSERT_TRUE(WriteHlodCache(file, scene));
    const uint64 configHash = scene.Key.ConfigHash;
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(file, &configHash, loaded), HlodCacheStatus::Hit);
    EXPECT_EQ(loaded.Key.SourceHash, scene.Key.SourceHash);
    ASSERT_EQ(loaded.Clusters.size(), 1u);
    EXPECT_EQ(loaded.Clusters[0].Submeshes.size(), 2u);
    EXPECT_EQ(loaded.Clusters[0].ClusterSourceHash, scene.Clusters[0].ClusterSourceHash);
    std::error_code ec;
    std::filesystem::remove(file, ec);
}

// 300 km out, a proxy vertex placed at its cluster's anchor plus its frame center lands within 0.25 mm of
// the member vertex it bakes; a 32-bit world bake is off by up to 15.6 mm per axis there.
TEST(HlodBaker, FarClusterBakesWithinAQuarterMillimeter) {
    Mesh tri = MakeBakerTriangle();
    std::vector<MemberInput> members;
    std::vector<const Mesh*> geometry;
    std::vector<Mathematics::WorldPosition> exact;
    for (uint32 i = 0; i < 10; ++i) {
        members.push_back(Member(i, 0.0f, 0.0f, 0.0f, 0x1000 + i, ("m/" + std::to_string(i)).c_str()));
        members.back().Position = Mathematics::WorldPosition{300000.012 + 3.0 * i, 2.0, 299999.987};
        geometry.push_back(&tri);
        for (const Vertex& v : tri.Vertices)
            exact.push_back(members.back().Position + Mathematics::Vector3{v.Position[0], v.Position[1], v.Position[2]});
    }
    HlodBakedScene scene = BakeScene(members, geometry, Config(), nullptr);
    ASSERT_EQ(scene.Clusters.size(), 1u);
    const BakedCluster& c = scene.Clusters[0];
    const Mathematics::WorldPosition proxy = Mathematics::WorldPosition::FromSector(c.AnchorSector, c.SphereCenter);
    double worst = 0.0;
    for (const BakedSubmesh& sm : c.Submeshes) {
        for (const Vertex& v : sm.Vertices) {
            const Mathematics::WorldPosition drawn =
                proxy + Mathematics::Vector3{v.Position[0], v.Position[1], v.Position[2]};
            double nearest = 1.0e30;
            for (const Mathematics::WorldPosition& e : exact)
                nearest = std::min(nearest, drawn.ExactOffsetFrom(e).Length());
            worst = std::max(worst, nearest);
        }
    }
    EXPECT_LT(worst, 0.00025) << "a baked vertex 300 km out is " << worst * 1000.0 << " mm from its member";
}

// Within 16,384 m of the origin the anchor is 0: the cluster center and each member's transform are the
// 32-bit world values, bit for bit.
TEST(HlodBaker, NearOriginBakeKeepsThirtyTwoBitWorldValues) {
    Mesh tri = MakeBakerTriangle();
    std::vector<MemberInput> members;
    std::vector<const Mesh*> geometry;
    for (uint32 i = 0; i < 10; ++i) {
        members.push_back(Member(i, 0.0f, 0.0f, 0.0f, 0x1000 + i, ("m/" + std::to_string(i)).c_str()));
        members.back().Position = Mathematics::WorldPosition{1234.567 + 3.3 * i, 7.25, -8765.4321};
        geometry.push_back(&tri);
    }
    // The 32-bit world reference: each member's float translation and its float bounds union.
    Mathematics::AABB bounds = Mathematics::AABB::Empty();
    for (const MemberInput& m : members) {
        const Mathematics::Vector3 world = m.Position - Mathematics::WorldPosition{};
        bounds.Expand(Mathematics::AABB{world - Mathematics::Vector3{0.5f, 0.5f, 0.5f},
                                        world + Mathematics::Vector3{0.5f, 0.5f, 0.5f}});
    }
    const Mathematics::Vector3 center = (bounds.min + bounds.max) * 0.5f;

    HlodBakedScene scene = BakeScene(members, geometry, Config(), nullptr);
    ASSERT_EQ(scene.Clusters.size(), 1u);
    const BakedCluster& c = scene.Clusters[0];
    EXPECT_EQ(c.AnchorSector.x, 0);
    EXPECT_EQ(c.AnchorSector.y, 0);
    EXPECT_EQ(c.AnchorSector.z, 0);
    EXPECT_EQ(std::bit_cast<uint32>(c.SphereCenter.x), std::bit_cast<uint32>(center.x));
    EXPECT_EQ(std::bit_cast<uint32>(c.SphereCenter.y), std::bit_cast<uint32>(center.y));
    EXPECT_EQ(std::bit_cast<uint32>(c.SphereCenter.z), std::bit_cast<uint32>(center.z));
    ASSERT_EQ(c.Members.size(), members.size());
    for (size_t i = 0; i < members.size(); ++i) {
        const Mathematics::Vector3 world = members[i].Position - Mathematics::WorldPosition{};
        EXPECT_EQ(std::bit_cast<uint32>(c.Members[i].Transform[3][0]), std::bit_cast<uint32>(world.x - center.x));
        EXPECT_EQ(std::bit_cast<uint32>(c.Members[i].Transform[3][1]), std::bit_cast<uint32>(world.y - center.y));
        EXPECT_EQ(std::bit_cast<uint32>(c.Members[i].Transform[3][2]), std::bit_cast<uint32>(world.z - center.z));
    }
}
