// The build lock of a native module: the editor, an IDE and a shell that build one tree take turns. A build
// runs through the NativeBuildLock make program, and the editor's configure takes the same lock.

#include "Engine/Build/CancellableShellProcess.h"
#include "FileSystem/ScopedFileLock.h"
#include "NativeScripting/CMakeInvoker.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "Platform/Process.h" // ProcessLaunch::Environment
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ns = GameEngine::NativeScripting;
namespace fs = std::filesystem;
using GameEngine::FileSystem::ScopedFileLock;

namespace
{
// The longest wait for a step that a child process takes.
constexpr auto kStepTimeLimit = std::chrono::seconds(60);
// How long a waiter that the lock holds must stay waiting before the lock is released.
constexpr auto kHeldWindow = std::chrono::milliseconds(500);
// How often a wait looks at the state of the other thread.
constexpr auto kPollPeriod = std::chrono::milliseconds(20);
// How long a canceled configure may take to give up its wait for the lock.
constexpr auto kCancelTimeLimit = std::chrono::seconds(10);

constexpr const char* kWaitLine = "Another build of this project is running";

// A build tree whose cache names the active folder and, as its Ninja, CMake: the tool then runs
// `cmake <the tool's arguments>`, so `-E echo <text>` stands for a build that prints <text>.
fs::path MakeBuildTree(const fs::path& root)
{
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "tree", ec);
    fs::create_directories(root / "active", ec);
    std::ofstream cache(root / "tree" / "CMakeCache.txt", std::ios::trunc);
    cache << ns::kNinjaCacheVariable << ":FILEPATH=" << GE_TEST_CMAKE_COMMAND << "\n"
          << ns::kActiveDirCacheVariable << ":PATH=" << GameEngine::PathToUtf8(root / "active") << "\n";
    return root / "tree";
}

template <typename Predicate> bool WaitUntil(Predicate predicate)
{
    const auto deadline = std::chrono::steady_clock::now() + kStepTimeLimit;
    while (!predicate())
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(kPollPeriod);
    }
    return true;
}

// A build that runs `NativeBuildLock -E echo <text>` in `tree` on a thread of its own, so the test thread
// can hold the lock while it waits.
struct ToolBuild
{
    std::atomic<bool> WaitLineSeen{false};
    std::atomic<bool> Finished{false};
    std::mutex OutputMutex;
    std::string Output;
    GameEngine::ShellProcessResult Result;
};

void RunToolBuild(const fs::path& tree, const std::string& text, ToolBuild& build)
{
    GameEngine::CancellableShellProcess process;
    GameEngine::ProcessLaunch launch;
    launch.Executable = GE_TEST_NATIVE_BUILD_LOCK;
    launch.Arguments = {"-E", "echo", text};
    launch.WorkingDirectory = tree;
    build.Result = process.Run(launch, [] { return false; }, [&build](const std::string& line) {
        std::lock_guard<std::mutex> lock(build.OutputMutex);
        build.Output += line + "\n";
        if (line.find(kWaitLine) != std::string::npos)
            build.WaitLineSeen = true;
    });
    build.Finished = true;
}

// The editor's configure of `config` on a thread of its own; `shouldCancel` is its cancel predicate.
struct EditorConfigure
{
    std::atomic<bool> Finished{false};
    std::filesystem::path Copy;
    std::string Output;
    std::string Error;
};

void RunEditorConfigure(const ns::NativeBuildConfig& config, std::function<bool()> shouldCancel,
                        EditorConfigure& configure)
{
    configure.Copy = ns::CMakeInvoker::ConfigureAndBuild(config, /*forceConfigure=*/true, configure.Output,
                                                         configure.Error, std::move(shouldCancel));
    configure.Finished = true;
}

// A project config whose module cache is under `root`, for the editor's configure.
ns::NativeBuildConfig MakeConfigureConfig(const fs::path& root)
{
    std::error_code ec;
    fs::remove_all(root, ec);
    ns::NativeBuildConfig config;
    config.SourceDir = root / "Assets";
    config.BuildDir = root / "build";
    config.ActiveDir = root / "active";
    config.CMakeExe = "cmake";
    fs::create_directories(config.ActiveDir, ec);
    return config;
}
} // namespace

