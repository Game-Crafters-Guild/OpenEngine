#pragma once

#include "Assets/Packages/PackageCodeModules.h"
#include "Engine/Build/CancellableShellProcess.h" // ProcessLaunch
#include "Platform/Process.h"                     // EnvironmentEdit

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{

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

/// The `dotnet publish` of the AOT project `csproj` into `publishDir`, started by argument list. With
/// `compilerEnvironment` (on Windows, the captured MSVC environment's edits, even none) the child gets those edits
/// and ILC's link step uses the link.exe, LIB and INCLUDE they give (IlcUseEnvironmentalTools) instead of finding
/// Visual Studio itself; no cmd reads the captured batch, whose UTF-8 it would read in the console's code page.
ProcessLaunch NativeAotPublishLaunch(const std::filesystem::path& dotnetExe, const std::filesystem::path& csproj,
                                     const std::filesystem::path& publishDir,
                                     std::optional<std::vector<Platform::EnvironmentEdit>> compilerEnvironment);

} // namespace GameEngine
