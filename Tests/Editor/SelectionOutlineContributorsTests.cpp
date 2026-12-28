#include <gtest/gtest.h>

#include "SceneView/SelectionOutlineContributors.h"

#include "Components/Hierarchy.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/SceneViewHidden.h"
#include "Components/Transform.h"
#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "SharedHeadlessDevice.h"

#include <vector>

namespace
{
using GameEngine::Components::Parent;
using GameEngine::Components::Transform;
using GameEngine::ECS::DisabledInHierarchySystem;
using GameEngine::ECS::Entity;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Editor::CollectSelectionOutlineContributors;

EntityHandle MakeOutlinedNode(World& world, EntityHandle parent = {})
{
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate<Transform>(entity, Transform{});
    if (parent.IsValid())
        world.AddComponentImmediate<Parent>(entity, Parent{parent});
    return entity;
}
} // namespace

// A selected parent outlines its subtree less the children switched off on their own. Switched off
// itself while it stays selected or hovered, it outlines nothing, and neither do its children, which
// the hierarchy pass takes out with it.
TEST(SelectionOutlineContributorsTests, EntitiesInactiveInTheHierarchyDrawNoOutline)
{
    World world;
    DisabledInHierarchySystem pass;
    const EntityHandle parent = MakeOutlinedNode(world);
    const EntityHandle child = MakeOutlinedNode(world, parent);
    const EntityHandle switchedOffChild = MakeOutlinedNode(world, parent);
    Entity(&world, switchedOffChild).SetEnabled(false);
    const EntityHandle selection[] = {parent};
    const EntityHandle descendants[] = {child, switchedOffChild};
    std::vector<EntityHandle> contributors;

    CollectSelectionOutlineContributors(world, {selection, descendants, {}, {}, true}, contributors);
    EXPECT_EQ(contributors, (std::vector<EntityHandle>{parent, child}));

    Entity(&world, parent).SetEnabled(false);
    pass.Update(world, 0.0f);
    CollectSelectionOutlineContributors(world, {selection, descendants, {}, {}, true}, contributors);
    EXPECT_TRUE(contributors.empty()) << "a switched-off parent and its children draw no outline";

    CollectSelectionOutlineContributors(world, {{}, {}, parent, descendants, true}, contributors);
    EXPECT_TRUE(contributors.empty()) << "hovering it outlines nothing either";
}

// The Scene View eye takes a mesh out of the way whatever the selection: a hidden selected or hovered
// entity draws no outline, and neither do the children hidden with it.
TEST(SelectionOutlineContributorsTests, EntitiesTheSceneViewEyeHidesDrawNoOutline)
{
    World world;
    const EntityHandle parent = MakeOutlinedNode(world);
    const EntityHandle child = MakeOutlinedNode(world, parent);
    const EntityHandle selection[] = {parent};
    const EntityHandle descendants[] = {child};
    std::vector<EntityHandle> contributors;

    world.AddComponentImmediate<GameEngine::Components::SceneViewHidden>(parent, {});
    world.AddComponentImmediate<GameEngine::Components::SceneViewHiddenInHierarchy>(child, {});
    CollectSelectionOutlineContributors(world, {selection, descendants, {}, {}, true}, contributors);
    EXPECT_TRUE(contributors.empty()) << "a hidden parent and its hidden children draw no outline";

    CollectSelectionOutlineContributors(world, {{}, {}, parent, descendants, true}, contributors);
    EXPECT_TRUE(contributors.empty()) << "hovering it outlines nothing either";
}

// The outline pass draws only a mesh that is on the card, so the kept mask must not outlive its arrival.
TEST(SelectionOutlineContributorsTests, AMeshThatCanBeDrawnNowDrawsTheOutlineAgain)
{
    using GameEngine::Rendering::MeshGPURegistry;
    GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no device";
    MeshGPURegistry onTheCard;
    onTheCard.Initialize(device);
    MeshGPURegistry withoutStorage;
    const GameEngine::Rendering::MeshGPUKey meshKey{GameEngine::GUID::Generate(), 0u};
    const GameEngine::Mesh mesh = GameEngine::Engine::Renderer::PrimitiveGenerator::GenerateCube();
    const auto handle = onTheCard.RegisterSubmesh(meshKey, mesh);
    const auto sameHandle = withoutStorage.RegisterSubmesh(meshKey, mesh);
    const bool sameContent = withoutStorage.Find(sameHandle)->contentHash == onTheCard.Find(handle)->contentHash;
    const bool drawable = onTheCard.IsEntryDrawable(*onTheCard.Find(handle));
    GameEngine::Components::MeshRenderer renderer{};
    renderer.meshGpuHandleId = static_cast<GameEngine::uint64>(handle);
    const auto drawnKey = GameEngine::Editor::AddOutlinedMeshToKey(1u, renderer, true, onTheCard);
    onTheCard.Shutdown();

    ASSERT_TRUE(sameHandle == handle && sameContent && drawable) << "premise: only the storage differs";
    EXPECT_NE(GameEngine::Editor::AddOutlinedMeshToKey(1u, renderer, true, withoutStorage), drawnKey);
}

// A blend shape or a spline edit puts new vertices under the handle that the renderer already holds. The kept outline
// mask must not show the old shape.
TEST(SelectionOutlineContributorsTests, NewVerticesUnderTheSameHandleDrawTheOutlineAgain)
{
    using GameEngine::Editor::AddOutlinedMeshToKey;
    constexpr GameEngine::uint64 kKey = 1u;
    GameEngine::Rendering::MeshGPURegistry meshes;
    const GameEngine::Rendering::MeshGPUKey meshKey{GameEngine::GUID::Generate(), 0u};
    GameEngine::Mesh mesh = GameEngine::Engine::Renderer::PrimitiveGenerator::GenerateCube();
    const auto handle = meshes.RegisterSubmesh(meshKey, mesh);
    GameEngine::Components::MeshRenderer renderer{};
    renderer.meshGpuHandleId = static_cast<GameEngine::uint64>(handle);

    const GameEngine::uint64 before = AddOutlinedMeshToKey(kKey, renderer, true, meshes);
    EXPECT_EQ(AddOutlinedMeshToKey(kKey, renderer, true, meshes), before) << "nothing changed: the mask is kept";
    EXPECT_NE(AddOutlinedMeshToKey(kKey, renderer, false, meshes), before) << "a renderer that switches off";

    mesh.Vertices[0].Position[1] += 1.0f;
    ASSERT_EQ(meshes.RegisterSubmesh(meshKey, mesh), handle);
    EXPECT_NE(AddOutlinedMeshToKey(kKey, renderer, true, meshes), before);
}
