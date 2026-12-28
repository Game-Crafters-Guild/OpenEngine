#include "ECS/SimulationClock.h"

#include "ECS/RateSchedule.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::ECS
{

namespace
{
// The bit of `source` in the pause requests.
constexpr uint8 PauseBit(SimulationClock::PauseSource source)
{
    return static_cast<uint8>(1u << static_cast<uint8>(source));
}
} // namespace

float64 SimulationClock::ComputeGameplayDeltaSeconds(float64 frameDeltaSeconds) const
{
    const float64 sanitizedDelta =
        (std::isfinite(frameDeltaSeconds) && frameDeltaSeconds > 0.0)
            ? std::min(frameDeltaSeconds, kMaxFrameDeltaSeconds)
            : 0.0;
    const float64 scaled = sanitizedDelta * GetRate();
    return std::isfinite(scaled) ? scaled : 0.0;
}

void SimulationClock::Advance(float64 frameDeltaSeconds)
{
    m_FrameSeconds = ComputeGameplayDeltaSeconds(frameDeltaSeconds);
    m_HasAdvanced = true;
    m_AccumulatedSeconds += m_FrameSeconds;
    CountSteps();
}

void SimulationClock::Reset()
{
    m_Tick = 0;
    m_HasAdvanced = false;
    m_AccumulatedSeconds = m_FrameSeconds;
    CountSteps();
}

void SimulationClock::CountSteps()
{
    m_StepInFrame = 0;
    m_StepsThisFrame = AdvanceFixedStepAccumulator(m_AccumulatedSeconds, m_FixedDeltaSeconds, m_MaxStepsPerFrame);
    m_Alpha = Math::Clamp01(static_cast<float32>(m_AccumulatedSeconds / m_FixedDeltaSeconds));
}

void SimulationClock::Restore(uint64 tick)
{
    m_Tick = tick;
    m_StepsThisFrame = 0;
    m_StepInFrame = 0;
}

bool SimulationClock::BeginStep()
{
    if (m_StepInFrame >= m_StepsThisFrame)
        return false;
    ++m_StepInFrame;
    ++m_Tick;
    return true;
}

void SimulationClock::RestartSteps()
{
    m_Tick -= m_StepInFrame;
    m_StepInFrame = 0;
}

bool SimulationClock::SetFixedDeltaSeconds(float64 seconds)
{
    if (!std::isfinite(seconds) || seconds <= 0.0)
    {
        Logger::Log::Error("[ECS] SimulationClock: fixed delta {} s refused; give a finite value above 0", seconds);
        return false;
    }
    m_FixedDeltaSeconds = seconds;
    return true;
}

bool SimulationClock::SetMaxStepsPerFrame(uint32 steps)
{
    if (steps == 0)
    {
        Logger::Log::Error("[ECS] SimulationClock: 0 steps per frame refused; give 1 or more");
        return false;
    }
    m_MaxStepsPerFrame = steps;
    return true;
}

bool SimulationClock::SetTimeScale(float64 scale)
{
    if (!std::isfinite(scale) || scale < 0.0)
    {
        Logger::Log::Error("[ECS] SimulationClock: time scale {} refused; give a finite value of 0 or more", scale);
        return false;
    }
    m_TimeScale = (scale == 0.0) ? 0.0 : scale;
    return true;
}

bool SimulationClock::SetDriftDilation(float64 dilation)
{
    if (!std::isfinite(dilation) || dilation < kMinDriftDilation || dilation > kMaxDriftDilation)
    {
        Logger::Log::Error(
            "[ECS] SimulationClock: drift dilation {} refused; give a finite value in [{}, {}]",
            dilation, kMinDriftDilation, kMaxDriftDilation);
        return false;
    }
    m_DriftDilation = dilation;
    return true;
}

void SimulationClock::Pause(PauseSource source)
{
    m_PauseRequests |= PauseBit(source);
}

void SimulationClock::Resume(PauseSource source)
{
    m_PauseRequests &= static_cast<uint8>(~PauseBit(source));
}

} // namespace GameEngine::ECS
