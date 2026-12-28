#include "Setup/AiAssistantSetupPage.h"

#include "AgentSessionState.h"
#include "AgentStatusMessages.h"
#include "AiAssistantSettings.h"
#include "AssistantAttachment.h"
#include "AssistantMode.h"
#include "Providers/CancelToken.h"
#include "Providers/ClaudeApiProvider.h"
#include "Providers/ClaudeSessionProvider.h"
#include "Providers/CliSessionProvider.h"
#include "Providers/CodexSessionProvider.h"
#include "Providers/IAgentProvider.h"
#include "Providers/SetupStatus.h"
#include "Setup/AiAssistantApiKeyRow.h"
#include "Setup/AiAssistantProgramList.h"
#include "SetupJobs.h"

#include "Core/Engine.h"
#include "Editor/Registries/DebugRequestGateRegistry.h"
#include "JobSystem/JobChannel.h"
#include "Logger/Logger.h"
#include "Platform/SecretStore.h"
#include "Platform/Shell.h"
#include "Platform/SpeechInput.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/PictureChoiceField.h"
#include "UI/Controls/SetupStepList.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{
constexpr const char* kLayoutAssetPath = "ai-assistant:Editor/UI/controls/AiAssistantSetup/AiAssistantSetupPage.uxml";
constexpr const char* kStyleAssetPath = "Editor/UI/controls/AiAssistantSetup/AiAssistantSetupPage.css";
constexpr const char* kPackageAlias = "ai-assistant";
// The fix of a Find it that stopped with an error.
constexpr const char* kFindAgainFix = "Click Find it again; the editor log has the details.";
// The program step's fix while Find it's list shows a program to use.
constexpr const char* kUseAboveFix = "Click Use beside a program above, or Browse... to pick one.";
// The pill when a key is saved and the network stopped Key accepted; "Ready, limited" keeps the
// meaning "conversation only".
constexpr const char* kSavedNotCheckedStatus = "Saved, not checked";

constexpr const char* kModeTooltip = "What the assistant may do in the editor when a new conversation starts; the "
                                     "panel's mode control changes it, and a resumed session keeps its own.";
constexpr const char* kEffortTooltip = "How much a Claude (Subscription) turn reasons before it answers. The provider "
                                       "menu in the panel changes it too.";
constexpr const char* kCodexModelTooltip =
    "The model a Codex (Subscription) turn asks for, as Codex names it; empty uses Codex's own default.";
constexpr const char* kHoldToSpeakTooltip = "Press and hold the microphone beside Send to dictate; releasing it "
                                            "stops. Off: a click starts dictation and a second click stops it.";
constexpr const char* kSendWhenMicStopsTooltip = "Stopping the microphone sends the dictated prompt once its last "
                                                 "words arrive. Typing while dictating never sends.";
// The executable fields' tooltips name each program's file on this platform.
#if defined(_WIN32)
constexpr const char* kClaudeExecutableTooltip = "The claude program: a name found on PATH or a full path to claude.exe.";
constexpr const char* kCodexExecutableTooltip =
    "The codex program: a name found on PATH or a full path to codex.exe, the native program (not codex.cmd).";
constexpr const char* kNodeExecutableTooltip = "The node program that runs the editor's tools for the assistant "
                                               "(Node 20 or later): a name found on PATH or a full path to node.exe.";
#else
constexpr const char* kClaudeExecutableTooltip = "The claude program: a name found on PATH or a full path to it.";
constexpr const char* kCodexExecutableTooltip = "The codex program: a name found on PATH or a full path to it.";
constexpr const char* kNodeExecutableTooltip = "The node program that runs the editor's tools for the assistant "
                                               "(Node 20 or later): a name found on PATH or a full path to it.";
#endif

// A status of one failed step, for a check that threw.
SetupStatus ThrownStatus(std::string found)
{
    return {.Steps = {{.Name = "Setup check",
                       .State = SetupStepState::Failed,
                       .Found = std::move(found),
                       .Fix = "Click Check again; the editor log has the details."}}};
}

EditorUI::SetupStepList::State ListState(SetupStepState state)
{
    switch (state)
    {
    case SetupStepState::Waiting:
        return EditorUI::SetupStepList::State::Waiting;
    case SetupStepState::Running:
        return EditorUI::SetupStepList::State::Running;
    case SetupStepState::Passed:
        return EditorUI::SetupStepList::State::Passed;
    case SetupStepState::Warning:
        return EditorUI::SetupStepList::State::Warning;
    case SetupStepState::Failed:
        return EditorUI::SetupStepList::State::Failed;
    }
    return EditorUI::SetupStepList::State::Waiting;
}

// `text` as a sentence: with a full stop at its end.
std::string Sentence(std::string text)
{
    if (!text.empty() && text.back() != '.')
        text += '.';
    return text;
}

bool KeyNotChecked(const SetupStatus& status)
{
    const SetupStep* problem = status.FirstProblem();
    return problem && problem->Name == ClaudeApiProvider::kKeyAcceptedStep;
}

// The line beside a Ready pill: the last passed step's finding before the editor's tools (the
// login, or the API key), then the connection the panel uses, or what the warning limits: the
// editor's tools. A key the network stopped from being checked gets the one action instead.
std::string ReadySummary(const SetupStatus& status, std::string_view label)
{
    if (KeyNotChecked(status))
        return "Click Check again, or send a prompt, to check the key.";
    const SetupStep* shown = nullptr;
    for (const SetupStep& step : status.Steps)
        if (step.State == SetupStepState::Passed && step.Name != CliSessionProvider::kEditorToolsStep)
            shown = &step;
    std::string uses = "The AI Assistant panel uses " + std::string(label) + ".";
    if (status.FirstProblem())
        uses = "Conversation only: the editor's tools are off.";
    return shown ? Sentence(shown->Found) + " " + uses : uses;
}

