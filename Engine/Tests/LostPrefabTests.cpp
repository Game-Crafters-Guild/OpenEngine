// A prefab instance whose prefab did not load: the scene opens with the root of the instance alone, and says why. A
// save keeps each line of the instance and writes what a person changed on the root, as it does for an instance with
// its parts. The parts are back when the scene opens with the repaired prefab.

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Rendering/Camera.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostPrefab.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "PrefabFolderResolver.h"
#include "Scene/EntityCopy.h"
#include "Scene/SceneIO.h"
#include "Scene/WorldSnapshot.h"
#include "TemporaryWorkspaceEngineFixture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr std::string_view kCratePrefab = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                                          "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\nNavigationAgent\n"
                                          "[entity id=\"hinge\" parent=\"root\"]\nName.value = \"Hinge\"\n";

// A crate with a line of each kind, a note under its lid and a guard whose agent names the lid.
constexpr std::string_view kObjects = "[resource id=\"c\" path=\"crate.prefab\"]\n"
                                      "[entity id=\"guard\"]\nName.value = \"Guard\"\n"
                                      "NavigationAgent.Surface = \"crate.lid\"\n"
                                      "[entity id=\"note\" parent=\"crate.lid\"]\nName.value = \"Note\"\n"
                                      "Transform.position = (0, 1, 0)\n"
                                      "[prefab id=\"crate\" source=\"c\"]\n"
                                      "Transform.position = (1, 2, 3)\nName.value = \"Gift\"\n"
                                      "lid/Name.value = \"Cover\"\n+NavigationAgent\nNavigationAgent.Speed = 4\n"
                                      "-lid/NavigationAgent\n-entity hinge\n";

ECS::EntityHandle FindTagged(ECS::World& world, std::string_view id)
{
    ECS::EntityHandle found{};
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
        {
            if (tag.View() == id)
                found = entity;
        });
    return found;
}

std::string NameOf(ECS::World& world, std::string_view id)
{
    const auto* name = world.GetComponent<Components::Name>(FindTagged(world, id));
    return name ? std::string(name->View()) : "nothing";
}

std::multiset<std::string> LinesOf(const std::string& text)
{
    std::multiset<std::string> lines;
    std::istringstream stream(text);
    for (std::string line; std::getline(stream, line);)
        lines.insert(line);
    return lines;
}

std::size_t CountLinesWith(std::string_view text, std::string_view wanted)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(wanted); at != std::string_view::npos; at = text.find(wanted, at + 1))
        ++count;
    return count;
}

// The ids of the objects with a row of `report`.
std::multiset<std::string> IdsWithARow(const Scene::SceneDegradation& report)
{
    std::multiset<std::string> ids;
    for (const Scene::SceneDegradation::Skip& skip : report.skips)
        ids.insert(skip.entityId);
    return ids;
}

const std::multiset<std::string> kRowsWithoutTheCrate{"crate", "guard", "note"};

// A stop of Play applies the kept lines of the world, which needs the asset manager of the engine.
class LostPrefab : public Testing::TemporaryWorkspaceEngineFixture
{
  protected:
    std::optional<TestUtils::PrefabFolderResolver> m_Assets;

    void SetUp() override
    {
        TemporaryWorkspaceEngineFixture::SetUp();
        m_Assets.emplace(m_Root);
        Write("crate.prefab", kCratePrefab);
        Write("main.scene", "[scene name=\"Main\" version=1]\n" + std::string(kObjects));
    }

    void Write(const char* file, std::string_view text)
    {
        std::ofstream(m_Root / file, std::ios::binary) << text;
    }

    void LoseTheCrate() { ASSERT_TRUE(std::filesystem::remove(m_Root / "crate.prefab")); }

    Scene::SceneDegradation Open(ECS::World& world, const char* file)
    {
        auto read =
            Scene::ReadSceneInto(world, m_Root / file, {.AssetResolver = &*m_Assets, .ProjectRoot = m_Root}, {});
        EXPECT_TRUE(read) << "line " << read.Error->line << ": " << read.Error->message;
        return std::move(read.Degradation);
    }

