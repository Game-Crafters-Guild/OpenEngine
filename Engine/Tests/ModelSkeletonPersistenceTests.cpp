#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/SceneEntityTag.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/SkeletonResolveState.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "Engine/Rendering/SceneBuildPump.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "Scene/SceneIO.h"

#include "EngineLogCapture.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Components;
using namespace GameEngine::Engine::Renderer;

namespace
{
class ModelSkeletonPersistence : public testing::Test
{
  protected:
    void SetUp() override
    {
        Directory = std::filesystem::temp_directory_path() /
            ("model-skeleton-" + GUID::Generate().ToString());
        std::filesystem::create_directories(Directory);
        Path = Directory / "roundtrip.scene";
        Model = MakeShared<ModelAsset>(ModelGuid, Directory / "rig.fbx");
        Model->SetMeshesForTest({});
        Model->SetSkeletonIdForTest(NewSkeleton());
        Assets.RegisterLoadedAsset(ModelGuid, Model);
    }
    void TearDown() override
    {
        std::error_code ignored;
        std::filesystem::remove_all(Directory, ignored);
    }
    uint32 NewSkeleton()
    {
        auto& store = SkeletonStore::Instance();
        const uint32 id = store.CreateSkeleton(3);
        store.Get(id)->SkinJointCount = 3;
        store.Get(id)->JointNodes = {0, 1, 2};
        return id;
    }
    void Hooks(ECS::World& world)
    {
        world.RegisterOnRemove<SkeletonRef>(&ReleaseSkeletonRuntime);
    }
    ECS::EntityHandle Entity(ECS::World& world, const char* tag)
    {
        return world.Create<SceneEntityTag>(MakeSceneEntityTag(tag)).GetHandle();
    }
    ECS::EntityHandle Find(ECS::World& world, const char* tag)
    {
        ECS::EntityHandle result;
        world.Query<ECS::Read<SceneEntityTag>>().Each([&](auto h, const auto& value)
        {
            const std::string_view text = value.View();
            if (text == tag || text.ends_with("." + std::string(tag))) result = h;
        });
        return result;
    }
    ECS::EntityHandle Part(ECS::World& world, const char* tag, ECS::EntityHandle owner, bool helper = false)
    {
        const auto entity = Entity(world, tag);
        SkeletonRef ref{};
        ref.sourceModelGuid.Set(ModelGuid);
        ref.ownerMode = SkeletonInstanceOwner::Entity;
        ref.instanceOwner = owner;
        world.AddComponentImmediate(entity, ref);
        Parent parent{};
        parent.Entity = owner;
        world.AddComponentImmediate(entity, parent);
        if (!helper)
        {
            MeshRenderer mesh{};
            mesh.modelAssetGuid.Set(ModelGuid);
            world.AddComponentImmediate(entity, mesh);
            world.AddComponentImmediate(entity, SkinnedMeshRenderer{});
        }
        return entity;
    }
    std::string Read() const
    {
        std::ifstream file(Path);
        return {std::istreambuf_iterator<char>(file), {}};
    }
    void Write(const std::string& text)
    {
        std::ofstream file(Path);
        file << text;
    }
    void Load(ECS::World& world, bool clearWorldFirst = true)
    {
        Scene::SceneInstantiateOptions options{.ClearWorldFirst = clearWorldFirst};
        const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, Path, {}, options);
        ASSERT_TRUE(readResult);
        const Scene::SceneDegradation& degradation = readResult.Degradation;
        EXPECT_TRUE(degradation.skips.empty());
    }
    AssetManager Assets;
    // The binder's resolve service: idle unless a test hands it an entity.
    SceneResolveService Resolves;
    GUID ModelGuid = GUID::Generate();
    SharedPtr<ModelAsset> Model;
    std::filesystem::path Directory, Path;
};
} // namespace

TEST_F(ModelSkeletonPersistence, SceneOmitsNumericCachesAndLegacyValuesAreIgnored)
{
    ECS::World world;
    const auto owner = Entity(world, "owner");
    const auto part = Part(world, "part", owner);
    auto ref = *world.GetComponent<SkeletonRef>(part);
    ref.skeletonId = 123456;
    ref.runtimeId = 654321;
    ref.runtimeGeneration = 123;
    world.AddComponentImmediate(part, ref);
    auto skin = *world.GetComponent<SkinnedMeshRenderer>(part);
    skin.skeletonId = 123456;
    world.AddComponentImmediate(part, skin);
    ASSERT_TRUE(Scene::WriteSceneFile(world, Path));
    const auto text = Read();
    EXPECT_EQ(text.find("skeletonId ="), std::string::npos);
    EXPECT_EQ(text.find("runtimeId ="), std::string::npos);
    EXPECT_EQ(text.find("runtimeGeneration ="), std::string::npos);
    EXPECT_NE(text.find("SkeletonRef.sourceModelGuid"), std::string::npos);
    Write(text + "\n[entity id=\"legacy\"]\nSkeletonRef.skeletonId = 123456\n"
                 "SkeletonRef.runtimeId = 654321\nSkinnedMeshRenderer.skeletonId = 123456\n");
    ECS::World restored;
    Load(restored);
    const auto legacy = Find(restored, "legacy");
    ASSERT_TRUE(legacy.IsValid());
    const auto* loadedRef = restored.GetComponent<SkeletonRef>(legacy);
    ASSERT_NE(loadedRef, nullptr);
    EXPECT_EQ(loadedRef->skeletonId, 0u);
    EXPECT_EQ(loadedRef->runtimeId, 0u);
    EXPECT_EQ(restored.GetComponent<SkinnedMeshRenderer>(legacy)->skeletonId, 0u);
}