std::string StepsToFix(size_t count)
{
    return count == 1 ? "1 step to fix." : std::to_string(count) + " steps to fix.";
}

void SetHidden(UIElement& element, bool hidden)
{
    if (hidden)
        element.AddClass("hidden");
    else
        element.RemoveClass("hidden");
}

bool IsSubscription(std::string_view providerId)
{
    return providerId == ClaudeSessionProvider::kId || providerId == CodexSessionProvider::kId;
}

// The session whose Editor tools step the page runs after `provider`'s own steps pass; null for
// a provider that cannot act in the editor.
CliSessionProvider* ToolsSession(IAgentProvider& provider)
{
    auto* session = dynamic_cast<CliSessionProvider*>(&provider);
    return session && provider.Capabilities().CanActWithTools ? session : nullptr;
}

// The line of a step that waits behind the failed step `failed`: never a second error for one cause.
std::string WaitsFor(const SetupStep& failed)
{
    return "Checked once the " + failed.Name + " step passes.";
}

// Opens the native file picker at the field's program when it names a file, else at the open
// project; writes the pick into the field and returns true, or false when cancelled.
bool BrowseInto(TextField& field)
{
    std::filesystem::path initial = EngineCore::GetInstance().GetWorkspaceRoot();
    const std::filesystem::path current = PathFromUtf8(field.GetValue());
    std::error_code error;
    if (!current.empty() && std::filesystem::exists(current, error))
        initial = current;
    const std::filesystem::path picked = Platform::SelectFile(initial);
    if (picked.empty())
        return false;
    field.SetValue(PathToUtf8(picked));
    return true;
}

// Runs `commit` with the field's text when the user presses Enter or leaves the field.
void OnCommit(TextField& field, std::function<void(const std::string&)> commit)
{
    field.SetOnValueChanged(commit);
    field.RegisterEventHandler(kEventFocusOut, [&field, commit](UIEvent&) { commit(field.GetValue()); });
}
} // namespace

// Written by the check's job, read by PollCheck(). The job holds it and the provider, never the page.
struct AiAssistantSetupPage::PendingCheck
{
    CancelToken Cancel;
    std::mutex Mutex;
    bool Done = false;
    /// The steps that have ended; the whole result once Done.
    SetupStatus Status;
    /// Whether a Claude API key is saved, read with a Claude (API key) check; else empty.
    std::optional<bool> KeySaved;
    /// The key store write that runs before the check; empty for a check alone. Set before the
    /// job starts and read only by it.
    std::function<Platform::SecretStoreStatus()> KeyWrite;
    /// A write was requested; it runs even when the check is cancelled.
    bool WritesKey = false;
    /// The status of KeyWrite once it has ended; PollCheck or PollWritingChecks hands it to the key row once.
    std::optional<Platform::SecretStoreStatus> KeyWriteStatus;
};

// Written by Find it's job, read by PollFind(). The job holds it and the provider, never the page.
struct AiAssistantSetupPage::PendingFind
{
    CancelToken Cancel;
    std::mutex Mutex;
    bool Done = false;
    std::vector<ProgramCandidate> Candidates;
    /// What the list says when Candidates is empty: that none was found, or that the search failed.
    std::string NoneFound;
    /// What the list says when Candidates is empty and the configured program passes.
    std::string NoOther;
    /// The search stopped with an error (NoneFound says so).
    bool Failed = false;
    /// The program step's fix while the list shows that nothing was found.
    std::string NothingFoundFix;
    /// Where the program comes from, for a list in which no candidate fits.
    std::string Install;
};

AiAssistantSetupPage::AiAssistantSetupPage(JobSystem::WorkStealingThreadPool& jobs,
                                           CliSessionProvider::SearchRoots searchRoots)
    : m_JobSystem(jobs)
    , m_SearchRoots(std::move(searchRoots))
{
    AddClass("ai-setup-page-host");
    RequestSubtreeStyleAssetPath(kStyleAssetPath, kPackageAlias);
}

AiAssistantSetupPage::~AiAssistantSetupPage()
{
    CancelFind();
    CancelCheck();
    StopRefresh();
}

void AiAssistantSetupPage::OnOwnerManagerChanged(UIManager* owner)
{
    StopRefresh();
    if (!owner)
        return;
    if (!m_Built && !Build(*owner))
        return;
    m_RefreshManager = UIManagerRef(owner);
    m_RefreshToken = owner->RegisterPeriodicRefresh([this] { Refresh(); });
    // The checks run when the page opens, so its first state is a result, not "Not checked".
    StartOrHoldCheck();
}

