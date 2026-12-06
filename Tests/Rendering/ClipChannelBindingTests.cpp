// A clip is bound to a skeleton once: the binding tests of the animation, rigid and sampling paths.

#include <gtest/gtest.h>

#include "ClipBonesMissingFromTheRigTests.h"
#include "SkeletonDataTestAccess.h"

#include "Animation/Skeleton/ClipChannelBones.h"
#include "Components/Animation/AnimatedNodeRef.h"
#include "Components/Transform.h"
#include "ECSModules/Rendering/Systems/RigidAnimationSystem.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/ClipChannelBonesTable.h"

#include <glm/gtc/quaternion.hpp>

#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

// =============================================================================
// A clip is bound to a skeleton once: a system that samples a pair again looks up no bone by name, and a write of
// the skeleton or of the clip's channels binds the pair again.
// =============================================================================

namespace {

// A crossfade that lasts longer than any test runs frames.
constexpr float32 kLongCrossfadeSeconds = 100.0f;

constexpr const char* kNoNameLookupCounter =
    "The name lookup counter exists only when GE_DEBUG_INSTRUMENTATION is 1 (Debug, DebugFast).";

// The bone name lookups made on this thread so far.
uint64 NameLookups()
{
#if GE_DEBUG_INSTRUMENTATION
    return Animation::SkeletonDataTestAccess::NameLookupsOnThisThread();
#else
    return 0;
#endif
}

// A channel that turns its bone a quarter turn about z.
AnimChannel QuarterTurn(uint32 boneIndex, const char* name)
{
    AnimChannel channel = MakeRotationChannelByName(boneIndex, name);
    channel.keys[0].rotation[2] = 0.70710678f;
    channel.keys[0].rotation[3] = 0.70710678f;
    return channel;
}

// The palette of one sample through a fresh bind: what the systems' kept bindings must equal. The clips have one key.
std::vector<float32> FreshlyBoundPalette(uint32 skeletonId, uint32 clipIndex)
{
    std::vector<float32> palette;
    Engine::Renderer::PoseSampleWorkspace workspace;
    const auto& skeleton = *Engine::Renderer::SkeletonStore::Instance().Get(skeletonId);
    const auto clip = Engine::Renderer::ClipStore::Instance().Get(clipIndex);
    Engine::Renderer::SampleAnimationPose(skeleton, clip.get(), Animation::BindClipChannels(skeleton, *clip).Bones,
                                          0.0f, nullptr, &palette, workspace);
    return palette;
}

// The first line that a table writes when it binds a pair.
constexpr const char* kBindLine = "AnimationSampling: skeletonBones=";

// One character playing one clip through a headless AnimationSystem: every frame samples on the CPU. With
// `outgoingClipIndex`, the character crossfades from that clip for the whole test.
class CpuAnimationFrames
{
public:
    CpuAnimationFrames(uint32 skeletonId, uint32 clipIndex, uint32 outgoingClipIndex = 0)
    {
        Engine::Renderer::RegisterRenderWorldHooks(m_World);
        Components::AnimatorRef animatorRef{};
        animatorRef.ClipIndex = clipIndex;
        if (outgoingClipIndex != 0)
        {
            animatorRef.PrevClipIndex = outgoingClipIndex;
            animatorRef.BlendDuration = kLongCrossfadeSeconds;
        }
        Components::SkeletonRef skeletonRef{};
        skeletonRef.skeletonId = skeletonId;
        skeletonRef.runtimeId = Engine::Renderer::SkeletonStore::Instance().CreateRuntime(skeletonId);
        m_RuntimeId = skeletonRef.runtimeId;
        const ECS::EntityHandle character = m_World.CreateEntity();
        m_World.AddComponentImmediate(character, animatorRef);
        m_World.AddComponentImmediate(character, skeletonRef);
    }

    // Runs one frame and returns the bone name lookups it made.
    uint64 Frame()
    {
        const uint64 before = NameLookups();
        m_System.Update(m_World, 1.0f / 30.0f);
        return NameLookups() - before;
    }

