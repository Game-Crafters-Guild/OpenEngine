// A held item on a character that plays a clip of another rig: the character and the walk are written FBX files that
// the engine imports, the character is spawned and animated as a game does, and the engine's schedule runs the frames.

#include "Animation/PoseToSkinMatrices.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Animation/SwingChain.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/MatrixOps.h"
#include "FbxTestFiles.h"
#include "Scripting/ScriptsConfig.h"
#include "SkinningKernelTestFrame.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <glm/gtc/quaternion.hpp>

using namespace GameEngine;
using Components::BoneSocket;
using Components::Transform;
using Mathematics::Matrix4x4;

namespace
{

constexpr const char* kSkeletonProfile = "SkeletonProfiles/HumanoidStandard.profile.json";
// The right hand of the written character, in its clavicle naming.
constexpr const char* kHandBoneKey = "Hand_R";
constexpr float kFrameSeconds = 1.0f / 30.0f;
constexpr int kFrames = 24;
// Meters, on every element of the item's world matrix; float round-off of the chain stays far below it.
constexpr float kPoseTolerance = 1e-4f;
// Meters: the drawn hand moves more than this in one frame of the walk, so a pose one frame late fails the check.
constexpr float kSmallestHandStep = 0.005f;
// The cross-fade starts at this frame and lasts kFadeFrames frames.
constexpr int kFadeStartFrame = 6;
constexpr int kFadeFrames = 12;
constexpr float kFadeSeconds = kFadeFrames * kFrameSeconds;
// A frame rate above the fixed step: four frames at 240 a second fall in each step at 60 a second.
constexpr float kFastFrameSeconds = 1.0f / 240.0f;
constexpr float64 kFixedStepSeconds = 1.0 / 60.0;
constexpr int kFastFrames = 96;
// Meters a step moves the root along +Z: 3 m/s at 60 steps a second.
constexpr float64 kRootStepMeters = 0.05;

// The engine with a project that holds the written character (Character.fbx, clavicle names, T-pose, centimeters), the
// same character with a walk of its own rig (WalkingCharacter.fbx), and two written clips of another rig (Walk.fbx and
// SecondWalk.fbx, canonical names, A-pose, meters). The staged Assets
// folder is the editor source, where the model import reads the humanoid profile. The model factory registers the
// character's mesh and material, so the test needs a Vulkan device and skips without one.
class BoneSocketRetargetTest : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Services = std::make_unique<Engine::Renderer::RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
        std::error_code error;
        ASSERT_TRUE(std::filesystem::exists(TestPaths::StagedEngineAssetsDir() / kSkeletonProfile, error))
            << "the staged humanoid profile is missing";
        m_Root = std::filesystem::temp_directory_path() / ("GE_SocketRetarget_" + GUID::Generate().ToString());
        ASSERT_TRUE(std::filesystem::create_directories(m_Root / "Assets", error));
        ASSERT_TRUE(TestFiles::WriteTestFile(m_Root / "Assets" / "Character.fbx",
                                             TestFiles::SkinnedHumanoidFbx(TestFiles::kFbxTargetHumanoid)));
        ASSERT_TRUE(TestFiles::WriteTestFile(m_Root / "Assets" / "Walk.fbx",
                                             TestFiles::WalkingHumanoidFbx(TestFiles::kFbxSourceHumanoid)));
        ASSERT_TRUE(TestFiles::WriteTestFile(m_Root / "Assets" / "SecondWalk.fbx",
                                             TestFiles::WalkingHumanoidFbx(TestFiles::kFbxSourceHumanoid)));
        ASSERT_TRUE(TestFiles::WriteTestFile(m_Root / "Assets" / "WalkingCharacter.fbx",
                                             TestFiles::SkinnedWalkingHumanoidFbx(TestFiles::kFbxTargetHumanoid)));

        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        EngineCore& engine = EngineCore::GetInstance();
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.WorkspaceDirectory = m_Root.string();
        config.AssetDirectory = "Assets";
        ASSERT_TRUE(engine.Initialize(config));
        AssetSourceDesc editorSource;
        editorSource.Alias = std::string(kAssetSourceAliasEditor);
        editorSource.Root = TestPaths::StagedEngineAssetsDir();
        editorSource.DerivedIdentity = true;
        editorSource.Priority = 50;
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(editorSource));
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        // The render services shut down and are destroyed before the engine. With the skinning kernel loaded, the
        // other order aborts on a destroyed mutex. After a pipeline build, the material system waits on the engine's
        // job pool when it is destroyed, so it must not outlive the engine.
        m_Services->Shutdown();
        m_Services.reset();
        m_Device->Shutdown();
        EngineCore::GetInstance().Shutdown();
        std::error_code error;
        std::filesystem::remove_all(m_Root, error);
    }

    SharedPtr<ModelAsset> Load(const char* fileName)
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        const GUID guid = assets.ResolveAssetGuid(m_Root / "Assets" / fileName);
        if (guid.IsNull())
            return nullptr;
        return std::dynamic_pointer_cast<ModelAsset>(assets.LoadAssetAsync(guid).get());
    }

    std::unique_ptr<Rendering::IDevice> m_Device;
    std::unique_ptr<Engine::Renderer::RenderServices> m_Services;
    std::filesystem::path m_Root;
};

