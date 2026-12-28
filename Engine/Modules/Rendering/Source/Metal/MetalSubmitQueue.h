#pragma once

#include "Types/InlineVector.h"

#include <atomic>
#include <cstdint>
#include <memory>

#include <Metal/Metal.hpp>

namespace GameEngine
{
namespace Rendering
{

// Holds each submit on the CPU until its waits are met and commits it in FIFO order: an encoded wait stalls every
// later buffer on the queue and deadlocks when its signal is submitted later, which the timeline contract allows.
// A submit whose waits are met commits inline when the FIFO is idle; a held one commits from a shared event listener.
class MetalSubmitQueue
{
  public:
    struct EventSignal
    {
        MTL::SharedEvent* Event = nullptr;
        uint64_t Value = 0;
    };

    struct Submit
    {
        InlineVector<EventSignal, 8> Waits;             // retained
        InlineVector<MTL::CommandBuffer*, 8> Buffers;   // retained, uncommitted
        InlineVector<EventSignal, 8> Signals;           // retained
        // False for a frame-end buffer (present or finalize): it takes no timeline value, as Vulkan's offscreen frame end.
        bool AdvancesTimeline = true;
        uint64_t TimelineValue = 0; // set by Enqueue; zero when the submit signals no timeline value
    };

    ~MetalSubmitQueue();

    // With a timeline event (retained), each submit with buffers takes the next value in FIFO order and its last
    // buffer signals it on the GPU. When no committed timeline buffer is in flight and a value was not signalled
    // (a buffer that ended in error), the CPU sets the event to the newest committed value.
    void Start(MTL::CommandQueue* queue, MTL::SharedEvent* timeline = nullptr);
    // Blocks until every held submit has been committed. It does not wait for the GPU: a completed handler that runs
    // later touches only the timeline state it shares, which keeps the event alive.
    void Stop();
    // Test only: the next timeline submit does not encode its GPU signal, as a buffer that ends in error.
    void SkipNextTimelineSignalForTesting();
    // Takes ownership of the submit's retained references and returns its assigned
    // timeline value (0 when the submit does not advance the timeline).
    uint64_t Enqueue(Submit&& submit);
    // Blocks until every queued submit has been committed.
    void Flush();
    // The timeline value of the newest enqueued submit. It is kept across Stop and Start.
    uint64_t LastTimelineValue() const { return m_LastTimelineValue.load(std::memory_order_acquire); }

  private:
    struct TimelineState;
    struct State;

    // Made by Start and released by Stop. The listener's notification block holds a reference too.
    std::shared_ptr<State> m_State;
    std::atomic<uint64_t> m_LastTimelineValue{0}; // written under the state's mutex
};

} // namespace Rendering
} // namespace GameEngine