TEST_F(ModelSkeletonPersistence, AdditiveLoadRemapsGroupAndRebuildsFromCurrentModelIndex)
{
    auto& store = SkeletonStore::Instance();
    ECS::World original;
    Hooks(original);
    const auto root = Entity(original, "root");
    const auto a = Part(original, "body", root);
    const auto b = Part(original, "head", root);
    const auto helper = Part(original, "socket", root, true);
    ResolveSkinnedMeshAnimation(original, Assets);
    const auto old = *original.GetComponent<SkeletonRef>(a);
    ASSERT_NE(old.runtimeId, 0u);
    EXPECT_EQ(original.GetComponent<SkeletonRef>(b)->runtimeId, old.runtimeId);
    EXPECT_EQ(original.GetComponent<SkeletonRef>(helper)->runtimeId, old.runtimeId);
    EXPECT_EQ(store.GetRuntimeRefCount(old.runtimeId), 3u);
    ASSERT_TRUE(Scene::WriteSceneFile(original, Path));
    original.Clear();
    EXPECT_EQ(store.GetRuntime(old.runtimeId), nullptr);
    Model->SetSkeletonIdForTest(NewSkeleton()); // Different import/store order after restart.

    ECS::World restored;
    Hooks(restored);
    for (int i = 0; i < 9; ++i) (void)Entity(restored, ("existing" + std::to_string(i)).c_str());
    Load(restored, false);
    const auto newRoot = Find(restored, "root");
    ASSERT_TRUE(newRoot.IsValid());
    ASSERT_NE(newRoot, root);
    for (const char* name : {"body", "head", "socket"})
    {
        const auto entity = Find(restored, name);
        ASSERT_TRUE(entity.IsValid());
        const auto* ref = restored.GetComponent<SkeletonRef>(entity);
        ASSERT_NE(ref, nullptr);
        EXPECT_EQ(ref->instanceOwner, newRoot);
        EXPECT_EQ(ref->ownerMode, SkeletonInstanceOwner::Entity);
        EXPECT_EQ(ref->runtimeId, 0u);
    }
    ResolveSkinnedMeshAnimation(restored, Assets);
    const auto live = *restored.GetComponent<SkeletonRef>(Find(restored, "body"));
    EXPECT_EQ(live.skeletonId, Model->GetSkeletonId());
    EXPECT_NE(live.skeletonId, old.skeletonId);
    ASSERT_NE(live.runtimeId, 0u);
    EXPECT_EQ(store.GetRuntimeRefCount(live.runtimeId), 3u);
    EXPECT_EQ(restored.GetComponent<SkeletonRef>(Find(restored, "socket"))->runtimeId, live.runtimeId);
    EXPECT_EQ(store.GetRuntime(live.runtimeId)->Source.InstanceOwner, newRoot);
    EXPECT_EQ(store.GetRuntime(live.runtimeId)->Source.WorldId, restored.GetWorldId());
    restored.DestroyEntityImmediate(Find(restored, "head"));
    EXPECT_EQ(store.GetRuntimeRefCount(live.runtimeId), 2u);
    ResolveSkinnedMeshAnimation(restored, Assets);
    EXPECT_EQ(store.GetRuntimeRefCount(live.runtimeId), 2u);
    restored.Clear();
    EXPECT_EQ(store.GetRuntime(live.runtimeId), nullptr);
}

TEST_F(ModelSkeletonPersistence, MissingSharedOwnerStaysUnresolvedThroughResave)
{
    ECS::World original;
    const auto root = Entity(original, "root");
    Part(original, "orphan", root, true);
    original.DestroyEntityImmediate(root);
    ASSERT_TRUE(Scene::WriteSceneFile(original, Path));
    EXPECT_NE(Read().find("SkeletonRef.ownerMode = Entity"), std::string::npos);
    ECS::World restored;
    Hooks(restored);
    Load(restored);
    const auto orphan = Find(restored, "orphan");
    ResolveSkinnedMeshAnimation(restored, Assets);
    const auto* ref = restored.GetComponent<SkeletonRef>(orphan);
    ASSERT_NE(ref, nullptr);
    EXPECT_EQ(ref->ownerMode, SkeletonInstanceOwner::Entity);
    EXPECT_FALSE(ref->instanceOwner.IsValid());
    EXPECT_EQ(ref->runtimeId, 0u);
    ASSERT_TRUE(Scene::WriteSceneFile(restored, Path));
    Load(restored);
    ResolveSkinnedMeshAnimation(restored, Assets);
    EXPECT_EQ(restored.GetComponent<SkeletonRef>(Find(restored, "orphan"))->runtimeId, 0u);
}

