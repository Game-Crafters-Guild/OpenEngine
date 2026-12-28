// TransformHistoryCut: an entity that a teleport, a re-parent or a hold moves in one frame draws no motion in that
// frame. Each extraction lane writes the current model matrix as the previous one for a cut row, a cut skinned row
// has no previous skin palette, and the frame after the cut draws motion from the new pose again.

#include "ExtractionHarness.h"

#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/TransformHistoryCut.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Rendering/Core/GPUScene.h"

#include <cstring>

namespace GameEngine::Testing::ExtractionFastPath
{
namespace
{
class TransformHistoryCutTest : public ExtractionFastPathTest
{
};

constexpr uint32 kFirstPaletteOffset = 64u;
constexpr uint32 kSecondPaletteOffset = 128u;
constexpr uint32 kThirdPaletteOffset = 192u;

uint32 SlotOf(const ExtractionHarness& h, ECS::EntityHandle e)
{
    const auto* meshGpu = h.world->GetComponent<MeshGPUData>(e);
    return meshGpu ? meshGpu->instanceIndex : GPUScene::kInvalidInstanceIndex;
}

const GPUInstance& RowOf(const ExtractionHarness& h, ECS::EntityHandle e)
{
    return h.rs.GetGPUScene()->GetInstances()[SlotOf(h, e)];
}

// A byte compare: a change of the sign of a zero is a difference.
bool SameMatrix(const Mathematics::Matrix4x4& a, const Mathematics::Matrix4x4& b)
{
    return std::memcmp(a.Data(), b.Data(), sizeof(float) * 16) == 0;
}

// The last mover record of `slot` listed after the first `from` records, or null. The harness does not begin a
// draw frame, so the list grows across steps.
const RenderServices::FrameMoverRecord* FindMover(const ExtractionHarness& h, std::size_t from, uint32 slot)
{
    const auto movers = h.rs.GetFrameMovers();
    for (std::size_t i = movers.size(); i > from; --i)
    {
        if (movers[i - 1].InstanceIndex == slot)
            return &movers[i - 1];
    }
    return nullptr;
}

// One extraction run without the frame-start command flush: the tags that the last run queued for removal stay.
// The engine flushes once per frame, so this is the shape of a second extraction run in one frame.
void RunExtractionWithoutFlush(ExtractionHarness& h)
{
    h.hierarchy.Update(*h.world, kDt);
    h.extraction->Update(*h.world, kDt);
    h.world->SwapComponentDirtyFeed();
}

// One extraction run with no command flush and no feed swap, as the editor's passive refresh runs it
// (EngineCore::StepRenderingLoop): a second call runs in the dirty-feed window of the first.
void RunExtractionInTheSameWindow(ExtractionHarness& h)
{
    h.hierarchy.Update(*h.world, kDt);
    h.extraction->Update(*h.world, kDt);
}

// Gives `e` a one-joint skeleton, a runtime and an active clip, so it draws with a skin palette that has a previous
// frame: the first offset is aged into the previous field and the second one is current. Returns the runtime id.
uint32 MakeAnimatedSkinned(ExtractionHarness& h, ECS::Entity& e)
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(1);
    if (auto* skeleton = store.Get(skeletonId))
    {
        skeleton->Parent = {-1};
        skeleton->InverseBind.resize(16);
        SetIdentityMatrix(skeleton->InverseBind.data());
        skeleton->BindPose.resize(16);
        SetIdentityMatrix(skeleton->BindPose.data());
        skeleton->RestTranslation = {0.0f, 0.0f, 0.0f};
        skeleton->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f};
        skeleton->RestScale = {1.0f, 1.0f, 1.0f};
        skeleton->SkinJointCount = 1;
        skeleton->JointNodes = {0};
    }
    const uint32 runtimeId = store.CreateRuntime(skeletonId);
    if (auto* runtime = store.GetRuntime(runtimeId))
    {
        runtime->CompactSkinMatrices.Write().resize(12, 0.0f);
        runtime->SetAtlasPaletteOffset(kFirstPaletteOffset);
        store.RollPaletteOffsets();
        runtime->SetAtlasPaletteOffset(kSecondPaletteOffset);
    }
    SkinnedMeshRenderer smr{};
    smr.skeletonId = skeletonId;
    e.Set(smr);
    SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = skeletonId;
    skeletonRef.runtimeId = runtimeId;
    e.Set(skeletonRef);
    AnimatorRef animator{};
    animator.ClipIndex = 1;
    e.Set(animator);
    h.world->ProcessCommands();
    return runtimeId;
}

