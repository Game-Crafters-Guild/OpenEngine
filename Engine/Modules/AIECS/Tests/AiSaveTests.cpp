// A scene save keeps an agent's program, schedule, cooldowns and entity cells, and a group's
// records. A load into a fresh world points the entity references at the loaded entities, so
// the loaded agent makes the same decisions as the saved one.

#include "AIECS/AiGroupKnowledge.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiOptionSetData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCells.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiGroup.h"
#include "AIECS/Components/AiTrace.h"
#include "AI/RecordStore.h"
#include "AssetCore/GUID.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Mathematics/WorldPosition.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint64 kSeed = 7;
constexpr uint16 kTargetCell = 2;
constexpr uint16 kCooldownCell = 4;
constexpr float32 kHuntScore = 0.45f;
constexpr uint32 kComparedTicks = 12;

// The sensor sees these subjects, owned by g_Owner, while g_Seeing is true.
bool g_Seeing = false;
std::array<ECS::EntityHandle, 2> g_Subjects{};
ECS::EntityHandle g_Owner;
// Where the sensor sees each subject: about 300 km out, between two 32-bit values (31.25 mm apart there).
constexpr std::array<Mathematics::WorldPosition, 2> kSeenAt{{{300000.0 + 17.0 / 1024.0, 12.5, -300000.0 - 5.0 / 1024.0},
                                                             {-299000.0 - 3.0 / 1024.0, 300000.0 + 9.0 / 1024.0, 4.25}}};

void SeeSubjects(ECS::World&, ECS::EntityHandle, AI::RecordStore& records, uint32 tick)
{
    if (!g_Seeing)
        return;
    for (size_t index = 0; index < g_Subjects.size(); ++index)
    {
        AI::RecordStore::Sighting sighting;
        sighting.Subject = g_Subjects[index].Bits();
        sighting.Owner = g_Owner.Bits();
        sighting.Position = kSeenAt[index];
        sighting.Strength = 0.5f;
        records.Observe(sighting, tick);
    }
}

// While g_SeeingWide is true, the sensor sees one subject whose id and owner use more than 32 bits.
bool g_SeeingWide = false;
constexpr uint64 kWideSubject = ~uint64{0};
constexpr uint64 kWideOwner = (uint64{1} << 32) | 5;

void SeeWideIds(ECS::World&, ECS::EntityHandle, AI::RecordStore& records, uint32 tick)
{
    if (!g_SeeingWide)
        return;
    AI::RecordStore::Sighting sighting;
    sighting.Subject = kWideSubject;
    sighting.Owner = kWideOwner;
    records.Observe(sighting, tick);
}

// kHuntScore when the entity in the agent's target cell is the entity named "Target", else 0.
void ReadTarget(const ECS::World& world, std::span<const ECS::EntityHandle> agents, std::span<float32> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
    {
        const Components::AiCellsSmall* cells = world.GetComponent<Components::AiCellsSmall>(agents[index]);
        const ECS::EntityHandle target = AIECS::ReadEntityCells(cells->Values, kTargetCell);
        const Components::Name* name = target.IsValid() ? world.GetComponent<Components::Name>(target) : nullptr;
        out[index] = name != nullptr && name->View() == "Target" ? kHuntScore : 0.0f;
    }
}

