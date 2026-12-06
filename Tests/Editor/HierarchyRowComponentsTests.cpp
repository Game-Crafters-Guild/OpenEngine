// The Hierarchy rebuilds every row for a component a row shows or a written order, and no row for
// a switch on or off, a Scene View eye or an order that a chunk move only stamped.

#include <gtest/gtest.h>

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/Light.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneViewHidden.h"
#include "Components/Transform.h"
#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/Hierarchy/HierarchyDataProvider.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace
{
using GameEngine::HierarchyDataProvider;
using GameEngine::Components::HierarchyOrder;
using GameEngine::Components::Name;
using GameEngine::Components::Parent;
using GameEngine::Components::Transform;
using GameEngine::ECS::DisabledInHierarchySystem;
using GameEngine::ECS::Entity;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;

constexpr int kRoots = 100;
constexpr int kChildrenPerRoot = 3;
// More runtime-only entities than HierarchyDataProvider::kIncrementalDeltaMax.
constexpr int kGenerated = 600;

EntityHandle MakeNode(World& world, const std::string& name, std::int32_t order, EntityHandle parent = {})
{
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate<Transform>(entity, Transform{});
    Name label{};
    std::strncpy(label.value, name.c_str(), sizeof(label.value) - 1);
    world.AddComponentImmediate<Name>(entity, label);
    HierarchyOrder place{};
    place.order = order;
    world.AddComponentImmediate<HierarchyOrder>(entity, place);
    if (parent.IsValid())
        world.AddComponentImmediate<Parent>(entity, Parent{parent});
    return entity;
}

// The entities a Changed<HierarchyOrder> scan reports since `gate`, as the Hierarchy panel's scan
// reads them, and how many of those the provider finds moved. Advances `gate`.
struct OrderScan
{
    std::size_t Reported = 0;
    std::size_t Moved = 0;
};

OrderScan ScanOrders(World& world, const HierarchyDataProvider& rows, GameEngine::ECS::ChangeGate& gate)
{
    const std::uint64_t entry = world.GetGlobalSystemVersion();
    OrderScan result;
    auto scan = world.Query<GameEngine::ECS::Read<HierarchyOrder>>();
    scan.IncludeDisabled();
    scan.Changed<HierarchyOrder>(gate);
    scan.Each([&result, &rows](EntityHandle e, const HierarchyOrder&)
              {
        ++result.Reported;
        result.Moved += rows.OrderMoved(e) ? 1 : 0; });
    gate.LastRunVersion = entry;
    return result;
}

// 100 roots with three children each, listed by a provider built once. With `generated` above 0, also
// one physics-settings entity and `generated` runtime-only entities, which the Hierarchy does not list.
struct UnitsScene
{
    World World;
    DisabledInHierarchySystem Pass;
    std::vector<EntityHandle> Roots;
    std::vector<EntityHandle> Generated;
    HierarchyDataProvider Rows{&World};

    explicit UnitsScene(int generated = 0)
    {
        for (int unit = 0; unit < kRoots; ++unit)
        {
            const EntityHandle root = MakeNode(World, "Unit" + std::to_string(unit), unit);
            Roots.push_back(root);
            for (int part = 0; part < kChildrenPerRoot; ++part)
                MakeNode(World, "Part" + std::to_string(part), part, root);
        }
        if (generated > 0)
            World.AddComponentImmediate(World.CreateEntity(), GameEngine::Components::PhysicsWorldSettingsComponent{});
        for (int piece = 0; piece < generated; ++piece)
        {
            Generated.push_back(World.CreateEntity());
            World.AddComponentImmediate(Generated.back(), GameEngine::Components::RuntimeOnlyEntity{});
        }
        Pass.Update(World, 0.0f);
        Rows.Rebuild();
    }
};
} // namespace

