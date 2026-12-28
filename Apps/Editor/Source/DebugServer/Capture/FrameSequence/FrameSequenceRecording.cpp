#include "DebugServer/Capture/FrameSequence/FrameSequenceRecording.h"

#include "Types/FormatNumber.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>

namespace GameEngine::Editor
{

FrameSequenceRecording::FrameSequenceRecording(uint32_t maxFrames, FrameFileFormat format, double frameRate,
                                               bool fixedStep)
    : m_MaxFrames(maxFrames), m_Format(format), m_FixedStep(fixedStep),
      m_FrameIntervalMs(frameRate > 0.0 ? 1000.0 / frameRate : 0.0)
{
    m_Frames.reserve(std::min(maxFrames, kFrameRecordingDefaultMaxFrames));
}

bool FrameSequenceRecording::WantsFrame(uint64_t simulationStep) const
{
    return IsCapturing() && (!m_FixedStep || simulationStep > TicksTaken());
}

void FrameSequenceRecording::Tick(uint64_t simulationStep, bool primaryRendered, FunctionRef<void()> collect,
                                  FunctionRef<void()> capture, FunctionRef<bool()> waitForBacklog)
{
    collect();
    const auto wantsFrame = [&] { return primaryRendered && WantsFrame(simulationStep); };
    while (m_FixedStep && wantsFrame() && !HasFreeSlot())
    {
        if (!waitForBacklog())
        {
            m_Error = std::format("Simulation step {} waited {} s for a free slot with {} readbacks and {} encodes in "
                                  "flight. The recording ended at step {}.",
                                  simulationStep, kFrameRecordingBacklogTimeout.count(), m_ReadbacksInFlight,
                                  m_EncodesInFlight, TicksTaken());
            Stop();
            return;
        }
        collect();
    }
    if (wantsFrame())
        capture();
    OnMissingTarget(simulationStep);
}

bool FrameSequenceRecording::HasFreeSlot() const
{
    return m_ReadbacksInFlight < kFrameRecordingMaxReadbacks && m_EncodesInFlight < kFrameRecordingMaxEncodes;
}

void FrameSequenceRecording::OnMissingTarget(uint64_t simulationStep)
{
    if (!m_FixedStep || !IsCapturing() || simulationStep <= TicksTaken())
        return;
    const auto missing = static_cast<uint32_t>(std::min<uint64_t>(simulationStep, m_MaxFrames)) - TicksTaken();
    m_Missing += missing;
    m_Dropped += missing;
}

std::optional<uint32_t> FrameSequenceRecording::OnFramePresented(uint64_t renderFrameIndex, double msSinceStart,
                                                                 uint64_t simulationStep, double animationSeconds)
{
    if (m_FixedStep)
    {
        if (simulationStep <= TicksTaken())
            return std::nullopt;
        OnMissingTarget(simulationStep - 1);
    }
    if (!IsCapturing())
        return std::nullopt;
    ++m_Presented;
    if (!m_FirstPresentedMs)
        m_FirstPresentedMs = msSinceStart;
    m_LastPresentedMs = msSinceStart;
    if (!m_FixedStep && m_FrameIntervalMs > 0.0)
    {
        if (msSinceStart < m_NextTickMs)
        {
            ++m_Skipped;
            return std::nullopt;
        }
        // The next tick follows this frame's time, so a late frame never makes the next ones bunch up.
        m_NextTickMs = (std::floor(msSinceStart / m_FrameIntervalMs) + 1.0) * m_FrameIntervalMs;
    }
    if (!HasFreeSlot())
    {
        ++m_Dropped;
        return std::nullopt;
    }
    ++m_ReadbacksInFlight;
    m_Frames.push_back(CapturedFrame{.RenderFrameIndex = renderFrameIndex,
                                     .MsSinceStart = msSinceStart,
                                     .SimulationStep = simulationStep,
                                     .AnimationSeconds = animationSeconds});
    return static_cast<uint32_t>(m_Frames.size() - 1);
}

void FrameSequenceRecording::OnReadbackFinished(uint32_t index, uint32_t width, uint32_t height)
{
    m_Frames[index].Width = width;
    m_Frames[index].Height = height;
    m_Frames[index].State = FrameState::Encoding;
    --m_ReadbacksInFlight;
    ++m_EncodesInFlight;
}

void FrameSequenceRecording::OnReadbackLost(uint32_t index)
{
    m_Frames[index].State = FrameState::Lost;
    --m_ReadbacksInFlight;
    ++m_Dropped;
}

void FrameSequenceRecording::OnFrameWritten(uint32_t index, double encodeMs)
{
    m_Frames[index].State = FrameState::Written;
    --m_EncodesInFlight;
    ++m_Written;
    m_EncodeMsTotal += encodeMs;
    m_EncodeMsMax = std::max(m_EncodeMsMax, encodeMs);
}

void FrameSequenceRecording::OnFrameWriteFailed(uint32_t index)
{
    m_Frames[index].State = FrameState::Failed;
    --m_EncodesInFlight;
    ++m_Failed;
}

void FrameSequenceRecording::Stop()
{
    m_Stopped = true;
}

bool FrameSequenceRecording::IsCapturing() const
{
    // The cap counts the frames the clock takes, dropped ones included, so maxFrames / frameRate
    // is the recording's length and a recording that drops still ends on time.
    return !m_Stopped && TicksTaken() < m_MaxFrames;
}

bool FrameSequenceRecording::IsDrained() const
{
    return m_ReadbacksInFlight == 0 && m_EncodesInFlight == 0;
}

bool FrameSequenceRecording::TakeDropNoticeDue(double msNow)
{
    if (m_Dropped == m_DroppedAtLastNotice)
        return false;
    if (m_LastNoticeMs && msNow - *m_LastNoticeMs < kFrameRecordingDropNoticeIntervalMs)
        return false;
    m_LastNoticeMs = msNow;
    m_DroppedAtLastNotice = m_Dropped;
    return true;
}

double FrameSequenceRecording::PresentCapFps() const
{
    if (!IsCapturing() || m_FrameIntervalMs <= 0.0)
        return 0.0;
    const double presentsPerTick = m_FixedStep ? 1.0 : kFrameRecordingPresentsPerTick;
    return presentsPerTick * 1000.0 / m_FrameIntervalMs;
}

FrameSequenceRecording::Summary FrameSequenceRecording::GetSummary() const
{
    Summary summary;
    summary.Presented = m_Presented;
    summary.Written = m_Written;
    summary.Skipped = m_Skipped;
    summary.Dropped = m_Dropped;
    summary.Failed = m_Failed;
    summary.DurationMs = m_LastPresentedMs;
    const double presentedSpanMs = m_FirstPresentedMs ? m_LastPresentedMs - *m_FirstPresentedMs : 0.0;
    summary.PresentedFps = presentedSpanMs > 0.0 ? (m_Presented - 1) * 1000.0 / presentedSpanMs : 0.0;
    summary.EncodeMsMean = m_Written > 0 ? m_EncodeMsTotal / m_Written : 0.0;
    summary.EncodeMsMax = m_EncodeMsMax;
    return summary;
}

std::string FrameSequenceRecording::BuildListing() const
{
    constexpr int kMsDecimals = 3;
    constexpr int kSecondsDecimals = 9;
    std::string listing = "index,renderFrame,msSinceStart,deltaMs,width,height,file";
    if (m_FixedStep)
        listing += ",simulationStep,animationSeconds";
    listing += '\n';
    std::optional<double> previousMs;
    for (uint32_t index = 0; index < m_Frames.size(); ++index)
    {
        const CapturedFrame& frame = m_Frames[index];
        if (frame.State != FrameState::Written)
            continue;
        const double deltaMs = previousMs ? frame.MsSinceStart - *previousMs : 0.0;
        previousMs = frame.MsSinceStart;
        listing += std::to_string(index) + ',' + std::to_string(frame.RenderFrameIndex) + ',' +
                   FormatFixed(frame.MsSinceStart, kMsDecimals) + ',' + FormatFixed(deltaMs, kMsDecimals) + ',' +
                   std::to_string(frame.Width) + ',' + std::to_string(frame.Height) + ',' + FrameFileName(index);
        if (m_FixedStep)
            std::format_to(std::back_inserter(listing), ",{},{}", frame.SimulationStep,
                           FormatFixed(frame.AnimationSeconds, kSecondsDecimals));
        listing += '\n';
    }
    return listing;
}

bool FrameSequenceRecording::WriteListing(FunctionRef<bool(const std::string&)> write) const
{
    return m_Error.empty() && write(BuildListing());
}

std::string FrameSequenceRecording::FrameFileName(uint32_t index) const
{
    return std::format("frame_{:06}.{}", index, m_Format == FrameFileFormat::Raw ? "rgba" : "png");
}

} // namespace GameEngine::Editor
