#include "Animation/Humanoid/HumanoidRig.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "Engine/Rendering/Systems/BoneSocketResolutions.h"
#include "Mathematics/MatrixOps.h"
#include "Scripting/ScriptsConfig.h"
#include "StagedTestPaths.h"
#include "TestStatistics.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>

// The CPU time of BoneSocketResolve and BoneSocket per frame in five cases. Each case prints one [BENCH] line in
// milliseconds; only Release numbers are measurements.

namespace GameEngine::Engine::Renderer
{
struct BoneSocketResolveSystemTestAccess
{
    static uint64 ResolveCount(const BoneSocketResolveSystem& system) { return system.m_ResolveCount; }
};
} // namespace GameEngine::Engine::Renderer

namespace
{

using namespace GameEngine;
using Components::BoneSocket;
using Components::BoneSocketState;
using Components::BoneSocketStatus;
using Components::Parent;
using Components::Transform;
using Engine::Renderer::BoneSocketResolutions;
using Engine::Renderer::BoneSocketResolveSystem;
using Engine::Renderer::BoneSocketResolveSystemTestAccess;
using Engine::Renderer::SkeletonStore;
using Clock = std::chrono::steady_clock;

constexpr uint32 kCharacterCount = 200;
// Each character holds an item on a socket by humanoid slot and an item on a socket by bone key.
constexpr uint32 kSocketsPerCharacter = 2;
constexpr uint32 kStillPropCount = 2000;
// The characters that one measured frame of the spawn case spawns, or of the destroy case destroys.
constexpr uint32 kBatchCount = 20;
constexpr uint32 kCharacterColumns = 20;
constexpr uint32 kStillPropColumns = 50;
constexpr float kSpacingMeters = 2.0f;
// The still props stand this far behind the characters, along -Z.
constexpr float kStillPropsBehindMeters = 10.0f;
constexpr float32 kFrameSeconds = 1.0f / 60.0f;

// Frames with no measurement before the first measured frame, and around each batch.
constexpr int kSettleFrames = 15;
// Measured frames in one repeat of the idle and the two move cases.
constexpr int kFramesPerRepeat = 300;
// Measured frames (one per batch) in one repeat of the spawn and the destroy cases.
constexpr int kBatchesPerRepeat = 15;
constexpr int kRepeats = 5;

// Root -> Spine -> Hand_R and Hand_L. Spine is one meter up Root; each hand is one meter up Spine, to its side.
constexpr uint32 kBoneCount = 4;
constexpr const char* kRightHandBone = "Hand_R";
constexpr const char* kLeftHandBone = "Hand_L";
constexpr float kHandSideMeters = 0.3f;
// The clip turns Spine about Z by this angle over one second, and loops.
constexpr float kSpineTurnRadians = 0.6f;
constexpr float kClipSeconds = 1.0f;
// A held item sits this far along Z of its socket.
constexpr float kItemGripMeters = 0.3f;

double ToMs(Clock::duration duration)
{
    return std::chrono::duration<double, std::milli>(duration).count();
}

uint32 MakeBenchSkeleton()
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(kBoneCount);
    auto* skeleton = store.Get(skeletonId);
    skeleton->Parent = {-1, 0, 1, 1};
    skeleton->RestTranslation = {0, 0, 0, 0, 1, 0, kHandSideMeters, 1, 0, -kHandSideMeters, 1, 0};
    skeleton->RestRotation = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    skeleton->RestScale = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    skeleton->InverseBind.assign(kBoneCount * 16u, 0.0f);
    const std::array<Mathematics::Vector3, kBoneCount> bindPositions{
        {{0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {kHandSideMeters, 2.0f, 0.0f}, {-kHandSideMeters, 2.0f, 0.0f}}};
    for (uint32 bone = 0; bone < kBoneCount; ++bone)
    {
        const glm::mat4 inverseBind = Mathematics::MakeTranslation(bindPositions[bone] * -1.0f).GetGLM();
        std::memcpy(&skeleton->InverseBind[bone * 16u], glm::value_ptr(inverseBind), sizeof(inverseBind));
    }
    skeleton->SkinJointCount = kBoneCount;
    skeleton->JointNodes = {0, 1, 2, 3};
    skeleton->BoneNames = {"Root", "Spine", kRightHandBone, kLeftHandBone};
    skeleton->BuildBoneNameLookup();
    return skeletonId;
}

// A skinned character model with a body and a head and no embedded clip, as a game character whose clips live in
// other files.
SharedPtr<ModelAsset> MakeBenchModel(uint32 skeletonId)
{
    auto model = MakeShared<ModelAsset>(GUID::Generate(), std::filesystem::path("SocketBenchCharacter.fbx"));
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
    model->SetSkeletonIdForTest(skeletonId);
    return model;
}

// Publishes the humanoid rig of `modelGuid`, with the right hand on Hand_R.
void PublishBenchRig(const GUID& modelGuid)
{
    const GUID rigGuid = ModelAsset::DeriveHumanoidRigGuid(modelGuid);
    auto rig = MakeShared<Animation::HumanoidRig>(rigGuid, std::filesystem::path("Synthetic://SocketBenchRig"));
    Animation::HumanoidBoneMapping mapping{};
    mapping.Canonical = Animation::HumanBone::RightHand;
    mapping.SourceBoneName = kRightHandBone;
    rig->BoneMapMutable().push_back(mapping);
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(rigGuid, rig);
}

SharedPtr<AnimationClip> MakeBenchClip()
{
    AnimKeyframe start{};
    start.rotation[3] = 1.0f;
    start.scale[0] = start.scale[1] = start.scale[2] = 1.0f;
    AnimKeyframe end = start;
    end.time = kClipSeconds;
    end.rotation[2] = std::sin(kSpineTurnRadians * 0.5f);
    end.rotation[3] = std::cos(kSpineTurnRadians * 0.5f);
    AnimChannel turn{};
    turn.boneIndex = 1;
    turn.path = AnimPath::Rotation;
    turn.keys = {start, end};

    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://SocketBenchArm"));
    clip->SetChannelsAndDurationForTest({turn}, kClipSeconds);
    Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
    return clip;
}

Transform PlacedAt(float x, float z)
{
    return Transform::FromTRS(Mathematics::WorldPosition::FromVector3({x, 0.0f, z}),
                              Mathematics::Quaternion::Identity(), {1.0f, 1.0f, 1.0f});
}

// A model instance (an Animator root and its skinned submeshes), a wrapper under the root, two sockets under the
// wrapper and the item that each socket holds. Socket 0 is by humanoid slot, socket 1 by bone key. An item has the
// MeshRenderer of a drawn prop, so it shares no chunk with a wrapper: a change scan visits whole chunks.
struct BenchCharacter
{
    ECS::EntityHandle Root;
    ECS::EntityHandle Wrapper;
    std::array<ECS::EntityHandle, kSocketsPerCharacter> Sockets;
    std::array<ECS::EntityHandle, kSocketsPerCharacter> Items;
};

// A drawn still prop (a MeshRenderer) under a parent of its own. The reparent case moves the prop to the next prop's
// parent and back.
struct StillProp
{
    ECS::EntityHandle Holder;
    ECS::EntityHandle Prop;
};

// The times of one frame, in milliseconds. FrameMs runs from the start of the case's step to the end of the socket
// write: the step, the command flush, the lifecycle swap, the resolve pass and the socket write, without the clip
// commands and the clip sampler between the two passes. ResolvedSockets is the count of sockets that the resolve pass
// resolved in the frame.
struct FrameTimes
{
    double ResolveMs = 0.0;
    double SocketMs = 0.0;
    double FrameMs = 0.0;
    uint64 ResolvedSockets = 0;
};

// The bench scene and the systems of one frame, in the order of the engine's schedule: the resolve pass, the clip
// commands and the clip sampler, the socket write and the transform hierarchy. It needs an initialized EngineCore.
class SocketBenchScene
{
public:
    using Step = void (SocketBenchScene::*)();

