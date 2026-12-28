// The ids that a save gives to entities are unique in the file, for any number of equal names, so the file opens again
// with every entity and every parent. An id has any length, and an entity keeps the whole of it.

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/SceneEntityTag.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "PrefabFolderResolver.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/WorldSnapshot.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The ids of the [entity] sections of a scene text, in file order.
std::vector<std::string> EntityIdsOf(std::string_view text)
{
    constexpr std::string_view kHeader = "[entity id=\"";
    std::vector<std::string> ids;
    for (std::size_t at = text.find(kHeader); at != std::string_view::npos; at = text.find(kHeader, at))
    {
        at += kHeader.size();
        ids.emplace_back(text.substr(at, text.find('"', at) - at));
    }
    return ids;
}

ECS::EntityHandle CreateNamedAt(ECS::World& world, std::string_view name, double x, ECS::EntityHandle parent = {})
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeName(name));
    world.AddComponentImmediate(entity, Components::Transform::FromTRS(Mathematics::WorldPosition{x, 0.0, 0.0},
                                                                       Mathematics::Quaternion{},
                                                                       Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
    if (parent.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parent});
    return entity;
}

// The id of each entity that has one.
std::map<ECS::EntityIndex, std::string> IdsIn(ECS::World& world)
{
    std::map<ECS::EntityIndex, std::string> ids;
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&ids](ECS::EntityHandle entity, const Components::SceneEntityTag& tag) { ids[entity.Index] = tag.View(); });
    return ids;
}

using IdsByNameMap = std::multimap<std::string, std::string>;

// The id of each named entity in the scene file `path`.
IdsByNameMap IdsByName(const std::filesystem::path& path)
{
    ECS::World opened;
    const auto read = Scene::ReadSceneInto(opened, path, Scene::SceneReadOptions{}, Scene::SceneInstantiateOptions{});
    EXPECT_TRUE(read) << read.Error->message;
    IdsByNameMap ids;
    opened.Query<ECS::Read<Components::Name>, ECS::Read<Components::SceneEntityTag>>().Each(
        [&ids](ECS::EntityHandle, const Components::Name& name, const Components::SceneEntityTag& tag)
        { ids.emplace(name.View(), tag.View()); });
    return ids;
}

ECS::EntityHandle FindNamed(ECS::World& world, std::string_view wanted)
{
    ECS::EntityHandle found{};
    world.Query<ECS::Read<Components::Name>>().Each(
        [&](ECS::EntityHandle entity, const Components::Name& name)
        {
            if (name.View() == wanted)
                found = entity;
        });
    return found;
}

class SceneEntityIds : public testing::Test
{
protected:
    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("SceneEntityIds")};
    TestUtils::PrefabFolderResolver m_Assets{m_Directory.Path()};

    std::filesystem::path Write(const char* file, std::string_view text)
    {
        const std::filesystem::path path = m_Directory.Path() / file;
        std::ofstream(path, std::ios::binary) << text;
        return path;
    }

    std::string Save(ECS::World& world, const char* file, Scene::SceneWriteOptions options = {})
    {
        options.assetResolver = &m_Assets;
        const std::filesystem::path path = m_Directory.Path() / file;
        const Scene::SceneIOResult written = Scene::WriteSceneFile(world, path, options);
        EXPECT_TRUE(written) << written.Error->message;
        return ReadText(path);
    }

    void Open(ECS::World& world, const char* file, bool clearWorldFirst = true)
    {
        Scene::SceneInstantiateOptions options;
        options.ClearWorldFirst = clearWorldFirst;
        const auto read =
            Scene::ReadSceneInto(world, m_Directory.Path() / file, {.AssetResolver = &m_Assets}, options);
        ASSERT_TRUE(read) << "line " << read.Error->line << ": " << read.Error->message;
    }

    // Saves the running world as a game does, or as the autosave of `backupOf`, and gives the ids that the file has.
    IdsByNameMap GameSave(ECS::World& world, const std::string& backupOf = {})
    {
        Scene::SceneWriteOptions options;
        options.writeSimulationTick = backupOf.empty();
        options.backupOf = backupOf;
        Save(world, "game.scene", options);
        return IdsByName(m_Directory.Path() / "game.scene");
    }
};

} // namespace

