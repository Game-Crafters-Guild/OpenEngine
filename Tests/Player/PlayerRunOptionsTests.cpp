// The Player run options: --headless with its fixed step and --unpaced, --quit-after, the audio output, the output paths and
// --start-unfocused. The refusals matter most: a headless run that ignores a bad value or a flag it cannot
// honor runs forever or writes nothing, and no person watches a window.

#include "PlayerRunOptions.h"

#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using GameEngine::ParsePlayerRunOptions;
using GameEngine::PlayerRunOptions;

namespace
{
namespace Audio = GameEngine::Audio;

std::optional<PlayerRunOptions> Parse(std::vector<const char*> args,
                                      const std::filesystem::path& launchFolder = {})
{
    args.insert(args.begin(), "Player.exe");
    return ParsePlayerRunOptions(static_cast<int>(args.size()), args.data(), launchFolder);
}

Audio::AudioOutput OutputOf(std::vector<const char*> args)
{
    const std::optional<PlayerRunOptions> options = Parse(std::move(args));
    EXPECT_TRUE(options);
    return options ? options->AudioOutput : Audio::AudioOutput::Device;
}
} // namespace

TEST(PlayerRunOptions, HeadlessStepsAtSixtyAndRunsUntilAskedToQuitByDefault)
{
    const std::optional<PlayerRunOptions> options = Parse({"--headless"});
    ASSERT_TRUE(options);
    EXPECT_TRUE(options->Headless);
    EXPECT_DOUBLE_EQ(options->HeadlessFps, 60.0);
    EXPECT_EQ(options->QuitAfterFrames, 0u);
}

TEST(PlayerRunOptions, HeadlessTakesTheFixedStepAndTheFrameCount)
{
    const std::optional<PlayerRunOptions> options = Parse({"--headless", "--fixed-fps", "30", "--quit-after", "600"});
    ASSERT_TRUE(options);
    EXPECT_DOUBLE_EQ(options->HeadlessFps, 30.0);
    EXPECT_EQ(options->QuitAfterFrames, 600u);
}

TEST(PlayerRunOptions, UnpacedOnlyWithHeadless)
{
    const std::optional<PlayerRunOptions> paced = Parse({"--headless"});
    ASSERT_TRUE(paced);
    EXPECT_FALSE(paced->Unpaced) << "without the flag a headless run is paced";

    const std::optional<PlayerRunOptions> unpaced = Parse({"--headless", "--unpaced", "--fixed-fps", "30"});
    ASSERT_TRUE(unpaced);
    EXPECT_TRUE(unpaced->Unpaced);
    EXPECT_DOUBLE_EQ(unpaced->HeadlessFps, 30.0) << "--unpaced keeps the fixed step";

    std::vector<std::string> captured;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&captured);
        EXPECT_FALSE(Parse({"--unpaced"})) << "a windowed run has no headless wait to remove";
        Logger::Log::Flush();
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                  captured, "Player: --unpaced applies only to a headless run. Add --headless, or remove --unpaced."),
              1u)
        << "the refusal names its fix";
    EXPECT_FALSE(Parse({"--unpaced", "--write-movie", "out.mp4"})) << "a movie capture has no CPU frame wait";
}

TEST(PlayerRunOptions, AQuitAfterThatIsNotAFrameCountIsRefusedInEveryRun)
{
    EXPECT_FALSE(Parse({"--quit-after", "abc"}));
    EXPECT_FALSE(Parse({"--quit-after", "-5"}));
    EXPECT_FALSE(Parse({"--headless", "--quit-after"}));
}

TEST(PlayerRunOptions, AHeadlessStepThatIsNotAPositiveRateIsRefused)
{
    EXPECT_FALSE(Parse({"--headless", "--fixed-fps", "0"}));
    EXPECT_FALSE(Parse({"--headless", "--fixed-fps", "fast"}));
    EXPECT_FALSE(Parse({"--headless", "--fixed-fps"}));
}

TEST(PlayerRunOptions, EveryFlagThatNeedsARenderDeviceIsRefusedUnderHeadless)
{
    for (const char* flag : {"--write-movie", "--hdr", "--hdr-mode", "--hdr-bit-depth", "--hdr-swapchain-bit-depth",
                             "--allow-hdr-toggle"})
    {
        EXPECT_FALSE(Parse({"--headless", flag})) << flag;
        EXPECT_TRUE(Parse({flag})) << flag << " is accepted in a windowed run";
    }
    for (const char* flag : {"--screenshot", "--texture-list", "--movie-error-file"})
    {
        EXPECT_FALSE(Parse({"--headless", flag, "out.file"})) << flag;
        EXPECT_TRUE(Parse({flag, "out.file"})) << flag << " is accepted in a windowed run";
    }
    EXPECT_TRUE(Parse({"--headless", "--file-open-list", "opened.txt"})) << "the file-open list needs no render device";
}

