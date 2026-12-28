// AnimationSystem::Update on the CPU path (no device): once its kept lists are warm, playing
// animators ask for no memory, whatever their number; entities that share one runtime still
// animate it from the last of them; the palette signal rises exactly when a palette's inputs change.

#include <gtest/gtest.h>

#include "Assets/AnimationClip.h"
#include "ChangedRowsSince.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/Playback/WorldPlayback.h"
#include "Engine/Rendering/RenderServices.h"
#include "Memory/AllocationCountScope.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

using namespace GameEngine;

namespace
{
constexpr float32 kFrameStep = 1.0f / 60.0f;

class AnimationSystemFrameMemoryTests : public testing::Test
{
protected:
    void SetUp() override
    {
        auto& clips = Engine::Renderer::ClipStore::Instance();
        clips.ClearForTest();
        AnimKeyframe start{};
        start.rotation[3] = 1.0f;
        start.scale[0] = start.scale[1] = start.scale[2] = 1.0f;
        AnimKeyframe end = start;
        end.time = 1.0f;
        end.translation[0] = 1.0f;
        AnimChannel channel{};
        channel.boneIndex = 0;
        channel.path = AnimPath::Translation;
        channel.keys = {start, end};
        const GUID guid = GUID::Generate();
        auto clip = MakeShared<AnimationClip>(guid, "Synthetic://FrameMemory");
        clip->SetChannelsAndDurationForTest({channel}, 1.0f);
        clips.RegisterRuntimeClip(guid, clip);
        m_ClipIndex = clips.GetIndexIfPresent(guid);
        ASSERT_NE(m_ClipIndex, 0u);

        auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
        m_SkeletonId = skeletons.CreateSkeleton(1);
        auto* skeleton = skeletons.Get(m_SkeletonId);
        ASSERT_NE(skeleton, nullptr);
        skeleton->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f};
        skeleton->RestScale = {1.0f, 1.0f, 1.0f};
        skeleton->SkinJointCount = 1;
        skeleton->JointNodes = {0};
        for (const size_t diagonal : {0u, 5u, 10u, 15u})
        {
            skeleton->BindPose[diagonal] = 1.0f;
            skeleton->InverseBind[diagonal] = 1.0f;
        }
    }

    void TearDown() override
    {
        for (const uint32 runtimeId : m_Runtimes)
            Engine::Renderer::SkeletonStore::Instance().ReleaseRuntime(runtimeId);
        Engine::Renderer::ClipStore::Instance().ClearForTest();
    }

    uint32 NewRuntime(Engine::Renderer::SkeletonRuntimeKind kind = Engine::Renderer::SkeletonRuntimeKind::Skin)
    {
        const uint32 runtimeId = Engine::Renderer::SkeletonStore::Instance().CreateRuntime(m_SkeletonId, kind);
        m_Runtimes.push_back(runtimeId);
        return runtimeId;
    }

    ECS::EntityHandle AddAnimated(ECS::World& world, uint32 runtimeId, float32 time, uint32 flags)
    {
        Components::SkeletonRef skeleton;
        skeleton.skeletonId = m_SkeletonId;
        skeleton.runtimeId = runtimeId;
        Components::AnimatorRef animator;
        animator.ClipIndex = m_ClipIndex;
        animator.AnchorTime = time;
        animator.Flags = flags;
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, skeleton);
        world.AddComponentImmediate(entity, animator);
        return entity;
    }

    // Plays `count` looping animators, each on its own runtime of `kind`, for three warm frames, then
    // counts the requests of one more frame.
    std::uint64_t CountSteadyFrame(uint32 count,
                                   Engine::Renderer::SkeletonRuntimeKind kind = Engine::Renderer::SkeletonRuntimeKind::Skin)
    {
        ECS::World world(nullptr);
        for (uint32 i = 0; i < count; ++i)
            AddAnimated(world, NewRuntime(kind), 0.0f, Components::AnimatorRef::kFlag_Loop);
        Engine::Renderer::AnimationSystem system(nullptr);
        for (int frame = 0; frame < 3; ++frame)
            system.Update(world, kFrameStep);
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        system.Update(world, kFrameStep);
        return scope.Count();
    }

    uint32 m_ClipIndex = 0;
    uint32 m_SkeletonId = 0;
    std::vector<uint32> m_Runtimes;
};

