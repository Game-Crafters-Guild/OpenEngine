// Driven fields: the registry of listers, the list of a world and what a save leaves out (Scene/DrivenFields.h).

#include <gtest/gtest.h>

#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Scene/DrivenFieldListerLedger.h"
#include "Scene/DrivenFields.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "ShearedNodeBasis.h"
#include "TestTempDir.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{
// A driver component of a test: it drives fields of the entity that it names.
struct DrivenFieldsProbe
{
    ECS::EntityHandle Target;
};

constexpr ECS::ComponentTypeId kProbeType = ECS::GetComponentTypeId<DrivenFieldsProbe>();
constexpr ECS::ComponentTypeId kNameType = ECS::GetComponentTypeId<Components::Name>();
constexpr ECS::ComponentTypeId kTransformType = ECS::GetComponentTypeId<Components::Transform>();

// Names Name.value of each probe's target.
void ListProbeNames(ECS::World& world, std::vector<Scene::DrivenField>& out)
{
    world.Query<ECS::Read<DrivenFieldsProbe>>().Each(
        [&out](ECS::EntityHandle driver, const DrivenFieldsProbe& probe)
        { out.push_back({probe.Target, kNameType, "value", driver}); });
}

// Names Name.value and Transform.position of each probe's target.
void ListProbeNamesAndPositions(ECS::World& world, std::vector<Scene::DrivenField>& out)
{
    world.Query<ECS::Read<DrivenFieldsProbe>>().Each(
        [&out](ECS::EntityHandle driver, const DrivenFieldsProbe& probe)
        {
            out.push_back({probe.Target, kTransformType, "position", driver});
            out.push_back({probe.Target, kNameType, "value", driver});
        });
}

// Registers listers as the load {moduleId, generation} of a module does, and purges every load of the module up to
// the newest at the end of the test, as a failed load does.
class ModuleLoad
{
  public:
    explicit ModuleLoad(std::string_view moduleId) : m_ModuleId(moduleId) {}
    ~ModuleLoad()
    {
        for (std::uint64_t generation = 1; generation <= m_Newest; ++generation)
            Scene::PurgeModuleDrivenFieldListers(m_ModuleId, generation);
    }
    ModuleLoad(const ModuleLoad&) = delete;
    ModuleLoad& operator=(const ModuleLoad&) = delete;

    void Register(std::uint64_t generation, ECS::ComponentTypeId driverType, Scene::DrivenFieldLister lister)
    {
        m_Newest = std::max(m_Newest, generation);
        ECS::SetActiveRegistrationModule(m_ModuleId, generation);
        Scene::RegisterDrivenFieldLister(driverType, lister);
        ECS::ClearActiveRegistrationModule();
    }

  private:
    std::string m_ModuleId;
    std::uint64_t m_Newest = 0;
};

// Names Name.nickname of each probe's target: a key that the Name schema does not write.
void ListProbeNicknames(ECS::World& world, std::vector<Scene::DrivenField>& out)
{
    world.Query<ECS::Read<DrivenFieldsProbe>>().Each(
        [&out](ECS::EntityHandle driver, const DrivenFieldsProbe& probe)
        { out.push_back({probe.Target, kNameType, "nickname", driver}); });
}

// Names Transform.rotation of each probe's target: one form of the Transform's form pair.
void ListProbeRotations(ECS::World& world, std::vector<Scene::DrivenField>& out)
{
    world.Query<ECS::Read<DrivenFieldsProbe>>().Each(
        [&out](ECS::EntityHandle driver, const DrivenFieldsProbe& probe)
        { out.push_back({probe.Target, kTransformType, "rotation", driver}); });
}

ECS::EntityHandle AddTarget(ECS::World& world, std::string_view name = {})
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Name component{};
    name.copy(component.value, sizeof(component.value) - 1);
    world.AddComponentImmediate(entity, component);
    world.AddComponentImmediate(entity, Components::Transform{});
    return entity;
}

ECS::EntityHandle AddDriver(ECS::World& world, ECS::EntityHandle target)
{
    const ECS::EntityHandle driver = world.CreateEntity();
    world.AddComponentImmediate(driver, DrivenFieldsProbe{target});
    return driver;
}