    std::vector<float32> Palette() const
    {
        const auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(m_RuntimeId);
        return runtime ? runtime->CompactSkinMatrices : std::vector<float32>{};
    }

private:
    // The system watches the AssetManager's events, so it ends before the engine shuts down.
    Engine::Renderer::RenderServices m_RenderServices;
    Engine::Renderer::AnimationSystem m_System{&m_RenderServices};
    ECS::World m_World{nullptr};
    uint32 m_RuntimeId = 0;
};

} // namespace

class ClipChannelBindingTests : public ClipBonesMissingFromTheRigTests
{
protected:
    uint32 RegisterClip(std::vector<AnimChannel> channels, SharedPtr<AnimationClip>* outClip = nullptr)
    {
        const GUID guid = GUID::Generate();
        auto clip = MakeShared<AnimationClip>(guid, std::filesystem::path("Synthetic") / "KnightRigWalk.anim");
        clip->SetChannelsAndDurationForTest(std::move(channels), 1.0f);
        EXPECT_TRUE(Engine::Renderer::TestHooks::SetClipCacheForTest(guid, clip));
        if (outClip)
            *outClip = clip;
        return Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(guid);
    }
};

TEST_F(ClipChannelBindingTests, ASecondFrameOfTheAnimationSystemLooksUpNoBoneByName)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << kNoNameLookupCounter;
#endif
    const uint32 rig = MakeRig(true);
    // Each stored bone has the other channel's name, so the bind looks up both names.
    const uint32 clipIndex = RegisterClip({QuarterTurn(1, "Hips"), QuarterTurn(0, "Spine")});
    ASSERT_NE(clipIndex, 0u);
    CpuAnimationFrames frames(rig, clipIndex);
    EXPECT_GE(frames.Frame(), 2u) << "the first frame binds the pair by name";
    EXPECT_EQ(frames.Frame(), 0u) << "the second frame samples the bound pair by index";
    EXPECT_EQ(frames.Palette(), FreshlyBoundPalette(rig, clipIndex));
}

TEST_F(ClipChannelBindingTests, ASecondFrameOfTheRigidSystemLooksUpNoBoneByName)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << kNoNameLookupCounter;
#endif
    const uint32 rig = MakeRig(true);
    // Each stored bone has the other channel's name, so the bind looks up both names.
    const uint32 clipIndex = RegisterClip({QuarterTurn(1, "Hips"), QuarterTurn(0, "Spine")});
    ASSERT_NE(clipIndex, 0u);
    Engine::Renderer::RigidAnimationSystem system;
    ECS::World world{nullptr};
    Engine::Renderer::RegisterRenderWorldHooks(world);
    const ECS::EntityHandle node = world.CreateEntity();
    Components::AnimatorRef animatorRef{};
    animatorRef.ClipIndex = clipIndex;
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = rig;
    Components::AnimatedNodeRef nodeRef{};
    nodeRef.nodeIndex = 1;
    world.AddComponentImmediate(node, animatorRef);
    world.AddComponentImmediate(node, skeletonRef);
    world.AddComponentImmediate(node, nodeRef);
    world.AddComponentImmediate(node, Components::Transform{});

    const uint64 before = NameLookups();
    system.Update(world, 1.0f / 30.0f);
    const uint64 first = NameLookups();
    system.Update(world, 1.0f / 30.0f);
    EXPECT_EQ(first - before, 2u) << "the first frame binds the pair by name";
    EXPECT_EQ(NameLookups() - first, 0u) << "the second frame samples the bound pair by index";
}

