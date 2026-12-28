// AnimatorApi.GetTime through its export (GE_Animator_GetTimeOnEntity): the read that a script makes each frame.

#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Hierarchy.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "Memory/AllocationCountScope.h"
#include "Scripting/AnimatorABI.h"

#include <gtest/gtest.h>

#include <cstdint>

using namespace GameEngine;

// The pose subtree of the Animator holds two meshes with no clip before the one that plays, so each read walks it.
TEST(ScriptingAbiAnimatorTime, AWarmReadOfTheClipTimeOfAnAnimatorAsksNoMemory)
{
    ECS::World world(nullptr);
    Engine::Renderer::RegisterRenderWorldHooks(world);
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Components::Animator{});
    for (int child = 0; child < 2; ++child)
        world.AddComponentImmediate(world.CreateEntity(), Components::Parent{root});
    const ECS::EntityHandle part = world.CreateEntity();
    world.AddComponentImmediate(part, Components::Parent{root});
    Components::AnimatorRef animatorRef{};
    animatorRef.AnchorTime = 0.25f;
    world.AddComponentImmediate(part, animatorRef);

    const GE_Handle handle = static_cast<GE_Handle>(reinterpret_cast<uintptr_t>(&world));
    const GE_ECS_Entity rootId = static_cast<GE_ECS_Entity>(root.Bits());
    float timeSeconds = -1.0f;
    ASSERT_EQ(GE_Animator_GetTimeOnEntity(handle, rootId, &timeSeconds), GE_Result_Ok);
    ASSERT_FLOAT_EQ(timeSeconds, 0.25f);

    std::uint64_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = 0; frame < 8; ++frame)
            GE_Animator_GetTimeOnEntity(handle, rootId, &timeSeconds);
        requests = scope.Count();
    }
    EXPECT_EQ(requests, 0u);
    EXPECT_FLOAT_EQ(timeSeconds, 0.25f);
}
