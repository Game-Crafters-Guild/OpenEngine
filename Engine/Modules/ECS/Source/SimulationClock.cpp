#include "ECS/SimulationClock.h"

#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::ECS
{

namespace
{
// A frame delta in float, such as 3.0f / 60.0f, can be a little less than a whole
// number of steps. Time within this part of a step still counts as the full step.
constexpr float64 kStepTolerance = 1.0e-5;

// The bit of `source` in the pause requests.
constexpr uint8 PauseBit(SimulationClock::PauseSource source)
{
    return static_cast<uint8>(1u << static_cast<uint8>(source));
}
} // namespace

float64 SimulationClock::ComputeGameplayDeltaSeconds(float64 frameDeltaSeconds) const
{
    const float64 scale = IsPaused() ? 0.0 : m_TimeScale;
    return std::clamp(frameDeltaSeconds, 0.0, kMaxFrameDeltaSeconds) * scale;
}

void SimulationClock::Advance(float64 frameDeltaSeconds)
{
    m_FrameSeconds = ComputeGameplayDeltaSeconds(frameDeltaSeconds);
    m_AccumulatedSeconds += m_FrameSeconds;
    CountSteps();
}

void SimulationClock::Reset()
{
    m_Tick = 0;
    m_AccumulatedSeconds = m_FrameSeconds;
    CountSteps();
}

void SimulationClock::CountSteps()
{
    m_StepInFrame = 0;
    m_StepsThisFrame = 0;
    const float64 stepThreshold = m_FixedDeltaSeconds * (1.0 - kStepTolerance);
    while (m_AccumulatedSeconds >= stepThreshold && m_StepsThisFrame < m_MaxStepsPerFrame)
    {
        m_AccumulatedSeconds -= m_FixedDeltaSeconds;
        ++m_StepsThisFrame;
    }
    // The whole steps over the cap never run, so a hitch gives no burst on the next frames.
    const float64 stepsOverCap = std::floor(m_AccumulatedSeconds / m_FixedDeltaSeconds + kStepTolerance);
    m_AccumulatedSeconds = std::max(m_AccumulatedSeconds - stepsOverCap * m_FixedDeltaSeconds, 0.0);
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
    m_TimeScale = scale;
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
