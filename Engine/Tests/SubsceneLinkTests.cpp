// An entity field or a parent of a scene that names an object of a subscene: the link stays through each save and each
// open. A field that finds no object, or two, is empty and has a row in the load report, and a save keeps its text until
// something writes the field. An object that does not find its parent is switched off and has a row too. A subscene that
// is switched off loads its objects switched off, and a fault in the file of a subscene does not stop the scene.

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Transform.h"
#include "ECS/ClonePlan.h"
#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/EntityRemap.h"
#include "ECS/Query.h"
#include "ECS/Reflection.h"
#include "ECS/World.h"
#include "Engine/Rendering/Camera.h"
#include "EngineLogCapture.h"
#include "PrefabFolderResolver.h"
#include "Scene/EntityCopy.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "SceneProbeRegistration.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

// A component with a list of entities.
struct PatrolProbe
{
    ECS::EntityHandle Stops[3];
};
GE_REFLECT(PatrolProbe, Stops);

// A component with two links and a value between them.
struct RouteProbe
{
    ECS::EntityHandle From;
    float Speed = 1.0f;
    ECS::EntityHandle To;
};
GE_REFLECT(RouteProbe, From, Speed, To);

// A component whose schema asks the object that it names.
struct ShelfProbe
{
    ECS::EntityHandle Wall;
    bool IsLoaded = false;
};

namespace
{

constexpr std::string_view kWall = "[entity id=\"wall\"]\nName.value = \"Wall\"\n";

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

std::string NameOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* name = entity.IsValid() ? world.GetComponent<Components::Name>(entity) : nullptr;
    return name ? std::string(name->View()) : "nothing";
}

std::string NameOfTheCameraThatDraws(ECS::World& world)
{
    const auto camera = Engine::Renderer::FindActiveCamera(world);
    return camera ? NameOf(world, camera->entity) : "nothing";
}

template <typename Probe>
void EnsureRegistered(const char* name)
{
    static const bool registered = [name]
    {
        RegisterProbe<Probe>(name);
        // A first add registers the handler through which a scene load writes the component.
        ECS::World registration;
        registration.AddComponentImmediate(registration.CreateEntity(), Probe{});
        return true;
    }();
    ASSERT_TRUE(registered);
}

// Refuses each load on a shelf that has its wall.
class ShelfProbeSchema final : public Scene::ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "ShelfProbe"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<ShelfProbe>(); }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext& context,
                   std::vector<std::string>& outLines) const override
    {
        const auto* shelf = world.GetComponent<ShelfProbe>(entity);
        if (!shelf)
            return;
        if (shelf->Wall.IsValid())
            outLines.push_back("ShelfProbe.Wall = " + Scene::FormatEntityReferenceForSave(context, shelf->Wall));
        if (shelf->IsLoaded)
            outLines.push_back("ShelfProbe.Load = 40");
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext& context,
                       std::string_view property, std::string_view value, std::string* outError) const override
    {
        if (!world.HasComponent<ShelfProbe>(entity))
            world.AddComponentImmediate(entity, ShelfProbe{});
        auto* shelf = world.GetComponentForWrite<ShelfProbe>(entity);
        if (property == "wall")
            return Scene::TryResolveEntityReference(context, value, shelf->Wall);
        if (property == "shade") // no save writes this field
            return true;
        if (shelf->Wall.IsValid())
        {
            *outError = "the wall is too weak";
            return false;
        }
        shelf->IsLoaded = true;
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string*) const override
    {
        world.AddComponentImmediate(entity, ShelfProbe{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<ShelfProbe>(entity);
        return true;
    }
};

// The name of the object that the agent of `owner` stands on; "nothing" for an empty field.
std::string SurfaceOf(ECS::World& world, std::string_view owner)
{
    const auto* agent = world.GetComponent<Components::NavigationAgent>(FindNamed(world, owner));
    return agent ? NameOf(world, agent->Surface) : "no agent";
}

class SubsceneLinks : public testing::Test
{
protected:
    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("SubsceneLinks")};
    TestUtils::PrefabFolderResolver m_Assets{m_Directory.Path()};

    void Write(const char* file, std::string_view text)
    {
        std::ofstream(m_Directory.Path() / file, std::ios::binary) << text;
    }

    // A main scene with `objects`, which places village.scene, with the objects `village`, as its subscene "village".
    void WriteMainWithVillage(std::string_view objects, std::string_view village)
    {
        Write("village.scene", "[scene name=\"Village\" version=1]\n" + std::string(village));
        Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n" +
                                std::string(objects) + "[subscene id=\"village\" source=\"v\"]\n");
    }

    // The lines of a scene with a crate, whose lid is a part of its prefab.
    std::string CrateWithALid(const std::string& crate, const std::string& lid)
    {
        Write("crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n[entity id=\"" + lid +
                                  "\" parent=\"root\"]\nName.value = \"Lid\"\n");
        return "[resource id=\"c\" path=\"crate.prefab\"]\n[prefab id=\"" + crate + "\" source=\"c\"]\n";
    }

    Scene::SceneDegradation Open(ECS::World& world, const char* file, bool clearWorldFirst = true)
    {
        Scene::SceneInstantiateOptions options;
        options.ClearWorldFirst = clearWorldFirst;
        auto read = Scene::ReadSceneInto(world, m_Directory.Path() / file, {.AssetResolver = &m_Assets}, options);
        EXPECT_TRUE(read) << "line " << read.Error->line << ": " << read.Error->message;
        return std::move(read.Degradation);
    }

    std::string Save(ECS::World& world, const char* file)
    {
        const std::filesystem::path path = m_Directory.Path() / file;
        const auto written = Scene::WriteSceneFile(world, path, {.assetResolver = &m_Assets});
        EXPECT_TRUE(written) << written.Error->message;
        std::ifstream in(path, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    // Sets the agent of the guard to the object named `target`, saves main.scene, opens it and saves it again. The
    // guard stands on the same object in the opened world, also beside another scene, and both files are equal.
    void ExpectTheLinkStays(std::string_view target)
    {
        ECS::World world;
        EXPECT_TRUE(Open(world, "main.scene").skips.empty());
        world.AddComponentImmediate(FindNamed(world, "Guard"),
                                    Components::NavigationAgent{.Surface = FindNamed(world, target)});
        ASSERT_EQ(SurfaceOf(world, "Guard"), target);
        const std::string saved = Save(world, "main.scene");

        ECS::World opened;
        EXPECT_TRUE(Open(opened, "main.scene").skips.empty()) << saved;
        EXPECT_EQ(SurfaceOf(opened, "Guard"), target) << saved;
        EXPECT_EQ(Save(opened, "main.scene"), saved);

        Write("empty.scene", "[scene name=\"Empty\" version=1]\n");
        ECS::World beside;
        Open(beside, "empty.scene");
        EXPECT_TRUE(Open(beside, "main.scene", false).skips.empty()) << saved;
        EXPECT_EQ(SurfaceOf(beside, "Guard"), target) << saved;
    }

    // Opens main.scene, whose guard names `id`. The field is empty and reported, and each save keeps its line.
    void ExpectAnEmptyFieldAndItsRow(const std::string& id)
    {
        ECS::World world;
        const Scene::SceneDegradation report = Open(world, "main.scene");
        EXPECT_EQ(SurfaceOf(world, "Guard"), "nothing");
        ASSERT_EQ(report.skips.size(), 1u);
        EXPECT_EQ(report.skips[0].entityId, "guard");
        EXPECT_NE(report.skips[0].message.find("names the entity '" + id + "'"), std::string::npos)
            << report.skips[0].message;
        EXPECT_EQ(report.DroppedCount(), 0u) << "a save keeps the line";
        const std::string saved = Save(world, "main.scene");
        EXPECT_NE(saved.find("NavigationAgent.Surface = \"" + id + "\"\n"), std::string::npos) << saved;
        ECS::World opened;
        Open(opened, "main.scene");
        EXPECT_EQ(Save(opened, "main.scene"), saved);
    }
};

// The object of `world` with the tag `id`, also one that is switched off.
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

void SwitchVillage(ECS::World& world, bool on)
{
    ECS::Entity(&world, FindTagged(world, "village")).SetEnabled(on);
}

// "<id> on", "<id> off" or "<id> missing" for each of the objects.
std::vector<std::string> StatesOf(ECS::World& world, std::initializer_list<std::string_view> ids)
{
    std::vector<std::string> states;
    for (const std::string_view id : ids)
    {
        const ECS::EntityHandle entity = FindTagged(world, id);
        const bool isOn = entity.IsValid() && ECS::Entity(&world, entity).IsEnabledInHierarchy();
        states.push_back(std::string(id) + (!entity.IsValid() ? " missing" : isOn ? " on" : " off"));
    }
    return states;
}

std::size_t CountLinesWith(std::string_view text, std::string_view wanted)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(wanted); at != std::string_view::npos; at = text.find(wanted, at + 1))
        ++count;
    return count;
}

