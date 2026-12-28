#include "DebugServer/Capture/FrameSequence/FrameSequenceRecorder.h"

#include "Core/Engine.h"
#include "Core/Time.h"
#include "DebugServer/Capture/ScreenshotUtils.h"
#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "Diagnostics/MainThreadHangWatchdog.h"
#include "Editor/CaptureOutputDirectory.h"
#include "EditorApplication/EditorApplication.h"
#include "Engine/Rendering/RenderDeviceContext.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "GameView/GameViewController.h"
#include "Image/Encode.h"
#include "Logger/Logger.h"
#include "Platform/Thread.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Passes/SRGBEncodePass.h"
#include "Rendering/Passes/TemporalDither.h"
#include "SceneView/SceneViewController.h"
#include "UI/UITextureSpace.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine
{

namespace
{

using json = nlohmann::json;

// Longest recording a request may ask for: ten minutes at 60 fps.
constexpr uint32_t kMaxFramesLimit = 36000;
constexpr double kMaxFrameRate = 240.0;
// Polls a stop request waits for the frames in flight to finish writing.
constexpr int kStopPollBudget = 30000;
constexpr const char* kListingFileName = "frames.csv";
// Pause between two looks at the encode jobs. TaskHandle::Wait has no time limit, and a write to
// a lost drive may never end.
constexpr std::chrono::milliseconds kBacklogPollInterval{1};

// The format the encode pass writes and the readback returns: the bytes of a frame file.
constexpr Rendering::TextureFormat kRecordedFormat = Rendering::TextureFormat::RGBA8_UNORM;

// Writes the RGBA8 bytes as they are, with no header.
bool WriteRawFile(const std::filesystem::path& path, const std::vector<uint8_t>& rgba8)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(rgba8.data()), static_cast<std::streamsize>(rgba8.size()));
    return static_cast<bool>(file);
}

// Declares the screen's encode pass from the recorded texture into an RGBA8 transient, so the GPU
// applies the transfer curve, the deband and the dither, and the readback copies 4 bytes per pixel.
// The quantizer is the shared transfer decision, so a frame file matches the screen and the movie.
std::optional<Rendering::RenderGraph::RGTexture> DeclareEncodedFrame(Rendering::RenderGraph::RGFrame& frame,
                                                                     Rendering::RenderGraph::RGTexture source,
                                                                     UI::UITextureSpace sourceSpace,
                                                                     Rendering::TextureFormat presentedFormat,
                                                                     uint32_t frameOrdinal)
{
    namespace Passes = Rendering::Passes;
    const auto& sourceDesc = frame.Graph().ResourceDesc(source.Id);
    Rendering::TextureDesc desc{};
    desc.width = std::max(1u, sourceDesc.Width);
    desc.height = std::max(1u, sourceDesc.Height);
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(kRecordedFormat);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::RenderTarget) |
                 static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource);
    desc.debugName = "FrameRecording.EncodedRGBA8";
    const auto encoded = frame.CreateTexture(desc.debugName, desc);
    if (!encoded.IsValid())
        return std::nullopt;

    const bool sourceIsEncoded = UI::IsEncodedAtRest(sourceSpace);
    const Passes::FinalizeParams params{
        .InputSpace = sourceIsEncoded ? Passes::FinalizeInputSpace::EncodedSrgb : Passes::FinalizeInputSpace::Linear,
        .Quantizer = Passes::SelectTransferQuantizer(sourceIsEncoded, presentedFormat, kRecordedFormat),
        .VolumeDebandThresholdLsb = Passes::GetBackbufferOutputDebandThresholdLsb(),
        .DitherPhase = Passes::MovieDitherPhase(frameOrdinal)};
    if (!Passes::AddSRGBEncodePassRG(frame, source, encoded, params, "FrameRecording.Encode").IsValid())
        return std::nullopt;
    return encoded;
}

} // namespace

// Written by the encode job before it completes; read on the main thread after IsDone.
struct FrameSequenceRecorder::EncodeOutcome
{
    bool Written = false;
    double EncodeMs = 0.0;
};

struct FrameSequenceRecorder::FrameEncodeRequest
{
    Rendering::ViewReadbackResult Readback;
    std::filesystem::path Path;
    Editor::FrameFileFormat Format = Editor::FrameFileFormat::Png;
};

