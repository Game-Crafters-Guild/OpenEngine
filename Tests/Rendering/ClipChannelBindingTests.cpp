// A clip is bound to a skeleton once: the binding tests of the animation, rigid and sampling paths.

#include <gtest/gtest.h>

#include "ClipBonesMissingFromTheRigTests.h"
#include "SkeletonDataTestAccess.h"

#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Animation/Nodes/AdditiveBlendNode.h"
#include "Animation/Nodes/ClipPlayerNode.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "Components/Animation/Animator.h"
#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/ClipChannelBonesTable.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <span>
#include <string>
#include <utility>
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

// A graph node that plays a clip of the store.
std::unique_ptr<Animation::ClipPlayerNode> GraphClip(uint32 clipIndex)
{
    auto node = std::make_unique<Animation::ClipPlayerNode>();
    node->SetClip(Engine::Renderer::ClipStore::Instance().Get(clipIndex));
    return node;
}

// Gives `entity` the skeleton and returns the runtime that holds its palette.
uint32 SetSkeleton(ECS::World& world, ECS::EntityHandle entity, uint32 skeletonId)
{
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = skeletonId;
    skeletonRef.runtimeId = Engine::Renderer::SkeletonStore::Instance().CreateRuntime(skeletonId);
    world.AddComponentImmediate(entity, skeletonRef);
    return skeletonRef.runtimeId;
}

// Gives `entity` an Animator that plays a graph with the root node `root`. With `rootMotion`, the graph moves the
// entity with the root bone, and the pose does not show that bone's motion.
void PlayGraph(ECS::World& world, ECS::EntityHandle entity, std::unique_ptr<Animation::AnimGraphNode> root,
               bool rootMotion = false)
{
    auto player = std::make_unique<Animation::AnimationGraphPlayer>();
    player->RootNode = std::move(root);
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = Animation::AnimationGraphStore::Instance().Create(std::move(player));
    animator.rootMotionLocal = rootMotion;
    world.AddComponentImmediate(entity, animator);
    world.AddComponentImmediate(entity, Components::Transform{});
    world.AddComponentImmediate(entity, Components::AnimatorRef{});
}

// The largest difference between the palette of a runtime and `palette`.
float32 PaletteDistance(uint32 runtimeId, const std::vector<float32>& palette)
{
    const auto& drawn = Engine::Renderer::SkeletonStore::Instance().GetRuntime(runtimeId)->CompactSkinMatrices;
    EXPECT_EQ(drawn.size(), palette.size());
    float32 distance = 0.0f;
    for (size_t i = 0; i < std::min(drawn.size(), palette.size()); ++i)
        distance = std::max(distance, std::abs(drawn[i] - palette[i]));
    return distance;
}

// A world whose graphs run through a headless AnimationGraphSystem.
class GraphFrames
{
public:
    GraphFrames() { Engine::Renderer::RegisterRenderWorldHooks(World); }

    // Runs one frame of 1/32 s and returns the bone name lookups it made.
    uint64 Frame()
    {
        const uint64 before = NameLookups();
        m_System.Update(World, 1.0f / 32.0f);
        return NameLookups() - before;
    }

    ECS::World World{nullptr};

private:
    Engine::Renderer::AnimationGraphSystem m_System{nullptr};
};

constexpr float32 kSamePalette = 1.0e-5f;

} // namespace

class ClipChannelBindingTests : public ClipBonesMissingFromTheRigTests
{
protected:
  uint32 MakeOneBoneRig(const char* boneName)
  {
      const uint32 skeletonId = MakeRig(true);
      auto* skeleton = Engine::Renderer::SkeletonStore::Instance().Get(skeletonId);
      skeleton->BoneCount = 1;
      skeleton->Parent = {-1};
      skeleton->BoneNames = {boneName};
      skeleton->SkinJointCount = 1;
      skeleton->JointNodes = {0};
      skeleton->BuildBoneNameLookup();
      Engine::Renderer::SkeletonStore::Instance().SkeletonWritten(skeletonId);
      return skeletonId;
  }

  // A key at `time` whose first translation component (and a weight channel's value) is `value`.
  static AnimKeyframe TranslationKey(float32 time, float32 value)
  {
      AnimKeyframe key{};
      key.time = time;
      key.translation[0] = value;
      return key;
  }

