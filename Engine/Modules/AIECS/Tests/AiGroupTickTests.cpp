// The agents that decide with their group (AiAgent::DecideWithGroup) decide on the AI ticks of the group, so they
// read one state of the world; the other agents keep the spread by entity index.
#include "AIECS/AiProgram.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiGroup.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint16 kCadence = 4;

// The agent and the AI tick of each decision, in call order. The tests run the decisions on the calling thread.
std::vector<std::pair<ECS::EntityHandle, uint32>> g_Decisions;

AIECS::AiTaskStatus TickRecord(AIECS::AiTaskContext& context)
{
    g_Decisions.emplace_back(context.GetAgent(), context.GetTick());
    return AIECS::AiTaskStatus::Running;
}

// One state that runs Record.
constexpr const char* kRecordTree = R"({ "root": { "id": 1, "name": "Work", "tasks": ["Record"] } })";

// Two utility programs and one state-tree program, each of which records every decision.
struct Fixture
{
    AIECS::AiRegistry Registry;
    uint16 Economy = 0;
    uint16 Army = 0;
    uint16 Scout = 0;

    Fixture()
    {
        g_Decisions.clear();
        const uint16 record = Registry.RegisterTask({nullptr, &TickRecord, nullptr, "Record"});
        for (uint16* program : {&Economy, &Army})
        {
            AIECS::AiProgram options;
            options.Options.Options.push_back({.Action = record});
            *program = Registry.AddProgram(std::move(options));
        }
        AIECS::AiStateTreeData data;
        std::string error;
        EXPECT_TRUE(AIECS::ParseAiStateTree(kRecordTree, data, error)) << error;
        Scout = Registry.CompileStateTree(data);
    }
};

ECS::EntityHandle AddAgent(ECS::World& world, uint16 program, ECS::EntityHandle group, bool decideWithGroup)
{
    Components::AiAgent agent;
    agent.Program = program;
    agent.Cadence = kCadence;
    agent.Group = group;
    agent.DecideWithGroup = decideWithGroup;
    return world.Create(agent, Components::AiCellsSmall{}).GetHandle();
}

ECS::EntityHandle AddGroup(ECS::World& world)
{
    return world.Create(Components::AiGroup{}).GetHandle();
}

std::vector<uint32> TicksOf(ECS::EntityHandle agent)
{
    std::vector<uint32> ticks;
    for (const auto& [entity, tick] : g_Decisions)
    {
        if (entity == agent)
            ticks.push_back(tick);
    }
    return ticks;
}

uint32 TickOf(const ECS::World& world)
{
    return world.GetSingleton<Components::AiClock>()->Tick;
}

} // namespace

// Issue 6554: three agents of one owner, with different programs and entity indices, one of them made later and one
// woken, decide on the same AI ticks once each is in step with the group.
TEST(AiGroupTickTests, MembersOfAGroupDecideOnTheSameTicks)
{
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle group = AddGroup(world);
    const ECS::EntityHandle economy = AddAgent(world, fixture.Economy, group, true);
    world.CreateEntity();
    const ECS::EntityHandle army = AddAgent(world, fixture.Army, group, true);
    test.Step(3);
    const ECS::EntityHandle scout = AddAgent(world, fixture.Scout, group, true);
    test.Step(2 * kCadence);
    while (TicksOf(economy).back() != TickOf(world))
        test.Step();
    world.GetComponentForWrite<Components::AiAgent>(army)->Wake();
    test.Step();
    ASSERT_EQ(TicksOf(army).back(), TickOf(world)) << "the woken agent decides on the next AI tick";

    g_Decisions.clear();
    test.Step(6 * kCadence);

    const std::vector<uint32> ticks = TicksOf(economy);
    EXPECT_EQ(ticks.size(), 6u);
    EXPECT_EQ(TicksOf(army), ticks);
    EXPECT_EQ(TicksOf(scout), ticks);
}

// Each group's agents share a tick, and the groups get their ticks from their own entities, so several groups
// spread over the ticks.
TEST(AiGroupTickTests, TwoGroupsNeedNotShareATick)
{
    constexpr uint32 kGroupCount = 4;
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    std::vector<std::pair<ECS::EntityHandle, ECS::EntityHandle>> members;
    for (uint32 index = 0; index < kGroupCount; ++index)
    {
        const ECS::EntityHandle group = AddGroup(world);
        const ECS::EntityHandle first = AddAgent(world, fixture.Economy, group, true);
        members.emplace_back(first, AddAgent(world, fixture.Economy, group, true));
    }

    test.Step(kCadence);

    std::set<uint32> groupTicks;
    for (const auto& [first, second] : members)
    {
        ASSERT_EQ(TicksOf(first).size(), 1u);
        EXPECT_EQ(TicksOf(second), TicksOf(first));
        groupTicks.insert(TicksOf(first).front());
    }
    EXPECT_GT(groupTicks.size(), 1u);
}

