#pragma once

#include "Assets/Packages/PackageCodeModules.h"
#include "Assets/Packages/PackageResolver.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Engine/Build/EditorOnlyComponentNames.h"
#include "Engine/Build/FarFormExport.h"
#include "Engine/Build/GameConfig.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace GameEngine {

namespace Rendering
{
struct MetalLibraryCompileJob;
}

namespace NativeScripting
{
class NativeScriptManager;
}

struct ShippedScriptSources;
struct DesktopMaterialCookInputs;
struct ExportScriptFiles;
class ShipRules;

struct BuildSettings
{
    std::string platformName;
    std::vector<std::string> scenes;            // asset-relative paths
    std::string applicationIconPath;            // asset-relative texture path (empty = default)
    std::string renderPipelinePath;             // asset-relative path
    GameConfig playerConfig;
    std::filesystem::path outputDirectory;
    std::filesystem::path projectRoot;          // workspace root
    std::filesystem::path editorSDKPath;        // <Editor>/SDK
    std::filesystem::path runtimeDepsPath;      // <Editor>/ directory (DLLs colocated with Editor)
    // Verified Linux x64 runtime template. Content still passes through this
    // pipeline's asset/package/configuration stages; host runtime libraries
    // must never be copied into a template for a different target.
    std::filesystem::path prebuiltPlayerDirectory;
    std::vector<std::filesystem::path> userCppSources; // custom Player sources; gameplay ships in the native module
    bool compileScripts = true;
    std::string buildConfiguration = "Release";
    std::string cmakeGenerator;                 // e.g. "Visual Studio 17 2022", detected from environment
    std::filesystem::path vcpkgToolchainFile;   // path to vcpkg.cmake toolchain (for find_package resolution)
    std::filesystem::path vcpkgInstalledDir;    // engine build's vcpkg_installed tree, optional: the other
                                                // CRT flavor's runtime DLLs for a cross-flavor package, and
                                                // extra Player link inputs (-DGAMEENGINE_VCPKG_INSTALLED);
                                                // the Player links against the SDK alone without it
    std::string engineVersion;                  // engine version for SDK compatibility check (e.g. "2026.10.0-alpha.4")
    // The far forms of the built scenes, baked by the editor before the build (ExportFarForms packs them).
    std::vector<FarFormBuildInput> farForms;
};

struct BuildProgress
{
    enum class Stage
    {
        Idle,
        PreparingProject,
        CompilingPlayer,
        CompilingScripts,
        CollectingAssets,
        CopyingAssets,
        Assembling,
        Complete,
        Failed
    };

    Stage currentStage = Stage::Idle;
    float progress = 0.0f;         // 0..1
    std::string statusMessage;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    bool cancelled = false;
};

/// Build context passed to custom steps.
struct BuildContext
{
    const BuildSettings& settings;
    const std::filesystem::path& stagingDir;
    AssetManifest& manifest; // mutable — PreAssetCopy hooks can add/rewrite entries
};

/// Custom build step hook for extensibility.
/// Users can register steps that run at specific phases of the pipeline
/// (e.g., texture compression, localization packaging, platform post-processing).
/// Future: register from C# scripts or project config files.
struct BuildStep
{
    std::string name;
    std::function<bool(BuildContext& ctx)> execute;

    enum class Phase
    {
        PreCompile,
        PostCompile,
        PreAssetCopy,   // receives mutable AssetManifest — baking hooks go here
        PostAssetCopy,
        PrePackage      // platform-specific packaging (macOS .app bundle etc.)
    };
    Phase phase = Phase::PostAssetCopy;
};

