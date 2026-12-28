// Pins the scripts project contract: the user's GameEngine.Scripts.csproj and the engine props and
// targets beside it that the editor rewrites (issue #333 for the engine half):
//  - EngineBinDir is a Condition-guarded last-known-good default (live builds pass
//    -p:EngineBinDir per invocation), refreshed whenever the project is (re)opened.
//  - A stale EngineBinDir pointing at a dead directory self-heals on rebind and
//    fires a loud engine-side ERROR naming the dead path.
//  - The baked MSBuild validation target turns the old silent Exists()-drop into
//    a build error when EngineBinDir is gone.
//  - Source/output paths are anchored to the csproj (project-relative) while the
//    layout stays inside the workspace, and never emitted as a "..\..\.." climb
//    into unrelated trees.
//  - EngineBinDir is the engine managed-assembly directory (ScriptingPaths::
//    ResolveEngineManagedDirectory): beside the executable, or Contents/Resources/Managed
//    inside a macOS app bundle — never a bare executable directory.
//  - The language settings (AllowUnsafeBlocks, ImplicitUsings, Nullable) are the
//    ones the compile-server request carries.
//  - The project is generated at the project root (issue #3004), and one left
//    inside Assets/ is removed when the project opens.
//  - The csproj belongs to the user: created once, then only a missing engine import is put
//    back; a package the user adds survives every regeneration.

#include <gtest/gtest.h>
#include "Assets/Packages/PackageCodeModules.h"
#include "Scripting/ScriptManager.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Scripting/PathResolver.h"
#include "Scripting/ScriptsProjectFile.h"
#include "../../Engine/Source/Scripting/ScriptsProjectFileInternal.h"
#include "Logger/Logger.h"
#include "Logger/CallbackSink.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{
std::string ReadFileText(const std::filesystem::path& path)
{
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void WriteFileText(const std::filesystem::path& path, const std::string& content)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream of(path, std::ios::trunc);
    of << content;
}

ScriptsConfig MakeConfig(const std::filesystem::path& ws)
{
    ScriptsConfig cfg{};
    cfg.workspaceRoot = ws;
    cfg.scriptsRoot = ws / "Assets";
    cfg.assembliesRoot = ws / "ScriptAssemblies";
    cfg.disableClr = true; // generation only; no CoreCLR needed
    cfg.enableHotReload = false;
    cfg.enableAsyncHotReload = false;
    cfg.enableAutoProjectGeneration = true;
    return cfg;
}

// What an earlier editor left in Assets/: a generated project, recognizable by
// the diagnostics target every generated scripts project carries.
constexpr const char* kStaleGeneratedProject =
    "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
    "  <Target Name=\"DumpCompileItems\" BeforeTargets=\"CoreCompile\" />\n"
    "</Project>\n";

std::filesystem::path EnginePropsPath(const std::filesystem::path& projectDir)
{
    return projectDir / "GameEngine.Scripts.Engine.props";
}

// The engine's half of the scripts project: the props, then the targets.
std::string EngineFilesText(const std::filesystem::path& projectDir)
{
    return ReadFileText(EnginePropsPath(projectDir)) + ReadFileText(projectDir / "GameEngine.Scripts.Engine.targets");
}

std::string LiveEngineBinDir()
{
    std::string dir = ScriptingPaths::ResolveEngineManagedDirectory().generic_string();
    if (!dir.empty() && dir.back() != '/')
        dir += '/';
    return dir;
}

// Captures log messages of one level for the duration of a test.
class LogCapture
{
  public:
    explicit LogCapture(Logger::LogLevel level) : m_Level(level)
    {
        Logger::Log::Initialize({});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        Logger::Log::AddSink(std::move(sink));
        m_CallbackId = m_Sink->RegisterCallback(
            [this](const Logger::LogMessage& msg)
            {
                if (msg.Level != m_Level)
                    return;
                std::lock_guard<std::mutex> lock(m_Mutex);
                m_Messages.push_back(std::string(msg.Message));
            });
    }

