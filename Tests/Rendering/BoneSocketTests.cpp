#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/ClipPlayerNode.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Transform.h"
#include "Components/TransformHistoryCut.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketOperations.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketSystem.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Systems/BoneSocketResolutions.h"
#include "BoneSocketResolveTestAccess.h"
#include "EngineLogCapture.h"
#include "Mathematics/MatrixOps.h"
#include "Scripting/ScriptsConfig.h"
#include "StagedTestPaths.h"

#include <gtest/gtest.h>

#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace GameEngine;
using Components::BoneSocket;
using Components::BoneSocketState;
using Components::BoneSocketStatus;
using Engine::Renderer::BoneSocketResolutions;
using Engine::Renderer::BoneSocketResolveSystem;
using Engine::Renderer::SkeletonRuntimeState;
using Engine::Renderer::SkeletonStore;

namespace
{

using Engine::Renderer::BoneSocketResolveSystemTestAccess;

constexpr uint32 kHand = 2;
constexpr uint32 kGrip = 3;

void StoreColumnMajor(const Mathematics::Matrix4x4& matrix, float* out)
{
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            out[column * 4 + row] = matrix.GetGLM()[column][row];
}

// Root -> Spine -> Hand_R -> Grip, each one meter up its parent's Y (Grip 0.1 m along X). Grip is not a
// skin joint. The bind pose puts Hand_R at Y = 3, away from its rest Y = 2, so a bind frame differs from a rest frame.
uint32 MakeArmSkeleton()
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(4);
    auto* skeleton = store.Get(skeletonId);
    skeleton->Parent = {-1, 0, 1, 2};
    skeleton->RestTranslation = {0, 0, 0, 0, 1, 0, 0, 1, 0, 0.1f, 0, 0};
    skeleton->RestRotation = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    skeleton->RestScale = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    skeleton->InverseBind.assign(4u * 16u, 0.0f);
    const float bindHeights[] = {0.0f, 1.0f, 3.0f, 3.0f};
    for (uint32 bone = 0; bone < 4; ++bone)
        StoreColumnMajor(Mathematics::MakeTranslation({0.0f, -bindHeights[bone], 0.0f}),
                         &skeleton->InverseBind[bone * 16u]);
    skeleton->SkinJointCount = 3;
    skeleton->JointNodes = {0, 1, kHand};
    skeleton->BoneNames = {"Root", "Spine", "Hand_R", "Grip"};
    skeleton->BuildBoneNameLookup();
    return skeletonId;
}

struct Character
{
    ECS::EntityHandle Entity;
    uint32 SkeletonId = 0;
    uint32 RuntimeId = 0;
};

Character AddCharacter(ECS::World& world, const GUID& modelGuid = GUID{},
                       Engine::Renderer::SkeletonRuntimeKind kind = Engine::Renderer::SkeletonRuntimeKind::Skin)
{
    Character character;
    character.SkeletonId = MakeArmSkeleton();
    character.RuntimeId = SkeletonStore::Instance().CreateRuntime(character.SkeletonId, kind);
    character.Entity = world.CreateEntity();
    world.AddComponentImmediate(character.Entity, Components::MakeName("Knight"));
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = character.SkeletonId;
    skeletonRef.runtimeId = character.RuntimeId;
    skeletonRef.sourceModelGuid.Set(modelGuid);
    world.AddComponentImmediate(character.Entity, skeletonRef);
    return character;
}

ECS::EntityHandle AddSocket(ECS::World& world, ECS::EntityHandle parent, const BoneSocket& socket)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeName("RightHand"));
    world.AddComponentImmediate(entity, Components::Parent{parent});
    world.AddComponentImmediate(entity, socket);
    return entity;
}

// A model whose load request is in flight: the asset manager holds it in the Loading state.
class ModelInFlight final : public ModelAsset
{
  public:
    using ModelAsset::ModelAsset;
    void StartLoad() { SetState(AssetState::Loading); }
};

// An animated entity that draws `modelGuid`, before the model gives any entity its skeleton: a scene shows this while
// the model loads.
ECS::EntityHandle AddUnbuiltCharacter(ECS::World& world, const GUID& modelGuid)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeName("Knight"));
    Components::MeshRenderer mesh{};
    mesh.modelAssetGuid.Set(modelGuid);
    world.AddComponentImmediate(entity, mesh);
    world.AddComponentImmediate(entity, Components::Animator{});
    return entity;
}

BoneSocket SocketOnBone(std::string_view boneName)
{
    BoneSocket socket{};
    socket.SetBoneName(boneName);
    return socket;
}

const SkeletonRuntimeState& RuntimeOf(const Character& character)
{
    return *SkeletonStore::Instance().GetRuntime(character.RuntimeId);
}

std::vector<uint32> WatchedBonesOf(const Character& character)
{
    std::vector<uint32> bones;
    for (const Engine::Renderer::WatchedBone& watched : RuntimeOf(character).WatchedBones)
        bones.push_back(watched.Bone);
    return bones;
}

BoneSocketState StateOf(const ECS::World& world, ECS::EntityHandle socket)
{
    const auto* status = world.GetComponent<BoneSocketStatus>(socket);
    return status ? status->State : BoneSocketState::Pending;
}

// Subscribes only the windows that the resolve pass subscribes itself: no other subscriber enables Parent here.
void RecordWindowsAsTheEngineWorldDoes(ECS::World& world)
{
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
}

// One frame of a world that records windows: the frame boundary swaps them, then the resolve pass runs.
void ResolveFrame(ECS::World& world, BoneSocketResolveSystem& system)
{
    world.SwapLifecycleEvents();
    system.Update(world, 0.0f);
}

// A character, a wrapper under it and a socket under the wrapper. No other entity has the wrapper's archetype.
struct WrappedSocket
{
    Character Body;
    ECS::EntityHandle Wrapper;
    ECS::EntityHandle Socket;
};

WrappedSocket AddWrappedSocket(ECS::World& world)
{
    WrappedSocket wrapped;
    wrapped.Body = AddCharacter(world);
    wrapped.Wrapper = world.CreateEntity();
    world.AddComponentImmediate(wrapped.Wrapper, Components::Parent{wrapped.Body.Entity});
    wrapped.Socket = AddSocket(world, wrapped.Wrapper, SocketOnBone("Hand_R"));
    return wrapped;
}

void ExpectTranslation(const Mathematics::Matrix4x4& frame, float x, float y, float z)
{
    const glm::vec4 translation = frame.GetGLM()[3];
    EXPECT_NEAR(translation.x, x, 1e-5f);
    EXPECT_NEAR(translation.y, y, 1e-5f);
    EXPECT_NEAR(translation.z, z, 1e-5f);
}

// The engine with its asset manager, for the humanoid rig lookup.
class BoneSocketSlotTests : public testing::Test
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
};

} // namespace

// A socket holds its status from creation, so the resolve pass writes the state in place and adds no component.
TEST(BoneSocketResolve, ASocketHoldsItsStatusFromCreation)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    const auto* status = world.GetComponent<BoneSocketStatus>(socket);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(status->State, BoneSocketState::Pending);
    const size_t structure = world.GetStructuralChangeVersion();
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    EXPECT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_EQ(world.GetStructuralChangeVersion(), structure) << "the resolve pass changed the world's structure";
}

// A socket named by bone name follows that bone, and a new watch holds the bind frame of the joint.
TEST(BoneSocketResolve, ASocketByNameWatchesItsBoneAtTheBindFrame)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    EXPECT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_EQ(SkeletonStore::Instance().Get(character.SkeletonId)->BoneKeys.at(kHand), "Hand_R")
        << "a unique name is its own key, so a socket saved with the name still resolves";
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});
    ASSERT_EQ(RuntimeOf(character).WatchedBoneInMesh.size(), 1u);
    ExpectTranslation(RuntimeOf(character).WatchedBoneInMesh[0], 0.0f, 3.0f, 0.0f);
    EXPECT_EQ(RuntimeOf(character).WatchedSkeletonId, character.SkeletonId);
    EXPECT_EQ(RuntimeOf(character).WatchedFrame, 0u);
}

// A bone that is not a skin joint takes its nearest joint's bind frame times the rest locals below it.
TEST(BoneSocketResolve, ASocketOnABoneThatIsNotAJointWatchesItBelowItsJointsBindFrame)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Grip"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    EXPECT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kGrip});
    ExpectTranslation(RuntimeOf(character).WatchedBoneInMesh[0], 0.1f, 3.0f, 0.0f);
}

// A posed runtime shown in its bind pose draws the identity palette at once, and its sockets' bones hold their bind frames.
TEST(BoneSocketResolve, ARuntimeShownInItsBindPoseDrawsTheIdentityPaletteAndTheBindFrames)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    AddSocket(world, character.Entity, SocketOnBone("Grip"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    ASSERT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kHand, kGrip}));

    // A producer posed the runtime: a palette that is not the identity, moved frames and a published slot.
    SkeletonRuntimeState& posed = *SkeletonStore::Instance().GetRuntime(character.RuntimeId);
    std::vector<float>& posedMatrices = posed.CompactSkinMatrices.Write();
    std::fill(posedMatrices.begin(), posedMatrices.end(), 2.0f);
    for (Mathematics::Matrix4x4& frame : posed.WatchedBoneInMesh)
        frame = Mathematics::MakeTranslation({5.0f, 5.0f, 5.0f});
    posed.WatchedFrame = 7;
    posed.SetAtlasPaletteOffset(96);
    posed.AtlasPaletteWrittenThisFrame = false;

    SkeletonStore::Instance().ShowBindPose(character.RuntimeId);

    const SkeletonRuntimeState& bind = RuntimeOf(character);
    ASSERT_EQ(bind.CompactSkinMatrices.size(), 3u * 16u);
    for (size_t i = 0; i < bind.CompactSkinMatrices.size(); ++i)
        EXPECT_EQ(bind.CompactSkinMatrices[i], (i % 16u) % 5u == 0u ? 1.0f : 0.0f) << "palette float " << i;
    EXPECT_EQ(bind.AtlasPaletteOffsetBones, 0u) << "the identity block is not published";
    EXPECT_TRUE(bind.AtlasPaletteWrittenThisFrame) << "the identity block is not published this frame";
    EXPECT_EQ(bind.WatchedFrame, 0u);
    ASSERT_EQ(bind.WatchedBoneInMesh.size(), 2u);
    ExpectTranslation(bind.WatchedBoneInMesh[0], 0.0f, 3.0f, 0.0f);
    ExpectTranslation(bind.WatchedBoneInMesh[1], 0.1f, 3.0f, 0.0f);
}

// A skeleton write that removes the watched bone leaves no index of the old skeleton on the runtime, so a preview that
// stops before the next resolve pass reads no bone past the new skeleton.
TEST(BoneSocketResolve, ASkeletonWriteThatRemovesAWatchedBoneLeavesNoWatchOnTheRuntime)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    AddSocket(world, character.Entity, SocketOnBone("Grip"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kGrip});

    auto& store = SkeletonStore::Instance();
    store.EnsureSizes(character.SkeletonId, 2);
    store.SkeletonWritten(character.SkeletonId);
    EXPECT_TRUE(RuntimeOf(character).WatchedBones.empty()) << "the runtime keeps a bone index of the old skeleton";
    EXPECT_EQ(RuntimeOf(character).WatchedSkeletonId, 0u);

    store.ShowBindPose(character.RuntimeId);
    EXPECT_TRUE(RuntimeOf(character).WatchedBoneInMesh.empty()) << "the bind pose read a frame of a removed bone";
}

// A typed name longer than the socket holds is cut between two characters, never inside one.
TEST(BoneSocketResolve, ALongTypedBoneNameIsCutBetweenCharacters)
{
    BoneSocket socket{};
    socket.SetBoneName(std::string(BoneSocket::kBoneNameCapacity - 2, 'a') + "\xC3\xA9");
    EXPECT_EQ(socket.BoneNameView(), std::string(BoneSocket::kBoneNameCapacity - 2, 'a'));
}

// Of two bones with one name, the key of the second selects the second.
TEST(BoneSocketResolve, ASocketSelectsTheSecondOfTwoSameNamedNodes)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    auto* skeleton = SkeletonStore::Instance().Get(character.SkeletonId);
    skeleton->BoneNames = {"Root", "Spine", "Hand", "Hand"};
    skeleton->BuildBoneNameLookup();
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Hand#2"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    EXPECT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_EQ(WatchedBonesOf(character), std::vector<uint32>{kGrip});
}

namespace
{

// The skeleton of a skinned FBX model, as ModelAssetLoadFbx builds it: every node is a bone, the inverse bind is the
// identity except on the nodes that a skin cluster names, SkinBoundBones marks those nodes, and the loader writes no
// joint table. The scene root sits at the origin, Hips (the one cluster) at rest at Y = 1 and bound at
// Y = `hipsBindHeight`, and the helper Hand_Socket under Hips at (0.2, 0.5, 0).
uint32 MakeFbxShapedSkeleton(float hipsBindHeight = 1.0f)
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(3);
    auto* skeleton = store.Get(skeletonId);
    skeleton->Parent = {-1, 0, 1};
    const Mathematics::Vector3 restLocal[] = {{0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.2f, 0.5f, 0.0f}};
    skeleton->RestTranslation = {0, 0, 0, 0, 1, 0, 0.2f, 0.5f, 0};
    skeleton->RestLocalMatrix.assign(3u * 16u, 0.0f);
    skeleton->InverseBind.assign(3u * 16u, 0.0f);
    for (uint32 bone = 0; bone < 3; ++bone)
    {
        StoreColumnMajor(Mathematics::MakeTranslation(restLocal[bone]), &skeleton->RestLocalMatrix[bone * 16u]);
        StoreColumnMajor(Mathematics::Matrix4x4::Identity(), &skeleton->InverseBind[bone * 16u]);
    }
    skeleton->RestRotation = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    skeleton->RestScale = {1, 1, 1, 1, 1, 1, 1, 1, 1};
    StoreColumnMajor(Mathematics::MakeTranslation({0.0f, -hipsBindHeight, 0.0f}), &skeleton->InverseBind[1u * 16u]);
    skeleton->SkinBoundBones = {0u, 1u, 0u};
    skeleton->SkinJointCount = 0;
    skeleton->JointNodes.clear();
    skeleton->BoneNames = {"", "Hips", "Hand_Socket"};
    skeleton->BuildBoneNameLookup();
    skeleton->ComputeTopologicalSort();
    return skeletonId;
}

} // namespace

// On a skinned FBX model (no joint table), a helper node that no skin cluster names sits at its rest frame before the
// first copy, not at the model origin that its identity inverse bind gives.
TEST(BoneSocketResolve, AHelperNodeOfAModelWithNoJointTableWatchesItsRestFrame)
{
    ECS::World world;
    Character character;
    character.SkeletonId = MakeFbxShapedSkeleton();
    character.RuntimeId = SkeletonStore::Instance().CreateRuntime(character.SkeletonId);
    character.Entity = world.CreateEntity();
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = character.SkeletonId;
    skeletonRef.runtimeId = character.RuntimeId;
    world.AddComponentImmediate(character.Entity, skeletonRef);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Hand_Socket"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{2u});
    ASSERT_EQ(RuntimeOf(character).WatchedFrame, 0u) << "premise: no producer copied a pose";
    ExpectTranslation(RuntimeOf(character).WatchedBoneInMesh[0], 0.2f, 1.5f, 0.0f);
}

// On a skinned FBX model whose bind pose is not its rest pose, a socket on a bone that a cluster binds watches the
// frame that the skin draws, inverse(InverseBind), and a helper under that bone takes that frame times its rest local.
TEST(BoneSocketResolve, AnFbxSkinSocketKeepsTheInverseBindFrame)
{
    ECS::World world;
    Character character;
    character.SkeletonId = MakeFbxShapedSkeleton(1.5f);
    character.RuntimeId = SkeletonStore::Instance().CreateRuntime(character.SkeletonId);
    character.Entity = world.CreateEntity();
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = character.SkeletonId;
    skeletonRef.runtimeId = character.RuntimeId;
    world.AddComponentImmediate(character.Entity, skeletonRef);
    AddSocket(world, character.Entity, SocketOnBone("Hips"));
    AddSocket(world, character.Entity, SocketOnBone("Hand_Socket"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    ASSERT_EQ(WatchedBonesOf(character), (std::vector<uint32>{1u, 2u}));
    ASSERT_EQ(RuntimeOf(character).WatchedFrame, 0u) << "premise: no producer copied a pose";
    ExpectTranslation(RuntimeOf(character).WatchedBoneInMesh[0], 0.0f, 1.5f, 0.0f);
    ExpectTranslation(RuntimeOf(character).WatchedBoneInMesh[1], 0.2f, 2.0f, 0.0f);
}

// Under the container root of a model with several submeshes (an Animator, no SkeletonRef), the socket finds
// the submesh's runtime.
TEST(BoneSocketResolve, ASocketUnderAContainerRootWatchesTheSubmeshRuntime)
{
    ECS::World world;
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Components::Animator{});
    const Character submesh = AddCharacter(world);
    world.AddComponentImmediate(submesh.Entity, Components::Parent{root});
    const ECS::EntityHandle socket = AddSocket(world, root, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    EXPECT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_EQ(WatchedBonesOf(submesh), std::vector<uint32>{kHand});
}

// A humanoid slot on a model whose rig is not published yet is Pending; the retry attaches it when the rig arrives.
TEST_F(BoneSocketSlotTests, ASlotOnARigThatLoadsLateIsPendingAndThenAttached)
{
    const GUID modelGuid = GUID::Generate();
    ECS::World world;
    const Character character = AddCharacter(world, modelGuid);
    BoneSocket slotSocket{};
    slotSocket.HumanBone = Animation::HumanBone::RightHand;
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, slotSocket);
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    EXPECT_EQ(StateOf(world, socket), BoneSocketState::Pending);
    EXPECT_TRUE(WatchedBonesOf(character).empty());

    const GUID rigGuid = ModelAsset::DeriveHumanoidRigGuid(modelGuid);
    auto rig = MakeShared<Animation::HumanoidRig>(rigGuid, std::filesystem::path("Synthetic://Rig"));
    Animation::HumanoidBoneMapping mapping{};
    mapping.Canonical = Animation::HumanBone::RightHand;
    mapping.SourceBoneName = "Hand_R";
    rig->BoneMapMutable().push_back(mapping);
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(rigGuid, rig);
    system.Update(world, 0.0f);

    EXPECT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});
}