/// Orchestrates the complete game build process.
///
/// Execution order (all output goes to a staging dir; renamed to final output on success):
///  0. WaitForNativeModuleBuilds — before anything reads a native module build record;
///     then DescribeOutputFolderRefusal
///  1. PreparePlayerProject   — copy template if needed, generate CMakeLists.txt
///  2. hooks: PreCompile
///  3. CompilePlayer          — cmake configure + build
///  4. CompileScripts         — dotnet build
///  5. hooks: PostCompile
///  6. AssetCollector::CollectGameContent — produces AssetManifest (NOT a hook, core
///     phase); the Web export ships the same set
///  7. hooks: PreAssetCopy    — receives mutable AssetManifest& (baking hooks go here)
///  8. CopyAssets             — copies files listed in manifest
///  9. CopyEngineShaders      — engine shaders (not GUID-tracked)
///     9a. WriteExportMeshLayouts — reads each shipped model once: its mesh boxes for step 13, its layouts for 9b
///     9b. CookMaterialVariants — MaterialVariantCook's packages for every material the export staged,
///     every material of its enabled packages and the engine's built-in ones into the content root's
///     `.Cache/Shaders`, the read-only shader cache the packaged game probes first
/// 10. hooks: PostAssetCopy
/// 11. CopyRuntimeDependencies — Player.exe, DLLs, managed assemblies
///     11b. native user scripts; 11c. package code (native modules + C# assemblies)
/// 12. WriteGameConfig        — emit game.config JSON
/// 13. StageAssetManifest     — the read-only .assetmanifest per mount (project beside
///     Assets/, one per staged package) + Packages/packages.index (Player mount list),
///     then the texture and LOD cooks, the far forms (ExportFarForms) and every staged asset's parser cook
/// 14. hooks: PrePackage
/// 15. PromoteFinishedExport  — check the output folder again, write the export record, then rename
///     staging/ -> outputDir/ (a macOS bundle: FinalizeOutput moves only the bundle)
class BuildPipeline
{
public:
    using ProgressCallback = std::function<void(const BuildProgress&)>;

    /// Registers the built-in package-staging step (PreAssetCopy: each
    /// package's Shaders/ folder and runtimeAssets + build validation) through the same
    /// RegisterStep hook external steps use. `nativeModuleBuilds` is the
    /// editor's native module builder that Execute waits for before it reads
    /// any build record; nullptr where no module builds run in this process
    /// (the export then reads the records as they are). Make the pipeline on the
    /// main thread, when the export starts: it reads the component registries.
    explicit BuildPipeline(NativeScripting::NativeScriptManager* nativeModuleBuilds);

    /// The components that this export takes out of its scenes: those of the moment when the pipeline was made, or of
    /// the next Tick of the native module builds when they loaded a module since then. So the export's job does not
    /// read the component registries, which the main thread changes. Null, with `outError`, when the export is
    /// cancelled or the editor closes before that Tick. Call it on the thread of the export.
    const EditorOnlyComponentNames* TakeEditorOnlyComponents(std::string& outError);

    bool Execute(const BuildSettings& settings, ProgressCallback progressCb);

    /// Empty when an export may replace `settings.outputDirectory`; else the refusal, which states the fix. It refuses
    /// the project root and its ancestors, and else asks DescribeUnrecordedEntriesRefusal (not for a macOS bundle,
    /// which replaces only itself). Execute and the Web export refuse with it before their first step that writes,
    /// and the Build panel asks before it starts an export.
    static std::string DescribeOutputFolderRefusal(const BuildSettings& settings);

    /// Preflight for the packaged C# compile steps: resolve the dotnet
    /// executable via the engine's shared discovery (the staged SDK manifest's
    /// recorded path, then PATH, then common install locations). Returns the
    /// resolved executable, or empty with `outError` set to
    /// DescribeMissingDotnet(). Public + static so the BuildPanel path, the
    /// headless trigger_build path, and tests all exercise the same resolution.
    static std::filesystem::path ResolveDotnetForPackaging(const std::filesystem::path& editorSdkPath,
                                                           std::string& outError);

    /// The loud, actionable preflight error the build reports when no dotnet
    /// SDK resolves — names the fix and everywhere discovery looked.
    static std::string DescribeMissingDotnet(const std::filesystem::path& editorSdkPath);

    /// The vcpkg installed tree's runtime DLL directories for the requested CRT
    /// flavor, in staging search order. Release flavor: {<triplet>/bin}. Debug
    /// flavor: {<triplet>/debug/bin, <triplet>/bin} — ports the overlay
    /// triplets build release-only ship no debug DLLs, so the release bin
    /// trails as a fallback and same-named debug variants shadow it. Empty when
    /// the tree is unset or the flavor's own bin dir is absent (the fallback
    /// never substitutes for the flavor dir). Public + static so packaging and
    /// tests exercise the same resolution.
    static std::vector<std::filesystem::path> FindVcpkgRuntimeBinDirsForFlavor(
        const std::filesystem::path& vcpkgInstalledDir, bool debugCrt);

