#include "Rendering/Core/Pipeline/FramePipelineWork.h"

#include "Logger/Logger.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

namespace GameEngine::Rendering
{
namespace
{
std::atomic<std::thread::id> s_FrameThread{};
std::mutex s_Mutex;
FramePipelineWork::Counts s_Counts;
thread_local uint32_t t_CompileDepth = 0;
// The pass that this thread records, null outside a record.
thread_local const char* t_Pass = nullptr;

bool IsFrameThread()
{
    return s_FrameThread.load(std::memory_order_relaxed) == std::this_thread::get_id();
}
} // namespace

void FramePipelineWork::SetFrameThread()
{
    s_FrameThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
}

bool FramePipelineWork::IsThreadOfTheFrame()
{
    return t_Pass != nullptr || IsFrameThread();
}

void FramePipelineWork::CountBuild(std::string_view pipeline, double milliseconds, BuildKind kind)
{
    if (!IsThreadOfTheFrame())
        return;
    const std::string_view pass = t_Pass ? t_Pass : "";
    {
        std::lock_guard lock(s_Mutex);
        ++s_Counts.Builds;
        s_Counts.LongestBuildMs = std::max(s_Counts.LongestBuildMs, milliseconds);
        if (s_Counts.RecentBuilds.size() == kRecentBuilds)
            s_Counts.RecentBuilds.erase(s_Counts.RecentBuilds.begin());
        s_Counts.RecentBuilds.push_back({std::string(pass), std::string(pipeline), milliseconds, kind});
    }
    // Each key builds once, so the lines are as many as the pipelines that nobody asked for ahead. On a device
    // that builds each request inline, a pipeline that fails builds again and logs again at each use.
    Logger::Log::Info("[FramePipelineWork] the frame {} the build of pipeline '{}' for {:.1f} ms{}{}{}",
                      kind == BuildKind::Waited ? "waited for" : "ran", pipeline, milliseconds,
                      pass.empty() ? "" : " in pass '", pass, pass.empty() ? "" : "'");
}

FramePipelineWork::Counts FramePipelineWork::Read()
{
    std::lock_guard lock(s_Mutex);
    return s_Counts;
}

FramePipelineWork::PassScope::PassScope(const char* name)
    : m_Outer(t_Pass)
{
    t_Pass = name;
}

FramePipelineWork::PassScope::~PassScope()
{
    t_Pass = m_Outer;
}

FramePipelineWork::CompileScope::CompileScope(std::string_view name)
{
    if (t_CompileDepth++ != 0 || !IsFrameThread())
        return;
    std::lock_guard lock(s_Mutex);
    ++s_Counts.Compiles;
    s_Counts.LastCompile = name;
}

FramePipelineWork::CompileScope::~CompileScope()
{
    --t_CompileDepth;
}

} // namespace GameEngine::Rendering
