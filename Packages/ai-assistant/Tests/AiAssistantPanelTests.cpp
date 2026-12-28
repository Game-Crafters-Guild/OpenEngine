#include "AgentCallFileMenu.h"
#include "AgentCallImageView.h"
#include "AgentCallMedia.h"
#include "AgentCallPieceView.h"
#include "AgentCallResourceResolver.h"
#include "AgentCallResourceTile.h"
#include "AgentCallRow.h"
#include "AgentConversationController.h"
#include "AgentConversationRow.h"
#include "AgentConversationRowModel.h"
#include "AgentReplyActions.h"
#include "ModeControlFit.h"
#include "AgentSessionSearchProvider.h"
#include "AgentSessionState.h"
#include "AgentSetupNotice.h"
#include "AgentSetupWatch.h"
#include "AiAssistantSettings.h"
#include "AssistantAttachment.h"
#include "AssistantMode.h"
#include "Conversation.h"
#include "AgentStatusMessages.h"
#include "FakeApiKeyStore.h"
#include "ScopedEnvironmentVariable.h"
#include "ScopedPreferencesRoot.h"
#include "TurnMailbox.h"
#include "PromptFiles/PromptFiles.h"
#include "ProviderButton/ProviderButton.h"
#include "ProviderButton/ProviderButtonState.h"
#include "ProviderButton/ProviderMenu.h"
#include "RecordingTurnEvents.h"
#include "Providers/CancelToken.h"
#include "Providers/ApiKeyStore.h"
#include "Providers/ClaudeApiProvider.h"
#include "Providers/ClaudeSessionProvider.h"
#include "Providers/CliSessionProvider.h"
#include "Providers/CodexSessionProvider.h"
#include "Providers/IAgentProvider.h"
#include "Setup/AiAssistantSetupPage.h"
#include "SetupJobs.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Packages/PackageMounts.h"
#include "Components/Name.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Editor/Assets/EditorAssetActions.h"
#include "Editor/CaptureOutputDirectory.h"
#include "Editor/EditorPaths.h"
#include "Editor/Registries/DebugRequestGateRegistry.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/SettingsCategoryOpener.h"
#include "FileSystem/FileReadQueue.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "LoopbackServer.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Rect.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/TextArea.h"
#include "UI/Controls/TextField.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/StyleProperties.h"
#include "UI/TextSelection.h"
#include "UI/UIPrimitive.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UITransform.h"
#include "FixedScalePlatform.h"
#include "UIRgTestHarness.h"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <any>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

namespace GameEngine
{
namespace
{
using namespace std::chrono_literals;

constexpr auto kPumpTimeout = 10s;

/// The job pool the controllers' tools checks and the menus' looks run on, for the whole run.
JobSystem::WorkStealingThreadPool& TestJobs()
{
    static JobSystem::WorkStealingThreadPool s_Jobs{2};
    return s_Jobs;
}

UIElement* FindWithClass(UIElement& root, const std::string& className)
{
    if (root.HasClass(className))
        return &root;
    for (const auto& child : root.GetChildren())
        if (UIElement* found = FindWithClass(*child, className))
            return found;
    return nullptr;
}

/// What one RunTurn() call saw.
struct ObservedTurn
{
    std::string UserText;
    std::string Model;
    std::string Effort;
    size_t HistorySize = 0;
    /// The names of the images the turn sent.
    std::vector<std::string> ImageNames;
    std::thread::id Thread;
    size_t JobSystemWorkerId = 0;
    /// The job the turn ran in; null outside a job.
    const char* Job = nullptr;
};

/// A message API that answers each turn with `Deltas` one-character deltas. While
/// `Hold` is set a turn waits after delta `HoldAfterDelta` until it is released or
/// cancelled, so a test can act while it runs.
class ScriptedProvider final : public IAgentProvider
{
public:
    std::optional<SetupStep> FindSetupProblemWithoutRunning(std::span<const std::filesystem::path>) const override
    {
        return std::nullopt;
    }
    explicit ScriptedProvider(std::string id) : m_Id(std::move(id)) {}
    bool SetupChecked() const override { return false; }

    std::string_view Id() const override { return m_Id; }
    ProviderCapabilities Capabilities() const override
    {
        return {.Streams = true,
                .SendsImages = SendsImages,
                .OpensProjectImages = OpensProjectImages,
                .ReadsProjectFiles = ReadsProjectFiles};
    }
    SetupStatus CheckSetup(const CancelToken&, SetupSurface, const SetupStepSink&) const override { return {}; }
    std::vector<SetupStep> SetupPlan() const override { return {}; }

    void RunTurn(const AgentTurnRequest& request, AgentTurnEvents& events, const CancelToken& cancel) override
    {
        // A thread-local read: SIZE_MAX on any thread that is not a pool worker.
        static JobSystem::WorkStealingThreadPool s_WorkerProbe(0);
        {
            std::lock_guard lock(m_Mutex);
            std::vector<std::string> imageNames;
            for (const PromptFile& image : request.Images)
                imageNames.push_back(image.Name);
            m_Observed.push_back({request.UserText, request.Model, request.Effort, request.History.size(),
                                  std::move(imageNames), std::this_thread::get_id(),
                                  s_WorkerProbe.GetCurrentWorkerId(),
                                  JobSystem::WorkStealingThreadPool::GetCurrentJobForTests()});
        }
        Started = true;

        TurnResult result;
        for (int delta = 0; delta < Deltas; ++delta)
        {
            events.OnTextDelta("x");
            result.Text += "x";
            if (ThrowOnce.exchange(false))
                throw std::runtime_error("scripted provider failure");
            while (delta == HoldAfterDelta && Hold && (IgnoreCancel || !cancel.IsCancelled()))
            {
                Holding = true;
                std::this_thread::sleep_for(1ms);
            }
            if (cancel.IsCancelled())
            {
                result.Outcome = TurnOutcome::Stopped;
                events.OnFinished(result);
                Finished = true;
                return;
            }
        }
        result.Outcome = FinalOutcome;
        result.Model = AnsweredModel;
        events.OnFinished(result);
        Finished = true;
    }

    std::vector<ObservedTurn> Observed() const
    {
        std::lock_guard lock(m_Mutex);
        return m_Observed;
    }

    int Deltas = 3;
    /// The provider sends images (ProviderCapabilities::SendsImages); set before the first turn.
    bool SendsImages = false;
    /// The provider opens a project image itself (ProviderCapabilities::OpensProjectImages); set before the first turn.
    bool OpensProjectImages = false;
    /// The program reads the project's files (ProviderCapabilities::ReadsProjectFiles); set before the first turn.
    bool ReadsProjectFiles = false;
    /// The model a turn reports as the one that answered; empty for none.
    std::string AnsweredModel;
    /// How a turn that runs to its end ends.
    TurnOutcome FinalOutcome = TurnOutcome::Succeeded;
    /// The delta after which a held turn waits (0-based).
    int HoldAfterDelta = 0;
    std::atomic<bool> Hold{false};
    /// A held turn waits for its release even when cancelled, as a CLI that is slow to
    /// exit does.
    std::atomic<bool> IgnoreCancel{false};
    /// The next turn throws after its first delta, as a provider hitting an
    /// unexpected error would.
    std::atomic<bool> ThrowOnce{false};
    std::atomic<bool> Holding{false};
    std::atomic<bool> Started{false};
    std::atomic<bool> Finished{false};

private:
    std::string m_Id;
    mutable std::mutex m_Mutex;
    std::vector<ObservedTurn> m_Observed;
};

/// A controller whose connections are the given fakes.
AgentConversationController MakeController(std::vector<std::shared_ptr<ScriptedProvider>> providers)
{
    return AgentConversationController(
        [providers = std::move(providers)](std::string_view id) -> std::shared_ptr<IAgentProvider>
        {
            for (const auto& provider : providers)
                if (provider->Id() == id)
                    return provider;
            return nullptr;
        },
        TestJobs());
}

/// Calls Update() once per millisecond, the panel's frame loop, until `done` holds.
template <typename Predicate>
bool PumpUntil(AgentConversationController& controller, Predicate done)
{
    const auto deadline = std::chrono::steady_clock::now() + kPumpTimeout;
    while (!done())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        controller.Update();
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

template <typename Predicate>
bool WaitFor(Predicate done)
{
    const auto deadline = std::chrono::steady_clock::now() + kPumpTimeout;
    while (!done())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

MessageStatus ReplyStatus(const AgentConversationController& controller, size_t turnIndex)
{
    return controller.GetConversation().Messages()[turnIndex * 2 + 1].Status;
}

/// The Claude (Subscription) connection as the panel gets it (AgentSessionState),
/// running FakeAgentCli in a project folder of its own, with fresh preferences.
class LocalClaudeSession
{
public:
    LocalClaudeSession()
        : m_Project(m_Preferences.Folder("project"))
        , m_PreviousRoot(EngineCore::GetInstance().GetWorkspaceRoot())
    {
        EngineCore::GetInstance().SetWorkspaceRoot(m_Project);
#if defined(_WIN32)
        const char* fakeCli = "FakeAgentCli.exe";
#else
        const char* fakeCli = "FakeAgentCli";
#endif
        // Another executable first, so the connection is a new provider whose login
        // check runs again in this test.
        AiAssistantSettings::SetClaudeExecutable("not-the-fake-cli");
        AgentSessionState::Get().Provider(ClaudeSessionProvider::kId);
        AiAssistantSettings::SetClaudeExecutable((TestDirectory() / fakeCli).string());
        AgentSessionState::Get().ForgetSessions();
    }
    /// Restores the workspace root before it removes the folder, so a later launch never
    /// runs in a removed working directory.
    ~LocalClaudeSession()
    {
        if (!m_PreviousRoot.empty())
            EngineCore::GetInstance().SetWorkspaceRoot(m_PreviousRoot);
        std::error_code error;
        std::filesystem::remove_all(m_Project, error);
    }

    static std::filesystem::path TestDirectory() { return Platform::GetExecutablePath().parent_path(); }
    static std::filesystem::path ProjectRoot() { return Editor::GetCurrentEditorProjectPaths().projectRoot; }
    static std::string StoredSession()
    {
        return AiAssistantSettings::LastSession(ClaudeSessionProvider::kId, ProjectRoot());
    }

    /// A controller whose connections are AgentSessionState's, as the panel's are.
    static AgentConversationController MakeController()
    {
        return AgentConversationController([](std::string_view id) { return AgentSessionState::Get().Provider(id); },
                                           TestJobs());
    }

private:
    ScopedPreferencesRoot m_Preferences;
    std::filesystem::path m_Project;
    std::filesystem::path m_PreviousRoot;
};

constexpr const char* kFakeCliSession = "00000000-0000-4000-8000-000000000002";

/// A local session whose session list is scripted: each ListSessions() call returns
/// one session named "<id>-<call number>", and while `Hold` is set waits until it is
/// released or cancelled, at most kPumpTimeout. It never runs a turn.
class ListingProvider final : public CliSessionProvider
{
public:
    explicit ListingProvider(std::string id)
        : CliSessionProvider("", {})
        , m_Id(std::move(id))
    {
    }

    std::string_view Id() const override { return m_Id; }

    CliSessionList ListSessions(const CancelToken& cancel) const override
    {
        const int call = ++Reads;
        ReadJob = JobSystem::WorkStealingThreadPool::GetCurrentJobForTests();
        Reading = true;
        // Bounded, so a read that is never cancelled fails its test instead of hanging the suite.
        const auto deadline = std::chrono::steady_clock::now() + kPumpTimeout;
        while (Hold && !cancel.IsCancelled() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        SawCancel = cancel.IsCancelled();
        Reading = false;
        CliSessionList list;
        list.Sessions.push_back({m_Id + "-" + std::to_string(call), "", {}, 0});
        return list;
    }

    mutable std::atomic<int> Reads{0};
    // The job the last read ran in; null outside a job.
    mutable std::atomic<const char*> ReadJob{nullptr};
    mutable std::atomic<bool> Reading{false};
    mutable std::atomic<bool> SawCancel{false};
    std::atomic<bool> Hold{false};

private:
    std::string_view DisplayName() const override { return "Listing"; }
    std::vector<std::string> TurnArguments(const AgentTurnRequest&) const override { return {}; }
    void ReadLine(std::string_view, TurnState&) const override {}
    SetupStep CheckProgram(const CancelToken&, SetupSurface) const override { return {.State = SetupStepState::Passed}; }
    SetupStep CheckLogin(const CancelToken&, SetupSurface) const override { return {.State = SetupStepState::Passed}; }
    std::string ProgramToPick() const override { return {}; }
    std::string InstallSource() const override { return {}; }
    std::string InstallProgramText() const override { return {}; }
    std::string DesktopAppHint(bool) const override { return {}; }
    std::string_view ProgramName() const override { return {}; }
    std::vector<std::filesystem::path> InstallFolders(const SearchRoots&) const override { return {}; }
    std::string VersionRefusal(const CommandOutput&) const override { return {}; }

    std::string m_Id;
};

/// A local session whose tools check (ToolsBlocker) waits until `Release` is set,
/// whether or not the check is cancelled: a CLI probe that does not answer at once.
class SlowCheckProvider final : public CliSessionProvider
{
public:
    explicit SlowCheckProvider(std::string id)
        : CliSessionProvider("", {})
        , m_Id(std::move(id))
    {
    }

    std::string_view Id() const override { return m_Id; }
    CliSessionList ListSessions(const CancelToken&) const override { return {}; }

    mutable std::atomic<bool> Checking{false};
    // The tools checks (ToolsBlocker) that ran.
    mutable std::atomic<int> Checks{0};
    std::atomic<bool> Release{false};
    // The program step fails, so a turn is refused before it starts a program.
    std::atomic<bool> ProgramFails{false};

private:
    std::string_view DisplayName() const override { return "Slow check"; }
    std::vector<std::string> TurnArguments(const AgentTurnRequest&) const override { return {}; }
    void ReadLine(std::string_view, TurnState&) const override {}
    SetupStep CheckProgram(const CancelToken&, SetupSurface) const override
    {
        return {.State = ProgramFails ? SetupStepState::Failed : SetupStepState::Passed};
    }
    SetupStep CheckLogin(const CancelToken&, SetupSurface) const override { return {.State = SetupStepState::Passed}; }
    std::string ProgramToPick() const override { return {}; }
    std::string InstallSource() const override { return {}; }
    std::string InstallProgramText() const override { return {}; }
    std::string DesktopAppHint(bool) const override { return {}; }
    std::string_view ProgramName() const override { return {}; }
    std::vector<std::filesystem::path> InstallFolders(const SearchRoots&) const override { return {}; }
    std::string VersionRefusal(const CommandOutput&) const override { return {}; }
    std::string ToolsBlocker(const std::string&, uint16_t, const CancelToken&) const override
    {
        Checking = true;
        ++Checks;
        const auto deadline = std::chrono::steady_clock::now() + kPumpTimeout;
        while (!Release && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        return {};
    }

    std::string m_Id;
};

/// Connections that are the given listing providers.
AgentConversationController::ProviderLookup ListingLookup(std::vector<std::shared_ptr<ListingProvider>> providers)
{
    return [providers = std::move(providers)](std::string_view id) -> std::shared_ptr<IAgentProvider>
    {
        for (const auto& provider : providers)
            if (provider->Id() == id)
                return provider;
        return nullptr;
    };
}

std::string FirstListedId(const AgentConversationController& controller)
{
    const auto& list = controller.SessionList();
    return list && !list->Sessions.empty() ? list->Sessions.front().Id : std::string();
}
} // namespace

namespace
{
PromptFile SentFile(const std::string& name, PromptFileKind kind, const std::string& bytes)
{
    PromptFile file;
    file.BlockPath = "project/" + name;
    file.Name = name;
    file.Kind = kind;
    file.MediaType = kind == PromptFileKind::Image ? "image/png" : "";
    file.Bytes = bytes;
    return file;
}
} // namespace

TEST(AiAssistantPanelTests, AMessageSendsItsTextFilesAfterItAndItsImagesWithItsOwnTurnOnly)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    provider->SendsImages = true;
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    const std::vector<PromptFile> files = {SentFile("notes.md", PromptFileKind::Text, "north road"),
                                           SentFile("map.png", PromptFileKind::Image, "PNG!")};
    ASSERT_TRUE(controller.Send("Widen it", {}, files, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    ASSERT_TRUE(controller.Send("Again", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));

    const std::vector<ObservedTurn> turns = provider->Observed();
    ASSERT_EQ(turns.size(), 2u);
    EXPECT_EQ(turns[0].UserText, "Widen it\n\n<file name=\"notes.md\" path=\"project/notes.md\">\nnorth road\n</file>");
    EXPECT_EQ(turns[0].ImageNames, std::vector<std::string>{"map.png"});
    EXPECT_TRUE(turns[1].ImageNames.empty()) << "a later turn does not send an earlier turn's images";

    const ConversationMessage& sent = controller.GetConversation().Messages()[0];
    ASSERT_EQ(sent.Files.size(), files.size());
    for (size_t index = 0; index < files.size(); ++index)
    {
        EXPECT_EQ(sent.Files[index].Name, files[index].Name);
        EXPECT_EQ(sent.Files[index].Kind, files[index].Kind);
        EXPECT_EQ(sent.Files[index].Bytes, files[index].Bytes);
    }
    const AgentConversationRowModel row = AgentConversationRowModel::From(sent, {}, 0, {});
    EXPECT_EQ(row.FilesLine, "Files: notes.md, map.png");
    EXPECT_EQ(row.Text, "Widen it") << "the row shows what the user typed; the files have their own line";
}

TEST(AiAssistantPanelTests, AMessageWithAnImageOnAConnectionThatCannotSendImagesFailsWithTheFix)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    ASSERT_TRUE(controller.Send("Look", {}, {SentFile("map.png", PromptFileKind::Image, "PNG!")}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_TRUE(provider->Observed().empty()) << "the provider is not asked";
    const ConversationMessage& reply = controller.GetConversation().Messages()[1];
    EXPECT_EQ(reply.Status, MessageStatus::Failed);
    EXPECT_NE(reply.Notice.find("cannot send images"), std::string::npos) << reply.Notice;
}

// A folder is named after the prompt by its tag; a connection that cannot read the project is not
// asked, and the turn says why.
TEST(AiAssistantPanelTests, AMessageWithAFolderIsSentByItsTagOnlyOverAConnectionThatReadsTheProject)
{
    ScopedPreferencesRoot preferences;
    auto blind = std::make_shared<ScriptedProvider>("blind");
    auto reader = std::make_shared<ScriptedProvider>("reader");
    reader->ReadsProjectFiles = true;
    AgentConversationController controller = MakeController({blind, reader});
    PromptFile maps = SentFile("Maps", PromptFileKind::Folder, "");

    controller.SetProvider("blind");
    ASSERT_TRUE(controller.Send("Look in it", {}, {maps}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_TRUE(blind->Observed().empty()) << "the provider is not asked";
    const ConversationMessage& refused = controller.GetConversation().Messages()[1];
    EXPECT_EQ(refused.Status, MessageStatus::Failed);
    EXPECT_NE(refused.Notice.find("cannot open a folder"), std::string::npos) << refused.Notice;

    controller.SetProvider("reader");
    ASSERT_TRUE(controller.Send("Look in it", {}, {maps}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    ASSERT_EQ(reader->Observed().size(), 1u);
    EXPECT_EQ(reader->Observed()[0].UserText, "Look in it\n\n<folder name=\"Maps\" path=\"project/Maps\" />");
}

// An image over the Claude API's size limit is refused by name over a connection that sends it as
// bytes, and goes over one that opens an image of the project itself.
TEST(AiAssistantPanelTests, AMessageWithAnImageOverTheApisLimitFailsByNameUnlessTheConnectionOpensIt)
{
    ScopedPreferencesRoot preferences;
    auto bytes = std::make_shared<ScriptedProvider>("bytes");
    bytes->SendsImages = true;
    auto opener = std::make_shared<ScriptedProvider>("opener");
    opener->SendsImages = true;
    opener->OpensProjectImages = true;
    AgentConversationController controller = MakeController({bytes, opener});
    PromptFile large = SentFile("map.png", PromptFileKind::Image, std::string(PromptFiles::kMaxImageBytes + 1, 'p'));
    large.InProject = true;

    controller.SetProvider("bytes");
    ASSERT_TRUE(controller.Send("Look", {}, {large}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_TRUE(bytes->Observed().empty()) << "the provider is not asked";
    const ConversationMessage& reply = controller.GetConversation().Messages()[1];
    EXPECT_EQ(reply.Status, MessageStatus::Failed);
    EXPECT_NE(reply.Notice.find("map.png is 7,500,001 bytes; the Claude API takes an image of at most 7,500,000 bytes"),
              std::string::npos)
        << reply.Notice;

    controller.SetProvider("opener");
    ASSERT_TRUE(controller.Send("Look", {}, {large}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    ASSERT_EQ(opener->Observed().size(), 1u);
    EXPECT_EQ(opener->Observed()[0].ImageNames, std::vector<std::string>{"map.png"});
}

TEST(AiAssistantPanelTests, ACompletionBehind200DeltasIsDeliveredWithEveryDelta)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    provider->Deltas = 200;
    provider->HoldAfterDelta = 199;
    provider->Hold = true;
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    // 200 deltas arrive while the UI does not drain; one drain shows all of them.
    controller.Send("hello", {}, {}, "", "");
    controller.Update();
    ASSERT_TRUE(WaitFor([&] { return provider->Holding.load(); }));
    EXPECT_TRUE(controller.Update());
    EXPECT_EQ(controller.GetConversation().Messages()[1].Status, MessageStatus::InProgress);
    EXPECT_EQ(controller.GetConversation().Messages()[1].Text, std::string(200, 'x'));

    // The completion behind them is delivered.
    provider->Hold = false;
    ASSERT_TRUE(WaitFor([&] { return provider->Finished.load(); }));
    EXPECT_TRUE(controller.Update());
    EXPECT_EQ(controller.GetConversation().Messages()[1].Status, MessageStatus::Complete);
    EXPECT_FALSE(controller.IsBusy());
}

TEST(AiAssistantPanelTests, TheMailboxCoalescesAFramesDeltasIntoOneUpdate)
{
    TurnMailbox mailbox;
    for (int delta = 0; delta < 50; ++delta)
        mailbox.PostText(7, "ab");
    mailbox.PostToolActivity(7, {.Name = "markup_list", .InputJson = "{}"});
    TurnResult result;
    result.Outcome = TurnOutcome::Succeeded;
    mailbox.PostFinished(7, result);

    const std::vector<TurnUpdate> updates = mailbox.Take();
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].Turn, 7u);
    EXPECT_EQ(updates[0].Text.size(), 100u);
    ASSERT_EQ(updates[0].ToolActivities.size(), 1u);
    EXPECT_TRUE(updates[0].Result.has_value());
    EXPECT_TRUE(mailbox.Take().empty());
}

TEST(AiAssistantPanelTests, AQueuedSecondTurnRunsAfterTheFirstAndReceivesItAsHistory)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    provider->Hold = true;
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    controller.Send("first", {}, {}, "", "");
    controller.Send("second", {}, {}, "", "");
    ASSERT_TRUE(PumpUntil(controller, [&] { return provider->Started.load(); }));
    EXPECT_EQ(ReplyStatus(controller, 0), MessageStatus::InProgress);
    EXPECT_EQ(ReplyStatus(controller, 1), MessageStatus::Queued);

    provider->Hold = false;
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_EQ(ReplyStatus(controller, 0), MessageStatus::Complete);
    EXPECT_EQ(ReplyStatus(controller, 1), MessageStatus::Complete);

    const std::vector<ObservedTurn> turns = provider->Observed();
    ASSERT_EQ(turns.size(), 2u);
    EXPECT_EQ(turns[0].UserText, "first");
    EXPECT_EQ(turns[0].HistorySize, 0u);
    EXPECT_EQ(turns[1].UserText, "second");
    EXPECT_EQ(turns[1].HistorySize, 2u) << "the first turn's question and answer";
}

// A reply that completed with no text has nothing to resend, and resending its
// question alone would put two user messages in a row; the turn is left out whole.
TEST(AiAssistantPanelTests, AnEmptyCompletedReplyIsLeftOutOfTheHistoryWithItsQuestion)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    provider->Deltas = 0;
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    controller.Send("first", {}, {}, "", "");
    controller.Send("second", {}, {}, "", "");
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    ASSERT_EQ(ReplyStatus(controller, 0), MessageStatus::Complete);

    const std::vector<ObservedTurn> turns = provider->Observed();
    ASSERT_EQ(turns.size(), 2u);
    EXPECT_EQ(turns[1].HistorySize, 0u) << "the first turn's question went out without its empty answer";
}

// An exception escaping a provider must end its turn, never the editor: the turn
// thread reports it as a failure and the queue moves on.
TEST(AiAssistantPanelTests, AProviderThatThrowsFailsItsTurnAndTheNextTurnRuns)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    provider->ThrowOnce = true;
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    controller.Send("first", {}, {}, "", "");
    controller.Send("second", {}, {}, "", "");
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));

    const auto messages = controller.GetConversation().Messages();
    EXPECT_EQ(ReplyStatus(controller, 0), MessageStatus::Failed);
    EXPECT_EQ(messages[1].Text, "x") << "the text that arrived before the failure stays";
    EXPECT_NE(messages[1].Notice.find("scripted provider failure"), std::string::npos) << messages[1].Notice;
    EXPECT_EQ(ReplyStatus(controller, 1), MessageStatus::Complete);
    EXPECT_EQ(provider->Observed().size(), 2u);
}

// The panel is destroyed on a package reload from inside the new module's DllMain, where a
// thread cannot exit: the controller's destructor must not wait for its turn (or any of its
// threads) to end. It cancels the turn and returns; the turn ends on its own afterwards.
TEST(AiAssistantPanelTests, DestroyingTheControllerWithATurnRunningDoesNotWaitForIt)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("slow");
    provider->Hold = true;
    provider->IgnoreCancel = true;
    auto controller = std::make_unique<AgentConversationController>(
        [provider](std::string_view) -> std::shared_ptr<IAgentProvider> { return provider; }, TestJobs());
    controller->SetProvider("slow");
    ASSERT_TRUE(controller->Send("hi", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(*controller, [&] { return provider->Holding.load(); }));
    std::thread release([&provider] {
        std::this_thread::sleep_for(500ms);
        provider->Hold = false;
    });

    const auto start = std::chrono::steady_clock::now();
    controller.reset();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    release.join();

    EXPECT_LT(elapsed, 250ms) << "the destructor waited for the turn";
    EXPECT_TRUE(WaitFor([&] { return provider->Finished.load(); })) << "the turn ends on its own afterwards";
}

TEST(AiAssistantPanelTests, StopEndsTheRunningTurnAndClearsTheQueue)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    provider->Hold = true;
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    controller.Send("first", {}, {}, "", "");
    controller.Send("second", {}, {}, "", "");
    ASSERT_TRUE(PumpUntil(controller, [&] { return provider->Started.load(); }));

    controller.Stop();
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_EQ(ReplyStatus(controller, 0), MessageStatus::Stopped);
    EXPECT_EQ(controller.GetConversation().Messages()[1].Text, "x") << "the text so far stays";
    EXPECT_EQ(ReplyStatus(controller, 1), MessageStatus::Cancelled);
    EXPECT_EQ(provider->Observed().size(), 1u) << "the queued turn never ran";
}

// Each turn is a job of the package's turn channel: never on the UI thread, never on a compute
// worker, never on a thread of the controller's own.
TEST(AiAssistantPanelTests, TurnsRunAsJobsOfTheTurnChannel)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    controller.Send("first", {}, {}, "", "");
    controller.Send("second", {}, {}, "", "");
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));

    const std::vector<ObservedTurn> turns = provider->Observed();
    ASSERT_EQ(turns.size(), 2u);
    for (const ObservedTurn& turn : turns)
    {
        EXPECT_EQ(turn.JobSystemWorkerId, SIZE_MAX) << "a turn ran on a compute worker";
        EXPECT_NE(turn.Thread, std::this_thread::get_id()) << "a turn ran on the UI thread";
        ASSERT_NE(turn.Job, nullptr) << "a turn ran outside a job";
        EXPECT_STREQ(turn.Job, "AI Assistant turns");
    }
}

// A turn that waits for a slot of the turn channel (two turns of other panels hold both) ends
// Stopped at once on Stop, and it never runs: its provider sees no turn.
TEST(AiAssistantPanelTests, StopEndsATurnThatWaitsForASlotAndItNeverRuns)
{
    ScopedPreferencesRoot preferences;
    auto first = std::make_shared<ScriptedProvider>("first");
    auto second = std::make_shared<ScriptedProvider>("second");
    auto third = std::make_shared<ScriptedProvider>("third");
    first->Hold = true;
    second->Hold = true;
    AgentConversationController firstPanel = MakeController({first});
    AgentConversationController secondPanel = MakeController({second});
    AgentConversationController thirdPanel = MakeController({third});
    firstPanel.SetProvider("first");
    secondPanel.SetProvider("second");
    thirdPanel.SetProvider("third");
    ASSERT_TRUE(firstPanel.Send("one", {}, {}, "", ""));
    ASSERT_TRUE(secondPanel.Send("two", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(firstPanel, [&] {
        secondPanel.Update();
        return first->Holding.load() && second->Holding.load();
    }));

    ASSERT_TRUE(thirdPanel.Send("three", {}, {}, "", ""));
    thirdPanel.Update();
    thirdPanel.Stop();
    thirdPanel.Update();
    EXPECT_EQ(ReplyStatus(thirdPanel, 0), MessageStatus::Stopped) << "the waiting turn did not end on Stop";
    EXPECT_FALSE(thirdPanel.IsBusy());

    first->Hold = false;
    second->Hold = false;
    ASSERT_TRUE(PumpUntil(firstPanel, [&] {
        secondPanel.Update();
        thirdPanel.Update();
        return !firstPanel.IsBusy() && !secondPanel.IsBusy();
    }));
    EXPECT_TRUE(third->Observed().empty()) << "the stopped turn ran";
}

TEST(AiAssistantPanelTests, AProviderSwitchMidConversationStartsANewConversation)
{
    ScopedPreferencesRoot preferences;
    auto first = std::make_shared<ScriptedProvider>("fake");
    auto second = std::make_shared<ScriptedProvider>("other");
    first->Hold = true;
    AgentConversationController controller = MakeController({first, second});
    controller.SetProvider("fake");

    controller.Send("question", {}, {}, "", "");
    controller.Send("queued", {}, {}, "", "");
    ASSERT_TRUE(PumpUntil(controller, [&] { return first->Started.load(); }));

    controller.SetProvider("other");
    EXPECT_TRUE(controller.GetConversation().Messages().empty());
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_TRUE(controller.GetConversation().Messages().empty()) << "the stopped reply lands nowhere";
    EXPECT_EQ(first->Observed().size(), 1u);

    controller.Send("hello", {}, {}, "", "");
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    ASSERT_EQ(controller.GetConversation().Messages().size(), 2u);
    EXPECT_EQ(controller.GetConversation().Messages()[1].ProviderId, "other");
    EXPECT_EQ(second->Observed().size(), 1u);
}

TEST(AiAssistantPanelTests, TheRowModelShowsEachStageOfAReply)
{
    Conversation conversation;
    const Conversation::TurnId turn =
        conversation.AddTurn("hi", {}, {}, std::string(ClaudeApiProvider::kId), "claude-opus-5-5", "", {});

    const AgentConversationRowModel user = AgentConversationRowModel::From(*conversation.UserMessage(turn), {}, turn, {});
    EXPECT_EQ(user.Header, "You");
    EXPECT_EQ(user.Text, "hi");
    EXPECT_TRUE(user.Status.empty());

    auto reply = [&] { return AgentConversationRowModel::From(*conversation.Reply(turn), {}, turn, {}); };
    EXPECT_EQ(reply().Header, "Claude (API key) · Opus 5.5");
    EXPECT_EQ(reply().Status, "Queued");
    EXPECT_FALSE(reply().CanStop);
    EXPECT_FALSE(reply().ShowsText) << "a queued reply has no text, so no blank body line";

    conversation.Start(turn);
    const std::string light = ECS::EntityHandle(12, 1).ToString();
    const ToolActivity tools[] = {{.Name = "mcp__editor_assistant__set_component",
                                   .InputJson = R"({"entityId":")" + light + R"(","component":"DirectionalLight"})",
                                   .Id = "call-1"},
                                  {.Name = "get_log", .Id = "call-2"}};
    conversation.AppendReply(turn, "Hel", tools, {});
    EXPECT_EQ(reply().Text, "Hel");
    EXPECT_EQ(reply().Status, "Generating...");
    // Calls the editor has no record of are rows of their own, as the provider reported them.
    ASSERT_EQ(reply().Calls.size(), 2u);
    EXPECT_EQ(reply().Calls[0].Action, "Set component");
    EXPECT_EQ(AgentCallPiecesText(reply().Calls[0].Summary), light + " · DirectionalLight");
    EXPECT_EQ(reply().Calls[1].Action, "Read the log");
    // A call that ended in an error says so, whichever drain its result arrived in.
    const ToolFailure failed[] = {{"call-1", false, "Invalid entity"}};
    conversation.AppendReply(turn, "", {}, failed);
    EXPECT_EQ(AgentCallPiecesText(reply().Calls[0].Summary), light + " · DirectionalLight · (failed) Invalid entity");
    EXPECT_TRUE(reply().ShowsText);
    EXPECT_TRUE(reply().CanStop);
    EXPECT_FALSE(reply().ShowsReplyActions);

    TurnResult result;
    result.Outcome = TurnOutcome::Succeeded;
    result.Text = "Hello";
    result.Note = "The reply reached the token limit.";
    result.CostUsd = 0.0123;
    result.InputTokens = 1200;
    result.OutputTokens = 340;
    conversation.Finish(turn, result);
    EXPECT_EQ(reply().Text, "Hello");
    EXPECT_EQ(reply().Status, "The reply reached the token limit. · $0.0123 · 1200 tokens in, 340 out · 1 failed");
    EXPECT_FALSE(reply().CanStop);
    EXPECT_TRUE(reply().ShowsReplyActions);

    result.Outcome = TurnOutcome::Failed;
    result.Error = "Set ANTHROPIC_API_KEY before starting the editor.";
    conversation.Finish(turn, result);
    EXPECT_TRUE(reply().Failed);
    EXPECT_EQ(reply().Status, "Set ANTHROPIC_API_KEY before starting the editor. · 1 failed");
    EXPECT_FALSE(reply().ShowsReplyActions);

    // A reply stopped mid-sentence keeps its text usable and says it was cut short.
    result.Outcome = TurnOutcome::Stopped;
    result.Text = "Hello, wor";
    conversation.Finish(turn, result);
    EXPECT_TRUE(reply().Stopped);
    EXPECT_FALSE(reply().Failed);
    EXPECT_EQ(reply().Text, "Hello, wor\xE2\x80\xA6") << "an ellipsis marks where the reply was cut";
    EXPECT_EQ(conversation.Reply(turn)->Text, "Hello, wor") << "the marker is the row's, never the message's";
    EXPECT_EQ(reply().Status, "Stopped by you · $0.0123 · 1200 tokens in, 340 out · 1 failed");
    EXPECT_TRUE(reply().ShowsReplyActions) << "the partial text can still be copied";
    result.InputTokens = 1;
    conversation.Finish(turn, result);
    EXPECT_EQ(reply().Status, "Stopped by you · $0.0123 · 1 token in, 340 out · 1 failed");

    // A queued turn that Stop cleared never ran: it says so in its own words, with
    // no body line, nothing to mark as cut and nothing to copy.
    const Conversation::TurnId queued = conversation.AddTurn("next", {}, {}, std::string(ClaudeApiProvider::kId), "", "", {});
    conversation.CancelQueued(queued);
    EXPECT_EQ(conversation.Reply(queued)->Status, MessageStatus::Cancelled);
    const AgentConversationRowModel cleared = AgentConversationRowModel::From(*conversation.Reply(queued), {}, queued, {});
    EXPECT_EQ(cleared.Status, "Cancelled before it started");
    EXPECT_FALSE(cleared.ShowsText);
    EXPECT_FALSE(cleared.Stopped);
    EXPECT_TRUE(cleared.Text.empty());
    EXPECT_FALSE(cleared.ShowsReplyActions);
    EXPECT_TRUE(reply().ShowsText) << "a stopped reply keeps its body";
}

namespace
{
AssistantAction Recorded(uint64_t requestId, uint64_t turn, std::string tool, AssistantToolClass toolClass,
                         std::string arguments, std::string subject, AssistantActionState state)
{
    AssistantAction action;
    action.RequestId = requestId;
    action.Turn = turn;
    action.Tool = std::move(tool);
    action.Class = toolClass;
    action.Arguments = std::move(arguments);
    action.Subject = std::move(subject);
    action.State = state;
    return action;
}

AssistantAction Stepped(AssistantAction action, uint64_t entryId, std::string name)
{
    action.UndoEntryId = entryId;
    action.UndoName = std::move(name);
    return action;
}
} // namespace

// A row's summary names entities as links (the one a create_entity made, from the editor's
// answer), draws vectors as their components, and never shows raw JSON; Details
// pretty-prints the call with its keys muted and its vectors drawn the same way.
TEST(AiAssistantPanelTests, TheSummaryLinksEntitiesAndDrawsVectorsAndTheDetailsArePrettyPrinted)
{
    using Kind = AgentCallPiece::Kind;
    AssistantAction created = Recorded(1, 1, "create_entity", AssistantToolClass::UndoableEdit,
                                       R"({"name":"Lantern_01","position":{"x":12,"y":0,"z":4.25}})",
                                       "Lantern_01", AssistantActionState::Done);
    const ECS::EntityHandle lantern(static_cast<ECS::EntityIndex>(ECS::kMaxEntities - 1), ECS::kMaxEntityVersion);
    created.Result = R"({"id":"3","ok":true,"result":{"entityId":")" + lantern.ToString() + R"("}})";
    const AgentCallPieces summary = AgentCallSummary(created);
    ASSERT_EQ(summary.size(), 3u);
    EXPECT_EQ(summary[0], AgentCallPiece::Entity(lantern));
    EXPECT_EQ(summary[1], AgentCallPiece::MutedWords("·"));
    EXPECT_EQ(summary[2], AgentCallPiece::VectorOf({12, 0, 4.25}));
    EXPECT_EQ(AgentCallPiecesText(summary), lantern.ToString() + " · x 12 y 0 z 4.25");

    const std::string crate = ECS::EntityHandle(7, 1).ToString();
    const AgentCallPieces set = AgentCallSummary(
        "set_component",
        R"({"entityId":")" + crate + R"(","component":"Transform","values":{"position":{"x":1,"y":2,"z":3}}})");
    EXPECT_EQ(AgentCallPiecesText(set), crate + " · Transform · position x 1 y 2 z 3");
    EXPECT_EQ(set[0].Type, Kind::Entity);
    EXPECT_EQ(set.back().Type, Kind::Vector);

    const std::vector<AgentCallPieces> lines = AgentCallJsonLines(nlohmann::json::parse(
        R"({"component":"Transform","values":{"position":{"x":1,"y":2,"z":3}}})"));
    ASSERT_EQ(lines.size(), 6u);
    EXPECT_EQ(AgentCallPiecesText(lines[0]), "{");
    EXPECT_EQ(lines[1][1], AgentCallPiece::MutedWords("component:"));
    EXPECT_EQ(AgentCallPiecesText(lines[1]), "   component: \"Transform\"");
    EXPECT_EQ(lines[3][2].Type, Kind::Vector) << "a vector stays on its key's line";
}

// The rows come from the editor's record: one per call in arrival order, consecutive calls
// of one tool with the same arguments folded, each with its glyph, its outcome and what it
// left in the undo history; a call only the provider reported gets a row of its own saying
// how it ended (the CLI refused it, or it failed with an error); the footer counts the
// turn's steps, refusals and failures, those calls included.
TEST(AiAssistantPanelTests, TheCallRowsComeFromTheLedgerFoldedWithTheirUndoStateAndCounts)
{
    using Mark = AgentCallRowModel::Mark;
    constexpr uint64_t kTurn = 4;
    const std::string gone = ECS::EntityHandle(99, 1).ToString();
    AssistantAction failed = Recorded(6, kTurn, "set_component", AssistantToolClass::UndoableEdit,
                                      R"({"entityId":")" + gone + R"("})", gone, AssistantActionState::Failed);
    failed.Message = "Invalid entity";
    AssistantAction waiting = Recorded(7, kTurn, "create_component", AssistantToolClass::Gated, R"({"name":"Health"})",
                                       "Health", AssistantActionState::Waiting);
    waiting.WaitingFor = AssistantWaitReason::Answer;
    const AssistantAction actions[] = {
        Stepped(Recorded(1, kTurn, "create_entity", AssistantToolClass::UndoableEdit,
                         R"({"name":"Lantern_01","position":{"x":12}})", "Lantern_01 · x 12", AssistantActionState::Done),
                11, "Assistant: Create Entity (Lantern_01)"),
        Stepped(Recorded(2, kTurn, "create_entity", AssistantToolClass::UndoableEdit, R"({"name":"Lantern_02"})",
                         "Lantern_02", AssistantActionState::Done),
                12, "Assistant: Create Entity (Lantern_02)"),
        Stepped(Recorded(3, kTurn, "create_entity", AssistantToolClass::UndoableEdit, R"({"name":"Lantern_03"})",
                         "Lantern_03", AssistantActionState::Done),
                13, "Assistant: Create Entity (Lantern_03)"),
        Recorded(4, kTurn, "look_at", AssistantToolClass::View, R"({"entityId":")" + ECS::EntityHandle(5, 1).ToString() + R"("})", ECS::EntityHandle(5, 1).ToString(),
                 AssistantActionState::Done),
        Recorded(5, kTurn + 1, "get_log", AssistantToolClass::Read, "{}", "", AssistantActionState::Done),
        failed,
        waiting,
    };
    using End = ToolCallEnd;
    const ToolCall reported[] = {{"mcp__editor_assistant__create_entity", "{}", "a", End::Unknown, ""},
                                 {"mcp__editor_assistant__create_entity", "{}", "b", End::Unknown, ""},
                                 {"mcp__editor_assistant__create_entity", "{}", "c", End::Unknown, ""},
                                 {"mcp__editor_assistant__look_at", "{}", "d", End::Unknown, ""},
                                 {"mcp__editor_assistant__set_component", "{}", "e", End::Failed, "Invalid entity"},
                                 {"mcp__editor_assistant__create_component", "{}", "f", End::Unknown, ""},
                                 {"mcp__editor_assistant__undo", "{}", "g", End::Refused, ""},
                                 {"mcp__editor_assistant__set_play_mode", R"({"action":"play"})", "h", End::Failed,
                                  "Invalid enum value. Expected 'enter' | 'exit' | 'pause' | 'resume'"}};

    AssistantUndoSnapshot history;
    history.Undo = {11, 12, 13};
    const std::vector<AgentCallRowModel> rows = AgentCallRowModel::For(reported, actions, kTurn, history);
    ASSERT_EQ(rows.size(), 7u);
    EXPECT_EQ(rows[0].Glyph, Mark::Done);
    EXPECT_EQ(AgentCallPiecesText(rows[0].Summary), "Lantern_01 · x 12");
    EXPECT_EQ(rows[0].UndoState, "Undo step: Assistant: Create Entity (Lantern_01)");
    EXPECT_EQ(AgentCallPiecesText(rows[1].Summary), "Lantern_02 , Lantern_03 (2 calls)");
    EXPECT_EQ(rows[1].UndoState, "2 undo steps");
    EXPECT_EQ(rows[2].Glyph, Mark::ViewOnly);
    EXPECT_EQ(rows[2].UndoState, "not an undo step");
    EXPECT_EQ(rows[3].Glyph, Mark::Refused);
    EXPECT_EQ(AgentCallPiecesText(rows[3].Summary), gone + " · (failed) Invalid entity");
    EXPECT_EQ(rows[3].UndoState, "nothing changed");
    EXPECT_EQ(rows[4].Glyph, Mark::Waiting);
    EXPECT_TRUE(rows[4].Asks);
    EXPECT_EQ(rows[4].RequestId, 7u);
    EXPECT_EQ(AgentCallPiecesText(rows[4].Summary), "Health · not an undo step");
    EXPECT_EQ(rows[4].Waiting, "Waiting for your answer");
    // Calls the editor never received: the CLI refused one, another failed at the server.
    EXPECT_EQ(rows[5].Glyph, Mark::Refused);
    EXPECT_EQ(rows[5].Action, "Undo");
    EXPECT_EQ(AgentCallPiecesText(rows[5].Summary), "(refused) Not allowed for the assistant");
    EXPECT_EQ(rows[5].UndoState, "nothing changed");
    EXPECT_EQ(rows[6].Glyph, Mark::Refused);
    EXPECT_EQ(AgentCallPiecesText(rows[6].Summary),
              "play · (failed) Invalid enum value. Expected 'enter' | 'exit' | 'pause' | 'resume'");
    const bool namesLantern03 = std::any_of(rows[1].Details.begin(), rows[1].Details.end(), [](const AgentCallPieces& line) {
        return AgentCallPiecesText(line).find("\"Lantern_03\"") != std::string::npos;
    });
    EXPECT_TRUE(namesLantern03) << "a folded row's Details hold each call";

    EXPECT_EQ(AgentCallRowModel::Counts(reported, actions, kTurn), "3 undo steps · 1 refused · 2 failed")
        << "refused and failed counted apart, the calls the editor never received included (card #128 D)";
    EXPECT_TRUE(AgentCallRowModel::Counts({}, actions, kTurn + 1).empty());
}
// A call the server rejected never reaches the editor; the assistant's retry with other
// arguments does. The retry matches the editor's record by its arguments, so the failed
// call keeps its row above the retry (rows follow call order), the retry shows once, and
// the footer counts the failure.
TEST(AiAssistantPanelTests, ARetriedCallKeepsTheFailedRowAndShowsTheRetryOnce)
{
    using Mark = AgentCallRowModel::Mark;
    constexpr uint64_t kTurn = 5;
    const AssistantAction actions[] = {Recorded(1, kTurn, "set_play_mode", AssistantToolClass::Gated,
                                                R"({"action":"enter"})", "enter", AssistantActionState::Done)};
    using End = ToolCallEnd;
    const ToolCall reported[] = {{"mcp__editor_assistant__set_play_mode", R"({"action":"play"})", "a", End::Failed,
                                  "Invalid enum value. Expected 'enter' | 'exit' | 'pause' | 'resume'"},
                                 {"mcp__editor_assistant__set_play_mode", R"({ "action": "enter" })", "b",
                                  End::Unknown, ""}};

    const std::vector<AgentCallRowModel> rows = AgentCallRowModel::For(reported, actions, kTurn, {});
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].Glyph, Mark::Refused);
    EXPECT_EQ(AgentCallPiecesText(rows[0].Summary),
              "play · (failed) Invalid enum value. Expected 'enter' | 'exit' | 'pause' | 'resume'");
    EXPECT_EQ(rows[1].Glyph, Mark::Done);
    EXPECT_EQ(rows[1].RequestId, 1u);
    EXPECT_EQ(AgentCallRowModel::Counts(reported, actions, kTurn), "1 failed");
}

// A call that failed before the editor (a dropped connection) and its retry with the same
// arguments: the editor's one record ran, so it is the retry's. The failed call keeps its
// row above the retry, the retry shows once, and the footer counts the failure.
TEST(AiAssistantPanelTests, ARetryWithTheSameArgumentsKeepsTheFailedRow)
{
    using Mark = AgentCallRowModel::Mark;
    constexpr uint64_t kTurn = 7;
    const AssistantAction actions[] = {Recorded(1, kTurn, "set_play_mode", AssistantToolClass::Gated,
                                                R"({"action":"enter"})", "enter", AssistantActionState::Done)};
    using End = ToolCallEnd;
    const ToolCall reported[] = {{"mcp__editor_assistant__set_play_mode", R"({"action":"enter"})", "a", End::Failed,
                                  "MCP error -32000: Connection closed"},
                                 {"mcp__editor_assistant__set_play_mode", R"({"action":"enter"})", "b", End::Unknown, ""}};

    const std::vector<AgentCallRowModel> rows = AgentCallRowModel::For(reported, actions, kTurn, {});
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].Glyph, Mark::Refused);
    EXPECT_EQ(AgentCallPiecesText(rows[0].Summary), "enter · (failed) MCP error -32000: Connection closed");
    EXPECT_EQ(rows[1].Glyph, Mark::Done);
    EXPECT_EQ(rows[1].RequestId, 1u);
    EXPECT_EQ(AgentCallRowModel::Counts(reported, actions, kTurn), "1 failed");
}

