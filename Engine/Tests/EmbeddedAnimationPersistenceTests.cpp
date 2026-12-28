#include <gtest/gtest.h>

#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "FileSystem/FileReadQueue.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/ClipPlaybackState.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/SceneEntityTag.h"
#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Animation/AnimationController.h"
#include "Animation/AnimationLibrary.h"
#include "Assets/AssetRegistry.h"
#include "EngineLogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "PlaybackTestSteps.h"
#include "Types/PathUtils.h"
#if defined(EMBEDDED_ANIMATION_EDITOR_TESTS)
#include "Animation/TimelineAsset.h"
#include "Components/Animation/TimelinePlaybackState.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Systems.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketSystem.h"
#include "ECSModules/Rendering/Systems/TimelinePlaybackSystem.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/Systems/BoneSocketResolutions.h"
#include "Inspectors/AnimationPreviewManager.h"
#include "PlayMode/AnimationPlayModeHelpers.h"
#include "PlayMode/ModelAnimationPlayMode.h"
#include "Scripting/ScriptsConfig.h"
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <filesystem>
#include <fstream>
#include <iterator>

using namespace GameEngine;
using namespace GameEngine::Components;
using namespace GameEngine::Engine::Renderer;

namespace
{
class PendingModel final : public ModelAsset
{
  public:
    using ModelAsset::ModelAsset;
    void MarkPending() { SetState(AssetState::Loading); }
};
class EmbeddedAnimationPersistence : public testing::Test, public Scene::ISceneAssetResolver
{
  protected:
    void SetUp() override
    {
        Scene::EnsureBuiltInSchemasRegistered();
        Root = std::filesystem::temp_directory_path() / ("embedded-animation-" + GUID::Generate().ToString());
        std::filesystem::create_directories(Root);
        ModelPath = Root / "source.fbx";
        ScenePath = Root / "test.scene";
        std::ofstream(ModelPath) << "source fixture";
        ClipGuid = ModelAsset::DeriveEmbeddedClipGuid(ModelGuid, 0);
    }
    void TearDown() override
    {
        ClipStore::Instance().ClearForTest();
        std::error_code ignored;
        std::filesystem::remove_all(Root, ignored);
    }
    std::filesystem::path GetAssetRoot() const override { return Root; }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {Root}; }
    // One mount in this fixture: Root is both the project mount and the asset root, so
    // a miss still names the Root candidate — the answer AssetManager gives.
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override
    {
        if (authoredPath.is_absolute())
            return authoredPath;
        if (Root.empty())
            return {};
        return (Root / authoredPath).lexically_normal();
    }
    GUID ResolveGuid(const GUID& guid) const override { return !OldModelGuid.IsNull() && guid == OldModelGuid ? ModelGuid : guid; }
    GUID GetOrCreateAssetGuid(const std::filesystem::path& path) override
    {
        return path == ModelPath ? ModelGuid : GUID{};
    }
    bool TryGetPathAndType(const GUID& guid, std::filesystem::path& path, AssetType& type) const override
    {
        if (!StandaloneGuid.IsNull() && guid == StandaloneGuid)
        {
            path = Root / "standalone.anim";
            type = AssetType::Animation;
            return true;
        }
        if (guid != ModelGuid)
            return false;
        path = ModelPath;
        type = AssetType::Model;
        return true;
    }
    bool TryGetGuidAndType(const std::filesystem::path& path, GUID& guid, AssetType& type) const override
    {
        if (!StandaloneGuid.IsNull() && path == Root / "standalone.anim")
        {
            guid = StandaloneGuid;
            type = AssetType::Animation;
            return true;
        }
        if (path != ModelPath)
            return false;
        guid = ModelGuid;
        type = AssetType::Model;
        return true;
    }
    // Whether the load recorded `guid` as a reference that bound to nothing.
    static bool IsUnresolved(const ECS::World& world, const GUID& guid)
    {
        const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
        return !guid.IsNull() && store && store->FindUnresolvedReference(guid.ToString());
    }
    // Whether the load recorded any of the GUIDs this fixture binds or names as unresolved.
    bool AnyFixtureGuidUnresolved(const ECS::World& world) const
    {
        for (const GUID& guid : {ModelGuid, ClipGuid, OldModelGuid, StandaloneGuid})
            if (IsUnresolved(world, guid))
                return true;
        return false;
    }
    void PublishClip()
    {
        auto clip = MakeShared<AnimationClip>(ClipGuid, ModelPath);
        clip->SetSource(AssetReference(GUID::Null(), AssetType::Model, PathToUtf8(ModelPath)), 0);
        clip->SetChannelsAndDurationForTest({}, 2.0f);
        ClipStore::Instance().RegisterRuntimeClip(ClipGuid, clip);
    }
    std::string SaveAnimator(const Animator& animator)
    {
        ECS::World world;
        world.Create<Animator>(animator);
        Scene::SceneWriteOptions options;
        options.assetRootOverride = Root;
        options.assetResolver = this;
        EXPECT_TRUE(Scene::WriteSceneFile(world, ScenePath, options));
        std::ifstream input(ScenePath);
        return {std::istreambuf_iterator<char>(input), {}};
    }
    std::string Save()
    {
        Animator animator;
        animator.clipGuid.Set(ClipGuid);
        return SaveAnimator(animator);
    }
    void Load(ECS::World& world)
    {
        Scene::SceneReadOptions options;
        options.AssetRootOverride = Root;
        options.AssetResolver = this;
        Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, ScenePath, options);
        EXPECT_TRUE(readResult);
        Degradation = std::move(readResult.Degradation);
    }
    void Write(std::string_view text)
    {
        std::ofstream(ScenePath) << text;
    }
    Animator SourceAnimator() const
    {
        Animator a;
        a.clipSourceModelGuid.Set(ModelGuid);
        a.clipSourceAnimationIndex = 0;
        a.clipGuid.Set(ClipGuid);
        return a;
    }
    ECS::EntityHandle PlaybackEntity(ECS::World& world, const Animator& animator, GUID target)
    {
        const auto h = world.Create<Animator>(animator).GetHandle();
        world.AddComponentImmediate(h, AnimatorRef{});
        world.AddComponentImmediate(h, SkeletonRef{});
        MeshRenderer mesh;
        mesh.modelAssetGuid.Set(target);
        world.AddComponentImmediate(h, mesh);
        return h;
    }
    std::filesystem::path WriteModel(std::string_view name)
    {
        const auto path = Root / (std::string(name) + ".gltf");
        const float vertices[] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
        const uint16_t indices[] = {0, 1, 2, 0};
        const float times[] = {0, 1};
        const float positions[] = {0, 0, 0, 0, 2, 0};
        std::ofstream binary(Root / "animation.bin", std::ios::binary);
        binary.write(reinterpret_cast<const char*>(vertices), sizeof(vertices));
        binary.write(reinterpret_cast<const char*>(indices), sizeof(indices));
        binary.write(reinterpret_cast<const char*>(times), sizeof(times));
        binary.write(reinterpret_cast<const char*>(positions), sizeof(positions));
        binary.close();
        std::ofstream(path) << R"({"asset":{"version":"2.0"},"buffers":[{"uri":"animation.bin","byteLength":76}],
"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":6},{"buffer":0,"byteOffset":44,"byteLength":8},{"buffer":0,"byteOffset":52,"byteLength":24}],
"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},{"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"},{"bufferView":2,"componentType":5126,"count":2,"type":"SCALAR","min":[0],"max":[1]},{"bufferView":3,"componentType":5126,"count":2,"type":"VEC3"}],
"meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":1}]}],"nodes":[{"name":"Root","mesh":0}],"scenes":[{"nodes":[0]}],"scene":0,
"animations":[{"name":"SourceMotion","samplers":[{"input":2,"output":3,"interpolation":"LINEAR"}],"channels":[{"sampler":0,"target":{"node":0,"path":"translation"}}]}]})";
        return path;
    }
#if defined(EMBEDDED_ANIMATION_EDITOR_TESTS)
    // The Editor's start of play, with a parent index for this call only, as the play mode makes it.
    static void EnterPlay(ECS::World& world, AssetManager& assets)
    {
        Components::ParentRelationIndex parentIndex;
        GameEngine::Editor::ApplyAnimatorOnEnterPlayMode(world, assets, parentIndex);
    }

    // A preview of the source clip on the playback entity `entity`, whose two-bone runtime `runtimeId` the clip
    // posed: every float of its palette is 2. Needs the engine initialized on Root, with ModelPath written.
    void StartPosedPreview(ECS::World& world, ECS::EntityHandle& entity, uint32& runtimeId)
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
        model->MarkPending();
        assets.RegisterLoadedAsset(ModelGuid, model);
        ASSERT_TRUE(model->Load());
        entity = PlaybackEntity(world, SourceAnimator(), ModelGuid);
        auto& store = SkeletonStore::Instance();
        runtimeId = store.CreateRuntime(store.CreateSkeleton(2));
        SkeletonRef skeletonRef{};
        skeletonRef.skeletonId = store.GetRuntimeSkeletonId(runtimeId);
        skeletonRef.runtimeId = runtimeId;
        world.AddComponentImmediate(entity, skeletonRef);
        EnterPlay(world, assets);
        ProcessClipAnimatorCommands(world, assets);
        ASSERT_TRUE(GameEngine::Editor::AnimationPreviewManager::EnablePreview(world, entity, ClipGuid));
        ASSERT_TRUE(GameEngine::Editor::AnimationPreviewManager::IsPreviewActive(entity)) << "premise: the preview runs";
        std::vector<float>& palette = store.GetRuntime(runtimeId)->CompactSkinMatrices.Write();
        std::fill(palette.begin(), palette.end(), 2.0f);
    }

    // The palette of `runtimeId` is the identity of its two joints: the bind pose.
    static void ExpectIdentityPalette(uint32 runtimeId, const char* message)
    {
        const std::vector<float>& palette = SkeletonStore::Instance().GetRuntime(runtimeId)->CompactSkinMatrices;
        ASSERT_EQ(palette.size(), 2u * 16u);
        for (size_t i = 0; i < palette.size(); ++i)
            EXPECT_EQ(palette[i], (i % 16u) % 5u == 0u ? 1.0f : 0.0f) << message << i;
    }
#endif
    std::filesystem::path Root, ModelPath, ScenePath;
    GUID ModelGuid = GUID::Generate(), ClipGuid, OldModelGuid, StandaloneGuid;
    Scene::SceneDegradation Degradation;
};
} // namespace

TEST_F(EmbeddedAnimationPersistence, SavesVerifiedContainerInsteadOfRecordlessClip)
{
    PublishClip();
    const auto text = Save();
    EXPECT_NE(text.find("Animator.clipSourceModelGuid ="), std::string::npos);
    EXPECT_NE(text.find("Animator.clipSourceAnimationIndex = 0"), std::string::npos);
    EXPECT_EQ(text.find("Animator.clipGuid ="), std::string::npos);
}

TEST_F(EmbeddedAnimationPersistence, GltfEmbeddedClipSavesItsContainerFromResidentMetadata)
{
    ModelPath = WriteModel("source");
    auto model = MakeShared<ModelAsset>(ModelGuid, ModelPath);
    ASSERT_TRUE(model->Load());
    ASSERT_NE(ClipStore::Instance().GetIndexIfPresent(ClipGuid), 0u);
    const auto text = Save();
    EXPECT_NE(text.find("Animator.clipSourceModelGuid ="), std::string::npos);
    EXPECT_NE(text.find("Animator.clipSourceAnimationIndex = 0"), std::string::npos);
    EXPECT_EQ(text.find("Animator.clipGuid ="), std::string::npos);
}

TEST_F(EmbeddedAnimationPersistence, ActualSceneLoadDoesNotReportKnownEmbeddedClipMissing)
{
    PublishClip();
    Save();
    ClipStore::Instance().ClearForTest();
    ECS::World restored;
    Load(restored);
    EXPECT_FALSE(AnyFixtureGuidUnresolved(restored));
    EXPECT_FALSE(Degradation.IsDegraded());
    unsigned animators = 0;
    restored.Query<ECS::Read<Animator>>().Each([&](const Animator& animator)
                                               { ++animators; EXPECT_EQ(animator.clipGuid.ToGuid(), ClipGuid); });
    EXPECT_EQ(animators, 1u);
}

TEST_F(EmbeddedAnimationPersistence, UnknownClipRemainsUnresolved)
{
    Save();
    ECS::World restored;
    Load(restored);
    EXPECT_TRUE(IsUnresolved(restored, ClipGuid));
}

// A scene file written before the pair existed keeps its derived clip GUID on
// load, and re-saving it once the clip is resident upgrades it to the pair.
TEST_F(EmbeddedAnimationPersistence, LegacySceneFileReSavesAsTheDurablePair)
{
    Write("[scene name=\"x\" version=1]\n[entity id=\"a\"]\nAnimator.clipGuid = [guid=\""
          + ClipGuid.ToString() + "\"]\n");
    ECS::World world;
    Load(world);
    unsigned animators = 0;
    world.Query<ECS::Read<Animator>>().Each([&](const Animator& animator) {
        ++animators;
        EXPECT_EQ(animator.clipGuid.ToGuid(), ClipGuid);
        EXPECT_TRUE(animator.clipSourceModelGuid.IsNull());
    });
    ASSERT_EQ(animators, 1u);

    PublishClip();
    Scene::SceneWriteOptions options;
    options.assetRootOverride = Root;
    options.assetResolver = this;
    ASSERT_TRUE(Scene::WriteSceneFile(world, ScenePath, options));
    std::ifstream input(ScenePath);
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    EXPECT_NE(text.find("Animator.clipSourceModelGuid ="), std::string::npos);
    EXPECT_NE(text.find("Animator.clipSourceAnimationIndex = 0"), std::string::npos);
    EXPECT_EQ(text.find("Animator.clipGuid ="), std::string::npos);
}

