#include "Engine/Build/CancellableShellProcess.h"
#include "Platform/Process.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace
{

namespace fs = std::filesystem;

constexpr std::chrono::minutes kShutdownTimeout{2};
constexpr const char* kUpdateLine = "EXIT_PROBE_UPDATE ";

struct ExitScenario
{
    const char* Mode;
    int ExitCode;
};

void IsolatePlayerProfile(GameEngine::ProcessLaunch& launch)
{
    const fs::path root = launch.WorkingDirectory / "Profile";
    fs::create_directories(root);
    const std::string profile = GameEngine::PathToUtf8(root);
    launch.Environment = {{"APPDATA", profile}, {"LOCALAPPDATA", profile}, {"HOME", profile},
                          {"XDG_DATA_HOME", profile}, {"XDG_CACHE_HOME", profile},
                          {"GE_PACKAGE_CACHE_DIR", GameEngine::PathToUtf8(root / "Packages")}};
}

// Copies the exit probe game into `project` and fills `launch` to run it with the Player. `runFlags` come
// before the config and asset-root flags. The probe asks to quit on its third update.
void PrepareExitProbe(const fs::path& project, const char* mode, std::vector<std::string> runFlags,
                      GameEngine::ProcessLaunch& launch)
{
    const fs::path fixture = GameEngine::TestPaths::ExecutableDirectory() / "PlayerExitFixture";
    ASSERT_TRUE(fs::is_regular_file(fixture / "ScriptAssemblies/GameEngine.Scripts.dll"));
    fs::copy(fixture, project, fs::copy_options::recursive | fs::copy_options::overwrite_existing);

    const nlohmann::json config{
        {"gameName", "PlayerManagedExitTests"},
        {"startupScene", "Main.scene"},
        {"scriptAssemblyPath", (project / "ScriptAssemblies/GameEngine.Scripts.dll").generic_string()}};
    std::ofstream(project / "game.config") << config.dump();

    launch.Executable = GE_TEST_PLAYER_EXECUTABLE;
    launch.WorkingDirectory = project;
    launch.Arguments = std::move(runFlags);
    launch.Arguments.insert(launch.Arguments.end(), {"--config", (project / "game.config").string(),
                                                     "--asset-root", (project / "Assets").string()});
    IsolatePlayerProfile(launch);
    launch.Environment.push_back({"EXIT_PROBE_MODE", mode});
}

class PlayerManagedExit : public ::testing::TestWithParam<ExitScenario>
{
};

TEST_P(PlayerManagedExit, RequestStopsPlayerAfterTheCurrentFrame)
{
    const auto& scenario = GetParam();
    const GameEngine::TestUtils::ScopedTempDir scratch(
        GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerManagedExit"));
    const fs::path& project = scratch.Path();
    GameEngine::ProcessLaunch launch;
    // The guard ends a broken run; the assertions below require the script to end it at frame 3.
    ASSERT_NO_FATAL_FAILURE(
        PrepareExitProbe(project, scenario.Mode, {"--headless", "--fixed-fps", "60", "--quit-after", "120"}, launch));

    const auto deadline = std::chrono::steady_clock::now() + kShutdownTimeout;
    std::string output;
    int updateCalls = 0;
    GameEngine::CancellableShellProcess process;
    const auto result = process.Run(launch,
        [deadline] { return std::chrono::steady_clock::now() >= deadline; },
        [&output, &updateCalls](const std::string& line)
        {
            output += line + '\n';
            if (line.find(kUpdateLine) != std::string::npos)
                ++updateCalls;
        });

    SCOPED_TRACE(output + result.stderrTail);
    ASSERT_FALSE(result.cancelled);
    EXPECT_EQ(result.exitCode, scenario.ExitCode);
    EXPECT_EQ(updateCalls, 3);
    EXPECT_NE(output.find("EXIT_PROBE_AFTER_REQUEST"), std::string::npos);
    EXPECT_NE(output.find("EXIT_PROBE_DESTROY 3"), std::string::npos);
    EXPECT_EQ(output.find("EXIT_PROBE_UNEXPECTED_ACCEPT"), std::string::npos);
    if (std::string(scenario.Mode) == "Refused")
    {
        EXPECT_NE(output.find("EXIT_PROBE_REFUSED"), std::string::npos);
    }
}

std::string ScenarioName(const ::testing::TestParamInfo<ExitScenario>& scenario)
{
    return scenario.param.Mode;
}

INSTANTIATE_TEST_SUITE_P(CSharp, PlayerManagedExit,
    ::testing::Values(ExitScenario{"Direct", 23}, ExitScenario{"Default", 0},
                      ExitScenario{"Posted", 23}, ExitScenario{"Refused", 23}),
    ScenarioName);

// Runs the probe in `project` with a script that loads `gameScene` at `loadTime`: in its first update, before the
// startup scene is revealed ("FirstUpdate"), or in the frame of the reveal ("AfterReveal"). The report counts its frame
// when the start has ended, and then ends the run. A run whose start never ends goes on until the script asks to quit,
// and gives no report. `log` gets the log without its errors.
void ExpectReportAfterReplacedStart(const fs::path& project, const char* gameScene, const char* loadTime,
                                    std::string& log, std::string& errors)
{
    GameEngine::ProcessLaunch launch;
    ASSERT_NO_FATAL_FAILURE(PrepareExitProbe(
        project, "Default",
        {"--headless", "--perf-report", "frames.json", "--perf-warmup", "0", "--perf-frames", "1"}, launch));
    std::ofstream(project / "Assets" / "Second.scene")
        << "[scene name=\"Second\" version=1]\n\n[entity id=\"second\"]\nName.value = \"Second\"\n";
    launch.Environment.push_back({"EXIT_PROBE_SCENE", gameScene});
    launch.Environment.push_back({"EXIT_PROBE_SCENE_TIME", loadTime});

    const auto deadline = std::chrono::steady_clock::now() + kShutdownTimeout;
    GameEngine::CancellableShellProcess process;
    const auto result = process.Run(launch,
        [deadline] { return std::chrono::steady_clock::now() >= deadline; },
        [&log](const std::string& line) { log += line + '\n'; });
    errors = result.stderrTail;

    SCOPED_TRACE(log + errors);
    ASSERT_FALSE(result.cancelled);
    EXPECT_EQ(result.exitCode, 0);
    EXPECT_TRUE(fs::is_regular_file(project / "frames.json"));
}

void ExpectStartEndsAfterSecondSceneIsShown(const std::string& log)
{
    const std::size_t shown = log.find("'Second.scene' revealed");
    const std::size_t startHasEnded = log.find("Player: startup scene ready");
    ASSERT_NE(shown, std::string::npos) << log;
    ASSERT_NE(startHasEnded, std::string::npos) << log;
    EXPECT_LT(shown, startHasEnded) << log;
}

TEST(PlayerReplacedStart, TheStartEndsWhenTheSceneThatTheGameLoadedIsShown)
{
    const GameEngine::TestUtils::ScopedTempDir scratch(
        GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerReplacedStart"));
    std::string log;
    std::string errors;
    ASSERT_NO_FATAL_FAILURE(
        ExpectReportAfterReplacedStart(scratch.Path(), "Second.scene", "FirstUpdate", log, errors));

    ASSERT_NE(log.find("'Main.scene' cancelled by a newer"), std::string::npos)
        << "the script loaded too late\n" << log;
    ExpectStartEndsAfterSecondSceneIsShown(log);
}

// A script that waits for IsLoading() to become false loads its scene in the frame of the reveal.
TEST(PlayerReplacedStart, TheStartWaitsForASceneThatTheGameLoadsAtTheReveal)
{
    const GameEngine::TestUtils::ScopedTempDir scratch(
        GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerReplacedStart"));
    std::string log;
    std::string errors;
    ASSERT_NO_FATAL_FAILURE(
        ExpectReportAfterReplacedStart(scratch.Path(), "Second.scene", "AfterReveal", log, errors));

    ASSERT_NE(log.find("'Main.scene' revealed"), std::string::npos)
        << "the script loaded too early\n" << log;
    ExpectStartEndsAfterSecondSceneIsShown(log);
}

// The game started that load, so its failure ends the wait and not the Player.
TEST(PlayerReplacedStart, TheStartEndsWhenTheSceneThatTheGameLoadedIsMissing)
{
    const GameEngine::TestUtils::ScopedTempDir scratch(
        GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerReplacedStart"));
    std::string log;
    std::string errors;
    ASSERT_NO_FATAL_FAILURE(
        ExpectReportAfterReplacedStart(scratch.Path(), "Missing.scene", "FirstUpdate", log, errors));

    ASSERT_NE(log.find("'Main.scene' cancelled by a newer"), std::string::npos)
        << "the script loaded too late\n" << log;
    EXPECT_NE(errors.find("cannot load 'Missing.scene'"), std::string::npos) << errors;
}

TEST(PlayerPerfReport, EarlyGameExitDoesNotPublishAPartialReport)
{
    const GameEngine::TestUtils::ScopedTempDir scratch(
        GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerPerfReport"));
    GameEngine::ProcessLaunch launch;
    ASSERT_NO_FATAL_FAILURE(PrepareExitProbe(
        scratch.Path(), "Default",
        {"--headless", "--unpaced", "--perf-report", "frames.json", "--perf-warmup", "0", "--perf-frames", "120"},
        launch));

    const auto deadline = std::chrono::steady_clock::now() + kShutdownTimeout;
    GameEngine::CancellableShellProcess process;
    const auto result = process.Run(launch,
        [deadline] { return std::chrono::steady_clock::now() >= deadline; }, [](const std::string&) {});
    ASSERT_FALSE(result.cancelled);
    EXPECT_EQ(result.exitCode, 1);
    EXPECT_FALSE(fs::exists(scratch.Path() / "frames.json"));
}

TEST(PlayerPerfReport, MissingReportDirectoryStopsBeforeTheFirstUpdate)
{
    const GameEngine::TestUtils::ScopedTempDir scratch(
        GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerPerfReport"));
    GameEngine::ProcessLaunch launch;
    ASSERT_NO_FATAL_FAILURE(PrepareExitProbe(
        scratch.Path(), "Default",
        {"--headless", "--unpaced", "--perf-report", "missing/frames.json", "--perf-warmup", "0", "--perf-frames", "1"},
        launch));

    const auto deadline = std::chrono::steady_clock::now() + kShutdownTimeout;
    GameEngine::CancellableShellProcess process;
    std::string output;
    const auto result = process.Run(launch,
        [deadline] { return std::chrono::steady_clock::now() >= deadline; },
        [&output](const std::string& line) { output += line + '\n'; });
    ASSERT_FALSE(result.cancelled);
    EXPECT_EQ(result.exitCode, 1);
    EXPECT_EQ(output.find(kUpdateLine), std::string::npos) << output;
}

void ExpectHeadlessReport(std::size_t frameCount, std::size_t p50, std::size_t p95, std::size_t p99)
{
    const GameEngine::TestUtils::ScopedTempDir scratch(
        GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerPerfReport"));
    const fs::path fixture = GameEngine::TestPaths::ExecutableDirectory() / "PlayerExitFixture";
    fs::copy(fixture / "Assets", scratch.Path() / "Assets", fs::copy_options::recursive);
    // A reader of the old file must keep its bytes across publication.
    const fs::path oldReport = scratch.Path() / "previous.json";
    std::ofstream(oldReport) << "{}";
    fs::create_hard_link(oldReport, scratch.Path() / "frames.json");
    std::ofstream(scratch.Path() / "game.config") << R"({"gameName":"PlayerPerfTest","startupScene":"Other.scene"})";
    GameEngine::ProcessLaunch launch;
    launch.Executable = GE_TEST_PLAYER_EXECUTABLE;
    launch.WorkingDirectory = scratch.Path();
    IsolatePlayerProfile(launch);
    launch.Arguments = {"--config", "game.config", "--asset-root", "Assets", "--scene", "Main.scene",
                        "--headless", "--unpaced", "--perf-report", "frames.json", "--perf-warmup", "2",
                        "--perf-frames", std::to_string(frameCount)};

    const auto deadline = std::chrono::steady_clock::now() + kShutdownTimeout;
    GameEngine::CancellableShellProcess process;
    const auto result = process.Run(launch,
        [deadline] { return std::chrono::steady_clock::now() >= deadline; }, [](const std::string&) {});
    ASSERT_FALSE(result.cancelled);
    ASSERT_EQ(result.exitCode, 0) << result.stderrTail;
    EXPECT_EQ(fs::file_size(oldReport), 2u);
    EXPECT_FALSE(fs::is_empty(scratch.Path() / "Profile"));
    std::ifstream input(scratch.Path() / "frames.json");
    ASSERT_TRUE(input);
    const auto report = nlohmann::json::parse(input);
    EXPECT_EQ(report.at("scene"), "Main.scene");
    EXPECT_EQ(report.at("headless"), true);
    ASSERT_EQ(report.at("frames").size(), frameCount);
    EXPECT_EQ(report.at("warmupFrames"), 2);
    std::vector<double> periods;
    for (const auto& frame : report.at("frames"))
    {
        periods.push_back(frame.at("periodMs").get<double>());
        EXPECT_GE(frame.at("engineUpdateMs").get<double>(), 0.0);
        EXPECT_TRUE(frame.at("sync").is_null());
        EXPECT_TRUE(frame.at("view").is_null());
        EXPECT_FALSE(frame.contains("graph"));
        EXPECT_FALSE(frame.contains("renderStages"));
        EXPECT_FALSE(frame.contains("lastExtraction"));
    }
    EXPECT_TRUE(report.at("gpuProfiles").empty());
    std::sort(periods.begin(), periods.end());
    const auto& summary = report.at("periodMs");
    EXPECT_EQ(summary.at("p50"), periods[p50]);
    EXPECT_EQ(summary.at("p95"), periods[p95]);
    EXPECT_EQ(summary.at("p99"), periods[p99]);
    EXPECT_EQ(summary.at("max"), periods.back());
    const auto longFrames = std::count_if(periods.begin(), periods.end(),
        [median = periods[p50]](double ms) { return ms > 2.0 * median; });
    EXPECT_EQ(report.at("framesOverTwiceMedian"), longFrames);
}

TEST(PlayerPerfReport, HeadlessWritesOnlyMeasuredFramesWithoutDeviceTimings)
{
    // With 101 samples, rounding any of these ranks down would select the preceding period.
    ExpectHeadlessReport(101, 50, 95, 99);
}

TEST(PlayerPerfReport, OneMeasuredFrameSuppliesEveryPercentile)
{
    ExpectHeadlessReport(1, 0, 0, 0);
}

// A project started by its Assets folder alone: the report names the scene that the run loaded, and the log lies in
// the folder of the project's game name.
TEST(PlayerProjectRun, AnAssetRootAloneStartsTheProjectsSceneUnderTheProjectsName)
{
    const GameEngine::TestUtils::ScopedTempDir scratch(
        GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerProjectRun"));
    fs::copy(GameEngine::TestPaths::ExecutableDirectory() / "PlayerExitFixture" / "Assets", scratch.Path() / "Assets",
             fs::copy_options::recursive);
    fs::create_directories(scratch.Path() / ".Editor");
    std::ofstream(scratch.Path() / ".Editor" / "ProjectSettings.json")
        << R"({ "build.gameName": "PlayerProjectProbe", "project.startupScene": "Main.scene" })";
    GameEngine::ProcessLaunch launch;
    launch.Executable = GE_TEST_PLAYER_EXECUTABLE;
    launch.WorkingDirectory = scratch.Path();
    IsolatePlayerProfile(launch);
    launch.Arguments = {"--asset-root", "Assets", "--headless", "--unpaced", "--perf-report", "frames.json",
                        "--perf-warmup", "0", "--perf-frames", "1"};

    const auto deadline = std::chrono::steady_clock::now() + kShutdownTimeout;
    GameEngine::CancellableShellProcess process;
    const auto result = process.Run(launch,
        [deadline] { return std::chrono::steady_clock::now() >= deadline; }, [](const std::string&) {});
    ASSERT_FALSE(result.cancelled);
    ASSERT_EQ(result.exitCode, 0) << result.stderrTail;
    std::ifstream input(scratch.Path() / "frames.json");
    ASSERT_TRUE(input);
    EXPECT_EQ(nlohmann::json::parse(input).at("scene"), "Main.scene");
    const auto isGameFolder = [](const fs::directory_entry& entry) {
        return entry.is_directory() && entry.path().filename() == "PlayerProjectProbe";
    };
    const fs::recursive_directory_iterator profile(scratch.Path() / "Profile");
    EXPECT_TRUE(std::any_of(begin(profile), end(profile), isGameFolder));
}

// At a fixed 0.5 fps a paced run waits 2 s per frame, so its first and third updates are 4 s apart.
// --unpaced removes the wait, so the two updates arrive well within 1 s.
TEST(PlayerUnpaced, AnUnpacedHeadlessRunDoesNotWaitOutItsFixedStep)
{
    constexpr std::chrono::seconds kUnpacedBound{1};
    const GameEngine::TestUtils::ScopedTempDir scratch(
        GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerUnpaced"));
    GameEngine::ProcessLaunch launch;
    ASSERT_NO_FATAL_FAILURE(PrepareExitProbe(
        scratch.Path(), "Default", {"--headless", "--fixed-fps", "0.5", "--unpaced", "--quit-after", "120"}, launch));

    const auto deadline = std::chrono::steady_clock::now() + kShutdownTimeout;
    std::string output;
    std::vector<std::chrono::steady_clock::time_point> updateArrivals;
    GameEngine::CancellableShellProcess process;
    const auto result = process.Run(launch,
        [deadline] { return std::chrono::steady_clock::now() >= deadline; },
        [&output, &updateArrivals](const std::string& line)
        {
            output += line + '\n';
            if (line.find(kUpdateLine) != std::string::npos)
                updateArrivals.push_back(std::chrono::steady_clock::now());
        });

    SCOPED_TRACE(output + result.stderrTail);
    ASSERT_FALSE(result.cancelled);
    EXPECT_EQ(result.exitCode, 0);
    ASSERT_EQ(updateArrivals.size(), 3u);
    const auto firstToThird = updateArrivals[2] - updateArrivals[0];
    const auto firstToThirdMs = std::chrono::duration_cast<std::chrono::milliseconds>(firstToThird).count();
    RecordProperty("updatesOneToThreeMs", std::to_string(firstToThirdMs));
    EXPECT_LT(firstToThird, kUnpacedBound)
        << "updates 1 to 3 took " << firstToThirdMs << " ms; a paced run at 0.5 fps takes 4000 ms";
}

} // namespace
