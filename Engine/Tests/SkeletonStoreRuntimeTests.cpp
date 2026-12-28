// Tests for SkeletonStore per-entity runtime allocation and lifecycle.
// Validates that each entity gets independent skinning state
// (CompactSkinMatrices, atlas offsets) and that ReleaseRuntime reclaims slots.
// Also: a model that is read again keeps its skeleton.

#include <gtest/gtest.h>

#include "Assets/ModelAsset.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "GltfTestFiles.h"

#include <filesystem>
#include <memory>
#include <set>

using namespace GameEngine::Engine::Renderer;

class SkeletonStoreRuntimeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        auto& store = SkeletonStore::Instance();
        m_SkelId = store.CreateSkeleton(4);
        auto* skel = store.Get(m_SkelId);
        ASSERT_NE(skel, nullptr);
        skel->SkinJointCount = 4;
        skel->JointNodes = {0, 1, 2, 3};
    }

    uint32_t m_SkelId = 0;
};

TEST_F(SkeletonStoreRuntimeTest, GetRuntime_ReturnsNullForInvalidId)
{
    EXPECT_EQ(SkeletonStore::Instance().GetRuntime(0), nullptr);
    EXPECT_EQ(SkeletonStore::Instance().GetRuntime(999999), nullptr);
}

TEST_F(SkeletonStoreRuntimeTest, CreateRuntime_ReturnsNonZeroId)
{
    uint32_t rtId = SkeletonStore::Instance().CreateRuntime(m_SkelId);
    EXPECT_NE(rtId, 0u);
}

TEST_F(SkeletonStoreRuntimeTest, CreateRuntime_InitializesIdentityPalette)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtId = store.CreateRuntime(m_SkelId);
    auto* runtime = store.GetRuntime(rtId);
    ASSERT_NE(runtime, nullptr);

    // 4 joints * 16 floats = 64 floats.
    ASSERT_EQ(runtime->CompactSkinMatrices.size(), 4u * 16u);

    for (uint32_t j = 0; j < 4; ++j)
    {
        const size_t base = static_cast<size_t>(j) * 16;
        EXPECT_FLOAT_EQ(runtime->CompactSkinMatrices[base + 0], 1.0f) << "joint " << j;
        EXPECT_FLOAT_EQ(runtime->CompactSkinMatrices[base + 5], 1.0f) << "joint " << j;
        EXPECT_FLOAT_EQ(runtime->CompactSkinMatrices[base + 10], 1.0f) << "joint " << j;
        EXPECT_FLOAT_EQ(runtime->CompactSkinMatrices[base + 15], 1.0f) << "joint " << j;
        EXPECT_FLOAT_EQ(runtime->CompactSkinMatrices[base + 1], 0.0f) << "joint " << j;
        EXPECT_FLOAT_EQ(runtime->CompactSkinMatrices[base + 4], 0.0f) << "joint " << j;
    }

    EXPECT_EQ(runtime->AtlasPaletteOffsetBones, 0u);
}

TEST_F(SkeletonStoreRuntimeTest, MultipleRuntimes_AreIndependent)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtA = store.CreateRuntime(m_SkelId);
    uint32_t rtB = store.CreateRuntime(m_SkelId);

    EXPECT_NE(rtA, rtB);

    auto* runtimeA = store.GetRuntime(rtA);
    auto* runtimeB = store.GetRuntime(rtB);
    ASSERT_NE(runtimeA, nullptr);
    ASSERT_NE(runtimeB, nullptr);
    EXPECT_NE(runtimeA, runtimeB);

    // Write different data.
    runtimeA->AtlasPaletteOffsetBones = 100;
    runtimeB->AtlasPaletteOffsetBones = 200;
    runtimeA->CompactSkinMatrices.Write()[0] = 99.0f;

    // Verify isolation.
    EXPECT_EQ(store.GetRuntime(rtA)->AtlasPaletteOffsetBones, 100u);
    EXPECT_EQ(store.GetRuntime(rtB)->AtlasPaletteOffsetBones, 200u);
    EXPECT_FLOAT_EQ(store.GetRuntime(rtA)->CompactSkinMatrices[0], 99.0f);
    EXPECT_FLOAT_EQ(store.GetRuntime(rtB)->CompactSkinMatrices[0], 1.0f);
}

TEST_F(SkeletonStoreRuntimeTest, GetRuntimeSkeletonId_ReturnsCorrectSkeleton)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtId = store.CreateRuntime(m_SkelId);
    EXPECT_EQ(store.GetRuntimeSkeletonId(rtId), m_SkelId);
    EXPECT_EQ(store.GetRuntimeSkeletonId(0), 0u);
}

TEST_F(SkeletonStoreRuntimeTest, ReleaseRuntime_MakesIdInvalid)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtId = store.CreateRuntime(m_SkelId);
    ASSERT_NE(store.GetRuntime(rtId), nullptr);

    store.ReleaseRuntime(rtId);

    EXPECT_EQ(store.GetRuntime(rtId), nullptr);
    EXPECT_EQ(store.GetRuntimeSkeletonId(rtId), 0u);
}

TEST_F(SkeletonStoreRuntimeTest, ReleaseRuntime_SlotIsReused)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtA = store.CreateRuntime(m_SkelId);
    store.ReleaseRuntime(rtA);
    store.ReclaimRetiredRuntimes();

    uint32_t rtB = store.CreateRuntime(m_SkelId);
    EXPECT_EQ(rtB, rtA); // reused same slot

    auto* runtime = store.GetRuntime(rtB);
    ASSERT_NE(runtime, nullptr);
    // Re-initialized to identity.
    EXPECT_EQ(runtime->CompactSkinMatrices.size(), 4u * 16u);
    EXPECT_FLOAT_EQ(runtime->CompactSkinMatrices[0], 1.0f);
    store.ReleaseRuntime(rtB);
    store.ReclaimRetiredRuntimes();
}