    std::string Save(ECS::World& world, const char* file, Scene::SceneWriteOptions options = {})
    {
        options.assetResolver = &*m_Assets;
        const std::filesystem::path path = m_Root / file;
        const auto written = Scene::WriteSceneFile(world, path, options);
        EXPECT_TRUE(written) << written.Error->message;
        std::ifstream in(path, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    // Saves main.scene from a world that has every part.
    std::string SaveWhole()
    {
        ECS::World world;
        EXPECT_TRUE(Open(world, "main.scene").skips.empty());
        EXPECT_EQ(NameOf(world, "crate.lid"), "Cover");
        return Save(world, "main.scene");
    }
};

} // namespace

TEST_F(LostPrefab, TheSceneOpensWithTheRootAndASaveChangesNoByte)
{
    const std::string saved = SaveWhole();
    const struct
    {
        const char* Name;
        const char* Prefab; // null: the file is gone
        const char* Reason;
    } faults[] = {
        {"the file is gone", nullptr, "Prefab file not found at crate.prefab."},
        {"the file has a merge mark", "<<<<<<< HEAD\n[prefab version=1]\n[entity id=\"root\"]\n",
         "crate.prefab:1: Content before header at line 1"},
        {"a prefab in it is gone",
         "[prefab version=1]\n[resource id=\"h\" path=\"hinge.prefab\"]\n[entity id=\"root\"]\n"
         "[prefab id=\"hinge\" source=\"h\" parent=\"root\"]\n",
         "crate.prefab:4: Prefab file not found at hinge.prefab."},
        {"it places itself",
         "[prefab version=1]\n[resource id=\"c\" path=\"crate.prefab\"]\n[entity id=\"root\"]\n"
         "[prefab id=\"inner\" source=\"c\" parent=\"root\"]\n",
         "crate.prefab:4: Prefab cycle: "},
    };
    for (const auto& fault : faults)
    {
        SCOPED_TRACE(fault.Name);
        if (fault.Prefab)
            Write("crate.prefab", fault.Prefab);
        else
            LoseTheCrate();
        ECS::World world;
        const Scene::SceneDegradation report = Open(world, "main.scene");
        EXPECT_EQ(IdsWithARow(report), kRowsWithoutTheCrate);
        EXPECT_EQ(report.DroppedCount(), 0u) << "a save keeps each line, so the autosave goes on";
        EXPECT_EQ(world.GetEntityCount(), 3u);
        const ECS::EntityHandle crate = FindTagged(world, "crate");
        const auto* lost = world.GetComponent<Components::SceneLostPrefab>(crate);
        ASSERT_NE(lost, nullptr);
        EXPECT_NE(lost->Reason.View().find(fault.Reason), std::string_view::npos) << lost->Reason.View();
        EXPECT_EQ(NameOf(world, "crate"), "Gift");
        EXPECT_DOUBLE_EQ(world.GetComponent<Components::Transform>(crate)->Position.Y, 2.0);
        EXPECT_EQ(Save(world, "main.scene"), saved);

        Write("crate.prefab", kCratePrefab);
        EXPECT_EQ(SaveWhole(), saved);
    }
}

// The same step on an instance with its parts and on one without them gives the same lines.
TEST_F(LostPrefab, AChangeOnTheRootGoesIntoTheFile)
{
    // A new agent has no surface, and an empty reference has no line. So the line of the section must go with its agent.
    Write("main.scene", "[scene name=\"Main\" version=1]\n" + std::string(kObjects) +
                            "NavigationAgent.Surface = \"guard\"\n");
    const std::string saved = SaveWhole();
    ASSERT_EQ(CountLinesWith(saved, "NavigationAgent.Surface = \"guard\"\n"), 1u) << saved;
    const struct
    {
        const char* Name;
        void (*Change)(ECS::World& world, ECS::EntityHandle crate);
    } steps[] = {
        {"a move", [](ECS::World& world, ECS::EntityHandle crate)
         { world.GetComponentForWrite<Components::Transform>(crate)->Position.X = 7.0; }},
        {"a name", [](ECS::World& world, ECS::EntityHandle crate)
         { world.AddComponentImmediate(crate, Components::MakeName("Present")); }},
        {"the switch", [](ECS::World& world, ECS::EntityHandle crate)
         { ECS::Entity(&world, crate).SetEnabled(false); }},
        {"a component that the section adds with another value", [](ECS::World& world, ECS::EntityHandle crate)
         { world.AddComponentImmediate(crate, Components::NavigationAgent{}); }},
        {"one more component", [](ECS::World& world, ECS::EntityHandle crate)
         { world.AddComponentImmediate(crate, Components::Camera{}); }},
        {"another parent", [](ECS::World& world, ECS::EntityHandle crate)
         { world.AddComponentImmediate(crate, Components::Parent{FindTagged(world, "guard")}); }},
    };
    for (const auto& step : steps)
    {
        SCOPED_TRACE(step.Name);
        Write("main.scene", saved);
        Write("crate.prefab", kCratePrefab);
        ECS::World whole;
        Open(whole, "main.scene");
        step.Change(whole, FindTagged(whole, "crate"));
        const std::string expected = Save(whole, "main.scene");
        ASSERT_NE(expected, saved);

        Write("main.scene", saved);
        LoseTheCrate();
        ECS::World world;
        Open(world, "main.scene");
        step.Change(world, FindTagged(world, "crate"));
        EXPECT_EQ(LinesOf(Save(world, "main.scene")), LinesOf(expected));
        ECS::World again;
        EXPECT_EQ(IdsWithARow(Open(again, "main.scene")), kRowsWithoutTheCrate);
        EXPECT_EQ(LinesOf(Save(again, "main.scene")), LinesOf(expected));
    }
}

// A file has the place of an instance only where the order of its sections does not tell it.
TEST_F(LostPrefab, TheInstanceIsSavedInThePlaceThatItHasNow)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"c\" path=\"crate.prefab\"]\n"
                        "[entity id=\"guard\"]\nHierarchyOrder.order = 10\n"
                        "[prefab id=\"crate\" source=\"c\"]\nHierarchyOrder.order = 0\n");
    LoseTheCrate();
    for (const bool isFirst : {false, true, false})
    {
        SCOPED_TRACE(isFirst ? "before the guard" : "behind the guard");
        ECS::World world;
        Open(world, "main.scene");
        world.AddComponentImmediate(FindTagged(world, "guard"), Components::HierarchyOrder{10});
        world.AddComponentImmediate(FindTagged(world, "crate"), Components::HierarchyOrder{isFirst ? 0 : 20});
        EXPECT_EQ(CountLinesWith(Save(world, "main.scene"), "HierarchyOrder.order"), isFirst ? 2u : 0u);

        ECS::World opened;
        Open(opened, "main.scene");
        EXPECT_EQ(Components::PrecedesAmongSiblings(opened, FindTagged(opened, "crate"), FindTagged(opened, "guard")),
                  isFirst);
    }
}

