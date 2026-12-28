#include "AIECS/AiProgram.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Components/AiAgent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr const char* kModule = "FakeAiModule";

uint32 g_FirstTicks = 0;
uint32 g_SecondTicks = 0;
uint32 g_InputCalls = 0;

AIECS::AiTaskStatus TickFirst(AIECS::AiTaskContext&)
{
    ++g_FirstTicks;
    return AIECS::AiTaskStatus::Running;
}

AIECS::AiTaskStatus TickSecond(AIECS::AiTaskContext&)
{
    ++g_SecondTicks;
    return AIECS::AiTaskStatus::Running;
}

void ReadOne(const ECS::World&, std::span<const ECS::EntityHandle>, std::span<float32> out)
{
    ++g_InputCalls;
    std::fill(out.begin(), out.end(), 1.0f);
}

void ApplyNothing(ECS::World&, ECS::EntityHandle, const AIECS::AiCommand&)
{
}

void SenseNothing(ECS::World&, ECS::EntityHandle, AI::RecordStore&, uint32)
{
}

// Registers the task "Work" as generation `generation` of the fake module.
uint16 RegisterWork(AIECS::AiRegistry& registry, uint64 generation, AIECS::AiTaskStatus (*tick)(AIECS::AiTaskContext&))
{
    ECS::SetActiveRegistrationModule(kModule, generation);
    const uint16 id = registry.RegisterTask({nullptr, tick, nullptr, "Work"});
    ECS::ClearActiveRegistrationModule();
    return id;
}

// A program with one option that runs `task`, scored by `input`.
uint16 MakeProgram(AIECS::AiRegistry& registry, uint16 task, uint16 input)
{
    AIECS::AiProgram program;
    program.ColumnInputs = {input};
    program.Options.Options.push_back({.Action = task});
    return registry.AddProgram(std::move(program));
}

ECS::EntityHandle CreateAgent(ECS::World& world, uint16 program)
{
    Components::AiAgent agent;
    agent.Program = program;
    agent.Cadence = 1;
    return world.Create(agent).GetHandle();
}

void ResetCounters()
{
    g_FirstTicks = 0;
    g_SecondTicks = 0;
    g_InputCalls = 0;
}

} // namespace

// A load that aborts removes the task it added; the agent that runs it is skipped with one error and
// nothing calls into the module's code.
TEST(AiModuleRegistrationTests, AbortedLoadRemovesItsTaskAndTheAgentIsSkippedWithOneError)
{
    ResetCounters();
    AIECS::AiRegistry registry;
    const uint16 input = registry.RegisterInput(&ReadOne, AIECS::AiCallThreading::CallingThread);
    const uint16 program = MakeProgram(registry, RegisterWork(registry, 1, &TickFirst), input);
    AIECS::AiTestWorld test(registry, 1);
    const ECS::EntityHandle agent = CreateAgent(test.GetWorld(), program);

    registry.PurgeModuleRegistrations(kModule, 1);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        test.Step(3);
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "or an input that its module removed"), 1u);
    EXPECT_EQ(g_FirstTicks, 0u);
    EXPECT_EQ(g_InputCalls, 0u);
    EXPECT_FALSE(test.GetWorld().GetComponent<Components::AiAgent>(agent)->Scheduled);
}

// A newer generation that registers the same name takes the entry in place, so a program compiled
// before the reload runs the new code with no new id.
TEST(AiModuleRegistrationTests, NewerGenerationReplacesTheTaskAndKeepsItsId)
{
    ResetCounters();
    AIECS::AiRegistry registry;
    const uint16 input = registry.RegisterInput(&ReadOne, AIECS::AiCallThreading::CallingThread);
    const uint16 first = RegisterWork(registry, 1, &TickFirst);
    const uint16 program = MakeProgram(registry, first, input);
    AIECS::AiTestWorld test(registry, 1);
    CreateAgent(test.GetWorld(), program);

    EXPECT_EQ(RegisterWork(registry, 2, &TickSecond), first);
    registry.RetireSupersededModuleRegistrations(kModule, 2);
    test.Step(2);

    EXPECT_EQ(g_FirstTicks, 0u);
    EXPECT_EQ(g_SecondTicks, 2u);
}

