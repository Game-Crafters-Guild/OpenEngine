// An argument that names an asset by its GUID, or a scene entity through an entity parameter that each agent gives.
// A parameter or an asset that is not there, and an agent that gives no entity or a gone entity for a read parameter,
// are refused with the state, the item and the fix.
#include "AI/StateTree/StateTreeCompileError.h"
#include "AIECS/AiArgument.h"
#include "AIECS/AiArguments.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiEntityParameters.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/AI/AiProgramLoader.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr const char* kBellGuid = "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7";

// Visit reads the bell asset and the Gate parameter; Spare is a parameter that no item reads.
constexpr const char* kPatrol = R"({
  "parameters": [
    {
      "id": 1,
      "name": "Gate"
    },
    {
      "id": 2,
      "name": "Spare"
    }
  ],
  "root": {
    "id": 1,
    "name": "Patrol",
    "tasks": [
      {
        "name": "Visit",
        "arguments": {
          "bell": {
            "asset": "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7"
          },
          "gate": {
            "parameter": 1
          }
        }
      }
    ]
  }
}
)";

// The first child that can be entered: Watch while the agent's Gate entity exists, else Lost.
constexpr const char* kWatch = R"({ "parameters": [ { "id": 7, "name": "Gate" } ],
  "root": { "id": 1, "name": "Guard", "children": [
    { "id": 2, "name": "Watch", "tasks": ["Hold"], "enterIf": { "name": "GateStands", "arguments": { "gate": { "parameter": 7 } } } },
    { "id": 3, "name": "Lost", "tasks": ["Hold"] } ] } })";

// What Visit read, in call order: the agent, its gate and the bell.
struct Visit
{
    ECS::EntityHandle Agent;
    ECS::EntityHandle Gate;
    GUID Bell;
};
std::vector<Visit> g_Visits;

AIECS::AiTaskStatus TickVisit(AIECS::AiTaskContext& context)
{
    const AIECS::AiArguments arguments = context.GetArguments();
    g_Visits.push_back({context.GetAgent(), arguments.GetEntity(1, context.GetWorld(), context.GetAgent()),
                        arguments.GetAsset(0)});
    return AIECS::AiTaskStatus::Running;
}

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

void ReadGateStands(const ECS::World& world, const AIECS::AiArguments& arguments,
                    std::span<const ECS::EntityHandle> agents, std::span<uint8> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
        out[index] = arguments.GetEntity(0, world, agents[index]).IsValid() ? 1 : 0;
}

const AIECS::AiArgument kVisitArguments[] = {
    {.Name = "bell", .Type = AIECS::AiArgumentType::Asset, .AssetKind = AssetType::Audio},
    {.Name = "gate", .Type = AIECS::AiArgumentType::Entity},
};
const AIECS::AiArgument kGateArguments[] = {{.Name = "gate", .Type = AIECS::AiArgumentType::Entity}};

void RegisterTestEntries(AIECS::AiRegistry& registry)
{
    registry.RegisterTask({nullptr, &TickVisit, nullptr, "Visit", kVisitArguments});
    registry.RegisterTask({nullptr, &TickHold, nullptr, "Hold"});
    registry.RegisterCondition(&ReadGateStands, "GateStands", kGateArguments);
}

AIECS::AiStateTreeData Parse(const char* text)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    return data;
}

ECS::EntityHandle CreateNamed(ECS::World& world, std::string_view name)
{
    Components::Name component{};
    name.copy(component.value, sizeof(component.value) - 1);
    return world.Create(component).GetHandle();
}

// An agent that runs `program` and gives `gate` for the parameter `parameter`; no entity parameters when `gate` is
// invalid.
ECS::EntityHandle AddAgent(ECS::World& world, uint16 program, uint32 parameter, ECS::EntityHandle gate)
{
    const ECS::EntityHandle agent = CreateNamed(world, "Agent");
    world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
    if (gate.IsValid())
    {
        Components::AiEntityParameters parameters;
        parameters.Set(parameter, gate);
        world.AddComponentImmediate(agent, parameters);
    }
    return agent;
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

uint16 ActiveStateId(const AIECS::AiRegistry& registry, const ECS::World& world, ECS::EntityHandle agent)
{
    const Components::AiAgent& state = *world.GetComponent<Components::AiAgent>(agent);
    if (state.PathDepth == 0)
        return 0;
    return static_cast<uint16>(
        registry.FindStateTree(state.Program)->Program.GetStates()[state.ActivePath[state.PathDepth - 1]].StableId);
}

// The errors that `step` logs.
template <typename Step>
std::vector<std::string> CaptureErrors(Step step)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    step();
    Logger::Log::Flush();
    return lines;
}

} // namespace

