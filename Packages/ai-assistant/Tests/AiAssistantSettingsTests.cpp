#include "AiAssistantSettings.h"
#include "Providers/ClaudeSessionProvider.h"
#include "Providers/CodexSessionProvider.h"
#include "ScopedEnvironmentVariable.h"
#include "ScopedPreferencesRoot.h"

#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Settings/SettingsStore.h"
#include "Platform/Process.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
// The setup page asks for the assistant, then the method: Claude has two methods, Codex one,
// and every connection's name reads "Assistant (Method)".
TEST(AiAssistantSettingsTests, EachAssistantOffersItsMethodsUnderAssistantMethodNames)
{
    std::vector<std::string_view> assistants;
    for (const AiAssistantSettings::AssistantChoice& choice : AiAssistantSettings::AssistantChoices())
        assistants.push_back(choice.Name);
    EXPECT_EQ(assistants, (std::vector<std::string_view>{"Claude", "Codex"}));

    const std::vector<AiAssistantSettings::ProviderChoice> claude = AiAssistantSettings::MethodChoices("Claude");
    ASSERT_EQ(claude.size(), 2u);
    EXPECT_EQ(claude[0].Id, "claude-session") << "Subscription first: choosing Claude selects it";
    EXPECT_EQ(claude[1].Id, "claude-api");
    ASSERT_EQ(AiAssistantSettings::MethodChoices("Codex").size(), 1u);
    EXPECT_TRUE(AiAssistantSettings::MethodChoices("Local LLM").empty());

    for (const AiAssistantSettings::ProviderChoice& choice : AiAssistantSettings::ProviderChoices())
    {
        EXPECT_EQ(choice.Label, std::string(choice.Assistant) + " (" + std::string(choice.Method) + ")");
        EXPECT_EQ(AiAssistantSettings::ProviderChoiceOf(choice.Id).Id, choice.Id);
    }
}

// One stored value holds both choices: choosing an assistant stores its first method, and an
// assistant without a connection changes nothing.
TEST(AiAssistantSettingsTests, ChoosingAnAssistantStoresItsFirstMethod)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetProvider("claude-api");
    EXPECT_EQ(AiAssistantSettings::ProviderChoiceOf(AiAssistantSettings::Provider()).Assistant, "Claude");

    AiAssistantSettings::SetAssistant("Claude");
    EXPECT_EQ(AiAssistantSettings::Provider(), "claude-api") << "the shown assistant keeps its method";
    AiAssistantSettings::SetAssistant("Codex");
    EXPECT_EQ(AiAssistantSettings::Provider(), "codex-session");
    const uint64_t generation = AiAssistantSettings::ProviderGeneration();
    AiAssistantSettings::SetAssistant("Local LLM");
    EXPECT_EQ(AiAssistantSettings::Provider(), "codex-session");
    EXPECT_EQ(AiAssistantSettings::ProviderGeneration(), generation);
    AiAssistantSettings::SetAssistant("Claude");
    EXPECT_EQ(AiAssistantSettings::Provider(), "claude-session");
}

// The page's rows live in its layout, so the category's search words name them: a search for
// a row's label still finds the page.
TEST(AiAssistantSettingsTests, TheSearchWordsNameEveryRowOfThePage)
{
    const Editor::SettingsCategoryDescriptor category = AiAssistantSettings::BuildCategory();
    EXPECT_TRUE(category.CreateContent);
    for (const char* row : {"claude code executable", "codex executable", "node executable", "model", "effort",
                            "mode for new conversations", "hold the microphone to speak",
                            "send when the microphone stops"})
        EXPECT_NE(category.SearchKeywords.find(row), std::string::npos) << row;
}

// An executable changed on the page moves the setup generation once, so the page and the
// panel check again; storing the same path again moves nothing.
TEST(AiAssistantSettingsTests, ANewExecutableAsksForANewCheck)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetClaudeExecutable("C:/Tools/claude.exe");
    const uint64_t generation = AiAssistantSettings::SetupGeneration();
    AiAssistantSettings::SetClaudeExecutable("C:/Tools/claude.exe");
    EXPECT_EQ(AiAssistantSettings::SetupGeneration(), generation);
    AiAssistantSettings::SetNodeExecutable("C:/Tools/node.exe");
    EXPECT_EQ(AiAssistantSettings::SetupGeneration(), generation + 1);
    EXPECT_EQ(AiAssistantSettings::NodeExecutable(), "C:/Tools/node.exe");
    AiAssistantSettings::SetCodexExecutable("C:/Tools/codex.exe");
    EXPECT_EQ(AiAssistantSettings::SetupGeneration(), generation + 2);
    EXPECT_EQ(AiAssistantSettings::CodexExecutable(), "C:/Tools/codex.exe");
}

