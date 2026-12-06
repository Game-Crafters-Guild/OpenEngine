#pragma once

// JobCounter — caller-owned fork-join counter (slice 5, spec F16-F19).
//
// The ONE completion primitive for fire-and-wait work published with Run:
// the ECS wave joins and MaterialSystem's prewarm drain wait on it. A
// ParallelFor joins on its own run state instead (ParallelForCore.cpp).
//
// Contract (F16, normative):
//   - Add() at SUBMIT, on the submitting thread, BEFORE the task is
//     published. A Wait() issued after the submits on the same thread can
//     therefore never miss a task.
//   - Decrement() once per counted unit, on any thread, after the matching
//     Add(); a driver's completion thread is fine. A pool task's envelope
//     decrements from its completion path through a scope guard, so
//     exceptions always decrement.
//   - Zero-crossing = fetch_sub(acq_rel); a waiter observing zero with an
//     acquire load sees every task's writes (release sequence over the
//     counter RMWs) — task writes happen-before Wait() returns.
//   - The counter must reach zero before it is destroyed (Debug assert).
//     After Wait() returns it may be destroyed immediately or reused for
//     the next wave.
//   - Destruction license is SINGLE-consumer: exactly ONE thread may treat
//     its Wait() return as permission to destroy the counter. A second
//     concurrent external waiter can still be inside the condvar's wait
//     internals when the first destroys the counter — that is UB. Every
//     in-tree counter has a single joining thread; keep it that way, or
//     give the counter external lifetime that outlives all waiters.
//
// Stack-lifetime rationale (carried over VERBATIM from the pre-slice-5
// ParallelAlgorithms barrier; binding):
//   The decrement MUST happen under the mutex: the counter typically lives
//   on the waiting caller's stack, and the caller destroys it the moment it
//   observes count == 0. Decrementing outside the lock lets the waiter see
//   zero (and unwind) while this thread is still entering the notify
//   critical section — a use-after-free on the caller's stack. Holding the
//   mutex across the decrement means zero is only ever published from
//   inside the critical section, so the waiter's own mutex acquisition
//   orders the notifier's completion before any destruction. For the same
//   reason every zero observation that can lead to destruction (the Wait()
//   fast path included) is followed by an empty lock/unlock of the same
//   mutex before returning.
//
// Failure semantics (F19): there is NO per-task failure observation. A
// throwing task is logged, flips the sticky HasAnyFailed() flag (debug
// parity), and always decrements. This matches the pre-slice-5 ECS wave
// behavior, where nobody read HasFailed on wave handles (verified by audit).
// The flag is sticky WITHIN a counter lifetime unless Reset() re-arms it at
// quiescence — without Reset, a reused counter's later waves inherit an
// earlier wave's failure.

#include "JobSystem/ConcurrentQueue.h"
#include "JobSystem/TaskTypes.h"
#include "JobSystem/Types.h"
#include "Logger/Logger.h"
#include "Memory/FrameJoinedScope.h"

#include <atomic>
#include <cassert>
#include <concepts>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

namespace JobSystem
{

class JobCounter
{
  public:
    JobCounter() = default;

    ~JobCounter()
    {
        assert(m_Count.load(std::memory_order_acquire) == 0 &&
               "JobCounter destroyed with outstanding tasks — Wait() must complete first");
        // Dropping m_Jobs may be the queue's last user, which returns it for
        // reuse (ReleaseTaggedJobs) even while pool-side visits still hold
        // it: they find it empty, or running another counter's envelopes.
    }

    /**
     * @brief Count `n` tasks into the counter. F16: call at submit, on the
     * submitting thread, BEFORE publishing the tasks. Balanced by exactly one
     * Decrement() per counted task, on any thread.
     */
    void Add(uint32 n = 1)
    {
        m_Count.fetch_add(n, std::memory_order_seq_cst);
    }