TEST(AiArgumentReferences, AFileReadsAnAssetAndAParameterAndWritesThemBack)
{
    const AIECS::AiStateTreeData data = Parse(kPatrol);
    ASSERT_EQ(data.Source.Parameters.size(), 2u);
    EXPECT_EQ(data.Source.Parameters[0].Id, 1u);
    EXPECT_EQ(data.Source.Parameters[0].Name, "Gate");
    const AIECS::AiStateTreeSource::Arguments& visit = data.Source.States[0].TaskArguments[0];
    const AIECS::AiArgumentValue* bell = visit.Find("bell");
    ASSERT_TRUE(bell != nullptr && std::holds_alternative<GUID>(*bell));
    EXPECT_EQ(std::get<GUID>(*bell), GUID(kBellGuid));
    const AIECS::AiArgumentValue* gate = visit.Find("gate");
    ASSERT_TRUE(gate != nullptr && std::holds_alternative<AIECS::AiEntityArgument>(*gate));
    EXPECT_EQ(std::get<AIECS::AiEntityArgument>(*gate).Parameter, 1u);

    std::string written;
    std::string error;
    ASSERT_TRUE(AIECS::WriteAiStateTree(data.Source, written, error)) << error;
    EXPECT_EQ(written, kPatrol);
}

TEST(AiArgumentReferences, EachAgentReadsTheEntityThatItGivesAndTheAssetOfTheFile)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.CompileStateTree(Parse(kPatrol));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle northGate = CreateNamed(world, "North gate");
    const ECS::EntityHandle southGate = CreateNamed(world, "South gate");
    const ECS::EntityHandle north = AddAgent(world, program, 1, northGate);
    const ECS::EntityHandle south = AddAgent(world, program, 1, southGate);
    g_Visits.clear();

    test.Step();

    ASSERT_EQ(g_Visits.size(), 2u);
    for (const Visit& visit : g_Visits)
    {
        EXPECT_EQ(visit.Gate, visit.Agent == north ? northGate : southGate);
        EXPECT_EQ(visit.Bell, GUID(kBellGuid));
    }
    EXPECT_NE(g_Visits[0].Agent, g_Visits[1].Agent);
    EXPECT_TRUE(g_Visits[0].Agent == south || g_Visits[1].Agent == south);
}

TEST(AiArgumentReferences, AnAgentThatGivesNoEntityDoesNotDecideUntilItGivesOne)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.CompileStateTree(Parse(kPatrol));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = AddAgent(world, program, 1, {});
    g_Visits.clear();

    const std::vector<std::string> errors = CaptureErrors([&test] { test.Step(3); });

    EXPECT_TRUE(g_Visits.empty());
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->PathDepth, 0u);
    EXPECT_EQ(TestLog::CountLinesContaining(
                  errors, "Patrol (state 1) gives the task 'Visit' (task 1) the parameter 'Gate' (id 1), and the agent "
                          "gives no entity for it. Give it one: AiEntityParameters.entities = [(1, \"<entity id>\")] in "
                          "the agent's scene block, or, in code, add to the agent an AiEntityParameters filled with "
                          "Set(1, entity)."),
              1u);

    // The game adds the component, and the change of the agent's entities asks for a new check.
    Components::AiEntityParameters parameters;
    parameters.Set(1, CreateNamed(world, "Gate"));
    world.AddComponentImmediate(agent, parameters);
    const ECS::EntityHandle gate = parameters.Entities[0];
    test.Step();

    ASSERT_EQ(g_Visits.size(), 1u);
    EXPECT_EQ(g_Visits[0].Gate, gate);
}