// A socket under `character` with an offset, and an item held under it at a grip.
struct HandItem
{
    BoneSocket Socket;
    ECS::EntityHandle SocketEntity;
    ECS::EntityHandle Item;
};

HandItem HoldInHand(ECS::World& world, ECS::EntityHandle character, const BoneSocket& socket)
{
    HandItem held{socket, world.CreateEntity(), world.CreateEntity()};
    world.AddComponentImmediate(held.SocketEntity, Components::Parent{character});
    world.AddComponentImmediate(held.SocketEntity, socket);
    world.AddComponentImmediate(held.SocketEntity, Transform{});
    world.AddComponentImmediate(held.Item, Components::Parent{held.SocketEntity});
    world.AddComponentImmediate(held.Item,
                                Transform::FromTRS(Mathematics::WorldPosition::FromVector3({0.0f, 0.02f, 0.12f}),
                                                   Mathematics::Quaternion::FromAxisAngle({1.0f, 0.0f, 0.0f}, 0.3f),
                                                   {1.0f, 1.0f, 1.0f}));
    return held;
}

// One frame as the engine runs its primary world: the deferred commands, the frame boundary of the change feed and of
// the lifecycle windows, then the schedule.
void RunFrame(ECS::World& world, ECS::SystemManager& systems, float frameSeconds = kFrameSeconds)
{
    EngineCore::GetInstance().GetAssetManager().Update();
    world.ProcessCommands();
    world.SwapComponentDirtyFeed();
    world.SwapLifecycleEvents();
    systems.Update(world, frameSeconds);
}

// A Simulation system that moves the root along +Z by kRootStepMeters at each step, as a character controller does.
class StepWalker : public ECS::ISystem
{
  public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit StepWalker(const ECS::EntityHandle* root) : m_Root(root) {}
    const char* GetName() const override { return "StepWalker"; }
    void Update(ECS::World& world, float32) override
    {
        if (Transform* transform = world.GetComponentForWrite<Transform>(*m_Root))
            transform->Position.Z += kRootStepMeters;
    }

  private:
    const ECS::EntityHandle* m_Root;
};

// The engine's rendering schedule with no render services, as the CPU runs it. With `stepWalkerRoot`, the StepWalker
// moves that root at each step.
void BuildEngineSchedule(ECS::SystemManager& systems, const ECS::EntityHandle* stepWalkerRoot = nullptr)
{
    ECS::SystemScheduleBuilder schedule;
    Engine::Renderer::AddRenderingSystemsToSchedule(schedule, nullptr);
    if (stepWalkerRoot)
        schedule.Add<StepWalker>("StepWalker", ECS::SystemPhase::Early, 0, {"TransformHierarchy"}, stepWalkerRoot);
    schedule.BuildAndRegisterWithWaves(systems);
}

// A place away from the origin, turned about Y, so that the check reads the character's world.
Transform KnightPlace()
{
    return Transform::FromTRS(Mathematics::WorldPosition::FromVector3({4.0f, 0.0f, -3.0f}),
                              Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 0.7f), {1.0f, 1.0f, 1.0f});
}

// A socket on the Right Hand slot with a position and a rotation offset.
BoneSocket RightHandSocket()
{
    BoneSocket socket{};
    socket.HumanBone = Animation::HumanBone::RightHand;
    socket.PositionOffset = {0.04f, -0.03f, 0.08f};
    socket.RotationOffset = Mathematics::Quaternion::FromAxisAngle({0.0f, 0.0f, 1.0f}, 0.4f);
    return socket;
}

