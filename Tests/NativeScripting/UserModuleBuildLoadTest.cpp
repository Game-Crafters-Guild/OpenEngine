// C10 end-to-end integration test: generate → compile → load → register.
//
// Drives NativeScriptManager::BuildAndLoad on a freshly-written fixture component:
// it generates the standalone user CMakeLists, invokes a REAL cmake configure+build
// (in the user project's own build dir — never touching the engine build dir),
// loads the produced DLL, and asserts the component is visible in the engine's
// shared registries. This is the rigorous proof of the whole C10 pipeline.
//
// Heavyweight: it shells out to cmake + the MSVC toolchain, so it is slower than a
// unit test (longer ctest timeout). The engine build interface (cmake path, Engine
// import lib, include dirs, compile defs, SDK paths, config) is supplied by CMake
// via a generated `c10_config.txt` placed next to this test exe — see CMakeLists.

#include "Core/ApplicationPaths.h"
#include "Engine/Build/CancellableShellProcess.h" // Build in an IDE: cmake --build --preset
#include "Platform/Process.h"                       // ProcessLaunch::Environment
#include "FileSystem/ScopedFileLock.h"            // a build that holds the build lock
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "JobSystem/WorkStealingThreadPool.h" // drives the async build path (B9 deferral test)
#include "NativeScripting/BuildCacheRecord.h" // packaged record + engine_abi marker (C1/C2 ship path)
#include "NativeScripting/EngineBuildIdentity.h" // the running configuration's module cache
#include "NativeScripting/NativeBuildConfig.h"
#include "NativeScripting/NativeScriptManager.h"
#include "NativeScripting/NativeSourceTree.h" // HasWatchedNativeSource: the Editor's gate for a module build
#include "NativeScripting/PrebuiltModuleBinaries.h" // P3 fingerprint-keyed prebuilt layout
#include "NativeScripting/ToolchainFingerprint.h"
#include "NativeScripting/UserSystemRegistry.h" // per-module registration asserts (P1)
#include "NativeScripting/UserProjectGenerator.h"
#include "Types/PathUtils.h"

#include "../ModuleBuildConfigFile.h"
#include "StagedTestPaths.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace ns = GameEngine::NativeScripting;
namespace tu = GameEngine::TestUtils;
namespace ge = GameEngine::ECS;
namespace fs = std::filesystem;

namespace
{
// The common NativeBuildConfig for a fixture rooted at `root` (sources in
// root/<sourceSubdir>, build in root/build). Callers add scanner fields + write sources.
ns::NativeBuildConfig MakeBaseConfig(const tu::ModuleBuildConfigValues& kv, const fs::path& root,
                                     const std::string& sourceSubdir)
{
    ns::NativeBuildConfig config;
    config.SourceDir = root / sourceSubdir;
    config.BuildDir = root / "build";
    config.ActiveDir = root / "active";
    config.CMakeExe = tu::ModuleBuildConfigValue(kv, "cmake");
    config.Config = tu::ModuleBuildConfigValue(kv, "config");
    config.EngineImportLib = tu::ModuleBuildConfigValue(kv, "importlib");
    config.EngineBinary = tu::ModuleBuildConfigValue(kv, "enginebinary");
    config.SdkEntrySource = tu::ModuleBuildConfigValue(kv, "sdkentry");
    config.StampScript = tu::ModuleBuildConfigValue(kv, "stampscript");
    config.BuildLockTool = tu::ModuleBuildConfigValue(kv, "buildlock");
    config.ModuleName = "UserScripts";
    for (const auto& d : tu::ModuleBuildConfigList(kv, "includes"))
        config.IncludeDirs.emplace_back(d);
    config.IncludeDirs.emplace_back(tu::ModuleBuildConfigValue(kv, "sdkinc"));
    for (const auto& d : tu::ModuleBuildConfigList(kv, "defs"))
        config.CompileDefinitions.push_back(d);
    for (const auto& d : tu::ModuleBuildConfigList(kv, "globaldefs"))
        config.CompileDefinitions.push_back(d);
    for (const auto& option : tu::ModuleBuildConfigList(kv, "options"))
        config.CompileOptions.push_back(option);
    return config;
}

tu::ModuleBuildConfigValues LoadConfigOrFail()
{
    const fs::path exeDir = GameEngine::ApplicationPaths::GetExecutableDirectory();
    std::string cfgErr;
    auto kv = tu::ReadModuleBuildConfigFile(exeDir / "c10_config.txt", cfgErr);
    EXPECT_TRUE(cfgErr.empty()) << cfgErr;
    for (const char* required :
         {"cmake", "importlib", "config", "sdkinc", "sdkentry", "stampscript", "buildlock", "workdir", "includes"})
        EXPECT_TRUE(kv.Contains(required)) << "missing config key: " << required;
    return kv;
}

// Run BuildAndLoad for `config` and assert it fully succeeded, dumping the build log
// tail on failure. `outResult` (optional) receives the result for follow-up asserts.
void RunAndExpectSuccess(ns::NativeScriptManager& mgr, const ns::NativeBuildConfig& config,
                         ns::NativeBuildResult* outResult = nullptr)
{
    const ns::NativeBuildResult result = mgr.BuildAndLoad(config);
    if (outResult)
        *outResult = result;
    ASSERT_TRUE(result.Success())
        << "BuildAndLoad failed: " << result.Error
        << "\n(configured=" << result.Configured << " compiled=" << result.Compiled
        << " loaded=" << result.Loaded << " registered=" << result.Registered << ")"
        << "\n--- build output (tail) ---\n"
        << (result.Output.size() > 4000 ? result.Output.substr(result.Output.size() - 4000) : result.Output);
}

// C6: the built module must carry symbols in EVERY config (Debug via CMake defaults,
// non-Debug via the generated /Zi;/Zo;/DEBUG block) — assert the .pdb sits beside the
// built DLL. Walks the user build dir because the generator's config subdir varies
// (Ninja vs VS); the newest module DLL is the one just built.
void ExpectPdbBesideBuiltDll(const ns::NativeBuildConfig& config)
{
#if defined(_WIN32)
    fs::path builtDll;
    fs::file_time_type newest{};
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(config.BuildDir, ec);
         !ec && it != fs::recursive_directory_iterator(); ++it)
    {
        if (it->path().extension() != ".dll" ||
            it->path().stem().generic_string().find(config.ModuleName) == std::string::npos)
            continue;
        const auto t = fs::last_write_time(it->path(), ec);
        if (!ec && (builtDll.empty() || t > newest))
        {
            builtDll = it->path();
            newest = t;
        }
    }
    ASSERT_FALSE(builtDll.empty()) << "no built module DLL under " << config.BuildDir.string();
    fs::path pdb = builtDll;
    pdb.replace_extension(".pdb");
    EXPECT_TRUE(fs::exists(pdb, ec)) << "user module built without symbols: missing " << pdb.string();
#else
    (void)config;
#endif
}

// Outside MSVC every compile command of the user build turns off contraction, as the engine's do.
// The test sets CMAKE_EXPORT_COMPILE_COMMANDS before the first configure, so CMake writes
// compile_commands.json (Makefile and Ninja generators).
void ExpectUserBuildTurnsOffContraction(const ns::NativeBuildConfig& config, const std::string& userSource)
{
#if !defined(_WIN32)
    std::vector<std::string> commands;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(config.BuildDir, ec);
         !ec && it != fs::recursive_directory_iterator(); ++it)
    {
        if (it->path().filename() != "compile_commands.json")
            continue;
        std::ifstream in(it->path());
        for (std::string line; std::getline(in, line);)
            if (line.find("\"command\":") != std::string::npos)
                commands.push_back(line);
    }
    EXPECT_FALSE(commands.empty()) << "no compile command under " << config.BuildDir.string();
    bool userSourceSeen = false;
    for (const std::string& command : commands)
    {
        userSourceSeen = userSourceSeen || command.find(userSource) != std::string::npos;
        EXPECT_NE(command.find("-ffp-contract=off"), std::string::npos) << command;
    }
    EXPECT_TRUE(userSourceSeen) << "no compile command for " << userSource;
