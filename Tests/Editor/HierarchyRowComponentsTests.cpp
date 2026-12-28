// Which changes of an entity's components change its Hierarchy row: a component a row shows and a written order do,
// a switch on or off, a Scene View eye and an order that a chunk move only stamped do not.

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
#include "UI/Controls/TreeView.h"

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

// 100 roots with three children each, listed by a provider built once. With `generated` above 0, also
// one physics-settings entity and `generated` runtime-only entities, which the Hierarchy does not list.
struct UnitsScene
{
    World World;
    DisabledInHierarchySystem Pass;
    std::vector<EntityHandle> Roots;
    std::vector<EntityHandle> Generated;
    HierarchyDataProvider Rows{&World};
    GameEngine::TreeView Tree;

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

    HierarchyDataProvider::SyncResult Sync() { return Rows.Sync(Tree); }
};
} // namespace

// A unit switched off, the next frame's derived state on its parts, and the unit switched on again: no step changes or
// marks a row. The rows whose state moved are the row activity's to repaint. The moves stamp the order column too.
TEST(HierarchyRowComponentsTests, ASwitchOffAndOnChangesAndMarksNoRow)
{
    UnitsScene scene;
    const std::uint64_t marked = scene.Rows.GetChangeVersion();
    Entity unit(&scene.World, scene.Roots[10]);

    std::vector<HierarchyDataProvider::SyncResult> steps;
    unit.SetEnabled(false);
    steps.push_back(scene.Sync());
    scene.Pass.Update(scene.World, 0.0f);
    steps.push_back(scene.Sync());
    unit.SetEnabled(true);
    steps.push_back(scene.Sync());
    scene.Pass.Update(scene.World, 0.0f);
    steps.push_back(scene.Sync());

    for (std::size_t step = 0; step < steps.size(); ++step)
    {
        EXPECT_GT(steps[step].RowsCompared, 0u) << "step " << step << " moved no row, so this test is vacuous";
        EXPECT_FALSE(steps[step].AnyRowDiffers()) << "step " << step;
    }
    EXPECT_EQ(scene.Rows.GetChangeVersion(), marked) << "a sync marked rows";
}

// Hiding a unit in the Scene View, with the derived state on its parts, changes no row either.
TEST(HierarchyRowComponentsTests, HidingInTheSceneViewChangesNoRow)
{
    UnitsScene scene;
    scene.World.AddComponentImmediate(scene.Roots[3], GameEngine::Components::SceneViewHidden{});
    for (const EntityHandle child : scene.Rows.ChildrenOf(scene.Roots[3]))
        scene.World.AddComponentImmediate(child, GameEngine::Components::SceneViewHiddenInHierarchy{});

    EXPECT_FALSE(scene.Sync().AnyRowDiffers());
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

// A unit switched off among entities the Hierarchy does not list, then one of those destroyed: no step reads one of
// them as a row that came or went.
TEST(HierarchyRowComponentsTests, AChangeAmongUnlistedEntitiesChangesNoRows)
{
    UnitsScene scene(kGenerated);
    Entity(&scene.World, scene.Roots[10]).SetEnabled(false);
    EXPECT_FALSE(scene.Sync().AnyRowDiffers()) << "the unlisted entities read as created";

    scene.World.DestroyEntityImmediate(scene.Generated.front());
    EXPECT_FALSE(scene.Sync().AnyRowDiffers()) << "an unlisted entity read as a row";
}

// An entity the Hierarchy does not list gets a row when it loses the component that hides it, and loses the row
// when it gets that component back.
TEST(HierarchyRowComponentsTests, AnUnlistedEntityThatBecomesListedGetsARow)
{
    UnitsScene scene(1);
    const int roots = scene.Rows.GetChildCount(HierarchyDataProvider::kRootId);
    scene.World.RemoveComponentImmediate<GameEngine::Components::RuntimeOnlyEntity>(scene.Generated.front());
    scene.World.AddComponentImmediate(scene.Generated.front(), Transform{});
    EXPECT_EQ(scene.Sync().RowsAdded, 1u) << "the listed entity read as unchanged";
    EXPECT_EQ(scene.Rows.GetChildCount(HierarchyDataProvider::kRootId), roots + 1) << "the listed entity has no row";

    scene.World.AddComponentImmediate(scene.Generated.front(), GameEngine::Components::RuntimeOnlyEntity{});
    EXPECT_EQ(scene.Sync().RowsLost, 1u);
    EXPECT_EQ(scene.Rows.GetChildCount(HierarchyDataProvider::kRootId), roots);
}

// A component a row can show, added to or removed from one unit, changes that unit's row once and builds no other,
// also among entities the Hierarchy does not list.
TEST(HierarchyRowComponentsTests, AComponentARowShowsChangesThatRowOnce)
{
    for (const int generated : {0, kGenerated})
    {
        SCOPED_TRACE("unlisted entities: " + std::to_string(generated));
        UnitsScene scene(generated);
        scene.World.AddComponentImmediate(scene.Roots[7], GameEngine::Components::Light{});
        const HierarchyDataProvider::SyncResult added = scene.Sync();
        EXPECT_FALSE(added.Rebuilt) << "a Light added to a unit built every row";
        EXPECT_EQ(added.RowsChanged, 1u);
        EXPECT_FALSE(scene.Sync().AnyRowDiffers()) << "the same Light read twice";

        scene.World.RemoveComponentImmediate<GameEngine::Components::Light>(scene.Roots[7]);
        EXPECT_EQ(scene.Sync().RowsChanged, 1u) << "the Light removed again";
    }
}

// A written order moves its row among its siblings.
TEST(HierarchyRowComponentsTests, AWrittenOrderMovesItsRow)
{
    UnitsScene scene;
    scene.World.GetComponentForWrite<HierarchyOrder>(scene.Roots[20])->order = 500;

    EXPECT_EQ(scene.Sync().RowsChanged, 1u);
    EXPECT_EQ(scene.Rows.GetChildId(HierarchyDataProvider::kRootId, kRoots - 1),
              GameEngine::Editor::EncodeHierarchyTreeId(scene.Roots[20]));
}
