#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonProfile.h"
#include "AssetCore/AssetEvents.h"
#include "AssetCore/AssetReloadInvalidator.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelAsset.h"
#include "Assets/ModelAssetSettings.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/PackagedGameLayout.h"
#include "Engine/GameUI/GameUIHost.h"
#include "Engine/Rendering/PairRetargetMaps.h"
#include "Engine/Rendering/RenderServices.h"
#include "EngineLogCapture.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "HumanoidRetargetSystemTestAccess.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Types/PathUtils.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <gtest/gtest.h>
#include <iterator>
#include <mutex>
#include <numeric>
#include <span>
#include <sstream>
#include <thread>

using namespace GameEngine;
namespace fs = std::filesystem;
namespace Renderer = GameEngine::Engine::Renderer;

namespace
{
constexpr const char* relativeProfile = "SkeletonProfiles/HumanoidStandard.profile.json";

std::vector<fs::path> FilesUnder(const fs::path& folder)
{
    std::vector<fs::path> files;
    for (const auto& entry : fs::recursive_directory_iterator(folder))
        files.push_back(entry.path());
    std::ranges::sort(files);
    return files;
}

std::string ReadFileBytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

class RuntimeHumanoidProfileTest : public testing::Test
{
  protected:
    fs::path root;
    fs::path previousCwd;
    AssetManager* assets = nullptr;
    Animation::SkeletonProfile reference{GUID(), fs::path(RUNTIME_PROFILE_FIXTURE)};

    void SetUp() override
    {
        previousCwd = fs::current_path();
        ASSERT_TRUE(reference.Load());
        // Spell the root as the engine does. EngineCore::Initialize canonicalizes its workspace,
        // so the project mount is the real path; on macOS the temp directory is under /var, a
        // symlink to /private/var. A path spelled through the symlink is outside that mount,
        // and the registry gives it a fresh GUID instead of the project's derived identity.
        root = fs::canonical(fs::temp_directory_path()) / ("runtime-humanoid-" + GUID::Generate().ToString());
        fs::create_directories(root / "project");
        ASSERT_TRUE(StartEngine());
        ASSERT_EQ(assets->GetAssetRoot(), root / "project")
            << "the fixture must spell its paths as the engine's project mount";
    }
    // Opens the fixture's project; a test that shuts the engine down calls it again for a later session.
    bool StartEngine()
    {
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        auto& engine = EngineCore::GetInstance();
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = PathToUtf8(root);
        config.AssetDirectory = "project";
        if (!engine.Initialize(config))
            return false;
        assets = &engine.GetAssetManager();
        return true;
    }
    void TearDown() override
    {
        EngineCore::GetInstance().Shutdown();
        std::error_code ec;
        fs::current_path(previousCwd, ec);
        fs::remove_all(root, ec);
    }
    void Mount(const char* alias, const fs::path& path)
    {
        fs::create_directories(path);
        AssetSourceDesc source;
        source.Alias = alias;
        source.Root = path;
        source.RequiresScan = false;
        source.RegisterFileWatcher = false;
        ASSERT_TRUE(assets->RegisterSource(source));
    }
    fs::path Stage(const fs::path& path)
    {
        const auto file = path / relativeProfile;
        fs::create_directories(file.parent_path());
        fs::copy_file(reference.GetPath(), file);
        return file;
    }
    // Without skin joints the skeleton is a node skeleton, as the loaders give a static model.
    uint32 Skeleton(const fs::path& path, bool hasSkinJoints = true, std::string_view boneNamePrefix = {})
    {
        const auto count = static_cast<uint32>(reference.Bones().size());
        auto& store = Renderer::SkeletonStore::Instance();
        const auto id = store.CreateSkeleton(count);
        Animation::SkeletonData data;
        data.BoneCount = count;
        data.SourceModelPath = path;
        for (const auto& bone : reference.Bones())
        {
            std::string name(boneNamePrefix);
            name += Animation::HumanBoneToString(bone.Bone);
            data.BoneNames.emplace_back(std::move(name));
            int32 parent = -1;
            for (size_t i = 0; i < data.BoneNames.size() - 1; ++i)
                if (reference.Bones()[i].Bone == bone.Parent)
                    parent = static_cast<int32>(i);
            data.Parent.push_back(parent);
            data.RestTranslation.insert(data.RestTranslation.end(),
                                        {bone.RestTranslation.x, bone.RestTranslation.y, bone.RestTranslation.z});
            data.RestRotation.insert(data.RestRotation.end(), {0, 0, 0, 1});
            data.RestScale.insert(data.RestScale.end(), {1, 1, 1});
        }
        data.SkinJointCount = hasSkinJoints ? count : 0;
        data.JointNodes.resize(count);
        std::iota(data.JointNodes.begin(), data.JointNodes.end(), 0);
        data.BindPose.resize(count * 16);
        data.InverseBind.resize(count * 16);
        for (uint32 b = 0; b < count; ++b)
            for (uint32 k : {0u, 5u, 10u, 15u})
                data.BindPose[b * 16 + k] = data.InverseBind[b * 16 + k] = 1;
        data.BuildBoneNameLookup();
        *store.Get(id) = std::move(data);
        return id;
    }
    GUID Import(const fs::path& modelPath, uint32 skeleton)
    {
        ModelAsset model(GUID::Generate(), modelPath);
        model.SetSkeletonIdForTest(skeleton);
        AssetManager::ScopedThreadAssetManager context(assets);
        model.PostLoad();
        return model.GetGUID();
    }
    // One load of the model with this GUID, on a fresh instance as a reload stages one.
    std::shared_ptr<ModelAsset> LoadModel(const GUID& modelGuid, const fs::path& modelPath, uint32 skeleton)
    {
        auto model = std::make_shared<ModelAsset>(modelGuid, modelPath);
        model->SetMeshesForTest({});
        model->SetSkeletonIdForTest(skeleton);
        AssetManager::ScopedThreadAssetManager context(assets);
        model->PostLoad();
        return model;
    }
    // The rig that a model published under its derived GUID.
    std::shared_ptr<Animation::HumanoidRig> PublishedRig(const GUID& modelGuid) const
    {
        return std::dynamic_pointer_cast<Animation::HumanoidRig>(
            assets->GetAsset(ModelAsset::DeriveHumanoidRigGuid(modelGuid)));
    }
    // Every file under the project's asset root (the engine's caches sit outside it).
    std::vector<fs::path> Files() const
    {
        std::vector<fs::path> files;
        for (const auto& entry : fs::recursive_directory_iterator(root / "project"))
            if (entry.is_regular_file())
                files.push_back(entry.path());
        std::ranges::sort(files);
        return files;
    }
    void PublishRig(const fs::path& modelPath, uint32 skeleton)
    {
        auto rig = std::make_shared<Animation::HumanoidRig>(
            ModelAsset::DeriveHumanoidRigGuid(assets->ResolveAssetGuid(modelPath)), fs::path{});
        EXPECT_TRUE(Animation::AutoImportHumanoidRig(*Renderer::SkeletonStore::Instance().Get(skeleton), reference, *rig));
        assets->RegisterLoadedAsset(rig->GetGUID(), rig);
    }
    // A source and a target model with different bone orders. Each model's rig is published as a
    // model load publishes it; no rig file exists. The file names are UTF-8.
    ECS::EntityHandle Actor(ECS::World& world, bool publishSourceRig = true, bool publishTargetRig = true,
                            std::string_view sourceName = "source.fbx", std::string_view targetName = "target.fbx")
    {
        const auto source = root / "project" / PathFromUtf8(sourceName);
        const auto target = root / "project" / PathFromUtf8(targetName);
        std::ofstream(source) << "fixture";
        std::ofstream(target) << "fixture";
        const auto sourceId = Skeleton(source);
        const auto targetId = Skeleton(target);
        auto sourceModel = std::make_shared<ModelAsset>(assets->ResolveAssetGuid(source), source);
        sourceModel->SetMeshesForTest({});
        sourceModel->SetSkeletonIdForTest(sourceId);
        assets->RegisterLoadedAsset(sourceModel->GetGUID(), sourceModel);
        if (publishSourceRig)
            PublishRig(source, sourceId);
        if (publishTargetRig)
            PublishRig(target, targetId);
        auto clip = std::make_shared<AnimationClip>(GUID::Generate(), source);
        AnimChannel channel{};
        channel.boneIndex = 0; // Source ordering deliberately differs from target Spine=1.
        channel.targetName = "Spine";
        channel.targetNameId = HashStringId("Spine");
        channel.path = AnimPath::Rotation;
        AnimKeyframe key{};
        key.rotation[3] = 1;
        channel.keys.push_back(key);
        clip->SetChannelsAndDurationForTest({channel}, 1);
        Components::AnimatorRef animator;
        animator.ClipIndex = Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
        Components::SkeletonRef skeleton;
        skeleton.skeletonId = targetId;
        skeleton.runtimeId = Renderer::SkeletonStore::Instance().CreateRuntime(targetId);
        return world.Create(animator, skeleton).GetHandle();
    }
    // Another character of the pair of `actor`, with a clip of its own, which can name its model.
    ECS::EntityHandle SecondActor(ECS::World& world, ECS::EntityHandle actor, const AssetReference& clipModel = {})
    {
        auto& clips = Renderer::ClipStore::Instance();
        const auto firstClip = clips.Get(world.GetComponent<Components::AnimatorRef>(actor)->ClipIndex);
        auto clip = std::make_shared<AnimationClip>(GUID::Generate(), firstClip->GetPath());
        clip->SetChannelsAndDurationForTest(firstClip->GetChannels(), 1);
        if (!clipModel.guid.IsNull())
            clip->SetSource(clipModel, 0);
        return ActorWithClip(world, actor, clips.RegisterRuntimeClip(clip->GetGUID(), clip));
    }
    // Another character with the model of `actor`, which plays the clip at `clipIndex`.
    ECS::EntityHandle ActorWithClip(ECS::World& world, ECS::EntityHandle actor, int32 clipIndex)
    {
        Components::AnimatorRef animator;
        animator.ClipIndex = clipIndex;
        Components::SkeletonRef skeleton;
        skeleton.skeletonId = world.GetComponent<Components::SkeletonRef>(actor)->skeletonId;
        skeleton.runtimeId = Renderer::SkeletonStore::Instance().CreateRuntime(skeleton.skeletonId);
        return world.Create(animator, skeleton).GetHandle();
    }
    // Resolves the actor's retarget map through the asset manager and verifies it is loaded.
    void LoadRetargetMap(ECS::World& world, ECS::EntityHandle actor)
    {
        const auto* retargeter = world.GetComponent<Components::HumanoidRetargeterComponent>(actor);
        ASSERT_TRUE(retargeter);
        const auto map = assets->LoadAssetAsync(retargeter->Map.ToGuid(), AssetLoadPriority::High).get();
        ASSERT_TRUE(map);
        ASSERT_EQ(map->GetState(), AssetState::Loaded);
    }
    // Gives the actor its clip as an .anim file whose source names the model at `path` with `guid`.
    void PlayAnimFile(ECS::World& world, ECS::EntityHandle actor, const std::string& path, const GUID& guid)
    {
        auto* animator = world.GetComponentForWrite<Components::AnimatorRef>(actor);
        ASSERT_TRUE(animator);
        auto& clips = Renderer::ClipStore::Instance();
        Vector<uint8> bytes;
        ASSERT_TRUE(clips.Get(animator->ClipIndex)->SaveToData(bytes));
        std::string text(bytes.begin(), bytes.end());
        text.insert(1, "\"source\": {\"model\": \"[path=\\\"" + path + "\\\" guid=\\\"" + guid.ToString() +
                           "\\\"]\", \"animationIndex\": 0}, ");
        auto clip = std::make_shared<AnimationClip>(GUID::Generate(), root / "project/walk.anim");
        ASSERT_TRUE(clip->LoadFromData({reinterpret_cast<const uint8*>(text.data()), text.size()}));
        animator->ClipIndex = clips.RegisterRuntimeClip(clip->GetGUID(), clip);
    }
    // The skeleton of Skeleton(path) with one more bone, `Cloth` under the hips, that no humanoid role names. Its
    // places are `scale` times the profile's, and the cloth rests turned by `clothDegrees` about X.
    uint32 TwinSkeleton(const fs::path& path, float scale, float clothDegrees)
    {
        const uint32 id = Skeleton(path);
        Animation::SkeletonData& data = *Renderer::SkeletonStore::Instance().Get(id);
        for (float& value : data.RestTranslation)
            value *= scale;
        const float half = clothDegrees * kRadiansPerDegree / 2.0f;
        data.BoneNames.emplace_back("Cloth");
        data.Parent.push_back(0);
        data.RestTranslation.insert(data.RestTranslation.end(), {0.0f, -0.2f * scale, 0.1f * scale});
        data.RestRotation.insert(data.RestRotation.end(), {std::sin(half), 0.0f, 0.0f, std::cos(half)});
        data.RestScale.insert(data.RestScale.end(), {1.0f, 1.0f, 1.0f});
        const uint32 cloth = data.BoneCount++;
        data.SkinJointCount = data.BoneCount;
        data.JointNodes.push_back(cloth);
        data.BindPose.resize(data.BoneCount * 16);
        data.InverseBind.resize(data.BoneCount * 16);
        for (uint32 k : {0u, 5u, 10u, 15u})
            data.BindPose[cloth * 16 + k] = data.InverseBind[cloth * 16 + k] = 1;
        data.BuildBoneNameLookup();
        return id;
    }
    // A channel of `bone` on `skeleton` with one key at the bone's rest place and no turn.
    static AnimChannel RestKey(const Animation::SkeletonData& skeleton, uint32 bone, AnimPath path)
    {
        AnimChannel channel{};
        channel.boneIndex = bone;
        channel.targetName = skeleton.BoneNames[bone];
        channel.targetNameId = HashStringId(skeleton.BoneNames[bone]);
        channel.path = path;
        AnimKeyframe key{};
        key.rotation[3] = 1.0f;
        for (uint32 k = 0; k < 3; ++k)
            key.translation[k] = skeleton.RestTranslation[bone * 3 + k];
        channel.keys.push_back(key);
        return channel;
    }
    // A clip that keys the hips' place, the spine's place and a 20 degree turn about Z, and the cloth 30 degrees
    // past its rest about X on `skeleton`, whose bones carry the same names at the same numbers as the target's.
    std::shared_ptr<AnimationClip> TwinClip(const Animation::SkeletonData& skeleton, const AssetReference& source)
    {
        auto hips = RestKey(skeleton, 0, AnimPath::Translation);
        auto spinePlace = RestKey(skeleton, 1, AnimPath::Translation);
        auto spineTurn = RestKey(skeleton, 1, AnimPath::Rotation);
        spineTurn.keys[0].rotation[2] = std::sin(10.0f * kRadiansPerDegree);
        spineTurn.keys[0].rotation[3] = std::cos(10.0f * kRadiansPerDegree);
        const uint32 cloth = skeleton.BoneCount - 1;
        auto clothTurn = RestKey(skeleton, cloth, AnimPath::Rotation);
        const float restHalf = std::asin(skeleton.RestRotation[cloth * 4]);
        clothTurn.keys[0].rotation[0] = std::sin(restHalf + 15.0f * kRadiansPerDegree);
        clothTurn.keys[0].rotation[3] = std::cos(restHalf + 15.0f * kRadiansPerDegree);
        auto clip = std::make_shared<AnimationClip>(GUID::Generate(), PathFromUtf8(source.path));
        clip->SetChannelsAndDurationForTest({hips, spinePlace, spineTurn, clothTurn}, 1.0f);
        clip->SetSource(source, 0);
        return clip;
    }
    struct Twin
    {
        ECS::EntityHandle Actor;
        uint32 SourceSkeleton = 0;
        uint32 TargetSkeleton = 0;
        std::shared_ptr<ModelAsset> SourceModel;
        std::shared_ptr<AnimationClip> Clip;
    };
    // The skeleton and model of `source.fbx`.
    struct TwinSource
    {
        float Scale = 1.0f;        // its places, times the profile's
        float ClothDegrees = 0.0f; // its cloth's rest turn about X
        float HipsRaise = 0.0f;    // added to its hips' rest height, as a file with no skin rests them at a first key
        bool PublishRig = true;
        bool Loaded = true; // false: the model is resident and still loads
        bool Resident = true;  // false: the model is listed and not resident
        bool TargetRig = true; // false: the character's model is resident with no humanoid rig
    };
    // A character on `target.fbx` (TwinSkeleton at 1, cloth at rest) that plays TwinClip of `source.fbx`.
    Twin TwinActor(ECS::World& world, const TwinSource& twin)
    {
        const auto source = root / "project/source.fbx";
        const auto target = root / "project/target.fbx";
        std::ofstream(source) << "fixture";
        std::ofstream(target) << "fixture";
        const uint32 sourceId = TwinSkeleton(source, twin.Scale, twin.ClothDegrees);
        Renderer::SkeletonStore::Instance().Get(sourceId)->RestTranslation[1] += twin.HipsRaise;
        const uint32 targetId = TwinSkeleton(target, 1.0f, 0.0f);
        const GUID sourceGuid = assets->ResolveAssetGuid(source);
        auto sourceModel = std::make_shared<ModelAsset>(sourceGuid, source);
        if (twin.Loaded)
            sourceModel->SetMeshesForTest({});
        sourceModel->SetSkeletonIdForTest(sourceId);
        if (twin.Resident)
            assets->RegisterLoadedAsset(sourceGuid, sourceModel);
        if (twin.PublishRig)
            PublishRig(source, sourceId);
        if (twin.TargetRig)
            PublishRig(target, targetId);
        else
        {
            const GUID targetGuid = assets->ResolveAssetGuid(target);
            auto targetModel = std::make_shared<ModelAsset>(targetGuid, target);
            targetModel->SetMeshesForTest({});
            targetModel->SetSkeletonIdForTest(targetId);
            assets->RegisterLoadedAsset(targetGuid, targetModel);
        }
        const auto clip = TwinClip(*Renderer::SkeletonStore::Instance().Get(sourceId),
                                   AssetReference(sourceGuid, AssetType::Model, PathToUtf8(source)));
        return {PlayOn(world, targetId, clip), sourceId, targetId, sourceModel, clip};
    }
    // One animation update and its staged components.
    static void Step(Renderer::AnimationSystem& animation, ECS::World& world)
    {
        animation.Update(world, .016f);
        world.ProcessCommands();
    }
    // An entity on its own runtime of `skeletonId` that plays `clip`.
    ECS::EntityHandle PlayOn(ECS::World& world, uint32 skeletonId, const std::shared_ptr<AnimationClip>& clip)
    {
        Components::AnimatorRef animator;
        animator.ClipIndex = Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
        Components::SkeletonRef skeleton;
        skeleton.skeletonId = skeletonId;
        skeleton.runtimeId = Renderer::SkeletonStore::Instance().CreateRuntime(skeletonId);
        return world.Create(animator, skeleton).GetHandle();
    }
    // The model-space matrices of the runtime of `actor`, 16 floats per bone (the fixture's inverse binds are 1).
    std::vector<float> Pose(ECS::World& world, ECS::EntityHandle actor) const
    {
        const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
        const auto* runtime = skeleton ? Renderer::SkeletonStore::Instance().GetRuntime(skeleton->runtimeId) : nullptr;
        std::vector<float> pose;
        for (size_t i = 0; runtime && i < runtime->CompactSkinMatrices.size(); ++i)
            pose.push_back(runtime->CompactSkinMatrices[i]);
        return pose;
    }
    std::filesystem::path RigFile(const std::string& model) const
    {
        return root / ("project/" + model + ".humanoidrig.json");
    }
    // Writes the published rig of `<model>.fbx` to its rig file, names the file in the model's settings and registers
    // the model loaded on `skeletonId`. Returns the file's GUID.
    GUID NameRigFile(const std::string& model, uint32 skeletonId)
    {
        const auto path = root / ("project/" + model + ".fbx");
        const GUID modelGuid = assets->ResolveAssetGuid(path);
        const auto rig = PublishedRig(modelGuid);
        if (!rig || !rig->SaveToPath(RigFile(model)))
            return {};
        const GUID rigFileGuid = assets->ResolveAssetGuid(RigFile(model));
        if (!assets->GetRegistry().SetMetaValue(path, kModelHumanoidRigMetaKey,
                                                R"([path=")" + model + R"(.humanoidrig.json" guid=")" +
                                                    rigFileGuid.ToString() + R"("])"))
            return {};
        auto asset = std::make_shared<ModelAsset>(modelGuid, path);
        asset->SetMeshesForTest({});
        asset->SetSkeletonIdForTest(skeletonId);
        assets->RegisterLoadedAsset(modelGuid, asset);
        return rigFileGuid;
    }
    void SendRigFileEvent(const std::string& model)
    {
        assets->GetEventDispatcher().DispatchEvent(AssetEvents::AssetReloaded(
            assets->ResolveAssetGuid(RigFile(model)), AssetType::HumanoidRig, RigFile(model)));
    }
    // Saves the rig file of `<model>.fbx` without its chain `kind` and sends the file's event.
    bool SaveRigWithout(const std::string& model, Animation::ChainKind kind)
    {
        Animation::HumanoidRig edited(GUID::Generate(), RigFile(model));
        if (!edited.Load() || std::erase_if(edited.ChainsMutable(), [&](const auto& c) { return c.Kind == kind; }) != 1)
            return false;
        edited.SetAutoGenerated(false);
        if (!edited.SaveToPath(RigFile(model)))
            return false;
        SendRigFileEvent(model);
        return true;
    }
    // The map that the component of `actor` names, as the asset manager holds it now.
    std::shared_ptr<Animation::RetargetMap> MapOf(ECS::World& world, ECS::EntityHandle actor) const
    {
        const auto* component = world.GetComponent<Components::HumanoidRetargeterComponent>(actor);
        return component ? std::dynamic_pointer_cast<Animation::RetargetMap>(assets->GetAsset(component->Map.ToGuid()))
                         : nullptr;
    }
    static bool Pairs(const Animation::RetargetMap& map, Animation::ChainKind kind)
    {
        return std::ranges::any_of(map.ChainMap(), [&](const auto& pairing) { return pairing.Kind == kind; });
    }
    static constexpr float kRadiansPerDegree = 3.14159265f / 180.0f;
};