    ~LogCapture()
    {
        // The sink itself stays registered (Logger has no RemoveSink); with no
        // callbacks it is a no-op for subsequent tests.
        m_Sink->UnregisterCallback(m_CallbackId);
    }

    bool AnyContains(const std::string& needle)
    {
        Logger::Log::Flush(); // drain the async logger before inspecting
        std::lock_guard<std::mutex> lock(m_Mutex);
        for (const auto& e : m_Messages)
        {
            if (e.find(needle) != std::string::npos)
                return true;
        }
        return false;
    }

  private:
    Logger::LogLevel m_Level;
    Logger::CallbackSink* m_Sink = nullptr;
    uint64_t m_CallbackId = 0;
    std::mutex m_Mutex;
    std::vector<std::string> m_Messages;
};
} // namespace

TEST(ScriptsProjectGeneration, GeneratedProjectAnchorsPathsAndGuardsEngineBinDir)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojGen"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(MakeConfig(workspaceRoot), pool));

    // At the project root, where an IDE opening it puts new files beside Assets/,
    // and the same path the build pipeline's no-session fallback resolves.
    const std::filesystem::path projectPath = workspaceRoot / "GameEngine.Scripts.csproj";
    EXPECT_EQ(mgr.GeneratedProjectPath(), projectPath);
    EXPECT_EQ(ScriptManager::GeneratedProjectPathFor(workspaceRoot), projectPath);
    ASSERT_TRUE(std::filesystem::exists(projectPath));
    EXPECT_FALSE(std::filesystem::exists(workspaceRoot / "Assets" / "GameEngine.Scripts.csproj"));
    const std::string content = EngineFilesText(workspaceRoot);

    // EngineBinDir: Condition-guarded default holding the live engine location.
    EXPECT_NE(content.find("<EngineBinDir Condition=\"'$(EngineBinDir)' == ''\">" + LiveEngineBinDir() +
                           "</EngineBinDir>"),
              std::string::npos)
        << content;

    // Loud MSBuild-side validation replaces the silent Exists() drop.
    EXPECT_NE(content.find("ValidateEngineBinDir"), std::string::npos);
    EXPECT_NE(content.find("!Exists('$(EngineBinDir)')"), std::string::npos);

    // Sources anchored to the csproj: the scripts root beside it.
    EXPECT_NE(content.find("<Compile Include=\"Assets\\**\\*.cs\" Exclude=\"Assets\\**\\obj\\**;Assets\\**\\bin\\**\" />"),
              std::string::npos)
        << content;
    EXPECT_EQ(content.find("..\\..\\..\\..\\.."), std::string::npos) << content;

    // Output stays project-relative while assemblies live inside the workspace.
    EXPECT_NE(content.find("<OutputPath>ScriptAssemblies/</OutputPath>"), std::string::npos) << content;

    // The language settings the compile-server request carries.
    EXPECT_NE(content.find("<AllowUnsafeBlocks>true</AllowUnsafeBlocks>"), std::string::npos) << content;
    EXPECT_NE(content.find("<ImplicitUsings>enable</ImplicitUsings>"), std::string::npos) << content;
    EXPECT_NE(content.find("<Nullable>enable</Nullable>"), std::string::npos) << content;

    // A source generator that threw or did not load fails the build, as it fails the live compile. In the targets,
    // which the csproj imports last: a WarningsAsErrors of the user's own cannot replace it.
    const std::string targets = ReadFileText(workspaceRoot / "GameEngine.Scripts.Engine.targets");
    EXPECT_NE(targets.find("<WarningsAsErrors>$(WarningsAsErrors);CS8032;CS8034;CS8784;CS8785</WarningsAsErrors>"),
              std::string::npos)
        << targets;

    mgr.Shutdown();
}

