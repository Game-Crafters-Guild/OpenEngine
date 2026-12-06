#pragma once

// CMakeInvoker — runs `cmake` configure + `cmake --build` for a user project.
//
// Synchronous: it blocks the calling thread, a job of the manager's build channel in the
// editor. cmake starts with an argument list, without a shell. Its stdout and stderr are
// captured as one stream, in write order, for the Output console.

#include "NativeScripting/NativeBuildConfig.h"

#include <filesystem>
#include <functional>
#include <string>

namespace GameEngine
{
struct ProcessLaunch;

namespace NativeScripting
{

// Counts parsed from the scanner's machine-readable summary line, so the build pipeline
// can tell on the console when a scan reflects nothing, skips a struct, finds a component
// in a .cpp, or keeps a held component out of Add Component. -1: no summary found.
struct ComponentScanStats
{
    int Reflected = -1;
    int Skipped = -1;
    int SourceFileWarnings = -1;
    // Components that a field of another component holds: not offered in Add Component.
    int Elements = -1;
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

    // True when the build tree holds a CMake cache that was configured for the module's
    // active folder (EffectiveActiveDir): the configure-once gate.
    static bool TreeConfigured(const NativeBuildConfig& config);

    // The CMake build tree of `config`: BuildDir/ninja for the Ninja generator (NinjaExe set),
    // else BuildDir. The IDE presets name the same tree.
    static std::filesystem::path BuildTreeDir(const NativeBuildConfig& config);

    // The counts of the component scan's summary line in a build's output (the scanner is a
    // step of the build); -1 for each when the build ran no component scan.
    static ComponentScanStats ScanSummaryOf(const std::string& buildOutput);

    // Test seam: when set, every process this class runs (cmake configure and build) calls
    // `runner` with its launch instead of starting it; the runner appends the process's
    // output and returns its exit code. Pass {} to start the processes again.
    using ProcessRunner = std::function<int(const ProcessLaunch& launch, std::string& outOutput)>;
    static void SetProcessRunnerForTests(ProcessRunner runner);
};

} // namespace NativeScripting
} // namespace GameEngine
