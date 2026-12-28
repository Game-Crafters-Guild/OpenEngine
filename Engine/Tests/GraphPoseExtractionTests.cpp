// A character that an animation graph poses, from the graph to the row that the GPU draws: AnimationGraphSystem writes
// the palette, SkinningUploadSystem publishes it, and each extraction lane gives its offset to the row.

#include "ExtractionHarness.h"

#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Animation/Nodes/ClipPlayerNode.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Components/Animation/Animator.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/MeshGPUData.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/GPUScene.h"

#include <array>
#include <filesystem>
#include <memory>
#include <vector>

namespace GameEngine::Testing::ExtractionFastPath
{
namespace
{
constexpr uint32 kJoints = 2;
constexpr std::size_t kFloatsPerMatrix = 16;
constexpr std::size_t kTranslationX = 12;
constexpr float32 kGraphX = 2.0f;

// Holds the first bone at `x`.
SharedPtr<AnimationClip> MakeClip(float32 x)
{
    AnimKeyframe key{};
    key.translation[0] = x;
    AnimChannel channel{};
    channel.path = AnimPath::Translation;
    channel.keys = {key};
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://GraphPose"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{channel}, 1.0f);
    return clip;
}

uint64 MakeGraph()
{
    auto node = std::make_unique<Animation::ClipPlayerNode>();
    node->SetClip(MakeClip(kGraphX));
    auto player = std::make_unique<Animation::AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    return Animation::AnimationGraphStore::Instance().Create(std::move(player));
}

/// A character as a model spawns it: the Animator on the root, and two skinned meshes that share one runtime.
class GraphPoseExtractionTest : public ExtractionFastPathTest
{
protected:
    void SetUp() override
    {
        ExtractionFastPathTest::SetUp();
        if (IsSkipped())
            return;
        ASSERT_TRUE(m_Harness.Initialize(m_Device, true));
        m_Harness.world->RegisterOnCapture<AnimatorRef>(&Playback::CaptureTimes);
        Animation::AnimationGraphStore::Instance().ClearForTest();
        auto& store = SkeletonStore::Instance();
        const uint32 skeletonId = store.CreateSkeleton(kJoints);
        SkeletonData* skeleton = store.Get(skeletonId);
        ASSERT_NE(skeleton, nullptr);
        skeleton->Parent = {-1, 0};
        for (uint32 joint = 0; joint < kJoints; ++joint)
            SetIdentityMatrix(&skeleton->InverseBind[joint * kFloatsPerMatrix]);
        skeleton->RestTranslation = {0.0f, 0.0f, 0.0f, 0.0f, 0.5f, 0.0f};
        skeleton->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
        skeleton->RestScale = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
        m_RuntimeId = store.CreateRuntime(skeletonId);
        ASSERT_NE(m_RuntimeId, 0u);

        m_Root = World().CreateEntity();
        World().AddComponentImmediate(m_Root, MakeTransformAt(0.0f, 0.0f, 0.0f));
        for (std::size_t i = 0; i < m_Meshes.size(); ++i)
        {
            ECS::Entity mesh = SpawnAnimatedPart(m_Harness, static_cast<float>(i), skeletonId, m_RuntimeId);
            mesh.Set(AnimatorRef{});
            mesh.Set(Parent{m_Root});
            m_Meshes[i] = mesh.GetHandle();
        }
        World().AddComponentImmediate(m_Root, Animator{});
        World().ProcessCommands();
    }

    void TearDown() override { Animation::AnimationGraphStore::Instance().ClearForTest(); }

    ECS::World& World() { return *m_Harness.world; }
    const RenderExtractionStats& Stats() const { return m_Harness.Stats(); }
    const SkeletonRuntimeState& Runtime() const { return *SkeletonStore::Instance().GetRuntime(m_RuntimeId); }

    void StartGraph() { StartGraph(m_Root); }

    void StartGraph(ECS::EntityHandle character)
    {
        Animator animator{};
        animator.source = AnimatorPlaybackSource::Graph;
        animator.graphRuntimeId = MakeGraph();
        World().AddComponentImmediate(character, animator);
    }

