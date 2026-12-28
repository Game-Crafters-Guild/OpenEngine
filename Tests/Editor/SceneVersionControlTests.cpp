// SceneVersionControl asks version control about the active scene on jobs: the UI thread never runs a provider, the
// base is read once per change of the file, its status, the provider or a reload, an unchanged scene is not parsed,
// and an answer about an older scene or an older request never arrives.

#include "VersionControl/SceneVersionControl.h"

#include "SceneVersionControlFake.h"

#include "../HangGuard.h"
#include "../TestTempDir.h"

#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using GameEngine::VCSFileStatus;
using GameEngine::VCSLockState;
using GameEngine::Editor::SceneDiffState;
using GameEngine::Editor::SceneLockAction;
using GameEngine::Editor::SceneObjectDiff;
using GameEngine::Editor::SceneVersionControl;
using GameEngine::Editor::Testing::RegisterSceneVcsFake;
using GameEngine::Editor::Testing::SceneVcsFake;

constexpr std::string_view kScene = "[scene name=\"Test\" version=1]\n"
                                    "[entity id=\"lamp\"]\n"
                                    "Name.value = \"Lamp\"\n"
                                    "Light.intensity = 5\n";
constexpr std::string_view kSceneCheckedOutWithCrlf = "[scene name=\"Test\" version=1]\r\n"
                                                      "[entity id=\"lamp\"]\r\n"
                                                      "Name.value = \"Lamp\"\r\n"
                                                      "Light.intensity = 5\r\n";
constexpr std::string_view kSceneWithABrighterLamp = "[scene name=\"Test\" version=1]\n"
                                                     "[entity id=\"lamp\"]\n"
                                                     "Name.value = \"Lamp\"\n"
                                                     "Light.intensity = 9\n";

// Holds what waits on it until Open, which the destructor calls too, so a failed test does not hang.
class Gate
{
public:
    ~Gate() { Open(); }
    void Wait() const { m_Opened.wait(); }
    void Open()
    {
        if (!std::exchange(m_IsOpen, true))
            m_Open.set_value();
    }

private:
    bool m_IsOpen = false;
    std::promise<void> m_Open;
    std::shared_future<void> m_Opened = m_Open.get_future().share();
};

class SceneVersionControlTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        static SceneVcsFake& first = RegisterSceneVcsFake("sceneVersionControlTest.first", -20);
        static SceneVcsFake& second = RegisterSceneVcsFake("sceneVersionControlTest.second", -10);
        m_Vcs = &first;
        m_SecondVcs = &second;
        first.Reset();
        second.Reset();
        first.Repository = true;
        WriteScene(m_ScenePath, kScene);
        m_ActivePath = &m_ScenePath;
    }

    void TearDown() override
    {
        m_Scene.reset();
        // Other suites in this process expect no active provider.
        m_Vcs->Repository = false;
        m_SecondVcs->Repository = false;
    }

    // With no worker, a job runs inside the Update that starts it, and the next Update takes its answer. A test that
    // holds a job needs workers.
    SceneVersionControl& Start(size_t workers)
    {
        m_Scene.reset();
        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(workers);
        m_Scene = std::make_unique<SceneVersionControl>(*m_Pool);
        m_Scene->SetScenePathProvider([this]() { return m_ActivePath; });
        m_Listener = m_Scene->AddListener([this]() { ++m_Heard; });
        return *m_Scene;
    }

    void UpdateTwice()
    {
        m_Scene->Update();
        m_Scene->Update();
    }

    void PollStatus()
    {
        m_Scene->NotifyStatusPolled();
        UpdateTwice();
    }

    ::testing::AssertionResult UpdateUntil(const std::function<bool()>& holds)
    {
        return GameEngine::Tests::HoldsBeforeHangGuard([this, &holds]()
                                                       {
                                                           m_Scene->Update();
                                                           return holds();
                                                       });
    }

    static void WriteScene(const std::filesystem::path& path, std::string_view content)
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
    }

    SceneVcsFake* m_Vcs = nullptr;
    SceneVcsFake* m_SecondVcs = nullptr;
    GameEngine::TestUtils::ScopedTempDir m_Folder{GameEngine::TestUtils::MakeUniqueTempDirectory("ge_scene_vcs")};
    std::filesystem::path m_ScenePath = m_Folder.Path() / "Main.scene";
    const std::filesystem::path* m_ActivePath = nullptr;
    int m_Heard = 0;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    std::unique_ptr<SceneVersionControl> m_Scene;
    GameEngine::EventSubscription m_Listener;
};

} // namespace