TEST_F(ModelSkeletonPersistence, StaleSameSlotRemovalCannotReleaseAnotherActor)
{
    auto& store = SkeletonStore::Instance();
    ECS::World world;
    Hooks(world);
    const auto owner = Entity(world, "old-owner");
    const auto a = Part(world, "old-part", owner);
    ResolveSkinnedMeshAnimation(world, Assets);
    const auto stale = *world.GetComponent<SkeletonRef>(a);
    world.DestroyEntityImmediate(a);
    store.ReclaimRetiredRuntimes();
    const auto nextOwner = Entity(world, "new-owner");
    const auto b = Part(world, "new-part", nextOwner);
    ResolveSkinnedMeshAnimation(world, Assets);
    const auto live = *world.GetComponent<SkeletonRef>(b);
    ASSERT_EQ(live.runtimeId, stale.runtimeId);
    ASSERT_NE(live.runtimeGeneration, stale.runtimeGeneration);
    store.GetRuntime(live.runtimeId)->CompactSkinMatrices.Write()[12] = 7.5f;
    const auto copied = world.Create<SkeletonRef>(stale).GetHandle();
    world.DestroyEntityImmediate(copied); // Removal BEFORE the resolver can repair it.
    EXPECT_EQ(store.GetRuntimeRefCount(live.runtimeId), 1u);
    ASSERT_NE(store.GetRuntime(live.runtimeId), nullptr);
    EXPECT_FLOAT_EQ(store.GetRuntime(live.runtimeId)->CompactSkinMatrices[12], 7.5f);
}

TEST_F(ModelSkeletonPersistence, OwnerEditRegroupsWithoutLeakingThePreviousRuntime)
{
    auto& store = SkeletonStore::Instance();
    ECS::World world;
    Hooks(world);
    const auto ownerA = Entity(world, "a");
    const auto ownerB = Entity(world, "b");
    const auto a = Part(world, "a-part", ownerA);
    const auto b = Part(world, "b-part", ownerB);
    ResolveSkinnedMeshAnimation(world, Assets);
    const auto old = *world.GetComponent<SkeletonRef>(a);
    const auto other = *world.GetComponent<SkeletonRef>(b);
    ASSERT_NE(old.runtimeId, other.runtimeId);
    auto updated = old;
    updated.instanceOwner = ownerB;
    world.AddComponentImmediate(a, updated);
    ResolveSkinnedMeshAnimation(world, Assets);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(a)->runtimeId, other.runtimeId);
    EXPECT_EQ(store.GetRuntime(old.runtimeId), nullptr);
    EXPECT_EQ(store.GetRuntimeRefCount(other.runtimeId), 2u);
}

TEST_F(ModelSkeletonPersistence, RawResetCannotBorrowOrReleaseAnotherWorldsReissuedRuntime)
{
    auto& store = SkeletonStore::Instance();
    ECS::World original;
    Hooks(original);
    const auto owner = Entity(original, "owner");
    const auto part = Part(original, "part", owner);
    ResolveSkinnedMeshAnimation(original, Assets);
    const auto old = *original.GetComponent<SkeletonRef>(part);
    const auto snapshot = original.SerializeWorld();
    const auto generation = original.GetLifecycleResetGeneration();
    original.Clear();
    store.ReclaimRetiredRuntimes();

    ECS::World other;
    Hooks(other);
    const auto otherOwner = Entity(other, "other-owner");
    const auto otherPart = Part(other, "other-part", otherOwner);
    ResolveSkinnedMeshAnimation(other, Assets);
    const auto foreign = *other.GetComponent<SkeletonRef>(otherPart);
    ASSERT_EQ(foreign.runtimeId, old.runtimeId);
    store.GetRuntime(foreign.runtimeId)->CompactSkinMatrices.Write()[12] = 9.0f;

    original.DeserializeWorld(snapshot);
    ASSERT_GT(original.GetLifecycleResetGeneration(), generation);
    ResolveSkinnedMeshAnimation(original, Assets);
    const auto restored = *original.GetComponent<SkeletonRef>(part);
    ASSERT_NE(restored.runtimeId, 0u);
    EXPECT_NE(restored.runtimeId, foreign.runtimeId);
    EXPECT_EQ(store.GetRuntime(restored.runtimeId)->Source.WorldId, original.GetWorldId());
    EXPECT_EQ(store.GetRuntime(restored.runtimeId)->Source.WorldGeneration, original.GetLifecycleResetGeneration());
    EXPECT_EQ(store.GetRuntimeRefCount(foreign.runtimeId), 1u);
    EXPECT_FLOAT_EQ(store.GetRuntime(foreign.runtimeId)->CompactSkinMatrices[12], 9.0f);
}

TEST_F(ModelSkeletonPersistence, SelfOwnedActorsWithOneModelKeepIndependentRuntimes)
{
    auto& store = SkeletonStore::Instance();
    ECS::World world;
    Hooks(world);
    SkeletonRef ref{};
    ref.sourceModelGuid.Set(ModelGuid);
    const auto a = world.Create<SkeletonRef, SkinnedMeshRenderer>(ref, {}).GetHandle();
    const auto b = world.Create<SkeletonRef, SkinnedMeshRenderer>(ref, {}).GetHandle();
    ResolveSkinnedMeshAnimation(world, Assets);
    const auto first = *world.GetComponent<SkeletonRef>(a);
    const auto second = *world.GetComponent<SkeletonRef>(b);
    ASSERT_NE(first.runtimeId, 0u);
    EXPECT_NE(first.runtimeId, second.runtimeId);
    EXPECT_EQ(store.GetRuntime(first.runtimeId)->Source.InstanceOwner, a);
    EXPECT_EQ(store.GetRuntime(second.runtimeId)->Source.InstanceOwner, b);
    ResolveSkinnedMeshAnimation(world, Assets);
    EXPECT_EQ(store.GetRuntimeRefCount(first.runtimeId), 1u);
    EXPECT_EQ(store.GetRuntimeRefCount(second.runtimeId), 1u);
}