TEST_F(RuntimeHumanoidProfileTest, ModelPostLoadUsesProjectProfileWithoutEditorMount)
{
    const auto profilePath = Stage(root / "project");
    const auto modelPath = root / "project/model.fbx";
    const auto expected = assets->ResolveAssetGuid(profilePath, "project");
    ASSERT_FALSE(expected.IsNull());
    const auto rig = PublishedRig(Import(modelPath, Skeleton(modelPath)));
    ASSERT_TRUE(rig);
    EXPECT_EQ(rig->ProfileRef(), expected);
    EXPECT_TRUE(rig->AutoGenerated());
}

// A model keeps the rig it works out and publishes it under its derived GUID. A load and a
// second load of the same model write no file: a shipped game writes nothing into its content.
TEST_F(RuntimeHumanoidProfileTest, ModelLoadKeepsItsRigAndWritesNoFile)
{
    Stage(root / "project");
    const auto modelPath = root / "project/model.fbx";
    const uint32 skeleton = Skeleton(modelPath);
    const auto before = Files();
    ModelAsset model(GUID::Generate(), modelPath);
    model.SetSkeletonIdForTest(skeleton);
    {
        AssetManager::ScopedThreadAssetManager context(assets);
        model.PostLoad();
        model.PostLoad();
    }
    EXPECT_EQ(Files(), before) << "a model load wrote a file";
    ASSERT_TRUE(model.GetHumanoidRig());
    EXPECT_EQ(model.GetHumanoidRig()->GetGUID(), ModelAsset::DeriveHumanoidRigGuid(model.GetGUID()));
    EXPECT_EQ(PublishedRig(model.GetGUID()), model.GetHumanoidRig());
    EXPECT_GT(model.GetHumanoidRig()->BoneMap().size(), 0u);
}

// A skinned mesh makes the model a rig candidate when its skeleton has no skin joint table.
TEST_F(RuntimeHumanoidProfileTest, SkinnedMeshWithoutSkinJointsKeepsARig)
{
    Stage(root / "project");
    const auto modelPath = root / "project/model.fbx";
    Mesh mesh;
    mesh.Skinned = true;
    mesh.Vertices.resize(1);
    mesh.Joints0 = {0, 0, 0, 0};
    mesh.Weights0 = {1, 0, 0, 0};
    ModelAsset model(GUID::Generate(), modelPath);
    model.SetMeshesForTest({mesh});
    model.SetSkeletonIdForTest(Skeleton(modelPath, false));
    {
        AssetManager::ScopedThreadAssetManager context(assets);
        model.PostLoad();
    }
    EXPECT_TRUE(model.GetHumanoidRig());
    EXPECT_FALSE(fs::exists(root / "project/model.humanoidrig.json"));
}

// An animation makes the model a rig candidate when it has no skin joint table and no skinned mesh.
TEST_F(RuntimeHumanoidProfileTest, AnimationWithoutSkinJointsKeepsARig)
{
    Stage(root / "project");
    const auto modelPath = root / "project/model.fbx";
    ModelAsset model(GUID::Generate(), modelPath);
    model.SetHasAnimationsForTest(true);
    model.SetSkeletonIdForTest(Skeleton(modelPath, false));
    {
        AssetManager::ScopedThreadAssetManager context(assets);
        model.PostLoad();
    }
    EXPECT_TRUE(model.GetHumanoidRig());
    EXPECT_FALSE(fs::exists(root / "project/model.humanoidrig.json"));
}

TEST_F(RuntimeHumanoidProfileTest, ModelPostLoadRetainsInstalledProfileIdentity)
{
    const auto profilePath = Stage(root / "runtime");
    Mount("editor", root / "runtime");
    const auto expected = assets->ResolveAssetGuid(profilePath, "editor");
    ASSERT_FALSE(expected.IsNull());
    const auto modelPath = root / "project/model.fbx";
    const auto rig = PublishedRig(Import(modelPath, Skeleton(modelPath)));
    ASSERT_TRUE(rig);
    EXPECT_EQ(rig->ProfileRef(), expected);
}

TEST_F(RuntimeHumanoidProfileTest, PackagedManifestRetainsCollectedProfileIdentity)
{
    Stage(root / "runtime");
    Mount("editor", root / "runtime");
    AssetCollector collector(*assets);
    AssetManifest manifest;
    ASSERT_TRUE(collector.CollectRuntimeHumanoidProfile(manifest));
    ASSERT_TRUE(collector.CollectRuntimeHumanoidProfile(manifest));
    ASSERT_EQ(manifest.entries.size(), 1u);
    const auto& entry = manifest.entries.front();
    EXPECT_EQ(PathToUtf8(entry.outputPath), "Assets/SkeletonProfiles/HumanoidStandard.profile.json");
    EXPECT_EQ(entry.type, AssetType::SkeletonProfile);
    const auto packageRoot = root / "export/Assets";
    fs::create_directories((root / "export" / entry.outputPath).parent_path());
    fs::copy_file(entry.sourcePath, root / "export" / entry.outputPath);
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    AssetDatabase::AssetRecord row;
    row.guid = entry.guid;
    row.path = relativeProfile;
    row.type = entry.type;
    ASSERT_TRUE(store.UpsertAsset(row, nullptr));
    ASSERT_TRUE(store.SaveToFile(packageRoot / ".assetmanifest", nullptr));
    EXPECT_FALSE(BuildPlayerEditorSourceDesc(packageRoot, packageRoot));
    AssetManager packaged;
    ASSERT_TRUE(packaged.Initialize());
    ASSERT_TRUE(packaged.RegisterSource(MakePackageMount("project", packageRoot)));
    const auto profile = LoadRuntimeHumanoidProfile(packaged);
    ASSERT_TRUE(profile);
    EXPECT_EQ(profile->GetGUID(), entry.guid);
    ModelAsset model(GUID::Generate(), packageRoot / "model.fbx");
    model.SetSkeletonIdForTest(Skeleton(model.GetPath()));
    {
        AssetManager::ScopedThreadAssetManager context(&packaged);
        model.PostLoad();
    }
    ASSERT_TRUE(model.GetHumanoidRig());
    EXPECT_EQ(model.GetHumanoidRig()->ProfileRef(), entry.guid);
    EXPECT_FALSE(fs::exists(packageRoot / "model.humanoidrig.json"));
    packaged.Shutdown();
}

TEST_F(RuntimeHumanoidProfileTest, InstalledDefaultDoesNotAdoptProjectShadowOrOverwriteAuthoredRig)
{
    Stage(root / "project");
    Stage(root / "runtime");
    Mount("editor", root / "runtime");
    const auto profile = LoadRuntimeHumanoidProfile(*assets);
    ASSERT_TRUE(profile);
    EXPECT_EQ(profile->GetGUID(), assets->ResolveAssetGuid(root / "runtime" / relativeProfile, "editor"));
    // The model's key names an edited rig file; the model publishes the file's values under its
    // derived GUID, and the file keeps its own record.
    const auto modelPath = root / "project/model.fbx";
    std::ofstream(modelPath) << "fixture";
    Animation::HumanoidRig original(GUID(), root / "project/model-edited.humanoidrig.json");
    ASSERT_TRUE(Animation::AutoImportHumanoidRig(
        *Renderer::SkeletonStore::Instance().Get(Skeleton(modelPath)), reference, original));
    original.SetProfileRef(GUID::Generate());
    original.SetAutoGenerated(false);
    ASSERT_TRUE(original.SaveToPath(original.GetPath()));
    // The key holds an asset reference to the file, the form of the model's other keys that name a file.
    const GUID fileGuid = assets->ResolveAssetGuid(original.GetPath());
    ASSERT_FALSE(fileGuid.IsNull());
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        modelPath, kModelHumanoidRigMetaKey,
        R"([path="model-edited.humanoidrig.json" guid=")" + fileGuid.ToString() + R"("])"));
    Vector<uint8> before;
    ASSERT_TRUE(original.SaveToData(before));
    const auto files = Files();
    const GUID modelGuid = Import(modelPath, Skeleton(modelPath));
    EXPECT_EQ(Files(), files);
    const auto published = PublishedRig(modelGuid);
    ASSERT_TRUE(published);
    EXPECT_FALSE(published->AutoGenerated());
    Vector<uint8> actual;
    ASSERT_TRUE(published->SaveToData(actual));
    EXPECT_EQ(actual, before);
    EXPECT_NE(fileGuid, published->GetGUID());
    auto own = std::dynamic_pointer_cast<Animation::HumanoidRig>(
        assets->LoadAssetAsync(fileGuid, AssetLoadPriority::High).get());
    ASSERT_TRUE(own);
    EXPECT_EQ(own->GetGUID(), fileGuid);
    EXPECT_EQ(own->GetState(), AssetState::Loaded);
    // The file moved since the key was written: its GUID still finds it.
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        modelPath, kModelHumanoidRigMetaKey, R"([path="moved-away.humanoidrig.json" guid=")" + fileGuid.ToString() + R"("])"));
    const auto moved = PublishedRig(Import(modelPath, Skeleton(modelPath)));
    ASSERT_TRUE(moved);
    EXPECT_FALSE(moved->AutoGenerated()) << "the edited rig was found by the key's path, not by its GUID";
}

// A model whose key names an edited rig that cannot load has no rig, not its automatic rig. One error names
// the model and the rig, also when the model loads again.
TEST_F(RuntimeHumanoidProfileTest, MissingEditedRigLeavesTheModelWithNoRigAndOneError)
{
    Stage(root / "project");
    const auto modelPath = root / "project/model.fbx";
    std::ofstream(modelPath) << "fixture";
    const GUID missing = GUID::Generate();
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        modelPath, kModelHumanoidRigMetaKey, R"([path="gone.humanoidrig.json" guid=")" + missing.ToString() + R"("])"));
    const GUID modelGuid = GUID::Generate();
    const uint32 skeleton = Skeleton(modelPath);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    for (int load = 0; load < 2; ++load)
    {
        ModelAsset model(modelGuid, modelPath);
        model.SetSkeletonIdForTest(skeleton);
        AssetManager::ScopedThreadAssetManager context(assets);
        model.PostLoad();
        EXPECT_FALSE(model.GetHumanoidRig()) << "the model fell back to its automatic rig";
    }
    Logger::Log::Flush();
    EXPECT_FALSE(PublishedRig(modelGuid));
    EXPECT_EQ(std::ranges::count_if(lines, [&](const std::string& line) {
                  return line.find("model.fbx") != std::string::npos &&
                         line.find("gone.humanoidrig.json") != std::string::npos &&
                         line.find(missing.ToString()) != std::string::npos;
              }),
              1);
}

// A character whose model has no rig is not retargeted: the bootstrap's warning names the model once.
TEST_F(RuntimeHumanoidProfileTest, CharacterOnAModelWithAMissingEditedRigIsNotRetargeted)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world, true, false);
    const auto target = root / "project/target.fbx";
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        target, kModelHumanoidRigMetaKey,
        R"([path="gone.humanoidrig.json" guid=")" + GUID::Generate().ToString() + R"("])"));
    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    ASSERT_TRUE(skeleton);
    auto targetModel = std::make_shared<ModelAsset>(assets->ResolveAssetGuid(target), target);
    targetModel->SetMeshesForTest({});
    targetModel->SetSkeletonIdForTest(skeleton->skeletonId);
    {
        AssetManager::ScopedThreadAssetManager context(assets);
        targetModel->PostLoad();
    }
    assets->RegisterLoadedAsset(targetModel->GetGUID(), targetModel);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    for (int i = 0; i < 4; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();
    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "target rig unresolved"), 1u);
}

// A model that loads again and ends with no rig takes the rig of its earlier load out of the registry. A holder
// of that rig keeps its data. Both settings that leave a model with no rig: Not humanoid, a missing edited rig.
TEST_F(RuntimeHumanoidProfileTest, ModelThatLoadsAgainWithNoRigRetiresItsRig)
{
    Stage(root / "project");
    const std::pair<const char*, std::string> settings[] = {
        {kModelRigKindMetaKey, ModelAssetSettings::RigKindToMeta(ModelRigKind::NotHumanoid)},
        {kModelHumanoidRigMetaKey, R"([path="gone.humanoidrig.json" guid=")" + GUID::Generate().ToString() + R"("])"}};
    for (const auto& [key, value] : settings)
    {
        SCOPED_TRACE(key);
        const auto modelPath = root / "project" / (GUID::Generate().ToString() + ".fbx");
        std::ofstream(modelPath) << "fixture";
        const GUID modelGuid = GUID::Generate();
        const uint32 skeleton = Skeleton(modelPath);
        LoadModel(modelGuid, modelPath, skeleton);
        const auto first = PublishedRig(modelGuid);
        ASSERT_TRUE(first);
        ASSERT_TRUE(assets->GetRegistry().SetMetaValue(modelPath, key, value));
        EXPECT_FALSE(LoadModel(modelGuid, modelPath, skeleton)->GetHumanoidRig());
        EXPECT_FALSE(PublishedRig(modelGuid)) << "the rig of the earlier load is still published";
        EXPECT_FALSE(first->BoneMap().empty()) << "the registry unloaded the rig under its holder";
    }
}

// A model that is unloaded takes its published rig out of the registry. A holder of that rig keeps its data.
TEST_F(RuntimeHumanoidProfileTest, UnloadedModelRetiresItsRig)
{
    Stage(root / "project");
    const auto modelPath = root / "project" / (GUID::Generate().ToString() + ".fbx");
    std::ofstream(modelPath) << "fixture";
    const GUID modelGuid = GUID::Generate();
    assets->RegisterLoadedAsset(modelGuid, LoadModel(modelGuid, modelPath, Skeleton(modelPath)));
    const auto rig = PublishedRig(modelGuid);
    ASSERT_TRUE(rig);
    assets->UnregisterLoadedAsset(modelGuid);
    EXPECT_FALSE(assets->GetAsset(modelGuid)) << "the model is still loaded";
    EXPECT_FALSE(PublishedRig(modelGuid)) << "the unloaded model's rig is still published";
    EXPECT_FALSE(rig->BoneMap().empty()) << "the registry unloaded the rig under its holder";
}

// A source that is unmounted ejects its models in one batch. Each model's published rig goes with it, and a
// holder of that rig keeps its data.
TEST_F(RuntimeHumanoidProfileTest, EjectedModelRetiresItsRig)
{
    Stage(root / "project");
    Mount("ejected", root / "ejected");
    const auto modelPath = root / "ejected" / "model.fbx";
    std::ofstream(modelPath) << "fixture";
    const GUID modelGuid = assets->ResolveAssetGuid(modelPath, "ejected");
    ASSERT_FALSE(modelGuid.IsNull());
    assets->RegisterLoadedAsset(modelGuid, LoadModel(modelGuid, modelPath, Skeleton(modelPath)));
    const auto rig = PublishedRig(modelGuid);
    ASSERT_TRUE(rig);
    bool unmounted = false;
    ASSERT_TRUE(assets->BeginUnregisterSource("ejected", [&unmounted](bool ok) { unmounted = ok; }));
    for (int i = 0; i < 100 && !unmounted; ++i)
        assets->Update();
    ASSERT_TRUE(unmounted) << "the eject did not finish";
    EXPECT_FALSE(assets->GetAsset(modelGuid)) << "the ejected model is still loaded";
    EXPECT_FALSE(PublishedRig(modelGuid)) << "the ejected model's rig is still published";
    EXPECT_FALSE(rig->BoneMap().empty()) << "the eject unloaded the rig under its holder";
}

// A character on a model that loads again as Not humanoid is not retargeted.
TEST_F(RuntimeHumanoidProfileTest, CharacterOnAModelThatLoadsAgainAsNotHumanoidIsNotRetargeted)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world, true, false);
    const auto target = root / "project/target.fbx";
    const GUID targetGuid = assets->ResolveAssetGuid(target);
    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    ASSERT_TRUE(skeleton);
    LoadModel(targetGuid, target, skeleton->skeletonId);
    ASSERT_TRUE(PublishedRig(targetGuid));
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(target, kModelRigKindMetaKey,
                                                   ModelAssetSettings::RigKindToMeta(ModelRigKind::NotHumanoid)));
    assets->RegisterLoadedAsset(targetGuid, LoadModel(targetGuid, target, skeleton->skeletonId));
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    for (int i = 0; i < 4; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();
    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "target rig unresolved"), 1u);
}

// A model reload publishes a new rig under the same derived GUID and sends only the model's event. The
// retarget system drops the rig it holds and takes the new one.
TEST_F(RuntimeHumanoidProfileTest, ModelReloadReplacesTheRigInUse)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    animation.Update(world, .016f);
    world.ProcessCommands();
    ASSERT_NO_FATAL_FAILURE(LoadRetargetMap(world, actor));
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    retarget.Update(world, .016f);
    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    ASSERT_TRUE(skeleton);
    const auto target = root / "project/target.fbx";
    const GUID targetModel = assets->ResolveAssetGuid(target);
    const auto before = PublishedRig(targetModel);
    ASSERT_TRUE(before);
    ASSERT_EQ(Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId), before.get());

    // What the reload does: the model's load publishes a new rig, then the manager sends the model's event.
    PublishRig(target, skeleton->skeletonId);
    const auto after = PublishedRig(targetModel);
    ASSERT_TRUE(after);
    ASSERT_NE(after, before);
    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(targetModel, AssetType::Model, target));
    retarget.Update(world, .016f);
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId), after.get())
        << "the retarget system still uses the rig the reload replaced";
}