// A destroyed socket releases its watch in the same frame.
TEST(BoneSocketResolve, ADestroyedSocketReleasesItsWatchInTheSameFrame)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});

    world.DestroyEntityImmediate(socket);
    system.Update(world, 0.0f);
    EXPECT_TRUE(WatchedBonesOf(character).empty());
    EXPECT_TRUE(RuntimeOf(character).WatchedBoneInMesh.empty());
    EXPECT_EQ(RuntimeOf(character).WatchedSkeletonId, 0u);
}

// A disabled socket releases its watch, and the watch returns when it is enabled again.
TEST(BoneSocketResolve, ADisabledSocketReleasesItsWatch)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});

    world.SetEntityEnabledImmediate(socket, false);
    system.Update(world, 0.0f);
    EXPECT_TRUE(WatchedBonesOf(character).empty());

    world.SetEntityEnabledImmediate(socket, true);
    system.Update(world, 0.0f);
    EXPECT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});
}

// With nothing changed, an update resolves no socket: the pass writes BoneSocketStatus, never BoneSocket.
TEST(BoneSocketResolve, AnUpdateWithNoChangeResolvesNothing)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    const uint64 settled = BoneSocketResolveSystemTestAccess::ResolveCount(system);
    system.Update(world, 0.0f);
    system.Update(world, 0.0f);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled);

    world.GetComponentForWrite<BoneSocket>(socket)->SetBoneName("Grip");
    system.Update(world, 0.0f);
    EXPECT_GT(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled) << "a socket edit resolves again";
    EXPECT_EQ(WatchedBonesOf(character), std::vector<uint32>{kGrip});
}

// A reparent of an entity with no socket at or below it, and no character, resolves no socket, though a thousand
// sockets are Attached.
TEST(BoneSocketResolve, AReparentElsewhereResolvesNoSocket)
{
    constexpr int kSocketCount = 1000;
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = MakeArmSkeleton();
    std::vector<ECS::EntityHandle> sockets;
    for (int i = 0; i < kSocketCount; ++i)
    {
        Components::SkeletonRef skeletonRef{};
        skeletonRef.skeletonId = skeletonId;
        skeletonRef.runtimeId = store.CreateRuntime(skeletonId);
        const ECS::EntityHandle character = world.CreateEntity();
        world.AddComponentImmediate(character, skeletonRef);
        sockets.push_back(AddSocket(world, character, SocketOnBone("Hand_R")));
    }
    const ECS::EntityHandle left = world.CreateEntity();
    const ECS::EntityHandle right = world.CreateEntity();
    const ECS::EntityHandle moved = world.CreateEntity();
    world.AddComponentImmediate(moved, Components::Parent{left});
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, sockets.front()), BoneSocketState::Attached);
    ASSERT_EQ(StateOf(world, sockets.back()), BoneSocketState::Attached);
    const uint64 settled = BoneSocketResolveSystemTestAccess::ResolveCount(system);

    world.GetComponentForWrite<Components::Parent>(moved)->Entity = right;
    ResolveFrame(world, system);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled);
}

// A Parent write that resolves a socket again to the same result raises no version of the table, so no reader
// rebuilds what it keeps per socket.
TEST(BoneSocketResolve, AnEqualResolveRaisesNoVersion)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const Character character = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    auto table = std::make_shared<BoneSocketResolutions>();
    BoneSocketResolveSystem system(table);
    ResolveFrame(world, system);
    const uint64 version = table->Version;
    const uint64 settled = BoneSocketResolveSystemTestAccess::ResolveCount(system);

    world.GetComponentForWrite<Components::Parent>(socket)->Entity = character.Entity;
    ResolveFrame(world, system);
    ASSERT_GT(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled) << "premise: the write resolves again";
    EXPECT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_EQ(table->Version, version);
}

// A model that reloads in place writes its new skeleton into the same skeleton id and keeps the runtime and the
// SkeletonRef. An Attached socket then takes the new bind frame of its bone, and the bone that its key names now.
TEST(BoneSocketResolve, AModelReloadedInPlaceGivesTheSocketTheNewBindFrameAndTheBoneOfItsKey)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const Character character = AddCharacter(world);
    AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});
    ExpectTranslation(RuntimeOf(character).WatchedBoneInMesh[0], 0.0f, 3.0f, 0.0f);

    auto& store = SkeletonStore::Instance();
    auto* skeleton = store.Get(character.SkeletonId);
    StoreColumnMajor(Mathematics::MakeTranslation({0.0f, -4.0f, 0.0f}), &skeleton->InverseBind[kHand * 16u]);
    store.SkeletonWritten(character.SkeletonId);
    ResolveFrame(world, system);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});
    ExpectTranslation(RuntimeOf(character).WatchedBoneInMesh[0], 0.0f, 4.0f, 0.0f);

    skeleton->BoneNames = {"Root", "Spine", "Grip", "Hand_R"};
    skeleton->BuildBoneNameLookup();
    store.SkeletonWritten(character.SkeletonId);
    ResolveFrame(world, system);
    EXPECT_EQ(WatchedBonesOf(character), std::vector<uint32>{kGrip});
}

// A write that changes the bone count of a skeleton sets a new write stamp, as a load does, so an Attached socket is
// resolved again: a socket whose bone is past the new bone count finds no bone and releases its watch.
TEST(BoneSocketResolve, ASkeletonThatLosesTheSocketsBoneLeavesTheSocketWithNoBone)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const Character character = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Grip"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kGrip});

    SkeletonStore::Instance().EnsureSizes(character.SkeletonId, kGrip);
    ResolveFrame(world, system);
    EXPECT_EQ(StateOf(world, socket), BoneSocketState::NoBone);
    EXPECT_TRUE(WatchedBonesOf(character).empty());
}

// A runtime recreated in the slot of the old one gets the watch back, though no SkeletonRef changes.
TEST(BoneSocketResolve, TheWatchReturnsWhenTheRuntimeIsRecreated)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    system.Update(world, 0.0f);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});

    auto& store = SkeletonStore::Instance();
    ASSERT_TRUE(store.ReleaseRuntime(character.RuntimeId));
    store.ReclaimRetiredRuntimes();
    ASSERT_EQ(store.CreateRuntime(character.SkeletonId), character.RuntimeId) << "the slot is reused";
    system.Update(world, 0.0f);
    EXPECT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});
}

// A runtime slot that is issued again starts with no watch.
TEST(BoneSocketResolve, AReusedRuntimeSlotStartsWithNoWatch)
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = MakeArmSkeleton();
    const uint32 runtimeId = store.CreateRuntime(skeletonId);
    SkeletonRuntimeState* runtime = store.GetRuntime(runtimeId);
    runtime->WatchedBones = {Engine::Renderer::WatchedBone{kHand}};
    runtime->WatchedBoneInMesh = {Mathematics::Matrix4x4::Identity()};
    runtime->WatchedFrame = 7;
    runtime->WatchedSkeletonId = skeletonId;

    ASSERT_TRUE(store.ReleaseRuntime(runtimeId));
    store.ReclaimRetiredRuntimes();
    ASSERT_EQ(store.CreateRuntime(skeletonId), runtimeId);
    runtime = store.GetRuntime(runtimeId);
    EXPECT_TRUE(runtime->WatchedBones.empty());
    EXPECT_TRUE(runtime->WatchedBoneInMesh.empty());
    EXPECT_EQ(runtime->WatchedFrame, 0u);
    EXPECT_EQ(runtime->WatchedSkeletonId, 0u);
}

// A socket with no character and a socket with an unknown bone each say once what to fix.
TEST(BoneSocketResolve, ASocketThatCannotAttachSaysOnceWhatToFix)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle orphan = world.CreateEntity();
    world.AddComponentImmediate(orphan, Components::MakeName("Back"));
    world.AddComponentImmediate(orphan, SocketOnBone("Hand_R"));
    const ECS::EntityHandle misnamed = AddSocket(world, character.Entity, SocketOnBone("Hand_r"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, 0.0f);
    Logger::Log::Flush();

    EXPECT_EQ(StateOf(world, orphan), BoneSocketState::NoCharacter);
    EXPECT_EQ(StateOf(world, misnamed), BoneSocketState::NoBone);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Bone socket 'Back' finds no animated character"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Drag 'Back' onto the character in the Hierarchy."), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Bone socket 'RightHand': 'Knight' has no bone 'Hand_r'. Pick a bone in "
                                                   "the Bone field of the socket's inspector. The closest key is 'Hand_R'."),
              1u);
}

// The text of each state names the socket, the character, the bone and, for a state that needs a fix, the fix.
TEST(BoneSocketResolve, TheTextOfEachStateNamesWhatTheSocketFollowsOrHowToFixIt)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle attached = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    const ECS::EntityHandle misnamed = AddSocket(world, character.Entity, SocketOnBone("Hand_r"));
    const ECS::EntityHandle orphan = world.CreateEntity();
    world.AddComponentImmediate(orphan, Components::MakeName("Back"));
    world.AddComponentImmediate(orphan, SocketOnBone("Hand_R"));

    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, attached, BoneSocketState::Attached).Text,
              "Bone socket 'RightHand' follows the bone 'Hand_R' of 'Knight'.");
    const BoneSocketResolveSystem::StateText noBone =
        BoneSocketResolveSystem::DescribeState(world, misnamed, BoneSocketState::NoBone);
    EXPECT_EQ(noBone.Text, "Bone socket 'RightHand': 'Knight' has no bone 'Hand_r'. Pick a bone in the Bone field of "
                           "the socket's inspector. The closest key is 'Hand_R'.");
    // The notice in the socket's inspector drops the socket's name and the place of the field, and says "bone".
    EXPECT_EQ(noBone.Notice,
              "'Knight' has no bone 'Hand_r'. Pick a bone in the Bone field. The closest bone is 'Hand_R'.");
    EXPECT_EQ(noBone.ClosestBoneKey, "Hand_R");
    // A NoBone state from before an edit that now names a bone has no text: the socket waits for its resolve.
    const ECS::EntityHandle fixed = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    const BoneSocketResolveSystem::StateText stale =
        BoneSocketResolveSystem::DescribeState(world, fixed, BoneSocketState::NoBone);
    EXPECT_TRUE(stale.Text.empty()) << stale.Text;
    EXPECT_TRUE(stale.Notice.empty()) << stale.Notice;

    // With two bones of one name, the closest key of a socket on a third key is the second bone's key, not the name.
    const Character twins = AddCharacter(world);
    auto* twinSkeleton = SkeletonStore::Instance().Get(twins.SkeletonId);
    twinSkeleton->BoneNames = {"Root", "Spine", "Hand", "Hand"};
    twinSkeleton->BuildBoneNameLookup();
    const ECS::EntityHandle onThird = AddSocket(world, twins.Entity, SocketOnBone("Hand#3"));
    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, onThird, BoneSocketState::NoBone).ClosestBoneKey, "Hand#2");
    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, orphan, BoneSocketState::NoCharacter).Text,
              "Bone socket 'Back' finds no animated character: no parent of 'Back' has a skeleton. Drag 'Back' "
              "onto the character in the Hierarchy.");
    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, orphan, BoneSocketState::NoCharacter).Notice,
              "No parent of this entity has a skeleton. Drag this entity onto the character in the Hierarchy.");
    const BoneSocketResolveSystem::StateText loading =
        BoneSocketResolveSystem::DescribeState(world, attached, BoneSocketState::NoPose);
    EXPECT_EQ(loading.Text, "Bone socket 'RightHand': the model of its character is still loading.");
    EXPECT_EQ(loading.Notice, "The model of its character is still loading.");
    EXPECT_TRUE(loading.IsWaiting);
    EXPECT_TRUE(BoneSocketResolveSystem::DescribeState(world, attached, BoneSocketState::Pending).Text.empty());
    EXPECT_EQ(BoneSocketResolveSystem::FindCharacter(world, attached).Skinned, character.Entity);
    EXPECT_FALSE(BoneSocketResolveSystem::FindCharacter(world, orphan).Skinned.IsValid());
}

namespace
{

// The NoBone text of a socket on `boneKey` under a character whose bones have the names `boneNames`.
BoneSocketResolveSystem::StateText NoBoneTextOn(std::string_view boneKey, std::vector<std::string> boneNames)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    auto* skeleton = SkeletonStore::Instance().Get(character.SkeletonId);
    skeleton->BoneNames = std::move(boneNames);
    skeleton->BuildBoneNameLookup();
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone(boneKey));
    return BoneSocketResolveSystem::DescribeState(world, socket, BoneSocketState::NoBone);
}

} // namespace

// The one-click fix of an unknown key: a key that differs only by letter case, else the nearest key, never the bone of
// the other side, and no key on a tie.
TEST(BoneSocketResolve, TheClosestKeyKeepsTheSideOfTheKeyAndATieOffersNoKey)
{
    const std::vector<std::string> bothHands = {"Root", "Spine", "hand_l", "hand_r"};
    const BoneSocketResolveSystem::StateText caseOnly = NoBoneTextOn("hand_R", bothHands);
    EXPECT_EQ(caseOnly.ClosestBoneKey, "hand_r") << "the left hand is as near by edit distance";
    EXPECT_EQ(caseOnly.Text, "Bone socket 'RightHand': 'Knight' has no bone 'hand_R'. Pick a bone in the Bone field of "
                             "the socket's inspector. The closest key is 'hand_r'.");

    EXPECT_EQ(NoBoneTextOn("Spin", bothHands).ClosestBoneKey, "Spine") << "a typo with one nearest key";

    const BoneSocketResolveSystem::StateText tie = NoBoneTextOn("hand", bothHands);
    EXPECT_TRUE(tie.ClosestBoneKey.empty()) << "a tie picks no key";
    EXPECT_EQ(tie.Text, "Bone socket 'RightHand': 'Knight' has no bone 'hand'. Pick a bone in the Bone field of the "
                        "socket's inspector. The closest keys are 'hand_l' and 'hand_r'.");
    EXPECT_EQ(tie.Notice, "'Knight' has no bone 'hand'. Pick a bone in the Bone field. The closest bones are 'hand_l' "
                          "and 'hand_r'.");

    EXPECT_EQ(NoBoneTextOn("handR", {"Root", "Spine", "handL", "hand_R"}).ClosestBoneKey, "hand_R")
        << "the left hand is first in bone order and as near";

    // A derived key states its side by its name part, before "#2": the left hand's "hand_l#2" is one edit away.
    EXPECT_EQ(NoBoneTextOn("hand_r#2", {"Root", "hand_l", "hand_l", "hand_r"}).ClosestBoneKey, "hand_r")
        << "the second right-hand form got a left-hand key";

    const BoneSocketResolveSystem::StateText oneHand = NoBoneTextOn("hand_R", {"Root", "Spine", "hand_l", "Grip"});
    EXPECT_TRUE(oneHand.ClosestBoneKey.empty()) << "the only hand is the other side";
    EXPECT_EQ(oneHand.Text, "Bone socket 'RightHand': 'Knight' has no bone 'hand_R'. Pick a bone in the Bone field of "
                            "the socket's inspector.");
}