TEST(AiArgumentReferences, AnEntityThatIsGoneWhenTheProgramStartsIsRefusedWithTheStateTheItemAndTheFix)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.CompileStateTree(Parse(kPatrol));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle gate = CreateNamed(world, "Gate");
    const ECS::EntityHandle agent = AddAgent(world, program, 1, gate);
    world.DestroyEntityImmediate(gate);
    g_Visits.clear();

    const std::vector<std::string> errors = CaptureErrors([&test] { test.Step(2); });

    EXPECT_TRUE(g_Visits.empty());
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->PathDepth, 0u);
    EXPECT_EQ(TestLog::CountLinesContaining(
                  errors, "Patrol (state 1) gives the task 'Visit' (task 1) the parameter 'Gate' (id 1), and the entity "
                          "that the agent gives for it is gone. Give the agent an entity of the scene for parameter 1 "
                          "in AiEntityParameters."),
              1u);
}

TEST(AiArgumentReferences, AnEntityDestroyedAfterTheProgramStartsReadsAsAnInvalidHandle)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.CompileStateTree(Parse(kWatch));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle gate = CreateNamed(world, "Gate");
    const ECS::EntityHandle agent = AddAgent(world, program, 7, gate);
    test.Step();
    ASSERT_EQ(ActiveStateId(registry, world, agent), 2u);

    world.DestroyEntityImmediate(gate);
    // Restart, so the decision enters the first child that it can enter again.
    world.GetComponentForWrite<Components::AiAgent>(agent)->RestartRequested = true;
    std::vector<std::string> errors = CaptureErrors([&test] { test.Step(); });

    EXPECT_EQ(ActiveStateId(registry, world, agent), 3u);
    EXPECT_TRUE(errors.empty()) << errors.front();
}

TEST(AiArgumentReferences, AnAgentThatGivesItsPairsInAnotherOrderThanTheFileReadsEachByItsId)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.CompileStateTree(Parse(kPatrol));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle spare = CreateNamed(world, "Spare");
    const ECS::EntityHandle gate = CreateNamed(world, "Gate");
    const ECS::EntityHandle agent = AddAgent(world, program, 2, spare);
    world.GetComponentForWrite<Components::AiEntityParameters>(agent)->Set(1, gate);
    g_Visits.clear();

    test.Step();

    ASSERT_EQ(g_Visits.size(), 1u);
    EXPECT_EQ(g_Visits[0].Gate, gate);
}

namespace
{

// Spare comes before Gate, and no item reads Gate.
constexpr const char* kGuardBeforeReload = R"({ "parameters": [ { "id": 1, "name": "Spare" }, { "id": 7, "name": "Gate" } ],
  "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": "Watch", "tasks": ["Hold"] } ] } })";
// The parameters in the other order. Watch gets the children Near, while the Gate entity exists, and Far, so the
// remap of the reload descends into Watch and reads the Gate parameter.
constexpr const char* kGuardAfterReload = R"({ "parameters": [ { "id": 7, "name": "Gate" }, { "id": 1, "name": "Spare" } ],
  "root": { "id": 1, "name": "Guard", "children": [ { "id": 2, "name": "Watch", "tasks": ["Hold"], "children": [
    { "id": 3, "name": "Near", "tasks": ["Hold"],
      "enterIf": { "name": "GateStands", "arguments": { "gate": { "parameter": 7 } } } },
    { "id": 4, "name": "Far", "tasks": ["Hold"] } ] } ] } })";

void WriteText(const std::filesystem::path& path, std::string_view text)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
}

} // namespace

