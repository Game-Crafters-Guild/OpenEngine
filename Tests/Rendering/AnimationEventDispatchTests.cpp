// The animation event dispatch: the events a clip's track holds fire into the playing Animator's collector as
// playback crosses them, on the clip path (AnimationSystem), the graph path (AnimationGraphSystem) and a montage
// slot, and last one frame. A warm graph character that fires an event asks for no memory.

#include <gtest/gtest.h>

#include "Animation/AnimationEvent.h"
#include "Animation/AnimationEventCollectorStore.h"
#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Animation/AnimationMontage.h"
#include "Animation/AnimationPose.h"
#include "Animation/EvaluationContext.h"
#include "Animation/BoneMask.h"
#include "Animation/Nodes/AdditiveBlendNode.h"
#include "Animation/Nodes/Blend2Node.h"
#include "Animation/Nodes/BlendSpace1DNode.h"
#include "Animation/Nodes/BlendSpace2DNode.h"
#include "Animation/Nodes/ClipPlayerNode.h"
#include "Animation/Nodes/LayeredBlendNode.h"
#include "Animation/Nodes/MontageSlotNode.h"
#include "Animation/Nodes/StateMachineNode.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "ChangedRowsSince.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationEventCollectorSystem.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "Engine/Rendering/AnimationEventDispatch.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "GltfTestFiles.h"
#include "Memory/AllocationCountScope.h"
#include "Types/StringId.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

using Animation::AnimationEventCollector;
using Animation::AnimationGraphPlayer;
using Animation::AnimationGraphStore;
using Animation::ClipPlayerNode;
using Names = std::vector<std::string>;

// The clips here are sampled at 30 frames per second and last one second. Frames of playback last 0.05 s, so no
// frame boundary lands on an event frame the tests use, and frame 19 (0.633 s) is crossed in the 13th frame of
// playback, from 0.60 s to 0.65 s.
constexpr double kClipFramesPerSecond = 30.0;
constexpr size_t kClipKeys = 31;
constexpr float kFrameSeconds = 0.05f;
constexpr int kFramesToCrossFrame19 = 13;

// The time the glTF clip schema gives an event on `frame` of a clip sampled at kClipFramesPerSecond.
float FrameTime(int frame)
{
    return static_cast<float>(frame / kClipFramesPerSecond);
}

void SetIdentity(float* matrix)
{
    for (int i = 0; i < 16; ++i)
        matrix[i] = 0.0f;
    matrix[0] = matrix[5] = matrix[10] = matrix[15] = 1.0f;
}

// A one-second clip sampled at kClipFramesPerSecond whose glTF clip schema declares an event named `name` on each
// `frame`, read the way the importer reads a file.
SharedPtr<AnimationClip> MakeClip(std::initializer_list<std::pair<int, const char*>> events)
{
    std::string schema = R"({"clip": {"schemaVersion": 1, "events": [)";
    const char* separator = "";
    for (const auto& [frame, name] : events)
    {
        schema += std::format(R"({}{{"frame": {}, "name": "{}"}})", separator, frame, name);
        separator = ", ";
    }
    schema += "]}}";
    const std::string file = TestFiles::ClipGlb(kClipKeys, static_cast<float>(kClipFramesPerSecond), schema);
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("events.glb"));
    EXPECT_TRUE(clip->LoadFromData(Vector<uint8>(file.begin(), file.end())));
    EXPECT_EQ(clip->GetEventTrack().GetEvents().size(), events.size());
    return clip;
}

uint32 RegisterClip(const SharedPtr<AnimationClip>& clip)
{
    Engine::Renderer::TestHooks::SetClipCacheForTest(clip->GetGUID(), clip);
    return Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(clip->GetGUID());
}

uint32 MakeSingleBoneSkeleton()
{
    auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skeletonId = skeletons.CreateSkeleton(1);
    auto* skeleton = skeletons.Get(skeletonId);
    skeleton->Parent = {-1};
    skeleton->InverseBind.resize(16);
    SetIdentity(skeleton->InverseBind.data());
    skeleton->BindPose.resize(16);
    SetIdentity(skeleton->BindPose.data());
    skeleton->RestTranslation = {0.0f, 0.0f, 0.0f};
    skeleton->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f};
    skeleton->RestScale = {1.0f, 1.0f, 1.0f};
    skeleton->SkinJointCount = 1;
    skeleton->JointNodes = {0};
    return skeletonId;
}

Names NamesOf(std::span<const Animation::FiredEvent> events)
{
    Names names;
    for (const Animation::FiredEvent& fired : events)
        names.emplace_back(fired.GetName());
    return names;
}

// An Animator on the clip path over two skinned meshes, each with its own AnimatorRef as scene playback gives them,
// ticked through the wave's collector system and AnimationSystem.
struct ClipPathRig
{
    Engine::Renderer::RenderServices renderServices;
    Engine::Renderer::AnimationEventCollectorSystem collectorSystem;
    Engine::Renderer::AnimationSystem animationSystem{&renderServices};
    ECS::World world{nullptr};
    ECS::EntityHandle root;
    uint32 skeletonId = 0;

    ClipPathRig(uint32 clipIndex, uint32 animatorRefFlags,
                Engine::Renderer::SkeletonRuntimeKind kind = Engine::Renderer::SkeletonRuntimeKind::Skin)
    {
        Engine::Renderer::RegisterRenderWorldHooks(world);
        root = world.CreateEntity();
        world.AddComponentImmediate(root, Components::Animator{});
        skeletonId = MakeSingleBoneSkeleton();
        for (int mesh = 0; mesh < 2; ++mesh)
            AddPart(root, clipIndex, animatorRefFlags, kind);
    }

    // A skinned mesh under `parent` that plays `clipIndex` with `animatorRefFlags`.
    ECS::EntityHandle AddPart(ECS::EntityHandle parent, uint32 clipIndex, uint32 animatorRefFlags,
                              Engine::Renderer::SkeletonRuntimeKind kind = Engine::Renderer::SkeletonRuntimeKind::Skin)
    {
        const ECS::EntityHandle child = world.CreateEntity();
        world.AddComponentImmediate(child, Components::Parent{parent});
        Components::AnimatorRef animatorRef{};
        animatorRef.ClipIndex = clipIndex;
        animatorRef.Flags = animatorRefFlags;
        world.AddComponentImmediate(child, animatorRef);
        Components::SkeletonRef skeletonRef{};
        skeletonRef.skeletonId = skeletonId;
        skeletonRef.runtimeId = Engine::Renderer::SkeletonStore::Instance().CreateRuntime(skeletonId, kind);
        world.AddComponentImmediate(child, skeletonRef);
        return child;
    }

    // A second Animator with one part of its own, in the same chunks as the rig's.
    std::pair<ECS::EntityHandle, ECS::EntityHandle> AddAnimatorWithOnePart(uint32 clipIndex, uint32 animatorRefFlags)
    {
        const ECS::EntityHandle animator = world.CreateEntity();
        world.AddComponentImmediate(animator, Components::Animator{});
        return {animator, AddPart(animator, clipIndex, animatorRefFlags)};
    }

    // The names of the events that the last wave gave `animator`, in order.
    Names FiredAt(ECS::EntityHandle animator)
    {
        return NamesOf(Engine::Renderer::GetFiredEvents(*world.GetComponent<Components::Animator>(animator)));
    }

    // Each mesh's runtime watches its one bone, as the resolve pass gives a socket on that bone.
    void WatchTheBone()
    {
        world.Query<ECS::Read<Components::SkeletonRef>>().Each(
            [](ECS::EntityHandle mesh, const Components::SkeletonRef& skeletonRef) {
                auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(skeletonRef.runtimeId);
                runtime->WatchedBones = {Engine::Renderer::WatchedBone{0}};
                runtime->WatchedBoneInMesh = {Mathematics::Matrix4x4::Identity()};
                runtime->WatchedSkeletonId = skeletonRef.skeletonId;
                runtime->WatchedSpace = mesh;
            });
    }

    void RetargetParts()
    {
        std::vector<ECS::EntityHandle> retargeted;
        world.Query<ECS::Read<Components::AnimatorRef>>().Each(
            [&](ECS::EntityHandle entity, const Components::AnimatorRef&) { retargeted.push_back(entity); });
        for (ECS::EntityHandle entity : retargeted)
            world.AddComponentImmediate(entity, Components::HumanoidRetargeterComponent{});
    }

    // Runs one animation wave of `seconds` and returns the events it fired, without a copy.
    std::span<const Animation::FiredEvent> Tick(float seconds)
    {
        collectorSystem.Update(world, seconds);
        animationSystem.Update(world, seconds);
        return Engine::Renderer::GetFiredEvents(*world.GetComponent<Components::Animator>(root));
    }

    // Runs one animation wave of `seconds` and returns the names of the events it fired, in order.
    Names Frame(float seconds)
    {
        return NamesOf(Tick(seconds));
    }

    Names FrameWithRetargeting(float seconds, Engine::Renderer::HumanoidRetargetSystem& retarget)
    {
        Tick(seconds);
        retarget.Update(world, seconds);
        return NamesOf(Engine::Renderer::GetFiredEvents(*world.GetComponent<Components::Animator>(root)));
    }

    // The entities that carry an AnimatorRef, in query order.
    std::vector<ECS::EntityHandle> Parts()
    {
        std::vector<ECS::EntityHandle> parts;
        world.Query<ECS::Read<Components::AnimatorRef>>().Each(
            [&parts](ECS::EntityHandle entity, const Components::AnimatorRef&) { parts.push_back(entity); });
        return parts;
    }

    // The clip time of each AnimatorRef, in query order.
    std::vector<float> ClipTimes()
    {
        std::vector<float> times;
        for (const ECS::EntityHandle entity : Parts())
            times.push_back(Engine::Renderer::Playback::ClipTimeOf(world, entity));
        return times;
    }

