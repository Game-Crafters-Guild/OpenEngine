// Tests for MeshPoolGroupPlan: geometry-bind identity grouping for opaque draw
// consolidation. Meshes sharing {vertex-flags bucket, stream pools, index pool,
// index type, topology} must share a group id; any bind-relevant difference
// must split; ids must be append-only across Refresh calls (the consumer-vs-
// snapshot stability contract). A Refresh keeps the last walk's result while its
// inputs are equal, and that result equals a walk of the registry now.

#include <gtest/gtest.h>

#include "Engine/Rendering/MeshPoolGroupPlan.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Assets/ModelAsset.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUScene.h"

#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <array>
#include <latch>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace GameEngine::Rendering
{
// Walks the registry whatever the plan's inputs: what a Refresh that keeps no result publishes.
struct MeshPoolGroupPlanTestAccess
{
    static void Walk(MeshPoolGroupPlan& plan, const MeshGPURegistry& registry, uint32_t meshTableCount)
    {
        plan.Walk(registry, meshTableCount);
    }
};
} // namespace GameEngine::Rendering

namespace
{

// The kept result of `kept` equals, field for field, the result of a walk of the same plan now.
void ExpectKeptEqualsAWalk(const MeshPoolGroupPlan& kept, const MeshGPURegistry& registry, uint32_t meshTableCount,
                           const std::string& step)
{
    MeshPoolGroupPlan walked = kept;
    MeshPoolGroupPlanTestAccess::Walk(walked, registry, meshTableCount);
    EXPECT_TRUE(std::ranges::equal(kept.MeshToGroupSpan(), walked.MeshToGroupSpan())) << step;
    EXPECT_TRUE(std::ranges::equal(kept.MeshToOrderedSpan(), walked.MeshToOrderedSpan())) << step;
    EXPECT_TRUE(std::ranges::equal(kept.OrderedToGroupSpan(), walked.OrderedToGroupSpan())) << step;
    EXPECT_EQ(kept.GroupCount(), walked.GroupCount()) << step;
    EXPECT_EQ(kept.LiveGroupCount(), walked.LiveGroupCount()) << step;
    EXPECT_EQ(kept.ResidencyStats().SkippedNonResident, walked.ResidencyStats().SkippedNonResident) << step;
}

class MeshPoolGroupPlanTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Scene = std::make_unique<GPUScene>(m_Device.get());
        ASSERT_TRUE(m_Scene->Initialize(64u, 16u));
        m_Registry.Initialize(m_Device.get());
        m_Registry.SetGPUScene(m_Scene.get());
    }

    void TearDown() override
    {
        m_Registry.Shutdown();
        if (m_Scene)
            m_Scene->Shutdown();
        m_Scene.reset();
        if (m_Device)
            m_Device->Shutdown();
    }

    // Minimal triangle mesh; the optional streams control the registry bucket. `xOffset` changes the
    // content and keeps the format.
    Mesh MakeTriangle(bool withColor, bool wideIndices, float xOffset = 0.0f)
    {
        Mesh m{};
        m.Name = "PlanTriangle";
        Vertex v0{}, v1{}, v2{};
        v0.Position[0] = xOffset;
        v0.Position[1] = 1.0f;
        v1.Position[0] = xOffset - 1.0f;
        v1.Position[1] = -1.0f;
        v2.Position[0] = xOffset + 1.0f;
        v2.Position[1] = -1.0f;
        v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
        m.Vertices = {v0, v1, v2};
        m.Indices = {0u, 1u, 2u};
        if (wideIndices)
        {
            // Force a vertex count past 65535 so the upload picks uint32
            // indices (a distinct index pool + index type).
            m.Vertices.resize(70000, v2);
            m.Indices = {0u, 1u, 69999u};
        }
        if (withColor)
            m.Color0.resize(m.Vertices.size() * 4, 1.0f);
        m.MinBounds[0] = xOffset - 1.0f; m.MinBounds[1] = -1.0f; m.MinBounds[2] = 0.0f;
        m.MaxBounds[0] = xOffset + 1.0f; m.MaxBounds[1] = 1.0f;  m.MaxBounds[2] = 0.0f;
        return m;
    }

    MeshGPUKey Key(uint32_t submesh) const
    {
        MeshGPUKey key{};
        key.assetGuid = m_Guid;
        key.submeshIndex = submesh;
        return key;
    }

    uint32_t RegisterMesh(uint32_t submesh, const Mesh& mesh)
    {
        const MeshGPUHandle handle = m_Registry.RegisterSubmesh(Key(submesh), mesh);
        const MeshGPUEntry* entry = m_Registry.Find(handle);
        EXPECT_NE(entry, nullptr);
        return entry ? entry->gpuMeshIndex : ~0u;
    }

    uint32_t MeshTableCount() const
    {
        return static_cast<uint32_t>(m_Scene->GetMeshes().size());
    }

    // A frame refreshes the plan twice: for the world scatter, then for the occlusion recovery scatter.
    void RefreshAsAFrameDoes(MeshPoolGroupPlan& plan, uint32_t meshTableCount)
    {
        plan.Refresh(m_Registry, meshTableCount);
        plan.Refresh(m_Registry, meshTableCount);
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<GPUScene> m_Scene;
    MeshGPURegistry m_Registry;
    GUID m_Guid = GUID::Generate();
};

