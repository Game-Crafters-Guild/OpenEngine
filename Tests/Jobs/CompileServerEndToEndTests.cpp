#include <gtest/gtest.h>
#include "CompileServerTestHost.h"
#include "Jobs/CompileServerClient.h"
#include "Jobs/PipeTransport.h"
#include "Jobs/WorkspaceId.h"
#include "Core/ApplicationPaths.h"
#include "Scripting/CoreCLRHost.h"
#include "Scripting/PackageScriptCompile.h"
#include "Scripting/PathResolver.h"
#include "TestTempDir.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>
#include <thread>

using namespace GameEngine;

constexpr const char* kRuntimeConfigMissing =
    "GameEngine.HotReload.runtimeconfig.json is not next to the test executable; build HotReloadPipelineTests to stage it";

static std::filesystem::path ResolveRuntimeConfigForCoreClr()
{
    // Optional override for CI / ad-hoc runs.
    if (const char* env = std::getenv("GE_SCRIPTS_RUNTIMECONFIG"))
    {
        std::filesystem::path p(env);
        if (!p.empty() && std::filesystem::exists(p))
            return p;
    }

    // Preferred: resolve relative to the running test executable (and staged outputs).
    std::filesystem::path p = ScriptingPaths::ResolveScriptsRuntimeConfig();
    if (!p.empty() && std::filesystem::exists(p))
        return p;

    // Fallback: accept a runtimeconfig in the current working directory.
    p = std::filesystem::current_path() / "GameEngine.HotReload.runtimeconfig.json";
    if (std::filesystem::exists(p))
        return p;

    return {};
}

static std::string WriteTempCs(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir);
    auto p = dir / "WarningSample.cs";
    std::ofstream f(p);
    f << "using System;\n";
    f << "class X { public int Y() { int unused = 0; return 1; } }\n"; // CS0219 warning only
    f.close();
    return p.string();
}

static std::string WriteBadTempCs(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir);
    auto p = dir / "BadSample.cs";
    std::ofstream f(p);
    f << "using System;\n";
    f << "class Broken { public void M() { Console.WriteLine(1) } }\n"; // missing semicolon -> error
    f.close();
    return p.string();
}

static void BuildAndExpect(const std::string& pipeName, const std::filesystem::path& ws, const std::vector<std::string>& allFiles,
                           bool expectSuccess, bool expectAsm) {
#ifdef _WIN32
    // Ensure server is started explicitly to avoid path issues in CI
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));
#endif

    // Use generic (forward-slash) paths to avoid JSON escaping issues on Windows
    std::string wsStr = std::filesystem::path(ws).generic_string();
    std::vector<std::string> filesNorm; filesNorm.reserve(allFiles.size());
    for (auto& p : allFiles) filesNorm.push_back(std::filesystem::path(p).generic_string());

    std::ostringstream json;
    json << "{";
    json << "\"ProjectRoot\":\"" << wsStr << "\",";
    json << "\"ChangedFiles\":[],\"AffectedFiles\":[],\"AllFiles\":[";
    for (size_t i=0;i<filesNorm.size();++i) { if (i) json << ","; json << "\"" << filesNorm[i] << "\""; }
    json << "],\"PreferredStrategy\":\"Incremental\",\"ForceFull\":false}";

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    bool ok = client.Compile(json.str(), resp);
    std::ostringstream diagnostics;
    diagnostics << "Errors:";
    for (auto& e : resp.Errors) diagnostics << "\n  " << e.FileUtf8 << ":" << e.Line << "," << e.Column << " " << e.Code << ": " << e.MessageUtf8;
    diagnostics << "\nWarnings:";
    for (auto& w : resp.Warnings) diagnostics << "\n  " << w.FileUtf8 << ":" << w.Line << "," << w.Column << " " << w.Code << ": " << w.MessageUtf8;
    // Compile() returns true only when the managed compile succeeded; for a
    // Success:false response it returns false but still fills the diagnostics.
    ASSERT_EQ(ok, expectSuccess) << diagnostics.str();
    if (resp.Success != expectSuccess)
        GTEST_FAIL() << "Unexpected success flag. " << diagnostics.str();
    if (expectSuccess) {
        EXPECT_EQ(!resp.AssemblyBytes.empty(), expectAsm);
    } else {
        EXPECT_FALSE(resp.Errors.empty());
        EXPECT_TRUE(resp.AssemblyBytes.empty());
    }
}

TEST(CompileServerEndToEnd, CompilesOneFileWithWarning) {
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_Workspace"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::string pipeName = CompileServerTestHost::UniquePipeName("Warn");

    std::string file = WriteTempCs(workspaceRoot);
    BuildAndExpect(pipeName, workspaceRoot, {file}, /*expectSuccess*/true, /*expectAsm*/true);
}

TEST(CompileServerEndToEnd, FailsOnInvalidSourceAndReturnsErrors) {
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_Workspace_Bad"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::string pipeName = CompileServerTestHost::UniquePipeName("Bad");

    std::string file = WriteBadTempCs(workspaceRoot);
    BuildAndExpect(pipeName, workspaceRoot, {file}, /*expectSuccess*/false, /*expectAsm*/false);
}

// A request that names an EngineBinDir must name the engine's script surface too: the server holds
// no list of its own, so it refuses such a request by name instead of compiling without it.
TEST(CompileServerEndToEnd, RequestWithAnEngineDirectoryAndNoScriptSurfaceIsRefused) {
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_Workspace_NoSurface"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::string pipeName = CompileServerTestHost::UniquePipeName("NoSurface");
    const std::string file = std::filesystem::path(WriteTempCs(workspaceRoot)).generic_string();
#ifdef _WIN32
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));
#endif
    std::ostringstream json;
    json << "{\"ProjectRoot\":\"" << workspaceRoot.generic_string() << "\",";
    json << "\"EngineBinDir\":\"" << workspaceRoot.generic_string() << "\",";
    json << "\"ChangedFiles\":[],\"AffectedFiles\":[],\"AllFiles\":[\"" << file << "\"],";
    json << "\"PreferredStrategy\":\"Full\",\"ForceFull\":true}";

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    EXPECT_FALSE(client.Compile(json.str(), resp));

    ASSERT_EQ(resp.Errors.size(), 1u);
    EXPECT_EQ(resp.Errors.front().Code, "GE0003");
    EXPECT_NE(resp.Errors.front().MessageUtf8.find("no ScriptSurface"), std::string::npos) << resp.Errors.front().MessageUtf8;
}

