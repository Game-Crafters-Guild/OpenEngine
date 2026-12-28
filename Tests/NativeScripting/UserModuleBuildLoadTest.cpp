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

#include "Assets/Parsers/SceneAssetParser.h"
#include "Core/ApplicationPaths.h"
#include "Core/Engine.h"
#include "Engine/Build/CancellableShellProcess.h" // Build in an IDE: cmake --build --preset
#include "Engine/Build/EditorOnlyComponentNames.h"
#include "Platform/Process.h"                       // ProcessLaunch::Environment
#include "FileSystem/ScopedFileLock.h"            // a build that holds the build lock
#include "AIECS/AiRegistry.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentLayoutReloadMigrator.h" // the editor's bracket of a module load
#include "ECS/Component/ComponentMigration.h" // ComponentLayoutChange
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/World.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderServices.h"
#include "Events/Event.h" // EventSubscription
#include "JobSystem/WorkStealingThreadPool.h" // drives the async build path (B9 deferral test)
#include "NativeScripting/BuildCacheRecord.h" // the record of a packaged game
#include "NativeScripting/EngineBuildIdentity.h" // the running configuration's module cache
#include "NativeScripting/MsvcToolchain.h"       // one search for the whole process
#include "NativeScripting/NativeBuildConfig.h"
#include "NativeScripting/NativeScriptManager.h"
#include "NativeScripting/NativeSourceTree.h" // HasWatchedNativeSource: the Editor's gate for a module build
#include "NativeSourceTree.h"                 // private: ReadIncludedFileList
#include "UserSystem/UserSystemTypes.h"       // private: RegisteredUserSystemTypes
#include "NativeScripting/PrebuiltModuleBinaries.h" // P3 fingerprint-keyed prebuilt layout
#include "NativeScripting/SdkManifest.h" // ReadSdkInterface
#include "NativeScripting/ToolchainFingerprint.h"
#include "NativeScripting/UserSystemRegistry.h" // per-module registration asserts (P1)
#include "NativeScripting/UserProjectGenerator.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/SceneIO.h"
#include "TerrainECS/TerrainService.h"
#include "Types/PathUtils.h"

#include "../ModuleBuildConfigFile.h"
#include "FakeModule.h"
#include "../ScopedReadOnlyFile.h"
#include "../TestTempDir.h"
#include "../WatchedFileEvents.h" // WaitUntilWatchingIsArmed
#include "EngineLogCapture.h"
#include "StagedTestPaths.h"
#include "TemporaryWorkspaceEngineFixture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <share.h> // _SH_DENYRW
#endif

namespace ns = GameEngine::NativeScripting;
namespace tu = GameEngine::TestUtils;
namespace ge = GameEngine::ECS;
namespace fs = std::filesystem;

namespace
{
void WriteFixtureFile(const fs::path& file, const char* text)
{
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::trunc) << text;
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

#if defined(_WIN32)
// Configures an empty project in `folder` and adds what CMake found out about the compilers to the captured compiler
// environment, as a toolchain file. Each Ninja build of this process gets that environment, so a new build folder does
// not check the compilers again.
void ShareTheCompilerCheck(const ns::MsvcToolchain& toolchain, const fs::path& folder)
{
    const auto kv = LoadConfigOrFail();
    WriteFixtureFile(folder / "CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.25)
project(CompilerCheck LANGUAGES CXX C)
set(includes "")
foreach(language IN ITEMS C CXX RC)
    string(APPEND includes "include(\"${CMAKE_PLATFORM_INFO_DIR}/CMake${language}Compiler.cmake\")\n")
endforeach()
file(WRITE "${CMAKE_SOURCE_DIR}/toolchain.cmake" "${includes}")
)");
    GameEngine::ProcessLaunch launch;
    launch.Executable = tu::ModuleBuildConfigValue(kv, "cmake");
    launch.Arguments = {"-G", "Ninja", "-S", GameEngine::PathToUtf8(folder), "-B", GameEngine::PathToUtf8(folder / "build"),
                        "-DCMAKE_MAKE_PROGRAM=" + GameEngine::PathToUtf8(toolchain.NinjaExe()),
                        "-DCMAKE_BUILD_TYPE=" + tu::ModuleBuildConfigValue(kv, "config")};
    launch.Environment = toolchain.CompilerEnvironment();
    GameEngine::CancellableShellProcess process;
    const GameEngine::ShellProcessResult result = process.Run(launch, [] { return false; }, [](const std::string&) {});
    ASSERT_EQ(result.exitCode, 0) << result.startError << result.stderrTail;
    std::ofstream(toolchain.EnvBatch(), std::ios::app)
        << "set \"CMAKE_TOOLCHAIN_FILE=" << GameEngine::PathToUtf8(folder / "toolchain.cmake") << "\"\n";
}
#endif

// One search for the toolchain for the whole process. The search starts real processes for seconds, on a busy PC for more
// than a minute, and each row has a manager that would start its own.
// A manager with a job pool builds with the Ninja that this search found, as the editor does.
class OneToolchainSearch : public ::testing::Environment
{
public:
    void SetUp() override
    {
        m_Toolchain.WarmAsync(&m_Pool, m_Cache.Path());
        m_Toolchain.WaitForDetection([] { return false; });
#if defined(_WIN32)
        if (m_Toolchain.NinjaReady())
            ShareTheCompilerCheck(m_Toolchain, m_Cache.Path() / "CompilerCheck");
#endif
        const ns::ToolchainSearchResult found{.NinjaExe = m_Toolchain.NinjaExe(), .EnvBatch = m_Toolchain.EnvBatch()};
        ns::MsvcToolchain::SetSearchForTests([found](const std::function<bool()>&) { return found; });
    }
    void TearDown() override
    {
        ns::MsvcToolchain::SetSearchForTests({});
        m_Toolchain.JoinWarm();
    }

private:
    tu::ScopedTempDir m_Cache{tu::MakeUniqueTempDirectory("ge_umbl_toolchain")};
    JobSystem::WorkStealingThreadPool m_Pool{1};
    ns::MsvcToolchain m_Toolchain;
};

[[maybe_unused]] ::testing::Environment* const kOneToolchainSearch =
    ::testing::AddGlobalTestEnvironment(new OneToolchainSearch);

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
    config.EngineInterfaceHeader = tu::ModuleBuildConfigValue(kv, "interface");
    config.Interface = ns::ReadSdkInterface(config.EngineInterfaceHeader).value_or(ns::SdkInterface{});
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

// A package module DoorCore with a public folder Include, and a project module that can include the headers of it.
struct ProjectWithAPackage
{
    ns::NativeBuildConfig Package;
    ns::NativeBuildConfig Project;
};

ProjectWithAPackage MakeProjectWithAPackage(const tu::ModuleBuildConfigValues& kv, const fs::path& root)
{
    std::error_code ec;
    fs::remove_all(root, ec);
    ProjectWithAPackage modules{MakeBaseConfig(kv, root / "sc", "Native"), MakeBaseConfig(kv, root / "pj", "Assets")};
    ns::NativeBuildConfig& package = modules.Package;
    package.PackageRootDir = root / "sc";
    package.ModuleName = "DoorCore";
    package.PublicIncludeDirs = {package.SourceDir / "Include"};
    modules.Project.Dependencies = {ns::NativeModuleDependency{"DoorCore", "door-core", package.SourceDir, package.PackageRootDir,
                                                               package.PublicIncludeDirs}};
    EXPECT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";
    for (ns::NativeBuildConfig* config : {&modules.Package, &modules.Project})
    {
        config->ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
        config->DetectBase = "ComponentBase";
    }
    return modules;
}

// The enumerator names that the inspector shows for a field and that a scene saves.
std::vector<std::string> NamesOfField(std::string_view component, std::string_view fieldName)
{
    std::vector<std::string> names;
    if (const ge::FieldInfo* field = ge::ComponentFieldRegistry::FindField(ge::ComponentFieldRegistry::FindByName(component), fieldName))
        for (const ge::EnumNameValue& enumerator : field->EnumNames)
            names.emplace_back(enumerator.Name);
    return names;
}

// A module manager with the engine's cleanup of the component registries (EngineCore::Initialize): what a refused load
// registered goes before its library closes. Else a later test reads a field table of the closed library and crashes.
class CleaningScriptManager : public ns::NativeScriptManager
{
    GameEngine::EventSubscription m_Purge =
        AddModuleRegistrationPurgeHandler([](std::string_view moduleId, std::uint64_t generation) {
            ge::ComponentRegistry::PurgeModuleComponents(moduleId, generation);
            ge::ComponentFieldRegistry::PurgeModuleFieldTables(moduleId, generation);
            ge::ComponentFactory::PurgeModuleTypes(moduleId, generation);
        });
};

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

    // No job pool: on Windows this row builds with the Visual Studio generator.
    CleaningScriptManager mgr;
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
    // RELATIVE record. The Player-side loader must accept the package — and
    // refuse it when its module is built for another engine version, whose
    // classes can have other layouts. Reuses this test's real DLL instead of
    // paying for another cmake build.
    const fs::path builtDll = buildResult.LoadedModulePath;
    ASSERT_FALSE(builtDll.empty());
    const fs::path pkgRoot = root / "packaged-game";
    const fs::path pkgScripts = pkgRoot / "NativeScripts";
    fs::create_directories(pkgScripts, ec);
    const std::string dllName = builtDll.filename().string();
    fs::copy_file(builtDll, pkgScripts / dllName, fs::copy_options::overwrite_existing, ec);
    ASSERT_FALSE(ec) << "failed to stage built DLL into the packaged layout: " << ec.message();
    ASSERT_TRUE(ns::WriteBuildCacheRecord(pkgScripts, ns::BuildCacheRecord{"packaged", "NativeScripts/" + dllName}));
    EXPECT_TRUE(mgr.LoadPrebuiltUserModule(pkgRoot)) << "a packaged module that is built for this engine must load";

    // A file of its own: the first one is mapped.
    const std::string otherName = "Other" + dllName;
    fs::copy_file(builtDll, pkgScripts / otherName, fs::copy_options::overwrite_existing, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(ns::Testing::ReplaceMark(pkgScripts / otherName, ns::Testing::MarkForAnotherEngine()));
    ASSERT_TRUE(ns::WriteBuildCacheRecord(pkgScripts, ns::BuildCacheRecord{"packaged", "NativeScripts/" + otherName}));
    EXPECT_FALSE(mgr.LoadPrebuiltUserModule(pkgRoot))
        << "the same module with the mark of another engine version must be refused";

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

    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    RunAndExpectSuccess(manager, config);
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("LogMacroProbe"), 0u);
}

namespace
{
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

    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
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

    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(&pool));
    RunAndExpectSuccess(mgr, config);

    const ge::ComponentTypeId id = ge::ComponentFieldRegistry::FindByName("ScannedEnergy");
    EXPECT_NE(id, 0u) << "scanned (macro-free) component not visible after load";
    EXPECT_TRUE(ge::ComponentFactory::Has(id)) << "scanned component has no factory entry";
    EXPECT_EQ(ge::ComponentFieldRegistry::Get(id).size(), 2u) << "expected fields Energy + Charges";
}

// A member that the scanner cannot read stops the build at the line of the member, because a scene would not save it. The next
// build has only forms that the scanner reads, so the table has each field.
TEST(NativeUserModuleBuildLoad, AMemberThatTheScannerCannotReadStopsTheBuildAtItsLine)
{
    const auto kv = LoadConfigOrFail();
    ASSERT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "unread";
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
    config.ModuleName = "UnreadMembers";
    config.ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
    config.DetectBase = "ComponentBase";
    std::error_code ec;
    fs::remove_all(root, ec);
    // No job pool: on Windows this row builds with the Visual Studio generator.
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));

    WriteFixtureFile(config.SourceDir / "Crate.h", "#pragma once\n#include <GameSDK/Component.h>\n#define FIELD(Type, Name) Type Name\n"
                                                   "struct UnreadCrate : ECS::ComponentBase\n{\n    float Mass = 1.0f;\n"
                                                   "    FIELD(float, Height);\n};\n");
    std::vector<std::string> errors;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
        const ns::NativeBuildResult result = manager.BuildAndLoad(config);
        Logger::Log::Flush();
        EXPECT_FALSE(result.Success()) << result.Output;
    }
    const bool saysTheFix = std::ranges::any_of(errors, [](const std::string& line) {
        return line.find("Crate.h:7: when this line is in a component, the scanner cannot read one of its members") != std::string::npos;
    });
    EXPECT_TRUE(saysTheFix) << (errors.empty() ? "no error in the log" : errors.front());

    WriteFixtureFile(config.SourceDir / "Crate.h",
                     "#pragma once\n#include <GameSDK/Component.h>\nenum class Slot { Left, Right, Count };\n"
                     "struct UnreadCrate : ECS::ComponentBase\n{\n    float Mass = 1.0f;\n    UnreadCrate() = default;\n"
                     "    explicit UnreadCrate(float mass) : Mass{mass} {}\n    float Height = 1.0f;\n"
                     "    int Items[static_cast<int>(Slot::Count)] = {};\n    alignas(16) float Weight = 1.0f;\n};\n");
    RunAndExpectSuccess(manager, config);
    std::vector<std::string> names;
    for (const ge::FieldInfo& field : ge::ComponentFieldRegistry::Get(ge::ComponentFieldRegistry::FindByName("UnreadCrate")))
        names.emplace_back(field.Name);
    EXPECT_EQ(names, (std::vector<std::string>{"Mass", "Height", "Items", "Weight"}));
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
    CleaningScriptManager mgr;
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
    CleaningScriptManager mgr;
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
            << "static bool s_regProjectPing = GameEngine::NativeScripting::RegisterUserSystemType(\n"
            << "    ECS::DescribeUserSystem<ge_p1::ProjectPingSystem>(\"ProjectPingSystem\"));\n";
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
            << "static bool s_regOceanPong = GameEngine::NativeScripting::RegisterUserSystemType(\n"
            << "    ECS::DescribeUserSystem<ge_p1::OceanPongSystem>(\"" << systemName << "\"));\n";
    };
    writePackageSource("OceanPongSystem");

    const auto countByModule = [](const std::string& moduleId) {
        size_t n = 0;
        for (const ns::RegisteredUserSystemType& registered : ns::RegisteredUserSystemTypes())
            if (registered.Module.ModuleId == moduleId)
                ++n;
        return n;
    };

    ns::ClearUserSystems();
    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(&pool));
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
    for (const ns::RegisteredUserSystemType& registered : ns::RegisteredUserSystemTypes())
        if (std::string_view(registered.Type.Name) == "OceanPongSystemV2")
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
    CleaningScriptManager manager;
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