// A model load that replaces a rig in the registry sends no event. The retarget system keeps the rig it uses
// alive, and a profile reload moves every character to the rig the registry holds now.
TEST_F(RuntimeHumanoidProfileTest, RigInUseOutlivesItsReplacementUntilAnEvent)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    animation.Update(world, .016f);
    world.ProcessCommands();
    ASSERT_NO_FATAL_FAILURE(LoadRetargetMap(world, actor));
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    retarget.Update(world, .016f);
    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    ASSERT_TRUE(skeleton);
    const auto target = root / "project/target.fbx";
    const GUID targetModel = assets->ResolveAssetGuid(target);
    const std::weak_ptr<Animation::HumanoidRig> inUse = PublishedRig(targetModel);
    ASSERT_FALSE(inUse.expired());
    ASSERT_EQ(Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId), inUse.lock().get());

    PublishRig(target, skeleton->skeletonId);
    ASSERT_FALSE(inUse.expired()) << "the rig in use died under the retarget system";
    retarget.Update(world, .016f);
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId), inUse.lock().get());

    const auto replaced = inUse.lock();
    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(GUID::Generate(), AssetType::SkeletonProfile, "profile.skeletonprofile.json"));
    retarget.Update(world, .016f);
    const auto current = PublishedRig(targetModel);
    ASSERT_TRUE(current);
    ASSERT_NE(current, replaced);
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId), current.get())
        << "a profile reload left the character on the rig the registry replaced";
}

// A rig event that another thread queues while a drain runs waits only for the next drain. The last event of
// each round must not wait for a later event.
TEST_F(RuntimeHumanoidProfileTest, ARigEventQueuedDuringADrainIsDrainedByTheNext)
{
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    constexpr int kRounds = 2000;
    constexpr int kEventsPerRound = 8;
    int lostRounds = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        std::atomic<bool> done{false};
        std::thread events(
            [&retarget, &done]
            {
                for (int i = 0; i < kEventsPerRound; ++i)
                    Renderer::HumanoidRetargetSystemTestAccess::QueueRig(retarget, GUID::Generate());
                done.store(true, std::memory_order_release);
            });
        while (!done.load(std::memory_order_acquire))
            Renderer::HumanoidRetargetSystemTestAccess::DrainEvents(retarget);
        events.join();
        Renderer::HumanoidRetargetSystemTestAccess::DrainEvents(retarget);
        if (Renderer::HumanoidRetargetSystemTestAccess::QueuedRigs(retarget) != 0)
            ++lostRounds;
    }
    EXPECT_EQ(lostRounds, 0) << "a drain after the last event left that event queued";
}

// The event of a model that no character uses leaves every character on its rig and its built node.
TEST_F(RuntimeHumanoidProfileTest, EventOfAnotherModelKeepsTheCharacterOnItsRig)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    animation.Update(world, .016f);
    world.ProcessCommands();
    ASSERT_NO_FATAL_FAILURE(LoadRetargetMap(world, actor));
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    retarget.Update(world, .016f);
    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    ASSERT_TRUE(skeleton);
    const auto* inUse = Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId);
    ASSERT_TRUE(inUse);

    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(GUID::Generate(), AssetType::Model, root / "project/other.fbx"));
    Renderer::HumanoidRetargetSystemTestAccess::DrainEvents(retarget);
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId), inUse)
        << "the event of a model that no character uses dropped the character's rig";
}

// A save of the edited rig file that a model's key names reaches the character on that model.
TEST_F(RuntimeHumanoidProfileTest, EditOfTheEditedRigFileReachesTheCharacter)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    animation.Update(world, .016f);
    world.ProcessCommands();
    ASSERT_NO_FATAL_FAILURE(LoadRetargetMap(world, actor));
    const auto target = root / "project/target.fbx";
    const GUID targetModel = assets->ResolveAssetGuid(target);
    const auto rigFile = root / "project/target.humanoidrig.json";
    ASSERT_TRUE(PublishedRig(targetModel));
    ASSERT_TRUE(PublishedRig(targetModel)->SaveToPath(rigFile));
    const GUID rigFileGuid = assets->ResolveAssetGuid(rigFile);
    ASSERT_FALSE(rigFileGuid.IsNull());
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        target, kModelHumanoidRigMetaKey,
        R"([path="target.humanoidrig.json" guid=")" + rigFileGuid.ToString() + R"("])"));
    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    ASSERT_TRUE(skeleton);
    auto targetAsset = std::make_shared<ModelAsset>(targetModel, target);
    targetAsset->SetMeshesForTest({});
    targetAsset->SetSkeletonIdForTest(skeleton->skeletonId);
    assets->RegisterLoadedAsset(targetModel, targetAsset);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    retarget.Update(world, .016f);
    ASSERT_TRUE(Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId));

    Animation::HumanoidRig edited(GUID::Generate(), rigFile);
    ASSERT_TRUE(edited.Load());
    ASSERT_FALSE(edited.BoneMap().empty());
    edited.BoneMapMutable().front().SourceBoneName = "EditedBone";
    edited.SetAutoGenerated(false);
    ASSERT_TRUE(edited.SaveToPath(rigFile));
    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(rigFileGuid, AssetType::HumanoidRig, rigFile));
    retarget.Update(world, .016f);
    const auto* now = Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId);
    ASSERT_TRUE(now);
    EXPECT_EQ(now->BoneMap().front().SourceBoneName, "EditedBone")
        << "the character still uses the bone map from before the edit";
}

// An edit of an edited rig file reaches a loaded model that no character uses: a character that starts later
// gets the edited bone map.
TEST_F(RuntimeHumanoidProfileTest, EditOfTheEditedRigFileWithNoCharacterReachesALaterCharacter)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    animation.Update(world, .016f);
    world.ProcessCommands();
    ASSERT_NO_FATAL_FAILURE(LoadRetargetMap(world, actor));
    const auto target = root / "project/target.fbx";
    const GUID targetModel = assets->ResolveAssetGuid(target);
    const auto rigFile = root / "project/target.humanoidrig.json";
    ASSERT_TRUE(PublishedRig(targetModel));
    ASSERT_TRUE(PublishedRig(targetModel)->SaveToPath(rigFile));
    const GUID rigFileGuid = assets->ResolveAssetGuid(rigFile);
    ASSERT_FALSE(rigFileGuid.IsNull());
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        target, kModelHumanoidRigMetaKey,
        R"([path="target.humanoidrig.json" guid=")" + rigFileGuid.ToString() + R"("])"));
    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    ASSERT_TRUE(skeleton);
    auto targetAsset = std::make_shared<ModelAsset>(targetModel, target);
    targetAsset->SetMeshesForTest({});
    targetAsset->SetSkeletonIdForTest(skeleton->skeletonId);
    assets->RegisterLoadedAsset(targetModel, targetAsset);
    // A world with no character: the edit reaches the system while no character uses the model.
    ECS::World idle(nullptr);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    retarget.Update(idle, .016f);

    Animation::HumanoidRig edited(GUID::Generate(), rigFile);
    ASSERT_TRUE(edited.Load());
    ASSERT_FALSE(edited.BoneMap().empty());
    edited.BoneMapMutable().front().SourceBoneName = "EditedBone";
    edited.SetAutoGenerated(false);
    ASSERT_TRUE(edited.SaveToPath(rigFile));
    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(rigFileGuid, AssetType::HumanoidRig, rigFile));
    retarget.Update(idle, .016f);

    retarget.Update(world, .016f);
    const auto* now = Renderer::HumanoidRetargetSystemTestAccess::TargetRig(retarget, skeleton->runtimeId);
    ASSERT_TRUE(now);
    EXPECT_EQ(now->BoneMap().front().SourceBoneName, "EditedBone")
        << "a character that starts after the edit uses the bone map from before the edit";
}

// A live rename gives the model a new GUID, and for the rest of the session the loaded model keeps its old
// one. A reference by either GUID finds the rig that the loaded model published.
TEST_F(RuntimeHumanoidProfileTest, RigOfAModelRenamedInTheSessionIsFoundByItsOldAndNewGuid)
{
    Stage(root / "project");
    const auto oldPath = root / "project/walker.fbx";
    std::ofstream(oldPath) << "fixture";
    const GUID oldGuid = assets->ResolveAssetGuid(oldPath);
    ASSERT_FALSE(oldGuid.IsNull());
    const auto model = LoadModel(oldGuid, oldPath, Skeleton(oldPath));
    const std::shared_ptr<const Animation::HumanoidRig> rig = model->GetHumanoidRig();
    ASSERT_TRUE(rig);

    const auto newPath = root / "project/walker_renamed.fbx";
    fs::rename(oldPath, newPath);
    ASSERT_TRUE(assets->RenameAssetPath(oldPath, newPath));
    const GUID newGuid = assets->GetRegistry().ResolveGuid(oldGuid);
    ASSERT_NE(newGuid, oldGuid);
    EXPECT_EQ(ModelAsset::FindPublishedHumanoidRig(*assets, oldGuid), rig)
        << "the old model GUID does not find the rig of the model loaded before the rename";
    EXPECT_EQ(ModelAsset::FindPublishedHumanoidRig(*assets, newGuid), rig)
        << "the new model GUID does not find the rig of the model loaded before the rename";
}

// In a session after the rename the model's record is under its new GUID, and the old GUID redirects to it.
// A reference saved with the old GUID finds the rig that the model publishes in that session.
TEST_F(RuntimeHumanoidProfileTest, RigOfAModelRenamedInAnEarlierSessionIsFoundByTheOldModelGuid)
{
    Stage(root / "project");
    const auto oldPath = root / "project/walker.fbx";
    std::ofstream(oldPath) << "fixture";
    const GUID oldGuid = assets->ResolveAssetGuid(oldPath);
    ASSERT_FALSE(oldGuid.IsNull());
    const auto newPath = root / "project/walker_renamed.fbx";
    fs::rename(oldPath, newPath);
    ASSERT_TRUE(assets->RenameAssetPath(oldPath, newPath));
    ASSERT_TRUE(assets->GetRegistry().SaveToFile({}));
    EngineCore::GetInstance().Shutdown();
    assets = nullptr;
    ASSERT_TRUE(StartEngine());

    auto& registry = assets->GetRegistry();
    const GUID newGuid = assets->ResolveAssetGuid(newPath);
    ASSERT_NE(newGuid, oldGuid);
    ASSERT_EQ(registry.ResolveGuid(oldGuid), newGuid) << "the old GUID's redirect did not outlive the session";
    ASSERT_EQ(registry.ResolveRecordGuid(oldGuid), newGuid) << "the model's record is not under its new GUID";
    const auto model = LoadModel(newGuid, newPath, Skeleton(newPath));
    ASSERT_TRUE(model->GetHumanoidRig());
    EXPECT_EQ(ModelAsset::FindPublishedHumanoidRig(*assets, oldGuid), model->GetHumanoidRig())
        << "the old model GUID does not find the rig of the model under its new GUID";
}

// Play loads the project's models, and a model with a humanoid rig publishes it under the GUID derived from
// the model's. The saved asset database is the file a team commits: the publish leaves it as it was.
TEST_F(RuntimeHumanoidProfileTest, PublishingAModelsRigLeavesTheSavedDatabaseAsItWas)
{
    // An open project has a row for each of its files, the skeleton profile too.
    ASSERT_FALSE(assets->ResolveAssetGuid(Stage(root / "project")).IsNull());
    const auto path = root / "project/walker.fbx";
    std::ofstream(path) << "fixture";
    const GUID modelGuid = assets->ResolveAssetGuid(path);
    ASSERT_FALSE(modelGuid.IsNull());
    auto& registry = assets->GetRegistry();
    ASSERT_TRUE(registry.SaveToFile({}));
    const auto project = registry.ProjectSourcePinned();
    ASSERT_TRUE(project);
    const fs::path dbFile = project->DbFile;
    const std::string savedBefore = ReadFileBytes(dbFile);
    ASSERT_FALSE(savedBefore.empty()) << "no saved database at " << PathToUtf8(dbFile);

    ASSERT_TRUE(LoadModel(modelGuid, path, Skeleton(path))->GetHumanoidRig());
    ASSERT_TRUE(registry.SaveToFile({}));

    EXPECT_EQ(ReadFileBytes(dbFile), savedBefore) << "publishing the model's rig changed the saved database";
}

// A user's choice of a rig file for the model is a change of the project: the save writes it, and the load
// that publishes the chosen rig adds nothing to it.
TEST_F(RuntimeHumanoidProfileTest, ChoosingARigFileForAModelIsSavedAndItsPublishAddsNothing)
{
    Stage(root / "project");
    const auto path = root / "project/walker.fbx";
    std::ofstream(path) << "fixture";
    const GUID modelGuid = assets->ResolveAssetGuid(path);
    ASSERT_FALSE(modelGuid.IsNull());
    const uint32 skeleton = Skeleton(path);
    const auto rigFile = root / "project/walker.humanoidrig.json";
    {
        const auto automatic = LoadModel(modelGuid, path, skeleton)->GetHumanoidRig();
        ASSERT_TRUE(automatic);
        ASSERT_TRUE(automatic->SaveToPath(rigFile));
    }
    const GUID rigFileGuid = assets->ResolveAssetGuid(rigFile);
    ASSERT_FALSE(rigFileGuid.IsNull());
    auto& registry = assets->GetRegistry();
    ASSERT_TRUE(registry.SaveToFile({}));
    const auto project = registry.ProjectSourcePinned();
    ASSERT_TRUE(project);
    const fs::path dbFile = project->DbFile;
    const std::string savedBefore = ReadFileBytes(dbFile);
    ASSERT_FALSE(savedBefore.empty()) << "no saved database at " << PathToUtf8(dbFile);

    const std::string choice = R"([path="walker.humanoidrig.json" guid=")" + rigFileGuid.ToString() + R"("])";
    ASSERT_TRUE(registry.SetMetaValue(path, kModelHumanoidRigMetaKey, choice));
    ASSERT_TRUE(registry.SaveToFile({}));
    const std::string savedChoice = ReadFileBytes(dbFile);
    EXPECT_NE(savedChoice, savedBefore) << "the user's choice of a rig file was not saved";
    EXPECT_NE(savedChoice.find(rigFileGuid.ToString()), std::string::npos)
        << "the saved database does not name the chosen rig file";

    ASSERT_TRUE(LoadModel(modelGuid, path, skeleton)->GetHumanoidRig());
    ASSERT_TRUE(registry.SaveToFile({}));
    EXPECT_EQ(ReadFileBytes(dbFile), savedChoice) << "publishing the chosen rig changed the saved database";
}

// A model with no mirror row resolves to the engine's default mirror, and neither its
// registration nor the resolve writes that default to the project database.
TEST_F(RuntimeHumanoidProfileTest, ResolvingAModelsImportOptionsWritesNothingToTheProjectDatabase)
{
    const auto path = root / "project/walker.fbx";
    std::ofstream(path) << "fixture";
    ASSERT_FALSE(assets->ResolveAssetGuid(path).IsNull());
    auto& registry = assets->GetRegistry();
    ASSERT_TRUE(registry.SaveToFile({}));
    const auto project = registry.ProjectSourcePinned();
    ASSERT_TRUE(project);
    const fs::path dbFile = project->DbFile;
    const std::string savedBefore = ReadFileBytes(dbFile);
    ASSERT_FALSE(savedBefore.empty()) << "no saved database at " << PathToUtf8(dbFile);

    const FbxLoaderOptions options = ResolveFbxLoaderOptions(path);
    ASSERT_TRUE(registry.SaveToFile({}));

    EXPECT_EQ(ReadFileBytes(dbFile), savedBefore) << "resolving the import options changed the saved database";
    std::string row;
    EXPECT_FALSE(registry.TryGetMetaValue(path, FbxLoaderOptions::kMirrorAxesKey, row)) << "stored '" << row << "'";
    EXPECT_TRUE(options.Axis.MirrorAxis[0]);
    EXPECT_FALSE(options.Axis.MirrorAxis[1]);
    EXPECT_FALSE(options.Axis.MirrorAxis[2]);
}

// The manifest of an export of one scene that names the model project/model.fbx.
static AssetManifest ExportSceneNaming(AssetManager& assets, const fs::path& project, const GUID& model)
{
    const fs::path scene = project / "Scenes/Field.scene";
    fs::create_directories(scene.parent_path());
    std::ofstream(scene) << "[scene name=\"Field\" version=1]\n[resource id=\"hero\" path=\"model.fbx\" guid=\""
                         << model.ToString() << "\"]\n";
    EXPECT_FALSE(assets.ResolveAssetGuid(scene).IsNull());
    AssetCollector collector(assets);
    return collector.CollectFromScenes({"Scenes/Field.scene"});
}

// An export ships the edited rig file that the model's key names, also when the model's edges were read
// before the key was set.
TEST_F(RuntimeHumanoidProfileTest, ExportShipsTheEditedRigFileThatTheModelNames)
{
    Stage(root / "project");
    const auto modelPath = root / "project/model.fbx";
    std::ofstream(modelPath) << "fixture";
    const GUID modelGuid = assets->ResolveAssetGuid(modelPath);
    ASSERT_FALSE(modelGuid.IsNull());
    (void)assets->GetRegistry().GetDependencies(modelGuid);
    const auto rigFile = root / "project/model-edited.humanoidrig.json";
    ASSERT_TRUE(Animation::HumanoidRig(GUID::Generate(), rigFile).SaveToPath(rigFile));
    const GUID rigGuid = assets->ResolveAssetGuid(rigFile);
    ASSERT_FALSE(rigGuid.IsNull());
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        modelPath, kModelHumanoidRigMetaKey,
        R"([path="model-edited.humanoidrig.json" guid=")" + rigGuid.ToString() + R"("])"));

    const AssetManifest manifest = ExportSceneNaming(*assets, root / "project", modelGuid);
    EXPECT_TRUE(manifest.ContainsGuid(modelGuid));
    EXPECT_TRUE(manifest.ContainsGuid(rigGuid)) << "the export did not ship the model's edited rig file";
}

// An export of a model whose key names a rig file that is not in the project stops, with one error that names
// the scene, the model, the file and the fix.
TEST_F(RuntimeHumanoidProfileTest, ExportOfAModelWhoseEditedRigIsMissingStopsWithTheChain)
{
    Stage(root / "project");
    const auto modelPath = root / "project/model.fbx";
    std::ofstream(modelPath) << "fixture";
    const GUID modelGuid = assets->ResolveAssetGuid(modelPath);
    ASSERT_FALSE(modelGuid.IsNull());
    const GUID missing = GUID::Generate();
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        modelPath, kModelHumanoidRigMetaKey, R"([path="gone.humanoidrig.json" guid=")" + missing.ToString() + R"("])"));
    const fs::path scene = root / "project/Scenes/Field.scene";
    fs::create_directories(scene.parent_path());
    std::ofstream(scene) << "[scene name=\"Field\" version=1]\n[resource id=\"hero\" path=\"model.fbx\" guid=\""
                         << modelGuid.ToString() << "\"]\n";
    ASSERT_FALSE(assets->ResolveAssetGuid(scene).IsNull());

    AssetCollector collector(*assets);
    AssetManifest manifest;
    std::vector<std::string> warnings;
    std::string error;
    EXPECT_FALSE(collector.CollectGameContent({"Scenes/Field.scene"}, {}, root / "project", manifest, warnings, error));
    const std::string chain = "Scenes/Field.scene -> model.fbx -> gone.humanoidrig.json";
    EXPECT_NE(error.find(chain), std::string::npos) << error;
    EXPECT_NE(error.find("Use automatic rig"), std::string::npos) << error;
    EXPECT_EQ(error.find("gone.humanoidrig.json"), error.rfind("gone.humanoidrig.json")) << error;
}

// A stand-in for the model parser that counts the model files that an edge extraction reads.
class CountingModelParser final : public AssetParser
{
  public:
    AssetType GetAssetType() const override { return AssetType::Model; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".fbx"}; }
    AssetParseResult Parse(const AssetMetadata&, AssetManager&) override { return AssetParseResult(false); }
    std::string GetName() const override { return "CountingModelParser"; }
    bool ExtractDependencies(const GUID&, const AssetMetadata&, DepEdgeSink&) const override
    {
        ++Reads;
        return true;
    }
    mutable std::atomic<int> Reads{0};
};

