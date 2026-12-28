#include "Animation/AnimationEvent.h"
#include "Assets/AnimationClip.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/Playback/WorldPlayback.h"
#include "GltfTestFiles.h"
#include "PlaybackTestSteps.h"

#include <cmath>
#include <initializer_list>
#include <limits>
#include <string>

#include <gtest/gtest.h>

using namespace GameEngine;
namespace Playback = GameEngine::Engine::Renderer::Playback;

// The clip time of one part on its playback clock. A test sets the part's state in m_Animator; Tick re-anchors the
// part when the test changed the state, advances the world's clip clocks and reads the state back as a Snapshot, so
// m_Animator's anchors are the part's times after the tick.
class AnimatorClipTimeTests : public testing::Test
{
protected:
    void SetUp() override
    {
        Engine::Renderer::ClipStore::Instance().ClearForTest();
        const GUID guid = GUID::Generate();
        auto clip = MakeShared<AnimationClip>(guid, "Synthetic://ClipTime");
        clip->SetChannelsAndDurationForTest({}, 1.0f);
        Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(guid, clip);
        m_Animator.ClipIndex = Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(guid);
        ASSERT_NE(m_Animator.ClipIndex, 0u);
        m_Animator.Flags = Components::AnimatorRef::kFlag_Loop;
        m_Entity = m_World.CreateEntity();
    }

    void TearDown() override
    {
        Engine::Renderer::ClipStore::Instance().ClearForTest();
    }

    Engine::Renderer::PartPlayback* Tick(float seconds)
    {
        if (!m_Written || !Mathematics::SameBits(m_Animator, m_Read))
        {
            Playback::Reanchor(m_World, m_Entity, m_Animator);
            m_Written = true;
        }
        Engine::Renderer::PartPlayback* part = TestUtils::AdvancePlayback(m_World, m_Entity, seconds);
        m_Animator = Playback::Snapshot(m_World, m_Entity);
        m_Read = m_Animator;
        return part;
    }

    ECS::World m_World{nullptr};
    ECS::EntityHandle m_Entity;
    Components::AnimatorRef m_Animator;
    Components::AnimatorRef m_Read;
    bool m_Written = false;
};

TEST_F(AnimatorClipTimeTests, OrdinaryWrapPreservesTheRemainder)
{
    m_Animator.AnchorTime = 0.875f;
    Tick(0.25f);
    EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.125f);
}

TEST_F(AnimatorClipTimeTests, StepPastTwoToThe24LapsCompletes)
{
    m_Animator.Speed = 1.0e10f;
    Tick(1.0f);
    EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.0f);
}

TEST_F(AnimatorClipTimeTests, SeekPastTwoToThe24LapsCompletes)
{
    m_Animator.AnchorTime = 1.0e10f;
    Tick(0.0f);
    EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.0f);
}

TEST_F(AnimatorClipTimeTests, NonFiniteTimeRecoversToTheLapStart)
{
    for (float invalid : {std::numeric_limits<float>::quiet_NaN(),
                          std::numeric_limits<float>::infinity(),
                          -std::numeric_limits<float>::infinity()})
    {
        m_Animator.AnchorTime = invalid;
        Tick(0.0f);
        EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.0f);
    }
}

TEST_F(AnimatorClipTimeTests, OneShotInfiniteTimeRestartsAndCollectsEventsFromZero)
{
    auto& clips = Engine::Renderer::ClipStore::Instance();
    const GUID guid = GUID::Generate();
    const auto clip = MakeShared<AnimationClip>(guid, "one-shot.glb");
    const std::string data = TestFiles::ClipGlb(5, 4.0f,
        R"({"clip":{"schemaVersion":1,"events":[{"frame":1,"name":"early"},{"frame":3,"name":"late"}]}})");
    ASSERT_TRUE(clip->LoadFromData(Vector<uint8>(data.begin(), data.end())));
    ASSERT_FLOAT_EQ(clip->GetDuration(), 1.0f);
    ASSERT_EQ(clip->GetEventTrack().GetEvents().size(), 2u);
    clips.RegisterRuntimeClip(guid, clip);
    m_Animator.ClipIndex = clips.GetIndexIfPresent(guid);
    ASSERT_NE(m_Animator.ClipIndex, 0u);
    m_Animator.Flags = 0;
    m_Animator.AnchorTime = std::numeric_limits<float>::infinity();

    const Engine::Renderer::PartPlayback* part = Tick(0.5f);

    ASSERT_NE(part, nullptr);
    EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.5f);
    Animation::PlaybackStep step;
    ASSERT_TRUE(Engine::Renderer::WorldPlayback::Acquire(m_World).StepOf(part->Clip, Engine::Renderer::PlaybackRoute::Clip,
                                                                          step));
    Animation::AnimationEventCollector events;
    Animation::CollectCrossedEvents(clip->GetEventTrack(), step, events);
    ASSERT_EQ(events.GetEvents().size(), 1u);
    EXPECT_EQ(events.GetEvents()[0].GetName(), "early");
}