// A call the CLI refused never reached the editor, so it is never taken for the editor's
// record of a later call of the same tool.
TEST(AiAssistantPanelTests, ACallTheCliRefusedMatchesNoRecord)
{
    constexpr uint64_t kTurn = 6;
    const AssistantAction actions[] = {Recorded(1, kTurn, "save_scene", AssistantToolClass::Gated,
                                                R"({"path":"Lanterns.scene"})", "Lanterns.scene",
                                                AssistantActionState::Done)};
    using End = ToolCallEnd;
    const ToolCall reported[] = {{"mcp__editor_assistant__save_scene", R"({"path":"Lanterns.scene"})", "a", End::Refused, ""},
                                 {"mcp__editor_assistant__save_scene", R"({"path":"Lanterns.scene"})", "b", End::Unknown, ""}};

    const std::vector<AgentCallRowModel> rows = AgentCallRowModel::For(reported, actions, kTurn, {});
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(AgentCallPiecesText(rows[0].Summary), "Lanterns.scene · (refused) Not allowed for the assistant");
    EXPECT_EQ(rows[1].RequestId, 1u);
    EXPECT_EQ(AgentCallRowModel::Counts(reported, actions, kTurn), "1 refused");
}

// Claude Code's own Read of a project image is no editor tool: its row names the tool by the
// program's word, with no subject, and its details hold the path the program read.
TEST(AiAssistantPanelTests, TheProgramsOwnReadOfAProjectImageShowsAsARowOfItsOwn)
{
    constexpr uint64_t kTurn = 4;
    const ToolCall reported[] = {
        {"Read", R"({"file_path":"Project/Shots/shot.png"})", "r1", ToolCallEnd::Unknown, ""},
        {"Read", R"({"file_path":"Elsewhere/notes.txt"})", "r2", ToolCallEnd::Failed, "Read is refused outside"}};

    const std::vector<AgentCallRowModel> rows = AgentCallRowModel::For(reported, {}, kTurn, {});
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].Action, "Read");
    EXPECT_EQ(AgentCallPiecesText(rows[0].Summary), "");
    std::string details;
    for (const AgentCallPieces& line : rows[0].Details)
        details += AgentCallPiecesText(line) + "\n";
    EXPECT_NE(details.find("Project/Shots/shot.png"), std::string::npos) << details;
    EXPECT_EQ(AgentCallPiecesText(rows[1].Summary), "(failed) Read is refused outside")
        << "a read the program refused shows as failed, with the program's words";
    EXPECT_EQ(rows[1].Glyph, AgentCallRowModel::Mark::Refused);
    EXPECT_EQ(rows[1].UndoState, "nothing changed");
}

// A call that ran because the user allowed it says so; calls folded into one row name a
// subject they share once.
TEST(AiAssistantPanelTests, AnAllowedCallSaysSoAndAFoldNamesARepeatedSubjectOnce)
{
    constexpr uint64_t kTurn = 2;
    AssistantAction first = Recorded(1, kTurn, "save_scene", AssistantToolClass::Gated, R"({"path":"Lanterns.scene"})",
                                     "Lanterns.scene", AssistantActionState::Done);
    first.Answer = AssistantAnswer::AllowForTurn;
    AssistantAction second = first;
    second.RequestId = 2;
    const AssistantAction actions[] = {first, second};
    const std::vector<AgentCallRowModel> rows = AgentCallRowModel::For({}, actions, kTurn, {});
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(AgentCallPiecesText(rows[0].Summary), "Lanterns.scene (2 calls) · allowed for this turn");

    AssistantAction allowed = first;
    allowed.Answer = AssistantAnswer::Allow;
    const AssistantAction once[] = {allowed};
    EXPECT_EQ(AgentCallPiecesText(AgentCallRowModel::For({}, once, kTurn, {})[0].Summary), "Lanterns.scene · you allowed");
}

// An image result (a screenshot, a captured texture) is one inline image under its call's row:
// the PNG the tool wrote, by its path and size alone, scaled down uniformly to the row's width
// and the height cap and never up; the row names no asset for the image itself.
TEST(AiAssistantPanelTests, AnImageResultIsOneInlineImageOfBoundedSize)
{
    constexpr uint64_t kTurn = 3;
    const std::string capture = (Editor::CaptureOutputDirectory() / "screenshot_viewport_1.png").generic_string();
    const auto captureResult = [](const std::string& path) {
        return R"({"id":"9","ok":true,"result":{"filePath":")" + path +
               R"(","width":1920,"height":1080,"method":"rendergraph"}})";
    };
    AssistantAction shot = Recorded(1, kTurn, "take_screenshot", AssistantToolClass::Read, R"({"target":"viewport"})",
                                    "viewport", AssistantActionState::Done);
    shot.Result = captureResult(capture);
    const AssistantAction actions[] = {shot};
    const std::vector<AgentCallRowModel> rows = AgentCallRowModel::For({}, actions, kTurn, {});
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_TRUE(rows[0].Image.has_value());
    EXPECT_EQ(*rows[0].Image, (AgentCallImage{capture, 1920, 1080}));
    EXPECT_TRUE(rows[0].Resources.empty()) << "the capture's own file is the image, not an asset tile";

    // Only a capture the editor wrote is an image: not another tool's result of the same shape,
    // not a file outside the capture directory, not a call that did not run.
    AssistantAction otherTool = shot;
    otherTool.Tool = "get_build_status";
    AssistantAction elsewhere = shot;
    elsewhere.Result = captureResult("C:/Users/someone/Pictures/screenshot_viewport_1.png");
    AssistantAction refused = shot;
    refused.State = AssistantActionState::Refused;
    for (const AssistantAction& notAnImage : {otherTool, elsewhere, refused})
    {
        const AssistantAction one[] = {notAnImage};
        EXPECT_FALSE(AgentCallRowModel::For({}, one, kTurn, {})[0].Image.has_value())
            << notAnImage.Tool << " " << notAnImage.Result;
    }

    EXPECT_EQ(FitAgentCallImage(1920, 1080, 300.0f, 180.0f), (AgentCallImageSize{300.0f, 168.75f}));
    EXPECT_EQ(FitAgentCallImage(400, 1600, 300.0f, 180.0f), (AgentCallImageSize{45.0f, 180.0f}));
    EXPECT_EQ(FitAgentCallImage(200, 100, 300.0f, 180.0f), (AgentCallImageSize{200.0f, 100.0f})) << "never up";

    std::vector<std::string> asked;
    Editor::EditorAssetActions thumbnails;
    thumbnails.ShowImage = [&asked](UIElement&, const std::filesystem::path& image) {
        asked.push_back(image.generic_string());
    };
    Editor::SetEditorAssetActions(thumbnails);
    AgentCallRow row("1:0", [](uint64_t, AssistantAnswer) {});
    row.Show(rows[0]);
    Editor::SetEditorAssetActions({});
    std::vector<UIElement*> images;
    std::function<void(UIElement&)> collect = [&](UIElement& element) {
        if (element.HasClass("agent-call-image") && !element.HasClass("hidden"))
            images.push_back(&element);
        for (const auto& child : element.GetChildren())
            collect(*child);
    };
    collect(row);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_EQ(asked, (std::vector<std::string>{capture}))
        << "the picture is the thumbnail service's inline copy";
    EXPECT_FALSE(images[0]->Style().Get(Style::BackgroundImage).has_value())
        << "the view never loads the full-size capture itself";

    // The image is sized within the row's width and the height cap, at its own aspect.
    auto& view = static_cast<AgentCallImageView&>(*images[0]);
    EXPECT_TRUE(view.Fit(300.0f, 180.0f));
    const auto width = view.Style().Get(Style::Width);
    const auto height = view.Style().Get(Style::Height);
    ASSERT_TRUE(width.has_value() && height.has_value());
    EXPECT_FLOAT_EQ(width->Value, 300.0f);
    EXPECT_FLOAT_EQ(height->Value, 168.75f);
    EXPECT_TRUE(view.Fit(1200.0f, 180.0f));
    EXPECT_FLOAT_EQ(view.Style().Get(Style::Width)->Value, 320.0f) << "the cap holds a wide row";
    EXPECT_FLOAT_EQ(view.Style().Get(Style::Height)->Value, 180.0f);
    EXPECT_FALSE(view.Fit(1200.0f, 180.0f)) << "an unchanged fit reports no movement";
}

// The inline image and an asset tile offer the Assets panel's file menu, in its words: Open,
// the platform's Show in Explorer and Copy Full Path, each through the editor's asset actions.
TEST(AiAssistantPanelTests, AnImageAndATileOfferTheAssetsPanelsFileMenu)
{
    std::vector<std::string> ran;
    Editor::EditorAssetActions actions;
    const auto record = [&ran](const char* name) {
        return [&ran, name](const std::filesystem::path& file) { ran.push_back(name + (" " + file.generic_string())); };
    };
    actions.Open = record("open");
    actions.ShowInFileManager = record("show");
    actions.CopyPath = record("copy");
    Editor::SetEditorAssetActions(actions);
    for (const std::filesystem::path& file :
         {Editor::CaptureOutputDirectory() / "screenshot_viewport_1.png", std::filesystem::path("C:/Project/Materials/Brick.mat")})
    {
        ran.clear();
        std::vector<ContextMenuManipulator::Item> menu = AgentCallFileMenu(file);
        std::vector<std::string> labels;
        for (ContextMenuManipulator::Item& item : menu)
        {
            labels.push_back(item.Path);
            item.OnActivate();
        }
        EXPECT_EQ(labels, (std::vector<std::string>{"Open", Editor::ShowInFileManagerLabel(), "Copy Full Path"}));
        const std::string path = file.generic_string();
        EXPECT_EQ(ran, (std::vector<std::string>{"open " + path, "show " + path, "copy " + path}));
    }
    Editor::SetEditorAssetActions({});
}

// The inline image's picture lives only while the image is in the panel: it is released (its
// background dropped and the UI's texture for it evicted) when the image leaves the panel, and
// asked for again when it comes back.
TEST(AiAssistantPanelTests, AnInlineImageReleasesItsPictureWhenItLeavesThePanel)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No device";
    int requests = 0;
    Editor::EditorAssetActions actions;
    actions.ShowImage = [&requests](UIElement& element, const std::filesystem::path&) {
        ++requests;
        UI::Layout::SetBackgroundPath(element, "C:/captures/screenshot_viewport_1_thumb.png");
    };
    Editor::SetEditorAssetActions(actions);
    {
        UIManager ui(device.get());
        ui.SetRoot(std::make_unique<UIElement>());
        UIElement* root = ui.GetRootElement();
        auto view = std::make_unique<AgentCallImageView>("1:0");
        AgentCallImageView* image = view.get();
        root->AddChild(std::move(view));
        image->Show(AgentCallImage{(Editor::CaptureOutputDirectory() / "screenshot_viewport_1.png").generic_string(),
                                   1920, 1080});
        ui.Update(0.0f, /*interactive=*/false);
        ASSERT_EQ(requests, 1);
        ASSERT_TRUE(image->Style().Get(Style::BackgroundImage).has_value());

        std::unique_ptr<UIElement> taken = root->TakeChild(image);
        ui.Update(0.0f, /*interactive=*/false);
        EXPECT_FALSE(image->Style().Get(Style::BackgroundImage).has_value())
            << "an image out of the panel holds no picture";

        root->AddChild(std::move(taken));
        ui.Update(0.0f, /*interactive=*/false);
        EXPECT_EQ(requests, 2) << "an image back in the panel asks for its picture again";
        EXPECT_TRUE(image->Style().Get(Style::BackgroundImage).has_value());
    }
    Editor::SetEditorAssetActions({});
}

namespace
{
// The first label under `root` whose text starts with `prefix`; null when there is none.
const Label* FindLabelStartingWith(const UIElement& root, std::string_view prefix)
{
    if (const auto* label = dynamic_cast<const Label*>(&root); label && label->GetText().starts_with(prefix))
        return label;
    for (const auto& child : root.GetChildren())
        if (const Label* found = child ? FindLabelStartingWith(*child, prefix) : nullptr)
            return found;
    return nullptr;
}

} // namespace

namespace
{
// The conversation row as the panel lays it out: the row layout instantiated from the package's
// own .uxml and stylesheet (staged beside the test under an "ai-assistant" asset source), in a
// history list of the panel's width, its rows fitted from the list's OnPostLayout as
// PromptPanel::OnPostLayout fits them.
class FittingHistoryList final : public UIElement
{
public:
    AgentConversationRow* Row = nullptr;
    void OnPostLayout() override
    {
        if (Row)
            Row->FitHeight();
    }
};

struct ConversationLayout
{
    // First, so it outlives the asset manager that works in its folder.
    ScopedPreferencesRoot Preferences;
    std::unique_ptr<Rendering::IDevice> Device = MakeHeadlessDevice();
    JobSystem::WorkStealingThreadPool Pool{2};
    FileSystem::FileReadQueue ReadQueue{Pool};
    AssetManager Assets;
    std::unique_ptr<UIManager> Ui;
    FittingHistoryList* List = nullptr;
    AgentConversationRow* Row = nullptr;
};

// A turn's reply: one call refused with a long MCP validation error, and a footer with counts
// and the reply's actions.
AgentConversationRowModel TurnWithALongReason(const std::string& reason)
{
    AgentCallRowModel call;
    call.Glyph = AgentCallRowModel::Mark::Refused;
    call.Action = "Change play mode";
    call.Summary = {AgentCallPiece::Words("play"), AgentCallPiece::MutedWords("\xC2\xB7"), AgentCallPiece::Words(reason)};
    call.UndoState = "nothing changed";
    AgentConversationRowModel model;
    model.Header = "Claude (Subscription)";
    model.Text = "Done.";
    model.Calls = {call};
    model.Status = "1 token in, 1 out \xC2\xB7 2 undo steps \xC2\xB7 2 failed";
    model.ShowsUndoTurn = true;
    model.ShowsReplyActions = true;
    return model;
}

// Builds `layout` with its list `listWidth` wide (the panel less its scrollbar) and shows
// `model` in one row, stacked below the panel's breakpoint as the panel stacks it; lays it out
// once, the frame the row first appears in. A reply action's click runs `onReplyAction`. An empty
// string, or the reason it could not.
std::string BuildConversation(ConversationLayout& layout, float listWidth, const AgentConversationRowModel& model,
                              AgentConversationRow::ReplyActionHandler onReplyAction = [](const AgentReplyAction&)
                              { return true; })
{
    const std::filesystem::path staged = LocalClaudeSession::TestDirectory() / "AiAssistantPanelFixtures";
    const std::filesystem::path scratch = layout.Preferences.Folder("layout");
    std::error_code error;
    std::filesystem::create_directories(scratch / "Assets", error);
    if (!layout.Assets.Initialize(scratch / "Assets", &layout.ReadQueue, scratch / "AssetDatabase.assetdb",
                                  scratch / ".Cache" / "AssetDatabase"))
        return "AssetManager init failed";
    AssetSourceDesc package{};
    package.Alias = "ai-assistant";
    package.Root = staged / "ai-assistant";
    if (!layout.Assets.RegisterSource(package))
        return "package source registration failed";
    layout.Assets.WaitForStartupScan("ai-assistant");

    std::ifstream cssFile(staged / "ai-assistant" / "Editor" / "UI" / "panels" / "PromptPanel.css");
    if (!cssFile)
        return "PromptPanel.css not staged";
    // The editor's core sheet hides `.hidden`; the panel relies on it.
    const std::string css =
        std::string((std::istreambuf_iterator<char>(cssFile)), std::istreambuf_iterator<char>()) +
        "\n.hidden { display: none; }\n";
    auto sheet = std::make_shared<Stylesheet>();
    if (!UIParsing::CSSParser::ParseStylesFromString(css, *sheet))
        return "PromptPanel.css did not parse";

    layout.Ui = std::make_unique<UIManager>(layout.Device.get(), &layout.Assets);
    layout.Ui->SetLayoutSizeOverride(static_cast<uint32_t>(listWidth), 900);
    auto list = std::make_unique<FittingHistoryList>();
    list->Style().Set(Style::Width, StyleLength::Px(listWidth));
    layout.List = list.get();
    layout.Ui->SetRoot(std::move(list));
    layout.List->AddStylesheet(sheet);
    auto row = std::make_unique<AgentConversationRow>(1, [] {}, [] {}, std::move(onReplyAction),
                                                      [](uint64_t, AssistantAnswer) {}, [] {},
                                                      [](const std::string&) {});
    layout.Row = row.get();
    if (!layout.Row->Build(*layout.Ui))
        return "the row layout did not instantiate";
    layout.List->AddChild(std::move(row));
    layout.List->Row = layout.Row;
    layout.Row->SetCallsStacked(listWidth < 520.0f);
    layout.Row->Show(model, "10:21");
    layout.Ui->Update(0.016f, /*interactive=*/false);
    return {};
}

const UIElement* FindByClass(const UIElement& root, std::string_view cls)
{
    if (root.HasClass(std::string(cls)))
        return &root;
    for (const auto& child : root.GetChildren())
        if (const UIElement* found = child ? FindByClass(*child, cls) : nullptr)
            return found;
    return nullptr;
}
} // namespace