// An export walk reads a model's edited rig from the key in the asset database. It reads no model file when the
// model's edges are known.
TEST_F(RuntimeHumanoidProfileTest, ExportWalkReadsNoModelFileForTheRigKey)
{
    Stage(root / "project");
    const auto rigFile = root / "project/shared.humanoidrig.json";
    ASSERT_TRUE(Animation::HumanoidRig(GUID::Generate(), rigFile).SaveToPath(rigFile));
    const GUID rigGuid = assets->ResolveAssetGuid(rigFile);
    ASSERT_FALSE(rigGuid.IsNull());
    auto parser = std::make_shared<CountingModelParser>();
    ASSERT_TRUE(assets->GetParserRegistry().RegisterParser(parser, 1000));
    std::ostringstream scene;
    scene << "[scene name=\"Field\" version=1]\n";
    constexpr int kModels = 3;
    for (int i = 0; i < kModels; ++i)
    {
        const std::string name = "model" + std::to_string(i) + ".fbx";
        std::ofstream(root / "project" / name) << "fixture";
        const GUID model = assets->ResolveAssetGuid(root / "project" / name);
        ASSERT_FALSE(model.IsNull());
        ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
            root / "project" / name, kModelHumanoidRigMetaKey,
            R"([path="shared.humanoidrig.json" guid=")" + rigGuid.ToString() + R"("])"));
        (void)assets->GetRegistry().GetDependencies(model);
        scene << "[resource id=\"m" << i << "\" path=\"" << name << "\" guid=\"" << model.ToString() << "\"]\n";
    }
    EXPECT_EQ(parser->Reads.load(), kModels) << "the stand-in parser did not read the models' edges";
    parser->Reads = 0;
    fs::create_directories(root / "project/Scenes");
    std::ofstream(root / "project/Scenes/Field.scene") << scene.str();
    ASSERT_FALSE(assets->ResolveAssetGuid(root / "project/Scenes/Field.scene").IsNull());

    AssetCollector collector(*assets);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Field.scene"});
    assets->GetParserRegistry().UnregisterParser(parser);
    EXPECT_EQ(parser->Reads.load(), 0) << "the export walk read model files again";
    EXPECT_TRUE(manifest.ContainsGuid(rigGuid));
}

// Registers a stand-in file at `file` in the project, as an import does.
static GUID RegisterProjectFile(AssetManager& assets, const fs::path& file, const std::string& text = "fixture")
{
    fs::create_directories(file.parent_path());
    std::ofstream(file) << text;
    return assets.ResolveAssetGuid(file);
}

static void RenameProjectFile(AssetManager& assets, const fs::path& from, const fs::path& to)
{
    fs::rename(from, to);
    ASSERT_TRUE(assets.RenameAssetPath(from, to));
}

constexpr const char* kMapWithoutModels = R"({"version": 1, "chainMap": [], "opStack": []})";

// Writes and registers an authored map at `file` that pairs `source` with `target`.
static GUID RegisterAuthoredMap(AssetManager& assets, const fs::path& file, const GUID& source, const GUID& target)
{
    fs::create_directories(file.parent_path());
    Animation::RetargetMap authored(GUID::Generate(), file);
    authored.SetSourceModelRef(source);
    authored.SetTargetModelRef(target);
    EXPECT_TRUE(authored.SaveToPath(file));
    return assets.ResolveAssetGuid(file);
}

// Exports the game of the scene `Scenes/Field.scene` that names `resources` (path, GUID) through the collection of a
// game export. The project supplies the default UI font.
static AssetManifest ExportGameNaming(AssetManager& assets, const fs::path& project,
                                      const std::vector<std::pair<std::string, GUID>>& resources,
                                      std::vector<std::string>& warnings)
{
    EXPECT_FALSE(RegisterProjectFile(assets, project / GameUIHost::kDefaultFontPath, "TTFDATA").IsNull());
    fs::create_directories(project / "Scenes");
    std::ofstream scene(project / "Scenes/Field.scene");
    scene << "[scene name=\"Field\" version=1]\n";
    for (size_t index = 0; index < resources.size(); ++index)
        scene << "[resource id=\"r" << index << "\" path=\"" << resources[index].first << "\" guid=\""
              << resources[index].second.ToString() << "\"]\n";
    scene.close();
    EXPECT_FALSE(assets.ResolveAssetGuid(project / "Scenes/Field.scene").IsNull());
    AssetCollector collector(assets);
    AssetManifest manifest;
    std::string error;
    EXPECT_TRUE(collector.CollectGameContent({"Scenes/Field.scene"}, {}, project, manifest, warnings, error)) << error;
    return manifest;
}

// The warnings that name `text`.
static std::vector<std::string> WarningsNaming(const std::vector<std::string>& warnings, const std::string& text)
{
    std::vector<std::string> naming;
    for (const std::string& warning : warnings)
        if (warning.find(text) != std::string::npos)
            naming.push_back(warning);
    return naming;
}

// An export of a character that plays a clip of another model ships the map that its author wrote for the pair. The
// game finds the map by its two models, so no edge of the scene, a model or the clip names it.
TEST_F(RuntimeHumanoidProfileTest, ExportShipsTheAuthoredMapOfAPairThatItShips)
{
    Stage(root / "project");
    const GUID sourceGuid = RegisterProjectFile(*assets, root / "project/Source.fbx");
    const GUID targetGuid = RegisterProjectFile(*assets, root / "project/Target.fbx");
    ASSERT_FALSE(sourceGuid.IsNull());
    ASSERT_FALSE(targetGuid.IsNull());
    AnimationClip clip(GUID::Generate(), root / "project/Walk.anim");
    clip.SetSource(AssetReference(sourceGuid, AssetType::Model, "Source.fbx"), 0);
    ASSERT_TRUE(clip.SaveToPath(root / "project/Walk.anim"));
    const GUID clipGuid = assets->ResolveAssetGuid(root / "project/Walk.anim");
    ASSERT_FALSE(clipGuid.IsNull());
    const GUID mapGuid =
        RegisterAuthoredMap(*assets, root / "project/Source_to_Target.retargetmap.json", sourceGuid, targetGuid);
    ASSERT_FALSE(mapGuid.IsNull());

    std::vector<std::string> warnings;
    const AssetManifest manifest = ExportGameNaming(
        *assets, root / "project", {{"Target.fbx", targetGuid}, {"Walk.anim", clipGuid}, {"Source.fbx", sourceGuid}},
        warnings);
    EXPECT_TRUE(manifest.ContainsGuid(targetGuid));
    EXPECT_TRUE(manifest.ContainsGuid(clipGuid));
    EXPECT_TRUE(manifest.ContainsGuid(sourceGuid)) << "the export did not ship the model that the clip names";
    EXPECT_TRUE(manifest.ContainsGuid(mapGuid)) << "the export did not ship the authored map of the pair";
    EXPECT_TRUE(WarningsNaming(warnings, "Retarget map").empty());
}

// An export ships a map only when its two models ship. A map whose target ships and whose source does not gets one
// warning; a map whose target does not ship gets none. The file's name and folder decide nothing.
TEST_F(RuntimeHumanoidProfileTest, ExportShipsOnlyTheMapsWhoseTwoModelsShip)
{
    Stage(root / "project");
    const fs::path project = root / "project";
    const GUID knight = RegisterProjectFile(*assets, project / "Characters/Knight.fbx");
    const GUID wolf = RegisterProjectFile(*assets, project / "Characters/Wolf.fbx");
    const GUID mage = RegisterProjectFile(*assets, project / "Rigs/Mage.fbx");
    ASSERT_FALSE(knight.IsNull() || wolf.IsNull() || mage.IsNull());
    const GUID shipped = RegisterAuthoredMap(*assets, project / "Rigs/Tuned.retargetmap.json", wolf, knight);
    const GUID noSource =
        RegisterAuthoredMap(*assets, project / "Characters/Mage_to_Knight.retargetmap.json", mage, knight);
    const GUID noTarget = RegisterAuthoredMap(*assets, project / "Rigs/Knight_to_Mage.retargetmap.json", knight, mage);
    ASSERT_FALSE(shipped.IsNull() || noSource.IsNull() || noTarget.IsNull());

    std::vector<std::string> warnings;
    const AssetManifest manifest = ExportGameNaming(
        *assets, project, {{"Characters/Knight.fbx", knight}, {"Characters/Wolf.fbx", wolf}}, warnings);
    EXPECT_TRUE(manifest.ContainsGuid(shipped)) << "the export did not ship the map of two shipped models";
    EXPECT_FALSE(manifest.ContainsGuid(noSource)) << "the export shipped a map whose source model does not ship";
    EXPECT_FALSE(manifest.ContainsGuid(noTarget)) << "the export shipped a map whose target model does not ship";
    EXPECT_FALSE(manifest.ContainsGuid(mage));
    EXPECT_EQ(WarningsNaming(warnings, "Retarget map"),
              std::vector<std::string>{
                  "Retarget map 'Characters/Mage_to_Knight.retargetmap.json' does not ship: its source model "
                  "'Rigs/Mage.fbx' is not in the export. A character of 'Characters/Knight.fbx' that plays a clip of "
                  "'Rigs/Mage.fbx' plays it with no retarget. Add the source model to a shipped scene."});
}

// The map's file and the scene still have the names and the GUIDs from before the renames.
TEST_F(RuntimeHumanoidProfileTest, ExportShipsTheMapOfRenamedModels)
{
    Stage(root / "project");
    const fs::path project = root / "project";
    const GUID knight = RegisterProjectFile(*assets, project / "Knight.fbx");
    const GUID wolf = RegisterProjectFile(*assets, project / "Wolf.fbx");
    const GUID map = RegisterAuthoredMap(*assets, project / "Walk.retargetmap.json", wolf, knight);
    ASSERT_NO_FATAL_FAILURE(RenameProjectFile(*assets, project / "Knight.fbx", project / "Hero.fbx"));
    ASSERT_NO_FATAL_FAILURE(RenameProjectFile(*assets, project / "Wolf.fbx", project / "Beast.fbx"));
    ASSERT_NE(assets->GetRegistry().ResolveGuid(wolf), wolf) << "premise: a rename gives a new GUID";

    std::vector<std::string> warnings;
    const AssetManifest manifest =
        ExportGameNaming(*assets, project, {{"Knight.fbx", knight}, {"Wolf.fbx", wolf}}, warnings);
    EXPECT_TRUE(manifest.ContainsGuid(map)) << "the packed game has no map for the pair";
    EXPECT_TRUE(WarningsNaming(warnings, "Retarget map").empty()) << ::testing::PrintToString(warnings);
}

// An export ships only the map that the game uses when two maps name one pair, and names both in one warning. A map
// that names no models gets one warning too.
TEST_F(RuntimeHumanoidProfileTest, ExportShipsOneOfTwoMapsOfAPairWithAWarning)
{
    Stage(root / "project");
    const fs::path project = root / "project";
    const GUID knight = RegisterProjectFile(*assets, project / "Knight.fbx");
    const GUID wolf = RegisterProjectFile(*assets, project / "Wolf.fbx");
    const GUID second = RegisterAuthoredMap(*assets, project / "Maps/Walk 1.retargetmap.json", wolf, knight);
    const GUID first = RegisterAuthoredMap(*assets, project / "Maps/Walk.retargetmap.json", wolf, knight);
    const GUID empty = RegisterAuthoredMap(*assets, project / "Maps/Empty.retargetmap.json", GUID(), GUID());

    std::vector<std::string> warnings;
    const AssetManifest manifest =
        ExportGameNaming(*assets, project, {{"Knight.fbx", knight}, {"Wolf.fbx", wolf}}, warnings);
    EXPECT_TRUE(manifest.ContainsGuid(first));
    EXPECT_FALSE(manifest.ContainsGuid(second));
    EXPECT_FALSE(manifest.ContainsGuid(empty));
    EXPECT_EQ(WarningsNaming(warnings, "Retarget map"),
              (std::vector<std::string>{
                  "Retarget map 'Maps/Empty.retargetmap.json' does not ship: it does not load or does not name its two "
                  "models. Correct it, or delete it.",
                  "Retarget map 'Maps/Walk 1.retargetmap.json' does not ship: 'Maps/Walk.retargetmap.json' names the "
                  "same two models, and a character with no map of its own uses that one. Delete the first one, or name "
                  "it in a HumanoidRetargeterComponent of a shipped scene."}));
}

// A character of the scene has the second map as its own one.
TEST_F(RuntimeHumanoidProfileTest, ExportShipsTheSecondMapThatASceneNamesWithoutAWarning)
{
    Stage(root / "project");
    const fs::path project = root / "project";
    const GUID knight = RegisterProjectFile(*assets, project / "Knight.fbx");
    const GUID wolf = RegisterProjectFile(*assets, project / "Wolf.fbx");
    const GUID own = RegisterAuthoredMap(*assets, project / "Walk 1.retargetmap.json", wolf, knight);
    const GUID first = RegisterAuthoredMap(*assets, project / "Walk.retargetmap.json", wolf, knight);

    std::vector<std::string> warnings;
    const AssetManifest manifest = ExportGameNaming(
        *assets, project, {{"Knight.fbx", knight}, {"Wolf.fbx", wolf}, {"Walk 1.retargetmap.json", own}}, warnings);
    EXPECT_TRUE(manifest.ContainsGuid(own));
    EXPECT_TRUE(manifest.ContainsGuid(first)) << "the characters with no map of their own";
    EXPECT_TRUE(WarningsNaming(warnings, "Retarget map").empty()) << ::testing::PrintToString(warnings);
}

// A map whose own rule is Never stays out of the export with one warning: no shipped asset names the map, so the
// rule is no error.
TEST_F(RuntimeHumanoidProfileTest, ExportKeepsAMapSetToNeverShipOutWithAWarning)
{
    Stage(root / "project");
    const fs::path project = root / "project";
    const GUID sourceGuid = RegisterProjectFile(*assets, project / "Source.fbx");
    const GUID targetGuid = RegisterProjectFile(*assets, project / "Target.fbx");
    const fs::path mapPath = project / "Source_to_Target.retargetmap.json";
    const GUID mapGuid = RegisterAuthoredMap(*assets, mapPath, sourceGuid, targetGuid);
    ASSERT_FALSE(sourceGuid.IsNull() || targetGuid.IsNull() || mapGuid.IsNull());
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(mapPath, std::string(ShipRules::kAssetMetaKey), "never"));

    std::vector<std::string> warnings;
    const AssetManifest manifest =
        ExportGameNaming(*assets, project, {{"Target.fbx", targetGuid}, {"Source.fbx", sourceGuid}}, warnings);
    EXPECT_TRUE(manifest.ContainsGuid(sourceGuid));
    EXPECT_TRUE(manifest.ContainsGuid(targetGuid));
    EXPECT_FALSE(manifest.ContainsGuid(mapGuid)) << "the export shipped a map set to Never ship";
    EXPECT_EQ(WarningsNaming(warnings, "Retarget map"),
              std::vector<std::string>{
                  "Retarget map 'Source_to_Target.retargetmap.json' does not ship: Source_to_Target.retargetmap.json "
                  "is set to Never ship (from its own rule). A character of 'Target.fbx' that plays a clip of "
                  "'Source.fbx' uses a map that the engine builds."});
}

// A rig key that is not an asset reference gets one warning that names the model and the key. A model
// without the key gets none.
TEST_F(RuntimeHumanoidProfileTest, BareNameRigKeyWarnsOnceAndKeepsTheAutomaticRig)
{
    Stage(root / "project");
    const auto modelPath = root / "project/model.fbx";
    const auto plainPath = root / "project/plain.fbx";
    std::ofstream(modelPath) << "fixture";
    std::ofstream(plainPath) << "fixture";
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(modelPath, kModelHumanoidRigMetaKey, "model-edited.humanoidrig.json"));
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    Logger::Log::Info("capture control");
    const GUID modelGuid = Import(modelPath, Skeleton(modelPath));
    Import(plainPath, Skeleton(plainPath));
    // The Model Inspector reads the settings at each refresh: that adds no warning.
    EXPECT_FALSE(ModelAssetSettings::Load(assets->GetRegistry(), modelPath).UnreadableHumanoidRigValue.empty());
    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "capture control"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "is not an asset reference with a GUID"), 1u);
    const std::string key(kModelHumanoidRigMetaKey);
    EXPECT_EQ(std::ranges::count_if(lines, [&](const std::string& line) {
                  return line.find("model.fbx") != std::string::npos && line.find(key) != std::string::npos &&
                         line.find("model-edited.humanoidrig.json") != std::string::npos;
              }),
              1);
    const auto published = PublishedRig(modelGuid);
    ASSERT_TRUE(published);
    EXPECT_TRUE(published->AutoGenerated());
}

TEST_F(RuntimeHumanoidProfileTest, AnimationFailureIsBoundedAndProfileCreationRearmsBootstrap)
{
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    Logger::Log::Info("capture control");
    for (int i = 0; i < 8; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "capture control"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "profile unavailable"), 1u);
    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    assets->GetEventDispatcher().DispatchEvent(AssetEvents::AssetModified(
        GUID::Generate(), AssetType::Texture, "unrelated.png"));
    system.Update(world, .016f);
    world.ProcessCommands();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "profile unavailable"), 1u);
    const auto profilePath = root / "project" / relativeProfile;
    auto write = assets->ExpectWrite(profilePath);
    Stage(root / "project");
    write.Report(profilePath);
    const auto snapshot = world.SerializeWorld();
    system.Update(world, .016f);
    world.ProcessCommands();
    Logger::Log::Flush();
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor))
        << TestLog::FirstLineContaining(lines, "unresolved") << TestLog::FirstLineContaining(lines, "failed");
    // Play snapshots remove auto-added components. Success must not be cached per pair.
    world.DeserializeWorld(snapshot);
    ASSERT_TRUE(world.IsValid(actor));
    ASSERT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    system.Update(world, .016f);
    world.ProcessCommands();
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
}

TEST_F(RuntimeHumanoidProfileTest, MountChangeRearmsFailedPair)
{
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    system.Update(world, .016f);
    world.ProcessCommands();
    Stage(root / "runtime");
    Mount("editor", root / "runtime");
    system.Update(world, .016f);
    world.ProcessCommands();
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
}
TEST_F(RuntimeHumanoidProfileTest, WorldResetRearmsFailedPairWithoutAssetEvent)
{
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const auto snapshot = world.SerializeWorld();
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    system.Update(world, .016f);
    world.ProcessCommands();
    Stage(root / "project");
    world.DeserializeWorld(snapshot);
    ASSERT_TRUE(world.IsValid(actor));
    system.Update(world, .016f);
    world.ProcessCommands();
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
}

// A headless host runs the engine's schedule with no render services: the system
// samples every animated skeleton on the CPU instead of reaching for the GPU store.
TEST_F(RuntimeHumanoidProfileTest, AnimationSamplesOnTheCpuWithoutRenderServices)
{
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    Renderer::AnimationSystem system(nullptr);
    for (int i = 0; i < 2; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    ASSERT_NE(skeleton, nullptr);
    const auto* runtime = Renderer::SkeletonStore::Instance().GetRuntime(skeleton->runtimeId);
    ASSERT_NE(runtime, nullptr);
    EXPECT_FALSE(runtime->CompactSkinMatrices.empty());
}

TEST_F(RuntimeHumanoidProfileTest, MissingRuntimeProfileCannotEnterExportManifest)
{
    AssetCollector collector(*assets);
    AssetManifest manifest;
    EXPECT_FALSE(collector.CollectRuntimeHumanoidProfile(manifest));
    EXPECT_TRUE(manifest.entries.empty());
}

TEST_F(RuntimeHumanoidProfileTest, MissingSourceRigIsBoundedAndReportedRepairRearms)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    // The source model publishes no rig until it loads again.
    const auto actor = Actor(world, false);
    const auto source = root / "project/source.fbx";
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    for (int i = 0; i < 4; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();
    const auto failures = TestLog::CountLinesContaining(lines, "source rig unresolved");
    ASSERT_GT(failures, 0u);
    for (int i = 0; i < 8; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "source rig unresolved"), failures);
    PublishRig(source, Skeleton(source));
    auto write = assets->ExpectWrite(source);
    std::ofstream(source) << "fixture, saved again";
    write.Report(source);
    system.Update(world, .016f);
    world.ProcessCommands();
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
}

