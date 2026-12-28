// The included files of a native module: the files outside its folders that its last build read. The rebuild
// check hashes them and the watcher watches them. No test here configures, builds or compiles.

#include "Engine/Build/CancellableShellProcess.h" // ProcessLaunch
#include "FileSystem/ScopedFileLock.h"
#include "NativeScripting/CMakeInvoker.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "NativeScripting/NativeScriptManager.h"
#include "NativeScripting/UserProjectGenerator.h"
#include "NativeSourceTree.h" // private: NativeSourceTree
#include "Types/PathUtils.h"

#include "SourceWriteProbe.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace
{
namespace fs = std::filesystem;
namespace ns = GameEngine::NativeScripting;
using GameEngine::FileSystem::ScopedFileLock;

// How long the query must wait for the lock before the test cancels it.
constexpr auto kHeldWindow = std::chrono::milliseconds(500);
// How long a canceled query may take to give up its wait for the lock.
constexpr auto kCancelTimeLimit = std::chrono::seconds(10);
// How often the test looks at the query's thread.
constexpr auto kPollPeriod = std::chrono::milliseconds(20);

void WriteFileInTree(const fs::path& path, const char* text)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

// A project module rooted at <root>/Project/Assets, its build folders beside it. A team keeps the code that
// two projects share in <root>/Shared, outside every module folder.
ns::NativeBuildConfig MakeProjectModule(const fs::path& root)
{
    ns::NativeBuildConfig config;
    config.SourceDir = root / "Project" / "Assets";
    config.BuildDir = root / "Project" / ".Cache" / "NativeScripts" / "build";
    config.ActiveDir = root / "Project" / ".Cache" / "NativeScripts" / "active";
    WriteFileInTree(config.SourceDir / "Game.cpp", "#include \"../../Shared/Math.h\"\n");
    return config;
}

// The digest that the rebuild check computes for `tree`, from a seed of 0.
std::uint64_t CheckDigest(const ns::NativeSourceTree& tree)
{
    return tree.HashIncludedFiles(tree.HashFolders(0), fs::file_time_type::max());
}

// Stands in for every process that CMakeInvoker starts while it lives: records the launch, prints `output`.
class FakeDependencyQuery
{
public:
    explicit FakeDependencyQuery(std::string output) : m_Output(std::move(output))
    {
        ns::CMakeInvoker::SetProcessRunnerForTests([this](const GameEngine::ProcessLaunch& launch, std::string& out) {
            m_Launches.push_back(launch);
            out += m_Output;
            return 0;
        });
    }
    ~FakeDependencyQuery() { ns::CMakeInvoker::SetProcessRunnerForTests({}); }
    FakeDependencyQuery(const FakeDependencyQuery&) = delete;
    FakeDependencyQuery& operator=(const FakeDependencyQuery&) = delete;

    const std::vector<GameEngine::ProcessLaunch>& Launches() const { return m_Launches; }

private:
    std::string m_Output;
    std::vector<GameEngine::ProcessLaunch> m_Launches;
};
} // namespace