TEST(AiArgumentReferences, AReloadThatSwapsTwoParametersReadsTheEntityOfEachParameterInTheRemap)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiArgumentReferenceTests")};
    const std::filesystem::path path = directory.Path() / "guard.scribe";
    WriteText(path, kGuardBeforeReload);
    const auto asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), path);
    ASSERT_TRUE(asset->Load());
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.LoadStateTree(asset);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle gate = CreateNamed(world, "Gate");
    const ECS::EntityHandle agent = AddAgent(world, program, 1, CreateNamed(world, "Spare"));
    world.GetComponentForWrite<Components::AiEntityParameters>(agent)->Set(7, gate);
    test.Step();
    ASSERT_EQ(ActiveStateId(registry, world, agent), 2u);

    WriteText(path, kGuardAfterReload);
    ASSERT_EQ(asset->Reload(), ReloadOutcome::Reloaded);
    const std::vector<std::string> errors = CaptureErrors([&test] { test.Step(); });

    EXPECT_EQ(ActiveStateId(registry, world, agent), 3u) << "the remap read no Gate entity and entered Far";
    EXPECT_TRUE(errors.empty()) << errors.front();
}

namespace
{

// Visit reads the Gate parameter; no item reads Post.
constexpr const char* kPatrolBeforeReload = R"({ "parameters": [ { "id": 1, "name": "Gate" }, { "id": 2, "name": "Post" } ],
  "root": { "id": 1, "name": "Patrol", "tasks": [ { "name": "Visit", "arguments": {
    "bell": { "asset": "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7" }, "gate": { "parameter": 1 } } } ] } })";
// Visit reads the Post parameter now.
constexpr const char* kPatrolAfterReload = R"({ "parameters": [ { "id": 1, "name": "Gate" }, { "id": 2, "name": "Post" } ],
  "root": { "id": 1, "name": "Patrol", "tasks": [ { "name": "Visit", "arguments": {
    "bell": { "asset": "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7" }, "gate": { "parameter": 2 } } } ] } })";

} // namespace

TEST(AiArgumentReferences, AReloadThatReadsAParameterThatTheAgentDoesNotGiveRefusesTheAgentOnce)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiArgumentReferenceTests")};
    const std::filesystem::path path = directory.Path() / "patrol.scribe";
    WriteText(path, kPatrolBeforeReload);
    const auto asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), path);
    ASSERT_TRUE(asset->Load());
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.LoadStateTree(asset);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = AddAgent(world, program, 1, CreateNamed(world, "Gate"));
    g_Visits.clear();
    test.Step();
    ASSERT_EQ(g_Visits.size(), 1u);
    const uint8 depth = world.GetComponent<Components::AiAgent>(agent)->PathDepth;

    WriteText(path, kPatrolAfterReload);
    ASSERT_EQ(asset->Reload(), ReloadOutcome::Reloaded);
    g_Visits.clear();
    const std::vector<std::string> errors = CaptureErrors([&test] { test.Step(3); });

    EXPECT_TRUE(g_Visits.empty()) << "the agent decided with a parameter that it does not give";
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->PathDepth, depth);
    EXPECT_EQ(TestLog::CountLinesContaining(
                  errors, "Patrol (state 1) gives the task 'Visit' (task 1) the parameter 'Post' (id 2), and the agent "
                          "gives no entity for it."),
              1u);
}

TEST(AiArgumentReferences, AParameterThatTheProgramDoesNotHaveIsRefusedWithTheStateTheItemAndTheFix)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const AIECS::AiStateTreeData data =
        Parse(R"({ "parameters": [ { "id": 1, "name": "Gate" } ], "root": { "id": 1, "name": "Patrol", "tasks": [
        { "name": "Visit", "arguments": { "bell": { "asset": "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7" },
                                          "gate": { "parameter": 4 } } } ] } })");

    const std::vector<AI::StateTreeCompileError> refusals = registry.CheckStateTreeArguments(data.Source);

    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].Message,
              "Patrol (state 1) gives the task 'Visit' (task 1) { \"parameter\": 4 } for the argument 'gate', but the "
              "program has no parameter 4. Add { \"id\": 4, \"name\": \"<name>\" } to \"parameters\", or use one of its "
              "parameters: 1 (Gate).");
    EXPECT_EQ(refusals[0].StateId, 1u);
    EXPECT_EQ(refusals[0].Item, AI::StateTreeCompileItem::Task);
    EXPECT_EQ(refusals[0].ItemIndex, 0u);
}

