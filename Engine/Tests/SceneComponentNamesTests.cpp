#include <gtest/gtest.h>

#include "Components/SceneEntityTag.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "ScopedGameModule.h"
#include "TemporaryWorkspaceEngineFixture.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{
// The name that a scene file gives to a component: the short name, and the full name where the short one is not unique.
class SceneComponentNamesTests : public Testing::TemporaryWorkspaceEngineFixture
{
  protected:
    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(TemporaryWorkspaceEngineFixture::SetUp());
        Scene::EnsureBuiltInSchemasRegistered();
    }

    // The text of a save of `world`.
    std::string Save(ECS::World& world) const
    {
        const std::filesystem::path path = m_Root / "Names.scene";
        const auto result = Scene::WriteSceneFile(world, path);
        EXPECT_TRUE(result) << result.Error->message;
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    Scene::SceneInstantiateResult Read(ECS::World& world, std::string_view text) const
    {
        const std::filesystem::path path = m_Root / "Names.scene";
        std::ofstream(path, std::ios::binary) << text;
        return Scene::ReadSceneInto(world, path);
    }

    void Load(ECS::World& world, std::string_view text) const
    {
        const auto result = Read(world, text);
        ASSERT_TRUE(result) << result.Error->message << "\n" << text;
    }
};

using Values = std::vector<float>;

ECS::EntityHandle FindBySceneId(ECS::World& world, std::string_view id)
{
    ECS::EntityHandle found;
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&found, id](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
        {
            if (tag.View() == id)
                found = entity;
        });
    return found;
}

// The values of `component` in every entity of `world`.
Values ValuesOf(ECS::World& world, const ECS::Test::RelayoutComponent& component)
{
    Values values;
    for (const ECS::EntityHandle entity : world.GetAliveEntitiesSnapshot())
        for (const float value : component.Get(world, entity))
            values.push_back(value);
    return values;
}

bool HasLine(std::string_view text, std::string_view line)
{
    return text.find("\n" + std::string(line) + "\n") != std::string_view::npos;
}

// The warnings of `log` that name the lines which AComponentKeepsItsValueWhenTheNameOfOldLinesGetsClear drops.
std::size_t CountOldLines(const std::vector<std::string>& log)
{
    Logger::Log::Flush();
    return TestLog::CountLinesContaining(log, "The old lines 'NamesClear.Value = 80' go");
}

// Two C++ components and one of C# have one short name. Each one has its full name in the file, also when all of them
// are on one entity, and comes back with its own value.
void ExpectEachComponentOfOneShortNameComesBack(const std::string& text, ECS::World& loaded,
                                                const ECS::Test::RelayoutComponent& combat,
                                                const ECS::Test::RelayoutComponent& vehicles,
                                                const ECS::Test::RelayoutComponent& arena)
{
    EXPECT_TRUE(HasLine(text, "NamesCombat::NamesHealth.Value = 1")) << text;
    EXPECT_TRUE(HasLine(text, "NamesVehicles::NamesHealth.Value = 2")) << text;
    EXPECT_TRUE(HasLine(text, "Names::Arena::NamesHealth.Value = 3")) << text;
    EXPECT_EQ(text.find("\nNamesHealth"), std::string::npos) << text;
    EXPECT_EQ(ValuesOf(loaded, combat), Values{1.0f}) << text;
    EXPECT_EQ(ValuesOf(loaded, vehicles), Values{2.0f}) << text;
    EXPECT_EQ(ValuesOf(loaded, arena), Values{3.0f}) << text;
}