TEST_F(SceneVersionControlTests, ASlowProviderHoldsNoUpdateAndIsAskedOnAJob)
{
    Gate gate;
    m_Vcs->BaseContent = std::string(kScene);
    m_Vcs->OnBaseRead = [&gate](const std::filesystem::path&) { gate.Wait(); };
    m_Vcs->OnLockQuery = [&gate](const std::filesystem::path&) { gate.Wait(); };
    WriteScene(m_ScenePath, kSceneWithABrighterLamp);
    SceneVersionControl& scene = Start(2);

    // The gate is shut: an Update that waits for either answer never returns.
    ASSERT_TRUE(UpdateUntil([this]() { return m_Vcs->BaseReads == 1 && m_Vcs->LockQueries == 1; }));
    EXPECT_NE(m_Vcs->AskedOnThread.load(), std::this_thread::get_id()) << "the UI thread ran the provider";
    EXPECT_EQ(scene.Changes(), nullptr);
    m_Heard = 0;

    gate.Open();
    ASSERT_TRUE(UpdateUntil([&scene]() { return scene.Changes() != nullptr; }));
    EXPECT_GE(m_Heard, 1) << "the panels did not hear of the answer";
    ASSERT_EQ(scene.Changes()->Entities.size(), 1u);
    EXPECT_EQ(scene.Changes()->Entities.at("entity:lamp").State, SceneDiffState::Modified);
    EXPECT_EQ(scene.ProviderName(), "sceneVersionControlTest.first");
}

TEST_F(SceneVersionControlTests, AnUnchangedSceneIsNotParsedAlsoWithOtherLineEnds)
{
    m_Vcs->BaseContent = std::string(kScene);
    for (const std::string_view onDisk : {kScene, kSceneCheckedOutWithCrlf})
    {
        WriteScene(m_ScenePath, onDisk);
        SceneVersionControl& scene = Start(0);
        UpdateTwice();
        ASSERT_NE(scene.Changes(), nullptr);
        EXPECT_TRUE(scene.Changes()->HasBase);
        EXPECT_TRUE(scene.Changes()->Entities.empty());
        EXPECT_EQ(scene.Changes()->ParsedSections, 0u) << "a scene that equals its base was parsed";
    }

    WriteScene(m_ScenePath, kSceneWithABrighterLamp);
    SceneVersionControl& changed = Start(0);
    UpdateTwice();
    ASSERT_NE(changed.Changes(), nullptr);
    EXPECT_EQ(changed.Changes()->ParsedSections, 2u) << "the count does not follow the parse";
}

TEST_F(SceneVersionControlTests, AStatusPollWithNoChangeReadsNoContent)
{
    m_Vcs->BaseContent = std::string(kScene);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    const auto* loaded = scene.Changes();
    ASSERT_NE(loaded, nullptr);
    m_Heard = 0;
    for (int poll = 0; poll < 5; ++poll)
        PollStatus();
    EXPECT_EQ(m_Vcs->BaseReads, 1);
    EXPECT_EQ(m_Heard, 0) << "the panels refresh only for a new answer";
    EXPECT_EQ(scene.Changes(), loaded);
}

TEST_F(SceneVersionControlTests, AnAbsentBaseIsReadOnceAndNamesNoEntity)
{
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    PollStatus();
    ASSERT_NE(scene.Changes(), nullptr);
    EXPECT_TRUE(scene.Changes()->Entities.empty()) << "a missing base is no diff, never a scene of added entities";
    EXPECT_FALSE(scene.Changes()->HasBase);
    EXPECT_EQ(m_Vcs->BaseReads, 1);

    const SceneVersionControl::EntityAnswer lamp = scene.FindEntity("lamp");
    EXPECT_EQ(lamp.Diff, nullptr);
    EXPECT_FALSE(lamp.IsReading) << "without a base there is nothing to compare a live edit with";
}

TEST_F(SceneVersionControlTests, AnEmptyBaseHoldsNoObjectSoEveryEntityIsAdded)
{
    m_Vcs->Status = VCSFileStatus::Modified;
    m_Vcs->BaseContent = std::string{};
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    ASSERT_NE(scene.Changes(), nullptr);
    ASSERT_EQ(scene.Changes()->Entities.size(), 1u) << "an empty file in the base is a base, not a missing base";
    EXPECT_EQ(scene.Changes()->Entities.at("entity:lamp").State, SceneDiffState::Added);
}

