// The scripting ABI of held items and bone queries: GE_Hierarchy_SetParent, GE_Hierarchy_CutTransformHistory,
// GE_BoneSocket_Hold, GE_BoneSocket_Release and GE_Animator_GetBoneWorldTransformOnEntity, the exports that HierarchyApi,
// BoneSocketApi and AnimatorApi call. These drive the exports with no CLR; the behavior behind them is tested in
// AnimationSystemTests (BoneSocketTests.cpp).

#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/BoneSocketOperations.h"
#include "Scripting/AnimatorABI.h"
#include "Scripting/BoneSocketABI.h"
#include "Scripting/HierarchyABI.h"
#include "Scripting/ScriptingABI.h"
#include "StagedTestPaths.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;

GE_Handle HandleOf(World* world)
{
    return static_cast<GE_Handle>(reinterpret_cast<uintptr_t>(world));
}

GE_ECS_Entity AbiEntity(EntityHandle entity)
{
    return static_cast<GE_ECS_Entity>(entity.Bits());
}

std::string LastScriptError()
{
    char text[512] = {};
    int32_t length = 0;
    if (GE_GetLastScriptError(text, static_cast<int32_t>(sizeof(text)), &length) != GE_Result_Ok)
        return {};
    return std::string(text, static_cast<std::size_t>(length));
}

EntityHandle ParentOf(const World& world, EntityHandle entity)
{
    const auto* parent = world.GetComponent<GameEngine::Components::Parent>(entity);
    return parent ? parent->Entity : EntityHandle{};
}

GE_ECS_Transform IdentityGrip()
{
    GE_ECS_Transform grip{};
    grip.basis[0] = grip.basis[4] = grip.basis[8] = 1.0f;
    return grip;
}

// An engine initialized on this thread with no CLR, which marks this thread as its main thread, shut down at scope
// exit.
class ScopedEngine
{
  public:
    ScopedEngine()
    {
        GameEngine::ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        GameEngine::ApplicationConfig config{};
        config.AssetDirectory = GameEngine::TestPaths::StagedEngineAssetsDir().string();
        GameEngine::EngineCore::GetInstance().SetScriptsConfig(scripts);
        m_Initialized = GameEngine::EngineCore::GetInstance().Initialize(config);
    }
    ~ScopedEngine() { GameEngine::EngineCore::GetInstance().Shutdown(); }
    ScopedEngine(const ScopedEngine&) = delete;
    ScopedEngine& operator=(const ScopedEngine&) = delete;
    bool Initialized() const { return m_Initialized; }

  private:
    bool m_Initialized = false;
};

// The result of each of the five exports and the last error each left, called on a thread of this test's own.
struct ForeignCalls
{
    std::vector<GE_Result> Results;
    std::vector<std::string> Errors;
};

ForeignCalls CallEveryExportFromAThreadOfOurOwn(World& world, EntityHandle item, EntityHandle socket, EntityHandle other)
{
    ForeignCalls calls;
    std::thread thread([&] {
        const GE_Handle handle = HandleOf(&world);
        const GE_ECS_Transform grip = IdentityGrip();
        GE_BonePose pose{};
        const GE_Result results[] = {
            GE_Hierarchy_SetParent(handle, AbiEntity(item), AbiEntity(other), 1),
            GE_Hierarchy_CutTransformHistory(handle, AbiEntity(item)),
            GE_BoneSocket_Hold(handle, AbiEntity(item), AbiEntity(socket), &grip, nullptr),
            GE_BoneSocket_Release(handle, AbiEntity(item), AbiEntity(other)),
            GE_Animator_GetBoneWorldTransformOnEntity(handle, AbiEntity(other), "Hand_R", 6, &pose),
        };
        for (const GE_Result result : results)
        {
            calls.Results.push_back(result);
            calls.Errors.push_back(LastScriptError());
        }
    });
    thread.join();
    return calls;
}

} // namespace