TEST_F(ModelSkeletonPersistence, UnloadedSourceClearsCachesAndReloadRestoresTheGroup)
{
    auto& store = SkeletonStore::Instance();
    ECS::World world;
    Hooks(world);
    const auto owner = Entity(world, "owner");
    const auto a = Part(world, "a", owner);
    const auto b = Part(world, "b", owner, true);
    ResolveSkinnedMeshAnimation(world, Assets);
    const auto old = *world.GetComponent<SkeletonRef>(a);
    Model->Unload(); // Retained unloaded asset must not fall back to cached IDs.
    ResolveSkinnedMeshAnimation(world, Assets);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(a)->runtimeId, 0u);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(b)->skeletonId, 0u);
    EXPECT_EQ(world.GetComponent<SkinnedMeshRenderer>(a)->skeletonId, 0u);
    EXPECT_EQ(store.GetRuntime(old.runtimeId), nullptr);
    Model->SetMeshesForTest({});
    Model->SetSkeletonIdForTest(NewSkeleton());
    ResolveSkinnedMeshAnimation(world, Assets);
    const auto live = *world.GetComponent<SkeletonRef>(a);
    EXPECT_NE(live.runtimeId, 0u);
    EXPECT_EQ(live.skeletonId, Model->GetSkeletonId());
    EXPECT_EQ(world.GetComponent<SkeletonRef>(b)->runtimeId, live.runtimeId);
    EXPECT_EQ(store.GetRuntimeRefCount(live.runtimeId), 2u);
}

// The root of a factory model with helper nodes owns the instance and names its model; a helper carries no SkeletonRef.
TEST_F(ModelSkeletonPersistence, AFactoryRootCarriesTheDurableOwner)
{
    ECS::World world;
    Hooks(world);
    RenderServices services;
    ImportedSceneNodeData node{};
    node.Name = "Socket";
    node.SourceNodeIndex = 1;
    node.ParentSourceNodeIndex = -1;
    Model->SetSceneNodesForTest({node});
    const auto result = ModelEntityFactory::CreateFromModel(services, world, *Model, ModelGuid, "Rig");
    ASSERT_TRUE(result.rootEntity.IsValid());
    // The model draws no skinned mesh, so its runtime exists only while an Animator drives it.
    world.AddComponentImmediate(result.rootEntity, Animator{});
    size_t holders = 0;
    world.Query<ECS::Read<SkeletonRef>>().Each([&](auto, const auto&) { ++holders; });
    EXPECT_EQ(holders, 1u) << "a helper of the model carries a SkeletonRef";
    const auto before = *world.GetComponent<SkeletonRef>(result.rootEntity);
    EXPECT_EQ(before.sourceModelGuid.ToGuid(), ModelGuid);
    EXPECT_EQ(before.ownerMode, SkeletonInstanceOwner::Self);
    ResolveSkinnedMeshAnimation(world, Assets);
    const auto after = *world.GetComponent<SkeletonRef>(result.rootEntity);
    ASSERT_NE(after.runtimeId, 0u);
    EXPECT_EQ(SkeletonStore::Instance().GetRuntime(after.runtimeId)->Source.InstanceOwner, result.rootEntity);
}

// The root of a skinned model shares its body's runtime and takes no AnimatorRef, so the body is the one producer
// entity of the pose. The cross-rig bootstrap marks one producer of a runtime: a second one plays the clip unretargeted.
TEST_F(ModelSkeletonPersistence, ARetargetedCharacterHasOneProducerEntity)
{
    ECS::World world;
    Hooks(world);
    const auto root = Entity(world, "root");
    SkeletonRef rootRef{};
    rootRef.sourceModelGuid.Set(ModelGuid);
    world.AddComponentImmediate(root, rootRef);
    const auto body = Part(world, "body", root);
    ResolveSkinnedMeshAnimation(world, Assets);

    const uint32 runtimeId = world.GetComponent<SkeletonRef>(body)->runtimeId;
    ASSERT_NE(runtimeId, 0u);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(root)->runtimeId, runtimeId) << "the root and its body are one instance";
    std::vector<ECS::EntityHandle> producers;
    world.Query<ECS::Read<AnimatorRef>, ECS::Read<SkeletonRef>>().Each(
        [&producers](ECS::EntityHandle entity, const AnimatorRef&, const SkeletonRef&) { producers.push_back(entity); });
    EXPECT_EQ(producers, std::vector<ECS::EntityHandle>{body});
}

// A Pose runtime that takes the slot of a released Skin runtime starts with no palette, and a write of its skeleton gives
// it none.
TEST_F(ModelSkeletonPersistence, APoseRuntimeOnAReusedSlotHoldsNoPalette)
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = Model->GetSkeletonId();
    const uint32 released = store.CreateRuntime(skeletonId, SkeletonRuntimeKind::Skin);
    ASSERT_EQ(store.GetRuntime(released)->CompactSkinMatrices.size(), 3u * 16u);
    store.ReleaseRuntime(released);
    store.ReclaimRetiredRuntimes();

    const uint32 pose = store.CreateRuntime(skeletonId, SkeletonRuntimeKind::Pose);
    ASSERT_EQ(pose, released) << "premise: the Pose runtime reuses the released slot";
    EXPECT_EQ(store.GetRuntimeKind(pose), SkeletonRuntimeKind::Pose);
    EXPECT_TRUE(store.GetRuntime(pose)->CompactSkinMatrices.empty());
    EXPECT_EQ(store.WriteRuntimePalette(pose), nullptr);
    store.SkeletonWritten(skeletonId);
    EXPECT_TRUE(store.GetRuntime(pose)->CompactSkinMatrices.empty()) << "a skeleton write gave the Pose runtime a palette";
    store.ReleaseRuntime(pose);
}