// The sources of a package can sit at its root, beside its tests and its .Cache. The tests register nothing in the game. A
// GE_REGISTER_ line in a compiled file, or in a header of a folder that the build leaves out, takes the place of the generated
// registration, and the scan runs again when that file goes.
TEST(NativeUserModuleBuildLoad, APackageWithItsSourcesAtItsRootKeepsItsComponentsInEachBuild)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "rtp"; // short: MAX_PATH
    std::error_code ec;
    fs::remove_all(root, ec);
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Source");
    config.SourceDir = root;
    config.PackageRootDir = root;
    config.ProjectDir = root / ".Cache" / "project";
    config.BuildDir = root / ".Cache" / "build";
    config.ActiveDir = root / ".Cache" / "active";
    config.ModuleName = "RootPackage";
    ASSERT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";
    config.ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
    config.DetectBase = "ComponentBase";
    WriteFixtureFile(root / "Include" / "RootLamp.h",
                     "#pragma once\n#include <GameSDK/Component.h>\nstruct RootLamp : ECS::ComponentBase { float Power; };\n");
    WriteFixtureFile(root / "Include" / "RootDoor.h",
                     "#pragma once\n#include <GameSDK/Component.h>\nstruct RootDoor : ECS::ComponentBase { float Angle; float Cache; };\n");
    // No other file includes this header. Its two macros are on the same lines as those of RootGateTable.h, and the generated
    // unit includes both headers.
    WriteFixtureFile(root / "Include" / "RootHinge.h",
                     "#pragma once\n#include <GameSDK/GameSDK.h>\nstruct RootHinge : ECS::ComponentBase { float Angle; float Cache; };\n"
                     "GE_REGISTER_COMPONENT(RootHinge, Angle);\nGE_REFLECT_FIELD_TOOLTIP(RootHinge, Angle, \"hinge\");\n");
    const fs::path doorSource = root / "Source" / "RootDoor.cpp";
    WriteFixtureFile(doorSource, "#include <GameSDK/GameSDK.h>\n#include \"../Include/RootDoor.h\"\nGE_REGISTER_COMPONENT(RootDoor, Angle);\n");
    // Two compiled files include the header with the macro, and the build leaves out its folder.
    WriteFixtureFile(root / "Include" / "RootGate.h",
                     "#pragma once\n#include <GameSDK/Component.h>\nstruct RootGate : ECS::ComponentBase { float Angle; float Cache; };\n");
    WriteFixtureFile(root / "Generated" / "RootGateTable.h",
                     "#pragma once\n#include <GameSDK/GameSDK.h>\n#include \"../Include/RootGate.h\"\n"
                     "GE_REGISTER_COMPONENT(RootGate, Angle);\nGE_REFLECT_FIELD_TOOLTIP(RootGate, Angle, \"gate\");\n");
    WriteFixtureFile(root / "Source" / "RootGate.cpp", "#include \"../Generated/RootGateTable.h\"\n");
    WriteFixtureFile(root / "Source" / "RootGateTwo.cpp", "#include \"../Generated/RootGateTable.h\"\n");
    WriteFixtureFile(root / "Tests" / "RootLampTests.cpp",
                     "#include <GameSDK/GameSDK.h>\n#include \"../Include/RootLamp.h\"\nGE_REGISTER_COMPONENT(RootLamp, Power);\n");
    WriteFixtureFile(root / "Tests" / "RootFake.h",
                     "#pragma once\n#include <GameSDK/GameSDK.h>\n#include <GameSDK/System.h>\n"
                     "struct RootFake : ECS::ComponentBase { float Value; };\n"
                     "struct RootFakeSystem : ECS::SystemBase { void OnUpdate(ECS::World&, float) {} };\n");
    const auto hasField = [](std::string_view component, std::string_view field) {
        return ge::ComponentFieldRegistry::FindField(ge::ComponentFieldRegistry::FindByName(component), field) != nullptr;
    };

    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    ASSERT_NO_FATAL_FAILURE(RunAndExpectSuccess(manager, config));
    EXPECT_TRUE(hasField("RootLamp", "Power"));
    EXPECT_TRUE(hasField("RootHinge", "Angle"));
    EXPECT_FALSE(hasField("RootHinge", "Cache")) << "the macro and the scan both registered it";
    EXPECT_TRUE(hasField("RootDoor", "Angle"));
    EXPECT_FALSE(hasField("RootDoor", "Cache")) << "the macro and the scan both registered it";
    EXPECT_TRUE(hasField("RootGate", "Angle"));
    EXPECT_FALSE(hasField("RootGate", "Cache")) << "the macro and the scan both registered it";
    for (const auto& [component, tooltip] : {std::pair{"RootHinge", "hinge"}, std::pair{"RootGate", "gate"}})
    {
        const auto* angle = ge::ComponentFieldRegistry::FindField(ge::ComponentFieldRegistry::FindByName(component), "Angle");
        ASSERT_NE(angle, nullptr) << component;
        EXPECT_EQ(angle->Tooltip, tooltip);
    }
    EXPECT_FALSE(hasField("RootFake", "Value")) << "the game has a component of the tests";
    EXPECT_FALSE(std::ranges::any_of(ns::RegisteredUserSystemTypes(), [](const ns::RegisteredUserSystemType& registered) {
        return std::string_view(registered.Type.Name) == "RootFakeSystem";
    })) << "the game runs a system of the tests";

    // The same size: a size that no layout migrator took over would show in the migration of a later test.
    WriteFixtureFile(root / "Include" / "RootLamp.h",
                     "#pragma once\n#include <GameSDK/Component.h>\nstruct RootLamp : ECS::ComponentBase { float Range; };\n");
    ASSERT_NO_FATAL_FAILURE(RunAndExpectSuccess(manager, config));
    EXPECT_TRUE(hasField("RootLamp", "Range")) << "the second build registered no RootLamp";

    ASSERT_TRUE(fs::remove(doorSource));
    ASSERT_NO_FATAL_FAILURE(RunAndExpectSuccess(manager, config));
    EXPECT_TRUE(hasField("RootDoor", "Cache")) << "the scan did not run again after its macro went";
}

// A component of the project module has a field of an enum of a package's public header, and one of an engine enum. Both
// fields have the enumerator names. An edit of the package header, with no edit in the project, runs the project's scan
// again. The package module alone registers the component and the system of that header.
TEST(NativeUserModuleBuildLoad, AFieldHasTheNamesOfAnEnumOfAPackageHeaderAndFollowsAnEditOfIt)
{
    const auto kv = LoadConfigOrFail();
    const auto [package, project] =
        MakeProjectWithAPackage(kv, fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "en"); // short: MAX_PATH
    const fs::path doorHeader = package.PublicIncludeDirs.front() / "Doors" / "Door.h";
    const auto writeDoorHeader = [&doorHeader](const std::string& enumerators) {
        WriteFixtureFile(doorHeader,
                         ("#pragma once\n#include <GameSDK/GameSDK.h>\n#include <GameSDK/System.h>\nnamespace doors {\n"
                          "enum class DoorState : std::uint8_t { " + enumerators + " };\n"
                          "struct SharedDoor : ECS::ComponentBase { DoorState State = DoorState::Shut; };\n"
                          "struct SharedDoorSystem : ECS::SystemBase { void OnUpdate(ECS::World&, float) {} };\n}\n").c_str());
    };
    writeDoorHeader("Shut, Open");
    WriteFixtureFile(project.SourceDir / "Gate.h",
                     "#pragma once\n#include \"Doors/Door.h\"\n#include <Components/Rendering/Light.h>\n"
                     "struct SharedGate : ECS::ComponentBase\n{\n    doors::DoorState State = doors::DoorState::Shut;\n"
                     "    GameEngine::Components::LightType Lamp = GameEngine::Components::LightType::Point;\n};\n");

    ns::ClearUserSystems();
    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    RunAndExpectSuccess(manager, package);
    RunAndExpectSuccess(manager, project);
    EXPECT_EQ(NamesOfField("SharedGate", "State"), (std::vector<std::string>{"Shut", "Open"}));
    EXPECT_EQ(NamesOfField("SharedDoor", "State"), (std::vector<std::string>{"Shut", "Open"}));
    const std::vector<std::string> lampNames = NamesOfField("SharedGate", "Lamp");
    EXPECT_NE(std::find(lampNames.begin(), lampNames.end(), "Point"), lampNames.end()) << lampNames.size() << " name(s)";
    std::vector<std::string> modulesOfSystem;
    for (const ns::RegisteredUserSystemType& registered : ns::RegisteredUserSystemTypes())
        if (std::string_view(registered.Type.Name) == "doors::SharedDoorSystem")
            modulesOfSystem.push_back(registered.Module.ModuleId);
    EXPECT_EQ(modulesOfSystem, std::vector<std::string>{"DoorCore"});

    writeDoorHeader("Shut, Open, Locked");
    RunAndExpectSuccess(manager, project);
    EXPECT_EQ(NamesOfField("SharedGate", "State"), (std::vector<std::string>{"Shut", "Open", "Locked"}))
        << "the edit of the package header did not run the scan of the project module";
    ns::ClearUserSystems();
}

// A build while the package header is away fails, and its scan finds no enum. The header comes back with no edit in the
// project, as after a change of the branch, and the fields have their names again.
TEST(NativeUserModuleBuildLoad, AFieldGetsItsNamesBackWhenThePackageHeaderComesBack)
{
    const auto kv = LoadConfigOrFail();
    const auto [package, project] = MakeProjectWithAPackage(kv, fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "bk");
    const fs::path door = package.PublicIncludeDirs.front() / "Doors" / "Door.h";
    const fs::path away = door.parent_path().parent_path().parent_path() / "Door.away";
    WriteFixtureFile(door, "#pragma once\n#include <cstdint>\nnamespace doors { enum class DoorState : std::uint8_t { Shut, Open }; }\n");
    WriteFixtureFile(project.SourceDir / "Gate.h", "#pragma once\n#include <GameSDK/GameSDK.h>\n#include \"Doors/Door.h\"\n"
                                                   "struct ReturningGate : ECS::ComponentBase { doors::DoorState State{}; };\n");
    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    RunAndExpectSuccess(manager, project);
    ASSERT_EQ(NamesOfField("ReturningGate", "State"), (std::vector<std::string>{"Shut", "Open"}));

    fs::rename(door, away);
    EXPECT_FALSE(manager.BuildAndLoad(project).Success()) << "the build does not need the package header";
    fs::rename(away, door);
    RunAndExpectSuccess(manager, project);
    EXPECT_EQ(NamesOfField("ReturningGate", "State"), (std::vector<std::string>{"Shut", "Open"}))
        << "the return of the package header did not run the scan of the project module";
}

// The scan reads text, so it can find an enum that is not the field's type, or one with an enumerator that an #if leaves
// out. The compiler then refuses the names, and the log names each such field once. A field of the right enum keeps its
// names, also when a later macro has the name of the enum or of an enumerator.
TEST(NativeUserModuleBuildLoad, AFieldHasOnlyTheNamesOfItsOwnEnum)
{
    const auto kv = LoadConfigOrFail();
    const auto [package, project] = MakeProjectWithAPackage(kv, fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "nm");
    WriteFixtureFile(package.PublicIncludeDirs.front() / "Pack" / "Modes.h", R"(#pragma once
#include <cstdint>
#define PACK_ENUM(Name, ...) enum class Name : std::int32_t { __VA_ARGS__ }
namespace Tools
{
enum class FireMode : std::int32_t { Red, Green, Blue };
enum class Trigger : std::int32_t { Slow, Fast };
enum class Team : std::int32_t { North, South };
enum class Sight : std::int32_t { Iron, Scope };
enum class Range : std::int32_t { Far, Near };
}
namespace Pack
{
PACK_ENUM(FireMode, Off, Single, Burst);
PACK_ENUM(Range, Near, Far);
enum class Trigger : std::int32_t;
typedef std::int32_t Team;
class Sight { public: static constexpr std::int32_t Iron = 0, Scope = 1; std::int32_t Zoom = 0; };
enum class Stance : std::int32_t { Stand,
#if defined(PACK_HAS_CROUCH)
    Crouch,
#endif
    Prone };
enum class Phase : std::int32_t { Idle, Aim, Fire };
enum class Safety : std::int32_t { SAFE, ARMED };
enum Grip { OneHand, TwoHands = 4 };
enum class FieldType : std::int32_t { Grass, Stone };
enum class Yield : std::int32_t { Low, High };
}
#define ARMED 1L
#define Yield()
)");
    WriteFixtureFile(project.SourceDir / "Gun.h", R"(#pragma once
#include <GameSDK/GameSDK.h>
#include "Pack/Modes.h"
namespace Game
{
enum class Phase : std::int32_t { Night, Day, Dusk };
enum class Weather : std::int32_t { Sun,
#if defined(GAME_HAS_SNOW)
    Snow,
#endif
    Rain };
}
namespace Pack
{
struct Gun : ECS::ComponentBase
{
    FireMode ByMacro{};
    Range InOtherOrder{};
    Trigger Forward{};
    Team ByTypedef{};
    Sight ByClass{};
    Stance WithoutCrouch{};
    Phase OtherPhase{};
    Game::Weather WithoutSnow{};
    Game::Phase OwnPhase{};
    Safety Lock{};
    Safety Locks[2]{};
    Grip Hold{};
    FieldType Ground{};
    Yield Damage{};
};
}
)");
    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        RunAndExpectSuccess(manager, project);
        Logger::Log::Flush();
    }

    const auto linesOfField = [&lines](const std::string& field) {
        return std::count_if(lines.begin(), lines.end(), [&field](const std::string& line) {
            return line.find("'Pack::Gun'") != std::string::npos && line.find("'" + field + "'") != std::string::npos;
        });
    };
    for (const char* refused : {"ByMacro", "InOtherOrder", "Forward", "ByClass", "WithoutCrouch", "OtherPhase", "WithoutSnow"})
    {
        EXPECT_EQ(NamesOfField("Pack::Gun", refused), std::vector<std::string>{}) << refused;
        EXPECT_EQ(linesOfField(refused), 1) << refused;
    }
    using Names = std::vector<std::string>;
    EXPECT_EQ(NamesOfField("Pack::Gun", "OwnPhase"), (Names{"Night", "Day", "Dusk"}));
    EXPECT_EQ(NamesOfField("Pack::Gun", "Lock"), (Names{"SAFE", "ARMED"}));
    EXPECT_EQ(NamesOfField("Pack::Gun", "Locks"), (Names{"SAFE", "ARMED"}));
    EXPECT_EQ(NamesOfField("Pack::Gun", "Hold"), (Names{"OneHand", "TwoHands"}));
    EXPECT_EQ(NamesOfField("Pack::Gun", "Ground"), (Names{"Grass", "Stone"}));
    EXPECT_EQ(NamesOfField("Pack::Gun", "Damage"), (Names{"Low", "High"}));
    // The scan reads the typedef, so it knows that this field is a number.
    EXPECT_EQ(NamesOfField("Pack::Gun", "ByTypedef"), Names{});
    for (const char* right : {"ByTypedef", "OwnPhase", "Lock", "Locks", "Hold", "Ground", "Damage"})
        EXPECT_EQ(linesOfField(right), 0) << right;
}