// A load that aborts after it replaced a task gives the task of the older generation back.
TEST(AiModuleRegistrationTests, AbortedLoadRestoresTheTaskItReplaced)
{
    ResetCounters();
    AIECS::AiRegistry registry;
    const uint16 input = registry.RegisterInput(&ReadOne, AIECS::AiCallThreading::CallingThread);
    const uint16 first = RegisterWork(registry, 1, &TickFirst);
    const uint16 program = MakeProgram(registry, first, input);
    AIECS::AiTestWorld test(registry, 1);
    CreateAgent(test.GetWorld(), program);

    RegisterWork(registry, 2, &TickSecond);
    registry.PurgeModuleRegistrations(kModule, 2);
    test.Step(2);

    EXPECT_EQ(registry.GetTask(first).Tick, &TickFirst);
    EXPECT_EQ(g_FirstTicks, 2u);
    EXPECT_EQ(g_SecondTicks, 0u);
}

// A reload removes the input, sensor and command that only the older generation registered, and
// keeps the engine's own entries.
TEST(AiModuleRegistrationTests, ReloadRemovesWhatTheNewerGenerationDidNotRegister)
{
    AIECS::AiRegistry registry;
    const uint16 engineCommand = registry.RegisterCommand(&ApplyNothing, {});
    ECS::SetActiveRegistrationModule(kModule, 1);
    const uint16 input = registry.RegisterInput(&ReadOne, AIECS::AiCallThreading::CallingThread, "Distance");
    const uint16 command = registry.RegisterCommand(&ApplyNothing, {});
    registry.RegisterSensor(&SenseNothing);
    ECS::ClearActiveRegistrationModule();

    registry.RetireSupersededModuleRegistrations(kModule, 2);

    EXPECT_FALSE(registry.HasInput(input));
    EXPECT_EQ(registry.GetCommand(command), nullptr);
    EXPECT_EQ(registry.GetSensors()[0], nullptr);
    EXPECT_EQ(registry.GetCommand(engineCommand), &ApplyNothing);
}

// The engine registers Wait and MoveTo when it loads. A game module that registers either name gets an error that
// states the fix, and the programs keep the engine's task.
TEST(AiModuleRegistrationTests, AGameModuleCannotTakeTheNameOfAnEngineTask)
{
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    const std::vector<std::string> before = registry.GetTaskNames();
    ASSERT_EQ(std::ranges::count(before, std::string("Wait")), 1);
    ASSERT_EQ(std::ranges::count(before, std::string("MoveTo")), 1);

    std::vector<std::string> lines;
    uint16 wait = 0;
    uint16 moveTo = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        ECS::SetActiveRegistrationModule(kModule, 1);
        wait = registry.RegisterTask({nullptr, &TickFirst, nullptr, "Wait"});
        moveTo = registry.RegisterTask({nullptr, &TickFirst, nullptr, "MoveTo"});
        ECS::ClearActiveRegistrationModule();
        Logger::Log::Flush();
    }

    EXPECT_EQ(wait, AIECS::AiRegistry::kNoId);
    EXPECT_EQ(moveTo, AIECS::AiRegistry::kNoId);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the task 'Wait' is registered by the engine, so no task is added. "
                                                   "Give the task a name of its own."),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the task 'MoveTo' is registered"), 1u);
    EXPECT_EQ(registry.GetTaskNames(), before);
}

namespace
{

void ApplyOther(ECS::World&, ECS::EntityHandle, const AIECS::AiCommand&)
{
}

// Registers the command "Strike" with `apply` as generation `generation` of `module`.
uint16 RegisterStrike(AIECS::AiRegistry& registry, const char* module, uint64 generation, AIECS::AiCommandFunction apply)
{
    ECS::SetActiveRegistrationModule(module, generation);
    const uint16 id = registry.RegisterCommand(apply, "Strike");
    ECS::ClearActiveRegistrationModule();
    return id;
}

} // namespace

