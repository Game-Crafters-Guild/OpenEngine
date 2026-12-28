#pragma once

#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Testing
{
// Stands in for the engine's worker dispatcher: keeps every pipeline build the
// device queues until the test runs it, so the window in which a build is
// pending is observable. Removes itself from the device before its jobs go.
class HeldPipelineBuilds
{
  public:
    // How a build runs that the calling thread waits for (a Blocking build).
    enum class BlockingBuilds
    {
        // The device builds it on the calling thread and does not dispatch it.
        OnCallingThread,
        // The device dispatches it, and the dispatcher runs it at once and counts it. Only the
        // requests ahead (Background and Load builds) are held.
        RunAndCount,
        // As RunAndCount, and a Load build runs at once too. Only the Background builds, which hold no load,
        // are held.
        RunWithLoadBuilds,
    };

    explicit HeldPipelineBuilds(Rendering::IDevice& device,
                                BlockingBuilds blocking = BlockingBuilds::OnCallingThread)
        : m_Device(device)
    {
        Rendering::IDevice::PipelineBuildDispatcher dispatcher{
            .Dispatch = [this, blocking](std::function<void()> job, Rendering::PipelineBuildPriority priority,
                                         std::string_view pipelineName)
            {
                m_DispatchedNames.emplace_back(pipelineName);
                const bool isBlocking = priority == Rendering::PipelineBuildPriority::Blocking;
                const bool isLoad = priority == Rendering::PipelineBuildPriority::Load;
                if ((isBlocking && blocking != BlockingBuilds::OnCallingThread) ||
                    (isLoad && blocking == BlockingBuilds::RunWithLoadBuilds))
                {
                    m_BlockingCount += isBlocking ? 1u : 0u;
                    job();
                    return;
                }
                Jobs.push_back(std::move(job));
            }};
        if (blocking != BlockingBuilds::OnCallingThread)
            dispatcher.CallerMayWait = [] { return true; };
        m_Device.SetPipelineBuildDispatcher(std::move(dispatcher));
    }
    ~HeldPipelineBuilds() { m_Device.SetPipelineBuildDispatcher({}); }
    HeldPipelineBuilds(const HeldPipelineBuilds&) = delete;
    HeldPipelineBuilds& operator=(const HeldPipelineBuilds&) = delete;

    // Runs the held jobs and returns their count.
    size_t RunAll()
    {
        std::vector<std::function<void()>> jobs = std::move(Jobs);
        Jobs.clear();
        for (std::function<void()>& job : jobs)
            job();
        return jobs.size();
    }

    // The count of Blocking builds run since the last call.
    uint32_t TakeBlockingCount() { return std::exchange(m_BlockingCount, 0u); }

    // The pipelines of the builds dispatched since the last call, held and Blocking ones.
    std::vector<std::string> TakeDispatchedNames() { return std::exchange(m_DispatchedNames, {}); }

    // The debug names of the warm compute pipelines among the first interned ids. The names that one
    // call has and an earlier one lacks are the compute builds that ran in between.
    static std::set<std::string> WarmComputePipelineNames(const Rendering::IDevice& device)
    {
        constexpr uint32_t kInternedIdLimit = 4096u;
        std::set<std::string> names;
        for (uint32_t value = 1u; value <= kInternedIdLimit; ++value)
        {
            const Rendering::ComputePipelineId id{value};
            const Rendering::ComputePipelineDesc* desc = device.LookupComputePipeline(id);
            if (desc && device.TryGetWarmComputePipeline(id).IsValid())
                names.insert(desc->DebugName);
        }
        return names;
    }

    std::vector<std::function<void()>> Jobs;

  private:
    Rendering::IDevice& m_Device;
    uint32_t m_BlockingCount = 0;
    std::vector<std::string> m_DispatchedNames;
};
} // namespace GameEngine::Testing