bool AiAssistantSetupPage::Build(UIManager& ui)
{
    if (!ui.InstantiateLayoutChildrenFromAssetPath(this, kLayoutAssetPath))
    {
        Logger::Log::Error("AI Assistant: {} did not instantiate; check that the package's assets are staged.",
                           kLayoutAssetPath);
        return false;
    }
    m_AssistantHost = FindById("AiSetupAssistantHost"_sid);
    m_MethodHost = FindById("AiSetupMethodHost"_sid);
    m_MethodNeeds = dynamic_cast<Label*>(FindById("AiSetupMethodNeeds"_sid));
    m_SetupHeader = dynamic_cast<Label*>(FindById("AiSetupHeader"_sid));
    m_ExecutableRow = FindById("AiSetupExecutableRow"_sid);
    m_ExecutableLabel = dynamic_cast<Label*>(FindById("AiSetupExecutableLabel"_sid));
    m_ExecutableField = dynamic_cast<TextField*>(FindById("AiSetupExecutableField"_sid));
    auto* executableBrowse = dynamic_cast<Button*>(FindById("AiSetupExecutableBrowse"_sid));
    auto* findIt = dynamic_cast<Button*>(FindById("AiSetupExecutableFindIt"_sid));
    m_ProgramsHost = FindById("AiSetupProgramsHost"_sid);
    UIElement* stepsHost = FindById("AiSetupStepsHost"_sid);
    UIElement* apiKeyHost = FindById("AiSetupApiKeyHost"_sid);
    m_Options = dynamic_cast<Foldout*>(FindById("AiSetupOptions"_sid));
    m_ModelRow = FindById("AiSetupModelRow"_sid);
    m_ModelDropdown = dynamic_cast<Dropdown*>(FindById("AiSetupModel"_sid));
    m_EffortRow = FindById("AiSetupEffortRow"_sid);
    m_EffortDropdown = dynamic_cast<Dropdown*>(FindById("AiSetupEffort"_sid));
    m_CodexModelRow = FindById("AiSetupCodexModelRow"_sid);
    m_CodexModelField = dynamic_cast<TextField*>(FindById("AiSetupCodexModel"_sid));
    m_ModeDropdown = dynamic_cast<Dropdown*>(FindById("AiSetupMode"_sid));
    m_NodeRow = FindById("AiSetupNodeRow"_sid);
    m_NodeField = dynamic_cast<TextField*>(FindById("AiSetupNode"_sid));
    auto* nodeBrowse = dynamic_cast<Button*>(FindById("AiSetupNodeBrowse"_sid));
    m_DictationRows = FindById("AiSetupDictationRows"_sid);
    m_HoldToSpeak = dynamic_cast<Toggle*>(FindById("AiSetupHoldToSpeak"_sid));
    m_SendWhenMicStops = dynamic_cast<Toggle*>(FindById("AiSetupSendWhenMicStops"_sid));
    if (!m_AssistantHost || !m_MethodHost || !m_MethodNeeds || !m_SetupHeader || !m_ExecutableRow || !m_ExecutableLabel || !m_ExecutableField || !executableBrowse ||
        !findIt || !m_ProgramsHost ||
        !stepsHost || !apiKeyHost || !m_Options || !m_ModelRow || !m_ModelDropdown || !m_EffortRow || !m_EffortDropdown ||
        !m_CodexModelRow || !m_CodexModelField || !m_ModeDropdown || !m_NodeRow || !m_NodeField || !nodeBrowse ||
        !m_DictationRows || !m_HoldToSpeak || !m_SendWhenMicStops)
    {
        Logger::Log::Error("AI Assistant: {} is missing one of its controls.", kLayoutAssetPath);
        RemoveAllChildren();
        return false;
    }

    auto apiKeyRow = std::make_unique<AiAssistantApiKeyRow>(
        [this](AiAssistantApiKeyRow::KeyWrite keyWrite) { WriteKey(std::move(keyWrite)); });
    if (!apiKeyRow->Build(ui))
    {
        RemoveAllChildren();
        return false;
    }
    m_ApiKeyRow = apiKeyRow.get();
    apiKeyHost->AddChild(std::move(apiKeyRow));

    auto programs = std::make_unique<AiAssistantProgramList>([this](const std::string& path) { UseProgram(path); });
    if (!programs->Build(ui))
    {
        RemoveAllChildren();
        return false;
    }
    m_Programs = programs.get();
    m_ProgramsHost->AddChild(std::move(programs));

    auto steps = std::make_unique<EditorUI::SetupStepList>();
    m_Steps = steps.get();
    stepsHost->AddChild(std::move(steps));

    m_Steps->SetCheckAgainTooltip("Checks the provider again the way the first prompt does: the program, the "
                                  "login and the editor's tools.");
    m_Steps->SetOnCheckAgain([this] {
        AiAssistantSettings::CheckSetupAgain();
        FollowSetup();
        // A program installed since the last Find it joins the list.
        if (!m_ProgramsHost->HasClass("hidden"))
            StartFind();
    });
    OnCommit(*m_ExecutableField, [this](const std::string& value) {
        StoreExecutable(value);
        ShowExecutableTooltip();
    });
    findIt->SetTooltip("Looks for the program on PATH and in the folders its installers use, and lists what "
                       "it finds with each version.");
    findIt->SetOnClick([this](UIEvent&) { StartFind(); });
    executableBrowse->SetTooltip("Choose the program.");
    executableBrowse->SetOnClick([this](UIEvent&) {
        if (BrowseInto(*m_ExecutableField))
            StoreExecutable(m_ExecutableField->GetValue());
    });

    m_ModelDropdown->SetOnValueChanged(
        [](const std::string& model) { AiAssistantSettings::SetModel(AiAssistantSettings::Provider(), model); });
    m_EffortRow->SetTooltip(kEffortTooltip);
    m_EffortDropdown->SetOnValueChanged([](const std::string& effort)
                                        { AiAssistantSettings::SetEffort(ClaudeSessionProvider::kId, effort); });
    m_CodexModelRow->SetTooltip(kCodexModelTooltip);
    OnCommit(*m_CodexModelField,
             [](const std::string& model) { AiAssistantSettings::SetModel(CodexSessionProvider::kId, model); });

    std::vector<Dropdown::Option> modes;
    for (const AssistantModeChoice& choice : AssistantModeChoices())
        modes.push_back({.value = std::string(choice.Id), .label = std::string(choice.Label)});
    m_ModeDropdown->SetOptions(modes);
    m_ModeDropdown->SetTooltip(kModeTooltip);
    m_ModeDropdown->SetOnValueChanged([](const std::string& id) {
        if (const std::optional<AssistantMode> mode = ParseAssistantMode(id))
            AiAssistantSettings::SetLastMode(*mode);
    });

    m_NodeField->SetTooltip(kNodeExecutableTooltip);
    OnCommit(*m_NodeField, [this](const std::string& node) { StoreNodeExecutable(node); });
    nodeBrowse->SetTooltip("Choose the program.");
    nodeBrowse->SetOnClick([this](UIEvent&) {
        if (BrowseInto(*m_NodeField))
            StoreNodeExecutable(m_NodeField->GetValue());
    });

    m_HoldToSpeak->SetTooltip(kHoldToSpeakTooltip);
    m_HoldToSpeak->SetOnValueChanged([](const bool& hold) { AiAssistantSettings::SetHoldToSpeak(hold); });
    m_SendWhenMicStops->SetTooltip(kSendWhenMicStopsTooltip);
    m_SendWhenMicStops->SetOnValueChanged([](const bool& send) { AiAssistantSettings::SetSendWhenMicStops(send); });
    if (!Platform::SpeechInput::IsAvailable())
        m_DictationRows->AddClass("hidden");

    m_Built = true;
    m_SeenProviderGeneration = AiAssistantSettings::ProviderGeneration();
    m_SeenModelGeneration = AiAssistantSettings::ModelGeneration();
    m_SeenSetupGeneration = AiAssistantSettings::SetupGeneration();
    ShowConnection();
    return true;
}