namespace
{

// A file with the parameters `parameters` and one Visit task with the arguments `arguments`.
std::string PatrolFile(const std::string& parameters, const std::string& arguments)
{
    return R"({ "parameters": )" + parameters + R"(, "root": { "id": 1, "tasks": [ { "name": "Visit", "arguments": )" +
           arguments + " } ] } }";
}

constexpr const char* kOneParameter = R"([ { "id": 1, "name": "Gate" } ])";
constexpr const char* kGoodArguments = R"({ "bell": { "asset": "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7" },
                                          "gate": { "parameter": 1 } })";

// Nine parameters: one more than a program has.
std::string NineParameters()
{
    std::string list = "[";
    for (int id = 1; id <= 9; ++id)
        list += (id > 1 ? ", " : "") + std::string(R"({ "id": )") + std::to_string(id) + R"(, "name": "P)" +
                std::to_string(id) + R"(" })";
    return list + "]";
}

} // namespace

TEST(AiArgumentReferences, AWrongParameterListOrReferenceValueIsRefusedWithItsFieldAndTheFix)
{
    const std::string forms = ": the value is not a number, a whole number from 0 to 4294967295, a list of three "
                              "numbers, { \"asset\": \"<GUID>\" } or { \"parameter\": <id> }. Write a value such as 40, "
                              "0.5, [1, 0, 2], { \"asset\": \"3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7\" } or "
                              "{ \"parameter\": 1 }.";
    struct Case
    {
        std::string Text;
        std::string Error;
    };
    const Case cases[] = {
        {PatrolFile("3", kGoodArguments),
         "parameters: the value is not a list. Write it as [ { \"id\": 1, \"name\": \"Gate\" } ]."},
        {PatrolFile(NineParameters(), kGoodArguments),
         "parameters: the program has 9 entity parameters; the limit is 8. Remove parameters or split the program."},
        {PatrolFile(R"([ { "name": "Gate" } ])", kGoodArguments),
         "parameters[0]: the parameter has no 'id'. Give it a number that no other parameter uses."},
        {PatrolFile(R"([ { "id": 1, "name": "Gate" }, { "id": 1, "name": "Post" } ])", kGoodArguments),
         "parameters[1]: another parameter has the id 1. Give each parameter an id and a name of its own."},
        {PatrolFile(R"([ { "id": 1, "name": "Gate" }, { "id": 2, "name": "Gate" } ])", kGoodArguments),
         "parameters[1]: another parameter has the name 'Gate'. Give each parameter an id and a name of its own."},
        {PatrolFile(R"([ { "id": "one", "name": "Gate" } ])", kGoodArguments),
         "parameters[0]: 'id' is not a whole number from 0 to 4294967295."},
        {PatrolFile(kOneParameter, R"({ "gate": { "asset": "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7", "parameter": 1 } })"),
         "root.tasks[0].arguments.gate" + forms},
        {PatrolFile(kOneParameter, R"({ "bell": { "asset": "not a guid" } })"),
         "root.tasks[0].arguments.bell.asset: the value is not the GUID of an asset. Write the asset's GUID, such as "
         "\"3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7\"."},
        {PatrolFile(kOneParameter, R"({ "gate": { "parameter": 1.5 } })"),
         "root.tasks[0].arguments.gate: 'parameter' is not a whole number from 0 to 4294967295."},
    };
    for (const Case& refused : cases)
    {
        AIECS::AiStateTreeData data;
        std::string error;
        EXPECT_FALSE(AIECS::ParseAiStateTree(refused.Text, data, error)) << refused.Text;
        EXPECT_EQ(error, refused.Error) << refused.Text;
    }
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(PatrolFile(kOneParameter, kGoodArguments), data, error)) << error;
}

namespace
{

// The engine's asset manager and program loader, with the asset `guid` of `type` in the project.
class ProjectAssets
{
public:
    ProjectAssets(AIECS::AiRegistry& registry, const GUID& guid, AssetType type)
    {
        EXPECT_TRUE(m_Assets.Initialize(&m_ReadQueue));
        AssetMetadata metadata;
        metadata.Guid = guid;
        metadata.Type = type;
        metadata.Path = m_Directory.Path() / "bell.wav";
        EXPECT_TRUE(m_Assets.GetRegistry().RegisterAssetMetadata(metadata));
        m_Loader = std::make_unique<AIECS::AiProgramLoader>(registry, m_Assets);
    }
    ~ProjectAssets()
    {
        m_Loader.reset();
        m_Assets.Shutdown();
    }

private:
    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("AiArgumentReferenceTests")};
    JobSystem::WorkStealingThreadPool m_Pool{1};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    AssetManager m_Assets;
    std::unique_ptr<AIECS::AiProgramLoader> m_Loader;
};

} // namespace