namespace
{
// The entry of a module that the engine can refuse after the module's components registered: the registration returns
// a variable, and kIsRefused in a source of the module sets it.
constexpr const char* kRefusableEntry =
    "#include \"NativeScripting/UserModuleMark.inl\"\n"
    "int g_GeProbeRegisterResult = 0;\n"
    "extern \"C\" {\n"
    "GE_USERAPI int GE_UserModule_Register_v1(const GE_UserModuleHostApi*) { return g_GeProbeRegisterResult; }\n"
    "GE_USERAPI void GE_UserModule_Unregister_v1(const GE_UserModuleHostApi*) {}\n"
    "}\n";
constexpr const char* kIsRefused =
    "extern int g_GeProbeRegisterResult;\nint g_GeProbeRefused = g_GeProbeRegisterResult = 17;\n";

// A module at `root` with the entry above and one component: `Component` has the integer fields that WriteSource
// gives it, each 0 by default. One entity of `Placed` holds the component.
struct RefusableModule
{
    RefusableModule(const tu::ModuleBuildConfigValues& kv, const fs::path& root, const char* moduleName,
                    std::string component)
        : Config(MakeBaseConfig(kv, root, "Gameplay")), Component(std::move(component))
    {
        std::error_code ec;
        fs::remove_all(root, ec);
        Config.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
        Config.SdkEntrySource = root / "Entry.cpp";
        Config.ModuleName = moduleName;
        WriteFixtureFile(Config.SdkEntrySource, kRefusableEntry);
    }

    void WriteSource(std::initializer_list<const char*> fields, const char* refusal = "") const
    {
        std::string source = "#include <GameSDK/GameSDK.h>\nnamespace ge_refused { struct " + Component + " {";
        std::string names;
        for (const char* field : fields)
        {
            source += std::string(" int ") + field + " = 0;";
            names += std::string(", ") + field;
        }
        source += " }; }\nGE_REGISTER_COMPONENT(ge_refused::" + Component + names + ");\n" + refusal;
        WriteFixtureFile(Config.SourceDir / "Component.cpp", source.c_str());
    }

    bool IsRegistered() const { return ge::ComponentFieldRegistry::FindByName(Component) != 0; }

    // Gives `Placed` the component with `values` in its fields, in the order of the source.
    void Place(std::initializer_list<int> values)
    {
        Type = ge::ComponentFieldRegistry::FindByName(Component);
        ASSERT_NE(Type, 0u);
        Placed = World.CreateEntity();
        ASSERT_TRUE(World.SetComponentBytesImmediate(Placed, Type, values.begin(), values.size() * sizeof(int)));
    }

    // The field `name` of the component `type` of `Placed`, read through the registered field table; -1 when it has
    // none.
    int PlacedValueOf(ge::ComponentTypeId type, const char* name)
    {
        const ge::FieldInfo* field = ge::ComponentFieldRegistry::FindField(type, name);
        std::vector<std::uint8_t> bytes;
        if (!field || !World.CaptureComponentBytes(Placed, type, bytes) || bytes.size() < field->Offset + sizeof(int))
            return -1;
        int value = 0;
        std::memcpy(&value, bytes.data() + field->Offset, sizeof(value));
        return value;
    }
    int PlacedValue(const char* name) { return PlacedValueOf(Type, name); }

    ns::NativeBuildConfig Config;
    std::string Component;
    ge::World World{nullptr};
    ge::EntityHandle Placed;
    ge::ComponentTypeId Type = 0;
};

// The editor's build loop over the module of a RefusableModule: the layout migrator brackets each load.
struct RefusableModuleLoop
{
    explicit RefusableModuleLoop(RefusableModule& module)
    {
        EXPECT_TRUE(Manager.Initialize(&Pool));
        Manager.SetReloadHooks([this] { Migrator.SnapshotLayouts(); },
                               [this, &module] { (void)Migrator.MigrateChangedLayouts(module.World); });
        Manager.SetBuildCompletedCallback([this](const ns::NativeBuildResult& result) { Results.push_back(result); });
        Manager.SetBuildConfig(module.Config);
    }

    // Runs one pass over the module and returns its result.
    ns::NativeBuildResult RunPass()
    {
        Results.clear();
        RebuildUntilCompleted(Manager, Results, 1);
        EXPECT_EQ(Results.size(), 1u) << "the pass did not complete";
        return Results.empty() ? ns::NativeBuildResult{} : Results.back();
    }

    void ExpectPassLoads()
    {
        const ns::NativeBuildResult result = RunPass();
        ASSERT_TRUE(result.Success()) << result.Error << "\n" << result.Output;
    }

    void ExpectPassIsRefused()
    {
        const ns::NativeBuildResult result = RunPass();
        ASSERT_TRUE(result.Compiled) << result.Error << "\n" << result.Output;
        ASSERT_FALSE(result.Registered);
    }

    // Requests a pass and returns while its build runs: the end of a build is a task of the next Tick.
    void StartBuild()
    {
        bool started = false;
        Manager.SetBuildStartedCallback([&started] { started = true; });
        Manager.RequestRebuild();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
        while (!started && std::chrono::steady_clock::now() < deadline)
        {
            Manager.Tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        Manager.SetBuildStartedCallback({});
        ASSERT_TRUE(started);
    }

    JobSystem::WorkStealingThreadPool Pool{2};
    CleaningScriptManager Manager;
    ge::ComponentLayoutReloadMigrator Migrator;
    std::vector<ns::NativeBuildResult> Results;
};

// The field table of a component that has the integer fields `names`.
std::vector<ge::FieldInfo> IntFields(std::initializer_list<std::string_view> names)
{
    std::vector<ge::FieldInfo> fields;
    for (const std::string_view name : names)
        fields.push_back(ge::FieldInfo{name, static_cast<std::uint32_t>(fields.size() * sizeof(int)), sizeof(int),
                                       ge::FieldTypeId::Int32});
    return fields;
}

// Registers the C# component `name` with the integer fields `fields`, as the load of a script assembly does.
ge::ComponentTypeId RegisterScriptComponent(const std::string& name, const std::vector<ge::FieldInfo>& fields)
{
    const ge::ActiveRegistrationModuleScope stamp(ge::kManagedModuleId, 0);
    const std::vector<std::uint8_t> defaults(fields.size() * sizeof(int), 0);
    const ge::ComponentRegistry::ComponentInfo* registered = ge::ComponentRegistry::GetComponentInfo(name);
    const ge::ComponentTypeId type =
        ge::ComponentRegistry::RegisterBlobComponent(name, registered ? registered->Size : defaults.size());
    ge::ComponentFieldRegistry::RegisterOwned(type, fields, name);
    ge::ComponentFactory::RegisterDefaultBytes(type, defaults.data(), defaults.size(), /*addable=*/true);
    return type;
}
} // namespace

// The engine refuses a build after its component registered, and the next build loads with another layout: the placed
// component keeps its values by field name.
TEST(NativeUserModuleBuildLoad, ALoadAfterARefusedOneMigratesThePlacedComponents)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "rfm"; // short: MAX_PATH
    RefusableModule module(kv, root, "RefusedMigrate", "RefusedArmor");
    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    ge::ComponentLayoutReloadMigrator migrator; // BuildAndLoad runs no reload hook, so the test brackets each load.

    module.WriteSource({"Speed", "Armor"});
    ns::NativeBuildResult first;
    RunAndExpectSuccess(manager, module.Config, &first);
    module.Place({11, 22});

    module.WriteSource({"Armor", "Shield", "Speed"}, kIsRefused);
    migrator.SnapshotLayouts();
    const ns::NativeBuildResult refused = manager.BuildAndLoad(module.Config);
    ASSERT_TRUE(refused.Compiled) << refused.Error << "\n" << refused.Output;
    ASSERT_FALSE(refused.Registered);
    ASSERT_FALSE(module.IsRegistered());

    module.WriteSource({"Shield", "Armor", "Speed"});
    migrator.SnapshotLayouts();
    RunAndExpectSuccess(manager, module.Config);
    EXPECT_EQ(migrator.MigrateChangedLayouts(module.World), std::vector<ge::ComponentTypeId>{module.Type});
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
    EXPECT_EQ(module.PlacedValue("Shield"), 0);

    // The first image is still mapped, and a later load took its component over. A load of its file registers the
    // component of that build again.
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        ns::NativeModuleCacheDir(root, ns::EngineBuildConfiguration()) / "build",
        ns::BuildCacheRecord{"first", GameEngine::PathToUtf8(first.LoadedModulePath)}));
    migrator.SnapshotLayouts();
    ASSERT_TRUE(manager.LoadPrebuiltUserModule(root, module.Config.ModuleName));
    EXPECT_EQ(ge::ComponentFieldRegistry::Get(module.Type).size(), 2u) << "the later build's component is still registered";
    EXPECT_EQ(migrator.MigrateChangedLayouts(module.World), std::vector<ge::ComponentTypeId>{module.Type});
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
}