constexpr std::string_view kGate = "[entity id=\"gate\"]\nName.value = \"Gate\"\n";
constexpr std::string_view kGuard = "[entity id=\"guard\"]\nName.value = \"Guard\"\n";

// A guard whose field names `id`.
std::string GuardOn(std::string_view id)
{
    return std::string(kGuard) + "NavigationAgent.Surface = \"" + std::string(id) + "\"\n";
}

// An arrow one meter above its parent.
std::string Arrow(std::string_view parent)
{
    return "[entity id=\"arrow\" parent=\"" + std::string(parent) +
           "\"]\nName.value = \"Arrow\"\nTransform.position = (0, 1, 0)\n";
}

// The ids of the entities at the top of the Hierarchy, in its order.
std::vector<std::string> RootsInHierarchyOrder(ECS::World& world)
{
    std::vector<ECS::EntityHandle> roots;
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::SceneEntityTag&)
        {
            if (!Components::LiveParentOf(world, entity).IsValid())
                roots.push_back(entity);
        });
    std::sort(roots.begin(), roots.end(), [&world](ECS::EntityHandle a, ECS::EntityHandle b)
              { return Components::PrecedesAmongSiblings(world, a, b); });
    std::vector<std::string> ids;
    for (const ECS::EntityHandle root : roots)
        ids.emplace_back(world.GetComponent<Components::SceneEntityTag>(root)->View());
    return ids;
}

// The tag of the parent of the object with the tag `id`; "nothing" for an object at the top.
std::string ParentIdOf(ECS::World& world, std::string_view id)
{
    const auto* parent = world.GetComponent<Components::Parent>(FindTagged(world, id));
    const auto* above = parent ? world.GetComponent<Components::SceneEntityTag>(parent->Entity) : nullptr;
    return above ? std::string(above->View()) : "nothing";
}

} // namespace

TEST_F(SubsceneLinks, AFieldThatNamesAnObjectOfASubsceneKeepsIt)
{
    WriteMainWithVillage(kGuard, kWall);
    ExpectTheLinkStays("Wall");
}

// The second wall has the same path up to its last character.
TEST_F(SubsceneLinks, AFieldThatNamesAnObjectWithALongPathKeepsIt)
{
    const std::string id(80, 'w');
    WriteMainWithVillage(kGuard, "[entity id=\"" + id + "1\"]\nName.value = \"Fence\"\n[entity id=\"" + id +
                                     "2\"]\nName.value = \"Wall\"\n");
    ExpectTheLinkStays("Wall");
}

// The start of a path is no name of an object, and no hash of it is one. A save keeps both, and the row names the program
// that finds the path.
TEST_F(SubsceneLinks, AFieldWithTheStartOrAHashOfALongPathIsEmptyAndReported)
{
    const std::string wall(80, 'w');
    for (const std::string& name : {("village." + wall).substr(0, 63), "3f9a1c77e02b5d41~" + wall})
    {
        SCOPED_TRACE(name);
        WriteMainWithVillage(GuardOn(name), "[entity id=\"" + wall + "\"]\nName.value = \"Wall\"\n");
        ExpectAnEmptyFieldAndItsRow(name);
        ECS::World world;
        const Scene::SceneDegradation report = Open(world, "main.scene");
        ASSERT_EQ(report.skips.size(), 1u);
        EXPECT_NE(report.skips[0].message.find("run convert_project.py on the project"), std::string::npos)
            << report.skips[0].message;
    }
}

TEST_F(SubsceneLinks, AFieldFindsAPartWithALongPathInASubsceneOfASubscene)
{
    const std::string crate(40, 'c');
    Write("house.scene", "[scene name=\"House\" version=1]\n" + CrateWithALid(crate, "lid"));
    Write("village.scene", "[scene name=\"Village\" version=1]\n[resource id=\"h\" path=\"house.scene\"]\n" +
                               GuardOn("house." + crate + ".lid") + "[subscene id=\"house\" source=\"h\"]\n");
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n"
                        "[subscene id=\"northern_fishing_village\" source=\"v\"]\n");
    ECS::World world;
    for (const char* file : {"village.scene", "main.scene"})
    {
        SCOPED_TRACE(file);
        EXPECT_TRUE(Open(world, file).skips.empty());
        EXPECT_EQ(SurfaceOf(world, "Guard"), "Lid");
    }
}

// The scene main holds town, and town holds house. Each file names an object of the house: main by the path from main,
// town by the path from town.
TEST_F(SubsceneLinks, AFieldFindsAnObjectOfASubsceneInASubscene)
{
    Write("house.scene", "[scene name=\"House\" version=1]\n[entity id=\"bed\"]\nName.value = \"Bed\"\n"
                         "[entity id=\"rug\"]\nName.value = \"Rug\"\n");
    Write("village.scene", "[scene name=\"Village\" version=1]\n[resource id=\"h\" path=\"house.scene\"]\n"
                           "[entity id=\"owner\"]\nName.value = \"Owner\"\n"
                           "NavigationAgent.Surface = \"house.bed\"\n[subscene id=\"house\" source=\"h\"]\n");
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n" +
                            GuardOn("village.house.rug") + "[subscene id=\"village\" source=\"v\"]\n");
    for (const char* file : {"village.scene", "main.scene"})
    {
        SCOPED_TRACE(file);
        ECS::World world;
        EXPECT_TRUE(Open(world, file).skips.empty());
        EXPECT_EQ(SurfaceOf(world, "Owner"), "Bed");
        if (std::string_view(file) == "main.scene")
            EXPECT_EQ(SurfaceOf(world, "Guard"), "Rug");
    }
}

// Each of two open scenes has a subscene "village", with another wall in it.
TEST_F(SubsceneLinks, AFieldFindsTheObjectOfItsOwnSceneWhenTwoScenesHaveSubscenesWithOneId)
{
    WriteMainWithVillage(GuardOn("village.wall"), kWall);
    Write("hamlet.scene", "[scene name=\"Hamlet\" version=1]\n[entity id=\"wall\"]\nName.value = \"Fence\"\n");
    Write("other.scene", "[scene name=\"Other\" version=1]\n[resource id=\"h\" path=\"hamlet.scene\"]\n"
                         "[entity id=\"scout\"]\nName.value = \"Scout\"\nNavigationAgent.Surface = \"village.wall\"\n"
                         "[subscene id=\"village\" source=\"h\"]\n");
    ECS::World world;
    EXPECT_TRUE(Open(world, "main.scene").skips.empty());
    EXPECT_TRUE(Open(world, "other.scene", false).skips.empty());
    EXPECT_EQ(SurfaceOf(world, "Guard"), "Wall");
    EXPECT_EQ(SurfaceOf(world, "Scout"), "Fence");
}

