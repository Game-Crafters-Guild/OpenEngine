// RuntimeHost's frame contract, on a real window and device: one rendered frame calls the
// composite hook once, and a readback the hook declares on the composited image resolves
// after the frame, at the window's framebuffer size. The host stamps the frame's readbacks
// after Execute: a stamp taken before it carries the first frame's empty token, which never
// reports completion, so the readback would not resolve. A framebuffer resize recreates the
// swapchain at the new size as the resize arrives, not at the next out-of-date acquire. A world
// with no camera gives one warning each time it loses its camera, not one each frame, and none while
// a scene loads: each scene loaded with no camera gives one warning when its load ends. A host
// that begins its device at engine start creates it on a startup job, InitRendering joins it on
// the main thread, and a shutdown before InitRendering joins the job. Render reports a frame that
// the device skips, and a test that reads one frame renders until the host renders one. A pass
// whose picture is missing gives one warning.
//
// The host opens a 64 x 64 window without a title bar (RuntimeHostDesc has no hidden mode) at a position
// right of every monitor, so the window shows on no monitor. It shows without activation, so the suite
// does not take the keyboard focus. It stays open for the fixture's whole run, a frame or two plus the engine
// bring-up and shutdown: about 2 s with warm caches, about 30 s cold.
// Skips when no window or render device can be created.
//
// A headless application brings the same host up with no window and no device: the scene
// opens, the engine's schedule and a native script run every fixed frame in real time, and the
// script's quit ends the run. It needs neither, so it never skips. A game's save of the
// headless world through a save slot keeps its AI: the load continues the simulation tick, and the
// agents then decide as the agents of the world that was not saved.

#include "AI/RecordStore.h"
#include "AIECS/AiGroupKnowledge.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiOptionSetData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCells.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiGroup.h"
#include "AIECS/Components/AiTrace.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Components/Name.h"
#include "Components/UI/UIDocument.h"
#include "Core/Application.h"
#include "Core/ApplicationPaths.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SimulationClock.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/GameUI/GameUIHost.h"
#include "Engine/GameUI/GameplayUI.h"
#include "Engine/Hosting/RuntimeFrameReadback.h"
#include "Engine/Hosting/RuntimeHost.h"
#include "Engine/Loading/SceneLoader.h"
#include "Engine/Rendering/FrameOrchestrator.h"
#include "Engine/Rendering/RenderDeviceContext.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Settings/PlayerSettings.h"
#include "Engine/Settings/PlayerSettingsHost.h"
#include "EngineLogCapture.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "Input/InputSystem.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "Platform/Display.h"
#include "Platform/Window.h"
#include "PlatformServices/PlatformServices.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Text/FontAtlas.h"
#include "RuntimeHostTestBringUp.h"
#include "Scene/SceneIO.h"
#include "DeathTestChild.h"
#include "ScopedPlatformCacheRoot.h"
#include "Scripting/ScriptsConfig.h"
#include "TestEnvVar.h"
#include "TestUserSystem.h"
#include "Types/Color.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{
// The missing-camera warnings among the captured lines, once the log dispatch has caught up.
std::ptrdiff_t MissingCameraWarnings(const std::vector<std::string>& lines)
{
    Logger::Log::Flush();
    return std::count_if(lines.begin(), lines.end(),
                         [](const std::string& line) { return line.find("no enabled Camera") != std::string::npos; });
}

class HostTestApplication final : public Application
{
public:
    using Application::Application;
};

// What the composite hook saw during the frame.
struct CompositeProbe
{
    int Calls = 0;
    std::shared_ptr<Rendering::RGReadbackTicket> Ticket;
    std::optional<UI::UITextureSpace> Space;

    void OnFrameComposited(RuntimeFrameReadback& readback)
    {
        ++Calls;
        Ticket = Rendering::RequestTextureReadbackRG(&readback.GetDevice(), readback.GetFrame(),
                                                     readback.GetComposite().PresentSrc,
                                                     "RuntimeHostTests.Composite");
        Space = readback.GetComposite().PresentSpace;
    }
};

// Brings up the engine with a project holding a pass-less pipeline and an empty scene, and a
// host over it. TearDown releases everything whether or not the test body returned early.
class RuntimeHostFrame : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_PreviousCwd = fs::current_path();
        m_Root = fs::temp_directory_path() / ("runtime-host-" + GUID::Generate().ToString());
        // The host's device persists its pipeline cache (RuntimeHost opts in for the Player), so
        // the platform cache root lives under m_Root for the test: the user's cache is neither
        // read nor written, and the test's file goes with m_Root.
        m_CacheRoot.emplace(m_Root / "cache-root");
        // A pipeline with no passes presents the host's own colour target; the empty primary
        // world gets the host's default camera, so the frame has a view.
        Testing::WriteTextFile(
            m_Root / "Assets/RenderPipelines/HostTest.rendergraph",
            R"({"schemaVersion":2,"pipelineName":"HostTest","passes":[],"outputs":{"FinalColor":"View.Color"}})");
        if (!m_RenderPipelineJson.empty())
            Testing::WriteTextFile(m_Root / "Assets" / m_RenderPipeline, m_RenderPipelineJson);

        m_Application =
            std::make_unique<HostTestApplication>(Testing::ConfigureRuntimeHostTestEngine("RuntimeHostTest", m_Root));

        RuntimeHostDesc desc = Testing::MakeRuntimeHostTestDesc("RuntimeHostTest", m_RenderPipeline);
        m_WindowX = desc.WindowX;
        desc.RenderQuality.DrawWorldAtFullDensity = m_ShipFullDensity;
        desc.AllowFaultInjectionFromEnvironment = m_AllowFaultInjectionFromEnvironment;
        RuntimeHostHooks hooks;
        hooks.OnDeviceFailed = [this] { ++m_DeviceFailures; };
        hooks.OnFrameComposited = [this](RuntimeFrameReadback& readback) { m_Probe.OnFrameComposited(readback); };
        m_Host = std::make_unique<RuntimeHost>(*m_Application, desc, std::move(hooks));
        if (m_BeginDeviceAtEngineStart)
        {
            m_Capture.emplace(&m_Records, Logger::LogLevel::Info);
            Logger::Log::Info("{}", kMainThreadMarker);
            EngineCore::GetInstance().SetStartupJobsHook([this](JobSystem::JobChannel& channel)
                                                          { m_Host->BeginDeviceCreation(channel); });
        }
        ASSERT_TRUE(m_Application->Initialize());
        ASSERT_NO_FATAL_FAILURE(Testing::UseTheStagedRuntimeAssets());

        if (!m_BringUpHost)
            return;
        Testing::BringUpWindowAndDevice(*m_Host);
    }

    // The empty primary world with the host's default camera. False when there is no world.
    bool PrepareWorld()
    {
        ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
        if (!world)
            return false;
        m_Host->EnsureCamera(*world);
        return true;
    }

    // Renders frames until the host renders one. After Testing::kMostSkippedFramesInARow skipped frames in a row,
    // a failure that names the last skip's reason.
    ::testing::AssertionResult RenderAFrame(RuntimeRenderTimestamps* timestamps = nullptr)
    {
        RuntimeFrameResult result = RuntimeFrameResult::Rendered;
        for (int frame = 0; frame < Testing::kMostSkippedFramesInARow; ++frame)
        {
            result = m_Host->Render(1.0f / 60.0f, timestamps);
            if (result == RuntimeFrameResult::Rendered)
                return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure() << Testing::DescribeSkippedFrames(result);
    }

    // Render one frame and return the face the game UI uses for an unstyled element.
    std::optional<Rendering::Text::FaceDebugInfo> RenderAndGetDefaultHudFace()
    {
        if (m_Host->LoadRenderPipeline() != Engine::Renderer::PipelineResolveFailure::None || !PrepareWorld())
            return std::nullopt;
        if (const ::testing::AssertionResult rendered = RenderAFrame(); !rendered)
        {
            ADD_FAILURE() << rendered.message();
            return std::nullopt;
        }
        m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();
        auto* gameUi = GameUI::GetHost();
        if (!gameUi)
            return std::nullopt;
        const auto* font = gameUi->GetUIManager()->ResolveFontForStyle(ResolvedStyle{});
        return font ? font->GetFaceDebugInfo() : std::nullopt;
    }

    void TearDown() override
    {
        m_Probe.Ticket.reset();
        if (m_Host)
            m_Host->Shutdown();
        m_Host.reset();
        if (m_Application)
            m_Application->Shutdown();
        m_Application.reset();
        m_CacheRoot.reset();
        m_Capture.reset();
        std::error_code ec;
        fs::current_path(m_PreviousCwd, ec);
        fs::remove_all(m_Root, ec);
    }

    // The first captured record whose text holds `text`, once the log dispatch has caught up.
    const Logger::LogMessage* FindRecord(std::string_view text)
    {
        Logger::Log::Flush();
        const auto found = std::find_if(m_Records.begin(), m_Records.end(), [text](const Logger::LogMessage& record)
                                        { return record.Message.find(text) != std::string::npos; });
        return found == m_Records.end() ? nullptr : &*found;
    }

    static constexpr std::string_view kMainThreadMarker = "RuntimeHostTests: the main thread";

    // Set by a derived fixture's constructor: the host begins its device in the engine's
    // startup jobs hook, and the engine's log is captured from before Initialize.
    bool m_BeginDeviceAtEngineStart = false;
    // False: SetUp stops after the engine and the mounts, before InitWindow and InitRendering.
    bool m_BringUpHost = true;
    // Set by a derived fixture's constructor: the game ships full-density drawing on.
    bool m_ShipFullDensity = false;
    // Cleared by a derived fixture's constructor: the host does not let its device read fault injection
    // from the environment, as in the Player.
    bool m_AllowFaultInjectionFromEnvironment = true;
    // Set by a derived fixture's constructor: the pipeline the host loads.
    std::string m_RenderPipeline = "RenderPipelines/HostTest.rendergraph";
    // Set with m_RenderPipeline: the text SetUp writes to that file in the test project.
    std::string m_RenderPipelineJson;
    std::vector<Logger::LogMessage> m_Records;
    std::optional<TestLog::ScopedEngineLogCapture> m_Capture;
    // The x that SetUp asks for the client area of the host's window, at y 0: right of every monitor.
    int32_t m_WindowX = 0;

    fs::path m_PreviousCwd;
    fs::path m_Root;
    std::optional<TestUtils::ScopedPlatformCacheRoot> m_CacheRoot;
    std::unique_ptr<HostTestApplication> m_Application;
    std::unique_ptr<RuntimeHost> m_Host;
    CompositeProbe m_Probe;
    int m_DeviceFailures = 0;
};
} // namespace

TEST_F(RuntimeHostFrame, DefaultHudFontComesFromStagedAssetsWithASeparateProject)
{
    ASSERT_FALSE(fs::exists(m_Root / "Assets/Fonts/Roboto-Regular.ttf"));
    ASSERT_TRUE(fs::exists(ApplicationPaths::GetInstallAssetsRoot() / "Fonts/Roboto-Regular.ttf"))
        << "the runtime font must be staged beside the test executable";
    const auto face = RenderAndGetDefaultHudFace();
    ASSERT_TRUE(face.has_value()) << "a project without its own font must use the runtime's bundled default";
    EXPECT_EQ(face->family, "Roboto");
    EXPECT_EQ(face->style, "Regular");
}