TEST_F(RuntimeHumanoidProfileTest, AnotherWorldRearmsSameSkeletonAndClipPair)
{
    ECS::World first(nullptr);
    const auto actor = Actor(first);
    ECS::World next(nullptr);
    const auto nextActor = next.Create(
                                   *first.GetComponent<Components::AnimatorRef>(actor),
                                   *first.GetComponent<Components::SkeletonRef>(actor))
                               .GetHandle();
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    system.Update(first, .016f);
    first.ProcessCommands();
    Stage(root / "project");
    system.Update(next, .016f);
    next.ProcessCommands();
    EXPECT_TRUE(next.HasComponent<Components::HumanoidRetargeterComponent>(nextActor));
}

TEST_F(RuntimeHumanoidProfileTest, ExportRejectsProjectProfileCollisionWithoutOverwritingItsEntry)
{
    const auto authoredPath = Stage(root / "project");
    const auto authoredGuid = assets->ResolveAssetGuid(authoredPath, "project");
    Stage(root / "runtime");
    Mount("editor", root / "runtime");
    // The project's asset root ships Always, so the export ships the authored profile without a scene.
    ASSERT_TRUE(assets->GetRegistry().SetSourceFolderShipRule(kAssetSourceAliasProject, "", "always"));
    AssetCollector collector(*assets);
    AssetManifest manifest;
    std::vector<std::string> warnings;
    std::string error;
    EXPECT_FALSE(collector.CollectGameContent({}, {}, root / "project", manifest, warnings, error));
    EXPECT_EQ(error, "Runtime humanoid profile is missing or conflicts with project content; see the asset "
                     "collection log");
    ASSERT_EQ(manifest.entries.size(), 1u);
    EXPECT_EQ(manifest.entries.front().guid, authoredGuid);
    EXPECT_TRUE(std::filesystem::equivalent(manifest.entries.front().sourcePath, authoredPath));
}

TEST_F(RuntimeHumanoidProfileTest, ColdProfileDoesNotParkTheOnlyModelWorker)
{
    const auto profilePath = Stage(root / "runtime");
    auto pool = std::make_unique<JobSystem::WorkStealingThreadPool>(1);
    auto readQueue = std::make_unique<FileSystem::FileReadQueue>(*pool);
    auto workerAssets = std::make_unique<AssetManager>();
    ASSERT_TRUE(workerAssets->Initialize(readQueue.get()));
    AssetSourceDesc source;
    source.Alias = "editor";
    source.Root = root / "runtime";
    source.RequiresScan = false;
    source.RegisterFileWatcher = false;
    ASSERT_TRUE(workerAssets->RegisterSource(source));
    const auto profileGuid = workerAssets->ResolveAssetGuid(profilePath, "editor");
    ASSERT_FALSE(profileGuid.IsNull());
    ASSERT_FALSE(workerAssets->GetAsset(profileGuid));
    const auto modelPath = root / "runtime/model.fbx";
    auto model = std::make_shared<ModelAsset>(GUID::Generate(), modelPath);
    model->SetSkeletonIdForTest(Skeleton(modelPath));
    auto completed = std::make_shared<std::promise<void>>();
    auto completion = completed->get_future();
    auto task = pool->Submit([model, manager = workerAssets.get(), completed]()
                             {
        AssetManager::ScopedThreadAssetManager context(manager);
        model->PostLoad();
        completed->set_value(); }, JobSystem::JobPriority::Background);
    // An external future wait cannot run queued jobs and mask pool starvation.
    const auto result = completion.wait_for(std::chrono::seconds(5));
    if (result != std::future_status::ready)
    {
        // Keep the blocked worker's captures alive on a failing implementation;
        // joining the wedged pool would hide the assertion behind a hung test.
        (void)workerAssets.release();
        (void)readQueue.release();
        (void)pool.release();
    }
    ASSERT_EQ(result, std::future_status::ready)
        << "model PostLoad parked the only decoder while waiting for its profile decode";
    ASSERT_TRUE(model->GetHumanoidRig());
    EXPECT_EQ(model->GetHumanoidRig()->ProfileRef(), profileGuid);
    workerAssets->Shutdown();
}

// The bootstrap asks each model for its rig and builds the retarget map in memory: a cross-model retarget
// plays with no rig file and no map file on disk, also when the two rigs share no bone name.
TEST_F(RuntimeHumanoidProfileTest, CrossModelRetargetPlaysAndWritesNoFile)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);

    // Second pair: source uses mixamorig: bone names, target uses plain names (zero shared bone names).
    const auto mixamoSource = root / "project/mixamo_source.fbx";
    const auto plainTarget = root / "project/plain_target.fbx";
    std::ofstream(mixamoSource) << "fixture";
    std::ofstream(plainTarget) << "fixture";
    const uint32 mixamoSrcId = Skeleton(mixamoSource, true, "mixamorig:");
    const uint32 plainTgtId = Skeleton(plainTarget, true);
    const GUID mixamoSrcGuid = assets->ResolveAssetGuid(mixamoSource);
    const GUID plainTgtGuid = assets->ResolveAssetGuid(plainTarget);
    auto mixamoModel = std::make_shared<ModelAsset>(mixamoSrcGuid, mixamoSource);
    mixamoModel->SetMeshesForTest({});
    mixamoModel->SetSkeletonIdForTest(mixamoSrcId);
    assets->RegisterLoadedAsset(mixamoSrcGuid, mixamoModel);
    PublishRig(mixamoSource, mixamoSrcId);
    PublishRig(plainTarget, plainTgtId);
    auto clip = std::make_shared<AnimationClip>(GUID::Generate(), mixamoSource);
    AnimChannel spine{};
    spine.boneIndex = 1;
    spine.targetName = "mixamorig:Spine";
    spine.targetNameId = HashStringId("mixamorig:Spine");
    spine.path = AnimPath::Rotation;
    AnimKeyframe key{};
    key.rotation[2] = 0.70710678f;
    key.rotation[3] = 0.70710678f;
    spine.keys.push_back(key);
    clip->SetChannelsAndDurationForTest({spine}, 1.0f);
    clip->SetSource(AssetReference(mixamoSrcGuid, AssetType::Model, PathToUtf8(mixamoSource)), 0);
    Components::AnimatorRef noSharedAnim;
    noSharedAnim.ClipIndex = Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
    Components::SkeletonRef noSharedSkel;
    noSharedSkel.skeletonId = plainTgtId;
    noSharedSkel.runtimeId = Renderer::SkeletonStore::Instance().CreateRuntime(plainTgtId);
    const auto noSharedActor = world.Create(noSharedAnim, noSharedSkel).GetHandle();

    const auto filesBefore = Files();
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    animation.Update(world, .016f);
    world.ProcessCommands();
    retarget.Update(world, .016f);

    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(noSharedActor));
    const auto* retargeter = world.GetComponent<Components::HumanoidRetargeterComponent>(noSharedActor);
    ASSERT_NE(retargeter, nullptr);
    const auto map = std::dynamic_pointer_cast<Animation::RetargetMap>(assets->GetAsset(retargeter->Map.ToGuid()));
    ASSERT_TRUE(map) << "retarget map should be resident in memory without writing a file";
    EXPECT_EQ(map->GetState(), AssetState::Loaded);
    EXPECT_EQ(map->SourceModelRef(), mixamoSrcGuid);
    EXPECT_EQ(map->TargetModelRef(), plainTgtGuid);

    const auto* runtime = Renderer::SkeletonStore::Instance().GetRuntime(noSharedSkel.runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 32u);
    float maxSpineDelta = 0.0f;
    for (size_t elementIndex = 0; elementIndex < 16; ++elementIndex)
    {
        const float identity = (elementIndex == 0 || elementIndex == 5 || elementIndex == 10 || elementIndex == 15) ? 1.0f : 0.0f;
        maxSpineDelta = std::max(maxSpineDelta, std::abs(runtime->CompactSkinMatrices[16 + elementIndex] - identity));
    }
    EXPECT_GT(maxSpineDelta, 0.2f) << "zero-shared-name cross-model clip did not drive the target skeleton";
    EXPECT_EQ(Files(), filesBefore) << "cross-model retarget wrote a file under the project root";
}

// Mounts the archive `archiveFile` alone at `contentRoot`, as a shipped run's start does, for the scope.
class ScopedShippedContent
{
public:
    ScopedShippedContent(const fs::path& archiveFile, const fs::path& contentRoot)
    {
        FileSystem::ContentSources sources;
        std::string error;
        EXPECT_TRUE(sources.AddArchive(archiveFile, contentRoot, error)) << error;
        FileSystem::MountContent(std::move(sources));
    }
    ~ScopedShippedContent() { FileSystem::MountContent({}); }
};

// In a shipped game's read-only package, a clip whose rig shares no bone name with the target character
// retargets in memory, writes no file, adds no registry record, and logs no warning or error.
TEST_F(RuntimeHumanoidProfileTest, PackagedPairRetargetsAndWritesNothing)
{
    EngineCore::GetInstance().Shutdown();
    assets = nullptr;

    const auto exportRoot = root / "export";
    const auto packageRoot = exportRoot / "Assets";
    const auto profileDst = packageRoot / relativeProfile;
    const auto sourcePath = packageRoot / "Characters/Source.fbx";
    const auto targetPath = packageRoot / "Characters/Target.fbx";
    fs::create_directories(profileDst.parent_path());
    fs::create_directories(sourcePath.parent_path());
    fs::copy_file(reference.GetPath(), profileDst);
    std::ofstream(sourcePath) << "model";
    std::ofstream(targetPath) << "model";

    const GUID profileGuid = GUID::Generate();
    const GUID sourceGuid = GUID::Generate();
    const GUID targetGuid = GUID::Generate();
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    for (const auto& [guid, relativePath, type] : std::vector<std::tuple<GUID, std::string, AssetType>>{
             {profileGuid, relativeProfile, AssetType::SkeletonProfile},
             {sourceGuid, "Characters/Source.fbx", AssetType::Model},
             {targetGuid, "Characters/Target.fbx", AssetType::Model},
         })
    {
        AssetDatabase::AssetRecord row;
        row.guid = guid;
        row.path = relativePath;
        row.type = type;
        ASSERT_TRUE(store.UpsertAsset(row, nullptr));
    }
    ASSERT_TRUE(store.SaveToFile(packageRoot / ".assetmanifest", nullptr));
    // The game reads its content from a packed file that holds no map, so the pair asks the registry for no file.
    FileSystem::ContentArchiveWriter writer;
    std::string error;
    const std::string modelEntry = "Assets/Characters/Target.fbx";
    ASSERT_TRUE(writer.AddFilesUnder(exportRoot, std::span(&modelEntry, 1), error)) << error;
    ASSERT_TRUE(writer.Write(exportRoot / FileSystem::kContentArchiveFileName, error)) << error;

    ScriptsConfig scripts;
    scripts.disableClr = true;
    scripts.enableHotReload = false;
    scripts.enableAutoProjectGeneration = false;
    auto& engine = EngineCore::GetInstance();
    engine.SetScriptsConfig(scripts);
    ApplicationConfig config;
    config.WorkspaceDirectory = PathToUtf8(exportRoot);
    config.AssetDirectory = "Assets";
    ASSERT_TRUE(engine.Initialize(config));
    assets = &engine.GetAssetManager();
    const ScopedShippedContent content(exportRoot / FileSystem::kContentArchiveFileName, exportRoot);

    const uint32 srcSkelId = Skeleton(sourcePath, true, "mixamorig:");
    const uint32 tgtSkelId = Skeleton(targetPath, true);
    auto srcModel = LoadModel(sourceGuid, sourcePath, srcSkelId);
    auto tgtModel = LoadModel(targetGuid, targetPath, tgtSkelId);
    ASSERT_TRUE(srcModel->GetHumanoidRig());
    ASSERT_TRUE(tgtModel->GetHumanoidRig());
    assets->RegisterLoadedAsset(sourceGuid, srcModel);
    assets->RegisterLoadedAsset(targetGuid, tgtModel);

    auto clip = std::make_shared<AnimationClip>(GUID::Generate(), sourcePath);
    AnimChannel spine{};
    spine.boneIndex = 1;
    spine.targetName = "mixamorig:Spine";
    spine.targetNameId = HashStringId("mixamorig:Spine");
    spine.path = AnimPath::Rotation;
    AnimKeyframe key{};
    key.rotation[2] = 0.70710678f;
    key.rotation[3] = 0.70710678f;
    spine.keys.push_back(key);
    clip->SetChannelsAndDurationForTest({spine}, 1.0f);
    clip->SetSource(AssetReference(sourceGuid, AssetType::Model, "Characters/Source.fbx"), 0);

    ECS::World world(nullptr);
    Components::AnimatorRef anim;
    anim.ClipIndex = Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
    Components::SkeletonRef skel;
    skel.skeletonId = tgtSkelId;
    skel.runtimeId = Renderer::SkeletonStore::Instance().CreateRuntime(tgtSkelId);
    const auto actor = world.Create(anim, skel).GetHandle();

    const auto filesBefore = FilesUnder(exportRoot);
    const size_t recordsBefore = assets->GetRegistry().GetAssetCount();
    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    animation.Update(world, .016f);
    world.ProcessCommands();
    retarget.Update(world, .016f);
    Logger::Log::Flush();

    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    const auto* runtime = Renderer::SkeletonStore::Instance().GetRuntime(skel.runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 32u);
    float maxSpineDelta = 0.0f;
    for (size_t elementIndex = 0; elementIndex < 16; ++elementIndex)
    {
        const float identity = (elementIndex == 0 || elementIndex == 5 || elementIndex == 10 || elementIndex == 15) ? 1.0f : 0.0f;
        maxSpineDelta = std::max(maxSpineDelta, std::abs(runtime->CompactSkinMatrices[16 + elementIndex] - identity));
    }
    EXPECT_GT(maxSpineDelta, 0.2f) << "packaged pair did not retarget onto target skeleton";
    EXPECT_EQ(FilesUnder(exportRoot), filesBefore) << "packaged retarget wrote a file";
    EXPECT_EQ(assets->GetRegistry().GetAssetCount(), recordsBefore) << "packaged retarget mutated the registry";
    EXPECT_TRUE(warnings.empty()) << (warnings.empty() ? "" : warnings.front());
}

// Updates `system` until `done` holds, for at most 10 s. The map files load on the job system, and the auto-bootstrap
// asks for them again on each update until the loads end.
bool UpdateUntil(Renderer::AnimationSystem& system, ECS::World& world, const std::function<bool()>& done)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do
    {
        system.Update(world, .016f);
        world.ProcessCommands();
        if (done())
            return true;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

// The map that `system` gives to `actor`; null when it gives none in 10 s.
GUID MapGivenBy(Renderer::AnimationSystem& system, ECS::World& world, ECS::EntityHandle actor)
{
    if (!UpdateUntil(system, world,
                     [&] { return world.HasComponent<Components::HumanoidRetargeterComponent>(actor); }))
        return {};
    return world.GetComponent<Components::HumanoidRetargeterComponent>(actor)->Map.ToGuid();
}

// A character uses the map file that names its two models. The file's name and folder decide nothing.
TEST_F(RuntimeHumanoidProfileTest, AMapIsFoundByItsTwoModels)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID source = assets->ResolveAssetGuid(root / "project/source.fbx");
    const GUID target = assets->ResolveAssetGuid(root / "project/target.fbx");
    const GUID map = RegisterAuthoredMap(*assets, root / "project/Maps/Tuned.retargetmap.json", source, target);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    EXPECT_EQ(MapGivenBy(system, world, actor), map);
}

// The table has read the map files before the rename.
TEST_F(RuntimeHumanoidProfileTest, ASourceModelThatIsRenamedWhileItsMapIsInUseKeepsTheMap)
{
    const fs::path project = root / "project";
    Stage(project);
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID source = assets->ResolveAssetGuid(project / "source.fbx");
    const GUID target = assets->ResolveAssetGuid(project / "target.fbx");
    const GUID map = RegisterAuthoredMap(*assets, project / "Tuned.retargetmap.json", source, target);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    ASSERT_EQ(MapGivenBy(system, world, actor), map);

    ASSERT_NO_FATAL_FAILURE(RenameProjectFile(*assets, project / "source.fbx", project / "walker.fbx"));
    ASSERT_NE(assets->GetRegistry().ResolveGuid(source), source) << "premise: a rename gives a new GUID";
    const AssetReference walker(source, AssetType::Model, "source.fbx"); // as the clip's file has it
    EXPECT_EQ(MapGivenBy(system, world, SecondActor(world, actor, walker)), map);
}

// A rename of the source model and of the target model keeps the authored map in use, in the session of the rename and
// in a later one. The map's file still has the names and the GUIDs from before the renames.
TEST_F(RuntimeHumanoidProfileTest, AMapStaysInUseAfterItsModelsAreRenamed)
{
    const fs::path project = root / "project";
    Stage(project);
    const GUID oldSource = RegisterProjectFile(*assets, project / "walk.fbx");
    const GUID oldTarget = RegisterProjectFile(*assets, project / "hero.fbx");
    const fs::path mapFile = project / "walk_to_hero.retargetmap.json";
    const GUID map = RegisterAuthoredMap(*assets, mapFile, oldSource, oldTarget);
    ASSERT_FALSE(map.IsNull());
    ASSERT_NO_FATAL_FAILURE(RenameProjectFile(*assets, project / "walk.fbx", project / "source.fbx"));
    ASSERT_NO_FATAL_FAILURE(RenameProjectFile(*assets, project / "hero.fbx", project / "target.fbx"));
    ASSERT_NE(assets->GetRegistry().ResolveGuid(oldSource), oldSource) << "premise: a rename gives a new GUID";
    const auto mapInUse = [&]
    {
        ECS::World world(nullptr);
        const auto actor = Actor(world);
        Renderer::RenderServices rendering;
        Renderer::AnimationSystem system(&rendering);
        return MapGivenBy(system, world, actor);
    };
    EXPECT_EQ(mapInUse(), map) << "in the session of the renames";

    ASSERT_TRUE(assets->GetRegistry().SaveToFile({}));
    EngineCore::GetInstance().Shutdown();
    assets = nullptr;
    ASSERT_TRUE(StartEngine());
    ASSERT_EQ(assets->ResolveAssetGuid(mapFile), map);
    EXPECT_EQ(mapInUse(), map) << "in a later session";
}

// Of the maps of one pair, a map of the project comes before a map of a package, and then the first path is used,
// whatever the order in which the files were registered. One error for each other map names it and the used one.
TEST_F(RuntimeHumanoidProfileTest, OfTheMapsOfOnePairTheFirstPathIsUsedAndTheOthersAreNamed)
{
    const fs::path project = root / "project";
    Stage(project);
    Mount("package", root / "package");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID source = assets->ResolveAssetGuid(project / "source.fbx");
    const GUID target = assets->ResolveAssetGuid(project / "target.fbx");
    ASSERT_FALSE(RegisterAuthoredMap(*assets, root / "package/A.retargetmap.json", source, target).IsNull());
    ASSERT_FALSE(RegisterAuthoredMap(*assets, project / "Walk 1.retargetmap.json", source, target).IsNull());
    const GUID first = RegisterAuthoredMap(*assets, project / "walk.retargetmap.json", source, target);

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    EXPECT_EQ(MapGivenBy(system, world, actor), first);
    ASSERT_FALSE(MapGivenBy(system, world, SecondActor(world, actor)).IsNull());
    Logger::Log::Flush();
    const auto warningsNaming = [&](std::string_view file)
    {
        return std::ranges::count_if(lines, [&](const std::string& line) {
            return line.find("walk.retargetmap.json'. Keep '") != std::string::npos &&
                   line.find(std::string(file) + "' only for") != std::string::npos;
        });
    };
    EXPECT_EQ(warningsNaming("Walk 1.retargetmap.json"), 1);
    EXPECT_EQ(warningsNaming("A.retargetmap.json"), 1);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "name the same models"), 2u);
}

