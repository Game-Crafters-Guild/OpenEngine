// The arguments of a task and a condition: a state-tree program file gives them, the registry knows each argument's
// name, type and default, refuses a wrong or missing argument with the state, the item and the fix, and resolves the
// values when the program compiles, so that a task and a condition read plain values when they run.
#include "AI/StateTree/StateTreeCompileError.h"
#include "AI/StateTree/StateTreeDefinition.h"
#include "AIECS/AiArgument.h"
#include "AIECS/AiArguments.h"
#include "AIECS/AiProgram.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiScriptTask/AiScriptArgumentBytes.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiEntityParameters.h"
#include "AssetCore/GUID.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "EngineLogCapture.h"

#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

using namespace GameEngine;

namespace
{

// Each kind of item with arguments, and a task with none.
constexpr const char* kGuard = R"({
  "root": {
    "id": 1,
    "name": "Guard",
    "enterIf": {
      "name": "Above",
      "arguments": {
        "threshold": 0.25
      }
    },
    "tasks": [
      "Idle",
      {
        "name": "Wait",
        "arguments": {
          "ticks": 40
        }
      },
      {
        "name": "Walk",
        "arguments": {
          "speed": 2,
          "to": [
            1.0,
            0.0,
            -2.5
          ]
        }
      }
    ],
    "transitions": [
      {
        "to": 1,
        "on": "condition",
        "condition": {
          "name": "Above",
          "arguments": {
            "threshold": 0.75
          }
        }
      }
    ],
    "modifiers": [
      {
        "kind": "abortIf",
        "condition": {
          "name": "Above",
          "arguments": {
            "threshold": 0.9
          }
        }
      }
    ]
  }
}
)";

// The first child that can be entered is the agent's state: High above 0.7, Mid above 0.3, else Low. Twin, after Low,
// is never entered; it uses Mid's values again.
constexpr const char* kBands = R"({ "root": { "id": 1, "name": "Bands", "children": [
    { "id": 2, "name": "High", "tasks": ["Idle"], "enterIf": { "name": "Above", "arguments": { "threshold": 0.7 } } },
    { "id": 3, "name": "Mid", "tasks": ["Idle"], "enterIf": { "name": "Above", "arguments": { "threshold": 0.3 } } },
    { "id": 4, "name": "Low", "tasks": ["Idle"] },
    { "id": 5, "name": "Twin", "tasks": ["Idle"], "enterIf": { "name": "Above", "arguments": { "threshold": 0.3 } } }
  ] } })";

// Two states that run Wait with other values, then the default.
constexpr const char* kWaits = R"({ "root": { "id": 1, "name": "Shift", "policy": "sequence", "children": [
    { "id": 2, "name": "Short", "tasks": [ { "name": "Wait", "arguments": { "ticks": 2 } } ] },
    { "id": 3, "name": "Long", "tasks": [ { "name": "Wait", "arguments": { "ticks": 3 } } ] },
    { "id": 4, "name": "Plain", "tasks": ["Wait"] } ] } })";

// Each state uses an argument in a way the registry refuses.
constexpr const char* kRefused = R"({ "root": { "id": 1, "name": "Guard", "children": [
    { "id": 2, "name": "Typo", "tasks": [ "Idle", { "name": "Wait", "arguments": { "tick": 4 } } ] },
    { "id": 3, "name": "Half", "tasks": [ { "name": "Wait", "arguments": { "ticks": 2.5 } } ] },
    { "id": 4, "name": "Lost", "transitions": [ { "to": 2, "on": "condition", "condition": "Above" } ] },
    { "id": 5, "name": "Extra", "modifiers": [ { "kind": "abortIf",
        "condition": { "name": "Above", "arguments": { "threshold": 0.5, "margin": 1 } } } ] },
    { "id": 6, "name": "Flat", "tasks": [ { "name": "Walk", "arguments": { "to": 4 } } ] } ] } })";

// A test value of each agent: Above compares it with its threshold.
struct TestLevel
{
    float32 Value = 0.0f;
};