TEST_F(RuntimeHostFrame, DefaultHudFontComesFromTheProjectWhenTheProjectHasOne)
{
    // The project's Fonts/Roboto-Regular.ttf holds a different face, so the test can tell the copies apart.
    std::error_code ec;
    fs::create_directories(m_Root / "Assets/Fonts", ec);
    ASSERT_TRUE(fs::copy_file(ApplicationPaths::GetInstallAssetsRoot() / "Fonts/RobotoMono-Regular.ttf",
                              m_Root / "Assets/Fonts/Roboto-Regular.ttf", ec))
        << ec.message();
    const auto face = RenderAndGetDefaultHudFace();
    ASSERT_TRUE(face.has_value());
    EXPECT_EQ(face->family, "Roboto Mono");
}

// The fixture's descriptor asks for a window that shows without activation; the host's window carries it.
// GLFW returns 0 (GLFW_FALSE) for every attribute when its copy is not initialized, so the
// visible check first proves that this test reads the host's GLFW.
TEST_F(RuntimeHostFrame, FocusOnShowFalseReachesTheWindow)
{
    ASSERT_EQ(glfwGetWindowAttrib(m_Host->GetWindow()->GetGLFWHandle(), GLFW_VISIBLE), GLFW_TRUE)
        << "this test's GLFW does not see the host's window";
    EXPECT_EQ(glfwGetWindowAttrib(m_Host->GetWindow()->GetGLFWHandle(), GLFW_FOCUS_ON_SHOW), GLFW_FALSE)
        << "RuntimeHostDesc::FocusOnShow = false did not reach the window";
}

// The fixture's descriptor asks for a window without a title bar; the host's window carries it. The visible
// check proves that this test reads the host's GLFW.
TEST_F(RuntimeHostFrame, DecoratedFalseReachesTheWindow)
{
    ASSERT_EQ(glfwGetWindowAttrib(m_Host->GetWindow()->GetGLFWHandle(), GLFW_VISIBLE), GLFW_TRUE)
        << "this test's GLFW does not see the host's window";
    EXPECT_EQ(glfwGetWindowAttrib(m_Host->GetWindow()->GetGLFWHandle(), GLFW_DECORATED), GLFW_FALSE)
        << "RuntimeHostDesc::Decorated = false did not reach the window";
}

// The fixture's descriptor asks for a window position right of every monitor; the host's window is created there.
TEST_F(RuntimeHostFrame, TheAskedWindowPositionReachesTheWindow)
{
    if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND)
        GTEST_SKIP() << "a Wayland window has no position";
    int x = 0;
    int y = 0;
    m_Host->GetWindow()->GetPosition(x, y);
    EXPECT_EQ(x, m_WindowX) << "RuntimeHostDesc::WindowX did not reach the window, or the system moved it onto a monitor";
    EXPECT_EQ(y, 0) << "RuntimeHostDesc::WindowY did not reach the window, or the system moved it onto a monitor";
}

TEST_F(RuntimeHostFrame, OneFrameCallsTheCompositeHookOnceAndItsReadbackResolves)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());

    RuntimeRenderTimestamps t;
    const auto before = RuntimeRenderTimestamps::Clock::now();
    ASSERT_TRUE(RenderAFrame(&t));
    EXPECT_LE(before, t.Begin);
    EXPECT_LE(t.Begin, t.DeviceReady);
    EXPECT_LE(t.DeviceReady, t.BuildBegin);
    EXPECT_LT(t.BuildBegin, t.BuildEnd);
    EXPECT_LE(t.BuildEnd, t.ExecuteBegin);
    EXPECT_LT(t.ExecuteBegin, t.ExecuteEnd);
    EXPECT_LE(t.ExecuteEnd, t.Presented);
    EXPECT_LE(t.Presented, RuntimeRenderTimestamps::Clock::now());
    m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();

    EXPECT_EQ(m_Probe.Calls, 1) << "one rendered frame calls the composite hook once";
    EXPECT_EQ(m_DeviceFailures, 0);
    EXPECT_FALSE(m_Host->GetRenderDeviceContext()->GetDevice()->IsVsyncEnabled())
        << "the device takes the descriptor's vsync";
    ASSERT_TRUE(m_Probe.Ticket) << "the hook's readback of the composited image was not declared";
    Rendering::ViewReadbackResult result{};
    ASSERT_TRUE(m_Probe.Ticket->TryGet(result))
        << "a readback declared in the hook resolves once the frame finished: the host stamps "
           "the frame's readbacks after Execute";
    int framebufferWidth = 0;
    int framebufferHeight = 0;
    m_Host->GetWindow()->GetFramebufferSize(framebufferWidth, framebufferHeight);
    EXPECT_EQ(result.width, static_cast<uint32_t>(framebufferWidth));
    EXPECT_EQ(result.height, static_cast<uint32_t>(framebufferHeight));
}

namespace
{
// The device's first swapchain acquire times out (GE_VK_FORCE_ACQUIRE_TIMEOUT), as on a loaded machine. The
// variable is set before SetUp creates the device, which reads it once.
class RuntimeHostFirstAcquireTimesOut : public RuntimeHostFrame
{
protected:
    Testing::ScopedEnvVar m_ForcedAcquireTimeout{"GE_VK_FORCE_ACQUIRE_TIMEOUT", "1"};
};
} // namespace

TEST_F(RuntimeHostFirstAcquireTimesOut, RenderReportsTheSkippedFrameAndTheNextFrameRenders)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    Rendering::IDevice& device = *m_Host->GetRenderDeviceContext()->GetDevice();
    if (device.GetAPI() != Rendering::GraphicsAPI::Vulkan)
        GTEST_SKIP() << "the forced acquire timeout is a fault injection of the Vulkan device";
    // A start-up job creates the window's swapchain. The drain waits for it, so the first frame reaches the acquire.
    ASSERT_TRUE(device.DrainWindowTarget(m_Host->GetRenderDeviceContext()->GetWindowTarget()));

    RuntimeRenderTimestamps t;
    t.BuildEnd = t.ExecuteEnd = t.Presented = RuntimeRenderTimestamps::Clock::now();
    const RuntimeFrameResult skipped = m_Host->Render(1.0f / 60.0f, &t);
    EXPECT_EQ(t.BuildEnd, RuntimeRenderTimestamps::Clock::time_point{});
    EXPECT_EQ(t.ExecuteEnd, RuntimeRenderTimestamps::Clock::time_point{});
    EXPECT_EQ(t.Presented, RuntimeRenderTimestamps::Clock::time_point{});
    EXPECT_EQ(skipped, RuntimeFrameResult::DeviceSkippedFrame) << Testing::GetFrameResultName(skipped);
    EXPECT_EQ(m_Probe.Calls, 0) << "a skipped frame does not call the composite hook";
    ASSERT_TRUE(RenderAFrame()) << "the frame after the skip renders";
    device.WaitForIdle();
    EXPECT_EQ(m_Probe.Calls, 1);
    EXPECT_EQ(m_DeviceFailures, 0);
}

namespace
{
// The same forced timeout on a host that does not allow fault injection from the environment, as the Player's
// host: the device must not read the variable.
class RuntimeHostIgnoresTheForcedAcquireTimeout : public RuntimeHostFirstAcquireTimesOut
{
protected:
    RuntimeHostIgnoresTheForcedAcquireTimeout() { m_AllowFaultInjectionFromEnvironment = false; }
};
} // namespace

TEST_F(RuntimeHostIgnoresTheForcedAcquireTimeout, TheFirstFrameRendersWithNoSkip)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    Rendering::IDevice& device = *m_Host->GetRenderDeviceContext()->GetDevice();
    if (device.GetAPI() != Rendering::GraphicsAPI::Vulkan)
        GTEST_SKIP() << "the forced acquire timeout is a fault injection of the Vulkan device";
    ASSERT_TRUE(device.DrainWindowTarget(m_Host->GetRenderDeviceContext()->GetWindowTarget()));

    const RuntimeFrameResult first = m_Host->Render(1.0f / 60.0f);
    EXPECT_EQ(first, RuntimeFrameResult::Rendered) << Testing::GetFrameResultName(first);
    device.WaitForIdle();
    EXPECT_EQ(m_Probe.Calls, 1);
    EXPECT_EQ(m_DeviceFailures, 0);
}

// The Player builds its host description from the default and sets no opt-in, so the device of an
// exported game ignores the GE_VK_FORCE_* variables.
TEST(RuntimeHostDesc, TheDefaultAllowsNoFaultInjectionFromTheEnvironment)
{
    EXPECT_FALSE(RuntimeHostDesc{}.AllowFaultInjectionFromEnvironment);
}

// The Player builds its host description from the default, so a game's window has a title bar.
TEST(RuntimeHostDesc, TheDefaultWindowHasATitleBar)
{
    EXPECT_TRUE(RuntimeHostDesc{}.Decorated);
}

// Each frame the host gives its renderer the window's pixel density, so the world is drawn at one pixel per
// point on a high-density screen (1 on a plain screen). The settings' default leaves full density off.
TEST_F(RuntimeHostFrame, AFrameGivesTheRendererTheWindowsPixelDensity)
{
    Engine::Renderer::RenderServices* rs = m_Host->GetRenderDeviceContext()->GetRenderServices();
    ASSERT_NE(rs, nullptr);
    rs->SetPixelDensity(0.0f);
    ASSERT_TRUE(RenderAFrame());
    m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();

    float windowDensity = 0.0f;
    float windowDensityY = 0.0f;
    m_Host->GetWindow()->GetContentScale(windowDensity, windowDensityY);
    RecordProperty("windowPixelDensity", std::to_string(windowDensity));
    ASSERT_GT(windowDensity, 0.0f);
#ifdef _WIN32
    EXPECT_EQ(windowDensity, 1.0f) << "window sizes on Windows are pixels";
#endif
    ASSERT_FALSE(EngineCore::GetInstance().GetPlayerSettings().GetQuality().DrawWorldAtFullDensity);
    constexpr Rendering::ViewId kViewWithoutOverride = 1000u;
    EXPECT_FLOAT_EQ(rs->ResolveViewRenderScale(kViewWithoutOverride),
                    std::clamp(rs->GetDefaultRenderScale() / std::max(windowDensity, 1.0f),
                               Engine::Renderer::kMinRenderScale, Engine::Renderer::kMaxRenderScale))
        << "the renderer draws the world at the window's density";
}

namespace
{
class RuntimeHostShipsFullDensity : public RuntimeHostFrame
{
protected:
    RuntimeHostShipsFullDensity() { m_ShipFullDensity = true; }
};
} // namespace

// A game that ships full-density drawing on starts with it on in the renderer and in the player
// settings, so the settings show what the renderer does.
TEST_F(RuntimeHostShipsFullDensity, TheShippedValueReachesTheRendererAndThePlayerSettings)
{
    Engine::Renderer::RenderServices* rs = m_Host->GetRenderDeviceContext()->GetRenderServices();
    ASSERT_NE(rs, nullptr);
    constexpr Rendering::ViewId kViewWithoutOverride = 1000u;
    rs->SetPixelDensity(2.0f);
    EXPECT_FLOAT_EQ(rs->ResolveViewRenderScale(kViewWithoutOverride), rs->GetDefaultRenderScale())
        << "full density: a 2x screen draws the world at every pixel";
    EXPECT_TRUE(EngineCore::GetInstance().GetPlayerSettings().GetQuality().DrawWorldAtFullDensity);
}

