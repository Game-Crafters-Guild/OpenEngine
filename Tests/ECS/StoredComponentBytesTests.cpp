// Component bytes stored before a layout change come back by field name (StoredComponentBytes.h).

#include "ECS/Component/StoredComponentBytes.h"

#include "ComponentRelayoutFixture.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "LogCapture.h"
#include "Memory/AllocationCountScope.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::ECS;
using Test::RelayoutComponent;

TEST(StoredComponentBytes, AWorldSnapshotRestoresByNameAfterASizeChange)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::SnapshotGrows", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    const std::vector<std::uint8_t> snapshot = world.SerializeWorld();

    stats.Relayout(world, {{"Health"}, {"Speed", 5.0f}, {"Armor"}});
    ASSERT_TRUE(stats.Set(world, entity, {1.0f, 2.0f, 3.0f}));
    world.DeserializeWorld(snapshot);

    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{10.0f, 5.0f, 20.0f}));
}

TEST(StoredComponentBytes, AWorldSnapshotRestoresByNameAfterAnEqualSizeSwap)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::SnapshotSwaps", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    const std::vector<std::uint8_t> snapshot = world.SerializeWorld();

    stats.Relayout(world, {{"Armor"}, {"Health"}});
    world.DeserializeWorld(snapshot);

    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{20.0f, 10.0f}));
}

namespace
{
// Keeps the line "Armor = @@" of `stats` on `entity`, as a load does that cannot read the value: Armor has its present
// bytes as the fallback.
void KeepArmorLine(World& world, EntityHandle entity, const RelayoutComponent& stats)
{
    PreservedField line{"Stats", "Armor", "@@", stats.Id(), sizeof(float)};
    line.NamedEntities = {{"door", entity}};
    ASSERT_TRUE(CapturePreservedFieldBytes(world, entity, line, line.FallbackBytes));
    world.GetUnresolvedComponents().AddField(entity, std::move(line));
}

// The only kept line of `entity`; null when it has none or more.
const PreservedField* OnlyLineOf(const World& world, EntityHandle entity)
{
    const UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    const std::vector<PreservedField>* lines = store ? store->FieldsFor(entity) : nullptr;
    return lines && lines->size() == 1 ? &lines->front() : nullptr;
}
} // namespace

// The removal of a component takes its kept line. The snapshot from before it brings both back, and the one from after
// it leaves no line for a new component of the type.
TEST(StoredComponentBytes, AWorldSnapshotBringsAKeptLineBackWithItsComponent)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::SnapshotLine", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    KeepArmorLine(world, entity, stats);
    const std::vector<std::uint8_t> before = world.SerializeWorld();
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, stats.Id()));
    ASSERT_EQ(OnlyLineOf(world, entity), nullptr);
    const std::vector<std::uint8_t> after = world.SerializeWorld();

    world.DeserializeWorld(before);
    const PreservedField* restored = OnlyLineOf(world, entity);
    ASSERT_NE(restored, nullptr);
    EXPECT_EQ(restored->RawText, "@@");
    ASSERT_EQ(restored->NamedEntities.size(), 1u);
    EXPECT_EQ(restored->NamedEntities.front().second, entity);
    EXPECT_FALSE(IsPreservedFieldSuperseded(world, entity, *restored));

    world.DeserializeWorld(after);
    EXPECT_EQ(OnlyLineOf(world, entity), nullptr);
}

// A write to the field before the capture replaces the line: the value is the truth, also after a restore. The undo of
// the write, which comes after the restore, makes the line stand again.
TEST(StoredComponentBytes, AWorldSnapshotHoldsALineThatAWriteReplaced)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::SnapshotOldLine", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    KeepArmorLine(world, entity, stats);
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 21.0f}));
    const std::vector<std::uint8_t> before = world.SerializeWorld();
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, stats.Id()));

    world.DeserializeWorld(before);
    const PreservedField* restored = OnlyLineOf(world, entity);
    ASSERT_NE(restored, nullptr);
    EXPECT_FALSE(restored->WasReplaced) << "the mark is for a stored copy only";
    EXPECT_TRUE(IsPreservedFieldSuperseded(world, entity, *restored));
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{10.0f, 21.0f}));

    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    EXPECT_FALSE(IsPreservedFieldSuperseded(world, entity, *OnlyLineOf(world, entity)));
}

