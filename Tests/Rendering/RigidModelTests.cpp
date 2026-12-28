// Models whose nodes animate and that draw no skinned mesh, spawned through the model entity factory: each animated
// node is a carrier entity with a BoneSocket under the model root, the drawn parts are its identity children, and the
// root holds the one SkeletonRef and AnimatorRef of the instance. The frame runs the systems of the engine's schedule
// that place the parts: the skeleton resolver, the socket resolve pass, the producers, the socket write and the
// hierarchy.

#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Animation/Nodes/ClipPlayerNode.h"
#include "Animation/TimelineAsset.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketSystem.h"
#include "ECSModules/Rendering/Systems/TimelinePlaybackSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Systems/BoneSocketResolutions.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Mathematics/MatrixOps.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scripting/ScriptsConfig.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <glm/glm.hpp>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <tuple>
#include <vector>

using namespace GameEngine;
using Components::BoneSocket;
using Components::SkeletonRef;
using Components::Transform;
using Engine::Renderer::SkeletonStore;
using Mathematics::Matrix4x4;

namespace
{

constexpr uint32 kLid = 1;
constexpr uint32 kWheel = 2;
constexpr float kWheelScale = 2.0f;

void StoreColumnMajor(const Matrix4x4& matrix, float* out)
{
    std::memcpy(out, matrix.Data(), 16 * sizeof(float));
}

// Base -> Lid (one meter up) and Base -> Wheel (one meter along X, scaled by kWheelScale). No skin binds a node.
uint32 MakeMachineSkeleton()
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(3);
    auto* skeleton = store.Get(skeletonId);
    skeleton->Parent = {-1, 0, 0};
    skeleton->RestTranslation = {0, 0, 0, 0, 1, 0, 1, 0, 0};
    skeleton->RestRotation = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    skeleton->RestScale = {1, 1, 1, 1, 1, 1, kWheelScale, kWheelScale, kWheelScale};
    skeleton->BoneNames = {"Base", "Lid", "Wheel"};
    skeleton->BuildBoneNameLookup();
    return skeletonId;
}

Mesh MakePart(const char* name, int32 node, const Matrix4x4& placement, bool skinned = false)
{
    Mesh mesh;
    mesh.Name = name;
    mesh.Vertices.resize(3);
    mesh.Indices = {0u, 1u, 2u};
    mesh.SourceNodeIndex = node;
    StoreColumnMajor(placement, mesh.SourceNodeTransform);
    if (skinned)
    {
        mesh.Skinned = true;
        mesh.Joints0.resize(mesh.Vertices.size() * 4);
        mesh.Weights0.resize(mesh.Vertices.size() * 4);
    }
    return mesh;
}

Matrix4x4 LidPlacement()
{
    return Mathematics::MakeTranslation({0.0f, 1.0f, 0.0f});
}

Matrix4x4 WheelPlacement()
{
    return Mathematics::MakeTranslation({1.0f, 0.0f, 0.0f}) *
           Mathematics::MakeScale({kWheelScale, kWheelScale, kWheelScale});
}

// A machine with a lid part and a wheel part, and no skinned mesh. `hasClips` marks it as a file with clips, so the
// factory gives its root an Animator.
SharedPtr<ModelAsset> MakeMachineModel(bool hasClips)
{
    auto model = MakeShared<ModelAsset>(GUID::Generate(), std::filesystem::path("Machine.gltf"));
    Vector<Mesh> meshes;
    meshes.push_back(MakePart("Lid", kLid, LidPlacement()));
    meshes.push_back(MakePart("Wheel", kWheel, WheelPlacement()));
    model->SetMeshesForTest(std::move(meshes));
    model->SetSkeletonIdForTest(MakeMachineSkeleton());
    model->SetHasAnimationsForTest(hasClips);
    return model;
}

// A one-second clip that holds the lid at `x` meters along X, one meter up.
SharedPtr<AnimationClip> MakeLidClip(float x)
{
    AnimKeyframe key{};
    key.translation[0] = x;
    key.translation[1] = 1.0f;
    key.rotation[3] = 1.0f;
    key.scale[0] = key.scale[1] = key.scale[2] = 1.0f;
    AnimChannel channel{};
    channel.boneIndex = kLid;
    channel.path = AnimPath::Translation;
    channel.keys = {key};
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://LidOpen"));
    clip->SetChannelsAndDurationForTest({channel}, 1.0f);
    return clip;
}

uint32 RegisterLidClip(float x)
{
    const SharedPtr<AnimationClip> clip = MakeLidClip(x);
    return Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
}

// One spawned machine: its root and its two drawn parts.
struct Machine
{
    ECS::EntityHandle Root;
    ECS::EntityHandle Lid;
    ECS::EntityHandle Wheel;
};

ECS::EntityHandle ParentOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    return parent ? parent->Entity : ECS::EntityHandle{};
}

Matrix4x4 LocalOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const Transform& local = *world.GetComponent<Transform>(entity);
    return local.ToMatrix4x4(local.GetPosition() - Mathematics::WorldPosition{});
}

Matrix4x4 WorldOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto& pose = *world.GetComponent<Components::WorldTransform>(entity);
    return pose.ToMatrix4x4(pose.GetPosition() - Mathematics::WorldPosition{});
}