// The files that the compiler read come from Ninja's dependency log, through the build lock tool. A path
// relative to the build tree is made absolute, each file is listed once, and the compiler's own headers are not.
TEST(CompilerInputs, ComeFromNinjasDependencyLogThroughTheBuildLock)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_deps"));
    ns::NativeBuildConfig config = MakeProjectModule(scratch.Path());
    config.NinjaExe = scratch.Path() / "tools" / "ninja";
    config.BuildLockTool = scratch.Path() / "tools" / "NativeBuildLock";
    const fs::path tree = ns::CMakeInvoker::BuildTreeDir(config);
    const fs::path compilerHeaders = scratch.Path() / "toolchain" / "include";
    WriteFileInTree(tree / ns::kCompilerIncludeFoldersFileName, GameEngine::PathToUtf8(compilerHeaders).c_str());
    const std::string math = GameEngine::PathToUtf8(scratch.Path() / "Shared" / "Math.h");
    const FakeDependencyQuery query("Another build of this project is running. This build starts when it ends.\n"
                                    "CMakeFiles/Game.dir/Game.cpp.obj: #deps 3, deps mtime 7 (VALID)\n"
                                    "    " + math + "\n"
                                    "    " +
                                    GameEngine::PathToUtf8((scratch.Path() / "Shared" / "Grid.inl").lexically_relative(tree)) +
                                    "\n"
                                    "    " + GameEngine::PathToUtf8(compilerHeaders / "vector") + "\n"
                                    "\n"
                                    "CMakeFiles/Game.dir/Other.cpp.obj: #deps 1, deps mtime 7 (STALE)\n"
                                    "    " + math + "\n"
                                    "\n");

    std::string error;
    const std::vector<fs::path> files = ns::CMakeInvoker::ReadCompilerInputs(config, error, {});

    EXPECT_TRUE(error.empty()) << error;
    EXPECT_EQ(files, (std::vector<fs::path>{(scratch.Path() / "Shared" / "Grid.inl").lexically_normal(),
                                            (scratch.Path() / "Shared" / "Math.h").lexically_normal()}));
    ASSERT_EQ(query.Launches().size(), 1u);
    EXPECT_EQ(query.Launches()[0].Executable, GameEngine::PathToUtf8(config.BuildLockTool));
    EXPECT_EQ(query.Launches()[0].Arguments, (std::vector<std::string>{"-C", GameEngine::PathToUtf8(tree), "-t", "deps"}));
}

// While another build holds the build lock, the query waits in the lock tool. A cancel (the editor closes) ends
// that wait, and the query returns an error.
TEST(CompilerInputs, ACancelEndsTheQuerysWaitForTheBuildLock)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_cancel"));
    ns::NativeBuildConfig config = MakeProjectModule(scratch.Path());
    config.NinjaExe = GE_TEST_CMAKE_COMMAND;
    config.BuildLockTool = GE_TEST_NATIVE_BUILD_LOCK;
    // The tool reads its Ninja and the active folder from the tree's cache; CMake stands in for Ninja.
    WriteFileInTree(ns::CMakeInvoker::BuildTreeDir(config) / "CMakeCache.txt",
                    (std::string(ns::kNinjaCacheVariable) + ":FILEPATH=" + GE_TEST_CMAKE_COMMAND + "\n" +
                     ns::kActiveDirCacheVariable + ":PATH=" + GameEngine::PathToUtf8(config.ActiveDir) + "\n")
                        .c_str());
    std::error_code ec;
    fs::create_directories(config.ActiveDir, ec);
    auto otherBuild = std::make_unique<ScopedFileLock>(config.ActiveDir / ns::kNativeBuildLockFileName);
    ASSERT_TRUE(otherBuild->IsLocked()) << otherBuild->FailureReason();

    std::atomic<bool> cancel{false};
    std::atomic<bool> finished{false};
    std::string error;
    std::thread query([&config, &error, &cancel, &finished] {
        ns::CMakeInvoker::ReadCompilerInputs(config, error, [&cancel] { return cancel.load(); });
        finished = true;
    });
    std::this_thread::sleep_for(kHeldWindow);
    cancel = true;
    const auto deadline = std::chrono::steady_clock::now() + kCancelTimeLimit;
    while (!finished && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(kPollPeriod);
    const bool endedInTime = finished;
    otherBuild.reset(); // a query that the cancel did not stop runs once the lock is free, so the join returns
    query.join();

    EXPECT_TRUE(endedInTime) << "the cancel did not end the query's wait for the lock";
    EXPECT_FALSE(error.empty()) << "a canceled query reported no error";
}

