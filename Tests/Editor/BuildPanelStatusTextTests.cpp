// The Build panel's status texts: the line a failed or a completed build shows, the refusal of a build
// with no scene, and the refusal of a build while the project's startup asset scan runs.

#include "Panels/BuildPanel/StatusText.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Engine/Build/BuildPipeline.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <future>
#include <string>

namespace
{

// The refusal of a build with no scene names the scene list to fill, and a startup scene setting to correct.
TEST(BuildPanelStatusText, ABuildWithNoSceneNamesTheSceneListAndTheStartupSceneToCorrect)
{
    EXPECT_EQ(GameEngine::Editor::DescribeMissingBuildScene("the Global scene list", "", ""),
              "No scene to build. In Settings > Build, drop a scene on the Global scene list.");
    EXPECT_EQ(GameEngine::Editor::DescribeMissingBuildScene("the Global scene list", "", "Scenes/Gone.scene"),
              "No scene to build. In Settings > Build, drop a scene on the Global scene list. The project's startup "
              "scene 'Scenes/Gone.scene' is not a scene file in the Assets folder: correct project.startupScene in "
              ".Editor/ProjectSettings.json.");
}

// The Build panel's status line after a failure names the error; the log keeps the other lines.
TEST(BuildPanelStatusText, AFailedBuildShowsTheFirstLineOfItsFirstError)
{
    GameEngine::BuildProgress progress;
    progress.statusMessage = "Nothing to export. The build's scene list is empty.\nThe scan line.";
    progress.errors = {"Nothing to export. The build's scene list is empty.", "The scan line."};
    EXPECT_EQ(GameEngine::Editor::DescribeFailedBuild(progress),
              "Build failed: Nothing to export. The build's scene list is empty.");

    progress.errors = {"Could not copy runtime template: no space\nsecond line"};
    EXPECT_EQ(GameEngine::Editor::DescribeFailedBuild(progress),
              "Build failed: Could not copy runtime template: no space");
}

// Some failed steps push no error line: the status message names the step.
TEST(BuildPanelStatusText, AFailedBuildWithNoErrorLineShowsItsStatusMessage)
{
    GameEngine::BuildProgress progress;
    progress.statusMessage = "Failed to compile player";
    EXPECT_EQ(GameEngine::Editor::DescribeFailedBuild(progress), "Build failed: Failed to compile player");

    progress.statusMessage.clear();
    EXPECT_EQ(GameEngine::Editor::DescribeFailedBuild(progress), "Build failed. Check log for details.");
}

// A build that did not fail tells its warning count with the noun that agrees with it.
TEST(BuildPanelStatusText, ACompletedBuildCountsItsWarnings)
{
    EXPECT_EQ(GameEngine::Editor::DescribeCompletedBuild(0), "Build complete!");
    EXPECT_EQ(GameEngine::Editor::DescribeCompletedBuild(1), "Build complete with 1 warning. The log lists them.");
    EXPECT_EQ(GameEngine::Editor::DescribeCompletedBuild(2), "Build complete with 2 warnings. The log lists them.");
}

// The panel refuses a build while the project's startup scan runs. The scan runs on a pool whose one worker
// is held, so the scan cannot end before the worker is released.
TEST(BuildPanelStatusText, TheProjectScanRefusesABuildUntilTheScanEnds)
{
    const GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_build_scan_refusal"));
    std::filesystem::create_directories(root.Path() / "Assets");
    std::ofstream(root.Path() / "Assets" / "Notes.txt") << "notes";

    JobSystem::WorkStealingThreadPool pool(1);
    GameEngine::FileSystem::FileReadQueue readQueue{pool};
    std::promise<void> held;
    std::promise<void> release;
    const JobSystem::TaskHandle holder = pool.Submit([&held, released = release.get_future().share()] {
        held.set_value();
        released.wait();
    });
    held.get_future().wait();

    GameEngine::AssetManager assets;
    std::string refusalDuringScan;
    if (assets.Initialize(root.Path() / "Assets", &readQueue, root.Path() / "AssetDatabase.assetdb", root.Path() / ".Cache"))
        refusalDuringScan = GameEngine::Editor::DescribeStartupScanRefusal(assets.GetRegistry());
    release.set_value();
    assets.WaitForStartupScan();
    const std::string refusalAfterScan = GameEngine::Editor::DescribeStartupScanRefusal(assets.GetRegistry());
    assets.Shutdown();

    ASSERT_TRUE(holder.IsValid());
    EXPECT_EQ(refusalDuringScan, "The project's asset scan is still running, so the build may miss assets. Wait "
                                 "for the scan to end, then build again.");
    EXPECT_EQ(refusalAfterScan, "");
}

} // namespace
