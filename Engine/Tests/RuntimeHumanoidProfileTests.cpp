#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonProfile.h"
#include "AssetCore/AssetEvents.h"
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
#include "Engine/Rendering/RenderServices.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Types/PathUtils.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <mutex>
#include <numeric>
#include <sstream>
#include <thread>

using namespace GameEngine;
namespace fs = std::filesystem;
namespace Renderer = GameEngine::Engine::Renderer;

namespace GameEngine::Engine::Renderer
{
struct HumanoidRetargetSystemTestAccess
{
    // The target rig that the character of a target runtime id uses. Null when not resolved.
    static const Animation::HumanoidRig* TargetRig(const HumanoidRetargetSystem& system, uint32 runtimeId)
    {
        const auto it = system.m_Characters.find(runtimeId);
        return it == system.m_Characters.end() ? nullptr : it->second.TargetRig;
    }
    // Runs the drain of the queued asset events, as the next update does before it touches a character.
    static void DrainEvents(HumanoidRetargetSystem& system) { system.DrainHotReloadEvents(); }
    // Queues a rig event, as an asset event callback does on its own thread.
    static void QueueRig(HumanoidRetargetSystem& system, const GUID& rig) { system.QueueRigReload(rig); }
    // The rig events that wait for a drain.
    static size_t QueuedRigs(HumanoidRetargetSystem& system)
    {
        std::lock_guard<std::mutex> lock(system.m_PendingReloadMutex);
        return system.m_PendingRigReloads.size();
    }
};
} // namespace GameEngine::Engine::Renderer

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
        AssetEvents::AssetReloaded(targetModel, AssetType::Model, PathToUtf8(target)));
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
        AssetEvents::AssetReloaded(GUID::Generate(), AssetType::Model, PathToUtf8(root / "project/other.fbx")));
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
        AssetEvents::AssetReloaded(rigFileGuid, AssetType::HumanoidRig, PathToUtf8(rigFile)));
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
        AssetEvents::AssetReloaded(rigFileGuid, AssetType::HumanoidRig, PathToUtf8(rigFile)));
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
    const std::string chain = "Scenes/Field.scene → model.fbx → gone.humanoidrig.json";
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
    // The Always walk gives the path in the registry's key form, which folds letter case on a file system
    // that ignores case, so the test compares the file and not the spelling.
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

// A map file at the pair path is read when present.
TEST_F(RuntimeHumanoidProfileTest, AuthoredRetargetMapAtPairPathIsRead)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const auto source = root / "project/source.fbx";
    const auto target = root / "project/target.fbx";
    const auto sidecarPath = root / "project/source_to_target.retargetmap.json";
    Animation::RetargetMap authored(GUID::Generate(), sidecarPath);
    authored.SetSourceModelRef(assets->ResolveAssetGuid(source));
    authored.SetTargetModelRef(assets->ResolveAssetGuid(target));
    ASSERT_TRUE(authored.SaveToPath(sidecarPath));
    const GUID sidecarGuid = assets->ResolveAssetGuid(sidecarPath);
    ASSERT_FALSE(sidecarGuid.IsNull());

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    system.Update(world, .016f);
    world.ProcessCommands();
    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    const auto* retargeter = world.GetComponent<Components::HumanoidRetargeterComponent>(actor);
    ASSERT_NE(retargeter, nullptr);
    EXPECT_EQ(retargeter->Map.ToGuid(), sidecarGuid);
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
    std::ofstream(root / "project/source_to_target.retargetmap.json")
        << R"({"version": 1, "chainMap": [], "opStack": []})";
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    for (int i = 0; i < 8; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, [](const std::string& line) {
                  return line.find("source_to_target.retargetmap.json") != std::string::npos &&
                         line.find("set sourceModelRef") != std::string::npos &&
                         line.find("delete the file") != std::string::npos;
              }),
              1);
    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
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
    std::ofstream(root / "project/source_to_target.retargetmap.json") << "not a map";
    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    system.Update(world, .016f);
    world.ProcessCommands();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "delete the file"), 1u);
    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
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
    const auto* animator = world.GetComponent<Components::AnimatorRef>(actor);
    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    ASSERT_TRUE(animator && skeleton);
    auto& clips = Renderer::ClipStore::Instance();
    const auto firstClip = clips.Get(animator->ClipIndex);
    auto secondClip = std::make_shared<AnimationClip>(GUID::Generate(), firstClip->GetPath());
    secondClip->SetChannelsAndDurationForTest(firstClip->GetChannels(), 1);
    Components::AnimatorRef secondAnimator;
    secondAnimator.ClipIndex = clips.RegisterRuntimeClip(secondClip->GetGUID(), secondClip);
    Components::SkeletonRef secondSkeleton;
    secondSkeleton.skeletonId = skeleton->skeletonId;
    secondSkeleton.runtimeId = Renderer::SkeletonStore::Instance().CreateRuntime(skeleton->skeletonId);
    const auto secondActor = world.Create(secondAnimator, secondSkeleton).GetHandle();
    std::ofstream(root / "project/source_to_target.retargetmap.json")
        << R"({"version": 1, "chainMap": [], "opStack": []})";

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    for (int i = 0; i < 8; ++i)
    {
        system.Update(world, .016f);
        world.ProcessCommands();
    }
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, [](const std::string& line) {
                  return line.find("source_to_target.retargetmap.json") != std::string::npos &&
                         line.find("sourceModelRef") != std::string::npos;
              }),
              1);
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));
    EXPECT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(secondActor));
}

