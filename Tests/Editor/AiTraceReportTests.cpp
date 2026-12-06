// get_ai_trace's reply (BuildAiTraceReport): the fields an agent reads from a traced agent's decisions.

#include <gtest/gtest.h>

#include "AIECS/AiCommand.h"
#include "AIECS/AiProgram.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiPathTrace.h"
#include "AIECS/Components/AiTrace.h"
#include "DebugServer/AI/AiDebugHandlers.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace
{

using namespace GameEngine;

uint16 g_MarkCommand = 0;
constexpr int32 kMarkArgument = 7;

AIECS::AiTaskStatus TickMark(AIECS::AiTaskContext& context)
{
    context.IssueCommand({context.GetAgent(), kMarkArgument, g_MarkCommand});
    return AIECS::AiTaskStatus::Running;
}

void ApplyNothing(ECS::World&, ECS::EntityHandle, const AIECS::AiCommand&)
{
}

// The state {index, name, file} that the report writes for state `index` of a program with no asset.
nlohmann::json NamedState(uint16 index, const char* name)
{
    return {{"index", index}, {"name", name}, {"file", nullptr}};
}

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

// Loads `text` as the program file `name` in `directory`.
SharedPtr<AIECS::AiStateTreeAsset> LoadFile(const std::filesystem::path& directory, const char* name,
                                           const std::string& text)
{
    const std::filesystem::path path = directory / name;
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
    auto asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), path);
    EXPECT_TRUE(asset->Load());
    return asset;
}

} // namespace

// Three decisions of one agent; the report keeps the newest two, oldest first, with each field set.
TEST(AiTraceReportTests, ReportsTheNewestDecisionsOfATracedAgent)
{
    AIECS::AiRegistry registry;
    g_MarkCommand = registry.RegisterCommand(&ApplyNothing, {});
    AIECS::AiProgram program;
    program.Options.Options.push_back({.Action = registry.RegisterTask({nullptr, &TickMark, nullptr})});
    const uint16 programId = registry.AddProgram(std::move(program));
    AIECS::AiTestWorld test(registry, 1);
    Components::AiAgent agent;
    agent.Program = programId;
    agent.Cadence = 1;
    const ECS::EntityHandle entity = test.GetWorld().Create(agent, Components::AiTrace{}).GetHandle();

    test.Step(3);
    const nlohmann::json report =
        Editor::BuildAiTraceReport(*test.GetWorld().GetComponent<Components::AiTrace>(entity), 2);

    EXPECT_EQ(report["recorded"], 3u);
    ASSERT_EQ(report["records"].size(), 2u);
    const nlohmann::json& older = report["records"][0];
    const nlohmann::json& newer = report["records"][1];
    EXPECT_EQ(newer["tick"].get<uint32>(), older["tick"].get<uint32>() + 1);
    EXPECT_EQ(newer["program"], programId);
    EXPECT_EQ(newer["previous"], 0);
    EXPECT_EQ(newer["chosen"], 0);
    EXPECT_EQ(newer["enteredTick"], older["enteredTick"]);
    EXPECT_EQ(newer["outcome"], "running");
    EXPECT_EQ(newer["commandCount"], 1);
    ASSERT_EQ(newer["commands"].size(), 1u);
    EXPECT_EQ(newer["commands"][0]["type"], g_MarkCommand);
    EXPECT_EQ(newer["commands"][0]["targetEntityId"], entity.ToString());
    EXPECT_EQ(newer["commands"][0]["argument"], kMarkArgument);
}