AIECS::AiTaskStatus TickHunt(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

AIECS::AiTaskStatus TickWait(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Succeeded;
}

// The scene schemas find programs in the global registry, so the test registers there once.
void RegisterOnce()
{
    static const bool registered = []
    {
        AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
        registry.RegisterInput(&ReadTarget, AIECS::AiCallThreading::CallingThread, "SaveTest.Target");
        registry.RegisterTask({.Tick = &TickHunt, .Name = "SaveTest.Hunt"});
        registry.RegisterTask({.Tick = &TickWait, .Name = "SaveTest.Wait"});
        registry.RegisterSensor(&SeeSubjects);
        registry.RegisterSensor(&SeeWideIds);
        return true;
    }();
    (void)registered;
}

// Option 0 hunts with the target score; option 1 waits at a flat 0.5 and then cools down for 10
// ticks. With a noise margin, both options wait and each decision draws between them.
uint16 CompileProgram(float32 noiseMargin)
{
    RegisterOnce();
    AIECS::AiOptionSetData data;
    data.InputNames = {"SaveTest.Target"};
    data.Options.NoiseMargin = noiseMargin;
    data.Options.Curves.push_back(AI::ResponseCurve::FromPreset(AI::CurvePreset::Linear, 1.0f, 0.0f));
    data.Options.Considerations.push_back({0.0f, 1.0f, 0, 0});
    if (noiseMargin > 0.0f)
    {
        data.TaskNames = {"SaveTest.Wait", "SaveTest.Wait"};
        data.Options.Options.push_back({.Weight = 1.0f, .ConsiderationCount = 1, .Action = 0});
        data.Options.Options.push_back({.Weight = 0.5f, .Action = 1});
    }
    else
    {
        data.TaskNames = {"SaveTest.Hunt", "SaveTest.Wait"};
        data.Options.Options.push_back({.Weight = 1.0f, .ConsiderationCount = 1, .Action = 0});
        data.Options.Options.push_back({.Weight = 0.5f, .Action = 1, .CooldownTicks = 10});
        data.CooldownCell = kCooldownCell;
    }
    data.EntityCells = {kTargetCell};
    data.StableId = GUID::Generate();
    return AIECS::AiRegistry::Get().CompileProgram(data);
}

ECS::EntityHandle CreateNamed(ECS::World& world, std::string_view name)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Name component{};
    name.copy(component.value, sizeof(component.value) - 1);
    world.AddComponentImmediate(entity, component);
    return entity;
}

ECS::EntityHandle FindNamed(ECS::World& world, std::string_view name)
{
    ECS::EntityHandle found;
    world.Query<ECS::Read<Components::Name>>().Each(
        [&found, name](ECS::EntityHandle entity, const Components::Name& entityName)
        {
            if (entityName.View() == name)
                found = entity;
        });
    return found;
}

void AddTrace(ECS::World& world, ECS::EntityHandle agent)
{
    world.AddComponentImmediate(agent, Components::AiTrace{});
}

class AiSaveTests : public testing::TestWithParam<float32>
{
protected:
    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("AiSaveTests")};
};

} // namespace