void AiAssistantSetupPage::ShowConnection()
{
    const std::string provider = AiAssistantSettings::Provider();
    const AiAssistantSettings::ProviderChoice& choice = AiAssistantSettings::ProviderChoiceOf(provider);
    if (choice.Assistant != m_ShownAssistant)
        ShowAssistantChoices(std::string(choice.Assistant));
    if (provider != m_ShownProvider)
        ShowMethodChoices(provider);
    m_MethodNeeds->SetText(std::string(choice.MethodNeeds));
    m_SetupHeader->SetText("Setup for " + std::string(choice.Label));
    ShowExecutableRow(provider);
    CancelFind();
    SetHidden(*m_ApiKeyRow, provider != ClaudeApiProvider::kId);
    ShowOptions(provider);
    m_Plan.clear();
    m_HasStatus = false;
    m_Steps->SetSteps({});
    m_Steps->SetSummary(EditorUI::SetupStepList::Summary::NotChecked, kNotCheckedStatus, {});
}

void AiAssistantSetupPage::ShowAssistantChoices(const std::string& assistant)
{
    m_ShownAssistant = assistant;
    m_AssistantHost->RemoveAllChildren();
    std::vector<EditorUI::PictureChoiceField::Choice> tiles;
    size_t selected = 0;
    for (const AiAssistantSettings::AssistantChoice& choice : AiAssistantSettings::AssistantChoices())
    {
        if (choice.Name == assistant)
            selected = tiles.size();
        tiles.push_back({.Label = std::string(choice.Name), .Description = std::string(choice.Line)});
    }
    auto field = std::make_unique<EditorUI::PictureChoiceField>(std::move(tiles), selected);
    field->SetOnSelected([this](size_t index) {
        m_ShownAssistant = std::string(AiAssistantSettings::AssistantChoices()[index].Name);
        AiAssistantSettings::SetAssistant(m_ShownAssistant);
    });
    m_AssistantHost->AddChild(std::move(field));
}

void AiAssistantSetupPage::ShowMethodChoices(const std::string& providerId)
{
    m_ShownProvider = providerId;
    m_MethodHost->RemoveAllChildren();
    const std::vector<AiAssistantSettings::ProviderChoice> methods =
        AiAssistantSettings::MethodChoices(AiAssistantSettings::ProviderChoiceOf(providerId).Assistant);
    // An assistant with one method draws no tiles: its method is one line.
    if (methods.size() < 2)
    {
        auto line = std::make_unique<Label>();
        if (!methods.empty())
            line->SetText(std::string(methods.front().Method) + ": " + std::string(methods.front().MethodLine));
        line->AddClass("ai-setup-method-line");
        m_MethodHost->AddChild(std::move(line));
        return;
    }
    std::vector<EditorUI::PictureChoiceField::Choice> tiles;
    size_t selected = 0;
    for (const AiAssistantSettings::ProviderChoice& method : methods)
    {
        if (method.Id == providerId)
            selected = tiles.size();
        tiles.push_back({.Label = std::string(method.Method), .Description = std::string(method.MethodLine)});
    }
    auto field = std::make_unique<EditorUI::PictureChoiceField>(std::move(tiles), selected);
    field->SetOnSelected([this, methods](size_t index) {
        m_ShownProvider = std::string(methods[index].Id);
        AiAssistantSettings::SetProvider(m_ShownProvider);
    });
    m_MethodHost->AddChild(std::move(field));
}

