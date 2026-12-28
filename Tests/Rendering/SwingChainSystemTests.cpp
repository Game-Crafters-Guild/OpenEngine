#include "Animation/Swing/SwingChainSolver.h"
#include "BoneSocketResolveTestAccess.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Animation/SwingChain.h"
#include "Components/Animation/SwingShape.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "ECSModules/Rendering/Systems/SwingChainSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Systems/BoneSocketResolutions.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include <gtest/gtest.h>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <vector>

using namespace GameEngine;
using Engine::Renderer::BoneSocketResolutions;
using Engine::Renderer::BoneSocketResolveSystem;
using Engine::Renderer::SkeletonStore;
using Engine::Renderer::SwingChainSystem;
using Mathematics::Matrix4x4;

namespace GameEngine::Engine::Renderer
{
// The counts of SwingChainSystem, for its tests.
struct SwingChainSystemTestAccess
{
    static uint32 AwakeCharacters(const SwingChainSystem& system) { return system.m_AwakeCharacters; }
    static size_t Characters(const SwingChainSystem& system) { return system.m_Characters.size(); }
};
} // namespace GameEngine::Engine::Renderer

using Engine::Renderer::SwingChainSystemTestAccess;

namespace
{

constexpr uint32 kRoot = 0;
constexpr uint32 kHead = 1;
constexpr uint32 kBraid1 = 2;
constexpr uint32 kBraid3 = 4;
constexpr uint32 kBead = 5;
constexpr uint32 kEar = 6;
constexpr uint32 kBones = 7;
constexpr float kFrameSeconds = 1.0f / 60.0f;

// Root -> Head -> Braid1 -> Braid2 -> Braid3 -> Bead, and Head -> Ear. The chain runs Braid1 to Braid3; Bead is a skin
// joint below it that is not in the chain; Ear and the others are not below it.
const std::vector<int32> kParents = {-1, 0, 1, 2, 3, 4, 1};
const std::vector<glm::vec3> kRestTranslations = {{0.0f, 0.0f, 0.0f},  {0.0f, 1.6f, 0.0f},  {0.0f, -0.1f, 0.0f},
                                                  {0.0f, -0.1f, 0.0f}, {0.0f, -0.1f, 0.0f}, {0.0f, -0.1f, 0.0f},
                                                  {0.1f, 0.0f, 0.0f}};

// The frames of the bones in mesh space with the head turned by `headTurn` radians about Z and moved by `headShift`.
std::vector<glm::mat4> PoseFrames(float headTurn, float headShift = 0.0f)
{
    std::vector<glm::mat4> frames(kBones);
    for (uint32 bone = 0; bone < kBones; ++bone)
    {
        glm::mat4 local = glm::translate(glm::mat4(1.0f), kRestTranslations[bone]);
        if (bone == kHead)
            local = glm::rotate(glm::translate(local, glm::vec3(headShift, 0.0f, 0.0f)), headTurn, glm::vec3(0, 0, 1));
        frames[bone] = kParents[bone] < 0 ? local : frames[kParents[bone]] * local;
    }
    return frames;
}

uint32 MakeSkeleton()
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(kBones);
    auto* skeleton = store.Get(skeletonId);
    skeleton->Parent = kParents;
    skeleton->RestTranslation.clear();
    skeleton->RestRotation.clear();
    skeleton->RestScale.clear();
    const std::vector<glm::mat4> rest = PoseFrames(0.0f);
    skeleton->InverseBind.assign(kBones * 16u, 0.0f);
    for (uint32 bone = 0; bone < kBones; ++bone)
    {
        const glm::vec3& t = kRestTranslations[bone];
        skeleton->RestTranslation.insert(skeleton->RestTranslation.end(), {t.x, t.y, t.z});
        skeleton->RestRotation.insert(skeleton->RestRotation.end(), {0, 0, 0, 1});
        skeleton->RestScale.insert(skeleton->RestScale.end(), {1, 1, 1});
        const glm::mat4 inverseBind = glm::inverse(rest[bone]);
        std::copy_n(&inverseBind[0][0], 16, skeleton->InverseBind.data() + bone * 16u);
    }
    skeleton->SkinJointCount = kBones;
    skeleton->JointNodes = {0, 1, 2, 3, 4, 5, 6};
    skeleton->BoneNames = {"Root", "Head", "Braid1", "Braid2", "Braid3", "Bead", "Ear"};
    skeleton->BuildBoneNameLookup();
    return skeletonId;
}

// What a producer of the pose writes: every palette row and every watched frame, from the same frames.
void Produce(uint32 runtimeId, float headTurn, float headShift = 0.0f)
{
    auto& store = SkeletonStore::Instance();
    const std::vector<glm::mat4> frames = PoseFrames(headTurn, headShift);
    const std::vector<glm::mat4> rest = PoseFrames(0.0f);
    std::vector<float>& rows = *store.WriteRuntimePalette(runtimeId);
    rows.resize(kBones * 16u);
    for (uint32 bone = 0; bone < kBones; ++bone)
    {
        const glm::mat4 row = frames[bone] * glm::inverse(rest[bone]);
        std::copy_n(&row[0][0], 16, rows.data() + bone * 16u);
    }
    auto& runtime = *store.GetRuntime(runtimeId);
    for (size_t watched = 0; watched < runtime.WatchedBones.size(); ++watched)
        runtime.WatchedBoneInMesh[watched] = Matrix4x4(frames[runtime.WatchedBones[watched].Bone]);
    ++runtime.WatchedFrame;
}

glm::vec3 RowPlace(const std::vector<float>& rows, uint32 bone)
{
    // A row times the rest frame is the drawn frame of the bone.
    const glm::mat4 row = glm::make_mat4(rows.data() + bone * 16u);
    return glm::vec3((row * PoseFrames(0.0f)[bone])[3]);
}

Components::SwingChain BraidChain()
{
    Components::SwingChain chain{};
    chain.SetRootBoneName("Braid1");
    chain.SetLastBoneName("Braid3");
    return chain;
}

// A character with a SkeletonRef, a WorldTransform and a chain from Braid1 to Braid3 on a child entity.
void AddBody(ECS::World& world, ECS::EntityHandle& body, ECS::EntityHandle& chain, uint32& runtimeId)
{
    const uint32 skeletonId = MakeSkeleton();
    runtimeId = SkeletonStore::Instance().CreateRuntime(skeletonId);
    body = world.CreateEntity();
    world.AddComponentImmediate(body, Components::MakeName("Knight"));
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = skeletonId;
    skeletonRef.runtimeId = runtimeId;
    world.AddComponentImmediate(body, skeletonRef);
    world.AddComponentImmediate(body, Components::WorldTransform{});
    chain = world.CreateEntity();
    world.AddComponentImmediate(chain, Components::Parent{body});
    world.AddComponentImmediate(chain, BraidChain());
}

// A character with a SkeletonRef, a WorldTransform and one chain from Braid1 to Braid3, run by the resolve pass, a
// producer and the swing system, in the schedule's order.
struct Rig
{
    ECS::World World;
    std::shared_ptr<BoneSocketResolutions> Resolutions = std::make_shared<BoneSocketResolutions>();
    BoneSocketResolveSystem Resolver{Resolutions};
    SwingChainSystem Swing;
    ECS::EntityHandle Body;
    ECS::EntityHandle Chain;
    uint32 RuntimeId = 0;

    explicit Rig(Engine::Renderer::RenderServices* renderServices = nullptr) : Swing{Resolutions, renderServices}
    {
        AddBody(World, Body, Chain, RuntimeId);
    }

    // One frame: the resolve pass, a producer when `headTurn` is set, then the swing.
    void Frame(float seconds, std::optional<float> headTurn, float headShift = 0.0f)
    {
        World.SwapLifecycleEvents();
        Resolver.Update(World, 0.0f);
        if (headTurn)
            Produce(RuntimeId, *headTurn, headShift);
        Swing.Update(World, seconds);
    }

    std::vector<float> Rows() const
    {
        return SkeletonStore::Instance().GetRuntime(RuntimeId)->CompactSkinMatrices;
    }

    Matrix4x4 WatchedFrameOf(uint32 bone) const
    {
        const auto& runtime = *SkeletonStore::Instance().GetRuntime(RuntimeId);
        for (size_t watched = 0; watched < runtime.WatchedBones.size(); ++watched)
            if (runtime.WatchedBones[watched].Bone == bone)
                return runtime.WatchedBoneInMesh[watched];
        return Matrix4x4::Identity();
    }

    void MoveTo(const Mathematics::Vector3& place, float turnAboutZ = 0.0f)
    {
        auto& worldTransform = *World.GetComponentForWrite<Components::WorldTransform>(Body);
        worldTransform.Position = Mathematics::WorldPosition::FromVector3(place);
        worldTransform.Basis = Mathematics::Matrix3x3(glm::mat3(glm::rotate(glm::mat4(1.0f), turnAboutZ, glm::vec3(0, 0, 1))));
    }
};

std::vector<float> ProducedRows(float headTurn)
{
    const std::vector<glm::mat4> frames = PoseFrames(headTurn);
    const std::vector<glm::mat4> rest = PoseFrames(0.0f);
    std::vector<float> rows(kBones * 16u);
    for (uint32 bone = 0; bone < kBones; ++bone)
    {
        const glm::mat4 row = frames[bone] * glm::inverse(rest[bone]);
        std::copy_n(&row[0][0], 16, rows.data() + bone * 16u);
    }
    return rows;
}

