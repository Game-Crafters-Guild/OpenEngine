// VCS menu actions (Add, Revert, Update, Push) and the undoable revert: log lines, the prompt-free
// Git environment, the background run with its status bar item, and the stop of the process tree
// on cancel and timeout, for Git and for the other providers.

#include "Assets/AssetManager.h"
#include "Assets/CodeAssetTemplates.h"
#include "Assets/FollowedAssetPath.h"
#include "Editor/Registries/StatusBarItemRegistry.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "Editor/Vcs/VcsRemoteOperationRunner.h"
#include "Editor/Vcs/VcsRemoteOperationStatusItem.h"
#include "EditorContextMenu/ContextMenuBackendPolicy.h"
#include "EditorContextMenu/EditorContextMenu.h"
#include "EditorContextMenu/InterceptableContextMenu.h"
#include "EngineLogCapture.h"
#include "FileSystem/SharedFileRead.h"
#include "GitCommandExecutor.h"
#include "GitIntegration.h"
#include "SVNIntegration.h"
#include "Input/KeyCodes.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedAccessDenied.h"
#include "ScopedNewFilesDenied.h"
#include "ScopedTestModule.h"
#include "TestTempDir.h"
#include "../HangGuard.h"
#include "../Jobs/HeldWorkers.h"
#include "../TestEnvVar.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "VCSProcessTreeTestSupport.h"
#include "VCSTimeLimitTestSupport.h"
#include "Types/PathUtils.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoRedo/VcsRevertCommand.h"
#include "VCSIntegration/IVCSIntegration.h"
#include "VCSIntegration/VCSOperationHelpers.h"
#include "VCSIntegration/VCSStatusPollHost.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

// Defined in Packages/git-vcs/Editor/GitVcsProvider.cpp (compiled into EditorTests).
void RegisterGitVcsProvider();

// EditorContextMenu reads this table from AssetsBrowserController.cpp, which is not
// compiled into EditorTests. An empty table keeps the Create submenu headless while
// exercising the real context-menu builder and command dispatch.
const CodeAssetDescriptor* GetCodeAssetDescriptors(std::size_t& outCount)
{
    outCount = 0;
    return nullptr;
}

} // namespace GameEngine::Editor

namespace
{
namespace VcsUpdateAndPushLogTestDetail
{

namespace fs = std::filesystem;
namespace ed = GameEngine::Editor;

constexpr std::string_view kLiveProbe = "VcsUpdateAndPushLogTests: engine log capture is live";

// InterceptableContextMenu::Show consumes the popup before touching the window pointer,
// so the non-null sentinel satisfies EditorContextMenu's null-window guard headlessly.
GameEngine::Platform::Window* FakeWindow()
{
    return reinterpret_cast<GameEngine::Platform::Window*>(static_cast<std::uintptr_t>(0x1));
}

class ScopedBackendGuard
{
  public:
    explicit ScopedBackendGuard(GameEngine::ContextMenuBackend backend)
        : m_Previous(GameEngine::GetContextMenuBackend())
    {
        GameEngine::SetContextMenuBackend(backend);
    }

    ~ScopedBackendGuard() { GameEngine::SetContextMenuBackend(m_Previous); }

    ScopedBackendGuard(const ScopedBackendGuard&) = delete;
    ScopedBackendGuard& operator=(const ScopedBackendGuard&) = delete;

  private:
    GameEngine::ContextMenuBackend m_Previous;
};

class ScopedMenuInterceptor
{
  public:
    explicit ScopedMenuInterceptor(GameEngine::InterceptableContextMenu::Interceptor interceptor)
    {
        GameEngine::InterceptableContextMenu::SetInterceptor(std::move(interceptor));
    }

    ~ScopedMenuInterceptor() { GameEngine::InterceptableContextMenu::SetInterceptor(nullptr); }

    ScopedMenuInterceptor(const ScopedMenuInterceptor&) = delete;
    ScopedMenuInterceptor& operator=(const ScopedMenuInterceptor&) = delete;
};

using GameEngine::EditorTesting::ScopedTestModule;

class ScopedGitShutdown
{
  public:
    ScopedGitShutdown() = default;
    ~ScopedGitShutdown() { GameEngine::GitIntegration::GetInstance().Shutdown(); }

    ScopedGitShutdown(const ScopedGitShutdown&) = delete;
    ScopedGitShutdown& operator=(const ScopedGitShutdown&) = delete;
};

class ScopedRemoteRunnerBinding
{
  public:
    explicit ScopedRemoteRunnerBinding(ed::VcsRemoteOperationRunner& runner)
        : m_Previous(ed::EditorVcsProviderRegistry::Get().RemoteOperationRunner())
    {
        ed::EditorVcsProviderRegistry::Get().SetRemoteOperationRunner(&runner);
    }

    ~ScopedRemoteRunnerBinding()
    {
        ed::EditorVcsProviderRegistry::Get().SetRemoteOperationRunner(m_Previous);
    }

    ScopedRemoteRunnerBinding(const ScopedRemoteRunnerBinding&) = delete;
    ScopedRemoteRunnerBinding& operator=(const ScopedRemoteRunnerBinding&) = delete;

  private:
    ed::VcsRemoteOperationRunner* m_Previous = nullptr;
};

testing::AssertionResult WaitForRunnerIdle(const ed::VcsRemoteOperationRunner& runner)
{
    return GameEngine::Tests::HoldsBeforeHangGuard([&runner] { return !runner.GetStatus().Running; });
}

// While it lives, a remote command of the stand-in program starts a child tree that outlives the hang guard and writes
// its process ids to `pidFile`.
class ScopedLingeringStub
{
  public:
    explicit ScopedLingeringStub(const fs::path& pidFile)
        : m_Mode("GE_TEST_VCS_STUB_MODE", "linger")
        , m_Milliseconds("GE_TEST_VCS_STUB_MS",
                         std::to_string(GameEngine::VCSTestSupport::kOutlivesTheHangGuard.count()))
        , m_PidFile("GE_TEST_VCS_STUB_PIDFILE", GameEngine::PathToUtf8(pidFile))
    {
    }

  private:
    GameEngine::Testing::ScopedEnvVar m_Mode;
    GameEngine::Testing::ScopedEnvVar m_Milliseconds;
    GameEngine::Testing::ScopedEnvVar m_PidFile;
};

std::unique_ptr<GameEngine::UIElement> MakeStatusBarRoot()
{
    auto root = std::make_unique<GameEngine::UIElement>();
    auto container = std::make_unique<GameEngine::UIElement>();
    container->SetId("StatusBarItems");
    root->AddChild(std::move(container));
    return root;
}

void ActivateElementByEnter(GameEngine::UIElement& element)
{
    GameEngine::UIEvent event{};
    event.Id = GameEngine::kEventKeyDown;
    event.Key = GameEngine::Input::kKeyCode_Enter;
    event.Target = &element;
    event.CurrentTarget = &element;
    element.DispatchEvent(event);
}

class StubVcsIntegration final : public GameEngine::IVCSIntegration
{
  public:
    bool Initialize(const fs::path&, GameEngine::VCSStatusPollHost&, const fs::path&) override { return true; }
    void Shutdown() override {}
    bool IsAvailable() const override { return true; }
    bool IsRepository() const override { return Repository; }
    GameEngine::VCSFileStatus GetFileStatus(const fs::path&) override { return GameEngine::VCSFileStatus::Clean; }
    bool Add(const fs::path&) override { return AddResult; }
    bool Remove(const fs::path&) override { return true; }
    bool Move(const fs::path&, const fs::path&) override { return true; }
    bool Commit(const std::string&) override { return true; }
    GameEngine::VCSOperationResult Update(const std::atomic<bool>&) override
    {
        ++UpdateCalls;
        return {UpdateResult ? GameEngine::VCSOperationOutcome::Succeeded : GameEngine::VCSOperationOutcome::Failed,
                {}};
    }
    bool Revert(const fs::path& path) override
    {
        if ((RevertResult || FailsAfterTheWrite) && !Committed.empty())
            std::ofstream(path, std::ios::binary) << Committed;
        return RevertResult;
    }
    bool IsIgnored(const fs::path&) override { return false; }
    void RefreshStatus(const fs::path&) override {}
    fs::path GetRepositoryRoot() const override { return Root; }
    std::string GetCurrentBranch() const override { return "main"; }
    std::vector<GameEngine::VCSLogEntry> GetLog(const fs::path&, int) override { return {}; }
    fs::path GetExecutable() const override { return {}; }
    void SetStatusChangedCallback(StatusChangedCallback) override {}