// The loaded world keeps the agent, its cells and the group's records at their exact positions, with every entity
// reference on the loaded entity, and the agent then decides as the saved agent does.
TEST_P(AiSaveTests, LoadedAgentDecidesAsTheSavedAgent)
{
    const uint16 program = CompileProgram(GetParam());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);

    AIECS::AiTestWorld saved(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = saved.GetWorld();
    // These entities go away, so the saved entities have ids that a fresh world does not give them.
    for (uint32 filler = 0; filler < 5; ++filler)
        world.DestroyEntityImmediate(world.CreateEntity());

    const ECS::EntityHandle target = CreateNamed(world, "Target");
    const ECS::EntityHandle other = CreateNamed(world, "Other");
    const ECS::EntityHandle agent = CreateNamed(world, "Agent");
    world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
    Components::AiCellsSmall cells;
    AIECS::WriteEntityCells(cells.Values, kTargetCell, target);
    world.AddComponentImmediate(agent, cells);
    const ECS::EntityHandle group = CreateNamed(world, "Group");
    Components::AiGroup groupSettings;
    groupSettings.IdsAreEntities = true;
    world.AddComponentImmediate(group, groupSettings);

    g_Subjects = {other, target};
    g_Owner = target;
    g_Seeing = true;
    saved.Step(3);
    g_Seeing = false;
    saved.Step(2);

    const std::filesystem::path path = m_Directory.Path() / "saved.scene";
    Scene::SceneWriteOptions options;
    options.writeSimulationTick = true;
    ASSERT_TRUE(Scene::WriteSceneFile(world, path, options));
    // The pair of target cells saves as one entity reference: eight cells give seven items.
    std::ifstream file(path);
    std::string line;
    while (std::getline(file, line) && line.find("AiCellsSmall.values") == std::string::npos)
        continue;
    EXPECT_EQ(std::count(line.begin(), line.end(), ','), 6) << line;

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& loadedWorld = loaded.GetWorld();
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loadedWorld, path);
    ASSERT_TRUE(result) << result.Error->message;
    Components::AiClock clock;
    clock.Seed = kSeed;
    loadedWorld.SetSingleton(clock);

    const ECS::EntityHandle loadedTarget = FindNamed(loadedWorld, "Target");
    const ECS::EntityHandle loadedOther = FindNamed(loadedWorld, "Other");
    const ECS::EntityHandle loadedAgent = FindNamed(loadedWorld, "Agent");
    const ECS::EntityHandle loadedGroup = FindNamed(loadedWorld, "Group");
    ASSERT_TRUE(loadedTarget.IsValid() && loadedOther.IsValid() && loadedAgent.IsValid() && loadedGroup.IsValid());
    ASSERT_NE(loadedTarget, target) << "the fixture needs ids that change in the load";

    const Components::AiAgent* savedAgent = world.GetComponent<Components::AiAgent>(agent);
    const Components::AiAgent* loadedAgentState = loadedWorld.GetComponent<Components::AiAgent>(loadedAgent);
    ASSERT_NE(loadedAgentState, nullptr);
    EXPECT_EQ(loadedAgentState->Program, program);
    EXPECT_EQ(loadedAgentState->PathProgram, program);
    EXPECT_EQ(loadedAgentState->NextTick, savedAgent->NextTick);
    EXPECT_EQ(loadedAgentState->DrawSeed, savedAgent->DrawSeed);
    EXPECT_EQ(loadedAgentState->PathDepth, savedAgent->PathDepth);
    EXPECT_EQ(loadedAgentState->ActivePath[0], savedAgent->ActivePath[0]);

    const Components::AiCellsSmall* loadedCells = loadedWorld.GetComponent<Components::AiCellsSmall>(loadedAgent);
    ASSERT_NE(loadedCells, nullptr);
    EXPECT_EQ(AIECS::ReadEntityCells(loadedCells->Values, kTargetCell), loadedTarget);
    const Components::AiCellsSmall* savedCells = world.GetComponent<Components::AiCellsSmall>(agent);
    EXPECT_EQ(loadedCells->Values[kCooldownCell + 1], savedCells->Values[kCooldownCell + 1]);

    const AI::RecordStore* savedRecords = AIECS::FindGroupRecords(world, group);
    const AI::RecordStore* loadedRecords = AIECS::FindGroupRecords(loadedWorld, loadedGroup);
    ASSERT_NE(savedRecords, nullptr);
    ASSERT_NE(loadedRecords, nullptr);
    ASSERT_EQ(loadedRecords->GetCount(), 2u);
    EXPECT_EQ(loadedRecords->GetSubjects()[0], loadedOther.Bits());
    EXPECT_EQ(loadedRecords->GetSubjects()[1], loadedTarget.Bits());
    for (uint32 index = 0; index < 2; ++index)
    {
        EXPECT_EQ(loadedRecords->GetFirstSeen()[index], savedRecords->GetFirstSeen()[index]);
        EXPECT_EQ(loadedRecords->GetLastSeen()[index], savedRecords->GetLastSeen()[index]);
        EXPECT_EQ(loadedRecords->GetOwners()[index], loadedTarget.Bits());
        EXPECT_FLOAT_EQ(loadedRecords->GetStrengths()[index], 0.5f);
        EXPECT_EQ(loadedRecords->GetPositions()[index], kSeenAt[index]);
    }

    AddTrace(world, agent);
    AddTrace(loadedWorld, loadedAgent);
    saved.Step(kComparedTicks);
    loaded.Step(kComparedTicks);
    const Components::AiTrace& savedTrace = *world.GetComponent<Components::AiTrace>(agent);
    const Components::AiTrace& loadedTrace = *loadedWorld.GetComponent<Components::AiTrace>(loadedAgent);
    EXPECT_EQ(savedTrace.Count, kComparedTicks);
    EXPECT_TRUE(AIECS::AiTestWorld::SameTrace(savedTrace, loadedTrace));
}