// A list has an object of the scene, one of the subscene and one that is nowhere. The agent of the same guard names the
// wall too. The row of the list names only the id that finds nothing.
TEST_F(SubsceneLinks, EachEntryOfAListFindsItsObject)
{
    EnsureRegistered<PatrolProbe>("PatrolProbe");
    WriteMainWithVillage(GuardOn("village.wall") +
                             "PatrolProbe.Stops = [\"guard\", \"village.wall\", \"gone\"]\n",
                         kWall);
    ECS::World world;
    const Scene::SceneDegradation report = Open(world, "main.scene");
    EXPECT_EQ(SurfaceOf(world, "Guard"), "Wall");
    const auto* patrol = world.GetComponent<PatrolProbe>(FindNamed(world, "Guard"));
    ASSERT_NE(patrol, nullptr);
    EXPECT_EQ(NameOf(world, patrol->Stops[0]), "Guard");
    EXPECT_EQ(NameOf(world, patrol->Stops[1]), "Wall");
    EXPECT_EQ(NameOf(world, patrol->Stops[2]), "nothing");
    ASSERT_EQ(report.skips.size(), 1u);
    EXPECT_EQ(report.skips[0].field, "Stops");
    EXPECT_NE(report.skips[0].message.find("names the entity 'gone'"), std::string::npos) << report.skips[0].message;
}

// The scene comes before its subscenes, so its camera draws, also when the subscene has a prefab. A line that names an
// object of the subscene changes nothing in that.
TEST_F(SubsceneLinks, ALinkIntoASubsceneChangesNoOrderOfTheObjects)
{
    const std::string camera = "Camera.worldDrawingPaused = false\n";
    Write("drone.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Drone\"\n" + camera);
    Write("village.scene", "[scene name=\"Village\" version=1]\n[resource id=\"d\" path=\"drone.prefab\"]\n" +
                               std::string(kWall) + camera + "[prefab id=\"drone\" source=\"d\"]\n");
    for (const char* surface : {"", "village.wall"})
    {
        Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n" +
                                GuardOn(surface) + camera + "[subscene id=\"village\" source=\"v\"]\n");
        ECS::World world;
        EXPECT_TRUE(Open(world, "main.scene").skips.empty());
        for (const char* next : {"Guard", "Wall", "Drone"})
        {
            EXPECT_EQ(NameOfTheCameraThatDraws(world), next);
            ASSERT_TRUE(world.SetComponentEnabledImmediate(
                FindNamed(world, next), ECS::GetComponentTypeId<Components::Camera>(), false));
        }
        EXPECT_EQ(NameOfTheCameraThatDraws(world), "nothing");
        EXPECT_LT(FindNamed(world, "Guard").Index, FindNamed(world, "Wall").Index);
        EXPECT_LT(FindNamed(world, "Wall").Index, FindNamed(world, "Drone").Index);
    }
}

// A subscene with no place in its section stands behind everything else that its parent holds, also behind an object
// that stands lower than the last one in the file.
TEST_F(SubsceneLinks, ASubsceneStandsLastAfterALoad)
{
    const std::string camera = "Camera.worldDrawingPaused = false\n";
    Write("village.scene", "[scene name=\"Village\" version=1]\n" + std::string(kWall) + camera);
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n"
                        "[entity id=\"low\"]\nName.value = \"Low\"\nHierarchyOrder.order = 20\n" + camera +
                            "[entity id=\"high\"]\nName.value = \"High\"\nHierarchyOrder.order = 10\n"
                            "[subscene id=\"village\" source=\"v\"]\n");
    ECS::World world;
    EXPECT_TRUE(Open(world, "main.scene").skips.empty());
    const ECS::EntityHandle wall = FindNamed(world, "Wall");
    ASSERT_TRUE(wall.IsValid());
    EXPECT_TRUE(Components::PrecedesInHierarchy(world, FindNamed(world, "High"), FindNamed(world, "Low")));
    EXPECT_TRUE(Components::PrecedesInHierarchy(world, FindNamed(world, "Low"), wall));
    EXPECT_EQ(NameOfTheCameraThatDraws(world), "Low");
}

// A person reads the report from the top: the objects of the scene, its instances, then the subscenes. A line that
// finds its object in the subscene has no row, and each other line of its component has the row that it had. The radius
// is the default, which a save leaves out without a loss, so it has none.
TEST_F(SubsceneLinks, ALinkIntoASubsceneTakesOnlyItsOwnRowOutOfTheReport)
{
    const std::string badLine = "NavigationAgent.Speed = fast\n";
    Write("crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\nNavigationAgent\n"
                          "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n" + badLine);
    WriteMainWithVillage("[resource id=\"c\" path=\"crate.prefab\"]\n[prefab id=\"crate\" source=\"c\"]\n" +
                             badLine + "NavigationAgent.Surface = \"village.wall\"\n" + GuardOn("village.wall") +
                             badLine + "NavigationAgent.Radius = 0.5\n",
                         std::string(kWall) + badLine);
    ECS::World world;
    std::vector<std::string> rows;
    for (const Scene::SceneDegradation::Skip& skip : Open(world, "main.scene").skips)
        rows.push_back(skip.entityId + " " + skip.field);
    EXPECT_EQ(rows, (std::vector<std::string>{"guard Speed", "crate.lid Speed", "crate Speed", "village.wall Speed"}));
    EXPECT_EQ(SurfaceOf(world, "Guard"), "Wall");
    EXPECT_EQ(SurfaceOf(world, "Crate"), "Wall");
}

// The line of `Shade` has no row, because a load of the save gives the same default value.
TEST_F(SubsceneLinks, ALineThatIsRefusedOnlyWithTheNamedObjectHasItsRow)
{
    static const bool registered = []
    {
        Scene::SceneSchemaRegistry::Register(std::make_unique<ShelfProbeSchema>());
        return true;
    }();
    ASSERT_TRUE(registered);
    const std::string badLine = "NavigationAgent.Speed = fast\n";
    WriteMainWithVillage("[entity id=\"shelf\"]\nShelfProbe.Wall = \"village.wall\"\n"
                         "ShelfProbe.Shade = 0\nShelfProbe.Load = 40\n" +
                             std::string(kGuard) + badLine,
                         std::string(kWall) + badLine);
    ECS::World world;
    std::vector<std::string> rows;
    for (const Scene::SceneDegradation::Skip& skip : Open(world, "main.scene").skips)
        rows.push_back(skip.entityId + " " + skip.field);
    EXPECT_EQ(rows, (std::vector<std::string>{"guard Speed", "shelf Load", "village.wall Speed"}));
}

// The switch in the Hierarchy is the switch of the file. The objects of a village that is switched off are in the
// world, so a link finds its object, and the village comes on without a new load. They are off when the load ends,
// before a system runs.
TEST_F(SubsceneLinks, ASubsceneThatIsSwitchedOffLoadsItsObjectsSwitchedOff)
{
    WriteMainWithVillage(GuardOn("village.wall") +
                             "[entity id=\"sky\"]\nName.value = \"Sky\"\nSkyEnvironment.SunLight = \"village.wall\"\n",
                         CrateWithALid("crate", "lid") + std::string(kWall));
    ECS::World world;
    EXPECT_TRUE(Open(world, "main.scene").skips.empty());
    SwitchVillage(world, false);
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "enabled = false"), 1u) << saved;

    ECS::World off;
    EXPECT_TRUE(Open(off, "main.scene").skips.empty());
    const auto states = [&off]
    { return StatesOf(off, {"guard", "village", "village.wall", "village.crate", "village.crate.lid"}); };
    EXPECT_EQ(states(), (std::vector<std::string>{"guard on", "village off", "village.wall off", "village.crate off",
                                                  "village.crate.lid off"}));
    EXPECT_EQ(SurfaceOf(off, "Guard"), "Wall");
    const auto* sky = off.GetComponent<Components::SkyEnvironment>(FindNamed(off, "Sky"));
    ASSERT_NE(sky, nullptr);
    EXPECT_EQ(NameOf(off, sky->SunLight), "Wall");
    EXPECT_EQ(Save(off, "main.scene"), saved);

    SwitchVillage(off, true);
    ECS::DisabledInHierarchySystem{}.Update(off, 0.0f);
    EXPECT_EQ(states(), (std::vector<std::string>{"guard on", "village on", "village.wall on", "village.crate on",
                                                  "village.crate.lid on"}));
    EXPECT_EQ(CountLinesWith(Save(off, "main.scene"), "enabled = false"), 0u);
}