TEST_F(MeshPoolGroupPlanTest, SameBucketAndPoolsShareOneGroup)
{
    const uint32_t meshA = RegisterMesh(0, MakeTriangle(false, false));
    const uint32_t meshB = RegisterMesh(1, MakeTriangle(false, false));
    ASSERT_NE(meshA, ~0u);
    ASSERT_NE(meshB, ~0u);

    MeshPoolGroupPlan plan;
    plan.Refresh(m_Registry, MeshTableCount());

    EXPECT_EQ(plan.GroupOf(meshA), plan.GroupOf(meshB));
    EXPECT_NE(plan.GroupOf(meshA), MeshPoolGroupPlan::kAbsentGroup);
    EXPECT_EQ(plan.LiveGroupCount(), 1u);
}

TEST_F(MeshPoolGroupPlanTest, DifferentVertexFlagBucketsSplitGroups)
{
    const uint32_t meshA = RegisterMesh(0, MakeTriangle(false, false));
    const uint32_t meshB = RegisterMesh(1, MakeTriangle(true, false));
    ASSERT_NE(meshA, ~0u);
    ASSERT_NE(meshB, ~0u);

    MeshPoolGroupPlan plan;
    plan.Refresh(m_Registry, MeshTableCount());

    EXPECT_NE(plan.GroupOf(meshA), plan.GroupOf(meshB));
    EXPECT_EQ(plan.LiveGroupCount(), 2u);
}

TEST_F(MeshPoolGroupPlanTest, IndexTypeSplitsGroups)
{
    const uint32_t meshA = RegisterMesh(0, MakeTriangle(false, false));
    const uint32_t meshB = RegisterMesh(1, MakeTriangle(false, true));
    ASSERT_NE(meshA, ~0u);
    ASSERT_NE(meshB, ~0u);

    MeshPoolGroupPlan plan;
    plan.Refresh(m_Registry, MeshTableCount());

    // 16-bit vs 32-bit indices bind different index pools — never one draw.
    EXPECT_NE(plan.GroupOf(meshA), plan.GroupOf(meshB));
}

TEST_F(MeshPoolGroupPlanTest, IdsAreStableAndAppendOnlyAcrossRefresh)
{
    const uint32_t meshA = RegisterMesh(0, MakeTriangle(false, false));
    MeshPoolGroupPlan plan;
    plan.Refresh(m_Registry, MeshTableCount());
    const uint32_t groupA = plan.GroupOf(meshA);

    // A mid-frame registration of a new identity must only APPEND ids.
    const uint32_t meshB = RegisterMesh(1, MakeTriangle(true, false));
    plan.Refresh(m_Registry, MeshTableCount());

    EXPECT_EQ(plan.GroupOf(meshA), groupA);
    EXPECT_NE(plan.GroupOf(meshB), groupA);
    EXPECT_EQ(plan.GroupCount(), 2u);
    EXPECT_EQ(plan.LiveGroupCount(), 2u) << "the live census counts the appended group";
}