#else
    (void)config;
    (void)userSource;
#endif
}
} // namespace

// Explicit-macro path: a .cpp with GE_REGISTER_COMPONENT compiles + loads + registers.
TEST(NativeUserModuleBuildLoad, CompilesAndRegistersAComponentViaMacro)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "explicit";
    // No scanner configured → macros-only mode.
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Gameplay");
    // Exercise the SDK-rooted path shape end-to-end through a REAL cmake configure:
    // the GameSDK dir contains both sdkinc (Include/) and sdkentry (Source/...), so the
    // generated project references them via ${GAMEENGINE_SDK_DIR} and the configure
    // receives -DGAMEENGINE_SDK_DIR (the scan-path test below keeps the absolute-path
    // fallback shape covered).
    config.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    const fs::path sourceDir = config.SourceDir;
    std::error_code ec;
    fs::remove_all(root, ec); // clean slate each run
    fs::create_directories(sourceDir, ec);
    ASSERT_FALSE(ec) << "cannot create fixture dir " << sourceDir.string() << ": " << ec.message();

    {
        std::ofstream src(sourceDir / "SampleHealth.cpp", std::ios::trunc);
        ASSERT_TRUE(src.is_open());
        src << "#include <GameSDK/GameSDK.h>\n"
            << "namespace ge_c10 { struct SampleHealth { float Current = 42.0f; int Lives = 3; }; }\n"
            << "GE_REGISTER_COMPONENT(ge_c10::SampleHealth, Current, Lives);\n";
    }

    EXPECT_EQ(ge::ComponentFieldRegistry::FindByName("SampleHealth"), 0u); // unknown before build

    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    ns::NativeBuildResult buildResult;
#if !defined(_WIN32)
    setenv("CMAKE_EXPORT_COMPILE_COMMANDS", "ON", 1);
#endif
    RunAndExpectSuccess(mgr, config, &buildResult);
#if !defined(_WIN32)
    unsetenv("CMAKE_EXPORT_COMPILE_COMMANDS");
#endif
    ExpectUserBuildTurnsOffContraction(config, "SampleHealth.cpp");
    EXPECT_EQ(buildResult.ModuleId, config.ModuleName);
    EXPECT_TRUE(buildResult.RegistrationsChanged);

    const ns::NativeBuildResult cachedResult = mgr.BuildAndLoad(config);
    ASSERT_TRUE(cachedResult.Success()) << cachedResult.Error;
    EXPECT_EQ(cachedResult.ModuleId, config.ModuleName);
    EXPECT_FALSE(cachedResult.RegistrationsChanged)
        << "re-reporting an already mapped cached module must not trigger inspector refreshes";

    const ge::ComponentTypeId id = ge::ComponentFieldRegistry::FindByName("SampleHealth");
    EXPECT_NE(id, 0u) << "user component not visible after load";
    EXPECT_TRUE(ge::ComponentFactory::Has(id)) << "user component has no factory entry";
    EXPECT_EQ(ge::ComponentFieldRegistry::Get(id).size(), 2u) << "expected fields Current + Lives";
    ExpectPdbBesideBuiltDll(config);

    // --- C1/C2 packaged-game ship path --------------------------------------
    // Stage the just-built module exactly the way BuildPipeline packages a
    // Windows/Linux game: a flat <game>/NativeScripts/ dir holding the DLL, a
    // RELATIVE record, and the engine_abi marker. The Player-side loader must
    // accept the matching package — and refuse the very same package when the
    // shipped engine identity differs (a stale user DLL against a patched engine
    // is silent UB otherwise). Reuses this test's real DLL instead of paying for
    // another cmake build.
    const fs::path builtDll = buildResult.LoadedModulePath;
    ASSERT_FALSE(builtDll.empty());
    const std::string engineAbi = ns::ComputeEngineAbiDigest(config);
    const fs::path pkgRoot = root / "packaged-game";
    const fs::path pkgScripts = pkgRoot / "NativeScripts";
    fs::create_directories(pkgScripts, ec);
    const std::string dllName = builtDll.filename().string();
    fs::copy_file(builtDll, pkgScripts / dllName, fs::copy_options::overwrite_existing, ec);
    ASSERT_FALSE(ec) << "failed to stage built DLL into the packaged layout: " << ec.message();
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        pkgScripts, ns::BuildCacheRecord{"packaged", "NativeScripts/" + dllName, engineAbi}));
    ASSERT_TRUE(ns::WriteEngineAbiMarker(pkgScripts, engineAbi));
    EXPECT_TRUE(mgr.LoadPrebuiltUserModule(pkgRoot))
        << "packaged module whose record matches the shipped engine_abi marker must load";

    ASSERT_TRUE(ns::WriteEngineAbiMarker(pkgScripts, "deadbeefdeadbeef"));
    EXPECT_FALSE(mgr.LoadPrebuiltUserModule(pkgRoot))
        << "the same package against a different shipped engine identity must be refused";

    // mgr is destroyed here but the loaded DLL is intentionally leaked (kept mapped),
    // so there is no teardown unload + no dangling-registry SIGSEGV. Safe unload is C12.
}

// A module source logs with GE_LOG and the LOG_ macros, with and without format arguments. The
// macros use __VA_OPT__, so the module compiles only with the options the engine headers need.
TEST(NativeUserModuleBuildLoad, ModuleSourceCallingTheLogMacrosCompiles)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "logmacros";
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Gameplay");
    config.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    config.ModuleName = "LogMacroProbe";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(config.SourceDir, ec);
    ASSERT_FALSE(ec) << "cannot create fixture dir " << config.SourceDir.string() << ": " << ec.message();
    {
        std::ofstream src(config.SourceDir / "LogMacroProbe.cpp", std::ios::trunc);
        ASSERT_TRUE(src.is_open());
        src << "#include <GameSDK/GameSDK.h>\n"
            << "#include \"Logger/LogChannel.h\"\n"
            << "namespace ge_log { GE_LOG_CHANNEL(ProbeLog, \"LogMacroProbe\", Info) }\n"
            << "namespace ge_log {\n"
            << "void LogEveryForm(int count)\n"
            << "{\n"
            << "    GE_LOG(ProbeLog, Info, \"no arguments\");\n"
            << "    GE_LOG(ProbeLog, Warning, \"{} arguments\", count);\n"
            << "    LOG_INFO(\"no arguments\");\n"
            << "    LOG_WARNING(\"{} of {} arguments\", count, count);\n"
            << "}\n"
            << "struct LogMacroProbe { int Count = 1; };\n"
            << "}\n"
            << "GE_REGISTER_COMPONENT(ge_log::LogMacroProbe, Count);\n";
    }

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    RunAndExpectSuccess(manager, config);
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("LogMacroProbe"), 0u);
}

namespace
{
void WriteFixtureFile(const fs::path& file, const char* text)
{
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::trunc) << text;
}