// The palette bones of the live runtimes count Skin runtimes only: a Pose runtime takes no room in the palette atlas.
TEST_F(ModelSkeletonPersistence, APoseRuntimeIsLeftOutOfThePaletteBoneCount)
{
    auto& store = SkeletonStore::Instance();
    const size_t before = store.GetLivePaletteBoneCount();
    const uint32 pose = store.CreateRuntime(Model->GetSkeletonId(), SkeletonRuntimeKind::Pose);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), before);
    const uint32 skin = store.CreateRuntime(Model->GetSkeletonId(), SkeletonRuntimeKind::Skin);
    EXPECT_EQ(store.GetLivePaletteBoneCount(), before + 3u) << "premise: a Skin runtime counts its joints";
    store.ReleaseRuntime(skin);
    store.ReleaseRuntime(pose);
}

namespace
{
uint32 RuntimeIdOf(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetComponent<SkeletonRef>(entity)->runtimeId;
}
} // namespace

// A model that draws no skinned mesh has a Pose runtime only while an Animator on its root drives it.
TEST_F(ModelSkeletonPersistence, ARigidRootGetsAPoseRuntimeOnlyWhileAnAnimatorDrivesIt)
{
    auto& store = SkeletonStore::Instance();
    ECS::World world;
    Hooks(world);
    const auto root = Entity(world, "root");
    const auto part = Part(world, "part", root, true);
    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_EQ(RuntimeIdOf(world, part), 0u) << "a still rigid model holds a runtime";
    EXPECT_EQ(world.GetComponent<SkeletonRef>(part)->skeletonId, Model->GetSkeletonId());

    world.AddComponentImmediate(root, Animator{});
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const uint32 driven = RuntimeIdOf(world, part);
    ASSERT_NE(driven, 0u) << "an Animator on the root gave the model no runtime";
    EXPECT_EQ(store.GetRuntimeKind(driven), SkeletonRuntimeKind::Pose);

    world.RemoveComponentImmediate<Animator>(root);
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_EQ(RuntimeIdOf(world, part), 0u) << "the runtime stays after its Animator left";
    EXPECT_EQ(store.GetRuntime(driven), nullptr);
}

// The resolver reads the add and remove windows of Animator: an Animator that leaves one model while another model
// gains one keeps the count of Animators, and each model still gets the runtime that it needs.
TEST_F(ModelSkeletonPersistence, AnAnimatorMovedToAnotherModelInOneFrameMovesThePoseRuntime)
{
    ECS::World world;
    Hooks(world);
    EnableBoneSocketLifecycleEvents(world);
    const auto firstRoot = Entity(world, "firstRoot");
    world.AddComponentImmediate(firstRoot, Animator{});
    const auto firstPart = Part(world, "firstPart", firstRoot, true);
    const auto secondRoot = Entity(world, "secondRoot");
    const auto secondPart = Part(world, "secondPart", secondRoot, true);
    SkeletonResolveState state;
    world.SwapLifecycleEvents();
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    world.SwapLifecycleEvents();
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    ASSERT_NE(RuntimeIdOf(world, firstPart), 0u) << "premise: the first model's Animator gives it a runtime";
    ASSERT_EQ(RuntimeIdOf(world, secondPart), 0u) << "premise: the second model is still";

    world.RemoveComponentImmediate<Animator>(firstRoot);
    world.AddComponentImmediate(secondRoot, Animator{});
    world.SwapLifecycleEvents();
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const uint32 driven = RuntimeIdOf(world, secondPart);
    EXPECT_NE(driven, 0u) << "the model that gained an Animator got no runtime";
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeKind(driven), SkeletonRuntimeKind::Pose);
    EXPECT_EQ(RuntimeIdOf(world, firstPart), 0u) << "the model that its Animator left keeps its runtime";
}

// The walk up to an Animator stops at a BoneSocket entity and at the root of another model: the pose subtree of an
// Animator above that point leaves the still rigid model out, so the model gets no runtime.
TEST_F(ModelSkeletonPersistence, AnAnimatorAboveASocketOrAnotherModelDrivesNoRigidModel)
{
    ECS::World world;
    Hooks(world);
    const auto character = Entity(world, "character");
    world.AddComponentImmediate(character, Animator{});
    const auto socket = Entity(world, "socket");
    world.AddComponentImmediate(socket, BoneSocket{});
    world.AddComponentImmediate(socket, Parent{character});
    const auto heldRoot = Entity(world, "heldRoot");
    world.AddComponentImmediate(heldRoot, Parent{socket});
    const auto heldPart = Part(world, "heldPart", heldRoot, true);

    const auto wrapper = Entity(world, "wrapper");
    world.AddComponentImmediate(wrapper, Animator{});
    const auto otherRoot = Entity(world, "otherRoot");
    SkeletonRef otherRef{};
    otherRef.sourceModelGuid.Set(ModelGuid);
    world.AddComponentImmediate(otherRoot, otherRef);
    world.AddComponentImmediate(otherRoot, Parent{wrapper});
    const auto innerRoot = Entity(world, "innerRoot");
    world.AddComponentImmediate(innerRoot, Parent{otherRoot});
    const auto innerPart = Part(world, "innerPart", innerRoot, true);

    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_EQ(RuntimeIdOf(world, heldPart), 0u) << "the Animator of a character drives a model held in its socket";
    EXPECT_EQ(RuntimeIdOf(world, innerPart), 0u) << "an Animator above another model drives a model under that model";
}