// Renderer-core cannot include the engine-layer plan header, so the absent
// sentinel is duplicated on both sides of the draw stream; the scatter routes
// by one and consumers filter by the other, so they must stay equal.
TEST(MeshPoolGroupPlanContract, AbsentSentinelMatchesDrawStreamBuilder)
{
    EXPECT_EQ(MeshPoolGroupPlan::kAbsentGroup, GPUDrawStreamBuilder::kAbsentPoolGroup);
}

TEST_F(MeshPoolGroupPlanTest, UnmappedRowsReadAbsent)
{
    RegisterMesh(0, MakeTriangle(false, false));
    MeshPoolGroupPlan plan;
    // Larger table than the registry populates: the tail rows are absent.
    plan.Refresh(m_Registry, MeshTableCount() + 4u);
    EXPECT_EQ(plan.GroupOf(MeshTableCount() + 1u), MeshPoolGroupPlan::kAbsentGroup);
    // Out-of-bounds lookups are absent too (consumer guard path).
    EXPECT_EQ(plan.GroupOf(0xFFFFFFu), MeshPoolGroupPlan::kAbsentGroup);

    // The ordered axis mirrors the absence: unmapped rows read the sentinel.
    ASSERT_GT(plan.MeshToOrderedSpan().size(), MeshTableCount() + 1u);
    EXPECT_EQ(plan.MeshToOrderedSpan()[MeshTableCount() + 1u], MeshPoolGroupPlan::kAbsentGroup);
}

// Both-or-neither invariant at the source: a Refresh that finds ZERO live
// registry entries (scene-load streaming transient / teardown seam) must
// publish EMPTY spans on EVERY axis — a non-empty all-absent mesh map paired
// with an empty rank->group inverse would trip ScheduleUnifiedScatter's
// paired-span assert (live in DebugFast) and split the consolidation signal
// between consumers and the scatter.
TEST_F(MeshPoolGroupPlanTest, EmptyRegistrySnapshotPublishesEmptySpansOnEveryAxis)
{
    MeshPoolGroupPlan plan;
    plan.Refresh(m_Registry, /*meshTableCount=*/4u); // rows exist, none live
    EXPECT_TRUE(plan.MeshToGroupSpan().empty());
    EXPECT_TRUE(plan.MeshToOrderedSpan().empty());
    EXPECT_TRUE(plan.OrderedToGroupSpan().empty());
    EXPECT_EQ(plan.GroupOf(0u), MeshPoolGroupPlan::kAbsentGroup);
    EXPECT_EQ(plan.LiveGroupCount(), 0u);

    // And the plan recovers on the next Refresh once a mesh goes live.
    const uint32_t meshA = RegisterMesh(0, MakeTriangle(false, false));
    plan.Refresh(m_Registry, MeshTableCount());
    EXPECT_FALSE(plan.MeshToOrderedSpan().empty());
    EXPECT_EQ(plan.OrderedToGroupSpan().size(), 1u);
    EXPECT_NE(plan.GroupOf(meshA), MeshPoolGroupPlan::kAbsentGroup);
}

// The ordered mesh axis: dense unique ranks over the live meshes, sorted so a
// group's members are CONTIGUOUS (what lets the scatter scheduler span a
// group's per-mesh table rows with one published range and pack its region
// mesh-major), with OrderedToGroupSpan as the exact rank->group inverse.
TEST_F(MeshPoolGroupPlanTest, OrderedRanksAreDenseGroupContiguousAndInverseConsistent)
{
    // Interleave two identities so registration order differs from group order.
    const uint32_t meshA = RegisterMesh(0, MakeTriangle(false, false)); // g0
    const uint32_t meshB = RegisterMesh(1, MakeTriangle(true, false));  // g1
    const uint32_t meshC = RegisterMesh(2, MakeTriangle(false, false)); // g0
    const uint32_t meshD = RegisterMesh(3, MakeTriangle(true, false));  // g1

    MeshPoolGroupPlan plan;
    plan.Refresh(m_Registry, MeshTableCount());

    const auto ordered = plan.MeshToOrderedSpan();
    const auto inverse = plan.OrderedToGroupSpan();
    ASSERT_EQ(inverse.size(), 4u); // one rank per live mesh

    // Dense unique ranks covering [0, live).
    std::vector<bool> seen(4, false);
    for (uint32_t mesh : {meshA, meshB, meshC, meshD})
    {
        ASSERT_LT(mesh, ordered.size());
        const uint32_t rank = ordered[mesh];
        ASSERT_LT(rank, 4u);
        EXPECT_FALSE(seen[rank]) << "ranks must be unique per live mesh";
        seen[rank] = true;
        // Inverse agrees with the consumer-facing group map.
        EXPECT_EQ(inverse[rank], plan.GroupOf(mesh));
    }

    // Group members contiguous: same-group meshes hold adjacent ranks.
    EXPECT_EQ(plan.GroupOf(meshA), plan.GroupOf(meshC));
    EXPECT_EQ(ordered[meshC], ordered[meshA] + 1u);
    EXPECT_EQ(plan.GroupOf(meshB), plan.GroupOf(meshD));
    EXPECT_EQ(ordered[meshD], ordered[meshB] + 1u);

    // The inverse is group-sorted (runs never interleave).
    for (size_t i = 1; i < inverse.size(); ++i)
        EXPECT_LE(inverse[i - 1], inverse[i]);
}