// The host gives the player settings the values it applied and its renderer, so a game's change
// reaches the renderer at Apply.
TEST_F(RuntimeHostFrame, PlayerSettingsStartOnTheAppliedValuesAndApplyToTheHostRenderer)
{
    Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
    Engine::Renderer::RenderServices* rs = m_Host->GetRenderDeviceContext()->GetRenderServices();
    ASSERT_NE(rs, nullptr);
    EXPECT_EQ(settings.GetQuality().AntiAliasing, rs->GetDefaultAntiAliasingMode());
    EXPECT_FLOAT_EQ(settings.GetQuality().LodErrorBudgetPx, rs->GetLODErrorBudgetPx());
    int windowWidth = 0;
    int windowHeight = 0;
    m_Host->GetWindow()->GetWindowSize(windowWidth, windowHeight);
    EXPECT_EQ(settings.GetDisplay().WindowWidth, static_cast<uint32_t>(windowWidth));
    EXPECT_EQ(settings.GetDisplay().WindowHeight, static_cast<uint32_t>(windowHeight));

    Settings::PlayerQualitySettings quality = settings.GetQuality();
    quality.RenderScaleMode = Engine::Renderer::DynamicResolutionMode::Fixed;
    quality.RenderScale = 0.5f;
    settings.SetQuality(quality);
    settings.Apply();
    EXPECT_EQ(rs->GetDynamicResolutionMode(), Engine::Renderer::DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(rs->GetDefaultRenderScale(), 0.5f);
}

namespace {
// The host over the engine's shipped pipeline with a render-scale crossing that declines: its output is
// declared at the render extent, so the pipeline's final color stays at the internal extent.
class RuntimeHostDeclinedCrossingFrame : public RuntimeHostFrame
{
protected:
    RuntimeHostDeclinedCrossingFrame()
    {
        std::ifstream file(fs::path(GE_RENDERER_REPO_ROOT) / "Engine/Assets/RenderPipelines/ForwardPlus.rendergraph");
        nlohmann::json pipeline = nlohmann::json::parse(file);
        pipeline["resources"]["HDRUpscaled"]["extent"]["basis"] = "render";
        m_RenderPipeline = "RenderPipelines/ForwardPlusDeclinedCrossing.rendergraph";
        m_RenderPipelineJson = pipeline.dump();
    }

    using QuadrantColors = std::array<ColorSRGB, 4>;

    // Full density is on, so on a high-density screen the scale alone sets the world's extent.
    static void SetRenderScale(float scale)
    {
        Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
        Settings::PlayerQualitySettings quality = settings.GetQuality();
        quality.RenderScaleMode = Engine::Renderer::DynamicResolutionMode::Fixed;
        quality.RenderScale = scale;
        quality.DrawWorldAtFullDensity = true;
        settings.SetQuality(quality);
        settings.Apply();
    }

    // Captures the engine's warnings, sets render scale 0.5, loads the pipeline and prepares the world.
    void StartAtHalfRenderScale()
    {
        m_Capture.emplace(&m_Records, Logger::LogLevel::Warning);
        SetRenderScale(0.5f);
        ASSERT_NO_FATAL_FAILURE(LoadPipelineAndPrepareWorld());
    }

    // Captures the engine's warnings, loads the pipeline and prepares the world at the settings in force.
    void StartAtTheAppliedSettings()
    {
        m_Capture.emplace(&m_Records, Logger::LogLevel::Warning);
        ASSERT_NO_FATAL_FAILURE(LoadPipelineAndPrepareWorld());
    }

    // Loads the pipeline, prepares the world and reads the framebuffer's extent.
    void LoadPipelineAndPrepareWorld()
    {
        ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
        ASSERT_TRUE(PrepareWorld());
        m_Host->GetWindow()->GetFramebufferSize(m_FramebufferWidth, m_FramebufferHeight);
    }

    // True when the render-scale crossing logged that it declined: its output stayed at half the framebuffer.
    bool CrossingDeclined()
    {
        const std::string text = "materialized " + std::to_string(m_FramebufferWidth / 2) + "x" +
                                 std::to_string(m_FramebufferHeight / 2) + " but the view's display extent is " +
                                 std::to_string(m_FramebufferWidth) + "x" + std::to_string(m_FramebufferHeight);
        return FindRecord(text) != nullptr && FindRecord("crossing skipped") != nullptr;
    }

    // Renders one frame and reads the composited image, which must be at the framebuffer's extent.
    // Writes the color at the center of each quadrant (top-left, top-right, bottom-left, bottom-right).
    void RenderAndReadQuadrants(const std::string& label, QuadrantColors& colors)
    {
        m_Probe.Ticket.reset();
        ASSERT_TRUE(RenderAFrame()) << label;
        m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();
        ASSERT_TRUE(m_Probe.Ticket && m_Probe.Space) << label;
        Rendering::ViewReadbackResult result{};
        ASSERT_TRUE(m_Probe.Ticket->TryGet(result)) << label;
        RecordProperty(label + "Extent", std::to_string(result.width) + "x" + std::to_string(result.height));
        ASSERT_EQ(result.width, static_cast<uint32_t>(m_FramebufferWidth)) << label;
        ASSERT_EQ(result.height, static_cast<uint32_t>(m_FramebufferHeight)) << label;
        const std::vector<uint8_t> rgba = Rendering::ReadbackToRgba8Srgb(result, *m_Probe.Space);
        ASSERT_EQ(rgba.size(), size_t{result.width} * result.height * 4u) << label;
        std::string recorded;
        for (size_t quadrant = 0; quadrant < colors.size(); ++quadrant)
        {
            const size_t x = size_t{result.width} * (1u + 2u * (quadrant % 2u)) / 4u;
            const size_t y = size_t{result.height} * (1u + 2u * (quadrant / 2u)) / 4u;
            const size_t texel = (y * result.width + x) * 4u;
            colors[quadrant] = ColorSRGB::FromSRGB255(rgba[texel], rgba[texel + 1], rgba[texel + 2]);
            for (size_t channel = 0; channel < 3; ++channel)
                recorded += std::to_string(rgba[texel + channel]) + (channel < 2 ? "," : " ");
        }
        RecordProperty(label + "Quadrants", recorded);
    }

    int m_FramebufferWidth = 0;
    int m_FramebufferHeight = 0;
};

// The most that a quadrant center of a declined frame can differ from the same view at render scale 1, per 8-bit channel.
// The unit is 1/255: two steps, plus half a step so that float rounding cannot fail a difference of exactly two.
constexpr float kQuadrantTolerance = 2.5f / 255.0f;
} // namespace

// What the recorder and the screenshot read back is the picture the window shows: at the window's extent on
// every frame where the pipeline's output stays at the internal extent, and the same view as at render scale 1.
TEST_F(RuntimeHostDeclinedCrossingFrame, AtHalfRenderScaleEveryCompositedFrameIsAtTheWindowExtent)
{
    ASSERT_NO_FATAL_FAILURE(StartAtHalfRenderScale());
    constexpr int kFrames = 2;
    std::array<QuadrantColors, kFrames> declined{};
    for (int frameIndex = 0; frameIndex < kFrames; ++frameIndex)
        ASSERT_NO_FATAL_FAILURE(RenderAndReadQuadrants("frame" + std::to_string(frameIndex), declined[frameIndex]));
    ASSERT_TRUE(CrossingDeclined()) << "the crossing did not decline, so the frames do not test the finalize";

    // The reference renders after the declined frames, so no pooled image can hold it before they read back.
    SetRenderScale(1.0f);
    // The reference is the last of these frames, so it is not the frame that renders right after the scale changes.
    constexpr int kReferenceFrames = 2;
    QuadrantColors reference{};
    for (int frameIndex = 0; frameIndex < kReferenceFrames; ++frameIndex)
        ASSERT_NO_FATAL_FAILURE(RenderAndReadQuadrants("reference" + std::to_string(frameIndex), reference));

    for (int frameIndex = 0; frameIndex < kFrames; ++frameIndex)
        for (size_t quadrant = 0; quadrant < reference.size(); ++quadrant)
        {
            const ColorSRGB& declinedColor = declined[frameIndex][quadrant];
            const ColorSRGB& referenceColor = reference[quadrant];
            EXPECT_NEAR(declinedColor.r, referenceColor.r, kQuadrantTolerance) << "frame " << frameIndex << " quadrant " << quadrant;
            EXPECT_NEAR(declinedColor.g, referenceColor.g, kQuadrantTolerance) << "frame " << frameIndex << " quadrant " << quadrant;
            EXPECT_NEAR(declinedColor.b, referenceColor.b, kQuadrantTolerance) << "frame " << frameIndex << " quadrant " << quadrant;
        }
}

// The HUD lays out at the window's extent also on a frame whose crossing declined.
TEST_F(RuntimeHostDeclinedCrossingFrame, AtHalfRenderScaleTheHudLaysOutAtTheWindowExtent)
{
    ASSERT_NO_FATAL_FAILURE(StartAtHalfRenderScale());
    EngineCore::GetInstance().GetPrimaryWorld()->Create(Components::UIDocument{});
    QuadrantColors colors{};
    ASSERT_NO_FATAL_FAILURE(RenderAndReadQuadrants("frame0", colors));
    ASSERT_TRUE(CrossingDeclined()) << "the crossing did not decline, so the frame does not test the HUD's extent";

    ASSERT_NE(GameUI::GetHost(), nullptr);
    const UIManager* ui = GameUI::GetHost()->GetUIManager();
    ASSERT_NE(ui, nullptr);
    const UIElement* root = ui->GetRootElement();
    ASSERT_NE(root, nullptr);
    const float scale = ui->GetContentScale();
    RecordProperty("hudLayout", std::to_string(root->GetLayoutWidth()) + "x" + std::to_string(root->GetLayoutHeight()) +
                                    " at scale " + std::to_string(scale));
    EXPECT_NEAR(root->GetLayoutWidth() * scale, static_cast<float>(m_FramebufferWidth), 0.5f);
    EXPECT_NEAR(root->GetLayoutHeight() * scale, static_cast<float>(m_FramebufferHeight), 0.5f);
}

// On a window of density 2 at the default settings the world is drawn at one pixel per point, and every frame the
// window shows is at the window's extent, also when the upscale to the window declines.
TEST_F(RuntimeHostDeclinedCrossingFrame, AtDensityTwoByDefaultEveryCompositedFrameIsAtTheWindowExtent)
{
    float density = 0.0f;
    float densityY = 0.0f;
    m_Host->GetWindow()->GetContentScale(density, densityY);
    RecordProperty("windowPixelDensity", std::to_string(density));
    if (density != 2.0f)
        GTEST_SKIP() << "the test window has " << density << " pixels per point; this test needs a screen with 2";
    const Settings::PlayerQualitySettings& quality = EngineCore::GetInstance().GetPlayerSettings().GetQuality();
    ASSERT_FALSE(quality.DrawWorldAtFullDensity) << "full density is on, so the settings are not the defaults";
    ASSERT_EQ(quality.RenderScaleMode, Engine::Renderer::DynamicResolutionMode::Off);
    ASSERT_NO_FATAL_FAILURE(StartAtTheAppliedSettings());

    constexpr int kFrames = 2;
    QuadrantColors colors{};
    for (int frameIndex = 0; frameIndex < kFrames; ++frameIndex)
        ASSERT_NO_FATAL_FAILURE(RenderAndReadQuadrants("frame" + std::to_string(frameIndex), colors));
    EXPECT_TRUE(CrossingDeclined()) << "the world was not drawn at half the framebuffer, or the upscale did not decline";
}

// Apply gives the real window a size set in screen coordinates, and GetDisplay reads it back in the
// same unit, also on a display that is scaled.
TEST_F(RuntimeHostFrame, PlayerSettingsApplyAWindowSizeToTheRealWindow)
{
    Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
    // The smallest size the rows allow, larger than the 64 x 64 window of the test.
    Settings::PlayerDisplaySettings wanted;
    wanted.WindowWidth = 640u;
    wanted.WindowHeight = 480u;
    settings.SetDisplay(wanted);
    settings.Apply();
    // X11 round-trips through the window manager, so the events are pumped for at most
    // kResizeWaitPolls x 10 ms (2 s).
    constexpr int kResizeWaitPolls = 200;
    int width = 0;
    int height = 0;
    for (int poll = 0; poll < kResizeWaitPolls; ++poll)
    {
        Platform::Window::PollEvents();
        m_Host->GetWindow()->GetWindowSize(width, height);
        if (width == 640 && height == 480)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(width, 640);
    EXPECT_EQ(height, 480);
    EXPECT_EQ(settings.GetDisplay(), wanted);
}

// Apply switches the present mode of the real swapchain from the next frame on, and the frame rate limit
// reaches the application's frame wait.
TEST_F(RuntimeHostFrame, PlayerSettingsSwitchVSyncAndTheFrameRateLimitBetweenFrames)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
    const Rendering::IDevice* device = m_Host->GetRenderDeviceContext()->GetDevice();
    ASSERT_NE(device, nullptr);
    ASSERT_TRUE(RenderAFrame());
    const bool shipped = settings.GetDisplay().VerticalSync;
    ASSERT_EQ(device->IsPresentDisplayPaced(), shipped) << "the settings do not start on the host's presentation";
    for (const bool enabled : {!shipped, shipped})
    {
        Settings::PlayerDisplaySettings display = settings.GetDisplay();
        display.VerticalSync = enabled;
        display.FrameRateLimit = enabled ? 0u : 144u;
        settings.SetDisplay(display);
        settings.Apply();
        EXPECT_TRUE(RenderAFrame()) << "no frame rendered after VSync turned " << (enabled ? "on" : "off");
        EXPECT_EQ(device->IsPresentDisplayPaced(), enabled) << "the present mode in use did not follow";
        EXPECT_TRUE(RenderAFrame()); // the first frame reckons its cap before it takes up the new present mode
        EXPECT_EQ(m_Application->GetFrameRateCap(), enabled ? 0.0 : 144.0);
    }
}

// The game's UI handlers run between BeginFrame and Present, and a VSync change can recreate the swapchain
// that the open frame draws to. So the device gets the change only as the next frame begins.
TEST_F(RuntimeHostFrame, AVSyncChangeFromAUiHandlerWaitsForTheNextFrame)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    EngineCore::GetInstance().GetPrimaryWorld()->Create(Components::UIDocument{});
    ASSERT_TRUE(RenderAFrame());
    ASSERT_NE(GameUI::GetHost(), nullptr);
    UIElement* root = GameUI::GetHost()->GetUIManager()->GetRootElement();
    ASSERT_NE(root, nullptr);

    Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
    const Rendering::IDevice* device = m_Host->GetRenderDeviceContext()->GetDevice();
    const bool before = device->IsVsyncEnabled();
    int handled = 0;
    bool insideTheFrame = !before;
    auto element = std::make_unique<UIElement>();
    element->RegisterEventHandler(kEventAttachedToPanel,
                                  [&](UIEvent&)
                                  {
                                      ++handled;
                                      Settings::PlayerDisplaySettings display = settings.GetDisplay();
                                      display.VerticalSync = !before;
                                      settings.SetDisplay(display);
                                      settings.Apply();
                                      insideTheFrame = device->IsVsyncEnabled();
                                  });
    root->AddChild(std::move(element));

    ASSERT_TRUE(RenderAFrame());
    ASSERT_EQ(handled, 1) << "the handler did not run inside the frame";
    EXPECT_EQ(insideTheFrame, before) << "the device got the change inside an open frame";
    ASSERT_TRUE(RenderAFrame());
    EXPECT_EQ(device->IsPresentDisplayPaced(), !before);
    EXPECT_EQ(m_DeviceFailures, 0);
}