TEST_F(SkeletonStoreRuntimeTest, ReleaseRuntime_DoubleFreeSafe)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtId = store.CreateRuntime(m_SkelId);
    EXPECT_TRUE(store.ReleaseRuntime(rtId));
    EXPECT_FALSE(store.ReleaseRuntime(rtId)); // should not crash or corrupt
    EXPECT_EQ(store.GetRuntime(rtId), nullptr);
    store.ReclaimRetiredRuntimes();
}

TEST_F(SkeletonStoreRuntimeTest, ReleaseRuntime_DefersPaletteFreeAndSlotReuse)
{
    auto& store = SkeletonStore::Instance();
    store.ReclaimRetiredRuntimes();
    const uint32_t runtimeA = store.CreateRuntime(m_SkelId);
    const uint64_t generationA = store.GetRuntimeGeneration(runtimeA);
    ASSERT_NE(generationA, 0u);
    auto* stateA = store.GetRuntime(runtimeA);
    ASSERT_NE(stateA, nullptr);
    ASSERT_EQ(stateA->CompactSkinMatrices.size(), 4u * 16u);
    stateA->CompactSkinMatrices.Write()[0] = 42.0f;

    EXPECT_TRUE(store.ReleaseRuntime(runtimeA));
    EXPECT_EQ(store.GetRuntime(runtimeA), nullptr);
    EXPECT_EQ(store.GetRuntimeSkeletonId(runtimeA), 0u);
    EXPECT_EQ(store.GetRuntimeGeneration(runtimeA), 0u);
    EXPECT_EQ(store.GetRuntimeRefCount(runtimeA), 0u);

    // An in-flight reader holding stateA keeps its palette intact until reclaim.
    EXPECT_EQ(stateA->CompactSkinMatrices.size(), 4u * 16u);
    if (!stateA->CompactSkinMatrices.empty())
        EXPECT_FLOAT_EQ(stateA->CompactSkinMatrices[0], 42.0f);

    // Before reclaim, a new runtime does not reuse the retired slot.
    const uint32_t runtimeB = store.CreateRuntime(m_SkelId);
    EXPECT_NE(runtimeB, runtimeA);

    // Reclaim clears retired palette storage and returns the slot to the free list.
    store.ReclaimRetiredRuntimes();
    EXPECT_TRUE(stateA->CompactSkinMatrices.empty());

    const uint32_t runtimeC = store.CreateRuntime(m_SkelId);
    EXPECT_EQ(runtimeC, runtimeA);
    EXPECT_GT(store.GetRuntimeGeneration(runtimeC), generationA);
    auto* stateC = store.GetRuntime(runtimeC);
    ASSERT_NE(stateC, nullptr);
    ASSERT_EQ(stateC->CompactSkinMatrices.size(), 4u * 16u);
    EXPECT_FLOAT_EQ(stateC->CompactSkinMatrices[0], 1.0f);

    store.ReleaseRuntime(runtimeB);
    store.ReleaseRuntime(runtimeC);
    store.ReclaimRetiredRuntimes();
}

TEST_F(SkeletonStoreRuntimeTest, ReleaseRuntime_WithExpectedGenerationRejectsStaleGeneration)
{
    auto& store = SkeletonStore::Instance();
    store.ReclaimRetiredRuntimes();
    const uint32_t runtimeA = store.CreateRuntime(m_SkelId);
    const uint64_t generationA = store.GetRuntimeGeneration(runtimeA);
    ASSERT_NE(generationA, 0u);

    // A mismatched generation leaves the live slot untouched.
    EXPECT_FALSE(store.ReleaseRuntime(runtimeA, generationA + 1));
    EXPECT_NE(store.GetRuntime(runtimeA), nullptr);
    EXPECT_EQ(store.GetRuntimeRefCount(runtimeA), 1u);

    // The matching generation retires the slot.
    EXPECT_TRUE(store.ReleaseRuntime(runtimeA, generationA));
    EXPECT_EQ(store.GetRuntime(runtimeA), nullptr);
    store.ReclaimRetiredRuntimes();

    // Reuse the same slot with a fresh generation; the stale generation must fail.
    const uint32_t runtimeB = store.CreateRuntime(m_SkelId);
    ASSERT_EQ(runtimeB, runtimeA);
    const uint64_t generationB = store.GetRuntimeGeneration(runtimeB);
    ASSERT_GT(generationB, generationA);

    EXPECT_FALSE(store.ReleaseRuntime(runtimeA, generationA));
    EXPECT_NE(store.GetRuntime(runtimeB), nullptr);
    EXPECT_EQ(store.GetRuntimeRefCount(runtimeB), 1u);
    EXPECT_EQ(store.GetRuntimeGeneration(runtimeB), generationB);

    EXPECT_TRUE(store.ReleaseRuntime(runtimeB, generationB));
    EXPECT_EQ(store.GetRuntime(runtimeB), nullptr);
    store.ReclaimRetiredRuntimes();
}

// --- Reference counting (SkeletonStore.h ownership rule) ---

TEST_F(SkeletonStoreRuntimeTest, CreateRuntime_StartsWithOneReference)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtId = store.CreateRuntime(m_SkelId);
    EXPECT_EQ(store.GetRuntimeRefCount(rtId), 1u);
    store.ReleaseRuntime(rtId);
    EXPECT_EQ(store.GetRuntimeRefCount(rtId), 0u);
}

