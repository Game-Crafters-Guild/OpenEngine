#include "NativeScripting/CMakeInvoker.h"

#include "Engine/Build/CancellableShellProcess.h"
#include "FileSystem/ScopedFileLock.h"
#include "IdeWorkspaceFiles.h" // ReadEnvBatchEdits
#include "Logger/Logger.h"
#include "NativeScripting/BuildCacheRecord.h" // ReadModuleStamp
#include "Platform/Process.h" // EnvironmentEdit
#include "Types/PathUtils.h" // PathToUtf8

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

namespace
{
std::mutex& ProcessRunnerMutex()
{
    static std::mutex mutex;
    return mutex;
}

CMakeInvoker::ProcessRunner& ProcessRunnerForTests()
{
    static CMakeInvoker::ProcessRunner runner;
    return runner;
}

// Run `launch` without a shell (or hand it to the test runner, when one is set) and append its stdout
// and stderr to outOutput as one stream, in write order. Returns the exit code; -2 when canceled.
int RunCaptured(ProcessLaunch launch, std::string& outOutput, const std::function<bool()>& shouldCancel)
{
    launch.StderrJoinsStdout = true;
    CMakeInvoker::ProcessRunner runner;
    {
        std::lock_guard<std::mutex> lock(ProcessRunnerMutex());
        runner = ProcessRunnerForTests();
    }
    if (runner)
        return runner(launch, outOutput);

    CancellableShellProcess proc;
    auto cancelFn = shouldCancel ? shouldCancel : std::function<bool()>([] { return false; });
    const ShellProcessResult result = proc.Run(launch, cancelFn, [&outOutput](const std::string& line) {
        outOutput += line;
        outOutput += '\n';
    });
    if (result.cancelled)
        return -2;
    return result.exitCode;
}

// The error of a cmake step that ended with `exitCode`; a launch that cannot start names the program.
std::string StepFailure(const std::string& step, int exitCode, const NativeBuildConfig& config)
{
    if (exitCode == ShellProcessResult::kNotStarted)
        return step + ": the editor cannot start " + PathToUtf8(config.CMakeExe) +
               ". Install CMake, or add the folder that holds it to PATH.";
    return step + " failed (exit " + std::to_string(exitCode) + ")";
}

void ResetCacheForProjectMove(const std::filesystem::path& buildDir,
                              const std::filesystem::path& projectDir)
{
    const std::filesystem::path cachePath = buildDir / "CMakeCache.txt";
    std::ifstream cache(cachePath);
    std::string line;
    constexpr std::string_view kHomeKey = "CMAKE_HOME_DIRECTORY:INTERNAL=";
    while (cache && std::getline(cache, line))
    {
        if (line.rfind(kHomeKey, 0) != 0)
            continue;

        const std::filesystem::path previousProject = line.substr(kHomeKey.size());
        std::string prev = previousProject.lexically_normal().generic_string();
        std::string next = projectDir.lexically_normal().generic_string();
#if defined(_WIN32)
        // Windows paths are case-insensitive and CMake stores the -S path as given:
        // a pure case difference is the same directory, and treating it as a move
        // would silently reset the cache (a full reconfigure) on every launch.
        // ASCII fold suffices — a non-ASCII case miss costs one extra reconfigure,
        // never a wrong build.
        const auto fold = [](std::string& s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        };
        fold(prev);
        fold(next);
#endif
        if (prev == next)
            return;

        cache.close();
        std::error_code ec;
        std::filesystem::remove(cachePath, ec);
        ec.clear();
        std::filesystem::remove_all(buildDir / "CMakeFiles", ec);
        Logger::Log::Info("[NativeScripting] reset CMake cache after generated project moved from '{}' to '{}'",
                          previousProject.string(), projectDir.string());
        return;
    }
}

// The configure of `projectDir` into `buildDir`. Its environment tells the configure's CMake process
// that the editor holds the build lock `lockFile` (kLockHeldEnvironmentVariable), so the generated
// project does not wait for it. `program` is cmake and `compilerEnvironment` the edits of the MSVC environment.
ProcessLaunch ConfigureLaunch(const NativeBuildConfig& config, const std::string& program,
                              const std::vector<Platform::EnvironmentEdit>& compilerEnvironment,
                              const std::filesystem::path& projectDir,
                              const std::filesystem::path& buildDir, const std::filesystem::path& activeDir,
                              const std::filesystem::path& lockFile)
{
    ProcessLaunch launch;
    launch.Arguments = {"-S", PathToUtf8(projectDir), "-B", PathToUtf8(buildDir), "-DCMAKE_BUILD_TYPE=" + config.Config,
                        "-D" + std::string(kActiveDirCacheVariable) + "=" + PathToUtf8(activeDir)};
    // The generated project references engine paths through GAMEENGINE_SDK_DIR; pass
    // the LIVE SDK root on every engine-driven configure so the baked last-known-good
    // default (an IDE convenience) is never load-bearing here.
    if (!config.SdkRoot.empty())
        launch.Arguments.push_back("-DGAMEENGINE_SDK_DIR=" + PathToUtf8(config.SdkRoot));
    if (!config.NinjaExe.empty())
    {
        // Ninja: minimal per-build overhead (no MSBuild/ZERO_CHECK). The MSVC environment edits let
        // cmake's compiler probe and cl.exe work. The make program is the build lock tool, which runs
        // this Ninja under the lock, as the generated presets name it.
        launch.Arguments.insert(launch.Arguments.end(),
                                {"-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=" + PathToUtf8(config.BuildLockTool),
                                 "-D" + std::string(kNinjaCacheVariable) + "=" + PathToUtf8(config.NinjaExe)});
    }
#if defined(_WIN32)
    else
    {
        // VS generator defaults to Win32; force x64 so the user DLL matches the host.
        launch.Arguments.insert(launch.Arguments.end(), {"-A", "x64"});
    }
#endif
    launch.Executable = program;
    launch.Environment = compilerEnvironment;
    launch.Environment.push_back({kLockHeldEnvironmentVariable, PathToUtf8(lockFile)});
    return launch;
}

// The build of `buildDir`, with ConfigureLaunch's `program` and `compilerEnvironment`.
ProcessLaunch BuildLaunch(const NativeBuildConfig& config, const std::string& program,
                          const std::vector<Platform::EnvironmentEdit>& compilerEnvironment,
                          const std::filesystem::path& buildDir)
{
    ProcessLaunch launch;
    launch.Arguments = {"--build", PathToUtf8(buildDir)};
    if (config.NinjaExe.empty())
        launch.Arguments.insert(launch.Arguments.end(), {"--config", config.Config}); // VS is multi-config
    else
        launch.Arguments.insert(launch.Arguments.end(), {"--", "-k", "0"}); // Ninja goes on past a failed unit
    launch.Executable = program;
    launch.Environment = compilerEnvironment;
    return launch;
}

// How often the editor's configure tries the build lock again while another build holds it. The lock
// cannot wake a waiter in another process, and a cancel (shutdown) must stop the wait.
constexpr std::chrono::milliseconds kBuildLockRetryPeriod{100};

// The module's build lock for the editor's configure, taken when no other build holds it. Null when
// `shouldCancel` stopped the wait or the lock file cannot be opened; `outError` says which.
std::unique_ptr<FileSystem::ScopedFileLock> TakeBuildLock(const std::filesystem::path& lockFile,
                                                          const std::function<bool()>& shouldCancel,
                                                          std::string& outOutput, std::string& outError)
{
    bool announced = false;
    for (;;)
    {
        auto lock = std::make_unique<FileSystem::ScopedFileLock>(lockFile, FileSystem::ScopedFileLock::Mode::Exclusive,
                                                                 /*wait=*/false);
        if (lock->IsLocked())
            return lock;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(lockFile, ec))
        {
            outError = "cannot take the build lock: " + lock->FailureReason();
            return nullptr;
        }
        if (!announced)
        {
            outOutput += "Another build of this project is running. This configure starts when it ends.\n";
            announced = true;
        }
        if (shouldCancel && shouldCancel())
        {
            outError = "the configure was canceled while another build of the project ran";
            return nullptr;
        }
        std::this_thread::sleep_for(kBuildLockRetryPeriod);
    }
}
} // namespace

