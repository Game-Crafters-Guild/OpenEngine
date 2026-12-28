#include "Engine/Build/BuildPipeline.h"
#include "ShippedMeshLayoutPairs.h"
#include "ShippedScriptSources.h"
#include "StagedAssetRedirects.h"
#include "Engine/Build/AppIconGenerator.h"
#include "Engine/Build/BuildHost.h"
#include "Engine/Build/DirectoryCopy.h"
#include "Engine/Build/EngineFilesReadByName.h"
#include "Engine/Build/ExportRequirements.h"
#include "Engine/Build/LinuxRuntimeTemplate.h"
#include "Engine/Build/MacBundleAssembler.h"
#include "Engine/Build/MaterialVariantCookTool.h"
#include "Engine/Build/NativeAotProject.h"
#include "Engine/Build/NativeAotPublish.h"
#include "Engine/Build/NativeScriptStaging.h"
#include "Engine/Build/OutputPromotion.h"
#include "Engine/Build/PackageBuildStaging.h"
#include "Engine/Build/PlayerBuildConfig.h"
#include "Engine/Build/TerrainPageExport.h"
#include "Engine/Build/TexturePackageCook.h"
#include "Engine/Build/PlayerSourcePreparation.h"
#include "Engine/Build/RuntimeDependencyStaging.h"
#include "Engine/Build/ShellUtil.h"
#include "Engine/Build/ShipRules.h"
#include "Engine/Build/ShippedSceneRead.h"
#include "Engine/Build/StagedAssetCook.h"
#include "Scripting/ScriptTargetFramework.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Platform/Process.h"
#include "Rendering/ShaderCache/MetalLibraryArchive.h"
#include "Rendering/ShaderCache/MetalLibraryBake.h"
#include "Rendering/ShaderCache/ShaderStageRecord.h"
#include "Assets/Packages/PackagesIndex.h"
#include "Scripting/NativeAotScriptsLibrary.h"
#include "Scripting/PathResolver.h"
#include "Scripting/ScriptManager.h"
#include "Scripting/ScriptPackageRestore.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "NativeScripting/NativeScriptManager.h" // MsvcToolchain env for dotnet publish
#include "NativeScripting/PrebuiltModuleBinaries.h"
#include "NativeScripting/SdkManifest.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/Parsers/ParserExtractionHelpers.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Assets/MeshLODCache.h"
#include "Assets/ShaderProgramAsset.h"
#include "Assets/MeshLODGenerator.h"
#include "Assets/ModelAsset.h"
#include "Assets/RecordedMeshBounds.h"
#include "Assets/MaterialAsset.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/Parsers/SceneAssetParser.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Core/ApplicationPaths.h"
#include "Core/Engine.h"
#include "Logger/Logger.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "AssetDatabase/AssetRecord.h"
#include "AssetCore/PathNormalization.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>
#include <cmath>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h> // NativeAOT export-table probe (CompileScriptsNativeAOT)
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;

namespace GameEngine {


// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static bool CopyDirectoryRecursive(const fs::path& src,
                                   const fs::path& dst,
                                   const std::function<bool()>& shouldCancel = nullptr)
{
    if (!fs::is_directory(src))
        return true;

    fs::create_directories(dst);
    for (const auto& entry : fs::recursive_directory_iterator(src))
    {
        if (shouldCancel && shouldCancel())
            return false;

        const auto rel = fs::relative(entry.path(), src);
        const auto target = dst / rel;
        if (entry.is_directory())
            fs::create_directories(target);
        else
            fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing);
    }
    return true;
}

// True when this build should produce a macOS .app via the prebuilt-inject path.
// Only on a macOS host — the bundle assembly needs ditto/codesign/install_name_tool
// (cross-host Mac builds are unsupported and rejected up front in ExecuteImpl).
static bool IsMacBundleTarget(const BuildSettings& s)
{
#if defined(__APPLE__)
    return s.platformName == "Mac";
#else
    (void)s;
    return false;
#endif
}

// What a native module needs to ship: the engine of the staged SDK, and `packageDefinitions`, the same set that the
// editor appended to the module's build config (the defines of all enabled packages for the project module, the
// module's own effective defines for a package module).
static ShippedModuleNeeds NeedsOfNativeModule(const BuildSettings& s, std::vector<std::string> packageDefinitions)
{
    ShippedModuleNeeds needs{.Engine = std::nullopt, .PackageDefinitions = std::move(packageDefinitions)};
    NativeScripting::NativeBuildConfig sdk;
    std::string manifestErr;
    if (!NativeScripting::LoadSdkManifest(s.editorSDKPath, sdk, manifestErr))
    {
        Logger::Log::Warning("Build: no SDK manifest ({}); native user scripts cannot be packaged", manifestErr);
        return needs;
    }
    // Exported games hold runtime modules only, so the mark names no editor.
    needs.Engine = NativeScripting::HostModuleMark(/*editorInterface=*/0u);
    needs.Engine->EngineInterface = sdk.Interface.Engine;
    return needs;
}

// True when the running configuration's cache holds a native build record for the project,
// as StageNativeUserScriptsForPackage reads it.
static bool HasNativeUserScriptRecord(const fs::path& projectRoot)
{
    fs::path buildDir;
    return NativeScripting::FindNativeModuleBuildRecord(projectRoot, NativeScripting::EngineBuildConfiguration(),
                                                        buildDir)
        .has_value();
}

// True when `dir` holds the engine runtime the packaged game loads beside its executable: every
// library of EngineRuntimeLibrarySet under this platform's shared-library name.
static bool HoldsEngineRuntime(const fs::path& dir)
{
#if defined(_WIN32)
    constexpr std::string_view kPrefix = "";
    constexpr std::string_view kExtension = ".dll";
#elif defined(__APPLE__)
    constexpr std::string_view kPrefix = "lib";
    constexpr std::string_view kExtension = ".dylib";
#else
    constexpr std::string_view kPrefix = "lib";
    constexpr std::string_view kExtension = ".so";
#endif
    std::error_code ec;
    for (const RuntimeDependency& library : EngineRuntimeLibrarySet())
    {
        if (!fs::exists(dir / (std::string(kPrefix) + library.Candidates + std::string(kExtension)), ec))
            return false;
    }
    return true;
}

// "Engine and GameEngine.Native": the engine runtime libraries, for a refusal that names them.
static std::string EngineRuntimeLibraryNames()
{
    const std::span<const RuntimeDependency> libraries = EngineRuntimeLibrarySet();
    std::vector<std::string_view> names;
    names.reserve(libraries.size());
    for (const RuntimeDependency& library : libraries)
        names.push_back(library.Candidates);
    return Join(names, ", ", " and ");
}

BuildPipeline::PackagedEngineRuntime BuildPipeline::ResolvePackagedEngineRuntime(const BuildSettings& settings,
                                                                                 std::string_view linkConfig,
                                                                                 std::string_view engineConfig,
                                                                                 std::string_view nativeModules)
{
    const std::string requested = "Build configuration '" + settings.buildConfiguration + "'";
    if (linkConfig.empty())
        return {{}, requested + " links no engine configuration the SDK recorded (" + std::string(kLinkConfigFileName) +
                        " in the player's build directory). Rebuild this editor so its SDK's GameEngineConfig.cmake "
                        "records it."};
    const std::string linked(linkConfig);
    if (linkConfig != engineConfig && !nativeModules.empty())
    {
        // Only a configuration a player can be built in can be requested; a DebugFast editor's
        // own configuration is not one, so it is offered only when it is.
        const std::string own(engineConfig);
        const std::string requestOwn =
            IsSupportedPlayerBuildConfig(engineConfig)
                ? "Set build.platform." + settings.platformName + ".buildConfig to '" + own + "', "
                : std::string();
        return {{}, requested + " links the SDK's '" + linked + "' engine, but this editor runs the '" + own +
                        "' engine and builds " + std::string(nativeModules) +
                        " against it, so they would load beside an engine whose classes lay out differently. " +
                        requestOwn + (requestOwn.empty() ? "Export" : "export") + " from an editor built in '" +
                        linked + "', or remove the native module from this export."};
    }
    const fs::path dir =
        linkConfig == engineConfig ? settings.runtimeDepsPath : settings.editorSDKPath / "lib" / linked;
    if (!HoldsEngineRuntime(dir))
        return {{}, requested + " links the SDK's '" + linked + "' engine, but " + PathToUtf8(dir) +
                        " holds no engine runtime (" + EngineRuntimeLibraryNames() + "). Build the engine in '" + linked +
                        "' and rebuild this editor so its SDK stages that runtime."};
    return {dir, {}};
}

std::vector<fs::path> BuildPipeline::EngineRuntimeSearchDirs(const fs::path& engineRuntimeDir,
                                                             const std::vector<fs::path>& crossFlavorVcpkgBinDirs,
                                                             const fs::path& editorDir)
{
    if (engineRuntimeDir.empty())
        return {};
    std::vector<fs::path> dirs{engineRuntimeDir};
    if (crossFlavorVcpkgBinDirs.empty())
        dirs.push_back(editorDir);
    else
        dirs.insert(dirs.end(), crossFlavorVcpkgBinDirs.begin(), crossFlavorVcpkgBinDirs.end());
    return dirs;
}

std::string BuildPipeline::DescribeStagedNativeModules(const fs::path& projectRoot,
                                                       const std::vector<PackageCodeModule>& packageRuntimeModules)
{
    std::vector<std::string> modules;
    if (HasNativeUserScriptRecord(projectRoot))
        modules.emplace_back("the project's native C++ user scripts");
    for (const PackageCodeModule& module : packageRuntimeModules)
    {
        if (module.Lang != PackageModuleRecord::ModuleLang::Cpp)
            continue;
        modules.push_back("package '" + module.PackageName + "' (native runtime module)");
        break;
    }
    return Join(modules, ", ", " and ");
}

bool BuildPipeline::ResolvePlayerEngineRuntime(const BuildSettings& s, const fs::path& playerBuildDir)
{
    std::string linkConfig;
    std::ifstream(playerBuildDir / kLinkConfigFileName) >> linkConfig;
    const PackagedEngineRuntime runtime =
        ResolvePackagedEngineRuntime(s, linkConfig, GE_ENGINE_BUILD_CONFIG,
                                     DescribeStagedNativeModules(s.projectRoot, m_PackageRuntimeModules));
    if (!runtime.Refusal.empty())
    {
        m_Progress.errors.push_back(runtime.Refusal);
        return false;
    }
    m_EngineRuntimeDir = runtime.Dir;
    if (linkConfig != GE_ENGINE_BUILD_CONFIG)
        Logger::Log::Info("Build: the player links the SDK's '{}' engine; its runtime ships from '{}' "
                          "(staged when that config was last built; rebuild it if stale)",
                          linkConfig, PathToUtf8(m_EngineRuntimeDir));
    return true;
}

std::vector<fs::path> BuildPipeline::FindVcpkgRuntimeBinDirsForFlavor(const fs::path& vcpkgInstalledDir,
                                                                      bool debugCrt)
{
    std::error_code ec;
    if (vcpkgInstalledDir.empty() || !fs::is_directory(vcpkgInstalledDir, ec))
        return {};
    for (const auto& entry : fs::directory_iterator(vcpkgInstalledDir, ec))
    {
        if (!entry.is_directory() || entry.path().filename() == "vcpkg")
            continue;
        const fs::path flavorBin =
            debugCrt ? (entry.path() / "debug" / "bin") : (entry.path() / "bin");
        if (!fs::is_directory(flavorBin, ec))
            continue;
        std::vector<fs::path> dirs{flavorBin};
        // Ports the overlay triplets build release-only (cmake/triplets) install
        // no debug DLLs at all: the debug flavor falls back to the release bin,
        // trailing so same-named debug variants keep shadowing it. The release
        // flavor gets no debug fallback — a debug-first candidate name
        // (freetyped, zd, …) must never pull a debug DLL into a release package.
        if (debugCrt)
        {
            const fs::path releaseBin = entry.path() / "bin";
            if (fs::is_directory(releaseBin, ec))
                dirs.push_back(releaseBin);
        }
        return dirs;
    }
    return {};
}

static fs::path ResolveThirdPartyNoticesSource(const BuildSettings& s)
{
    std::error_code ec;
    const std::array<fs::path, 4> candidates{
        s.runtimeDepsPath / "ThirdPartyNotices",
        s.runtimeDepsPath.parent_path() / "Resources" / "ThirdPartyNotices",
        s.editorSDKPath / "ThirdPartyNotices",
        s.editorSDKPath.parent_path() / "ThirdPartyNotices",
    };

    for (const fs::path& candidate : candidates)
    {
        if (!candidate.empty() && fs::is_directory(candidate, ec))
            return candidate;
        ec.clear();
    }

    return {};
}

// ---------------------------------------------------------------------------
// Progress
// ---------------------------------------------------------------------------

void BuildPipeline::ReportProgress(BuildProgress::Stage stage, float progress, const std::string& message)
{
    m_Progress.currentStage = stage;
    m_Progress.progress = progress;
    m_Progress.statusMessage = message;
    if (m_ProgressCb)
        m_ProgressCb(m_Progress);
    Logger::Log::Info("Build: [{}] {}", progress * 100.0f, message);
}

// ---------------------------------------------------------------------------
// Custom steps
// ---------------------------------------------------------------------------

BuildPipeline::BuildPipeline(NativeScripting::NativeScriptManager* nativeModuleBuilds)
    : m_NativeModuleBuilds(nativeModuleBuilds),
      m_EditorOnlyComponents(EditorOnlyComponentNames::OfRegisteredComponents()),
      m_BuildsOfEditorOnlyComponents(nativeModuleBuilds ? nativeModuleBuilds->AppliedBuildCount() : 0)
{
    // Built-in package staging phase, registered through the same hook external
    // steps use. PreAssetCopy fits it exactly: the step receives the collected
    // manifest MUTABLE, appends each enabled package's Shaders/ folder and runtimeAssets, and runs
    // the loud build validation before a single asset is copied.
    BuildStep packageStep;
    packageStep.name = "PackageAssetStaging";
    packageStep.phase = BuildStep::Phase::PreAssetCopy;
    packageStep.execute = [this](BuildContext& ctx) { return RunPackageAssetStep(ctx); };
    RegisterStep(std::move(packageStep));
}

void BuildPipeline::RegisterStep(BuildStep step)
{
    m_CustomSteps.push_back(std::move(step));
}

void BuildPipeline::RequestCancel()
{
    m_CancelRequested.store(true);
    m_ActiveShellProcess.Kill();
}

bool BuildPipeline::IsCancelled() const
{
    return m_CancelRequested.load();
}

bool BuildPipeline::FailIfCancelled()
{
    if (!m_CancelRequested.load())
        return false;

    m_Progress.cancelled = true;
    ReportProgress(BuildProgress::Stage::Failed, m_Progress.progress, "Build cancelled");
    return true;
}

ShellProcessResult BuildPipeline::RunShellCommand(const std::string& command,
                                                 std::function<void(const std::string& line)> onLine)
{
    return m_ActiveShellProcess.Run(
        command, {},
        [this]() { return m_CancelRequested.load(); },
        std::move(onLine));
}

// The launch's command for the build log (ShellUtil.h).
static std::string CommandForLog(const ProcessLaunch& launch)
{
    return CommandForLog(launch.Executable, launch.Arguments);
}

// Adds one line of a tool's output to `output` and hands it to `onLine`.
static void AddOutputLine(std::string& output, const std::function<void(const std::string& line)>& onLine,
                          const std::string& line)
{
    output += line;
    output += '\n';
    if (onLine)
        onLine(line);
}

ShellProcessResult BuildPipeline::RunProcess(const ProcessLaunch& launch,
                                             std::function<void(const std::string& line)> onLine)
{
    // A failed tool writes its error text to stderr: one stream keeps that text in its place among the stdout lines.
    ProcessLaunch merged = launch;
    merged.StderrJoinsStdout = true;
    std::string output;
    ShellProcessResult result = m_ActiveShellProcess.Run(
        merged,
        [this]() { return m_CancelRequested.load(); },
        [&output, &onLine](const std::string& line) { AddOutputLine(output, onLine, line); });
    if (result.exitCode == ShellProcessResult::kNotStarted && !result.cancelled)
        AddOutputLine(output, onLine,
                      result.startError.empty()
                          ? "Could not start '" + launch.Executable + "'. Check that it is installed."
                          : result.startError);
    result.output = std::move(output);
    return result;
}