// A model reload writes new bone names into the same skeleton id: the next frame binds the pair again.
TEST_F(ClipChannelBindingTests, ASkeletonWriteBindsThePairAgain)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << kNoNameLookupCounter;
#endif
    auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
    const uint32 rig = MakeRig(true);
    const uint32 clipIndex = RegisterClip({QuarterTurn(1, "Spine")});
    ASSERT_NE(clipIndex, 0u);
    CpuAnimationFrames frames(rig, clipIndex);
    frames.Frame();
    ASSERT_EQ(frames.Frame(), 0u);

    auto* skeleton = skeletons.Get(rig);
    skeleton->BoneNames = {"Spine", "Hips"};
    skeleton->BuildBoneNameLookup();
    skeletons.SkeletonWritten(rig);
    EXPECT_EQ(frames.Frame(), 1u) << "the write binds the pair again: one named channel";
    EXPECT_EQ(frames.Palette(), FreshlyBoundPalette(rig, clipIndex)) << "the channel now turns bone 0, which is Spine";
    EXPECT_EQ(frames.Frame(), 0u);
}

// A clip changes its channels in place (a reload of its file, an edit) with the same channel count: the next frame
// binds the pair again.
TEST_F(ClipChannelBindingTests, AClipChannelsWriteBindsThePairAgain)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << kNoNameLookupCounter;
#endif
    const uint32 rig = MakeRig(true);
    SharedPtr<AnimationClip> clip;
    const uint32 clipIndex = RegisterClip({QuarterTurn(1, "Spine")}, &clip);
    ASSERT_NE(clipIndex, 0u);
    CpuAnimationFrames frames(rig, clipIndex);
    frames.Frame();
    ASSERT_EQ(frames.Frame(), 0u);

    // The stored bone 1 is the Spine, so the bind looks the name up.
    clip->SetChannelsAndDurationForTest({QuarterTurn(1, "Hips")}, 1.0f);
    EXPECT_EQ(frames.Frame(), 1u) << "the write binds the pair again: one named channel";
    EXPECT_EQ(frames.Palette(), FreshlyBoundPalette(rig, clipIndex)) << "the channel now turns bone 0, the Hips";
    EXPECT_EQ(frames.Frame(), 0u);
}

// Two pairs with equal bone and channel counts: the second drops a channel and says so in its own line, once for its
// binding and not once a frame. A bind for one sample, outside a table, logs nothing.
TEST_F(ClipChannelBindingTests, ASecondPairWithEqualCountsThatDropsAChannelLogsItsOwnLine)
{
    const uint32 rigA = MakeRig(true);
    const uint32 rigB = MakeRig(true);
    SharedPtr<AnimationClip> tailClip;
    const uint32 clipA = RegisterClip({QuarterTurn(0, "Hips"), QuarterTurn(1, "Spine")});
    const uint32 clipB = RegisterClip({QuarterTurn(0, "Hips"), QuarterTurn(1, "Tail")}, &tailClip);
    ASSERT_NE(clipA, 0u);
    ASSERT_NE(clipB, 0u);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        CpuAnimationFrames playsA(rigA, clipA);
        CpuAnimationFrames playsB(rigB, clipB);
        for (int frame = 0; frame < 2; ++frame)
        {
            playsA.Frame();
            playsB.Frame();
        }
        Animation::BindClipChannels(*Engine::Renderer::SkeletonStore::Instance().Get(rigB), *tailClip);
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "skeletonBones=2 clipChannels=2 | resolvedByName=0 dropped=1"), 1u);
    const std::string pairB = "dropped=1 | skeletonId=" + std::to_string(rigB) + " clipIndex=" + std::to_string(clipB);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, pairB.c_str()), 1u) << "the bind line names its pair";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "unmatched clip bones (first 30 of 1): [Tail]"), 1u);
}

// One clip on two rigs that order the same names differently: each rig has its own entry, found by name once.
TEST_F(ClipChannelBindingTests, OneClipOnTwoRigsIsBoundOnEachRig)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << kNoNameLookupCounter;
#endif
    auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
    const uint32 rigA = MakeRig(true);
    const uint32 rigB = MakeRig(true);
    auto* skeletonB = skeletons.Get(rigB);
    skeletonB->BoneNames = {"Spine", "Hips"};
    skeletonB->BuildBoneNameLookup();
    SharedPtr<AnimationClip> clip;
    const uint32 clipIndex = RegisterClip({QuarterTurn(1, "Spine")}, &clip);
    ASSERT_NE(clipIndex, 0u);

    Engine::Renderer::ClipChannelBonesTable table;
    for (int ask = 0; ask < 2; ++ask)
    {
        const uint64 before = NameLookups();
        EXPECT_EQ(table.GetOrBind(rigA, clipIndex, *skeletons.Get(rigA), *clip).Bones, std::vector<uint32>{1u}) << ask;
        EXPECT_EQ(table.GetOrBind(rigB, clipIndex, *skeletonB, *clip).Bones, std::vector<uint32>{0u}) << ask;
        // Rig A's bone 1 is Spine, so only rig B looks the name up.
        EXPECT_EQ(NameLookups() - before, ask == 0 ? 1u : 0u) << "ask " << ask;
    }
}