// A call row draws an entity as the editor's entity link: a live one by its name, and one the
// scene does not hold as its text, muted, with a tooltip that says so.
TEST(AiAssistantPanelTests, ACallRowLinksALiveEntityByNameAndShowsAMissingOneAsItsText)
{
    ECS::World& world = *EngineCore::GetInstance().EnsurePrimaryWorld();
    const ECS::EntityHandle lamp = world.CreateEntity();
    Components::Name name{};
    std::strncpy(name.value, "Lamp", sizeof(name.value) - 1);
    world.AddComponentImmediate(lamp, name);
    const ECS::EntityHandle gone = world.CreateEntity();
    world.DestroyEntityImmediate(gone);

    UIElement row;
    ShowAgentCallPieces(row, {AgentCallPiece::Entity(lamp), AgentCallPiece::MutedWords("·"), AgentCallPiece::Entity(gone)},
                        AgentCallPieceSurface::Summary);
    const auto* live = dynamic_cast<const Label*>(FindByClass(row, "entity-link-name"));
    ASSERT_NE(live, nullptr);
    EXPECT_EQ(live->GetText(), "Lamp");
    const auto* missing = dynamic_cast<const Label*>(FindByClass(row, "entity-link-missing"));
    ASSERT_NE(missing, nullptr);
    EXPECT_EQ(missing->GetText(), gone.ToString());
    EXPECT_EQ(missing->GetTooltip(), "No entity " + gone.ToString() + " is in the scene");
    world.DestroyEntityImmediate(lamp);
}

// A reply action that runs once per reply turns its button off only after a click that acted: a
// refused click (a mark-up comment in play mode) leaves it on for another try.
TEST(AiAssistantPanelTests, AOnceActionsButtonTurnsOffOnlyAfterAClickThatActed)
{
    AgentReplyActions::Register({"test.once", "Once", "Run once", {}, {}, true, "Done already"});
    AgentConversationRowModel model;
    model.Header = "Claude (Subscription)";
    model.Text = "Done.";
    model.ShowsReplyActions = true;
    model.ReplyActions = {"test.once"};
    ConversationLayout layout;
    if (!layout.Device)
        GTEST_SKIP() << "No device";
    bool acts = false;
    int clicks = 0;
    const std::string built = BuildConversation(layout, 579.0f, model,
                                                [&acts, &clicks](const AgentReplyAction&)
                                                {
                                                    ++clicks;
                                                    return acts;
                                                });
    ASSERT_TRUE(built.empty()) << built;
    auto* button = dynamic_cast<Button*>(layout.Row->FindById(HashStringId("AgentRowAction:test.once:1")));
    ASSERT_NE(button, nullptr);
    button->TriggerClick();
    EXPECT_EQ(clicks, 1);
    EXPECT_TRUE(button->IsEnabled()) << "a refused click leaves it on";
    EXPECT_EQ(button->GetTooltip(), "Run once");
    acts = true;
    button->TriggerClick();
    EXPECT_EQ(clicks, 2);
    EXPECT_FALSE(button->IsEnabled());
    EXPECT_EQ(button->GetTooltip(), "Done already");
}

// A call that did not run ends its row with why. In the conversation as the panel lays it out,
// at the panel's 597 px (wide rows) and 356 px (stacked), a long reason takes two lines, cut
// after a whole token with an ellipsis, in the frame the row first appears and in every frame
// after, never ending on an opening bracket or brace; opening Details leaves the cut as it
// was; a short one is shown whole. Details keeps the whole text (the model's, which the row
// never cuts). The panel fits its rows only on frames that lay them out anew, so a cut that
// needs later frames to finish can be left where it stopped.
TEST(AiAssistantPanelTests, ALongReasonTakesTwoLinesInTheConversation)
{
    const std::string reason = "(failed) MCP error -32602: Input validation error: Invalid arguments for tool "
                               "set_play_mode: [ { \"received\": \"play\", \"code\": \"invalid_enum_value\", "
                               "\"options\": [ \"enter\", \"exit\", \"pause\", \"resume\" ], \"path\": [ \"action\" ], "
                               "\"message\": \"Invalid enum value. Expected 'enter' | 'exit' | 'pause' | 'resume', "
                               "received 'play'\" } ]";
    // The history list at a 597 px and a 356 px panel (the panel less its 18 px scrollbar).
    for (const float listWidth : {579.0f, 338.0f})
    {
        ConversationLayout layout;
        if (!layout.Device)
            GTEST_SKIP() << "No device";
        const std::string built = BuildConversation(layout, listWidth, TurnWithALongReason(reason));
        ASSERT_TRUE(built.empty()) << built;
        const Label* words = FindLabelStartingWith(*layout.Row, "(failed)");
        ASSERT_NE(words, nullptr);
        const UIElement* details = FindByClass(*layout.Row, "agent-call-details-toggle");
        ASSERT_NE(details, nullptr);
        const float line = details->GetLayoutHeight();
        ASSERT_GT(line, 0.0f);
        EXPECT_TRUE(words->GetText().ends_with("\xE2\x80\xA6")) << listWidth << ": " << words->GetText();
        EXPECT_LE(words->GetLayoutHeight(), 2.0f * line + 0.5f) << listWidth << ": two lines at most";
        EXPECT_GT(words->GetLayoutHeight(), line + 0.5f) << listWidth << ": the cut keeps two lines, not one";
        const std::string cut = words->GetText().substr(0, words->GetText().size() - 3);
        EXPECT_TRUE(reason.compare(0, cut.size(), cut) == 0 &&
                    (reason[cut.size()] == ' ' || cut.back() == ',' || cut.back() == ':' ||
                     (cut.back() == '"' && !std::isalnum(static_cast<unsigned char>(reason[cut.size()])))))
            << listWidth << ": the cut ends a word or a token: " << cut;
        EXPECT_TRUE(cut.back() != '[' && cut.back() != '{') << listWidth << ": the cut ends on a bracket: " << cut;
        const std::string firstFrame = words->GetText();
        for (int frame = 0; frame < 8; ++frame)
            layout.Ui->Update(0.016f, /*interactive=*/false);
        EXPECT_EQ(words->GetText(), firstFrame) << listWidth << ": the cut holds in later frames";

        UIEvent press{};
        press.Id = kEventMouseUp;
        press.Button = 0;
        press.Target = const_cast<UIElement*>(details);
        press.CurrentTarget = press.Target;
        press.Target->DispatchEvent(press);
        for (int frame = 0; frame < 4; ++frame)
            layout.Ui->Update(0.016f, /*interactive=*/false);
        ASSERT_EQ(static_cast<const Label*>(details)->GetText(), "Hide details");
        EXPECT_EQ(words->GetText(), firstFrame) << listWidth << ": opening Details leaves the cut as it was";

        AgentConversationRowModel shorter = TurnWithALongReason("(failed) Invalid entity");
        layout.Row->Show(shorter, "10:21");
        layout.Ui->Update(0.016f, /*interactive=*/false);
        words = FindLabelStartingWith(*layout.Row, "(failed)");
        ASSERT_NE(words, nullptr);
        EXPECT_EQ(words->GetText(), "(failed) Invalid entity") << listWidth << ": a reason that fits is shown whole";
    }
}

// The text size slider and the Resize Items gesture set --prompt_text_scale on the panel: the
// conversation's text, a prompt's and a reply's alike, grows with it from its 14 px default.
TEST(AiAssistantPanelTests, TheConversationTextFollowsTheTextScale)
{
    float fontSizes[2] = {0.0f, 0.0f};
    float replySizes[2] = {0.0f, 0.0f};
    const float scales[2] = {0.0f, 1.5f};
    for (int index = 0; index < 2; ++index)
    {
        ConversationLayout layout;
        if (!layout.Device)
            GTEST_SKIP() << "No device";
        const std::string built = BuildConversation(layout, 1200.0f, TurnWithALongReason("(failed) short"));
        ASSERT_TRUE(built.empty()) << built;
        if (scales[index] > 0.0f)
            layout.List->Style().SetCustomNumber("--prompt_text_scale"_sid, scales[index]);
        layout.List->MarkDirtySubtree(UIElement::StyleDirty | UIElement::LayoutDirty | UIElement::VisualDirty);
        layout.Ui->Update(0.016f, /*interactive=*/false);
        const UIElement* text = FindByClass(*layout.Row, "agent-row-text");
        ASSERT_NE(text, nullptr);
        fontSizes[index] = text->GetResolvedStyle().Visual.FontSize;
        const UIElement* reply = FindByClass(*layout.Row, "agent-row-reply");
        ASSERT_NE(reply, nullptr);
        replySizes[index] = reply->GetResolvedStyle().Visual.FontSize;
    }
    EXPECT_FLOAT_EQ(fontSizes[0], 14.0f) << "the default size";
    EXPECT_NEAR(fontSizes[1], 21.0f, 0.01f) << "scale 1.5 of the 14 px default";
    EXPECT_FLOAT_EQ(replySizes[0], 14.0f) << "the reply's default size";
    EXPECT_NEAR(replySizes[1], 21.0f, 0.01f) << "the reply follows the scale too";
}

// The text size slider grows the prompt the user types and its hint with the conversation: at
// 14 px (the default and the slider's minimum) they keep their 16 px and 14 px, and at every
// other size they scale as the conversation does. The sizes are logical px, the same at every
// content scale.
TEST(AiAssistantPanelTests, ThePromptAndItsHintFollowTheTextSize)
{
    struct Case
    {
        float SliderPx;
        float InputPx;
        float HintPx;
    };
    const Case cases[] = {{14.0f, 16.0f, 14.0f}, {19.0f, 16.0f * 19.0f / 14.0f, 19.0f}, {24.0f, 16.0f * 24.0f / 14.0f, 24.0f}};
    for (const float contentScale : {1.0f, 1.25f, 2.0f})
    {
        // Declared before the layout, so the UI manager never outlives the platform it reads.
        UITesting::FixedScalePlatform platform(contentScale);
        ConversationLayout layout;
        if (!layout.Device)
            GTEST_SKIP() << "No device";
        ASSERT_TRUE(BuildConversation(layout, 1200.0f, TurnWithALongReason("(failed) short")).empty());
        layout.Ui->SetPlatform(&platform);
        auto input = std::make_unique<TextArea>();
        input->AddClass("script-editor-textarea");
        input->AddClass("prompt-panel-input");
        input->SetValue("A prompt");
        const TextArea* inputRaw = input.get();
        auto hint = std::make_unique<Label>();
        hint->AddClass("prompt-panel-input-placeholder");
        hint->SetText("Type a prompt, Up for history");
        const Label* hintRaw = hint.get();
        layout.List->AddChild(std::move(input));
        layout.List->AddChild(std::move(hint));
        for (const Case& sized : cases)
        {
            layout.List->Style().SetCustomNumber("--prompt_text_scale"_sid,
                                                 sized.SliderPx / AiAssistantSettings::kDefaultTextSizePx);
            layout.List->MarkDirtySubtree(UIElement::StyleDirty | UIElement::LayoutDirty | UIElement::VisualDirty);
            layout.Ui->Update(0.016f, /*interactive=*/false);
            EXPECT_NEAR(inputRaw->GetResolvedStyle().Visual.FontSize, sized.InputPx, 0.01f)
                << "the prompt at " << sized.SliderPx << " px, content scale " << contentScale;
            EXPECT_NEAR(hintRaw->GetResolvedStyle().Visual.FontSize, sized.HintPx, 0.01f)
                << "the hint at " << sized.SliderPx << " px, content scale " << contentScale;
        }
    }
}

namespace
{

// The selection fill a label paints in its own colors; a zero-size rect when it paints none.
UI::UIPrimitive SelectionFillOf(const UIManager& ui, const Label& label)
{
    const VisualStyle& style = label.GetResolvedStyle().Visual;
    for (uint16_t index = 0;; ++index)
    {
        const UI::UIPrimitive* primitive = ui.PeekPrimitiveForTesting(label, index);
        if (!primitive)
            return UI::UIPrimitive{};
        if (UI::GetMode(primitive->ModeAndFlags) == UI::PrimitiveMode::Rect &&
            (primitive->FillColor == UI::PackedTextSelectionFill(style, true) ||
             primitive->FillColor == UI::PackedTextSelectionFill(style, false)))
            return *primitive;
    }
}

} // namespace

// A reply's status line, a failure's error text included, selects and copies as it reads: every
// part, with the dots between them. The footer still wraps between the parts.
TEST(AiAssistantPanelTests, TheStatusAndTheErrorTextSelectAndCopy)
{
    // Declared before the layout, so the UI manager never outlives the platform it reads.
    UITesting::FixedScalePlatform platform(1.0f);
    ConversationLayout layout;
    if (!layout.Device)
        GTEST_SKIP() << "No device";
    AgentConversationRowModel model = TurnWithALongReason("(failed) short");
    model.Failed = true;
    model.Status = "Claude Code needs an update: run claude update \xC2\xB7 2 undo steps \xC2\xB7 2 failed";
    ASSERT_TRUE(BuildConversation(layout, 1200.0f, model).empty());
    layout.Ui->SetPlatform(&platform);
    UiRgHarness render(layout.Device.get());
    for (int frame = 0; frame < 3; ++frame)
    {
        layout.Ui->Update(0.016f, /*interactive=*/true);
        DriveUiRender(*layout.Ui, render);
    }
    const UIElement* status = FindByClass(*layout.Row, "agent-row-status");
    ASSERT_NE(status, nullptr);
    std::vector<const Label*> parts;
    for (const auto& child : status->GetChildren())
        if (const auto* part = dynamic_cast<const Label*>(child.get()))
            parts.push_back(part);
    ASSERT_EQ(parts.size(), 3u) << "one label per part, so the footer wraps between them";
    EXPECT_EQ(parts.front()->GetResolvedStyle().Visual.Cursor, CursorStyle::Text) << "the status shows the I-beam";

    const Label& first = *parts.front();
    const Label& last = *parts.back();
    layout.Ui->OnMouseMove(first.GetLayoutX() + 0.5f, first.GetLayoutY() + first.GetLayoutHeight() * 0.5f);
    layout.Ui->Update(0.016f, true);
    layout.Ui->OnMouseButton(0, true);
    layout.Ui->Update(0.016f, true);
    layout.Ui->OnMouseMove(last.GetLayoutX() + last.GetLayoutWidth() + 2.0f, last.GetLayoutY() + last.GetLayoutHeight() * 0.5f);
    layout.Ui->Update(0.016f, true);
    layout.Ui->OnMouseButton(0, false);
    layout.Ui->Update(0.016f, true);
    layout.Ui->OnKey(Input::kKeyCode_C, 1, Input::kModControl);
    layout.Ui->Update(0.016f, true);
    EXPECT_EQ(platform.GetClipboardText(), model.Status) << "a drag over the whole line copies it as written";

    // The parts copy as one text, so their fills are one band, the gap between two parts included.
    DriveUiRender(*layout.Ui, render);
    for (size_t index = 1; index < parts.size(); ++index)
    {
        const UI::UIPrimitive before = SelectionFillOf(*layout.Ui, *parts[index - 1]);
        const UI::UIPrimitive after = SelectionFillOf(*layout.Ui, *parts[index]);
        ASSERT_GT(before.W, 0.0f) << "part " << index - 1 << " shows no selection";
        ASSERT_GT(after.W, 0.0f) << "part " << index << " shows no selection";
        EXPECT_EQ(before.X + before.W, after.X) << "an unfilled gap before part " << index;
    }
}

// After a press on a reply's text that selects nothing, Up, Down, Enter and Escape reach the
// history list around the card, as they do when the list holds the focus: the text passes them on.
TEST(AiAssistantPanelTests, APressOnAReplyLeavesTheHistoryKeysToTheList)
{
    UITesting::FixedScalePlatform platform(1.0f);
    ConversationLayout layout;
    if (!layout.Device)
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(BuildConversation(layout, 1200.0f, TurnWithALongReason("(failed) short")).empty());
    layout.Ui->SetPlatform(&platform);
    // The list takes each key, as the panel's history list takes Up and Down.
    std::vector<int> keysAtTheList;
    layout.List->SetFocusable(true);
    layout.List->RegisterEventHandler(kEventKeyDown, [&keysAtTheList](UIEvent& event)
    {
        keysAtTheList.push_back(event.Key);
        event.Stop();
    });
    UiRgHarness render(layout.Device.get());
    for (int frame = 0; frame < 3; ++frame)
    {
        layout.Ui->Update(0.016f, /*interactive=*/true);
        DriveUiRender(*layout.Ui, render);
    }
    const UIElement* word = FindByClass(*layout.Row, "markdown-word");
    ASSERT_NE(word, nullptr);

    layout.Ui->OnMouseMove(word->GetLayoutX() + 1.0f, word->GetLayoutY() + word->GetLayoutHeight() * 0.5f);
    layout.Ui->Update(0.016f, true);
    layout.Ui->OnMouseButton(0, true);
    layout.Ui->Update(0.016f, true);
    layout.Ui->OnMouseButton(0, false);
    layout.Ui->Update(0.016f, true);
    const std::vector<int> keys = {Input::kKeyCode_Up, Input::kKeyCode_Down, Input::kKeyCode_Enter,
                                   Input::kKeyCode_Escape};
    for (const int key : keys)
    {
        layout.Ui->OnKey(key, 1, 0);
        layout.Ui->OnKey(key, 0, 0);
        layout.Ui->Update(0.016f, true);
    }
    EXPECT_EQ(keysAtTheList, keys);
}

// The conversation is a reading column in the middle of the panel: in a wide panel each card is
// 800 px wide with equal space on both sides, and in a narrow one it keeps the list's 8 px gap on
// each side.
// The status line and the text size slider share one row: the status text takes the width the
// slider leaves and the slider stays inside the panel at its own size, however narrow the panel.
TEST(AiAssistantPanelTests, TheTextSizeSliderStaysInsideTheStatusRow)
{
    constexpr float kSliderWidth = 120.0f;
    for (const float listWidth : {1200.0f, 320.0f})
    {
        ConversationLayout layout;
        if (!layout.Device)
            GTEST_SKIP() << "No device";
        const std::string built = BuildConversation(layout, listWidth, TurnWithALongReason("(failed) short"));
        ASSERT_TRUE(built.empty()) << built;
        auto row = std::make_unique<UIElement>();
        row->AddClass("prompt-panel-status-row");
        auto status = std::make_unique<Label>();
        status->AddClass("prompt-panel-status");
        status->SetText("Ready, with a status line long enough to want the whole row for itself");
        row->AddChild(std::move(status));
        auto host = std::make_unique<UIElement>();
        host->AddClass("prompt-panel-text-size-host");
        auto slider = std::make_unique<UIElement>();
        slider->Style().Set(Style::Width, StyleLength::Px(kSliderWidth));
        slider->Style().Set(Style::Height, StyleLength::Px(16.0f));
        UIElement* hostRaw = host.get();
        host->AddChild(std::move(slider));
        row->AddChild(std::move(host));
        UIElement* rowRaw = row.get();
        layout.List->AddChild(std::move(row));
        layout.Ui->Update(0.016f, /*interactive=*/false);
        const float rowRight = rowRaw->GetLayoutX() + rowRaw->GetLayoutWidth();
        const float hostRight = hostRaw->GetLayoutX() + hostRaw->GetLayoutWidth();
        EXPECT_GE(hostRaw->GetLayoutWidth(), kSliderWidth) << listWidth;
        EXPECT_LE(hostRight, rowRight + 0.5f) << "the slider is laid out past the row at " << listWidth;
    }
}

TEST(AiAssistantPanelTests, TheConversationIsACentredColumn)
{
    struct Case
    {
        float ListWidth;
        float RowWidth;
        float RowX;
    };
    for (const Case& expected : {Case{1200.0f, 800.0f, 200.0f}, Case{500.0f, 484.0f, 8.0f}})
    {
        ConversationLayout layout;
        if (!layout.Device)
            GTEST_SKIP() << "No device";
        const std::string built = BuildConversation(layout, expected.ListWidth, TurnWithALongReason("(failed) short"));
        ASSERT_TRUE(built.empty()) << built;
        layout.List->AddClass("prompt-panel-history-list");
        auto empty = std::make_unique<Label>();
        empty->AddClass("prompt-panel-history-empty");
        empty->SetText("Your conversation appears here.");
        const UIElement* emptyRaw = empty.get();
        layout.List->AddChild(std::move(empty));
        layout.Ui->Update(0.016f, /*interactive=*/false);
        EXPECT_NEAR(layout.Row->GetLayoutWidth(), expected.RowWidth, 0.5f) << expected.ListWidth;
        EXPECT_NEAR(layout.Row->GetLayoutX() - layout.List->GetLayoutX(), expected.RowX, 0.5f) << expected.ListWidth;
        EXPECT_NEAR(emptyRaw->GetLayoutX() - layout.List->GetLayoutX(), expected.RowX, 0.5f)
            << "the empty state sits in the column at " << expected.ListWidth;
    }
}

// In a narrow panel the footer stacks: the status takes the card's whole line and the reply's
// actions sit under it, right-aligned.
TEST(AiAssistantPanelTests, ANarrowFooterPutsTheStatusOnItsOwnLineAndTheActionsUnderIt)
{
    ConversationLayout layout;
    if (!layout.Device)
        GTEST_SKIP() << "No device";
    const std::string built = BuildConversation(layout, 338.0f, TurnWithALongReason("(failed) Invalid entity"));
    ASSERT_TRUE(built.empty()) << built;
    const UIElement* footer = FindByClass(*layout.Row, "agent-row-footer");
    const UIElement* status = FindByClass(*layout.Row, "agent-row-status");
    const UIElement* actions = FindByClass(*layout.Row, "agent-row-actions");
    ASSERT_TRUE(footer && status && actions);
    const Box4& padding = footer->GetLayoutPadding();
    const float content = footer->GetLayoutWidth() - padding.Left - padding.Right;
    EXPECT_NEAR(status->GetLayoutWidth(), content, 0.5f) << "the status spans the footer's line";
    EXPECT_GE(actions->GetLayoutY(), status->GetLayoutY() + status->GetLayoutHeight() - 0.5f)
        << "the actions sit under the status";
    EXPECT_NEAR(actions->GetLayoutX() + actions->GetLayoutWidth(), footer->GetLayoutX() + footer->GetLayoutWidth() - padding.Right,
                0.5f)
        << "the actions are right-aligned";
}

namespace
{
bool IsHiddenUnder(const UIElement& element, const UIElement& root)
{
    for (const UIElement* at = &element; at; at = at == &root ? nullptr : at->GetParent())
        if (at->HasClass("hidden"))
            return true;
    return false;
}

// What a reader sees of a row's text: every shown label and text area, in tree order.
void CollectShownText(const UIElement& element, const UIElement& row, std::string& out)
{
    if (IsHiddenUnder(element, row))
        return;
    if (const auto* label = dynamic_cast<const Label*>(&element))
        out += label->GetText();
    else if (const auto* area = dynamic_cast<const TextArea*>(&element))
        out += area->GetValue();
    for (const auto& child : element.GetChildren())
        if (child)
            CollectShownText(*child, row, out);
}

const Label* FindLabelWithClass(const UIElement& root, std::string_view text, std::string_view cls)
{
    if (const auto* label = dynamic_cast<const Label*>(&root);
        label && label->GetText() == text && label->HasClass(std::string(cls)))
        return label;
    for (const auto& child : root.GetChildren())
        if (const Label* found = child ? FindLabelWithClass(*child, text, cls) : nullptr)
            return found;
    return nullptr;
}
} // namespace

// A reply is drawn from its Markdown (issues #3881, #3436, #3257): a heading, a list with a bold
// name, inline code and a fenced block show as their looks, and none of the markup characters
// a model writes is on screen. The user's own prompt is shown as typed.
TEST(AiAssistantPanelTests, AReplyShowsItsMarkdownAsLooksAndThePromptAsTyped)
{
    ConversationLayout layout;
    if (!layout.Device)
        GTEST_SKIP() << "No device";
    AgentConversationRowModel reply;
    reply.Header = "Claude (Subscription)";
    reply.Text = "## Placed\n"
                 "- **Lantern_01** was created as entity 1048584\n"
                 "- the `torch` is lit\n"
                 "\n"
                 "```\n"
                 "set_play_mode enter\n"
                 "```";
    const std::string built = BuildConversation(layout, 579.0f, reply);
    ASSERT_TRUE(built.empty()) << built;

    std::string shown;
    CollectShownText(*layout.Row, *layout.Row, shown);
    for (const std::string_view markup : {"**", "`", "## ", "- "})
        EXPECT_EQ(shown.find(markup), std::string::npos) << "'" << markup << "' is on screen: " << shown;
    EXPECT_NE(shown.find("Lantern_01"), std::string::npos) << shown;
    EXPECT_NE(shown.find("set_play_mode enter"), std::string::npos) << shown;
    EXPECT_NE(FindLabelWithClass(*layout.Row, "Lantern_01 ", "markdown-strong"), nullptr) << "the name is bold";
    EXPECT_NE(FindLabelWithClass(*layout.Row, "torch", "markdown-code"), nullptr) << "the code span is code";
    EXPECT_NE(FindLabelWithClass(*layout.Row, "Placed", "markdown-word"), nullptr) << "the heading is a line of words";

    AgentConversationRowModel prompt;
    prompt.FromUser = true;
    prompt.Header = "You";
    prompt.Text = "make **two** lanterns";
    ConversationLayout userLayout;
    ASSERT_TRUE(BuildConversation(userLayout, 579.0f, prompt).empty());
    std::string typed;
    CollectShownText(*userLayout.Row, *userLayout.Row, typed);
    EXPECT_NE(typed.find("make **two** lanterns"), std::string::npos) << typed;
}

// A material the assistant names by GUID resolves through the asset database to a tile with
// the editor's thumbnail of that asset, its name and Open; a material path that is not there
// is a tile with its name and "not found", never an empty tile.
TEST(AiAssistantPanelTests, ANamedAssetResolvesToItsThumbnailAndAMissingOneShowsItsName)
{
    ScopedPreferencesRoot preferences;
    const std::filesystem::path root = preferences.Folder("assets");
    std::filesystem::create_directories(root / "Materials");
    std::ofstream(root / "Materials" / "Brick.mat") << "{}";
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(root));
    ASSERT_TRUE(registry.RegisterAsset(root / "Materials" / "Brick.mat"));
    const std::string brick = registry.GetAssetGUID(root / "Materials" / "Brick.mat").ToString();

    constexpr uint64_t kTurn = 2;
    const AssistantAction set = Recorded(
        1, kTurn, "set_component", AssistantToolClass::UndoableEdit,
        R"({"entityId":")" + ECS::EntityHandle(7, 1).ToString() +
            R"(","component":"MeshRenderer","values":{"material":")" + brick +
            R"(","fallback":"Materials/Gone.mat"}})",
        "7", AssistantActionState::Done);
    const AssistantAction actions[] = {set};
    const std::vector<AgentCallRowModel> rows = AgentCallRowModel::For({}, actions, kTurn, {});
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].Resources, (std::vector<std::string>{"Materials/Gone.mat", brick})) << "members in name order";
    EXPECT_FALSE(rows[0].Image.has_value());

    const AgentCallResourceResolver resolver(registry, [&root](const std::filesystem::path& path) {
        return path.is_relative() ? root / path : path;
    });
    const std::optional<AgentCallResource> found = resolver.Resolve(brick);
    ASSERT_TRUE(found.has_value());
    EXPECT_TRUE(found->Found);
    EXPECT_EQ(found->Name, "Brick.mat");
    EXPECT_EQ(found->Type, AssetType::Material);
    const std::optional<AgentCallResource> missing = resolver.Resolve("Materials/Gone.mat");
    ASSERT_TRUE(missing.has_value());
    EXPECT_FALSE(missing->Found);
    EXPECT_EQ(missing->Name, "Gone.mat");
    EXPECT_FALSE(resolver.Resolve("00000000-0000-4000-8000-000000000123").has_value())
        << "a GUID no asset has is not shown";
    const std::string byPath = (root / "Materials" / "Brick.mat").generic_string();
    const std::vector<AgentCallResource> tiles =
        resolver.ResolveAll(std::vector<std::string>{brick, byPath, "Materials/Gone.mat"});
    ASSERT_EQ(tiles.size(), 2u) << "the material's GUID and its path are one tile";
    EXPECT_EQ(tiles[0].Reference, brick);
    EXPECT_EQ(tiles[1].Name, "Gone.mat");
    const std::string goneByPath = (root / "Materials" / "Gone.mat").generic_string();
    EXPECT_EQ(resolver.ResolveAll(std::vector<std::string>{"Materials/Gone.mat", goneByPath}).size(), 1u)
        << "a missing asset named by two spellings of its path is one tile";

    // A path of exactly a GUID's length is still a path.
    const std::string longPath = "Materials/Gone_missing_mat1.material";
    ASSERT_EQ(longPath.size(), 36u);
    const std::optional<AgentCallResource> longMissing = resolver.Resolve(longPath);
    ASSERT_TRUE(longMissing.has_value()) << "a 36-character path is not read as a GUID";
    EXPECT_FALSE(longMissing->Found);
    EXPECT_EQ(longMissing->Name, "Gone_missing_mat1.material");

    std::vector<std::filesystem::path> thumbnailsAsked;
    Editor::EditorAssetActions actionsStub;
    actionsStub.ShowThumbnail = [&](UIElement& element, const std::filesystem::path& asset, int) {
        EXPECT_TRUE(element.HasClass("agent-call-resource-thumbnail"));
        thumbnailsAsked.push_back(asset);
    };
    Editor::SetEditorAssetActions(actionsStub);
    const auto texts = [](UIElement& tile) {
        std::vector<std::string> words;
        for (const auto& child : tile.GetChildren())
            if (const auto* label = dynamic_cast<const Label*>(child.get()))
                words.push_back(label->GetText());
        return words;
    };
    AgentCallResourceTile foundTile(*found, "1:0:0");
    AgentCallResourceTile missingTile(*missing, "1:0:1");
    foundTile.RequestThumbnail();
    missingTile.RequestThumbnail();
    Editor::SetEditorAssetActions({});
    EXPECT_EQ(thumbnailsAsked, (std::vector<std::filesystem::path>{found->Path}));
    EXPECT_EQ(texts(foundTile), (std::vector<std::string>{"Brick.mat", "Material", "Open"}));
    EXPECT_EQ(texts(missingTile), (std::vector<std::string>{"Gone.mat", "not found"}));
    EXPECT_EQ(missingTile.GetTooltip(), "Not in the project when the call ran: Materials/Gone.mat")
        << "the tile says it was resolved when the call ran";
    registry.Shutdown();
}

// A result that is neither an image nor an asset leaves the row as it was: no image, no tiles,
// the same summary and Details.
TEST(AiAssistantPanelTests, ANonImageResultLeavesTheRowUnchanged)
{
    constexpr uint64_t kTurn = 5;
    AssistantAction log = Recorded(1, kTurn, "get_log", AssistantToolClass::Read, R"({"lines":20})", "",
                                   AssistantActionState::Done);
    log.Result = R"({"id":"4","ok":true,"result":{"lines":["Loaded scene","Saved"],"filePath":"C:/logs/editor.log"}})";
    const AssistantAction actions[] = {log};
    const std::vector<AgentCallRowModel> rows = AgentCallRowModel::For({}, actions, kTurn, {});
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_FALSE(rows[0].Image.has_value());
    EXPECT_TRUE(rows[0].Resources.empty());
    EXPECT_EQ(rows[0].Action, "Read the log");
    EXPECT_EQ(AgentCallPiecesText(rows[0].Details.front()), "Call get_log");
}

// The header names the model asked for until the turn reports the one that answered,
// in its vendor's words, and the effort asked for.
TEST(AiAssistantPanelTests, TheReplyHeaderNamesTheModelThatAnsweredAndTheEffort)
{
    Conversation conversation;
    const std::string session(ClaudeSessionProvider::kId);
    const Conversation::TurnId turn = conversation.AddTurn("hi", {}, {}, session, "opus", "xhigh", {});
    auto header = [&](Conversation::TurnId id)
    { return AgentConversationRowModel::From(*conversation.Reply(id), {}, id, {}).Header; };
    EXPECT_EQ(header(turn), "Claude (Subscription) · Opus (latest) · Extra high");

    conversation.Start(turn);
    TurnResult result;
    result.Outcome = TurnOutcome::Succeeded;
    result.Model = "claude-opus-5-5[1m]";
    conversation.Finish(turn, result);
    EXPECT_EQ(header(turn), "Claude (Subscription) · Opus 5.5 · Extra high");

    const Conversation::TurnId dated = conversation.AddTurn("hi", {}, {}, session, "haiku", "low", {});
    result.Model = "claude-haiku-4-5-20251001";
    conversation.Finish(dated, result);
    EXPECT_EQ(header(dated), "Claude (Subscription) · Haiku 4.5 · Low");

    const Conversation::TurnId codexDefault = conversation.AddTurn("hi", {}, {}, "codex-session", "", "", {});
    EXPECT_EQ(header(codexDefault), "Codex (Subscription) · default model");
    const Conversation::TurnId codex = conversation.AddTurn("hi", {}, {}, "codex-session", "gpt-5-codex", "high", {});
    EXPECT_EQ(header(codex), "Codex (Subscription) · gpt-5-codex") << "another vendor's id as it is, no effort";
}

