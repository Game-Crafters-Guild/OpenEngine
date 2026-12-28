#include <gtest/gtest.h>

#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/RetargetMap.h"
#include "AssetCore/AssetEvents.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "Engine/Rendering/Systems/BoneSocketResolutions.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "ECSModules/Rendering/Systems/SkinningUploadSystem.h"
#include "Engine/Rendering/BonePaletteLayout.h"
#include "Engine/Rendering/IRenderFeature.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RetargetGPUDataStore.h"
#include "Engine/Rendering/RetargetRenderFeature.h"
#include "Engine/Rendering/RetargetSubmission.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Engine/Rendering/SkinnedPoseChoice.h"
#include "EngineLogCapture.h"
#include "EngineTestShaderSetup.h"
#include "HangGuard.h"
#include "HumanoidRetargetSystemTestAccess.h"
#include "Jobs/HeldWorkers.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "RGPassQuery.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "ScopedPipelineFrame.h"
#include "SkinningKernelTestFrame.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <numeric>
#include <optional>
#include <string>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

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

// The animation models of these tests rest Spine longer than the target does: another person on the same bone layout,
// whose clips retarget. The retarget takes places from the target's rest, so no retargeted value reads this length.
constexpr float kSourceSpineLength = 1.1f;

class RetargetSourceTest : public testing::Test
{
  protected:
    fs::path Root, PreviousDirectory, SourcePath;
    AssetManager* Assets = nullptr;
    std::unique_ptr<ECS::World> World;
    std::unique_ptr<R::HumanoidRetargetSystem> System;
    std::shared_ptr<TestAsset<ModelAsset>> SourceModel;
    std::shared_ptr<A::HumanoidRig> SourceRig, TargetRig;
    // The target model is not loaded; only its rig is registered.
    GUID TargetModel = GUID::Generate();
    std::shared_ptr<TestAsset<A::RetargetMap>> Map;
    uint32 Source = 0, Target = 0;
    std::vector<uint32> Runtimes;

    void SetUp() override
    {
        PreviousDirectory = fs::current_path();
        Root = fs::temp_directory_path() / ("retarget-source-" + GUID::Generate().ToString());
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
        SourcePath = Root / "Assets/source.fbx";
        std::ofstream(SourcePath) << "in-memory model fixture";
        Source = Skeleton(2, SourcePath, kSourceSpineLength);
        Target = Skeleton(3, Root / "Assets/target.fbx");
        SourceModel = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(SourcePath), SourcePath);
        SourceModel->SetSkeletonIdForTest(Source);
        SourceModel->SetMeshesForTest({});
        Assets->RegisterLoadedAsset(SourceModel->GetGUID(), SourceModel);
        SourceRig = Rig("source.humanoidrig.json", SourceModel->GetGUID());
        TargetRig = Rig("target.humanoidrig.json", TargetModel);
        Map = std::make_shared<TestAsset<A::RetargetMap>>(GUID::Generate(), Root / "Assets/pair.retargetmap.json");
        A::AutoCreateRetargetMap(*SourceRig, *TargetRig, *Map);
        Map->SetSourceModelRef(SourceModel->GetGUID());
        Map->SetTargetModelRef(TargetModel);
        Map->SetState(AssetState::Loaded);
        Assets->RegisterLoadedAsset(Map->GetGUID(), Map);
    }

    void TearDown() override
    {
        System.reset();
        World.reset();
        for (const auto runtime : Runtimes)
            R::SkeletonStore::Instance().ReleaseRuntime(runtime);
        SourceModel.reset();
        SecondModels.clear();
        SourceRig.reset();
        TargetRig.reset();
        Map.reset();
        EngineCore::GetInstance().Shutdown();
        R::ClipStore::Instance().ClearForTest();
        std::error_code error;
        fs::current_path(PreviousDirectory, error);
        fs::remove_all(Root, error);
    }

    uint32 Skeleton(uint32 count, const fs::path& path, float spineLength = 1.0f)
    {
        auto& store = R::SkeletonStore::Instance();
        const auto id = store.CreateSkeleton(count);
        auto& s = *store.Get(id);
        s.SourceModelPath = path;
        s.BoneCount = count;
        s.SkinJointCount = count;
        s.Parent.resize(count, 0);
        s.Parent[0] = -1;
        s.BoneNames = {"Hips", "Spine"};
        while (s.BoneNames.size() < count)
            s.BoneNames.push_back("Extra" + std::to_string(s.BoneNames.size()));
        s.RestTranslation.assign(count * 3, 0);
        s.RestTranslation[4] = spineLength;
        s.RestRotation.assign(count * 4, 0);
        s.RestScale.assign(count * 3, 1);
        s.BindPose.assign(count * 16, 0);
        s.InverseBind.assign(count * 16, 0);
        for (uint32 b = 0; b < count; ++b)
        {
            s.RestRotation[b * 4 + 3] = 1;
            for (uint32 k : {0u, 5u, 10u, 15u})
                s.BindPose[b * 16 + k] = s.InverseBind[b * 16 + k] = 1;
        }
        s.JointNodes.resize(count);
        std::iota(s.JointNodes.begin(), s.JointNodes.end(), 0);
        s.BuildBoneNameLookup();
        return id;
    }

    std::shared_ptr<A::HumanoidRig> Rig(const char* name, const GUID& model)
    {
        auto rig = std::make_shared<TestAsset<A::HumanoidRig>>(ModelAsset::DeriveHumanoidRigGuid(model),
                                                               Root / "Assets" / name);
        for (const auto bone : {A::HumanBone::Hips, A::HumanBone::Spine})
        {
            A::HumanoidBoneMapping mapping;
            mapping.Canonical = bone;
            mapping.SourceBoneName = bone == A::HumanBone::Hips ? "Hips" : "Spine";
            mapping.CachedSourceIndex = bone == A::HumanBone::Hips ? 0 : 1;
            mapping.RetargetPoseRotation = Mathematics::Quaternion::Identity();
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

    // Unloads `rig` from the asset manager, as an eviction does, and registers a new object under
    // its GUID: the same rig with a tilted spine. The copy is taken before the unload clears it.
    void ReturnWithTiltedSpine(std::shared_ptr<A::HumanoidRig>& rig)
    {
        auto returned = std::make_shared<TestAsset<A::HumanoidRig>>(rig->GetGUID(), rig->GetPath());
        returned->BoneMapMutable() = rig->BoneMap();
        returned->ChainsMutable() = rig->Chains();
        returned->ProportionsMutable() = rig->Proportions();
        returned->BoneMapMutable()[1].RetargetPoseRotation =
            Mathematics::Quaternion(glm::angleAxis(glm::radians(90.0f), glm::vec3(0, 0, 1)));
        returned->SetState(AssetState::Loaded);
        Assets->UnregisterLoadedAsset(rig->GetGUID());
        Assets->RegisterLoadedAsset(returned->GetGUID(), returned);
        rig = returned;
    }

    uint32 Clip(bool sourceInfo = true, fs::path assetPath = "memory.anim", std::optional<GUID> modelGuid = {})
    {
        auto clip = std::make_shared<AnimationClip>(GUID::Generate(), std::move(assetPath));
        AnimChannel channel;
        channel.boneIndex = 1;
        channel.targetName = "Spine";
        channel.targetNameId = HashStringId("Spine");
        channel.path = AnimPath::Rotation;
        AnimKeyframe key{};
        key.rotation[0] = .258819f;
        key.rotation[3] = .965926f;
        key.scale[0] = key.scale[1] = key.scale[2] = 1;
        channel.keys.push_back(key);
        clip->SetChannelsAndDurationForTest({channel}, 1);
        if (sourceInfo)
            clip->SetSource(AssetReference(modelGuid.value_or(Assets->ResolveAssetGuid(SourcePath)), AssetType::Model,
                                           PathToUtf8(SourcePath)),
                            0);
        return R::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
    }

    ECS::EntityHandle SameRigActor(uint32 clip, uint32 skeleton = 0)
    {
        C::SkeletonRef ref;
        ref.skeletonId = skeleton ? skeleton : Target;
        ref.runtimeId = R::SkeletonStore::Instance().CreateRuntime(ref.skeletonId);
        Runtimes.push_back(ref.runtimeId);
        C::AnimatorRef anim;
        anim.ClipIndex = clip;
        anim.Flags = C::AnimatorRef::kFlag_Loop;
        return World->Create(ref, anim).GetHandle();
    }

    ECS::EntityHandle Actor(uint32 clip, uint32 cachedSource, uint32 previousClip = 0,
                            R::SkeletonRuntimeKind kind = R::SkeletonRuntimeKind::Skin, GUID map = GUID::Null())
    {
        C::SkeletonRef ref;
        ref.skeletonId = Target;
        ref.runtimeId = R::SkeletonStore::Instance().CreateRuntime(Target, kind);
        Runtimes.push_back(ref.runtimeId);
        C::AnimatorRef anim;
        anim.ClipIndex = clip;
        anim.Flags = C::AnimatorRef::kFlag_Loop;
        C::HumanoidRetargeterComponent retarget;
        retarget.Map.Set(map.IsNull() ? Map->GetGUID() : map);
        retarget.SourceClipIndex = previousClip ? previousClip : clip;
        retarget.SourceSkeletonId = cachedSource;
        return World->Create(ref, anim, retarget).GetHandle();
    }
    // A second animation model, B. Its skeleton puts a Root before Hips and turns Hips and Spine at rest; its rig turns
    // them back to the canonical pose. So a clip of B poses the target right only on B's skeleton and through B's rig.
    struct SecondSource
    {
        uint32 Skeleton = 0;
        GUID Model;
        fs::path Path;
        std::shared_ptr<A::HumanoidRig> Rig;
        std::shared_ptr<TestAsset<A::RetargetMap>> Map;
    };

    SecondSource AddSecondSource()
    {
        SecondSource b;
        const fs::path path = Root / "Assets/packb.fbx";
        std::ofstream(path) << "second animation model";
        auto& store = R::SkeletonStore::Instance();
        b.Skeleton = store.CreateSkeleton(3);
        auto& s = *store.Get(b.Skeleton);
        s.SourceModelPath = path;
        s.BoneCount = s.SkinJointCount = 3;
        s.Parent = {-1, 0, 1};
        s.BoneNames = {"Root", "Hips", "Spine"};
        s.RestTranslation = {0, 0, 0, 0, 0, 0, 0, 1, 0};
        s.RestScale.assign(9, 1);
        const glm::quat hipsRest = glm::angleAxis(glm::radians(30.0f), glm::vec3(0, 1, 0));
        const glm::quat spineRest = glm::angleAxis(glm::radians(60.0f), glm::vec3(0, 0, 1));
        s.RestRotation = {0, 0, 0, 1, hipsRest.x, hipsRest.y, hipsRest.z, hipsRest.w,
                          spineRest.x, spineRest.y, spineRest.z, spineRest.w};
        s.BindPose.assign(48, 0);
        s.InverseBind.assign(48, 0);
        for (uint32 bone = 0; bone < 3; ++bone)
            for (uint32 k : {0u, 5u, 10u, 15u})
                s.BindPose[bone * 16 + k] = s.InverseBind[bone * 16 + k] = 1;
        s.JointNodes = {0, 1, 2};
        s.BuildBoneNameLookup();

        auto model = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(path), path);
        model->SetSkeletonIdForTest(b.Skeleton);
        model->SetMeshesForTest({});
        Assets->RegisterLoadedAsset(model->GetGUID(), model);
        SecondModels.push_back(model);
        b.Model = model->GetGUID();
        b.Path = path;

        b.Rig = Rig("packb.humanoidrig.json", b.Model);
        auto& bones = b.Rig->BoneMapMutable();
        bones[0].CachedSourceIndex = 1;
        bones[0].RetargetPoseRotation = Mathematics::Quaternion(glm::inverse(hipsRest));
        bones[1].CachedSourceIndex = 2;
        bones[1].RetargetPoseRotation = Mathematics::Quaternion(glm::inverse(spineRest));

        b.Map = std::make_shared<TestAsset<A::RetargetMap>>(GUID::Generate(), Root / "Assets/packb.retargetmap.json");
        A::AutoCreateRetargetMap(*b.Rig, *TargetRig, *b.Map);
        b.Map->SetSourceModelRef(b.Model);
        b.Map->SetTargetModelRef(TargetModel);
        b.Map->SetState(AssetState::Loaded);
        Assets->RegisterLoadedAsset(b.Map->GetGUID(), b.Map);
        return b;
    }

    // A map file for clips of B.
    fs::path MapFileOf(const SecondSource& b) const
    {
        return Root / "Assets" / (b.Path.stem().string() + "_to_target.retargetmap.json");
    }

    // Writes and registers a map file of B and the target at MapFileOf(b), the same pairing as b.Map, and returns its
    // path.
    fs::path WriteMapFile(const SecondSource& b)
    {
        const fs::path path = MapFileOf(b);
        A::RetargetMap map(GUID::Generate(), path);
        A::AutoCreateRetargetMap(*b.Rig, *TargetRig, map);
        map.SetSourceModelRef(b.Model);
        map.SetTargetModelRef(TargetModel);
        EXPECT_TRUE(map.SaveToPath(path));
        EXPECT_FALSE(Assets->ResolveAssetGuid(path).IsNull());
        return path;
    }

    // A clip of the model at `path` that turns the bone named Spine, at `spineBone` on that model's skeleton, to
    // `rotation`.
    uint32 ClipOf(const fs::path& path, uint32 spineBone, const glm::quat& rotation)
    {
        const uint32 index = Clip();
        auto clip = R::ClipStore::Instance().Get(index);
        std::vector<AnimChannel> channels = clip->GetChannels();
        channels[0].boneIndex = spineBone;
        channels[0].keys[0].rotation[0] = rotation.x;
        channels[0].keys[0].rotation[1] = rotation.y;
        channels[0].keys[0].rotation[2] = rotation.z;
        channels[0].keys[0].rotation[3] = rotation.w;
        clip->SetChannelsAndDurationForTest(channels, clip->GetDuration());
        clip->SetSource(AssetReference(Assets->ResolveAssetGuid(path), AssetType::Model, PathToUtf8(path)), 0);
        return index;
    }

    // A clip of 1 s that turns Spine from its rest at 0 s to the turn of Clip() at 1 s.
    uint32 RisingClip(bool sourceInfo = true)
    {
        const uint32 index = Clip(sourceInfo);
        auto clip = R::ClipStore::Instance().Get(index);
        std::vector<AnimChannel> channels = clip->GetChannels();
        AnimKeyframe start = channels[0].keys[0];
        start.rotation[0] = 0.0f;
        start.rotation[3] = 1.0f;
        AnimKeyframe end = channels[0].keys[0];
        end.time = 1.0f;
        channels[0].keys = {start, end};
        clip->SetChannelsAndDurationForTest(channels, 1.0f);
        return index;
    }

    // The Animator plays `clip` from `time`; with `previous`, it fades from that clip, at `alpha` of the way.
    void Play(ECS::EntityHandle actor, uint32 clip, float time, uint32 previous = 0, float alpha = 1.0f)
    {
        C::AnimatorRef animator = R::Playback::Snapshot(*World, actor);
        animator.ClipIndex = clip;
        animator.AnchorTime = time;
        animator.ClearBlend();
        if (previous != 0)
        {
            animator.PrevClipIndex = previous;
            animator.PrevAnchorTime = time;
            animator.BlendDuration = 1.0f;
            animator.BlendAnchor = alpha;
        }
        R::Playback::Reanchor(*World, actor, animator);
    }

    // An actor whose clip `outgoing`, played once, has ended, and which now fades into the looping clip `incoming`.
    ECS::EntityHandle FadeFromEnded(uint32 outgoing, uint32 incoming)
    {
        const auto actor = Actor(outgoing, Source);
        C::AnimatorRef animator = R::Playback::Snapshot(*World, actor);
        animator.Flags = 0;
        animator.AnchorTime = 1.0f;
        R::Playback::SetAnimation(animator, incoming, 0.5f);
        animator.Flags |= C::AnimatorRef::kFlag_Loop;
        R::Playback::Reanchor(*World, actor, animator);
        return actor;
    }

    std::vector<std::shared_ptr<TestAsset<ModelAsset>>> SecondModels;

    // The target's own model, loaded with a rig, at the path that the target skeleton names.
    struct OwnModel
    {
        fs::path Path;
        std::shared_ptr<A::HumanoidRig> Rig;
    };

    OwnModel AddOwnModel()
    {
        OwnModel own;
        own.Path = R::SkeletonStore::Instance().Get(Target)->SourceModelPath;
        std::ofstream(own.Path) << "target model";
        auto model = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(own.Path), own.Path);
        model->SetSkeletonIdForTest(Target);
        model->SetMeshesForTest({});
        Assets->RegisterLoadedAsset(model->GetGUID(), model);
        own.Rig = Rig("own.humanoidrig.json", model->GetGUID());
        SecondModels.push_back(std::move(model));
        return own;
    }

    // Another file of the target's model, as an idle clip file beside it: a skeleton of its own, under another id, in
    // the target's bone order. Unkeyed bones of the target draw RestLocalMatrix on the plain route: here it moves Hips
    // by `hipsRestLift` from the rest that RestTranslation gives, so a palette built another way differs.
    fs::path AddSiblingModel(float hipsRestLift)
    {
        const fs::path path = Root / "Assets/target_idle.glb";
        std::ofstream(path) << "sibling clip file";
        auto model = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(path), path);
        model->SetSkeletonIdForTest(Skeleton(3, path));
        model->SetMeshesForTest({});
        Assets->RegisterLoadedAsset(model->GetGUID(), model);
        SecondModels.push_back(std::move(model));
        auto& target = *R::SkeletonStore::Instance().Get(Target);
        target.RestLocalMatrix.assign(target.BoneCount * 16u, 0.0f);
        for (uint32 bone = 0; bone < target.BoneCount; ++bone)
        {
            glm::mat4 rest = glm::translate(glm::mat4(1.0f), glm::make_vec3(&target.RestTranslation[bone * 3u]));
            if (bone == 0)
                rest[3][1] += hipsRestLift;
            std::memcpy(&target.RestLocalMatrix[bone * 16u], glm::value_ptr(rest), sizeof(rest));
        }
        return path;
    }

    // Another person's animation model in the target's bone order, with its rig and its map to the target. Its Spine
    // rests at `spineLength`.
    SecondSource AddTwinSource(float spineLength)
    {
        SecondSource twin;
        twin.Path = Root / "Assets/twin.fbx";
        std::ofstream(twin.Path) << "twin animation model";
        twin.Skeleton = Skeleton(3, twin.Path, spineLength);
        auto model = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(twin.Path), twin.Path);
        model->SetSkeletonIdForTest(twin.Skeleton);
        model->SetMeshesForTest({});
        Assets->RegisterLoadedAsset(model->GetGUID(), model);
        SecondModels.push_back(model);
        twin.Model = model->GetGUID();
        twin.Rig = Rig("twin.humanoidrig.json", twin.Model);
        twin.Map = std::make_shared<TestAsset<A::RetargetMap>>(GUID::Generate(), Root / "Assets/twin.retargetmap.json");
        A::AutoCreateRetargetMap(*twin.Rig, *TargetRig, *twin.Map);
        twin.Map->SetSourceModelRef(twin.Model);
        twin.Map->SetTargetModelRef(TargetModel);
        twin.Map->SetState(AssetState::Loaded);
        Assets->RegisterLoadedAsset(twin.Map->GetGUID(), twin.Map);
        return twin;
    }

    // A clip of the model at `path`, or of no model when `path` is empty, that turns Spine and turns and moves the
    // third bone, which no rig maps (cloth).
    uint32 ClothClipOf(const fs::path& path)
    {
        const uint32 index = Clip(!path.empty());
        auto clip = R::ClipStore::Instance().Get(index);
        std::vector<AnimChannel> channels = clip->GetChannels();
        AnimChannel turn = channels[0];
        turn.boneIndex = 2;
        turn.targetName = "Extra2";
        turn.targetNameId = HashStringId("Extra2");
        const glm::quat sway = glm::angleAxis(glm::radians(50.0f), glm::vec3(0, 0, 1));
        turn.keys[0].rotation[0] = sway.x;
        turn.keys[0].rotation[1] = sway.y;
        turn.keys[0].rotation[2] = sway.z;
        turn.keys[0].rotation[3] = sway.w;
        AnimChannel move = turn;
        move.path = AnimPath::Translation;
        move.keys[0].translation[0] = 0.1f;
        move.keys[0].translation[1] = 0.2f;
        channels.push_back(turn);
        channels.push_back(move);
        clip->SetChannelsAndDurationForTest(channels, clip->GetDuration());
        if (!path.empty())
            clip->SetSource(AssetReference(Assets->ResolveAssetGuid(path), AssetType::Model, PathToUtf8(path)), 0);
        return index;
    }

    const C::HumanoidRetargeterComponent& State(ECS::EntityHandle h) { return *World->GetComponent<C::HumanoidRetargeterComponent>(h); }
    const std::vector<float>& Palette(ECS::EntityHandle h)
    {
        return R::SkeletonStore::Instance().GetRuntime(World->GetComponent<C::SkeletonRef>(h)->runtimeId)->CompactSkinMatrices;
    }

    // Two characters with the component, posed by a clip of the source model, then play a fitting clip that names the
    // file `path` with `model`. Both hold their last pose over three updates. Returns the warnings of those updates.
    std::vector<std::string> HoldLastPoseOnClipOf(const GUID& model, const std::string& path)
    {
        const uint32 posing = ClipOf(SourcePath, 1, glm::angleAxis(glm::radians(40.0f), glm::vec3(1, 0, 0)));
        const uint32 unusable = Clip();
        R::ClipStore::Instance().Get(unusable)->SetSource(AssetReference(model, AssetType::Model, path), 0);
        const ECS::EntityHandle actors[] = {Actor(posing, Source), Actor(posing, Source)};
        System->Update(*World, 0.0f);
        std::vector<std::vector<float>> lastPoses;
        for (const ECS::EntityHandle actor : actors)
        {
            lastPoses.push_back(Palette(actor));
            EXPECT_FALSE(lastPoses.back().empty()) << "premise: the first clip poses the character";
            Play(actor, unusable, 0.0f);
        }
        std::vector<std::string> lines;
        {
            TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
            Logger::Log::Warning("RetargetSourceTest sink is live");
            for (int update = 0; update < 3; ++update)
                System->Update(*World, 0.0f);
            Logger::Log::Flush();
        }
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
        for (size_t n = 0; n < lastPoses.size(); ++n)
            EXPECT_EQ(Palette(actors[n]), lastPoses[n]) << "character " << n << " did not hold its last pose";
        return lines;
    }
};