TEST(ScriptsProjectGeneration, SelfHealsStaleEngineBinDirWithLoudDiagnostic)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojSelfHeal"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    const ScriptsConfig cfg = MakeConfig(workspaceRoot);
    ASSERT_TRUE(mgr.Initialize(cfg, pool));

    const std::filesystem::path projectPath = workspaceRoot / "GameEngine.Scripts.csproj";
    ASSERT_TRUE(std::filesystem::exists(projectPath));

    // Simulate a relocated Editor: the engine props were written by an exe whose
    // directory no longer exists.
    const std::string deadBinDir = "C:/GE_DeadEditorBin_Issue333/bin/DebugFast/";
    ASSERT_FALSE(std::filesystem::exists(deadBinDir));
    std::string content = ReadFileText(EnginePropsPath(workspaceRoot));
    const std::string liveElement =
        "<EngineBinDir Condition=\"'$(EngineBinDir)' == ''\">" + LiveEngineBinDir() + "</EngineBinDir>";
    const std::string staleElement =
        "<EngineBinDir Condition=\"'$(EngineBinDir)' == ''\">" + deadBinDir + "</EngineBinDir>";
    const auto pos = content.find(liveElement);
    ASSERT_NE(pos, std::string::npos);
    content.replace(pos, liveElement.size(), staleElement);
    WriteFileText(EnginePropsPath(workspaceRoot), content);

    LogCapture errors(Logger::LogLevel::Error);

    // Re-opening the project (rebind) must regenerate with the live location...
    ASSERT_TRUE(mgr.RebindProjectScripts(cfg));

    const std::string healed = ReadFileText(EnginePropsPath(workspaceRoot));
    EXPECT_NE(healed.find(LiveEngineBinDir()), std::string::npos) << healed;
    EXPECT_EQ(healed.find(deadBinDir), std::string::npos) << healed;

    // ...and say loudly why: the old EngineBinDir is gone.
    EXPECT_TRUE(errors.AnyContains("GE_DeadEditorBin_Issue333"));
    EXPECT_TRUE(errors.AnyContains("EngineBinDir"));

    mgr.Shutdown();
}

TEST(ScriptsProjectGeneration, PackageReferencesBakedAndRemovedWithModuleSet)
{
    // P4a FINDING 2a: the generated csproj is the only reference carrier for
    // MSBuild consumers (packaged Debug `dotnet build`, IDE loads) — package
    // runtime assemblies must appear as <Reference> items, Editor-kind ones
    // must not (GameEngine.Scripts.dll loads in the Player), and clearing the
    // package set must remove them again.
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojPkgRefs"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(MakeConfig(workspaceRoot), pool));

    PackageCodeModule runtime;
    runtime.PackageName = "ocean-pack";
    runtime.AssemblyName = "OceanPack";
    runtime.Kind = PackageModuleRecord::ModuleKind::Runtime;
    runtime.Lang = PackageModuleRecord::ModuleLang::CSharp;
    PackageCodeModule editor = runtime;
    editor.AssemblyName = "OceanPack.Editor";
    editor.Kind = PackageModuleRecord::ModuleKind::Editor;
    mgr.SetPackageCodeModules({runtime, editor}, {"OCEAN_PACK"});

    const std::filesystem::path projectPath = workspaceRoot / "GameEngine.Scripts.csproj";
    ASSERT_TRUE(std::filesystem::exists(projectPath));
    std::string content = ReadFileText(EnginePropsPath(workspaceRoot));

    // Packages dir anchored like OutputPath; reference presence-gated so IDE
    // loads before the first package compile stay clean.
    EXPECT_NE(content.find("<GamePackagesDir Condition=\"'$(GamePackagesDir)' == ''\">"
                           "ScriptAssemblies/Packages/</GamePackagesDir>"),
              std::string::npos)
        << content;
    EXPECT_NE(content.find("<Reference Include=\"OceanPack\" "
                           "Condition=\"Exists('$(GamePackagesDir)OceanPack.dll')\">"),
              std::string::npos)
        << content;
    EXPECT_NE(content.find("<HintPath>$(GamePackagesDir)OceanPack.dll</HintPath>"), std::string::npos)
        << content;
    EXPECT_EQ(content.find("OceanPack.Editor.dll"), std::string::npos) << content;

    // Clearing the set (project close / unmount) removes the baked references.
    mgr.SetPackageCodeModules({}, {});
    content = ReadFileText(EnginePropsPath(workspaceRoot));
    EXPECT_EQ(content.find("GamePackagesDir"), std::string::npos) << content;
    EXPECT_EQ(content.find("OceanPack"), std::string::npos) << content;

    mgr.Shutdown();
}

