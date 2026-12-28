#include <gtest/gtest.h>

#include "ProcessThreadCount.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Video/AsyncVideoRecorder.h"
#include "Video/VideoWriter.h"
#include "VideoEncodeTestChannel.h"

#include <chrono>
#include <filesystem>
#include <future>
#include <thread>

#if defined(_WIN32)
#include <atomic>
#include <latch>
#include <objbase.h>
#pragma comment(lib, "ole32.lib")
#endif

using namespace GameEngine::Video;
using GameEngine::Video::Tests::TestEncodeChannel;

namespace
{

OwnedAudioSamples MakeAudio(uint32_t channels = 2, uint32_t sampleRate = 48000)
{
    OwnedAudioSamples audio;
    audio.Samples = {0.0f, 0.0f};
    audio.FrameCount = 1;
    audio.Channels = channels;
    audio.SampleRate = sampleRate;
    return audio;
}

OwnedVideoFrame MakeVideoFrame(uint32_t width = 2, uint32_t height = 2)
{
    OwnedVideoFrame frame;
    frame.Width = width;
    frame.Height = height;
    frame.StrideBytes = width * 4u;
    frame.Format = VideoPixelFormat::BGRA8;
    frame.Pixels.assign(static_cast<size_t>(width) * height * 4u, 0u);
    return frame;
}

// The writer opens in the encode job of the first video frame,
// so the failure is observable only after a submission and only asynchronously.
bool WaitForRecorderFailure(const AsyncVideoRecorder& recorder)
{
    constexpr auto kTimeout = std::chrono::seconds(5);
    constexpr auto kPollInterval = std::chrono::milliseconds(1);
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (const AsyncVideoRecorderStats stats = recorder.GetStats(); stats.Failed)
        {
            // The test's XML record names what failed. The tests fail at the path, so the text must name it, not the
            // encoder.
            testing::Test::RecordProperty("RecorderFailure", stats.LastError);
            EXPECT_NE(stats.LastError.find("Cannot create"), std::string::npos) << stats.LastError;
            return true;
        }
        std::this_thread::sleep_for(kPollInterval);
    }
    return false;
}

} // namespace

// Each test's movie goes in a folder of its own, which is removed after the test body, once its
// recorder has closed the writer: no test writes or deletes a file outside that folder.
class AsyncVideoRecorderTest : public testing::Test
{
  protected:
    VideoWriterOptions MakeOptions() const
    {
        VideoWriterOptions opts;
        opts.path = GameEngine::PathToUtf8(m_Folder.Path() / "ge_test_recording.mp4");
        opts.fps = 30.0;
        opts.recordAudio = true;
        opts.audioChannels = 2;
        opts.audioSampleRate = 48000;
        return opts;
    }

    // A path in a folder that the test never creates makes VideoWriter::Open fail at the file on every platform, which
    // is the only way to drive the encoder-failure transitions from a unit test. The Windows writer opens the encoder
    // before the file, so the tests' first frame is one its software encoder accepts (64 by 64, not 2 by 2).
    VideoWriterOptions MakeUnopenableOptions() const
    {
        VideoWriterOptions opts = MakeOptions();
        opts.path = GameEngine::PathToUtf8(m_Folder.Path() / "missing" / "ge_test_recording.mp4");
        // A machine with no hardware encoder must fail at the path too, not earlier at the encoder's open.
        opts.requireHardwareAcceleration = false;
        return opts;
    }

  private:
    GameEngine::TestUtils::ScopedTempDir m_Folder{
        GameEngine::TestUtils::MakeUniqueTempDirectory("async-video-recorder")};
};

TEST_F(AsyncVideoRecorderTest, InitialStateIsFinalized)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    EXPECT_TRUE(recorder.IsFinalized());

    const auto stats = recorder.GetStats();
    EXPECT_FALSE(stats.Running);
    EXPECT_TRUE(stats.Finalized);
    EXPECT_FALSE(stats.Failed);
}

TEST_F(AsyncVideoRecorderTest, StartSetsRunningState)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));

    const auto stats = recorder.GetStats();
    EXPECT_TRUE(stats.Running);
    EXPECT_FALSE(stats.Finalized);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, StartFailsWhenAlreadyRunning)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));

    std::string error;
    EXPECT_FALSE(recorder.Start(MakeOptions(), {}, &error));
    EXPECT_FALSE(error.empty());

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, CancelAndWaitFinalizes)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));
    recorder.CancelAndWait();

    EXPECT_TRUE(recorder.IsFinalized());

    const auto stats = recorder.GetStats();
    EXPECT_FALSE(stats.Running);
    EXPECT_TRUE(stats.Finalized);
}