    bool Repository = true;
    fs::path Root;
    bool AddResult = true;
    bool RevertResult = true;
    bool FailsAfterTheWrite = false; // a revert with the result false still writes, as Git does with a hook that fails
    std::string Committed; // what a revert writes into its file; empty when it writes nothing
    bool UpdateResult = true;
    std::atomic<int> UpdateCalls{0};
};

ed::EditorVcsProviderDescriptor MakeStubDescriptor(StubVcsIntegration& integration,
                                                   std::string displayName,
                                                   std::string updateActionLabel,
                                                   bool serverBacked)
{
    ed::EditorVcsProviderDescriptor descriptor;
    descriptor.TypeId = "vcsUpdateAndPushLogTest.stub";
    descriptor.DisplayName = std::move(displayName);
    descriptor.DetectionOrder = -100;
    descriptor.ServerBacked = serverBacked;
    descriptor.UpdateActionLabel = std::move(updateActionLabel);
    descriptor.Detect = [](const fs::path&) { return false; };
    descriptor.Integration = [&integration]() -> GameEngine::IVCSIntegration& { return integration; };
    descriptor.Initialize = [](const fs::path&, GameEngine::VCSStatusPollHost&, std::function<void()>) {
        return true;
    };
    return descriptor;
}

std::optional<std::uint32_t> FindCommandIdByPath(const GameEngine::InterceptableContextMenu::Capture& capture,
                                                 std::string_view path)
{
    for (const auto& item : capture.Items)
    {
        if (!item.IsSubMenu && !item.IsSeparator && item.Path == path)
            return item.CommandId;
    }
    return std::nullopt;
}

bool HasRecord(const std::vector<Logger::LogMessage>& records,
               Logger::LogLevel level,
               std::string_view exactMessage)
{
    return std::any_of(records.begin(), records.end(), [&](const Logger::LogMessage& record) {
        return record.Level == level && record.Message == exactMessage;
    });
}

bool HasMessageContaining(const std::vector<Logger::LogMessage>& records, std::string_view needle)
{
    return std::any_of(records.begin(), records.end(), [&](const Logger::LogMessage& record) {
        return record.Message.find(needle) != std::string::npos;
    });
}

std::vector<const Logger::LogMessage*> FindRecordsAtOrAbove(const std::vector<Logger::LogMessage>& records,
                                                            Logger::LogLevel minLevel)
{
    std::vector<const Logger::LogMessage*> matches;
    for (const Logger::LogMessage& record : records)
    {
        if (record.Level >= minLevel)
            matches.push_back(&record);
    }
    return matches;
}

bool RunGit(const fs::path& gitExe, const fs::path& repoDir, const std::vector<std::string>& args)
{
    return GameEngine::GitCommandExecutor::Execute(gitExe, repoDir, args, true).success;
}

std::string RunGitOutput(const fs::path& gitExe, const fs::path& repoDir, const std::vector<std::string>& args)
{
    auto result = GameEngine::GitCommandExecutor::Execute(gitExe, repoDir, args, true);
    if (!result.success)
        return {};
    while (!result.output.empty() && (result.output.back() == '\n' || result.output.back() == '\r'))
        result.output.pop_back();
    return result.output;
}

void WriteTextFile(const fs::path& filePath, std::string_view content)
{
    std::ofstream ofs(filePath);
    ofs << content;
}

bool CommitFile(const fs::path& gitExe,
                const fs::path& repoDir,
                const fs::path& relPath,
                std::string_view content,
                const std::string& message)
{
    WriteTextFile(repoDir / relPath, content);
    return RunGit(gitExe, repoDir, {"add", GameEngine::PathToUtf8(relPath)}) &&
           RunGit(gitExe, repoDir,
                  {"-c", "user.name=Test", "-c", "user.email=test@example.com", "-c", "commit.gpgsign=false",
                   "commit", "-q", "--no-verify", "-m", message});
}

} // namespace VcsUpdateAndPushLogTestDetail
} // namespace

TEST(VcsUpdateAndPushLogTests, ContextMenuUpdateFailureLogsWarningWithoutSuccess)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    JobSystem::WorkStealingThreadPool pool{1};
    detail::StubVcsIntegration stub;
    stub.UpdateResult = false;
    GameEngine::Editor::VcsRemoteOperationRunner runner{pool};
    const detail::ScopedRemoteRunnerBinding runnerBinding(runner);

    const detail::ScopedTestModule testModule("VcsUpdateFailureTestModule", 1);
    GameEngine::Editor::EditorVcsProviderRegistry::Get().RegisterProvider(
        detail::MakeStubDescriptor(stub, "TestVcs", "Sync", /*serverBacked=*/true));

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_vcs_update_fail"));
    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowDirectoryMenu(tempDir.Path(), 0.0f, 0.0f, nullptr);

    ASSERT_TRUE(capturedMenu.has_value());
    ASSERT_TRUE(static_cast<bool>(capturedMenu->Invoke));
    const std::optional<std::uint32_t> cmdId = detail::FindCommandIdByPath(*capturedMenu, "TestVcs/Sync");
    ASSERT_TRUE(cmdId.has_value());

    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);
        capturedMenu->Invoke(*cmdId);
        ASSERT_TRUE(detail::WaitForRunnerIdle(runner));
    }

    EXPECT_EQ(stub.UpdateCalls.load(), 1);
    ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe))
        << "engine log capture saw nothing";
    EXPECT_FALSE(detail::HasMessageContaining(records, "completed"))
        << "Update failure must not log a completion message";

    const auto warnings = detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_EQ(warnings[0]->Level, Logger::LogLevel::Warning);
    EXPECT_NE(warnings[0]->Message.find("TestVcs"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("Sync"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("failed"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("Check"), std::string::npos) << warnings[0]->Message;
}

TEST(VcsUpdateAndPushLogTests, ContextMenuAddAndRevertFailuresLogWarningsWithoutSuccess)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    detail::StubVcsIntegration stub;
    stub.AddResult = false;
    stub.RevertResult = false;

    const detail::ScopedTestModule testModule("VcsAddRevertFailureTestModule", 1);
    GameEngine::Editor::EditorVcsProviderRegistry::Get().RegisterProvider(
        detail::MakeStubDescriptor(stub, "TestVcs", "Sync", /*serverBacked=*/true));

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_vcs_add_revert_fail"));
    const std::filesystem::path assetPath = tempDir.Path() / "Main.scene";
    detail::WriteTextFile(assetPath, "scene\n");
    // The file is inside the repository, so the menu owns the warning for the failure.
    stub.Root = tempDir.Path();

    // No revert callback is set, so Revert runs the provider directly.
    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowAssetMenu(assetPath, /*isDirectory=*/false, 0.0f, 0.0f, nullptr);

    ASSERT_TRUE(capturedMenu.has_value());
    ASSERT_TRUE(static_cast<bool>(capturedMenu->Invoke));
    for (const std::string_view action : {std::string_view("Add"), std::string_view("Revert")})
    {
        const std::optional<std::uint32_t> cmdId =
            detail::FindCommandIdByPath(*capturedMenu, "TestVcs/" + std::string(action));
        ASSERT_TRUE(cmdId.has_value()) << action;

        std::vector<Logger::LogMessage> records;
        {
            const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
            Logger::Log::Info("{}", detail::kLiveProbe);
            capturedMenu->Invoke(*cmdId);
        }

        ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe))
            << "engine log capture saw nothing";
        EXPECT_FALSE(detail::HasMessageContaining(records, "VCS: Added")) << action;
        EXPECT_FALSE(detail::HasMessageContaining(records, "VCS: Reverted")) << action;
        const auto warnings = detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning);
        EXPECT_EQ(warnings.size(), 1u) << action;
        if (warnings.size() == 1)
        {
            EXPECT_NE(warnings[0]->Message.find("TestVcs: " + std::string(action) + " failed for"), std::string::npos)
                << action << ": " << warnings[0]->Message;
            EXPECT_NE(warnings[0]->Message.find("Main.scene"), std::string::npos)
                << action << ": " << warnings[0]->Message;
        }
    }
}

TEST(VcsUpdateAndPushLogTests, ContextMenuAddAndRevertOfAFileOutsideTheRepositoryLogOneWarningWithTheReason)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path gitExe = GameEngine::GitCommandExecutor::FindGitExecutable();
    if (gitExe.empty())
        GTEST_SKIP() << "these tests run the git executable; install git or put it on PATH";

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_vcs_menu_outside"));
    const std::filesystem::path repoDir = tempDir.Path() / "work";
    std::filesystem::create_directories(repoDir);
    ASSERT_TRUE(detail::RunGit(gitExe, repoDir, {"init", "-q"}));
    const std::filesystem::path outside = tempDir.Path() / "Outside.scene";
    detail::WriteTextFile(outside, "scene\n");

    JobSystem::WorkStealingThreadPool pool{0};
    GameEngine::VCSStatusPollHost statusPolls{pool};
    const detail::ScopedGitShutdown gitShutdown;
    ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, gitExe));

    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    const detail::ScopedTestModule testModule("VcsOutsideTestModule", 1);
    GameEngine::Editor::RegisterGitVcsProvider();

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    // No revert callback is set, so Revert runs the provider directly.
    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowAssetMenu(outside, /*isDirectory=*/false, 0.0f, 0.0f, nullptr);
    ASSERT_TRUE(capturedMenu.has_value());
    ASSERT_TRUE(static_cast<bool>(capturedMenu->Invoke));
    for (const std::string_view action : {std::string_view("Add"), std::string_view("Revert")})
    {
        const std::optional<std::uint32_t> cmdId =
            detail::FindCommandIdByPath(*capturedMenu, "Git/" + std::string(action));
        ASSERT_TRUE(cmdId.has_value()) << action;

        std::vector<Logger::LogMessage> records;
        {
            const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
            Logger::Log::Info("{}", detail::kLiveProbe);
            capturedMenu->Invoke(*cmdId);
        }

        ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe))
            << "engine log capture saw nothing";
        const auto warnings = detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning);
        ASSERT_EQ(warnings.size(), 1u) << action;
        EXPECT_NE(warnings[0]->Message.find("outside the repository"), std::string::npos)
            << action << ": " << warnings[0]->Message;
        EXPECT_NE(warnings[0]->Message.find("Outside.scene"), std::string::npos)
            << action << ": " << warnings[0]->Message;
    }
}