// A call from a thread that is not the engine's main thread is refused, says so, and changes nothing; the same call on
// the main thread runs.
TEST(BoneSocketAbi, EveryCallOffTheMainThreadIsRefusedAndChangesNothing)
{
    ScopedEngine engine;
    ASSERT_TRUE(engine.Initialized());
    World world(nullptr);
    const EntityHandle item = world.CreateEntity();
    const EntityHandle other = world.CreateEntity();
    const EntityHandle socket = world.CreateEntity();
    world.AddComponentImmediate(socket, GameEngine::Components::BoneSocket{});

    const ForeignCalls calls = CallEveryExportFromAThreadOfOurOwn(world, item, socket, other);
    ASSERT_EQ(calls.Results.size(), 5u);
    for (size_t i = 0; i < calls.Results.size(); ++i)
    {
        EXPECT_EQ(calls.Results[i], GE_Result_Fail) << "export " << i;
        EXPECT_NE(calls.Errors[i].find("off the main thread"), std::string::npos) << calls.Errors[i];
    }
    EXPECT_FALSE(ParentOf(world, item).IsValid()) << "a refused call moved the item";

    EXPECT_EQ(GE_Hierarchy_SetParent(HandleOf(&world), AbiEntity(item), AbiEntity(other), 1), GE_Result_Ok);
    EXPECT_EQ(ParentOf(world, item), other);
}

// Each refusal returns its result and leaves a text that names the fix.
TEST(BoneSocketAbi, ARefusedCallNamesTheFix)
{
    World world(nullptr);
    const GE_Handle handle = HandleOf(&world);
    const EntityHandle item = world.CreateEntity();
    const EntityHandle child = world.CreateEntity();
    world.AddComponentImmediate(child, GameEngine::Components::Parent{item});
    const EntityHandle notASocket = world.CreateEntity();
    const EntityHandle gone = world.CreateEntity();
    world.DestroyEntityImmediate(gone);
    GE_ECS_Transform grip = IdentityGrip();

    EXPECT_EQ(GE_BoneSocket_Hold(handle, AbiEntity(item), AbiEntity(notASocket), &grip, nullptr),
              GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("has no BoneSocket"), std::string::npos) << LastScriptError();
    EXPECT_EQ(GE_BoneSocket_Hold(handle, AbiEntity(item), AbiEntity(notASocket), nullptr, nullptr),
              GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("`grip` is a null pointer"), std::string::npos) << LastScriptError();
    grip.positionY = std::numeric_limits<double>::quiet_NaN();
    world.AddComponentImmediate(notASocket, GameEngine::Components::BoneSocket{});
    EXPECT_EQ(GE_BoneSocket_Hold(handle, AbiEntity(item), AbiEntity(notASocket), &grip, nullptr),
              GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("`grip` is not a pose"), std::string::npos) << LastScriptError();
    EXPECT_FALSE(ParentOf(world, item).IsValid());
    grip = IdentityGrip();
    EXPECT_EQ(GE_BoneSocket_Hold(handle, AbiEntity(notASocket), AbiEntity(notASocket), &grip, nullptr),
              GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("`item` has a BoneSocket"), std::string::npos) << LastScriptError();
    EXPECT_EQ(GE_BoneSocket_Release(handle, AbiEntity(notASocket), 0), GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("`item` has a BoneSocket"), std::string::npos) << LastScriptError();
    EXPECT_EQ(GE_BoneSocket_Hold(handle, AbiEntity(item), AbiEntity(gone), &grip, nullptr), GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("exists from the next frame"), std::string::npos) << LastScriptError();

    EXPECT_EQ(GE_Hierarchy_SetParent(handle, AbiEntity(item), AbiEntity(child), 0), GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("would form a loop"), std::string::npos) << LastScriptError();
    EXPECT_EQ(GE_BoneSocket_Release(handle, AbiEntity(gone), 0), GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("`item` is not alive"), std::string::npos) << LastScriptError();
    EXPECT_EQ(GE_Hierarchy_CutTransformHistory(handle, AbiEntity(gone)), GE_Result_InvalidArg);
    EXPECT_NE(LastScriptError().find("not alive"), std::string::npos) << LastScriptError();

    // A hold into a socket that no resolve pass attached is done in the call and reports the socket's state.
    uint8_t state = GE_BoneSocketState_Attached;
    EXPECT_EQ(GE_BoneSocket_Hold(handle, AbiEntity(item), AbiEntity(notASocket), &grip, &state), GE_Result_Ok);
    EXPECT_EQ(state, GE_BoneSocketState_Pending);
    EXPECT_EQ(ParentOf(world, item), notASocket);
    // The export copies each state, also Attached, which it does not write before the hold.
    world.GetComponentForWrite<GameEngine::Components::BoneSocketStatus>(notASocket)->State =
        GameEngine::Components::BoneSocketState::Attached;
    EXPECT_EQ(GE_BoneSocket_Hold(handle, AbiEntity(item), AbiEntity(notASocket), &grip, &state), GE_Result_Ok);
    EXPECT_EQ(state, GE_BoneSocketState_Attached);

    GE_BonePose pose{};
    pose.position[0] = 7.0;
    EXPECT_EQ(GE_Animator_GetBoneWorldTransformOnEntity(handle, AbiEntity(item), "Hand_R", 6, &pose),
              GE_Result_NotFound);
    EXPECT_NE(LastScriptError().find("has no skeleton"), std::string::npos) << LastScriptError();
    EXPECT_EQ(pose.position[0], 0.0) << "a refusal leaves the pose zero";
}

