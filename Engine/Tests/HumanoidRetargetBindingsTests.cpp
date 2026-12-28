#include <gtest/gtest.h>

#include "Animation/AnimationPose.h"
#include "Animation/EvaluationContext.h"
#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/PoseStack.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "AssetCore/AssetEvents.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/RetargetBindings.h"
#include "HumanoidRetargetSystemTestAccess.h"
#include "Mathematics/Interpolation.h"
#include "Memory/AllocationCountScope.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <glm/gtc/quaternion.hpp>

using namespace GameEngine;
namespace R = GameEngine::Engine::Renderer;
namespace A = GameEngine::Animation;
namespace C = GameEngine::Components;
namespace fs = std::filesystem;

namespace
{
template <class T>
struct TestAsset : T
{
    using T::SetState;
    using T::T;
};

constexpr float kFrameSeconds = 0.1f;
constexpr float kFadeSeconds = 0.4f;

// A pose that the caller owns, handed to a RetargetNode as its source.
class HeldPose final : public A::AnimGraphNode
{
  public:
    explicit HeldPose(const A::AnimationPose& pose) : m_Pose(pose) {}
    void Evaluate(A::EvaluationContext&, A::AnimationPose& outPose) override { outPose.CopyFrom(m_Pose); }

  private:
    const A::AnimationPose& m_Pose;
};

// One character whose clips come from three animation models, A, B and C. Each model has its own skeleton and rig: B
// and C put a Root above Hips and turn Hips and Spine at rest, and their rigs turn them back. The character's map pairs
// A with the target; clips of B and C retarget through the map that the engine builds for their model.
class RetargetBindingsTest : public testing::Test
{
  protected:
    struct Source
    {
        GUID Model;
        fs::path Path;
        uint32 Skeleton = 0;
        uint32 HipsBone = 0;
        uint32 SpineBone = 0;
        std::shared_ptr<A::HumanoidRig> Rig;
        std::shared_ptr<A::RetargetMap> Map;
    };

    fs::path Root, PreviousDirectory;
    AssetManager* Assets = nullptr;
    std::unique_ptr<ECS::World> World;
    std::unique_ptr<R::HumanoidRetargetSystem> System;
    GUID TargetModel = GUID::Generate();
    uint32 Target = 0;
    std::shared_ptr<A::HumanoidRig> TargetRig;
    Source SourceA, SourceB, SourceC;
    std::vector<std::shared_ptr<TestAsset<ModelAsset>>> Models;
    std::vector<std::pair<uint32, const Source*>> ClipSources;
    std::vector<uint32> Runtimes;

    void SetUp() override
    {
        PreviousDirectory = fs::current_path();
        Root = fs::temp_directory_path() / ("retarget-bindings-" + GUID::Generate().ToString());
        fs::create_directories(Root / "Assets");
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        auto& engine = EngineCore::GetInstance();
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = Root.string();
        config.AssetDirectory = "Assets";
        ASSERT_TRUE(engine.Initialize(config));
        Assets = &engine.GetAssetManager();
        World = std::make_unique<ECS::World>(nullptr);
        System = std::make_unique<R::HumanoidRetargetSystem>(nullptr);

        const glm::quat identity(1, 0, 0, 0);
        Target = Skeleton(Root / "Assets/target.fbx", {"Hips", "Spine", "Extra"}, {-1, 0, 0}, {identity, identity, identity});
        TargetRig = Rig("target.humanoidrig.json", TargetModel, 0, 1, identity, identity);

        SourceA = AddSource("a", {"Hips", "Spine"}, {-1, 0}, {identity, identity}, 0, 1);
        // A is another person in the target's bone order: a longer Spine, so its clips retarget.
        R::SkeletonStore::Instance().Get(SourceA.Skeleton)->RestTranslation[4] = 1.1f;
        const glm::quat bHips = glm::angleAxis(glm::radians(30.0f), glm::vec3(0, 1, 0));
        const glm::quat bSpine = glm::angleAxis(glm::radians(60.0f), glm::vec3(0, 0, 1));
        SourceB = AddSource("b", {"Root", "Hips", "Spine"}, {-1, 0, 1}, {identity, bHips, bSpine}, 1, 2);
        const glm::quat cHips = glm::angleAxis(glm::radians(-20.0f), glm::vec3(1, 0, 0));
        const glm::quat cSpine = glm::angleAxis(glm::radians(45.0f), glm::vec3(0, 1, 0));
        SourceC = AddSource("c", {"Root", "Hips", "Spine", "Head"}, {-1, 0, 1, 2}, {identity, cHips, cSpine, identity},
                            1, 2);

        // The character's own map pairs A with the target.
        auto map = std::make_shared<TestAsset<A::RetargetMap>>(GUID::Generate(), Root / "Assets/a.retargetmap.json");
        A::AutoCreateRetargetMap(*SourceA.Rig, *TargetRig, *map);
        map->SetSourceModelRef(SourceA.Model);
        map->SetTargetModelRef(TargetModel);
        map->SetState(AssetState::Loaded);
        Assets->RegisterLoadedAsset(map->GetGUID(), map);
        SourceA.Map = map;
        // The engine builds the map of B and of C with the target; the reference builds its own copy the same way.
        SourceB.Map = A::RetargetMap::BuildDefault(GUID::Generate(), *SourceB.Rig, SourceB.Model, *TargetRig, TargetModel);
        SourceC.Map = A::RetargetMap::BuildDefault(GUID::Generate(), *SourceC.Rig, SourceC.Model, *TargetRig, TargetModel);
    }

