// A save replaces the scene file only when the new file opens again with each object where it is now. In each other
// case it names the object and what to do, and the old file stays byte for byte.

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Scene/EntityCopy.h"
#include "Scene/KeptSceneLines.h"
#include "Scene/SavedSections.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

ECS::EntityHandle FindBySceneId(ECS::World& world, std::string_view id)
{
    ECS::EntityHandle found{};
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&found, id](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
        {
            if (tag.View() == id)
                found = entity;
        });
    return found;
}

ECS::EntityHandle AddNamed(ECS::World& world, std::string_view name, ECS::EntityHandle parent = {})
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeName(name));
    if (parent.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parent});
    return entity;
}

// "<id> under <id of the parent>" for each object.
std::multiset<std::string> PlacesIn(ECS::World& world)
{
    std::multiset<std::string> places;
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
        {
            const auto* parent = world.GetComponent<Components::Parent>(entity);
            const auto* above = parent ? world.GetComponent<Components::SceneEntityTag>(parent->Entity) : nullptr;
            places.insert(std::string(tag.View()) + " under " + std::string(above ? above->View() : "nothing"));
        });
    return places;
}

class SceneSaveCheck : public testing::Test
{
protected:
    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("SceneSaveCheck")};

    void Write(const char* file, std::string_view text)
    {
        std::ofstream(m_Directory.Path() / file, std::ios::binary) << text;
    }

    std::string Read(const char* file)
    {
        std::ifstream in(m_Directory.Path() / file, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    void Open(ECS::World& world, const char* file, bool clearWorldFirst = true)
    {
        Scene::SceneInstantiateOptions options;
        options.ClearWorldFirst = clearWorldFirst;
        const auto read = Scene::ReadSceneInto(world, m_Directory.Path() / file, {}, options);
        ASSERT_TRUE(read) << "line " << read.Error->line << ": " << read.Error->message << "\n" << Read(file);
    }

    // Saves `world` as an autosave and then as a game save, which nobody watches. Each file opens with the objects at
    // `places`, and each save logs one warning that says `move`.
    void ExpectOnlyTheMoveIsLost(ECS::World& world, const std::multiset<std::string>& places, std::string_view move)
    {
        Scene::SceneWriteOptions autosave;
        autosave.backupOf = "main.scene";
        Scene::SceneWriteOptions gameSave;
        gameSave.writeSimulationTick = true;
        for (const Scene::SceneWriteOptions& options : {autosave, gameSave})
        {
            std::vector<std::string> warnings;
            {
                const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
                const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "unwatched.scene", options);
                ASSERT_TRUE(written) << written.Error->message;
            }
            EXPECT_EQ(TestLog::CountLinesContaining(warnings, move), 1u);
            EXPECT_EQ(TestLog::CountLinesContaining(warnings, "leaves out a move"), 1u);
            ECS::World reopened;
            ASSERT_NO_FATAL_FAILURE(Open(reopened, "unwatched.scene"));
            EXPECT_EQ(PlacesIn(reopened), places);
        }
    }

    // Saves `world` as a game save or as the document, and expects the objects at `places` after a load of the file.
    void ExpectSavedPlaces(ECS::World& world, bool isGameSave, const std::multiset<std::string>& places)
    {
        SCOPED_TRACE(isGameSave ? "the save of a game" : "the save of the document");
        Scene::SceneWriteOptions options;
        options.writeSimulationTick = isGameSave;
        const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "saved.scene", options);
        ASSERT_TRUE(written) << written.Error->message;
        ECS::World reopened;
        ASSERT_NO_FATAL_FAILURE(Open(reopened, "saved.scene"));
        EXPECT_EQ(PlacesIn(reopened), places) << Read("saved.scene");
    }

    // A main scene that places village.scene, which holds `village`, as the subscene `id`.
    void WriteMainWithVillage(const std::string& id = "village",
                              const std::string& village = "[entity id=\"wall\"]\nName.value = \"Wall\"\n")
    {
        Write("village.scene", "[scene name=\"Village\" version=1]\n" + village);
        Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n"
                            "[subscene id=\"" + id + "\" source=\"v\"]\n");
    }

    void ExpectRefusal(ECS::World& world, std::initializer_list<std::string_view> expected)
    {
        const std::string before = Read("main.scene");
        const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {});
        EXPECT_EQ(Read("main.scene"), before);
        ASSERT_FALSE(written);
        for (const std::string_view text : expected)
            EXPECT_NE(written.Error->message.find(text), std::string::npos) << text << "\n" << written.Error->message;
    }
};

} // namespace