TEST_F(SkeletonStoreRuntimeTest, RetainRuntime_KeepsSlotAliveUntilLastRelease)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtId = store.CreateRuntime(m_SkelId);
    ASSERT_TRUE(store.RetainRuntime(rtId));
    ASSERT_TRUE(store.RetainRuntime(rtId));
    EXPECT_EQ(store.GetRuntimeRefCount(rtId), 3u);

    store.ReleaseRuntime(rtId);
    EXPECT_NE(store.GetRuntime(rtId), nullptr) << "freed while two references were still held";
    store.ReleaseRuntime(rtId);
    EXPECT_NE(store.GetRuntime(rtId), nullptr) << "freed while one reference was still held";

    store.ReleaseRuntime(rtId);
    EXPECT_EQ(store.GetRuntime(rtId), nullptr);
}

// A held runtime must never be handed to the next CreateRuntime — that is the
// aliasing half of the multi-entity spawn defect.
TEST_F(SkeletonStoreRuntimeTest, RetainedRuntime_IsNotReissuedToNextCreate)
{
    auto& store = SkeletonStore::Instance();
    uint32_t shared = store.CreateRuntime(m_SkelId);
    ASSERT_TRUE(store.RetainRuntime(shared)); // a second SkeletonRef takes it

    store.ReleaseRuntime(shared); // one of the two entities is deleted
    ASSERT_NE(store.GetRuntime(shared), nullptr);

    uint32_t next = store.CreateRuntime(m_SkelId);
    EXPECT_NE(next, shared) << "surviving sibling's runtime was reissued to a new spawn";

    store.ReleaseRuntime(next);
    store.ReleaseRuntime(shared);
}

TEST_F(SkeletonStoreRuntimeTest, RetainRuntime_RejectsFreedAndInvalidIds)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtId = store.CreateRuntime(m_SkelId);
    store.ReleaseRuntime(rtId);

    EXPECT_FALSE(store.RetainRuntime(rtId)) << "retained a freed slot";
    EXPECT_FALSE(store.RetainRuntime(0));
    EXPECT_FALSE(store.RetainRuntime(999999));
    EXPECT_EQ(store.GetRuntime(rtId), nullptr) << "a rejected retain must not resurrect the slot";
}

TEST_F(SkeletonStoreRuntimeTest, ReleaseRuntime_ExtraReleasesDoNotUnderflow)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtId = store.CreateRuntime(m_SkelId);
    store.ReleaseRuntime(rtId);
    store.ReleaseRuntime(rtId); // stray release on a freed slot
    store.ReclaimRetiredRuntimes();

    uint32_t reused = store.CreateRuntime(m_SkelId);
    EXPECT_EQ(reused, rtId);
    EXPECT_EQ(store.GetRuntimeRefCount(reused), 1u);
    store.ReleaseRuntime(reused);
    EXPECT_EQ(store.GetRuntime(reused), nullptr) << "stray release left a phantom reference behind";
    store.ReclaimRetiredRuntimes();
}

TEST_F(SkeletonStoreRuntimeTest, CreateRuntime_FallsToBoneCountWhenSkinJointCountZero)
{
    auto& store = SkeletonStore::Instance();
    uint32_t skelId2 = store.CreateSkeleton(8);
    // Leave SkinJointCount at 0 — should fall back to BoneCount (8).

    uint32_t rtId = store.CreateRuntime(skelId2);
    auto* runtime = store.GetRuntime(rtId);
    ASSERT_NE(runtime, nullptr);
    EXPECT_EQ(runtime->CompactSkinMatrices.size(), 8u * 16u);
}

TEST_F(SkeletonStoreRuntimeTest, PointerStability_AcrossCreateRuntime)
{
    auto& store = SkeletonStore::Instance();
    uint32_t rtA = store.CreateRuntime(m_SkelId);
    auto* ptrA = store.GetRuntime(rtA);
    ASSERT_NE(ptrA, nullptr);

    // Write a marker value.
    ptrA->AtlasPaletteOffsetBones = 42;

    // Create several more runtimes (may trigger deque growth).
    for (int i = 0; i < 100; ++i)
        store.CreateRuntime(m_SkelId);

    // Original pointer must still be valid (deque guarantee).
    EXPECT_EQ(ptrA->AtlasPaletteOffsetBones, 42u);
    EXPECT_EQ(store.GetRuntime(rtA), ptrA);
}

TEST_F(SkeletonStoreRuntimeTest, GetCount_ReflectsCreatedSkeletons)
{
    EXPECT_GE(SkeletonStore::Instance().GetCount(), 1u);
}

TEST_F(SkeletonStoreRuntimeTest, LivePaletteBoneCount_SumsAgainOnlyAfterAStoreChange)
{
    auto& store = SkeletonStore::Instance();
    const size_t before = store.GetLivePaletteBoneCount();

    const uint32_t rtId = store.CreateRuntime(m_SkelId);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), before + 4u);

    // A sum between the resize and the joint-count write caches the old count.
    store.EnsureSizes(m_SkelId, 6);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), before + 4u);

    // A write the store does not see leaves the sum as it was: no walk ran.
    store.Get(m_SkelId)->SkinJointCount = 6;
    EXPECT_EQ(store.GetLivePaletteBoneCount(), before + 4u);

    store.SkeletonWritten(m_SkelId);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), before + 6u);

    store.ReleaseRuntime(rtId);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), before);
}