// The guard is the first object of the scene and has the new place of the crate, under another parent. A handle of the
// scene is not one of the world in which the kept lines of the crate are read.
TEST_F(LostPrefab, TheInstanceTakesItsNewPlaceBesideAnObjectWithTheSameOne)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"c\" path=\"crate.prefab\"]\n"
                        "[entity id=\"guard\"]\nHierarchyOrder.order = 20\n"
                        "[entity id=\"house\"]\nHierarchyOrder.order = 0\n"
                        "[entity id=\"bed\" parent=\"house\"]\nHierarchyOrder.order = 10\n"
                        "[entity id=\"desk\" parent=\"house\"]\nHierarchyOrder.order = 20\n"
                        "[entity id=\"lamp\" parent=\"house\"]\nHierarchyOrder.order = 30\n"
                        "[prefab id=\"crate\" source=\"c\" parent=\"house\"]\nHierarchyOrder.order = 0\n"
                        "[prefab id=\"tower\" source=\"c\"]\nHierarchyOrder.order = 10\n");
    LoseTheCrate();
    ECS::World world;
    Open(world, "main.scene");
    const auto isBehindTheDesk = [](ECS::World& in)
    {
        const ECS::EntityHandle crate = FindTagged(in, "crate");
        return Components::PrecedesAmongSiblings(in, FindTagged(in, "desk"), crate) &&
               Components::PrecedesAmongSiblings(in, crate, FindTagged(in, "lamp"));
    };
    ASSERT_FALSE(isBehindTheDesk(world));
    world.AddComponentImmediate(FindTagged(world, "crate"), Components::HierarchyOrder{25});
    ASSERT_TRUE(isBehindTheDesk(world));
    const std::string saved = Save(world, "main.scene");

    ECS::World opened;
    Open(opened, "main.scene");
    EXPECT_TRUE(isBehindTheDesk(opened)) << saved;
}