bool SameRow(const std::vector<float>& a, const std::vector<float>& b, uint32 bone)
{
    return std::equal(a.begin() + bone * 16u, a.begin() + bone * 16u + 16u, b.begin() + bone * 16u);
}

// Swings the braid: the head turns back and forth for `frames` frames.
void Shake(Rig& rig, int frames)
{
    for (int frame = 0; frame < frames; ++frame)
        rig.Frame(kFrameSeconds, 0.8f * std::sin(static_cast<float>(frame) * 0.4f));
}

} // namespace

// The chain's rows and the row of the skin joint below it swing; no other row changes. A socket reads the swung frame.
TEST(SwingChainSystem, ChainRowsSwingAndNoOtherRowChanges)
{
    Rig rig;
    rig.Frame(kFrameSeconds, 0.0f);
    ASSERT_EQ(SwingChainSystemTestAccess::Characters(rig.Swing), 1u);
    Shake(rig, 20);
    const float headTurn = 0.8f * std::sin(19.0f * 0.4f);
    const std::vector<float> rows = rig.Rows();
    const std::vector<float> animated = ProducedRows(headTurn);
    for (uint32 bone : {kRoot, kHead, kEar})
        EXPECT_TRUE(SameRow(rows, animated, bone)) << "bone " << bone;
    for (uint32 bone : {kBraid1 + 1, kBraid3, kBead})
        EXPECT_GT(glm::length(RowPlace(rows, bone) - RowPlace(animated, bone)), 1.0e-3f) << "bone " << bone;
    // The bead keeps its place below the swung Braid3.
    EXPECT_NEAR(glm::length(RowPlace(rows, kBead) - RowPlace(rows, kBraid3)), 0.1f, 1.0e-4f);
    // The watched frame of a chain joint is the swung frame that its row draws.
    const glm::vec3 watched(rig.WatchedFrameOf(kBraid3).GetGLM()[3]);
    EXPECT_LT(glm::length(watched - RowPlace(rows, kBraid3)), 1.0e-5f);
}

// At 0 seconds the drawn pose holds while the producer writes the same pose, and nothing is awake.
TEST(SwingChainSystem, PauseHoldsThePicture)
{
    Rig rig;
    rig.Frame(kFrameSeconds, 0.0f);
    Shake(rig, 20);
    const float headTurn = 0.8f * std::sin(19.0f * 0.4f);
    rig.Frame(0.0f, headTurn);
    const std::vector<float> held = rig.Rows();
    for (int frame = 0; frame < 5; ++frame)
    {
        rig.Frame(0.0f, headTurn);
        EXPECT_EQ(rig.Rows(), held);
        EXPECT_EQ(SwingChainSystemTestAccess::AwakeCharacters(rig.Swing), 0u);
    }
}

// A paused graph above the character holds its chains while the world's seconds run.
TEST(SwingChainSystem, PausedGraphHoldsItsChains)
{
    Rig rig;
    Components::Animator animator{};
    rig.World.AddComponentImmediate(rig.Body, animator);
    rig.Frame(kFrameSeconds, 0.0f);
    Shake(rig, 20);
    const float headTurn = 0.8f * std::sin(19.0f * 0.4f);
    rig.World.GetComponentForWrite<Components::Animator>(rig.Body)->graphPaused = true;
    rig.Frame(kFrameSeconds, headTurn);
    const std::vector<float> held = rig.Rows();
    for (int frame = 0; frame < 5; ++frame)
    {
        rig.Frame(kFrameSeconds, headTurn);
        EXPECT_EQ(rig.Rows(), held);
    }
    // No producer writes while the graph pauses: the chain still holds.
    for (int frame = 0; frame < 5; ++frame)
    {
        rig.Frame(kFrameSeconds, std::nullopt);
        EXPECT_EQ(rig.Rows(), held);
    }
}

// A producer that writes every third frame: on the frames between, the target is the last animated pose, not the
// rest pose and not the swing's own rows. The bits equal those of a producer that writes the held pose every frame.
TEST(SwingChainSystem, AFrameWithoutAProducerTargetsTheLastAnimatedPose)
{
    Rig sparse;
    Rig every;
    for (int frame = 0; frame < 120; ++frame)
    {
        const int written = frame - frame % 3;
        const float headTurn = 0.8f * std::sin(static_cast<float>(written) * 0.2f);
        sparse.Frame(kFrameSeconds, frame % 3 == 0 ? std::optional<float>(headTurn) : std::nullopt);
        every.Frame(kFrameSeconds, headTurn);
        ASSERT_EQ(sparse.Rows(), every.Rows()) << "frame " << frame;
    }
}

// A socket added in a frame without a producer changes the watch list: the chain keeps the last animated pose as its
// target, not its own swung pose.
TEST(SwingChainSystem, ANewWatchInAFrameWithoutAProducerKeepsTheAnimatedTarget)
{
    Rig sparse;
    Rig every;
    for (int frame = 0; frame < 60; ++frame)
    {
        if (frame == 31)
            for (Rig* rig : {&sparse, &every})
            {
                const ECS::EntityHandle socket = rig->World.CreateEntity();
                rig->World.AddComponentImmediate(socket, Components::Parent{rig->Body});
                Components::BoneSocket boneSocket{};
                boneSocket.SetBoneName("Head");
                rig->World.AddComponentImmediate(socket, boneSocket);
            }
        const int written = frame - frame % 3;
        const float headTurn = 0.8f * std::sin(static_cast<float>(written) * 0.2f);
        sparse.Frame(kFrameSeconds, frame % 3 == 0 ? std::optional<float>(headTurn) : std::nullopt);
        every.Frame(kFrameSeconds, headTurn);
        ASSERT_EQ(sparse.Rows(), every.Rows()) << "frame " << frame;
    }
}

// A still character sleeps after the solver's quiet steps and takes no step; a new pose or a move of the character
// wakes it.
TEST(SwingChainSystem, AStillCharacterSleepsAndWakes)
{
    Rig rig;
    // A turned frame away from the origin: its frame times its own inverse is not the identity bit for bit.
    rig.MoveTo(Mathematics::Vector3(1.3f, 0.0f, 0.7f), 0.3f);
    rig.Frame(kFrameSeconds, 0.0f);
    Shake(rig, 20);
    for (uint32 frame = 0; frame < 20u * Animation::SwingChainSolver::kQuietStepsToSleep; ++frame)
        rig.Frame(kFrameSeconds, 0.0f);
    EXPECT_EQ(SwingChainSystemTestAccess::AwakeCharacters(rig.Swing), 0u);
    const std::vector<float> asleep = rig.Rows();
    rig.Frame(kFrameSeconds, 0.0f);
    EXPECT_EQ(rig.Rows(), asleep);
    rig.Frame(kFrameSeconds, 0.5f);
    EXPECT_EQ(SwingChainSystemTestAccess::AwakeCharacters(rig.Swing), 1u);
    for (uint32 frame = 0; frame < 20u * Animation::SwingChainSolver::kQuietStepsToSleep; ++frame)
        rig.Frame(kFrameSeconds, 0.5f);
    EXPECT_EQ(SwingChainSystemTestAccess::AwakeCharacters(rig.Swing), 0u);
    rig.MoveTo(Mathematics::Vector3(1.5f, 0.0f, 0.7f), 0.3f);
    rig.Frame(kFrameSeconds, 0.5f);
    EXPECT_EQ(SwingChainSystemTestAccess::AwakeCharacters(rig.Swing), 1u);
}

// A character on its side sleeps with the braid fallen away from the animated pose; a producer that writes the same
// pose each frame does not take the braid back to it.
TEST(SwingChainSystem, ASleepingChainKeepsItsPoseWhileTheProducerWrites)
{
    Rig rig;
    rig.MoveTo(Mathematics::Vector3(0.0f, 0.0f, 0.0f), 1.5707963f);
    for (uint32 frame = 0; frame < 40u * Animation::SwingChainSolver::kQuietStepsToSleep; ++frame)
        rig.Frame(kFrameSeconds, 0.0f);
    ASSERT_EQ(SwingChainSystemTestAccess::AwakeCharacters(rig.Swing), 0u);
    rig.Frame(kFrameSeconds, 0.0f);
    EXPECT_GT(glm::length(RowPlace(rig.Rows(), kBraid3) - RowPlace(ProducedRows(0.0f), kBraid3)), 1.0e-3f);
}

// A chain that another character's new chain rebinds keeps its swing: its rows follow a world without the other one.
TEST(SwingChainSystem, AnotherCharactersNewChainKeepsTheSwing)
{
    Rig rig;
    Rig alone;
    for (int frame = 0; frame < 40; ++frame)
    {
        if (frame == 20)
        {
            ECS::EntityHandle body;
            ECS::EntityHandle chain;
            uint32 runtimeId = 0;
            AddBody(rig.World, body, chain, runtimeId);
        }
        const float headTurn = 0.8f * std::sin(static_cast<float>(frame) * 0.4f);
        rig.Frame(kFrameSeconds, headTurn);
        alone.Frame(kFrameSeconds, headTurn);
        ASSERT_EQ(rig.Rows(), alone.Rows()) << "frame " << frame;
    }
}