TEST_F(SceneComponentNamesTests, ComponentsOfOneShortNameHaveTheirFullNamesInEachOrderOfLoading)
{
    for (const bool isScriptFirst : {false, true})
    {
        SCOPED_TRACE(isScriptFirst ? "C# first" : "C++ first");
        const TestUtils::ScopedGameModule game;
        const TestUtils::ScopedGameModule scripts(ECS::kManagedModuleId);
        std::optional<ECS::Test::RelayoutComponent> arena;
        if (isScriptFirst)
            arena.emplace(scripts.AddComponent("Names.Arena.NamesHealth"));
        const ECS::Test::RelayoutComponent combat = game.AddComponent("NamesCombat::NamesHealth");
        const ECS::Test::RelayoutComponent vehicles = game.AddComponent("NamesVehicles::NamesHealth");
        if (!isScriptFirst)
            arena.emplace(scripts.AddComponent("Names.Arena.NamesHealth"));

        ECS::World world;
        const ECS::EntityHandle entity = world.CreateEntity();
        ASSERT_TRUE(combat.Set(world, entity, {1.0f}));
        ASSERT_TRUE(vehicles.Set(world, entity, {2.0f}));
        ASSERT_TRUE(arena->Set(world, world.CreateEntity(), {3.0f}));
        const std::string text = Save(world);
        ECS::World loaded;
        ASSERT_NO_FATAL_FAILURE(Load(loaded, text));
        ExpectEachComponentOfOneShortNameComesBack(text, loaded, combat, vehicles, *arena);
    }
}

// A component of the engine keeps its short name, with a hand-written schema (PhysicsBody, Camera) and without one
// (OceanClipSource).
TEST_F(SceneComponentNamesTests, AnEngineComponentKeepsItsShortNameBesideAGameComponent)
{
    for (const std::string name : {"PhysicsBody", "Camera", "OceanClipSource"})
    {
        SCOPED_TRACE(name);
        const Scene::ISceneComponentSchema* const schema = Scene::SceneSchemaRegistry::Find(name);
        ASSERT_NE(schema, nullptr);
        const ECS::ComponentTypeId engineType = schema->GetOwnedComponentType();
        const TestUtils::ScopedGameModule game;
        const ECS::Test::RelayoutComponent gameComponent = game.AddComponent("NamesGame::" + name);
        ECS::World world;
        std::string error;
        ASSERT_TRUE(schema->AddDefault(world, world.CreateEntity(), &error)) << error;
        ASSERT_TRUE(gameComponent.Set(world, world.CreateEntity(), {1.0f}));

        const std::string text = Save(world);
        EXPECT_NE(text.find("\n" + name), std::string::npos) << text;
        EXPECT_TRUE(HasLine(text, "NamesGame::" + name + ".Value = 1")) << text;
        ECS::World loaded;
        ASSERT_NO_FATAL_FAILURE(Load(loaded, text));
        std::size_t engineCount = 0;
        for (const ECS::EntityHandle entity : loaded.GetAliveEntitiesSnapshot())
            if (loaded.HasComponent(entity, engineType))
                ++engineCount;
        EXPECT_EQ(engineCount, 1u) << text;
        EXPECT_EQ(ValuesOf(loaded, gameComponent), Values{1.0f}) << text;
    }
}

// No scene names the engine's SplineComponent, whose schema is "Spline", nor its WorldTransform, which no scene saves.
// A component of a game has these names alone.
TEST_F(SceneComponentNamesTests, AGameComponentHasItsShortNameWhenNoSceneWritesTheOtherOne)
{
    for (const std::string name : {"SplineComponent", "WorldTransform"})
    {
        SCOPED_TRACE(name);
        ASSERT_NE(ECS::ComponentFieldRegistry::FindByName(name), 0u);
        const TestUtils::ScopedGameModule game;
        const ECS::Test::RelayoutComponent component = game.AddComponent("NamesGame::" + name);
        ECS::World world;
        ASSERT_TRUE(component.Set(world, world.CreateEntity(), {4.0f}));
        const std::string text = Save(world);
        EXPECT_TRUE(HasLine(text, name + ".Value = 4")) << text;
        ECS::World loaded;
        ASSERT_NO_FATAL_FAILURE(Load(loaded, text));
        EXPECT_EQ(ValuesOf(loaded, component), Values{4.0f}) << text;
    }
}