bool BuildPipeline::RunCustomSteps(BuildStep::Phase phase, BuildContext& ctx)
{
    for (const auto& step : m_CustomSteps)
    {
        if (step.phase != phase)
            continue;
        if (FailIfCancelled())
            return false;

        Logger::Log::Info("Build: Running custom step '{}'", step.name);
        if (!step.execute(ctx))
        {
            m_Progress.errors.push_back("Custom step '" + step.name + "' failed");
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Execute
// ---------------------------------------------------------------------------

bool BuildPipeline::Execute(const BuildSettings& settings, ProgressCallback progressCb)
{
    m_ProgressCb = std::move(progressCb);
    m_Progress = BuildProgress{};
    m_NativeAotScriptReach.reset();

    try
    {
        return ExecuteImpl(settings);
    }
    catch (const std::exception& e)
    {
        m_Progress.errors.push_back(std::string("Exception during build: ") + e.what());
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Build failed with exception");
        return false;
    }
    catch (...)
    {
        m_Progress.errors.push_back("Unknown exception during build");
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Build failed with unknown exception");
        return false;
    }
}

std::string BuildPipeline::DescribeOutputFolderRefusal(const BuildSettings& settings)
{
    const fs::path normalizedOutput = fs::weakly_canonical(settings.outputDirectory);
    const fs::path projectFromOutput = fs::weakly_canonical(settings.projectRoot).lexically_relative(normalizedOutput);
    if (settings.outputDirectory.empty() || settings.projectRoot.empty() ||
        (!projectFromOutput.empty() && *projectFromOutput.begin() != ".."))
        return "Build output must be a separate directory, not the project root or its ancestor";
    // A macOS export replaces only the bundle that it names, so the other entries of the folder stay.
    if (IsMacBundleTarget(settings))
        return {};
    return DescribeUnrecordedEntriesRefusal(settings.outputDirectory);
}

bool BuildPipeline::ExecuteImpl(const BuildSettings& settings)
{
    // A cancel requested before Execute (the Build panel closing right after it
    // started this build) stops here, before the wait below can block on Ticks that
    // the closing editor no longer runs.
    if (FailIfCancelled())
        return false;

    // 0. The editor builds native modules (project and packages) asynchronously and
    // writes each build record when the build's load completes. Every record read
    // below (the cross-host and cross-CRT refusals, steps 11b/11c, the bundle
    // assembler) comes after this wait, so none of them sees a build in flight.
    if (!WaitForNativeModuleBuilds())
        return false;

    if (std::string refusal = DescribeOutputFolderRefusal(settings); !refusal.empty())
    {
        m_Progress.errors.push_back(std::move(refusal));
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Unsafe build output directory");
        return false;
    }
    const fs::path normalizedOutput = fs::weakly_canonical(settings.outputDirectory);
    const bool prebuiltLinux = !settings.prebuiltPlayerDirectory.empty();
    if (prebuiltLinux)
    {
        const auto outputFromTemplate = normalizedOutput.lexically_relative(fs::weakly_canonical(settings.prebuiltPlayerDirectory));
        if (!outputFromTemplate.empty() && *outputFromTemplate.begin() != "..")
        {
            m_Progress.errors.push_back("Template input and export output must not overlap");
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Unsafe template output directory");
            return false;
        }
        if ((settings.platformName != "Steam" && settings.platformName != "Linux") ||
            !IsLinuxX64Elf(settings.prebuiltPlayerDirectory / "Player"))
        {
            m_Progress.errors.push_back("A Linux runtime template requires a Linux/Steam target and an x64 ELF Player");
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Invalid runtime template target");
            return false;
        }
    }
#if defined(__linux__) && defined(__x86_64__)
    const bool crossHostTemplate = false;
#else
    const bool crossHostTemplate = prebuiltLinux;
#endif

    // Resolve the project's package set once for the whole build — the single
    // fresh snapshot every consumer reads: asset collection, validation, code
    // staging, package definitions, and the shipped packages.index. The
    // session's registered package mounts are captured alongside so the
    // PreAssetCopy validation can attribute mid-session enable/disable drift
    // (mounts only update on project open). Player context — Editor-kind
    // modules never ship.
    m_SessionMountedPackageAliases.clear();
    for (const AssetSourceDesc& source :
         EngineCore::GetInstance().GetAssetManager().GetRegisteredSources())
    {
        if (source.Alias != kAssetSourceAliasProject && source.Alias != kAssetSourceAliasEditor)
            m_SessionMountedPackageAliases.push_back(source.Alias);
    }
    m_PackageResolution =
        ResolveBuildTimePackages(settings.projectRoot, m_SessionMountedPackageAliases);
    m_PackageRuntimeModules =
        CollectPackageCodeModules(m_PackageResolution, /*editorContext=*/false);

    // A native template is a runtime, not a cross-compiler. Refuse projects
    // needing target code instead of dropping their gameplay or shipping the
    // running editor's Mach-O/PE modules in a Linux game.
    if (crossHostTemplate &&
        (HasAuthoredCSharpSources(settings.projectRoot / "Assets") ||
         !settings.userCppSources.empty() ||
         !m_PackageRuntimeModules.empty() ||
         HasNativeUserScriptRecord(settings.projectRoot)))
    {
        m_Progress.errors.push_back(
            "This Linux export contains gameplay code. Build it with the Linux x64 editor/SDK "
            "so C#, native scripts and package modules match the target, then prepare/upload "
            "that output with publish_game.py from any host. A runtime template alone cannot compile target gameplay.");
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Linux gameplay requires a Linux x64 build worker");
        return false;
    }

    const BuildHost host = CurrentBuildHost();
    if (!prebuiltLinux && !BuildHostCompilesTarget(host, settings.platformName))
    {
        m_Progress.errors.push_back(std::string(UnsupportedBuildTargetMessage(host)));
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Build host does not support the selected target");
        return false;
    }

    const fs::path stagingDir = ExportStagingFolder(settings.outputDirectory);

    // Clean previous staging directory.
    std::error_code ec;
    fs::remove_all(stagingDir, ec);
    fs::create_directories(stagingDir, ec);

    // The configuration is free text in the settings UI, and it reaches cmake,
    // dotnet and the Player output path. A name the generated Player project
    // does not declare fails deep inside the build with MSBuild's MSB8013 —
    // refuse it here instead, naming what is buildable.
    if (!IsSupportedPlayerBuildConfig(settings.buildConfiguration))
    {
        std::vector<std::string_view> supported;
        supported.reserve(std::size(kPlayerBuildConfigs));
        for (const PlayerBuildConfigInfo& info : kPlayerBuildConfigs)
            supported.push_back(info.Name);
        m_Progress.errors.push_back(
            "Build configuration '" + settings.buildConfiguration +
            "' is not one the packaged Player can be built in (" + Join(supported, ", ") +
            "). The engine's own 'DebugFast' is an editor configuration and does not exist in the "
            "generated Player project. Set build.platform." + settings.platformName +
            ".buildConfig to one of those configurations, or clear it to use the default (" +
            std::string(DefaultPlayerBuildConfig()) + ").");
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Unsupported build configuration");
        return false;
    }

    // The packaged game's engine runtime is the one its player links, which the
    // player's configure records (ResolvePlayerEngineRuntime, in CompilePlayer).
    m_EngineRuntimeDir.clear();
    m_CrossFlavorVcpkgBinDirs.clear();

#if defined(_WIN32)
    // The engine's vcpkg runtime DLLs must match the PLAYER's CRT flavor. Only
    // "Debug" uses the debug CRT (/MDd, _ITERATOR_DEBUG_LEVEL=2); a mixed-CRT
    // player links cleanly — LNK2038 never crosses a DLL import boundary — then
    // dies at static init on the first cross-module STL access
    // (AutoComponentRegistrar -> registry map find with mismatched
    // std::unordered_map layouts). Same flavor as this editor: the editor's own
    // directory carries them. Other flavor: the vcpkg tree's per-flavor runtime
    // DLLs, refusing, naming exactly what is missing, only when that flavor is
    // genuinely absent.
    {
#if defined(_DEBUG)
        const bool editorDebugCrt = true;
#else
        const bool editorDebugCrt = false;
#endif
        const bool playerDebugCrt = PlayerBuildConfigUsesDebugCrt(settings.buildConfiguration);
        if (!prebuiltLinux && playerDebugCrt != editorDebugCrt)
        {
            const std::string flavorName = playerDebugCrt ? "debug-CRT (/MDd)" : "release-CRT (/MD)";
            const std::vector<fs::path> vcpkgBinDirs =
                FindVcpkgRuntimeBinDirsForFlavor(settings.vcpkgInstalledDir, playerDebugCrt);

            const std::string nativeModuleBlocker =
                DescribeStagedNativeModules(settings.projectRoot, m_PackageRuntimeModules);

            std::string refusal;
            if (vcpkgBinDirs.empty())
            {
                refusal = std::string("the vcpkg installed tree has no ") +
                          (playerDebugCrt ? "<triplet>/debug/bin" : "<triplet>/bin") +
                          " runtime DLLs for that flavor (build.vcpkgInstalledDir = '" +
                          PathToUtf8(settings.vcpkgInstalledDir) +
                          "'; set it in the project's .Editor/ProjectSettings.json to the engine build's "
                          "vcpkg_installed directory)";
            }
            else if (!nativeModuleBlocker.empty())
            {
                refusal = "native modules build in the editor's own CRT flavor and cannot cross it: " +
                          nativeModuleBlocker +
                          ". Package in a config matching this editor (" +
                          std::string(editorDebugCrt ? "Debug" : "a release-CRT config") +
                          "), or disable the package(s) for this project";
            }
            if (!refusal.empty())
            {
                m_Progress.errors.push_back(
                    "Build configuration '" + settings.buildConfiguration + "' needs the " + flavorName +
                    " engine runtime, but this editor runs the other flavor and " + refusal +
                    ". Alternatively set build.platform." + settings.platformName +
                    ".buildConfig to a config matching this editor's flavor.");
                ReportProgress(BuildProgress::Stage::Failed, 0.0f,
                               "Requested CRT flavor is not available for packaging");
                return false;
            }

            m_CrossFlavorVcpkgBinDirs = vcpkgBinDirs;
            std::vector<std::string> vcpkgDirs;
            vcpkgDirs.reserve(vcpkgBinDirs.size());
            for (const fs::path& dir : vcpkgBinDirs)
                vcpkgDirs.push_back(PathToUtf8(dir));
            Logger::Log::Info("Build: cross-flavor package — vcpkg runtime from '{}'", Join(vcpkgDirs, "', '"));
        }
    }
#endif

    // macOS ships a prebuilt-inject .app: the Player binary, MoltenVK, Frameworks
    // and engine ABIs all come from the SDK template, and the project's content is
    // injected into a copy of it (no per-game recompile). For that target, assets
    // and game.config are written straight into the bundle's Contents/Resources,
    // the content root the Player resolves from its Contents/MacOS (ApplicationPaths::
    // InstallContentRootFor); otherwise they go flat into the staging dir.
    const bool macBundle = IsMacBundleTarget(settings);
    // The .app folder takes the file-safe name, so "../x" or "a/b" cannot leave the output folder.
    // The display name (CFBundleName, game.config) keeps the name as typed.
    const std::string gameName = FileSafeGameName(settings.playerConfig.gameName);
    const fs::path bundlePath = stagingDir / (gameName + ".app");
    const fs::path contentRoot =
        macBundle ? ApplicationPaths::InstallContentRootFor(bundlePath / "Contents" / "MacOS") : stagingDir;

    // Build a placeholder manifest for early hook phases.
    AssetManifest manifest;
    BuildContext ctx{settings, stagingDir, manifest};

    // 1. Prepare player project (Windows/Linux) OR copy the prebuilt .app template (macOS).
    ReportProgress(BuildProgress::Stage::PreparingProject, 0.05f, "Preparing player project...");
    if (FailIfCancelled())
        return false;
    if (prebuiltLinux)
    {
        // Copy runtime only. Project content is collected below, through the
        // exact same hooks, GUID manifests and package index as native builds.
        const bool includeSymbols = PlayerBuildConfigIncludesDebugSymbols(settings.buildConfiguration);
        if (!CopyDirectoryKeepingLinks(settings.prebuiltPlayerDirectory, stagingDir, ec,
            [this]() { return FailIfCancelled(); }, [includeSymbols](const fs::path& relative) {
                return IsRuntimeTemplateGamePayload(*relative.begin()) ||
                    (!includeSymbols && IsRuntimeTemplateDebugSymbol(relative));
            }))
        {
            if (ec)
            {
                m_Progress.errors.push_back("Could not copy runtime template: " + ec.message());
                ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to copy runtime template");
            }
            return false;
        }
        fs::remove(stagingDir / "Managed" / ScriptingPaths::kScriptsAssemblyFileName, ec);
    }
    else if (macBundle)
    {
        const fs::path sdkTemplate = settings.editorSDKPath / "templates" / "Player.app";
        if (!MacBundleAssembler::PrepareBundle(sdkTemplate, bundlePath, m_Progress.errors))
        {
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to prepare app bundle from template");
            return false;
        }
    }
    else if (!PreparePlayerProject(settings, stagingDir))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to prepare player project");
        return false;
    }

    // 2. PreCompile hooks
    if (!RunCustomSteps(BuildStep::Phase::PreCompile, ctx))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "PreCompile hook failed");
        return false;
    }

    if (FailIfCancelled()) return false;

    // 3. Compile player (skipped for macOS — the prebuilt template IS the player binary).
    if (!macBundle && !prebuiltLinux)
    {
        ReportProgress(BuildProgress::Stage::CompilingPlayer, 0.15f, "Compiling the Player...");
        if (!CompilePlayer(settings))
        {
            if (m_Progress.cancelled)
                return false;
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to compile the Player");
            return false;
        }
    }

    // 4. Compile scripts. A project with no C# returns true (quiet skip); an
    // attempted compile that fails fails the build in every configuration, so no package ships without its C#.
    if (settings.compileScripts && !crossHostTemplate)
    {
        ReportProgress(BuildProgress::Stage::CompilingScripts, 0.35f, "Compiling scripts...");
        if (!CompileScripts(settings, stagingDir))
        {
            if (m_Progress.cancelled)
                return false;
#if !GE_ENABLE_SCRIPTING
            // Nothing compiled: CompileScripts refused a project with C# scripts, and its error
            // names why.
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "C# scripts cannot be packaged by this editor");
            return false;
#else
            if (!m_PackageResolution.Disabled.empty())
            {
                std::vector<std::string_view> disabledNames;
                disabledNames.reserve(m_PackageResolution.Disabled.size());
                for (const ResolvedPackage& package : m_PackageResolution.Disabled)
                    disabledNames.push_back(package.Manifest.Name);
                m_Progress.errors.push_back(
                    "Note: package(s) [" + Join(disabledNames, ", ") + "] are disabled in "
                    "Packages/manifest.json — if the compile errors reference their types or "
                    "#if defines, enable the package(s) or remove the references");
            }
            m_Progress.errors.push_back(
                "Script compilation failed — the packaged game would ship without its C# gameplay");
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Script compilation failed");
            return false;
#endif
        }
    }

    // 5. PostCompile hooks
    if (!RunCustomSteps(BuildStep::Phase::PostCompile, ctx))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "PostCompile hook failed");
        return false;
    }

    if (FailIfCancelled()) return false;

    // 6. Collect assets
    ReportProgress(BuildProgress::Stage::CollectingAssets, 0.45f, "Collecting assets...");
    if (FailIfCancelled()) return false;
    {
        AssetCollector collector(EngineCore::GetInstance().GetAssetManager());
        std::string collectError;
        if (!collector.CollectGameContent(settings.scenes, settings.renderPipelinePath,
                                          EngineCore::GetInstance().GetResolvedAssetRoot(), manifest,
                                          m_Progress.warnings, collectError))
        {
            for (std::string_view line : Split(collectError, '\n'))
                m_Progress.errors.emplace_back(line);
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, collectError);
            return false;
        }
        m_ShipRules = collector.GetShipRules();
        m_ShippedMeshBounds.Clear();
    }
    // ctx.manifest binds the local `manifest`, updated in place above — so the
    // PreAssetCopy/PostAssetCopy/PrePackage hooks below see the collected manifest.

    // 7. PreAssetCopy hooks (baking goes here)
    if (!RunCustomSteps(BuildStep::Phase::PreAssetCopy, ctx))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "PreAssetCopy hook failed");
        return false;
    }

    // 7a. Step 6 adds no Never asset, so a Never entry here comes from a PreAssetCopy step.
    {
        const size_t errorsBefore = m_Progress.errors.size();
        m_ShipRules.ReportNeverEntries(manifest, EngineCore::GetInstance().GetResolvedAssetRoot(),
                                       "a build step added it. Change the step or the rule.", m_Progress.errors);
        // The manifest is complete here, and the package step told its own reason for a reference that is gone.
        const std::vector<std::string> sceneErrors =
            DescribeScenesThatDoNotLoad(EngineCore::GetInstance().GetAssetManager(), manifest,
                                        EngineCore::GetInstance().GetResolvedAssetRoot(), m_Progress.warnings);
        m_Progress.errors.insert(m_Progress.errors.end(), sceneErrors.begin(), sceneErrors.end());
        if (m_Progress.errors.size() > errorsBefore)
        {
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, m_Progress.errors[errorsBefore]);
            return false;
        }
    }

    // 8. Copy assets. Always the FULL manifest: the staging dir is recreated
    // from scratch every build (and renamed away on success), so an incremental
    // diff against a persisted manifest starves the fresh staging of every
    // unchanged asset — catastrophically so when the manifest survived a FAILED
    // build whose staging never shipped (P2.1 BUG 3: "next build copies 0
    // assets"). No cross-build copy state exists any more; the stale
    // .Build/asset_manifest.json from older editors is removed below.
    ReportProgress(BuildProgress::Stage::CopyingAssets, 0.55f, "Copying assets...");
    {
        std::error_code staleEc;
        fs::remove(settings.projectRoot / ".Build" / "asset_manifest.json", staleEc);
        if (!CopyAssets(contentRoot, manifest))
        {
            if (m_Progress.cancelled)
                return false;
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to copy assets");
            return false;
        }
    }

    // 9. Copy engine shaders
    if (!CopyEngineShaders(contentRoot))
    {
        if (!m_Progress.cancelled)
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to copy the engine shaders");
        return false;
    }

    // 9a. Read each shipped model once: the boxes of its meshes for the asset manifest (13), and what its meshes draw
    // for the material cook.
    DesktopMaterialCookInputs cookInputs = MakeMaterialCookInputs(contentRoot, settings);
    cookInputs.MeshLayouts =
        WriteExportMeshLayouts(settings, manifest, m_ShipRules, cookInputs, cookInputs.ImportedMaterials);

    // 9b. Cook the material variants into the content root's shader cache (13f packs it). A missing tool or a
    // package that cannot be staged fails the build; a variant that does not cook is a warning.
    if (m_CooksMaterials)
    {
        if (!CookMaterialVariants(contentRoot, settings, manifest, std::move(cookInputs)))
        {
            if (!m_Progress.cancelled)
                ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to cook material shaders");
            return false;
        }
        if (!CompileMetalLibraries(contentRoot, settings))
            return false;
    }
    else
    {
        const std::string message = "The material cook is off, so this export holds no cooked material programs and the "
                                    "game compiles each one at its first use. Only a test exports like this: do not "
                                    "ship it.";
        Logger::Log::Warning("Build: {}", message);
        m_Progress.warnings.push_back(message);
    }

    // 9c. Stage third-party notices/licenses for bundled engine modules and assets.
    if (!CopyThirdPartyNotices(contentRoot, settings))
    {
        if (m_Progress.cancelled)
            return false;
        m_Progress.warnings.push_back("Third-party notice copy failed or skipped");
    }

    // 10. PostAssetCopy hooks
    if (!RunCustomSteps(BuildStep::Phase::PostAssetCopy, ctx))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "PostAssetCopy hook failed");
        return false;
    }

    if (FailIfCancelled()) return false;

    // 11. Assemble runtime: copy flat deps (Windows/Linux) OR inject into the .app (macOS).
    ReportProgress(BuildProgress::Stage::Assembling, 0.70f, "Assembling runtime...");
    if (macBundle)
    {
        // Generate the .icns into a scratch dir (the in-pipeline icon step lives in
        // PreparePlayerProject, which the bundle path skips).
        const fs::path iconScratch = stagingDir / ".iconbuild";
        fs::path icnsPath;
        const AppIconGenerationResult iconResult = GenerateApplicationIcons(settings, iconScratch);
        if (iconResult.success)
            icnsPath = iconScratch / "icons" / "Mac" / "AppIcon.icns";
        else if (!iconResult.error.empty())
            m_Progress.warnings.push_back("Application icon: " + iconResult.error);
        for (const std::string& warning : iconResult.warnings)
            m_Progress.warnings.push_back("Application icon: " + warning);

        if (!MacBundleAssembler::InjectRuntime(settings, bundlePath, stagingDir, icnsPath, m_Progress.errors,
                                               m_Progress.warnings))
        {
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to assemble app bundle");
            return false;
        }
    }
    else if (!prebuiltLinux && !CopyRuntimeDependencies(stagingDir, settings))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to copy runtime dependencies");
        return false;
    }

    // 11b. Editor-built native C++ user scripts, into the content root on every target. A
    // project with no native scripts stages nothing; a native module that cannot
    // be packaged correctly fails the build — a "successful" game without its C++
    // gameplay is worse.
    if (!crossHostTemplate && StageNativeUserScriptsForPackage(
            settings.projectRoot, contentRoot,
            NeedsOfNativeModule(settings, CollectAllPackageDefines(m_PackageResolution)),
            m_Progress.errors, PlayerBuildConfigIncludesDebugSymbols(settings.buildConfiguration)) == NativeScriptStageOutcome::Failed)
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to package native user scripts");
        return false;
    }

    // 11c. Package code: native runtime modules per package (same record
    // as 11b) and compiled package C# runtime assemblies
    // next to GameEngine.Scripts.dll. Same loudness rule as 11b.
    if (!crossHostTemplate && !StagePackageCode(contentRoot, settings))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to package code modules of enabled packages");
        return false;
    }

    // 11d. A bundle's code lives in Contents/Frameworks, where codesign signs it with
    // the bundle; the content root keeps only the records the Player reads.
    if (macBundle && !MacBundleAssembler::MoveNativeModulesIntoFrameworks(bundlePath, m_Progress.errors))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to move native modules into the app bundle");
        return false;
    }

    // 12. Write game.config (into the bundle's Contents/Resources on macOS).
    if (!WriteGameConfig(contentRoot, settings))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to write game config");
        return false;
    }

    // 13. Stage the authoritative GUID identity as flat, read-only `.assetmanifest`s:
    // the project's beside Assets/, one per staged package beside its own
    // Packages/<alias>/Assets/ — each mount stays an independent GUID namespace.
    // The packaged Player mounts them (no filesystem scan, no SQLite); without them,
    // imported-asset references re-mint random GUIDs and fail to resolve.
    if (!StageAssetManifest(contentRoot, manifest))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to stage asset manifest");
        return false;
    }

    // 13b. Packages/packages.index — the Player's package mount list (dev layouts
    // resolve Packages/manifest.json instead; a packaged game re-resolves nothing).
    if (!StagePackagesIndex(contentRoot, manifest, m_PackageResolution, m_PackageRuntimeModules,
                            m_Progress.errors))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to stage packages.index");
        return false;
    }

    // 13c. Cook the staged content: strip the editor-only components from the staged scenes,
    // bake the copied texture bytes using the exact metadata just staged, then ship every asset
    // whose parser has a packaged form cooked (particle stacks). Cancellation is polled
    // synchronously; the exporter cannot publish a partially cooked package, and an asset that
    // cannot cook fails the build rather than shipping broken.
    TexturePackageCookStats textureStats;
    // The pack leaves out each texture source that a payload replaced; it fails on any other missing file.
    std::vector<fs::path> replacedTextureSources;
    std::string cookError;
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const EditorOnlyComponentNames* const editorOnly = TakeEditorOnlyComponents(cookError);
    if (!editorOnly || !CookStagedContent(contentRoot, manifest, assets.GetRegistry(), assets.GetParserRegistry(),
                                          *editorOnly, assets.GetTextureCookWorkers(), &assets.GetJobSystem(),
                                          [this]() { return m_CancelRequested.load(); },
                                          textureStats, replacedTextureSources, cookError))
    {
        if (FailIfCancelled())
            return false;
        m_Progress.errors.push_back(cookError);
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to cook staged content");
        return false;
    }
    Logger::Log::Info("Build: Staged {} texture artifacts for {} textures ({} reused, {} bytes)",
        textureStats.Artifacts, textureStats.Textures, textureStats.ReusedArtifacts, textureStats.Bytes);
    if (textureStats.UnclassifiedTextures || textureStats.SkippedTextures)
        Logger::Log::Warning("Build: Texture fallback summary: {} unclassified, {} without registered identity",
                             textureStats.UnclassifiedTextures, textureStats.SkippedTextures);

    // Stage the engine files the Player opens by name (the moon picture) on every platform: no
    // Player template carries them. The texture cook removes the staged source of a project texture at the
    // same path, so this step runs after it.
    {
        std::string stageError;
        if (!StageEngineFilesPlayerReadsByName(ApplicationPaths::GetInstallAssetsRoot(), contentRoot, stageError))
        {
            m_Progress.errors.push_back(stageError);
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, stageError);
            return false;
        }
    }

    // 13d. Cook a LOD cache (.gelod) for every LOD-enabled model, also one with no levels: a shipped run reads
    // its models' LODs from the caches only and never generates them.
    std::vector<fs::path> lodCaches;
    if (!CookMeshLODs(contentRoot, manifest, lodCaches))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to cook LOD caches");
        return false;
    }

    // 13d2. Pack the far forms that the editor baked for the built scenes, and the list of built combinations that
    // the Player reads. A far form whose bake failed fails the build: the game would draw that model's mesh levels.
    {
        const FarFormExportResult farForms = ExportFarForms(contentRoot, settings.farForms, &m_CancelRequested);
        if (FailIfCancelled())
            return false;
        m_Progress.warnings.insert(m_Progress.warnings.end(), farForms.Warnings.begin(), farForms.Warnings.end());
        if (!farForms.Errors.empty())
        {
            m_Progress.errors.insert(m_Progress.errors.end(), farForms.Errors.begin(), farForms.Errors.end());
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to pack the impostors");
            return false;
        }
    }

    // 13e. Pack each shipped terrain heightmap's cooked pages into its terrain container
    // (Assets/Cooked/Terrain/<guid>.geterrain), cooking it in the project cache first when it changed.
    {
        AssetManager& pageAssets = EngineCore::GetInstance().GetAssetManager();
        const TerrainPageExportResult pages = ExportTerrainPages(
            settings.projectRoot, contentRoot, manifest, pageAssets.GetRegistry(), &EngineCore::GetInstance().GetJobSystem(),
            &m_CancelRequested);
        for (const std::string& warning : pages.Warnings)
            m_Progress.warnings.push_back(warning);
    }

    // 13f. Pack the cooked shader cache, the LOD caches, the cooked textures, the terrain containers (13e), the
    // engine's shader files (step 9) and the shader files elsewhere, and the assets of each packed type into
    // Content.gepak, after every cook and bake that reads or writes them.
    ReportProgress(BuildProgress::Stage::Assembling, 0.90f, "Packing the game content...");
    if (std::string packError; !PackStagedContent(contentRoot, manifest, replacedTextureSources, lodCaches, packError))
    {
        m_Progress.errors.push_back(packError);
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to pack the game content");
        return false;
    }

    // 14. PrePackage hooks (platform-specific bundling)
    if (!macBundle && !PackageLinuxIconsToStaging(settings, stagingDir))
        m_Progress.warnings.push_back("Failed to package Linux application icons");

    if (!RunCustomSteps(BuildStep::Phase::PrePackage, ctx))
    {
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "PrePackage hook failed");
        return false;
    }

    // 15. Finalize.
    ReportProgress(BuildProgress::Stage::Assembling, 0.95f, "Finalizing output...");
    if (macBundle)
    {
        // Codesign is the FINAL mutation — game.config + manifest were just written
        // into the bundle, which would otherwise invalidate the signature.
        if (!MacBundleAssembler::Codesign(bundlePath, std::string(), m_Progress.errors))
        {
            ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to codesign app bundle");
            return false;
        }
        // Move ONLY the finished .app into the output dir (the staging dir also
        // holds compile scratch). stagingDir is a sibling of outputDirectory, so
        // the rename stays on one filesystem.
        std::error_code fec;
        const fs::path finalApp = settings.outputDirectory / (gameName + ".app");
        fs::create_directories(settings.outputDirectory, fec);
        if (!FinalizeOutput(bundlePath, finalApp))
        {
            if (!m_Progress.cancelled)
                ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to finalize app bundle");
            return false;
        }
        fs::remove_all(stagingDir, fec);
        Logger::Log::Info("Build: macOS app finalized at '{}'", PathToUtf8(finalApp));
    }
    else
    {
        if (!PromoteFinishedExport(stagingDir, settings.outputDirectory, m_Progress.errors, m_Progress.warnings,
                                   [this]() { return m_CancelRequested.load(); }))
        {
            if (!FailIfCancelled())
                ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Failed to finalize output");
            return false;
        }
        Logger::Log::Info("Build: Output finalized at '{}'", PathToUtf8(settings.outputDirectory));
    }

    ReportProgress(BuildProgress::Stage::Complete, 1.0f,
                   m_CooksMaterials ? "Build complete!"
                                    : "Build complete, but this export holds no cooked material programs.");
    return true;
}