// Each object with one name of 63 characters, the most that a Name holds, gets the whole name and a number. Each object
// has a child, which stays with it.
TEST_F(SceneEntityIds, ManyObjectsWithOneLongNameSaveAndOpenAgainWithTheirChildren)
{
    constexpr std::size_t kObjects = 110;
    const std::string name(63, 'n');
    ECS::World world;
    for (std::size_t index = 0; index < kObjects; ++index)
    {
        const double x = static_cast<double>(index);
        CreateNamedAt(world, "hinge", x, CreateNamedAt(world, name, x));
    }

    const std::string saved = Save(world, "doors.scene");
    const std::vector<std::string> ids = EntityIdsOf(saved);
    const std::set<std::string> uniqueIds(ids.begin(), ids.end());
    EXPECT_EQ(uniqueIds.size(), kObjects * 2);
    EXPECT_TRUE(uniqueIds.contains(name));
    EXPECT_TRUE(uniqueIds.contains(name + "_" + std::to_string(kObjects)));

    ECS::World reopened;
    ASSERT_NO_FATAL_FAILURE(Open(reopened, "doors.scene"));
    std::size_t hingeCount = 0;
    reopened.Query<ECS::Read<Components::Transform>, ECS::Read<Components::Parent>>().Each(
        [&](ECS::EntityHandle, const Components::Transform& hinge, const Components::Parent& parent)
        {
            ++hingeCount;
            const auto* door = reopened.GetComponent<Components::Transform>(parent.Entity);
            ASSERT_NE(door, nullptr);
            EXPECT_EQ(hinge.GetPosition(), door->GetPosition());
        });
    EXPECT_EQ(hingeCount, kObjects);
    EXPECT_EQ(EntityIdsOf(Save(reopened, "doors_again.scene")), ids) << "the second save keeps every id";
}

// Two ids of 81 bytes that are equal up to the last one, each with a child.
TEST_F(SceneEntityIds, LongIdsWrittenByHandStayWhole)
{
    const std::string start(80, 'n');
    const std::string text = "[scene name=\"Hand\" version=1]\n"
                             "[entity id=\"" + start + "1\"]\n"
                             "Name.value = \"First\"\n"
                             "[entity id=\"" + start + "2\"]\n"
                             "Name.value = \"Second\"\n"
                             "[entity id=\"of_first\" parent=\"" + start + "1\"]\n"
                             "[entity id=\"of_second\" parent=\"" + start + "2\"]\n";
    Write("hand.scene", text);
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "hand.scene"));
    const std::vector<std::string> ids = EntityIdsOf(Save(world, "hand_saved.scene"));
    EXPECT_EQ(std::set<std::string>(ids.begin(), ids.end()),
              (std::set<std::string>{start + "1", start + "2", "of_first", "of_second"}));

    ECS::World reopened;
    ASSERT_NO_FATAL_FAILURE(Open(reopened, "hand_saved.scene"));
    std::set<std::string> links;
    reopened.Query<ECS::Read<Components::SceneEntityTag>, ECS::Read<Components::Parent>>().Each(
        [&](ECS::EntityHandle, const Components::SceneEntityTag& tag, const Components::Parent& parent)
        {
            links.insert(std::string(tag.View()) + " under " +
                         std::string(reopened.GetComponent<Components::Name>(parent.Entity)->View()));
        });
    EXPECT_EQ(links, (std::set<std::string>{"of_first under First", "of_second under Second"}));
}

// The ids of a prefab file come from two places: an entity without an id, and one whose id is the address of an entity
// in an instance that it left. An instance in a scene has each entity with its whole path.
TEST_F(SceneEntityIds, LongIdsInAPrefabFileStayWholeInItsInstance)
{
    ECS::World world;
    const std::string name(60, 'n');
    const ECS::EntityHandle root = CreateNamedAt(world, "Root", 0.0);
    world.AddComponentImmediate(root, Components::MakeSceneEntityTag("root"));
    CreateNamedAt(world, name, 0.0, root);
    const ECS::EntityHandle left = CreateNamedAt(world, name, 1.0, root);
    world.AddComponentImmediate(left, Components::MakeSceneEntityTag("gate.lock"));
    Scene::SceneWriteOptions options;
    options.writePrefabHeader = true;
    Save(world, "tree.prefab", options);

    Write("place.scene", "[scene name=\"Place\" version=1]\n"
                         "[resource id=\"tree\" path=\"tree.prefab\"]\n"
                         "[prefab id=\"oak\" source=\"tree\"]\n");
    ECS::World placed;
    ASSERT_NO_FATAL_FAILURE(Open(placed, "place.scene"));
    std::set<std::string> ids;
    for (const auto& [entity, id] : IdsIn(placed))
        ids.insert(id);
    EXPECT_EQ(ids, (std::set<std::string>{"oak", "oak." + name, "oak." + name + "_2"}));
}