// The x translation of the first skin matrix of a runtime, or -1 when it has no palette.
float SkinTranslationX(uint32 runtimeId)
{
    const auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(runtimeId);
    return runtime && runtime->CompactSkinMatrices.size() >= 16u ? runtime->CompactSkinMatrices[12] : -1.0f;
}

// Seeks `entity` to `time` as a writer does: the part plays from there at the next update.
void Seek(ECS::World& world, ECS::EntityHandle entity, float32 time)
{
    Components::AnimatorRef state = Engine::Renderer::Playback::Snapshot(world, entity);
    state.AnchorTime = time;
    Engine::Renderer::Playback::Reanchor(world, entity, state);
}

// Gives each of `bodies` its own speed near `speed`, as a game does for a body whose speed follows its movement.
void SetSpeeds(ECS::World& world, const std::vector<ECS::EntityHandle>& bodies, float32 speed)
{
    for (size_t i = 0; i < bodies.size(); ++i)
        world.GetComponentForWrite<Components::AnimatorRef>(bodies[i])->Speed = speed + 0.01f * static_cast<float32>(i);
}
} // namespace

TEST_F(AnimationSystemFrameMemoryTests, PlayingAnimatorsAskNoMemoryOnceWarm)
{
    const std::uint64_t few = CountSteadyFrame(4);
    const std::uint64_t many = CountSteadyFrame(16);
    EXPECT_EQ(few, 0u);
    EXPECT_EQ(many, few) << "the requests of a frame grow with the number of animated entities";
}

// Animators on Pose runtimes that no bone watches skip the sample and still ask for no memory once warm.
TEST_F(AnimationSystemFrameMemoryTests, PlayingAnimatorsOnUnwatchedPoseRuntimesAskNoMemoryOnceWarm)
{
    EXPECT_EQ(CountSteadyFrame(16, Engine::Renderer::SkeletonRuntimeKind::Pose), 0u);
}

// A resting creature can have many mesh parts. Starting the other parts should use the warmed
// runtime's storage, and the last part's clock must still be the one that supplies the pose.
TEST_F(AnimationSystemFrameMemoryTests, MorePausedPartsOfWarmRuntimesNeedNoMoreFrameStorage)
{
    ECS::World world(nullptr);
    constexpr uint32 kCreatures = 270;
    constexpr uint32 kParts = 1239;
    std::vector<ECS::EntityHandle> parts;
    for (uint32 i = 0; i < kCreatures; ++i)
        NewRuntime();
    for (uint32 i = 0; i < kParts; ++i)
    {
        auto entity = AddAnimated(world, m_Runtimes[i % kCreatures], i < kCreatures ? 0.25f : 0.75f,
                                  Components::AnimatorRef::kFlag_Paused);
        if (i >= kCreatures)
            world.GetComponentForWrite<Components::AnimatorRef>(entity)->ClipIndex = 0;
        parts.push_back(entity);
    }
    Engine::Renderer::AnimationSystem system(nullptr);
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, kFrameStep);
    for (const auto id : m_Runtimes)
        ASSERT_NEAR(SkinTranslationX(id), 0.25f, 1e-4f);
    for (uint32 i = kCreatures; i < kParts; ++i)
        world.GetComponentForWrite<Components::AnimatorRef>(parts[i])->ClipIndex = m_ClipIndex;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        system.Update(world, kFrameStep);
        EXPECT_EQ(scope.Count(), 0u);
    }
    for (const auto id : m_Runtimes)
        EXPECT_NEAR(SkinTranslationX(id), 0.75f, 1e-4f);
}