// What the Wait and Probe tasks read, in call order. One agent runs the programs that use them.
std::vector<uint32> g_WaitTicks;
std::vector<float32> g_ProbeValues;

AIECS::AiTaskStatus TickIdle(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

// Succeeds at once and records its ticks argument.
AIECS::AiTaskStatus TickWait(AIECS::AiTaskContext& context)
{
    g_WaitTicks.push_back(context.GetArguments().GetWholeNumber(0));
    return AIECS::AiTaskStatus::Succeeded;
}

AIECS::AiTaskStatus TickProbe(AIECS::AiTaskContext& context)
{
    g_ProbeValues.push_back(context.GetArguments().GetNumber(0));
    return AIECS::AiTaskStatus::Running;
}

// The argument counts that the Exit of the Probe task saw, in call order.
std::vector<size_t> g_ExitArgumentCounts;

void ExitCountArguments(AIECS::AiTaskContext& context, AIECS::AiTaskExitReason)
{
    g_ExitArgumentCounts.push_back(context.GetArguments().GetCount());
}

void ReadAbove(const ECS::World& world, const AIECS::AiArguments& arguments, std::span<const ECS::EntityHandle> agents,
               std::span<uint8> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
        out[index] = world.GetComponent<TestLevel>(agents[index])->Value > arguments.GetNumber(0) ? 1 : 0;
}

const AIECS::AiArgument kWaitArguments[] = {
    {.Name = "ticks", .Type = AIECS::AiArgumentType::WholeNumber, .Default = uint32{20}, .Caption = "Wait time",
     .Unit = "ticks"},
};
const AIECS::AiArgument kWalkArguments[] = {
    {.Name = "to", .Type = AIECS::AiArgumentType::Vector3, .Caption = "Destination", .Unit = "m"},
    {.Name = "speed", .Type = AIECS::AiArgumentType::Number, .Default = 1.5f},
};
const AIECS::AiArgument kAboveArguments[] = {
    {.Name = "threshold", .Type = AIECS::AiArgumentType::Number, .Caption = "Level"},
};

// A registry with the tasks Idle, Wait and Walk and the condition Above.
void RegisterTestEntries(AIECS::AiRegistry& registry)
{
    registry.RegisterTask({nullptr, &TickIdle, nullptr, "Idle"});
    registry.RegisterTask({nullptr, &TickWait, nullptr, "Wait", kWaitArguments});
    registry.RegisterTask({nullptr, &TickIdle, nullptr, "Walk", kWalkArguments});
    registry.RegisterCondition(&ReadAbove, "Above", kAboveArguments);
}

AIECS::AiStateTreeData Parse(const char* text)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    return data;
}

ECS::EntityHandle AddAgent(ECS::World& world, uint16 program, float32 level)
{
    Components::AiAgent agent;
    agent.Program = program;
    return world.Create(agent, TestLevel{level}).GetHandle();
}

uint16 ActiveState(const ECS::World& world, ECS::EntityHandle entity)
{
    const Components::AiAgent& agent = *world.GetComponent<Components::AiAgent>(entity);
    return agent.PathDepth > 0 ? agent.ActivePath[agent.PathDepth - 1] : Components::AiAgent::kNoState;
}

uint32 WholeNumber(const AIECS::AiStateTreeSource::Arguments& arguments, const std::string& name)
{
    const AIECS::AiArgumentValue* value = arguments.Find(name);
    return value != nullptr && std::holds_alternative<uint32>(*value) ? std::get<uint32>(*value) : 0xFFFFFFFFu;
}

float32 Number(const AIECS::AiStateTreeSource::Arguments& arguments, const std::string& name)
{
    const AIECS::AiArgumentValue* value = arguments.Find(name);
    return value != nullptr && std::holds_alternative<float32>(*value) ? std::get<float32>(*value) : -1.0f;
}

} // namespace