TEST_F(AsyncVideoRecorderTest, SubmitAudioBeforeStartIsRejected)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    OwnedAudioSamples audio = MakeAudio();
    EXPECT_EQ(recorder.SubmitAudioSamples(audio), SubmitResult::Rejected);
    EXPECT_FALSE(recorder.CanAcceptVideoFrame());
}

TEST_F(AsyncVideoRecorderTest, SubmitAudioAfterCancelIsRejected)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));
    recorder.CancelAndWait();
    OwnedAudioSamples audio = MakeAudio();
    EXPECT_EQ(recorder.SubmitAudioSamples(audio), SubmitResult::Rejected);
}

TEST_F(AsyncVideoRecorderTest, AudioFormatMismatch_WrongChannelCount)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));  // expects 2 channels

    OwnedAudioSamples audio = MakeAudio(1, 48000);  // 1 channel
    EXPECT_EQ(recorder.SubmitAudioSamples(audio), SubmitResult::Rejected);

    const auto stats = recorder.GetStats();
    EXPECT_EQ(stats.DroppedAudioChunks, 1u);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, AudioFormatMismatch_WrongSampleRate)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));  // expects 48000 Hz

    OwnedAudioSamples audio = MakeAudio(2, 44100);  // 44100 Hz
    EXPECT_EQ(recorder.SubmitAudioSamples(audio), SubmitResult::Rejected);

    const auto stats = recorder.GetStats();
    EXPECT_EQ(stats.DroppedAudioChunks, 1u);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, AudioFormatMismatch_SetsLastError)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));

    OwnedAudioSamples audio = MakeAudio(1, 44100);
    recorder.SubmitAudioSamples(audio);

    const auto stats = recorder.GetStats();
    EXPECT_FALSE(stats.LastError.empty());
    EXPECT_NE(stats.LastError.find("mismatch"), std::string::npos);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, AudioFormatMismatch_FiresQueueExhaustedCallback)
{
    int callbackCount = 0;
    AsyncVideoRecorderOptions recorderOpts;
    recorderOpts.OnQueueExhausted = [&callbackCount]() { ++callbackCount; };

    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions(), recorderOpts));

    OwnedAudioSamples audio = MakeAudio(1, 48000);  // wrong channels
    recorder.SubmitAudioSamples(audio);

    EXPECT_EQ(callbackCount, 1);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, ValidAudioAccepted)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));

    OwnedAudioSamples audio = MakeAudio(2, 48000);
    EXPECT_EQ(recorder.SubmitAudioSamples(audio), SubmitResult::Accepted);

    const auto stats = recorder.GetStats();
    EXPECT_EQ(stats.SubmittedAudioChunks, 1u);
    EXPECT_EQ(stats.DroppedAudioChunks, 0u);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, QueueExhaustedCallback_NotFiredOnValidAudio)
{
    int callbackCount = 0;
    AsyncVideoRecorderOptions recorderOpts;
    recorderOpts.OnQueueExhausted = [&callbackCount]() { ++callbackCount; };

    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions(), recorderOpts));

    OwnedAudioSamples audio = MakeAudio(2, 48000);
    recorder.SubmitAudioSamples(audio);

    EXPECT_EQ(callbackCount, 0);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, CanAcceptVideoFrameFalseAfterCancel)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));
    EXPECT_TRUE(recorder.CanAcceptVideoFrame());

    recorder.CancelAndWait();
    EXPECT_FALSE(recorder.CanAcceptVideoFrame());
}