// A parent that jumps in the frame of its cut, and its child, on the lane that prepares records: the full lane, or
// the delta lane that a structural change of a fast-path world takes.
void CheckCutOnTheRecordLane(Rendering::IDevice* device, bool fastPath)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(device, fastPath));
    ECS::Entity parent = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity child = h.SpawnRenderable(1.0f, 0.0f, 0.0f);
    child.Set(Parent{parent.GetHandle()});
    h.world->ProcessCommands();
    if (fastPath)
        ASSERT_TRUE(h.PrimeToFastPath());
    else
    {
        h.StepFrame();
        h.StepFrame();
    }
    const uint32 parentSlot = SlotOf(h, parent.GetHandle());
    const uint32 childSlot = SlotOf(h, child.GetHandle());
    ASSERT_NE(parentSlot, GPUScene::kInvalidInstanceIndex);
    ASSERT_NE(childSlot, GPUScene::kInvalidInstanceIndex);

    std::size_t moversBefore = h.rs.GetFrameMovers().size();
    h.StepFrame(
        [&h, &parent]
        {
            parent.Set(MakeTransformAt(0.0f, 40.0f, 0.0f));
            CutTransformHistory(*h.world, parent.GetHandle());
        });
    if (fastPath)
        EXPECT_EQ(h.Stats().DeltaFrame, 1u) << "the cut is a structural change: the delta lane takes the frame";
    else
        EXPECT_EQ(h.Stats().FastFrame, 0u);
    for (const ECS::EntityHandle e : {parent.GetHandle(), child.GetHandle()})
    {
        const GPUInstance& row = RowOf(h, e);
        EXPECT_FLOAT_EQ(row.transform.Data()[13], 40.0f) << "the row did not follow the jump";
        EXPECT_TRUE(SameMatrix(row.prevTransform, row.transform)) << "the cut row draws motion from the old pose";
        EXPECT_EQ(FindMover(h, moversBefore, SlotOf(h, e)), nullptr) << "a cut rigid row is listed as a mover";
    }

    // The next frame: the tags are gone and the rows draw motion from the pose of the cut frame.
    const Mathematics::Matrix4x4 cutParent = RowOf(h, parent.GetHandle()).transform;
    const Mathematics::Matrix4x4 cutChild = RowOf(h, child.GetHandle()).transform;
    moversBefore = h.rs.GetFrameMovers().size();
    h.StepFrame([&parent] { parent.Set(MakeTransformAt(0.0f, 41.0f, 0.0f)); });
    EXPECT_EQ(h.world->GetComponent<TransformHistoryCut>(parent.GetHandle()), nullptr) << "the cut outlived its frame";
    EXPECT_EQ(h.world->GetComponent<TransformHistoryCut>(child.GetHandle()), nullptr) << "the cut outlived its frame";
    EXPECT_TRUE(SameMatrix(RowOf(h, parent.GetHandle()).prevTransform, cutParent));
    EXPECT_TRUE(SameMatrix(RowOf(h, child.GetHandle()).prevTransform, cutChild));
    EXPECT_NE(FindMover(h, moversBefore, parentSlot), nullptr) << "the move after the cut frame draws no motion";
    EXPECT_NE(FindMover(h, moversBefore, childSlot), nullptr) << "the move after the cut frame draws no motion";
}
} // namespace

TEST_F(TransformHistoryCutTest, ACutSubtreeDrawsNoMotionOnTheRecordLanesAndTheNextFrameSettles)
{
    {
        SCOPED_TRACE("the full lane");
        CheckCutOnTheRecordLane(m_Device, false);
    }
    {
        SCOPED_TRACE("the delta lane");
        CheckCutOnTheRecordLane(m_Device, true);
    }
}