TEST(AiArguments, AFileWithArgumentsReadsTheValuesOfEachItemAndWritesThemBack)
{
    const AIECS::AiStateTreeData data = Parse(kGuard);
    ASSERT_EQ(data.Source.States.size(), 1u);
    const AIECS::AiStateTreeSource::StateText& text = data.Source.States[0];
    EXPECT_EQ(Number(text.EnterIfArguments, "threshold"), 0.25f);
    ASSERT_EQ(text.TaskArguments.size(), 3u);
    EXPECT_TRUE(text.TaskArguments[0].Empty());
    EXPECT_EQ(WholeNumber(text.TaskArguments[1], "ticks"), 40u);
    EXPECT_EQ(WholeNumber(text.TaskArguments[2], "speed"), 2u);
    const AIECS::AiArgumentValue* to = text.TaskArguments[2].Find("to");
    ASSERT_TRUE(to != nullptr && std::holds_alternative<Mathematics::Vector3>(*to));
    EXPECT_EQ(std::get<Mathematics::Vector3>(*to).z, -2.5f);
    ASSERT_EQ(text.TransitionArguments.size(), 1u);
    EXPECT_EQ(Number(text.TransitionArguments[0], "threshold"), 0.75f);
    ASSERT_EQ(text.ModifierArguments.size(), 1u);
    EXPECT_EQ(Number(text.ModifierArguments[0], "threshold"), 0.9f);

    // The writer keeps each value's form, and writes a task with no argument as its name.
    std::string written;
    std::string error;
    ASSERT_TRUE(AIECS::WriteAiStateTree(data.Source, written, error)) << error;
    EXPECT_EQ(written, kGuard);
}

TEST(AiArguments, AValueThatIsNotANumberOrThreeNumbersIsRefusedWithItsField)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_FALSE(AIECS::ParseAiStateTree(
        R"({ "root": { "id": 1, "tasks": [ { "name": "Wait", "arguments": { "ticks": "soon" } } ] } })", data, error));
    EXPECT_EQ(error, "root.tasks[0].arguments.ticks: the value is not a number, a whole number from 0 to 4294967295, a "
                     "list of three numbers, { \"asset\": \"<GUID>\" } or { \"parameter\": <id> }. Write a value "
                     "such as 40, 0.5, [1, 0, 2], { \"asset\": \"3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7\" } or "
                     "{ \"parameter\": 1 }.");
    EXPECT_FALSE(AIECS::ParseAiStateTree(R"({ "root": { "id": 1, "enterIf": { "name": "Above", "values": {} } } })",
                                         data, error));
    EXPECT_EQ(error, "root.enterIf: the field 'values' is not in the format. Use one of name, arguments.");
}

TEST(AiArguments, TheRegistryGivesTheNameTypeDefaultCaptionAndUnitOfEachArgument)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);

    const std::vector<AIECS::AiRegistry::NamedArgument> walk = registry.GetTaskArguments("Walk");
    ASSERT_EQ(walk.size(), 2u);
    EXPECT_EQ(walk[0].Name, "to");
    EXPECT_EQ(walk[0].Type, AIECS::AiArgumentType::Vector3);
    EXPECT_FALSE(walk[0].Default.has_value());
    EXPECT_EQ(walk[0].Caption, "Destination");
    EXPECT_EQ(walk[0].Unit, "m");
    EXPECT_EQ(walk[1].Name, "speed");
    ASSERT_TRUE(walk[1].Default.has_value());
    EXPECT_EQ(std::get<float32>(*walk[1].Default), 1.5f);
    const std::vector<AIECS::AiRegistry::NamedArgument> above = registry.GetConditionArguments("Above");
    ASSERT_EQ(above.size(), 1u);
    EXPECT_EQ(above[0].Name, "threshold");
    EXPECT_EQ(above[0].Caption, "Level");
    EXPECT_TRUE(registry.GetTaskArguments("Idle").empty());
    EXPECT_TRUE(registry.GetTaskArguments("Fly").empty());
}

