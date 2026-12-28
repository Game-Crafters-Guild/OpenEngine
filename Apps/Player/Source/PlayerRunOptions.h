#pragma once

#include "Audio/AudioTypes.h"
#include "Engine/Build/GameConfig.h"
#include "Platform/WindowGeometry.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine
{

/// How long and in what mode the Player runs, from the launch command.
struct PlayerRunOptions
{
    /// --headless: no window, render device, audio device or input device.
    bool Headless = false;
    /// --fixed-fps under --headless: the fixed step, in frames per second.
    double HeadlessFps = 60.0;
    /// --unpaced under --headless: the fixed steps run as fast as the machine allows, with no wait for
    /// wall-clock time.
    bool Unpaced = false;
    /// --quit-after: the run exits after this many frames; 0 runs until asked to quit.
    uint64_t QuitAfterFrames = 0;
    /// --silent-audio selects Silent; otherwise Device. AudioSystem::Initialize applies GE_AUDIO_OUTPUT.
    Audio::AudioOutput AudioOutput = Audio::AudioOutput::Device;
    /// --screenshot: the PNG of the first ready frame; empty when not asked for.
    std::filesystem::path ScreenshotPath;
    /// --texture-list: the resident texture report; empty when not asked for.
    std::filesystem::path TextureListPath;
    /// --file-open-list: the list of the files the run opens through the engine's shared file reader; empty when
    /// not asked for.
    std::filesystem::path FileOpenListPath;
    /// --movie-error-file: plain UTF-8 cause written when --write-movie recording fails; empty when not asked for.
    std::filesystem::path MovieErrorPath;
    /// --start-unfocused: the window shows without activation, so the program in use keeps the
    /// keyboard focus.
    bool StartUnfocused = false;
    /// --window <width>x<height>[+<x>+<y>]: the window's client size, and its position when given, at
    /// creation. Nullopt: the size from game.config, at the place the system chooses.
    std::optional<Platform::WindowGeometry> Window;
    std::optional<bool> VSync;
    std::string Scene;
    /// --perf-report with --perf-frames records a bounded run after startup and warmup.
    std::filesystem::path PerfReportPath;
    uint32_t PerfFrames = 0;
    uint32_t PerfWarmup = 60;
    bool PerfPasses = true;
    bool PerfPipelineStatistics = false;
};

/// Parses the run flags. Nullopt, with the reason and its fix logged, for a --quit-after that is not a frame count,
/// a --window value that is not in the form, an output flag with no path, --unpaced without --headless, or under
/// --headless a --fixed-fps that is not a positive rate, --window or a flag that needs a render device. HDR that game.config or the environment enables is not refused under --headless.
///
/// --silent-audio sets AudioOutput to Silent; otherwise AudioOutput is Device.
/// AudioSystem::Initialize applies GE_AUDIO_OUTPUT when the audio system starts.
///
/// The arguments are UTF-8 text. A relative output path is taken from
/// `launchFolder`, the folder the command ran in, as --config is. An empty `launchFolder` (not known) leaves the
/// path as given.
std::optional<PlayerRunOptions> ParsePlayerRunOptions(int argc, const char* const* argv,
                                                      const std::filesystem::path& launchFolder);

/// False, with the fix logged, when `options` has --window and `mode` is not Windowed: a borderless or exclusive
/// window takes the size and the place of its monitor. `mode` is the window mode after the launch flags,
/// GE_WINDOW_MODE and game.config.
bool PlayerWindowFitsMode(const PlayerRunOptions& options, WindowMode mode);

/// The whole of `text` as a number; false for empty, partial or trailing text.
bool TryParsePlayerDouble(const char* text, double& out);
/// The whole of `text` as a non-negative integer; false for a sign, partial or trailing text.
bool TryParsePlayerUint64(const char* text, uint64_t& out);

/// Writes the plain UTF-8 failure cause for `--movie-error-file`, creating parent folders as needed.
/// Does nothing when `errorPath` or `message` is empty.
void WriteMovieErrorFile(const std::filesystem::path& errorPath, std::string_view message);

} // namespace GameEngine