// A project last opened when the generated csproj lived inside Assets/: that
// file (and the IDE's .lscache beside it) is removed with an Info line when
// the project opens, at startup or by a project switch, and never rewritten.
TEST(ScriptsProjectGeneration, StaleProjectInsideAssetsIsRemovedOnOpen)
{
    const TestUtils::ScopedTempDir workspaceA(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojStaleA"));
    const std::filesystem::path& workspaceRootA = workspaceA.Path();
    const TestUtils::ScopedTempDir workspaceB(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojStaleB"));
    const std::filesystem::path& workspaceRootB = workspaceB.Path();
    for (const std::filesystem::path& workspaceRoot : {workspaceRootA, workspaceRootB})
    {
        WriteFileText(workspaceRoot / "Assets" / "GameEngine.Scripts.csproj", kStaleGeneratedProject);
        WriteFileText(workspaceRoot / "Assets" / "GameEngine.Scripts.csproj.lscache", "cache");
    }

    LogCapture infos(Logger::LogLevel::Info);
    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(MakeConfig(workspaceRootA), pool));

    EXPECT_FALSE(std::filesystem::exists(workspaceRootA / "Assets" / "GameEngine.Scripts.csproj"));
    EXPECT_FALSE(std::filesystem::exists(workspaceRootA / "Assets" / "GameEngine.Scripts.csproj.lscache"));
    EXPECT_TRUE(std::filesystem::exists(workspaceRootA / "GameEngine.Scripts.csproj"));
    EXPECT_TRUE(infos.AnyContains("Removed stale auto-generated scripts project '" +
                                  (workspaceRootA / "Assets" / "GameEngine.Scripts.csproj").string() + "'"));

    ASSERT_TRUE(mgr.RebindProjectScripts(MakeConfig(workspaceRootB)));

    EXPECT_FALSE(std::filesystem::exists(workspaceRootB / "Assets" / "GameEngine.Scripts.csproj"));
    EXPECT_FALSE(std::filesystem::exists(workspaceRootB / "Assets" / "GameEngine.Scripts.csproj.lscache"));
    EXPECT_TRUE(std::filesystem::exists(workspaceRootB / "GameEngine.Scripts.csproj"));
    EXPECT_TRUE(infos.AnyContains("Removed stale auto-generated scripts project '" +
                                  (workspaceRootB / "Assets" / "GameEngine.Scripts.csproj").string() + "'"));

    mgr.Shutdown();
}

// A hand-written project at the same path is the user's own: it stays,
// unchanged, and nothing claims it was removed.
TEST(ScriptsProjectGeneration, HandWrittenProjectInsideAssetsSurvivesOpen)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojHandWritten"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    const std::string handWritten =
        "<Project Sdk=\"Microsoft.NET.Sdk\"><PropertyGroup><TargetFramework>net10.0</TargetFramework>"
        "</PropertyGroup></Project>";
    const std::filesystem::path userProject = workspaceRoot / "Assets" / "GameEngine.Scripts.csproj";
    WriteFileText(userProject, handWritten);

    LogCapture infos(Logger::LogLevel::Info);
    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(MakeConfig(workspaceRoot), pool));

    ASSERT_TRUE(std::filesystem::exists(userProject));
    EXPECT_EQ(ReadFileText(userProject), handWritten);
    EXPECT_FALSE(infos.AnyContains("Removed stale auto-generated scripts project"));

    mgr.Shutdown();
}