TEST_F(SkeletonStoreRuntimeTest, SkeletonWrittenSetsANewWriteStampOfThatSkeletonOnly)
{
    auto& store = SkeletonStore::Instance();
    const uint32_t other = store.CreateSkeleton(2);
    const uint64_t before = store.GetSkeletonWriteStamp(m_SkelId);
    const uint64_t otherBefore = store.GetSkeletonWriteStamp(other);
    EXPECT_NE(before, 0u);

    store.SkeletonWritten(m_SkelId);
    EXPECT_NE(store.GetSkeletonWriteStamp(m_SkelId), before);
    EXPECT_EQ(store.GetSkeletonWriteStamp(other), otherBefore);
    EXPECT_EQ(store.GetSkeletonWriteStamp(0), 0u) << "id 0 names no skeleton";
}

TEST_F(SkeletonStoreRuntimeTest, EnsureSizesSetsANewWriteStampOnlyWhenTheBoneCountChanges)
{
    auto& store = SkeletonStore::Instance();
    const uint32_t boneCount = store.Get(m_SkelId)->BoneCount;
    const uint64_t before = store.GetSkeletonWriteStamp(m_SkelId);

    store.EnsureSizes(m_SkelId, boneCount);
    EXPECT_EQ(store.GetSkeletonWriteStamp(m_SkelId), before) << "the same count writes nothing";

    store.EnsureSizes(m_SkelId, boneCount + 1);
    EXPECT_NE(store.GetSkeletonWriteStamp(m_SkelId), before);
}

// --- Topological sort tests ---
// None of these skeletons has a joint table, so every bone is in the joint closure and the
// closure's levels are the hierarchy's.

TEST(SkeletonTopologicalSort, EmptySkeleton)
{
    SkeletonData skel{};
    skel.BoneCount = 0;
    skel.ComputeTopologicalSort();
    EXPECT_TRUE(skel.TopologicalOrder.empty());
    EXPECT_EQ(skel.JointClosureLevelOffsets.size(), 1u); // just the sentinel 0
    EXPECT_EQ(skel.JointClosureLevelOffsets[0], 0u);
}

TEST(SkeletonTopologicalSort, SingleBone)
{
    SkeletonData skel{};
    skel.BoneCount = 1;
    skel.Parent = {-1};
    skel.ComputeTopologicalSort();
    ASSERT_EQ(skel.TopologicalOrder.size(), 1u);
    EXPECT_EQ(skel.TopologicalOrder[0], 0u);
    ASSERT_EQ(skel.JointClosureLevelOffsets.size(), 2u);
    EXPECT_EQ(skel.JointClosureLevelOffsets[0], 0u);
    EXPECT_EQ(skel.JointClosureLevelOffsets[1], 1u);
}

TEST(SkeletonTopologicalSort, LinearChain)
{
    // 0 -> 1 -> 2 -> 3
    SkeletonData skel{};
    skel.BoneCount = 4;
    skel.Parent = {-1, 0, 1, 2};
    skel.ComputeTopologicalSort();
    ASSERT_EQ(skel.TopologicalOrder.size(), 4u);
    // Each bone is its own level.
    ASSERT_EQ(skel.JointClosureLevelOffsets.size(), 5u);
    // Parents must come before children in the order.
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(skel.TopologicalOrder[i], i);
}

TEST(SkeletonTopologicalSort, BranchingHierarchy)
{
    //     0
    //    / \
    //   1   2
    //  / \
    // 3   4
    SkeletonData skel{};
    skel.BoneCount = 5;
    skel.Parent = {-1, 0, 0, 1, 1};
    skel.ComputeTopologicalSort();
    ASSERT_EQ(skel.TopologicalOrder.size(), 5u);
    // 3 levels: {0}, {1,2}, {3,4}
    ASSERT_EQ(skel.JointClosureLevelOffsets.size(), 4u);
    EXPECT_EQ(skel.JointClosureLevelOffsets[0], 0u);
    EXPECT_EQ(skel.JointClosureLevelOffsets[1], 1u);
    EXPECT_EQ(skel.JointClosureLevelOffsets[2], 3u);
    EXPECT_EQ(skel.JointClosureLevelOffsets[3], 5u);
    // Root must be first.
    EXPECT_EQ(skel.TopologicalOrder[0], 0u);
    // Every bone's parent appears earlier in the order.
    std::vector<uint32_t> posInOrder(5);
    for (uint32_t i = 0; i < 5; ++i)
        posInOrder[skel.TopologicalOrder[i]] = i;
    for (uint32_t i = 0; i < 5; ++i) {
        if (skel.Parent[i] >= 0)
        {
            EXPECT_LT(posInOrder[static_cast<uint32_t>(skel.Parent[i])], posInOrder[i]);
        }
    }
}

TEST(SkeletonTopologicalSort, MultipleRoots)
{
    // Two independent chains: 0->1, 2->3
    SkeletonData skel{};
    skel.BoneCount = 4;
    skel.Parent = {-1, 0, -1, 2};
    skel.ComputeTopologicalSort();
    ASSERT_EQ(skel.TopologicalOrder.size(), 4u);
    // 2 levels: {0,2}, {1,3}
    ASSERT_EQ(skel.JointClosureLevelOffsets.size(), 3u);
    EXPECT_EQ(skel.JointClosureLevelOffsets[0], 0u);
    EXPECT_EQ(skel.JointClosureLevelOffsets[1], 2u);
    EXPECT_EQ(skel.JointClosureLevelOffsets[2], 4u);
}

// ---- Previous-frame palette offsets (TAA skinned motion vectors) ----
//
// The skinned MV pass needs both pose endpoints. RollPaletteOffsets ages each
// runtime's published offset into its previous-frame field once per frame; the
// validity flag is what stops a consumer from pairing a live offset with an
// atlas range that now belongs to somebody else.