  // Bone 0's local pose at `time`, sampled from a clip of `channel` on the test rig.
  Engine::Renderer::PoseSampleWorkspace::TRS SampleBone0(const AnimChannel& channel, float32 time)
  {
      const uint32 rig = MakeRig(true);
      SharedPtr<AnimationClip> clip;
      EXPECT_NE(RegisterClip({channel}, &clip), 0u);
      const auto& skeleton = *Engine::Renderer::SkeletonStore::Instance().Get(rig);
      const auto binding = Animation::BindClipChannels(skeleton, *clip);
      Engine::Renderer::PoseSampleWorkspace workspace;
      Engine::Renderer::SampleAnimationPose(skeleton, clip.get(), binding.Bones, time, nullptr, nullptr, workspace);
      return workspace.Pose[0];
  }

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
    EXPECT_EQ(TestLog::CountLinesContaining(
                  lines, "skeletonBones=2 clipChannels=2 | atStoredBone=1 movedByName=0 notApplied=1"),
              1u);
    const std::string pairB = "notApplied=1 | skeletonId=" + std::to_string(rigB) + " clipIndex=" + std::to_string(clipB);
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

// A clip of another file stores other bone numbers for the same names. A graph moves the bones that the clip names, as
// the clip does without a graph, and a channel whose name no bone has moves nothing.
TEST_F(ClipChannelBindingTests, AGraphMovesTheBonesThatItsClipNames)
{
    const uint32 rig = MakeRig(true);
    const uint32 clipIndex = RegisterClip({QuarterTurn(0, "Spine"), QuarterTurn(1, "Tail")});
    ASSERT_NE(clipIndex, 0u);
    GraphFrames frames;
    const ECS::EntityHandle character = frames.World.CreateEntity();
    PlayGraph(frames.World, character, GraphClip(clipIndex));
    const uint32 runtime = SetSkeleton(frames.World, character, rig);
    frames.Frame();
    EXPECT_LT(PaletteDistance(runtime, FreshlyBoundPalette(rig, clipIndex)), kSamePalette);
}

TEST_F(ClipChannelBindingTests, AnAdditiveLayerOfAGraphMovesTheBonesThatItsClipNames)
{
    const uint32 rig = MakeRig(true);
    const uint32 stillClip = RegisterClip({MakeRotationChannelByName(0, "Hips")});
    const uint32 layerClip = RegisterClip({QuarterTurn(0, "Spine")});
    ASSERT_NE(stillClip, 0u);
    ASSERT_NE(layerClip, 0u);
    auto additive = std::make_unique<Animation::AdditiveBlendNode>();
    additive->SetBase(GraphClip(stillClip));
    additive->SetAdditive(GraphClip(layerClip));
    additive->SetWeight(1.0f);
    GraphFrames frames;
    const ECS::EntityHandle character = frames.World.CreateEntity();
    PlayGraph(frames.World, character, std::move(additive));
    const uint32 runtime = SetSkeleton(frames.World, character, rig);
    frames.Frame();
    EXPECT_LT(PaletteDistance(runtime, FreshlyBoundPalette(rig, layerClip)), kSamePalette);
}

// The clip names the bones of the body, and a part with fewer bones comes before the body.
TEST_F(ClipChannelBindingTests, AGraphMovesTheBodyOfACharacterWhoseFirstPartHasFewerBones)
{
    const uint32 hairRig = MakeOneBoneRig("Hair");
    const uint32 bodyRig = MakeRig(true);
    const uint32 clipIndex = RegisterClip({QuarterTurn(0, "Spine")});
    ASSERT_NE(clipIndex, 0u);
    GraphFrames frames;
    const ECS::EntityHandle character = frames.World.CreateEntity();
    PlayGraph(frames.World, character, GraphClip(clipIndex));
    SetSkeleton(frames.World, character, hairRig);
    const ECS::EntityHandle body = frames.World.CreateEntity();
    frames.World.AddComponentImmediate(body, Components::Parent{character});
    frames.World.AddComponentImmediate(body, Components::AnimatorRef{});
    const uint32 bodyRuntime = SetSkeleton(frames.World, body, bodyRig);
    frames.Frame();
    EXPECT_LT(PaletteDistance(bodyRuntime, FreshlyBoundPalette(bodyRig, clipIndex)), kSamePalette);
}

// The graphs of a mount and of its rider run in the order of their creation. In both orders each one poses its own
// character, also when the skeleton of the rider is on a mesh below the rider's Animator.
TEST_F(ClipChannelBindingTests, AGraphLeavesACharacterWithItsOwnGraphBelowItAlone)
{
    const uint32 mountRig = MakeOneBoneRig("Saddle");
    const uint32 riderRig = MakeRig(true);
    const uint32 mountClip = RegisterClip({QuarterTurn(0, "Saddle")});
    const uint32 riderClip = RegisterClip({QuarterTurn(1, "Spine")});
    ASSERT_NE(mountClip, 0u);
    ASSERT_NE(riderClip, 0u);
    for (const bool riderFirst : {false, true})
    {
        SCOPED_TRACE(riderFirst ? "the rider first" : "the mount first");
        GraphFrames frames;
        const ECS::EntityHandle mount = frames.World.CreateEntity();
        const ECS::EntityHandle rider = frames.World.CreateEntity();
        const auto startMount = [&frames, mount, mountRig, mountClip] {
            PlayGraph(frames.World, mount, GraphClip(mountClip));
            return SetSkeleton(frames.World, mount, mountRig);
        };
        uint32 mountRuntime = riderFirst ? 0u : startMount();
        frames.World.AddComponentImmediate(rider, Components::Parent{mount});
        PlayGraph(frames.World, rider, GraphClip(riderClip));
        if (riderFirst)
            mountRuntime = startMount();
        const ECS::EntityHandle riderMesh = frames.World.CreateEntity();
        frames.World.AddComponentImmediate(riderMesh, Components::Parent{rider});
        frames.World.AddComponentImmediate(riderMesh, Components::AnimatorRef{});
        const uint32 riderRuntime = SetSkeleton(frames.World, riderMesh, riderRig);
        frames.Frame();
        EXPECT_LT(PaletteDistance(mountRuntime, FreshlyBoundPalette(mountRig, mountClip)), kSamePalette);
        EXPECT_LT(PaletteDistance(riderRuntime, FreshlyBoundPalette(riderRig, riderClip)), kSamePalette);
    }
}

// The root motion of a graph is the way of the bone that the clip names, also when the clip stores another number.
TEST_F(ClipChannelBindingTests, AGraphMovesItsEntityWithTheRootBoneThatItsClipNames)
{
    const uint32 rig = MakeRig(true);
    AnimChannel walk = MakeRotationChannelByName(1, "Hips");
    walk.path = AnimPath::Translation;
    walk.keys = {TranslationKey(0.0f, 0.0f), TranslationKey(1.0f, 3.0f)};
    const uint32 clipIndex = RegisterClip({walk});
    ASSERT_NE(clipIndex, 0u);
    GraphFrames frames;
    const ECS::EntityHandle character = frames.World.CreateEntity();
    PlayGraph(frames.World, character, GraphClip(clipIndex), true);
    SetSkeleton(frames.World, character, rig);
    const auto travelX = [&frames, character] {
        return frames.World.GetComponent<Components::Transform>(character)->Position.X;
    };
    frames.Frame();
    const float64 start = travelX();
    for (int frame = 0; frame < 16; ++frame)
        frames.Frame();
    EXPECT_NEAR(travelX() - start, 1.5, 1.0e-4) << "half a second at 3 m/s";
}

// The root motion of a graph turns and moves its entity by the bone that the clip names, also when the clip stores
// another number for that bone.
TEST_F(ClipChannelBindingTests, AGraphTurnsAndMovesItsEntityWithTheRootBoneThatItsClipNames)
{
    const uint32 rig = MakeRig(true);
    AnimChannel walk = MakeRotationChannelByName(1, "Hips");
    walk.path = AnimPath::Translation;
    walk.keys = {TranslationKey(0.0f, 0.0f), TranslationKey(1.0f, 3.0f)};
    // A quarter turn about up in one second.
    AnimChannel turn = MakeRotationChannelByName(1, "Hips");
    AnimKeyframe turned = turn.keys[0];
    turned.time = 1.0f;
    turned.rotation[1] = 0.70710678f;
    turned.rotation[3] = 0.70710678f;
    turn.keys.push_back(turned);
    const uint32 clipIndex = RegisterClip({walk, turn});
    ASSERT_NE(clipIndex, 0u);
    GraphFrames frames;
    const ECS::EntityHandle character = frames.World.CreateEntity();
    PlayGraph(frames.World, character, GraphClip(clipIndex), true);
    SetSkeleton(frames.World, character, rig);
    frames.Frame();
    const Components::Transform before = *frames.World.GetComponent<Components::Transform>(character);
    for (int frame = 0; frame < 16; ++frame)
        frames.Frame();
    const Components::Transform& after = *frames.World.GetComponent<Components::Transform>(character);
    const Mathematics::Vector3 forward = after.GetRotation().Rotate(Mathematics::Vector3(0.0f, 0.0f, 1.0f));
    EXPECT_NEAR(std::atan2(forward.x, forward.z), 0.78539816f, 1.0e-4f) << "half a second of a quarter turn";
    EXPECT_NEAR(std::hypot(after.Position.X - before.Position.X, after.Position.Z - before.Position.Z), 1.5, 1.0e-2)
        << "half a second at 3 m/s";
}

// A graph finds the bones of a clip once. A write of the skeleton, a write of the clip and another skeleton make it
// find them again.
TEST_F(ClipChannelBindingTests, AGraphLooksUpItsBonesAgainOnlyAfterAChange)
{
#if !GE_DEBUG_INSTRUMENTATION
    GTEST_SKIP() << kNoNameLookupCounter;
#endif
    auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
    const uint32 rig = MakeRig(true);
    const uint32 otherRig = MakeRig(true);
    SharedPtr<AnimationClip> clip;
    const uint32 clipIndex = RegisterClip({QuarterTurn(0, "Spine")}, &clip);
    ASSERT_NE(clipIndex, 0u);
    GraphFrames frames;
    const ECS::EntityHandle character = frames.World.CreateEntity();
    PlayGraph(frames.World, character, GraphClip(clipIndex));
    SetSkeleton(frames.World, character, rig);
    EXPECT_EQ(frames.Frame(), 1u);
    EXPECT_EQ(frames.Frame(), 0u);

    ASSERT_EQ(skeletons.GetSkeletonWriteStamp(rig), skeletons.GetSkeletonWriteStamp(otherRig));
    const uint32 runtime = SetSkeleton(frames.World, character, otherRig);
    EXPECT_EQ(frames.Frame(), 1u) << "another skeleton with an equal stamp";
    EXPECT_EQ(frames.Frame(), 0u);

    auto* skeleton = skeletons.Get(otherRig);
    skeleton->BoneNames = {"Tail", "Hips"};
    skeleton->BuildBoneNameLookup();
    skeletons.SkeletonWritten(otherRig);
    EXPECT_EQ(frames.Frame(), 1u) << "a write of the skeleton";
    EXPECT_EQ(frames.Frame(), 0u);

    clip->SetChannelsAndDurationForTest({QuarterTurn(0, "Hips")}, 1.0f);
    EXPECT_EQ(frames.Frame(), 1u) << "a write of the clip";
    EXPECT_LT(PaletteDistance(runtime, FreshlyBoundPalette(otherRig, clipIndex)), kSamePalette);
    EXPECT_EQ(frames.Frame(), 0u);
}

// A crossfade consumes only the local transforms of its two inputs. The hierarchy
// is needed once, after blending. A retarget source likewise needs only the pose.
TEST_F(ClipChannelBindingTests, SamplingOnlyThePoseLeavesMatrixScratchUntouched)
{
    const uint32 rig = MakeRig(true);
    SharedPtr<AnimationClip> clip;
    const uint32 clipIndex = RegisterClip({QuarterTurn(0, "Hips"), QuarterTurn(1, "Spine")}, &clip);
    ASSERT_NE(clipIndex, 0u);
    const auto& skeleton = *Engine::Renderer::SkeletonStore::Instance().Get(rig);
    const auto binding = Animation::BindClipChannels(skeleton, *clip);
    Engine::Renderer::PoseSampleWorkspace workspace;
    Engine::Renderer::SampleLocalAnimationPose(skeleton, clip.get(), binding.Bones, 0.0f, workspace);
    ASSERT_EQ(workspace.Pose.size(), 2u);
    EXPECT_TRUE(workspace.Local.empty());
    EXPECT_TRUE(workspace.World.empty());
    EXPECT_TRUE(workspace.Built.empty());

    std::vector<float32> palette;
    Animation::BuildPoseToSkinMatrices(skeleton, nullptr, &palette, workspace);
    ASSERT_EQ(palette.size(), 32u);
    EXPECT_EQ(palette, FreshlyBoundPalette(rig, clipIndex));
}

TEST_F(ClipChannelBindingTests, PreparedRigBuildsWorldAndPaletteWithoutLocalOrVisitBuffers)
{
    const uint32 rig = MakeRig(true);
    auto& skeleton = *Engine::Renderer::SkeletonStore::Instance().Get(rig);
    skeleton.Parent = {1, -1};
    skeleton.ComputeTopologicalSort();
    skeleton.RestLocalMatrix = skeleton.InverseBind;
    // The child has a shear and an offset that the rest TRS alone cannot reproduce.
    skeleton.RestLocalMatrix[4] = 0.5f;
    skeleton.RestLocalMatrix[12] = 3.0f;

    Engine::Renderer::PoseSampleWorkspace workspace;
    Engine::Renderer::SampleLocalAnimationPose(skeleton, nullptr, {}, 0.0f, workspace);
    workspace.Pose[1].t = glm::vec3(10.0f, 0.0f, 0.0f);
    workspace.Pose[1].s = glm::vec3(-2.0f, 3.0f, 1.0f);
    workspace.ChangedScale[1] = 1u;

    std::vector<float32> world;
    std::vector<float32> palette;
    Animation::BuildPoseToSkinMatrices(skeleton, &world, &palette, workspace);
    EXPECT_TRUE(workspace.Local.empty());
    EXPECT_TRUE(workspace.Built.empty());
    ASSERT_EQ(world.size(), 32u);
    EXPECT_EQ(world[4], -1.0f);
    EXPECT_EQ(world[12], 4.0f);
    EXPECT_EQ(palette, world);

    // A procedural rig can have the same child-first numbering without a precomputed order.
    skeleton.TopologicalOrder.clear();
    workspace.Pose[1].t.x = 1.0f;
    Animation::BuildPoseToSkinMatrices(skeleton, nullptr, nullptr, workspace);
    ASSERT_EQ(workspace.World.size(), 2u);
    EXPECT_EQ(workspace.World[0][3].x, -5.0f);
}

// A key's own step shows from that key's time: at the time of the key after a stepped key, the pose is that key.
TEST_F(ClipChannelBindingTests, AKeyAfterAStepOverrideShowsAtItsOwnTime)
{
    AnimChannel channel{};
    channel.path = AnimPath::Translation;
    channel.interp = AnimInterp::Linear;
    for (uint32 i = 0; i <= 32; ++i)
        channel.keys.push_back(TranslationKey(static_cast<float32>(i) / 32.0f, static_cast<float32>(i)));
    channel.keys[23].hasSegmentInterpOverride = true;
    channel.keys[23].segmentInterp = AnimInterp::Step;
    EXPECT_FLOAT_EQ(SampleBone0(channel, -1.0f).t.x, 0.0f);
    EXPECT_FLOAT_EQ(SampleBone0(channel, 23.5f / 32.0f).t.x, 23.0f);
    EXPECT_FLOAT_EQ(SampleBone0(channel, 0.75f).t.x, 24.0f);
    EXPECT_FLOAT_EQ(SampleBone0(channel, 24.5f / 32.0f).t.x, 24.5f);
    EXPECT_FLOAT_EQ(SampleBone0(channel, 2.0f).t.x, 32.0f);
    EXPECT_FLOAT_EQ(SampleBone0(channel, 0.25f).t.x, 8.0f);
}

// A stepped clip shows its last key from the last key's time on, not only after it.
TEST_F(ClipChannelBindingTests, AClipThatStopsOnAStepShowsItsLastKeyAtItsEnd)
{
    AnimChannel channel{};
    channel.path = AnimPath::Translation;
    channel.interp = AnimInterp::Step;
    channel.keys = {TranslationKey(0.0f, 0.0f), TranslationKey(1.0f, 10.0f), TranslationKey(2.0f, 20.0f)};
    EXPECT_FLOAT_EQ(SampleBone0(channel, 0.5f).t.x, 0.0f);
    EXPECT_FLOAT_EQ(SampleBone0(channel, 1.0f).t.x, 10.0f);
    EXPECT_FLOAT_EQ(SampleBone0(channel, 2.0f).t.x, 20.0f);
    EXPECT_FLOAT_EQ(SampleBone0(channel, 3.0f).t.x, 20.0f);
}

// A jump written as two keys at one time shows the later key at that time, stepped or linear.
TEST_F(ClipChannelBindingTests, OfTwoKeysAtOneTimeTheLaterOneShows)
{
    for (const AnimInterp interp : {AnimInterp::Step, AnimInterp::Linear})
    {
        AnimChannel channel{};
        channel.path = AnimPath::Translation;
        channel.interp = interp;
        channel.keys = {TranslationKey(0.0f, 0.0f), TranslationKey(1.0f, 10.0f), TranslationKey(1.0f, 20.0f),
                        TranslationKey(2.0f, 30.0f)};
        EXPECT_FLOAT_EQ(SampleBone0(channel, 1.0f).t.x, 20.0f) << static_cast<int>(interp);
        EXPECT_FLOAT_EQ(SampleBone0(channel, 2.0f).t.x, 30.0f) << static_cast<int>(interp);
    }
}

// A cubic rotation key off unit length plays normalized at a key's time and outside the keys too.
TEST_F(ClipChannelBindingTests, ACubicRotationKeyIsNormalizedAtTheClipsEnds)
{
    AnimChannel channel{};
    channel.path = AnimPath::Rotation;
    channel.interp = AnimInterp::CubicSpline;
    for (const float32 time : {0.0f, 1.0f})
    {
        AnimKeyframe key{};
        key.time = time;
        key.rotation[3] = 2.0f;
        channel.keys.push_back(key);
    }
    for (const float32 time : {-1.0f, 0.0f, 1.0f, 2.0f})
        EXPECT_FLOAT_EQ(SampleBone0(channel, time).r.w, 1.0f) << time;
}

// A face shape follows the bones' rule: a stepped weight shows each key at its own time.
TEST_F(ClipChannelBindingTests, AStepFaceShapeShowsEachKeyAtItsOwnTime)
{
    AnimChannel channel{};
    channel.path = AnimPath::MorphWeight;
    channel.interp = AnimInterp::Step;
    channel.keys = {TranslationKey(0.0f, 0.0f), TranslationKey(1.0f, 0.5f), TranslationKey(1.0f, 0.75f),
                    TranslationKey(2.0f, 1.0f)};
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(channel, 0.5f), 0.0f);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(channel, 1.0f), 0.75f);
    EXPECT_FLOAT_EQ(Engine::Renderer::SampleMorphWeight(channel, 2.0f), 1.0f);
}

