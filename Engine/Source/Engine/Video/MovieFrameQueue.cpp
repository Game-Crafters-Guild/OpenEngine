#include "Video/MovieFrameQueue.h"

namespace GameEngine::Video
{

MovieFrameQueue::MovieFrameQueue(uint64 frameLimit, size_t maxPending)
    : m_FrameLimit(frameLimit)
    , m_MaxPending(maxPending)
{
}

bool MovieFrameQueue::LimitReached() const
{
    // A dropped frame does not count against the limit: a later frame takes its place.
    return m_FrameLimit != 0 && m_Declared - m_Dropped >= m_FrameLimit;
}

bool MovieFrameQueue::Full() const
{
    return m_Pending >= m_MaxPending;
}

void MovieFrameQueue::Declare()
{
    ++m_Declared;
    ++m_Pending;
}

void MovieFrameQueue::FrameEnded(bool rendered)
{
    if (rendered && m_Pending > 0 && !m_Held && !m_HeadNotRead)
        ++m_FramesWithoutPicture;
    m_HeadNotRead = false;
}

void MovieFrameQueue::HeadNotRead()
{
    m_HeadNotRead = true;
}

bool MovieFrameQueue::HeadLost() const
{
    return m_FramesWithoutPicture > kMaxFramesWithoutPicture;
}

MovieFrameQueue::Step MovieFrameQueue::Head(Readback readback)
{
    if (m_Pending == 0 || readback == Readback::Waiting)
        return Step::Wait;
    --m_Pending;
    if (readback == Readback::Dead)
    {
        ++m_Dropped;
        return Step::Drop;
    }
    m_FramesWithoutPicture = 0;
    return Step::Take;
}

void MovieFrameQueue::Accepted()
{
    ++m_Written;
    m_Held = false;
}

void MovieFrameQueue::Held()
{
    m_Held = true;
}

bool MovieFrameQueue::Finished() const
{
    return m_FrameLimit != 0 && m_Written >= m_FrameLimit && m_Pending == 0 && !m_Held;
}

} // namespace GameEngine::Video