// With VSync on, the display holds a limit at its refresh rate. The CPU wait is then shorter than a
// refresh, so it never makes a frame miss one. A lower limit, and any limit without VSync, is the wait.
TEST_F(RuntimeHostFrame, ALimitAtTheRefreshRateIsLeftToVSync)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    const double refreshRate = Platform::GetMonitorRefreshRate(m_Host->GetWindow()->GetActiveMonitorIndex());
    RecordProperty("refreshRate", std::to_string(refreshRate));
    // The system can report a rate rounded down, so the choice can be up to one above it.
    uint32_t atTheRefreshRate = 0;
    for (const Settings::PlayerSettingRow& row : Settings::PlayerSettings::GetRows())
        for (const Settings::PlayerSettingChoice& choice : row.Choices)
            if (std::string_view(row.Key) == "frameRateLimit" && choice.Value >= refreshRate && choice.Value <= refreshRate + 1.0)
                atTheRefreshRate = static_cast<uint32_t>(choice.Value);
    constexpr uint32_t kBelow = 30;
    if (atTheRefreshRate <= kBelow)
        GTEST_SKIP() << "no limit of the row is at the display's " << refreshRate << " Hz";

    const auto capFor = [this](bool vsync, uint32_t limit)
    {
        Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
        Settings::PlayerDisplaySettings display = settings.GetDisplay();
        display.VerticalSync = vsync;
        display.FrameRateLimit = limit;
        settings.SetDisplay(display);
        settings.Apply();
        // The first frame can still be the one that takes up the new present mode.
        EXPECT_TRUE(RenderAFrame());
        EXPECT_TRUE(RenderAFrame());
        return m_Application->GetFrameRateCap();
    };
    ASSERT_TRUE(RenderAFrame()); // the first frame of all takes up the start-up swapchain, after its cap is reckoned
    EXPECT_GT(capFor(true, atTheRefreshRate), refreshRate * 1.05);
    EXPECT_EQ(capFor(true, kBelow), kBelow);
    EXPECT_EQ(capFor(false, atTheRefreshRate), atTheRefreshRate);
}

namespace
{
// The first read of the surface size after a VSync change gives 0x0, as for a minimized window.
class RuntimeHostMinimizedAtAVSyncChange : public RuntimeHostFrame
{
protected:
    Testing::ScopedEnvVar m_ForcedZeroSurface{"GE_VK_FORCE_ZERO_SURFACE_SIZE", "1"};
};
} // namespace

TEST_F(RuntimeHostMinimizedAtAVSyncChange, TheSwapchainFollowsOnceTheSurfaceHasASize)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    const Rendering::IDevice* device = m_Host->GetRenderDeviceContext()->GetDevice();
    if (device->GetAPI() != Rendering::GraphicsAPI::Vulkan)
        GTEST_SKIP() << "the forced 0x0 surface is a fault injection of the Vulkan device";
    ASSERT_TRUE(RenderAFrame());
    const bool before = device->IsPresentDisplayPaced();
    m_Capture.emplace(&m_Records, Logger::LogLevel::Warning);

    Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
    Settings::PlayerDisplaySettings display = settings.GetDisplay();
    display.VerticalSync = !before;
    settings.SetDisplay(display);
    settings.Apply();
    // Skipped frames read the surface too, so the change can be through after the first call already. The log
    // tells that the forced read happened.
    ASSERT_TRUE(RenderAFrame());
    ASSERT_NE(FindRecord("forcing a 0x0 surface"), nullptr) << "no read of the surface met the forced size";
    ASSERT_TRUE(RenderAFrame());
    EXPECT_EQ(device->IsPresentDisplayPaced(), !before) << "the change was lost with the 0x0 surface";
    EXPECT_EQ(m_DeviceFailures, 0);
}

// The game reads the pointer in the window's cursor units, so the play surface it reads is the window's
// size in those units: from the window's creation, before any frame, and again after a resize.
TEST_F(RuntimeHostFrame, TheGamesInputHoldsTheWindowSizeFromTheStartAndAfterAResize)
{
    const Input::InputSystem* input = m_Application->GetInputSystem();
    ASSERT_NE(input, nullptr);
    int width = 0;
    int height = 0;
    m_Host->GetWindow()->GetWindowSize(width, height);
    EXPECT_EQ(input->GetPlaySurfaceSize().x, static_cast<float>(width)) << "before the first frame";
    EXPECT_EQ(input->GetPlaySurfaceSize().y, static_cast<float>(height)) << "before the first frame";
    float density = 0.0f;
    float densityY = 0.0f;
    m_Host->GetWindow()->GetContentScale(density, densityY);
    EXPECT_EQ(input->GetPlaySurfacePixelsPerUnit(), density) << "the framebuffer's pixels per cursor unit";

    Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
    Settings::PlayerDisplaySettings wanted;
    wanted.WindowWidth = 640u;
    wanted.WindowHeight = 480u;
    settings.SetDisplay(wanted);
    settings.Apply();
    // X11 round-trips through the window manager, so the events are pumped for at most
    // kResizeWaitPolls x 10 ms (2 s).
    constexpr int kResizeWaitPolls = 200;
    for (int poll = 0; poll < kResizeWaitPolls; ++poll)
    {
        Platform::Window::PollEvents();
        if (input->GetPlaySurfaceSize().x == 640.0f && input->GetPlaySurfaceSize().y == 480.0f)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(input->GetPlaySurfaceSize().x, 640.0f) << "after the resize, before a frame";
    EXPECT_EQ(input->GetPlaySurfaceSize().y, 480.0f) << "after the resize, before a frame";
}

#if !defined(NDEBUG)
// GetDisplay and Apply reach the window, which only the main thread can use. The child process
// starts a headless engine, so it opens no window and no device. The parent removes its folder.
TEST(RuntimeHostPlayerSettings, ApplyOffTheMainThreadAsserts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const fs::path root = fs::temp_directory_path() / "runtime-host-player-settings-thread";
    EXPECT_DEATH(
        {
            TestUtils::SuppressCrtDialogsInDeathTestChild();
            fs::create_directories(root / "Assets");
            ScriptsConfig scripts{};
            scripts.disableClr = true;
            scripts.enableHotReload = false;
            scripts.enableAsyncHotReload = false;
            scripts.enableAutoProjectGeneration = false;
            EngineCore::GetInstance().SetScriptsConfig(scripts);
            ApplicationConfig config{};
            config.Name = "RuntimeHostPlayerSettingsThread";
            config.WorkspaceDirectory = root.string();
            config.AssetDirectory = "Assets";
            config.Headless = true;
            HostTestApplication application(config);
            (void)application.Initialize();
            Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
            Settings::PlayerSettingsHost::SetTargets(settings, [] { return Settings::PlayerSettingsTargets{}; });
            JobSystem::TaskHandle apply =
                EngineCore::GetInstance().GetJobSystem().Submit([&settings] { settings.Apply(); });
            apply.Wait();
        },
        "main thread");
    std::error_code ec;
    fs::remove_all(root, ec);
}
#endif

TEST_F(RuntimeHostFrame, AWorldWithNoCameraWarnsOnceEachTimeItLosesItsCamera)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);

    for (int frame = 0; frame < 3; ++frame)
        ASSERT_TRUE(RenderAFrame());
    EXPECT_EQ(MissingCameraWarnings(lines), 1) << "frames with no camera give one warning, not one each frame";

    m_Host->EnsureCamera(*world);
    ASSERT_TRUE(RenderAFrame());
    world->Clear();
    for (int frame = 0; frame < 2; ++frame)
        ASSERT_TRUE(RenderAFrame());
    m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();
    EXPECT_EQ(MissingCameraWarnings(lines), 2) << "a camera lost again gives one more warning";
    EXPECT_EQ(m_DeviceFailures, 0);
}

