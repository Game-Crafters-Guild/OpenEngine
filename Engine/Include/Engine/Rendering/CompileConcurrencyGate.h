#pragma once

// CompileConcurrencyGate: a global admission gate that bounds how many shader
// compile tasks run concurrently on the job pool.
//
// Cold scene/model loads submit one prewarm task per material (each compiling a
// material's full variant set sequentially) plus per-material base compiles and
// draw-time variant misses. Left unbounded, ~one-task-per-material saturates
// every logical core with 10-30s shaderc compiles, so the (non-worker) main
// thread and the extraction/streaming workers starve and the editor stops
// responding to IPC for tens of seconds.
//
// The gate caps the number of in-flight compile tasks at a value fixed when it is
// created, which leaves two pool workers to the frame (ComputeShaderCompileConcurrencyCap). It
// deliberately does NOT block a worker to enforce the cap (that would convert
// compile oversubscription into worker-pool occupancy by sleepers and starve
// extraction of worker lanes). Instead it admits up to `cap` tasks to the pool
// and holds the remainder in CPU-side pending queues, draining them as running
// tasks finish. No worker ever sleeps waiting for a slot, and the submitting
// (main) thread never blocks — Submit returns immediately whether the task ran
// now or was queued.
//
// A freed slot goes to the oldest waiting Normal shader compile, then to the oldest waiting Normal
// pipeline build, then to Background work. A compile comes before its own pipeline's build, and a
// waiting build is passed over at most kMaxBuildPassOvers times in a row. Background work never takes
// the last free slot, so Normal work that comes later starts at once. A gate of one slot is the exception.
//
// Owned by MaterialSystem; every MaterialSystem::SubmitTrackedPrewarm call
// routes through it. That covers the cold-load background shaderc work — variant
// prewarm, base compile, and the publish-gate variant-miss warm-up — and the device's
// Load pipeline builds. It does NOT cover MaterialCompiler::RequestCompile (the editor
// material-inspector preview build), which compiles straight through
// BuildMaterialToShaderPackage by design: that path is user-paced and low-volume,
// not a cold-load burst.

#include "JobSystem/TaskTypes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace GameEngine
{
namespace Engine::Renderer
{

// Concurrency cap for shader compiles: the physical cores minus two (at least two) or the
// GE_SHADER_COMPILE_CAP value, then at most workerCount - 2 and at least 1, so two pool workers
// stay free for the frame's fork-join. A workerCount of 0 (no pool) skips the pool bound.
uint32_t ComputeShaderCompileConcurrencyCap(size_t workerCount);

// What a gated task does. A shader compile comes before the pipeline build that uses its result.
enum class CompileGateWork : uint8_t
{
    ShaderCompile,
    PipelineBuild,
};

class CompileConcurrencyGate
{
  public:
    // Enqueues `work` onto the pool. `priority` selects the pool lane; the
    // gate keeps it for queued work, so bulk warm-up stays on the Background lane when it is dispatched.
    using DispatchFn = std::function<void(std::function<void()>, JobSystem::JobPriority)>;

    // The most waiting shader compiles that the gate admits in a row while a pipeline build waits.
    // While both kinds wait, builds get at least 1 of every kMaxBuildPassOvers + 1 freed slots.
    static constexpr uint32_t kMaxBuildPassOvers = 8;

    // Reserves the slot table for `cap` running tasks and storage for the pending queues.
    CompileConcurrencyGate(uint32_t cap, DispatchFn dispatch);

    // Admit `work` if fewer than `cap` tasks are running, else hold it in the
    // pending queue for its lane and kind. Admitted work is dispatched via the injected
    // executor and, on completion, frees its slot and admits the next pending
    // task in the order above. Awaited work has a waiting thread: it takes
    // no slot and goes to the executor at once. Never runs `work` inline on the calling
    // thread. If the dispatch executor throws while admitting (task-envelope
    // allocation failure), `work` is destroyed, the reserved slot is released, any concurrently
    // stranded pending job is pumped, and the exception propagates.
    void Submit(std::function<void()> work, JobSystem::JobPriority priority, CompileGateWork kind);

    // Shutdown: destroys every queued task unrun, outside the lock, so its guards release their
    // accounting. A later Submit destroys its work unrun. Running tasks finish and admit nothing.
    // Returns the count of queued tasks destroyed.
    size_t Close();

    uint32_t Cap() const { return m_Cap; }
    uint32_t Running() const
    {
        std::lock_guard lock(m_Mutex);
        return m_Cap - static_cast<uint32_t>(m_FreeSlots.size());
    }
    // Peak concurrent running count observed — the invariant the stress test
    // asserts (never exceeds Cap()).
    uint32_t HighWater() const
    {
        std::lock_guard lock(m_Mutex);
        return m_HighWater;
    }
    size_t PendingCount() const
    {
        std::lock_guard lock(m_Mutex);
        return m_PendingCompiles.Size() + m_PendingBuilds.Size() + m_PendingBackground.Size();
    }

  private:
    // First in, first out. A drained queue keeps its storage; a push into full storage first
    // moves the waiting tasks to the front, and grows the storage only when every element waits.
    struct PendingQueue
    {
        std::vector<std::function<void()>> Tasks; // [Head, size) wait, oldest first
        size_t Head = 0;

        bool Empty() const { return Head == Tasks.size(); }
        size_t Size() const { return Tasks.size() - Head; }
        void Push(std::function<void()> work);
        std::function<void()> Pop();
    };

    // Under m_Mutex: whether Background work may take one of `freeSlots` slots and leave one to later Normal work.
    // A gate of one slot has none to leave.
    bool AdmitsBackgroundLocked(size_t freeSlots) const { return freeSlots > (m_Cap > 1 ? 1u : 0u); }
    // Under m_Mutex: moves the next pending task into `next` in the gate's order. False when none may run.
    bool PopNextLocked(std::function<void()>& next, JobSystem::JobPriority& priority);
    // Hand the task in `slot` to the dispatch executor. May throw if the executor throws.
    void DispatchSlot(uint32_t slot, JobSystem::JobPriority priority);
    // The pool runs this for an admitted task: runs the task in `slot`, then OnJobFinished.
    void RunSlot(uint32_t slot);
    // Called when the task of `slot` finished: admit the next pending task into
    // `slot`, or free it. noexcept — runs from a destructor context.
    void OnJobFinished(uint32_t slot) noexcept;

    const uint32_t m_Cap;
    DispatchFn m_Dispatch;
    // One entry per slot: the admitted task until its pool job takes it. Only the slot's owner
    // touches an entry, so it is read and written outside the lock.
    std::vector<std::function<void()>> m_RunningWork;

    mutable std::mutex m_Mutex;
    std::vector<uint32_t> m_FreeSlots; // capacity m_Cap
    uint32_t m_HighWater = 0;
    // Normal shader compiles, Normal pipeline builds, and Background work (the bulk project
    // warm-up, admitted last as in the pool).
    PendingQueue m_PendingCompiles;
    PendingQueue m_PendingBuilds;
    PendingQueue m_PendingBackground;
    // Compiles admitted in a row while a build waits; 0 after a build is admitted.
    uint32_t m_BuildPassOvers = 0;
    // Set by Close: Submit destroys its work instead of queueing or admitting it.
    bool m_Closed = false;
};

} // namespace Engine::Renderer
} // namespace GameEngine
