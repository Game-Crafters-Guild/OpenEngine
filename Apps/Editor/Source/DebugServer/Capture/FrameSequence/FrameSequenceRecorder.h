#pragma once

#include "DebugServer/Capture/FrameSequence/FrameSequenceRecording.h"
#include "EditorApplication/EditorApplication.h"
#include "JobSystem/TaskHandle.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine::Rendering
{
class RGReadbackTicket;
struct ViewReadbackResult;
} // namespace GameEngine::Rendering

namespace GameEngine::Rendering::RenderGraph
{
class RGFrame;
}

namespace GameEngine
{

class EditorDebugServer;

// The primary window declares readbacks. The application ends each tick even if no window rendered.
// A fixed recording takes each application tick. A wall-clock recording samples by elapsed time.
class FrameSequenceRecorder
{
  public:
    static void RegisterHandlers(EditorDebugServer& server, EditorApplication& app, bool uiReplay);

    FrameSequenceRecorder(EditorDebugServer& server, EditorApplication& app) : m_Server(server), m_App(app) {}

  private:
    enum class RecordingTarget
    {
        Viewport,
        Window,
    };

    struct EncodeOutcome;
    struct FrameEncodeRequest;
    struct RecordedTexture;

    struct PendingReadback
    {
        uint32_t Index = 0;
        std::shared_ptr<Rendering::RGReadbackTicket> Ticket;
    };

    struct PendingEncode
    {
        uint32_t Index = 0;
        JobSystem::TaskHandle Job;
        std::shared_ptr<EncodeOutcome> Outcome;
    };

    static void EncodeFrame(const FrameEncodeRequest& request, EncodeOutcome& outcome);

    nlohmann::json Start(const nlohmann::json& params);
    nlohmann::json Stop(const std::string& requestId);
    bool MovieCapturing() const;
    void ReleaseFixedStep();
    uint64_t SimulationStep() const;
    std::optional<RecordedTexture> FindRecordedTexture(EditorApplication::EditorWindowContext& window,
                                                       Rendering::RenderGraph::RGFrame& frame) const;
    bool WantsFrame() const;
    void OnFrame(bool primaryRendered);
    void CaptureThisFrame();
    void PollReadbacks();
    void PollEncodes();
    bool WaitForBacklog(std::chrono::steady_clock::time_point deadline);
    void SubmitEncode(const PendingReadback& pending, Rendering::ViewReadbackResult&& readback);
    void Finish();
    double MsSinceStart() const;

    EditorDebugServer& m_Server;
    EditorApplication& m_App;
    std::optional<Editor::FrameSequenceRecording> m_Recording;
    RecordingTarget m_Target = RecordingTarget::Viewport;
    Editor::FrameFileFormat m_Format = Editor::FrameFileFormat::Png;
    // The size of the last frame read back, for the stop reply. frames.csv gives each frame's size.
    uint32_t m_FrameWidth = 0;
    uint32_t m_FrameHeight = 0;
    std::filesystem::path m_Directory;
    std::chrono::steady_clock::time_point m_StartTime;
    std::vector<PendingReadback> m_Readbacks;
    std::vector<PendingEncode> m_Encodes;
    // A pending stop keeps only its own reply, even when a new recording starts.
    std::shared_ptr<nlohmann::json> m_Reply;
    uint32_t m_RecordingSequence = 0;
    bool m_StopRequested = false;
    bool m_UiReplay = false;
    bool m_HoldAnimation = false;
    std::optional<uint64_t> m_StepOrigin;
};

} // namespace GameEngine