TEST_F(AnimatorClipTimeTests, NonFiniteSpeedDoesNotAdvance)
{
    m_Animator.AnchorTime = 0.375f;
    for (float invalid : {std::numeric_limits<float>::quiet_NaN(),
                          std::numeric_limits<float>::infinity(),
                          -std::numeric_limits<float>::infinity()})
    {
        m_Animator.Speed = invalid;
        Tick(0.25f);
        EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.375f);
    }
}

TEST_F(AnimatorClipTimeTests, SectionWrapPreservesTheRemainder)
{
    m_Animator.Flags |= Components::AnimatorRef::kFlag_Section;
    m_Animator.SectionStart = 0.25f;
    m_Animator.SectionEnd = 0.75f;
    m_Animator.AnchorTime = 0.625f;
    Tick(0.25f);
    EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.375f);
}

TEST_F(AnimatorClipTimeTests, SectionStepPastTwoToThe24LapsCompletes)
{
    m_Animator.Flags |= Components::AnimatorRef::kFlag_Section;
    m_Animator.SectionStart = 0.25f;
    m_Animator.SectionEnd = 0.75f;
    m_Animator.AnchorTime = 0.375f;
    m_Animator.Speed = 1.0e10f;
    Tick(1.0f);
    EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.375f);
}

TEST_F(AnimatorClipTimeTests, FiniteSpeedAndDeltaDoNotOverflowTheWrap)
{
    m_Animator.Speed = std::numeric_limits<float>::max();
    Tick(2.0f);
    EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.0f);
}

TEST_F(AnimatorClipTimeTests, OutgoingClipUsesTheSameBoundedWrap)
{
    m_Animator.PrevClipIndex = m_Animator.ClipIndex;
    m_Animator.PrevAnchorTime = 1.0e10f;
    m_Animator.BlendDuration = 1.0f;
    m_Animator.Flags |= Components::AnimatorRef::kFlag_PrevLoop;
    Tick(0.125f);
    EXPECT_FLOAT_EQ(m_Animator.AnchorTime, 0.125f);
    EXPECT_FLOAT_EQ(m_Animator.PrevAnchorTime, 0.125f);
}

namespace
{
uint32 CreateClipTimeSkeleton()
{
    auto& store = Engine::Renderer::SkeletonStore::Instance();
    const uint32 id = store.CreateSkeleton(1);
    auto* skeleton = store.Get(id);
    skeleton->RestTranslation = {1.0f, 0.0f, 0.0f};
    skeleton->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f};
    skeleton->RestScale = {1.0f, 1.0f, 1.0f};
    skeleton->SkinJointCount = 1;
    skeleton->JointNodes = {0};
    for (const size_t diagonal : {0u, 5u, 10u, 15u})
    {
        skeleton->BindPose[diagonal] = 1.0f;
        skeleton->InverseBind[diagonal] = 1.0f;
    }
    return id;
}

// A clip of 1 s that moves bone 0 along x from startX to endX.
uint32 RegisterSlideClip(float startX, float endX)
{
    AnimKeyframe start{};
    start.translation[0] = startX;
    start.rotation[3] = 1.0f;
    start.scale[0] = start.scale[1] = start.scale[2] = 1.0f;
    AnimKeyframe end = start;
    end.time = 1.0f;
    end.translation[0] = endX;
    AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = AnimPath::Translation;
    channel.keys = {start, end};
    const GUID guid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(guid, "Synthetic://Slide");
    clip->SetChannelsAndDurationForTest({channel}, 1.0f);
    return Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(guid, clip);
}
}


