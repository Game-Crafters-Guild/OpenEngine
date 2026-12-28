#pragma once

#include "Types/Types.h"

#include <algorithm>
#include <cmath>
#include <concepts>

namespace GameEngine::ECS
{

// Default cap on catch-up steps per frame or outer invocation for Hz-throttled systems.
inline constexpr uint32 kDefaultMaxCatchUp = 4u;

// A float delta (such as 3.0f / 60.0f) can fall slightly short of a whole number of periods.
// Time within this fraction of a period still counts as a full step.
inline constexpr float64 kFixedStepTolerance = 1.0e-5;

// Consumes up to `maxSteps` whole `period` steps from `accumulator`, drops any whole steps
// above the cap, and leaves the remainder in [0, period).
inline uint32 AdvanceFixedStepAccumulator(float64& accumulator, float64 period,
                                          uint32 maxSteps) noexcept
{
    uint32 steps = 0u;
    if (!std::isfinite(period) || period <= 0.0 || maxSteps == 0u)
    {
        accumulator = 0.0;
        return steps;
    }
    if (!std::isfinite(accumulator) || accumulator < 0.0)
        accumulator = 0.0;

    const float64 stepThreshold = period * (1.0 - kFixedStepTolerance);
    while (accumulator >= stepThreshold && steps < maxSteps)
    {
        accumulator -= period;
        ++steps;
    }

    if (steps < maxSteps)
    {
        if (accumulator < 0.0 || accumulator >= period)
            accumulator = 0.0;
        return steps;
    }

    // Drop whole steps above the cap without letting a slight negative remainder floor to -1.
    const float64 ratio = accumulator / period + kFixedStepTolerance;
    if (!std::isfinite(ratio))
    {
        accumulator = 0.0;
        return steps;
    }
    const float64 stepsOverCap = std::max(0.0, std::floor(ratio));
    const float64 remainder = accumulator - stepsOverCap * period;
    accumulator = (std::isfinite(remainder) && remainder > 0.0 && remainder < period) ? remainder : 0.0;
    return steps;
}

// When a system runs. Frame: once per frame with the frame delta. Simulation:
// once per step of the world's SimulationClock with the fixed delta, so a frame
// runs it 0, 1 or more times.
enum class SystemCadence : uint8
{
    Frame,
    Simulation,
};

// The cadence a system type declares with `static constexpr SystemCadence Cadence`;
// Frame when it declares none.
template <typename T>
constexpr SystemCadence CadenceOf()
{
    if constexpr (requires { { T::Cadence } -> std::convertible_to<SystemCadence>; })
        return T::Cadence;
    else
        return SystemCadence::Frame;
}

// The delta a Frame system gets. Gameplay: the world clock's frame seconds (the frame delta
// clamped to SimulationClock::kMaxFrameDeltaSeconds, times time scale and drift dilation), so
// 0 while paused. Real: the frame delta, for systems that run while the game is paused.
enum class SystemTime : uint8
{
    Gameplay,
    Real,
};

// The time a system type declares with `static constexpr SystemTime Time`;
// Gameplay when it declares none.
template <typename T>
constexpr SystemTime TimeOf()
{
    if constexpr (requires { { T::Time } -> std::convertible_to<SystemTime>; })
        return T::Time;
    else
        return SystemTime::Gameplay;
}

// Per-system execution rate:
//   - EveryRun: every frame (Frame cadence) or SimulationClock step (Simulation cadence).
//   - EveryNRuns(n): the first frame and then one frame in n, with the time since the last run; or each step whose
//     tick divides by n, with n * fixedDelta.
//   - Hz(rateHz, [time,] maxCatchUp): a fixed rate, at most maxCatchUp runs at once. A step runs the periods that end
//     in it; the periods over maxCatchUp are lost.
// The factories keep a wrong value, and IsValid refuses it.
enum class SystemRateKind : uint8
{
    EveryRun,
    EveryNRuns,
    Hz,
};

struct SystemRate
{
    SystemRateKind Kind = SystemRateKind::EveryRun;
    uint32 Divisor = 1u;
    float64 RateHz = 0.0;
    SystemTime Time = SystemTime::Gameplay;
    uint32 MaxCatchUp = kDefaultMaxCatchUp;
    bool UseExplicitTime = false;

