#pragma once

#include "Core/Application.h"
#include "Engine/Build/GameConfig.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Events/Event.h"
#include "Platform/WindowGeometry.h"
#include "PlayerStartupReadiness.h"
#include "PlayerTextureList.h"
#include "UI/UITextureSpace.h"
#if GE_PLAYER_MOVIE_RECORDER
#include "Video/AsyncVideoRecorder.h"
#include "Video/MovieFrameQueue.h"
#endif

#include <chrono>
#include <deque>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine {

namespace ECS { class World; }
namespace Rendering::RenderGraph { struct RGResourceDesc; }
class PlayerPerfReport;
class RuntimeFrameReadback;
class RuntimeHost;
struct RuntimeHostDesc;
class SceneLoadInstantiated;

class PlayerApplication : public Application
{
public:
    PlayerApplication(const ApplicationConfig& config, const GameConfig& gameConfig,
                      bool tickManagedSystems = false,
#if GE_PLAYER_MOVIE_RECORDER
                      std::optional<Video::VideoWriterOptions> movieOptions = std::nullopt,
#endif
                      uint64_t quitAfterFrames = 0,
                      bool allowRuntimeHdrToggle = false,
                      std::filesystem::path screenshotPath = {}, std::filesystem::path textureListPath = {},
                      bool startUnfocused = false,
                      std::optional<Platform::WindowGeometry> window = std::nullopt,
                      PlayerPerfReport* perfReport = nullptr
#if GE_PLAYER_MOVIE_RECORDER
                      , std::filesystem::path movieErrorPath = {}
#endif
                      );
    ~PlayerApplication() override;

    bool Initialize() override;
    void Shutdown() override;

protected:
    void Update(float64 deltaTime) override;
    void Render() override;
    void OnShutdown() override;

private:
    // Terminal device-loss handling for the Player (no in-app recovery UI): log, run a
    // save-state hook, and request a clean exit. One-shot per process.
    void HandleFatalDeviceLoss();
    bool m_FatalDeviceLossHandled = false;

    // The host's settings from game.config; the window size from the application
    // config, which the movie recorder may have clamped.
    RuntimeHostDesc MakeRuntimeHostDesc() const;
    // Each frame until the startup scene is ready: waits for its reveal, then its spline recipes.
    void FinishStartupResolve(ECS::World& world, float64 deltaTime);
    // Loads the game config's startup scene through the engine's scene loader.
    void LoadStartupScene();
    // The startup scene is in the world: adds the default camera if it has none, and registers
    // the managed system bridge.
    void OnStartupSceneInstantiated(SceneLoadInstantiated& instantiated);
    // The startup scene is revealed: logs the resolve totals and starts its autoplay animators.
    void OnStartupSceneRevealed();
    // The startup scene did not load: the Player exits.
    void OnStartupSceneFailed();
    // The startup line: the time to ready, the failed spline recipes with their reasons, and
    // the recipe wait that ended at its budget.
    void LogStartupSceneReady(ECS::World& world);
    // How many material variants the shipped shader cache's program index served and how many it
    // did not hold (composed and hashed instead), when the cache carries one.
    void LogProgramIndexCounts();
    // One line per memory heap and one per group of live buffers, so that a log shows where the GPU
    // buffers live. Called when the startup scene is ready and at shutdown, before the device goes.
    void LogBufferResidency(std::string_view moment);
    // One line: the models, textures and clips in memory with their bytes, the count of materials, and the bytes of
    // the mesh pools in use and allocated. Called when the startup scene is ready and each time the scene loads that
    // follow it end.
    void LogAssetMemory(std::string_view moment);
    // Once per frame after the start: logs the asset memory in the frame where the scene loader stops loading.
    void LogAssetMemoryWhenSceneLoadsEnd();
    // One line for the last ended app frame and one per pass: the command slots its indirect-count
    // draws reserved, while the tally runs. Called at shutdown, before the device goes.
    void LogIndirectSlots();
    // --texture-list: once the textures are settled, writes the resident texture report to the path.
    void PollTextureList();
    // The host's composite hook: the movie frame and the screenshot read the
    // composited frame back through it.
    void OnFrameComposited(RuntimeFrameReadback& readback);
    void DeclareScreenshot(RuntimeFrameReadback& readback);
    // Writes the PNG once the screenshot readback lands, then requests exit.
    void PollScreenshot();
    void RegisterManagedSystemBridge();
    void PollRuntimeDisplayControls();
    void ApplyPointerLock();
    bool ToggleRuntimeHdrOutput();
    bool ApplyRuntimeHdrOutput(Rendering::HdrOutputMode mode);
#if GE_PLAYER_MOVIE_RECORDER
    void DeclareMovieFrame(RuntimeFrameReadback& readback);
    // Drains the readbacks that resolved and finishes the file. Call with the device idle.
    void FinishMovieCapture();
    void PollMovieFrames();
    Video::SubmitResult TrySubmitMovieFrame(Video::OwnedVideoFrame& frame);
    // The recorder's raw terminal failure text, or "encoder stopped" when none exists.
    std::string MovieEncoderRawFailureReason();
    // Records the first failure cause and writes it to --movie-error-file; later failures do not overwrite it.
    void RecordMovieFailure(std::string reason);
    // Records the first failure cause, stops capture, and ends the run with a non-zero exit code.
    void FailMovieCapture(std::string reason);
    // Capture always records at the source's extent. A requested --movie-width/
    // --movie-height that differs ends the run with an actionable error instead of
    // resampling an already-dithered frame. False means the capture is refused.
    bool AcceptMovieSourceExtent(const Rendering::RenderGraph::RGResourceDesc& sourceDesc);
    bool EnsureMovieRecorder(uint32_t width, uint32_t height);
    bool DelayMovieCaptureFrame();
    void StartMovieAudioCapture();
    void StopMovieAudioCapture();
    void AppendMovieAudio(const float* samples, uint32_t frameCount, uint32_t channels, uint32_t sampleRate);
    void EnqueueMovieAudio(const std::shared_ptr<Video::AsyncVideoRecorder>& recorder, Video::OwnedAudioSamples&& audio);
    void ClearPendingMovieAudio();
#endif