// A warm frame asks for no memory: its Refreshes keep the last result, and a walk after a change that
// adds no identity and no row refills the plan in the storage of the last walk. Both equal a fresh plan.
TEST_F(MeshPoolGroupPlanTest, AWarmFrameAndAWalkInTheKeptStorageAskForNoMemory)
{
    RegisterMesh(0, MakeTriangle(false, false));
    RegisterMesh(1, MakeTriangle(true, false));
    RegisterMesh(2, MakeTriangle(false, false));
    RegisterMesh(3, MakeTriangle(true, false));

    MeshPoolGroupPlan plan;
    RefreshAsAFrameDoes(plan, MeshTableCount());
    uint64_t frameRequests = 0;
    {
        const Memory::AllocationCountScope frame(Memory::CountWindow::ThisThread);
        RefreshAsAFrameDoes(plan, MeshTableCount());
        frameRequests = frame.Count();
    }

    // The same format in the same row: the content changes, the identity and the row stay.
    RegisterMesh(2, MakeTriangle(false, false, 0.5f));
    const uint64_t walksBefore = plan.ResidencyStats().Walks;
    uint64_t walkRequests = 0;
    {
        const Memory::AllocationCountScope walk(Memory::CountWindow::ThisThread);
        plan.Refresh(m_Registry, MeshTableCount());
        walkRequests = walk.Count();
    }
    ASSERT_EQ(plan.ResidencyStats().Walks, walksBefore + 1u) << "control: the changed mesh makes the plan walk";

    MeshPoolGroupPlan fresh;
    fresh.Refresh(m_Registry, MeshTableCount());
    ASSERT_EQ(plan.OrderedToGroupSpan().size(), 4u) << "control: the four meshes are live";
    EXPECT_TRUE(std::ranges::equal(plan.MeshToGroupSpan(), fresh.MeshToGroupSpan()));
    EXPECT_TRUE(std::ranges::equal(plan.MeshToOrderedSpan(), fresh.MeshToOrderedSpan()));
    EXPECT_TRUE(std::ranges::equal(plan.OrderedToGroupSpan(), fresh.OrderedToGroupSpan()));
    EXPECT_EQ(plan.LiveGroupCount(), 2u) << "the live census: two pool groups";
    EXPECT_EQ(plan.LiveGroupCount(), fresh.LiveGroupCount());
    RecordProperty("WarmFrameRequests", std::to_string(frameRequests));
    RecordProperty("WalkRequests", std::to_string(walkRequests));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(frameRequests, 0u) << "a warm frame asked for " << frameRequests << " allocations";
    EXPECT_EQ(walkRequests, 0u) << "a walk in the kept storage asked for " << walkRequests << " allocations";
}