TEST(SkeletonRuntimePaletteHistory, RollAfterPublish_MakesPreviousValid)
{
    auto& store = SkeletonStore::Instance();
    const uint32_t skelId = store.CreateSkeleton(4);
    const uint32_t rtId = store.CreateRuntime(skelId);
    ASSERT_NE(rtId, 0u);
    auto* rt = store.GetRuntime(rtId);
    ASSERT_NE(rt, nullptr);

    rt->SetAtlasPaletteOffset(64u);
    EXPECT_TRUE(rt->AtlasPaletteWrittenThisFrame);

    store.RollPaletteOffsets();
    EXPECT_TRUE(rt->PrevAtlasPaletteValid);
    EXPECT_EQ(rt->PrevAtlasPaletteOffsetBones, 64u);
    EXPECT_FALSE(rt->AtlasPaletteWrittenThisFrame)
        << "the written stamp is consumed by the roll";

    // Second frame at a different offset: previous must name frame one's slot.
    rt->SetAtlasPaletteOffset(128u);
    store.RollPaletteOffsets();
    EXPECT_TRUE(rt->PrevAtlasPaletteValid);
    EXPECT_EQ(rt->PrevAtlasPaletteOffsetBones, 128u);

    store.ReleaseRuntime(rtId);
}

TEST(SkeletonRuntimePaletteHistory, RollWithoutPublish_InvalidatesPrevious)
{
    auto& store = SkeletonStore::Instance();
    const uint32_t skelId = store.CreateSkeleton(4);
    const uint32_t rtId = store.CreateRuntime(skelId);
    auto* rt = store.GetRuntime(rtId);
    ASSERT_NE(rt, nullptr);

    rt->SetAtlasPaletteOffset(64u);
    store.RollPaletteOffsets();
    ASSERT_TRUE(rt->PrevAtlasPaletteValid);

    // A frame where no producer publishes (animation stopped, allocation
    // failed): the stale offset must not be presented as a previous pose.
    store.RollPaletteOffsets();
    EXPECT_FALSE(rt->PrevAtlasPaletteValid)
        << "no publish last frame means there is no previous pose to read";

    store.ReleaseRuntime(rtId);
}

TEST(SkeletonRuntimePaletteHistory, ReleaseRuntime_ClearsPaletteHistory)
{
    auto& store = SkeletonStore::Instance();
    const uint32_t skelId = store.CreateSkeleton(4);
    const uint32_t rtId = store.CreateRuntime(skelId);
    auto* rt = store.GetRuntime(rtId);
    ASSERT_NE(rt, nullptr);

    rt->SetAtlasPaletteOffset(64u);
    store.RollPaletteOffsets();
    ASSERT_TRUE(rt->PrevAtlasPaletteValid);

    store.ReleaseRuntime(rtId);
    store.ReclaimRetiredRuntimes();

    // Recycled slots must not hand the next occupant a stale pose history.
    const uint32_t reusedId = store.CreateRuntime(skelId);
    EXPECT_EQ(reusedId, rtId);
    auto* reused = store.GetRuntime(reusedId);
    ASSERT_NE(reused, nullptr);
    EXPECT_FALSE(reused->PrevAtlasPaletteValid);
    EXPECT_EQ(reused->PrevAtlasPaletteOffsetBones, 0u);
    EXPECT_FALSE(reused->AtlasPaletteWrittenThisFrame);

    store.ReleaseRuntime(reusedId);
    store.ReclaimRetiredRuntimes();
}

namespace
{
void ExpectIdentityPalette(const SkeletonRuntimeState& runtime, uint32_t expectedJoints)
{
    constexpr size_t kFloatsPerMatrix = 16u;
    ASSERT_EQ(runtime.CompactSkinMatrices.size(), static_cast<size_t>(expectedJoints) * kFloatsPerMatrix);
    for (uint32_t joint = 0u; joint < expectedJoints; ++joint)
    {
        const size_t base = static_cast<size_t>(joint) * kFloatsPerMatrix;
        for (size_t elementIndex = 0u; elementIndex < kFloatsPerMatrix; ++elementIndex)
        {
            const float expected = (elementIndex % 5u == 0u) ? 1.0f : 0.0f;
            EXPECT_FLOAT_EQ(runtime.CompactSkinMatrices[base + elementIndex], expected)
                << "joint " << joint << " element " << elementIndex;
        }
    }
}
} // namespace