TEST_F(AsyncVideoRecorderTest, StatsTrackMultipleDrops)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));  // expects 2ch 48000Hz

    for (int i = 0; i < 5; ++i)
    {
        OwnedAudioSamples audio = MakeAudio(1, 48000);  // wrong channels
        recorder.SubmitAudioSamples(audio);
    }

    const auto stats = recorder.GetStats();
    EXPECT_EQ(stats.DroppedAudioChunks, 5u);
    EXPECT_EQ(stats.SubmittedAudioChunks, 0u);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, StartAgainAfterCancelSucceeds)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));
    recorder.CancelAndWait();

    ASSERT_TRUE(recorder.Start(MakeOptions()));

    const auto stats = recorder.GetStats();
    EXPECT_TRUE(stats.Running);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, SubmitVideoFrameBeforeStartIsRejected)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    OwnedVideoFrame frame = MakeVideoFrame();
    EXPECT_EQ(recorder.SubmitVideoFrame(frame), SubmitResult::Rejected);
    // Rejected leaves the frame intact for the caller.
    EXPECT_FALSE(frame.Pixels.empty());
}

TEST_F(AsyncVideoRecorderTest, SubmitVideoFrameAfterCancelIsRejected)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));
    recorder.CancelAndWait();

    OwnedVideoFrame frame = MakeVideoFrame();
    EXPECT_EQ(recorder.SubmitVideoFrame(frame), SubmitResult::Rejected);
    EXPECT_FALSE(frame.Pixels.empty());
}

TEST_F(AsyncVideoRecorderTest, InvalidVideoFrameIsRejected)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));

    OwnedVideoFrame frame{};  // empty pixels
    EXPECT_EQ(recorder.SubmitVideoFrame(frame), SubmitResult::Rejected);

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, ValidVideoFrameAcceptedAndConsumed)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));

    OwnedVideoFrame frame = MakeVideoFrame();
    EXPECT_EQ(recorder.SubmitVideoFrame(frame), SubmitResult::Accepted);
    // Accepted moves the pixels into the queue.
    EXPECT_TRUE(frame.Pixels.empty());

    recorder.CancelAndWait();
}

// Regression for the recording-stops-early bug: a full encoder queue is transient
// backpressure, never a silent drop. Video frames must never be counted as dropped,
// and a QueueFull result must leave the frame intact so the caller can retry it.
TEST_F(AsyncVideoRecorderTest, FullQueueNeverDropsVideoFrames)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel, /*maxQueuedItems=*/2);
    ASSERT_TRUE(recorder.Start(MakeOptions()));

    for (int i = 0; i < 256; ++i)
    {
        OwnedVideoFrame frame = MakeVideoFrame();
        const SubmitResult result = recorder.SubmitVideoFrame(frame);
        if (result == SubmitResult::Rejected)
        {
            // The only legitimate rejection here is a terminal encoder failure,
            // which is what builds without a video writer hit on the first frame.
            // Backpressure must never present as a rejection.
            EXPECT_TRUE(recorder.GetStats().Failed);
            break;
        }
        if (result == SubmitResult::QueueFull)
        {
            // Backpressure must preserve the frame for a retry, not consume it.
            EXPECT_FALSE(frame.Pixels.empty());
        }
        else
        {
            EXPECT_EQ(result, SubmitResult::Accepted);
            EXPECT_TRUE(frame.Pixels.empty());
        }
    }

    const auto stats = recorder.GetStats();
    // Backpressure drops nothing. A terminal writer failure (above) discards and counts the
    // frames it lost and those queued behind it.
    if (!stats.Failed)
    {
        EXPECT_EQ(stats.DroppedVideoFrames, 0u);
    }

    recorder.CancelAndWait();
}

// A full encoder queue must back-pressure audio (caller buffers and retries),
// never silently drop it — dropped audio tears holes in the recording. A QueueFull
// result must leave the samples intact; a format mismatch stays a counted drop.
TEST_F(AsyncVideoRecorderTest, FullQueueNeverDropsValidAudio)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel, /*maxQueuedItems=*/2);
    ASSERT_TRUE(recorder.Start(MakeOptions()));

    for (int i = 0; i < 256; ++i)
    {
        OwnedAudioSamples audio = MakeAudio(2, 48000);
        const SubmitResult result = recorder.SubmitAudioSamples(audio);
        EXPECT_NE(result, SubmitResult::Rejected);
        if (result == SubmitResult::QueueFull)
        {
            // Backpressure must preserve the samples for a retry, not consume them.
            EXPECT_FALSE(audio.Samples.empty());
        }
        else
        {
            EXPECT_EQ(result, SubmitResult::Accepted);
            EXPECT_TRUE(audio.Samples.empty());
        }
    }

    const auto stats = recorder.GetStats();
    EXPECT_EQ(stats.DroppedAudioChunks, 0u);

    recorder.CancelAndWait();
}