TEST(PlayerRunOptions, AFileFlagWithNoPathAfterItIsRefused)
{
    for (const char* flag : {"--screenshot", "--texture-list", "--file-open-list", "--movie-error-file"})
    {
        EXPECT_FALSE(Parse({flag})) << flag;
        EXPECT_FALSE(Parse({flag, "--silent-audio"})) << flag << " does not take the next flag as its path";
    }
    const std::optional<PlayerRunOptions> options = Parse({"--screenshot", "frame.png", "--texture-list",
                                                           "textures.json", "--file-open-list", "opened.txt",
                                                           "--movie-error-file", "movie-error.txt"});
    ASSERT_TRUE(options);
    EXPECT_EQ(options->ScreenshotPath, "frame.png");
    EXPECT_EQ(options->TextureListPath, "textures.json");
    EXPECT_EQ(options->FileOpenListPath, "opened.txt");
    EXPECT_EQ(options->MovieErrorPath, "movie-error.txt");
}

// The Player moves its working folder to the executable's folder before it writes an output file.
TEST(PlayerRunOptions, ARelativeOutputPathIsTakenFromTheLaunchFolder)
{
    struct OutputFlag
    {
        const char* Flag;
        std::filesystem::path PlayerRunOptions::* Path;
    };
    const std::filesystem::path launch = std::filesystem::temp_directory_path() / "launch";
    // An ASCII path, so that the argument has the same bytes in every code page.
    const std::filesystem::path absolute = launch.root_path() / "elsewhere" / "out.file";
    const std::string absoluteArgument = absolute.string();
    for (const auto& [flag, path] : {OutputFlag{"--screenshot", &PlayerRunOptions::ScreenshotPath},
                                     OutputFlag{"--texture-list", &PlayerRunOptions::TextureListPath},
                                     OutputFlag{"--file-open-list", &PlayerRunOptions::FileOpenListPath},
                                     OutputFlag{"--movie-error-file", &PlayerRunOptions::MovieErrorPath}})
    {
        const std::optional<PlayerRunOptions> relative = Parse({flag, "out.file"}, launch);
        ASSERT_TRUE(relative) << flag;
        EXPECT_EQ((*relative).*path, launch / "out.file") << flag;

        const std::optional<PlayerRunOptions> given = Parse({flag, absoluteArgument.c_str()}, launch);
        ASSERT_TRUE(given) << flag;
        EXPECT_EQ((*given).*path, absolute) << flag << " keeps an absolute path as given";

        const std::optional<PlayerRunOptions> unknownLaunch = Parse({flag, "out.file"});
        ASSERT_TRUE(unknownLaunch) << flag;
        EXPECT_EQ((*unknownLaunch).*path, "out.file") << flag << " keeps the path as given without a launch folder";
    }

    const std::optional<PlayerRunOptions> off = Parse({}, launch);
    ASSERT_TRUE(off);
    EXPECT_TRUE(off->ScreenshotPath.empty() && off->TextureListPath.empty() && off->FileOpenListPath.empty() &&
                off->MovieErrorPath.empty())
        << "without a flag no output path is set";
}

// The Player's command line is UTF-8 text on every platform. An output path with letters that no single code page
// holds (Greek and Hebrew here) names the file that the text spells.
TEST(PlayerRunOptions, AnOutputPathWithLettersOutsideTheCodePageIsReadAsUtf8)
{
    struct OutputFlag
    {
        const char* Flag;
        std::filesystem::path PlayerRunOptions::* Path;
    };
    const std::filesystem::path launch = std::filesystem::temp_directory_path() / "launch";
    const std::string argument = "\xCE\xA9\xD7\x90/out.file";
    for (const auto& [flag, path] : {OutputFlag{"--screenshot", &PlayerRunOptions::ScreenshotPath},
                                     OutputFlag{"--texture-list", &PlayerRunOptions::TextureListPath},
                                     OutputFlag{"--file-open-list", &PlayerRunOptions::FileOpenListPath},
                                     OutputFlag{"--movie-error-file", &PlayerRunOptions::MovieErrorPath}})
    {
        const std::optional<PlayerRunOptions> options = Parse({flag, argument.c_str()}, launch);
        ASSERT_TRUE(options) << flag;
        EXPECT_EQ((*options).*path, launch / GameEngine::PathFromUtf8(argument)) << flag;
    }
}

