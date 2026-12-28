// The Recording page is a view of the movie recorder controller. The Editor rebuilds that page
// when a recording ends, so the view that shows the end of a recording is a new one. The controller also writes
// the game config of a standalone recording.

#include "Core/Engine.h"
#include "Core/StandardPaths.h"
#include "Editor/Settings/Render/RenderPipelineSettings.h"
#include "Editor/Settings/SettingsStore.h"
#include "Engine/Build/GameConfig.h"
#include "MovieRecorderController.h"
#include "Platform/Shell.h"
#include "SharedEditorEngineTest.h"
#include "Types/PathUtils.h"
#include "Video/VideoWriter.h"

#include "../HangGuard.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace GameEngine::Editor
{
struct MovieRecorderControllerTestAccess
{
    // What the Game View's status callback does when the encoder closes the file.
    static void FinishRecording(MovieRecorderController& controller, const std::filesystem::path& output,
                                const std::string& message)
    {
        controller.m_PendingFinalizationPath = output;
        controller.m_ActiveRecordingPath = output;
        std::lock_guard<std::mutex> lock(controller.m_Finalization->Mutex);
        controller.m_Finalization->Message = message;
        controller.m_Finalization->Pending = true;
    }

    static bool AttachStandalonePlayer(MovieRecorderController& controller,
                                       const std::filesystem::path& executable,
                                       const std::vector<std::string>& arguments,
                                       const std::filesystem::path& outputPath,
                                       const std::filesystem::path& errorPath = {})
    {
        Platform::ChildProcess child = Platform::ChildProcess::Launch(executable, arguments, executable.parent_path());
        if (!child.IsValid())
        {
            return false;
        }
        controller.m_StandalonePlayer = std::move(child);
        controller.m_StandalonePlayerOutputPath = outputPath;
        controller.m_StandalonePlayerErrorPath = errorPath;
        return true;
    }

    static bool LaunchStandalonePlayer(MovieRecorderController& controller,
                                       const std::filesystem::path& executable,
                                       const std::vector<std::string>& arguments,
                                       const std::filesystem::path& outputPath,
                                       const std::filesystem::path& errorPath = {})
    {
        return controller.LaunchStandalonePlayer(executable, arguments, outputPath, errorPath);
    }

    static std::filesystem::path WriteMovieGameConfig(MovieRecorderController& controller,
                                                      const MovieRecorderController::Settings& settings)
    {
        return controller.WriteMovieGameConfig(settings);
    }
};
} // namespace GameEngine::Editor

