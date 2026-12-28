// The rows of the Hierarchy keep their order through a delete and its undo, a save and a load, whoever made the
// objects. A maker of one object calls nothing for its row: the editor gives the places once per frame.
// HierarchyPanelSelectionTests walks the Create menu.

#include <gtest/gtest.h>

#include "Editor/Entities/EntityDuplicate.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "SceneView/SceneViewport/SceneViewportEdits.h"
#include "Sky/SkyEnvironment/SkyEnvironmentCreation.h"
#include "Terrain/TerrainEntityProvisioning.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/DuplicateEntitiesCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneLostPrefab.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine;
using Rows = std::vector<ECS::EntityHandle>;

struct SceneEntityMaker
{
    const char* Name;
    ECS::EntityHandle (*Make)(ECS::World&);
};

constexpr std::array kMakers{
    SceneEntityMaker{"an object", [](ECS::World& world)
                     { return Editor::MakeSceneEntity(world, "Crate", Components::Transform{}); }},
    SceneEntityMaker{"a loaded file, a prefab or a script", [](ECS::World& world)
                     {
                         const ECS::EntityHandle entity = world.CreateEntity();
                         world.AddComponentImmediate(entity, Components::Transform{});
                         return entity;
                     }},
    SceneEntityMaker{"an object with no component", [](ECS::World& world) { return world.CreateEntity(); }},
    SceneEntityMaker{"a measure", [](ECS::World& world)
                     {
                         SceneViewportEdits edits(world, SceneViewportBinding{nullptr, nullptr, nullptr, {}});
                         return edits.CreateMeasure({}, Mathematics::WorldPosition{2.0, 0.0, 0.0}, false, 0xFFFFC838u);
                     }},
    SceneEntityMaker{"a sky environment", [](ECS::World& world)
                     { return Editor::CreateSkyEnvironmentEntity(world, nullptr, nullptr); }},
    SceneEntityMaker{"a noise volume", [](ECS::World& world)
                     { return Editor::CreateGeneratedNoiseVolume(world, nullptr, nullptr); }},
};

class SceneEntityMakersTests : public EditorTesting::SharedEditorEngineTest
{
  protected:
    static Rows RowsOf(ECS::World& world, ECS::EntityHandle parent = {})
    {
        return Editor::ChildrenInHierarchyOrder(world, parent);
    }

    // Deletes `row` and makes another object, then takes both steps back.
    static void DeleteAndMakeAndUndoBoth(ECS::World& world, ECS::EntityHandle row)
    {
        Editor::UndoRedoService undo;
        undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
            "Delete Entity", &world, nullptr, Editor::DeleteEntitiesCommand::CollectSubtree(world, row)));
        ASSERT_FALSE(world.IsValid(row));
        const ECS::EntityHandle later = Editor::MakeSceneEntity(world, "Later", Components::Transform{});
        undo.CommitAlreadyApplied(std::make_unique<Editor::DuplicateEntitiesCommand>(
            "Create Entity", Editor::NewEntitiesKind::Created, &world, nullptr, Rows{later}, nullptr, nullptr));
        undo.Undo();
        undo.Undo();
        ASSERT_TRUE(world.IsValid(row));
        ASSERT_FALSE(world.IsValid(later));
    }

    static std::vector<std::string> NamesOf(ECS::World& world, const Rows& rows)
    {
        std::vector<std::string> names;
        for (const ECS::EntityHandle row : rows)
            names.emplace_back(world.GetComponent<Components::Name>(row)->View());
        return names;
    }

    // Names the rows of `world` from the top, and expects this order in the scene that a save writes.
    static void ExpectALoadGivesTheSameRows(ECS::World& world)
    {
        std::vector<std::string> names;
        for (const ECS::EntityHandle row : RowsOf(world))
        {
            names.push_back("Row " + std::to_string(names.size()));
            world.AddComponentImmediate(row, Components::MakeName(names.back()));
        }
        const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_scene_entity_makers")};
        const auto file = folder.Path() / "Rows.scene";
        ASSERT_TRUE(Scene::WriteSceneFile(world, file, Scene::SceneWriteOptions{}));
        ECS::World loaded;
        ASSERT_TRUE(Scene::ReadSceneInto(loaded, file, Scene::SceneReadOptions{}));
        EXPECT_EQ(NamesOf(loaded, RowsOf(loaded)), names);
    }
};

