#include "RuntimeHostTestBringUp.h"

#include "Assets/AssetManager.h"
#include "Core/Application.h"
#include "Core/ApplicationPaths.h"
#include "Core/Engine.h"
#include "Engine/Build/PackagedGameLayout.h"
#include "Engine/Hosting/RuntimeHost.h"
#include "EngineTestShaderSetup.h"
#include "Platform/Window.h"
#include "Rendering/Common/Utils.h"
#include "Scripting/ScriptsConfig.h"
#include "WindowOutsideEveryMonitor.h"

#include <cstdint>
#include <fstream>
#include <utility>

#include <gtest/gtest.h>

namespace GameEngine::Testing
{
namespace
{
// The side of the square test window, in screen coordinates.
constexpr uint32_t kWindowSize = 64;
} // namespace

ApplicationConfig ConfigureRuntimeHostTestEngine(const char* name, const std::filesystem::path& root)
{
    ScriptsConfig scripts{};
    scripts.disableClr = true;
    scripts.enableHotReload = false;
    scripts.enableAsyncHotReload = false;
    scripts.enableAutoProjectGeneration = false;
    EngineCore::GetInstance().SetScriptsConfig(scripts);
    ApplicationConfig config{};
    config.Name = name;
    config.WindowWidth = kWindowSize;
    config.WindowHeight = kWindowSize;
    config.WorkspaceDirectory = root.string();
    config.AssetDirectory = "Assets";
    return config;
}

RuntimeHostDesc MakeRuntimeHostTestDesc(const char* title, std::string renderPipeline)
{
    RuntimeHostDesc desc;
    desc.Title = title;
    desc.WindowWidth = kWindowSize;
    desc.WindowHeight = kWindowSize;
    desc.FocusOnShow = false;
    desc.VSync = false;
    desc.AllowFaultInjectionFromEnvironment = true;
    desc.RenderPipeline = std::move(renderPipeline);
    // The window shows on no monitor: it has no title bar, so macOS does not move it onto one. The monitor
    // query can start the window system. It stops again, so the host starts it in the order of the Player.
    desc.Decorated = false;
    desc.HasWindowPosition = true;
    desc.WindowX = XRightOfEveryMonitor();
    desc.WindowY = 0;
    Platform::Window::Terminate();
    return desc;
}

void UseTheStagedRuntimeAssets()
{
    Rendering::Utils::SetShaderFileLoader(nullptr);
    Rendering::Utils::SetShaderPathResolver(&EngineTestShaderPathResolver);
    auto& assetManager = EngineCore::GetInstance().GetAssetManager();
    assetManager.WaitForStartupScan(kAssetSourceAliasProject);
    const auto editorSource = BuildPlayerEditorSourceDesc(EngineCore::GetInstance().GetResolvedAssetRoot(),
                                                          ApplicationPaths::GetInstallAssetsRoot());
    ASSERT_TRUE(editorSource.has_value());
    ASSERT_TRUE(assetManager.RegisterSource(*editorSource));
}

void BringUpWindowAndDevice(RuntimeHost& host)
{
    if (!host.InitWindow() || !host.InitRendering())
        GTEST_SKIP() << "no window or render device could be created";
}

std::string_view GetFrameResultName(RuntimeFrameResult result)
{
    switch (result)
    {
    case RuntimeFrameResult::Rendered: return "Rendered";
    case RuntimeFrameResult::NoRenderDevice: return "NoRenderDevice";
    case RuntimeFrameResult::DeviceFailed: return "DeviceFailed";
    case RuntimeFrameResult::WindowTargetFailed: return "WindowTargetFailed";
    case RuntimeFrameResult::WindowTargetNotActive: return "WindowTargetNotActive";
    case RuntimeFrameResult::DeviceSkippedFrame: return "DeviceSkippedFrame";
    }
    return "an unknown RuntimeFrameResult";
}

std::string DescribeSkippedFrames(RuntimeFrameResult lastSkip)
{
    return "the host skipped " + std::to_string(kMostSkippedFramesInARow) +
           " frames in a row; the last skip: " + std::string(GetFrameResultName(lastSkip));
}

void WriteTextFile(const std::filesystem::path& path, std::string_view text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}
} // namespace GameEngine::Testing