TEST_F(SceneSaveCheck, AFileThatCannotBeWrittenIsAnErrorWithTheReasonAndTheFix)
{
    ECS::World world;
    AddNamed(world, "Wall");
    const std::filesystem::path file = m_Directory.Path() / "main.scene";
    std::filesystem::create_directory(file);
    std::string reason;
    ASSERT_FALSE(FileSystem::ReplaceFileContents(file, "text", &reason));
    ASSERT_FALSE(reason.empty());

    const auto failed = Scene::WriteSceneFile(world, file);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.Error->message, "Failed to write file: " + reason +
                                         ". Make sure that its folder exists, that the file and the folder are "
                                         "writable, that no other program holds the file and that the disk has free "
                                         "space");
}

// The offset of a subscene moves its objects, and the subscene has no place of its own. An object under one of these
// objects has a place that the file can hold.
TEST_F(SceneSaveCheck, AnObjectDirectlyUnderASubsceneWithAnOffsetIsRefused)
{
    WriteMainWithVillage();
    Write("main.scene", Read("main.scene") + "offset = (10, 0, 0)\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    const ECS::EntityHandle lamp = AddNamed(world, "Lamp", FindBySceneId(world, "village"));
    ExpectRefusal(world, {"'Lamp' is directly under a subscene with an offset",
                          "Move 'Lamp' under an object of the subscene 'village', or out of it"});
    world.AddComponentImmediate(lamp, Components::Parent{FindBySceneId(world, "village.wall")});
    const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {});
    EXPECT_TRUE(written) << written.Error->message;
}

TEST_F(SceneSaveCheck, ASubsceneOfAnAddedSceneIsRefused)
{
    WriteMainWithVillage();
    Write("added.scene", Read("main.scene"));
    Write("main.scene", "[scene name=\"Main\" version=1]\n[entity id=\"sign\"]\nName.value = \"Sign\"\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    ASSERT_NO_FATAL_FAILURE(Open(world, "added.scene", false));
    ExpectRefusal(world, {".village' came with a scene that was added", "Delete '"});
}

// Each object of a subscene has the id of the subscene in front of its own. The user who has not edited the scene can
// save it with ids of any length, also with long ones that differ only at the end, and each object stays in its place.
TEST_F(SceneSaveCheck, ASceneWithLongIdsInASubsceneSavesAndOpensTheSame)
{
    const std::string id(63, 'n');
    Write("crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n[entity id=\"" + id +
                              "\" parent=\"root\"]\nName.value = \"Lid\"\n");
    Write("house.scene", "[scene name=\"House\" version=1]\n[entity id=\"chair\"]\nName.value = \"Chair\"\n");
    const std::string village = "[resource id=\"c\" type=\"prefab\" path=\"crate.prefab\"]\n"
                                "[resource id=\"h\" path=\"house.scene\"]\n"
                                "[entity id=\"" + id + "_1\"]\nName.value = \"One\"\n"
                                "[entity id=\"" + id + "_2\" parent=\"" + id + "_1\"]\nName.value = \"Two\"\n"
                                "[prefab id=\"" + id + "_3\" source=\"c\"]\n"
                                "[subscene id=\"" + id + "_4\" source=\"h\"]\n[subscene id=\"" + id +
                                "_5\" source=\"h\"]\n";
    for (const std::string& subscene : {std::string("village"), id})
    {
        SCOPED_TRACE(subscene);
        WriteMainWithVillage(subscene, village);
        ECS::World world;
        ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
        const std::multiset<std::string> places = PlacesIn(world);
        EXPECT_EQ(places.size(), 9u);
        EXPECT_TRUE(places.contains(subscene + "." + id + "_2 under " + subscene + "." + id + "_1"));
        const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {});
        ASSERT_TRUE(written) << written.Error->message;
        const std::string text = Read("main.scene");
        ECS::World reopened;
        ASSERT_NO_FATAL_FAILURE(Open(reopened, "main.scene"));
        EXPECT_EQ(PlacesIn(reopened), places);
        ASSERT_TRUE(Scene::WriteSceneFile(reopened, m_Directory.Path() / "main.scene", {}));
        EXPECT_EQ(Read("main.scene"), text);
    }
}