INSTANTIATE_TEST_SUITE_P(NoiseMargin, AiSaveTests, testing::Values(0.0f, 0.3f));

// A record list with one record out of the 9-field form is refused whole: the error states the form, and
// the group gets no record, also not the well-formed one. The first list fails the field count, the second
// the position item.
TEST(AiSaveRecordFormTests, AListWithOneMalformedRecordIsRefusedAndTheGroupHoldsNoRecord)
{
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("AiGroup");
    ASSERT_NE(schema, nullptr);
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle group = CreateNamed(test.GetWorld(), "Group");
    Scene::SceneReadContext context{};
    for (const char* list : {"[(1, 0, 0, (1, 2, 3), 0.5, 0, 0, 1, 1), (2, 0, 0, 1, 2, 3, 0.5, 0, 0, 1, 1)]",
                             "[(1, 0, 0, (1, 2, 3), 0.5, 0, 0, 1, 1), (2, 0, 0, (1, 2), 0.5, 0, 0, 1, 1)]"})
    {
        std::string error;
        EXPECT_FALSE(schema->ApplyProperty(test.GetWorld(), group, context, "records", list, &error)) << list;
        EXPECT_NE(error.find("(x, y, z)"), std::string::npos) << error;
        const AI::RecordStore* records = AIECS::FindGroupRecords(test.GetWorld(), group);
        EXPECT_TRUE(records == nullptr || records->GetCount() == 0) << list;
    }
}

// A save cannot name a program that has no stable id: it warns once for the program, not once per agent.
TEST(AiSaveWarningTests, ProgramWithNoStableIdWarnsOnce)
{
    RegisterOnce();
    AIECS::AiOptionSetData data;
    data.TaskNames = {"SaveTest.Wait"};
    data.Options.Options.push_back({.Action = 0});
    const uint16 program = AIECS::AiRegistry::Get().CompileProgram(data);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), kSeed);
    for (uint32 index = 0; index < 2; ++index)
        test.GetWorld().AddComponentImmediate(CreateNamed(test.GetWorld(), "Agent"),
                                              Components::AiAgent{.Program = program});

    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiSaveWarningTests")};
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        const Scene::SceneWriteOptions options;
        ASSERT_TRUE(Scene::WriteSceneFile(test.GetWorld(), directory.Path() / "saved.scene", options));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "program " + std::to_string(program) + " has no stable id"), 1u);
}

// A group without IdsAreEntities keeps record ids of all 64 bits through a save and a load.
TEST(AiSaveRecordTests, GroupKeepsSixtyFourBitRecordIds)
{
    RegisterOnce();
    AIECS::AiTestWorld saved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle group = CreateNamed(saved.GetWorld(), "Group");
    saved.GetWorld().AddComponentImmediate(group, Components::AiGroup{});
    g_SeeingWide = true;
    saved.Step(2);
    g_SeeingWide = false;

    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiSaveRecordTests")};
    const std::filesystem::path path = directory.Path() / "saved.scene";
    const Scene::SceneWriteOptions options;
    ASSERT_TRUE(Scene::WriteSceneFile(saved.GetWorld(), path, options));
    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loaded.GetWorld(), path);
    ASSERT_TRUE(result) << result.Error->message;

    const AI::RecordStore* records =
        AIECS::FindGroupRecords(loaded.GetWorld(), FindNamed(loaded.GetWorld(), "Group"));
    ASSERT_NE(records, nullptr);
    ASSERT_EQ(records->GetCount(), 1u);
    EXPECT_EQ(records->GetSubjects()[0], kWideSubject);
    EXPECT_EQ(records->GetOwners()[0], kWideOwner);
}