TEST_F(AnimationSystemFrameMemoryTests, PausedSiblingsKeepTheLastPlayableClipAndResumeFromItsClock)
{
    ECS::World world(nullptr);
    const auto id = NewRuntime();
    const auto first = AddAnimated(world, id, 0.25f, Components::AnimatorRef::kFlag_Paused);
    const auto last = AddAnimated(world, id, 0.75f, Components::AnimatorRef::kFlag_Paused);
    const auto unresolved = AddAnimated(world, id, 0.5f, Components::AnimatorRef::kFlag_Paused);
    world.GetComponentForWrite<Components::AnimatorRef>(unresolved)->ClipIndex = UINT32_MAX;
    Engine::Renderer::AnimationSystem system(nullptr);
    system.Update(world, kFrameStep);
    EXPECT_NEAR(SkinTranslationX(id), 0.75f, 1e-4f);

    // Seek while paused, then let the other part take over the same runtime.
    Seek(world, last, 0.625f);
    system.Update(world, kFrameStep);
    EXPECT_NEAR(SkinTranslationX(id), 0.625f, 1e-4f);
    world.GetComponentForWrite<Components::AnimatorRef>(last)->ClipIndex = 0;
    world.GetComponentForWrite<Components::AnimatorRef>(first)->Flags = Components::AnimatorRef::kFlag_Loop;
    system.Update(world, kFrameStep);
    EXPECT_NEAR(SkinTranslationX(id), 0.25f + kFrameStep, 1e-4f);
}

TEST_F(AnimationSystemFrameMemoryTests, APartThatDoesNotSupplyThePoseStillFinishesItsFade)
{
    ECS::World world(nullptr);
    const uint32 id = NewRuntime();
    const auto first = AddAnimated(world, id, 0.0f, 0u);
    AddAnimated(world, id, 0.5f, Components::AnimatorRef::kFlag_Loop);

    auto next = MakeShared<AnimationClip>(GUID::Generate(), "Synthetic://NextClip");
    next->SetChannelsAndDurationForTest({}, 2.0f);
    const uint32 clip = Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(next->GetGUID(), next);
    ASSERT_NE(clip, 0u);
    Engine::Renderer::Playback::SetAnimation(*world.GetComponentForWrite<Components::AnimatorRef>(first), clip, 0.25f);

    Engine::Renderer::AnimationSystem system(nullptr);
    system.Update(world, 0.125f);
    const auto* playback = Engine::Renderer::WorldPlayback::Find(world);
    ASSERT_NE(playback, nullptr);
    const auto& clocks = playback->Clocks(Engine::Renderer::PlaybackRoute::Clip);
    ASSERT_EQ(clocks.GetLiveCount(), 4u) << "the two playing clips, the outgoing clip and the fade";

    system.Update(world, 0.125f);
    EXPECT_FLOAT_EQ(Engine::Renderer::Playback::ClipTimeOf(world, first), 0.25f);
    EXPECT_NEAR(SkinTranslationX(id), 0.75f, 1e-4f);

    // A released clock stays readable for one frame. Only the two playing clips should remain after it.
    system.Update(world, 0.125f);
    system.Update(world, 0.125f);
    EXPECT_EQ(clocks.GetLiveCount(), 2u);
}