// The editor's build loop: the engine refuses a build, and the module's last build loads again at once, so its
// components stay registered with their placed values. Then the developer takes the edit back. A deleted file gives
// the last build's sources with their old write times, so the pass loads that build; an edit that is typed back has a
// new write time, so the pass loads it and builds. A pass with no edit loads nothing.
TEST(NativeUserModuleBuildLoad, ARefusedEditKeepsTheComponentsOfTheLastBuildUntilItIsTakenBack)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "rfb"; // short: MAX_PATH
    RefusableModule module(kv, root, "RefusedBack", "RefusedShield");
    RefusableModuleLoop loop(module);
    const auto expectRefusedBuild = [&] {
        ASSERT_NO_FATAL_FAILURE(loop.ExpectPassIsRefused());
        ASSERT_TRUE(module.IsRegistered()) << "a save now leaves the component out of the scene file";
        EXPECT_EQ(module.PlacedValue("Speed"), 11);
        EXPECT_EQ(module.PlacedValue("Armor"), 22);
        // The outcome of the build stays failed, which holds Play and an export.
        EXPECT_EQ(WaitFromExportThread(loop.Manager).FailedModules, std::vector<std::string>{module.Config.ModuleName});
    };
    const auto expectLoadedWithPlacedValues = [&] {
        ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
        EXPECT_TRUE(module.IsRegistered()) << "the load reports success, and the component is not registered";
        EXPECT_EQ(module.PlacedValue("Speed"), 11);
        EXPECT_EQ(module.PlacedValue("Armor"), 22);
    };

    module.WriteSource({"Speed", "Armor"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    module.Place({11, 22});

    const fs::path added = module.Config.SourceDir / "Refused.cpp";
    WriteFixtureFile(added, kIsRefused);
    ASSERT_NO_FATAL_FAILURE(expectRefusedBuild());
    ASSERT_TRUE(fs::remove(added));
    {
        SCOPED_TRACE("the added file is deleted");
        expectLoadedWithPlacedValues();
        EXPECT_FALSE(loop.Results.back().Compiled) << "a pass with the sources of the last build compiled them again";
        // The mapped file loads from a copy beside it. The Windows loader takes a path of at most 260 characters, so
        // the copy has no longer name than the build.
        const fs::path build = loop.Results.back().LoadedModulePath;
        for (const fs::directory_entry& file : fs::directory_iterator(build.parent_path()))
        {
            if (file.path().extension() == build.extension())
                EXPECT_LE(file.path().filename().native().size(), build.filename().native().size()) << file.path();
        }
    }
    const std::uint64_t generation = loop.Manager.ModuleLoadGeneration(module.Config.ModuleName);
    {
        SCOPED_TRACE("a pass with no edit");
        expectLoadedWithPlacedValues();
        EXPECT_EQ(loop.Manager.ModuleLoadGeneration(module.Config.ModuleName), generation);
    }

    module.WriteSource({"Armor", "Shield", "Speed"}, kIsRefused);
    ASSERT_NO_FATAL_FAILURE(expectRefusedBuild());
    module.WriteSource({"Speed", "Armor"});
    {
        SCOPED_TRACE("the edit is typed back");
        expectLoadedWithPlacedValues();
    }
}

// A build that finished during play mode is refused at play exit: the module's last build loads again, and its
// components keep their registration and their placed values.
TEST(NativeUserModuleBuildLoad, ABuildRefusedAtPlayExitKeepsTheComponentsOfTheLastBuild)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "rpx"; // short: MAX_PATH
    RefusableModule module(kv, root, "RefusedAtExit", "RefusedAtExitArmor");
    RefusableModuleLoop loop(module);
    module.WriteSource({"Speed", "Armor"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    module.Place({11, 22});

    module.WriteSource({"Armor", "Shield", "Speed"}, kIsRefused);
    loop.Results.clear();
    loop.Manager.SetHotReloadDeferred(true);
    loop.Manager.RequestRebuild();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    while (!loop.Manager.HasDeferredHotReloadPending() && loop.Results.empty() &&
           std::chrono::steady_clock::now() < deadline)
    {
        loop.Manager.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ASSERT_TRUE(loop.Manager.HasDeferredHotReloadPending()) << "the build did not finish (or failed)";
    loop.Manager.SetHotReloadDeferred(false);
    ASSERT_TRUE(loop.Manager.TriggerDeferredHotReloadIfPending());

    ASSERT_EQ(loop.Results.size(), 1u);
    EXPECT_FALSE(loop.Results.back().Registered);
    EXPECT_EQ(WaitFromExportThread(loop.Manager).FailedModules, std::vector<std::string>{module.Config.ModuleName});
    ASSERT_TRUE(module.IsRegistered());
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
}

// The last build does not load again after a refused one, because its image cannot be copied. The Log names the module
// and the cause, and the next good build registers the components with their placed values.
TEST(NativeUserModuleBuildLoad, ALastBuildThatDoesNotLoadAgainIsAnErrorInTheLog)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "rnl"; // short: MAX_PATH
    RefusableModule module(kv, root, "RefusedNoCopy", "RefusedNoCopyArmor");
    RefusableModuleLoop loop(module);
    module.WriteSource({"Speed", "Armor"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    module.Place({11, 22});

    const fs::path build = loop.Results.back().LoadedModulePath;
    std::vector<std::string> errors;
    {
#if defined(_WIN32)
        const std::unique_ptr<FILE, int (*)(FILE*)> held(_wfsopen(build.c_str(), L"rb", _SH_DENYRW), &std::fclose);
        ASSERT_TRUE(held) << "cannot hold the image of the last build";
#else
        const GameEngine::TestUtils::ScopedReadOnlyFile folder(build.parent_path()); // a copy writes to the folder
#endif
        GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
        module.WriteSource({"Armor", "Shield", "Speed"}, kIsRefused);
        ASSERT_NO_FATAL_FAILURE(loop.ExpectPassIsRefused());
        Logger::Log::Flush();
    }
    EXPECT_FALSE(module.IsRegistered());
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                  errors, "native module 'RefusedNoCopy': the engine refused the new build, and the last build does not "
                          "load again. A scene that holds the module's components cannot be saved until the module "
                          "loads. Repair the module, then save one of its source files. Reason: cannot copy "),
              1u);

    module.WriteSource({"Shield", "Armor", "Speed"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
}

#if defined(_WIN32)
// The constructor of a component uses a null pointer, which Windows reports as a failed start of the module. The first
// load of an editor and the load after an edit both refuse the build and name the line.
TEST(NativeUserModuleBuildLoad, AComponentWhoseConstructorFailsIsAnErrorThatNamesItsLine)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "rfc"; // short: MAX_PATH
    RefusableModule module(kv, root, "FailedStart", "FailedStartArmor");
    module.Config.SdkEntrySource = tu::ModuleBuildConfigValue(kv, "sdkentry");
    module.WriteSource({"Speed", "Armor"});
    const fs::path added = module.Config.SourceDir / "Added.cpp";
    const auto addTheFault = [&added](const std::string& lineFive) {
        const std::string source = "#include <GameSDK/GameSDK.h>\n"
                                   "namespace ge_refused { struct FailedStartShield {\n"
                                   "    int Value;\n"
                                   "    FailedStartShield() {\n" +
                                   lineFive +
                                   "\n    }\n"
                                   "}; }\n"
                                   "GE_REGISTER_COMPONENT(ge_refused::FailedStartShield, Value);\n";
        WriteFixtureFile(added, source.c_str());
    };
    RefusableModuleLoop loop(module);
    const auto expectTheError = [&loop] {
        ASSERT_NO_FATAL_FAILURE(loop.ExpectPassIsRefused());
        const std::string& error = loop.Results.back().Error;
        EXPECT_NE(error.find("FailedStartShield::"), std::string::npos) << error;
        EXPECT_NE(error.find("/Added.cpp(5). "), std::string::npos) << error;
        EXPECT_TRUE(error.ends_with("Repair that code, then save the file.")) << error;
        EXPECT_EQ(ge::ComponentFieldRegistry::FindByName("FailedStartShield"), 0u);
    };

    addTheFault("int* volatile target = nullptr; *target = 1; Value = 1;");
    ASSERT_NO_FATAL_FAILURE(expectTheError());
    ASSERT_NO_FATAL_FAILURE(expectTheError()); // from a copy of the file, whose image is still in the process
    EXPECT_FALSE(module.IsRegistered());
    fs::remove(added);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    module.Place({11, 22});

    // A call of a missing function has no code at the place that failed: its caller is the line. The last build stays.
    addTheFault("void (*volatile missing)() = nullptr; missing(); Value = 1;");
    ASSERT_NO_FATAL_FAILURE(expectTheError());
    EXPECT_TRUE(module.IsRegistered());
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
    fs::remove(added);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
}
#endif

// A script reload between a refused load and the next edit: it migrates its C# component itself, and the load of the
// last good build before the next build does not migrate that component again.
TEST(NativeUserModuleBuildLoad, AScriptReloadAfterARefusedLoadMigratesItsComponentOnce)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "rfs"; // short: MAX_PATH
    RefusableModule module(kv, root, "RefusedScripts", "RefusedBesideScripts");
    RefusableModuleLoop loop(module);
    module.WriteSource({"Speed", "Armor"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    module.Place({11, 22});
    const std::vector<ge::FieldInfo> oldFields = IntFields({"P", "Q"});
    const ge::ComponentTypeId scripted = RegisterScriptComponent("RefusedScriptStats", oldFields);
    const int placed[] = {5, 6};
    ASSERT_TRUE(module.World.SetComponentBytesImmediate(module.Placed, scripted, placed, sizeof(placed)));

    module.WriteSource({"Armor", "Shield", "Speed"}, kIsRefused);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassIsRefused());
    // The script reload: the C# registration of a changed layout migrates the placed components itself.
    const std::vector<ge::FieldInfo> newFields = IntFields({"Q", "R", "P"});
    ASSERT_EQ(RegisterScriptComponent("RefusedScriptStats", newFields), scripted);
    ge::World::MigrateComponentLayoutAcrossWorlds(
        module.World, ge::ComponentLayoutChange{scripted, oldFields, oldFields.size() * sizeof(int), newFields,
                                                newFields.size() * sizeof(int),
                                                std::vector<std::uint8_t>(newFields.size() * sizeof(int), 0)});
    ASSERT_EQ(module.PlacedValueOf(scripted, "P"), 5);

    module.WriteSource({"Shield", "Armor", "Speed"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    EXPECT_EQ(module.PlacedValueOf(scripted, "P"), 5);
    EXPECT_EQ(module.PlacedValueOf(scripted, "Q"), 6);
    EXPECT_EQ(module.PlacedValueOf(scripted, "R"), 0);
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
}

// Another editor of the project built the sources that are on disk and wrote the build record. This editor loads that
// build with no compile, and its placed components migrate to the layout of that build.
TEST(NativeUserModuleBuildLoad, ACachedBuildOfAnotherEditorMigratesThePlacedComponents)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "oed"; // short: MAX_PATH
    RefusableModule module(kv, root, "OtherEditor", "OtherEditorArmor");
    RefusableModuleLoop loop(module);
    const fs::path source = module.Config.SourceDir / "Component.cpp";
    module.WriteSource({"Speed", "Armor"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    module.Place({11, 22});

    // The first build stands for the one of the other editor: its image in another folder, its record and its source.
    std::optional<ns::BuildCacheRecord> other = ns::ReadBuildCacheRecord(module.Config.BuildDir);
    ASSERT_TRUE(other.has_value());
    const fs::file_time_type sourceTime = fs::last_write_time(source);
    const fs::path otherImage = root / "other" / ns::PrebuiltModuleFileName(module.Config.ModuleName);
    fs::create_directories(otherImage.parent_path());
    fs::copy_file(GameEngine::PathFromUtf8(other->DllPath), otherImage);
    other->DllPath = GameEngine::PathToUtf8(otherImage);

    module.WriteSource({"Armor", "Shield", "Speed"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    ASSERT_EQ(module.PlacedValue("Speed"), 11);

    module.WriteSource({"Speed", "Armor"});
    fs::last_write_time(source, sourceTime); // the digest of the record reads the write time
    ASSERT_TRUE(ns::WriteBuildCacheRecord(module.Config.BuildDir, *other));
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    ASSERT_FALSE(loop.Results.back().Compiled) << "the pass did not take the build of the record";
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
}

// The record of a build that loaded cannot be written, so it still names the build before. The Log names the file, and
// the next edit does not put the older build in the place of the live one.
TEST(NativeUserModuleBuildLoad, ALiveBuildWithNoRecordStaysLiveUntilTheNextBuildLoads)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "nor"; // short: MAX_PATH
    RefusableModule module(kv, root, "NoRecord", "NoRecordArmor");
    RefusableModuleLoop loop(module);
    module.WriteSource({"Speed", "Armor"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    module.Place({11, 22});

    const fs::path record = module.Config.BuildDir / ns::kBuildCacheFileName;
    ASSERT_TRUE(fs::exists(record));
    std::vector<std::string> warnings;
    {
        const tu::ScopedReadOnlyFile readOnly(record);
        GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        module.WriteSource({"Armor", "Shield", "Speed"});
        ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
        Logger::Log::Flush();
    }
    EXPECT_TRUE(std::any_of(warnings.begin(), warnings.end(), [&record](const std::string& line) {
        return line.find(GameEngine::PathToUtf8(record)) != std::string::npos;
    })) << "no warning names the build record; " << warnings.size() << " warning(s)";
    const int edited[] = {22, 33, 11}; // Armor, Shield, Speed
    ASSERT_TRUE(module.World.SetComponentBytesImmediate(module.Placed, module.Type, edited, sizeof(edited)));

    const std::uint64_t generation = loop.Manager.ModuleLoadGeneration(module.Config.ModuleName);
    module.WriteSource({"Shield", "Armor", "Speed"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    EXPECT_EQ(loop.Manager.ModuleLoadGeneration(module.Config.ModuleName), generation + 1) << "an older build loaded";
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
    EXPECT_EQ(module.PlacedValue("Shield"), 33);
}

// The project module includes a header of a folder that two projects share, by a relative path out of its
// folders. Its build lists the header, so a pass with no edit loads the last build with no compile, and a
// save of the header is a change that rebuilds and reloads the module with no request.
TEST(NativeUserModuleBuildLoad, AnEditOfAHeaderOutsideTheModuleFoldersRebuildsTheModule)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "sh"; // short: MAX_PATH
    std::error_code ec;
    fs::remove_all(root, ec);
    ns::NativeBuildConfig project = MakeBaseConfig(kv, root / "pj", "Gameplay");
    project.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    const fs::path header = root / "Shared" / "Grid.h";
    WriteFixtureFile(header, "#pragma once\nnamespace shared { inline constexpr int kGridSize = 4; }\n");
    WriteFixtureFile(project.SourceDir / "Board.cpp",
                     "#include <GameSDK/GameSDK.h>\n"
                     "#include \"../../Shared/Grid.h\"\n"
                     "namespace game { struct SharedBoard { int Cells = shared::kGridSize; }; }\n"
                     "GE_REGISTER_COMPONENT(game::SharedBoard, Cells);\n");

    JobSystem::WorkStealingThreadPool pool(2);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    int compiles = 0;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& r) { results.push_back(r); });
    manager.SetBuildStartedCallback([&compiles] { ++compiles; });
    manager.SetBuildConfig(project);
    manager.WatchSources();
    RebuildUntilCompleted(manager, results, 1);
    ASSERT_EQ(results.size(), 1u) << "the first build did not complete";
    ASSERT_TRUE(results[0].Success()) << results[0].Error << "\n" << results[0].Output;
    const fs::path foldedHeader = GameEngine::FoldPathCaseForCompare(header.lexically_normal());
    const std::vector<fs::path> listed = ns::ReadIncludedFileList(project.BuildDir);
    EXPECT_TRUE(std::any_of(listed.begin(), listed.end(), [&foldedHeader](const fs::path& file) {
        return GameEngine::FoldPathCaseForCompare(file.lexically_normal()) == foldedHeader;
    })) << "the build did not list the shared header; it listed " << listed.size() << " file(s)";

    RebuildUntilCompleted(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the pass with no edit did not complete";
    EXPECT_EQ(compiles, 1) << "a pass with no edit compiled the module again";

    ASSERT_TRUE(::TestUtils::WaitUntilWatchingIsArmed(header.parent_path())) << "the shared folder is not watched";
    WriteFixtureFile(header, "#pragma once\nnamespace shared { inline constexpr int kGridSize = 8; }\n");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    while (results.size() < 3 && std::chrono::steady_clock::now() < deadline)
    {
        manager.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ASSERT_EQ(results.size(), 3u) << "the save of the shared header started no build";
    EXPECT_TRUE(results[2].Success()) << results[2].Error << "\n" << results[2].Output;
    EXPECT_EQ(compiles, 2);
    EXPECT_EQ(manager.ModuleLoadGeneration("UserScripts"), 2u) << "the module did not reload";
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
    CleaningScriptManager manager;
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

// A module that another one includes loads its last build again after a refused one. The including module uses the
// headers of that build, so when its own next build fails, no older-headers warning comes.
TEST(NativeUserModuleBuildLoad, AModuleThatLoadsItsLastBuildAgainGivesNoOlderHeadersWarning)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "lba"; // short: MAX_PATH
    RefusableModule package(kv, root / "sc", "SimCore", "LastBuildAgainPart");
    package.Config.PackageRootDir = root / "sc";
    package.Config.PublicIncludeDirs = {package.Config.SourceDir / "Include"};
    package.WriteSource({"Depth"});
    RefusableModule project(kv, root / "pj", "UserScripts", "LastBuildAgainUser");
    project.Config.Dependencies = {ns::NativeModuleDependency{"SimCore", "sim-core", package.Config.SourceDir,
                                                              package.Config.PackageRootDir,
                                                              package.Config.PublicIncludeDirs}};
    project.WriteSource({"Slots"});

    JobSystem::WorkStealingThreadPool pool(2);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetPackageModuleConfigs({package.Config});
    manager.SetBuildConfig(project.Config);
    RebuildUntilCompleted(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the first build did not complete";
    for (const ns::NativeBuildResult& result : results)
        ASSERT_TRUE(result.Success()) << result.ModuleId << ": " << result.Error << "\n" << result.Output;

    const fs::path refusal = package.Config.SourceDir / "Refused.cpp";
    WriteFixtureFile(refusal, kIsRefused);
    RebuildUntilCompleted(manager, results, 4);
    ASSERT_EQ(results.size(), 4u) << "the build after the refused edit did not complete";
    ASSERT_TRUE(results[3].Compiled) << results[3].Error << "\n" << results[3].Output;
    ASSERT_FALSE(results[3].Registered) << results[3].ModuleId;

    ASSERT_TRUE(fs::remove(refusal));
    WriteFixtureFile(project.Config.SourceDir / "Component.cpp", "int GeBrokenUser() { return ; }\n");
    RebuildUntilCompleted(manager, results, 6);
    ASSERT_EQ(results.size(), 6u) << "the build after the edit was taken back did not complete";
    EXPECT_TRUE(package.IsRegistered());
    EXPECT_EQ(results[5].ModuleId, "UserScripts");
    EXPECT_FALSE(results[5].Success());
    EXPECT_EQ(results[5].Output.find("keeps its earlier build"), std::string::npos) << results[5].Output;
}

// A module that includes another one loads its last build again beside a newer build of the included one, and its own
// next build fails. The last build still uses the headers that it was built with, so the older-headers warning comes.
TEST(NativeUserModuleBuildLoad, ALastBuildThatLoadsAgainKeepsItsOlderHeadersWarning)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "lbh"; // short: MAX_PATH
    RefusableModule package(kv, root / "sc", "SimCore", "OlderHeadersPart");
    package.Config.PackageRootDir = root / "sc";
    package.Config.PublicIncludeDirs = {package.Config.SourceDir / "Include"};
    package.WriteSource({"Depth"});
    RefusableModule project(kv, root / "pj", "UserScripts", "OlderHeadersUser");
    project.Config.Dependencies = {ns::NativeModuleDependency{"SimCore", "sim-core", package.Config.SourceDir,
                                                              package.Config.PackageRootDir,
                                                              package.Config.PublicIncludeDirs}};
    project.WriteSource({"Slots"});

    JobSystem::WorkStealingThreadPool pool(2);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetPackageModuleConfigs({package.Config});
    manager.SetBuildConfig(project.Config);
    RebuildUntilCompleted(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the first build did not complete";
    for (const ns::NativeBuildResult& result : results)
        ASSERT_TRUE(result.Success()) << result.ModuleId << ": " << result.Error << "\n" << result.Output;

    package.WriteSource({"Depth", "Width"});
    project.WriteSource({"Slots"}, kIsRefused);
    RebuildUntilCompleted(manager, results, 4);
    ASSERT_EQ(results.size(), 4u) << "the build of the newer package did not complete";
    ASSERT_TRUE(results[2].Success()) << results[2].Error << "\n" << results[2].Output;
    ASSERT_TRUE(results[3].Compiled) << results[3].Error << "\n" << results[3].Output;
    ASSERT_FALSE(results[3].Registered);

    WriteFixtureFile(project.Config.SourceDir / "Component.cpp", "int GeBrokenUser() { return ; }\n");
    RebuildUntilCompleted(manager, results, 6);
    ASSERT_EQ(results.size(), 6u) << "the build of the broken source did not complete";
    EXPECT_FALSE(results[5].Success());
    EXPECT_TRUE(project.IsRegistered()) << "the last build did not load again";
    EXPECT_NE(results[5].Output.find("Native module 'UserScripts' keeps its earlier build, which uses older headers of "
                                     "'SimCore'"),
              std::string::npos)
        << results[5].Output;
}

// The editor opens another project, whose module has the same name and whose source changed since its last build. The
// live build is the one of the first project, so the last build of the opened project loads, also when its new source
// does not compile.
TEST(NativeUserModuleBuildLoad, AProjectSwitchLoadsTheLastBuildOfTheOpenedProject)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "psw"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "SwitchedFromArmor");
    RefusableModule second(kv, root / "b", "UserScripts", "SwitchedToArmor");
    first.WriteSource({"Speed"});
    second.WriteSource({"Speed"});
    fs::path build;
    {
        RefusableModuleLoop earlierSession(second);
        ASSERT_NO_FATAL_FAILURE(earlierSession.ExpectPassLoads());
        build = earlierSession.Results.back().LoadedModulePath;
    }
    // This process maps the build of the earlier session, and the system loader runs the registrars of a file once. So
    // a copy in another active folder stands for it, and the registrations of the earlier session go.
    second.Config.ActiveDir = root / "b" / "act";
    const fs::path copy = second.Config.ActiveDir / build.parent_path().filename();
    fs::create_directories(second.Config.ActiveDir);
    fs::copy(build.parent_path(), copy, fs::copy_options::recursive);
    std::optional<ns::BuildCacheRecord> record = ns::ReadBuildCacheRecord(second.Config.BuildDir);
    ASSERT_TRUE(record.has_value());
    record->DllPath = GameEngine::PathToUtf8(copy / build.filename());
    ASSERT_TRUE(ns::WriteBuildCacheRecord(second.Config.BuildDir, *record));
    ge::ComponentRegistry::PurgeModuleComponents(second.Config.ModuleName, 1);
    ge::ComponentFieldRegistry::PurgeModuleFieldTables(second.Config.ModuleName, 1);
    ASSERT_FALSE(second.IsRegistered());

    RefusableModuleLoop loop(first);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    ASSERT_TRUE(first.IsRegistered());
    WriteFixtureFile(second.Config.SourceDir / "Broken.cpp", "int GeBroken() { return ; }\n");
    loop.Manager.SetBuildConfig(second.Config);
    const ns::NativeBuildResult result = loop.RunPass();
    EXPECT_FALSE(result.Compiled) << "the broken source compiled";
    EXPECT_TRUE(second.IsRegistered()) << "the opened project has no components";
}

// The engine refuses the first build of a project that the editor opened after another one. The only build that loaded
// before is the one of the first project, whose module has the same name, and it does not load for the opened project.
TEST(NativeUserModuleBuildLoad, ARefusedBuildAfterAProjectSwitchDoesNotLoadTheBuildOfTheFirstProject)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "psr"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "RefusedSwitchFrom");
    RefusableModule second(kv, root / "b", "UserScripts", "RefusedSwitchTo");
    first.WriteSource({"Speed"});
    second.WriteSource({"Speed"}, kIsRefused);
    RefusableModuleLoop loop(first);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    const std::uint64_t firstLoad = loop.Manager.ModuleLoadGeneration("UserScripts");

    loop.Manager.SetBuildConfig(second.Config);
    const std::uint64_t generation = loop.Manager.ModuleLoadGeneration("UserScripts");
    EXPECT_EQ(generation, firstLoad + 1) << "the module of the first project left, which raises the generation once";
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassIsRefused());
    EXPECT_EQ(loop.Manager.ModuleLoadGeneration("UserScripts"), generation + 1) << "another load followed the refused one";
    EXPECT_FALSE(second.IsRegistered());
}

// A build of the first project runs while the editor opens the second one, whose module and component have the same
// names. The build ends in the second project, whose placed component keeps its value.
TEST(NativeUserModuleBuildLoad, ABuildThatEndsAfterAProjectSwitchDoesNotChangeTheOpenedProject)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "psl"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "SwitchedHealth");
    RefusableModule second(kv, root / "b", "UserScripts", "SwitchedHealth");
    first.WriteSource({"Speed"});
    second.WriteSource({"Speed"});
    RefusableModuleLoop loop(second); // the hooks migrate the world of the second project
    loop.Manager.SetBuildConfig(first.Config);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    ASSERT_NO_FATAL_FAILURE(second.Place({5}));

    first.WriteSource({"Velocity"});
    ASSERT_NO_FATAL_FAILURE(loop.StartBuild());
    loop.Manager.SetBuildConfig(second.Config);
    EXPECT_FALSE(loop.Manager.AreShippedModuleBuildsPending()) << "Play waits for the build of the first project";
    EXPECT_TRUE(loop.Manager.IsBuildRunning()) << "the editor cannot show that the second project waits";
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads()); // the late build reports no result
    EXPECT_FALSE(loop.Manager.IsBuildRunning());
    EXPECT_EQ(second.PlacedValue("Speed"), 5) << "the build of the first project changed the second one";

    loop.Manager.SetBuildConfig(first.Config);
    const ns::NativeBuildResult late = loop.RunPass();
    ASSERT_TRUE(late.Success()) << late.Error << "\n" << late.Output;
    EXPECT_NE(late.Output.find("no work to do"), std::string::npos)
        << "its own project compiled the late build again:\n" << late.Output;
    const ge::ComponentTypeId type = ge::ComponentFieldRegistry::FindByName(first.Component);
    EXPECT_NE(ge::ComponentFieldRegistry::FindField(type, "Velocity"), nullptr) << "the late build is not loaded";
}

// The engine refuses a build that ended after a project switch. Its own project loads the last good build when it opens
// again.
TEST(NativeUserModuleBuildLoad, ALateBuildThatTheEngineRefusesKeepsTheLastBuildOfItsProject)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "pslr"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "LateRefusedFrom");
    RefusableModule second(kv, root / "b", "UserScripts", "LateRefusedTo");
    first.WriteSource({"Speed"});
    second.WriteSource({"Speed"});
    RefusableModuleLoop loop(first);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());

    first.WriteSource({"Speed", "Armor"}, kIsRefused);
    ASSERT_NO_FATAL_FAILURE(loop.StartBuild());
    loop.Manager.SetBuildConfig(second.Config);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());

    loop.Manager.SetBuildConfig(first.Config);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassIsRefused());
    EXPECT_TRUE(first.IsRegistered()) << "the first project has no components: its last good build is not loaded";
}