TEST(PlayerRunOptions, SilentAudioFlagSelectsSilentAndDefaultSelectsDevice)
{
    EXPECT_EQ(OutputOf({}), Audio::AudioOutput::Device);
    EXPECT_EQ(OutputOf({"--silent-audio"}), Audio::AudioOutput::Silent);
    EXPECT_EQ(OutputOf({"--headless", "--silent-audio"}), Audio::AudioOutput::Silent);
}

TEST(PlayerRunOptions, StartUnfocusedOnlyWithTheFlag)
{
    const std::optional<PlayerRunOptions> focused = Parse({"--quit-after", "600"});
    ASSERT_TRUE(focused);
    EXPECT_FALSE(focused->StartUnfocused) << "without the flag the window takes the focus, as before";

    const std::optional<PlayerRunOptions> unfocused = Parse({"--start-unfocused", "--quit-after", "600"});
    ASSERT_TRUE(unfocused);
    EXPECT_TRUE(unfocused->StartUnfocused);
}

// A script places the window off the part of the desktop that a person uses, in the same form as the editor's.
TEST(PlayerRunOptions, WindowTakesTheSizeAndThePlaceAndRunsWithTheOtherRunFlags)
{
    EXPECT_FALSE(Parse({})->Window) << "without the flag the window has the game.config size at the system's place";

    const std::optional<PlayerRunOptions> placed =
        Parse({"--windowed", "--window-mode", "windowed", "--start-unfocused", "--window", "1280x720+5200+-40",
               "--quit-after", "300"});
    ASSERT_TRUE(placed);
    ASSERT_TRUE(placed->Window);
    EXPECT_EQ(placed->Window->Rect, (GameEngine::Mathematics::RectInt{5200, -40, 1280, 720}));
    EXPECT_TRUE(placed->Window->HasPosition);
    EXPECT_TRUE(placed->StartUnfocused);
    EXPECT_EQ(placed->QuitAfterFrames, 300u);

    const std::optional<PlayerRunOptions> sized =
        Parse({"--window=1280x720", "--perf-report", "frames.json", "--perf-frames", "300"});
    ASSERT_TRUE(sized);
    ASSERT_TRUE(sized->Window);
    EXPECT_EQ(sized->Window->Rect, (GameEngine::Mathematics::RectInt{0, 0, 1280, 720}));
    EXPECT_FALSE(sized->Window->HasPosition);
    EXPECT_EQ(sized->PerfFrames, 300u);
}

TEST(PlayerRunOptions, AWindowValueNotInTheFormIsRefusedWithTheForm)
{
    for (const std::vector<const char*>& args : std::vector<std::vector<const char*>>{
             {"--window", "1280x720+40"}, {"--window=0x720"}, {"--window"}, {"--window", "--silent-audio"}})
    {
        std::vector<std::string> captured;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&captured);
            EXPECT_FALSE(Parse(args)) << args.back();
            Logger::Log::Flush();
        }
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                      captured, "is not valid: use --window <width>x<height>[+<x>+<y>], for example"),
                  1u)
            << args.back();
    }
}

TEST(PlayerRunOptions, WindowIsRefusedUnderHeadless)
{
    std::vector<std::string> captured;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&captured);
        EXPECT_FALSE(Parse({"--headless", "--window", "1280x720+5200+0"}));
        Logger::Log::Flush();
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                  captured, "Player: --headless runs without a render device, so --window cannot work. Remove "
                            "--window or run without --headless."),
              1u);
}

// A borderless or exclusive window takes its monitor's size and place, so a placement that cannot apply is refused.
TEST(PlayerRunOptions, WindowIsRefusedForABorderlessOrExclusiveMode)
{
    using GameEngine::PlayerWindowFitsMode;
    using GameEngine::WindowMode;
    const std::optional<PlayerRunOptions> placed = Parse({"--window", "1280x720+5200+0"});
    ASSERT_TRUE(placed);
    EXPECT_TRUE(PlayerWindowFitsMode(*placed, WindowMode::Windowed));
    for (const WindowMode mode : {WindowMode::BorderlessFullscreen, WindowMode::ExclusiveFullscreen})
    {
        std::vector<std::string> captured;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&captured);
            EXPECT_FALSE(PlayerWindowFitsMode(*placed, mode)) << GameEngine::WindowModeToString(mode);
            Logger::Log::Flush();
        }
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                      captured, std::string("but the window mode is ") + GameEngine::WindowModeToString(mode) +
                                    ". Add --windowed to use it, for example --windowed --window 1280x720+40+40"),
                  1u)
            << GameEngine::WindowModeToString(mode);
        EXPECT_TRUE(PlayerWindowFitsMode(*Parse({}), mode)) << "without --window every mode starts";
    }
}