// Every object of the walk is made in one frame, so no place was given between two makers.
TEST_F(SceneEntityMakersTests, TheRowsOfEachMakerKeepTheirOrder)
{
    for (const SceneEntityMaker& maker : kMakers)
    {
        SCOPED_TRACE(maker.Name);
        ECS::World world;
        const ECS::EntityHandle before = Editor::MakeSceneEntity(world, "Before", Components::Transform{});
        const ECS::EntityHandle made = maker.Make(world);
        ASSERT_TRUE(world.IsValid(made));
        const ECS::EntityHandle after = Editor::MakeSceneEntity(world, "After", Components::Transform{});
        const ECS::EntityHandle last = maker.Make(world);
        const Rows rows{before, made, after, last};
        ASSERT_EQ(RowsOf(world), rows);

        for (const ECS::EntityHandle row : rows)
        {
            ASSERT_NO_FATAL_FAILURE(DeleteAndMakeAndUndoBoth(world, row));
            EXPECT_EQ(RowsOf(world), rows);
        }
        Editor::GivePlacesToNewRows(world);
        EXPECT_EQ(RowsOf(world), rows);
        ExpectALoadGivesTheSameRows(world);
    }
}

// None of the three has a place when the first one is deleted. Its step must not bring it back as the last row.
TEST_F(SceneEntityMakersTests, AnObjectWithNoPlaceComesBackToItsRow)
{
    ECS::World world;
    const Rows rows{world.CreateEntity(), world.CreateEntity(), world.CreateEntity()};
    for (const ECS::EntityHandle row : rows)
        world.AddComponentImmediate(row, Components::Transform{});
    ASSERT_NO_FATAL_FAILURE(DeleteAndMakeAndUndoBoth(world, rows.front()));
    EXPECT_EQ(RowsOf(world), rows);
}

// A copy stands behind its original, at the root and under a parent.
TEST_F(SceneEntityMakersTests, ACopyKeepsItsRowBesideItsOriginal)
{
    ECS::World world;
    const ECS::EntityHandle shelf = Editor::MakeSceneEntity(world, "Shelf", Components::Transform{});
    const ECS::EntityHandle lamp = Editor::MakeSceneEntity(world, "Lamp", Components::Transform{});
    const ECS::EntityHandle book = Editor::MakeSceneEntity(world, "Book", Components::Transform{}, shelf);
    const ECS::EntityHandle vase = Editor::MakeSceneEntity(world, "Vase", Components::Transform{}, shelf);
    const Rows shelfCopies = Editor::DuplicateEntitySubtreeRoots(world, {shelf}).NewRoots;
    const Rows bookCopies = Editor::DuplicateEntitySubtreeRoots(world, {book}).NewRoots;
    ASSERT_EQ(shelfCopies.size(), 1u);
    ASSERT_EQ(bookCopies.size(), 1u);
    const Rows roots{shelf, shelfCopies.front(), lamp};
    const Rows onTheShelf{book, bookCopies.front(), vase};
    ASSERT_EQ(RowsOf(world), roots);
    ASSERT_EQ(RowsOf(world, shelf), onTheShelf);

    for (const ECS::EntityHandle row : {shelf, shelfCopies.front(), lamp, book, bookCopies.front(), vase})
    {
        ASSERT_NO_FATAL_FAILURE(DeleteAndMakeAndUndoBoth(world, row));
        EXPECT_EQ(RowsOf(world), roots);
        EXPECT_EQ(RowsOf(world, shelf), onTheShelf);
    }
    ExpectALoadGivesTheSameRows(world);
}

// The scene puts the lamp and the flag on a wall of the village, which is an object of another file.
TEST_F(SceneEntityMakersTests, ACopyUnderAnObjectOfASubsceneKeepsItsRow)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_scene_entity_makers")};
    const auto file = folder.Path() / "Main.scene";
    std::ofstream(folder.Path() / "Village.scene", std::ios::binary)
        << "[scene name=\"Village\" version=1]\n[entity id=\"wall\"]\nName.value = \"Wall\"\n";
    std::ofstream(file, std::ios::binary) << "[scene name=\"Main\" version=1]\n"
                                             "[resource id=\"v\" path=\"Village.scene\"]\n"
                                             "[entity id=\"lamp\" parent=\"village.wall\"]\nName.value = \"Lamp\"\n"
                                             "[entity id=\"flag\" parent=\"village.wall\"]\nName.value = \"Flag\"\n"
                                             "[subscene id=\"village\" source=\"v\"]\n";
    const auto open = [&file](ECS::World& world) -> ECS::EntityHandle
    {
        EXPECT_TRUE(Scene::ReadSceneInto(world, file, Scene::SceneReadOptions{}));
        const Rows roots = RowsOf(world);
        const Rows inTheVillage = roots.size() == 1 ? RowsOf(world, roots.front()) : Rows{};
        return inTheVillage.size() == 1 ? inTheVillage.front() : ECS::EntityHandle{};
    };
    ECS::World world;
    const ECS::EntityHandle wall = open(world);
    ASSERT_TRUE(wall.IsValid());
    const Rows authored = RowsOf(world, wall);
    ASSERT_EQ(NamesOf(world, authored), (std::vector<std::string>{"Lamp", "Flag"}));

    const Rows copies = Editor::DuplicateEntitySubtreeRoots(world, {authored.front()}).NewRoots;
    ASSERT_EQ(copies.size(), 1u);
    const Rows rows{authored.front(), copies.front(), authored.back()};
    ASSERT_EQ(RowsOf(world, wall), rows);
    for (const ECS::EntityHandle row : rows)
    {
        ASSERT_NO_FATAL_FAILURE(DeleteAndMakeAndUndoBoth(world, row));
        EXPECT_EQ(RowsOf(world, wall), rows);
    }

    ASSERT_TRUE(Scene::WriteSceneFile(world, file, Scene::SceneWriteOptions{}));
    ECS::World loaded;
    const ECS::EntityHandle loadedWall = open(loaded);
    ASSERT_TRUE(loadedWall.IsValid());
    EXPECT_EQ(NamesOf(loaded, RowsOf(loaded, loadedWall)), NamesOf(world, rows));
}