void AiAssistantSetupPage::ShowExecutableRow(const std::string& providerId)
{
    if (!IsSubscription(providerId))
    {
        m_ExecutableRow->AddClass("hidden");
        return;
    }
    m_ExecutableRow->RemoveClass("hidden");
    const bool claude = providerId == ClaudeSessionProvider::kId;
    m_ExecutableLabel->SetText(claude ? "Claude Code executable" : "Codex executable");
    m_ExecutableLabel->SetTooltip(claude ? kClaudeExecutableTooltip : kCodexExecutableTooltip);
    m_ExecutableField->SetValue(claude ? AiAssistantSettings::ClaudeExecutable()
                                       : AiAssistantSettings::CodexExecutable());
    ShowExecutableTooltip();
}

void AiAssistantSetupPage::ShowExecutableTooltip()
{
    const std::string& value = m_ExecutableField->GetValue();
    m_ExecutableField->SetTooltip(value.empty() ? m_ExecutableLabel->GetTooltip() : value);
}

void AiAssistantSetupPage::StoreExecutable(const std::string& executable)
{
    const std::string provider = AiAssistantSettings::Provider();
    // The field shows the stored path, without the quotes the setting removes.
    if (provider == ClaudeSessionProvider::kId)
    {
        AiAssistantSettings::SetClaudeExecutable(executable);
        m_ExecutableField->SetValueWithoutNotify(AiAssistantSettings::ClaudeExecutable());
    }
    else if (provider == CodexSessionProvider::kId)
    {
        AiAssistantSettings::SetCodexExecutable(executable);
        m_ExecutableField->SetValueWithoutNotify(AiAssistantSettings::CodexExecutable());
    }
    m_Programs->ShowInUse(m_ExecutableField->GetValue());
}

void AiAssistantSetupPage::StoreNodeExecutable(const std::string& node)
{
    AiAssistantSettings::SetNodeExecutable(node);
    m_NodeField->SetValueWithoutNotify(AiAssistantSettings::NodeExecutable());
}

void AiAssistantSetupPage::UseProgram(const std::string& path)
{
    m_ExecutableField->SetValue(path);
    ShowExecutableTooltip();
    StoreExecutable(path);
}

void AiAssistantSetupPage::StartFind()
{
    std::shared_ptr<CliSessionProvider> session =
        AgentSessionState::Get().SessionProvider(AiAssistantSettings::Provider());
    if (!m_Built || !session)
        return;
    if (m_Find)
        m_Find->Cancel.Cancel();
    m_ProgramsHost->RemoveClass("hidden");
    m_Programs->ShowSearching();
    m_FindIsEmpty = false;
    if (!m_Jobs)
        m_Jobs = SetupJobs::Channel(m_JobSystem);
    auto pending = std::make_shared<PendingFind>();
    m_Find = pending;
    m_Jobs->Submit(
        [pending, session = std::move(session), roots = m_SearchRoots] { RunFind(pending, session, roots); });
}

// Each candidate is started to read its version, so the search waits on child processes. An
// exception that escapes a job fails its handle and nobody reads it, so it ends the search instead.
void AiAssistantSetupPage::RunFind(const std::shared_ptr<PendingFind>& pending,
                                   const std::shared_ptr<CliSessionProvider>& session,
                                   const CliSessionProvider::SearchRoots& roots)
{
    std::vector<ProgramCandidate> candidates;
    std::string noneFound;
    bool failed = false;
    try
    {
        candidates = session->FindCandidates(roots, pending->Cancel);
        noneFound = session->NoCandidateText();
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("AI Assistant: Find it for '{}' threw: {}", session->Id(), e.what());
        candidates.clear();
        noneFound = "Find it stopped with an error: " + std::string(e.what()) + ". " + kFindAgainFix;
        failed = true;
    }
    catch (...)
    {
        Logger::Log::Error("AI Assistant: Find it for '{}' threw a non-standard exception", session->Id());
        candidates.clear();
        noneFound = std::string("Find it stopped with an unknown error. ") + kFindAgainFix;
        failed = true;
    }
    std::lock_guard lock(pending->Mutex);
    pending->Candidates = std::move(candidates);
    pending->NoneFound = std::move(noneFound);
    pending->NoOther = session->NoOtherCandidateText();
    pending->NothingFoundFix = session->NothingFoundFix();
    pending->Failed = failed;
    pending->Install = session->InstallText();
    pending->Done = true;
}

void AiAssistantSetupPage::PollFind()
{
    if (!m_Find)
        return;
    std::vector<ProgramCandidate> candidates;
    std::string noneFound;
    std::string noOther;
    std::string install;
    bool failed = false;
    {
        std::lock_guard lock(m_Find->Mutex);
        if (!m_Find->Done)
            return;
        candidates = std::move(m_Find->Candidates);
        noneFound = std::move(m_Find->NoneFound);
        noOther = std::move(m_Find->NoOther);
        m_NothingFoundFix = std::move(m_Find->NothingFoundFix);
        install = std::move(m_Find->Install);
        failed = m_Find->Failed;
    }
    m_Find.reset();
    m_FindIsEmpty = candidates.empty();
    if (m_FindIsEmpty)
    {
        m_EmptyFindError = std::move(noneFound);
        // A search that failed has no note: its error stands whatever the check says.
        m_EmptyFindNote = failed ? std::string() : std::move(noOther);
        ShowEmptyFind();
    }
    else
    {
        m_Programs->ShowCandidates(candidates, install, m_ExecutableField->GetValue());
    }
    if (m_HasStatus && !m_Pending)
        ShowStatus(m_LastStatus, m_LastKeySaved);
}