TEST_F(SceneComponentNamesTests, AComponentThatNoSceneSavesLeavesItsShortNameToTheOther)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId saved = game.AddComponent("NamesCombat::NamesRuntime").Id();
    const ECS::ComponentTypeId unsaved = game.AddComponent("NamesVehicles::NamesRuntime").Id();
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(saved), "NamesCombat::NamesRuntime");
    ECS::ComponentFieldRegistry::SetComponentDoNotSerialize(unsaved);
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(saved), "NamesRuntime");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(unsaved), "");
}

// A reload can move a component to another namespace. The entity that has it keeps the old type until the program ends,
// and the short name in the file gives its value to the new one.
TEST_F(SceneComponentNamesTests, AReloadThatMovesAComponentToAnotherNamespaceLosesNoValue)
{
    struct Case
    {
        std::string_view Module;
        std::string_view Old;
        std::string_view Moved;
    };
    for (const Case& game : {Case{"ScopedGameModule", "NamesCombat::NamesMoved", "NamesVitals::NamesMoved"},
                             Case{ECS::kManagedModuleId, "NamesCombat.NamesMoved", "NamesVitals.NamesMoved"}})
    {
        SCOPED_TRACE(game.Module);
        std::string text;
        {
            const TestUtils::ScopedGameModule before(game.Module, 1);
            const TestUtils::ScopedGameModule after(game.Module, 2);
            const ECS::Test::RelayoutComponent old = before.AddComponent(std::string(game.Old));
            ECS::World world;
            ASSERT_TRUE(old.Set(world, world.CreateEntity(), {3.0f}));
            const std::string unchanged = Save(world);
            const ECS::Test::RelayoutComponent moved = after.AddComponent(std::string(game.Moved));
            EXPECT_EQ(Save(world), unchanged);
            ASSERT_TRUE(moved.Set(world, world.CreateEntity(), {4.0f}));
            text = Save(world);
            ECS::World reopened;
            ASSERT_NO_FATAL_FAILURE(Load(reopened, text));
            EXPECT_EQ(ValuesOf(reopened, old), Values{});
            EXPECT_EQ(ValuesOf(reopened, moved).size(), 2u);
        }
        EXPECT_TRUE(HasLine(text, "NamesMoved.Value = 3")) << text;
        EXPECT_TRUE(HasLine(text, "NamesMoved.Value = 4")) << text;
        const TestUtils::ScopedGameModule restarted(game.Module, 1);
        const ECS::Test::RelayoutComponent moved = restarted.AddComponent(std::string(game.Moved));
        ECS::World loaded;
        ASSERT_NO_FATAL_FAILURE(Load(loaded, text));
        Values values = ValuesOf(loaded, moved);
        std::ranges::sort(values);
        EXPECT_EQ(values, (Values{3.0f, 4.0f})) << text;
    }
}

// A component that moves away and back has its short name after each reload.
TEST_F(SceneComponentNamesTests, AComponentThatMovesBackHasItsShortNameAgain)
{
    const TestUtils::ScopedGameModule first("ScopedGameModule", 1);
    const TestUtils::ScopedGameModule second("ScopedGameModule", 2);
    const TestUtils::ScopedGameModule third("ScopedGameModule", 3);
    const ECS::ComponentTypeId home = first.AddComponent("NamesCombat::NamesReturning").Id();
    const ECS::ComponentTypeId away = second.AddComponent("NamesVitals::NamesReturning").Id();
    (void)third.AddComponent("NamesCombat::NamesReturning");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(home), "NamesReturning");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(away), "NamesReturning");
    const Scene::ISceneComponentSchema* const schema = Scene::SceneSchemaRegistry::Find("NamesReturning");
    ASSERT_NE(schema, nullptr);
    EXPECT_EQ(schema->GetOwnedComponentType(), home);
}

