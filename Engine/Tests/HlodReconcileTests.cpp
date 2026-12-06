// HLOD scene reconciliation (design v0.2 §3.3 / F6, §3.4 stale->members). Maps
// baked cluster members (stable GUID) to live entities and flags clusters whose
// members vanished or whose live source hash drifted (material/mesh reassign or
// member move) as stale -> members-only fallback.

#include "Assets/HlodReconcile.h"
#include "Assets/HlodCache.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Hlod;

namespace {

GUID MemberGuid(int i) { return GUID::Derive(GUID::Null(), "member/" + std::to_string(i)); }
GUID MatGuid(int i) { return GUID::Derive(GUID::Null(), "mat/" + std::to_string(i)); }

GameEngine::ECS::EntityHandle Handle(uint32 bits) {
    return GameEngine::ECS::EntityHandle::FromBits(bits);
}

constexpr Mathematics::WorldPosition kNearFirst{100.0, 0.0, 0.0};

// Member `index` of a cluster whose first member is at `first`: at first + (index, 0, 0).
MemberInput MakeMember(int index, const Mathematics::WorldPosition& first) {
    MemberInput member;
    member.StableId = MemberGuid(index);
    member.MaterialGuid = MatGuid(index % 2);
    member.MeshContentHash = 0x1000u + index;
    member.MeshHandleKey = 0x2000u + index;
    member.ChosenLod = 3u;
    member.Position = Mathematics::WorldPosition{first.X + index, first.Y, first.Z};
    return member;
}

// A baked cluster of `count` members from `first` along +X, in the frame of
// `anchorSector`, its center at the first member. The bake's own record builder
// makes the member records.
BakedCluster MakeCluster(int count, const Mathematics::WorldPosition& first,
                         const Mathematics::Vector3Int& anchorSector = {}) {
    BakedCluster bc;
    bc.AnchorSector = anchorSector;
    bc.SphereCenter = first - Mathematics::WorldPosition::FromSector(anchorSector, Mathematics::Vector3{});
    bc.SphereRadius = 32.0f;
    for (int i = 0; i < count; ++i)
        bc.Members.push_back(MakeBakedMemberRef(MakeMember(i, first), bc.AnchorSector, bc.SphereCenter));
    bc.ClusterSourceHash = ComputeClusterSourceHash(bc.AnchorSector, bc.Members);
    return bc;
}

// The live index of an unedited scene: member i is where the bake saw it.
LiveMemberIndex LiveIndex(int count, const Mathematics::WorldPosition& first) {
    LiveMemberIndex live;
    for (int i = 0; i < count; ++i)
        live[MemberGuid(i)] = LiveMemberState{Handle(50u + i), MakeMember(i, first)};
    return live;
}

} // namespace

TEST(HlodReconcile, AllMembersResolvedNotStale) {
    HlodBakedScene scene;
    scene.Clusters.push_back(MakeCluster(4, kNearFirst));

    LiveMemberIndex live = LiveIndex(4, kNearFirst);

    ReconcileResult r = ReconcileBakedScene(scene, live);
    ASSERT_EQ(r.Clusters.size(), 1u);
    EXPECT_EQ(r.Clusters[0].Members.size(), 4u);
    EXPECT_EQ(r.Clusters[0].MissingMembers, 0u);
    EXPECT_FALSE(r.Clusters[0].Stale);
    EXPECT_EQ(r.StaleClusters, 0u);
    EXPECT_EQ(r.Clusters[0].Members[0], Handle(50u));
    EXPECT_EQ(r.Clusters[0].SphereCenter, kNearFirst);
}

TEST(HlodReconcile, MissingMemberMarksClusterStale) {
    HlodBakedScene scene;
    scene.Clusters.push_back(MakeCluster(4, kNearFirst));

    LiveMemberIndex live = LiveIndex(4, kNearFirst);
    // Drop member 2 (e.g. deleted from the scene).
    live.erase(MemberGuid(2));

    ReconcileResult r = ReconcileBakedScene(scene, live);
    ASSERT_EQ(r.Clusters.size(), 1u);
    EXPECT_EQ(r.Clusters[0].Members.size(), 3u);
    EXPECT_EQ(r.Clusters[0].MissingMembers, 1u);
    EXPECT_TRUE(r.Clusters[0].Stale);
    EXPECT_EQ(r.StaleClusters, 1u);
    EXPECT_EQ(r.TotalMissingMembers, 1u);
}