// The kind of an instance comes from all of its entities: a root listed before its skinned mesh shares its Skin runtime.
TEST_F(ModelSkeletonPersistence, ARootListedBeforeItsSkinnedMeshGetsASkinRuntime)
{
    ECS::World world;
    Hooks(world);
    const auto root = Entity(world, "root");
    SkeletonRef rootRef{};
    rootRef.sourceModelGuid.Set(ModelGuid);
    world.AddComponentImmediate(root, rootRef);
    const auto body = Part(world, "body", root);
    ResolveSkinnedMeshAnimation(world, Assets);

    const uint32 runtimeId = RuntimeIdOf(world, body);
    ASSERT_NE(runtimeId, 0u);
    EXPECT_EQ(RuntimeIdOf(world, root), runtimeId);
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeKind(runtimeId), SkeletonRuntimeKind::Skin);
}

// A clip written into a still rigid model with no Animator asks for a runtime: the animation system requests it, and the
// next pass of the resolver creates a Pose runtime.
TEST_F(ModelSkeletonPersistence, AClipInARigidRootWithoutAnAnimatorRequestsARuntime)
{
    ECS::World world;
    Hooks(world);
    const auto root = Entity(world, "root");
    const auto part = Part(world, "part", root, true);
    world.AddComponentImmediate(part, AnimatorRef{});
    SkeletonResolveState state;
    for (int i = 0; i < 3; ++i) BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    ASSERT_EQ(RuntimeIdOf(world, part), 0u) << "premise: a still rigid model holds no runtime";

    world.GetComponentForWrite<AnimatorRef>(part)->ClipIndex = 77;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_EQ(RuntimeIdOf(world, part), 0u) << "premise: the resolver does not read the AnimatorRef column";

    AnimationSystem animation(nullptr);
    animation.Update(world, 0.0f);
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const uint32 runtimeId = RuntimeIdOf(world, part);
    ASSERT_NE(runtimeId, 0u) << "the clip got no runtime";
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeKind(runtimeId), SkeletonRuntimeKind::Pose);
}

// A Pose runtime that a clip alone holds is released when its clip stops: the animation system reports it once.
TEST_F(ModelSkeletonPersistence, APoseRuntimeIsReleasedWhenItsClipWriterStops)
{
    auto& store = SkeletonStore::Instance();
    ECS::World world;
    Hooks(world);
    const auto root = Entity(world, "root");
    const auto part = Part(world, "part", root, true);
    AnimatorRef clip{};
    clip.ClipIndex = 77;
    world.AddComponentImmediate(part, clip);
    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const uint32 playing = RuntimeIdOf(world, part);
    ASSERT_NE(playing, 0u) << "premise: a held clip gives the model a runtime";

    world.GetComponentForWrite<AnimatorRef>(part)->ClipIndex = 0;
    AnimationSystem animation(nullptr);
    animation.Update(world, 0.0f);
    const uint64 requests = store.GetRuntimeDemandRequests();
    animation.Update(world, 0.0f);
    EXPECT_EQ(store.GetRuntimeDemandRequests(), requests) << "a stopped Pose runtime asks again each frame";
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_EQ(RuntimeIdOf(world, part), 0u) << "the runtime stays after its clip stopped";
    EXPECT_EQ(store.GetRuntime(playing), nullptr);
}

// A Pose instance plays while a clip plays on one of its parts: a part with no clip asks the resolver for no check.
TEST_F(ModelSkeletonPersistence, AnIdlePartOfAPlayingPoseInstanceAsksNoCheck)
{
    auto& store = SkeletonStore::Instance();
    ECS::World world;
    Hooks(world);
    const auto root = Entity(world, "root");
    const auto playing = Part(world, "playing", root, true);
    const auto idle = Part(world, "idle", root, true);
    AnimatorRef clip{};
    clip.ClipIndex = 77;
    world.AddComponentImmediate(playing, clip);
    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const uint32 runtimeId = RuntimeIdOf(world, playing);
    ASSERT_NE(runtimeId, 0u) << "premise: a held clip gives the model a runtime";
    ASSERT_EQ(RuntimeIdOf(world, idle), runtimeId);
    ASSERT_EQ(world.GetComponent<AnimatorRef>(idle)->ClipIndex, 0u) << "premise: one part holds no clip";

    AnimationSystem animation(nullptr);
    animation.Update(world, 0.0f);
    const uint64 requests = store.GetRuntimeDemandRequests();
    animation.Update(world, 0.0f);
    EXPECT_EQ(store.GetRuntimeDemandRequests(), requests) << "a playing Pose instance asks the resolver each frame";
}

// An instance whose shape changes from rigid to skinned gets a runtime of the new kind in place of the old one.
TEST_F(ModelSkeletonPersistence, ARuntimeOfTheWrongKindIsReplaced)
{
    auto& store = SkeletonStore::Instance();
    ECS::World world;
    Hooks(world);
    const auto root = Entity(world, "root");
    world.AddComponentImmediate(root, Animator{});
    const auto part = Part(world, "part", root, true);
    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const uint32 pose = RuntimeIdOf(world, part);
    ASSERT_NE(pose, 0u);
    ASSERT_EQ(store.GetRuntimeKind(pose), SkeletonRuntimeKind::Pose);

    world.AddComponentImmediate(part, SkinnedMeshRenderer{});
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const uint32 skin = RuntimeIdOf(world, part);
    ASSERT_NE(skin, 0u);
    EXPECT_NE(skin, pose) << "the instance kept the runtime of its old kind";
    EXPECT_EQ(store.GetRuntimeKind(skin), SkeletonRuntimeKind::Skin);
    EXPECT_FALSE(store.GetRuntime(skin)->CompactSkinMatrices.empty());
}