    /// The file the SDK's GameEngineConfig.cmake writes into a consumer's build directory at
    /// configure (cmake/GameEngineSDK.cmake): the engine configuration it selected and links.
    static constexpr std::string_view kLinkConfigFileName = "GameEngineLinkConfig.txt";

    /// The engine runtime a packaged game ships, or why the export cannot ship one.
    struct PackagedEngineRuntime
    {
        std::filesystem::path Dir; // where Engine and GameEngine.Native ship from
        std::string Refusal;       // empty when Dir is set
    };

    /// The engine runtime for a player that links `linkConfig` (kLinkConfigFileName): the
    /// editor's own directory (`runtimeDepsPath`) when `linkConfig` is `engineConfig`, the
    /// configuration the running engine is built in, whose runtime the SDK does not duplicate;
    /// otherwise SDK/lib/<linkConfig>. Refused when that directory holds no engine runtime, and
    /// when `linkConfig` is not `engineConfig` while the export stages native modules
    /// (`nativeModules` names them, empty for none): they are built against this editor's own
    /// configuration, so their engine classes would lay out differently from the shipped
    /// engine's.
    static PackagedEngineRuntime ResolvePackagedEngineRuntime(const BuildSettings& settings,
                                                              std::string_view linkConfig,
                                                              std::string_view engineConfig,
                                                              std::string_view nativeModules);

    /// The native modules an export of `projectRoot` stages, named for a refusal: the project's
    /// native C++ user scripts when the running configuration's cache has their record, and the
    /// first native runtime module of `packageRuntimeModules`. Empty when there are none.
    static std::string DescribeStagedNativeModules(const std::filesystem::path& projectRoot,
                                                   const std::vector<PackageCodeModule>& packageRuntimeModules);

    /// The directories the packaged engine runtime stages from, in search order: the resolved
    /// `engineRuntimeDir` first, then the vcpkg runtime DLLs' source (`crossFlavorVcpkgBinDirs`
    /// when the player's CRT flavor differs from this editor's, else `editorDir`). Empty when
    /// `engineRuntimeDir` was never resolved, so the export fails closed rather than shipping the
    /// editor's own engine.
    static std::vector<std::filesystem::path> EngineRuntimeSearchDirs(
        const std::filesystem::path& engineRuntimeDir,
        const std::vector<std::filesystem::path>& crossFlavorVcpkgBinDirs, const std::filesystem::path& editorDir);

    /// The Player executable that the generated Player project built for the target `platformName`
    /// in `playerBuildDir`: under `<buildConfiguration>/` for a multi-config generator, else in
    /// the directory itself. Empty when the build left none.
    static std::filesystem::path FindCompiledPlayer(const std::filesystem::path& playerBuildDir,
                                                    std::string_view buildConfiguration,
                                                    std::string_view platformName);

    /// Request cancellation of the current build. Safe to call from any thread.
    void RequestCancel();
    bool IsCancelled() const;

    /// Starts `launch` with no shell and blocks until the tool exits or the build's cancel kills it. `output` and
    /// `onLine` get the tool's stdout and stderr lines as one stream, in write order (ProcessLaunch::StderrJoinsStdout).
    /// A tool that does not start gives exitCode -1 and a "Could not start" line.
    ShellProcessResult RunProcess(const ProcessLaunch& launch,
                                  std::function<void(const std::string& line)> onLine = nullptr);

    void RegisterStep(BuildStep step);

protected:
    // False: the export holds no cooked material programs, and says so. Only a test's own pipeline turns it off.
    bool m_CooksMaterials = true;

private:
    bool ExecuteImpl(const BuildSettings& settings);