TEST_F(RuntimeHostFrame, AWorldIsCheckedForACameraOnlyOnceItsSceneHasLoaded)
{
    Testing::WriteTextFile(m_Root / "Assets/Scenes/WithCamera.scene",
                           "[scene name=\"WithCamera\" version=1]\n[entity id=\"cam\"]\n"
                           "Name.value = \"Scene camera\"\nCamera.worldDrawingPaused = false\n");
    Testing::WriteTextFile(m_Root / "Assets/Scenes/NoCamera.scene",
                           "[scene name=\"NoCamera\" version=1]\n[entity id=\"prop\"]\nName.value = \"Prop\"\n");
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_NE(EngineCore::GetInstance().EnsurePrimaryWorld(), nullptr);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    SceneLoader& loader = EngineCore::GetInstance().GetSceneLoader();

    // Loads the scene with a frame drawn before the loader starts it and one after each tick, then draws
    // three frames more. Returns the warnings counted when the load had ended, before those three frames.
    const auto loadScene = [&](std::string scene)
    {
        const SceneLoadOperation load = loader.Load({.Scene = std::move(scene)});
        for (int frame = 0; frame < 600 && loader.IsLoading(); ++frame)
        {
            EXPECT_TRUE(RenderAFrame());
            EXPECT_TRUE(m_Application->Tick());
        }
        EXPECT_FALSE(loader.IsLoading());
        const std::ptrdiff_t whileLoading = MissingCameraWarnings(lines);
        for (int frame = 0; frame < 3; ++frame)
            EXPECT_TRUE(RenderAFrame());
        return whileLoading;
    };

    EXPECT_EQ(loadScene("Scenes/WithCamera.scene"), 0) << "the frames before the scene is in the world give no warning";
    EXPECT_EQ(MissingCameraWarnings(lines), 0) << "a scene with a camera gives no warning";
    EXPECT_EQ(loadScene("Scenes/NoCamera.scene"), 0) << "a scene with no camera is checked once its load has ended";
    EXPECT_EQ(MissingCameraWarnings(lines), 1) << "a scene with no camera gives one warning";
    EXPECT_EQ(loadScene("Scenes/NoCamera.scene"), 1) << "the next load gives no warning while it loads";
    EXPECT_EQ(MissingCameraWarnings(lines), 2) << "a later scene with no camera is checked again";
    m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();
    EXPECT_EQ(m_DeviceFailures, 0);
}

namespace
{
// The host's Game View: the view that follows the active camera of the primary world.
const Rendering::ViewDesc* FindPrimaryWorldGameView(const Engine::Renderer::RenderServices& renderServices)
{
    const uint64 world = EngineCore::GetInstance().GetPrimaryWorld()->GetWorldId();
    for (const Rendering::ViewDesc& view : renderServices.Views().GetViews())
        if (view.worldPauseFollowsActiveCamera && view.worldId == world)
            return &view;
    return nullptr;
}

void WriteHiddenLoadScene(const fs::path& root)
{
    Testing::WriteTextFile(root / "Assets/Scenes/Hidden.scene", "[scene name=\"Hidden\" version=1]\n[entity id=\"cam\"]\n"
                                                                "Name.value = \"Hidden camera\"\nCamera.worldDrawingPaused = false\n");
}
} // namespace

// A pausing load hides the world in the host's Game View from the resume until Revealed: the view that
// follows the world's active camera is hidden, and a Game View of another world is never hidden.
TEST_F(RuntimeHostFrame, APausingLoadHidesTheWorldInTheGameViewFromTheResumeUntilRevealed)
{
    WriteHiddenLoadScene(m_Root);
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    Engine::Renderer::RenderServices* renderServices = m_Host->GetRenderDeviceContext()->GetRenderServices();
    ASSERT_NE(renderServices, nullptr);
    ASSERT_TRUE(m_Application->Tick());
    ASSERT_TRUE(RenderAFrame());
    constexpr uint64 kOtherWorld = 0xFFFF'FFFFull;
    const auto other = renderServices->Views().AllocateView("Other world's Game View",
                                                            renderServices->Views().AllocateCamera("Other camera"));
    renderServices->Views().SetViewWorldPauseFollowsActiveCamera(other);
    renderServices->Views().SetViewWorldId(other, kOtherWorld);
    ASSERT_NE(FindPrimaryWorldGameView(*renderServices), nullptr);

    SceneLoadOperation load =
        EngineCore::GetInstance().GetSceneLoader().Load({.Scene = "Scenes/Hidden.scene", .PauseWorldDrawing = true});
    bool revealed = false;
    std::optional<bool> hiddenAtRevealed;
    const EventSubscription revealedSub = load.Revealed() += [&]
    {
        revealed = true;
        hiddenAtRevealed = FindPrimaryWorldGameView(*renderServices)->worldHidden;
    };
    bool sawPaused = false;
    std::optional<bool> hiddenAtResume;
    int otherHiddenFrames = 0;
    for (int frame = 0; frame < 600 && !revealed; ++frame)
    {
        ASSERT_TRUE(m_Application->Tick());
        m_Host->Render(1.0f / 60.0f);
        const Rendering::ViewDesc* view = FindPrimaryWorldGameView(*renderServices);
        sawPaused = sawPaused || view->worldPaused;
        if (sawPaused && !view->worldPaused && !hiddenAtResume && !revealed)
            hiddenAtResume = view->worldHidden;
        otherHiddenFrames += renderServices->Views().FindViewDesc(other)->worldHidden ? 1 : 0;
    }
    m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();
    ASSERT_TRUE(revealed);
    EXPECT_TRUE(sawPaused) << "the load pauses the world in the Game View first";
    EXPECT_EQ(hiddenAtResume, true) << "from the resume the Game View draws the world hidden";
    EXPECT_EQ(hiddenAtRevealed, false) << "the Revealed handlers see the world shown";
    EXPECT_EQ(otherHiddenFrames, 0) << "a Game View of another world shows its world";
    EXPECT_EQ(m_DeviceFailures, 0);
}

// A load that ends without Revealed shows the world that it hid: CancelAll() of a load that waits for
// the game's Reveal() leaves no view of the world hidden, also a view that starts to follow it later.
TEST_F(RuntimeHostFrame, ALoadCancelledWhileItsWorldIsHiddenShowsTheWorldInTheGameView)
{
    WriteHiddenLoadScene(m_Root);
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    Engine::Renderer::RenderServices* renderServices = m_Host->GetRenderDeviceContext()->GetRenderServices();
    ASSERT_NE(renderServices, nullptr);
    ASSERT_TRUE(m_Application->Tick());
    ASSERT_TRUE(RenderAFrame());
    ASSERT_NE(FindPrimaryWorldGameView(*renderServices), nullptr);

    SceneLoader& loader = EngineCore::GetInstance().GetSceneLoader();
    SceneLoadOperation load = loader.Load({.Scene = "Scenes/Hidden.scene",
                                           .Reveal = SceneRevealPolicy::WhenGameReleases,
                                           .PauseWorldDrawing = true});
    bool cancelled = false;
    const EventSubscription cancelledSub = load.Cancelled() += [&] { cancelled = true; };
    for (int frame = 0; frame < 600 && !load.IsReadyToShow(); ++frame)
    {
        ASSERT_TRUE(m_Application->Tick());
        m_Host->Render(1.0f / 60.0f);
    }
    ASSERT_TRUE(load.IsReadyToShow());
    ASSERT_TRUE(FindPrimaryWorldGameView(*renderServices)->worldHidden) << "the load waits for Reveal() with the world hidden";

    loader.CancelAll();
    EXPECT_TRUE(cancelled);
    EXPECT_FALSE(loader.IsLoading());
    EXPECT_FALSE(FindPrimaryWorldGameView(*renderServices)->worldHidden) << "the cancel shows the world at once";
    ASSERT_TRUE(m_Application->Tick());
    ASSERT_TRUE(RenderAFrame());
    m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();
    EXPECT_FALSE(FindPrimaryWorldGameView(*renderServices)->worldHidden) << "the next frame shows the world";
    const uint64 world = EngineCore::GetInstance().GetPrimaryWorld()->GetWorldId();
    const auto late =
        renderServices->Views().AllocateView("Late Game View", renderServices->Views().AllocateCamera("Late camera"));
    renderServices->Views().SetViewWorldPauseFollowsActiveCamera(late);
    renderServices->Views().SetViewWorldId(late, world);
    EXPECT_FALSE(renderServices->Views().FindViewDesc(late)->worldHidden) << "the registry keeps the world hidden";
    EXPECT_EQ(m_DeviceFailures, 0);
}

namespace
{
// The host over the engine's pipeline whose lens dirt pass always runs and names a picture that no asset source holds.
class RuntimeHostMissingPicture : public RuntimeHostFrame
{
protected:
    RuntimeHostMissingPicture()
    {
        std::ifstream file(fs::path(GE_RENDERER_REPO_ROOT) / "Engine/Assets/RenderPipelines/ForwardPlus.rendergraph");
        nlohmann::json pipeline = nlohmann::json::parse(file);
        for (nlohmann::json& pass : pipeline["passes"])
        {
            if (pass.value("id", "") != "BloomLensDirtComposite")
                continue;
            pass["assetTextures"]["uLensDirt"] = "Textures/Bloom/notInThisProject.png";
            // The scene's color stands for the light on the lens, so the pass runs without the bloom.
            pass["inputs"]["uLensBloom"] = "HDRCombined";
            pass.erase("skipWhen");
        }
        m_RenderPipeline = "RenderPipelines/ForwardPlusMissingPicture.rendergraph";
        m_RenderPipelineJson = pipeline.dump();
    }

    std::ptrdiff_t CountRecords(std::string_view text)
    {
        Logger::Log::Flush();
        return std::count_if(m_Records.begin(), m_Records.end(), [text](const Logger::LogMessage& record)
                             { return record.Message.find(text) != std::string::npos; });
    }
};
} // namespace

TEST_F(RuntimeHostMissingPicture, ThePassSaysOnceWhichPictureIsMissing)
{
    m_Capture.emplace(&m_Records, Logger::LogLevel::Warning);
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    for (int frame = 0; frame < 3; ++frame)
        ASSERT_TRUE(RenderAFrame());
    m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();

    EXPECT_EQ(CountRecords("The pass 'BloomLensDirtComposite' draws without its picture, because "
                           "'Textures/Bloom/notInThisProject.png' is not in this project. Add the file"),
              1);
    EXPECT_EQ(CountRecords("unwired set0 bindings [uLensDirt]"), 0)
        << "the render pipeline names the picture, so the binding needs no wiring";
    EXPECT_EQ(m_DeviceFailures, 0);
}