TEST_F(RetargetSourceTest, ClipChangeResolvesTheAnimationModelBeforeEvaluation)
{
    const auto actor = Actor(Clip(), Target, Clip());
    System->Update(*World, .1f);
    EXPECT_EQ(State(actor).SourceSkeletonId, Source);
    EXPECT_FALSE(Palette(actor).empty());
}

// A crossfade samples the outgoing and the incoming source clip through an entry each: the table binds each clip once,
// not once a frame.
TEST_F(RetargetSourceTest, ACrossfadeBindsEachSourceClipOnce)
{
    const uint32 outgoing = Clip();
    const auto actor = Actor(Clip(), Source);
    C::AnimatorRef* animator = World->GetComponentForWrite<C::AnimatorRef>(actor);
    animator->PrevClipIndex = outgoing;
    animator->BlendDuration = 100.0f;
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        for (int frame = 0; frame < 3; ++frame)
            System->Update(*World, .1f);
        Logger::Log::Flush();
    }
    EXPECT_FALSE(Palette(actor).empty());
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "AnimationSampling: skeletonBones="), 2u) << "one bind of each clip";
}

// A retargeted clip played once that has ended fades into a looping clip: on each frame of the fade the character has
// the pose of a fade from a clip that holds the ended clip's end pose.
TEST_F(RetargetSourceTest, AnEndedOneShotClipFadesOutFromItsEndPose)
{
    const uint32 incoming = Clip();
    const auto ended = FadeFromEnded(RisingClip(), incoming);
    const auto held = FadeFromEnded(Clip(), incoming);
    for (int frame = 1; frame <= 3; ++frame)
    {
        System->Update(*World, .1f);
        ASSERT_TRUE(R::Playback::IsBlending(R::Playback::Snapshot(*World, ended)));
        EXPECT_FLOAT_EQ(R::Playback::Snapshot(*World, ended).PrevAnchorTime, 1.0f) << "frame " << frame;
        const std::vector<float>& endedPalette = Palette(ended);
        const std::vector<float>& heldPalette = Palette(held);
        ASSERT_FALSE(heldPalette.empty());
        ASSERT_EQ(endedPalette.size(), heldPalette.size());
        for (size_t i = 0; i < heldPalette.size(); ++i)
            EXPECT_NEAR(endedPalette[i], heldPalette[i], 1e-5f) << "frame " << frame << ", palette float " << i;
    }
}

// A warm frame of one retargeted character asks for no more memory when its clip names a model than when the clip
// names none: the frame reads the GUID that the clip holds.
TEST_F(RetargetSourceTest, WarmFrameReadsTheClipModelWithoutMemoryRequests)
{
    const auto actor = Actor(Clip(), Source);
    const auto warmFrame = [&]
    {
        for (int i = 0; i < 3; ++i)
            System->Update(*World, .1f);
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        System->Update(*World, .1f);
        return scope.Count();
    };
    const auto play = [&](uint32 clip)
    {
        World->GetComponentForWrite<C::AnimatorRef>(actor)->ClipIndex = clip;
        World->GetComponentForWrite<C::HumanoidRetargeterComponent>(actor)->SourceClipIndex = clip;
        World->GetComponentForWrite<C::HumanoidRetargeterComponent>(actor)->SourceSkeletonId = Source;
        return warmFrame();
    };
    const uint64 namesModel = warmFrame();
    ASSERT_EQ(State(actor).SourceSkeletonId, Source);
    // A clip that names no model keeps the source skeleton the character holds, as Actor() sets it up.
    const uint64 namesNone = play(Clip(false));
    ASSERT_EQ(State(actor).SourceSkeletonId, Source);
    // A clip that names its model by a path alone, or by a GUID nothing knows, is looked up once.
    const uint64 pathOnly = play(Clip(true, "memory.anim", GUID::Null()));
    ASSERT_EQ(State(actor).SourceSkeletonId, Source);
    const uint64 unknownId = play(Clip(true, "memory.anim", GUID::Generate()));
    ASSERT_EQ(State(actor).SourceSkeletonId, Source);
    std::printf("[frame-count] one character, warm frame: clip names its model %llu, names none %llu, "
                "path only %llu, unknown GUID %llu\n",
                static_cast<unsigned long long>(namesModel), static_cast<unsigned long long>(namesNone),
                static_cast<unsigned long long>(pathOnly), static_cast<unsigned long long>(unknownId));
    EXPECT_EQ(namesModel, namesNone);
    EXPECT_EQ(pathOnly, namesModel);
    EXPECT_EQ(unknownId, namesModel);
}

TEST_F(RetargetSourceTest, FirstColdActorCannotSeedTargetAsSourceForTheSharedMap)
{
    const auto changed = Actor(Clip(), Target, Clip());
    const auto idle = Actor(Clip(), Source);
    System->Update(*World, .1f);
    ASSERT_EQ(State(changed).SourceSkeletonId, Source);
    ASSERT_EQ(State(idle).SourceSkeletonId, Source);
    EXPECT_EQ(Palette(changed), Palette(idle));

    // Inspect the unchanged GPU upload consumer's actual header. No device or
    // shader is needed to inspect its CPU mirror before upload.
    A::RetargetNode node;
    node.Configure(nullptr, SourceRig.get(), TargetRig.get(), Map.get());
    auto& store = R::SkeletonStore::Instance();
    ASSERT_TRUE(node.Build(*store.Get(State(changed).SourceSkeletonId), *store.Get(Target)));
    R::RetargetGPUDataStore gpu;
    const auto header = gpu.EnsureRigPairUploaded({Map->GetGUID(), Source, 1, Target, 1}, node, *store.Get(Target), 3);
    ASSERT_NE(header, R::kRetargetInvalidIndex);
    R::GPURigPairHeader value{};
    const auto data = gpu.GetNewestRigPairForTest();
    ASSERT_GE(data.size(), sizeof(value) / sizeof(uint32));
    std::memcpy(&value, data.data(), sizeof(value));
    EXPECT_EQ(value.srcBoneCount, 2u);
    EXPECT_EQ(value.tgtBoneCount, 3u);
}

// Two targets under one map, with 60 and 3 skin joints: the second upload's header describes its own target, so its
// dispatch writes 3 palette rows and not 60.
TEST_F(RetargetSourceTest, EachTargetOfOneMapUploadsItsOwnRigPair)
{
    auto& store = R::SkeletonStore::Instance();
    const uint32 wide = Skeleton(60, Root / "Assets/wide.fbx");
    R::RetargetGPUDataStore gpu;
    const auto upload = [&](uint32 target, uint32 joints)
    {
        A::RetargetNode node;
        node.Configure(nullptr, SourceRig.get(), TargetRig.get(), Map.get());
        EXPECT_TRUE(node.Build(*store.Get(Source), *store.Get(target)));
        return gpu.EnsureRigPairUploaded({Map->GetGUID(), Source, store.GetSkeletonWriteStamp(Source), target,
                                          store.GetSkeletonWriteStamp(target)},
                                         node, *store.Get(target), joints);
    };
    ASSERT_NE(upload(wide, 60), R::kRetargetInvalidIndex);
    const uint32 header = upload(Target, 3);
    ASSERT_NE(header, R::kRetargetInvalidIndex);
    R::GPURigPairHeader value{};
    const auto data = gpu.GetNewestRigPairForTest();
    ASSERT_GE(data.size(), sizeof(value) / sizeof(uint32));
    std::memcpy(&value, data.data(), sizeof(value));
    EXPECT_EQ(value.skinJointCount, 3u);
    EXPECT_EQ(value.tgtBoneCount, 3u);
}

// A new write stamp of the source skeleton uploads the rig pair and the clip again, and so does a write of the clip's
// channels. The same stamps upload nothing.
TEST_F(RetargetSourceTest, ANewWriteStampUploadsTheRigPairAndTheClipAgain)
{
    auto& store = R::SkeletonStore::Instance();
    A::RetargetNode node;
    node.Configure(nullptr, SourceRig.get(), TargetRig.get(), Map.get());
    ASSERT_TRUE(node.Build(*store.Get(Source), *store.Get(Target)));
    R::RetargetGPUDataStore gpu;
    const auto rigPair = [&](uint64 sourceStamp)
    { return gpu.EnsureRigPairUploaded({Map->GetGUID(), Source, sourceStamp, Target, 1}, node, *store.Get(Target), 3); };
    const uint32 rigFirst = rigPair(1);
    ASSERT_NE(rigFirst, R::kRetargetInvalidIndex);
    EXPECT_EQ(rigPair(1), rigFirst) << "the same stamps upload nothing";
    EXPECT_NE(rigPair(2), rigFirst) << "a write of the source skeleton uploads the rig pair again";

    const auto clip = R::ClipStore::Instance().Get(Clip());
    const auto clipUpload = [&](uint64 sourceStamp)
    { return gpu.EnsureClipUploaded(clip->GetGUID(), *clip, Source, sourceStamp, *store.Get(Source)); };
    const uint32 clipFirst = clipUpload(1);
    ASSERT_NE(clipFirst, R::kRetargetInvalidIndex);
    EXPECT_EQ(clipUpload(1), clipFirst) << "the same stamps upload nothing";
    const uint32 clipSecond = clipUpload(2);
    EXPECT_NE(clipSecond, clipFirst) << "a write of the source skeleton uploads the clip again";
    clip->SetChannelsAndDurationForTest(clip->GetChannels(), clip->GetDuration());
    EXPECT_NE(clipUpload(2), clipSecond) << "a write of the clip's channels uploads the clip again";
}

// A source skeleton written again and again packs its rig pair again each time. Every frame start keeps the rig blocks
// under twice the pair's words plus the clear floor. Ten writes of this small rig stay under the floor, so the writes
// go on until the packs pass three floors.
TEST_F(RetargetSourceTest, ARigPairWrittenAgainAndAgainStaysUnderTheBound)
{
    constexpr size_t kFloor = GameEngine::Rendering::ImmutableBlockBuffer::kClearFloorBytes;
    auto& store = R::SkeletonStore::Instance();
    A::RetargetNode node;
    node.Configure(nullptr, SourceRig.get(), TargetRig.get(), Map.get());
    ASSERT_TRUE(node.Build(*store.Get(Source), *store.Get(Target)));
    R::RetargetGPUDataStore gpu;
    const auto rigPair = [&](uint64 sourceStamp)
    { return gpu.EnsureRigPairUploaded({Map->GetGUID(), Source, sourceStamp, Target, 1}, node, *store.Get(Target), 3); };
    ASSERT_NE(rigPair(1), R::kRetargetInvalidIndex);
    const size_t pairBytes = gpu.GetRigUsedBytes();
    size_t packedBytes = pairBytes;
    for (uint64 stamp = 2; packedBytes < 3 * kFloor; ++stamp)
    {
        ASSERT_NE(rigPair(stamp), R::kRetargetInvalidIndex);
        packedBytes += pairBytes;
        gpu.BeginFrame(static_cast<uint32_t>(stamp % 2));
        ASSERT_LE(gpu.GetRigUsedBytes(), 2 * pairBytes + kFloor) << "after " << stamp << " writes";
    }
}

// Maps that each pack a rig pair and then leave memory: every frame start keeps the rig blocks under twice one pair's
// words plus the clear floor. The maps go on until their packs pass three floors.
TEST_F(RetargetSourceTest, RigPairsWhoseMapsLeaveMemoryStayUnderTheBound)
{
    constexpr size_t kFloor = GameEngine::Rendering::ImmutableBlockBuffer::kClearFloorBytes;
    auto& store = R::SkeletonStore::Instance();
    A::RetargetNode node;
    node.Configure(nullptr, SourceRig.get(), TargetRig.get(), Map.get());
    ASSERT_TRUE(node.Build(*store.Get(Source), *store.Get(Target)));
    R::RetargetGPUDataStore gpu;
    size_t pairBytes = 0;
    for (uint32_t maps = 1; maps * pairBytes < 3 * kFloor; ++maps)
    {
        const GUID map = GUID::Generate();
        ASSERT_NE(gpu.EnsureRigPairUploaded({map, Source, 1, Target, 1}, node, *store.Get(Target), 3), R::kRetargetInvalidIndex);
        if (pairBytes == 0)
            pairBytes = gpu.GetRigUsedBytes();
        ASSERT_GT(pairBytes, 0u);
        gpu.ReleaseRigPair(map);
        gpu.BeginFrame(maps % 2);
        ASSERT_LE(gpu.GetRigUsedBytes(), 2 * pairBytes + kFloor) << "after " << maps << " maps";
    }
}

TEST_F(RetargetSourceTest, EmptyAndWrongSourceCachesCannotOverrideExplicitModel)
{
    const auto empty = Actor(Clip(), 0);
    const auto wrong = Actor(Clip(), Target);
    System->Update(*World, .1f);
    EXPECT_EQ(State(empty).SourceSkeletonId, Source);
    EXPECT_EQ(State(wrong).SourceSkeletonId, Source);
}

TEST_F(RetargetSourceTest, LoadingSourceSkipsPublicationAndRetriesWithoutAnotherClipChange)
{
    SourceModel->SetState(AssetState::Loading);
    const auto actor = Actor(Clip(), Source);
    const auto before = Palette(actor);
    System->Update(*World, .1f);
    EXPECT_EQ(Palette(actor), before);
    EXPECT_EQ(State(actor).SourceSkeletonId, 0u);
    SourceModel->SetState(AssetState::Loaded);
    System->Update(*World, .1f);
    EXPECT_EQ(State(actor).SourceSkeletonId, Source);
    EXPECT_FALSE(Palette(actor).empty());
}

TEST_F(RetargetSourceTest, LoadedModelWithoutSkeletonDoesNotUseTheTarget)
{
    SourceModel->SetSkeletonIdForTest(0);
    // Spine at another index than on the target: the clip needs the retarget, which needs the model's skeleton.
    const auto actor = Actor(ClipOf(SourcePath, 2, glm::quat(1, 0, 0, 0)), 0);
    const auto before = Palette(actor);
    System->Update(*World, .1f);
    EXPECT_EQ(Palette(actor), before);
    EXPECT_EQ(State(actor).SourceSkeletonId, 0u);
}

TEST_F(RetargetSourceTest, UnusableSourceModelIsReportedOncePerCharacter)
{
    SourceModel->SetSkeletonIdForTest(0);
    const auto actor = Actor(Clip(), 0);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("RetargetSourceTest sink is live");
        for (int update = 0; update < 3; ++update)
            System->Update(*World, .1f);
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "cannot read a source skeleton"), 1u);
    EXPECT_NE(TestLog::FirstLineContaining(lines, "cannot read a source skeleton")
                  .find(SourcePath.filename().string()),
              std::string::npos);
    EXPECT_EQ(State(actor).SourceSkeletonId, 0u);
}

TEST_F(RetargetSourceTest, UnusableSourceModelNamedByGuidAloneIsReportedByItsGuid)
{
    const GUID unknown = GUID::Generate();
    const auto clip = Clip();
    R::ClipStore::Instance().Get(clip)->SetSource(AssetReference(unknown, AssetType::Model, ""), 0);
    Actor(clip, 0);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("RetargetSourceTest sink is live");
        System->Update(*World, .1f);
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_NE(TestLog::FirstLineContaining(lines, "cannot read a source skeleton").find(unknown.ToString()),
              std::string::npos);
}

// A clip names its model by a path that has no model yet. The model appears with a content event: the next frame
// finds it.
TEST_F(RetargetSourceTest, ModelThatAppearsAfterAFailedLookupIsFoundOnTheNextFrame)
{
    const auto path = Root / "Assets/late.fbx";
    const auto clip = Clip(false);
    R::ClipStore::Instance().Get(clip)->SetSource(AssetReference(GUID::Null(), AssetType::Model, PathToUtf8(path)), 0);
    const auto actor = Actor(clip, 0);
    System->Update(*World, .1f);
    ASSERT_EQ(State(actor).SourceSkeletonId, 0u);
    std::ofstream(path) << "late in-memory animation model";
    const auto skeleton = Skeleton(2, path, kSourceSpineLength);
    auto model = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(path), path);
    model->SetSkeletonIdForTest(skeleton);
    model->SetMeshesForTest({});
    Assets->RegisterLoadedAsset(model->GetGUID(), model);
    Assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetCreated(model->GetGUID(), AssetType::Model, path));
    System->Update(*World, .1f);
    EXPECT_EQ(State(actor).SourceSkeletonId, skeleton);
}

TEST_F(RetargetSourceTest, LoadingSourceModelStaysQuietUntilItCannotResolve)
{
    SourceModel->SetState(AssetState::Loading);
    const auto actor = Actor(Clip(), 0);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("RetargetSourceTest sink is live");
        for (int update = 0; update < 3; ++update)
            System->Update(*World, .1f);
        Logger::Log::Flush();
        ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "cannot read a source skeleton"), 0u);

        SourceModel->SetSkeletonIdForTest(0);
        SourceModel->SetState(AssetState::Loaded);
        System->Update(*World, .1f);
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "cannot read a source skeleton"), 1u);
    EXPECT_EQ(State(actor).SourceSkeletonId, 0u);
}

TEST_F(RetargetSourceTest, LegacyEmbeddedModelPathResolvesWithoutSourceInfo)
{
    const auto actor = Actor(Clip(false, SourcePath), 0);
    System->Update(*World, .1f);
    EXPECT_EQ(State(actor).SourceSkeletonId, Source);
}

TEST_F(RetargetSourceTest, SourceLessProceduralClipPreservesExplicitSource)
{
    const auto actor = Actor(Clip(false), Source);
    System->Update(*World, .1f);
    EXPECT_EQ(State(actor).SourceSkeletonId, Source);
    EXPECT_FALSE(Palette(actor).empty());
}

