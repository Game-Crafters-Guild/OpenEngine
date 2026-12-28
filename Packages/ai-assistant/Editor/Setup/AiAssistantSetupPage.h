#pragma once

#include "Providers/CliSessionProvider.h"
#include "Providers/SetupStatus.h"
#include "UI/UIElement.h"
#include "UI/UIManagerRef.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine
{
namespace Platform
{
enum class SecretStoreStatus : uint8_t;
}
class AiAssistantApiKeyRow;
class AiAssistantProgramList;
class Button;
class Dropdown;
class Foldout;
class IAgentProvider;
class Label;
class TextField;
class Toggle;
class UIManager;

namespace EditorUI
{
class SetupStepList;
}

/// Settings > AI Assistant (AiAssistantSetup/AiAssistantSetupPage.uxml). Its checks and Find it run as
/// jobs of the package's setup channel on `jobs`, never on the UI thread.
class AiAssistantSetupPage final : public UIElement
{
public:
    AiAssistantSetupPage(JobSystem::WorkStealingThreadPool& jobs, CliSessionProvider::SearchRoots searchRoots);
    /// Cancels a check and Find it without a wait; a key write that a check runs first still ends in its job.
    ~AiAssistantSetupPage() override;

protected:
    void OnOwnerManagerChanged(UIManager* owner) override;

private:
    struct PendingCheck;
    struct PendingFind;

    bool Build(UIManager& ui);
    void ShowConnection();
    void ShowAssistantChoices(const std::string& assistant);
    void ShowMethodChoices(const std::string& providerId);
    void ShowExecutableRow(const std::string& providerId);
    /// The executable field's tooltip: the whole path it holds, or what it takes when it is empty.
    void ShowExecutableTooltip();
    void ShowOptions(const std::string& providerId);
    void ShowOptionsSummary(const std::string& providerId);
    /// Shows `status` as the chosen connection's checklist: the summary pill, the line beside
    /// it and one row per step. `keySaved` tells a saved Claude API key from one in the environment.
    void ShowStatus(const SetupStatus& status, bool keySaved);
    /// The steps of `status`, then the plan's steps that have not ended; the first of those
    /// runs while `running`.
    void ShowSteps(const SetupStatus& status, bool running);
    /// Stores the connection's program path, which checks it, then shows the stored value in its field.
    void StoreExecutable(const std::string& executable);
    /// Stores the Node.js path, then shows the stored value in its field.
    void StoreNodeExecutable(const std::string& node);
    /// Writes Find it's chosen program into the executable field and stores it, which checks it.
    void UseProgram(const std::string& path);

    /// Starts Find it for the chosen connection's program and shows the list as it searches.
    void StartFind();
    static void RunFind(const std::shared_ptr<PendingFind>& pending, const std::shared_ptr<CliSessionProvider>& session,
                        const CliSessionProvider::SearchRoots& roots);
    /// Shows the candidates of a Find it that ended, and the steps again with the list's fix.
    void PollFind();
    /// Stops Find it, without a wait, and hides its list.
    void CancelFind();
    /// An empty search: a note when the configured program passed the last check, else the error.
    void ShowEmptyFind();

    /// Starts a check as a job that is never dropped; a `keyWrite` that is not empty runs first in it.
    void StartCheck(std::function<Platform::SecretStoreStatus()> keyWrite);
    static void RunCheck(std::shared_ptr<PendingCheck> pending, std::shared_ptr<IAgentProvider> provider,
                         std::string node, uint16_t port);
    /// Stops the check in flight and starts one that writes the key store first.
    void WriteKey(std::function<Platform::SecretStoreStatus()> keyWrite);
    /// Hands the result of each cancelled check's key write to the key row once the write has ended.
    void PollWritingChecks();
    /// A key write of any page is unfinished, or one of this page has not handed its result over.
    bool KeyWriteOutstanding() const;
    /// Starts a check, or holds it while KeyWriteOutstanding().
    void StartOrHoldCheck();
    /// Starts the held check once no key write is outstanding.
    void StartHeldCheck();
    /// Hands the end of a key write to the key row; a changed key makes the panel check again.
    void ShowKeyWriteResult(Platform::SecretStoreStatus status);
    void CancelCheck();
    /// Runs a new check when SetupGeneration() moved since the page last checked.
    void FollowSetup();
    void Refresh();
    void PollCheck();
    void StopRefresh();

    bool m_Built = false;
    UIElement* m_AssistantHost = nullptr;
    UIElement* m_MethodHost = nullptr;
    Label* m_MethodNeeds = nullptr;
    Label* m_SetupHeader = nullptr;
    UIElement* m_ExecutableRow = nullptr;
    Label* m_ExecutableLabel = nullptr;
    TextField* m_ExecutableField = nullptr;
    UIElement* m_ProgramsHost = nullptr;
    AiAssistantProgramList* m_Programs = nullptr;
    AiAssistantApiKeyRow* m_ApiKeyRow = nullptr;
    EditorUI::SetupStepList* m_Steps = nullptr;
    Foldout* m_Options = nullptr;
    UIElement* m_ModelRow = nullptr;
    Dropdown* m_ModelDropdown = nullptr;
    UIElement* m_EffortRow = nullptr;
    Dropdown* m_EffortDropdown = nullptr;
    UIElement* m_CodexModelRow = nullptr;
    TextField* m_CodexModelField = nullptr;
    Dropdown* m_ModeDropdown = nullptr;
    UIElement* m_NodeRow = nullptr;
    TextField* m_NodeField = nullptr;
    UIElement* m_DictationRows = nullptr;
    Toggle* m_HoldToSpeak = nullptr;
    Toggle* m_SendWhenMicStops = nullptr;

    /// What the choice fields show, so a choice made on the page does not rebuild the field
    /// the user is working in.
    std::string m_ShownAssistant;
    std::string m_ShownProvider;

    /// The steps of the check that runs or ran last, before any ends (IAgentProvider::SetupPlan).
    std::vector<SetupStep> m_Plan;
    /// The result of the last check that ended for the shown connection, while m_HasStatus.
    SetupStatus m_LastStatus;
    bool m_LastKeySaved = false;
    bool m_HasStatus = false;
    std::shared_ptr<PendingCheck> m_Pending;
    /// Cancelled checks whose key write has not handed its result to the row yet.
    std::vector<std::shared_ptr<PendingCheck>> m_WritingChecks;
    /// A check waits for a key write (StartOrHoldCheck).
    bool m_HoldsCheck = false;
    /// How many steps of the running check the list shows.
    size_t m_ShownStepCount = 0;
    JobSystem::WorkStealingThreadPool& m_JobSystem;
    /// The package's setup channel (SetupJobs), held from the first check or Find it.
    std::shared_ptr<JobSystem::JobChannel> m_Jobs;
    CliSessionProvider::SearchRoots m_SearchRoots;
    std::shared_ptr<PendingFind> m_Find;
    /// The last search found nothing; its error, and its note for a configured program that passes.
    bool m_FindIsEmpty = false;
    std::string m_EmptyFindError;
    std::string m_EmptyFindNote;
    /// The program step's fix while the list shows that the search found nothing.
    std::string m_NothingFoundFix;
    bool m_EmptyFindShowsError = false;
    uint64_t m_SeenSetupGeneration = 0;
    uint64_t m_SeenProviderGeneration = 0;
    uint64_t m_SeenModelGeneration = 0;
    UIManagerRef m_RefreshManager;
    uint64_t m_RefreshToken = 0;
};
} // namespace GameEngine