// The count that the frame build pays: a still frame walks no registry row, however many rows there are.
TEST_F(MeshPoolGroupPlanTest, StillFramesWalkNoRow)
{
    constexpr uint32_t kMeshRows    = 10000u;
    constexpr uint32_t kStillFrames = 600u;
    for (uint32_t row = 0; row < kMeshRows; ++row)
        RegisterMesh(row, MakeTriangle(row % 2u == 1u, false));
    ASSERT_EQ(m_Registry.GetEntryCount(), kMeshRows);

    MeshPoolGroupPlan plan;
    RefreshAsAFrameDoes(plan, MeshTableCount());
    const uint64_t walksWhenWarm = plan.ResidencyStats().Walks;
    ASSERT_GE(walksWhenWarm, 1u) << "control: the first frame walks";

    for (uint64_t frame = 1; frame <= kStillFrames; ++frame)
    {
        m_Registry.BeginFrame(frame);
        RefreshAsAFrameDoes(plan, MeshTableCount());
    }

    const uint64_t walks = plan.ResidencyStats().Walks - walksWhenWarm;
    RecordProperty("RefreshesInStillFrames", std::to_string(2u * kStillFrames));
    RecordProperty("WalksInStillFrames", std::to_string(walks));
    RecordProperty("RowsWalkedPerStillFrame", std::to_string(walks * kMeshRows / kStillFrames));
    EXPECT_EQ(walks, 0u) << "still frames walked the registry " << walks << " times";
    EXPECT_GE(plan.LiveGroupCount(), 2u) << "control: both formats are live";
    ExpectKeptEqualsAWalk(plan, m_Registry, MeshTableCount(), "after the still frames");
}

// Each input of the plan alone is seen by the next Refresh, in the frame it changes in.
TEST_F(MeshPoolGroupPlanTest, EachRegistryChangeIsSeenByTheNextRefresh)
{
    const uint32_t meshA = RegisterMesh(0, MakeTriangle(false, false));
    const uint32_t meshB = RegisterMesh(1, MakeTriangle(false, false));
    MeshPoolGroupPlan plan;
    RefreshAsAFrameDoes(plan, MeshTableCount());
    uint64_t walks = plan.ResidencyStats().Walks;
    const auto expectOneWalk = [&plan, &walks](const char* step) {
        EXPECT_EQ(plan.ResidencyStats().Walks, walks + 1u) << step;
        walks = plan.ResidencyStats().Walks;
    };

    const uint32_t meshC = RegisterMesh(2, MakeTriangle(true, false));
    plan.Refresh(m_Registry, MeshTableCount());
    expectOneWalk("a new mesh");
    EXPECT_NE(plan.GroupOf(meshC), MeshPoolGroupPlan::kAbsentGroup);
    ExpectKeptEqualsAWalk(plan, m_Registry, MeshTableCount(), "a new mesh");

    ASSERT_TRUE(m_Registry.UnregisterSubmesh(Key(1)));
    plan.Refresh(m_Registry, MeshTableCount());
    expectOneWalk("a removed mesh");
    EXPECT_EQ(plan.GroupOf(meshB), MeshPoolGroupPlan::kAbsentGroup);
    ExpectKeptEqualsAWalk(plan, m_Registry, MeshTableCount(), "a removed mesh");

    const uint32_t meshD = RegisterMesh(3, MakeTriangle(true, false));
    ASSERT_EQ(meshD, meshB) << "control: the new mesh takes the freed row";
    plan.Refresh(m_Registry, MeshTableCount());
    expectOneWalk("a reused row");
    EXPECT_EQ(plan.GroupOf(meshD), plan.GroupOf(meshC)) << "the row now holds the colored format";
    ExpectKeptEqualsAWalk(plan, m_Registry, MeshTableCount(), "a reused row");

    ASSERT_EQ(RegisterMesh(0, MakeTriangle(true, false)), meshA) << "control: an in-place upload keeps the row";
    plan.Refresh(m_Registry, MeshTableCount());
    expectOneWalk("a format change in place");
    EXPECT_EQ(plan.GroupOf(meshA), plan.GroupOf(meshC)) << "the row now holds the colored format";
    ExpectKeptEqualsAWalk(plan, m_Registry, MeshTableCount(), "a format change in place");

    plan.Refresh(m_Registry, MeshTableCount() + 4u);
    expectOneWalk("a larger mesh table");
    EXPECT_EQ(plan.MeshToGroupSpan().size(), MeshTableCount() + 4u);
    ExpectKeptEqualsAWalk(plan, m_Registry, MeshTableCount() + 4u, "a larger mesh table");
}

