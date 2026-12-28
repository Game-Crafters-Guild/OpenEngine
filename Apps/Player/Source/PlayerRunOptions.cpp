#include "PlayerRunOptions.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <cstdlib>
#include <fstream>
#include <string_view>
#include <system_error>

namespace GameEngine
{

namespace
{
bool HasFlag(int argc, const char* const* argv, std::string_view flag)
{
    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] == flag)
            return true;
    }
    return false;
}

// The value after `flag`, or nullptr when the flag is absent; `present` says which.
const char* ValueAfter(int argc, const char* const* argv, std::string_view flag, bool& present)
{
    present = false;
    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] != flag)
            continue;
        present = true;
        return i + 1 < argc ? argv[i + 1] : nullptr;
    }
    return nullptr;
}

// The path after a flag that writes a file into `out`; `out` stays empty when the flag is absent. A relative path
// is taken from `launchFolder` (the Player moves its working folder); an empty `launchFolder` leaves it as given.
// False, with the fix logged, when no path follows the flag.
bool ReadOutputPath(int argc, const char* const* argv, std::string_view flag, std::string_view example,
                    const std::filesystem::path& launchFolder, std::filesystem::path& out)
{
    bool present = false;
    const char* path = ValueAfter(argc, argv, flag, present);
    if (!present)
        return true;
    if (!path || !*path || std::string_view(path).starts_with("--"))
    {
        Logger::Log::Error("Player: {} requires a file path, for example {} {}", flag, flag, example);
        return false;
    }
    out = PathFromUtf8(path);
    if (out.is_relative() && !launchFolder.empty())
        out = launchFolder / out;
    return true;
}

// --window <value> or --window=<value> into `out`; `out` stays empty when the flag is absent. False, with the form
// logged, for a value that ParseWindowGeometry refuses. A missing value does not take the next flag.
bool ReadWindowGeometry(int argc, const char* const* argv, std::optional<Platform::WindowGeometry>& out)
{
    constexpr std::string_view kFlag = "--window";
    constexpr std::string_view kEqualsForm = "--window=";
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg = argv[i] ? std::string_view(argv[i]) : std::string_view();
        std::string_view value;
        if (arg == kFlag)
        {
            if (i + 1 < argc && argv[i + 1] && argv[i + 1][0] != '-')
                value = argv[i + 1];
        }
        else if (arg.starts_with(kEqualsForm))
        {
            value = arg.substr(kEqualsForm.size());
        }
        else
        {
            continue;
        }
        out = Platform::ParseWindowGeometry(value);
        if (out)
            return true;
        Logger::Log::Error("Player: {}", Platform::WindowGeometryRefusal(value));
        return false;
    }
    return true;
}

void LogHeadlessRefusal(std::string_view flag)
{
    Logger::Log::Error("Player: --headless runs without a render device, so {} cannot work. Remove {} "
                       "or run without --headless.",
                       flag, flag);
}

// A headless run has no render device, so these flags ask for output it cannot make.
constexpr const char* kDeviceOnlyFlags[] = {"--write-movie",       "--movie-error-file", "--screenshot",
                                            "--texture-list",      "--hdr",              "--hdr-mode",
                                            "--hdr-bit-depth",     "--hdr-swapchain-bit-depth",
                                            "--allow-hdr-toggle",  "--perf-pipeline-statistics"};
} // namespace

bool TryParsePlayerDouble(const char* text, double& out)
{
    if (!text)
        return false;
    char* end = nullptr;
    const double value = std::strtod(text, &end);
    if (end == text || (end && *end != '\0'))
        return false;
    out = value;
    return true;
}

bool TryParsePlayerUint64(const char* text, uint64_t& out)
{
    if (!text || text[0] == '-')
        return false;
    char* end = nullptr;
    const auto value = std::strtoull(text, &end, 10);
    if (end == text || (end && *end != '\0'))
        return false;
    out = static_cast<uint64_t>(value);
    return true;
}