// A stale generated project another program holds open (an IDE) cannot be
// deleted: the open continues, and the log says so with the fix instead of
// claiming a removal.
TEST(ScriptsProjectGeneration, StaleProjectThatCannotBeRemovedIsReportedNotClaimed)
{
#ifdef _WIN32
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojStaleHeld"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);
    const std::filesystem::path staleProject = workspaceRoot / "Assets" / "GameEngine.Scripts.csproj";

    LogCapture infos(Logger::LogLevel::Info);
    LogCapture warnings(Logger::LogLevel::Warning);
    {
        // The MSVC runtime opens without delete sharing, so the file cannot be
        // deleted while this stream holds it, as with an IDE's open handle.
        std::ofstream held(staleProject, std::ios::trunc);
        held << kStaleGeneratedProject;
        held.flush();

        JobSystem::WorkStealingThreadPool pool(2);
        ScriptManager mgr;
        ASSERT_TRUE(mgr.Initialize(MakeConfig(workspaceRoot), pool));

        EXPECT_TRUE(std::filesystem::exists(staleProject));
        EXPECT_FALSE(infos.AnyContains("Removed stale auto-generated scripts project"));
        EXPECT_TRUE(warnings.AnyContains("Could not remove stale auto-generated scripts project '" +
                                         staleProject.string() + "'"));
        EXPECT_TRUE(warnings.AnyContains("then delete it"));
        mgr.Shutdown();
    }
#else
    GTEST_SKIP() << "Holding a file open blocks its deletion only on Windows";
#endif
}

