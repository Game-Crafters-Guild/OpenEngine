#pragma once

#include "NativeScripting/NativeScriptingABI.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine {

/// Outcome of staging the project's editor-built native C++ user-script module
/// into a packaged game.
enum class NativeScriptStageOutcome
{
    NoScripts, ///< project has no native scripts — nothing staged, nothing logged loudly
    Staged,    ///< module (+PDB when available) staged with a relative record
    Failed     ///< the project HAS a native module but it could not be packaged — fatal to the build
};

/// What a native module of an exported game must be built for.
struct ShippedModuleNeeds
{
    /// The mark that a module needs for the engine that ships; nullopt when the SDK does not say it.
    std::optional<GE_ModuleMark> Engine;
    /// The GE_PACKAGE_... definitions that the module compiles with now (AppendPackageDefines).
    std::vector<std::string> PackageDefinitions;
};

/// Platform-neutral ship-safety step (C1/C2): reads the native build record
/// of the running engine's configuration (<projectRoot>/.Cache/NativeScripts/<configuration>/build,
/// or <cacheDir>/NativeScripts/<configuration>/build when a package module's writable cache dir
/// is passed instead of a project root; FindNativeModuleBuildRecord), refuses to
/// package a module whose mark does not fit `needs`, and stages into
/// <contentRoot>/NativeScripts:
///   - the user module DLL/.so (renamed back to its plain module name),
///   - its PDB when requested and found beside the build (Windows),
///   - a RELATIVE last_build.txt the Player resolves against its own root.
/// The Player compares the mark of the module with its own engine again.
/// A "successful" build that silently omits the user's C++ gameplay is worse than
/// a failed one, so every problem past "the project has no native scripts" appends
/// to `errors` and returns Failed. A macOS bundle stages here too, into its
/// Contents/Resources; MacBundleAssembler::MoveNativeModulesIntoFrameworks then
/// moves the image into Contents/Frameworks and rewrites the record.
NativeScriptStageOutcome StageNativeUserScriptsForPackage(const std::filesystem::path& projectRoot,
                                                          const std::filesystem::path& contentRoot,
                                                          const ShippedModuleNeeds& needs,
                                                          std::vector<std::string>& errors,
                                                          bool includeDebugSymbols);

} // namespace GameEngine
