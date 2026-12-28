#include "MetalSubmitQueue.h"

#include "Logger/Logger.h"

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>

namespace GameEngine
{
namespace Rendering
{

namespace
{
constexpr std::chrono::seconds kWaitSlice{1};
constexpr int kWaitWarnAfterSlices = 5;

// The first wait whose event has not reached its value, or null when every wait is met.
const MetalSubmitQueue::EventSignal* FirstUnmetWait(const MetalSubmitQueue::Submit& submit)
{
    for (const MetalSubmitQueue::EventSignal& wait : submit.Waits)
    {
        if (wait.Event->signaledValue() < wait.Value)
        {
            return &wait;
        }
    }
    return nullptr;
}
} // namespace

// The timeline bookkeeping that the queue and its completed handlers share. Each handler keeps it
// alive, so a handler that runs after Stop touches only this state. It holds a reference to the event.
struct MetalSubmitQueue::TimelineState
{
    explicit TimelineState(MTL::SharedEvent* event) : Event(event->retain()) {}
    ~TimelineState() { Event->release(); }

    void OnBufferCompleted();

    std::mutex Mutex;
    MTL::SharedEvent* Event = nullptr;
    uint32_t BuffersInFlight = 0; // committed timeline buffers whose handler has not run
    uint64_t CommittedValue = 0;
    bool SkipNextSignal = false;
};

void MetalSubmitQueue::TimelineState::OnBufferCompleted()
{
    std::lock_guard<std::mutex> lock(Mutex);
    if (--BuffersInFlight != 0u)
    {
        return;
    }
    // No committed timeline buffer is in flight, so no GPU signal can land between this read and this set,
    // and the value only goes up. A value that its buffer did not signal is reached here.
    if (Event->signaledValue() < CommittedValue)
    {
        Event->setSignaledValue(CommittedValue);
    }
}

// The held submits and what commits them. At most one notification is armed: for the first unmet wait of the front
// submit. Its block holds a reference, so a block that runs after Stop touches only this state.
struct MetalSubmitQueue::State
{
    State(MTL::CommandQueue* queue, MTL::SharedEvent* timeline);
    ~State() { Listener->release(); }

    void Commit(Submit& submit);
    // On the listener's queue: commits the front submits whose waits are met, then arms the next unmet wait. It holds
    // the mutex only to take a submit, never across a commit, so an Enqueue never waits for a commit made here.
    static void CommitReady(const std::shared_ptr<State>& state);
    static void Arm(const std::shared_ptr<State>& state, const EventSignal& wait);

