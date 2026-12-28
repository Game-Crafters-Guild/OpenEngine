// The count of a recording's movie frames: a dead readback gives its place back, a readback that never comes
// back ends the recording after a bounded number of frames, and a full encoder holds the count still.

#include "Video/MovieFrameQueue.h"

#include <gtest/gtest.h>

namespace GameEngine::Video
{
namespace
{

using Readback = MovieFrameQueue::Readback;
using Step = MovieFrameQueue::Step;

constexpr size_t kMaxPending = 4;

// Declares readbacks until the queue refuses one more.
void DeclareAll(MovieFrameQueue& queue)
{
    while (queue.MayDeclare())
        queue.Declare();
}

} // namespace

TEST(MovieFrameQueue, ADeadReadbackInTheMiddleGivesItsPlaceBackAndTheMovieGetsItsFullLength)
{
    constexpr uint64 kLimit = 6;
    MovieFrameQueue queue(kLimit, kMaxPending);
    DeclareAll(queue);
    ASSERT_EQ(queue.Pending(), kMaxPending);

    // Frames 0 and 1 come back, frame 2 dies, frame 3 comes back.
    EXPECT_EQ(queue.Head(Readback::Ready), Step::Take);
    queue.Accepted();
    EXPECT_EQ(queue.Head(Readback::Ready), Step::Take);
    queue.Accepted();
    EXPECT_EQ(queue.Head(Readback::Dead), Step::Drop);
    EXPECT_EQ(queue.Head(Readback::Ready), Step::Take);
    queue.Accepted();

    // Three frames are written and one is lost: three more may declare, not two.
    DeclareAll(queue);
    EXPECT_EQ(queue.FramesDeclared() - queue.FramesDropped(), kLimit);
    EXPECT_EQ(queue.Pending(), 3u);
    for (int frame = 0; frame < 3; ++frame)
    {
        EXPECT_EQ(queue.Head(Readback::Ready), Step::Take);
        queue.Accepted();
    }
    EXPECT_EQ(queue.FramesWritten(), kLimit);
    EXPECT_EQ(queue.FramesDropped(), 1u);
    EXPECT_TRUE(queue.Finished()) << "the recording ends with its full length";
}

TEST(MovieFrameQueue, AReadbackThatNeverComesBackIsLostAfterTheFrameLimit)
{
    MovieFrameQueue queue(10, kMaxPending);
    queue.Declare();
    queue.Declare();
    ASSERT_EQ(queue.Head(Readback::Ready), Step::Take);
    queue.Accepted();

    // The second readback stays at the head for good.
    for (uint32 frame = 0; frame < MovieFrameQueue::kMaxFramesWithoutPicture; ++frame)
    {
        queue.FrameEnded(true);
        ASSERT_FALSE(queue.HeadLost()) << "frame " << frame;
        ASSERT_EQ(queue.Head(Readback::Waiting), Step::Wait);
    }
    queue.FrameEnded(true);
    EXPECT_TRUE(queue.HeadLost()) << "the head is lost one frame past the limit";
    EXPECT_FALSE(queue.Finished());
    EXPECT_EQ(queue.FramesWritten(), 1u) << "the error names this frame";
}

TEST(MovieFrameQueue, ReadbacksThatDieOneAfterAnotherEndTheRecordingToo)
{
    MovieFrameQueue queue(10, kMaxPending);
    for (uint32 frame = 0; frame < MovieFrameQueue::kMaxFramesWithoutPicture; ++frame)
    {
        ASSERT_TRUE(queue.MayDeclare());
        queue.Declare();
        queue.FrameEnded(true);
        ASSERT_FALSE(queue.HeadLost()) << "frame " << frame;
        ASSERT_EQ(queue.Head(Readback::Dead), Step::Drop);
    }
    queue.Declare();
    queue.FrameEnded(true);
    EXPECT_TRUE(queue.HeadLost()) << "a frame given back does not start the count again";
}

TEST(MovieFrameQueue, FramesTheDeviceDidNotRenderNeverLoseTheHead)
{
    MovieFrameQueue queue(10, kMaxPending);
    queue.Declare();

    // A lost device skips many frames in a row; the readback gets no chance to come back in them.
    for (uint32 frame = 0; frame <= 2 * MovieFrameQueue::kMaxFramesWithoutPicture; ++frame)
    {
        queue.FrameEnded(false);
        ASSERT_FALSE(queue.HeadLost()) << "skipped frame " << frame;
    }
    for (uint32 frame = 0; frame < MovieFrameQueue::kMaxFramesWithoutPicture; ++frame)
    {
        queue.FrameEnded(true);
        ASSERT_FALSE(queue.HeadLost()) << "rendered frame " << frame;
    }
    queue.FrameEnded(true);
    EXPECT_TRUE(queue.HeadLost()) << "only rendered frames count";
}

TEST(MovieFrameQueue, AFrameWhoseHeadWasNotReadDoesNotCount)
{
    MovieFrameQueue queue(10, kMaxPending);
    queue.Declare();

    // The encoder takes no frame, so the poll does not read the head.
    for (uint32 frame = 0; frame <= 2 * MovieFrameQueue::kMaxFramesWithoutPicture; ++frame)
    {
        queue.HeadNotRead();
        queue.FrameEnded(true);
        ASSERT_FALSE(queue.HeadLost()) << "frame " << frame;
    }
    for (uint32 frame = 0; frame < MovieFrameQueue::kMaxFramesWithoutPicture; ++frame)
        queue.FrameEnded(true);
    queue.FrameEnded(true);
    EXPECT_TRUE(queue.HeadLost()) << "the next frame without HeadNotRead counts again";
}

TEST(MovieFrameQueue, AFullEncoderHoldsTheFrameCountAndTheEnd)
{
    MovieFrameQueue queue(2, kMaxPending);
    queue.Declare();
    queue.Declare();
    ASSERT_EQ(queue.Head(Readback::Ready), Step::Take);
    queue.Held();

    // The encoder stays full far past the limit: the readback behind it is not lost.
    for (uint32 frame = 0; frame <= 2 * MovieFrameQueue::kMaxFramesWithoutPicture; ++frame)
    {
        queue.FrameEnded(true);
        ASSERT_FALSE(queue.HeadLost()) << "frame " << frame;
    }
    queue.Accepted();
    ASSERT_EQ(queue.Head(Readback::Ready), Step::Take);
    queue.Held();
    EXPECT_FALSE(queue.Finished()) << "a held frame is not written yet";
    queue.Accepted();
    EXPECT_TRUE(queue.Finished());
}

TEST(MovieFrameQueue, NoLimitNeverFinishes)
{
    MovieFrameQueue queue(0, kMaxPending);
    queue.Declare();
    ASSERT_EQ(queue.Head(Readback::Ready), Step::Take);
    queue.Accepted();
    EXPECT_TRUE(queue.MayDeclare());
    EXPECT_FALSE(queue.Finished());
}

TEST(MovieFrameQueue, AWarmupAndALongRecordingAreNotLost)
{
    MovieFrameQueue queue(0, kMaxPending);
    for (uint32 frame = 0; frame <= 2 * MovieFrameQueue::kMaxFramesWithoutPicture; ++frame)
    {
        queue.FrameEnded(true);
        ASSERT_FALSE(queue.HeadLost()) << "warmup frame " << frame << ": nothing waits";
    }
    for (uint32 frame = 0; frame <= 2 * MovieFrameQueue::kMaxFramesWithoutPicture; ++frame)
    {
        queue.Declare();
        queue.FrameEnded(true);
        ASSERT_FALSE(queue.HeadLost()) << "frame " << frame << ": each picture starts the count again";
        ASSERT_EQ(queue.Head(Readback::Ready), Step::Take);
        queue.Accepted();
    }
}

} // namespace GameEngine::Video