// The Assets panel runs VcsRevertCommand for each Revert from the Assets menu.
TEST(VcsUpdateAndPushLogTests, RevertCommandOfAFileOutsideTheRepositoryLogsOneWarningWithTheReason)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path gitExe = GameEngine::GitCommandExecutor::FindGitExecutable();
    if (gitExe.empty())
        GTEST_SKIP() << "these tests run the git executable; install git or put it on PATH";

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_vcs_revert_command_outside"));
    const std::filesystem::path repoDir = tempDir.Path() / "work";
    std::filesystem::create_directories(repoDir);
    ASSERT_TRUE(detail::RunGit(gitExe, repoDir, {"init", "-q"}));
    const std::filesystem::path outside = tempDir.Path() / "Outside.scene";
    detail::WriteTextFile(outside, "scene\n");

    JobSystem::WorkStealingThreadPool pool{0};
    GameEngine::VCSStatusPollHost statusPolls{pool};
    const detail::ScopedGitShutdown gitShutdown;
    ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, gitExe));
    const detail::ScopedTestModule testModule("VcsRevertCommandOutsideTestModule", 1);
    GameEngine::Editor::RegisterGitVcsProvider();

    GameEngine::Editor::VcsRevertCommand command(outside, /*assets=*/nullptr);
    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);
        command.Do();
    }

    ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe))
        << "engine log capture saw nothing";
    const auto warnings = detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0]->Message.find("outside the repository"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("Outside.scene"), std::string::npos) << warnings[0]->Message;
}

// Hebrew and CJK letters: no single-byte code page holds both, so a narrow path conversion
// throws on a Windows machine whose code page is not UTF-8.
TEST(VcsUpdateAndPushLogTests, RevertCommandOfAFileNamedOutsideTheCodePageRevertsIt)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path gitExe = GameEngine::GitCommandExecutor::FindGitExecutable();
    if (gitExe.empty())
        GTEST_SKIP() << "these tests run the git executable; install git or put it on PATH";

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_vcs_revert_command_utf8"));
    const std::filesystem::path repoDir = tempDir.Path() / "work";
    std::filesystem::create_directories(repoDir);
    ASSERT_TRUE(detail::RunGit(gitExe, repoDir, {"init", "-q"}));
    // U+05D0 U+05D1 U+4E2D U+6587, in UTF-8.
    const std::string fileName = "\xD7\x90\xD7\x91\xE4\xB8\xAD\xE6\x96\x87.scene";
    // The content has no line end, so the line-end conversion of Git keeps the bytes.
    ASSERT_TRUE(detail::CommitFile(gitExe, repoDir, GameEngine::PathFromUtf8(fileName), "committed", "initial"));
    const std::filesystem::path filePath = repoDir / GameEngine::PathFromUtf8(fileName);
    detail::WriteTextFile(filePath, "modified");

    JobSystem::WorkStealingThreadPool pool{0};
    GameEngine::VCSStatusPollHost statusPolls{pool};
    const detail::ScopedGitShutdown gitShutdown;
    ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, gitExe));
    const detail::ScopedTestModule testModule("VcsRevertCommandUtf8TestModule", 1);
    GameEngine::Editor::RegisterGitVcsProvider();

    std::optional<GameEngine::Editor::VcsRevertCommand> command;
    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);
        ASSERT_NO_THROW(command.emplace(filePath, /*assets=*/nullptr));
        ASSERT_NO_THROW(command->Do());
    }

    EXPECT_EQ(std::string(command->GetName()), "Revert " + fileName);
    GameEngine::String revertedText;
    EXPECT_TRUE(GameEngine::ReadFileTextShared(filePath, revertedText));
    EXPECT_EQ(revertedText, "committed");
    ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe))
        << "engine log capture saw nothing";
    EXPECT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, "VcsRevertCommand: reverted '" + fileName + "'"));
    EXPECT_TRUE(detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning).empty());
}

namespace
{

// A file with the text "modified" in a repository whose committed version has the text "committed".
class VcsRevertCommandTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        namespace detail = VcsUpdateAndPushLogTestDetail;
        m_Vcs.Committed = "committed";
        m_Vcs.Root = m_Dir.Path();
        GameEngine::Editor::EditorVcsProviderRegistry::Get().RegisterProvider(
            detail::MakeStubDescriptor(m_Vcs, "TestVcs", "", /*serverBacked=*/false));
    }

    // The file is there before the step runs.
    static std::filesystem::path NewModifiedFile(const std::filesystem::path& folder)
    {
        const std::filesystem::path file = folder / "Yard.scene";
        VcsUpdateAndPushLogTestDetail::WriteTextFile(file, "modified");
        return file;
    }

    std::string Text() const
    {
        std::string text;
        EXPECT_TRUE(GameEngine::ReadFileTextShared(m_File, text));
        return text;
    }
    void Edit(std::string_view text) const { VcsUpdateAndPushLogTestDetail::WriteTextFile(m_File, text); }

    VcsUpdateAndPushLogTestDetail::StubVcsIntegration m_Vcs;
    const GameEngine::EditorTesting::ScopedTestModule m_Module{"VcsRevertCommandTests", 1};
    const GameEngine::TestUtils::ScopedTempDir m_Dir{GameEngine::TestUtils::MakeUniqueTempDirectory("ge_vcs_revert")};
    const std::filesystem::path m_File = NewModifiedFile(m_Dir.Path());
    GameEngine::Editor::VcsRevertCommand m_Revert{m_File, /*assets=*/nullptr};
};

} // namespace

// The user edits the file after the revert, and again after the undo of the revert. Each replay asks first, and then
// gives back the text that the other one took out.
TEST_F(VcsRevertCommandTests, AReplayOfARevertKeepsAnEditUntilTheUserGivesItUp)
{
    using GameEngine::Editor::UndoRedoService;
    UndoRedoService history;
    const auto replayAnyway = [&history]
    {
        ASSERT_TRUE(history.GetRefusal());
        const UndoRedoService::ReplayRefusal refusal = *history.GetRefusal();
        EXPECT_NE(refusal.Text.find("'Yard.scene' changed since this step."), std::string::npos) << refusal.Text;
        history.ReplayAnyway(refusal);
    };
    auto revert = std::make_unique<GameEngine::Editor::VcsRevertCommand>(m_File, /*assets=*/nullptr);
    const GameEngine::Editor::VcsRevertCommand& step = *revert;
    history.Execute(std::move(revert));
    ASSERT_EQ(Text(), "committed");
    EXPECT_EQ(step.EstimateMemoryBytes(), std::string_view("modifiedcommitted").size());
    Edit("edited after the revert");

    history.Undo();
    EXPECT_EQ(Text(), "edited after the revert");
    replayAnyway();
    EXPECT_EQ(Text(), "modified");
    Edit("edited after the undo");
    history.Redo();
    EXPECT_EQ(Text(), "edited after the undo");
    replayAnyway();
    EXPECT_EQ(Text(), "edited after the revert");
    history.Undo();
    EXPECT_EQ(Text(), "edited after the undo") << "nothing changed since the redo";
}

// A delete takes the file after the revert. The undo makes it again only when the user wants that, and the redo finds
// the file that the undo made.
TEST_F(VcsRevertCommandTests, AnUndoOfARevertAsksBeforeItMakesTheFileAgain)
{
    GameEngine::AssetManager assets;
    GameEngine::Editor::UndoRedoService history;
    history.Execute(std::make_unique<GameEngine::Editor::VcsRevertCommand>(m_File, &assets));
    GameEngine::Editor::FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&assets, m_File);
    ASSERT_TRUE(std::filesystem::remove(m_File));

    EXPECT_FALSE(history.Undo());
    EXPECT_FALSE(std::filesystem::exists(m_File));
    ASSERT_TRUE(history.GetRefusal());
    const GameEngine::Editor::UndoRedoService::ReplayRefusal refusal = *history.GetRefusal();
    EXPECT_EQ(refusal.Text, "'Yard.scene' is gone. Undo would make it again.");
    EXPECT_TRUE(history.ReplayAnyway(refusal)) << history.GetLastError();
    EXPECT_EQ(Text(), "modified");
    EXPECT_TRUE(history.Redo()) << history.GetLastError();
    EXPECT_EQ(Text(), "committed");
}