TEST_F(EmbeddedAnimationPersistence, PairLoadsInEitherOrderAndEnumeratesContainer)
{
    for (bool reverse : {false, true})
    {
        const std::string model = "Animator.clipSourceModelGuid = [guid=\"" + ModelGuid.ToString() + "\"]\n";
        const std::string index = "Animator.clipSourceAnimationIndex = 0\n";
        Write("[scene name=\"x\" version=1]\n[entity id=\"a\"]\n" + (reverse ? index + model : model + index));
        ECS::World world;
        Load(world);
        ASSERT_FALSE(Degradation.IsDegraded());
        world.Query<ECS::Read<Animator>>().Each([&](auto h, const Animator& a)
                                                {
            EXPECT_EQ(a.clipGuid.ToGuid(), ClipGuid);
            EXPECT_EQ(a.clipSourceModelGuid.ToGuid(), ModelGuid);
            unsigned visited = 0;
            Scene::SceneSchemaRegistry::Find("Animator")->EnumerateAssetReferences(world, h,
                [&](const GUID& guid, AssetType type, auto, auto name) {
                    ++visited; EXPECT_EQ(guid, ModelGuid); EXPECT_EQ(type, AssetType::Model);
                    EXPECT_EQ(name, "clipsourcemodelguid");
                });
            EXPECT_EQ(visited, 1u); });
    }
}

TEST_F(EmbeddedAnimationPersistence, InvalidPairsDoNotPartiallyReplaceExistingAnimator)
{
    const auto* schema = Scene::SceneSchemaRegistry::Find("Animator");
    ASSERT_NE(schema, nullptr);
    Scene::SceneReadContext context;
    context.Resolver = this;
    context.AssetRoot = Root;
    for (const std::string bad : {"-1", "4294967295", "4294967296", "0junk", "embedded:0"})
    {
        ECS::World world;
        Animator initial;
        initial.speedScale = 3;
        const auto h = world.Create<Animator>(initial).GetHandle();
        const std::string model = "[guid=\"" + ModelGuid.ToString() + "\"]";
        const std::pair<std::string_view, std::string_view> props[] = {
            {"speedscale", "7"}, {"clipsourcemodelguid", model}, {"clipsourceanimationindex", bad}};
        std::string error;
        std::size_t failed = 0;
        EXPECT_FALSE(schema->ApplyProperties(world, h, context, props, &error, &failed));
        EXPECT_EQ(world.GetComponent<Animator>(h)->speedScale, 3);
        EXPECT_TRUE(world.GetComponent<Animator>(h)->clipSourceModelGuid.IsNull());
    }
}

TEST_F(EmbeddedAnimationPersistence, NamedAndGuidCommandsClearPreviousSource)
{
    for (unsigned command = 0; command < 5; ++command)
    {
        auto a = SourceAnimator();
        switch (command)
        {
        case 0:
            a.PlayState("name");
            break;
        case 1:
            a.PlayState(GUID::Generate());
            break;
        case 2:
            a.CrossFadeSeconds("name", 0.2f);
            break;
        case 3:
            a.CrossFadeSeconds(GUID::Generate(), 0.2f);
            break;
        case 4:
            a.PlaySection("name", 0, 1);
            break;
        }
        EXPECT_TRUE(a.clipSourceModelGuid.IsNull());
        EXPECT_EQ(a.clipSourceAnimationIndex, UINT32_MAX);
        if (command == 0 || command == 2 || command == 4)
        {
            EXPECT_TRUE(a.clipGuid.IsNull());
        }
    }
}

TEST_F(EmbeddedAnimationPersistence, SelectionApiKeepsClipAndSourcePairConsistent)
{
    Animator a;
    a.source = AnimatorPlaybackSource::Timeline;
    a.SelectEmbeddedClip(ModelGuid, 0);
    EXPECT_EQ(a.source, AnimatorPlaybackSource::Clip);
    EXPECT_EQ(a.clipGuid.ToGuid(), ClipGuid);
    EXPECT_EQ(a.clipSourceModelGuid.ToGuid(), ModelGuid);
    EXPECT_EQ(a.clipSourceAnimationIndex, 0u);

    const GUID standalone = GUID::Generate();
    a.SelectClip(standalone);
    EXPECT_EQ(a.clipGuid.ToGuid(), standalone);
    EXPECT_TRUE(a.clipSourceModelGuid.IsNull());
    EXPECT_EQ(a.clipSourceAnimationIndex, UINT32_MAX);

    // Clearing after an embedded selection leaves nothing for playback to
    // fall back to: the earlier source pair must go with the clip.
    a.SelectEmbeddedClip(ModelGuid, 0);
    a.SelectClip(GUID::Null());
    EXPECT_TRUE(a.clipGuid.IsNull());
    EXPECT_TRUE(a.clipSourceModelGuid.IsNull());
    AssetManager assets;
    bool pending = true;
    EXPECT_EQ(ResolveAnimatorClipIndex(a, GUID::Null(), assets, &pending), 0u);
    EXPECT_FALSE(pending);
}

TEST_F(EmbeddedAnimationPersistence, ClearingSourceClearsTheWholePairAndRejectsNonModelSource)
{
    const auto* schema = Scene::SceneSchemaRegistry::Find("Animator");
    ASSERT_NE(schema, nullptr);
    Scene::SceneReadContext context;
    context.Resolver = this;
    context.AssetRoot = Root;
    ECS::World world;
    const auto h = world.Create<Animator>(SourceAnimator()).GetHandle();
    std::string error;
    ASSERT_TRUE(schema->ApplyProperty(world, h, context, "clipsourcemodelguid", "0", &error));
    const auto* cleared = world.GetComponent<Animator>(h);
    EXPECT_TRUE(cleared->clipSourceModelGuid.IsNull());
    EXPECT_EQ(cleared->clipSourceAnimationIndex, UINT32_MAX);
    EXPECT_TRUE(cleared->clipGuid.IsNull());

    StandaloneGuid = GUID::Generate();
    std::ofstream(Root / "standalone.anim") << "standalone fixture";
    const std::string reference = "[guid=\"" + StandaloneGuid.ToString() + "\"]";
    const std::pair<std::string_view, std::string_view> properties[] = {
        {"clipsourcemodelguid", reference}, {"clipsourceanimationindex", "0"}};
    std::size_t failed = 0;
    EXPECT_FALSE(schema->ApplyProperties(world, h, context, properties, &error, &failed));
    EXPECT_TRUE(world.GetComponent<Animator>(h)->clipSourceModelGuid.IsNull());
}

TEST_F(EmbeddedAnimationPersistence, ColdPlaybackLoadsExactSourceAndRejectsBadIndex)
{
    ModelPath = WriteModel("source");
    const auto targetPath = WriteModel("target");
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(Root));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(ModelPath));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(targetPath));
    ModelGuid = assets.GetRegistry().GetAssetGUID(ModelPath);
    ClipGuid = ModelAsset::DeriveEmbeddedClipGuid(ModelGuid, 0);
    const auto target = assets.GetRegistry().GetAssetGUID(targetPath);
    auto targetModel = MakeShared<ModelAsset>(target, targetPath);
    ASSERT_TRUE(targetModel->Load());
    assets.RegisterLoadedAsset(target, targetModel);
    ASSERT_FALSE(targetModel->GetEmbeddedClipGuids().empty());
    ASSERT_EQ(ClipStore::Instance().GetIndexIfPresent(ClipGuid), 0u);
    ECS::World world;
    const auto h = PlaybackEntity(world, SourceAnimator(), target);
    BootstrapSceneAnimators(world, assets);
    const uint32 sourceIndex = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(sourceIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, sourceIndex);
    EXPECT_NE(sourceIndex, ClipStore::Instance().GetIndexIfPresent(targetModel->GetEmbeddedClipGuids().front()));

    auto named = SourceAnimator();
    named.PlaySection("SourceMotion", 0, 0.5f);
    named.pendingCommand = AnimatorPlaybackCommand::None; // Bootstrap uses the same selection resolver.
    const auto namedEntity = PlaybackEntity(world, named, target);
    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(namedEntity)->ClipIndex,
              ClipStore::Instance().GetIndexIfPresent(targetModel->GetEmbeddedClipGuids().front()));

    auto invalid = SourceAnimator();
    invalid.clipSourceAnimationIndex = 999;
    invalid.clipGuid.Set(ModelAsset::DeriveEmbeddedClipGuid(ModelGuid, 999));
    const auto bad = PlaybackEntity(world, invalid, target);
    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(bad)->ClipIndex, 0u);

    assets.UnloadAsset(ModelGuid);
    ClipStore::Instance().ClearForTest();
    ECS::World second;
    const auto fresh = PlaybackEntity(second, SourceAnimator(), target);
    BootstrapSceneAnimators(second, assets);
    const auto reloaded = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(reloaded, 0u);
    EXPECT_EQ(second.GetComponent<AnimatorRef>(fresh)->ClipIndex, reloaded);
}

TEST_F(EmbeddedAnimationPersistence, SourceRedirectDerivesCanonicalClipWithoutOldStore)
{
    OldModelGuid = GUID::Generate();
    Write("[scene name=\"x\" version=1]\n[entity id=\"a\"]\nAnimator.clipSourceModelGuid = [guid=\"" +
          OldModelGuid.ToString() + "\"]\nAnimator.clipSourceAnimationIndex = 0\n");
    ECS::World world;
    Load(world);
    ASSERT_FALSE(Degradation.IsDegraded());
    EXPECT_FALSE(AnyFixtureGuidUnresolved(world));
    world.Query<ECS::Read<Animator>>().Each([&](const Animator& a)
                                            {
        EXPECT_EQ(a.clipSourceModelGuid.ToGuid(),ModelGuid);
        EXPECT_EQ(a.clipGuid.ToGuid(),ClipGuid); });
}

TEST_F(EmbeddedAnimationPersistence, MissingSourceStillReportsUnresolved)
{
    const auto missing = GUID::Generate();
    Write("[scene name=\"x\" version=1]\n[entity id=\"a\"]\nAnimator.clipSourceModelGuid = [guid=\"" +
          missing.ToString() + "\"]\nAnimator.clipSourceAnimationIndex = 0\n");
    ECS::World world;
    Load(world);
    EXPECT_TRUE(IsUnresolved(world, missing));
}

TEST_F(EmbeddedAnimationPersistence, PartialAndContradictorySourcesAreRejected)
{
    const auto model = "Animator.clipSourceModelGuid = [guid=\"" + ModelGuid.ToString() + "\"]\n";
    const std::string index = "Animator.clipSourceAnimationIndex = 0\n";
    const std::string clip = "Animator.clipGuid = [guid=\"" + ModelGuid.ToString() + "\"]\n";
    const std::string active = "Animator.active = true\n";
    // One row for each refused line. Beside a complete source, only the clip that contradicts it is refused.
    const std::pair<std::string, std::size_t> blocks[] = {
        {model, 1u}, {index, 1u}, {model + index + clip, 1u}, {model + active, 1u}};
    for (const auto& [props, rows] : blocks)
    {
        Degradation = {};
        Write("[scene name=\"x\" version=1]\n[entity id=\"a\"]\n" + props);
        ECS::World world;
        Load(world);
        EXPECT_TRUE(Degradation.IsDegraded());
        EXPECT_EQ(Degradation.skips.size(), rows) << props;
    }
    auto partial = SourceAnimator();
    partial.clipSourceAnimationIndex = UINT32_MAX;
    partial.clipGuid.Clear();
    SaveAnimator(partial);
    ECS::World world;
    Degradation = {};
    Load(world);
    EXPECT_TRUE(Degradation.IsDegraded());
    // The model half, and the index that is reserved for no source.
    EXPECT_EQ(Degradation.skips.size(), 2u);
}

// Half of an embedded source never applies. A standalone clip beside it stays, in each order of the lines.
TEST_F(EmbeddedAnimationPersistence, AStandaloneClipBesideHalfOfAnEmbeddedSourceStays)
{
    const std::string model = "Animator.clipSourceModelGuid = [guid=\"" + ModelGuid.ToString() + "\"]\n";
    const std::string index = "Animator.clipSourceAnimationIndex = 0\n";
    const std::string clip = "Animator.clipGuid = [guid=\"" + ModelGuid.ToString() + "\"]\n";
    const std::pair<std::string, std::size_t> blocks[] = {
        {index + clip, 1u}, {clip + index, 1u}, {model + clip, 1u}, {model + clip + index, 2u}};
    for (const auto& [lines, refused] : blocks)
    {
        SCOPED_TRACE(lines);
        Degradation = {};
        Write("[scene name=\"x\" version=1]\n[entity id=\"a\"]\n" + lines);
        ECS::World world;
        Load(world);
        EXPECT_EQ(Degradation.skips.size(), refused);
        std::size_t animators = 0;
        world.Query<ECS::Read<Animator>>().Each([&](const Animator& animator)
                                                {
            ++animators;
            EXPECT_EQ(animator.clipGuid.ToGuid(), ModelGuid);
            EXPECT_TRUE(animator.clipSourceModelGuid.IsNull());
            EXPECT_EQ(animator.clipSourceAnimationIndex, UINT32_MAX); });
        EXPECT_EQ(animators, 1u);
    }
}

