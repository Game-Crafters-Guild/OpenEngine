#pragma once

// A module build with no compiler: a stand-in for cmake, and a module for it to build.

#include "Engine/Build/CancellableShellProcess.h" // ProcessLaunch
#include "FakeModule.h"
#include "NativeScripting/BuildCacheRecord.h" // kModuleStampExtension
#include "NativeScripting/CMakeInvoker.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "NativeScripting/NativeScriptManager.h"
#include "NativeScripting/PrebuiltModuleBinaries.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace GameEngine::NativeScripting::Testing
{

// Writes `text` as the whole of the file `path`, and makes its folders.
inline void WriteFileInTree(const std::filesystem::path& path, std::string_view text)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

// The argument after `flag` in `arguments`, or empty when `flag` is absent or last.
inline std::string ArgumentAfter(const std::vector<std::string>& arguments, std::string_view flag)
{
    const auto it = std::find(arguments.begin(), arguments.end(), flag);
    return it == arguments.end() || it + 1 == arguments.end() ? std::string{} : *(it + 1);
}

// Stands in for cmake while it lives. A configure succeeds. The build of `failingModule` fails with
// `failureOutput`; the build of another module of `modules` writes a file with the module's file
// name into a folder of the active folder and names it in the stamp, as the step after a link does.
// The file is `probeImage`, or bytes with the mark of this engine that the system loader refuses.
// Ninja's log of the files that the compiler read names none.
class FakeCMakeBuilds
{
public:
    FakeCMakeBuilds(std::vector<NativeBuildConfig> modules, std::string failingModule, std::string failureOutput,
                    std::filesystem::path probeImage = {})
        : m_Modules(std::move(modules)), m_FailingModule(std::move(failingModule)),
          m_FailureOutput(std::move(failureOutput)), m_ProbeImage(std::move(probeImage))
    {
        CMakeInvoker::SetProcessRunnerForTests(
            [this](const ProcessLaunch& launch, std::string& outOutput) { return Run(launch, outOutput); });
    }
    ~FakeCMakeBuilds() { CMakeInvoker::SetProcessRunnerForTests({}); }
    FakeCMakeBuilds(const FakeCMakeBuilds&) = delete;
    FakeCMakeBuilds& operator=(const FakeCMakeBuilds&) = delete;

    int BuildCalls() const { return m_BuildCalls.load(std::memory_order_relaxed); }

    /// Runs in each build of a module before its result, on the thread of the build. Set it before the first build.
    std::function<void()> DuringBuild;

    // The build tree of each build, in start order: a Ninja build has a tree of its own (CMakeInvoker::BuildTreeDir).
    std::vector<std::string> BuildTrees() const
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        return m_BuildTrees;
    }

private:
    int Run(const ProcessLaunch& launch, std::string& outOutput) const
    {
        const std::string buildDir = ArgumentAfter(launch.Arguments, "--build");
        if (buildDir.empty())
            return 0; // the configure, or the query of the files that a build read
        m_BuildCalls.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            m_BuildTrees.push_back(buildDir);
        }
        for (const NativeBuildConfig& module : m_Modules)
        {
            if (!buildDir.starts_with(PathToUtf8(module.BuildDir)))
                continue;
            if (DuringBuild)
                DuringBuild();
            if (module.ModuleName == m_FailingModule)
            {
                outOutput += m_FailureOutput;
                return 1;
            }
            const std::filesystem::path copy = module.ActiveDir / "1a2b3c4d" / PrebuiltModuleFileName(module.ModuleName);
            if (!m_ProbeImage.empty())
            {
                std::error_code copyEc;
                std::filesystem::create_directories(copy.parent_path(), copyEc);
                std::filesystem::copy_file(m_ProbeImage, copy, std::filesystem::copy_options::overwrite_existing, copyEc);
            }
            else
            {
                WriteFileInTree(copy, FakeModule(MarkForThisEngine(module.PackageDefinitions)));
            }
            WriteFileInTree(module.ActiveDir / (module.ModuleName + kModuleStampExtension),
                            PathToUtf8(copy) + "\n");
            return 0;
        }
        ADD_FAILURE() << "a build of no module of the test: " << buildDir;
        return 1;
    }

    std::vector<NativeBuildConfig> m_Modules;
    std::string m_FailingModule;
    std::string m_FailureOutput;
    std::filesystem::path m_ProbeImage;
    mutable std::atomic<int> m_BuildCalls{0};
    mutable std::mutex m_Mutex;
    mutable std::vector<std::string> m_BuildTrees; // guarded by m_Mutex
};

// A module named `name` with one source file under `root`/`name`, its build folders beside it.
inline NativeBuildConfig MakeFakeBuildModule(const std::filesystem::path& root, const std::string& name)
{
    NativeBuildConfig config;
    config.SourceDir = root / name / "Native";
    config.PackageRootDir = root / name;
    config.ProjectDir = root / name / "project";
    config.BuildDir = root / name / "build";
    config.ActiveDir = root / name / "active";
    config.ModuleName = name;
    WriteFileInTree(config.SourceDir / (name + ".cpp"), "int GeFakeBuildModuleProbe() { return 1; }\n");
    return config;
}

// Requests a rebuild and ticks `manager` until `results` holds `count` results. The deadline stops a
// batch that never completes.
inline void RebuildUntilResults(NativeScriptManager& manager, const std::vector<NativeBuildResult>& results,
                                std::size_t count)
{
    manager.RequestRebuild();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (results.size() < count && std::chrono::steady_clock::now() < deadline)
    {
        manager.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

} // namespace GameEngine::NativeScripting::Testing
