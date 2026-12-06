#pragma once

#include "AgentSessionState.h"
#include "Providers/ApiKeyStore.h"
#include "Providers/ClaudeApiProvider.h"
#include "ScopedEnvironmentVariable.h"
#include "TestTempDir.h"

#include "Core/Engine.h"
#include "Platform/SecretStore.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <gtest/gtest.h>

namespace GameEngine
{
/// For the whole run, the editor's user data root is a guard folder, so no test reaches the real files.
/// A write, or a load of Preferences.json, leaves a file there, and any entry after a test fails that
/// test. A read in a folder that does not exist leaves no file.
class AssistantTestRunGuard final : public testing::EmptyTestEventListener
{
public:
    void OnTestProgramStart(const testing::UnitTest&) override
    {
        m_Root.emplace(TestUtils::MakeUniqueTempDirectory("AiAssistantUnscopedPreferences"));
        m_Variable.emplace("GE_EDITOR_USER_DATA_ROOT", m_Root->Path().string().c_str());
        // A program starts in the workspace root, and an empty root is refused, so the run has one
        // root that exists. A fixture that sets the root sets this one back.
        m_Workspace.emplace(TestUtils::MakeUniqueTempDirectory("AiAssistantTestWorkspace"));
        EngineCore::GetInstance().SetWorkspaceRoot(m_Workspace->Path());
        // The system credential store is never reached: until a test installs a FakeApiKeyStore,
        // the API key connection reads a store that fails the test.
        AgentSessionState::Get().UseApiConnectionForTesting(ApiKeyStore(RefusingKeyStore()),
                                                            std::string(ClaudeApiProvider::kModelsEndpoint));
    }

    void OnTestEnd(const testing::TestInfo&) override
    {
        const std::string entries = Entries();
        if (entries.empty())
            return;
        ADD_FAILURE() << "The test reached the editor's user data outside a ScopedPreferencesRoot; it left:"
                      << entries << "\nGive the test a ScopedPreferencesRoot for its whole length.";
        std::error_code error;
        std::filesystem::remove_all(m_Root->Path(), error);
        std::filesystem::create_directories(m_Root->Path(), error);
    }

    /// A write after the last test fails the run. This is the last event before the result and
    /// the XML report are written.
    void OnEnvironmentsTearDownEnd(const testing::UnitTest&) override
    {
        const std::string entries = Entries();
        if (!entries.empty())
            ADD_FAILURE() << "After the last test, the editor's user data was reached outside a "
                             "ScopedPreferencesRoot; it left:"
                          << entries << "\nLook for a thread that outlives its test.";
    }

    void OnTestProgramEnd(const testing::UnitTest&) override
    {
        m_Variable.reset();
        m_Root.reset();
        m_Workspace.reset();
    }

private:
    static constexpr const char* kKeyStoreFailure =
        "The test reached the credential store; install a FakeApiKeyStore with UseApiConnectionForTesting first.";

    static Platform::SecretStoreStatus RefuseStore(std::string_view, std::string_view)
    {
        ADD_FAILURE() << kKeyStoreFailure;
        return Platform::SecretStoreStatus::Failed;
    }
    static Platform::SecretReadResult RefuseRead(std::string_view)
    {
        ADD_FAILURE() << kKeyStoreFailure;
        return {.Status = Platform::SecretStoreStatus::Failed};
    }
    static Platform::SecretStoreStatus RefuseDelete(std::string_view)
    {
        ADD_FAILURE() << kKeyStoreFailure;
        return Platform::SecretStoreStatus::Failed;
    }
    // A credential store whose every call fails the test that makes it.
    static ApiKeyStore::Backend RefusingKeyStore()
    {
        return {.Store = RefuseStore, .Read = RefuseRead, .Delete = RefuseDelete, .StoreName = "no store (test run)"};
    }

    // The entries of the guard folder, one per line, relative to it; empty when there is none.
    std::string Entries() const
    {
        const std::filesystem::path& root = m_Root->Path();
        std::string entries;
        std::error_code error;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root, error))
            entries += "\n  " + std::filesystem::relative(entry.path(), root, error).generic_string();
        return entries;
    }

    std::optional<TestUtils::ScopedTempDir> m_Root;
    std::optional<ScopedEnvironmentVariable> m_Variable;
    std::optional<TestUtils::ScopedTempDir> m_Workspace;
};

/// Registers the guard once per test executable that includes this header.
inline const bool kAssistantTestRunGuardRegistered =
    (testing::UnitTest::GetInstance()->listeners().Append(new AssistantTestRunGuard), true);
} // namespace GameEngine