// A procedural rig that draws a skinned mesh gets a Skin runtime, also when it held a Pose runtime.
TEST_F(ModelSkeletonPersistence, AProceduralSkinnedEntityGetsASkinRuntime)
{
    auto& store = SkeletonStore::Instance();
    ECS::World world;
    Hooks(world);
    SkinnedMeshRenderer skin{};
    skin.skeletonId = Model->GetSkeletonId();
    SkeletonRef ref{};
    ref.skeletonId = skin.skeletonId;
    ref.runtimeId = store.CreateRuntime(skin.skeletonId, SkeletonRuntimeKind::Pose);
    const auto entity = world.Create<SkinnedMeshRenderer, SkeletonRef>(skin, ref).GetHandle();
    ResolveSkinnedMeshAnimation(world, Assets);

    const uint32 runtimeId = RuntimeIdOf(world, entity);
    ASSERT_NE(runtimeId, 0u);
    EXPECT_EQ(store.GetRuntimeKind(runtimeId), SkeletonRuntimeKind::Skin);
    EXPECT_FALSE(store.GetRuntime(runtimeId)->CompactSkinMatrices.empty());
}

TEST_F(ModelSkeletonPersistence, NonResidentModelDoesNotUseNumericCacheButProceduralRigWorks)
{
    ECS::World world;
    AssetManager withoutModel;
    Hooks(world);
    SkinnedMeshRenderer skin{};
    skin.skeletonId = Model->GetSkeletonId();
    MeshRenderer mesh{};
    mesh.modelAssetGuid.Set(ModelGuid);
    const auto modelEntity = world.Create<SkinnedMeshRenderer, MeshRenderer>(skin, mesh).GetHandle();
    const auto procedural = world.Create<SkinnedMeshRenderer>(skin).GetHandle();
    ResolveSkinnedMeshAnimation(world, withoutModel);
    EXPECT_EQ(world.GetComponent<SkinnedMeshRenderer>(modelEntity)->skeletonId, 0u);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(modelEntity)->runtimeId, 0u);
    EXPECT_NE(world.GetComponent<SkeletonRef>(procedural)->runtimeId, 0u);
}

TEST_F(ModelSkeletonPersistence, ThrowingAddHookLeavesAnUnresolvedReferenceAndRetryWorks)
{
    ECS::World world;
    Hooks(world);
    MeshRenderer mesh{};
    mesh.modelAssetGuid.Set(ModelGuid);
    const auto entity = world.Create<SkinnedMeshRenderer, MeshRenderer>(SkinnedMeshRenderer{}, mesh).GetHandle();
    const auto hook = world.RegisterOnAdd<SkeletonRef>([](SkeletonRef&)
    { throw std::runtime_error("test add hook after publication"); });
    EXPECT_THROW(ResolveSkinnedMeshAnimation(world, Assets), std::runtime_error);
    const auto* published = world.GetComponent<SkeletonRef>(entity);
    ASSERT_NE(published, nullptr);
    EXPECT_EQ(published->runtimeId, 0u);
    EXPECT_EQ(published->runtimeGeneration, 0u);
    EXPECT_EQ(published->sourceModelGuid.ToGuid(), ModelGuid);
    world.UnregisterComponentHook(hook);
    ResolveSkinnedMeshAnimation(world, Assets);
    const auto* repaired = world.GetComponent<SkeletonRef>(entity);
    ASSERT_NE(repaired, nullptr);
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeRefCount(repaired->runtimeId), 1u);
    EXPECT_NE(world.GetComponent<AnimatorRef>(entity), nullptr);
}

TEST_F(ModelSkeletonPersistence, DirectSceneLoadHydratesThroughSharedBinderWithoutSteadyFrameWrites)
{
    ECS::World source;
    const auto owner = Entity(source, "owner");
    Part(source, "body", owner);
    Part(source, "helper", owner, true);
    ASSERT_TRUE(Scene::WriteSceneFile(source, Path));
    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(source, state, Resolves, Assets);
    Hooks(source);
    ECS::World restored;
    Hooks(restored);
    Load(restored);
    BindChangedSkinnedMeshAnimation(restored, state, Resolves, Assets);
    const auto body = Find(restored, "body");
    const auto helper = Find(restored, "helper");
    const auto live = *restored.GetComponent<SkeletonRef>(body);
    ASSERT_NE(live.runtimeId, 0u);
    EXPECT_EQ(restored.GetComponent<SkeletonRef>(helper)->runtimeId, live.runtimeId);
    const auto epoch = SkeletonStore::Instance().GetRuntimeCreateEpoch();
    const auto version = restored.GetGlobalSystemVersion();
    for (int i = 0; i < 3; ++i) BindChangedSkinnedMeshAnimation(restored, state, Resolves, Assets);
    EXPECT_EQ(restored.GetGlobalSystemVersion(), version);
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeCreateEpoch(), epoch);
    restored.DestroyEntityImmediate(Find(restored, "owner"));
    BindChangedSkinnedMeshAnimation(restored, state, Resolves, Assets);
    EXPECT_EQ(restored.GetComponent<SkeletonRef>(body)->runtimeId, 0u);
    EXPECT_EQ(restored.GetComponent<SkeletonRef>(helper)->runtimeId, 0u);
}