// Two components of one load shared their short name. After a reload with only one of them, the values of the other one
// do not go to it.
TEST_F(SceneComponentNamesTests, AComponentThatAReloadRemovesKeepsTheFullNameThatItHad)
{
    const TestUtils::ScopedGameModule before("ScopedGameModule", 1);
    const TestUtils::ScopedGameModule after("ScopedGameModule", 2);
    const ECS::Test::RelayoutComponent combat = before.AddComponent("NamesCombat::NamesRemoved");
    const ECS::Test::RelayoutComponent vehicles = before.AddComponent("NamesVehicles::NamesRemoved");
    ECS::World world;
    ASSERT_TRUE(combat.Set(world, world.CreateEntity(), {1.0f}));
    ASSERT_TRUE(vehicles.Set(world, world.CreateEntity(), {2.0f}));
    (void)after.AddComponent("NamesCombat::NamesRemoved");
    const std::string text = Save(world);
    EXPECT_TRUE(HasLine(text, "NamesRemoved.Value = 1")) << text;
    EXPECT_TRUE(HasLine(text, "NamesVehicles::NamesRemoved.Value = 2")) << text;
}

// A game can write a component of C++ again in C#. The full names are equal in a file, so the new one gets the value.
TEST_F(SceneComponentNamesTests, AComponentThatMovesFromNativeCodeToScriptsKeepsItsValue)
{
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Error);
    std::string text;
    {
        const TestUtils::ScopedGameModule before("ScopedGameModule", 1);
        const TestUtils::ScopedGameModule after("ScopedGameModule", 2);
        const TestUtils::ScopedGameModule scripts(ECS::kManagedModuleId);
        const ECS::Test::RelayoutComponent old = before.AddComponent("NamesPort::NamesPorted");
        (void)before.AddComponent("NamesPort::NamesOther");
        ECS::World world;
        ASSERT_TRUE(old.Set(world, world.CreateEntity(), {3.0f}));
        (void)after.AddComponent("NamesPort::NamesOther");
        (void)scripts.AddComponent("NamesPort.NamesPorted");
        text = Save(world);
    }
    EXPECT_TRUE(HasLine(text, "NamesPorted.Value = 3")) << text;
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(log, "NamesPorted"), 0u);
}

// A structure that a field of another component holds registers as a component. No entity adds it on its own, so it
// takes no short name from a component of the game, until it registers again as a component of its own.
TEST_F(SceneComponentNamesTests, AStructureThatAComponentHoldsLeavesTheShortNameToAComponent)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId component = game.AddComponent("NamesCombat::NamesLimits").Id();
    const ECS::ComponentTypeId held = game.AddComponent("NamesVehicles::NamesLimits").Id();
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(component), "NamesCombat::NamesLimits");
    ECS::ComponentFieldRegistry::SetComponentHeldByOthers(held);
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(component), "NamesLimits");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(held), "NamesVehicles::NamesLimits");

    (void)game.AddComponent("NamesVehicles::NamesLimits");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(component), "NamesCombat::NamesLimits");
    ECS::ComponentFieldRegistry::SetComponentHeldByOthers(held);
    const ECS::ActiveRegistrationModuleScope module("ScopedGameModule", 1);
    ECS::ComponentFieldRegistry::Register(held, {}, "NamesVehicles::NamesLimits");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(component), "NamesCombat::NamesLimits");
}

// A file cannot tell a C++ component from a C# one of the same full name, so the C# one is not saved.
TEST_F(SceneComponentNamesTests, OfTwoComponentsWithOneFullNameTheNativeOneIsSaved)
{
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Error);
    const TestUtils::ScopedGameModule scripts(ECS::kManagedModuleId);
    const ECS::ComponentTypeId script = scripts.AddComponent("NamesTwin.NamesTwinHealth").Id();
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId native = game.AddComponent("NamesTwin::NamesTwinHealth").Id();
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(native), "NamesTwinHealth");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(script), "");
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(log, "No scene saves the component 'NamesTwin.NamesTwinHealth', because "
                                                 "the component 'NamesTwin::NamesTwinHealth' has the same full name"),
              1u);
}