// Requests a rebuild and ticks `manager` as the editor's frame loop does, until `results` (filled by
// the build-completed callback) holds `completions` results or five minutes pass.
void RebuildUntilCompleted(ns::NativeScriptManager& manager, const std::vector<ns::NativeBuildResult>& results,
                           std::size_t completions)
{
    manager.RequestRebuild();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    while (results.size() < completions && std::chrono::steady_clock::now() < deadline)
    {
        manager.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
} // namespace

// The generated project compiles no file that the digest and the watcher skip: each file below
// fails to compile, so the build succeeds only when the glob drops every one. The same list is in
// NativeScriptManagerTests (AFileTheBuildDoesNotCompileIsNoSource). A file named like a template
// source below the root is a source, and it compiles.
TEST(NativeUserModuleBuildLoad, TheBuildCompilesNoFileThatIsNoSource)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "skippedfiles";
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
    config.ModuleName = "SkippedFilesProbe";
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteFixtureFile(config.SourceDir / ".assetignore", "*.cc\n");
    for (const char* skipped : {".hidden/InDotFolder.cpp", "Scripts/.DotFile.cpp", "Scripts/Skipped.cc",
                                "Source/main.cpp", "source/PLAYERAPPLICATION.cpp"})
        WriteFixtureFile(config.SourceDir / skipped, "#error the generated project compiled a file that is no source\n");
    WriteFixtureFile(config.SourceDir / "Scripts" / "Source" / "main.cpp",
                     "#include <GameSDK/GameSDK.h>\n"
                     "namespace skipped { struct NestedMainProbe { int Count = 1; }; }\n"
                     "GE_REGISTER_COMPONENT(skipped::NestedMainProbe, Count);\n");

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    RunAndExpectSuccess(manager, config);
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("NestedMainProbe"), 0u) << "a nested Source/main.cpp compiles";
}

// Scan path: a macro-free struct inheriting ECS::ComponentBase is auto-detected by the
// build-time scanner, which generates its registration — no GE_REGISTER_COMPONENT.
TEST(NativeUserModuleBuildLoad, ScansAndRegistersInheritedComponent)
{
    const auto kv = LoadConfigOrFail();
    ASSERT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";

    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "scanned";
    // Deliberately name the source dir "Components": this reproduces the include-root bug
    // where, for a SourceDir named/under "Components", the scanner emitted a parent-relative
    // `#include "Components/X.h"` the user DLL (which has only SourceDir on its include path)
    // could not resolve. User-mode include roots must be relative to SourceDir.
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Components");
    config.ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
    config.DetectBase = "ComponentBase";
    const fs::path sourceDir = config.SourceDir;
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(sourceDir, ec);
    ASSERT_FALSE(ec) << "cannot create fixture dir " << sourceDir.string() << ": " << ec.message();

    // A component declared with NO macro — just inherit the tag base, in a HEADER (so
    // the scanner can see it and the generated TU can #include it).
    {
        std::ofstream src(sourceDir / "ScannedEnergy.h", std::ios::trunc);
        ASSERT_TRUE(src.is_open());
        src << "#pragma once\n"
            << "#include <GameSDK/GameSDK.h>\n"
            << "namespace ge_c10 { struct ScannedEnergy : ECS::ComponentBase { float Energy = 5.0f; int Charges = 2; }; }\n";
    }

    EXPECT_EQ(ge::ComponentFieldRegistry::FindByName("ScannedEnergy"), 0u); // unknown before build

    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    RunAndExpectSuccess(mgr, config);

    const ge::ComponentTypeId id = ge::ComponentFieldRegistry::FindByName("ScannedEnergy");
    EXPECT_NE(id, 0u) << "scanned (macro-free) component not visible after load";
    EXPECT_TRUE(ge::ComponentFactory::Has(id)) << "scanned component has no factory entry";
    EXPECT_EQ(ge::ComponentFieldRegistry::Get(id).size(), 2u) << "expected fields Energy + Charges";
}

// B9: a build already in flight when play-mode deferral engages must NOT hot-swap on
// completion — the completion task stashes the built DLL, and the play-exit flush
// (TriggerDeferredHotReloadIfPending) performs the load. Drives the REAL async path:
// RequestRebuild -> Tick (kick) -> worker cmake build -> completion task under deferral.
// Deterministic despite the worker: the completion task only runs inside Tick, which the
// test drives after setting the deferral flag.
TEST(NativeUserModuleBuildLoad, BuildCompletingDuringPlayDefersModuleSwapUntilFlush)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "deferred";
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Gameplay");
    config.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    const fs::path sourceDir = config.SourceDir;
    std::error_code ec;
    fs::remove_all(root, ec); // clean slate: no build cache, so the kick always dispatches
    fs::create_directories(sourceDir, ec);
    ASSERT_FALSE(ec) << "cannot create fixture dir " << sourceDir.string() << ": " << ec.message();

    {
        std::ofstream src(sourceDir / "DeferredCharge.cpp", std::ios::trunc);
        ASSERT_TRUE(src.is_open());
        src << "#include <GameSDK/GameSDK.h>\n"
            << "namespace ge_c10 { struct DeferredCharge { float Amount = 1.0f; }; }\n"
            << "GE_REGISTER_COMPONENT(ge_c10::DeferredCharge, Amount);\n";
    }

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(&pool));
    mgr.SetBuildConfig(config);

    int completions = 0;
    ns::NativeBuildResult lastResult;
    mgr.SetBuildCompletedCallback([&completions, &lastResult](const ns::NativeBuildResult& r) {
        ++completions;
        lastResult = r;
    });

    mgr.RequestRebuild();
    mgr.Tick();                     // kicks the async build (first kick is immediate)
    mgr.SetHotReloadDeferred(true); // play-mode enters while the build runs

    // Frame loop: drain until the completion task lands. A failure fires the completed
    // callback instead of stashing, so the loop exits on either outcome.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    while (!mgr.HasDeferredHotReloadPending() && completions == 0 &&
           std::chrono::steady_clock::now() < deadline)
    {
        mgr.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ASSERT_EQ(completions, 0) << "build must not complete/load mid-play; failed with: " << lastResult.Error;
    ASSERT_TRUE(mgr.HasDeferredHotReloadPending()) << "build did not finish within the deadline";
    EXPECT_EQ(ge::ComponentFieldRegistry::FindByName("DeferredCharge"), 0u)
        << "module hot-swapped mid-play despite deferral";

    mgr.SetHotReloadDeferred(false); // play-mode exits...
    EXPECT_TRUE(mgr.TriggerDeferredHotReloadIfPending()); // ...and the editor flushes

    EXPECT_EQ(completions, 1) << "the deferred completion must report exactly once, at the flush";
    EXPECT_TRUE(lastResult.Success()) << lastResult.Error;
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("DeferredCharge"), 0u)
        << "stashed module must load on the play-exit flush";
    EXPECT_FALSE(mgr.HasDeferredHotReloadPending());
}

namespace
{
// WaitForModuleBuilds as the packaged export calls it: from a thread other than the
// one that runs Tick.
ns::NativeScriptManager::ModuleBuildWaitResult WaitFromExportThread(ns::NativeScriptManager& mgr)
{
    ns::NativeScriptManager::ModuleBuildWaitResult result;
    std::thread exportThread([&mgr, &result] {
        result = mgr.WaitForModuleBuilds([] { return false; }, [](const std::vector<std::string>&) {});
    });
    exportThread.join();
    return result;
}
} // namespace