Matrix4x4 LocalOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const Transform& local = *world.GetComponent<Transform>(entity);
    return local.ToMatrix4x4(local.GetPosition() - Mathematics::WorldPosition{});
}

Matrix4x4 WorldOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const Components::WorldTransform& pose = *world.GetComponent<Components::WorldTransform>(entity);
    return pose.ToMatrix4x4(pose.GetPosition() - Mathematics::WorldPosition{});
}

Matrix4x4 OffsetsOf(const BoneSocket& socket)
{
    return Matrix4x4::FromBasis(Mathematics::Matrix3x3(glm::mat3_cast(socket.RotationOffset.GetGLM())),
                                socket.PositionOffset);
}

// The frame in mesh space at which the palette of this frame draws `bone`: its palette row times its bind frame.
Matrix4x4 DrawnBoneInMesh(const Animation::SkeletonData& skeleton, const std::vector<float>& palette, uint32 bone)
{
    uint32 row = bone;
    if (skeleton.SkinJointCount > 0 && skeleton.JointNodes.size() == skeleton.SkinJointCount)
        row = static_cast<uint32>(std::find(skeleton.JointNodes.begin(), skeleton.JointNodes.end(), bone) -
                                  skeleton.JointNodes.begin());
    EXPECT_LT((static_cast<size_t>(row) + 1u) * 16u, palette.size() + 1u) << "the palette draws no row for the bone";
    if ((static_cast<size_t>(row) + 1u) * 16u > palette.size())
        return Matrix4x4::Identity();
    const Matrix4x4 skin = Matrix4x4::FromColumnMajor(&palette[static_cast<size_t>(row) * 16u]);
    const Matrix4x4 inverseBind = Matrix4x4::FromColumnMajor(&skeleton.InverseBind[static_cast<size_t>(bone) * 16u]);
    return skin * Matrix4x4(glm::inverse(inverseBind.GetGLM()));
}

float LargestDifference(const Matrix4x4& actual, const Matrix4x4& expected)
{
    float largest = 0.0f;
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            largest = std::max(largest, std::abs(actual[column][row] - expected[column][row]));
    return largest;
}

// A character spawned from the model as a game spawns one, put at `place`, that plays `clip`.
struct Walker
{
    ECS::EntityHandle Root;
    // The entity that holds the skinned mesh.
    ECS::EntityHandle Body;
};

Walker SpawnWalker(Engine::Renderer::RenderServices& services, ECS::World& world, const ModelAsset& model,
                   const GUID& clip, const Transform& place)
{
    const Engine::Renderer::ModelEntityResult spawned =
        Engine::Renderer::ModelEntityFactory::CreateFromModel(services, world, model, model.GetGUID(), "Knight");
    if (!spawned.rootEntity.IsValid() || spawned.submeshEntities.empty())
        return {};
    *world.GetComponentForWrite<Transform>(spawned.rootEntity) = place;
    Components::Animator animator{};
    animator.PlayState(clip);
    world.AddComponentImmediate(spawned.rootEntity, animator);
    return {spawned.rootEntity, spawned.submeshEntities.front()};
}

// True when the animation system routes `body` through the humanoid retargeter.
bool IsRetargeted(const ECS::World& world, ECS::EntityHandle body)
{
    return world.HasComponent<Components::HumanoidRetargeterComponent>(body);
}

// The frame in mesh space at which this frame's palette draws the right hand of `body`. Empty until a producer
// writes the palette.
std::optional<Matrix4x4> DrawnHandInMesh(const ECS::World& world, ECS::EntityHandle body)
{
    const Engine::Renderer::SkeletonStore& store = Engine::Renderer::SkeletonStore::Instance();
    const auto* skeletonRef = world.GetComponent<Components::SkeletonRef>(body);
    if (!skeletonRef)
        return std::nullopt;
    const Engine::Renderer::SkeletonRuntimeState* runtime = store.GetRuntime(skeletonRef->runtimeId);
    const Animation::SkeletonData* skeleton = store.Get(skeletonRef->skeletonId);
    if (!runtime || !skeleton || runtime->CompactSkinMatrices.empty())
        return std::nullopt;
    const uint32 hand = skeleton->FindBoneByKey(kHandBoneKey);
    if (hand >= skeleton->BoneCount)
        return std::nullopt;
    return DrawnBoneInMesh(*skeleton, runtime->CompactSkinMatrices, hand);
}