// The slots that a character's rig maps come with their bones, in slot order; a slot with no bone is left out.
TEST_F(BoneSocketSlotTests, TheMappedSlotsOfACharacterNameTheirBonesInSlotOrder)
{
    const GUID modelGuid = GUID::Generate();
    ECS::World world;
    const Character character = AddCharacter(world, modelGuid);
    const GUID rigGuid = ModelAsset::DeriveHumanoidRigGuid(modelGuid);
    auto rig = MakeShared<Animation::HumanoidRig>(rigGuid, std::filesystem::path("Synthetic://Rig"));
    const std::pair<Animation::HumanBone, const char*> mappings[] = {{Animation::HumanBone::RightHand, "Hand_R"},
                                                                     {Animation::HumanBone::Spine, "Spine"},
                                                                     {Animation::HumanBone::LeftHand, "Hand_L"}};
    for (const auto& [slot, boneName] : mappings)
    {
        Animation::HumanoidBoneMapping mapping{};
        mapping.Canonical = slot;
        mapping.SourceBoneName = boneName;
        rig->BoneMapMutable().push_back(mapping);
    }
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(rigGuid, rig);

    const std::vector<BoneSocketResolveSystem::SlotBone> slots =
        BoneSocketResolveSystem::MappedSlots(world, character.Entity);
    ASSERT_EQ(slots.size(), 2u) << "the slot whose bone the skeleton lacks is listed";
    EXPECT_EQ(slots[0].Slot, Animation::HumanBone::Spine);
    EXPECT_EQ(slots[0].Bone, 1u);
    EXPECT_EQ(slots[1].Slot, Animation::HumanBone::RightHand);
    EXPECT_EQ(slots[1].Bone, kHand);

    // A slot reads in the words that the Bone field shows, in the notice and in the log.
    BoneSocket onSlot{};
    onSlot.HumanBone = Animation::HumanBone::RightHand;
    const ECS::EntityHandle attached = AddSocket(world, character.Entity, onSlot);
    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, attached, BoneSocketState::Attached).Text,
              "Bone socket 'RightHand' follows the bone 'Hand_R' of 'Knight', the bone of its humanoid slot "
              "Right Hand.");
    BoneSocket onUnmappedSlot{};
    onUnmappedSlot.HumanBone = Animation::HumanBone::LeftFoot;
    const ECS::EntityHandle unmapped = AddSocket(world, character.Entity, onUnmappedSlot);
    // A rig that does not map the slot does not read as no rig.
    const BoneSocketResolveSystem::StateText unmappedText =
        BoneSocketResolveSystem::DescribeState(world, unmapped, BoneSocketState::NoBone);
    EXPECT_EQ(unmappedText.Notice, "'Knight' has a humanoid rig that does not map Left Foot. Pick a bone in the Bone "
                                   "field.");
    EXPECT_EQ(unmappedText.Text, "Bone socket 'RightHand': 'Knight' has a humanoid rig that does not map Left Foot. "
                                 "Pick a bone in the Bone field of the socket's inspector.");
    const Character noRig = AddCharacter(world);
    const ECS::EntityHandle onNoRig = AddSocket(world, noRig.Entity, onUnmappedSlot);
    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, onNoRig, BoneSocketState::NoBone).Notice,
              "'Knight' has no humanoid rig to map Left Foot. Pick a bone in the Bone field.");

    // A socket that names a bone and a slot, and finds neither, names both.
    BoneSocket onBoneAndSlot = SocketOnBone("Foot_L");
    onBoneAndSlot.HumanBone = Animation::HumanBone::LeftFoot;
    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, AddSocket(world, character.Entity, onBoneAndSlot),
                                                     BoneSocketState::NoBone)
                  .Notice,
              "'Knight' has no bone 'Foot_L', and its humanoid rig does not map Left Foot. Pick a bone in the Bone "
              "field.");
    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, AddSocket(world, noRig.Entity, onBoneAndSlot),
                                                     BoneSocketState::NoBone)
                  .Notice,
              "'Knight' has no bone 'Foot_L' and no humanoid rig to map Left Foot. Pick a bone in the Bone field.");
}

// A slot socket on a model that failed to load gets no pose, and says once which model to fix.
TEST_F(BoneSocketSlotTests, ASlotOnAModelThatFailedToLoadSaysWhichModelToFix)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const GUID modelGuid = GUID::Generate();
    auto model = MakeShared<ModelAsset>(modelGuid, std::filesystem::path("missing-knight.glb"));
    ASSERT_FALSE(model->Load());
    ASSERT_TRUE(model->HasFailed()) << "premise: the model failed to load";
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
    ECS::World world;
    const Character character = AddCharacter(world, modelGuid);
    BoneSocket slotSocket{};
    slotSocket.HumanBone = Animation::HumanBone::RightHand;
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, slotSocket);
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, 0.0f);
    Logger::Log::Flush();

    EXPECT_EQ(StateOf(world, socket), BoneSocketState::NoPose);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Bone socket 'RightHand': the model 'missing-knight.glb' of "
                                                   "'Knight' failed to load."),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Fix the model so that it loads, or pick a bone of the skeleton in the "
                                                   "Bone field."),
              1u)
        << "the fix names a field that the inspector does not show";
}

// A socket of a model that failed to load gets no pose and is not resolved again each frame: a character whose
// model has no skeleton waits for a change of its SkeletonRef, and one whose skeleton exists waits for a load that
// writes that skeleton.
TEST_F(BoneSocketSlotTests, AFailedModelsSocketIsNotResolvedEachFrame)
{
    const GUID modelGuid = GUID::Generate();
    auto model = MakeShared<ModelAsset>(modelGuid, std::filesystem::path("missing-knight.glb"));
    ASSERT_FALSE(model->Load());
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
    ECS::World world;
    const Character character = AddCharacter(world, modelGuid);
    BoneSocket slotSocket{};
    slotSocket.HumanBone = Animation::HumanBone::RightHand;
    const ECS::EntityHandle onSkeleton = AddSocket(world, character.Entity, slotSocket);
    const ECS::EntityHandle unloaded = world.CreateEntity();
    Components::SkeletonRef noSkeleton{};
    noSkeleton.sourceModelGuid.Set(modelGuid);
    world.AddComponentImmediate(unloaded, noSkeleton);
    const ECS::EntityHandle onNothing = AddSocket(world, unloaded, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    ASSERT_EQ(StateOf(world, onSkeleton), BoneSocketState::NoPose);
    ASSERT_EQ(StateOf(world, onNothing), BoneSocketState::NoPose);

    const uint64 settled = BoneSocketResolveSystemTestAccess::ResolveCount(system);
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, 0.0f);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled);

    SkeletonStore::Instance().SkeletonWritten(character.SkeletonId);
    system.Update(world, 0.0f);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled + 1u)
        << "a load that writes the skeleton resolves its socket again, and only that socket";
}

// A socket on a character whose model still loads waits for the model and is resolved each frame; a model that loads
// with no skeleton then gives the socket no character, and the socket leaves the frame's checks.
TEST_F(BoneSocketSlotTests, ASocketOnAModelThatStillLoadsWaitsForIt)
{
    const GUID modelGuid = GUID::Generate();
    auto model = MakeShared<ModelInFlight>(modelGuid, std::filesystem::path("knight.glb"));
    model->StartLoad();
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
    ECS::World world;
    const ECS::EntityHandle socket = AddSocket(world, AddUnbuiltCharacter(world, modelGuid), SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    ASSERT_EQ(StateOf(world, socket), BoneSocketState::NoPose) << "a model that still loads reads as no character";
    const BoneSocketResolveSystem::StateText loading =
        BoneSocketResolveSystem::DescribeState(world, socket, BoneSocketState::NoPose);
    EXPECT_EQ(loading.Text, "Bone socket 'RightHand': the model of its character is still loading.");
    EXPECT_TRUE(loading.IsWaiting);
    const uint64 waiting = BoneSocketResolveSystemTestAccess::ResolveCount(system);
    system.Update(world, 0.0f);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), waiting + 1u) << "a wait is not checked each frame";

    model->SetMeshesForTest({});
    system.Update(world, 0.0f);
    EXPECT_EQ(StateOf(world, socket), BoneSocketState::NoCharacter) << "the socket does not see the end of the load";
    const uint64 settled = BoneSocketResolveSystemTestAccess::ResolveCount(system);
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, 0.0f);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled) << "the wait did not end";
}

// A socket on a character whose model failed to load, whose asset is not a model, or whose model is not in the project
// names the fix, and is not resolved each frame: none of these ends by itself.
TEST_F(BoneSocketSlotTests, ASocketOnAModelThatCannotLoadNamesTheFix)
{
    const GUID failedGuid = GUID::Generate();
    auto failedModel = MakeShared<ModelAsset>(failedGuid, std::filesystem::path("missing-knight.glb"));
    ASSERT_FALSE(failedModel->Load());
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(failedGuid, failedModel);
    const GUID clipGuid = GUID::Generate();
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(
        clipGuid, MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic://Swing.anim")));
    ECS::World world;
    const ECS::EntityHandle onFailed = AddSocket(world, AddUnbuiltCharacter(world, failedGuid), SocketOnBone("Hand_R"));
    const ECS::EntityHandle onMissing =
        AddSocket(world, AddUnbuiltCharacter(world, GUID::Generate()), SocketOnBone("Hand_R"));
    const ECS::EntityHandle onClip = AddSocket(world, AddUnbuiltCharacter(world, clipGuid), SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    ASSERT_EQ(StateOf(world, onFailed), BoneSocketState::NoPose);
    const BoneSocketResolveSystem::StateText failed =
        BoneSocketResolveSystem::DescribeState(world, onFailed, BoneSocketState::NoPose);
    EXPECT_EQ(failed.Text, "Bone socket 'RightHand': the model 'missing-knight.glb' of 'Knight' failed to load. Fix "
                           "the model so that it loads.");
    // The notice names the file and sends the user to the Console, which holds the reason.
    EXPECT_EQ(failed.Notice, "The model 'missing-knight.glb' of 'Knight' failed to load. The Console has the reason.");
    EXPECT_FALSE(failed.IsWaiting);
    EXPECT_EQ(failed.Problem, BoneSocketResolveSystem::ModelProblem::FailedToLoad);
    ASSERT_EQ(StateOf(world, onMissing), BoneSocketState::NoPose);
    const BoneSocketResolveSystem::StateText missing =
        BoneSocketResolveSystem::DescribeState(world, onMissing, BoneSocketState::NoPose);
    EXPECT_EQ(missing.Text, "Bone socket 'RightHand': the model of 'Knight' is not in the project. Pick a model for "
                            "'Knight' that is in the project.");
    EXPECT_EQ(missing.Problem, BoneSocketResolveSystem::ModelProblem::NotInProject);
    EXPECT_EQ(StateOf(world, onClip), BoneSocketState::NoPose);
    EXPECT_FALSE(BoneSocketResolveSystem::DescribeState(world, onClip, BoneSocketState::NoPose).IsWaiting)
        << "an asset that is not a model waits for ever";

    const uint64 settled = BoneSocketResolveSystemTestAccess::ResolveCount(system);
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, 0.0f);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled)
        << "a model that cannot load is checked each frame";
}

// A built-in shape between a socket and its character is no model: the socket waits for the character's model above the
// shape, and with no character above it the text does not ask for a model for the shape.
TEST_F(BoneSocketSlotTests, ASocketUnderABuiltInShapeLooksAboveTheShape)
{
    const GUID modelGuid = GUID::Generate();
    auto model = MakeShared<ModelInFlight>(modelGuid, std::filesystem::path("knight.glb"));
    model->StartLoad();
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
    ECS::World world;
    Components::MeshRenderer cube{};
    cube.modelAssetGuid.Set(Engine::Renderer::PrimitiveGenerator::CubeGuid());
    const ECS::EntityHandle shapeOnKnight = world.CreateEntity();
    world.AddComponentImmediate(shapeOnKnight, Components::Parent{AddUnbuiltCharacter(world, modelGuid)});
    world.AddComponentImmediate(shapeOnKnight, cube);
    const ECS::EntityHandle shapeAlone = world.CreateEntity();
    world.AddComponentImmediate(shapeAlone, cube);
    const ECS::EntityHandle onKnight = AddSocket(world, shapeOnKnight, SocketOnBone("Hand_R"));
    const ECS::EntityHandle alone = AddSocket(world, shapeAlone, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    ASSERT_EQ(StateOf(world, onKnight), BoneSocketState::NoPose);
    EXPECT_TRUE(BoneSocketResolveSystem::DescribeState(world, onKnight, BoneSocketState::NoPose).IsWaiting);
    ASSERT_EQ(StateOf(world, alone), BoneSocketState::NoCharacter);
    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, alone, BoneSocketState::NoCharacter).Problem,
              BoneSocketResolveSystem::ModelProblem::None);
}

// A socket on a character whose model loaded with no skeleton names that model.
TEST_F(BoneSocketSlotTests, ASocketOnAModelWithNoSkeletonNamesTheModel)
{
    const GUID modelGuid = GUID::Generate();
    auto model = MakeShared<ModelAsset>(modelGuid, std::filesystem::path("crate.glb"));
    model->SetMeshesForTest({});
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
    ECS::World world;
    const ECS::EntityHandle socket = AddSocket(world, AddUnbuiltCharacter(world, modelGuid), SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    ASSERT_EQ(StateOf(world, socket), BoneSocketState::NoCharacter);
    EXPECT_EQ(BoneSocketResolveSystem::DescribeState(world, socket, BoneSocketState::NoCharacter).Text,
              "Bone socket 'RightHand' finds no animated character: the model 'crate' of 'Knight' has no skeleton. Drag "
              "'RightHand' onto the character in the Hierarchy.");
    const uint64 settled = BoneSocketResolveSystemTestAccess::ResolveCount(system);
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, 0.0f);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled);
}

// A model that loaded with a skeleton makes the entity that holds it with the model's entities: its socket says that
// the model loads, and waits for that entity's SkeletonRef, not for a check each frame.
TEST_F(BoneSocketSlotTests, ALoadedModelWithNoSkeletonEntityYetIsNotResolvedEachFrame)
{
    const GUID modelGuid = GUID::Generate();
    auto model = MakeShared<ModelAsset>(modelGuid, std::filesystem::path("knight.glb"));
    model->SetMeshesForTest({});
    model->SetSkeletonIdForTest(MakeArmSkeleton());
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
    ECS::World world;
    const ECS::EntityHandle socket = AddSocket(world, AddUnbuiltCharacter(world, modelGuid), SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    ASSERT_EQ(StateOf(world, socket), BoneSocketState::NoPose);
    EXPECT_TRUE(BoneSocketResolveSystem::DescribeState(world, socket, BoneSocketState::NoPose).IsWaiting);
    const uint64 settled = BoneSocketResolveSystemTestAccess::ResolveCount(system);
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, 0.0f);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled)
        << "a socket waits each frame for an entity that no load makes";
}

// A wait for a model writes no warning; a load that then fails writes the failure with its fix, once.
TEST_F(BoneSocketSlotTests, AModelThatFailsWhileASocketWaitsLogsTheFixOnce)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const GUID modelGuid = GUID::Generate();
    auto model = MakeShared<ModelInFlight>(modelGuid, std::filesystem::path("missing-knight.glb"));
    model->StartLoad();
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
    ECS::World world;
    const ECS::EntityHandle socket = AddSocket(world, AddUnbuiltCharacter(world, modelGuid), SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    system.Update(world, 0.0f);
    Logger::Log::Flush();
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::NoPose);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Bone socket 'RightHand'"), 0u) << "a wait writes a warning";

    ASSERT_FALSE(model->Load());
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, 0.0f);
    Logger::Log::Flush();
    EXPECT_EQ(StateOf(world, socket), BoneSocketState::NoPose);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Bone socket 'RightHand': the model 'missing-knight.glb' of "
                                                   "'Knight' failed to load. Fix the model so that it loads."),
              1u);
}

// A character destroyed on its own keeps its socket as a child: the socket then has no character.
TEST(BoneSocketResolve, ACharacterDestroyedOnItsOwnLeavesItsSocketWithNoCharacter)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    system.Update(world, 0.0f);
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);

    world.DestroyEntityImmediate(character.Entity);
    SkeletonStore::Instance().ReleaseRuntime(character.RuntimeId);
    system.Update(world, 0.0f);
    system.Update(world, 0.0f);
    EXPECT_EQ(StateOf(world, socket), BoneSocketState::NoCharacter);
}

// A wrapper that is the only entity of its chunk and leaves the character takes its socket with it.
TEST(BoneSocketResolve, AWrapperRemovedFromTheCharacterLeavesItsSocketWithNoCharacter)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const WrappedSocket wrapped = AddWrappedSocket(world);
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::Attached);

    world.RemoveComponentImmediate<Components::Parent>(wrapped.Wrapper);
    ResolveFrame(world, system);
    EXPECT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::NoCharacter);
    EXPECT_TRUE(WatchedBonesOf(wrapped.Body).empty());
}

// A wrapper that leaves the character from a chunk that keeps other wrappers takes its socket with it.
TEST(BoneSocketResolve, AWrapperInABusyChunkRemovedFromTheCharacterLeavesItsSocketWithNoCharacter)
{
    constexpr int kOtherWrappers = 3;
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const WrappedSocket wrapped = AddWrappedSocket(world);
    for (int i = 0; i < kOtherWrappers; ++i)
        world.AddComponentImmediate(world.CreateEntity(), Components::Parent{wrapped.Body.Entity});
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::Attached);

    world.RemoveComponentImmediate<Components::Parent>(wrapped.Wrapper);
    ResolveFrame(world, system);
    EXPECT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::NoCharacter);
    EXPECT_TRUE(WatchedBonesOf(wrapped.Body).empty());
}

// A wrapper destroyed on its own keeps its socket as a child: the socket then has no character.
TEST(BoneSocketResolve, AWrapperDestroyedAloneLeavesItsSocketWithNoCharacter)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const WrappedSocket wrapped = AddWrappedSocket(world);
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::Attached);

    world.DestroyEntityImmediate(wrapped.Wrapper);
    ResolveFrame(world, system);
    EXPECT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::NoCharacter);
    EXPECT_TRUE(WatchedBonesOf(wrapped.Body).empty());
}

// An ancestor two levels above a socket, alone in its chunk, that loses its Parent or is destroyed on its own leaves
// the socket below it with no character.
TEST(BoneSocketResolve, AnAncestorAloneInItsChunkThatLeavesTheCharacterLeavesTheSocketBelowItWithNoCharacter)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const Character removedFrom = AddCharacter(world);
    const ECS::EntityHandle removed = world.CreateEntity();
    world.AddComponentImmediate(removed, Components::Parent{removedFrom.Entity});
    world.AddComponentImmediate(removed, Components::MakeName("Removed"));
    const ECS::EntityHandle belowRemoved = world.CreateEntity();
    world.AddComponentImmediate(belowRemoved, Components::Parent{removed});
    const ECS::EntityHandle removedSocket = AddSocket(world, belowRemoved, SocketOnBone("Hand_R"));
    const Character destroyedFrom = AddCharacter(world);
    const ECS::EntityHandle destroyed = world.CreateEntity();
    world.AddComponentImmediate(destroyed, Components::Parent{destroyedFrom.Entity});
    world.AddComponentImmediate(destroyed, Components::Transform{});
    const ECS::EntityHandle belowDestroyed = world.CreateEntity();
    world.AddComponentImmediate(belowDestroyed, Components::Parent{destroyed});
    const ECS::EntityHandle destroyedSocket = AddSocket(world, belowDestroyed, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, removedSocket), BoneSocketState::Attached);
    ASSERT_EQ(StateOf(world, destroyedSocket), BoneSocketState::Attached);

    world.RemoveComponentImmediate<Components::Parent>(removed);
    world.DestroyEntityImmediate(destroyed);
    ResolveFrame(world, system);
    EXPECT_EQ(StateOf(world, removedSocket), BoneSocketState::NoCharacter);
    EXPECT_EQ(StateOf(world, destroyedSocket), BoneSocketState::NoCharacter);
}