// Play and Stop and an undo keep the bytes of a world. They have the whole path of an object of a subscene. The game
// destroys one of two walls and saves, and Stop brings the wall back with its path.
TEST_F(SceneEntityIds, ALongPathStaysWholeThroughPlayAndStop)
{
    const std::string wall(60, 'w');
    Write("village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"" + wall + "_1\"]\nName.value = \"One\"\n"
                           "[entity id=\"" + wall + "_2\"]\nName.value = \"Two\"\n");
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n"
                        "[entity id=\"guard\"]\nNavigationAgent.Surface = \"village." + wall + "_2\"\n"
                        "[subscene id=\"village\" source=\"v\"]\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    const std::string saved = Save(world, "saved.scene");
    EXPECT_NE(saved.find("NavigationAgent.Surface = \"village." + wall + "_2\"\n"), std::string::npos) << saved;
    const std::map<ECS::EntityIndex, std::string> ids = IdsIn(world);
    EXPECT_EQ(ids.size(), 4u);

    const Scene::WorldSnapshot snapshot = Scene::CaptureWorldSnapshot(world);
    ECS::EntityHandle two;
    world.Query<ECS::Read<Components::Name>>().Each([&two](ECS::EntityHandle entity, const Components::Name& name)
                                                    { two = name.View() == "Two" ? entity : two; });
    world.DestroyEntityImmediate(two);
    Scene::SceneWriteOptions gameSave;
    gameSave.writeSimulationTick = true;
    EXPECT_EQ(EntityIdsOf(Save(world, "game.scene", gameSave)), std::vector<std::string>{"guard"});
    Scene::RestoreWorldSnapshot(world, snapshot);
    EXPECT_EQ(IdsIn(world), ids);
    EXPECT_EQ(Save(world, "saved.scene"), saved);
}

// Two doors and a tree have one id of 63 characters, and a rope hangs on the tree's branch. Each refusal names two of
// them and an id for the second one. The tree is a prefab instance and keeps its id, because the parent of the rope
// starts with it. After the two repairs that the messages name, the file opens with every object.
TEST_F(SceneEntityIds, TheErrorOfARepeatedIdNamesBothObjectsAndTheRepairThatOpensTheFile)
{
    const std::string id(63, 'n');
    std::vector<std::string> lines = {"[scene name=\"Broken\" version=1]",
                                      "[resource id=\"tree\" path=\"broken_tree.prefab\"]",
                                      "[entity id=\"" + id + "\"]",
                                      "Name.value = \"Front door\"",
                                      "[entity id=\"" + id + "\"]",
                                      "Name.value = \"Back door\"",
                                      "[prefab id=\"" + id + "\" source=\"tree\"]",
                                      "Name.value = \"Oak\"",
                                      "[entity id=\"rope\" parent=\"" + id + ".branch\"]"};
    Write("broken_tree.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"branch\" parent=\"root\"]\n"
                                "Name.value = \"Branch\"\n");
    const std::string repairs[] = {
        "\"Oak\" on line 7 and \"Front door\" on line 3. 1 more has it too. "
        "Change the id on line 3 to \"" + id + "_2\"",
        "\"Oak\" on line 7 and \"Back door\" on line 5. Change the id on line 5 to \"" + id + "_3\""};
    ECS::World world;
    for (std::size_t repair = 0; repair < std::size(repairs); ++repair)
    {
        const std::filesystem::path path = Write("broken.scene", Join(lines, "\n"));
        const auto refused = Scene::ReadSceneInto(world, path, Scene::SceneReadOptions{});
        ASSERT_FALSE(refused);
        EXPECT_NE(refused.Error->message.find(repairs[repair]), std::string::npos) << refused.Error->message;
        const std::size_t line = 2 + repair * 2;
        EXPECT_EQ(refused.Error->line, static_cast<int>(line) + 1);
        lines[line].replace(lines[line].find(id), id.size(), id + "_" + std::to_string(repair + 2));
    }
    Write("broken.scene", Join(lines, "\n"));
    ASSERT_NO_FATAL_FAILURE(Open(world, "broken.scene"));
    EXPECT_EQ(world.GetEntityCount(), 5u);
    std::set<std::string> parents;
    world.Query<ECS::Read<Components::Parent>>().Each(
        [&](ECS::EntityHandle, const Components::Parent& parent)
        { parents.insert(std::string(world.GetComponent<Components::Name>(parent.Entity)->View())); });
    EXPECT_EQ(parents, (std::set<std::string>{"Oak", "Branch"})) << "the branch and the rope";
}