// The model and the index of a clip apply only together. A typing error in another line of the block takes neither away.
TEST_F(EmbeddedAnimationPersistence, ARefusedLineLeavesTheAnimatorItsEmbeddedClip)
{
    const std::string model = "Animator.clipSourceModelGuid = [guid=\"" + ModelGuid.ToString() + "\"]\n";
    const std::string index = "Animator.clipSourceAnimationIndex = 0\n";
    const std::string badSpeed = "Animator.speedScale = fast\n";
    const std::string badFade = "Animator.blendSeconds = short\n";
    const std::pair<std::string, std::size_t> blocks[] = {
        {badSpeed + model + index, 1u}, {model + badSpeed + index, 1u}, {model + index + badFade + badSpeed, 2u}};
    for (const auto& [lines, refused] : blocks)
    {
        SCOPED_TRACE(lines);
        Write("[scene name=\"x\" version=1]\n[entity id=\"a\"]\n" + lines);
        ECS::World world;
        Load(world);
        EXPECT_EQ(Degradation.skips.size(), refused);
        world.Query<ECS::Read<Animator>>().Each([&](const Animator& animator)
                                                {
            EXPECT_EQ(animator.clipSourceModelGuid.ToGuid(), ModelGuid);
            EXPECT_EQ(animator.clipSourceAnimationIndex, 0u);
            EXPECT_EQ(animator.clipGuid.ToGuid(), ClipGuid); });

        Scene::SceneWriteOptions options;
        options.assetRootOverride = Root;
        options.assetResolver = this;
        ASSERT_TRUE(Scene::WriteSceneFile(world, ScenePath, options));
        std::ifstream input(ScenePath);
        const std::string saved{std::istreambuf_iterator<char>(input), {}};
        EXPECT_NE(saved.find("Animator.clipSourceModelGuid = "), std::string::npos) << saved;
        EXPECT_NE(saved.find(index), std::string::npos) << saved;
        EXPECT_NE(saved.find(badSpeed), std::string::npos) << saved;
    }
}

TEST_F(EmbeddedAnimationPersistence, DirectStandaloneAssignmentReplacesStaleEmbeddedSource)
{
    StandaloneGuid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(StandaloneGuid, Root / "standalone.anim");
    clip->SetSource(AssetReference(GUID::Null(), AssetType::Model, PathToUtf8(ModelPath)), 0); // Imported .anim may retain origin info.
    clip->SetChannelsAndDurationForTest({}, 2.0f);
    ASSERT_TRUE(clip->SaveToPath(Root / "standalone.anim"));
    const auto index = ClipStore::Instance().RegisterRuntimeClip(StandaloneGuid, clip);
    auto a = SourceAnimator();
    a.clipGuid.Set(StandaloneGuid); // Existing direct game assignment.
    const auto saved = SaveAnimator(a);
    EXPECT_NE(saved.find("Animator.clipGuid ="), std::string::npos);
    EXPECT_EQ(saved.find("Animator.clipSourceModelGuid ="), std::string::npos);
    ECS::World restored;
    Load(restored);
    EXPECT_FALSE(AnyFixtureGuidUnresolved(restored));
    ASSERT_FALSE(Degradation.IsDegraded());
    AssetManager assets;
    assets.RegisterLoadedAsset(StandaloneGuid, clip);
    ECS::World world;
    const auto h = PlaybackEntity(world, a, GUID::Generate());
    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, index);
}

TEST_F(EmbeddedAnimationPersistence, RepeatedSaveRestoreRetainsSourceWithoutRuntimeClip)
{
    PublishClip();
    Save();
    ClipStore::Instance().ClearForTest();
    for (unsigned i = 0; i < 3; ++i)
    {
        ECS::World world;
        Load(world);
        EXPECT_FALSE(AnyFixtureGuidUnresolved(world));
        ASSERT_FALSE(Degradation.IsDegraded());
        Animator value;
        world.Query<ECS::Read<Animator>>().Each([&](const Animator& a)
                                                { value = a; });
        const auto text = SaveAnimator(value);
        EXPECT_NE(text.find("Animator.clipSourceModelGuid ="), std::string::npos);
        EXPECT_EQ(value.clipGuid.ToGuid(), ClipGuid);
    }
}

TEST_F(EmbeddedAnimationPersistence, WorldSnapshotPreservesTypedSourcePair)
{
    ECS::World source;
    source.Create<Animator>(SourceAnimator());
    const auto bytes = source.SerializeWorld();
    source.Clear();
    ECS::World restored;
    restored.DeserializeWorld(bytes);
    unsigned count = 0;
    restored.Query<ECS::Read<Animator>>().Each([&](const Animator& a)
                                               {
        ++count;
        EXPECT_EQ(a.clipSourceModelGuid.ToGuid(),ModelGuid);
        EXPECT_EQ(a.clipSourceAnimationIndex,0u);
        EXPECT_EQ(a.clipGuid.ToGuid(),ClipGuid); });
    EXPECT_EQ(count, 1u);
}

TEST_F(EmbeddedAnimationPersistence, PendingSourceRetriesThroughExistingCommandOwner)
{
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ECS::World world;
    auto authored = SourceAnimator();
    authored.seekTimeSeconds = 0.375f;
    const auto h = PlaybackEntity(world, authored, GUID::Generate());
    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    ASSERT_TRUE(model->Load());
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, ClipStore::Instance().GetIndexIfPresent(ClipGuid));
    EXPECT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, h), authored.seekTimeSeconds);

    // An ordinary Play of the same clip or of another clip starts at zero,
    // not at the old authored seek.
    {
        AnimatorRef seeked = Playback::Snapshot(world, h);
        seeked.AnchorTime = 0.6f;
        Playback::Reanchor(world, h, seeked);
    }
    auto replay = *world.GetComponent<Animator>(h);
    replay.PlayState(ClipGuid);
    world.AddComponentImmediate(h, replay);
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, h), 0.0f);
    const auto otherGuid = GUID::Generate();
    auto other = MakeShared<AnimationClip>(otherGuid, Root / "other.anim");
    other->SetChannelsAndDurationForTest({}, 1.0f);
    ClipStore::Instance().RegisterRuntimeClip(otherGuid, other);
    replay.PlayState(otherGuid);
    world.AddComponentImmediate(h, replay);
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, h), 0.0f);
}

// A runtime spawn can receive Play before the scene queues the target or loads its model.
TEST_F(EmbeddedAnimationPersistence, AReadyClipWaitsForAColdTargetBeforeTheSceneQueuesIt)
{
    PublishClip();
    const auto path = WriteModel("target");
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(Root));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(path));
    const auto target = assets.GetRegistry().GetAssetGUID(path);
    ASSERT_FALSE(target.IsNull());
    ASSERT_FALSE(assets.IsAssetLoaded(target));

    ECS::World world;
    MeshRenderer mesh;
    mesh.modelAssetGuid.Set(target);
    Animator play;
    play.autoPlayOnEnterPlayMode = false;
    play.PlayState(ClipGuid);
    const auto root = world.Create<Animator, MeshRenderer>(play, mesh).GetHandle();

    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(root)->pendingCommand, AnimatorPlaybackCommand::Play);

    world.AddComponentImmediate(root, SkeletonRef{});
    world.AddComponentImmediate(root, AnimatorRef{});
    ProcessClipAnimatorCommands(world, assets);
    const uint32 clip = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(clip, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(root)->ClipIndex, clip);
    EXPECT_EQ(world.GetComponent<Animator>(root)->pendingCommand, AnimatorPlaybackCommand::None);
}

// The source clip can be ready before the target model supplies its pose components.
TEST_F(EmbeddedAnimationPersistence, AReadyClipWaitsForItsLoadingTarget)
{
    PublishClip();
    AssetManager assets;
    const GUID target = GUID::Generate();
    auto model = MakeShared<PendingModel>(target, Root / "body.fbx");
    model->MarkPending();
    assets.RegisterLoadedAsset(target, model);

    ECS::World world;
    MeshRenderer mesh;
    mesh.modelAssetGuid.Set(target);
    Animator play;
    play.autoPlayOnEnterPlayMode = false;
    play.PlayState(ClipGuid);
    const auto manual = world.Create<Animator, MeshRenderer>(play, mesh).GetHandle();
    const auto stopped = world.Create<Animator, MeshRenderer>(play, mesh).GetHandle();
    const auto rigid = world.Create<Animator, MeshRenderer>(play, mesh).GetHandle();
    auto autoplay = SourceAnimator();
    autoplay.seekTimeSeconds = 0.375f;
    const auto automatic = world.Create<Animator, MeshRenderer>(autoplay, mesh).GetHandle();

    BootstrapSceneAnimators(world, assets);
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(manual)->pendingCommand, AnimatorPlaybackCommand::Play);
    EXPECT_EQ(world.GetComponent<Animator>(automatic)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
    world.GetComponentForWrite<Animator>(stopped)->pendingCommand = AnimatorPlaybackCommand::Stop;
    ProcessClipAnimatorCommands(world, assets);

    model->SetMeshesForTest({});
    for (auto root : {manual, stopped, automatic})
    {
        world.AddComponentImmediate(root, SkeletonRef{});
        world.AddComponentImmediate(root, AnimatorRef{});
    }
    ProcessClipAnimatorCommands(world, assets);
    const uint32 clip = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(clip, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(manual)->ClipIndex, clip);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(automatic)->ClipIndex, clip);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(automatic)->AnchorTime, 0.375f);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(stopped)->ClipIndex, 0u);
    for (auto root : {manual, stopped, automatic, rigid})
        EXPECT_EQ(world.GetComponent<Animator>(root)->pendingCommand, AnimatorPlaybackCommand::None);
}

// So the start at a load's reveal finds it taken, or still pending.
TEST_F(EmbeddedAnimationPersistence, AStopOrPauseWaitsForItsLoadingTargetAndTheStartLeavesIt)
{
    PublishClip();
    AssetManager assets;
    const GUID target = GUID::Generate();
    auto model = MakeShared<PendingModel>(target, Root / "body.fbx");
    model->MarkPending();
    assets.RegisterLoadedAsset(target, model);

    ECS::World world;
    MeshRenderer mesh;
    mesh.modelAssetGuid.Set(target);
    const auto stopped = world.Create<Animator, MeshRenderer>(SourceAnimator(), mesh).GetHandle();
    const auto paused = world.Create<Animator, MeshRenderer>(SourceAnimator(), mesh).GetHandle();
    world.GetComponentForWrite<Animator>(stopped)->Stop();
    world.GetComponentForWrite<Animator>(paused)->Pause();
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(stopped)->pendingCommand, AnimatorPlaybackCommand::Stop);
    EXPECT_EQ(world.GetComponent<Animator>(paused)->pendingCommand, AnimatorPlaybackCommand::Pause);

    model->SetMeshesForTest({});
    for (auto root : {stopped, paused})
    {
        world.AddComponentImmediate(root, SkeletonRef{});
        world.AddComponentImmediate(root, AnimatorRef{});
    }
    ProcessClipAnimatorCommands(world, assets);
    BootstrapSceneAnimators(world, assets);
    for (auto root : {stopped, paused})
    {
        EXPECT_EQ(world.GetComponent<Animator>(root)->pendingCommand, AnimatorPlaybackCommand::None);
        EXPECT_EQ(world.GetComponent<AnimatorRef>(root)->ClipIndex, 0u);
        EXPECT_TRUE(world.GetComponent<AnimatorRef>(root)->IsPaused());
    }
}

namespace
{

// Registers a clip of two seconds, which selects it for `animator`, and returns its index.
uint32 SelectNewClip(Animator& animator, const std::filesystem::path& source)
{
    const GUID guid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(guid, source);
    clip->SetChannelsAndDurationForTest({}, 2.0f);
    animator.SelectClip(guid);
    return ClipStore::Instance().RegisterRuntimeClip(guid, clip);
}

} // namespace

// Riders on a mount. The start of the mount writes the parts below it, but none that a rider's command or start decided.
TEST_F(EmbeddedAnimationPersistence, ANestedAnimatorAndTheOneAboveItStartEachByItsOwnCommands)
{
    PublishClip();
    AssetManager assets;
    ECS::World world;
    Animator nested;
    const uint32 nestedIndex = SelectNewClip(nested, ModelPath);
    Animator still = nested;
    still.autoPlayOnEnterPlayMode = false;
    Animator atRest;
    atRest.autoPlayOnEnterPlayMode = false;
    const auto ground = world.Create<MeshRenderer>(MeshRenderer{}).GetHandle();
    const auto firstRider = PlaybackEntity(world, nested, GUID::Generate());
    const auto mount = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
    const auto rider = PlaybackEntity(world, nested, GUID::Generate());
    const auto bird = PlaybackEntity(world, atRest, GUID::Generate());
    const auto stoppedRider = PlaybackEntity(world, nested, GUID::Generate());
    const auto pausedRider = PlaybackEntity(world, nested, GUID::Generate());
    const auto playedRider = PlaybackEntity(world, still, GUID::Generate());
    // The starts follow the storage: the add of its Parent stores the first rider before the mount, the others after.
    world.AddComponentImmediate(firstRider, Parent{mount});
    world.AddComponentImmediate(mount, Parent{ground});
    for (const auto child : {rider, stoppedRider, pausedRider, playedRider})
        world.AddComponentImmediate(child, Parent{mount});
    world.AddComponentImmediate(bird, Parent{rider});
    world.GetComponentForWrite<Animator>(stoppedRider)->Stop();
    world.GetComponentForWrite<Animator>(pausedRider)->Pause();
    world.GetComponentForWrite<Animator>(playedRider)->pendingCommand = AnimatorPlaybackCommand::Play;
    ProcessClipAnimatorCommands(world, assets);
    ASSERT_TRUE(world.GetComponent<AnimatorRef>(stoppedRider)->IsPaused());
    ASSERT_EQ(world.GetComponent<AnimatorRef>(playedRider)->ClipIndex, nestedIndex);
    const uint32 playedSerial = world.GetComponent<AnimatorRef>(playedRider)->PlaybackSerial;

    BootstrapSceneAnimators(world, assets);
    const uint32 mountIndex = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(mountIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(mount)->ClipIndex, mountIndex) << "a rider's Stop is no command of the mount's";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(firstRider)->ClipIndex, nestedIndex) << "started before the mount";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(rider)->ClipIndex, nestedIndex) << "started after the mount";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(bird)->ClipIndex, nestedIndex) << "the nearest Animator that starts gives the clip";
    for (const auto held : {stoppedRider, pausedRider})
    {
        EXPECT_EQ(world.GetComponent<AnimatorRef>(held)->ClipIndex, 0u);
        EXPECT_TRUE(world.GetComponent<AnimatorRef>(held)->IsPaused());
    }
    EXPECT_EQ(world.GetComponent<AnimatorRef>(playedRider)->ClipIndex, nestedIndex);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(playedRider)->PlaybackSerial, playedSerial);

    const uint32 mountSerial = world.GetComponent<AnimatorRef>(mount)->PlaybackSerial;
    const uint32 riderSerial = world.GetComponent<AnimatorRef>(rider)->PlaybackSerial;
    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(mount)->PlaybackSerial, mountSerial) << "one that plays does not start again";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(rider)->PlaybackSerial, riderSerial);
}

