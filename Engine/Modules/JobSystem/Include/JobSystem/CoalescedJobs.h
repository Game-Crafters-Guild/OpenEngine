#pragma once

#include "JobSystem/TaskHandle.h"
#include "JobSystem/Types.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/FlatMap.h"
#include "Types/FunctionRef.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <optional>
#include <utility>

namespace JobSystem {

/// @brief At most one job a key on a pool, where the newest request wins; Key is ordered by operator<. Each update
/// calls TakeFinished first, so a result that finished before the update shows in it; then its Request and Abort
/// calls; then StartWaitingRequests on every path out. A waiting request then starts from the update's newest inputs.
template <typename Key, typename Result>
class CoalescedJobs
{
  public:
    /// Threading: one caller at a time calls every member, in the order its frame sets; the thread may change. A job
    /// runs on a pool worker and touches only its captures, its result and `abort`; it captures no pointer to the owner
    /// of this object. Each pool outlives this object. Only WaitForRunningJobsForTests waits for a job.
    using Job = Function<Result(const std::atomic<bool>& abort)>;

    CoalescedJobs() = default;
    CoalescedJobs(const CoalescedJobs&) = delete;
    CoalescedJobs& operator=(const CoalescedJobs&) = delete;
    ~CoalescedJobs() { AbortAll(); }

    /// Starts a job of `key` when none runs and TakeFinished is not delivering, and drops the key's waiting request;
    /// else replaces the waiting request. `makeJob` builds the job's inputs on the caller when the request starts and
    /// may return an empty Job (work done in place), which leaves the key free. It must not call this object or throw.
    void Request(WorkStealingThreadPool& pool, const Key& key, Function<Job()> makeJob)
    {
        assert(!m_MakingJob && "CoalescedJobs::Request called from makeJob");
        Slot& slot = m_Slots.GetOrInsert(key);
        if (slot.Running || m_Delivering)
        {
            slot.Waiting = std::move(makeJob);
            slot.WaitingPool = &pool;
            return;
        }
        slot.Waiting = nullptr;
        Start(slot, pool, std::move(makeJob));
        if (!slot.Running) m_Slots.Erase(key);
    }

    /// Delivers each finished result of a key not aborted once and frees the key of each job that ended without one
    /// (the pool refused it, cancelled it or it threw). It starts no request. `deliver` may call Request and Abort,
    /// not TakeFinished or StartWaitingRequests; its requests wait. Idle, it costs one size check.
    /// @return The jobs that ended, with a result or without one: their keys are free unless a request waits.
    std::size_t TakeFinished(GameEngine::FunctionRef<void(const Key&, Result&&)> deliver)
    {
        assert(!m_MakingJob && "CoalescedJobs::TakeFinished called from makeJob");
        assert(!m_Delivering && "CoalescedJobs::TakeFinished called from deliver");
        if (m_Slots.Empty()) return 0;
        m_Ended.clear();
        for (const auto& [key, slot] : m_Slots)
        {
            // A free key with a waiting request here means the last update skipped StartWaitingRequests.
            assert((slot.Running || !slot.Waiting) &&
                   "CoalescedJobs: StartWaitingRequests was not called after TakeFinished");
            if (slot.Running && HasEnded(slot)) m_Ended.push_back(key);
        }
        m_Delivering = true;
        for (const Key& key : m_Ended)
        {
            // deliver may add a key, which moves the slots, so each slot is found again after it; the block stays.
            Block& block = *m_Slots.Find(key)->Running;
            if (block.Value && !block.Abort.load(std::memory_order_relaxed)) deliver(key, std::move(*block.Value));
            Slot& slot = *m_Slots.Find(key);
            slot.Running.reset();
            slot.Task = TaskHandle{};
        }
        m_Delivering = false;
        m_Slots.EraseIf([](const Key&, const Slot& slot) { return !slot.Running && !slot.Waiting; });
        return m_Ended.size();
    }