// A pull has the text from before the revert, so the undo has nothing to write. The redo still reverts the file.
TEST_F(VcsRevertCommandTests, AnUndoOfARevertThatFindsItsTextKeepsTheRedo)
{
    using GameEngine::Editor::ReplayResult;
    m_Revert.Do();
    Edit("modified");
    EXPECT_EQ(m_Revert.TryUndo(), ReplayResult::Written);
    EXPECT_EQ(Text(), "modified");
    EXPECT_EQ(m_Revert.TryRedo(), ReplayResult::Written);
    EXPECT_EQ(Text(), "committed");
}

// The user gives the file another name after the revert. The two replays exchange the texts there and make no file at
// the old path.
TEST_F(VcsRevertCommandTests, TheReplaysOfARevertFindTheFileThatTheUserMoved)
{
    using GameEngine::Editor::ReplayResult;
    GameEngine::AssetManager assets;
    GameEngine::Editor::VcsRevertCommand revert(m_File, &assets);
    revert.Do();
    ASSERT_EQ(Text(), "committed");
    const std::filesystem::path moved = m_Dir.Path() / "Garden.scene";
    std::filesystem::rename(m_File, moved);
    const GameEngine::AssetRename move{GameEngine::GUID::Generate(), m_File, moved};
    assets.AssetsRenamed.Invoke(std::span(&move, 1u));

    std::string text;
    EXPECT_EQ(revert.TryUndo(), ReplayResult::Written);
    EXPECT_TRUE(GameEngine::ReadFileTextShared(moved, text));
    EXPECT_EQ(text, "modified");
    EXPECT_EQ(revert.TryRedo(), ReplayResult::Written);
    EXPECT_TRUE(GameEngine::ReadFileTextShared(moved, text));
    EXPECT_EQ(text, "committed");
    EXPECT_FALSE(std::filesystem::exists(m_File));
}

// After the revert, the file is deleted. Another file gets its name and gives it back, and the delete is undone. The undo
// of the revert writes the old text into its own file and not into the other one.
TEST_F(VcsRevertCommandTests, TheUndoOfARevertKeepsAFileThatHadTheNameWhileItsOwnWasDeleted)
{
    GameEngine::AssetManager assets;
    GameEngine::Editor::VcsRevertCommand revert(m_File, &assets);
    revert.Do();
    ASSERT_EQ(Text(), "committed");
    const std::filesystem::path other = m_Dir.Path() / "Garden.scene";
    VcsUpdateAndPushLogTestDetail::WriteTextFile(other, "another");
    GameEngine::Editor::FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&assets, m_File);
    const GameEngine::AssetRename takes{GameEngine::GUID::Generate(), other, m_File};
    const GameEngine::AssetRename givesBack{takes.Guid, m_File, other};
    assets.AssetsRenamed.Invoke(std::span(&takes, 1u));
    assets.AssetsRenamed.Invoke(std::span(&givesBack, 1u));
    deleted.Release();

    EXPECT_EQ(revert.TryUndo(), GameEngine::Editor::ReplayResult::Written);
    EXPECT_EQ(Text(), "modified");
    std::string text;
    EXPECT_TRUE(GameEngine::ReadFileTextShared(other, text));
    EXPECT_EQ(text, "another");
}

// Play Mode's Apply runs the steps of the session again: an edit made after the revert stays.
TEST_F(VcsRevertCommandTests, ARevertThatRunsAgainKeepsTheFile)
{
    m_Revert.Do();
    Edit("edited after the revert");
    m_Revert.Do();
    EXPECT_EQ(Text(), "edited after the revert");
}

// The folder takes no new file, so the old text cannot take the place of the file whole. The file stays as it is, and
// the next undo puts the old text back.
TEST_F(VcsRevertCommandTests, AnUndoOfARevertThatCannotWriteChangesNothing)
{
    using GameEngine::Editor::ReplayResult;
    m_Revert.Do();
    {
        const ScopedNewFilesDenied denied(m_Dir.Path());
        ASSERT_TRUE(denied.IsDenied());
        EXPECT_EQ(m_Revert.TryUndo(), ReplayResult::Refused);
    }
    EXPECT_EQ(Text(), "committed");
    EXPECT_NE(GameEngine::Editor::TestStubs::LastSceneViewNotice().find("\"Yard.scene\" was not changed"),
              std::string::npos)
        << GameEngine::Editor::TestStubs::LastSceneViewNotice();
    EXPECT_EQ(m_Revert.TryUndo(), ReplayResult::Written);
    EXPECT_EQ(Text(), "modified");
}

// The provider reports a failure after it wrote the file, as Git does when a hook of the repository fails. The step
// stays in the history with its text.
TEST_F(VcsRevertCommandTests, AnUndoOfARevertThatFailedAfterItWroteGivesTheTextBack)
{
    m_Vcs.RevertResult = false;
    m_Vcs.FailsAfterTheWrite = true;
    GameEngine::Editor::UndoRedoService history;
    history.Execute(std::make_unique<GameEngine::Editor::VcsRevertCommand>(m_File, /*assets=*/nullptr));
    ASSERT_EQ(Text(), "committed");
    ASSERT_EQ(history.GetUndoCount(), 1u) << "the edits are gone and nothing can bring them back";
    history.Undo();
    EXPECT_EQ(Text(), "modified");
}

// The folder of the file is gone, so the undo has no place for the text. It is passed over, and the steps before it can
// still be undone. The step keeps the text for a folder that is back.
TEST_F(VcsRevertCommandTests, AnUndoOfARevertWhoseFolderIsGoneIsPassedOver)
{
    using GameEngine::Editor::ReplayResult;
    const std::filesystem::path folder = m_Dir.Path() / "Scenes";
    std::filesystem::create_directory(folder);
    GameEngine::Editor::VcsRevertCommand revert{NewModifiedFile(folder), /*assets=*/nullptr};
    revert.Do();
    std::filesystem::remove_all(folder);
    EXPECT_EQ(revert.TryUndo(), ReplayResult::PassedOver);
    EXPECT_FALSE(std::filesystem::exists(folder));

    std::filesystem::create_directory(folder);
    const GameEngine::Editor::HistoryReplayScope agreed({.TakesEachChange = true});
    EXPECT_EQ(revert.TryUndo(), ReplayResult::Written) << "the step dropped the text";
}

// The undo of a revert needs the text that the revert takes out. A file that cannot be read is not reverted.
TEST_F(VcsRevertCommandTests, AFileThatCannotBeReadIsNotReverted)
{
    {
        const ScopedAccessDenied unread(m_File, kReadOfFile);
        ASSERT_TRUE(unread.IsDenied());
        m_Revert.Do();
    }
    EXPECT_EQ(Text(), "modified");
    EXPECT_EQ(m_Revert.TryUndo(), GameEngine::Editor::ReplayResult::PassedOver);
    EXPECT_EQ(Text(), "modified");
}

// A revert that the provider refuses took nothing out of the file: a notice says so, and there is nothing to undo.
TEST_F(VcsRevertCommandTests, ARevertThatFailedSaysSoAndLeavesNoStep)
{
    m_Vcs.RevertResult = false;
    GameEngine::Editor::TestStubs::LastSceneViewNotice().clear();
    GameEngine::Editor::UndoRedoService history;
    history.Execute(std::make_unique<GameEngine::Editor::VcsRevertCommand>(m_File, /*assets=*/nullptr));
    EXPECT_EQ(history.GetUndoCount(), 0u);
    EXPECT_EQ(Text(), "modified");
    EXPECT_NE(GameEngine::Editor::TestStubs::LastSceneViewNotice().find("\"Yard.scene\" was not changed"),
              std::string::npos)
        << GameEngine::Editor::TestStubs::LastSceneViewNotice();
}

TEST(VcsUpdateAndPushLogTests, ContextMenuUpdateSuccessLogsInfoWithoutWarning)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    JobSystem::WorkStealingThreadPool pool{1};
    detail::StubVcsIntegration stub;
    stub.UpdateResult = true;
    GameEngine::Editor::VcsRemoteOperationRunner runner{pool};
    const detail::ScopedRemoteRunnerBinding runnerBinding(runner);

    const detail::ScopedTestModule testModule("VcsUpdateSuccessTestModule", 1);
    GameEngine::Editor::EditorVcsProviderRegistry::Get().RegisterProvider(
        detail::MakeStubDescriptor(stub, "TestVcs", "Sync", /*serverBacked=*/true));

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_vcs_update_ok"));
    const std::filesystem::path assetPath = tempDir.Path() / "Main.scene";
    detail::WriteTextFile(assetPath, "scene\n");

    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowAssetMenu(assetPath, /*isDirectory=*/false, 0.0f, 0.0f, nullptr);

    ASSERT_TRUE(capturedMenu.has_value());
    ASSERT_TRUE(static_cast<bool>(capturedMenu->Invoke));
    const std::optional<std::uint32_t> cmdId = detail::FindCommandIdByPath(*capturedMenu, "TestVcs/Sync");
    ASSERT_TRUE(cmdId.has_value());

    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);
        capturedMenu->Invoke(*cmdId);
        ASSERT_TRUE(detail::WaitForRunnerIdle(runner));
    }

    EXPECT_EQ(stub.UpdateCalls.load(), 1);
    ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe))
        << "engine log capture saw nothing";
    EXPECT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, "TestVcs: Sync completed"));
    EXPECT_TRUE(detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning).empty());
}