// The texture one recorded frame reads back, and the space its bytes hold.
struct FrameSequenceRecorder::RecordedTexture
{
    Rendering::RenderGraph::RGTexture Texture{};
    UI::UITextureSpace Space = UI::UITextureSpace::DisplayLinearSdr();
};

void FrameSequenceRecorder::RegisterHandlers(EditorDebugServer& server, EditorApplication& app, bool uiReplay)
{
    auto recorder = std::make_shared<FrameSequenceRecorder>(server, app);
    recorder->m_UiReplay = uiReplay;
    // Hold the animation clock from launch so shader compilation and scene loading cannot shift the first gust.
    const char* hold = std::getenv("GE_HOLD_CAPTURE_CLOCK");
    recorder->m_HoldAnimation = !uiReplay && hold && std::string_view(hold) == "1";
    if (recorder->m_HoldAnimation)
        Time::SetDeterministicStep(0.0f);
    server.RegisterHandler("start_frame_recording", [recorder](const EditorDebugServer::RequestContext& request)
                           { return recorder->Start(request.params); });
    server.RegisterHandler("stop_frame_recording", [recorder](const EditorDebugServer::RequestContext& request)
                           { return recorder->Stop(request.id); });
    server.SetPrimaryFrameCallbacks([recorder] { return recorder->WantsFrame(); },
                                    [recorder](bool rendered) { recorder->OnFrame(rendered); });
}

// Runs on a job worker: writes one encoded RGBA8 readback as PNG or raw bytes.
void FrameSequenceRecorder::EncodeFrame(const FrameEncodeRequest& request, EncodeOutcome& outcome)
{
    const auto begin = std::chrono::steady_clock::now();
    const auto& readback = request.Readback;
    if (readback.format != kRecordedFormat)
        return; // a readback in another format has no valid frame file; it counts as failed
    outcome.Written = request.Format == Editor::FrameFileFormat::Raw
                          ? WriteRawFile(request.Path, readback.pixels)
                          : Image::WritePngFile(request.Path, readback.pixels, readback.width, readback.height);
    outcome.EncodeMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
}

json FrameSequenceRecorder::Start(const json& params)
{
    if (m_Recording)
        return Editor::RefuseRequest("A frame recording is running or still writing its frames. Call stop_frame_recording and wait for its reply.");

    const std::string target = params.value("target", std::string("viewport"));
    if (target != "viewport" && target != "window")
        return Editor::RefuseRequest("Unknown target '" + target + "'. Use 'viewport' or 'window'.");

    const std::string format = params.value("format", std::string("png"));
    if (format != "png" && format != "raw")
        return Editor::RefuseRequest("Unknown format '" + format + "'. Use 'png' or 'raw'.");

    uint32_t maxFrames = Editor::kFrameRecordingDefaultMaxFrames;
    if (const auto it = params.find("maxFrames"); it != params.end())
    {
        if (!it->is_number_integer() || it->get<int64_t>() < 1 || it->get<int64_t>() > kMaxFramesLimit)
            return Editor::RefuseRequest("maxFrames must be an integer from 1 to " +
                                         std::to_string(kMaxFramesLimit) + ".");
        maxFrames = it->get<uint32_t>();
    }

    double frameRate = Editor::kFrameRecordingDefaultFrameRate;
    if (const auto it = params.find("frameRate"); it != params.end())
    {
        if (!it->is_number() || it->get<double>() < 0.0 || it->get<double>() > kMaxFrameRate)
            return Editor::RefuseRequest("frameRate must be a number from 0 (every presented frame) to " +
                                         std::to_string(static_cast<int>(kMaxFrameRate)) + ".");
        frameRate = it->get<double>();
    }

    if (params.contains("fixedStep") && !params.at("fixedStep").is_boolean())
        return Editor::RefuseRequest("fixedStep must be true or false.");
    const bool fixedStep = params.value("fixedStep", false);
    if (fixedStep && frameRate < 1.0)
        return Editor::RefuseRequest("For fixedStep, set frameRate between 1 and 240.");
    if (fixedStep && (m_UiReplay || m_App.IsFixedFrameRateEnabled() || MovieCapturing()))
        return Editor::RefuseRequest("A replay or movie controls the clock. Stop it before a fixed-step recording.");

    std::filesystem::path directory =
        Editor::CaptureOutputDirectory() / ("frames_" + std::to_string(++m_RecordingSequence));
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error)
        return Editor::RefuseRequest("Cannot create the recording folder " + directory.string() + ": " +
                                     error.message());

    m_Target = target == "window" ? RecordingTarget::Window : RecordingTarget::Viewport;
    m_Directory = std::move(directory);
    m_Format = format == "raw" ? Editor::FrameFileFormat::Raw : Editor::FrameFileFormat::Png;
    m_FrameWidth = 0;
    m_FrameHeight = 0;
    m_Recording.emplace(maxFrames, m_Format, frameRate, fixedStep);
    if (fixedStep)
    {
        // The current frame already has its delta. Start reading on the next application tick.
        m_StepOrigin = m_App.GetFrameCount();
        m_App.SetFixedFrameRate(frameRate);
    }
    m_App.SetFrameRateCap(m_Recording->PresentCapFps());
    m_StartTime = std::chrono::steady_clock::now();
    m_Reply = std::make_shared<json>(nullptr);
    m_StopRequested = false;
    LOG_INFO("Frame recording: started, target={}, format={}, maxFrames={}, frameRate={}, folder={}", target, format,
             maxFrames, frameRate, m_Directory.string());
    return json{{"directory", m_Directory.string()},
                {"target", target},
                {"format", format},
                {"maxFrames", maxFrames},
                {"frameRate", frameRate},
                {"fixedStep", fixedStep}};
}