TEST(ScriptsProjectGeneration, CrossRootLayoutFallsBackToAbsoluteSourcePath)
{
    // The observed #333 instance: generated project directory and scripts root not
    // sharing the workspace produced a "..\..\..\..\.." Compile Include that
    // re-anchored to the repo root. Such layouts must bake the absolute scripts
    // root instead of a relative climb.
    const TestUtils::ScopedTempDir workspaceA(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojCrossRootA"));
    const std::filesystem::path& workspaceRootA = workspaceA.Path();
    const TestUtils::ScopedTempDir workspaceB(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojCrossRootB"));
    const std::filesystem::path& workspaceRootB = workspaceB.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRootA / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    ScriptsConfig cfg = MakeConfig(workspaceRootA);
    cfg.generatedProjectRoot = workspaceRootB; // outside the workspace
    ASSERT_TRUE(mgr.Initialize(cfg, pool));

    const std::filesystem::path projectPath = workspaceRootB / "GameEngine.Scripts.csproj";
    ASSERT_TRUE(std::filesystem::exists(projectPath));
    const std::string content = ReadFileText(EnginePropsPath(workspaceRootB));

    // Absolute scripts root, no relative climb out of the project directory.
    std::string scriptsRootWin = (workspaceRootA / "Assets").generic_string() + "/";
    for (auto& ch : scriptsRootWin)
    {
        if (ch == '/')
            ch = '\\';
    }
    EXPECT_NE(content.find("<Compile Include=\"" + scriptsRootWin + "**\\*.cs\" Exclude=\"" + scriptsRootWin
                           + "**\\obj\\**;" + scriptsRootWin + "**\\bin\\**\" />"),
              std::string::npos)
        << content;
    EXPECT_EQ(content.find("<Compile Include=\"..\\"), std::string::npos) << content;

    mgr.Shutdown();
}

// P4b FINDING B(1): a compiled package assembly left in ScriptAssemblies/Packages
// after its package is removed from Packages/manifest.json still LOADS next
// session (the hot-reload domain loads that directory wholesale), so its module
// initializer re-registers components for a package that no longer exists.
// SetPackageCodeModules — the per-project-open (re)mount hook — must prune
// dll/pdb files no resolved module produces, and keep the resolved ones.
TEST(ScriptsProjectGeneration, StalePackageAssembliesArePrunedOnPackageSetRebind)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsPkgPrune"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(MakeConfig(workspaceRoot), pool));

    const std::filesystem::path pkgDir = workspaceRoot / "ScriptAssemblies" / "Packages";
    const std::filesystem::path editorDir = pkgDir / "Editor";
    std::filesystem::create_directories(editorDir, ec);
    WriteFileText(pkgDir / "LivePack.dll", "live");
    WriteFileText(pkgDir / "GhostPack.dll", "stale");
    WriteFileText(pkgDir / "GhostPack.pdb", "stale");
    WriteFileText(editorDir / "GhostPack.Editor.dll", "stale");
    WriteFileText(pkgDir / "notes.txt", "unrelated"); // non-assembly files are left alone

    PackageCodeModule live;
    live.PackageName = "live-pack";
    live.AssemblyName = "LivePack";
    live.Lang = PackageModuleRecord::ModuleLang::CSharp;
    mgr.SetPackageCodeModules({live}, {});

    EXPECT_TRUE(std::filesystem::exists(pkgDir / "LivePack.dll"));
    EXPECT_FALSE(std::filesystem::exists(pkgDir / "GhostPack.dll"));
    EXPECT_FALSE(std::filesystem::exists(pkgDir / "GhostPack.pdb"));
    EXPECT_FALSE(std::filesystem::exists(editorDir / "GhostPack.Editor.dll"));
    EXPECT_TRUE(std::filesystem::exists(pkgDir / "notes.txt"));

    // Project close (empty resolution): nothing resolved -> nothing may load.
    mgr.SetPackageCodeModules({}, {});
    EXPECT_FALSE(std::filesystem::exists(pkgDir / "LivePack.dll"));

    mgr.Shutdown();
}

// Transition-session ordering: the managed domain's initial load (during
// ScriptManager::Initialize) ingests ScriptAssemblies/Packages[/Editor]
// wholesale BEFORE the app mounts packages and calls SetPackageCodeModules,
// so the mount-time prune alone lets a removed package's assembly load once
// more in the very session that removed it. Initialize must prune from a
// fresh resolution of the workspace manifest before any initial load.
TEST(ScriptsProjectGeneration, InitializePrunesStalePackageAssembliesFromFreshResolution)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsPkgPruneInit"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);

    // A package that still resolves, with Runtime + Editor CSharp modules
    // ("sample-pack" -> assemblies "SamplePack" / "SamplePack.Editor").
    // Both are discovered from the sources: the C# extension gives the
    // language, the Editor folder the kind. The manifest declares no modules.
    const std::filesystem::path pkgSrcDir = workspaceRoot / "Packages" / "sample-pack";
    WriteFileText(pkgSrcDir / "Scripts" / "Sample.cs", "// package module fixture");
    WriteFileText(pkgSrcDir / "Editor" / "SampleTool.cs", "// package module fixture");
    WriteFileText(pkgSrcDir / "package.json", R"({
        "name": "sample-pack",
        "version": "1.0.0"
    })");
    WriteFileText(workspaceRoot / "Packages" / "manifest.json", R"({
        "dependencies": { "sample-pack": "embedded" }
    })");

    // Its compiled outputs, plus outputs of a package that no longer resolves.
    const std::filesystem::path pkgOutDir = workspaceRoot / "ScriptAssemblies" / "Packages";
    const std::filesystem::path editorOutDir = pkgOutDir / "Editor";
    std::filesystem::create_directories(editorOutDir, ec);
    WriteFileText(pkgOutDir / "SamplePack.dll", "live");
    WriteFileText(editorOutDir / "SamplePack.Editor.dll", "live");
    WriteFileText(pkgOutDir / "GhostPack.dll", "stale");
    WriteFileText(pkgOutDir / "GhostPack.pdb", "stale");
    WriteFileText(editorOutDir / "GhostTool.Editor.dll", "stale");

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(MakeConfig(workspaceRoot), pool));

    // No SetPackageCodeModules call yet: Initialize itself must have pruned,
    // keeping everything the resolution accounts for (including Editor-kind).
    EXPECT_TRUE(std::filesystem::exists(pkgOutDir / "SamplePack.dll"));
    EXPECT_TRUE(std::filesystem::exists(editorOutDir / "SamplePack.Editor.dll"));
    EXPECT_FALSE(std::filesystem::exists(pkgOutDir / "GhostPack.dll"));
    EXPECT_FALSE(std::filesystem::exists(pkgOutDir / "GhostPack.pdb"));
    EXPECT_FALSE(std::filesystem::exists(editorOutDir / "GhostTool.Editor.dll"));

    mgr.Shutdown();
}