// A hot reload keeps the loaded map, so its address says nothing.
TEST_F(RuntimeHumanoidProfileTest, AMapThatIsEditedAndStaysBrokenIsNamedAgain)
{
    const fs::path file = root / "project/Tuned.retargetmap.json";
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID map = RegisterProjectFile(*assets, file, kMapWithoutModels);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    ASSERT_FALSE(MapGivenBy(system, world, actor).IsNull());
    const auto countAfterAnEvent = [&]
    {
        assets->GetEventDispatcher().DispatchEvent(AssetEvents::AssetReloaded(map, AssetType::RetargetMap, file));
        EXPECT_FALSE(MapGivenBy(system, world, SecondActor(world, actor)).IsNull());
        Logger::Log::Flush();
        return TestLog::CountLinesContaining(lines, "does not name its two models");
    };
    EXPECT_EQ(countAfterAnEvent(), 1u) << "the file did not change";

    const auto loaded = assets->GetAsset(map);
    std::ofstream(file) << kMapWithoutModels << ' ';
    ASSERT_EQ(assets->ReloadAssetNow(map), ReloadOutcome::Reloaded);
    ASSERT_EQ(assets->GetAsset(map), loaded) << "premise: the reload keeps the object";
    EXPECT_EQ(countAfterAnEvent(), 2u) << "the person hears that it is still broken";
    EXPECT_EQ(countAfterAnEvent(), 2u) << "one edit gives one line";
}

// The watcher tells of the change on its own thread, and the reload comes in a later frame.
TEST_F(RuntimeHumanoidProfileTest, AMapThatIsCorrectedIsNotNamedBeforeItsReload)
{
    const fs::path project = root / "project";
    const fs::path file = project / "Tuned.retargetmap.json";
    Stage(project);
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID map = RegisterProjectFile(*assets, file, kMapWithoutModels);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    ASSERT_FALSE(MapGivenBy(system, world, actor).IsNull());

    Animation::RetargetMap corrected(map, file);
    ASSERT_TRUE(corrected.Load());
    corrected.SetSourceModelRef(assets->ResolveAssetGuid(project / "source.fbx"));
    corrected.SetTargetModelRef(assets->ResolveAssetGuid(project / "target.fbx"));
    ASSERT_TRUE(corrected.SaveToPath(file));
    assets->GetEventDispatcher().DispatchEvent(AssetEvents::AssetModified(map, AssetType::RetargetMap, file));
    ASSERT_FALSE(MapGivenBy(system, world, SecondActor(world, actor)).IsNull());
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "does not name its two models"), 1u);
}

// The Inspector changes the loaded map itself, so each fault here is one of the same object.
TEST_F(RuntimeHumanoidProfileTest, EachNewFaultOfAMapIsNamed)
{
    const fs::path project = root / "project";
    Stage(project);
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID source = assets->ResolveAssetGuid(project / "source.fbx");
    const GUID target = assets->ResolveAssetGuid(project / "target.fbx");
    ASSERT_FALSE(RegisterAuthoredMap(*assets, project / "A.retargetmap.json", source, target).IsNull());
    const fs::path file = project / "B.retargetmap.json";
    const GUID second = RegisterProjectFile(*assets, file, kMapWithoutModels);

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    ASSERT_FALSE(MapGivenBy(system, world, actor).IsNull());
    const auto setModels = [&](const GUID& newSource, const GUID& newTarget)
    {
        const auto map = std::dynamic_pointer_cast<Animation::RetargetMap>(assets->GetAsset(second));
        ASSERT_NE(map, nullptr);
        map->SetSourceModelRef(newSource);
        map->SetTargetModelRef(newTarget);
        assets->GetEventDispatcher().DispatchEvent(AssetEvents::AssetReloaded(second, AssetType::RetargetMap, file));
        ASSERT_FALSE(MapGivenBy(system, world, SecondActor(world, actor)).IsNull());
        Logger::Log::Flush();
    };
    ASSERT_NO_FATAL_FAILURE(setModels(source, target));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "does not name its two models"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "name the same models"), 1u) << "the second fault of the map";
    ASSERT_NO_FATAL_FAILURE(setModels(target, source));
    ASSERT_NO_FATAL_FAILURE(setModels(source, target));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "name the same models"), 2u) << "it had no fault in between";
}

// A map with the file name of a pair that names other models is not the map of the pair. One warning names the file,
// both pairs and the fields that correct it.
TEST_F(RuntimeHumanoidProfileTest, AMapWithThePairsFileNameAndOtherModelsIsNotUsedAndIsNamedOnce)
{
    const fs::path project = root / "project";
    Stage(project);
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID target = assets->ResolveAssetGuid(project / "target.fbx");
    const GUID other = RegisterProjectFile(*assets, project / "other.fbx");
    const GUID map = RegisterAuthoredMap(*assets, project / "source_to_target.retargetmap.json", other, target);
    ASSERT_FALSE(map.IsNull());

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    EXPECT_EQ(MapGivenBy(system, world, actor),
              Renderer::PairRetargetMaps::BuiltMapGuid(assets->ResolveAssetGuid(project / "source.fbx"), target));
    ASSERT_FALSE(MapGivenBy(system, world, SecondActor(world, actor)).IsNull());
    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "source_to_target.retargetmap.json"), 1u);
    const std::string line = TestLog::FirstLineContaining(lines, "source_to_target.retargetmap.json");
    EXPECT_NE(line.find("other.fbx"), std::string::npos) << line;
    EXPECT_NE(line.find("set its Source model and Target model in the Inspector"), std::string::npos) << line;
}

// A character that starts after a map file is created uses it, and one that starts after the file is deleted does not.
TEST_F(RuntimeHumanoidProfileTest, ACreatedMapIsUsedAndADeletedOneIsNot)
{
    const fs::path project = root / "project";
    Stage(project);
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID source = assets->ResolveAssetGuid(project / "source.fbx");
    const GUID target = assets->ResolveAssetGuid(project / "target.fbx");
    const GUID built = Renderer::PairRetargetMaps::BuiltMapGuid(source, target);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    ASSERT_EQ(MapGivenBy(system, world, actor), built);

    const fs::path file = project / "Tuned.retargetmap.json";
    const GUID map = RegisterAuthoredMap(*assets, file, source, target);
    assets->GetEventDispatcher().DispatchEvent(AssetEvents::AssetCreated(map, AssetType::RetargetMap, file));
    EXPECT_EQ(MapGivenBy(system, world, SecondActor(world, actor)), map);

    fs::remove(file);
    assets->GetEventDispatcher().DispatchEvent(AssetEvents::AssetDestroyed(map, AssetType::RetargetMap, file));
    EXPECT_EQ(MapGivenBy(system, world, SecondActor(world, actor)), built);
}

// The two systems of one world share a table. A change of the map files that the retarget system finds first also
// reaches the animation system, which chose the map of this clip before.
TEST_F(RuntimeHumanoidProfileTest, AMapChangeThatOneSystemFindsReachesTheOther)
{
    const fs::path project = root / "project";
    Stage(project);
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID source = assets->ResolveAssetGuid(project / "source.fbx");
    const GUID target = assets->ResolveAssetGuid(project / "target.fbx");
    const auto pairMaps = std::make_shared<Renderer::PairRetargetMaps>();
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering, pairMaps);
    Renderer::HumanoidRetargetSystem retarget(nullptr, pairMaps);
    ASSERT_EQ(MapGivenBy(animation, world, actor), Renderer::PairRetargetMaps::BuiltMapGuid(source, target));

    const fs::path file = project / "Tuned.retargetmap.json";
    const GUID map = RegisterAuthoredMap(*assets, file, source, target);
    assets->GetEventDispatcher().DispatchEvent(AssetEvents::AssetCreated(map, AssetType::RetargetMap, file));
    retarget.Update(world, .016f);
    const int32 sameClip = world.GetComponent<Components::AnimatorRef>(actor)->ClipIndex;
    EXPECT_EQ(MapGivenBy(animation, world, ActorWithClip(world, actor, sameClip)), map);
}

// A startup scan registers a map file that was added while the project was closed and sends no event. A character that
// starts after the scan uses the map, also when another character asked for maps while the scan ran.
TEST_F(RuntimeHumanoidProfileTest, AMapThatAStartupScanFindsIsUsedAfterTheScan)
{
    const fs::path project = root / "project";
    Stage(project);
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const GUID source = assets->ResolveAssetGuid(project / "source.fbx");
    const GUID target = assets->ResolveAssetGuid(project / "target.fbx");
    const fs::path file = root / "package/Tuned.retargetmap.json";
    fs::create_directories(file.parent_path());
    Animation::RetargetMap authored(GUID::Generate(), file);
    authored.SetSourceModelRef(source);
    authored.SetTargetModelRef(target);
    ASSERT_TRUE(authored.SaveToPath(file));

    std::promise<void> release;
    assets->GetRegistry().SetBeforeBatchStoreWritesForTest([held = release.get_future().share()] { held.wait(); });
    AssetSourceDesc package;
    package.Alias = "package";
    package.Root = file.parent_path();
    package.RegisterFileWatcher = false;
    ASSERT_TRUE(assets->RegisterSource(package));
    ASSERT_TRUE(assets->GetRegistry().IsStartupScanRunning("package")) << "premise: the scan runs on the job system";

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    const GUID during = MapGivenBy(system, world, actor);
    release.set_value();
    assets->WaitForStartupScan("package");
    assets->GetRegistry().SetBeforeBatchStoreWritesForTest({});
    EXPECT_EQ(during, Renderer::PairRetargetMaps::BuiltMapGuid(source, target));
    EXPECT_EQ(MapGivenBy(system, world, SecondActor(world, actor)), assets->ResolveAssetGuid(file));
}

// A shipped game has its authored map only in the packed file: the character is retargeted with that map, which has
// another name than its models and another folder.
TEST_F(RuntimeHumanoidProfileTest, ShippedGameUsesTheAuthoredMapInItsPackedFile)
{
    EngineCore::GetInstance().Shutdown();
    assets = nullptr;

    const auto exportRoot = root / "export";
    const auto packageRoot = exportRoot / "Assets";
    const auto sourcePath = packageRoot / "Characters/Source.fbx";
    const auto targetPath = packageRoot / "Characters/Target.fbx";
    const auto mapPath = packageRoot / "Maps/Tuned.retargetmap.json";
    fs::create_directories((packageRoot / relativeProfile).parent_path());
    fs::create_directories(sourcePath.parent_path());
    fs::create_directories(mapPath.parent_path());
    fs::copy_file(reference.GetPath(), packageRoot / relativeProfile);
    std::ofstream(sourcePath) << "model";
    std::ofstream(targetPath) << "model";

    const GUID sourceGuid = GUID::Generate();
    const GUID targetGuid = GUID::Generate();
    const GUID mapGuid = GUID::Generate();
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    for (const auto& [guid, relativePath, type] : std::vector<std::tuple<GUID, std::string, AssetType>>{
             {GUID::Generate(), relativeProfile, AssetType::SkeletonProfile},
             {sourceGuid, "Characters/Source.fbx", AssetType::Model},
             {targetGuid, "Characters/Target.fbx", AssetType::Model},
             {mapGuid, "Maps/Tuned.retargetmap.json", AssetType::RetargetMap},
         })
    {
        AssetDatabase::AssetRecord row;
        row.guid = guid;
        row.path = relativePath;
        row.type = type;
        ASSERT_TRUE(store.UpsertAsset(row, nullptr));
    }
    ASSERT_TRUE(store.SaveToFile(packageRoot / ".assetmanifest", nullptr));

    // The map goes into the packed file and leaves no loose copy.
    Animation::RetargetMap authored(mapGuid, mapPath);
    authored.SetSourceModelRef(sourceGuid);
    authored.SetTargetModelRef(targetGuid);
    ASSERT_TRUE(authored.SaveToPath(mapPath));
    FileSystem::ContentArchiveWriter writer;
    std::string error;
    const std::string mapEntry = "Assets/Maps/Tuned.retargetmap.json";
    ASSERT_TRUE(writer.AddFilesUnder(exportRoot, std::span(&mapEntry, 1), error)) << error;
    ASSERT_TRUE(writer.Write(exportRoot / FileSystem::kContentArchiveFileName, error)) << error;
    fs::remove(mapPath);
    ASSERT_FALSE(fs::exists(mapPath));

    ScriptsConfig scripts;
    scripts.disableClr = true;
    scripts.enableHotReload = false;
    scripts.enableAutoProjectGeneration = false;
    auto& engine = EngineCore::GetInstance();
    engine.SetScriptsConfig(scripts);
    ApplicationConfig config;
    config.WorkspaceDirectory = PathToUtf8(exportRoot);
    config.AssetDirectory = "Assets";
    ASSERT_TRUE(engine.Initialize(config));
    assets = &engine.GetAssetManager();
    const ScopedShippedContent content(exportRoot / FileSystem::kContentArchiveFileName, exportRoot);

    const uint32 srcSkelId = Skeleton(sourcePath, true, "mixamorig:");
    const uint32 tgtSkelId = Skeleton(targetPath, true);
    auto srcModel = LoadModel(sourceGuid, sourcePath, srcSkelId);
    auto tgtModel = LoadModel(targetGuid, targetPath, tgtSkelId);
    ASSERT_TRUE(srcModel->GetHumanoidRig());
    ASSERT_TRUE(tgtModel->GetHumanoidRig());
    assets->RegisterLoadedAsset(sourceGuid, srcModel);
    assets->RegisterLoadedAsset(targetGuid, tgtModel);

    auto clip = std::make_shared<AnimationClip>(GUID::Generate(), sourcePath);
    AnimChannel spine{};
    spine.boneIndex = 1;
    spine.targetName = "mixamorig:Spine";
    spine.targetNameId = HashStringId("mixamorig:Spine");
    spine.path = AnimPath::Rotation;
    AnimKeyframe key{};
    key.rotation[2] = 0.70710678f;
    key.rotation[3] = 0.70710678f;
    spine.keys.push_back(key);
    clip->SetChannelsAndDurationForTest({spine}, 1.0f);
    clip->SetSource(AssetReference(sourceGuid, AssetType::Model, "Characters/Source.fbx"), 0);

    ECS::World world(nullptr);
    Components::AnimatorRef anim;
    anim.ClipIndex = Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
    Components::SkeletonRef skel;
    skel.skeletonId = tgtSkelId;
    skel.runtimeId = Renderer::SkeletonStore::Instance().CreateRuntime(tgtSkelId);
    const auto actor = world.Create(anim, skel).GetHandle();

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    ASSERT_TRUE(UpdateUntil(animation, world,
                            [&] { return world.HasComponent<Components::HumanoidRetargeterComponent>(actor); }));
    const auto* retargeter = world.GetComponent<Components::HumanoidRetargeterComponent>(actor);
    ASSERT_NE(retargeter, nullptr);
    EXPECT_EQ(retargeter->Map.ToGuid(), mapGuid);
}

// Two humanoid models that share all humanoid bone names keep direct playback when a clip misses only
// an extra unmapped bone: no HumanoidRetargeterComponent is added, and one missing-channels warning logs.
TEST_F(RuntimeHumanoidProfileTest, SharedBodyBonesWithExtraUnmappedChannelPlayDirectlyAndWarnOnce)
{
    Stage(root / "project");
    const auto source = root / "project/source_same.fbx";
    const auto target = root / "project/target_same.fbx";
    std::ofstream(source) << "fixture";
    std::ofstream(target) << "fixture";
    const uint32 sourceId = Skeleton(source, true);
    const uint32 targetId = Skeleton(target, true);
    const GUID sourceGuid = assets->ResolveAssetGuid(source);
    const GUID targetGuid = assets->ResolveAssetGuid(target);
    ASSERT_FALSE(sourceGuid.IsNull());
    ASSERT_FALSE(targetGuid.IsNull());
    auto sourceModel = std::make_shared<ModelAsset>(sourceGuid, source);
    sourceModel->SetMeshesForTest({});
    sourceModel->SetSkeletonIdForTest(sourceId);
    assets->RegisterLoadedAsset(sourceGuid, sourceModel);
    PublishRig(source, sourceId);
    PublishRig(target, targetId);

    const auto* targetSkeleton = Renderer::SkeletonStore::Instance().Get(targetId);
    ASSERT_NE(targetSkeleton, nullptr);
    const uint32 spineIndex = targetSkeleton->ResolveBoneIndex(HashStringId("Spine"), UINT32_MAX);
    ASSERT_NE(spineIndex, UINT32_MAX);

    auto clip = std::make_shared<AnimationClip>(GUID::Generate(), source);
    AnimChannel spine{};
    spine.boneIndex = spineIndex;
    spine.targetName = "Spine";
    spine.targetNameId = HashStringId("Spine");
    spine.path = AnimPath::Rotation;
    AnimKeyframe rotatedKey{};
    rotatedKey.rotation[2] = 0.70710678f;
    rotatedKey.rotation[3] = 0.70710678f;
    spine.keys.push_back(rotatedKey);

    AnimChannel extraBone{};
    extraBone.boneIndex = 99u;
    extraBone.targetName = "PropWeapon";
    extraBone.targetNameId = HashStringId("PropWeapon");
    extraBone.path = AnimPath::Rotation;
    AnimKeyframe identityKey{};
    identityKey.rotation[3] = 1.0f;
    extraBone.keys.push_back(identityKey);

    clip->SetChannelsAndDurationForTest({spine, extraBone}, 1.0f);
    clip->SetSource(AssetReference(sourceGuid, AssetType::Model, PathToUtf8(source)), 0);

    ECS::World world(nullptr);
    Components::AnimatorRef animator;
    animator.ClipIndex = Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
    Components::SkeletonRef skeletonRef;
    skeletonRef.skeletonId = targetId;
    skeletonRef.runtimeId = Renderer::SkeletonStore::Instance().CreateRuntime(targetId);
    const auto actor = world.Create(animator, skeletonRef).GetHandle();

    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    for (int frame = 0; frame < 4; ++frame)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();

    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "1 of its 2 bone channels"), 1u);
    const auto* runtime = Renderer::SkeletonStore::Instance().GetRuntime(skeletonRef.runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), (spineIndex + 1u) * 16u);
    float maxSpineDelta = 0.0f;
    for (size_t elementIndex = 0; elementIndex < 16; ++elementIndex)
    {
        const float identity = (elementIndex == 0 || elementIndex == 5 || elementIndex == 10 || elementIndex == 15) ? 1.0f : 0.0f;
        maxSpineDelta =
            std::max(maxSpineDelta, std::abs(runtime->CompactSkinMatrices[spineIndex * 16u + elementIndex] - identity));
    }
    EXPECT_GT(maxSpineDelta, 0.2f) << "shared Spine channel should play directly";
}

// A map that does not name its two models is not used: the character is retargeted with the map built in
// memory, and one error names the file and both fixes.
TEST_F(RuntimeHumanoidProfileTest, MapWithoutItsModelsIsNotUsedAndNamesTheFix)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const fs::path mapFile = root / "project/source_to_target.retargetmap.json";
    ASSERT_FALSE(RegisterProjectFile(*assets, mapFile, kMapWithoutModels).IsNull());
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    ASSERT_TRUE(UpdateUntil(system, world,
                            [&] { return world.HasComponent<Components::HumanoidRetargeterComponent>(actor); }));
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, [](const std::string& line) {
                  return line.find("source_to_target.retargetmap.json") != std::string::npos &&
                         line.find("set its Source model and Target model in the Inspector") != std::string::npos &&
                         line.find("delete the file") != std::string::npos;
              }),
              1);
    const GUID sourceGuid = assets->ResolveAssetGuid(root / "project/source.fbx");
    const GUID targetGuid = assets->ResolveAssetGuid(root / "project/target.fbx");
    EXPECT_EQ(world.GetComponent<Components::HumanoidRetargeterComponent>(actor)->Map.ToGuid(),
              GUID::Derive(targetGuid, "retarget-map:" + sourceGuid.ToString()));
}

// A map file that does not load is not used: the character is retargeted with the map built in memory.
TEST_F(RuntimeHumanoidProfileTest, MapThatDoesNotLoadIsNotUsed)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const fs::path mapFile = root / "project/source_to_target.retargetmap.json";
    ASSERT_FALSE(RegisterProjectFile(*assets, mapFile, "not a map").IsNull());
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    ASSERT_TRUE(UpdateUntil(system, world,
                            [&] { return world.HasComponent<Components::HumanoidRetargeterComponent>(actor); }));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "delete the file"), 1u);
    const GUID sourceGuid = assets->ResolveAssetGuid(root / "project/source.fbx");
    const GUID targetGuid = assets->ResolveAssetGuid(root / "project/target.fbx");
    EXPECT_EQ(world.GetComponent<Components::HumanoidRetargeterComponent>(actor)->Map.ToGuid(),
              GUID::Derive(targetGuid, "retarget-map:" + sourceGuid.ToString()));
}