// The switch of the house is a line of the village's file, so the village stays on. The house can lose its file too.
TEST_F(SubsceneLinks, ASubsceneThatIsSwitchedOffInsideAnotherOneIsOffAlone)
{
    Write("house.scene", "[scene name=\"House\" version=1]\n[entity id=\"bed\"]\nName.value = \"Bed\"\n");
    WriteMainWithVillage(GuardOn("village.house.bed"), "[resource id=\"h\" path=\"house.scene\"]\n" +
                                                           std::string(kWall) +
                                                           "[subscene id=\"house\" source=\"h\"]\nenabled = false\n");
    ECS::World world;
    EXPECT_TRUE(Open(world, "main.scene").skips.empty());
    EXPECT_EQ(StatesOf(world, {"village", "village.wall", "village.house", "village.house.bed"}),
              (std::vector<std::string>{"village on", "village.wall on", "village.house off",
                                        "village.house.bed off"}));
    EXPECT_EQ(SurfaceOf(world, "Guard"), "Bed");
    const std::string saved = Save(world, "main.scene");

    ASSERT_TRUE(std::filesystem::remove(m_Directory.Path() / "house.scene"));
    ECS::World without;
    const Scene::SceneDegradation report = Open(without, "main.scene");
    EXPECT_EQ(StatesOf(without, {"village", "village.wall", "village.house", "village.house.bed"}),
              (std::vector<std::string>{"village on", "village.wall on", "village.house off",
                                        "village.house.bed missing"}));
    ASSERT_EQ(report.skips.size(), 2u);
    EXPECT_EQ(report.skips[1].entityId, "village.house");
    EXPECT_EQ(report.skips[1].file, m_Directory.Path() / "village.scene");
    EXPECT_EQ(Save(without, "main.scene"), saved);
}

// The file of the village, or a file that it names, is gone or damaged. The scene opens without the objects of the
// village and says why in one row. A save changes no byte. The switch of the empty village can change, and the scene
// still opens. The repaired village has its objects again.
TEST_F(SubsceneLinks, AFaultInASubsceneLeavesItEmptyAndTheSceneOpens)
{
    const std::filesystem::path village = m_Directory.Path() / "village.scene";
    const std::string header = "[scene name=\"Village\" version=1]\n";
    struct Fault
    {
        const char* Name;
        std::function<bool()> Make;
        std::string Reason;
    };
    const Fault faults[] = {
        {"the file is gone", [&] { return std::filesystem::remove(village); }, "Subscene file not found at "},
        {"the file does not parse",
         [&]
         {
             Write("village.scene", "<<<<<<< HEAD\n" + header);
             return true;
         },
         "village.scene:1: Content before header at line 1"},
    };
    for (const Fault& fault : faults)
    {
        for (const bool isOn : {false, true})
        {
            SCOPED_TRACE(std::string(fault.Name) + (isOn ? ", switched on" : ", switched off"));
            WriteMainWithVillage(GuardOn("village.wall"), kWall);
            ECS::World whole;
            Open(whole, "main.scene");
            SwitchVillage(whole, isOn);
            const std::string saved = Save(whole, "main.scene");
            ASSERT_TRUE(fault.Make());

            ECS::World world;
            const Scene::SceneDegradation report = Open(world, "main.scene");
            EXPECT_EQ(world.GetEntityCount(), 2u) << "the guard and the village";
            EXPECT_EQ(StatesOf(world, {"village"}).front(), isOn ? "village on" : "village off");
            ASSERT_EQ(report.skips.size(), 2u);
            EXPECT_EQ(report.skips[0].entityId, "guard") << "the row of its link";
            const Scene::SceneDegradation::Skip& row = report.skips[1];
            EXPECT_EQ(row.kind, Scene::SceneDegradation::SkipKind::LostFile);
            EXPECT_EQ(row.entityId, "village");
            EXPECT_EQ(row.file, m_Directory.Path() / "main.scene");
            EXPECT_EQ(static_cast<std::size_t>(row.line),
                      1 + CountLinesWith(saved.substr(0, saved.find("[subscene ")), "\n"));
            EXPECT_NE(row.message.find(fault.Reason), std::string::npos) << row.message;
            EXPECT_EQ(report.DroppedCount(), 0u) << "a save keeps each line, so the autosave goes on";
            EXPECT_EQ(Scene::OutstandingSkipCount(world, report), 2u);
            EXPECT_EQ(Save(world, "main.scene"), saved);
            SwitchVillage(world, !isOn);
            EXPECT_NE(Save(world, "main.scene"), saved);
            ECS::World switched;
            EXPECT_EQ(Open(switched, "main.scene").skips.size(), 2u);
            EXPECT_EQ(StatesOf(switched, {"village"}).front(), isOn ? "village off" : "village on");
            world.DestroyEntityImmediate(FindTagged(world, "village"));
            EXPECT_FALSE(Scene::SkipIsOutstanding(world, row));

            Write("village.scene", header + std::string(kWall));
            ECS::World repaired;
            EXPECT_TRUE(Open(repaired, "main.scene").skips.empty());
            EXPECT_EQ(SurfaceOf(repaired, "Guard"), "Wall");
        }
    }
}

// The fault is in one file, and each place that lost it has its row: a subscene, or the instance in each subscene. A
// save of the scene writes the section of the subscene, and does not write the file that has the section of the
// instance.
TEST_F(SubsceneLinks, EachPlaceThatLostItsFileHasItsRow)
{
    const std::string header = "[scene name=\"Village\" version=1]\n";
    const std::string crate =
        header + "[resource id=\"c\" path=\"crate.prefab\"]\n[prefab id=\"crate\" source=\"c\"]\n";
    Write("crate.prefab", "[prefab version=1]\n[resource id=\"l\" path=\"gone.prefab\"]\n[entity id=\"root\"]\n"
                          "[prefab id=\"lid\" source=\"l\" parent=\"root\"]\n");
    const struct
    {
        const char* Name;
        std::string Village;
        const char* Reason;
        const char* Lost; // below each subscene
        std::size_t Entities;
    } cases[] = {
        {"the subscene does not parse", "<<<<<<< HEAD\n" + header, "Content before header", "", 3},
        {"its prefab is gone",
         header + "[resource id=\"c\" path=\"gone.prefab\"]\n[prefab id=\"crate\" source=\"c\"]\n",
         "Prefab file not found at ", ".crate", 6},
        {"its prefab places one that is gone", crate, "Prefab file not found at ", ".crate", 6},
    };
    for (const auto& fault : cases)
    {
        SCOPED_TRACE(fault.Name);
        Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n"
                            "[subscene id=\"first\" source=\"v\"]\nenabled = false\n"
                            "[subscene id=\"second\" source=\"v\"]\n[subscene id=\"third\" source=\"v\"]\n");
        Write("village.scene", fault.Village);
        ECS::World world;
        using SaveEffect = Scene::SceneDegradation::SaveEffect;
        const SaveEffect effect = *fault.Lost ? SaveEffect::LeavesInItsFile : SaveEffect::WritesBack;
        std::vector<std::string> rows;
        for (const Scene::SceneDegradation::Skip& skip : Open(world, "main.scene").skips)
        {
            rows.push_back(skip.entityId);
            EXPECT_EQ(skip.GetSaveEffect(), effect);
            EXPECT_EQ(skip.kind, Scene::SceneDegradation::SkipKind::LostFile);
            EXPECT_NE(skip.message.find(fault.Reason), std::string::npos) << skip.message;
        }
        std::vector<std::string> lost;
        for (const char* subscene : {"first", "second", "third"})
            lost.push_back(std::string(subscene) + fault.Lost);
        EXPECT_EQ(rows, lost);
        EXPECT_EQ(world.GetEntityCount(), fault.Entities);
    }
}