// SetParent keeps the world pose only when the script asks: with keepWorldPose the local pose becomes the offset from
// the new parent; without it the local pose stays.
TEST(BoneSocketAbi, SetParentKeepsTheWorldPoseOnlyWhenAsked)
{
    World world(nullptr);
    const GE_Handle handle = HandleOf(&world);
    const EntityHandle parent = world.CreateEntity();
    const EntityHandle entity = world.CreateEntity();
    GameEngine::Components::WorldTransform parentPose{};
    parentPose.Position = {5.0, 0.0, 0.0};
    parentPose.Version = 1u;
    world.AddComponentImmediate(parent, parentPose);
    GameEngine::Components::WorldTransform entityPose{};
    entityPose.Position = {1.0, 2.0, 0.0};
    entityPose.Version = 1u;
    world.AddComponentImmediate(entity, entityPose);

    ASSERT_EQ(GE_Hierarchy_SetParent(handle, AbiEntity(entity), AbiEntity(parent), 1), GE_Result_Ok);
    const auto* kept = world.GetComponent<GameEngine::Components::Transform>(entity);
    ASSERT_NE(kept, nullptr);
    EXPECT_DOUBLE_EQ(kept->Position.X, -4.0);
    EXPECT_DOUBLE_EQ(kept->Position.Y, 2.0);

    ASSERT_EQ(GE_Hierarchy_SetParent(handle, AbiEntity(entity), 0, 0), GE_Result_Ok);
    EXPECT_FALSE(ParentOf(world, entity).IsValid());
    EXPECT_DOUBLE_EQ(world.GetComponent<GameEngine::Components::Transform>(entity)->Position.X, -4.0)
        << "without keepWorldPose the local pose stays";
}