// A span shorter than the clip's channels: the channels past its end write nothing.
TEST_F(ClipChannelBindingTests, AChannelPastTheEndOfTheBonesWritesNothing)
{
    const uint32 rig = MakeRig(true);
    SharedPtr<AnimationClip> clip;
    ASSERT_NE(RegisterClip({QuarterTurn(0, "Hips"), QuarterTurn(1, "Spine")}, &clip), 0u);
    const std::vector<uint32> bothBones{0u, 1u};
    Engine::Renderer::PoseSampleWorkspace workspace;
    Engine::Renderer::SampleAnimationPose(*Engine::Renderer::SkeletonStore::Instance().Get(rig), clip.get(),
                                          std::span(bothBones).first(1), 0.0f, nullptr, nullptr, workspace);
    ASSERT_EQ(workspace.Pose.size(), 2u);
    EXPECT_EQ(workspace.ChangedRotation[0], 1u) << "channel 0 turns the Hips";
    EXPECT_EQ(workspace.ChangedRotation[1], 0u) << "channel 1 is past the span";
    EXPECT_EQ(workspace.Pose[1].r, glm::quat(1.0f, 0.0f, 0.0f, 0.0f)) << "the Spine keeps its rest rotation";
}

// A binding that names a bone past the skeleton (a stale or a foreign binding): the sample writes nothing.
TEST_F(ClipChannelBindingTests, ABonePastTheSkeletonWritesNothing)
{
    const uint32 rig = MakeRig(true);
    SharedPtr<AnimationClip> clip;
    ASSERT_NE(RegisterClip({QuarterTurn(1, "Spine")}, &clip), 0u);
    const std::vector<uint32> pastTheBones{2u};
    Engine::Renderer::PoseSampleWorkspace workspace;
    std::vector<float32> palette;
    Engine::Renderer::SampleAnimationPose(*Engine::Renderer::SkeletonStore::Instance().Get(rig), clip.get(),
                                          pastTheBones, 0.0f, nullptr, &palette, workspace);
    ASSERT_EQ(workspace.Pose.size(), 2u);
    EXPECT_EQ(workspace.ChangedRotation, (std::vector<uint8>{0u, 0u}));
    EXPECT_EQ(palette, m_BindPalette) << "both bones keep the bind pose";
}

// A crossfade samples the outgoing and the incoming clip through an entry each: the table binds each clip once, not
// once a frame. The bind line is the count, so the test runs in every configuration.
TEST_F(ClipChannelBindingTests, ACrossfadeOfTheAnimationSystemBindsEachClipOnce)
{
    const uint32 rig = MakeRig(true);
    const uint32 outgoing = RegisterClip({QuarterTurn(0, "Hips")});
    const uint32 incoming = RegisterClip({QuarterTurn(1, "Spine")});
    ASSERT_NE(outgoing, 0u);
    ASSERT_NE(incoming, 0u);
    std::vector<std::string> lines;
    std::vector<float32> palette;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        CpuAnimationFrames frames(rig, incoming, outgoing);
        for (int frame = 0; frame < 3; ++frame)
            frames.Frame();
        palette = frames.Palette();
        Logger::Log::Flush();
    }
    EXPECT_FALSE(palette.empty());
    EXPECT_EQ(TestLog::CountLinesContaining(lines, kBindLine), 2u) << "one bind of each clip";
}
