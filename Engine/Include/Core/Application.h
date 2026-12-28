#pragma once

// GE_DEBUG_INSTRUMENTATION selects whether engine classes carry their debug-only
// members, so it is part of the engine's binary interface rather than a local
// diagnostic switch. The engine's build defines it, the SDK's generated
// find_package config and NativeScripting manifest republish the value the
// staged Engine library was built with, and ApplicationConfig below carries the
// host's value to EngineCore::Initialize. An absent definition is the one case
// the runtime check cannot report honestly, so refuse it here.
#if !defined(GE_DEBUG_INSTRUMENTATION)
#error "GE_DEBUG_INSTRUMENTATION is not defined. Engine classes lay out differently under its two values, so a host that includes engine headers must be compiled with the value the Engine library it links was built with. Link the engine through find_package(GameEngine) (SDK consumers) or through the repository's own CMake (in-tree targets); both define it."
#endif

#include "Core/FrameDeadline.h"
#include "Core/WindowInputRouter.h"
#include "Types/Types.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
// A program that is built with an SDK reads the number of its headers. GE_NO_HOST_INTERFACE is for the engine's own tree
// and for native modules, whose number is in their mark: a new number then compiles no source that includes this file.
#if !defined(GE_NO_HOST_INTERFACE)
#include <EngineInterface.h>
#endif

#include <filesystem>
#include <memory>

namespace GameEngine {

namespace Input { class GamepadEdgeTracker; class GamepadPoller; class InputSystem; }
namespace Audio { enum class AudioOutput : std::uint8_t; }

// Default project layout, relative to the workspace root.
inline constexpr const char* kDefaultAssetDirectory = "Assets";
inline constexpr const char* kDefaultAssetDatabaseFile = "AssetDatabase.assetdb";
inline constexpr const char* kDefaultAssetDatabaseCacheDirectory = ".Cache/AssetDatabase";

/// ApplicationConfig::HostInterface where GE_NO_HOST_INTERFACE is defined. No GE_ENGINE_INTERFACE is this number.
inline constexpr uint64 kNoHostInterface = 0x7472'6565'2d68'6f73ull;

/**
 * @brief Application configuration
 */
struct ApplicationConfig {
    /// GE_ENGINE_INTERFACE of the engine headers that the HOST was compiled with. Headers of another engine
    /// version lay engine classes out differently, and the host would read each member past the first difference
    /// at the wrong offset — garbage values, then a crash far from the cause. The default initializers of this
    /// member and the next one are evaluated in whichever translation unit constructs the config, so every host
    /// reports its own values without having to remember to; EngineCore::Initialize refuses a host that disagrees
    /// with the engine. These two come first deliberately: another layout cannot move them, so the check that
    /// detects one is itself readable across the boundary.
#if defined(GE_NO_HOST_INTERFACE)
    uint64 HostInterface = kNoHostInterface;
#else
    uint64 HostInterface = GE_ENGINE_INTERFACE;
#endif
    /// The value of GE_DEBUG_INSTRUMENTATION the HOST was compiled with: public engine headers declare data
    /// members under that switch.
    uint32 HostDebugInstrumentation = GE_DEBUG_INSTRUMENTATION;