    /**
     * @brief Release one counted unit: once per counted unit, on any thread,
     * after the matching Add(); a driver's completion thread is fine. Release
     * on the throwing path too (use a scope guard). The zero-publishing
     * decrement happens under the counter's mutex; see the stack-lifetime
     * rationale in the header comment.
     */
    void Decrement()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Count.fetch_sub(1, std::memory_order_acq_rel) == 1 && m_Waiters > 0)
        {
            m_Cv.notify_all();
        }
    }

    /**
     * @brief Lock-free zero probe. NOTE: observing zero here does NOT order a
     * concurrent notifier's critical section before the caller — never destroy
     * the counter off a bare IsZero() read while other threads may still be
     * decrementing. WorkStealingThreadPool::Wait() performs the required
     * synchronizing lock; use it as the join point.
     */
    bool IsZero() const
    {
        return m_Count.load(std::memory_order_acquire) == 0;
    }

    /**
     * @brief F19 sticky failure flag: true if any task counted into this
     * counter threw. No per-task attribution. Valid to read after Wait().
     * Sticky across waves unless Reset() re-arms the counter.
     */
    bool HasAnyFailed() const
    {
        return m_AnyFailed.load(std::memory_order_acquire);
    }

    /**
     * @brief Re-arm a reused counter for its next wave: clears the sticky
     * HasAnyFailed() flag. Legal ONLY at quiescence — count == 0 and no
     * parked waiters (both Debug-asserted): a Reset concurrent with live
     * tasks or waiters races the very failure writes it is clearing. Read
     * (and act on) HasAnyFailed() BEFORE calling Reset.
     */
    void Reset()
    {
#ifndef NDEBUG
        assert(m_Count.load(std::memory_order_acquire) == 0 &&
               "JobCounter::Reset with outstanding tasks — Wait() must complete first");
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            assert(m_Waiters == 0 && "JobCounter::Reset with parked waiters");
        }
