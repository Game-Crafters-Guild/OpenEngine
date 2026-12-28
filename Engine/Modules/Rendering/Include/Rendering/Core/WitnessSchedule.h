#pragma once

#include <cstdint>

namespace GameEngine::Rendering
{

/// The frames on which a DebugFast witness checks a kept result against a fresh one. Each stream (a render graph
/// frame, a kept depth plan) owns one schedule, calls Advance once a frame and witnesses every kInterval frames.
/// kInterval is coprime with 2, 3 and 4, so witness frames cross those cycles; the seed staggers the streams.
class WitnessSchedule
{
  public:
    static constexpr uint32_t kInterval = 64 + 1;

    /// `seed` selects the phase: consecutive seeds start kStreamPhaseStepFrames frames apart.
    explicit WitnessSchedule(uint64_t seed)
        : m_FramesToWitness(1u + static_cast<uint32_t>(seed * kStreamPhaseStepFrames % kInterval))
    {
    }

    /// A new seed on each call, for streams that have no key of their own. Any thread.
    static uint64_t NextSeed();

    /// Counts one frame of the stream.
    void Advance()
    {
        if (m_FramesToWitness > 0)
            --m_FramesToWitness;
    }

    /// True when the stream's frame is a witness frame, or always when `everyFrame` (a test fixture). A witness frame
    /// starts the interval again. A stream that keeps no result in a frame calls Advance alone.
    bool TakeWitness(bool everyFrame)
    {
        if (!everyFrame && m_FramesToWitness != 0)
            return false;
        m_FramesToWitness = kInterval;
        return true;
    }

  private:
    static constexpr uint64_t kStreamPhaseStepFrames = 23;
    uint32_t m_FramesToWitness;
};

} // namespace GameEngine::Rendering