TEST_F(RuntimeHostFrame, AFramebufferResizeRecreatesTheSwapchainAtTheNewSize)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    ASSERT_TRUE(RenderAFrame());
    Rendering::IDevice& device = *m_Host->GetRenderDeviceContext()->GetDevice();
    uint32_t initialWidth = 0;
    uint32_t initialHeight = 0;
    ASSERT_TRUE(device.GetSwapchainSize(initialWidth, initialHeight));

    // Larger than any minimum window size the platform imposes on the 64 x 64 request.
    constexpr int kResizedWidth = 320;
    constexpr int kResizedHeight = 240;
    m_Host->GetWindow()->SetWindowSize(kResizedWidth, kResizedHeight);
    // Win32 resizes synchronously; X11 round-trips through the window manager, so the events
    // are pumped until the framebuffer changes, for at most kResizeWaitPolls x 10 ms (2 s).
    constexpr int kResizeWaitPolls = 200;
    int framebufferWidth = 0;
    int framebufferHeight = 0;
    for (int poll = 0; poll < kResizeWaitPolls; ++poll)
    {
        Platform::Window::PollEvents();
        m_Host->GetWindow()->GetFramebufferSize(framebufferWidth, framebufferHeight);
        if (static_cast<uint32_t>(framebufferWidth) != initialWidth &&
            static_cast<uint32_t>(framebufferHeight) != initialHeight)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_NE(static_cast<uint32_t>(framebufferWidth), initialWidth) << "the window did not resize";
    ASSERT_NE(static_cast<uint32_t>(framebufferHeight), initialHeight) << "the window did not resize";

    uint32_t swapchainWidth = 0;
    uint32_t swapchainHeight = 0;
    ASSERT_TRUE(device.GetSwapchainSize(swapchainWidth, swapchainHeight));
    EXPECT_EQ(swapchainWidth, static_cast<uint32_t>(framebufferWidth))
        << "the swapchain follows the framebuffer when it changes, before any acquire: a browser "
           "canvas never reports the resize as out of date";
    EXPECT_EQ(swapchainHeight, static_cast<uint32_t>(framebufferHeight));

    // A timed-out acquire is machine load. Any other skip means that the swapchain did not follow the resize.
    m_Probe.Calls = 0;
    RuntimeFrameResult result = m_Host->Render(1.0f / 60.0f);
    for (int frame = 1; frame < Testing::kMostSkippedFramesInARow && result != RuntimeFrameResult::Rendered; ++frame)
    {
        Rendering::IDevice::FrameSyncTimings sync{};
        ASSERT_TRUE(device.GetLastFrameSyncTimings(sync) && sync.acquireTimedOut)
            << "a frame after the resize skips only on a timed-out acquire: " << Testing::GetFrameResultName(result);
        result = m_Host->Render(1.0f / 60.0f);
    }
    ASSERT_EQ(result, RuntimeFrameResult::Rendered) << Testing::DescribeSkippedFrames(result);
    device.WaitForIdle();
    EXPECT_EQ(m_Probe.Calls, 1) << "the first frame after the resize renders";
    EXPECT_EQ(m_DeviceFailures, 0);
}

namespace
{
// The host begins its device in the engine's startup jobs hook, as the Player does.
class RuntimeHostDeviceAtEngineStart : public RuntimeHostFrame
{
protected:
    RuntimeHostDeviceAtEngineStart() { m_BeginDeviceAtEngineStart = true; }
};

// As RuntimeHostDeviceAtEngineStart, and the owner stops before InitWindow and InitRendering.
class RuntimeHostQuitBeforeRendering : public RuntimeHostFrame
{
protected:
    RuntimeHostQuitBeforeRendering()
    {
        m_BeginDeviceAtEngineStart = true;
        m_BringUpHost = false;
    }
};
} // namespace

TEST_F(RuntimeHostDeviceAtEngineStart, TheDeviceIsCreatedOnAStartupJobAndInitRenderingJoinsIt)
{
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    ASSERT_TRUE(PrepareWorld());
    ASSERT_TRUE(RenderAFrame());
    m_Host->GetRenderDeviceContext()->GetDevice()->WaitForIdle();
    EXPECT_EQ(m_Probe.Calls, 1) << "the device that the main thread joined renders a frame";
    EXPECT_EQ(m_DeviceFailures, 0);

    const Logger::LogMessage* mainThread = FindRecord(kMainThreadMarker);
    ASSERT_NE(mainThread, nullptr) << "the capture saw no line of the main thread";
    const Logger::LogMessage* created = FindRecord("[Startup]   Device create+init");
    ASSERT_NE(created, nullptr) << "the device creation logged no timing line";
    EXPECT_NE(std::string(created->ThreadId), std::string(mainThread->ThreadId))
        << "the device was created on the main thread, not on the startup job";
    const Logger::LogMessage* joined = FindRecord("[Startup]   Device join wait");
    ASSERT_NE(joined, nullptr) << "InitRendering did not join a device job";
    EXPECT_EQ(std::string(joined->ThreadId), std::string(mainThread->ThreadId));
    EXPECT_EQ(FindRecord("GLFW did not report"), nullptr) << "the device job ran before the window system started";
}

TEST_F(RuntimeHostQuitBeforeRendering, AShutdownBeforeInitRenderingJoinsTheDeviceJob)
{
    EXPECT_EQ(m_Host->GetRenderDeviceContext(), nullptr) << "the context is not usable before InitRendering";
    m_Host->Shutdown();
    // The job ended before Shutdown returned: it logged its timing line or its failure.
    EXPECT_TRUE(FindRecord("[Startup]   Device create+init") != nullptr ||
                FindRecord("RenderDeviceContext::Initialize:") != nullptr)
        << "the device job was not joined by Shutdown";
    m_Host.reset();
}

namespace
{
constexpr int kHeadlessFrames = 30;
constexpr double kHeadlessFps = 60.0;

// An ECS system on the engine's schedule, as a package or the managed bridge adds one.
class FrameCountingSystem final : public ECS::ISystem
{
public:
    int Updates = 0;
    void Update(ECS::World&, float32) override { ++Updates; }
    const char* GetName() const override { return "RuntimeHostTests.FrameCounting"; }
};

// A native user script: counts its update and post-simulation hooks, and on its
// kHeadlessFrames-th update asks the application to quit, as a game's script would.
class QuittingScript final : public NativeScripting::IUserSystem
{
public:
    int Updates = 0;
    int PostSimulations = 0;
    void OnStart(ECS::World&) override {}
    void OnUpdate(ECS::World&, float) override
    {
        if (++Updates == kHeadlessFrames)
            Application::Get()->RequestExit();
    }
    void OnDestroy(ECS::World&) override {}
    void OnPostSimulation(ECS::World&, float) override { ++PostSimulations; }
};

// The Player's frame: user scripts tick in Update, the host renders in Render.
class HeadlessTestApplication final : public Application
{
public:
    using Application::Application;
    RuntimeHost* Host = nullptr;

protected:
    void Update(float64 deltaTime) override
    {
        if (ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld())
            NativeScripting::TickUserSystems(*world, static_cast<float>(deltaTime));
    }
    void Render() override { Host->Render(static_cast<float>(GetDeltaTime())); }
};

class HeadlessRuntimeHost : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_PreviousCwd = fs::current_path();
        m_Root = fs::temp_directory_path() / ("runtime-host-headless-" + GUID::Generate().ToString());
        fs::create_directories(m_Root / "Assets");

        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.Name = "RuntimeHostHeadlessTest";
        config.WorkspaceDirectory = m_Root.string();
        config.AssetDirectory = "Assets";
        config.Headless = true;
        m_Application = std::make_unique<HeadlessTestApplication>(config);
        ASSERT_TRUE(m_Application->Initialize());
        EngineCore::GetInstance().GetAssetManager().WaitForStartupScan(kAssetSourceAliasProject);

        RuntimeHostDesc desc;
        desc.Title = "RuntimeHostHeadlessTest";
        m_Host = std::make_unique<RuntimeHost>(*m_Application, desc, RuntimeHostHooks{});
        m_Application->Host = m_Host.get();
    }

    void TearDown() override
    {
        if (ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld())
            NativeScripting::StopUserSystems(*world);
        NativeScripting::ClearUserSystems();
        if (m_Host)
            m_Host->Shutdown();
        m_Host.reset();
        if (m_Application)
            m_Application->Shutdown();
        m_Application.reset();
        std::error_code ec;
        fs::current_path(m_PreviousCwd, ec);
        fs::remove_all(m_Root, ec);
    }

    fs::path m_PreviousCwd;
    fs::path m_Root;
    std::unique_ptr<HeadlessTestApplication> m_Application;
    std::unique_ptr<RuntimeHost> m_Host;
    QuittingScript m_Script;
};
} // namespace

TEST_F(HeadlessRuntimeHost, RunsTheScheduleAndAScriptOnAFixedStepWithNoWindowOrDeviceUntilTheScriptQuits)
{
    ASSERT_EQ(Application::Get(), m_Application.get());
    ASSERT_TRUE(m_Host->InitWindow());
    EXPECT_EQ(m_Host->GetWindow(), nullptr) << "a headless host opens no window";
    ASSERT_TRUE(m_Host->InitRendering());
    EXPECT_EQ(m_Host->GetRenderDeviceContext(), nullptr) << "a headless host creates no render device";
    EXPECT_EQ(EngineCore::GetInstance().GetAudioSystem(), nullptr) << "a headless engine opens no audio device";
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);

    Engine::Renderer::RenderingLoop* loop = EngineCore::GetInstance().GetRenderingLoop();
    ASSERT_NE(loop, nullptr) << "the engine's schedule runs without render services";
    FrameCountingSystem* system = loop->GetSystemManager()->AddSystem<FrameCountingSystem>();
    const NativeScripting::ScopedUserSystem registration(
        m_Script, {.Name = "RuntimeHostTests.QuittingScript", .HasPostSimulation = true});
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    NativeScripting::StartUserSystems(*world);

    m_Application->SetFixedFrameRate(kHeadlessFps);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(m_Application->Run(), 0);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    EXPECT_EQ(m_Application->GetFrameCount(), static_cast<uint64>(kHeadlessFrames))
        << "the script's quit ends the run after the frame it was asked in";
    EXPECT_EQ(m_Script.Updates, kHeadlessFrames);
    EXPECT_EQ(m_Script.PostSimulations, kHeadlessFrames) << "the schedule's native post-simulation hook runs every frame";
    EXPECT_EQ(system->Updates, kHeadlessFrames) << "the engine's schedule ticks every frame";
    EXPECT_EQ(world->GetSimulationClock().GetTick(), static_cast<uint64>(kHeadlessFrames))
        << "a headless frame at the step rate runs one simulation step";
    EXPECT_EQ(world->GetSimulationClock().GetAlpha(), 0.0f) << "a headless frame leaves no part of a step to blend";
    EXPECT_DOUBLE_EQ(m_Application->GetDeltaTime(), 1.0 / kHeadlessFps);
    EXPECT_GE(seconds, (kHeadlessFrames - 1) / kHeadlessFps)
        << "a headless fixed step is paced to real time, not run as fast as the CPU allows";
}

TEST_F(HeadlessRuntimeHost, PropagatesHeadlessFlagToEngineAndPrimaryWorldAcrossClear)
{
    ASSERT_TRUE(m_Host->InitWindow());
    ASSERT_TRUE(m_Host->InitRendering());
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);

    EngineCore& engine = EngineCore::GetInstance();
    EXPECT_TRUE(engine.IsHeadless());
    ECS::World* world = engine.EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    EXPECT_TRUE(world->IsHeadless());

    world->Clear();
    EXPECT_TRUE(world->IsHeadless()) << "World::Clear must preserve the host's headless mode";
}