bool EntryBefore(const Scene::DrivenFieldList::Entry& left, const Scene::DrivenFieldList::Entry& right)
{
    if (left.Target != right.Target)
        return left.Target < right.Target;
    if (left.TargetType != right.TargetType)
        return left.TargetType < right.TargetType;
    return left.Property < right.Property;
}

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Saves `world` to a scene file in `folder` and returns the file's text.
std::string Saved(ECS::World& world, const TestUtils::ScopedTempDir& folder)
{
    const std::filesystem::path path = folder.Path() / "Driven.scene";
    const Scene::SceneIOResult written = Scene::WriteSceneFile(world, path);
    EXPECT_TRUE(written) << written.Error->message;
    return ReadText(path);
}

// The keys of the list, sorted by name.
std::vector<std::string> Properties(const Scene::DrivenFieldList& list)
{
    std::vector<std::string> properties;
    for (const Scene::DrivenFieldList::Entry& entry : list.Entries)
        properties.push_back(entry.Property);
    std::sort(properties.begin(), properties.end());
    return properties;
}
} // namespace

// The list of a world holds the world's id and each field that a lister names in that world, with the driver's type,
// sorted by target, component and key. Another world gets its own list.
TEST(DrivenFields, TheListOfAWorldHoldsItsIdAndTheFieldsOfItsDriversInOrder)
{
    ModuleLoad load("DrivenFieldsTests");
    load.Register(1, kProbeType, &ListProbeNamesAndPositions);
    ECS::World world;
    const ECS::EntityHandle first = AddTarget(world);
    const ECS::EntityHandle second = AddTarget(world);
    const ECS::EntityHandle secondDriver = AddDriver(world, second);
    const ECS::EntityHandle firstDriver = AddDriver(world, first);
    ECS::World other;
    const ECS::EntityHandle otherTarget = AddTarget(other);
    AddDriver(other, otherTarget);
    AddTarget(other);

    Scene::DrivenFieldList list;
    Scene::CollectDrivenFields(world, list);
    EXPECT_EQ(list.WorldId, world.GetWorldId());
    ASSERT_EQ(list.Entries.size(), 4u);
    EXPECT_TRUE(std::is_sorted(list.Entries.begin(), list.Entries.end(), EntryBefore));
    for (const Scene::DrivenFieldList::Entry& entry : list.Entries)
    {
        EXPECT_EQ(entry.DriverType, kProbeType);
        EXPECT_EQ(entry.Driver, entry.Target == first ? firstDriver : secondDriver);
    }
    EXPECT_EQ(list.Entries.front().Target, std::min(first, second));

    Scene::CollectDrivenFields(other, list);
    EXPECT_EQ(list.WorldId, other.GetWorldId());
    ASSERT_EQ(list.Entries.size(), 2u);
    EXPECT_EQ(list.Entries[0].Target, otherTarget);
    EXPECT_EQ(list.Entries[1].Target, otherTarget);
}

// One component type has one lister. A second one from another module is an error in the log and the first stays; a
// newer load of the first module replaces it. A load that is purged takes its lister with it, and a lister of an
// older load keeps that load's image mapped.
TEST(DrivenFields, ASecondListerForATypeIsAnErrorAndANewerLoadOfItsModuleReplacesTheFirst)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    ModuleLoad game("DrivenFieldsGame");
    ModuleLoad other("DrivenFieldsOther");
    ECS::World world;
    AddDriver(world, AddTarget(world));
    Scene::DrivenFieldList list;

    game.Register(1, kProbeType, &ListProbeNames);
    other.Register(1, kProbeType, &ListProbeNamesAndPositions);
    Logger::Log::Flush();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("registers a second driven field lister"), std::string::npos) << lines[0];
    Scene::CollectDrivenFields(world, list);
    EXPECT_EQ(Properties(list), std::vector<std::string>{"value"}) << "the second lister replaced the first";

    game.Register(2, kProbeType, &ListProbeNamesAndPositions);
    Scene::CollectDrivenFields(world, list);
    EXPECT_EQ(Properties(list), (std::vector<std::string>{"position", "value"}));
    EXPECT_EQ(Scene::CountSupersededModuleDrivenFieldListers("DrivenFieldsGame", 3), 1u);
    EXPECT_EQ(Scene::CountSupersededModuleDrivenFieldListers("DrivenFieldsGame", 2), 0u);

    EXPECT_EQ(Scene::PurgeModuleDrivenFieldListers("DrivenFieldsGame", 1), 0u);
    EXPECT_EQ(Scene::PurgeModuleDrivenFieldListers("DrivenFieldsGame", 2), 1u);
    Scene::CollectDrivenFields(world, list);
    EXPECT_TRUE(list.Entries.empty());
}