// Gravity pulls in the space of the character: a character turned on its side lets the braid fall toward the
// world's down, which is sideways in the character's space.
TEST(SwingChainSystem, GravityPullsInTheCharactersSpace)
{
    Rig rig;
    rig.MoveTo(Mathematics::Vector3(0.0f, 0.0f, 0.0f), 1.5707963f);
    for (int frame = 0; frame < 120; ++frame)
        rig.Frame(kFrameSeconds, 0.0f);
    // Turned +90 degrees about Z, the world's down is -X in the character's space.
    const std::vector<float> rows = rig.Rows();
    EXPECT_LT(RowPlace(rows, kBraid3).x - RowPlace(ProducedRows(0.0f), kBraid3).x, -0.02f);
}

// A jump of one meter, shorter than the character, is a fast frame and no teleport: the chain swings from it, every
// joint stays finite, keeps its length and stays inside its cone, and the chain settles where a chain that did not jump settles.
TEST(SwingChainSystem, AJumpShorterThanTheCharacterKeepsTheLimitsAndSettles)
{
    Rig jumped;
    Rig still;
    for (int frame = 0; frame < 30; ++frame)
    {
        jumped.Frame(kFrameSeconds, 0.3f);
        still.Frame(kFrameSeconds, 0.3f);
    }
    jumped.MoveTo(Mathematics::Vector3(1.0f, 0.0f, 0.0f));
    const float largestSwing = glm::radians(Animation::SwingSettingsForKind(Animation::SwingKind::Braid).LargestSwingDegrees);
    const std::vector<float> animated = ProducedRows(0.3f);
    for (int frame = 0; frame < 300; ++frame)
    {
        jumped.Frame(kFrameSeconds, 0.3f);
        still.Frame(kFrameSeconds, 0.3f);
        const std::vector<float> rows = jumped.Rows();
        for (float value : rows)
            ASSERT_TRUE(std::isfinite(value));
        if (frame == 0)
            EXPECT_GT(glm::length(RowPlace(rows, kBead) - RowPlace(animated, kBead)), 0.01f) << "the jump reset the chain";
        for (uint32 bone = kBraid1 + 1; bone <= kBead; ++bone)
        {
            const glm::vec3 link = RowPlace(rows, bone) - RowPlace(rows, bone - 1);
            const glm::vec3 animatedLink = RowPlace(animated, bone) - RowPlace(animated, bone - 1);
            EXPECT_NEAR(glm::length(link), 0.1f, 0.0005f) << "bone " << bone << " frame " << frame;
            const float angle = std::acos(std::clamp(glm::dot(glm::normalize(link), glm::normalize(animatedLink)), -1.0f, 1.0f));
            EXPECT_LE(angle, largestSwing + 0.02f) << "bone " << bone << " frame " << frame;
        }
    }
    // 300 frames are 5 s, about 40 half-lives of a braid: both are asleep where the pose and gravity hold them.
    EXPECT_EQ(SwingChainSystemTestAccess::AwakeCharacters(jumped.Swing), 0u);
    const std::vector<float> jumpedRows = jumped.Rows();
    const std::vector<float> stillRows = still.Rows();
    for (uint32 bone = 0; bone < kBones; ++bone)
        EXPECT_LT(glm::length(RowPlace(jumpedRows, bone) - RowPlace(stillRows, bone)), 1.0e-3f) << "bone " << bone;
}

// Two worlds of the same frames give the same bits: no state is shared between worlds or systems.
TEST(SwingChainSystem, TwoWorldsGiveTheSameBits)
{
    Rig first;
    Rig second;
    for (int frame = 0; frame < 90; ++frame)
    {
        const float headTurn = 0.8f * std::sin(static_cast<float>(frame) * 0.3f);
        first.Frame(kFrameSeconds, headTurn);
        second.Frame(kFrameSeconds, headTurn);
    }
    EXPECT_EQ(first.Rows(), second.Rows());
}

// A removed chain releases its joints: the rows are the producer's again and the system holds no character.
TEST(SwingChainSystem, ARemovedChainLeavesTheAnimatedRows)
{
    Rig rig;
    rig.Frame(kFrameSeconds, 0.0f);
    Shake(rig, 20);
    rig.World.DestroyEntityImmediate(rig.Chain);
    rig.Frame(kFrameSeconds, 0.4f);
    EXPECT_EQ(SwingChainSystemTestAccess::Characters(rig.Swing), 0u);
    EXPECT_EQ(rig.Rows(), ProducedRows(0.4f));
}

// An edit of a bound chain shows in the next frame, and the swing goes on from where it is: no reset to the animated
// pose. A twin rig without the edit is the reference.
TEST(SwingChainSystem, ASettingsEditShowsInTheNextFrameAndKeepsTheSwing)
{
    Rig edited;
    Rig twin;
    Shake(edited, 12);
    Shake(twin, 12);
    // The braid swings at its 70 degree limit here, so a smaller limit shows at once. The bead follows the turn of
    // Braid3, the joint that aims at the tip.
    edited.World.GetComponentForWrite<Components::SwingChain>(edited.Chain)->LargestSwingDegrees = 60.0f;
    // The drawn pose is the start of the last fixed step, so the step of the next frame shows one frame later.
    const float headTurn = 0.8f * std::sin(12.0f * 0.4f);
    for (int frame = 0; frame < 2; ++frame)
    {
        edited.Frame(kFrameSeconds, headTurn);
        twin.Frame(kFrameSeconds, headTurn);
    }
    const glm::vec3 animatedTip = RowPlace(ProducedRows(headTurn), kBead);
    const glm::vec3 twinTip = RowPlace(twin.Rows(), kBead);
    const glm::vec3 editedTip = RowPlace(edited.Rows(), kBead);
    EXPECT_GT(glm::length(editedTip - twinTip), 1.0e-6f) << "the edit does not show";
    EXPECT_LT(glm::length(editedTip - twinTip), 0.25f * glm::length(twinTip - animatedTip)) << "the edit reset the swing";
}

// A weight of 0 set on a bound chain gives the animated rows from the next frame; a weight of 1 swings it again.
TEST(SwingChainSystem, AWeightEditOfABoundChainShowsInTheNextFrame)
{
    Rig rig;
    Shake(rig, 12);
    rig.World.GetComponentForWrite<Components::SwingChain>(rig.Chain)->Weight = 0.0f;
    rig.Frame(kFrameSeconds, 0.4f);
    EXPECT_EQ(SwingChainSystemTestAccess::Characters(rig.Swing), 0u);
    EXPECT_EQ(rig.Rows(), ProducedRows(0.4f));
    rig.World.GetComponentForWrite<Components::SwingChain>(rig.Chain)->Weight = 1.0f;
    rig.Frame(kFrameSeconds, 0.4f);
    EXPECT_EQ(SwingChainSystemTestAccess::Characters(rig.Swing), 1u);
}

// The chains bind at the bind pose, wherever the animation is at the first frame: a chain first seen with the head
// turned settles where a chain first seen at rest settles.
TEST(SwingChainSystem, AChainFirstSeenMidAnimationSettlesAsOneSeenAtRest)
{
    Rig turnedFirst;
    Rig restFirst;
    turnedFirst.MoveTo(Mathematics::Vector3(0.0f, 0.0f, 0.0f), 1.5707963f);
    restFirst.MoveTo(Mathematics::Vector3(0.0f, 0.0f, 0.0f), 1.5707963f);
    restFirst.Frame(kFrameSeconds, 0.0f);
    for (int frame = 0; frame < 300; ++frame)
    {
        turnedFirst.Frame(kFrameSeconds, 0.6f);
        restFirst.Frame(kFrameSeconds, 0.6f);
    }
    const std::vector<float> turned = turnedFirst.Rows();
    const std::vector<float> rest = restFirst.Rows();
    for (uint32 bone = 0; bone < kBones; ++bone)
        EXPECT_LT(glm::length(RowPlace(turned, bone) - RowPlace(rest, bone)), 1.0e-3f) << "bone " << bone;
}

// A socket added on the head after the chain bound changes the watched joints, not the chains: the chain swings its
// own joints and the head row stays the producer's.
TEST(SwingChainSystem, ANewWatchKeepsTheChainOnItsJoints)
{
    Rig rig;
    rig.Frame(kFrameSeconds, 0.0f);
    Shake(rig, 10);
    const ECS::EntityHandle socket = rig.World.CreateEntity();
    rig.World.AddComponentImmediate(socket, Components::Parent{rig.Body});
    Components::BoneSocket boneSocket{};
    boneSocket.SetBoneName("Head");
    rig.World.AddComponentImmediate(socket, boneSocket);
    Shake(rig, 10);
    const float headTurn = 0.8f * std::sin(9.0f * 0.4f);
    const std::vector<float> rows = rig.Rows();
    const std::vector<float> animated = ProducedRows(headTurn);
    for (uint32 bone : {kRoot, kHead, kEar})
        EXPECT_TRUE(SameRow(rows, animated, bone)) << "bone " << bone;
    EXPECT_GT(glm::length(RowPlace(rows, kBraid3) - RowPlace(animated, kBraid3)), 1.0e-3f);
    const glm::vec3 head(rig.WatchedFrameOf(kHead).GetGLM()[3]);
    EXPECT_LT(glm::length(head - RowPlace(animated, kHead)), 1.0e-6f);
}