// The configured program passed the check that ended last, and no check runs: an empty search
// needs no fix. Otherwise it is an error with the install source.
void AiAssistantSetupPage::ShowEmptyFind()
{
    const bool configuredPasses = !m_Pending && m_HasStatus && !m_LastStatus.Steps.empty() &&
                                  m_LastStatus.Steps.front().State == SetupStepState::Passed;
    m_EmptyFindShowsError = !configuredPasses || m_EmptyFindNote.empty();
    if (m_EmptyFindShowsError)
        m_Programs->ShowNoneFound(m_EmptyFindError);
    else
        m_Programs->ShowNote(m_EmptyFindNote);
}

void AiAssistantSetupPage::CancelFind()
{
    if (m_Find)
        m_Find->Cancel.Cancel();
    m_Find.reset();
    m_FindIsEmpty = false;
    if (m_ProgramsHost)
        m_ProgramsHost->AddClass("hidden");
}

void AiAssistantSetupPage::ShowOptions(const std::string& providerId)
{
    const std::span<const AiAssistantSettings::Choice> models = AiAssistantSettings::ModelChoices(providerId);
    SetHidden(*m_ModelRow, models.empty());
    if (!models.empty())
    {
        std::vector<Dropdown::Option> options;
        for (const AiAssistantSettings::Choice& model : models)
            options.push_back({.value = std::string(model.Id),
                               .label = AiAssistantSettings::ModelLabel(providerId, model.Id)});
        const std::string stored = AiAssistantSettings::Model(providerId);
        const auto found = std::find_if(options.begin(), options.end(),
                                        [&stored](const Dropdown::Option& option) { return option.value == stored; });
        m_ModelDropdown->SetOptions(options, found == options.end() ? 0 : static_cast<int>(found - options.begin()));
    }

    const std::span<const AiAssistantSettings::Choice> efforts = AiAssistantSettings::EffortChoices(providerId);
    SetHidden(*m_EffortRow, efforts.empty());
    if (!efforts.empty())
    {
        std::vector<Dropdown::Option> options;
        const std::string stored = AiAssistantSettings::Effort(providerId);
        int selected = 0;
        for (const AiAssistantSettings::Choice& effort : efforts)
        {
            if (effort.Id == stored)
                selected = static_cast<int>(options.size());
            options.push_back({.value = std::string(effort.Id), .label = std::string(effort.Label)});
        }
        m_EffortDropdown->SetOptions(options, selected);
    }

    const bool codex = providerId == CodexSessionProvider::kId;
    SetHidden(*m_CodexModelRow, !codex);
    if (codex)
        m_CodexModelField->SetValue(AiAssistantSettings::Model(providerId));

    m_ModeDropdown->SetSelectedValue(std::string(DescribeAssistantMode(AiAssistantSettings::LastMode()).Id));
    // Node runs the editor's tools, which only a session that signs in through its program uses.
    SetHidden(*m_NodeRow, !IsSubscription(providerId));
    m_NodeField->SetValue(AiAssistantSettings::NodeExecutable());
    m_HoldToSpeak->SetValueWithoutNotify(AiAssistantSettings::HoldToSpeak());
    m_SendWhenMicStops->SetValueWithoutNotify(AiAssistantSettings::SendWhenMicStops());
    ShowOptionsSummary(providerId);
}

void AiAssistantSetupPage::ShowOptionsSummary(const std::string& providerId)
{
    std::string summary = "Model and options: ";
    if (const std::string model = AiAssistantSettings::Model(providerId); !model.empty())
        summary += AiAssistantSettings::ModelLabel(providerId, model);
    else
        summary += "Codex's own model, set in its config.toml";
    if (const std::string effort = AiAssistantSettings::Effort(providerId); !effort.empty())
        for (const AiAssistantSettings::Choice& choice : AiAssistantSettings::EffortChoices(providerId))
            if (choice.Id == effort)
                summary += " \xC2\xB7 " + std::string(choice.Label) + " effort";
    summary += " \xC2\xB7 new conversations: " +
               std::string(DescribeAssistantMode(AiAssistantSettings::LastMode()).Label);
    m_Options->SetTitle(summary);
}

void AiAssistantSetupPage::ShowStatus(const SetupStatus& status, bool keySaved)
{
    if (!m_Built)
        return;
    m_LastStatus = status;
    m_LastKeySaved = keySaved;
    m_HasStatus = true;
    // An empty search shown while this check ran: its note or its error follows the result.
    if (m_FindIsEmpty)
        ShowEmptyFind();
    ShowSteps(status, /*running=*/false);
    const std::string_view label = AiAssistantSettings::ProviderChoiceOf(AiAssistantSettings::Provider()).Label;
    if (!status.Ready())
    {
        const size_t count = static_cast<size_t>(std::count_if(
            status.Steps.begin(), status.Steps.end(),
            [](const SetupStep& step) { return step.State == SetupStepState::Failed; }));
        m_Steps->SetSummary(EditorUI::SetupStepList::Summary::NotReady, kNotReadyStatus, StepsToFix(count));
        return;
    }
    if (status.FirstProblem())
        m_Steps->SetSummary(EditorUI::SetupStepList::Summary::ReadyLimited,
                            keySaved && KeyNotChecked(status) ? kSavedNotCheckedStatus : kReadyLimitedStatus,
                            ReadySummary(status, label));
    else
        m_Steps->SetSummary(EditorUI::SetupStepList::Summary::Ready, kReadyStatus, ReadySummary(status, label));
}

