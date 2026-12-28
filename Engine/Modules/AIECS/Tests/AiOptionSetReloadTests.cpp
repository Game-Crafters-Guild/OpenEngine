// The reload of an option-set file that the engine's loader bound: the next AI tick moves the running agents to the
// new options. An option that keeps its task keeps running; an option whose task changed exits with Reloaded.
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiOptionSetAsset.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AiRegistryTestAccess.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/AI/AiProgramLoader.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint64 kSeed = 5;
// Hold at option 0 and option 1; option 1 scores higher.
constexpr const char* kHoldThenHold = R"({ "options": [
    { "task": "OptionReloadTest.Hold", "weight": 0.2, "considerations": [] },
    { "task": "OptionReloadTest.Hold", "weight": 0.9, "considerations": [] } ] })";
// The same options with the weights swapped: option 0 scores higher.
constexpr const char* kHoldFirst = R"({ "options": [
    { "task": "OptionReloadTest.Hold", "weight": 0.9, "considerations": [] },
    { "task": "OptionReloadTest.Hold", "weight": 0.2, "considerations": [] } ] })";
constexpr const char* kHold = R"({ "options": [
    { "task": "OptionReloadTest.Hold", "weight": 0.9, "considerations": [] } ] })";
constexpr const char* kHoldLighter = R"({ "options": [
    { "task": "OptionReloadTest.Hold", "weight": 0.5, "considerations": [] } ] })";
constexpr const char* kWait = R"({ "options": [
    { "task": "OptionReloadTest.Wait", "weight": 0.9, "considerations": [] } ] })";

uint32 g_HoldEnters = 0;
uint32 g_WaitEnters = 0;
std::vector<AIECS::AiTaskExitReason> g_HoldExits;

void EnterHold(AIECS::AiTaskContext&)
{
    ++g_HoldEnters;
}

void ExitHold(AIECS::AiTaskContext&, AIECS::AiTaskExitReason reason)
{
    g_HoldExits.push_back(reason);
}

void EnterWait(AIECS::AiTaskContext&)
{
    ++g_WaitEnters;
}

AIECS::AiTaskStatus TickRunning(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

// One option-set file that the engine's loader binds to a reserved program, as for a scene that names the file.
class AiOptionSetReload : public testing::Test
{
  protected:
    void SetUp() override
    {
        g_HoldEnters = 0;
        g_WaitEnters = 0;
        g_HoldExits.clear();
        m_Registry.RegisterTask({.Enter = &EnterHold, .Tick = &TickRunning, .Exit = &ExitHold,
                                 .Name = "OptionReloadTest.Hold"});
        m_Registry.RegisterTask({.Enter = &EnterWait, .Tick = &TickRunning, .Name = "OptionReloadTest.Wait"});
        ASSERT_TRUE(m_Assets.Initialize(&m_ReadQueue));
    }

    void TearDown() override { m_Assets.Shutdown(); }

    // Writes `text` to the file, loads it as an asset and binds it to a reserved program through the loader.
    uint16 BindFile(const char* text)
    {
        Write(text);
        const GUID assetId = GUID::Generate();
        m_Asset = std::make_shared<AIECS::AiOptionSetAsset>(assetId, m_Path);
        EXPECT_TRUE(m_Asset->Load());
        m_Assets.RegisterLoadedAsset(assetId, m_Asset);
        const uint16 program =
            AIECS::AiRegistryTestAccess::ReserveProgram(m_Registry, assetId, AssetType::AiOptionSet);
        AIECS::AiProgramLoader loader(m_Registry, m_Assets);
        loader.Update();
        EXPECT_FALSE(m_Registry.IsProgramPending(program));
        return program;
    }

    // Saves `text` over the file, and the asset publishes it, as the asset database does for a saved file.
    void Save(const char* text)
    {
        Write(text);
        ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    }

    void Write(const char* text)
    {
        std::ofstream file(m_Path, std::ios::binary | std::ios::trunc);
        file << text;
        file.close();
        ASSERT_TRUE(file);
    }

    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("AiOptionSetReload")};
    std::filesystem::path m_Path = m_Directory.Path() / "guard.aioptions";
    JobSystem::WorkStealingThreadPool m_Pool{1};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    AssetManager m_Assets;
    AIECS::AiRegistry m_Registry;
    SharedPtr<AIECS::AiOptionSetAsset> m_Asset;
};

ECS::EntityHandle AddAgent(ECS::World& world, uint16 program)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::AiAgent{.Program = program});
    return entity;
}

} // namespace

TEST_F(AiOptionSetReload, ASavedFileReachesTheRunningAgentAtTheNextAiTick)
{
    const uint16 program = BindFile(kHoldThenHold);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = AddAgent(world, program);
    test.Step();
    ASSERT_EQ(world.GetComponent<Components::AiAgent>(agent)->ActivePath[0], 1u);
    const uint32 firstTick = world.GetComponent<Components::AiAgent>(agent)->EnteredTick;

    Save(kHoldFirst);
    test.Step();

    const Components::AiAgent& running = *world.GetComponent<Components::AiAgent>(agent);
    EXPECT_EQ(running.PathProgram, program);
    EXPECT_EQ(running.ActivePath[0], 0u);
    EXPECT_EQ(running.EnteredTick, firstTick + 1) << "the agent decides on the new options at the AI tick after the save";
}