namespace
{
using GameEngine::Editor::IMovieRecorderView;
using GameEngine::Editor::MovieRecorderController;
using GameEngine::Editor::MovieRecorderControllerTestAccess;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;

#if defined(_WIN32)
constexpr const char* kProbeName = "ProcessStreamProbe.exe";
#else
constexpr const char* kProbeName = "ProcessStreamProbe";
#endif
constexpr std::chrono::milliseconds kStandalonePollStep{10};

std::filesystem::path ProbeExecutablePath()
{
    return GameEngine::Platform::GetExecutablePath().parent_path() / kProbeName;
}

std::string ExpectedPlayerLogSuffix()
{
    return "See the Player log in " + GameEngine::PathToUtf8(GameEngine::StandardPaths::UserLogsRoot("Movie Recorder")) +
           ".";
}

bool TickUntilStandaloneEnds(MovieRecorderController& controller)
{
    const auto deadline = std::chrono::steady_clock::now() + GameEngine::Tests::kHangGuard;
    while (controller.IsSessionActive())
    {
        controller.Tick();
        if (!controller.IsSessionActive())
        {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(kStandalonePollStep);
    }
    return true;
}

// The status line of a Recording page.
class StatusLineView final : public IMovieRecorderView
{
public:
    void Tick() override {}
    void OnRecorderStatus(const std::string& message, bool warning) override
    {
        Status = message;
        Warning = warning;
    }
    void OnRecordingStarted(const std::filesystem::path&) override {}
    void OnRecordingStopRequested(const std::filesystem::path&) override {}
    void OnRecordingFinished(const std::filesystem::path& path) override
    {
        ++FinishedCount;
        LastFinishedPath = path;
    }
    void OnExternalRecordingFinished(const std::filesystem::path&) override {}
    void OnChoosePathRequested() override {}
    void FlushSettingsToStore() override {}
    void OnRecorderSettingsChanged() override {}

    std::string Status;
    bool Warning = false;
    int FinishedCount = 0;
    std::filesystem::path LastFinishedPath;
};

// The page rebuild that the Editor's finish hook causes: the old view goes and a new one registers.
std::string StatusOfThePageAfterTheRecordingEnds(const std::string& endText)
{
    MovieRecorderController controller;
    auto page = std::make_unique<StatusLineView>();
    controller.RegisterView(page.get());
    controller.SetOnRecordingFinished([&controller, &page](const std::filesystem::path&) {
        controller.UnregisterView(page.get());
        page = std::make_unique<StatusLineView>();
        controller.RegisterView(page.get());
    });

    MovieRecorderControllerTestAccess::FinishRecording(controller, "ge_movie_recorder_rebuild.mp4", endText);
    controller.Tick();
    controller.UnregisterView(page.get());
    return page->Status;
}

TEST(MovieRecorderControllerTest, ARebuiltRecordingPageShowsTheEndOfARecording)
{
    const std::string finished = "Recording finished: ge_movie_recorder_rebuild.mp4";
    EXPECT_EQ(StatusOfThePageAfterTheRecordingEnds(finished), finished);

    const std::string failed = "The h264_mf encoder failed to open (Generic error in an external library). A "
                               "hardware h264 encoder on this machine refused this recording";
    EXPECT_EQ(StatusOfThePageAfterTheRecordingEnds(failed), failed);
}

TEST(MovieRecorderControllerTest, AStandalonePlayerThatExitsWithFailureReportsFailureAndDoesNotFinish)
{
    const ScopedTempDir tempDir(MakeUniqueTempDirectory("movie-recorder-standalone-fail"));
    const std::filesystem::path outputPath = tempDir.Path() / "failed.mp4";

    MovieRecorderController controller;
    StatusLineView view;
    controller.RegisterView(&view);
    int hookFinishedCount = 0;
    controller.SetOnRecordingFinished([&hookFinishedCount](const std::filesystem::path&) { ++hookFinishedCount; });

    // ProcessStreamProbe with no arguments exits immediately with code 2.
    ASSERT_TRUE(MovieRecorderControllerTestAccess::AttachStandalonePlayer(controller, ProbeExecutablePath(), {}, outputPath));
    ASSERT_TRUE(TickUntilStandaloneEnds(controller));
    controller.UnregisterView(&view);

    EXPECT_EQ(view.Status.find("Recording complete"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find("Recording failed"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find("2"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find(ExpectedPlayerLogSuffix()), std::string::npos) << view.Status;
    EXPECT_TRUE(view.Warning);
    EXPECT_TRUE(controller.GetLastRecordingOutputPath().empty());
    EXPECT_EQ(view.FinishedCount, 0);
    EXPECT_EQ(hookFinishedCount, 0);
    EXPECT_FALSE(controller.TakePendingFinishedRecording().has_value());
}

TEST(MovieRecorderControllerTest, ARefusedStandalonePlayerLaunchReportsFailureAndEditorLog)
{
    const ScopedTempDir tempDir(MakeUniqueTempDirectory("movie-recorder-standalone-launch-fail"));
    const std::filesystem::path missingPlayer = tempDir.Path() / "missing-player-executable";
    const std::filesystem::path outputPath = tempDir.Path() / "failed.mp4";
    const std::filesystem::path errorPath = tempDir.Path() / "movie_error.txt";

    MovieRecorderController controller;
    StatusLineView view;
    controller.RegisterView(&view);
    int hookFinishedCount = 0;
    controller.SetOnRecordingFinished([&hookFinishedCount](const std::filesystem::path&) { ++hookFinishedCount; });

    EXPECT_FALSE(MovieRecorderControllerTestAccess::LaunchStandalonePlayer(
        controller, missingPlayer, {}, outputPath, errorPath));
    controller.UnregisterView(&view);

    EXPECT_EQ(view.Status, "Could not launch Player. See the Editor log.");
    EXPECT_TRUE(view.Warning);
    EXPECT_FALSE(controller.IsSessionActive());
    EXPECT_TRUE(controller.GetLastRecordingOutputPath().empty());
    EXPECT_EQ(view.FinishedCount, 0);
    EXPECT_EQ(hookFinishedCount, 0);
}

TEST(MovieRecorderControllerTest, AStandalonePlayerThatExitsZeroWithoutOutputFileReportsFailure)
{
    const ScopedTempDir tempDir(MakeUniqueTempDirectory("movie-recorder-standalone-missing"));
    const std::filesystem::path outputPath = tempDir.Path() / "missing.mp4";

    MovieRecorderController controller;
    StatusLineView view;
    controller.RegisterView(&view);
    int hookFinishedCount = 0;
    controller.SetOnRecordingFinished([&hookFinishedCount](const std::filesystem::path&) { ++hookFinishedCount; });

    // ProcessStreamProbe linger 0 exits cleanly with code 0 without writing outputPath.
    ASSERT_TRUE(MovieRecorderControllerTestAccess::AttachStandalonePlayer(controller, ProbeExecutablePath(), {"linger", "0"}, outputPath));
    ASSERT_TRUE(TickUntilStandaloneEnds(controller));
    controller.UnregisterView(&view);

    EXPECT_EQ(view.Status.find("Recording complete"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find("Recording failed"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find(ExpectedPlayerLogSuffix()), std::string::npos) << view.Status;
    EXPECT_TRUE(view.Warning);
    EXPECT_TRUE(controller.GetLastRecordingOutputPath().empty());
    EXPECT_EQ(view.FinishedCount, 0);
    EXPECT_EQ(hookFinishedCount, 0);
}

TEST(MovieRecorderControllerTest, AStandalonePlayerThatExitsZeroWithZeroByteOutputFileReportsFailure)
{
    const ScopedTempDir tempDir(MakeUniqueTempDirectory("movie-recorder-standalone-empty"));
    const std::filesystem::path outputPath = tempDir.Path() / "empty.mp4";
    {
        std::ofstream emptyFile(outputPath, std::ios::binary);
        ASSERT_TRUE(emptyFile.good());
    }

    MovieRecorderController controller;
    StatusLineView view;
    controller.RegisterView(&view);
    int hookFinishedCount = 0;
    controller.SetOnRecordingFinished([&hookFinishedCount](const std::filesystem::path&) { ++hookFinishedCount; });

    ASSERT_TRUE(MovieRecorderControllerTestAccess::AttachStandalonePlayer(controller, ProbeExecutablePath(), {"linger", "0"}, outputPath));
    ASSERT_TRUE(TickUntilStandaloneEnds(controller));
    controller.UnregisterView(&view);

    EXPECT_EQ(view.Status.find("Recording complete"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find("Recording failed"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find(ExpectedPlayerLogSuffix()), std::string::npos) << view.Status;
    EXPECT_TRUE(view.Warning);
    EXPECT_TRUE(controller.GetLastRecordingOutputPath().empty());
    EXPECT_EQ(view.FinishedCount, 0);
    EXPECT_EQ(hookFinishedCount, 0);
}

TEST(MovieRecorderControllerTest, AStandalonePlayerThatExitsZeroWithOutputFileReportsComplete)
{
    const ScopedTempDir tempDir(MakeUniqueTempDirectory("movie-recorder-standalone-ok"));
    const std::filesystem::path outputPath = tempDir.Path() / "recorded.mp4";
    {
        std::ofstream outputFile(outputPath, std::ios::binary);
        outputFile << "recorded-movie-bytes";
        ASSERT_TRUE(outputFile.good());
    }

    MovieRecorderController controller;
    StatusLineView view;
    controller.RegisterView(&view);
    int hookFinishedCount = 0;
    std::filesystem::path hookFinishedPath;
    controller.SetOnRecordingFinished([&hookFinishedCount, &hookFinishedPath](const std::filesystem::path& path) {
        ++hookFinishedCount;
        hookFinishedPath = path;
    });

    ASSERT_TRUE(MovieRecorderControllerTestAccess::AttachStandalonePlayer(controller, ProbeExecutablePath(), {"linger", "0"}, outputPath));
    ASSERT_TRUE(TickUntilStandaloneEnds(controller));
    controller.UnregisterView(&view);

    EXPECT_EQ(view.Status, "Recording complete: recorded.mp4");
    EXPECT_FALSE(view.Warning);
    EXPECT_EQ(controller.GetLastRecordingOutputPath(), outputPath);
    EXPECT_EQ(view.FinishedCount, 1);
    EXPECT_EQ(view.LastFinishedPath, outputPath);
    EXPECT_EQ(hookFinishedCount, 1);
    EXPECT_EQ(hookFinishedPath, outputPath);
}

TEST(MovieRecorderControllerTest, AStandalonePlayerThatReportsAnEncoderErrorShowsItsCauseAndEditorFix)
{
    const ScopedTempDir tempDir(MakeUniqueTempDirectory("movie-recorder-standalone-error-file"));
    const std::filesystem::path outputPath = tempDir.Path() / "refused.mp4";
    const std::filesystem::path errorPath = tempDir.Path() / "movie_error.txt";
    const std::string writerError = std::format(
        "The h264_mf encoder failed to open (Generic error in an external library). "
        "pass {}=false to use the software encoder",
        GameEngine::Video::kRequireHardwareAccelerationOptionName);
    {
        std::ofstream errorFile(errorPath, std::ios::binary);
        errorFile << writerError;
        ASSERT_TRUE(errorFile.good());
    }

    MovieRecorderController controller;
    StatusLineView view;
    controller.RegisterView(&view);
    int hookFinishedCount = 0;
    controller.SetOnRecordingFinished([&hookFinishedCount](const std::filesystem::path&) { ++hookFinishedCount; });

    ASSERT_TRUE(MovieRecorderControllerTestAccess::AttachStandalonePlayer(
        controller, ProbeExecutablePath(), {}, outputPath, errorPath));
    ASSERT_TRUE(TickUntilStandaloneEnds(controller));
    controller.UnregisterView(&view);

    namespace Prefs = GameEngine::Editor::MovieRecorderPrefs;
    EXPECT_EQ(view.Status.find("Recording complete"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find(writerError), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find(std::string("\"") + Prefs::kEncoderModeAllowSoftwareLabel + "\""), std::string::npos)
        << view.Status;
    EXPECT_TRUE(view.Warning);
    EXPECT_TRUE(controller.GetLastRecordingOutputPath().empty());
    EXPECT_EQ(view.FinishedCount, 0);
    EXPECT_EQ(hookFinishedCount, 0);
    EXPECT_FALSE(std::filesystem::exists(errorPath));
}

TEST(MovieRecorderControllerTest, AStandalonePlayerThatFailsWithAPartialFileDoesNotReportComplete)
{
    const ScopedTempDir tempDir(MakeUniqueTempDirectory("movie-recorder-standalone-partial"));
    const std::filesystem::path outputPath = tempDir.Path() / "partial.mp4";
    {
        std::ofstream partialFile(outputPath, std::ios::binary);
        partialFile << "incomplete-header-bytes";
        ASSERT_TRUE(partialFile.good());
    }

    MovieRecorderController controller;
    StatusLineView view;
    controller.RegisterView(&view);
    int hookFinishedCount = 0;
    controller.SetOnRecordingFinished([&hookFinishedCount](const std::filesystem::path&) { ++hookFinishedCount; });

    ASSERT_TRUE(MovieRecorderControllerTestAccess::AttachStandalonePlayer(controller, ProbeExecutablePath(), {}, outputPath));
    ASSERT_TRUE(TickUntilStandaloneEnds(controller));
    controller.UnregisterView(&view);

    EXPECT_EQ(view.Status.find("Recording complete"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find("Recording failed"), std::string::npos) << view.Status;
    EXPECT_NE(view.Status.find(ExpectedPlayerLogSuffix()), std::string::npos) << view.Status;
    EXPECT_TRUE(view.Warning);
    EXPECT_TRUE(controller.GetLastRecordingOutputPath().empty());
    EXPECT_EQ(view.FinishedCount, 0);
    EXPECT_EQ(hookFinishedCount, 0);
}

TEST(MovieRecorderControllerTest, AStandalonePlayerThatExitsZeroWithReportedErrorReportsFailure)
{
    const ScopedTempDir tempDir(MakeUniqueTempDirectory("movie-recorder-standalone-zero-error"));
    const std::filesystem::path outputPath = tempDir.Path() / "broken.mp4";
    const std::filesystem::path errorPath = tempDir.Path() / "movie_error.txt";
    {
        std::ofstream outputFile(outputPath, std::ios::binary);
        outputFile << "partial-bytes";
        ASSERT_TRUE(outputFile.good());
    }
    {
        std::ofstream errorFile(errorPath, std::ios::binary);
        errorFile << "Movie finalization failed: disk full";
        ASSERT_TRUE(errorFile.good());
    }

    MovieRecorderController controller;
    StatusLineView view;
    controller.RegisterView(&view);
    int hookFinishedCount = 0;
    controller.SetOnRecordingFinished([&hookFinishedCount](const std::filesystem::path&) { ++hookFinishedCount; });

    ASSERT_TRUE(MovieRecorderControllerTestAccess::AttachStandalonePlayer(
        controller, ProbeExecutablePath(), {"linger", "0"}, outputPath, errorPath));
    ASSERT_TRUE(TickUntilStandaloneEnds(controller));
    controller.UnregisterView(&view);

    EXPECT_EQ(view.Status, "Movie finalization failed: disk full");
    EXPECT_TRUE(view.Warning);
    EXPECT_TRUE(controller.GetLastRecordingOutputPath().empty());
    EXPECT_EQ(view.FinishedCount, 0);
    EXPECT_EQ(hookFinishedCount, 0);
    EXPECT_FALSE(std::filesystem::exists(errorPath));
}

TEST(MovieRecorderControllerTest, AStandalonePlayerStillRunningKeepsSessionActiveUntilExit)
{
    const ScopedTempDir tempDir(MakeUniqueTempDirectory("movie-recorder-standalone-running"));
    const std::filesystem::path outputPath = tempDir.Path() / "delayed.mp4";
    {
        std::ofstream outputFile(outputPath, std::ios::binary);
        outputFile << "recorded-movie-bytes";
        ASSERT_TRUE(outputFile.good());
    }

    MovieRecorderController controller;
    StatusLineView view;
    controller.RegisterView(&view);
    int hookFinishedCount = 0;
    controller.SetOnRecordingFinished([&hookFinishedCount](const std::filesystem::path&) { ++hookFinishedCount; });

    ASSERT_TRUE(MovieRecorderControllerTestAccess::AttachStandalonePlayer(
        controller, ProbeExecutablePath(), {"linger", "400"}, outputPath));
    controller.Tick();
    EXPECT_TRUE(controller.IsSessionActive());
    EXPECT_EQ(view.FinishedCount, 0);

    ASSERT_TRUE(TickUntilStandaloneEnds(controller));
    controller.UnregisterView(&view);

    EXPECT_EQ(view.Status, "Recording complete: delayed.mp4");
    EXPECT_FALSE(view.Warning);
    EXPECT_EQ(controller.GetLastRecordingOutputPath(), outputPath);
    EXPECT_EQ(view.FinishedCount, 1);
    EXPECT_EQ(hookFinishedCount, 1);
}

// A recording takes the Editor's pipeline in a folder named "Café" as UTF-8 text, which the Player reads.
// The code page spells this name. This test is red only on a machine whose code page is not UTF-8.
class MovieGameConfigTest : public GameEngine::EditorTesting::SharedEditorEngineTest
{
};

TEST_F(MovieGameConfigTest, ARecordingTakesAnEditorPipelineInAFolderTheCodePageSpellsAsUtf8)
{
    using namespace GameEngine;
    const ScopedTempDir project{MakeUniqueTempDirectory("ge_movie_game_config")};
    const std::string relative = "Caf\xC3\xA9/Custom.rendergraph";
    Editor::SettingsStore store = Editor::OpenProjectSettings(project.Path());
    (void)store.Load();
    ASSERT_TRUE(Editor::PersistActiveRenderPipelinePathToProjectSettings(store, PathFromUtf8(relative), "test"));

    EngineCore& engine = EngineCore::GetInstance();
    const std::filesystem::path previousRoot = engine.GetWorkspaceRoot();
    engine.SetWorkspaceRoot(project.Path());
    MovieRecorderController controller;
    controller.SetGetCurrentScenePath(
        [&engine]() { return std::optional<std::filesystem::path>(engine.GetResolvedAssetRoot() / "Main.scene"); });
    const std::filesystem::path config =
        MovieRecorderControllerTestAccess::WriteMovieGameConfig(controller, MovieRecorderController::Settings{});
    engine.SetWorkspaceRoot(previousRoot);

    ASSERT_FALSE(config.empty());
    EXPECT_EQ(LoadGameConfig(config).renderPipeline, relative);
}

// A scene that was never saved has no path. The recording then refuses, and does not record the scene that the
// project starts on.
TEST_F(MovieGameConfigTest, ARecordingWithNoSavedSceneRefusesAlsoInAProjectWithAStartupScene)
{
    using namespace GameEngine;
    const ScopedTempDir project{MakeUniqueTempDirectory("ge_movie_game_config")};
    Editor::SettingsStore store = Editor::OpenProjectSettings(project.Path());
    (void)store.Load();
    store.SetString(kProjectStartupSceneKey, "Scenes/Main.scene");
    std::string error;
    ASSERT_TRUE(store.Save(&error)) << error;

    EngineCore& engine = EngineCore::GetInstance();
    const std::filesystem::path previousRoot = engine.GetWorkspaceRoot();
    engine.SetWorkspaceRoot(project.Path());
    MovieRecorderController controller;
    controller.SetGetCurrentScenePath([]() { return std::optional<std::filesystem::path>(); });
    const std::filesystem::path config =
        MovieRecorderControllerTestAccess::WriteMovieGameConfig(controller, MovieRecorderController::Settings{});
    engine.SetWorkspaceRoot(previousRoot);

    EXPECT_TRUE(config.empty());
}
} // namespace