    // Seeks every AnimatorRef to `seconds`, as a writer does.
    void SetTime(float seconds)
    {
        for (const ECS::EntityHandle entity : Parts())
            Seek(entity, seconds);
    }

    // Seeks the AnimatorRef of `part` to `seconds`, as a writer does.
    void Seek(ECS::EntityHandle part, float seconds)
    {
        Components::AnimatorRef state = Engine::Renderer::Playback::Snapshot(world, part);
        state.AnchorTime = seconds;
        Engine::Renderer::Playback::Reanchor(world, part, state);
    }
};

// An Animator on the graph path playing `root`, ticked through the wave's collector system and AnimationGraphSystem.
struct GraphPathRig
{
    Engine::Renderer::AnimationEventCollectorSystem collectorSystem;
    Engine::Renderer::AnimationGraphSystem graphSystem{nullptr};
    ECS::World world{nullptr};
    ECS::EntityHandle entity;

    explicit GraphPathRig(std::unique_ptr<Animation::AnimGraphNode> rootNode)
    {
        Engine::Renderer::RegisterRenderWorldHooks(world);
        entity = AddGraphAnimator(std::move(rootNode));
    }

    // A new entity whose Animator plays a graph of its own with `rootNode` at its root.
    ECS::EntityHandle AddGraphAnimator(std::unique_ptr<Animation::AnimGraphNode> rootNode)
    {
        auto player = std::make_unique<AnimationGraphPlayer>();
        player->RootNode = std::move(rootNode);
        Components::Animator animator{};
        animator.source = Components::AnimatorPlaybackSource::Graph;
        animator.graphRuntimeId = AnimationGraphStore::Instance().Create(std::move(player));
        const ECS::EntityHandle added = world.CreateEntity();
        world.AddComponentImmediate(added, animator);
        return added;
    }

    // Runs one animation wave of `seconds` and returns the events it fired, without a copy.
    std::span<const Animation::FiredEvent> Tick(float seconds)
    {
        collectorSystem.Update(world, seconds);
        graphSystem.Update(world, seconds);
        return Engine::Renderer::GetFiredEvents(*world.GetComponent<Components::Animator>(entity));
    }

    Names Frame(float seconds)
    {
        return NamesOf(Tick(seconds));
    }

    // Gives the Animator a one-bone skeleton and a runtime, so each wave also writes the skin palette.
    void AddSkinnedRuntime()
    {
        Components::SkeletonRef skeletonRef{};
        skeletonRef.skeletonId = MakeSingleBoneSkeleton();
        skeletonRef.runtimeId = Engine::Renderer::SkeletonStore::Instance().CreateRuntime(skeletonRef.skeletonId);
        world.AddComponentImmediate(entity, skeletonRef);
        world.AddComponentImmediate(entity, Components::AnimatorRef{});
    }
};

// The clip-path rig's systems run by the scheduler, which hands them the clock's frame seconds.
struct ScheduledClipPathRig
{
    ClipPathRig& rig;
    ECS::SystemManager systems;

    explicit ScheduledClipPathRig(ClipPathRig& clipPathRig) : rig(clipPathRig)
    {
        systems.AddSystem<Engine::Renderer::AnimationEventCollectorSystem>();
        systems.AddSystem<Engine::Renderer::AnimationSystem>(&rig.renderServices);
    }

    Names Frame(float seconds)
    {
        systems.Update(rig.world, seconds);
        return NamesOf(Engine::Renderer::GetFiredEvents(*rig.world.GetComponent<Components::Animator>(rig.root)));
    }
};

// Runs `frames` frames of kFrameSeconds and returns, per frame, the events it fired.
template <typename Rig>
std::vector<Names> Play(Rig& rig, int frames)
{
    std::vector<Names> fired;
    for (int frame = 0; frame < frames; ++frame)
        fired.push_back(rig.Frame(kFrameSeconds));
    return fired;
}

// Expects `fired` to hold `name` once, in the frame at `frameIndex`.
void ExpectFiredOnceIn(const std::vector<Names>& fired, const std::string& name, int frameIndex)
{
    int count = 0;
    for (size_t frame = 0; frame < fired.size(); ++frame)
    {
        for (const std::string& firedName : fired[frame])
        {
            if (firedName != name)
                continue;
            ++count;
            EXPECT_EQ(static_cast<int>(frame), frameIndex) << name << " fired in the wrong frame";
        }
    }
    EXPECT_EQ(count, 1) << name << " fired " << count << " times";
}

// How many times `name` fired across `fired`.
int CountOf(const std::vector<Names>& fired, const std::string& name)
{
    int count = 0;
    for (const Names& frame : fired)
        for (const std::string& firedName : frame)
            count += firedName == name ? 1 : 0;
    return count;
}

// Evaluates `node` for one frame of `seconds` into a collector of its own and returns what it fired, in order.
Names EvaluateOnce(Animation::AnimGraphNode& node, float seconds)
{
    AnimationEventCollector collector;
    Animation::EvaluationContext context;
    context.Events = &collector;
    context.DeltaTime = seconds;
    Animation::AnimationPose pose;
    node.Evaluate(context, pose);
    return NamesOf(collector.GetEvents());
}

// A clip player at `time` on a clip whose track holds `events`.
std::unique_ptr<ClipPlayerNode> PlayerAt(float time, std::initializer_list<std::pair<int, const char*>> events)
{
    auto player = std::make_unique<ClipPlayerNode>();
    player->SetClip(MakeClip(events));
    player->SetTime(time);
    return player;
}

// What one looping frame of `seconds` from `from` fires on a clip holding `events`: on the clip path (AnimationSystem)
// and on the graph path (a ClipPlayerNode), in that order.
std::pair<Names, Names> FiredInOneLoopingFrame(float from, float seconds,
                                               std::initializer_list<std::pair<int, const char*>> events)
{
    const uint32 clip = RegisterClip(MakeClip(events));
    EXPECT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    rig.SetTime(from);
    Names clipPath = rig.Frame(seconds);
    const std::unique_ptr<ClipPlayerNode> player = PlayerAt(from, events);
    player->SetLooping(true);
    Names graphPath = EvaluateOnce(*player, seconds);
    return {clipPath, graphPath};
}

// Expects each of `names` to have fired once in `fired`.
void ExpectEachFiredOnce(const Names& fired, std::initializer_list<const char*> names, const char* path)
{
    for (const char* name : names)
        EXPECT_EQ(CountOf({fired}, name), 1) << path << ": " << name;
}

// What a state machine fires over the first two frames of a transition of `transitionSeconds` out of a state whose
// clip crosses frame 19 in the second frame, from 0.60 s to 0.65 s.
Names FiredLeavingAState(float transitionSeconds)
{
    Animation::StateMachineNode machine;
    machine.AddState("Leaving", PlayerAt(0.55f, {{19, "leaving"}}));
    machine.AddState("Entering", PlayerAt(0.0f, {}));
    machine.AddTransition(0, 1, transitionSeconds, {});
    Names fired = EvaluateOnce(machine, kFrameSeconds);
    const Names second = EvaluateOnce(machine, kFrameSeconds);
    fired.insert(fired.end(), second.begin(), second.end());
    return fired;
}

// What a layered blend under `mask` fires with its overlay at full weight, both layers crossing frame 19.
Names FiredUnderALayer(const Animation::BoneMask& mask)
{
    Animation::LayeredBlendNode layered;
    layered.SetBase(PlayerAt(0.6f, {{19, "base"}}));
    layered.SetOverlay(PlayerAt(0.6f, {{19, "overlay"}}));
    layered.SetMask(mask);
    layered.SetBlendWeight(1.0f);
    return EvaluateOnce(layered, kFrameSeconds);
}

// What a montage slot fires in the first frame of a montage that blends in at once, its source crossing frame 19;
// `mask`, when given, confines the montage to part of the body.
Names FiredUnderAMontage(const Animation::BoneMask* mask)
{
    Animation::AnimationMontage montage;
    montage.SetClipDuration(1.0f);
    montage.SetBlendInDuration(0.0f);
    montage.SetBoneMask(mask);
    Animation::MontageSlotNode slot;
    slot.SetSource(PlayerAt(0.6f, {{19, "source"}}));
    slot.PlayMontage(&montage);
    return EvaluateOnce(slot, kFrameSeconds);
}

// A frame of a 60 Hz game. The clip with the event plays at half speed, so one lap of it spans kCountedFrames.
constexpr float kGraphFrameSeconds = 1.0f / 60.0f;
constexpr int kWarmFrames = 150;
constexpr int kCountedFrames = 120;

// An event name longer than the inline buffer of a short string.
constexpr std::string_view kLongEventName = "LeftFootHeelStrikeImpact";
static_assert(kLongEventName.size() == 24);

// A state machine held in a transition out of a Blend of two looping clips; the first clip fires kLongEventName
// once per lap.
std::unique_ptr<Animation::StateMachineNode> BlendHeldInATransition()
{
    auto withEvent = std::make_unique<ClipPlayerNode>();
    withEvent->SetClip(MakeClip({{19, kLongEventName.data()}}));
    withEvent->SetSpeed(0.5f);
    auto plain = std::make_unique<ClipPlayerNode>();
    plain->SetClip(MakeClip({}));
    auto blend = std::make_unique<Animation::Blend2Node>();
    blend->SetInputA(std::move(withEvent));
    blend->SetInputB(std::move(plain));
    blend->SetWeight(0.5f);

    auto target = std::make_unique<ClipPlayerNode>();
    target->SetClip(MakeClip({}));
    auto machine = std::make_unique<Animation::StateMachineNode>();
    machine->AddState("Blend", std::move(blend));
    machine->AddState("Clip", std::move(target));
    constexpr float kTransitionSeconds = 1000.0f;
    machine->AddTransition(0, 1, kTransitionSeconds, {});
    return machine;
}

