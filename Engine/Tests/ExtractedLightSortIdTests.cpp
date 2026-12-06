// The extraction gives each light the SortId of its entity's Bits(). A light in a slot that the world uses
// again has another SortId, so the point shadow planner never takes the dead light's state for it.
// Device-gated (GTEST_SKIP without Vulkan), as the extraction harness is.

#include "ExtractionHarness.h"

#include "Components/Rendering/Light.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Engine/Rendering/RenderServices.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace
{
using namespace GameEngine;
using namespace GameEngine::Testing::ExtractionFastPath;

// Creates a point light, extracts one frame and returns the SortId of the one light the world submitted.
uint64_t ExtractPointLightSortId(ExtractionHarness& harness, ECS::EntityHandle& outEntity)
{
    ECS::Entity light = harness.world->Create();
    light.Set(MakeTransformAt(0.0f, 2.0f, 0.0f));
    Components::Light settings{};
    settings.Type = Components::LightType::Point;
    light.Set(settings);
    outEntity = light.GetHandle();

    harness.rs.ResetWorldLights(harness.worldId);
    harness.StepFrame();
    const auto lights = harness.rs.GetWorldLights(harness.worldId);
    EXPECT_EQ(lights.size(), 1u);
    return lights.empty() ? 0u : lights.front().SortId;
}

TEST_F(ExtractionFastPathTest, ALightInASlotThatTheWorldUsesAgainHasAnotherSortId)
{
    ExtractionHarness harness;
    ASSERT_TRUE(harness.Initialize(m_Device.get(), false));

    ECS::EntityHandle first;
    const uint64_t firstSortId = ExtractPointLightSortId(harness, first);
    harness.world->DestroyEntityImmediate(first);
    ECS::EntityHandle second;
    const uint64_t secondSortId = ExtractPointLightSortId(harness, second);

    ASSERT_EQ(second.Index, first.Index) << "the second light must take the slot of the first";
    EXPECT_EQ(firstSortId, first.Bits());
    EXPECT_EQ(secondSortId, second.Bits());
    EXPECT_NE(secondSortId, firstSortId) << "the new light took the SortId of the destroyed light";
}
} // namespace
