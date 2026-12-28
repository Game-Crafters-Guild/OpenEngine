#pragma once

// NativeBuildConfig / NativeBuildResult — inputs and outputs of the C10
// generate→compile→load→register pipeline.
//
// The config describes HOW to build a user module against this engine: where the
// user sources live, where to build, and the engine's build interface (include
// dirs + import lib + compile defs). In C10 the caller supplies the engine
// interface (the integration test reads it from CMake generator expressions; the
// editor-runtime path will read a staged SDK manifest in a later slice).

#include "Types/Types.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

/// A native module whose headers another module includes.
struct NativeModuleDependency
{
    /// Its NativeBuildConfig::ModuleName.
    std::string ModuleName;
    /// The package that delivers it, for the build messages.
    std::string PackageName;
    /// Its source root. Every header under it is a source of the dependent: a public header
    /// can include a private one, so the digest and the watcher cover them all.
    std::filesystem::path SourceDir;
    /// Its package root: the top-level Tests folder of that package holds no source.
    std::filesystem::path PackageRootDir;
    /// The folders on the dependent's include path: the public include folders of the module.
    std::vector<std::filesystem::path> IncludeDirs;
};

/// The numbers in the SDK's EngineInterface.h.
struct SdkInterface
{
    std::uint64_t Engine = 0u; // GE_ENGINE_INTERFACE
    std::uint64_t Editor = 0u; // GE_EDITOR_INTERFACE
    std::uint64_t ComponentScanner = 0u; // GE_COMPONENT_SCANNER

    bool operator==(const SdkInterface&) const = default;
};

struct NativeBuildConfig
{
    // Directory holding the user's sources (the generated CMakeLists.txt globs every
    // translation unit under it into the user DLL; NativeSourceTree.h has the extensions).
    std::filesystem::path SourceDir;

    // The package a module belongs to; empty for a project's own scripts. Its
    // top-level Tests folder never compiles into the module, even when SourceDir
    // is the package root (AssetIgnoreRules::IgnorePackageTestsFolder).
    std::filesystem::path PackageRootDir;
    // Its name, for the messages; empty for a project's own scripts.
    std::string PackageName;

    // The module's own public include folders, on its own include path, so that its code
    // includes its public headers by the path its dependents use.
    std::vector<std::filesystem::path> PublicIncludeDirs;

    // The modules whose headers this module includes, dependencies first. A module does not
    // load while a module it includes failed its build (NativeScriptManager).
    std::vector<NativeModuleDependency> Dependencies;

    // Directory that receives the generated CMakeLists.txt and is passed to
    // `cmake -S`. Empty keeps the legacy SourceDir behavior for user projects.
    // Package sources can be installed inside a signed/read-only app bundle, so
    // their generated project lives under the package's writable derived cache.
    std::filesystem::path ProjectDir;

    // The user project's OWN build directory — kept separate from the engine's
    // build dir so user-DLL builds never contend with the engine build.
    std::filesystem::path BuildDir;

    // The copies that load: after each link the build copies the module and its debug data into
    // ActiveDir/<hash>/ and names the copy in ActiveDir/<ModuleName>.stamp (StampScript). No later
    // link writes a copy, so a loaded or debugged module never blocks a build. Empty: BuildDir/active.
    std::filesystem::path ActiveDir;

    std::filesystem::path CMakeExe;   // path to the cmake executable
    std::string           Config = "Debug"; // build config; MUST match the host engine's

    // The engine's build interface — exactly what a consumer of the Engine import
    // lib needs. Mirrors Engine's INTERFACE_INCLUDE_DIRECTORIES / link lib / defs / options.
    // SDK folders only: user code that a module includes goes in Dependencies.
    std::vector<std::filesystem::path> IncludeDirs;
    std::filesystem::path              EngineImportLib;
    std::vector<std::string>           CompileDefinitions;
    // Engine's INTERFACE_COMPILE_OPTIONS: the options the engine headers need. Generator
    // expressions stay unevaluated; the generated project evaluates them.
    std::vector<std::string>           CompileOptions;
    // The header with the numbers of the SDK's public headers (cmake/WriteEngineInterface.cmake), and the numbers
    // in it. The SDK has it only while its headers are complete.
    std::filesystem::path              EngineInterfaceHeader;
    SdkInterface                       Interface;
    // The SDK is not in the folder where an engine build of this machine stages it: an installed or unpacked
    // engine. The times of its headers then say nothing about the objects of a module.
    bool                               InstalledSdk = false;
    // The GE_PACKAGE_... definitions among CompileDefinitions, in order (AppendPackageDefines).
    std::vector<std::string>           PackageDefinitions;
    // The oldest macOS the engine runs on (its CMAKE_OSX_DEPLOYMENT_TARGET). The module
    // builds for the same version, so it loads wherever the engine loads. Empty leaves
    // the minimum to the compiler's default.
    std::string                        MacOSDeploymentTarget;

    // EditorSDK interface (native Editor-kind package modules only): the
    // EditorSDK import lib + the staged editor headers. Empty for Runtime modules
    // and in Player layouts (the editor stages the EditorSDK; nothing else does).
    // When set, the generated project links the lib, the include dirs join the
    // compile, and the module's mark names the editor's interface too.
    std::filesystem::path              EditorImportLib;
    std::vector<std::filesystem::path> EditorIncludeDirs;