TEST(HlodReconcile, MaterialReassignmentMarksClusterStale) {
    HlodBakedScene scene;
    scene.Clusters.push_back(MakeCluster(4, kNearFirst));

    LiveMemberIndex live = LiveIndex(4, kNearFirst);
    // Reassign member 1's material (different GUID, same mesh) -> C3 stale.
    live[MemberGuid(1)].Member.MaterialGuid = MatGuid(99);

    ReconcileResult r = ReconcileBakedScene(scene, live);
    ASSERT_EQ(r.Clusters.size(), 1u);
    EXPECT_EQ(r.Clusters[0].MissingMembers, 0u); // all resolved
    EXPECT_TRUE(r.Clusters[0].Stale) << "material reassignment must perturb the cluster hash";
}

TEST(HlodReconcile, MemberLayerEditMarksClusterStale) {
    HlodBakedScene scene;
    scene.Clusters.push_back(MakeCluster(4, kNearFirst));

    LiveMemberIndex live = LiveIndex(4, kNearFirst);
    // Move member 2 to another render layer: the proxy would draw it in the wrong views -> stale.
    live[MemberGuid(2)].Member.RenderLayers = Rendering::RenderLayerMask::FromLayer(4);

    ReconcileResult r = ReconcileBakedScene(scene, live);
    ASSERT_EQ(r.Clusters.size(), 1u);
    EXPECT_EQ(r.Clusters[0].MissingMembers, 0u);
    EXPECT_TRUE(r.Clusters[0].Stale) << "a layer edit must perturb the cluster hash";
}

TEST(HlodReconcile, MemberMoveMarksClusterStale) {
    HlodBakedScene scene;
    scene.Clusters.push_back(MakeCluster(4, kNearFirst));

    LiveMemberIndex live = LiveIndex(4, kNearFirst);
    // Move member 3 in world space -> its frame transform differs -> stale.
    live[MemberGuid(3)].Member.Position.Y += 5.0;

    ReconcileResult r = ReconcileBakedScene(scene, live);
    EXPECT_EQ(r.Clusters[0].MissingMembers, 0u);
    EXPECT_TRUE(r.Clusters[0].Stale) << "a member move must perturb the cluster hash";
}

// 300 km out, in the frame of sector (293, 0, 293): a 10 mm move changes the cluster key, which a 32-bit
// world transform (step 31.25 mm) cannot hold.
TEST(HlodReconcile, FarMemberMovedTenMillimetersMarksClusterStale) {
    const Mathematics::WorldPosition first{300000.0, 2.0, 300000.0};
    HlodBakedScene scene;
    scene.Clusters.push_back(MakeCluster(4, first, Mathematics::Vector3Int(293, 0, 293)));

    LiveMemberIndex live = LiveIndex(4, first);
    EXPECT_FALSE(ReconcileBakedScene(scene, live).Clusters[0].Stale) << "an unedited far cluster read as stale";
    live[MemberGuid(0)].Member.Position.X += 0.010;
    EXPECT_TRUE(ReconcileBakedScene(scene, live).Clusters[0].Stale) << "a 10 mm move at 300 km kept the key";
}

// A move under the stored precision (1/4096 m) keeps the key, so the cache does not flap.
TEST(HlodReconcile, FarMemberMovedUnderTheStoredPrecisionStaysFresh) {
    const Mathematics::WorldPosition first{300000.0, 2.0, 300000.0};
    HlodBakedScene scene;
    scene.Clusters.push_back(MakeCluster(4, first, Mathematics::Vector3Int(293, 0, 293)));

    LiveMemberIndex live = LiveIndex(4, first);
    live[MemberGuid(0)].Member.Position.X += 1.0e-6;
    EXPECT_FALSE(ReconcileBakedScene(scene, live).Clusters[0].Stale);
}