TEST_F(RetargetSourceTest, SourceLessSameRigClipRetainsTargetFallback)
{
    const auto actor = Actor(Clip(false), 0);
    System->Update(*World, .1f);
    EXPECT_FALSE(Palette(actor).empty());
}

TEST_F(RetargetSourceTest, SharedPendingClipRetriesAllActorsAndKeepsOtherSourcesIndependent)
{
    const auto shared = Clip();
    const auto first = Actor(shared, Source);
    const auto second = Actor(shared, Target);
    const auto path = Root / "Assets/other.fbx";
    std::ofstream(path) << "independent in-memory animation model";
    const auto otherSkeleton = Skeleton(2, path, kSourceSpineLength);
    auto otherModel = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(path), path);
    otherModel->SetSkeletonIdForTest(otherSkeleton);
    otherModel->SetMeshesForTest({});
    Assets->RegisterLoadedAsset(otherModel->GetGUID(), otherModel);
    const auto otherClip = Clip();
    R::ClipStore::Instance().Get(otherClip)->SetSource(
        AssetReference(Assets->ResolveAssetGuid(path), AssetType::Model, PathToUtf8(path)), 0);
    const auto other = Actor(otherClip, 0);

    SourceModel->SetState(AssetState::Loading);
    const auto beforeFirst = Palette(first);
    const auto beforeSecond = Palette(second);
    System->Update(*World, .1f);
    EXPECT_EQ(State(first).SourceSkeletonId, 0u);
    EXPECT_EQ(State(second).SourceSkeletonId, 0u);
    EXPECT_EQ(Palette(first), beforeFirst);
    EXPECT_EQ(Palette(second), beforeSecond);
    EXPECT_EQ(State(other).SourceSkeletonId, otherSkeleton);

    SourceModel->SetState(AssetState::Loaded);
    System->Update(*World, .1f);
    EXPECT_EQ(State(first).SourceSkeletonId, Source);
    EXPECT_EQ(State(second).SourceSkeletonId, Source);
    EXPECT_EQ(State(other).SourceSkeletonId, otherSkeleton);

    // A model can replace its derived skeleton without changing the clip slot.
    const auto replacement = Skeleton(2, SourcePath, kSourceSpineLength);
    SourceModel->SetSkeletonIdForTest(replacement);
    System->Update(*World, .1f);
    EXPECT_EQ(State(first).SourceSkeletonId, replacement);
    EXPECT_EQ(State(second).SourceSkeletonId, replacement);
    EXPECT_EQ(State(other).SourceSkeletonId, otherSkeleton);
}

TEST_F(RetargetSourceTest, ReplacedClipAtTheSameIndexIsResolvedWithoutRetainedFrameOwnership)
{
    const auto index = Clip();
    auto old = R::ClipStore::Instance().Get(index);
    const std::weak_ptr<AnimationClip> weak = old;
    const auto actor = Actor(index, Source);
    System->Update(*World, .1f);
    ASSERT_EQ(State(actor).SourceSkeletonId, Source);

    const auto path = Root / "Assets/replaced.fbx";
    std::ofstream(path) << "replacement in-memory animation model";
    const auto replacementSkeleton = Skeleton(2, path, kSourceSpineLength);
    auto model = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(path), path);
    model->SetSkeletonIdForTest(replacementSkeleton);
    model->SetMeshesForTest({});
    Assets->RegisterLoadedAsset(model->GetGUID(), model);
    auto replacement = std::make_shared<AnimationClip>(old->GetGUID(), old->GetPath());
    replacement->SetChannelsAndDurationForTest(old->GetChannels(), old->GetDuration());
    replacement->SetSource(AssetReference(Assets->ResolveAssetGuid(path), AssetType::Model, PathToUtf8(path)), 0);
    ASSERT_EQ(R::ClipStore::Instance().RegisterRuntimeClip(replacement->GetGUID(), replacement), index);
    old.reset();
    EXPECT_TRUE(weak.expired());
    System->Update(*World, .1f);
    EXPECT_EQ(State(actor).SourceSkeletonId, replacementSkeleton);
}

TEST_F(RetargetSourceTest, PausedCharacterLetsAStillSceneSettle)
{
    // Every palette notification advances the world's caster version, which
    // re-arms the depth-derived passes; a paused character must stop doing so.
    R::RenderServices services;
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    const auto actor = Actor(Clip(), Source);
    const auto casterVersion = [&] { return services.ReadShadowCasterContentVersion(World->GetWorldId()); };
    System->Update(*World, .1f);
    ASSERT_FALSE(Palette(actor).empty());

    auto before = casterVersion();
    System->Update(*World, .1f);
    EXPECT_GT(casterVersion(), before) << "a playing character re-poses every frame";

    World->GetComponentForWrite<C::AnimatorRef>(actor)->Flags |= C::AnimatorRef::kFlag_Paused;
    System->Update(*World, .1f);
    before = casterVersion();
    for (int frame = 0; frame < 3; ++frame)
        System->Update(*World, .1f);
    EXPECT_EQ(casterVersion(), before) << "a paused character's palette inputs are unchanged";

    World->GetComponentForWrite<C::AnimatorRef>(actor)->Flags &= ~C::AnimatorRef::kFlag_Paused;
    System->Update(*World, .1f);
    EXPECT_GT(casterVersion(), before) << "resuming playback re-poses the character";
}

TEST_F(RetargetSourceTest, PausedCharacterReportsAReimportedClipAndAReloadedMap)
{
    // A re-import or a hot reload changes the pose with clip index, time and
    // map GUID unchanged; the record's clip identity and build generation are
    // what report it.
    R::RenderServices services;
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    const auto index = Clip();
    const auto actor = Actor(index, Source);
    World->GetComponentForWrite<C::AnimatorRef>(actor)->Flags |= C::AnimatorRef::kFlag_Paused;
    const auto casterVersion = [&] { return services.ReadShadowCasterContentVersion(World->GetWorldId()); };
    System->Update(*World, .1f);
    ASSERT_FALSE(Palette(actor).empty());
    auto before = casterVersion();
    System->Update(*World, .1f);
    ASSERT_EQ(casterVersion(), before) << "the paused character must have settled";

    // Hold the previous clip like any other owner might; the replacement is
    // built while the slot still holds it, as a re-import does.
    const auto old = R::ClipStore::Instance().Get(index);
    auto replacement = std::make_shared<AnimationClip>(old->GetGUID(), old->GetPath());
    replacement->SetChannelsAndDurationForTest(old->GetChannels(), old->GetDuration());
    replacement->SetSource(
        AssetReference(Assets->ResolveAssetGuid(SourcePath), AssetType::Model, PathToUtf8(SourcePath)), 0);
    ASSERT_EQ(R::ClipStore::Instance().RegisterRuntimeClip(replacement->GetGUID(), replacement), index);
    System->Update(*World, .1f);
    EXPECT_GT(casterVersion(), before) << "a re-imported clip re-poses the character";

    before = casterVersion();
    System->Update(*World, .1f);
    ASSERT_EQ(casterVersion(), before) << "the paused character must settle again";
    Assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(Map->GetGUID(), AssetType::RetargetMap, Map->GetPath()));
    System->Update(*World, .1f);
    EXPECT_GT(casterVersion(), before) << "a reloaded retarget map rebuilds the pose";
}

TEST_F(RetargetSourceTest, AMapThatLeavesMemoryIsResolvedAgainWhenItReturns)
{
    // A map that leaves the asset manager (an eviction, a transient release) and comes back is a
    // new object under the same GUID. A character bound to it must retarget through the new
    // object, as a character created afterwards does, never through the one that left.
    const auto clip = Clip();
    const auto bound = Actor(clip, Source);
    System->Update(*World, .1f);
    ASSERT_FALSE(Palette(bound).empty());
    const std::vector<float> throughDeparted = Palette(bound);

    // Held here so that a character still pointing at it reads its content, not freed memory.
    const auto departed = Map;
    Assets->UnregisterLoadedAsset(departed->GetGUID());

    // The returning map names the same animation model, so it serves the clip, and a target model whose rig tilts the
    // spine.
    const GUID tiltedModel = GUID::Generate();
    auto tilted = Rig("tilted.humanoidrig.json", tiltedModel);
    tilted->BoneMapMutable()[1].RetargetPoseRotation =
        Mathematics::Quaternion(glm::angleAxis(glm::radians(90.0f), glm::vec3(0, 0, 1)));
    Map = std::make_shared<TestAsset<A::RetargetMap>>(departed->GetGUID(), departed->GetPath());
    A::AutoCreateRetargetMap(*SourceRig, *tilted, *Map);
    Map->SetSourceModelRef(SourceModel->GetGUID());
    Map->SetTargetModelRef(tiltedModel);
    Map->SetState(AssetState::Loaded);
    Assets->RegisterLoadedAsset(Map->GetGUID(), Map);

    const auto fresh = Actor(clip, Source);
    System->Update(*World, .1f);
    ASSERT_NE(Palette(fresh), throughDeparted) << "the returning map must pose differently for this test to see it";
    EXPECT_EQ(Palette(bound), Palette(fresh)) << "the bound character still retargets through the map that left";
}

TEST_F(RetargetSourceTest, ASourceRigThatLeavesMemoryIsResolvedAgainWhenItReturns)
{
    // The same for the source rig the map names: the bound character must use the returning
    // object, not the one that left.
    const auto clip = Clip();
    const auto bound = Actor(clip, Source);
    System->Update(*World, .1f);
    ASSERT_FALSE(Palette(bound).empty());
    const std::vector<float> throughDeparted = Palette(bound);

    ReturnWithTiltedSpine(SourceRig);
    const auto fresh = Actor(clip, Source);
    System->Update(*World, .1f);
    ASSERT_NE(Palette(fresh), throughDeparted) << "the returning rig must pose differently for this test to see it";
    EXPECT_EQ(Palette(bound), Palette(fresh)) << "the bound character still retargets through the rig that left";
}

TEST_F(RetargetSourceTest, ATargetRigThatLeavesMemoryIsResolvedAgainWhenItReturns)
{
    // The same for the target rig the map names: the bound character must use the returning
    // object, not the one that left.
    const auto clip = Clip();
    const auto bound = Actor(clip, Source);
    System->Update(*World, .1f);
    ASSERT_FALSE(Palette(bound).empty());
    const std::vector<float> throughDeparted = Palette(bound);

    ReturnWithTiltedSpine(TargetRig);
    const auto fresh = Actor(clip, Source);
    System->Update(*World, .1f);
    ASSERT_NE(Palette(fresh), throughDeparted) << "the returning rig must pose differently for this test to see it";
    EXPECT_EQ(Palette(bound), Palette(fresh)) << "the bound character still retargets through the rig that left";
}

TEST_F(RetargetSourceTest, SourceLessSharedClipRetainsEachActorsOwnSource)
{
    const auto shared = Clip(false);
    const auto crossRig = Actor(shared, Source);
    const auto sameRig = Actor(shared, Target);
    System->Update(*World, .1f);
    EXPECT_EQ(State(crossRig).SourceSkeletonId, Source);
    EXPECT_EQ(State(sameRig).SourceSkeletonId, Target);
}

// Sets GE_RETARGET_CPU=1 for one scope and restores the unset state. The CPU toggle cache is
// reset on both edges, so the flag is read again by the system under test and by later tests.
class ForcedCpuRetargetScope
{
  public:
    ForcedCpuRetargetScope()
    {
#if defined(_WIN32)
        _putenv_s("GE_RETARGET_CPU", "1");
#else
        setenv("GE_RETARGET_CPU", "1", 1);
#endif
        R::ResetRetargetCPUToggle();
    }
    ~ForcedCpuRetargetScope()
    {
#if defined(_WIN32)
        _putenv_s("GE_RETARGET_CPU", "");
#else
        unsetenv("GE_RETARGET_CPU");
#endif
        R::ResetRetargetCPUToggle();
    }
};

// Releases the system before the render services it points at, then the device.
struct DeviceServicesScope
{
    std::unique_ptr<R::HumanoidRetargetSystem>& System;
    R::RenderServices& Services;
    GameEngine::Rendering::IDevice& Device;
    ~DeviceServicesScope()
    {
        System.reset();
        Services.Shutdown();
        Device.Shutdown();
    }
};

// Copies the palette writes that the frame's render graph records into the atlas, then waits.
void ExecutePaletteGrowthCopies(R::RenderServices& services, GameEngine::Rendering::IDevice& device)
{
    using GameEngine::Rendering::CommandList;
    using GameEngine::Rendering::IDevice;
    const auto copies = services.GetPerFrameWritePool().TakeFrameCopies(R::FrameWriteUsage::BonePalette);
    if (copies.empty())
        return;
    auto commands = device.CreateCommandList(IDevice::QueueType::Graphics);
    commands->Begin();
    for (const auto& copy : copies)
        commands->CopyBuffer(copy.Source, services.GetSkinPaletteAtlas().GetBuffer(), copy.Bytes, copy.Offset,
                             copy.Offset);
    commands->End();
    std::vector<CommandList*> lists{commands.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
}

TEST_F(RetargetSourceTest, ForcedCpuPathUploadsTheRetargetedPalette)
{
    // With GE_RETARGET_CPU=1 the GPU dispatch is off, so the CPU palette is the only producer:
    // it must reach the atlas slot that the character's offset names.
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    ForcedCpuRetargetScope forcedCpu;
    ASSERT_TRUE(R::IsRetargetCPUOnly());
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_FALSE(feature.IsGpuEnabled()) << "the feature and the system read one flag";

    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::SkinningUploadSystem upload(&services);
    const auto actor = Actor(Clip(), Source);

    auto& store = R::SkeletonStore::Instance();
    services.GetPerFrameWritePool().BeginFrame(0);
    services.GetSkinPaletteAtlas().BeginFrame(services.GetPerFrameWritePool(), store.GetLivePaletteBoneCount());
    store.RollPaletteOffsets();
    feature.BeginFrame(0);
    System->Update(*World, .1f);
    upload.Update(*World, .1f);
    ExecutePaletteGrowthCopies(services, *device);

    const auto& palette = Palette(actor);
    ASSERT_EQ(palette.size(), 3u * 16u);
    const float spineCosine = palette[16 + 5];
    ASSERT_LT(spineCosine, .99f) << "premise: the clip turns the spine, so the palette is not the bind pose";

    const uint32 runtimeId = World->GetComponent<C::SkeletonRef>(actor)->runtimeId;
    EXPECT_FALSE(feature.GetDataStore().IsRetargetGPUHandled(runtimeId))
        << "a forced-CPU character must not take a slot that only the GPU dispatch writes";
    const uint32 offset = store.GetRuntime(runtimeId)->AtlasPaletteOffsetBones;
    ASSERT_NE(offset, R::SkinPaletteAtlas::kIdentityPaletteOffsetBones);

    const auto& atlas = services.GetSkinPaletteAtlas();
    const auto* rows = static_cast<const float*>(device->MapBuffer(atlas.GetBuffer()));
    ASSERT_NE(rows, nullptr);
    for (uint32 bone = 0; bone < 3; ++bone)
    {
        float expected[R::BonePaletteLayout::kFloatsPerBone];
        R::BonePaletteLayout::PackMat4ToRows(palette.data() + bone * 16, expected);
        const float* stored = rows + (offset + bone) * R::BonePaletteLayout::kFloatsPerBone;
        for (uint32 k = 0; k < R::BonePaletteLayout::kFloatsPerBone; ++k)
            EXPECT_NEAR(stored[k], expected[k], 1e-4f) << "bone " << bone << " element " << k;
    }
    device->UnmapBuffer(atlas.GetBuffer());
}

// A socket under `actor` that names its Spine bone.
ECS::EntityHandle WatchSpine(ECS::World& world, ECS::EntityHandle actor)
{
    C::BoneSocket socket{};
    socket.SetBoneName("Spine");
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, C::Parent{actor});
    world.AddComponentImmediate(entity, socket);
    return entity;
}

const R::SkeletonRuntimeState& RuntimeOf(ECS::World& world, ECS::EntityHandle actor)
{
    return *R::SkeletonStore::Instance().GetRuntime(world.GetComponent<C::SkeletonRef>(actor)->runtimeId);
}

// The watched frame of Spine times its inverse bind is the palette row of Spine, in every bit.
void ExpectWatchedSpineIsThePaletteRow(ECS::World& world, ECS::EntityHandle actor, uint32 skeletonId)
{
    constexpr uint32 kSpine = 1;
    const R::SkeletonRuntimeState& runtime = RuntimeOf(world, actor);
    ASSERT_EQ(runtime.WatchedBones.size(), 1u);
    ASSERT_EQ(runtime.WatchedBones[0].Bone, kSpine);
    ASSERT_GE(runtime.CompactSkinMatrices.size(), (kSpine + 1u) * 16u);
    EXPECT_NE(runtime.WatchedFrame, 0u) << "no producer copied the watched bone";
    const auto* skeleton = R::SkeletonStore::Instance().Get(skeletonId);
    const glm::mat4 inverseBind = glm::make_mat4(&skeleton->InverseBind[kSpine * 16u]);
    const glm::mat4 row = runtime.WatchedBoneInMesh[0].GetGLM() * inverseBind;
    EXPECT_EQ(std::memcmp(glm::value_ptr(row), &runtime.CompactSkinMatrices[kSpine * 16u], sizeof(row)), 0)
        << "the watched frame is not the frame the palette draws";
}

// Two retargeted characters in different poses, in one update: each copy is its own drawn frame.
TEST_F(RetargetSourceTest, TheRetargetEvaluationCopiesEachCharactersDrawnFrame)
{
    const uint32 thirty = Clip();
    const auto base = R::ClipStore::Instance().Get(thirty);
    auto turned = std::make_shared<AnimationClip>(GUID::Generate(), "turned.anim");
    std::vector<AnimChannel> channels = base->GetChannels();
    channels[0].keys[0].rotation[0] = .5f; // sixty degrees, against thirty
    channels[0].keys[0].rotation[3] = .866025f;
    turned->SetChannelsAndDurationForTest(channels, base->GetDuration());
    turned->SetSource(AssetReference(Assets->ResolveAssetGuid(SourcePath), AssetType::Model, PathToUtf8(SourcePath)), 0);
    const uint32 sixty = R::ClipStore::Instance().RegisterRuntimeClip(turned->GetGUID(), turned);
    const auto first = Actor(thirty, Source);
    const auto second = Actor(sixty, Source);
    WatchSpine(*World, first);
    WatchSpine(*World, second);
    R::BoneSocketResolveSystem resolve(std::make_shared<R::BoneSocketResolutions>());
    resolve.Update(*World, .1f);
    System->Update(*World, .1f);

    ExpectWatchedSpineIsThePaletteRow(*World, first, Target);
    ExpectWatchedSpineIsThePaletteRow(*World, second, Target);
    EXPECT_NE(std::memcmp(&RuntimeOf(*World, first).WatchedBoneInMesh[0], &RuntimeOf(*World, second).WatchedBoneInMesh[0],
                          sizeof(Mathematics::Matrix4x4)),
              0)
        << "premise: the two characters stand in different poses";
}

// The retarget evaluation gives a Pose runtime the watched frame of a Skin runtime in the same pose, and writes no
// palette into it.
TEST_F(RetargetSourceTest, EachProducerCopiesAPoseRuntimeWithNoPalette)
{
    const uint32 clip = Clip();
    const auto skin = Actor(clip, Source);
    const auto pose = Actor(clip, Source, 0, R::SkeletonRuntimeKind::Pose);
    WatchSpine(*World, skin);
    WatchSpine(*World, pose);
    R::BoneSocketResolveSystem resolve(std::make_shared<R::BoneSocketResolutions>());
    resolve.Update(*World, .1f);
    System->Update(*World, .1f);

    const R::SkeletonRuntimeState& posed = RuntimeOf(*World, pose);
    EXPECT_TRUE(posed.CompactSkinMatrices.empty()) << "the retarget wrote a palette into a Pose runtime";
    EXPECT_NE(posed.WatchedFrame, 0u) << "no producer copied the watched bone of the Pose runtime";
    ASSERT_EQ(posed.WatchedBoneInMesh.size(), 1u);
    ASSERT_EQ(RuntimeOf(*World, skin).WatchedBoneInMesh.size(), 1u);
    EXPECT_EQ(std::memcmp(&posed.WatchedBoneInMesh[0], &RuntimeOf(*World, skin).WatchedBoneInMesh[0],
                          sizeof(Mathematics::Matrix4x4)),
              0)
        << "the Pose runtime's watched frame is not the frame of its Skin twin";
}