// A world that records no Parent windows cannot name a wrapper that leaves the character. The change of the count of
// Parent rows resolves every socket, and the socket leaves with its wrapper.
TEST(BoneSocketResolve, AWrapperRemovedInAWorldWithNoParentWindowsLeavesItsSocketWithNoCharacter)
{
    ECS::World world;
    const WrappedSocket wrapped = AddWrappedSocket(world);
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    system.Update(world, 0.0f);
    ASSERT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::Attached);

    world.RemoveComponentImmediate<Components::Parent>(wrapped.Wrapper);
    system.Update(world, 0.0f);
    EXPECT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::NoCharacter);
}

// A pass that misses the window that names a wrapper's remove resolves every socket, and the socket leaves with its
// wrapper.
TEST(BoneSocketResolve, AWrapperRemovedInAMissedWindowLeavesItsSocketWithNoCharacter)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const WrappedSocket wrapped = AddWrappedSocket(world);
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::Attached);

    world.RemoveComponentImmediate<Components::Parent>(wrapped.Wrapper);
    world.SwapLifecycleEvents();
    ResolveFrame(world, system);
    EXPECT_EQ(StateOf(world, wrapped.Socket), BoneSocketState::NoCharacter);
}

// An in-place restore of a snapshot (how play mode ends) gets the state that the resolve pass finds again.
TEST(BoneSocketResolve, AnInPlaceRestoreReportsTheResolvedState)
{
    ECS::World world;
    const ECS::EntityHandle orphan = world.CreateEntity();
    world.AddComponentImmediate(orphan, SocketOnBone("Hand_R"));
    const std::vector<uint8_t> snapshot = world.SerializeWorld();
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);
    ASSERT_EQ(StateOf(world, orphan), BoneSocketState::NoCharacter);

    world.DeserializeWorld(snapshot);
    world.ProcessCommands();
    ASSERT_TRUE(world.IsValid(orphan));
    ASSERT_EQ(StateOf(world, orphan), BoneSocketState::Pending) << "premise: the snapshot holds Pending";
    system.Update(world, 0.0f);
    system.Update(world, 0.0f);
    EXPECT_EQ(StateOf(world, orphan), BoneSocketState::NoCharacter);
}

// The skeleton store outlives the schedule, so a resolve pass that is destroyed releases the watches it wrote.
TEST(BoneSocketResolve, ADestroyedResolvePassReleasesItsWatches)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    {
        BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
        system.Update(world, 0.0f);
        ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});
    }
    EXPECT_TRUE(WatchedBonesOf(character).empty());
    EXPECT_TRUE(RuntimeOf(character).WatchedBoneInMesh.empty());
    EXPECT_EQ(RuntimeOf(character).WatchedSkeletonId, 0u);
}

namespace
{

// A one-second clip that moves Root along X from 0 to `distance` and turns Spine about Z by `turn` radians.
SharedPtr<AnimationClip> MakeArmClip(float distance, float turn)
{
    AnimKeyframe moveStart{};
    moveStart.rotation[3] = 1.0f;
    moveStart.scale[0] = moveStart.scale[1] = moveStart.scale[2] = 1.0f;
    AnimKeyframe moveEnd = moveStart;
    moveEnd.time = 1.0f;
    moveEnd.translation[0] = distance;
    AnimChannel move{};
    move.boneIndex = 0;
    move.path = AnimPath::Translation;
    move.keys = {moveStart, moveEnd};

    AnimKeyframe turnKey = moveStart;
    turnKey.rotation[2] = std::sin(turn * 0.5f);
    turnKey.rotation[3] = std::cos(turn * 0.5f);
    AnimChannel spin{};
    spin.boneIndex = 1;
    spin.path = AnimPath::Rotation;
    spin.keys = {turnKey};

    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://SocketArm"));
    clip->SetChannelsAndDurationForTest({move, spin}, 1.0f);
    return clip;
}

uint32 RegisterArmClip(float distance, float turn)
{
    const SharedPtr<AnimationClip> clip = MakeArmClip(distance, turn);
    return Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
}

// A character of the arm skeleton whose Hand_R a socket watches, playing `clip` held at `time`.
Character AddWatchedClipCharacter(ECS::World& world, uint32 clip, float time,
                                  Engine::Renderer::SkeletonRuntimeKind kind = Engine::Renderer::SkeletonRuntimeKind::Skin)
{
    const Character character = AddCharacter(world, GUID{}, kind);
    Components::AnimatorRef animator{};
    animator.ClipIndex = clip;
    animator.AnchorTime = time;
    animator.Flags = Components::AnimatorRef::kFlag_Paused;
    world.AddComponentImmediate(character.Entity, animator);
    AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    return character;
}

// The watched frame of Hand_R times its inverse bind is the palette row of Hand_R, in every bit.
void ExpectWatchedFrameIsThePaletteRow(const Character& character)
{
    const SkeletonRuntimeState& runtime = RuntimeOf(character);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});
    ASSERT_GE(runtime.CompactSkinMatrices.size(), (kHand + 1u) * 16u);
    EXPECT_NE(runtime.WatchedFrame, 0u) << "no producer copied the watched bone";
    const auto* skeleton = SkeletonStore::Instance().Get(character.SkeletonId);
    const glm::mat4 inverseBind = glm::make_mat4(&skeleton->InverseBind[kHand * 16u]);
    const glm::mat4 row = runtime.WatchedBoneInMesh[0].GetGLM() * inverseBind;
    EXPECT_EQ(std::memcmp(glm::value_ptr(row), &runtime.CompactSkinMatrices[kHand * 16u], sizeof(row)), 0)
        << "the watched frame is not the frame the palette draws";
}

} // namespace

// Two characters in different poses, sampled on the CPU in one update: each copy is its own drawn frame.
TEST(BoneSocketWatchCopy, TheClipSamplerCopiesEachCharactersDrawnFrame)
{
    ECS::World world(nullptr);
    const uint32 clip = RegisterArmClip(2.0f, 0.6f);
    const Character first = AddWatchedClipCharacter(world, clip, 0.25f);
    const Character second = AddWatchedClipCharacter(world, clip, 0.75f);
    BoneSocketResolveSystem resolve(std::make_shared<BoneSocketResolutions>());
    Engine::Renderer::AnimationSystem animation(nullptr);
    resolve.Update(world, 0.0f);
    animation.Update(world, 0.0f);

    ExpectWatchedFrameIsThePaletteRow(first);
    ExpectWatchedFrameIsThePaletteRow(second);
    ExpectTranslation(RuntimeOf(first).WatchedBoneInMesh[0], 0.5f - std::sin(0.6f), 1.0f + std::cos(0.6f),
                      0.0f);
}

// Two characters in a crossfade, in one update: each copy is the blended frame its palette draws.
TEST(BoneSocketWatchCopy, TheCrossfadeCopiesEachCharactersBlendedFrame)
{
    ECS::World world(nullptr);
    const uint32 from = RegisterArmClip(0.0f, 0.0f);
    const uint32 to = RegisterArmClip(2.0f, 1.2f);
    const Character first = AddWatchedClipCharacter(world, from, 0.25f);
    const Character second = AddWatchedClipCharacter(world, from, 0.75f);
    for (const Character& character : {first, second})
    {
        Components::AnimatorRef animator = Engine::Renderer::Playback::Snapshot(world, character.Entity);
        Engine::Renderer::Playback::SetAnimation(animator, to, 1.0f);
        animator.BlendAnchor = 0.5f;
        Engine::Renderer::Playback::Reanchor(world, character.Entity, animator);
    }
    BoneSocketResolveSystem resolve(std::make_shared<BoneSocketResolutions>());
    Engine::Renderer::AnimationSystem animation(nullptr);
    resolve.Update(world, 0.0f);
    animation.Update(world, 0.0f);

    ExpectWatchedFrameIsThePaletteRow(first);
    ExpectWatchedFrameIsThePaletteRow(second);
}

// Two graph characters in different poses, in one update: each copy is the frame its graph's palette draws.
TEST(BoneSocketWatchCopy, TheGraphCopiesEachCharactersDrawnFrame)
{
    auto& graphs = Animation::AnimationGraphStore::Instance();
    graphs.ClearForTest();
    ECS::World world(nullptr);
    std::vector<Character> characters;
    for (const float turn : {0.3f, 0.9f})
    {
        auto node = std::make_unique<Animation::ClipPlayerNode>();
        node->SetClip(MakeArmClip(1.0f, turn));
        auto player = std::make_unique<Animation::AnimationGraphPlayer>();
        player->RootNode = std::move(node);
        Components::Animator animator{};
        animator.source = Components::AnimatorPlaybackSource::Graph;
        animator.graphRuntimeId = graphs.Create(std::move(player));
        animator.graphPaused = true;
        const Character character = AddCharacter(world);
        world.AddComponentImmediate(character.Entity, animator);
        world.AddComponentImmediate(character.Entity, Components::AnimatorRef{});
        AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
        characters.push_back(character);
    }
    BoneSocketResolveSystem resolve(std::make_shared<BoneSocketResolutions>());
    Engine::Renderer::AnimationGraphSystem graph(nullptr);
    resolve.Update(world, 0.0f);
    graph.Update(world, 0.0f);

    for (const Character& character : characters)
        ExpectWatchedFrameIsThePaletteRow(character);
    EXPECT_NE(std::memcmp(&RuntimeOf(characters[0]).WatchedBoneInMesh[0], &RuntimeOf(characters[1]).WatchedBoneInMesh[0],
                          sizeof(Mathematics::Matrix4x4)),
              0)
        << "premise: the two characters stand in different poses";
    graphs.ClearForTest();
}

namespace
{

// A character of the arm skeleton whose Hand_R a socket watches, posed by a paused graph that plays MakeArmClip(1, turn).
Character AddWatchedGraphCharacter(ECS::World& world, float turn, Engine::Renderer::SkeletonRuntimeKind kind)
{
    auto node = std::make_unique<Animation::ClipPlayerNode>();
    node->SetClip(MakeArmClip(1.0f, turn));
    auto player = std::make_unique<Animation::AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = Animation::AnimationGraphStore::Instance().Create(std::move(player));
    animator.graphPaused = true;
    const Character character = AddCharacter(world, GUID{}, kind);
    world.AddComponentImmediate(character.Entity, animator);
    world.AddComponentImmediate(character.Entity, Components::AnimatorRef{});
    AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    return character;
}

// The Pose twin holds no palette and the watched frame of its Skin twin, which stands in the same pose.
void ExpectPoseTwinCopiesTheFrameWithNoPalette(const Character& skin, const Character& pose)
{
    const SkeletonRuntimeState& posed = RuntimeOf(pose);
    EXPECT_TRUE(posed.CompactSkinMatrices.empty()) << "a producer wrote a palette into a Pose runtime";
    EXPECT_NE(posed.WatchedFrame, 0u) << "no producer copied the watched bone of the Pose runtime";
    ASSERT_EQ(posed.WatchedBoneInMesh.size(), 1u);
    ASSERT_EQ(RuntimeOf(skin).WatchedBoneInMesh.size(), 1u);
    EXPECT_EQ(std::memcmp(&posed.WatchedBoneInMesh[0], &RuntimeOf(skin).WatchedBoneInMesh[0], sizeof(Mathematics::Matrix4x4)),
              0)
        << "the Pose runtime's watched frame is not the frame of its Skin twin";
}

} // namespace

// The clip sampler, the crossfade and the graph give a Pose runtime the watched frame of a Skin runtime in the same pose,
// and write no palette into it.
TEST(BoneSocketWatchCopy, EachProducerCopiesAPoseRuntimeWithNoPalette)
{
    using Engine::Renderer::SkeletonRuntimeKind;
    auto& graphs = Animation::AnimationGraphStore::Instance();
    graphs.ClearForTest();
    ECS::World world(nullptr);
    const uint32 from = RegisterArmClip(0.0f, 0.0f);
    const uint32 to = RegisterArmClip(2.0f, 0.6f);
    const Character clipSkin = AddWatchedClipCharacter(world, to, 0.25f);
    const Character clipPose = AddWatchedClipCharacter(world, to, 0.25f, SkeletonRuntimeKind::Pose);
    const Character fadeSkin = AddWatchedClipCharacter(world, from, 0.25f);
    const Character fadePose = AddWatchedClipCharacter(world, from, 0.25f, SkeletonRuntimeKind::Pose);
    for (const Character& character : {fadeSkin, fadePose})
    {
        Components::AnimatorRef animator = Engine::Renderer::Playback::Snapshot(world, character.Entity);
        Engine::Renderer::Playback::SetAnimation(animator, to, 1.0f);
        animator.BlendAnchor = 0.5f;
        Engine::Renderer::Playback::Reanchor(world, character.Entity, animator);
    }
    const Character graphSkin = AddWatchedGraphCharacter(world, 0.9f, SkeletonRuntimeKind::Skin);
    const Character graphPose = AddWatchedGraphCharacter(world, 0.9f, SkeletonRuntimeKind::Pose);
    BoneSocketResolveSystem resolve(std::make_shared<BoneSocketResolutions>());
    Engine::Renderer::AnimationSystem animation(nullptr);
    Engine::Renderer::AnimationGraphSystem graph(nullptr);
    resolve.Update(world, 0.0f);
    animation.Update(world, 0.0f);
    graph.Update(world, 0.0f);

    ExpectPoseTwinCopiesTheFrameWithNoPalette(clipSkin, clipPose);
    ExpectPoseTwinCopiesTheFrameWithNoPalette(fadeSkin, fadePose);
    ExpectPoseTwinCopiesTheFrameWithNoPalette(graphSkin, graphPose);
    graphs.ClearForTest();
}

namespace
{

constexpr float kUpdateSeconds = 0.1f;

// A Pose character of the arm skeleton with no socket that loops `clip` from 0 s.
Character AddLoopingPoseCharacter(ECS::World& world, uint32 clip)
{
    const Character character = AddCharacter(world, GUID{}, Engine::Renderer::SkeletonRuntimeKind::Pose);
    Components::AnimatorRef animator{};
    animator.ClipIndex = clip;
    animator.Flags = Components::AnimatorRef::kFlag_Loop;
    world.AddComponentImmediate(character.Entity, animator);
    return character;
}

// The watched Hand_R of `character`, which plays MakeArmClip(2, 0.6), stands where the clip puts it at the clip time.
void ExpectWatchedHandAtTheClipTime(const ECS::World& world, const Character& character)
{
    const float time = Engine::Renderer::Playback::ClipTimeOf(world, character.Entity);
    ASSERT_EQ(RuntimeOf(character).WatchedBoneInMesh.size(), 1u);
    ExpectTranslation(RuntimeOf(character).WatchedBoneInMesh[0], 2.0f * time - std::sin(0.6f), 1.0f + std::cos(0.6f),
                      0.0f);
}

} // namespace

// Nothing reads the pose of a Pose runtime that no socket watches: no update samples it, in a clip or in a crossfade.
TEST(BoneSocketWatchCopy, NoUpdateSamplesAPoseRuntimeThatNoBoneWatches)
{
    ECS::World world(nullptr);
    const uint32 from = RegisterArmClip(0.0f, 0.0f);
    const uint32 to = RegisterArmClip(2.0f, 0.6f);
    AddLoopingPoseCharacter(world, to);
    const Character fading = AddLoopingPoseCharacter(world, from);
    Components::AnimatorRef fade = Engine::Renderer::Playback::Snapshot(world, fading.Entity);
    Engine::Renderer::Playback::SetAnimation(fade, to, 1.0f);
    Engine::Renderer::Playback::Reanchor(world, fading.Entity, fade);
    BoneSocketResolveSystem resolve(std::make_shared<BoneSocketResolutions>());
    Engine::Renderer::AnimationSystem animation(nullptr);

    for (int update = 0; update < 3; ++update)
    {
        resolve.Update(world, 0.0f);
        const uint64 before = animation.GetCPUPoseSampleCount();
        animation.Update(world, kUpdateSeconds);
        EXPECT_EQ(animation.GetCPUPoseSampleCount() - before, 0u) << "update " << update;
    }
}

// A Pose runtime whose Hand_R a socket watches is sampled in each update, at the clip time of that update.
TEST(BoneSocketWatchCopy, APoseRuntimeThatABoneWatchesIsSampledInEachUpdate)
{
    ECS::World world(nullptr);
    const Character character = AddLoopingPoseCharacter(world, RegisterArmClip(2.0f, 0.6f));
    AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem resolve(std::make_shared<BoneSocketResolutions>());
    Engine::Renderer::AnimationSystem animation(nullptr);

    for (uint64 update = 1; update <= 3; ++update)
    {
        resolve.Update(world, 0.0f);
        const uint64 before = animation.GetCPUPoseSampleCount();
        animation.Update(world, kUpdateSeconds);
        EXPECT_EQ(animation.GetCPUPoseSampleCount() - before, 1u) << "update " << update;
        EXPECT_EQ(RuntimeOf(character).WatchedFrame, update);
        ExpectWatchedHandAtTheClipTime(world, character);
    }
}

