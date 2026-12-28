#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace GameEngine
{
struct ApplicationConfig;
struct RuntimeHostDesc;
class RuntimeHost;
enum class RuntimeFrameResult : uint8_t;
} // namespace GameEngine

// The bring-up of a runtime host test, in its order: the engine and host configs before the application starts, the
// staged runtime assets after Application::Initialize, then the window and the render device. A test that reads one
// frame renders until the host renders a frame, because the device can skip a frame on a loaded machine.
namespace GameEngine::Testing
{
// The most frames in a row that a test lets the host skip before the test fails. The bound is far above the longest
// run of skips on a loaded machine (4). A skip while the swapchain is not created waits up to 1.5 s, so the bound is
// at most 45 s.
constexpr int kMostSkippedFramesInARow = 30;

// Turns the CLR off for the next engine start. Returns the config of the application `name` over the project at
// `root`, with its assets in "Assets" and a 64 x 64 window.
ApplicationConfig ConfigureRuntimeHostTestEngine(const char* name, const std::filesystem::path& root);

// The host `title` that loads `renderPipeline` in a 64 x 64 window right of every monitor (y 0) that does not take
// the focus, with VSync off. Call it before the engine starts: the monitor query starts and stops the window system.
RuntimeHostDesc MakeRuntimeHostTestDesc(const char* title, std::string renderPipeline);

// After Application::Initialize: resolves shader packages in the build folder, waits for the project's startup scan
// and mounts the staged runtime assets as 'editor', as the Player does. A fatal failure when the mount fails.
void UseTheStagedRuntimeAssets();

// Opens the host's window and render device. Skips the test when either cannot be created.
void BringUpWindowAndDevice(RuntimeHost& host);

// The name of `result`, as RuntimeFrameResult spells it.
std::string_view GetFrameResultName(RuntimeFrameResult result);

// The failure text after kMostSkippedFramesInARow skipped frames in a row: the bound and the last skip's reason.
std::string DescribeSkippedFrames(RuntimeFrameResult lastSkip);

// Writes `text` to `path` and makes the folders above it.
void WriteTextFile(const std::filesystem::path& path, std::string_view text);
} // namespace GameEngine::Testing