// The user gives the field a value and then the value that it had. The step between them ended the line, so the text
// does not come back with that value. A line that no write replaced stays.
TEST(StoredComponentBytes, AnEndedLineDoesNotComeBackWithTheOldValue)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::EndedLine", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    KeepArmorLine(world, entity, stats);
    ASSERT_TRUE(stats.Set(world, entity, {11.0f, 20.0f}));
    EXPECT_FALSE(EndReplacedLines(world, entity, stats.Id()));
    ASSERT_NE(OnlyLineOf(world, entity), nullptr);

    ASSERT_TRUE(stats.Set(world, entity, {11.0f, 21.0f}));
    EXPECT_TRUE(EndReplacedLines(world, entity, stats.Id()));
    ASSERT_TRUE(stats.Set(world, entity, {11.0f, 20.0f}));
    EXPECT_EQ(OnlyLineOf(world, entity), nullptr);
}

TEST(StoredComponentBytes, KeptLinesComeBackFromTheFrontOfTheirBytes)
{
    World world(nullptr);
    std::vector<PreservedField> lines{{"Stats", "Target", "\"door\""}, {"Stats", "Title", "@@"}};
    lines[0].FieldSize = sizeof(EntityHandle);
    lines[0].NamedEntities = {{"door", world.CreateEntity()}, {"gone", EntityHandle{}}};
    lines[0].WasReplaced = true;
    lines[1].FallbackText = "Gate";
    std::vector<std::uint8_t> bytes;
    WriteKeptLines(bytes, lines);
    const std::size_t size = bytes.size();
    bytes.push_back(42);

    std::span<const std::uint8_t> rest(bytes);
    std::vector<PreservedField> restored;
    ASSERT_TRUE(ReadKeptLines(rest, restored));
    ASSERT_EQ(rest.size(), 1u);
    EXPECT_EQ(rest.front(), 42);
    EXPECT_TRUE(restored == lines);

    std::span<const std::uint8_t> cut(bytes.data(), size - 1);
    std::vector<PreservedField> damaged;
    EXPECT_FALSE(ReadKeptLines(cut, damaged));
}

// A write replaced the line, and then the field leaves. The old text does not come back for the value of the user.
TEST(StoredComponentBytes, AReplacedLineWhoseFieldLeftIsGoneAfterARestore)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::LeftOldLine", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    KeepArmorLine(world, entity, stats);
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 21.0f}));
    const std::vector<std::uint8_t> before = world.SerializeWorld();
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, stats.Id()));
    stats.Relayout(world, {{"Health"}});

    world.DeserializeWorld(before);
    EXPECT_EQ(OnlyLineOf(world, entity), nullptr);
}

// The field of a kept line leaves between the capture and the restore: the line waits for a field of its name.
TEST(StoredComponentBytes, AKeptLineWhoseFieldLeftWaitsForItAfterARestore)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::LeftLine", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    KeepArmorLine(world, entity, stats);
    const std::vector<std::uint8_t> before = world.SerializeWorld();
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, stats.Id()));
    stats.Relayout(world, {{"Health"}});

    world.DeserializeWorld(before);
    const PreservedField* restored = OnlyLineOf(world, entity);
    ASSERT_NE(restored, nullptr);
    EXPECT_TRUE(restored->AwaitsField);
    EXPECT_EQ(restored->FieldSize, 0u);
    EXPECT_EQ(restored->RawText, "@@");
}

// The module of the component is not loaded, so no field table can tell where the field is. The line stays.
TEST(StoredComponentBytes, AWorldSnapshotHoldsAKeptLineOfAnUnloadedModule)
{
    constexpr const char* kModule = "StoredBytesTest::KeptLineModule";
    World world(nullptr);
    SetActiveRegistrationModule(kModule, 1);
    RelayoutComponent stats("StoredBytesTest::UnloadedLine", {{"Health"}, {"Armor"}});
    ClearActiveRegistrationModule();
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    KeepArmorLine(world, entity, stats);
    ComponentRegistry::PurgeModuleComponents(kModule, 1);
    ComponentFieldRegistry::PurgeModuleFieldTables(kModule, 1);
    ComponentFactory::PurgeModuleTypes(kModule, 1);

    const std::vector<std::uint8_t> before = world.SerializeWorld();
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, stats.Id()));
    world.DeserializeWorld(before);
    const PreservedField* restored = OnlyLineOf(world, entity);
    ASSERT_NE(restored, nullptr);
    EXPECT_EQ(restored->RawText, "@@");
}