TEST(AiArguments, ARegistrationWithABadArgumentIsRefused)
{
    const AIECS::AiArgument unnamed[] = {{.Type = AIECS::AiArgumentType::Number}};
    const AIECS::AiArgument twice[] = {{.Name = "ticks", .Default = 1.0f}, {.Name = "ticks", .Default = 2.0f}};
    const AIECS::AiArgument mistyped[] = {{.Name = "ticks", .Type = AIECS::AiArgumentType::WholeNumber, .Default = 2.5f}};
    struct Case
    {
        std::span<const AIECS::AiArgument> Arguments;
        const char* Words;
    };
    for (const Case& bad : {Case{unnamed, "argument 0 of the task 'Bad' has no name"},
                            Case{twice, "the task 'Bad' has two arguments named 'ticks'"},
                            Case{mistyped, "the default of the argument 'ticks' of the task 'Bad' is not a whole number"}})
    {
        AIECS::AiRegistry registry;
        std::vector<std::string> lines;
        uint16 id = 0;
        {
            TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
            id = registry.RegisterTask({nullptr, &TickIdle, nullptr, "Bad", bad.Arguments});
            Logger::Log::Flush();
        }
        EXPECT_EQ(id, AIECS::AiRegistry::kNoId) << bad.Words;
        EXPECT_EQ(TestLog::CountLinesContaining(lines, bad.Words), 1u) << bad.Words;
        EXPECT_TRUE(registry.GetTaskNames().empty());
    }
}

TEST(AiArguments, AnUnknownAWrongAndAMissingArgumentAreRefusedWithTheStateTheItemAndTheFix)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const AIECS::AiStateTreeData data = Parse(kRefused);

    using Item = AI::StateTreeCompileItem;
    const std::vector<AI::StateTreeCompileError> refusals = registry.CheckStateTreeArguments(data.Source);
    ASSERT_EQ(refusals.size(), 5u);
    const std::vector<AI::StateTreeCompileError> expected{
        {"Typo (state 2) gives the task 'Wait' (task 2) the argument 'tick', which it does not take. Use one of its "
         "arguments: ticks.",
         2, Item::Task, 1},
        {"Half (state 3) gives the task 'Wait' (task 1) 2.5 for the argument 'ticks', which takes a whole number. Write "
         "a whole number of 0 or more, such as 20.",
         3, Item::Task, 0},
        {"Lost (state 4) gives the condition 'Above' (transition 1) no value for the argument 'threshold', which has no "
         "default. Add it: \"arguments\": { \"threshold\": <a number> }.",
         4, Item::Transition, 0},
        {"Extra (state 5) gives the condition 'Above' (modifier 1) the argument 'margin', which it does not take. Use one "
         "of its arguments: threshold.",
         5, Item::Modifier, 0},
        {"Flat (state 6) gives the task 'Walk' (task 1) 4 for the argument 'to', which takes a list of three numbers. "
         "Write a list of three numbers, such as [1, 0, 2].",
         6, Item::Task, 0},
    };
    for (size_t index = 0; index < expected.size(); ++index)
    {
        EXPECT_EQ(refusals[index].Message, expected[index].Message) << index;
        EXPECT_EQ(refusals[index].StateId, expected[index].StateId) << index;
        EXPECT_EQ(refusals[index].Item, expected[index].Item) << index;
        EXPECT_EQ(refusals[index].ItemIndex, expected[index].ItemIndex) << index;
    }

    std::vector<std::string> lines;
    uint16 program = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        program = registry.CompileStateTree(data);
        Logger::Log::Flush();
    }
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, expected.front().Message), 1u);
}

TEST(AiArguments, ATaskReadsTheValuesOfItsStateAndElseTheDefault)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.CompileStateTree(Parse(kWaits));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    AddAgent(test.GetWorld(), program, 0.0f);
    g_WaitTicks.clear();

    test.Step(3);

    EXPECT_EQ(g_WaitTicks, (std::vector<uint32>{2, 3, 20}));
}