// A move longer than the character's height resets the chains to the animated pose.
TEST(SwingChainSystem, ATeleportResetsTheChain)
{
    Rig rig;
    rig.Frame(kFrameSeconds, 0.0f);
    Shake(rig, 20);
    const float headTurn = 0.8f * std::sin(19.0f * 0.4f);
    ASSERT_GT(glm::length(RowPlace(rig.Rows(), kBraid3) - RowPlace(ProducedRows(headTurn), kBraid3)), 0.01f);
    rig.MoveTo(Mathematics::Vector3(10.0f, 0.0f, 0.0f));
    rig.Frame(kFrameSeconds, headTurn);
    EXPECT_LT(glm::length(RowPlace(rig.Rows(), kBraid3) - RowPlace(ProducedRows(headTurn), kBraid3)), 0.002f);
}

// A weight of 0.5 draws the chain between the animated pose and the full swing.
TEST(SwingChainSystem, AHalfWeightDrawsBetweenTheAnimatedPoseAndTheFullSwing)
{
    Rig full;
    Rig half;
    half.World.GetComponentForWrite<Components::SwingChain>(half.Chain)->Weight = 0.5f;
    Shake(full, 12);
    Shake(half, 12);
    const glm::vec3 animatedTip = RowPlace(ProducedRows(0.8f * std::sin(11.0f * 0.4f)), kBead);
    const float fullOffset = glm::length(RowPlace(full.Rows(), kBead) - animatedTip);
    const float halfOffset = glm::length(RowPlace(half.Rows(), kBead) - animatedTip);
    ASSERT_GT(fullOffset, 1.0e-3f) << "the chain does not swing";
    EXPECT_GT(halfOffset, 0.2f * fullOffset);
    EXPECT_LT(halfOffset, 0.8f * fullOffset);
}

// A swinging chain tells the renderer that the palette changed, also in a frame in which no producer writes.
TEST(SwingChainSystem, ASwingingChainTellsTheRendererThatThePaletteChanged)
{
    Engine::Renderer::RenderServices services;
    Rig rig(&services);
    Shake(rig, 6);
    const auto before = services.ReadShadowCasterContentVersion(rig.World.GetWorldId());
    rig.Frame(kFrameSeconds, std::nullopt);
    EXPECT_GT(services.ReadShadowCasterContentVersion(rig.World.GetWorldId()), before);
}

// A chain of weight 0 keeps the animated pose and costs no character.
TEST(SwingChainSystem, AChainOfWeightZeroCostsNothing)
{
    Rig rig;
    rig.World.GetComponentForWrite<Components::SwingChain>(rig.Chain)->Weight = 0.0f;
    rig.Frame(kFrameSeconds, 0.0f);
    Shake(rig, 10);
    EXPECT_EQ(SwingChainSystemTestAccess::Characters(rig.Swing), 0u);
    EXPECT_EQ(rig.Rows(), ProducedRows(0.8f * std::sin(9.0f * 0.4f)));
}

// Two meshes of one skeleton under one Animator: the resolve pass names the second runtime beside the chain, and the
// swing writes the same rows into both palettes.
TEST(SwingChainSystem, TwoMeshesOfOneSkeletonGetTheSameRows)
{
    ECS::World world;
    auto resolutions = std::make_shared<BoneSocketResolutions>();
    BoneSocketResolveSystem resolver{resolutions};
    SwingChainSystem swing{resolutions, nullptr};
    const uint32 skeletonId = MakeSkeleton();
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Components::Animator{});
    uint32 runtimes[2] = {};
    for (uint32& runtimeId : runtimes)
    {
        runtimeId = SkeletonStore::Instance().CreateRuntime(skeletonId);
        const ECS::EntityHandle mesh = world.CreateEntity();
        world.AddComponentImmediate(mesh, Components::Parent{root});
        Components::SkeletonRef skeletonRef{};
        skeletonRef.skeletonId = skeletonId;
        skeletonRef.runtimeId = runtimeId;
        world.AddComponentImmediate(mesh, skeletonRef);
    }
    const ECS::EntityHandle chain = world.CreateEntity();
    world.AddComponentImmediate(chain, Components::Parent{root});
    world.AddComponentImmediate(chain, BraidChain());
    for (int frame = 0; frame < 30; ++frame)
    {
        world.SwapLifecycleEvents();
        resolver.Update(world, 0.0f);
        const float headTurn = 0.8f * std::sin(static_cast<float>(frame) * 0.4f);
        Produce(runtimes[0], headTurn);
        Produce(runtimes[1], headTurn);
        swing.Update(world, kFrameSeconds);
    }
    ASSERT_EQ(resolutions->Chains.size(), 1u);
    ASSERT_EQ(resolutions->Chains[0].OtherRuntimes.size(), 1u);
    EXPECT_EQ(resolutions->Chains[0].OtherRuntimes[0].RuntimeId, runtimes[1]);
    const std::vector<float> first = SkeletonStore::Instance().GetRuntime(runtimes[0])->CompactSkinMatrices;
    const std::vector<float> second = SkeletonStore::Instance().GetRuntime(runtimes[1])->CompactSkinMatrices;
    EXPECT_EQ(first, second);
    EXPECT_FALSE(SameRow(first, ProducedRows(0.8f * std::sin(29.0f * 0.4f)), kBraid3));
}

// Many characters in one world, with the schedule's order of resolve, producer and swing.
struct Crowd
{
    ECS::World World;
    std::shared_ptr<BoneSocketResolutions> Resolutions = std::make_shared<BoneSocketResolutions>();
    BoneSocketResolveSystem Resolver{Resolutions};
    SwingChainSystem Swing{Resolutions, nullptr};
    std::vector<uint32> Runtimes;

    explicit Crowd(size_t count)
    {
        for (size_t body = 0; body < count; ++body)
        {
            ECS::EntityHandle entity;
            ECS::EntityHandle chain;
            uint32 runtimeId = 0;
            AddBody(World, entity, chain, runtimeId);
            Runtimes.push_back(runtimeId);
        }
    }

    void Produce(int frame)
    {
        World.SwapLifecycleEvents();
        Resolver.Update(World, 0.0f);
        for (size_t body = 0; body < Runtimes.size(); ++body)
            ::Produce(Runtimes[body], 0.8f * std::sin(static_cast<float>(frame) * 0.4f + static_cast<float>(body)));
    }

    std::vector<float> AllRows() const
    {
        std::vector<float> rows;
        for (uint32 runtimeId : Runtimes)
        {
            const std::vector<float>& palette = SkeletonStore::Instance().GetRuntime(runtimeId)->CompactSkinMatrices;
            rows.insert(rows.end(), palette.begin(), palette.end());
        }
        return rows;
    }
};

// The characters step on the world's workers; one and eight workers give the same bits.
TEST(SwingChainSystem, OneAndEightWorkersGiveTheSameBits)
{
    JobSystem::WorkStealingThreadPool onePool(1);
    JobSystem::WorkStealingThreadPool eightPool(8);
    Crowd one(16);
    Crowd eight(16);
    one.World.SetJobSystem(&onePool);
    eight.World.SetJobSystem(&eightPool);
    for (int frame = 0; frame < 60; ++frame)
    {
        one.Produce(frame);
        one.Swing.Update(one.World, kFrameSeconds);
        eight.Produce(frame);
        eight.Swing.Update(eight.World, kFrameSeconds);
    }
    EXPECT_EQ(one.AllRows(), eight.AllRows());
}

// A warm frame of forty characters on eight workers allocates nothing, and a world with no chain does nothing.
TEST(SwingChainSystem, AWarmFrameAllocatesNothing)
{
    JobSystem::WorkStealingThreadPool pool(8);
    Crowd crowd(40);
    crowd.World.SetJobSystem(&pool);
    for (int frame = 0; frame < 10; ++frame)
    {
        crowd.Produce(frame);
        crowd.Swing.Update(crowd.World, kFrameSeconds);
    }
    ASSERT_EQ(SwingChainSystemTestAccess::Characters(crowd.Swing), 40u);
    for (int frame = 10; frame < 15; ++frame)
    {
        crowd.Produce(frame);
        Memory::AllocationCountScope scope(Memory::CountWindow::Process);
        crowd.Swing.Update(crowd.World, kFrameSeconds);
        EXPECT_EQ(scope.Count(), 0u) << "frame " << frame;
    }

    ECS::World empty;
    auto resolutions = std::make_shared<BoneSocketResolutions>();
    SwingChainSystem swing{resolutions, nullptr};
    Memory::AllocationCountScope scope(Memory::CountWindow::Process);
    swing.Update(empty, kFrameSeconds);
    EXPECT_EQ(scope.Count(), 0u);
}

// The resolve passes that one spawn of an unrelated parented entity starts in a world of forty bound characters. Each
// pass reads every chain.
TEST(SwingChainSystem, AnUnrelatedSpawnResolvesTheChainsOnce)
{
    Crowd crowd(40);
    for (int frame = 0; frame < 3; ++frame)
    {
        crowd.Produce(frame);
        crowd.Swing.Update(crowd.World, kFrameSeconds);
    }
    const uint64 before = Engine::Renderer::BoneSocketResolveSystemTestAccess::SwingResolveCount(crowd.Resolver);
    const ECS::EntityHandle lamp = crowd.World.CreateEntity();
    const ECS::EntityHandle flame = crowd.World.CreateEntity();
    crowd.World.AddComponentImmediate(flame, Components::Parent{lamp});
    crowd.Produce(3);
    crowd.Swing.Update(crowd.World, kFrameSeconds);
    const uint64 passes = Engine::Renderer::BoneSocketResolveSystemTestAccess::SwingResolveCount(crowd.Resolver) - before;
    RecordProperty("ChainsRead", static_cast<int>(passes * 40u));
    EXPECT_LE(passes, 1u);
}