TEST_F(ModelSkeletonPersistence, SharedBinderRetainsChangesUntilScenePumpFinishes)
{
    ECS::World world;
    Hooks(world);
    const auto owner = Entity(world, "owner");
    const auto part = Part(world, "part", owner);
    RenderServices services;
    SceneBuildPump pump;
    pump.Begin(world, services);
    ASSERT_TRUE(pump.IsActive());
    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(part)->runtimeId, 0u);
    EXPECT_EQ(state.WorldId, 0u);
    pump.Reset();
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_NE(world.GetComponent<SkeletonRef>(part)->runtimeId, 0u);
}

TEST_F(ModelSkeletonPersistence, SharedBinderObservesHelperSourceReadinessAndUnloadWithoutEcsWrites)
{
    ECS::World world;
    Hooks(world);
    const auto owner = Entity(world, "owner");
    world.AddComponentImmediate(owner, Animator{}); // a model that draws no skinned mesh has a runtime while driven
    const auto helper = Part(world, "helper", owner, true);
    Model->Unload();
    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(helper)->runtimeId, 0u);
    for (int i = 0; i < 3; ++i) BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const auto version = world.GetGlobalSystemVersion();
    Model->SetMeshesForTest({});
    Model->SetSkeletonIdForTest(NewSkeleton());
    EXPECT_EQ(world.GetGlobalSystemVersion(), version);
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const auto ready = *world.GetComponent<SkeletonRef>(helper);
    ASSERT_NE(ready.runtimeId, 0u);
    EXPECT_EQ(ready.skeletonId, Model->GetSkeletonId());
    for (int i = 0; i < 3; ++i) BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    Model->Unload();
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(helper)->runtimeId, 0u);
    EXPECT_EQ(SkeletonStore::Instance().GetRuntime(ready.runtimeId), nullptr);
}

TEST_F(ModelSkeletonPersistence, MeshModelReassignmentChangesOnlyThatSourcesInstanceGroup)
{
    ECS::World world;
    Hooks(world);
    const auto owner = Entity(world, "owner");
    const auto mesh = Part(world, "mesh", owner);
    const auto body = Part(world, "body", owner);
    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const auto previous = *world.GetComponent<SkeletonRef>(mesh);
    const auto otherGuid = GUID::Generate();
    auto otherModel = MakeShared<ModelAsset>(otherGuid, Directory / "other.fbx");
    otherModel->SetMeshesForTest({});
    otherModel->SetSkeletonIdForTest(NewSkeleton());
    Assets.RegisterLoadedAsset(otherGuid, otherModel);
    auto changedMesh = *world.GetComponent<MeshRenderer>(mesh);
    changedMesh.modelAssetGuid.Set(otherGuid);
    world.AddComponentImmediate(mesh, changedMesh);
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    const auto updated = *world.GetComponent<SkeletonRef>(mesh);
    EXPECT_EQ(updated.sourceModelGuid.ToGuid(), otherGuid);
    EXPECT_EQ(updated.skeletonId, otherModel->GetSkeletonId());
    EXPECT_NE(updated.runtimeId, previous.runtimeId);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(body)->runtimeId, previous.runtimeId);
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeRefCount(previous.runtimeId), 1u);
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeRefCount(updated.runtimeId), 1u);
}

// A helper node saved before rig sources were durable carries only a numeric
// cache. Nothing can rebuild its rig, and the artist has to hear that once,
// with the fix, rather than watch the socket stop following the animation.
TEST_F(ModelSkeletonPersistence, SourcelessHelperIsRefusedLoudlyOncePerOwner)
{
    ECS::World world;
    Hooks(world);
    const auto owner = Entity(world, "owner");
    const auto socket = Entity(world, "legacy-socket");
    world.AddComponentImmediate(socket, Parent{owner});
    Name name{};
    std::strncpy(name.value, "Hand_Socket", sizeof(name.value) - 1);
    world.AddComponentImmediate(socket, name);
    SkeletonRef legacy{};
    legacy.skeletonId = 123456;
    world.AddComponentImmediate(socket, legacy);

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    SkeletonResolveState state;
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    world.AddComponentImmediate(socket, legacy); // a second change must not report again
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Hand_Socket"), 1u);
    EXPECT_NE(TestLog::FirstLineContaining(lines, "Hand_Socket").find("sourceModelGuid"), std::string::npos)
        << "the refusal must name the fix";
    EXPECT_EQ(world.GetComponent<SkeletonRef>(socket)->runtimeId, 0u);

    auto repaired = *world.GetComponent<SkeletonRef>(socket);
    repaired.sourceModelGuid.Set(ModelGuid);
    repaired.ownerMode = SkeletonInstanceOwner::Entity;
    repaired.instanceOwner = owner;
    world.AddComponentImmediate(socket, repaired);
    BindChangedSkinnedMeshAnimation(world, state, Resolves, Assets);
    EXPECT_EQ(world.GetComponent<SkeletonRef>(socket)->skeletonId, Model->GetSkeletonId());
    EXPECT_TRUE(state.ReportedSourceless.empty()) << "a resolved node leaves the reported set";

    ResolveSkinnedMeshAnimation(world, Assets);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Hand_Socket"), 1u);
}
