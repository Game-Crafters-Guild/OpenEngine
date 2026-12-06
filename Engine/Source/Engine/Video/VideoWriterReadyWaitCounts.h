#pragma once

// The macOS video writer's ready-wait counts, beside VideoWriter.mm so that its tests reach them.
// The counting exists where GE_DEBUG_INSTRUMENTATION is 1 (Debug, DebugFast), never in Release.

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

#if GE_DEBUG_INSTRUMENTATION
/// Counts the calling thread's ready waits into `counts`; null stops it.
void SetVideoWriterReadyWaitCountsForTest(VideoWriterReadyWaitCounts* counts);
#endif

} // namespace GameEngine::Video