TEST(AiArgumentReferences, AnAssetThatTheProjectDoesNotHaveIsRefusedWithTheStateTheItemAndTheFix)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const ProjectAssets assets(registry, GUID::Generate(), AssetType::Audio);
    const AIECS::AiStateTreeData data = Parse(kPatrol);

    const std::vector<AI::StateTreeCompileError> refusals = registry.CheckStateTreeArguments(data.Source);

    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].Message,
              std::string("Patrol (state 1) gives the task 'Visit' (task 1) { \"asset\": \"") + kBellGuid +
                  "\" } for the argument 'bell', but the project has no asset with this GUID. Add the asset to the "
                  "project, or choose an asset that it has.");
    EXPECT_EQ(refusals[0].Item, AI::StateTreeCompileItem::Task);
    const std::vector<std::string> errors =
        CaptureErrors([&registry, &data] { EXPECT_EQ(registry.CompileStateTree(data), Components::AiAgent::kNoProgram); });
    EXPECT_EQ(TestLog::CountLinesContaining(errors, refusals[0].Message), 1u);
}

TEST(AiArgumentReferences, AnAssetOfAnotherTypeThanTheArgumentTakesIsRefused)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const ProjectAssets assets(registry, GUID(kBellGuid), AssetType::Texture);

    const std::vector<AI::StateTreeCompileError> refusals = registry.CheckStateTreeArguments(Parse(kPatrol).Source);

    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_NE(refusals[0].Message.find("for the argument 'bell', which takes an asset of type Audio, but the asset is "
                                       "of type Texture. Choose an asset of type Audio."),
              std::string::npos)
        << refusals[0].Message;
}

TEST(AiArgumentReferences, AnAssetThatTheProjectHasCompiles)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const ProjectAssets assets(registry, GUID(kBellGuid), AssetType::Audio);

    EXPECT_NE(registry.CompileStateTree(Parse(kPatrol)), Components::AiAgent::kNoProgram);
}

TEST(AiArgumentReferences, ARegistrationOfAnEntityArgumentWithADefaultIsRefused)
{
    AIECS::AiRegistry registry;
    const AIECS::AiArgument withDefault[] = {
        {.Name = "gate", .Type = AIECS::AiArgumentType::Entity, .Default = AIECS::AiEntityArgument{1}}};
    uint16 id = 0;
    const std::vector<std::string> errors =
        CaptureErrors([&registry, &id, &withDefault]
                      { id = registry.RegisterTask({nullptr, &TickHold, nullptr, "Bad", withDefault}); });
    EXPECT_EQ(id, AIECS::AiRegistry::kNoId);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "the Entity argument 'gate' of the task 'Bad' has a default"), 1u);
}

namespace
{

// The scene schemas find programs in the global registry, so the scene test registers there once.
void RegisterOnce()
{
    static const bool registered = []
    {
        AIECS::AiRegistry::Get().RegisterTask(
            {.Tick = &TickVisit, .Name = "ReferenceTest.Visit", .Arguments = kVisitArguments});
        return true;
    }();
    (void)registered;
}

} // namespace