// A component in no namespace has the full name "::Name".
TEST_F(SceneComponentNamesTests, AComponentInNoNamespaceHasAFullName)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent global = game.AddComponent("NamesShield");
    const ECS::Test::RelayoutComponent combat = game.AddComponent("NamesCombat::NamesShield");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Load(world, "[scene name=\"Names\" version=1]\n"
                                        "[entity id=\"value\"]\n"
                                        "::NamesShield.Value = 5\n"
                                        "[entity id=\"bare\"]\n"
                                        "::NamesShield\n"
                                        "NamesCombat::NamesShield\n"));
    EXPECT_EQ(global.Get(world, FindBySceneId(world, "value")), Values{5.0f});
    EXPECT_EQ(global.Get(world, FindBySceneId(world, "bare")), Values{0.0f});
    EXPECT_EQ(combat.Get(world, FindBySceneId(world, "bare")), Values{0.0f});
    const std::string text = Save(world);
    EXPECT_TRUE(HasLine(text, "::NamesShield.Value = 5")) << text;
}

// A file can have the short name of the time when only one component had it, or a hand-written one.
TEST_F(SceneComponentNamesTests, AShortNameOfTwoComponentsAppliesToNoneAndKeepsItsLines)
{
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Error);
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("NamesCombat::NamesArmor");
    const ECS::Test::RelayoutComponent vehicles = game.AddComponent("NamesVehicles::NamesArmor");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Load(world, "[scene name=\"Names\" version=1]\n"
                                        "[entity id=\"first\"]\n"
                                        "NamesArmor.Value = 7\n"
                                        "[entity id=\"second\"]\n"
                                        "NamesArmor.Value = 8\n"));
    EXPECT_EQ(ValuesOf(world, combat), Values{});
    EXPECT_EQ(ValuesOf(world, vehicles), Values{});
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(log, "'NamesArmor'"), 1u);
    const std::string error = TestLog::FirstLineContaining(log, "'NamesArmor'");
    EXPECT_NE(error.find("the game has 'NamesCombat::NamesArmor' and 'NamesVehicles::NamesArmor'. Write the full name "
                         "in the file, or rename one component"),
              std::string::npos)
        << error;
    const std::string text = Save(world);
    EXPECT_TRUE(HasLine(text, "NamesArmor.Value = 7")) << text;
    EXPECT_TRUE(HasLine(text, "NamesArmor.Value = 8")) << text;
}

// The scene has old lines, and the user added one of the components that they can mean. Then the name is clear, in an
// open scene or in one that is loaded later, after or before its module. The component of the user keeps its value.
TEST_F(SceneComponentNamesTests, AComponentKeepsItsValueWhenTheNameOfOldLinesGetsClear)
{
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
    const auto expectValues = [this, &log](ECS::World& world, const ECS::Test::RelayoutComponent& combat)
    {
        EXPECT_EQ(combat.Get(world, FindBySceneId(world, "old")), Values{80.0f});
        EXPECT_EQ(combat.Get(world, FindBySceneId(world, "both")), Values{100.0f});
        EXPECT_EQ(CountOldLines(log), 1u);
        const std::string saved = Save(world);
        EXPECT_TRUE(HasLine(saved, "NamesClear.Value = 80")) << saved;
        EXPECT_TRUE(HasLine(saved, "NamesClear.Value = 100")) << saved;
        const auto isOfProbe = [](std::string_view line) { return line.starts_with("NamesClear."); };
        EXPECT_EQ(std::ranges::count_if(Split(saved, '\n'), isOfProbe), 2) << saved;
    };
    std::string text;
    {
        SCOPED_TRACE("open scene, and a load after the module");
        const TestUtils::ScopedGameModule game;
        const ECS::Test::RelayoutComponent combat = game.AddComponent("NamesCombat::NamesClear");
        std::optional<TestUtils::ScopedGameModule> vehicles(std::in_place, "NamesVehiclesGame");
        (void)vehicles->AddComponent("NamesVehicles::NamesClear");
        ECS::World open;
        ASSERT_NO_FATAL_FAILURE(Load(open, "[scene name=\"Names\" version=1]\n"
                                           "[entity id=\"old\"]\n"
                                           "NamesClear.Value = 80\n"
                                           "[entity id=\"both\"]\n"
                                           "NamesClear.Value = 80\n"));
        ASSERT_TRUE(combat.Set(open, FindBySceneId(open, "both"), {100.0f}));
        text = Save(open);
        ASSERT_TRUE(HasLine(text, "NamesCombat::NamesClear.Value = 100")) << text;
        vehicles.reset();
        capture.Clear();
        (void)Scene::ResolveKeptComponents(open);
        expectValues(open, combat);

        ECS::World later;
        const Scene::SceneInstantiateResult loaded = Read(later, text);
        ASSERT_EQ(loaded.Degradation.skips.size(), 1u);
        EXPECT_NE(loaded.Degradation.skips[0].message.find("The lines of 'NamesClear' are not read"), std::string::npos)
            << loaded.Degradation.skips[0].message;
        EXPECT_EQ(combat.Get(later, FindBySceneId(later, "both")), Values{100.0f});
    }
    SCOPED_TRACE("load before the module");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Load(world, text));
    const TestUtils::ScopedGameModule game("ScopedGameModule", 2);
    const ECS::Test::RelayoutComponent combat = game.AddComponent("NamesCombat::NamesClear");
    capture.Clear();
    (void)Scene::ResolveKeptComponents(world);
    expectValues(world, combat);
}