    SocketBenchScene()
        : m_Model(MakeBenchModel(MakeBenchSkeleton()))
        , m_Clip(MakeBenchClip())
    {
        PublishBenchRig(m_Model->GetGUID());
        Engine::Renderer::RegisterRenderWorldHooks(m_World);
        Engine::Renderer::EnableBoneSocketLifecycleEvents(m_World);
        m_Characters.reserve(kCharacterCount);
        for (uint32 index = 0; index < kCharacterCount; ++index)
            m_Characters.push_back(AddCharacter(index));
        m_StillProps.reserve(kStillPropCount);
        for (uint32 index = 0; index < kStillPropCount; ++index)
            m_StillProps.push_back(AddStillProp(index));
    }

    ~SocketBenchScene()
    {
        RemoveBatch();
        for (const BenchCharacter& character : m_Characters)
            Components::DestroySubtreeImmediate(m_World, character.Root);
        SkeletonStore::Instance().ReclaimRetiredRuntimes();
    }

    SocketBenchScene(const SocketBenchScene&) = delete;
    SocketBenchScene& operator=(const SocketBenchScene&) = delete;

    // One frame that runs `step` (none for nullptr) at its start.
    FrameTimes RunFrame(Step step = nullptr)
    {
        const Clock::time_point stepStart = Clock::now();
        if (step)
            (this->*step)();
        m_World.ProcessCommands();
        m_World.SwapLifecycleEvents();
        const uint64 resolvesBefore = ResolveCount();
        const Clock::time_point resolveStart = Clock::now();
        m_Resolve.Update(m_World, kFrameSeconds);
        const Clock::time_point resolveEnd = Clock::now();
        const uint64 resolvedSockets = ResolveCount() - resolvesBefore;
        Engine::Renderer::ProcessClipAnimatorCommands(m_World);
        m_Animation.Update(m_World, kFrameSeconds);
        const Clock::time_point socketStart = Clock::now();
        m_Sockets.Update(m_World, kFrameSeconds);
        const Clock::time_point socketEnd = Clock::now();
        m_Hierarchy.Update(m_World, kFrameSeconds);
        SkeletonStore::Instance().ReclaimRetiredRuntimes();
        return {ToMs(resolveEnd - resolveStart), ToMs(socketEnd - socketStart),
                ToMs((resolveEnd - stepStart) + (socketEnd - socketStart)), resolvedSockets};
    }