// A graph node that asks for one block of memory each time it evaluates.
class AllocatingNode : public Animation::AnimGraphNode
{
public:
    void Evaluate(Animation::EvaluationContext& /*ctx*/, Animation::AnimationPose& outPose) override
    {
        // A direct call: an optimizer may drop an unused new-expression, but not this.
        ::operator delete(::operator new(16));
        outPose.Resize(1);
    }
};

// The wave of the default schedule that runs the system named `name`; -1 when no wave runs it.
size_t WaveOf(const ECS::SystemManager& manager, std::string_view name)
{
    const auto& waves = manager.GetExecutionPlan().Waves;
    for (size_t wave = 0; wave < waves.size(); ++wave)
        for (size_t index : waves[wave].SystemIndices)
        {
            const char* systemName = manager.GetSequentialSystemName(index);
            if (systemName && name == systemName)
                return wave;
        }
    return static_cast<size_t>(-1);
}

class AnimationEventDispatch : public ::testing::Test
{
protected:
    void SetUp() override
    {
        Engine::Renderer::TestHooks::ClearClipCacheForTest();
        AnimationGraphStore::Instance().ClearForTest();
        Animation::AnimationEventCollectorStore::Instance().ClearForTest();
    }

    void TearDown() override
    {
        Engine::Renderer::TestHooks::ClearClipCacheForTest();
        AnimationGraphStore::Instance().ClearForTest();
        Animation::AnimationEventCollectorStore::Instance().ClearForTest();
    }
};

} // namespace

TEST_F(AnimationEventDispatch, ClipPathFiresFrame19OnceAtTheClipsRate)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);

    // Past the end: the clip does not loop, so it stops there and fires nothing more.
    const std::vector<Names> fired = Play(rig, 30);
    ExpectFiredOnceIn(fired, "hit", kFramesToCrossFrame19 - 1);
}

TEST_F(AnimationEventDispatch, GraphPathFiresFrame19OnceAtTheClipsRate)
{
    auto player = std::make_unique<ClipPlayerNode>();
    player->SetClip(MakeClip({{19, "hit"}}));
    player->SetLooping(false);
    GraphPathRig rig(std::move(player));

    const std::vector<Names> fired = Play(rig, 30);
    ExpectFiredOnceIn(fired, "hit", kFramesToCrossFrame19 - 1);
}

TEST_F(AnimationEventDispatch, APausedClockHoldsTheClipTimeAndFiresNothing)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    ScheduledClipPathRig scheduled(rig);
    scheduled.Frame(kFrameSeconds);
    const std::vector<float> held = rig.ClipTimes();

    rig.world.GetSimulationClock().SetTimeScale(0.0);
    EXPECT_EQ(CountOf(Play(scheduled, kFramesToCrossFrame19 + 5), "hit"), 0) << "a paused clock crosses no event";
    EXPECT_EQ(rig.ClipTimes(), held) << "a paused clock holds the clip time";

    rig.world.GetSimulationClock().SetTimeScale(1.0);
    ExpectFiredOnceIn(Play(scheduled, kFramesToCrossFrame19), "hit", kFramesToCrossFrame19 - 2);
}

TEST_F(AnimationEventDispatch, MontageSlotFiresTheMontagesEventOnce)
{
    Animation::AnimationMontage montage;
    montage.SetClipDuration(1.0f);
    montage.SetBlendInDuration(0.1f);
    montage.SetBlendOutDuration(0.1f);
    montage.GetEventTrack().AddEvent({FrameTime(19), "hit", {}});
    auto slot = std::make_unique<Animation::MontageSlotNode>();
    Animation::MontageSlotNode* slotNode = slot.get();
    GraphPathRig rig(std::move(slot));
    slotNode->PlayMontage(&montage);

    const std::vector<Names> fired = Play(rig, 30);
    ExpectFiredOnceIn(fired, "hit", kFramesToCrossFrame19 - 1);
    EXPECT_FALSE(slotNode->IsPlaying());
}

TEST_F(AnimationEventDispatch, AMontageAtANegativeRateFiresLatestFirst)
{
    Animation::AnimationMontage montage;
    montage.SetClipDuration(1.0f);
    montage.SetBlendInDuration(0.0f);
    montage.SetPlayRate(-1.0f);
    montage.AddSection({"End", 0.9f, 1.0f, {}});
    montage.GetEventTrack().AddEvent({FrameTime(15), "early", {}});
    montage.GetEventTrack().AddEvent({FrameTime(24), "late", {}});
    Animation::MontageSlotNode slot;
    slot.PlayMontage(&montage);
    slot.JumpToSection("End");

    AnimationEventCollector collector;
    Animation::EvaluationContext context;
    context.Events = &collector;
    context.DeltaTime = 0.5f;
    Animation::AnimationPose pose;
    slot.Evaluate(context, pose);

    EXPECT_EQ(NamesOf(collector.GetEvents()), (Names{"late", "early"}))
        << "from 0.9 s down to 0.4 s: frame 24 (0.8 s), then frame 15 (0.5 s)";
}

TEST_F(AnimationEventDispatch, ALoopWrapFiresTheTailThenTheHead)
{
    const uint32 clip = RegisterClip(MakeClip({{3, "head"}, {27, "tail"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    rig.SetTime(0.85f);

    EXPECT_EQ(rig.Frame(0.3f), (Names{"tail", "head"})) << "0.85 s past the end to 0.15 s";
}

TEST_F(AnimationEventDispatch, TwoEventsInOneFrameFireInTimeOrder)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "second"}, {18, "first"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    rig.SetTime(0.55f);

    EXPECT_EQ(rig.Frame(kFrameSeconds * 2.0f), (Names{"first", "second"}));
}

TEST_F(AnimationEventDispatch, ASeekFiresNothing)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    rig.SetTime(0.5f);
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty());

    // Animator.Seek's command writes the time between waves (AnimatorScenePlayback); from 0.55 s to 0.8 s it jumps
    // over frame 19, and the next wave plays from 0.8 s.
    rig.SetTime(0.8f);
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty());
}

// A Pose runtime that no bone watches is not sampled, and its clock and events are those of a watched twin, which is
// sampled, through a loop wrap.
TEST_F(AnimationEventDispatch, APoseRuntimeThatNoBoneWatchesKeepsTheClockAndTheEventsOfAWatchedTwin)
{
    const uint32 clip = RegisterClip(MakeClip({{4, "head"}, {26, "tail"}}));
    ASSERT_NE(clip, 0u);
    const auto pose = Engine::Renderer::SkeletonRuntimeKind::Pose;
    ClipPathRig unwatched(clip, Components::AnimatorRef::kFlag_Loop, pose);
    ClipPathRig watched(clip, Components::AnimatorRef::kFlag_Loop, pose);
    watched.WatchTheBone();

    // 30 frames of 0.05 s go once round the one-second loop and on to 0.5 s.
    std::vector<Names> fired;
    for (int frame = 0; frame < 30; ++frame)
    {
        fired.push_back(watched.Frame(kFrameSeconds));
        EXPECT_EQ(unwatched.Frame(kFrameSeconds), fired.back()) << "frame " << frame;
        EXPECT_EQ(unwatched.ClipTimes(), watched.ClipTimes()) << "frame " << frame;
    }
    EXPECT_EQ(CountOf(fired, "head"), 2) << "premise: the twins fire the head in both laps";
    EXPECT_EQ(CountOf(fired, "tail"), 1) << "premise: the twins fire the tail before the wrap";
    EXPECT_EQ(unwatched.animationSystem.GetCPUPoseSampleCount(), 0u);
    EXPECT_EQ(watched.animationSystem.GetCPUPoseSampleCount(), 2u * 30u)
        << "premise: the watched twin samples the runtime of each of its two meshes in each frame";
}

TEST_F(AnimationEventDispatch, TheEventsLastOneWave)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    rig.SetTime(0.6f);

    EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"hit"}));
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty()) << "the next wave empties the collector before its playback";
}

TEST_F(AnimationEventDispatch, DisablingAnAnimatorExpiresItsHitWhileItsPartsKeepPlaying)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    rig.SetTime(0.6f);
    ASSERT_EQ(rig.Frame(kFrameSeconds), (Names{"hit"}));
    const auto type = ECS::GetComponentTypeId<Components::Animator>();
    const auto collectorId = [&] { return rig.world.GetComponent<Components::Animator>(rig.root)->eventCollectorId; };
    const uint64 first = collectorId();

    ASSERT_TRUE(rig.world.SetComponentEnabledImmediate(rig.root, type, false));
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty()) << "the old hit expires";
    auto* collector = Animation::AnimationEventCollectorStore::Instance().Get(first);
    ASSERT_NE(collector, nullptr);
    EXPECT_TRUE(collector->GetUnpolledEvents().empty());
    rig.SetTime(0.6f);
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty()) << "an advancing part cannot fire into a disabled owner";
    const auto times = rig.ClipTimes();
    ASSERT_EQ(times.size(), 2u);
    for (float time : times)
        EXPECT_GT(time, 0.6f);

    const uint64 version = rig.world.GetEntityColumnVersion(rig.root, type);
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    rig.collectorSystem.Update(rig.world, kFrameSeconds);
    const auto requests = scope.Count();
    EXPECT_EQ(requests, 0u);
    EXPECT_EQ(rig.world.GetEntityColumnVersion(rig.root, type), version);
    ASSERT_TRUE(rig.world.SetComponentEnabledImmediate(rig.root, type, true));
    rig.SetTime(0.6f);
    EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"hit"}));
    EXPECT_EQ(collectorId(), first);
}