// Applying one part twice cannot take another part's turn. A held part resumes at its last time, including
// when its next system is the retargeter. Removing a part and reusing its slot must preserve the other holds.
TEST_F(AnimationSystemFrameMemoryTests, MissingPartsHoldAcrossRepeatVisitsAndRouteChanges)
{
    using Engine::Renderer::ClipStore;
    using Engine::Renderer::PlaybackRoute;
    using Engine::Renderer::WorldPlayback;

    ECS::World world(nullptr);
    WorldPlayback& playback = WorldPlayback::Acquire(world);
    const auto first = world.CreateEntity();
    const auto second = world.CreateEntity();
    const auto removed = world.CreateEntity();
    Components::AnimatorRef clip{};
    clip.ClipIndex = m_ClipIndex;
    const auto apply = [&](ECS::EntityHandle entity, PlaybackRoute route)
    {
        return playback.Apply(entity, clip, route, 1.0f, ClipStore::Instance());
    };
    const auto advance = [&](PlaybackRoute route)
    {
        playback.HoldUnvisited(route);
        playback.Clocks(route).Advance(0.125);
    };

    playback.BeginVisit(PlaybackRoute::Clip);
    const uint32 a = apply(first, PlaybackRoute::Clip);
    const uint32 b = apply(second, PlaybackRoute::Clip);
    apply(removed, PlaybackRoute::Clip);
    advance(PlaybackRoute::Clip);

    playback.BeginVisit(PlaybackRoute::Clip);
    WorldPlayback::ReleasePartInWorld(world.GetWorldId(), removed);
    apply(first, PlaybackRoute::Clip);
    apply(first, PlaybackRoute::Clip);
    advance(PlaybackRoute::Clip);
    EXPECT_EQ(playback.TimesOf(playback.Part(a)).Clip, 0.25f);
    EXPECT_EQ(playback.TimesOf(playback.Part(b)).Clip, 0.125f);

    playback.BeginVisit(PlaybackRoute::Retarget);
    apply(second, PlaybackRoute::Retarget);
    const auto third = world.CreateEntity();
    const uint32 c = apply(third, PlaybackRoute::Retarget);
    advance(PlaybackRoute::Retarget);
    playback.BeginVisit(PlaybackRoute::Clip);
    apply(second, PlaybackRoute::Clip);
    advance(PlaybackRoute::Clip);
    playback.BeginVisit(PlaybackRoute::Retarget);
    advance(PlaybackRoute::Retarget);
    EXPECT_EQ(playback.TimesOf(playback.Part(a)).Clip, 0.25f);
    EXPECT_EQ(playback.TimesOf(playback.Part(b)).Clip, 0.375f);
    EXPECT_EQ(playback.TimesOf(playback.Part(c)).Clip, 0.125f);

    WorldPlayback::ReleasePartInWorld(world.GetWorldId(), first);
    WorldPlayback::ReleasePartInWorld(world.GetWorldId(), second);
    WorldPlayback::ReleasePartInWorld(world.GetWorldId(), third);
    EXPECT_EQ(WorldPlayback::Find(world), nullptr);
}

// A steady frame advances one clock per lap and speed and writes no part: eight looping animators at two speeds and
// four phases read two clocks, a paused one reads none, and after the frame no AnimatorRef row and no morph weight
// is marked, while every playing animator's clip time moved.
TEST_F(AnimationSystemFrameMemoryTests, ASteadyFrameAdvancesOneClockPerLapAndSpeedAndWritesNoPart)
{
    ECS::World world(nullptr);
    std::vector<ECS::EntityHandle> playing;
    for (uint32 i = 0; i < 8; ++i)
    {
        const ECS::EntityHandle entity = AddAnimated(world, NewRuntime(), 0.125f * static_cast<float32>(i % 4),
                                                     Components::AnimatorRef::kFlag_Loop);
        world.GetComponentForWrite<Components::AnimatorRef>(entity)->Speed = i < 4 ? 1.0f : 2.0f;
        playing.push_back(entity);
    }
    world.AddComponentImmediate(playing[0], Components::MorphTargetWeights{});
    AddAnimated(world, NewRuntime(), 0.0f, Components::AnimatorRef::kFlag_Loop | Components::AnimatorRef::kFlag_Paused);
    Engine::Renderer::AnimationSystem system(nullptr);
    system.Update(world, kFrameStep);
    system.Update(world, kFrameStep);

    std::vector<float32> before;
    for (const ECS::EntityHandle entity : playing)
        before.push_back(Engine::Renderer::Playback::ClipTimeOf(world, entity));
    const uint64 gate = world.GetGlobalSystemVersion();
    system.Update(world, kFrameStep);

    EXPECT_TRUE(TestUtils::RowsChangedSince<Components::AnimatorRef>(world, gate).empty())
        << "a steady frame wrote an AnimatorRef";
    EXPECT_LE(world.GetEntityColumnVersion(playing[0], ECS::GetComponentTypeId<Components::MorphTargetWeights>()), gate)
        << "the morph weights of an animator whose clip has no morph channel";
    const Engine::Renderer::WorldPlayback* playback = Engine::Renderer::WorldPlayback::Find(world);
    ASSERT_NE(playback, nullptr);
    EXPECT_EQ(playback->Clocks(Engine::Renderer::PlaybackRoute::Clip).GetLiveCount(), 2u)
        << "the parts of one lap and speed read one clock";
    for (size_t i = 0; i < playing.size(); ++i)
        EXPECT_NE(Engine::Renderer::Playback::ClipTimeOf(world, playing[i]), before[i]) << "animator " << i;
}