    void RunFrames(int count)
    {
        for (int frame = 0; frame < count; ++frame)
            RunFrame();
    }

    // Moves the next still prop, in turn, to the next prop's parent, or back to its own.
    void ReparentOneProp()
    {
        const uint32 index = m_PropCursor % kStillPropCount;
        m_PropCursor++;
        const StillProp& still = m_StillProps[index];
        const ECS::EntityHandle other = m_StillProps[(index + 1) % kStillPropCount].Holder;
        const bool atHome = m_World.GetComponent<Parent>(still.Prop)->Entity == still.Holder;
        Components::ReparentKeepingWorldPose(m_World, still.Prop, atHome ? other : still.Holder);
    }

    // Moves the slot item of the next character, in turn, to the slot socket of the character after it, or back.
    void MoveOneHeldItem()
    {
        const uint32 index = m_ItemCursor % kCharacterCount;
        m_ItemCursor++;
        const ECS::EntityHandle item = m_Characters[index].Items[0];
        const ECS::EntityHandle home = m_Characters[index].Sockets[0];
        const ECS::EntityHandle away = m_Characters[(index + 1) % kCharacterCount].Sockets[0];
        const bool atHome = m_World.GetComponent<Parent>(item)->Entity == home;
        m_World.AddComponentImmediate(item, Parent{atHome ? away : home});
    }

    // Spawns kBatchCount characters beside the grid.
    void SpawnBatch()
    {
        for (uint32 index = 0; index < kBatchCount; ++index)
            m_Batch.push_back(AddCharacter(kCharacterCount + index));
    }

    // Destroys the batch: the whole character for half of it, the wrapper alone for the other half.
    void DestroyBatch()
    {
        for (size_t index = 0; index < m_Batch.size(); ++index)
        {
            if (index % 2 == 0)
                Components::DestroySubtreeImmediate(m_World, m_Batch[index].Root);
            else
                m_World.DestroyEntityImmediate(m_Batch[index].Wrapper);
        }
    }