namespace
{
// An engine start whose content root (ApplicationConfig::ContentDirectory), a folder of the test's own, holds a packed
// file with one file that has no loose copy. The folder goes after the engine has shut down and the mount is cleared.
class EngineStartWithAPackedFile : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_PreviousCwd = fs::current_path();
        m_Root = fs::temp_directory_path() / ("engine-start-packed-" + GUID::Generate().ToString());
        fs::create_directories(m_Root / "Assets");
        fs::create_directories(ContentRoot());
        m_PackedFile = ContentRoot() / m_PackedEntry;
        WritePackedFile();
    }

    void WritePackedFile()
    {
        FileSystem::ContentArchiveWriter writer;
        writer.Add(m_PackedEntry, {m_PackedBytes});
        std::string error;
        ASSERT_TRUE(writer.Write(Archive(), error)) << error;
    }

    // Writes `bytes` over the packed file at `offset`.
    void Overwrite(std::streamoff offset, std::span<const char> bytes)
    {
        std::fstream file(Archive(), std::ios::in | std::ios::out | std::ios::binary);
        ASSERT_TRUE(file.is_open());
        file.seekp(offset);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        ASSERT_TRUE(file.good());
    }

    // The engine's start, with the test's content root, as a headless game with no scripts.
    bool Start()
    {
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.Name = "EngineStartPackedTest";
        config.WorkspaceDirectory = m_Root.string();
        config.AssetDirectory = "Assets";
        config.ContentDirectory = ContentRoot();
        config.Headless = true;
        m_Application = std::make_unique<HeadlessTestApplication>(config);
        return m_Application->Initialize();
    }

    // The start fails, with one error line that names the packed file, `reason` and the fix; `byTheArchive`: the
    // archive's own refusal, which adds a developer's fix.
    void ExpectTheStartStops(std::string_view reason, bool byTheArchive = true)
    {
        std::vector<std::string> errors;
        {
            TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
            EXPECT_FALSE(Start()) << "a packed file that does not open stops the start";
            Logger::Log::Flush();
        }
        const std::string folder = m_Root.filename().string();
        const auto namesTheFile = [&](const std::string& line)
        { return line.find(folder) != std::string::npos && line.find("Content.gepak") != std::string::npos; };
        ASSERT_EQ(std::count_if(errors.begin(), errors.end(), namesTheFile), 1) << "one error names the packed file";
        const std::string line = *std::find_if(errors.begin(), errors.end(), namesTheFile);
        EXPECT_NE(line.find(reason), std::string::npos) << line;
        EXPECT_NE(line.find("The game cannot start. To play it, reinstall the game or verify its files"), std::string::npos)
            << line;
        if (byTheArchive)
            EXPECT_NE(line.find("export the game again"), std::string::npos) << line;
    }

    fs::path Archive() const { return ContentRoot() / fs::path(FileSystem::kContentArchiveFileName); }

    void TearDown() override
    {
        if (m_Application)
            m_Application->Shutdown();
        m_Application.reset();
        FileSystem::MountContent({});
        std::error_code ec;
        fs::current_path(m_PreviousCwd, ec);
        fs::remove_all(m_Root, ec);
    }

    fs::path ContentRoot() const { return m_Root / "Content"; }

    const std::string m_PackedEntry = "EngineStartPackedOnly-" + GUID::Generate().ToString() + ".bin";
    const std::vector<uint8_t> m_PackedBytes = {7, 1, 9, 3, 5};
    fs::path m_PackedFile;
    fs::path m_PreviousCwd;
    fs::path m_Root;
    std::unique_ptr<HeadlessTestApplication> m_Application;
};
} // namespace

// The engine mounts the game's content before it makes the read queue, so a read on a startup job (the first reader
// that may run, before the asset scan and the renderer) finds a file that only the packed file holds. The mount logs
// one line: how many files the packed file holds, and which calls read and list them.
TEST_F(EngineStartWithAPackedFile, AReadBeforeTheRendererStartsComesFromThePackedFile)
{
    std::optional<FileSystem::ContentSources::Read> read;
    std::vector<uint8_t> bytes;
    std::string error;
    EngineCore::GetInstance().SetStartupJobsHook(
        [&](JobSystem::JobChannel&)
        {
            ByteBuffer buffer;
            FileSystem::FileFacts facts;
            read = FileSystem::MountedContent().ReadRange(m_PackedFile, 0, FileSystem::FileRead::kToEnd, buffer,
                                                          facts, error);
            bytes.assign(buffer.Data(), buffer.Data() + buffer.Size());
        });
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        ASSERT_TRUE(Start());
    }

    ASSERT_TRUE(read.has_value()) << "the engine's start ran no startup hook";
    ASSERT_EQ(*read, FileSystem::ContentSources::Read::Done) << error;
    EXPECT_EQ(bytes, m_PackedBytes);
    EXPECT_EQ(std::ranges::count_if(lines,
                                    [](const std::string& line)
                                    {
                                        return line.find("Game content: reading") != std::string::npos &&
                                               line.find("1 file(s) in it") != std::string::npos &&
                                               line.find("GameContent.ReadFile") != std::string::npos;
                                    }),
              1);
}

TEST_F(EngineStartWithAPackedFile, AFileCutShortStopsTheStart)
{
    fs::resize_file(Archive(), fs::file_size(Archive()) - 1);
    ExpectTheStartStops("is truncated");
}

TEST_F(EngineStartWithAPackedFile, AnotherFormatVersionStopsTheStart)
{
    // The header's u32 format version is at byte 8, after the magic, little-endian.
    constexpr std::streamoff kVersionAt = 8;
    // A version far past any real one: the format's own number may grow without touching this test.
    const std::array<char, 4> unknownVersion = {99, 0, 0, 0};
    Overwrite(kVersionAt, unknownVersion);
    ExpectTheStartStops("has format version 99");
}

TEST_F(EngineStartWithAPackedFile, ADamagedIndexStopsTheStart)
{
    // The index is the end of the file, and the header holds its hash.
    std::array<char, 1> last{};
    {
        std::ifstream file(Archive(), std::ios::binary);
        file.seekg(-1, std::ios::end);
        file.read(last.data(), 1);
        ASSERT_TRUE(file.good());
    }
    last[0] = static_cast<char>(last[0] ^ 0x5A);
    Overwrite(static_cast<std::streamoff>(fs::file_size(Archive()) - 1), last);
    ExpectTheStartStops("its index does not match its hash");
}

#if !defined(_WIN32)
TEST_F(EngineStartWithAPackedFile, AFileThatCannotBeReadStopsTheStart)
{
    if (geteuid() == 0)
        GTEST_SKIP() << "root reads a file with no read permission";
    ASSERT_EQ(chmod(Archive().c_str(), 0), 0);
    ExpectTheStartStops("cannot be opened");
}

// A root whose entries cannot be looked at may hold a packed file, so it is not read as a root with none.
TEST_F(EngineStartWithAPackedFile, ARootThatCannotBeSearchedStopsTheStart)
{
    if (geteuid() == 0)
        GTEST_SKIP() << "root searches a folder with no search permission";
    ASSERT_EQ(chmod(ContentRoot().c_str(), S_IRUSR | S_IWUSR), 0);
    ExpectTheStartStops("cannot be read as the content archive (Permission denied)", false);
    chmod(ContentRoot().c_str(), S_IRWXU);
}
#endif

TEST_F(EngineStartWithAPackedFile, AFolderWithThePackedFileNameStopsTheStart)
{
    fs::remove(Archive());
    fs::create_directory(Archive());
    ExpectTheStartStops("cannot be read as the content archive (it is not a file)", false);
}

// A root with no packed file starts with no error about it and logs no line about packed content.
TEST_F(EngineStartWithAPackedFile, ARootWithNoPackedFileStartsAsADevelopmentRun)
{
    fs::remove(Archive());
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        EXPECT_TRUE(Start());
        Logger::Log::Flush();
    }
    for (const std::string& line : lines)
    {
        EXPECT_EQ(line.find("Content.gepak"), std::string::npos) << line;
        EXPECT_EQ(line.find("Game content: reading"), std::string::npos) << line;
    }
}

// The start rolls back what it did before the failed mount, so a second start in the same process mounts the file.
TEST_F(EngineStartWithAPackedFile, AStartAfterAFailedStartReadsThePackedFile)
{
    fs::resize_file(Archive(), fs::file_size(Archive()) - 1);
    ExpectTheStartStops("is truncated");
    m_Application.reset();
    WritePackedFile();

    std::optional<FileSystem::ContentSources::Read> read;
    ByteBuffer buffer;
    std::string error;
    EngineCore::GetInstance().SetStartupJobsHook(
        [&](JobSystem::JobChannel&)
        {
            FileSystem::FileFacts facts;
            read = FileSystem::MountedContent().ReadRange(m_PackedFile, 0, FileSystem::FileRead::kToEnd, buffer,
                                                          facts, error);
        });
    ASSERT_TRUE(Start()) << "a second start in the same process works";
    ASSERT_TRUE(read.has_value());
    ASSERT_EQ(*read, FileSystem::ContentSources::Read::Done) << error;
    EXPECT_EQ(std::vector<uint8_t>(buffer.Data(), buffer.Data() + buffer.Size()), m_PackedBytes);
}

