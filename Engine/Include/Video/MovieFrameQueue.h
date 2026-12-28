#pragma once

#include "Types/Types.h"

#include <cstddef>

namespace GameEngine::Video
{

/// The count of a recording's movie frames, from the readback each frame declares to the encoder. Readbacks
/// come back in the order of their frames. A frame whose readback died gives its place back, so a later
/// frame takes it and the film keeps its full length. When no picture comes back for
/// kMaxFramesWithoutPicture rendered frames in a row, the oldest readback is lost and the recording ends.
/// Needs no device: the host reads each readback and tells the queue what it found.
class MovieFrameQueue
{
public:
    /// The state of the oldest readback at one poll.
    enum class Readback : uint8
    {
        Waiting, // not back yet
        Ready,   // the picture is back
        Dead     // it can never come back
    };
    /// What the poll does with the oldest readback. Take and Drop remove it from the queue.
    enum class Step : uint8
    {
        Wait,
        Take,
        Drop
    };

    /// A sound readback comes back within a few frames: a frame starts only when the GPU work of its ring
    /// slot is done, and the rings are at most IDevice::kMaxFrameRingDepth deep. This limit is far past that.
    static constexpr uint32 kMaxFramesWithoutPicture = 120;

    /// frameLimit 0 records until the host stops the recording.
    MovieFrameQueue(uint64 frameLimit, size_t maxPending);

    /// True when the frames declared, less the dead ones, reach the frame limit.
    [[nodiscard]] bool LimitReached() const;
    /// True when maxPending readbacks wait.
    [[nodiscard]] bool Full() const;
    /// True when one more frame may declare its readback.
    [[nodiscard]] bool MayDeclare() const { return !LimitReached() && !Full(); }
    /// Counts the readback of one more frame.
    void Declare();
    /// Counts one frame of the host's loop. Only a frame the device rendered counts against the oldest
    /// readback: a frame the device skipped (a lost device, a swapchain that is not ready) gives the GPU
    /// no chance to finish it. A frame held for a full encoder does not count either.
    void FrameEnded(bool rendered);
    /// The poll did not read the oldest readback because the encoder takes no frame now: the frame
    /// that ends next does not count against it.
    void HeadNotRead();
    /// True when the oldest readback waited kMaxFramesWithoutPicture rendered frames with no picture back.
    [[nodiscard]] bool HeadLost() const;
    /// Reads the oldest readback. Take starts the frame count again; Drop gives the frame's place back.
    Step Head(Readback readback);
    /// The encoder took the frame.
    void Accepted();
    /// The encoder is full: the frame waits for the next poll.
    void Held();
    /// True when every frame of the limit is written and nothing waits.
    [[nodiscard]] bool Finished() const;

    /// Frames declared so far, the dead ones included: each frame gets its own number.
    [[nodiscard]] uint64 FramesDeclared() const { return m_Declared; }
    [[nodiscard]] uint64 FramesWritten() const { return m_Written; }
    [[nodiscard]] uint64 FramesDropped() const { return m_Dropped; }
    [[nodiscard]] size_t Pending() const { return m_Pending; }

private:
    uint64 m_FrameLimit = 0;
    size_t m_MaxPending = 0;
    uint64 m_Declared = 0;
    uint64 m_Written = 0;
    uint64 m_Dropped = 0;
    size_t m_Pending = 0;
    uint32 m_FramesWithoutPicture = 0;
    bool m_Held = false;
    bool m_HeadNotRead = false;
};

} // namespace GameEngine::Video