    // Destroys what is left of the batch.
    void RemoveBatch()
    {
        for (const BenchCharacter& character : m_Batch)
        {
            Components::DestroySubtreeImmediate(m_World, character.Root);
            for (const ECS::EntityHandle socket : character.Sockets)
                Components::DestroySubtreeImmediate(m_World, socket);
        }
        m_Batch.clear();
    }

    // The measured frame of each case. A batch case leaves the scene as it found it.
    FrameTimes MeasureIdleFrame() { return RunFrame(); }
    FrameTimes MeasureReparentFrame() { return RunFrame(&SocketBenchScene::ReparentOneProp); }
    FrameTimes MeasureHeldItemMoveFrame() { return RunFrame(&SocketBenchScene::MoveOneHeldItem); }

    FrameTimes MeasureSpawnFrame()
    {
        const FrameTimes times = RunFrame(&SocketBenchScene::SpawnBatch);
        SettleAndRemoveBatch();
        return times;
    }

    FrameTimes MeasureDestroyFrame()
    {
        SpawnBatch();
        RunFrames(kSettleFrames);
        const FrameTimes times = RunFrame(&SocketBenchScene::DestroyBatch);
        SettleAndRemoveBatch();
        return times;
    }

    size_t CountSockets() { return m_World.Query<ECS::Read<BoneSocket>>().Count(); }

    size_t CountSocketsIn(BoneSocketState state)
    {
        size_t count = 0;
        m_World.Query<ECS::Read<BoneSocketStatus>>().Each(
            [&count, state](const BoneSocketStatus& status) { count += status.State == state ? 1u : 0u; });
        return count;
    }

    size_t CountCharacters() { return m_World.Query<ECS::Read<Components::Animator>>().Count(); }
    size_t CountTransforms() { return m_World.Query<ECS::Read<Transform>>().Count(); }

    // The held items of the grid that are alive under a socket.
    size_t CountHeldItems() const
    {
        size_t count = 0;
        for (const BenchCharacter& character : m_Characters)
            for (const ECS::EntityHandle item : character.Items)
                count += IsUnderASocket(item) ? 1u : 0u;
        return count;
    }

    // The still props that are alive under a parent.
    size_t CountStillProps() const
    {
        size_t count = 0;
        for (const StillProp& still : m_StillProps)
        {
            const Parent* parent = m_World.GetComponent<Parent>(still.Prop);
            count += parent && m_World.IsValid(parent->Entity) ? 1u : 0u;
        }
        return count;
    }

    ECS::World& World() { return m_World; }
    const StillProp& StillPropAt(uint32 index) const { return m_StillProps[index]; }
    const BenchCharacter& CharacterAt(uint32 index) const { return m_Characters[index]; }
    uint64 ResolveCount() const { return BoneSocketResolveSystemTestAccess::ResolveCount(m_Resolve); }

private:
    BenchCharacter AddCharacter(uint32 index)
    {
        const Engine::Renderer::ModelEntityResult spawned = Engine::Renderer::ModelEntityFactory::CreateFromModel(
            m_Services, m_World, *m_Model, m_Model->GetGUID(), "SocketBenchCharacter");
        BenchCharacter character;
        character.Root = spawned.rootEntity;
        m_World.AddComponentImmediate(character.Root, PlacedAt(float(index % kCharacterColumns) * kSpacingMeters,
                                                               float(index / kCharacterColumns) * kSpacingMeters));
        Components::Animator animator{};
        animator.PlayState(m_Clip->GetGUID());
        m_World.AddComponentImmediate(character.Root, animator);

        character.Wrapper = m_World.CreateEntity();
        m_World.AddComponentImmediate(character.Wrapper, Parent{character.Root});
        m_World.AddComponentImmediate(character.Wrapper, Transform{});

        BoneSocket bySlot{};
        bySlot.HumanBone = Animation::HumanBone::RightHand;
        BoneSocket byKey{};
        byKey.SetBoneName(kLeftHandBone);
        const std::array<BoneSocket, kSocketsPerCharacter> sockets{bySlot, byKey};
        for (uint32 slot = 0; slot < kSocketsPerCharacter; ++slot)
        {
            character.Sockets[slot] = m_World.CreateEntity();
            m_World.AddComponentImmediate(character.Sockets[slot], Parent{character.Wrapper});
            m_World.AddComponentImmediate(character.Sockets[slot], sockets[slot]);
            m_World.AddComponentImmediate(character.Sockets[slot], Transform{});
            character.Items[slot] = m_World.CreateEntity();
            m_World.AddComponentImmediate(character.Items[slot], Parent{character.Sockets[slot]});
            m_World.AddComponentImmediate(character.Items[slot], PlacedAt(0.0f, kItemGripMeters));
            m_World.AddComponentImmediate(character.Items[slot], Components::MeshRenderer{});
        }
        return character;
    }