// A key put into a cubic curve keeps the motion on both sides: the outer handles keep their slope and weight, and the
// new key takes the curve's value and slope. The translation channel is linear, and its middle key makes its own segment
// cubic with a weight of 0.7, which the players hold at 0.49: the split reads the key's own interpolation and the held
// weight. Rounding is all that moves the translation. The new rotation key is
// normalized (its curve value has a length of 1.003 here), which moves the rotation by about 6e-5 (a quaternion
// distance, half the angle in radians).
TEST_F(ClipChannelBindingTests, AKeyPutIntoACubicCurveKeepsTheMotion)
{
    const uint32 rig = MakeRig(true);
    AnimChannel move{};
    move.path = AnimPath::Translation;
    move.interp = AnimInterp::Linear;
    AnimChannel turn{};
    turn.boneIndex = 1;
    turn.path = AnimPath::Rotation;
    turn.interp = AnimInterp::CubicSpline;
    const glm::vec3 axis = glm::normalize(glm::vec3(0.3f, 0.8f, 0.52f));
    const float32 times[3] = {0.0f, 0.4f, 1.0f};
    const float32 angles[3] = {0.0f, 0.9f, 1.5f};
    const float32 speeds[3] = {2.25f, 1.5f, 1.0f};
    for (uint32 i = 0; i < 3u; ++i)
    {
        AnimKeyframe key{};
        key.time = times[i];
        key.translation[0] = i == 1u ? 2.0f : 0.0f;
        key.translation[1] = 0.5f * static_cast<float32>(i);
        key.translation[2] = -1.0f + static_cast<float32>(i);
        for (uint32 c = 0; c < 3u; ++c)
        {
            key.inTangent[c] = 1.5f - static_cast<float32>(c);
            key.outTangent[c] = -0.5f + static_cast<float32>(c);
            key.inWeight[c] = 0.2f + 0.1f * static_cast<float32>(c);
            key.outWeight[c] = 0.45f - 0.1f * static_cast<float32>(c);
        }
        if (i == 1u)
        {
            key.hasSegmentInterpOverride = true;
            key.segmentInterp = AnimInterp::CubicSpline;
            key.outWeight[0] = 0.7f;
        }
        move.keys.push_back(key);

        AnimKeyframe rotationKey{};
        rotationKey.time = times[i];
        const float32 half = 0.5f * angles[i];
        const float32 halfSpeed = 0.5f * speeds[i];
        for (uint32 c = 0; c < 3u; ++c)
        {
            rotationKey.rotation[c] = axis[static_cast<int>(c)] * std::sin(half);
            rotationKey.inTangent[c] = halfSpeed * axis[static_cast<int>(c)] * std::cos(half);
            rotationKey.outTangent[c] = rotationKey.inTangent[c];
        }
        rotationKey.rotation[3] = std::cos(half);
        rotationKey.inTangent[3] = -halfSpeed * std::sin(half);
        rotationKey.outTangent[3] = rotationKey.inTangent[3];
        for (uint32 c = 0; c < 4u; ++c)
        {
            rotationKey.inWeight[c] = 1.0f / 3.0f;
            rotationKey.outWeight[c] = 1.0f / 3.0f;
        }
        turn.keys.push_back(rotationKey);
    }
    SharedPtr<AnimationClip> clip;
    ASSERT_NE(RegisterClip({move, turn}, &clip), 0u);
    const auto& skeleton = *Engine::Renderer::SkeletonStore::Instance().Get(rig);
    const auto binding = Animation::BindClipChannels(skeleton, *clip);
    Engine::Renderer::PoseSampleWorkspace workspace;
    constexpr uint32 kSamples = 200;
    std::vector<glm::vec3> positions(kSamples);
    std::vector<glm::quat> rotations(kSamples);
    for (uint32 n = 0; n < kSamples; ++n)
    {
        Engine::Renderer::SampleAnimationPose(skeleton, clip.get(), binding.Bones,
                                              static_cast<float32>(n) / static_cast<float32>(kSamples - 1u), nullptr,
                                              nullptr, workspace);
        positions[n] = workspace.Pose[0].t;
        rotations[n] = workspace.Pose[1].r;
    }

    ASSERT_GT(glm::distance(positions[0], positions[80]), 1.0f);
    ASSERT_GT(std::abs(rotations[0].w - rotations[kSamples - 1u].w), 0.1f);

    ASSERT_TRUE(clip->AddKeyframe(0, 0.7f));
    ASSERT_TRUE(clip->AddKeyframe(1, 0.7f));
    ASSERT_EQ(clip->GetChannels()[0].keys.size(), 4u);
    ASSERT_EQ(clip->GetChannels()[1].keys.size(), 4u);
    float32 largestMove = 0.0f;
    float32 largestTurn = 0.0f;
    for (uint32 n = 0; n < kSamples; ++n)
    {
        Engine::Renderer::SampleAnimationPose(skeleton, clip.get(), binding.Bones,
                                              static_cast<float32>(n) / static_cast<float32>(kSamples - 1u), nullptr,
                                              nullptr, workspace);
        const glm::vec3 moved = glm::abs(workspace.Pose[0].t - positions[n]);
        largestMove = std::max(largestMove, std::max(moved.x, std::max(moved.y, moved.z)));
        const glm::quat& turned = workspace.Pose[1].r;
        const glm::vec4 before(rotations[n].x, rotations[n].y, rotations[n].z, rotations[n].w);
        const glm::vec4 after(turned.x, turned.y, turned.z, turned.w);
        largestTurn = std::max(largestTurn, std::min(glm::length(after - before), glm::length(after + before)));
    }
    EXPECT_LT(largestMove, 1.0e-5f);
    EXPECT_LT(largestTurn, 1.0e-4f);
}

