#include "Video/AsyncVideoRecorder.h"

#include "JobSystem/JobChannel.h"
#include "Logger/Logger.h"

#include <condition_variable>
#include <deque>
#include <algorithm>
#include <mutex>
#include <utility>

namespace GameEngine::Video
{

namespace
{
enum class RecorderItemType
{
    Video,
    Audio,
    Finish,
    Cancel
};

struct RecorderItem
{
    RecorderItemType type = RecorderItemType::Video;
    OwnedVideoFrame video;
    OwnedAudioSamples audio;
    OwnedVideoFrame endFadeFrame;
    std::string message;
    AsyncVideoRecorder::FinishCallback callback;
};

bool IsValidVideoFrame(const OwnedVideoFrame& frame)
{
    return !frame.Pixels.empty() && frame.Width > 0 && frame.Height > 0 && frame.StrideBytes > 0;
}

bool IsValidAudioSamples(const OwnedAudioSamples& audio)
{
    return !audio.Samples.empty() && audio.FrameCount > 0 && audio.Channels > 0 && audio.SampleRate > 0;
}

std::string FormatAudioSpec(uint32_t channels, uint32_t sampleRate)
{
    return std::to_string(channels) + "ch " + std::to_string(sampleRate) + "Hz";
}

// The recording whose producer is inside its encode channel's Enqueue on this thread, else null. An inline pool, or a
// pool whose shutdown has started, runs the recording's encode job there, on the producer's thread.
thread_local const void* t_RecordingInsideEnqueue = nullptr;

// Marks a recording as the one whose producer is inside Enqueue on this thread, and restores the outer mark at the end.
struct RecordingInsideEnqueueScope
{
    explicit RecordingInsideEnqueueScope(const void* recording) : outer(t_RecordingInsideEnqueue)
    {
        t_RecordingInsideEnqueue = recording;
    }
    ~RecordingInsideEnqueueScope() { t_RecordingInsideEnqueue = outer; }
    RecordingInsideEnqueueScope(const RecordingInsideEnqueueScope&) = delete;
    RecordingInsideEnqueueScope& operator=(const RecordingInsideEnqueueScope&) = delete;

    const void* const outer;
};
} // namespace

// The encode job holds a shared_ptr to this state, so a job that is still queued or running when the recorder goes
// keeps it alive. `encoding` is set while the recording's encode job is queued or running.
struct AsyncVideoRecorder::Impl : std::enable_shared_from_this<AsyncVideoRecorder::Impl>
{
    Impl(JobSystem::JobChannel& channel, size_t maxQueuedItems)
        : encodeChannel(channel)
        , maxQueuedItems(std::max<size_t>(1, maxQueuedItems))
    {
    }

    bool Start(VideoWriterOptions startOptions, const AsyncVideoRecorderOptions& recorderOptions, std::string* outError)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if ((running && !finalized) || encoding)
        {
            if (outError)
            {
                *outError = "Recorder is already running.";
            }
            return false;
        }

        options = std::move(startOptions);
        onQueueExhausted = recorderOptions.OnQueueExhausted;
        queue.clear();
        pendingAudio.clear();
        queuedVideoFrames = 0;
        submittedVideoFrames = 0;
        encodedVideoFrames = 0;
        submittedAudioChunks = 0;
        encodedAudioChunks = 0;
        droppedVideoFrames = 0;
        droppedAudioChunks = 0;
        maxObservedQueuedItems = 0;
        lastError.clear();
        failed = false;
        running = true;
        finishing = false;
        finalized = false;
        cancelRequested = false;
        writerOpened = false;
        expectedAudioChannels = options.audioChannels;
        expectedAudioSampleRate = options.audioSampleRate;
        movieWriter = std::make_unique<VideoWriter>();
        return true;
    }