    // Root of the staged engine SDK the interface above lives under. When set, the
    // generated CMakeLists references SDK paths through the GAMEENGINE_SDK_DIR cmake
    // variable (passed live on every engine-driven configure) instead of baking this
    // machine's absolute paths; the baked default in the file is only a last-known-good
    // for IDE / manual configures. Empty → paths are emitted absolute (out-of-SDK
    // layouts, e.g. the integration test's engine-build-tree interface).
    std::filesystem::path SdkRoot;

    // SDK source compiled into every user DLL: provides its mark and the two ABI functions, so the
    // user never writes them. Added to the generated target's sources.
    std::filesystem::path SdkEntrySource;

    // SDK script that the generated project runs after each link (StampNativeModule.cmake): it
    // copies the module and its debug data into a folder of their own under ActiveDir and writes
    // the stamp that names the copy.
    std::filesystem::path StampScript;

    // The build machine's dotnet as the SDK manifest recorded it (empty in a build without
    // C# scripting); game packaging resolves its C# steps through it.
    std::filesystem::path DotnetExe;
    // Component scanner (optional). When set, the pipeline runs the scanner executable
    // over SourceDir before building and compiles the generated registration into the
    // user DLL — so `struct X : ECS::ComponentBase` is auto-registered with no macro.
    // Leave empty to use explicit macros only.
    std::filesystem::path ComponentScannerExe;
    std::string           DetectBase = "ComponentBase"; // inheritors of this base are detected

    // Fast-build toolchain (filled by the manager from the detected MsvcToolchain). When
    // NinjaExe is set, the build uses the Ninja generator — far less per-build overhead
    // than MSBuild, so warm rebuilds are quick and "cold == warm" with no resident server.
    // MsvcEnvBatch (Windows) is a .bat that sets the cached MSVC environment; its variables are
    // the environment of the configure and the build, so cl.exe finds its headers/libs without
    // running vcvars again. Both empty → fall back to the platform default generator (Visual Studio).
    std::filesystem::path NinjaExe;
    std::filesystem::path MsvcEnvBatch;

    // SDK make program of the Ninja build (NativeBuildLock): it runs NinjaExe under the module's
    // build lock, so the editor and an IDE that build one tree take turns.
    std::filesystem::path BuildLockTool;

    // Logical name for the generated user-DLL target / output (e.g. "UserScripts").
    std::string ModuleName = "UserScripts";

    // P3 packages: absolute root of the package's shipped prebuilt binaries
    // (manifest `prebuilt` dir). When set, the manager tries the
    // host-fingerprint-matching DLL under it BEFORE building from source
    // (PrebuiltModuleBinaries.h); absent/mismatched prebuilts fall back to the
    // source build with a loud log. Empty = source-only (the project module).
    std::filesystem::path PrebuiltDir;
};

inline std::filesystem::path EffectiveProjectDir(const NativeBuildConfig& config)
{
    return config.ProjectDir.empty() ? config.SourceDir : config.ProjectDir;
}

inline std::filesystem::path EffectiveActiveDir(const NativeBuildConfig& config)
{
    return config.ActiveDir.empty() ? (config.BuildDir / "active") : config.ActiveDir;
}

/// The cache variable of the generated project that names EffectiveActiveDir: every configure
/// passes it, and the step after each link copies the module into that folder.
inline constexpr const char* kActiveDirCacheVariable = "GE_NATIVE_ACTIVE_DIR";

/// The cache variable of a Ninja tree that names the Ninja that the build lock tool runs.
inline constexpr const char* kNinjaCacheVariable = "GE_NATIVE_NINJA";

/// The build lock of a module: <EffectiveActiveDir>/NativeBuild.lock. Each build (through the build lock
/// tool) and each configure holds it, so the editor, an IDE and a shell that build one tree take turns.
inline constexpr const char* kNativeBuildLockFileName = "NativeBuild.lock";

/// Set, to the lock file, in the environment of the children of a process that holds the build lock:
/// a configure or a build under it does not take the lock again.
inline constexpr const char* kLockHeldEnvironmentVariable = "GE_NATIVE_BUILD_LOCK";

// Appends package-provided compile defines to a user-module build config.
// The mark of the module names them (GE_ModuleMark::PackageDefinitions).
inline void AppendPackageDefines(NativeBuildConfig& config, const std::vector<std::string>& defines)
{
    config.CompileDefinitions.insert(config.CompileDefinitions.end(), defines.begin(), defines.end());
    config.PackageDefinitions.insert(config.PackageDefinitions.end(), defines.begin(), defines.end());
}

struct NativeBuildResult
{
    bool        Configured = false; // cmake configure succeeded (or cache present)
    bool        Compiled   = false; // cmake --build succeeded
    bool        Loaded      = false; // DLL loaded
    bool        Registered  = false; // Register_v1 returned success
    std::string Output;             // merged build output (for the console)
    std::string Error;              // a one-line failure summary, empty on success
    std::filesystem::path LoadedModulePath; // the stamped copy actually loaded
    std::string ModuleId;           // logical module whose result is being reported
    // True only when this result mapped a new module image and ran its registrars.
    // Cached callbacks for an image already mapped in this process leave it false.
    bool RegistrationsChanged = false;

    // Error is set on every failure path, so it is the success predicate. The
    // Configured/Compiled/Loaded/Registered flags stay as a "which stage failed"
    // diagnostic for the build console and tests.
    bool Success() const { return Error.empty(); }
};

} // namespace NativeScripting
} // namespace GameEngine