TEST(CompileServerEndToEnd, AssemblyLoadSmoke) {
#ifdef _WIN32
    // Arrange: workspace and simple source
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_Workspace_Load"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code errorCode;
    std::string pipeName = CompileServerTestHost::UniquePipeName("Load");

    std::ofstream f(workspaceRoot / "Foo.cs");
    f << "public static class Foo {";
    f << " public static int Add(int a,int b){return a+b;}";
    f << " public static int Smoke(){ return 42; }";
    f << " public static int Ping(){ return 7; }";
    f << "}";
    f.close();

    // Create request
    std::string projectRoot = workspaceRoot.generic_string();
    std::string fileStr = (workspaceRoot / "Foo.cs").generic_string();
    std::ostringstream json;
    json << "{";
    json << "\"ProjectRoot\":\"" << projectRoot << "\",";
    json << "\"ChangedFiles\":[],\"AffectedFiles\":[],\"AllFiles\":[\"" << fileStr << "\"],";
    json << "\"PreferredStrategy\":\"Full\",\"ForceFull\":true}";

    // Act: compile
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));
    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    ASSERT_TRUE(client.Compile(json.str(), resp));

    // Write bytes to disk in a temp bin dir
    std::filesystem::path outDir = workspaceRoot / "bin" / "GE_Temp";
    std::filesystem::create_directories(outDir, errorCode);
    auto dllPath = outDir / "GameEngine.Scripts.dll";
    std::ofstream df(dllPath, std::ios::binary);
    df.write(reinterpret_cast<const char*>(resp.AssemblyBytes.data()), (std::streamsize)resp.AssemblyBytes.size());
    df.close();
    if (!resp.PdbBytes.empty()) {
        std::ofstream pf(outDir / "GameEngine.Scripts.pdb", std::ios::binary);
        pf.write(reinterpret_cast<const char*>(resp.PdbBytes.data()), (std::streamsize)resp.PdbBytes.size());
    }

    // Init CoreCLR and try to load via HotReloadManager
    CoreCLRHost clr;
    std::filesystem::path runtimeConfig = ResolveRuntimeConfigForCoreClr();
    ASSERT_TRUE(std::filesystem::exists(runtimeConfig)) << kRuntimeConfigMissing;
    ASSERT_TRUE(clr.Initialize(runtimeConfig))
        << "CoreCLR did not start from " << runtimeConfig
        << "; the log names the failed hostfxr step. Install the .NET runtime that this file names.";

    // Load via the modern preload+swap path (the legacy HotReloadManager load
    // entry points were removed from CoreBridge and return -404).
    bool loadOk = clr.PreloadAndSwapFromPath(dllPath);
    ASSERT_TRUE(loadOk) << "PreloadAndSwapFromPath failed to load compiled assembly (managed error code="
                        << clr.GetLastManagedErrorCode() << ")";

    // Validate actual execution by invoking methods in the loaded assembly via command layer
    int32 execSmoke = clr.CallUserScriptsMethod("Smoke");
    EXPECT_EQ(execSmoke, 42) << "Unexpected Foo.Smoke result";
    int32 execPing = clr.CallUserScriptsMethod("Ping");
    EXPECT_EQ(execPing, 7) << "Unexpected Foo.Ping result";

#else
    GTEST_SKIP() << "Assembly load smoke only runs on Windows in this environment";
#endif
}

TEST(CompileServerEndToEnd, AssemblyReloadSmoke) {
#ifdef _WIN32
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_Workspace_Reload"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code errorCode;
    std::string pipeName = CompileServerTestHost::UniquePipeName("Reload");

    auto sourcePath = workspaceRoot / "Foo.cs";

    // Prepare CoreCLRHost once for the whole test
    CoreCLRHost clr;
    std::filesystem::path runtimeConfig = ResolveRuntimeConfigForCoreClr();
    ASSERT_TRUE(std::filesystem::exists(runtimeConfig)) << kRuntimeConfigMissing;
    ASSERT_TRUE(clr.Initialize(runtimeConfig));

    // v1: Smoke returns 42
    {
        std::ofstream f(sourcePath);
        f << "public static class Foo {";
        f << " public static int Smoke(){ return 42; }";
        f << "}";
        f.close();

        // Compile v1
        ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));
        std::ostringstream json;
        json << "{";
        json << "\"ProjectRoot\":\"" << workspaceRoot.generic_string() << "\",";
        json << "\"ChangedFiles\":[],\"AffectedFiles\":[],\"AllFiles\":[\"" << sourcePath.generic_string() << "\"],";
        json << "\"PreferredStrategy\":\"Full\",\"ForceFull\":true}";
        CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
        CompileServerResponse resp;
        ASSERT_TRUE(client.Compile(json.str(), resp));
        ASSERT_TRUE(resp.Success);

        // Write DLL to disk
        std::filesystem::path outDir = workspaceRoot / "bin" / "GE_Temp";
        std::filesystem::create_directories(outDir, errorCode);
        auto dllPath = outDir / "GameEngine.Scripts.dll";
        std::ofstream df(dllPath, std::ios::binary);
        df.write(reinterpret_cast<const char*>(resp.AssemblyBytes.data()), (std::streamsize)resp.AssemblyBytes.size());
        df.close();

        // Load v1 via the modern preload+swap path
        ASSERT_TRUE(clr.PreloadAndSwapFromPath(dllPath));
        int32 v1 = clr.CallUserScriptsMethod("Smoke");
        EXPECT_GE(v1, 0);
    }

    // v2: Smoke returns 99
    {
        std::ofstream f(sourcePath);
        f << "public static class Foo {";
        f << " public static int Smoke(){ return 99; }";
        f << "}";
        f.close();

        // Compile v2
        std::ostringstream json2;
        json2 << "{";
        json2 << "\"ProjectRoot\":\"" << workspaceRoot.generic_string() << "\",";
        json2 << "\"ChangedFiles\":[\"" << sourcePath.generic_string() << "\"],\"AffectedFiles\":[],\"AllFiles\":[\"" << sourcePath.generic_string() << "\"],";
        json2 << "\"PreferredStrategy\":\"Full\",\"ForceFull\":true}";
        CompileServerClient client2(std::unique_ptr<IHotReloadTransport>{}, pipeName);
        CompileServerResponse resp2;
        ASSERT_TRUE(client2.Compile(json2.str(), resp2));
        ASSERT_TRUE(resp2.Success);

        // Overwrite DLL on disk
        std::filesystem::path outDir = workspaceRoot / "bin" / "GE_Temp";
        std::filesystem::create_directories(outDir, errorCode);
        auto dllPath = outDir / "GameEngine.Scripts.dll";
        std::ofstream df2(dllPath, std::ios::binary | std::ios::trunc);
        df2.write(reinterpret_cast<const char*>(resp2.AssemblyBytes.data()), (std::streamsize)resp2.AssemblyBytes.size());
        df2.close();

        // RELOAD: preload the new bytes into a fresh context and swap —
        // this is the production hot-reload path.
        bool reloaded = clr.PreloadAndSwapFromPath(dllPath);
        if (!reloaded) {
            int32 managedErr = clr.GetLastManagedErrorCode();
            ADD_FAILURE() << "Reload failed; managed error code=" << managedErr;
        }
        ASSERT_TRUE(reloaded);
        int32 v2 = clr.CallUserScriptsMethod("Smoke");
        EXPECT_EQ(v2, 99) << "Reload did not reflect updated method result";
    }