std::optional<PlayerRunOptions> ParsePlayerRunOptions(int argc, const char* const* argv,
                                                      const std::filesystem::path& launchFolder)
{
    PlayerRunOptions options;
    options.Headless = HasFlag(argc, argv, "--headless");
    options.Unpaced = HasFlag(argc, argv, "--unpaced");
    // A windowed frame waits only for VSync, GE_FRAME_CAP or the player's frame rate limit, and a movie
    // capture has no CPU frame wait.
    if (options.Unpaced && !options.Headless)
    {
        Logger::Log::Error("Player: --unpaced applies only to a headless run. Add --headless, or remove --unpaced.");
        return std::nullopt;
    }
    options.AudioOutput =
        HasFlag(argc, argv, "--silent-audio") ? Audio::AudioOutput::Silent : Audio::AudioOutput::Device;
    options.StartUnfocused = HasFlag(argc, argv, "--start-unfocused");
    if (!ReadWindowGeometry(argc, argv, options.Window))
        return std::nullopt;

    bool present = false;
    const char* quitAfter = ValueAfter(argc, argv, "--quit-after", present);
    if (present && !TryParsePlayerUint64(quitAfter, options.QuitAfterFrames))
    {
        Logger::Log::Error("Player: --quit-after requires a non-negative frame count, for example --quit-after 600");
        return std::nullopt;
    }

    if (!ReadOutputPath(argc, argv, "--screenshot", "frame.png", launchFolder, options.ScreenshotPath) ||
        !ReadOutputPath(argc, argv, "--texture-list", "textures.json", launchFolder, options.TextureListPath) ||
        !ReadOutputPath(argc, argv, "--file-open-list", "opened-files.txt", launchFolder, options.FileOpenListPath) ||
        !ReadOutputPath(argc, argv, "--movie-error-file", "movie-error.txt", launchFolder, options.MovieErrorPath))
        return std::nullopt;

    const char* scene = ValueAfter(argc, argv, "--scene", present);
    if (present)
    {
        if (!scene || !*scene || std::string_view(scene).starts_with("--"))
        {
            Logger::Log::Error("Player: --scene requires an asset path, for example --scene Scenes/Main.scene");
            return std::nullopt;
        }
        options.Scene = scene;
    }
    const char* vsync = ValueAfter(argc, argv, "--vsync", present);
    if (present)
    {
        if (!vsync || (std::string_view(vsync) != "on" && std::string_view(vsync) != "off"))
        {
            Logger::Log::Error("Player: use --vsync on or --vsync off");
            return std::nullopt;
        }
        options.VSync = std::string_view(vsync) == "on";
    }

    if (!ReadOutputPath(argc, argv, "--perf-report", "frames.json", launchFolder, options.PerfReportPath))
        return std::nullopt;
    options.PerfPasses = !HasFlag(argc, argv, "--perf-no-passes");
    options.PerfPipelineStatistics = HasFlag(argc, argv, "--perf-pipeline-statistics");
    if (options.PerfPipelineStatistics && (options.PerfReportPath.empty() || !options.PerfPasses))
    {
        Logger::Log::Error("Player: use --perf-pipeline-statistics with --perf-report frames.json --perf-frames 30 "
                           "and omit --perf-no-passes.");
        return std::nullopt;
    }
    const char* frames = ValueAfter(argc, argv, "--perf-frames", present);
    bool warmupPresent = false;
    const char* warmup = ValueAfter(argc, argv, "--perf-warmup", warmupPresent);
    if (!options.PerfReportPath.empty() || present || warmupPresent || !options.PerfPasses)
    {
        // Keep both the in-memory sample buffer and the unattended run bounded.
        constexpr uint64_t kMaxFrames = 4096;
        uint64_t count = 0;
        uint64_t skip = options.PerfWarmup;
        if (options.PerfReportPath.empty() || !TryParsePlayerUint64(frames, count) || count == 0 ||
            count > kMaxFrames || (warmupPresent && !TryParsePlayerUint64(warmup, skip)) || skip > kMaxFrames)
        {
            Logger::Log::Error("Player: use --perf-report frames.json --perf-frames 300 [--perf-warmup 60]. "
                               "Choose 1 to {} frames and 0 to {} warmup frames.", kMaxFrames, kMaxFrames);
            return std::nullopt;
        }
        if (HasFlag(argc, argv, "--quit-after") || HasFlag(argc, argv, "--write-movie") ||
            !options.ScreenshotPath.empty() || !options.TextureListPath.empty() || !options.FileOpenListPath.empty())
        {
            Logger::Log::Error("Player: run --perf-report separately from --quit-after and other captures");
            return std::nullopt;
        }
        options.PerfFrames = static_cast<uint32_t>(count);
        options.PerfWarmup = static_cast<uint32_t>(skip);
    }

    const char* fixedFps = ValueAfter(argc, argv, "--fixed-fps", present);
    if (!options.Headless)
    {
        // Movie capture reads --fixed-fps as its frame rate; anything else has no fixed step.
        if (present && !HasFlag(argc, argv, "--write-movie"))
            Logger::Log::Warning("Player: --fixed-fps applies only with --headless or --write-movie; ignoring it");
        return options;
    }

    if (present && (!TryParsePlayerDouble(fixedFps, options.HeadlessFps) || options.HeadlessFps <= 0.0))
    {
        Logger::Log::Error("Player: --fixed-fps requires a positive numeric rate, for example --fixed-fps 60");
        return std::nullopt;
    }
    for (const char* flag : kDeviceOnlyFlags)
    {
        if (!HasFlag(argc, argv, flag))
            continue;
        LogHeadlessRefusal(flag);
        return std::nullopt;
    }
    if (options.Window)
    {
        LogHeadlessRefusal("--window");
        return std::nullopt;
    }
    return options;
}

bool PlayerWindowFitsMode(const PlayerRunOptions& options, WindowMode mode)
{
    if (!options.Window || mode == WindowMode::Windowed)
        return true;
    Logger::Log::Error("Player: --window sizes and places a windowed game, but the window mode is {}. Add "
                       "--windowed to use it, for example --windowed --window 1280x720+40+40, or remove --window.",
                       WindowModeToString(mode));
    return false;
}

void WriteMovieErrorFile(const std::filesystem::path& errorPath, std::string_view message)
{
    if (errorPath.empty() || message.empty())
        return;
    if (const std::filesystem::path parent = errorPath.parent_path(); !parent.empty())
    {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }
    std::ofstream file(errorPath, std::ios::binary | std::ios::trunc);
    if (file)
        file.write(message.data(), static_cast<std::streamsize>(message.size()));
}

} // namespace GameEngine
