#pragma once

#include "JobSystem/WorkStealingThreadPool.h"

#include <atomic>
#include <exception>
#include <memory>
#include <utility>

namespace GameEngine::PathfindingECS
{

// A bake's bulk build: runs `build` once as a Background job on `pool`, or in the constructor with no pool. The job
// owns its input and its result and touches nothing else; destroying the owner sets the cancel flag the build reads.
template <typename InputType, typename ResultType>
class NavigationBackgroundJob
{
  public:
    using Build = ResultType (*)(InputType input, JobSystem::WorkStealingThreadPool* pool,
                                 const std::atomic<bool>& cancelled);

    NavigationBackgroundJob(InputType input, JobSystem::WorkStealingThreadPool* pool, Build build)
        : m_State(std::make_shared<State>())
    {
        m_State->Input = std::move(input);
        if (!pool)
        {
            Run(*m_State, nullptr, build);
            return;
        }
        pool->Submit([state = m_State, pool, build]() { Run(*state, pool, build); },
                     JobSystem::JobPriority::Background);
    }
    ~NavigationBackgroundJob() { m_State->Cancelled.store(true, std::memory_order_relaxed); }

    NavigationBackgroundJob(const NavigationBackgroundJob&) = delete;
    NavigationBackgroundJob& operator=(const NavigationBackgroundJob&) = delete;

    bool IsFinished() const { return m_State->Finished.load(std::memory_order_acquire); }
    // The result, once IsFinished. Rethrows what the build threw, as a build on the caller would.
    ResultType Take()
    {
        if (m_State->Error)
            std::rethrow_exception(m_State->Error);
        return std::move(m_State->Result);
    }

  private:
    struct State
    {
        InputType Input;
        // Written by the job before Finished is released; read by the owner after acquiring it.
        ResultType Result;
        std::exception_ptr Error;
        std::atomic<bool> Finished{false};
        // Set only by the owner's destructor, so the owner never takes what a cancelled build leaves.
        std::atomic<bool> Cancelled{false};
    };

    // The job body: reads and writes only `state`.
    static void Run(State& state, JobSystem::WorkStealingThreadPool* pool, Build build)
    {
        try
        {
            state.Result = build(std::move(state.Input), pool, state.Cancelled);
        }
        catch (...)
        {
            state.Error = std::current_exception();
        }
        state.Finished.store(true, std::memory_order_release);
    }

    std::shared_ptr<State> m_State;
};

} // namespace GameEngine::PathfindingECS