bool IsAttached(const ECS::World& world, const HandItem& item)
{
    return world.GetComponent<Components::BoneSocketStatus>(item.SocketEntity)->State ==
           Components::BoneSocketState::Attached;
}

// The largest difference between the item's world and the drawn hand, times the socket's offsets, times the grip.
float ItemErrorAtDrawnHand(const ECS::World& world, ECS::EntityHandle body, const Matrix4x4& handInMesh,
                           const HandItem& item)
{
    const Matrix4x4 expected = WorldOf(world, body) * Animation::SocketFrame(handInMesh, false) *
                               OffsetsOf(item.Socket) * LocalOf(world, item.Item);
    return LargestDifference(WorldOf(world, item.Item), expected);
}

} // namespace

// A character walks with a clip of another rig through the retargeter, and holds two items in its right hand: one
// socket names the humanoid slot, one the bone. In each frame, each item's world is the hand that the frame draws,
// times the socket's offsets, times the item's grip.
TEST_F(BoneSocketRetargetTest, AnItemInTheHandOfAWalkingRetargetedCharacterIsAtTheDrawnHandEachFrame)
{
    const SharedPtr<ModelAsset> character = Load("Character.fbx");
    const SharedPtr<ModelAsset> walk = Load("Walk.fbx");
    ASSERT_NE(character, nullptr);
    ASSERT_NE(walk, nullptr);
    ASSERT_FALSE(walk->GetEmbeddedClipGuids().empty()) << "premise: the walk carries its clip";

    ECS::World world;
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const Walker knight = SpawnWalker(*m_Services, world, *character, walk->GetEmbeddedClipGuids()[0], KnightPlace());
    ASSERT_TRUE(knight.Body.IsValid());

    BoneSocket byName{};
    byName.SetBoneName(kHandBoneKey);
    byName.PositionOffset = {-0.02f, 0.05f, 0.0f};
    byName.RotationOffset = Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, -0.6f);
    const HandItem held[] = {HoldInHand(world, knight.Root, RightHandSocket()), HoldInHand(world, knight.Root, byName)};

    ECS::SystemManager systems;
    BuildEngineSchedule(systems);

    float largestError = 0.0f;
    int worstFrame = -1;
    int framesOff = 0;
    float largestHandStep = 0.0f;
    int checkedFrames = 0;
    Mathematics::Vector3 previousHand{};
    for (int frame = 0; frame < kFrames; ++frame)
    {
        RunFrame(world, systems);
        // The first frames bootstrap the retargeter and resolve the sockets; the check starts at the first frame that
        // draws a retargeted pose with both sockets attached.
        const std::optional<Matrix4x4> handInMesh = DrawnHandInMesh(world, knight.Body);
        if (!IsRetargeted(world, knight.Body) || !handInMesh || !IsAttached(world, held[0]) ||
            !IsAttached(world, held[1]))
            continue;

        const Mathematics::Vector3 drawnHand = (WorldOf(world, knight.Body) * *handInMesh).TransformPoint({});
        float frameError = 0.0f;
        for (const HandItem& item : held)
            frameError = std::max(frameError, ItemErrorAtDrawnHand(world, knight.Body, *handInMesh, item));
        framesOff += frameError >= kPoseTolerance ? 1 : 0;
        if (frameError > largestError)
        {
            largestError = frameError;
            worstFrame = frame;
        }
        if (checkedFrames > 0)
            largestHandStep = std::max(largestHandStep, (drawnHand - previousHand).Length());
        previousHand = drawnHand;
        ++checkedFrames;
    }

    ASSERT_GE(checkedFrames, kFrames / 2) << "premise: the character walks retargeted with both sockets attached";
    ASSERT_GT(largestHandStep, kSmallestHandStep) << "premise: the drawn hand moves between frames";
    EXPECT_LT(largestError, kPoseTolerance) << "an item is not at the drawn hand in " << framesOff << " of "
                                            << checkedFrames << " frames; the largest error is in frame " << worstFrame;
}