void ExpectMatrixNear(const Matrix4x4& actual, const Matrix4x4& expected)
{
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            EXPECT_NEAR(actual[column][row], expected[column][row], 1e-5f) << "column " << column << " row " << row;
}

void ExpectWorldTranslation(const ECS::World& world, ECS::EntityHandle entity, float x, float y, float z)
{
    const glm::vec4 translation = WorldOf(world, entity).GetGLM()[3];
    EXPECT_NEAR(translation.x, x, 1e-5f);
    EXPECT_NEAR(translation.y, y, 1e-5f);
    EXPECT_NEAR(translation.z, z, 1e-5f);
}

uint32 RootRuntimeOf(const ECS::World& world, const Machine& machine)
{
    return world.GetComponent<SkeletonRef>(machine.Root)->runtimeId;
}

// The systems of one engine frame that place the parts of an animated model, in the order of the engine's schedule.
class RigidModelFrame
{
  public:
    explicit RigidModelFrame(AssetManager& assets) : m_Assets(assets) {}

    void Update(ECS::World& world)
    {
        Engine::Renderer::ResolveSkinnedMeshAnimation(world, m_Assets);
        m_Resolve.Update(world, 0.0f);
        m_Graph.Update(world, 0.0f);
        m_Animation.Update(world, 0.0f);
        m_Sockets.Update(world, 0.0f);
        m_Hierarchy.Update(world, 0.0f);
    }

  private:
    AssetManager& m_Assets;
    std::shared_ptr<Engine::Renderer::BoneSocketResolutions> m_Table =
        std::make_shared<Engine::Renderer::BoneSocketResolutions>();
    Engine::Renderer::BoneSocketResolveSystem m_Resolve{m_Table};
    Engine::Renderer::AnimationGraphSystem m_Graph{nullptr};
    Engine::Renderer::AnimationSystem m_Animation{nullptr};
    Engine::Renderer::BoneSocketSystem m_Sockets{m_Table};
    Engine::Renderer::TransformHierarchySystem m_Hierarchy;
};

class RigidModelTests : public testing::Test
{
  protected:
    Machine Spawn(ECS::World& world, bool hasClips)
    {
        Model = MakeMachineModel(hasClips);
        Assets.RegisterLoadedAsset(Model->GetGUID(), Model);
        const Engine::Renderer::ModelEntityResult result =
            Engine::Renderer::ModelEntityFactory::CreateFromModel(Services, world, *Model, Model->GetGUID(), "Machine");
        Machine machine;
        machine.Root = result.rootEntity;
        if (result.submeshEntities.size() == 2)
        {
            machine.Lid = result.submeshEntities[0];
            machine.Wheel = result.submeshEntities[1];
        }
        return machine;
    }

    // Writes `clip` into the root's AnimatorRef, held at time 0, as every clip writer does for the pose subtree.
    static void PlayOnRoot(ECS::World& world, const Machine& machine, uint32 clip)
    {
        Components::AnimatorRef animator = Engine::Renderer::Playback::Snapshot(world, machine.Root);
        Engine::Renderer::Playback::SetAnimation(animator, clip);
        animator.Flags |= Components::AnimatorRef::kFlag_Paused;
        Engine::Renderer::Playback::Reanchor(world, machine.Root, animator);
    }

    Engine::Renderer::RenderServices Services;
    AssetManager Assets;
    SharedPtr<ModelAsset> Model;
};

} // namespace

// A glTF part sits under the carrier of its node with an identity Transform; the carrier holds the node's placement
// and a socket that names the node and takes its scale.
TEST_F(RigidModelTests, AGltfPartIsAnIdentityChildOfItsNodeCarrier)
{
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, false);
    ASSERT_TRUE(machine.Lid.IsValid());

    for (const auto& [part, key, placement] :
         {std::tuple{machine.Lid, "Lid", LidPlacement()}, std::tuple{machine.Wheel, "Wheel", WheelPlacement()}})
    {
        const ECS::EntityHandle carrier = ParentOf(world, part);
        const auto* socket = world.GetComponent<BoneSocket>(carrier);
        ASSERT_NE(socket, nullptr) << key << ": the part does not sit under a node carrier";
        EXPECT_EQ(socket->BoneNameView(), key);
        EXPECT_TRUE(socket->InheritBoneScale);
        EXPECT_TRUE(socket->MadeByModelFactory);
        EXPECT_EQ(ParentOf(world, carrier), machine.Root);
        ExpectMatrixNear(LocalOf(world, carrier), placement);
        ExpectMatrixNear(LocalOf(world, part), Matrix4x4::Identity());
        EXPECT_EQ(world.GetComponent<SkeletonRef>(part), nullptr) << key << ": a part carries a SkeletonRef";
        EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(part), nullptr) << key << ": a part carries an AnimatorRef";
    }
}

// A still part keeps the scale of its imported node: its carrier sits at the node's rest frame with the node's scale.
TEST_F(RigidModelTests, AnImportedPartKeepsItsNodeScale)
{
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, false);
    RigidModelFrame frame(Assets);
    frame.Update(world);
    frame.Update(world);

    ExpectMatrixNear(WorldOf(world, machine.Wheel), WheelPlacement());
}