// A command with a name is found by the name, and a reload of its module keeps its id and runs the new code.
TEST(AiModuleRegistrationTests, ACommandIsFoundByItsNameAndAReloadKeepsItsId)
{
    AIECS::AiRegistry registry;
    const uint16 unnamed = registry.RegisterCommand(&ApplyNothing, {});
    const uint16 strike = RegisterStrike(registry, kModule, 1, &ApplyNothing);

    EXPECT_EQ(registry.FindCommand("Strike"), strike);
    EXPECT_NE(strike, unnamed);
    EXPECT_EQ(registry.FindCommand(""), AIECS::AiRegistry::kNoId);
    EXPECT_EQ(RegisterStrike(registry, kModule, 2, &ApplyOther), strike);
    registry.RetireSupersededModuleRegistrations(kModule, 2);
    EXPECT_EQ(registry.FindCommand("Strike"), strike);
    EXPECT_EQ(registry.GetCommand(strike), &ApplyOther);
}

// A command name that the engine, another module or another load has is refused with the fix, and the first command
// stays.
TEST(AiModuleRegistrationTests, ACommandNameOfAnotherOwnerIsRefusedWithTheFix)
{
    AIECS::AiRegistry registry;
    const uint16 strike = registry.RegisterCommand(&ApplyNothing, "Strike");
    ECS::SetActiveRegistrationModule(kModule, 1);
    registry.RegisterCommand(&ApplyNothing, "Guard");
    ECS::ClearActiveRegistrationModule();

    std::vector<std::string> lines;
    uint16 fromModule = 0;
    uint16 fromOtherModule = 0;
    uint16 fromLoad = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        fromModule = RegisterStrike(registry, kModule, 1, &ApplyOther);
        ECS::SetActiveRegistrationModule("OtherAiModule", 1);
        fromOtherModule = registry.RegisterCommand(&ApplyOther, "Guard");
        ECS::ClearActiveRegistrationModule();
        fromLoad = RegisterStrike(registry, "managed:Game", 3, &ApplyOther);
        Logger::Log::Flush();
    }

    EXPECT_EQ(fromModule, AIECS::AiRegistry::kNoId);
    EXPECT_EQ(fromOtherModule, AIECS::AiRegistry::kNoId);
    EXPECT_EQ(fromLoad, AIECS::AiRegistry::kNoId);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "AiRegistry::RegisterCommand: the command 'Strike' is registered by "
                                                   "the engine, so no command is added. Give the command a name of "
                                                   "its own."),
              2u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the command 'Guard' is registered by module 'FakeAiModule'"), 1u);
    EXPECT_EQ(registry.GetCommand(strike), &ApplyNothing);
    EXPECT_EQ(registry.FindCommand("Strike"), strike);
}

// Code that runs again in one load, such as the constructor of a user system at the second Play, registers its names
// again. A new name does not help there, so the error names the place for the registration.
TEST(AiModuleRegistrationTests, ANameThatItsOwnLoadHasIsRefusedWithThePlaceForTheRegistration)
{
    AIECS::AiRegistry registry;
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        const ECS::ActiveRegistrationModuleScope load(kModule, 1);
        for (int play = 0; play < 2; ++play)
        {
            registry.RegisterInput(&ReadOne, AIECS::AiCallThreading::CallingThread, "Distance");
            registry.RegisterTask({nullptr, &TickFirst, nullptr, "Walk"});
            registry.RegisterCommand(&ApplyNothing, "Strike");
        }
        Logger::Log::Flush();
    }

    ASSERT_EQ(lines.size(), 3u) << "only the second registration of each name is refused";
    for (const char* kind : {"input", "task", "command"})
    {
        const std::string fix = std::string("The module registered it before. Register it once, at file scope, or give "
                                            "the second ") +
                                kind + " a name of its own.";
        EXPECT_EQ(TestLog::CountLinesContaining(lines, fix), 1u) << kind;
    }
}

// The close of a load gives the name back to the load that it replaced, which is still open.
TEST(AiModuleRegistrationTests, AClosedLoadGivesTheCommandNameBackToTheLoadItReplaced)
{
    AIECS::AiRegistry registry;
    const uint16 strike = RegisterStrike(registry, kModule, 1, &ApplyNothing);
    EXPECT_EQ(RegisterStrike(registry, kModule, 2, &ApplyOther), strike);

    EXPECT_TRUE(registry.RetireModuleLoad(kModule, 2));

    EXPECT_EQ(registry.FindCommand("Strike"), strike);
    EXPECT_EQ(registry.GetCommand(strike), &ApplyNothing);
}