    void TearDown() override
    {
        System.reset();
        World.reset();
        for (const auto runtime : Runtimes)
            R::SkeletonStore::Instance().ReleaseRuntime(runtime);
        Models.clear();
        SourceA = {};
        SourceB = {};
        SourceC = {};
        TargetRig.reset();
        EngineCore::GetInstance().Shutdown();
        R::ClipStore::Instance().ClearForTest();
        std::error_code error;
        fs::current_path(PreviousDirectory, error);
        fs::remove_all(Root, error);
    }

    // A skeleton of the model at `path`. Each bone below the root sits 1 m above its parent.
    uint32 Skeleton(const fs::path& path, const std::vector<std::string>& names, const std::vector<int32>& parents,
                    const std::vector<glm::quat>& restRotations)
    {
        auto& store = R::SkeletonStore::Instance();
        const uint32 count = static_cast<uint32>(names.size());
        const uint32 id = store.CreateSkeleton(count);
        auto& s = *store.Get(id);
        s.SourceModelPath = path;
        s.BoneCount = s.SkinJointCount = count;
        s.Parent = parents;
        s.BoneNames = names;
        s.RestTranslation.assign(count * 3, 0);
        s.RestRotation.clear();
        s.RestScale.assign(count * 3, 1);
        s.BindPose.assign(count * 16, 0);
        s.InverseBind.assign(count * 16, 0);
        for (uint32 bone = 0; bone < count; ++bone)
        {
            if (parents[bone] >= 0)
                s.RestTranslation[bone * 3 + 1] = 1;
            const glm::quat& r = restRotations[bone];
            s.RestRotation.insert(s.RestRotation.end(), {r.x, r.y, r.z, r.w});
            for (uint32 k : {0u, 5u, 10u, 15u})
                s.BindPose[bone * 16 + k] = s.InverseBind[bone * 16 + k] = 1;
            s.JointNodes.push_back(bone);
        }
        s.BuildBoneNameLookup();
        return id;
    }

    // The humanoid rig of `model`: Hips and Spine at the two bones, turned back from their rest by the inverse rests.
    std::shared_ptr<A::HumanoidRig> Rig(const char* name, const GUID& model, uint32 hipsBone, uint32 spineBone,
                                        const glm::quat& hipsRest, const glm::quat& spineRest)
    {
        auto rig = std::make_shared<TestAsset<A::HumanoidRig>>(ModelAsset::DeriveHumanoidRigGuid(model),
                                                               Root / "Assets" / name);
        for (const auto bone : {A::HumanBone::Hips, A::HumanBone::Spine})
        {
            const bool hips = bone == A::HumanBone::Hips;
            A::HumanoidBoneMapping mapping;
            mapping.Canonical = bone;
            mapping.SourceBoneName = hips ? "Hips" : "Spine";
            mapping.CachedSourceIndex = static_cast<int32>(hips ? hipsBone : spineBone);
            mapping.RetargetPoseRotation = Mathematics::Quaternion(glm::inverse(hips ? hipsRest : spineRest));
            rig->BoneMapMutable().push_back(mapping);
        }
        A::HumanoidChain chain;
        chain.Kind = A::ChainKind::Spine;
        chain.Start = A::HumanBone::Hips;
        chain.End = A::HumanBone::Spine;
        chain.IncludeBones = {A::HumanBone::Hips, A::HumanBone::Spine};
        rig->ChainsMutable().push_back(chain);
        rig->ProportionsMutable().HipHeight = 1;
        rig->SetState(AssetState::Loaded);
        Assets->RegisterLoadedAsset(rig->GetGUID(), rig);
        return rig;
    }