#else
    GTEST_SKIP() << "Assembly reload smoke only runs on Windows in this environment";
#endif
}

TEST(CompileServerEndToEnd, NegativeCompileReportsDiagnostics) {
#ifdef _WIN32
    // Prepare a synthetic project with an intentional compile error
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_Workspace_Err"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    auto sourcePath = workspaceRoot / "Bad.cs";
    {
        std::ofstream f(sourcePath);
        f << "public static class Bad { public static int Oops() { return notDefined; } }"; // undefined symbol
        f.close();
    }

    std::string pipeName = CompileServerTestHost::UniquePipeName("Err");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    std::ostringstream json;
    json << "{";
    json << "\"ProjectRoot\":\"" << workspaceRoot.generic_string() << "\",";
    json << "\"ChangedFiles\":[],\"AffectedFiles\":[],\"AllFiles\":[\"" << sourcePath.generic_string() << "\"],";
    json << "\"PreferredStrategy\":\"Full\",\"ForceFull\":true}";

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    bool ok = client.Compile(json.str(), resp);
    EXPECT_FALSE(ok);
    EXPECT_FALSE(resp.Success);
    EXPECT_FALSE(resp.Errors.empty());
#else
    GTEST_SKIP() << "Negative compile test is Windows-only in this environment";
#endif
}






TEST(CompileServerEndToEnd, ReloadSoakTenCycles) {
#ifdef _WIN32
    CoreCLRHost clr;
    std::filesystem::path runtimeConfig = ResolveRuntimeConfigForCoreClr();
    ASSERT_TRUE(std::filesystem::exists(runtimeConfig)) << kRuntimeConfigMissing;
    ASSERT_TRUE(clr.Initialize(runtimeConfig));

    // Prepare script that returns a counter value we update
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_Workspace_Soak"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    auto sourcePath = workspaceRoot / "Foo.cs";

    auto writeSource = [&](int v){
        std::ofstream f(sourcePath);
        f << "public static class Foo { public static int Val(){ return " << v << "; } }";
        f.close(); };

    std::string pipeName = CompileServerTestHost::UniquePipeName("Soak");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    auto buildOnce = [&](){
        std::ostringstream json;
        json << "{";
        json << "\"ProjectRoot\":\"" << workspaceRoot.generic_string() << "\",";
        json << "\"ChangedFiles\":[],\"AffectedFiles\":[],\"AllFiles\":[\"" << sourcePath.generic_string() << "\"],";
        json << "\"PreferredStrategy\":\"Full\",\"ForceFull\":true}";
        CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
        CompileServerResponse resp; bool ok = client.Compile(json.str(), resp);
        if (!ok || !resp.Success) { return std::filesystem::path(); }
        auto outDir = workspaceRoot / "bin" / "GE_Temp"; std::filesystem::create_directories(outDir);
        auto dllPath = outDir / "GameEngine.Scripts.dll";
        std::ofstream df(dllPath, std::ios::binary);
        df.write(reinterpret_cast<const char*>(resp.AssemblyBytes.data()), (std::streamsize)resp.AssemblyBytes.size()); df.close();
        return dllPath; };

    writeSource(1); auto dll = buildOnce(); ASSERT_TRUE(!dll.empty()); ASSERT_TRUE(clr.PreloadAndSwapFromPath(dll)); EXPECT_EQ(clr.CallUserScriptsMethod("Val"), 1);

    for (int i=2;i<=11;++i){
        writeSource(i); dll = buildOnce();
        ASSERT_TRUE(!dll.empty());
        // Reload via the production preload+swap path and assert new behavior
        bool ok = clr.PreloadAndSwapFromPath(dll);
        if (!ok) {
            int err = clr.GetLastManagedErrorCode();
            ADD_FAILURE() << "Reload failed at iteration " << i << ", managed error=" << err;
            break;
        }
        EXPECT_EQ(clr.CallUserScriptsMethod("Val"), i);
    }
#else
    GTEST_SKIP() << "Reload soak test is Windows-only in this environment";
#endif
}


TEST(CompileServerEndToEnd, ManagedExceptionPropagatesAsNegative) {
#ifdef _WIN32
    CoreCLRHost clr;
    std::filesystem::path runtimeConfig = ResolveRuntimeConfigForCoreClr();
    ASSERT_TRUE(std::filesystem::exists(runtimeConfig)) << kRuntimeConfigMissing;
    ASSERT_TRUE(clr.Initialize(runtimeConfig));

    // Script method throws
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_Workspace_ErrThrow"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    auto sourcePath = workspaceRoot / "Thrower.cs";
    {
        std::ofstream f(sourcePath);
        f << "using System; public static class Thrower { public static int Boom(){ throw new InvalidOperationException(\"boom\"); } }";
        f.close();
    }

    std::string pipeName = CompileServerTestHost::UniquePipeName("Throw");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    std::ostringstream json;
    json << "{";
    json << "\"ProjectRoot\":\"" << workspaceRoot.generic_string() << "\",";
    json << "\"ChangedFiles\":[],\"AffectedFiles\":[],\"AllFiles\":[\"" << sourcePath.generic_string() << "\"],";
    json << "\"PreferredStrategy\":\"Full\",\"ForceFull\":true}";

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    ASSERT_TRUE(client.Compile(json.str(), resp));
    ASSERT_TRUE(resp.Success);
    auto outDir = workspaceRoot / "bin" / "GE_Temp"; std::filesystem::create_directories(outDir);
    auto dllPath = outDir / "GameEngine.Scripts.dll";
    std::ofstream df(dllPath, std::ios::binary);
    df.write(reinterpret_cast<const char*>(resp.AssemblyBytes.data()), (std::streamsize)resp.AssemblyBytes.size()); df.close();

    ASSERT_TRUE(clr.PreloadAndSwapFromPath(dllPath));
    int32 rc = clr.CallUserScriptsMethod("Boom");
    EXPECT_LT(rc, 0);
#else
    GTEST_SKIP() << "Managed exception propagation test is Windows-only in this environment";
#endif
}