// A state-tree agent's path records: the report keeps the newest two, oldest first, with the path's states and
// the move by the state names of its program.
TEST(AiTraceReportTests, ReportsTheNewestPathsOfATracedStateTreeAgent)
{
    AIECS::AiRegistry registry;
    registry.RegisterTask({nullptr, &TickMark, nullptr, "Mark"});
    AIECS::AiStateTreeData data;
    std::string error;
    ASSERT_TRUE(AIECS::ParseAiStateTree(R"({ "root": { "id": 1, "name": "Watch", "children": [
      { "id": 2, "name": "Calm", "tasks": ["Mark"], "transitions": [ { "to": 3, "on": "completion" } ] },
      { "id": 3, "name": "Alert", "tasks": ["Mark"] } ] } })",
                                        data, error))
        << error;
    const uint16 programId = registry.CompileStateTree(data);
    Components::AiPathTrace trace;
    for (uint32 tick = 10; tick < 13; ++tick)
    {
        AIECS::AiPathTraceRecord& record = trace.Records[trace.Count++];
        record.Tick = tick;
        record.Program = programId;
        record.Depth = 2;
        record.States[0] = 0;
        record.States[1] = 1;
    }
    trace.Records[2].States[1] = 2;
    trace.Records[2].Result = AI::StateTreeTaskStatus::Succeeded;
    trace.Records[2].Move = {.Source = 1,
                             .Target = 2,
                             .Transition = 0,
                             .Cause = AI::StateTreeMoveCause::Transition,
                             .Result = AI::StateTreeTaskStatus::Succeeded};

    const nlohmann::json report = Editor::BuildAiPathTraceReport(trace, registry, 2);

    EXPECT_EQ(report["pathRecorded"], 3u);
    ASSERT_EQ(report["pathRecords"].size(), 2u);
    const nlohmann::json& older = report["pathRecords"][0];
    const nlohmann::json& newer = report["pathRecords"][1];
    EXPECT_EQ(older["tick"], 11u);
    EXPECT_EQ(older["result"], "running");
    EXPECT_EQ(older["states"], nlohmann::json::array({NamedState(0, "Watch"), NamedState(1, "Calm")}));
    EXPECT_EQ(older["move"]["cause"], "none");
    EXPECT_TRUE(older["move"]["from"].is_null());
    EXPECT_EQ(newer["program"], programId);
    EXPECT_EQ(newer["result"], "succeeded");
    EXPECT_EQ(newer["states"], nlohmann::json::array({NamedState(0, "Watch"), NamedState(2, "Alert")}));
    EXPECT_EQ(newer["move"], (nlohmann::json{{"cause", "transition"},
                                             {"from", NamedState(1, "Calm")},
                                             {"to", NamedState(2, "Alert")},
                                             {"transition", 0},
                                             {"trigger", "completion"},
                                             {"completedWith", "succeeded"}}));
}

// A state that runs another program file: the report names the file of each state, the outer file's and the run
// file's.
TEST(AiTraceReportTests, TheTraceReportNamesTheFileOfEachState)
{
    AIECS::AiRegistry registry;
    registry.RegisterTask({nullptr, &TickHold, nullptr, "Hold"});
    TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiTraceReportTests")};
    const auto flee = LoadFile(directory.Path(), "Flee.scribe",
                               R"({ "root": { "id": 1, "name": "Flee", "tasks": ["Hold"] } })");
    // The registry keeps the file of each program that it loads, so a state of another file can run it.
    ASSERT_NE(registry.LoadStateTree(flee), Components::AiAgent::kNoProgram);
    const auto deer = LoadFile(directory.Path(), "Deer.scribe",
                               R"({ "root": { "id": 1, "name": "Deer", "program": { "asset": ")" +
                                   flee->GetGUID().ToString() + R"(" } } })");
    const uint16 programId = registry.LoadStateTree(deer);
    ASSERT_NE(programId, Components::AiAgent::kNoProgram);
    Components::AiPathTrace trace;
    AIECS::AiPathTraceRecord& record = trace.Records[trace.Count++];
    record.Program = programId;
    record.Depth = 2;
    record.States[0] = 0;
    record.States[1] = 1;

    const nlohmann::json report = Editor::BuildAiPathTraceReport(trace, registry, 1);

    EXPECT_EQ(report["pathRecords"][0]["states"],
              nlohmann::json::array({{{"index", 0}, {"name", "Deer"}, {"file", deer->GetGUID().ToString()}},
                                     {{"index", 1}, {"name", "Flee"}, {"file", flee->GetGUID().ToString()}}}));
}

// ticks is refused at 0, above the trace capacity and at 2^32 + 5, which a 32-bit read truncates to 5.
TEST(AiTraceReportTests, RefusesTicksOutsideOneToTheTraceCapacity)
{
    const uint32 capacity = Components::AiTrace::kCapacity;
    EXPECT_EQ(Editor::ReadAiTraceTicks(nlohmann::json::object()), capacity);
    EXPECT_EQ(Editor::ReadAiTraceTicks({{"ticks", capacity}}), capacity);
    EXPECT_FALSE(Editor::ReadAiTraceTicks({{"ticks", 0}}));
    EXPECT_FALSE(Editor::ReadAiTraceTicks({{"ticks", capacity + 1}}));
    EXPECT_FALSE(Editor::ReadAiTraceTicks({{"ticks", (uint64{1} << 32) + 5}}));
    EXPECT_FALSE(Editor::ReadAiTraceTicks({{"ticks", -1}}));
}