// Issue #6426: each program path is stored without the quotes and the spaces that "Copy as path" or a
// shell puts around it; the same path with and without its quotes is one value and asks for no new
// check; a pair of quotes around nothing clears the path back to the program's name.
TEST(AiAssistantSettingsTests, AQuotedExecutableIsStoredWithoutItsQuotes)
{
    ScopedPreferencesRoot preferences;
    AiAssistantSettings::SetCodexExecutable(" \"C:/Program Files/Codex/codex.exe\" ");
    EXPECT_EQ(AiAssistantSettings::CodexExecutable(), "C:/Program Files/Codex/codex.exe");
    AiAssistantSettings::SetNodeExecutable("'C:/Program Files/nodejs/node.exe'");
    EXPECT_EQ(AiAssistantSettings::NodeExecutable(), "C:/Program Files/nodejs/node.exe");
    AiAssistantSettings::SetClaudeExecutable("\"C:/Program Files/Claude/claude.exe\"\r\n");
    EXPECT_EQ(AiAssistantSettings::ClaudeExecutable(), "C:/Program Files/Claude/claude.exe");

    const uint64_t generation = AiAssistantSettings::SetupGeneration();
    AiAssistantSettings::SetNodeExecutable("C:/Program Files/nodejs/node.exe");
    EXPECT_EQ(AiAssistantSettings::SetupGeneration(), generation) << "the unquoted path is the stored one";
    AiAssistantSettings::SetCodexExecutable("\"  \"");
    EXPECT_EQ(AiAssistantSettings::CodexExecutable(), CodexSessionProvider::kDefaultExecutable);
}

// An executable never set or cleared is the program's name, searched for on PATH. The test only
// reads the names: it starts no program.
TEST(AiAssistantSettingsTests, AnEmptyExecutableIsTheProgramOnPath)
{
    ScopedPreferencesRoot preferences;
    Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
    prefs.Load();
    prefs.Remove("aiAssistant.codexExecutable");
    prefs.Save();
    EXPECT_EQ(AiAssistantSettings::CodexExecutable(), CodexSessionProvider::kDefaultExecutable);
    AiAssistantSettings::SetCodexExecutable("C:/Tools/codex.exe");
    AiAssistantSettings::SetCodexExecutable("");
    EXPECT_EQ(AiAssistantSettings::CodexExecutable(), CodexSessionProvider::kDefaultExecutable);
    AiAssistantSettings::SetClaudeExecutable("");
    EXPECT_EQ(AiAssistantSettings::ClaudeExecutable(), ClaudeSessionProvider::kDefaultExecutable);
    AiAssistantSettings::SetNodeExecutable("C:/Tools/node.exe");
    AiAssistantSettings::SetNodeExecutable("");
    EXPECT_EQ(AiAssistantSettings::NodeExecutable(), "node");
}

// The rule for every test of the package: the preferences of a test name no program that a check
// can find on PATH. Each program path names a missing file in a folder of this process alone, so
// another test process cannot clear it. The test only reads the settings.
TEST(AiAssistantSettingsTests, ATestsPreferencesNameNoInstalledProgram)
{
    ScopedPreferencesRoot preferences;
    const std::filesystem::path root = Editor::OpenEditorPreferences().GetFilePath().parent_path();
    EXPECT_NE(root.filename().string().find(std::to_string(Platform::GetCurrentProcessId())), std::string::npos)
        << root << " is not a folder of this process";
    for (const std::string& program : {AiAssistantSettings::ClaudeExecutable(), AiAssistantSettings::CodexExecutable(),
                                       AiAssistantSettings::NodeExecutable()})
    {
        const std::filesystem::path path(program);
        EXPECT_TRUE(path.is_absolute()) << program << " is a name that a check searches for on PATH";
        EXPECT_FALSE(RelativePathUnderRoot(path, root).empty()) << program << " is outside " << root;
        EXPECT_FALSE(std::filesystem::exists(path)) << program;
    }
}