// The trap of a key with no residency input: during a device rebuild each upload lands with no
// content revision change. A Refresh between two uploads must show the mesh that became resident.
TEST_F(MeshPoolGroupPlanTest, AnUploadThatChangesOnlyResidencyIsSeenByTheNextRefresh)
{
    constexpr uint32_t kMeshCount = 3u;
    const Mesh source = MakeTriangle(false, false);
    std::vector<uint32_t> rows;
    for (uint32_t i = 0; i < kMeshCount; ++i)
        rows.push_back(RegisterMesh(i, source));

    MeshPoolGroupPlan plan;
    RefreshAsAFrameDoes(plan, MeshTableCount());
    const auto liveRows = [&plan, &rows] {
        return static_cast<uint32_t>(std::ranges::count_if(
            rows, [&plan](uint32_t row) { return plan.GroupOf(row) != MeshPoolGroupPlan::kAbsentGroup; }));
    };
    ASSERT_EQ(liveRows(), kMeshCount);

    std::vector<uint32_t> liveInLookup;
    std::vector<uint64_t> contentRevisionInLookup;
    m_Registry.ReprovisionAfterDeviceRebuild(
        [&](const MeshGPUKey&) -> MeshGPUCpuSource
        {
            RefreshAsAFrameDoes(plan, MeshTableCount());
            liveInLookup.push_back(liveRows());
            contentRevisionInLookup.push_back(m_Registry.GetContentRevision());
            ExpectKeptEqualsAWalk(plan, m_Registry, MeshTableCount(),
                                  "lookup " + std::to_string(liveInLookup.size()));
            return {&source, MeshGPUSourceOrigin::Asset};
        });

    ASSERT_EQ(liveInLookup.size(), kMeshCount);
    ASSERT_TRUE(std::ranges::all_of(contentRevisionInLookup,
                                    [&](uint64_t revision) { return revision == contentRevisionInLookup[0]; }))
        << "control: no content revision change between the uploads of the rebuild";
    EXPECT_EQ(liveInLookup, (std::vector<uint32_t>{0u, 1u, 2u}))
        << "each lookup must see the meshes that the rebuild uploaded before it";
}

// The kept result equals a walk of the same plan after any series of changes: new, removed and
// re-uploaded meshes, format changes, still frames, mesh table growth and device rebuilds.
TEST_F(MeshPoolGroupPlanTest, TheKeptResultEqualsAWalkThroughRandomChanges)
{
    constexpr uint32_t kSteps          = 160u;
    constexpr uint32_t kRebuildLimit   = 3u;
    const std::array<Mesh, 4> variants = {MakeTriangle(false, false), MakeTriangle(false, false, 0.5f),
                                          MakeTriangle(true, false), MakeTriangle(true, false, 0.5f)};
    std::map<uint32_t, uint32_t> variantOfSubmesh;
    uint32_t nextSubmesh = 0;
    uint32_t extraRows   = 0;
    uint32_t rebuilds    = 0;
    std::mt19937 random(1218u);
    const auto pick = [&random](size_t count) {
        return static_cast<uint32_t>(std::uniform_int_distribution<size_t>(0, count - 1u)(random));
    };
    const auto liveSubmesh = [&] { return std::next(variantOfSubmesh.begin(), pick(variantOfSubmesh.size()))->first; };

    MeshPoolGroupPlan plan;
    for (uint32_t step = 0; step < kSteps && !HasFailure(); ++step)
    {
        const uint32_t change = variantOfSubmesh.empty() ? 0u : pick(6);
        std::string name = "step " + std::to_string(step) + ": ";
        if (change == 0u)
        {
            name += "a new mesh";
            variantOfSubmesh[nextSubmesh] = pick(variants.size());
            RegisterMesh(nextSubmesh, variants[variantOfSubmesh[nextSubmesh]]);
            ++nextSubmesh;
        }
        else if (change == 1u)
        {
            name += "a removed mesh";
            const uint32_t submesh = liveSubmesh();
            ASSERT_TRUE(m_Registry.UnregisterSubmesh(Key(submesh)));
            variantOfSubmesh.erase(submesh);
        }
        else if (change == 2u)
        {
            name += "an upload in place";
            const uint32_t submesh    = liveSubmesh();
            variantOfSubmesh[submesh] = (variantOfSubmesh[submesh] + 1u + pick(variants.size() - 1u)) % 4u;
            RegisterMesh(submesh, variants[variantOfSubmesh[submesh]]);
        }
        else if (change == 3u)
        {
            name += "a larger or smaller mesh table";
            extraRows = extraRows == 0u ? 2u : 0u;
        }
        else if (change == 4u && rebuilds < kRebuildLimit)
        {
            name += "a device rebuild";
            ++rebuilds;
            m_Registry.ReprovisionAfterDeviceRebuild(
                [&](const MeshGPUKey& key) -> MeshGPUCpuSource
                {
                    RefreshAsAFrameDoes(plan, MeshTableCount() + extraRows);
                    ExpectKeptEqualsAWalk(plan, m_Registry, MeshTableCount() + extraRows, name + " lookup");
                    if (pick(4) == 0u)
                        return {};
                    return {&variants[variantOfSubmesh[key.submeshIndex]], MeshGPUSourceOrigin::Asset};
                });
        }
        else
        {
            name += "a still frame";
        }
        RefreshAsAFrameDoes(plan, MeshTableCount() + extraRows);
        ExpectKeptEqualsAWalk(plan, m_Registry, MeshTableCount() + extraRows, name);
    }
    RecordProperty("Walks", std::to_string(plan.ResidencyStats().Walks));
    RecordProperty("Refreshes", std::to_string(plan.ResidencyStats().Refreshes));
    EXPECT_LT(plan.ResidencyStats().Walks, plan.ResidencyStats().Refreshes) << "control: some Refreshes kept";
}