// A retargeted character with an item in its right hand cross-fades from the walk to a second clip of the walk's rig.
// In each frame of the fade, the item's world is the hand that the frame draws. Two twins with no socket play each clip
// alone, so that the check reads a blend: the drawn hand differs from the hand of each twin.
TEST_F(BoneSocketRetargetTest, AnItemInTheHandOfARetargetedCharacterIsAtTheDrawnHandInACrossfade)
{
    const SharedPtr<ModelAsset> character = Load("Character.fbx");
    const SharedPtr<ModelAsset> walk = Load("Walk.fbx");
    const SharedPtr<ModelAsset> secondWalk = Load("SecondWalk.fbx");
    ASSERT_NE(character, nullptr);
    ASSERT_NE(walk, nullptr);
    ASSERT_NE(secondWalk, nullptr);
    ASSERT_FALSE(walk->GetEmbeddedClipGuids().empty() || secondWalk->GetEmbeddedClipGuids().empty())
        << "premise: each walk carries its clip";
    const GUID outgoing = walk->GetEmbeddedClipGuids()[0];
    const GUID incoming = secondWalk->GetEmbeddedClipGuids()[0];

    ECS::World world;
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const Walker knight = SpawnWalker(*m_Services, world, *character, outgoing, KnightPlace());
    const Walker outgoingTwin = SpawnWalker(*m_Services, world, *character, outgoing, Transform{});
    const Walker incomingTwin = SpawnWalker(*m_Services, world, *character, outgoing, Transform{});
    ASSERT_TRUE(knight.Body.IsValid() && outgoingTwin.Body.IsValid() && incomingTwin.Body.IsValid());
    const HandItem held = HoldInHand(world, knight.Root, RightHandSocket());

    ECS::SystemManager systems;
    BuildEngineSchedule(systems);

    float largestError = 0.0f;
    int worstFrame = -1;
    int framesOff = 0;
    float largestBlendGap = 0.0f;
    int fadeFrames = 0;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        if (frame == kFadeStartFrame)
        {
            world.GetComponentForWrite<Components::Animator>(knight.Root)->CrossFadeSeconds(incoming, kFadeSeconds);
            world.GetComponentForWrite<Components::Animator>(incomingTwin.Root)->PlayState(incoming);
        }
        RunFrame(world, systems);
        const Components::AnimatorRef playback = Engine::Renderer::Playback::Snapshot(world, knight.Body);
        const std::optional<Matrix4x4> hand = DrawnHandInMesh(world, knight.Body);
        const std::optional<Matrix4x4> outgoingHand = DrawnHandInMesh(world, outgoingTwin.Body);
        const std::optional<Matrix4x4> incomingHand = DrawnHandInMesh(world, incomingTwin.Body);
        if (!IsRetargeted(world, knight.Body) || !IsRetargeted(world, outgoingTwin.Body) ||
            !IsRetargeted(world, incomingTwin.Body) || !Engine::Renderer::Playback::IsBlending(playback) ||
            playback.BlendAnchor <= 0.0f || !hand || !outgoingHand || !incomingHand || !IsAttached(world, held))
            continue;

        const float error = ItemErrorAtDrawnHand(world, knight.Body, *hand, held);
        framesOff += error >= kPoseTolerance ? 1 : 0;
        if (error > largestError)
        {
            largestError = error;
            worstFrame = frame;
        }
        const Mathematics::Vector3 drawnHand = hand->TransformPoint({});
        largestBlendGap = std::max(largestBlendGap, std::min((drawnHand - outgoingHand->TransformPoint({})).Length(),
                                                             (drawnHand - incomingHand->TransformPoint({})).Length()));
        ++fadeFrames;
    }

    ASSERT_GE(fadeFrames, kFadeFrames / 2) << "premise: the fade draws a retargeted pose with the socket attached";
    ASSERT_GT(largestBlendGap, kSmallestHandStep) << "premise: the fade draws a blend, not either clip alone";
    EXPECT_LT(largestError, kPoseTolerance) << "the item is not at the drawn hand in " << framesOff << " of "
                                            << fadeFrames << " frames of the fade; the largest error is in frame "
                                            << worstFrame;
}