    String Name = "Game Engine Application";
    uint32 WindowWidth = 1280;
    uint32 WindowHeight = 720;
    bool Fullscreen = false;
    /// The folder settings below are paths. A std::string assigned to one is read in the code page on Windows;
    /// assign UTF-8 text through PathFromUtf8 (Types/PathUtils.h).
    std::filesystem::path AssetDirectory = kDefaultAssetDirectory;
    // Workspace root for scripts/projects/assemblies; interpreted relative to the executable when not absolute.
    // Empty means "use the executable directory".
    std::filesystem::path WorkspaceDirectory;
    // True when WorkspaceDirectory is only a safe writable staging root, not a
    // project explicitly selected by the user. Editor startup uses this to avoid
    // persisting project state for the staging workspace.
    bool WorkspaceDirectoryIsFallback = false;
    // The game's content root, where the start mounts Content.gepak when the folder holds one. Empty means the
    // install's content root beside the executable (ApplicationPaths::InstallContentRootFor).
    std::filesystem::path ContentDirectory;
    // Optional override: authoritative asset database file location.
    // When not absolute, interpreted relative to the resolved workspace root.
    std::filesystem::path AssetDatabaseFile = kDefaultAssetDatabaseFile;
    // Optional override: derived asset database cache directory (SQLite, diagnostics, etc.).
    // When not absolute, interpreted relative to the resolved workspace root.
    std::filesystem::path AssetDatabaseCacheDirectory = kDefaultAssetDatabaseCacheDirectory;
    bool EnableEditor = false;
    // Editor: give every scene a file as soon as it exists — name a new scene on
    // creation, and prompt once to save an untitled scene — so auto-save has a
    // target. Set by hosts whose only durable storage is the project tree
    // (browser storage); desktop keeps the frictionless untitled scene.
    bool PersistScenesEagerly = false;
    // Editor: a boot with no explicit project reopens the last project from
    // preferences (subject to the user's own startup preference). A host that
    // cannot open a project during its first frames sets this false and boots
    // to the project picker instead.
    bool AutoOpenLastProjectOnBoot = true;
    // Editor: the first frame on which a deferred startup scene may open. A host
    // whose project storage mounts asynchronously during boot sets this past
    // the frame that mount lands on; desktop storage is ready from frame 1.
    uint32_t StartupSceneOpenFrame = 1;
    // No window, render device, audio device or input device: the main loop pumps
    // no window events and polls no gamepad, the engine opens no audio device, and
    // a fixed frame rate (SetFixedFrameRate) holds each frame to wall-clock time
    // unless HeadlessUnpaced is set. For dedicated servers and
    // simulation runs; the host brings up no window or device of its own either.
    bool Headless = false;
    // Under Headless with a fixed frame rate: the frame does not wait for wall-clock
    // time, so the fixed steps run as fast as the CPU allows. Each frame still
    // advances by the fixed step. Ignored without Headless.
    bool HeadlessUnpaced = false;
    // Where the engine's audio goes (Audio/AudioTypes.h). Value-initialized to
    // AudioOutput::Silent, which mixes with no output device; an application that
    // plays sound sets AudioOutput::Device. Ignored under Headless, which opens no audio.
    Audio::AudioOutput AudioOutput{};
    // Set only by the scripting ABI's bootstrap (DllBootstrap::EnsureEngineInitialized),
    // which initializes an engine for a host that has no frame loop of its own (a
    // `dotnet test` process): the caller is the only thread that drives the engine,
    // nothing ever pumps the main-thread queue, and an export that asks for the main
    // thread answers yes on every thread. No native host sets it.
    bool StandaloneHosted = false;
};

/**
 * @brief Base application class
 */
class Application {
public:
    /**
     * @brief Singleton accessor for the running application.
     *
     * The base Application sets this in its constructor and clears it in
     * the destructor. Returns nullptr if no application has been
     * constructed (e.g., during unit tests that don't instantiate one).
     *
     * Use sparingly — most subsystems should receive what they need
     * through their own initialization rather than reaching for the
     * global. This exists mainly so editor UI can read shared frame
     * timing (FPS) without duplicating the computation per panel.
     */
    // Defined out-of-line (Application.cpp) so consumers across the
    // Engine.dll boundary don't inline a direct read of the s_Instance DATA
    // symbol — DATA imports require dllimport on the declaration, while
    // function calls are auto-importable on MSVC.
    static Application* Get();

public:
    Application(const ApplicationConfig& config);
    virtual ~Application();

    /**
     * @brief Initialize the application
     */
    virtual bool Initialize();

    /**
     * @brief Run the main application loop
     */
    int Run();

    /**
     * @brief Advance the application by exactly one frame.
     *
     * The frame PollEventsAndTick() runs: timing, input, Update(), engine
     * update, Render(), pacing. Returns false once exit has been requested,
     * so tests can call it directly without owning a loop. Native refresh
     * callbacks call it while the OS holds the event pump.
     */
    bool Tick();