// The group keeps the key of its AI ticks through a save and a load into a world that gives it another entity, so
// the loaded member and a member that joins after the load decide on the ticks of the saved group.
TEST(AiSaveGroupTickTests, ASaveAndLoadKeepsTheGroupsTick)
{
    constexpr uint16 kCadence = 8;
    const uint16 program = CompileProgram(0.0f);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    Components::AiAgent member;
    member.Program = program;
    member.Cadence = kCadence;
    member.DecideWithGroup = true;

    AIECS::AiTestWorld saved(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = saved.GetWorld();
    // These entities go away, so the saved group has an id that a fresh world does not give it.
    for (uint32 filler = 0; filler < 5; ++filler)
        world.DestroyEntityImmediate(world.CreateEntity());
    const ECS::EntityHandle group = CreateNamed(world, "Group");
    world.AddComponentImmediate(group, Components::AiGroup{});
    member.Group = group;
    const ECS::EntityHandle savedMember = CreateNamed(world, "Member");
    world.AddComponentImmediate(savedMember, member);
    world.AddComponentImmediate(savedMember, Components::AiCellsSmall{});
    AddTrace(world, savedMember);
    saved.Step(kCadence);
    const uint32 savedKey = world.GetComponent<Components::AiGroup>(group)->TickKey;
    ASSERT_NE(savedKey, 0u);
    const Components::AiTrace& savedTrace = *world.GetComponent<Components::AiTrace>(savedMember);
    ASSERT_EQ(savedTrace.Count, 1u);
    const uint32 groupPhase = savedTrace.Records[0].Tick % kCadence;

    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiSaveGroupTickTests")};
    const std::filesystem::path path = directory.Path() / "saved.scene";
    Scene::SceneWriteOptions options;
    options.writeSimulationTick = true;
    ASSERT_TRUE(Scene::WriteSceneFile(world, path, options));

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& loadedWorld = loaded.GetWorld();
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loadedWorld, path);
    ASSERT_TRUE(result) << result.Error->message;
    const ECS::EntityHandle loadedGroup = FindNamed(loadedWorld, "Group");
    const ECS::EntityHandle loadedMember = FindNamed(loadedWorld, "Member");
    ASSERT_TRUE(loadedGroup.IsValid() && loadedMember.IsValid());
    ASSERT_NE(loadedGroup, group) << "the fixture needs a group entity that changes in the load";
    EXPECT_EQ(loadedWorld.GetComponent<Components::AiGroup>(loadedGroup)->TickKey, savedKey);
    EXPECT_TRUE(loadedWorld.GetComponent<Components::AiAgent>(loadedMember)->DecideWithGroup);

    member.Group = loadedGroup;
    const ECS::EntityHandle joined = CreateNamed(loadedWorld, "Joined");
    loadedWorld.AddComponentImmediate(joined, member);
    loadedWorld.AddComponentImmediate(joined, Components::AiCellsSmall{});
    AddTrace(loadedWorld, joined);
    AddTrace(loadedWorld, loadedMember);
    loaded.Step(2 * kCadence);

    const Components::AiTrace& joinedTrace = *loadedWorld.GetComponent<Components::AiTrace>(joined);
    const Components::AiTrace& memberTrace = *loadedWorld.GetComponent<Components::AiTrace>(loadedMember);
    ASSERT_EQ(joinedTrace.Count, 2u);
    ASSERT_EQ(memberTrace.Count, 2u);
    for (uint32 index = 0; index < 2; ++index)
    {
        EXPECT_EQ(joinedTrace.Records[index].Tick, memberTrace.Records[index].Tick) << index;
        EXPECT_EQ(joinedTrace.Records[index].Tick % kCadence, groupPhase) << index;
    }
}