// The bytes map straight from the captured layout to the current one, not through the layouts between.
TEST(StoredComponentBytes, AFieldThatLeftAndCameBackKeepsItsStoredValue)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::FieldReturns", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    const ComponentLayoutRevision first = CurrentLayoutRevision();
    stats.Relayout(world, {{"Health"}});
    const ComponentLayoutRevision second = CurrentLayoutRevision();
    StoredRestoreLog log;
    stats.Relayout(world, {{"Armor", 7.0f}, {"Health"}});

    ASSERT_TRUE(
        ApplyStoredComponentBytes(world, entity, stats.Id(), first, RelayoutComponent::Bytes({10.0f, 20.0f}), log));
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{20.0f, 10.0f}));
    ASSERT_TRUE(ApplyStoredComponentBytes(world, entity, stats.Id(), second, RelayoutComponent::Bytes({30.0f}), log));
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{20.0f, 30.0f})) << "the stored bytes have no Armor";
}

// Armor is removed and Speed has another type of the same size. No entity holds the component at the reload, so only
// the restore can name the values that are lost.
TEST(StoredComponentBytes, ARestoreNamesTheValuesItDropsOnceForEachType)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::DropsValues", {{"Health"}, {"Armor"}, {"Speed"}});
    const EntityHandle first = world.CreateEntity();
    const EntityHandle second = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, first, {10.0f, 20.0f, 30.0f}));
    ASSERT_TRUE(stats.Set(world, second, {11.0f, 21.0f, 31.0f}));
    const std::vector<std::uint8_t> snapshot = world.SerializeWorld();
    const ComponentLayoutRevision before = CurrentLayoutRevision();
    world.Clear();

    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    stats.Relayout(world, {{"Speed", 5.0f, FieldTypeId::Int32}, {"Health"}});
    world.DeserializeWorld(snapshot);
    Logger::Log::Flush();

    EXPECT_EQ(stats.Get(world, first), (std::vector<float>{5.0f, 10.0f}));
    EXPECT_EQ(stats.Get(world, second), (std::vector<float>{5.0f, 11.0f}));
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "StoredBytesTest::DropsValues"), 1u);
    const std::string warning = TestLog::FirstLineContaining(lines, "StoredBytesTest::DropsValues");
    EXPECT_NE(warning.find("'Armor', 'Speed'"), std::string::npos) << warning;
    EXPECT_EQ(warning.find("Health"), std::string::npos) << warning;
    EXPECT_NE(warning.find("keeps its default"), std::string::npos) << warning;

    world.DeserializeWorld(snapshot);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "StoredBytesTest::DropsValues"), 2u) << "one for each restore";

    const std::vector<std::uint8_t> stored = RelayoutComponent::Bytes({10.0f, 20.0f, 30.0f});
    std::span<const std::uint8_t> bytes(stored);
    std::vector<std::uint8_t> remapped;
    ASSERT_TRUE(StoredBytesInCurrentLayout(stats.Id(), before, bytes, remapped, nullptr, {}));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "StoredBytesTest::DropsValues"), 2u) << "a read names nothing";
}

// Armor comes with a reload after the capture and gets a value. The restore gives Health its stored value and leaves
// Armor. A component that is not there gets the default.
TEST(StoredComponentBytes, ARestoreKeepsTheValueOfAFieldThatTheStoredLayoutDidNotHave)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::LiveValue", {{"Health"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f}));
    const ComponentLayoutRevision before = CurrentLayoutRevision();
    const std::vector<std::uint8_t> stored = RelayoutComponent::Bytes({10.0f});
    stats.Relayout(world, {{"Armor", 1.0f}, {"Health"}});
    ASSERT_TRUE(stats.Set(world, entity, {21.0f, 11.0f}));

    StoredRestoreLog log;
    ASSERT_TRUE(ApplyStoredComponentBytes(world, entity, stats.Id(), before, stored, log));
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{21.0f, 10.0f}));

    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, stats.Id()));
    ASSERT_TRUE(ApplyStoredComponentBytes(world, entity, stats.Id(), before, stored, log));
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{1.0f, 10.0f}));
}

TEST(StoredComponentBytes, BytesOfAnotherSizeThanTheirLayoutAreRefused)
{
    World world(nullptr);
    RelayoutComponent stats("StoredBytesTest::WrongSize", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    const ComponentLayoutRevision before = CurrentLayoutRevision();
    stats.Relayout(world, {{"Armor"}, {"Health"}});

    StoredRestoreLog log;
    EXPECT_FALSE(ApplyStoredComponentBytes(world, entity, stats.Id(), before, RelayoutComponent::Bytes({1.0f}), log));
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{20.0f, 10.0f}));
}