TEST(VcsUpdateAndPushLogTests, ContextMenuUpdateEmptyLabelDefaultsToUpdateOnFailureAndSuccess)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    JobSystem::WorkStealingThreadPool pool{1};
    detail::StubVcsIntegration stub;
    GameEngine::Editor::VcsRemoteOperationRunner runner{pool};
    const detail::ScopedRemoteRunnerBinding runnerBinding(runner);

    const detail::ScopedTestModule testModule("VcsUpdateFallbackLabelTestModule", 1);
    auto& registry = GameEngine::Editor::EditorVcsProviderRegistry::Get();
    registry.RegisterProvider(detail::MakeStubDescriptor(stub, "TestVcs", "Pull", /*serverBacked=*/false));

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_vcs_update_fallback"));
    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowDirectoryMenu(tempDir.Path(), 0.0f, 0.0f, nullptr);

    ASSERT_TRUE(capturedMenu.has_value());
    ASSERT_TRUE(static_cast<bool>(capturedMenu->Invoke));
    const std::optional<std::uint32_t> cmdId = detail::FindCommandIdByPath(*capturedMenu, "TestVcs/Pull");
    ASSERT_TRUE(cmdId.has_value());

    // Replace the active provider with an empty UpdateActionLabel before dispatching kCmdVcsUpdate.
    registry.RegisterProvider(detail::MakeStubDescriptor(stub, "TestVcs", "", /*serverBacked=*/false));

    stub.UpdateResult = false;
    std::vector<Logger::LogMessage> failRecords;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&failRecords, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);
        capturedMenu->Invoke(*cmdId);
        ASSERT_TRUE(detail::WaitForRunnerIdle(runner));
    }
    ASSERT_TRUE(detail::HasRecord(failRecords, Logger::LogLevel::Info, detail::kLiveProbe));
    EXPECT_FALSE(detail::HasMessageContaining(failRecords, "completed"));
    const auto failWarnings = detail::FindRecordsAtOrAbove(failRecords, Logger::LogLevel::Warning);
    ASSERT_EQ(failWarnings.size(), 1u);
    EXPECT_NE(failWarnings[0]->Message.find("TestVcs: Update failed"), std::string::npos) << failWarnings[0]->Message;
    EXPECT_NE(failWarnings[0]->Message.find("Check"), std::string::npos) << failWarnings[0]->Message;

    stub.UpdateResult = true;
    std::vector<Logger::LogMessage> okRecords;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&okRecords, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);
        capturedMenu->Invoke(*cmdId);
        ASSERT_TRUE(detail::WaitForRunnerIdle(runner));
    }
    ASSERT_TRUE(detail::HasRecord(okRecords, Logger::LogLevel::Info, detail::kLiveProbe));
    EXPECT_TRUE(detail::HasRecord(okRecords, Logger::LogLevel::Info, "TestVcs: Update completed"));
    EXPECT_TRUE(detail::FindRecordsAtOrAbove(okRecords, Logger::LogLevel::Warning).empty());
}

TEST(VcsUpdateAndPushLogTests, GitPushMenuFailureLogsWarningWithoutSuccess)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path gitExe = GameEngine::GitCommandExecutor::FindGitExecutable();
    if (gitExe.empty())
        GTEST_SKIP() << "these tests run the git executable; install git or put it on PATH";

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_git_push_fail"));
    const std::filesystem::path repoDir = tempDir.Path() / "work";
    std::filesystem::create_directories(repoDir);

    ASSERT_TRUE(detail::RunGit(gitExe, repoDir, {"init", "-q"}));
    ASSERT_TRUE(detail::CommitFile(gitExe, repoDir, "README.txt", "initial\n", "initial"));

    const std::string branch = detail::RunGitOutput(gitExe, repoDir, {"rev-parse", "--abbrev-ref", "HEAD"});
    ASSERT_FALSE(branch.empty());
    const std::filesystem::path unreachableRemote = tempDir.Path() / "missing-remote.git";
    ASSERT_TRUE(
        detail::RunGit(gitExe, repoDir, {"remote", "add", "origin", GameEngine::PathToUtf8(unreachableRemote)}));
    ASSERT_TRUE(detail::RunGit(gitExe, repoDir, {"config", "push.default", "simple"}));
    ASSERT_TRUE(detail::RunGit(gitExe, repoDir, {"config", "branch." + branch + ".remote", "origin"}));
    ASSERT_TRUE(detail::RunGit(gitExe, repoDir, {"config", "branch." + branch + ".merge", "refs/heads/" + branch}));

    JobSystem::WorkStealingThreadPool pool{2};
    GameEngine::VCSStatusPollHost statusPolls{pool};
    const detail::ScopedGitShutdown gitShutdown;
    GameEngine::Editor::VcsRemoteOperationRunner runner{pool};
    const detail::ScopedRemoteRunnerBinding runnerBinding(runner);
    ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, gitExe));

    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    const detail::ScopedTestModule testModule("GitPushFailureTestModule", 1);
    GameEngine::Editor::RegisterGitVcsProvider();

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowDirectoryMenu(repoDir, 0.0f, 0.0f, nullptr);

    ASSERT_TRUE(capturedMenu.has_value());
    ASSERT_TRUE(static_cast<bool>(capturedMenu->Invoke));
    const std::optional<std::uint32_t> pushCmdId = detail::FindCommandIdByPath(*capturedMenu, "Git/Push");
    ASSERT_TRUE(pushCmdId.has_value());

    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);
        capturedMenu->Invoke(*pushCmdId);
        ASSERT_TRUE(detail::WaitForRunnerIdle(runner));
    }

    ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe))
        << "engine log capture saw nothing";
    EXPECT_FALSE(detail::HasMessageContaining(records, "Pushed changes"))
        << "Git Push failure must not log a success message";

    const auto warnings = detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_EQ(warnings[0]->Level, Logger::LogLevel::Warning);
    EXPECT_NE(warnings[0]->Message.find("Git"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("Push"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("failed"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("Check"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("pull"), std::string::npos) << warnings[0]->Message;
}

TEST(VcsUpdateAndPushLogTests, GitPushMenuSuccessLogsInfoWithoutWarning)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path gitExe = GameEngine::GitCommandExecutor::FindGitExecutable();
    if (gitExe.empty())
        GTEST_SKIP() << "these tests run the git executable; install git or put it on PATH";

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_git_push_ok"));
    const std::filesystem::path remoteDir = tempDir.Path() / "remote.git";
    const std::filesystem::path workDir = tempDir.Path() / "work";
    std::filesystem::create_directories(remoteDir);
    std::filesystem::create_directories(workDir);

    ASSERT_TRUE(detail::RunGit(gitExe, remoteDir, {"init", "--bare", "-q"}));
    ASSERT_TRUE(detail::RunGit(gitExe, workDir, {"init", "-q"}));
    ASSERT_TRUE(detail::RunGit(gitExe, workDir, {"config", "push.default", "simple"}));
    ASSERT_TRUE(detail::CommitFile(gitExe, workDir, "README.txt", "initial\n", "initial"));
    ASSERT_TRUE(detail::RunGit(gitExe, workDir, {"remote", "add", "origin", GameEngine::PathToUtf8(remoteDir)}));
    ASSERT_TRUE(detail::RunGit(gitExe, workDir, {"push", "-q", "-u", "origin", "HEAD"}));
    ASSERT_TRUE(detail::CommitFile(gitExe, workDir, "README.txt", "updated\n", "second"));

    const std::string branch = detail::RunGitOutput(gitExe, workDir, {"rev-parse", "--abbrev-ref", "HEAD"});
    const std::string localHead = detail::RunGitOutput(gitExe, workDir, {"rev-parse", "HEAD"});
    ASSERT_FALSE(branch.empty());
    ASSERT_FALSE(localHead.empty());

    JobSystem::WorkStealingThreadPool pool{2};
    GameEngine::VCSStatusPollHost statusPolls{pool};
    const detail::ScopedGitShutdown gitShutdown;
    GameEngine::Editor::VcsRemoteOperationRunner runner{pool};
    const detail::ScopedRemoteRunnerBinding runnerBinding(runner);
    ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(workDir, statusPolls, gitExe));

    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    const detail::ScopedTestModule testModule("GitPushSuccessTestModule", 1);
    GameEngine::Editor::RegisterGitVcsProvider();

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowDirectoryMenu(workDir, 0.0f, 0.0f, nullptr);

    ASSERT_TRUE(capturedMenu.has_value());
    ASSERT_TRUE(static_cast<bool>(capturedMenu->Invoke));
    const std::optional<std::uint32_t> pushCmdId = detail::FindCommandIdByPath(*capturedMenu, "Git/Push");
    ASSERT_TRUE(pushCmdId.has_value());

    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);
        capturedMenu->Invoke(*pushCmdId);
        ASSERT_TRUE(detail::WaitForRunnerIdle(runner));
    }

    ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe))
        << "engine log capture saw nothing";
    EXPECT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, "Git: Pushed changes"));
    EXPECT_TRUE(detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning).empty());
    EXPECT_EQ(detail::RunGitOutput(gitExe, remoteDir, {"rev-parse", "refs/heads/" + branch}), localHead)
        << "the remote branch did not receive the pushed commit";
}