// A quoted entity id fills two cells, so a full list that ends in a quoted id fills one cell too many.
TEST(AiSaveCellListTests, LoadRefusesAFullListThatEndsInAnEntityReference)
{
    RegisterOnce();
    constexpr uint16 kLastPair = Components::AiCellsSmall::kCount - 2;
    AIECS::AiOptionSetData data;
    data.TaskNames = {"SaveTest.Wait"};
    data.Options.Options.push_back({.Action = 0});
    data.EntityCells = {kLastPair};
    data.StableId = GUID::Generate();
    const uint16 program = AIECS::AiRegistry::Get().CompileProgram(data);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld saved(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = saved.GetWorld();
    const ECS::EntityHandle agent = CreateNamed(world, "Agent");
    world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
    Components::AiCellsSmall cells;
    AIECS::WriteEntityCells(cells.Values, kLastPair, CreateNamed(world, "Target"));
    world.AddComponentImmediate(agent, cells);
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiSaveCellListTests")};
    const std::filesystem::path path = directory.Path() / "saved.scene";
    const Scene::SceneWriteOptions options;
    ASSERT_TRUE(Scene::WriteSceneFile(world, path, options));

    // One more number in front gives the list one item for each cell, so the reference at its end has no
    // second cell.
    std::stringstream text;
    {
        std::ifstream file(path);
        text << file.rdbuf();
    }
    std::string scene = text.str();
    const size_t start = scene.find("AiCellsSmall.values");
    ASSERT_NE(start, std::string::npos);
    const size_t first = scene.find('[', start);
    const size_t end = scene.find(']', start);
    ASSERT_EQ(std::count(scene.begin() + start, scene.begin() + end, ','),
              static_cast<std::ptrdiff_t>(Components::AiCellsSmall::kCount) - 2);
    scene.insert(first + 1, "0, ");
    std::ofstream(path, std::ios::trunc) << scene;

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loaded.GetWorld(), path);
    ASSERT_TRUE(result) << result.Error->message;
    const std::vector<Scene::SceneDegradation::Skip>& skips = result.Degradation.skips;
    const auto refused = std::find_if(skips.begin(), skips.end(),
                                      [](const Scene::SceneDegradation::Skip& skip)
                                      { return skip.component == "AiCellsSmall" && skip.field == "values"; });
    ASSERT_NE(refused, skips.end());
    EXPECT_NE(refused->message.find("fills at most " + std::to_string(Components::AiCellsSmall::kCount) + " cells"),
              std::string::npos)
        << refused->message;
}

// Game code that writes a whole handle id into one entity cell leaves a pair that no handle can hold.
// The save warns once for the program and the cell, not once for each agent or each save.
TEST(AiSaveCellListTests, SaveWarnsOnceForAnEntityCellPairThatNoHandleCanHold)
{
    RegisterOnce();
    const uint16 program = CompileProgram(0.0f);
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = test.GetWorld();
    Components::AiCellsSmall cells;
    cells.Values[kTargetCell] = 1u << 20;
    for (const std::string_view name : {"First", "Second"})
    {
        const ECS::EntityHandle agent = CreateNamed(world, name);
        world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
        world.AddComponentImmediate(agent, cells);
    }

    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiSaveCellListTests")};
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        const Scene::SceneWriteOptions options;
        ASSERT_TRUE(Scene::WriteSceneFile(world, directory.Path() / "first.scene", options));
        ASSERT_TRUE(Scene::WriteSceneFile(world, directory.Path() / "second.scene", options));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "entity cell " + std::to_string(kTargetCell) + " of program " +
                                                     std::to_string(program)),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Write the entity with AIECS::WriteEntityCells"), 1u);
}