TEST(CompileServerEndToEnd, CallWithArgumentsAddsTwoInts) {
#ifdef _WIN32
    CoreCLRHost clr;
    std::filesystem::path runtimeConfig = ResolveRuntimeConfigForCoreClr();
    ASSERT_TRUE(std::filesystem::exists(runtimeConfig)) << kRuntimeConfigMissing;
    ASSERT_TRUE(clr.Initialize(runtimeConfig));

    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_Workspace_CallArgs"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    auto sourcePath = workspaceRoot / "FooArgs.cs";
    {
        std::ofstream f(sourcePath);
        f << "namespace GameEngine.Scripts { public static class Foo { public static int Add(int a,int b){ return a+b; } } }";
        f.close();
    }

    std::string pipeName = CompileServerTestHost::UniquePipeName("CallArgs");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    std::ostringstream json;
    json << "{";
    json << "\"ProjectRoot\":\"" << workspaceRoot.generic_string() << "\",";
    json << "\"ChangedFiles\":[],\"AffectedFiles\":[],\"AllFiles\":[\"" << sourcePath.generic_string() << "\"],";
    json << "\"PreferredStrategy\":\"Full\",\"ForceFull\":true}";

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp; ASSERT_TRUE(client.Compile(json.str(), resp)); ASSERT_TRUE(resp.Success);

    auto outDir = workspaceRoot / "bin" / "GE_Temp"; std::filesystem::create_directories(outDir);
    auto dllPath = outDir / "GameEngine.Scripts.dll";
    std::ofstream df(dllPath, std::ios::binary); df.write(reinterpret_cast<const char*>(resp.AssemblyBytes.data()), (std::streamsize)resp.AssemblyBytes.size()); df.close();

    ASSERT_TRUE(clr.PreloadAndSwapFromPath(dllPath));
    // Dump assembly info to help debug method discovery and assert positive type count
    // INFO command removed; directly invoke methods
    int32 rc = clr.CallUserScriptsMethod("GameEngine.Scripts.Foo.Add?i32=3&i32=4");
    EXPECT_EQ(rc, 7);
#else
    GTEST_SKIP() << "Argument passing test is Windows-only in this environment";
#endif
}

// ---------------------------------------------------------------------------
// Source-generator diagnostics reach the response AND decide its success flag.
//
// A generator reports its failures through the driver's out-parameter, not
// through emitResult: Roslyn still emits a valid assembly for a compilation
// whose generator errored, just missing what that generator would have added.
// So a server that gates only on emitResult.Success answers "Success" with a
// registration-less assembly, and the user's GameSystem/IEntitySystem silently
// stops being scheduled.
//
// Both legs run against a REAL host with EngineBinDir pointed at this exe's
// directory, where the build stages SourceGenerators/EntitySystemGenerator.dll
// and GameEngine.Scripting.ABI.dll.
// ---------------------------------------------------------------------------
#ifdef _WIN32
namespace {

bool HasDiagnostic(const std::vector<CompileServerDiagnostic>& diags, const char* code)
{
    return std::any_of(diags.begin(), diags.end(),
                       [code](const CompileServerDiagnostic& d) { return d.Code == code; });
}

std::string DumpDiagnostics(const CompileServerResponse& resp)
{
    std::ostringstream oss;
    oss << "Errors:";
    for (const auto& e : resp.Errors) oss << "\n  " << e.Code << ": " << e.MessageUtf8;
    oss << "\nWarnings:";
    for (const auto& w : resp.Warnings) oss << "\n  " << w.Code << ": " << w.MessageUtf8;
    return oss.str();
}

CompileServerRequestDesc MakeGeneratorRequest(const std::filesystem::path& workspace,
                                              const std::string& assemblyName)
{
    const std::filesystem::path exeDir = ApplicationPaths::GetExecutableDirectory();
    CompileServerRequestDesc desc;
    desc.ProjectRoot = workspace;
    desc.AssemblyName = assemblyName;
    desc.EngineBinDir = exeDir;
    desc.SourceRoots = {workspace};
    desc.References = {exeDir / "GameEngine.Scripting.ABI.dll"};
    return desc;
}

} // namespace

// A generator ERROR must fail the compile and suppress the assembly.
// GE0018: a GameSystem the generator cannot construct — neither the generated
// registration nor the runtime's reflection discovery can instantiate it.
TEST(CompileServerEndToEnd, GeneratorErrorFailsCompile) {
    const std::filesystem::path exeDir = ApplicationPaths::GetExecutableDirectory();
    ASSERT_TRUE(std::filesystem::exists(exeDir / "SourceGenerators" / "EntitySystemGenerator.dll"))
        << "generator not staged next to the test exe — the assertions below would pass vacuously";
    ASSERT_TRUE(std::filesystem::exists(exeDir / "GameEngine.Scripting.ABI.dll"));

    const std::string pipeName = CompileServerTestHost::UniquePipeName("GenErr");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_GenErr"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    {
        std::ofstream f(workspaceRoot / "NoCtorSystem.cs", std::ios::trunc);
        f << "using GameEngine.Scripting;\n"
             "public partial class NoCtorSystem : GameSystem\n"
             "{\n"
             "    private NoCtorSystem(int unused) { }\n"
             "    public override void OnCreate() { }\n"
             "}\n";
    }

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    const bool ok = client.Compile(
        BuildCompileServerRequestJson(MakeGeneratorRequest(workspaceRoot, "GenErrScripts")), resp);

    EXPECT_FALSE(ok);
    EXPECT_FALSE(resp.Success) << DumpDiagnostics(resp);
    EXPECT_TRUE(HasDiagnostic(resp.Errors, "GE0018")) << DumpDiagnostics(resp);
    EXPECT_TRUE(resp.AssemblyBytes.empty())
        << "a build that failed on a generator error must not hand back an assembly";

    CompileServerTestHost::ReapHostsOnPipe(pipeName);
}

