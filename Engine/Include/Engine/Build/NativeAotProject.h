#pragma once

#include "Assets/Packages/PackageCodeModules.h"
#include "Engine/Build/CancellableShellProcess.h" // ProcessLaunch
#include "Platform/Process.h"                     // EnvironmentEdit

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{

namespace NativeScripting
{
class MsvcToolchain;
}

/// Inputs of the AOT project a ship-optimized build publishes (one assembly for
/// the project scripts and every runtime package C# module).
struct NativeAotProjectDesc
{
    std::filesystem::path ScriptSources;               ///< authored scripts root, globbed recursively; empty for none
    std::vector<PackageCodeModule> PackageModules;     ///< only runtime C# modules are compiled in
    std::vector<std::string> PackageDefines;           ///< union of enabled-package defines
    std::vector<std::filesystem::path> ReferenceDlls;  ///< staged SDK and NuGet package assemblies, referenced by HintPath
    std::filesystem::path GeneratorDll;                ///< source generator; empty when not staged
};

/// The text of <kNativeAotProjectName>.csproj for `dotnet publish /p:NativeLib=Shared`.
std::string GenerateNativeAotCsprojXml(const NativeAotProjectDesc& desc);

/// The compiler environment of a publish, or why there is none.
struct PublishEnvironment
{
    std::optional<std::vector<Platform::EnvironmentEdit>> Edits; ///< none: the publish uses this process's environment
    std::string Error;                                           ///< not empty: the publish must not start
};

/// The MSVC environment that `toolchain` captured. While its search runs, calls `onWait` once and waits on this thread
/// for the end of the search or for `isCanceled`. A search that failed gives an error: ILC's link step
/// needs the compiler that the search did not name.
PublishEnvironment WaitForPublishEnvironment(const NativeScripting::MsvcToolchain& toolchain,
                                             const std::function<bool()>& isCanceled,
                                             const std::function<void()>& onWait);

/// The intermediate folder of the AOT publish, relative to the project's folder: MSBuild compiles the scripts' IL there.
/// NativeAotPublishLaunch gives it to MSBuild on the command line, so no variable of the publish's environment
/// (Platform, for one) moves it.
std::filesystem::path NativeAotIntermediateFolder();

/// The `dotnet publish` of the AOT project `csproj` into `publishDir`, started by argument list. With
/// `compilerEnvironment` (on Windows, the captured MSVC environment's edits, even none) the child gets those edits
/// and ILC's link step uses the link.exe, LIB and INCLUDE they give (IlcUseEnvironmentalTools) instead of finding
/// Visual Studio itself; no cmd reads the captured batch, whose UTF-8 it would read in the console's code page.
ProcessLaunch NativeAotPublishLaunch(const std::filesystem::path& dotnetExe, const std::filesystem::path& csproj,
                                     const std::filesystem::path& publishDir,
                                     std::optional<std::vector<Platform::EnvironmentEdit>> compilerEnvironment);

} // namespace GameEngine