// A save leaves the line of a field that a lister names out of the entity's block. An entity that no lister names
// keeps its line.
TEST(DrivenFields, ASaveLeavesOutTheLineOfAFieldThatAListerNames)
{
    ModuleLoad load("DrivenFieldsTests");
    load.Register(1, kProbeType, &ListProbeNames);
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("DrivenFields"));
    ECS::World world;
    const ECS::EntityHandle sun = AddTarget(world, "Sun");
    AddTarget(world, "Moon");
    AddDriver(world, sun);

    const std::string text = Saved(world, folder);
    EXPECT_EQ(text.find("\"Sun\""), std::string::npos) << text;
    EXPECT_NE(text.find("Name.value = \"Moon\""), std::string::npos) << text;
}

// A lister that names a key which the schema of its component does not write is an error in the log, once in a
// process, and the save goes on. The check keeps its keys until the process ends, so this test holds only in the
// first run of the process: a second run with --gtest_repeat logs nothing and fails.
TEST(DrivenFields, AKeyThatTheSchemaDoesNotWriteIsAnErrorOnce)
{
    ModuleLoad load("DrivenFieldsTests");
    load.Register(1, kProbeType, &ListProbeNicknames);
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("DrivenFields"));
    ECS::World world;
    AddDriver(world, AddTarget(world, "Sun"));
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);

    EXPECT_NE(Saved(world, folder).find("Name.value = \"Sun\""), std::string::npos);
    Saved(world, folder);
    Logger::Log::Flush();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("names the key 'Name.nickname'"), std::string::npos) << lines[0];
}

// A key of one form of a form pair is no error: a target with a shear writes Transform.basis in the place of the
// rotation that a lister names, and the save keeps the basis line.
TEST(DrivenFields, ARotationKeyOfATargetWithAShearIsNoErrorAndTheBasisLineStays)
{
    ModuleLoad load("DrivenFieldsTests");
    load.Register(1, kProbeType, &ListProbeRotations);
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("DrivenFields"));
    ECS::World world;
    const ECS::EntityHandle sun = AddTarget(world, "Sun");
    world.GetComponentForWrite<Components::Transform>(sun)->Basis = Testing::ShearedNodeBasis();
    AddDriver(world, sun);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);

    const std::string text = Saved(world, folder);
    EXPECT_NE(text.find("Transform.basis = "), std::string::npos) << text;
    Logger::Log::Flush();
    EXPECT_TRUE(lines.empty()) << lines.front();
}

// The result of a save names each line that the writer left out: the entity and its id, the key of the line, and the
// driver with its id and type.
TEST(DrivenFields, TheResultOfASaveNamesEachLineThatItLeftOut)
{
    ModuleLoad load("DrivenFieldsTests");
    load.Register(1, kProbeType, &ListProbeNamesAndPositions);
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("DrivenFields"));
    ECS::World world;
    const ECS::EntityHandle sun = AddTarget(world, "Sun");
    const ECS::EntityHandle driver = AddDriver(world, sun);
    Components::SceneEntityTag sunTag{};
    std::string_view("sun").copy(sunTag.value, sizeof(sunTag.value) - 1);
    world.AddComponentImmediate(sun, sunTag);
    Components::SceneEntityTag driverTag{};
    std::string_view("driver").copy(driverTag.value, sizeof(driverTag.value) - 1);
    world.AddComponentImmediate(driver, driverTag);

    const Scene::SceneIOResult written = Scene::WriteSceneFile(world, folder.Path() / "Driven.scene");
    ASSERT_TRUE(written) << written.Error->message;
    ASSERT_EQ(written.LinesLeftOut.size(), 2u);
    std::vector<std::string> keys;
    for (const Scene::DrivenLineLeftOut& line : written.LinesLeftOut)
    {
        keys.push_back(line.Key);
        EXPECT_EQ(line.EntityId, "sun");
        EXPECT_EQ(line.Entity, sun);
        EXPECT_EQ(line.DriverId, "driver");
        EXPECT_EQ(line.Driver, driver);
        EXPECT_EQ(line.DriverType, kProbeType);
    }
    std::sort(keys.begin(), keys.end());
    EXPECT_EQ(keys, (std::vector<std::string>{"Name.value", "Transform.position"}));
}