namespace
{
constexpr uint64 kAiSeed = 11;
constexpr uint16 kTargetCell = 2;
constexpr uint16 kCooldownCell = 4;
constexpr float32 kHuntScore = 0.45f;
constexpr int kSavedFrames = 30;
constexpr int kComparedFrames = 36;
constexpr std::string_view kSaveSlot = "slot-1";
constexpr std::string_view kSaveFile = "world.scene";
constexpr std::array<std::string_view, 2> kAgentNames{"Hunter", "Watcher"};

// The sensor sees these subjects, owned by g_Owner, while g_Seeing is true.
bool g_Seeing = false;
std::array<ECS::EntityHandle, 2> g_Subjects{};
ECS::EntityHandle g_Owner;

void SeeSubjects(ECS::World&, ECS::EntityHandle, AI::RecordStore& records, uint32 tick)
{
    if (!g_Seeing)
        return;
    for (const ECS::EntityHandle subject : g_Subjects)
    {
        AI::RecordStore::Sighting sighting;
        sighting.Subject = subject.Bits();
        sighting.Owner = g_Owner.Bits();
        sighting.Strength = 0.5f;
        records.Observe(sighting, tick);
    }
}

// kHuntScore when the entity in the agent's target cell is the entity named "Target", else 0.
void ReadTarget(const ECS::World& world, std::span<const ECS::EntityHandle> agents, std::span<float32> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
    {
        const Components::AiCellsSmall* cells = world.GetComponent<Components::AiCellsSmall>(agents[index]);
        const ECS::EntityHandle target = AIECS::ReadEntityCells(cells->Values, kTargetCell);
        const Components::Name* name = target.IsValid() ? world.GetComponent<Components::Name>(target) : nullptr;
        out[index] = name != nullptr && name->View() == "Target" ? kHuntScore : 0.0f;
    }
}

AIECS::AiTaskStatus TickHunt(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

AIECS::AiTaskStatus TickWait(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Succeeded;
}

// Option 0 hunts with the target score; option 1 waits at a flat 0.5 and then cools down for 10
// AI ticks. The program has a stable id, so a save can name it.
uint16 CompileHuntProgram()
{
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    registry.RegisterInput(&ReadTarget, AIECS::AiCallThreading::CallingThread, "RuntimeHostSave.Target");
    registry.RegisterTask({.Tick = &TickHunt, .Name = "RuntimeHostSave.Hunt"});
    registry.RegisterTask({.Tick = &TickWait, .Name = "RuntimeHostSave.Wait"});
    registry.RegisterSensor(&SeeSubjects);
    AIECS::AiOptionSetData data;
    data.InputNames = {"RuntimeHostSave.Target"};
    data.TaskNames = {"RuntimeHostSave.Hunt", "RuntimeHostSave.Wait"};
    data.Options.Curves.push_back(AI::ResponseCurve::FromPreset(AI::CurvePreset::Linear, 1.0f, 0.0f));
    data.Options.Considerations.push_back({0.0f, 1.0f, 0, 0});
    data.Options.Options.push_back({.Weight = 1.0f, .ConsiderationCount = 1, .Action = 0});
    data.Options.Options.push_back({.Weight = 0.5f, .Action = 1, .CooldownTicks = 10});
    data.CooldownCell = kCooldownCell;
    data.EntityCells = {kTargetCell};
    data.StableId = GUID::Generate();
    return registry.CompileProgram(data);
}

ECS::EntityHandle CreateNamed(ECS::World& world, std::string_view name)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Name component{};
    name.copy(component.value, sizeof(component.value) - 1);
    world.AddComponentImmediate(entity, component);
    return entity;
}

ECS::EntityHandle FindNamed(ECS::World& world, std::string_view name)
{
    ECS::EntityHandle found;
    world.Query<ECS::Read<Components::Name>>().Each(
        [&found, name](ECS::EntityHandle entity, const Components::Name& entityName)
        {
            if (entityName.View() == name)
                found = entity;
        });
    return found;
}

void SetAiSeed(ECS::World& world)
{
    Components::AiClock clock;
    clock.Seed = kAiSeed;
    world.SetSingleton(clock);
}

// The game's save: the scene with the simulation tick, written into a save slot and committed.
void SaveToSlot(ECS::World& world, const fs::path& scratch)
{
    Scene::SceneWriteOptions options;
    options.writeSimulationTick = true;
    ASSERT_TRUE(Scene::WriteSceneFile(world, scratch, options));
    const std::vector<uint8_t> bytes = Rendering::Utils::ReadFile(scratch.string());
    fs::remove(scratch);
    ASSERT_FALSE(bytes.empty());
    ASSERT_EQ(PlatformServices::Get().WriteFile(kSaveSlot, kSaveFile, bytes), PlatformServices::Result::Ok);
    ASSERT_EQ(PlatformServices::Get().Commit(kSaveSlot), PlatformServices::Result::Ok);
}

// The game's load: the scene read from the save slot into the world, which the load clears.
void LoadFromSlot(ECS::World& world, const fs::path& scratch)
{
    std::vector<uint8_t> bytes;
    ASSERT_EQ(PlatformServices::Get().ReadFile(kSaveSlot, kSaveFile, bytes), PlatformServices::Result::Ok);
    ASSERT_TRUE(Rendering::Utils::WriteFile(scratch.string(), bytes));
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, scratch);
    ASSERT_TRUE(result) << result.Error->message;
}

struct SavedRecords
{
    std::vector<uint64> Subjects;
    std::vector<uint64> Owners;
    std::vector<uint32> FirstSeen;
    std::vector<uint32> LastSeen;
};

SavedRecords CopyRecords(const AI::RecordStore& records)
{
    return {{records.GetSubjects().begin(), records.GetSubjects().end()},
            {records.GetOwners().begin(), records.GetOwners().end()},
            {records.GetFirstSeen().begin(), records.GetFirstSeen().end()},
            {records.GetLastSeen().begin(), records.GetLastSeen().end()}};
}

class HeadlessRuntimeHostSave : public HeadlessRuntimeHost
{
protected:
    void SetUp() override
    {
        HeadlessRuntimeHost::SetUp();
        if (HasFatalFailure())
            return;
        PlatformServices::Get().Shutdown();
        PlatformServices::Config config;
        config.AppName = "RuntimeHostHeadlessTest";
        config.SaveRootOverride = m_Root / "Saves";
        ASSERT_EQ(PlatformServices::Get().Initialize(config), PlatformServices::Result::Ok);
    }

    void TearDown() override
    {
        PlatformServices::Get().Shutdown();
        HeadlessRuntimeHost::TearDown();
    }

    void RunFrames(int count)
    {
        for (int frame = 0; frame < count; ++frame)
            ASSERT_TRUE(m_Application->Tick());
    }
};
} // namespace

// The save and the load of a game on the Player's headless host: the simulation tick continues
// from the save, the agents and the group's records come back with their entity references on the
// loaded entities, and the loaded agents decide as the agents of the world that was not saved.
TEST_F(HeadlessRuntimeHostSave, AGameSaveInASlotKeepsTheAiAndItContinuesAfterTheLoad)
{
    ASSERT_TRUE(m_Host->InitWindow());
    ASSERT_TRUE(m_Host->InitRendering());
    ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
    const uint16 program = CompileHuntProgram();
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    ECS::World& world = *EngineCore::GetInstance().EnsurePrimaryWorld();
    m_Application->SetFixedFrameRate(kHeadlessFps);
    SetAiSeed(world);

    // These entities go away, so the saved entities have ids that the load does not give them.
    for (int filler = 0; filler < 5; ++filler)
        world.DestroyEntityImmediate(world.CreateEntity());
    const ECS::EntityHandle target = CreateNamed(world, "Target");
    const ECS::EntityHandle other = CreateNamed(world, "Other");
    const std::array<ECS::EntityHandle, 2> cellTargets{target, other};
    std::array<ECS::EntityHandle, 2> agents{};
    for (size_t index = 0; index < agents.size(); ++index)
    {
        agents[index] = CreateNamed(world, kAgentNames[index]);
        world.AddComponentImmediate(agents[index], Components::AiAgent{.Program = program});
        Components::AiCellsSmall cells;
        AIECS::WriteEntityCells(cells.Values, kTargetCell, cellTargets[index]);
        world.AddComponentImmediate(agents[index], cells);
    }
    const ECS::EntityHandle group = CreateNamed(world, "Group");
    Components::AiGroup groupSettings;
    groupSettings.IdsAreEntities = true;
    world.AddComponentImmediate(group, groupSettings);

    g_Subjects = {other, target};
    g_Owner = target;
    g_Seeing = true;
    RunFrames(kSavedFrames);
    g_Seeing = false;
    ASSERT_FALSE(HasFatalFailure());

    const uint64 savedTick = world.GetSimulationClock().GetTick();
    std::array<Components::AiAgent, 2> savedAgents{};
    std::array<Components::AiCellsSmall, 2> savedCells{};
    for (size_t index = 0; index < agents.size(); ++index)
    {
        savedAgents[index] = *world.GetComponent<Components::AiAgent>(agents[index]);
        savedCells[index] = *world.GetComponent<Components::AiCellsSmall>(agents[index]);
    }
    for (const Components::AiCellsSmall& cells : savedCells)
        ASSERT_TRUE(std::any_of(cells.Values.begin() + kCooldownCell, cells.Values.end(), [](uint32 value) { return value != 0; }))
            << "the fixture saves agents with a cooldown that runs";
    const AI::RecordStore* records = AIECS::FindGroupRecords(world, group);
    ASSERT_NE(records, nullptr);
    ASSERT_EQ(records->GetCount(), 2u);
    const SavedRecords savedRecords = CopyRecords(*records);
    SaveToSlot(world, m_Root / "save-scratch.scene");
    ASSERT_FALSE(HasFatalFailure());

    // The world that is not saved continues; its traces are the oracle for the loaded world.
    for (const ECS::EntityHandle agent : agents)
        world.AddComponentImmediate(agent, Components::AiTrace{});
    RunFrames(kComparedFrames);
    std::array<Components::AiTrace, 2> unsavedTraces{};
    for (size_t index = 0; index < agents.size(); ++index)
        unsavedTraces[index] = *world.GetComponent<Components::AiTrace>(agents[index]);
    const uint64 unsavedEndTick = world.GetSimulationClock().GetTick();

    LoadFromSlot(world, m_Root / "load-scratch.scene");
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(world.GetSimulationClock().GetTick(), savedTick) << "the load continues the saved tick";
    SetAiSeed(world);

    const ECS::EntityHandle loadedTarget = FindNamed(world, "Target");
    const ECS::EntityHandle loadedOther = FindNamed(world, "Other");
    const ECS::EntityHandle loadedGroup = FindNamed(world, "Group");
    ASSERT_TRUE(loadedTarget.IsValid() && loadedOther.IsValid() && loadedGroup.IsValid());
    ASSERT_NE(loadedTarget, target) << "the fixture needs handles that change in the load";
    const std::array<ECS::EntityHandle, 2> loadedCellTargets{loadedTarget, loadedOther};
    std::array<ECS::EntityHandle, 2> loadedAgents{};
    for (size_t index = 0; index < loadedAgents.size(); ++index)
    {
        loadedAgents[index] = FindNamed(world, kAgentNames[index]);
        ASSERT_TRUE(loadedAgents[index].IsValid());
        const Components::AiAgent& agent = *world.GetComponent<Components::AiAgent>(loadedAgents[index]);
        EXPECT_EQ(agent.Program, program);
        EXPECT_EQ(agent.NextTick, savedAgents[index].NextTick) << kAgentNames[index];
        EXPECT_EQ(agent.EnteredTick, savedAgents[index].EnteredTick) << kAgentNames[index];
        EXPECT_EQ(agent.ActivePath[0], savedAgents[index].ActivePath[0]) << kAgentNames[index];
        const Components::AiCellsSmall& cells = *world.GetComponent<Components::AiCellsSmall>(loadedAgents[index]);
        EXPECT_EQ(AIECS::ReadEntityCells(cells.Values, kTargetCell), loadedCellTargets[index]) << kAgentNames[index];
        for (uint32 cell = kCooldownCell; cell < Components::AiCellsSmall::kCount; ++cell)
            EXPECT_EQ(cells.Values[cell], savedCells[index].Values[cell]) << kAgentNames[index] << " cooldown cell " << cell;
    }

    const AI::RecordStore* loadedRecords = AIECS::FindGroupRecords(world, loadedGroup);
    ASSERT_NE(loadedRecords, nullptr);
    ASSERT_EQ(loadedRecords->GetCount(), 2u);
    const SavedRecords loaded = CopyRecords(*loadedRecords);
    EXPECT_EQ(loaded.Subjects, (std::vector<uint64>{loadedOther.Bits(), loadedTarget.Bits()}));
    EXPECT_EQ(loaded.Owners, (std::vector<uint64>{loadedTarget.Bits(), loadedTarget.Bits()}));
    EXPECT_EQ(loaded.FirstSeen, savedRecords.FirstSeen);
    EXPECT_EQ(loaded.LastSeen, savedRecords.LastSeen);

    for (const ECS::EntityHandle agent : loadedAgents)
        world.AddComponentImmediate(agent, Components::AiTrace{});
    RunFrames(kComparedFrames);
    EXPECT_EQ(world.GetSimulationClock().GetTick(), unsavedEndTick);
    for (size_t index = 0; index < loadedAgents.size(); ++index)
    {
        const Components::AiTrace& trace = *world.GetComponent<Components::AiTrace>(loadedAgents[index]);
        EXPECT_GT(unsavedTraces[index].Count, 0u) << kAgentNames[index];
        EXPECT_TRUE(AIECS::AiTestWorld::SameTrace(unsavedTraces[index], trace)) << kAgentNames[index];
    }
}