// A game copies an object of the subscene. The file has the copy as an object of the main scene, where the game left it,
// also when the copy stands before the original in the storage of the world. A wall that the game deletes comes back at
// the load, because the file of the subscene has it, and the copy stays the copy.
TEST_F(SceneSaveCheck, ACopyOfAnObjectOfASubsceneIsAnObjectOfTheScene)
{
    const std::string wallId(60, 'w');
    WriteMainWithVillage("village", "[entity id=\"" + wallId + "\"]\nName.value = \"Wall\"\n");
    for (const bool movesOut : {false, true})
        for (const bool copyIsFirst : {false, true})
        {
            SCOPED_TRACE(testing::Message() << movesOut << " " << copyIsFirst);
            ECS::World world;
            ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
            const ECS::EntityHandle wall = FindBySceneId(world, "village." + wallId);
            const std::vector<ECS::EntityHandle> copies =
                Scene::CopyEntitySubtrees(world, std::array{wall}, std::array{std::string("Copy")});
            ASSERT_EQ(copies.size(), 1u);
            if (movesOut)
                world.RemoveComponentImmediate<Components::Parent>(copies[0]);
            if (copyIsFirst)
                world.AddComponentImmediate(wall, Components::NavigationAgent{});
            const std::multiset<std::string> places{movesOut ? "copy under nothing" : "copy under village",
                                                    "village under nothing", "village." + wallId + " under village"};
            ExpectSavedPlaces(world, true, places);
            ExpectSavedPlaces(world, false, places);
            world.DestroyEntityImmediate(wall);
            ExpectSavedPlaces(world, true, places);
        }
}

// The objects of the copy are in the file of the subscene. The save says so whatever the order in the storage is.
TEST_F(SceneSaveCheck, ACopyOfASubsceneIsSavedInEachOrderOfTheStorage)
{
    WriteMainWithVillage();
    const std::multiset<std::string> places{"village under nothing", "village.wall under village",
                                            "village_2 under nothing", "village_2.wall under village_2"};
    for (const bool subsceneIsLast : {false, true})
        for (const bool wallIsLast : {false, true})
        {
            SCOPED_TRACE(testing::Message() << subsceneIsLast << " " << wallIsLast);
            ECS::World world;
            ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
            const ECS::EntityHandle village = FindBySceneId(world, "village");
            const ECS::EntityHandle wall = FindBySceneId(world, "village.wall");
            ASSERT_EQ(Scene::CopyEntitySubtrees(world, std::array{village}).size(), 1u);
            if (subsceneIsLast)
                world.AddComponentImmediate(village, Components::NavigationAgent{});
            if (wallIsLast)
                world.AddComponentImmediate(wall, Components::NavigationAgent{});
            ExpectSavedPlaces(world, true, places);
            ExpectSavedPlaces(world, false, places);
        }
}

// Only code that copies the bytes of an object makes this. The save does not guess which of the two is the original.
TEST_F(SceneSaveCheck, TwoObjectsWithOneIdInASubsceneAreRefused)
{
    WriteMainWithVillage();
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    const ECS::EntityHandle wall = FindBySceneId(world, "village.wall");
    world.CloneEntityBytes(wall);
    for (const bool copyIsFirst : {false, true})
    {
        SCOPED_TRACE(copyIsFirst);
        if (copyIsFirst)
            world.AddComponentImmediate(wall, Components::NavigationAgent{});
        ExpectRefusal(world, {"'Wall' has the id of another object of the subscene 'village'", "Delete one of the two",
                              "Scene::CopyEntitySubtrees"});
    }
}