// A still model holds no runtime and no part carries a SkeletonRef, so no part is refreshed each frame and no palette
// is uploaded.
TEST_F(RigidModelTests, AStaticModelHasNoRuntimeAndNoAlwaysRefreshMember)
{
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, false);
    RigidModelFrame frame(Assets);
    frame.Update(world);
    frame.Update(world);

    const auto* rootRef = world.GetComponent<SkeletonRef>(machine.Root);
    ASSERT_NE(rootRef, nullptr) << "the root does not name its model";
    EXPECT_EQ(rootRef->sourceModelGuid.ToGuid(), Model->GetGUID());
    EXPECT_EQ(rootRef->runtimeId, 0u) << "a still model holds a runtime";
    EXPECT_NE(world.GetComponent<Components::AnimatorRef>(machine.Root), nullptr);
    size_t holders = 0;
    world.Query<ECS::Read<SkeletonRef>>().Each([&](ECS::EntityHandle, const SkeletonRef&) { ++holders; });
    EXPECT_EQ(holders, 1u) << "an entity other than the root holds a SkeletonRef";
}

// A model with clips holds its Pose runtime from the spawn, so a clip written in the frame of the spawn moves its part.
TEST_F(RigidModelTests, ARigidModelPlaysAClipFromTheSpawnFrame)
{
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, true);
    const uint32 runtimeId = RootRuntimeOf(world, machine);
    ASSERT_NE(runtimeId, 0u) << "the factory gave the model no runtime";
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeKind(runtimeId), Engine::Renderer::SkeletonRuntimeKind::Pose);
    PlayOnRoot(world, machine, RegisterLidClip(2.0f));
    RigidModelFrame frame(Assets);
    frame.Update(world);

    ExpectWorldTranslation(world, machine.Lid, 2.0f, 1.0f, 0.0f);
    ExpectWorldTranslation(world, machine.Wheel, 1.0f, 0.0f, 0.0f);
}

// A model without clips holds no runtime. An Animator added to it gives it one at the next frame start, and the clip
// written into its root moves its part.
TEST_F(RigidModelTests, ARigidModelWithoutClipsPlaysAClipFromAnAddedAnimator)
{
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, false);
    RigidModelFrame frame(Assets);
    frame.Update(world);
    ASSERT_EQ(RootRuntimeOf(world, machine), 0u) << "premise: a still model holds no runtime";

    world.AddComponentImmediate(machine.Root, Components::Animator{});
    PlayOnRoot(world, machine, RegisterLidClip(2.0f));
    frame.Update(world);
    frame.Update(world);

    EXPECT_NE(RootRuntimeOf(world, machine), 0u);
    ExpectWorldTranslation(world, machine.Lid, 2.0f, 1.0f, 0.0f);
}

// A crossfade halfway from a clip that holds the lid at X 0 to one that holds it at X 2 puts the lid at X 1.
TEST_F(RigidModelTests, ARigidPartFollowsACrossfade)
{
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, true);
    PlayOnRoot(world, machine, RegisterLidClip(0.0f));
    Components::AnimatorRef animator = Engine::Renderer::Playback::Snapshot(world, machine.Root);
    Engine::Renderer::Playback::SetAnimation(animator, RegisterLidClip(2.0f), 1.0f);
    animator.BlendAnchor = 0.5f;
    Engine::Renderer::Playback::Reanchor(world, machine.Root, animator);
    RigidModelFrame frame(Assets);
    frame.Update(world);

    ExpectWorldTranslation(world, machine.Lid, 1.0f, 1.0f, 0.0f);
}

// An animation graph on the model's root moves its part.
TEST_F(RigidModelTests, ARigidPartFollowsTheGraph)
{
    auto& graphs = Animation::AnimationGraphStore::Instance();
    graphs.ClearForTest();
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, true);
    auto node = std::make_unique<Animation::ClipPlayerNode>();
    node->SetClip(MakeLidClip(2.0f));
    auto player = std::make_unique<Animation::AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    auto* animator = world.GetComponentForWrite<Components::Animator>(machine.Root);
    ASSERT_NE(animator, nullptr) << "premise: a model with clips has an Animator on its root";
    animator->source = Components::AnimatorPlaybackSource::Graph;
    animator->graphRuntimeId = graphs.Create(std::move(player));
    animator->graphPaused = true;
    RigidModelFrame frame(Assets);
    frame.Update(world);

    ExpectWorldTranslation(world, machine.Lid, 2.0f, 1.0f, 0.0f);
    graphs.ClearForTest();
}

// An animation graph on a wrapper above a model without clips drives the model: the model gets its runtime, and the
// graph moves its part.
TEST_F(RigidModelTests, AGraphOnAWrapperDrivesARigidModel)
{
    auto& graphs = Animation::AnimationGraphStore::Instance();
    graphs.ClearForTest();
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, false);
    const ECS::EntityHandle wrapper = world.CreateEntity();
    world.AddComponentImmediate(wrapper, Transform{});
    world.AddComponentImmediate(machine.Root, Components::Parent{wrapper});
    auto node = std::make_unique<Animation::ClipPlayerNode>();
    node->SetClip(MakeLidClip(2.0f));
    auto player = std::make_unique<Animation::AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphs.Create(std::move(player));
    animator.graphPaused = true;
    world.AddComponentImmediate(wrapper, animator);
    RigidModelFrame frame(Assets);
    frame.Update(world);
    frame.Update(world);

    EXPECT_NE(RootRuntimeOf(world, machine), 0u);
    ExpectWorldTranslation(world, machine.Lid, 2.0f, 1.0f, 0.0f);
    graphs.ClearForTest();
}