// Two clips of one model play on another model whose pair map file is refused. The refusal is one error for
// the file, not one for each clip or frame.
TEST_F(RuntimeHumanoidProfileTest, RefusedMapFileIsOneError)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const auto secondActor = SecondActor(world, actor);
    const fs::path mapFile = root / "project/source_to_target.retargetmap.json";
    ASSERT_FALSE(RegisterProjectFile(*assets, mapFile, kMapWithoutModels).IsNull());

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    ASSERT_TRUE(UpdateUntil(system, world, [&] {
        return world.HasComponent<Components::HumanoidRetargeterComponent>(actor) &&
               world.HasComponent<Components::HumanoidRetargeterComponent>(secondActor);
    }));
    for (int i = 0; i < 8; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, [](const std::string& line) {
                  return line.find("source_to_target.retargetmap.json") != std::string::npos &&
                         line.find("does not name its two models") != std::string::npos;
              }),
              1);
}

// A refused map file that is corrected to name its two models is used again after its reload: a character that
// starts later takes the file's map, and no new error is logged.
TEST_F(RuntimeHumanoidProfileTest, CorrectedMapFileIsUsedAfterItsReload)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const auto sidecarPath = root / "project/source_to_target.retargetmap.json";
    ASSERT_FALSE(RegisterProjectFile(*assets, sidecarPath, kMapWithoutModels).IsNull());

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    ASSERT_TRUE(UpdateUntil(system, world,
                            [&] { return world.HasComponent<Components::HumanoidRetargeterComponent>(actor); }));

    const GUID mapGuid = assets->ResolveAssetGuid(sidecarPath);
    ASSERT_FALSE(mapGuid.IsNull());
    Animation::RetargetMap corrected(mapGuid, sidecarPath);
    ASSERT_TRUE(corrected.Load());
    corrected.SetSourceModelRef(assets->ResolveAssetGuid(root / "project/source.fbx"));
    corrected.SetTargetModelRef(assets->ResolveAssetGuid(root / "project/target.fbx"));
    ASSERT_TRUE(corrected.SaveToPath(sidecarPath));
    ASSERT_EQ(assets->ReloadAssetNow(mapGuid), ReloadOutcome::Reloaded);
    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(mapGuid, AssetType::RetargetMap, sidecarPath));

    const auto secondActor = SecondActor(world, actor);
    ASSERT_TRUE(UpdateUntil(system, world,
                            [&] { return world.HasComponent<Components::HumanoidRetargeterComponent>(secondActor); }));
    Logger::Log::Flush();

    EXPECT_EQ(world.GetComponent<Components::HumanoidRetargeterComponent>(secondActor)->Map.ToGuid(), mapGuid);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "does not name its two models"), 1u);
}

// A clip file made on another machine names its model by a path that is not on this machine. The model's GUID
// finds it, and the character is retargeted.
TEST_F(RuntimeHumanoidProfileTest, ClipWhoseSourcePathNamesNoFileFindsItsModelByGuid)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    PlayAnimFile(world, actor, "/Volumes/AnotherMachine/Project/Characters/source.fbx",
                 assets->ResolveAssetGuid(root / "project/source.fbx"));
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    system.Update(world, .016f);
    world.ProcessCommands();
    Logger::Log::Flush();
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "source rig unresolved"), 0u);
}

// A clip made for a model that is not in this build: one error names the clip, the character's model and the
// missing model. No line says that a model has no humanoid rig.
TEST_F(RuntimeHumanoidProfileTest, PairWhoseSourceModelIsMissingIsOneError)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    PlayAnimFile(world, actor, "Characters/Orc.fbx", GUID::Generate());
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    for (int i = 0; i < 8; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, [](const std::string& line) {
                  return line.find("walk.anim") != std::string::npos &&
                         line.find("target.fbx") != std::string::npos &&
                         line.find("Characters/Orc.fbx") != std::string::npos &&
                         line.find("which is not in this build") != std::string::npos &&
                         line.find("ship that model: use it in a shipped scene or set its Ship in builds to Always") !=
                             std::string::npos;
              }),
              1);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "has no humanoid rig"), 0u);
    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
}

// In a shipped game's package, the clip's model lookup finds a model the package lists, by path and by GUID, and
// gives no GUID to a model the package does not hold. It adds no record and writes no file.
TEST_F(RuntimeHumanoidProfileTest, ClipModelLookupOnAPackageOnlyReads)
{
    const auto packageRoot = root / "export/Assets";
    fs::create_directories(packageRoot / "Characters");
    std::ofstream(packageRoot / "Characters/Knight.fbx") << "model";
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    AssetDatabase::AssetRecord row;
    row.guid = GUID::Generate();
    row.path = "Characters/Knight.fbx";
    row.type = AssetType::Model;
    ASSERT_TRUE(store.UpsertAsset(row, nullptr));
    std::ofstream(packageRoot / "Characters/Squire.fbx") << "model";
    AssetDatabase::AssetRecord squire = row;
    squire.guid = GUID::Generate();
    squire.path = "Characters/Squire.fbx";
    ASSERT_TRUE(store.UpsertAsset(squire, nullptr));
    std::ofstream(packageRoot / "Characters/Knight.png") << "texture";
    AssetDatabase::AssetRecord texture = row;
    texture.guid = GUID::Generate();
    texture.path = "Characters/Knight.png";
    texture.type = AssetType::Texture;
    ASSERT_TRUE(store.UpsertAsset(texture, nullptr));
    ASSERT_TRUE(store.SaveToFile(packageRoot / ".assetmanifest", nullptr));
    AssetManager packaged;
    ASSERT_TRUE(packaged.Initialize());
    ASSERT_TRUE(packaged.RegisterSource(MakePackageMount("project", packageRoot)));
    const Scene::AssetManagerSceneResolver lookup(packaged, packageRoot,
                                                  Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
    const auto filesBefore = FilesUnder(root / "export");
    const size_t recordsBefore = packaged.GetRegistry().GetAssetCount();
    const auto resolve = [&](const GUID& guid, const char* path)
    {
        AnimationClip clip(GUID::Generate(), packageRoot / "walk.anim");
        clip.SetSource(AssetReference(guid, AssetType::Model, path), 0);
        return ResolveClipSourceModel(lookup, clip);
    };

    EXPECT_EQ(resolve(GUID::Null(), "Characters/Knight.fbx").guid, row.guid);
    EXPECT_EQ(resolve(row.guid, "Moved/Knight.fbx").guid, row.guid);
    // When the GUID and the path name two different models, the GUID wins, as in a scene's asset reference.
    EXPECT_EQ(resolve(GUID::Null(), "Characters/Squire.fbx").guid, squire.guid);
    EXPECT_EQ(resolve(row.guid, "Characters/Squire.fbx").guid, row.guid);
    const auto absent = resolve(GUID::Null(), "Characters/Orc.fbx");
    EXPECT_TRUE(absent.guid.IsNull());
    EXPECT_EQ(absent.path, "Characters/Orc.fbx");
    EXPECT_TRUE(resolve(GUID::Generate(), "Characters/Orc.fbx").guid.IsNull());
    // A GUID that names nothing, with no path, gives no path: the GUID's text is not a file name.
    const auto unknownId = resolve(GUID::Generate(), "");
    EXPECT_TRUE(unknownId.guid.IsNull());
    EXPECT_EQ(unknownId.path, "");
    // A GUID that names a texture is not a model: the path decides.
    EXPECT_TRUE(resolve(texture.guid, "").guid.IsNull());
    EXPECT_EQ(resolve(texture.guid, "Characters/Knight.fbx").guid, row.guid);
    EXPECT_EQ(packaged.GetRegistry().GetAssetCount(), recordsBefore);
    EXPECT_EQ(FilesUnder(root / "export"), filesBefore);
}

// A clip opened from a model file names the registry's record of that file, or the file's path with no GUID when the
// registry does not list it, so an edited copy of the clip keeps its model.
TEST_F(RuntimeHumanoidProfileTest, ClipOpenedFromAModelFileNamesThatModel)
{
    const auto packageRoot = root / "export/Assets";
    fs::create_directories(packageRoot / "Characters");
    std::ofstream(packageRoot / "Characters/Knight.fbx") << "model";
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    AssetDatabase::AssetRecord row;
    row.guid = GUID::Generate();
    row.path = "Characters/Knight.fbx";
    row.type = AssetType::Model;
    ASSERT_TRUE(store.UpsertAsset(row, nullptr));
    ASSERT_TRUE(store.SaveToFile(packageRoot / ".assetmanifest", nullptr));
    AssetManager packaged;
    ASSERT_TRUE(packaged.Initialize());
    ASSERT_TRUE(packaged.RegisterSource(MakePackageMount("project", packageRoot)));
    const Scene::AssetManagerSceneResolver lookup(packaged, packageRoot,
                                                  Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
    AssetMetadata record;
    ASSERT_TRUE(packaged.GetRegistry().TryGetAssetMetadata(row.guid, record));

    const AssetReference listed =
        ClipSourceOfModelFile(packaged.GetRegistry(), lookup.ResolveAssetPath("Characters/Knight.fbx"));
    EXPECT_EQ(listed.guid, row.guid);
    EXPECT_EQ(listed.path, PathToUtf8(record.Path));
    const fs::path unlisted = root / "elsewhere/Motion.gltf";
    const AssetReference named = ClipSourceOfModelFile(packaged.GetRegistry(), unlisted);
    EXPECT_TRUE(named.guid.IsNull());
    EXPECT_EQ(named.path, PathToUtf8(unlisted));
}

// "Kämpfer.fbx" in UTF-8. On Windows a path built from these bytes as a std::string reads them in the code page.
constexpr std::string_view kModelNameOutsideAscii = "K\xC3\xA4mpfer.fbx";

// A clip names its model as the loaders name it, by GUID and by the UTF-8 text of the path, and the model's file
// name holds a character outside ASCII. The clip's model is found, and the character is retargeted.
TEST_F(RuntimeHumanoidProfileTest, ModelNamedOutsideAsciiIsRetargeted)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world, true, true, kModelNameOutsideAscii);
    const auto source = root / "project" / PathFromUtf8(kModelNameOutsideAscii);
    PlayAnimFile(world, actor, PathToUtf8(source), assets->ResolveAssetGuid(source));
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    system.Update(world, .016f);
    world.ProcessCommands();
    Logger::Log::Flush();
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "source rig unresolved"), 0u);
}

// A clip that names its model by a path alone finds a model whose file name holds a character outside ASCII, by the
// absolute path and by the path relative to the project.
TEST_F(RuntimeHumanoidProfileTest, ClipModelLookupByPathFindsAModelNamedOutsideAscii)
{
    const auto model = root / "project" / PathFromUtf8(kModelNameOutsideAscii);
    std::ofstream(model) << "fixture";
    const GUID modelGuid = assets->ResolveAssetGuid(model);
    ASSERT_FALSE(modelGuid.IsNull());
    const Scene::AssetManagerSceneResolver lookup(*assets, assets->GetAssetRoot(),
                                                  Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
    const auto resolve = [&](const std::string& path)
    {
        AnimationClip clip(GUID::Generate(), root / "project/walk.anim");
        clip.SetSource(AssetReference(GUID::Null(), AssetType::Model, path), 0);
        return ResolveClipSourceModel(lookup, clip).guid;
    };

    EXPECT_EQ(resolve(PathToUtf8(model)), modelGuid);
    EXPECT_EQ(resolve(std::string(kModelNameOutsideAscii)), modelGuid);
}

// A clip of the character's own model, named by GUID as the loaders name it, plays without the cross-rig test: a
// channel that the rig does not hold gives no warning.
TEST_F(RuntimeHumanoidProfileTest, ClipOfTheCharactersOwnModelTakesNoCrossRigTest)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world, true, true, "source.fbx", "Knight.fbx");
    const auto target = root / "project/Knight.fbx";
    auto clip = std::make_shared<AnimationClip>(GUID::Generate(), root / "project/idle.anim");
    AnimChannel channel{};
    channel.boneIndex = 0;
    channel.targetName = "Tail";
    channel.targetNameId = HashStringId("Tail");
    channel.path = AnimPath::Rotation;
    AnimKeyframe key{};
    key.rotation[3] = 1;
    channel.keys.push_back(key);
    clip->SetChannelsAndDurationForTest({channel}, 1);
    clip->SetSource(AssetReference(assets->ResolveAssetGuid(target), AssetType::Model, PathToUtf8(target)), 0);
    auto* animator = world.GetComponentForWrite<Components::AnimatorRef>(actor);
    ASSERT_TRUE(animator);
    animator->ClipIndex = Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    system.Update(world, .016f);
    world.ProcessCommands();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "shares no bone name"), 0u);
    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
}

TEST_F(RuntimeHumanoidProfileTest, ProfileSnapshotIsPrivateAndSurvivesResidentUnload)
{
    const auto path = Stage(root / "project");
    const auto guid = assets->ResolveAssetGuid(path, "project");
    auto snapshot = LoadRuntimeHumanoidProfile(*assets);
    ASSERT_TRUE(snapshot);
    EXPECT_FALSE(assets->GetAsset(guid));
    auto resident = std::dynamic_pointer_cast<Animation::SkeletonProfile>(
        assets->LoadAssetAsync(guid, AssetLoadPriority::High).get());
    ASSERT_TRUE(resident);
    auto second = LoadRuntimeHumanoidProfile(*assets);
    ASSERT_TRUE(second);
    EXPECT_NE(second.get(), resident.get());
    const auto boneCount = snapshot->Bones().size();
    ASSERT_GT(boneCount, 0u);
    resident->Unload();
    EXPECT_TRUE(resident->Bones().empty());
    EXPECT_EQ(snapshot->Bones().size(), boneCount);
    EXPECT_EQ(second->Bones().size(), boneCount);
    EXPECT_EQ(snapshot->GetGUID(), guid);
    EXPECT_EQ(second->GetGUID(), guid);
}

// A clip of a taller twin: same bone names at the same numbers, places 1.1 times this character's, so the Spine rests
// elsewhere. The retarget starts on the first update and keeps this character's hip height and bone lengths.
TEST_F(RuntimeHumanoidProfileTest, ClipOfATallerTwinPlaysAtThisCharactersSize)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    Step(animation, world);
    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(twin.Actor))
        << "the twin's clip played directly";
    for (int frame = 0; frame < 2; ++frame)
        retarget.Update(world, .016f);

    const std::vector<float> pose = Pose(world, twin.Actor);
    ASSERT_GE(pose.size(), 32u);
    EXPECT_NEAR(pose[13], 1.0f, 1e-3f) << "the hips stand at the twin's height";
    EXPECT_NEAR(pose[16 + 13] - pose[13], 0.1f, 1e-3f) << "the spine keeps the twin's length";
}

// Two skeletons whose bodies rest alike (0.04 mm apart at the Spine), whose cloth rests 20 degrees apart, and whose
// clip file rests the hips 5 cm higher play directly: the hips carry the travel and turns are not compared. The pose
// equals the pose of the character's own clip bit for bit, and the cloth moves.
TEST_F(RuntimeHumanoidProfileTest, ClipOfAnEqualBodyPlaysDirectlyAndMovesTheCloth)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.0004f, .ClothDegrees = 20.0f, .HipsRaise = 0.05f});
    const auto target = root / "project/target.fbx";
    const auto own = TwinClip(*Renderer::SkeletonStore::Instance().Get(twin.SourceSkeleton),
                              AssetReference(assets->ResolveAssetGuid(target), AssetType::Model, PathToUtf8(target)));
    const auto ownClipActor = PlayOn(world, twin.TargetSkeleton, own);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    for (int frame = 0; frame < 4; ++frame)
    {
        animation.Update(world, .016f);
        world.ProcessCommands();
    }

    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(twin.Actor));
    const std::vector<float> pose = Pose(world, twin.Actor);
    const uint32 cloth = Renderer::SkeletonStore::Instance().Get(twin.TargetSkeleton)->BoneCount - 1;
    ASSERT_GE(pose.size(), (cloth + 1) * 16u);
    EXPECT_EQ(pose, Pose(world, ownClipActor));
    EXPECT_LT(pose[cloth * 16 + 5], 0.9f) << "the cloth stands at its rest";
}

// A taller twin with no humanoid rig plays directly at the twin's height, as no retarget can be built, and says
// nothing.
TEST_F(RuntimeHumanoidProfileTest, ClipOfATallerTwinWithoutARigPlaysDirectlyAndSaysNothing)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f, .PublishRig = false});
    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    for (int frame = 0; frame < 4; ++frame)
    {
        animation.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();

    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(twin.Actor));
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "[AnimationSystem]"), 0u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "humanoid rig"), 0u);
    const std::vector<float> pose = Pose(world, twin.Actor);
    ASSERT_GE(pose.size(), 16u);
    EXPECT_NEAR(pose[13], 1.1f, 1e-3f);
}

// While the twin's model loads, its clip plays directly at the twin's height and the update waits on nothing. The
// retarget starts on the first update after the model is there.
TEST_F(RuntimeHumanoidProfileTest, ClipOfATallerTwinWhoseModelLoadsPlaysDirectlyUntilTheModelIsThere)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f, .Loaded = false});
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    for (int frame = 0; frame < 3; ++frame)
        Step(animation, world);
    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(twin.Actor));
    const std::vector<float> pose = Pose(world, twin.Actor);
    ASSERT_GE(pose.size(), 16u);
    EXPECT_NEAR(pose[13], 1.1f, 1e-3f) << "the clip did not play while its model loads";

    twin.SourceModel->SetMeshesForTest({});
    Step(animation, world);
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(twin.Actor));
}

// A second character of a decided pair gets its component from the first one's answer: the bootstrap says nothing
// again, as it reads no rig, profile or model for it.
TEST_F(RuntimeHumanoidProfileTest, SecondCharacterOfARetargetedPairTakesTheKeptAnswer)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    Logger::Log::Info("capture control");
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Step(animation, world);
    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(twin.Actor));

    const auto second = PlayOn(world, twin.TargetSkeleton, twin.Clip);
    Step(animation, world);
    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "capture control"), 1u);
    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(second));
    EXPECT_EQ(world.GetComponent<Components::HumanoidRetargeterComponent>(second)->Map.ToGuid(),
              world.GetComponent<Components::HumanoidRetargeterComponent>(twin.Actor)->Map.ToGuid());
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "cross-rig detected"), 1u) << "the pair was decided again";
}

// A character with no humanoid rig plays a taller twin's clip directly and asks for no load of the clip's model. A
// load that started is in flight, kept or refused afterwards, and each of the three is visible here.
TEST_F(RuntimeHumanoidProfileTest, CharacterWithoutARigPlaysAnotherModelsClipAndLoadsNoModel)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f, .PublishRig = false, .Resident = false, .TargetRig = false});
    const GUID sourceGuid = twin.Clip->GetSourceModel().guid;
    ASSERT_EQ(assets->GetInFlightLoadCount(), 0u);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    for (int frame = 0; frame < 3; ++frame)
        Step(animation, world);

    EXPECT_EQ(assets->GetInFlightLoadCount(), 0u) << "the clip's model loads";
    EXPECT_FALSE(assets->IsAssetLoaded(sourceGuid));
    EXPECT_FALSE(assets->IsLoadSuppressed(sourceGuid)) << "the clip's model was loaded and failed";
    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(twin.Actor));
    const std::vector<float> pose = Pose(world, twin.Actor);
    ASSERT_GE(pose.size(), 16u);
    EXPECT_NEAR(pose[13], 1.1f, 1e-3f) << "the clip did not play directly";
    // Control: a request of the clip's model starts a load, so the old order would have started one.
    EXPECT_EQ(assets->GetAssetOrRequestLoad(sourceGuid, AssetLoadPriority::High).State, AssetRequestState::Loading);
    (void)assets->LoadAssetAsync(sourceGuid).get();
}