TEST(VcsUpdateAndPushLogTests, GitCommandExecutorDisablesTerminalPrompts)
{
    const std::filesystem::path probe = GameEngine::VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty()) << "could not resolve this executable's own path";
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const GameEngine::Testing::ScopedEnvVar clearPrompt("GIT_TERMINAL_PROMPT", "");
    const GameEngine::Testing::ScopedEnvVar clearGcm("GCM_INTERACTIVE", "");
    const GameEngine::Testing::ScopedEnvVar stubMode("GE_TEST_VCS_STUB_MODE", "env");

    const GameEngine::GitCommandExecutor::Result result =
        GameEngine::GitCommandExecutor::Execute(probe, probe.parent_path(), {"push"}, true);
    ASSERT_TRUE(result.success) << result.error;
    EXPECT_NE(result.output.find("[GIT_TERMINAL_PROMPT=0]"), std::string::npos) << result.output;
    EXPECT_NE(result.output.find("[GCM_INTERACTIVE=never]"), std::string::npos) << result.output;
}

TEST(VcsUpdateAndPushLogTests, GitPushAuthFailureLogsCredentialHelperGuidance)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path probe = GameEngine::VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty());
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_git_push_auth"));
    const std::filesystem::path repoDir = tempDir.Path() / "work";
    std::filesystem::create_directories(repoDir / ".git");

    const GameEngine::Testing::ScopedEnvVar stubMode("GE_TEST_VCS_STUB_MODE", "auth-fail");

    JobSystem::WorkStealingThreadPool pool{2};
    GameEngine::VCSStatusPollHost statusPolls{pool};
    const detail::ScopedGitShutdown gitShutdown;
    GameEngine::Editor::VcsRemoteOperationRunner runner{pool};
    const detail::ScopedRemoteRunnerBinding runnerBinding(runner);
    ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, probe));

    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    const detail::ScopedTestModule testModule("GitPushAuthFailTestModule", 1);
    GameEngine::Editor::RegisterGitVcsProvider();

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowDirectoryMenu(repoDir, 0.0f, 0.0f, nullptr);
    ASSERT_TRUE(capturedMenu.has_value());
    const std::optional<std::uint32_t> pushCmdId = detail::FindCommandIdByPath(*capturedMenu, "Git/Push");
    ASSERT_TRUE(pushCmdId.has_value());

    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);
        capturedMenu->Invoke(*pushCmdId);
        ASSERT_TRUE(detail::WaitForRunnerIdle(runner));
    }

    ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe));
    const auto warnings = detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0]->Message.find("Run `git push` once in a terminal"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("credential helper"), std::string::npos) << warnings[0]->Message;
    EXPECT_NE(warnings[0]->Message.find("SSH"), std::string::npos) << warnings[0]->Message;
}

TEST(VcsUpdateAndPushLogTests, GitPushMenuDoesNotBlockUiThreadWhileGitRuns)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path probe = GameEngine::VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty());
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_git_push_async"));
    const std::filesystem::path repoDir = tempDir.Path() / "work";
    const std::filesystem::path pidFile = tempDir.Path() / "push-pids.txt";
    std::filesystem::create_directories(repoDir / ".git");

    const detail::ScopedLingeringStub lingeringStub(pidFile);

    JobSystem::WorkStealingThreadPool pool{2};
    GameEngine::VCSStatusPollHost statusPolls{pool};
    const detail::ScopedGitShutdown gitShutdown;
    GameEngine::Editor::VcsRemoteOperationRunner runner{pool};
    const detail::ScopedRemoteRunnerBinding runnerBinding(runner);
    ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, probe));

    GameEngine::Editor::StatusBarItemRegistry statusBar;
    GameEngine::Editor::RegisterVcsRemoteOperationStatusItem(statusBar);
    auto barRoot = detail::MakeStatusBarRoot();
    statusBar.Update(std::chrono::milliseconds(0), barRoot.get());

    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    const detail::ScopedTestModule testModule("GitPushAsyncTestModule", 1);
    GameEngine::Editor::RegisterGitVcsProvider();

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowDirectoryMenu(repoDir, 0.0f, 0.0f, nullptr);
    ASSERT_TRUE(capturedMenu.has_value());
    const std::optional<std::uint32_t> pushCmdId = detail::FindCommandIdByPath(*capturedMenu, "Git/Push");
    ASSERT_TRUE(pushCmdId.has_value());

    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);

        // The stand-in git outlives the hang guard: a call that waits for git or for a worker does not return
        // before the guard.
        EXPECT_TRUE(GameEngine::Tests::EndsWithEveryWorkerHeld(pool, [&capturedMenu, &pushCmdId, &runner] {
            capturedMenu->Invoke(*pushCmdId);
            EXPECT_TRUE(runner.GetStatus().Running);
        }));

        const std::optional<GameEngine::VCSTestSupport::ChildTreePids> pids =
            GameEngine::VCSTestSupport::WaitForPidFile(pidFile, GameEngine::Tests::kHangGuard);
        ASSERT_TRUE(pids.has_value()) << "background git push did not start in time";
        GameEngine::VCSTestSupport::WatchedProcess child(pids->Child);
        GameEngine::VCSTestSupport::WatchedProcess grandchild(pids->Grandchild);

        EXPECT_TRUE(runner.GetStatus().Running);
        statusBar.Update(GameEngine::Editor::StatusBarItemRegistry::kPollInterval, barRoot.get());
        auto* const statusLabel = dynamic_cast<GameEngine::Label*>(
            barRoot->FindById(GameEngine::HashStringId("StatusBarItem.VcsRemoteOperation")));
        ASSERT_NE(statusLabel, nullptr);
        EXPECT_FALSE(statusLabel->HasClass("hidden"));
        EXPECT_EQ(statusLabel->GetText(), "Git: Pushing... (Cancel)");

        // A second overlapping Push while the first is in flight is rejected without starting another process.
        capturedMenu->Invoke(*pushCmdId);

        // Activating the status bar item cancels the running push and terminates its process tree.
        const auto cancelStart = std::chrono::steady_clock::now();
        detail::ActivateElementByEnter(*statusLabel);
        EXPECT_TRUE(runner.GetStatus().Canceling);
        statusBar.Update(GameEngine::Editor::StatusBarItemRegistry::kPollInterval, barRoot.get());
        EXPECT_EQ(statusLabel->GetText(), "Git: Canceling Push...");

        EXPECT_TRUE(child.WaitUntilDead(GameEngine::Tests::kHangGuard)) << "push child survived cancel";
        EXPECT_TRUE(grandchild.WaitUntilDead(GameEngine::Tests::kHangGuard)) << "push grandchild survived cancel";
        runner.CancelAndWait();
        EXPECT_LT(std::chrono::steady_clock::now() - cancelStart, GameEngine::Tests::kHangGuard)
            << "the cancel waited for the push; this bound is a hang guard";
        EXPECT_FALSE(runner.GetStatus().Running);

        statusBar.Update(GameEngine::Editor::StatusBarItemRegistry::kPollInterval, barRoot.get());
        EXPECT_TRUE(statusLabel->HasClass("hidden"));
        EXPECT_TRUE(statusLabel->GetText().empty());
    }

    ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe));
    EXPECT_TRUE(detail::HasMessageContaining(records, "already in progress"));
    EXPECT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, "Git: Push was canceled."));
    EXPECT_FALSE(detail::HasMessageContaining(records, "Pushed changes"));
    EXPECT_TRUE(detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning).empty());
}