// A socket added to a Pose character that played unwatched: the first update that sees the watch copies the pose of
// that update, not a rest frame.
TEST(BoneSocketWatchCopy, AWatchAddedToAPlayingPoseRuntimeHoldsThePoseOfItsFirstUpdate)
{
    ECS::World world(nullptr);
    const Character character = AddLoopingPoseCharacter(world, RegisterArmClip(2.0f, 0.6f));
    BoneSocketResolveSystem resolve(std::make_shared<BoneSocketResolutions>());
    Engine::Renderer::AnimationSystem animation(nullptr);
    for (int update = 0; update < 3; ++update)
    {
        resolve.Update(world, 0.0f);
        animation.Update(world, kUpdateSeconds);
    }

    AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    resolve.Update(world, 0.0f);
    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand}) << "premise: the resolve pass watches the new bone";
    animation.Update(world, kUpdateSeconds);

    EXPECT_EQ(RuntimeOf(character).WatchedFrame, 1u) << "the update did not copy the watched bone";
    ExpectWatchedHandAtTheClipTime(world, character);
}

namespace
{

using Components::Transform;
using Mathematics::Matrix4x4;

// A character placed in the world, a socket on its Hand_R, and an item held at a grip under the socket.
struct HeldItem
{
    Character Body;
    ECS::EntityHandle Socket;
    ECS::EntityHandle Item;
};

// `clip` 0 leaves the character with no clip: it draws the bind pose.
HeldItem AddHeldItem(ECS::World& world, uint32 clip, float time, const BoneSocket& socket)
{
    HeldItem held;
    held.Body = AddCharacter(world);
    world.AddComponentImmediate(held.Body.Entity,
                                Transform::FromTRS(Mathematics::WorldPosition::FromVector3({5.0f, 0.0f, 2.0f}),
                                                   Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 0.5f),
                                                   {1.0f, 1.0f, 1.0f}));
    if (clip != 0)
    {
        Components::AnimatorRef animator{};
        animator.ClipIndex = clip;
        animator.AnchorTime = time;
        animator.Flags = Components::AnimatorRef::kFlag_Paused;
        world.AddComponentImmediate(held.Body.Entity, animator);
    }
    held.Socket = AddSocket(world, held.Body.Entity, socket);
    world.AddComponentImmediate(held.Socket, Transform{});
    held.Item = world.CreateEntity();
    world.AddComponentImmediate(held.Item, Components::Parent{held.Socket});
    world.AddComponentImmediate(held.Item,
                                Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.0f, 0.0f, 0.3f}),
                                                   Mathematics::Quaternion::FromAxisAngle({1.0f, 0.0f, 0.0f}, 0.2f),
                                                   {1.0f, 1.0f, 1.0f}));
    return held;
}

BoneSocket HandSocketWithOffsets()
{
    BoneSocket socket = SocketOnBone("Hand_R");
    socket.PositionOffset = {0.05f, -0.02f, 0.1f};
    socket.RotationOffset = Mathematics::Quaternion::FromAxisAngle({0.0f, 0.0f, 1.0f}, 0.4f);
    return socket;
}

Matrix4x4 LocalOf(ECS::World& world, ECS::EntityHandle entity)
{
    const Transform& local = *world.GetComponent<Transform>(entity);
    return local.ToMatrix4x4(local.GetPosition() - Mathematics::WorldPosition{});
}

Matrix4x4 WorldOf(ECS::World& world, ECS::EntityHandle entity)
{
    const Components::WorldTransform& pose = *world.GetComponent<Components::WorldTransform>(entity);
    return pose.ToMatrix4x4(pose.GetPosition() - Mathematics::WorldPosition{});
}

Matrix4x4 OffsetsOf(const BoneSocket& socket)
{
    return Matrix4x4::FromBasis(Mathematics::Matrix3x3(glm::mat3_cast(socket.RotationOffset.GetGLM())),
                                socket.PositionOffset);
}

void ExpectMatrixNear(const Matrix4x4& actual, const Matrix4x4& expected, float tolerance)
{
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            EXPECT_NEAR(actual[column][row], expected[column][row], tolerance) << "column " << column << " row " << row;
}

float ColumnLength(const Matrix4x4& m, int column)
{
    return glm::length(glm::vec3(m[column]));
}

// The resolve pass, the clip sampler and the socket write, in the order of the engine's schedule.
struct SocketFrameSystems
{
    std::shared_ptr<BoneSocketResolutions> Table = std::make_shared<BoneSocketResolutions>();
    BoneSocketResolveSystem Resolve{Table};
    Engine::Renderer::AnimationSystem Animation{nullptr};
    Engine::Renderer::BoneSocketSystem Sockets{Table};
    Engine::Renderer::TransformHierarchySystem Hierarchy;

    void Update(ECS::World& world)
    {
        Resolve.Update(world, 0.0f);
        Animation.Update(world, 0.0f);
        Sockets.Update(world, 0.0f);
        Hierarchy.Update(world, 0.0f);
    }
};

// The names of the systems in the wave of `systemName` in `manager`'s plan, and the index of that wave.
std::pair<size_t, std::vector<std::string>> WaveMembers(const ECS::SystemManager& manager, std::string_view systemName)
{
    const auto& waves = manager.GetExecutionPlan().Waves;
    for (size_t wave = 0; wave < waves.size(); ++wave)
    {
        std::vector<std::string> names;
        bool found = false;
        for (const size_t index : waves[wave].SystemIndices)
        {
            const char* name = manager.GetSequentialSystemName(index);
            names.emplace_back(name ? name : "");
            found = found || (name && systemName == name);
        }
        if (found)
            return {wave, names};
    }
    return {~size_t{0}, {}};
}

} // namespace

// In one update the held item's world is the character's world, times the socket frame of this frame's bone, times
// the socket's offsets, times the item's grip.
TEST(BoneSocketWrite, TheHeldItemFollowsThisFramesBone)
{
    ECS::World world(nullptr);
    const BoneSocket socket = HandSocketWithOffsets();
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, socket);
    SocketFrameSystems systems;
    systems.Update(world);

    const Matrix4x4 bone = RuntimeOf(held.Body).WatchedBoneInMesh[0];
    ASSERT_NE(RuntimeOf(held.Body).WatchedFrame, 0u) << "premise: the sampler copied this frame's bone";
    const Matrix4x4 expected = LocalOf(world, held.Body.Entity) * Animation::SocketFrame(bone, false) *
                               OffsetsOf(socket) * LocalOf(world, held.Item);
    ExpectMatrixNear(WorldOf(world, held.Item), expected, 1e-4f);
}

// A centimeter armature (its root bone at scale 0.01) does not shrink the item; with InheritBoneScale it does.
TEST(BoneSocketWrite, TheBoneScaleReachesTheSocketOnlyWhenInherited)
{
    ECS::World world(nullptr);
    BoneSocket kept = SocketOnBone("Hand_R");
    BoneSocket inherited = kept;
    inherited.InheritBoneScale = true;
    const uint32 clip = RegisterArmClip(0.0f, 0.3f);
    const HeldItem dropped = AddHeldItem(world, clip, 0.0f, kept);
    const HeldItem scaled = AddHeldItem(world, clip, 0.0f, inherited);
    for (const HeldItem& held : {dropped, scaled})
    {
        auto* skeleton = SkeletonStore::Instance().Get(held.Body.SkeletonId);
        skeleton->RestScale[0] = skeleton->RestScale[1] = skeleton->RestScale[2] = 0.01f;
    }
    SocketFrameSystems systems;
    systems.Update(world);

    for (int column = 0; column < 3; ++column)
    {
        EXPECT_NEAR(ColumnLength(WorldOf(world, dropped.Item), column), 1.0f, 1e-4f) << "column " << column;
        EXPECT_NEAR(ColumnLength(WorldOf(world, scaled.Item), column), 0.01f, 1e-6f) << "column " << column;
    }
}

// A sheared bone gives an orthonormal frame; a mirrored bone gives a proper frame, its X axis negated.
TEST(BoneSocketWrite, ASocketFrameIsAProperRotationForAShearedOrAMirroredBone)
{
    const Mathematics::Vector3 at{1.0f, 2.0f, 3.0f};
    const glm::mat3 turn = glm::mat3_cast(glm::angleAxis(0.3f, glm::vec3(0.0f, 0.0f, 1.0f)));
    const glm::mat3 shear(glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.6f, 1.0f, 0.0f), glm::vec3(0.0f, 0.0f, 1.0f));
    const Matrix4x4 sheared = Animation::SocketFrame(
        Matrix4x4::FromBasis(Mathematics::Matrix3x3(turn * shear), at), false);
    const glm::mat3 shearedBasis(sheared.GetGLM());
    EXPECT_NEAR(glm::determinant(shearedBasis), 1.0f, 1e-5f);
    ExpectMatrixNear(Matrix4x4(glm::mat4(glm::transpose(shearedBasis) * shearedBasis)), Matrix4x4::Identity(), 1e-5f);
    ExpectTranslation(sheared, at.x, at.y, at.z);

    const glm::mat3 mirror(glm::vec3(-1.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 0.0f, 1.0f));
    const Matrix4x4 mirrored =
        Animation::SocketFrame(Matrix4x4::FromBasis(Mathematics::Matrix3x3(turn * mirror), at), false);
    ExpectMatrixNear(mirrored, Matrix4x4::FromBasis(Mathematics::Matrix3x3(turn), at), 1e-5f);
}

// An edit of the offsets of a socket on a paused character moves the socket: the same bone bits still write.
TEST(BoneSocketWrite, AnOffsetEditOnAPausedCharacterMovesTheSocket)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(1.0f, 0.2f), 0.5f, SocketOnBone("Hand_R"));
    SocketFrameSystems systems;
    systems.Update(world);
    systems.Update(world);
    const Matrix4x4 before = LocalOf(world, held.Socket);

    world.GetComponentForWrite<BoneSocket>(held.Socket)->PositionOffset = {0.0f, 0.0f, 0.25f};
    systems.Update(world);
    const Matrix4x4 after = LocalOf(world, held.Socket);
    const Matrix4x4 expected = before * Matrix4x4::FromBasis(Mathematics::Matrix3x3::Identity(), {0.0f, 0.0f, 0.25f});
    ExpectMatrixNear(after, expected, 1e-5f);
}

// An edit of the bone of a socket on an animated character puts the socket on the frame of the new bone in that update.
TEST(BoneSocketWrite, ABoneEditPutsTheSocketOnTheNewBone)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, SocketOnBone("Hand_R"));
    SocketFrameSystems systems;
    systems.Update(world);
    systems.Update(world);

    world.GetComponentForWrite<BoneSocket>(held.Socket)->SetBoneName("Grip");
    systems.Update(world);
    ASSERT_EQ(WatchedBonesOf(held.Body), std::vector<uint32>{kGrip});
    ASSERT_NE(RuntimeOf(held.Body).WatchedFrame, 0u) << "premise: the sampler copied this frame's bone";
    ExpectMatrixNear(LocalOf(world, held.Socket),
                     Animation::SocketFrame(RuntimeOf(held.Body).WatchedBoneInMesh[0], false), 1e-4f);
}

// A socket on a character with no clip sits at the bind frame of its bone.
TEST(BoneSocketWrite, ASocketWithNoClipSitsAtTheBindFrame)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, 0, 0.0f, SocketOnBone("Hand_R"));
    SocketFrameSystems systems;
    systems.Update(world);

    ASSERT_EQ(RuntimeOf(held.Body).WatchedFrame, 0u) << "premise: no producer copied a pose";
    ExpectMatrixNear(LocalOf(world, held.Socket),
                     Matrix4x4::FromBasis(Mathematics::Matrix3x3::Identity(), {0.0f, 3.0f, 0.0f}), 1e-5f);
}

// A model that reloads in place with a new bind pose moves a socket on a character with no clip to the new bind frame.
TEST(BoneSocketWrite, AModelReloadedInPlaceMovesAStillSocketToTheNewBindFrame)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, 0, 0.0f, SocketOnBone("Hand_R"));
    SocketFrameSystems systems;
    systems.Update(world);
    systems.Update(world);

    auto& store = SkeletonStore::Instance();
    StoreColumnMajor(Mathematics::MakeTranslation({0.0f, -4.0f, 0.0f}),
                     &store.Get(held.Body.SkeletonId)->InverseBind[kHand * 16u]);
    store.SkeletonWritten(held.Body.SkeletonId);
    systems.Update(world);
    ASSERT_EQ(RuntimeOf(held.Body).WatchedFrame, 0u) << "premise: no producer copied a pose";
    ExpectMatrixNear(LocalOf(world, held.Socket),
                     Matrix4x4::FromBasis(Mathematics::Matrix3x3::Identity(), {0.0f, 4.0f, 0.0f}), 1e-5f);
}

namespace
{

// A still model that draws no skinned mesh: its SkeletonRef names the arm skeleton and no runtime. A socket on its Hand_R
// holds a Transform.
struct StillRigidModel
{
    ECS::EntityHandle Root;
    uint32 SkeletonId = 0;
    ECS::EntityHandle Socket;
};

StillRigidModel AddStillRigidModel(ECS::World& world)
{
    StillRigidModel model;
    model.SkeletonId = MakeArmSkeleton();
    model.Root = world.CreateEntity();
    world.AddComponentImmediate(model.Root, Components::MakeName("Lantern"));
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = model.SkeletonId;
    world.AddComponentImmediate(model.Root, skeletonRef);
    model.Socket = AddSocket(world, model.Root, SocketOnBone("Hand_R"));
    world.AddComponentImmediate(model.Socket, Transform{});
    return model;
}

} // namespace

// Before its first copy, a socket on a Pose runtime watches the rest frame of its node, not a bind frame: no skin binds
// a node of that model.
TEST(BoneSocketResolve, APoseSocketStartsAtItsNodeRestFrame)
{
    ECS::World world;
    const Character character = AddCharacter(world, GUID{}, Engine::Renderer::SkeletonRuntimeKind::Pose);
    AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    system.Update(world, 0.0f);

    ASSERT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHand});
    EXPECT_EQ(RuntimeOf(character).WatchedFrame, 0u);
    ExpectTranslation(RuntimeOf(character).WatchedBoneInMesh[0], 0.0f, 2.0f, 0.0f);
}

// A socket on a still model that has a skeleton and no runtime is attached at the rest frame of its node, written once.
TEST(BoneSocketWrite, AUserSocketOnAStillRigidModelSitsAtItsNodeRestFrame)
{
    ECS::World world(nullptr);
    const StillRigidModel model = AddStillRigidModel(world);
    SocketFrameSystems systems;
    systems.Update(world);

    EXPECT_EQ(StateOf(world, model.Socket), BoneSocketState::Attached);
    ExpectMatrixNear(LocalOf(world, model.Socket),
                     Matrix4x4::FromBasis(Mathematics::Matrix3x3::Identity(), {0.0f, 2.0f, 0.0f}), 1e-5f);

    ECS::ChangeGate gate;
    gate.LastRunVersion = world.GetGlobalSystemVersion();
    systems.Update(world);
    EXPECT_FALSE((world.Query<ECS::Read<Transform>, ECS::Read<BoneSocket>>().ColumnChangedSince<Transform>(gate)))
        << "the socket of a still model was written again";
}

// A reimport that moves a node of a still model moves its socket to the new rest frame.
TEST(BoneSocketWrite, AReimportMovesAStillSocketToItsNewRestFrame)
{
    ECS::World world(nullptr);
    const StillRigidModel model = AddStillRigidModel(world);
    SocketFrameSystems systems;
    systems.Update(world);
    systems.Update(world);

    auto& store = SkeletonStore::Instance();
    store.Get(model.SkeletonId)->RestTranslation[kHand * 3u + 1u] = 1.5f;
    store.SkeletonWritten(model.SkeletonId);
    systems.Update(world);
    ExpectMatrixNear(LocalOf(world, model.Socket),
                     Matrix4x4::FromBasis(Mathematics::Matrix3x3::Identity(), {0.0f, 2.5f, 0.0f}), 1e-5f);
}

// The first load of another model creates a runtime, and resolves no socket: neither a socket on a character's runtime
// nor a socket at a still model's rest frame waits for it.
TEST(BoneSocketResolve, AFirstLoadOfAnotherModelResolvesNoSocket)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const Character character = AddCharacter(world);
    const ECS::EntityHandle attached = AddSocket(world, character.Entity, SocketOnBone("Hand_R"));
    const StillRigidModel model = AddStillRigidModel(world);
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, attached), BoneSocketState::Attached);
    ASSERT_EQ(StateOf(world, model.Socket), BoneSocketState::Attached);
    const uint64 settled = BoneSocketResolveSystemTestAccess::ResolveCount(system);

    const uint32 other = SkeletonStore::Instance().CreateRuntime(MakeArmSkeleton());
    ResolveFrame(world, system);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::ResolveCount(system), settled);
    SkeletonStore::Instance().ReleaseRuntime(other);
}