uint32 RuntimeIdOf(ECS::World& world, ECS::EntityHandle actor)
{
    return world.GetComponent<C::SkeletonRef>(actor)->runtimeId;
}

// With the GPU path on, a retargeted character that a socket watches is evaluated on the CPU; the one beside it is not.
TEST_F(RetargetSourceTest, AWatchedRetargetedCharacterIsNotGpuHandled)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());

    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    const auto watched = Actor(Clip(), Source);
    const auto plain = Actor(Clip(), Source);
    WatchSpine(*World, watched);
    R::BoneSocketResolveSystem resolve(std::make_shared<R::BoneSocketResolutions>());

    auto& store = R::SkeletonStore::Instance();
    services.GetPerFrameWritePool().BeginFrame(0);
    services.GetSkinPaletteAtlas().BeginFrame(services.GetPerFrameWritePool(), store.GetLivePaletteBoneCount());
    store.RollPaletteOffsets();
    feature.BeginFrame(0);
    resolve.Update(*World, .1f);
    System->Update(*World, .1f);

    ASSERT_TRUE(feature.GetDataStore().IsRetargetGPUHandled(RuntimeIdOf(*World, plain)))
        << "premise: the GPU path is taken";
    EXPECT_FALSE(feature.GetDataStore().IsRetargetGPUHandled(RuntimeIdOf(*World, watched)));
    EXPECT_NE(RuntimeOf(*World, watched).WatchedFrame, 0u) << "the CPU evaluation copied the watched bone";
}

// With compute skinning ready, a same-rig character that a socket watches samples on the CPU; the one beside it does not.
TEST_F(RetargetSourceTest, AWatchedSameRigCharacterIsNotGpuHandled)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    Testing::ScheduleOneSkinningFrame(services, *device);
    ASSERT_TRUE(services.IsComputeSkinningReady()) << "the skinning kernel must be staged beside the test";

    // A clip with no source model plays on the target's own rig. The GPU upload needs the joint closure that a model
    // loader computes.
    R::SkeletonStore::Instance().Get(Target)->ComputeTopologicalSort();
    const uint32 clip = Clip(false);
    const ECS::EntityHandle actors[] = {SameRigActor(clip), SameRigActor(clip)};
    WatchSpine(*World, actors[0]);
    R::BoneSocketResolveSystem resolve(std::make_shared<R::BoneSocketResolutions>());
    R::AnimationSystem animation(&services);

    auto& store = R::SkeletonStore::Instance();
    services.GetPerFrameWritePool().BeginFrame(0);
    services.GetSkinPaletteAtlas().BeginFrame(services.GetPerFrameWritePool(), store.GetLivePaletteBoneCount());
    store.RollPaletteOffsets();
    services.GetGPUAnimationDataStore().BeginFrame(0);
    resolve.Update(*World, .1f);
    animation.Update(*World, .1f);

    const auto& gpu = services.GetGPUAnimationDataStore();
    ASSERT_TRUE(gpu.IsGPUHandled(RuntimeIdOf(*World, actors[1]))) << "premise: the GPU path is taken";
    EXPECT_FALSE(gpu.IsGPUHandled(RuntimeIdOf(*World, actors[0])));
    EXPECT_NE(RuntimeOf(*World, actors[0]).WatchedFrame, 0u) << "the CPU sampler copied the watched bone";
}

// When other worlds of the frame filled the GPU animation instance ring to its most records, a same-rig character
// samples on the CPU and its palette is written there; one warning states the count and the most.
TEST_F(RetargetSourceTest, ACharacterPastTheMostGpuInstancesSamplesOnTheCpuWithOneWarning)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    Testing::ScheduleOneSkinningFrame(services, *device);
    ASSERT_TRUE(services.IsComputeSkinningReady()) << "the skinning kernel must be staged beside the test";

    R::SkeletonStore::Instance().Get(Target)->ComputeTopologicalSort();
    const uint32 clip = Clip(false);
    const ECS::EntityHandle actors[] = {SameRigActor(clip), SameRigActor(clip)};
    R::AnimationSystem animation(&services);

    auto& store = R::SkeletonStore::Instance();
    services.GetPerFrameWritePool().BeginFrame(0);
    services.GetSkinPaletteAtlas().BeginFrame(services.GetPerFrameWritePool(), store.GetLivePaletteBoneCount());
    store.RollPaletteOffsets();
    auto& gpu = services.GetGPUAnimationDataStore();
    gpu.BeginFrame(0);
    const uint32 most = gpu.GetMaxInstanceCount();
    ASSERT_GT(most, 0u);
    for (uint32 i = 0; i < most; ++i)
        gpu.AddInstance(R::GPUAnimInstance{});
    for (const ECS::EntityHandle actor : actors)
    {
        std::vector<float>* palette = store.WriteRuntimePalette(RuntimeIdOf(*World, actor));
        ASSERT_NE(palette, nullptr);
        palette->clear();
    }

    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        animation.Update(*World, .1f);
        Logger::Log::Flush();
    }

    EXPECT_EQ(gpu.GetInstanceCount(), most) << "the ring took a record past its most";
    for (const ECS::EntityHandle actor : actors)
    {
        EXPECT_FALSE(gpu.IsGPUHandled(RuntimeIdOf(*World, actor)));
        EXPECT_FALSE(RuntimeOf(*World, actor).CompactSkinMatrices.empty()) << "the CPU sampler wrote no palette";
    }
    const std::string asked = std::to_string(most + 2) + " animated bodies ask for GPU skinning";
    const std::string holds = "holds " + std::to_string(most) + " a frame";
    const auto isRingWarning = [&](const std::string& line)
    { return line.find(asked) != std::string::npos && line.find(holds) != std::string::npos; };
    EXPECT_EQ(std::count_if(warnings.begin(), warnings.end(), isRingWarning), 1);

    // Two bodies fit, even if one record poses both. The third still takes the CPU path.
    SameRigActor(clip);
    services.GetPerFrameWritePool().BeginFrame(1);
    services.GetSkinPaletteAtlas().BeginFrame(services.GetPerFrameWritePool(), store.GetLivePaletteBoneCount());
    store.RollPaletteOffsets();
    gpu.BeginFrame(1);
    ASSERT_GE(most, 2u);
    for (uint32 i = 0; i < most - 2u; ++i)
        gpu.AddInstance(R::GPUAnimInstance{});
    for (const auto actor : actors)
        Play(actor, clip, 0.0f);
    const uint64 sampled = animation.GetCPUPoseSampleCount();
    animation.Update(*World, 0.0f);
    EXPECT_EQ(gpu.GetInstanceCount(), most - 1u);
    EXPECT_EQ(animation.GetCPUPoseSampleCount() - sampled, 1u);
}

// The largest difference of two palettes is at most `tolerance`.
void ExpectPalettesNear(const std::vector<float>& actual, const std::vector<float>& expected, const char* what,
                        float tolerance = 1e-5f)
{
    ASSERT_EQ(actual.size(), expected.size()) << what;
    float largest = 0.0f;
    for (size_t i = 0; i < actual.size(); ++i)
    {
        const float error = std::fabs(actual[i] - expected[i]);
        ASSERT_TRUE(std::isfinite(error)) << what << " at element " << i;
        largest = std::max(largest, error);
    }
    EXPECT_LE(largest, tolerance) << what;
}

// The palette of a fade in the space of the target: the local transform of each bone in `from` and in `to`, blended at
// `alpha` (the rotation by the short arc), then composed down the hierarchy. The fixture's target has identity inverse
// binds and mesh root, so a palette row is the bone's world matrix, and its bones list each parent first.
std::vector<float> BlendInTargetSpace(const std::vector<float>& from, const std::vector<float>& to, float alpha,
                                      const A::SkeletonData& target)
{
    std::vector<glm::mat4> world(target.BoneCount);
    std::vector<float> blended(from.size());
    for (uint32 bone = 0; bone < target.BoneCount; ++bone)
    {
        const int32 parent = target.Parent[bone];
        const auto local = [&](const std::vector<float>& palette)
        {
            const glm::mat4 boneWorld = glm::make_mat4(&palette[bone * 16u]);
            return parent < 0 ? boneWorld : glm::inverse(glm::make_mat4(&palette[parent * 16u])) * boneWorld;
        };
        const glm::mat4 a = local(from);
        const glm::mat4 b = local(to);
        const glm::quat rotation = glm::slerp(glm::quat_cast(glm::mat3(a)), glm::quat_cast(glm::mat3(b)), alpha);
        const glm::vec3 translation = glm::mix(glm::vec3(a[3]), glm::vec3(b[3]), alpha);
        const glm::mat4 blendedLocal = glm::translate(glm::mat4(1.0f), translation) * glm::mat4_cast(rotation);
        world[bone] = parent < 0 ? blendedLocal : world[parent] * blendedLocal;
        std::memcpy(&blended[bone * 16u], glm::value_ptr(world[bone]), sizeof(glm::mat4));
    }
    return blended;
}

const glm::quat kClipTurn = glm::angleAxis(glm::radians(40.0f), glm::vec3(1, 0, 0));
const glm::quat kSecondSpineRest = glm::angleAxis(glm::radians(60.0f), glm::vec3(0, 0, 1));

// A character whose Animator changes at run time to a clip of another animation model retargets that clip through that
// model's skeleton and rig, as a character that starts on the clip does. Back on the first clip it poses as before. The
// change keeps the character's runtime.
TEST_F(RetargetSourceTest, AClipOfAnotherAnimationModelRetargetsThroughThatModelsRig)
{
    const SecondSource b = AddSecondSource();
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, Source);
    System->Update(*World, 0.0f);
    const std::vector<float> onA = Palette(actor);
    const uint32 runtime = RuntimeIdOf(*World, actor);

    Play(actor, clipB, 0.0f);
    const auto fresh = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    System->Update(*World, 0.0f);
    ASSERT_EQ(Palette(fresh).size(), onA.size());
    ASSERT_NE(Palette(fresh), onA) << "premise: the clip of B poses the target differently";
    EXPECT_EQ(State(actor).SourceSkeletonId, b.Skeleton);
    ExpectPalettesNear(Palette(actor), Palette(fresh), "the clip of B after the clip of A");
    EXPECT_EQ(RuntimeIdOf(*World, actor), runtime) << "a clip change keeps the character's runtime";

    Play(actor, clipA, 0.0f);
    System->Update(*World, 0.0f);
    ExpectPalettesNear(Palette(actor), onA, "the clip of A after the clip of B");
}

// A fade between clips of two animation models retargets each clip through its own model's rig and blends the two
// target poses, both ways.
TEST_F(RetargetSourceTest, AFadeBetweenClipsOfTwoAnimationModelsBlendsEachRetargetedClip)
{
    const SecondSource b = AddSecondSource();
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto alongA = Actor(clipA, Source);
    const auto alongB = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    const auto fading = Actor(clipA, Source);
    System->Update(*World, 0.0f);
    ASSERT_NE(Palette(alongA), Palette(alongB)) << "premise: the two clips pose the target differently";
    const auto& target = *R::SkeletonStore::Instance().Get(Target);
    constexpr float kAlpha = 0.4f;

    Play(fading, clipB, 0.0f, clipA, kAlpha);
    System->Update(*World, 0.0f);
    ExpectPalettesNear(Palette(fading), BlendInTargetSpace(Palette(alongA), Palette(alongB), kAlpha, target),
                       "the fade from the clip of A to the clip of B");

    Play(fading, clipA, 0.0f, clipB, kAlpha);
    System->Update(*World, 0.0f);
    ExpectPalettesNear(Palette(fading), BlendInTargetSpace(Palette(alongB), Palette(alongA), kAlpha, target),
                       "the fade back from the clip of B to the clip of A");
}

// The two palettes have the same size and the same bits.
void ExpectSameBits(const std::vector<float>& actual, const std::vector<float>& expected, const char* what)
{
    ASSERT_EQ(actual.size(), expected.size()) << what;
    EXPECT_EQ(std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(float)), 0) << what;
}

// A character that played a clip of another model keeps the retarget component. A clip of its own model then plays as
// on a character with no component: the bone that no rig maps (cloth) moves, with the same bits on the CPU. A clip of
// the other model after it, and the own clip again, give the same bits as before.
TEST_F(RetargetSourceTest, AnOwnClipPlaysDirectlyOnACharacterWithTheComponent)
{
    const OwnModel own = AddOwnModel();
    const uint32 clothClip = ClothClipOf(own.Path);
    const SecondSource b = AddSecondSource();
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    const auto plain = SameRigActor(clothClip);
    R::AnimationSystem animation(nullptr);
    animation.Update(*World, 0.0f);
    System->Update(*World, 0.0f);
    const std::vector<float> onB = Palette(actor);
    const std::vector<float> direct = Palette(plain);
    ASSERT_EQ(direct.size(), 3u * 16u);
    ASSERT_GT(glm::length(glm::vec3(glm::make_mat4(&direct[2u * 16u])[3])), 0.1f)
        << "premise: the clip moves the cloth";

    Play(actor, clothClip, 0.0f);
    System->Update(*World, 0.0f);
    ExpectSameBits(Palette(actor), direct, "the own clip after a clip of another model");

    Play(actor, clipB, 0.0f);
    System->Update(*World, 0.0f);
    ExpectSameBits(Palette(actor), onB, "the clip of the other model after the own clip");

    Play(actor, clothClip, 0.0f);
    System->Update(*World, 0.0f);
    ExpectSameBits(Palette(actor), direct, "the own clip again");
}

