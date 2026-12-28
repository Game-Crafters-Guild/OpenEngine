#pragma once

#include "Core/WindowInputRouter.h"
#include "Engine/Build/GameConfig.h"
#include "Engine/Rendering/AntiAliasingProjectSettings.h"
#include "Engine/Rendering/DirectionalShadowProjectSettings.h"
#include "Engine/Rendering/LodProjectSettings.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGWindowFrame.h"
#include "UI/UIScaleSettings.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace JobSystem { class JobChannel; }

namespace GameEngine {

namespace Platform { class Window; }
namespace Settings { struct PlayerSettingsTargets; }
namespace ECS { class World; }
namespace Engine::Renderer {
class RenderDeviceContext;
class RenderServices;
enum class PipelineResolveFailure : uint8_t;
} // namespace Engine::Renderer
class Application;
class GameUIHost;
class RuntimeFrameReadback;

/// The settings a RuntimeHost reads to bring up its window, its render device and its pipeline.
struct RuntimeHostDesc
{
    /// The window title, also the application name the render device reports.
    std::string Title;
    /// Applied to the window after it is created; Windowed leaves it as created.
    WindowMode Mode = WindowMode::Windowed;
    /// The window's client size at creation, in screen coordinates, and the render size the
    /// device starts at when the window reports no framebuffer yet.
    uint32_t WindowWidth = 1920;
    uint32_t WindowHeight = 1080;
    /// When true, the window is created with its client area's top-left corner at WindowX,
    /// WindowY in screen coordinates (Platform::WindowDesc::HasPosition); otherwise the system
    /// places it.
    bool HasWindowPosition = false;
    int32_t WindowX = 0;
    int32_t WindowY = 0;
    /// When false, the window is created without a title bar and border, for example a borderless
    /// game window or a launcher (Platform::WindowDesc::Decorated).
    bool Decorated = true;
    /// When false, the window shows without activation, so the program in use keeps the
    /// keyboard focus (Platform::WindowDesc::FocusOnShow).
    bool FocusOnShow = true;
    /// Presents in step with the display's refresh when true.
    bool VSync = true;
    /// Requests an HDR swapchain; the device falls back to SDR when the display has none.
    bool HdrEnabled = false;
    /// The HDR output encoding requested when HdrEnabled is set.
    Rendering::HdrOutputMode HdrMode = Rendering::HdrOutputMode::HDR10_PQ;
    /// The bit depth of an HDR swapchain.
    Rendering::HdrSwapchainBitDepth HdrBitDepth = Rendering::HdrSwapchainBitDepth::Bit10;
    /// The display the HDR output targets; -1 is the window's own monitor.
    int HdrTargetDisplay = -1;
    /// The mastering metadata an HDR swapchain reports to the display.
    Rendering::HdrStaticMetadata HdrMetadata{};
    /// Applied to the render services before any mesh registers.
    Rendering::LodProjectSettings LodSelection;
    /// The engine-wide anti-aliasing and render scale; per-camera overrides still win per view.
    Rendering::AntiAliasingProjectSettings RenderQuality;
    /// The size and projection of the sun's shadow map.
    Rendering::DirectionalShadowProjectSettings DirectionalShadows;
    /// Asset-relative path of the .rendergraph to render with; empty selects the engine's
    /// default pipeline.
    std::string RenderPipeline;
    /// The HUD's scale policy.
    UI::UIScaleSettings UIScale;
    /// Lets the render device read its fault injection from the environment
    /// (Rendering::DeviceDesc::allowFaultInjectionFromEnvironment). Tests set it; the Player
    /// never does, so an exported game ignores the variables.
    bool AllowFaultInjectionFromEnvironment = false;
};

/// The two points where a RuntimeHost hands control back to its owner during a frame.
struct RuntimeHostHooks
{
    /// Called instead of rendering, every frame the render device is in the terminal Failed
    /// state. What a failed device means for the session (exit, save, report) is the owner's.
    std::function<void()> OnDeviceFailed;
    /// Called every rendered frame after the HUD composite and before the terminal encode to
    /// the window, with the composited image. Readbacks declared on the frame are stamped once
    /// the frame is submitted, like every readback the frame declares.
    std::function<void(RuntimeFrameReadback&)> OnFrameComposited;
};

/// Optional CPU boundaries for one Render call. Build covers FrameOrchestrator::BuildFrameGraph,
/// Execute covers the graph's Execute, and Presented follows the device's Present. A stage the
/// host did not reach keeps the default time point.
struct RuntimeRenderTimestamps
{
    using Clock = std::chrono::steady_clock;
    Clock::time_point Begin;
    Clock::time_point DeviceReady;
    Clock::time_point BuildBegin;
    Clock::time_point BuildEnd;
    Clock::time_point ExecuteBegin;
    Clock::time_point ExecuteEnd;
    Clock::time_point Presented;
};

/// What RuntimeHost::Render did with one call. Every value other than Rendered presented nothing.
/// Each value says whether a later call can render.
enum class RuntimeFrameResult : uint8_t
{
    /// The device began the frame, and the host drew the active camera's view, if the world has one,
    /// and presented the frame.
    Rendered,
    /// No render device: the host is headless, or InitRendering did not succeed. A later call
    /// renders nothing either.
    NoRenderDevice,
    /// Terminal: the device is in the Failed state, and the host ran RuntimeHostHooks::OnDeviceFailed.
    /// Each later call runs the hook again and renders nothing.
    DeviceFailed,
    /// Terminal: the job that creates the window's swapchain failed. The host logged an error, set the
    /// exit code and asked the application to exit.
    WindowTargetFailed,
    /// The device does not know the window's swapchain target. A later call fails the same way.
    WindowTargetNotActive,
    /// Transient: the device did not begin the frame, and the next call tries again. The window's
    /// swapchain is not created yet, the swapchain image acquire timed out or was out of date, the
    /// device waits for the GPU, or the device recovers from a loss.
    DeviceSkippedFrame,
};

/// The runtime's window and render frame: one window with the game's HUD as its play surface,
/// the render device context and the engine-managed rendering loop on it, the render pipeline,
/// and the render-graph frame that draws the primary world's active camera, composites the HUD
/// and presents.
///
/// The owner can start the render device on a job at engine start (BeginDeviceCreation, from
/// EngineCore's startup jobs hook). It brings the host up in order (InitWindow, InitRendering,
/// LoadRenderPipeline), mounting assets and loading native modules between the steps as it
/// needs, loads its scene through EngineCore's SceneLoader, calls Render once per application
/// frame, and Shutdown before the engine shuts down.
///
/// Under a headless application (ApplicationConfig::Headless) the same order brings up no
/// window, no render device and no pipeline: the engine's system schedule runs every frame
/// without render services, and Render does nothing.
class RuntimeHost
{
public:
    /// `application` drives the frames: its input system receives the window's input and its
    /// Tick runs when the window asks for a refresh. It must outlive the host.
    RuntimeHost(Application& application, RuntimeHostDesc desc, RuntimeHostHooks hooks);
    ~RuntimeHost();
    RuntimeHost(const RuntimeHost&) = delete;
    RuntimeHost& operator=(const RuntimeHost&) = delete;