// A build that fails after a project switch does not load later, so the Log does not say that it will.
TEST(NativeUserModuleBuildLoad, ALateBuildThatFailsIsReportedAsFailed)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "pslf"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "LateFailedFrom");
    RefusableModule second(kv, root / "b", "UserScripts", "LateFailedTo");
    WriteFixtureFile(first.Config.SourceDir / "Broken.cpp", "int GeBroken() { return ; }\n");
    second.WriteSource({"Speed"});
    RefusableModuleLoop loop(first);
    ASSERT_NO_FATAL_FAILURE(loop.StartBuild());

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        loop.Manager.SetBuildConfig(second.Config);
        ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "failed after its project closed. Open its project to build it again."),
              1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "It loads when you open its own project again."), 0u);
}

// The editor opens a project with no C++ sources after a project with a module. No pass builds or loads anything for
// the opened project, so only the switch itself can take the components of the first project away. Each load of the
// module leaves, the last one first, because a load can keep the registration that it replaced.
TEST(NativeUserModuleBuildLoad, AProjectSwitchTakesTheModuleOfTheFirstProjectOutOfTheEngine)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "psu"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "UnloadedFrom");
    const RefusableModule second(kv, root / "b", "UserScripts", "UnloadedTo");
    first.WriteSource({"Speed"});
    RefusableModuleLoop loop(first);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    first.WriteSource({"Speed", "Armor"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    ASSERT_TRUE(first.IsRegistered());

    std::vector<std::uint64_t> purged;
    {
        const GameEngine::EventSubscription order = loop.Manager.AddModuleRegistrationPurgeHandler(
            [&purged](std::string_view, std::uint64_t generation) { purged.push_back(generation); });
        loop.Manager.SetBuildConfig(second.Config);
        EXPECT_FALSE(first.IsRegistered()) << "the opened project has the components of the first one";
        loop.Manager.SetBuildConfig(second.Config); // the module left once
    }
    EXPECT_EQ(purged, (std::vector<std::uint64_t>{2, 1}));

    // Each way back loads the last build of the first project, with no compile.
    for (int visit = 0; visit < 2; ++visit)
    {
        SCOPED_TRACE(visit);
        loop.Manager.SetBuildConfig(first.Config);
        ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
        EXPECT_FALSE(loop.Results.back().Compiled) << "the last build of the first project was compiled again";
        EXPECT_TRUE(first.IsRegistered());
        loop.Manager.SetBuildConfig(second.Config);
        EXPECT_FALSE(first.IsRegistered());
    }
}

// The module of the first project has only a user system, and the opened project has a module too. The system runs again
// after the way back. macOS keeps an image with a thread_local variable in memory and does not run its registrars again.
TEST(NativeUserModuleBuildLoad, ASystemOfTheFirstProjectRunsAfterTheWayBack)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "psy"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "SystemFrom");
    const RefusableModule second(kv, root / "b", "UserScripts", "SystemTo");
    WriteFixtureFile(first.Config.SourceDir / "Drift.cpp",
                     "#include <GameSDK/System.h>\n#include \"Components/Transform.h\"\n"
                     "namespace { thread_local float t_Speed = 2.0f;\n"
                     "struct Drift : ECS::EntitySystem<Drift>\n"
                     "{ void ForEach(GameEngine::Components::Transform& at, float dt) { at.Position.X += t_Speed * dt; } };\n"
                     "const bool s_Drift = GameEngine::NativeScripting::RegisterUserSystemType(\n"
                     "    ECS::DescribeUserSystem<Drift>(\"Drift\")); }\n");
    second.WriteSource({"Speed"});
    ns::ClearUserSystems(); // the world below makes no system of a module of another test
    RefusableModuleLoop loop(first);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    loop.Manager.SetBuildConfig(second.Config);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    loop.Manager.SetBuildConfig(first.Config);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());

    ge::World world;
    const ge::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, GameEngine::Components::Transform{});
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 0.25f);
    ns::StopUserSystems(world);
    ns::ClearUserSystems();
    EXPECT_DOUBLE_EQ(world.GetComponent<GameEngine::Components::Transform>(entity)->Position.X, 0.5)
        << "the first project has no system after the way back";
}

// A package that both projects use has one build in the folder of the package. A project switch keeps it loaded.
TEST(NativeUserModuleBuildLoad, AProjectSwitchKeepsAPackageModuleOfBothProjectsLoaded)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "psk"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "KeptFrom");
    RefusableModule second(kv, root / "b", "UserScripts", "KeptTo");
    RefusableModule package(kv, root / "p", "SharedPack", "KeptShared");
    first.WriteSource({"Speed"});
    second.WriteSource({"Speed"});
    package.WriteSource({"Speed"});
    RefusableModuleLoop loop(first);
    loop.Manager.SetPackageModuleConfigs({package.Config});
    // One result for the project and one for the package.
    RebuildUntilCompleted(loop.Manager, loop.Results, 2);
    ASSERT_TRUE(package.IsRegistered());
    const std::uint64_t generation = loop.Manager.ModuleLoadGeneration("SharedPack");

    loop.Manager.SetPackageModuleConfigs({package.Config}); // the editor sets the packages before the project
    loop.Manager.SetBuildConfig(second.Config);
    EXPECT_FALSE(first.IsRegistered());
    EXPECT_TRUE(package.IsRegistered()) << "the switch took the shared package away";
    EXPECT_EQ(loop.Manager.ModuleLoadGeneration("SharedPack"), generation);
}

// The world that a switch closed keeps the size of each component that it held. A larger component of the opened
// project with the same name gets its own size there, so two entities do not share bytes.
TEST(NativeUserModuleBuildLoad, AComponentOfTheOpenedProjectHasItsOwnSizeInTheWorldThatTheSwitchClosed)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "psz"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "SwitchedSize");
    RefusableModule second(kv, root / "b", "UserScripts", "SwitchedSize");
    first.WriteSource({"Speed"});
    second.WriteSource({"Speed", "Armor"});
    RefusableModuleLoop loop(first);
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    ASSERT_NO_FATAL_FAILURE(first.Place({5}));

    first.World.Clear();
    loop.Manager.SetBuildConfig(second.Config);
    // The scene of the opened project loads now, before the module of its project does.
    EXPECT_FALSE(second.IsRegistered()) << "the scene of the opened project loads with the fields of the first one";
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    ASSERT_NO_FATAL_FAILURE(first.Place({9, 7}));
    const ge::EntityHandle neighbor = first.Placed;
    ASSERT_NO_FATAL_FAILURE(first.Place({11, 13}));
    first.Placed = neighbor;
    EXPECT_EQ(first.PlacedValue("Speed"), 9);
    EXPECT_EQ(first.PlacedValue("Armor"), 7) << "the next entity wrote over the value";
}

// A failed build of the first project holds Play there. The opened project has no C++ sources, so nothing holds its
// Play.
TEST(NativeUserModuleBuildLoad, AProjectSwitchForgetsTheFailedModulesOfTheFirstProject)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "psf"; // short: MAX_PATH
    RefusableModule first(kv, root / "a", "UserScripts", "FailedFrom");
    const RefusableModule second(kv, root / "b", "UserScripts", "FailedTo");
    WriteFixtureFile(first.Config.SourceDir / "Broken.cpp", "int GeBroken() { return ; }\n");
    RefusableModuleLoop loop(first);
    EXPECT_FALSE(loop.RunPass().Compiled);
    ASSERT_EQ(loop.Manager.FailedShippedModules(), std::vector<std::string>{"UserScripts"});

    loop.Manager.SetBuildConfig(second.Config);
    EXPECT_TRUE(loop.Manager.FailedShippedModules().empty());
}