// A fade between a clip of another model and an own clip samples each side by its own rule and blends the two target
// poses: the cloth moves in and out with the own clip's weight, and neither end of the fade jumps.
TEST_F(RetargetSourceTest, AFadeBetweenAnOwnClipAndAClipOfAnotherModelMovesTheClothWithTheWeight)
{
    const OwnModel own = AddOwnModel();
    const uint32 clothClip = ClothClipOf(own.Path);
    const SecondSource b = AddSecondSource();
    const uint32 clipA = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto alongA = Actor(clipA, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    const auto fading = Actor(clipA, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    const auto plain = SameRigActor(clothClip);
    R::AnimationSystem animation(nullptr);
    animation.Update(*World, 0.0f);
    System->Update(*World, 0.0f);
    const std::vector<float> onA = Palette(alongA);
    const std::vector<float> direct = Palette(plain);
    ASSERT_NE(onA, direct) << "premise: the two clips pose the target differently";
    const auto& target = *R::SkeletonStore::Instance().Get(Target);
    constexpr float kAlpha = 0.4f;

    Play(fading, clothClip, 0.0f, clipA, 0.0f);
    System->Update(*World, 0.0f);
    ExpectPalettesNear(Palette(fading), onA, "the first frame of the fade into the own clip");

    Play(fading, clothClip, 0.0f, clipA, kAlpha);
    System->Update(*World, 0.0f);
    ExpectPalettesNear(Palette(fading), BlendInTargetSpace(onA, direct, kAlpha, target), "the fade into the own clip");

    Play(fading, clothClip, 0.0f);
    System->Update(*World, 0.0f);
    ExpectSameBits(Palette(fading), direct, "the own clip after the fade");

    Play(fading, clipA, 0.0f, clothClip, kAlpha);
    System->Update(*World, 0.0f);
    ExpectPalettesNear(Palette(fading), BlendInTargetSpace(direct, onA, kAlpha, target),
                       "the fade out of the own clip");
}

// A clip of another file of the character's model, in the same bone order under another skeleton id, plays as on a
// character with no component: the same bits, at a time between two keys. The plain route draws an unkeyed bone at
// RestLocalMatrix, which a palette from an evaluated pose does not read.
TEST_F(RetargetSourceTest, AClipOfASiblingFileWithTheSameBoneOrderPlaysAsWithNoComponent)
{
    constexpr float kHipsRestLift = 0.25f;
    constexpr float kTime = 0.25f;
    const fs::path sibling = AddSiblingModel(kHipsRestLift);
    const uint32 clothClip = ClothClipOf(sibling);
    {
        auto clip = R::ClipStore::Instance().Get(clothClip);
        std::vector<AnimChannel> channels = clip->GetChannels();
        AnimKeyframe atRest = channels[0].keys[0];
        atRest.time = 1.0f;
        atRest.rotation[0] = atRest.rotation[1] = atRest.rotation[2] = 0.0f;
        atRest.rotation[3] = 1.0f;
        channels[0].keys.push_back(atRest);
        clip->SetChannelsAndDurationForTest(channels, 1.0f);
    }
    const SecondSource b = AddSecondSource();
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    const auto plain = SameRigActor(clothClip);
    Play(plain, clothClip, kTime);
    R::AnimationSystem animation(nullptr);
    animation.Update(*World, 0.0f);
    System->Update(*World, 0.0f);
    const std::vector<float> direct = Palette(plain);
    ASSERT_EQ(direct.size(), 3u * 16u);
    ASSERT_GT(glm::length(glm::vec3(glm::make_mat4(&direct[2u * 16u])[3])), 0.1f)
        << "premise: the clip moves the cloth";
    ASSERT_NEAR(glm::make_mat4(&direct[0])[3][1], kHipsRestLift, 1e-6f) << "premise: Hips stands at RestLocalMatrix";

    Play(actor, clothClip, kTime);
    System->Update(*World, 0.0f);
    EXPECT_NE(State(actor).SourceSkeletonId, Target) << "premise: the clip resolves to the skeleton of its own file";
    ExpectSameBits(Palette(actor), direct, "the clip of the sibling file");
}

// A clip of another bone order still retargets on a character with the component: its Spine is at another index on
// the target. Played directly, the target's Spine would take the clip's key, which holds B's rest turn.
TEST_F(RetargetSourceTest, AClipOfAnotherBoneOrderStaysRetargeted)
{
    const SecondSource b = AddSecondSource();
    const glm::quat key = kSecondSpineRest * kClipTurn;
    const uint32 clipB = ClipOf(b.Path, 2, key);
    const auto actor = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    System->Update(*World, 0.0f);
    const std::vector<float>& palette = Palette(actor);
    ASSERT_EQ(palette.size(), 3u * 16u);
    const glm::mat4 drawnSpine = glm::make_mat4(&palette[16]);
    const glm::mat4 directSpine = glm::translate(glm::mat4(1.0f), glm::vec3(0, 1, 0)) * glm::mat4_cast(key);
    float turnDifference = 0.0f;
    for (int column = 0; column < 3; ++column)
        turnDifference += glm::length(drawnSpine[column] - directSpine[column]);
    EXPECT_GT(turnDifference, 1e-2f) << "the clip of B turns the target's Spine through the rig of B";
}

// A clip of another person on the character's bone layout retargets: that person's Spine rests elsewhere, so the cloth
// that no rig maps stays at rest. A reimport that gives that model the character's places plays the clip directly.
TEST_F(RetargetSourceTest, AClipOfOtherBonePlacesRetargetsUntilItsModelHasTheCharactersPlaces)
{
    const SecondSource twin = AddTwinSource(kSourceSpineLength);
    const uint32 clothClip = ClothClipOf(twin.Path);
    const auto actor = Actor(clothClip, twin.Skeleton, 0, R::SkeletonRuntimeKind::Skin, twin.Map->GetGUID());
    const auto clothPlace = [&] { return glm::length(glm::vec3(glm::make_mat4(&Palette(actor)[2u * 16u])[3])); };
    System->Update(*World, 0.0f);
    ASSERT_EQ(Palette(actor).size(), 3u * 16u);
    EXPECT_LT(clothPlace(), 1e-4f) << "the clip of another person retargets, and the cloth stays at rest";

    auto& store = R::SkeletonStore::Instance();
    store.Get(twin.Skeleton)->RestTranslation[4] = 1.0f;
    store.SkeletonWritten(twin.Skeleton);
    System->Update(*World, 0.0f);
    EXPECT_GT(clothPlace(), 0.1f) << "after a reimport with the character's places, the clip plays directly";
}

// Two places are the same within 1/1000 of the character's longest rest place, here Spine at 1.
TEST_F(RetargetSourceTest, BonePlacesAreTheSameWithinAThousandthOfTheLongestRestPlace)
{
    const SecondSource twin = AddTwinSource(1.01f);
    const uint32 clothClip = ClothClipOf(twin.Path);
    const auto actor = Actor(clothClip, twin.Skeleton, 0, R::SkeletonRuntimeKind::Skin, twin.Map->GetGUID());
    const auto clothPlace = [&] { return glm::length(glm::vec3(glm::make_mat4(&Palette(actor)[2u * 16u])[3])); };
    System->Update(*World, 0.0f);
    ASSERT_EQ(Palette(actor).size(), 3u * 16u);
    EXPECT_LT(clothPlace(), 1e-4f) << "a Spine 1/100 longer is another person: the clip retargets";

    auto& store = R::SkeletonStore::Instance();
    store.Get(twin.Skeleton)->RestTranslation[4] = 1.0005f;
    store.SkeletonWritten(twin.Skeleton);
    System->Update(*World, 0.0f);
    EXPECT_GT(clothPlace(), 0.1f) << "a Spine 1/2000 longer is the same body: the clip plays directly";
}

// The same lengths are not the same body: the twin's Spine rests mirrored, at -1 where the character's rests at 1.
TEST_F(RetargetSourceTest, ABodyWithTheSameBoneLengthsMirroredRetargets)
{
    const SecondSource twin = AddTwinSource(-1.0f);
    const auto actor = Actor(ClothClipOf(twin.Path), twin.Skeleton, 0, R::SkeletonRuntimeKind::Skin,
                             twin.Map->GetGUID());
    System->Update(*World, 0.0f);
    ASSERT_EQ(Palette(actor).size(), 3u * 16u);
    EXPECT_LT(glm::length(glm::vec3(glm::make_mat4(&Palette(actor)[2u * 16u])[3])), 1e-4f)
        << "the mirrored body retargets, and the cloth stays at rest";
}

// A file with no skin rests in the first key of its clip, as an FBX bake keys every node in place and in rotation.
// The character's Hips and the bones above them carry the travel, so a file whose Root and Hips rest elsewhere still
// plays directly. Root is no rig bone: it moves only on the direct route.
TEST_F(RetargetSourceTest, TheHipsAndTheBonesAboveThemAreNotCompared)
{
    const SecondSource sibling = AddTwinSource(1.0f);
    auto& store = R::SkeletonStore::Instance();
    for (const uint32 id : {Target, sibling.Skeleton})
    {
        auto& skeleton = *store.Get(id);
        skeleton.BoneNames = {"Root", "Hips", "Spine"};
        skeleton.Parent = {-1, 0, 1};
        skeleton.RestTranslation = {0, 0, 0, 0, 0, 0, 0, 1, 0};
        skeleton.BuildBoneNameLookup();
    }
    store.Get(sibling.Skeleton)->RestTranslation = {0, 0, 0.3f, 0, 0.5f, 0, 0, 1, 0};
    store.SkeletonWritten(Target);
    store.SkeletonWritten(sibling.Skeleton);
    const uint32 clipIndex = ClothClipOf(sibling.Path);
    auto clip = R::ClipStore::Instance().Get(clipIndex);
    const std::vector<AnimChannel> cloth = clip->GetChannels();
    const auto on = [](AnimChannel channel, uint32 bone, const char* name) {
        channel.boneIndex = bone;
        channel.targetName = name;
        channel.targetNameId = HashStringId(name);
        return channel;
    };
    clip->SetChannelsAndDurationForTest({on(cloth[1], 0, "Root"), on(cloth[2], 0, "Root"), on(cloth[1], 1, "Hips"),
                                         on(cloth[2], 1, "Hips"), on(cloth[0], 2, "Spine")},
                                        clip->GetDuration());
    const auto actor = Actor(clipIndex, sibling.Skeleton, 0, R::SkeletonRuntimeKind::Skin, sibling.Map->GetGUID());
    System->Update(*World, 0.0f);
    ASSERT_EQ(Palette(actor).size(), 3u * 16u);
    EXPECT_GT(glm::length(glm::vec3(glm::make_mat4(&Palette(actor)[0])[3])), 0.1f)
        << "Root and Hips, keyed in place, do not count: the clip plays directly and Root moves";
}

// Only the bones that the clip keys count: the twin's Spine rests longer, but the clip keys only the cloth.
TEST_F(RetargetSourceTest, ABoneThatTheClipDoesNotKeyIsNotCompared)
{
    const SecondSource twin = AddTwinSource(kSourceSpineLength);
    const uint32 clothClip = ClothClipOf(twin.Path);
    auto clip = R::ClipStore::Instance().Get(clothClip);
    clip->SetChannelsAndDurationForTest({clip->GetChannels()[1], clip->GetChannels()[2]}, clip->GetDuration());
    const auto actor = Actor(clothClip, twin.Skeleton, 0, R::SkeletonRuntimeKind::Skin, twin.Map->GetGUID());
    System->Update(*World, 0.0f);
    EXPECT_GT(glm::length(glm::vec3(glm::make_mat4(&Palette(actor)[2u * 16u])[3])), 0.1f) << "the cloth moves";
}

// The hips of the character's rig are looked up once, not in each frame: a rig whose Hips row asks for a second bone of
// that name, as after a reimport with fewer bones, says so once while a clip plays directly.
TEST_F(RetargetSourceTest, ARigThatFindsNoHipsSaysSoOnceWhileAClipPlaysDirectly)
{
    const SecondSource sibling = AddTwinSource(1.0f);
    TargetRig->BoneMapMutable()[0].SourceBoneOccurrence = 1;
    const auto actor = Actor(ClothClipOf(sibling.Path), sibling.Skeleton, 0, R::SkeletonRuntimeKind::Skin,
                             sibling.Map->GetGUID());
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    for (int frame = 0; frame < 3; ++frame)
        System->Update(*World, 0.0f);
    Logger::Log::Flush();
    ASSERT_EQ(Palette(actor).size(), 3u * 16u);
    EXPECT_GT(glm::length(glm::vec3(glm::make_mat4(&Palette(actor)[2u * 16u])[3])), 0.1f) << "the clip plays directly";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the row maps no bone"), 1u);
}

// A clip whose model has no skeleton gives no places to compare. Its channels all find their own bones on the
// character, so it plays directly, as on a character with no component, and does not hold the last pose.
TEST_F(RetargetSourceTest, AClipThatFitsPlaysDirectlyWhenItsModelHasNoSkeleton)
{
    SourceModel->SetSkeletonIdForTest(0);
    const uint32 clip = Clip();
    const auto actor = Actor(clip, 0);
    const auto plain = SameRigActor(clip);
    R::AnimationSystem animation(nullptr);
    animation.Update(*World, 0.0f);
    System->Update(*World, 0.0f);
    EXPECT_EQ(State(actor).SourceSkeletonId, 0u);
    ExpectSameBits(Palette(actor), Palette(plain), "the clip whose model has no skeleton");
}

// A missing model gives no places to compare: the clip can come from a body that rests the same bones elsewhere. A clip
// whose channels all find their own bones on the character holds the last pose until its model resolves.
TEST_F(RetargetSourceTest, AClipThatFitsHoldsTheLastPoseWhenItsModelIsMissing)
{
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 missing = Clip();
    R::ClipStore::Instance().Get(missing)->SetSource(AssetReference(GUID::Generate(), AssetType::Model, ""), 0);
    const auto actor = Actor(clipA, Source);
    System->Update(*World, 0.0f);
    const std::vector<float> lastPose = Palette(actor);
    ASSERT_FALSE(lastPose.empty()) << "premise: the first clip poses the character";

    Play(actor, missing, 0.0f);
    System->Update(*World, 0.0f);
    EXPECT_EQ(Palette(actor), lastPose) << "a clip whose model is missing draws the last pose";
}

// A fitting clip that names a file of the project that is not a model gets no source: the character holds its last
// pose, as for a missing model, and one warning names the file.
TEST_F(RetargetSourceTest, AClipThatFitsAndNamesAFileThatIsNoModelHoldsTheLastPoseAndSaysSoOnce)
{
    const fs::path file = Root / "Assets/notes.retargetmap.json";
    std::ofstream(file) << "not a model";
    const GUID guid = Assets->ResolveAssetGuid(file);
    auto notModel = std::make_shared<TestAsset<A::RetargetMap>>(guid, file);
    notModel->SetState(AssetState::Loaded);
    Assets->RegisterLoadedAsset(guid, notModel);
    const auto lines = HoldLastPoseOnClipOf(guid, PathToUtf8(file));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "cannot give a source skeleton"), 1u);
    EXPECT_NE(TestLog::FirstLineContaining(lines, "cannot give a source skeleton").find("is not a model"),
              std::string::npos);
}

// A fitting clip of a model that the project knows and that cannot load holds the last pose, as for a missing model,
// and one warning names the file and the reason. When the file loads and then fails again, it warns again.
TEST_F(RetargetSourceTest, AClipThatFitsHoldsTheLastPoseAndSaysSoOnceWhenItsModelCannotLoad)
{
    const fs::path file = Root / "Assets/broken.fbx";
    std::ofstream(file) << "damaged model";
    const GUID guid = Assets->ResolveAssetGuid(file);
    AssetMetadata record;
    ASSERT_TRUE(Assets->GetRegistry().TryGetAssetMetadata(guid, record));
    Assets->SuppressLoadRetries(guid, record, "the file is damaged");
    ASSERT_EQ(Assets->GetAssetOrRequestLoad(guid).State, AssetRequestState::CannotLoad) << "premise";
    const auto lines = HoldLastPoseOnClipOf(guid, PathToUtf8(file));
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "cannot give a source skeleton"), 1u);
    const std::string warning = TestLog::FirstLineContaining(lines, "cannot give a source skeleton");
    EXPECT_NE(warning.find("broken.fbx"), std::string::npos);
    EXPECT_NE(warning.find("the file is damaged"), std::string::npos);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "cannot read a source skeleton"), 0u) << "a second warning";

    // The file loads after an edit, then fails again: the second failure warns again.
    auto model = std::make_shared<TestAsset<ModelAsset>>(guid, file);
    model->SetSkeletonIdForTest(Source);
    model->SetMeshesForTest({});
    Assets->ClearLoadSuppressed(guid);
    Assets->RegisterLoadedAsset(guid, model);
    System->Update(*World, 0.0f);
    Assets->UnregisterLoadedAsset(guid);
    Assets->SuppressLoadRetries(guid, record, "the file is damaged");
    std::vector<std::string> again;
    {
        TestLog::ScopedEngineLogCapture capture(&again, Logger::LogLevel::Warning);
        Logger::Log::Warning("RetargetSourceTest sink is live");
        System->Update(*World, 0.0f);
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(again, "sink is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(again, "cannot give a source skeleton"), 1u);
}

// More bones than the GPU kernel holds, on either skeleton: the rig pair is refused, once and with one line, so its
// characters are evaluated on the CPU. A pair at the limit packs.
TEST_F(RetargetSourceTest, ARigPairWithMoreBonesThanTheKernelHoldsIsRefusedWithOneLine)
{
    auto& store = R::SkeletonStore::Instance();
    R::RetargetGPUDataStore gpu;
    const auto upload = [&](uint32 source, uint32 target) {
        A::RetargetNode node;
        node.Configure(nullptr, SourceRig.get(), TargetRig.get(), Map.get());
        EXPECT_TRUE(node.Build(*store.Get(source), *store.Get(target)));
        return gpu.EnsureRigPairUploaded({Map->GetGUID(), source, 1, target, 1}, node, *store.Get(target),
                                         store.Get(target)->BoneCount);
    };
    const uint32 most = Skeleton(R::kRetargetMaxBones, Root / "Assets/most.fbx");
    const uint32 over = Skeleton(R::kRetargetMaxBones + 1, Root / "Assets/over.fbx");
    const uint32 overSource = Skeleton(R::kRetargetMaxBones + 1, Root / "Assets/over_source.fbx");
    ASSERT_NE(upload(Source, most), R::kRetargetInvalidIndex);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("RetargetSourceTest sink is live");
        for (int frame = 0; frame < 2; ++frame)
        {
            EXPECT_EQ(upload(Source, over), R::kRetargetInvalidIndex) << "a target over the limit";
            EXPECT_EQ(upload(overSource, Target), R::kRetargetInvalidIndex) << "a source over the limit";
        }
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "more than the 256"), 2u) << "one line a pair";
}

// A clip that names no model says nothing about its body, so it is compared with the source that the character holds.
// The held twin rests Spine longer: the clip retargets from it, and the cloth stays at rest.
TEST_F(RetargetSourceTest, AClipThatNamesNoModelRetargetsFromAHeldSourceThatRestsElsewhere)
{
    const SecondSource twin = AddTwinSource(kSourceSpineLength);
    const auto actor = Actor(ClothClipOf({}), twin.Skeleton, 0, R::SkeletonRuntimeKind::Skin, twin.Map->GetGUID());
    System->Update(*World, 0.0f);
    EXPECT_EQ(State(actor).SourceSkeletonId, twin.Skeleton) << "the character holds the twin";
    ASSERT_EQ(Palette(actor).size(), 3u * 16u);
    EXPECT_LT(glm::length(glm::vec3(glm::make_mat4(&Palette(actor)[2u * 16u])[3])), 1e-4f)
        << "the clip that names no model retargets from the twin";
}

// A clip that names no model on a character that holds no source plays on the character's own skeleton, as on a
// character with no component.
TEST_F(RetargetSourceTest, AClipThatNamesNoModelPlaysDirectlyWhenTheCharacterHoldsNoSource)
{
    const uint32 noModel = ClothClipOf({});
    const auto actor = Actor(noModel, 0);
    const auto plain = SameRigActor(noModel);
    R::AnimationSystem animation(nullptr);
    animation.Update(*World, 0.0f);
    System->Update(*World, 0.0f);
    ExpectSameBits(Palette(actor), Palette(plain), "the clip that names no model");
}

// A socket on a character that changes to a clip of another animation model follows the pose that clip gives.
TEST_F(RetargetSourceTest, ASocketFollowsAClipOfAnotherAnimationModel)
{
    const SecondSource b = AddSecondSource();
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, Source);
    WatchSpine(*World, actor);
    R::BoneSocketResolveSystem resolve(std::make_shared<R::BoneSocketResolutions>());
    resolve.Update(*World, 0.0f);
    System->Update(*World, 0.0f);

    Play(actor, clipB, 0.0f);
    const auto fresh = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    resolve.Update(*World, 0.0f);
    System->Update(*World, 0.0f);
    ExpectWatchedSpineIsThePaletteRow(*World, actor, Target);
    ExpectPalettesNear(Palette(actor), Palette(fresh), "the watched character on the clip of B");
}

// After warm-up, a character that fades between clips of two animation models again and again (a dodge every second)
// asks for no more memory over those frames than a character that plays one clip: each fade reuses the two sources'
// evaluators and poses.
TEST_F(RetargetSourceTest, RepeatedFadesAcrossAnimationModelsAskForNoMemoryAfterWarmUp)
{
    const SecondSource b = AddSecondSource();
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, Source);
    constexpr int kFramesPerFade = 10; // 0.1 s frames: a 0.3 s fade, then the clip alone
    const auto fade = [&](uint32 to, uint32 from)
    {
        Play(actor, to, 0.0f, from, 0.0f);
        World->GetComponentForWrite<C::AnimatorRef>(actor)->BlendDuration = 0.3f;
        for (int frame = 0; frame < kFramesPerFade; ++frame)
            System->Update(*World, .1f);
    };
    const auto countRequests = [&](auto&& frames)
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        frames();
        return scope.Count();
    };
    for (int round = 0; round < 2; ++round)
    {
        fade(clipB, clipA);
        fade(clipA, clipB);
    }
    const uint64 oneClip = countRequests(
        [&]
        {
            for (int frame = 0; frame < 4 * kFramesPerFade; ++frame)
                System->Update(*World, .1f);
        });
    const uint64 fading = countRequests(
        [&]
        {
            for (int round = 0; round < 2; ++round)
            {
                fade(clipB, clipA);
                fade(clipA, clipB);
            }
        });
    std::printf("[frame-count] one character, %d warm frames: one clip %llu, four fades between models %llu\n",
                4 * kFramesPerFade, static_cast<unsigned long long>(oneClip),
                static_cast<unsigned long long>(fading));
    EXPECT_EQ(fading, oneClip);
}

// One frame of a device: the retarget evaluation, the CPU palette uploads and the frame's skinning and retarget
// graph, executed and waited for. The atlas then holds every character's drawn palette.
struct DeviceFrame
{
    R::RenderServices& Services;
    GameEngine::Rendering::IDevice& Device;
    R::HumanoidRetargetSystem& Retarget;
    R::BoneSocketResolveSystem& Sockets;
    ECS::World& World;
    uint32 Index = 0;

    void Run()
    {
        Simulate();
        Draw();
    }

    void BeginPalettes()
    {
        auto& store = R::SkeletonStore::Instance();
        Services.GetPerFrameWritePool().BeginFrame(Index);
        Services.GetSkinPaletteAtlas().BeginFrame(Services.GetPerFrameWritePool(), store.GetLivePaletteBoneCount());
        store.RollPaletteOffsets();
    }

    void Animate(R::AnimationSystem& animation)
    {
        BeginPalettes();
        Services.GetGPUAnimationDataStore().BeginFrame(Index);
        Sockets.Update(World, 0.0f);
        animation.Update(World, 0.0f);
    }

    void Simulate()
    {
        BeginPalettes();
        Services.GetRetargetRenderFeature().BeginFrame(Index);
        Sockets.Update(World, 0.0f);
        Retarget.Update(World, 0.0f);
        R::SkinningUploadSystem upload(&Services);
        upload.Update(World, 0.0f);
    }

    // The frame's skinning and retarget graph, executed and waited for.
    void Draw(Rendering::ViewId view = 0)
    {
        namespace RG = GameEngine::Rendering::RenderGraph;
        RG::RGResourcePool persistent(&Device);
        RG::RGTransientPool transient(&Device);
        RG::RGUploadRing ring(&Device, 2, 262144);
        RG::RGFrame frame(&Device, &persistent, &transient, &ring);
        Testing::ScopedPipelineFrame registration(Services.Spine(), frame);
        frame.BeginFrame(Index);
        if (view)
            Services.Spine().BuildFrameGraph(frame, {});
        else
            Services.ScheduleGpuSkinningAndRetarget(frame);
        frame.MarkOutput(frame.ImportExternalBuffer("SkinPaletteAtlas", Services.GetSkinPaletteAtlas().GetBuffer()));
        frame.Execute();
        Device.WaitForIdle();
        if (view)
        {
            const std::string cull = "GPUCulling.View" + std::to_string(view);
            EXPECT_TRUE(Testing::RGQuery::ScheduledIndex(frame.Graph(), Testing::RGQuery::Subtree{cull}).has_value());
        }
        ++Index;
    }

    // The palette that the atlas holds for `actor` this frame, a mat4 for each joint.
    std::vector<float> Drawn(ECS::EntityHandle actor, uint32 joints)
    {
        const auto& atlas = Services.GetSkinPaletteAtlas();
        const uint32 offset = RuntimeOf(World, actor).AtlasPaletteOffsetBones;
        const auto* rows = static_cast<const float*>(Device.MapBuffer(atlas.GetBuffer()));
        std::vector<float> palette(joints * 16u);
        if (rows)
            for (uint32 joint = 0; joint < joints; ++joint)
                R::BonePaletteLayout::UnpackRowsToMat4(rows + (offset + joint) * R::BonePaletteLayout::kFloatsPerBone,
                                                       palette.data() + joint * 16u);
        Device.UnmapBuffer(atlas.GetBuffer());
        return palette;
    }
};