// The copy is one more line in the scene that names the file of the subscene. What a person put under it is a copy of an
// object of the scene.
TEST_F(SceneSaveCheck, ACopyOfASubsceneIsOneMoreSubsceneOfItsFile)
{
    Write("house.scene", "[scene name=\"House\" version=1]\n[entity id=\"chair\"]\nName.value = \"Chair\"\n");
    Write("tree.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Tree\"\n[entity id=\"nest\" "
                         "parent=\"root\"]\nName.value = \"Nest\"\n");
    WriteMainWithVillage("village", "[resource id=\"h\" path=\"house.scene\"]\n[resource id=\"t\" type=\"prefab\" "
                                    "path=\"tree.prefab\"]\n[entity id=\"wall\"]\nName.value = \"Wall\"\n"
                                    "NotLoadedYet.Beside = \"wall\"\n[prefab id=\"tree\" source=\"t\"]\n"
                                    "[subscene id=\"house\" source=\"h\"]\n");
    Write("main.scene", Read("main.scene") + "offset = (10, 0, 0)\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    std::multiset<std::string> places = PlacesIn(world);
    ASSERT_EQ(places.size(), 6u);
    for (const std::string& place : PlacesIn(world))
    {
        const bool isRoot = place.starts_with("village ");
        std::string ofCopy = "village_2" + place.substr(std::string_view("village").size());
        if (!isRoot)
            ofCopy.replace(ofCopy.find("under village"), std::string_view("under village").size(), "under village_2");
        places.insert(std::move(ofCopy));
    }
    std::vector<std::string> warnings;
    std::vector<ECS::EntityHandle> copies;
    {
        const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        copies = Scene::CopyEntitySubtrees(world, std::array{FindBySceneId(world, "village")});
        Logger::Log::Flush();
    }
    ASSERT_EQ(copies.size(), 1u);
    EXPECT_EQ(PlacesIn(world), places);
    EXPECT_TRUE(warnings.empty()) << "the line of the wall is in the file of the village: " << warnings.front();

    const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {});
    ASSERT_TRUE(written) << written.Error->message;
    ECS::World reopened;
    ASSERT_NO_FATAL_FAILURE(Open(reopened, "main.scene"));
    EXPECT_EQ(PlacesIn(reopened), places);
    const auto* ofFirst = reopened.GetComponent<Components::SceneSubsceneInstance>(FindBySceneId(reopened, "village"));
    const auto* ofCopy = reopened.GetComponent<Components::SceneSubsceneInstance>(FindBySceneId(reopened, "village_2"));
    ASSERT_NE(ofFirst, nullptr);
    ASSERT_NE(ofCopy, nullptr);
    EXPECT_EQ(ofCopy->SourcePath(), ofFirst->SourcePath());
    EXPECT_FLOAT_EQ(ofCopy->offsetX, 10.0f);

    const std::vector<ECS::EntityHandle> third =
        Scene::CopyEntitySubtrees(reopened, std::array{FindBySceneId(reopened, "village_2")});
    ASSERT_EQ(third.size(), 1u);
    EXPECT_EQ(FindBySceneId(reopened, "village_3"), third[0]) << "the ids grow with each copy of a copy";
}

TEST_F(SceneSaveCheck, ACopyOfASubsceneThatIsSwitchedOffIsSwitchedOff)
{
    WriteMainWithVillage();
    Write("main.scene", Read("main.scene") + "enabled = false\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));

    ASSERT_EQ(Scene::CopyEntitySubtrees(world, std::array{FindBySceneId(world, "village")}).size(), 1u);

    const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {});
    ASSERT_TRUE(written) << written.Error->message;
    ECS::World reopened;
    ASSERT_NO_FATAL_FAILURE(Open(reopened, "main.scene"));
    EXPECT_EQ(PlacesIn(reopened),
              (std::multiset<std::string>{"village under nothing", "village.wall under village", "village_2 under nothing",
                                          "village_2.wall under village_2"}));
    for (const char* const subscene : {"village", "village_2"})
        EXPECT_FALSE(ECS::Entity(&reopened, FindBySceneId(reopened, subscene)).IsEnabled()) << subscene;
}