// Bodies that change their speed every frame: after the first change each part has a clock of its own and changes
// its rate in place, so a warm frame makes and frees no clock and asks for no memory, and the time stays continuous.
TEST_F(AnimationSystemFrameMemoryTests, BodiesThatChangeSpeedEveryFrameMakeNoClockAndAskNoMemory)
{
    constexpr uint32 kBodies = 8;
    constexpr float32 kSpeedStep = 0.05f;
    ECS::World world(nullptr);
    std::vector<ECS::EntityHandle> bodies;
    for (uint32 i = 0; i < kBodies; ++i)
        bodies.push_back(AddAnimated(world, NewRuntime(), 0.0f, Components::AnimatorRef::kFlag_Loop));
    // A body that keeps its speed shares the first clock, so the first change moves each body to a clock of its own.
    AddAnimated(world, NewRuntime(), 0.0f, Components::AnimatorRef::kFlag_Loop);
    Engine::Renderer::AnimationSystem system(nullptr);
    float32 speed = 1.0f;
    system.Update(world, kFrameStep);
    for (int frame = 0; frame < 3; ++frame)
    {
        speed += kSpeedStep;
        SetSpeeds(world, bodies, speed);
        system.Update(world, kFrameStep);
    }
    const Engine::Renderer::WorldPlayback* playback = Engine::Renderer::WorldPlayback::Find(world);
    ASSERT_NE(playback, nullptr);
    const Engine::Renderer::PlaybackClockTable& clocks = playback->Clocks(Engine::Renderer::PlaybackRoute::Clip);
    const uint64 made = clocks.GetMadeCount();
    const uint64 freed = clocks.GetFreedCount();
    const float32 before = Engine::Renderer::Playback::ClipTimeOf(world, bodies[0]);

    speed += kSpeedStep;
    SetSpeeds(world, bodies, speed);
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    system.Update(world, kFrameStep);
    const std::uint64_t requests = scope.Count();

    EXPECT_EQ(requests, 0u);
    EXPECT_EQ(clocks.GetMadeCount(), made) << "a speed change made a clock";
    EXPECT_EQ(clocks.GetFreedCount(), freed) << "a speed change freed a clock";
    EXPECT_EQ(clocks.GetLiveCount(), kBodies + 1u) << "a clock per body, and the shared clock of the steady body";
    EXPECT_NEAR(Engine::Renderer::Playback::ClipTimeOf(world, bodies[0]), before + kFrameStep * speed, 1.0e-5f)
        << "the time goes on from where it was, at the new speed";
}

// The mesh parts of resting creatures have no clip, and then all start to move: the parts that gain a clip in a warm
// world ask for no memory, because the world's playback holds room for every AnimatorRef row.
TEST_F(AnimationSystemFrameMemoryTests, PartsThatGainAClipInAWarmWorldAskNoMemory)
{
    constexpr uint32 kCreatures = 64;
    constexpr uint32 kPartsPerCreature = 5;
    ECS::World world(nullptr);
    std::vector<ECS::EntityHandle> resting;
    for (uint32 creature = 0; creature < kCreatures; ++creature)
    {
        const uint32 runtimeId = NewRuntime();
        AddAnimated(world, runtimeId, 0.0f, Components::AnimatorRef::kFlag_Loop);
        for (uint32 part = 1; part < kPartsPerCreature; ++part)
        {
            const ECS::EntityHandle entity = AddAnimated(world, runtimeId, 0.0f, Components::AnimatorRef::kFlag_Loop);
            world.GetComponentForWrite<Components::AnimatorRef>(entity)->ClipIndex = 0;
            resting.push_back(entity);
        }
    }
    Engine::Renderer::AnimationSystem system(nullptr);
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, kFrameStep);
    for (const ECS::EntityHandle entity : resting)
        world.GetComponentForWrite<Components::AnimatorRef>(entity)->ClipIndex = m_ClipIndex;

    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    system.Update(world, kFrameStep);
    EXPECT_EQ(scope.Count(), 0u);
    const Engine::Renderer::WorldPlayback* playback = Engine::Renderer::WorldPlayback::Find(world);
    ASSERT_NE(playback, nullptr);
    EXPECT_EQ(playback->Clocks(Engine::Renderer::PlaybackRoute::Clip).GetLiveCount(), 1u)
        << "the parts of one lap and speed read one clock";
}