// ---------------------------------------------------------------------------
// PreparePlayerProject
// ---------------------------------------------------------------------------

namespace
{
// The text in `path` that an item of a CMake target's list cannot carry as written, or empty: ';' splits the item,
// a '[' or ']' without its pair joins the items after it, "$<" is evaluated, and off Windows '\' is an escape.
std::string_view CMakeListBreakingText(std::string_view path)
{
    if (path.find(';') != std::string_view::npos)
        return ";";
#if !defined(_WIN32)
    if (path.find('\\') != std::string_view::npos)
        return "\\";
#endif
    if (path.find("$<") != std::string_view::npos)
        return "$<";
    const auto opens = std::ranges::count(path, '[');
    const auto closes = std::ranges::count(path, ']');
    if (opens > closes)
        return "[";
    if (closes > opens)
        return "]";
    return {};
}
} // namespace

PlayerCMakeListsGenerationResult GeneratePlayerCMakeLists(std::string_view templateText, std::string_view gameName,
                                                          const fs::path& sdkCMakeDir,
                                                          const std::vector<fs::path>& sources,
                                                          std::string_view appIconSection)
{
    PlayerCMakeListsGenerationResult result;
    // One quoted argument per source, and per folder that holds a header.
    std::string sourcesList;
    std::string includeDirsList;
    FlatSet<std::string> includeDirs;
    for (const fs::path& source : sources)
    {
        const std::string path = PathToUtf8(source);
        const bool header = source.extension() == ".h";
        const std::string folder = header ? PathToUtf8(source.parent_path()) : std::string();
        std::string_view refused = CMakeListBreakingText(path);
        if (refused.empty())
            refused = CMakeListBreakingText(folder);
        if (!refused.empty())
        {
            result.Error = "CMake cannot build the Player source '" + path + "': '" + std::string(refused) +
                           "' in a path does not reach a target's list as written. Rename the file or folder.";
            return result;
        }
        if (!HasExactUtf8Form(source))
        {
            result.Error = "CMake cannot build the Player source '" + path +
                           "': a name in its path holds half of a UTF-16 surrogate pair (shown as U+FFFD), which has no UTF-8 form. "
                           "Rename the file or folder.";
            return result;
        }
        sourcesList += "    " + QuoteCMakeArgument(path) + "\n";
        if (!header)
            continue;
        std::string quotedFolder = QuoteCMakeArgument(folder);
        if (includeDirs.Insert(quotedFolder))
            includeDirsList += "    " + quotedFolder + "\n";
    }

    // The template writes the quotes around the game name and the SDK folder. The Visual Studio generator names the
    // solution file after project(), so project() takes the game name made safe as a file name.
    const std::pair<std::string_view, std::string> placeholders[] = {
        {"@GE_FILE_SAFE_GAME_NAME@", EscapeCMakeText(ApplicationPaths::SanitizeForFolderName(gameName))},
        {"@GE_GAME_NAME@", EscapeCMakeText(gameName)},
        {"@GE_SDK_CMAKE_DIR@", EscapeCMakeText(PathToUtf8(sdkCMakeDir))},
        {"@GE_DISCOVERED_SOURCES@", std::move(sourcesList)},
        {"@GE_USER_INCLUDE_DIRS@", std::move(includeDirsList)},
        {"@GE_APP_ICON_SECTION@", std::string(appIconSection)},
    };
    std::size_t at = 0;
    while (at < templateText.size())
    {
        const std::size_t marker = std::min(templateText.find('@', at), templateText.size());
        result.Text.append(templateText.substr(at, marker - at));
        at = marker;
        if (at == templateText.size())
            break;
        const std::string_view rest = templateText.substr(at);
        const auto placeholder = std::ranges::find_if(
            placeholders, [rest](const auto& entry) { return rest.starts_with(entry.first); });
        if (placeholder == std::end(placeholders))
        {
            result.Text += '@';
            ++at;
            continue;
        }
        result.Text += placeholder->second;
        at += placeholder->first.size();
    }
    return result;
}

bool BuildPipeline::PreparePlayerProject(const BuildSettings& s, const fs::path& /*stagingDir*/)
{
    const fs::path buildDir = s.projectRoot / ".Build" / "Player";
    std::error_code ec;
    fs::create_directories(buildDir, ec);

    std::vector<fs::path> allSources;
    std::string sourceError;
    if (!PreparePlayerSources(s.editorSDKPath / "templates" / "Player",
                              buildDir / "Source", s.userCppSources, allSources, sourceError))
    {
        m_Progress.errors.push_back(std::move(sourceError));
        return false;
    }
    // Generate CMakeLists.txt from template.
    const fs::path templateFile = s.editorSDKPath / "templates" / "Player" / "GeneratedCMakeLists.txt.in";
    if (!fs::exists(templateFile))
    {
        m_Progress.errors.push_back("CMakeLists template not found: " + PathToUtf8(templateFile));
        return false;
    }

    std::ifstream templateIn(templateFile);
    if (!templateIn.is_open())
    {
        m_Progress.errors.push_back("Failed to read CMakeLists template: " + PathToUtf8(templateFile));
        return false;
    }
    std::string templateContent((std::istreambuf_iterator<char>(templateIn)),
                                 std::istreambuf_iterator<char>());

    std::string iconCmakeSection = "# No application icon configured\n";
    const AppIconGenerationResult iconResult = GenerateApplicationIcons(s, buildDir);
    if (!iconResult.error.empty())
        m_Progress.warnings.push_back("Application icon: " + iconResult.error);
    else if (iconResult.success)
        iconCmakeSection = iconResult.cmakeIconSection;
    for (const std::string& warning : iconResult.warnings)
        m_Progress.warnings.push_back("Application icon: " + warning);

    PlayerCMakeListsGenerationResult lists = GeneratePlayerCMakeLists(
        templateContent, s.playerConfig.gameName, s.editorSDKPath / "cmake", allSources, iconCmakeSection);
    if (!lists.Error.empty())
    {
        m_Progress.errors.push_back(std::move(lists.Error));
        return false;
    }

    const fs::path outputCMake = buildDir / "CMakeLists.txt";
    std::ofstream out(outputCMake);
    if (!out.is_open())
    {
        m_Progress.errors.push_back("Failed to write " + PathToUtf8(outputCMake));
        return false;
    }
    out << lists.Text;
    if (!out.good())
    {
        m_Progress.errors.push_back("Failed to write " + PathToUtf8(outputCMake));
        return false;
    }
    out.close();

    Logger::Log::Info("Build: Generated CMakeLists.txt with {} source files", allSources.size());
    return true;
}