std::filesystem::path CMakeInvoker::BuildTreeDir(const NativeBuildConfig& config)
{
    // Ninja and the VS generator can't share a build dir (incompatible CMakeCache), so the Ninja
    // build uses a 'ninja' subdir; the VS generator keeps the configured BuildDir.
    return config.NinjaExe.empty() ? config.BuildDir : (config.BuildDir / "ninja");
}

ComponentScanStats CMakeInvoker::ScanSummaryOf(const std::string& buildOutput)
{
    ComponentScanStats stats;
    // The component scan's line; the system scan prints a summary of its own ("summary systems=N").
    constexpr const char* kKey = "ComponentScanner.summary reflected=";
    const std::size_t pos = buildOutput.rfind(kKey);
    if (pos == std::string::npos)
        return stats;

    std::istringstream iss(buildOutput.substr(pos));
    std::string token;
    while (iss >> token)
    {
        const std::size_t eq = token.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = token.substr(0, eq);
        int value = 0;
        try
        {
            value = std::stoi(token.substr(eq + 1));
        }
        catch (...)
        {
            continue;
        }
        if (key == "reflected")
            stats.Reflected = value;
        else if (key == "skipped")
            stats.Skipped = value;
        else if (key == "sourcewarnings")
            stats.SourceFileWarnings = value;
        else if (key == "elements")
            stats.Elements = value;
    }
    return stats;
}