namespace
{

// The world matrix of `entity` that its Transforms compose to: its pose after the last step.
Matrix4x4 StepPoseOf(ECS::World& world, ECS::EntityHandle entity)
{
    const Components::WorldTransform pose = Components::ComputeWorldPose(world, entity);
    return pose.ToMatrix4x4(pose.GetPosition() - Mathematics::WorldPosition{});
}

// Frames at 240 a second over steps at 60 a second, while the StepWalker moves the walker's root. In each frame that
// draws the root between two steps, the body is drawn under the root's drawn pose, and the held item is at the hand
// that the body is drawn with. `retargeted` names the path that the walker's clip must take.
void ExpectTheItemAtTheDrawnHandBetweenSteps(ECS::World& world, const Walker& walker, const HandItem& held,
                                             bool retargeted)
{
    world.GetSimulationClock().SetFixedDeltaSeconds(kFixedStepSeconds);
    ASSERT_TRUE(world.GetSimulationClock().GetDrawBetweenSteps()) << "premise: the world draws between steps";
    ECS::SystemManager systems;
    BuildEngineSchedule(systems, &walker.Root);

    float largestError = 0.0f;
    int worstFrame = -1;
    int framesOff = 0;
    int betweenFrames = 0;
    for (int frame = 0; frame < kFastFrames; ++frame)
    {
        RunFrame(world, systems, kFastFrameSeconds);
        const std::optional<Matrix4x4> hand = DrawnHandInMesh(world, walker.Body);
        if (IsRetargeted(world, walker.Body) != retargeted || !hand || !IsAttached(world, held))
            continue;
        const Matrix4x4 drawnRoot = WorldOf(world, walker.Root);
        const Matrix4x4 stepRoot = StepPoseOf(world, walker.Root);
        // A frame on a step's pose shows nothing about the blend.
        if (LargestDifference(drawnRoot, stepRoot) < kSmallestHandStep)
            continue;

        const Matrix4x4 bodyUnderDrawnRoot =
            drawnRoot * Mathematics::Inverse(stepRoot) * StepPoseOf(world, walker.Body);
        const float error = std::max(LargestDifference(WorldOf(world, walker.Body), bodyUnderDrawnRoot),
                                     ItemErrorAtDrawnHand(world, walker.Body, *hand, held));
        framesOff += error >= kPoseTolerance ? 1 : 0;
        if (error > largestError)
        {
            largestError = error;
            worstFrame = frame;
        }
        ++betweenFrames;
    }

    ASSERT_GE(betweenFrames, kFastFrames / 4) << "premise: the frames draw the root between two steps";
    EXPECT_LT(largestError, kPoseTolerance) << "the body or the item is not under the root's drawn pose in "
                                            << framesOff << " of " << betweenFrames
                                            << " frames between steps; the largest error is in frame " << worstFrame;
}

} // namespace

// A character that plays a walk of its own rig holds an item in its right hand, and a simulation step moves its root.
// At 240 frames a second over 60 steps a second, each frame between two steps draws the item at the hand that the body
// is drawn with, under the root's drawn pose between the steps, not under the step's last pose.
TEST_F(BoneSocketRetargetTest, AnItemInTheHandOfACharacterThatAStepMovesIsAtTheDrawnHandBetweenSteps)
{
    const SharedPtr<ModelAsset> character = Load("WalkingCharacter.fbx");
    ASSERT_NE(character, nullptr);
    ASSERT_FALSE(character->GetEmbeddedClipGuids().empty()) << "premise: the character carries its walk";

    ECS::World world;
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const Walker walker =
        SpawnWalker(*m_Services, world, *character, character->GetEmbeddedClipGuids()[0], KnightPlace());
    ASSERT_TRUE(walker.Body.IsValid());
    const HandItem held = HoldInHand(world, walker.Root, RightHandSocket());

    ExpectTheItemAtTheDrawnHandBetweenSteps(world, walker, held, false);
}

// The same with a character that plays a walk of another rig through the retargeter.
TEST_F(BoneSocketRetargetTest, AnItemInTheHandOfARetargetedCharacterThatAStepMovesIsAtTheDrawnHandBetweenSteps)
{
    const SharedPtr<ModelAsset> character = Load("Character.fbx");
    const SharedPtr<ModelAsset> walk = Load("Walk.fbx");
    ASSERT_NE(character, nullptr);
    ASSERT_NE(walk, nullptr);
    ASSERT_FALSE(walk->GetEmbeddedClipGuids().empty()) << "premise: the walk carries its clip";

    ECS::World world;
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const Walker knight = SpawnWalker(*m_Services, world, *character, walk->GetEmbeddedClipGuids()[0], KnightPlace());
    ASSERT_TRUE(knight.Body.IsValid());
    const HandItem held = HoldInHand(world, knight.Root, RightHandSocket());

    ExpectTheItemAtTheDrawnHandBetweenSteps(world, knight, held, true);
}