    SubmitResult SubmitVideoFrame(OwnedVideoFrame& frame)
    {
        if (!IsValidVideoFrame(frame))
        {
            return SubmitResult::Rejected;
        }

        std::unique_lock<std::mutex> lock(mutex);
        // A failed writer is terminal — nothing submitted after it can reach a
        // file — so acceptance stops here. Rejected (never QueueFull) is what
        // tells the host to end the capture instead of retrying forever; a host
        // that kept submitting would pay full capture cost for discarded frames.
        // `running` deliberately stays set: Finish() early-returns on !running
        // and would never queue its item, so the failure text would go unreported.
        if (!running || failed || finishing || finalized || cancelRequested)
        {
            return SubmitResult::Rejected;
        }
        // A full queue is transient backpressure: leave the frame untouched so the
        // caller can retry it next poll. Dropping it here would lose footage; aborting
        // would end the recording on a momentary encoder stall.
        if (queue.size() >= maxQueuedItems)
        {
            return SubmitResult::QueueFull;
        }

        RecorderItem item{};
        item.type = RecorderItemType::Video;
        item.video = std::move(frame);
        ++queuedVideoFrames;
        ++submittedVideoFrames;
        PushAndStartEncoding(std::move(item), lock);
        return SubmitResult::Accepted;
    }

    SubmitResult SubmitAudioSamples(OwnedAudioSamples& audio)
    {
        if (!IsValidAudioSamples(audio))
        {
            return SubmitResult::Rejected;
        }

        std::unique_lock<std::mutex> lock(mutex);
        if (!running || failed || finishing || finalized || cancelRequested)
        {
            return SubmitResult::Rejected;
        }

        // A format mismatch is bad data, not backpressure: drop it and report.
        if (audio.Channels != expectedAudioChannels || audio.SampleRate != expectedAudioSampleRate)
        {
            lastError = "Audio format mismatch: expected " + FormatAudioSpec(expectedAudioChannels, expectedAudioSampleRate) +
                        ", got " + FormatAudioSpec(audio.Channels, audio.SampleRate);
            ++droppedAudioChunks;
            if (onQueueExhausted)
            {
                onQueueExhausted();
            }
            return SubmitResult::Rejected;
        }

        // A full queue is transient backpressure: leave the samples untouched so the
        // caller can buffer and retry. Dropping here would tear holes in the audio.
        if (queue.size() >= maxQueuedItems)
        {
            return SubmitResult::QueueFull;
        }

        RecorderItem item{};
        item.type = RecorderItemType::Audio;
        item.audio = std::move(audio);
        ++submittedAudioChunks;
        PushAndStartEncoding(std::move(item), lock);
        return SubmitResult::Accepted;
    }