// A refused map file that is corrected to name its two models is used again after its reload: a character that
// starts later takes the file's map, and no new error is logged.
TEST_F(RuntimeHumanoidProfileTest, CorrectedMapFileIsUsedAfterItsReload)
{
    Stage(root / "project");
    ECS::World world(nullptr);
    const auto actor = Actor(world);
    const auto sidecarPath = root / "project/source_to_target.retargetmap.json";
    std::ofstream(sidecarPath) << R"({"version": 1, "chainMap": [], "opStack": []})";

    Renderer::RenderServices rendering;
    Renderer::AnimationSystem system(&rendering);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    system.Update(world, .016f);
    world.ProcessCommands();
    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(actor));

    const GUID mapGuid = assets->ResolveAssetGuid(sidecarPath);
    ASSERT_FALSE(mapGuid.IsNull());
    Animation::RetargetMap corrected(mapGuid, sidecarPath);
    corrected.SetSourceModelRef(assets->ResolveAssetGuid(root / "project/source.fbx"));
    corrected.SetTargetModelRef(assets->ResolveAssetGuid(root / "project/target.fbx"));
    ASSERT_TRUE(corrected.SaveToPath(sidecarPath));
    ASSERT_EQ(assets->ReloadAssetNow(mapGuid), ReloadOutcome::Reloaded);
    assets->GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetReloaded(mapGuid, AssetType::RetargetMap, PathToUtf8(sidecarPath)));

    const auto* skeleton = world.GetComponent<Components::SkeletonRef>(actor);
    const auto* animator = world.GetComponent<Components::AnimatorRef>(actor);
    ASSERT_TRUE(skeleton && animator);
    auto& clips = Renderer::ClipStore::Instance();
    const auto firstClip = clips.Get(animator->ClipIndex);
    auto secondClip = std::make_shared<AnimationClip>(GUID::Generate(), firstClip->GetPath());
    secondClip->SetChannelsAndDurationForTest(firstClip->GetChannels(), 1);
    Components::AnimatorRef secondAnimator;
    secondAnimator.ClipIndex = clips.RegisterRuntimeClip(secondClip->GetGUID(), secondClip);
    Components::SkeletonRef secondSkeleton;
    secondSkeleton.skeletonId = skeleton->skeletonId;
    secondSkeleton.runtimeId = Renderer::SkeletonStore::Instance().CreateRuntime(skeleton->skeletonId);
    const auto secondActor = world.Create(secondAnimator, secondSkeleton).GetHandle();
    system.Update(world, .016f);
    world.ProcessCommands();
    Logger::Log::Flush();

    ASSERT_TRUE(world.HasComponent<Components::HumanoidRetargeterComponent>(secondActor));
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
// channel that the rig does not hold gives no warning. The registry folds the case of the path it gives where the
// file system ignores case, and the skeleton keeps the file's spelling ("Knight.fbx").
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
} // namespace