namespace
{
// One character: an Animator over two meshes of one skeleton, each with its own runtime, run in the schedule's order.
struct TwoMeshCharacter
{
    ECS::World World;
    std::shared_ptr<BoneSocketResolutions> Resolutions = std::make_shared<BoneSocketResolutions>();
    BoneSocketResolveSystem Resolver{Resolutions};
    SwingChainSystem Swing{Resolutions, nullptr};
    ECS::EntityHandle Root;
    ECS::EntityHandle Meshes[2];
    uint32 Runtimes[2] = {};

    TwoMeshCharacter()
    {
        const uint32 skeletonId = MakeSkeleton();
        Root = World.CreateEntity();
        World.AddComponentImmediate(Root, Components::Animator{});
        for (int mesh = 0; mesh < 2; ++mesh)
        {
            Runtimes[mesh] = SkeletonStore::Instance().CreateRuntime(skeletonId);
            Meshes[mesh] = World.CreateEntity();
            World.AddComponentImmediate(Meshes[mesh], Components::Parent{Root});
            Components::SkeletonRef skeletonRef{};
            skeletonRef.skeletonId = skeletonId;
            skeletonRef.runtimeId = Runtimes[mesh];
            World.AddComponentImmediate(Meshes[mesh], skeletonRef);
        }
    }

    ECS::EntityHandle AddChain(ECS::EntityHandle parent)
    {
        const ECS::EntityHandle chain = World.CreateEntity();
        World.AddComponentImmediate(chain, Components::Parent{parent});
        World.AddComponentImmediate(chain, BraidChain());
        return chain;
    }

    // One frame: the resolve pass, the producer of each mesh, then the swing.
    void Frame(int frame) { Step(0.8f * std::sin(static_cast<float>(frame) * 0.4f)); }

    // One frame: the resolve pass, a producer of the meshes from `firstPosed` on when `headTurn` is set, the swing.
    void Step(std::optional<float> headTurn, int firstPosed = 0)
    {
        World.SwapLifecycleEvents();
        Resolver.Update(World, 0.0f);
        for (int mesh = firstPosed; headTurn && mesh < 2; ++mesh)
            Produce(Runtimes[mesh], *headTurn);
        Swing.Update(World, kFrameSeconds);
    }

    ECS::EntityHandle AddSocket(int mesh, const char* bone)
    {
        const ECS::EntityHandle socket = World.CreateEntity();
        World.AddComponentImmediate(socket, Components::Parent{Meshes[mesh]});
        Components::BoneSocket boneSocket{};
        boneSocket.SetBoneName(bone);
        World.AddComponentImmediate(socket, boneSocket);
        return socket;
    }

    Matrix4x4 WatchedFrameOf(int mesh, uint32 bone) const
    {
        const auto& runtime = *SkeletonStore::Instance().GetRuntime(Runtimes[mesh]);
        for (size_t watched = 0; watched < runtime.WatchedBones.size(); ++watched)
            if (runtime.WatchedBones[watched].Bone == bone)
                return runtime.WatchedBoneInMesh[watched];
        return Matrix4x4::Identity();
    }

    std::vector<float> Rows(int mesh) const
    {
        return SkeletonStore::Instance().GetRuntime(Runtimes[mesh])->CompactSkinMatrices;
    }

    std::vector<uint32> WatchedBonesOf(int mesh) const
    {
        std::vector<uint32> bones;
        for (const auto& watched : SkeletonStore::Instance().GetRuntime(Runtimes[mesh])->WatchedBones)
            bones.push_back(watched.Bone);
        return bones;
    }
};
} // namespace

// A chain under either mesh of a character, or under its Animator, swings the character: one head runtime, and both
// meshes draw the same swung rows.
TEST(SwingChainSystem, AChainUnderAnyMeshOfACharacterSwingsEveryMesh)
{
    std::vector<float> rows[3];
    for (int place = 0; place < 3; ++place)
    {
        TwoMeshCharacter character;
        const ECS::EntityHandle parent = place == 0 ? character.Root : character.Meshes[place - 1];
        character.AddChain(parent);
        for (int frame = 0; frame < 30; ++frame)
            character.Frame(frame);
        ASSERT_EQ(character.Resolutions->Chains.size(), 1u);
        EXPECT_EQ(character.Resolutions->Chains[0].RuntimeId, character.Runtimes[0]) << "place " << place;
        EXPECT_EQ(character.Rows(0), character.Rows(1)) << "place " << place;
        rows[place] = character.Rows(0);
    }
    EXPECT_FALSE(SameRow(rows[0], ProducedRows(0.8f * std::sin(29.0f * 0.4f)), kBraid3));
    EXPECT_EQ(rows[0], rows[1]);
    EXPECT_EQ(rows[0], rows[2]);
}

// Two chains of one character on the same joints, one under the Animator and one under the second mesh: both read
// SharedJoint and neither writes a palette.
TEST(SwingChainSystem, TwoChainsOnOneJointUnderTwoMeshesShareTheJoint)
{
    TwoMeshCharacter character;
    const ECS::EntityHandle first = character.AddChain(character.Root);
    const ECS::EntityHandle second = character.AddChain(character.Meshes[1]);
    for (int frame = 0; frame < 30; ++frame)
        character.Frame(frame);
    EXPECT_EQ(character.World.GetComponent<Components::SwingChainStatus>(first)->State,
              Components::SwingBindState::SharedJoint);
    EXPECT_EQ(character.World.GetComponent<Components::SwingChainStatus>(second)->State,
              Components::SwingBindState::SharedJoint);
    const std::vector<float> produced = ProducedRows(0.8f * std::sin(29.0f * 0.4f));
    EXPECT_EQ(character.Rows(0), produced);
    EXPECT_EQ(character.Rows(1), produced);
}

// A nested Animator that plays a graph over the second mesh poses a character of its own, as the graph system takes
// it out of the outer subtree: a chain under the outer Animator swings only the first mesh, and a chain under the
// nested one only the second.
TEST(SwingChainSystem, ANestedAnimatorThatPlaysAGraphIsACharacterOfItsOwn)
{
    TwoMeshCharacter character;
    Components::Animator rider{};
    rider.source = Components::AnimatorPlaybackSource::Graph;
    character.World.AddComponentImmediate(character.Meshes[1], rider);
    character.AddChain(character.Root);
    character.AddChain(character.Meshes[1]);
    character.Frame(0);
    ASSERT_EQ(character.Resolutions->Chains.size(), 2u);
    for (const Engine::Renderer::SwingResolution& chain : character.Resolutions->Chains)
    {
        EXPECT_EQ(chain.State, Components::SwingBindState::Bound);
        EXPECT_TRUE(chain.OtherRuntimes.empty());
    }
    EXPECT_NE(character.Resolutions->Chains[0].RuntimeId, character.Resolutions->Chains[1].RuntimeId);
}

// A nested Animator that plays no graph is part of the outer character, as a clip of the outer Animator plays on its
// meshes too: a chain under the nested one swings both meshes, with the head runtime of the outer character.
TEST(SwingChainSystem, ANestedAnimatorThatPlaysNoGraphIsPartOfTheOuterCharacter)
{
    TwoMeshCharacter character;
    character.World.AddComponentImmediate(character.Meshes[1], Components::Animator{});
    character.AddChain(character.Meshes[1]);
    character.Frame(0);
    ASSERT_EQ(character.Resolutions->Chains.size(), 1u);
    const Engine::Renderer::SwingResolution& chain = character.Resolutions->Chains[0];
    EXPECT_EQ(chain.State, Components::SwingBindState::Bound);
    EXPECT_EQ(chain.RuntimeId, character.Runtimes[0]);
    ASSERT_EQ(chain.OtherRuntimes.size(), 1u);
    EXPECT_EQ(chain.OtherRuntimes[0].RuntimeId, character.Runtimes[1]);
}

// The chain joints are watched on every runtime of the character while the chain is bound, so no producer hands the
// second mesh to the GPU kernel, whose palette the swing would not reach. A removed chain watches nothing.
TEST(SwingChainSystem, EveryMeshOfACharacterIsWatchedWhileAChainSwingsIt)
{
    TwoMeshCharacter character;
    const ECS::EntityHandle chain = character.AddChain(character.Root);
    character.Frame(0);
    const std::vector<uint32> chainJoints = {kBraid1, 3u, kBraid3};
    EXPECT_EQ(character.WatchedBonesOf(0), chainJoints);
    EXPECT_EQ(character.WatchedBonesOf(1), chainJoints);
    EXPECT_EQ(SkeletonStore::Instance().GetRuntime(character.Runtimes[1])->WatchedSpace, character.Meshes[1]);
    character.World.DestroyEntityImmediate(chain);
    character.Frame(1);
    EXPECT_TRUE(character.WatchedBonesOf(0).empty());
    EXPECT_TRUE(character.WatchedBonesOf(1).empty());
}

// The second mesh's runtime is released while its SkeletonRef still names it: the chain resolves again and leaves the
// released runtime out.
TEST(SwingChainSystem, AReleasedRuntimeOfTheSecondMeshLeavesTheCharacter)
{
    TwoMeshCharacter character;
    character.AddChain(character.Root);
    character.Frame(0);
    ASSERT_EQ(character.Resolutions->Chains.size(), 1u);
    ASSERT_EQ(character.Resolutions->Chains[0].OtherRuntimes.size(), 1u);
    ASSERT_TRUE(SkeletonStore::Instance().ReleaseRuntime(character.Runtimes[1]));
    character.World.SwapLifecycleEvents();
    character.Resolver.Update(character.World, 0.0f);
    EXPECT_TRUE(character.Resolutions->Chains[0].OtherRuntimes.empty());
}