    /// Starts the waiting request of each key whose job ended and was taken. Idle, it costs one size check.
    void StartWaitingRequests()
    {
        assert(!m_MakingJob && "CoalescedJobs::StartWaitingRequests called from makeJob");
        assert(!m_Delivering && "CoalescedJobs::StartWaitingRequests called from deliver");
        if (m_Slots.Empty()) return;
        for (auto& [key, slot] : m_Slots)
            if (!slot.Running && slot.Waiting)
                Start(slot, *slot.WaitingPool, std::exchange(slot.Waiting, nullptr));
        m_Slots.EraseIf([](const Key&, const Slot& slot) { return !slot.Running && !slot.Waiting; });
    }

    /// Drops the waiting request of `key` and flags its running job, whose result is never delivered; a job the pool
    /// has not started never runs. The key frees when that job ends.
    void Abort(const Key& key)
    {
        assert(!m_MakingJob && "CoalescedJobs::Abort called from makeJob");
        if (Slot* slot = m_Slots.Find(key)) AbortSlot(*slot);
    }

    void AbortAll()
    {
        assert(!m_MakingJob && "CoalescedJobs::AbortAll called from makeJob");
        for (auto& [key, slot] : m_Slots) AbortSlot(slot);
    }

    /// True while a job of `key` runs, aborted or not, its end is not taken yet, or a request of `key` waits. After
    /// TakeFinished, the key of a job that ended with no result (refused, cancelled or thrown) is free.
    bool IsBusy(const Key& key) const
    {
        const Slot* slot = m_Slots.Find(key);
        return slot && (slot->Running || slot->Waiting);
    }

    /// Blocks until every job started so far has ended. For tests; never on a pool worker.
    void WaitForRunningJobsForTests()
    {
        for (auto& [key, slot] : m_Slots)
            if (slot.Running && slot.Task.IsValid()) slot.Task.Wait();
    }

  private:
    // What a job shares with its key: the job writes Value, then sets Ran; the caller reads Value once Ran is set.
    struct Block
    {
        std::atomic<bool> Abort{false};
        std::atomic<bool> Ran{false};
        std::optional<Result> Value;
    };

    struct Slot
    {
        SharedPtr<Block> Running; // null when no job of the key runs
        TaskHandle Task;
        Function<Job()> Waiting; // empty when no request waits
        WorkStealingThreadPool* WaitingPool = nullptr;
    };

    // A job ended when it ran, or when it never will: no handle (the pool refused it), cancelled, or it threw.
    static bool HasEnded(const Slot& slot)
    {
        return slot.Running->Ran.load(std::memory_order_acquire) || slot.Task.IsDone();
    }

    void Start(Slot& slot, WorkStealingThreadPool& pool, Function<Job()> makeJob)
    {
        m_MakingJob = true;
        Job job = makeJob();
        m_MakingJob = false;
        if (!job) return;
        auto block = MakeShared<Block>();
        slot.Task = pool.Submit([block, run = std::move(job)]() mutable {
            // A job aborted before it started does not run.
            if (!block->Abort.load(std::memory_order_relaxed)) block->Value.emplace(run(block->Abort));
            block->Ran.store(true, std::memory_order_release);
        });
        slot.Running = std::move(block);
    }

    static void AbortSlot(Slot& slot)
    {
        slot.Waiting = nullptr;
        if (!slot.Running) return;
        slot.Running->Abort.store(true, std::memory_order_relaxed);
        if (slot.Task.IsValid()) slot.Task.Cancel();
    }

    GameEngine::FlatMap<Key, Slot> m_Slots;
    // The keys whose job ended, gathered by TakeFinished before it delivers; kept to reuse its capacity.
    Vector<Key> m_Ended;
    bool m_Delivering = false;
    // True while a makeJob runs. A call into this object from it could move the slot that Start writes.
    bool m_MakingJob = false;
};

} // namespace JobSystem