namespace
{
// The source of a module with a user system, and with an engine plugin that has a system, a component and a pipeline node
// type. The plugin writes one line to `notes` when it starts and one when it shuts down. The user system writes one in
// OnDestroy, where it also names the component.
std::string PluginModuleSource(const fs::path& notes)
{
    return "#include <GameSDK/GameSDK.h>\n"
           "#include <GameSDK/System.h>\n"
           "#include \"ECS/AutoRegistration.h\"\n"
           "#include \"ECS/SystemScheduling.h\"\n"
           "#include \"ECS/Systems.h\"\n"
           "#include \"Engine/Rendering/Pipeline/RenderPipelineNodes.h\"\n"
           "#include \"Engine/Rendering/RenderServices.h\"\n"
           "#include \"PluginAPI/EnginePlugin.h\"\n"
           "#include <fstream>\n"
           "#include <memory>\n"
           "#include <string>\n"
           "using namespace GameEngine;\n"
           "namespace ge_switched {\n"
           "void Note(const char* line)\n"
           "{ std::ofstream(R\"(" + notes.generic_string() + ")\", std::ios::binary | std::ios::app) << line << '\\n'; }\n"
           "struct PluginMark { int Value = 0; };\n"
           "struct PluginSystem : ECS::ISystem {\n"
           "    ~PluginSystem() override { ECS::AutoComponentRegistrar<PluginMark>::EnsureRegistered(); }\n"
           "    void Update(ECS::World&, float) override\n"
           "    { ECS::AutoComponentRegistrar<PluginMark>::EnsureRegistered(); }\n"
           "    const char* GetName() const override { return \"SwitchedPluginSystem\"; }\n"
           "};\n"
           "struct PluginNode : Engine::Renderer::Pipeline::IRenderPipelineNode {\n"
           "    const char* GetTypeName() const override { return \"SwitchedPluginNode\"; }\n"
           "    bool Initialize(std::string, std::string, std::string*) override { return true; }\n"
           "};\n"
           "struct Plugin : Plugins::IEnginePlugin {\n"
           "    const Plugins::PluginDescriptor& GetDescriptor() const override { return Descriptor; }\n"
           "    void RegisterRenderPipelineNodes(Plugins::EnginePluginContext& context) override\n"
           "    {\n"
           "        context.RenderServices->Spine().RegisterPipelineNodeType(\n"
           "            \"SwitchedPluginNode\", [] { return std::make_unique<PluginNode>(); }, true);\n"
           "    }\n"
           "    void AddSystemsToSchedule(ECS::SystemScheduleBuilder& builder,\n"
           "                              Plugins::EnginePluginContext&) override\n"
           "    { builder.Add<PluginSystem>(\"SwitchedPluginSystem\", ECS::SystemPhase::Early); }\n"
           "    void OnRuntimeInitialized(Plugins::EnginePluginContext&) override { Note(\"start\"); }\n"
           "    void OnRuntimeShutdown() override { Note(\"shutdown\"); }\n"
           "    Plugins::PluginDescriptor Descriptor{\"test.switched-plugin\", \"Switched plugin\", \"1.0\", true};\n"
           "};\n"
           "Plugin s_Plugin;\n"
           "struct Registrar { Registrar() { Plugins::EnginePluginRegistry::Get().RegisterPlugin(s_Plugin); } };\n"
           "Registrar s_Registrar;\n"
           "struct PluginUserSystem : ECS::SystemBase {\n"
           "    void OnDestroy(ECS::World&)\n"
           "    { ECS::AutoComponentRegistrar<PluginMark>::EnsureRegistered(); Note(\"system ends\"); }\n"
           "};\n"
           "const bool s_UserSystem = NativeScripting::RegisterUserSystemType(\n"
           "    ECS::DescribeUserSystem<PluginUserSystem>(\"SwitchedPluginUserSystem\"));\n"
           "}\n";
}

std::string ReadTextFile(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The engine with its rendering loop and the pipeline node types, and no device.
class NativePluginModuleTest : public GameEngine::Testing::TemporaryWorkspaceEngineFixture
{
  protected:
    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(TemporaryWorkspaceEngineFixture::SetUp());
        m_NoDevice.Spine().Initialize(m_NoDevice);
        ASSERT_TRUE(m_Engine.EnableRenderingLoop(&m_NoDevice));
    }

    void TearDown() override
    {
        TemporaryWorkspaceEngineFixture::TearDown();
        m_NoDevice.Spine().Shutdown();
    }

    // The owner of the plugin's component, or null when the component is not registered.
    static const ge::ModuleRegistrationStamp* PluginComponentOwner()
    {
        const auto* component = ge::ComponentRegistry::GetComponentInfo(std::string("ge_switched::PluginMark"));
        return component ? &component->Module : nullptr;
    }
    bool HasPluginSystem() const { return m_Engine.SetRenderingSystemEnabled("SwitchedPluginSystem", true); }
    bool HasPluginNode() const
    {
        return m_NoDevice.Spine().GetPipelineNodeRegistry()->Find("SwitchedPluginNode") != nullptr;
    }

    GameEngine::EngineCore& m_Engine = GameEngine::EngineCore::GetInstance();
    GameEngine::Engine::Renderer::RenderServices m_NoDevice;
};
} // namespace

// The module of the first project has a user system, which runs in a world, and an engine plugin. The switch ends the user
// system, shuts the plugin down, and takes its system, component and pipeline node type out of the running engine. The
// image stays mapped. The way back maps a copy, whose own static initializers register everything again.
TEST_F(NativePluginModuleTest, AProjectSwitchTakesThePluginOfTheFirstProjectOutOfTheEngine)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "psg"; // short: MAX_PATH
    const RefusableModule first(kv, root / "a", "UserScripts", "PluginFrom");
    const RefusableModule second(kv, root / "b", "UserScripts", "PluginTo");
    const fs::path notes = root / "a" / "notes.txt";
    WriteFixtureFile(first.Config.SourceDir / "Plugin.cpp", PluginModuleSource(notes).c_str());
    ns::NativeScriptManager& manager = *m_Engine.GetNativeScriptManager();
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    ns::ClearUserSystems(); // the world below makes no system of a module of another test
    manager.SetBuildConfig(first.Config);
    RebuildUntilCompleted(manager, results, 1);
    ASSERT_EQ(results.size(), 1u) << "the build did not complete";
    ASSERT_TRUE(results[0].Success()) << results[0].Error << "\n" << results[0].Output;
    ASSERT_TRUE(HasPluginSystem());
    ASSERT_TRUE(HasPluginNode());
    ASSERT_NE(PluginComponentOwner(), nullptr);
    ASSERT_EQ(ReadTextFile(notes), "start\n");
    ge::World world;
    ns::StartUserSystems(world);
    m_Engine.StepRenderingLoop(1.0f / 60.0f);

    manager.SetBuildConfig(second.Config);
    ns::StopUserSystems(world);
    EXPECT_FALSE(HasPluginSystem()) << "a system of the first project runs in the opened one";
    EXPECT_FALSE(HasPluginNode()) << "the opened project has a node type of the first one";
    EXPECT_EQ(PluginComponentOwner(), nullptr) << "the opened project has a component of the first one";
    EXPECT_EQ(ReadTextFile(notes), "start\nsystem ends\nshutdown\n");
    EXPECT_EQ(manager.LoadedModuleImageCount(), 1u) << "a pointer that nothing counts now crashes";
    m_Engine.StepRenderingLoop(1.0f / 60.0f);

    manager.SetBuildConfig(first.Config);
    RebuildUntilCompleted(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the pass over the first project did not complete";
    EXPECT_TRUE(HasPluginSystem());
    EXPECT_TRUE(HasPluginNode());
    ASSERT_NE(PluginComponentOwner(), nullptr) << "the copy used the statics of the first image";
    EXPECT_TRUE(PluginComponentOwner()->Matches("UserScripts", manager.ModuleLoadGeneration("UserScripts")));
    EXPECT_EQ(manager.LoadedModuleImageCount(), 2u);
    EXPECT_EQ(ReadTextFile(notes), "start\nsystem ends\nshutdown\nstart\n");
    manager.SetBuildCompletedCallback({});
}

namespace
{
class NativeModuleSceneTest : public GameEngine::Testing::TemporaryWorkspaceEngineFixture
{
};
} // namespace

// The engine's own cleanup, with no handler of the test: a module that refuses its registration leaves nothing in the
// component registries. The library is closed by then, and the snapshot before the next load reads each table.
TEST_F(NativeModuleSceneTest, ARefusedModuleLeavesNoComponentInTheEngine)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "rfe"; // short: MAX_PATH
    const RefusableModule module(kv, root, "RefusedByEngine", "RefusedByEngineArmor");
    ns::NativeScriptManager& manager = *GameEngine::EngineCore::GetInstance().GetNativeScriptManager();
    module.WriteSource({"Speed"});
    ASSERT_NO_FATAL_FAILURE(RunAndExpectSuccess(manager, module.Config));
    const ge::ComponentTypeId type = ge::ComponentFieldRegistry::FindByName(module.Component);
    std::vector<std::uint8_t> defaults;
    ASSERT_NE(ge::ComponentRegistry::GetHandler(type), nullptr);
    ASSERT_EQ(ge::ComponentFieldRegistry::Get(type).size(), 1u);
    ASSERT_TRUE(ge::ComponentFactory::GetDefaultBytes(type, defaults));

    module.WriteSource({"Speed", "Armor"}, kIsRefused);
    const ns::NativeBuildResult refused = manager.BuildAndLoad(module.Config);
    ASSERT_TRUE(refused.Loaded) << refused.Error << "\n" << refused.Output;
    ASSERT_FALSE(refused.Registered);
    EXPECT_EQ(manager.LoadedModuleImageCount(), 1u) << "the refused library is still open";
    EXPECT_EQ(ge::ComponentRegistry::GetHandler(type), nullptr);
    EXPECT_EQ(ge::ComponentFieldRegistry::Get(type).size(), 0u) << "the table is in the closed library";
    EXPECT_FALSE(ge::ComponentFactory::GetDefaultBytes(type, defaults));
}

// The engine has the component AnimatedSprite2D and no system that uses it. The scene opens before the module loads,
// at the start of the editor and on the way back from another project. A C++ use of the type in this file would
// register it.
TEST_F(NativeModuleSceneTest, ASceneKeepsTheValuesOfAnEngineComponentThatOnlyTheModuleUses)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "pse"; // short: MAX_PATH
    const RefusableModule first(kv, root / "a", "UserScripts", "SpriteFrom");
    const RefusableModule withoutSources(kv, root / "n", "UserScripts", "SpriteTo");
    WriteFixtureFile(first.Config.SourceDir / "Flipbook.cpp",
                     "#include <GameSDK/System.h>\n#include \"Components/Animation/AnimatedSprite2D.h\"\n"
                     "namespace { struct Flipbook : ECS::EntitySystem<Flipbook>\n"
                     "{ void ForEach(GameEngine::Components::AnimatedSprite2D& at, float dt)\n"
                     "  { at.timeSeconds += dt; } };\n"
                     "const bool s_Flipbook = GameEngine::NativeScripting::RegisterUserSystemType(\n"
                     "    ECS::DescribeUserSystem<Flipbook>(\"Flipbook\")); }\n");
    const fs::path scene = root / "a" / "Level.scene";
    const fs::path saved = root / "a" / "Saved.scene";
    WriteFixtureFile(scene, "[scene name=\"Level\" version=1]\n\n[entity id=\"sprite\"]\n"
                            "AnimatedSprite2D.animationName = \"run\"\nAnimatedSprite2D.speedScale = 1.5\n");
    ns::NativeScriptManager& manager = *GameEngine::EngineCore::GetInstance().GetNativeScriptManager();
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    for (const char* moment : {"the start of the editor", "the way back"})
    {
        SCOPED_TRACE(moment);
        manager.SetBuildConfig(withoutSources.Config);
        manager.SetBuildConfig(first.Config);
        ge::World world;
        const GameEngine::Scene::SceneInstantiateResult opened = GameEngine::Scene::ReadSceneInto(world, scene);
        ASSERT_TRUE(opened);
        EXPECT_FALSE(opened.Degradation.IsDegraded()) << opened.Degradation.skips.front().message;
        results.clear();
        RebuildUntilCompleted(manager, results, 1);
        ASSERT_EQ(results.size(), 1u) << "the pass over the project did not complete";
        ASSERT_TRUE(results[0].Success()) << results[0].Error << "\n" << results[0].Output;
        (void)GameEngine::Scene::ResolveKeptComponents(world); // the editor's step after the load of a module

        ASSERT_TRUE(GameEngine::Scene::WriteSceneFile(world, saved));
        const std::string text = ReadTextFile(saved);
        EXPECT_NE(text.find("AnimatedSprite2D.animationName = \"run\""), std::string::npos) << text;
        EXPECT_NE(text.find("AnimatedSprite2D.speedScale = 1.5"), std::string::npos) << text;
    }
    manager.SetBuildCompletedCallback({});
}