TEST_F(AiOptionSetReload, AnOptionWhoseTaskChangedExitsWithReloadedAndTheNewTaskStarts)
{
    const uint16 program = BindFile(kHold);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = AddAgent(world, program);
    test.Step();
    ASSERT_EQ(g_HoldEnters, 1u);

    Save(kWait);
    test.Step();

    EXPECT_EQ(g_HoldExits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Reloaded});
    EXPECT_EQ(g_WaitEnters, 1u);
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->ActivePath[0], 0u);
}

TEST_F(AiOptionSetReload, AProgramThatGameCodeLoadsFromTheAssetFollowsItsFile)
{
    Write(kHoldThenHold);
    m_Asset = std::make_shared<AIECS::AiOptionSetAsset>(GUID::Generate(), m_Path);
    ASSERT_TRUE(m_Asset->Load());
    const uint16 program = m_Registry.LoadProgram(m_Asset);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = AddAgent(world, program);
    test.Step();

    Save(kHoldFirst);
    test.Step();

    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->ActivePath[0], 0u);
}

TEST_F(AiOptionSetReload, AnOptionThatKeepsItsTaskKeepsRunningWithNoExitAndNoEnter)
{
    const uint16 program = BindFile(kHold);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = AddAgent(world, program);
    test.Step();
    const uint32 firstTick = world.GetComponent<Components::AiAgent>(agent)->EnteredTick;

    Save(kHoldLighter);
    test.Step();

    EXPECT_TRUE(g_HoldExits.empty());
    EXPECT_EQ(g_HoldEnters, 1u);
    const Components::AiAgent& running = *world.GetComponent<Components::AiAgent>(agent);
    EXPECT_EQ(running.EnteredTick, firstTick);
    EXPECT_FLOAT_EQ(running.ActiveScore, 0.5f);
}

TEST_F(AiOptionSetReload, AnExitedOptionChoosesInTheSameAiTickAtACadenceOfFour)
{
    const uint16 program = BindFile(kHold);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = world.CreateEntity();
    world.AddComponentImmediate(agent, Components::AiAgent{.Program = program, .Cadence = 4});
    for (uint32 step = 0; step < 8 && g_HoldEnters == 0; ++step)
        test.Step();
    ASSERT_EQ(g_HoldEnters, 1u);

    Save(kWait);
    test.Step();

    EXPECT_EQ(g_HoldExits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Reloaded});
    EXPECT_EQ(g_WaitEnters, 1u);
}

TEST_F(AiOptionSetReload, ANewFileWhoseCooldownCellsDoNotFitExitsTheTaskWithReloaded)
{
    const uint16 program = BindFile(R"({ "cooldownCell": 6, "options": [
        { "task": "OptionReloadTest.Hold", "weight": 0.9, "cooldownTicks": 5, "considerations": [] } ] })");
    AIECS::AiTestWorld test(m_Registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = AddAgent(world, program);
    world.AddComponentImmediate(agent, Components::AiCellsSmall{});
    test.Step();
    ASSERT_EQ(g_HoldEnters, 1u);

    // Three cooldown cells from cell 6 do not fit in the eight cells of AiCellsSmall.
    Save(R"({ "cooldownCell": 6, "options": [
        { "task": "OptionReloadTest.Hold", "weight": 0.9, "cooldownTicks": 5, "considerations": [] },
        { "task": "OptionReloadTest.Hold", "weight": 0.5, "cooldownTicks": 5, "considerations": [] },
        { "task": "OptionReloadTest.Hold", "weight": 0.4, "cooldownTicks": 5, "considerations": [] } ] })");
    test.Step(4);

    EXPECT_EQ(g_HoldExits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Reloaded});
}

TEST_F(AiOptionSetReload, AReloadReachesOnlyTheAgentsOfItsProgramInEachWorld)
{
    const uint16 program = BindFile(kHold);
    AIECS::AiOptionSetData otherData;
    std::string error;
    ASSERT_TRUE(AIECS::ParseAiOptionSet(kHold, otherData, error)) << error;
    const uint16 other = m_Registry.CompileProgram(otherData);
    ASSERT_NE(other, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld first(m_Registry, kSeed);
    AIECS::AiTestWorld second(m_Registry, kSeed);
    AddAgent(first.GetWorld(), program);
    const ECS::EntityHandle bystander = AddAgent(first.GetWorld(), other);
    AddAgent(second.GetWorld(), program);
    first.Step();
    second.Step();
    ASSERT_EQ(g_HoldEnters, 3u);

    Save(kWait);
    first.Step();
    second.Step();

    EXPECT_EQ(g_HoldExits, std::vector<AIECS::AiTaskExitReason>(2, AIECS::AiTaskExitReason::Reloaded));
    EXPECT_EQ(g_WaitEnters, 2u);
    const Components::AiAgent& kept = *first.GetWorld().GetComponent<Components::AiAgent>(bystander);
    EXPECT_EQ(kept.PathProgram, other);
    EXPECT_EQ(kept.ActivePath[0], 0u);
}