TEST_F(AnimationEventDispatch, AnInactiveAnimatorNeedsNoNewCollectorAndKeepsNoOldEvents)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    ASSERT_TRUE(rig.world.SetEntityEnabledImmediate(rig.root, false));
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty());
    EXPECT_EQ(rig.world.GetComponent<Components::Animator>(rig.root)->eventCollectorId, 0u);
    ASSERT_TRUE(rig.world.SetEntityEnabledImmediate(rig.root, true));

    rig.SetTime(0.6f);
    ASSERT_EQ(rig.Frame(kFrameSeconds), (Names{"hit"}));
    rig.world.AddComponentImmediate(rig.root, ECS::DisabledInHierarchy{});
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty());
    rig.world.RemoveComponentImmediate<ECS::DisabledInHierarchy>(rig.root);
    rig.SetTime(0.6f);
    ASSERT_EQ(rig.Frame(kFrameSeconds), (Names{"hit"}));
    rig.world.AddComponentImmediate(rig.root, ECS::Disabled{});
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty());
}

TEST_F(AnimationEventDispatch, AClipPlayerAtWeight0FiresNothingAndAbove0Fires)
{
    auto collectFrame19 = [](float weightOfTheClipWithTheEvent) {
        Animation::Blend2Node blend;
        auto silent = std::make_unique<ClipPlayerNode>();
        silent->SetClip(MakeClip({}));
        auto withEvent = std::make_unique<ClipPlayerNode>();
        withEvent->SetClip(MakeClip({{19, "hit"}}));
        withEvent->SetTime(0.6f);
        blend.SetInputA(std::move(silent));
        blend.SetInputB(std::move(withEvent));
        blend.SetWeight(weightOfTheClipWithTheEvent);

        AnimationEventCollector collector;
        Animation::EvaluationContext context;
        context.Events = &collector;
        context.DeltaTime = kFrameSeconds;
        Animation::AnimationPose pose;
        blend.Evaluate(context, pose);
        return NamesOf(collector.GetEvents());
    };

    EXPECT_TRUE(collectFrame19(0.0f).empty()) << "a clip blended out entirely fires nothing";
    EXPECT_EQ(collectFrame19(0.01f), (Names{"hit"}));
}

TEST_F(AnimationEventDispatch, TheOutgoingClipOfACrossfadeFiresUntilTheFadeEnds)
{
    const uint32 outgoing = RegisterClip(MakeClip({{19, "outgoing"}}));
    const uint32 incoming = RegisterClip(MakeClip({}));
    ASSERT_NE(outgoing, 0u);
    ASSERT_NE(incoming, 0u);

    // The outgoing clip plays on from 0.55 s and crosses frame 19 (0.633 s) in the fade's second frame: within a
    // fade of 0.2 s, and in the frame that ends a fade of 0.1 s, where its weight has reached 0.
    auto fireDuringFade = [&](float fadeSeconds) {
        ClipPathRig rig(outgoing, 0u);
        rig.SetTime(0.55f);
        rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each(
            [&](Components::AnimatorRef& animatorRef) {
                Engine::Renderer::Playback::SetAnimation(animatorRef, incoming, fadeSeconds);
            });
        Names fired = rig.Frame(kFrameSeconds);
        const Names second = rig.Frame(kFrameSeconds);
        fired.insert(fired.end(), second.begin(), second.end());
        return fired;
    };

    EXPECT_EQ(fireDuringFade(0.2f), (Names{"outgoing"}));
    EXPECT_TRUE(fireDuringFade(0.1f).empty()) << "the fade ended in the frame that crossed the event";
}