// A host can start an Animator whose entity was destroyed: its pose subtree is empty.
TEST_F(EmbeddedAnimationPersistence, AStartWithoutAPoseSubtreeChangesNothing)
{
    PublishClip();
    AssetManager assets;
    ECS::World world;
    Components::ParentRelationIndex parentIndex;
    std::vector<ECS::EntityHandle> subtree;
    CollectPoseSubtree(world, ECS::EntityHandle{}, parentIndex, subtree);
    ASSERT_TRUE(subtree.empty());

    Animator animator = SourceAnimator();
    animator.pendingCommand = AnimatorPlaybackCommand::Autoplay;
    StartAnimatorFromSource(world, assets, animator, subtree);
    EXPECT_EQ(animator.pendingCommand, AnimatorPlaybackCommand::Autoplay);
    EXPECT_TRUE(subtree.empty());
}

// Every part of the outer Animator lies under a nested one, whose own start is off.
TEST_F(EmbeddedAnimationPersistence, AnAnimatorWithNoPartOfItsOwnStartsUnlessItWasStopped)
{
    PublishClip();
    AssetManager assets;
    ECS::World world;
    Animator still;
    still.autoPlayOnEnterPlayMode = false;
    const auto stopped = world.Create<Animator>(SourceAnimator()).GetHandle();
    const auto free = world.Create<Animator>(SourceAnimator()).GetHandle();
    const auto stoppedPart = PlaybackEntity(world, still, GUID::Generate());
    const auto freePart = PlaybackEntity(world, still, GUID::Generate());
    world.AddComponentImmediate(stoppedPart, Parent{stopped});
    world.AddComponentImmediate(freePart, Parent{free});
    world.GetComponentForWrite<Animator>(stopped)->Stop();
    ProcessClipAnimatorCommands(world, assets);

    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(stoppedPart)->ClipIndex, 0u);
    EXPECT_EQ(world.GetComponent<Animator>(stopped)->pendingCommand, AnimatorPlaybackCommand::None);
    EXPECT_NE(world.GetComponent<AnimatorRef>(freePart)->ClipIndex, 0u);

    const uint32 freeSerial = world.GetComponent<AnimatorRef>(freePart)->PlaybackSerial;
    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(freePart)->PlaybackSerial, freeSerial) << "it plays already";
}

// A mount, a rider and a bird on the rider, stored in each order. The bird has no start of its own, or a start with
// nothing to play.
TEST_F(EmbeddedAnimationPersistence, NestedAnimatorsStartAlikeInEveryHostAndEveryOrder)
{
    PublishClip();
    AssetManager assets;
    Animator nested;
    const uint32 nestedIndex = SelectNewClip(nested, ModelPath);
    const uint32 mountIndex = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(mountIndex, 0u);
    const auto expectEachItsClipWith = [&](bool birdStarts, void (*start)(ECS::World&, AssetManager&), const char* host)
    {
        Animator birdAnimator;
        birdAnimator.autoPlayOnEnterPlayMode = birdStarts;
        std::array order{0u, 1u, 2u};
        do
        {
            SCOPED_TRACE(testing::Message() << host << ", stored as " << order[0] << order[1] << order[2]
                                            << (birdStarts ? ", the bird starts" : ""));
            ECS::World world;
            const auto ground = world.Create<MeshRenderer>(MeshRenderer{}).GetHandle();
            const auto mount = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
            const auto rider = PlaybackEntity(world, nested, GUID::Generate());
            const auto bird = PlaybackEntity(world, birdAnimator, GUID::Generate());
            const std::array children{mount, rider, bird};
            const std::array parents{ground, mount, rider};
            // The add of its Parent stores an entity behind those that have one.
            for (const uint32 which : order)
                world.AddComponentImmediate(children[which], Parent{parents[which]});
            start(world, assets);
            EXPECT_EQ(world.GetComponent<AnimatorRef>(mount)->ClipIndex, mountIndex);
            EXPECT_EQ(world.GetComponent<AnimatorRef>(rider)->ClipIndex, nestedIndex);
            EXPECT_EQ(world.GetComponent<AnimatorRef>(bird)->ClipIndex, nestedIndex) << "the clip of the nearest start";
        } while (std::ranges::next_permutation(order).found);
    };
    const auto expectEachItsClip = [&](void (*start)(ECS::World&, AssetManager&), const char* host)
    {
        expectEachItsClipWith(false, start, host);
        expectEachItsClipWith(true, start, host);
    };
    expectEachItsClip([](ECS::World& world, AssetManager& manager) { BootstrapSceneAnimators(world, manager); }, "reveal");
    expectEachItsClip(
        [](ECS::World& world, AssetManager& manager)
        {
            QueueSceneAnimatorStarts(world, nullptr);
            ProcessClipAnimatorCommands(world, manager);
        },
        "queued starts");
#if defined(EMBEDDED_ANIMATION_EDITOR_TESTS)
    expectEachItsClip(&EnterPlay, "the Editor's start of play");
#endif
}

// One Animator is off by its entity, one by the entity above it and one by its component. The start of the scene leaves
// them at rest, and each one starts when it comes on. One that does not play on enter stays at rest, also when the game
// says so only while it is off.
TEST_F(EmbeddedAnimationPersistence, AnAnimatorThatIsSwitchedOffStartsWhenItComesOnInEveryHost)
{
    PublishClip();
    AssetManager assets;
    Animator still = SourceAnimator();
    still.autoPlayOnEnterPlayMode = false;
    const auto expectTheStartsWith = [&](void (*start)(ECS::World&, AssetManager&), const char* host)
    {
        SCOPED_TRACE(host);
        ECS::World world;
        const auto zone = world.Create<MeshRenderer>(MeshRenderer{}).GetHandle();
        const auto entityOff = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
        const auto inTheZone = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
        const auto componentOff = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
        const auto stillInTheZone = PlaybackEntity(world, still, GUID::Generate());
        const auto takenBack = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
        world.AddComponentImmediate(takenBack, Parent{zone});
        world.AddComponentImmediate(inTheZone, Parent{zone});
        world.AddComponentImmediate(stillInTheZone, Parent{zone});
        ECS::Entity(&world, zone).SetEnabled(false);
        ECS::Entity(&world, entityOff).SetEnabled(false);
        ECS::Entity(&world, componentOff).SetEnabled<Animator>(false);
        ECS::DisabledInHierarchySystem{}.Update(world, 0.0f);
        start(world, assets);
        ProcessClipAnimatorCommands(world, assets);
        for (const auto entity : {entityOff, inTheZone, componentOff, stillInTheZone, takenBack})
            EXPECT_EQ(world.GetComponent<AnimatorRef>(entity)->ClipIndex, 0u);
        world.GetComponentForWrite<Animator>(takenBack)->autoPlayOnEnterPlayMode = false;

        ECS::Entity(&world, zone).SetEnabled(true);
        ECS::Entity(&world, entityOff).SetEnabled(true);
        ECS::Entity(&world, componentOff).SetEnabled<Animator>(true);
        ECS::DisabledInHierarchySystem{}.Update(world, 0.0f);
        ProcessClipAnimatorCommands(world, assets);
        for (const auto entity : {entityOff, inTheZone, componentOff})
            EXPECT_NE(world.GetComponent<AnimatorRef>(entity)->ClipIndex, 0u);
        for (const auto entity : {stillInTheZone, takenBack})
            EXPECT_EQ(world.GetComponent<AnimatorRef>(entity)->ClipIndex, 0u);
    };
    expectTheStartsWith([](ECS::World& world, AssetManager& manager) { BootstrapSceneAnimators(world, manager); },
                        "reveal");
    expectTheStartsWith([](ECS::World& world, AssetManager&) { QueueSceneAnimatorStarts(world, nullptr); },
                        "queued starts");
#if defined(EMBEDDED_ANIMATION_EDITOR_TESTS)
    expectTheStartsWith(&EnterPlay, "the Editor's start of play");
#endif
}

// The rider's Animator is switched off, so the rider is a part of the mount until it comes on. Then its own clip
// starts.
TEST_F(EmbeddedAnimationPersistence, APartWhoseAnimatorIsSwitchedOffPlaysTheClipOfTheOneAboveIt)
{
    PublishClip();
    AssetManager assets;
    ECS::World world;
    Animator nested;
    const uint32 nestedIndex = SelectNewClip(nested, ModelPath);
    const auto mount = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
    const auto rider = PlaybackEntity(world, nested, GUID::Generate());
    world.AddComponentImmediate(rider, Parent{mount});
    ECS::Entity(&world, rider).SetEnabled<Animator>(false);
    BootstrapSceneAnimators(world, assets);
    const uint32 mountIndex = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(mountIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(mount)->ClipIndex, mountIndex);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(rider)->ClipIndex, mountIndex);

    ECS::Entity(&world, rider).SetEnabled<Animator>(true);
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(mount)->ClipIndex, mountIndex);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(rider)->ClipIndex, nestedIndex);
}

// A handler of Ready commands the riders, and the reveal comes in the same frame.
TEST_F(EmbeddedAnimationPersistence, ThePendingCommandOfANestedAnimatorHoldsWhenTheOneAboveItStarts)
{
    PublishClip();
    AssetManager assets;
    ECS::World world;
    Animator nested;
    const uint32 nestedIndex = SelectNewClip(nested, ModelPath);
    const auto mount = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
    const auto paused = PlaybackEntity(world, nested, GUID::Generate());
    const auto played = PlaybackEntity(world, nested, GUID::Generate());
    for (const auto rider : {paused, played})
        world.AddComponentImmediate(rider, Parent{mount});
    world.GetComponentForWrite<Animator>(paused)->Pause();
    world.GetComponentForWrite<Animator>(played)->pendingCommand = AnimatorPlaybackCommand::Play;

    BootstrapSceneAnimators(world, assets);
    EXPECT_NE(world.GetComponent<AnimatorRef>(mount)->ClipIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(played)->ClipIndex, 0u) << "its own command gives it a clip";
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(paused)->ClipIndex, 0u) << "frozen in the clip of the mount";
    EXPECT_TRUE(world.GetComponent<AnimatorRef>(paused)->IsPaused());
    EXPECT_EQ(world.GetComponent<AnimatorRef>(played)->ClipIndex, nestedIndex);
}

// The mount's own Stop is pending when the rider's start comes.
TEST_F(EmbeddedAnimationPersistence, ACommandOfTheOuterAnimatorHoldsOverAStartBelowIt)
{
    PublishClip();
    AssetManager assets;
    Animator nested;
    SelectNewClip(nested, ModelPath);
    for (const bool queued : {false, true})
        for (const bool riderFirst : {false, true})
        {
            SCOPED_TRACE(testing::Message() << (queued ? "queued start" : "reveal") << ", the "
                                            << (riderFirst ? "rider" : "mount") << " is stored first");
            ECS::World world;
            const auto ground = world.Create<MeshRenderer>(MeshRenderer{}).GetHandle();
            const auto mount = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
            const auto rider = PlaybackEntity(world, nested, GUID::Generate());
            world.AddComponentImmediate(riderFirst ? rider : mount, Parent{riderFirst ? mount : ground});
            world.AddComponentImmediate(riderFirst ? mount : rider, Parent{riderFirst ? ground : mount});
            world.GetComponentForWrite<Animator>(mount)->Stop();
            if (queued)
                QueueSceneAnimatorStarts(world, nullptr);
            else
                BootstrapSceneAnimators(world, assets);

            ProcessClipAnimatorCommands(world, assets);
            EXPECT_EQ(world.GetComponent<AnimatorRef>(mount)->ClipIndex, 0u);
            EXPECT_EQ(world.GetComponent<AnimatorRef>(rider)->ClipIndex, 0u) << "a Stop writes every part below";
            EXPECT_EQ(world.GetComponent<Animator>(rider)->pendingCommand, AnimatorPlaybackCommand::None);
        }
}

TEST_F(EmbeddedAnimationPersistence, ASeekOpensItsOwnStoppedAnimatorToAStartAndNoNestedOne)
{
    constexpr float32 kSeekSeconds = 0.5f;
    PublishClip();
    AssetManager assets;
    ECS::World world;
    Animator nested;
    const uint32 nestedIndex = SelectNewClip(nested, ModelPath);
    const auto soughtMount = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
    const auto stoppedRider = PlaybackEntity(world, nested, GUID::Generate());
    const auto mount = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
    const auto soughtRider = PlaybackEntity(world, nested, GUID::Generate());
    world.AddComponentImmediate(stoppedRider, Parent{soughtMount});
    world.AddComponentImmediate(soughtRider, Parent{mount});
    world.GetComponentForWrite<Animator>(stoppedRider)->Stop();
    world.GetComponentForWrite<Animator>(soughtRider)->Stop();
    ProcessClipAnimatorCommands(world, assets);
    world.GetComponentForWrite<Animator>(soughtMount)->Seek(kSeekSeconds);
    world.GetComponentForWrite<Animator>(soughtRider)->Seek(kSeekSeconds);
    ProcessClipAnimatorCommands(world, assets);

    BootstrapSceneAnimators(world, assets);
    EXPECT_NE(world.GetComponent<AnimatorRef>(soughtMount)->ClipIndex, 0u);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(soughtMount)->AnchorTime, kSeekSeconds);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(stoppedRider)->ClipIndex, 0u) << "the mount's Seek is none of the rider's";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(soughtRider)->ClipIndex, nestedIndex);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(soughtRider)->AnchorTime, kSeekSeconds);
}