// A module build that completes during play mode is stashed: its load and its build
// record wait for play exit. An export then must not read the older record as if the
// build had settled; the wait answers DeferredByPlayMode at once and names the module.
// After the play-exit flush the wait settles and the record is the new build's.
TEST(NativeUserModuleBuildLoad, ExportWaitReportsABuildDeferredByPlayMode)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "deferred-export";
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Gameplay");
    config.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    std::error_code ec;
    fs::remove_all(root, ec); // clean slate: no build cache, so the kick always dispatches
    fs::create_directories(config.SourceDir, ec);
    ASSERT_FALSE(ec) << "cannot create fixture dir " << config.SourceDir.string() << ": " << ec.message();
    {
        std::ofstream src(config.SourceDir / "PlayExportCharge.cpp", std::ios::trunc);
        ASSERT_TRUE(src.is_open());
        src << "#include <GameSDK/GameSDK.h>\n"
            << "namespace ge_c10 { struct PlayExportCharge { float Amount = 1.0f; }; }\n"
            << "GE_REGISTER_COMPONENT(ge_c10::PlayExportCharge, Amount);\n";
    }

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(&pool));
    mgr.SetBuildConfig(config);
    mgr.RequestRebuild();
    mgr.Tick();                     // kicks the async build
    mgr.SetHotReloadDeferred(true); // play-mode enters while the build runs

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    while (!mgr.HasDeferredHotReloadPending() && std::chrono::steady_clock::now() < deadline)
    {
        mgr.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ASSERT_TRUE(mgr.HasDeferredHotReloadPending()) << "build did not finish (or failed) within the deadline";
    EXPECT_FALSE(ns::ReadBuildCacheRecord(config.BuildDir).has_value())
        << "a build stashed during play must not have written its record yet";

    const ns::NativeScriptManager::ModuleBuildWaitResult duringPlay = WaitFromExportThread(mgr);
    EXPECT_EQ(duringPlay.Outcome, ns::NativeScriptManager::ModuleBuildWaitOutcome::DeferredByPlayMode);
    EXPECT_EQ(duringPlay.DeferredModules, std::vector<std::string>{"UserScripts"});

    mgr.SetHotReloadDeferred(false);
    EXPECT_TRUE(mgr.TriggerDeferredHotReloadIfPending());
    const ns::NativeScriptManager::ModuleBuildWaitResult afterPlay = WaitFromExportThread(mgr);
    EXPECT_EQ(afterPlay.Outcome, ns::NativeScriptManager::ModuleBuildWaitOutcome::Settled);
    EXPECT_TRUE(afterPlay.FailedModules.empty());
    EXPECT_TRUE(ns::ReadBuildCacheRecord(config.BuildDir).has_value())
        << "the play-exit flush writes the stashed build's record";
}

// P1 packages: a package Cpp module builds its own DLL alongside the project
// module, each registers systems under its own module id, and reloading the
// package module clears ONLY its systems — the project module's survive.
TEST(NativeUserModuleBuildLoad, PackageModuleLoadsAlongsideProjectAndClearsPerModule)
{
    const auto kv = LoadConfigOrFail();
    // Deliberately short segment names: the fixture nests a per-package build
    // dir under an already-deep test workdir, and MSVC's tracker tlog paths in
    // cmake TryCompile scratch dirs blow past MAX_PATH otherwise (FTK1011).
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "pkg";
    std::error_code ec;
    fs::remove_all(root, ec); // clean slate each run

    // Project module: one component + one hand-registered system (macros-only
    // mode — the adapter registration the scanner would generate, written
    // explicitly so this test doesn't need dotnet).
    ns::NativeBuildConfig projectCfg = MakeBaseConfig(kv, root / "prj", "Gameplay");
    projectCfg.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    fs::create_directories(projectCfg.SourceDir, ec);
    ASSERT_FALSE(ec);
    {
        std::ofstream src(projectCfg.SourceDir / "ProjectPing.cpp", std::ios::trunc);
        ASSERT_TRUE(src.is_open());
        src << "#include <GameSDK/GameSDK.h>\n"
            << "#include <GameSDK/System.h>\n"
            << "namespace ge_p1 { struct ProjectPing { float Value = 1.0f; }; }\n"
            << "GE_REGISTER_COMPONENT(ge_p1::ProjectPing, Value);\n"
            << "namespace ge_p1 { struct ProjectPingSystem : ECS::SystemBase { void OnUpdate(ECS::World&, float) {} }; }\n"
            << "static bool s_regProjectPing = GameEngine::NativeScripting::RegisterUserSystem(\n"
            << "    new ECS::UserSystemAdapter<ge_p1::ProjectPingSystem>(\"ProjectPingSystem\"));\n";
    }

    // Package module: its own source root, its own BuildDir/ActiveDir rooted at
    // the package dir (the editor wiring uses <pkg>/.Cache/NativeScripts/*; the
    // shortened names here only dodge MAX_PATH), its own ModuleName.
    const fs::path pkgRoot = root / "op";
    ns::NativeBuildConfig packageCfg = MakeBaseConfig(kv, pkgRoot, "Native");
    packageCfg.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    packageCfg.BuildDir = pkgRoot / "bld";
    packageCfg.ActiveDir = pkgRoot / "act";
    packageCfg.ModuleName = "OceanPack";
    fs::create_directories(packageCfg.SourceDir, ec);
    ASSERT_FALSE(ec);
    const auto writePackageSource = [&](const char* systemName) {
        std::ofstream src(packageCfg.SourceDir / "OceanPong.cpp", std::ios::trunc);
        ASSERT_TRUE(src.is_open());
        src << "#include <GameSDK/GameSDK.h>\n"
            << "#include <GameSDK/System.h>\n"
            << "namespace ge_p1 { struct OceanPong { int Waves = 7; }; }\n"
            << "GE_REGISTER_COMPONENT(ge_p1::OceanPong, Waves);\n"
            << "namespace ge_p1 { struct OceanPongSystem : ECS::SystemBase { void OnUpdate(ECS::World&, float) {} }; }\n"
            << "static bool s_regOceanPong = GameEngine::NativeScripting::RegisterUserSystem(\n"
            << "    new ECS::UserSystemAdapter<ge_p1::OceanPongSystem>(\"" << systemName << "\"));\n";
    };
    writePackageSource("OceanPongSystem");

    const auto countByModule = [](const std::string& moduleId) {
        size_t n = 0;
        for (const auto& entry : ns::GetUserSystems())
            if (entry.System && entry.ModuleId == moduleId)
                ++n;
        return n;
    };

    ns::ClearUserSystems();
    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    RunAndExpectSuccess(mgr, projectCfg);
    RunAndExpectSuccess(mgr, packageCfg);

    // Both modules' components and systems are visible, each under its own id.
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("ProjectPing"), 0u);
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("OceanPong"), 0u);
    EXPECT_EQ(countByModule("UserScripts"), 1u);
    EXPECT_EQ(countByModule("OceanPack"), 1u);

    // Package reload: edit the package source and rebuild — the new DLL loads,
    // OceanPack's old registration is cleared, and the project module's system
    // survives untouched.
    writePackageSource("OceanPongSystemV2");
    RunAndExpectSuccess(mgr, packageCfg);
    EXPECT_EQ(countByModule("OceanPack"), 1u) << "reload must clear the module's previous registration";
    EXPECT_EQ(countByModule("UserScripts"), 1u) << "project module systems must survive a package reload";
    bool foundV2 = false;
    for (const auto& entry : ns::GetUserSystems())
        if (entry.System && std::string(entry.System->Name()) == "OceanPongSystemV2")
            foundV2 = true;
    EXPECT_TRUE(foundV2) << "the reloaded package DLL's registration must be the live one";

    ns::ClearUserSystems();
}