namespace
{

// The engine, whose asset manager the timeline system reads.
class RigidModelTimelineTests : public RigidModelTests
{
  protected:
    void SetUp() override
    {
        ApplicationConfig config{};
        config.AssetDirectory = TestPaths::StagedEngineAssetsDir().string();
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
    }

    void TearDown() override { EngineCore::GetInstance().Shutdown(); }

    // An Animator that plays a timeline with one animation track: the lid clip at `x`, from time 0.
    static Components::Animator LidTimelineAnimator(float x)
    {
        const SharedPtr<AnimationClip> clip = MakeLidClip(x);
        Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
        const std::string document = std::string(R"({"schemaVersion": 1, "assetType": "Timeline", "tracks": [
  {"type": "animation", "name": "Clip", "animationKeys": [{"time": 0, "animationGuid": ")") +
                                     clip->GetGUID().ToString() + R"("}]}]})";
        const GUID timelineGuid = GUID::Generate();
        auto timeline =
            MakeShared<Animation::TimelineAsset>(timelineGuid, std::filesystem::path("Synthetic://LidTimeline"));
        EXPECT_TRUE(timeline->LoadFromData(
            std::span<const uint8>(reinterpret_cast<const uint8*>(document.data()), document.size())));
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(timelineGuid, timeline);

        Components::Animator animator{};
        animator.source = Components::AnimatorPlaybackSource::Timeline;
        animator.timelineGuid.Set(timelineGuid);
        animator.autoPlayOnEnterPlayMode = true;
        animator.loop = false;
        return animator;
    }

    // One frame with the timeline system first, as in the engine's schedule.
    void TimelineFrame(ECS::World& world, RigidModelFrame& frame)
    {
        m_Timeline.Update(world, 0.01f);
        frame.Update(world);
    }

  private:
    Engine::Renderer::TimelinePlaybackSystem m_Timeline{nullptr};
};

} // namespace

// A timeline on the model's own Animator writes its clip into the root, the model's one producer, and the part moves.
TEST_F(RigidModelTimelineTests, ATimelineDrivesARigidModel)
{
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, true);
    auto* animator = world.GetComponentForWrite<Components::Animator>(machine.Root);
    ASSERT_NE(animator, nullptr) << "premise: a model with clips has an Animator on its root";
    *animator = LidTimelineAnimator(2.0f);
    RigidModelFrame frame(Assets);
    TimelineFrame(world, frame);
    TimelineFrame(world, frame);

    ExpectWorldTranslation(world, machine.Lid, 2.0f, 1.0f, 0.0f);
}

// A timeline on a wrapper above a model without clips drives the model: the model gets its runtime at a later frame
// start, and the part moves.
TEST_F(RigidModelTimelineTests, ATimelineAboveARigidModelWithoutAnAnimatorDrivesIt)
{
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, false);
    ASSERT_EQ(world.GetComponent<Components::Animator>(machine.Root), nullptr)
        << "premise: a model without clips has no Animator";
    const ECS::EntityHandle wrapper = world.CreateEntity();
    world.AddComponentImmediate(wrapper, Transform{});
    world.AddComponentImmediate(wrapper, LidTimelineAnimator(2.0f));
    world.AddComponentImmediate(machine.Root, Components::Parent{wrapper});
    RigidModelFrame frame(Assets);
    for (int frameIndex = 0; frameIndex < 3; ++frameIndex)
        TimelineFrame(world, frame);

    EXPECT_NE(RootRuntimeOf(world, machine), 0u);
    ExpectWorldTranslation(world, machine.Lid, 2.0f, 1.0f, 0.0f);
}

namespace
{

ImportedSceneNodeData MakeHelper(const char* name, int32 node, int32 parent, const Matrix4x4& world,
                                 const Matrix4x4& local)
{
    ImportedSceneNodeData helper;
    helper.Name = name;
    helper.SourceNodeIndex = node;
    helper.ParentSourceNodeIndex = parent;
    StoreColumnMajor(world, helper.Transform);
    StoreColumnMajor(local, helper.LocalTransform);
    return helper;
}

// An FBX character: a skinned body on the Wheel node, below the Base helper. With `withLid`, the Lid node is a helper
// with no skinned mesh below it.
SharedPtr<ModelAsset> MakeFbxCharacter(bool withLid)
{
    auto model = MakeShared<ModelAsset>(GUID::Generate(), std::filesystem::path("Character.fbx"));
    Vector<Mesh> meshes;
    meshes.push_back(MakePart("Body", kWheel, Matrix4x4::Identity(), true));
    model->SetMeshesForTest(std::move(meshes));
    model->SetSkeletonIdForTest(MakeMachineSkeleton());
    Vector<ImportedSceneNodeData> helpers;
    helpers.push_back(MakeHelper("Base", 0, -1, Matrix4x4::Identity(), Matrix4x4::Identity()));
    helpers.push_back(MakeHelper("Wheel", kWheel, 0, WheelPlacement(), WheelPlacement()));
    if (withLid)
        helpers.push_back(MakeHelper("Lid", kLid, 0, LidPlacement(), LidPlacement()));
    model->SetSceneNodesForTest(std::move(helpers));
    return model;
}

ECS::EntityHandle FindByName(ECS::World& world, std::string_view name)
{
    ECS::EntityHandle found;
    world.Query<ECS::Read<Components::Name>>().Each([&](ECS::EntityHandle entity, const Components::Name& value) {
        if (value.View() == name)
            found = entity;
    });
    return found;
}

} // namespace