TEST_F(SkeletonStoreRuntimeTest, SkeletonWritten_ResizesLiveRuntimesClearsHistoryAndZeroesEmptySkeleton)
{
    auto& store = SkeletonStore::Instance();
    store.ReclaimRetiredRuntimes();

    const uint32_t runtimeId = store.CreateRuntime(m_SkelId);
    ASSERT_NE(runtimeId, 0u);
    auto* state = store.GetRuntime(runtimeId);
    ASSERT_NE(state, nullptr);
    state->Source.WorldId = 42u;
    state->CompactSkinMatrices.Write()[0] = 5.0f;
    state->SetAtlasPaletteOffset(48u);
    store.RollPaletteOffsets();
    state->SetAtlasPaletteOffset(64u);

    const size_t liveBonesBefore = store.GetLivePaletteBoneCount();
    const uint64_t stampBefore = store.GetSkeletonWriteStamp(m_SkelId);

    store.EnsureSizes(m_SkelId, 9u);
    store.Get(m_SkelId)->SkinJointCount = 9u;
    store.SkeletonWritten(m_SkelId);

    ExpectIdentityPalette(*state, 9u);
    EXPECT_EQ(state->Source.WorldId, 42u);
    EXPECT_EQ(state->AtlasPaletteOffsetBones, 0u);
    EXPECT_EQ(state->PrevAtlasPaletteOffsetBones, 0u);
    EXPECT_FALSE(state->PrevAtlasPaletteValid);
    EXPECT_FALSE(state->AtlasPaletteWrittenThisFrame);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), liveBonesBefore + 5u);
    EXPECT_GT(store.GetSkeletonWriteStamp(m_SkelId), stampBefore);

    const uint64_t stampAfterGrow = store.GetSkeletonWriteStamp(m_SkelId);
    store.EnsureSizes(m_SkelId, 0u);
    store.Get(m_SkelId)->SkinJointCount = 0u;
    store.SkeletonWritten(m_SkelId);

    EXPECT_TRUE(state->CompactSkinMatrices.empty());
    EXPECT_EQ(state->AtlasPaletteOffsetBones, 0u);
    EXPECT_FALSE(state->PrevAtlasPaletteValid);
    EXPECT_FALSE(state->AtlasPaletteWrittenThisFrame);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), liveBonesBefore - 4u);
    EXPECT_GT(store.GetSkeletonWriteStamp(m_SkelId), stampAfterGrow);

    store.ReleaseRuntime(runtimeId);
    store.ReclaimRetiredRuntimes();
}

TEST_F(SkeletonStoreRuntimeTest, ReplaceSkeleton_ResizesLiveRuntimesClearsHistoryAndAdvancesWriteStamp)
{
    auto& store = SkeletonStore::Instance();
    store.ReclaimRetiredRuntimes();

    const uint32_t otherSkeletonId = store.CreateSkeleton(5u);
    store.Get(otherSkeletonId)->SkinJointCount = 5u;

    const uint32_t runtimeA = store.CreateRuntime(m_SkelId);
    const uint32_t runtimeB = store.CreateRuntime(m_SkelId);
    const uint32_t otherRuntime = store.CreateRuntime(otherSkeletonId);
    ASSERT_NE(runtimeA, 0u);
    ASSERT_NE(runtimeB, 0u);
    ASSERT_NE(otherRuntime, 0u);

    auto* stateA = store.GetRuntime(runtimeA);
    auto* stateB = store.GetRuntime(runtimeB);
    auto* otherState = store.GetRuntime(otherRuntime);
    ASSERT_NE(stateA, nullptr);
    ASSERT_NE(stateB, nullptr);
    ASSERT_NE(otherState, nullptr);

    stateA->Source.WorldId = 77u;
    stateA->CompactSkinMatrices.Write()[0] = 9.0f;
    stateB->CompactSkinMatrices.Write()[0] = 8.0f;
    otherState->CompactSkinMatrices.Write()[0] = 7.0f;

    stateA->SetAtlasPaletteOffset(64u);
    stateB->SetAtlasPaletteOffset(80u);
    otherState->SetAtlasPaletteOffset(96u);
    store.RollPaletteOffsets();
    stateA->SetAtlasPaletteOffset(112u);
    stateB->SetAtlasPaletteOffset(128u);
    otherState->SetAtlasPaletteOffset(144u);
    ASSERT_TRUE(stateA->PrevAtlasPaletteValid);
    ASSERT_TRUE(stateA->AtlasPaletteWrittenThisFrame);

    const size_t liveBonesBefore = store.GetLivePaletteBoneCount();
    const uint64_t stampBefore = store.GetSkeletonWriteStamp(m_SkelId);
    const uint64_t otherStampBefore = store.GetSkeletonWriteStamp(otherSkeletonId);

    const uint32_t twelveJointSource = store.CreateSkeleton(12u);
    store.Get(twelveJointSource)->SkinJointCount = 12u;
    EXPECT_FALSE(store.ReplaceSkeleton(0u, twelveJointSource));
    EXPECT_FALSE(store.ReplaceSkeleton(m_SkelId, 0u));
    EXPECT_FALSE(store.ReplaceSkeleton(m_SkelId, m_SkelId));
    EXPECT_FALSE(store.ReplaceSkeleton(999999u, twelveJointSource));
    ASSERT_TRUE(store.ReplaceSkeleton(m_SkelId, twelveJointSource));

    ExpectIdentityPalette(*stateA, 12u);
    ExpectIdentityPalette(*stateB, 12u);
    EXPECT_EQ(stateA->Source.WorldId, 77u);
    EXPECT_EQ(stateA->AtlasPaletteOffsetBones, 0u);
    EXPECT_EQ(stateA->PrevAtlasPaletteOffsetBones, 0u);
    EXPECT_FALSE(stateA->PrevAtlasPaletteValid);
    EXPECT_FALSE(stateA->AtlasPaletteWrittenThisFrame);
    EXPECT_FALSE(stateB->PrevAtlasPaletteValid);
    EXPECT_FALSE(stateB->AtlasPaletteWrittenThisFrame);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), liveBonesBefore + 16u);
    EXPECT_EQ(store.GetSkeletonWriteStamp(m_SkelId), stampBefore + 1u);

    // Unrelated skeleton and its runtime remain untouched.
    EXPECT_EQ(otherState->CompactSkinMatrices.size(), 5u * 16u);
    EXPECT_FLOAT_EQ(otherState->CompactSkinMatrices[0], 7.0f);
    EXPECT_TRUE(otherState->PrevAtlasPaletteValid);
    EXPECT_TRUE(otherState->AtlasPaletteWrittenThisFrame);
    EXPECT_EQ(store.GetSkeletonWriteStamp(otherSkeletonId), otherStampBefore);

    const uint32_t threeJointSource = store.CreateSkeleton(3u);
    store.Get(threeJointSource)->SkinJointCount = 3u;
    ASSERT_TRUE(store.ReplaceSkeleton(m_SkelId, threeJointSource));

    ExpectIdentityPalette(*stateA, 3u);
    ExpectIdentityPalette(*stateB, 3u);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), liveBonesBefore - 2u);
    EXPECT_EQ(store.GetSkeletonWriteStamp(m_SkelId), stampBefore + 2u);

    store.ReleaseRuntime(runtimeA);
    store.ReleaseRuntime(runtimeB);
    store.ReleaseRuntime(otherRuntime);
    store.ReclaimRetiredRuntimes();
}