namespace
{

// One triangle with the morph target "Open".
Mesh MakeMorphTriangle()
{
    Mesh mesh{};
    Vertex top{}, left{}, right{};
    top.Position[1] = 1.0f;
    left.Position[0] = -1.0f;
    right.Position[0] = 1.0f;
    mesh.Vertices = {top, left, right};
    mesh.Indices = {0, 1, 2};
    MorphTarget open{};
    open.Name = "Open";
    open.VertexIndices = {0u};
    open.PositionDeltas = {0.0f, 1.0f, 0.0f};
    mesh.MorphTargets.push_back(std::move(open));
    return mesh;
}

GUID RegisterMorphModel()
{
    const GUID modelGuid = GUID::Generate();
    auto model = MakeShared<ModelAsset>(modelGuid, std::filesystem::path("Synthetic://MorphProp.gltf"));
    Vector<Mesh> meshes;
    meshes.push_back(MakeMorphTriangle());
    model->SetMeshesForTest(std::move(meshes));
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
    return modelGuid;
}

// A clip that holds the weight of the morph target "Open" at `weight`.
uint32 RegisterOpenWeightClip(float weight)
{
    AnimKeyframe key{};
    key.translation[0] = weight;
    AnimChannel channel{};
    channel.path = AnimPath::MorphWeight;
    channel.targetName = "Open";
    channel.keys = {key};
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://OpenWeight"));
    clip->SetChannelsAndDurationForTest({channel}, 1.0f);
    return Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
}

} // namespace

TEST_F(BoneSocketSlotTests, TwoMeshesSharingOnePoseKeepTheirOwnMorphWeights)
{
    const GUID modelGuid = RegisterMorphModel();
    ECS::World world(nullptr);
    Components::SkeletonRef rig{};
    rig.skeletonId = MakeArmSkeleton();
    rig.runtimeId = SkeletonStore::Instance().CreateRuntime(rig.skeletonId);
    const auto addMesh = [&](float weight) {
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, rig);
        Components::AnimatorRef animator{};
        animator.ClipIndex = RegisterOpenWeightClip(weight);
        animator.Flags = Components::AnimatorRef::kFlag_Paused;
        world.AddComponentImmediate(entity, animator);
        Components::MeshRenderer mesh{};
        mesh.modelAssetGuid.Set(modelGuid);
        world.AddComponentImmediate(entity, mesh);
        Components::MorphTargetWeights weights{};
        weights.weightCount = 1;
        world.AddComponentImmediate(entity, weights);
        return entity;
    };
    const auto first = addMesh(0.25f);
    const auto second = addMesh(0.75f);

    Engine::Renderer::AnimationSystem animation(nullptr);
    animation.Update(world, 0.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<Components::MorphTargetWeights>(first)->weights[0], 0.25f);
    EXPECT_FLOAT_EQ(world.GetComponent<Components::MorphTargetWeights>(second)->weights[0], 0.75f);
    SkeletonStore::Instance().ReleaseRuntime(rig.runtimeId);
}

// A rigid model's morph part sits under a node carrier and carries no AnimatorRef. The clip of its instance root moves
// its morph weight.
TEST_F(BoneSocketSlotTests, ARigidMorphMeshFollowsItsClipThroughItsInstance)
{
    const GUID modelGuid = RegisterMorphModel();

    ECS::World world(nullptr);
    const Character root = AddCharacter(world, modelGuid, Engine::Renderer::SkeletonRuntimeKind::Pose);
    Components::AnimatorRef animator{};
    animator.ClipIndex = RegisterOpenWeightClip(0.7f);
    animator.Flags = Components::AnimatorRef::kFlag_Paused;
    world.AddComponentImmediate(root.Entity, animator);
    const ECS::EntityHandle carrier = AddSocket(world, root.Entity, SocketOnBone("Spine"));
    const ECS::EntityHandle part = world.CreateEntity();
    world.AddComponentImmediate(part, Components::Parent{carrier});
    Components::MeshRenderer mesh{};
    mesh.modelAssetGuid.Set(modelGuid);
    world.AddComponentImmediate(part, mesh);
    Components::MorphTargetWeights weights{};
    weights.weightCount = 1;
    world.AddComponentImmediate(part, weights);

    Engine::Renderer::AnimationSystem animation(nullptr);
    animation.Update(world, 0.0f);

    EXPECT_FLOAT_EQ(world.GetComponent<Components::MorphTargetWeights>(part)->weights[0], 0.7f)
        << "the morph part did not follow the clip of its instance";
    SkeletonStore::Instance().ReleaseRuntime(root.RuntimeId);
}

// A character whose pose does not change writes no socket Transform.
TEST(BoneSocketWrite, AStillCharacterWritesNoSocket)
{
    ECS::World world(nullptr);
    AddHeldItem(world, RegisterArmClip(1.0f, 0.2f), 0.5f, HandSocketWithOffsets());
    SocketFrameSystems systems;
    for (int frame = 0; frame < 3; ++frame)
        systems.Update(world);

    ECS::ChangeGate gate;
    gate.LastRunVersion = world.GetGlobalSystemVersion();
    systems.Resolve.Update(world, 0.0f);
    systems.Animation.Update(world, 0.0f);
    systems.Sockets.Update(world, 0.0f);
    EXPECT_FALSE((world.Query<ECS::Read<Transform>, ECS::Read<BoneSocket>>().ColumnChangedSince<Transform>(gate)))
        << "a still character's socket was written";
}

// A spawn of an unrelated parented entity resolves every socket again and writes none whose placement is the same.
TEST(BoneSocketWrite, ASpawnOfAnUnrelatedParentedEntityWritesNoStillSocket)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(1.0f, 0.2f), 0.5f, HandSocketWithOffsets());
    SocketFrameSystems systems;
    systems.Update(world);
    systems.Update(world);

    constexpr ECS::ComponentTypeId kTransformType = ECS::GetComponentTypeId<Transform>();
    const uint64 versionBefore = world.GetEntityColumnVersion(held.Socket, kTransformType);
    const Matrix4x4 worldBefore = WorldOf(world, held.Socket);
    const ECS::EntityHandle root = world.CreateEntity();
    const ECS::EntityHandle unrelated = world.CreateEntity();
    world.AddComponentImmediate(unrelated, Components::Parent{root});
    world.AddComponentImmediate(unrelated, Transform{});
    systems.Update(world);
    EXPECT_EQ(world.GetEntityColumnVersion(held.Socket, kTransformType), versionBefore)
        << "a still socket was written in a frame that a parented spawn started";
    EXPECT_TRUE(Mathematics::SameBits(WorldOf(world, held.Socket), worldBefore));
}

namespace
{

// The container root of a model with several submeshes, placed in the world, and its one skinned submesh at a
// local that is not the identity. A socket under the root holds the hand of the submesh at the bind frame.
struct ContainerCharacter
{
    ECS::EntityHandle Root;
    Character Submesh;
    ECS::EntityHandle Socket;
};

ContainerCharacter AddContainerCharacter(ECS::World& world, const BoneSocket& socket)
{
    ContainerCharacter container;
    container.Root = world.CreateEntity();
    world.AddComponentImmediate(container.Root, Components::Animator{});
    world.AddComponentImmediate(container.Root,
                                Transform::FromTRS(Mathematics::WorldPosition::FromVector3({1.0f, 0.0f, 0.0f}),
                                                   Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 0.4f),
                                                   {1.0f, 1.0f, 1.0f}));
    container.Submesh = AddCharacter(world);
    world.AddComponentImmediate(container.Submesh.Entity, Components::Parent{container.Root});
    world.AddComponentImmediate(container.Submesh.Entity,
                                Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.0f, 0.5f, 0.2f}),
                                                   Mathematics::Quaternion::FromAxisAngle({0.0f, 0.0f, 1.0f}, 0.3f),
                                                   {1.0f, 1.0f, 1.0f}));
    container.Socket = AddSocket(world, container.Root, socket);
    world.AddComponentImmediate(container.Socket, Transform{});
    return container;
}

// The world of a socket under a container root: the root, the submesh's local, the socket frame and the offsets.
Matrix4x4 ExpectedContainerSocketWorld(ECS::World& world, const ContainerCharacter& container, const BoneSocket& socket)
{
    const Matrix4x4 bone = RuntimeOf(container.Submesh).WatchedBoneInMesh[0];
    return LocalOf(world, container.Root) * LocalOf(world, container.Submesh.Entity) *
           Animation::SocketFrame(bone, false) * OffsetsOf(socket);
}

} // namespace

// A socket under the container root of a model with several submeshes follows the submesh's bone, through the
// submesh's local.
TEST(BoneSocketWrite, ASocketUnderAContainerRootFollowsTheSubmeshBone)
{
    ECS::World world(nullptr);
    const BoneSocket socket = HandSocketWithOffsets();
    const ContainerCharacter container = AddContainerCharacter(world, socket);
    SocketFrameSystems systems;
    systems.Update(world);

    ASSERT_EQ(StateOf(world, container.Socket), BoneSocketState::Attached);
    ExpectMatrixNear(WorldOf(world, container.Socket), ExpectedContainerSocketWorld(world, container, socket), 1e-4f);
}

// A socket under a container root is not below the submesh. A new runtime on the submesh still reaches the socket
// through its skinned entity, and the watch moves to the new runtime.
TEST(BoneSocketResolve, ANewRuntimeOnTheSubmeshOfAContainerRootMovesTheWatch)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const ContainerCharacter container = AddContainerCharacter(world, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, container.Socket), BoneSocketState::Attached);
    ASSERT_EQ(WatchedBonesOf(container.Submesh), std::vector<uint32>{kHand});

    Character renewed = container.Submesh;
    renewed.RuntimeId = SkeletonStore::Instance().CreateRuntime(renewed.SkeletonId);
    world.GetComponentForWrite<Components::SkeletonRef>(renewed.Entity)->runtimeId = renewed.RuntimeId;
    ResolveFrame(world, system);
    EXPECT_EQ(WatchedBonesOf(renewed), std::vector<uint32>{kHand});
    EXPECT_TRUE(WatchedBonesOf(container.Submesh).empty());
}

// The first SkeletonRef holder of an Animator root's pose subtree is the character of a socket under the root. A
// SkeletonRef added to a child of the root comes first, so the socket takes it. Each entity has an archetype of its
// own, so no column write of a neighbor in a chunk reaches the socket.
TEST(BoneSocketResolve, ASkeletonRefAddedNearerTheAnimatorRootGivesTheSocketTheNewHolder)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Components::Animator{});
    const ECS::EntityHandle between = world.CreateEntity();
    world.AddComponentImmediate(between, Components::Parent{root});
    world.AddComponentImmediate(between, Components::Transform{});
    const Character deeper = AddCharacter(world);
    world.AddComponentImmediate(deeper.Entity, Components::Parent{between});
    const ECS::EntityHandle nearer = world.CreateEntity();
    world.AddComponentImmediate(nearer, Components::Parent{root});
    world.AddComponentImmediate(nearer, Components::MakeName("Nearer"));
    world.AddComponentImmediate(nearer, Components::Transform{});
    const ECS::EntityHandle socket = AddSocket(world, root, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    ASSERT_EQ(WatchedBonesOf(deeper), std::vector<uint32>{kHand});

    Character holder;
    holder.Entity = nearer;
    holder.SkeletonId = MakeArmSkeleton();
    holder.RuntimeId = SkeletonStore::Instance().CreateRuntime(holder.SkeletonId);
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = holder.SkeletonId;
    skeletonRef.runtimeId = holder.RuntimeId;
    world.AddComponentImmediate(nearer, skeletonRef);
    ResolveFrame(world, system);
    EXPECT_EQ(WatchedBonesOf(holder), std::vector<uint32>{kHand});
    EXPECT_TRUE(WatchedBonesOf(deeper).empty());
}

// The pose subtree of an Animator root goes through a nested Animator that has no SkeletonRef. A SkeletonRef added under
// the nested Animator comes before a holder deeper in the subtree, so the socket under the outer root takes it.
TEST(BoneSocketResolve, ASkeletonRefAddedUnderANestedAnimatorGivesTheOuterSocketTheNewHolder)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Components::Animator{});
    const ECS::EntityHandle nested = world.CreateEntity();
    world.AddComponentImmediate(nested, Components::Parent{root});
    world.AddComponentImmediate(nested, Components::Animator{});
    const ECS::EntityHandle first = world.CreateEntity();
    world.AddComponentImmediate(first, Components::Parent{root});
    world.AddComponentImmediate(first, Components::Transform{});
    const ECS::EntityHandle second = world.CreateEntity();
    world.AddComponentImmediate(second, Components::Parent{first});
    world.AddComponentImmediate(second, Components::MakeName("Between"));
    const Character deeper = AddCharacter(world);
    world.AddComponentImmediate(deeper.Entity, Components::Parent{second});
    const ECS::EntityHandle added = world.CreateEntity();
    world.AddComponentImmediate(added, Components::Parent{nested});
    world.AddComponentImmediate(added, Components::MakeName("Added"));
    world.AddComponentImmediate(added, Components::Transform{});
    const ECS::EntityHandle socket = AddSocket(world, root, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    ASSERT_EQ(WatchedBonesOf(deeper), std::vector<uint32>{kHand});

    Character holder;
    holder.Entity = added;
    holder.SkeletonId = MakeArmSkeleton();
    holder.RuntimeId = SkeletonStore::Instance().CreateRuntime(holder.SkeletonId);
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = holder.SkeletonId;
    skeletonRef.runtimeId = holder.RuntimeId;
    world.AddComponentImmediate(added, skeletonRef);
    ResolveFrame(world, system);
    EXPECT_EQ(WatchedBonesOf(holder), std::vector<uint32>{kHand});
    EXPECT_TRUE(WatchedBonesOf(deeper).empty());
}

// A move of the submesh under its container root moves the socket, though the bone stays still.
TEST(BoneSocketWrite, ASubmeshMoveUnderAStillBoneMovesTheSocket)
{
    ECS::World world(nullptr);
    const BoneSocket socket = HandSocketWithOffsets();
    const ContainerCharacter container = AddContainerCharacter(world, socket);
    SocketFrameSystems systems;
    systems.Update(world);
    systems.Update(world);

    *world.GetComponentForWrite<Transform>(container.Submesh.Entity) =
        Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.0f, -0.4f, 0.6f}),
                           Mathematics::Quaternion::FromAxisAngle({1.0f, 0.0f, 0.0f}, 0.5f), {1.0f, 1.0f, 1.0f});
    systems.Update(world);
    ASSERT_EQ(RuntimeOf(container.Submesh).WatchedFrame, 0u) << "premise: the bone stays at its bind frame";
    ExpectMatrixNear(WorldOf(world, container.Socket), ExpectedContainerSocketWorld(world, container, socket), 1e-4f);
}

// A Parent write that puts the submesh under a new entity inside the container moves the socket in that update, and a
// later move of the new entity under a still bone moves it again.
TEST(BoneSocketWrite, AReparentInsideTheContainerMovesTheSocket)
{
    ECS::World world(nullptr);
    const BoneSocket socket = HandSocketWithOffsets();
    const ContainerCharacter container = AddContainerCharacter(world, socket);
    SocketFrameSystems systems;
    systems.Update(world);
    systems.Update(world);

    const ECS::EntityHandle between = world.CreateEntity();
    world.AddComponentImmediate(between, Components::Parent{container.Root});
    world.AddComponentImmediate(between,
                                Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.3f, 0.0f, -0.2f}),
                                                   Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 0.6f),
                                                   {1.0f, 1.0f, 1.0f}));
    world.GetComponentForWrite<Components::Parent>(container.Submesh.Entity)->Entity = between;
    const Matrix4x4 frame =
        Animation::SocketFrame(RuntimeOf(container.Submesh).WatchedBoneInMesh[0], false) * OffsetsOf(socket);
    systems.Update(world);
    ExpectMatrixNear(WorldOf(world, container.Socket),
                     LocalOf(world, container.Root) * LocalOf(world, between) *
                         LocalOf(world, container.Submesh.Entity) * frame,
                     1e-4f);

    *world.GetComponentForWrite<Transform>(between) =
        Transform::FromTRS(Mathematics::WorldPosition::FromVector3({-0.1f, 0.4f, 0.0f}),
                           Mathematics::Quaternion::FromAxisAngle({1.0f, 0.0f, 0.0f}, 0.2f), {1.0f, 1.0f, 1.0f});
    systems.Update(world);
    ASSERT_EQ(RuntimeOf(container.Submesh).WatchedFrame, 0u) << "premise: the bone stays at its bind frame";
    ExpectMatrixNear(WorldOf(world, container.Socket),
                     LocalOf(world, container.Root) * LocalOf(world, between) *
                         LocalOf(world, container.Submesh.Entity) * frame,
                     1e-4f);
}

// A socket under a child of the skinned entity follows the bone through the child's local when the child moves.
TEST(BoneSocketWrite, ASocketUnderAChildOfTheCharacterFollowsAMoveOfTheChild)
{
    ECS::World world(nullptr);
    const BoneSocket socket = HandSocketWithOffsets();
    const Character body = AddCharacter(world);
    const ECS::EntityHandle child = world.CreateEntity();
    world.AddComponentImmediate(child, Components::Parent{body.Entity});
    world.AddComponentImmediate(child, Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.2f, 0.1f, 0.0f}),
                                                          Mathematics::Quaternion::FromAxisAngle({0.0f, 0.0f, 1.0f}, 0.3f),
                                                          {1.0f, 1.0f, 1.0f}));
    const ECS::EntityHandle socketEntity = AddSocket(world, child, socket);
    world.AddComponentImmediate(socketEntity, Transform{});
    SocketFrameSystems systems;
    systems.Update(world);
    systems.Update(world);

    *world.GetComponentForWrite<Transform>(child) =
        Transform::FromTRS(Mathematics::WorldPosition::FromVector3({-0.3f, 0.5f, 0.1f}),
                           Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 0.7f), {1.0f, 1.0f, 1.0f});
    systems.Update(world);
    ASSERT_EQ(StateOf(world, socketEntity), BoneSocketState::Attached);
    ASSERT_EQ(RuntimeOf(body).WatchedFrame, 0u) << "premise: the bone stays at its bind frame";
    const Matrix4x4 bone = RuntimeOf(body).WatchedBoneInMesh[0];
    ExpectMatrixNear(LocalOf(world, socketEntity),
                     Mathematics::Inverse(LocalOf(world, child)) * Animation::SocketFrame(bone, false) * OffsetsOf(socket),
                     1e-4f);
}