// A rotation key put into a cubic segment is stored with a length of 1. The players normalize after the cubic, so the
// normalized key moves the turn: on a 90 degree segment with zero slopes, split in the middle, by at most 0.55 degrees
// (9.63e-3 rad in a float64 model of the players). The bound here is 1e-2 rad.
TEST_F(ClipChannelBindingTests, ARotationKeyPutIntoAQuarterTurnHasALengthOfOneAndMovesTheTurnLessThanTheBound)
{
    const uint32 rig = MakeRig(true);
    AnimChannel turn{};
    turn.boneIndex = 1;
    turn.path = AnimPath::Rotation;
    turn.interp = AnimInterp::CubicSpline;
    const glm::vec3 axis = glm::normalize(glm::vec3(0.3f, 0.8f, 0.52f));
    constexpr float32 kHalfOfAQuarterTurn = 0.785398163f;
    for (uint32 i = 0; i < 2u; ++i)
    {
        AnimKeyframe key{};
        key.time = static_cast<float32>(i);
        const float32 half = kHalfOfAQuarterTurn * static_cast<float32>(i);
        for (uint32 c = 0; c < 3u; ++c)
            key.rotation[c] = axis[static_cast<int>(c)] * std::sin(half);
        key.rotation[3] = std::cos(half);
        for (uint32 c = 0; c < 4u; ++c)
        {
            key.inWeight[c] = 1.0f / 3.0f;
            key.outWeight[c] = 1.0f / 3.0f;
        }
        turn.keys.push_back(key);
    }
    SharedPtr<AnimationClip> clip;
    ASSERT_NE(RegisterClip({turn}, &clip), 0u);
    const auto& skeleton = *Engine::Renderer::SkeletonStore::Instance().Get(rig);
    const auto binding = Animation::BindClipChannels(skeleton, *clip);
    Engine::Renderer::PoseSampleWorkspace workspace;
    constexpr uint32 kSamples = 200;
    std::vector<glm::quat> rotations(kSamples);
    for (uint32 n = 0; n < kSamples; ++n)
    {
        Engine::Renderer::SampleAnimationPose(skeleton, clip.get(), binding.Bones,
                                              static_cast<float32>(n) / static_cast<float32>(kSamples - 1u), nullptr,
                                              nullptr, workspace);
        rotations[n] = workspace.Pose[1].r;
    }

    ASSERT_TRUE(clip->AddKeyframe(0, 0.5f));
    const std::vector<AnimKeyframe>& keys = clip->GetChannels()[0].keys;
    ASSERT_EQ(keys.size(), 3u);
    EXPECT_NEAR(glm::length(glm::vec4(keys[1].rotation[0], keys[1].rotation[1], keys[1].rotation[2], keys[1].rotation[3])),
                1.0f, 1.0e-6f);
    float32 largestAngle = 0.0f;
    for (uint32 n = 0; n < kSamples; ++n)
    {
        Engine::Renderer::SampleAnimationPose(skeleton, clip.get(), binding.Bones,
                                              static_cast<float32>(n) / static_cast<float32>(kSamples - 1u), nullptr,
                                              nullptr, workspace);
        const glm::quat& turned = workspace.Pose[1].r;
        const glm::vec4 before(rotations[n].x, rotations[n].y, rotations[n].z, rotations[n].w);
        const glm::vec4 after(turned.x, turned.y, turned.z, turned.w);
        const float32 distance = std::min(glm::length(after - before), glm::length(after + before));
        largestAngle = std::max(largestAngle, 4.0f * std::asin(0.5f * distance));
    }
    EXPECT_LT(largestAngle, 1.0e-2f);
}