#if GTEST_HAS_DEATH_TEST && !defined(NDEBUG)
TEST(SkeletonStoreDeathTest, RewritingLiveSkeletonDuringSystemTickAsserts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            auto& store = SkeletonStore::Instance();
            const uint32_t destinationId = store.CreateSkeleton(4u);
            const uint32_t sourceId = store.CreateSkeleton(8u);
            const SkeletonStore::SystemTickScope systemTick(store);
            (void)store.ReplaceSkeleton(destinationId, sourceId);
        },
        "must not change while a system tick is in progress");

    EXPECT_DEATH(
        {
            auto& store = SkeletonStore::Instance();
            const uint32_t skeletonId = store.CreateSkeleton(4u);
            const SkeletonStore::SystemTickScope systemTick(store);
            store.SkeletonWritten(skeletonId);
        },
        "must not change while a system tick is in progress");

    EXPECT_DEATH(
        {
            auto& store = SkeletonStore::Instance();
            const uint32_t skeletonId = store.CreateSkeleton(4u);
            const SkeletonStore::SystemTickScope systemTick(store);
            store.EnsureSizes(skeletonId, 8u);
        },
        "must not change while a system tick is in progress");
}
#endif

// --- The skeleton of a model that is read again ---

namespace
{
const std::filesystem::path kSkinnedModelPath("synthetic://read_again_skin.gltf");

// Reads a new object of the model and gives its skeleton id; the object ends at the return.
uint32_t ReadModelOnce(const GameEngine::GUID& model, uint32_t jointCount)
{
    GameEngine::ModelAsset asset(model, kSkinnedModelPath);
    EXPECT_TRUE(asset.LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(jointCount)));
    return asset.GetSkeletonId();
}
} // namespace

TEST(ModelSkeletonTest, TenReadsOfOneModelMakeOneSkeleton)
{
    auto& store = SkeletonStore::Instance();
    const GameEngine::GUID model = GameEngine::GUID::Generate();
    const uint32_t skeletonId = ReadModelOnce(model, 4u);
    ASSERT_NE(skeletonId, 0u);
    const uint32_t countAfterFirstRead = store.GetCount();
    const uint32_t runtimeId = store.CreateRuntime(skeletonId);
    const uint64_t stamp = store.GetSkeletonWriteStamp(skeletonId);

    for (int read = 0; read < 9; ++read)
        EXPECT_EQ(ReadModelOnce(model, 4u), skeletonId) << "read " << read + 2;

    // The parse of each read uses one id that went back; the kept skeleton is never written again.
    EXPECT_LE(store.GetCount(), countAfterFirstRead + 1u);
    EXPECT_EQ(store.GetSkeletonWriteStamp(skeletonId), stamp);
    EXPECT_EQ(store.GetRuntimeSkeletonId(runtimeId), skeletonId);
    ASSERT_NE(store.GetRuntime(runtimeId), nullptr);
    EXPECT_EQ(store.GetRuntime(runtimeId)->CompactSkinMatrices.size(), 4u * 16u);
    store.ReleaseRuntime(runtimeId);
}

TEST(ModelSkeletonTest, TenReloadsThroughAStagedCopyAddAtMostOneSkeleton)
{
    auto& store = SkeletonStore::Instance();
    const GameEngine::GUID model = GameEngine::GUID::Generate();
    GameEngine::ModelAsset live(model, kSkinnedModelPath);
    ASSERT_TRUE(live.LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(4u)));
    const uint32_t liveSkeletonId = live.GetSkeletonId();
    const uint32_t countBeforeReloads = store.GetCount();

    for (uint32_t reload = 0; reload < 10u; ++reload)
    {
        const uint32_t jointCount = 4u + reload % 2u;
        GameEngine::ModelAsset staged(model, kSkinnedModelPath);
        ASSERT_TRUE(staged.LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(jointCount)));
        ASSERT_TRUE(live.AdoptReload(staged));
        EXPECT_EQ(staged.GetSkeletonId(), 0u);
        EXPECT_EQ(live.GetSkeletonId(), liveSkeletonId);
        EXPECT_EQ(store.Get(liveSkeletonId)->SkinJointCount, jointCount);
    }
    EXPECT_LE(store.GetCount(), countBeforeReloads + 1u);
}

TEST(ModelSkeletonTest, AStagedCopyBesideALiveModelLeavesItsSkeletonAlone)
{
    auto& store = SkeletonStore::Instance();
    const GameEngine::GUID model = GameEngine::GUID::Generate();
    const uint32_t keptSkeletonId = ReadModelOnce(model, 4u);
    GameEngine::ModelAsset live(model, kSkinnedModelPath);
    ASSERT_TRUE(live.LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(4u)));
    const uint32_t liveSkeletonId = live.GetSkeletonId();
    ASSERT_EQ(liveSkeletonId, keptSkeletonId);
    const uint64_t stamp = store.GetSkeletonWriteStamp(liveSkeletonId);

    for (const uint32_t jointCount : {4u, 6u})
    {
        GameEngine::ModelAsset staged(model, kSkinnedModelPath);
        ASSERT_TRUE(staged.LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(jointCount)));
        EXPECT_NE(staged.GetSkeletonId(), liveSkeletonId) << jointCount << " joints";
        EXPECT_EQ(store.Get(liveSkeletonId)->SkinJointCount, 4u);
        EXPECT_EQ(store.GetSkeletonWriteStamp(liveSkeletonId), stamp);
    }
}