TEST_F(EmbeddedAnimationPersistence, ReplayingATrackedClipRecordsTheNewSpeedWithoutAllocating)
{
    PublishClip();
    AssetManager assets;
    ECS::World world;
    const auto root = PlaybackEntity(world, SourceAnimator(), ModelGuid);
    Components::ParentRelationIndex parentIndex;
    ClipCommandScratch scratch;
    world.GetComponentForWrite<Animator>(root)->pendingCommand = AnimatorPlaybackCommand::Play;
    ProcessClipAnimatorCommands(world, assets, parentIndex, scratch);
    ASSERT_NE(world.GetComponent<ClipPlaybackState>(root), nullptr);
    ASSERT_NE(world.GetComponent<AnimatorRef>(root)->ClipIndex, 0u);

    auto* animator = world.GetComponentForWrite<Animator>(root);
    animator->speedScale = 2.0f;
    animator->pendingCommand = AnimatorPlaybackCommand::Play;
    std::uint64_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ProcessClipAnimatorCommands(world, assets, parentIndex, scratch);
        requests = scope.Count();
    }
    EXPECT_EQ(world.GetComponent<Animator>(root)->pendingCommand, AnimatorPlaybackCommand::None);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(root)->Speed, 2.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<ClipPlaybackState>(root)->appliedSpeedScale, 2.0f);
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// A clip command waits while its source loads. With a kept parent index and list, the waiting frame asks no
// memory, also with a child and other parented entities in the World.
TEST_F(EmbeddedAnimationPersistence, AWaitingClipCommandAsksNoMemoryWithAKeptIndex)
{
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ECS::World world;
    const auto h = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
    world.AddComponentImmediate(world.CreateEntity(), Parent{h});
    for (int pair = 0; pair < 16; ++pair)
        world.AddComponentImmediate(world.CreateEntity(), Parent{world.CreateEntity()});
    BootstrapSceneAnimators(world, assets);
    ASSERT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay);

    Components::ParentRelationIndex parentIndex;
    ClipCommandScratch scratch;
    ProcessClipAnimatorCommands(world, assets, parentIndex, scratch);
    std::uint64_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ProcessClipAnimatorCommands(world, assets, parentIndex, scratch);
        requests = scope.Count();
    }
    RecordProperty("requests", std::to_string(requests));
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
    ASSERT_FALSE(scratch.Subtree.empty());
    EXPECT_EQ(scratch.Subtree.front(), h);
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// Checking whether a clip GUID has metadata in the registry must not copy its AssetMetadata record,
// either for a direct GUID or through a redirect; registered standalone clips still resolve through
// ResolveClipIndex.
TEST_F(EmbeddedAnimationPersistence, ResolvePlaybackClipIndexChecksMetadataWithoutCopyingRecord)
{
    const auto assetsRoot = Root / "Assets";
    std::filesystem::create_directories(assetsRoot);
    // Long name and path exceed small-string capacity so copying AssetMetadata always allocates.
    const auto failedPath = assetsRoot / "unloaded_standalone_animation_clip_metadata_copy_check.anim";
    std::ofstream(failedPath) << "not valid animation json";

    const auto directValidPath = assetsRoot / "direct_standalone_animation_clip_resolution_check.anim";
    const auto redirectValidPath = assetsRoot / "redirected_standalone_animation_clip_resolution_check.anim";
    {
        auto directClip = MakeShared<AnimationClip>(GUID::Generate(), directValidPath);
        directClip->SetChannelsAndDurationForTest({}, 1.5f);
        ASSERT_TRUE(directClip->SaveToPath(directValidPath));

        auto redirectClip = MakeShared<AnimationClip>(GUID::Generate(), redirectValidPath);
        redirectClip->SetChannelsAndDurationForTest({}, 2.5f);
        ASSERT_TRUE(redirectClip->SaveToPath(redirectValidPath));
    }

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(assetsRoot, nullptr, Root / "AssetDatabase.assetdb", Root / ".Cache" / "AssetDatabase"));
    assets.GetRegistry().WaitForStartupScan();
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(failedPath));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(directValidPath));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(redirectValidPath));

    const GUID failedGuid = assets.GetRegistry().GetAssetGUID(failedPath);
    const GUID directValidGuid = assets.GetRegistry().GetAssetGUID(directValidPath);
    const GUID redirectValidGuid = assets.GetRegistry().GetAssetGUID(redirectValidPath);
    ASSERT_FALSE(failedGuid.IsNull());
    ASSERT_FALSE(directValidGuid.IsNull());
    ASSERT_FALSE(redirectValidGuid.IsNull());

    const GUID redirectedFailedGuid = GUID::Generate();
    const GUID redirectedValidGuid = GUID::Generate();
    ASSERT_TRUE(assets.GetRegistry().AddRedirect(redirectedFailedGuid, failedGuid));
    ASSERT_TRUE(assets.GetRegistry().AddRedirect(redirectedValidGuid, redirectValidGuid));

    // Registered standalone clips still load through ResolvePlaybackClipIndex (direct and redirected).
    bool pending = true;
    const uint32_t directIndex =
        ResolvePlaybackClipIndex(directValidGuid, GUID::Null(), GUID::Null(), assets, &pending);
    EXPECT_NE(directIndex, 0u);
    EXPECT_FALSE(pending);
    EXPECT_EQ(directIndex, ClipStore::Instance().GetIndexIfPresent(directValidGuid));

    pending = true;
    const uint32_t redirectedIndex =
        ResolvePlaybackClipIndex(redirectedValidGuid, GUID::Null(), GUID::Null(), assets, &pending);
    EXPECT_NE(redirectedIndex, 0u);
    EXPECT_FALSE(pending);
    EXPECT_EQ(redirectedIndex, ClipStore::Instance().GetIndexIfPresent(redirectedValidGuid));

    std::vector<std::string> lines;
    std::uint64_t directRequests = 0;
    std::uint64_t playbackRequests = 0;
    std::uint64_t redirectDirectRequests = 0;
    std::uint64_t redirectPlaybackRequests = 0;
    uint32_t directSum = 0;
    uint32_t playbackSum = 0;
    uint32_t redirectDirectSum = 0;
    uint32_t redirectPlaybackSum = 0;
    bool playbackAnyPending = false;
    bool redirectAnyPending = false;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Critical);
        // Warm the failed clip once: its load is then refused (IsLoadSuppressed), GetAsset stays
        // null and ClipStore holds no entry.
        ASSERT_EQ(ResolveClipIndex(failedGuid, assets), 0u);
        ASSERT_EQ(assets.GetAsset(failedGuid), nullptr);
        ASSERT_EQ(ClipStore::Instance().GetIndexIfPresent(failedGuid), 0u);
        ASSERT_TRUE(assets.GetRegistry().HasAssetMetadata(failedGuid));
        ASSERT_TRUE(assets.GetRegistry().HasAssetMetadata(redirectedFailedGuid));

        constexpr int kRepeats = 8;
        {
            Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            for (int i = 0; i < kRepeats; ++i)
                directSum += ResolveClipIndex(failedGuid, assets);
            directRequests = scope.Count();
        }
        {
            Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            for (int i = 0; i < kRepeats; ++i)
            {
                bool callPending = true;
                playbackSum += ResolvePlaybackClipIndex(failedGuid, GUID::Null(), GUID::Null(), assets, &callPending);
                playbackAnyPending = playbackAnyPending || callPending;
            }
            playbackRequests = scope.Count();
        }
        {
            Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            for (int i = 0; i < kRepeats; ++i)
                redirectDirectSum += ResolveClipIndex(redirectedFailedGuid, assets);
            redirectDirectRequests = scope.Count();
        }
        {
            Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            for (int i = 0; i < kRepeats; ++i)
            {
                bool callPending = true;
                redirectPlaybackSum +=
                    ResolvePlaybackClipIndex(redirectedFailedGuid, GUID::Null(), GUID::Null(), assets, &callPending);
                redirectAnyPending = redirectAnyPending || callPending;
            }
            redirectPlaybackRequests = scope.Count();
        }
    }
    assets.Shutdown();

    EXPECT_EQ(directSum, 0u);
    EXPECT_EQ(playbackSum, 0u);
    EXPECT_FALSE(playbackAnyPending);
    EXPECT_EQ(redirectDirectSum, 0u);
    EXPECT_EQ(redirectPlaybackSum, 0u);
    EXPECT_FALSE(redirectAnyPending);
    RecordProperty("direct_requests", std::to_string(directRequests));
    RecordProperty("playback_requests", std::to_string(playbackRequests));
    RecordProperty("redirect_direct_requests", std::to_string(redirectDirectRequests));
    RecordProperty("redirect_playback_requests", std::to_string(redirectPlaybackRequests));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(playbackRequests, directRequests);
    EXPECT_EQ(redirectPlaybackRequests, redirectDirectRequests);
}

// A scene authored before the source pair existed carries only the derived
// embedded GUID. No registry record resolves it, so playback waits for the
// container that registers it instead of giving up on the first miss.
TEST_F(EmbeddedAnimationPersistence, LegacyDerivedClipGuidWaitsForItsContainer)
{
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ECS::World world;
    Animator legacy;
    legacy.clipGuid.Set(ClipGuid);
    const auto h = PlaybackEntity(world, legacy, ModelGuid);
    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
    ASSERT_TRUE(model->Load());
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None);
    EXPECT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, ClipStore::Instance().GetIndexIfPresent(ClipGuid));
}

TEST_F(EmbeddedAnimationPersistence, ExplicitPauseAndStopSupersedePendingAutoplay)
{
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ECS::World world;
    const auto paused = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
    const auto stopped = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
    BootstrapSceneAnimators(world, assets);
    ASSERT_EQ(world.GetComponent<Animator>(paused)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
    ASSERT_EQ(world.GetComponent<Animator>(stopped)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
    world.GetComponentForWrite<Animator>(paused)->Pause();
    world.GetComponentForWrite<Animator>(stopped)->Stop();
    ProcessClipAnimatorCommands(world, assets);
    ASSERT_TRUE(model->Load());
    ProcessClipAnimatorCommands(world, assets);
    for (const auto h : {paused, stopped})
    {
        EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None);
        EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
        EXPECT_TRUE(world.GetComponent<AnimatorRef>(h)->IsPaused());
    }
}

TEST_F(EmbeddedAnimationPersistence, ASeekSetsWhereAPendingStartBegins)
{
    constexpr float32 kSeekSeconds = 0.5f;
    constexpr float32 kSectionStartSeconds = 0.25f;
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ECS::World world;
    Animator withSection = SourceAnimator();
    withSection.sectionStartSeconds = kSectionStartSeconds;
    withSection.sectionEndSeconds = 1.0f;
    const auto whole = PlaybackEntity(world, SourceAnimator(), GUID::Generate());
    const auto section = PlaybackEntity(world, withSection, GUID::Generate());
    BootstrapSceneAnimators(world, assets);
    for (const auto h : {whole, section})
    {
        ASSERT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
        world.GetComponentForWrite<Animator>(h)->Seek(kSeekSeconds);
    }
    ProcessClipAnimatorCommands(world, assets);
    ASSERT_TRUE(model->Load());
    ProcessClipAnimatorCommands(world, assets);
    for (const auto h : {whole, section})
        EXPECT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(whole)->AnchorTime, kSeekSeconds);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(section)->AnchorTime, kSectionStartSeconds);
}

// A library whose clip is embedded in a model: the library names the clip by its derived GUID, so
// playback waits for the model that registers it instead of staying at rest for good.
namespace
{

SharedPtr<Animation::AnimationLibrary> LibraryOf(const GUID& clipGuid)
{
    const std::string json = R"({"schemaVersion":1,"assetType":"AnimationLibrary","animations":[{"name":"Motion","assetGuid":")"
        + clipGuid.ToString() + R"(","type":"Animation","loop":true}]})";
    auto library = MakeShared<Animation::AnimationLibrary>(GUID::Generate(), "embedded.animlib");
    EXPECT_TRUE(library->LoadFromData(Vector<uint8>(json.begin(), json.end())));
    return library;
}

SharedPtr<Animation::AnimationController> ControllerOf(const GUID& clipGuid)
{
    const std::string json = R"({"entryState":"Run","states":[{"name":"Run","motion":{"assetGuid":")"
        + clipGuid.ToString() + R"(","type":"Animation"}}]})";
    auto controller = MakeShared<Animation::AnimationController>(GUID::Generate(), "embedded.animcontroller");
    EXPECT_TRUE(controller->LoadFromData(Vector<uint8>(json.begin(), json.end())));
    return controller;
}

Animator ControllerAnimator(const GUID& controllerGuid)
{
    Animator animator;
    animator.source = AnimatorPlaybackSource::Controller;
    animator.controllerGuid.Set(controllerGuid);
    return animator;
}

Animator LibraryAnimator(const GUID& libraryGuid)
{
    Animator animator;
    animator.source = AnimatorPlaybackSource::Library;
    animator.libraryGuid.Set(libraryGuid);
    return animator;
}

} // namespace

// The runtime hosts (the Player) start a library or a controller through the same path as the
// editor's play mode: no editor code, and no "only Clip playback" refusal.
TEST_F(EmbeddedAnimationPersistence, RuntimeLibrarySourceStartsWithoutEditorCode)
{
    PublishClip();
    AssetManager assets;
    const auto library = LibraryOf(ClipGuid);
    assets.RegisterLoadedAsset(library->GetGUID(), library);
    ECS::World world;
    const auto h = PlaybackEntity(world, LibraryAnimator(library->GetGUID()), GUID::Generate());
    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, ClipStore::Instance().GetIndexIfPresent(ClipGuid))
        << "the runtime start left a library-sourced Animator at rest";
    EXPECT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
}