// ---------------------------------------------------------------------------
// CompilePlayer
// ---------------------------------------------------------------------------

bool BuildPipeline::CompilePlayer(const BuildSettings& settings)
{
    const fs::path sourceDir = settings.projectRoot / ".Build" / "Player";
    const fs::path buildDir = sourceDir / "build";

    const std::string cmakeExe = PathToUtf8(NativeScripting::ResolveCMakeExecutable({}));
    if (cmakeExe.empty())
    {
        m_Progress.errors.push_back(
            "CMake was not found, so the Player cannot compile: no PATH folder holds the cmake program, and CMake is "
            "not in its default install folder. Install CMake, or add the folder that holds the cmake program to PATH, "
            "then export again.");
        return false;
    }

    // Configure
    ProcessLaunch configure{.Executable = cmakeExe,
                            .Arguments = {"-S", PathToUtf8(sourceDir), "-B", PathToUtf8(buildDir)},
                            .CancelEndsProcessTree = kCancelEndsCMakeTree};
    if (!settings.cmakeGenerator.empty())
        configure.Arguments.insert(configure.Arguments.end(), {"-G", settings.cmakeGenerator});
    if (!settings.vcpkgToolchainFile.empty())
        configure.Arguments.push_back("-DCMAKE_TOOLCHAIN_FILE=" + PathToUtf8(settings.vcpkgToolchainFile));
    // Optional: the Player links against the SDK alone. A vcpkg tree, when one is known,
    // adds its libraries for game C++ that calls a vcpkg library the engine does not
    // export; the SDK's config carries no baked machine path, so it travels per configure.
    if (!settings.vcpkgInstalledDir.empty())
        configure.Arguments.push_back("-DGAMEENGINE_VCPKG_INSTALLED=" + PathToUtf8(settings.vcpkgInstalledDir));
    else
        Logger::Log::Info("Build: the Player links against the engine SDK only. If game C++ in the Player "
                          "calls a vcpkg library directly and the link fails, set build.vcpkgInstalledDir "
                          "in the project's .Editor/ProjectSettings.json to the engine build's "
                          "vcpkg_installed directory");
    // find_package() consults the cached GameEngine_DIR before the template's
    // PATHS hint, so a .Build/Player/build/CMakeCache.txt from a previous
    // editor keeps pinning that editor's SDK (stale libs → LNK2038 CRT
    // mismatch). Pass the current SDK explicitly — the -D overwrites the cache
    // on every configure.
    configure.Arguments.push_back("-DGameEngine_DIR=" + PathToUtf8(settings.editorSDKPath / "cmake"));
    // Multi-config generators pick the SDK lib flavor at configure time with no
    // CMAKE_BUILD_TYPE; name the config this build will actually compile so the
    // SDK config matches lib/<config> instead of defaulting to lib/Debug.
    if (!settings.buildConfiguration.empty())
        configure.Arguments.push_back("-DGAMEENGINE_BUILD_CONFIG=" + settings.buildConfiguration);

    // A record a previous configure left must not stand in for this one's.
    std::error_code removeEc;
    fs::remove(buildDir / kLinkConfigFileName, removeEc);
    Logger::Log::Info("Build: cmake configure: {}", CommandForLog(configure));
    ShellProcessResult configureResult = RunProcess(configure);
    if (configureResult.cancelled)
        return FailIfCancelled(), false;
    if (configureResult.exitCode != 0)
    {
        m_Progress.errors.push_back("cmake configure failed (exit " + std::to_string(configureResult.exitCode) + ")");
        m_Progress.errors.push_back(configureResult.output);
        Logger::Log::Error("Build: cmake configure failed:\n{}", configureResult.output);
        return false;
    }

    // The configure recorded the engine configuration the player links; refuse a package
    // whose engine runtime cannot match it before compiling anything.
    if (!ResolvePlayerEngineRuntime(settings, buildDir))
        return false;

    // Build
    const ProcessLaunch build{.Executable = cmakeExe,
                              .Arguments = {"--build", PathToUtf8(buildDir), "--config", settings.buildConfiguration},
                              .CancelEndsProcessTree = kCancelEndsCMakeTree};
    Logger::Log::Info("Build: cmake build: {}", CommandForLog(build));
    ShellProcessResult buildResult = RunProcess(build);
    if (buildResult.cancelled)
        return FailIfCancelled(), false;
    if (buildResult.exitCode != 0)
    {
        m_Progress.errors.push_back("cmake build failed (exit " + std::to_string(buildResult.exitCode) + ")");
        m_Progress.errors.push_back(buildResult.output);
        Logger::Log::Error("Build: cmake build failed:\n{}", buildResult.output);
        return false;
    }

    Logger::Log::Info("Build: Player compiled successfully");
    return true;
}

// ---------------------------------------------------------------------------
// CompileScripts
// ---------------------------------------------------------------------------

fs::path BuildPipeline::ResolveDotnetForPackaging(const fs::path& editorSdkPath, std::string& outError)
{
    // The staged SDK manifest records the build machine's dotnet; the shared
    // resolver falls back to DOTNET_ROOT, PATH, and standard install locations
    // for THIS machine (same discovery the editor's native-script builds use).
    // A missing manifest (SDK-less layouts) still gets the env/PATH scan.
    {
        NativeScripting::NativeBuildConfig cfg;
        std::string manifestErr;
        if (NativeScripting::LoadSdkManifest(editorSdkPath, cfg, manifestErr) && !cfg.DotnetExe.empty())
            return cfg.DotnetExe;
    }
    const fs::path resolved = NativeScripting::ResolveDotnetExecutable({});
    if (!resolved.empty())
        return resolved;

    outError = DescribeMissingDotnet(editorSdkPath);
    return {};
}

std::string BuildPipeline::DescribeMissingDotnet(const fs::path& editorSdkPath)
{
    return "dotnet SDK not found — the packaged game's C# scripts cannot compile. Install the .NET 10 SDK "
           "(https://dotnet.microsoft.com/download), set DOTNET_ROOT, or add 'dotnet' to PATH. Searched: "
           "the staged SDK manifest's recorded path (" +
           PathToUtf8(editorSdkPath / "nativescripting" / "manifest.txt") +
           "), DOTNET_ROOT, PATH, and the platform's common install locations.";
}

#if GE_ENABLE_SCRIPTING
// The root the generated scripts project compiles: the live script manager's when one is
// bound, otherwise the project's Assets tree, where the editor binds it.
static fs::path ProjectScriptsRoot(const BuildSettings& s)
{
    const fs::path& bound = EngineCore::GetInstance().GetScriptManager().GetScriptsDirectory();
    if (!bound.empty() && bound.is_absolute())
        return bound;
    return s.projectRoot / "Assets";
}
#endif

bool BuildPipeline::CompileScripts(const BuildSettings& s, [[maybe_unused]] const fs::path& stagingDir)
{
#if !GE_ENABLE_SCRIPTING
    // This editor has no C# scripting: no dotnet compiles the scripts and the packaged Player has
    // no host to run them. A project without C# packages as before; a project with C# is refused,
    // never shipped without its scripts.
    if (!HasAuthoredCSharpSources(s.projectRoot / "Assets"))
        return true;
    m_Progress.errors.push_back(
        "This editor was built without C# scripting (ENABLE_SCRIPTING=OFF), so it cannot package the "
        "project's C# scripts. Package from an editor built with scripting, or remove the C# scripts.");
    return false;
#else
    // The csproj refresh and a Debug package's managed build are one job of the "Script
    // compiles" channel: they read the csproj and the package assemblies a live compile
    // rewrites, so they never run beside one. Every shipping configuration publishes the
    // scripts AOT, not just the one named "Release": a RelWithDebInfo or MinSizeRel package
    // is a shipping artifact with different symbol/size trade-offs, and it would otherwise
    // ship loose managed assemblies plus a runtime dependency the Release package does not
    // have. That publish builds its own csproj under the staging tree and reads nothing a
    // live compile writes, so it runs here, on the export's own job, after the refresh.
    const bool nativeAot = IsShipOptimizedPlayerBuildConfig(s.buildConfiguration);
    const ShippedScriptSources sources = CollectShippedScriptSources(ProjectScriptsRoot(s), m_PackageRuntimeModules);
    fs::path scriptsProj;
    fs::path dotnetExe;
    std::vector<fs::path> packageAssemblies;
    bool nothingToCompile = false;
    bool ok = false;
    const bool ran = EngineCore::GetInstance().GetScriptManager().RunCompile([&]() {
        ok = PrepareScriptProject(s, sources, nativeAot, scriptsProj, dotnetExe, nothingToCompile);
        if (ok && !nothingToCompile && !nativeAot)
            ok = BuildManagedScripts(s, stagingDir, scriptsProj, dotnetExe);
        // The restore writes the Dependencies folder a live compile also writes.
        if (ok && !nothingToCompile && nativeAot)
            ok = RestoreScriptPackagesForExport(scriptsProj, packageAssemblies);
    });
    if (!ran)
    {
        m_Progress.errors.push_back("The script compile was refused: the script manager or the job system is shutting down");
        return false;
    }
    if (!ok || nothingToCompile || !nativeAot)
        return ok;
    return CompileScriptsNativeAOT(s, stagingDir, sources, packageAssemblies, dotnetExe);
#endif
}

bool BuildPipeline::RestoreScriptPackagesForExport(const fs::path& scriptsProj,
                                                   std::vector<fs::path>& outPackageAssemblies)
{
    std::string engineBinDir = PathToUtf8(ScriptingPaths::ResolveEngineManagedDirectory());
    if (!engineBinDir.empty() && engineBinDir.back() != '/')
        engineBinDir += '/';
    const fs::path dependencies = EngineCore::GetInstance().GetScriptManager().GetAssembliesDirectory() /
                                  ScriptingPaths::kScriptDependenciesFolderName;
    const ScriptPackageRestoreResult restore =
        RestoreScriptPackages(scriptsProj, dependencies, engineBinDir, /*cancelRequested=*/nullptr);
    m_Progress.warnings.insert(m_Progress.warnings.end(), restore.Warnings.begin(), restore.Warnings.end());
    if (!restore.Success)
    {
        m_Progress.errors.push_back(restore.Error);
        Logger::Log::Error("Build: {}", restore.Error);
        return false;
    }
    outPackageAssemblies = restore.StagedAssemblies;
    return true;
}

bool BuildPipeline::PrepareScriptProject(const BuildSettings& s, const ShippedScriptSources& sources, bool nativeAot,
                                         fs::path& outProject, fs::path& outDotnet, bool& outNothingToCompile)
{
    // Resolve the user script project the SAME way the ScriptManager decides
    // where to emit it (generated-project root, default the project root).
    //
    // Refresh first: the generated csproj is this path's ONLY reference carrier
    // (the editor's live compiles pass references per compile-server request),
    // so its baked package <Reference> items must match the session's current
    // package set before dotnet consumes it.
    outNothingToCompile = false;
    (void)EngineCore::GetInstance().GetScriptManager().RefreshGeneratedProject();
    fs::path scriptsProj = EngineCore::GetInstance().GetScriptManager().GeneratedProjectPath();
    if (scriptsProj.parent_path().empty() || !scriptsProj.is_absolute())
    {
        // No live scripts config bound (headless pipeline use): the engine's
        // default generated-project location inside the project root.
        scriptsProj = ScriptManager::GeneratedProjectPathFor(s.projectRoot);
    }

    std::error_code ec;
    switch (DecideScriptCompile(sources, fs::exists(scriptsProj, ec), nativeAot))
    {
    case ScriptCompileStep::Skip:
        Logger::Log::Info("Build: no C# scripts and no runtime C# package modules, skipping the script compile");
        outNothingToCompile = true;
        return true;
    case ScriptCompileStep::MissingProject:
        // Shipping a game without its C# is a build failure, never a silent skip.
        m_Progress.errors.push_back(
            "Project has C# (its scripts or a package's runtime C# module) but no script project at '" +
            PathToUtf8(scriptsProj) +
            "' - open the project in the editor so the script project is generated, then package again");
        Logger::Log::Error("Build: C# present but script project missing at '{}'", PathToUtf8(scriptsProj));
        return false;
    case ScriptCompileStep::Compile:
        break;
    }

    // The project has C# to compile past this point. Refuse here, and name the fix, when no dotnet SDK resolves:
    // the managed build and the NativeAOT publish both start dotnet, and a bare "dotnet" depends on the PATH.
    std::string dotnetErr;
    const fs::path dotnetExe = ResolveDotnetForPackaging(s.editorSDKPath, dotnetErr);
    if (dotnetExe.empty())
    {
        m_Progress.errors.push_back(dotnetErr);
        Logger::Log::Error("Build: {}", dotnetErr);
        return false;
    }
    outProject = scriptsProj;
    outDotnet = dotnetExe;
    return true;
}

bool BuildPipeline::BuildManagedScripts(const BuildSettings& s, const fs::path& stagingDir, const fs::path& scriptsProj,
                                        const fs::path& dotnetExe)
{
    // Debug: standard managed build.
    std::error_code ec;
    const fs::path managedOut = stagingDir / "Managed";
    fs::create_directories(managedOut, ec);

    // Pass the live engine bin dir so a project whose csproj bakes a stale
    // EngineBinDir (issue #333) still resolves engine references against this
    // Editor install. Trailing separator: HintPaths concatenate the property.
    std::string engineBinDir = PathToUtf8(ScriptingPaths::ResolveEngineManagedDirectory());
    if (!engineBinDir.empty() && engineBinDir.back() != '/')
        engineBinDir += '/';

    ProcessLaunch build{.Executable = PathToUtf8(dotnetExe),
                        .Arguments = {"build", PathToUtf8(scriptsProj), "--configuration", s.buildConfiguration, "-o",
                                      PathToUtf8(managedOut), "-p:EngineBinDir=" + engineBinDir}};

    // Package `defines` union, exactly what the editor's compile-server request
    // carries (P1 CollectAllPackageDefines) — the generated csproj appends
    // $(GamePackageDefines) to DefineConstants. %3B = MSBuild-escaped ';'.
    std::string packageDefines;
    for (const std::string& define : CollectAllPackageDefines(m_PackageResolution))
    {
        if (!packageDefines.empty())
            packageDefines += "%3B";
        packageDefines += define;
    }
    if (!packageDefines.empty())
        build.Arguments.push_back("-p:GamePackageDefines=" + packageDefines);

    Logger::Log::Info("Build: dotnet build: {}", CommandForLog(build));
    ShellProcessResult buildResult = RunProcess(build);
    if (buildResult.cancelled)
        return FailIfCancelled(), false;
    if (buildResult.exitCode != 0)
    {
        // The project HAS a script project; failing to compile it is a build
        // error, never a warning (the caller fails the whole build on it).
        m_Progress.errors.push_back("dotnet build failed (exit " +
                                    std::to_string(buildResult.exitCode) + "):\n" +
                                    buildResult.output);
        Logger::Log::Error("Build: dotnet build failed:\n{}", buildResult.output);
        return false;
    }

    // Editor-side artifacts must never ship in a game: the generated project
    // references GameEngine.Editor.dll (Private=false), but stale outputs or
    // MSBuild copy-local quirks have leaked editor csproj/assembly files into
    // the output before. Scrub them from the staged Managed/ set.
    static constexpr const char* kEditorArtifacts[] = {
        "GameEngine.Editor.csproj", "GameEngine.Editor.dll", "GameEngine.Editor.pdb",
        "GameEngine.Editor.deps.json", "GameEngine.Editor.xml"};
    for (const char* name : kEditorArtifacts)
    {
        std::error_code rmEc;
        if (fs::remove(managedOut / name, rmEc))
            Logger::Log::Info("Build: excluded editor artifact '{}' from staged Managed/", name);
    }

    // WriteGameConfig later points scriptAssemblyPath at this exact file; a
    // zero-exit build that staged nothing is still a broken package.
    const fs::path stagedScripts = managedOut / ScriptingPaths::kScriptsAssemblyFileName;
    if (!fs::exists(stagedScripts, ec))
    {
        m_Progress.errors.push_back("dotnet build reported success but staged no '" +
                                    PathToUtf8(stagedScripts) +
                                    "' — the packaged game would ship without its C# gameplay");
        Logger::Log::Error("Build: scripts compile staged no assembly at '{}'",
                           PathToUtf8(stagedScripts));
        return false;
    }

    Logger::Log::Info("Build: Scripts compiled successfully");
    return true;
}