// The village places the house, which places the village again, and the village places the scene too. Only the section
// that closes a loop has no objects.
TEST_F(SubsceneLinks, OnlyTheSectionThatClosesALoopOfFilesIsEmpty)
{
    Write("house.scene", "[scene name=\"House\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n"
                         "[entity id=\"bed\"]\nName.value = \"Bed\"\n[subscene id=\"view\" source=\"v\"]\n");
    WriteMainWithVillage(GuardOn("village.house.bed"),
                         "[resource id=\"h\" path=\"house.scene\"]\n[resource id=\"m\" path=\"main.scene\"]\n"
                         "[subscene id=\"house\" source=\"h\"]\n[subscene id=\"map\" source=\"m\"]\n");
    ECS::World world;
    const Scene::SceneDegradation report = Open(world, "main.scene");
    EXPECT_EQ(SurfaceOf(world, "Guard"), "Bed");
    ASSERT_EQ(report.skips.size(), 2u);
    const Scene::SceneDegradation::Skip& view = report.skips[0];
    EXPECT_EQ(view.entityId, "village.house.view");
    EXPECT_NE(view.message.find("house.scene:5: Scene cycle: village.scene places house.scene places village.scene."),
              std::string::npos)
        << view.message;
    const Scene::SceneDegradation::Skip& map = report.skips[1];
    EXPECT_EQ(map.entityId, "village.map");
    EXPECT_NE(map.message.find("village.scene:5: Scene cycle: main.scene places village.scene places main.scene."),
              std::string::npos)
        << map.message;
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "[subscene "), 1u) << saved;
}

// Each link of the file that the editor wrote names an object. Another program changes ids in the file. A save without a
// change is equal to the file, byte by byte, with one link of a component, with both and with its only line.
TEST_F(SubsceneLinks, ASaveWithoutAChangeKeepsEachLinkThatNamesNoObject)
{
    EnsureRegistered<RouteProbe>("RouteProbe");
    Write("main.scene", "[scene name=\"Main\" version=1]\n" + std::string(kGate) + std::string(kWall) +
                            "[entity id=\"route\"]\nName.value = \"Route\"\nRouteProbe.From = \"gate\"\n"
                            "RouteProbe.Speed = 2\nRouteProbe.To = \"wall\"\n" +
                            GuardOn("gate") + "[entity id=\"sky\"]\nSkyEnvironment.SunLight = \"gate\"\n");
    std::string text;
    {
        ECS::World world;
        EXPECT_TRUE(Open(world, "main.scene").skips.empty());
        text = Save(world, "main.scene");
    }
    std::size_t rows = 0;
    for (const std::string line : {"RouteProbe.To = \"wall\"", "RouteProbe.From = \"gate\"",
                                   "NavigationAgent.Surface = \"gate\"", "SkyEnvironment.SunLight = \"gate\""})
    {
        SCOPED_TRACE(line);
        const std::size_t at = text.find(line);
        ASSERT_NE(at, std::string::npos) << text;
        text.insert(at + line.find('"') + 1, "gone.");
        Write("main.scene", text);
        ECS::World world;
        const Scene::SceneDegradation report = Open(world, "main.scene");
        EXPECT_EQ(report.skips.size(), ++rows);
        EXPECT_EQ(report.DroppedCount(), 0u);
        EXPECT_EQ(Scene::OutstandingSkipCount(world, report), rows);
        EXPECT_EQ(Save(world, "main.scene"), text);
        EXPECT_EQ(Save(world, "main.scene"), text) << "the second save";
    }
}

// The person deletes the gate. The guard on it has an empty field, as in each other scene, and nothing old comes back.
// The link of the scout, which never found its object, stays.
TEST_F(SubsceneLinks, ALinkToADeletedObjectIsNotInTheSave)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n" + std::string(kGate) + GuardOn("gate") +
                            "[entity id=\"scout\"]\nNavigationAgent.Surface = \"gone\"\n");
    ECS::World world;
    EXPECT_EQ(Open(world, "main.scene").skips.size(), 1u);
    world.DestroyEntityImmediate(FindNamed(world, "Gate"));
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "NavigationAgent.Surface = "), 1u) << saved;
    EXPECT_EQ(CountLinesWith(saved, "NavigationAgent.Surface = \"gone\""), 1u) << saved;
}

// An object with the name of the missing one gets another id, so the link does not go to an object that nobody chose.
// Neither does the link to an object of a subscene that is not there go to a new subscene. The link can stand in a list,
// or in a component that no module has now.
TEST_F(SubsceneLinks, ANewObjectDoesNotGetTheIdOfAKeptLink)
{
    EnsureRegistered<PatrolProbe>("PatrolProbe");
    for (const std::string link : {"NavigationAgent.Surface = \"tower\"", "NavigationAgent.Surface = \"tower.door\"",
                                   "PatrolProbe.Stops = [\"guard\", \"tower\", \"tower\"]",
                                   "LeverOfNoModule.Target = \"tower\""})
    {
        SCOPED_TRACE(link);
        Write("main.scene",
              "[scene name=\"Main\" version=1]\n[entity id=\"guard\"]\nName.value = \"Guard\"\n" + link + "\n");
        ECS::World world;
        Open(world, "main.scene");
        world.AddComponentImmediate(world.CreateEntity(), Components::Name("Tower"));
        const std::string saved = Save(world, "main.scene");
        EXPECT_EQ(CountLinesWith(saved, "[entity id=\"tower\""), 0u) << saved;
        EXPECT_EQ(CountLinesWith(saved, "Name.value = \"Tower\""), 1u) << saved;
        EXPECT_EQ(CountLinesWith(saved, link), 1u) << saved;
    }
}

// In the scene of the original, the id means the same for the copy.
TEST_F(SubsceneLinks, ACopyInTheSceneHasTheKeptLinkToo)
{
    Write("main.scene", "[scene name=\"Main\" version=1]\n" + GuardOn("gone"));
    ECS::World world;
    Open(world, "main.scene");
    const ECS::EntityHandle guard = FindNamed(world, "Guard");
    const std::string name = "Second guard";
    ASSERT_EQ(Scene::CopyEntitySubtrees(world, {&guard, 1}, {&name, 1}).size(), 1u);
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "NavigationAgent.Surface = \"gone\""), 2u) << saved;
}

// The person removes the subscene and places another one, which gets the same id and has an object with the same id.
// Nobody chose that object, so the link does not go to it.
TEST_F(SubsceneLinks, ASubsceneThatIsRemovedTakesItsKeptLinksWithIt)
{
    WriteMainWithVillage(GuardOn("village.wall"), kGate);
    ECS::World world;
    const Scene::SceneDegradation report = Open(world, "main.scene");
    EXPECT_EQ(Scene::OutstandingSkipCount(world, report), 1u);
    const ECS::EntityHandle village = FindTagged(world, "village");
    const auto placed = *world.GetComponent<Components::SceneSubsceneInstance>(village);
    world.DestroyEntityImmediate(FindNamed(world, "Gate"));
    world.DestroyEntityImmediatePreserveHandle(village);
    EXPECT_EQ(Scene::OutstandingSkipCount(world, report), 0u);

    const ECS::EntityHandle other = world.CreateEntity();
    world.AddComponentImmediate(other, Components::MakeSceneEntityTag("village"));
    world.AddComponentImmediate(other, placed);
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "[subscene id=\"village\""), 1u) << saved;
    EXPECT_EQ(CountLinesWith(saved, "NavigationAgent.Surface"), 0u) << saved;

    // An undo of both steps brings the subscene back with its handle, and the link with it.
    world.DestroyEntityImmediate(other);
    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(village));
    world.AddComponentImmediate(village, Components::MakeSceneEntityTag("village"));
    world.AddComponentImmediate(village, placed);
    EXPECT_EQ(Scene::OutstandingSkipCount(world, report), 1u);
    const std::string undone = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(undone, "NavigationAgent.Surface = \"village.wall\""), 1u) << undone;
}

TEST_F(SubsceneLinks, AFieldThatAPersonSetsHasNoKeptLinkInTheSave)
{
    WriteMainWithVillage(GuardOn("village.wall"), kGate);
    ECS::World world;
    Open(world, "main.scene");
    const ECS::EntityHandle guard = FindNamed(world, "Guard");
    world.GetComponentForWrite<Components::NavigationAgent>(guard)->Surface = FindNamed(world, "Gate");
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "NavigationAgent.Surface = \"village.gate\""), 1u) << saved;
    EXPECT_EQ(CountLinesWith(saved, "NavigationAgent.Surface"), 1u) << saved;
}

