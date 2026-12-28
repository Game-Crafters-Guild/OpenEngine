// Entering play mode while the game's scripts build: the entry waits for the build and enters when
// it finishes; Cancel or an exit request drops it; a failed build, native or C#, keeps the editor out
// of play mode until the module rebuilds. The text of an entry that did not start names the cause of that entry.

#include <gtest/gtest.h>

#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Entity.h"

#include "../NativeScripting/FakeCMakeBuilds.h"
#include "../NativeScripting/FakeToolchainSearch.h"
#include "../TestTempDir.h"
#include "FakeScriptBuild.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "NativeScripting/NativeScriptManager.h"
#include "PlayMode/PlayModeEntryGate.h"
#include "PlayMode/PlayModeManager.h"

#include <chrono>
#include <string>
#include <thread>
#include <vector>

using GameEngine::EngineCore;
using GameEngine::Editor::PlayModeEntryGate;
using GameEngine::Editor::PlayModeManager;
using GameEngine::Editor::PlayModeState;
using GameEngine::EditorTesting::FakeScriptBuild;

namespace
{

class PlayModeEntryGateTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            GameEngine::ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    // A world with one entity, so the pre-play snapshot is not empty.
    static void AttachWorld(PlayModeManager& playMode)
    {
        auto* world = EngineCore::GetInstance().EnsurePrimaryWorld();
        ASSERT_NE(world, nullptr);
        world->Clear();
        (void)world->CreateEntity();
        world->ProcessCommands();
        playMode.SetWorld(world);
    }
};

} // namespace

TEST_F(PlayModeEntryGateTests, PlayWaitsForTheScriptBuildAndStartsWhenItFinishes)
{
    FakeScriptBuild build;
    build.Snapshot.Building = true;
    PlayModeManager playMode(build.Probe());
    AttachWorld(playMode);

    playMode.EnterPlayMode();
    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit) << "play started while scripts were building";
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Waiting);

    playMode.Tick(0.0f);
    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);

    build.Snapshot.Building = false;
    playMode.Tick(0.0f);
    EXPECT_EQ(playMode.GetState(), PlayModeState::Play);
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Idle);

    playMode.ExitPlayMode();
}

TEST_F(PlayModeEntryGateTests, CancelOrAnExitRequestDropsTheWaitingEntry)
{
    FakeScriptBuild build;
    build.Snapshot.Building = true;
    PlayModeManager playMode(build.Probe());
    AttachWorld(playMode);

    playMode.EnterPlayMode();
    playMode.GetEntryGate().Cancel();
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Idle);

    playMode.EnterPlayMode();
    playMode.ExitPlayMode();
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Idle);

    build.Snapshot.Building = false;
    playMode.Tick(0.0f);
    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit) << "a dropped entry entered play mode when the build finished";
}

TEST_F(PlayModeEntryGateTests, AFailedBuildKeepsTheEditorOutOfPlayUntilTheModuleRebuilds)
{
    FakeScriptBuild build;
    build.Snapshot.Building = true;
    PlayModeManager playMode(build.Probe());
    AttachWorld(playMode);

    playMode.EnterPlayMode();
    build.Snapshot.Building = false;
    build.Snapshot.FailedModules = {"Breakout"};
    build.Snapshot.FirstError = "BreakoutSystem.cpp(296): error C2059: syntax error: 'this'";
    playMode.Tick(0.0f);
    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Failed);
    EXPECT_EQ(playMode.GetEntryGate().GetSnapshot().FirstError, build.Snapshot.FirstError);
    EXPECT_EQ(playMode.DescribeEntryNotStarted(),
              "The latest script build failed: Breakout (BreakoutSystem.cpp(296): error C2059: syntax error: 'this'). "
              "Fix the error, then enter Play Mode when the script build succeeds.");

    // Play again with no build in flight: the failed C# compile is the latest outcome, so play is
    // refused rather than run on the last good code.
    playMode.GetEntryGate().Cancel();
    build.Snapshot.FailedModules = {"C# scripts"};
    playMode.EnterPlayMode();
    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit) << "play ran on the code of a failed build";
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Failed);

    build.Snapshot.FailedModules.clear();
    playMode.EnterPlayMode();
    EXPECT_EQ(playMode.GetState(), PlayModeState::Play);

    playMode.ExitPlayMode();
}