#endif
        m_AnyFailed.store(false, std::memory_order_release);
    }

    JobCounter(const JobCounter&) = delete;
    JobCounter& operator=(const JobCounter&) = delete;

  private:
    friend class WorkStealingThreadPool;

    // Type-erased tagged-task envelope. Lives in the counter's own MPMC queue
    // (F17: filtered consumption — a participating waiter executes ONLY these,
    // never the pool's general queues). The envelope references the counter
    // directly: it only ever runs while counted, and count reaching zero
    // requires every envelope to have already executed, so the reference can
    // not dangle past Wait().
    struct IJob
    {
        virtual ~IJob() = default;
        virtual void Execute() = 0;
    };
    // Every fork envelope is this base, the counter pointer and the closure (TaskSlabPool.h): a field here
    // grows every envelope and sends the largest closures to the heap.
    static_assert(sizeof(IJob) == sizeof(void*), "IJob holds its vtable pointer only");

    // Non-final: Run() wraps this in PooledEnvelope<Job<F>> (TaskSlabPool.h)
    // so the envelope allocates from the 128-byte slab freelist; the deleting
    // destructor of that most-derived wrapper is what routes the UniquePtr's
    // delete back to the pool.
    template <typename F>
    struct Job : IJob
    {
        JobCounter* Counter;
#if GE_DEBUG_INSTRUMENTATION
        // The frame-joined bit of the thread that called Run, read as Run
        // builds the envelope there; the closure runs with it on whichever
        // thread runs it (a visit on a worker, a participating waiter).
        bool FrameJoined = GameEngine::Memory::Detail::IsFrameJoined();
#endif
        F Fn;

        template <typename Fn2>
        Job(JobCounter* counter, Fn2&& fn) : Counter(counter), Fn(std::forward<Fn2>(fn)) {}

        void Execute() override
        {
#if GE_DEBUG_INSTRUMENTATION
            // Declared first, so the running thread gets its own bit back
            // last, after the decrement, on every exit.
            const GameEngine::Memory::Detail::FrameJoinedScope frameJoined(FrameJoined);
#endif
            // F16: the guard decrements on EVERY exit path, including unwind.
            // The sticky failure flag is set inside the catch, i.e. BEFORE the
            // guard's decrement, so a waiter released by this task's zero-
            // crossing already observes it.
            struct DecrementGuard
            {
                JobCounter* C;
                ~DecrementGuard() { C->Decrement(); }
            } guard{Counter};
#if GE_DEBUG_INSTRUMENTATION
            // Declared after the guard, so the frame advance's count drops
            // before the decrement can release a waiter.
            struct OutstandingJoinedRunGuard
            {
                bool Joined;
                ~OutstandingJoinedRunGuard()
                {
                    if (Joined)
                        GameEngine::Memory::Detail::RemoveOutstandingJoinedRun();
                }
            } outstanding{FrameJoined};
#endif

            try
            {
                Fn();
            }
            catch (const std::exception& e)
            {
                Counter->m_AnyFailed.store(true, std::memory_order_release);
                Logger::Log::Error("JobCounter task failed: {}", e.what());
            }
            catch (...)
            {
                Counter->m_AnyFailed.store(true, std::memory_order_release);
                Logger::Log::Error("JobCounter task threw a non-standard exception");
            }
        }
    };

    // The tagged-task queue is shared between the counter and the pool-side
    // visits (WorkStealingThreadPool::TaggedQueueVisit, the task each Run may
    // publish): a visit can outlive a stack-owned counter (the waiter may
    // have run every envelope, and Wait() returns at zero without waiting for
    // queued visits), so visits reach the queue object, never the counter.
    //
    // Two kinds of hold keep the object alive. A user (TaggedJobsRef: the
    // counter's m_Jobs, a Run's and a participating waiter's local) owns the
    // queue for one counter; a holder (a visit) only visits the object. When
    // the last user drops, the queue is recycled whatever its holders, and a
    // visit that runs later drains whatever counter's envelopes occupy the
    // object at that moment: each envelope decrements its own counter.
    //
    // Queues are recycled: a fresh moodycamel queue costs four heap
    // allocations (the queue, its initial blocks, its producer and the
    // producer's block index), and every ECS wave and parallel query forks
    // on a fresh stack counter. AcquireTaggedJobs takes the forking thread's
    // cached queue, else one from a fixed shared pool, and constructs one
    // only when both are empty; the last user gives it back whole, its blocks
    // intact and JobCount zero. The last user is the counter's, or the
    // waiter's, on the forking thread for every stack counter, so after
    // warm-up a fork constructs nothing whatever the workers are doing. A
    // queue no cache or slot takes is orphaned, and deleted once no holder
    // remains.
    //
    // JobCount: the jobs in the queue that no consumer has claimed. A Run
    // raises it after its enqueue commits; a consumer claims a job by lowering
    // it from above zero, and only then dequeues, so every claim has its job.
    struct TaggedJobs
    {
        // Two blocks to start with: the producer reuses the block ahead only when
        // it is drained, so a fork that crosses a block boundary while its jobs
        // wait needs two. A larger fork grows the queue; a recycled queue keeps its blocks.
        ConcurrentQueue<IJob*> Queue{2 * ConcurrentQueue<IJob*>::BLOCK_SIZE};
        // The one producer every Run enqueues through. Run enqueues under
        // m_Mutex, so the token never serves two threads at once, and a
        // consumer's dequeue scans one producer however many threads have
        // forked into the queue over its life. (A tokenless enqueue adds an
        // implicit producer per thread, which the queue keeps for its life
        // and every dequeue scans.)
        moodycamel::ProducerToken Producer{Queue};
        std::atomic<size_t> JobCount{0};
        // Users in the low 32 bits, holders above them, and kOrphaned, in one
        // word: the drop of the last user, an orphaning release and the drop
        // of the last holder each decide in one read-modify-write, so exactly
        // one of them deletes an orphaned object. Zero users means the queue
        // is cached or pooled (or about to be); holders may remain.
        static constexpr uint64 kOneUser = 1;
        static constexpr uint64 kUserMask = 0xFFFF'FFFFull;
        static constexpr uint64 kOneHolder = uint64{1} << 32;
        static constexpr uint64 kOrphaned = uint64{1} << 63;
        static constexpr uint64 kHolderMask = ~kUserMask & ~kOrphaned;
        std::atomic<uint64> State{0};
        // Visits published and not yet proven the queue empty, whichever counter occupies it, one count for each
        // lane (index: JobPriority). A refused Run publishes a visit only when its lane and the lanes dequeued before
        // it count zero. Never reset on reuse: a pending visit drains the object for its next occupant too.
        std::atomic<uint32> PendingVisits[kJobPriorityCount]{};
        // The scheduling class of the thread that last called Run on the counter that uses this queue
        // (Platform::GetCurrentThreadSchedulingClass). Run sets it before its enqueue, so a visit that dequeues a job
        // reads that Run's class or a later one and runs the job at this class at least. It packs with PendingVisits.
        std::atomic<int32> ForkSchedulingClass{0};

        ~TaggedJobs()
        {
            // Every envelope is consumed exactly once (a visit or a participating
            // waiter) before its counter reaches zero; a leftover here means a
            // counted task never ran, which the JobCounter dtor assert already
            // rules out. Delete defensively anyway so Release can't leak.
            IJob* job = nullptr;
            while (Queue.try_dequeue(job))
            {
                assert(false && "JobCounter: unexecuted tagged envelope at queue destruction");
                delete job;
            }
        }
    };

    // A user's reference to a TaggedJobs. Copies count up; the destructor of
    // the last one hands the queue to ReleaseTaggedJobs. A std::shared_ptr cannot
    // recycle allocation-free: a custom deleter allocates a control block per
    // queue, and allocate_shared destroys the queue (and frees its blocks)
    // at zero.
    class TaggedJobsRef
    {
      public:
        TaggedJobsRef() = default;

        // Adopts the reference AcquireTaggedJobs counted in.
        explicit TaggedJobsRef(TaggedJobs* jobs) noexcept : m_Jobs(jobs) {}

        TaggedJobsRef(const TaggedJobsRef& other) noexcept : m_Jobs(other.m_Jobs)
        {
            if (m_Jobs)
            {
                m_Jobs->State.fetch_add(TaggedJobs::kOneUser, std::memory_order_relaxed);
            }
        }

        TaggedJobsRef(TaggedJobsRef&& other) noexcept : m_Jobs(std::exchange(other.m_Jobs, nullptr)) {}

        TaggedJobsRef& operator=(TaggedJobsRef other) noexcept
        {
            std::swap(m_Jobs, other.m_Jobs);
            return *this;
        }

        ~TaggedJobsRef()
        {
            // acq_rel: every user's queue operations happen-before the
            // release that lets another counter reuse the queue.
            if (m_Jobs && (m_Jobs->State.fetch_sub(TaggedJobs::kOneUser, std::memory_order_acq_rel) &
                           TaggedJobs::kUserMask) == 1)
            {
                ReleaseTaggedJobs(m_Jobs);
            }
        }

        explicit operator bool() const noexcept { return m_Jobs != nullptr; }
        TaggedJobs& operator*() const noexcept { return *m_Jobs; }
        TaggedJobs* operator->() const noexcept { return m_Jobs; }

      private:
        TaggedJobs* m_Jobs = nullptr;
    };

    // Takes the calling thread's cached queue, else one from the shared pool,
    // else constructs one, with one user (the caller's TaggedJobsRef adopts
    // it). JobCounter.cpp.
    static TaggedJobs* AcquireTaggedJobs();

    // Caches a queue whose last user dropped on the calling thread, or pools
    // it, or orphans it when both are full. JobCount must be zero (Debug
    // assert). Allocation-free and noexcept: users release on worker threads,
    // including during static destruction.
    static void ReleaseTaggedJobs(TaggedJobs* jobs) noexcept;

    // Marks a queue with no user that no cache or slot takes as orphaned and
    // deletes it if no holder remains; else the last holder's drop deletes it.
    static void OrphanTaggedJobs(TaggedJobs* jobs) noexcept;

    // Drops one holder; deletes an orphaned queue whose last holder this was.
    static void DropTaggedJobsHolder(TaggedJobs* jobs) noexcept;

    // The calling thread's cached queue and its return to the shared pool at
    // thread exit; thread_local state in JobCounter.cpp.
    struct ThreadTaggedJobs;