// The project module includes a package header by its path from the package's public folder, as
// the package's own code does. An edit of that header rebuilds both modules, and both reload, the
// package module first. The steps share one fixture, so the two projects configure once.
TEST(NativeUserModuleBuildLoad, AnEditOfAPackageHeaderRebuildsAndReloadsTheProjectModuleThatIncludesIt)
{
    const auto kv = LoadConfigOrFail();
    // Short segment names, as in the package test above: MAX_PATH.
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "inc";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path sdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();

    ns::NativeBuildConfig package = MakeBaseConfig(kv, root / "sc", "Native");
    package.SdkRoot = sdkRoot;
    package.PackageRootDir = root / "sc";
    package.BuildDir = root / "sc" / "bld";
    package.ActiveDir = root / "sc" / "act";
    package.ModuleName = "SimCore";
    package.PublicIncludeDirs = {package.SourceDir / "Include"};
    const fs::path header = package.SourceDir / "Include" / "Sim" / "Queue.h";
    WriteFixtureFile(header, "#pragma once\nnamespace sim { inline constexpr int kQueueDepth = 4; }\n");
    WriteFixtureFile(package.SourceDir / "Source" / "Queue.cpp",
                     "#include <GameSDK/GameSDK.h>\n"
                     "#include \"Sim/Queue.h\"\n"
                     "namespace sim { struct SimQueue { int Depth = kQueueDepth; }; }\n"
                     "GE_REGISTER_COMPONENT(sim::SimQueue, Depth);\n");

    ns::NativeBuildConfig project = MakeBaseConfig(kv, root / "pj", "Gameplay");
    project.SdkRoot = sdkRoot;
    project.Dependencies = {ns::NativeModuleDependency{"SimCore", "sim-core", package.SourceDir,
                                                       package.PackageRootDir, package.PublicIncludeDirs}};
    WriteFixtureFile(project.SourceDir / "QueueUser.cpp",
                     "#include <GameSDK/GameSDK.h>\n"
                     "#include \"Sim/Queue.h\"\n"
                     "namespace game { struct QueueUser { int Slots = sim::kQueueDepth; }; }\n"
                     "GE_REGISTER_COMPONENT(game::QueueUser, Slots);\n");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    manager.SetPackageModuleConfigs({package});
    manager.SetBuildConfig(project);
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& r) { results.push_back(r); });
    RebuildUntilCompleted(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the first build did not complete";
    for (const ns::NativeBuildResult& result : results)
        ASSERT_TRUE(result.Success()) << result.ModuleId << ": " << result.Error << "\n" << result.Output;
    EXPECT_EQ(manager.ModuleLoadGeneration("SimCore"), 1u);
    EXPECT_EQ(manager.ModuleLoadGeneration("UserScripts"), 1u);

    WriteFixtureFile(header, "#pragma once\nnamespace sim { inline constexpr int kQueueDepth = 8; }\n// edited\n");
    RebuildUntilCompleted(manager, results, 4);
    ASSERT_EQ(results.size(), 4u) << "the build after the header edit did not complete";
    EXPECT_EQ(results[2].ModuleId, "SimCore");
    EXPECT_EQ(results[3].ModuleId, "UserScripts") << "the package module loads before the module that includes it";
    EXPECT_TRUE(results[2].Success()) << results[2].Error;
    EXPECT_TRUE(results[3].Success()) << results[3].Error;
    EXPECT_EQ(manager.ModuleLoadGeneration("SimCore"), 2u);
    EXPECT_EQ(manager.ModuleLoadGeneration("UserScripts"), 2u) << "the project module did not rebuild and reload";

    // Only the project's code fails, and the header does not change: the package module is up to date
    // (its cached image reports a result too), and the earlier build of the project uses the headers
    // that are loaded, so no warning comes.
    WriteFixtureFile(project.SourceDir / "QueueUser.cpp", "#include \"Sim/Queue.h\"\nint GeBrokenQueueUser() { return ; }\n");
    RebuildUntilCompleted(manager, results, 6);
    ASSERT_EQ(results.size(), 6u) << "the build after the project edit did not complete";
    EXPECT_EQ(results[4].ModuleId, "SimCore");
    EXPECT_EQ(manager.ModuleLoadGeneration("SimCore"), 2u) << "the package module was built again";
    EXPECT_EQ(results[5].ModuleId, "UserScripts");
    EXPECT_FALSE(results[5].Success());
    EXPECT_EQ(results[5].Output.find("keeps its earlier build"), std::string::npos) << results[5].Output;

    // A header edit while the project's code does not compile: the package module loads, and the
    // project module keeps its earlier build, built against the older header. The Log says so.
    WriteFixtureFile(header, "#pragma once\nnamespace sim { inline constexpr int kQueueDepth = 16; }\n");
    RebuildUntilCompleted(manager, results, 8);
    ASSERT_EQ(results.size(), 8u) << "the build after the second header edit did not complete";
    EXPECT_TRUE(results[6].Success()) << results[6].Error;
    EXPECT_FALSE(results[7].Success());
    EXPECT_EQ(manager.ModuleLoadGeneration("UserScripts"), 2u);
    EXPECT_NE(results[7].Output.find("Native module 'UserScripts' keeps its earlier build, which uses older headers of "
                                     "'SimCore' (package 'sim-core'). Code of the earlier build can read the types that "
                                     "the modules share with the old layout. Fix the errors of 'UserScripts' before you "
                                     "enter Play mode."),
              std::string::npos)
        << results[7].Output;
}

// A package enabled after the project module loaded: the project's earlier build includes none of its
// headers, so when the project's next build fails, no older-headers warning names the package.
TEST(NativeUserModuleBuildLoad, APackageEnabledAfterTheProjectLoadedGivesNoOlderHeadersWarning)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "new"; // short: MAX_PATH
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path sdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    ns::NativeBuildConfig package = MakeBaseConfig(kv, root / "sc", "Native");
    package.SdkRoot = sdkRoot;
    package.PackageRootDir = root / "sc";
    package.BuildDir = root / "sc" / "bld";
    package.ActiveDir = root / "sc" / "act";
    package.ModuleName = "SimCore";
    package.PublicIncludeDirs = {package.SourceDir / "Include"};
    WriteFixtureFile(package.SourceDir / "Include" / "Sim" / "Queue.h", "#pragma once\n");
    WriteFixtureFile(package.SourceDir / "Source" / "Queue.cpp", "#include \"Sim/Queue.h\"\nint GeSimQueue() { return 1; }\n");
    ns::NativeBuildConfig project = MakeBaseConfig(kv, root / "pj", "Gameplay");
    project.SdkRoot = sdkRoot;
    WriteFixtureFile(project.SourceDir / "Game.cpp", "int GeGame() { return 1; }\n");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& r) { results.push_back(r); });
    manager.SetBuildConfig(project);
    RebuildUntilCompleted(manager, results, 1);
    ASSERT_EQ(results.size(), 1u) << "the project build did not complete";
    ASSERT_TRUE(results[0].Success()) << results[0].Error << "\n" << results[0].Output;

    manager.SetPackageModuleConfigs({package});
    project.Dependencies = {ns::NativeModuleDependency{"SimCore", "sim-core", package.SourceDir, package.PackageRootDir,
                                                       package.PublicIncludeDirs}};
    manager.SetBuildConfig(project);
    WriteFixtureFile(project.SourceDir / "Game.cpp", "int GeGame() { return ; }\n");
    RebuildUntilCompleted(manager, results, 3);
    ASSERT_EQ(results.size(), 3u) << "the build after the package was enabled did not complete";
    EXPECT_TRUE(results[1].Success()) << results[1].ModuleId << ": " << results[1].Error;
    EXPECT_EQ(results[2].ModuleId, "UserScripts");
    EXPECT_FALSE(results[2].Success());
    EXPECT_EQ(results[2].Output.find("keeps its earlier build"), std::string::npos) << results[2].Output;
}

