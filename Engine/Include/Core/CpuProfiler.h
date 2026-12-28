#pragma once

#include "Core/NvtxRange.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// Compile-time switch. When 0 the entire profiler collapses to inlinable
// no-ops so scope macros, registry calls, and RAII scopes optimize out.
// CMake: -DENABLE_CPU_PROFILING=OFF → GE_ENABLE_CPU_PROFILING=0.
#ifndef GE_ENABLE_CPU_PROFILING
#define GE_ENABLE_CPU_PROFILING 1
#endif

namespace GameEngine::ECS
{
class ISystem;
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Profiling
{

/// What a ScopedCpuProfile measures. An ECS system that runs on a job worker gets a row in the call tree under
/// kEcsSystemsScopeName; every other scope off the main thread gets a flat sample only.
enum class CpuScopeKind : std::uint8_t
{
    Plain,
    EcsSystem,
};

#if GE_ENABLE_CPU_PROFILING

// Lightweight CPU profiler intended for quick, opt-in editor diagnostics.
// - Disabled by default.
// - Uses simple inclusive-time accumulation per named scope.
// - Any thread: AddSample, IsEnabled, and what copies or clears the recorded
//   frames and the flat samples (internal mutex). The rest: main thread only.
//
// Inline here: accessors that only read or write a scalar or atomic member.
// In CpuProfiler.cpp: everything touching owned storage — the sample map, the
// call tree, the frame history, the mutex — or the thread-local scope stack, so
// one process has one set of state. See the Get() definition for why.
class CpuProfiler
{
  public:
    using Clock = std::chrono::steady_clock;

    struct Sample
    {
        double totalMs = 0.0;
        std::uint32_t count = 0;
        // How many of `count` ran off the main thread: 0 is the main thread only, `count` never on it, between
        // is both. An off-main scope has this aggregate only (an ECS system also has a worker row in the call
        // tree), so this tells a worker's cost from the main thread's.
        std::uint32_t offMainCount = 0;
        // An ECS system's runs on a job worker: their summed time and count, the values of its worker row in the
        // call tree (TreeRow::onWorker).
        double workerSystemMs = 0.0;
        std::uint32_t workerSystemCount = 0;
    };

    // Node in the per-frame main-thread call tree. Children are kept in a
    // vector (stable pointers for the scope stack) plus an index by scope name
    // so repeated calls to the same scope at the same level merge into a
    // single node with accumulated totalMs/callCount.
    struct CallNode
    {
        std::string_view name;
        double totalMs = 0.0;
        std::uint32_t callCount = 0;
        std::unordered_map<std::string_view, std::size_t> childIndex;
        std::vector<std::unique_ptr<CallNode>> children;

        CallNode() = default;
        CallNode(CallNode&&) noexcept = default;
        CallNode& operator=(CallNode&&) noexcept = default;
        CallNode(const CallNode&) = delete;
        CallNode& operator=(const CallNode&) = delete;
    };

    struct TreeRow
    {
        std::string name;
        double totalMs = 0.0;
        double selfMs = 0.0;
        std::uint32_t callCount = 0;
        int depth = 0;
        // True for an ECS system that ran on a job worker: a row under kEcsSystemsScopeName with the time of
        // its runs summed. It ran beside the main thread, so its parent's selfMs does not subtract it.
        bool onWorker = false;
    };

    // A scope's runs off the main thread in one frame, summed. They have no place in the call tree.
    struct WorkerScope
    {
        std::string name;
        double totalMs = 0.0;
        std::uint32_t callCount = 0;
    };

    // One entry per frame in the ring buffer: the flattened call tree plus
    // the sum of top-level totalMs (used to feed the panel's frame chart).
    struct FrameHistoryEntry
    {
        // Counts the recorded frames of the process from 1.
        std::uint64_t number = 0;
        double totalMs = 0.0;
        std::vector<TreeRow> rows;
        // The scopes that ran off the main thread, largest totalMs first. An ECS system's worker runs are a row of
        // `rows` instead (TreeRow::onWorker).
        std::vector<WorkerScope> workerScopes;
    };

    // A copy of what the profiler recorded: the panel freezes it, and an export writes it.
    struct Reading
    {
        // The frames of the ring buffer, oldest first.
        std::vector<FrameHistoryEntry> frames;
        // The number of the slowest frame since the profiler was armed, by totalMs. 0 when none was recorded since;
        // `frames` can still hold frames from before.
        std::uint64_t worstFrameNumber = 0;
        // That frame when it left the ring buffer, and so is not in `frames`.
        std::optional<FrameHistoryEntry> olderWorstFrame;
    };

    static constexpr std::size_t kFrameHistorySize = 600;

    // Defined in CpuProfiler.cpp: one instance per process, exported from
    // Engine.dll. See that definition before making this inline again.
    static CpuProfiler& Get();

    // Main-thread detection. The first BeginFrame() call records its thread id
    // as "the main thread"; scope tracking only records tree nodes when called
    // from that thread (other threads fall back to the flat sample map).
    bool IsMainThread() const
    {
        if (!m_MainThreadKnown.load(std::memory_order_acquire))
            return false;
        return std::this_thread::get_id() == m_MainThreadId;
    }

    // The history stays while the profiler is disabled. An enable of a disabled
    // profiler arms it: the search for the worst frame starts again. Main
    // thread only.
    void SetEnabled(bool enabled);

    bool IsEnabled() const { return m_Enabled.load(std::memory_order_relaxed); }

    // Called by ScopedCpuProfile on the main thread only. No lock needed: tree
    // mutations and the panel-side reader both happen on the main thread, and
    // BeginFrame resets the tree before any scopes open in the new frame.
    CallNode* PushScope(std::string_view name);
    void PopScope(double totalMs);

    // Copies the last completed frame (BeginFrame swaps it aside, so no scope is open in it) as a flat, sorted,
    // preorder list, with the ECS systems' worker rows under kEcsSystemsScopeName (TreeRow::onWorker). Main
    // thread only.
    void CopyFrameTree(std::vector<TreeRow>& out);

    // Per-frame history accessors. History is only appended while the profiler
    // is enabled; each entry stores the flattened tree for that frame plus its
    // summed top-level totalMs, which also drives the panel's frame chart.
    std::size_t GetFrameHistorySize() const;
    void CopyFrameHistoryTotals(std::vector<float>& out) const;
    Reading SnapshotReading() const;

    void ClearFrameHistory();

    // Called once per frame by the application loop (best-effort). Ends the
    // frame before it, which goes into the history.
    void BeginFrame();

    // Call after a modal native dialog. Keeps the live frame out of the history
    // when a scope is open in it, because that scope timed the user. Between two
    // frames no scope is open, and nothing is discarded. Main thread only.
    void DiscardLiveFrame();

    /// Accumulates into the live frame's flat aggregate. `offMainThread` is the answer the scope gave when it
    /// opened (whether it is a tree node), so one scope is never a tree node and an off-main sample both. An
    /// off-main EcsSystem scope also counts in the sample's workerSystemMs, its worker row in the call tree.
    void AddSample(std::string_view name, double ms, bool offMainThread, CpuScopeKind kind);

    // Copy the last completed frame's flat aggregate (inclusive times). Reads
    // the buffer BeginFrame swaps aside, not the live frame, because every
    // caller wants a whole frame: the debug server is pumped at the top of the
    // frame microseconds after that swap, the panel's fallback describes a
    // frame, and the replay runner samples mid-frame. Frozen while the profiler
    // is disabled, like the call tree and the history.
    void CopyFrameSamples(std::vector<std::pair<std::string_view, Sample>>& out);

  private:
    // A scope's sample, and the part of its `totalMs` that its `offMainCount` runs took.
    struct SplitSample : Sample
    {
        double offMainMs = 0.0;
    };

    CpuProfiler() = default;

    // The last completed frame as preorder rows, each level sorted by totalMs, largest first. The ECS systems
    // with runs on a job worker are rows under kEcsSystemsScopeName, or top-level rows when the frame has none.
    void FlattenFrame(std::vector<TreeRow>& out) const;
    void FlattenLevel(const CallNode& node, int depth, const CallNode* workerParent, std::vector<TreeRow>& out) const;
    void CollectWorkerScopes(std::vector<WorkerScope>& out) const;

    std::atomic<bool> m_Enabled{false};

    mutable std::mutex m_Mutex;

    // Flat per-scope aggregate, double-buffered for the same reason as the
    // call tree below: m_FrameSamples is the live frame, m_LastFrameSamples is
    // the completed one every reader gets. BeginFrame swaps them rather than
    // clearing, so both bucket arrays stay alive and a steady-state frame
    // allocates nothing; a frame that adds a scope name still rehashes.
    std::unordered_map<std::string_view, SplitSample> m_FrameSamples;
    std::unordered_map<std::string_view, SplitSample> m_LastFrameSamples;

    // Main-thread call tree. m_FrameRoot is the live tree for the current
    // frame; m_LastFrameRoot is the previous frame's tree, kept stable for
    // panel readers until the next BeginFrame swap.
    CallNode m_FrameRoot;
    CallNode m_LastFrameRoot;
    std::thread::id m_MainThreadId{};
    std::atomic<bool> m_MainThreadKnown{false};

    // Ring history of flattened frames. Bounded by kFrameHistorySize.
    std::deque<FrameHistoryEntry> m_FrameHistory;
    std::uint64_t m_RecordedFrames = 0;
    bool m_DiscardLiveFrame = false;
    // True from a disarm to the next BeginFrame of a disabled profiler, which
    // drops the frame that the disarm cut.
    bool m_HasCutFrame = false;

    // The slowest of the frames recorded since the profiler was armed that
    // left m_FrameHistory. The first of those frames is number
    // m_RecordedFramesAtArm + 1.
    std::optional<FrameHistoryEntry> m_OlderWorstFrame;
    std::uint64_t m_RecordedFramesAtArm = 0;

    // Scope stack used by ScopedCpuProfile, written only from the main thread
    // (it skips the tree path off-main). Defined in CpuProfiler.cpp: one stack
    // per thread per process, and keep its only users — PushScope, PopScope,
    // BeginFrame, DiscardLiveFrame — defined there with it.
    static thread_local std::vector<CallNode*> t_ScopeStack;
};

#else // GE_ENABLE_CPU_PROFILING == 0 — shipping/user build stub.

class CpuProfiler
{
  public:
    using Clock = std::chrono::steady_clock;

    struct Sample
    {
        double totalMs = 0.0;
        std::uint32_t count = 0;
        std::uint32_t offMainCount = 0;
        double workerSystemMs = 0.0;
        std::uint32_t workerSystemCount = 0;
    };

    struct CallNode
    {
        std::string_view name;
        double totalMs = 0.0;
        std::uint32_t callCount = 0;
    };

    struct TreeRow
    {
        std::string name;
        double totalMs = 0.0;
        double selfMs = 0.0;
        std::uint32_t callCount = 0;
        int depth = 0;
        bool onWorker = false;
    };

    struct WorkerScope
    {
        std::string name;
        double totalMs = 0.0;
        std::uint32_t callCount = 0;
    };

    struct FrameHistoryEntry
    {
        std::uint64_t number = 0;
        double totalMs = 0.0;
        std::vector<TreeRow> rows;
        std::vector<WorkerScope> workerScopes;
    };

    struct Reading
    {
        std::vector<FrameHistoryEntry> frames;
        std::uint64_t worstFrameNumber = 0;
        std::optional<FrameHistoryEntry> olderWorstFrame;
    };

    static constexpr std::size_t kFrameHistorySize = 600;

    // Out-of-line for the same single-instance reason as the enabled build; the
    // stub still needs one shared object to hang the no-op calls off of.
    static CpuProfiler& Get();

    void SetEnabled(bool) {}
    bool IsEnabled() const { return false; }
    bool IsMainThread() const { return false; }
    void BeginFrame() {}
    void DiscardLiveFrame() {}
    void AddSample(std::string_view, double, bool, CpuScopeKind) {}
    CallNode* PushScope(std::string_view) { return nullptr; }
    void PopScope(double) {}
    void CopyFrameSamples(std::vector<std::pair<std::string_view, Sample>>& out) { out.clear(); }
    void CopyFrameTree(std::vector<TreeRow>& out) { out.clear(); }

    std::size_t GetFrameHistorySize() const { return 0; }
    void CopyFrameHistoryTotals(std::vector<float>& out) const { out.clear(); }
    Reading SnapshotReading() const { return {}; }
    void ClearFrameHistory() {}

  private:
    CpuProfiler() = default;
};

#endif // GE_ENABLE_CPU_PROFILING

#if GE_ENABLE_CPU_PROFILING
// RAII scope for CPU profiling. Prefer using GE_CPU_PROFILE_SCOPE("name").
class ScopedCpuProfile
{
  public:
    /// @param name NUL-terminated, statically-stored label: a map key that outlives the frame, and NVTX's
    ///             label, so a std::string temporary would dangle both.
    /// @param kind EcsSystem for the update of a scheduled ECS system.
    explicit ScopedCpuProfile(const char* name, CpuScopeKind kind = CpuScopeKind::Plain)
        : m_Nvtx(name)
        , m_Name(name)
        , m_Kind(kind)
    {
        auto& prof = CpuProfiler::Get();
        if (!prof.IsEnabled())
            return;
        m_Active = true;
        m_Start = CpuProfiler::Clock::now();
        // Main-thread scopes also populate the call tree; off-main-thread
        // scopes only feed the flat sample map.
        if (prof.IsMainThread())
        {
            prof.PushScope(m_Name);
            m_InTree = true;
        }
    }

    ~ScopedCpuProfile()
    {
        if (!m_Active)
            return;
        const auto end = CpuProfiler::Clock::now();
        const double ms = std::chrono::duration<double, std::milli>(end - m_Start).count();
        auto& prof = CpuProfiler::Get();
        if (m_InTree)
            prof.PopScope(ms);
        prof.AddSample(m_Name, ms, !m_InTree, m_Kind);
    }

    ScopedCpuProfile(const ScopedCpuProfile&) = delete;
    ScopedCpuProfile& operator=(const ScopedCpuProfile&) = delete;

  private:
    // First member: constructed before and destroyed after the timing logic, so
    // the NVTX range brackets the whole scope. Constructed unconditionally —
    // NVTX emission is deliberately independent of CpuProfiler::IsEnabled().
    ScopedNvtxRange m_Nvtx;
    std::string_view m_Name;
    CpuProfiler::Clock::time_point m_Start{};
    CpuScopeKind m_Kind = CpuScopeKind::Plain;
    bool m_Active = false;
    bool m_InTree = false;
};

#else // GE_ENABLE_CPU_PROFILING == 0

// GE_CPU_PROFILE_SCOPE expands to nothing in this configuration, so this stub
// exists only for the handful of call sites that construct the type directly.
// It carries no ScopedNvtxRange: NVTX would then be emitted by those few sites
// and by no macro site, which is less useful than emitting nothing. Building
// with ENABLE_CPU_PROFILING=OFF and ENABLE_NVTX=ON therefore yields only the
// top-level "Frame" range.
class ScopedCpuProfile
{
  public:
    explicit ScopedCpuProfile(const char*, CpuScopeKind = CpuScopeKind::Plain) {}
    ScopedCpuProfile(const ScopedCpuProfile&) = delete;
    ScopedCpuProfile& operator=(const ScopedCpuProfile&) = delete;
};

#endif // GE_ENABLE_CPU_PROFILING

/// The CPU profiler scope that holds a frame's ECS system updates. Its children in the call tree are the systems
/// that ran on the main thread and, marked TreeRow::onWorker, the systems that ran on a job worker.
inline constexpr const char* kEcsSystemsScopeName = "ECS.Systems";

/// The engine's ECS::SystemUpdateRunner: runs the system's update inside a CPU profiler scope named
/// `scopeName`, on the thread that runs the system, so each system has a row named after it.
void RunSystemInCpuProfileScope(const char* scopeName, ECS::ISystem& system, ECS::World& world, float deltaTime);

} // namespace GameEngine::Profiling

// Macro helpers
#define GE__CPU_PROF_CONCAT_INNER(a, b) a##b
#define GE__CPU_PROF_CONCAT(a, b) GE__CPU_PROF_CONCAT_INNER(a, b)

// Usage:
//   GE_CPU_PROFILE_SCOPE("SceneViewPanel.MouseMoveDrag");
#if GE_ENABLE_CPU_PROFILING
#define GE_CPU_PROFILE_SCOPE(nameLiteral) \
    ::GameEngine::Profiling::ScopedCpuProfile GE__CPU_PROF_CONCAT(__ge_cpu_prof_, __LINE__)(nameLiteral)
#else
#define GE_CPU_PROFILE_SCOPE(nameLiteral) ((void)0)
#endif