// A unit switched off, the next frame's derived state on its parts, and the unit switched on again:
// no step asks for a rebuild, and the diff marks no row. The rows whose state moved are the row
// activity's to repaint.
TEST(HierarchyRowComponentsTests, ASwitchOffAndOnAsksForNoRebuildAndMarksNoRow)
{
    UnitsScene scene;
    const std::uint64_t marked = scene.Rows.GetChangeVersion();
    Entity unit(&scene.World, scene.Roots[10]);

    std::vector<HierarchyDataProvider::DiffOutcome> steps;
    unit.SetEnabled(false);
    steps.push_back(scene.Rows.ApplyIdentityDiff());
    scene.Pass.Update(scene.World, 0.0f);
    steps.push_back(scene.Rows.ApplyIdentityDiff());
    unit.SetEnabled(true);
    steps.push_back(scene.Rows.ApplyIdentityDiff());
    scene.Pass.Update(scene.World, 0.0f);
    steps.push_back(scene.Rows.ApplyIdentityDiff());

    for (std::size_t step = 0; step < steps.size(); ++step)
    {
        EXPECT_FALSE(steps[step].AnyMembershipChange) << "step " << step;
        EXPECT_FALSE(steps[step].AsksForRebuild()) << "step " << step << " asks for a rebuild";
    }
    EXPECT_EQ(scene.Rows.GetChangeVersion(), marked) << "the diff marked rows";
}

// Hiding a unit in the Scene View, with the derived state on its parts, asks for no rebuild either.
TEST(HierarchyRowComponentsTests, HidingInTheSceneViewAsksForNoRebuild)
{
    UnitsScene scene;
    scene.World.AddComponentImmediate(scene.Roots[3], GameEngine::Components::SceneViewHidden{});
    for (const EntityHandle child : scene.Rows.ChildrenOf(scene.Roots[3]))
        scene.World.AddComponentImmediate(child, GameEngine::Components::SceneViewHiddenInHierarchy{});

    EXPECT_FALSE(scene.Rows.ApplyIdentityDiff().AsksForRebuild());
}

// A row with no name shows "Entity" and the handle text, the label the inspector and the entity picker use.
TEST(HierarchyRowComponentsTests, ARowWithNoNameShowsTheHandleText)
{
    World world;
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate<Transform>(entity, Transform{});
    HierarchyDataProvider rows{&world};
    rows.Rebuild();

    EXPECT_STREQ(rows.GetLabel(GameEngine::Editor::EncodeHierarchyTreeId(entity)), ("Entity " + entity.ToString()).c_str());
}

// Rows with no name sort by index as a number in the name and type modes: "Entity 10:1" lists
// after "Entity 9:1", not before "Entity 2:1", and "Entity 3:2" in a reused slot lists at index 3.
TEST(HierarchyRowComponentsTests, RowsWithNoNameSortByIndexInTheNameModes)
{
    constexpr int kUnnamedRows = 11;
    constexpr int kReusedRow = 3;
    World world;
    std::vector<EntityHandle> entities;
    for (int row = 0; row < kUnnamedRows; ++row)
    {
        entities.push_back(world.CreateEntity());
        world.AddComponentImmediate<Transform>(entities.back(), Transform{});
    }
    world.DestroyEntityImmediate(entities[kReusedRow]);
    const EntityHandle reused = world.CreateEntity();
    world.AddComponentImmediate<Transform>(reused, Transform{});
    ASSERT_EQ(reused.ToString(), "3:2") << "the world did not reuse the freed slot at its next version";
    entities[kReusedRow] = reused;

    for (const GameEngine::HierarchySortMode mode : {GameEngine::HierarchySortMode::Alphabetical, GameEngine::HierarchySortMode::Type})
    {
        SCOPED_TRACE("sort mode " + std::to_string(static_cast<int>(mode)));
        HierarchyDataProvider rows{&world};
        rows.SetSortMode(mode);
        rows.Rebuild();
        ASSERT_EQ(rows.GetChildCount(HierarchyDataProvider::kRootId), kUnnamedRows);
        for (int row = 0; row < kUnnamedRows; ++row)
            EXPECT_EQ(GameEngine::Editor::DecodeHierarchyTreeId(rows.GetChildId(HierarchyDataProvider::kRootId, row)).ToString(),
                      entities[row].ToString())
                << "row " << row;
    }
}