// A bell hangs on the gate's door, a part with a long path, and names it in a field. The scene loads alone, beside
// another scene, and as a subscene.
TEST_F(SceneEntityIds, AnObjectOnAPartWithALongIdentityLoadsBesideAnotherScene)
{
    const std::string gate = "the_big_wooden_gate_of_the_northern_wall";
    const std::string door = gate + ".left_door_with_the_iron_handle";
    Write("gate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Gate\"\n"
                         "[entity id=\"left_door_with_the_iron_handle\" parent=\"root\"]\nName.value = \"Door\"\n");
    Write("empty.scene", "[scene name=\"Empty\" version=1]\n");
    Write("around.scene", "[scene name=\"Around\" version=1]\n[resource id=\"s\" path=\"gate.scene\"]\n"
                          "[subscene id=\"yard\" source=\"s\"]\n");
    Write("gate.scene", "[scene name=\"Gate\" version=1]\n[resource id=\"g\" path=\"gate.prefab\"]\n"
                        "[prefab id=\"" + gate + "\" source=\"g\"]\n"
                        "[entity id=\"bell\" parent=\"" + door + "\"]\nName.value = \"Bell\"\n"
                        "NavigationAgent.Surface = \"" + door + "\"\n");
    for (const char* file : {"gate.scene", "beside", "around.scene"})
    {
        SCOPED_TRACE(file);
        ECS::World world;
        const bool beside = std::string_view(file) == "beside";
        Open(world, beside ? "empty.scene" : file);
        if (beside)
            Open(world, "gate.scene", false);
        int bells = 0;
        world.Query<ECS::Read<Components::NavigationAgent>, ECS::Read<Components::Parent>>().Each(
            [&](ECS::EntityHandle, const Components::NavigationAgent& agent, const Components::Parent& parent)
            {
                ++bells;
                EXPECT_EQ(agent.Surface, parent.Entity);
                EXPECT_EQ(world.GetComponent<Components::Name>(parent.Entity)->View(), "Door");
            });
        EXPECT_EQ(bells, 1);
    }
}

// In a scene, and in a prefab that a scene places.
TEST_F(SceneEntityIds, AParentThatIsTheHashOfAPathIsAnErrorWithItsLineAndTheFix)
{
    const std::string rope = "[entity id=\"rope\" parent=\"3f9a1c77e02b5d41~lid\"]\n";
    Write("crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\n");
    Write("coil.prefab", "[prefab version=1]\n[entity id=\"root\"]\n" + rope);
    const std::string yard = "[scene name=\"Yard\" version=1]\n[resource id=\"c\" path=\"crate.prefab\"]\n";
    Write("yard.scene", yard + "[prefab id=\"crate\" source=\"c\"]\n" + rope);
    Write("quay.scene", yard + "[resource id=\"o\" path=\"coil.prefab\"]\n[prefab id=\"coil\" source=\"o\"]\n");
    const std::string fix = "Missing parent '3f9a1c77e02b5d41~lid' for entity 'rope'. Write the id of an object of "
                            "this file, or the id of a prefab instance or a subscene, '.' and the address of its part. "
                            "For a project of an older engine, run convert_project.py on the project.";
    ECS::World world;
    const auto refused = Scene::ReadSceneInto(world, m_Directory.Path() / "yard.scene", {}, {});
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.Error->message.find(fix), std::string::npos) << refused.Error->message;
    EXPECT_EQ(refused.Error->file.filename(), "yard.scene");
    EXPECT_EQ(refused.Error->line, 4);

    // A prefab with that line costs its instance the parts, not the scene.
    const auto opened = Scene::ReadSceneInto(world, m_Directory.Path() / "quay.scene", {}, {});
    ASSERT_TRUE(opened) << opened.Error->message;
    ASSERT_EQ(opened.Degradation.skips.size(), 1u);
    EXPECT_NE(opened.Degradation.skips[0].message.find("coil.prefab:3: " + fix), std::string::npos)
        << opened.Degradation.skips[0].message;
}