namespace
{

// The place of the socket entity after the edit-mode frames that hold the character's clip, paused, at `seconds`, as
// the socket Inspector's Preview Pose holds it (AnimationPreviewManager: AnimatorRef paused at the time).
Mathematics::Vector3 SocketPlaceAtHeldTime(ECS::World& world, ECS::SystemManager& systems, const Walker& walker,
                                           ECS::EntityHandle socket, float seconds)
{
    EXPECT_NE(world.GetComponent<Components::AnimatorRef>(walker.Body), nullptr) << "no clip plays on the body";
    if (!world.GetComponent<Components::AnimatorRef>(walker.Body))
        return {};
    Components::AnimatorRef playback = Engine::Renderer::Playback::Snapshot(world, walker.Body);
    playback.Flags |= Components::AnimatorRef::kFlag_Paused;
    playback.AnchorTime = seconds;
    Engine::Renderer::Playback::Reanchor(world, walker.Body, playback);
    for (int frame = 0; frame < 4; ++frame)
        RunFrame(world, systems);
    return WorldOf(world, socket).TransformPoint({});
}

} // namespace

// The socket Inspector's Preview Pose holds a retargeted character in its Animator's clip in edit mode: the preview
// lets the animation system run outside Play, and the retargeter, which runs in both modes, poses the body. The socket
// leaves its bind-pose place and follows the held clip time.
TEST_F(BoneSocketRetargetTest, AnEditModeClipPreviewPosesARetargetedCharacterAtTheHeldTime)
{
    const SharedPtr<ModelAsset> character = Load("Character.fbx");
    const SharedPtr<ModelAsset> walk = Load("Walk.fbx");
    ASSERT_NE(character, nullptr);
    ASSERT_NE(walk, nullptr);
    ASSERT_FALSE(walk->GetEmbeddedClipGuids().empty()) << "premise: the walk carries its clip";

    ECS::World world;
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const Walker knight = SpawnWalker(*m_Services, world, *character, walk->GetEmbeddedClipGuids()[0], KnightPlace());
    ASSERT_TRUE(knight.Body.IsValid());
    const HandItem held = HoldInHand(world, knight.Root, RightHandSocket());

    ECS::SystemManager systems;
    BuildEngineSchedule(systems);
    systems.SetRunPlayOnlySystems(false);
    for (int frame = 0; frame < 4; ++frame)
        RunFrame(world, systems);
    ASSERT_TRUE(IsAttached(world, held)) << "premise: the socket attaches in edit mode";
    const Mathematics::Vector3 bindPlace = WorldOf(world, held.SocketEntity).TransformPoint({});

    // What the preview does (AnimationPreviewManager): it puts the clip on the body's AnimatorRef, paused, and lets the
    // animation system run in edit mode through the engine's loop, which a test gives itself. The Animator's own
    // command waits for Play.
    Components::AnimatorRef playback{};
    playback.ClipIndex = Engine::Renderer::ClipStore::Instance().GetOrLoadClipIndex(
        walk->GetEmbeddedClipGuids()[0], EngineCore::GetInstance().GetAssetManager());
    ASSERT_NE(playback.ClipIndex, 0u) << "premise: the walk's clip loads";
    playback.Flags = Components::AnimatorRef::kFlag_Loop | Components::AnimatorRef::kFlag_Paused;
    world.AddComponentImmediate(knight.Body, playback);
    ASSERT_TRUE(systems.SetAllowedInEditMode<Engine::Renderer::AnimationSystem>(true));
    for (int frame = 0; frame < kFrames && !IsRetargeted(world, knight.Body); ++frame)
        RunFrame(world, systems);
    ASSERT_TRUE(IsRetargeted(world, knight.Body)) << "premise: the clip of another rig plays through the retargeter";

    const Mathematics::Vector3 early = SocketPlaceAtHeldTime(world, systems, knight, held.SocketEntity, 0.25f);
    const Mathematics::Vector3 late = SocketPlaceAtHeldTime(world, systems, knight, held.SocketEntity, 0.75f);
    EXPECT_GT((early - bindPlace).Length(), kSmallestHandStep) << "the held clip leaves the socket at its bind place";
    EXPECT_GT((late - early).Length(), kSmallestHandStep) << "the socket does not follow the held clip time";
    EXPECT_EQ(Engine::Renderer::Playback::ClipTimeOf(world, knight.Body), 0.75f) << "the held time moved";
}

