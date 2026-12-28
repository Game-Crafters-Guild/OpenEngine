#pragma once

#include <chrono>

namespace GameEngine
{

// The time until which a frame rate limit holds each frame. The deadlines lie one period apart, so what a frame
// spends outside its wait, or is late by, comes off the next wait, and the average rate is the limit.
class FrameDeadline
{
  public:
    using Clock = std::chrono::high_resolution_clock;

    // The deadline of the frame that began at `frameBegin` and asks at `now`.
    Clock::time_point Next(Clock::time_point frameBegin, Clock::time_point now, Clock::duration period);

    // The next limited frame starts new deadlines. Call it for a frame with no limit.
    void Reset() { m_Period = Clock::duration::zero(); }

  private:
    Clock::duration m_Period = Clock::duration::zero();
    Clock::time_point m_Deadline;
};

} // namespace GameEngine