    static constexpr SystemRate EveryRun() { return {}; }

    static constexpr SystemRate EveryNRuns(uint32 n)
    {
        SystemRate r{};
        r.Kind = (n != 1u) ? SystemRateKind::EveryNRuns : SystemRateKind::EveryRun;
        r.Divisor = n;
        return r;
    }

    static constexpr SystemRate Hz(float64 rateHz, uint32 maxCatchUp = kDefaultMaxCatchUp)
    {
        SystemRate r{};
        r.Kind = SystemRateKind::Hz;
        r.RateHz = rateHz;
        r.Time = SystemTime::Gameplay;
        r.MaxCatchUp = maxCatchUp;
        r.UseExplicitTime = false;
        return r;
    }

    static constexpr SystemRate Hz(float64 rateHz, SystemTime time, uint32 maxCatchUp = kDefaultMaxCatchUp)
    {
        SystemRate r{};
        r.Kind = SystemRateKind::Hz;
        r.RateHz = rateHz;
        r.Time = time;
        r.MaxCatchUp = maxCatchUp;
        r.UseExplicitTime = true;
        return r;
    }

    bool IsValid() const
    {
        if (Kind == SystemRateKind::EveryRun)
            return true;
        if (Kind == SystemRateKind::EveryNRuns)
            return Divisor >= 1u;
        if (Kind == SystemRateKind::Hz)
        {
            if (!std::isfinite(RateHz) || RateHz <= 0.0 || MaxCatchUp < 1u)
                return false;
            const float64 period = 1.0 / RateHz;
            const float32 stepDelta = static_cast<float32>(period);
            return std::isfinite(period) && period > 0.0 && std::isfinite(stepDelta) && stepDelta > 0.0f;
        }
        return false;
    }

    bool operator==(const SystemRate& other) const
    {
        if (Kind != other.Kind)
            return false;
        if (Kind == SystemRateKind::EveryRun)
            return true;
        if (Kind == SystemRateKind::EveryNRuns)
            return Divisor == other.Divisor;
        return RateHz == other.RateHz && Time == other.Time &&
               MaxCatchUp == other.MaxCatchUp && UseExplicitTime == other.UseExplicitTime;
    }