// A character with no retarget component plays a taller twin's clip whose model the project knows and that cannot
// load: the clip plays directly, as for a model that does not exist.
TEST_F(RuntimeHumanoidProfileTest, ClipOfATallerTwinWhoseModelCannotLoadPlaysDirectly)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f, .Resident = false});
    const GUID sourceGuid = twin.Clip->GetSourceModel().guid;
    AssetMetadata record;
    ASSERT_TRUE(assets->GetRegistry().TryGetAssetMetadata(sourceGuid, record));
    assets->SuppressLoadRetries(sourceGuid, record, "the file is damaged");
    ASSERT_EQ(assets->GetAssetOrRequestLoad(sourceGuid).State, AssetRequestState::CannotLoad) << "premise";
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    for (int frame = 0; frame < 3; ++frame)
        Step(animation, world);

    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(twin.Actor));
    const std::vector<float> pose = Pose(world, twin.Actor);
    ASSERT_GE(pose.size(), 16u);
    EXPECT_NEAR(pose[13], 1.1f, 1e-3f) << "the clip did not play directly";
}

// The rig file that the character's model names is edited while characters play. The update of the edit still
// answers from the rig as it was; the next update answers from the edited rig. Here the edit leaves the model with
// no rig, so a character that starts then plays the twin's clip directly.
TEST_F(RuntimeHumanoidProfileTest, AnEditOfTheRigFileChangesTheAnswerOfTheNextUpdate)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    const auto target = root / "project/target.fbx";
    const GUID targetModel = assets->ResolveAssetGuid(target);
    const auto rigFile = root / "project/target.humanoidrig.json";
    ASSERT_TRUE(PublishedRig(targetModel));
    ASSERT_TRUE(PublishedRig(targetModel)->SaveToPath(rigFile));
    const GUID rigFileGuid = assets->ResolveAssetGuid(rigFile);
    ASSERT_FALSE(rigFileGuid.IsNull());
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        target, kModelHumanoidRigMetaKey,
        R"([path="target.humanoidrig.json" guid=")" + rigFileGuid.ToString() + R"("])"));
    auto targetAsset = std::make_shared<ModelAsset>(targetModel, target);
    targetAsset->SetMeshesForTest({});
    targetAsset->SetSkeletonIdForTest(twin.TargetSkeleton);
    assets->RegisterLoadedAsset(targetModel, targetAsset);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    Step(animation, world);
    retarget.Update(world, .016f);
    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(twin.Actor)) << "premise: a retarget";

    std::ofstream(rigFile, std::ios::trunc) << "not a rig";
    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(rigFileGuid, AssetType::HumanoidRig, rigFile));
    const auto duringEdit = PlayOn(world, twin.TargetSkeleton, twin.Clip);
    Step(animation, world);
    retarget.Update(world, .016f);
    ASSERT_FALSE(PublishedRig(targetModel)) << "premise: the edit leaves the model with no rig";

    const auto afterEdit = PlayOn(world, twin.TargetSkeleton, twin.Clip);
    Step(animation, world);
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(duringEdit))
        << "premise: the update of the edit answers from the rig as it was";
    EXPECT_FALSE(world.HasComponent<Components::HumanoidRetargeterComponent>(afterEdit))
        << "the next update kept the answer made from the rig before the edit";
}

// The rig file of the character's model is edited from one valid rig to another with one chain less. From the
// next update, the character that plays and a character that starts use a map built from the edited rig.
TEST_F(RuntimeHumanoidProfileTest, AnEditOfTheRigFileToAnotherRigBuildsThePairMapAgain)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    const auto target = root / "project/target.fbx";
    const GUID targetModel = assets->ResolveAssetGuid(target);
    const auto rigFile = root / "project/target.humanoidrig.json";
    ASSERT_TRUE(PublishedRig(targetModel));
    ASSERT_TRUE(PublishedRig(targetModel)->SaveToPath(rigFile));
    const GUID rigFileGuid = assets->ResolveAssetGuid(rigFile);
    ASSERT_FALSE(rigFileGuid.IsNull());
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        target, kModelHumanoidRigMetaKey,
        R"([path="target.humanoidrig.json" guid=")" + rigFileGuid.ToString() + R"("])"));
    auto targetAsset = std::make_shared<ModelAsset>(targetModel, target);
    targetAsset->SetMeshesForTest({});
    targetAsset->SetSkeletonIdForTest(twin.TargetSkeleton);
    assets->RegisterLoadedAsset(targetModel, targetAsset);
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    Step(animation, world);
    retarget.Update(world, .016f);
    const auto mapOf = [&](ECS::EntityHandle actor) -> std::shared_ptr<Animation::RetargetMap>
    {
        const auto* component = world.GetComponent<Components::HumanoidRetargeterComponent>(actor);
        return component ? std::dynamic_pointer_cast<Animation::RetargetMap>(assets->GetAsset(component->Map.ToGuid()))
                         : nullptr;
    };
    const auto pairs = [](const Animation::RetargetMap& map, Animation::ChainKind kind)
    { return std::ranges::any_of(map.ChainMap(), [&](const auto& pairing) { return pairing.Kind == kind; }); };
    Animation::ChainKind removed{};
    {
        // Not kept: the system alone holds the map, as in a session.
        const auto before = mapOf(twin.Actor);
        ASSERT_TRUE(before && !before->ChainMap().empty()) << "premise: a retarget with a built map";
        removed = before->ChainMap().back().Kind;
    }

    Animation::HumanoidRig edited(GUID::Generate(), rigFile);
    ASSERT_TRUE(edited.Load());
    ASSERT_EQ(std::erase_if(edited.ChainsMutable(), [&](const auto& chain) { return chain.Kind == removed; }), 1u);
    edited.SetAutoGenerated(false);
    ASSERT_TRUE(edited.SaveToPath(rigFile));
    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(rigFileGuid, AssetType::HumanoidRig, rigFile));
    Step(animation, world);
    retarget.Update(world, .016f);
    ASSERT_TRUE(PublishedRig(targetModel)) << "premise: the edited rig is valid";
    ASSERT_EQ(PublishedRig(targetModel)->Chains().size(), edited.Chains().size()) << "premise: the edit is published";

    const auto starts = PlayOn(world, twin.TargetSkeleton, twin.Clip);
    Step(animation, world);
    retarget.Update(world, .016f);
    const auto playing = mapOf(twin.Actor);
    ASSERT_TRUE(playing);
    EXPECT_FALSE(pairs(*playing, removed)) << "the playing character keeps the map built from the rig before the edit";
    const auto* runtime = world.GetComponent<Components::SkeletonRef>(twin.Actor);
    ASSERT_TRUE(runtime);
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId), playing.get())
        << "the retarget system still evaluates the playing character with the map from before the edit";
    const auto started = mapOf(starts);
    ASSERT_TRUE(started) << "the character that starts after the edit is not retargeted";
    EXPECT_FALSE(pairs(*started, removed)) << "the starting character gets the map built from the rig before the edit";
}

// A first load of a model publishes its rig with no rig event, so no holder of answers drops them. An edit of a
// rig file that a loaded model names sends one rig event for that model.
TEST_F(RuntimeHumanoidProfileTest, FirstLoadsOfTenModelsSendNoRigEventAndAnEditSendsOne)
{
    Stage(root / "project");
    std::atomic<int> rigEvents{0};
    const AssetReloadInvalidator counter(
        assets->GetEventDispatcher(), AssetType::HumanoidRig, [&](const GUID&) { ++rigEvents; },
        AssetReloadInvalidator::EventSet::ContentEvents);
    for (int n = 0; n < 10; ++n)
    {
        const auto path = root / ("project/model" + std::to_string(n) + ".fbx");
        std::ofstream(path) << "fixture";
        const GUID guid = assets->ResolveAssetGuid(path);
        assets->RegisterLoadedAsset(guid, LoadModel(guid, path, Skeleton(path)));
        ASSERT_TRUE(PublishedRig(guid)) << "premise: the model has a rig";
    }
    EXPECT_EQ(rigEvents.load(), 0) << "a first load sent a rig event";

    const auto model = root / "project/model0.fbx";
    const GUID modelGuid = assets->ResolveAssetGuid(model);
    const auto rigFile = root / "project/model0.humanoidrig.json";
    ASSERT_TRUE(PublishedRig(modelGuid)->SaveToPath(rigFile));
    const GUID rigFileGuid = assets->ResolveAssetGuid(rigFile);
    ASSERT_TRUE(assets->GetRegistry().SetMetaValue(
        model, kModelHumanoidRigMetaKey,
        R"([path="model0.humanoidrig.json" guid=")" + rigFileGuid.ToString() + R"("])"));
    ECS::World world(nullptr);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    retarget.Update(world, .016f);
    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(rigFileGuid, AssetType::HumanoidRig, rigFile));
    const int fileEvents = rigEvents.load();
    retarget.Update(world, .016f);
    EXPECT_EQ(rigEvents.load() - fileEvents, 1) << "the edit did not send one rig event for the model";
}

// The editor keeps a second retarget system for model thumbnails. It hears the same rig file edit and keeps the
// map that the first system built from the rigs of now; so does a second event of the same edit.
TEST_F(RuntimeHumanoidProfileTest, ASecondSystemAndASecondEventKeepTheMapThatTheFirstSystemUses)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    ECS::World other(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    ASSERT_FALSE(NameRigFile("target", twin.TargetSkeleton).IsNull());
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    Renderer::HumanoidRetargetSystem second(nullptr);
    Step(animation, world);
    retarget.Update(world, .016f);
    second.Update(other, .016f);
    Animation::ChainKind removed{};
    {
        const auto before = MapOf(world, twin.Actor);
        ASSERT_TRUE(before && !before->ChainMap().empty()) << "premise: a retarget with a built map";
        removed = before->ChainMap().back().Kind;
    }
    ASSERT_TRUE(SaveRigWithout("target", removed));
    Step(animation, world);
    retarget.Update(world, .016f);
    const auto* runtime = world.GetComponent<Components::SkeletonRef>(twin.Actor);
    ASSERT_TRUE(runtime);
    std::weak_ptr<Animation::RetargetMap> bound = MapOf(world, twin.Actor);
    ASSERT_TRUE(bound.lock() && !Pairs(*bound.lock(), removed)) << "premise: the map is built from the edited rig";
    ASSERT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId), bound.lock().get())
        << "premise: the first system evaluates with the map built from the edited rig";

    second.Update(other, .016f);
    ASSERT_FALSE(bound.expired()) << "the second system freed the map that the first system's character holds";
    EXPECT_EQ(MapOf(world, twin.Actor), bound.lock()) << "the second system replaced a map built from the rigs of now";
    SendRigFileEvent("target");
    Step(animation, world);
    retarget.Update(world, .016f);
    second.Update(other, .016f);
    EXPECT_EQ(MapOf(world, twin.Actor), bound.lock()) << "a second event replaced a map built from the rigs of now";
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId), bound.lock().get())
        << "the first system does not evaluate with the map of now";
}

// A system that drains a rig edit after another system registered the rebuilt map leaves the old map too.
TEST_F(RuntimeHumanoidProfileTest, ASystemThatDrainsAnEditSecondLeavesTheMapThatAnotherSystemReplaced)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    ECS::World other(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    ASSERT_FALSE(NameRigFile("target", twin.TargetSkeleton).IsNull());
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    Renderer::HumanoidRetargetSystem second(nullptr);
    Step(animation, world);
    retarget.Update(world, .016f);
    second.Update(other, .016f);
    const auto* runtime = world.GetComponent<Components::SkeletonRef>(twin.Actor);
    ASSERT_TRUE(runtime);
    const auto old = MapOf(world, twin.Actor);
    ASSERT_TRUE(old && !old->ChainMap().empty()) << "premise: a retarget with a built map";
    ASSERT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId), old.get())
        << "premise: the character evaluates with the map";

    ASSERT_TRUE(SaveRigWithout("target", old->ChainMap().back().Kind));
    second.Update(other, .016f);
    const auto now = MapOf(world, twin.Actor);
    ASSERT_TRUE(now && now != old) << "premise: the second system registered the map built from the edited rig";
    Step(animation, world);
    retarget.Update(world, .016f);
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId), now.get())
        << "the first system evaluates with the map from before the edit";
}

// A rig edit that keeps the map's content gives the GPU rig pair another key, so the GPU route packs the pair again.
// Another rig object with the same values, as the drain of a second system publishes, keeps the key.
TEST_F(RuntimeHumanoidProfileTest, ARigEditThatKeepsTheMapGivesTheGpuRigPairAnotherKey)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    ASSERT_FALSE(NameRigFile("source", twin.SourceSkeleton).IsNull());
    const GUID sourceModel = assets->ResolveAssetGuid(root / "project/source.fbx");
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    const auto update = [&]
    {
        for (int i = 0; i < 2; ++i)
        {
            Step(animation, world);
            retarget.Update(world, .016f);
        }
    };
    update();
    const auto* runtime = world.GetComponent<Components::SkeletonRef>(twin.Actor);
    ASSERT_TRUE(runtime);
    const uint32 rt = runtime->runtimeId;
    const auto* map = Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, rt);
    ASSERT_TRUE(map) << "premise: a bound retarget";
    const auto before = Renderer::HumanoidRetargetSystemTestAccess::RigPairKey(retarget, rt, runtime->skeletonId);
    {
        Animation::HumanoidRig edited(GUID::Generate(), RigFile("source"));
        ASSERT_TRUE(edited.Load());
        ASSERT_FALSE(edited.BoneMapMutable().empty());
        edited.BoneMapMutable().back().RetargetPoseRotation =
            Mathematics::Quaternion(0.0f, 0.38268343f, 0.0f, 0.92387953f);
        edited.SetAutoGenerated(false);
        ASSERT_TRUE(edited.SaveToPath(RigFile("source")));
    }
    SendRigFileEvent("source");
    update();
    const auto published = ModelAsset::FindPublishedHumanoidRig(*assets, sourceModel);
    ASSERT_TRUE(published);
    ASSERT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, rt), map) << "premise: the edit keeps the map";
    const auto after = Renderer::HumanoidRetargetSystemTestAccess::RigPairKey(retarget, rt, runtime->skeletonId);
    EXPECT_NE(after.RigsHash, before.RigsHash)
        << "the GPU rig pair key is the same as before the rig edit: the GPU route keeps the block of the old rig";

    SendRigFileEvent("source");
    update();
    ASSERT_NE(ModelAsset::FindPublishedHumanoidRig(*assets, sourceModel), published)
        << "premise: the event published another rig object";
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::RigPairKey(retarget, rt, runtime->skeletonId).RigsHash,
              after.RigsHash)
        << "a rig object with the same values gives another key: two systems pack the shared block in turn";
}

// A drain that builds maps again for each edited rig file frees no map that a character holds while the drain
// still reads it: two rig files in one drain, then one file twice. The rig event of each republish comes inside
// the drain.
TEST_F(RuntimeHumanoidProfileTest, ADrainThatBuildsMapsAgainFreesNoMapThatACharacterHolds)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    ASSERT_FALSE(NameRigFile("source", twin.SourceSkeleton).IsNull());
    ASSERT_FALSE(NameRigFile("target", twin.TargetSkeleton).IsNull());
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    Step(animation, world);
    retarget.Update(world, .016f);
    const auto* runtime = world.GetComponent<Components::SkeletonRef>(twin.Actor);
    ASSERT_TRUE(runtime);
    std::weak_ptr<Animation::RetargetMap> bound;
    int events = 0;
    int freedWhileHeld = 0;
    const AssetReloadInvalidator watch(
        assets->GetEventDispatcher(), AssetType::HumanoidRig,
        [&](const GUID&) {
            ++events;
            freedWhileHeld += bound.expired() ? 1 : 0;
        },
        AssetReloadInvalidator::EventSet::ContentEvents);
    const auto drain = [&](const std::vector<std::string>& files, Animation::ChainKind& removed)
    {
        const auto held = MapOf(world, twin.Actor);
        ASSERT_TRUE(held && held->ChainMap().size() > 1) << "premise: a retarget with a built map";
        ASSERT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId), held.get())
            << "premise: the character holds the map";
        removed = held->ChainMap().back().Kind;
        bound = held;
        ASSERT_TRUE(SaveRigWithout(files.front(), removed));
        for (size_t n = 1; n < files.size(); ++n)
            if (files[n] == files.front())
                SendRigFileEvent(files[n]);
            else
                ASSERT_TRUE(SaveRigWithout(files[n], removed));
    };
    Animation::ChainKind removed{};
    {
        SCOPED_TRACE("two rig files in one drain");
        drain({"source", "target"}, removed);
        const int before = events;
        retarget.Update(world, .016f);
        EXPECT_GE(events - before, 2) << "premise: each republish sends its rig event inside the drain";
        EXPECT_EQ(freedWhileHeld, 0) << "the drain freed the map that the character held before its last read";
    }
    Step(animation, world);
    retarget.Update(world, .016f);
    {
        SCOPED_TRACE("one rig file twice");
        drain({"target", "target"}, removed);
        const int before = events;
        retarget.Update(world, .016f);
        EXPECT_GE(events - before, 2) << "premise: each republish sends its rig event inside the drain";
        EXPECT_EQ(freedWhileHeld, 0) << "the drain freed the map that the character held before its last read";
    }
    Step(animation, world);
    retarget.Update(world, .016f);
    const auto now = MapOf(world, twin.Actor);
    ASSERT_TRUE(now);
    EXPECT_FALSE(Pairs(*now, removed)) << "the map is not built from the edited rigs";
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId), now.get());
}

// An edit of the rig file of the clip's own model builds the pair's map again too.
TEST_F(RuntimeHumanoidProfileTest, AnEditOfTheSourceModelsRigFileBuildsThePairMapAgain)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    ASSERT_FALSE(NameRigFile("source", twin.SourceSkeleton).IsNull());
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    Step(animation, world);
    retarget.Update(world, .016f);
    Animation::ChainKind removed{};
    {
        const auto before = MapOf(world, twin.Actor);
        ASSERT_TRUE(before && !before->ChainMap().empty()) << "premise: a retarget with a built map";
        removed = before->ChainMap().back().Kind;
    }
    ASSERT_TRUE(SaveRigWithout("source", removed));
    Step(animation, world);
    retarget.Update(world, .016f);
    Step(animation, world);
    retarget.Update(world, .016f);
    const auto now = MapOf(world, twin.Actor);
    ASSERT_TRUE(now);
    EXPECT_FALSE(Pairs(*now, removed)) << "the character keeps the map built from the source's rig before the edit";
    const auto* runtime = world.GetComponent<Components::SkeletonRef>(twin.Actor);
    ASSERT_TRUE(runtime);
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId), now.get());
}

// A rig file that is gone holds the characters of its pairs; when it comes back they are retargeted again.
TEST_F(RuntimeHumanoidProfileTest, ARigFileThatIsGoneAndComesBackRetargetsItsCharactersAgain)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const Twin twin = TwinActor(world, {.Scale = 1.1f});
    ASSERT_FALSE(NameRigFile("target", twin.TargetSkeleton).IsNull());
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem animation(&rendering);
    Renderer::HumanoidRetargetSystem retarget(nullptr);
    Step(animation, world);
    retarget.Update(world, .016f);
    const auto* runtime = world.GetComponent<Components::SkeletonRef>(twin.Actor);
    ASSERT_TRUE(runtime);
    ASSERT_TRUE(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId))
        << "premise: a retarget with a built map";

    const auto kept = root / "kept.humanoidrig.json";
    std::filesystem::copy_file(RigFile("target"), kept);
    std::filesystem::remove(RigFile("target"));
    SendRigFileEvent("target");
    Step(animation, world);
    retarget.Update(world, .016f);
    ASSERT_FALSE(PublishedRig(assets->ResolveAssetGuid(root / "project/target.fbx"))) << "premise: the rig is gone";

    std::filesystem::copy_file(kept, RigFile("target"));
    SendRigFileEvent("target");
    for (int n = 0; n < 2; ++n)
    {
        Step(animation, world);
        retarget.Update(world, .016f);
    }
    const auto now = MapOf(world, twin.Actor);
    ASSERT_TRUE(now) << "the character names a map that is not there";
    EXPECT_EQ(Renderer::HumanoidRetargetSystemTestAccess::Map(retarget, runtime->runtimeId), now.get())
        << "the character is not retargeted after its rig came back";
}
} // namespace