// Regression for the silent-discard bug: a writer that cannot open is terminal, but
// the recorder used to keep accepting frames forever. The host then paid full
// capture cost — render, encode, GPU readback — every frame for a file that could
// never exist, and its "encoder stopped" path never triggered because acceptance
// never stopped. A failed recorder must REJECT, so the host can end the capture.
TEST_F(AsyncVideoRecorderTest, WriterFailureStopsAcceptingVideoFrames)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeUnopenableOptions()));

    // The first frame is what makes the encode job try to open the writer.
    OwnedVideoFrame first = MakeVideoFrame(64, 64);
    ASSERT_EQ(recorder.SubmitVideoFrame(first), SubmitResult::Accepted);
    ASSERT_TRUE(WaitForRecorderFailure(recorder));

    OwnedVideoFrame afterFailure = MakeVideoFrame();
    EXPECT_EQ(recorder.SubmitVideoFrame(afterFailure), SubmitResult::Rejected);
    // Rejected must not consume the frame, so the caller can report it, not lose it.
    EXPECT_FALSE(afterFailure.Pixels.empty());
    EXPECT_FALSE(recorder.CanAcceptVideoFrame());

    recorder.CancelAndWait();
}

TEST_F(AsyncVideoRecorderTest, WriterFailureStopsAcceptingAudio)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeUnopenableOptions()));

    OwnedVideoFrame first = MakeVideoFrame(64, 64);
    ASSERT_EQ(recorder.SubmitVideoFrame(first), SubmitResult::Accepted);
    ASSERT_TRUE(WaitForRecorderFailure(recorder));

    OwnedAudioSamples audio = MakeAudio();
    EXPECT_EQ(recorder.SubmitAudioSamples(audio), SubmitResult::Rejected);
    EXPECT_FALSE(audio.Samples.empty());

    recorder.CancelAndWait();
}

// Why acceptance stops on `failed` and not by clearing `running`: Finish() returns
// early when the recorder is not running, so it would never queue its item, the
// recording would never end, and the failure text would never reach the host. This
// pins the reachability that choice preserves.
TEST_F(AsyncVideoRecorderTest, WriterFailureStillFinalizesWithErrorText)
{
    TestEncodeChannel encode;
    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeUnopenableOptions()));

    OwnedVideoFrame first = MakeVideoFrame(64, 64);
    ASSERT_EQ(recorder.SubmitVideoFrame(first), SubmitResult::Accepted);
    ASSERT_TRUE(WaitForRecorderFailure(recorder));

    bool finishOk = true;
    std::string finishMessage;
    recorder.Finish({}, "unused success message",
                    [&](bool ok, const std::string& message)
                    {
                        finishOk = ok;
                        finishMessage = message;
                    },
                    /*wait=*/true);

    EXPECT_TRUE(recorder.IsFinalized());
    EXPECT_FALSE(finishOk);
    // The REAL failure text, not the success message the caller passed: a
    // failed recording that reports "Recording finished." is worse than one
    // that reports nothing.
    EXPECT_NE(finishMessage.find("Movie capture failed"), std::string::npos)
        << "callback message was: '" << finishMessage << "'";
    EXPECT_EQ(finishMessage.find("unused success message"), std::string::npos)
        << "a failed recording reported the caller's success message";
    EXPECT_TRUE(recorder.GetStats().Failed);
}

namespace
{

template <typename Predicate>
bool WaitForStats(const AsyncVideoRecorder& recorder, Predicate predicate)
{
    constexpr auto kTimeout = std::chrono::seconds(5);
    constexpr auto kPollInterval = std::chrono::milliseconds(1);
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (predicate(recorder.GetStats()))
            return true;
        std::this_thread::sleep_for(kPollInterval);
    }
    return false;
}

} // namespace

