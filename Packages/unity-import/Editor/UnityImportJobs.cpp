#include "UnityImportJobs.h"

#include "JobSystem/JobChannel.h"

#include <exception>

namespace GameEngine {

namespace {

// A throw ends at the phase: the window's caller learns of it through `onFailed`.
void RunPhase(const std::function<void()>& phase, const std::function<void(const std::string&)>& onFailed) {
    try {
        phase();
    } catch (const std::exception& e) {
        onFailed(e.what());
    } catch (...) {
        onFailed("a throw that is not a std::exception");
    }
}

} // namespace

UnityImportJobs::UnityImportJobs() = default;

UnityImportJobs::~UnityImportJobs() {
    CancelAndWait();
}

bool UnityImportJobs::Start(JobSystem::WorkStealingThreadPool& pool, std::function<void()> phase,
                            std::function<void(const std::string&)> onFailed) {
    if (!m_Channel)
        m_Channel = std::make_unique<JobSystem::JobChannel>(
            pool, JobSystem::JobChannelDesc{.Name = "Unity import", .MaxRunning = 1});
    std::erase_if(m_Phases, [](const JobSystem::TaskHandle& handle) { return handle.IsDone(); });
    JobSystem::TaskHandle handle = m_Channel->Submit(
        [phase = std::move(phase), onFailed = std::move(onFailed)] { RunPhase(phase, onFailed); });
    if (!handle.IsValid() || handle.IsCancelled())
        return false;
    m_Phases.push_back(std::move(handle));
    return true;
}

void UnityImportJobs::CancelAndWait() {
    m_CancelRequested.store(true);
    for (JobSystem::TaskHandle& handle : m_Phases)
        handle.Wait();
    m_Phases.clear();
}

} // namespace GameEngine