    // A loaded animation model with its skeleton and its humanoid rig.
    Source AddSource(const std::string& name, const std::vector<std::string>& names, const std::vector<int32>& parents,
                     const std::vector<glm::quat>& restRotations, uint32 hipsBone, uint32 spineBone)
    {
        Source source;
        source.Path = Root / "Assets" / (name + ".fbx");
        std::ofstream(source.Path) << "animation model " << name;
        source.Skeleton = Skeleton(source.Path, names, parents, restRotations);
        source.HipsBone = hipsBone;
        source.SpineBone = spineBone;
        auto model = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(source.Path), source.Path);
        model->SetSkeletonIdForTest(source.Skeleton);
        model->SetMeshesForTest({});
        Assets->RegisterLoadedAsset(model->GetGUID(), model);
        Models.push_back(model);
        source.Model = model->GetGUID();
        source.Rig = Rig((name + ".humanoidrig.json").c_str(), source.Model, hipsBone, spineBone,
                         restRotations[hipsBone], restRotations[spineBone]);
        return source;
    }

    // A clip of 1 s of `source` that turns Hips from rest by `hipsTurn` and Spine from its rest to rest * `spineTurn`.
    uint32 ClipOf(const Source& source, const glm::quat& hipsTurn, const glm::quat& spineTurn)
    {
        const auto& skeleton = *R::SkeletonStore::Instance().Get(source.Skeleton);
        const auto rest = [&](uint32 bone)
        {
            const float* r = &skeleton.RestRotation[bone * 4];
            return glm::quat(r[3], r[0], r[1], r[2]);
        };
        std::vector<AnimChannel> channels;
        for (const auto& [bone, name, turn] : {std::tuple{source.HipsBone, "Hips", hipsTurn},
                                               std::tuple{source.SpineBone, "Spine", spineTurn}})
        {
            AnimChannel channel;
            channel.boneIndex = bone;
            channel.targetName = name;
            channel.targetNameId = HashStringId(name);
            channel.path = AnimPath::Rotation;
            for (const float time : {0.0f, 1.0f})
            {
                const glm::quat r = time == 0.0f ? rest(bone) : rest(bone) * turn;
                AnimKeyframe key{};
                key.time = time;
                key.rotation[0] = r.x;
                key.rotation[1] = r.y;
                key.rotation[2] = r.z;
                key.rotation[3] = r.w;
                key.scale[0] = key.scale[1] = key.scale[2] = 1;
                channel.keys.push_back(key);
            }
            channels.push_back(channel);
        }
        auto clip = std::make_shared<AnimationClip>(GUID::Generate(), "memory.anim");
        clip->SetChannelsAndDurationForTest(channels, 1);
        clip->SetSource(AssetReference(source.Model, AssetType::Model, PathToUtf8(source.Path)), 0);
        const uint32 index = R::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
        ClipSources.emplace_back(index, &source);
        return index;
    }

    ECS::EntityHandle Actor(uint32 clip)
    {
        C::SkeletonRef ref;
        ref.skeletonId = Target;
        ref.runtimeId = R::SkeletonStore::Instance().CreateRuntime(Target, R::SkeletonRuntimeKind::Skin);
        Runtimes.push_back(ref.runtimeId);
        C::AnimatorRef animator;
        animator.ClipIndex = clip;
        animator.Flags = C::AnimatorRef::kFlag_Loop;
        C::HumanoidRetargeterComponent retarget;
        retarget.Map.Set(SourceA.Map->GetGUID());
        retarget.SourceClipIndex = clip;
        retarget.SourceSkeletonId = SourceA.Skeleton;
        return World->Create(ref, animator, retarget).GetHandle();
    }

