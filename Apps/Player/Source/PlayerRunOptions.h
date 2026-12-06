#pragma once

#include "Audio/AudioTypes.h"

#include <cstdint>
#include <filesystem>
#include <optional>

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
    /// --start-unfocused: the window shows without activation, so the program in use keeps the
    /// keyboard focus.
    bool StartUnfocused = false;
};

/// Parses the run flags. Nullopt, with the reason and its fix logged, for a --quit-after that is not a frame count,
/// an output flag with no path, --unpaced without --headless, or under --headless a --fixed-fps that is not a
/// positive rate or a flag that needs a render device. HDR that game.config or the environment enables is not refused under --headless.
///
/// --silent-audio sets AudioOutput to Silent; otherwise AudioOutput is Device.
/// AudioSystem::Initialize applies GE_AUDIO_OUTPUT when the audio system starts.
///
/// A relative --screenshot, --texture-list or --file-open-list path is taken from `launchFolder`, the folder
/// the command ran in, as --config is. An empty `launchFolder` (not known) leaves the path as given.
std::optional<PlayerRunOptions> ParsePlayerRunOptions(int argc, const char* const* argv,
                                                      const std::filesystem::path& launchFolder);

/// The whole of `text` as a number; false for empty, partial or trailing text.
bool TryParsePlayerDouble(const char* text, double& out);
/// The whole of `text` as a non-negative integer; false for a sign, partial or trailing text.
bool TryParsePlayerUint64(const char* text, uint64_t& out);

} // namespace GameEngine