TEST_F(AsyncVideoRecorderTest, ARecordingStartsNoThreadOfItsOwn)
{
    TestEncodeChannel encode;
    // The channel starts its blocking thread at its first job, so one job runs before the count.
    encode.Channel.Submit([] {}).Wait();
    const size_t threadsBefore = GameEngine::TestUtils::CountProcessThreads();
    ASSERT_GT(threadsBefore, 0u);

    AsyncVideoRecorder recorder(encode.Channel);
    ASSERT_TRUE(recorder.Start(MakeOptions()));
    // Audio before the first frame waits in the recorder and opens no writer: an encoder starts threads of its own.
    OwnedAudioSamples audio = MakeAudio();
    ASSERT_EQ(recorder.SubmitAudioSamples(audio), SubmitResult::Accepted);
    ASSERT_TRUE(WaitForStats(recorder, [](const AsyncVideoRecorderStats& stats) { return stats.QueuedItems == 0; }));

    EXPECT_EQ(GameEngine::TestUtils::CountProcessThreads(), threadsBefore);
    recorder.CancelAndWait();
}

// An inline pool (0 workers) runs the encode job inside Enqueue on the producer's thread, where the job cannot wait for
// the producer's next item: it writes what is queued and ends before the submit returns. The producer runs on a thread
// of the test, so a job that waits for its producer fails the bound below and does not stop the suite.
TEST_F(AsyncVideoRecorderTest, OnAnInlinePoolEachFrameIsWrittenBeforeItsSubmitReturns)
{
    JobSystem::WorkStealingThreadPool pool{0};
    ASSERT_TRUE(pool.IsInlineMode());
    JobSystem::JobChannel channel{pool, JobSystem::JobChannelDesc{.Name = "Video encode", .MaxRunning = 1}};
    VideoWriterOptions options = MakeOptions();
    options.width = 64;
    options.height = 64;
    options.recordAudio = false;
    options.requireHardwareAcceleration = false;
    AsyncVideoRecorder recorder(channel);
    ASSERT_TRUE(recorder.Start(options));

    constexpr uint64_t kFrames = 5;
    std::vector<uint64_t> encodedAfterEachSubmit;
    bool finishOk = false;
    std::string finishMessage;
    auto producer = std::async(std::launch::async,
                               [&]()
                               {
                                   for (uint64_t i = 0; i < kFrames; ++i)
                                   {
                                       OwnedVideoFrame frame = MakeVideoFrame(64, 64);
                                       EXPECT_EQ(recorder.SubmitVideoFrame(frame), SubmitResult::Accepted);
                                       encodedAfterEachSubmit.push_back(recorder.GetStats().EncodedVideoFrames);
                                   }
                                   recorder.Finish({}, "Recording finished.",
                                                   [&](bool ok, const std::string& message)
                                                   {
                                                       finishOk = ok;
                                                       finishMessage = message;
                                                   },
                                                   /*wait=*/true);
                               });
    if (producer.wait_for(std::chrono::seconds(20)) != std::future_status::ready)
    {
        ADD_FAILURE() << "the encode job waits for its producer's next item inside the producer's Enqueue";
        // The cancel ends the job's wait, so the producer returns.
        recorder.CancelAndWait();
    }
    producer.wait();

    EXPECT_TRUE(finishOk) << finishMessage;
    EXPECT_EQ(recorder.GetStats().EncodedVideoFrames, kFrames);
    ASSERT_EQ(encodedAfterEachSubmit.size(), kFrames);
    for (uint64_t i = 0; i < kFrames; ++i)
    {
        EXPECT_EQ(encodedAfterEachSubmit[i], i + 1) << "frame " << i << " was not written inside its submit";
    }
    EXPECT_EQ(pool.GetWorkerCount(), 0u);
}