    // The Animator changes to `clip`, fading from the clip it plays over `fadeSeconds`. Every clip loops.
    void Play(ECS::EntityHandle actor, uint32 clip, float fadeSeconds)
    {
        C::AnimatorRef animator = R::Playback::Snapshot(*World, actor);
        R::Playback::SetAnimation(animator, clip, fadeSeconds);
        animator.Flags |= C::AnimatorRef::kFlag_Loop;
        R::Playback::Reanchor(*World, actor, animator);
    }

    // The Animator fades to `clip` over 0.3 s, then plays it alone: 10 frames of 0.1 s.
    void FadeTo(ECS::EntityHandle actor, uint32 clip)
    {
        Play(actor, clip, 0.3f);
        for (int frame = 0; frame < 10; ++frame)
            System->Update(*World, kFrameSeconds);
    }

    // The RetargetNode builds of the character so far.
    uint32 Builds(ECS::EntityHandle actor) const
    {
        return R::HumanoidRetargetSystemTestAccess::BuildGeneration(
            *System, World->GetComponent<C::SkeletonRef>(actor)->runtimeId);
    }

    const Source& SourceOf(uint32 clip) const
    {
        const auto found = std::find_if(ClipSources.begin(), ClipSources.end(),
                                        [clip](const auto& entry) { return entry.first == clip; });
        return *found->second;
    }

    const std::vector<float>& Palette(ECS::EntityHandle actor) const
    {
        const uint32 runtime = World->GetComponent<C::SkeletonRef>(actor)->runtimeId;
        return R::SkeletonStore::Instance().GetRuntime(runtime)->CompactSkinMatrices;
    }

    // The local pose of `clip` at `time` on the skeleton of its own model.
    R::PoseSampleWorkspace Sample(uint32 clip, float time) const
    {
        const auto& skeleton = *R::SkeletonStore::Instance().Get(SourceOf(clip).Skeleton);
        const auto sampled = R::ClipStore::Instance().Get(clip);
        R::PoseSampleWorkspace workspace;
        R::SampleLocalAnimationPose(skeleton, sampled.get(), A::BindClipChannels(skeleton, *sampled).Bones, time,
                                    workspace);
        return workspace;
    }

    // `sample`, a pose of `source`, retargeted onto the target by a RetargetNode built for this call alone.
    A::AnimationPose Retarget(const Source& source, const R::PoseSampleWorkspace& sample) const
    {
        const auto& store = R::SkeletonStore::Instance();
        const auto& sourceSkeleton = *store.Get(source.Skeleton);
        const auto& target = *store.Get(Target);
        A::AnimationPose sourcePose;
        sourcePose.Resize(sourceSkeleton.BoneCount);
        for (uint32 bone = 0; bone < sourceSkeleton.BoneCount; ++bone)
        {
            const auto& trs = sample.Pose[bone];
            sourcePose.Positions[bone] = Mathematics::Vector3(trs.t.x, trs.t.y, trs.t.z);
            sourcePose.Rotations[bone] = Mathematics::Quaternion(trs.r);
            sourcePose.Scales[bone] = Mathematics::Vector3(trs.s.x, trs.s.y, trs.s.z);
        }
        HeldPose provider(sourcePose);
        A::RetargetNode node;
        node.Configure(&provider, source.Rig.get(), TargetRig.get(), source.Map.get());
        EXPECT_TRUE(node.Build(sourceSkeleton, target));
        A::PoseStack scratch;
        scratch.Reserve(std::max(sourceSkeleton.BoneCount, target.BoneCount));
        A::EvaluationContext context;
        context.SourceSkeleton = &sourceSkeleton;
        context.TargetSkeleton = &target;
        context.ScratchStack = &scratch;
        context.DeltaTime = kFrameSeconds;
        A::AnimationPose targetPose;
        targetPose.Resize(target.BoneCount);
        node.Evaluate(context, targetPose);
        return targetPose;
    }