// The helpers above an FBX character's skinned body stay plain, so the pose subtree of the root reaches the body; a
// helper with no skinned mesh below it follows its node through a socket.
TEST_F(RigidModelTests, AnFbxSkinnedCharacterWithHelpersKeepsItsPoseSubtree)
{
    ECS::World world(nullptr);
    const SharedPtr<ModelAsset> model = MakeFbxCharacter(true);
    const Engine::Renderer::ModelEntityResult result =
        Engine::Renderer::ModelEntityFactory::CreateFromModel(Services, world, *model, model->GetGUID(), "Character");
    ASSERT_EQ(result.submeshEntities.size(), 1u);

    std::vector<ECS::EntityHandle> subtree;
    Components::ParentRelationIndex index;
    Engine::Renderer::CollectPoseSubtree(world, result.rootEntity, index, subtree);
    for (const char* plain : {"Base", "Wheel"})
    {
        const ECS::EntityHandle helper = FindByName(world, plain);
        EXPECT_EQ(world.GetComponent<BoneSocket>(helper), nullptr) << plain << " holds a socket";
        EXPECT_NE(std::find(subtree.begin(), subtree.end(), helper), subtree.end()) << plain;
    }
    EXPECT_NE(std::find(subtree.begin(), subtree.end(), result.submeshEntities[0]), subtree.end())
        << "the pose subtree does not reach the skinned body";
    const auto* lid = world.GetComponent<BoneSocket>(FindByName(world, "Lid"));
    ASSERT_NE(lid, nullptr) << "the Lid helper does not follow its node";
    EXPECT_EQ(lid->BoneNameView(), "Lid");
}

// An FBX character whose helpers all hold its skinned body gets no socket, so no bone of its runtime is watched and its
// body stays eligible for the GPU pose path.
TEST_F(RigidModelTests, AnFbxSkinnedCharacterWithoutRigidPartsStaysGpuEligible)
{
    ECS::World world(nullptr);
    const SharedPtr<ModelAsset> model = MakeFbxCharacter(false);
    Assets.RegisterLoadedAsset(model->GetGUID(), model);
    const Engine::Renderer::ModelEntityResult result =
        Engine::Renderer::ModelEntityFactory::CreateFromModel(Services, world, *model, model->GetGUID(), "Character");
    ASSERT_EQ(result.submeshEntities.size(), 1u);
    RigidModelFrame frame(Assets);
    frame.Update(world);

    EXPECT_EQ(world.Query<ECS::Read<BoneSocket>>().Count(), 0u);
    const uint32 runtimeId = world.GetComponent<SkeletonRef>(result.submeshEntities[0])->runtimeId;
    ASSERT_NE(runtimeId, 0u);
    EXPECT_TRUE(SkeletonStore::Instance().GetRuntime(runtimeId)->WatchedBones.empty())
        << "a bone of the character is watched";
}

namespace
{

// An FBX character with the Lid helper, spawned into a world that records its lifecycle windows, as the engine's world
// does: the frame boundary swaps them before the frame's systems.
struct CharacterWithNull
{
    ECS::EntityHandle Root;
    ECS::EntityHandle Body;
    ECS::EntityHandle Null;
};

CharacterWithNull SpawnCharacterWithNull(ECS::World& world, Engine::Renderer::RenderServices& services,
                                         AssetManager& assets)
{
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const SharedPtr<ModelAsset> model = MakeFbxCharacter(true);
    assets.RegisterLoadedAsset(model->GetGUID(), model);
    const Engine::Renderer::ModelEntityResult result =
        Engine::Renderer::ModelEntityFactory::CreateFromModel(services, world, *model, model->GetGUID(), "Character");
    CharacterWithNull character;
    character.Root = result.rootEntity;
    character.Body = result.submeshEntities.empty() ? ECS::EntityHandle{} : result.submeshEntities[0];
    character.Null = FindByName(world, "Lid");
    return character;
}

void RecordedFrame(ECS::World& world, RigidModelFrame& frame)
{
    world.SwapLifecycleEvents();
    frame.Update(world);
}

const Engine::Renderer::SkeletonRuntimeState& BodyRuntimeOf(const ECS::World& world, const CharacterWithNull& character)
{
    return *SkeletonStore::Instance().GetRuntime(world.GetComponent<SkeletonRef>(character.Body)->runtimeId);
}

std::vector<uint32> WatchedBonesOf(const Engine::Renderer::SkeletonRuntimeState& runtime)
{
    std::vector<uint32> bones;
    for (const Engine::Renderer::WatchedBone& watched : runtime.WatchedBones)
        bones.push_back(watched.Bone);
    return bones;
}

} // namespace