TEST(AiArguments, OneConditionWithTwoSetsOfValuesGivesTwoResults)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.CompileStateTree(Parse(kBands));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    // Mid and Twin share one condition.
    EXPECT_EQ(registry.FindStateTree(program)->Conditions.size(), 2u);
    AIECS::AiTestWorld test(registry, 3);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle high = AddAgent(world, program, 0.8f);
    const ECS::EntityHandle mid = AddAgent(world, program, 0.5f);
    const ECS::EntityHandle low = AddAgent(world, program, 0.1f);

    test.Step();

    const AI::StateTreeProgram& states = registry.FindStateTree(program)->Program;
    EXPECT_EQ(states.GetStates()[ActiveState(world, high)].StableId, 2u);
    EXPECT_EQ(states.GetStates()[ActiveState(world, mid)].StableId, 3u);
    EXPECT_EQ(states.GetStates()[ActiveState(world, low)].StableId, 4u);
}

TEST(AiArguments, AnOptionRunsItsTaskWithTheDefaultsAndATaskThatNeedsAValueRefusesTheOptionSet)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const AIECS::AiArgument probeArguments[] = {{.Name = "value", .Default = 0.5f}};
    const uint16 probe = registry.RegisterTask({nullptr, &TickProbe, nullptr, "Probe", probeArguments});
    AIECS::AiProgram probeProgram;
    probeProgram.Options.Options.push_back({.Action = probe});
    const uint16 program = registry.AddProgram(std::move(probeProgram));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    AddAgent(test.GetWorld(), program, 0.0f);
    g_ProbeValues.clear();

    test.Step();

    EXPECT_EQ(g_ProbeValues, (std::vector<float32>{0.5f}));

    AIECS::AiProgram walkProgram;
    walkProgram.Options.Options.push_back({.Action = static_cast<uint16>(2)});
    std::vector<std::string> lines;
    uint16 refused = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        refused = registry.AddProgram(std::move(walkProgram));
        Logger::Log::Flush();
    }
    EXPECT_EQ(refused, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "option 0 runs the task 'Walk', whose argument 'to' has no default"),
              1u);
}

TEST(AiArguments, ACodeReloadThatChangesATasksArgumentsCompilesTheAssetsProgramAgain)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("ai-arguments-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const std::filesystem::path path = root / "probe.scribe";
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << R"({ "root": { "id": 1, "tasks": [ { "name": "Probe", "arguments": { "value": 4 } } ] } })";
    }
    const auto asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), path);
    ASSERT_TRUE(asset->Load());
    AIECS::AiRegistry registry;
    // The old code reads the value as a whole number, the new code as a number.
    const AIECS::AiArgument wholeValue[] = {{.Name = "value", .Type = AIECS::AiArgumentType::WholeNumber}};
    const AIECS::AiArgument numberValue[] = {{.Name = "value", .Type = AIECS::AiArgumentType::Number}};
    ECS::SetActiveRegistrationModule("FakeAiModule", 1);
    registry.RegisterTask({nullptr, &TickIdle, nullptr, "Probe", wholeValue});
    ECS::ClearActiveRegistrationModule();
    const uint16 program = registry.LoadStateTree(asset);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    AddAgent(test.GetWorld(), program, 0.0f);
    test.Step();

    ECS::SetActiveRegistrationModule("FakeAiModule", 2);
    registry.RegisterTask({nullptr, &TickProbe, nullptr, "Probe", numberValue});
    ECS::ClearActiveRegistrationModule();
    EXPECT_FALSE(registry.IsProgramRunnable(program));
    g_ProbeValues.clear();
    test.Step();

    EXPECT_TRUE(registry.IsProgramRunnable(program));
    EXPECT_EQ(g_ProbeValues, (std::vector<float32>{4.0f}));
    std::error_code error;
    std::filesystem::remove_all(root, error);
}