TEST_F(EmbeddedAnimationPersistence, RuntimeControllerSourceStartsWithoutEditorCode)
{
    PublishClip();
    AssetManager assets;
    const auto controller = ControllerOf(ClipGuid);
    assets.RegisterLoadedAsset(controller->GetGUID(), controller);
    ECS::World world;
    const auto h = PlaybackEntity(world, ControllerAnimator(controller->GetGUID()), GUID::Generate());
    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, ClipStore::Instance().GetIndexIfPresent(ClipGuid))
        << "the runtime start left a controller-sourced Animator at rest";
    EXPECT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
}

// The clip is embedded in the entity's own model, still loading at play start (the subtree model).
TEST_F(EmbeddedAnimationPersistence, RuntimeLibraryClipOfTheLoadingTargetStartsWhenTheTargetLands)
{
    ModelPath = WriteModel("target");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    const auto library = LibraryOf(ClipGuid);
    assets.RegisterLoadedAsset(library->GetGUID(), library);
    ECS::World world;
    const auto h = PlaybackEntity(world, LibraryAnimator(library->GetGUID()), ModelGuid);

    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay)
        << "the library start gave up on a clip whose model is still loading";
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);

    ASSERT_TRUE(model->Load());
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None);
    EXPECT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, ClipStore::Instance().GetIndexIfPresent(ClipGuid));
}

TEST_F(EmbeddedAnimationPersistence, RuntimeControllerClipOfTheLoadingTargetStartsWhenTheTargetLands)
{
    ModelPath = WriteModel("target");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    const auto controller = ControllerOf(ClipGuid);
    assets.RegisterLoadedAsset(controller->GetGUID(), controller);
    ECS::World world;
    const auto h = PlaybackEntity(world, ControllerAnimator(controller->GetGUID()), ModelGuid);

    BootstrapSceneAnimators(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay)
        << "the controller start gave up on a clip whose model is still loading";
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);

    ASSERT_TRUE(model->Load());
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None);
    EXPECT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, ClipStore::Instance().GetIndexIfPresent(ClipGuid));
}

// The clip of the mounts loads when their start comes, so the start is tried again each frame. A mount with a clip
// source and one with a library source take different paths there.
TEST_F(EmbeddedAnimationPersistence, AStartThatWaitsForItsClipLeavesTheNestedAnimatorsAsTheyAre)
{
    ModelPath = WriteModel("source");
    const auto library = LibraryOf(ClipGuid);
    Animator still;
    still.autoPlayOnEnterPlayMode = false;
    for (const Animator& source : {SourceAnimator(), LibraryAnimator(library->GetGUID())})
    {
        SCOPED_TRACE(static_cast<int>(source.source));
        ClipStore::Instance().ClearForTest();
        Animator nested = still;
        const uint32 nestedIndex = SelectNewClip(nested, ModelPath);
        AssetManager assets;
        assets.RegisterLoadedAsset(library->GetGUID(), library);
        auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
        model->MarkPending();
        assets.RegisterLoadedAsset(ModelGuid, model);
        ECS::World world;
        const auto mount = PlaybackEntity(world, source, ModelGuid);
        const auto stopped = PlaybackEntity(world, nested, GUID::Generate());
        const auto played = PlaybackEntity(world, nested, GUID::Generate());
        const auto open = PlaybackEntity(world, still, GUID::Generate());
        const auto reopened = PlaybackEntity(world, still, GUID::Generate());
        for (const auto child : {stopped, played, open, reopened})
            world.AddComponentImmediate(child, Parent{mount});
        world.GetComponentForWrite<Animator>(reopened)->Stop();
        ProcessClipAnimatorCommands(world, assets);
        world.GetComponentForWrite<Animator>(reopened)->Seek(0.0f);
        world.GetComponentForWrite<Animator>(stopped)->Stop();
        world.GetComponentForWrite<Animator>(played)->pendingCommand = AnimatorPlaybackCommand::Play;
        ProcessClipAnimatorCommands(world, assets);

        BootstrapSceneAnimators(world, assets);
        ProcessClipAnimatorCommands(world, assets);
        ASSERT_EQ(world.GetComponent<Animator>(mount)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
        EXPECT_EQ(world.GetComponent<AnimatorRef>(played)->ClipIndex, nestedIndex) << "while the mount waits";

        ASSERT_TRUE(model->Load());
        ProcessClipAnimatorCommands(world, assets);
        const uint32 mountIndex = world.GetComponent<AnimatorRef>(mount)->ClipIndex;
        EXPECT_NE(mountIndex, 0u);
        EXPECT_EQ(world.GetComponent<AnimatorRef>(stopped)->ClipIndex, 0u);
        EXPECT_EQ(world.GetComponent<AnimatorRef>(played)->ClipIndex, nestedIndex);
        EXPECT_EQ(world.GetComponent<AnimatorRef>(open)->ClipIndex, mountIndex) << "the rest of the wait is no decision";
        EXPECT_EQ(world.GetComponent<AnimatorRef>(reopened)->ClipIndex, mountIndex) << "its Seek took the Stop back";
    }
}

// The rider plays, and the model of the mount is not bound yet, so the mount has no part to start.
TEST_F(EmbeddedAnimationPersistence, AStartWaitsForItsOwnModelWhenEveryNestedAnimatorPlays)
{
    PublishClip();
    const auto library = LibraryOf(ClipGuid);
    Animator nested;
    const uint32 nestedIndex = SelectNewClip(nested, ModelPath);
    for (const Animator& source : {SourceAnimator(), LibraryAnimator(library->GetGUID())})
    {
        SCOPED_TRACE(static_cast<int>(source.source));
        AssetManager assets;
        assets.RegisterLoadedAsset(library->GetGUID(), library);
        const GUID target = GUID::Generate();
        auto model = MakeShared<PendingModel>(target, Root / "mount.fbx");
        model->MarkPending();
        assets.RegisterLoadedAsset(target, model);
        ECS::World world;
        MeshRenderer mesh;
        mesh.modelAssetGuid.Set(target);
        const auto mount = world.Create<Animator, MeshRenderer>(source, mesh).GetHandle();
        const auto rider = PlaybackEntity(world, nested, GUID::Generate());
        world.AddComponentImmediate(rider, Parent{mount});
        world.GetComponentForWrite<Animator>(rider)->pendingCommand = AnimatorPlaybackCommand::Play;
        ProcessClipAnimatorCommands(world, assets);
        ASSERT_EQ(world.GetComponent<AnimatorRef>(rider)->ClipIndex, nestedIndex);

        BootstrapSceneAnimators(world, assets);
        EXPECT_EQ(world.GetComponent<Animator>(mount)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
        ProcessClipAnimatorCommands(world, assets);
        EXPECT_EQ(world.GetComponent<Animator>(mount)->pendingCommand, AnimatorPlaybackCommand::Autoplay) << "on a retry";

        model->SetMeshesForTest({});
        world.AddComponentImmediate(mount, SkeletonRef{});
        world.AddComponentImmediate(mount, AnimatorRef{});
        ProcessClipAnimatorCommands(world, assets);
        EXPECT_EQ(world.GetComponent<AnimatorRef>(mount)->ClipIndex, ClipStore::Instance().GetIndexIfPresent(ClipGuid));
        EXPECT_EQ(world.GetComponent<AnimatorRef>(rider)->ClipIndex, nestedIndex);
    }
}

// The clip is embedded in another model, never loaded this session but journaled in the project's
// asset database: the registry names it as the clip's container, which loads, and playback starts.
TEST_F(EmbeddedAnimationPersistence, RuntimeLibraryClipOfAJournaledModelLoadsItAndStarts)
{
    const auto assetsRoot = Root / "Assets";
    std::filesystem::create_directories(assetsRoot);
    const auto written = WriteModel("clips");
    std::filesystem::rename(written, assetsRoot / "clips.gltf");
    std::filesystem::rename(Root / "animation.bin", assetsRoot / "animation.bin");

    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(assetsRoot, &readQueue, Root / "AssetDatabase.assetdb", Root / ".Cache" / "AssetDatabase"));
    assets.GetRegistry().WaitForStartupScan();
    const GUID clipsModel = assets.ResolveAssetGuid("clips.gltf");
    ASSERT_FALSE(clipsModel.IsNull());
    ASSERT_TRUE(assets.GetRegistry().RegisterSubassetDeriveKeys(assetsRoot / "clips.gltf", {"embedded:0"}));
    const GUID clip = ModelAsset::DeriveEmbeddedClipGuid(clipsModel, 0);
    ASSERT_FALSE(assets.IsAssetLoaded(clipsModel));

    const auto library = LibraryOf(clip);
    assets.RegisterLoadedAsset(library->GetGUID(), library);
    ECS::World world;
    const auto h = PlaybackEntity(world, LibraryAnimator(library->GetGUID()), GUID::Generate());
    BootstrapSceneAnimators(world, assets);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (world.GetComponent<AnimatorRef>(h)->ClipIndex == 0 && std::chrono::steady_clock::now() < deadline)
    {
        assets.Update();
        ProcessClipAnimatorCommands(world, assets);
    }
    EXPECT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u)
        << "the library's clip never resolved through its journaled container";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, ClipStore::Instance().GetIndexIfPresent(clip));
    assets.Shutdown();
}

// The clip's container is journaled but its file is gone: the load fails, nothing is pending, so
// the start says once that the Animator has nothing to play, and stops trying.
TEST_F(EmbeddedAnimationPersistence, RuntimeLibraryClipOfAFailedContainerWarnsOnceAndStopsRetrying)
{
    const auto assetsRoot = Root / "Assets";
    std::filesystem::create_directories(assetsRoot);
    const auto written = WriteModel("gone");
    std::filesystem::rename(written, assetsRoot / "gone.gltf");
    std::filesystem::rename(Root / "animation.bin", assetsRoot / "animation.bin");

    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(assetsRoot, &readQueue, Root / "AssetDatabase.assetdb", Root / ".Cache" / "AssetDatabase"));
    assets.GetRegistry().WaitForStartupScan();
    const GUID goneModel = assets.ResolveAssetGuid("gone.gltf");
    ASSERT_FALSE(goneModel.IsNull());
    ASSERT_TRUE(assets.GetRegistry().RegisterSubassetDeriveKeys(assetsRoot / "gone.gltf", {"embedded:0"}));
    std::filesystem::remove(assetsRoot / "animation.bin");
    std::filesystem::remove(assetsRoot / "gone.gltf");

    const GUID goneClip = ModelAsset::DeriveEmbeddedClipGuid(goneModel, 0);
    const auto library = LibraryOf(goneClip);
    assets.RegisterLoadedAsset(library->GetGUID(), library);
    ECS::World world;
    const auto h = PlaybackEntity(world, LibraryAnimator(library->GetGUID()), GUID::Generate());

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("capture live");
        BootstrapSceneAnimators(world, assets);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (world.GetComponent<Animator>(h)->pendingCommand != AnimatorPlaybackCommand::None &&
               std::chrono::steady_clock::now() < deadline)
        {
            assets.Update();
            ProcessClipAnimatorCommands(world, assets);
        }
        for (int frame = 0; frame < 3; ++frame)
            ProcessClipAnimatorCommands(world, assets);
        Logger::Log::Flush();
    }
    ASSERT_NE(std::find(lines.begin(), lines.end(), "capture live"), lines.end()) << "the log capture saw nothing";
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None)
        << "the start kept retrying after the container failed to load";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    const auto isWarning = [](const std::string& line)
    { return line.find("no clip to play from animation library") != std::string::npos; };
    EXPECT_EQ(std::count_if(lines.begin(), lines.end(), isWarning), 1)
        << "the unresolved library clip was not reported exactly once";
    const auto warning = std::find_if(lines.begin(), lines.end(), isWarning);
    ASSERT_NE(warning, lines.end());
    EXPECT_NE(warning->find("entry 'Motion' names clip " + goneClip.ToString()), std::string::npos)
        << "the warning must name the entry used and the clip that resolved to nothing: " << *warning;
    assets.Shutdown();
}

// A pose clip has length 0 and one key. It plays, and a sample at any later time holds the key.
TEST_F(EmbeddedAnimationPersistence, PoseClipOfLengthZeroPlaysAndHoldsItsKey)
{
    AnimKeyframe key{};
    key.translation[1] = 0.5f;
    key.rotation[3] = 1.0f;
    key.scale[0] = key.scale[1] = key.scale[2] = 1.0f;
    AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = AnimPath::Translation;
    channel.keys = {key};
    auto clip = MakeShared<AnimationClip>(ClipGuid, ModelPath);
    clip->SetChannelsAndDurationForTest({channel}, 0.0f);
    const uint32 clipIndex = ClipStore::Instance().RegisterRuntimeClip(ClipGuid, clip);
    AssetManager assets;
    const auto library = LibraryOf(ClipGuid);
    assets.RegisterLoadedAsset(library->GetGUID(), library);
    ECS::World world;
    const auto h = PlaybackEntity(world, LibraryAnimator(library->GetGUID()), GUID::Generate());

    BootstrapSceneAnimators(world, assets);
    ASSERT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, clipIndex) << "the pose clip did not start";
    for (int frame = 0; frame < 3; ++frame)
        TestUtils::AdvancePlayback(world, h, 0.5f);
    const AnimatorRef animatorRef = Playback::Snapshot(world, h);
    ASSERT_TRUE(std::isfinite(animatorRef.AnchorTime));

    auto& skeletons = SkeletonStore::Instance();
    auto* skeleton = skeletons.Get(skeletons.CreateSkeleton(1));
    ASSERT_NE(skeleton, nullptr);
    skeleton->Parent = {-1};
    skeleton->InverseBind = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    skeleton->BindPose = skeleton->InverseBind;
    skeleton->RestTranslation = {0, 0, 0};
    skeleton->RestRotation = {0, 0, 0, 1};
    skeleton->RestScale = {1, 1, 1};
    skeleton->SkinJointCount = 1;
    skeleton->JointNodes = {0};
    std::vector<float> skinMatrices;
    PoseSampleWorkspace workspace;
    SampleAnimationPose(*skeleton, clip.get(), GameEngine::Animation::BindClipChannels(*skeleton, *clip).Bones,
                        animatorRef.AnchorTime, nullptr, &skinMatrices, workspace);
    ASSERT_GE(skinMatrices.size(), 16u);
    EXPECT_FLOAT_EQ(skinMatrices[13], 0.5f) << "the sample at time " << animatorRef.AnchorTime << " lost the key";
}