// A generator WARNING must not fail the compile. Doubles as the positive control
// for the test above: it proves the generator really loaded and ran, so a
// GE0018-shaped failure there is the diagnostic and not an ambient breakage.
// GE0017: a non-partial GameSystem gets no generated registration, but the
// runtime's reflection discovery still finds and runs it.
TEST(CompileServerEndToEnd, GeneratorWarningKeepsCompileSuccessful) {
    const std::filesystem::path exeDir = ApplicationPaths::GetExecutableDirectory();
    ASSERT_TRUE(std::filesystem::exists(exeDir / "SourceGenerators" / "EntitySystemGenerator.dll"))
        << "generator not staged next to the test exe — the assertions below would pass vacuously";

    const std::string pipeName = CompileServerTestHost::UniquePipeName("GenWarn");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_GenWarn"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    {
        std::ofstream f(workspaceRoot / "NotPartialSystem.cs", std::ios::trunc);
        f << "using GameEngine.Scripting;\n"
             "public class NotPartialSystem : GameSystem\n"
             "{\n"
             "    public override void OnCreate() { }\n"
             "}\n";
    }

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    const bool ok = client.Compile(
        BuildCompileServerRequestJson(MakeGeneratorRequest(workspaceRoot, "GenWarnScripts")), resp);

    EXPECT_TRUE(ok) << DumpDiagnostics(resp);
    EXPECT_TRUE(resp.Success) << DumpDiagnostics(resp);
    EXPECT_TRUE(HasDiagnostic(resp.Warnings, "GE0017")) << DumpDiagnostics(resp);
    EXPECT_FALSE(HasDiagnostic(resp.Errors, "GE0017")) << DumpDiagnostics(resp);
    EXPECT_FALSE(resp.AssemblyBytes.empty());

    CompileServerTestHost::ReapHostsOnPipe(pipeName);
}

namespace {

// Compiles one IEntitySystem whose Execute takes `entityParameter` after a component,
// through a real host with the staged generator and the script surface assemblies.
CompileServerResponse CompileEntitySystemWithParameter(const char* tag, const char* entityParameter)
{
    const std::filesystem::path exeDir = ApplicationPaths::GetExecutableDirectory();
    EXPECT_TRUE(std::filesystem::exists(exeDir / "SourceGenerators" / "EntitySystemGenerator.dll"))
        << "generator not staged next to the test exe";
    EXPECT_TRUE(std::filesystem::exists(exeDir / "GameEngine.ECS.ABI.dll"))
        << "GameEngine.Entity is declared in the ECS assembly";

    const std::string pipeName = CompileServerTestHost::UniquePipeName(tag);
    EXPECT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    const std::filesystem::path workspace = std::filesystem::temp_directory_path() / (std::string("GE_EndToEnd_") + tag);
    std::error_code error;
    std::filesystem::remove_all(workspace, error);
    std::filesystem::create_directories(workspace, error);
    {
        std::ofstream file(workspace / "RegenerateSystem.cs", std::ios::trunc);
        file << "using System.Runtime.InteropServices;\n"
             "using GameEngine;\n"
             "using GameEngine.Scripting;\n"
             "[StructLayout(LayoutKind.Sequential)]\n"
             "public struct Health : IComponent { public float Value; }\n"
             "public partial struct RegenerateSystem : IEntitySystem\n"
             "{\n"
             "    public void Execute(ref Health health, "
          << entityParameter
          << ", float deltaTime) { health.Value += deltaTime; }\n"
             "}\n";
    }

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse response;
    client.Compile(BuildCompileServerRequestJson(MakeGeneratorRequest(workspace, std::string(tag) + "Scripts")), response);
    CompileServerTestHost::ReapHostsOnPipe(pipeName);
    return response;
}

} // namespace

// An Execute that takes an Entity compiles: the generated loop passes the row's Entity.
TEST(CompileServerEndToEnd, EntitySystemTakesTheCurrentEntity) {
    const CompileServerResponse response = CompileEntitySystemWithParameter("GenEntity", "Entity self");

    EXPECT_TRUE(response.Success) << DumpDiagnostics(response);
    EXPECT_TRUE(response.Errors.empty()) << DumpDiagnostics(response);
    EXPECT_FALSE(response.AssemblyBytes.empty());
}

// An Execute that takes the entity as a raw integer fails with GE0004, and the message states the fix.
TEST(CompileServerEndToEnd, EntitySystemRefusesARawEntityId) {
    const CompileServerResponse response = CompileEntitySystemWithParameter("GenRawId", "uint entityId");

    EXPECT_FALSE(response.Success) << DumpDiagnostics(response);
    const auto ge0004 = std::find_if(response.Errors.begin(), response.Errors.end(),
                                     [](const CompileServerDiagnostic& diagnostic) { return diagnostic.Code == "GE0004"; });
    ASSERT_NE(ge0004, response.Errors.end()) << DumpDiagnostics(response);
    EXPECT_NE(ge0004->MessageUtf8.find("an Entity to get the current entity"), std::string::npos) << ge0004->MessageUtf8;
}

// The compile server parses at C# 14 (Program.cs, s_ParseOptions): the language `dotnet build` picks
// for net10.0. The language follows the target framework: 9 + (major - 5).
static_assert(std::string_view(kScriptTargetFramework) == "net10.0",
              "kScriptTargetFramework moved: set the compile server's s_ParseOptions to C# 9 + (major - 5)");

// The live compile of the editor's request accepts what `dotnet build` of a net10.0 script project
// accepts: C# 14, here an extension property.
TEST(CompileServerEndToEnd, CompilesCSharp14ExtensionProperty) {
    const std::string pipeName = CompileServerTestHost::UniquePipeName("CSharp14");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_CSharp14"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    {
        std::ofstream source(workspaceRoot / "ExtensionProperty.cs", std::ios::trunc);
        source << "static class ListExtensions { extension(List<int> list) { public int Doubled => list.Count * 2; } }\n"
                  "class User { public int M() => new List<int> { 1 }.Doubled; }\n";
    }

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    const bool ok = client.Compile(
        BuildCompileServerRequestJson(MakeGeneratorRequest(workspaceRoot, "CSharp14Scripts")), resp);

    EXPECT_TRUE(ok) << DumpDiagnostics(resp);
    EXPECT_TRUE(resp.Success) << DumpDiagnostics(resp);
    EXPECT_FALSE(resp.AssemblyBytes.empty());

    CompileServerTestHost::ReapHostsOnPipe(pipeName);
}

