#pragma once

// SdkManifest — load the staged NativeScripting SDK manifest into a NativeBuildConfig.
//
// The editor builds hot-reloadable user-script DLLs from an SDK staged next to the
// running executable (NOT the engine source tree — we ship the exe). GameEngineSDK.cmake
// generates <exe>/SDK/nativescripting/manifest.txt with the engine build interface
// (include dir, Engine import lib, compile defs, SDK entry source, ComponentScanner) as
// paths RELATIVE to the SDK root, plus dev-tool absolute paths for cmake + dotnet.
//
// This fills only the engine-interface fields of NativeBuildConfig. The caller sets the
// project-specific SourceDir / BuildDir / ActiveDir.

#include "NativeScripting/NativeBuildConfig.h"

#include <filesystem>
#include <optional>
#include <string>

namespace GameEngine
{
namespace NativeScripting
{

// Load <sdkRoot>/nativescripting/manifest.txt into outConfig (engine-interface fields:
// CMakeExe, Config, IncludeDirs, EngineImportLib, Interface, InstalledSdk, MacOSDeploymentTarget, CompileDefinitions,
// CompileOptions, SdkEntrySource, DotnetExe, ComponentScannerExe, DetectBase; plus EditorImportLib/EditorIncludeDirs
// when the editor's SDK staged them). Relative manifest paths are resolved
// against sdkRoot. The user DLL's build config is mapped from the engine's config to a
// CRT-compatible standalone config (engine Debug → Debug /MDd; anything else → Release
// /MD — DebugFast uses the release CRT). Returns false with outError set when the
// manifest is missing or the essential build inputs (cmake / import lib / engine interface /
// include dir) are absent. A missing scanner is tolerated (the build falls back to macros-only).
bool LoadSdkManifest(const std::filesystem::path& sdkRoot,
                     NativeBuildConfig& outConfig,
                     std::string& outError);

/// The numbers in the EngineInterface.h at `header`. nullopt when it is not there: the engine build writes it last,
/// so the headers beside it are not complete now.
std::optional<SdkInterface> ReadSdkInterface(const std::filesystem::path& header);

/// Says that the SDK of `config` has no EngineInterfaceHeader, and what the user does about it.
std::string DescribeIncompleteSdk(const NativeBuildConfig& config);

/// The cmake of THIS machine: `recordedPath` (the SDK manifest's value, UTF-8) when it exists, else the first native
/// cmake in a PATH folder, else the platform's CMake install folders; empty when none. It starts no process.
std::filesystem::path ResolveCMakeExecutable(const std::string& recordedPath);

/// The dotnet of THIS machine: `recordedPath` (the SDK manifest's value, UTF-8) when it exists, else $DOTNET_ROOT, else
/// the first native dotnet in a PATH folder, else the platform's install folders; empty when none. The engine's one
/// dotnet search (manifest load, packaging preflight, DotnetHostCommand); it starts no process.
std::filesystem::path ResolveDotnetExecutable(const std::string& recordedPath);

} // namespace NativeScripting
} // namespace GameEngine