TEST_F(TransformHistoryCutTest, ACutMoverDrawsNoMotionOnThePatchLane)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    CutTransformHistory(*h.world, mover.GetHandle());
    RunExtractionWithoutFlush(h);
    ASSERT_EQ(h.Stats().FastFrame, 0u) << "the cut is a structural change: a record lane takes its frame";

    const std::size_t moversBefore = h.rs.GetFrameMovers().size();
    *h.world->GetComponentForWrite<Transform>(mover.GetHandle()) = MakeTransformAt(0.0f, 30.0f, 0.0f);
    RunExtractionWithoutFlush(h);
    ASSERT_EQ(h.Stats().FastFrame, 1u) << "the move did not take the fast lane";
    ASSERT_EQ(h.Stats().FeedPatchedCount, 1u) << "the patch lane did not write the moved row";
    const GPUInstance& row = RowOf(h, mover.GetHandle());
    EXPECT_FLOAT_EQ(row.transform.Data()[13], 30.0f) << "the row did not follow the move";
    EXPECT_TRUE(SameMatrix(row.prevTransform, row.transform)) << "the patch lane drew motion for a cut row";
    EXPECT_EQ(FindMover(h, moversBefore, SlotOf(h, mover.GetHandle())), nullptr)
        << "the patch lane listed a cut row as a mover";
}

// The editor's passive refresh runs extraction a second time in one dirty-feed window. A cut made between the two runs
// removes the motion that the first run drew, though the second run sees no move and may not settle a stopped row.
TEST_F(TransformHistoryCutTest, ACutBetweenTwoRunsOfOneFeedWindowRemovesTheFirstRunsMotion)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    *h.world->GetComponentForWrite<Transform>(mover.GetHandle()) = MakeTransformAt(0.0f, 30.0f, 0.0f);
    RunExtractionInTheSameWindow(h);
    ASSERT_FALSE(SameMatrix(RowOf(h, mover.GetHandle()).prevTransform, RowOf(h, mover.GetHandle()).transform))
        << "positive control: the first run draws the move";

    CutTransformHistory(*h.world, mover.GetHandle());
    RunExtractionInTheSameWindow(h);
    ASSERT_EQ(h.Stats().FastFrame, 0u) << "the cut is a structural change: a record path takes the run";
    const GPUInstance& row = RowOf(h, mover.GetHandle());
    EXPECT_FLOAT_EQ(row.transform.Data()[13], 30.0f);
    EXPECT_TRUE(SameMatrix(row.prevTransform, row.transform)) << "the second run of the window kept the cut row's motion";
}

// A row that moved in the last frame and is cut, with no move, in the first run of the next window still settles:
// the cut does not stop the settle that a stopped row takes.
TEST_F(TransformHistoryCutTest, ARowCutTheFrameAfterItsMoveSettles)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    h.StepFrame([&mover] { mover.Set(MakeTransformAt(0.0f, 30.0f, 0.0f)); });
    ASSERT_FALSE(SameMatrix(RowOf(h, mover.GetHandle()).prevTransform, RowOf(h, mover.GetHandle()).transform))
        << "positive control: the frame of the move draws it";

    h.StepFrame([&h, &mover] { CutTransformHistory(*h.world, mover.GetHandle()); });
    ASSERT_EQ(h.Stats().FastFrame, 0u) << "the cut is a structural change: a record path takes the frame";
    const GPUInstance& row = RowOf(h, mover.GetHandle());
    EXPECT_FLOAT_EQ(row.transform.Data()[13], 30.0f);
    EXPECT_TRUE(SameMatrix(row.prevTransform, row.transform)) << "the cut row kept the motion of the frame before";
}

TEST_F(TransformHistoryCutTest, ACutSkinnedRowHasNoPreviousPaletteOnTheRecordLane)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, false));
    ECS::Entity character = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    const uint32 runtimeId = MakeAnimatedSkinned(h, character);
    ASSERT_NE(runtimeId, 0u);
    h.StepFrame();
    const uint32 slot = SlotOf(h, character.GetHandle());
    ASSERT_NE(slot, GPUScene::kInvalidInstanceIndex);

    std::size_t moversBefore = h.rs.GetFrameMovers().size();
    h.StepFrame(
        [&h, &character]
        {
            character.Set(MakeTransformAt(0.0f, 20.0f, 0.0f));
            CutTransformHistory(*h.world, character.GetHandle());
        });
    const RenderServices::FrameMoverRecord* cutMover = FindMover(h, moversBefore, slot);
    ASSERT_NE(cutMover, nullptr) << "a row with an active palette is listed as a mover";
    EXPECT_EQ(cutMover->SkinPaletteOffset, kSecondPaletteOffset);
    EXPECT_EQ(cutMover->PrevSkinPaletteOffset, RenderServices::kNoPreviousSkinPalette)
        << "a cut skinned row names last frame's palette";
    EXPECT_TRUE(SameMatrix(RowOf(h, character.GetHandle()).prevTransform, RowOf(h, character.GetHandle()).transform));

    // The next frame: the previous palette is last frame's again.
    auto& store = SkeletonStore::Instance();
    store.RollPaletteOffsets();
    store.GetRuntime(runtimeId)->SetAtlasPaletteOffset(kThirdPaletteOffset);
    moversBefore = h.rs.GetFrameMovers().size();
    h.StepFrame();
    const RenderServices::FrameMoverRecord* nextMover = FindMover(h, moversBefore, slot);
    ASSERT_NE(nextMover, nullptr);
    EXPECT_EQ(nextMover->PrevSkinPaletteOffset, kSecondPaletteOffset) << "the palette history did not resume";
    store.ReleaseRuntime(runtimeId);
}