// The ECS assembly declares Entity: code that references GameEngine.ECS.ABI alone names it.
TEST(CompileServerEndToEnd, EcsAssemblyDeclaresEntity) {
    const std::filesystem::path ecsAssembly = ApplicationPaths::GetExecutableDirectory() / "GameEngine.ECS.ABI.dll";
    ASSERT_TRUE(std::filesystem::exists(ecsAssembly));

    const std::string pipeName = CompileServerTestHost::UniquePipeName("EcsEntity");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_EcsEntity"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    {
        std::ofstream source(workspaceRoot / "UsesEntity.cs", std::ios::trunc);
        source << "public static class UsesEntity\n"
                  "{\n"
                  "    public static bool IsNone(GameEngine.Entity entity) => entity == GameEngine.Entity.None;\n"
                  "}\n";
    }

    CompileServerRequestDesc desc;
    desc.ProjectRoot = workspaceRoot;
    desc.AssemblyName = "EcsEntityScripts";
    desc.SourceRoots = {workspaceRoot};
    desc.References = {ecsAssembly};

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    const bool ok = client.Compile(BuildCompileServerRequestJson(desc), resp);

    EXPECT_TRUE(ok) << DumpDiagnostics(resp);
    EXPECT_TRUE(resp.Success) << DumpDiagnostics(resp);
    EXPECT_FALSE(resp.AssemblyBytes.empty());

    CompileServerTestHost::ReapHostsOnPipe(pipeName);
}

// A script reads a module's view of an entity, `entity.Physics`, with its methods and its events, in the
// live compile: the view is an extension property of Entity in namespace GameEngine.Scripting.
TEST(CompileServerEndToEnd, ScriptReadsTheModuleViewOfAnEntity) {
    const std::string pipeName = CompileServerTestHost::UniquePipeName("EntityView");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_EntityView"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    {
        std::ofstream source(workspaceRoot / "KickBall.cs", std::ios::trunc);
        source << "using System.Numerics;\n"
                  "using GameEngine;\n"
                  "using GameEngine.Scripting;\n"
                  "public static class KickBall\n"
                  "{\n"
                  "    private static void OnHit(in ContactEvent e) { }\n"
                  "    public static Entity Kick(Entity ball)\n"
                  "    {\n"
                  "        ball.Physics.AddImpulse(new Vector3(0f, 2f, 5f));\n"
                  "        ball.Physics.ContactBegin += OnHit;\n"
                  "        ball.Physics.ContactBegin -= OnHit;\n"
                  "        return ball.Physics.Entity;\n"
                  "    }\n"
                  "}\n";
    }

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    const bool ok = client.Compile(
        BuildCompileServerRequestJson(MakeGeneratorRequest(workspaceRoot, "EntityViewScripts")), resp);

    EXPECT_TRUE(ok) << DumpDiagnostics(resp);
    EXPECT_TRUE(resp.Success) << DumpDiagnostics(resp);
    EXPECT_FALSE(resp.AssemblyBytes.empty());

    CompileServerTestHost::ReapHostsOnPipe(pipeName);
}

// A script in the form of the new-script templates (the global namespace, `using GameEngine.Scripting;` and no
// `using GameEngine;`) reads the view of an entity that it reaches through a payload and never names by type.
TEST(CompileServerEndToEnd, TemplateScriptReadsTheModuleViewOfAPayloadEntity) {
    const std::string pipeName = CompileServerTestHost::UniquePipeName("TemplateView");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_TemplateView"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    {
        std::ofstream source(workspaceRoot / "Kicker.cs", std::ios::trunc);
        source << "using GameEngine.Scripting;\n"
                  "\n"
                  "public class Kicker : GameSystem\n"
                  "{\n"
                  "    private static void OnHit(in ContactEvent e) =>\n"
                  "        e.Other.Physics.AddImpulse(new System.Numerics.Vector3(0f, 2f, 5f));\n"
                  "}\n";
    }

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse resp;
    const bool ok = client.Compile(
        BuildCompileServerRequestJson(MakeGeneratorRequest(workspaceRoot, "TemplateViewScripts")), resp);

    EXPECT_TRUE(ok) << DumpDiagnostics(resp);
    EXPECT_TRUE(resp.Success) << DumpDiagnostics(resp);
    EXPECT_FALSE(resp.AssemblyBytes.empty());

    CompileServerTestHost::ReapHostsOnPipe(pipeName);
}

