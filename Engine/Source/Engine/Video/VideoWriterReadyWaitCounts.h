#pragma once

// The macOS video writer's ready-wait counts and its test failure, beside VideoWriter.mm so that its
// tests reach them. Both exist where GE_DEBUG_INSTRUMENTATION is 1 (Debug, DebugFast), never in Release.

#include <cstdint>

namespace GameEngine::Video
{

/// Waits on one thread for an encoder input to accept more media data. A wakeup reads the input's
/// flag again; a recheck hit is a wakeup that found the input ready without a change signal.
struct VideoWriterReadyWaitCounts
{
    uint32_t Waits = 0;
    uint32_t Wakeups = 0;
    uint32_t RecheckHits = 0;
};

/// What SetVideoWriterFailureForTest makes a writer's WriteFrame do at one frame.
enum class VideoWriterTestFailure : uint8_t
{
    None,
    ReadyTimeout, ///< Fails as a ready wait that ran out does, without waiting; the writer keeps writing.
    CancelWriter, ///< Cancels the AVAssetWriter, then writes: the ready wait meets a stopped writer.
    AudioReadyTimeout, ///< WriteAudio's ReadyTimeout; its index is the audio frame the write starts at.
    CancelAtClose, ///< Close cancels the writer after its status read, before its finish calls.
};

#if GE_DEBUG_INSTRUMENTATION
/// Counts the calling thread's ready waits into `counts`; null stops it.
void SetVideoWriterReadyWaitCountsForTest(VideoWriterReadyWaitCounts* counts);
/// Makes the next WriteFrame of any writer at frame `frameIndex` (0 = the first) do `failure`,
/// once. Process-wide, not per thread: the recorder writes on a pool thread. None clears it.
/// CancelAtClose applies to the next Close of any writer instead; `frameIndex` is not used.
void SetVideoWriterFailureForTest(VideoWriterTestFailure failure, int64_t frameIndex);
#endif

} // namespace GameEngine::Video