    // One frame in the order of the schedule: the graphs, the clips, the upload of the palettes, the hierarchy, the
    // extraction. `switchedOnLate` comes on after the upload, as in a hook of the game after the simulation. With
    // m_GraphsRun off, the graph system does not run, as when it is switched off for a frame.
    void Frame(ECS::EntityHandle switchedOnLate = {})
    {
        m_Harness.rs.GetWorldDrawBuilder().BeginFrame();
        BeginPaletteFrame(m_Harness, ++m_FrameIndex);
        if (m_GraphsRun)
            m_Graphs.Update(World(), kDt);
        m_Clips.Update(World(), kDt);
        m_Upload.Update(World(), kDt);
        m_Harness.rs.GetSkinPaletteAtlas().EndFrame();
        if (switchedOnLate.IsValid())
            World().SetEntityEnabledImmediate(switchedOnLate, true);
        m_Harness.StepFrame();
    }

    void RunToTheFastLane()
    {
        for (int i = 0; i < 6; ++i)
            Frame();
        ASSERT_EQ(Stats().FastFrame, 1u);
    }

    const GPUInstance& Row(ECS::EntityHandle mesh)
    {
        return m_Harness.rs.GetGPUScene()->GetInstances()[World().GetComponent<MeshGPUData>(mesh)->instanceIndex];
    }
    // A row that draws nothing keeps its slot, with no mesh.
    bool IsDrawn(ECS::EntityHandle mesh) { return Row(mesh).meshIndex != 0xFFFFFFFFu; }
    uint32 DrawnOffset(ECS::EntityHandle mesh) { return Row(mesh).skinPaletteOffset; }

    float32 PosedX() const { return Runtime().CompactSkinMatrices[kTranslationX]; }

    // The motion record of `mesh` that the frames after `since` movers listed, or null.
    const RenderServices::FrameMoverRecord* MoverOf(ECS::EntityHandle mesh, std::size_t since)
    {
        const auto movers = m_Harness.rs.GetFrameMovers();
        const uint32 instance = World().GetComponent<MeshGPUData>(mesh)->instanceIndex;
        const RenderServices::FrameMoverRecord* found = nullptr;
        for (std::size_t i = since; i < movers.size(); ++i)
            if (movers[i].InstanceIndex == instance)
                found = &movers[i];
        return found;
    }

    void ExpectThePoseOfTheGraph(ECS::EntityHandle mesh)
    {
        EXPECT_NE(DrawnOffset(mesh), SkinPaletteAtlas::kIdentityPaletteOffsetBones) << "drawn in the bind pose";
        EXPECT_EQ(DrawnOffset(mesh), Runtime().AtlasPaletteOffsetBones);
        EXPECT_TRUE(Runtime().AtlasPaletteWrittenThisFrame) << "the row reads a range that nothing wrote";
        EXPECT_TRUE(IsDrawn(mesh));
        EXPECT_FLOAT_EQ(PosedX(), kGraphX);
    }

    void ExpectTheBindPose(ECS::EntityHandle mesh)
    {
        EXPECT_EQ(DrawnOffset(mesh), SkinPaletteAtlas::kIdentityPaletteOffsetBones);
        EXPECT_FALSE(World().GetComponent<AnimatorRef>(mesh)->HasComputedPose());
    }