namespace {

// One entity position of the ECS world API (WorldHandle, ComponentType<T>, ChunkQueryNative): a line that uses
// it with an Entity, and the same line with a raw uint id.
struct WorldApiCall
{
    const char* EntityForm;
    const char* RawForm;
};

constexpr WorldApiCall kWorldApiCalls[] = {
    {"world.CreateEmptyEntity(\"Child\", entity);", "world.CreateEmptyEntity(\"Child\", id);"},
    {"Entity created = world.CreateEmptyEntity(\"Root\");", "uint created = world.CreateEmptyEntity(\"Root\");"},
    {"world.CreatePrimitive(PrimitiveType.Cube, \"Child\", entity);",
     "world.CreatePrimitive(PrimitiveType.Cube, \"Child\", id);"},
    {"Entity primitive = world.CreatePrimitive(PrimitiveType.Cube, \"Root\");",
     "uint primitive = world.CreatePrimitive(PrimitiveType.Cube, \"Root\");"},
    {"world.IsEntityValid(entity);", "world.IsEntityValid(id);"},
    {"world.DestroyEntity(entity);", "world.DestroyEntity(id);"},
    {"world.SetName(entity, \"Name\");", "world.SetName(id, \"Name\");"},
    {"world.GetName(entity);", "world.GetName(id);"},
    {"world.SetComponentBytes(entity, type, new byte[4]);", "world.SetComponentBytes(id, type, new byte[4]);"},
    {"world.GetComponentBytes(entity, type);", "world.GetComponentBytes(id, type);"},
    {"world.TryGetComponentBytesInto(entity, type, new byte[4], out _);",
     "world.TryGetComponentBytesInto(id, type, new byte[4], out _);"},
    {"world.HasComponent(entity, type);", "world.HasComponent(id, type);"},
    {"world.IsEnabled<WorldApiScore>(entity);", "world.IsEnabled<WorldApiScore>(id);"},
    {"world.RemoveComponent(entity, type);", "world.RemoveComponent(id, type);"},
    {"ComponentType<WorldApiScore>.Set(in world, entity, in score);",
     "ComponentType<WorldApiScore>.Set(in world, id, in score);"},
    {"ComponentType<WorldApiScore>.Get(in world, entity);", "ComponentType<WorldApiScore>.Get(in world, id);"},
    {"ReadOnlySpan<Entity> chunk = ChunkQueryNative.GetChunkEntities(query, 0, 0);",
     "ReadOnlySpan<uint> chunk = ChunkQueryNative.GetChunkEntities(query, 0, 0);"},
    {"ChunkQueryNative.HasComponent(world.Handle, entity, type);",
     "ChunkQueryNative.HasComponent(world.Handle, id, type);"},
    {"Entity raw = ChunkQueryNative.CreateEntityRaw(world.Handle);",
     "uint raw = ChunkQueryNative.CreateEntityRaw(world.Handle);"},
    {"ChunkQueryNative.DeferCommand(world.Handle, 1, entity, 0, null, 0);",
     "ChunkQueryNative.DeferCommand(world.Handle, 1, id, 0, null, 0);"},
    {"ChunkQueryNative.SetEntityEnabled(world.Handle, entity, false);",
     "ChunkQueryNative.SetEntityEnabled(world.Handle, id, false);"},
    {"ChunkQueryNative.SpawnPrefab(world.Handle, null, null, entity);",
     "ChunkQueryNative.SpawnPrefab(world.Handle, null, null, id);"},
    {"Entity spawned = ChunkQueryNative.SpawnPrefab(world.Handle, null, null, default);",
     "uint spawned = ChunkQueryNative.SpawnPrefab(world.Handle, null, null, default);"},
    {"ChunkQueryNative.DespawnPrefab(world.Handle, entity);", "ChunkQueryNative.DespawnPrefab(world.Handle, id);"},
};

constexpr const char* kWorldApiScriptPrologue = "using System;\n"
                                                "using GameEngine;\n"
                                                "using GameEngine.ECS;\n"
                                                "using GameEngine.ECS.Internal;\n"
                                                "public struct WorldApiScore { public int Value; }\n"
                                                "public static unsafe class WorldApiCalls\n"
                                                "{\n"
                                                "    public static void Run(WorldHandle world, ulong query, Entity entity, uint id)\n"
                                                "    {\n"
                                                "        ulong type = ComponentType<WorldApiScore>.CachedId;\n"
                                                "        var score = new WorldApiScore();\n";

// The 1-based source line of kWorldApiCalls[index] in the script that CompileWorldApiScript writes.
int WorldApiCallLine(std::size_t index)
{
    const std::string_view prologue = kWorldApiScriptPrologue;
    return static_cast<int>(std::count(prologue.begin(), prologue.end(), '\n') + index) + 1;
}

// Compiles a script that holds every line of kWorldApiCalls, in its Entity form or its raw form, one per line,
// through a real host with the script surface assemblies.
CompileServerResponse CompileWorldApiScript(const char* tag, bool rawForm)
{
    const std::string pipeName = CompileServerTestHost::UniquePipeName(tag);
    EXPECT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory(std::string("GE_EndToEnd_") + tag));
    {
        std::ofstream source(workspace.Path() / "WorldApiCalls.cs", std::ios::trunc);
        source << kWorldApiScriptPrologue;
        for (const WorldApiCall& call : kWorldApiCalls)
            source << "        " << (rawForm ? call.RawForm : call.EntityForm) << "\n";
        source << "    }\n"
                  "}\n";
    }

    CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse response;
    client.Compile(BuildCompileServerRequestJson(MakeGeneratorRequest(workspace.Path(), std::string(tag) + "Scripts")),
                   response);
    CompileServerTestHost::ReapHostsOnPipe(pipeName);
    return response;
}

} // namespace

// Every call of the ECS world API takes and returns an Entity: a script that passes and keeps Entity compiles.
TEST(CompileServerEndToEnd, WorldApiTakesAndReturnsAnEntity) {
    const CompileServerResponse response = CompileWorldApiScript("WorldApiEntity", false);

    EXPECT_TRUE(response.Success) << DumpDiagnostics(response);
    EXPECT_TRUE(response.Errors.empty()) << DumpDiagnostics(response);
    EXPECT_FALSE(response.AssemblyBytes.empty());
}

// A script that passes a raw uint id to a call of the ECS world API, or keeps its result as a uint, does not
// compile: each such line has an error, and no other line has one.
TEST(CompileServerEndToEnd, WorldApiRefusesARawEntityId) {
    const CompileServerResponse response = CompileWorldApiScript("WorldApiRawId", true);

    EXPECT_FALSE(response.Success) << DumpDiagnostics(response);
    for (std::size_t index = 0; index < std::size(kWorldApiCalls); ++index)
    {
        const int line = WorldApiCallLine(index);
        EXPECT_TRUE(std::any_of(response.Errors.begin(), response.Errors.end(),
                                [line](const CompileServerDiagnostic& error) { return error.Line == line; }))
            << "no error at line " << line << ": " << kWorldApiCalls[index].RawForm;
    }
    const int firstLine = WorldApiCallLine(0);
    const int lastLine = WorldApiCallLine(std::size(kWorldApiCalls) - 1);
    for (const CompileServerDiagnostic& error : response.Errors)
        EXPECT_TRUE(error.Line >= firstLine && error.Line <= lastLine)
            << "an error outside the calls, line " << error.Line << " " << error.Code << ": " << error.MessageUtf8;
}