// A socket on a joint below the chain, held by the second mesh, reads the swung frame that the second mesh draws.
TEST(SwingChainSystem, ASocketOnTheSecondMeshReadsTheSwungFrame)
{
    TwoMeshCharacter character;
    character.AddChain(character.Root);
    const ECS::EntityHandle socket = character.World.CreateEntity();
    character.World.AddComponentImmediate(socket, Components::Parent{character.Meshes[1]});
    Components::BoneSocket boneSocket{};
    boneSocket.SetBoneName("Bead");
    character.World.AddComponentImmediate(socket, boneSocket);
    for (int frame = 0; frame < 30; ++frame)
        character.Frame(frame);
    const auto& runtime = *SkeletonStore::Instance().GetRuntime(character.Runtimes[1]);
    size_t bead = runtime.WatchedBones.size();
    for (size_t watched = 0; watched < runtime.WatchedBones.size(); ++watched)
        if (runtime.WatchedBones[watched].Bone == kBead)
            bead = watched;
    ASSERT_LT(bead, runtime.WatchedBones.size());
    const glm::vec3 place(runtime.WatchedBoneInMesh[bead].GetGLM()[3]);
    EXPECT_LT(glm::length(place - RowPlace(character.Rows(1), kBead)), 1.0e-5f);
    EXPECT_GT(glm::length(place - RowPlace(ProducedRows(0.8f * std::sin(29.0f * 0.4f)), kBead)), 1.0e-3f);
}

// The first mesh, with the lowest runtime, is disabled, and a producer of clips does not pose it: the head is the
// second mesh, and it swings as the head of a character with both meshes enabled.
TEST(SwingChainSystem, TheHeadIsAMeshThatAProducerPoses)
{
    TwoMeshCharacter enabled;
    TwoMeshCharacter disabled;
    ECS::Entity(&disabled.World, disabled.Meshes[0]).SetEnabled(false);
    for (TwoMeshCharacter* character : {&enabled, &disabled})
        character->AddChain(character->Root);
    for (int frame = 0; frame < 30; ++frame)
    {
        const float headTurn = 0.8f * std::sin(static_cast<float>(frame) * 0.4f);
        enabled.Step(headTurn);
        disabled.Step(headTurn, 1);
    }
    ASSERT_EQ(disabled.Resolutions->Chains.size(), 1u);
    EXPECT_EQ(disabled.Resolutions->Chains[0].RuntimeId, disabled.Runtimes[1]);
    EXPECT_EQ(disabled.Rows(1), enabled.Rows(0));
    EXPECT_FALSE(SameRow(disabled.Rows(1), ProducedRows(0.8f * std::sin(29.0f * 0.4f)), kBraid3));
}

// A socket on the second mesh comes in a frame without a producer: the second mesh keeps the last animated frames as
// its target, as with a producer in every frame, and the new socket reads the swung frame.
TEST(SwingChainSystem, ANewWatchOfTheSecondMeshInAFrameWithoutAProducerKeepsItsAnimatedFrames)
{
    TwoMeshCharacter sparse;
    TwoMeshCharacter every;
    for (TwoMeshCharacter* character : {&sparse, &every})
    {
        character->AddChain(character->Root);
        character->AddSocket(1, "Braid3");
    }
    for (int frame = 0; frame < 40; ++frame)
    {
        if (frame == 31)
            for (TwoMeshCharacter* character : {&sparse, &every})
                character->AddSocket(1, "Bead");
        const int written = frame - frame % 3;
        const float headTurn = 0.8f * std::sin(static_cast<float>(written) * 0.2f);
        sparse.Step(frame % 3 == 0 ? std::optional<float>(headTurn) : std::nullopt);
        every.Step(headTurn);
        ASSERT_EQ(sparse.Rows(1), every.Rows(1)) << "frame " << frame;
        ASSERT_EQ(sparse.WatchedFrameOf(1, kBraid3), every.WatchedFrameOf(1, kBraid3)) << "frame " << frame;
        // The new joint has no animated frame yet: it swings from its bind frame, near its drawn place.
        if (frame == 31)
            EXPECT_LT(glm::length(glm::vec3(sparse.WatchedFrameOf(1, kBead).GetGLM()[3]) -
                                  RowPlace(sparse.Rows(1), kBead)),
                      0.25f);
    }
    const glm::vec3 bead(sparse.WatchedFrameOf(1, kBead).GetGLM()[3]);
    EXPECT_LT(glm::length(bead - RowPlace(sparse.Rows(1), kBead)), 1.0e-5f);
}

namespace
{
// A model whose file turns or scales its mesh root by `meshRoot`: its bones and frames are in the mesh's own axes and
// units. A skinned mesh of an FBX file is a child of its node's helper, so the space of the skinned entity is the
// placement times the mesh root.
struct ConvertedRig
{
    Rig Base;
    glm::mat3 MeshRoot;

    explicit ConvertedRig(const glm::mat3& meshRoot, float entityScale = 1.0f) : MeshRoot(meshRoot)
    {
        auto& store = SkeletonStore::Instance();
        Animation::SkeletonData& skeleton = *store.Get(Base.World.GetComponent<Components::SkeletonRef>(Base.Body)->skeletonId);
        skeleton.MeshRootWorld = Matrix4x4(glm::mat4(meshRoot));
        const float scale = glm::length(meshRoot[0]);
        const glm::quat turn = glm::quat_cast(meshRoot / scale);
        const std::vector<glm::mat4> rest = MeshFrames(0.0f);
        // The root bone carries the mesh root; the other bones are in its axes and units.
        const float rootRotation[4] = {turn.x, turn.y, turn.z, turn.w};
        std::copy_n(rootRotation, 4, skeleton.RestRotation.data());
        std::fill_n(skeleton.RestScale.data(), 3, scale);
        for (uint32 bone = 0; bone < kBones; ++bone)
        {
            const glm::vec3 translation = glm::inverse(meshRoot) * kRestTranslations[bone];
            std::copy_n(&translation.x, 3, skeleton.RestTranslation.data() + bone * 3u);
            const glm::mat4 inverseBind = glm::inverse(rest[bone]);
            std::copy_n(&inverseBind[0][0], 16, skeleton.InverseBind.data() + bone * 16u);
        }
        Base.World.GetComponentForWrite<Components::WorldTransform>(Base.Body)->Basis = Mathematics::Matrix3x3(meshRoot * entityScale);
    }

    std::vector<glm::mat4> MeshFrames(float headTurn) const
    {
        std::vector<glm::mat4> frames = PoseFrames(headTurn);
        const glm::mat4 linear(MeshRoot);
        for (glm::mat4& frame : frames)
            frame = glm::inverse(linear) * frame * linear;
        return frames;
    }

    // One frame: the resolve pass, a producer of the frames in mesh space, then the swing.
    void Frame(float headTurn)
    {
        Base.World.SwapLifecycleEvents();
        Base.Resolver.Update(Base.World, 0.0f);
        const std::vector<glm::mat4> frames = MeshFrames(headTurn);
        const std::vector<glm::mat4> rest = MeshFrames(0.0f);
        auto& store = SkeletonStore::Instance();
        std::vector<float>& rows = *store.WriteRuntimePalette(Base.RuntimeId);
        rows.resize(kBones * 16u);
        for (uint32 bone = 0; bone < kBones; ++bone)
        {
            const glm::mat4 row = frames[bone] * glm::inverse(rest[bone]);
            std::copy_n(&row[0][0], 16, rows.data() + bone * 16u);
        }
        auto& runtime = *store.GetRuntime(Base.RuntimeId);
        for (size_t watched = 0; watched < runtime.WatchedBones.size(); ++watched)
            runtime.WatchedBoneInMesh[watched] = Matrix4x4(frames[runtime.WatchedBones[watched].Bone]);
        ++runtime.WatchedFrame;
        Base.Swing.Update(Base.World, kFrameSeconds);
    }

    void MoveTo(const Mathematics::Vector3& place)
    {
        Base.World.GetComponentForWrite<Components::WorldTransform>(Base.Body)->Position =
            Mathematics::WorldPosition::FromVector3(place);
    }

    // The place, in meters from the placement, of a point at `offset` meters from `bone` in the Y-up model.
    glm::vec3 PlaceOf(uint32 bone, const glm::vec3& offset) const
    {
        const glm::vec4 inMesh = Base.WatchedFrameOf(bone).GetGLM() * glm::vec4(glm::inverse(MeshRoot) * offset, 1.0f);
        return MeshRoot * glm::vec3(inMesh);
    }
};

// Two equal characters, shaken alike; `change` runs on the second before the frame `changeFrame`.
template <typename Change>
void ShakeTwins(Rig (&rigs)[2], int frames, int changeFrame, Change change, std::vector<float> (&braid)[2])
{
    for (int frame = 0; frame < frames; ++frame)
    {
        if (frame == changeFrame)
            change(rigs[1]);
        for (Rig& rig : rigs)
            rig.Frame(kFrameSeconds, 0.8f * std::sin(static_cast<float>(frame) * 0.4f));
        for (int twin = 0; twin < 2; ++twin)
            braid[twin].push_back(RowPlace(rigs[twin].Rows(), kBraid3).x);
    }
}
} // namespace