// A code reload with other arguments and a file reload in one interval: the old program's task exits through the
// new registration, so its Exit reads the new registration's defaults, not the old program's values.
TEST(AiArguments, AnExitAfterACodeAndAFileReloadReadsTheArgumentsOfTheNewRegistration)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("ai-arguments-" + GUID::Generate().ToString());
    std::filesystem::create_directories(root);
    const std::filesystem::path path = root / "probe.scribe";
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << R"({ "root": { "id": 1, "tasks": [ { "name": "Probe", "arguments": { "value": 4 } } ] } })";
    }
    const auto asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), path);
    ASSERT_TRUE(asset->Load());
    AIECS::AiRegistry registry;
    registry.RegisterTask({nullptr, &TickIdle, nullptr, "Idle"});
    const AIECS::AiArgument oldArguments[] = {{.Name = "value", .Type = AIECS::AiArgumentType::WholeNumber}};
    const AIECS::AiArgument newArguments[] = {{.Name = "offset", .Type = AIECS::AiArgumentType::Number, .Default = 1.0f},
                                              {.Name = "value", .Type = AIECS::AiArgumentType::Number}};
    ECS::SetActiveRegistrationModule("FakeAiModule", 1);
    registry.RegisterTask({nullptr, &TickIdle, &ExitCountArguments, "Probe", oldArguments});
    ECS::ClearActiveRegistrationModule();
    const uint16 program = registry.LoadStateTree(asset);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 3);
    AddAgent(test.GetWorld(), program, 0.0f);
    test.Step();

    // The task list changes, so the remap exits the running Probe of the old program.
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << R"({ "root": { "id": 1, "tasks": [ "Idle", { "name": "Probe", "arguments": { "value": 4 } } ] } })";
    }
    ASSERT_EQ(asset->Reload(), ReloadOutcome::Reloaded);
    ECS::SetActiveRegistrationModule("FakeAiModule", 2);
    registry.RegisterTask({nullptr, &TickIdle, &ExitCountArguments, "Probe", newArguments});
    ECS::ClearActiveRegistrationModule();
    g_ExitArgumentCounts.clear();
    test.Step();

    EXPECT_TRUE(registry.IsProgramRunnable(program));
    EXPECT_EQ(g_ExitArgumentCounts, (std::vector<size_t>{2})) << "the new Exit read the values of the old program";
    std::error_code error;
    std::filesystem::remove_all(root, error);
}

// A number that the file writes with a point reads as a number, and the refusal writes it as the file does.
TEST(AiArguments, AWholeNumberWrittenWithAPointIsRefusedAsTheFileWritesIt)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const AIECS::AiStateTreeData data =
        Parse(R"({ "root": { "id": 1, "tasks": [ { "name": "Wait", "arguments": { "ticks": 2.0 } } ] } })");

    const std::vector<AI::StateTreeCompileError> refusals = registry.CheckStateTreeArguments(data.Source);

    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].Message, "State 1 gives the task 'Wait' (task 1) 2.0 for the argument 'ticks', which takes a "
                                   "whole number. Write a whole number of 0 or more, such as 20.");
}

// A whole number above the uint32 range is a correct Number, and a WholeNumber argument refuses it with the type fix.
TEST(AiArguments, AWholeNumberAboveTheWholeNumberRangeReadsAsANumber)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const AIECS::AiStateTreeData data = Parse(R"({ "root": { "id": 1, "tasks": [
        { "name": "Walk", "arguments": { "to": [0, 0, 0], "speed": 5000000000 } },
        { "name": "Wait", "arguments": { "ticks": 5000000000 } } ] } })");
    ASSERT_EQ(data.Source.States.size(), 1u);
    EXPECT_EQ(Number(data.Source.States[0].TaskArguments[0], "speed"), 5000000000.0f);

    const std::vector<AI::StateTreeCompileError> refusals = registry.CheckStateTreeArguments(data.Source);

    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].ItemIndex, 1u);
    EXPECT_NE(refusals[0].Message.find("5000000000.0 for the argument 'ticks', which takes a whole number. Write a whole "
                                       "number of 0 or more, such as 20."),
              std::string::npos)
        << refusals[0].Message;
}