// A request that discovers no generators must not answer for the requests after it.
//
// The host is resident — that is its point — and its pipe is keyed on the workspace
// alone, so one process serves every EngineBinDir that opens the project. A request
// carrying no EngineBinDir discovers nothing (the host's own directory stages no
// SourceGenerators), and a process-global generator cache filled by that discovery
// pins "no generators" for the host's lifetime. The generator-error gate then has
// nothing to gate: no driver runs, so no generator diagnostic can exist, and the
// GE0018 leg below reports Success with a registration-less assembly — pre-gate
// behavior, silently restored by request ordering.
TEST(CompileServerEndToEnd, GeneratorErrorStillFailsAfterAGeneratorLessRequest) {
    const std::filesystem::path exeDir = ApplicationPaths::GetExecutableDirectory();
    ASSERT_TRUE(std::filesystem::exists(exeDir / "SourceGenerators" / "EntitySystemGenerator.dll"))
        << "generator not staged next to the test exe — the GE0018 assertion would pass vacuously";
    ASSERT_TRUE(std::filesystem::exists(exeDir / "GameEngine.Scripting.ABI.dll"));

    const std::string pipeName = CompileServerTestHost::UniquePipeName("GenAfterBare");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    // Both legs have to reach the SAME process, or the shared cache under test was
    // never shared and nothing below proves anything.
    //
    // StartTestCompileServer spawns the host without waiting for it to listen, and the
    // host tears its pipe instance down and recreates it between clients — so a single
    // probe can miss a perfectly healthy host either way. Retry, as the reaper does.
    const auto residentHostPid = [&pipeName]() -> uint32_t {
        for (int attempt = 0; attempt < 20; ++attempt)
        {
            const uint32_t pid = CompileServerTestHost::QueryHostPid(pipeName, 500);
            if (pid != 0)
                return pid;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        return 0;
    };

    const uint32_t hostPid = residentHostPid();
    ASSERT_NE(hostPid, 0u) << "no resident host answered on " << pipeName;

    // Leg 1: no EngineBinDir. It compiles cleanly; what matters is what it caches.
    {
        const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_GenAfterBare_NoBinDir"));
        const std::filesystem::path& workspaceRoot = workspace.Path();
        {
            std::ofstream f(workspaceRoot / "Plain.cs", std::ios::trunc);
            f << "public static class Plain { public static int Value() { return 1; } }\n";
        }

        CompileServerRequestDesc desc;
        desc.ProjectRoot = workspaceRoot;
        desc.AssemblyName = "GenAfterBareNoBinDirScripts";
        desc.SourceRoots = {workspaceRoot};
        // EngineBinDir deliberately left empty — this is the request being reproduced.

        // An INJECTED transport is what keeps this test honest: a client constructed
        // with a null one owns the spawn path and starts a second host whenever its
        // connect lands in the gap while the resident host recreates its pipe
        // instance. Two hosts on the pipe mean two generator caches, and the legs
        // below would stop sharing the state under test.
        CompileServerClient client(std::make_unique<PipeTransport>(pipeName), pipeName);
        CompileServerResponse resp;
        ASSERT_TRUE(client.Compile(BuildCompileServerRequestJson(desc), resp)) << DumpDiagnostics(resp);
    }

    ASSERT_EQ(residentHostPid(), hostPid) << "a second host took over the pipe between legs";

    // Leg 2: same host, EngineBinDir supplied, generator error present.
    {
        const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_GenAfterBare_GenErr"));
        const std::filesystem::path& workspaceRoot = workspace.Path();
        {
            std::ofstream f(workspaceRoot / "NoCtorSystem.cs", std::ios::trunc);
            f << "using GameEngine.Scripting;\n"
                 "public partial class NoCtorSystem : GameSystem\n"
                 "{\n"
                 "    private NoCtorSystem(int unused) { }\n"
                 "    public override void OnCreate() { }\n"
                 "}\n";
        }

        CompileServerClient client(std::make_unique<PipeTransport>(pipeName), pipeName);
        CompileServerResponse resp;
        const bool ok = client.Compile(
            BuildCompileServerRequestJson(MakeGeneratorRequest(workspaceRoot, "GenAfterBareScripts")), resp);

        EXPECT_FALSE(ok);
        EXPECT_FALSE(resp.Success) << DumpDiagnostics(resp);
        EXPECT_TRUE(HasDiagnostic(resp.Errors, "GE0018")) << DumpDiagnostics(resp);
        EXPECT_TRUE(resp.AssemblyBytes.empty())
            << "a build that failed on a generator error must not hand back an assembly";
    }

    EXPECT_EQ(residentHostPid(), hostPid) << "the two legs were served by different processes";

    CompileServerTestHost::ReapHostsOnPipe(pipeName);
}

// A corrupt build of the assembly being compiled sits in EngineBinDir and in the request's
// references, as a cut-short GameEngine.Editor.dll does beside the editor. The compile does not
// read it, and its output, written over that file, is a reference the next compile can use.
TEST(CompileServerEndToEnd, ACorruptBuildOfTheRequestedAssemblyIsNotReferenced) {
    const std::string pipeName = CompileServerTestHost::UniquePipeName("CorruptOwnBuild");
    ASSERT_TRUE(CompileServerTestHost::StartTestCompileServer(pipeName));

    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_EndToEnd_CorruptOwnBuild"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    const std::filesystem::path binDir = workspaceRoot / "Bin";
    const std::filesystem::path editorSources = workspaceRoot / "Editor";
    const std::filesystem::path projectSources = workspaceRoot / "Scripts";
    std::filesystem::create_directories(binDir);
    std::filesystem::create_directories(editorSources);
    std::filesystem::create_directories(projectSources);
    const std::filesystem::path editorAssembly = binDir / "GameEngine.Editor.dll";
    {
        std::ofstream stream(editorAssembly, std::ios::binary | std::ios::trunc);
        stream << "MZ";
    }
    {
        std::ofstream stream(editorSources / "EditorMarker.cs", std::ios::trunc);
        stream << "public static class EditorMarker { public static int Value() { return 7; } }\n";
    }
    {
        std::ofstream stream(projectSources / "UsesEditor.cs", std::ios::trunc);
        stream << "public static class UsesEditor { public static int Read() { return EditorMarker.Value(); } }\n";
    }

    CompileServerRequestDesc editorDesc;
    editorDesc.ProjectRoot = workspaceRoot;
    editorDesc.AssemblyName = "GameEngine.Editor";
    editorDesc.EngineBinDir = binDir;
    editorDesc.SourceRoots = {editorSources};
    editorDesc.References = {editorAssembly};
    CompileServerClient editorClient(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse editorResponse;
    ASSERT_TRUE(editorClient.Compile(BuildCompileServerRequestJson(editorDesc), editorResponse)) << DumpDiagnostics(editorResponse);
    ASSERT_FALSE(editorResponse.AssemblyBytes.empty());
    {
        std::ofstream stream(editorAssembly, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<const char*>(editorResponse.AssemblyBytes.data()),
                     static_cast<std::streamsize>(editorResponse.AssemblyBytes.size()));
    }

    CompileServerRequestDesc projectDesc = editorDesc;
    projectDesc.AssemblyName = "GameEngine.Scripts";
    projectDesc.SourceRoots = {projectSources};
    CompileServerClient projectClient(std::unique_ptr<IHotReloadTransport>{}, pipeName);
    CompileServerResponse projectResponse;
    EXPECT_TRUE(projectClient.Compile(BuildCompileServerRequestJson(projectDesc), projectResponse)) << DumpDiagnostics(projectResponse);

    CompileServerTestHost::ReapHostsOnPipe(pipeName);
}
#endif