// A file whose time stamp lies after the build ended (a share with another clock, an archive extracted with a
// later time zone) was not edited during the build: the record of the build matches the next check.
TEST(IncludedFiles, AFileWithATimeStampInTheFutureMatchesTheNextCheck)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_future"));
    const ns::NativeBuildConfig config = MakeProjectModule(scratch.Path());
    const fs::path shared = scratch.Path() / "Shared" / "Math.h";
    WriteFileInTree(shared, "#pragma once\n");
    const fs::file_time_type buildStart = fs::file_time_type::clock::now();
    fs::last_write_time(shared, buildStart + std::chrono::hours(1));
    ASSERT_TRUE(ns::WriteIncludedFileList(config.BuildDir, {shared}));
    const ns::NativeSourceTree tree(config);

    EXPECT_EQ(tree.HashIncludedFiles(tree.HashFolders(0), buildStart), CheckDigest(tree))
        << "a file with a later time stamp rebuilds the module at every check";
}

// On Windows the compiler's own include folders are the INCLUDE value of the toolchain's environment: the
// configure writes it into the list of those folders.
TEST(CompilerInputs, TheConfigureListsTheIncludeFoldersOfTheToolchainEnvironment)
{
    ns::NativeBuildConfig config;
    config.SourceDir = "C:/Project/Assets";
    config.ModuleName = "UserScripts";
    const std::string content = ns::UserProjectGenerator::BuildCMakeListsContent(config);

    const std::size_t write = content.find(std::string("/") + ns::kCompilerIncludeFoldersFileName);
    ASSERT_NE(write, std::string::npos) << "the configure writes no list of the compiler's include folders";
    const std::string line = content.substr(write, content.find('\n', write) - write);
    EXPECT_NE(line.find("$ENV{INCLUDE}"), std::string::npos) << line;
}

// Of the files that a build read, the included files are those that the module's folders do not hold as
// sources: a header outside them, a file with another extension and a file in a skipped folder. The SDK
// headers (the engine version stands for them) and the files that the build itself wrote are not.
TEST(IncludedFiles, AreTheFilesThatTheBuildReadOutsideTheSourcesOfTheModule)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_included_of"));
    ns::NativeBuildConfig config = MakeProjectModule(scratch.Path());
    config.SdkRoot = scratch.Path() / "SDK";
    config.IncludeDirs = {config.SdkRoot / "include", scratch.Path() / "vcpkg" / "include"};
    const fs::path shared = scratch.Path() / "Shared" / "Math.h";
    const fs::path inlineFile = config.SourceDir / "Grid.inl";
    const fs::path skipped = config.SourceDir / ".Shared" / "Util.h";

    const std::vector<fs::path> included = ns::NativeSourceTree::IncludedFilesOf(
        config, {config.SourceDir / "Enemy.h", inlineFile, skipped, shared, config.SdkRoot / "include" / "ECS" / "ECS.h",
                 scratch.Path() / "vcpkg" / "include" / "fmt.h",
                 config.BuildDir / "ninja" / "generated" / "UserComponentReflection.gen.cpp"});

    EXPECT_EQ(included, (std::vector<fs::path>{inlineFile, skipped, shared}));
}

// The check hashes each included file of the list that the last build wrote: an edit of one changes the digest,
// and no edit leaves it as it was.
TEST(IncludedFiles, AnEditOfOneChangesTheDigestOfTheModule)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_digest"));
    const ns::NativeBuildConfig config = MakeProjectModule(scratch.Path());
    const fs::path shared = scratch.Path() / "Shared" / "Math.h";
    WriteFileInTree(shared, "#pragma once\n");
    ASSERT_TRUE(ns::WriteIncludedFileList(config.BuildDir, {shared}));

    const std::uint64_t base = CheckDigest(ns::NativeSourceTree(config));
    EXPECT_EQ(CheckDigest(ns::NativeSourceTree(config)), base);
    WriteFileInTree(shared, "#pragma once\ninline constexpr int kGridSize = 8;\n");
    EXPECT_NE(CheckDigest(ns::NativeSourceTree(config)), base);
}