void AiAssistantSetupPage::ShowSteps(const SetupStatus& status, bool running)
{
    const auto failed = std::find_if(status.Steps.begin(), status.Steps.end(),
                                     [](const SetupStep& step) { return step.State == SetupStepState::Failed; });
    const bool anyFailed = failed != status.Steps.end();
    const bool listShows = !m_ProgramsHost->HasClass("hidden");
    const bool listOffersUse = listShows && m_Programs->HasUsable();
    const bool listFoundNothing = listShows && m_FindIsEmpty && m_EmptyFindShowsError;
    std::vector<EditorUI::SetupStepList::Step> rows;
    for (const SetupStep& step : status.Steps)
    {
        EditorUI::SetupStepList::Step row{
            .Name = step.Name, .StepState = ListState(step.State), .Found = step.Found, .Fix = step.Fix};
        if (step.PicksProgram && step.State == SetupStepState::Failed)
        {
            if (listOffersUse)
                row.Fix = kUseAboveFix;
            else if (listFoundNothing)
                row.Fix = m_NothingFoundFix;
        }
        if (step.State == SetupStepState::Waiting && row.Found.empty() && anyFailed)
            row.Found = WaitsFor(*failed);
        rows.push_back(std::move(row));
    }
    // The plan's steps that have not ended: the next one runs while the check does; the rest wait.
    for (size_t index = status.Steps.size(); index < m_Plan.size(); ++index)
    {
        const SetupStep& planned = m_Plan[index];
        const bool next = running && !anyFailed && index == status.Steps.size();
        rows.push_back({.Name = planned.Name,
                        .StepState = next ? EditorUI::SetupStepList::State::Running
                                          : EditorUI::SetupStepList::State::Waiting,
                        .Found = anyFailed ? WaitsFor(*failed) : planned.Found});
    }
    m_Steps->SetSteps(rows);
}

void AiAssistantSetupPage::WriteKey(std::function<Platform::SecretStoreStatus()> keyWrite)
{
    CancelCheck();
    StartCheck(std::move(keyWrite));
    // With no provider no check starts, and nothing runs the write.
    if (!m_Pending)
        m_ApiKeyRow->ShowWriteResult(Platform::SecretStoreStatus::Failed);
}

void AiAssistantSetupPage::StartCheck(std::function<Platform::SecretStoreStatus()> keyWrite)
{
    if (!m_Built || m_Pending)
        return;
    std::shared_ptr<IAgentProvider> provider = AgentSessionState::Get().Provider(AiAssistantSettings::Provider());
    if (!provider)
        return;

    m_Steps->SetSummary(EditorUI::SetupStepList::Summary::Checking, kCheckingSetupStatus,
                        "Running the checks: a few seconds.");
    m_Plan = provider->SetupPlan();
    if (ToolsSession(*provider))
        m_Plan.push_back(CliSessionProvider::PlannedToolsStep());
    ShowSteps({}, /*running=*/true);
    m_ShownStepCount = 0;
    m_Pending = std::make_shared<PendingCheck>();
    m_Pending->WritesKey = static_cast<bool>(keyWrite);
    m_Pending->KeyWrite = std::move(keyWrite);
    if (m_Pending->WritesKey)
        SetupJobs::KeyWriteQueued();
    // A note that an empty search showed for the check before is not true while this one runs.
    if (m_FindIsEmpty)
        ShowEmptyFind();
    if (!m_Jobs)
        m_Jobs = SetupJobs::Channel(m_JobSystem);
    // Enqueue never drops a job, so a key write always runs. The job holds the check, never the page.
    m_Jobs->Enqueue([pending = m_Pending, provider = std::move(provider), node = AiAssistantSettings::NodeExecutable(),
                     port = Editor::EditorDebugPort()] { RunCheck(pending, provider, node, port); });
}

// Whatever the check throws becomes the page's finding.
void AiAssistantSetupPage::RunCheck(std::shared_ptr<PendingCheck> pending, std::shared_ptr<IAgentProvider> provider,
                                    std::string node, uint16_t port)
{
    // Each step that ends joins the steps the page shows while the check runs.
    const SetupStepSink publish = [&pending](const SetupStep& step) {
        std::lock_guard lock(pending->Mutex);
        pending->Status.Steps.push_back(step);
    };
    SetupStatus status;
    try
    {
        // The write runs even when the check is cancelled, so a key saved just before the page
        // closes is kept. A store call can block on a prompt, so it never runs on the UI thread.
        if (pending->KeyWrite)
        {
            const Platform::SecretStoreStatus written = pending->KeyWrite();
            pending->KeyWrite = nullptr;
            {
                std::lock_guard lock(pending->Mutex);
                pending->KeyWriteStatus = written;
            }
            SetupJobs::KeyWriteEnded();
        }
        // A check cancelled while it waited for its slot starts no program and reads no key.
        if (!pending->Cancel.IsCancelled())
            status = provider->CheckSetup(pending->Cancel, SetupSurface::SettingsPage, publish);
        // The panel's acting check, so the page and the panel agree.
        if (CliSessionProvider* session = ToolsSession(*provider);
            session && status.Ready() && !pending->Cancel.IsCancelled())
        {
            status.Steps.push_back(CliSessionProvider::ToolsStep(
                node, AssistantAttachment::ActingRefusal(*session, node, port, SetupSurface::SettingsPage,
                                                         pending->Cancel)));
            publish(status.Steps.back());
        }
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("AI Assistant: the setup check for '{}' threw: {}", provider->Id(), e.what());
        status = ThrownStatus("The check stopped with an error: " + std::string(e.what()) + ".");
    }
    catch (...)
    {
        Logger::Log::Error("AI Assistant: the setup check for '{}' threw a non-standard exception", provider->Id());
        status = ThrownStatus("The check stopped with an unknown error.");
    }
    std::optional<bool> keySaved;
    if (provider->Id() == ClaudeApiProvider::kId && !pending->Cancel.IsCancelled())
        keySaved = AgentSessionState::Get().ApiKeys().HasSavedKey();
    const bool writeThrew = static_cast<bool>(pending->KeyWrite);
    {
        std::lock_guard lock(pending->Mutex);
        // A write that threw leaves KeyWrite set: the row must still leave its writing state.
        if (writeThrew)
            pending->KeyWriteStatus = Platform::SecretStoreStatus::Failed;
        pending->Status = std::move(status);
        pending->KeySaved = keySaved;
        pending->Done = true;
    }
    if (writeThrew)
        SetupJobs::KeyWriteEnded();
}