    bool CanAcceptVideoFrame() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return running && !failed && !finishing && !finalized && !cancelRequested &&
               queue.size() < maxQueuedItems;
    }

    void Finish(OwnedVideoFrame endFadeFrame, std::string successMessage, FinishCallback callback, bool wait,
                bool trimPendingFrames)
    {
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!running || finalized)
            {
                if (callback)
                {
                    callback(!failed, failed ? lastError : successMessage);
                }
                return;
            }
            if (finishing)
            {
                // A finish request is already queued; callers may still wait for it.
                callback = nullptr;
            }
            else
            {
                if (trimPendingFrames)
                {
                    queue.clear();
                    queuedVideoFrames = 0;
                }

                finishing = true;
                RecorderItem item{};
                item.type = RecorderItemType::Finish;
                item.endFadeFrame = std::move(endFadeFrame);
                item.message = std::move(successMessage);
                item.callback = std::move(callback);
                PushAndStartEncoding(std::move(item), lock);
            }
        }

        if (wait)
        {
            WaitUntilEncodingEnds();
        }
    }

    void CancelAndWait()
    {
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!running && finalized)
            {
                // Nothing to do; the last encode job has already handled the recording's end.
            }
            else
            {
                cancelRequested = true;
                finishing = true;
                queue.clear();
                queuedVideoFrames = 0;
                RecorderItem item{};
                item.type = RecorderItemType::Cancel;
                PushAndStartEncoding(std::move(item), lock);
            }
        }
        WaitUntilEncodingEnds();
    }

    void WaitForFinalization()
    {
        WaitUntilEncodingEnds();
    }

    bool IsFinalized() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return finalized;
    }

    AsyncVideoRecorderStats GetStats() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        AsyncVideoRecorderStats stats{};
        stats.QueuedItems = queue.size();
        stats.QueuedVideoFrames = queuedVideoFrames;
        stats.MaxQueuedItems = maxObservedQueuedItems;
        stats.SubmittedVideoFrames = submittedVideoFrames;
        stats.EncodedVideoFrames = encodedVideoFrames;
        stats.SubmittedAudioChunks = submittedAudioChunks;
        stats.EncodedAudioChunks = encodedAudioChunks;
        stats.DroppedVideoFrames = droppedVideoFrames;
        stats.DroppedAudioChunks = droppedAudioChunks;
        stats.Running = running;
        stats.Finishing = finishing;
        stats.Finalized = finalized;
        stats.Failed = failed;
        stats.LastError = lastError;
        return stats;
    }

    // `lock` holds `mutex` and is released here. The first item of a recording queues its encode job; the job takes
    // each later item. The job is queued with no lock held, because an inline pool, or a pool that shuts down, runs it
    // inside Enqueue.
    void PushAndStartEncoding(RecorderItem item, std::unique_lock<std::mutex>& lock)
    {
        queue.push_back(std::move(item));
        maxObservedQueuedItems = std::max(maxObservedQueuedItems, queue.size());
        const bool startEncoding = !encoding;
        encoding = true;
        lock.unlock();
        itemQueuedOrEncodingEnded.notify_all();
        if (startEncoding)
        {
            EnqueueEncodeJob();
        }
    }

    // Enqueue, not Submit: a queued job runs also when the pool shuts down, so a quit still closes the movie file.
    void EnqueueEncodeJob()
    {
        const RecordingInsideEnqueueScope insideEnqueue(this);
        encodeChannel.Enqueue([state = shared_from_this()] { state->EncodeRecording(); });
    }

    void WaitUntilEncodingEnds()
    {
        std::unique_lock<std::mutex> lock(mutex);
        itemQueuedOrEncodingEnded.wait(lock, [this]() { return !encoding; });
    }

    // The recording's encode job: writes the items in submission order, from the writer's open to its close, on one
    // thread (the Windows Media Foundation encoder needs its open and its close on one thread), and waits for the
    // next item between them. A job that runs inside its own producer's Enqueue (an inline pool, or a pool that shuts
    // down) cannot wait for that producer: it writes the queued items and ends, and the next item queues a new job.
    void EncodeRecording()
    {
        const bool runsInsideItsEnqueue = t_RecordingInsideEnqueue == this;
        for (;;)
        {
            RecorderItem item{};
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (runsInsideItsEnqueue && queue.empty())
                {
                    encoding = false;
                    break;
                }
                itemQueuedOrEncodingEnded.wait(lock, [this]() { return !queue.empty(); });
                item = std::move(queue.front());
                queue.pop_front();
                if (item.type == RecorderItemType::Video && queuedVideoFrames > 0)
                {
                    --queuedVideoFrames;
                }
            }

            if (WriteItem(std::move(item)))
            {
                // The recording is over: a cancel queued behind its finish has nothing left to do.
                std::lock_guard<std::mutex> lock(mutex);
                queue.clear();
                queuedVideoFrames = 0;
                encoding = false;
                break;
            }
        }
        itemQueuedOrEncodingEnded.notify_all();
    }

    // Returns true when the item ends the recording.
    bool WriteItem(RecorderItem item)
    {
        switch (item.type)
        {
        case RecorderItemType::Video:
            HandleVideo(*movieWriter, std::move(item.video));
            return false;
        case RecorderItemType::Audio:
            HandleAudio(*movieWriter, std::move(item.audio));
            return false;
        case RecorderItemType::Finish:
            HandleFinish(*movieWriter, std::move(item.endFadeFrame), std::move(item.message), std::move(item.callback));
            movieWriter.reset();
            return true;
        case RecorderItemType::Cancel:
            if (movieWriter->IsOpen())
            {
                movieWriter->Close();
            }
            movieWriter.reset();
            MarkFinalized(false, "Recording canceled.");
            return true;
        }
        return false;
    }

    void HandleVideo(VideoWriter& writer, OwnedVideoFrame frame)
    {
        // After a failure the writer takes nothing more: a later frame would take the failed
        // frame's place on the timeline, and a stalled encoder would hold each one for the
        // whole ready wait.
        if (DropVideoFrameIfFailed())
        {
            return;
        }
        if (!EnsureWriterOpen(writer, frame.Width, frame.Height))
        {
            return;
        }

        DrainPendingAudio(writer);
        // An audio write of the drain can fail too: the frame is then discarded as above.
        if (DropVideoFrameIfFailed())
        {
            return;
        }

        if (!WriteVideoFrame(writer, frame))
            return;
    }

    void HandleAudio(VideoWriter& writer, OwnedAudioSamples audio)
    {
        // Audio after a failure is discarded too, uncounted: DroppedAudioChunks counts format
        // mismatches only.
        if (HasFailed())
        {
            return;
        }
        if (!writerOpened)
        {
            constexpr size_t kMaxPendingAudioBytes = 10 * 1024 * 1024;
            size_t currentBytes = 0;
            for (const auto& pending : pendingAudio)
            {
                currentBytes += pending.Samples.size() * sizeof(float);
            }

            if (currentBytes + audio.Samples.size() * sizeof(float) > kMaxPendingAudioBytes)
            {
                MarkFailed("Too much audio submitted before first video frame (exceeds 10MB buffer)");
                return;
            }
            pendingAudio.push_back(std::move(audio));
            return;
        }
        WriteAudio(writer, audio);
    }

    void HandleFinish(VideoWriter& writer,
                      OwnedVideoFrame endFadeFrame,
                      std::string successMessage,
                      FinishCallback callback)
    {
        bool ok = true;
        std::string message = std::move(successMessage);
        {
            std::lock_guard<std::mutex> lock(mutex);
            ok = !failed;
            // A failed recording reports its failure text, never the success
            // message the caller optimistically passed in.
            if (!ok && !lastError.empty())
            {
                message = lastError;
            }
        }

        if (writer.IsOpen())
        {
            DrainPendingAudio(writer);
            if (ok && IsValidVideoFrame(endFadeFrame) && !writer.ExtendToTimestamp(endFadeFrame.TimestampSeconds))
            {
                ok = false;
                message = "Movie finalization failed: " + writer.GetLastError();
            }
            if (ok && IsValidVideoFrame(endFadeFrame))
            {
                VideoFrameView view{};
                view.Pixels = endFadeFrame.Pixels.data();
                view.Width = endFadeFrame.Width;
                view.Height = endFadeFrame.Height;
                view.StrideBytes = endFadeFrame.StrideBytes;
                view.Format = endFadeFrame.Format;
                view.TimestampSeconds = endFadeFrame.TimestampSeconds;
                if (!writer.WriteEndFade(view))
                {
                    ok = false;
                    message = "Movie finalization failed: " + writer.GetLastError();
                }
            }

            if (!writer.Close())
            {
                ok = false;
                message = "Movie finalization failed: " + writer.GetLastError();
            }
        }

        MarkFinalized(ok, message);
        if (callback)
        {
            callback(ok, message);
        }
    }

    bool EnsureWriterOpen(VideoWriter& writer, uint32_t width, uint32_t height)
    {
        if (writerOpened)
        {
            return true;
        }

        VideoWriterOptions openOptions = options;
        openOptions.width = width;
        openOptions.height = height;
        if (openOptions.codec == VideoCodec::Auto)
        {
            openOptions.codec = GuessCodecForMoviePath(openOptions.path);
        }

        if (!writer.Open(openOptions))
        {
            MarkFailed("Movie capture failed: " + writer.GetLastError(), /*lostVideoFrame=*/true);
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            options = openOptions;
            writerOpened = true;
        }
        return true;
    }

    bool WriteVideoFrame(VideoWriter& writer, const OwnedVideoFrame& frame)
    {
        VideoFrameView view{};
        view.Pixels = frame.Pixels.data();
        view.Width = frame.Width;
        view.Height = frame.Height;
        view.StrideBytes = frame.StrideBytes;
        view.Format = frame.Format;
        view.TimestampSeconds = frame.TimestampSeconds;
        if (!writer.WriteFrame(view))
        {
            MarkFailed("Movie capture failed: " + writer.GetLastError(), /*lostVideoFrame=*/true);
            return false;
        }

        std::lock_guard<std::mutex> lock(mutex);
        ++encodedVideoFrames;
        return true;
    }

    void DrainPendingAudio(VideoWriter& writer)
    {
        while (!pendingAudio.empty())
        {
            OwnedAudioSamples audio = std::move(pendingAudio.front());
            pendingAudio.pop_front();
            if (HasFailed())
            {
                continue;
            }
            WriteAudio(writer, audio);
        }
    }

    void WriteAudio(VideoWriter& writer, const OwnedAudioSamples& audio)
    {
        if (!IsValidAudioSamples(audio))
        {
            return;
        }

        AudioFrameView view{};
        view.Samples = audio.Samples.data();
        view.FrameCount = audio.FrameCount;
        view.Channels = audio.Channels;
        view.SampleRate = audio.SampleRate;
        if (!writer.WriteAudio(view))
        {
            MarkFailed("Movie audio failed: " + writer.GetLastError());
            return;
        }

        std::lock_guard<std::mutex> lock(mutex);
        ++encodedAudioChunks;
    }

    // `lostVideoFrame`: the failure lost the frame being opened or written; it counts as dropped.
    void MarkFailed(std::string error, bool lostVideoFrame = false)
    {
        std::lock_guard<std::mutex> lock(mutex);
        failed = true;
        lastError = std::move(error);
        if (lostVideoFrame)
        {
            ++droppedVideoFrames;
        }
    }

    bool HasFailed() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return failed;
    }

    // True after a failure: the frame is discarded unwritten and counted as dropped.
    bool DropVideoFrameIfFailed()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!failed)
        {
            return false;
        }
        ++droppedVideoFrames;
        return true;
    }

    void MarkFinalized(bool ok, const std::string& message)
    {
        std::lock_guard<std::mutex> lock(mutex);
        failed = failed || !ok;
        if (!ok && lastError.empty())
        {
            lastError = message;
        }
        running = false;
        finishing = false;
        finalized = true;
        queue.clear();
        pendingAudio.clear();
        queuedVideoFrames = 0;
    }

    JobSystem::JobChannel& encodeChannel;
    mutable std::mutex mutex;
    // Notified to all waiters at each push and at the end of each encode job. The encode job waits on it for an item,
    // and the waits of Finish, Cancel and WaitForFinalization wait on it for the job's end.
    std::condition_variable itemQueuedOrEncodingEnded;
    // Made by Start; read and written only by the recording's encode job.
    std::unique_ptr<VideoWriter> movieWriter;
    std::deque<RecorderItem> queue;
    std::deque<OwnedAudioSamples> pendingAudio;
    VideoWriterOptions options{};
    std::function<void()> onQueueExhausted;
    const size_t maxQueuedItems = 128;
    size_t queuedVideoFrames = 0;
    size_t maxObservedQueuedItems = 0;
    uint64_t submittedVideoFrames = 0;
    uint64_t encodedVideoFrames = 0;
    uint64_t submittedAudioChunks = 0;
    uint64_t encodedAudioChunks = 0;
    uint64_t droppedVideoFrames = 0;
    uint64_t droppedAudioChunks = 0;
    uint32_t expectedAudioChannels = 0;
    uint32_t expectedAudioSampleRate = 0;
    bool running = false;
    bool finishing = false;
    bool finalized = true;
    bool failed = false;
    bool cancelRequested = false;
    bool writerOpened = false;
    bool encoding = false;
    std::string lastError;
};