// A recording opens and closes its writer on one thread, also on a channel that runs two jobs: the Windows Media
// Foundation encoder makes a per-thread COM init in its open and the matching uninit in its close. A first job holds
// one of the pool's two blocking threads while the writer opens on the other; a second job then takes the thread that
// is free, and the writer must close on the thread that opened it.
TEST_F(AsyncVideoRecorderTest, ARecordingOpensAndClosesItsWriterOnOneThreadOnAChannelThatRunsTwoJobs)
{
    JobSystem::WorkStealingThreadPool pool{2};
    JobSystem::JobChannel channel{pool, JobSystem::JobChannelDesc{.Name = "Video encode", .MaxRunning = 2}};
    VideoWriterOptions options = MakeOptions();
    options.width = 64;
    options.height = 64;
    options.recordAudio = false;
    options.requireHardwareAcceleration = false;
    AsyncVideoRecorder recorder(channel);
    ASSERT_TRUE(recorder.Start(options));
    // Destroyed before the recorder, so an early return still frees the threads for its cancel.
    std::promise<void> releaseFirst;
    std::promise<void> releaseSecond;
    std::promise<std::thread::id> firstThread;
    std::promise<void> secondStarted;
    std::future<std::thread::id> firstThreadId = firstThread.get_future();
    std::future<void> secondRunning = secondStarted.get_future();

    channel.Enqueue([&firstThread, held = releaseFirst.get_future().share()]
                    {
                        firstThread.set_value(std::this_thread::get_id());
                        held.wait();
                    });
    const std::thread::id heldDuringOpen = firstThreadId.get();
    OwnedVideoFrame firstFrame = MakeVideoFrame(64, 64);
    ASSERT_EQ(recorder.SubmitVideoFrame(firstFrame), SubmitResult::Accepted);
    ASSERT_TRUE(WaitForStats(recorder, [](const AsyncVideoRecorderStats& stats) { return stats.EncodedVideoFrames == 1; }));
    channel.Enqueue([&secondStarted, held = releaseSecond.get_future().share()]
                    {
                        secondStarted.set_value();
                        held.wait();
                    });
    // A recording that releases its thread between items lets the second job start on the opening thread, the only
    // free one; a recording that keeps its thread makes the second job wait for the first job's thread.
    secondRunning.wait_for(std::chrono::milliseconds(100));
    releaseFirst.set_value();
    secondRunning.wait();

    constexpr uint64_t kFrames = 10;
    for (uint64_t i = 1; i < kFrames; ++i)
    {
        OwnedVideoFrame frame = MakeVideoFrame(64, 64);
        EXPECT_EQ(recorder.SubmitVideoFrame(frame), SubmitResult::Accepted);
    }
    bool finishOk = false;
    std::string finishMessage;
    std::thread::id closedOn;
    recorder.Finish({}, "Recording finished.",
                    [&](bool ok, const std::string& message)
                    {
                        finishOk = ok;
                        finishMessage = message;
                        closedOn = std::this_thread::get_id();
                    },
                    /*wait=*/true);
    releaseSecond.set_value();

    EXPECT_TRUE(finishOk) << finishMessage;
    EXPECT_NE(closedOn, heldDuringOpen) << "the writer closed on another thread than the one that opened it";
    const AsyncVideoRecorderStats stats = recorder.GetStats();
    EXPECT_EQ(stats.EncodedVideoFrames, kFrames);
    EXPECT_EQ(stats.DroppedVideoFrames, 0u);

#if defined(_WIN32)
    // A COM init that the encoder left on a thread makes CoInitializeEx return S_FALSE there. Two probes that wait
    // for each other run on the pool's two blocking threads at once.
    std::latch bothRunning(2);
    std::atomic<int> threadsWithAnInit{0};
    const auto probe = [&bothRunning, &threadsWithAnInit]
    {
        bothRunning.arrive_and_wait();
        const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (result != S_OK)
            ++threadsWithAnInit;
        if (SUCCEEDED(result))
            CoUninitialize();
    };
    JobSystem::TaskHandle probeA = channel.Submit(probe);
    JobSystem::TaskHandle probeB = channel.Submit(probe);
    probeA.Wait();
    probeB.Wait();
    EXPECT_EQ(threadsWithAnInit.load(), 0) << "a blocking thread kept a COM init after the recording";
#endif
}