// A character of two meshes, each with its own runtime, plays its own walk, which the GPU kernel can pose. A swing chain
// on the right forearm makes the producer pose both meshes on the CPU, so that each draws the swung rows; with no chain
// the second mesh goes to the kernel again. Each frame crosses the skinning stores' frame boundary, as RenderingLoop does.
TEST_F(BoneSocketRetargetTest, BothMeshesOfACharacterDrawItsSwingChain)
{
    const SharedPtr<ModelAsset> character = Load("WalkingCharacter.fbx");
    ASSERT_NE(character, nullptr);
    ASSERT_FALSE(character->GetEmbeddedClipGuids().empty()) << "premise: the character carries its walk";

    ECS::World world;
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const Walker walker =
        SpawnWalker(*m_Services, world, *character, character->GetEmbeddedClipGuids()[0], KnightPlace());
    ASSERT_TRUE(walker.Body.IsValid());
    const Engine::Renderer::ModelEntityResult second = Engine::Renderer::ModelEntityFactory::CreateFromModel(
        *m_Services, world, *character, character->GetGUID(), "Cloak");
    ASSERT_TRUE(second.rootEntity.IsValid() && !second.submeshEntities.empty());
    world.AddComponentImmediate(second.rootEntity, Components::Parent{walker.Root});
    const ECS::EntityHandle cloak = second.submeshEntities.front();

    ECS::SystemManager systems;
    ECS::SystemScheduleBuilder schedule;
    Engine::Renderer::AddRenderingSystemsToSchedule(schedule, m_Services.get());
    schedule.BuildAndRegisterWithWaves(systems);
    Testing::ScheduleOneSkinningFrame(*m_Services, *m_Device);
    ASSERT_TRUE(m_Services->IsComputeSkinningReady()) << "premise: the skinning kernel is staged beside the test";
    const auto runFrame = [&] {
        Testing::BeginSkinningFrame(*m_Services, 0);
        RunFrame(world, systems);
    };
    const auto runtimeOf = [&world](ECS::EntityHandle body) {
        return world.GetComponent<Components::SkeletonRef>(body)->runtimeId;
    };
    const auto gpuHandled = [&](ECS::EntityHandle body) {
        return m_Services->GetGPUAnimationDataStore().IsGPUHandled(runtimeOf(body));
    };
    for (int frame = 0; frame < kFrames / 2; ++frame)
        runFrame();
    ASSERT_NE(runtimeOf(walker.Body), runtimeOf(cloak)) << "premise: each mesh has its own runtime";
    ASSERT_TRUE(gpuHandled(walker.Body)) << "premise: with no chain the kernel poses the first mesh";
    ASSERT_TRUE(gpuHandled(cloak)) << "premise: with no chain the kernel poses the second mesh";

    Components::SwingChain chain{};
    chain.RootHumanBone = Animation::HumanBone::RightLowerArm;
    chain.SetLastBoneName(kHandBoneKey);
    const ECS::EntityHandle chainEntity = world.CreateEntity();
    world.AddComponentImmediate(chainEntity, Components::Parent{walker.Root});
    world.AddComponentImmediate(chainEntity, chain);
    const auto& store = Engine::Renderer::SkeletonStore::Instance();
    int checkedFrames = 0;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        runFrame();
        if (world.GetComponent<Components::SwingChainStatus>(chainEntity)->State != Components::SwingBindState::Bound)
            continue;
        EXPECT_FALSE(gpuHandled(walker.Body)) << "frame " << frame;
        EXPECT_FALSE(gpuHandled(cloak)) << "frame " << frame;
        const std::vector<float> bodyRows = store.GetRuntime(runtimeOf(walker.Body))->CompactSkinMatrices;
        const std::vector<float> cloakRows = store.GetRuntime(runtimeOf(cloak))->CompactSkinMatrices;
        EXPECT_EQ(bodyRows, cloakRows) << "frame " << frame;
        ++checkedFrames;
    }
    ASSERT_GE(checkedFrames, kFrames / 2) << "premise: the chain binds";

    world.DestroyEntityImmediate(chainEntity);
    for (int frame = 0; frame < kFrames / 2; ++frame)
        runFrame();
    EXPECT_TRUE(gpuHandled(cloak));
}