// A bare null that the factory made on a skinned character resolves, but watches no bone, so the body keeps the GPU
// pose path.
TEST_F(RigidModelTests, ABareNullKeepsASkinnedCharacterOnTheGpu)
{
    ECS::World world(nullptr);
    const CharacterWithNull character = SpawnCharacterWithNull(world, Services, Assets);
    ASSERT_TRUE(character.Null.IsValid());
    ASSERT_TRUE(world.GetComponent<BoneSocket>(character.Null)->MadeByModelFactory);
    RigidModelFrame frame(Assets);
    RecordedFrame(world, frame);
    RecordedFrame(world, frame);

    EXPECT_EQ(world.GetComponent<Components::BoneSocketStatus>(character.Null)->State,
              Components::BoneSocketState::Attached);
    EXPECT_TRUE(BodyRuntimeOf(world, character).WatchedBones.empty()) << "the bare null watches its bone";
}

// A child put under that null, or a light put on it, starts its watch in the next frame, and the watch ends when the
// child or the light leaves.
TEST_F(RigidModelTests, AChildAddedToANullStartsItsWatch)
{
    ECS::World world(nullptr);
    const CharacterWithNull character = SpawnCharacterWithNull(world, Services, Assets);
    RigidModelFrame frame(Assets);
    RecordedFrame(world, frame);
    ASSERT_TRUE(BodyRuntimeOf(world, character).WatchedBones.empty()) << "premise: the bare null watches nothing";

    const ECS::EntityHandle item = world.CreateEntity();
    world.AddComponentImmediate(item, Transform{});
    world.AddComponentImmediate(item, Components::Parent{character.Null});
    RecordedFrame(world, frame);
    EXPECT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid});

    world.DestroyEntityImmediate(item);
    RecordedFrame(world, frame);
    EXPECT_TRUE(BodyRuntimeOf(world, character).WatchedBones.empty()) << "the watch outlived the child";

    // A light added to the null itself moves the null's row, and the move stamps its BoneSocket and Parent columns.
    world.AddComponentImmediate(character.Null, Components::Light{});
    RecordedFrame(world, frame);
    EXPECT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid}) << "the light starts no watch";

    world.RemoveComponentImmediate<Components::Light>(character.Null);
    RecordedFrame(world, frame);
    EXPECT_TRUE(BodyRuntimeOf(world, character).WatchedBones.empty()) << "the watch outlived the light";
}

// An entity that moves from the root onto that null starts its watch: the Parent write names it.
TEST_F(RigidModelTests, AChildMovedOntoANullStartsItsWatch)
{
    ECS::World world(nullptr);
    const CharacterWithNull character = SpawnCharacterWithNull(world, Services, Assets);
    const ECS::EntityHandle item = world.CreateEntity();
    world.AddComponentImmediate(item, Transform{});
    world.AddComponentImmediate(item, Components::Parent{character.Root});
    RigidModelFrame frame(Assets);
    RecordedFrame(world, frame);
    ASSERT_TRUE(BodyRuntimeOf(world, character).WatchedBones.empty()) << "premise: the bare null watches nothing";

    world.GetComponentForWrite<Components::Parent>(item)->Entity = character.Null;
    RecordedFrame(world, frame);
    EXPECT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid})
        << "the moved child starts no watch";
}

// A child that loses its Parent, or that moves to another parent, ends the watch of that null.
TEST_F(RigidModelTests, AChildThatLeavesANullEndsItsWatch)
{
    ECS::World world(nullptr);
    const CharacterWithNull character = SpawnCharacterWithNull(world, Services, Assets);
    const ECS::EntityHandle item = world.CreateEntity();
    world.AddComponentImmediate(item, Transform{});
    world.AddComponentImmediate(item, Components::Parent{character.Null});
    RigidModelFrame frame(Assets);
    RecordedFrame(world, frame);
    ASSERT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid}) << "premise: the child watches";

    world.RemoveComponentImmediate<Components::Parent>(item);
    RecordedFrame(world, frame);
    EXPECT_TRUE(BodyRuntimeOf(world, character).WatchedBones.empty()) << "the watch outlived the removed Parent";

    world.AddComponentImmediate(item, Components::Parent{character.Null});
    RecordedFrame(world, frame);
    ASSERT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid}) << "premise: the child watches";
    world.GetComponentForWrite<Components::Parent>(item)->Entity = character.Root;
    RecordedFrame(world, frame);
    EXPECT_TRUE(BodyRuntimeOf(world, character).WatchedBones.empty()) << "the watch outlived the move to the root";
}