namespace
{

// A SkeletonRef that names `character`'s runtime and the instance root `owner`, as the factory writes on a part.
Components::SkeletonRef PartRefOf(const Character& character, ECS::EntityHandle owner)
{
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = character.SkeletonId;
    skeletonRef.runtimeId = character.RuntimeId;
    skeletonRef.ownerMode = Components::SkeletonInstanceOwner::Entity;
    skeletonRef.instanceOwner = owner;
    return skeletonRef;
}

ECS::EntityHandle AddPart(ECS::World& world, const Character& root, ECS::EntityHandle parent, const Transform& local)
{
    const ECS::EntityHandle part = world.CreateEntity();
    world.AddComponentImmediate(part, Components::Parent{parent});
    world.AddComponentImmediate(part, local);
    world.AddComponentImmediate(part, PartRefOf(root, root.Entity));
    return part;
}

} // namespace

// On an FBX character the factory makes the node helpers before the meshes. A socket under the root composes in the
// space of the skinned mesh, under the helper of the mesh's node, and not in the space of a null listed first.
TEST(BoneSocketWrite, ASocketOnAnFbxCharacterWithANullBeforeTheMeshComposesInTheMeshSpace)
{
    ECS::World world(nullptr);
    const Character root = AddCharacter(world);
    world.AddComponentImmediate(root.Entity, Components::Animator{});
    world.AddComponentImmediate(root.Entity, Transform{});
    AddPart(world, root, root.Entity,
            Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.5f, 0.0f, 0.0f}),
                               Mathematics::Quaternion::FromAxisAngle({0.0f, 0.0f, 1.0f}, 0.7f), {1.0f, 1.0f, 1.0f}));
    const ECS::EntityHandle meshNode =
        AddPart(world, root, root.Entity,
                Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.0f, 0.4f, 0.3f}),
                                   Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 0.5f), {1.0f, 1.0f, 1.0f}));
    const ECS::EntityHandle mesh = AddPart(world, root, meshNode, Transform{});
    Components::SkinnedMeshRenderer skinned{};
    skinned.skeletonId = root.SkeletonId;
    world.AddComponentImmediate(mesh, skinned);
    const ECS::EntityHandle socket = AddSocket(world, root.Entity, SocketOnBone("Hand_R"));
    world.AddComponentImmediate(socket, Transform{});
    SocketFrameSystems systems;
    systems.Update(world);

    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    ASSERT_EQ(RuntimeOf(root).WatchedFrame, 0u) << "premise: no producer copied a pose";
    const Matrix4x4 bone = RuntimeOf(root).WatchedBoneInMesh[0];
    ExpectMatrixNear(LocalOf(world, socket),
                     LocalOf(world, meshNode) * LocalOf(world, mesh) * Animation::SocketFrame(bone, false), 1e-5f);
}

// A character root with no Parent, destroyed on its own, keeps its skinned mesh and its runtime alive. The SkeletonRef
// remove window names the root, and the socket under it has no character.
TEST(BoneSocketResolve, ACharacterRootDestroyedAloneLeavesItsSocketWithNoCharacter)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const Character root = AddCharacter(world);
    const ECS::EntityHandle mesh = AddPart(world, root, root.Entity, Transform{});
    Components::SkinnedMeshRenderer skinned{};
    skinned.skeletonId = root.SkeletonId;
    world.AddComponentImmediate(mesh, skinned);
    const ECS::EntityHandle socket = AddSocket(world, root.Entity, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);

    world.DestroyEntityImmediate(root.Entity);
    ResolveFrame(world, system);
    EXPECT_EQ(StateOf(world, socket), BoneSocketState::NoCharacter);
}

// A socket under an Animator root resolves through the first SkeletonRef holder of the root's pose subtree. That holder
// is destroyed on its own while its runtime and the root stay alive, so the socket takes the next holder.
TEST(BoneSocketResolve, AHolderDestroyedAloneUnderAnAnimatorRootGivesTheSocketTheNextHolder)
{
    ECS::World world;
    RecordWindowsAsTheEngineWorldDoes(world);
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Components::Animator{});
    Character destroyed;
    destroyed.SkeletonId = MakeArmSkeleton();
    destroyed.RuntimeId = SkeletonStore::Instance().CreateRuntime(destroyed.SkeletonId);
    destroyed.Entity = world.CreateEntity();
    world.AddComponentImmediate(destroyed.Entity, Components::Parent{root});
    world.AddComponentImmediate(destroyed.Entity, Transform{});
    world.AddComponentImmediate(destroyed.Entity, PartRefOf(destroyed, root));
    const ECS::EntityHandle between = world.CreateEntity();
    world.AddComponentImmediate(between, Components::Parent{root});
    const Character next = AddCharacter(world);
    world.AddComponentImmediate(next.Entity, Components::Parent{between});
    const ECS::EntityHandle socket = AddSocket(world, root, SocketOnBone("Hand_R"));
    BoneSocketResolveSystem system(std::make_shared<BoneSocketResolutions>());
    ResolveFrame(world, system);
    ResolveFrame(world, system);
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    ASSERT_EQ(WatchedBonesOf(destroyed), std::vector<uint32>{kHand});

    world.DestroyEntityImmediate(destroyed.Entity);
    ResolveFrame(world, system);
    EXPECT_EQ(WatchedBonesOf(next), std::vector<uint32>{kHand});
    EXPECT_TRUE(WatchedBonesOf(destroyed).empty());
}

// A character that carries a graph Animator and a playing AnimatorRef is posed by the graph alone: the graph clears
// the clip, so the clip sampler does not copy the watched bone a second time.
TEST(BoneSocketWatchCopy, OneProducerCopiesACharacterThatCarriesAGraphAndAClip)
{
    auto& graphs = Animation::AnimationGraphStore::Instance();
    graphs.ClearForTest();
    ECS::World world(nullptr);
    const Character character = AddWatchedClipCharacter(world, RegisterArmClip(2.0f, 1.2f), 0.5f);
    auto node = std::make_unique<Animation::ClipPlayerNode>();
    node->SetClip(MakeArmClip(1.0f, 0.3f));
    auto player = std::make_unique<Animation::AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphs.Create(std::move(player));
    animator.graphPaused = true;
    world.AddComponentImmediate(character.Entity, animator);

    BoneSocketResolveSystem resolve(std::make_shared<BoneSocketResolutions>());
    Engine::Renderer::AnimationGraphSystem graph(nullptr);
    Engine::Renderer::AnimationSystem clips(nullptr);
    resolve.Update(world, 0.0f);
    graph.Update(world, 0.0f);
    clips.Update(world, 0.0f);

    EXPECT_EQ(RuntimeOf(character).WatchedFrame, 1u) << "more than one producer copied the watched bone";
    ExpectWatchedFrameIsThePaletteRow(character);
    graphs.ClearForTest();
}

// In the engine's schedule the socket write runs after every producer of a pose and every other writer of Transform
// before the hierarchy, and before the hierarchy, in a wave of its own among the systems that read or write
// Transform or WorldTransform.
TEST(BoneSocketWrite, TheSocketWriteSharesItsWaveWithNoTransformReaderOrWriter)
{
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddRenderingSystemsToSchedule(builder, nullptr);
    ECS::SystemManager manager;
    builder.BuildAndRegisterWithWaves(manager);

    const auto [socketWave, members] = WaveMembers(manager, "BoneSocket");
    ASSERT_NE(socketWave, ~size_t{0});
    for (const char* producer :
         {"TimelinePlayback", "AnimationGraph", "Animation", "ValueCurve", "HumanoidRetarget", "SkyEnvironment",
          "GamepadCameraController"})
        EXPECT_GT(socketWave, WaveMembers(manager, producer).first) << producer;
    EXPECT_LT(socketWave, WaveMembers(manager, "TransformHierarchy").first);

    EXPECT_EQ(members, std::vector<std::string>{"BoneSocket"});
}

namespace
{

// A skinned character model of the arm skeleton with a body and a head and no embedded clip: the shape of a game
// character whose clips live in other files.
SharedPtr<ModelAsset> MakeCharacterModelWithNoClip()
{
    auto model = MakeShared<ModelAsset>(GUID::Generate(), std::filesystem::path("Knight.fbx"));
    Vector<Mesh> meshes;
    for (const char* name : {"SM_Body", "SM_Head"})
    {
        Mesh mesh;
        mesh.Name = name;
        mesh.Vertices.resize(3);
        mesh.Indices = {0u, 1u, 2u};
        mesh.Skinned = true;
        mesh.Joints0.resize(mesh.Vertices.size() * 4);
        mesh.Weights0.resize(mesh.Vertices.size() * 4);
        meshes.push_back(std::move(mesh));
    }
    model->SetMeshesForTest(std::move(meshes));
    model->SetSkeletonIdForTest(MakeArmSkeleton());
    return model;
}

// A model spawned through the model entity factory, as a game spawns it: its root and its first skinned submesh.
struct SpawnedCharacter
{
    ECS::EntityHandle Root;
    Character Body;
};

SpawnedCharacter SpawnCharacter(ECS::World& world, Engine::Renderer::RenderServices& services, const ModelAsset& model)
{
    const Engine::Renderer::ModelEntityResult result =
        Engine::Renderer::ModelEntityFactory::CreateFromModel(services, world, model, model.GetGUID(), "Knight");
    SpawnedCharacter spawned;
    spawned.Root = result.rootEntity;
    if (result.submeshEntities.empty())
        return spawned;
    spawned.Body.Entity = result.submeshEntities.front();
    if (const auto* skeletonRef = world.GetComponent<Components::SkeletonRef>(spawned.Body.Entity))
    {
        spawned.Body.SkeletonId = skeletonRef->skeletonId;
        spawned.Body.RuntimeId = skeletonRef->runtimeId;
    }
    return spawned;
}

ECS::EntityHandle AddPlacedHandSocket(ECS::World& world, ECS::EntityHandle parent)
{
    const ECS::EntityHandle socket = AddSocket(world, parent, SocketOnBone("Hand_R"));
    world.AddComponentImmediate(socket, Transform{});
    return socket;
}

} // namespace

// A socket under the root of a skinned character spawned from a model with no embedded clip follows the hand at the
// frame that the body draws before any clip.
TEST(BoneSocketWrite, ASocketOnACharacterModelWithNoClipFollowsTheHand)
{
    Engine::Renderer::RenderServices services;
    ECS::World world(nullptr);
    const SharedPtr<ModelAsset> model = MakeCharacterModelWithNoClip();
    const SpawnedCharacter knight = SpawnCharacter(world, services, *model);
    ASSERT_NE(knight.Body.RuntimeId, 0u) << "premise: the factory gave the body a skeleton runtime";
    ASSERT_NE(knight.Root, knight.Body.Entity) << "premise: a model with two submeshes spawns a container root";
    EXPECT_EQ(world.GetComponent<Components::Animator>(knight.Root), nullptr) << "premise: a model with no clip";
    const ECS::EntityHandle socket = AddPlacedHandSocket(world, knight.Root);
    SocketFrameSystems systems;
    systems.Update(world);

    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    ASSERT_EQ(RuntimeOf(knight.Body).WatchedFrame, 0u) << "premise: no producer copied a pose";
    ExpectMatrixNear(LocalOf(world, socket), Matrix4x4::FromBasis(Mathematics::Matrix3x3::Identity(), {0.0f, 3.0f, 0.0f}),
                     1e-5f);
}

// An Animator that a game adds at run time to that character, with a clip of another asset, moves the socket with the
// animated hand.
TEST_F(BoneSocketSlotTests, ASocketFollowsTheHandOfAClipFromAnotherAssetOnAnAddedAnimator)
{
    Engine::Renderer::RenderServices services;
    ECS::World world(nullptr);
    const SharedPtr<ModelAsset> model = MakeCharacterModelWithNoClip();
    const SpawnedCharacter knight = SpawnCharacter(world, services, *model);
    const ECS::EntityHandle socket = AddPlacedHandSocket(world, knight.Root);
    SocketFrameSystems systems;
    systems.Update(world);

    const SharedPtr<AnimationClip> clip = MakeArmClip(2.0f, 0.6f);
    const uint32 clipIndex = Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
    Components::Animator animator{};
    animator.PlayState(clip->GetGUID());
    world.AddComponentImmediate(knight.Root, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    systems.Update(world);

    ASSERT_EQ(world.GetComponent<Components::AnimatorRef>(knight.Body.Entity)->ClipIndex, clipIndex)
        << "premise: the added Animator plays its clip on the body";
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_NE(RuntimeOf(knight.Body).WatchedFrame, 0u) << "no producer copied the hand";
    ExpectTranslation(LocalOf(world, socket), -std::sin(0.6f), 1.0f + std::cos(0.6f), 0.0f);
}

// A socket under a character root that has no character yet attaches when the character's model is spawned under
// that root.
TEST(BoneSocketWrite, ASocketWithNoCharacterAttachesWhenTheCharacterAppearsUnderItsRoot)
{
    Engine::Renderer::RenderServices services;
    ECS::World world(nullptr);
    const ECS::EntityHandle hero = world.CreateEntity();
    world.AddComponentImmediate(hero, Components::Animator{});
    world.AddComponentImmediate(hero, Transform{});
    const ECS::EntityHandle socket = AddPlacedHandSocket(world, hero);
    SocketFrameSystems systems;
    systems.Update(world);
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::NoCharacter) << "premise: the root has no character yet";

    const SharedPtr<ModelAsset> model = MakeCharacterModelWithNoClip();
    const SpawnedCharacter knight = SpawnCharacter(world, services, *model);
    world.AddComponentImmediate(knight.Root, Components::Parent{hero});
    systems.Update(world);

    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_EQ(WatchedBonesOf(knight.Body), std::vector<uint32>{kHand});
    ExpectMatrixNear(LocalOf(world, socket), Matrix4x4::FromBasis(Mathematics::Matrix3x3::Identity(), {0.0f, 3.0f, 0.0f}),
                     1e-5f);
}

// A socket under a plain wrapper that holds a character model beside it has no character. An Animator that a game adds
// to the wrapper makes the wrapper the character's root, and the socket attaches. The world records the Animator
// windows, as the engine's world does, and the frame boundary swaps them.
TEST(BoneSocketWrite, ASocketUnderAWrapperAttachesWhenAnAnimatorIsAddedToTheWrapper)
{
    Engine::Renderer::RenderServices services;
    ECS::World world(nullptr);
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const ECS::EntityHandle wrapper = world.CreateEntity();
    world.AddComponentImmediate(wrapper, Transform{});
    const ECS::EntityHandle socket = AddPlacedHandSocket(world, wrapper);
    const SharedPtr<ModelAsset> model = MakeCharacterModelWithNoClip();
    const SpawnedCharacter knight = SpawnCharacter(world, services, *model);
    world.AddComponentImmediate(knight.Root, Components::Parent{wrapper});
    SocketFrameSystems systems;
    world.SwapLifecycleEvents();
    systems.Update(world);
    systems.Update(world);
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::NoCharacter) << "premise: the wrapper is no character";

    world.AddComponentImmediate(wrapper, Components::Animator{});
    world.SwapLifecycleEvents();
    systems.Update(world);

    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_EQ(WatchedBonesOf(knight.Body), std::vector<uint32>{kHand});
}

// An Animator added to the wrapper in the frame that removes another Animator leaves the count of Animators equal. The
// add window still names it, so the socket attaches.
TEST(BoneSocketWrite, ASocketUnderAWrapperAttachesWhenAnAnimatorIsAddedAsAnotherIsRemoved)
{
    Engine::Renderer::RenderServices services;
    ECS::World world(nullptr);
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const ECS::EntityHandle wrapper = world.CreateEntity();
    world.AddComponentImmediate(wrapper, Transform{});
    const ECS::EntityHandle socket = AddPlacedHandSocket(world, wrapper);
    const SharedPtr<ModelAsset> model = MakeCharacterModelWithNoClip();
    const SpawnedCharacter knight = SpawnCharacter(world, services, *model);
    world.AddComponentImmediate(knight.Root, Components::Parent{wrapper});
    const ECS::EntityHandle elsewhere = world.CreateEntity();
    world.AddComponentImmediate(elsewhere, Components::Animator{});
    SocketFrameSystems systems;
    world.SwapLifecycleEvents();
    systems.Update(world);
    systems.Update(world);
    ASSERT_EQ(StateOf(world, socket), BoneSocketState::NoCharacter) << "premise: the wrapper is no character";

    world.RemoveComponentImmediate<Components::Animator>(elsewhere);
    world.AddComponentImmediate(wrapper, Components::Animator{});
    world.SwapLifecycleEvents();
    systems.Update(world);

    ASSERT_EQ(StateOf(world, socket), BoneSocketState::Attached);
    EXPECT_EQ(WatchedBonesOf(knight.Body), std::vector<uint32>{kHand});
}