TEST(PlayerRunOptions, RejectsIncompleteOrConflictingMeasurements)
{
    EXPECT_FALSE(Parse({"--perf-report", "run.json"}));
    EXPECT_FALSE(Parse({"--perf-frames", "5"}));
    EXPECT_FALSE(Parse({"--perf-warmup", "15"}));
    for (const char* count : {"0", "-1", "2x", "9999999999999999999999"})
        EXPECT_FALSE(Parse({"--perf-report", "run.json", "--perf-frames", count}));
    EXPECT_FALSE(Parse({"--perf-report", "run.json", "--perf-frames", "5", "--quit-after", "3"}));
    EXPECT_FALSE(Parse({"--perf-report", "run.json", "--perf-frames", "5", "--write-movie", "out.mp4"}));
    EXPECT_FALSE(Parse({"--vsync", "maybe"}));
    EXPECT_FALSE(Parse({"--scene", "--headless"}));
}

TEST(PlayerRunOptions, PipelineStatisticsRequireAGpuPassReport)
{
    EXPECT_FALSE(Parse({"--perf-pipeline-statistics"}));
    EXPECT_FALSE(Parse({"--perf-report", "frames.json", "--perf-frames", "1", "--perf-pipeline-statistics",
                        "--perf-no-passes"}));
    EXPECT_FALSE(Parse({"--headless", "--perf-pipeline-statistics", "--perf-report", "frames.json",
                        "--perf-frames", "1"}));

    const auto normal = Parse({"--perf-report", "frames.json", "--perf-frames", "1"});
    ASSERT_TRUE(normal);
    EXPECT_FALSE(normal->PerfPipelineStatistics);
    const auto requested = Parse({"--perf-report", "frames.json", "--perf-frames", "1", "--perf-pipeline-statistics"});
    ASSERT_TRUE(requested);
    EXPECT_TRUE(requested->PerfPipelineStatistics);
    EXPECT_TRUE(requested->PerfPasses);
}

TEST(PlayerRunOptions, PerformanceRunUsesTheLaunchFolderAndSceneOverrides)
{
    const std::filesystem::path launch = std::filesystem::current_path();
    const auto options = Parse({"--perf-report", "frames.json", "--perf-frames", "23", "--perf-warmup", "5",
                                "--perf-no-passes", "--vsync", "off", "--scene", "Scenes/Example.scene"}, launch);
    ASSERT_TRUE(options);
    EXPECT_EQ(options->PerfReportPath, launch / "frames.json");
    EXPECT_EQ(options->PerfFrames, 23u);
    EXPECT_EQ(options->PerfWarmup, 5u);
    EXPECT_FALSE(options->PerfPasses);
    EXPECT_EQ(options->Scene, "Scenes/Example.scene");
    EXPECT_EQ(options->VSync, false);
}

TEST(PlayerRunOptions, WriteMovieErrorFileCreatesParentFoldersAndWritesUtf8Message)
{
    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("player-movie-error-file"));
    const std::filesystem::path errorPath = tempDir.Path() / "nested" / "movie_error.txt";

    // Empty path or empty message writes nothing.
    GameEngine::WriteMovieErrorFile({}, "ignored");
    GameEngine::WriteMovieErrorFile(errorPath, "");
    EXPECT_FALSE(std::filesystem::exists(errorPath));

    const std::string firstMessage = "This build cannot encode ProRes (\xCE\xA9).";
    GameEngine::WriteMovieErrorFile(errorPath, firstMessage);
    ASSERT_TRUE(std::filesystem::is_regular_file(errorPath));
    {
        std::ifstream file(errorPath, std::ios::binary);
        const std::string read((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        EXPECT_EQ(read, firstMessage);
    }

    // Writing again truncates stale bytes.
    const std::string secondMessage = "short";
    GameEngine::WriteMovieErrorFile(errorPath, secondMessage);
    {
        std::ifstream file(errorPath, std::ios::binary);
        const std::string read((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        EXPECT_EQ(read, secondMessage);
    }
}