    /**
     * @brief One frame-driver step: pump window events, then Tick() unless a
     * native refresh inside the pump already ran this step's frame.
     *
     * RunPlatformLoop() repeats it; the browser's requestAnimationFrame
     * callback calls it once per callback. Returns false once exit has been
     * requested.
     */
    bool PollEventsAndTick();

    /**
     * @brief Shutdown the application
     */
    virtual void Shutdown();

    /**
     * @brief Get application configuration
     */
    const ApplicationConfig& GetConfig() const { return m_Config; }

    /**
     * @brief Check if application should exit
     */
    bool ShouldExit() const { return m_ShouldExit; }

    /**
     * @brief Request application exit. Safe from any thread.
     *
     * The frame in progress completes; the loop stops before the next frame starts.
     */
    void RequestExit() { m_ShouldExit = true; }

    /**
     * @brief Request the running game to end, on the main thread outside a job.
     *
     * A standalone application finishes its current frame and exits with exitCode.
     * A host can override this to end its game session without closing the host.
     */
    virtual void RequestGameExit(int exitCode);

    /// The process exit code when the application cannot start (a failed Initialize).
    static constexpr int kInitializeFailedExitCode = -1;

    /**
     * @brief Set process exit code returned by Run()
     */
    void SetExitCode(int code) { m_ExitCode = code; }
    int GetExitCode() const { return m_ExitCode; }

    /**
     * @brief Get delta time for current frame
     */
    float64 GetDeltaTime() const { return m_DeltaTime; }

    /**
     * @brief Force the main loop to advance by a fixed delta each rendered frame.
     *
     * This is intended for offline/movie rendering where simulation time should
     * match the output video frame rate instead of wall-clock performance. A
     * headless application (ApplicationConfig::Headless) also waits out each
     * frame, so its fixed steps run in real time, unless
     * ApplicationConfig::HeadlessUnpaced is set.
     */
    void SetFixedFrameRate(double fps);
    void ClearFixedFrameRate();
    bool IsFixedFrameRateEnabled() const { return m_FixedDeltaTime > 0.0; }
    double GetFixedFrameRate() const { return m_FixedDeltaTime > 0.0 ? (1.0 / m_FixedDeltaTime) : 0.0; }

    /// @brief Hold each frame to at most `fps` with the GE_FRAME_CAP wait; 0 removes the cap. Main thread only.
    /// When GE_FRAME_CAP or a paced headless fixed frame rate also holds the frame, the lower rate applies.
    void SetFrameRateCap(double fps);
    double GetFrameRateCap() const { return m_FrameRateCap; }

    // Coarse per-frame phase timings (CPU), captured once per frame from the main loop.
    struct FramePhaseTimings
    {
        double PollEventsMs = 0.0;
        double InputMs = 0.0;
        double AppUpdateMs = 0.0;
        double EngineUpdateMs = 0.0;
        double RenderMs = 0.0;
        double SleepMs = 0.0; // only when frame cap is enabled
    };
    const FramePhaseTimings& GetLastFramePhaseTimings() const { return m_LastFramePhases; }

    /**
     * @brief Get total running time
     */
    float64 GetTotalTime() const { return m_TotalTime; }

    /**
     * @brief Get current frame count
     */
    uint64 GetFrameCount() const { return m_FrameCount; }

    /**
     * @brief Current frames-per-second computed as a sliding 250 ms
     * frame-interval window. Spike-resistant: a single slow frame doesn't
     * sticky-drag the displayed value — the timestamp simply ages out of
     * the window within 250 ms and the estimate recovers as fast frames return.
     *
     * Use this for any user-facing FPS display so all in-editor counters
     * agree. Don't compute FPS as 1/dt for a UI — one slow frame ruins
     * the next averaging window.
     */
    float GetFps() const { return m_CurrentFps; }

    /**
     * @brief Frame time over the same 250 ms window as GetFps(), in
     * milliseconds. Reports the WORST single-frame ms in the window so
     * spikes remain visible (mean ms hides them).
     */
    float GetFrameMsWorst() const { return m_FrameMsWorst; }

    /**
     * @brief Mean frame time over the same 250 ms window, in ms.
     */
    float GetFrameMsMean() const { return m_FrameMsMean; }