// A transition or a modifier that tests no condition gives the program no condition, also when its index names one.
// Near has a default, so a compile that took the index would give the program one condition.
TEST(AiArguments, AnItemThatTestsNoConditionGivesTheProgramNoCondition)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const AIECS::AiArgument nearArguments[] = {{.Name = "threshold", .Default = 1.0f}};
    registry.RegisterCondition(&ReadAbove, "Near", nearArguments);
    AIECS::AiStateTreeData data;
    data.Source.TaskNames = {"Idle"};
    data.Source.ConditionNames = {"Near"};
    AI::StateTreeDefinition::State& root = data.Source.Definition.States.emplace_back();
    root.Id = 1;
    root.Tasks = {0};
    root.Transitions.push_back({.Trigger = AI::StateTreeTrigger::Completion, .Condition = 0, .TargetId = 1});
    root.Modifiers.push_back({.Kind = AI::StateTreeModifierKind::Cooldown, .Condition = 0, .Value = 5});
    data.Source.States.emplace_back();

    const uint16 program = registry.CompileStateTree(data);

    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    const AIECS::AiStateTreeProgram& compiled = *registry.FindStateTree(program);
    EXPECT_TRUE(compiled.Conditions.empty());
    EXPECT_EQ(compiled.Program.GetTransitions()[0].Condition, AI::kStateTreeNone);
}

// The trace names the states of the program that runs, also for a source that a game builds in code.
TEST(AiArguments, ASourceBuiltInCodeGivesTheTraceItsStateNames)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    AIECS::AiStateTreeData data;
    data.Source.TaskNames = {"Idle"};
    AI::StateTreeDefinition::State& root = data.Source.Definition.States.emplace_back();
    root.Id = 1;
    root.Tasks = {0};
    data.Source.States.push_back({.Name = "Watch"});

    const uint16 program = registry.CompileStateTree(data);

    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(registry.FindStateTree(program)->StateNames, (std::vector<std::string>{"Watch"}));
}

// Two uses that give 0.0 and -0.0 give two conditions: each use reads the value that it gives.
TEST(AiArguments, ZeroAndNegativeZeroAreTwoConditions)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    const uint16 program = registry.CompileStateTree(Parse(R"({ "root": { "id": 1, "tasks": ["Idle"], "transitions": [
        { "to": 1, "on": "condition", "condition": { "name": "Above", "arguments": { "threshold": 0.0 } } },
        { "to": 1, "on": "condition", "condition": { "name": "Above", "arguments": { "threshold": -0.0 } } } ] } })"));

    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(registry.FindStateTree(program)->Conditions.size(), 2u);
}

namespace
{

// A source with `transitions` condition transitions and `modifiers` abortIf modifiers, each with its own threshold.
AIECS::AiStateTreeData DistinctConditionUses(uint32 transitions, uint32 modifiers)
{
    AIECS::AiStateTreeData data;
    data.Source.ConditionNames = {"Above"};
    AI::StateTreeDefinition::State& root = data.Source.Definition.States.emplace_back();
    root.Id = 1;
    AIECS::AiStateTreeSource::StateText& text = data.Source.States.emplace_back();
    for (uint32 index = 0; index < transitions; ++index)
    {
        root.Transitions.push_back({.Trigger = AI::StateTreeTrigger::Condition, .Condition = 0, .TargetId = 1});
        text.TransitionArguments.emplace_back().InsertOrAssign("threshold", static_cast<float32>(index));
    }
    for (uint32 index = 0; index < modifiers; ++index)
    {
        root.Modifiers.push_back({.Kind = AI::StateTreeModifierKind::AbortIf, .Condition = 0});
        text.ModifierArguments.emplace_back().InsertOrAssign("threshold", static_cast<float32>(transitions + index));
    }
    return data;
}

} // namespace

