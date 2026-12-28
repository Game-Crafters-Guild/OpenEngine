#include "../TestEnvVar.h"
#include "Core/ApplicationPaths.h"
#include "Core/CommandLine.h"
#include "Editor/EditorPaths.h"
#include "ScopedEditorUserDataRoot.h"
#include "Startup/EditorStartup.h"
#include "Types/PathUtils.h"

#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine::Editor::Startup
{
// WorkspaceDirectoryIsFallback carries the project precedence downstream: the startup
// auto-load consults the last-project preference only while the flag is set, so an
// explicit --project must clear it or the preference replaces the requested project.
TEST(EditorStartupTests, UsesWritableDefaultProjectWhenProjectIsUnspecified)
{
    const EditorCommandLineArgs editorArgs;
    const EngineArgs engineArgs;

    const ApplicationConfig config = BuildEditorApplicationConfig(editorArgs, engineArgs);

    EXPECT_EQ(config.WorkspaceDirectory, GameEngine::Editor::GetEditorGlobalPaths().defaultProjectRoot);
    EXPECT_FALSE(config.WorkspaceDirectory.empty());
    EXPECT_TRUE(config.WorkspaceDirectoryIsFallback);
}

TEST(EditorStartupTests, PreservesExplicitProjectRoot)
{
    EditorCommandLineArgs editorArgs;
    editorArgs.projectRoot = std::filesystem::path("/test/project");
    const EngineArgs engineArgs;

    const ApplicationConfig config = BuildEditorApplicationConfig(editorArgs, engineArgs);

    EXPECT_EQ(config.WorkspaceDirectory, *editorArgs.projectRoot);
    EXPECT_FALSE(config.WorkspaceDirectoryIsFallback);
}

// The folder name holds a Greek and a Hebrew letter, which no single-byte code page holds together.
TEST(EditorStartupTests, KeepsAProjectRootWithLettersOutsideTheCodePage)
{
    const GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("EditorStartupProject"));
    EditorCommandLineArgs editorArgs;
    editorArgs.projectRoot = root.Path() / PathFromUtf8("\xCE\xA9\xD7\x90");
    const EngineArgs engineArgs;

    const ApplicationConfig config = BuildEditorApplicationConfig(editorArgs, engineArgs);

    // UTF-8 text on both sides: gtest prints a path through the code page, which throws for these letters.
    EXPECT_EQ(PathToUtf8(config.WorkspaceDirectory), PathToUtf8(*editorArgs.projectRoot));
}

// The engine's flags come from the same UTF-8 arguments as the Editor's. The folder name holds a Greek and a Hebrew
// letter.
TEST(EditorStartupTests, KeepsAnEngineAssetFolderWithLettersOutsideTheCodePage)
{
    const GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("EditorStartupAssets"));
    const std::filesystem::path assets = root.Path() / PathFromUtf8("\xCE\xA9\xD7\x90");
    std::string programName = "Editor.exe";
    std::string assetsFlag = "--engine-assets=" + PathToUtf8(assets);
    std::vector<char*> argv{programName.data(), assetsFlag.data()};
    const EngineArgs engineArgs = ParseEngineArgs(static_cast<int>(argv.size()), argv.data());

    const ApplicationConfig config = BuildEditorApplicationConfig(EditorCommandLineArgs{}, engineArgs);

    EXPECT_EQ(PathToUtf8(config.AssetDirectory), PathToUtf8(assets));
}

// GE_EDITOR_USER_DATA_ROOT names a folder whose name holds a Greek and a Hebrew letter: the Editor's user data keeps it.
TEST(EditorStartupTests, KeepsAUserDataRootWithLettersOutsideTheCodePage)
{
    const GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("EditorStartupUserData"));
    const std::filesystem::path userData = root.Path() / PathFromUtf8("\xCE\xA9\xD7\x90");
    const ScopedEditorUserDataRoot userDataRoot(userData);

    EXPECT_EQ(PathToUtf8(GetEditorGlobalPaths().userDataRoot), PathToUtf8(userData.lexically_normal()));
}

// An editor started with no -logfile writes Editor-<pid>.log into userLogsRoot. An override root
// takes the log with it, as it takes the preferences and the caches. With no override, the folder
// is <user cache>/GameEngine/Logs on every platform.
TEST(EditorStartupTests, DefaultLogFolderFollowsTheUserDataRootOverride)
{
    const std::filesystem::path overrideRoot = std::filesystem::temp_directory_path() / "EditorStartupTests_user_data";
    {
        const ScopedEditorUserDataRoot userDataRoot(overrideRoot);
        EXPECT_EQ(GameEngine::Editor::GetEditorGlobalPaths().userLogsRoot,
                  (overrideRoot / "Cache" / "Logs").lexically_normal());
    }
    {
        const GameEngine::Testing::ScopedEnvVar noOverride("GE_EDITOR_USER_DATA_ROOT", "");
        EXPECT_EQ(GameEngine::Editor::GetEditorGlobalPaths().userLogsRoot,
                  (GameEngine::ApplicationPaths::GetUserCacheDirectory() / "GameEngine" / "Logs").lexically_normal());
    }
}

// The Windows Editor writes its crash dumps into crashDumpsRoot. An override root takes the dumps with it, as it takes
// the log. With no override, the folder is <user cache>/GameEngine/CrashDumps on every platform.
TEST(EditorStartupTests, CrashDumpFolderFollowsTheUserDataRootOverride)
{
    const std::filesystem::path overrideRoot = std::filesystem::temp_directory_path() / "EditorStartupTests_user_data";
    {
        const ScopedEditorUserDataRoot userDataRoot(overrideRoot);
        EXPECT_EQ(GameEngine::Editor::GetEditorGlobalPaths().crashDumpsRoot,
                  (overrideRoot / "Cache" / "CrashDumps").lexically_normal());
    }
    {
        const GameEngine::Testing::ScopedEnvVar noOverride("GE_EDITOR_USER_DATA_ROOT", "");
        EXPECT_EQ(GameEngine::Editor::GetEditorGlobalPaths().crashDumpsRoot,
                  (GameEngine::ApplicationPaths::GetUserCacheDirectory() / "GameEngine" / "CrashDumps").lexically_normal());
    }
}
} // namespace GameEngine::Editor::Startup