// A person pastes the guard and its village into a scene that has a subscene "village" with a wall of its own. The save
// gives the pasted village another id. The kept link stays with its own subscene, also in a copy of the guard.
TEST_F(SubsceneLinks, AKeptLinkFollowsItsSubsceneToANewId)
{
    WriteMainWithVillage(GuardOn("village.wall"), kGate);
    Write("fort.scene", "[scene name=\"Fort\" version=1]\n[entity id=\"wall\"]\nName.value = \"Fort wall\"\n");
    Write("both.scene", "[scene name=\"Both\" version=1]\n[resource id=\"f\" path=\"fort.scene\"]\n"
                        "[subscene id=\"village\" source=\"f\"]\n");
    ECS::World source;
    Open(source, "main.scene");
    const ECS::EntityHandle copied[] = {FindNamed(source, "Guard"), FindTagged(source, "village")};
    ECS::ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(copied, plan));
    ECS::World world;
    Open(world, "both.scene");
    ECS::EntityRemap remap;
    ASSERT_EQ(world.CreateBatchFromWorld(source, plan, remap), ECS::CloneResult::Created);
    const ECS::EntityHandle copy = world.CloneEntityBytes(FindNamed(world, "Guard"));
    *world.GetComponentForWrite<Components::Name>(copy) = Components::Name("Second guard");
    const std::string saved = Save(world, "both.scene");
    EXPECT_EQ(Save(world, "both.scene"), saved);

    Write("village.scene", "[scene name=\"Village\" version=1]\n" + std::string(kWall));
    ECS::World opened;
    EXPECT_TRUE(Open(opened, "both.scene").skips.empty()) << saved;
    EXPECT_EQ(SurfaceOf(opened, "Guard"), "Wall") << saved;
    EXPECT_EQ(SurfaceOf(opened, "Second guard"), "Wall") << saved;
}

// The guard and its village are copied in one step. The copy of the guard keeps the link, now into the second village,
// so there is nothing to warn of.
TEST_F(SubsceneLinks, AKeptLinkOfACopyGoesToTheCopyOfItsSubscene)
{
    WriteMainWithVillage(GuardOn("village.wall"), kGate);
    ECS::World world;
    Open(world, "main.scene");
    std::vector<std::string> warnings;
    {
        const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        const std::array originals{FindNamed(world, "Guard"), FindTagged(world, "village")};
        const std::array<std::string, 2> names{"Second guard", ""};
        ASSERT_EQ(Scene::CopyEntitySubtrees(world, originals, names).size(), 2u);
        Logger::Log::Flush();
    }
    EXPECT_TRUE(warnings.empty()) << warnings.front();
    const std::string saved = Save(world, "main.scene");

    Write("village.scene", "[scene name=\"Village\" version=1]\n" + std::string(kWall));
    ECS::World opened;
    EXPECT_TRUE(Open(opened, "main.scene").skips.empty()) << saved;
    const auto* agent = opened.GetComponent<Components::NavigationAgent>(FindNamed(opened, "Second guard"));
    ASSERT_NE(agent, nullptr) << saved;
    const ECS::EntityHandle secondWall = FindTagged(opened, "village_2.wall");
    ASSERT_TRUE(secondWall.IsValid()) << saved;
    EXPECT_EQ(agent->Surface, secondWall) << saved;
}

// The other scene has a subscene "village" with a wall of its own. The copy there has no link, as a field that names an
// object outside of the copied ones is empty in each copy into another world.
TEST_F(SubsceneLinks, ACopyIntoAnotherSceneHasNoKeptLink)
{
    WriteMainWithVillage(GuardOn("village.wall"), kGate);
    ECS::World world;
    Open(world, "main.scene");
    const ECS::EntityHandle guard = FindNamed(world, "Guard");
    ECS::ClonePlan plan;
    ASSERT_TRUE(world.PlanClone(std::span(&guard, 1), plan));

    WriteMainWithVillage("", kWall);
    ECS::World other;
    Open(other, "main.scene");
    ECS::EntityRemap remap;
    ASSERT_EQ(other.CreateBatchFromWorld(world, plan, remap), ECS::CloneResult::Created);
    const std::string saved = Save(other, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "Name.value = \"Guard\""), 1u) << saved;
    EXPECT_EQ(CountLinesWith(saved, "NavigationAgent.Surface"), 0u) << saved;
}

// A thing of the scene can be under an object of the subscene, under a part of a prefab in it, and directly under the
// subscene. It keeps its parent and its place through each save, and so does a copy of it. The path
// of the beam is longer than most.
TEST_F(SubsceneLinks, AnObjectUnderAnObjectOfASubsceneKeepsItsParent)
{
    const std::string crate = CrateWithALid("crate", "lid");
    const std::string beam(60, 'b');
    WriteMainWithVillage("[resource id=\"c\" path=\"crate.prefab\"]\n" + Arrow("village.wall") +
                             "[entity id=\"feather\" parent=\"village.crate.lid\"]\n"
                             "[entity id=\"nail\" parent=\"village." +
                             beam +
                             "\"]\n"
                             "[entity id=\"flag\" parent=\"village\"]\n"
                             "[prefab id=\"box\" source=\"c\" parent=\"village.wall\"]\n",
                         crate + std::string(kWall) + "Transform.position = (0, 2, 0)\n[entity id=\"" + beam +
                             "\"]\n");
    ECS::World world;
    EXPECT_TRUE(Open(world, "main.scene").skips.empty());
    ASSERT_EQ(Scene::CopyEntitySubtrees(world, std::array{FindTagged(world, "arrow")}).size(), 1u);
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "parent=\"village.wall\"]"), 3u) << saved;
    EXPECT_EQ(CountLinesWith(saved, "[entity id=\"nail\" parent=\"village." + beam + "\"]"), 1u) << saved;

    ECS::World opened;
    EXPECT_TRUE(Open(opened, "main.scene").skips.empty()) << saved;
    EXPECT_EQ(ParentIdOf(opened, "arrow"), "village.wall");
    EXPECT_EQ(ParentIdOf(opened, "feather"), "village.crate.lid");
    EXPECT_EQ(ParentIdOf(opened, "flag"), "village");
    EXPECT_EQ(ParentIdOf(opened, "box"), "village.wall");
    EXPECT_DOUBLE_EQ(Components::ComputeWorldPose(opened, FindTagged(opened, "arrow")).Position.Y, 3.0);
    EXPECT_EQ(Save(opened, "main.scene"), saved);

    Write("empty.scene", "[scene name=\"Empty\" version=1]\n");
    ECS::World beside;
    Open(beside, "empty.scene");
    EXPECT_TRUE(Open(beside, "main.scene", false).skips.empty());
    EXPECT_EQ(ParentIdOf(beside, "import_1.arrow"), "import_1.village.wall");
}