#if GE_DEBUG_INSTRUMENTATION
    // Debug-only test hooks of RunOneTagged, defined beside the pool's
    // tagged-job hook (WorkStealingThreadPool.cpp): the call at
    // TaggedJobPoint::ClaimedJob, and the count that
    // WorkStealingThreadPool::GetFailedTakesOfClaimedJobsForTests reads.
    static void AtClaimedJobForTests();
    static void CountFailedTakeOfClaimedJobForTests();
#endif

    // Claims ONE tagged job and runs it; returns false when JobCount is zero.
    // Visits and waiters, the only consumers, dequeue only after a claim, so a
    // failed take of a claimed job is a stale read inside the queue: it reads again.
    //
    // RunOneTagged calls `beforeExecute` with the queue's ForkSchedulingClass just before the job runs.
    template <std::invocable<int32> BeforeExecute>
    static bool RunOneTagged(TaggedJobs& jobs, BeforeExecute&& beforeExecute)
    {
        size_t unclaimed = jobs.JobCount.load(std::memory_order_acquire);
        do
        {
            if (unclaimed == 0)
            {
                return false;
            }
        } while (!jobs.JobCount.compare_exchange_weak(unclaimed, unclaimed - 1, std::memory_order_acq_rel,
                                                      std::memory_order_acquire));
#if GE_DEBUG_INSTRUMENTATION
        AtClaimedJobForTests();
#endif
        IJob* raw = nullptr;
        while (!jobs.Queue.try_dequeue(raw))
        {
#if GE_DEBUG_INSTRUMENTATION
            CountFailedTakeOfClaimedJobForTests();
#endif
        }
        UniquePtr<IJob> owned(raw);
        beforeExecute(jobs.ForkSchedulingClass.load(std::memory_order_relaxed));
        owned->Execute();
        return true;
    }

    // Lazily acquires the tagged queue (pure-barrier counters — ParallelFor and
    // friends — never pay for it). Guarded by the counter mutex: concurrent
    // first-Run() races and the participating waiter's re-read (under the same
    // mutex in its wait predicate) are both serialized here. Run() calls this
    // BEFORE it counts the task in (all allocations precede Add, so a throw
    // can never leave the counter over-counted) and skips it entirely on the
    // warm path via m_JobsCreated.
    void EnsureJobs()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (!m_Jobs)
        {
            m_Jobs = TaggedJobsRef(AcquireTaggedJobs());
            m_JobsCreated.store(true, std::memory_order_release);
        }
    }

    std::atomic<uint32> m_Count{0};
    std::atomic<bool> m_AnyFailed{false};
    std::mutex m_Mutex;
    std::condition_variable m_Cv;
    uint32 m_Waiters = 0; // guarded by m_Mutex
    TaggedJobsRef m_Jobs; // lazily acquired; writes/reads under m_Mutex
    // Warm-path hint for Run(): true once m_Jobs is set (it is never reset),
    // so repeat Runs skip EnsureJobs' lock and pay exactly ONE mutex
    // acquisition — the publish critical section. Correctness never rests on
    // this flag: m_Jobs itself is only ever read under m_Mutex.
    std::atomic<bool> m_JobsCreated{false};
};

} // namespace JobSystem