// While a build holds the lock, a second build prints the wait line and does not start; it starts when
// the first ends, and it ends with the exit code of its Ninja.
TEST(NativeBuildLock, ASecondBuildWaitsForTheFirst)
{
    const fs::path root = fs::temp_directory_path() / "ge_build_lock_second";
    const fs::path tree = MakeBuildTree(root);
    auto firstBuild = std::make_unique<ScopedFileLock>(root / "active" / ns::kNativeBuildLockFileName);
    ASSERT_TRUE(firstBuild->IsLocked()) << firstBuild->FailureReason();

    ToolBuild secondBuild;
    std::thread secondBuildThread(RunToolBuild, tree, std::string("second-build-ran"), std::ref(secondBuild));
    const bool waitedOrEnded = WaitUntil([&secondBuild] { return secondBuild.WaitLineSeen || secondBuild.Finished; });
    std::this_thread::sleep_for(kHeldWindow);
    const bool ranWhileLocked = secondBuild.Finished;
    firstBuild.reset();
    secondBuildThread.join();

    EXPECT_TRUE(waitedOrEnded && secondBuild.WaitLineSeen) << "the second build printed no wait line";
    EXPECT_FALSE(ranWhileLocked) << "the second build ran while the first held the lock";
    EXPECT_EQ(secondBuild.Result.exitCode, 0) << secondBuild.Output;
    EXPECT_NE(secondBuild.Output.find("second-build-ran"), std::string::npos) << secondBuild.Output;
    std::error_code ec;
    fs::remove_all(root, ec);
}

// The editor's configure takes the build lock too: while a build holds it, the configure does not start.
TEST(NativeBuildLock, TheEditorsConfigureWaitsWhileABuildRuns)
{
    const ns::NativeBuildConfig config = MakeConfigureConfig(fs::temp_directory_path() / "ge_build_lock_configure");
    std::atomic<int> commands{0};
    GameEngine::ProcessLaunch firstLaunch;
    ns::CMakeInvoker::SetProcessRunnerForTests(
        [&commands, &firstLaunch](const GameEngine::ProcessLaunch& launch, std::string&) {
            if (commands.fetch_add(1) == 0)
                firstLaunch = launch;
            return 0;
        });
    auto build = std::make_unique<ScopedFileLock>(config.ActiveDir / ns::kNativeBuildLockFileName);
    ASSERT_TRUE(build->IsLocked()) << build->FailureReason();

    EditorConfigure configure;
    std::thread editor(RunEditorConfigure, std::cref(config), std::function<bool()>{}, std::ref(configure));
    std::this_thread::sleep_for(kHeldWindow);
    const int commandsWhileLocked = commands;
    build.reset();
    editor.join();
    ns::CMakeInvoker::SetProcessRunnerForTests({});

    EXPECT_EQ(commandsWhileLocked, 0) << "the editor configured while a build held the lock";
    EXPECT_GE(commands.load(), 1);
    ASSERT_FALSE(firstLaunch.Arguments.empty());
    EXPECT_EQ(firstLaunch.Arguments.front(), "-S") << "the first process is not the configure";
    const auto lockEdit = std::find_if(firstLaunch.Environment.begin(), firstLaunch.Environment.end(),
                                       [](const GameEngine::Platform::EnvironmentEdit& edit) {
                                           return edit.Name == ns::kLockHeldEnvironmentVariable;
                                       });
    ASSERT_NE(lockEdit, firstLaunch.Environment.end())
        << "the configure does not tell the generated project that the editor holds the lock";
    EXPECT_EQ(lockEdit->Value.value_or("<removed>"),
              GameEngine::PathToUtf8(config.ActiveDir / ns::kNativeBuildLockFileName));
    std::error_code ec;
    fs::remove_all(config.BuildDir.parent_path(), ec);
}