TEST(StoredComponentBytes, AnUnchangedLayoutRestoresWithoutAllocation)
{
    World world(nullptr);
    RelayoutComponent stable("StoredBytesTest::Stable", {{"Health"}, {"Armor"}});
    RelayoutComponent other("StoredBytesTest::OtherChanges", {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stable.Set(world, entity, {1.0f, 2.0f}));
    const ComponentLayoutRevision revision = CurrentLayoutRevision();
    other.Relayout(world, {{"Armor"}, {"Health"}});
    const std::vector<std::uint8_t> stored = RelayoutComponent::Bytes({10.0f, 20.0f});
    StoredRestoreLog log;
    ASSERT_TRUE(ApplyStoredComponentBytes(world, entity, stable.Id(), revision, stored, log));
    ASSERT_NE(revision, CurrentLayoutRevision());

    const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    const bool restored = ApplyStoredComponentBytes(world, entity, stable.Id(), revision, stored, log);
    const auto allocations = scope.Count();

    EXPECT_TRUE(restored);
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ(stable.Get(world, entity), (std::vector<float>{10.0f, 20.0f}));
}

namespace
{
constexpr const char* kUnloadedModule = "StoredBytesPack";

// What the registrars of a module do when load `generation` of it has a component of the float fields `fields`. Each
// default is -1.
ComponentTypeId LoadModuleComponent(std::uint64_t generation, const std::string& name,
                                    const std::vector<std::string>& fields)
{
    SetActiveRegistrationModule(kUnloadedModule, generation);
    const std::vector<std::uint8_t> defaults = RelayoutComponent::Bytes(std::vector<float>(fields.size(), -1.0f));
    const ComponentRegistry::ComponentInfo* registered = ComponentRegistry::GetComponentInfo(name);
    const ComponentTypeId id =
        ComponentRegistry::RegisterBlobComponent(name, registered ? registered->Size : defaults.size());
    ComponentRegistry::UpdateComponentLayout(id, defaults);
    std::vector<FieldInfo> table;
    for (const std::string& field : fields)
    {
        const auto offset = static_cast<std::uint32_t>(table.size() * sizeof(float));
        table.push_back({field, offset, sizeof(float), FieldTypeId::Float});
    }
    ComponentFieldRegistry::RegisterOwned(id, table, name);
    ComponentFactory::RegisterDefaultBytes(id, defaults.data(), defaults.size(), false);
    ClearActiveRegistrationModule();
    return id;
}

// What a refused load leaves: no handler, no field table and no defaults of the module's types.
void UnloadModule(std::uint64_t generation)
{
    ComponentRegistry::PurgeModuleComponents(kUnloadedModule, generation);
    ComponentFieldRegistry::PurgeModuleFieldTables(kUnloadedModule, generation);
    ComponentFactory::PurgeModuleTypes(kUnloadedModule, generation);
}

// Takes a snapshot of Health = 10 and Armor = 20, reloads the module with another layout and then with `reloaded`,
// unloads it, restores the snapshot and loads the module again. Returns the values in the order of `reloaded`.
std::vector<float> ValuesRestoredWhileUnloaded(const std::string& name, const std::vector<std::string>& reloaded)
{
    World world(nullptr);
    ComponentLayoutReloadMigrator migrator;
    const ComponentTypeId id = LoadModuleComponent(1, name, {"Health", "Armor"});
    const EntityHandle entity = world.CreateEntity();
    EXPECT_TRUE(world.ApplyComponentBytesImmediate(entity, id, RelayoutComponent::Bytes({10.0f, 20.0f})));
    const std::vector<std::uint8_t> snapshot = world.SerializeWorld();

    migrator.SnapshotLayouts();
    LoadModuleComponent(2, name, {"Speed", "Armor", "Health"});
    migrator.MigrateChangedLayouts(world);
    migrator.SnapshotLayouts();
    LoadModuleComponent(3, name, reloaded);
    migrator.MigrateChangedLayouts(world);
    migrator.SnapshotLayouts();
    UnloadModule(3);
    world.DeserializeWorld(snapshot);
    LoadModuleComponent(4, name, reloaded);
    migrator.MigrateChangedLayouts(world);

    std::vector<std::uint8_t> bytes;
    EXPECT_TRUE(world.CaptureComponentBytes(entity, id, bytes));
    std::vector<float> values(bytes.size() / sizeof(float));
    std::memcpy(values.data(), bytes.data(), values.size() * sizeof(float));
    UnloadModule(4);
    return values;
}
} // namespace

TEST(StoredComponentBytes, ASnapshotFromBeforeASwapRestoresByNameWhileTheModuleIsNotLoaded)
{
    EXPECT_EQ(ValuesRestoredWhileUnloaded("StoredBytesTest::UnloadedSwap", {"Armor", "Health"}),
              (std::vector<float>{20.0f, 10.0f}));
}

TEST(StoredComponentBytes, ASnapshotFromBeforeASizeChangeRestoresByNameWhileTheModuleIsNotLoaded)
{
    EXPECT_EQ(ValuesRestoredWhileUnloaded("StoredBytesTest::UnloadedGrows", {"Health", "Speed", "Armor"}),
              (std::vector<float>{10.0f, -1.0f, 20.0f}));
}

TEST(StoredComponentBytes, AnUndoStepFromBeforeASwapRestoresByNameWhileTheModuleIsNotLoaded)
{
    World world(nullptr);
    const std::string name = "StoredBytesTest::UnloadedStep";
    RelayoutComponent stats(name, {{"Health"}, {"Armor"}});
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(stats.Set(world, entity, {10.0f, 20.0f}));
    const ComponentLayoutRevision before = CurrentLayoutRevision();
    stats.Relayout(world, {{"Armor"}, {"Health"}});
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, stats.Id()));
    ASSERT_TRUE(ComponentRegistry::UnregisterComponentForTests(stats.Id()));

    StoredRestoreLog log;
    EXPECT_TRUE(
        ApplyStoredComponentBytes(world, entity, stats.Id(), before, RelayoutComponent::Bytes({10.0f, 20.0f}), log));
    ComponentRegistry::RegisterBlobComponent(name, 2 * sizeof(float));
    EXPECT_EQ(stats.Get(world, entity), (std::vector<float>{20.0f, 10.0f}));
}

