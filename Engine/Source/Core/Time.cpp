#include "Core/Time.h"

#include "ECS/SimulationClock.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <utility>

namespace GameEngine::Time
{
namespace
{
// Refreshed once per frame on the main thread, read widely (including from job
// threads), so an atomic guards against torn reads. Relaxed ordering suffices:
// consumers want a coherent recent scalar, not cross-thread happens-before.
std::atomic<float> s_FrameDeltaSeconds{0.0f};

// NaN = no deterministic override in effect; GetDeltaTime() then reports the
// measured frame delta. A real value pins the reported cadence.
std::atomic<float> s_DeterministicStep{std::numeric_limits<float>::quiet_NaN()};

// The step of the stamped frame that the animation clock has not taken yet. Main thread only.
double s_PendingAnimationStep = 0.0;

// The sums behind GetCumulativeSeconds and GetCumulativeRealSeconds. Written by the main thread alone, so a load and
// a store add to one without an atomic read-modify-write; read from any thread, relaxed as the delta scalar above.
std::atomic<double> s_CumulativeSeconds{0.0};
std::atomic<double> s_CumulativeRealSeconds{0.0};

void Add(std::atomic<double>& sum, double seconds)
{
    sum.store(sum.load(std::memory_order_relaxed) + seconds, std::memory_order_relaxed);
}
} // namespace

float GetDeltaTime()
{
    const float step = s_DeterministicStep.load(std::memory_order_relaxed);
    return std::isnan(step) ? s_FrameDeltaSeconds.load(std::memory_order_relaxed) : step;
}

double GetCumulativeSeconds()
{
    return s_CumulativeSeconds.load(std::memory_order_relaxed);
}

double GetCumulativeRealSeconds()
{
    return s_CumulativeRealSeconds.load(std::memory_order_relaxed);
}

void SetDeterministicStep(std::optional<float> stepSeconds)
{
    s_DeterministicStep.store(stepSeconds.has_value() ? *stepSeconds
                                                      : std::numeric_limits<float>::quiet_NaN(),
                              std::memory_order_relaxed);
}

namespace Detail
{
void SetFrameDeltaTime(float deltaSeconds)
{
    const float clamped = deltaSeconds < 0.0f ? 0.0f : deltaSeconds;
    s_FrameDeltaSeconds.store(clamped, std::memory_order_relaxed);

    // A pinned step is applied exactly, so a replay or a movie capture is the same each time. A measured delta has the
    // maximum of the world's clock: a hitch of some seconds would move a scrolling texture by many tiles in one frame,
    // which looks like a snap backward.
    const float pinned = s_DeterministicStep.load(std::memory_order_relaxed);
    const double step = std::isnan(pinned) ? std::min<double>(clamped, ECS::SimulationClock::kMaxFrameDeltaSeconds) : pinned;
    Add(s_CumulativeRealSeconds, step);
    s_PendingAnimationStep = step;
}

void AdvanceAnimationClock(double worldRate)
{
    const double advance = std::exchange(s_PendingAnimationStep, 0.0) * worldRate;
    // A time scale near the largest double overflows. SimulationClock drops such a frame, and so does this clock.
    if (std::isfinite(advance))
        Add(s_CumulativeSeconds, advance);
}
} // namespace Detail

} // namespace GameEngine::Time