// A cancel (the editor's shutdown) ends the configure's wait for the lock: it returns no copy, says that it
// was canceled, and starts no process.
TEST(NativeBuildLock, ACancelEndsTheEditorsWaitForTheLock)
{
    const ns::NativeBuildConfig config = MakeConfigureConfig(fs::temp_directory_path() / "ge_build_lock_cancel");
    std::atomic<int> commands{0};
    ns::CMakeInvoker::SetProcessRunnerForTests([&commands](const GameEngine::ProcessLaunch&, std::string&) {
        ++commands;
        return 0;
    });
    auto build = std::make_unique<ScopedFileLock>(config.ActiveDir / ns::kNativeBuildLockFileName);
    ASSERT_TRUE(build->IsLocked()) << build->FailureReason();

    std::atomic<bool> cancel{false};
    EditorConfigure configure;
    std::thread editor(RunEditorConfigure, std::cref(config), std::function<bool()>([&cancel] { return cancel.load(); }),
                       std::ref(configure));
    std::this_thread::sleep_for(kHeldWindow);
    cancel = true;
    const auto cancelDeadline = std::chrono::steady_clock::now() + kCancelTimeLimit;
    while (!configure.Finished && std::chrono::steady_clock::now() < cancelDeadline)
        std::this_thread::sleep_for(kPollPeriod);
    const bool endedInTime = configure.Finished;
    build.reset(); // a configure that the cancel did not stop ends, so the join returns
    editor.join();
    ns::CMakeInvoker::SetProcessRunnerForTests({});

    EXPECT_TRUE(endedInTime) << "the cancel did not end the wait for the lock";
    EXPECT_TRUE(configure.Copy.empty());
    EXPECT_NE(configure.Error.find("canceled"), std::string::npos) << configure.Error;
    EXPECT_EQ(commands.load(), 0) << "a canceled configure started a process";
    std::error_code ec;
    fs::remove_all(config.BuildDir.parent_path(), ec);
}

#if !defined(_WIN32)
// Ninja stops its compilers and removes their unfinished files after a cancel. Until its end no other build may start.
TEST(NativeBuildLock, ACanceledBuildHoldsTheLockUntilItsNinjaEnds)
{
    const fs::path root = fs::temp_directory_path() / "ge_build_lock_canceled";
    GameEngine::ProcessLaunch launch;
    launch.Executable = GE_TEST_NATIVE_BUILD_LOCK;
    launch.WorkingDirectory = MakeBuildTree(root);
    launch.CancelEndsProcessTree = true;
    // A Ninja that needs a moment for its end.
    const fs::path ninja = root / "ninja.sh";
    const fs::path ended = root / "ended";
    std::ofstream(ninja) << "#!/bin/sh\ntrap 'sleep 0.5; : > \"" << GameEngine::PathToUtf8(ended)
                         << "\"; exit 1' TERM\necho started\nwhile :; do sleep 0.1; done\n";
    fs::permissions(ninja, fs::perms::owner_all);
    launch.Environment.push_back({ns::kNinjaCacheVariable, GameEngine::PathToUtf8(ninja)});

    std::atomic<bool> isStarted{false};
    std::atomic<bool> cancel{false};
    GameEngine::ShellProcessResult result;
    std::thread build([&] {
        GameEngine::CancellableShellProcess process;
        result = process.Run(launch, [&cancel] { return cancel.load(); },
                             [&isStarted](const std::string& line) { isStarted = isStarted || line == "started"; });
    });
    const bool ran = WaitUntil([&isStarted] { return isStarted.load(); });
    cancel = true;
    const ScopedFileLock nextBuild(root / "active" / ns::kNativeBuildLockFileName);
    const bool ninjaHadEnded = fs::exists(ended);
    build.join();

    ASSERT_TRUE(ran) << "the build did not start";
    EXPECT_TRUE(result.cancelled);
    EXPECT_TRUE(nextBuild.IsLocked()) << nextBuild.FailureReason();
    EXPECT_TRUE(ninjaHadEnded) << "the lock was free while the Ninja of the canceled build ran";
    std::error_code ec;
    fs::remove_all(root, ec);
}
#endif