// The export writes the pose that the engine computes for a watched bone: the position, then the rotation as x, y, z, w.
TEST(BoneSocketAbi, AWatchedBoneCrossesAsItsWorldPose)
{
    auto& store = GameEngine::Engine::Renderer::SkeletonStore::Instance();
    const GameEngine::uint32 skeletonId = store.CreateSkeleton(2);
    auto* skeleton = store.Get(skeletonId);
    skeleton->Parent = {-1, 0};
    skeleton->BoneNames = {"Root", "Hand_R"};
    skeleton->BuildBoneNameLookup();
    World world(nullptr);
    const EntityHandle character = world.CreateEntity();
    GameEngine::Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = skeletonId;
    skeletonRef.runtimeId = store.CreateRuntime(skeletonId);
    world.AddComponentImmediate(character, skeletonRef);
    world.AddComponentImmediate(character,
                                GameEngine::Components::Transform::FromTRS(
                                    GameEngine::Mathematics::WorldPosition::FromVector3({2.0f, 0.0f, -1.0f}),
                                    GameEngine::Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 0.4f),
                                    {1.0f, 1.0f, 1.0f}));
    // The watch that a socket on Hand_R leaves: the hand 1.5 m up, turned about Z.
    auto* runtime = store.GetRuntime(skeletonRef.runtimeId);
    runtime->WatchedBones = {GameEngine::Engine::Renderer::WatchedBone{1u}};
    runtime->WatchedBoneInMesh = {GameEngine::Mathematics::Matrix4x4::FromBasis(
        GameEngine::Mathematics::Matrix3x3(
            glm::mat3_cast(GameEngine::Mathematics::Quaternion::FromAxisAngle({0.0f, 0.0f, 1.0f}, 0.7f).GetGLM())),
        {0.0f, 1.5f, 0.0f})};
    runtime->WatchedSkeletonId = skeletonId;
    runtime->WatchedSpace = character;

    GameEngine::Engine::Renderer::BoneWorldPose expected;
    std::vector<std::string> closest;
    ASSERT_EQ(GameEngine::Engine::Renderer::WatchedBoneWorldPose(world, character, "Hand_R", expected, closest),
              GameEngine::Engine::Renderer::WatchedBoneQuery::Found);
    GE_BonePose pose{};
    ASSERT_EQ(GE_Animator_GetBoneWorldTransformOnEntity(HandleOf(&world), AbiEntity(character), "Hand_R", 6, &pose),
              GE_Result_Ok);
    EXPECT_EQ(pose.position[0], expected.Position.X);
    EXPECT_EQ(pose.position[1], expected.Position.Y);
    EXPECT_EQ(pose.position[2], expected.Position.Z);
    const glm::quat rotation = expected.Rotation.GetGLM();
    EXPECT_EQ(pose.rotation[0], rotation.x);
    EXPECT_EQ(pose.rotation[1], rotation.y);
    EXPECT_EQ(pose.rotation[2], rotation.z);
    EXPECT_EQ(pose.rotation[3], rotation.w);
    EXPECT_NE(rotation.x, rotation.z) << "premise: the components differ, so a swapped component shows";
    EXPECT_GT(pose.position[1], 1.0) << "premise: the hand is above the character";
}

// A key that no bone has names the closest key of its own side, as the socket's notice does; a tie names every key.
TEST(BoneSocketAbi, AnUnknownBoneNamesTheClosestKeyOfItsSide)
{
    auto& store = GameEngine::Engine::Renderer::SkeletonStore::Instance();
    const GameEngine::uint32 skeletonId = store.CreateSkeleton(3);
    auto* skeleton = store.Get(skeletonId);
    skeleton->Parent = {-1, 0, 0};
    skeleton->BoneNames = {"Root", "hand_l", "hand_r"};
    skeleton->BuildBoneNameLookup();
    World world(nullptr);
    const EntityHandle character = world.CreateEntity();
    GameEngine::Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = skeletonId;
    skeletonRef.runtimeId = store.CreateRuntime(skeletonId);
    world.AddComponentImmediate(character, skeletonRef);

    GE_BonePose pose{};
    ASSERT_EQ(GE_Animator_GetBoneWorldTransformOnEntity(HandleOf(&world), AbiEntity(character), "hand_R", 6, &pose),
              GE_Result_NotFound);
    EXPECT_NE(LastScriptError().find("the character has no bone 'hand_R'. Pass a bone key of its skeleton, as "
                                     "BoneSocket.BoneName holds it. The closest key is 'hand_r'."),
              std::string::npos)
        << LastScriptError();
    ASSERT_EQ(GE_Animator_GetBoneWorldTransformOnEntity(HandleOf(&world), AbiEntity(character), "hand", 4, &pose),
              GE_Result_NotFound);
    EXPECT_NE(LastScriptError().find("holds it. The closest keys are 'hand_l' and 'hand_r'."), std::string::npos)
        << LastScriptError();
}