bool BuildPipeline::CompileScriptsNativeAOT(const BuildSettings& s,
                                             const fs::path& stagingDir,
                                             const ShippedScriptSources& sources,
                                             const std::vector<fs::path>& packageAssemblies,
                                             const fs::path& dotnetExe)
{
    // The managed side of an AOT publish is always -c Release: the player
    // configuration selects the artifact SHAPE (AOT vs loose assemblies), and
    // every shape that ships wants the optimized managed input.
    Logger::Log::Info("Build: NativeAOT compile for user scripts (player config '{}')",
                      s.buildConfiguration);

    std::error_code ec;

    // Resolve the AOT .csproj references against the STAGED SDK (ship-safety C4):
    // a relocated or shipped editor has no engine source tree, so the generated
    // project references the SDK's staged assemblies, never repo .csproj files.
    const fs::path sdkManagedDir = s.editorSDKPath / "managed";
    const std::array<fs::path, 4> referenceDlls{
        sdkManagedDir / "GameEngine.Scripting.Runtime.dll",
        sdkManagedDir / "GameEngine.Scripting.ABI.dll",
        sdkManagedDir / "GameEngine.ECS.ABI.dll",
        sdkManagedDir / ScriptingPaths::kScriptBindingsAssemblyFileName,
    };
    const fs::path generatorDll = sdkManagedDir / "analyzers" / "EntitySystemGenerator.dll";

    for (const fs::path& dll : referenceDlls)
    {
        if (!fs::exists(dll, ec))
        {
            m_Progress.errors.push_back("SDK managed scripting assembly not staged: " + PathToUtf8(dll) +
                                        " (rebuild the Editor with scripting enabled)");
            Logger::Log::Error("Build: SDK managed scripting assembly not staged at '{}'", PathToUtf8(dll));
            return false;
        }
    }

    // Generate the AOT .csproj.
    const fs::path aotDir = stagingDir / "NativeAOT";
    fs::create_directories(aotDir, ec);
    const fs::path aotCsproj = aotDir / (std::string(kNativeAotProjectName) + ".csproj");

    {
        std::ofstream f(aotCsproj);
        if (!f.is_open())
        {
            m_Progress.errors.push_back("Failed to create AOT .csproj at " + PathToUtf8(aotCsproj));
            return false;
        }

        // The authored scripts root and the runtime C# package modules, never the
        // directory of the generated project: at the project root that would sweep
        // caches and staging outputs into the compile.
        NativeAotProjectDesc project;
        project.ScriptSources = sources.AuthoredRoot;
        project.PackageModules = sources.PackageModules;
        project.PackageDefines = CollectAllPackageDefines(m_PackageResolution);
        project.ReferenceDlls.assign(referenceDlls.begin(), referenceDlls.end());
        project.ReferenceDlls.insert(project.ReferenceDlls.end(), packageAssemblies.begin(), packageAssemblies.end());
        if (fs::exists(generatorDll, ec))
            project.GeneratorDll = generatorDll;
        f << GenerateNativeAotCsprojXml(project);
    }

    Logger::Log::Info("Build: Generated AOT .csproj at '{}'", PathToUtf8(aotCsproj));

    const fs::path publishDir = aotDir / "publish";
    // The captured MSVC environment, on Windows only: none leaves the publish this process's environment.
    std::optional<std::vector<Platform::EnvironmentEdit>> compilerEnvironment;

#if defined(_WIN32)
    // ILC's native link step needs link.exe (plus LIB/INCLUDE); an editor
    // launched outside a VS dev prompt fails the publish with "Platform linker
    // not found". NativeScripting's MsvcToolchain already captures that
    // environment once for user-DLL builds: the publish starts with its edits.
    if (auto* nativeScripts = EngineCore::GetInstance().GetNativeScriptManager())
    {
        PublishEnvironment environment = WaitForPublishEnvironment(
            nativeScripts->Toolchain(), [this] { return IsCancelled(); },
            [this] { ReportProgress(BuildProgress::Stage::CompilingScripts, m_Progress.progress, "Looking for the compiler..."); });
        if (IsCancelled())
            return FailIfCancelled(), false;
        if (!environment.Error.empty())
        {
            m_Progress.errors.push_back(environment.Error);
            Logger::Log::Error("Build: {}", environment.Error);
            return false;
        }
        compilerEnvironment = std::move(environment.Edits);
        if (!compilerEnvironment)
            Logger::Log::Warning(
                "Build: no captured MSVC environment — the NativeAOT publish "
                "needs the platform linker; it will only succeed if the editor "
                "itself runs from a VS developer prompt");
    }
#endif

    const ProcessLaunch publish = NativeAotPublishLaunch(dotnetExe, aotCsproj, publishDir, std::move(compilerEnvironment));
    Logger::Log::Info("Build: dotnet publish (NativeAOT): {}", CommandForLog(publish));

    // The wait for the compiler left its own text.
    ReportProgress(BuildProgress::Stage::CompilingScripts, m_Progress.progress, "Compiling scripts...");
    ShellProcessResult publishResult = RunProcess(publish);
    if (publishResult.cancelled)
        return FailIfCancelled(), false;
    if (publishResult.exitCode != 0)
    {
        m_Progress.errors.push_back("NativeAOT publish failed (exit " + std::to_string(publishResult.exitCode) + ")");
        m_Progress.errors.push_back(publishResult.output);
        Logger::Log::Error("Build: NativeAOT publish failed:\n{}", publishResult.output);
        return false;
    }

    // Copy the published native library to the staging directory under the
    // name the Player loads.
    const fs::path aotLib = publishDir / kNativeAotPublishedLibraryName;
    const fs::path stagedLib = stagingDir / kNativeAotScriptsLibraryName;

    if (!fs::exists(aotLib, ec))
    {
        m_Progress.errors.push_back("NativeAOT output not found: " + PathToUtf8(aotLib));
        Logger::Log::Error("Build: NativeAOT output not found at '{}'", PathToUtf8(aotLib));
        return false;
    }

#if defined(_WIN32)
    // A publish whose ge_scripts_* exports got trimmed produces a library that
    // loads fine and silently never ticks C# in the shipped game. Probe the
    // export table (no code runs under DONT_RESOLVE_DLL_REFERENCES) and fail
    // the package loudly instead.
    {
        HMODULE probe =
            ::LoadLibraryExW(aotLib.wstring().c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
        std::string missingExports;
        if (probe)
        {
            std::vector<std::string_view> missing;
            for (const char* entry : {"ge_scripts_initialize", "ge_scripts_tick_frame",
                                      "ge_scripts_tick_simulation", "ge_scripts_shutdown"})
            {
                if (!::GetProcAddress(probe, entry))
                    missing.push_back(entry);
            }
            ::FreeLibrary(probe);
            missingExports = Join(missing, ", ");
        }
        else
        {
            missingExports = "<library failed to load for export probe>";
        }
        if (!missingExports.empty())
        {
            m_Progress.errors.push_back(
                "NativeAOT publish produced no script entry points (" + missingExports +
                ") — the packaged game would boot but its C# would never run. "
                "GameEngine.Scripting.Runtime must stay listed as an "
                "UnmanagedEntryPointsAssembly in the generated AOT project.");
            Logger::Log::Error("Build: NativeAOT library at '{}' is missing exports: {}",
                               PathToUtf8(aotLib), missingExports);
            return false;
        }
    }
#endif

    fs::copy_file(aotLib, stagedLib, fs::copy_options::overwrite_existing, ec);
    if (ec)
    {
        m_Progress.errors.push_back("Failed to copy NativeAOT library: " + ec.message());
        return false;
    }

    // The world pass reach reads the C# code that ships before the scratch below goes. The editor's own compile
    // can be older than these sources, so it does not stand in.
    ScriptAssemblyPlaces places{.NativeAotProjectDir = aotDir};
    for (const PackageCodeModule& module : sources.PackageModules)
        if (module.RootDir.empty())
            places.PrebuiltPackageAssemblies.push_back(module.PrebuiltDir / PathFromUtf8(module.AssemblyName + ".dll"));
    NativeAotScriptReach& reach = m_NativeAotScriptReach.emplace();
    if (AddReachComponentsOfScripts(ManagedScriptAssemblies(places), reach.Components, reach.Unread))
        AddReachComponentsOfLinkedAssemblies(packageAssemblies, reach.Components, reach.Unread);

    // The AOT scratch (generated csproj, obj/bin, unstripped publish output)
    // lives inside the staging dir for cancellation/cleanup reasons — but the
    // staging dir SHIPS on success, and games were shipping megabytes of
    // compile litter. The staged library above is the only artifact the game
    // needs; drop the scratch now (kept on failure paths for diagnostics).
    std::error_code scratchEc;
    fs::remove_all(aotDir, scratchEc);
    if (scratchEc)
        m_Progress.warnings.push_back("Could not remove NativeAOT scratch from the staged game: " +
                                      scratchEc.message());

    Logger::Log::Info("Build: NativeAOT scripts compiled -> '{}'", PathToUtf8(stagedLib));
    return true;
}

// ---------------------------------------------------------------------------
// Package staging (P2)
// ---------------------------------------------------------------------------

bool BuildPipeline::RunPackageAssetStep(BuildContext& ctx)
{
    // The scenes' dependency walk already staged the package assets they reach,
    // under Packages/<alias>/Assets/. Each enabled package adds what the walk
    // cannot see: its Shaders/ folder (shaders a material names by path) and the
    // runtimeAssets its code loads for the components the built scenes use.
    auto& am = EngineCore::GetInstance().GetAssetManager();
    AssetCollector collector(am);
    collector.SetShipRules(m_ShipRules);
    const std::unordered_set<std::string> usedComponents = AssetCollector::CollectComponentNames(ctx.manifest);
    for (const ResolvedPackage& package : m_PackageResolution.MountOrder)
    {
        for (const std::string& unmatched : collector.CollectPackageRuntimeAssets(package, usedComponents, ctx.manifest))
            m_Progress.warnings.push_back("package '" + package.Manifest.Name + "' lists runtimeAssets '" +
                                          unmatched + "', which matches no asset in the package; fix the path "
                                          "in its package.json");
    }
    // The scene collection gave its own walk warnings already; a file both collectors reach gives one line.
    for (const std::string& warning : collector.WalkWarnings())
    {
        if (std::find(m_Progress.warnings.begin(), m_Progress.warnings.end(), warning) == m_Progress.warnings.end())
            m_Progress.warnings.push_back(warning);
    }
    // The walk leaves out a Never asset that a package asset uses. The export fails and names the chain.
    const std::vector<std::string>& shipErrors = collector.ShipErrors();
    if (!shipErrors.empty())
    {
        m_Progress.errors.insert(m_Progress.errors.end(), shipErrors.begin(), shipErrors.end());
        return false;
    }

    // Loud validation over the final asset set (theme: never silently). Errors
    // land in m_Progress.errors and fail the build before any copy happens —
    // and, running at PreAssetCopy, before the native module checks of steps
    // 11b/11c, so a mid-session disable is attributed here first.
    return ValidatePackagedBuild(ctx.manifest, m_PackageResolution, m_PackageRuntimeModules,
                                 m_SessionMountedPackageAliases, m_Progress.errors,
                                 m_Progress.warnings);
}

namespace
{

// 'EZTree', 'Water' for messages.
std::string QuoteModuleNames(const std::vector<std::string>& moduleNames)
{
    std::vector<std::string> quoted;
    quoted.reserve(moduleNames.size());
    for (const std::string& name : moduleNames)
        quoted.push_back("'" + name + "'");
    return Join(quoted, ", ");
}

// "Waiting for native module 'EZTree' to finish building..." for the progress line.
// No names: a build is requested but has not started yet.
std::string DescribeNativeModuleWait(const std::vector<std::string>& moduleNames)
{
    if (moduleNames.empty())
        return "Waiting for the requested native module build to start...";
    return (moduleNames.size() == 1 ? "Waiting for native module " : "Waiting for native modules ") +
           QuoteModuleNames(moduleNames) + " to finish building...";
}

} // namespace

bool BuildPipeline::WaitForNativeModuleBuilds()
{
    using Outcome = NativeScripting::NativeScriptManager::ModuleBuildWaitOutcome;
    if (!m_NativeModuleBuilds)
        return true;

    const NativeScripting::NativeScriptManager::ModuleBuildWaitResult wait = m_NativeModuleBuilds->WaitForModuleBuilds(
        [this] { return IsCancelled(); },
        [this](const std::vector<std::string>& moduleNames) {
            ReportProgress(BuildProgress::Stage::PreparingProject, 0.0f, DescribeNativeModuleWait(moduleNames));
        });
    switch (wait.Outcome)
    {
    case Outcome::Settled:
        if (wait.FailedModules.empty())
            return true;
        m_Progress.errors.push_back(
            "native module " + QuoteModuleNames(wait.FailedModules) +
            " failed its latest build in the editor, so the export would ship an older build of it; fix the "
            "compile errors shown in the Log and export again");
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Native module build failed");
        return false;
    case Outcome::DeferredByPlayMode:
        m_Progress.errors.push_back(
            wait.DeferredModules.empty()
                ? "Exit play mode before you export: native module sources changed during play mode and rebuild "
                  "only when play mode exits"
                : "Exit play mode before you export: native module " + QuoteModuleNames(wait.DeferredModules) +
                      " finished building during play mode and loads only when play mode exits");
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Exit play mode to export");
        return false;
    case Outcome::Cancelled:
        FailIfCancelled();
        return false;
    case Outcome::ShutDown:
        m_Progress.errors.push_back("the editor stopped its native module builds before they finished, so "
                                    "their modules cannot be packaged; reopen the project and build again");
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Native module builds stopped before they finished");
        return false;
    case Outcome::CalledFromTickThread:
        m_Progress.errors.push_back("the export ran on the editor's main thread, where it cannot wait for native "
                                    "module builds; start it from the Build panel");
        ReportProgress(BuildProgress::Stage::Failed, 0.0f, "Export started on the wrong thread");
        return false;
    }
    return false;
}

const EditorOnlyComponentNames* BuildPipeline::TakeEditorOnlyComponents(std::string& outError)
{
    if (!m_NativeModuleBuilds || m_NativeModuleBuilds->AppliedBuildCount() == m_BuildsOfEditorOnlyComponents)
        return &m_EditorOnlyComponents;
    const auto readNames = [this]
    {
        m_EditorOnlyComponents = EditorOnlyComponentNames::OfRegisteredComponents();
        m_BuildsOfEditorOnlyComponents = m_NativeModuleBuilds->AppliedBuildCount();
    };
    if (m_NativeModuleBuilds->RunInTick(readNames, [this] { return IsCancelled(); }))
        return &m_EditorOnlyComponents;
    outError = IsCancelled() ? "The export was canceled"
                             : "The editor closed the project before the export read the components of its modules. "
                               "Open the project and export again";
    return nullptr;
}

bool BuildPipeline::StagePackageCode(const fs::path& contentRoot, const BuildSettings& s)
{
    // Native runtime modules: per-package generalization of the 11b project
    // module staging — same relative record.
    if (!StagePackageNativeModules(
            contentRoot, m_PackageResolution, m_PackageRuntimeModules,
            [&s](const PackageCodeModule& module) { return NeedsOfNativeModule(s, module.Defines); },
            m_Progress.errors, PlayerBuildConfigIncludesDebugSymbols(s.buildConfiguration)))
        return false;

    bool hasRuntimeCSharp = false;
    for (const PackageCodeModule& module : m_PackageRuntimeModules)
    {
        if (module.Lang == PackageModuleRecord::ModuleLang::CSharp &&
            module.Kind == PackageModuleRecord::ModuleKind::Runtime)
            hasRuntimeCSharp = true;
    }
    if (!hasRuntimeCSharp)
        return true;

    // Managed C# runtime assemblies stage next to the project's compiled scripts
    // (the script domain loads Packages/*.dll beside GameEngine.Scripts.dll).
    // AOT builds compile package sources into the AOT csproj instead
    // (CompileScriptsNativeAOT), so there is nothing to stage here — this test
    // must stay the same predicate CompileScripts routes on, or a shipping
    // package either double-stages its C# or loses it entirely.
    std::error_code ec;
    const bool aotBuild = IsShipOptimizedPlayerBuildConfig(s.buildConfiguration);
    const fs::path managedOut = contentRoot / "Managed";
    if (aotBuild)
        return true;
    if (!fs::is_directory(managedOut, ec))
    {
        // No project scripts were compiled, so no script domain exists to load
        // package assemblies into (they anchor on GameEngine.Scripts.dll).
        m_Progress.warnings.push_back(
            "Enabled packages have C# runtime modules but the project has no scripts — "
            "package C# will not run in this game (add a project script to bootstrap the "
            "script domain)");
        return true;
    }

    const fs::path assembliesPackagesDir =
        EngineCore::GetInstance().GetScriptManager().PackageAssembliesDirectory(
            /*editorKind=*/false);
    return StagePackageManagedAssemblies(assembliesPackagesDir, managedOut,
                                         m_PackageRuntimeModules, m_Progress.errors,
                                         PlayerBuildConfigIncludesDebugSymbols(s.buildConfiguration));
}

// ---------------------------------------------------------------------------
// CopyAssets
// ---------------------------------------------------------------------------

bool BuildPipeline::CopyAssets(const fs::path& stagingDir, const AssetManifest& manifest)
{
    std::error_code ec;
    int copied = 0;
    // The game loads each file of the manifest, so a file that does not copy stops the export after the others.
    const size_t errorsBefore = m_Progress.errors.size();

    for (const auto& entry : manifest.entries)
    {
        if (FailIfCancelled())
            return false;

        if (entry.sourcePath.empty())
            continue;

        // sourcePath may be relative to asset root or absolute.
        fs::path src = entry.sourcePath;
        if (src.is_relative())
        {
            const auto& assetRoot = EngineCore::GetInstance().GetResolvedAssetRoot();
            src = assetRoot / src;
        }

        if (!fs::exists(src, ec))
        {
            m_Progress.errors.push_back(AssetCollector::DescribeUnreadable(src, {}));
            continue;
        }

        const fs::path dst = stagingDir / entry.outputPath;
        fs::create_directories(dst.parent_path(), ec);
        fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        if (ec)
        {
            m_Progress.errors.push_back("The export could not copy " + PathToUtf8(src) + " to " + PathToUtf8(dst) +
                                        ": " + ec.message() + ". Close the program that locks either file, then "
                                        "export again.");
        }
        else
        {
            ++copied;
        }
    }

    Logger::Log::Info("Build: Copied {} assets", copied);
    return m_Progress.errors.size() == errorsBefore;
}

// ---------------------------------------------------------------------------
// CopyEngineShaders
// ---------------------------------------------------------------------------

bool BuildPipeline::CopyEngineShaders(const fs::path& stagingDir)
{
    // Engine shaders are not GUID-tracked. Copy the entire Shaders directory the build staged
    // with the Editor executable that is running this build.
    const fs::path shaderSrc = ApplicationPaths::GetInstallAssetsRoot() / "Shaders";
    if (!fs::is_directory(shaderSrc))
    {
        m_Progress.errors.push_back("The editor's installation has no engine shaders at " + PathToUtf8(shaderSrc) +
                                    ", so the exported game cannot draw. Repair the installation, then export again.");
        return false;
    }

    // Shaders go into Assets/Shaders/ to match the Player's asset root layout.
    const fs::path dst = stagingDir / "Assets" / "Shaders";
    if (!CopyDirectoryRecursive(shaderSrc, dst, [this]() { return m_CancelRequested.load(); }))
        return FailIfCancelled(), false;
    Logger::Log::Info("Build: Copied engine shaders from '{}'", PathToUtf8(shaderSrc));
    return true;
}

// ---------------------------------------------------------------------------
// CookMaterialVariants
// ---------------------------------------------------------------------------

namespace
{
// The last lines of a child's output, for an error that names the failure without the whole log.
std::string OutputTail(const std::string& output, std::size_t lineCount)
{
    std::size_t start = output.size();
    for (std::size_t lines = 0; start > 0 && lines <= lineCount;)
    {
        --start;
        if (output[start] == '\n')
            ++lines;
    }
    return output.substr(start);
}

// The cook's summary lines ("MaterialVariantCook: ..."), how many variants it cooked and reused, in the
// export log.
void LogCookSummary(const std::string& output)
{
    constexpr std::string_view kSummary = "MaterialVariantCook: ";
    std::size_t lineStart = 0;
    while (lineStart < output.size())
    {
        std::size_t lineEnd = output.find_first_of("\r\n", lineStart);
        if (lineEnd == std::string::npos)
            lineEnd = output.size();
        const std::string_view line = std::string_view(output).substr(lineStart, lineEnd - lineStart);
        if (line.starts_with(kSummary))
            Logger::Log::Info("Build: {}", line);
        lineStart = lineEnd + 1;
    }
}

} // namespace

DesktopMaterialCookInputs BuildPipeline::MakeMaterialCookInputs(const fs::path& contentRoot,
                                                                const BuildSettings& s) const
{
    std::vector<MaterialCookScanRoot> packageRoots;
    for (const ResolvedPackage& package : m_PackageResolution.MountOrder)
    {
        // A package without an assets folder (code only) has no materials to cook.
        if (!package.AssetsDir.empty() && fs::is_directory(package.AssetsDir))
            packageRoots.push_back({package.AssetsDir, package.Alias});
    }
    // The cook composes the project assets and the engine shader tree this export staged, so its keys
    // are the ones the packaged runtime computes.
    DesktopMaterialCookInputs inputs = ExportMaterialCookInputs(contentRoot, s.projectRoot, packageRoots);
    // A program the editor already compiled is the same program under the same key, so the cook copies it.
    const fs::path editorCache = ShaderProgramAsset::GetShaderCacheRoots().Writable;
    if (!editorCache.empty() && fs::is_directory(editorCache) && editorCache != inputs.Cache)
        inputs.ReuseCache = editorCache;
    return inputs;
}

// Adds to `module` the module file that the native build record in `root` names; a relative path is against `root`.
// False without a record.
static bool AddRecordedNativeModule(const fs::path& root, ExportNativeModule& module)
{
    fs::path buildDir;
    const std::optional<NativeScripting::BuildCacheRecord> record =
        NativeScripting::FindNativeModuleBuildRecord(root, NativeScripting::EngineBuildConfiguration(), buildDir);
    if (!record)
        return false;
    if (const std::optional<fs::path> binary = PathFromUtf8IfValid(record->DllPath))
        module.Binaries.push_back(binary->is_relative() ? root / *binary : *binary);
    else
        module.RecordPathUnreadable = true;
    return true;
}

ExportScriptFiles BuildPipeline::ExportScriptFilesOf(const BuildSettings& s) const
{
    ExportScriptCode code{.PlayerSources = s.userCppSources};
    if (ExportNativeModule project{.Name = PathToUtf8(s.projectRoot)}; AddRecordedNativeModule(s.projectRoot, project))
        code.NativeModules.push_back(std::move(project));
    std::vector<std::string> packageAssemblyNames;
    for (const PackageCodeModule& module : m_PackageRuntimeModules)
    {
        if (module.Kind != PackageModuleRecord::ModuleKind::Runtime)
            continue;
        if (module.Lang == PackageModuleRecord::ModuleLang::CSharp)
        {
            packageAssemblyNames.push_back(module.AssemblyName);
            continue;
        }
        // Step 11c ships the prebuilt module or the editor-built one, so both are read.
        ExportNativeModule native{.Name = module.AssemblyName};
        if (const ShippedModuleNeeds needs = NeedsOfNativeModule(s, module.Defines);
            needs.Engine && !module.PrebuiltDir.empty())
        {
            const NativeScripting::PrebuiltModuleLookup prebuilt = NativeScripting::FindPrebuiltModule(
                module.PrebuiltDir, *needs.Engine, module.AssemblyName, &needs.PackageDefinitions);
            if (!prebuilt.Dll.empty())
                native.Binaries.push_back(prebuilt.Dll);
        }
        AddRecordedNativeModule(module.CacheDir, native);
        code.NativeModules.push_back(std::move(native));
    }
    // A shipping export read its NativeAOT publish's C# before it removed it (CompileScriptsNativeAOT).
    if (!IsShipOptimizedPlayerBuildConfig(s.buildConfiguration))
        code.Managed = ScriptAssemblyPlaces{
            .HasProjectScripts = HasAuthoredCSharpSources(s.projectRoot / "Assets"),
            .ProjectAssemblyDir = ExportStagingFolder(s.outputDirectory) / "Managed",
            .PackageAssemblyNames = std::move(packageAssemblyNames),
            .PackageAssembliesDir =
                EngineCore::GetInstance().GetScriptManager().PackageAssembliesDirectory(/*editorKind=*/false)};
    return ExportScriptFilesToRead(code);
}

fs::path BuildPipeline::WriteExportWorldPassReach(const BuildSettings& s, const AssetManifest& manifest)
{
    if (s.renderPipelinePath.empty())
        return {};
    std::unordered_set<std::string> components = AssetCollector::CollectComponentNames(manifest);
    const NativeAotScriptReach publish = m_NativeAotScriptReach.value_or(NativeAotScriptReach{});
    if (std::string warning =
            AddExportScriptReach(ExportScriptFilesOf(s), publish.Components, publish.Unread, components);
        !warning.empty())
        m_Progress.warnings.push_back(std::move(warning));
    const fs::path graph =
        EngineCore::GetInstance().GetAssetManager().ResolveAssetPath(PathFromUtf8(s.renderPipelinePath));
    const std::vector<Rendering::WorldPassViewReach> reaches =
        ReadWorldPassViewReach(ParserExtraction::ReadFileBody(graph), components);
    if (reaches.empty())
    {
        m_Progress.warnings.push_back("Some materials can compile their shaders while the game runs: the export "
                                      "found no enabled world render pass in '" +
                                      PathToUtf8(graph) +
                                      "'. Open that render pipeline in the editor, check that it loads and holds an "
                                      "enabled WorldRender pass, then export again.");
        return {};
    }
    const fs::path file = s.projectRoot / ".Build" / "world-pass-reach.txt";
    std::string error;
    if (!WriteWorldPassViewReach(file, reaches, error))
    {
        m_Progress.warnings.push_back(error);
        return {};
    }
    return file;
}

namespace
{
// The asset a scene reference names, resolved as the scene load resolves it: the GUID when the registry knows it,
// else the path. The result is the GUID that the asset's manifest entry has.
GUID ResolveSceneReference(const AssetRegistry& registry, const SceneAssetParser::AssetReferenceText& reference)
{
    if (!reference.Guid.empty())
    {
        const GUID guid(reference.Guid.c_str());
        AssetMetadata metadata;
        if (registry.TryGetAssetMetadata(guid, metadata))
            return registry.ResolveGuid(guid);
    }
    if (reference.Path.empty())
        return GUID::Null();
    return registry.ResolveGuid(registry.ResolvePathTarget(ParserExtraction::NormalizeAuthoredPath(reference.Path)));
}

// A MeshRenderer that draws its own material on a submesh of a model.
struct OwnMaterialRecord
{
    uint32 MeshId = 0;
    std::string MeshName;
    uint64 MeshNameHash = 0;
    GUID Material;
};

// Names the shipped materials as the material cook names them, and reads whether each ignores vertex colour.
// Each material asset is read once.
struct ShippedMaterialNamer
{
    const fs::path& ContentRoot;
    Rendering::MaterialBuildContext CookRoots;
    FlatMap<GUID, const AssetManifestEntry*> Entries;
    FlatMap<GUID, std::optional<MeshLayoutMaterial>> Named;
    std::vector<std::string> Warnings;
    // One converted document for each set of the shipped embedded materials, by the cook's name for it.
    std::vector<std::string> ImportedNames;
    std::vector<MaterialDocument> ImportedSets;
};

// `guid` as the cook names it: empty when it is no shipped material file the cook reads. A material the cook scans
// in the staged content has its staged path; one of a package, its package's path.
std::optional<MeshLayoutMaterial> NameShippedMaterial(ShippedMaterialNamer& namer, const GUID& guid)
{
    if (const std::optional<MeshLayoutMaterial>* named = namer.Named.Find(guid))
        return *named;
    std::optional<MeshLayoutMaterial> result;
    const AssetManifestEntry* const* entry = namer.Entries.Find(guid);
    if (entry && (*entry)->type == AssetType::Material)
    {
        MaterialAsset material(guid, (*entry)->sourcePath);
        std::string key = Rendering::MaterialSourceIdentityKey(namer.ContentRoot / (*entry)->outputPath, namer.CookRoots);
        if (key.empty())
            key = Rendering::MaterialSourceIdentityKey((*entry)->sourcePath, namer.CookRoots);
        if (!key.empty() && material.Load())
            result = MeshLayoutMaterial{std::move(key), material.GetDocument().ignoreVertexColor};
        else
            namer.Warnings.push_back("Mesh layout walk: " +
                                     std::string(key.empty() ? "no cook root holds " : "failed to load ") +
                                     PathToUtf8((*entry)->sourcePath) +
                                     "; its programs on extra mesh layouts can compile while the game runs.");
    }
    namer.Named.InsertOrAssign(guid, result);
    return result;
}

// The material slot `slotIndex` of `model` draws: an embedded one by the cook's target for its set, which `namer` keeps.
std::optional<MeshLayoutMaterial> NameSlotMaterial(ShippedMaterialNamer& namer, const GUID& modelGuid,
                                                   const ModelAsset& model, const std::vector<GUID>& slots,
                                                   uint32 slotIndex)
{
    if (slotIndex >= slots.size())
        return std::nullopt;
    if (slots[slotIndex] != Engine::Renderer::ModelMaterialBridge::DeriveMaterialGuid(modelGuid, slotIndex))
        return NameShippedMaterial(namer, slots[slotIndex]);
    const MaterialDocument document =
        Engine::Renderer::ModelMaterialBridge::Convert(modelGuid, slotIndex, model.GetMaterials()[slotIndex]).document;
    std::string name = ImportedMeshMaterialName(document);
    if (std::ranges::find(namer.ImportedNames, name) == namer.ImportedNames.end())
    {
        namer.ImportedNames.push_back(name);
        namer.ImportedSets.push_back(document);
    }
    return MeshLayoutMaterial{std::move(name), document.ignoreVertexColor};
}

// The layout of the GPU entry the registry makes for `mesh`: None when it makes none.
Rendering::VertexAttributeFlags RegisteredMeshLayout(const Mesh& mesh)
{
    return Rendering::MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh));
}