// This world never had the type, so it cannot store the values without the module.
TEST(StoredComponentBytes, ARestoreNamesAComponentThatItCannotWriteWithoutItsModuleOnce)
{
    const ComponentTypeId id = LoadModuleComponent(5, "StoredBytesTest::Unloaded", {"Health"});
    UnloadModule(5);
    World world(nullptr);
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    StoredRestoreLog log;
    for (const EntityHandle entity : {world.CreateEntity(), world.CreateEntity()})
        EXPECT_FALSE(ApplyStoredComponentBytes(world, entity, id, CurrentLayoutRevision(),
                                               RelayoutComponent::Bytes({10.0f}), log));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "'StoredBytesTest::Unloaded' were not restored: its module"), 1u);
}

TEST(StoredComponentBytes, ARestoreNamesAComponentWithoutFieldNamesThatGetsItsDefaults)
{
    World world(nullptr);
    RelayoutComponent opaque("StoredBytesTest::Opaque", {{"Value"}});
    ComponentFieldRegistry::UnregisterForTests(opaque.Id());
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(opaque.Set(world, entity, {10.0f}));
    const std::vector<std::uint8_t> snapshot = world.SerializeWorld();
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    opaque.Relayout(world, {{"Value", 5.0f}, {"Other", 6.0f}});
    world.DeserializeWorld(snapshot);
    Logger::Log::Flush();
    EXPECT_EQ(opaque.Get(world, entity), (std::vector<float>{5.0f, 6.0f}));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "'StoredBytesTest::Opaque' was restored with its defaults"), 1u);
}

// A component without members gets its first field. It had no value, so the restore has nothing to report.
TEST(StoredComponentBytes, ARestoreOfAComponentThatHadNoMembersWritesNoWarning)
{
    World world(nullptr);
    const std::string name = "StoredBytesTest::Tag";
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent(name, 1);
    const EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(world.ApplyComponentBytesImmediate(entity, id, std::vector<std::uint8_t>{0}));
    const std::vector<std::uint8_t> snapshot = world.SerializeWorld();

    const std::vector<FieldInfo> fields = {{"Strength", 0u, sizeof(float), FieldTypeId::Float}};
    const std::vector<std::uint8_t> defaults = RelayoutComponent::Bytes({5.0f});
    ComponentFieldRegistry::RegisterOwned(id, fields, name);
    ComponentFactory::RegisterDefaultBytes(id, defaults.data(), defaults.size(), true);
    const ComponentLayoutChange change{id, {}, 1, fields, defaults.size(), defaults};
    ASSERT_TRUE(World::MigrateComponentLayoutAcrossWorlds(world, change));

    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    world.DeserializeWorld(snapshot);
    Logger::Log::Flush();
    std::vector<std::uint8_t> bytes;
    EXPECT_TRUE(world.CaptureComponentBytes(entity, id, bytes));
    EXPECT_EQ(bytes, defaults);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, name), 0u);
}