// A child keeps the watch of that null when it loses its mesh, its camera and its light: the rule counts children.
TEST_F(RigidModelTests, AChildThatLosesItsComponentsKeepsItsWatch)
{
    ECS::World world(nullptr);
    const CharacterWithNull character = SpawnCharacterWithNull(world, Services, Assets);
    const ECS::EntityHandle item = world.CreateEntity();
    world.AddComponentImmediate(item, Transform{});
    world.AddComponentImmediate(item, Components::Parent{character.Null});
    world.AddComponentImmediate(item, Components::MeshRenderer{});
    world.AddComponentImmediate(item, Components::Camera{});
    world.AddComponentImmediate(item, Components::Light{});
    RigidModelFrame frame(Assets);
    RecordedFrame(world, frame);
    ASSERT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid}) << "premise: the child watches";

    world.RemoveComponentImmediate<Components::MeshRenderer>(item);
    RecordedFrame(world, frame);
    EXPECT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid})
        << "the mesh's removal ended it";
    world.RemoveComponentImmediate<Components::Camera>(item);
    RecordedFrame(world, frame);
    EXPECT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid})
        << "the camera's removal ended it";
    world.RemoveComponentImmediate<Components::Light>(item);
    RecordedFrame(world, frame);
    EXPECT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid})
        << "the light's removal ended it";
}

// A socket that a user adds on that character watches its bone with nothing under it: a script may read it.
TEST_F(RigidModelTests, ABareUserSocketOnASkinnedCharacterWatchesItsBone)
{
    ECS::World world(nullptr);
    const CharacterWithNull character = SpawnCharacterWithNull(world, Services, Assets);
    const ECS::EntityHandle socket = world.CreateEntity();
    world.AddComponentImmediate(socket, Transform{});
    world.AddComponentImmediate(socket, Components::Parent{character.Root});
    BoneSocket user{};
    user.SetBoneName("Lid");
    world.AddComponentImmediate(socket, user);
    RigidModelFrame frame(Assets);
    RecordedFrame(world, frame);

    EXPECT_EQ(WatchedBonesOf(BodyRuntimeOf(world, character)), std::vector<uint32>{kLid});
}

// A camera that the file puts on an animated node joins the node's null on a skinned character. The null then watches
// its bone, and the camera follows the bone.
TEST_F(RigidModelTests, AnFbxCameraOnAnAnimatedNodeFollowsIt)
{
    ECS::World world(nullptr);
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const SharedPtr<ModelAsset> model = MakeFbxCharacter(true);
    ImportedCameraData camera;
    camera.Name = "LidCamera";
    camera.SourceNodeIndex = kLid;
    camera.ParentSourceNodeIndex = 0;
    StoreColumnMajor(LidPlacement(), camera.Transform);
    StoreColumnMajor(LidPlacement(), camera.LocalTransform);
    Vector<ImportedCameraData> cameras;
    cameras.push_back(camera);
    model->SetImportedCamerasForTest(std::move(cameras));
    Assets.RegisterLoadedAsset(model->GetGUID(), model);
    const Engine::Renderer::ModelEntityResult result =
        Engine::Renderer::ModelEntityFactory::CreateFromModel(Services, world, *model, model->GetGUID(), "Character");
    ASSERT_EQ(result.submeshEntities.size(), 1u);
    const ECS::EntityHandle lid = FindByName(world, "Lid");
    ASSERT_NE(world.GetComponent<Components::Camera>(lid), nullptr) << "the camera did not join its node's null";
    Components::AnimatorRef animator = Engine::Renderer::Playback::Snapshot(world, result.submeshEntities[0]);
    Engine::Renderer::Playback::SetAnimation(animator, RegisterLidClip(2.0f));
    animator.Flags |= Components::AnimatorRef::kFlag_Paused;
    Engine::Renderer::Playback::Reanchor(world, result.submeshEntities[0], animator);
    RigidModelFrame frame(Assets);
    RecordedFrame(world, frame);
    RecordedFrame(world, frame);

    const uint32 runtimeId = world.GetComponent<SkeletonRef>(result.submeshEntities[0])->runtimeId;
    ASSERT_NE(runtimeId, 0u);
    EXPECT_EQ(WatchedBonesOf(*SkeletonStore::Instance().GetRuntime(runtimeId)), std::vector<uint32>{kLid})
        << "the null with the camera watches no bone";
    // The body draws the skeleton from its own place, under the Wheel helper; the clip puts the Lid bone at (2, 1, 0).
    const glm::vec4 drawnLid = WorldOf(world, result.submeshEntities[0]).GetGLM() * glm::vec4(2.0f, 1.0f, 0.0f, 1.0f);
    ExpectWorldTranslation(world, lid, drawnLid.x, drawnLid.y, drawnLid.z);
}

namespace
{

// A one-second clip that holds Base at `x` meters along X.
uint32 RegisterBaseClip(float x)
{
    AnimKeyframe key{};
    key.translation[0] = x;
    key.rotation[3] = 1.0f;
    key.scale[0] = key.scale[1] = key.scale[2] = 1.0f;
    AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = AnimPath::Translation;
    channel.keys = {key};
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://BaseSlide"));
    clip->SetChannelsAndDurationForTest({channel}, 1.0f);
    return Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
}

ECS::EntityHandle AddNodeCarrier(ECS::World& world, ECS::EntityHandle parent, std::string_view key)
{
    const ECS::EntityHandle carrier = world.CreateEntity();
    world.AddComponentImmediate(carrier, Transform{});
    world.AddComponentImmediate(carrier, Components::Parent{parent});
    BoneSocket socket{};
    socket.SetBoneName(key);
    socket.InheritBoneScale = true;
    socket.MadeByModelFactory = true;
    world.AddComponentImmediate(carrier, socket);
    return carrier;
}

} // namespace

