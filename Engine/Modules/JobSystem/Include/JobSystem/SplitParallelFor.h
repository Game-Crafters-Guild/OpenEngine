#pragma once

#include "JobSystem/ParallelForOptions.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <memory>
#include <type_traits>

namespace JobSystem
{

/**
 * @brief A ParallelFor whose caller does other work between the fork and the
 * join.
 *
 * Start publishes the helpers and returns. Join runs on the calling thread
 * each unit that nobody claimed yet, then waits only for the units in
 * progress on other threads, as ParallelFor does. So a unit never waits for a
 * worker: when every worker is busy, the caller runs all units in Join, at
 * the cost of a serial loop.
 *
 * The object owns the run and holds one run at a time. The destructor cancels
 * a pending run, so no unit outlives the object: declare it after everything
 * that the body reads. The pool must outlive a pending run. Two calls never
 * overlap. Another thread than the one of Start can end the run, when Start
 * happens before it, as across the join of an ECS wave.
 *
 * Frame memory and scheduling class: as for ParallelFor. A run that the frame
 * thread starts in its frame must end in that frame. Under
 * GE_DEBUG_INSTRUMENTATION the frame advance asserts it.
 */
class SplitParallelFor
{
  public:
    /** @brief How a run ended. */
    struct JoinReport
    {
        /** @brief The units that the caller ran in Join. */
        size_t UnitsOnCaller = 0;
        /** @brief Whether Join waited for a unit in progress on another thread. */
        bool Waited = false;
    };

    SplitParallelFor() = default;
    ~SplitParallelFor();
    SplitParallelFor(const SplitParallelFor&) = delete;
    SplitParallelFor& operator=(const SplitParallelFor&) = delete;

    /**
     * @brief Publishes helpers that run `body(unit)` once for each unit in
     * [0, count), and returns. No run may be pending.
     *
     * @param pool The pool helpers publish to; null leaves every unit to Join.
     * @param count The number of units.
     * @param body Callable as void(size_t unit), on several threads at once.
     *        It must stay valid until Join or Cancel returns.
     * @param helpers The most helpers to publish, clamped to `count` and to
     *        WorkStealingThreadPool::kStackBatch; kAllWorkers asks for one per
     *        worker. 0 leaves every unit to Join.
     */
    template <typename Body>
    void Start(WorkStealingThreadPool* pool, size_t count, Body& body,
               size_t helpers = ParallelForOptions::kAllWorkers)
    {
        static_assert(std::is_void_v<std::invoke_result_t<Body&, size_t>>,
                      "SplitParallelFor: the body is callable as void body(size_t unit)");
        StartRun(pool, &WorkStealingThreadPool::InvokeParallelForUnit<Body>, std::addressof(body), count, helpers);
    }

    /**
     * @brief Ends the run: every unit has run when this returns. Does nothing
     * when no run is pending.
     * @throws The first exception that a unit threw, once every unit in flight
     *         has finished. The units that had not started do not run.
     */
    JoinReport Join();

    /**
     * @brief Ends the run without the units that nobody started: waits for the
     * units in progress and drops an exception. Does nothing when no run is
     * pending.
     */
    void Cancel();

    /** @brief Whether a run was started and has not ended. */
    bool IsPending() const { return m_Invoke != nullptr; }

  private:
    void StartRun(WorkStealingThreadPool* pool, bool (*invoke)(void* body, size_t unit), void* body, size_t unitCount,
                  size_t helpers);
    // Takes the pending run out of the object. Null when the run published no helper.
    Detail::ParallelForBlock* EndRun();

    bool (*m_Invoke)(void* body, size_t unit) = nullptr;
    void* m_Body = nullptr;
    size_t m_UnitCount = 0;
    Detail::ParallelForBlock* m_Block = nullptr;
#if GE_DEBUG_INSTRUMENTATION
    // Whether the run counts in Memory::Detail::OutstandingJoinedRuns.
    bool m_FrameJoined = false;
#endif
};

} // namespace JobSystem
