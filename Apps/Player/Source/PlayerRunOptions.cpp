#include "PlayerRunOptions.h"

#include "Logger/Logger.h"

#include <cstdlib>
#include <string_view>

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
    if (!path || std::string_view(path).starts_with("--"))
    {
        Logger::Log::Error("Player: {} requires a file path, for example {} {}", flag, flag, example);
        return false;
    }
    out = path;
    if (out.is_relative() && !launchFolder.empty())
        out = launchFolder / out;
    return true;
}

// A headless run has no render device, so these flags ask for output it cannot make.
constexpr const char* kDeviceOnlyFlags[] = {"--write-movie",       "--screenshot",    "--texture-list",
                                            "--hdr",               "--hdr-mode",      "--hdr-bit-depth",
                                            "--hdr-swapchain-bit-depth", "--allow-hdr-toggle"};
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
    // A windowed frame waits only for VSync or GE_FRAME_CAP, and a movie capture has no CPU frame wait.
    if (options.Unpaced && !options.Headless)
    {
        Logger::Log::Error("Player: --unpaced applies only to a headless run. Add --headless, or remove --unpaced.");
        return std::nullopt;
    }
    options.AudioOutput =
        HasFlag(argc, argv, "--silent-audio") ? Audio::AudioOutput::Silent : Audio::AudioOutput::Device;
    options.StartUnfocused = HasFlag(argc, argv, "--start-unfocused");

    bool present = false;
    const char* quitAfter = ValueAfter(argc, argv, "--quit-after", present);
    if (present && !TryParsePlayerUint64(quitAfter, options.QuitAfterFrames))
    {
        Logger::Log::Error("Player: --quit-after requires a non-negative frame count, for example --quit-after 600");
        return std::nullopt;
    }

    if (!ReadOutputPath(argc, argv, "--screenshot", "frame.png", launchFolder, options.ScreenshotPath) ||
        !ReadOutputPath(argc, argv, "--texture-list", "textures.json", launchFolder, options.TextureListPath) ||
        !ReadOutputPath(argc, argv, "--file-open-list", "opened-files.txt", launchFolder, options.FileOpenListPath))
        return std::nullopt;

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
        Logger::Log::Error("Player: --headless runs without a render device, so {} cannot work. Remove {} "
                           "or run without --headless.",
                           flag, flag);
        return std::nullopt;
    }
    return options;
}

} // namespace GameEngine