// The digest of a module has a part for its included files also when it has none, so it differs from the
// digest of its folders alone.
TEST(IncludedFiles, TheDigestOfAModuleWithoutThemIsNotTheDigestOfItsFolders)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_heading"));
    const ns::NativeSourceTree tree(MakeProjectModule(scratch.Path()));
    ASSERT_TRUE(tree.IncludedFiles().empty());
    EXPECT_NE(CheckDigest(tree), tree.HashFolders(0));
}

// A build may read a file before an edit that lands while it runs. The digest that its record carries then
// matches no check, so the next check rebuilds; a file last written before the build matches.
TEST(IncludedFiles, AFileEditedWhileTheBuildRanMakesTheNextCheckRebuild)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_race"));
    const ns::NativeBuildConfig config = MakeProjectModule(scratch.Path());
    const fs::path shared = scratch.Path() / "Shared" / "Math.h";
    WriteFileInTree(shared, "#pragma once\n");
    ASSERT_TRUE(ns::WriteIncludedFileList(config.BuildDir, {shared}));
    const ns::NativeSourceTree tree(config);
    const fs::file_time_type written = fs::last_write_time(shared);

    const std::uint64_t seed = tree.HashFolders(0);
    EXPECT_NE(tree.HashIncludedFiles(seed, written - std::chrono::seconds(1)), CheckDigest(tree))
        << "a file edited after the build started matches the check";
    EXPECT_EQ(tree.HashIncludedFiles(seed, written + std::chrono::seconds(1)), CheckDigest(tree))
        << "a file written before the build started does not match the check";
}

// What the engine gives to the build of a module. A change of one of them builds the module again. A runtime module does
// not compile the headers of the editor.
TEST(NativeSourceTree, EachInputOfTheEngineChangesTheDigestOfTheModule)
{
    ns::NativeBuildConfig config;
    config.Interface = ns::SdkInterface{.Engine = 1u, .Editor = 2u, .ComponentScanner = 3u};
    const std::uint64_t runtime = ns::HashEngineInputs(config);
    const auto digestAfter = [&config](const auto& change) {
        ns::NativeBuildConfig changed = config;
        change(changed);
        return ns::HashEngineInputs(changed);
    };
    EXPECT_NE(digestAfter([](ns::NativeBuildConfig& c) { c.Config = "Release"; }), runtime);
    EXPECT_NE(digestAfter([](ns::NativeBuildConfig& c) { c.Interface.Engine = 9u; }), runtime);
    EXPECT_NE(digestAfter([](ns::NativeBuildConfig& c) { c.Interface.ComponentScanner = 9u; }), runtime);
    EXPECT_NE(digestAfter([](ns::NativeBuildConfig& c) { c.CompileDefinitions = {"GE_PACKAGE_A"}; }), runtime);
    EXPECT_EQ(digestAfter([](ns::NativeBuildConfig& c) { c.Interface.Editor = 9u; }), runtime);

    config.EditorImportLib = "EditorSDK.lib";
    const std::uint64_t editor = ns::HashEngineInputs(config);
    EXPECT_NE(digestAfter([](ns::NativeBuildConfig& c) { c.Interface.Editor = 9u; }), editor);
}

// The manager watches the folder of each included file: a write to one is a change of the module, and a
// write to another file of that folder is not.
TEST(IncludedFiles, AWriteToOneIsAChangeOfTheModule)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_watch"));
    const ns::NativeBuildConfig config = MakeProjectModule(scratch.Path());
    const fs::path sharedFolder = scratch.Path() / "Shared";
    WriteFileInTree(sharedFolder / "Math.h", "#pragma once\n");
    ASSERT_TRUE(ns::WriteIncludedFileList(config.BuildDir, {sharedFolder / "Math.h"}));

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    manager.SetBuildConfig(config);
    manager.WatchSources();
    EXPECT_FALSE(ns::Testing::ManagerTakesTheWrite(manager, sharedFolder, sharedFolder / "Notes.h"))
        << "a file that no build read is a change of the module";
    EXPECT_TRUE(ns::Testing::ManagerTakesTheWrite(manager, sharedFolder, sharedFolder / "Math.h"));
    manager.Shutdown();
}