	    /**
	     * @brief Access the shared high-level InputSystem, if present.
	     *
	     * The base Application owns a single InputSystem instance that can be
	     * configured by derived applications (e.g., Editor, games) and is
	     * updated once per frame from the main loop before Update/Engine::Update.
	     */
	    Input::InputSystem* GetInputSystem() const { return m_InputSystem.get(); }

protected:
    /**
     * @brief Called once per frame for updates
     */
    virtual void Update(float64 deltaTime) { (void)deltaTime; }

    /**
     * @brief Called once per frame for rendering
     */
    virtual void Render() {}

    /**
     * @brief Called when application is being shut down
     */
    virtual void OnShutdown() {}

    /**
     * @brief Drive Tick() until exit is requested.
     *
     * The default implementation is the blocking desktop loop. A platform
     * whose environment owns the frame cadence (the browser: Run() must
     * return while requestAnimationFrame keeps calling Tick()) overrides
     * this to register the callback and return immediately.
     */
    virtual void RunPlatformLoop();

    /**
     * @brief The window input chain a gamepad's state and button edges enter.
     *
     * A gamepad is not typed into a window the way a keyboard is — the platform
     * reports it as state belonging to the process — so the application that
     * owns the windows names the chain that receives it. The base answers with
     * the chain an application with one window and no play surface has: its own
     * InputSystem, as the last and only stage.
     */
    virtual const WindowInputRouterConfig& GamepadInputChain() const { return m_ApplicationInputChain; }

private:
    /**
     * @brief Read the gamepads once and route what changed through the chain.
     */
    void RouteGamepadPoll();

    /**
     * @brief Update timing information
     */
    void UpdateTiming();

	private:
	    ApplicationConfig m_Config;
	    bool m_Initialized;
	    bool m_Ticking = false;
	    // Set from any thread (a debug-port request, a window close); read at the frame boundary.
	    std::atomic<bool> m_ShouldExit;
    int m_ExitCode = 0;
	    
	    // Timing
	    TimePoint m_StartTime;
	    TimePoint m_LastFrameTime;
	    float64 m_DeltaTime;
	    float64 m_TotalTime;
	    uint64 m_FrameCount;
        float64 m_FixedDeltaTime = 0.0;
        float64 m_FrameRateCap = 0.0; // 0: no cap from SetFrameRateCap
        FrameDeadline m_FrameDeadline;

	    // Sliding-window FPS state. Fixed-size ring instead of std::deque to
	    // avoid per-block bookkeeping in Debug builds and per-frame heap
	    // touches in any build. Capacity is sized for ~8000 FPS over a
	    // 250 ms window (above any realistic frame rate). Old entries are
	    // overwritten by the head pointer; aging-out is just a walk from
	    // tail while (now - timestamp) is outside the display window.
	    static constexpr std::size_t kFrameWindowCapacity = 2048;
	    TimePoint   m_FrameTimes[kFrameWindowCapacity]{};
	    float       m_FrameMs[kFrameWindowCapacity]{};
	    std::size_t m_FrameRingHead {0}; // next write position
	    std::size_t m_FrameRingCount {0}; // valid entries in [head - count, head)
	    float       m_CurrentFps    {0.0f};
	    float       m_FrameMsWorst  {0.0f};
	    float       m_FrameMsMean   {0.0f};

        FramePhaseTimings m_LastFramePhases{};

	    // Singleton storage — set by ctor, cleared by dtor. See Application::Get().
	    static Application* s_Instance;

	    // Shared high-level input system (optional, lazily created).
	    std::unique_ptr<Input::InputSystem> m_InputSystem;

	    // The chain GamepadInputChain() answers with unless a derived application
	    // names another: the shared InputSystem and nothing above it.
	    WindowInputRouterConfig m_ApplicationInputChain;

	    // Reads the gamepads once per frame. Null in a headless application.
	    std::unique_ptr<Input::GamepadPoller> m_GamepadPoller;

	    // Holds the previous poll so the buttons that changed since it become
	    // edges, and everything else stays state.
	    std::unique_ptr<Input::GamepadEdgeTracker> m_GamepadEdgeTracker;

    DISALLOW_COPY_AND_ASSIGN(Application);
};

} // namespace GameEngine
