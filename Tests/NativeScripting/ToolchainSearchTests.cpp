// The search for the build toolchain (Ninja and the MSVC environment) and the builds that start while it runs. The
// search takes seconds on an idle PC and more than a minute on a busy one, so a stand-in ends it when the test says so.

#include "FakeCMakeBuilds.h"
#include "FakeToolchainSearch.h"

#include "EngineLogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/MsvcToolchain.h"
#include "NativeScripting/NativeScriptManager.h"
#include "NativeSourceTree.h" // private: HasIncludedFileList, kIncludedFilesFileName
#include "Types/PathUtils.h"

#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace ns = GameEngine::NativeScripting;
namespace nst = GameEngine::NativeScripting::Testing;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;

namespace
{
// Stops a wait whose condition never comes. No test waits for it to pass.
constexpr std::chrono::seconds kGiveUp{60};

bool TickUntil(ns::NativeScriptManager& manager, const std::function<bool()>& condition)
{
    const auto deadline = std::chrono::steady_clock::now() + kGiveUp;
    while (!condition())
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        manager.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// The project's own module.
ns::NativeBuildConfig MakeProjectModule(const fs::path& root)
{
    ns::NativeBuildConfig project = nst::MakeFakeBuildModule(root, "UserScripts");
    project.PackageRootDir.clear();
    return project;
}

std::vector<std::string> NinjaTreeOf(const ns::NativeBuildConfig& config)
{
    return {GameEngine::PathToUtf8(config.BuildDir / "ninja")};
}
} // namespace

// The default generator names no file that a build read, so a build that starts during the search waits for Ninja.
TEST(ToolchainSearch, ABuildThatStartsDuringTheSearchWaitsForNinja)
{
    const ScopedTempDir scratch(MakeUniqueTempDirectory("ge_ts_wait"));
    const ns::NativeBuildConfig project = MakeProjectModule(scratch.Path());
    const nst::FakeCMakeBuilds cmake({project}, "NoModuleFails", "");
    nst::FakeToolchainSearch search(nst::FakeToolchainSearch::Found(), nst::FakeToolchainSearch::Start::Held);
    JobSystem::WorkStealingThreadPool pool(1);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    int completions = 0;
    manager.SetBuildCompletedCallback([&completions](const ns::NativeBuildResult&) { ++completions; });
    manager.SetBuildConfig(project);
    manager.RequestRebuild();

    // Each Tick returns while the search runs, so the main thread does not wait for it.
    EXPECT_TRUE(TickUntil(manager, [&manager] { return !manager.CurrentBuildProgress().Stage.empty(); }));
    EXPECT_EQ(manager.CurrentBuildProgress().Stage, "looking for the compiler");
    EXPECT_EQ(manager.CurrentBuildProgress().Module, "UserScripts");
    EXPECT_TRUE(manager.AreShippedModuleBuildsPending()) << "play mode does not wait for the build";
    JobSystem::TaskHandle computeJob = pool.Submit([] {});
    EXPECT_TRUE(TickUntil(manager, [&computeJob] { return computeJob.IsDone(); }))
        << "the build that waits holds the only compute worker";
    EXPECT_EQ(cmake.BuildCalls(), 0) << "the build did not wait for the search";

    search.Finish();
    ASSERT_TRUE(TickUntil(manager, [&completions] { return completions == 1; })) << "the build did not complete";
    EXPECT_EQ(cmake.BuildTrees(), NinjaTreeOf(project)) << "the build did not use Ninja";
    EXPECT_TRUE(ns::HasIncludedFileList(project.BuildDir)) << "the build did not list the files that it read";
    // The module had no list when the pass started, but the build of that pass writes it: no second build follows.
    manager.Tick(); // the first Tick after the search requests the pass, or none
    EXPECT_TRUE(TickUntil(manager, [&manager] { return !manager.AreShippedModuleBuildsPending(); }));
    EXPECT_EQ(cmake.BuildCalls(), 1) << "the end of the search built the module again";
    manager.Shutdown();
}

TEST(ToolchainSearch, AQuitEndsABuildThatWaitsForTheSearch)
{
    const ScopedTempDir scratch(MakeUniqueTempDirectory("ge_ts_quit"));
    const ns::NativeBuildConfig project = MakeProjectModule(scratch.Path());
    const nst::FakeCMakeBuilds cmake({project}, "NoModuleFails", "");
    nst::FakeToolchainSearch search(nst::FakeToolchainSearch::Found(), nst::FakeToolchainSearch::Start::Held);
    JobSystem::WorkStealingThreadPool pool(1);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    manager.SetBuildConfig(project);
    manager.RequestRebuild();
    ASSERT_TRUE(TickUntil(manager, [&manager] { return !manager.CurrentBuildProgress().Stage.empty(); }));

    manager.Shutdown(); // hangs when the quit does not end the search

    EXPECT_EQ(cmake.BuildCalls(), 0) << "a canceled build went on without the result of the search";
}

namespace
{
// A module that is up to date but has no list of its included files, opened while the search runs. `found` is what the
// search finds. Ends the process: a mapped module image must not stay in the test process.
void OpenAModuleWithoutAList(const fs::path& root, const ns::ToolchainSearchResult& found, int expectedBuilds)
{
    const ns::NativeBuildConfig project = MakeProjectModule(root);
    const nst::FakeCMakeBuilds cmake({project}, "NoModuleFails", "", GameEngine::PathFromUtf8(GE_NATIVE_VALID_ABI_PROBE));
    JobSystem::WorkStealingThreadPool pool(2);
    {
        // The first session builds without Ninja, over the list of an earlier build.
        ASSERT_TRUE(ns::WriteIncludedFileList(project.BuildDir, {root / "Shared" / "Old.h"}));
        const nst::FakeToolchainSearch noNinja{ns::ToolchainSearchResult{}};
        ns::NativeScriptManager manager;
        ASSERT_TRUE(manager.Initialize(&pool));
        std::vector<ns::NativeBuildResult> results;
        manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
        manager.SetBuildConfig(project);
        nst::RebuildUntilResults(manager, results, 1);
        ASSERT_EQ(results.size(), 1u);
        ASSERT_TRUE(results[0].Registered) << results[0].Error;
        manager.Shutdown();
    }
    ASSERT_EQ(cmake.BuildCalls(), 1);
    EXPECT_FALSE(ns::HasIncludedFileList(project.BuildDir)) << "a build without Ninja kept the list of an older build";

    nst::FakeToolchainSearch search(found, nst::FakeToolchainSearch::Start::Held);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    int completions = 0;
    manager.SetBuildCompletedCallback([&completions](const ns::NativeBuildResult&) { ++completions; });
    manager.SetBuildConfig(project);
    manager.RequestRebuild();
    manager.Tick();
    EXPECT_EQ(completions, 1) << "the module that is up to date did not load at once";
    EXPECT_EQ(cmake.BuildCalls(), 1) << "the pass built the module before the search ended";

    search.Finish();
    EXPECT_TRUE(TickUntil(manager, [&manager] { return manager.Toolchain().DetectionFinished(); }));
    manager.Tick(); // the first Tick after the search requests the pass, or none
    EXPECT_TRUE(TickUntil(manager, [&manager] { return !manager.AreShippedModuleBuildsPending(); }));
    EXPECT_EQ(cmake.BuildCalls(), 1 + expectedBuilds);
    EXPECT_EQ(ns::HasIncludedFileList(project.BuildDir), expectedBuilds == 1);
    manager.Shutdown();
}

void OpenAModuleWithoutAListAndExit(const fs::path& root, const ns::ToolchainSearchResult& found, int expectedBuilds)
{
    OpenAModuleWithoutAList(root, found, expectedBuilds);
    std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
}
} // namespace

TEST(ToolchainSearchDeathTest, AModuleWithoutAListOfIncludedFilesBuildsAsSoonAsNinjaIsThere)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const fs::path root = fs::temp_directory_path() / "ge_ts_no_list";
    std::error_code ec;
    fs::remove_all(root, ec);
    EXPECT_EXIT(OpenAModuleWithoutAListAndExit(root, nst::FakeToolchainSearch::Found(), 1), ::testing::ExitedWithCode(0), "");
    fs::remove_all(root, ec);
}