    ExtractionHarness m_Harness;
    SkinningUploadSystem m_Upload{&m_Harness.rs};
    AnimationGraphSystem m_Graphs{&m_Harness.rs};
    AnimationSystem m_Clips{nullptr};
    ECS::EntityHandle m_Root;
    std::array<ECS::EntityHandle, 2> m_Meshes;
    uint32 m_RuntimeId = 0;
    uint32 m_FrameIndex = 0;
    bool m_GraphsRun = true;
};

struct EndOfAGraph
{
    const char* Name;
    void (*End)(ECS::World& world, ECS::EntityHandle root);
};

constexpr EndOfAGraph kEndsOfAGraph[] = {
    {"the source changes", [](ECS::World& world, ECS::EntityHandle root)
     { world.GetComponentForWrite<Animator>(root)->source = AnimatorPlaybackSource::Clip; }},
    {"the Animator is not active",
     [](ECS::World& world, ECS::EntityHandle root) { world.GetComponentForWrite<Animator>(root)->active = false; }},
    {"the game stops the Animator", [](ECS::World& world, ECS::EntityHandle root)
     { world.GetComponentForWrite<Animator>(root)->pendingCommand = AnimatorPlaybackCommand::Stop; }},
    {"the Animator leaves the entity",
     [](ECS::World& world, ECS::EntityHandle root) { world.RemoveComponentImmediate<Animator>(root); }},
};
} // namespace

TEST_F(GraphPoseExtractionTest, TheFirstFrameOfACharacterDrawsThePoseOfItsGraph)
{
    StartGraph();
    Frame();
    EXPECT_EQ(Stats().FastFrame, 0u) << "premise: the full lane drew the frame";
    for (const ECS::EntityHandle mesh : m_Meshes)
        ExpectThePoseOfTheGraph(mesh);
}

TEST_F(GraphPoseExtractionTest, AGraphThatStartsInAFastFrameIsDrawnInThatFrame)
{
    RunToTheFastLane();
    for (const ECS::EntityHandle mesh : m_Meshes)
        ExpectTheBindPose(mesh);

    StartGraph();
    Frame();
    EXPECT_EQ(Stats().FastFrame, 1u);
    for (const ECS::EntityHandle mesh : m_Meshes)
        ExpectThePoseOfTheGraph(mesh);

    const ComponentTypeId animatorRef = GetComponentTypeId<AnimatorRef>();
    const uint64 stamp = World().GetEntityColumnVersion(m_Meshes[0], animatorRef);
    Frame();
    EXPECT_EQ(Stats().FastFrame, 1u);
    EXPECT_EQ(Stats().SubsetReadCount, 0u) << "a graph that plays on changes no input of the row";
    EXPECT_EQ(World().GetEntityColumnVersion(m_Meshes[0], animatorRef), stamp) << "a steady graph writes no component";
    for (const ECS::EntityHandle mesh : m_Meshes)
        ExpectThePoseOfTheGraph(mesh);
}

TEST_F(GraphPoseExtractionTest, TheBindPoseComesBackInTheFrameInWhichTheGraphEnds)
{
    for (const EndOfAGraph& way : kEndsOfAGraph)
    {
        SCOPED_TRACE(way.Name);
        StartGraph();
        RunToTheFastLane();
        ExpectThePoseOfTheGraph(m_Meshes[0]);

        way.End(World(), m_Root);
        Frame();
        for (const ECS::EntityHandle mesh : m_Meshes)
            ExpectTheBindPose(mesh);
        EXPECT_FLOAT_EQ(PosedX(), 0.0f) << "the runtime keeps the last pose";
    }
}

// A rider with a graph under a mount with a clip: the start of the mount fills the rider's parts too, and the graph
// takes them back in the first frame.
TEST_F(GraphPoseExtractionTest, ARiderWithAGraphIsPosedByItWhenTheMountAboveItStartsAClip)
{
    constexpr float32 kMountX = 5.0f;
    const GUID clip = GUID::Generate();
    const uint32 clipIndex = ClipStore::Instance().RegisterRuntimeClip(clip, MakeClip(kMountX));
    ASSERT_NE(clipIndex, 0u);
    const uint32 skeletonId = World().GetComponent<SkeletonRef>(m_Meshes[0])->skeletonId;
    const uint32 mountRuntime = SkeletonStore::Instance().CreateRuntime(skeletonId);
    ECS::Entity mount = SpawnAnimatedPart(m_Harness, 3.0f, skeletonId, mountRuntime);
    mount.Set(AnimatorRef{});
    Animator plays{};
    plays.SelectClip(clip);
    mount.Set(plays);
    World().AddComponentImmediate(m_Root, Parent{mount.GetHandle()});
    StartGraph();
    World().ProcessCommands();

    AssetManager assets;
    BootstrapSceneAnimators(World(), assets);
    for (const ECS::EntityHandle mesh : m_Meshes)
        EXPECT_EQ(World().GetComponent<AnimatorRef>(mesh)->ClipIndex, clipIndex) << "before the first frame";
    for (int frame = 0; frame < 2; ++frame)
    {
        SCOPED_TRACE(frame);
        Frame();
        for (const ECS::EntityHandle mesh : m_Meshes)
        {
            EXPECT_TRUE(World().GetComponent<AnimatorRef>(mesh)->PosedByGraph);
            EXPECT_EQ(World().GetComponent<AnimatorRef>(mesh)->ClipIndex, 0u);
            ExpectThePoseOfTheGraph(mesh);
        }
        EXPECT_EQ(World().GetComponent<AnimatorRef>(mount.GetHandle())->ClipIndex, clipIndex);
        EXPECT_FLOAT_EQ(SkeletonStore::Instance().GetRuntime(mountRuntime)->CompactSkinMatrices[kTranslationX], kMountX);
    }
}

TEST_F(GraphPoseExtractionTest, AMeshThatLeavesTheCharacterShowsItsBindPose)
{
    StartGraph();
    RunToTheFastLane();
    World().AddComponentImmediate(m_Meshes[1], Parent{});
    Frame();
    ExpectThePoseOfTheGraph(m_Meshes[0]);
    ExpectTheBindPose(m_Meshes[1]);
}

TEST_F(GraphPoseExtractionTest, AClipTakesOverFromAGraphWithoutABindPoseBetween)
{
    constexpr float32 kClipX = 3.0f;
    const uint32 clip = ClipStore::Instance().RegisterRuntimeClip(GUID::Generate(), MakeClip(kClipX));
    ASSERT_NE(clip, 0u);
    StartGraph();
    RunToTheFastLane();
    World().GetComponentForWrite<Animator>(m_Root)->source = AnimatorPlaybackSource::Clip;
    for (const ECS::EntityHandle mesh : m_Meshes)
        World().GetComponentForWrite<AnimatorRef>(mesh)->ClipIndex = clip;
    Frame();
    EXPECT_FLOAT_EQ(PosedX(), kClipX);
    for (const ECS::EntityHandle mesh : m_Meshes)
    {
        EXPECT_NE(DrawnOffset(mesh), SkinPaletteAtlas::kIdentityPaletteOffsetBones);
        EXPECT_EQ(DrawnOffset(mesh), Runtime().AtlasPaletteOffsetBones);
        World().GetComponentForWrite<AnimatorRef>(mesh)->ClipIndex = 0u;
    }
    Frame();
    for (const ECS::EntityHandle mesh : m_Meshes)
        ExpectTheBindPose(mesh);
}

// The game switches a character on after the graphs ran. Its runtime published no palette in that frame.
TEST_F(GraphPoseExtractionTest, ACharacterThatComesOnLateInAFrameIsFirstDrawnInThePoseOfItsGraph)
{
    World().SetEntityEnabledImmediate(m_Meshes[1], false);
    StartGraph(m_Meshes[0]);
    RunToTheFastLane();
    World().SetEntityEnabledImmediate(m_Meshes[0], false);
    Frame();
    Frame();
    ASSERT_FALSE(IsDrawn(m_Meshes[0]));

    Frame(m_Meshes[0]);
    EXPECT_FALSE(IsDrawn(m_Meshes[0])) << "drawn without a pose";
    Frame();
    ExpectThePoseOfTheGraph(m_Meshes[0]);
}

TEST_F(GraphPoseExtractionTest, ACharacterThatWasOffForOneFrameHasNoMotionFromTheBindPose)
{
    World().SetEntityEnabledImmediate(m_Meshes[1], false);
    StartGraph(m_Meshes[0]);
    RunToTheFastLane();
    World().SetEntityEnabledImmediate(m_Meshes[0], false);
    Frame();
    World().SetEntityEnabledImmediate(m_Meshes[0], true);
    Frame();
    ExpectThePoseOfTheGraph(m_Meshes[0]);
    EXPECT_FALSE(Runtime().PrevAtlasPaletteValid);
}

TEST_F(GraphPoseExtractionTest, AGraphThatEndsWhileItsCharacterIsOffLeavesTheBindPose)
{
    World().SetEntityEnabledImmediate(m_Meshes[1], false);
    StartGraph(m_Meshes[0]);
    RunToTheFastLane();
    World().SetEntityEnabledImmediate(m_Meshes[0], false);
    Frame();
    World().RemoveComponentImmediate<Animator>(m_Meshes[0]);
    Frame();
    World().SetEntityEnabledImmediate(m_Meshes[0], true);
    Frame();
    EXPECT_TRUE(IsDrawn(m_Meshes[0]));
    ExpectTheBindPose(m_Meshes[0]);
    EXPECT_FLOAT_EQ(PosedX(), 0.0f);
}

// The graph does not pose the copy of one mesh, so the copy does not keep the mark.
TEST_F(GraphPoseExtractionTest, ACopyOfAMeshThatAGraphPosesHasNoComputedPose)
{
    StartGraph();
    Frame();
    ASSERT_TRUE(World().GetComponent<AnimatorRef>(m_Meshes[0])->HasComputedPose());
    const ECS::EntityHandle copy = World().CloneEntityBytes(m_Meshes[0]);
    EXPECT_FALSE(World().GetComponent<AnimatorRef>(copy)->HasComputedPose());
}

TEST_F(GraphPoseExtractionTest, AGraphThatPlaysPairsEachPoseWithTheFrameBefore)
{
    StartGraph();
    RunToTheFastLane();
    const uint32 lastFrame = Runtime().AtlasPaletteOffsetBones;
    const std::size_t moversBefore = m_Harness.rs.GetFrameMovers().size();
    Frame();
    EXPECT_EQ(Stats().FastFrame, 1u);
    ExpectThePoseOfTheGraph(m_Meshes[0]);
    const RenderServices::FrameMoverRecord* mover = MoverOf(m_Meshes[0], moversBefore);
    ASSERT_NE(mover, nullptr) << "a row that a skin palette deforms is a mover";
    EXPECT_EQ(mover->SkinPaletteOffset, Runtime().AtlasPaletteOffsetBones);
    EXPECT_EQ(mover->PrevSkinPaletteOffset, lastFrame) << "a graph that posed the row last frame pairs its pose with it";
}

// A frame in which the graph system does not run keeps the mark, as a clip keeps its pose in a frame with no write.
TEST_F(GraphPoseExtractionTest, AFrameWithoutAGraphUpdateKeepsThePoseOfTheGraph)
{
    StartGraph();
    RunToTheFastLane();
    m_GraphsRun = false;
    Frame();
    for (const ECS::EntityHandle mesh : m_Meshes)
        ExpectThePoseOfTheGraph(mesh);
    m_GraphsRun = true;
    Frame();
    for (const ECS::EntityHandle mesh : m_Meshes)
        ExpectThePoseOfTheGraph(mesh);
}

// A structural change looks again at the parts that are off. The parts that the graphs pose in this frame and the
// last one keep their mark.
TEST_F(GraphPoseExtractionTest, APartThatIsOffDoesNotEndThePoseOfAnotherCharacter)
{
    StartGraph(m_Meshes[0]);
    StartGraph(m_Meshes[1]);
    RunToTheFastLane();
    World().SetEntityEnabledImmediate(m_Meshes[1], false);
    Frame();
    Frame();
    World().AddComponentImmediate(World().CreateEntity(), MakeTransformAt(5.0f, 0.0f, 0.0f)); // a structural change
    Frame();
    ExpectThePoseOfTheGraph(m_Meshes[0]);
    EXPECT_TRUE(World().GetComponent<AnimatorRef>(m_Meshes[1])->HasComputedPose()) << "a part that is off keeps its mark";
}

TEST_F(GraphPoseExtractionTest, AWarmFrameOfAGraphCharacterAsksTheHeapForNothing)
{
    StartGraph();
    for (int i = 0; i < 40; ++i)
        Frame();
    ASSERT_EQ(Stats().FastFrame, 1u);
    uint64 requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::Process);
        Frame();
        requests = scope.Count();
    }
    ExpectThePoseOfTheGraph(m_Meshes[0]);
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}
} // namespace GameEngine::Testing::ExtractionFastPath