json FrameSequenceRecorder::Stop(const std::string& requestId)
{
    if (!m_Reply || m_StopRequested)
        return Editor::RefuseRequest("No frame recording is waiting for a stop request. Call start_frame_recording first.");
    m_StopRequested = true;
    if (!m_Recording)
        return std::move(*m_Reply);

    // Update has already advanced this tick. A fixed take includes it, if a slot is free, before releasing the clock.
    if (!m_StepOrigin || SimulationStep() == 0)
    {
        m_Recording->Stop();
        ReleaseFixedStep();
        m_App.SetFrameRateCap(0.0);
    }
    m_Server.EnqueueDeferredResponse(
        requestId, [reply = m_Reply](json& outResult) {
            if (reply->is_null())
                return false;
            outResult = std::move(*reply);
            return true;
        },
        kStopPollBudget);
    return EditorDebugServer::DeferredMarker();
}

bool FrameSequenceRecorder::MovieCapturing() const
{
    return std::ranges::any_of(m_App.m_Windows, [](const auto& window) {
        return window && window->gameView && window->gameView->GetMovieCapture().IsCapturing();
    });
}

void FrameSequenceRecorder::ReleaseFixedStep()
{
    if (!m_StepOrigin)
        return;
    m_StepOrigin.reset();
    if (!MovieCapturing())
        m_App.ClearFixedFrameRate();
    m_App.SetFrameRateCap(0.0);
    Time::SetDeterministicStep(m_HoldAnimation ? std::optional<float>(0.0f) : std::nullopt);
}

uint64_t FrameSequenceRecorder::SimulationStep() const
{
    return m_StepOrigin ? m_App.GetFrameCount() - *m_StepOrigin : 0;
}

bool FrameSequenceRecorder::WantsFrame() const
{
    return m_Recording && m_Recording->WantsFrame(SimulationStep());
}

void FrameSequenceRecorder::OnFrame(bool primaryRendered)
{
    if (!m_Recording)
        return;

    auto collect = [this] {
        PollReadbacks();
        PollEncodes();
    };
    auto capture = [this] { CaptureThisFrame(); };
    const auto deadline = std::chrono::steady_clock::now() + Editor::kFrameRecordingBacklogTimeout;
    auto waitForBacklog = [this, deadline] {
        if (!m_StopRequested)
            return WaitForBacklog(deadline);
        // Another wait would delay the reply of the stop, so the recording ends at the step before.
        m_Recording->Stop();
        return true;
    };
    m_Recording->Tick(SimulationStep(), primaryRendered, collect, capture, waitForBacklog);
    if (m_StepOrigin)
    {
        if (m_StopRequested || MovieCapturing())
            m_Recording->Stop();
        if (!m_Recording->IsCapturing())
            ReleaseFixedStep();
        else if (SimulationStep() == 0)
            Time::SetDeterministicStep(static_cast<float>(1.0 / m_App.GetFixedFrameRate()));
    }
    if (m_Recording->TakeDropNoticeDue(MsSinceStart()))
        LOG_WARNING("Frame recording: {} frames dropped so far (missing view, readback or encode backlog)",
                    m_Recording->GetSummary().Dropped);
    // Work that outlasted the wait may never finish, so the stop reply does not wait for it.
    if (!m_Recording->IsCapturing() && (m_Recording->IsDrained() || !m_Recording->GetError().empty()))
        Finish();
}