    StillProp AddStillProp(uint32 index)
    {
        StillProp still;
        still.Holder = m_World.CreateEntity();
        m_World.AddComponentImmediate(still.Holder,
                                      PlacedAt(float(index % kStillPropColumns) * kSpacingMeters,
                                               -kStillPropsBehindMeters - float(index / kStillPropColumns) * kSpacingMeters));
        still.Prop = m_World.CreateEntity();
        m_World.AddComponentImmediate(still.Prop, Parent{still.Holder});
        m_World.AddComponentImmediate(still.Prop, Transform{});
        m_World.AddComponentImmediate(still.Prop, Components::MeshRenderer{});
        return still;
    }

    bool IsUnderASocket(ECS::EntityHandle entity) const
    {
        const Parent* link = m_World.IsValid(entity) ? m_World.GetComponent<Parent>(entity) : nullptr;
        return link && m_World.IsValid(link->Entity) && m_World.GetComponent<BoneSocket>(link->Entity) != nullptr;
    }

    // The frames after a measured batch frame, the removal of the batch, and the frames after it: the next measured
    // frame holds no work of this batch.
    void SettleAndRemoveBatch()
    {
        RunFrames(kSettleFrames);
        RemoveBatch();
        RunFrames(kSettleFrames);
    }

    ECS::World m_World{nullptr};
    Engine::Renderer::RenderServices m_Services;
    SharedPtr<ModelAsset> m_Model;
    SharedPtr<AnimationClip> m_Clip;
    std::shared_ptr<BoneSocketResolutions> m_Table = std::make_shared<BoneSocketResolutions>();
    BoneSocketResolveSystem m_Resolve{m_Table};
    Engine::Renderer::AnimationSystem m_Animation{nullptr};
    Engine::Renderer::BoneSocketSystem m_Sockets{m_Table};
    Engine::Renderer::TransformHierarchySystem m_Hierarchy;
    std::vector<BenchCharacter> m_Characters;
    std::vector<StillProp> m_StillProps;
    std::vector<BenchCharacter> m_Batch;
    uint32 m_PropCursor = 0;
    uint32 m_ItemCursor = 0;
};

// The counts that a measured sample must leave as it found them.
struct SceneCounts
{
    size_t Characters = 0;
    size_t Sockets = 0;
    size_t Attached = 0;
    size_t Transforms = 0;
};

SceneCounts CountsOf(SocketBenchScene& scene)
{
    return {scene.CountCharacters(), scene.CountSockets(), scene.CountSocketsIn(BoneSocketState::Attached),
            scene.CountTransforms()};
}

void ExpectCounts(SocketBenchScene& scene, const SceneCounts& expected, const char* after)
{
    const SceneCounts counts = CountsOf(scene);
    EXPECT_EQ(counts.Characters, expected.Characters) << "characters after " << after;
    EXPECT_EQ(counts.Sockets, expected.Sockets) << "sockets after " << after;
    EXPECT_EQ(counts.Attached, expected.Attached) << "Attached sockets after " << after;
    EXPECT_EQ(counts.Transforms, expected.Transforms) << "Transform rows after " << after;
}

// The case name with the scene's counts, as the [BENCH] line prints it.
std::string CaseLabel(std::string_view caseName)
{
    return std::format("{} ({} characters, {} sockets, {} still props)", caseName, kCharacterCount,
                       kCharacterCount * kSocketsPerCharacter, kStillPropCount);
}

// The median over the repeats of one figure of each repeat's frames, and the spread of the repeats' medians.
TestUtils::MedianAndSpread FigureOverRepeats(const std::vector<std::vector<FrameTimes>>& repeats,
                                             double (*figure)(const FrameTimes&))
{
    std::vector<double> repeatMedians;
    repeatMedians.reserve(repeats.size());
    for (const std::vector<FrameTimes>& frames : repeats)
    {
        std::vector<double> values;
        values.reserve(frames.size());
        for (const FrameTimes& times : frames)
            values.push_back(figure(times));
        repeatMedians.push_back(TestUtils::Median(std::move(values)));
    }
    return TestUtils::MedianAndSpreadOf(repeatMedians);
}

double SpansOf(const FrameTimes& times) { return times.ResolveMs + times.SocketMs; }
double ResolveOf(const FrameTimes& times) { return times.ResolveMs; }
double SocketOf(const FrameTimes& times) { return times.SocketMs; }
double FrameOf(const FrameTimes& times) { return times.FrameMs; }
double ResolvedSocketsOf(const FrameTimes& times) { return double(times.ResolvedSockets); }

// Runs `measure` `samplesPerRepeat` times in each of kRepeats repeats, after kSettleFrames frames, and prints the
// case's [BENCH] line: median (the two system spans), resolve, socket and frame (FrameTimes), each the median of the
// repeats' medians, then the spread of median and of frame, and the median count of sockets resolved per frame.
void RunCase(std::string_view caseName, int samplesPerRepeat, FrameTimes (SocketBenchScene::*measure)())
{
    SocketBenchScene scene;
    scene.RunFrames(kSettleFrames);
    std::vector<std::vector<FrameTimes>> repeats(static_cast<size_t>(kRepeats));
    for (std::vector<FrameTimes>& frames : repeats)
    {
        frames.reserve(static_cast<size_t>(samplesPerRepeat));
        for (int sample = 0; sample < samplesPerRepeat; ++sample)
            frames.push_back((scene.*measure)());
    }
    const TestUtils::MedianAndSpread spans = FigureOverRepeats(repeats, &SpansOf);
    const TestUtils::MedianAndSpread frame = FigureOverRepeats(repeats, &FrameOf);
    std::printf("  [BENCH] Bone socket systems, %s: median=%.4f ms resolve=%.4f ms socket=%.4f ms frame=%.4f ms "
                "spread=%.4f ms frameSpread=%.4f ms resolved=%.0f sockets repeats=%d samples=%d\n",
                CaseLabel(caseName).c_str(), spans.Value, FigureOverRepeats(repeats, &ResolveOf).Value,
                FigureOverRepeats(repeats, &SocketOf).Value, frame.Value, spans.Spread, frame.Spread,
                FigureOverRepeats(repeats, &ResolvedSocketsOf).Value, kRepeats, samplesPerRepeat);
}

// The engine with its asset manager, for the humanoid rig of the slot sockets and the clip commands.
class SocketBench : public testing::Test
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

// The scene holds its counts; the step of each case changes what the case names; and a spawn sample and a destroy
// sample each leave the scene with the counts it had before them.
TEST_F(SocketBench, EachCaseChangesWhatItNames)
{
    SocketBenchScene scene;
    scene.RunFrame();
    const size_t socketCount = kCharacterCount * kSocketsPerCharacter;
    EXPECT_EQ(scene.CountCharacters(), kCharacterCount);
    EXPECT_EQ(scene.CountSockets(), socketCount);
    EXPECT_EQ(scene.CountSocketsIn(BoneSocketState::Attached), socketCount);
    EXPECT_EQ(scene.CountHeldItems(), socketCount);
    EXPECT_EQ(scene.CountStillProps(), kStillPropCount);
    scene.RunFrames(kSettleFrames);
    const SceneCounts start = CountsOf(scene);

    ECS::ChangeGate parentGate;
    parentGate.LastRunVersion = scene.World().GetGlobalSystemVersion();
    EXPECT_EQ(scene.MeasureIdleFrame().ResolvedSockets, 0u) << "the idle frame resolved a socket";
    EXPECT_FALSE(scene.World().Query<ECS::Read<Parent>>().IncludeDisabled().ColumnChangedSince<Parent>(parentGate))
        << "the idle frame wrote a Parent";

    parentGate.LastRunVersion = scene.World().GetGlobalSystemVersion();
    scene.MeasureReparentFrame();
    EXPECT_EQ(scene.World().GetComponent<Parent>(scene.StillPropAt(0).Prop)->Entity, scene.StillPropAt(1).Holder);
    EXPECT_TRUE(scene.World().Query<ECS::Read<Parent>>().IncludeDisabled().ColumnChangedSince<Parent>(parentGate))
        << "the reparent wrote no Parent";
    EXPECT_EQ(scene.CountStillProps(), kStillPropCount);

    parentGate.LastRunVersion = scene.World().GetGlobalSystemVersion();
    // A moved item has no socket at or below it: a pass that resolves the sockets a write reaches resolves none, and a
    // pass that resolves on every Parent write resolves all. A count between the two comes from the item's chunk.
    const uint64 moveResolved = scene.MeasureHeldItemMoveFrame().ResolvedSockets;
    EXPECT_TRUE(moveResolved == 0u || moveResolved == socketCount)
        << "the held item move resolved " << moveResolved << " sockets that the move does not reach";
    EXPECT_EQ(scene.World().GetComponent<Parent>(scene.CharacterAt(0).Items[0])->Entity, scene.CharacterAt(1).Sockets[0])
        << "the held item is not on the next character's socket";
    EXPECT_TRUE(scene.World().Query<ECS::Read<Parent>>().IncludeDisabled().ColumnChangedSince<Parent>(parentGate))
        << "the held item move wrote no Parent";
    EXPECT_EQ(scene.CountHeldItems(), socketCount);
    EXPECT_EQ(scene.CountSocketsIn(BoneSocketState::Attached), socketCount);

    const uint64 spawnResolves = scene.ResolveCount();
    scene.RunFrame(&SocketBenchScene::SpawnBatch);
    const size_t batchSockets = kBatchCount * kSocketsPerCharacter;
    EXPECT_EQ(scene.CountCharacters(), kCharacterCount + kBatchCount);
    EXPECT_EQ(scene.CountSocketsIn(BoneSocketState::Attached), socketCount + batchSockets);
    EXPECT_GE(scene.ResolveCount() - spawnResolves, batchSockets) << "the spawn frame did not resolve the new sockets";

    scene.RunFrames(kSettleFrames);
    scene.RunFrame(&SocketBenchScene::DestroyBatch);
    EXPECT_EQ(scene.CountCharacters(), kCharacterCount + kBatchCount / 2u) << "a wrapper alone leaves its root";
    EXPECT_EQ(scene.CountSockets(), socketCount + batchSockets / 2u);
    EXPECT_EQ(scene.CountSocketsIn(BoneSocketState::Attached), socketCount);
    EXPECT_EQ(scene.CountSocketsIn(BoneSocketState::NoCharacter), batchSockets / 2u);
    scene.RemoveBatch();
    scene.RunFrames(kSettleFrames);

    scene.MeasureSpawnFrame();
    ExpectCounts(scene, start, "a spawn sample");
    scene.MeasureDestroyFrame();
    ExpectCounts(scene, start, "a destroy sample");
}

// Manual measurement only; run each case by name with --gtest_also_run_disabled_tests.
TEST_F(SocketBench, DISABLED_IdleFrame)
{
    RunCase("idle frame", kFramesPerRepeat, &SocketBenchScene::MeasureIdleFrame);
}

TEST_F(SocketBench, DISABLED_OnePropReparentedPerFrame)
{
    RunCase("one prop reparented per frame", kFramesPerRepeat, &SocketBenchScene::MeasureReparentFrame);
}

TEST_F(SocketBench, DISABLED_OneHeldItemMovedBetweenCharactersPerFrame)
{
    RunCase("one held item moved between characters per frame", kFramesPerRepeat,
            &SocketBenchScene::MeasureHeldItemMoveFrame);
}

TEST_F(SocketBench, DISABLED_CharactersSpawnedInAFrame)
{
    RunCase(std::format("{} characters spawned in a frame", kBatchCount), kBatchesPerRepeat,
            &SocketBenchScene::MeasureSpawnFrame);
}

TEST_F(SocketBench, DISABLED_CharactersDestroyedInAFrame)
{
    RunCase(std::format("{} characters destroyed in a frame", kBatchCount), kBatchesPerRepeat,
            &SocketBenchScene::MeasureDestroyFrame);
}