// The wall is gone from the file of the village, and the hinge from the gate, a prefab. The place of the arrow is
// relative to the wall, so the arrow is switched off. The scene file keeps the parent, the place and the switch of the
// arrow, and the wall that comes back brings the arrow back.
TEST_F(SubsceneLinks, AnObjectWhoseParentIsGoneFromTheSubsceneIsOffAndKeepsItsParent)
{
    const std::string gatePrefab = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Gate\"\n";
    const std::string gatePrefabWithAHinge = gatePrefab + "[entity id=\"hinge\" parent=\"root\"]\n";
    const std::string gate = "[resource id=\"g\" path=\"gate.prefab\"]\n[prefab id=\"gate\" source=\"g\"]\n";
    Write("gate.prefab", gatePrefabWithAHinge);
    WriteMainWithVillage(Arrow("village.wall") + "[entity id=\"spare\" parent=\"village.wall\"]\n"
                                                 "Disabled.present = true\n"
                                                 "[entity id=\"feather\" parent=\"village.gate.hinge\"]\n",
                         std::string(kWall) + gate);
    ECS::World whole;
    EXPECT_TRUE(Open(whole, "main.scene").skips.empty());
    const std::string saved = Save(whole, "main.scene");

    Write("gate.prefab", gatePrefab);
    Write("village.scene", "[scene name=\"Village\" version=1]\n" + gate);
    ECS::World world;
    const Scene::SceneDegradation report = Open(world, "main.scene");
    ASSERT_EQ(report.skips.size(), 3u);
    for (const Scene::SceneDegradation::Skip& row : report.skips)
    {
        EXPECT_EQ(row.kind, Scene::SceneDegradation::SkipKind::LostParent);
        EXPECT_EQ(row.field, "parent");
        EXPECT_EQ(row.message, Scene::DescribeLostParent(world, row.entityHandle));
        EXPECT_FALSE(ECS::Entity(&world, row.entityHandle).IsEnabled()) << row.entityId;
    }
    EXPECT_NE(report.skips[0].message.find("no object \"village.wall\""), std::string::npos)
        << report.skips[0].message;
    EXPECT_EQ(report.DroppedCount(), 0u) << "a save keeps each line, so the autosave goes on";
    EXPECT_EQ(Scene::OutstandingSkipCount(world, report), 3u);
    EXPECT_EQ(ParentIdOf(world, "arrow"), "village");
    EXPECT_EQ(ParentIdOf(world, "feather"), "village.gate") << "the nearest object above that is there";
    EXPECT_EQ(Save(world, "main.scene"), saved);
    EXPECT_EQ(Save(world, "main.scene"), saved);

    std::filesystem::remove(m_Directory.Path() / "village.scene");
    ECS::World withoutVillage;
    EXPECT_EQ(Open(withoutVillage, "main.scene").skips.size(), 4u) << "the village has a row of its own";
    EXPECT_EQ(ParentIdOf(withoutVillage, "feather"), "village");
    EXPECT_EQ(Save(withoutVillage, "main.scene"), saved);

    Write("gate.prefab", gatePrefabWithAHinge);
    Write("village.scene", "[scene name=\"Village\" version=1]\n" + std::string(kWall) + gate);
    ECS::World repaired;
    EXPECT_TRUE(Open(repaired, "main.scene").skips.empty());
    EXPECT_EQ(ParentIdOf(repaired, "arrow"), "village.wall");
    EXPECT_TRUE(ECS::Entity(&repaired, FindTagged(repaired, "arrow")).IsEnabled());
    EXPECT_FALSE(ECS::Entity(&repaired, FindTagged(repaired, "spare")).IsEnabled());
    EXPECT_EQ(Save(repaired, "main.scene"), saved);
}

// A person takes the arrow whose wall is gone: a save then writes the parent, the place and the switch that the arrow
// has now. An undo gives the arrow its old bytes, and the file keeps the wall as the parent again.
TEST_F(SubsceneLinks, AnObjectThatAPersonTakesHasNoLostParentInTheSave)
{
    WriteMainWithVillage(Arrow("village.wall"), kWall);
    ECS::World whole;
    Open(whole, "main.scene");
    const std::string saved = Save(whole, "main.scene");
    Write("village.scene", "[scene name=\"Village\" version=1]\n" + std::string(kGate));
    ECS::World world;
    const Scene::SceneDegradation report = Open(world, "main.scene");
    const ECS::EntityHandle arrow = FindTagged(world, "arrow");
    const auto transform = *world.GetComponent<Components::Transform>(arrow);

    world.GetComponentForWrite<Components::Transform>(arrow)->Translate(1.0f, 0.0f, 0.0f);
    std::string taken = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(taken, "[entity id=\"arrow\" parent=\"village\"]"), 1u) << taken;
    EXPECT_EQ(CountLinesWith(taken, "Disabled.present = true"), 1u) << taken;
    EXPECT_EQ(Scene::OutstandingSkipCount(world, report), 0u);
    *world.GetComponentForWrite<Components::Transform>(arrow) = transform;
    EXPECT_EQ(Save(world, "main.scene"), saved);

    ECS::Entity(&world, arrow).SetEnabled(true);
    taken = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(taken, "[entity id=\"arrow\" parent=\"village\"]"), 1u) << taken;
    EXPECT_EQ(CountLinesWith(taken, "Disabled.present"), 0u) << taken;
    ECS::Entity(&world, arrow).SetEnabled(false);
    EXPECT_EQ(Save(world, "main.scene"), saved);

    world.AddComponentImmediate(arrow, Components::Parent{FindTagged(world, "village.gate")});
    taken = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(taken, "[entity id=\"arrow\" parent=\"village.gate\"]"), 1u) << taken;
    EXPECT_EQ(Scene::DescribeLostParent(world, arrow), "");
    world.AddComponentImmediate(arrow, Components::Parent{FindTagged(world, "village")});
    EXPECT_EQ(Save(world, "main.scene"), saved);
}

// The village numbers its own objects. The things of the scene under them come behind, with numbers that no save
// changes, and a move of the village does not change them.
TEST_F(SubsceneLinks, ThingsUnderObjectsOfASubsceneKeepTheirOrderThroughEachSave)
{
    WriteMainWithVillage("[entity id=\"second\" parent=\"village.wall\"]\nHierarchyOrder.order = 20\n"
                         "[entity id=\"first\" parent=\"village.wall\"]\nHierarchyOrder.order = 10\n"
                         "[entity id=\"lamp\"]\nHierarchyOrder.order = 10\n"
                         "[entity id=\"road\"]\nHierarchyOrder.order = 20\n",
                         std::string(kWall) + "[entity id=\"left\" parent=\"wall\"]\n[entity id=\"right\" parent=\"wall\"]\n");
    ECS::World world;
    Open(world, "main.scene");
    world.AddComponentImmediate(FindTagged(world, "village"), Components::HierarchyOrder{5}); // lamp 0, road 10
    const std::string saved = Save(world, "main.scene");
    EXPECT_LT(saved.find("id=\"first\""), saved.find("id=\"second\"")) << saved;
    const std::vector<std::string> roots{"lamp", "village", "road"};
    EXPECT_EQ(RootsInHierarchyOrder(world), roots) << "a save moves nothing in the Hierarchy panel";
    const auto villageStandsFirst = [](ECS::World& in)
    { return Components::PrecedesInHierarchy(in, FindTagged(in, "village.right"), FindTagged(in, "first")); };
    for (int round = 0; round < 2; ++round)
    {
        ECS::World opened;
        Open(opened, "main.scene");
        EXPECT_EQ(RootsInHierarchyOrder(opened), roots) << round;
        EXPECT_TRUE(villageStandsFirst(opened)) << "an object of the village follows a thing of the scene, " << round;
        EXPECT_EQ(Save(opened, "main.scene"), saved) << round;
    }

    ECS::World moved;
    Open(moved, "main.scene");
    moved.AddComponentImmediate(FindTagged(moved, "village"), Components::HierarchyOrder{100});
    const std::string savedAfterTheMove = Save(moved, "main.scene");
    for (const char* const id : {"first", "second"})
    {
        const std::string header = std::string("[entity id=\"") + id + "\"";
        const auto sectionIn = [&header](const std::string& text)
        {
            const std::size_t start = text.find(header);
            return start == std::string::npos ? std::string() : text.substr(start, text.find("\n\n", start) - start);
        };
        ASSERT_FALSE(sectionIn(saved).empty()) << saved;
        EXPECT_EQ(sectionIn(savedAfterTheMove), sectionIn(saved));
    }
}