// The gate keeps its failed phase until an entry reaches it. An entry refused before the gate states its own
// cause, not the old build failure.
TEST_F(PlayModeEntryGateTests, AnEntryRefusedBeforeTheGateStatesItsOwnCauseAfterAnOldFailedBuild)
{
    FakeScriptBuild build;
    build.Snapshot.Building = true;
    PlayModeManager playMode(build.Probe());
    AttachWorld(playMode);
    playMode.EnterPlayMode();
    build.Snapshot.Building = false;
    build.Snapshot.FailedModules = {"Breakout"};
    playMode.Tick(0.0f);
    ASSERT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Failed);

    build.Snapshot.FailedModules.clear();
    playMode.SetWorld(nullptr);
    playMode.EnterPlayMode();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(playMode.DescribeEntryNotStarted(), "No world is open. Open a scene, then enter Play Mode.");
}

// A held entry still starts play when the build ends, so a later entry refused before the gate leaves no
// text while the gate waits. The refusal shows when the wait ends without play.
TEST_F(PlayModeEntryGateTests, AnEntryRefusedWhileAnEarlierEntryWaitsLeavesTheWaitToDecide)
{
    FakeScriptBuild build;
    build.Snapshot.Building = true;
    PlayModeManager playMode(build.Probe());
    AttachWorld(playMode);
    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Waiting);

    playMode.SetWorld(nullptr);
    playMode.EnterPlayMode();
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Waiting);
    EXPECT_TRUE(playMode.DescribeEntryNotStarted().empty()) << playMode.DescribeEntryNotStarted();

    // The held entry runs again when the build ends and meets the same cause.
    build.Snapshot.Building = false;
    playMode.Tick(0.0f);
    EXPECT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(playMode.DescribeEntryNotStarted(), "No world is open. Open a scene, then enter Play Mode.");

    // A wait that ends on a failed build leaves the refusal of the later entry, which comes before the failure.
    AttachWorld(playMode);
    build.Snapshot.Building = true;
    playMode.EnterPlayMode();
    playMode.SetWorld(nullptr);
    playMode.EnterPlayMode();
    build.Snapshot.Building = false;
    build.Snapshot.FailedModules = {"Breakout"};
    playMode.Tick(0.0f);
    EXPECT_EQ(playMode.GetEntryGate().GetPhase(), PlayModeEntryGate::Phase::Failed);
    EXPECT_EQ(playMode.DescribeEntryNotStarted(), "No world is open. Open a scene, then enter Play Mode.");
}

// A caller reads the cause after its own entry, so an entry that starts play leaves no earlier cause behind.
TEST_F(PlayModeEntryGateTests, AnEntryThatStartsPlayClearsTheEarlierRefusal)
{
    FakeScriptBuild build;
    PlayModeManager playMode(build.Probe());
    playMode.EnterPlayMode();
    ASSERT_FALSE(playMode.DescribeEntryNotStarted().empty());

    AttachWorld(playMode);
    playMode.EnterPlayMode();

    EXPECT_EQ(playMode.GetState(), PlayModeState::Play);
    EXPECT_TRUE(playMode.DescribeEntryNotStarted().empty()) << playMode.DescribeEntryNotStarted();

    playMode.ExitPlayMode();
}

// The message of an entry that waits says what the build does, also while the editor still looks for the compiler.
TEST_F(PlayModeEntryGateTests, TheWaitNamesTheSearchForTheCompiler)
{
    namespace ns = GameEngine::NativeScripting;
    const GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_pmeg_search"));
    const ns::Testing::FakeToolchainSearch search(ns::Testing::FakeToolchainSearch::Found(),
                                                  ns::Testing::FakeToolchainSearch::Start::Held);
    EngineCore& engine = EngineCore::GetInstance();
    ns::NativeScriptManager* native = engine.GetNativeScriptManager();
    ASSERT_NE(native, nullptr);
    native->Shutdown(); // its search ran at the start of the engine
    {
        JobSystem::WorkStealingThreadPool pool(1);
        ASSERT_TRUE(native->Initialize(&pool));
        native->SetPackageModuleConfigs({ns::Testing::MakeFakeBuildModule(scratch.Path(), "Doors")});
        native->RequestRebuild();
        native->Tick();
        // Stops a build that never starts to wait.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (native->CurrentBuildProgress().Stage.empty() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));

        const GameEngine::Editor::ScriptBuildSnapshot snapshot = GameEngine::Editor::ReadScriptBuildSnapshot();

        EXPECT_TRUE(snapshot.Building);
        EXPECT_EQ(snapshot.Activity, "Doors: looking for the compiler");
        native->Shutdown();
    }
    // The engine's manager goes back to no module, for the tests after this one.
    ASSERT_TRUE(native->Initialize(nullptr));
    native->SetPackageModuleConfigs({});
    native->Tick();
    EXPECT_FALSE(GameEngine::Editor::ReadScriptBuildSnapshot().Building);
    EXPECT_TRUE(native->FailedShippedModules().empty());
}