TEST_F(AnimationSystemFrameMemoryTests, EntitiesSharingARuntimeAnimateItFromTheLastOne)
{
    ECS::World world(nullptr);
    const uint32 shared = NewRuntime();
    const uint32 alone = NewRuntime();
    AddAnimated(world, shared, 0.25f, Components::AnimatorRef::kFlag_Paused);
    AddAnimated(world, alone, 0.5f, Components::AnimatorRef::kFlag_Paused);
    AddAnimated(world, shared, 0.75f, Components::AnimatorRef::kFlag_Paused);
    Engine::Renderer::AnimationSystem system(nullptr);
    system.Update(world, kFrameStep);

    EXPECT_NEAR(SkinTranslationX(shared), 0.75f, 1e-4f);
    EXPECT_NEAR(SkinTranslationX(alone), 0.5f, 1e-4f);
}

namespace
{
// Runs one frame and says whether it advanced the world's shadow-caster content version: a palette
// change notice advances it.
bool FrameSignalsPaletteChange(Engine::Renderer::AnimationSystem& system, ECS::World& world,
                               const Engine::Renderer::RenderServices& services)
{
    const std::uint64_t before = services.ReadShadowCasterContentVersion(world.GetWorldId());
    system.Update(world, kFrameStep);
    return services.ReadShadowCasterContentVersion(world.GetWorldId()) != before;
}
} // namespace

TEST_F(AnimationSystemFrameMemoryTests, PaletteSignalRisesExactlyWhenAPalettesInputsChange)
{
    // Render services without a device: every item samples on the CPU.
    Engine::Renderer::RenderServices services;
    ECS::World world(nullptr);
    std::array<uint32, 4> runtimes{NewRuntime(), NewRuntime(), NewRuntime(), NewRuntime()};
    std::sort(runtimes.begin(), runtimes.end());
    const auto [shared, first, second, spare] = runtimes;
    // The entities are not in runtime id order, and two of them share the lowest runtime.
    const ECS::EntityHandle hidden = AddAnimated(world, shared, 0.25f, Components::AnimatorRef::kFlag_Paused);
    AddAnimated(world, second, 0.5f, Components::AnimatorRef::kFlag_Paused);
    const ECS::EntityHandle moved = AddAnimated(world, first, 0.5f, Components::AnimatorRef::kFlag_Paused);
    AddAnimated(world, shared, 0.75f, Components::AnimatorRef::kFlag_Paused);
    Engine::Renderer::AnimationSystem system(&services);

    EXPECT_TRUE(FrameSignalsPaletteChange(system, world, services)) << "the first frame sets the palettes";
    EXPECT_FALSE(FrameSignalsPaletteChange(system, world, services)) << "the same inputs keep the palettes";

    Seek(world, hidden, 0.3f);
    EXPECT_FALSE(FrameSignalsPaletteChange(system, world, services))
        << "an entity whose runtime a later entity animates changes no palette";

    world.GetComponentForWrite<Components::SkeletonRef>(moved)->runtimeId = spare;
    EXPECT_TRUE(FrameSignalsPaletteChange(system, world, services))
        << "the same inputs on another runtime change that runtime's palette";

    Seek(world, moved, 0.25f);
    EXPECT_TRUE(FrameSignalsPaletteChange(system, world, services)) << "a new time changes a palette";
}
