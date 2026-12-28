#include "AgentSetupWatch.h"

#include "AgentSessionState.h"
#include "AiAssistantSettings.h"
#include "SetupJobs.h"
#include "Providers/CancelToken.h"
#include "Providers/ClaudeApiProvider.h"
#include "Providers/IAgentProvider.h"
#include "Providers/SetupStatus.h"

#include "JobSystem/JobChannel.h"
#include "Logger/Logger.h"

#include <exception>
#include <mutex>
#include <optional>
#include <utility>

namespace GameEngine
{
namespace
{
// The first failed step as the panel's notice says it: the finding, then the fix.
std::string ProblemText(const SetupStep& step)
{
    return step.Fix.empty() ? step.Found : step.Found + " " + step.Fix;
}

// What the failed step `step` is: the login step that found no login, the key step, and a program step
// that ran nothing or could not start (the look's result, a path that names no file). A login step that
// failed otherwise, and a command script, which is there but not run, are Other.
AgentSetupWatch::ProblemKind KindOf(const SetupStep& step)
{
    if (step.Name == CliSessionProvider::kLoggedInStep)
        return step.Found == CliSessionProvider::kNotLoggedInFinding ? AgentSetupWatch::ProblemKind::SignedOut
                                                                     : AgentSetupWatch::ProblemKind::Other;
    if (step.Name == ClaudeApiProvider::kApiKeyStep)
        return AgentSetupWatch::ProblemKind::KeyMissing;
    if (step.PicksProgram && step.ExitCode == -1 && !CliSessionProvider::IsCommandScript(step.Program))
        return AgentSetupWatch::ProblemKind::ProgramMissing;
    return AgentSetupWatch::ProblemKind::Other;
}

SetupStatus FailedStatus(std::string found)
{
    return {.Steps = {{.Name = "Setup check",
                       .State = SetupStepState::Failed,
                       .Found = std::move(found),
                       .Fix = "Open Settings > AI Assistant and click Check again; the editor log has the details."}}};
}

// What a job that threw reports, so the panel never keeps "Checking setup..." for good. Call it
// only inside a catch block.
SetupStatus ThrownStatus(const IAgentProvider& provider)
{
    try
    {
        throw;
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("AI Assistant: the panel's setup check for '{}' threw: {}", provider.Id(), e.what());
        return FailedStatus("The setup check stopped with an error: " + std::string(e.what()) + ".");
    }
    catch (...)
    {
        Logger::Log::Error("AI Assistant: the panel's setup check for '{}' threw a non-standard exception",
                           provider.Id());
        return FailedStatus("The setup check stopped with an unknown error.");
    }
}
} // namespace

// Written by the job, read by TakeResult() on the UI thread. Done with no Status means the look
// found nothing wrong.
struct AgentSetupWatch::PendingCheck
{
    CancelToken Cancel;
    std::mutex Mutex;
    bool Done = false;
    std::optional<SetupStatus> Status;
};

AgentSetupWatch::AgentSetupWatch(JobSystem::WorkStealingThreadPool& jobs, CliSessionProvider::SearchRoots searchRoots)
    : m_JobSystem(jobs)
    , m_SearchRoots(std::move(searchRoots))
{
}

AgentSetupWatch::~AgentSetupWatch()
{
    Cancel();
}

bool AgentSetupWatch::Update(const std::string& providerId)
{
    const State shownState = m_State;
    const std::string shownProblem = m_Problem;
    const ProblemKind shownKind = m_ProblemKind;
    const bool shownCheckSetupLeads = m_CheckSetupLeads;
    const uint64_t generation = AiAssistantSettings::SetupGeneration();
    if (!m_Started || providerId != m_ProviderId || generation != m_SeenGeneration)
    {
        m_Started = true;
        m_ProviderId = providerId;
        m_SeenGeneration = generation;
        Start(/*wholeCheck=*/false);
    }
    TakeResult();
    // The state follows the provider's own pass: a turn's check sets Ready, and a pass that the provider
    // dropped (a changed key) drops Ready, with no word from a page.
    const bool passing = m_State == State::Ready || m_State == State::ReadyLimited;
    if (m_State == State::NotChecked || passing)
    {
        const std::shared_ptr<IAgentProvider> provider = AgentSessionState::Get().Provider(m_ProviderId);
        const bool checked = provider && provider->SetupChecked();
        if (m_State == State::NotChecked && checked)
            m_State = State::Ready;
        else if (passing && !checked)
            m_State = State::NotChecked;
    }
    return m_State != shownState || m_Problem != shownProblem || m_ProblemKind != shownKind ||
           m_CheckSetupLeads != shownCheckSetupLeads;
}

void AgentSetupWatch::CheckNow()
{
    if (!m_Started)
        return;
    m_SeenGeneration = AiAssistantSettings::SetupGeneration();
    Start(/*wholeCheck=*/true);
}

void AgentSetupWatch::Start(bool wholeCheck)
{
    Cancel();
    m_Problem.clear();
    m_ProblemKind = ProblemKind::None;
    m_CheckSetupLeads = false;
    std::shared_ptr<IAgentProvider> provider = AgentSessionState::Get().Provider(m_ProviderId);
    if (!provider)
    {
        m_State = State::NotReady;
        m_Problem = "Unknown provider '" + m_ProviderId + "': choose one in the provider menu.";
        m_ProblemKind = ProblemKind::Other;
        return;
    }
    m_State = State::Checking;
    if (!m_Jobs)
        m_Jobs = SetupJobs::Channel(m_JobSystem);
    auto pending = std::make_shared<PendingCheck>();
    m_Pending = pending;
    // The job holds the provider and the result, never this watch.
    if (wholeCheck)
        m_Jobs->Submit([pending, provider = std::move(provider)] { RunCheck(pending, provider); });
    else
        m_Jobs->Submit([pending, provider = std::move(provider), roots = m_SearchRoots]
                       { RunLook(pending, provider, roots); });
}

void AgentSetupWatch::RunLook(const std::shared_ptr<PendingCheck>& pending,
                              const std::shared_ptr<IAgentProvider>& provider,
                              const CliSessionProvider::SearchRoots& roots)
{
    std::optional<SetupStatus> status;
    try
    {
        if (std::optional<SetupStep> problem = provider->FindSetupProblemWithoutRunning(roots.PathFolders))
            status = SetupStatus{.Steps = {*std::move(problem)}};
    }
    catch (...)
    {
        status = ThrownStatus(*provider);
    }
    std::lock_guard lock(pending->Mutex);
    pending->Status = std::move(status);
    pending->Done = true;
}

void AgentSetupWatch::RunCheck(const std::shared_ptr<PendingCheck>& pending,
                               const std::shared_ptr<IAgentProvider>& provider)
{
    SetupStatus status;
    try
    {
        status = provider->CheckSetup(pending->Cancel, SetupSurface::PanelNotice, {});
    }
    catch (...)
    {
        status = ThrownStatus(*provider);
    }
    std::lock_guard lock(pending->Mutex);
    pending->Status = std::move(status);
    pending->Done = true;
}

void AgentSetupWatch::TakeResult()
{
    if (!m_Pending)
        return;
    std::optional<SetupStatus> status;
    {
        std::lock_guard lock(m_Pending->Mutex);
        if (!m_Pending->Done)
            return;
        status = std::move(m_Pending->Status);
    }
    m_Pending.reset();
    if (!status)
    {
        m_State = State::NotChecked;
        return;
    }
    Show(*status);
}

void AgentSetupWatch::Show(const SetupStatus& status)
{
    const SetupStep* problem = status.FirstProblem();
    if (status.Ready())
    {
        m_State = problem ? State::ReadyLimited : State::Ready;
        return;
    }
    m_State = State::NotReady;
    m_Problem = problem ? ProblemText(*problem) : std::string();
    m_ProblemKind = problem ? KindOf(*problem) : ProblemKind::Other;
    m_CheckSetupLeads = problem && problem->Name == CliSessionProvider::kLoggedInStep && !problem->PicksProgram;
}

void AgentSetupWatch::Cancel()
{
    if (m_Pending)
        m_Pending->Cancel.Cancel();
    m_Pending.reset();
}
} // namespace GameEngine