// The copy of one house stands beside the first one below the village. The file of the main scene holds it there.
TEST_F(SceneSaveCheck, ACopyOfAnInnerSubsceneStaysUnderTheOuterOne)
{
    Write("house.scene", "[scene name=\"House\" version=1]\n[entity id=\"chair\"]\nName.value = \"Chair\"\n");
    WriteMainWithVillage("village", "[resource id=\"h\" path=\"house.scene\"]\n[subscene id=\"house\" source=\"h\"]\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));

    const std::vector<ECS::EntityHandle> copies =
        Scene::CopyEntitySubtrees(world, std::array{FindBySceneId(world, "village.house")});

    ASSERT_EQ(copies.size(), 1u);
    EXPECT_TRUE(PlacesIn(world).contains("house under village"));
    EXPECT_TRUE(PlacesIn(world).contains("house.chair under house"));
    const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {});
    ASSERT_TRUE(written) << written.Error->message;
    ECS::World reopened;
    ASSERT_NO_FATAL_FAILURE(Open(reopened, "main.scene"));
    EXPECT_EQ(PlacesIn(reopened), PlacesIn(world));
}

TEST_F(SceneSaveCheck, ASubsceneMovedUnderAnObjectIsRefused)
{
    WriteMainWithVillage();
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    const ECS::EntityHandle region = AddNamed(world, "Region");
    world.AddComponentImmediate(FindBySceneId(world, "village"), Components::Parent{region});
    ExpectRefusal(world, {"the subscene 'village' is under 'Region'", "Move 'village' to the top"});
    ExpectOnlyTheMoveIsLost(world, {"region under nothing", "village under nothing", "village.wall under village"},
                            "the subscene 'village' is under 'Region'");
}

TEST_F(SceneSaveCheck, APartDraggedOutOfASubsceneIsRefused)
{
    WriteMainWithVillage();
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    world.RemoveComponentImmediate<Components::Parent>(FindBySceneId(world, "village.wall"));
    AddNamed(world, "Lamp");
    ExpectRefusal(world, {"'Wall' is a part of the subscene 'village'", "Undo the move",
                          "move 'Wall' back to its place in 'village'"});
    ExpectOnlyTheMoveIsLost(world, {"lamp under nothing", "village under nothing", "village.wall under village"},
                            "'Wall' is a part of the subscene 'village'");
}

// The file cannot hold the place of the lamp, so the move of the wall alone does not decide.
TEST_F(SceneSaveCheck, AnAutosaveWithAnObjectThatTheFileCannotHoldIsRefused)
{
    WriteMainWithVillage();
    Write("main.scene", Read("main.scene") + "offset = (10, 0, 0)\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    world.RemoveComponentImmediate<Components::Parent>(FindBySceneId(world, "village.wall"));
    AddNamed(world, "Lamp", FindBySceneId(world, "village"));
    Scene::SceneWriteOptions autosave;
    autosave.backupOf = "main.scene";
    const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "unwatched.scene", autosave);
    ASSERT_FALSE(written);
    EXPECT_NE(written.Error->message.find("'Lamp' is directly under a subscene"), std::string::npos)
        << written.Error->message;
    EXPECT_FALSE(std::filesystem::exists(m_Directory.Path() / "unwatched.scene"));
}