TEST_F(SceneVersionControlTests, AnUnversionedSceneIsAddedWithNoBaseRead)
{
    m_Vcs->Status = VCSFileStatus::Unversioned;
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    ASSERT_NE(scene.Changes(), nullptr);
    EXPECT_EQ(scene.Changes()->Entities.size(), 1u);
    EXPECT_EQ(m_Vcs->BaseReads, 0);
}

TEST_F(SceneVersionControlTests, AChangeOfTheFileLoadsAgainAtTheNextPoll)
{
    m_Vcs->BaseContent = std::string(kScene);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();

    WriteScene(m_ScenePath, std::string(kScene) + "Light.range = 3\n");
    PollStatus();
    EXPECT_EQ(m_Vcs->BaseReads, 2) << "a new size loads again";
    EXPECT_EQ(scene.Changes()->Entities.size(), 1u);

    std::filesystem::last_write_time(
        m_ScenePath, std::filesystem::last_write_time(m_ScenePath) + std::chrono::seconds(5));
    PollStatus();
    EXPECT_EQ(m_Vcs->BaseReads, 3) << "a new write time loads again";
}

// A commit moves the base and leaves the file as it is, so only the status tells of it.
TEST_F(SceneVersionControlTests, ACommitClearsTheMarkersAtTheNextPoll)
{
    m_Vcs->Status = VCSFileStatus::Modified;
    m_Vcs->BaseContent = std::string(kSceneWithABrighterLamp);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    ASSERT_EQ(scene.Changes()->Entities.size(), 1u);

    m_Vcs->BaseContent = std::string(kScene);
    m_Vcs->Status = VCSFileStatus::Clean;
    PollStatus();
    EXPECT_EQ(m_Vcs->BaseReads, 2);
    EXPECT_TRUE(scene.Changes()->Entities.empty());
}

// A provider reports Clean before its first poll and right after a save.
TEST_F(SceneVersionControlTests, AStatusThatOnlyConfirmsTheChangesReadsNoContent)
{
    m_Vcs->BaseContent = std::string(kSceneWithABrighterLamp);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    ASSERT_EQ(scene.Changes()->Entities.size(), 1u);
    m_Vcs->Status = VCSFileStatus::Modified;
    PollStatus();
    EXPECT_EQ(m_Vcs->BaseReads, 1) << "each save loads the scene twice";

    // The confirmed status is the known one now, so the commit that follows shows.
    m_Vcs->BaseContent = std::string(kScene);
    m_Vcs->Status = VCSFileStatus::Clean;
    PollStatus();
    EXPECT_EQ(m_Vcs->BaseReads, 2);
    EXPECT_TRUE(scene.Changes()->Entities.empty());
}

TEST_F(SceneVersionControlTests, AStatusThatContradictsAnEmptyDiffLoadsAgain)
{
    m_Vcs->BaseContent = std::string(kScene);
    Start(0);
    UpdateTwice();
    m_Vcs->Status = VCSFileStatus::Modified;
    PollStatus();
    EXPECT_EQ(m_Vcs->BaseReads, 2);
}

TEST_F(SceneVersionControlTests, AReloadReadsTheBaseAgainAndKeepsTheOldAnswerMeanwhile)
{
    m_Vcs->BaseContent = std::string(kSceneWithABrighterLamp);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    ASSERT_EQ(scene.Changes()->Entities.size(), 1u);
    m_Vcs->BaseContent = std::string(kScene);
    scene.ReloadChanges();
    EXPECT_EQ(scene.Changes()->Entities.size(), 1u) << "the markers went before the new answer came";
    UpdateTwice();
    EXPECT_EQ(m_Vcs->BaseReads, 2);
    EXPECT_TRUE(scene.Changes()->Entities.empty());
}

TEST_F(SceneVersionControlTests, AProviderSwitchAsksTheNewProvider)
{
    Start(0);
    UpdateTwice();
    m_Vcs->Repository = false;
    m_SecondVcs->Repository = true;
    PollStatus();
    EXPECT_EQ(m_SecondVcs->BaseReads, 1);
    EXPECT_EQ(m_SecondVcs->LockQueries, 1);
    EXPECT_EQ(m_Scene->ProviderName(), "sceneVersionControlTest.second");
}