TEST_F(AnimationEventDispatch, ClipPathFrameLongerThanALapFiresEachEventOnce)
{
    const uint32 clip = RegisterClip(MakeClip({{3, "head"}, {9, "middle"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    rig.SetTime(0.2f);

    EXPECT_EQ(rig.Frame(1.2f), (Names{"middle", "head"}))
        << "0.2 s round the whole loop to 0.4 s: the lap from 0.2 s, then the head up to 0.2 s";
}

TEST_F(AnimationEventDispatch, GraphPathFrameLongerThanALapFiresEachEventOnce)
{
    const std::unique_ptr<ClipPlayerNode> player = PlayerAt(0.2f, {{3, "head"}, {9, "middle"}});
    player->SetLooping(true);

    EXPECT_EQ(EvaluateOnce(*player, 1.2f), (Names{"middle", "head"}));
}

TEST_F(AnimationEventDispatch, AFrameOfExactlyOneLapFiresEachEventOnce)
{
    const auto [clipPath, graphPath] =
        FiredInOneLoopingFrame(FrameTime(6), 1.0f, {{3, "head"}, {6, "atStart"}, {9, "middle"}, {27, "tail"}});
    ExpectEachFiredOnce(clipPath, {"head", "atStart", "middle", "tail"}, "clip path");
    ExpectEachFiredOnce(graphPath, {"head", "atStart", "middle", "tail"}, "graph path");
}

TEST_F(AnimationEventDispatch, AFrameOfTwoLapsFiresEachEventOnce)
{
    const auto [clipPath, graphPath] =
        FiredInOneLoopingFrame(FrameTime(6), 2.0f, {{3, "head"}, {6, "atStart"}, {9, "middle"}, {27, "tail"}});
    ExpectEachFiredOnce(clipPath, {"head", "atStart", "middle", "tail"}, "clip path");
    ExpectEachFiredOnce(graphPath, {"head", "atStart", "middle", "tail"}, "graph path");
}

TEST_F(AnimationEventDispatch, AFrameLongerThanALapLandingBeforeItsStartFiresEachEventOnce)
{
    // 0.5 s round the loop and on to 0.2 s: the event at 0.3 s is crossed only in the whole lap.
    const auto [clipPath, graphPath] =
        FiredInOneLoopingFrame(FrameTime(15), 1.7f, {{3, "head"}, {9, "middle"}, {27, "tail"}});
    ExpectEachFiredOnce(clipPath, {"head", "middle", "tail"}, "clip path");
    ExpectEachFiredOnce(graphPath, {"head", "middle", "tail"}, "graph path");
}

TEST_F(AnimationEventDispatch, AnEventAtTheStartOfAFrameLongerThanALapFiresOnce)
{
    const auto [clipPath, graphPath] = FiredInOneLoopingFrame(FrameTime(6), 1.2f, {{6, "atStart"}, {9, "middle"}});
    ExpectEachFiredOnce(clipPath, {"atStart", "middle"}, "clip path");
    ExpectEachFiredOnce(graphPath, {"atStart", "middle"}, "graph path");
}

TEST_F(AnimationEventDispatch, ASectionFrameLongerThanTheSectionLandingBeforeItsStartFiresEachEventOnce)
{
    const uint32 clip = RegisterClip(MakeClip({{10, "early"}, {12, "middle"}, {16, "late"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop | Components::AnimatorRef::kFlag_Section);
    rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each([](Components::AnimatorRef& animatorRef) {
        animatorRef.SectionStart = 0.3f;
        animatorRef.SectionEnd = 0.6f;
        animatorRef.AnchorTime = 0.5f;
    });

    // 0.5 s to the section's end at 0.6 s, round the whole section, and on to 0.35 s.
    ExpectEachFiredOnce(rig.Frame(0.45f), {"early", "middle", "late"}, "section");
}

TEST_F(AnimationEventDispatch, AWrapLandingExactlyOnAnEventFiresItOnce)
{
    // 0.75 s to the end at 1.0 s and on to exactly 0 s, then a frame from 0 s: the event at 0 s fires in the second
    // frame only.
    const uint32 clip = RegisterClip(MakeClip({{0, "zero"}, {30, "end"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    rig.SetTime(0.75f);
    Names clipPath = rig.Frame(0.25f);
    const Names clipPathNext = rig.Frame(0.25f);
    clipPath.insert(clipPath.end(), clipPathNext.begin(), clipPathNext.end());
    EXPECT_EQ(clipPath, (Names{"end", "zero"})) << "clip path";

    const std::unique_ptr<ClipPlayerNode> player = PlayerAt(0.75f, {{0, "zero"}, {30, "end"}});
    player->SetLooping(true);
    Names graphPath = EvaluateOnce(*player, 0.25f);
    const Names graphPathNext = EvaluateOnce(*player, 0.25f);
    graphPath.insert(graphPath.end(), graphPathNext.begin(), graphPathNext.end());
    EXPECT_EQ(graphPath, (Names{"end", "zero"})) << "graph path";
}

TEST_F(AnimationEventDispatch, ASpeedOf0AtTheExactEndOfALoopFiresNothing)
{
    // A seek to exactly the end of a looping clip, then a frame at a speed of 0: the time does not move.
    const uint32 clip = RegisterClip(MakeClip({{0, "zero"}, {30, "end"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each([](Components::AnimatorRef& animatorRef) {
        animatorRef.AnchorTime = 1.0f;
        animatorRef.Speed = 0.0f;
    });
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty()) << "clip path";

    const std::unique_ptr<ClipPlayerNode> player = PlayerAt(1.0f, {{0, "zero"}, {30, "end"}});
    player->SetLooping(true);
    player->SetSpeed(0.0f);
    EXPECT_TRUE(EvaluateOnce(*player, kFrameSeconds).empty()) << "graph path";
}

TEST_F(AnimationEventDispatch, GraphPathLoopWrapFiresTheTailThenTheHead)
{
    const std::unique_ptr<ClipPlayerNode> player = PlayerAt(0.85f, {{3, "head"}, {27, "tail"}});
    player->SetLooping(true);

    EXPECT_EQ(EvaluateOnce(*player, 0.3f), (Names{"tail", "head"})) << "0.85 s past the end to 0.15 s";
}

TEST_F(AnimationEventDispatch, AnEventOnTheLastFrameOfAClipThatDoesNotLoopFiresOnArrivalOnce)
{
    const uint32 clip = RegisterClip(MakeClip({{30, "end"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    rig.SetTime(0.9f);
    EXPECT_EQ(CountOf(Play(rig, 6), "end"), 1) << "the clip path";

    const std::unique_ptr<ClipPlayerNode> player = PlayerAt(0.9f, {{30, "end"}});
    player->SetLooping(false);
    std::vector<Names> fired;
    for (int frame = 0; frame < 6; ++frame)
        fired.push_back(EvaluateOnce(*player, kFrameSeconds));
    EXPECT_EQ(CountOf(fired, "end"), 1) << "the graph path";
}

TEST_F(AnimationEventDispatch, ALoopingSectionFiresOnlyItsOwnEventsOncePerLap)
{
    const uint32 clip = RegisterClip(MakeClip({{3, "before"}, {12, "inside"}, {27, "after"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop | Components::AnimatorRef::kFlag_Section);
    rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each([](Components::AnimatorRef& animatorRef) {
        animatorRef.SectionStart = 0.3f;
        animatorRef.SectionEnd = 0.6f;
        animatorRef.AnchorTime = 0.3f;
    });

    const std::vector<Names> fired = Play(rig, 18); // three laps of the 0.3 s section
    EXPECT_EQ(CountOf(fired, "inside"), 3);
    EXPECT_EQ(CountOf(fired, "before"), 0);
    EXPECT_EQ(CountOf(fired, "after"), 0);
}

// The step of a part on a shared clock: from the clip time at the start of the frame, or from the anchor in the frame
// of a seek, to the clip time at its end. The tests below hold one row each of the step's cases on the clip route.

TEST_F(AnimationEventDispatch, AStepAcrossTheLapEndFiresTheEndThenZero)
{
    const uint32 clip = RegisterClip(MakeClip({{0, "zero"}, {30, "end"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    rig.SetTime(0.99f);

    EXPECT_EQ(rig.Frame(0.02f), (Names{"end", "zero"})) << "0.99 s past the end to 0.01 s";
}

TEST_F(AnimationEventDispatch, APlayFiresAnEventAtZeroInItsFirstFrame)
{
    const SharedPtr<AnimationClip> asset = MakeClip({{0, "zero"}});
    const uint32 clip = RegisterClip(asset);
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    const std::vector<Names> started = Play(rig, 5);
    ExpectFiredOnceIn(started, "zero", 0);

    rig.world.GetComponentForWrite<Components::Animator>(rig.root)->PlayState(asset->GetGUID());
    AssetManager assets;
    Engine::Renderer::ProcessClipAnimatorCommands(rig.world, assets);
    EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"zero"})) << "the play frame steps from 0";
}

TEST_F(AnimationEventDispatch, AStepOfTwoAndAHalfLapsFiresEachEventOnceInLapOrder)
{
    const auto [clipPath, graphPath] =
        FiredInOneLoopingFrame(FrameTime(6), 2.5f, {{3, "head"}, {9, "middle"}, {27, "tail"}});
    EXPECT_EQ(clipPath, (Names{"middle", "tail", "head"})) << "from 0.2 s: the rest of the lap, then the head";
}

TEST_F(AnimationEventDispatch, AStepOf0FiresNothingAndAnEventAtTheTimeFiresInTheNextStep)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    rig.SetTime(FrameTime(19));
    EXPECT_TRUE(rig.Frame(0.0f).empty()) << "a frame of 0 s";
    EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"hit"}));

    rig.SetTime(FrameTime(19));
    rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each(
        [](Components::AnimatorRef& animatorRef) { animatorRef.Speed = 0.0f; });
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty()) << "a speed of 0";
    rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each(
        [](Components::AnimatorRef& animatorRef) { animatorRef.Speed = 1.0f; });
    EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"hit"}));
}

TEST_F(AnimationEventDispatch, ASeekOntoAnEventFiresItInTheNextStep)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    Play(rig, 2);

    rig.SetTime(FrameTime(19));
    EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"hit"}));
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty());
}

// Two Seek commands to the same time, 0.5 s apart, are two re-anchors. An Animator in the same chunks that no command
// touched keeps its anchors and plays on.
TEST_F(AnimationEventDispatch, TwoSeeksToTheSameTimeEachFireItsEventAndLeaveAnUntouchedAnimator)
{
    const uint32 clip = RegisterClip(MakeClip({{0, "zero"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    const auto [untouched, untouchedPart] = rig.AddAnimatorWithOnePart(clip, Components::AnimatorRef::kFlag_Loop);
    AssetManager assets;
    EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"zero"}));
    EXPECT_EQ(rig.FiredAt(untouched), (Names{"zero"}));
    const uint32 untouchedSerial = rig.world.GetComponent<Components::AnimatorRef>(untouchedPart)->PlaybackSerial;

    for (int seek = 0; seek < 2; ++seek)
    {
        rig.world.GetComponentForWrite<Components::Animator>(rig.root)->Seek(0.0f);
        Engine::Renderer::ProcessClipAnimatorCommands(rig.world, assets);
        EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"zero"})) << "seek " << seek;
        EXPECT_TRUE(rig.FiredAt(untouched).empty()) << "seek " << seek;
        for (int frame = 0; seek == 0 && frame < 9; ++frame)
        {
            EXPECT_TRUE(rig.Frame(kFrameSeconds).empty()) << "frame " << frame;
            EXPECT_TRUE(rig.FiredAt(untouched).empty()) << "frame " << frame;
        }
    }
    EXPECT_EQ(rig.world.GetComponent<Components::AnimatorRef>(untouchedPart)->PlaybackSerial, untouchedSerial)
        << "a seek of another Animator re-anchored the untouched part";
    EXPECT_NEAR(Engine::Renderer::Playback::ClipTimeOf(rig.world, untouchedPart), 12.0f * kFrameSeconds, 1e-4f)
        << "the untouched part plays on through both seeks";
}

TEST_F(AnimationEventDispatch, ASectionLoopFiresItsEndsOncePerLapAndNothingBeforeIt)
{
    const uint32 clip = RegisterClip(MakeClip({{3, "before"}, {6, "start"}, {18, "end"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop | Components::AnimatorRef::kFlag_Section);
    rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each([](Components::AnimatorRef& animatorRef) {
        animatorRef.SectionStart = FrameTime(6);
        animatorRef.SectionEnd = FrameTime(18);
        animatorRef.AnchorTime = FrameTime(6);
    });

    // 17 frames of 0.07 s cross the 0.4 s section's end twice, at 0.42 s and 0.84 s.
    std::vector<Names> fired;
    for (int frame = 0; frame < 17; ++frame)
        fired.push_back(rig.Frame(0.07f));
    EXPECT_EQ(CountOf(fired, "start"), 3);
    EXPECT_EQ(CountOf(fired, "end"), 2);
    EXPECT_EQ(CountOf(fired, "before"), 0);
}

// 0.1f + 0.3f rounds to 0.4f: the step that ends at 0.4f does not hold an event at 0.4f, and the next step does.
TEST_F(AnimationEventDispatch, AStepThatEndsOnAnEventByRoundingFiresItInTheNextStep)
{
    const uint32 clip = RegisterClip(MakeClip({{12, "key"}}));
    ASSERT_NE(clip, 0u);
    ASSERT_EQ(FrameTime(12), 0.4f);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    rig.SetTime(0.3f);

    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty());
    EXPECT_TRUE(rig.Frame(kFrameSeconds).empty());
    ASSERT_EQ(rig.ClipTimes(), (std::vector<float>{0.4f, 0.4f}));
    EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"key"}));
}

// An anchor of 2^-24 s and a step of 1 - 2^-24 s add to exactly the end of a 1 s loop: the clip time is 0.
TEST_F(AnimationEventDispatch, AStepThatWrapsInTheFloatAddFiresTheEndThenZeroInTheNextStep)
{
    const uint32 clip = RegisterClip(MakeClip({{0, "zero"}, {30, "end"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    const float ulpBelowOne = std::ldexp(1.0f, -24);
    rig.SetTime(ulpBelowOne);

    EXPECT_EQ(rig.Frame(1.0f - ulpBelowOne), (Names{"end"}));
    ASSERT_EQ(rig.ClipTimes(), (std::vector<float>{0.0f, 0.0f}));
    EXPECT_EQ(rig.Frame(kFrameSeconds), (Names{"zero"}));
}

// Two Animators on one clock, their parts one float step below and above an event.
TEST_F(AnimationEventDispatch, PartsOnBothSidesOfAnEventFireItOncePerLap)
{
    const uint32 clip = RegisterClip(MakeClip({{12, "key"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    const auto [above, abovePart] = rig.AddAnimatorWithOnePart(clip, Components::AnimatorRef::kFlag_Loop);
    rig.SetTime(std::nextafter(FrameTime(12), 0.0f));
    rig.Seek(abovePart, std::nextafter(FrameTime(12), 1.0f));

    // 1.5 s: the part below crosses the event at the start and after one lap; the part above after one lap only.
    std::vector<Names> belowFired;
    std::vector<Names> aboveFired;
    for (int frame = 0; frame < 30; ++frame)
    {
        belowFired.push_back(rig.Frame(kFrameSeconds));
        aboveFired.push_back(rig.FiredAt(above));
    }
    EXPECT_EQ(CountOf(belowFired, "key"), 2);
    EXPECT_EQ(CountOf(aboveFired, "key"), 1);
}

// Two parts of one Animator at other times on the same clip: the first part in the update claims the Animator's events.
TEST_F(AnimationEventDispatch, AnAnimatorWithPartsAtOtherTimesFiresTheEventsOfItsFirstPart)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    for (const bool firstCrosses : {true, false})
    {
        ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
        const std::vector<ECS::EntityHandle> parts = rig.Parts();
        ASSERT_EQ(parts.size(), 2u);
        rig.Seek(parts[0], firstCrosses ? 0.55f : 0.1f);
        rig.Seek(parts[1], firstCrosses ? 0.1f : 0.55f);
        EXPECT_EQ(rig.Frame(0.1f), firstCrosses ? (Names{"hit"}) : Names{}) << "first part crosses: " << firstCrosses;
    }
}

TEST_F(AnimationEventDispatch, AnEventAfterManyEmptyFramesFiresOnce)
{
    const uint32 clip = RegisterClip(MakeClip({{14, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each(
        [](Components::AnimatorRef& animatorRef) { animatorRef.Speed = 0.25f; });

    // 0.0125 s of clip per frame: frame 14 (0.467 s) is crossed in the 38th frame.
    ExpectFiredOnceIn(Play(rig, 45), "hit", 37);
}

TEST_F(AnimationEventDispatch, AnAnimatorUnderADisabledParentFiresNothingAndPlaysOnAfterTheEnable)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    const ECS::EntityHandle top = rig.world.CreateEntity();
    // An entity with no component is in no archetype, and the world refuses to switch it off.
    rig.world.AddComponentImmediate(top, Components::Transform{});
    rig.world.AddComponentImmediate(rig.root, Components::Parent{top});
    ECS::DisabledInHierarchySystem hierarchy;
    const auto frame = [&]() {
        hierarchy.Update(rig.world, kFrameSeconds);
        return rig.Frame(kFrameSeconds);
    };
    for (int played = 0; played < 5; ++played)
        EXPECT_TRUE(frame().empty());
    // The query of Parts skips a disabled part, so the parts and their times are read by handle.
    const std::vector<ECS::EntityHandle> parts = rig.Parts();
    const auto timesOfParts = [&]() {
        std::vector<float> times;
        for (const ECS::EntityHandle part : parts)
            times.push_back(Engine::Renderer::Playback::ClipTimeOf(rig.world, part));
        return times;
    };
    const std::vector<float> held = timesOfParts();

    ECS::Entity(&rig.world, top).SetEnabled(false);
    hierarchy.Update(rig.world, 0.0f);
    ASSERT_FALSE(ECS::Entity(&rig.world, parts.front()).IsEnabledInHierarchy()) << "premise: the parts are off";
    for (int disabled = 0; disabled < kFramesToCrossFrame19; ++disabled)
        EXPECT_TRUE(frame().empty()) << "disabled frame " << disabled;
    EXPECT_EQ(timesOfParts(), held) << "a disabled part holds its clip time";

    ECS::Entity(&rig.world, top).SetEnabled(true);
    std::vector<Names> fired;
    for (int enabled = 0; enabled < kFramesToCrossFrame19; ++enabled)
        fired.push_back(frame());
    ExpectFiredOnceIn(fired, "hit", kFramesToCrossFrame19 - 6);
}

TEST_F(AnimationEventDispatch, AnAnimatorAddedAboveAPartTakesItsEventsFromTheNextFrame)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    const ECS::EntityHandle middle = rig.world.CreateEntity();
    rig.world.AddComponentImmediate(middle, Components::Parent{rig.root});
    rig.AddPart(middle, clip, 0u);
    Play(rig, 5);

    rig.world.AddComponentImmediate(middle, Components::Animator{});
    std::vector<Names> rootFired;
    std::vector<Names> middleFired;
    for (int frame = 0; frame < kFramesToCrossFrame19; ++frame)
    {
        rootFired.push_back(rig.Frame(kFrameSeconds));
        middleFired.push_back(rig.FiredAt(middle));
    }
    ExpectFiredOnceIn(rootFired, "hit", kFramesToCrossFrame19 - 6);
    ExpectFiredOnceIn(middleFired, "hit", kFramesToCrossFrame19 - 6);
}

TEST_F(AnimationEventDispatch, AGraphAnimatorFiresItsEventsAndAClipPartUnderItPlaysNoClip)
{
    auto player = std::make_unique<ClipPlayerNode>();
    player->SetClip(MakeClip({{19, "graph"}}));
    player->SetLooping(false);
    GraphPathRig rig(std::move(player));
    const uint32 clip = RegisterClip(MakeClip({{19, "clip"}}));
    ASSERT_NE(clip, 0u);
    const uint32 skeletonId = MakeSingleBoneSkeleton();
    const ECS::EntityHandle part = rig.world.CreateEntity();
    rig.world.AddComponentImmediate(part, Components::Parent{rig.entity});
    Components::AnimatorRef animatorRef{};
    animatorRef.ClipIndex = clip;
    rig.world.AddComponentImmediate(part, animatorRef);
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = skeletonId;
    skeletonRef.runtimeId = Engine::Renderer::SkeletonStore::Instance().CreateRuntime(skeletonId);
    rig.world.AddComponentImmediate(part, skeletonRef);
    Engine::Renderer::RenderServices renderServices;
    Engine::Renderer::AnimationSystem animationSystem(&renderServices);

    std::vector<Names> fired;
    for (int frame = 0; frame < 30; ++frame)
    {
        rig.collectorSystem.Update(rig.world, kFrameSeconds);
        rig.graphSystem.Update(rig.world, kFrameSeconds);
        animationSystem.Update(rig.world, kFrameSeconds);
        fired.push_back(
            NamesOf(Engine::Renderer::GetFiredEvents(*rig.world.GetComponent<Components::Animator>(rig.entity))));
    }
    ExpectFiredOnceIn(fired, "graph", kFramesToCrossFrame19 - 1);
    EXPECT_EQ(CountOf(fired, "clip"), 0) << "the graph drives the part: it plays no clip of its own";
    EXPECT_EQ(rig.world.GetComponent<Components::AnimatorRef>(part)->ClipIndex, 0u);
}

TEST_F(AnimationEventDispatch, APausedPartLeavesTheEventClaimForThePlayingPart)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    for (bool retargeted : {false, true})
    {
        SCOPED_TRACE(retargeted);
        ClipPathRig rig(clip, 0u);
        if (retargeted)
            rig.RetargetParts();
        Engine::Renderer::HumanoidRetargetSystem retargetSystem(nullptr);

        for (int paused : {0, 1})
        {
            SCOPED_TRACE(paused);
            int part = 0;
            rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each([&](Components::AnimatorRef& ref) {
                ref.Flags = part++ == paused ? Components::AnimatorRef::kFlag_Paused : 0u;
            });
            ASSERT_EQ(part, 2);
            rig.SetTime(0.0f);
            EXPECT_EQ(rig.FrameWithRetargeting(0.75f, retargetSystem), (Names{"hit"}));
            const auto times = rig.ClipTimes();
            ASSERT_EQ(times.size(), 2u);
            EXPECT_FLOAT_EQ(times[paused], 0.0f);
            EXPECT_FLOAT_EQ(times[1 - paused], 0.75f);
        }
    }
}

// A part resumes 0.75 s behind its sibling. Only the sibling crosses the next lap's marker.
TEST_F(AnimationEventDispatch, ResumingASiblingNeitherRepeatsAHitNorLosesTheNextLap)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    for (bool retargeted : {false, true})
    {
        SCOPED_TRACE(retargeted);
        ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
        if (retargeted)
            rig.RetargetParts();
        Engine::Renderer::HumanoidRetargetSystem retargetSystem(nullptr);
        ECS::EntityHandle first;
        rig.world.Query<ECS::Read<Components::AnimatorRef>>().Each(
            [&](ECS::EntityHandle entity, const Components::AnimatorRef&) {
                if (!first.IsValid())
                    first = entity;
            });
        ASSERT_TRUE(first.IsValid());
        rig.world.GetComponentForWrite<Components::AnimatorRef>(first)->Flags |= Components::AnimatorRef::kFlag_Paused;
        EXPECT_EQ(rig.FrameWithRetargeting(0.75f, retargetSystem), (Names{"hit"}));
        rig.world.GetComponentForWrite<Components::AnimatorRef>(first)->Flags &= ~Components::AnimatorRef::kFlag_Paused;
        EXPECT_TRUE(rig.FrameWithRetargeting(0.75f, retargetSystem).empty());

        // Only the second clock crosses the next hit. Pausing both must preserve which mesh supplies it.
        rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each(
            [](Components::AnimatorRef& ref) { ref.Flags |= Components::AnimatorRef::kFlag_Paused; });
        EXPECT_TRUE(rig.FrameWithRetargeting(0.3f, retargetSystem).empty());
        rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each(
            [](Components::AnimatorRef& ref) { ref.Flags &= ~Components::AnimatorRef::kFlag_Paused; });
        EXPECT_EQ(rig.FrameWithRetargeting(0.2f, retargetSystem), (Names{"hit"}));
    }
}

TEST_F(AnimationEventDispatch, APartThatSwitchesClipsCannotReplaceTheFirstPartsEvents)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    const uint32 other = RegisterClip(MakeClip({{19, "other"}}));
    ASSERT_NE(clip, 0u);
    ASSERT_NE(other, 0u);
    ASSERT_NE(clip, other);
    for (bool retargeted : {false, true})
    {
        SCOPED_TRACE(retargeted);
        ClipPathRig rig(clip, 0u);
        if (retargeted)
            rig.RetargetParts();
        Engine::Renderer::HumanoidRetargetSystem retargetSystem(nullptr);
        int part = 0;
        rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each([&](Components::AnimatorRef& ref) {
            if (part++ == 0)
                ref.Flags |= Components::AnimatorRef::kFlag_Paused;
        });
        ASSERT_EQ(part, 2);
        EXPECT_TRUE(rig.FrameWithRetargeting(0.25f, retargetSystem).empty());

        // The second mesh supplied the events last frame. Both clocks cross a marker on different clips.
        part = 0;
        rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each([&](Components::AnimatorRef& ref) {
            ref.Flags &= ~Components::AnimatorRef::kFlag_Paused;
            if (part++ == 1)
                ref.ClipIndex = other;
        });
        EXPECT_EQ(rig.FrameWithRetargeting(0.75f, retargetSystem), (Names{"hit"}));
    }
}

TEST_F(AnimationEventDispatch, TheContinuingPartCannotTakeAHitFromAClockAtADifferentSpeed)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    for (const float speed : {0.0f, 0.25f})
    {
        SCOPED_TRACE(speed);
        ClipPathRig rig(clip, 0u);
        int part = 0;
        rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each([&](Components::AnimatorRef& ref) {
            if (part++ == 0)
                ref.Flags |= Components::AnimatorRef::kFlag_Paused;
        });
        EXPECT_TRUE(rig.Frame(0.25f).empty());
        part = 0;
        rig.world.Query<ECS::Write<Components::AnimatorRef>>().Each([&](Components::AnimatorRef& ref) {
            ref.Flags &= ~Components::AnimatorRef::kFlag_Paused;
            ref.Speed = part++ == 0 ? 1.0f : speed;
        });
        EXPECT_EQ(rig.Frame(0.75f), (Names{"hit"}));
    }
}

TEST_F(AnimationEventDispatch, PartsSharingARuntimeCanHaveDifferentEventOwners)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    // Leave one part per owner. A second runtime on the first owner could fire the hit in place of the shared one.
    const auto parts = rig.Parts();
    ASSERT_EQ(parts.size(), 2u);
    rig.world.DestroyEntityImmediate(parts.back());
    const auto shared = *rig.world.GetComponent<Components::SkeletonRef>(parts.front());
    ASSERT_TRUE(Engine::Renderer::SkeletonStore::Instance().RetainRuntime(shared.runtimeId));

    const auto other = rig.world.CreateEntity();
    rig.world.AddComponentImmediate(other, Components::Animator{});
    const auto group = rig.world.CreateEntity();
    rig.world.AddComponentImmediate(group, Components::Parent{other});
    const auto extra = rig.world.CreateEntity();
    rig.world.AddComponentImmediate(extra, Components::Parent{group});
    Components::AnimatorRef clock{};
    clock.ClipIndex = clip;
    rig.world.AddComponentImmediate(extra, clock);
    rig.world.AddComponentImmediate(extra, shared);

    const auto otherEvents = [&]() {
        return NamesOf(Engine::Renderer::GetFiredEvents(*rig.world.GetComponent<Components::Animator>(other)));
    };
    EXPECT_EQ(rig.Frame(0.75f), (Names{"hit"}));
    EXPECT_EQ(otherEvents(), (Names{"hit"}));

    // The immediate parent is unchanged, but it now leads to the original Animator.
    rig.world.GetComponentForWrite<Components::Parent>(group)->Entity = rig.root;
    rig.SetTime(0.0f);
    EXPECT_EQ(rig.Frame(0.75f), (Names{"hit"}));
    EXPECT_TRUE(otherEvents().empty());

    // Now both parts share the runtime and the immediate parent. Only the second clock crosses the hit.
    rig.world.GetComponentForWrite<Components::Parent>(extra)->Entity = rig.root;
    int clocks = 0;
    rig.world.Query<ECS::Write<Components::AnimatorRef>, ECS::Read<Components::SkeletonRef>>().Each(
        [&](Components::AnimatorRef& ref, const Components::SkeletonRef& skeleton) {
            ref.Speed = 0.0f;
            if (skeleton.runtimeId == shared.runtimeId)
            {
                ++clocks;
                if (clocks == 2)
                    ref.Speed = 1.0f;
            }
        });
    ASSERT_EQ(clocks, 2);
    rig.SetTime(0.0f);
    EXPECT_EQ(rig.Frame(0.75f), (Names{"hit"}));
}

TEST_F(AnimationEventDispatch, APartsOwnAnimatorBlocksTheParentEvenWithoutACollector)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    std::vector<ECS::EntityHandle> parts;
    rig.world.Query<ECS::Read<Components::AnimatorRef>>().Each(
        [&](ECS::EntityHandle entity, const Components::AnimatorRef&) { parts.push_back(entity); });
    ASSERT_EQ(parts.size(), 2u);
    rig.world.GetComponentForWrite<Components::AnimatorRef>(parts[1])->Flags = Components::AnimatorRef::kFlag_Paused;
    rig.world.AddComponentImmediate(parts[0], Components::Animator{});
    ASSERT_TRUE(rig.world.SetComponentEnabledImmediate(parts[0], ECS::GetComponentTypeId<Components::Animator>(), false));
    EXPECT_TRUE(rig.Frame(0.75f).empty());
    ASSERT_TRUE(rig.world.SetComponentEnabledImmediate(parts[0], ECS::GetComponentTypeId<Components::Animator>(), true));
    rig.SetTime(0.0f);
    EXPECT_TRUE(rig.Frame(0.75f).empty());
    const auto& owner = *rig.world.GetComponent<Components::Animator>(parts[0]);
    EXPECT_EQ(NamesOf(Engine::Renderer::GetFiredEvents(owner)), (Names{"hit"}));
}

TEST_F(AnimationEventDispatch, RetargetedClipPlaybackFiresOnce)
{
    const uint32 clip = RegisterClip(MakeClip({{19, "hit"}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, 0u);
    rig.RetargetParts();
    Engine::Renderer::HumanoidRetargetSystem retargetSystem(nullptr);

    std::vector<Names> fired;
    for (int frame = 0; frame < 30; ++frame)
    {
        rig.Frame(kFrameSeconds);
        retargetSystem.Update(rig.world, kFrameSeconds);
        fired.push_back(
            NamesOf(Engine::Renderer::GetFiredEvents(*rig.world.GetComponent<Components::Animator>(rig.root))));
    }
    ExpectFiredOnceIn(fired, "hit", kFramesToCrossFrame19 - 1);
}

// A warm update of the retarget route asks for no memory, with and without an event on the clip.
TEST_F(AnimationEventDispatch, AWarmUpdateOfTheRetargetRouteAsksNoMemory)
{
    for (bool withEvent : {false, true})
    {
        SCOPED_TRACE(withEvent);
        const uint32 clip = withEvent ? RegisterClip(MakeClip({{19, "hit"}})) : RegisterClip(MakeClip({}));
        ASSERT_NE(clip, 0u);
        ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
        rig.RetargetParts();
        Engine::Renderer::HumanoidRetargetSystem retargetSystem(nullptr);
        for (int frame = 0; frame < 40; ++frame)
        {
            rig.Tick(kFrameSeconds);
            retargetSystem.Update(rig.world, kFrameSeconds);
        }
        rig.Tick(kFrameSeconds);
        std::uint64_t requests = 0;
        {
            Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            retargetSystem.Update(rig.world, kFrameSeconds);
            requests = scope.Count();
        }
        EXPECT_EQ(requests, 0u);
    }
}

TEST_F(AnimationEventDispatch, ABlendSpaceFiresEachSampleItBlends)
{
    Animation::BlendSpace1DNode line;
    line.AddSample(PlayerAt(0.6f, {{19, "left"}}), 0.0f);
    line.AddSample(PlayerAt(0.6f, {{19, "right"}}), 1.0f);
    line.SetParameter(0.25f);
    EXPECT_EQ(EvaluateOnce(line, kFrameSeconds), (Names{"left", "right"}));

    Animation::BlendSpace2DNode plane;
    plane.AddSample(PlayerAt(0.6f, {{19, "near"}}), 0.0f, 0.0f);
    plane.AddSample(PlayerAt(0.6f, {{19, "far"}}), 1.0f, 0.0f);
    plane.SetParameter(0.25f, 0.0f);
    EXPECT_EQ(EvaluateOnce(plane, kFrameSeconds), (Names{"near", "far"}));
}

TEST_F(AnimationEventDispatch, AStateATransitionLeavesFiresUntilTheTransitionEnds)
{
    EXPECT_EQ(FiredLeavingAState(0.2f), (Names{"leaving"})) << "at half weight in the transition's second frame";
    EXPECT_TRUE(FiredLeavingAState(0.1f).empty()) << "the transition ended in the frame that crossed the event";
}

TEST_F(AnimationEventDispatch, ALayeredBlendsBaseFiresWhereTheOverlayLeavesItShowing)
{
    EXPECT_EQ(FiredUnderALayer(Animation::BoneMask{}), (Names{"overlay"}))
        << "an overlay without a mask at full weight covers the base on every bone";
    Animation::BoneMask upperBody;
    upperBody.Weights = {1.0f, 0.0f};
    EXPECT_EQ(FiredUnderALayer(upperBody), (Names{"base", "overlay"}));
}

TEST_F(AnimationEventDispatch, AnAdditiveLayerFiresAtItsWeightAndItsBaseKeepsFiring)
{
    Animation::AdditiveBlendNode additive;
    additive.SetBase(PlayerAt(0.6f, {{19, "base"}}));
    additive.SetAdditive(PlayerAt(0.6f, {{19, "additive"}}));
    additive.SetWeight(1.0f);

    EXPECT_EQ(EvaluateOnce(additive, kFrameSeconds), (Names{"base", "additive"}));
}

TEST_F(AnimationEventDispatch, AMontageSlotsSourceStopsFiringUnderAFullBodyMontage)
{
    EXPECT_TRUE(FiredUnderAMontage(nullptr).empty()) << "a full-body montage at full weight covers its source";
    Animation::BoneMask upperBody;
    upperBody.Weights = {1.0f, 0.0f};
    EXPECT_EQ(FiredUnderAMontage(&upperBody), (Names{"source"}));
}

// AnimationEventCollectorStore takes no lock: the systems that create, read and fill collectors must each run in a
// wave of their own, in this order, so no two of them ever touch the store at once.
TEST_F(AnimationEventDispatch, TheSystemsThatUseTheCollectorsRunOneAfterAnother)
{
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);

    const size_t collectors = WaveOf(manager, "AnimationEventCollector");
    ASSERT_NE(collectors, static_cast<size_t>(-1));
    EXPECT_LT(collectors, WaveOf(manager, "AnimationGraph"));
    EXPECT_LT(WaveOf(manager, "AnimationGraph"), WaveOf(manager, "Animation"));
    EXPECT_LT(WaveOf(manager, "Animation"), WaveOf(manager, "HumanoidRetarget"));
    EXPECT_NE(WaveOf(manager, "HumanoidRetarget"), static_cast<size_t>(-1));
}

// The collector system writes an Animator only to give it a collector. A frame leaves each Animator that has one
// unmarked and asks for no memory; an Animator added since the last frame is marked in the frame that gives it its
// collector, and a Changed<Animator> reader sees only its row (its own archetype, so its own chunk).
TEST_F(AnimationEventDispatch, TheCollectorSystemMarksOnlyAnAnimatorItGivesACollector)
{
    ECS::World world{nullptr};
    const ECS::EntityHandle held = world.CreateEntity();
    world.AddComponentImmediate(held, Components::Animator{});
    Engine::Renderer::AnimationEventCollectorSystem system;
    system.Update(world, kFrameSeconds);
    system.Update(world, kFrameSeconds);

    const ECS::ComponentTypeId animatorType = ECS::GetComponentTypeId<Components::Animator>();
    const uint64 heldVersion = world.GetEntityColumnVersion(held, animatorType);
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    system.Update(world, kFrameSeconds);
    const std::uint64_t requests = scope.Count();
    EXPECT_EQ(world.GetEntityColumnVersion(held, animatorType), heldVersion) << "an Animator that has its collector";
    EXPECT_EQ(requests, 0u);

    const ECS::EntityHandle added = world.CreateEntity();
    world.AddComponentImmediate(added, Components::Animator{});
    world.AddComponentImmediate(added, Components::SkeletonRef{}); // an archetype of its own
    const uint64 gate = world.GetGlobalSystemVersion();
    system.Update(world, kFrameSeconds);
    EXPECT_EQ(TestUtils::RowsChangedSince<Components::Animator>(world, gate), std::vector<ECS::EntityHandle>{added});
}

// A fired event with a name longer than a short-string buffer asks for no memory once the collector is warm.
TEST_F(AnimationEventDispatch, AFiredEventWithALongNameAsksForNoMemory)
{
    // A second name past the fired record's capacity, which keeps only its first bytes and the id of the whole name.
    const std::string pastCapacity(Animation::FiredEvent::kNameCapacity + 6, 'n');
    const uint32 clip = RegisterClip(MakeClip({{19, kLongEventName.data()}, {19, pastCapacity.c_str()}}));
    ASSERT_NE(clip, 0u);
    ClipPathRig rig(clip, Components::AnimatorRef::kFlag_Loop);
    constexpr int kFramesPerLap = 20;
    const std::vector<Names> firstLap = Play(rig, kFramesPerLap + kFramesToCrossFrame19 - 1);
    ASSERT_EQ(CountOf(firstLap, std::string(kLongEventName)), 1);

    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    const std::span<const Animation::FiredEvent> fired = rig.Tick(kFrameSeconds);
    const std::uint64_t requests = scope.Count();

    EXPECT_EQ(fired.size(), 2u) << "the window must hold the frame that fires both events";
    EXPECT_TRUE(std::ranges::any_of(fired, [&](const Animation::FiredEvent& event) {
        return event.NameId == HashStringId(pastCapacity);
    })) << "the event whose name is past the record's capacity";
    EXPECT_EQ(requests, 0u);
}

// The graph host evaluates on the thread that calls its Update and starts no job, so a ThisThread window sees every
// request of the wave. The warm frames play every clip and fire the event once before the window opens.
TEST(AnimationGraphHost, AWarmGraphCharacterAsksForNoMemory)
{
    AnimationGraphStore::Instance().ClearForTest();
    Animation::AnimationEventCollectorStore::Instance().ClearForTest();
    std::unique_ptr<Animation::StateMachineNode> root = BlendHeldInATransition();
    const Animation::StateMachineNode* machine = root.get();
    GraphPathRig rig(std::move(root));
    rig.AddSkinnedRuntime();
    size_t firedWhileWarm = 0;
    for (int frame = 0; frame < kWarmFrames; ++frame)
        firedWhileWarm += rig.Tick(kGraphFrameSeconds).size();

    size_t firedInWindow = 0;
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    for (int frame = 0; frame < kCountedFrames; ++frame)
        firedInWindow += rig.Tick(kGraphFrameSeconds).size();
    const std::uint64_t requests = scope.Count();

    RecordProperty("requestsIn120Frames", std::to_string(requests));
    EXPECT_EQ(firedWhileWarm, 1u);
    EXPECT_EQ(firedInWindow, 1u);
    EXPECT_TRUE(machine->IsTransitioning()) << "the window must run inside the transition";
    EXPECT_EQ(requests, 0u) << "requests in " << kCountedFrames << " warm frames";
    AnimationGraphStore::Instance().ClearForTest();
    Animation::AnimationEventCollectorStore::Instance().ClearForTest();
}

// The graph system writes an Animator only to take a command or parameters, or to bind its graph. A playing graph
// with no input and an Animator of another source keep their rows unmarked; a parameter set between two frames
// marks only the graph's row in the frame that takes it, and a Changed<Animator> reader sees it after that frame.
TEST(AnimationGraphHost, OnlyTakenInputMarksAGraphAnimator)
{
    AnimationGraphStore::Instance().ClearForTest();
    Animation::AnimationEventCollectorStore::Instance().ClearForTest();
    GraphPathRig rig(PlayerAt(0.0f, {}));
    const ECS::EntityHandle clipAnimator = rig.world.CreateEntity();
    rig.world.AddComponentImmediate(clipAnimator, Components::Animator{});
    rig.world.AddComponentImmediate(clipAnimator, Components::SkeletonRef{}); // an archetype of its own
    for (int frame = 0; frame < 3; ++frame)
        rig.Tick(kGraphFrameSeconds);

    uint64 gate = rig.world.GetGlobalSystemVersion();
    rig.graphSystem.Update(rig.world, kGraphFrameSeconds);
    EXPECT_TRUE(TestUtils::RowsChangedSince<Components::Animator>(rig.world, gate).empty()) << "a frame with no input";

    rig.world.GetComponentForWrite<Components::Animator>(rig.entity)->SetFloat(HashStringId("Speed"), 2.0f);
    gate = rig.world.GetGlobalSystemVersion();
    rig.graphSystem.Update(rig.world, kGraphFrameSeconds);
    EXPECT_EQ(TestUtils::RowsChangedSince<Components::Animator>(rig.world, gate),
              std::vector<ECS::EntityHandle>{rig.entity})
        << "the frame that takes the parameter";
    EXPECT_EQ(rig.world.GetComponent<Components::Animator>(rig.entity)->pendingGraphParamCount, 0u);
    AnimationGraphStore::Instance().ClearForTest();
    Animation::AnimationEventCollectorStore::Instance().ClearForTest();
}

// Graph animators in one chunk, all but the last, take a parameter in each frame. A frame that takes them grants the
// Animator column of the chunk once, not once for each animator, and a Changed<Animator> reader sees each row after it.
TEST(AnimationGraphHost, TakenParametersGrantTheAnimatorsChunkOnce)
{
    AnimationGraphStore::Instance().ClearForTest();
    Animation::AnimationEventCollectorStore::Instance().ClearForTest();
    constexpr size_t kAnimatorCount = 4;
    GraphPathRig rig(PlayerAt(0.0f, {}));
    std::vector<ECS::EntityHandle> animators{rig.entity};
    while (animators.size() < kAnimatorCount)
        animators.push_back(rig.AddGraphAnimator(PlayerAt(0.0f, {})));
    for (int frame = 0; frame < 3; ++frame)
        rig.Tick(kGraphFrameSeconds);

    for (size_t index = 0; index + 1 < animators.size(); ++index)
        rig.world.GetComponentForWrite<Components::Animator>(animators[index])->SetFloat(HashStringId("Speed"), 2.0f);
    const uint64 gate = rig.world.GetGlobalSystemVersion();
    const uint64 stampsBefore = rig.world.GetColumnStampCount();
    rig.graphSystem.Update(rig.world, kGraphFrameSeconds);
    const uint64 stamps = rig.world.GetColumnStampCount() - stampsBefore;
    RecordProperty("stamps", std::to_string(stamps));
    EXPECT_EQ(stamps, 1u) << "the column stamps of a frame that takes the parameters of " << kAnimatorCount - 1
                          << " of " << kAnimatorCount << " graph animators in one chunk";
    EXPECT_EQ(TestUtils::RowsChangedSince<Components::Animator>(rig.world, gate), animators);
    for (const ECS::EntityHandle animator : animators)
        EXPECT_EQ(rig.world.GetComponent<Components::Animator>(animator)->pendingGraphParamCount, 0u);
    AnimationGraphStore::Instance().ClearForTest();
    Animation::AnimationEventCollectorStore::Instance().ClearForTest();
}

// The control of AWarmGraphCharacterAsksForNoMemory: a request made inside the graph's evaluation reads 1.
TEST(AnimationGraphHost, TheCountSeesARequestInsideTheGraph)
{
    AnimationGraphStore::Instance().ClearForTest();
    Animation::AnimationEventCollectorStore::Instance().ClearForTest();
    GraphPathRig rig(std::make_unique<AllocatingNode>());
    rig.AddSkinnedRuntime();
    for (int frame = 0; frame < 3; ++frame)
        rig.Tick(kGraphFrameSeconds);

    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    rig.Tick(kGraphFrameSeconds);
    const std::uint64_t requests = scope.Count();

    EXPECT_EQ(requests, 1u);
    AnimationGraphStore::Instance().ClearForTest();
    Animation::AnimationEventCollectorStore::Instance().ClearForTest();
}