// The number of distinct values `select` gives over `pairs`.
template <typename Select>
size_t CountDistinct(const std::vector<MeshLayoutPair>& pairs, Select select)
{
    std::vector<decltype(select(pairs.front()))> values;
    for (const MeshLayoutPair& pair : pairs)
        values.push_back(select(pair));
    std::ranges::sort(values);
    return static_cast<size_t>(std::unique(values.begin(), values.end()) - values.begin());
}
} // namespace

fs::path BuildPipeline::WriteExportMeshLayouts(const BuildSettings& s, const AssetManifest& manifest,
                                               const ShipRules& shipRules, const DesktopMaterialCookInputs& inputs,
                                               fs::path& importedMaterials)
{
    const auto start = std::chrono::steady_clock::now();
    const AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    const fs::path assetRoot = EngineCore::GetInstance().GetResolvedAssetRoot();
    const fs::path contentRoot = inputs.ProjectAssets.parent_path();
    ShippedMaterialNamer namer{contentRoot, {}, {}, {}, {}, {}, {}};
    // The cook's own roots: the staged assets as the project, then each package it scans.
    namer.CookRoots.AssetSourceRoots = MaterialCookAssetSourceRoots(inputs.ProjectAssets, inputs.ScanRoots);
    for (const AssetManifestEntry& entry : manifest.entries)
        namer.Entries.InsertOrAssign(entry.guid, &entry);

    // The shipped scenes' and prefabs' own materials, by model. An override that names a material but not its
    // model can draw it on any shipped mesh, so that material takes the union. A primitive draws a layout of
    // kPrewarmMeshLayouts (PrimitiveGenerator gives position, normal, UV0 and tangents): its material needs no pair.
    FlatMap<GUID, std::vector<OwnMaterialRecord>> ownMaterials;
    std::vector<GUID> overrideMaterials;
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        if (entry.type != AssetType::Scene && entry.type != AssetType::Prefab)
            continue;
        for (const SceneAssetParser::MeshRendererRecord& record :
             SceneAssetParser::ReadMeshRendererRecords(ParserExtraction::ReadFileBody(entry.sourcePath)))
        {
            const GUID material = ResolveSceneReference(registry, record.Material);
            if (material.IsNull())
                continue;
            const GUID model = ResolveSceneReference(registry, record.Model);
            if (model.IsNull() && record.Primitive.empty())
                overrideMaterials.push_back(material);
            else if (!model.IsNull())
                ownMaterials.GetOrInsert(model).push_back(
                    {record.MeshId, record.MeshName, record.MeshNameHash, material});
        }
    }

    // Each shipped model, loaded once: every submesh with its slot material and with each record's own material.
    std::vector<ShippedMeshDraw> draws;
    uint32 modelsLoaded = 0;
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        if (entry.type != AssetType::Model || entry.sourcePath.empty())
            continue;
        const fs::path source = entry.sourcePath.is_relative() ? assetRoot / entry.sourcePath : entry.sourcePath;
        ModelAsset model(entry.guid, source);
        if (!model.Load())
        {
            m_Progress.warnings.push_back("Mesh layout walk: failed to load " + PathToUtf8(source) +
                                          "; its materials can compile their shaders while the game runs.");
            continue;
        }
        ++modelsLoaded;
        m_ShippedMeshBounds.InsertOrAssign(entry.guid, EncodeMeshBounds(MeshBoundsOf(model)));
        std::vector<GUID> slots = Engine::Renderer::ResolveModelSlotMaterials(entry.guid, model);
        for (GUID& slot : slots)
            slot = registry.ResolveGuid(slot);
        for (uint32 meshIndex = 0; meshIndex < model.GetMeshCount(); ++meshIndex)
        {
            const Mesh& mesh = model.GetMesh(meshIndex);
            if (const std::optional<MeshLayoutMaterial> slot =
                    NameSlotMaterial(namer, entry.guid, model, slots, mesh.MaterialIndex))
                draws.push_back({*slot, RegisteredMeshLayout(mesh)});
        }
        const std::vector<OwnMaterialRecord>* records = ownMaterials.Find(entry.guid);
        if (!records)
            continue;
        for (const OwnMaterialRecord& record : *records)
        {
            Components::MeshRenderer renderer{};
            renderer.meshId = record.MeshId;
            renderer.MeshNameId =
                record.MeshName.empty() ? record.MeshNameHash : Components::HashMeshName(record.MeshName);
            const uint32 meshIndex = Engine::Renderer::ResolveSubmeshIndex(entry.guid, model, renderer);
            const std::optional<MeshLayoutMaterial> material = NameShippedMaterial(namer, record.Material);
            if (material && meshIndex < model.GetMeshCount())
                draws.push_back({*material, RegisteredMeshLayout(model.GetMesh(meshIndex))});
        }
    }

    std::vector<MeshLayoutMaterial> unionMaterials;
    size_t alwaysShipped = 0;
    const size_t drawnPairs = ShippedMeshLayoutPairs(draws, {}).size();
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        std::string relative;
        if (entry.type != AssetType::Material ||
            !(entry.sourceAlias.empty() || entry.sourceAlias == kAssetSourceAliasProject) ||
            !AssetPaths::TryMakeCanonicalRelativePath(assetRoot, entry.sourcePath, relative) ||
            shipRules.Resolve(relative).Rule != ShipRule::Always)
            continue;
        if (const std::optional<MeshLayoutMaterial> material = NameShippedMaterial(namer, entry.guid))
        {
            unionMaterials.push_back(*material);
            ++alwaysShipped;
        }
    }
    for (const GUID& guid : overrideMaterials)
    {
        if (const std::optional<MeshLayoutMaterial> material = NameShippedMaterial(namer, guid))
            unionMaterials.push_back(*material);
    }

    const std::vector<MeshLayoutPair> pairs = ShippedMeshLayoutPairs(draws, unionMaterials);
    std::vector<std::string> unionNames;
    for (const MeshLayoutMaterial& material : unionMaterials)
        unionNames.push_back(material.Material);
    std::ranges::sort(unionNames);
    const auto distinctUnion = std::ranges::unique(unionNames);
    unionNames.erase(distinctUnion.begin(), distinctUnion.end());
    for (std::string& warning : namer.Warnings)
        m_Progress.warnings.push_back(std::move(warning));
    std::string importedError;
    importedMaterials =
        WriteImportedMaterialTargets(s.projectRoot / ".Build" / "imported-materials", namer.ImportedSets, importedError);
    if (!importedError.empty())
        m_Progress.warnings.push_back(std::move(importedError));
    Logger::Log::Info("Build: Mesh layouts: {} pairs on {} layouts for {} materials; the union of {} materials "
                      "({} always-ship, the rest of prefab overrides without their model) on {} layouts adds {} "
                      "pairs; {} models loaded in {:.2f} s",
                      pairs.size(), CountDistinct(pairs, [](const MeshLayoutPair& pair) { return pair.Layout; }),
                      CountDistinct(pairs, [](const MeshLayoutPair& pair) { return pair.Material; }),
                      unionNames.size(), alwaysShipped, ShippedExtraMeshLayouts(draws).size(),
                      pairs.size() - drawnPairs, modelsLoaded,
                      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());

    const fs::path file = s.projectRoot / ".Build" / "mesh-layouts.txt";
    std::error_code ec;
    if (pairs.empty())
    {
        fs::remove(file, ec);
        return {};
    }
    std::string error;
    if (!WriteMeshLayoutPairs(file, pairs, error))
    {
        m_Progress.warnings.push_back(error);
        return {};
    }
    return file;
}