// A clip played once that has ended holds its end pose while it fades into a looping clip, from the first frame of
// the fade to the last.
TEST_F(AnimatorClipTimeTests, EndedOneShotClipHoldsItsEndPoseWhileItFadesIntoALoop)
{
    const uint32 skeletonId = CreateClipTimeSkeleton();
    m_Animator.ClipIndex = RegisterSlideClip(0.0f, 1.0f);
    m_Animator.Flags = 0;
    m_Animator.AnchorTime = 1.0f;
    Playback::SetAnimation(m_Animator, RegisterSlideClip(3.0f, 3.0f), 0.5f);
    m_Animator.Flags |= Components::AnimatorRef::kFlag_Loop; // The play commands set the incoming clip's loop flag.
    for (int frame = 1; frame < 10; ++frame)
    {
        Tick(0.05f);
        Engine::Renderer::TestHooks::SampleByRefsForTest(m_Animator, skeletonId);
        ASSERT_TRUE(Playback::IsBlending(m_Animator));
        EXPECT_FLOAT_EQ(m_Animator.PrevAnchorTime, 1.0f) << "frame " << frame;
        const auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(
            Engine::Renderer::TestHooks::GetLastTestRuntimeId());
        ASSERT_NE(runtime, nullptr);
        EXPECT_NEAR(runtime->CompactSkinMatrices[12], 1.0f + 2.0f * Playback::BlendAlpha(m_Animator), 1e-4f)
            << "frame " << frame;
    }
}

TEST_F(AnimatorClipTimeTests, LoopingClipKeepsLoopingWhileItFadesIntoAOneShotClip)
{
    m_Animator.AnchorTime = 0.875f;
    Playback::SetAnimation(m_Animator, RegisterSlideClip(0.0f, 1.0f), 0.5f);
    m_Animator.Flags &= ~Components::AnimatorRef::kFlag_Loop;
    Tick(0.25f);
    ASSERT_TRUE(Playback::IsBlending(m_Animator));
    EXPECT_FLOAT_EQ(m_Animator.PrevAnchorTime, 0.125f);
}

TEST_F(AnimatorClipTimeTests, IndependentRetargetStepPastTwoToThe24LapsCompletes)
{
    ECS::World world(nullptr);
    auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
    Components::SkeletonRef skeleton;
    skeleton.skeletonId = CreateClipTimeSkeleton();
    skeleton.runtimeId = skeletons.CreateRuntime(skeleton.skeletonId);
    Components::HumanoidRetargeterComponent retargeter;
    retargeter.Map.Set(GUID::Generate());
    retargeter.SourceClipIndex = m_Animator.ClipIndex;
    retargeter.ClipAnchorSeconds = 0.375f;
    retargeter.Speed = 1.0e10f;
    retargeter.Loop = true;
    retargeter.LODOverrideEnabled = true;
    retargeter.LODOverride = Components::HumanoidRetargetLOD::PoseHold;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, skeleton);
    world.AddComponentImmediate(entity, retargeter);

    Engine::Renderer::HumanoidRetargetSystem system(nullptr);
    system.Update(world, 1.0f);
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, entity), 0.375f);
    skeletons.ReleaseRuntime(skeleton.runtimeId);
}

// A paused clip at an infinite time on the Pose runtime of a model that draws no skinned mesh: the update completes, and
// the watched node keeps a finite frame at its rest place.
TEST_F(AnimatorClipTimeTests, PausedPoseRuntimeWithInfiniteTimeCompletes)
{
    ECS::World world(nullptr);
    auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
    Components::SkeletonRef skeleton;
    skeleton.skeletonId = CreateClipTimeSkeleton();
    skeleton.runtimeId = skeletons.CreateRuntime(skeleton.skeletonId, Engine::Renderer::SkeletonRuntimeKind::Pose);
    Engine::Renderer::SkeletonRuntimeState* runtime = skeletons.GetRuntime(skeleton.runtimeId);
    runtime->WatchedBones = {Engine::Renderer::WatchedBone{0}};
    runtime->WatchedBoneInMesh.assign(1, Mathematics::Matrix4x4::Identity());
    runtime->WatchedSkeletonId = skeleton.skeletonId;
    m_Animator.Flags |= Components::AnimatorRef::kFlag_Paused;
    m_Animator.AnchorTime = std::numeric_limits<float>::infinity();
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, m_Animator);
    world.AddComponentImmediate(entity, skeleton);

    Engine::Renderer::AnimationSystem system(nullptr);
    system.Update(world, 0.25f);
    ASSERT_NE(runtime->WatchedFrame, 0u) << "the update copied no frame of the watched node";
    EXPECT_FLOAT_EQ(runtime->WatchedBoneInMesh[0][3][0], 1.0f);
    skeletons.ReleaseRuntime(skeleton.runtimeId);
}