// A person drags the subscenes to other rows. The next open lists each one there, and the file holds a place only for
// the rows that the order of the sections does not tell.
TEST_F(SubsceneLinks, ADraggedSubsceneKeepsItsPlace)
{
    const std::string lampAndRoad = "[entity id=\"lamp\"]\n[entity id=\"road\"]\n";
    Write("fort.scene", "[scene name=\"Fort\" version=1]\n" + std::string(kWall));
    WriteMainWithVillage(lampAndRoad + "[resource id=\"f\" path=\"fort.scene\"]\n[subscene id=\"fort\" source=\"f\"]\n",
                         kWall);
    using Places = std::vector<std::pair<const char*, std::int32_t>>;
    const struct
    {
        Places Dragged;
        std::vector<std::string> Expected;
        std::size_t PlaceLines;
    } cases[] = {
        {{}, {"lamp", "road", "fort", "village"}, 0},
        {{{"village", 15}, {"fort", 40}}, {"lamp", "road", "village", "fort"}, 0},
        {{{"village", 5}}, {"lamp", "village", "road", "fort"}, 2},
        {{{"fort", -1}, {"village", -2}}, {"village", "fort", "lamp", "road"}, 3},
    };
    for (const auto& [dragged, expected, placeLines] : cases)
    {
        SCOPED_TRACE(::testing::PrintToString(expected));
        ECS::World world;
        Open(world, "main.scene");
        const Places authored = {{"lamp", 0}, {"road", 10}, {"fort", 20}, {"village", 30}};
        for (const Places* const places : {&authored, &dragged})
        {
            for (const auto& [id, place] : *places)
                world.AddComponentImmediate(FindTagged(world, id), Components::HierarchyOrder{place});
        }
        const std::string saved = Save(world, "dragged.scene");
        EXPECT_EQ(CountLinesWith(saved, "HierarchyOrder.order"), placeLines) << saved;
        ECS::World opened;
        EXPECT_TRUE(Open(opened, "dragged.scene").skips.empty());
        EXPECT_EQ(RootsInHierarchyOrder(opened), expected) << saved;
        EXPECT_EQ(Save(opened, "dragged.scene"), saved);
    }
}

// The place of a subscene is a whole number. The load names the line, the subscene and the repair.
TEST_F(SubsceneLinks, APlaceOfASubsceneThatDoesNotReadStopsTheLoad)
{
    Write("village.scene", "[scene name=\"Village\" version=1]\n" + std::string(kWall));
    Write("main.scene", "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"village.scene\"]\n"
                        "[subscene id=\"village\" source=\"v\"]\nHierarchyOrder.order = first\n");
    ECS::World world;
    const auto read = Scene::ReadSceneInto(world, m_Directory.Path() / "main.scene", {});
    ASSERT_FALSE(read);
    EXPECT_EQ(read.Error->line, 4);
    EXPECT_NE(read.Error->message.find("'village'"), std::string::npos) << read.Error->message;
    EXPECT_NE(read.Error->message.find("Write a whole number, or remove the line"), std::string::npos)
        << read.Error->message;
}

// The scene counts its objects under one subscene in one row, whatever object of it is above them, and a load gives no
// other numbers. So a village that changes its own objects changes no line of the scene.
TEST_F(SubsceneLinks, ObjectsUnderTwoObjectsOfASubsceneKeepTheirLinesWhenItsFileChanges)
{
    const std::string village = std::string(kWall) + std::string(kGate);
    WriteMainWithVillage("[entity id=\"banner\" parent=\"village.wall\"]\n[entity id=\"torch\" parent=\"village.wall\"]\n"
                         "[entity id=\"bell\" parent=\"village.gate\"]\n[entity id=\"lock\" parent=\"village.gate\"]\n",
                         village);
    ECS::World world;
    Open(world, "main.scene");
    const std::string saved = Save(world, "main.scene");
    for (const char* const added : {"", "[entity id=\"ivy\" parent=\"wall\"]\n"})
    {
        SCOPED_TRACE(added);
        Write("village.scene", "[scene name=\"Village\" version=1]\n" + village + added);
        ECS::World opened;
        EXPECT_TRUE(Open(opened, "main.scene").skips.empty());
        EXPECT_EQ(Save(opened, "main.scene"), saved);
    }
}

// A subscene can be under another subscene of the scene, or under a subscene in one.
TEST_F(SubsceneLinks, ASubsceneUnderAnotherSubsceneKeepsItsParent)
{
    Write("house.scene", "[scene name=\"House\" version=1]\n[entity id=\"chair\"]\nName.value = \"Chair\"\n");
    const std::string house = "[resource id=\"h\" path=\"house.scene\"]\n[subscene id=\"house\" source=\"h\"";
    WriteMainWithVillage(house + "]\n[subscene id=\"shed\" source=\"h\"]\n", kWall);
    ECS::World world;
    Open(world, "main.scene");
    world.AddComponentImmediate(FindTagged(world, "house"), Components::Parent{FindTagged(world, "village")});
    const std::string saved = Save(world, "main.scene");
    EXPECT_EQ(CountLinesWith(saved, "[subscene id=\"house\" source=\"h\" parent=\"village\"]"), 1u) << saved;
    ECS::World opened;
    EXPECT_TRUE(Open(opened, "main.scene").skips.empty());
    EXPECT_EQ(ParentIdOf(opened, "house"), "village");
    EXPECT_EQ(Save(opened, "main.scene"), saved);

    WriteMainWithVillage(house + " parent=\"village.wall\"]\n", kWall);
    ECS::World lost;
    const Scene::SceneDegradation report = Open(lost, "main.scene");
    ASSERT_EQ(report.skips.size(), 1u) << "only a subscene can hold a subscene";
    EXPECT_EQ(report.skips[0].kind, Scene::SceneDegradation::SkipKind::LostParent);
    EXPECT_EQ(ParentIdOf(lost, "house"), "village");
    const std::string kept = Save(lost, "main.scene");
    EXPECT_EQ(CountLinesWith(kept, "[subscene id=\"house\" source=\"h\" parent=\"village.wall\"]"), 1u) << kept;
    EXPECT_EQ(CountLinesWith(kept, "enabled = false"), 0u) << kept;

    const std::pair<const char*, const char*> refused[] = {
        {"house", "Cycle detected in parent chain"},
        {"house.chair", "Cycle detected in parent chain"},
        {"lamp", "Missing parent 'lamp' for subscene 'house'. A subscene can only be under another subscene of the "
                 "file"}};
    for (const auto& [parent, message] : refused)
    {
        WriteMainWithVillage("[entity id=\"lamp\"]\n" + house + " parent=\"" + parent + "\"]\n", kWall);
        const Scene::SceneReadResult read = Scene::ReadSceneDocument(m_Directory.Path() / "main.scene", {});
        ASSERT_FALSE(read) << parent;
        EXPECT_EQ(read.Error->message, message);
    }
}

// The offset of the village moves each object of it once, also the chair of a house that is a subscene in the village.
// The cushion moves with the chair. The place of a lamp without its parent stays relative to that parent.
TEST_F(SubsceneLinks, TheOffsetOfASubsceneMovesTheObjectsOfASubsceneInIt)
{
    Write("house.scene", "[scene name=\"House\" version=1]\n[entity id=\"chair\"]\nTransform.position = (1, 2, 3)\n"
                         "[entity id=\"cushion\" parent=\"chair\"]\nTransform.position = (0, 1, 0)\n");
    WriteMainWithVillage("", "[resource id=\"h\" path=\"house.scene\"]\n[subscene id=\"house\" source=\"h\"]\n"
                             "[entity id=\"lamp\" parent=\"house.table\"]\nTransform.position = (0, 1, 0)\n");
    std::ofstream(m_Directory.Path() / "main.scene", std::ios::binary | std::ios::app) << "offset = (10, 0, 0)\n";
    ECS::World world;
    EXPECT_EQ(Open(world, "main.scene").skips.size(), 1u);
    const auto positionOf = [&world](std::string_view id)
    { return world.GetComponent<Components::Transform>(FindTagged(world, id))->Position; };
    EXPECT_EQ(positionOf("village.house.chair"), (Mathematics::WorldPosition{11.0, 2.0, 3.0}));
    EXPECT_EQ(positionOf("village.house.cushion"), (Mathematics::WorldPosition{0.0, 1.0, 0.0}));
    EXPECT_EQ(positionOf("village.lamp"), (Mathematics::WorldPosition{0.0, 1.0, 0.0}));
    EXPECT_NE(Scene::DescribeLostParent(world, FindTagged(world, "village.lamp")), "");
}