// Two configurations of the engine build one project in turn, each into its own cache, as the editor
// configures them. The second configuration's build has another ABI digest (here another compile
// definition, for another engine binary). A return to the first configuration loads its last build
// with no compile, and a source edit in it then compiles it again.
TEST(NativeUserModuleBuildLoad, AChangeOfConfigurationFindsItsLastBuildAndASourceEditRebuildsIt)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "cf"; // short: MAX_PATH
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path cacheRoot = root / "C";
    ns::NativeBuildConfig thisConfiguration = MakeBaseConfig(kv, root, "A");
    thisConfiguration.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    const fs::path thisCache = ns::NativeModuleCacheDir(cacheRoot, ns::EngineBuildConfiguration());
    thisConfiguration.BuildDir = thisCache / "build";
    thisConfiguration.ActiveDir = thisCache / "active";
    ns::NativeBuildConfig otherConfiguration = thisConfiguration;
    otherConfiguration.CompileDefinitions.push_back("GE_TEST_OTHER_ENGINE_CONFIGURATION=1");
    const fs::path otherCache = ns::NativeModuleCacheDir(cacheRoot, "OtherConfiguration");
    otherConfiguration.BuildDir = otherCache / "build";
    otherConfiguration.ActiveDir = otherCache / "active";
    WriteFixtureFile(thisConfiguration.SourceDir / "Game.cpp", "int GeGame() { return 1; }\n");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    int compiles = 0;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& r) { results.push_back(r); });
    manager.SetBuildStartedCallback([&compiles] { ++compiles; });

    manager.SetBuildConfig(thisConfiguration);
    RebuildUntilCompleted(manager, results, 1);
    manager.SetBuildConfig(otherConfiguration);
    RebuildUntilCompleted(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the builds of the two configurations did not complete";
    for (const ns::NativeBuildResult& result : results)
        ASSERT_TRUE(result.Success()) << result.Error << "\n" << result.Output;
    ASSERT_EQ(compiles, 2);

    manager.SetBuildConfig(thisConfiguration);
    RebuildUntilCompleted(manager, results, 3);
    ASSERT_EQ(results.size(), 3u) << "the return to the first configuration did not complete";
    EXPECT_TRUE(results[2].Success()) << results[2].Error;
    EXPECT_EQ(compiles, 2) << "the build of the other configuration made the first configuration compile again";

    WriteFixtureFile(thisConfiguration.SourceDir / "Game.cpp", "int GeGame() { return 2 + 0; }\n");
    RebuildUntilCompleted(manager, results, 4);
    ASSERT_EQ(results.size(), 4u) << "the build after the source edit did not complete";
    EXPECT_TRUE(results[3].Success()) << results[3].Error << "\n" << results[3].Output;
    EXPECT_EQ(compiles, 3) << "a source edit did not compile the configuration again";
}

namespace
{
// The debug data file that the CodeView record of the PE image at `image` names ("RSDS", a 16-byte
// GUID, a 4-byte age, then the path), or empty when the image has none.
std::string RecordedDebugDataPath(const fs::path& image)
{
    std::ifstream in(image, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    constexpr std::size_t kPathOffset = 4 + 16 + 4;
    for (std::size_t at = bytes.find("RSDS"); at != std::string::npos; at = bytes.find("RSDS", at + 1))
    {
        const std::size_t end = bytes.find('\0', at + kPathOffset);
        if (end == std::string::npos)
            break;
        const std::string path = bytes.substr(at + kPathOffset, end - at - kPathOffset);
        if (path.size() > 4 && path.compare(path.size() - 4, 4, ".pdb") == 0)
            return path;
    }
    return {};
}
} // namespace

// Each build loads from a folder of its own under the active folder, with its debug data beside it. The
// image names its debug data by file name only, so a debugger finds the file beside the loaded copy, and
// no later link writes either file.
TEST(NativeUserModuleBuildLoad, EachBuildLoadsFromItsOwnFolderWithItsDebugData)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "dbg"; // short: MAX_PATH
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Gameplay");
    config.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    config.ModuleName = "DebugDataProbe";
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteFixtureFile(config.SourceDir / "Probe.cpp", "int GeDebugDataProbe() { return 1; }\n");

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    ns::NativeBuildResult first;
    RunAndExpectSuccess(manager, config, &first);
    WriteFixtureFile(config.SourceDir / "Probe.cpp", "int GeDebugDataProbe() { return 2; }\n");
    ns::NativeBuildResult second;
    RunAndExpectSuccess(manager, config, &second);

    ASSERT_NE(first.LoadedModulePath, second.LoadedModulePath);
    for (const fs::path& loaded : {first.LoadedModulePath, second.LoadedModulePath})
    {
        EXPECT_EQ(loaded.parent_path().parent_path(), config.ActiveDir)
            << loaded.string() << " is not in a folder of its own under the active folder";
#if defined(_WIN32)
        EXPECT_TRUE(fs::exists(loaded.parent_path() / "DebugDataProbe.pdb", ec))
            << "no debug data beside " << loaded.string();
        EXPECT_EQ(RecordedDebugDataPath(loaded), "DebugDataProbe.pdb") << loaded.string();
#endif
    }
    EXPECT_NE(first.LoadedModulePath.parent_path(), second.LoadedModulePath.parent_path());
}