// Without Ninja no build can write the list, so the module does not build again in each session.
TEST(ToolchainSearchDeathTest, AModuleWithoutAListOfIncludedFilesStaysUpToDateWithoutNinja)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const fs::path root = fs::temp_directory_path() / "ge_ts_no_list_no_ninja";
    std::error_code ec;
    fs::remove_all(root, ec);
    EXPECT_EXIT(OpenAModuleWithoutAListAndExit(root, ns::ToolchainSearchResult{}, 0), ::testing::ExitedWithCode(0), "");
    fs::remove_all(root, ec);
}

namespace
{
// The warnings of a build of the module at `root` without Ninja, after a search that ended with `found`.
std::vector<std::string> WarningsOfABuildWithoutNinja(const fs::path& root, const ns::ToolchainSearchResult& found)
{
    const ns::NativeBuildConfig project = MakeProjectModule(root);
    const nst::FakeCMakeBuilds cmake({project}, "NoModuleFails", "");
    const nst::FakeToolchainSearch search(found);
    std::vector<std::string> warnings;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    EXPECT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetBuildConfig(project);
    nst::RebuildUntilResults(manager, results, 1);
    manager.Shutdown();
    Logger::Log::Flush();
    return warnings;
}

std::string NoNinjaWarning(const ns::ToolchainSearchResult& found)
{
    const ScopedTempDir scratch(MakeUniqueTempDirectory("ge_ts_warning"));
    return GameEngine::TestLog::FirstLineContaining(WarningsOfABuildWithoutNinja(scratch.Path(), found),
                                                    "builds without Ninja");
}
} // namespace