// A clip with no length and no key cannot play. The start says which clip, why, and what to do.
TEST_F(EmbeddedAnimationPersistence, EmptyClipWarnsWithItsCauseAndStaysAtRest)
{
    auto clip = MakeShared<AnimationClip>(ClipGuid, ModelPath);
    clip->SetChannelsAndDurationForTest({}, 0.0f);
    ClipStore::Instance().RegisterRuntimeClip(ClipGuid, clip);
    AssetManager assets;
    const auto library = LibraryOf(ClipGuid);
    assets.RegisterLoadedAsset(library->GetGUID(), library);
    ECS::World world;
    const auto h = PlaybackEntity(world, LibraryAnimator(library->GetGUID()), GUID::Generate());

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("capture live");
        BootstrapSceneAnimators(world, assets);
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "capture live"), 1u) << "the log capture saw nothing";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    const std::string warning = TestLog::FirstLineContaining(lines, ClipGuid.ToString());
    EXPECT_NE(warning.find("has no length and no key, so it cannot play"), std::string::npos) << warning;
    EXPECT_NE(warning.find("Add a key to the animation in its source file"), std::string::npos) << warning;
}

#if defined(EMBEDDED_ANIMATION_EDITOR_TESTS)
TEST_F(EmbeddedAnimationPersistence, EditorDefaultNamedAndModelHintWaitForLoadingTarget)
{
    ModelPath = WriteModel("target");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ECS::World world;
    Animator defaultChoice;
    Animator named;
    named.SetAssignedAnimation("SourceMotion");
    Animator hint;
    hint.clipGuid.Set(ModelGuid); // Legacy model-as-clip hint.
    const auto first = PlaybackEntity(world, defaultChoice, ModelGuid);
    const auto second = PlaybackEntity(world, named, ModelGuid);
    const auto third = PlaybackEntity(world, hint, GUID::Generate());
    EnterPlay(world, assets);
    for (const auto h : {first, second, third})
    {
        EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
        EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    }
    ASSERT_TRUE(model->Load());
    ProcessClipAnimatorCommands(world, assets);
    const auto clip = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(clip, 0u);
    for (const auto h : {first, second, third})
    {
        EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None);
        EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, clip);
    }
}

TEST_F(EmbeddedAnimationPersistence, EditorEnterPlayLoadsColdAnimationSourceInsteadOfTargetClip)
{
    ModelPath = WriteModel("source");
    const auto targetPath = WriteModel("target");
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(Root));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(ModelPath));
    ASSERT_TRUE(assets.GetRegistry().RegisterAsset(targetPath));
    ModelGuid = assets.GetRegistry().GetAssetGUID(ModelPath);
    ClipGuid = ModelAsset::DeriveEmbeddedClipGuid(ModelGuid, 0);
    const auto targetGuid = assets.GetRegistry().GetAssetGUID(targetPath);
    ASSERT_EQ(ClipStore::Instance().GetIndexIfPresent(ClipGuid), 0u);
    ECS::World world;
    const auto h = PlaybackEntity(world, SourceAnimator(), targetGuid);
    EnterPlay(world, assets);
    const auto selected = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(selected, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, selected);
    auto invalid = SourceAnimator();
    invalid.clipSourceAnimationIndex = 999;
    invalid.clipGuid.Set(ModelAsset::DeriveEmbeddedClipGuid(ModelGuid, 999));
    const auto bad = PlaybackEntity(world, invalid, targetGuid);
    EnterPlay(world, assets);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(bad)->ClipIndex, 0u);
}

TEST_F(EmbeddedAnimationPersistence, EditorPendingSourceUsesRuntimeRetryWithoutNewInput)
{
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ECS::World world;
    auto authored = SourceAnimator();
    authored.sectionStartSeconds = 0.2f;
    authored.sectionEndSeconds = 0.8f;
    const auto h = PlaybackEntity(world, authored, GUID::Generate());
    EnterPlay(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::Autoplay);
    ASSERT_TRUE(model->Load());
    ProcessClipAnimatorCommands(world, assets);
    EXPECT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None);
    EXPECT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, ClipStore::Instance().GetIndexIfPresent(ClipGuid));
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, h), authored.sectionStartSeconds);
    EXPECT_NE(world.GetComponent<AnimatorRef>(h)->Flags & AnimatorRef::kFlag_Section, 0u);
}

TEST_F(EmbeddedAnimationPersistence, EditorPreviewSpeedHoldsThroughTheAnimationTick)
{
    using GameEngine::Editor::AnimationPreviewManager;
    ModelPath = WriteModel("source");
    // The preview and the animation tick use the engine's AssetManager.
    ApplicationConfig config{};
    config.AssetDirectory = Root.string();
    ScriptsConfig scriptsConfig{};
    scriptsConfig.disableClr = true;
    EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
    ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ASSERT_TRUE(model->Load());
    ECS::World world;
    const auto h = PlaybackEntity(world, SourceAnimator(), ModelGuid);
    EnterPlay(world, assets);
    ProcessClipAnimatorCommands(world, assets);
    ASSERT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None);
    ASSERT_TRUE(AnimationPreviewManager::EnablePreview(world, h, ClipGuid));

    AnimationPreviewManager::SetSpeed(world, h, 0.5f);
    TimelinePlaybackSystem system(nullptr);
    system.Update(world, 0.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(h)->Speed, 0.5f) << "the first tick keeps the preview speed";
    system.Update(world, 0.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(h)->Speed, 0.5f) << "the second tick keeps the preview speed";

    AnimationPreviewManager::DisablePreview(world, h);
    EngineCore::GetInstance().Shutdown();
}

// A preview of a model that is not loaded waits. The first tick after the model lands starts the preview, once: a
// later tick does not start it again.
TEST_F(EmbeddedAnimationPersistence, EditorPreviewOfALoadingModelStartsOnceWhenTheModelLands)
{
    using GameEngine::Editor::AnimationPreviewManager;
    ModelPath = WriteModel("source");
    // The preview reads the engine's AssetManager.
    ApplicationConfig config{};
    config.AssetDirectory = Root.string();
    ScriptsConfig scriptsConfig{};
    scriptsConfig.disableClr = true;
    EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
    ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
    ECS::World world;
    const auto h = PlaybackEntity(world, SourceAnimator(), ModelGuid);

    ASSERT_TRUE(AnimationPreviewManager::EnablePreview(world, h, ClipGuid)) << "the preview of a loading model failed";
    AnimationPreviewManager::TickPending(world);
    EXPECT_FALSE(AnimationPreviewManager::IsPreviewActive(h)) << "the preview started before its model landed";

    auto model = MakeShared<ModelAsset>(ModelGuid, ModelPath);
    ASSERT_TRUE(model->Load());
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(ModelGuid, model);
    AnimationPreviewManager::TickPending(world);
    ASSERT_TRUE(AnimationPreviewManager::IsPreviewActive(h)) << "the preview did not start when its model landed";
    const uint32 clipIndex = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(clipIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(h)->ClipIndex, clipIndex);

    constexpr float32 kPlayedSeconds = 0.6f;
    {
        AnimatorRef seeked = Playback::Snapshot(world, h);
        seeked.AnchorTime = kPlayedSeconds;
        Playback::Reanchor(world, h, seeked);
    }
    AnimationPreviewManager::TickPending(world);
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, h), kPlayedSeconds) << "a later tick started the preview again";

    AnimationPreviewManager::DisablePreview(world, h);
    EngineCore::GetInstance().Shutdown();
}

// A preview that stops puts the body back in its bind pose: the pose it draws before any preview.
TEST_F(EmbeddedAnimationPersistence, EditorPreviewThatStopsReturnsTheBodyToItsBindPose)
{
    using GameEngine::Editor::AnimationPreviewManager;
    ModelPath = WriteModel("source");
    ApplicationConfig config{};
    config.AssetDirectory = Root.string();
    ScriptsConfig scriptsConfig{};
    scriptsConfig.disableClr = true;
    EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
    ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
    ECS::World world;
    ECS::EntityHandle h;
    uint32 runtimeId = 0;
    ASSERT_NO_FATAL_FAILURE(StartPosedPreview(world, h, runtimeId));

    AnimationPreviewManager::DisablePreview(world, h);

    ExpectIdentityPalette(runtimeId, "the stopped preview kept palette float ");
    SkeletonStore::Instance().ReleaseRuntime(runtimeId);
    EngineCore::GetInstance().Shutdown();
}

// The start of play stops every preview the same way: the body enters play in its bind pose, not in the preview's pose.
TEST_F(EmbeddedAnimationPersistence, EditorPreviewsThatAllStopReturnTheBodyToItsBindPose)
{
    using GameEngine::Editor::AnimationPreviewManager;
    ModelPath = WriteModel("source");
    ApplicationConfig config{};
    config.AssetDirectory = Root.string();
    ScriptsConfig scriptsConfig{};
    scriptsConfig.disableClr = true;
    EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
    ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
    ECS::World world;
    ECS::EntityHandle h;
    uint32 runtimeId = 0;
    ASSERT_NO_FATAL_FAILURE(StartPosedPreview(world, h, runtimeId));

    AnimationPreviewManager::DisableAllPreviews(world);

    EXPECT_FALSE(AnimationPreviewManager::IsPreviewActive(h));
    ExpectIdentityPalette(runtimeId, "the preview stopped at the start of play kept palette float ");
    SkeletonStore::Instance().ReleaseRuntime(runtimeId);
    EngineCore::GetInstance().Shutdown();
}

TEST_F(EmbeddedAnimationPersistence, EditorSpeedScaleSetAfterEnterPlayAppliesOnTheFirstTick)
{
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ASSERT_TRUE(model->Load());
    ECS::World world;
    const auto h = PlaybackEntity(world, SourceAnimator(), ModelGuid);
    EnterPlay(world, assets);
    ASSERT_EQ(world.GetComponent<Animator>(h)->pendingCommand, AnimatorPlaybackCommand::None);
    ASSERT_NE(world.GetComponent<AnimatorRef>(h)->ClipIndex, 0u);

    world.GetComponentForWrite<Animator>(h)->speedScale = 2.0f;
    Components::ParentRelationIndex parentIndex;
    ClipSpeedScratch scratch;
    ApplyClipAnimatorSpeeds(world, parentIndex, scratch);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(h)->Speed, 2.0f);
}

// The Editor's start of play gives the character's clip to the character and not to a skinned prop under its socket.
TEST_F(EmbeddedAnimationPersistence, EditorEnterPlayLeavesAPropUnderABoneSocketAlone)
{
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ASSERT_TRUE(model->Load());
    ECS::World world;
    const auto character = PlaybackEntity(world, SourceAnimator(), ModelGuid);
    const auto socket = world.CreateEntity();
    world.AddComponentImmediate(socket, Parent{character});
    world.AddComponentImmediate(socket, BoneSocket{});
    const auto prop = world.CreateEntity();
    world.AddComponentImmediate(prop, Parent{socket});
    world.AddComponentImmediate(prop, AnimatorRef{});
    world.AddComponentImmediate(prop, SkeletonRef{});
    EnterPlay(world, assets);
    EXPECT_NE(world.GetComponent<AnimatorRef>(character)->ClipIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(prop)->ClipIndex, 0u) << "the character's clip reached the prop";
}

namespace GameEngine::ECS
{
struct RelationIndexTestAccess
{
    template <class Index>
    static std::size_t RebuildCount(const Index& index)
    {
        return index.m_RebuildCount;
    }
};
} // namespace GameEngine::ECS

// A timeline of one position track on `targetPath`, loaded in `assets`: x moves from 0 to 10 in 10 seconds.
static GUID RegisterMoveTimeline(AssetManager& assets, std::string_view targetPath)
{
    const std::string json = std::format(R"({{"schemaVersion": 1, "assetType": "Timeline", "tracks": [
      {{"type": "position3d", "name": "Move", "targetPath": "{}", "valueKeys": [
        {{"time": 0, "value": [0, 0, 0], "componentCount": 3}},
        {{"time": 10, "value": [10, 0, 0], "componentCount": 3}}]}}]}})", targetPath);
    const GUID guid = GUID::Generate();
    auto move = MakeShared<Animation::TimelineAsset>(guid, std::filesystem::path("Synthetic://move.timeline"));
    EXPECT_TRUE(move->LoadFromData(Vector<uint8>(json.begin(), json.end())));
    assets.RegisterLoadedAsset(guid, move);
    return guid;
}