    // The palette of the Animator's clips through fresh RetargetNodes: two clips of one model blend on that model's
    // skeleton before one retarget; clips of two models retarget each through its own rig, then blend.
    std::vector<float> FreshPalette(const C::AnimatorRef& animator) const
    {
        const Source& incoming = SourceOf(animator.ClipIndex);
        R::PoseSampleWorkspace current = Sample(animator.ClipIndex, animator.AnchorTime);
        A::AnimationPose pose;
        if (!R::Playback::IsBlending(animator))
            pose = Retarget(incoming, current);
        else if (const Source& outgoing = SourceOf(animator.PrevClipIndex); &outgoing == &incoming)
        {
            R::BlendLocalPoses(current, Sample(animator.PrevClipIndex, animator.PrevAnchorTime),
                               R::Playback::BlendAlpha(animator));
            pose = Retarget(incoming, current);
        }
        else
            A::AnimationPose::Blend(Retarget(outgoing, Sample(animator.PrevClipIndex, animator.PrevAnchorTime)),
                                    Retarget(incoming, current), Math::Clamp01(R::Playback::BlendAlpha(animator)),
                                    pose);
        std::vector<float> palette;
        R::PoseSampleWorkspace workspace;
        A::EmitSkinMatricesFromAnimationPose(*R::SkeletonStore::Instance().Get(Target), pose, &palette, workspace);
        return palette;
    }
};

// One character goes through each way its clips change source, 40 frames of 0.1 s: a clip of A, a fade between two
// clips of A, a fade from A to B, a return to A in the middle of that fade, a fade to C and back to A, a map reload,
// and a cut to B. On every frame its palette is, byte for byte, the palette that fresh RetargetNodes give for the
// Animator's clips at that frame.
TEST_F(RetargetBindingsTest, ASequenceOfSourceChangesAndFadesDrawsWhatAFreshRetargetDraws)
{
    const glm::quat turnX = glm::angleAxis(glm::radians(40.0f), glm::vec3(1, 0, 0));
    const glm::quat turnY = glm::angleAxis(glm::radians(70.0f), glm::vec3(0, 1, 0));
    const glm::quat turnZ = glm::angleAxis(glm::radians(-50.0f), glm::vec3(0, 0, 1));
    const uint32 a1 = ClipOf(SourceA, turnY, turnX);
    const uint32 a2 = ClipOf(SourceA, turnZ, turnY);
    const uint32 b1 = ClipOf(SourceB, turnX, turnZ);
    const uint32 c1 = ClipOf(SourceC, turnY, turnZ);
    const auto actor = Actor(a1);

    struct Change
    {
        int Frame;
        uint32 Clip;
        float FadeSeconds;
    };
    const Change changes[] = {{5, a2, kFadeSeconds},  {10, b1, kFadeSeconds}, {12, a2, kFadeSeconds},
                              {18, c1, kFadeSeconds}, {24, a1, kFadeSeconds}, {30, b1, 0.0f},
                              {34, a1, kFadeSeconds}};
    constexpr int kFrames = 40;
    constexpr int kMapReloadFrame = 20;
    int fadesWithinOneModel = 0;
    int fadesAcrossModels = 0;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        for (const Change& change : changes)
            if (change.Frame == frame)
                Play(actor, change.Clip, change.FadeSeconds);
        if (frame == kMapReloadFrame)
            Assets->GetEventDispatcher().DispatchEvent(AssetEvents::AssetReloaded(
                SourceA.Map->GetGUID(), AssetType::RetargetMap, SourceA.Map->GetPath()));
        System->Update(*World, kFrameSeconds);

        const C::AnimatorRef animator = R::Playback::Snapshot(*World, actor);
        if (R::Playback::IsBlending(animator))
            ++(&SourceOf(animator.PrevClipIndex) == &SourceOf(animator.ClipIndex) ? fadesWithinOneModel
                                                                                   : fadesAcrossModels);
        const std::vector<float> expected = FreshPalette(animator);
        const std::vector<float>& drawn = Palette(actor);
        ASSERT_EQ(drawn.size(), expected.size()) << "frame " << frame;
        float largest = 0.0f;
        for (size_t i = 0; i < drawn.size(); ++i)
            largest = std::max(largest, std::fabs(drawn[i] - expected[i]));
        EXPECT_EQ(std::memcmp(drawn.data(), expected.data(), drawn.size() * sizeof(float)), 0)
            << "frame " << frame << ": the largest difference is " << largest;
    }
    EXPECT_GT(fadesWithinOneModel, 0) << "premise: the sequence fades between two clips of one model";
    EXPECT_GT(fadesAcrossModels, 0) << "premise: the sequence fades between clips of two models";
}