// The paths have 141 bytes. A line that names a part is the same in each save, and in the backup of an unsaved scene.
TEST_F(SceneEntityIds, ASecondSaveAndABackupHoldTheSameLongPaths)
{
    const std::string id(70, 'n');
    const std::string lid = id + "." + id;
    Write("crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n[entity id=\"" + id +
                              "\" parent=\"root\"]\nName.value = \"Lid\"\n");
    Write("yard.scene", "[scene name=\"Yard\" version=1]\n[resource id=\"c\" type=\"prefab\" path=\"crate.prefab\"]\n"
                        "[prefab id=\"" + id + "\" source=\"c\"]\n" + id + "/Name.value = \"Cover\"\n"
                        "[entity id=\"rope\" parent=\"" + lid + "\"]\nName.value = \"Rope\"\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "yard.scene"));
    Scene::SceneWriteOptions backup;
    backup.backupOf = "yard.scene";
    Save(world, "backup.scene", backup);
    const std::string text = Save(world, "saved.scene");
    EXPECT_NE(text.find("[entity id=\"rope\" parent=\"" + lid + "\"]"), std::string::npos) << text;
    for (const char* file : {"saved.scene", "backup.scene"})
    {
        SCOPED_TRACE(file);
        ECS::World reopened;
        ASSERT_NO_FATAL_FAILURE(Open(reopened, file));
        const auto* parent = reopened.GetComponent<Components::Parent>(FindNamed(reopened, "Rope"));
        ASSERT_NE(parent, nullptr);
        EXPECT_EQ(parent->Entity, FindNamed(reopened, "Cover"));
        EXPECT_EQ(Save(reopened, "saved.scene"), text);
    }
}

// The world goes on after a game save and an autosave: the gate of the added scene keeps its id, and the enemy that the
// game spawned still has none. Each file has an id for both. A save of the document gives the ids of the file to the
// world.
TEST_F(SceneEntityIds, OnlyASaveOfTheDocumentChangesTheIdsOfTheWorld)
{
    Write("gate.scene", "[scene name=\"Gate\" version=1]\n[entity id=\"gate\"]\nName.value = \"Gate\"\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "gate.scene"));
    ASSERT_NO_FATAL_FAILURE(Open(world, "gate.scene", false));
    const ECS::EntityHandle enemy = CreateNamedAt(world, "Enemy", 1.0);
    const std::map<ECS::EntityIndex, std::string> before = IdsIn(world);
    ASSERT_EQ(before.size(), 2u);

    Scene::SceneWriteOptions gameSave;
    gameSave.writeSimulationTick = true;
    Scene::SceneWriteOptions autosave;
    autosave.backupOf = "gate.scene";
    for (const Scene::SceneWriteOptions& options : {gameSave, autosave, Scene::SceneWriteOptions{}})
    {
        Save(world, "copy.scene", options);
        ECS::World opened;
        ASSERT_NO_FATAL_FAILURE(Open(opened, "copy.scene"));
        std::set<std::string> saved;
        for (const auto& [entity, id] : IdsIn(opened))
            saved.insert(id);
        EXPECT_EQ(saved, (std::set<std::string>{"enemy", "gate", "gate_2"}));
        if (options.writeSimulationTick || !options.backupOf.empty())
            EXPECT_EQ(IdsIn(world), before);
    }
    const std::map<ECS::EntityIndex, std::string> after = IdsIn(world);
    EXPECT_EQ(after.size(), 3u);
    for (const auto& [entity, id] : after)
        EXPECT_EQ(id, entity == enemy.Index ? "enemy" : before.at(entity) == "gate" ? "gate" : "gate_2");
}

// A copy of the gate has the id of the gate in the world. The first of the two in the storage of the world would keep
// it: that is the copy after the gate gets a component, and after the crate is gone.
TEST_F(SceneEntityIds, ACopyDoesNotTakeTheIdOfItsOriginalInALaterGameSave)
{
    Write("yard.scene", "[scene name=\"Yard\" version=1]\n[entity id=\"crate\"]\nName.value = \"Crate\"\n"
                        "[entity id=\"gate\"]\nName.value = \"Gate\"\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "yard.scene"));
    const ECS::EntityHandle copy = world.CloneEntityBytes(FindNamed(world, "Gate"));
    world.AddComponentImmediate(copy, Components::MakeName("Copy"));
    EXPECT_EQ(GameSave(world), (IdsByNameMap{{"Copy", "copy"}, {"Crate", "crate"}, {"Gate", "gate"}}));
    world.AddComponentImmediate(FindNamed(world, "Gate"), Components::NavigationAgent{});
    EXPECT_EQ(GameSave(world), (IdsByNameMap{{"Copy", "copy"}, {"Crate", "crate"}, {"Gate", "gate"}}));

    world.DestroyEntityImmediate(FindNamed(world, "Crate"));
    const std::map<ECS::EntityIndex, std::string> before = IdsIn(world);
    EXPECT_EQ(GameSave(world), (IdsByNameMap{{"Copy", "copy"}, {"Gate", "gate"}}));
    EXPECT_EQ(IdsIn(world), before);

    // A later copy has the id in the world too. The gate leaves its row and comes back, so the copy stands before it.
    const ECS::EntityHandle gate = FindNamed(world, "Gate");
    const ECS::EntityHandle later = world.CloneEntityBytes(gate);
    world.AddComponentImmediate(later, Components::MakeName("Later"));
    world.RemoveComponentImmediate<Components::NavigationAgent>(gate);
    world.AddComponentImmediate(gate, Components::NavigationAgent{});
    EXPECT_EQ(GameSave(world), (IdsByNameMap{{"Copy", "copy"}, {"Gate", "gate"}, {"Later", "later"}}));
}

// The first save names the gate of the added scene gate_2, because the other gate has the id. That stays so when the
// other gate is gone. The same holds for the autosaves of the editor.
TEST_F(SceneEntityIds, AnObjectKeepsTheIdOfItsFirstGameSave)
{
    Write("gate.scene", "[scene name=\"Gate\" version=1]\n[entity id=\"gate\"]\nName.value = \"Gate\"\n");
    for (const char* backupOf : {"", "gate.scene"})
    {
        SCOPED_TRACE(backupOf);
        ECS::World world;
        ASSERT_NO_FATAL_FAILURE(Open(world, "gate.scene"));
        const ECS::EntityHandle first = FindNamed(world, "Gate");
        ASSERT_NO_FATAL_FAILURE(Open(world, "gate.scene", false));
        EXPECT_EQ(GameSave(world, backupOf), (IdsByNameMap{{"Gate", "gate"}, {"Gate", "gate_2"}}));
        world.DestroyEntityImmediate(first);
        EXPECT_EQ(GameSave(world, backupOf), (IdsByNameMap{{"Gate", "gate_2"}}));
    }
}

// The barrel has the place of the enemy in the world, once after the enemy is gone and once after a new load.
TEST_F(SceneEntityIds, AnObjectInAFreedPlaceDoesNotGetTheIdOfTheOneBeforeIt)
{
    Write("empty.scene", "[scene name=\"Empty\" version=1]\n");
    ECS::World world;
    for (const bool load : {false, true})
    {
        SCOPED_TRACE(load);
        ASSERT_NO_FATAL_FAILURE(Open(world, "empty.scene"));
        const ECS::EntityHandle enemy = CreateNamedAt(world, "Enemy", 1.0);
        EXPECT_EQ(GameSave(world), (IdsByNameMap{{"Enemy", "enemy"}}));
        if (load)
            ASSERT_NO_FATAL_FAILURE(Open(world, "empty.scene"));
        else
            world.DestroyEntityImmediate(enemy);
        const ECS::EntityHandle barrel = CreateNamedAt(world, "Barrel", 1.0);
        ASSERT_EQ(barrel.Index, enemy.Index);
        ASSERT_EQ(barrel == enemy, load) << "a load starts the handles again";
        EXPECT_EQ(GameSave(world), (IdsByNameMap{{"Barrel", "barrel"}}));
    }
}

// An autosave names a new object enemy while no other has that id. Then the enemy of the scene comes back, as an undo
// of its delete brings it back, and keeps its id in the save of the document.
TEST_F(SceneEntityIds, AnIdInTheWorldGoesBeforeAnIdThatOnlyAnAutosaveGave)
{
    ECS::World world;
    CreateNamedAt(world, "Enemy", 1.0);
    EXPECT_EQ(GameSave(world, "yard.scene"), (IdsByNameMap{{"Enemy", "enemy"}}));
    const ECS::EntityHandle back = CreateNamedAt(world, "Guard", 2.0);
    world.AddComponentImmediate(back, Components::MakeSceneEntityTag("enemy"));
    Save(world, "yard.scene");
    EXPECT_EQ(IdsByName(m_Directory.Path() / "yard.scene"), (IdsByNameMap{{"Enemy", "enemy_2"}, {"Guard", "enemy"}}));

    // The document changed the id that the autosave gave. The id of the document stays when the guard is gone.
    world.DestroyEntityImmediate(back);
    EXPECT_EQ(GameSave(world, "yard.scene"), (IdsByNameMap{{"Enemy", "enemy_2"}}));
}