    /// Creates the window, binds its input to the application's input system and the HUD, and
    /// applies the window mode. False when the window cannot be created. Headless: no window.
    bool InitWindow();
    /// Starts to create the render device on a job of `channel`, so that the owner's other
    /// startup work runs meanwhile; InitRendering joins the job. It starts the window system on the
    /// calling thread and needs no window: call it from EngineCore's startup jobs hook, on the main
    /// thread. Headless: nothing.
    void BeginDeviceCreation(JobSystem::JobChannel& channel);
    /// Creates the render device (or joins the BeginDeviceCreation job) and its render services
    /// on the window, enables the engine-managed rendering loop and applies the LOD selection and
    /// render quality settings. Requires InitWindow. Headless: no device; enables the engine's
    /// schedule without render services.
    bool InitRendering();
    /// Resolves and compiles the render pipeline. Call after every native module that registers
    /// pipeline node types is loaded. Returns PipelineResolveFailure::None on success; otherwise
    /// the reason, logged with the resolver's message, for the owner to state its own fix.
    /// Headless: None, with no pipeline.
    Engine::Renderer::PipelineResolveFailure LoadRenderPipeline();
    /// Adds the default camera to `world` when the world has no active camera, so that Render
    /// has a view. Call it after the scene is in the world.
    void EnsureCamera(ECS::World& world);
    /// Renders and presents the primary world's active camera. Temporal passes advance by `deltaTime` seconds.
    /// Returns Rendered or the reason for skipping, including NoRenderDevice when headless.
    /// Resets and fills the optional timestamps for this call, including on a skip.
    RuntimeFrameResult Render(float deltaTime, RuntimeRenderTimestamps* timestamps = nullptr);
    /// Waits for the device, then releases the frame stream, the view, the HUD, the rendering
    /// loop, the render device and the window. Readbacks the owner still holds must be read or
    /// dropped before it: they cannot resolve after it.
    void Shutdown();