TEST_F(SceneSaveCheck, ASubsceneInsideASubsceneSavesAndOpensTheSame)
{
    Write("house.scene", "[scene name=\"House\" version=1]\n[entity id=\"chair\"]\nName.value = \"Chair\"\n");
    WriteMainWithVillage("village", "[resource id=\"h\" path=\"house.scene\"]\n[entity id=\"wall\"]\n"
                                    "Name.value = \"Wall\"\n[subscene id=\"house\" source=\"h\"]\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {});
    ASSERT_TRUE(written) << written.Error->message;
    ECS::World reopened;
    ASSERT_NO_FATAL_FAILURE(Open(reopened, "main.scene"));
    EXPECT_EQ(PlacesIn(reopened), PlacesIn(world));
    EXPECT_TRUE(PlacesIn(reopened).contains("village.house.chair under village.house"));
}

TEST_F(SceneSaveCheck, ObjectsUnderEachOtherAreRefused)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n");
    ECS::World world;
    AddNamed(world, "Sign");
    const ECS::EntityHandle door = AddNamed(world, "Door");
    const ECS::EntityHandle handle = AddNamed(world, "Handle", door);
    world.AddComponentImmediate(door, Components::Parent{handle});
    ExpectRefusal(world, {"is under itself", "to the top of the hierarchy"});
}

// `$door` is an object of the file, and `#mat` an embed. A file with `$door` and without the object does not open. The
// save puts the id in quotes, also in a value that a loaded component refused, in an embed, and after a text whose last
// character is a backslash, and says so.
TEST_F(SceneSaveCheck, AnIdOfADeletedObjectIsSavedInQuotes)
{
    const std::string notes = R"(SaveCheckProbe.Notes = [e"by the $door\nC:\\", )";
    Write("main.scene", "[scene name=\"Main\" version=1]\n"
                        "[embed id=\"mat\" type=\"Material\"]\nowner = $door\n"
                        "[entity id=\"lever\"]\nName.value = \"Lever\"\nLight.type = $door\n"
                        "SaveCheckProbe.Others = [$lever, ( $door , 2), \"$door, #mat\"]\nSaveCheckProbe.Skin = #mat\n" +
                            notes + "$door]\n; SaveCheckProbe.Target = $gone\n"
                        "[entity id=\"door\"]\nName.value = \"Door\"\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    const auto save = [&]
    {
        std::vector<std::string> warnings;
        const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        const auto written = Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {});
        EXPECT_TRUE(written) << written.Error->message;
        Logger::Log::Flush();
        return warnings;
    };
    const auto expectLines = [&](std::initializer_list<std::string_view> lines)
    {
        const std::string text = Read("main.scene");
        for (const std::string_view line : lines)
            EXPECT_NE(text.find(std::string(line) + "\n"), std::string::npos) << line << "\n" << text;
    };

    EXPECT_EQ(TestLog::CountLinesContaining(save(), "in quotes"), 0u);
    const auto expectAsWritten = [&]
    {
        expectLines({"owner = $door", "Light.type = $door", "SaveCheckProbe.Skin = #mat",
                     "SaveCheckProbe.Others = [$lever, ( $door , 2), \"$door, #mat\"]", notes + "$door]"});
    };
    expectAsWritten();

    world.DestroyEntityImmediate(FindBySceneId(world, "door"));
    const std::vector<std::string> warnings = save();
    expectLines({"owner = \"$door\"", "Light.type = \"$door\"", "SaveCheckProbe.Skin = #mat",
                 "SaveCheckProbe.Others = [$lever, ( \"$door\", 2), \"$door, #mat\"]", notes + "\"$door\"]"});
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "in quotes"), 4u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "[entity id=\"lever\""), 3u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Light.type = \"$door\""), 1u);
    ECS::World reopened;
    ASSERT_NO_FATAL_FAILURE(Open(reopened, "main.scene"));
    EXPECT_TRUE(FindBySceneId(reopened, "lever").IsValid());
}