fs::path BuildPipeline::WriteExportCookTextures(const BuildSettings& s, const fs::path& contentRoot,
                                                const AssetManifest& manifest)
{
    std::vector<MaterialCookTexture> textures;
    for (const AssetManifestEntry& entry : manifest.entries)
        if (entry.type == AssetType::Texture)
            textures.push_back({std::string(entry.guid.ToString()), contentRoot / entry.outputPath});
    const fs::path file = s.projectRoot / ".Build" / "material-cook-textures.txt";
    std::string error;
    if (WriteMaterialCookTextures(file, textures, error))
        return file;
    m_Progress.warnings.push_back(error);
    return {};
}

bool BuildPipeline::CookMaterialVariants(const fs::path& contentRoot, const BuildSettings& s,
                                         const AssetManifest& manifest, DesktopMaterialCookInputs inputs)
{
    const fs::path tool = FindMaterialVariantCook();
    if (tool.empty())
    {
        m_Progress.errors.push_back(
            "MaterialVariantCook is missing from the Tools folder beside this Editor's Apps folder; the Editor "
            "build stages it there. Build the Editor target again, then export.");
        return false;
    }
    if (!fs::is_directory(inputs.EngineShaders))
    {
        m_Progress.warnings.push_back("Material variant cook skipped: the export staged no engine shaders.");
        return true;
    }
    inputs.WorldPassReach = WriteExportWorldPassReach(s, manifest);
    inputs.Textures = WriteExportCookTextures(s, contentRoot, manifest);

    const ProcessLaunch launch{.Executable = PathToUtf8(tool), .Arguments = DesktopMaterialCookArguments(inputs)};
    Logger::Log::Info("Build: material variant cook: {}", CommandForLog(launch));
    RemoveMaterialCookOutputs(inputs.Cache);
    const ShellProcessResult result = RunProcess(launch);
    if (result.cancelled)
        return FailIfCancelled(), false;
    // A material that does not cook is reported, not fatal: the game compiles it on first use and
    // shows the same compile error the editor does. Everything that cooked still ships.
    const MaterialCookOutcome cook =
        ReadMaterialCookOutcome(inputs.Cache, result.exitCode, OutputTail(result.output, 25));
    if (!cook.Error.empty())
    {
        m_Progress.errors.push_back(cook.Error);
        return false;
    }
    if (!cook.Warning.empty())
        m_Progress.warnings.push_back(cook.Warning);
    LogCookSummary(result.output);
    if (!cook.Record)
        return true;

    const std::vector<fs::path>& packages = cook.Record->Packages;
    std::string error;
    if (!StageCookedShaderPackages(packages, inputs.Cache, contentRoot / ".Cache" / "Shaders", error))
    {
        m_Progress.errors.push_back(error);
        return false;
    }
    Logger::Log::Info("Build: staged {} cooked shader package(s) into '{}'", packages.size(),
                      PathToUtf8(contentRoot / ".Cache" / "Shaders"));
    return true;
}

// ---------------------------------------------------------------------------
// CompileMetalLibraries
// ---------------------------------------------------------------------------

#if defined(__APPLE__)
namespace
{
// One command that compiles every job, as many at a time as the machine has cores. The job list holds
// the source and library paths NUL-separated, so a path with spaces stays one argument.
std::string MetalCompileCommand(const fs::path& jobList, std::span<const std::string> flags)
{
    std::string flagList;
    for (const std::string& flag : flags)
        flagList += flag + " ";
    return "xargs -0 -n 2 -P " + std::to_string(std::max(1u, std::thread::hardware_concurrency())) +
           " sh -c 'xcrun -sdk macosx metal -c " + flagList + "\"$0\" -o \"$1.air\" && xcrun -sdk macosx metallib " +
           "\"$1.air\" -o \"$1\"' < " + ShellQuote(jobList) + " 2>&1";
}
} // namespace
#endif

bool BuildPipeline::CompileMetalLibraries([[maybe_unused]] const fs::path& contentRoot,
                                          [[maybe_unused]] const BuildSettings& s)
{
#if defined(__APPLE__)
    // A Mac game loads the stages that development runs recorded from libraries compiled here, instead
    // of compiling their MSL at run time. Without a record or the toolchain it compiles them at run time.
    if (!IsMacBundleTarget(s))
        return true;
    const fs::path record = Rendering::ShaderStageRecordFile(s.projectRoot);
    if (!fs::is_regular_file(record))
    {
        Logger::Log::Info("Build: no Metal libraries: a development run of the game records its shader stages to '{}'",
                          PathToUtf8(record));
        return true;
    }
    bool checkCancelled = false;
    const bool toolchainInstalled =
        IsExportRequirementInstalled(MetalToolchainRequirement(), [&](const std::string& command) {
            const ShellProcessResult result = RunShellCommand(command + " 2>&1", nullptr);
            checkCancelled |= result.cancelled;
            return result.exitCode;
        });
    if (checkCancelled)
        return FailIfCancelled(), false;
    if (!toolchainInstalled)
    {
        const std::string message = "Metal libraries skipped: " + DescribeMissingExportRequirement(MetalToolchainRequirement());
        Logger::Log::Warning("Build: {}", message);
        m_Progress.warnings.push_back(message);
        return true;
    }

    ReportProgress(BuildProgress::Stage::CopyingAssets, 0.65f, "Compiling the Metal shader libraries...");
    const auto start = std::chrono::steady_clock::now();
    const fs::path bundleCache = contentRoot / ".Cache" / "Shaders";
    // A recorded stage's SPIR-V is in a package or a .spv file under the shader folders the cook reads or
    // writes, or in the project's own cache.
    std::vector<fs::path> packageRoots = DesktopShaderPackageRoots(MakeMaterialCookInputs(contentRoot, s));
    if (const fs::path projectCache = s.projectRoot / ".Cache" / "Shaders";
        std::ranges::find(packageRoots, projectCache) == packageRoots.end())
        packageRoots.push_back(projectCache);
    const fs::path workDir = s.projectRoot / ".Build" / "MetalLibraries";
    bool cancelled = false;
    const Rendering::MetalLibraryBake bake = Rendering::BakeMetalLibraries(
        record, packageRoots, workDir,
        [&](std::span<const Rendering::MetalLibraryCompileJob> jobs, std::span<const std::string> flags) {
            cancelled = !RunMetalCompileJobs(jobs, flags, workDir / "jobs.txt");
        });
    if (cancelled)
        return FailIfCancelled(), false;
    if (!bake.Archive.empty())
    {
        std::ofstream out(bundleCache / Rendering::kMetalLibraryArchiveFileName, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bake.Archive.data()), static_cast<std::streamsize>(bake.Archive.size()));
        if (!out)
            m_Progress.warnings.push_back("Metal libraries were compiled but could not be written to '" +
                                          PathToUtf8(bundleCache) + "'");
    }
    // The device tries a stage that has no library again at run time, so the export goes on and names it.
    for (const std::string& failed : bake.FailedStages)
    {
        const std::string message =
            "Metal stage left out of the shipped libraries; it is compiled again at run time and can fail there too: " +
            failed;
        Logger::Log::Warning("Build: {}", message);
        m_Progress.warnings.push_back(message);
    }
    Logger::Log::Info("Build: Metal libraries: {} recorded stages, {} found in shader files, {} compiled, {} left out, {} "
                      "bytes, {:.1f} s",
                      bake.RecordedStages, bake.ResolvedStages, bake.CompiledStages, bake.FailedStages.size(),
                      bake.Archive.size(),
                      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
#endif
    return true;
}

#if defined(__APPLE__)
bool BuildPipeline::RunMetalCompileJobs(std::span<const Rendering::MetalLibraryCompileJob> jobs,
                                        std::span<const std::string> flags, const fs::path& jobList)
{
    {
        std::ofstream out(jobList, std::ios::binary | std::ios::trunc);
        for (const Rendering::MetalLibraryCompileJob& job : jobs)
            out << PathToNativeUtf8(job.Source) << '\0' << PathToNativeUtf8(job.Library) << '\0';
    }
    const ShellProcessResult result = RunShellCommand(MetalCompileCommand(jobList, flags), nullptr);
    if (result.cancelled)
        return false;
    if (result.exitCode != 0)
        m_Progress.warnings.push_back("Some Metal libraries did not compile; those stages are tried again at run time:\n" +
                                      OutputTail(result.output, 25));
    return true;
}
#endif

// ---------------------------------------------------------------------------
// CopyThirdPartyNotices
// ---------------------------------------------------------------------------

bool BuildPipeline::CopyThirdPartyNotices(const fs::path& contentRoot, const BuildSettings& s)
{
    const fs::path src = ResolveThirdPartyNoticesSource(s);
    if (src.empty())
    {
        m_Progress.warnings.push_back("Third-party notices not found near the Editor or SDK");
        return false;
    }

    const fs::path dst = contentRoot / "ThirdPartyNotices";

    try
    {
        if (!CopyDirectoryRecursive(src, dst, [this]() { return m_CancelRequested.load(); }))
            return FailIfCancelled(), false;
    }
    catch (const std::exception& e)
    {
        m_Progress.warnings.push_back("Failed to copy third-party notices: " + std::string(e.what()));
        return false;
    }

    Logger::Log::Info("Build: Copied third-party notices from '{}'", PathToUtf8(src));
    return true;
}

// ---------------------------------------------------------------------------
// CopyRuntimeDependencies
// ---------------------------------------------------------------------------

fs::path BuildPipeline::FindCompiledPlayer(const fs::path& playerBuildDir, std::string_view buildConfiguration,
                                           std::string_view platformName)
{
    const std::string playerName = TargetExecutableFiles(platformName, "Player").Executable;
    std::error_code ec;
    for (const fs::path& candidate : {
        playerBuildDir / buildConfiguration / playerName,
        playerBuildDir / playerName,
    })
    {
        if (fs::is_regular_file(candidate, ec))
            return candidate;
    }
    return {};
}

bool BuildPipeline::CopyRuntimeDependencies(const fs::path& stagingDir, const BuildSettings& s)
{
    std::error_code ec;

    const fs::path playerBuildDir = s.projectRoot / ".Build" / "Player" / "build";
    const ExecutableFiles playerFiles = TargetExecutableFiles(s.platformName, "Player");
    const fs::path playerExe = FindCompiledPlayer(playerBuildDir, s.buildConfiguration, s.platformName);
    if (playerExe.empty())
    {
        m_Progress.errors.push_back(playerFiles.Executable + " not found in the " + s.platformName +
                                    " Player build output " + PathToUtf8(playerBuildDir) +
                                    ": the Player build passed but left no executable there. Delete that folder, "
                                    "then build again.");
        return false;
    }

    // The packaged executable and its symbols take the file-safe game name.
    const ExecutableFiles gameFiles = TargetExecutableFiles(s.platformName, s.playerConfig.gameName);
    fs::copy_file(playerExe, stagingDir / PathFromUtf8(gameFiles.Executable), fs::copy_options::overwrite_existing, ec);
    if (ec)
    {
        m_Progress.errors.push_back("Failed to copy " + playerFiles.Executable + ": " + ec.message());
        return false;
    }

    // Ship separate symbols only when the target keeps them in a file of their own and the
    // requested Player configuration includes them.
    const fs::path playerSymbols = playerExe.parent_path() / playerFiles.Symbols;
    if (!playerFiles.Symbols.empty() && PlayerBuildConfigIncludesDebugSymbols(s.buildConfiguration) &&
        fs::exists(playerSymbols, ec))
    {
        fs::copy_file(playerSymbols, stagingDir / PathFromUtf8(gameFiles.Symbols), fs::copy_options::overwrite_existing,
                      ec);
        if (ec)
            Logger::Log::Warning("Build: Failed to copy {}: {}", playerFiles.Symbols, ec.message());
    }

    if (!fs::is_directory(s.runtimeDepsPath, ec))
    {
        m_Progress.errors.push_back("Runtime deps directory not found: " + PathToUtf8(s.runtimeDepsPath));
        return false;
    }

    // Curated engine runtime set (ship-safety C5) — needed by BOTH script modes:
    // Engine is a shared library, and GameEngine.Native (in a build with C# scripting)
    // is the C ABI shim managed AND AOT scripts P/Invoke into. Replaces the old
    // ship-everything *.dll glob; a missing required entry fails the build here, not
    // the game at launch. The engine runtime libraries come first from the runtime of the
    // configuration the player links (m_EngineRuntimeDir), shadowing the editor's
    // own copies. Their vcpkg dependencies: same CRT flavor as this editor, the
    // editor's own directory; cross-flavor, the vcpkg tree's flavor bin dirs in
    // search order (debug flavor: debug/bin, then the release bin for the
    // overlay's release-only ports) — never the editor dir, whose same-named DLLs
    // are the WRONG flavor (utf8proc.dll, lexbor.dll, … share names across
    // flavors).
    const std::vector<fs::path> engineDepDirs =
        EngineRuntimeSearchDirs(m_EngineRuntimeDir, m_CrossFlavorVcpkgBinDirs, s.runtimeDepsPath);
    if (engineDepDirs.empty())
    {
        m_Progress.errors.push_back("The engine runtime the player links was never resolved (ResolvePlayerEngineRuntime "
                                    "after the player's configure), so the export cannot tell which Engine to ship; "
                                    "this is a build pipeline defect, report it.");
        return false;
    }
    if (!StageCuratedDependencySet(engineDepDirs, stagingDir, EngineRuntimeDependencySet(),
                                   m_Progress.errors))
        return false;

    // NativeAOT scripts (produced by CompileScripts for every ship-optimized
    // config) are self-contained: no CoreCLR hosting, no managed assemblies.
    const bool aotBuild = fs::exists(stagingDir / kNativeAotScriptsLibraryName, ec);
    // CompileScripts (managed path) stages the user's compiled C# into <staging>/Managed;
    // a game with no C# scripts needs no CLR hosting or managed engine assemblies at all.
    const bool hasManagedScripts = fs::is_directory(stagingDir / "Managed", ec);

    if (aotBuild)
    {
        Logger::Log::Info("Build: NativeAOT scripts detected — skipping managed assembly staging");
    }
    else if (hasManagedScripts)
    {
        // CoreCLR hosting + the managed engine assemblies the Player loads, staged flat
        // next to the executable (PathResolver's contract), plus each assembly's sidecars.
        // Always the editor's own copies: nethost/hostfxr are Microsoft-built
        // (CRT-independent) and the assemblies are IL — no flavor to match.
        if (!StageCuratedDependencySet({s.runtimeDepsPath}, stagingDir, ManagedHostingDependencySet(),
                                       m_Progress.errors) ||
            !StageManagedRuntimeAssemblies(ScriptingPaths::ResolveEngineManagedDirectoryFrom(s.runtimeDepsPath),
                                           stagingDir, m_Progress.errors))
            return false;
    }
    else
    {
        Logger::Log::Info("Build: no managed scripts staged — skipping CLR hosting + managed assembly staging");
    }

    Logger::Log::Info("Build: Copied runtime dependencies (curated set)");
    return true;
}