TEST(VcsUpdateAndPushLogTests, GitPullMenuDoesNotBlockUiThreadWhileGitRuns)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path probe = GameEngine::VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty());
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_git_pull_async"));
    const std::filesystem::path repoDir = tempDir.Path() / "work";
    const std::filesystem::path pidFile = tempDir.Path() / "pull-pids.txt";
    std::filesystem::create_directories(repoDir / ".git");

    const detail::ScopedLingeringStub lingeringStub(pidFile);

    JobSystem::WorkStealingThreadPool pool{2};
    GameEngine::VCSStatusPollHost statusPolls{pool};
    const detail::ScopedGitShutdown gitShutdown;
    GameEngine::Editor::VcsRemoteOperationRunner runner{pool};
    const detail::ScopedRemoteRunnerBinding runnerBinding(runner);
    ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, probe));

    GameEngine::Editor::StatusBarItemRegistry statusBar;
    GameEngine::Editor::RegisterVcsRemoteOperationStatusItem(statusBar);
    auto barRoot = detail::MakeStatusBarRoot();
    statusBar.Update(std::chrono::milliseconds(0), barRoot.get());

    const detail::ScopedBackendGuard backend(GameEngine::ContextMenuBackend::BuiltIn);
    const detail::ScopedTestModule testModule("GitPullAsyncTestModule", 1);
    GameEngine::Editor::RegisterGitVcsProvider();

    std::optional<GameEngine::InterceptableContextMenu::Capture> capturedMenu;
    const detail::ScopedMenuInterceptor interceptor(
        [&capturedMenu](GameEngine::InterceptableContextMenu::Capture&& capture) {
            capturedMenu = std::move(capture);
            return true;
        });

    GameEngine::EditorContextMenu menu(detail::FakeWindow());
    menu.ShowDirectoryMenu(repoDir, 0.0f, 0.0f, nullptr);
    ASSERT_TRUE(capturedMenu.has_value());
    const std::optional<std::uint32_t> pullCmdId = detail::FindCommandIdByPath(*capturedMenu, "Git/Pull");
    ASSERT_TRUE(pullCmdId.has_value());

    std::vector<Logger::LogMessage> records;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture logCapture(&records, Logger::LogLevel::Info);
        Logger::Log::Info("{}", detail::kLiveProbe);

        // The stand-in git outlives the hang guard: a call that waits for git or for a worker does not return
        // before the guard.
        EXPECT_TRUE(GameEngine::Tests::EndsWithEveryWorkerHeld(pool, [&capturedMenu, &pullCmdId, &runner] {
            capturedMenu->Invoke(*pullCmdId);
            EXPECT_TRUE(runner.GetStatus().Running);
        }));

        const std::optional<GameEngine::VCSTestSupport::ChildTreePids> pids =
            GameEngine::VCSTestSupport::WaitForPidFile(pidFile, GameEngine::Tests::kHangGuard);
        ASSERT_TRUE(pids.has_value()) << "background git pull did not start in time";
        GameEngine::VCSTestSupport::WatchedProcess child(pids->Child);
        GameEngine::VCSTestSupport::WatchedProcess grandchild(pids->Grandchild);

        statusBar.Update(GameEngine::Editor::StatusBarItemRegistry::kPollInterval, barRoot.get());
        auto* const statusLabel = dynamic_cast<GameEngine::Label*>(
            barRoot->FindById(GameEngine::HashStringId("StatusBarItem.VcsRemoteOperation")));
        ASSERT_NE(statusLabel, nullptr);
        EXPECT_EQ(statusLabel->GetText(), "Git: Pulling... (Cancel)");

        runner.CancelAndWait();
        EXPECT_TRUE(child.WaitUntilDead(GameEngine::Tests::kHangGuard)) << "pull child survived cancel";
        EXPECT_TRUE(grandchild.WaitUntilDead(GameEngine::Tests::kHangGuard)) << "pull grandchild survived cancel";
        EXPECT_FALSE(runner.GetStatus().Running);
    }

    ASSERT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, detail::kLiveProbe));
    EXPECT_TRUE(detail::HasRecord(records, Logger::LogLevel::Info, "Git: Pull was canceled."));
    EXPECT_FALSE(detail::HasMessageContaining(records, "completed"));
    EXPECT_TRUE(detail::FindRecordsAtOrAbove(records, Logger::LogLevel::Warning).empty());
}

TEST(VcsUpdateAndPushLogTests, GitPushAndPullRespectTimeoutAndExternalCancelFlag)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path probe = GameEngine::VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty());
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_git_timeout_cancel"));
    const std::filesystem::path repoDir = tempDir.Path() / "work";
    std::filesystem::create_directories(repoDir / ".git");

    // The time limit of GitCommandExecutor::Execute (background Fetch sets one) ends git, its child and its grandchild.
    {
        const std::filesystem::path pidFile = tempDir.Path() / "timeout-pids.txt";
        const detail::ScopedLingeringStub lingeringStub(pidFile);

        const auto push = [&probe, &repoDir](std::chrono::milliseconds limit) {
            GameEngine::GitCommandExecutor::Result result =
                GameEngine::GitCommandExecutor::Execute(probe, repoDir, {"push"}, true, limit);
            EXPECT_NE(result.error.find(std::to_string(limit.count()) + " ms"), std::string::npos) << result.error;
            return result;
        };
        constexpr std::chrono::milliseconds kFirstLimit{300};
        EXPECT_TRUE(GameEngine::VCSTestSupport::TimeLimitEndsTheChildTree(pidFile, kFirstLimit, push));
    }

    // External cancel flag on Pull terminates child and grandchild.
    {
        const std::filesystem::path pidFile = tempDir.Path() / "cancel-pull-pids.txt";
        const detail::ScopedLingeringStub lingeringStub(pidFile);
        JobSystem::WorkStealingThreadPool pool{2};
        GameEngine::VCSStatusPollHost statusPolls{pool};
        const detail::ScopedGitShutdown gitShutdown;
        ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, probe));

        std::atomic<bool> cancelFlag{false};
        GameEngine::VCSOperationResult pullResult;
        JobSystem::TaskHandle task = pool.Submit([&cancelFlag, &pullResult]() {
            pullResult = GameEngine::GitIntegration::GetInstance().Pull(cancelFlag);
        });
        struct JoinOnExit
        {
            std::atomic<bool>& Cancel;
            JobSystem::TaskHandle& Task;
            ~JoinOnExit()
            {
                Cancel.store(true, std::memory_order_release);
                if (Task.IsValid())
                    Task.Wait();
            }
        } joinGuard{cancelFlag, task};

        const auto pids = GameEngine::VCSTestSupport::WaitForPidFile(pidFile, GameEngine::Tests::kHangGuard);
        ASSERT_TRUE(pids.has_value());
        GameEngine::VCSTestSupport::WatchedProcess child(pids->Child);
        GameEngine::VCSTestSupport::WatchedProcess grandchild(pids->Grandchild);

        cancelFlag.store(true, std::memory_order_release);
        task.Wait();

        EXPECT_EQ(pullResult.Outcome, GameEngine::VCSOperationOutcome::Canceled);
        EXPECT_EQ(pullResult.Message, "Git: Pull was canceled.");
        EXPECT_TRUE(child.WaitUntilDead(GameEngine::Tests::kHangGuard));
        EXPECT_TRUE(grandchild.WaitUntilDead(GameEngine::Tests::kHangGuard));
    }

    // Auth failure on Pull (HTTPS prompt-disabled and SSH permission denied) names terminal sign-in, credential helper, and SSH.
    for (const char* authMode : {"auth-fail", "permission-denied"})
    {
        const GameEngine::Testing::ScopedEnvVar stubMode("GE_TEST_VCS_STUB_MODE", authMode);
        JobSystem::WorkStealingThreadPool pool{0};
        GameEngine::VCSStatusPollHost statusPolls{pool};
        const detail::ScopedGitShutdown gitShutdown;
        ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, probe));

        const std::atomic<bool> cancelFlag{false};
        const GameEngine::VCSOperationResult result = GameEngine::GitIntegration::GetInstance().Pull(cancelFlag);
        EXPECT_EQ(result.Outcome, GameEngine::VCSOperationOutcome::Failed) << authMode;
        EXPECT_NE(result.Message.find("authentication"), std::string::npos) << authMode << ": " << result.Message;
        EXPECT_NE(result.Message.find("Run `git pull` once in a terminal"), std::string::npos)
            << authMode << ": " << result.Message;
        EXPECT_NE(result.Message.find("credential helper"), std::string::npos) << authMode << ": " << result.Message;
        EXPECT_NE(result.Message.find("SSH"), std::string::npos) << authMode << ": " << result.Message;
    }

    // Local filesystem Permission denied (EACCES) must keep the error detail and not misclassify as auth failure.
    {
        const GameEngine::Testing::ScopedEnvVar stubMode("GE_TEST_VCS_STUB_MODE", "local-permission-denied");
        JobSystem::WorkStealingThreadPool pool{0};
        GameEngine::VCSStatusPollHost statusPolls{pool};
        const detail::ScopedGitShutdown gitShutdown;
        ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, probe));

        const std::atomic<bool> cancelFlag{false};
        const GameEngine::VCSOperationResult result = GameEngine::GitIntegration::GetInstance().Pull(cancelFlag);
        EXPECT_EQ(result.Outcome, GameEngine::VCSOperationOutcome::Failed);
        EXPECT_NE(result.Message.find("unable to unlink old"), std::string::npos) << result.Message;
        EXPECT_EQ(result.Message.find("credential helper"), std::string::npos) << result.Message;
        EXPECT_EQ(result.Message.find("SSH"), std::string::npos) << result.Message;
    }

    // Both Push and Pull propagate GIT_TERMINAL_PROMPT=0 and GCM_INTERACTIVE=never to the git process.
    for (const bool isPush : {true, false})
    {
        const std::filesystem::path envOut = tempDir.Path() / (isPush ? "push-env.txt" : "pull-env.txt");
        const GameEngine::Testing::ScopedEnvVar clearPrompt("GIT_TERMINAL_PROMPT", "");
        const GameEngine::Testing::ScopedEnvVar clearGcm("GCM_INTERACTIVE", "");
        const GameEngine::Testing::ScopedEnvVar stubMode("GE_TEST_VCS_STUB_MODE", "env");
        const GameEngine::Testing::ScopedEnvVar stubOut("GE_TEST_VCS_STUB_OUT", GameEngine::PathToUtf8(envOut));
        JobSystem::WorkStealingThreadPool pool{0};
        GameEngine::VCSStatusPollHost statusPolls{pool};
        const detail::ScopedGitShutdown gitShutdown;
        ASSERT_TRUE(GameEngine::GitIntegration::GetInstance().Initialize(repoDir, statusPolls, probe));

        const std::atomic<bool> cancelFlag{false};
        const GameEngine::VCSOperationResult result =
            isPush ? GameEngine::GitIntegration::GetInstance().Push(cancelFlag)
                   : GameEngine::GitIntegration::GetInstance().Pull(cancelFlag);
        ASSERT_TRUE(result.Succeeded()) << result.Message;
        GameEngine::String capturedEnv;
        ASSERT_TRUE(GameEngine::ReadFileTextShared(envOut, capturedEnv));
        EXPECT_NE(capturedEnv.find("[GIT_TERMINAL_PROMPT=0]"), GameEngine::String::npos) << capturedEnv;
        EXPECT_NE(capturedEnv.find("[GCM_INTERACTIVE=never]"), GameEngine::String::npos) << capturedEnv;
    }
}

