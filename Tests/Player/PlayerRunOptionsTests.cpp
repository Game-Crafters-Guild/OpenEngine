// The Player run options: --headless with its fixed step and --unpaced, --quit-after, the audio output, the output paths and
// --start-unfocused. The refusals matter most: a headless run that ignores a bad value or a flag it cannot
// honor runs forever or writes nothing, and no person watches a window.

#include "PlayerRunOptions.h"

#include "EngineLogCapture.h"
#include "Logger/Logger.h"

#include <gtest/gtest.h>

#include <filesystem>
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
    for (const char* flag : {"--screenshot", "--texture-list"})
    {
        EXPECT_FALSE(Parse({"--headless", flag, "out.file"})) << flag;
        EXPECT_TRUE(Parse({flag, "out.file"})) << flag << " is accepted in a windowed run";
    }
    EXPECT_TRUE(Parse({"--headless", "--file-open-list", "opened.txt"})) << "the file-open list needs no render device";
}

TEST(PlayerRunOptions, AFileFlagWithNoPathAfterItIsRefused)
{
    for (const char* flag : {"--screenshot", "--texture-list", "--file-open-list"})
    {
        EXPECT_FALSE(Parse({flag})) << flag;
        EXPECT_FALSE(Parse({flag, "--silent-audio"})) << flag << " does not take the next flag as its path";
    }
    const std::optional<PlayerRunOptions> options =
        Parse({"--screenshot", "frame.png", "--texture-list", "textures.json", "--file-open-list", "opened.txt"});
    ASSERT_TRUE(options);
    EXPECT_EQ(options->ScreenshotPath, "frame.png");
    EXPECT_EQ(options->TextureListPath, "textures.json");
    EXPECT_EQ(options->FileOpenListPath, "opened.txt");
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
                                     OutputFlag{"--file-open-list", &PlayerRunOptions::FileOpenListPath}})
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
    EXPECT_TRUE(off->ScreenshotPath.empty() && off->TextureListPath.empty() && off->FileOpenListPath.empty())
        << "without a flag no output path is set";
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
