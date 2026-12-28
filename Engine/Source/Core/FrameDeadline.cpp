#include "Core/FrameDeadline.h"

namespace GameEngine
{

FrameDeadline::Clock::time_point FrameDeadline::Next(Clock::time_point frameBegin, Clock::time_point now,
                                                     Clock::duration period)
{
    if (period != m_Period)
    {
        m_Period = period;
        m_Deadline = frameBegin;
    }
    m_Deadline += period;
    // After a frame that is late by more than a period, the deadlines start again from now. The frames that
    // it missed are not made up for.
    if (now - m_Deadline > period)
        m_Deadline = now;
    return m_Deadline;
}

} // namespace GameEngine