// A successful turn records the model that answered for the model it asked for, which
// the provider button and the settings page then name; a failed turn records nothing, so
// its family keeps "(latest)".
TEST(AiAssistantPanelTests, ASuccessfulTurnRecordsTheModelThatAnswered)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake-answering");
    provider->AnsweredModel = "claude-fake-2-1";
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake-answering");

    ASSERT_TRUE(controller.Send("hi", {}, {}, "fake-family", "high"));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_EQ(AiAssistantSettings::AnsweredModel("fake-answering", "fake-family"), "claude-fake-2-1");
    EXPECT_EQ(AiAssistantSettings::ModelLabel("fake-answering", "fake-family"), "Fake 2.1");

    provider->AnsweredModel = "claude-fake-3-0";
    provider->FinalOutcome = TurnOutcome::Failed;
    ASSERT_TRUE(controller.Send("hi", {}, {}, "failing-family", "high"));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_EQ(AiAssistantSettings::AnsweredModel("fake-answering", "failing-family"), "")
        << "a failed turn names no version";
}

// The mode control keeps its widest label whole while the control line still leaves the
// provider button its minimum, and always beside the field; on a narrower line it shows its
// compact labels, whole while they fit.
TEST(AiAssistantPanelTests, TheModeControlKeepsItsLabelWholeOnlyWhileTheProviderStaysReadable)
{
    ModeControlFit fit;
    fit.WholeLabelPx = 122.0f;
    fit.CompactLabelPx = 60.0f;
    fit.OthersPx = 130.0f;
    fit.ProviderMinimumPx = 126.0f;
    fit.Stacked = true;
    const auto expect = [&](std::optional<float> minimum, bool compact, const char* what)
    {
        const ModeControlLayout layout = ModeControlLayoutFor(fit);
        EXPECT_EQ(layout.MinimumPx, minimum) << what;
        EXPECT_EQ(layout.Compact, compact) << what;
    };
    fit.AvailablePx = 579.0f;
    expect(122.0f, false, "a 597 px panel");
    fit.AvailablePx = 378.0f;
    expect(122.0f, false, "exactly enough");
    fit.AvailablePx = 338.0f;
    expect(60.0f, true, "a 356 px panel: the compact labels whole");
    fit.AvailablePx = 300.0f;
    expect(std::nullopt, true, "narrower: the compact labels at the stylesheet's minimum");
    fit.Stacked = false;
    expect(122.0f, false, "beside the field");
}

// A failed reply's Retry is a new turn: the same prompt, connection, model and effort, queued
// behind the running turn like any prompt, and sent with the history that turn would
// have had. The failed turn stays in the transcript, marked retried, and is retried
// once: a second click sends nothing.
TEST(AiAssistantPanelTests, RetryQueuesTheFailedPromptOnceAsANewTurn)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    provider->ThrowOnce = true;
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    ASSERT_TRUE(controller.Send("first", {}, {}, "model-a", "high"));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    ASSERT_EQ(ReplyStatus(controller, 0), MessageStatus::Failed);
    EXPECT_FALSE(AgentConversationRowModel::From(controller.GetConversation().Messages()[1], {}, 0, {}).Retried);

    provider->Hold = true;
    ASSERT_TRUE(controller.Send("second", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return provider->Holding.load(); }));
    controller.Retry(0); // a user message: nothing to retry
    controller.Retry(1);
    controller.Retry(1);
    ASSERT_EQ(controller.GetConversation().Messages().size(), 6u) << "one Retry, however many clicks";
    EXPECT_EQ(ReplyStatus(controller, 2), MessageStatus::Queued) << "a Retry waits like any prompt";
    const AgentConversationRowModel failedRow =
        AgentConversationRowModel::From(controller.GetConversation().Messages()[1], {}, 0, {});
    EXPECT_TRUE(failedRow.Failed);
    EXPECT_TRUE(failedRow.Retried) << "the row reads Retried below in place of Retry";

    provider->Hold = false;
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    const auto messages = controller.GetConversation().Messages();
    EXPECT_EQ(messages[1].Status, MessageStatus::Failed) << "the failed turn stays as it was";
    EXPECT_EQ(messages[4].Text, "first");
    EXPECT_EQ(messages[5].Status, MessageStatus::Complete);
    EXPECT_EQ(messages[5].ProviderId, "fake");
    EXPECT_EQ(messages[5].Model, "model-a");
    EXPECT_EQ(messages[5].Effort, "high");
    controller.Retry(5);
    EXPECT_EQ(controller.GetConversation().Messages().size(), 6u) << "a complete reply has no Retry";

    const std::vector<ObservedTurn> turns = provider->Observed();
    ASSERT_EQ(turns.size(), 3u);
    EXPECT_EQ(turns[0].Effort, "high") << "the turn asks for the effort it was sent with";
    EXPECT_EQ(turns[2].UserText, "first");
    EXPECT_EQ(turns[2].Model, "model-a");
    EXPECT_EQ(turns[2].Effort, "high") << "a retry asks for the failed turn's model and effort";
    EXPECT_EQ(turns[2].HistorySize, 2u) << "the second turn's question and answer, not the failed turn";
}

// A turn sends the prompt and then its mark-up blocks, and a retry of a failed turn sends the
// same blocks again; the conversation keeps the prompt alone as the user's text.
TEST(AiAssistantPanelTests, ATurnSendsItsMarkupBlocksAndARetrySendsThemAgain)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    provider->ThrowOnce = true;
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    ASSERT_TRUE(controller.Send("Widen @markup:road", SentMarkups{"<markup tags=\"&quot;road&quot;\"></markup>", {}},
                                {}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    ASSERT_EQ(ReplyStatus(controller, 0), MessageStatus::Failed);
    controller.Retry(1);
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));

    const std::string sent = "Widen @markup:road\n\n<markup tags=\"&quot;road&quot;\"></markup>";
    const std::vector<ObservedTurn> turns = provider->Observed();
    ASSERT_EQ(turns.size(), 2u);
    EXPECT_EQ(turns[0].UserText, sent);
    EXPECT_EQ(turns[1].UserText, sent) << "a retry sends the blocks the failed turn was sent with";
    EXPECT_EQ(controller.GetConversation().Messages()[2].Text, "Widen @markup:road");
}

TEST(AiAssistantPanelTests, APromptOverTheMessageCapIsRefusedWholeAndNotQueued)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ScriptedProvider>("fake");
    AgentConversationController controller = MakeController({provider});
    controller.SetProvider("fake");

    EXPECT_FALSE(controller.Send(std::string(Conversation::kMaxMessageBytes + 1, 'a'), {}, {}, "", ""));
    EXPECT_TRUE(controller.GetConversation().Messages().empty());
    EXPECT_FALSE(controller.IsBusy());

    EXPECT_EQ(PromptTooLongStatus(Conversation::kMaxMessageBytes + 1),
              "The prompt is 65 KB, over the 64 KB a message can hold: shorten it and send again.")
        << "the size rounds up";

    EXPECT_TRUE(controller.Send(std::string(Conversation::kMaxMessageBytes, 'a'), {}, {}, "", ""));
    EXPECT_EQ(controller.GetConversation().Messages()[0].Text.size(), Conversation::kMaxMessageBytes);
}

// A reply past the cap keeps its first 64 KB, cut on a character boundary: the row
// marks the cut, Copy says what it copied, and the next turn resends the stored text.
TEST(AiAssistantPanelTests, AReplyOverTheMessageCapIsStoredTruncatedAndResentAsStored)
{
    constexpr size_t kCap = Conversation::kMaxMessageBytes;
    Conversation conversation;
    const Conversation::TurnId turn = conversation.AddTurn("hi", {}, {}, "fake", "", "", {});
    conversation.Start(turn);

    // A two-byte character straddles the cap, so the cut falls before it.
    conversation.AppendReply(turn, std::string(kCap - 1, 'a'), {}, {});
    EXPECT_FALSE(conversation.Reply(turn)->Truncated);
    conversation.AppendReply(turn, "\xC3\xA9tail", {}, {});
    EXPECT_TRUE(conversation.Reply(turn)->Truncated);
    EXPECT_EQ(conversation.Reply(turn)->Text, std::string(kCap - 1, 'a'));
    conversation.AppendReply(turn, "b", {}, {});
    EXPECT_EQ(conversation.Reply(turn)->Text.size(), kCap - 1) << "nothing is appended past the cut";

    TurnResult result;
    result.Outcome = TurnOutcome::Succeeded;
    result.Text = std::string(kCap + 100, 'z');
    conversation.Finish(turn, result);
    const ConversationMessage& reply = *conversation.Reply(turn);
    EXPECT_EQ(reply.Text, std::string(kCap, 'z'));
    EXPECT_TRUE(reply.Truncated);

    const AgentConversationRowModel row = AgentConversationRowModel::From(reply, {}, 0, {});
    EXPECT_EQ(row.Text, std::string(kCap, 'z') + "\xE2\x80\xA6");
    EXPECT_EQ(row.Status, "Reply truncated at 64 KB");
    EXPECT_TRUE(row.ShowsReplyActions);
    EXPECT_EQ(CopyReplyFeedback(reply), "Reply copied: its first 64 KB, where it was truncated");

    const Conversation::TurnId next = conversation.AddTurn("more", {}, {}, "fake", "", "", {});
    const std::vector<ConversationMessage> history = conversation.HistoryBefore(next);
    ASSERT_EQ(history.size(), 2u);
    EXPECT_EQ(history[1].Text, std::string(kCap, 'z')) << "the stored text, with no row marker";

    // A reply within the cap is stored whole and copied without a note.
    result.Text = "short";
    conversation.Finish(next, result);
    EXPECT_FALSE(conversation.Reply(next)->Truncated);
    EXPECT_EQ(CopyReplyFeedback(*conversation.Reply(next)), "Reply copied");
}

// Resume last continues the stored session: the first turn passes its id. A new
// session (the panel's New session: a new conversation, the sessions forgotten)
// passes none.
TEST(AiAssistantPanelTests, AContinuedSessionResumesItsIdOnTheFirstTurnAndANewSessionDoesNot)
{
    LocalClaudeSession local;
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "args");
    AiAssistantSettings::SetLastSession(ClaudeSessionProvider::kId, local.ProjectRoot(), "stored-session");
    AgentConversationController controller = local.MakeController();
    controller.SetProvider(std::string(ClaudeSessionProvider::kId));

    CliSessionSummary stored;
    stored.Id = local.StoredSession();
    controller.ContinueSession(stored);
    ASSERT_TRUE(controller.Send("hello", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    const std::string resumed = controller.GetConversation().Messages()[1].Text;
    EXPECT_NE(resumed.find("--resume stored-session "), std::string::npos) << resumed;
    EXPECT_EQ(local.StoredSession(), kFakeCliSession) << "the session the CLI reported is stored";

    controller.NewConversation();
    AgentSessionState::Get().ForgetSessions();
    ASSERT_TRUE(controller.Send("hello", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    const std::string fresh = controller.GetConversation().Messages()[1].Text;
    EXPECT_NE(fresh.find("args="), std::string::npos) << fresh;
    EXPECT_EQ(fresh.find("--resume"), std::string::npos) << fresh;
}

// The mode control's memory: a new conversation starts in the mode last chosen (Auto
// until the user first chooses), and a resumed session in the mode it last ran in; a
// session this editor never ran starts in the last chosen one.
TEST(AiAssistantPanelTests, ANewConversationStartsInTheLastModeChosenAndAResumedSessionInItsOwn)
{
    LocalClaudeSession local;
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "args");
    AgentConversationController controller = local.MakeController();
    controller.SetProvider(std::string(ClaudeSessionProvider::kId));
    EXPECT_EQ(controller.Mode(), AssistantMode::Auto);

    controller.SetMode(AssistantMode::ReadOnly);
    ASSERT_TRUE(controller.Send("hello", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    ASSERT_EQ(local.StoredSession(), kFakeCliSession);

    controller.NewConversation();
    AgentSessionState::Get().ForgetSessions();
    EXPECT_EQ(controller.Mode(), AssistantMode::ReadOnly);
    controller.SetMode(AssistantMode::EditFreely);
    AgentConversationController reopened = local.MakeController();
    reopened.SetProvider(std::string(ClaudeSessionProvider::kId));
    EXPECT_EQ(reopened.Mode(), AssistantMode::EditFreely);

    CliSessionSummary ran;
    ran.Id = kFakeCliSession;
    reopened.ContinueSession(ran);
    EXPECT_EQ(reopened.Mode(), AssistantMode::ReadOnly);
    CliSessionSummary neverRan;
    neverRan.Id = "00000000-0000-4000-8000-000000000077";
    reopened.ContinueSession(neverRan);
    EXPECT_EQ(reopened.Mode(), AssistantMode::EditFreely);
}

// A mode chosen while a turn runs, before the CLI has reported its session, is the mode
// stored for that session.
TEST(AiAssistantPanelTests, AModeChosenBeforeTheSessionIdArrivesIsTheSessionsMode)
{
    LocalClaudeSession local;
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "slow-init");
    AgentConversationController controller = local.MakeController();
    controller.SetProvider(std::string(ClaudeSessionProvider::kId));
    controller.SetMode(AssistantMode::Auto);
    ASSERT_TRUE(controller.Send("hello", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return controller.GetConversation().Messages()[1].Status ==
                                                   MessageStatus::InProgress; }));
    controller.SetMode(AssistantMode::EditFreely);
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));

    ASSERT_EQ(local.StoredSession(), kFakeCliSession);
    EXPECT_EQ(AiAssistantSettings::SessionMode(ClaudeSessionProvider::kId, local.ProjectRoot(), kFakeCliSession),
              AssistantMode::EditFreely);
}

namespace
{
/// The editor side of the tools for one test: a debug port and a staged MCP server
/// (AssistantAttachment::Unavailable() answers empty). The stand-in script and its
/// folder are removed again unless a real server was staged there.
class ScopedEditorTools
{
public:
    ScopedEditorTools()
    {
        Editor::SetEditorDebugPort(9);
        const std::filesystem::path script = AssistantAttachment::StagedServerScript();
        m_StagedServer = script.parent_path().parent_path();
        m_StagedBefore = std::filesystem::exists(m_StagedServer);
        if (m_StagedBefore)
            return;
        std::filesystem::create_directories(script.parent_path());
        std::ofstream(script) << "// test stand-in\n";
    }
    ~ScopedEditorTools()
    {
        Editor::SetEditorDebugPort(0);
        if (!m_StagedBefore)
            std::filesystem::remove_all(m_StagedServer);
    }
    ScopedEditorTools(const ScopedEditorTools&) = delete;
    ScopedEditorTools& operator=(const ScopedEditorTools&) = delete;

private:
    std::filesystem::path m_StagedServer;
    bool m_StagedBefore = false;
};

std::string FakeAgentCliPath()
{
#if defined(_WIN32)
    return (LocalClaudeSession::TestDirectory() / "FakeAgentCli.exe").string();
#else
    return (LocalClaudeSession::TestDirectory() / "FakeAgentCli").string();
#endif
}
} // namespace

// Leaving a connection while its tools check runs does not wait for that check: the
// panel's thread moves on and the check ends on its own.
TEST(AiAssistantPanelTests, LeavingAConnectionDuringItsToolsCheckDoesNotWaitForIt)
{
    LocalClaudeSession local;
    // The tools are available: a debug port, a staged server, and the fake CLI as Node.js.
    const ScopedEditorTools tools;
    AiAssistantSettings::SetNodeExecutable(FakeAgentCliPath());

    auto slow = std::make_shared<SlowCheckProvider>("slow");
    auto other = std::make_shared<SlowCheckProvider>("other");
    other->Release = true;
    AgentConversationController controller(
        [&](std::string_view id) -> std::shared_ptr<IAgentProvider> {
            return id == "slow" ? std::static_pointer_cast<IAgentProvider>(slow) : other;
        },
        TestJobs());
    controller.SetProvider("slow");
    controller.CheckActing();
    ASSERT_TRUE(PumpUntil(controller, [&] { return slow->Checking.load(); }));

    const auto before = std::chrono::steady_clock::now();
    controller.SetProvider("other");
    const auto waited = std::chrono::steady_clock::now() - before;
    slow->Release = true;

    EXPECT_LT(waited, 500ms) << "leaving the connection waited for its check";
}

// A stored id the CLI no longer knows fails the first turn with the CLI's message;
// the id is forgotten, in memory and in the project's settings, so Retry starts a new
// session.
TEST(AiAssistantPanelTests, ASessionTheCliNoLongerKnowsIsForgottenAndRetryStartsANewOne)
{
    LocalClaudeSession local;
    const std::string fixture = (local.TestDirectory() / "AiAssistantPanelFixtures" / "claude-dead-session.stdout").string();
    ScopedEnvironmentVariable replay("FAKE_AGENT_CLI_REPLAY", fixture.c_str());
    AgentConversationController controller = local.MakeController();
    controller.SetProvider(std::string(ClaudeSessionProvider::kId));
    CliSessionSummary dead;
    dead.Id = "00000000-0000-4000-8000-000000000009";
    controller.ContinueSession(dead);
    EXPECT_EQ(local.StoredSession(), dead.Id) << "a chosen session is stored";
    {
        ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "replay");
        ASSERT_TRUE(controller.Send("hello", {}, {}, "", ""));
        ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    }

    const ConversationMessage& failed = controller.GetConversation().Messages()[1];
    EXPECT_EQ(failed.Status, MessageStatus::Failed);
    EXPECT_NE(failed.Notice.find("No conversation found with session ID"), std::string::npos) << failed.Notice;
    EXPECT_TRUE(controller.SessionWasLost());
    EXPECT_FALSE(controller.ContinuedSession().has_value()) << "the Continued session row goes";
    EXPECT_EQ(AgentSessionState::Get().SessionId(ClaudeSessionProvider::kId), "");
    EXPECT_EQ(local.StoredSession(), "");

    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "args");
    controller.Retry(1);
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_FALSE(controller.SessionWasLost());
    const std::string retried = controller.GetConversation().Messages()[3].Text;
    EXPECT_NE(retried.find("args="), std::string::npos) << retried;
    EXPECT_EQ(retried.find("--resume"), std::string::npos) << retried;
}

// A failure that is not the CLI saying the session is gone (here the login check
// refusing) keeps the chosen session: the user fixes the login and continues it.
TEST(AiAssistantPanelTests, ALoginRefusalKeepsTheChosenSession)
{
    LocalClaudeSession local;
    ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "logged-out");
    AgentConversationController controller = local.MakeController();
    controller.SetProvider(std::string(ClaudeSessionProvider::kId));
    CliSessionSummary chosen;
    chosen.Id = "00000000-0000-4000-8000-0000000000aa";
    controller.ContinueSession(chosen);
    ASSERT_TRUE(controller.Send("hello", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));

    const ConversationMessage& failed = controller.GetConversation().Messages()[1];
    EXPECT_EQ(failed.Status, MessageStatus::Failed);
    EXPECT_NE(failed.Notice.find("Signed out."), std::string::npos) << failed.Notice;
    EXPECT_FALSE(controller.SessionWasLost());
    EXPECT_TRUE(controller.ContinuedSession().has_value());
    EXPECT_EQ(AgentSessionState::Get().SessionId(ClaudeSessionProvider::kId), chosen.Id);
    EXPECT_EQ(local.StoredSession(), chosen.Id);
}

// The list is read off the UI thread and arrives only through Update(); a request
// while a read runs reads once more when it ends.
TEST(AiAssistantPanelTests, TheSessionListArrivesThroughUpdateAndARequestDuringAReadReadsOnceMore)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ListingProvider>("local");
    provider->Hold = true;
    AgentConversationController controller(ListingLookup({provider}), TestJobs());
    controller.SetProvider("local");

    controller.RequestSessionList();
    ASSERT_TRUE(WaitFor([&] { return provider->Reading.load(); }));
    EXPECT_NE(provider->Reads.load(), 0) << "the read runs without an Update";
    controller.RequestSessionList();
    controller.RequestSessionList();
    provider->Hold = false;
    ASSERT_TRUE(WaitFor([&] { return provider->Reads == 1 && !provider->Reading; }));
    EXPECT_FALSE(controller.SessionList().has_value()) << "nothing arrives until Update";

    ASSERT_TRUE(PumpUntil(controller, [&] { return FirstListedId(controller) == "local-2"; }));
    for (int frame = 0; frame < 20; ++frame)
    {
        controller.Update();
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(provider->Reads.load(), 2) << "two requests during one read read once more, not twice";
}

// A list read for a connection the user has since left never shows for the new one.
TEST(AiAssistantPanelTests, ASessionListReadForAConnectionLeftMeanwhileIsDropped)
{
    ScopedPreferencesRoot preferences;
    auto left = std::make_shared<ListingProvider>("left");
    auto chosen = std::make_shared<ListingProvider>("chosen");
    left->Hold = true;
    AgentConversationController controller(ListingLookup({left, chosen}), TestJobs());
    controller.SetProvider("left");

    controller.RequestSessionList();
    ASSERT_TRUE(WaitFor([&] { return left->Reading.load(); }));
    controller.SetProvider("chosen");
    controller.RequestSessionList();
    left->Hold = false;
    ASSERT_TRUE(PumpUntil(controller, [&] { return controller.SessionList().has_value(); }));
    EXPECT_EQ(FirstListedId(controller), "chosen-1");
    EXPECT_EQ(left->Reads.load(), 1);
}

// Closing the panel mid-read cancels the read and returns without waiting for its thread
// (see DestroyingTheControllerWithATurnRunningDoesNotWaitForIt); the read ends on its own.
TEST(AiAssistantPanelTests, DestroyingTheControllerMidReadCancelsTheReadWithoutWaitingForIt)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ListingProvider>("local");
    provider->Hold = true;
    auto controller = std::make_unique<AgentConversationController>(ListingLookup({provider}), TestJobs());
    controller->SetProvider("local");
    controller->RequestSessionList();
    ASSERT_TRUE(WaitFor([&] { return provider->Reading.load(); }));

    const auto start = std::chrono::steady_clock::now();
    controller.reset();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
    EXPECT_TRUE(WaitFor([&] { return provider->SawCancel.load() && !provider->Reading.load(); }))
        << "the read saw the cancel and ended";
}

// The session list is read as a job of the package's setup channel, never on a thread of the
// controller's own.
TEST(AiAssistantPanelTests, TheSessionListIsReadAsAJobOfTheSetupChannel)
{
    ScopedPreferencesRoot preferences;
    auto provider = std::make_shared<ListingProvider>("local");
    AgentConversationController controller(ListingLookup({provider}), TestJobs());
    controller.SetProvider("local");
    controller.RequestSessionList();
    ASSERT_TRUE(PumpUntil(controller, [&] { return controller.SessionList().has_value(); }));
    ASSERT_NE(provider->ReadJob.load(), nullptr) << "the sessions were read outside a job";
    EXPECT_STREQ(provider->ReadJob.load(), "AI Assistant setup");
}

// The Session control's rows wait for the read; then New session, Resume last (with
// the stored session's prompt) and the sessions newest first. A query searches the
// first prompts.
TEST(AiAssistantPanelTests, TheSessionListOffersNewAndResumeLastAndSearchesFirstPrompts)
{
    AgentSessionSearchProvider search("id-older");
    std::vector<SearchResultItem> rows;
    bool complete = false;
    const ISearchProvider::ResultSink sink = [&](std::vector<SearchResultItem> batch, bool isComplete)
    {
        rows.insert(rows.end(), batch.begin(), batch.end());
        complete = isComplete;
    };
    search.BeginSearch("", sink);
    EXPECT_TRUE(rows.empty()) << "nothing before the read ends";

    const auto now = std::chrono::system_clock::now();
    CliSessionList list;
    list.Sessions = {{"id-newer", "Fix the water shader", now, 3}, {"id-older", "Why does the terrain flicker", now - 1h, 1}};
    search.SetSessions(list);
    ASSERT_TRUE(complete);
    ASSERT_EQ(rows.size(), 4u);
    EXPECT_EQ(rows[0].Label, "New session");
    EXPECT_EQ(rows[1].Label, "Resume last");
    EXPECT_NE(rows[1].Detail.find(" \xC2\xB7 1 turn \xC2\xB7 Why does the terrain flicker"), std::string::npos)
        << "date and count first, the prompt last where the ellipsis cuts: " << rows[1].Detail;
    EXPECT_NE(rows[3].Detail.find(" \xC2\xB7 1 turn"), std::string::npos) << "the word the Continued row counts";
    EXPECT_EQ(rows[2].Label, "Fix the water shader");
    EXPECT_EQ(rows[3].Label, "Why does the terrain flicker");

    rows.clear();
    search.CancelSearch();
    search.BeginSearch("WHY does", sink);
    ASSERT_EQ(rows.size(), 1u);
    const auto* choice = std::any_cast<AgentSessionChoice>(&rows[0].UserData);
    ASSERT_NE(choice, nullptr);
    EXPECT_EQ(choice->Choice, AgentSessionChoice::Kind::Session);
    EXPECT_EQ(choice->Session.Id, "id-older");

    // The first row of the continued conversation.
    EXPECT_EQ(ContinuedSessionText(choice->Session).find("Continued session from "), 0u);
    EXPECT_NE(ContinuedSessionText(choice->Session).find(" \xC2\xB7 1 earlier turn not shown"), std::string::npos);
    CliSessionSummary unlisted;
    unlisted.Id = "id-gone";
    EXPECT_EQ(ContinuedSessionText(unlisted), "Continued session \xC2\xB7 earlier turns not shown");
}

TEST(AiAssistantPanelTests, SessionFooterCountsSessionsWithoutTheNewAndResumeActions)
{
    for (const std::string& lastSession : {std::string{}, std::string{"id-older"}})
    {
        SCOPED_TRACE(lastSession);
        AgentSessionSearchProvider search(lastSession);
        SearchDialog dialog;
        dialog.SetProvider(&search);
        dialog.Show();
        CliSessionList list;
        list.Sessions = {{"id-newer", "Water shader", {}, 1}, {"id-older", "Terrain", {}, 1},
                         {"id-harbor", "Harbor", {}, 1}, {"id-graph", "Render graph", {}, 1}};
        search.SetSessions(std::move(list));
        const auto* footer = dynamic_cast<Label*>(FindWithClass(dialog, "search-dialog-status-text"));
        ASSERT_NE(footer, nullptr);
        EXPECT_EQ(footer->GetText(), "4 sessions");

        dialog.Close();
        list.Sessions = {{"id-newer", "Water shader", {}, 1}};
        search.SetSessions(std::move(list));
        dialog.Show();
        EXPECT_EQ(footer->GetText(), "1 session");

        dialog.Close();
        search.SetSessions({});
        dialog.Show();
        EXPECT_EQ(footer->GetText(), "0 sessions");
    }
}

namespace
{
/// Settings > AI Assistant in a headless UIManager: the page's layout from the staged package,
/// mounted as the editor mounts an engine package (its .assetmanifest is the asset set), and the
/// editor's controls from the install-assets root. Both executables name a missing program, so
/// the check the page runs when it opens ends at once.
class SetupPageHarness
{
public:
    /// Sets the workspace root back before the test removes the page's project folder, so a later
    /// program never starts in a removed folder.
    ~SetupPageHarness()
    {
        if (!m_PreviousRoot.empty())
            EngineCore::GetInstance().SetWorkspaceRoot(m_PreviousRoot);
    }

    /// Attaches a page for the stored connection, with `root` as its project folder, whose Find it
    /// searches `roots`; false without a device. A page that does not build from the staged assets
    /// also returns false and fails the test.
    bool Attach(const std::filesystem::path& root, CliSessionProvider::SearchRoots roots = {})
    {
        m_Roots = std::move(roots);
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            return false;
        const bool built = AttachPage(root);
        if (!built)
            ADD_FAILURE() << "The setup page did not build from the staged ai-assistant package; the log names the asset";
        return built;
    }

    /// Updates the UI until `done` holds or kPumpTimeout passes; returns `done`.
    template <typename Predicate>
    bool PumpUntil(Predicate done)
    {
        const auto deadline = std::chrono::steady_clock::now() + kPumpTimeout;
        while (!done() && std::chrono::steady_clock::now() < deadline)
        {
            m_Ui->Update(0.6f, /*interactive=*/false);
            std::this_thread::sleep_for(1ms);
        }
        return done();
    }

    /// Destroys the page, as closing Settings does, then runs one UI update without it.
    void Close()
    {
        m_Ui->GetRootElement()->RemoveAllChildren();
        Page = nullptr;
        m_Ui->Update(0.6f, /*interactive=*/false);
    }

    void Focus(UIElement& element) { m_Ui->FocusElement(&element); }

    /// A new page in the same UI and job pool, as opening Settings > AI Assistant again makes one;
    /// false when it does not build.
    bool Reopen()
    {
        auto page = std::make_unique<AiAssistantSetupPage>(m_Pool, m_Roots);
        Page = page.get();
        m_Ui->GetRootElement()->AddChild(std::move(page));
        return Page->FindById("SetupStepPill"_sid) != nullptr;
    }

    /// Attaches `css` to the page's parent, as the Settings panel attaches its sheet: the page's own
    /// sheet comes after it. False when it does not parse.
    bool AddAncestorSheet(const std::string& css)
    {
        auto sheet = std::make_shared<Stylesheet>();
        if (!UIParsing::CSSParser::ParseStylesFromString(css, *sheet))
            return false;
        m_Ui->GetRootElement()->AddStylesheet(sheet);
        return true;
    }

    /// Lays the page out `width` px wide, as a Settings page of that width.
    void SetWidth(float width)
    {
        m_Ui->SetLayoutSizeOverride(static_cast<int>(width), 1000);
        m_Ui->GetRootElement()->Style().Set(Style::Width, StyleLength::Px(width));
        for (int frame = 0; frame < 4; ++frame)
            m_Ui->Update(0.016f, /*interactive=*/false);
    }

    /// Presses and releases `key` once with the modifiers `mods`, as one keystroke reaches the focused control.
    void PressKey(int key, int mods = 0)
    {
        m_Ui->OnKey(key, Input::kKeyActionPress, mods);
        m_Ui->OnKey(key, Input::kKeyActionRelease, mods);
    }

    /// One UI update, which also builds the Tab order from the tree.
    void Update() { m_Ui->Update(0.6f, /*interactive=*/false); }

    /// The element that holds the keyboard focus, or null.
    UIElement* Focused() const
    {
        const std::string& id = m_Ui->GetFocusedElementId();
        return id.empty() ? nullptr : m_Ui->GetRootElement()->FindById(HashStringId(id));
    }

    const Label& Text(std::string_view id) const { return *dynamic_cast<const Label*>(Page->FindById(HashStringId(id))); }
    const UIElement& Element(std::string_view id) const { return *Page->FindById(HashStringId(id)); }

    AiAssistantSetupPage* Page = nullptr;

    /// The pool the page's jobs run on.
    JobSystem::WorkStealingThreadPool& Jobs() { return m_Pool; }

private:
    // Mounts the package, then builds the page under a fresh root; true when the page built.
    bool AttachPage(const std::filesystem::path& root)
    {
        const std::string missing = (LocalClaudeSession::TestDirectory() / "missing-program.exe").string();
        AiAssistantSettings::SetClaudeExecutable(missing);
        AiAssistantSettings::SetCodexExecutable(missing);
        UIRegistration::RegisterBuiltInControls();
        std::filesystem::create_directories(root);
        // The page's providers run in the workspace root: it must exist.
        m_PreviousRoot = EngineCore::GetInstance().GetWorkspaceRoot();
        EngineCore::GetInstance().SetWorkspaceRoot(root);
        if (!m_Assets.Initialize(root, &m_ReadQueue))
            return false;
        ResolvedPackage package;
        package.Alias = "ai-assistant";
        package.Priority = kPackageMountPriorityBase;
        package.SourceKind = PackageSourceKind::Engine;
        package.RootDir = LocalClaudeSession::TestDirectory() / "AiAssistantPanelFixtures" / "ai-assistant";
        package.AssetsDir = package.RootDir;
        if (!m_Assets.RegisterSource(MakeEnginePackageMount(package, root / "host-cache")))
            return false;
        m_Ui = std::make_unique<UIManager>(m_Device.get(), &m_Assets);
        m_Ui->SetRoot(std::make_unique<UIElement>());
        // The editor's core sheet hides `.hidden` over a control's own display, so a hidden row leaves
        // the Tab order; the page relies on it.
        auto hidden = std::make_shared<Stylesheet>();
        if (!UIParsing::CSSParser::ParseStylesFromString(".hidden.hidden { display: none; }", *hidden))
            return false;
        m_Ui->AddStylesheet(hidden);
        auto page = std::make_unique<AiAssistantSetupPage>(m_Pool, m_Roots);
        Page = page.get();
        m_Ui->GetRootElement()->AddChild(std::move(page));
        return Page->FindById("SetupStepPill"_sid) != nullptr;
    }

