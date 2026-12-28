#pragma once

#include "JobSystem/TaskTypes.h"
#include "Types/FunctionRef.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

// Default cap of one recording, in frames the clock takes: 120 s at the default frame rate.
inline constexpr uint32_t kFrameRecordingDefaultMaxFrames = 3600;
// Default rate of the recording's clock. A higher rate gives a smoother sequence and costs
// one GPU encode, one readback and one file write for each frame it adds.
inline constexpr double kFrameRecordingDefaultFrameRate = 30.0;
// Readbacks a recording keeps in flight. The GPU copy of a frame resolves about two
// frames after its declaration, so three keeps up with every presented frame.
inline constexpr uint32_t kFrameRecordingMaxReadbacks = 3;
// Frames a recording keeps queued for the encode jobs. Past this backlog wall time drops the
// frame and fixed time waits, so a slow encode costs frames or time, never memory.
inline constexpr uint32_t kFrameRecordingMaxEncodes = 8;
// Longest wait of one fixed step for a free readback or encode slot. The main thread handles a stop request
// after the wait, and the reply then waits for the frames in flight.
inline constexpr std::chrono::seconds kFrameRecordingBacklogTimeout{20};
// The job priority of a frame's encode. A recording is the user's foreground task, so its
// encodes share the lane of the frame's own jobs; the Background lane runs only when that lane is empty.
inline constexpr JobSystem::JobPriority kFrameRecordingEncodePriority = JobSystem::JobPriority::Normal;
// Presents for each tick of the recording's clock. The frame limiter holds each present to at
// least its interval, so at one present per tick the presents drift behind the clock and miss ticks.
inline constexpr uint32_t kFrameRecordingPresentsPerTick = 2;
// Shortest interval between two drop notices in the log.
inline constexpr double kFrameRecordingDropNoticeIntervalMs = 1000.0;

// How a recording writes each frame. Png compresses on the encode job; Raw writes the
// RGBA8 bytes with no header, row 0 first, which costs disk space instead of encode time.
enum class FrameFileFormat : uint8_t
{
    Png,
    Raw,
};

// The bookkeeping of one frame-sequence recording: which presented frames are read
// back, which are dropped and why, and the listing of the frames written to disk.
// It holds no GPU state and is used from the main thread only.
class FrameSequenceRecording
{
  public:
    struct Summary
    {
        uint32_t Presented = 0; // frames presented between start and the stop or the cap
        uint32_t Written = 0;   // frames on disk, one listing row each
        uint32_t Skipped = 0;   // frames between two ticks of the frame rate's clock
        uint32_t Dropped = 0;   // frames not read back, or whose readback was lost
        uint32_t Failed = 0;    // frames read back whose file write failed
        double DurationMs = 0.0;
        double PresentedFps = 0.0; // from the first presented frame to the last
        double EncodeMsMean = 0.0;
        double EncodeMsMax = 0.0;
    };

    // Wall time samples the first frame at or after each tick, or every frame at rate zero.
    // Fixed time takes every frame and requires a positive rate.
    FrameSequenceRecording(uint32_t maxFrames, FrameFileFormat format, double frameRate, bool fixedStep = false);

    // In fixed mode the application advances once per capture tick.
    bool IsFixedStep() const { return m_FixedStep; }
    uint32_t TicksTaken() const { return m_Presented - m_Skipped + m_Missing; }
    bool WantsFrame(uint64_t simulationStep) const;
    // Collect previous work before admission. A missing primary view still drains the queues.
    // At a full backlog fixed time repeats `waitForBacklog` and `collect` until a slot is free.
    // False from `waitForBacklog` ends the recording with an error. After a Stop in it the step is not taken.
    void Tick(uint64_t simulationStep, bool primaryRendered, FunctionRef<void()> collect, FunctionRef<void()> capture,
              FunctionRef<bool()> waitForBacklog);

    // Account for any elapsed steps through this one that had no primary view.
    void OnMissingTarget(uint64_t simulationStep);

    // One presented frame. Returns the index to read the frame back into, or nothing
    // when the frame is skipped or dropped, or when the recording is stopped or at its frame cap.
    std::optional<uint32_t> OnFramePresented(uint64_t renderFrameIndex, double msSinceStart,
                                             uint64_t simulationStep = 0, double animationSeconds = 0.0);
    // The readback of `index` holds its pixels, `width` by `height`; the frame goes to the encode queue.
    void OnReadbackFinished(uint32_t index, uint32_t width, uint32_t height);
    // The frame that declared the readback of `index` was abandoned. Counts as a drop.
    void OnReadbackLost(uint32_t index);
    void OnFrameWritten(uint32_t index, double encodeMs);
    void OnFrameWriteFailed(uint32_t index);

    // Ends the capture. OnFramePresented returns nothing for each later frame.
    void Stop();
    // True until Stop or until the frame cap is reached.
    bool IsCapturing() const;
    // True when no readback and no encode is in flight.
    bool IsDrained() const;
    // Why the recording ended before its stop and its frame cap. Empty for any other end.
    const std::string& GetError() const { return m_Error; }
    // True at most once per notice interval, when frames dropped since the last notice.
    bool TakeDropNoticeDue(double msNow);
    // Fixed mode presents once per tick. Wall time allows extra presents between samples.
    // Zero removes the cap when stopped or sampling every frame without a fixed rate.
    double PresentCapFps() const;

    Summary GetSummary() const;
    // CSV with a header row and one row per written frame, in capture order:
    // index, render-graph frame index, ms since start, ms since the previous row, width,
    // height, file name. Fixed recordings append the application step and animation clock in seconds.
    std::string BuildListing() const;
    // Passes the listing to `write` and returns its result. After an error it returns false without the call: the
    // drive may not answer, and a write to it would hold the main thread forever.
    bool WriteListing(FunctionRef<bool(const std::string&)> write) const;

    std::string FrameFileName(uint32_t index) const;

  private:
    bool HasFreeSlot() const;

    enum class FrameState : uint8_t
    {
        ReadingBack,
        Encoding,
        Written,
        Lost,
        Failed,
    };

    struct CapturedFrame
    {
        uint64_t RenderFrameIndex = 0;
        double MsSinceStart = 0.0;
        uint64_t SimulationStep = 0;
        double AnimationSeconds = 0.0;
        uint32_t Width = 0;
        uint32_t Height = 0;
        FrameState State = FrameState::ReadingBack;
    };

    uint32_t m_MaxFrames = 0;
    FrameFileFormat m_Format = FrameFileFormat::Png;
    bool m_FixedStep = false;
    double m_FrameIntervalMs = 0.0; // 0: every presented frame
    double m_NextTickMs = 0.0;
    std::vector<CapturedFrame> m_Frames;
    uint32_t m_Presented = 0;
    uint32_t m_Skipped = 0;
    uint32_t m_Missing = 0;
    uint32_t m_Dropped = 0;
    uint32_t m_ReadbacksInFlight = 0;
    uint32_t m_EncodesInFlight = 0;
    uint32_t m_Written = 0;
    uint32_t m_Failed = 0;
    std::optional<double> m_FirstPresentedMs;
    double m_LastPresentedMs = 0.0;
    double m_EncodeMsTotal = 0.0;
    double m_EncodeMsMax = 0.0;
    uint32_t m_DroppedAtLastNotice = 0;
    std::optional<double> m_LastNoticeMs;
    bool m_Stopped = false;
    std::string m_Error;
};

} // namespace GameEngine::Editor