    GameConfig m_GameConfig;
    PlayerPerfReport* m_PerfReport;
    // True when C# GameSystems must tick each frame (NativeAOT library staged, or
    // CoreCLR with a loadable script assembly). See PlayerNeedsManagedSystemBridge.
    bool m_TickManagedSystems = false;
    Rendering::HdrOutputMode m_RuntimeHdrRequestedMode = Rendering::HdrOutputMode::Auto;
    Rendering::HdrSwapchainBitDepth m_RuntimeHdrBitDepth = Rendering::HdrSwapchainBitDepth::Bit10;
    bool m_AllowRuntimeHdrToggle = false;
    // --quit-after: the run exits once this many frames have run; 0 runs until asked to
    // quit. A movie capture counts written movie frames instead (m_MovieFrameLimit).
    uint64_t m_QuitAfterFrames = 0;
    // --start-unfocused: the window shows without activation.
    bool m_StartUnfocused = false;
    // --window: the window's position at creation when HasPosition is set. Its size is in the
    // application config, which the movie recorder may have clamped.
    std::optional<Platform::WindowGeometry> m_WindowGeometry;
#if GE_PLAYER_MOVIE_RECORDER
    std::optional<Video::VideoWriterOptions> m_MovieOptions;
    std::filesystem::path m_MovieErrorPath;
    std::string m_MovieFailureReason;
    std::shared_ptr<Video::AsyncVideoRecorder> m_MovieRecorder;
    // Movie-frame readback tickets. The RenderGraph path captures the final
    // rendered output and drains these in order before submitting to the encoder.
    // Each entry carries the space its declaring pass produced, so the drain
    // converts under a stated space instead of one read off the readback format.
    struct MovieReadback
    {
        std::shared_ptr<Rendering::RGReadbackTicket> Ticket;
        UI::UITextureSpace Space; // no default: the declaration states it
    };
    std::deque<MovieReadback> m_MovieReadbacks;
    // A frame the encoder couldn't accept yet (queue full); resubmitted next poll
    // before draining new readbacks so frame order is preserved.
    std::optional<Video::OwnedVideoFrame> m_PendingMovieEncodeFrame;
    uint64_t m_MovieFrameLimit = 0;
    // Frames declared, dropped and written; says when the recording ends.
    Video::MovieFrameQueue m_MovieFrames{0, 0};
    uint32_t m_MovieWarmupFramesRemaining = 0;
    bool m_MovieAudioCaptureArmed = false;
#endif

    // --screenshot: read back the pipeline FinalColor once (after a short warmup so
    // shaders are compiled and the C++ OnStart spawn has run), write a PNG, and exit.
    // An unattended way to see what the shipped Player renders.
    std::filesystem::path m_ScreenshotPath;
    // The startup load's Revealed, Failed and Cancelled handlers.
    std::vector<EventSubscription> m_StartupLoadSubscriptions;
    // The startup load was revealed or cancelled. A failed one does not set it, because it ends the Player.
    bool m_StartupLoadEnded = false;
    // The scene loader was loading in the last frame after the start (LogAssetMemoryWhenSceneLoadsEnd).
    bool m_SceneLoadRunning = false;
    // Pending from the startup scene's load until the start has ended: the startup load has ended, the game replaces
    // no scene, and the spline recipes are settled. The startup line, --screenshot, --texture-list and --perf-report
    // wait for it.
    PlayerStartupReadiness m_StartupScene;
    bool m_ScreenshotWritten = false;
    uint32_t m_ScreenshotWarmupFrames = 0;
    std::shared_ptr<Rendering::RGReadbackTicket> m_ScreenshotTicket;
    // The pipeline's stamp for the pixels m_ScreenshotTicket is copying, taken at
    // declaration: the ticket can resolve frames later, and a mode flip in between
    // must not retroactively change what the captured bytes are claimed to be.
    // Engaged exactly while m_ScreenshotTicket is.
    std::optional<UI::UITextureSpace> m_ScreenshotSpace;
    // --texture-list: the resident texture report. The wait starts when the startup scene is ready.
    PlayerTextureList m_TextureList;
#if GE_PLAYER_MOVIE_RECORDER
    std::mutex m_MovieRecorderMutex;
    uint32_t m_MovieAudioChannels = 0;
    uint32_t m_MovieAudioSampleRate = 0;
    // Audio the encoder couldn't accept yet (queue full); drained in order on the
    // next audio callback before new samples, so backpressure buffers rather than
    // dropping. Guarded by its own mutex (touched on the audio-capture thread).
    std::deque<Video::OwnedAudioSamples> m_PendingMovieAudio;
    size_t m_PendingMovieAudioBytes = 0;
    std::mutex m_MovieAudioBufferMutex;
    std::vector<uint8_t> m_LastMovieFramePixels;
    uint32_t m_LastMovieFrameWidth = 0;
    uint32_t m_LastMovieFrameHeight = 0;
    uint32_t m_LastMovieFrameStrideBytes = 0;
    Video::VideoPixelFormat m_LastMovieFrameFormat = Video::VideoPixelFormat::RGBA8;
#endif
    // The window, the render device, the pipeline, the scene and the frame.
    std::unique_ptr<RuntimeHost> m_Host;
    float m_LastRenderDeltaTime = 1.0f / 60.0f;
};

} // namespace GameEngine