// A model in meters with Y up, one with Z up and one in centimeters stand in the world alike and swing alike: the pose
// holds gravity down the up axis of its mesh root, gravity is in mesh units, and a move shorter than the character
// keeps the swing.
TEST(SwingChainSystem, AModelWithZUpOrInCentimetersSwingsAsOneInMeters)
{
    const glm::mat3 meshRoots[3] = {glm::mat3(1.0f),
                                    glm::mat3(glm::rotate(glm::mat4(1.0f), -glm::half_pi<float>(), glm::vec3(1, 0, 0))),
                                    glm::mat3(0.01f)};
    std::vector<std::unique_ptr<ConvertedRig>> rigs;
    for (const glm::mat3& meshRoot : meshRoots)
        rigs.push_back(std::make_unique<ConvertedRig>(meshRoot));
    float headTurn = 0.0f;
    for (int frame = 0; frame < 60; ++frame)
    {
        headTurn = 0.6f + 0.3f * std::sin(static_cast<float>(frame) * 0.4f);
        for (const auto& rig : rigs)
        {
            if (frame == 30)
                rig->MoveTo(Mathematics::Vector3(1.0f, 0.0f, 0.0f));
            rig->Frame(headTurn);
        }
    }
    const glm::vec3 bead(0.0f, -0.1f, 0.0f);
    const glm::vec3 swung = rigs[0]->PlaceOf(kBraid3, bead);
    const glm::vec3 animated(PoseFrames(headTurn)[kBraid3] * glm::vec4(bead, 1.0f));
    EXPECT_GT(glm::length(swung - animated), 0.01f);
    for (size_t rig = 1; rig < rigs.size(); ++rig)
    {
        for (uint32 bone : {kBraid1 + 1, kBraid3})
            EXPECT_LT(glm::length(rigs[rig]->PlaceOf(bone, glm::vec3(0.0f)) - rigs[0]->PlaceOf(bone, glm::vec3(0.0f))),
                      1.0e-3f)
                << "rig " << rig << " bone " << bone;
        EXPECT_LT(glm::length(rigs[rig]->PlaceOf(kBraid3, bead) - swung), 1.0e-3f) << "rig " << rig;
    }
}

// A model 30 cm tall, in meters and in centimeters: the least reset distance is 0.5 m in both, so a move of 0.4 m
// resets neither and both swing alike. Its last chain joint has no length, so the chain takes the fallback tip.
TEST(SwingChainSystem, AShortModelInCentimetersKeepsItsSwingThroughAMoveAsOneInMeters)
{
    std::vector<std::unique_ptr<ConvertedRig>> rigs;
    for (const float scale : {1.0f, 0.01f})
    {
        rigs.push_back(std::make_unique<ConvertedRig>(glm::mat3(scale)));
        const Rig& base = rigs.back()->Base;
        Animation::SkeletonData& skeleton =
            *SkeletonStore::Instance().Get(base.World.GetComponent<Components::SkeletonRef>(base.Body)->skeletonId);
        // The rest pose gives the height and the tip: the head 5 cm above the root, Braid3 at the place of Braid2.
        const glm::vec3 head = glm::vec3(0.0f, 0.05f, 0.0f) / scale;
        std::copy_n(&head.x, 3, skeleton.RestTranslation.data() + kHead * 3u);
        std::fill_n(skeleton.RestTranslation.data() + kBraid3 * 3u, 3, 0.0f);
    }
    const glm::vec3 bead(0.0f, -0.1f, 0.0f);
    float largest = 0.0f;
    for (int frame = 0; frame < 60; ++frame)
    {
        const float headTurn = 0.6f + 0.3f * std::sin(static_cast<float>(frame) * 0.4f);
        for (const auto& rig : rigs)
        {
            if (frame == 30)
                rig->MoveTo(Mathematics::Vector3(0.4f, 0.0f, 0.0f));
            rig->Frame(headTurn);
        }
        largest = std::max(largest, glm::length(rigs[1]->PlaceOf(kBraid3, bead) - rigs[0]->PlaceOf(kBraid3, bead)));
    }
    EXPECT_LT(largest, 1.0e-3f);
}

// A socket that joins one of two equal characters keeps the particles of its chain: both swing on alike.
TEST(SwingChainSystem, ANewSocketKeepsTheSwingOfTheChain)
{
    Rig rigs[2];
    std::vector<float> braid[2];
    ShakeTwins(rigs, 40, 20, [](Rig& rig) {
        const ECS::EntityHandle socket = rig.World.CreateEntity();
        rig.World.AddComponentImmediate(socket, Components::Parent{rig.Body});
        Components::BoneSocket boneSocket{};
        boneSocket.SetBoneName("Ear");
        rig.World.AddComponentImmediate(socket, boneSocket);
    }, braid);
    auto& store = SkeletonStore::Instance();
    ASSERT_GT(store.GetRuntime(rigs[1].RuntimeId)->WatchedBones.size(),
              store.GetRuntime(rigs[0].RuntimeId)->WatchedBones.size());
    EXPECT_GT(std::abs(braid[0][19] - braid[0][20]), 1.0e-3f);
    for (int frame = 0; frame < 40; ++frame)
        EXPECT_NEAR(braid[1][frame], braid[0][frame], 1.0e-6f) << "frame " << frame;
}

namespace
{
// A sphere on the head that the braid swings into, or one far from it.
Components::SwingShape HeadSphere(float x, float radiusMeters)
{
    Components::SwingShape sphere{};
    sphere.SetBoneName("Head");
    sphere.Kind = Animation::BodyShapeKind::Sphere;
    sphere.Start = Mathematics::Vector3(x, -0.25f, 0.0f);
    sphere.RadiusMeters = radiusMeters;
    return sphere;
}

ECS::EntityHandle AddShape(Rig& rig, const Components::SwingShape& shape)
{
    const ECS::EntityHandle entity = rig.World.CreateEntity();
    rig.World.AddComponentImmediate(entity, Components::Parent{rig.Body});
    rig.World.AddComponentImmediate(entity, shape);
    return entity;
}
} // namespace

// An edit of a shape's size shows in the frame after its first step, and so does a shape that is added.
TEST(SwingChainSystem, AShapeEditShowsAfterItsFirstStep)
{
    for (const bool added : {false, true})
    {
        Rig rigs[2];
        ECS::EntityHandle shape;
        for (Rig& rig : rigs)
            if (!added)
                shape = AddShape(rig, HeadSphere(0.08f, 0.06f));
        std::vector<float> braid[2];
        ShakeTwins(rigs, 14, 10, [&](Rig& rig) {
            if (added)
                AddShape(rig, HeadSphere(0.08f, 0.06f));
            else
                rig.World.GetComponentForWrite<Components::SwingShape>(shape)->RadiusMeters = 0.01f;
        }, braid);
        EXPECT_EQ(braid[1][9], braid[0][9]) << "added " << added;
        EXPECT_GT(std::abs(braid[1][11] - braid[0][11]), 1.0e-5f) << "added " << added;
    }
}

// A shape that the braid never reaches is removed, or another is added: the braid swings on as if nothing changed.
TEST(SwingChainSystem, AShapeThatComesOrGoesKeepsTheSwing)
{
    for (const bool added : {false, true})
    {
        Rig rigs[2];
        const ECS::EntityHandle shape = added ? ECS::EntityHandle{} : AddShape(rigs[1], HeadSphere(1.0f, 0.06f));
        std::vector<float> braid[2];
        ShakeTwins(rigs, 30, 10, [&](Rig& rig) {
            if (added)
                AddShape(rig, HeadSphere(1.0f, 0.06f));
            else
                rig.World.RemoveComponentImmediate<Components::SwingShape>(shape);
        }, braid);
        for (int frame = 0; frame < 30; ++frame)
            EXPECT_NEAR(braid[1][frame], braid[0][frame], 1.0e-6f) << "added " << added << " frame " << frame;
    }
}