// The objects of the scene stand between, behind and under the parts of the crate. Without the parts all of them are under
// its root, and each one keeps the place that it has with them.
TEST_F(LostPrefab, TheObjectsUnderTheInstanceKeepTheirPlaces)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"c\" path=\"crate.prefab\"]\n"
                        "[entity id=\"nail\" parent=\"crate.lid\"]\n[entity id=\"note\" parent=\"crate.lid\"]\n"
                        "[entity id=\"clip\" parent=\"crate\"]\nHierarchyOrder.order = 10\n"
                        "[entity id=\"oil\" parent=\"crate.hinge\"]\n[entity id=\"flag\" parent=\"crate\"]\n"
                        "HierarchyOrder.order = 30\n[prefab id=\"crate\" source=\"c\"]\n");
    ECS::World whole;
    EXPECT_TRUE(Open(whole, "main.scene").skips.empty());
    const auto isInOrder = [](ECS::World& world)
    {
        constexpr std::array kRows = {"crate.lid", "nail", "note", "clip", "crate.hinge", "oil", "flag"};
        return std::ranges::is_sorted(kRows, [&world](const char* a, const char* b)
                                      { return Components::PrecedesInHierarchy(world, FindTagged(world, a), FindTagged(world, b)); });
    };
    EXPECT_TRUE(isInOrder(whole));
    const std::string saved = Save(whole, "main.scene");

    LoseTheCrate();
    for (int round = 0; round < 2; ++round)
    {
        ECS::World world;
        Open(world, "main.scene");
        EXPECT_EQ(Save(world, "main.scene"), saved) << round;
    }

    Write("crate.prefab", kCratePrefab);
    ECS::World repaired;
    EXPECT_TRUE(Open(repaired, "main.scene").skips.empty());
    EXPECT_TRUE(isInOrder(repaired));
    EXPECT_EQ(Save(repaired, "main.scene"), saved);
}

// The place of the clip counts the parts of the crate, so a save that does not know them must not make one up.
TEST_F(LostPrefab, AnObjectWithNoPlaceUnderTheInstanceGetsNone)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"c\" path=\"crate.prefab\"]\n"
                        "[entity id=\"clip\" parent=\"crate\"]\n[prefab id=\"crate\" source=\"c\"]\n");
    const auto isAboveTheLid = [](ECS::World& world)
    { return Components::PrecedesInHierarchy(world, FindTagged(world, "clip"), FindTagged(world, "crate.lid")); };
    ECS::World whole;
    EXPECT_TRUE(Open(whole, "main.scene").skips.empty());
    const bool wasAboveTheLid = isAboveTheLid(whole);

    LoseTheCrate();
    ECS::World world;
    Open(world, "main.scene");
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "HierarchyOrder"), 0u) << saved;

    Write("crate.prefab", kCratePrefab);
    ECS::World repaired;
    EXPECT_TRUE(Open(repaired, "main.scene").skips.empty());
    EXPECT_EQ(isAboveTheLid(repaired), wasAboveTheLid);
}

TEST_F(LostPrefab, AnInstanceThatIsOffIsSwitchedOn)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n" + std::string(kObjects) + "+Disabled\n");
    EXPECT_EQ(CountLinesWith(SaveWhole(), "+Disabled\n"), 1u);
    LoseTheCrate();
    ECS::World world;
    Open(world, "main.scene");
    ECS::Entity(&world, FindTagged(world, "crate")).SetEnabled(true);
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "Disabled"), 0u) << saved;
}

TEST_F(LostPrefab, PlayAndACopyKeepTheLines)
{
    const std::string saved = SaveWhole();
    LoseTheCrate();
    ECS::World world;
    Open(world, "main.scene");
    const Scene::WorldSnapshot beforePlay = Scene::CaptureWorldSnapshot(world);
    world.DestroyEntityImmediate(FindTagged(world, "crate"));
    Scene::RestoreWorldSnapshot(world, beforePlay);
    EXPECT_EQ(Save(world, "main.scene"), saved);

    const std::vector<ECS::EntityHandle> copies =
        Scene::CopyEntitySubtrees(world, std::array{FindTagged(world, "crate")});
    ASSERT_EQ(copies.size(), 1u);
    const std::string game = Save(world, "slot.scene", {.writeSimulationTick = true});
    EXPECT_EQ(CountLinesWith(game, "lid/Name.value = \"Cover\""), 2u) << game;
    EXPECT_FALSE(world.HasComponent<Components::SceneEntityTag>(copies[0])) << "a game save gives no id";
    const std::string withCopy = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(withCopy, "[prefab id=\""), 2u) << withCopy;
    EXPECT_EQ(CountLinesWith(withCopy, "lid/Name.value = \"Cover\""), 2u) << withCopy;
    EXPECT_EQ(CountLinesWith(withCopy, " parent=\"crate.lid\"]"), 1u) << withCopy;
    EXPECT_EQ(CountLinesWith(withCopy, " parent=\"gift.lid\"]"), 1u) << "the note of the copy\n" << withCopy;

    Write("crate.prefab", kCratePrefab);
    ECS::World repaired;
    EXPECT_TRUE(Open(repaired, "main.scene").skips.empty());
    int covers = 0;
    repaired.Query<ECS::Read<Components::Name>>().Each([&covers](ECS::EntityHandle, const Components::Name& name)
                                                       { covers += name.View() == "Cover"; });
    EXPECT_EQ(covers, 2);
}