TEST_F(RetargetSourceTest, EqualGpuPosesJoinAndSplitWithoutSharingPreviousPoses)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    Testing::ScheduleOneSkinningFrame(services, *device);
    ASSERT_TRUE(services.IsComputeSkinningReady());

    auto& store = R::SkeletonStore::Instance();
    store.Get(Target)->ComputeTopologicalSort();
    const uint32 clip = RisingClip(false);
    auto first = SameRigActor(clip);
    auto second = SameRigActor(clip);
    if (RuntimeIdOf(*World, first) > RuntimeIdOf(*World, second))
        std::swap(first, second);
    const auto watched = SameRigActor(clip);
    WatchSpine(*World, watched);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    R::AnimationSystem animation(&services);
    DeviceFrame frame{services, *device, *System, sockets, *World};
    const auto& gpu = services.GetGPUAnimationDataStore();
    const auto& a = RuntimeOf(*World, first);
    const auto& b = RuntimeOf(*World, second);
    Play(first, clip, .25f);
    Play(second, clip, .75f);
    Play(watched, clip, .25f);
    frame.Animate(animation);
    ASSERT_EQ(gpu.GetInstanceCount(), 2u);
    const uint32 startA = a.AtlasPaletteOffsetBones;
    const uint32 startB = b.AtlasPaletteOffsetBones;
    ASSERT_NE(startA, startB);
    frame.Draw();
    const uint32 joints = store.Get(Target)->SkinJointCount;
    const auto otherPose = frame.Drawn(second, joints);
    ASSERT_NE(otherPose, frame.Drawn(first, joints));

    Play(second, clip, .25f);
    frame.Animate(animation);
    EXPECT_EQ(gpu.GetInstanceCount(), 1u);
    EXPECT_TRUE(gpu.IsGPUHandled(RuntimeIdOf(*World, first)));
    EXPECT_TRUE(gpu.IsGPUHandled(RuntimeIdOf(*World, second)));
    EXPECT_FALSE(gpu.IsGPUHandled(RuntimeIdOf(*World, watched)));
    EXPECT_EQ(a.AtlasPaletteOffsetBones, startA);
    EXPECT_EQ(b.AtlasPaletteOffsetBones, startA);
    EXPECT_TRUE(a.PrevAtlasPaletteValid && b.PrevAtlasPaletteValid);
    EXPECT_EQ(a.PrevAtlasPaletteOffsetBones, startA);
    EXPECT_EQ(b.PrevAtlasPaletteOffsetBones, startB);
    frame.Draw();
    ExpectPalettesNear(frame.Drawn(second, joints), Palette(watched), "joined", 1e-4f);

    Play(second, clip, .75f);
    frame.Animate(animation);
    EXPECT_EQ(gpu.GetInstanceCount(), 2u);
    EXPECT_EQ(a.AtlasPaletteOffsetBones, startA);
    EXPECT_EQ(b.AtlasPaletteOffsetBones, startB);
    EXPECT_TRUE(a.PrevAtlasPaletteValid && b.PrevAtlasPaletteValid);
    EXPECT_EQ(a.PrevAtlasPaletteOffsetBones, startA);
    EXPECT_EQ(b.PrevAtlasPaletteOffsetBones, startA);
    frame.Draw();
    ExpectPalettesNear(frame.Drawn(second, joints), otherPose, "split", 1e-4f);

    // A second world poses the owner again before the graph runs. Its partner still needs the first pose.
    Play(second, clip, .25f);
    frame.Animate(animation);
    ASSERT_EQ(gpu.GetInstanceCount(), 1u);
    ECS::World other(nullptr);
    const auto ref = *World->GetComponent<C::SkeletonRef>(first);
    ASSERT_TRUE(store.RetainRuntime(ref.runtimeId));
    Runtimes.push_back(ref.runtimeId);
    auto clock = R::Playback::Snapshot(*World, first);
    clock.AnchorTime = .75f;
    other.Create(ref, clock);
    animation.Update(other, 0.0f);
    EXPECT_EQ(gpu.GetInstanceCount(), 2u);
    const uint32 replacement = a.AtlasPaletteOffsetBones;
    ASSERT_NE(replacement, b.AtlasPaletteOffsetBones);
    EXPECT_EQ(replacement, startB);
    frame.Draw();
    ExpectPalettesNear(frame.Drawn(first, joints), otherPose, "second world", 1e-4f);
    ExpectPalettesNear(frame.Drawn(second, joints), Palette(watched), "first world", 1e-4f);

    // Both runtimes split in the second world. The last reader can write the original range.
    const auto partner = *World->GetComponent<C::SkeletonRef>(second);
    ASSERT_TRUE(store.RetainRuntime(partner.runtimeId));
    Runtimes.push_back(partner.runtimeId);
    clock.AnchorTime = .5f;
    other.Create(partner, clock);
    Play(watched, clip, .5f);
    frame.Animate(animation);
    EXPECT_EQ(a.PrevAtlasPaletteOffsetBones, replacement);
    EXPECT_EQ(b.PrevAtlasPaletteOffsetBones, startA);
    EXPECT_EQ(a.AtlasPaletteOffsetBones, startA);
    EXPECT_EQ(b.AtlasPaletteOffsetBones, startA);
    animation.Update(other, 0.0f);
    EXPECT_EQ(gpu.GetSubmittedBodyCount(), 4u);
    EXPECT_EQ(gpu.GetInstanceCount(), 2u);
    ASSERT_NE(a.AtlasPaletteOffsetBones, b.AtlasPaletteOffsetBones);
    EXPECT_EQ(a.AtlasPaletteOffsetBones, startB);
    EXPECT_EQ(b.AtlasPaletteOffsetBones, startA);
    frame.Draw();
    ExpectPalettesNear(frame.Drawn(first, joints), otherPose, "first writer", 1e-4f);
    ExpectPalettesNear(frame.Drawn(second, joints), Palette(watched), "last reader", 1e-4f);
}

TEST_F(RetargetSourceTest, ARepeatedGpuCrowdKeepsRigsClipsAndAllTimeBitsDistinctWithoutAllocating)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    Testing::ScheduleOneSkinningFrame(services, *device);
    ASSERT_TRUE(services.IsComputeSkinningReady());

    auto& store = R::SkeletonStore::Instance();
    store.Get(Target)->ComputeTopologicalSort();
    store.Get(Source)->ComputeTopologicalSort();
    const uint32 clip = RisingClip(false);
    const uint32 otherClip = Clip(false);
    constexpr uint32 kPairs = 300;
    std::vector<ECS::EntityHandle> crowd;
    for (uint32 i = 0; i < kPairs * 2; ++i)
        crowd.push_back(SameRigActor(clip));
    std::ranges::sort(crowd, {}, [this](ECS::EntityHandle actor) { return RuntimeIdOf(*World, actor); });
    float time = .25f;
    for (uint32 pair = 0; pair < kPairs; ++pair)
    {
        const float sample = pair < 2 ? (pair == 0 ? 0.0f : -0.0f) : time;
        for (const auto actor : {crowd[2 * pair], crowd[2 * pair + 1]})
        {
            auto state = R::Playback::Snapshot(*World, actor);
            state.Flags = C::AnimatorRef::kFlag_Paused;
            state.AnchorTime = sample;
            R::Playback::Reanchor(*World, actor, state);
        }
        time = std::nextafter(time, 1.0f);
    }
    const auto differentClip = SameRigActor(otherClip);
    const auto differentRig = SameRigActor(clip, Source);

    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    R::AnimationSystem animation(&services);
    DeviceFrame frame{services, *device, *System, sockets, *World};
    auto& gpu = services.GetGPUAnimationDataStore();
    for (; frame.Index < device->GetFramesInFlight(); ++frame.Index)
    {
        frame.Animate(animation);
        ASSERT_EQ(gpu.FlushInstances(), kPairs + 2);
    }
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    frame.Animate(animation);
    const auto written = gpu.FlushInstances();
    EXPECT_EQ(scope.Count(), 0u);
    EXPECT_EQ(animation.GetCPUPoseSampleCount(), 0u);
    ASSERT_EQ(written, kPairs + 2);
    const auto zero = RuntimeOf(*World, crowd[0]).AtlasPaletteOffsetBones;
    EXPECT_NE(zero, RuntimeOf(*World, crowd[2]).AtlasPaletteOffsetBones);
    EXPECT_NE(zero, RuntimeOf(*World, differentClip).AtlasPaletteOffsetBones);
    EXPECT_NE(zero, RuntimeOf(*World, differentRig).AtlasPaletteOffsetBones);
    for (uint32 i = 0; i < kPairs; ++i)
        EXPECT_EQ(RuntimeOf(*World, crowd[2 * i]).AtlasPaletteOffsetBones,
                  RuntimeOf(*World, crowd[2 * i + 1]).AtlasPaletteOffsetBones);

    // All pairs split together. The number of bodies stays the same.
    for (uint32 pair = 0; pair < kPairs; ++pair)
    {
        time = std::nextafter(time, 1.0f);
        Play(crowd[2 * pair + 1], clip, time);
    }
    ++frame.Index;
    Memory::AllocationCountScope split(Memory::CountWindow::ThisThread);
    frame.Animate(animation);
    const auto splitCount = gpu.FlushInstances();
    EXPECT_EQ(split.Count(), 0u);
    EXPECT_EQ(splitCount, crowd.size() + 2);
}

// A camera turn can expose an existing character before this frame's culls. Its GPU palette must
// match a twin sampled on the CPU for a socket after a frame outside the frustum.
TEST_F(RetargetSourceTest, TheFirstPoseAfterAHiddenFrameMatchesTheCurrentClip)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    // The fixture's empty project has no culling packages. EngineCore restores the resolver in TearDown.
    Rendering::Utils::SetShaderPathResolver(&Testing::EngineTestShaderPathResolver);
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    Testing::ScheduleOneSkinningFrame(services, *device);
    ASSERT_TRUE(services.IsComputeSkinningReady());

    auto& store = R::SkeletonStore::Instance();
    store.Get(Target)->ComputeTopologicalSort();
    const uint32 clip = RisingClip(false);
    const auto actor = SameRigActor(clip);
    const auto watched = SameRigActor(clip);
    WatchSpine(*World, watched);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    R::AnimationSystem animation(&services);
    DeviceFrame frame{services, *device, *System, sockets, *World};
    auto& gpu = services.GetGPUAnimationDataStore();

    const auto camera = services.Views().AllocateCamera("PoseCamera");
    Rendering::CameraData data{};
    data.view = data.proj = data.viewProj = Mathematics::Matrix4x4::Identity();
    services.Views().SetCameraData(camera, Tests::TestCameraWithEye(data), {0.1f, 100.0f});
    const auto view = services.Views().AllocateView("PoseView", camera);
    services.Views().SetViewRenderLayerMask(view, Rendering::RenderLayerMask::Default());
    services.Views().SetViewWorldId(view, World->GetWorldId());
    Rendering::GPUInstance instance{};
    instance.runtimeId = RuntimeIdOf(*World, actor);
    instance.boundingRadius = 0.1f;
    const auto index = services.GetGPUScene()->AddInstance(instance);
    for (uint32 i = 0; i < 3; ++i)
    {
        services.BeginWorldDrawFrame();
        instance.boundingCenter = Mathematics::Vector3(i == 1 ? 100.0f : 0.0f, 0.0f, 0.5f);
        services.GetGPUScene()->UpdateInstance(index, instance);
        services.GetPerFrameWritePool().BeginFrame(i);
        services.GetSkinPaletteAtlas().BeginFrame(services.GetPerFrameWritePool(), store.GetLivePaletteBoneCount());
        store.RollPaletteOffsets();
        gpu.BeginFrame(i);
        sockets.Update(*World, .25f);
        animation.Update(*World, .25f);
        ASSERT_TRUE(gpu.IsGPUHandled(RuntimeIdOf(*World, actor)));
        ASSERT_FALSE(gpu.IsGPUHandled(RuntimeIdOf(*World, watched)));
        // The row reads the rig's range, as extraction writes it.
        instance.skinPaletteOffset = RuntimeOf(*World, actor).AtlasPaletteOffsetBones;
        services.GetGPUScene()->UpdateInstance(index, instance);
        frame.Draw(view);
        if (i == 1)
            continue;
        const auto drawn = frame.Drawn(actor, store.Get(Target)->SkinJointCount);
        ExpectPalettesNear(drawn, Palette(watched), i == 0 ? "spawn" : "first visible pose", 1e-4f);
    }
}

namespace
{
// A row of the GPU scene for `actor`'s rig at `center`: a sphere of radius 0.1 that reads the rig's palette range,
// as extraction writes it. `flags` are the instance flags.
Rendering::GPUInstance RigRow(ECS::World& world, ECS::EntityHandle actor, const Mathematics::Vector3& center,
                              uint32 flags = 0u)
{
    Rendering::GPUInstance row{};
    row.runtimeId = RuntimeIdOf(world, actor);
    row.skinPaletteOffset = RuntimeOf(world, actor).AtlasPaletteOffsetBones;
    row.boundingCenter = center;
    row.boundingRadius = 0.1f;
    row.flags = flags;
    return row;
}

// The test's view: an identity camera, so its frustum is x and y in [-1, 1] and z in [0, 1].
Rendering::ViewId IdentityView(R::RenderServices& services, ECS::World& world)
{
    const auto camera = services.Views().AllocateCamera("PoseCamera");
    Rendering::CameraData data{};
    data.view = data.proj = data.viewProj = Mathematics::Matrix4x4::Identity();
    services.Views().SetCameraData(camera, Tests::TestCameraWithEye(data), {0.1f, 100.0f});
    const auto view = services.Views().AllocateView("PoseView", camera);
    services.Views().SetViewRenderLayerMask(view, Rendering::RenderLayerMask::Default());
    services.Views().SetViewWorldId(view, world.GetWorldId());
    return view;
}

// Submits, each frame, one shadow cascade group of two slices for `View`: slice 0 keeps nothing, slice 1 is the box
// x in [99, 101], y and z in [-1, 1]. Slice 1 culls with the tight cascade margin.
class TwoCascadeCullFeature final : public R::IRenderFeature
{
  public:
    Rendering::ViewId View = 0;

    void OnScheduleCulling(const R::FeatureCullingContext& ctx) override
    {
        Rendering::CascadeCullingGroup group{};
        group.viewId = View;
        group.cascadeCount = 2;
        group.shadowCasterDispatch = true;
        group.renderLayerMask = Rendering::RenderLayerMask::Default();
        group.instanceCount = ctx.InstanceCount;
        for (auto& plane : group.frustumPlanes[0])
            plane = Rendering::Vector4(0.0f, 0.0f, 0.0f, -1.0e6f);
        const Rendering::Vector4 box[6] = {{1.0f, 0.0f, 0.0f, -99.0f}, {-1.0f, 0.0f, 0.0f, 101.0f},
                                           {0.0f, 1.0f, 0.0f, 1.0f},   {0.0f, -1.0f, 0.0f, 1.0f},
                                           {0.0f, 0.0f, 1.0f, 1.0f},   {0.0f, 0.0f, -1.0f, 1.0f}};
        std::copy(std::begin(box), std::end(box), group.frustumPlanes[1]);
        ctx.CullingPipeline->SubmitCascadeGroup(group);
    }
};
} // namespace

// The skinning dispatch writes only the poses that a cull slice of the frame reaches. A rig outside every slice is
// left out; in the frame that its row enters a slice, the dispatch writes its current pose. The tolerance is the
// GPU parity tests' (1e-4).
TEST_F(RetargetSourceTest, TheDispatchWritesOnlyThePosesThatACullCanDrawAndARigThatEntersGetsItsCurrentPose)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    // The fixture's empty project has no culling packages. EngineCore restores the resolver in TearDown.
    Rendering::Utils::SetShaderPathResolver(&Testing::EngineTestShaderPathResolver);
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    Testing::ScheduleOneSkinningFrame(services, *device);
    ASSERT_TRUE(services.IsComputeSkinningReady());

    auto& store = R::SkeletonStore::Instance();
    store.Get(Target)->ComputeTopologicalSort();
    const uint32 clip = RisingClip(false);
    const auto seen = SameRigActor(clip);
    const auto entering = SameRigActor(clip);
    const auto watched = SameRigActor(clip);
    Play(entering, clip, 0.5f);
    Play(watched, clip, 0.5f);
    WatchSpine(*World, watched);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    R::AnimationSystem animation(&services);
    DeviceFrame frame{services, *device, *System, sockets, *World};
    auto& gpu = services.GetGPUAnimationDataStore();
    const auto view = IdentityView(services, *World);

    auto* scene = services.GetGPUScene();
    const uint32 seenRow = scene->AddInstance(Rendering::GPUInstance{});
    const uint32 enteringRow = scene->AddInstance(Rendering::GPUInstance{});
    for (uint32 i = 0; i < 3; ++i)
    {
        services.BeginWorldDrawFrame();
        frame.Animate(animation);
        ASSERT_TRUE(gpu.IsGPUHandled(RuntimeIdOf(*World, entering)));
        ASSERT_FALSE(gpu.IsGPUHandled(RuntimeIdOf(*World, watched)));
        scene->UpdateInstance(seenRow, RigRow(*World, seen, {0.0f, 0.0f, 0.5f}));
        const float enteringX = i < 2 ? 100.0f : 0.2f;
        scene->UpdateInstance(enteringRow, RigRow(*World, entering, {enteringX, 0.0f, 0.5f}));
        frame.Draw(view);
        EXPECT_EQ(gpu.GetLastFlushRecordCount(), 2u) << "frame " << i;
        if (i < 2)
        {
            EXPECT_EQ(gpu.GetLastFlushWrittenCount(), 1u) << "frame " << i << ": a rig outside every slice was skinned";
            continue;
        }
        EXPECT_EQ(gpu.GetLastFlushWrittenCount(), 2u) << "the rig that entered the view was not skinned";
        ExpectPalettesNear(frame.Drawn(entering, store.Get(Target)->SkinJointCount), Palette(watched),
                           "first pose in the view", 1e-4f);
    }
}

// A rig that only a shadow cascade can draw is skinned. Each cascade culls with its own margin: a rig past the tight
// margin of a far cascade is left out, and so is a rig that casts no shadow or is on a layer that the cascade hides.
// Once warm, the choice asks for no memory.
TEST_F(RetargetSourceTest, ARigThatOnlyACascadeCanDrawIsSkinnedByThatCascadesOwnTest)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    Rendering::Utils::SetShaderPathResolver(&Testing::EngineTestShaderPathResolver);
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    Testing::ScheduleOneSkinningFrame(services, *device);
    ASSERT_TRUE(services.IsComputeSkinningReady());

    R::SkeletonStore::Instance().Get(Target)->ComputeTopologicalSort();
    const uint32 clip = RisingClip(false);
    const auto caster = SameRigActor(clip);
    const auto pastTheMargin = SameRigActor(clip);
    const auto notACaster = SameRigActor(clip);
    const auto onAHiddenLayer = SameRigActor(clip);
    Play(pastTheMargin, clip, 0.25f);
    Play(notACaster, clip, 0.5f);
    Play(onAHiddenLayer, clip, 0.75f);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    R::AnimationSystem animation(&services);
    DeviceFrame frame{services, *device, *System, sockets, *World};
    auto& gpu = services.GetGPUAnimationDataStore();
    const auto view = IdentityView(services, *World);
    services.EnsureFeature<TwoCascadeCullFeature>().View = view;

    auto* scene = services.GetGPUScene();
    const uint32 rows[4] = {scene->AddInstance(Rendering::GPUInstance{}), scene->AddInstance(Rendering::GPUInstance{}),
                            scene->AddInstance(Rendering::GPUInstance{}), scene->AddInstance(Rendering::GPUInstance{})};
    // One frame more than the frames in flight, so every ring slot and set is warm.
    for (uint32 i = 0; i <= device->GetFramesInFlight(); ++i)
    {
        services.BeginWorldDrawFrame();
        frame.Animate(animation);
        // Inside slice 1. Past its x = 101 face by 1.2 radii: inside 1.5 radii, outside 1.05.
        scene->UpdateInstance(rows[0], RigRow(*World, caster, {100.0f, 0.0f, 0.0f}, Rendering::kInstanceFlagCastsShadows));
        scene->UpdateInstance(rows[1],
                              RigRow(*World, pastTheMargin, {101.12f, 0.0f, 0.0f}, Rendering::kInstanceFlagCastsShadows));
        scene->UpdateInstance(rows[2], RigRow(*World, notACaster, {100.0f, 0.0f, 0.0f}));
        Rendering::GPUInstance hidden =
            RigRow(*World, onAHiddenLayer, {100.0f, 0.0f, 0.0f}, Rendering::kInstanceFlagCastsShadows);
        hidden.renderLayerMask = ~Rendering::RenderLayerMask::Default().Bits;
        scene->UpdateInstance(rows[3], hidden);
        frame.Draw(view);
    }
    const std::span<const float> margins = services.GetGPUCullingPipeline()->GetMaterialDeformationMargins();
    ASSERT_TRUE(margins.empty() || !(margins[0] > 0.0f)) << "premise: material 0 widens no sphere";
    EXPECT_EQ(gpu.GetLastFlushRecordCount(), 4u);
    EXPECT_EQ(gpu.GetLastFlushWrittenCount(), 1u);
    const auto& choice = gpu.GetPoseChoice();
    EXPECT_FALSE(choice.IsSkippedThisFrame(RuntimeOf(*World, caster).AtlasPaletteOffsetBones));
    EXPECT_TRUE(choice.IsSkippedThisFrame(RuntimeOf(*World, pastTheMargin).AtlasPaletteOffsetBones));
    EXPECT_TRUE(choice.IsSkippedThisFrame(RuntimeOf(*World, notACaster).AtlasPaletteOffsetBones));
    EXPECT_TRUE(choice.IsSkippedThisFrame(RuntimeOf(*World, onAHiddenLayer).AtlasPaletteOffsetBones))
        << "a caster on a layer that the cascade hides was skinned";

    // The slices and the records of the frame stay until the next frame: choose again over them.
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    gpu.GetPoseChoice().KeepPosesOfCulledRows(gpu.GetInstances(), *scene, *services.GetGPUCullingPipeline());
    EXPECT_EQ(scope.Count(), 0u) << "a warm choice asked for memory";
}