bool CMakeInvoker::TreeConfigured(const NativeBuildConfig& config)
{
    // The cache line reads "GE_NATIVE_ACTIVE_DIR:<type>=<path>".
    const std::string key = std::string(kActiveDirCacheVariable) + ":";
    const std::string activeDir = PathToUtf8(EffectiveActiveDir(config));
    std::ifstream cache(BuildTreeDir(config) / "CMakeCache.txt");
    for (std::string line; std::getline(cache, line);)
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::size_t equals = line.find('=');
        if (line.rfind(key, 0) == 0 && equals != std::string::npos)
            return line.substr(equals + 1) == activeDir;
    }
    return false;
}

void CMakeInvoker::SetProcessRunnerForTests(ProcessRunner runner)
{
    std::lock_guard<std::mutex> lock(ProcessRunnerMutex());
    ProcessRunnerForTests() = std::move(runner);
}

std::filesystem::path CMakeInvoker::ConfigureAndBuild(const NativeBuildConfig& config,
                                                      bool forceConfigure,
                                                      std::string& outOutput,
                                                      std::string& outError,
                                                      std::function<bool()> shouldCancel)
{
    const std::filesystem::path buildDir = BuildTreeDir(config);
    const std::filesystem::path projectDir = EffectiveProjectDir(config);
    const std::filesystem::path activeDir = EffectiveActiveDir(config);
    std::error_code ec;
    for (const std::filesystem::path& folder : {buildDir, activeDir})
    {
        std::filesystem::create_directories(folder, ec);
        if (ec)
        {
            outError = "cannot create the folder " + PathToUtf8(folder) + ": " + ec.message();
            return {};
        }
    }

    // The MSVC environment's edits let cmake's compiler probe and cl.exe work without vcvars; none on POSIX.
    const std::vector<Platform::EnvironmentEdit> compilerEnvironment = ReadEnvBatchEdits(config.MsvcEnvBatch);
    // A bare cmake starts from the PATH that these edits give the child (Visual Studio's own CMake).
    const std::string program = PathToUtf8(config.CMakeExe);
    const bool useNinja = !config.NinjaExe.empty();
    {
        // The configure takes turns with every other build of the tree. An IDE's build holds the lock
        // through the make program; the configure's own CMake process skips the lock that the
        // generated project takes for an IDE's configure.
        const std::filesystem::path lockFile = activeDir / kNativeBuildLockFileName;
        const std::unique_ptr<FileSystem::ScopedFileLock> lock = TakeBuildLock(lockFile, shouldCancel, outOutput, outError);
        if (!lock)
            return {};
        ResetCacheForProjectMove(buildDir, projectDir);
        if (forceConfigure || !TreeConfigured(config))
        {
            Logger::Log::Info("[NativeScripting] cmake configure ({}): {}",
                              useNinja ? "Ninja" : "default", projectDir.string());
            const int rc = RunCaptured(
                ConfigureLaunch(config, program, compilerEnvironment, projectDir, buildDir, activeDir, lockFile),
                outOutput, shouldCancel);
            if (rc != 0)
            {
                outError = StepFailure("cmake configure", rc, config);
                return {};
            }
        }
    }

    Logger::Log::Info("[NativeScripting] cmake --build ({}): {}", useNinja ? "Ninja" : "default", buildDir.string());
    const int rc = RunCaptured(BuildLaunch(config, program, compilerEnvironment, buildDir), outOutput, shouldCancel);
    if (rc != 0)
    {
        outError = StepFailure("cmake --build", rc, config);
        return {};
    }

    // The newest link stamped its copy; a build with no work leaves the stamp of the last link.
    std::filesystem::path copy = ReadModuleStamp(activeDir, config.ModuleName);
    if (copy.empty() || !std::filesystem::is_regular_file(copy, ec))
    {
        outError = "the build of '" + config.ModuleName + "' finished, but " +
                   PathToUtf8(activeDir / (config.ModuleName + kModuleStampExtension)) +
                   " names no copy on disk. Delete the folder " + PathToUtf8(buildDir / "out") +
                   " and save a source file to link the module again.";
        return {};
    }
    return copy;
}

} // namespace NativeScripting
} // namespace GameEngine