// The Editor's start of play builds the parent index once for the pose subtree of every animator and once for the
// targets of every timeline, also when each start moves a parented root (a timeline start adds its playback state).
TEST_F(EmbeddedAnimationPersistence, EditorEnterPlayBuildsTheParentIndexTwiceAtMost)
{
    constexpr int kAnimatorsOfEachSource = 16;
    constexpr float32 kSeekSeconds = 5.0f;
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ASSERT_TRUE(model->Load());
    ECS::World world;
    const ECS::EntityHandle group = world.CreateEntity();
    const GUID moveGuid = RegisterMoveTimeline(assets, "Cart");
    std::vector<ECS::EntityHandle> clipBodies;
    std::vector<ECS::EntityHandle> carts;
    for (int index = 0; index < kAnimatorsOfEachSource; ++index)
    {
        const ECS::EntityHandle clipRoot = PlaybackEntity(world, SourceAnimator(), ModelGuid);
        world.AddComponentImmediate(clipRoot, Parent{group});
        const ECS::EntityHandle body = world.CreateEntity();
        world.AddComponentImmediate(body, Parent{clipRoot});
        world.AddComponentImmediate(body, AnimatorRef{});
        world.AddComponentImmediate(body, SkeletonRef{});
        clipBodies.push_back(body);

        Animator timeline;
        timeline.source = AnimatorPlaybackSource::Timeline;
        timeline.timelineGuid.Set(moveGuid);
        timeline.seekTimeSeconds = kSeekSeconds;
        const ECS::EntityHandle timelineRoot = world.Create<Animator>(timeline).GetHandle();
        world.AddComponentImmediate(timelineRoot, Parent{group});
        carts.push_back(world.CreateHandle(Parent{timelineRoot}, MakeName("Cart"), Transform{}));
    }

    Components::ParentRelationIndex parentIndex;
    GameEngine::Editor::ApplyAnimatorOnEnterPlayMode(world, assets, parentIndex);

    EXPECT_LE(ECS::RelationIndexTestAccess::RebuildCount(parentIndex), 2u)
        << "builds of the caller's parent index in the start of play with " << 2 * kAnimatorsOfEachSource
        << " animators";
    const uint32 clip = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(clip, 0u);
    for (const ECS::EntityHandle body : clipBodies)
        EXPECT_EQ(world.GetComponent<AnimatorRef>(body)->ClipIndex, clip) << "a body under a clip animator did not play";
    for (const ECS::EntityHandle cart : carts)
        EXPECT_FLOAT_EQ(static_cast<float32>(world.GetComponent<Transform>(cart)->GetPosition().X), kSeekSeconds)
            << "a timeline did not show its first frame";
}

// A timeline start adds the playback state to its root, and the add moves the root's Animator to another row. Each
// start applies its own timeline, also when another timeline animator takes the row that the root left.
TEST_F(EmbeddedAnimationPersistence, EditorEnterPlayAppliesEachTimelineAnimatorItsOwnTimeline)
{
    AssetManager assets;
    const GUID moveGuid = RegisterMoveTimeline(assets, "");

    ECS::World world;
    Animator moving;
    moving.source = AnimatorPlaybackSource::Timeline;
    moving.timelineGuid.Set(moveGuid);
    moving.seekTimeSeconds = 5.0f;
    Animator idle;
    idle.source = AnimatorPlaybackSource::Timeline;
    const ECS::EntityHandle movingRoot = world.Create<Animator>(moving).GetHandle();
    world.AddComponentImmediate(movingRoot, Transform{});
    const ECS::EntityHandle idleRoot = world.Create<Animator>(idle).GetHandle();
    world.AddComponentImmediate(idleRoot, Transform{});

    EnterPlay(world, assets);

    const auto* transform = world.GetComponent<Transform>(movingRoot);
    ASSERT_NE(transform, nullptr);
    EXPECT_FLOAT_EQ(static_cast<float32>(transform->GetPosition().X), 5.0f)
        << "the start read the timeline of the animator that took the moved root's row";
}

// A Pose root draws nothing: its parts sit under node carriers, which the pose subtree leaves out. The start of play
// and the editor's clip list find the model through the root's SkeletonRef.
TEST_F(EmbeddedAnimationPersistence, TheModelOfAPoseRootIsFoundThroughItsSkeletonRef)
{
    ModelPath = WriteModel("source");
    AssetManager assets;
    auto model = MakeShared<PendingModel>(ModelGuid, ModelPath);
    model->MarkPending();
    assets.RegisterLoadedAsset(ModelGuid, model);
    ASSERT_TRUE(model->Load());
    ECS::World world;
    const auto root = world.Create<Animator>(Animator{}).GetHandle();
    world.AddComponentImmediate(root, AnimatorRef{});
    SkeletonRef rootRef{};
    rootRef.sourceModelGuid.Set(ModelGuid);
    world.AddComponentImmediate(root, rootRef);
    const auto carrier = world.CreateEntity();
    world.AddComponentImmediate(carrier, Parent{root});
    world.AddComponentImmediate(carrier, BoneSocket{});
    const auto part = world.CreateEntity();
    world.AddComponentImmediate(part, Parent{carrier});
    MeshRenderer mesh;
    mesh.modelAssetGuid.Set(ModelGuid);
    world.AddComponentImmediate(part, mesh);

    EXPECT_EQ(GameEngine::Editor::ResolveDefaultEmbeddedClip(world, root, assets).modelGuid, ModelGuid);
    EnterPlay(world, assets);
    const uint32 clipIndex = ClipStore::Instance().GetIndexIfPresent(ClipGuid);
    ASSERT_NE(clipIndex, 0u);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(root)->ClipIndex, clipIndex) << "the root did not play its model's clip";
}

namespace
{

// A one-second clip that moves the Lid bone (bone 1) from X 0 to X 2, one meter up.
GUID RegisterLidSlideClip()
{
    AnimKeyframe start{};
    start.translation[1] = 1.0f;
    start.rotation[3] = 1.0f;
    start.scale[0] = start.scale[1] = start.scale[2] = 1.0f;
    AnimKeyframe end = start;
    end.time = 1.0f;
    end.translation[0] = 2.0f;
    AnimChannel channel{};
    channel.boneIndex = 1;
    channel.path = AnimPath::Translation;
    channel.keys = {start, end};
    const GUID clipGuid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic://LidSlide"));
    clip->SetChannelsAndDurationForTest({channel}, 1.0f);
    ClipStore::Instance().RegisterRuntimeClip(clipGuid, clip);
    return clipGuid;
}

} // namespace

// A preview scrub of a model that draws no skinned mesh moves its part in edit mode: the preview lets the Animation
// system run there, and the two bone socket systems run in edit mode.
TEST_F(EmbeddedAnimationPersistence, APreviewScrubMovesARigidModelsParts)
{
    using GameEngine::Editor::AnimationPreviewManager;
    ApplicationConfig config{};
    config.AssetDirectory = Root.string();
    ScriptsConfig scriptsConfig{};
    scriptsConfig.disableClr = true;
    EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
    ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
    // The engine stops after the world and the systems below are destroyed: their destructors use it.
    struct EngineShutdownAtExit
    {
        ~EngineShutdownAtExit() { EngineCore::GetInstance().Shutdown(); }
    } shutdownAtExit;

    // Base -> Lid, one meter up. The root is the Pose producer; the part sits under the Lid node's carrier.
    auto& skeletons = SkeletonStore::Instance();
    const uint32 skeletonId = skeletons.CreateSkeleton(2);
    SkeletonData* skeleton = skeletons.Get(skeletonId);
    skeleton->Parent = {-1, 0};
    skeleton->RestTranslation = {0, 0, 0, 0, 1, 0};
    skeleton->RestRotation = {0, 0, 0, 1, 0, 0, 0, 1};
    skeleton->RestScale = {1, 1, 1, 1, 1, 1};
    skeleton->BoneNames = {"Base", "Lid"};
    skeleton->BuildBoneNameLookup();
    ECS::World world;
    SkeletonRef rootRef{};
    rootRef.skeletonId = skeletonId;
    rootRef.runtimeId = skeletons.CreateRuntime(skeletonId, SkeletonRuntimeKind::Pose);
    const auto root = world.CreateEntity();
    world.AddComponentImmediate(root, Transform{});
    world.AddComponentImmediate(root, rootRef);
    world.AddComponentImmediate(root, AnimatorRef{});
    world.AddComponentImmediate(root, Animator{});
    const auto carrier = world.CreateEntity();
    world.AddComponentImmediate(carrier, Transform{});
    world.AddComponentImmediate(carrier, Parent{root});
    BoneSocket socket{};
    socket.SetBoneName("Lid");
    socket.InheritBoneScale = true;
    socket.MadeByModelFactory = true;
    world.AddComponentImmediate(carrier, socket);
    const auto part = world.CreateEntity();
    world.AddComponentImmediate(part, Transform{});
    world.AddComponentImmediate(part, Parent{carrier});

    ASSERT_TRUE(AnimationPreviewManager::EnablePreview(world, root, RegisterLidSlideClip()));
    AnimationPreviewManager::SetTime(world, root, 0.5f);
    // The systems in edit mode. The preview lets the Animation system in through the engine's loop, which a test has
    // not, so the test lets it in.
    auto resolutions = std::make_shared<BoneSocketResolutions>();
    ECS::SystemManager systems;
    systems.AddSystem<BoneSocketResolveSystem>(resolutions);
    systems.AddSystem<AnimationSystem>(nullptr);
    systems.AddSystem<BoneSocketSystem>(resolutions);
    systems.SetRunPlayOnlySystems(false);
    ASSERT_TRUE(systems.SetAllowedInEditMode<AnimationSystem>(true));
    ResolveSkinnedMeshAnimation(world, EngineCore::GetInstance().GetAssetManager());
    systems.Update(world, 0.0f);

    // At time 0.5 the Lid bone is at (1, 1, 0) under the root, and the part is an identity child of the carrier.
    const auto* placed = world.GetComponent<Transform>(carrier);
    ASSERT_NE(placed, nullptr);
    EXPECT_NEAR(placed->GetPosition().X, 1.0, 1e-5) << "the scrub did not move the part's carrier";
    EXPECT_NEAR(placed->GetPosition().Y, 1.0, 1e-5);

    AnimationPreviewManager::DisablePreview(world, root);
    skeletons.ReleaseRuntime(rootRef.runtimeId);
}

// The clip of a spawn request goes to the producers of the model's pose: the root of a model that draws no skinned
// mesh, and the body of a skinned model. A part under a node carrier and a skinned model's root get no AnimatorRef.
TEST(EditorSpawnedModelClip, TheClipGoesToEachProducerAndToNoPart)
{
    constexpr uint32 kClip = 7;
    ECS::World world;
    const auto rigidRoot = world.CreateEntity();
    world.AddComponentImmediate(rigidRoot, AnimatorRef{});
    world.AddComponentImmediate(rigidRoot, SkeletonRef{});
    const auto carrier = world.CreateEntity();
    world.AddComponentImmediate(carrier, Parent{rigidRoot});
    world.AddComponentImmediate(carrier, BoneSocket{});
    const auto part = world.CreateEntity();
    world.AddComponentImmediate(part, Parent{carrier});
    world.AddComponentImmediate(part, MeshRenderer{});
    const auto skinRoot = world.CreateEntity();
    world.AddComponentImmediate(skinRoot, SkeletonRef{});
    const auto body = world.CreateEntity();
    world.AddComponentImmediate(body, Parent{skinRoot});
    world.AddComponentImmediate(body, MeshRenderer{});
    world.AddComponentImmediate(body, AnimatorRef{});
    world.AddComponentImmediate(body, SkeletonRef{});

    GameEngine::Editor::ApplySpawnedModelClip(world, rigidRoot, kClip, 0.5f, true, false);
    GameEngine::Editor::ApplySpawnedModelClip(world, skinRoot, kClip, 0.5f, true, false);

    EXPECT_EQ(world.GetComponent<AnimatorRef>(rigidRoot)->ClipIndex, kClip) << "the rigid root did not get the clip";
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(rigidRoot)->Speed, 0.5f);
    EXPECT_EQ(world.GetComponent<AnimatorRef>(part), nullptr) << "a part under a node carrier got an AnimatorRef";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(body)->ClipIndex, kClip) << "the skinned body did not get the clip";
    EXPECT_EQ(world.GetComponent<AnimatorRef>(skinRoot), nullptr) << "the skinned model's root got an AnimatorRef";
}
#endif

namespace
{
ECS::EntityHandle AddPosedChild(ECS::World& world, ECS::EntityHandle parent)
{
    const ECS::EntityHandle child = world.CreateEntity();
    world.AddComponentImmediate(child, Parent{parent});
    world.AddComponentImmediate(child, AnimatorRef{});
    world.AddComponentImmediate(child, SkeletonRef{});
    return child;
}
} // namespace

TEST(ClipAnimatorSpeed, SpeedChangeFindsTheSubtreeWithoutAskingMemory)
{
    ECS::World world;
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Animator{});
    world.AddComponentImmediate(root, ClipPlaybackState{});
    const ECS::EntityHandle child = AddPosedChild(world, root);
    const ECS::EntityHandle sibling = AddPosedChild(world, root);
    const ECS::EntityHandle grandchild = AddPosedChild(world, child);
    const ECS::EntityHandle outsider = AddPosedChild(world, AddPosedChild(world, world.CreateEntity()));

    Components::ParentRelationIndex parentIndex;
    ClipSpeedScratch scratch;
    world.GetComponentForWrite<Animator>(root)->speedScale = 2.0f;
    ApplyClipAnimatorSpeeds(world, parentIndex, scratch);

    std::uint64_t unchangedRequests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ApplyClipAnimatorSpeeds(world, parentIndex, scratch);
        unchangedRequests = scope.Count();
    }
    world.GetComponentForWrite<Animator>(root)->speedScale = 3.0f;
    std::uint64_t changeRequests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ApplyClipAnimatorSpeeds(world, parentIndex, scratch);
        changeRequests = scope.Count();
    }
    for (const ECS::EntityHandle entity : {child, sibling, grandchild})
        EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(entity)->Speed, 3.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(outsider)->Speed, AnimatorRef{}.Speed);

    // A child added and a child moved out after the last change are seen at the next change.
    const ECS::EntityHandle added = AddPosedChild(world, grandchild);
    world.AddComponentImmediate(sibling, Parent{world.GetComponent<Parent>(outsider)->Entity});
    world.GetComponentForWrite<Animator>(root)->speedScale = 4.0f;
    ApplyClipAnimatorSpeeds(world, parentIndex, scratch);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(added)->Speed, 4.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(grandchild)->Speed, 4.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(sibling)->Speed, 3.0f);

    // A Parent cycle through the root ends the walk: the walk does not meet the root again.
    world.AddComponentImmediate(root, Parent{grandchild});
    world.GetComponentForWrite<Animator>(root)->speedScale = 5.0f;
    ApplyClipAnimatorSpeeds(world, parentIndex, scratch);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(added)->Speed, 5.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<AnimatorRef>(child)->Speed, 5.0f);

    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(unchangedRequests, 0u);
    EXPECT_EQ(changeRequests, 0u);
}