    /// The folder of the render device's pipeline cache for the game named `gameName` (the Player
    /// passes GameConfig::gameName, which also names its log folder): `PipelineCache` in the game's
    /// user cache folder (StandardPaths::UserCacheRoot). Each game keeps its own cache.
    static std::filesystem::path PipelineCacheDirectory(std::string_view gameName);

    /// Null before InitWindow, after Shutdown, and always when headless.
    Platform::Window* GetWindow() const { return m_Window.get(); }
    /// Null until InitRendering succeeds, after Shutdown, and always when headless.
    Engine::Renderer::RenderDeviceContext* GetRenderDeviceContext() const;

private:
    // The device settings from the host's desc: the window title, vsync, HDR and validation.
    Rendering::DeviceDesc MakeDeviceDesc() const;
    // The window's play surface, resolved per event: whether the window holds
    // the pointer locked, the HUD host, and the mapping that makes this window's
    // pointer the HUD's. The HUD legs are empty until the first rendered frame
    // builds the host. No gameplay sink — with no chrome above it, the game's own
    // InputSystem ends the chain instead of sitting inside it.
    WindowInputRouterConfig::PlaySurface HudPlaySurface() const;
    // The renderer and, in windowed mode, the window that the player settings apply to.
    Settings::PlayerSettingsTargets CollectPlayerSettingsTargets();
    // Gives the device a VSync change, and the application the frame rate limit.
    // Render calls it before BeginFrame: the game's UI can call PlayerSettings::Apply inside a frame,
    // and a VSync change can recreate the swapchain that the frame draws to.
    void ApplyFramePacing(Rendering::IDevice& device);
    // The immediate-mode frame for the window — pool imports for the view targets,
    // ImportBackbuffer, the spine, the HUD composite, the composite hook, the
    // terminal encode reading GetPipelineOutputRG, Execute, token stamps.
    void RenderFrameRG(Engine::Renderer::RenderServices& rs, Rendering::IDevice& device,
                       uint32_t w, uint32_t h, bool useBlackClear, float deltaTime,
                       RuntimeRenderTimestamps* timestamps);
    // Recreates the window's swapchain at a positive framebuffer size (the monitor-changed handler).
    void RecreateSwapchain(int width, int height);
    // Recreates it only when the framebuffer size differs from the swapchain's (the
    // framebuffer-size handler).
    void FollowFramebufferSize(int width, int height);
    // Gives the game's input system the window as its play surface: at the window's creation and at
    // each change of its framebuffer, so the next frame reads the size the pointer moves in.
    void PublishPlaySurface();

    Application& m_Application;
    RuntimeHostDesc m_Desc;
    RuntimeHostHooks m_Hooks;
    // The player's VSync choice until ApplyFramePacing gives it to the device.
    std::optional<bool> m_NewVerticalSync;
    // The player's frame rate limit; 0 is no limit.
    uint32_t m_FrameRateLimit = 0;
    // The cap that the limit last gave the application. A game's own SetFrameRateCap stays until it changes.
    double m_LimitCap = 0.0;

    std::unique_ptr<Platform::Window> m_Window;
    std::unique_ptr<Engine::Renderer::RenderDeviceContext> m_RenderCtx;

    // Camera / view state
    Rendering::CameraId m_CameraId{0};
    Rendering::ViewId m_ViewId{0};
    // Per-view resolved AA sample count (camera override folded against the
    // engine default), published by the camera block for target creation.
    uint32_t m_ViewSampleCount = 1;

    // The render-graph frame stream of the window, built on first render.
    Rendering::RenderGraph::RGWindowFrame m_RenderGraphStream;
    uint64_t m_RGFrameIndex = 0;
    // GE_RG_DIAG=1: a pass dump and per-pass GPU timings on stderr. Read once per host.
    bool m_RenderGraphDiagnostics = false;
    // The missing-output error is logged once per host.
    bool m_WarnedNoOutput = false;
    // The missing-camera warning is logged once, and again only after a camera was found or a scene was
    // loaded. It is never logged while a scene loads.
    bool m_WarnedNoCamera = false;

    // Game UI host: composites UIDocument entities over FinalColor before the
    // terminal encode — the runtime HUD. Lazy-created on first render.
    std::unique_ptr<GameUIHost> m_GameUI;
};

} // namespace GameEngine