// The selection outline and the motion vectors draw a rig that its view hides by layer or by the shadows-only flag, so
// a rig inside the planes of a color slice keeps its pose although that slice draws no row of it.
TEST_F(RetargetSourceTest, ARigInsideAColorSliceThatHidesItKeepsItsPose)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    Rendering::Utils::SetShaderPathResolver(&Testing::EngineTestShaderPathResolver);
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    Testing::ScheduleOneSkinningFrame(services, *device);
    ASSERT_TRUE(services.IsComputeSkinningReady());

    R::SkeletonStore::Instance().Get(Target)->ComputeTopologicalSort();
    const uint32 clip = RisingClip(false);
    const auto onAHiddenLayer = SameRigActor(clip);
    const auto shadowsOnly = SameRigActor(clip);
    const auto outside = SameRigActor(clip);
    Play(shadowsOnly, clip, 0.25f);
    Play(outside, clip, 0.5f);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    R::AnimationSystem animation(&services);
    DeviceFrame frame{services, *device, *System, sockets, *World};
    auto& gpu = services.GetGPUAnimationDataStore();
    const auto view = IdentityView(services, *World);

    auto* scene = services.GetGPUScene();
    const uint32 rows[3] = {scene->AddInstance(Rendering::GPUInstance{}), scene->AddInstance(Rendering::GPUInstance{}),
                            scene->AddInstance(Rendering::GPUInstance{})};
    services.BeginWorldDrawFrame();
    frame.Animate(animation);
    Rendering::GPUInstance hidden = RigRow(*World, onAHiddenLayer, {0.0f, 0.0f, 0.5f});
    hidden.renderLayerMask = ~Rendering::RenderLayerMask::Default().Bits;
    scene->UpdateInstance(rows[0], hidden);
    scene->UpdateInstance(rows[1], RigRow(*World, shadowsOnly, {0.2f, 0.0f, 0.5f},
                                          Rendering::kInstanceFlagShadowsOnly | Rendering::kInstanceFlagCastsShadows));
    scene->UpdateInstance(rows[2], RigRow(*World, outside, {100.0f, 0.0f, 0.5f}));
    frame.Draw(view);

    ASSERT_EQ(gpu.GetLastFlushRecordCount(), 3u);
    const auto& choice = gpu.GetPoseChoice();
    EXPECT_FALSE(choice.IsSkippedThisFrame(RuntimeOf(*World, onAHiddenLayer).AtlasPaletteOffsetBones))
        << "a rig on a layer that the view hides lost its pose";
    EXPECT_FALSE(choice.IsSkippedThisFrame(RuntimeOf(*World, shadowsOnly).AtlasPaletteOffsetBones))
        << "a shadows-only rig that no shadow slice keeps lost its pose";
    EXPECT_TRUE(choice.IsSkippedThisFrame(RuntimeOf(*World, outside).AtlasPaletteOffsetBones));
    EXPECT_EQ(gpu.GetLastFlushWrittenCount(), 2u);
}

// With the GPU path on, a character that fades between clips of two animation models leaves the GPU path for the fade
// alone: the fade's palette is each clip retargeted through its own rig and blended, and neither end of the fade jumps.
// A fade between two clips of one model stays on the GPU path. The tolerance is the GPU parity tests' (1e-4).
TEST_F(RetargetSourceTest, OnlyAFadeAcrossAnimationModelsLeavesTheGpuPathAndNeitherEndJumps)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    DeviceFrame frame{services, *device, *System, sockets, *World};
    constexpr float kParityTolerance = 1e-4f;
    constexpr uint32 kJoints = 3;
    const auto& handled = feature.GetDataStore();

    const SecondSource b = AddSecondSource();
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 otherClipA = ClipOf(SourcePath, 1, glm::angleAxis(glm::radians(70.0f), glm::vec3(0, 1, 0)));
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, Source);
    const auto sameModel = Actor(clipA, Source);
    // Watched twins take the CPU path: the CPU palettes of each clip alone.
    const auto aloneA = Actor(clipA, Source);
    const auto aloneB = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    WatchSpine(*World, aloneA);
    WatchSpine(*World, aloneB);

    frame.Run();
    ASSERT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "premise: the GPU path is taken";
    ASSERT_FALSE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, aloneB))) << "premise: a watched twin is on the CPU";
    const std::vector<float> beforeFade = frame.Drawn(actor, kJoints);
    ExpectPalettesNear(beforeFade, Palette(aloneA), "the GPU and the CPU palette of the clip of A", kParityTolerance);

    Play(actor, clipB, 0.0f, clipA, 0.0f);
    frame.Run();
    EXPECT_FALSE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor)));
    ExpectPalettesNear(frame.Drawn(actor, kJoints), beforeFade, "the first frame of the fade", kParityTolerance);

    constexpr float kAlpha = 0.4f;
    Play(actor, clipB, 0.0f, clipA, kAlpha);
    Play(sameModel, otherClipA, 0.0f, clipA, 0.5f);
    frame.Run();
    ExpectPalettesNear(frame.Drawn(actor, kJoints), BlendInTargetSpace(Palette(aloneA), Palette(aloneB), kAlpha,
                                                                       *R::SkeletonStore::Instance().Get(Target)),
                       "the fade between the clips of A and B", kParityTolerance);
    EXPECT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, sameModel))) << "a fade within one model stays on the GPU";

    Play(actor, clipB, 0.0f);
    frame.Run();
    EXPECT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor)));
    ExpectPalettesNear(frame.Drawn(actor, kJoints), Palette(aloneB), "the first frame back on the GPU",
                       kParityTolerance);
}

// On a device, an own clip leaves the retarget kernel, which moves only the bones of the rigs, and draws the CPU pose of
// that clip; a clip of another model after it goes back to the kernel.
TEST_F(RetargetSourceTest, AnOwnClipLeavesTheRetargetKernelAndDrawsItsCpuPose)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    DeviceFrame frame{services, *device, *System, sockets, *World};
    constexpr float kParityTolerance = 1e-4f;
    constexpr uint32 kJoints = 3;
    const auto& handled = feature.GetDataStore();

    const OwnModel own = AddOwnModel();
    const uint32 clothClip = ClothClipOf(own.Path);
    const SecondSource b = AddSecondSource();
    const uint32 clipA = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    // Watched twins take the CPU path.
    const auto aloneA = Actor(clipA, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    const auto aloneOwn = Actor(clothClip, 0);
    WatchSpine(*World, aloneA);
    WatchSpine(*World, aloneOwn);

    frame.Run();
    ASSERT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "premise: the GPU path is taken";

    Play(actor, clothClip, 0.0f);
    frame.Run();
    EXPECT_FALSE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor)));
    const std::vector<float> drawn = frame.Drawn(actor, kJoints);
    ASSERT_EQ(drawn.size(), kJoints * 16u);
    EXPECT_GT(glm::length(glm::vec3(glm::make_mat4(&drawn[2u * 16u])[3])), 0.1f) << "the drawn cloth moves";
    ExpectPalettesNear(drawn, Palette(aloneOwn), "the own clip", kParityTolerance);

    Play(actor, clipA, 0.0f);
    frame.Run();
    EXPECT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor)));
    ExpectPalettesNear(frame.Drawn(actor, kJoints), Palette(aloneA), "the clip of the other model after the own clip",
                       kParityTolerance);
}

// True when the two palettes differ by at most 1e-5 in every element.
bool PalettesMatch(const std::vector<float>& a, const std::vector<float>& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::fabs(a[i] - b[i]) > 1e-5f)
            return false;
    return true;
}

// Runs `update` on another thread. Fails when it did not return: the update waited on a load that the held workers
// keep from running. The workers then go on, so the thread ends.
testing::AssertionResult UpdateReturnsWhileLoadsAreHeld(const std::function<void()>& update, Tests::HeldWorkers& held)
{
    auto running = std::async(std::launch::async, update);
    const testing::AssertionResult returned = Tests::IsReadyBeforeHangGuard(running);
    if (!returned)
        held.Release();
    running.wait();
    return returned;
}

// A database row of a map file whose file is gone is no map file: a clip of that pair takes the map that the engine
// builds in the first update, with no wait and no error.
TEST_F(RetargetSourceTest, AMapRowWhoseFileIsGoneTakesTheBuiltMapAtOnce)
{
    const SecondSource b = AddSecondSource();
    const fs::path file = WriteMapFile(b);
    fs::remove(file);
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, Source);
    System->Update(*World, 0.0f);

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    Play(actor, clipB, 0.0f);
    const auto fresh = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    System->Update(*World, 0.0f);
    ExpectPalettesNear(Palette(actor), Palette(fresh), "the first update on the clip of B");
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "retarget map"), 0u);
}

// A map file that does not load logs one error, also when two systems ask for it, and the pair takes the map that the
// engine builds: the character does not hold its pose for ever.
TEST_F(RetargetSourceTest, AMapFileThatDoesNotLoadLogsOneErrorAndTakesTheBuiltMap)
{
    const SecondSource b = AddSecondSource();
    std::ofstream(MapFileOf(b)) << "{ this is not a retarget map";
    ASSERT_FALSE(Assets->ResolveAssetGuid(MapFileOf(b)).IsNull());
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, Source);
    R::HumanoidRetargetSystem other(nullptr);
    System->Update(*World, 0.0f);
    other.Update(*World, 0.0f);

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    Play(actor, clipB, 0.0f);
    const auto fresh = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard(
        [&]
        {
            System->Update(*World, 0.0f);
            other.Update(*World, 0.0f);
            return PalettesMatch(Palette(actor), Palette(fresh));
        }))
        << "the character held its pose after the map file failed";
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "does not load"), 1u) << "one error for the file, from two systems";
}

// A clip of another animation model whose map file still loads starts no retarget on another rig: the update returns
// without a wait, the character draws its last pose in those frames and asks for no memory, and the first update with
// the map poses it as a character that had the map from the start.
TEST_F(RetargetSourceTest, AClipWhoseMapFileStillLoadsHoldsTheLastPose)
{
    const SecondSource b = AddSecondSource();
    WriteMapFile(b);
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, Source);
    System->Update(*World, 0.0f);
    const std::vector<float> onA = Palette(actor);
    ASSERT_TRUE(Assets->HasJobSystem()) << "premise: a load runs on the job system";

    {
        Tests::HeldWorkers held(Assets->GetJobSystem());
        Play(actor, clipB, 0.0f);
        ASSERT_TRUE(UpdateReturnsWhileLoadsAreHeld([&] { System->Update(*World, 0.0f); }, held))
            << "the update waited on the map file's load";
        EXPECT_EQ(Palette(actor), onA) << "a waiting frame draws the last pose";
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = 0; frame < 3; ++frame)
            System->Update(*World, 0.0f);
        EXPECT_EQ(scope.Count(), 0u) << "a waiting frame asks for memory";
        EXPECT_EQ(Palette(actor), onA);
    }

    ASSERT_TRUE(Tests::HoldsBeforeHangGuard(
        [&]
        {
            System->Update(*World, 0.0f);
            return Palette(actor) != onA;
        }))
        << "the map file's load did not end";
    const std::vector<float> firstWithMap = Palette(actor);
    const auto fresh = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    System->Update(*World, 0.0f);
    ExpectPalettesNear(firstWithMap, Palette(fresh), "the first update with the map");
}

// A character whose clip changes to an animation model without a humanoid rig logs one warning, not one each frame.
TEST_F(RetargetSourceTest, AClipOfAModelWithNoRigWarnsOncePerCharacter)
{
    const fs::path path = Root / "Assets/norig.fbx";
    std::ofstream(path) << "an animation model with no humanoid rig";
    auto model = std::make_shared<TestAsset<ModelAsset>>(Assets->ResolveAssetGuid(path), path);
    model->SetSkeletonIdForTest(Skeleton(2, path, kSourceSpineLength));
    model->SetMeshesForTest({});
    Assets->RegisterLoadedAsset(model->GetGUID(), model);
    SecondModels.push_back(model);
    const auto actor = Actor(ClipOf(SourcePath, 1, kClipTurn), Source);
    System->Update(*World, 0.0f);

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    Play(actor, ClipOf(path, 1, kClipTurn), 0.0f);
    for (int frame = 0; frame < 4; ++frame)
        System->Update(*World, 0.0f);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "which has no humanoid rig"), 1u);
}

// With the GPU path on, a character whose map file still loads draws its last GPU pose again in the waiting frame, and
// its first frame with the map draws the clip as the CPU path does.
TEST_F(RetargetSourceTest, AGpuCharacterWaitingForItsMapFileDrawsItsLastPose)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());
    ASSERT_TRUE(Assets->HasJobSystem()) << "premise: a load runs on the job system";
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    DeviceFrame frame{services, *device, *System, sockets, *World};
    constexpr float kParityTolerance = 1e-4f;
    constexpr uint32 kJoints = 3;
    const auto& handled = feature.GetDataStore();

    const SecondSource b = AddSecondSource();
    WriteMapFile(b);
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, Source);
    const auto aloneB = Actor(clipB, b.Skeleton, 0, R::SkeletonRuntimeKind::Skin, b.Map->GetGUID());
    WatchSpine(*World, aloneB);

    frame.Run();
    ASSERT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "premise: the GPU path is taken";
    const std::vector<float> lastPose = frame.Drawn(actor, kJoints);

    Play(actor, clipB, 0.0f);
    {
        Tests::HeldWorkers held(Assets->GetJobSystem());
        ASSERT_TRUE(UpdateReturnsWhileLoadsAreHeld([&] { frame.Simulate(); }, held))
            << "the update waited on the map file's load";
    }
    frame.Draw();
    EXPECT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "the waiting frame dispatches its last pose";
    ExpectPalettesNear(frame.Drawn(actor, kJoints), lastPose, "the waiting frame", kParityTolerance);

    ASSERT_TRUE(Tests::HoldsBeforeHangGuard(
        [&]
        {
            frame.Run();
            return !PalettesMatch(frame.Drawn(actor, kJoints), lastPose);
        }))
        << "the map file's load did not end";
    ExpectPalettesNear(frame.Drawn(actor, kJoints), Palette(aloneB), "the first frame with the map", kParityTolerance);
}

// A character that left the GPU path (a socket now watches it) and waits for a map file draws its last CPU pose, not
// the older GPU dispatch.
TEST_F(RetargetSourceTest, ACharacterThatLeftTheGpuPathHoldsItsLastCpuPose)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());
    ASSERT_TRUE(Assets->HasJobSystem()) << "premise: a load runs on the job system";
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    DeviceFrame frame{services, *device, *System, sockets, *World};
    constexpr float kParityTolerance = 1e-4f;
    constexpr uint32 kJoints = 3;
    const auto& handled = feature.GetDataStore();

    const SecondSource b = AddSecondSource();
    WriteMapFile(b);
    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 otherClipA = ClipOf(SourcePath, 1, glm::angleAxis(glm::radians(70.0f), glm::vec3(0, 1, 0)));
    const uint32 clipB = ClipOf(b.Path, 2, kSecondSpineRest * kClipTurn);
    const auto actor = Actor(clipA, Source);
    frame.Run();
    ASSERT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "premise: the GPU path is taken";
    const std::vector<float> gpuPose = frame.Drawn(actor, kJoints);

    WatchSpine(*World, actor);
    Play(actor, otherClipA, 0.0f);
    frame.Run();
    ASSERT_FALSE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "premise: a watched character is on the CPU";
    const std::vector<float> cpuPose = frame.Drawn(actor, kJoints);
    ASSERT_FALSE(PalettesMatch(cpuPose, gpuPose)) << "premise: the two clips pose the character differently";

    Play(actor, clipB, 0.0f);
    {
        Tests::HeldWorkers held(Assets->GetJobSystem());
        ASSERT_TRUE(UpdateReturnsWhileLoadsAreHeld([&] { frame.Simulate(); }, held))
            << "the update waited on the map file's load";
    }
    frame.Draw();
    EXPECT_FALSE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "the waiting frame sent an old dispatch";
    ExpectPalettesNear(frame.Drawn(actor, kJoints), cpuPose, "the waiting frame", kParityTolerance);
}

// With the GPU path on, a character at the PoseHold level draws its last GPU pose in a new atlas slot while its clip
// time moves on. The first frame after the hold draws the clip at its time.
TEST_F(RetargetSourceTest, AGpuCharacterAtPoseHoldDrawsItsLastPose)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    DeviceFrame frame{services, *device, *System, sockets, *World};
    constexpr float kParityTolerance = 1e-4f;
    constexpr uint32 kJoints = 3;
    const auto& handled = feature.GetDataStore();

    const uint32 rising = RisingClip();
    const auto actor = Actor(rising, Source);
    Play(actor, rising, 0.25f);
    frame.Run();
    ASSERT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "premise: the GPU path is taken";
    const std::vector<float> lastPose = frame.Drawn(actor, kJoints);

    auto* retargeter = World->GetComponentForWrite<C::HumanoidRetargeterComponent>(actor);
    retargeter->LODOverrideEnabled = true;
    retargeter->LODOverride = C::HumanoidRetargetLOD::PoseHold;
    Play(actor, rising, 0.75f);
    frame.Run();
    EXPECT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "the held frame dispatches its last pose";
    EXPECT_NE(RuntimeOf(*World, actor).AtlasPaletteOffsetBones, R::SkinPaletteAtlas::kIdentityPaletteOffsetBones);
    ExpectPalettesNear(frame.Drawn(actor, kJoints), lastPose, "the held frame", kParityTolerance);

    World->GetComponentForWrite<C::HumanoidRetargeterComponent>(actor)->LODOverrideEnabled = false;
    frame.Run();
    EXPECT_FALSE(PalettesMatch(frame.Drawn(actor, kJoints), lastPose)) << "the frame after the hold draws the clip time";
}