    std::unique_ptr<Rendering::IDevice> m_Device;
    CliSessionProvider::SearchRoots m_Roots;
    JobSystem::WorkStealingThreadPool m_Pool{2};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    AssetManager m_Assets;
    std::unique_ptr<UIManager> m_Ui;
    std::filesystem::path m_PreviousRoot;
};

// The texts of every element under `root` that has the class `cls`, in tree order.
std::vector<std::string> TextsWithClass(const UIElement& root, std::string_view cls)
{
    std::vector<std::string> texts;
    for (const auto& child : root.GetChildren())
    {
        if (const auto* label = dynamic_cast<const Label*>(child.get()); label && child->HasClass(std::string(cls)))
            texts.push_back(label->GetText());
        for (std::string& text : TextsWithClass(*child, cls))
            texts.push_back(std::move(text));
    }
    return texts;
}

// The hint that `field` shows (its TextField placeholder), or an empty string when it shows none.
std::string ShownPlaceholder(const UIElement& field)
{
    for (const auto& child : field.GetChildren())
        if (const auto* label = dynamic_cast<const Label*>(child.get()); label && child->HasClass("field-placeholder"))
            return child->HasClass("hidden") ? std::string() : label->GetText();
    return {};
}

// The state of each step row under `root`, in tree order: the suffix of its setup-step-mark-<state> class.
std::vector<std::string> StepMarks(const UIElement& root)
{
    constexpr std::string_view kStates[] = {"waiting", "running", "passed", "warning", "failed"};
    std::vector<std::string> marks;
    for (const auto& child : root.GetChildren())
    {
        if (child->HasClass("setup-step-mark"))
            for (std::string_view state : kStates)
                if (child->HasClass("setup-step-mark-" + std::string(state)))
                    marks.emplace_back(state);
        for (std::string& mark : StepMarks(*child))
            marks.push_back(std::move(mark));
    }
    return marks;
}
} // namespace

// "How do you sign in?" follows the assistant: Claude has two method tiles, Codex one line.
// The advanced rows sit inside the Model and options foldout's content.
TEST(AiAssistantPanelTests, TheSetupPageShowsTwoSignInTilesForClaudeAndOneLineForCodex)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-methods")))
        GTEST_SKIP() << "No device";

    const UIElement& methods = page.Element("AiSetupMethodHost");
    ASSERT_EQ(methods.GetChildren().size(), 1u);
    EXPECT_EQ(methods.GetChildren().front()->GetChildren().size(), 2u) << "Subscription and API key tiles";
    EXPECT_EQ(page.Text("AiSetupHeader").GetText(), "Setup for Claude (Subscription)");
    EXPECT_FALSE(page.Element("AiSetupExecutableRow").HasClass("hidden"));
    EXPECT_EQ(page.Text("AiSetupExecutableLabel").GetText(), "Claude Code executable");
    const auto& options = dynamic_cast<const Foldout&>(page.Element("AiSetupOptions"));
    EXPECT_EQ(page.Element("AiSetupModelRow").GetParent(), options.GetContentContainer())
        << "a Foldout declared in a layout holds its children in its content";
    EXPECT_FALSE(options.IsExpanded()) << "Model and options opens closed: its title names the choice";

    AiAssistantSettings::SetAssistant("Codex");
    ASSERT_TRUE(page.PumpUntil([&] { return page.Text("AiSetupHeader").GetText() == "Setup for Codex (Subscription)"; }));
    ASSERT_EQ(methods.GetChildren().size(), 1u);
    const auto* line = dynamic_cast<const Label*>(methods.GetChildren().front().get());
    ASSERT_NE(line, nullptr) << "one method draws no tiles";
    EXPECT_TRUE(line->GetText().starts_with("Subscription: ")) << line->GetText();
    EXPECT_EQ(page.Text("AiSetupExecutableLabel").GetText(), "Codex executable");
    EXPECT_FALSE(page.Element("AiSetupCodexModelRow").HasClass("hidden"));
    EXPECT_TRUE(page.Element("AiSetupEffortRow").HasClass("hidden"));
}

// The API key method runs no program: the page hides the executable and Node rows, and the
// check it runs at the change replaces the previous connection's result with the key steps.
TEST(AiAssistantPanelTests, TheSetupPageShowsTheApiKeyStepWithoutTheProgramRows)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    AgentSessionState::Get().UseApiConnectionForTesting(FakeApiKeyStore{}.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-api")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kNotReadyStatus); }));

    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));

    const auto names = [&] { return TextsWithClass(page.Element("AiSetupStepsHost"), "setup-step-name"); };
    ASSERT_TRUE(page.PumpUntil([&] {
        return names() == std::vector<std::string>{"API key", "Key accepted"} &&
               page.Text("SetupStepSummary").GetText() == "1 step to fix.";
    }));
    EXPECT_EQ(page.Text("AiSetupHeader").GetText(), "Setup for Claude (API key)");
    EXPECT_TRUE(page.Element("AiSetupExecutableRow").HasClass("hidden"));
    EXPECT_TRUE(page.Element("AiSetupNodeRow").HasClass("hidden"));
    EXPECT_EQ(page.Text("SetupStepPill").GetText(), kNotReadyStatus);
    EXPECT_EQ(page.Text("SetupStepSummary").GetText(), "1 step to fix.");
    const UIElement* error = FindByClass(page.Element("AiSetupStepsHost"), "inspector-notice-error");
    ASSERT_NE(error, nullptr) << "InspectorNotice.uxml is staged beside the test executable";
    const auto* fix = dynamic_cast<const Label*>(FindByClass(*error, "inspector-notice-text"));
    ASSERT_NE(fix, nullptr);
    EXPECT_EQ(fix->GetText(), "Paste a key from the Claude Console and click Save.");
    EXPECT_FALSE(page.Element("AiSetupApiKeyHost").GetChildren().front()->HasClass("hidden"));
}

// The editor mounts the package from its .assetmanifest and registers no other file: the key
// row's layout and style load only when the manifest lists them.
TEST(AiAssistantPanelTests, TheApiKeyRowLoadsItsLayoutAndStyleFromThePackageManifest)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    AgentSessionState::Get().UseApiConnectionForTesting(FakeApiKeyStore{}.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-manifest")))
        GTEST_SKIP() << "No device";

    const UIElement* row = FindByClass(page.Element("AiSetupApiKeyHost"), "ai-setup-key");
    ASSERT_NE(row, nullptr) << "AiAssistantApiKeyRow.uxml is in the package's .assetmanifest";
    EXPECT_NE(page.Page->FindById("AiSetupApiKeyField"_sid), nullptr);
    EXPECT_FALSE(row->GetStylesheets().empty()) << "AiAssistantApiKeyRow.css is in the package's .assetmanifest";
}

namespace
{
// A models list as the Claude API answers it: any 2xx accepts the key.
void SendModelList(LoopbackServer&, SocketHandle client)
{
    const std::string body = R"({"data":[{"type":"model","id":"claude-opus-5-5"}],"has_more":true})";
    LoopbackServer::Send(client, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                     std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
}

template <typename T>
T* Control(SetupPageHarness& page, std::string_view id)
{
    return dynamic_cast<T*>(page.Page->FindById(HashStringId(id)));
}

// The editor inside `element`: the TextInput child a TextField types into.
TextInput* FindTextInput(UIElement& element)
{
    if (TextInput* input = element.GetAsTextInput())
        return input;
    for (const auto& child : element.GetChildren())
        if (TextInput* input = FindTextInput(*child))
            return input;
    return nullptr;
}

// Types `text` into `field` one character at a time, as the keyboard does.
void TypeInto(TextField& field, std::string_view text)
{
    TextInput* input = FindTextInput(field);
    ASSERT_NE(input, nullptr);
    for (const char c : text)
        input->OnChar(static_cast<unsigned char>(c));
}
} // namespace

// The key row on the Claude (API key) page: Save is on only with text, saves through the store,
// clears the field and checks again; the check accepts the key; Remove deletes it.
TEST(AiAssistantPanelTests, TheApiKeyRowSavesAKeyClearsTheFieldAndRemovesIt)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    LoopbackServer models(SendModelList);
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), models.Url("/v1/models"));
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-save")))
        GTEST_SKIP() << "No device";
    const UIElement& steps = page.Element("AiSetupStepsHost");
    ASSERT_TRUE(page.PumpUntil([&] { return StepMarks(steps) == std::vector<std::string>{"failed", "waiting"}; }));
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    auto* remove = Control<Button>(page, "AiSetupApiKeyRemove");
    ASSERT_TRUE(field && save && remove) << "AiAssistantApiKeyRow.uxml is staged beside the test executable";
    EXPECT_TRUE(field->IsMasked());
    EXPECT_FALSE(save->IsEnabled()) << "nothing to save";
    EXPECT_FALSE(remove->IsEnabled()) << "no key is saved";
    EXPECT_TRUE(page.Text("AiSetupApiKeyNote").GetText().starts_with("A key you save stays in"))
        << "with no key saved, the note must not read as if one were: " << page.Text("AiSetupApiKeyNote").GetText();
    EXPECT_EQ(ShownPlaceholder(*field), "Paste your key");

    TypeInto(*field, "test-key-value");
    EXPECT_TRUE(save->IsEnabled());
    EXPECT_EQ(ShownPlaceholder(*field), "") << "typed text hides the placeholder";
    save->TriggerClick();

    EXPECT_TRUE(field->GetValue().empty()) << "the page holds no copy of a saved key";
    EXPECT_FALSE(save->IsEnabled());
    EXPECT_FALSE(remove->IsEnabled()) << "both buttons stay off until the write ends";
    ASSERT_TRUE(page.PumpUntil([&] {
        return TextsWithClass(steps, "setup-step-name") == std::vector<std::string>{"API key", "Key accepted"} &&
               StepMarks(steps) == std::vector<std::string>{"passed", "passed"};
    }));
    ASSERT_TRUE(store.Data->Saved.has_value());
    EXPECT_EQ(*store.Data->Saved, "test-key-value");
    EXPECT_EQ(store.Data->LastName, ApiKeyStore::kCredentialName);
    EXPECT_NE(store.Data->WriteThread, std::this_thread::get_id()) << "a store write can block on a prompt";
    EXPECT_EQ(page.Text("SetupStepPill").GetText(), kReadyStatus);
    EXPECT_TRUE(remove->IsEnabled());
    EXPECT_EQ(ShownPlaceholder(*field), "Paste a new key");

    remove->TriggerClick();
    EXPECT_FALSE(remove->IsEnabled());
    ASSERT_TRUE(page.PumpUntil([&] { return StepMarks(steps) == std::vector<std::string>{"failed", "waiting"}; }));
    EXPECT_FALSE(store.Data->Saved.has_value());
    EXPECT_EQ(ShownPlaceholder(*field), "Paste your key");
}

// In the key field, Escape clears a pasted key and shows the hint again; Enter saves, as Save does, and
// does nothing while Save is off: on an empty field and on a second Enter after a save.
TEST(AiAssistantPanelTests, TheApiKeyFieldSavesOnEnterAndClearsOnEscape)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    LoopbackServer models(SendModelList);
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), models.Url("/v1/models"));
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-keys")))
        GTEST_SKIP() << "No device";
    const UIElement& steps = page.Element("AiSetupStepsHost");
    ASSERT_TRUE(page.PumpUntil([&] { return StepMarks(steps) == std::vector<std::string>{"failed", "waiting"}; }));
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    ASSERT_TRUE(field && save);

    page.Focus(*field);
    TypeInto(*field, "test-key-not-a-secret");
    page.PressKey(Input::kKeyCode_Escape);
    EXPECT_TRUE(field->GetValue().empty()) << "Escape clears the pasted key";
    EXPECT_EQ(ShownPlaceholder(*field), "Paste your key");
    EXPECT_FALSE(save->IsEnabled()) << "nothing to save after Escape";
    EXPECT_FALSE(store.Data->Saved.has_value());

    const Label& note = page.Text("AiSetupApiKeyNote");
    const std::string keptNote = note.GetText();
    page.Focus(*field);
    page.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(note.GetText(), keptNote) << "Enter on an empty field does nothing";
    EXPECT_FALSE(note.HasClass("ai-setup-key-note-error"));

    page.Focus(*field);
    TypeInto(*field, "test-key-not-a-secret");
    page.PressKey(Input::kKeyCode_Enter);
    EXPECT_TRUE(field->GetValue().empty()) << "the page holds no copy of a saved key";
    ASSERT_TRUE(page.PumpUntil([&] { return StepMarks(steps) == std::vector<std::string>{"passed", "passed"}; }));
    ASSERT_TRUE(store.Data->Saved.has_value());
    EXPECT_EQ(*store.Data->Saved, "test-key-not-a-secret");

    const std::string savedNote = note.GetText();
    page.Focus(*field);
    page.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(note.GetText(), savedNote) << "a second Enter after the save does nothing";
    EXPECT_FALSE(note.HasClass("ai-setup-key-note-error"));
}

// A saved key that the check cannot send (no server) warns: the network says nothing about the key.
TEST(AiAssistantPanelTests, TheApiKeyRowWarnsWhenTheCheckCannotReachTheApi)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    store.Data->Saved = "test-key-value";
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-warning")))
        GTEST_SKIP() << "No device";
    const UIElement& steps = page.Element("AiSetupStepsHost");
    // The marks show while the check still runs; the pill leaves its checking text when the check ends.
    ASSERT_TRUE(page.PumpUntil(
        [&]
        {
            return StepMarks(steps) == std::vector<std::string>{"passed", "warning"} &&
                   page.Text("SetupStepPill").GetText() != std::string(kCheckingSetupStatus);
        }));
    const std::vector<std::string> found = TextsWithClass(steps, "setup-step-found");
    ASSERT_EQ(found.size(), 2u);
    EXPECT_TRUE(found[1].starts_with("The Claude API could not be reached")) << found[1];
    EXPECT_EQ(page.Text("SetupStepPill").GetText(), "Saved, not checked");
    auto* remove = Control<Button>(page, "AiSetupApiKeyRemove");
    ASSERT_NE(remove, nullptr);
    EXPECT_TRUE(remove->IsEnabled()) << "a key is saved";
}

// Paste inserts the clipboard as it is: the row saves the key without the spaces around it and
// refuses a key with a space or a control character inside, with a message that names the cause.
TEST(AiAssistantPanelTests, TheApiKeyRowTrimsTheKeyAndRefusesAHiddenCharacterInside)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-trim")))
        GTEST_SKIP() << "No device";
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    auto* remove = Control<Button>(page, "AiSetupApiKeyRemove");
    ASSERT_TRUE(field && save && remove);

    field->SetValue("  test-key-value\r\n");
    save->TriggerClick();
    ASSERT_TRUE(page.PumpUntil([&] { return remove->IsEnabled(); })) << "the write ended";
    ASSERT_TRUE(store.Data->Saved.has_value());
    EXPECT_EQ(*store.Data->Saved, "test-key-value");

    for (const char* pasted : {"test-key value", "test-key\x01value", "test-key\nvalue"})
    {
        field->SetValue(pasted);
        save->TriggerClick();
        EXPECT_EQ(*store.Data->Saved, "test-key-value") << "a refused key is not saved";
        EXPECT_TRUE(page.Text("AiSetupApiKeyNote").GetText().starts_with("The key has a space, a line break"))
            << page.Text("AiSetupApiKeyNote").GetText();
        EXPECT_TRUE(page.Element("AiSetupApiKeyNote").HasClass("ai-setup-key-note-error"));
    }
}

// A store that refuses a write: the row names the refusal, not the length, and the saved key
// stays; a key over the store's limit is refused before the store is called.
TEST(AiAssistantPanelTests, TheApiKeyRowSaysWhenTheStoreRefusesASaveOrARemove)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    store.Data->Saved = "test-key-value";
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-refused")))
        GTEST_SKIP() << "No device";
    const UIElement& steps = page.Element("AiSetupStepsHost");
    ASSERT_TRUE(page.PumpUntil([&] { return StepMarks(steps) == std::vector<std::string>{"passed", "warning"}; }));
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    auto* remove = Control<Button>(page, "AiSetupApiKeyRemove");
    ASSERT_TRUE(field && save && remove);
    const auto note = [&] { return page.Text("AiSetupApiKeyNote").GetText(); };

    field->SetValue(std::string(Platform::kMaxSecretBytes + 1, 'k'));
    save->TriggerClick();
    ASSERT_TRUE(page.PumpUntil([&] { return note().starts_with("The key is longer than 2560 characters"); })) << note();
    EXPECT_EQ(*store.Data->Saved, "test-key-value") << "the store is not called for a key over its limit";

    store.Data->Refuse = Platform::SecretStoreStatus::Failed;
    field->SetValue("test-key-other");
    save->TriggerClick();
    ASSERT_TRUE(page.PumpUntil([&] {
        return note() == "The key was not saved: the test store refused it. Paste the key again and click Save.";
    })) << note();
    EXPECT_EQ(*store.Data->Saved, "test-key-value");
    EXPECT_TRUE(page.Element("AiSetupApiKeyNote").HasClass("ai-setup-key-note-error"));

    remove->TriggerClick();
    ASSERT_TRUE(page.PumpUntil([&] {
        return note() == "The key was not removed: the test store refused it. Remove it there, or try again.";
    })) << note();
    ASSERT_TRUE(store.Data->Saved.has_value());
}

// Closing the page right after Save: the page's destructor does not wait, the write in the check's
// job still ends, and its result reaches no destroyed row.
TEST(AiAssistantPanelTests, ClosingTheSetupPageRightAfterSaveKeepsTheKey)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-close")))
        GTEST_SKIP() << "No device";
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    ASSERT_TRUE(field && save);

    field->SetValue("test-key-value");
    save->TriggerClick();
    page.Close();

    ASSERT_TRUE(page.PumpUntil([&] { return store.Data->Saved.has_value(); })) << "the write never ran";
    EXPECT_EQ(*store.Data->Saved, "test-key-value");
}

// The page's check, with the key write that runs first in it, is a job of the package's setup
// channel, never a thread of the page's own.
TEST(AiAssistantPanelTests, TheSetupPagesKeyWriteRunsAsAJobOfTheSetupChannel)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-job")))
        GTEST_SKIP() << "No device";
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    ASSERT_TRUE(field && save);

    field->SetValue("test-key-value");
    save->TriggerClick();
    ASSERT_TRUE(page.PumpUntil([&] { return store.Data->Saved.has_value(); }));
    ASSERT_NE(store.Data->WriteJob.load(), nullptr) << "the key was written outside a job";
    EXPECT_STREQ(store.Data->WriteJob.load(), "AI Assistant setup");
}

namespace
{
// The four slots of the package's setup channel, held by jobs until Release or the end of the scope.
class HeldSlots
{
public:
    static constexpr int kSlots = 4;

    HeldSlots()
    {
        for (std::promise<void>& release : m_Releases)
            m_Futures.push_back(release.get_future().share());
    }
    ~HeldSlots()
    {
        for (int slot = 0; slot < kSlots; ++slot)
            Release(slot);
    }
    HeldSlots(const HeldSlots&) = delete;
    HeldSlots& operator=(const HeldSlots&) = delete;

    const std::vector<std::shared_future<void>>& Futures() const { return m_Futures; }
    void Release(int slot)
    {
        if (m_Released[slot])
            return;
        m_Released[slot] = true;
        m_Releases[slot].set_value();
    }

private:
    std::array<std::promise<void>, kSlots> m_Releases;
    std::array<bool, kSlots> m_Released{};
    std::vector<std::shared_future<void>> m_Futures;
};
} // namespace

// A check that waits for a slot of the setup channel and is cancelled (the page closed) starts
// nothing when it gets one: it reads no key. The key write that it runs first still runs.
TEST(AiAssistantPanelTests, ACheckOfAClosedPageThatWaitedForASlotStartsNothing)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-queued-check")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil(
        [&] { return page.Text("SetupStepPill").GetText() != std::string(kCheckingSetupStatus); }))
        << "the check of the open page ends first";
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    ASSERT_TRUE(field && save);

    // Every slot of the setup channel is held, so the next check waits. The holds end with the test
    // in every case, before the page's pool goes.
    const std::shared_ptr<JobSystem::JobChannel> channel = SetupJobs::Channel(page.Jobs());
    // Shared with the jobs, which can outlive a test that fails early.
    const auto holding = std::make_shared<std::atomic<int>>(0);
    const auto after = std::make_shared<std::atomic<bool>>(false);
    HeldSlots held;
    for (std::shared_future<void> released : held.Futures())
        channel->Enqueue([released, holding] {
            ++*holding;
            released.wait();
        });
    ASSERT_TRUE(page.PumpUntil([&] { return holding->load() == HeldSlots::kSlots; }));
    field->SetValue("test-key-value");
    save->TriggerClick();
    channel->Enqueue([after] { *after = true; });
    page.Close();
    const int readsBefore = store.Data->Reads;

    // One slot frees: the waiting check runs alone, and the job queued after it runs once it ends.
    held.Release(0);
    ASSERT_TRUE(page.PumpUntil([&] { return after->load(); }));
    EXPECT_TRUE(store.Data->Saved.has_value()) << "the key write did not run";
    EXPECT_EQ(store.Data->Reads, readsBefore) << "the closed page's check read the key";
}

// Without a credential store the field and Save are off and the row says how to give a key.
TEST(AiAssistantPanelTests, TheApiKeyRowTurnsOffWithoutACredentialStore)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    store.Data->Refuse = Platform::SecretStoreStatus::NoStore;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(""), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-nostore")))
        GTEST_SKIP() << "No device";
    const UIElement& steps = page.Element("AiSetupStepsHost");
    ASSERT_TRUE(page.PumpUntil([&] { return StepMarks(steps) == std::vector<std::string>{"failed", "waiting"}; }));
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    ASSERT_TRUE(field && save);
    EXPECT_FALSE(field->IsEnabled());
    EXPECT_FALSE(save->IsEnabled());
    EXPECT_TRUE(page.Text("AiSetupApiKeyNote").GetText().starts_with("This system has no credential store"))
        << page.Text("AiSetupApiKeyNote").GetText();
}

// Issue #6287: a failed step shows its finding and its fix; every step after it stays listed
// and says what it waits for, never a second error for the same cause.
TEST(AiAssistantPanelTests, TheSetupPageShowsAFailedStepsFixAndWhatEachLaterStepWaitsFor)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-failed")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kNotReadyStatus); }));

    const UIElement& steps = page.Element("AiSetupStepsHost");
    EXPECT_EQ(TextsWithClass(steps, "setup-step-name"),
              (std::vector<std::string>{"Claude Code", "Logged in", "Editor tools"}));
    EXPECT_EQ(StepMarks(steps), (std::vector<std::string>{"failed", "waiting", "waiting"}));
    const std::vector<std::string> found = TextsWithClass(steps, "setup-step-found");
    ASSERT_EQ(found.size(), 3u);
    EXPECT_EQ(found[1], "Checked once the Claude Code step passes.");
    EXPECT_EQ(found[2], "Checked once the Claude Code step passes.");
    const UIElement* error = FindByClass(steps, "inspector-notice-error");
    ASSERT_NE(error, nullptr);
    EXPECT_NE(dynamic_cast<const Label*>(FindByClass(*error, "inspector-notice-text")), nullptr);
    EXPECT_TRUE(page.Element("SetupStepPill").HasClass("setup-status-pill-failed"));
    EXPECT_EQ(page.Text("SetupStepSummary").GetText(), "1 step to fix.") << "a waiting step is not a step to fix";
}

// While the first step runs, every step of the pair is listed: the first one running, the
// later ones waiting with what they check.
TEST(AiAssistantPanelTests, TheSetupPageListsEveryStepWhileTheFirstOneRuns)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "slow-version");
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-running")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kNotReadyStatus); }));

    AiAssistantSettings::SetClaudeExecutable(FakeAgentCliPath());

    const UIElement& steps = page.Element("AiSetupStepsHost");
    ASSERT_TRUE(page.PumpUntil([&] {
        return StepMarks(steps) == std::vector<std::string>{"running", "waiting", "waiting"};
    })) << "the fake answers --version after 60 s";
    EXPECT_EQ(TextsWithClass(steps, "setup-step-name"),
              (std::vector<std::string>{"Claude Code", "Logged in", "Editor tools"}));
    EXPECT_EQ(TextsWithClass(steps, "setup-step-found"),
              (std::vector<std::string>{"Finds Claude Code and reads its version.",
                                        "Checks your Claude Code login.",
                                        "Node.js 20 or later, so the assistant can act in the editor."}));
    EXPECT_EQ(page.Text("SetupStepPill").GetText(), kCheckingSetupStatus);
}

// Closing the page while its check runs stops the program at once: the page's destructor
// cancels the check without a wait, and the result lands nowhere.
TEST(AiAssistantPanelTests, ClosingTheSetupPageWhileItsCheckRunsStopsTheCheck)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "slow-version");
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-close")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kNotReadyStatus); }));
    AiAssistantSettings::SetClaudeExecutable(FakeAgentCliPath());
    ASSERT_TRUE(
        page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kCheckingSetupStatus); }));

    const auto before = std::chrono::steady_clock::now();
    page.Close();
    const auto waited = std::chrono::steady_clock::now() - before;

    EXPECT_LT(waited, 5s) << "closing waited for the check; the fake answers --version after 60 s";
}

// Closing the page while Key accepted waits on a server that never answers stops the request:
// the destructor returns without a wait for the request, not after its stall limit.
TEST(AiAssistantPanelTests, ClosingTheSetupPageWhileTheKeyCheckStallsStopsTheRequest)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    LoopbackServer silent([](LoopbackServer& self, SocketHandle) { self.WaitForSignals(1, 60s); });
    FakeApiKeyStore store;
    store.Data->Saved = "test-key-value";
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), silent.Url("/v1/models"));
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-key-stall")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil([&] { return silent.RequestCount() == 1; })) << "the check sent its request";

    const auto before = std::chrono::steady_clock::now();
    page.Close();
    const auto waited = std::chrono::steady_clock::now() - before;

    EXPECT_LT(waited, 3s) << "closing waited for the stalled request";
}

// The page and the panel share the setup words: the pill reads the panel's "Ready", and the
// line beside it names the login and the connection the panel uses.
TEST(AiAssistantPanelTests, TheSetupPageReadsReadyWithTheLoginAndTheConnection)
{
    ScopedPreferencesRoot preferences;
    const ScopedEditorTools tools;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    AiAssistantSettings::SetNodeExecutable(FakeAgentCliPath());
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-ready")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kNotReadyStatus); }));

    AiAssistantSettings::SetClaudeExecutable(FakeAgentCliPath());

    ASSERT_TRUE(page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kReadyStatus); }))
        << page.Text("SetupStepSummary").GetText();
    EXPECT_EQ(StepMarks(page.Element("AiSetupStepsHost")), (std::vector<std::string>{"passed", "passed", "passed"}));
    EXPECT_TRUE(page.Element("SetupStepPill").HasClass("setup-status-pill-ready"));
    EXPECT_EQ(page.Text("SetupStepSummary").GetText(),
              "Logged in (claude.ai). The AI Assistant panel uses Claude (Subscription).");
    EXPECT_EQ(FindByClass(page.Element("AiSetupStepsHost"), "inspector-notice-error"), nullptr);
}

// A check that passes with the editor's tools off reads as one warning: the pill says
// "Ready, limited" in the warning color, the line says why, and the Node fix names the row.
TEST(AiAssistantPanelTests, TheSetupPageReadsReadyLimitedWhenNodeDoesNotRun)
{
    ScopedPreferencesRoot preferences;
    const ScopedEditorTools tools;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    const std::string node = (LocalClaudeSession::TestDirectory() / "missing-node.exe").string();
    AiAssistantSettings::SetNodeExecutable(node);
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-limited")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kNotReadyStatus); }));

    AiAssistantSettings::SetClaudeExecutable(FakeAgentCliPath());

    ASSERT_TRUE(
        page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kReadyLimitedStatus); }))
        << page.Text("SetupStepSummary").GetText() << " | "
        << testing::PrintToString(TextsWithClass(page.Element("AiSetupStepsHost"), "setup-step-found"));
    EXPECT_TRUE(page.Element("SetupStepPill").HasClass("setup-status-pill-warning"));
    EXPECT_TRUE(page.Text("SetupStepSummary").GetText().ends_with(". Conversation only: the editor's tools are off."))
        << page.Text("SetupStepSummary").GetText();
    const UIElement& steps = page.Element("AiSetupStepsHost");
    EXPECT_EQ(StepMarks(steps), (std::vector<std::string>{"passed", "passed", "warning"}));
    EXPECT_EQ(TextsWithClass(steps, "inspector-notice-text"),
              (std::vector<std::string>{"Could not start Node.js at " + node +
                                        ". Install Node.js 20 or later, or set Node executable under Model and "
                                        "options."}));
}

// The panel's tools answer follows the setup: a Node executable corrected in Settings moves
// the setup generation, the panel drops its refusal without a check, and Check setup then answers.
TEST(AiAssistantPanelTests, ThePanelDropsItsToolsRefusalWhenTheNodeExecutableIsCorrected)
{
    LocalClaudeSession local;
    const ScopedEditorTools tools;
    AiAssistantSettings::SetNodeExecutable((LocalClaudeSession::TestDirectory() / "missing-node.exe").string());
    AgentConversationController controller = LocalClaudeSession::MakeController();
    controller.SetProvider(std::string(ClaudeSessionProvider::kId));
    controller.CheckActing();
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.ActingCheckRunning(); }));
    ASSERT_TRUE(controller.ActingRefusal().starts_with("Could not start Node.js")) << controller.ActingRefusal();

    AiAssistantSettings::SetNodeExecutable(FakeAgentCliPath());
    controller.Update();
    EXPECT_TRUE(controller.ActingRefusal().empty()) << "the refusal of the old setup stays";
    EXPECT_FALSE(controller.ActingCheckRunning()) << "a changed setup starts no program";

    controller.CheckActing();
    EXPECT_TRUE(PumpUntil(controller,
                          [&] { return !controller.ActingCheckRunning() && controller.ActingRefusal().empty(); }))
        << controller.ActingRefusal();
}

// Without the debug server the page's Editor tools step and the panel's mode control give
// one answer: AssistantAttachment::Unavailable(), even though Node.js runs.
TEST(AiAssistantPanelTests, TheSetupPageAndThePanelGiveOneActingAnswer)
{
    LocalClaudeSession local;
    Editor::SetEditorDebugPort(0);
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    AiAssistantSettings::SetNodeExecutable(FakeAgentCliPath());
    const std::string unavailable = AssistantAttachment::Unavailable();
    ASSERT_FALSE(unavailable.empty());

    AgentConversationController controller = LocalClaudeSession::MakeController();
    controller.SetProvider(std::string(ClaudeSessionProvider::kId));
    EXPECT_EQ(controller.ActingRefusal(), unavailable);

    SetupPageHarness page;
    if (!page.Attach(LocalClaudeSession::ProjectRoot() / "setup-acting"))
        GTEST_SKIP() << "No device";
    AiAssistantSettings::SetClaudeExecutable(FakeAgentCliPath());
    ASSERT_TRUE(
        page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kReadyLimitedStatus); }))
        << page.Text("SetupStepSummary").GetText();
    EXPECT_EQ(TextsWithClass(page.Element("AiSetupStepsHost"), "inspector-notice-text"),
              (std::vector<std::string>{unavailable}));
}

namespace
{
// True when `element` is `ancestor` or lies inside it.
bool IsWithin(const UIElement* element, const UIElement* ancestor)
{
    for (; element && ancestor; element = element->GetParent())
        if (element == ancestor)
            return true;
    return false;
}
} // namespace

// Issue #6455: the assistant tiles are one Tab stop, as a group of radio buttons. Enter, Space and
// Escape on the focused group switch nothing, since the focused choice is the selected one; each
// arrow press switches the assistant once. Tab and Shift+Tab walk the page's controls in order.
TEST(AiAssistantPanelTests, TheSetupPageWorksByKeyboardAndAnArrowSwitchesTheAssistantOnce)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-keyboard")))
        GTEST_SKIP() << "No device";
    page.Update();
    UIElement* assistants = page.Page->FindById("AiSetupAssistantHost"_sid)->GetChildren().front().get();
    UIElement* methods = page.Page->FindById("AiSetupMethodHost"_sid)->GetChildren().front().get();
    const UIElement* executable = page.Page->FindById("AiSetupExecutableField"_sid);
    const UIElement* findIt = page.Page->FindById("AiSetupExecutableFindIt"_sid);
    const UIElement* browse = page.Page->FindById("AiSetupExecutableBrowse"_sid);
    const UIElement* checkAgain = page.Page->FindById("SetupStepCheckAgain"_sid);
    ASSERT_TRUE(assistants && methods && executable && findIt && browse && checkAgain);
    ASSERT_EQ(page.Element("AiSetupApiKeyHost").GetChildren().front()->GetResolvedStyle().Layout.DisplayMode,
              DisplayMode::None)
        << "a subscription hides the key row, so its field is no Tab stop";

    page.Focus(*assistants);
    const std::vector<const UIElement*> forward = {methods, executable, findIt, browse, checkAgain};
    for (const UIElement* next : forward)
    {
        page.PressKey(Input::kKeyCode_Tab);
        EXPECT_TRUE(IsWithin(page.Focused(), next))
            << "Tab stop " << next->GetId() << "; the focus is on " << (page.Focused() ? page.Focused()->GetId() : "nothing");
    }
    for (auto previous = forward.rbegin() + 1; previous != forward.rend(); ++previous)
    {
        page.PressKey(Input::kKeyCode_Tab, Input::kModShift);
        EXPECT_TRUE(IsWithin(page.Focused(), *previous)) << "Shift+Tab stop " << (*previous)->GetId();
    }
    page.PressKey(Input::kKeyCode_Tab, Input::kModShift);
    EXPECT_EQ(page.Focused(), assistants) << "the assistant tiles are one Tab stop before the method tiles";

    const uint64_t before = AiAssistantSettings::ProviderGeneration();
    for (const int key : {Input::kKeyCode_Enter, Input::kKeyCode_Space, Input::kKeyCode_Escape})
        page.PressKey(key);
    EXPECT_EQ(AiAssistantSettings::ProviderGeneration(), before) << "Enter, Space and Escape switch nothing";
    EXPECT_EQ(AiAssistantSettings::Provider(), ClaudeSessionProvider::kId);

    page.PressKey(Input::kKeyCode_Right);
    EXPECT_EQ(AiAssistantSettings::ProviderGeneration(), before + 1) << "one press, one switch";
    EXPECT_EQ(AiAssistantSettings::ProviderChoiceOf(AiAssistantSettings::Provider()).Assistant, "Codex");
    page.Update();
    EXPECT_EQ(page.Focused(), assistants) << "the switch keeps the focus on the tiles";
    page.PressKey(Input::kKeyCode_Left);
    EXPECT_EQ(AiAssistantSettings::ProviderGeneration(), before + 2);
    EXPECT_EQ(AiAssistantSettings::Provider(), ClaudeSessionProvider::kId);
}

