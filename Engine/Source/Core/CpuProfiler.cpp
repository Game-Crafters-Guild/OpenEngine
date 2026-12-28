#include "Core/CpuProfiler.h"

#include "ECS/Systems.h"

#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Profiling
{

// Defined here rather than header-inline so the function-local static has
// exactly ONE storage location: inside Engine.dll's data segment, exported via
// the generated exports.def. Every module that links Engine's import lib
// (Editor.exe, its panels, the debug server) resolves this same instance, so
// scopes recorded from Engine.dll — UIManager, SceneTlas, AssetManager,
// RenderServices, and every terrain system — are visible to the editor-side
// panel and get_cpu_profiler handler that read them. When Get() was
// header-inline each linked image compiled its own function-local static: the
// editor armed and read its own instance while Application::MainLoop cleared
// frames on Engine.dll's, so the flat list held only Apps/Editor scopes and
// accumulated forever, and the call tree stayed empty because BeginFrame never
// ran on the instance that was armed. Same failure and same fix as
// DebugMetrics::Get() (see DebugMetrics.cpp).
//
// KNOWN LIMIT: GameEngine.Native.dll statically links its own copy of Engine
// (GE_SCRIPTING_STATIC), so code executing inside that DLL still sees a separate
// CpuProfiler instance. This is the pre-existing dual-static family; if a
// script-side producer ever needs to publish into the shared instance, the
// GE_SetHost* redirection pattern would apply. Intentionally not addressed here.
CpuProfiler& CpuProfiler::Get()
{
    static CpuProfiler s;
    return s;
}

#if GE_ENABLE_CPU_PROFILING

namespace
{

// One row of one level of the flattened tree: a main-thread scope (Node), or an ECS system that ran on a job
// worker (Worker, named WorkerName).
struct LevelRow
{
    const CpuProfiler::CallNode* Node = nullptr;
    std::string_view WorkerName;
    const CpuProfiler::Sample* Worker = nullptr;
    double TotalMs = 0.0;
};

// The first node named `name` in a depth-first walk below `node`, or null.
const CpuProfiler::CallNode* FindNode(const CpuProfiler::CallNode& node, std::string_view name)
{
    for (const auto& child : node.children)
    {
        if (child->name == name)
            return child.get();
        if (const CpuProfiler::CallNode* found = FindNode(*child, name))
            return found;
    }
    return nullptr;
}

} // namespace

// One row for each child of `node`, then its subtree. The children of `workerParent` also hold a row for each ECS
// system with runs on a job worker. selfMs subtracts the main-thread children only: a worker row ran beside them.
void CpuProfiler::FlattenLevel(const CallNode& node, int depth, const CallNode* workerParent,
                               std::vector<TreeRow>& out) const
{
    std::vector<LevelRow> level;
    level.reserve(node.children.size());
    for (const auto& child : node.children)
        level.push_back({child.get(), {}, nullptr, child->totalMs});
    if (&node == workerParent)
    {
        for (const auto& [name, sample] : m_LastFrameSamples)
        {
            if (sample.workerSystemCount > 0)
                level.push_back({nullptr, name, &sample, sample.workerSystemMs});
        }
    }
    std::sort(level.begin(), level.end(), [](const LevelRow& a, const LevelRow& b) { return a.TotalMs > b.TotalMs; });

    for (const LevelRow& entry : level)
    {
        CpuProfiler::TreeRow row;
        row.depth = depth;
        if (!entry.Node)
        {
            row.name.assign(entry.WorkerName.data(), entry.WorkerName.size());
            row.totalMs = entry.Worker->workerSystemMs;
            row.selfMs = entry.Worker->workerSystemMs;
            row.callCount = entry.Worker->workerSystemCount;
            row.onWorker = true;
            out.push_back(std::move(row));
            continue;
        }
        double childrenMs = 0.0;
        for (const auto& grandchild : entry.Node->children)
            childrenMs += grandchild->totalMs;
        row.name.assign(entry.Node->name.data(), entry.Node->name.size());
        row.totalMs = entry.Node->totalMs;
        row.selfMs = std::max(0.0, entry.Node->totalMs - childrenMs);
        row.callCount = entry.Node->callCount;
        out.push_back(std::move(row));
        FlattenLevel(*entry.Node, depth + 1, workerParent, out);
    }
}

void CpuProfiler::FlattenFrame(std::vector<TreeRow>& out) const
{
    const CallNode* systemsScope = FindNode(m_LastFrameRoot, kEcsSystemsScopeName);
    FlattenLevel(m_LastFrameRoot, 0, systemsScope ? systemsScope : &m_LastFrameRoot, out);
}

void CpuProfiler::CollectWorkerScopes(std::vector<WorkerScope>& out) const
{
    for (const auto& [name, sample] : m_LastFrameSamples)
    {
        if (sample.offMainCount > sample.workerSystemCount)
            out.push_back({std::string(name), sample.offMainMs - sample.workerSystemMs,
                           sample.offMainCount - sample.workerSystemCount});
    }
    std::sort(out.begin(), out.end(),
              [](const WorkerScope& a, const WorkerScope& b) { return a.totalMs > b.totalMs; });
}

// One definition, in Engine.dll, for the same reason as Get(): a header-inline
// PushScope would give each image its own thread_local stack, so a nested
// engine scope would attach to the tree root instead of the editor scope that
// called it.
thread_local std::vector<CpuProfiler::CallNode*> CpuProfiler::t_ScopeStack{};

CpuProfiler::CallNode* CpuProfiler::PushScope(std::string_view name)
{
    CallNode* parent = t_ScopeStack.empty() ? &m_FrameRoot : t_ScopeStack.back();
    auto it = parent->childIndex.find(name);
    CallNode* node = nullptr;
    if (it == parent->childIndex.end())
    {
        auto nn = std::make_unique<CallNode>();
        nn->name = name;
        node = nn.get();
        parent->childIndex.emplace(name, parent->children.size());
        parent->children.push_back(std::move(nn));
    }
    else
    {
        node = parent->children[it->second].get();
    }
    t_ScopeStack.push_back(node);
    return node;
}

void CpuProfiler::PopScope(double totalMs)
{
    if (t_ScopeStack.empty())
        return;
    CallNode* node = t_ScopeStack.back();
    t_ScopeStack.pop_back();
    node->totalMs += totalMs;
    node->callCount += 1;
}

void CpuProfiler::CopyFrameTree(std::vector<TreeRow>& out)
{
    out.clear();
    // Only BeginFrame writes the last frame's buffers, on the main thread, so this main-thread read takes no lock.
    FlattenFrame(out);
}

std::size_t CpuProfiler::GetFrameHistorySize() const
{
    std::scoped_lock lock(m_Mutex);
    return m_FrameHistory.size();
}

void CpuProfiler::CopyFrameHistoryTotals(std::vector<float>& out) const
{
    std::scoped_lock lock(m_Mutex);
    out.clear();
    out.reserve(m_FrameHistory.size());
    for (const auto& e : m_FrameHistory)
        out.push_back(static_cast<float>(e.totalMs));
}

CpuProfiler::Reading CpuProfiler::SnapshotReading() const
{
    std::scoped_lock lock(m_Mutex);
    Reading reading;
    reading.frames.assign(m_FrameHistory.begin(), m_FrameHistory.end());
    const FrameHistoryEntry* worst = nullptr;
    for (const FrameHistoryEntry& frame : m_FrameHistory)
    {
        if (frame.number > m_RecordedFramesAtArm && (!worst || frame.totalMs > worst->totalMs))
            worst = &frame;
    }
    if (m_OlderWorstFrame && (!worst || m_OlderWorstFrame->totalMs > worst->totalMs))
    {
        worst = &*m_OlderWorstFrame;
        reading.olderWorstFrame = m_OlderWorstFrame;
    }
    reading.worstFrameNumber = worst ? worst->number : 0;
    return reading;
}

void CpuProfiler::ClearFrameHistory()
{
    std::scoped_lock lock(m_Mutex);
    m_FrameHistory.clear();
    m_OlderWorstFrame.reset();
}

void CpuProfiler::SetEnabled(bool enabled)
{
    if (m_Enabled.exchange(enabled, std::memory_order_relaxed) == enabled)
        return;
    std::scoped_lock lock(m_Mutex);
    if (!enabled)
    {
        m_HasCutFrame = true;
        return;
    }
    m_OlderWorstFrame.reset();
    m_RecordedFramesAtArm = m_RecordedFrames;
}

void CpuProfiler::DiscardLiveFrame()
{
    m_DiscardLiveFrame = !t_ScopeStack.empty();
}

void CpuProfiler::BeginFrame()
{
    // Record the main thread id the first time BeginFrame runs. The app
    // loop is single-threaded and calls this from the main thread, which
    // gives us a stable anchor for IsMainThread() without an explicit
    // initialization step.
    if (!m_MainThreadKnown.load(std::memory_order_acquire))
    {
        m_MainThreadId = std::this_thread::get_id();
        m_MainThreadKnown.store(true, std::memory_order_release);
    }

    if (!IsEnabled())
    {
        // What the cut frame recorded must not count in the first frame after the next arm.
        if (std::exchange(m_HasCutFrame, false))
        {
            std::scoped_lock lock(m_Mutex);
            m_FrameSamples.clear();
            m_FrameRoot = CallNode{};
            t_ScopeStack.clear();
            m_DiscardLiveFrame = false;
        }
        return;
    }
    std::scoped_lock lock(m_Mutex);

    // Swap, don't clear: readers get the frame that just finished, because
    // every one of them wants a whole frame and the debug server is pumped at
    // the very top of the frame — microseconds after this point, with nothing
    // yet recorded in the live map. The swap also hands m_FrameSamples the
    // other map's buckets, so the clear below keeps that capacity and a
    // steady-state frame costs no allocation.
    m_LastFrameSamples.swap(m_FrameSamples);
    m_FrameSamples.clear();

    // Move the just-finished frame into the readable buffer so panels
    // always see a fully-popped tree. Reset the live tree for the new
    // frame. The scope stack should be empty at this point — BeginFrame
    // is called between frames, outside any profiled scope.
    m_LastFrameRoot = std::move(m_FrameRoot);
    m_FrameRoot = CallNode{};
    t_ScopeStack.clear();

    // Push the just-finished frame into the ring history so panels can
    // scrub across past frames. Skip the very first BeginFrame after
    // enable: at that moment m_LastFrameRoot is empty and would add a
    // zero-entry spike.
    const bool discard = std::exchange(m_DiscardLiveFrame, false);
    if (!m_LastFrameRoot.children.empty() && !discard)
    {
        FrameHistoryEntry entry;
        entry.number = ++m_RecordedFrames;
        FlattenFrame(entry.rows);
        CollectWorkerScopes(entry.workerScopes);
        for (const auto& child : m_LastFrameRoot.children)
            entry.totalMs += child->totalMs;
        m_FrameHistory.push_back(std::move(entry));
        while (m_FrameHistory.size() > kFrameHistorySize)
        {
            FrameHistoryEntry& oldest = m_FrameHistory.front();
            if (oldest.number > m_RecordedFramesAtArm &&
                (!m_OlderWorstFrame || oldest.totalMs > m_OlderWorstFrame->totalMs))
                m_OlderWorstFrame = std::move(oldest);
            m_FrameHistory.pop_front();
        }
    }
}

void CpuProfiler::AddSample(std::string_view name, double ms, bool offMainThread, CpuScopeKind kind)
{
    if (!IsEnabled())
        return;
    if (name.empty())
        return;
    std::scoped_lock lock(m_Mutex);
    SplitSample& s = m_FrameSamples[name];
    s.totalMs += ms;
    s.count += 1;
    if (offMainThread)
    {
        s.offMainCount += 1;
        s.offMainMs += ms;
    }
    if (offMainThread && kind == CpuScopeKind::EcsSystem)
    {
        s.workerSystemMs += ms;
        s.workerSystemCount += 1;
    }
}

void CpuProfiler::CopyFrameSamples(std::vector<std::pair<std::string_view, Sample>>& out)
{
    out.clear();
    std::scoped_lock lock(m_Mutex);
    out.reserve(m_LastFrameSamples.size());
    for (const auto& kv : m_LastFrameSamples)
    {
        out.emplace_back(kv.first, kv.second);
    }
}

#endif // GE_ENABLE_CPU_PROFILING

void RunSystemInCpuProfileScope(const char* scopeName, ECS::ISystem& system, ECS::World& world, float deltaTime)
{
    const ScopedCpuProfile scope(scopeName, CpuScopeKind::EcsSystem);
    system.Update(world, deltaTime);
}

} // namespace GameEngine::Profiling