namespace
{

using Engine::Renderer::HeldItemChange;
using Engine::Renderer::WatchedBoneQuery;

// A sword on a table, turned about Y, with a flame entity 0.3 m above its origin: an item with a child.
struct LooseItem
{
    ECS::EntityHandle Item;
    ECS::EntityHandle Flame;
};

LooseItem AddLooseItem(ECS::World& world)
{
    LooseItem loose;
    loose.Item = world.CreateEntity();
    world.AddComponentImmediate(loose.Item,
                                Transform::FromTRS(Mathematics::WorldPosition::FromVector3({1.0f, 0.8f, -2.0f}),
                                                   Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 1.1f),
                                                   {1.0f, 1.0f, 1.0f}));
    loose.Flame = world.CreateEntity();
    world.AddComponentImmediate(loose.Flame, Components::Parent{loose.Item});
    world.AddComponentImmediate(loose.Flame,
                                Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.0f, 0.3f, 0.0f}),
                                                   Mathematics::Quaternion{}, {1.0f, 1.0f, 1.0f}));
    return loose;
}

// The sword's place and turn in the hand.
Transform GripPose()
{
    return Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.0f, 0.05f, 0.12f}),
                              Mathematics::Quaternion::FromAxisAngle({1.0f, 0.0f, 0.0f}, 0.3f), {1.0f, 1.0f, 1.0f});
}

Matrix4x4 MatrixOf(const Transform& local)
{
    return local.ToMatrix4x4(local.GetPosition() - Mathematics::WorldPosition{});
}

bool HasHistoryCut(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetComponent<Components::TransformHistoryCut>(entity) != nullptr;
}

ECS::EntityHandle ParentOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    return parent ? parent->Entity : ECS::EntityHandle{};
}

} // namespace

// A hold into an Attached socket puts the item and its child in the hand in the call, so a reader after the transform
// hierarchy (the post-simulation hook, extraction) sees them there in that frame, and it cuts their history.
TEST(BoneSocketHold, AHoldIntoAnAttachedSocketPlacesTheItemAndItsChildInTheCall)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, HandSocketWithOffsets());
    const LooseItem sword = AddLooseItem(world);
    SocketFrameSystems systems;
    systems.Update(world);
    ASSERT_EQ(StateOf(world, held.Socket), BoneSocketState::Attached) << "premise: the socket follows the hand";

    const Transform grip = GripPose();
    BoneSocketState state = BoneSocketState::Pending;
    ASSERT_EQ(Engine::Renderer::HoldInBoneSocket(world, sword.Item, held.Socket, grip, state), HeldItemChange::Applied);

    EXPECT_EQ(state, BoneSocketState::Attached);
    EXPECT_EQ(ParentOf(world, sword.Item), held.Socket);
    const Matrix4x4 inHand = WorldOf(world, held.Socket) * MatrixOf(grip);
    ExpectMatrixNear(WorldOf(world, sword.Item), inHand, 1e-4f);
    ExpectMatrixNear(WorldOf(world, sword.Flame), inHand * LocalOf(world, sword.Flame), 1e-4f);
    EXPECT_TRUE(HasHistoryCut(world, sword.Item));
    EXPECT_TRUE(HasHistoryCut(world, sword.Flame));
}

// A hold into a socket that no resolve pass has attached yet (added in this frame) is done in the call and reports the
// socket's state, so a later call in the frame sees the item where the hold put it; the socket takes its bone at the
// next update.
TEST(BoneSocketHold, AHoldIntoASocketThatIsNotAttachedIsDoneInTheCallAndReportsItsState)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, HandSocketWithOffsets());
    const LooseItem sword = AddLooseItem(world);
    SocketFrameSystems systems;
    systems.Update(world);
    const ECS::EntityHandle spine = AddSocket(world, held.Body.Entity, SocketOnBone("Spine"));
    world.AddComponentImmediate(spine, Transform{});

    const Transform grip = GripPose();
    BoneSocketState state = BoneSocketState::Attached;
    ASSERT_EQ(Engine::Renderer::HoldInBoneSocket(world, sword.Item, spine, grip, state), HeldItemChange::Applied);
    EXPECT_EQ(state, BoneSocketState::Pending);
    EXPECT_EQ(ParentOf(world, sword.Item), spine);
    EXPECT_TRUE(HasHistoryCut(world, sword.Item));
    EXPECT_TRUE(HasHistoryCut(world, sword.Flame));

    ASSERT_EQ(Engine::Renderer::ReleaseHeldItem(world, sword.Item, {}), HeldItemChange::Applied);
    world.ProcessCommands();
    EXPECT_FALSE(ParentOf(world, sword.Item).IsValid()) << "the release in the same frame stays";

    ASSERT_EQ(Engine::Renderer::HoldInBoneSocket(world, sword.Item, spine, grip, state), HeldItemChange::Applied);
    systems.Update(world);
    ASSERT_EQ(StateOf(world, spine), BoneSocketState::Attached);
    ExpectMatrixNear(WorldOf(world, sword.Item), WorldOf(world, spine) * MatrixOf(grip), 1e-4f);
}

// A release moves the item under its new parent and keeps the world pose it had in the hand; it cuts its history.
TEST(BoneSocketHold, AReleaseKeepsTheWorldPoseOfTheItemUnderTheNewParent)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, HandSocketWithOffsets());
    const ECS::EntityHandle table = world.CreateEntity();
    world.AddComponentImmediate(table, Transform::FromTRS(Mathematics::WorldPosition::FromVector3({-3.0f, 0.7f, 4.0f}),
                                                          Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 2.0f),
                                                          {1.0f, 1.0f, 1.0f}));
    SocketFrameSystems systems;
    systems.Update(world);
    const Matrix4x4 inHand = WorldOf(world, held.Item);

    ASSERT_EQ(Engine::Renderer::ReleaseHeldItem(world, held.Item, table), HeldItemChange::Applied);
    EXPECT_EQ(ParentOf(world, held.Item), table);
    EXPECT_TRUE(HasHistoryCut(world, held.Item));
    systems.Update(world);
    ExpectMatrixNear(WorldOf(world, held.Item), inHand, 1e-4f);
}

// A hold or a release that would put an entity under itself is refused and changes nothing: the character into its
// own socket, an item under its own child, an entity under itself.
TEST(BoneSocketHold, AHoldOrAReleaseThatWouldFormALoopIsRefused)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, HandSocketWithOffsets());
    const LooseItem sword = AddLooseItem(world);
    SocketFrameSystems systems;
    systems.Update(world);

    BoneSocketState state = BoneSocketState::Pending;
    EXPECT_EQ(Engine::Renderer::HoldInBoneSocket(world, held.Body.Entity, held.Socket, GripPose(), state),
              HeldItemChange::Cycle);
    EXPECT_FALSE(ParentOf(world, held.Body.Entity).IsValid());
    EXPECT_EQ(Engine::Renderer::ReleaseHeldItem(world, sword.Item, sword.Flame), HeldItemChange::Cycle);
    EXPECT_FALSE(ParentOf(world, sword.Item).IsValid());
    EXPECT_EQ(Components::SetParent(world, sword.Item, sword.Item, false), Components::SetParentResult::Cycle);
    EXPECT_FALSE(ParentOf(world, sword.Item).IsValid());
}

// Only a bone that a socket of the character watches answers, with the frame of a socket with no offsets on it. Any
// other bone is NotWatched, and a key that names no bone gives the closest key.
TEST(BoneSocketQuery, OnlyAWatchedBoneAnswersWithItsSocketFrameInTheWorld)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, SocketOnBone("Hand_R"));
    SocketFrameSystems systems;
    systems.Update(world);

    Engine::Renderer::BoneWorldPose pose;
    std::vector<std::string> closest;
    ASSERT_EQ(Engine::Renderer::WatchedBoneWorldPose(world, held.Body.Entity, "Hand_R", pose, closest),
              WatchedBoneQuery::Found);
    const Matrix4x4 socketWorld = WorldOf(world, held.Socket);
    EXPECT_NEAR(pose.Position.X, socketWorld[3][0], 1e-4);
    EXPECT_NEAR(pose.Position.Y, socketWorld[3][1], 1e-4);
    EXPECT_NEAR(pose.Position.Z, socketWorld[3][2], 1e-4);
    const glm::mat3 rotation = glm::mat3_cast(pose.Rotation.GetGLM());
    for (int column = 0; column < 3; ++column)
        for (int row = 0; row < 3; ++row)
            EXPECT_NEAR(rotation[column][row], socketWorld[column][row], 1e-4f) << "column " << column << " row " << row;

    EXPECT_EQ(Engine::Renderer::WatchedBoneWorldPose(world, held.Body.Entity, "Spine", pose, closest),
              WatchedBoneQuery::NotWatched);
    EXPECT_EQ(Engine::Renderer::WatchedBoneWorldPose(world, held.Body.Entity, "Hand_L", pose, closest),
              WatchedBoneQuery::NoBone);
    EXPECT_TRUE(closest.empty()) << "the only hand is the other side";
    EXPECT_EQ(Engine::Renderer::WatchedBoneWorldPose(world, held.Body.Entity, "hand_R", pose, closest),
              WatchedBoneQuery::NoBone);
    EXPECT_EQ(closest, std::vector<std::string>{"Hand_R"});
}

// A socket that SetParent moves to another character follows that character: the resolve pass sees the Parent change,
// releases the first character's watch and watches the bone of the second.
TEST(BoneSocketHold, ASocketMovedToAnotherCharacterWithSetParentWatchesThatCharacter)
{
    ECS::World world(nullptr);
    const Character first = AddCharacter(world);
    const Character second = AddCharacter(world);
    const ECS::EntityHandle socket = AddSocket(world, first.Entity, SocketOnBone("Hand_R"));
    SocketFrameSystems systems;
    systems.Update(world);
    ASSERT_EQ(WatchedBonesOf(first), std::vector<uint32>{kHand}) << "premise: the first character watches the hand";

    ASSERT_EQ(Components::SetParent(world, socket, second.Entity, false), Components::SetParentResult::Set);
    systems.Update(world);
    EXPECT_TRUE(WatchedBonesOf(first).empty());
    EXPECT_EQ(WatchedBonesOf(second), std::vector<uint32>{kHand});
}

// A parent whose chain does not reach a root within the depth limit is refused, so a loop through a chain of any depth
// cannot be made.
TEST(BoneSocketHold, ASetParentUnderAChainDeeperThanTheLimitIsRefused)
{
    ECS::World world(nullptr);
    std::vector<ECS::EntityHandle> chain{world.CreateEntity()};
    for (size_t i = 1; i < Components::kMaxHierarchyDepth + 10; ++i)
    {
        chain.push_back(world.CreateEntity());
        world.AddComponentImmediate(chain.back(), Components::Parent{chain[i - 1]});
    }
    const ECS::EntityHandle loose = world.CreateEntity();

    EXPECT_EQ(Components::SetParent(world, chain.front(), chain.back(), false), Components::SetParentResult::TooDeep);
    EXPECT_FALSE(ParentOf(world, chain.front()).IsValid());
    EXPECT_EQ(Components::SetParent(world, loose, chain.back(), false), Components::SetParentResult::TooDeep);
    EXPECT_EQ(Components::SetParent(world, loose, chain[Components::kMaxHierarchyDepth - 1], false),
              Components::SetParentResult::Set);
}

// A release keeps the world pose of the item's current Transform: a grip edited in the same frame is not lost.
TEST(BoneSocketHold, AReleaseKeepsAnEditOfTheItemInTheSameFrame)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, HandSocketWithOffsets());
    SocketFrameSystems systems;
    systems.Update(world);
    const Transform moved = Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.0f, 0.2f, 0.5f}),
                                               Mathematics::Quaternion{}, {1.0f, 1.0f, 1.0f});
    world.AddComponentImmediate(held.Item, moved);
    const Matrix4x4 expected = WorldOf(world, held.Socket) * MatrixOf(moved);

    ASSERT_EQ(Engine::Renderer::ReleaseHeldItem(world, held.Item, {}), HeldItemChange::Applied);
    ExpectMatrixNear(WorldOf(world, held.Item), expected, 1e-4f);
    systems.Update(world);
    ExpectMatrixNear(WorldOf(world, held.Item), expected, 1e-4f);
}

// A socket entity is not an item: a hold or a release of one is refused and moves nothing.
TEST(BoneSocketHold, AHoldOrAReleaseOfASocketEntityIsRefused)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, HandSocketWithOffsets());
    SocketFrameSystems systems;
    systems.Update(world);
    const ECS::EntityHandle spine = AddSocket(world, held.Body.Entity, SocketOnBone("Spine"));

    BoneSocketState state = BoneSocketState::Pending;
    EXPECT_EQ(Engine::Renderer::HoldInBoneSocket(world, spine, held.Socket, GripPose(), state),
              HeldItemChange::ItemIsASocket);
    EXPECT_EQ(ParentOf(world, spine), held.Body.Entity);
    EXPECT_EQ(Engine::Renderer::ReleaseHeldItem(world, held.Socket, {}), HeldItemChange::ItemIsASocket);
    EXPECT_EQ(ParentOf(world, held.Socket), held.Body.Entity);
}

// A query after the character's SkeletonRef names another skeleton, before a resolve pass, is NotWatched: the watched
// bone indices belong to the old skeleton.
TEST(BoneSocketQuery, AQueryAfterTheSkeletonChangedIsNotWatched)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, SocketOnBone("Hand_R"));
    SocketFrameSystems systems;
    systems.Update(world);
    world.GetComponentForWrite<Components::SkeletonRef>(held.Body.Entity)->skeletonId = MakeArmSkeleton();

    Engine::Renderer::BoneWorldPose pose;
    std::vector<std::string> closest;
    EXPECT_EQ(Engine::Renderer::WatchedBoneWorldPose(world, held.Body.Entity, "Hand_R", pose, closest),
              WatchedBoneQuery::NotWatched);
}

// The root of a model with several meshes answers the bone of its submesh: the frame of a socket with no offsets on it.
TEST(BoneSocketQuery, AModelRootAnswersTheWatchedBoneOfItsSubmesh)
{
    ECS::World world(nullptr);
    const BoneSocket socket = SocketOnBone("Hand_R");
    const ContainerCharacter container = AddContainerCharacter(world, socket);
    SocketFrameSystems systems;
    systems.Update(world);
    ASSERT_EQ(StateOf(world, container.Socket), BoneSocketState::Attached);

    Engine::Renderer::BoneWorldPose pose;
    std::vector<std::string> closest;
    ASSERT_EQ(Engine::Renderer::WatchedBoneWorldPose(world, container.Root, "Hand_R", pose, closest),
              WatchedBoneQuery::Found);
    const Matrix4x4 socketWorld = WorldOf(world, container.Socket);
    EXPECT_NEAR(pose.Position.X, socketWorld[3][0], 1e-4);
    EXPECT_NEAR(pose.Position.Y, socketWorld[3][1], 1e-4);
    EXPECT_NEAR(pose.Position.Z, socketWorld[3][2], 1e-4);
}

// A held item that carries a socket of its own (a shield with a strap socket) gives that socket the holder as its
// character: the socket attaches to the holder's bone while the item is held, and finds no character after the drop.
TEST(BoneSocketHold, AHeldItemThatCarriesASocketGivesItTheHolder)
{
    ECS::World world(nullptr);
    const HeldItem held = AddHeldItem(world, RegisterArmClip(2.0f, 0.6f), 0.25f, HandSocketWithOffsets());
    const LooseItem shield = AddLooseItem(world);
    const ECS::EntityHandle strap = AddSocket(world, shield.Item, SocketOnBone("Spine"));
    world.AddComponentImmediate(strap, Transform{});
    SocketFrameSystems systems;
    systems.Update(world);
    ASSERT_EQ(StateOf(world, strap), BoneSocketState::NoCharacter) << "premise: the shield on the table has no holder";

    BoneSocketState state = BoneSocketState::Pending;
    ASSERT_EQ(Engine::Renderer::HoldInBoneSocket(world, shield.Item, held.Socket, GripPose(), state),
              HeldItemChange::Applied);
    systems.Update(world);
    EXPECT_EQ(StateOf(world, strap), BoneSocketState::Attached);
    EXPECT_EQ(WatchedBonesOf(held.Body), (std::vector<uint32>{1u, kHand}));

    ASSERT_EQ(Engine::Renderer::ReleaseHeldItem(world, shield.Item, {}), HeldItemChange::Applied);
    systems.Update(world);
    EXPECT_EQ(StateOf(world, strap), BoneSocketState::NoCharacter);
    EXPECT_EQ(WatchedBonesOf(held.Body), std::vector<uint32>{kHand});
}

// Two worlds built alike hold equal entity handles. A query on the root of the world whose sockets no resolve pass
// watched is NotWatched: the other world's runtime, whose frame space has an equal handle, does not answer it.
TEST(BoneSocketQuery, AModelRootIsNotAnsweredByAnotherWorldsRuntime)
{
    ECS::World resolved(nullptr);
    ECS::World other(nullptr);
    const BoneSocket socket = SocketOnBone("Hand_R");
    const ContainerCharacter watched = AddContainerCharacter(resolved, socket);
    const ContainerCharacter unwatched = AddContainerCharacter(other, socket);
    ASSERT_EQ(watched.Root, unwatched.Root) << "premise: the two worlds hold equal handles";
    ASSERT_EQ(watched.Submesh.Entity, unwatched.Submesh.Entity) << "premise: the two worlds hold equal handles";
    SocketFrameSystems systems;
    systems.Update(resolved);
    ASSERT_EQ(StateOf(resolved, watched.Socket), BoneSocketState::Attached);

    Engine::Renderer::BoneWorldPose pose;
    std::vector<std::string> closest;
    EXPECT_EQ(Engine::Renderer::WatchedBoneWorldPose(other, unwatched.Root, "Hand_R", pose, closest),
              WatchedBoneQuery::NotWatched);
    EXPECT_EQ(Engine::Renderer::WatchedBoneWorldPose(resolved, watched.Root, "Hand_R", pose, closest),
              WatchedBoneQuery::Found);
}