TEST_F(SceneVersionControlTests, TheAnswerOfTheSceneBeforeASwitchNeverArrives)
{
    const std::filesystem::path otherPath = m_Folder.Path() / "Other.scene";
    WriteScene(otherPath, "[scene name=\"Other\" version=1]\n[entity id=\"door\"]\nName.value = \"Door\"\n");
    m_Vcs->BaseContent = std::string{};
    Gate gate;
    std::atomic<int> loadsOfMain{0};
    m_Vcs->OnBaseRead = [&](const std::filesystem::path& path)
    {
        if (path.filename() != "Main.scene")
            return;
        gate.Wait();
        ++loadsOfMain;
    };
    m_Vcs->Status = VCSFileStatus::Modified;
    SceneVersionControl& scene = Start(2);
    std::vector<std::string> namesHeard;
    const GameEngine::EventSubscription names = scene.AddListener([&scene, &namesHeard]()
                                                                  {
                                                                      if (scene.Changes())
                                                                          for (const auto& [key, object] : scene.Changes()->Entities)
                                                                              namesHeard.push_back(key);
                                                                  });
    ASSERT_TRUE(UpdateUntil([this]() { return m_Vcs->BaseReads == 1; }));

    m_ActivePath = &otherPath;
    scene.Update();
    EXPECT_EQ(scene.Changes(), nullptr);
    gate.Open();
    ASSERT_TRUE(UpdateUntil([&scene]() { return scene.Changes() != nullptr; }));
    ASSERT_EQ(loadsOfMain, 1) << "the older load did not end, so the test proves nothing";
    scene.Update();
    EXPECT_EQ(namesHeard, std::vector<std::string>{"entity:door"}) << "an answer about the older scene arrived";
}

TEST_F(SceneVersionControlTests, ASceneSwitchDropsTheAnswersAtOnce)
{
    m_Vcs->BaseContent = std::string(kSceneWithABrighterLamp);
    m_Vcs->Lock.State = VCSLockState::LockedByOthers;
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    ASSERT_NE(scene.Changes(), nullptr);
    ASSERT_EQ(scene.Lock().State, VCSLockState::LockedByOthers);

    m_Heard = 0;
    m_ActivePath = nullptr;
    scene.Update();
    EXPECT_EQ(scene.Changes(), nullptr);
    EXPECT_EQ(scene.Lock().State, VCSLockState::Unsupported);
    EXPECT_TRUE(scene.ProviderName().empty());
    EXPECT_EQ(m_Heard, 1);
}

// A live edit of an entity that the file did not change is compared with its base values.
TEST_F(SceneVersionControlTests, AnUnchangedEntityGivesItsBaseValues)
{
    m_Vcs->BaseContent = std::string(kScene);
    WriteScene(m_ScenePath, kSceneCheckedOutWithCrlf);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    m_Heard = 0;

    EXPECT_TRUE(scene.FindEntity("lamp").IsReading);
    EXPECT_TRUE(scene.FindEntity("door").IsReading);
    UpdateTwice();
    EXPECT_GE(m_Heard, 1);
    const SceneVersionControl::EntityAnswer lamp = scene.FindEntity("lamp");
    ASSERT_NE(lamp.Diff, nullptr);
    EXPECT_FALSE(lamp.IsReading);
    EXPECT_EQ(lamp.Diff->StableKey, "entity:lamp");
    EXPECT_EQ(lamp.Diff->State, SceneDiffState::Unchanged);
    ASSERT_EQ(lamp.Diff->Properties.size(), 2u);
    EXPECT_EQ(lamp.Diff->Properties[1].Key, "Light.intensity");
    EXPECT_EQ(lamp.Diff->Properties[1].OriginalValue, "5");
    UpdateTwice();
    const SceneVersionControl::EntityAnswer door = scene.FindEntity("door");
    EXPECT_EQ(door.Diff, nullptr);
    EXPECT_FALSE(door.IsReading) << "an entity that the file does not hold is asked again and again";
}

TEST_F(SceneVersionControlTests, AnEntityReadOfAFileThatMovedLoadsTheChangesAgain)
{
    m_Vcs->BaseContent = std::string(kScene);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    WriteScene(m_ScenePath, std::string(kSceneWithABrighterLamp) + "Light.range = 3\n");

    EXPECT_TRUE(scene.FindEntity("lamp").IsReading);
    UpdateTwice();
    UpdateTwice();
    const SceneVersionControl::EntityAnswer lamp = scene.FindEntity("lamp");
    ASSERT_NE(lamp.Diff, nullptr);
    EXPECT_EQ(lamp.Diff->State, SceneDiffState::Modified) << "the values are those of a file that is no more";
}