TEST(ModelSkeletonTest, AModelWhoseBonesChangeGetsOneSkeletonForEachSetOfBones)
{
    auto& store = SkeletonStore::Instance();
    const GameEngine::GUID model = GameEngine::GUID::Generate();
    const uint32_t firstSkeletonId = ReadModelOnce(model, 4u);
    const uint64_t stamp = store.GetSkeletonWriteStamp(firstSkeletonId);

    const uint32_t changedSkeletonId = ReadModelOnce(model, 6u);
    EXPECT_NE(changedSkeletonId, firstSkeletonId);
    EXPECT_EQ(store.Get(changedSkeletonId)->SkinJointCount, 6u);
    EXPECT_EQ(store.Get(firstSkeletonId)->SkinJointCount, 4u);
    EXPECT_EQ(store.GetSkeletonWriteStamp(firstSkeletonId), stamp);
    EXPECT_EQ(ReadModelOnce(model, 6u), changedSkeletonId);
    EXPECT_EQ(ReadModelOnce(model, 4u), firstSkeletonId);
}

TEST(ModelSkeletonTest, ReadsWhileTheObjectBeforeIsHeldUseTwoSkeletons)
{
    const GameEngine::GUID model = GameEngine::GUID::Generate();
    auto held = std::make_unique<GameEngine::ModelAsset>(model, kSkinnedModelPath);
    ASSERT_TRUE(held->LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(4u)));
    std::set<uint32_t> skeletonIds{held->GetSkeletonId()};

    for (int read = 0; read < 6; ++read)
    {
        auto next = std::make_unique<GameEngine::ModelAsset>(model, kSkinnedModelPath);
        ASSERT_TRUE(next->LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(4u)));
        skeletonIds.insert(next->GetSkeletonId());
        held = std::move(next); // The object before ends only after the next one is read.
    }
    EXPECT_EQ(skeletonIds.size(), 2u);
}

TEST(ModelSkeletonTest, AnAdoptionGivesBackTheStagedIdUnderTheStagedModel)
{
    auto& store = SkeletonStore::Instance();
    const GameEngine::GUID liveModel = GameEngine::GUID::Generate();
    const GameEngine::GUID stagedModel = GameEngine::GUID::Generate();
    const uint32_t keptSkeletonId = ReadModelOnce(stagedModel, 4u);
    GameEngine::ModelAsset live(liveModel, kSkinnedModelPath);
    ASSERT_TRUE(live.LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(4u)));

    GameEngine::ModelAsset staged(stagedModel, kSkinnedModelPath);
    ASSERT_TRUE(staged.LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(4u)));
    ASSERT_EQ(staged.GetSkeletonId(), keptSkeletonId);
    ASSERT_TRUE(live.AdoptReload(staged));
    for (int create = 0; create < 8; ++create)
        EXPECT_NE(store.CreateSkeleton(1u), keptSkeletonId);
}

TEST(ModelSkeletonTest, TwoModelsWithTheSameBonesNeverShareASkeleton)
{
    const GameEngine::GUID first = GameEngine::GUID::Generate();
    const GameEngine::GUID second = GameEngine::GUID::Generate();
    const uint32_t firstSkeletonId = ReadModelOnce(first, 4u);
    EXPECT_NE(ReadModelOnce(second, 4u), firstSkeletonId);
    EXPECT_EQ(ReadModelOnce(first, 4u), firstSkeletonId);
}

TEST(ModelSkeletonTest, AReloadNeverGivesBackTheSkeletonThatTheStoreKeeps)
{
    auto& store = SkeletonStore::Instance();
    const GameEngine::GUID model = GameEngine::GUID::Generate();
    auto heldElsewhere = std::make_unique<GameEngine::ModelAsset>(model, kSkinnedModelPath);
    ASSERT_TRUE(heldElsewhere->LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(4u)));
    const uint32_t keptSkeletonId = heldElsewhere->GetSkeletonId();

    // A new object loads while the first one is held, so it parses into its own id. The store keeps the first id
    // when its object ends.
    GameEngine::ModelAsset live(model, kSkinnedModelPath);
    ASSERT_TRUE(live.LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(4u)));
    ASSERT_NE(live.GetSkeletonId(), keptSkeletonId);
    heldElsewhere.reset();

    // The staged copy of a reload takes the kept skeleton; the adoption must not give it back.
    GameEngine::ModelAsset staged(model, kSkinnedModelPath);
    ASSERT_TRUE(staged.LoadFromData(GameEngine::TestFiles::FlatSkinnedGltfBytes(4u)));
    ASSERT_EQ(staged.GetSkeletonId(), keptSkeletonId);
    const uint64_t stamp = store.GetSkeletonWriteStamp(keptSkeletonId);
    ASSERT_TRUE(live.AdoptReload(staged));
    EXPECT_EQ(staged.GetSkeletonId(), keptSkeletonId);
    for (int create = 0; create < 8; ++create)
        EXPECT_NE(store.CreateSkeleton(1u), keptSkeletonId);
    EXPECT_EQ(store.GetSkeletonWriteStamp(keptSkeletonId), stamp);
}