// The last condition index below kStateTreeNone is 65,534, so 65,535 distinct uses fit and one more does not.
TEST(AiArguments, TheLastConditionUseThatFitsIsKeptAndOneMoreIsRefused)
{
    AIECS::AiRegistry registry;
    RegisterTestEntries(registry);
    EXPECT_NE(registry.CompileStateTree(DistinctConditionUses(40000, 25535)), Components::AiAgent::kNoProgram);

    std::vector<std::string> lines;
    uint16 program = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        program = registry.CompileStateTree(DistinctConditionUses(40000, 25536));
        Logger::Log::Flush();
    }
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the program has 65536 condition uses with distinct values; the "
                                                   "limit is 65535. Split the program into smaller programs."),
              1u);
}

namespace GameEngine::AIECS
{

// The writes of the structs of script code, which the registry and the rows of a task call make.
struct AiArgumentsTestAccess
{
    static size_t GetByteCount(const AiArguments& arguments) { return arguments.GetByteCount(); }
    static bool HasEntity(const AiArguments& arguments) { return arguments.HasEntity(); }
    static void WriteBytes(const AiArguments& arguments, std::span<uint8> out, const ECS::World& world,
                           ECS::EntityHandle agent)
    {
        arguments.WriteBytes(out, world, agent);
    }
};

} // namespace GameEngine::AIECS

// The struct of script code holds each value at the sum of the sizes in front of it, an Entity as the Bits of the entity
// that the agent gives its parameter, and ReadScriptArgumentValue reads each value of a default back from its bytes.
TEST(AiArguments, TheBytesOfAStructHoldEachTypeInTheOrderOfTheRegistration)
{
    ECS::World world;
    const ECS::EntityHandle post = world.Create(TestLevel{}).GetHandle();
    Components::AiEntityParameters parameters;
    parameters.Set(7, post);
    const ECS::EntityHandle agent = world.Create(parameters).GetHandle();
    const GUID sound("00112233-4455-6677-8899-aabbccddeeff");
    const std::vector<AIECS::AiArgumentValue> values = {0.5f, uint32{40}, Mathematics::Vector3(1.0f, 2.0f, -3.0f),
                                                        sound, AIECS::AiEntityArgument{7}};
    const AIECS::AiArguments arguments(values);
    using Access = AIECS::AiArgumentsTestAccess;
    ASSERT_EQ(Access::GetByteCount(arguments), 44u);
    EXPECT_TRUE(Access::HasEntity(arguments));

    std::vector<uint8> bytes(Access::GetByteCount(arguments));
    Access::WriteBytes(arguments, bytes, world, agent);
    const std::span<const uint8> view(bytes);
    using Type = AIECS::AiArgumentType;
    EXPECT_EQ(std::get<float32>(AIECS::ReadScriptArgumentValue(Type::Number, view.subspan(0))), 0.5f);
    EXPECT_EQ(std::get<uint32>(AIECS::ReadScriptArgumentValue(Type::WholeNumber, view.subspan(4))), 40u);
    const Mathematics::Vector3 vector = std::get<Mathematics::Vector3>(AIECS::ReadScriptArgumentValue(Type::Vector3,
                                                                                                    view.subspan(8)));
    EXPECT_EQ(vector.x, 1.0f);
    EXPECT_EQ(vector.y, 2.0f);
    EXPECT_EQ(vector.z, -3.0f);
    EXPECT_EQ(std::get<GUID>(AIECS::ReadScriptArgumentValue(Type::Asset, view.subspan(20))), sound);
    EXPECT_EQ(bytes[20], 0x00u);
    EXPECT_EQ(bytes[21], 0x11u);
    uint64 entity = 0;
    std::memcpy(&entity, bytes.data() + 36, sizeof(entity));
    EXPECT_EQ(entity, post.Bits());

    // An entity that is gone writes the empty handle.
    world.DestroyEntityImmediate(post);
    Access::WriteBytes(arguments, bytes, world, agent);
    std::memcpy(&entity, bytes.data() + 36, sizeof(entity));
    EXPECT_EQ(entity, ECS::EntityHandle{}.Bits());
}