// A unit switched off among entities the Hierarchy does not list, then one of those destroyed: no
// step reads a row as created or destroyed, so no step falls back to a rebuild.
TEST(HierarchyRowComponentsTests, ASwitchAmongUnlistedEntitiesChangesNoRows)
{
    UnitsScene scene(kGenerated);
    Entity(&scene.World, scene.Roots[10]).SetEnabled(false);
    const HierarchyDataProvider::DiffOutcome off = scene.Rows.ApplyIdentityDiff();
    EXPECT_FALSE(off.Escalate) << "the switch escalated to a rebuild";
    EXPECT_FALSE(off.AnyMembershipChange) << "the unlisted entities read as created";

    scene.World.DestroyEntityImmediate(scene.Generated.front());
    const HierarchyDataProvider::DiffOutcome destroyed = scene.Rows.ApplyIdentityDiff();
    EXPECT_FALSE(destroyed.AnyMembershipChange) << "an unlisted entity read as a row";
    EXPECT_FALSE(destroyed.AnyDestroyed);
}

// An entity the Hierarchy does not list gets a row when it loses the component that hides it.
TEST(HierarchyRowComponentsTests, AnUnlistedEntityThatBecomesListedGetsARow)
{
    UnitsScene scene(1);
    const int roots = scene.Rows.GetChildCount(HierarchyDataProvider::kRootId);
    scene.World.RemoveComponentImmediate<GameEngine::Components::RuntimeOnlyEntity>(scene.Generated.front());

    EXPECT_TRUE(scene.Rows.ApplyIdentityDiff().AnyMembershipChange) << "the listed entity read as unchanged";
    EXPECT_EQ(scene.Rows.GetChildCount(HierarchyDataProvider::kRootId), roots + 1) << "the listed entity has no row";
}

// A component a row can show, added to or removed from one unit, asks for a rebuild once, also
// among entities the Hierarchy does not list.
TEST(HierarchyRowComponentsTests, AComponentARowShowsAsksForARebuildOnce)
{
    for (const int generated : {0, kGenerated})
    {
        SCOPED_TRACE("unlisted entities: " + std::to_string(generated));
        UnitsScene scene(generated);
        scene.World.AddComponentImmediate(scene.Roots[7], GameEngine::Components::Light{});
        const HierarchyDataProvider::DiffOutcome added = scene.Rows.ApplyIdentityDiff();
        EXPECT_TRUE(added.AsksForRebuild()) << "a Light added to a unit";
        EXPECT_FALSE(added.AnyMembershipChange || added.Escalate) << "the Light read as a create";
        EXPECT_FALSE(scene.Rows.ApplyIdentityDiff().AsksForRebuild()) << "the same Light asked twice";

        scene.World.RemoveComponentImmediate<GameEngine::Components::Light>(scene.Roots[7]);
        EXPECT_TRUE(scene.Rows.ApplyIdentityDiff().AsksForRebuild()) << "the Light removed again";
    }
}

// More new units than the per-entity ops take in one batch ask for a rebuild.
TEST(HierarchyRowComponentsTests, AMassCreateAsksForARebuild)
{
    UnitsScene scene;
    for (std::size_t unit = 0; unit <= HierarchyDataProvider::kIncrementalDeltaMax; ++unit)
        MakeNode(scene.World, "Spawned" + std::to_string(unit), 0);

    EXPECT_TRUE(scene.Rows.ApplyIdentityDiff().AsksForRebuild());
}

// Switching a unit off moves it and its parts to other chunks, which stamps their HierarchyOrder
// column: the panel's order scan reports them, and the provider finds no order moved. A written
// order is found moved.
TEST(HierarchyRowComponentsTests, ASwitchReportsOrdersThatDidNotMove)
{
    UnitsScene scene;
    GameEngine::ECS::ChangeGate gate;
    ScanOrders(scene.World, scene.Rows, gate);

    Entity(&scene.World, scene.Roots[10]).SetEnabled(false);
    scene.Pass.Update(scene.World, 0.0f);
    const OrderScan afterSwitch = ScanOrders(scene.World, scene.Rows, gate);
    ASSERT_GT(afterSwitch.Reported, 0u) << "the switch stamped no order, so this test is vacuous";
    EXPECT_EQ(afterSwitch.Moved, 0u) << afterSwitch.Moved << " of " << afterSwitch.Reported << " reported orders read as moved";

    scene.World.GetComponentForWrite<HierarchyOrder>(scene.Roots[20])->order = 500;
    EXPECT_EQ(ScanOrders(scene.World, scene.Rows, gate).Moved, 1u) << "a written order was not found moved";
}