    MTL::CommandQueue* Queue = nullptr;
    // Shared with the completed handlers of the timeline buffers. Lock order: Mutex, then its mutex.
    std::shared_ptr<TimelineState> Timeline;
    MTL::SharedEventListener* Listener = nullptr; // runs the notification blocks on the dispatch queue that it owns
    std::mutex Mutex;
    std::condition_variable IdleCv;
    std::deque<Submit> Held;
    bool Committing = false; // a notification block commits a submit that it took from Held
};

MetalSubmitQueue::State::State(MTL::CommandQueue* queue, MTL::SharedEvent* timeline)
    : Queue(queue),
      Timeline(timeline != nullptr ? std::make_shared<TimelineState>(timeline) : nullptr),
      Listener(MTL::SharedEventListener::alloc()->init())
{
}

MetalSubmitQueue::~MetalSubmitQueue()
{
    Stop();
}

void MetalSubmitQueue::Start(MTL::CommandQueue* queue, MTL::SharedEvent* timeline)
{
    m_State = std::make_shared<State>(queue, timeline);
}

void MetalSubmitQueue::Stop()
{
    Flush();
    m_State.reset();
}

void MetalSubmitQueue::SkipNextTimelineSignalForTesting()
{
    assert(m_State != nullptr && "MetalSubmitQueue::SkipNextTimelineSignalForTesting runs only between Start and Stop");
    std::lock_guard<std::mutex> lock(m_State->Mutex);
    if (m_State->Timeline == nullptr)
    {
        return;
    }
    std::lock_guard<std::mutex> timelineLock(m_State->Timeline->Mutex);
    m_State->Timeline->SkipNextSignal = true;
}

uint64_t MetalSubmitQueue::Enqueue(Submit&& submit)
{
    assert(m_State != nullptr && "MetalSubmitQueue::Enqueue runs only between Start and Stop");
    EventSignal unmet;
    uint64_t assignedTimelineValue = 0u;
    {
        std::lock_guard<std::mutex> lock(m_State->Mutex);
        // Values are taken under the lock, so value order is commit order and the GPU signals them in order.
        if (m_State->Timeline != nullptr && submit.AdvancesTimeline && !submit.Buffers.Empty())
        {
            submit.TimelineValue = m_LastTimelineValue.load(std::memory_order_relaxed) + 1u;
            m_LastTimelineValue.store(submit.TimelineValue, std::memory_order_release);
            assignedTimelineValue = submit.TimelineValue;
        }
        // Behind a held submit, or one that a notification block commits, a submit waits its turn in FIFO order.
        if (!m_State->Held.empty() || m_State->Committing)
        {
            m_State->Held.push_back(std::move(submit));
            return assignedTimelineValue;
        }
        // Inline fast path: an idle FIFO and no unmet wait. It commits under the lock, so a concurrent Enqueue
        // cannot reorder.
        const EventSignal* wait = FirstUnmetWait(submit);
        if (wait == nullptr)
        {
            m_State->Commit(submit);
            return assignedTimelineValue;
        }
        unmet = *wait;
        m_State->Held.push_back(std::move(submit));
    }
    State::Arm(m_State, unmet);
    return assignedTimelineValue;
}

void MetalSubmitQueue::Flush()
{
    if (m_State == nullptr)
    {
        return;
    }
    State& state = *m_State;
    std::unique_lock<std::mutex> lock(state.Mutex);
    int slices = 0;
    while (!state.IdleCv.wait_for(lock, kWaitSlice, [&state]() { return state.Held.empty() && !state.Committing; }))
    {
        const EventSignal* wait = state.Held.empty() ? nullptr : FirstUnmetWait(state.Held.front());
        if (++slices == kWaitWarnAfterSlices && wait != nullptr)
        {
            Logger::Log::Warning("MetalSubmitQueue: still waiting on event value {} after {}s", wait->Value, slices);
        }
    }
}

void MetalSubmitQueue::State::CommitReady(const std::shared_ptr<State>& state)
{
    std::unique_lock<std::mutex> lock(state->Mutex);
    while (!state->Held.empty())
    {
        if (const EventSignal* wait = FirstUnmetWait(state->Held.front()))
        {
            const EventSignal unmet = *wait;
            state->Committing = false;
            lock.unlock();
            Arm(state, unmet);
            return;
        }
        Submit submit = std::move(state->Held.front());
        state->Held.pop_front();
        state->Committing = true;
        lock.unlock();
        state->Commit(submit);
        lock.lock();
    }
    state->Committing = false;
    state->IdleCv.notify_all();
}

void MetalSubmitQueue::State::Arm(const std::shared_ptr<State>& state, const EventSignal& wait)
{
    // Metal runs the block on the listener's queue once the event reaches the value, also when it already has.
    std::shared_ptr<State> held = state;
    wait.Event->notifyListener(state->Listener, wait.Value, ^(MTL::SharedEvent*, uint64_t) { CommitReady(held); });
}

void MetalSubmitQueue::State::Commit(Submit& submit)
{
    // Commit runs on the thread that calls Enqueue, or in a notification block on the listener's queue. Of the calling
    // threads, only the one that began the frame has a pool, until it ends. This pool releases the signal buffer.
    const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
    for (const EventSignal& wait : submit.Waits)
    {
        wait.Event->release();
    }
    if (submit.TimelineValue != 0u)
    {
        // Commit runs one submit at a time in value order, so the committed value only goes up.
        TimelineState& timeline = *Timeline;
        bool skipSignal = false;
        {
            std::lock_guard<std::mutex> lock(timeline.Mutex);
            ++timeline.BuffersInFlight;
            timeline.CommittedValue = submit.TimelineValue;
            skipSignal = std::exchange(timeline.SkipNextSignal, false);
        }
        MTL::CommandBuffer* last = submit.Buffers[submit.Buffers.Size() - 1u];
        if (!skipSignal)
        {
            last->encodeSignalEvent(timeline.Event, submit.TimelineValue);
        }
        last->addCompletedHandler([shared = Timeline](MTL::CommandBuffer*) { shared->OnBufferCompleted(); });
    }
    for (MTL::CommandBuffer* buffer : submit.Buffers)
    {
        buffer->commit();
        buffer->release();
    }
    if (!submit.Signals.Empty() && Queue != nullptr)
    {
        MTL::CommandBuffer* signalBuffer = Queue->commandBuffer();
        if (signalBuffer != nullptr)
        {
            for (const EventSignal& signal : submit.Signals)
            {
                signalBuffer->encodeSignalEvent(signal.Event, signal.Value);
            }
            signalBuffer->commit();
        }
        for (const EventSignal& signal : submit.Signals)
        {
            signal.Event->release();
        }
    }
    submit.Waits.Clear();
    submit.Buffers.Clear();
    submit.Signals.Clear();
}

} // namespace Rendering
} // namespace GameEngine
