#include "Editor/Vcs/VcsRemoteOperationRunner.h"

#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"

#include <cassert>
#include <exception>
#include <utility>

namespace GameEngine::Editor
{
namespace
{

std::string_view SafeProviderName(const VcsRemoteOperationRequest& request)
{
    return request.ProviderName.empty() ? std::string_view("VCS") : std::string_view(request.ProviderName);
}

std::string_view SafeActionLabel(const VcsRemoteOperationRequest& request)
{
    return request.ActionLabel.empty() ? std::string_view("Update") : std::string_view(request.ActionLabel);
}

void LogCanceledOperation(const VcsRemoteOperationRequest& request)
{
    Logger::Log::Info("{}: {} was canceled.", SafeProviderName(request), SafeActionLabel(request));
}

void LogOperationOutcome(const VcsRemoteOperationRequest& request,
                         const VCSOperationResult& result,
                         bool cancelRequested)
{
    if (result.Outcome == VCSOperationOutcome::Canceled ||
        (!result.Succeeded() && cancelRequested))
    {
        if (result.Outcome == VCSOperationOutcome::Canceled && !result.Message.empty())
            Logger::Log::Info("{}", result.Message);
        else
            LogCanceledOperation(request);
        return;
    }

    if (result.Succeeded())
    {
        if (!request.SuccessMessage.empty())
            Logger::Log::Info("{}", request.SuccessMessage);
        else
            Logger::Log::Info("{}: {} completed", SafeProviderName(request), SafeActionLabel(request));
        return;
    }

    if (!result.Message.empty())
        Logger::Log::Warning("{}", result.Message);
    else if (!request.FallbackFailureMessage.empty())
        Logger::Log::Warning("{}", request.FallbackFailureMessage);
    else
        Logger::Log::Warning("{}: {} failed. Check the remote connection and try again.",
                             SafeProviderName(request), SafeActionLabel(request));
}

VCSOperationResult ExecuteRequestGuarded(const VcsRemoteOperationRequest& request,
                                         const std::atomic<bool>& cancelFlag)
{
    try
    {
        return request.Execute(cancelFlag);
    }
    catch (const std::exception& e)
    {
        VCSOperationResult failed;
        failed.Message = std::string(SafeProviderName(request)) + ": " + std::string(SafeActionLabel(request)) +
                         " failed (" + e.what() + "). Check the remote connection and try again.";
        return failed;
    }
    catch (...)
    {
        return {};
    }
}

VcsRemoteOperationRunner* ActiveRegistryRunner()
{
    return EditorVcsProviderRegistry::Get().RemoteOperationRunner();
}

} // namespace

struct VcsRemoteOperationRunner::ActiveRun
{
    std::atomic<bool> CancelRequested{false};
    VcsRemoteOperationRequest Request;
};

struct VcsRemoteOperationRunner::ActiveTask
{
    JobSystem::TaskHandle Handle;
};

VcsRemoteOperationRunner::VcsRemoteOperationRunner(JobSystem::WorkStealingThreadPool& pool)
    : m_Channel(std::make_unique<JobSystem::JobChannel>(
          pool, JobSystem::JobChannelDesc{.Name = "VCS remote", .MaxRunning = 1}))
    , m_ActiveTask(std::make_unique<ActiveTask>())
{
}

VcsRemoteOperationRunner::~VcsRemoteOperationRunner()
{
    CancelAndWait();
}

bool VcsRemoteOperationRunner::TryStart(VcsRemoteOperationRequest request)
{
    if (!request.Execute)
        return false;

    auto run = std::make_shared<ActiveRun>();
    run->Request = std::move(request);

    std::string busyProvider;
    std::string busyAction;
    {
        std::lock_guard<std::mutex> submitLock(m_SubmitMutex);
        {
            std::lock_guard<std::mutex> stateLock(m_StateMutex);
            if (m_ActiveRun != nullptr)
            {
                busyProvider = std::string(SafeProviderName(m_ActiveRun->Request));
                busyAction = std::string(SafeActionLabel(m_ActiveRun->Request));
            }
            else
            {
                m_ActiveRun = run;
                m_StatusRevision.fetch_add(1, std::memory_order_acq_rel);
            }
        }

        if (!busyAction.empty())
        {
            Logger::Log::Info("{}: {} is already in progress. Click the status bar item to cancel it first.",
                              busyProvider, busyAction);
            return false;
        }

        JobSystem::TaskHandle handle = m_Channel->Submit([this, run]() {
            const VCSOperationResult result = ExecuteRequestGuarded(run->Request, run->CancelRequested);
            LogOperationOutcome(run->Request, result, run->CancelRequested.load(std::memory_order_acquire));
            // Release caller closures before publishing idle state so CancelAndWait joins after teardown.
            run->Request.Execute = {};
            FinishRun(run);
        });

        if (!handle.IsValid() || handle.IsCancelled())
        {
            FinishRun(run);
            return false;
        }

        std::lock_guard<std::mutex> stateLock(m_StateMutex);
        m_ActiveTask->Handle = std::move(handle);
    }

    return true;
}

bool VcsRemoteOperationRunner::CancelActive()
{
    std::lock_guard<std::mutex> stateLock(m_StateMutex);
    if (m_ActiveRun == nullptr)
        return false;
    if (!m_ActiveRun->CancelRequested.exchange(true, std::memory_order_acq_rel))
        m_StatusRevision.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

void VcsRemoteOperationRunner::CancelAndWait()
{
    (void)CancelActive();

    JobSystem::TaskHandle task;
    std::shared_ptr<ActiveRun> run;
    {
        std::lock_guard<std::mutex> submitLock(m_SubmitMutex);
        std::lock_guard<std::mutex> stateLock(m_StateMutex);
        run = m_ActiveRun;
        if (run != nullptr && !run->CancelRequested.exchange(true, std::memory_order_acq_rel))
            m_StatusRevision.fetch_add(1, std::memory_order_acq_rel);
        task = m_ActiveTask->Handle;
    }

    if (!task.IsValid())
        return;

    if (task.Cancel())
    {
        if (run != nullptr)
        {
            LogCanceledOperation(run->Request);
            run->Request.Execute = {};
        }
        FinishRun(run);
        return;
    }

    task.Wait();
}

std::uint64_t VcsRemoteOperationRunner::StatusRevision() const noexcept
{
    return m_StatusRevision.load(std::memory_order_acquire);
}

VcsRemoteOperationStatus VcsRemoteOperationRunner::GetStatus() const
{
    std::lock_guard<std::mutex> stateLock(m_StateMutex);
    if (m_ActiveRun == nullptr)
        return {};
    VcsRemoteOperationStatus status;
    status.Running = true;
    status.Canceling = m_ActiveRun->CancelRequested.load(std::memory_order_acquire);
    status.ProviderName = m_ActiveRun->Request.ProviderName;
    status.ActionLabel = m_ActiveRun->Request.ActionLabel;
    status.ProgressLabel = m_ActiveRun->Request.ProgressLabel;
    return status;
}

void VcsRemoteOperationRunner::FinishRun(const std::shared_ptr<ActiveRun>& run)
{
    std::lock_guard<std::mutex> stateLock(m_StateMutex);
    if (m_ActiveRun != run)
        return;
    m_ActiveRun.reset();
    m_StatusRevision.fetch_add(1, std::memory_order_acq_rel);
}

std::string VcsProgressLabelForAction(std::string_view actionLabel)
{
    if (EqualsIgnoreCase(actionLabel, "Push"))
        return "Pushing";
    if (EqualsIgnoreCase(actionLabel, "Pull"))
        return "Pulling";
    if (EqualsIgnoreCase(actionLabel, "Update"))
        return "Updating";
    if (EqualsIgnoreCase(actionLabel, "Sync"))
        return "Syncing";
    return actionLabel.empty() ? std::string("Updating") : std::string(actionLabel);
}

bool RunVcsRemoteOperation(VcsRemoteOperationRequest request)
{
    VcsRemoteOperationRunner* const runner = ActiveRegistryRunner();
    if (runner != nullptr)
        return runner->TryStart(std::move(request));

    Logger::Log::Error("{}: {} could not start because no VCS remote operation runner is bound.",
                       SafeProviderName(request), SafeActionLabel(request));
    assert(runner != nullptr && "RunVcsRemoteOperation requires a bound VcsRemoteOperationRunner");
    return false;
}

} // namespace GameEngine::Editor