void FrameSequenceRecorder::CaptureThisFrame()
{
    auto& window = *m_App.m_Windows[0];
    auto* device = window.renderCtx->GetDevice();
    auto* frame = window.rg2Capture.frame;
    if (!device || !frame || window.rg2Capture.frameIndex != frame->FrameIndex())
        return;
    const auto recorded = FindRecordedTexture(window, *frame);
    if (!recorded)
        return;

    const auto index = m_Recording->OnFramePresented(window.rg2Capture.frameIndex, MsSinceStart(), SimulationStep(),
                                                     Time::GetCumulativeSeconds());
    if (!index)
        return;
    const auto presentedFormat = device->GetWindowTargetSwapchainFormat(window.renderCtx->GetWindowTarget());
    const auto encoded = DeclareEncodedFrame(*frame, recorded->Texture, recorded->Space, presentedFormat, *index);
    auto ticket = encoded ? Rendering::RequestTextureReadbackRG(device, *frame, *encoded, "FrameRecording") : nullptr;
    if (!ticket)
    {
        m_Recording->OnReadbackLost(*index);
        return;
    }
    m_Readbacks.push_back(PendingReadback{*index, std::move(ticket)});
}

// The Scene View's pipeline output (post-processed, overlays included) or the window's
// composite. Nothing when this frame declared neither: the pane is hidden or the view is
// catching up, and the frame is not a presented frame of the target.
std::optional<FrameSequenceRecorder::RecordedTexture> FrameSequenceRecorder::FindRecordedTexture(
    EditorApplication::EditorWindowContext& window, Rendering::RenderGraph::RGFrame& frame) const
{
    if (m_Target == RecordingTarget::Window)
    {
        if (window.rg2Capture.finalLinearId == 0xFFFFFFFFu)
            return std::nullopt;
        RecordedTexture recorded;
        recorded.Texture.Id = window.rg2Capture.finalLinearId;
        recorded.Space = window.rg2Capture.compositeSpace;
        return recorded;
    }

    auto* renderServices = m_App.MainRenderServices();
    const SceneViewController* controller = Editor::ResolveActiveSceneController(window);
    if (!renderServices || !controller || controller->GetViewId() == 0)
        return std::nullopt;
    const auto output = renderServices->GetPipelineOutputRG(frame, controller->GetViewId());
    if (!output.IsValid())
        return std::nullopt;
    return RecordedTexture{output.Out, renderServices->GetPipelineOutputSpaceRG()};
}

void FrameSequenceRecorder::PollReadbacks()
{
    for (size_t slot = 0; slot < m_Readbacks.size();)
    {
        auto& pending = m_Readbacks[slot];
        Rendering::ViewReadbackResult readback;
        if (pending.Ticket->TryGet(readback))
        {
            m_Recording->OnReadbackFinished(pending.Index, readback.width, readback.height);
            SubmitEncode(pending, std::move(readback));
        }
        else if (pending.Ticket->IsConsumed())
        {
            m_Recording->OnReadbackLost(pending.Index);
        }
        else
        {
            ++slot;
            continue;
        }
        m_Readbacks.erase(m_Readbacks.begin() + static_cast<std::ptrdiff_t>(slot));
    }
}

void FrameSequenceRecorder::PollEncodes()
{
    for (size_t slot = 0; slot < m_Encodes.size();)
    {
        auto& pending = m_Encodes[slot];
        if (pending.Job.IsValid() && !pending.Job.IsDone())
        {
            ++slot;
            continue;
        }
        if (pending.Outcome->Written)
            m_Recording->OnFrameWritten(pending.Index, pending.Outcome->EncodeMs);
        else
            m_Recording->OnFrameWriteFailed(pending.Index);
        m_Encodes.erase(m_Encodes.begin() + static_cast<std::ptrdiff_t>(slot));
    }
}