// The Lid carrier sits under the Base carrier and comes first in the socket table. One frame places both exactly: the
// parent carrier is written before the child composes it.
TEST_F(RigidModelTests, NestedNodeSocketsAreExactInOneFrame)
{
    ECS::World world(nullptr);
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Transform{});
    SkeletonRef rootRef{};
    rootRef.skeletonId = MakeMachineSkeleton();
    rootRef.runtimeId =
        SkeletonStore::Instance().CreateRuntime(rootRef.skeletonId, Engine::Renderer::SkeletonRuntimeKind::Pose);
    world.AddComponentImmediate(root, rootRef);
    Components::AnimatorRef animator{};
    Engine::Renderer::Playback::SetAnimation(animator, RegisterBaseClip(2.0f));
    animator.Flags |= Components::AnimatorRef::kFlag_Paused;
    world.AddComponentImmediate(root, animator);
    const ECS::EntityHandle lid = AddNodeCarrier(world, root, "Lid");
    const ECS::EntityHandle base = AddNodeCarrier(world, root, "Base");
    world.AddComponentImmediate(lid, Components::Parent{base});
    RigidModelFrame frame(Assets);
    frame.Update(world);

    ExpectWorldTranslation(world, base, 2.0f, 0.0f, 0.0f);
    ExpectWorldTranslation(world, lid, 2.0f, 1.0f, 0.0f);
    SkeletonStore::Instance().ReleaseRuntime(rootRef.runtimeId);
}

namespace
{

// A scene file in a folder of its own, deleted with the fixture.
class SavedRigidModelTests : public RigidModelTests
{
  protected:
    void SetUp() override { Scene::EnsureBuiltInSchemasRegistered(); }

    // Saves `world` and loads the file into `loaded`.
    void SaveAndLoad(ECS::World& world, ECS::World& loaded)
    {
        const std::filesystem::path path = Directory.Path() / "machine.scene";
        ASSERT_TRUE(Scene::WriteSceneFile(world, path, Scene::SceneWriteOptions{}));
        ASSERT_TRUE(Scene::ReadSceneInto(loaded, path, Scene::SceneReadOptions{}));
    }

    TestUtils::ScopedTempDir Directory{TestUtils::MakeUniqueTempDirectory("rigid-model")};
};

} // namespace

// A user's scale of a part stays through a save and a load: the carrier, not the part, takes the node's pose.
TEST_F(SavedRigidModelTests, APartScaleEditSurvivesASaveAndLoad)
{
    ECS::World world(nullptr);
    const Machine machine = Spawn(world, true);
    Components::Name lidName = Components::MakeName("EditedLid");
    world.AddComponentImmediate(machine.Lid, lidName);
    world.AddComponentImmediate(machine.Lid, Transform::FromTRS(Mathematics::WorldPosition{}, Mathematics::Quaternion{},
                                                                {3.0f, 3.0f, 3.0f}));

    ECS::World loaded(nullptr);
    SaveAndLoad(world, loaded);
    const ECS::EntityHandle lid = FindByName(loaded, "EditedLid");
    ASSERT_TRUE(lid.IsValid());
    ExpectMatrixNear(LocalOf(loaded, lid), Mathematics::MakeScale({3.0f, 3.0f, 3.0f}));
    ASSERT_NE(loaded.GetComponent<BoneSocket>(ParentOf(loaded, lid)), nullptr) << "the part lost its node carrier";
}

// A saved model with clips loads with a Pose runtime on its root, and each node carrier attaches to its node.
TEST_F(SavedRigidModelTests, ASavedRigidModelLoadsWithAPoseRuntimeAndItsSockets)
{
    ECS::World world(nullptr);
    Spawn(world, true);

    ECS::World loaded(nullptr);
    SaveAndLoad(world, loaded);
    RigidModelFrame frame(Assets);
    frame.Update(loaded);
    frame.Update(loaded);

    const ECS::EntityHandle root = FindByName(loaded, "Machine");
    ASSERT_TRUE(root.IsValid());
    const auto* rootRef = loaded.GetComponent<SkeletonRef>(root);
    ASSERT_NE(rootRef, nullptr);
    ASSERT_NE(rootRef->runtimeId, 0u) << "the loaded model has no runtime";
    EXPECT_EQ(SkeletonStore::Instance().GetRuntimeKind(rootRef->runtimeId), Engine::Renderer::SkeletonRuntimeKind::Pose);
    size_t attached = 0;
    loaded.Query<ECS::Read<Components::BoneSocketStatus>>().Each(
        [&](ECS::EntityHandle, const Components::BoneSocketStatus& status) {
            attached += status.State == Components::BoneSocketState::Attached ? 1u : 0u;
        });
    EXPECT_EQ(attached, 2u);
    loaded.Query<ECS::Read<BoneSocket>>().Each([](ECS::EntityHandle, const BoneSocket& socket) {
        EXPECT_TRUE(socket.MadeByModelFactory) << socket.BoneNameView() << ": the load lost the factory mark";
    });
}