// A read that waits takes the facts of the file when it starts, and a reload has dropped them by then.
TEST_F(SceneVersionControlTests, AReadThatFindsAnotherFileDropsTheReadsThatWait)
{
    m_Vcs->BaseContent = std::string(kScene);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    WriteScene(m_ScenePath, std::string(kSceneWithABrighterLamp) + "Light.range = 3\n");

    EXPECT_TRUE(scene.FindEntity("lamp").IsReading);
    EXPECT_TRUE(scene.FindEntity("door").IsReading);
    UpdateTwice();
    const SceneVersionControl::EntityAnswer lamp = scene.FindEntity("lamp");
    ASSERT_NE(lamp.Diff, nullptr);
    EXPECT_EQ(lamp.Diff->State, SceneDiffState::Modified);
    EXPECT_TRUE(scene.FindEntity("door").IsReading) << "the panel cannot ask again";
}

TEST_F(SceneVersionControlTests, ASaveDropsTheEntityReadsThatRunAndWait)
{
    m_Vcs->BaseContent = std::string(kScene);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();

    EXPECT_TRUE(scene.FindEntity("lamp").IsReading);
    EXPECT_TRUE(scene.FindEntity("door").IsReading);
    WriteScene(m_ScenePath, std::string(kSceneWithABrighterLamp) + "Light.range = 3\n");
    // With no provider the save starts no load. So the updates see these reads before the new changes, which drop them
    // too, are there. A slow load gives the same order.
    m_Vcs->Repository = false;
    scene.ReloadChanges();
    UpdateTwice();
    m_Vcs->Repository = true;
    PollStatus();
    const SceneVersionControl::EntityAnswer lamp = scene.FindEntity("lamp");
    ASSERT_NE(lamp.Diff, nullptr);
    EXPECT_EQ(lamp.Diff->State, SceneDiffState::Modified);
    EXPECT_TRUE(scene.FindEntity("door").IsReading) << "the panel cannot ask again";
}

TEST_F(SceneVersionControlTests, AnEntityReadThatFailsStillGivesAnAnswer)
{
    m_Vcs->BaseContent = std::string(kScene);
    SceneVersionControl& scene = Start(0);
    UpdateTwice();
    // A pool that has shut down refuses the job, which then ends with no result, as a job that throws does.
    m_Pool->Shutdown();
    EXPECT_TRUE(scene.FindEntity("lamp").IsReading);
    m_Heard = 0;
    scene.Update();
    EXPECT_EQ(m_Heard, 1) << "a menu that waits for the values never opens";
    const SceneVersionControl::EntityAnswer lamp = scene.FindEntity("lamp");
    EXPECT_EQ(lamp.Diff, nullptr);
    EXPECT_FALSE(lamp.IsReading) << "each frame reads the file again";
}

TEST_F(SceneVersionControlTests, EveryLockActionRunsAlsoWhenANewerOneComesWhileOneRuns)
{
    Gate gate;
    m_Vcs->OnLockQuery = [&gate](const std::filesystem::path&) { gate.Wait(); };
    SceneVersionControl& scene = Start(2);
    ASSERT_TRUE(UpdateUntil([this]() { return m_Vcs->LockQueries == 1; }));

    scene.RunLockAction(SceneLockAction::Request);
    scene.RunLockAction(SceneLockAction::Acquire);
    scene.RunLockAction(SceneLockAction::Release);
    scene.RefreshLock();
    EXPECT_TRUE(m_Vcs->LockActions().empty());
    m_Vcs->Lock.State = VCSLockState::Unlocked;
    gate.Open();
    ASSERT_TRUE(UpdateUntil([this]() { return m_Vcs->LockQueries == 2; }));
    ASSERT_TRUE(UpdateUntil([&scene]() { return scene.Lock().State == VCSLockState::Unlocked; }));
    EXPECT_EQ(m_Vcs->LockActions(), (std::vector<std::string>{"request", "acquire", "release"}));
}

TEST_F(SceneVersionControlTests, AnIdleUpdateStartsNothing)
{
    m_Vcs->BaseContent = std::string(kScene);
    Start(0);
    UpdateTwice();
    m_Heard = 0;
    for (int frame = 0; frame < 100; ++frame)
        m_Scene->Update();
    EXPECT_EQ(m_Vcs->BaseReads, 1);
    EXPECT_EQ(m_Vcs->LockQueries, 1);
    EXPECT_EQ(m_Heard, 0);
}