AsyncVideoRecorder::AsyncVideoRecorder(JobSystem::JobChannel& encodeChannel, size_t maxQueuedItems)
    : m_Impl(std::make_shared<Impl>(encodeChannel, maxQueuedItems))
{
}

AsyncVideoRecorder::~AsyncVideoRecorder()
{
    m_Impl->CancelAndWait();
}

bool AsyncVideoRecorder::Start(VideoWriterOptions options, const AsyncVideoRecorderOptions& recorderOptions, std::string* outError)
{
    return m_Impl->Start(std::move(options), recorderOptions, outError);
}

SubmitResult AsyncVideoRecorder::SubmitVideoFrame(OwnedVideoFrame& frame)
{
    return m_Impl->SubmitVideoFrame(frame);
}

SubmitResult AsyncVideoRecorder::SubmitAudioSamples(OwnedAudioSamples& audio)
{
    return m_Impl->SubmitAudioSamples(audio);
}

bool AsyncVideoRecorder::CanAcceptVideoFrame() const
{
    return m_Impl->CanAcceptVideoFrame();
}

void AsyncVideoRecorder::Finish(OwnedVideoFrame endFadeFrame, std::string successMessage, FinishCallback callback, bool wait,
                                bool trimPendingFrames)
{
    m_Impl->Finish(std::move(endFadeFrame), std::move(successMessage), std::move(callback), wait, trimPendingFrames);
}

void AsyncVideoRecorder::CancelAndWait()
{
    m_Impl->CancelAndWait();
}

void AsyncVideoRecorder::WaitForFinalization()
{
    m_Impl->WaitForFinalization();
}

bool AsyncVideoRecorder::IsFinalized() const
{
    return m_Impl->IsFinalized();
}

AsyncVideoRecorderStats AsyncVideoRecorder::GetStats() const
{
    return m_Impl->GetStats();
}

} // namespace GameEngine::Video