// Issue #6426: a program path pasted with the quotes of "Copy as path" is stored and shown without
// them, so the check starts the program. A quoted path with a space that names no file fails with the
// path it tried, without the quotes, and with the fix.
TEST(AiAssistantPanelTests, AQuotedProgramPathIsStoredAndShownWithoutItsQuotes)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-quoted")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil([&] { return page.Text("SetupStepPill").GetText() == std::string(kNotReadyStatus); }));
    auto* field = Control<TextField>(page, "AiSetupExecutableField");
    ASSERT_NE(field, nullptr);
    const UIElement& steps = page.Element("AiSetupStepsHost");

    const std::string missing =
        (preferences.Folder("setup-quoted") / "Fake Tools" / "claude.exe")
            .string();
    field->SetValueWithoutNotify("");
    page.Focus(*field);
    TypeInto(*field, " \"" + missing + "\" ");
    page.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(AiAssistantSettings::ClaudeExecutable(), missing);
    EXPECT_EQ(field->GetValue(), missing) << "the field shows the path the check uses";
    ASSERT_TRUE(page.PumpUntil([&] {
        const std::vector<std::string> found = TextsWithClass(steps, "setup-step-found");
        return !found.empty() && found[0] == "Claude Code is not at " + missing + ".";
    })) << testing::PrintToString(TextsWithClass(steps, "setup-step-found"));
    const std::vector<std::string> fixes = TextsWithClass(steps, "inspector-notice-text");
    ASSERT_EQ(fixes.size(), 1u);
    EXPECT_TRUE(fixes[0].starts_with("Click Find it or Browse to pick")) << fixes[0];

    field->SetValueWithoutNotify("");
    page.Focus(*field);
    TypeInto(*field, "\"" + FakeAgentCliPath() + "\"");
    page.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(AiAssistantSettings::ClaudeExecutable(), FakeAgentCliPath());
    ASSERT_TRUE(page.PumpUntil([&] {
        const std::vector<std::string> marks = StepMarks(steps);
        return !marks.empty() && marks[0] == "passed";
    })) << testing::PrintToString(TextsWithClass(steps, "setup-step-found"));
}

// Issue #6426, the Node.js row: a quoted Node path committed with Enter is stored and shown without
// its quotes, so the row shows the path the editor's tools check uses.
TEST(AiAssistantPanelTests, AQuotedNodePathIsStoredAndShownWithoutItsQuotes)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("setup-quoted-node")))
        GTEST_SKIP() << "No device";
    auto* options = Control<Foldout>(page, "AiSetupOptions");
    auto* field = Control<TextField>(page, "AiSetupNode");
    ASSERT_TRUE(options && field);
    options->SetExpanded(true);
    page.Update();

    const std::string node =
        (preferences.Folder("setup-quoted-node") / "Node JS" / "node.exe")
            .string();
    field->SetValueWithoutNotify("");
    page.Focus(*field);
    TypeInto(*field, " \"" + node + "\" ");
    page.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(AiAssistantSettings::NodeExecutable(), node);
    EXPECT_EQ(field->GetValue(), node) << "the field shows the path the tools check uses";
}

// A turn the setup check refused is not a failed reply: the row shows the finding and fix in
// the error notice instead of the status, the panel's status line says "Not ready", and
// Retry stays.
TEST(AiAssistantPanelTests, ASetupRefusalShowsInTheRowsErrorNoticeAndTheStatusLineSaysNotReady)
{
    Conversation conversation;
    const std::string session(ClaudeSessionProvider::kId);
    const Conversation::TurnId refused = conversation.AddTurn("hi", {}, {}, session, "", "", {});
    conversation.Start(refused);
    TurnResult refusal;
    refusal.Outcome = TurnOutcome::Failed;
    refusal.NotReady = true;
    refusal.Error = "Signed out. Run \"claude auth login\" in a terminal.";
    conversation.Finish(refused, refusal);

    const ConversationMessage& reply = *conversation.Reply(refused);
    const AgentConversationRowModel model = AgentConversationRowModel::From(reply, {}, refused, {});
    EXPECT_EQ(model.SetupRefusal, refusal.Error);
    EXPECT_TRUE(model.Status.empty()) << model.Status;
    EXPECT_TRUE(model.Failed) << "Retry stays";
    EXPECT_EQ(FailedReplyStatus(reply, false), kNotReadyStatus);

    const Conversation::TurnId failed = conversation.AddTurn("again", {}, {}, session, "", "", {});
    conversation.Start(failed);
    conversation.Finish(failed, {.Outcome = TurnOutcome::Failed, .Error = "Claude Code exited with code 3."});
    EXPECT_TRUE(AgentConversationRowModel::From(*conversation.Reply(failed), {}, failed, {}).SetupRefusal.empty());
    EXPECT_EQ(FailedReplyStatus(*conversation.Reply(failed), false), "Reply failed");

    ConversationLayout layout;
    if (!layout.Device)
        GTEST_SKIP() << "No device";
    const std::string built = BuildConversation(layout, 579.0f, model);
    ASSERT_TRUE(built.empty()) << built;
    const UIElement* host = FindByClass(*layout.Row, "agent-row-setup-refusal");
    ASSERT_NE(host, nullptr);
    EXPECT_FALSE(host->HasClass("hidden"));
    const UIElement* error = FindByClass(*host, "inspector-notice-error");
    ASSERT_NE(error, nullptr);
    const auto* text = dynamic_cast<const Label*>(FindByClass(*error, "inspector-notice-text"));
    ASSERT_NE(text, nullptr) << "InspectorNotice.uxml is staged beside the test executable";
    EXPECT_EQ(text->GetText(), refusal.Error);
}
namespace
{
#if defined(_WIN32)
constexpr const char* kProgramSuffix = ".exe";
#else
constexpr const char* kProgramSuffix = "";
#endif

// A home folder for Find it in a folder of the test's own, removed at the end: the search never
// reaches the real PATH or the user's folders.
class FakeHome
{
public:
    explicit FakeHome(std::filesystem::path root) : m_Root(std::move(root))
    {
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root / "home");
    }
    ~FakeHome()
    {
        std::error_code error;
        std::filesystem::remove_all(m_Root, error);
    }

    // Copies FakeAgentCli to `folder` under the root as the claude program, which runs in `mode`
    // (FAKE_AGENT_CLI_MODE); its path as Find it shows it. The home folder's .local/bin is searched.
    std::string InstallClaude(const char* folder = "home/.local/bin", const char* mode = "") const
    {
        const std::filesystem::path bin = m_Root / folder;
        std::filesystem::create_directories(bin);
        const std::filesystem::path program = bin / (std::string("claude") + kProgramSuffix);
        std::filesystem::copy_file(FakeAgentCliPath(), program, std::filesystem::copy_options::overwrite_existing);
        if (*mode != '\0')
            std::ofstream(bin / "fake-agent-cli.mode", std::ios::binary) << mode;
        std::string shown = PathToUtf8(program);
#if defined(_WIN32)
        std::replace(shown.begin(), shown.end(), '/', '\\');
#endif
        return shown;
    }

    CliSessionProvider::SearchRoots Roots() const { return {.Home = m_Root / "home"}; }

private:
    std::filesystem::path m_Root;
};
} // namespace

// Find it from the keyboard: Enter on Find it lists the program the search finds with its version,
// Tab reaches its Use, and Enter on Use writes the path into the field and stores it.
TEST(AiAssistantPanelTests, FindItListsTheProgramWithItsVersionAndTheKeyboardUsesIt)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    AiAssistantSettings::SetNodeExecutable((LocalClaudeSession::TestDirectory() / "missing-node.exe").string());
    const FakeHome home(preferences.Folder("find-it-home"));
    const std::string program = home.InstallClaude();
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("find-it"), home.Roots()))
        GTEST_SKIP() << "No device";
    auto* findIt = Control<Button>(page, "AiSetupExecutableFindIt");
    ASSERT_NE(findIt, nullptr);
    const UIElement& programs = page.Element("AiSetupProgramsHost");
    EXPECT_TRUE(programs.HasClass("hidden")) << "the list shows only after Find it";

    page.Focus(*findIt);
    page.PressKey(Input::kKeyCode_Enter);
    ASSERT_TRUE(page.PumpUntil([&] { return !TextsWithClass(programs, "ai-setup-program-name").empty(); }));
    EXPECT_FALSE(programs.HasClass("hidden"));
    // The file name alone on the row's first line, its folder under it.
    const std::filesystem::path shown = PathFromUtf8(program);
    EXPECT_EQ(TextsWithClass(programs, "ai-setup-program-name"),
              std::vector<std::string>{PathToUtf8(shown.filename())});
    EXPECT_EQ(TextsWithClass(programs, "ai-setup-program-folder"),
              std::vector<std::string>{program.substr(0, program.size() - PathToUtf8(shown.filename()).size() - 1)});
    EXPECT_EQ(TextsWithClass(programs, "ai-setup-program-version"), std::vector<std::string>{"Claude Code 2.1.290"});

    // Find it, then Browse..., then the first Use.
    page.PressKey(Input::kKeyCode_Tab);
    page.PressKey(Input::kKeyCode_Tab);
    page.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(AiAssistantSettings::ClaudeExecutable(), program);
    EXPECT_EQ(Control<TextField>(page, "AiSetupExecutableField")->GetValue(), program);
    // The stored program is checked: the fake answers as Claude Code, logged in.
    const UIElement& steps = page.Element("AiSetupStepsHost");
    EXPECT_TRUE(page.PumpUntil([&] {
        const std::vector<std::string> marks = StepMarks(steps);
        return marks.size() >= 2 && marks[0] == "passed" && marks[1] == "passed";
    }));
}

// With nothing installed, Find it says where it looked and where the program comes from.
TEST(AiAssistantPanelTests, FindItWithNothingInstalledNamesTheFix)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    const FakeHome home(preferences.Folder("find-it-none-home"));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("find-it-none"), home.Roots()))
        GTEST_SKIP() << "No device";
    Control<Button>(page, "AiSetupExecutableFindIt")->TriggerClick();
    const UIElement& programs = page.Element("AiSetupProgramsHost");
    const auto noticeText = [&]() -> std::string {
        const UIElement* notice = FindByClass(programs, "inspector-notice-error");
        const auto* text = notice ? dynamic_cast<const Label*>(FindByClass(*notice, "inspector-notice-text")) : nullptr;
        return text && !notice->HasClass("hidden") ? text->GetText() : std::string();
    };
    ASSERT_TRUE(page.PumpUntil([&] { return !noticeText().empty(); }));
    EXPECT_EQ(noticeText(), "Claude Code was not found on PATH or in its install folders. Install Claude Code "
                            "from claude.com/claude-code, then click Find it again.");
    EXPECT_TRUE(TextsWithClass(programs, "ai-setup-program-name").empty());
    // Find it has just found nothing: the program step's fix does not send the user back to it.
    const UIElement& steps = page.Element("AiSetupStepsHost");
    const std::string fix = std::string("Install Claude Code from claude.com/claude-code, or click Browse... to pick "
                                        "claude") + kProgramSuffix + ".";
    EXPECT_TRUE(page.PumpUntil([&] {
        const std::vector<std::string> fixes = TextsWithClass(steps, "inspector-notice-text");
        return !fixes.empty() && fixes.front() == fix;
    }));
}

// The configured program passes and Find it finds no other copy: a note, with no error and no install line.
TEST(AiAssistantPanelTests, FindItWithNoOtherCopyWhileTheConfiguredProgramPassesSaysSoAsANote)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    AiAssistantSettings::SetNodeExecutable((LocalClaudeSession::TestDirectory() / "missing-node.exe").string());
    const FakeHome home(preferences.Folder("find-it-no-other-home"));
    // Outside the folders Find it searches.
    const std::string configured = home.InstallClaude("elsewhere");
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("find-it-no-other"), home.Roots()))
        GTEST_SKIP() << "No device";
    Control<TextField>(page, "AiSetupExecutableField")->SetValue(configured);
    AiAssistantSettings::SetClaudeExecutable(configured);
    const UIElement& steps = page.Element("AiSetupStepsHost");
    ASSERT_TRUE(page.PumpUntil([&] {
        const std::vector<std::string> marks = StepMarks(steps);
        return !marks.empty() && marks[0] == "passed";
    }));

    Control<Button>(page, "AiSetupExecutableFindIt")->TriggerClick();
    const UIElement& programs = page.Element("AiSetupProgramsHost");
    const auto line = [&] { return TextsWithClass(programs, "ai-setup-programs-line"); };
    ASSERT_TRUE(page.PumpUntil([&] {
        return line() == std::vector<std::string>{
                             "No other copy of Claude Code was found on PATH or in its install folders."};
    })) << (line().empty() ? std::string() : line().front());
    const UIElement* error = FindByClass(programs, "inspector-notice-error");
    EXPECT_TRUE(!error || error->HasClass("hidden"))
        << "no error notice while the configured program passes";
    const auto errorShown = [&] {
        const UIElement* notice = FindByClass(programs, "inspector-notice-error");
        return notice && !notice->HasClass("hidden");
    };
    // A check that starts says nothing yet about the program: the note does not stay while it runs.
    // A change of the setup starts a check and no search.
    AiAssistantSettings::CheckSetupAgain();
    EXPECT_TRUE(page.PumpUntil([&] { return errorShown(); })) << "the note stayed while the new check runs";
    ASSERT_TRUE(page.PumpUntil([&] { return !errorShown() && !line().empty(); }));

    // The configured program goes; Check again searches while its check runs. The empty search
    // follows the check that ends, not the one before it.
    // The check's last program can still hold the file for a moment.
    ASSERT_TRUE(page.PumpUntil([&] {
        std::error_code error;
        std::filesystem::remove(PathFromUtf8(configured), error);
        return !error;
    }));
    Control<Button>(page, "SetupStepCheckAgain")->TriggerClick();
    const auto errorText = [&]() -> std::string {
        const UIElement* notice = FindByClass(programs, "inspector-notice-error");
        const auto* text = notice ? dynamic_cast<const Label*>(FindByClass(*notice, "inspector-notice-text")) : nullptr;
        return text && !notice->HasClass("hidden") ? text->GetText() : std::string();
    };
    EXPECT_TRUE(page.PumpUntil([&] {
        const std::vector<std::string> marks = StepMarks(steps);
        return !marks.empty() && marks[0] == "failed" && !errorText().empty();
    })) << "the list kept the note after the configured program failed";
    EXPECT_EQ(errorText(), "Claude Code was not found on PATH or in its install folders. Install Claude Code "
                           "from claude.com/claude-code, then click Find it again.");
}

// While Find it lists a program to use, the program step's fix points to the list, not to Find it.
TEST(AiAssistantPanelTests, WhileFindItListsAProgramToUseTheProgramStepsFixPointsToIt)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    const FakeHome home(preferences.Folder("find-it-fix-home"));
    home.InstallClaude();
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("find-it-fix"), home.Roots()))
        GTEST_SKIP() << "No device";
    const UIElement& steps = page.Element("AiSetupStepsHost");
    ASSERT_TRUE(page.PumpUntil([&] {
        const std::vector<std::string> marks = StepMarks(steps);
        return !marks.empty() && marks[0] == "failed";
    }));
    const auto fixes = [&] { return TextsWithClass(steps, "inspector-notice-text"); };
    ASSERT_FALSE(fixes().empty());
    EXPECT_TRUE(fixes().front().starts_with("Click Find it or Browse")) << fixes().front();

    Control<Button>(page, "AiSetupExecutableFindIt")->TriggerClick();
    const UIElement& programs = page.Element("AiSetupProgramsHost");
    ASSERT_TRUE(page.PumpUntil([&] { return !TextsWithClass(programs, "ai-setup-program-name").empty(); }));
    ASSERT_TRUE(page.PumpUntil([&] {
        return !fixes().empty() && fixes().front() == "Click Use beside a program above, or Browse... to pick one.";
    })) << (fixes().empty() ? std::string() : fixes().front());
}

// A refused row: its name is gray with its Use, and its fix line reads in the body color.
TEST(AiAssistantPanelTests, ARefusedProgramsRowGreysItsNameAndShowsItsFixOnALineOfItsOwn)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    const FakeHome home(preferences.Folder("find-it-refused-home"));
    home.InstallClaude("home/.local/bin", "version 2.1.100");
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("find-it-refused"), home.Roots()))
        GTEST_SKIP() << "No device";
    Control<Button>(page, "AiSetupExecutableFindIt")->TriggerClick();
    const UIElement& programs = page.Element("AiSetupProgramsHost");
    ASSERT_TRUE(page.PumpUntil([&] { return !TextsWithClass(programs, "ai-setup-program-fix").empty(); }));
    EXPECT_EQ(TextsWithClass(programs, "ai-setup-program-version"), std::vector<std::string>{"Claude Code 2.1.100"});
    EXPECT_EQ(TextsWithClass(programs, "ai-setup-program-fix"),
              std::vector<std::string>{"Older than 2.1.259. Run \"claude update\" in a terminal, then click Find it "
                                       "again."});
    // The same minimum as the line above the Setup block.
    const std::string minimum = std::to_string(ClaudeSessionProvider::kMinimumVersion[0]) + "." +
                                std::to_string(ClaudeSessionProvider::kMinimumVersion[1]) + "." +
                                std::to_string(ClaudeSessionProvider::kMinimumVersion[2]);
    EXPECT_NE(TextsWithClass(programs, "ai-setup-program-fix").front().find("Older than " + minimum + "."),
              std::string::npos);
    EXPECT_NE(std::string(AiAssistantSettings::ProviderChoiceOf(std::string(ClaudeSessionProvider::kId)).MethodNeeds)
                  .find("Needs Claude Code " + minimum + " or later"),
              std::string::npos);
    const UIElement* name = FindByClass(programs, "ai-setup-program-name");
    ASSERT_NE(name, nullptr);
    EXPECT_TRUE(name->HasClass("ai-setup-program-name-refused"));
    const auto* use = dynamic_cast<const Button*>(FindByClass(programs, "ai-setup-program-use"));
    ASSERT_NE(use, nullptr);
    EXPECT_FALSE(use->IsEnabled());
}

namespace
{
// Updates `watch` for `providerId` until it leaves Checking or kPumpTimeout passes.
AgentSetupWatch::State SettledState(AgentSetupWatch& watch, const std::string& providerId)
{
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    watch.Update(providerId);
    while (watch.GetState() == AgentSetupWatch::State::Checking && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(5ms);
        watch.Update(providerId);
    }
    return watch.GetState();
}
} // namespace

// The configured program's row reads "In use" in the place of Use, and the line asks nothing when
// that row is the only one to use. A click on Use changes the row at once.
TEST(AiAssistantPanelTests, TheConfiguredProgramsRowReadsInUseAndAUseClickChangesItAtOnce)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    AiAssistantSettings::SetNodeExecutable((LocalClaudeSession::TestDirectory() / "missing-node.exe").string());
    const FakeHome home(preferences.Folder("find-it-in-use-home"));
    const std::string program = home.InstallClaude();
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("find-it-in-use"), home.Roots()))
        GTEST_SKIP() << "No device";
    Control<Button>(page, "AiSetupExecutableFindIt")->TriggerClick();
    const UIElement& programs = page.Element("AiSetupProgramsHost");
    ASSERT_TRUE(page.PumpUntil([&] { return !TextsWithClass(programs, "ai-setup-program-name").empty(); }));
    auto* use = dynamic_cast<Button*>(const_cast<UIElement*>(FindByClass(programs, "ai-setup-program-use")));
    const UIElement* inUse = FindByClass(programs, "ai-setup-program-in-use");
    const UIElement* line = FindByClass(programs, "ai-setup-programs-line");
    ASSERT_TRUE(use && inUse && line);
    EXPECT_FALSE(use->HasClass("hidden"));
    EXPECT_TRUE(inUse->HasClass("hidden"));
    EXPECT_FALSE(line->HasClass("hidden"));

    use->TriggerClick();
    EXPECT_EQ(AiAssistantSettings::ClaudeExecutable(), program);
    EXPECT_TRUE(use->HasClass("hidden")) << "the row still offers Use after the click";
    EXPECT_FALSE(inUse->HasClass("hidden"));
    EXPECT_EQ(dynamic_cast<const Label*>(inUse)->GetText(), "In use");
    EXPECT_TRUE(line->HasClass("hidden")) << "the line asks for a Use that the list no longer offers";

    // A new search keeps the mark on the configured program.
    Control<Button>(page, "AiSetupExecutableFindIt")->TriggerClick();
    ASSERT_TRUE(page.PumpUntil([&] {
        const UIElement* mark = FindByClass(programs, "ai-setup-program-in-use");
        return mark && !mark->HasClass("hidden");
    }));
}

// A program path typed with the quotes of "Copy as path" marks the row of that program "In use",
// as a click on its Use does.
TEST(AiAssistantPanelTests, AQuotedProgramPathMarksItsRowInUse)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    AiAssistantSettings::SetNodeExecutable((LocalClaudeSession::TestDirectory() / "missing-node.exe").string());
    const FakeHome home(preferences.Folder("find-it-quoted-home"));
    const std::string program = home.InstallClaude();
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("find-it-quoted"), home.Roots()))
        GTEST_SKIP() << "No device";
    Control<Button>(page, "AiSetupExecutableFindIt")->TriggerClick();
    const UIElement& programs = page.Element("AiSetupProgramsHost");
    ASSERT_TRUE(page.PumpUntil([&] { return !TextsWithClass(programs, "ai-setup-program-name").empty(); }));
    const UIElement* use = FindByClass(programs, "ai-setup-program-use");
    const UIElement* inUse = FindByClass(programs, "ai-setup-program-in-use");
    auto* field = Control<TextField>(page, "AiSetupExecutableField");
    ASSERT_TRUE(use && inUse && field);
    ASSERT_TRUE(inUse->HasClass("hidden"));

    field->SetValueWithoutNotify("");
    page.Focus(*field);
    TypeInto(*field, "\"" + program + "\"");
    page.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(AiAssistantSettings::ClaudeExecutable(), program);
    EXPECT_FALSE(inUse->HasClass("hidden")) << "the path without its quotes is the row's program";
    EXPECT_TRUE(use->HasClass("hidden"));
}

namespace
{
// A file of the test's own that FakeAgentCli adds a line to each time it starts.
class StartMarker
{
public:
    explicit StartMarker(std::filesystem::path file)
        : m_File(std::move(file))
        , m_Variable("FAKE_AGENT_CLI_MARKER", PathToUtf8(m_File).c_str())
    {
        std::filesystem::remove(m_File);
    }
    ~StartMarker()
    {
        std::error_code error;
        std::filesystem::remove(m_File, error);
    }

    bool Started() const { return std::filesystem::exists(m_File); }

private:
    std::filesystem::path m_File;
    ScopedEnvironmentVariable m_Variable;
};

// Answers the Claude API's model list and counts the requests.
class CountingModelsServer
{
public:
    CountingModelsServer()
        : m_Server([this](LoopbackServer& server, SocketHandle client)
                   {
                       ++Requests;
                       SendModelList(server, client);
                   })
    {
    }

    std::string Url() { return m_Server.Url("/v1/models"); }

    std::atomic<int> Requests{0};

private:
    LoopbackServer m_Server;
};
} // namespace

// Opening the panel starts no program and sends no request. A program that is not there and a
// missing key show as Not ready at once; a program that is there and a saved key wait for a check.
TEST(AiAssistantPanelTests, OpeningThePanelStartsNoProgramAndSendsNoRequest)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    const StartMarker marker(preferences.Folder("marker") / "open-marker.txt");
    JobSystem::WorkStealingThreadPool pool{2};
    const std::string claude(ClaudeSessionProvider::kId);

    const std::string missing = (LocalClaudeSession::TestDirectory() / "missing-program.exe").string();
    AiAssistantSettings::SetClaudeExecutable(missing);
    {
        AgentSetupWatch watch(pool, {});
        ASSERT_EQ(SettledState(watch, claude), AgentSetupWatch::State::NotReady);
        EXPECT_EQ(watch.Problem(), "Claude Code is not at " + missing +
                                       ". Click Open settings to find it, or install Claude Code from claude.com/claude-code, "
                                       "then click Check setup.");
        EXPECT_EQ(watch.GetProblemKind(), AgentSetupWatch::ProblemKind::ProgramMissing);
        EXPECT_FALSE(watch.CheckSetupLeads()) << "the fix is in the settings, so Open settings leads";
    }

    AiAssistantSettings::SetClaudeExecutable(FakeAgentCliPath());
    {
        AgentSetupWatch watch(pool, {});
        EXPECT_EQ(SettledState(watch, claude), AgentSetupWatch::State::NotChecked);
    }
    // A bare name is looked up in the watch's PATH folders, never the process's PATH.
    AiAssistantSettings::SetClaudeExecutable("FakeAgentCli");
    {
        AgentSetupWatch watch(pool, {.PathFolders = {LocalClaudeSession::TestDirectory()}});
        EXPECT_EQ(SettledState(watch, claude), AgentSetupWatch::State::NotChecked);
    }
    {
        AgentSetupWatch watch(pool, {});
        EXPECT_EQ(SettledState(watch, claude), AgentSetupWatch::State::NotReady);
    }
    EXPECT_FALSE(marker.Started()) << "opening the panel started the program";

    CountingModelsServer models;
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), models.Url());
    const std::string api(ClaudeApiProvider::kId);
    {
        AgentSetupWatch watch(pool, {});
        ASSERT_EQ(SettledState(watch, api), AgentSetupWatch::State::NotReady);
        EXPECT_NE(watch.Problem().find("paste a key"), std::string::npos) << watch.Problem();
    }
    store.Data->Saved = "sk-test-not-a-real-key";
    {
        AgentSetupWatch watch(pool, {});
        EXPECT_EQ(SettledState(watch, api), AgentSetupWatch::State::NotChecked);
    }
    EXPECT_EQ(models.Requests.load(), 0) << "opening the panel sent the key";
}

// The notice's Check runs the whole check: the program starts, and a key is sent once.
TEST(AiAssistantPanelTests, TheNoticesCheckRunsTheWholeCheck)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    const StartMarker marker(preferences.Folder("marker") / "check-marker.txt");
    JobSystem::WorkStealingThreadPool pool{2};
    const std::string claude(ClaudeSessionProvider::kId);
    // The session state keeps one provider per program path for the process: another path remakes it,
    // so the fake program starts with no pass that an earlier test's check left.
    AiAssistantSettings::SetClaudeExecutable((LocalClaudeSession::TestDirectory() / "missing-program.exe").string());
    AgentSessionState::Get().Provider(claude);
    AiAssistantSettings::SetClaudeExecutable(FakeAgentCliPath());
    {
        AgentSetupWatch watch(pool, {});
        ASSERT_EQ(SettledState(watch, claude), AgentSetupWatch::State::NotChecked);
        watch.CheckNow();
        EXPECT_EQ(SettledState(watch, claude), AgentSetupWatch::State::Ready) << watch.Problem();
    }
    EXPECT_TRUE(marker.Started());

    CountingModelsServer models;
    FakeApiKeyStore store;
    store.Data->Saved = "sk-test-not-a-real-key";
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), models.Url());
    const std::string api(ClaudeApiProvider::kId);
    AgentSetupWatch watch(pool, {});
    ASSERT_EQ(SettledState(watch, api), AgentSetupWatch::State::NotChecked);
    watch.CheckNow();
    EXPECT_EQ(SettledState(watch, api), AgentSetupWatch::State::Ready) << watch.Problem();
    EXPECT_EQ(models.Requests.load(), 1);
}

// Only a login check that finds no login reads Signed out; a login check that fails otherwise reads
// Not ready, with the word before its finding. Both fixes run in a terminal, so Check setup leads.
TEST(AiAssistantPanelTests, OnlyALoginCheckThatFindsNoLoginReadsSignedOut)
{
    ScopedPreferencesRoot preferences;
    JobSystem::WorkStealingThreadPool pool{2};
    const std::string claude(ClaudeSessionProvider::kId);
    AiAssistantSettings::SetClaudeExecutable(FakeAgentCliPath());
    // The look settles first; an earlier test's check of the same program may have left a pass, which a
    // failed check drops.
    const auto checked = [&](AgentSetupWatch& watch) {
        SettledState(watch, claude);
        watch.CheckNow();
        EXPECT_EQ(SettledState(watch, claude), AgentSetupWatch::State::NotReady);
        return DescribeProviderState({.ProviderId = claude,
                                      .Setup = watch.GetState(),
                                      .Problem = watch.GetProblemKind(),
                                      .ProblemText = watch.Problem()});
    };
    {
        const ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "no-login-status");
        AgentSetupWatch watch(pool, {});
        const ProviderStateView view = checked(watch);
        EXPECT_EQ(watch.GetProblemKind(), AgentSetupWatch::ProblemKind::Other);
        EXPECT_EQ(view.StatusLine, "Claude (Subscription): Not ready");
        EXPECT_EQ(view.Sentence.rfind("Not ready: \"claude auth status\" printed no login status", 0), 0u)
            << view.Sentence;
        EXPECT_TRUE(watch.CheckSetupLeads()) << "the fix runs in a terminal, so Check setup comes next";
    }
    const ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "logged-out");
    AgentSetupWatch watch(pool, {});
    const ProviderStateView view = checked(watch);
    EXPECT_EQ(watch.GetProblemKind(), AgentSetupWatch::ProblemKind::SignedOut);
    EXPECT_EQ(view.StatusLine, "Claude (Subscription): Signed out");
    EXPECT_EQ(view.Sentence, "Signed out. Run \"claude auth login\" in a terminal, then click Check setup.");
    EXPECT_TRUE(watch.CheckSetupLeads());
}

// The first prompt runs the check the panel did not run at open; once it passed, the panel reads Ready.
TEST(AiAssistantPanelTests, TheFirstPromptRunsTheCheckAndThePanelThenReadsReady)
{
    ScopedPreferencesRoot preferences;
    const StartMarker marker(preferences.Folder("marker") / "prompt-marker.txt");
    const ScopedEnvironmentVariable mode("FAKE_AGENT_CLI_MODE", "args");
    JobSystem::WorkStealingThreadPool pool{2};
    const std::string claude(ClaudeSessionProvider::kId);
    // Another spelling of the program's path is another connection, whose check has not passed yet.
    const std::filesystem::path program = FakeAgentCliPath();
    AiAssistantSettings::SetClaudeExecutable((program.parent_path() / "." / program.filename()).string());
    AgentSetupWatch watch(pool, {});
    ASSERT_EQ(SettledState(watch, claude), AgentSetupWatch::State::NotChecked);
    ASSERT_FALSE(marker.Started());

    const std::shared_ptr<CliSessionProvider> session = AgentSessionState::Get().SessionProvider(claude);
    ASSERT_NE(session, nullptr);
    RecordingTurnEvents events;
    AgentTurnRequest request;
    request.UserText = "hello";
    session->RunTurn(request, events, CancelToken{});

    EXPECT_EQ(events.Result.Outcome, TurnOutcome::Succeeded) << events.Result.Error;
    EXPECT_TRUE(marker.Started());
    watch.Update(claude);
    EXPECT_EQ(watch.GetState(), AgentSetupWatch::State::Ready);
}

namespace
{
// The setup notice of a panel whose layout is a host with an InspectorNotice, as PromptPanel.uxml declares.
class SetupNoticeHarness
{
public:
    bool Attach()
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            return false;
        UIRegistration::RegisterBuiltInControls();
        m_Ui = std::make_unique<UIManager>(m_Device.get());
        m_Ui->SetRoot(std::make_unique<UIElement>());
        auto host = std::make_unique<UIElement>();
        host->AddClass("hidden");
        auto notice = std::make_unique<EditorUI::InspectorNotice>("", EditorUI::InspectorNotice::Kind::Warning);
        Notice = notice.get();
        host->AddChild(std::move(notice));
        Host = host.get();
        m_Ui->GetRootElement()->AddChild(std::move(host));
        return true;
    }