// Never waits. A check that writes the key is kept in m_WritingChecks until PollWritingChecks hands
// the write's result to the row; its job runs the write whether or not the page is still open.
void AiAssistantSetupPage::CancelCheck()
{
    if (!m_Pending)
        return;
    m_Pending->Cancel.Cancel();
    if (m_Pending->WritesKey)
        m_WritingChecks.push_back(std::move(m_Pending));
    m_Pending.reset();
}

void AiAssistantSetupPage::PollWritingChecks()
{
    for (size_t index = 0; index < m_WritingChecks.size();)
    {
        PendingCheck& check = *m_WritingChecks[index];
        std::optional<Platform::SecretStoreStatus> written;
        bool done = false;
        {
            std::lock_guard lock(check.Mutex);
            written = std::exchange(check.KeyWriteStatus, std::nullopt);
            done = check.Done;
        }
        if (!written && !done)
        {
            ++index;
            continue;
        }
        m_WritingChecks.erase(m_WritingChecks.begin() + static_cast<std::ptrdiff_t>(index));
        if (written)
            ShowKeyWriteResult(*written);
    }
}

// A check that starts while a key write is unfinished could read the store before the write; it waits.
bool AiAssistantSetupPage::KeyWriteOutstanding() const
{
    return SetupJobs::UnfinishedKeyWrites() != 0 || !m_WritingChecks.empty();
}

void AiAssistantSetupPage::StartOrHoldCheck()
{
    if (KeyWriteOutstanding())
    {
        m_HoldsCheck = true;
        return;
    }
    StartCheck({});
}

// The held check runs once every key write ended and this page's writes handed their results over.
void AiAssistantSetupPage::StartHeldCheck()
{
    if (!m_HoldsCheck || KeyWriteOutstanding())
        return;
    m_HoldsCheck = false;
    StartCheck({});
}

void AiAssistantSetupPage::ShowKeyWriteResult(Platform::SecretStoreStatus status)
{
    m_ApiKeyRow->ShowWriteResult(status);
    if (status != Platform::SecretStoreStatus::Done && status != Platform::SecretStoreStatus::NotFound)
        return;
    // The panel checks the key again; this page's check after the write already runs.
    AiAssistantSettings::CheckSetupAgain();
    m_SeenSetupGeneration = AiAssistantSettings::SetupGeneration();
}

void AiAssistantSetupPage::Refresh()
{
    if (const uint64_t generation = AiAssistantSettings::ProviderGeneration(); generation != m_SeenProviderGeneration)
    {
        m_SeenProviderGeneration = generation;
        ShowConnection();
    }
    if (const uint64_t generation = AiAssistantSettings::ModelGeneration(); generation != m_SeenModelGeneration)
    {
        m_SeenModelGeneration = generation;
        ShowOptions(AiAssistantSettings::Provider());
    }
    FollowSetup();
    m_ApiKeyRow->FollowKeyWrites();
    PollWritingChecks();
    StartHeldCheck();
    PollCheck();
    PollFind();
}

void AiAssistantSetupPage::FollowSetup()
{
    const uint64_t generation = AiAssistantSettings::SetupGeneration();
    if (generation == m_SeenSetupGeneration)
        return;
    m_SeenSetupGeneration = generation;
    // A check of the previous connection or program answers for the wrong one: stop it.
    CancelCheck();
    StartOrHoldCheck();
}

void AiAssistantSetupPage::PollCheck()
{
    if (!m_Pending)
        return;
    SetupStatus status;
    bool done = false;
    std::optional<bool> keySaved;
    std::optional<Platform::SecretStoreStatus> keyWriteStatus;
    {
        std::lock_guard lock(m_Pending->Mutex);
        keyWriteStatus = std::exchange(m_Pending->KeyWriteStatus, std::nullopt);
        if (!keyWriteStatus && !m_Pending->Done && m_Pending->Status.Steps.size() == m_ShownStepCount)
            return;
        done = m_Pending->Done;
        status = m_Pending->Status;
        keySaved = m_Pending->KeySaved;
    }
    if (keyWriteStatus)
        ShowKeyWriteResult(*keyWriteStatus);
    m_ShownStepCount = status.Steps.size();
    if (!done)
    {
        // The steps so far, under the Checking pill.
        ShowSteps(status, /*running=*/true);
        return;
    }
    m_Pending.reset();
    if (keySaved)
        m_ApiKeyRow->ShowSaved(*keySaved);
    ShowStatus(status, keySaved.value_or(false));
}

void AiAssistantSetupPage::StopRefresh()
{
    if (UIManager* manager = m_RefreshManager.Get(); manager && m_RefreshToken != 0)
        manager->UnregisterPeriodicRefresh(m_RefreshToken);
    m_RefreshManager = UIManagerRef();
    m_RefreshToken = 0;
}
} // namespace GameEngine
