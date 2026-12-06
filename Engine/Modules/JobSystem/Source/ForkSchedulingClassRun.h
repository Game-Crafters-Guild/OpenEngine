#pragma once

#include "JobSystem/Types.h"
#include "Platform/Thread.h"

#include <atomic>
#include <cassert>

namespace JobSystem::Detail
{

#if GE_DEBUG_INSTRUMENTATION
// Every class change of every ForkSchedulingClassRun (WorkStealingThreadPool::GetForkSchedulingClassChangesForTests).
inline std::atomic<uint64> g_ForkSchedulingClassChanges{0};
#endif

// One run of fork bodies on one thread (a visit to a Run's tagged queue, or one ParallelFor helper run).
// Raise lifts the thread to a higher fork scheduling class and never lowers it; the destructor gives back
// the thread's own class. A thread whose own class reads 0 is never changed.
class ForkSchedulingClassRun
{
  public:
    ForkSchedulingClassRun() = default;
    ForkSchedulingClassRun(const ForkSchedulingClassRun&) = delete;
    ForkSchedulingClassRun& operator=(const ForkSchedulingClassRun&) = delete;

    ~ForkSchedulingClassRun()
    {
        if (m_Current == m_Own)
            return;
        // A failed restore leaves the worker at the raised class, and its next run reads that class as its own.
        [[maybe_unused]] const bool restored = GameEngine::Platform::SetCurrentThreadSchedulingClass(m_Own);
        assert(restored && "ForkSchedulingClassRun: the system refused the thread's own scheduling class");
        if (restored)
            CountChange();
    }

    void Raise(int32 forkSchedulingClass)
    {
        if (m_Own == 0 || forkSchedulingClass <= m_Current)
            return;
        if (!GameEngine::Platform::SetCurrentThreadSchedulingClass(forkSchedulingClass))
            return;
        m_Current = forkSchedulingClass;
        CountChange();
    }

  private:
    static void CountChange()
    {
#if GE_DEBUG_INSTRUMENTATION
        g_ForkSchedulingClassChanges.fetch_add(1, std::memory_order_relaxed);
#endif
    }

    const int32 m_Own = GameEngine::Platform::GetCurrentThreadSchedulingClass();
    int32 m_Current = m_Own;
};

} // namespace JobSystem::Detail