    std::string Text(std::string_view cls) const
    {
        const auto* label = dynamic_cast<const Label*>(FindByClass(*Host, cls));
        return label ? label->GetText() : std::string();
    }

    UIElement* Host = nullptr;
    EditorUI::InspectorNotice* Notice = nullptr;

private:
    std::unique_ptr<Rendering::IDevice> m_Device;
    std::unique_ptr<UIManager> m_Ui;
};

// The text of the button with class `cls` under `root`.
std::string ButtonText(const UIElement& root, std::string_view cls)
{
    const UIElement* button = FindByClass(root, cls);
    const auto* label = button ? dynamic_cast<const Label*>(FindByClass(*button, "button-text")) : nullptr;
    return label ? label->GetText() : std::string();
}
} // namespace

// A Not ready that arrives before the panel's layout binds shows once it binds, with Open settings
// and Check setup: the notice follows the state, not the moment the state changed.
TEST(AiAssistantPanelTests, ASetupProblemFoundBeforeTheLayoutBindsShowsWhenItBinds)
{
    SetupNoticeHarness harness;
    if (!harness.Attach())
        GTEST_SKIP() << "No device";
    int setUps = 0;
    int checks = 0;
    AgentSetupNotice notice([&setUps] { ++setUps; }, [&checks] { ++checks; });

    notice.Show(AgentSetupWatch::State::NotReady, "No program is at C:/missing/claude.exe.", false);
    notice.Bind(*harness.Host, *harness.Notice);

    EXPECT_FALSE(harness.Host->HasClass("hidden"));
    EXPECT_EQ(harness.Text("inspector-notice-text"), "No program is at C:/missing/claude.exe.");
    EXPECT_EQ(ButtonText(*harness.Host, "inspector-notice-action"), "Open settings");
    EXPECT_EQ(ButtonText(*harness.Host, "inspector-notice-second-action"), "Check setup");
}

// After the layout binds, each state shows as it comes, and showing it again changes nothing.
TEST(AiAssistantPanelTests, TheSetupNoticeFollowsEachStateAfterTheLayoutBinds)
{
    SetupNoticeHarness harness;
    if (!harness.Attach())
        GTEST_SKIP() << "No device";
    AgentSetupNotice notice([] {}, [] {});
    notice.Bind(*harness.Host, *harness.Notice);
    EXPECT_TRUE(harness.Host->HasClass("hidden")) << "Checking shows no notice";

    notice.Show(AgentSetupWatch::State::NotReady, "Signed out.", true);
    notice.Show(AgentSetupWatch::State::NotReady, "Signed out.", true);
    EXPECT_FALSE(harness.Host->HasClass("hidden"));
    EXPECT_EQ(harness.Text("inspector-notice-text"), "Signed out.");

    notice.Show(AgentSetupWatch::State::NotChecked, "", false);
    EXPECT_TRUE(harness.Host->HasClass("hidden"));
}

// A login the user fixes in a terminal leads with Check setup; a missing program leads with Open settings.
TEST(AiAssistantPanelTests, TheSetupNoticeLeadsWithCheckSetupForALoginAndWithOpenSettingsOtherwise)
{
    SetupNoticeHarness harness;
    if (!harness.Attach())
        GTEST_SKIP() << "No device";
    AgentSetupNotice notice([] {}, [] {});
    notice.Bind(*harness.Host, *harness.Notice);

    notice.Show(AgentSetupWatch::State::NotReady, "Signed out.", true);
    EXPECT_EQ(ButtonText(*harness.Host, "inspector-notice-action"), "Check setup");
    EXPECT_EQ(ButtonText(*harness.Host, "inspector-notice-second-action"), "Open settings");

    notice.Show(AgentSetupWatch::State::NotReady, "Claude Code is not at C:/missing/claude.exe.", false);
    EXPECT_EQ(ButtonText(*harness.Host, "inspector-notice-action"), "Open settings");
    EXPECT_EQ(ButtonText(*harness.Host, "inspector-notice-second-action"), "Check setup");
}

// A layout that no longer binds leaves the notice unbound: a state change touches no element, and
// the next bind shows the state kept.
TEST(AiAssistantPanelTests, AnUnboundSetupNoticeTouchesNoElementAndTheNextBindShowsItsState)
{
    SetupNoticeHarness harness;
    if (!harness.Attach())
        GTEST_SKIP() << "No device";
    AgentSetupNotice notice([] {}, [] {});
    notice.Bind(*harness.Host, *harness.Notice);
    notice.Unbind();

    notice.Show(AgentSetupWatch::State::NotReady, "Signed out.", true);
    EXPECT_TRUE(harness.Host->HasClass("hidden")) << "an unbound notice changed the old layout";
    EXPECT_EQ(harness.Text("inspector-notice-text"), "");

    notice.Bind(*harness.Host, *harness.Notice);
    EXPECT_FALSE(harness.Host->HasClass("hidden"));
    EXPECT_EQ(harness.Text("inspector-notice-text"), "Signed out.");
    EXPECT_EQ(ButtonText(*harness.Host, "inspector-notice-action"), "Check setup");
}

namespace
{
// The text input inside `field`: the element a TextField types into.
const UIElement* InputOf(UIElement& field)
{
    if (field.GetAsTextInput())
        return &field;
    for (const auto& child : field.GetChildren())
        if (const UIElement* input = InputOf(*child))
            return input;
    return nullptr;
}

// The rules the editor's theme gives the program row (theme/settings.css, panels/SettingsPanel.css),
// which the suite does not stage, as one sheet on the page's parent. The buttons take the widths of the
// editor's UI tree.
constexpr const char* kSettingsRowStandIn = R"(
.settings-row { display: flex; flex-direction: row; align-items: center; column-gap: 8px; }
.settings-row-label { flex-grow: 0; flex-shrink: 0; flex-basis: 37%; width: 37%; padding-top: 4px; padding-bottom: 4px; }
.settings-row-field { flex-grow: 0; flex-shrink: 0; min-width: 150px; height: 26px; border: 1px solid transparent; }
)";
constexpr float kFindItWidth = 50.0f;
constexpr float kBrowseWidth = 67.0f;
constexpr float kRounding = 0.5f;

// The program row of a Claude (Subscription) page with the theme's stand-in rules.
struct ProgramRow
{
    TextField* Field = nullptr;
    Label* RowLabel = nullptr;
    Button* FindIt = nullptr;
    Button* Browse = nullptr;

    bool Bind(SetupPageHarness& page)
    {
        Field = Control<TextField>(page, "AiSetupExecutableField");
        RowLabel = Control<Label>(page, "AiSetupExecutableLabel");
        FindIt = Control<Button>(page, "AiSetupExecutableFindIt");
        Browse = Control<Button>(page, "AiSetupExecutableBrowse");
        if (!Field || !RowLabel || !FindIt || !Browse || !page.AddAncestorSheet(kSettingsRowStandIn))
            return false;
        FindIt->Style().Set(Style::Width, StyleLength::Px(kFindItWidth)).Set(Style::FlexShrink, 0.0f);
        Browse->Style().Set(Style::Width, StyleLength::Px(kBrowseWidth)).Set(Style::FlexShrink, 0.0f);
        return true;
    }
};
} // namespace

// The program row keeps a readable field at every page width: at about 280 px Find it and Browse...
// go to a line under the field, at a wide page they sit beside it; no button covers the field, and the
// field's text box lies inside the field. On one line the field fills the room the buttons leave.
TEST(AiAssistantPanelTests, TheProgramRowKeepsItsFieldReadableAtANarrowAndAWidePage)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("program-row")))
        GTEST_SKIP() << "No device";
    ProgramRow row;
    ASSERT_TRUE(row.Bind(page));
    row.Field->SetValue("C:/A folder with a long name/Another folder/claude.exe");
    constexpr float kMinimumFieldWidth = 120.0f;
    float lastWidth = 0.0f;
    for (const float width : {280.0f, 900.0f, 1200.0f})
    {
        page.SetWidth(width);
        const Mathematics::Rect fieldRect = row.Field->GetWindowRect();
        const Mathematics::Rect findRect = row.FindIt->GetWindowRect();
        const Mathematics::Rect browseRect = row.Browse->GetWindowRect();
        EXPECT_GE(fieldRect.Width, kMinimumFieldWidth) << "at " << width << " px";
        EXPECT_FALSE(fieldRect.Overlaps(findRect)) << "at " << width << " px";
        EXPECT_FALSE(fieldRect.Overlaps(browseRect)) << "at " << width << " px";
        const UIElement* input = InputOf(*row.Field);
        ASSERT_NE(input, nullptr);
        const Mathematics::Rect inputRect = input->GetWindowRect();
        EXPECT_GE(inputRect.X + kRounding, fieldRect.X) << "at " << width << " px";
        EXPECT_LE(inputRect.Right(), fieldRect.Right() + kRounding) << "at " << width << " px";
        const bool buttonsBelow = findRect.Y >= fieldRect.Bottom();
        constexpr float kOneLineWidth = 400.0f;
        EXPECT_EQ(buttonsBelow, width < kOneLineWidth)
            << "at " << width << " px: the field is " << fieldRect.Width << " px wide at " << fieldRect.X << ","
            << fieldRect.Y << ", Find it at " << findRect.X << "," << findRect.Y;
        if (buttonsBelow)
            continue;
        // The column's own gap: the theme's spacing token, which the suite does not stage, sets it.
        const UIElement& column = *row.Field->GetParent();
        const Mathematics::Rect columnRect = column.GetWindowRect();
        const float columnGap = column.GetResolvedStyle().Layout.ColumnGap;
        EXPECT_NEAR(fieldRect.Right() + columnGap, findRect.X, kRounding) << "at " << width << " px";
        EXPECT_NEAR(browseRect.Right(), columnRect.Right(), kRounding) << "at " << width << " px";
        EXPECT_GT(fieldRect.Width, lastWidth) << "the field grows with the page at " << width << " px";
        lastWidth = fieldRect.Width;
    }
}

// At a narrow page the row's label wraps; its first line starts at the top of the field, not halfway down.
TEST(AiAssistantPanelTests, TheProgramRowsLabelStartsAtTheTopOfTheField)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("program-row-label")))
        GTEST_SKIP() << "No device";
    ProgramRow row;
    ASSERT_TRUE(row.Bind(page));
    page.SetWidth(280.0f);
    EXPECT_NEAR(row.RowLabel->GetWindowRect().Y, row.Field->GetWindowRect().Y, kRounding);
}

// The program field keeps room after its last letter, and its tooltip gives the whole path.
TEST(AiAssistantPanelTests, TheProgramFieldKeepsARightPaddingAndShowsItsPathAsATooltip)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider(std::string(ClaudeSessionProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("program-field-padding")))
        GTEST_SKIP() << "No device";
    ProgramRow row;
    ASSERT_TRUE(row.Bind(page));
    page.SetWidth(900.0f);
    const UIElement* input = InputOf(*row.Field);
    ASSERT_NE(input, nullptr);
    constexpr float kRightPadding = 4.0f;
    EXPECT_LE(input->GetWindowRect().Right(), row.Field->GetWindowRect().Right() - kRightPadding + kRounding);
    EXPECT_EQ(row.Field->GetTooltip(), row.Field->GetValue());
    EXPECT_FALSE(row.Field->GetValue().empty());
}

namespace
{
// The panel's size for the provider button and its menu.
constexpr float kMenuPanelWidthPx = 480.0f;
constexpr int kMenuPanelHeightPx = 520;

/// A Claude Code executable spelled with `dots` extra "." folders: another spelling of the fake's
/// path is another provider, whose check has not passed yet in this run.
std::string FreshFakeClaudePath(int dots)
{
    std::filesystem::path path = std::filesystem::path(FakeAgentCliPath()).parent_path();
    for (int dot = 0; dot < dots; ++dot)
        path /= ".";
    return (path / std::filesystem::path(FakeAgentCliPath()).filename()).string();
}

/// Where the harness puts its panel: by default the panel is the whole window; a narrow panel sits at
/// the window's right edge, with the button squeezed to its minimum at the panel's right end.
struct MenuLayout
{
    float WindowWidthPx = kMenuPanelWidthPx;
    float PanelWidthPx = kMenuPanelWidthPx;
    float ButtonMinimumPx = 0.0f;
};

/// The provider button and its menu in a panel-sized root, built from the staged ai-assistant
/// package, as the AI Assistant panel holds them; the menu's Check setup counts its clicks.
class ProviderMenuHarness
{
public:
    /// The UI goes before the device; the workspace root is set back before the test's folder goes.
    ~ProviderMenuHarness()
    {
        m_Ui.reset();
        if (!m_PreviousRoot.empty())
            EngineCore::GetInstance().SetWorkspaceRoot(m_PreviousRoot);
    }

    /// False without a device. A menu that does not build from the staged package fails the test.
    bool Attach(const std::filesystem::path& root, const MenuLayout& layout = {})
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            return false;
        UIRegistration::RegisterBuiltInControls();
        std::filesystem::create_directories(root);
        m_PreviousRoot = EngineCore::GetInstance().GetWorkspaceRoot();
        EngineCore::GetInstance().SetWorkspaceRoot(root);
        ResolvedPackage package;
        package.Alias = "ai-assistant";
        package.Priority = kPackageMountPriorityBase;
        package.SourceKind = PackageSourceKind::Engine;
        package.RootDir = LocalClaudeSession::TestDirectory() / "AiAssistantPanelFixtures" / "ai-assistant";
        package.AssetsDir = package.RootDir;
        // The editor's assets staged beside the suite: the state dots' sheet.
        AssetSourceDesc editor;
        editor.Alias = "editor";
        editor.Root = LocalClaudeSession::TestDirectory() / "Assets";
        if (!m_Assets.Initialize(root, &m_ReadQueue) ||
            !m_Assets.RegisterSource(MakeEnginePackageMount(package, root / "host-cache")) ||
            !m_Assets.RegisterSource(editor))
        {
            ADD_FAILURE() << "the staged ai-assistant package or the editor's staged assets did not mount";
            return false;
        }
        m_Ui = std::make_unique<UIManager>(m_Device.get(), &m_Assets);
        m_Ui->SetLayoutSizeOverride(static_cast<int>(layout.WindowWidthPx), kMenuPanelHeightPx);
        auto window = std::make_unique<UIElement>();
        window->Style()
            .Set(Style::Width, StyleLength::Px(layout.WindowWidthPx))
            .Set(Style::Height, StyleLength::Px(static_cast<float>(kMenuPanelHeightPx)))
            .Set(Style::Display, DisplayMode::Flex)
            .Set(Style::FlexDir, FlexDirection::Row);
        UIElement* panel = window.get();
        if (layout.WindowWidthPx > layout.PanelWidthPx)
        {
            auto spacer = std::make_unique<UIElement>();
            spacer->Style()
                .Set(Style::Width, StyleLength::Px(layout.WindowWidthPx - layout.PanelWidthPx))
                .Set(Style::FlexShrink, 0.0f);
            window->AddChild(std::move(spacer));
            auto narrow = std::make_unique<UIElement>();
            narrow->Style()
                .Set(Style::Width, StyleLength::Px(layout.PanelWidthPx))
                .Set(Style::Height, StyleLength::Px(static_cast<float>(kMenuPanelHeightPx)))
                .Set(Style::FlexShrink, 0.0f)
                .Set(Style::Display, DisplayMode::Flex)
                .Set(Style::FlexDir, FlexDirection::Row)
                .Set(Style::AlignItems, AlignItems::FlexEnd);
            panel = narrow.get();
            window->AddChild(std::move(narrow));
        }
        if (layout.ButtonMinimumPx > 0.0f)
        {
            // The rest of the prompt bar keeps its width, so the button shrinks to its minimum.
            auto bar = std::make_unique<UIElement>();
            bar->Style()
                .Set(Style::Width, StyleLength::Px(layout.PanelWidthPx - layout.ButtonMinimumPx))
                .Set(Style::FlexShrink, 0.0f);
            panel->AddChild(std::move(bar));
        }
        m_Ui->SetRoot(std::move(window));
        // The editor's core sheet hides `.hidden` over a control's own display; the theme sizes the
        // dropdown caret and draws it (widgets.css).
        auto hidden = std::make_shared<Stylesheet>();
        if (!UIParsing::CSSParser::ParseStylesFromString(
                ".hidden.hidden { display: none; }\n"
                ".dropdown-chevron { width: 8px; height: 8px; min-width: 8px; min-height: 8px;"
                " background-image: url(\"editor:Icons/dropdownsmall.svg\"); opacity: 0.55; }\n",
                *hidden))
            return false;
        m_Ui->AddStylesheet(hidden);
        auto button = std::make_unique<ProviderButton>();
        Button = button.get();
        if (layout.ButtonMinimumPx > 0.0f)
            Button->Style()
                .Set(Style::MinWidth, StyleLength::Px(layout.ButtonMinimumPx))
                .Set(Style::FlexShrink, 4.0f);
        panel->AddChild(std::move(button));
        auto menu = std::make_unique<ProviderMenu>(*Button, m_Pool, CliSessionProvider::SearchRoots{},
                                                   [this] { ++Checks; });
        Menu = menu.get();
        panel->AddChild(std::move(menu));
        Button->SetOnClick([this](UIEvent&) { Menu->Open(); });
        if (!Menu->Build(*m_Ui))
        {
            ADD_FAILURE() << "The provider menu did not build from the staged ai-assistant package; the log names the asset";
            return false;
        }
        Settle();
        return true;
    }

    /// Shows `input`'s state on the button and the menu, as the panel does when it changes.
    void Show(const ProviderStateInput& input)
    {
        const ProviderStateView state = DescribeProviderState(input);
        Button->Show(input.ProviderId, state);
        Menu->ShowState(std::string(input.ProviderId), state);
    }

    /// A few frames of the panel: the UI, then the button and the menu.
    void Settle()
    {
        for (int frame = 0; frame < 4; ++frame)
        {
            m_Ui->Update(0.016f, /*interactive=*/false);
            Button->Update();
            Menu->Update();
        }
    }

    template <typename Predicate>
    bool PumpUntil(Predicate done)
    {
        const auto deadline = std::chrono::steady_clock::now() + kPumpTimeout;
        while (!done() && std::chrono::steady_clock::now() < deadline)
        {
            Settle();
            std::this_thread::sleep_for(1ms);
        }
        return done();
    }

    void Focus(UIElement& element) { m_Ui->FocusElement(&element); }
    /// A left click at the middle of `element`, through the UI manager as the pointer gives it.
    void Click(const UIElement& element)
    {
        m_Ui->OnMouseMove(element.GetLayoutX() + element.GetLayoutWidth() * 0.5f,
                          element.GetLayoutY() + element.GetLayoutHeight() * 0.5f);
        m_Ui->OnMouseButton(0, true);
        m_Ui->OnMouseButton(0, false);
        Settle();
    }
    void PressKey(int key)
    {
        m_Ui->OnKey(key, Input::kKeyActionPress, 0);
        m_Ui->OnKey(key, Input::kKeyActionRelease, 0);
        Settle();
    }
    UIElement* Focused() const
    {
        const std::string& id = m_Ui->GetFocusedElementId();
        return id.empty() ? nullptr : m_Ui->GetRootElement()->FindById(HashStringId(id));
    }

    /// The width `label` needs for its whole text, in its own face.
    float TextWidth(const Label& label) const { return m_Ui->MeasureTextWidth(label, label.GetText()); }

    /// The state word of each provider row, in ProviderChoices() order.
    std::vector<std::string> Words() const { return TextsWithClass(*Menu, "provider-menu-row-word"); }

    ProviderButton* Button = nullptr;
    ProviderMenu* Menu = nullptr;
    int Checks = 0;

private:
    std::unique_ptr<Rendering::IDevice> m_Device;
    JobSystem::WorkStealingThreadPool m_Pool{2};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    AssetManager m_Assets;
    std::unique_ptr<UIManager> m_Ui;
    std::filesystem::path m_PreviousRoot;
};

ProviderStateView StateOf(std::string_view providerId, AgentSetupWatch::State setup,
                          AgentSetupWatch::ProblemKind problem = AgentSetupWatch::ProblemKind::None,
                          std::string_view problemText = {}, std::string_view refusal = {}, bool checking = false)
{
    return DescribeProviderState({.ProviderId = providerId,
                                  .Setup = setup,
                                  .Problem = problem,
                                  .ProblemText = problemText,
                                  .ActingRefusal = refusal,
                                  .ActingCheckRunning = checking});
}
} // namespace

// Each state of a provider reads as a dot and in words: the menu row's word and the tooltip's
// sentence, with the finding and its fix when something failed.
TEST(AiAssistantPanelTests, TheProviderButtonReadsEachState)
{
    using Dot = EditorUI::StatusDot::State;
    using State = AgentSetupWatch::State;
    using Kind = AgentSetupWatch::ProblemKind;
    const std::string claude(ClaudeSessionProvider::kId);
    const std::string api(ClaudeApiProvider::kId);

    ProviderStateView view = StateOf(claude, State::NotChecked);
    EXPECT_EQ(view.Dot, Dot::Idle);
    EXPECT_EQ(view.Word, "Not checked");
    EXPECT_EQ(view.Sentence,
              "Not checked yet: the program and its login are checked at the first prompt, or by Check setup.");
    EXPECT_EQ(StateOf(api, State::NotChecked).Sentence,
              "Not checked yet: the key is checked at the first prompt, or by Check setup.");

    for (const ProviderStateView& checking : {StateOf(claude, State::Checking),
                                              StateOf(claude, State::NotChecked, Kind::None, {}, {}, true)})
    {
        EXPECT_EQ(checking.Dot, Dot::Running);
        EXPECT_EQ(checking.Word, "Checking setup...");
        EXPECT_EQ(checking.Sentence, "Checking the setup...");
    }

    view = StateOf(claude, State::Ready);
    EXPECT_EQ(view.Dot, Dot::Ready);
    EXPECT_EQ(view.Word, "Ready");
    EXPECT_EQ(view.Sentence, "Ready.");

    view = StateOf(claude, State::Ready, Kind::None, {}, "Install Node.js 20 or later.");
    EXPECT_EQ(view.Dot, Dot::Warning) << "a tools refusal limits a ready provider";
    EXPECT_EQ(view.Word, "Ready, limited");
    EXPECT_EQ(view.Sentence, "Ready, limited: conversation only. Install Node.js 20 or later.");
    view = StateOf(api, State::ReadyLimited);
    EXPECT_EQ(view.Dot, Dot::Warning);
    EXPECT_EQ(view.Sentence,
              "Ready, limited: the key could not be checked. Check the network, then click Check setup.");

    // The word leads the sentence only where the finding does not name the state already.
    struct Failure
    {
        Kind ProblemKind;
        const char* Word;
        const char* Problem;
        const char* Sentence;
    };
    const Failure failures[] = {
        {Kind::ProgramMissing, "Not installed", "No claude program is on PATH. Install it.",
         "Not installed: No claude program is on PATH. Install it."},
        {Kind::SignedOut, "Signed out", "Signed out. Run \"claude auth login\" in a terminal.",
         "Signed out. Run \"claude auth login\" in a terminal."},
        {Kind::KeyMissing, "No key", "No Claude API key is saved. Paste a key.", "No Claude API key is saved. Paste a key."},
        {Kind::Other, "Not ready", "Claude Code 1.0 is too old. Update it.", "Not ready: Claude Code 1.0 is too old. Update it."}};
    for (const Failure& failure : failures)
    {
        view = StateOf(claude, State::NotReady, failure.ProblemKind, failure.Problem);
        EXPECT_EQ(view.Dot, Dot::Failed) << failure.Word;
        EXPECT_EQ(view.Word, failure.Word);
        EXPECT_EQ(view.Sentence, failure.Sentence);
        EXPECT_EQ(view.StatusLine, "Claude (Subscription): " + std::string(failure.Word)) << "one word for one state";
    }
}

// A program path that names a command script is there but refused: the panel reads "Not ready", not
// "Not installed".
TEST(AiAssistantPanelTests, ACommandScriptReadsNotReadyNotNotInstalled)
{
#if !defined(_WIN32)
    GTEST_SKIP() << "Only Windows runs no command script";
#else
    ScopedPreferencesRoot preferences;
    const std::filesystem::path script = preferences.Folder("command-script") / "claude.cmd";
    std::ofstream(script) << "@echo off\n";
    AiAssistantSettings::SetClaudeExecutable(script.string());
    JobSystem::WorkStealingThreadPool pool{2};
    AgentSetupWatch watch(pool, {});
    const std::string claude(ClaudeSessionProvider::kId);
    ASSERT_EQ(SettledState(watch, claude), AgentSetupWatch::State::NotReady);
    EXPECT_EQ(watch.GetProblemKind(), AgentSetupWatch::ProblemKind::Other);
    const ProviderStateView view = DescribeProviderState(
        {.ProviderId = claude, .Setup = watch.GetState(), .Problem = watch.GetProblemKind(), .ProblemText = watch.Problem()});
    EXPECT_EQ(view.StatusLine, "Claude (Subscription): Not ready");
    EXPECT_EQ(view.Sentence.rfind("Not ready: " + script.string() + " is a command script", 0), 0u) << view.Sentence;
#endif
}

// Before the first message the status line names the provider and its state in the page's words.
TEST(AiAssistantPanelTests, TheStatusLineNamesTheProvider)
{
    const std::string claude(ClaudeSessionProvider::kId);
    EXPECT_EQ(StateOf(claude, AgentSetupWatch::State::NotChecked).StatusLine, "Claude (Subscription): Not checked");
    EXPECT_EQ(StateOf(claude, AgentSetupWatch::State::Checking).StatusLine, "Claude (Subscription): Checking setup...");
    EXPECT_EQ(StateOf(std::string(ClaudeApiProvider::kId), AgentSetupWatch::State::Ready).StatusLine,
              "Claude (API key): Ready");
    EXPECT_EQ(StateOf(claude, AgentSetupWatch::State::Ready, AgentSetupWatch::ProblemKind::None, {}, "No Node.js.")
                  .StatusLine,
              "Claude (Subscription): Ready, limited");
    EXPECT_EQ(StateOf(std::string(CodexSessionProvider::kId), AgentSetupWatch::State::NotReady,
                      AgentSetupWatch::ProblemKind::ProgramMissing, "Codex is not at C:/missing/codex.exe.")
                  .StatusLine,
              "Codex (Subscription): Not installed");
}

// The provider button is as wide as its widest text over every provider, so a switch never moves
// the row; narrower, it drops "(latest)", then the sign-in method, then the effort, then the model.
TEST(AiAssistantPanelTests, TheProviderButtonDropsLatestThenTheMethodThenTheEffort)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("button")))
        GTEST_SKIP() << "No device";
    const std::string claude(ClaudeSessionProvider::kId);
    const std::vector<std::string> ladder = ProviderButtonTexts(claude);
    ASSERT_EQ(ladder, (std::vector<std::string>{"Claude (Subscription) · Opus (latest) · High",
                                                "Claude (Subscription) · Opus · High", "Claude · Opus · High",
                                                "Claude · Opus", "Claude"}));
    harness.Show({.ProviderId = claude, .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    ProviderButton& button = *harness.Button;

    float widest = 0.0f;
    for (const std::string& text : ProviderButtonWidthTexts())
        widest = std::max(widest, button.WidthForText(text));
    ASSERT_GT(widest, 0.0f) << "the button's text is measured once laid out";
    const auto width = button.Style().Get(Style::Width);
    ASSERT_TRUE(width && width->IsPx());
    const UIElement* dotElement = FindWithClass(button, "provider-button-dot");
    ASSERT_NE(dotElement, nullptr);
    const auto& dotLayout = dotElement->GetResolvedStyle().Layout;
    ASSERT_TRUE(dotLayout.Width.IsPx()) << "StatusDot.css is staged beside the suite";
    EXPECT_GE(width->Value, widest + dotLayout.Width.Value + dotLayout.Margin.Left + dotLayout.Margin.Right)
        << "the widest text and the dot";
    EXPECT_EQ(button.GetText(), ladder.front())
        << "laid out " << button.GetLayoutWidth() << " px of " << width->Value << " px";
    EXPECT_TRUE(button.GetTooltip().starts_with(ladder.front() + "\nNot checked yet")) << button.GetTooltip();

    // The dot and the rounding up, on top of a text's own width.
    const float dot = width->Value - widest;
    for (size_t step = 1; step < ladder.size(); ++step)
    {
        button.Style().Set(Style::Width, StyleLength::Px(std::ceil(button.WidthForText(ladder[step]) + dot)));
        harness.Settle();
        EXPECT_EQ(button.GetText(), ladder[step]) << "step " << step;
    }
    EXPECT_TRUE(button.GetTooltip().starts_with(ladder.front() + "\n")) << "the tooltip keeps the whole choice";

    button.Style().Reset(Style::Width);
    harness.Show({.ProviderId = std::string(CodexSessionProvider::kId), .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    const auto codexWidth = button.Style().Get(Style::Width);
    ASSERT_TRUE(codexWidth && codexWidth->IsPx());
    EXPECT_FLOAT_EQ(codexWidth->Value, width->Value) << "another provider keeps the width";
    EXPECT_EQ(button.GetText(), "Codex (Subscription)");
    EXPECT_TRUE(button.GetTooltip().starts_with("Codex (Subscription) · Codex's own model, set in its config.toml\n"))
        << button.GetTooltip();
}

// The menu offers the chosen provider's models and its effort levels as slider stops, stores each
// change at once, and the button reads it; a choice made on the settings page reaches it; Codex
// takes its model as text.
TEST(AiAssistantPanelTests, TheProviderMenuStoresEachChoiceAndTheButtonReadsIt)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("menu")))
        GTEST_SKIP() << "No device";
    const std::string session(ClaudeSessionProvider::kId);
    harness.Show({.ProviderId = session, .Setup = AgentSetupWatch::State::NotChecked});
    harness.Button->TriggerClick();
    harness.Settle();
    ASSERT_TRUE(harness.Menu->IsPopupOpen());
    auto* models = dynamic_cast<Dropdown*>(harness.Menu->FindById("ProviderMenuModel"_sid));
    auto* effort = dynamic_cast<Slider*>(harness.Menu->FindById("ProviderMenuEffortSlider"_sid));
    UIElement* effortRow = harness.Menu->FindById("ProviderMenuEffortRow"_sid);
    auto* codexModel = dynamic_cast<TextField*>(harness.Menu->FindById("ProviderMenuCodexModel"_sid));
    ASSERT_TRUE(models && effort && effortRow && codexModel);
    EXPECT_EQ(models->GetSelectedLabel(), "Opus (latest)");

    for (const AiAssistantSettings::Choice& choice : AiAssistantSettings::ModelChoices(session))
    {
        models->SetSelectedValue(std::string(choice.Id));
        EXPECT_EQ(AiAssistantSettings::Model(session), choice.Id);
        EXPECT_EQ(models->GetSelectedLabel(), choice.Label);
    }
    EXPECT_EQ(effort->GetMax(), 4.0f) << "one stop per level: low, medium, high, xhigh, max";
    EXPECT_EQ(effort->GetValue(), 2.0f);
    effort->SetValue(4.0f);
    EXPECT_EQ(AiAssistantSettings::Effort(session), "max");
    harness.Show({.ProviderId = session, .Setup = AgentSetupWatch::State::NotChecked});
    EXPECT_EQ(harness.Button->GetTooltip().substr(0, harness.Button->GetTooltip().find('\n')),
              "Claude (Subscription) · Haiku (latest) · Max");
    EXPECT_TRUE(harness.Menu->IsPopupOpen()) << "a choice keeps the menu open";

    AiAssistantSettings::SetAnsweredModel(session, "haiku", "claude-haiku-5-5");
    AiAssistantSettings::SetEffort(session, "xhigh");
    harness.Settle();
    EXPECT_EQ(models->GetSelectedLabel(), "Haiku 5.5") << "the version that answered";
    EXPECT_EQ(effort->GetValue(), 3.0f) << "the settings page's effort";

    harness.Show({.ProviderId = std::string(ClaudeApiProvider::kId), .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    EXPECT_TRUE(effortRow->HasClass("hidden")) << "Claude (API key) has no effort levels";

    const std::string codex(CodexSessionProvider::kId);
    harness.Show({.ProviderId = codex, .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    EXPECT_TRUE(models->HasClass("hidden"));
    EXPECT_FALSE(codexModel->HasClass("hidden")) << "Codex names its models as text";
    harness.Focus(*codexModel);
    TypeInto(*codexModel, "gpt-5");
    harness.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(AiAssistantSettings::Model(codex), "gpt-5");
}

// The Codex model typed in the menu is stored without the spaces around it, and a long model text
// does not widen the button: the button's label cuts it.
TEST(AiAssistantPanelTests, TheCodexModelIsTrimmedAndALongOneDoesNotWidenTheButton)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("codex-model")))
        GTEST_SKIP() << "No device";
    const std::string codex(CodexSessionProvider::kId);
    harness.Show({.ProviderId = codex, .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    const auto rest = harness.Button->Style().Get(Style::Width);
    ASSERT_TRUE(rest && rest->IsPx());
    harness.Button->TriggerClick();
    harness.Settle();
    auto* field = dynamic_cast<TextField*>(harness.Menu->FindById("ProviderMenuCodexModel"_sid));
    ASSERT_NE(field, nullptr);
    harness.Focus(*field);
    TypeInto(*field, "  gpt-5  ");
    harness.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(AiAssistantSettings::Model(codex), "gpt-5");

    AiAssistantSettings::SetModel(codex, std::string(400, 'm'));
    harness.Show({.ProviderId = codex, .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    const auto width = harness.Button->Style().Get(Style::Width);
    ASSERT_TRUE(width && width->IsPx());
    EXPECT_FLOAT_EQ(width->Value, rest->Value) << "a long Codex model widened the button";
}

// Opening the panel and the provider menu, choosing each provider and changing the setup start
// no program and send no request: the tools check and the setup checks wait for Check setup or a
// prompt; the menu's looks only look for a file.
TEST(AiAssistantPanelTests, OpeningThePanelAndTheProviderMenuStartsNoProgramAndSendsNoRequest)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    const StartMarker marker(preferences.Folder("marker") / "menu-marker.txt");
    // The tools are available, so a tools check would start the Node executable: the fake.
    const ScopedEditorTools tools;
    AiAssistantSettings::SetClaudeExecutable(FreshFakeClaudePath(3));
    AiAssistantSettings::SetNodeExecutable(FakeAgentCliPath());
    AiAssistantSettings::SetCodexExecutable((LocalClaudeSession::TestDirectory() / "missing-codex.exe").string());
    CountingModelsServer models;
    FakeApiKeyStore store;
    store.Data->Saved = "sk-test-not-a-real-key";
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), models.Url());
    JobSystem::WorkStealingThreadPool pool{2};

    AgentConversationController controller = LocalClaudeSession::MakeController();
    AgentSetupWatch watch(pool, {});
    for (const AiAssistantSettings::ProviderChoice& choice : AiAssistantSettings::ProviderChoices())
    {
        const std::string id(choice.Id);
        controller.SetProvider(id);
        SettledState(watch, id);
        controller.Update();
        EXPECT_FALSE(controller.ActingCheckRunning()) << "choosing " << id << " started the tools check";
        // The menu's looks at the providers that are not chosen.
        for (const AiAssistantSettings::ProviderChoice& other : AiAssistantSettings::ProviderChoices())
            if (other.Id != choice.Id && AgentSessionState::Get().SessionProvider(other.Id))
            {
                AgentSetupWatch look(pool, {});
                SettledState(look, std::string(other.Id));
            }
    }
    // A changed setup drops the last answer and checks nothing.
    AiAssistantSettings::SetNodeExecutable(FreshFakeClaudePath(1));
    controller.Update();
    SettledState(watch, std::string(CodexSessionProvider::kId));
    EXPECT_FALSE(controller.ActingCheckRunning());

    EXPECT_FALSE(marker.Started()) << "opening the panel or the menu started a program";
    EXPECT_EQ(models.Requests.load(), 0) << "opening the panel or the menu sent the key";
}

// Check setup runs the program, its login and the editor's tools: the button then reads Ready, or
// Ready, limited with the tools refusal and its fix.
TEST(AiAssistantPanelTests, CheckSetupRunsTheProgramTheLoginAndTheTools)
{
    ScopedPreferencesRoot preferences;
    const StartMarker marker(preferences.Folder("marker") / "check-setup-marker.txt");
    const ScopedEditorTools tools;
    JobSystem::WorkStealingThreadPool pool{2};
    const std::string claude(ClaudeSessionProvider::kId);
    AiAssistantSettings::SetClaudeExecutable(FreshFakeClaudePath(2));
    AiAssistantSettings::SetNodeExecutable((LocalClaudeSession::TestDirectory() / "missing-node.exe").string());
    AgentSetupWatch watch(pool, {});
    AgentConversationController controller = LocalClaudeSession::MakeController();
    controller.SetProvider(claude);
    ASSERT_EQ(SettledState(watch, claude), AgentSetupWatch::State::NotChecked);
    ASSERT_FALSE(marker.Started());

    CheckProviderSetup(watch, controller);
    EXPECT_TRUE(controller.ActingCheckRunning());
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.ActingCheckRunning(); }));
    EXPECT_EQ(SettledState(watch, claude), AgentSetupWatch::State::Ready) << watch.Problem();
    EXPECT_TRUE(marker.Started()) << "the program's version and login ran";

    const ProviderStateView view = StateOf(claude, watch.GetState(), watch.GetProblemKind(), watch.Problem(),
                                           controller.ActingRefusal(), controller.ActingCheckRunning());
    EXPECT_EQ(view.Dot, EditorUI::StatusDot::State::Warning);
    EXPECT_TRUE(view.Sentence.starts_with("Ready, limited: conversation only. Could not start Node.js"))
        << view.Sentence;
}