// An edit of a C++ module removes a field of a component, and a later edit puts it back at another offset. The open
// scene keeps its value of that field: a save while the field is away writes it, and it is in the field again.
TEST_F(NativeModuleSceneTest, AnOpenSceneKeepsItsValueOfAFieldThatAnEditRemovesAndPutsBack)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "kpv"; // short: MAX_PATH
    RefusableModule module(kv, root, "KeptValue", "KeptValueArmor");
    RefusableModuleLoop loop(module);
    loop.Manager.SetReloadHooks( // the editor's steps around the load of a module
        [&loop] { loop.Migrator.SnapshotLayouts(); },
        [&loop, &module]
        {
            (void)loop.Migrator.MigrateChangedLayouts(module.World, &GameEngine::Scene::MigrateLayoutKeepingValues);
            (void)GameEngine::Scene::ResolveKeptComponents(module.World);
        });
    module.WriteSource({"Speed", "Armor"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    module.Place({11, 22});

    module.WriteSource({"Speed"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    ASSERT_EQ(module.PlacedValue("Armor"), -1) << "the field is still there";
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    const fs::path saved = root / "Saved.scene";
    ASSERT_TRUE(GameEngine::Scene::WriteSceneFile(module.World, saved));
    const std::string text = ReadTextFile(saved);
    EXPECT_NE(text.find("KeptValueArmor.Armor = 22"), std::string::npos) << text;

    module.WriteSource({"Shield", "Armor", "Speed"});
    ASSERT_NO_FATAL_FAILURE(loop.ExpectPassLoads());
    EXPECT_EQ(module.PlacedValue("Armor"), 22);
    EXPECT_EQ(module.PlacedValue("Speed"), 11);
    EXPECT_EQ(module.PlacedValue("Shield"), 0);
}

// One edit takes the markers of three components away and adds two others, and a later edit takes a component away. The
// open scene holds each component all the time. A save, an export, a script's write and the Add Component menu follow
// the present code, and the component that has no code any more keeps its lines.
TEST_F(NativeModuleSceneTest, AComponentFollowsTheMarkersOfItsPresentCode)
{
    const auto kv = LoadConfigOrFail();
    ASSERT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "mrk"; // short: MAX_PATH
    std::error_code ec;
    fs::remove_all(root, ec);
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
    config.ModuleName = "Markers";
    config.ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
    config.DetectBase = "ComponentBase";
    // Each pair is the marker line above a struct, and the name of the struct.
    const auto writeCode = [&config](std::initializer_list<std::pair<const char*, const char*>> components)
    {
        std::string code = "#pragma once\n#include <GameSDK/Component.h>\n";
        for (const auto& [marker, name] : components)
            code += std::string(marker) + "\nstruct " + name + " : ECS::ComponentBase { int Value = 7; };\n";
        WriteFixtureFile(config.SourceDir / "Markers.h", code.c_str());
    };
    ns::NativeScriptManager& manager = *GameEngine::EngineCore::GetInstance().GetNativeScriptManager();
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    const auto expectPassLoads = [&]
    {
        results.clear();
        RebuildUntilCompleted(manager, results, 1);
        ASSERT_EQ(results.size(), 1u) << "the pass over the project did not complete";
        ASSERT_TRUE(results[0].Success()) << results[0].Error << "\n" << results[0].Output;
    };
    const auto save = [&root](ge::World& world)
    {
        EXPECT_TRUE(GameEngine::Scene::WriteSceneFile(world, root / "Saved.scene"));
        return ReadTextFile(root / "Saved.scene");
    };
    const auto exportOf = [](const std::string& text)
    {
        const auto names = GameEngine::EditorOnlyComponentNames::OfRegisteredComponents();
        return GameEngine::SceneAssetParser::StripEditorOnlyComponents(
            text, [&names](std::string_view component) { return names.Contains(component); });
    };
    const auto isInTheAddMenu = [](ge::ComponentTypeId type)
    { return std::ranges::count(ge::ComponentFactory::RegisteredTypes(), type) != 0; };

    writeCode({{"// [DoNotSerialize]", "MarkTrail"},
               {"// @ge-editor-only", "MarkHint"},
               {"// @ge-readonly MarkWriter", "MarkScore"},
               {"", "MarkSpawner"}});
    manager.SetBuildConfig(config);
    ASSERT_NO_FATAL_FAILURE(expectPassLoads());
    WriteFixtureFile(root / "Level.scene", "[scene name=\"Level\" version=1]\n\n[entity id=\"crate\"]\n");
    ge::World world;
    ASSERT_TRUE(GameEngine::Scene::ReadSceneInto(world, root / "Level.scene"));
    const std::vector<ge::EntityHandle> entities = world.GetAliveEntitiesSnapshot();
    ASSERT_EQ(entities.size(), 1u);
    for (const char* name : {"MarkTrail", "MarkHint", "MarkScore", "MarkSpawner"})
        ASSERT_TRUE(ge::ComponentFactory::Create(world, entities[0], ge::ComponentFieldRegistry::FindByName(name)));
    const ge::ComponentTypeId trail = ge::ComponentFieldRegistry::FindByName("MarkTrail");
    const ge::ComponentTypeId score = ge::ComponentFieldRegistry::FindByName("MarkScore");
    const ge::ComponentTypeId spawner = ge::ComponentFieldRegistry::FindByName("MarkSpawner");
    std::string text = save(world);
    EXPECT_EQ(text.find("MarkTrail"), std::string::npos) << text;
    EXPECT_NE(text.find("MarkScore.Value = 7"), std::string::npos) << text;
    EXPECT_EQ(exportOf(text).find("MarkHint"), std::string::npos) << text;
    EXPECT_EQ(ge::ComponentFieldRegistry::GetScriptWriteRule(score).Access, ge::ScriptWrite::EngineOwned);
    EXPECT_TRUE(isInTheAddMenu(spawner));

    writeCode({{"", "MarkTrail"}, {"", "MarkHint"}, {"// [DoNotSerialize]", "MarkScore"},
               {"// @ge-no-add", "MarkSpawner"}});
    ASSERT_NO_FATAL_FAILURE(expectPassLoads());
    text = save(world);
    EXPECT_NE(text.find("MarkTrail.Value = 7"), std::string::npos) << text;
    EXPECT_EQ(text.find("MarkScore"), std::string::npos) << text;
    EXPECT_NE(exportOf(text).find("MarkHint.Value = 7"), std::string::npos) << text;
    EXPECT_EQ(ge::ComponentFieldRegistry::GetScriptWriteRule(score).Access, ge::ScriptWrite::Allowed);
    EXPECT_FALSE(isInTheAddMenu(spawner));
    EXPECT_TRUE(isInTheAddMenu(trail));

    writeCode({{"", "MarkHint"}, {"// [DoNotSerialize]", "MarkScore"}, {"// @ge-no-add", "MarkSpawner"}});
    ASSERT_NO_FATAL_FAILURE(expectPassLoads());
    EXPECT_EQ(save(world), text) << "a component without code lost its lines";
    ge::World opened;
    ASSERT_TRUE(GameEngine::Scene::ReadSceneInto(opened, root / "Saved.scene"));
    EXPECT_EQ(save(opened), text) << "a scene that opens without the code lost the lines";
    EXPECT_FALSE(isInTheAddMenu(trail));
    manager.SetBuildCompletedCallback({});
}

// Two configurations of the engine build one project in turn, each into its own cache, as the editor
// configures them. The second configuration's build has another digest (here another compile
// definition). A return to the first configuration loads its last build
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
    CleaningScriptManager manager;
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

namespace
{
// Writes a source of `module` that registers the system `name`. It has a thread_local, as game code has that creates
// entities.
void WriteSystemWithAThreadLocal(const RefusableModule& module, const std::string& name)
{
    WriteFixtureFile(module.Config.SourceDir / "System.cpp",
                     ("#include <GameSDK/GameSDK.h>\n"
                      "#include <GameSDK/System.h>\n"
                      "namespace ge_refused { thread_local int s_Updates = 0;\n"
                      "struct " + name + " : ECS::SystemBase { void OnUpdate(float) { ++s_Updates; } }; }\n"
                      "static bool s_Registered = GameEngine::NativeScripting::RegisterUserSystemType(\n"
                      "    ECS::DescribeUserSystem<ge_refused::" + name + ">(\"" + name + "\"));\n")
                         .c_str());
}

std::vector<std::string> SystemsOfModule(std::string_view moduleId)
{
    std::vector<std::string> names;
    for (const ns::RegisteredUserSystemType& registered : ns::RegisteredUserSystemTypes())
        if (registered.Module.ModuleId == moduleId)
            names.emplace_back(registered.Type.Name);
    return names;
}
} // namespace

// The engine unloads a build, and a later build makes the same file again, byte for byte. macOS keeps a file with a
// thread_local in the process after the unload and runs its registrars only once.
TEST(NativeUserModuleBuildLoad, AFileThatComesBackAfterItsUnloadRegistersAgain)
{
    const auto kv = LoadConfigOrFail();
    for (const bool hasComponent : {false, true})
    {
        SCOPED_TRACE(hasComponent ? "a component and a system" : "a system only");
        const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / (hasComponent ? "bkc" : "bks");
        const char* moduleName = hasComponent ? "BackWithComponent" : "BackWithSystem";
        RefusableModule module(kv, root, moduleName, "BackArmor");
        JobSystem::WorkStealingThreadPool pool(1);
        CleaningScriptManager manager;
        ASSERT_TRUE(manager.Initialize(&pool));
        // The engine's unload check, for the registries that this module writes.
        manager.SetModuleQuiesceCheck(
            [](std::string_view moduleId, std::uint64_t generation)
            {
                const std::size_t superseded =
                    ge::ComponentRegistry::CountSupersededModuleComponents(moduleId, generation) +
                    ge::ComponentFieldRegistry::CountSupersededModuleFieldTables(moduleId, generation);
                return superseded == 0 ? std::string() : std::to_string(superseded) + " registration(s)";
            });

        WriteSystemWithAThreadLocal(module, "FirstSystem");
        if (hasComponent)
            module.WriteSource({"Speed"});
        ns::NativeBuildResult first;
        ASSERT_NO_FATAL_FAILURE(RunAndExpectSuccess(manager, module.Config, &first));
        ASSERT_EQ(SystemsOfModule(moduleName), std::vector<std::string>{"FirstSystem"});
        const fs::path kept = root / "kept";
        fs::copy_file(first.LoadedModulePath, kept);

        WriteSystemWithAThreadLocal(module, "SecondSystem");
        if (hasComponent)
            module.WriteSource({"Speed", "Shield"});
        ASSERT_NO_FATAL_FAILURE(RunAndExpectSuccess(manager, module.Config));
        ASSERT_EQ(SystemsOfModule(moduleName), std::vector<std::string>{"SecondSystem"});
        ASSERT_EQ(manager.LoadedModuleImageCount(), 1u) << "the first build was not unloaded";

        // A link writes a new time into the debug data, so the kept file stands for the build that is the same again.
        // As in the stamp step, it goes to its place only when no file is there.
        if (!fs::exists(first.LoadedModulePath))
        {
            fs::create_directories(first.LoadedModulePath.parent_path());
            fs::copy_file(kept, first.LoadedModulePath);
        }
        const ns::BuildCacheRecord record{"kept", GameEngine::PathToUtf8(first.LoadedModulePath)};
        ASSERT_TRUE(ns::WriteBuildCacheRecord(ns::NativeModuleCacheDir(root, ns::EngineBuildConfiguration()) / "build",
                                              record));
        ASSERT_TRUE(manager.LoadPrebuiltUserModule(root, moduleName));
        EXPECT_EQ(SystemsOfModule(moduleName), std::vector<std::string>{"FirstSystem"});
        if (hasComponent)
        {
            const ge::ComponentTypeId type = ge::ComponentFieldRegistry::FindByName(module.Component);
            EXPECT_EQ(ge::ComponentFieldRegistry::Get(type).size(), 1u) << "the fields are those of the second build";
        }
        EXPECT_EQ(manager.LoadedModuleImageCount(), 1u) << "the second build was not unloaded";
    }
    ns::ClearUserSystems();
}

// The build leaves the root's Generated folder out, and the scans read it. A build without its header leaves out each type whose
// base is there, so the next build with the header needs both scans.
TEST(NativeUserModuleBuildLoad, ATypeRegistersAgainWhenTheHeaderOfItsBaseComesBack)
{
    const auto kv = LoadConfigOrFail();
    ASSERT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "lo";
    std::error_code ec;
    fs::remove_all(root, ec);
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
    config.ModuleName = "ReturningBases";
    config.ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
    config.DetectBase = "ComponentBase";
    const fs::path bases = config.SourceDir / "Generated" / "Bases.h";
    WriteFixtureFile(bases, "#pragma once\n#include <GameSDK/Component.h>\n#include <GameSDK/System.h>\n"
                            "struct StoredCharge : ECS::ComponentBase { float Energy = 5.0f; };\n"
                            "template <class Self> struct Draining : ECS::EntitySystem<Self>\n{\n"
                            "    void ForEach(StoredCharge& charge, float dt) { charge.Energy -= dt; }\n};\n");
    WriteFixtureFile(config.SourceDir / "Cell.h", "#pragma once\n#include \"Generated/Bases.h\"\n"
                                                  "struct CellCharge : StoredCharge {};\nstruct CellDrain : Draining<CellDrain> {};\n");
    WriteFixtureFile(config.SourceDir / "Cell.cpp", "#include \"Cell.h\"\n");
    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    ASSERT_NO_FATAL_FAILURE(RunAndExpectSuccess(manager, config));
    ASSERT_NE(ge::ComponentFieldRegistry::FindByName("CellCharge"), 0u);
    ASSERT_EQ(SystemsOfModule(config.ModuleName), std::vector<std::string>{"CellDrain"});

    fs::rename(bases, root / "Bases.away");
    EXPECT_FALSE(manager.BuildAndLoad(config).Success()) << "the build does not need the header";
    fs::rename(root / "Bases.away", bases);
    ASSERT_NO_FATAL_FAILURE(RunAndExpectSuccess(manager, config));
    // The registry keeps a component of the build before, so its table tells whether the last build registered it.
    const std::uint64_t generation = manager.ModuleLoadGeneration(config.ModuleName);
    EXPECT_EQ(ge::ComponentFieldRegistry::CountSupersededModuleFieldTables(config.ModuleName, generation), 0u)
        << "the component scan did not run again";
    EXPECT_EQ(SystemsOfModule(config.ModuleName), std::vector<std::string>{"CellDrain"}) << "the system scan did not run again";
    ns::ClearUserSystems();
}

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

    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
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

#if !defined(_WIN32)
namespace
{
// A compiler works on this source for some seconds.
constexpr const char* kSlowSource = R"(#include <map>
#include <string>
#include <utility>
namespace
{
template <int N> struct Tag { std::map<int, std::pair<std::string, char[N + 1]>> Values; };
template <int... N> std::size_t Sum(std::integer_sequence<int, N...>) { return (Tag<N>{}.Values.size() + ... + 0u); }
}
std::size_t GeSlowSum() { return Sum(std::make_integer_sequence<int, 300>{}); }
)";

// True while a compiler has `source` in its command line.
bool IsCompiling(const fs::path& source)
{
    return GameEngine::RunProcessCaptured("pgrep", {"-f", GameEngine::PathToUtf8(source)}).exitCode == 0;
}

bool HasObjectOf(const fs::path& buildFolder, const std::string& sourceName)
{
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(buildFolder))
        if (entry.path().filename() == sourceName + ".o")
            return true;
    return false;
}
} // namespace

// The editor quits while a compiler works on the module. Ninja gives each compiler a process group of its own.
TEST(NativeUserModuleBuildLoad, AShutdownInTheMiddleOfACompileEndsTheCompiler)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "quit";
    RefusableModule module(kv, root, "UserScripts", "QuitHealth");
    module.WriteSource({"Speed"});
    const fs::path slow = module.Config.SourceDir / "Slow.cpp";
    WriteFixtureFile(slow, kSlowSource);
    std::vector<std::string> errors;
    {
        const GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
        RefusableModuleLoop loop(module);
        ASSERT_NO_FATAL_FAILURE(loop.StartBuild());
        WaitWhileNot([&slow] { return IsCompiling(slow); }, std::chrono::minutes(5));
        ASSERT_TRUE(IsCompiling(slow)) << "no compiler started, or it was too fast for this test";
        loop.Manager.Shutdown();
        Logger::Log::Flush();
    }
    EXPECT_FALSE(IsCompiling(slow)) << "the compiler goes on after the shutdown";
    EXPECT_EQ(errors, std::vector<std::string>{}) << "a quit is no error of the build";
    EXPECT_FALSE(HasObjectOf(module.Config.BuildDir, "Slow.cpp")) << "the shutdown waited for the end of the compile";

    RefusableModuleLoop nextSession(module);
    ASSERT_NO_FATAL_FAILURE(nextSession.ExpectPassLoads());
    EXPECT_TRUE(module.IsRegistered());
}
#endif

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
    CleaningScriptManager manager;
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
    CleaningScriptManager manager;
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
// package's fingerprint-keyed prebuilt, then drive a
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

    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager author;
    ASSERT_TRUE(author.Initialize(&pool));
    ns::NativeBuildResult built;
    RunAndExpectSuccess(author, authorCfg, &built);
    ASSERT_FALSE(built.LoadedModulePath.empty());

    // Stage the built DLL as the package's shipped prebuilt: the exact layout
    // the manifest `prebuilt` dir ships — Binaries/<platform-fp>/<Module>.dll.
    const fs::path prebuiltRoot = root / "pkg" / "Binaries";
    const fs::path platformDir =
        prebuiltRoot / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint());
    fs::create_directories(platformDir, ec);
    ASSERT_FALSE(ec);
    const fs::path prebuiltDll = platformDir / ns::PrebuiltModuleFileName("PbtPack");
    fs::copy_file(built.LoadedModulePath, prebuiltDll, fs::copy_options::overwrite_existing, ec);
    ASSERT_FALSE(ec);

    // Consumer side: fresh config, NO sources on disk, prebuilt only.
    ns::NativeBuildConfig consumerCfg = MakeBaseConfig(kv, root / "c", "Native");
    consumerCfg.SdkRoot = fs::path(tu::ModuleBuildConfigValue(kv, "sdkinc")).parent_path();
    consumerCfg.ModuleName = "PbtPack";
    consumerCfg.PrebuiltDir = prebuiltRoot;

    CleaningScriptManager consumer;
    ASSERT_TRUE(consumer.Initialize(nullptr));
    int layoutSnapshots = 0;
    consumer.SetReloadHooks([&layoutSnapshots] { ++layoutSnapshots; }, {});
    const ns::NativeBuildResult result = consumer.BuildAndLoad(consumerCfg);
    ASSERT_TRUE(result.Success()) << result.Error;
    EXPECT_EQ(layoutSnapshots, 1) << "the binary loads with no layout of the placed components taken before it";
    EXPECT_TRUE(result.Loaded);
    EXPECT_TRUE(result.Registered);
    EXPECT_FALSE(result.Configured) << "prebuilt load must not run cmake configure";
    EXPECT_FALSE(result.Compiled) << "prebuilt load must not compile anything";
    EXPECT_EQ(result.LoadedModulePath, prebuiltDll);
    EXPECT_FALSE(fs::exists(consumerCfg.BuildDir)) << "no build dir may be created";
    EXPECT_NE(ge::ComponentFieldRegistry::FindByName("PbtProbe"), 0u);
}