// A key put before the first or after the last key of a cubic channel holds the old end key's value: the motion stays
// still between the two, and the curve between the old keys keeps its shape. The facing handle is broken from the other
// one for a Custom or Fixed type, not for an automatic one. On a linear channel the slopes stay. A time
// below 0 is limited to 0 before the search, so it does not make a second key at 0.
TEST_F(ClipChannelBindingTests, AKeyPutPastAnEndKeyHoldsTheEndValue)
{
    const uint32 rig = MakeRig(true);
    AnimChannel move{};
    move.path = AnimPath::Translation;
    move.interp = AnimInterp::CubicSpline;
    const float32 times[2] = {0.3f, 1.0f};
    for (uint32 i = 0; i < 2u; ++i)
    {
        AnimKeyframe key{};
        key.time = times[i];
        for (uint32 c = 0; c < 3u; ++c)
        {
            key.translation[c] = static_cast<float32>(i + c);
            key.inTangent[c] = 1.0f + static_cast<float32>(c);
            key.outTangent[c] = -1.5f + static_cast<float32>(c);
            key.inWeight[c] = 1.0f / 3.0f;
            key.outWeight[c] = 1.0f / 3.0f;
            // Custom and Fixed keep their slope in the Editor's automatic tangent pass; Auto gets a new one.
            const AnimTangentType type =
                c == 0u ? AnimTangentType::Custom : (c == 1u ? AnimTangentType::Fixed : AnimTangentType::Auto);
            key.inTangentType[c] = type;
            key.outTangentType[c] = type;
        }
        move.keys.push_back(key);
    }
    AnimChannel straight = move;
    straight.boneIndex = 1;
    straight.interp = AnimInterp::Linear;
    SharedPtr<AnimationClip> clip;
    ASSERT_NE(RegisterClip({move, straight}, &clip), 0u);
    const auto& skeleton = *Engine::Renderer::SkeletonStore::Instance().Get(rig);
    const auto binding = Animation::BindClipChannels(skeleton, *clip);
    Engine::Renderer::PoseSampleWorkspace workspace;
    const auto positionAt = [&](float32 time)
    {
        Engine::Renderer::SampleAnimationPose(skeleton, clip.get(), binding.Bones, time, nullptr, nullptr, workspace);
        return workspace.Pose[0].t;
    };
    constexpr uint32 kSamples = 50;
    const auto betweenTime = [&](uint32 n)
    {
        return 0.3f + 0.7f * static_cast<float32>(n + 1u) / static_cast<float32>(kSamples + 1u);
    };
    std::vector<glm::vec3> between(kSamples);
    for (uint32 n = 0; n < kSamples; ++n)
        between[n] = positionAt(betweenTime(n));
    ASSERT_GT(glm::distance(between[0], between[kSamples / 2u]), 0.25f);

    for (size_t channel = 0; channel < 2u; ++channel)
    {
        ASSERT_TRUE(clip->AddKeyframe(channel, 0.0f));
        ASSERT_TRUE(clip->AddKeyframe(channel, 1.4f));
        EXPECT_FALSE(clip->AddKeyframe(channel, -0.5f));
    }
    const std::vector<AnimKeyframe>& keys = clip->GetChannels()[0].keys;
    const std::vector<AnimKeyframe>& straightKeys = clip->GetChannels()[1].keys;
    ASSERT_EQ(keys.size(), 4u);
    ASSERT_EQ(straightKeys.size(), 4u);
    for (uint32 c = 0; c < 3u; ++c)
    {
        EXPECT_EQ(keys[1].inTangent[c], 0.0f);
        EXPECT_EQ(keys[1].outTangent[c], -1.5f + static_cast<float32>(c));
        EXPECT_EQ(keys[2].inTangent[c], 1.0f + static_cast<float32>(c));
        EXPECT_EQ(keys[2].outTangent[c], 0.0f);
        EXPECT_EQ(straightKeys[1].inTangent[c], 1.0f + static_cast<float32>(c));
        EXPECT_EQ(straightKeys[2].outTangent[c], -1.5f + static_cast<float32>(c));
    }
    EXPECT_EQ(keys[1].tangentBroken, 0x3u);
    EXPECT_EQ(keys[2].tangentBroken, 0x3u);
    EXPECT_EQ(straightKeys[1].tangentBroken, 0u);
    EXPECT_EQ(straightKeys[2].tangentBroken, 0u);

    const glm::vec3 first(keys[1].translation[0], keys[1].translation[1], keys[1].translation[2]);
    const glm::vec3 last(keys[2].translation[0], keys[2].translation[1], keys[2].translation[2]);
    float32 largestHold = 0.0f;
    float32 largestMove = 0.0f;
    for (uint32 n = 0; n < kSamples; ++n)
    {
        const float32 share = static_cast<float32>(n) / static_cast<float32>(kSamples);
        const glm::vec3 held = glm::max(glm::abs(positionAt(0.3f * share) - first),
                                        glm::abs(positionAt(1.0f + 0.39f * share) - last));
        largestHold = std::max(largestHold, std::max(held.x, std::max(held.y, held.z)));
        const glm::vec3 moved = glm::abs(positionAt(betweenTime(n)) - between[n]);
        largestMove = std::max(largestMove, std::max(moved.x, std::max(moved.y, moved.z)));
    }
    EXPECT_LT(largestHold, 1.0e-5f);
    EXPECT_LT(largestMove, 1.0e-5f);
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