// A character that fades from a clip of A to one of B, to one of C and back to A, three times, builds the binding of
// each model once. After the first cycle its frames ask for no more memory than frames of one clip.
TEST_F(RetargetBindingsTest, ABodyThatCyclesThreeSourcesBuildsEachBindingOnce)
{
    const glm::quat turnX = glm::angleAxis(glm::radians(40.0f), glm::vec3(1, 0, 0));
    const glm::quat turnY = glm::angleAxis(glm::radians(70.0f), glm::vec3(0, 1, 0));
    const uint32 clipA = ClipOf(SourceA, turnY, turnX);
    const uint32 clipB = ClipOf(SourceB, turnX, turnY);
    const uint32 clipC = ClipOf(SourceC, turnY, turnY);
    const auto actor = Actor(clipA);
    System->Update(*World, kFrameSeconds);
    for (const uint32 clip : {clipB, clipC, clipA})
        FadeTo(actor, clip);
    EXPECT_EQ(Builds(actor), 3u) << "the first cycle builds one binding for each model";

    uint64 oneClip = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = 0; frame < 60; ++frame)
            System->Update(*World, kFrameSeconds);
        oneClip = scope.Count();
    }
    uint64 cycling = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int cycle = 0; cycle < 2; ++cycle)
            for (const uint32 clip : {clipB, clipC, clipA})
                FadeTo(actor, clip);
        cycling = scope.Count();
    }
    EXPECT_EQ(Builds(actor), 3u) << "three cycles build each model's binding once";
    std::printf("[frame-count] one character, 60 warm frames: one clip %llu, two cycles of three models %llu\n",
                static_cast<unsigned long long>(oneClip), static_cast<unsigned long long>(cycling));
    EXPECT_EQ(cycling, oneClip);
}

// Marks the binding of `source` built, so a later Acquire tells the kept binding (built) from a new one (not built).
void AcquireAndMark(R::RetargetBindings& bindings, uint32 source, uint64 frame)
{
    bindings.Acquire(GUID(), {source, GUID()}, frame).Built = true;
}

// With the bound of idle bindings reached, a new source replaces the idle binding used least recently.
TEST(RetargetBindingsBound, ANewSourceReplacesTheIdleBindingUsedLeastRecently)
{
    constexpr uint32 kKept = static_cast<uint32>(R::RetargetBindings::kRetainedSources);
    R::RetargetBindings bindings;
    for (uint32 source = 1; source <= kKept; ++source)
        AcquireAndMark(bindings, source, source);
    AcquireAndMark(bindings, 1, 20); // source 2 is now the binding used least recently

    EXPECT_FALSE(bindings.Acquire(GUID(), {kKept + 1, GUID()}, 30).Built) << "a new source gets a new binding";
    EXPECT_TRUE(bindings.Acquire(GUID(), {1, GUID()}, 40).Built) << "the binding used again is kept";
    EXPECT_FALSE(bindings.Acquire(GUID(), {2, GUID()}, 50).Built) << "the least recently used binding is replaced";
    EXPECT_EQ(bindings.Entries().size(), R::RetargetBindings::kRetainedSources);
}

// A frame that uses more sources than the bound keeps the binding of each of them for the next frame.
TEST(RetargetBindingsBound, MoreSourcesThanTheBoundInOneFrameBuildNothingInTheNext)
{
    constexpr uint32 kInUse = static_cast<uint32>(R::RetargetBindings::kRetainedSources) + 1;
    R::RetargetBindings bindings;
    for (uint32 source = 1; source <= kInUse; ++source)
        AcquireAndMark(bindings, source, 1);
    for (uint32 source = 1; source <= kInUse; ++source)
        EXPECT_TRUE(bindings.Acquire(GUID(), {source, GUID()}, 2).Built) << "source " << source;
    EXPECT_EQ(bindings.Entries().size(), kInUse);
}

// When bindings in use go idle, a later frame drops the idle bindings beyond the bound.
TEST(RetargetBindingsBound, IdleBindingsBeyondTheBoundAreDroppedInALaterFrame)
{
    constexpr uint32 kInUse = static_cast<uint32>(R::RetargetBindings::kRetainedSources) + 2;
    R::RetargetBindings bindings;
    for (uint32 source = 1; source <= kInUse; ++source)
        AcquireAndMark(bindings, source, 1);
    bindings.Acquire(GUID(), {kInUse + 1, GUID()}, 4);
    EXPECT_EQ(bindings.Entries().size(), R::RetargetBindings::kRetainedSources);
}

} // namespace