// An agent with no group, and an agent of a group that does not decide with it, decide first on the tick that
// their entity index modulo the cadence names, and then every cadence.
TEST(AiGroupTickTests, AgentsThatDoNotDecideWithAGroupKeepTheSpread)
{
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle group = AddGroup(world);
    std::vector<ECS::EntityHandle> agents;
    for (uint32 index = 0; index < 2 * kCadence; ++index)
        agents.push_back(AddAgent(world, fixture.Economy, index % 2 == 0 ? group : ECS::EntityHandle{}, false));

    test.Step();
    const uint32 firstTick = TickOf(world);
    test.Step(3 * kCadence - 1);

    for (const ECS::EntityHandle agent : agents)
    {
        std::vector<uint32> expected;
        for (uint32 tick = firstTick + agent.Index % kCadence; tick < firstTick + 3 * kCadence; tick += kCadence)
            expected.push_back(tick);
        EXPECT_EQ(TicksOf(agent), expected) << agent.Index;
    }
}

// A member that leaves the group and members that join it do not move the ticks of the others, and the new members
// decide on the group's ticks.
TEST(AiGroupTickTests, AMemberAddedOrRemovedLeavesTheOthersTicks)
{
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle group = AddGroup(world);
    const ECS::EntityHandle stays = AddAgent(world, fixture.Economy, group, true);
    const ECS::EntityHandle leaves = AddAgent(world, fixture.Army, group, true);
    test.Step(kCadence + 1);
    const uint32 nextTick = world.GetComponent<Components::AiAgent>(stays)->NextTick;

    world.DestroyEntityImmediate(leaves);
    const ECS::EntityHandle first = AddAgent(world, fixture.Economy, group, true);
    const ECS::EntityHandle second = AddAgent(world, fixture.Scout, group, true);
    g_Decisions.clear();
    test.Step(3 * kCadence);

    const std::vector<uint32> ticks = TicksOf(stays);
    ASSERT_EQ(ticks.size(), 3u);
    for (uint32 index = 0; index < ticks.size(); ++index)
        EXPECT_EQ(ticks[index], nextTick + index * kCadence) << index;
    EXPECT_EQ(TicksOf(first), ticks);
    EXPECT_EQ(TicksOf(second), ticks);
}

// An agent that decided before it joins a group decides once more on its own tick, then on the group's ticks.
TEST(AiGroupTickTests, AnAgentThatDecidedBeforeItJoinsMovesToTheGroupsTicksAfterOneDecision)
{
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle joiner = AddAgent(world, fixture.Economy, {}, false);
    test.Step();
    // The group decides two ticks after the joiner's own ticks.
    Components::AiGroup settings;
    settings.TickKey = world.GetComponent<Components::AiAgent>(joiner)->NextTick + 2;
    const ECS::EntityHandle group = world.Create(settings).GetHandle();
    const ECS::EntityHandle member = AddAgent(world, fixture.Army, group, true);
    test.Step(2 * kCadence);

    Components::AiAgent& agent = *world.GetComponentForWrite<Components::AiAgent>(joiner);
    const uint32 ownTick = agent.NextTick;
    agent.Group = group;
    agent.DecideWithGroup = true;
    g_Decisions.clear();
    test.Step(3 * kCadence);

    const std::vector<uint32> ticks = TicksOf(joiner);
    ASSERT_GE(ticks.size(), 3u);
    EXPECT_EQ(ticks[0], ownTick);
    EXPECT_EQ(ticks[1], ownTick + 2);
    EXPECT_EQ(ticks[2], ownTick + 2 + kCadence);
    const std::vector<uint32> memberTicks = TicksOf(member);
    const auto joined = static_cast<std::ptrdiff_t>(ticks.size() - 1);
    ASSERT_GE(static_cast<std::ptrdiff_t>(memberTicks.size()), joined);
    EXPECT_EQ(std::vector<uint32>(ticks.begin() + 1, ticks.end()),
              std::vector<uint32>(memberTicks.end() - joined, memberTicks.end()));
}

// An agent with DecideWithGroup whose group entity has no AiGroup keeps the spread by entity index, and the system
// logs one warning for all such agents.
TEST(AiGroupTickTests, AnAgentWhoseGroupHasNoAiGroupKeepsItsTicksWithOneWarning)
{
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle notAGroup = world.CreateEntity();
    const std::vector<ECS::EntityHandle> agents{AddAgent(world, fixture.Economy, notAGroup, true),
                                                AddAgent(world, fixture.Economy, notAGroup, true)};

    std::vector<std::string> lines;
    uint32 firstTick = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        test.Step();
        firstTick = TickOf(world);
        test.Step(3 * kCadence - 1);
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "has no group entity with an AiGroup"), 1u);
    for (const ECS::EntityHandle agent : agents)
    {
        std::vector<uint32> expected;
        for (uint32 tick = firstTick + agent.Index % kCadence; tick < firstTick + 3 * kCadence; tick += kCadence)
            expected.push_back(tick);
        EXPECT_EQ(TicksOf(agent), expected) << agent.Index;
    }
}