// ---------------------------------------------------------------------------
// WriteGameConfig
// ---------------------------------------------------------------------------

bool BuildPipeline::WriteGameConfig(const fs::path& stagingDir, const BuildSettings& s)
{
    const fs::path configPath = stagingDir / "game.config";

    // The caller's config holds the project's authored settings (LoadProjectGameConfig), never the
    // session's live engine state: a tweak left standing in the Editor must not bake into the game.
    GameConfig cfg = s.playerConfig;

    // scriptAssemblyPath must name what THIS build actually staged — the Player
    // loads exactly this file and never compiles. A stale value from the
    // project's player config makes the packaged Player error at boot.
    std::error_code scriptsEc;
    const std::string scriptsFileName(ScriptingPaths::kScriptsAssemblyFileName);
    if (fs::exists(stagingDir / "Managed" / scriptsFileName, scriptsEc))
        cfg.scriptAssemblyPath = "Managed/" + scriptsFileName;
    else
        cfg.scriptAssemblyPath.clear(); // no managed scripts staged (none, or NativeAOT)

    if (!SaveGameConfig(configPath, cfg))
    {
        m_Progress.errors.push_back("Failed to write game.config");
        return false;
    }
    Logger::Log::Info("Build: Wrote game.config (lod.autoGenerate={}, lodMode={}, lodErrorBudgetPx={})",
                      cfg.lod.autoGenerate, Rendering::ToString(cfg.lodSelection.SelectionMode),
                      cfg.lodSelection.EffectiveErrorBudgetPx());
    return true;
}

// ---------------------------------------------------------------------------
// StageAssetManifest
// ---------------------------------------------------------------------------

namespace
{
using ManifestStores = FlatMap<std::string, std::unique_ptr<AssetDatabase::AssetStore_TextJsonl>>;

// The manifest store of one output root ("" is the project), made on first use. It is written and
// never loaded, so it has no parse pool.
AssetDatabase::AssetStore_TextJsonl& ManifestStoreFor(ManifestStores& stores, const std::string& alias)
{
    std::unique_ptr<AssetDatabase::AssetStore_TextJsonl>& store = stores.GetOrInsert(alias);
    if (!store)
        store = std::make_unique<AssetDatabase::AssetStore_TextJsonl>(nullptr);
    return *store;
}
} // namespace

bool BuildPipeline::StageAssetManifest(const fs::path& contentRoot, const AssetManifest& manifest)
{
    // Ship the authoritative GUID<->path identity as flat, read-only JSONL
    // `.assetmanifest`s at each staged asset root: the project's (+ editor-mount
    // strays) at Assets/, and one per staged package at Packages/<alias>/Assets/ —
    // per-package manifests keep every mount an independent GUID namespace, and
    // the sibling layout keeps the shipped mounts non-nesting (the Player's
    // package mounts reject overlapping roots). The Player mounts each via a
    // read-only package mount (no filesystem scan, no SQLite) and resolves every
    // reference to the same GUID the editor baked. The format is the same
    // AssetStore_TextJsonl the editor's AssetDatabase.assetdb uses, so identity is
    // preserved exactly.
    //
    // Store per output root: "" = the project manifest.
    ManifestStores stores;
    const std::string assetsPrefix = "Assets/";

    // Copy runtime settings from the same catalog the asset readers use.
    const auto& assetManager = EngineCore::GetInstance().GetAssetManager();
    const AssetRegistry& registry = assetManager.GetRegistry();
    const auto textureBindings = CollectPackagedTextureBindings(contentRoot, manifest, assetManager);
    uint32_t metadataAssets = 0;
    uint32_t fbxKvAssets = 0;

    for (const auto& entry : manifest.entries)
    {
        // outputPath is relative to the content root: "Assets/Models/Foo.glb" for
        // project/editor entries, "Packages/<alias>/Assets/..." for package
        // entries. Each mount roots at its own .../Assets, so strip that prefix
        // to recover the canonical path the editor keys identity by.
        std::string rel = PathToUtf8(entry.outputPath);
        const bool isPackageEntry = !entry.sourceAlias.empty() &&
                                    entry.sourceAlias != kAssetSourceAliasProject &&
                                    entry.sourceAlias != kAssetSourceAliasEditor;
        if (isPackageEntry)
        {
            const std::string packagePrefix =
                "Packages/" + entry.sourceAlias + "/" + assetsPrefix;
            if (rel.starts_with(packagePrefix))
                rel.erase(0, packagePrefix.size());
        }
        else if (rel.starts_with(assetsPrefix))
        {
            rel.erase(0, assetsPrefix.size());
        }
        AssetDatabase::AssetStore_TextJsonl& store =
            ManifestStoreFor(stores, isPackageEntry ? entry.sourceAlias : std::string());

        // Store the path FIELD case-preserved (NormalizeCanonicalPath:
        // forward-slash + lexically-normal, real on-disk case) — the packaged
        // Player loads the asset bytes from this path, and folding the FIELD
        // breaks loading on case-sensitive filesystems. LookupGuidByPath now
        // folds its INDEX key (FoldStorePathKey), so uppercase paths resolve;
        // the stored spelling is what must stay faithful to disk. The
        // path-hash derive folds the AUTHORED scene path at the derive site —
        // it never reads this field.
        AssetDatabase::AssetRecord record;
        record.guid = entry.guid;
        record.path = AssetDatabase::AssetStore_TextJsonl::NormalizeCanonicalPath(rel);
        record.type = entry.type; // typeId is derived from the enum by the writer

        std::string value;
        for (const auto& key : kRuntimeAssetMetadataKeys)
        {
            // Texture staging also resolves the material-derived usage below.
            if (key.Type == entry.type && key.Type != AssetType::Texture &&
                registry.TryGetMetaValue(entry.sourcePath, key.Name, value))
                record.kv[key.Name] = value;
        }

        if (const std::string* meshBounds = m_ShippedMeshBounds.Find(entry.guid))
            record.kv[kMeshBoundsDerivedKey] = *meshBounds;

        // Preserve authored texture interpretation and sampler metadata. The
        // cook below and the Player resolve their inputs from these same bytes.
        if (entry.type == AssetType::Texture)
        {
            const PackagedTextureBinding* binding = textureBindings.Find(entry.guid);
            StageTextureImportMetadata(registry, entry, binding ? *binding : PackagedTextureBinding{}, record);
        }

        // Model geometry depends on loader options resolved from
        // ProjectSettings.json (NOT shipped) layered under per-asset kv.
        // Stage the RESOLVED bake/mirrors (and FBX ufbx flags) as explicit
        // per-asset kv so the packaged Player parses the same geometry the
        // cook did. Only when non-default, so default projects (Player also
        // defaults, including Mirror X on) ship no extra kv.
        const ModelFormat modelFormat = ModelAsset::FormatFromPath(entry.sourcePath);
        const bool isFbx = modelFormat == ModelFormat::FBX;
        if (entry.type == AssetType::Model && ModelAsset::UsesAxisImportOptions(modelFormat))
        {
            const FbxLoaderOptions resolved = ResolveFbxLoaderOptions(entry.sourcePath);
            const FbxLoaderOptions defaults{};
            const Mathematics::Vector3 bakeDeg = resolved.Axis.EffectiveBakeRotationDeg();
            const bool bakeNonZero =
                std::fabs(bakeDeg.x) > 1.0e-5f ||
                std::fabs(bakeDeg.y) > 1.0e-5f ||
                std::fabs(bakeDeg.z) > 1.0e-5f;
            const bool bakeOn = resolved.Axis.AnyBakeRotationEnabled() || bakeNonZero;
            const bool mirrorsNonDefault =
                resolved.Axis.MirrorAxis[0] != defaults.Axis.MirrorAxis[0] ||
                resolved.Axis.MirrorAxis[1] != defaults.Axis.MirrorAxis[1] ||
                resolved.Axis.MirrorAxis[2] != defaults.Axis.MirrorAxis[2];
            const bool ufbxNonDefault = isFbx && (
                resolved.GenerateMissingTangents != defaults.GenerateMissingTangents ||
                resolved.CleanSkinWeights != defaults.CleanSkinWeights ||
                resolved.AdjustPivots != defaults.AdjustPivots ||
                resolved.PreserveGeometryTransforms != defaults.PreserveGeometryTransforms ||
                resolved.ImportEmbeddedTextures != defaults.ImportEmbeddedTextures);
            if (ufbxNonDefault || bakeOn || mirrorsNonDefault)
            {
                const auto boolStr = [](bool v) { return v ? std::string("true") : std::string("false"); };
                if (isFbx)
                {
                    record.kv[FbxLoaderOptions::kUseGlobalKey] = "false";
                    record.kv[FbxLoaderOptions::kGenerateMissingTangentsKey] = boolStr(resolved.GenerateMissingTangents);
                    record.kv[FbxLoaderOptions::kCleanSkinWeightsKey] = boolStr(resolved.CleanSkinWeights);
                    record.kv[FbxLoaderOptions::kAdjustPivotsKey] = boolStr(resolved.AdjustPivots);
                    record.kv[FbxLoaderOptions::kPreserveGeometryTransformsKey] = boolStr(resolved.PreserveGeometryTransforms);
                    record.kv[FbxLoaderOptions::kImportEmbeddedTexturesKey] = boolStr(resolved.ImportEmbeddedTextures);
                }
                if (bakeOn)
                {
                    char bake[96];
                    std::snprintf(bake, sizeof(bake), "%.4g,%.4g,%.4g",
                                  static_cast<double>(resolved.Axis.BakeRotationDeg[0]),
                                  static_cast<double>(resolved.Axis.BakeRotationDeg[1]),
                                  static_cast<double>(resolved.Axis.BakeRotationDeg[2]));
                    record.kv[FbxLoaderOptions::kBakeRotationKey] = bake;
                    record.kv[FbxLoaderOptions::kBakeRotationAxesKey] =
                        std::format("{},{},{}", resolved.Axis.BakeRotationAxisEnabled[0] ? 1 : 0,
                                    resolved.Axis.BakeRotationAxisEnabled[1] ? 1 : 0,
                                    resolved.Axis.BakeRotationAxisEnabled[2] ? 1 : 0);
                }
                if (mirrorsNonDefault)
                {
                    record.kv[FbxLoaderOptions::kMirrorAxesKey] =
                        std::format("{},{},{}", resolved.Axis.MirrorAxis[0] ? 1 : 0, resolved.Axis.MirrorAxis[1] ? 1 : 0,
                                    resolved.Axis.MirrorAxis[2] ? 1 : 0);
                }
                ++fbxKvAssets;
            }
        }

        if (!record.kv.empty())
            ++metadataAssets;
        store.UpsertAsset(record, nullptr);
        // The game reads the redirects of the project's manifest only, so those of a package's file are there too.
        StageAssetRedirects(registry, entry, entry.guid, ManifestStoreFor(stores, std::string()));
    }

    // The project manifest always ships (even empty — the Player's packaged
    // mount detection keys off its presence); package manifests only where a
    // package staged assets.
    ManifestStoreFor(stores, std::string());

    for (const auto& [alias, store] : stores)
    {
        std::error_code ec;
        const fs::path assetsRoot = alias.empty()
                                        ? contentRoot / "Assets"
                                        : contentRoot / "Packages" / alias / "Assets";
        fs::create_directories(assetsRoot, ec);
        const fs::path manifestPath = assetsRoot / ".assetmanifest";

        std::string err;
        if (!store->SaveToFile(manifestPath, &err))
        {
            m_Progress.errors.push_back("Failed to write .assetmanifest: " + err);
            Logger::Log::Error("Build: Failed to write .assetmanifest '{}': {}",
                               PathToUtf8(manifestPath), err);
            return false;
        }
    }

    Logger::Log::Info(
        "Build: Wrote .assetmanifest x{} ({} entries total, {} with runtime settings, {} with resolved FBX options)",
        stores.Size(), manifest.entries.size(), metadataAssets, fbxKvAssets);
    return true;
}

// ---------------------------------------------------------------------------
// CookMeshLODs
// ---------------------------------------------------------------------------

namespace
{

// `file` as the export's messages show it: relative to the asset root in its spelling on disk, else the full path.
std::string ShownAssetPath(const fs::path& assetRoot, const fs::path& file)
{
    const fs::path absolute = file.is_relative() ? assetRoot / file : file;
    const std::string relative = ShipRules::SpelledRelativePath(assetRoot, absolute);
    return relative.empty() ? PathToUtf8(absolute) : relative;
}

// The error of a shipped model that does not load: the model, the loader's reason when it gives one, and the
// shipped assets that use it.
std::string DescribeUnloadableModel(const AssetManifestEntry& model, std::string_view loadFailure,
                                    const AssetManifest& manifest)
{
    EngineCore& engine = EngineCore::GetInstance();
    const fs::path& assetRoot = engine.GetResolvedAssetRoot();
    // The users come from each shipped entry's file, as the asset collection reads them: the dependency index is
    // lazy, and a caller that must be right re-extracts (AssetRegistry::RefreshDependencies).
    AssetRegistry& registry = engine.GetAssetManager().GetRegistry();
    std::vector<std::string> users;
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        const Vector<GUID> targets = registry.RefreshDependencies(entry.guid);
        if (std::ranges::any_of(targets, [&](const GUID& target) { return registry.ResolveGuid(target) == model.guid; }))
            users.push_back(ShownAssetPath(assetRoot, entry.sourcePath));
    }
    std::ranges::sort(users);
    std::string sentence = ShownAssetPath(assetRoot, model.sourcePath) + " does not load, so the export cannot cook its LODs";
    if (loadFailure.empty())
        sentence += ". The log names the cause.";
    else
        sentence += ": " + std::string(loadFailure) + (loadFailure.ends_with('.') ? "" : ".");
    if (users.empty())
        return sentence + " Fix or replace the file.";
    return sentence + " " + Join(users, ", ", " and ") + (users.size() == 1 ? " uses" : " use") +
           " it. Fix or replace the file, or remove the reference.";
}

} // namespace

bool BuildPipeline::CookMeshLODs(const fs::path& contentRoot, const AssetManifest& manifest,
                                 std::vector<fs::path>& cookedFiles)
{
    // Bake a .gelod per LOD-enabled model into <content>/Assets/.lod/<guid>.gelod, the file
    // ModelAsset::PlayerLodCacheFile names. The Player validates the header key and geometry bounds and
    // consumes the cooked indices with meshopt compiled out. All work is at build time.
    AssetManager& assetManager = EngineCore::GetInstance().GetAssetManager();
    const fs::path lodDir = contentRoot / "Assets" / ".lod";

    uint32_t withLevels = 0;
    uint32_t withoutLevels = 0;
    uint64_t totalBytes = 0;
    for (const auto& entry : manifest.entries)
    {
        if (entry.type != AssetType::Model || entry.sourcePath.empty())
            continue;

        // Resolve the SAME config the packaged Player resolves: per-asset kv
        // (staged into the manifest) layered over the global tier (game.config
        // seeds the identical global at Player boot). Only opt-in models cook.
        const ResolvedLodSettings lod = ResolveLodSettings(&assetManager, entry.sourcePath);
        if (!lod.Generate)
            continue;

        fs::path srcAbs = entry.sourcePath;
        if (srcAbs.is_relative())
            srcAbs = EngineCore::GetInstance().GetResolvedAssetRoot() / srcAbs;
        if (!IsMeshLODGenerationAvailable())
        {
            m_Progress.errors.push_back("Cannot cook the LODs of '" + PathToUtf8(srcAbs) +
                                        "': this Editor is built without meshoptimizer. Use an Editor built with "
                                        "it, or turn LOD generation off for the model.");
            return false;
        }

        // Every manifest entry ships, so a model that does not load here would not load in the shipped game either.
        ModelAsset model(entry.guid, srcAbs);
        if (!model.Load())
        {
            m_Progress.errors.push_back(DescribeUnloadableModel(entry, model.GetLoadFailure(), manifest));
            return false;
        }

        const fs::path outFile = lodDir / (entry.guid.ToString() + ".gelod");
        const uint64_t bytes = model.CookLODCache(&assetManager, lod.Config, outFile);
        if (bytes == 0)
        {
            m_Progress.errors.push_back("Cannot write the LOD cache '" + PathToUtf8(outFile) + "' of '" +
                                        PathToUtf8(srcAbs) + "'. Free disk space or make the export folder "
                                        "writable, then export again.");
            return false;
        }
        cookedFiles.push_back(outFile);
        totalBytes += bytes;
        if (std::ranges::any_of(model.GetMeshes(), [](const Mesh& mesh) { return !mesh.ExtraLODs.empty(); }))
            ++withLevels;
        else
            ++withoutLevels;
    }

    Logger::Log::Info("Build: Cooked LOD caches for {} models ({} with no levels), {} bytes -> '{}'",
                      withLevels + withoutLevels, withoutLevels, totalBytes, PathToUtf8(lodDir));
    return true;
}

// ---------------------------------------------------------------------------
// FinalizeOutput
// ---------------------------------------------------------------------------

bool BuildPipeline::FinalizeOutput(const fs::path& stagingDir, const fs::path& outputDir)
{
    if (!PromoteBuildOutput(stagingDir, outputDir, m_Progress.errors, m_Progress.warnings,
                            [this]() { return m_CancelRequested.load(); }))
    {
        FailIfCancelled();
        return false;
    }
    Logger::Log::Info("Build: Output finalized at '{}'", PathToUtf8(outputDir));
    return true;
}

} // namespace GameEngine