    bool operator!=(const SystemRate& other) const { return !(*this == other); }
};

// What to change in a rate that a system with `cadence` cannot have, for the log; null when it can have the rate.
inline const char* RateFault(const SystemRate& rate, SystemCadence cadence)
{
    if (!rate.IsValid())
        return "pass a finite RateHz > 0 with a finite float32 period and MaxCatchUp >= 1, or Divisor >= 1";
    if (cadence == SystemCadence::Simulation && rate.Kind == SystemRateKind::Hz && rate.Time == SystemTime::Real)
        return "a simulation system always uses the fixed step; remove SystemTime::Real";
    return nullptr;
}

// The rate a system type declares with `static constexpr SystemRate Rate`;
// EveryRun when it declares none.
template <typename T>
constexpr SystemRate RateOf()
{
    if constexpr (requires { { T::Rate } -> std::convertible_to<SystemRate>; })
        return T::Rate;
    else
        return SystemRate::EveryRun();
}

struct SystemRateStep
{
    uint32 Steps = 0u;
    float32 StepDelta = 0.0f;
    bool LosesTime = false; // the step has more runs than MaxCatchUp, and no later step makes up for them
};

// The runs of a Simulation system in the step `tick`, from 1. They come from the tick alone, so a world
// with a restored tick runs the system in the same steps as the world that it continues.
inline SystemRateStep SimulationRateStep(const SystemRate& rate, uint64 tick, float64 fixedDeltaSeconds)
{
    const float32 fixedDelta = static_cast<float32>(fixedDeltaSeconds);
    if (rate.Kind == SystemRateKind::EveryRun)
        return {1u, fixedDelta};
    if (!rate.IsValid())
        return {};
    if (rate.Kind == SystemRateKind::EveryNRuns)
        return tick % rate.Divisor == 0u ? SystemRateStep{1u, fixedDelta * static_cast<float32>(rate.Divisor)}
                                         : SystemRateStep{};

    // The periods that end by the end of this step, less those that ended before it.
    const float64 periodsPerStep = fixedDeltaSeconds * rate.RateHz;
    const float64 endTick = static_cast<float64>(tick);
    const float64 runs = std::floor(endTick * periodsPerStep + kFixedStepTolerance) -
                         std::floor((endTick - 1.0) * periodsPerStep + kFixedStepTolerance);
    if (!(runs >= 1.0))
        return {};
    const bool losesTime = runs > static_cast<float64>(rate.MaxCatchUp);
    return {losesTime ? rate.MaxCatchUp : static_cast<uint32>(runs), static_cast<float32>(1.0 / rate.RateHz), losesTime};
}

// The state of the rate of one system. Frames have no number of their own, so a Frame system counts them and their
// time. A Simulation system counts nothing.
struct SystemRateState
{
    uint64 FrameCounter = 0u;
    float64 Accumulator = 0.0;               // the seconds of the frames that no run has had yet
    SystemTime Clock = SystemTime::Gameplay; // the clock of Accumulator
    bool LostTimeLogged = false;             // the log has the message for SystemRateStep::LosesTime

    void Reset()
    {
        FrameCounter = 0u;
        Accumulator = 0.0;
        Clock = SystemTime::Gameplay;
        LostTimeLogged = false;
    }

    // The runs of one frame. `time` is the clock of the rate, `inputDt` the seconds of the frame for an Hz rate, and
    // `directDelta` those for the other rates. The rate can change between two frames: the count and the seconds that
    // no run has had yet stay, but the seconds of one clock never go to a run of the other.
    SystemRateStep Advance(const SystemRate& rate, SystemTime time, float64 inputDt, float32 directDelta)
    {
        if (time != Clock)
        {
            Clock = time;
            Accumulator = 0.0;
        }
        SystemRateStep out{};
        if (rate.Kind == SystemRateKind::EveryRun)
        {
            out.Steps = 1u;
            out.StepDelta = directDelta;
            if (Accumulator > 0.0) // only after another kind of rate
            {
                out.StepDelta = static_cast<float32>(Accumulator + static_cast<float64>(directDelta));
                Accumulator = 0.0;
            }
            return out;
        }
        if (rate.Kind == SystemRateKind::EveryNRuns)
        {
            if (std::isfinite(directDelta) && directDelta > 0.0f)
                Accumulator += static_cast<float64>(directDelta);
            const uint32 divisor = (rate.Divisor > 1u) ? rate.Divisor : 1u;
            const uint64 count = FrameCounter++;
            if ((count % divisor) != 0u)
                return out;
            out.Steps = 1u;
            out.StepDelta = static_cast<float32>(Accumulator);
            Accumulator = 0.0;
            return out;
        }
        if (rate.Kind != SystemRateKind::Hz || !rate.IsValid())
            return out;

        const float64 period = 1.0 / rate.RateHz;
        if (std::isfinite(inputDt) && inputDt > 0.0)
            Accumulator += inputDt;

        const uint32 maxCatchUp = (rate.MaxCatchUp > 0u) ? rate.MaxCatchUp : 1u;
        out.Steps = AdvanceFixedStepAccumulator(Accumulator, period, maxCatchUp);
        out.StepDelta = static_cast<float32>(period);
        return out;
    }
};

} // namespace GameEngine::ECS