TEST(VcsUpdateAndPushLogTests, NonGitProviderUpdateHonorsCancelFlagAndTerminatesProcessTree)
{
    namespace detail = VcsUpdateAndPushLogTestDetail;
    const std::filesystem::path probe = GameEngine::VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty());
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_svn_cancel_update"));
    const std::filesystem::path repoDir = tempDir.Path() / "work";
    const std::filesystem::path pidFile = tempDir.Path() / "svn-pids.txt";
    std::filesystem::create_directories(repoDir / ".svn");

    const detail::ScopedLingeringStub lingeringStub(pidFile);

    JobSystem::WorkStealingThreadPool pool{2};
    GameEngine::VCSStatusPollHost statusPolls{pool};
    struct ScopedSvnShutdown
    {
        ~ScopedSvnShutdown() { GameEngine::SVNIntegration::GetInstance().Shutdown(); }
    } svnShutdown;
    ASSERT_TRUE(GameEngine::SVNIntegration::GetInstance().Initialize(repoDir, statusPolls, probe));

    std::atomic<bool> cancelFlag{false};
    GameEngine::VCSOperationResult updateResult;
    GameEngine::IVCSIntegration& vcs = GameEngine::SVNIntegration::GetInstance();
    JobSystem::TaskHandle task = pool.Submit([&vcs, &cancelFlag, &updateResult]() {
        updateResult = vcs.Update(cancelFlag);
    });
    struct JoinOnExit
    {
        std::atomic<bool>& Cancel;
        JobSystem::TaskHandle& Task;
        ~JoinOnExit()
        {
            Cancel.store(true, std::memory_order_release);
            if (Task.IsValid())
                Task.Wait();
        }
    } joinGuard{cancelFlag, task};

    const auto pids = GameEngine::VCSTestSupport::WaitForPidFile(pidFile, GameEngine::Tests::kHangGuard);
    ASSERT_TRUE(pids.has_value()) << "SVN update stand-in did not start in time";
    GameEngine::VCSTestSupport::WatchedProcess child(pids->Child);
    GameEngine::VCSTestSupport::WatchedProcess grandchild(pids->Grandchild);

    const auto cancelStart = std::chrono::steady_clock::now();
    cancelFlag.store(true, std::memory_order_release);
    task.Wait();
    EXPECT_LT(std::chrono::steady_clock::now() - cancelStart, GameEngine::Tests::kHangGuard)
        << "the cancel waited for the update; this bound is a hang guard";
    EXPECT_EQ(updateResult.Outcome, GameEngine::VCSOperationOutcome::Canceled);
    EXPECT_TRUE(child.WaitUntilDead(GameEngine::Tests::kHangGuard));
    EXPECT_TRUE(grandchild.WaitUntilDead(GameEngine::Tests::kHangGuard));
}

TEST(VcsUpdateAndPushLogTests, NonGitProviderUpdateMapsExplicitTimeoutToTimedOutOutcomeAndMessage)
{
    const std::filesystem::path probe = GameEngine::VCSTestSupport::ProcessStreamProbePath();
    ASSERT_FALSE(probe.empty());
    ASSERT_TRUE(std::filesystem::exists(probe)) << probe.string();

    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_vcs_run_remote_timeout"));

    class TimedOutStubIntegration final : public GameEngine::IVCSIntegration
    {
      public:
        TimedOutStubIntegration(std::filesystem::path probePath, std::filesystem::path workingDir)
            : m_ProbePath(std::move(probePath))
            , m_WorkingDir(std::move(workingDir))
        {
        }

        bool Initialize(const std::filesystem::path&, GameEngine::VCSStatusPollHost&,
                        const std::filesystem::path&) override
        {
            return true;
        }
        void Shutdown() override {}
        bool IsAvailable() const override { return true; }
        bool IsRepository() const override { return true; }
        GameEngine::VCSFileStatus GetFileStatus(const std::filesystem::path&) override
        {
            return GameEngine::VCSFileStatus::Clean;
        }
        bool Add(const std::filesystem::path&) override { return true; }
        bool Remove(const std::filesystem::path&) override { return true; }
        bool Move(const std::filesystem::path&, const std::filesystem::path&) override { return true; }
        bool Commit(const std::string&) override { return true; }
        GameEngine::VCSOperationResult Update(const std::atomic<bool>& cancelFlag) override
        {
            return GameEngine::VCS::RunRemoteCommand(
                cancelFlag,
                [this]() {
                    return GameEngine::VCSCommandExecutor::Execute(
                               m_ProbePath, m_WorkingDir,
                               {"linger", std::to_string(GameEngine::VCSTestSupport::kOutlivesTheHangGuard.count())},
                               true, {}, std::chrono::milliseconds(300))
                        .success;
                },
                "TestVcs: Update");
        }
        bool Revert(const std::filesystem::path&) override { return true; }
        bool IsIgnored(const std::filesystem::path&) override { return false; }
        void RefreshStatus(const std::filesystem::path&) override {}
        std::filesystem::path GetRepositoryRoot() const override { return m_WorkingDir; }
        std::string GetCurrentBranch() const override { return "main"; }
        std::vector<GameEngine::VCSLogEntry> GetLog(const std::filesystem::path&, int) override { return {}; }
        std::filesystem::path GetExecutable() const override { return m_ProbePath; }
        void SetStatusChangedCallback(StatusChangedCallback) override {}

      private:
        std::filesystem::path m_ProbePath;
        std::filesystem::path m_WorkingDir;
    };

    TimedOutStubIntegration stub(probe, tempDir.Path());
    GameEngine::IVCSIntegration& vcs = stub;
    const std::atomic<bool> cancelFlag{false};

    const auto start = std::chrono::steady_clock::now();
    const GameEngine::VCSOperationResult result = vcs.Update(cancelFlag);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_EQ(result.Outcome, GameEngine::VCSOperationOutcome::TimedOut);
    EXPECT_LT(elapsed, GameEngine::Tests::kHangGuard) << "the update was not ended; this bound is a hang guard";
    EXPECT_EQ(result.Message, "TestVcs: Update timed out after 300 ms and was stopped.");
    EXPECT_EQ(result.Message.find("network"), std::string::npos) << result.Message;
}

#if !defined(NDEBUG)
TEST(VcsRemoteOperationRunnerDeathTest, RunWithoutBoundRunnerAsserts)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    auto runUnbound = []() {
        GameEngine::Editor::EditorVcsProviderRegistry::Get().SetRemoteOperationRunner(nullptr);
        GameEngine::Editor::VcsRemoteOperationRequest request;
        request.ProviderName = "TestVcs";
        request.ActionLabel = "Update";
        request.Execute = [](const std::atomic<bool>&) {
            return GameEngine::VCSOperationResult{GameEngine::VCSOperationOutcome::Succeeded, {}};
        };
        (void)GameEngine::Editor::RunVcsRemoteOperation(std::move(request));
    };
    ASSERT_DEATH(runUnbound(), "bound VcsRemoteOperationRunner");
}
#endif