TEST_F(TransformHistoryCutTest, ACutSkinnedRowDrawsNoMotionOnTheAlwaysRefreshLane)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity character = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    const uint32 runtimeId = MakeAnimatedSkinned(h, character);
    ASSERT_NE(runtimeId, 0u);
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint32 slot = SlotOf(h, character.GetHandle());
    ASSERT_NE(slot, GPUScene::kInvalidInstanceIndex);

    CutTransformHistory(*h.world, character.GetHandle());
    RunExtractionWithoutFlush(h);
    ASSERT_EQ(h.Stats().FastFrame, 0u) << "the cut is a structural change: a record lane takes its frame";

    const std::size_t moversBefore = h.rs.GetFrameMovers().size();
    *h.world->GetComponentForWrite<Transform>(character.GetHandle()) = MakeTransformAt(0.0f, 25.0f, 0.0f);
    RunExtractionWithoutFlush(h);
    ASSERT_EQ(h.Stats().FastFrame, 1u) << "the move did not take the fast lane";
    ASSERT_GE(h.Stats().SubsetRefreshedCount, 1u) << "the always-refresh lane did not write the moved row";
    const GPUInstance& row = RowOf(h, character.GetHandle());
    EXPECT_FLOAT_EQ(row.transform.Data()[13], 25.0f) << "the row did not follow the move";
    EXPECT_TRUE(SameMatrix(row.prevTransform, row.transform)) << "the always-refresh lane drew motion for a cut row";
    const RenderServices::FrameMoverRecord* mover = FindMover(h, moversBefore, slot);
    ASSERT_NE(mover, nullptr) << "a row with an active palette is listed as a mover";
    EXPECT_EQ(mover->PrevSkinPaletteOffset, RenderServices::kNoPreviousSkinPalette)
        << "the always-refresh lane named last frame's palette for a cut row";
    SkeletonStore::Instance().ReleaseRuntime(runtimeId);
}

// A still skinned row whose cut tag stays for more runs in the frame: no run poses a previous palette for it.
TEST_F(TransformHistoryCutTest, AStillCutSkinnedRowNamesNoPreviousPaletteOnTheAlwaysRefreshLane)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity character = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    const uint32 runtimeId = MakeAnimatedSkinned(h, character);
    ASSERT_NE(runtimeId, 0u);
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint32 slot = SlotOf(h, character.GetHandle());
    ASSERT_NE(slot, GPUScene::kInvalidInstanceIndex);

    CutTransformHistory(*h.world, character.GetHandle());
    RunExtractionWithoutFlush(h);
    ASSERT_EQ(h.Stats().FastFrame, 0u) << "the cut is a structural change: a record lane takes its frame";

    for (int run = 2; run <= 3; ++run)
    {
        const std::size_t moversBefore = h.rs.GetFrameMovers().size();
        RunExtractionWithoutFlush(h);
        ASSERT_EQ(h.Stats().FastFrame, 1u) << "run " << run << " did not take the fast lane";
        ASSERT_NE(h.world->GetComponent<TransformHistoryCut>(character.GetHandle()), nullptr)
            << "premise: the tag holds until the frame-start flush";
        const RenderServices::FrameMoverRecord* mover = FindMover(h, moversBefore, slot);
        ASSERT_NE(mover, nullptr) << "a row with an active palette is listed as a mover";
        EXPECT_EQ(mover->PrevSkinPaletteOffset, RenderServices::kNoPreviousSkinPalette)
            << "run " << run << " named last frame's palette for a still cut row";
    }
    SkeletonStore::Instance().ReleaseRuntime(runtimeId);
}

} // namespace GameEngine::Testing::ExtractionFastPath