// A prebuilt that is built for another engine version is refused and
// the module falls back to building from source (loudly, not silently).
TEST(NativeUserModuleBuildLoad, PrebuiltOfAnotherEngineFallsBackToSourceBuild)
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

    // Prebuilt dir with the right platform layout and a module of another
    // engine; its bytes are garbage — they must never be loaded.
    const fs::path prebuiltRoot = root / "pkg" / "Binaries";
    const fs::path platformDir =
        prebuiltRoot / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint());
    fs::create_directories(platformDir, ec);
    {
        std::ofstream fake(platformDir / ns::PrebuiltModuleFileName("PbtStale"),
                           std::ios::binary | std::ios::trunc);
        fake << ns::Testing::FakeModule(ns::Testing::MarkForAnotherEngine());
    }
    config.PrebuiltDir = prebuiltRoot;

    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(&pool));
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

        JobSystem::WorkStealingThreadPool pool(1);
        CleaningScriptManager manager;
        ASSERT_TRUE(manager.Initialize(&pool));
        RunAndExpectSuccess(manager, config);
    }
}

// A header with an EntitySystem that has `constants` and `forEach` on line 10, and with the component that it runs on.
std::string StepsHeader(const std::string& constants,
                        const std::string& forEach = "void ForEach(Step& step, float dt) { step.Length += dt; }")
{
    return "#pragma once\n#include <GameSDK/Component.h>\n#include <GameSDK/System.h>\n"
           "struct Step : ECS::ComponentBase\n{\n    float Length = 1.0f;\n};\n"
           "struct Steps : ECS::EntitySystem<Steps>\n{\n    " +
           constants + " " + forEach + "\n};\n";
}

// Builds the module of `config` with `function` on line 5 of its header Doors.h. Returns the log's warnings and errors that
// name that line ("Doors.h:5:", or "Doors.h(5,15)" under MSBuild) or line 10 of a StepsHeader. The other
// hook is OnDestroy: a system that declares OnStart gives no warning about OnStat.
std::string BuildAndReadLogOfTheMistakes(ns::NativeScriptManager& manager, const ns::NativeBuildConfig& config,
                                         const std::string& function, bool expectSuccess)
{
    const std::string header = "#pragma once\n#include <GameSDK/System.h>\nstruct Doors : ECS::SystemBase\n{\n    " + function +
                               "\n    void OnDestroy(ECS::World&) {}\n};\n";
    WriteFixtureFile(config.SourceDir / "Doors.h", header.c_str());
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        const ns::NativeBuildResult result = manager.BuildAndLoad(config);
        Logger::Log::Flush();
        EXPECT_EQ(expectSuccess, result.Success()) << function << "\n" << result.Error << "\n" << result.Output;
    }
    std::string found;
    for (const std::string& line : lines)
        for (const char* place : {"Doors.h:5:", "Doors.h(5", "Steps.h:10:", "Steps.h(10"})
            if (line.find(place) != std::string::npos)
                found += line + "\n";
    return found;
}

// A mistake in a system reaches the log with its file, its line and the fix. A misspelled hook, a hook with a wrong
// parameter list and a rate that no hook uses fail the build, which logs its warnings too. A function that is only near a
// hook's name is a warning, and the module loads. On Windows these builds run MSBuild, because a manager without a job
// system does not look for Ninja.
TEST(NativeUserModuleBuildLoad, AMistakeInASystemIsLoggedWithItsFileAndLine)
{
    const auto kv = LoadConfigOrFail();
    ASSERT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "mistakes";
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
    config.ModuleName = "SystemMistakes";
    config.ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
    config.DetectBase = "ComponentBase";
    std::error_code ec;
    fs::remove_all(root, ec);
    // No job pool: on Windows this row builds with the Visual Studio generator.
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));

    const std::string misspelled = BuildAndReadLogOfTheMistakes(manager, config, "void OnUpdat(ECS::World&, float) {}", false);
    EXPECT_NE(misspelled.find("Did you mean the hook 'OnUpdate'?"), std::string::npos) << misspelled;
    WriteFixtureFile(config.SourceDir / "Steps.h", StepsHeader("", "void ForEach(Step& step) { step.Length = 0.0f; }").c_str());
    const std::string wrongParameters =
        BuildAndReadLogOfTheMistakes(manager, config, "void OnUpdate(float) {} // @ge-readonyl", false);
    EXPECT_NE(wrongParameters.find("Fix: declare it public as `void OnUpdate(ECS::World& world, float dt)`, or give a function "
                                   "of your own another name."),
              std::string::npos)
        << wrongParameters;
    EXPECT_NE(wrongParameters.find("unknown marker '@ge-readonyl' has no effect. Fix: write '@ge-readonly', or delete the word.\n"),
              std::string::npos)
        << wrongParameters;
    // The mistakes in Steps.h are in the log of the same build as the one in Doors.h.
    EXPECT_NE(wrongParameters.find("the engine cannot run this 'ForEach' of the system 'Steps'. Fix: declare it as "
                                   "`void ForEach(Component& component, float dt)`"),
              std::string::npos)
        << wrongParameters;
    // The scanner does not know the type When.
    WriteFixtureFile(config.SourceDir / "Steps.h",
                     StepsHeader("using When = ECS::SystemCadence; When Cadence = When::Simulation; float Order = 1.0f;").c_str());
    const std::string rateWithoutAHook = BuildAndReadLogOfTheMistakes(
        manager, config, "static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);", false);
    EXPECT_NE(rateWithoutAHook.find("the system 'Doors' has a FixedUpdateRate and no OnFixedUpdate, so nothing uses the rate. Fix: "
                                    "write `void OnFixedUpdate(ECS::World& world, float dt)`"),
              std::string::npos)
        << rateWithoutAHook;
    EXPECT_NE(rateWithoutAHook.find("the system 'Steps' has a Cadence that is no public constant, so the engine cannot read it. Fix: "
                                    "declare it public as `static constexpr ECS::SystemCadence Cadence = ...;`."),
              std::string::npos)
        << rateWithoutAHook;
    EXPECT_NE(rateWithoutAHook.find("the system 'Steps' has an Order that is no public int constant, so the engine cannot read it. "
                                    "Fix: declare it public as `static constexpr int Order = N;`."),
              std::string::npos)
        << rateWithoutAHook;
    // Right code with each hook and each constant name that the scanner knows: those of the engine here and in the last
    // build, and there also members of the game with the other names. A check that the SDK does not have fails the build.
    WriteFixtureFile(config.SourceDir / "Steps.h",
                     StepsHeader("static constexpr int Order = 1; "
                                 "static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation; "
                                 "static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::EveryNRuns(2);")
                         .c_str());
    const std::string uncalled = BuildAndReadLogOfTheMistakes(manager, config, "void OnStat(int) {}", true);
    EXPECT_NE(uncalled.find("nothing calls 'OnStat' of the system 'Doors'"), std::string::npos) << uncalled;
    EXPECT_TRUE(uncalled.ends_with("or give a function of your own another name.\n")) << uncalled;
    EXPECT_EQ(uncalled.find("CUSTOMBUILD"), std::string::npos) << "the log shows MSBuild's words:\n" << uncalled;
    EXPECT_EQ(BuildAndReadLogOfTheMistakes(manager, config,
                                           "void OnStart(ECS::World&) {} void OnUpdate(ECS::World&, float) {} "
                                           "void OnFixedUpdate(ECS::World&, float) {} void OnPostSimulation(ECS::World&, float) {} "
                                           "static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0); "
                                           "float Rate = 0, UpdateRate = 0; int Cadence = 0; double Time = 0;",
                                           true),
              "");

    // The rate is no mistake in a base when the system that inherits it has the hook. A base can be abstract, and a line of the
    // module registers a component with a base of the module's own.
    WriteFixtureFile(config.SourceDir / "Walk.h",
                     "#pragma once\n#include \"Doors.h\"\n#include \"Steps.h\"\n"
                     "struct Walk : Doors { void OnFixedUpdate(ECS::World&, float) {} };\n"
                     "struct Strides : Walk { virtual ~Strides() = default; virtual float Length() const = 0; };\n"
                     "struct Runs : Strides { float Length() const override { return 2.0f; } };\n"
                     "struct LongStep : Step {};\nGE_REGISTER_COMPONENT(LongStep, Length);\n");
    EXPECT_EQ(BuildAndReadLogOfTheMistakes(
                  manager, config, "static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);", true),
              "");
}

// One file includes two headers that register an AI condition on the same line number, and a height function too.
TEST(NativeUserModuleBuildLoad, TwoHeadersRegisterAnAiNameAndAHeightFunctionOnTheSameLines)
{
    const auto kv = LoadConfigOrFail();
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "lines";
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
    config.ModuleName = "RegistrationLines";
    std::error_code ec;
    fs::remove_all(root, ec);
    for (const std::string name : {"LineHill", "LineDune"})
        WriteFixtureFile(config.SourceDir / (name + ".h"),
                         ("#pragma once\n#include <GameSDK/AiNames.h>\n#include <GameSDK/TerrainHeightFunction.h>\n"
                          "namespace " + name + "\n{\nusing namespace GameEngine;\n"
                          "inline void IsOn(const ECS::World&, const AIECS::AiArguments&, std::span<const ECS::EntityHandle>, std::span<uint8>) {}\n"
                          "struct Heights final : TerrainECS::ITerrainHeightFunction\n{\n"
                          "    explicit Heights(const TerrainECS::TerrainHeightFunctionContext&) {}\n"
                          "    void HeightRow(float32, std::span<const float32>, float32, std::span<float32>) const override {}\n"
                          "    TerrainECS::TerrainHeightRange HeightRange(float32, float32, float32, float32, float32) const override { return {}; }\n"
                          "};\n}\n"
                          "GE_REGISTER_AI_CONDITION(" + name + "::IsOn, \"" + name + "\")\n"
                          "GE_REGISTER_TERRAIN_HEIGHT_FUNCTION(" + name + "::Heights, \"" + name + "\")\n")
                             .c_str());
    WriteFixtureFile(config.SourceDir / "Lines.cpp", "#include \"LineHill.h\"\n#include \"LineDune.h\"\n");

    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    ASSERT_NO_FATAL_FAILURE(RunAndExpectSuccess(manager, config));
    const std::vector<std::string> conditions = GameEngine::AIECS::AiRegistry::Get().GetConditionNames();
    for (const char* name : {"LineHill", "LineDune"})
    {
        EXPECT_NE(std::ranges::find(conditions, name), conditions.end()) << name;
        EXPECT_TRUE(GameEngine::TerrainECS::TerrainService::IsHeightFunctionRegistered(name)) << name;
    }
}

// A system that never runs its own ForEach, one that runs the ForEach of another system a second time, and one that nothing can
// create each stop the build. With a template or a virtual ForEach in the base, each system runs one ForEach in a frame.
TEST(NativeUserModuleBuildLoad, EachPerEntitySystemRunsOneForEachInAFrame)
{
    const auto kv = LoadConfigOrFail();
    ASSERT_TRUE(kv.Contains("scanner")) << "missing config key: scanner";
    const fs::path root = fs::path(tu::ModuleBuildConfigValue(kv, "workdir")) / "foreach";
    ns::NativeBuildConfig config = MakeBaseConfig(kv, root, "Assets");
    config.ModuleName = "ForEachSystems";
    config.ComponentScannerExe = tu::ModuleBuildConfigValue(kv, "scanner");
    config.DetectBase = "ComponentBase";
    std::error_code ec;
    fs::remove_all(root, ec);
    JobSystem::WorkStealingThreadPool pool(1);
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    const std::string includes = "#pragma once\n#include <GameSDK/System.h>\n#include \"Components/Transform.h\"\n"
                                 "using GameEngine::Components::Transform;\n";

    WriteFixtureFile(config.SourceDir / "Burn.h",
                     (includes + "struct Burn : ECS::EntitySystem<Burn> { void ForEach(Transform& at, float dt) { at.Position.X += dt; } };\n"
                                 "struct FastBurn : Burn { void ForEach(Transform& at, float dt) { at.Position.Y += dt; } };\n"
                                 "struct SlowBurn : Burn {};\n"
                                 "struct Melt : ECS::EntitySystem<Melt> { virtual void ForEach(Transform& at, float dt) {} };\n"
                                 "struct WarmMelt : Melt { void ForEach(const Transform& at, float dt) {} };\n"
                                 "struct Bomb { virtual void Detonate(int count) = 0; };\n"
                                 "struct Mine : ECS::SystemBase, Bomb { void OnUpdate(ECS::World&, float) {} };\n")
                         .c_str());
    std::vector<std::string> errors;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
        EXPECT_FALSE(manager.BuildAndLoad(config).Compiled);
        Logger::Log::Flush();
    }
    std::string log;
    for (const std::string& error : errors)
        log += error + "\n";
    for (const char* message : {"the engine never runs the 'ForEach' of the system 'FastBurn', because its base 'Burn' does not give",
                                "the engine runs the 'ForEach' of the system 'Burn' twice, once for it and once for 'SlowBurn'",
                                "the engine never runs the 'ForEach' of the system 'WarmMelt', because it does not override",
                                "the engine cannot create the system 'Mine', because it is abstract", "Detonate"})
        EXPECT_NE(log.find(message), std::string::npos) << message << "\n" << log;

    WriteFixtureFile(config.SourceDir / "Burn.h",
                     (includes + "template <class Self> struct Burning : ECS::EntitySystem<Self>\n{\n    float Speed = 1.0f;\n"
                                 "    void ForEach(Transform& at, float dt) { at.Position.X += Speed * dt; }\n};\n"
                                 "struct Burn : Burning<Burn> {};\n"
                                 "struct FastBurn : Burning<FastBurn> { FastBurn() { Speed = 10.0f; } };\n"
                                 "struct ColdBurn : Burning<ColdBurn> { void ForEach(Transform& at, float dt) { at.Position.Y += dt; } };\n"
                                 "struct Melt : ECS::EntitySystem<Melt>\n{\n    virtual void ForEach(Transform& at, float dt) { at.Position.Z += dt; }\n};\n"
                                 "struct WarmMelt : Melt { void ForEach(Transform& at, float dt) { at.Position.Z += 10.0f * dt; } };\n")
                         .c_str());
    ns::ClearUserSystems();
    RunAndExpectSuccess(manager, config);

    ge::World world;
    const ge::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, GameEngine::Components::Transform{});
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 0.25f);
    ns::StopUserSystems(world);
    ns::ClearUserSystems();
    const auto* transform = world.GetComponent<GameEngine::Components::Transform>(entity);
    ASSERT_NE(transform, nullptr);
    EXPECT_DOUBLE_EQ(transform->Position.X, 0.25 + 2.5);
    EXPECT_DOUBLE_EQ(transform->Position.Y, 0.25);
    EXPECT_DOUBLE_EQ(transform->Position.Z, 0.25 + 2.5);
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
    CleaningScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    const ns::NativeBuildResult result = manager.BuildAndLoad(config);
    ASSERT_FALSE(result.Success()) << "a build of broken units succeeded";
    if (result.Output.find("FAILED: ") == std::string::npos)
        GTEST_SKIP() << "the build ran without Ninja, which alone names each failed unit: " << result.Error;
    const std::string count = std::to_string(units);
    EXPECT_NE(result.Error.find(count + " units failed, with " + count + " errors"), std::string::npos)
        << result.Error;
}