// A Refresh reads its inputs before its walk. A mesh that another thread registers during the walk
// moves the content revision past the stored inputs, so the next Refresh walks again and holds it.
TEST_F(MeshPoolGroupPlanTest, AMeshRegisteredDuringAWalkIsInTheNextRefresh)
{
    constexpr uint32_t kMeshRows = 2000u;
    constexpr uint32_t kRounds   = 200u;
    for (uint32_t row = 0; row < kMeshRows; ++row)
        RegisterMesh(row, MakeTriangle(row % 2u == 1u, false));
    MeshPoolGroupPlan plan;
    plan.Refresh(m_Registry, MeshTableCount());
    uint32_t staleRounds = 0;
    uint32_t walkedAgain = 0;
    for (uint32_t round = 0; round < kRounds; ++round)
    {
        // The count forces a walk in the first Refresh and holds the row of the new mesh. The
        // registrar builds its mesh after the start, so its registration often meets the walk.
        const uint32_t count = MeshTableCount() + 2u;
        std::latch start(2);
        MeshGPUHandle handle;
        std::thread registrar([&] {
            start.arrive_and_wait();
            handle = m_Registry.RegisterSubmesh(Key(kMeshRows + round), MakeTriangle(round % 2u == 0u, false, 0.25f));
        });
        start.arrive_and_wait();
        plan.Refresh(m_Registry, count);
        registrar.join();

        const uint64_t walksBefore = plan.ResidencyStats().Walks;
        plan.Refresh(m_Registry, count);
        walkedAgain += plan.ResidencyStats().Walks > walksBefore ? 1u : 0u;
        const MeshGPUEntry* entry = m_Registry.Find(handle);
        ASSERT_NE(entry, nullptr);
        MeshPoolGroupPlan walked = plan;
        MeshPoolGroupPlanTestAccess::Walk(walked, m_Registry, count);
        if (plan.GroupOf(entry->gpuMeshIndex) == MeshPoolGroupPlan::kAbsentGroup
            || !std::ranges::equal(plan.MeshToGroupSpan(), walked.MeshToGroupSpan()))
            ++staleRounds;
    }
    RecordProperty("StaleRounds", std::to_string(staleRounds));
    RecordProperty("RoundsThatWalkedAgain", std::to_string(walkedAgain));
    EXPECT_EQ(staleRounds, 0u) << staleRounds << " of " << kRounds << " rounds kept a map that misses a mesh";
}

} // namespace