// Blocks until the oldest readback of a full ring is ready, or for one poll interval. False after the deadline.
bool FrameSequenceRecorder::WaitForBacklog(std::chrono::steady_clock::time_point deadline)
{
    const auto remaining = deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero())
        return false;
    Editor::HangWatchdogPhase watchdogPhase("FrameRecording.WaitForBacklog");
    // The frame of each readback in flight is already submitted, so the wait needs no later frame.
    const auto timeoutNs = static_cast<uint64_t>(std::chrono::nanoseconds(remaining).count());
    // The last poll read each finished readback. A finished one that is left cannot be mapped, so the wait sleeps.
    const bool readbackPending = m_Readbacks.size() >= Editor::kFrameRecordingMaxReadbacks &&
                                 !m_Readbacks.front().Ticket->WaitUntilReady(0);
    if (!readbackPending || !m_Readbacks.front().Ticket->WaitUntilReady(timeoutNs))
        Platform::SleepPrecise(kBacklogPollInterval);
    return true;
}

void FrameSequenceRecorder::SubmitEncode(const PendingReadback& pending, Rendering::ViewReadbackResult&& readback)
{
    m_FrameWidth = readback.width;
    m_FrameHeight = readback.height;
    auto outcome = std::make_shared<EncodeOutcome>();
    auto request = std::make_shared<FrameEncodeRequest>(
        FrameEncodeRequest{std::move(readback), m_Directory / m_Recording->FrameFileName(pending.Index), m_Format});
    auto job = EngineCore::GetInstance().GetJobSystem().Submit([request, outcome] { EncodeFrame(*request, *outcome); },
                                                               Editor::kFrameRecordingEncodePriority);
    m_Encodes.push_back(PendingEncode{pending.Index, std::move(job), std::move(outcome)});
}

void FrameSequenceRecorder::Finish()
{
    const auto summary = m_Recording->GetSummary();
    const std::filesystem::path listingPath = m_Directory / kListingFileName;
    const bool listingWritten = m_Recording->WriteListing([&](const std::string& listing) {
        std::ofstream file(listingPath, std::ios::binary);
        file << listing;
        file.close();
        return static_cast<bool>(file);
    });

    const double seconds = summary.DurationMs / 1000.0;
    json reply{{"directory", m_Directory.string()},
               {"listing", listingPath.string()},
               {"listingWritten", listingWritten},
               {"target", m_Target == RecordingTarget::Window ? "window" : "viewport"},
               {"format", m_Format == Editor::FrameFileFormat::Raw ? "raw" : "png"},
               {"width", m_FrameWidth},
               {"height", m_FrameHeight},
               {"fixedStep", m_Recording->IsFixedStep()},
               {"presented", summary.Presented},
               {"written", summary.Written},
               {"skipped", summary.Skipped},
               {"dropped", summary.Dropped},
               {"failed", summary.Failed},
               {"durationMs", summary.DurationMs},
               {"presentedFps", summary.PresentedFps},
               {"writtenFps", seconds > 0.0 ? summary.Written / seconds : 0.0},
               {"encodeMsMean", summary.EncodeMsMean},
               {"encodeMsMax", summary.EncodeMsMax}};
    if (m_Recording->IsFixedStep())
        reply["simulationSteps"] = m_Recording->TicksTaken();
    // A recording that ended early refuses its stop request, so no caller takes it for a whole one.
    if (const std::string& error = m_Recording->GetError(); !error.empty())
    {
        LOG_ERROR("Frame recording: {}", error);
        reply.erase("listing");
        reply = Editor::RefuseRequest(error, std::move(reply));
    }
    LOG_INFO("Frame recording: stopped, {} presented, {} written, {} dropped, {} failed, folder={}",
             summary.Presented, summary.Written, summary.Dropped, summary.Failed, m_Directory.string());
    m_App.SetFrameRateCap(m_Recording->PresentCapFps());
    m_Readbacks.clear();
    m_Encodes.clear();
    m_Recording.reset();
    *m_Reply = std::move(reply);
}

double FrameSequenceRecorder::MsSinceStart() const
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_StartTime).count();
}

} // namespace GameEngine