    // Core phases
    bool PreparePlayerProject(const BuildSettings& s, const std::filesystem::path& stagingDir);
    bool CompilePlayer(const BuildSettings& settings);
    // Reads the configuration the player's configure linked and resolves the engine runtime
    // the package ships (ResolvePackagedEngineRuntime), refusing before the player compiles.
    bool ResolvePlayerEngineRuntime(const BuildSettings& s, const std::filesystem::path& playerBuildDir);
    bool CompileScripts(const BuildSettings& s, const std::filesystem::path& stagingDir);
    // Regenerates the scripts csproj and resolves it and the dotnet that builds the
    // sources (DecideScriptCompile). True with `outNothingToCompile` when there is nothing
    // to compile; false, with the error recorded, when the build needs the generated
    // project and it is missing.
    bool PrepareScriptProject(const BuildSettings& s, const ShippedScriptSources& sources, bool nativeAot,
                              std::filesystem::path& outProject, std::filesystem::path& outDotnet,
                              bool& outNothingToCompile);
    // The Debug package's managed build of `scriptsProj` into <staging>/Managed.
    bool BuildManagedScripts(const BuildSettings& s, const std::filesystem::path& stagingDir,
                             const std::filesystem::path& scriptsProj, const std::filesystem::path& dotnetExe);
    // Restores the NuGet packages of `scriptsProj` into the scripts' Dependencies folder
    // for the AOT publish, which compiles them in by reference.
    bool RestoreScriptPackagesForExport(const std::filesystem::path& scriptsProj,
                                        std::vector<std::filesystem::path>& outPackageAssemblies);
    bool CompileScriptsNativeAOT(const BuildSettings& s,
                                  const std::filesystem::path& stagingDir,
                                  const ShippedScriptSources& sources,
                                  const std::vector<std::filesystem::path>& packageAssemblies,
                                  const std::filesystem::path& dotnetExe);
    bool CopyAssets(const std::filesystem::path& stagingDir, const AssetManifest& manifest);
    bool CopyEngineShaders(const std::filesystem::path& stagingDir);
    // The material cook's inputs for this export. The Metal library step finds the SPIR-V of its
    // recorded stages in the same folders.
    DesktopMaterialCookInputs MakeMaterialCookInputs(const std::filesystem::path& contentRoot,
                                                     const BuildSettings& s) const;
    // `inputs`: from MakeMaterialCookInputs, with the files of WriteExportMeshLayouts in it.
    bool CookMaterialVariants(const std::filesystem::path& contentRoot, const BuildSettings& s,
                              const AssetManifest& manifest, DesktopMaterialCookInputs inputs);
    // Loads each shipped model once: keeps its mesh boxes in m_ShippedMeshBounds, and writes the (material, vertex
    // layout) pairs that the cook of inputs does not know, plus the union for each material that always ships.
    // Returns the file: empty with no pair, or a failed write (a warning). importedMaterials gets the sets' folder.
    std::filesystem::path WriteExportMeshLayouts(const BuildSettings& s, const AssetManifest& manifest,
                                                 const ShipRules& shipRules, const DesktopMaterialCookInputs& inputs,
                                                 std::filesystem::path& importedMaterials);
    // The script files of this export that can name an effect's component (ExportScriptFilesToRead): the project's
    // and each package's native module, the game's Player sources and the headers that they include, and for a
    // development export the managed assemblies of the C# scripts and the NuGet assemblies that they link.
    ExportScriptFiles ExportScriptFilesOf(const BuildSettings& s) const;
    // Writes the staged textures of `manifest` with their GUIDs for the material cook (WriteMaterialCookTextures).
    // Returns the file, or empty with a warning when it cannot be written.
    std::filesystem::path WriteExportCookTextures(const BuildSettings& s, const std::filesystem::path& contentRoot,
                                                  const AssetManifest& manifest);
    // Writes the world passes that the graph, the staged scenes and prefabs of `manifest` and the game's script
    // files reach, for the material cook. A script file that cannot be read, or a code module with no binary, adds
    // every effect, with a warning.
    // The file, or empty with a warning when the graph cannot be read: the cook then cooks every world pass of its table.
    std::filesystem::path WriteExportWorldPassReach(const BuildSettings& s, const AssetManifest& manifest);
    bool CompileMetalLibraries(const std::filesystem::path& contentRoot, const BuildSettings& s);
#if defined(__APPLE__)
    // Runs the Metal compiler with @p flags for each job; false when the export was cancelled.
    bool RunMetalCompileJobs(std::span<const Rendering::MetalLibraryCompileJob> jobs, std::span<const std::string> flags,
                             const std::filesystem::path& jobList);
#endif
    bool CopyThirdPartyNotices(const std::filesystem::path& contentRoot, const BuildSettings& s);
    bool CopyRuntimeDependencies(const std::filesystem::path& stagingDir, const BuildSettings& s);
    bool WriteGameConfig(const std::filesystem::path& stagingDir, const BuildSettings& s);
    bool StageAssetManifest(const std::filesystem::path& contentRoot, const AssetManifest& manifest);
    bool CookMeshLODs(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                      std::vector<std::filesystem::path>& cookedFiles);
    bool RunCustomSteps(BuildStep::Phase phase, BuildContext& ctx);
    bool FinalizeOutput(const std::filesystem::path& stagingDir, const std::filesystem::path& outputDir);