// The first prompt of a provider that can act waits, Queued, for the tools answer; the check runs
// once, and the turn then starts. Its program step fails, so the turn starts no program.
TEST(AiAssistantPanelTests, AFirstTurnWaitsForTheToolsAnswerThenRuns)
{
    LocalClaudeSession local;
    const ScopedEditorTools tools;
    AiAssistantSettings::SetNodeExecutable(FakeAgentCliPath());
    auto slow = std::make_shared<SlowCheckProvider>("slow");
    slow->ProgramFails = true;
    AgentConversationController controller([&](std::string_view) -> std::shared_ptr<IAgentProvider> { return slow; },
                                           TestJobs());
    controller.SetProvider("slow");
    controller.Update();
    EXPECT_FALSE(controller.ActingCheckRunning()) << "choosing the provider started the tools check";

    ASSERT_TRUE(controller.Send("hello", {}, {}, "", ""));
    ASSERT_TRUE(PumpUntil(controller, [&] { return slow->Checking.load(); }));
    controller.Update();
    EXPECT_TRUE(controller.ActingCheckRunning());
    EXPECT_EQ(ReplyStatus(controller, 0), MessageStatus::Queued) << "the turn waits for the tools answer";

    slow->Release = true;
    ASSERT_TRUE(PumpUntil(controller, [&] { return !controller.IsBusy(); }));
    EXPECT_TRUE(controller.ActingRefusal().empty());
    EXPECT_EQ(ReplyStatus(controller, 0), MessageStatus::Failed) << "the turn ran, and its setup refused it";
    EXPECT_EQ(slow->Checks.load(), 1) << "the tools were checked once";
}

// Claude (API key) reads Ready once its check passed: a panel opened after it shows Ready too.
TEST(AiAssistantPanelTests, TheApiKeyProviderReadsReadyOnceItsCheckPassed)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    JobSystem::WorkStealingThreadPool pool{2};
    CountingModelsServer models;
    FakeApiKeyStore store;
    store.Data->Saved = "sk-test-not-a-real-key";
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), models.Url());
    const std::string api(ClaudeApiProvider::kId);
    {
        AgentSetupWatch watch(pool, {});
        ASSERT_EQ(SettledState(watch, api), AgentSetupWatch::State::NotChecked);
        watch.CheckNow();
        ASSERT_EQ(SettledState(watch, api), AgentSetupWatch::State::Ready) << watch.Problem();
    }
    AgentSetupWatch reopened(pool, {});
    EXPECT_EQ(SettledState(reopened, api), AgentSetupWatch::State::Ready);
    EXPECT_EQ(models.Requests.load(), 1) << "the reopened panel sent nothing";
}

// The open menu names each provider's state: a missing Codex reads Not installed and a found one
// Not checked, from a file test; Claude (API key), not chosen, reads Not checked and its key is
// never read.
TEST(AiAssistantPanelTests, TheMenuLooksAtTheCliProvidersAndLeavesTheApiKeyUnread)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    const StartMarker marker(preferences.Folder("marker") / "looks-marker.txt");
    FakeApiKeyStore store;
    store.Data->Saved = "sk-test-not-a-real-key";
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("looks")))
        GTEST_SKIP() << "No device";
    AiAssistantSettings::SetCodexExecutable((LocalClaudeSession::TestDirectory() / "missing-codex.exe").string());
    const std::string claude(ClaudeSessionProvider::kId);
    harness.Show({.ProviderId = claude, .Setup = AgentSetupWatch::State::NotChecked});
    harness.Button->TriggerClick();
    const auto settled = [&] {
        const std::vector<std::string> words = harness.Words();
        return std::find(words.begin(), words.end(), "Checking setup...") == words.end();
    };
    ASSERT_TRUE(harness.PumpUntil(settled));
    // Claude (Subscription), Claude (API key), Codex (Subscription).
    EXPECT_EQ(harness.Words(), (std::vector<std::string>{"Not checked", "Not checked", "Not installed"}));

    harness.Menu->DismissPopup();
    AiAssistantSettings::SetCodexExecutable(FakeAgentCliPath());
    harness.Button->TriggerClick();
    ASSERT_TRUE(harness.PumpUntil(settled));
    EXPECT_EQ(harness.Words().back(), "Not checked") << "a Codex that is there waits for a check";
    EXPECT_EQ(store.Data->Reads, 0) << "the menu read the credential store";
    EXPECT_FALSE(marker.Started());
}

// Enter on the button opens the menu with the keyboard on the providers; Down moves and Enter picks,
// and the menu stays open; Escape closes it and gives the keyboard back to the button; Down on the
// button opens it too.
TEST(AiAssistantPanelTests, TheProviderMenuWorksByKeyboard)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("keyboard")))
        GTEST_SKIP() << "No device";
    const std::string claude(ClaudeSessionProvider::kId);
    AiAssistantSettings::SetProvider(claude);
    harness.Show({.ProviderId = claude, .Setup = AgentSetupWatch::State::NotChecked});
    harness.Focus(*harness.Button);
    harness.PressKey(Input::kKeyCode_Enter);
    ASSERT_TRUE(harness.Menu->IsPopupOpen());
    EXPECT_EQ(harness.Focused(), harness.Menu->FindById("ProviderMenuList"_sid)) << "the keyboard is on the providers";

    harness.PressKey(Input::kKeyCode_Down);
    harness.PressKey(Input::kKeyCode_Enter);
    EXPECT_EQ(AiAssistantSettings::Provider(), AiAssistantSettings::ProviderChoices()[1].Id);
    EXPECT_TRUE(harness.Menu->IsPopupOpen()) << "a pick keeps the menu open";

    harness.PressKey(Input::kKeyCode_Escape);
    EXPECT_FALSE(harness.Menu->IsPopupOpen());
    EXPECT_EQ(harness.Focused(), harness.Button) << "the keyboard is back on the button";
    harness.PressKey(Input::kKeyCode_Down);
    EXPECT_TRUE(harness.Menu->IsPopupOpen());
}

// Open settings in the provider menu opens Settings > AI Assistant, closes the menu and keeps the
// chosen provider.
TEST(AiAssistantPanelTests, OpenSettingsInTheProviderMenuOpensTheSettingsPage)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("open-settings")))
        GTEST_SKIP() << "No device";
    const std::string claude(ClaudeSessionProvider::kId);
    AiAssistantSettings::SetProvider(claude);
    harness.Show({.ProviderId = claude, .Setup = AgentSetupWatch::State::NotChecked});
    std::vector<std::string> opened;
    Editor::SetSettingsCategoryOpener([&opened](std::string_view categoryId) { opened.emplace_back(categoryId); });
    harness.Button->TriggerClick();
    auto* openSettings = dynamic_cast<Button*>(harness.Menu->FindById("ProviderMenuOpenSettings"_sid));
    ASSERT_NE(openSettings, nullptr);
    EXPECT_EQ(openSettings->GetText(), "Open settings");
    openSettings->TriggerClick();

    Editor::SetSettingsCategoryOpener({});
    EXPECT_EQ(opened, std::vector<std::string>{std::string(AiAssistantSettings::kCategoryId)});
    EXPECT_FALSE(harness.Menu->IsPopupOpen());
    EXPECT_EQ(AiAssistantSettings::Provider(), claude);
}

// A key removed on the settings page, which closes before the write runs, drops the panel's Ready:
// the setup watch follows the provider's own pass, with no word from the closed page.
TEST(AiAssistantPanelTests, ThePanelLeavesReadyWhenTheKeyIsRemovedAfterThePageClosed)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    CountingModelsServer models;
    FakeApiKeyStore store;
    store.Data->Saved = "sk-test-not-a-real-key";
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), models.Url());
    const std::string api(ClaudeApiProvider::kId);
    AiAssistantSettings::SetProvider(api);
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("remove-after-close")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil(
        [&] { return page.Text("SetupStepPill").GetText() == std::string(kReadyStatus); }))
        << "the page's own check passes with the saved key";
    JobSystem::WorkStealingThreadPool pool{2};
    AgentSetupWatch watch(pool, {});
    ASSERT_EQ(SettledState(watch, api), AgentSetupWatch::State::Ready);
    auto* remove = Control<Button>(page, "AiSetupApiKeyRemove");
    ASSERT_TRUE(remove && remove->IsEnabled());

    // Every slot of the setup channel is held, so the removal waits until the page is closed.
    const std::shared_ptr<JobSystem::JobChannel> channel = SetupJobs::Channel(page.Jobs());
    const auto holding = std::make_shared<std::atomic<int>>(0);
    HeldSlots held;
    for (std::shared_future<void> released : held.Futures())
        channel->Enqueue([released, holding] {
            ++*holding;
            released.wait();
        });
    ASSERT_TRUE(page.PumpUntil([&] { return holding->load() == HeldSlots::kSlots; }));
    remove->TriggerClick();
    page.Close();
    for (int slot = 0; slot < HeldSlots::kSlots; ++slot)
        held.Release(slot);

    EXPECT_TRUE(page.PumpUntil([&] {
        watch.Update(api);
        return watch.GetState() != AgentSetupWatch::State::Ready;
    })) << "the panel kept Ready for a key that was removed";
    EXPECT_FALSE(store.Data->Saved.has_value()) << "the removal ran";
}

// The settings page's check of a key that did not change keeps the panel's Ready while it runs and
// after it is stopped: a check changes the pass only when it ends.
TEST(AiAssistantPanelTests, ThePanelKeepsReadyWhileTheSettingsPageChecksTheKey)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    // The first request is answered at once; a later one waits until the test signals.
    std::atomic<int> asked{0};
    std::atomic<int> answered{0};
    LoopbackServer models([&asked, &answered](LoopbackServer& self, SocketHandle client) {
        if (++asked > 1)
            self.WaitForSignals(1, 30s);
        SendModelList(self, client);
        ++answered;
    });
    FakeApiKeyStore store;
    store.Data->Saved = "sk-test-not-a-real-key";
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), models.Url("/v1/models"));
    const std::string api(ClaudeApiProvider::kId);
    AiAssistantSettings::SetProvider(api);
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("check-keeps-ready")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil(
        [&] { return page.Text("SetupStepPill").GetText() == std::string(kReadyStatus); }));
    JobSystem::WorkStealingThreadPool pool{2};
    AgentSetupWatch watch(pool, {});
    ASSERT_EQ(SettledState(watch, api), AgentSetupWatch::State::Ready);

    page.Close();
    ASSERT_TRUE(page.Reopen());
    ASSERT_TRUE(page.PumpUntil([&] { return asked.load() == 2; })) << "the reopened page sent no check";
    watch.Update(api);
    EXPECT_EQ(watch.GetState(), AgentSetupWatch::State::Ready) << "the panel left Ready while the page checked";

    page.Close();
    models.Signal();
    ASSERT_TRUE(page.PumpUntil([&] { return answered.load() == 2; }));
    watch.Update(api);
    EXPECT_EQ(watch.GetState(), AgentSetupWatch::State::Ready) << "the panel left Ready after the check stopped";
}

// A setup change while a key write runs: the page's next check waits for the write's result, so the
// page reads the saved key, not the store as it was before the write.
TEST(AiAssistantPanelTests, ACheckAskedForDuringAKeyWriteRunsAfterTheWrite)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("check-after-write")))
        GTEST_SKIP() << "No device";
    const auto pill = [&] { return page.Text("SetupStepPill").GetText(); };
    ASSERT_TRUE(page.PumpUntil([&] { return pill() == std::string(kNotReadyStatus); })) << "no key yet";
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    ASSERT_TRUE(field && save);

    // The write waits in the store while the panel's Check setup moves the setup generation.
    std::promise<void> gate;
    store.Data->WriteGate = gate.get_future().share();
    field->SetValue("test-key-value");
    save->TriggerClick();
    AiAssistantSettings::CheckSetupAgain();
    // A check that does not wait ends within a few updates, reading no key; one that waits is held, and the
    // pill keeps "Checking setup...", so the pump ends after a fixed number of updates.
    constexpr int kUpdatesForACheck = 5;
    int updates = 0;
    page.PumpUntil([&] { return pill() != std::string(kCheckingSetupStatus) || ++updates > kUpdatesForACheck; });
    gate.set_value();

    // The models address answers no one, so a saved key reads "Saved, not checked" (no key: "Not ready").
    EXPECT_TRUE(page.PumpUntil([&] { return pill() == "Saved, not checked"; }))
        << "the page's last check read the store before the write: " << pill();
    EXPECT_TRUE(store.Data->Saved.has_value());
}

// A key write queued before the settings page closed blocks Save and Remove on the page opened
// next, until it ends, so a removal made then lands after it.
TEST(AiAssistantPanelTests, AWriteOfAClosedPageEndsBeforeTheNextPageWrites)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("write-across-pages")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil(
        [&] { return page.Text("SetupStepPill").GetText() != std::string(kCheckingSetupStatus); }));

    const std::shared_ptr<JobSystem::JobChannel> channel = SetupJobs::Channel(page.Jobs());
    const auto holding = std::make_shared<std::atomic<int>>(0);
    HeldSlots held;
    for (std::shared_future<void> released : held.Futures())
        channel->Enqueue([released, holding] {
            ++*holding;
            released.wait();
        });
    ASSERT_TRUE(page.PumpUntil([&] { return holding->load() == HeldSlots::kSlots; }));
    Control<TextField>(page, "AiSetupApiKeyField")->SetValue("first-key");
    Control<Button>(page, "AiSetupApiKeySave")->TriggerClick();
    page.Close();
    ASSERT_TRUE(page.Reopen());

    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    auto* remove = Control<Button>(page, "AiSetupApiKeyRemove");
    ASSERT_TRUE(field && save && remove);
    TypeInto(*field, "second-key");
    EXPECT_FALSE(save->IsEnabled()) << "the reopened page can write while the first write is unfinished";
    EXPECT_FALSE(remove->IsEnabled());

    for (int slot = 0; slot < HeldSlots::kSlots; ++slot)
        held.Release(slot);
    ASSERT_TRUE(page.PumpUntil([&] { return remove->IsEnabled(); })) << "the first write ended and the key reads saved";
    EXPECT_EQ(store.Data->Saved, std::optional<std::string>("first-key"));
    remove->TriggerClick();
    EXPECT_TRUE(page.PumpUntil([&] { return !store.Data->Saved.has_value(); }))
        << "the removal landed before the first write";
}

// Between the end of a key write and the refresh that shows its result, an edit of the field keeps Save
// off: the row's own write ends only with its result.
TEST(AiAssistantPanelTests, AnEditBeforeTheWritesResultIsShownKeepsSaveOff)
{
    ScopedPreferencesRoot preferences;
    const ScopedEnvironmentVariable noKey(std::string(ApiKeyStore::kVariable).c_str(), nullptr);
    FakeApiKeyStore store;
    AgentSessionState::Get().UseApiConnectionForTesting(store.Store(), "http://127.0.0.1:1/v1/models");
    AiAssistantSettings::SetProvider(std::string(ClaudeApiProvider::kId));
    SetupPageHarness page;
    if (!page.Attach(preferences.Folder("edit-before-result")))
        GTEST_SKIP() << "No device";
    ASSERT_TRUE(page.PumpUntil(
        [&] { return page.Text("SetupStepPill").GetText() != std::string(kCheckingSetupStatus); }));
    auto* field = Control<TextField>(page, "AiSetupApiKeyField");
    auto* save = Control<Button>(page, "AiSetupApiKeySave");
    ASSERT_TRUE(field && save);

    std::promise<void> gate;
    store.Data->WriteGate = gate.get_future().share();
    TypeInto(*field, "first-key");
    save->TriggerClick();
    gate.set_value();
    ASSERT_TRUE(WaitFor([] { return SetupJobs::UnfinishedKeyWrites() == 0; })) << "the write did not end";
    TypeInto(*field, "second-key");
    EXPECT_FALSE(save->IsEnabled()) << "Save turned on before the first write's result was shown";

    EXPECT_TRUE(page.PumpUntil([&] { return save->IsEnabled(); })) << "the result was shown";
}

// The caption under Model and Effort names only the rows the menu shows: a provider without effort
// levels reads that the model applies from the next prompt.
TEST(AiAssistantPanelTests, TheMenusCaptionNamesOnlyTheRowsItShows)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("caption")))
        GTEST_SKIP() << "No device";
    const auto caption = [&] {
        return dynamic_cast<const Label*>(harness.Menu->FindById("ProviderMenuApplyCaption"_sid))->GetText();
    };
    harness.Show({.ProviderId = std::string(ClaudeSessionProvider::kId), .Setup = AgentSetupWatch::State::NotChecked});
    harness.Button->TriggerClick();
    harness.Settle();
    EXPECT_EQ(caption(), "Model and effort apply from the next prompt.");
    harness.Show({.ProviderId = std::string(CodexSessionProvider::kId), .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    EXPECT_EQ(caption(), "The model applies from the next prompt.");
    harness.Show({.ProviderId = std::string(ClaudeApiProvider::kId), .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    EXPECT_EQ(caption(), "The model applies from the next prompt.") << "the API-key provider has no effort levels";
}

// The provider button shows the caret that the mode control shows (the theme's dropdown caret) after
// its text, and its width counts the caret as it counts the dot.
TEST(AiAssistantPanelTests, TheProviderButtonShowsTheDropdownCaretAndItsWidthCountsIt)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("caret")))
        GTEST_SKIP() << "No device";
    harness.Show({.ProviderId = std::string(ClaudeSessionProvider::kId), .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    ProviderButton& button = *harness.Button;
    ASSERT_FALSE(button.GetChildren().empty());
    const UIElement& caret = *button.GetChildren().back();
    EXPECT_TRUE(caret.HasClass("dropdown-chevron")) << "the last part of the button is the dropdown caret";
    const UIElement* dot = FindWithClass(button, "provider-button-dot");
    ASSERT_NE(dot, nullptr);
    const auto marks = [](const UIElement& mark) {
        const auto& layout = mark.GetResolvedStyle().Layout;
        return (layout.Width.IsPx() ? layout.Width.Value : 0.0f) + layout.Margin.Left + layout.Margin.Right;
    };
    ASSERT_GT(marks(caret), 8.0f) << "the caret has its width and its gap";

    float widest = 0.0f;
    for (const std::string& text : ProviderButtonWidthTexts())
        widest = std::max(widest, button.WidthForText(text));
    ASSERT_GT(widest, 0.0f);
    const auto width = button.Style().Get(Style::Width);
    ASSERT_TRUE(width && width->IsPx());
    EXPECT_GE(width->Value, widest + marks(*dot) + marks(caret)) << "the width leaves no room for the caret";
    EXPECT_EQ(button.GetText(), ProviderButtonTexts(std::string(ClaudeSessionProvider::kId)).front());
}

// A provider chosen by pointer keeps the keyboard in the menu, so Escape gives it back to the button,
// as it does after a pick by keyboard.
TEST(AiAssistantPanelTests, EscapeAfterAPickByPointerGivesTheKeyboardBackToTheButton)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("pointer-pick")))
        GTEST_SKIP() << "No device";
    const std::string claude(ClaudeSessionProvider::kId);
    AiAssistantSettings::SetProvider(claude);
    harness.Show({.ProviderId = claude, .Setup = AgentSetupWatch::State::NotChecked});
    harness.Focus(*harness.Button);
    harness.PressKey(Input::kKeyCode_Enter);
    ASSERT_TRUE(harness.Menu->IsPopupOpen());
    UIElement* list = harness.Menu->FindById("ProviderMenuList"_sid);
    ASSERT_TRUE(list && list->GetChildren().size() > 1);

    harness.Click(*list->GetChildren()[1]);
    EXPECT_EQ(AiAssistantSettings::Provider(), AiAssistantSettings::ProviderChoices()[1].Id) << "the click picked";
    ASSERT_TRUE(harness.Menu->IsPopupOpen()) << "a pick keeps the menu open";
    harness.PressKey(Input::kKeyCode_Escape);
    EXPECT_FALSE(harness.Menu->IsPopupOpen());
    EXPECT_EQ(harness.Focused(), harness.Button) << "the keyboard is not back on the button";
}

// The button's caret points up while its menu is open, as the mode control's does: the button and its
// caret hold their open classes from the open to each way of closing the menu, and a pick or a provider
// change keeps them.
TEST(AiAssistantPanelTests, TheButtonsCaretPointsUpWhileItsMenuIsOpen)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("caret-open"), {.WindowWidthPx = 1600.0f, .PanelWidthPx = 359.0f}))
        GTEST_SKIP() << "No device";
    const std::string claude(ClaudeSessionProvider::kId);
    AiAssistantSettings::SetProvider(claude);
    harness.Show({.ProviderId = claude, .Setup = AgentSetupWatch::State::NotChecked});
    ProviderButton& button = *harness.Button;
    const UIElement& caret = *button.GetChildren().back();
    // Open: the button holds its open class, and the caret holds the package's up caret in the place of
    // the theme's chevron. Closed: the reverse. A mix fails both.
    const auto caretUp = [&] {
        return button.HasClass("provider-button-open") && caret.HasClass("provider-button-caret-open") &&
               !caret.HasClass("dropdown-chevron");
    };
    const auto caretDown = [&] {
        return !button.HasClass("provider-button-open") && !caret.HasClass("provider-button-caret-open") &&
               caret.HasClass("dropdown-chevron");
    };
    // The window's first child is the space left of the panel, outside the menu.
    const UIElement& outside = *button.GetParent()->GetParent()->GetChildren().front();
    EXPECT_TRUE(caretDown());
    const VisualStyle closed = caret.GetResolvedStyle().Visual;
    const float closedWidth = caret.GetLayoutWidth();

    harness.Click(button);
    ASSERT_TRUE(harness.Menu->IsPopupOpen());
    EXPECT_TRUE(caretUp()) << "open";
    // The open caret is the closed glyph turned half a turn, at the same size and opacity. The glyph's
    // ink sits below the middle of its box, so the turn also moves it 1 px down: the open ink then
    // lies on the closed ink's rows.
    const VisualStyle& open = caret.GetResolvedStyle().Visual;
    EXPECT_TRUE(open.BackgroundImage.Source == closed.BackgroundImage.Source) << "the open caret draws another glyph";
    const Mathematics::Rect box{caret.GetLayoutX(), caret.GetLayoutY(), caret.GetLayoutWidth(), caret.GetLayoutHeight()};
    Mathematics::Matrix3x3 turn;
    ASSERT_TRUE(UI::ComputeElementTransform(open, box, 1.0f, turn)) << "the open caret is not turned";
    const Mathematics::Vector2 topLeft = turn.TransformPoint({box.X, box.Y});
    EXPECT_NEAR(topLeft.x, box.Right(), 1e-3f) << "the open caret is not turned half a turn";
    EXPECT_NEAR(topLeft.y, box.Bottom() + 1.0f, 1e-3f) << "the open caret is not 1 px below the half turn";
    const Mathematics::Vector2 bottomRight = turn.TransformPoint({box.Right(), box.Bottom()});
    EXPECT_NEAR(bottomRight.x, box.X, 1e-3f) << "the open caret is not turned half a turn";
    EXPECT_NEAR(bottomRight.y, box.Y + 1.0f, 1e-3f) << "the open caret is not 1 px below the half turn";
    EXPECT_FLOAT_EQ(open.Opacity, closed.Opacity);
    EXPECT_FLOAT_EQ(caret.GetLayoutWidth(), closedWidth);
    UIElement* list = harness.Menu->FindById("ProviderMenuList"_sid);
    ASSERT_TRUE(list && list->GetChildren().size() > 2);
    harness.Click(*list->GetChildren()[1]);
    ASSERT_TRUE(harness.Menu->IsPopupOpen());
    EXPECT_TRUE(caretUp()) << "a pick keeps the menu open";
    const std::string codex(CodexSessionProvider::kId);
    AiAssistantSettings::SetProvider(codex);
    harness.Show({.ProviderId = codex, .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    ASSERT_TRUE(harness.Menu->IsPopupOpen());
    EXPECT_TRUE(caretUp()) << "a provider change keeps the menu open";

    harness.PressKey(Input::kKeyCode_Escape);
    ASSERT_FALSE(harness.Menu->IsPopupOpen());
    EXPECT_TRUE(caretDown()) << "after Escape";

    harness.Click(button);
    ASSERT_TRUE(harness.Menu->IsPopupOpen());
    harness.Click(outside);
    ASSERT_FALSE(harness.Menu->IsPopupOpen());
    EXPECT_TRUE(caretDown()) << "after a press outside";

    harness.Click(button);
    ASSERT_TRUE(harness.Menu->IsPopupOpen());
    auto* openSettings = dynamic_cast<Button*>(harness.Menu->FindById("ProviderMenuOpenSettings"_sid));
    ASSERT_NE(openSettings, nullptr);
    Editor::SetSettingsCategoryOpener([](std::string_view) {});
    openSettings->TriggerClick();
    Editor::SetSettingsCategoryOpener({});
    ASSERT_FALSE(harness.Menu->IsPopupOpen());
    EXPECT_TRUE(caretDown()) << "after Open settings";
}

// The menu of a button squeezed to its minimum at the right edge of a 359 px panel, itself at the right
// edge of a 1600 px window, opens inside the window, and its state words, its Model control, its
// Effort value, Check setup and the hint of the Codex model field show whole.
TEST(AiAssistantPanelTests, TheMenuOfANarrowPanelAtTheWindowsEdgeOpensInsideIt)
{
    ScopedPreferencesRoot preferences;
    ProviderMenuHarness harness;
    if (!harness.Attach(preferences.Folder("narrow-menu"),
                        {.WindowWidthPx = 1600.0f, .PanelWidthPx = 359.0f, .ButtonMinimumPx = 120.0f}))
        GTEST_SKIP() << "No device";
    harness.Show({.ProviderId = std::string(ClaudeSessionProvider::kId), .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    ASSERT_NEAR(harness.Button->GetLayoutWidth(), 120.0f, 0.5f) << "the button is at its minimum";
    ASSERT_NEAR(harness.Button->GetLayoutX() + harness.Button->GetLayoutWidth(), 1600.0f, 0.5f);
    harness.Button->TriggerClick();
    harness.Settle();
    ASSERT_TRUE(harness.Menu->IsPopupOpen());

    const UIElement* panel = harness.Menu->FindById("ProviderMenuPanel"_sid);
    ASSERT_NE(panel, nullptr);
    EXPECT_GE(panel->GetLayoutX(), 0.0f);
    EXPECT_LE(panel->GetLayoutX() + panel->GetLayoutWidth(), 1600.0f + 0.5f) << "the menu ends past the window";
    EXPECT_GE(panel->GetLayoutY(), 0.0f);

    const auto whole = [&](const Label& label) {
        const auto& padding = label.GetResolvedStyle().Layout.Padding;
        return harness.TextWidth(label) <= label.GetLayoutWidth() - padding.Left - padding.Right + 0.5f;
    };
    std::vector<const Label*> labels;
    labels.push_back(dynamic_cast<const Label*>(harness.Menu->FindById("ProviderMenuEffortValue"_sid)));
    auto* model = dynamic_cast<Dropdown*>(harness.Menu->FindById("ProviderMenuModel"_sid));
    ASSERT_TRUE(model && model->GetHeaderLabel());
    labels.push_back(model->GetHeaderLabel());
    UIElement* list = harness.Menu->FindById("ProviderMenuList"_sid);
    ASSERT_NE(list, nullptr);
    for (const auto& row : list->GetChildren())
        labels.push_back(dynamic_cast<const Label*>(FindWithClass(*row, "provider-menu-row-word")));
    for (const Label* label : labels)
    {
        ASSERT_NE(label, nullptr);
        EXPECT_TRUE(whole(*label)) << "cut: " << label->GetText();
    }
    auto* check = dynamic_cast<Button*>(harness.Menu->FindById("ProviderMenuCheck"_sid));
    ASSERT_NE(check, nullptr);
    EXPECT_LE(check->WidthForText(check->GetText()), check->GetLayoutWidth() + 0.5f) << "Check setup is cut";

    harness.Show({.ProviderId = std::string(CodexSessionProvider::kId), .Setup = AgentSetupWatch::State::NotChecked});
    harness.Settle();
    auto* codexModel = dynamic_cast<TextField*>(harness.Menu->FindById("ProviderMenuCodexModel"_sid));
    ASSERT_NE(codexModel, nullptr);
    const auto* hint = dynamic_cast<const Label*>(FindWithClass(*codexModel, "field-placeholder"));
    ASSERT_NE(hint, nullptr);
    EXPECT_TRUE(whole(*hint)) << "cut: " << hint->GetText();
}
} // namespace GameEngine
