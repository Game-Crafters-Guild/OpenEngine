// AnimationSystem::Update on the CPU path (no device): once its kept lists are warm, playing
// animators ask for no memory, whatever their number; entities that share one runtime still
// animate it from the last of them; the palette signal rises exactly when a palette's inputs change.

#include <gtest/gtest.h>

#include "Assets/AnimationClip.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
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

    uint32 NewRuntime()
    {
        const uint32 runtimeId = Engine::Renderer::SkeletonStore::Instance().CreateRuntime(m_SkeletonId);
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
        animator.Time = time;
        animator.Flags = flags;
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, skeleton);
        world.AddComponentImmediate(entity, animator);
        return entity;
    }

    // Plays `count` looping animators, each on its own runtime, for three warm frames, then
    // counts the requests of one more frame.
    std::uint64_t CountSteadyFrame(uint32 count)
    {
        ECS::World world(nullptr);
        for (uint32 i = 0; i < count; ++i)
            AddAnimated(world, NewRuntime(), 0.0f, Components::AnimatorRef::kFlag_Loop);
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
} // namespace

TEST_F(AnimationSystemFrameMemoryTests, PlayingAnimatorsAskNoMemoryOnceWarm)
{
    const std::uint64_t few = CountSteadyFrame(4);
    const std::uint64_t many = CountSteadyFrame(16);
    EXPECT_EQ(few, 0u);
    EXPECT_EQ(many, few) << "the requests of a frame grow with the number of animated entities";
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

    world.GetComponentForWrite<Components::AnimatorRef>(hidden)->Time = 0.3f;
    EXPECT_FALSE(FrameSignalsPaletteChange(system, world, services))
        << "an entity whose runtime a later entity animates changes no palette";

    world.GetComponentForWrite<Components::SkeletonRef>(moved)->runtimeId = spare;
    EXPECT_TRUE(FrameSignalsPaletteChange(system, world, services))
        << "the same inputs on another runtime change that runtime's palette";

    world.GetComponentForWrite<Components::AnimatorRef>(moved)->Time = 0.25f;
    EXPECT_TRUE(FrameSignalsPaletteChange(system, world, services)) << "a new time changes a palette";
}