// The subscription's needs line names the oldest Claude Code a turn works with.
TEST(AiAssistantSettingsTests, TheClaudeSubscriptionNeedsLineNamesTheMinimumVersion)
{
    const auto& version = ClaudeSessionProvider::kMinimumVersion;
    const std::string minimum = std::format("Claude Code {}.{}.{} or later", version[0], version[1], version[2]);
    EXPECT_NE(AiAssistantSettings::ProviderChoiceOf(ClaudeSessionProvider::kId).MethodNeeds.find(minimum),
              std::string_view::npos);
}

TEST(AiAssistantSettingsTests, TheConnectionPersistsAndPreferencesNeverHoldTheKey)
{
    ScopedPreferencesRoot preferences;
    ScopedEnvironmentVariable key("ANTHROPIC_API_KEY", "sk-ant-fixture-not-a-key");

    AiAssistantSettings::SetProvider("claude-session");
    const uint64_t generation = AiAssistantSettings::ProviderGeneration();
    AiAssistantSettings::SetProvider("codex-session");
    EXPECT_EQ(AiAssistantSettings::Provider(), "codex-session");
    EXPECT_EQ(AiAssistantSettings::ProviderGeneration(), generation + 1);
    AiAssistantSettings::SetProvider("codex-session");
    AiAssistantSettings::SetProvider("not-a-provider");
    EXPECT_EQ(AiAssistantSettings::Provider(), "codex-session");
    EXPECT_EQ(AiAssistantSettings::ProviderGeneration(), generation + 1);

    const std::filesystem::path file = Editor::OpenEditorPreferences().GetFilePath();
    std::ifstream stream(file, std::ios::binary);
    ASSERT_TRUE(stream) << file;
    const std::string contents(std::istreambuf_iterator<char>(stream), {});
    EXPECT_NE(contents.find("aiAssistant.provider"), std::string::npos);
    EXPECT_EQ(contents.find("sk-ant-"), std::string::npos);
}

// A Claude session turn always names its model and effort: opus at high until the user
// chooses, and the first model or the initial effort when the stored one is no longer
// offered.
TEST(AiAssistantSettingsTests, AClaudeSessionAlwaysAsksForAnOfferedModelAndEffort)
{
    ScopedPreferencesRoot preferences;
    EXPECT_EQ(AiAssistantSettings::Model("claude-session"), "opus");
    EXPECT_EQ(AiAssistantSettings::Effort("claude-session"), "high");

    Editor::SettingsStore prefs = Editor::OpenEditorPreferences();
    prefs.Load();
    prefs.SetString("aiAssistant.claudeSessionModel", "default");
    prefs.SetString("aiAssistant.claudeSessionEffort", "default");
    prefs.Save();
    EXPECT_EQ(AiAssistantSettings::Model("claude-session"), "opus");
    EXPECT_EQ(AiAssistantSettings::Effort("claude-session"), "high");
    EXPECT_EQ(AiAssistantSettings::Effort("claude-api"), "") << "a connection without effort levels asks for none";
}

// The last session is kept per connection and per project, in the project's per-user
// settings; an empty id removes it.
TEST(AiAssistantSettingsTests, TheLastSessionIsStoredPerConnectionAndProject)
{
    ScopedPreferencesRoot preferences;
    const std::filesystem::path game = std::filesystem::temp_directory_path() / "AiAssistantSettingsTests-game";
    const std::filesystem::path other = std::filesystem::temp_directory_path() / "AiAssistantSettingsTests-other";

    AiAssistantSettings::SetLastSession("claude-session", game, "claude-id");
    AiAssistantSettings::SetLastSession("codex-session", game, "codex-id");
    EXPECT_EQ(AiAssistantSettings::LastSession("claude-session", game), "claude-id");
    EXPECT_EQ(AiAssistantSettings::LastSession("codex-session", game), "codex-id");
    EXPECT_EQ(AiAssistantSettings::LastSession("claude-session", other), "");

    const std::filesystem::path file = Editor::OpenUserProjectSettings(game).GetFilePath();
    std::ifstream stream(file, std::ios::binary);
    const std::string contents(std::istreambuf_iterator<char>(stream), {});
    EXPECT_NE(contents.find("\"aiAssistant.session.claude-session\""), std::string::npos) << file;
    stream.close();

    AiAssistantSettings::SetLastSession("claude-session", game, "");
    EXPECT_EQ(AiAssistantSettings::LastSession("claude-session", game), "");
    EXPECT_EQ(AiAssistantSettings::LastSession("codex-session", game), "codex-id");
    AiAssistantSettings::SetLastSession("claude-session", {}, "ignored");
    EXPECT_EQ(AiAssistantSettings::LastSession("claude-session", {}), "");
}
} // namespace GameEngine