// A kept line keeps its text, so the crate of the copy has the bell of the first one after a repair.
TEST_F(LostPrefab, ACopyWarnsOfAKeptLineThatNamesACopiedObject)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"c\" path=\"crate.prefab\"]\n"
                        "[prefab id=\"crate\" source=\"c\"]\nName.value = \"Gift\"\n+NavigationAgent\n"
                        "NavigationAgent.Surface = \"bell\"\n[entity id=\"bell\" parent=\"crate\"]\n");
    LoseTheCrate();
    ECS::World world;
    Open(world, "main.scene");
    std::vector<std::string> lines;
    {
        const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_EQ(Scene::CopyEntitySubtrees(world, std::array{FindTagged(world, "crate")}).size(), 1u);
        Logger::Log::Flush();
    }
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("the copy of 'Gift' keeps the line NavigationAgent.Surface = \"bell\", because its prefab "
                            "did not load. If it is a reference, it still names the first object after a save, not the "
                            "copy. Repair the prefab and open the scene again, then copy again."),
              std::string::npos)
        << lines[0];
}

// The village opens with its other objects. The main scene keeps its links into the crate.
TEST_F(LostPrefab, AnInstanceInASubsceneIsLostAlone)
{
    Write("village.scene", "[scene name=\"Village\" version=1]\n" + std::string(kObjects));
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n"
                        "[entity id=\"scout\"]\nNavigationAgent.Surface = \"village.crate.lid\"\n"
                        "[subscene id=\"village\" source=\"v\"]\n");
    ECS::World whole;
    EXPECT_TRUE(Open(whole, "main.scene").skips.empty());
    const std::string saved = Save(whole, "main.scene");

    LoseTheCrate();
    ECS::World world;
    const Scene::SceneDegradation report = Open(world, "main.scene");
    EXPECT_EQ(IdsWithARow(report),
              (std::multiset<std::string>{"scout", "village.crate", "village.guard", "village.note"}));
    for (const Scene::SceneDegradation::Skip& skip : report.skips)
        EXPECT_EQ(skip.file.filename(), skip.entityId == "scout" ? "main.scene" : "village.scene") << skip.entityId;
    EXPECT_EQ(NameOf(world, "village.guard"), "Guard");
    EXPECT_NE(world.GetComponent<Components::SceneLostPrefab>(FindTagged(world, "village.crate")), nullptr);
    EXPECT_EQ(Save(world, "main.scene"), saved);
}

// A prefab that is opened by itself has the rule of a scene. A scene that places it has no part of it.
TEST_F(LostPrefab, APrefabFileOpensWithoutThePrefabThatItLost)
{
    Write("crate.prefab", "[prefab version=1]\n[resource id=\"h\" path=\"hinge.prefab\"]\n[entity id=\"root\"]\n"
                          "[prefab id=\"hinge\" source=\"h\" parent=\"root\"]\n");
    ECS::World world;
    EXPECT_EQ(IdsWithARow(Open(world, "crate.prefab")), std::multiset<std::string>{"hinge"});
    EXPECT_EQ(world.GetEntityCount(), 2u);
}

// A text with the parts in place of the instances needs the parts.
TEST_F(LostPrefab, ASaveThatWritesThePartsIsRefused)
{
    LoseTheCrate();
    ECS::World world;
    Open(world, "main.scene");
    Scene::SceneWriteOptions options;
    options.preservePrefabInstances = false;
    const std::filesystem::path file = m_Root / "flat.scene";
    const auto refused = Scene::WriteSceneFile(world, file, options);
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.Error->message.find("'Gift' is an instance of a prefab that did not load, so its parts cannot be "
                                          "written. Repair the prefab and open the scene again"),
              std::string::npos)
        << refused.Error->message;
    EXPECT_FALSE(std::filesystem::exists(file));
}