// The csproj belongs to the user: a package added to it survives every regeneration of the
// engine files, byte for byte.
TEST(ScriptsProjectGeneration, UserPackageReferenceSurvivesRegeneration)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojUserPackage"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    const ScriptsConfig cfg = MakeConfig(workspaceRoot);
    ASSERT_TRUE(mgr.Initialize(cfg, pool));

    const std::filesystem::path projectPath = workspaceRoot / "GameEngine.Scripts.csproj";
    std::string project = ReadFileText(projectPath);
    const std::size_t closing = project.rfind("  <Import Project=\"GameEngine.Scripts.Engine.targets\" />");
    ASSERT_NE(closing, std::string::npos) << project;
    project.insert(closing, "  <ItemGroup>\n    <PackageReference Include=\"Humanizer.Core\" Version=\"2.14.1\" />\n"
                            "  </ItemGroup>\n");
    WriteFileText(projectPath, project);

    ASSERT_TRUE(mgr.RebindProjectScripts(cfg));
    PackageCodeModule runtime;
    runtime.PackageName = "ocean-pack";
    runtime.AssemblyName = "OceanPack";
    runtime.Kind = PackageModuleRecord::ModuleKind::Runtime;
    runtime.Lang = PackageModuleRecord::ModuleLang::CSharp;
    mgr.SetPackageCodeModules({runtime}, {});

    EXPECT_EQ(ReadFileText(projectPath), project);
    EXPECT_NE(ReadFileText(EnginePropsPath(workspaceRoot)).find("OceanPack"), std::string::npos);

    mgr.Shutdown();
}

// Scripts come in through the glob in the engine props: a new script changes neither file.
TEST(ScriptsProjectGeneration, NewScriptChangesNoProjectFile)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojNewScript"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    const ScriptsConfig cfg = MakeConfig(workspaceRoot);
    ASSERT_TRUE(mgr.Initialize(cfg, pool));
    const std::filesystem::path projectPath = workspaceRoot / "GameEngine.Scripts.csproj";
    const std::string project = ReadFileText(projectPath);
    const std::string props = ReadFileText(EnginePropsPath(workspaceRoot));
    EXPECT_NE(props.find("<Compile Include=\"Assets\\**\\*.cs\""), std::string::npos) << props;

    WriteFileText(workspaceRoot / "Assets" / "Gameplay" / "NewScript.cs", "public static class NewScript {}\n");
    ASSERT_TRUE(mgr.RebindProjectScripts(cfg));

    EXPECT_EQ(ReadFileText(projectPath), project);
    EXPECT_EQ(ReadFileText(EnginePropsPath(workspaceRoot)), props);

    mgr.Shutdown();
}