namespace
{
// A project module whose generated workspace is at `root`, as the editor lays it out: the sources in
// root/Assets, the workspace and its presets at the root.
ns::NativeBuildConfig MakeWorkspaceConfig(const tu::ModuleBuildConfigValues& kv, const fs::path& root,
                                          const char* moduleName)
{
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
    config.ProjectDir = root;
    config.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    config.ModuleName = moduleName;
    return config;
}

// `cmake --build --preset editor` in `projectDir`: Build in an IDE that builds through the presets. The
// argument-list Run gives standard output only to its line callback, so the lines go into `output`.
GameEngine::ShellProcessResult BuildThroughThePreset(const tu::ModuleBuildConfigValues& kv, const fs::path& projectDir)
{
    GameEngine::ProcessLaunch launch;
    launch.Executable = tu::ModuleBuildConfigValue(kv, "cmake");
    launch.Arguments = {"--build", "--preset", "editor"};
    launch.WorkingDirectory = projectDir;
    GameEngine::CancellableShellProcess process;
    std::string lines;
    GameEngine::ShellProcessResult result =
        process.Run(launch, [] { return false; }, [&lines](const std::string& line) { lines += line + "\n"; });
    result.output = std::move(lines);
    return result;
}

std::string ReadFileBytes(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
} // namespace

namespace
{
// The longest wait for a configure to print the wait line or to pass project().
constexpr auto kConfigureStepLimit = std::chrono::minutes(2);
// How long a configure that the lock holds must stay before project(): a configure that goes on prints the
// compiler identification of project() within seconds.
constexpr auto kHeldConfigureWindow = std::chrono::seconds(10);
// How often the test looks at the configure's state.
constexpr auto kConfigurePollPeriod = std::chrono::milliseconds(20);

// An IDE's configure of the workspace at `root`, on a thread of its own, so the test thread can hold the lock.
struct IdeConfigure
{
    std::atomic<bool> WaitLineSeen{false};
    std::atomic<bool> ProjectStarted{false};
    GameEngine::ShellProcessResult Result;
};

void RunIdeConfigure(const tu::ModuleBuildConfigValues& kv, const ns::NativeBuildConfig& config, const fs::path& root,
                     IdeConfigure& configure)
{
    GameEngine::ProcessLaunch launch;
    launch.Executable = tu::ModuleBuildConfigValue(kv, "cmake");
    launch.Arguments = {"-S", GameEngine::PathToUtf8(root), "-B", GameEngine::PathToUtf8(root / "ide"),
                        "-D" + std::string(ns::kActiveDirCacheVariable) + "=" + GameEngine::PathToUtf8(config.ActiveDir),
                        "-DGAMEENGINE_SDK_DIR=" + GameEngine::PathToUtf8(config.SdkRoot)};
    GameEngine::CancellableShellProcess process;
    configure.Result = process.Run(launch, [] { return false; }, [&configure](const std::string& line) {
        if (line.find("Another build of this project is running") != std::string::npos)
            configure.WaitLineSeen = true;
        if (line.find("compiler identification") != std::string::npos)
            configure.ProjectStarted = true;
    });
    configure.ProjectStarted = true;
}

template <typename Predicate> void WaitWhileNot(Predicate predicate, std::chrono::steady_clock::duration limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!predicate() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(kConfigurePollPeriod);
}
} // namespace

// A configure of the generated workspace that an IDE starts takes the build lock: while a build holds it,
// the configure prints the wait line and does not reach project(), and it ends normally when the build ends.
TEST(NativeBuildLock, AConfigureWaitsWhileABuildRuns)
{
#if !defined(_WIN32)
    GTEST_SKIP() << "CMake's file(LOCK) takes an fcntl lock on macOS and Linux and the engine's lock an flock lock, "
                    "which do not exclude each other; the step for those platforms makes them one kind";
#else
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "lk"; // short: MAX_PATH
    std::error_code ec;
    fs::remove_all(root, ec);
    const ns::NativeBuildConfig config = MakeWorkspaceConfig(kv, root, "LockProbe");
    WriteFixtureFile(config.SourceDir / "Probe.cpp", "int GeLockProbe() { return 1; }\n");
    bool changed = false;
    std::string error;
    ASSERT_FALSE(ns::UserProjectGenerator::Generate(config, changed, error).empty()) << error;
    fs::create_directories(config.ActiveDir, ec);
    auto build = std::make_unique<GameEngine::FileSystem::ScopedFileLock>(config.ActiveDir /
                                                                          ns::kNativeBuildLockFileName);
    ASSERT_TRUE(build->IsLocked()) << build->FailureReason();

    IdeConfigure configure;
    std::thread configureThread(RunIdeConfigure, std::cref(kv), std::cref(config), std::cref(root), std::ref(configure));
    WaitWhileNot([&configure] { return configure.WaitLineSeen || configure.ProjectStarted; }, kConfigureStepLimit);
    WaitWhileNot([&configure] { return configure.ProjectStarted.load(); }, kHeldConfigureWindow);
    const bool wentOnWhileLocked = configure.ProjectStarted;
    build.reset();
    configureThread.join();

    EXPECT_TRUE(configure.WaitLineSeen) << "the configure printed no wait line:\n" << configure.Result.output;
    EXPECT_FALSE(wentOnWhileLocked) << "the configure went on while a build held the lock:\n" << configure.Result.output;
    EXPECT_EQ(configure.Result.exitCode, 0) << configure.Result.output;
#endif
}

// Build in an IDE builds the editor's tree through the presets that the editor wrote. The editor's next
// pass has no work to compile and loads the copy that the IDE's build stamped.
TEST(NativeUserModuleBuildLoad, ABuildFromOutsideIsLoadedByTheNextPass)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "ob"; // short: MAX_PATH
    std::error_code ec;
    fs::remove_all(root, ec);
    const ns::NativeBuildConfig config = MakeWorkspaceConfig(kv, root, "OutsideProbe");
    WriteFixtureFile(config.SourceDir / "Probe.cpp", "int GeOutsideProbe() { return 1; }\n");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& r) { results.push_back(r); });
    manager.SetBuildConfig(config);
    RebuildUntilCompleted(manager, results, 1);
    ASSERT_EQ(results.size(), 1u) << "the editor's build did not complete";
    ASSERT_TRUE(results[0].Success()) << results[0].Error << "\n" << results[0].Output;
    ASSERT_TRUE(fs::exists(root / "CMakeUserPresets.json", ec)) << "the editor wrote no presets";

    WriteFixtureFile(config.SourceDir / "Probe.cpp", "int GeOutsideProbe() { return 2; }\n");
    const GameEngine::ShellProcessResult outside = BuildThroughThePreset(kv, root);
    ASSERT_EQ(outside.exitCode, 0) << outside.output << "\n--- standard error (end) ---\n" << outside.stderrTail;
    const fs::path outsideCopy = ns::ReadModuleStamp(config.ActiveDir, config.ModuleName);
    ASSERT_NE(outsideCopy, results[0].LoadedModulePath) << "the outside build stamped no new copy";

    RebuildUntilCompleted(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the editor's pass after the outside build did not complete";
    ASSERT_TRUE(results[1].Success()) << results[1].Error << "\n" << results[1].Output;
    EXPECT_EQ(results[1].LoadedModulePath, outsideCopy);
    EXPECT_NE(results[1].Output.find("no work to do"), std::string::npos)
        << "the editor compiled again after the outside build:\n" << results[1].Output;
    EXPECT_EQ(manager.ModuleLoadGeneration("OutsideProbe"), 2u);
}

// The scanner is a step of the build, so a component added in a header registers when an IDE builds: the
// IDE's build compiles its registration, and the editor loads that build.
TEST(NativeUserModuleBuildLoad, ANewComponentRegistersWhenTheBuildStartsOutside)
{
    const auto kv = LoadConfigOrFail();
    ASSERT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "oc"; // short: MAX_PATH
    std::error_code ec;
    fs::remove_all(root, ec);
    ns::NativeBuildConfig config = MakeWorkspaceConfig(kv, root, "OutsideComponents");
    config.ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
    WriteFixtureFile(config.SourceDir / "Charge.h",
                     "#pragma once\n#include <GameSDK/GameSDK.h>\n"
                     "namespace outside { struct OutsideCharge : ECS::ComponentBase { float Amount = 1.0f; }; }\n");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& r) { results.push_back(r); });
    manager.SetBuildConfig(config);
    RebuildUntilCompleted(manager, results, 1);
    ASSERT_EQ(results.size(), 1u) << "the editor's build did not complete";
    ASSERT_TRUE(results[0].Success()) << results[0].Error << "\n" << results[0].Output;
    ASSERT_NE(ge::ComponentFieldRegistry::FindByName("OutsideCharge"), 0u);
    EXPECT_EQ(ge::ComponentFieldRegistry::FindByName("OutsideEnergy"), 0u);

    WriteFixtureFile(config.SourceDir / "Energy.h",
                     "#pragma once\n#include <GameSDK/GameSDK.h>\n"
                     "namespace outside { struct OutsideEnergy : ECS::ComponentBase { float Level = 3.0f; }; }\n");
    const GameEngine::ShellProcessResult outside = BuildThroughThePreset(kv, root);
    ASSERT_EQ(outside.exitCode, 0) << outside.output << "\n--- standard error (end) ---\n" << outside.stderrTail;
    const fs::path outsideCopy = ns::ReadModuleStamp(config.ActiveDir, config.ModuleName);
    EXPECT_NE(ReadFileBytes(outsideCopy).find("OutsideEnergy"), std::string::npos)
        << "the outside build did not compile the registration of the new component";

    RebuildUntilCompleted(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the editor's pass after the outside build did not complete";
    ASSERT_TRUE(results[1].Success()) << results[1].Error << "\n" << results[1].Output;
    EXPECT_EQ(results[1].LoadedModulePath, outsideCopy);
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("OutsideEnergy"), 0u)
        << "the component that the outside build compiled did not register";
}

