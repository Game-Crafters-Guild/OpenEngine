#pragma once

// CMakeInvoker — runs `cmake` configure + `cmake --build` for a user project, and reads which files its builds read.
//
// Synchronous: it blocks the calling thread, a job of the manager's build channel in the
// editor. cmake starts with an argument list, without a shell. Its stdout and stderr are
// captured as one stream, in write order, for the Output console.

#include "NativeScripting/NativeBuildConfig.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace GameEngine
{
struct ProcessLaunch;

namespace NativeScripting
{

// What a build's output holds of the module's scans: the counts of the component scan's summary line
// (-1: no summary found), so the build pipeline can tell on the console when a scan reflects nothing
// or keeps a held component out of Add Component, and the warnings of both scans.
struct ComponentScanStats
{
    int Reflected = -1;
    // Components that a field of another component holds: not offered in Add Component.
    int Elements = -1;
    // "<file>:<line>: <what is wrong>. Fix: <fix>", in the order of the output.
    std::vector<std::string> Warnings;
};

class CMakeInvoker
{
public:
    // Configure (when TreeConfigured is false, or forceConfigure) under the module's build lock, waiting
    // while another build holds it, then build. Returns the copy that the newest link stamped, or empty
    // with outError set. shouldCancel stops the processes and the wait for the lock; {} never cancels.
    static std::filesystem::path ConfigureAndBuild(const NativeBuildConfig& config,
                                                    bool forceConfigure,
                                                    std::string& outOutput,
                                                    std::string& outError,
                                                    std::function<bool()> shouldCancel = {});

    // True when the build tree holds a CMake cache that was configured for the module's active folder
    // (EffectiveActiveDir) and, with Ninja, the build.ninja of that configure: the configure-once gate.
    static bool TreeConfigured(const NativeBuildConfig& config);

    // The CMake build tree of `config`: BuildDir/ninja for the Ninja generator (NinjaExe set),
    // else BuildDir. The IDE presets name the same tree.
    static std::filesystem::path BuildTreeDir(const NativeBuildConfig& config);

    // Deletes BuildTreeDir while no other build of the module runs, so the next build compiles every file. False when
    // a part of it stays or `shouldCancel` ended the wait for the build lock; outError states why.
    static bool DeleteBuildTree(const NativeBuildConfig& config, std::string& outError,
                                const std::function<bool()>& shouldCancel);

    // The files that the compiler read in `config`'s Ninja tree (`ninja -t deps` through the build lock tool),
    // absolute, sorted, none under the compiler's own include folders. NinjaExe must be set. On a failed query or a
    // `shouldCancel` that ends the wait for the lock: empty, and outError states why and the fix.
    static std::vector<std::filesystem::path> ReadCompilerInputs(const NativeBuildConfig& config, std::string& outError,
                                                                 const std::function<bool()>& shouldCancel);

    // The counts of the component scan's summary line and the warnings of both scans in a build's
    // output (the scanner is a step of the build); -1 for each count when the build ran no component scan.
    static ComponentScanStats ScanSummaryOf(const std::string& buildOutput);

    // One line with the place and the fix for each error in a build's output that says that a structured binding has
    // the wrong number of names. The scanner's generated file has such a binding for each component, on the line of
    // the member that the scanner cannot read, and the compiler's own line does not say the fix.
    static std::vector<std::string> DescribeUnreadMembers(const std::string& buildOutput);

    // Test seam: when set, every process this class runs (cmake configure and build, the dependency query) calls
    // `runner` with its launch instead of starting it; the runner appends the process's
    // output and returns its exit code. Pass {} to start the processes again.
    using ProcessRunner = std::function<int(const ProcessLaunch& launch, std::string& outOutput)>;
    static void SetProcessRunnerForTests(ProcessRunner runner);
};

} // namespace NativeScripting
} // namespace GameEngine