// A removed engine import is put back with a warning; nothing else in the file changes.
TEST(ScriptsProjectGeneration, MissingEngineImportIsPutBack)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojMissingImport"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);
    const std::string userProject = "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                                    "  <Import Project=\"GameEngine.Scripts.Engine.props\" />\n"
                                    "  <ItemGroup>\n"
                                    "    <PackageReference Include=\"Humanizer.Core\" Version=\"2.14.1\" />\n"
                                    "  </ItemGroup>\n"
                                    "</Project>\n";
    WriteFileText(workspaceRoot / "GameEngine.Scripts.csproj", userProject);

    LogCapture warnings(Logger::LogLevel::Warning);
    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(MakeConfig(workspaceRoot), pool));

    std::string expected = userProject;
    expected.insert(expected.rfind("</Project>"), "  <Import Project=\"GameEngine.Scripts.Engine.targets\" />\n");
    EXPECT_EQ(ReadFileText(workspaceRoot / "GameEngine.Scripts.csproj"), expected);
    EXPECT_TRUE(warnings.AnyContains("Put back the import of GameEngine.Scripts.Engine.targets"));

    mgr.Shutdown();
}

// A deleted csproj comes back from the template, and the notice says its packages are gone.
TEST(ScriptsProjectGeneration, DeletedProjectIsCreatedAgainWithNotice)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojDeleted"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager mgr;
    const ScriptsConfig cfg = MakeConfig(workspaceRoot);
    ASSERT_TRUE(mgr.Initialize(cfg, pool));
    const std::filesystem::path projectPath = workspaceRoot / "GameEngine.Scripts.csproj";
    ASSERT_TRUE(std::filesystem::remove(projectPath, ec));

    LogCapture warnings(Logger::LogLevel::Warning);
    ASSERT_TRUE(mgr.RebindProjectScripts(cfg));

    EXPECT_EQ(ReadFileText(projectPath), ScriptsProjectFile::NewProjectText());
    EXPECT_TRUE(warnings.AnyContains("was missing and is created again"));

    mgr.Shutdown();
}

namespace
{
// The project folder's name holds a Greek and a Hebrew letter, which no ANSI code page holds together.
std::filesystem::path FolderWithLettersOutsideTheCodePage(const std::filesystem::path& parent)
{
    return parent / PathFromUtf8("\xCE\xA9\xD7\x90");
}
} // namespace

// The scripts of a project in such a folder start, and the project files are written there.
TEST(ScriptsProjectGeneration, AWorkspaceWithLettersOutsideTheCodePageGetsItsProject)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojUtf8"));
    const std::filesystem::path workspaceRoot = FolderWithLettersOutsideTheCodePage(workspace.Path());
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager manager;
    ASSERT_TRUE(manager.Initialize(MakeConfig(workspaceRoot), pool));

    EXPECT_TRUE(std::filesystem::exists(workspaceRoot / "GameEngine.Scripts.csproj"));
    const std::string content = EngineFilesText(workspaceRoot);
    EXPECT_NE(content.find("<OutputPath>ScriptAssemblies/</OutputPath>"), std::string::npos) << content;

    manager.Shutdown();
}

// A project switch to such a folder binds its scripts and writes its project files there.
TEST(ScriptsProjectGeneration, ARebindToAWorkspaceWithLettersOutsideTheCodePageGetsItsProject)
{
    const TestUtils::ScopedTempDir workspaceA(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojUtf8A"));
    const TestUtils::ScopedTempDir workspaceB(TestUtils::MakeUniqueTempDirectory("GE_ScriptsCsprojUtf8B"));
    const std::filesystem::path workspaceRootB = FolderWithLettersOutsideTheCodePage(workspaceB.Path());
    std::error_code ec;
    std::filesystem::create_directories(workspaceA.Path() / "Assets", ec);
    std::filesystem::create_directories(workspaceRootB / "Assets", ec);

    JobSystem::WorkStealingThreadPool pool(2);
    ScriptManager manager;
    ASSERT_TRUE(manager.Initialize(MakeConfig(workspaceA.Path()), pool));
    ASSERT_TRUE(manager.RebindProjectScripts(MakeConfig(workspaceRootB)));

    EXPECT_TRUE(std::filesystem::exists(workspaceRootB / "GameEngine.Scripts.csproj"));
    EXPECT_TRUE(std::filesystem::exists(EnginePropsPath(workspaceRootB)));

    manager.Shutdown();
}