// The models of the last test with a thickness and a head sphere that the braid swings into: both are in meters of the
// model, so the three swing alike. A scale on the entity scales the model with its sphere and thickness: with gravity
// out of the swing, a model at scale 2 swings in its own mesh as at scale 1.
TEST(SwingChainSystem, ShapesAndThicknessAreInMetersOfTheModel)
{
    struct Case
    {
        glm::mat3 MeshRoot;
        float EntityScale;
        float GravityShare;
        bool Sphere;
    };
    const glm::mat3 zUp(glm::rotate(glm::mat4(1.0f), -glm::half_pi<float>(), glm::vec3(1, 0, 0)));
    const Case cases[] = {{glm::mat3(1.0f), 1.0f, 1.0f, true}, {zUp, 1.0f, 1.0f, true},
                          {glm::mat3(0.01f), 1.0f, 1.0f, true}, {glm::mat3(1.0f), 1.0f, 1.0f, false},
                          {glm::mat3(1.0f), 1.0f, 0.0f, true},  {glm::mat3(1.0f), 2.0f, 0.0f, true}};
    std::vector<std::unique_ptr<ConvertedRig>> rigs;
    for (const Case& rigCase : cases)
    {
        auto rig = std::make_unique<ConvertedRig>(rigCase.MeshRoot, rigCase.EntityScale);
        auto& chain = *rig->Base.World.GetComponentForWrite<Components::SwingChain>(rig->Base.Chain);
        chain.ThicknessMillimeters = 30.0f;
        chain.GravityShare = rigCase.GravityShare;
        if (rigCase.Sphere)
        {
            // The sphere is written in the axes of the head joint of its own model, in meters.
            Components::SwingShape sphere = HeadSphere(0.08f, 0.06f);
            const glm::mat3 turn = rigCase.MeshRoot / glm::length(rigCase.MeshRoot[0]);
            const glm::vec3 start = glm::transpose(turn) * glm::vec3(-0.1f, -0.3f, 0.0f);
            sphere.Start = Mathematics::Vector3(start.x, start.y, start.z);
            AddShape(rig->Base, sphere);
        }
        rigs.push_back(std::move(rig));
    }
    // The head shakes, then holds still: the braid comes to rest against the sphere. Contact makes the swing itself
    // sensitive to rounding, so the models are compared at rest.
    for (int frame = 0; frame < 120; ++frame)
    {
        const float headTurn = frame < 40 ? 0.6f + 0.3f * std::sin(static_cast<float>(frame) * 0.4f) : 0.6f;
        for (const auto& rig : rigs)
            rig->Frame(headTurn);
    }
    const glm::vec3 bead(0.0f, -0.1f, 0.0f);
    EXPECT_GT(glm::length(rigs[3]->PlaceOf(kBraid3, bead) - rigs[0]->PlaceOf(kBraid3, bead)), 0.01f);
    const std::pair<size_t, size_t> alike[] = {{1, 0}, {2, 0}, {5, 4}};
    for (const auto& [rig, reference] : alike)
        for (uint32 bone : {kBraid1 + 1, kBraid3})
            EXPECT_LT(glm::length(rigs[rig]->PlaceOf(bone, bead) - rigs[reference]->PlaceOf(bone, bead)), 1.0e-3f)
                << "rig " << rig << " bone " << bone;
}

// A chain whose first joint lies below a joint of another chain hangs from that joint as drawn: beads on a braid.
TEST(SwingChainSystem, AChainBelowAJointOfAnotherChainHangsFromItsDrawnJoint)
{
    constexpr uint32 kBraid2 = 3;
    Rig rig;
    rig.World.GetComponentForWrite<Components::SwingChain>(rig.Chain)->SetLastBoneName("Braid2");
    Components::SwingChain beads{};
    beads.SetRootBoneName("Braid3");
    beads.SetLastBoneName("Bead");
    beads.LargestSwingDegrees = 10.0f;
    const ECS::EntityHandle beadChain = rig.World.CreateEntity();
    rig.World.AddComponentImmediate(beadChain, Components::Parent{rig.Body});
    rig.World.AddComponentImmediate(beadChain, beads);
    rig.Frame(kFrameSeconds, 0.0f);
    float headError = 0.0f;
    float linkAngle = 0.0f;
    float parentAngle = 0.0f;
    for (int frame = 0; frame < 40; ++frame)
    {
        const float headTurn = 0.8f * std::sin(static_cast<float>(frame) * 0.4f);
        rig.Frame(kFrameSeconds, headTurn);
        const std::vector<glm::mat4> animated = PoseFrames(headTurn);
        // The turn of the braid's last joint from its animated frame to its drawn frame.
        const glm::mat4 turn = rig.WatchedFrameOf(kBraid2).GetGLM() * glm::inverse(animated[kBraid2]);
        const float trace = turn[0][0] + turn[1][1] + turn[2][2];
        parentAngle = std::max(parentAngle, glm::degrees(std::acos(std::min(1.0f, (trace - 1.0f) * 0.5f))));
        const glm::vec3 head(rig.WatchedFrameOf(kBraid3).GetGLM()[3]);
        const glm::vec3 bead(rig.WatchedFrameOf(kBead).GetGLM()[3]);
        headError = std::max(headError, glm::length(head - glm::vec3((turn * animated[kBraid3])[3])));
        // The bead's link keeps within its 10-degree cone around the animated link turned with the braid.
        const glm::vec3 followed =
            glm::normalize(glm::mat3(turn) * glm::vec3(animated[kBead][3] - animated[kBraid3][3]));
        const float cosine = std::min(1.0f, glm::dot(glm::normalize(bead - head), followed));
        linkAngle = std::max(linkAngle, glm::degrees(std::acos(cosine)));
    }
    ASSERT_GT(parentAngle, 20.0f) << "premise: the braid swings aside";
    EXPECT_LT(headError, 1.0e-4f);
    EXPECT_LT(linkAngle, 10.5f);
}

namespace
{

// The angle in degrees of the turn in `turn`.
float DegreesOf(const glm::mat4& turn)
{
    const float trace = turn[0][0] + turn[1][1] + turn[2][2];
    return glm::degrees(std::acos(std::clamp((trace - 1.0f) * 0.5f, -1.0f, 1.0f)));
}

// Adds a chain from `root` to `last` on a child entity of the rig's character.
void AddChain(Rig& rig, const char* root, const char* last)
{
    Components::SwingChain chain{};
    chain.SetRootBoneName(root);
    chain.SetLastBoneName(last);
    const ECS::EntityHandle entity = rig.World.CreateEntity();
    rig.World.AddComponentImmediate(entity, Components::Parent{rig.Body});
    rig.World.AddComponentImmediate(entity, chain);
}

} // namespace

// Three chains one under another (a braid, a bead on its last joint, a charm on the bead): each hangs from the joint
// above it as drawn, so the parents are carried before their children.
TEST(SwingChainSystem, ThreeChainsOneUnderAnotherEachHangFromTheDrawnJointAboveThem)
{
    constexpr uint32 kBraid2 = 3;
    Rig rig;
    rig.World.GetComponentForWrite<Components::SwingChain>(rig.Chain)->SetLastBoneName("Braid2");
    AddChain(rig, "Braid3", "Braid3");
    AddChain(rig, "Bead", "Bead");
    rig.Frame(kFrameSeconds, 0.0f);
    float braidAngle = 0.0f;
    float beadAngle = 0.0f;
    float beadError = 0.0f;
    float charmError = 0.0f;
    for (int frame = 0; frame < 40; ++frame)
    {
        const float headTurn = 0.8f * std::sin(static_cast<float>(frame) * 0.4f);
        rig.Frame(kFrameSeconds, headTurn);
        const std::vector<glm::mat4> animated = PoseFrames(headTurn);
        const glm::mat4 braidTurn = rig.WatchedFrameOf(kBraid2).GetGLM() * glm::inverse(animated[kBraid2]);
        const glm::mat4 beadTurn = rig.WatchedFrameOf(kBraid3).GetGLM() * glm::inverse(animated[kBraid3]);
        braidAngle = std::max(braidAngle, DegreesOf(braidTurn));
        beadAngle = std::max(beadAngle, DegreesOf(beadTurn * glm::inverse(braidTurn)));
        const glm::vec3 bead(rig.WatchedFrameOf(kBraid3).GetGLM()[3]);
        const glm::vec3 charm(rig.WatchedFrameOf(kBead).GetGLM()[3]);
        beadError = std::max(beadError, glm::length(bead - glm::vec3((braidTurn * animated[kBraid3])[3])));
        charmError = std::max(charmError, glm::length(charm - glm::vec3((beadTurn * animated[kBead])[3])));
    }
    ASSERT_GT(braidAngle, 20.0f) << "premise: the braid swings aside";
    ASSERT_GT(beadAngle, 5.0f) << "premise: the bead swings on the braid";
    EXPECT_LT(beadError, 1.0e-4f);
    EXPECT_LT(charmError, 1.0e-4f);
}

// After a teleport a chain below another chain starts from its animated pose, as its parent does: it does not keep
// the parent's last swing and then swing back.
TEST(SwingChainSystem, AfterATeleportAChainBelowAnotherChainStartsFromItsAnimatedPose)
{
    constexpr uint32 kBraid2 = 3;
    Rig rig;
    rig.World.GetComponentForWrite<Components::SwingChain>(rig.Chain)->SetLastBoneName("Braid2");
    AddChain(rig, "Braid3", "Bead");
    rig.Frame(kFrameSeconds, 0.0f);
    Shake(rig, 20);
    const float headTurn = 0.8f * std::sin(19.0f * 0.4f);
    ASSERT_GT(DegreesOf(rig.WatchedFrameOf(kBraid2).GetGLM() * glm::inverse(PoseFrames(headTurn)[kBraid2])), 10.0f)
        << "premise: the braid swings aside before the teleport";
    rig.MoveTo(Mathematics::Vector3(10.0f, 0.0f, 0.0f));
    const std::vector<glm::mat4> animated = PoseFrames(0.0f);
    float braidError = 0.0f;
    float childError = 0.0f;
    for (int frame = 0; frame < 10; ++frame)
    {
        rig.Frame(kFrameSeconds, 0.0f);
        braidError = std::max(braidError, glm::length(glm::vec3(rig.WatchedFrameOf(kBraid2).GetGLM()[3]) -
                                                      glm::vec3(animated[kBraid2][3])));
        for (uint32 bone : {kBraid3, kBead})
            childError = std::max(childError, glm::length(glm::vec3(rig.WatchedFrameOf(bone).GetGLM()[3]) -
                                                          glm::vec3(animated[bone][3])));
    }
    ASSERT_LT(braidError, 0.002f) << "premise: the braid starts from its animated pose";
    EXPECT_LT(childError, 0.002f);
}
