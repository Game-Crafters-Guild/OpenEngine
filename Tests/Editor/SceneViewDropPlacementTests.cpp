// The drop preview of a model is destroyed whole: its root and every entity under it.

#include "SceneView/SceneViewDropPlacement.h"

#include "Components/Hierarchy.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

#include <gtest/gtest.h>

using namespace GameEngine;

// A model's root, the carrier of one of its nodes, and the part under the carrier: the shape the model entity factory
// spawns for a model with an animated node. A destroyed preview leaves none of them.
TEST(SceneViewDropPlacementTests, ADestroyedDropPreviewLeavesNoNodeCarrier)
{
    ECS::World world(nullptr);
    const ECS::EntityHandle root = world.CreateEntity();
    const ECS::EntityHandle carrier = world.CreateEntity();
    world.AddComponentImmediate(carrier, Components::Parent{root});
    const ECS::EntityHandle part = world.CreateEntity();
    world.AddComponentImmediate(part, Components::Parent{carrier});

    Editor::DestroyDroppedModel(world, root);

    EXPECT_FALSE(world.IsValid(root));
    EXPECT_FALSE(world.IsValid(carrier)) << "the node carrier outlived the preview";
    EXPECT_FALSE(world.IsValid(part));
}