// The world gives the last free slot first, so the handles of a group run against its order.
TEST_F(SceneEntityMakersTests, ObjectsThatComeTogetherKeepTheirOrderInFreeSlots)
{
    ECS::World world;
    Rows deleted(4);
    for (ECS::EntityHandle& entity : deleted)
        entity = world.CreateEntity();
    for (const ECS::EntityHandle entity : deleted)
        world.DestroyEntityImmediate(entity);

    const ECS::EntityHandle left = world.CreateEntity();
    const ECS::EntityHandle right = world.CreateEntity();
    ASSERT_TRUE(right < left) << "the world does not give the last free slot first";
    Editor::GivePlacesToNewRows(world, std::array{left, right});
    const ECS::EntityHandle crate = Editor::MakeSceneEntity(world, "Crate", Components::Transform{});
    const ECS::EntityHandle barrel = Editor::MakeSceneEntity(world, "Barrel", Components::Transform{});
    ASSERT_TRUE(barrel < crate);
    Rows rows{left, right, crate, barrel};
    EXPECT_EQ(RowsOf(world), rows);

    // An object that has a place keeps it, also when a drop names it with new ones.
    const ECS::EntityHandle first = world.CreateEntity();
    const ECS::EntityHandle second = world.CreateEntity();
    Editor::GivePlacesToNewRows(world, std::array{second, left, first});
    rows.insert(rows.end(), {second, first});
    EXPECT_EQ(RowsOf(world), rows);
}

TEST_F(SceneEntityMakersTests, AnObjectUnderAnotherIsItsLastChild)
{
    ECS::World world;
    const ECS::EntityHandle shelf = Editor::MakeSceneEntity(world, "Shelf", Components::Transform{});
    const ECS::EntityHandle withNoPlace = world.CreateEntity();
    world.AddComponentImmediate(withNoPlace, Components::Parent{shelf});

    const ECS::EntityHandle book = Editor::MakeSceneEntity(world, "Book", Components::Transform{}, shelf);
    EXPECT_EQ(RowsOf(world, shelf), (Rows{withNoPlace, book}));
    EXPECT_EQ(RowsOf(world), (Rows{shelf}));
}

// A place under an instance that lost its prefab counts the parts that are not there, so only the user gives a new one.
TEST_F(SceneEntityMakersTests, AGeneratedPieceAndAnObjectOfALostInstanceGetNoPlace)
{
    ECS::World world;
    const ECS::EntityHandle piece = world.CreateEntity();
    world.AddComponentImmediate(piece, Components::RuntimeOnlyEntity{});
    const ECS::EntityHandle crate = world.CreateEntity();
    world.AddComponentImmediate(crate, Components::SceneLostPrefab{});
    const ECS::EntityHandle nail = world.CreateEntity();
    world.AddComponentImmediate(nail, Components::Parent{crate});

    const ECS::EntityHandle label = Editor::MakeSceneEntity(world, "Label", Components::Transform{}, crate);
    EXPECT_FALSE(world.HasComponent<Components::HierarchyOrder>(piece));
    EXPECT_FALSE(world.HasComponent<Components::HierarchyOrder>(nail));
    EXPECT_TRUE(world.HasComponent<Components::HierarchyOrder>(crate));
    EXPECT_TRUE(world.HasComponent<Components::HierarchyOrder>(label));
}
} // namespace