// The ids of an [include] are ids of the file too. In another folder, the line of a copy has another path to the same
// file, and the line of a backup has the path from the folder of its scene.
TEST_F(SceneSaveCheck, OnlyAnUnknownIdIsSavedInQuotesInAnotherFolder)
{
    Write("paints.scene", "[scene name=\"Paints\" version=1]\n[embed id=\"mat\" type=\"Material\"]\n");
    Write("main.scene", "[scene name=\"Main\" version=1]\n[include path=\"paints.scene\"]\n"
                        "[entity id=\"lever\"]\nName.value = \"Lever\"\nSaveCheckProbe.Others = [#mat, $door]\n"
                        "[entity id=\"door\"]\nName.value = \"Door\"\n");
    std::filesystem::create_directories(m_Directory.Path() / "Copies");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    world.DestroyEntityImmediate(FindBySceneId(world, "door"));
    const auto kept = Scene::ReadKeptSceneLines(m_Directory.Path() / "main.scene", nullptr);
    ASSERT_TRUE(kept);
    for (const char* backupOf : {"", "main.scene"})
    {
        SCOPED_TRACE(backupOf);
        Scene::SceneWriteOptions options;
        options.backupOf = backupOf;
        options.keptLines = &*kept;
        ASSERT_TRUE(Scene::WriteSceneFile(world, m_Directory.Path() / "Copies" / "main.scene", options));
        const std::string text = Read("Copies/main.scene");
        EXPECT_NE(text.find("SaveCheckProbe.Others = [#mat, \"$door\"]\n"), std::string::npos) << text;
    }
}

// An undo of the deletion gives the object its id again, and the next save the line as the user wrote it.
TEST_F(SceneSaveCheck, AnIdOfAnObjectThatComesBackIsSavedAsWritten)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n[entity id=\"lever\"]\nName.value = \"Lever\"\n"
                        "SaveCheckProbe.Target = $door\n[entity id=\"door\"]\nName.value = \"Door\"\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Open(world, "main.scene"));
    world.DestroyEntityImmediate(FindBySceneId(world, "door"));
    ASSERT_TRUE(Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {}));
    ASSERT_NE(Read("main.scene").find("SaveCheckProbe.Target = \"$door\"\n"), std::string::npos);

    const ECS::EntityHandle door = AddNamed(world, "Door");
    world.AddComponentImmediate(door, Components::MakeSceneEntityTag("door"));
    ASSERT_TRUE(Scene::WriteSceneFile(world, m_Directory.Path() / "main.scene", {}));
    EXPECT_NE(Read("main.scene").find("SaveCheckProbe.Target = $door\n"), std::string::npos) << Read("main.scene");
}

// No known edit gives these sections. The check is there for a fault in the code that makes the ids.
TEST_F(SceneSaveCheck, SectionsThatALoadRefusesNameTheObject)
{
    ECS::World world;
    const ECS::EntityHandle door = AddNamed(world, "Door");
    const ECS::EntityHandle tree = AddNamed(world, "Tree");
    using enum Scene::SavedSectionKind;
    struct Case
    {
        std::vector<Scene::SavedSection> Sections;
        std::string Expected; // empty for sections that a load accepts
    };
    const Case cases[] = {
        {{{door, "same", "", Entity}, {tree, "same", "", PrefabInstance}},
         "'Door' and 'Tree' have the same id \"same\". Select 'Tree'"},
        {{{door, "same", "", Entity}, {tree, "same", "", Subscene}},
         "'Door' and 'Tree' have the same id \"same\". Select 'Tree'"},
        {{{door, "door", "", Entity}, {tree, "tree", "gone", Entity}}, "cannot hold the parent of 'Tree'"},
        {{{door, "door", "", Subscene}, {tree, "tree", "door", Entity}}, ""},
        {{{door, "door", "tree.lid", Subscene}, {tree, "tree", "door", Subscene}}, "is under itself"},
        {{{door, "door", "", Entity}, {tree, "tree", "door.lid", Entity}}, "cannot hold the parent of 'Tree'"},
        {{{door, "a.door", "", Entity}}, "cannot hold the id \"a.door\" of 'Door'"},
        {{{door, std::string(300, 'd'), "", Entity}}, ""},
        {{{door, "door", "", PrefabInstance}, {tree, "tree", "door.lid", Entity}}, ""},
        {{{tree, "tree", "door", Entity}, {door, "door", "", Entity}}, ""},
    };
    for (const Case& given : cases)
    {
        const std::optional<std::string> refusal = Scene::DescribeRefusedSections(world, given.Sections);
        EXPECT_EQ(refusal.has_value(), !given.Expected.empty()) << refusal.value_or(given.Expected);
        if (refusal)
            EXPECT_NE(refusal->find(given.Expected), std::string::npos) << *refusal;
    }
}