// P3 prebuilt package binaries: build a module once, stage its DLL as the
// package's fingerprint-keyed prebuilt (+ engine_abi marker), then drive a
// fresh config whose ONLY module source is the prebuilt — it must load and
// register with no cmake configure/compile at all.
TEST(NativeUserModuleBuildLoad, PrebuiltPackageBinaryLoadsWithoutBuild)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "pbt";
    std::error_code ec;
    fs::remove_all(root, ec); // clean slate each run

    // Author side: build the package module from source once.
    ns::NativeBuildConfig authorCfg = MakeBaseConfig(kv, root / "a", "Native");
    authorCfg.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    authorCfg.ModuleName = "PbtPack";
    fs::create_directories(authorCfg.SourceDir, ec);
    ASSERT_FALSE(ec);
    {
        std::ofstream src(authorCfg.SourceDir / "PbtProbe.cpp", std::ios::trunc);
        ASSERT_TRUE(src.is_open());
        src << "#include <GameSDK/GameSDK.h>\n"
            << "namespace ge_p3 { struct PbtProbe { int Fingerprints = 8; }; }\n"
            << "GE_REGISTER_COMPONENT(ge_p3::PbtProbe, Fingerprints);\n";
    }

    ns::NativeScriptManager author;
    ASSERT_TRUE(author.Initialize(nullptr));
    ns::NativeBuildResult built;
    RunAndExpectSuccess(author, authorCfg, &built);
    ASSERT_FALSE(built.LoadedModulePath.empty());

    // Stage the built DLL as the package's shipped prebuilt: the exact layout
    // the manifest `prebuilt` dir ships — Binaries/<platform-fp>/<Module>.dll
    // plus the engine_abi marker for the consuming engine.
    const fs::path prebuiltRoot = root / "pkg" / "Binaries";
    const fs::path platformDir =
        prebuiltRoot / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint());
    fs::create_directories(platformDir, ec);
    ASSERT_FALSE(ec);
    const fs::path prebuiltDll = platformDir / ns::PrebuiltModuleFileName("PbtPack");
    fs::copy_file(built.LoadedModulePath, prebuiltDll, fs::copy_options::overwrite_existing, ec);
    ASSERT_FALSE(ec);

    // Consumer side: fresh config, NO sources on disk, prebuilt only. The
    // marker is computed for the consumer config (same engine identity).
    ns::NativeBuildConfig consumerCfg = MakeBaseConfig(kv, root / "c", "Native");
    consumerCfg.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    consumerCfg.ModuleName = "PbtPack";
    consumerCfg.PrebuiltDir = prebuiltRoot;
    ASSERT_TRUE(ns::WriteEngineAbiMarker(platformDir, ns::ComputeEngineAbiDigest(consumerCfg)));

    ns::NativeScriptManager consumer;
    ASSERT_TRUE(consumer.Initialize(nullptr));
    const ns::NativeBuildResult result = consumer.BuildAndLoad(consumerCfg);
    ASSERT_TRUE(result.Success()) << result.Error;
    EXPECT_TRUE(result.Loaded);
    EXPECT_TRUE(result.Registered);
    EXPECT_FALSE(result.Configured) << "prebuilt load must not run cmake configure";
    EXPECT_FALSE(result.Compiled) << "prebuilt load must not compile anything";
    EXPECT_EQ(result.LoadedModulePath, prebuiltDll);
    EXPECT_FALSE(fs::exists(consumerCfg.BuildDir)) << "no build dir may be created";
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("PbtProbe"), 0u);
}

// A prebuilt whose engine_abi marker names a different engine is refused and
// the module falls back to building from source (loudly, not silently).
TEST(NativeUserModuleBuildLoad, PrebuiltMarkerMismatchFallsBackToSourceBuild)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "pbm";
    std::error_code ec;
    fs::remove_all(root, ec); // clean slate each run

    ns::NativeBuildConfig config = MakeBaseConfig(kv, root / "m", "Native");
    config.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    config.ModuleName = "PbtStale";
    fs::create_directories(config.SourceDir, ec);
    ASSERT_FALSE(ec);
    {
        std::ofstream src(config.SourceDir / "PbtStaleProbe.cpp", std::ios::trunc);
        ASSERT_TRUE(src.is_open());
        src << "#include <GameSDK/GameSDK.h>\n"
            << "namespace ge_p3 { struct PbtStaleProbe { int Value = 1; }; }\n"
            << "GE_REGISTER_COMPONENT(ge_p3::PbtStaleProbe, Value);\n";
    }

    // Prebuilt dir with the right platform layout but a stale engine marker;
    // the DLL bytes are garbage — they must never be loaded.
    const fs::path prebuiltRoot = root / "pkg" / "Binaries";
    const fs::path platformDir =
        prebuiltRoot / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint());
    fs::create_directories(platformDir, ec);
    {
        std::ofstream fake(platformDir / ns::PrebuiltModuleFileName("PbtStale"),
                           std::ios::binary | std::ios::trunc);
        fake << "not a real module";
    }
    ASSERT_TRUE(ns::WriteEngineAbiMarker(platformDir, "another-engine-entirely"));
    config.PrebuiltDir = prebuiltRoot;

    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    const ns::NativeBuildResult result = mgr.BuildAndLoad(config);
    ASSERT_TRUE(result.Success()) << result.Error;
    EXPECT_TRUE(result.Compiled) << "mismatched prebuilt must fall back to the source build";
    EXPECT_TRUE(result.Registered);
    EXPECT_NE(result.LoadedModulePath.parent_path(), platformDir) << "the refused prebuilt was loaded";
    EXPECT_NE(result.LoadedModulePath.filename().generic_string().find("PbtStale"), std::string::npos);
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("PbtStaleProbe"), 0u);
}

// Every Editor harness fixture whose Assets hold native sources builds them with the module build that
// the Editor runs before play mode. An engine API change that breaks a fixture script fails here.
TEST(NativeUserModuleBuildLoad, EveryEditorHarnessFixtureBuildsItsNativeScripts)
{
    const auto kv = LoadConfigOrFail();
    ASSERT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";
    const fs::path fixturesRoot = GameEngine::TestPaths::StagedRoot() / "Tests" / "EditorHarness";

    std::vector<fs::path> fixtures;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(fixturesRoot, ec))
        if (entry.is_directory() && ns::HasWatchedNativeSource(entry.path() / "Assets"))
            fixtures.push_back(entry.path());
    ASSERT_FALSE(ec) << "cannot list " << fixturesRoot.string() << ": " << ec.message();
    ASSERT_FALSE(fixtures.empty()) << "no harness fixture with native sources under " << fixturesRoot.string();
    std::sort(fixtures.begin(), fixtures.end());

    for (std::size_t i = 0; i < fixtures.size(); ++i)
    {
        const std::string name = fixtures[i].filename().string();
        SCOPED_TRACE("Editor harness fixture " + name);
        const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "harness" / name;
        // The Editor's configuration: the project's Assets with the component and system scanner.
        ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
        config.ModuleName = "HarnessFixture" + std::to_string(i);
        config.ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
        config.DetectBase = "ComponentBase";
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
        fs::copy(fixtures[i] / "Assets", config.SourceDir, fs::copy_options::recursive, ec);
        ASSERT_FALSE(ec) << "cannot copy the Assets of " << name << ": " << ec.message();

        ns::NativeScriptManager manager;
        ASSERT_TRUE(manager.Initialize(nullptr));
        RunAndExpectSuccess(manager, config);
    }
}

// A script build goes on past a failed unit: each unit below fails to compile, and the summary counts
// each one. A build that stops at its first failure ends only the units in flight, at most Ninja's
// default job count (the cores plus two), so the count of units is above it.
TEST(NativeUserModuleBuildLoad, AFailedBuildCountsEveryBrokenUnit)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "keepgoing";
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
    config.ModuleName = "KeepGoingProbe";
    std::error_code ec;
    fs::remove_all(root, ec);
    constexpr unsigned kUnitsAboveTheJobCount = 8;
    const unsigned cores = std::thread::hardware_concurrency();
    const unsigned ninjaJobs = (cores > 2 ? cores : 2) + 2;
    const unsigned units = ninjaJobs + kUnitsAboveTheJobCount;
    for (unsigned unit = 0; unit < units; ++unit)
        WriteFixtureFile(config.SourceDir / "Scripts" / ("Broken" + std::to_string(unit) + ".cpp"),
                         "#error this unit does not compile\n");

    // A job system, as the Editor has: on Windows the search for Ninja runs only on a job.
    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    const ns::NativeBuildResult result = manager.BuildAndLoad(config);
    ASSERT_FALSE(result.Success()) << "a build of broken units succeeded";
    if (result.Output.find("FAILED: ") == std::string::npos)
        GTEST_SKIP() << "the build ran without Ninja, which alone names each failed unit: " << result.Error;
    const std::string count = std::to_string(units);
    EXPECT_NE(result.Error.find(count + " units failed, with " + count + " errors"), std::string::npos)
        << result.Error;
}
