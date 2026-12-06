#pragma once

#include "AiAssistantSettings.h"
#include "AssistantTestRunGuard.h"
#include "Providers/ClaudeSessionProvider.h"
#include "Providers/CodexSessionProvider.h"
#include "ScopedEnvironmentVariable.h"
#include "TestTempDir.h"

#include <filesystem>
#include <string_view>

namespace GameEngine
{
/// Points the editor preferences at a fresh folder of its own for one test. Each program
/// path names a missing file in that folder, so a check never finds an installed program on
/// PATH. A test that runs a program sets the path of the fake.
class ScopedPreferencesRoot
{
public:
    ScopedPreferencesRoot()
        : m_Root(TestUtils::MakeUniqueTempDirectory("AiAssistantTestPreferences"))
        , m_Variable("GE_EDITOR_USER_DATA_ROOT", m_Root.Path().string().c_str())
    {
        const std::filesystem::path missing = m_Root.Path() / "missing-programs";
        AiAssistantSettings::SetClaudeExecutable((missing / ClaudeSessionProvider::kDefaultExecutable).string());
        AiAssistantSettings::SetCodexExecutable((missing / CodexSessionProvider::kDefaultExecutable).string());
        AiAssistantSettings::SetNodeExecutable((missing / "node").string());
    }

    ScopedPreferencesRoot(const ScopedPreferencesRoot&) = delete;
    ScopedPreferencesRoot& operator=(const ScopedPreferencesRoot&) = delete;

    /// The folder `name` in this root for the test's own files, created if it is missing; it is
    /// removed with the root.
    std::filesystem::path Folder(std::string_view name) const
    {
        const std::filesystem::path folder = m_Root.Path() / name;
        std::filesystem::create_directories(folder);
        return folder;
    }

private:
    TestUtils::ScopedTempDir m_Root;
    ScopedEnvironmentVariable m_Variable;
};
} // namespace GameEngine