    // Package staging (P2). The PreAssetCopy half (asset collection into the
    // mutable manifest + validation) runs as the built-in registered step; the
    // code/index halves are core phases because they need the mac-aware content
    // root and must run after CopyRuntimeDependencies decided the script mode —
    // neither travels through BuildContext.
    bool RunPackageAssetStep(BuildContext& ctx);
    bool StagePackageCode(const std::filesystem::path& contentRoot, const BuildSettings& s);

    // Step 0: blocks this build thread until the editor's native module builds
    // settle, so every later read of a build record (the cross-host and cross-CRT
    // refusals, steps 11b/11c, the macOS bundle assembler) sees the latest build's
    // record. Reports each waited-on module set as progress. False (progress
    // already Failed, the error naming the fix) when cancelled, when the builds
    // were stopped, when play mode holds a finished build or a source change, or
    // when a shipped module's latest build failed.
    bool WaitForNativeModuleBuilds();

    // Progress reporting
    void ReportProgress(BuildProgress::Stage stage, float progress, const std::string& message);
    bool FailIfCancelled();
    // Runs `command` through sh -c or cmd /S /C and cancels it with the build. A tool that takes project or user text
    // (a path, a name) starts through RunProcess. Under sh, a step that needs the shell quotes each such part with
    // ShellQuote; under cmd, double quotes keep & | < > ^ literal but not %, so a cmd step takes no project text.
    ShellProcessResult RunShellCommand(const std::string& command,
                                       std::function<void(const std::string& line)> onLine);

    std::vector<BuildStep> m_CustomSteps;
    ProgressCallback m_ProgressCb;
    BuildProgress m_Progress;
    // Resolved per Execute: the project's enabled/disabled package set (fresh
    // from the on-disk manifest via ResolveBuildTimePackages), its
    // Player-context (runtime-only) code modules, and the session's registered
    // package mounts (for mid-session enable/disable drift attribution).
    PackageResolution m_PackageResolution;
    // The ship rules that the export's asset collection read. The later steps of the export use them, the package
    // step's walk included.
    ShipRules m_ShipRules;
    // The boxes of each shipped model's meshes (EncodeMeshBounds), from the models that WriteExportMeshLayouts loads.
    // The manifest ships them, so the game knows a model's size before it reads the file.
    FlatMap<GUID, std::string> m_ShippedMeshBounds;
    std::vector<PackageCodeModule> m_PackageRuntimeModules;
    // The reach components that the C# code of this export's NativeAOT publish names, read before the export removes
    // the publish's scratch; `Unread` is the first file it could not read. Empty when no publish ran.
    struct NativeAotScriptReach
    {
        std::unordered_set<std::string> Components;
        std::filesystem::path Unread;
    };
    std::optional<NativeAotScriptReach> m_NativeAotScriptReach;
    std::vector<std::string> m_SessionMountedPackageAliases;
    // Where the packaged Engine and GameEngine.Native come from: the runtime of the
    // configuration the player links (ResolvePlayerEngineRuntime). Empty for targets
    // that compile no player.
    std::filesystem::path m_EngineRuntimeDir;
    // Cross-CRT-flavor packaging (Windows): when the requested config's CRT flavor
    // differs from the running editor's, the engine's vcpkg runtime DLLs ship from
    // the vcpkg tree's flavor bin dirs (FindVcpkgRuntimeBinDirsForFlavor order)
    // instead of the editor's own directory. Empty for same-flavor builds.
    std::vector<std::filesystem::path> m_CrossFlavorVcpkgBinDirs;
    NativeScripting::NativeScriptManager* m_NativeModuleBuilds = nullptr;
    EditorOnlyComponentNames m_EditorOnlyComponents;
    std::uint64_t m_BuildsOfEditorOnlyComponents = 0; // AppliedBuildCount when they were read
    // One pipeline runs one Execute: the flag only ever goes from false to true,
    // so a cancel that lands before Execute starts is kept.
    std::atomic<bool> m_CancelRequested{false};
    CancellableShellProcess m_ActiveShellProcess;
};

} // namespace GameEngine