// The fix that the warning names is the one for what the search missed.
TEST(ToolchainSearch, AsksForNinjaOnlyWhenTheSearchEndedWithoutIt)
{
    EXPECT_NE(NoNinjaWarning({}).find("Ninja is missing. Install"), std::string::npos);

    const std::string failed = NoNinjaWarning({.Failure = "the reason of the stand-in"});
    EXPECT_NE(failed.find("the reason of the stand-in. Restart the editor to search again"), std::string::npos) << failed;
    EXPECT_EQ(failed.find("Install"), std::string::npos) << failed;
#if defined(_WIN32)
    const std::string noCompiler = NoNinjaWarning({.NinjaExe = "fake/ninja"});
    EXPECT_NE(noCompiler.find("Visual Studio gave no compiler environment"), std::string::npos) << noCompiler;
#endif
}

// The list of an older build that stays makes the module count as listed, so the Log names the file.
TEST(ToolchainSearch, AListOfIncludedFilesThatCannotBeDeletedIsNamedInTheLog)
{
    const ScopedTempDir scratch(MakeUniqueTempDirectory("ge_ts_stuck_list"));
    // A folder with a file in it, at the path of the list: its delete fails on each platform.
    const fs::path list = MakeProjectModule(scratch.Path()).BuildDir / ns::kIncludedFilesFileName;
    nst::WriteFileInTree(list / "file.txt", "");

    const std::vector<std::string> warnings = WarningsOfABuildWithoutNinja(scratch.Path(), {});

    EXPECT_NE(GameEngine::TestLog::FirstLineContaining(warnings, "cannot delete " + GameEngine::PathToUtf8(list)), "");
}

// A wait for the search has no limit, so a search that throws ends the wait too.
TEST(ToolchainSearch, ASearchThatThrowsEndsWithItsReasonInTheLog)
{
    const nst::FakeToolchainSearch search({.Failure = "the reason of the stand-in"}, nst::FakeToolchainSearch::Start::Throws);
    std::vector<std::string> warnings;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    JobSystem::WorkStealingThreadPool pool(1);
    ns::MsvcToolchain toolchain;
    toolchain.WarmAsync(&pool);

    const auto deadline = std::chrono::steady_clock::now() + kGiveUp;
    toolchain.WaitForDetection([deadline] { return std::chrono::steady_clock::now() >= deadline; });

    EXPECT_TRUE(toolchain.DetectionFinished()) << "each build waits for a search that is over";
    EXPECT_TRUE(toolchain.DetectionFailed());
    toolchain.JoinWarm();
    Logger::Log::Flush();
    EXPECT_NE(GameEngine::TestLog::FirstLineContaining(warnings, "the reason of the stand-in"), "");
}

#if defined(_WIN32)
// Real probes: the shell of one that does not end in its limit is ended, and the search says so.
TEST(ToolchainSearch, AProbeThatReachesItsLimitEndsTheSearch)
{
    if (!fs::exists("C:/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"))
        GTEST_SKIP() << "no vswhere: the search starts no probe";
    const ScopedTempDir cache(MakeUniqueTempDirectory("ge_ts_limit"));
    JobSystem::WorkStealingThreadPool pool(1);
    ns::MsvcToolchain toolchain;
    toolchain.WarmAsync(&pool, cache.Path(), std::chrono::milliseconds(0));

    EXPECT_FALSE(toolchain.WaitForDetection([] { return false; }));

    EXPECT_TRUE(toolchain.DetectionFailed());
    EXPECT_NE(toolchain.DescribeWhatIsMissing().find("did not end in 5 minutes"), std::string::npos);
    toolchain.JoinWarm();
}

// The real search turns the telemetry of Visual Studio off for vcvars alone.
TEST(ToolchainSearch, TheCapturedEnvironmentDoesNotHoldTheTelemetrySwitch)
{
    const ScopedTempDir cache(MakeUniqueTempDirectory("ge_ts_telemetry"));
    JobSystem::WorkStealingThreadPool pool(1);
    ns::MsvcToolchain toolchain;
    toolchain.WarmAsync(&pool, cache.Path());
    toolchain.WaitForDetection([] { return false; });
    const std::vector<GameEngine::Platform::EnvironmentEdit> environment = toolchain.CompilerEnvironment();
    toolchain.JoinWarm();
    if (environment.empty())
        GTEST_SKIP() << "this PC has no compiler environment to capture";

    EXPECT_TRUE(std::none_of(environment.begin(), environment.end(), [](const GameEngine::Platform::EnvironmentEdit& edit) {
        return edit.Name == "VSCMD_SKIP_SENDTELEMETRY";
    }));
}
#endif