// With the GPU path on, a character at PoseHold draws its last pose also in the frame where a clear of the old clip
// blocks drops the block that its held dispatch named: the held clip packs again.
TEST_F(RetargetSourceTest, AGpuCharacterAtPoseHoldDrawsItsLastPoseOverAClearOfTheClips)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    DeviceFrame frame{services, *device, *System, sockets, *World};
    constexpr float kParityTolerance = 1e-4f;
    constexpr uint32 kJoints = 3;
    auto& gpu = feature.GetDataStore();

    const uint32 rising = RisingClip();
    const auto actor = Actor(rising, Source);
    Play(actor, rising, 0.25f);
    frame.Run();
    ASSERT_TRUE(gpu.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "premise: the GPU path is taken";
    const std::vector<float> lastPose = frame.Drawn(actor, kJoints);

    auto* retargeter = World->GetComponentForWrite<C::HumanoidRetargeterComponent>(actor);
    retargeter->LODOverrideEnabled = true;
    retargeter->LODOverride = C::HumanoidRetargetLOD::PoseHold;
    // Another clip packed at many source stamps leaves dead blocks past the bound; the next frame start clears them.
    const auto other = R::ClipStore::Instance().Get(Clip());
    auto& skeletons = R::SkeletonStore::Instance();
    for (uint64 stamp = 2; gpu.GetClipUsedBytes() < 4 * GameEngine::Rendering::ImmutableBlockBuffer::kClearFloorBytes &&
                           stamp < 100000;
         ++stamp)
        ASSERT_NE(gpu.EnsureClipUploaded(other->GetGUID(), *other, Source, stamp, *skeletons.Get(Source)),
                  R::kRetargetInvalidIndex);
    const uint32_t generation = gpu.GetClipGeneration();
    Play(actor, rising, 0.75f);
    frame.Run();
    ASSERT_GT(gpu.GetClipGeneration(), generation) << "premise: the frame start cleared the clip blocks";
    EXPECT_TRUE(gpu.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "the held frame dispatches its last pose";
    ExpectPalettesNear(frame.Drawn(actor, kJoints), lastPose, "the held frame over a clear", kParityTolerance);
}

// A character at PoseHold over a clear of the rig blocks: the held dispatch packs its rig pair again and draws its
// last pose.
TEST_F(RetargetSourceTest, AGpuCharacterAtPoseHoldDrawsItsLastPoseOverAClearOfTheRigPairs)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    DeviceFrame frame{services, *device, *System, sockets, *World};
    constexpr float kParityTolerance = 1e-4f;
    constexpr uint32 kJoints = 3;
    auto& gpu = feature.GetDataStore();

    const uint32 rising = RisingClip();
    const auto actor = Actor(rising, Source);
    Play(actor, rising, 0.25f);
    frame.Run();
    ASSERT_TRUE(gpu.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "premise: the GPU path is taken";
    const std::vector<float> lastPose = frame.Drawn(actor, kJoints);

    auto* retargeter = World->GetComponentForWrite<C::HumanoidRetargeterComponent>(actor);
    retargeter->LODOverrideEnabled = true;
    retargeter->LODOverride = C::HumanoidRetargetLOD::PoseHold;
    // The rig pair packed at many source stamps leaves dead blocks past the bound; the next frame start clears them.
    auto& skeletons = R::SkeletonStore::Instance();
    A::RetargetNode node;
    node.Configure(nullptr, SourceRig.get(), TargetRig.get(), Map.get());
    ASSERT_TRUE(node.Build(*skeletons.Get(Source), *skeletons.Get(Target)));
    for (uint64 stamp = 2; gpu.GetRigUsedBytes() < 4 * GameEngine::Rendering::ImmutableBlockBuffer::kClearFloorBytes &&
                           stamp < 100000;
         ++stamp)
        ASSERT_NE(gpu.EnsureRigPairUploaded({Map->GetGUID(), Source, stamp, Target, 1}, node, *skeletons.Get(Target),
                                            kJoints),
                  R::kRetargetInvalidIndex);
    const uint32_t generation = gpu.GetClipGeneration();
    Play(actor, rising, 0.75f);
    frame.Run();
    ASSERT_GT(gpu.GetClipGeneration(), generation) << "premise: the frame start cleared the rig blocks";
    EXPECT_TRUE(gpu.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "the held frame dispatches its last pose";
    ExpectPalettesNear(frame.Drawn(actor, kJoints), lastPose, "the held frame over a clear", kParityTolerance);
}

// With the GPU path on, a character whose clip names an animation model that does not resolve draws its last GPU pose,
// as the CPU path does, also in a fade out of such a clip.
TEST_F(RetargetSourceTest, AGpuCharacterWhoseClipModelDoesNotResolveDrawsItsLastPose)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    DeviceFrame frame{services, *device, *System, sockets, *World};
    constexpr float kParityTolerance = 1e-4f;
    constexpr uint32 kJoints = 3;
    const auto& handled = feature.GetDataStore();

    const uint32 clipA = ClipOf(SourcePath, 1, kClipTurn);
    const uint32 unresolved = Clip();
    R::ClipStore::Instance().Get(unresolved)->SetSource(AssetReference(GUID::Generate(), AssetType::Model, ""), 0);
    const auto actor = Actor(clipA, Source);
    frame.Run();
    ASSERT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "premise: the GPU path is taken";
    const std::vector<float> lastPose = frame.Drawn(actor, kJoints);

    Play(actor, unresolved, 0.0f);
    frame.Run();
    EXPECT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "the frame dispatches its last pose";
    ExpectPalettesNear(frame.Drawn(actor, kJoints), lastPose, "a clip whose model does not resolve", kParityTolerance);

    Play(actor, clipA, 0.0f, unresolved, 0.4f);
    frame.Run();
    EXPECT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, actor))) << "the fade dispatches its last pose";
    ExpectPalettesNear(frame.Drawn(actor, kJoints), lastPose, "a fade out of that clip", kParityTolerance);
}

// Destroys `actor` and frees its runtime id, as the removal hook and the next frame start do. Returns the freed id.
uint32 LeaveAndReclaim(ECS::World& world, ECS::EntityHandle actor)
{
    const uint32 runtimeId = RuntimeIdOf(world, actor);
    world.DestroyEntityImmediate(actor);
    auto& store = R::SkeletonStore::Instance();
    store.ReleaseRuntime(runtimeId);
    store.ReclaimRetiredRuntimes();
    return runtimeId;
}

// With the GPU path on, a body that takes the runtime id of a body that left draws none of that body's pose: not while
// its clip's model does not resolve, and not when it spawns at PoseHold. A body on a skeleton with more joints holds no
// dispatch of the old skeleton; that case reads the character entry and runs no dispatch.
TEST_F(RetargetSourceTest, ABodyOnAReusedRuntimeIdDrawsNoPoseOfTheBodyThatLeft)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    R::RenderServices services;
    DeviceServicesScope release{System, services, *device};
    ASSERT_TRUE(services.Initialize(device.get()));
    auto& feature = services.GetRetargetRenderFeature();
    ASSERT_TRUE(feature.IsInitialized()) << "the retarget kernel must be staged beside the test";
    ASSERT_TRUE(feature.IsGpuEnabled());
    System = std::make_unique<R::HumanoidRetargetSystem>(&services);
    R::BoneSocketResolveSystem sockets(std::make_shared<R::BoneSocketResolutions>());
    DeviceFrame frame{services, *device, *System, sockets, *World};
    constexpr uint32 kJoints = 3;
    const auto& handled = feature.GetDataStore();

    const uint32 rising = RisingClip();
    const uint32 unresolved = Clip();
    R::ClipStore::Instance().Get(unresolved)->SetSource(AssetReference(GUID::Generate(), AssetType::Model, ""), 0);
    const auto first = Actor(rising, Source);
    Play(first, rising, 0.25f);
    frame.Run();
    ASSERT_TRUE(handled.IsRetargetGPUHandled(RuntimeIdOf(*World, first))) << "premise: the GPU path is taken";
    const std::vector<float> firstPose = frame.Drawn(first, kJoints);
    ASSERT_EQ(R::HumanoidRetargetSystemTestAccess::HeldGpuJointCount(*System, RuntimeIdOf(*World, first)), kJoints);
    const uint32 reused = LeaveAndReclaim(*World, first);

    const auto second = Actor(unresolved, Source);
    ASSERT_EQ(RuntimeIdOf(*World, second), reused) << "premise: the new body takes the freed id";
    frame.Run();
    EXPECT_FALSE(handled.IsRetargetGPUHandled(reused)) << "a new body dispatched the held pose of the body that left";
    EXPECT_FALSE(PalettesMatch(frame.Drawn(second, kJoints), firstPose))
        << "a new body draws the pose of the body that left";
    LeaveAndReclaim(*World, second);

    const auto third = Actor(rising, Source);
    ASSERT_EQ(RuntimeIdOf(*World, third), reused) << "premise: the new body takes the freed id";
    auto* held = World->GetComponentForWrite<C::HumanoidRetargeterComponent>(third);
    held->LODOverrideEnabled = true;
    held->LODOverride = C::HumanoidRetargetLOD::PoseHold;
    frame.Run();
    frame.Run();
    EXPECT_FALSE(PalettesMatch(frame.Drawn(third, kJoints), firstPose))
        << "a body spawned at PoseHold draws the pose of the body that left";
    LeaveAndReclaim(*World, third);

    // A wider body: a dispatch of the old joint count would skin it from past its slot, so this frame does not draw.
    const uint32 wide = Skeleton(kJoints + 1, Root / "Assets/wide.fbx");
    C::SkeletonRef ref;
    ref.skeletonId = wide;
    ref.runtimeId = R::SkeletonStore::Instance().CreateRuntime(wide);
    Runtimes.push_back(ref.runtimeId);
    ASSERT_EQ(ref.runtimeId, reused) << "premise: the wider body takes the freed id";
    C::AnimatorRef animator;
    animator.ClipIndex = rising;
    C::HumanoidRetargeterComponent retargeter;
    retargeter.Map.Set(Map->GetGUID());
    retargeter.SourceClipIndex = rising;
    retargeter.LODOverrideEnabled = true;
    retargeter.LODOverride = C::HumanoidRetargetLOD::PoseHold;
    World->Create(ref, animator, retargeter);
    frame.Simulate();
    EXPECT_EQ(R::HumanoidRetargetSystemTestAccess::HeldGpuJointCount(*System, reused), 0u)
        << "the wider body holds the dispatch of the body that left";
}
} // namespace

namespace
{

// The fixture with a face: a model whose meshes draw named nodes with one shape each, and clips that drive a shape.
class RetargetedFaceTest : public RetargetSourceTest
{
  protected:
    // A loaded model whose mesh `i` draws node `i`, named nodesAndShapes[i].first, with the one shape .second.
    SharedPtr<ModelAsset> FaceModel(std::initializer_list<std::pair<const char*, const char*>> nodesAndShapes)
    {
        Vector<Mesh> meshes;
        for (const auto& [nodeName, shape] : nodesAndShapes)
        {
            Mesh& mesh = meshes.emplace_back();
            mesh.SourceNodeIndex = static_cast<int32>(meshes.size() - 1);
            mesh.SourceNodeName = nodeName;
            mesh.MorphTargets.emplace_back().Name = shape;
        }
        auto model = std::make_shared<TestAsset<ModelAsset>>(GUID::Generate(), Root / "Assets/face.fbx");
        model->SetMeshesForTest(std::move(meshes));
        Assets->RegisterLoadedAsset(model->GetGUID(), model);
        return model;
    }

    // The fixture's clip with a weight channel of shape "Blink" on node `nodeNames[i]` (node number i) for each i: 0
    // at 0 s, 1 at 1 s. Without `sourceInfo` the clip names no animation model and plays on the target's own skeleton.
    uint32 FaceClip(std::initializer_list<const char*> nodeNames = {"Face"}, bool sourceInfo = true)
    {
        const uint32 index = Clip(sourceInfo);
        const auto clip = R::ClipStore::Instance().Get(index);
        std::vector<AnimChannel> channels = clip->GetChannels();
        uint32 node = 0;
        for (const char* nodeName : nodeNames)
        {
            AnimChannel weight{};
            weight.boneIndex = node++;
            weight.nodeName = nodeName;
            weight.targetName = "Blink";
            weight.targetNameId = HashStringId("Blink");
            weight.path = AnimPath::MorphWeight;
            for (const float time : {0.0f, 1.0f})
            {
                AnimKeyframe& key = weight.keys.emplace_back();
                key.time = time;
                key.translation[0] = time;
            }
            channels.push_back(std::move(weight));
        }
        clip->SetChannelsAndDurationForTest(channels, 1);
        return index;
    }

    // Gives `entity` mesh `meshId` of `model` and one morph weight.
    void AddFace(ECS::EntityHandle entity, const ModelAsset& model, uint32 meshId)
    {
        C::MeshRenderer mesh{};
        mesh.modelAssetGuid.Set(model.GetGUID());
        mesh.meshId = meshId;
        World->AddComponentImmediate(entity, mesh);
        C::MorphTargetWeights weights{};
        weights.weightCount = 1;
        World->AddComponentImmediate(entity, weights);
    }

    float WeightOf(ECS::EntityHandle entity) const
    {
        return World->GetComponent<C::MorphTargetWeights>(entity)->weights[0];
    }
};

} // namespace

// A clip made for another skeleton moves the shape of its name on the retargeted model at the clip time, and not a
// shape of another name.
TEST_F(RetargetedFaceTest, ARetargetedClipMovesTheShapeOfItsName)
{
    const auto model = FaceModel({{"Face", "Blink"}, {"Brows", "Smile"}});
    const uint32 clip = FaceClip();
    const auto face = Actor(clip, Source);
    const auto brows = Actor(clip, Source);
    AddFace(face, *model, 0);
    AddFace(brows, *model, 1);
    System->Update(*World, .25f);
    EXPECT_NEAR(WeightOf(face), .25f, 1e-5f) << "the face of the retargeted clip stood still";
    EXPECT_FLOAT_EQ(WeightOf(brows), 0.0f) << "a shape of another name moved";
}

// The clip names a node that the model does not have, and both nodes have its shape: no shape moves, and the model
// says so once, as on a clip of the model's own skeleton.
TEST_F(RetargetedFaceTest, ARetargetedClipOfANodeTheModelDoesNotHaveIsNamedOnce)
{
    const auto model = FaceModel({{"Face", "Blink"}, {"Brows", "Blink"}});
    const auto face = Actor(FaceClip({"Jaw"}), Source);
    AddFace(face, *model, 0);
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        System->Update(*World, .25f);
        System->Update(*World, .25f);
        Logger::Log::Flush();
    }
    EXPECT_FLOAT_EQ(WeightOf(face), 0.0f);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "node 'Jaw'. Model"), 1u);
}

// A paused retargeted clip that seeks sets the face at the time of the seek.
TEST_F(RetargetedFaceTest, APausedSeekSetsTheFaceOfARetargetedClip)
{
    const auto model = FaceModel({{"Face", "Blink"}});
    const uint32 clip = FaceClip();
    const auto face = Actor(clip, Source);
    AddFace(face, *model, 0);
    World->GetComponentForWrite<C::AnimatorRef>(face)->Flags |= C::AnimatorRef::kFlag_Paused;
    Play(face, clip, .6f);
    System->Update(*World, .25f);
    EXPECT_NEAR(WeightOf(face), .6f, 1e-5f) << "the paused face did not take the time of the seek";
}

// A head and a body share one skeleton. The head and a morph part under the body, which has no SkeletonRef, follow
// the clip, each on its own mesh.
TEST_F(RetargetedFaceTest, AHeadAndABodyOfOneSkeletonFollowTheRetargetedClip)
{
    const auto model = FaceModel({{"Face", "Blink"}, {"Lashes", "Blink"}});
    const uint32 clip = FaceClip({"Face", "Lashes"});
    const auto body = Actor(clip, Source);
    const auto head = World->Create(*World->GetComponent<C::SkeletonRef>(body), *World->GetComponent<C::AnimatorRef>(body),
                                    *World->GetComponent<C::HumanoidRetargeterComponent>(body)).GetHandle();
    AddFace(head, *model, 0);
    C::Parent parent{};
    parent.Entity = body;
    const auto lashes = World->Create(parent).GetHandle();
    AddFace(lashes, *model, 1);
    System->Update(*World, .25f);
    EXPECT_NEAR(WeightOf(head), .25f, 1e-5f) << "the head stood still";
    EXPECT_NEAR(WeightOf(lashes), .25f, 1e-5f) << "the morph part of the body's runtime stood still";
}

// A retargeted clip with no weight channel binds no mesh.
TEST_F(RetargetedFaceTest, ARetargetedClipWithoutShapesBindsNoMesh)
{
    const auto model = FaceModel({{"Face", "Blink"}});
    const uint32 clip = Clip();
    const auto face = Actor(clip, Source);
    AddFace(face, *model, 0);
    System->Update(*World, .25f);
    EXPECT_EQ(System->MorphTargetsForTest(model->GetGUID(), 0, clip), nullptr);
}

// A clip on the model's own skeleton with no weight channel binds no mesh either, beside a face clip that binds one.
TEST_F(RetargetedFaceTest, AClipOnItsOwnSkeletonWithoutShapesBindsNoMesh)
{
    const auto model = FaceModel({{"Face", "Blink"}});
    const uint32 faceClip = FaceClip({"Face"}, false);
    const uint32 clip = Clip(false);
    AddFace(SameRigActor(faceClip), *model, 0);
    AddFace(SameRigActor(clip), *model, 0);
    R::AnimationSystem animation(nullptr);
    animation.Update(*World, .25f);
    ASSERT_NE(animation.MorphTargetsForTest(model->GetGUID(), 0, faceClip), nullptr) << "no face played";
    EXPECT_EQ(animation.MorphTargetsForTest(model->GetGUID(), 0, clip), nullptr);
}

// A held pose holds the face: a character at PoseHold writes no weight.
TEST_F(RetargetedFaceTest, AHeldPoseHoldsTheFace)
{
    const auto model = FaceModel({{"Face", "Blink"}});
    const auto face = Actor(FaceClip(), Source);
    AddFace(face, *model, 0);
    auto* retargeter = World->GetComponentForWrite<C::HumanoidRetargeterComponent>(face);
    retargeter->LODOverrideEnabled = true;
    retargeter->LODOverride = C::HumanoidRetargetLOD::PoseHold;
    System->Update(*World, .25f);
    EXPECT_FLOAT_EQ(WeightOf(face), 0.0f);
}

// One runtime plays by both routes: the body retargets a clip with no weight channel, and the head plays a face clip
// on its own skeleton from .5 s. The morph part under the body follows the head's clip.
TEST_F(RetargetedFaceTest, AMorphPartFollowsItsOwnSkeletonsClipBesideARetargetedBodyWithoutShapes)
{
    const auto model = FaceModel({{"Face", "Blink"}});
    const auto body = Actor(Clip(), Source);
    const uint32 ownClip = FaceClip({"Face"}, false);
    const auto head = World->Create(*World->GetComponent<C::SkeletonRef>(body), *World->GetComponent<C::AnimatorRef>(body))
                          .GetHandle();
    Play(head, ownClip, .5f);
    C::Parent parent{};
    parent.Entity = body;
    const auto lashes = World->Create(parent).GetHandle();
    AddFace(lashes, *model, 0);
    R::AnimationSystem animation(nullptr);
    animation.Update(*World, .25f);
    System->Update(*World, .25f);
    EXPECT_NEAR(WeightOf(lashes), .75f, 1e-5f) << "the retargeted body left the morph part still";
}

// One runtime plays by both routes, and both clips drive the shape of the morph part under the body: the retargeted
// clip, which plays in the later wave, wins.
TEST_F(RetargetedFaceTest, AMorphPartOfARuntimeOnBothRoutesFollowsTheRetargetedClip)
{
    const auto model = FaceModel({{"Face", "Blink"}});
    const auto body = Actor(FaceClip(), Source);
    const uint32 ownClip = FaceClip({"Face"}, false);
    const auto head = World->Create(*World->GetComponent<C::SkeletonRef>(body), *World->GetComponent<C::AnimatorRef>(body))
                          .GetHandle();
    Play(head, ownClip, .5f);
    C::Parent parent{};
    parent.Entity = body;
    const auto lashes = World->Create(parent).GetHandle();
    AddFace(lashes, *model, 0);
    R::AnimationSystem animation(nullptr);
    animation.Update(*World, .25f);
    ASSERT_NEAR(WeightOf(lashes), .75f, 1e-5f) << "the head's clip did not move the morph part";
    System->Update(*World, .25f);
    EXPECT_NEAR(WeightOf(lashes), .25f, 1e-5f) << "the morph part did not follow the retargeted clip";
}