// The end of a full name is no name: a scene that has it means a component that is not here.
TEST_F(SceneComponentNamesTests, APartOfAFullNameKeepsItsLines)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent component = game.AddComponent("NamesOuter::NamesInner::NamesPart");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Load(world, "[scene name=\"Names\" version=1]\n"
                                        "[entity id=\"part\"]\n"
                                        "NamesInner::NamesPart.Value = 6\n"
                                        "[entity id=\"full\"]\n"
                                        "NamesOuter::NamesInner::NamesPart.Value = 9\n"));
    EXPECT_EQ(ValuesOf(world, component), Values{9.0f});
    const std::string text = Save(world);
    EXPECT_TRUE(HasLine(text, "NamesInner::NamesPart.Value = 6")) << text;
    EXPECT_TRUE(HasLine(text, "NamesPart.Value = 9")) << text;
}

// A kept line of a field that the component does not have yet moves to the new name of its component.
TEST_F(SceneComponentNamesTests, AKeptLineOfAFieldHasTheNameThatItsComponentHasNow)
{
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("NamesCombat::NamesLate");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Load(world, "[scene name=\"Names\" version=1]\n"
                                        "[entity id=\"one\"]\n"
                                        "NamesLate.Value = 1\n"
                                        "NamesLate.Speed = 5\n"));
    const std::string before = Save(world);
    EXPECT_TRUE(HasLine(before, "NamesLate.Speed = 5")) << before;

    (void)game.AddComponent("NamesVehicles::NamesLate");
    const std::string after = Save(world);
    EXPECT_TRUE(HasLine(after, "NamesCombat::NamesLate.Value = 1")) << after;
    EXPECT_TRUE(HasLine(after, "NamesCombat::NamesLate.Speed = 5")) << after;
    EXPECT_EQ(after.find("\nNamesLate"), std::string::npos) << after;
}

// The names in a file change only where two components share one.
TEST_F(SceneComponentNamesTests, ASceneWithoutSharedNamesIsSavedAsItWasRead)
{
    constexpr std::string_view kText = "[scene name=\"Names\" version=1]\n"
                                       "\n"
                                       "[entity id=\"native\"]\n"
                                       "Name.value = \"Native\"\n"
                                       "NamesNative.Value = 1\n"
                                       "\n"
                                       "[entity id=\"script\"]\n"
                                       "Name.value = \"Script\"\n"
                                       "NamesScript.Value = 2\n"
                                       "\n";
    const TestUtils::ScopedGameModule game;
    const TestUtils::ScopedGameModule scripts(ECS::kManagedModuleId);
    (void)game.AddComponent("NamesCombat::NamesNative");
    (void)scripts.AddComponent("Names.Arena.NamesScript");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Load(world, kText));
    EXPECT_EQ(Save(world), kText);
}
} // namespace
