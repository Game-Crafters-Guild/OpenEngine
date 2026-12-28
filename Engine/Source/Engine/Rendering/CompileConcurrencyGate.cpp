#include "Engine/Rendering/CompileConcurrencyGate.h"

#include "JobSystem/ProcessorCores.h"

#include <algorithm>
#include <cstdlib>

namespace GameEngine
{
namespace Engine::Renderer
{
namespace
{
// Reserve this many physical cores for the main thread and the extraction /
// streaming workers so a compile burst can never pin every core.
constexpr uint32_t kReservedCoresForFrame = 2;
constexpr uint32_t kMinCompileCap = 2;
// Pool workers the gate never fills, so the frame's fork-join jobs run while compiles hold the rest.
constexpr size_t kReservedWorkersForFrame = 2;

// The cap from the cores: the env override, else the physical cores minus the frame's reserve.
uint32_t ComputeCoreBoundCompileCap()
{
    if (const char* env = std::getenv("GE_SHADER_COMPILE_CAP"))
    {
        const int parsed = std::atoi(env);
        if (parsed > 0)
            return static_cast<uint32_t>(parsed);
    }

    const uint32_t physical = JobSystem::ProcessorCores::Query().Physical;
    return std::max(kMinCompileCap,
                    physical > kReservedCoresForFrame ? physical - kReservedCoresForFrame
                                                      : kMinCompileCap);
}

// Waiting tasks a pending queue holds before its storage grows. A larger backlog grows the
// storage to its peak once, and the gate keeps that storage until Close.
constexpr size_t kReservedPendingTasks = 64;
} // namespace

uint32_t ComputeShaderCompileConcurrencyCap(size_t workerCount)
{
    const uint32_t coreCap = ComputeCoreBoundCompileCap();
    if (workerCount == 0)
        return coreCap;
    const size_t poolCap = workerCount > kReservedWorkersForFrame ? workerCount - kReservedWorkersForFrame : 1;
    return static_cast<uint32_t>(std::min<size_t>(coreCap, poolCap));
}

void CompileConcurrencyGate::PendingQueue::Push(std::function<void()> work)
{
    if (Tasks.size() == Tasks.capacity() && Head != 0)
    {
        Tasks.erase(Tasks.begin(), Tasks.begin() + static_cast<std::ptrdiff_t>(Head));
        Head = 0;
    }
    Tasks.push_back(std::move(work));
}

std::function<void()> CompileConcurrencyGate::PendingQueue::Pop()
{
    std::function<void()> work = std::move(Tasks[Head]);
    ++Head;
    if (Head == Tasks.size())
    {
        Tasks.clear();
        Head = 0;
    }
    return work;
}

CompileConcurrencyGate::CompileConcurrencyGate(uint32_t cap, DispatchFn dispatch)
    : m_Cap(cap == 0 ? 1 : cap), m_Dispatch(std::move(dispatch)), m_RunningWork(m_Cap)
{
    m_FreeSlots.reserve(m_Cap);
    for (uint32_t slot = m_Cap; slot > 0; --slot)
        m_FreeSlots.push_back(slot - 1);
    m_PendingCompiles.Tasks.reserve(kReservedPendingTasks);
    m_PendingBuilds.Tasks.reserve(kReservedPendingTasks);
    m_PendingBackground.Tasks.reserve(kReservedPendingTasks);
}

void CompileConcurrencyGate::Submit(std::function<void()> work, JobSystem::JobPriority priority, CompileGateWork kind)
{
    uint32_t slot = 0;
    {
        std::lock_guard lock(m_Mutex);
        // Closed: `work` is destroyed unrun when this function returns, after the unlock.
        if (m_Closed)
            return;
        if (priority != JobSystem::JobPriority::Awaited)
        {
            // A slot is free only when no Normal work waits: OnJobFinished hands a freed slot to a
            // pending task first. So admitting here cannot reorder queued Normal work.
            const bool isBackground = priority == JobSystem::JobPriority::Background;
            if (m_FreeSlots.empty() || (isBackground && !AdmitsBackgroundLocked(m_FreeSlots.size())))
            {
                if (isBackground)
                    m_PendingBackground.Push(std::move(work));
                else if (kind == CompileGateWork::PipelineBuild)
                    m_PendingBuilds.Push(std::move(work));
                else
                    m_PendingCompiles.Push(std::move(work));
                return;
            }
            slot = m_FreeSlots.back();
            m_FreeSlots.pop_back();
            m_HighWater = std::max(m_HighWater, m_Cap - static_cast<uint32_t>(m_FreeSlots.size()));
        }
    }

    // A thread waits for Awaited work: it takes no slot and is not queued behind the gate.
    if (priority == JobSystem::JobPriority::Awaited)
    {
        m_Dispatch(std::move(work), priority);
        return;
    }
    m_RunningWork[slot] = std::move(work);
    try
    {
        DispatchSlot(slot, priority);
    }
    catch (...)
    {
        // The executor could not enqueue the task, so it never ran: destroy it, free the slot, admit
        // a task that a concurrent Submit queued in the meantime, and rethrow.
        m_RunningWork[slot] = nullptr;
        OnJobFinished(slot);
        throw;
    }
}

size_t CompileConcurrencyGate::Close()
{
    std::vector<std::function<void()>> canceledCompiles;
    std::vector<std::function<void()>> canceledBuilds;
    std::vector<std::function<void()>> canceledBackground;
    size_t canceled = 0;
    {
        std::lock_guard lock(m_Mutex);
        m_Closed = true;
        canceled = m_PendingCompiles.Size() + m_PendingBuilds.Size() + m_PendingBackground.Size();
        canceledCompiles.swap(m_PendingCompiles.Tasks);
        canceledBuilds.swap(m_PendingBuilds.Tasks);
        canceledBackground.swap(m_PendingBackground.Tasks);
        m_PendingCompiles.Head = 0;
        m_PendingBuilds.Head = 0;
        m_PendingBackground.Head = 0;
    }
    // The closures are destroyed here, outside the lock: their guards can take other locks.
    return canceled;
}

bool CompileConcurrencyGate::PopNextLocked(std::function<void()>& next, JobSystem::JobPriority& priority)
{
    const bool buildWaits = !m_PendingBuilds.Empty();
    if (!m_PendingCompiles.Empty() && (!buildWaits || m_BuildPassOvers < kMaxBuildPassOvers))
    {
        next = m_PendingCompiles.Pop();
        priority = JobSystem::JobPriority::Normal;
        m_BuildPassOvers = buildWaits ? m_BuildPassOvers + 1 : 0;
        return true;
    }
    if (buildWaits)
    {
        next = m_PendingBuilds.Pop();
        priority = JobSystem::JobPriority::Normal;
        m_BuildPassOvers = 0;
        return true;
    }
    // The caller holds one slot beside the free ones.
    if (!m_PendingBackground.Empty() && AdmitsBackgroundLocked(m_FreeSlots.size() + 1))
    {
        next = m_PendingBackground.Pop();
        priority = JobSystem::JobPriority::Background;
        return true;
    }
    return false;
}

void CompileConcurrencyGate::DispatchSlot(uint32_t slot, JobSystem::JobPriority priority)
{
    // The job holds the slot index, not the task, so the dispatched closure fits the small buffer
    // of std::function and the gate allocates nothing per task.
    m_Dispatch([this, slot]() { RunSlot(slot); }, priority);
}

void CompileConcurrencyGate::RunSlot(uint32_t slot)
{
    std::function<void()> work = std::move(m_RunningWork[slot]);
    // Destroyed before `work`: the slot goes to the next task before the task's guards release.
    struct Finisher
    {
        CompileConcurrencyGate* Gate;
        uint32_t Slot;
        ~Finisher() { Gate->OnJobFinished(Slot); }
    } finisher{this, slot};
    work();
}

void CompileConcurrencyGate::OnJobFinished(uint32_t slot) noexcept
{
    // Hand the finished task's slot to the next pending task, or free it.
    // Loop only to skip a job whose dispatch fails: drop it and try the next so the slot is never leaked.
    for (;;)
    {
        std::function<void()> next;
        JobSystem::JobPriority priority = JobSystem::JobPriority::Normal;
        {
            std::lock_guard lock(m_Mutex);
            if (!PopNextLocked(next, priority))
            {
                // Within the reserved capacity: the slot came from this vector.
                m_FreeSlots.push_back(slot);
                return;
            }
        }
        m_RunningWork[slot] = std::move(next);
        try
        {
            DispatchSlot(slot, priority);
            return;
        }
        catch (...)
        {
            // The executor could not enqueue the promoted task, so it never ran: destroying it here
            // releases its accounting guard. Loop to the next task so the slot is never leaked.
            m_RunningWork[slot] = nullptr;
            continue;
        }
    }
}

} // namespace Engine::Renderer
} // namespace GameEngine