TEST(AiArgumentReferences, ASceneSaveAndLoadKeepTheEntityOfEachParameter)
{
    RegisterOnce();
    AIECS::AiStateTreeData data = Parse(R"({ "parameters": [ { "id": 1, "name": "Gate" } ],
      "root": { "id": 1, "name": "Patrol", "tasks": [ { "name": "ReferenceTest.Visit", "arguments": {
        "bell": { "asset": "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7" }, "gate": { "parameter": 1 } } } ] } })");
    data.StableId = GUID::Generate();
    const uint16 program = AIECS::AiRegistry::Get().CompileStateTree(data);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld saved(AIECS::AiRegistry::Get(), 3);
    ECS::World& world = saved.GetWorld();
    // These entities go away, so the saved entities have ids that a fresh world does not give them.
    for (uint32 filler = 0; filler < 5; ++filler)
        world.DestroyEntityImmediate(world.CreateEntity());
    const ECS::EntityHandle gate = CreateNamed(world, "Gate");
    AddAgent(world, program, 1, gate);
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiArgumentReferenceTests")};
    const std::filesystem::path path = directory.Path() / "saved.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, path, Scene::SceneWriteOptions{}));

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), 3);
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loaded.GetWorld(), path);
    ASSERT_TRUE(result) << result.Error->message;
    const ECS::EntityHandle loadedGate = FindNamed(loaded.GetWorld(), "Gate");
    ASSERT_TRUE(loadedGate.IsValid());
    ASSERT_NE(loadedGate, gate) << "the fixture needs ids that change in the load";
    g_Visits.clear();
    loaded.Step();

    ASSERT_EQ(g_Visits.size(), 1u);
    EXPECT_EQ(g_Visits[0].Gate, loadedGate);
}

namespace
{

ECS::EntityHandle FindTagged(ECS::World& world, std::string_view tag)
{
    ECS::EntityHandle found;
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&found, tag](ECS::EntityHandle entity, const Components::SceneEntityTag& entityTag)
        {
            if (entityTag.View() == tag)
                found = entity;
        });
    return found;
}

} // namespace

TEST(AiArgumentReferences, OnePrefabPlacedTwoTimesGivesEachGuardTheGateOfItsOwnCopy)
{
    RegisterOnce();
    AIECS::AiStateTreeData data = Parse(R"({ "parameters": [ { "id": 1, "name": "Gate" } ],
      "root": { "id": 1, "name": "Patrol", "tasks": [ { "name": "ReferenceTest.Visit", "arguments": {
        "bell": { "asset": "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7" }, "gate": { "parameter": 1 } } } ] } })");
    data.StableId = GUID::Generate();
    ASSERT_NE(AIECS::AiRegistry::Get().CompileStateTree(data), Components::AiAgent::kNoProgram);
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiArgumentReferenceTests")};
    // The guard's line names the prefab's own gate: each copy resolves it under its own instance id.
    WriteText(directory.Path() / "Post.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Post\"\n"
                                                "[entity id=\"gate\" parent=\"root\"]\nName.value = \"Gate\"\n"
                                                "[entity id=\"guard\" parent=\"root\"]\nName.value = \"Guard\"\n"
                                                "AiAgent.program = \"" + data.StableId.ToString() + "\"\n"
                                                "AiEntityParameters.entities = [(1, \"gate\")]\n");
    const std::filesystem::path scene = directory.Path() / "Posts.scene";
    WriteText(scene, "[scene name=\"Posts\" version=1]\n[resource id=\"post\" path=\"Post.prefab\"]\n\n"
                     "[prefab id=\"north\" source=\"post\"]\n\n[prefab id=\"south\" source=\"post\"]\n");
    Scene::SceneReadOptions options;
    options.AssetRootOverride = directory.Path();
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), 3);
    ECS::World& world = test.GetWorld();
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, scene, options);
    ASSERT_TRUE(result) << result.Error->message;
    const ECS::EntityHandle northGuard = FindTagged(world, "north.guard");
    const ECS::EntityHandle northGate = FindTagged(world, "north.gate");
    const ECS::EntityHandle southGuard = FindTagged(world, "south.guard");
    const ECS::EntityHandle southGate = FindTagged(world, "south.gate");
    ASSERT_TRUE(northGuard.IsValid() && northGate.IsValid() && southGuard.IsValid() && southGate.IsValid());
    ASSERT_NE(northGate, southGate);
    g_Visits.clear();

    test.Step();

    ASSERT_EQ(g_Visits.size(), 2u);
    for (const Visit& visit : g_Visits)
        EXPECT_EQ(visit.Gate, visit.Agent == northGuard ? northGate : southGate);
    EXPECT_TRUE(g_Visits[0].Agent == southGuard || g_Visits[1].Agent == southGuard);
}