// A recording's one encode job runs from its first item to its close, so on a channel that runs one job a second
// recording waits for the first to close: none of its frames is written while the first is open, and both finish
// with all their frames. A first job holds the channel until both recordings have queued their frames.
TEST_F(AsyncVideoRecorderTest, OnAChannelThatRunsOneJobASecondRecordingIsWrittenAfterTheFirstCloses)
{
    JobSystem::WorkStealingThreadPool pool{2};
    JobSystem::JobChannel channel{pool, JobSystem::JobChannelDesc{.Name = "Video encode", .MaxRunning = 1}};
    VideoWriterOptions optionsA = MakeOptions();
    optionsA.width = 64;
    optionsA.height = 64;
    optionsA.recordAudio = false;
    optionsA.requireHardwareAcceleration = false;
    VideoWriterOptions optionsB = optionsA;
    optionsB.path.insert(optionsB.path.size() - 4, "_b");
    AsyncVideoRecorder recorderA(channel);
    AsyncVideoRecorder recorderB(channel);
    ASSERT_TRUE(recorderA.Start(optionsA));
    ASSERT_TRUE(recorderB.Start(optionsB));
    // Destroyed before the recorders, so an early return still frees the channel for their cancels.
    std::promise<void> release;
    channel.Enqueue([held = release.get_future().share()] { held.wait(); });

    constexpr uint64_t kFramesA = 10;
    for (uint64_t i = 0; i < kFramesA; ++i)
    {
        OwnedVideoFrame frame = MakeVideoFrame(64, 64);
        EXPECT_EQ(recorderA.SubmitVideoFrame(frame), SubmitResult::Accepted);
    }
    OwnedVideoFrame frameB = MakeVideoFrame(64, 64);
    EXPECT_EQ(recorderB.SubmitVideoFrame(frameB), SubmitResult::Accepted);
    release.set_value();
    ASSERT_TRUE(
        WaitForStats(recorderA, [](const AsyncVideoRecorderStats& stats) { return stats.EncodedVideoFrames == kFramesA; }));
    const uint64_t framesOfBWhileAOpen = recorderB.GetStats().EncodedVideoFrames;

    bool finishOkA = false;
    bool finishOkB = false;
    recorderA.Finish({}, "Recording finished.", [&](bool ok, const std::string&) { finishOkA = ok; }, /*wait=*/true);
    recorderB.Finish({}, "Recording finished.", [&](bool ok, const std::string&) { finishOkB = ok; }, /*wait=*/true);

    EXPECT_EQ(framesOfBWhileAOpen, 0u) << "the second recording wrote a frame while the first was open";
    EXPECT_TRUE(finishOkA);
    EXPECT_TRUE(finishOkB);
    EXPECT_EQ(recorderA.GetStats().EncodedVideoFrames, kFramesA);
    EXPECT_EQ(recorderB.GetStats().EncodedVideoFrames, 1u);
}

// Each recording opens a writer of its own and must release it: forty recordings in one process, one after another,
// each finish with all their frames.
TEST_F(AsyncVideoRecorderTest, FortyRecordingsInOneProcessEachFinishWithAllTheirFrames)
{
    TestEncodeChannel encode;
    constexpr int kRecordings = 40;
    constexpr uint64_t kFrames = 3;
    for (int recording = 1; recording <= kRecordings; ++recording)
    {
        VideoWriterOptions options = MakeOptions();
        options.width = 64;
        options.height = 64;
        options.recordAudio = false;
        // macOS keeps the hardware encoder: its session limit is what shows a writer that a recording never releases.
#if !defined(__APPLE__)
        options.requireHardwareAcceleration = false;
#endif
        options.path.insert(options.path.size() - 4, "_" + std::to_string(recording));
        AsyncVideoRecorder recorder(encode.Channel);
        ASSERT_TRUE(recorder.Start(options)) << "recording " << recording;
        for (uint64_t i = 0; i < kFrames; ++i)
        {
            OwnedVideoFrame frame = MakeVideoFrame(64, 64);
            ASSERT_EQ(recorder.SubmitVideoFrame(frame), SubmitResult::Accepted) << "recording " << recording;
        }
        bool finishOk = false;
        std::string finishMessage;
        recorder.Finish({}, "Recording finished.",
                        [&](bool ok, const std::string& message)
                        {
                            finishOk = ok;
                            finishMessage = message;
                        },
                        /*wait=*/true);

        EXPECT_TRUE(finishOk) << "recording " << recording << " of " << kRecordings << ": " << finishMessage;
        EXPECT_EQ(recorder.GetStats().EncodedVideoFrames, kFrames) << "recording " << recording << " of " << kRecordings;
        if (HasFailure())
            return;
    }
}

TEST(VideoCodecNames, TheCaseOfAnExtensionOrACodecNameDoesNotChangeTheCodec)
{
    EXPECT_EQ(GuessCodecForMoviePath("C:/Captures/Take.MOV"), VideoCodec::ProRes422);
    EXPECT_EQ(GuessCodecForMoviePath("C:/Captures/Take.H265"), VideoCodec::HEVC);
    EXPECT_EQ(ParseVideoCodecName("ProRes4444"), VideoCodec::ProRes4444);
}
