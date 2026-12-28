// A source generator that throws or does not load fails the compile of the real compile server host: the answer has the
// text of the failure and no assembly, so the editor keeps the last good one. Roslyn only warns of a generator that
// throws. Each test compiles its generator through the host itself, and stages it as the engine stages its own.

#include "Core/ApplicationPaths.h"
#include "Jobs/CompileServerClient.h"
#include "Jobs/PipeTransport.h"
#include "Scripting/PackageScriptCompile.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

// The model does not compare its location, so Roslyn keeps the old one after an edit, and the diagnostic points into a
// file that is not in the compilation (CS8785).
constexpr const char kStaleLocationGenerator[] = R"cs(
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp.Syntax;

public sealed class Model
{
    public required Location Location;
    public override bool Equals(object? other) => other is Model;
    public override int GetHashCode() => 0;
}

[Generator]
public sealed class StaleLocationGenerator : IIncrementalGenerator
{
    private static readonly DiagnosticDescriptor s_Found =
        new("TEST0001", "Found", "A class was found", "Test", DiagnosticSeverity.Warning, true);

    public void Initialize(IncrementalGeneratorInitializationContext context)
    {
        var models = context.SyntaxProvider.CreateSyntaxProvider(
            static (node, _) => node is ClassDeclarationSyntax,
            static (syntax, _) => new Model { Location = syntax.Node.GetLocation() });
        context.RegisterSourceOutput(models, static (output, model) =>
            output.ReportDiagnostic(Diagnostic.Create(s_Found, model.Location)));
    }
}
)cs";

// A generator that throws in its start (CS8784).
constexpr const char kNoStartGenerator[] = R"cs(
using Microsoft.CodeAnalysis;

[Generator]
public sealed class NoStartGenerator : IIncrementalGenerator
{
    public void Initialize(IncrementalGeneratorInitializationContext context) =>
        throw new System.InvalidOperationException("this generator cannot start");
}
)cs";

const CompileServerDiagnostic* FindDiagnostic(const std::vector<CompileServerDiagnostic>& diagnostics, std::string_view code)
{
    const auto found = std::find_if(diagnostics.begin(), diagnostics.end(),
                                    [code](const CompileServerDiagnostic& diagnostic) { return diagnostic.Code == code; });
    return found == diagnostics.end() ? nullptr : &*found;
}

void ReplaceOnce(std::string& text, std::string_view from, const std::string& to)
{
    const size_t position = text.find(from);
    ASSERT_NE(position, std::string::npos) << from << " is not in " << text;
    text.replace(position, from.size(), to);
}

} // namespace

class CompileServerGeneratorFailure : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_HostFolder = FindStagedCompileServerHost(ApplicationPaths::GetExecutableDirectory()).parent_path();
        ASSERT_FALSE(m_HostFolder.empty()) << "the compile server host is not staged beside this executable";
    }

    void TearDown() override
    {
        PipeTransport transport(m_PipeName);
        std::string answer;
        if (transport.TryConnectOnce(/*waitMs=*/200))
            (void)transport.SendRequest("__shutdown__", answer);
    }

    // Compiles the generator and stages it in the engine folder that every compile of the game names.
    void StageGenerator(const char* source)
    {
        CompileServerRequestDesc request;
        request.ProjectRoot = m_Folder.Path() / "Generator";
        request.AssemblyName = "FaultyGenerator";
        request.References = {m_HostFolder / "Microsoft.CodeAnalysis.dll", m_HostFolder / "Microsoft.CodeAnalysis.CSharp.dll"};
        const CompileServerResponse response = Compile(request, source, /*incremental=*/false);
        ASSERT_TRUE(response.Success) << (response.Errors.empty() ? "no answer" : response.Errors.front().MessageUtf8);
        StageGeneratorFile(response.AssemblyBytes);
    }

    void StageGeneratorFile(const std::vector<uint8_t>& bytes)
    {
        const std::filesystem::path generators = m_Folder.Path() / "Engine" / "SourceGenerators";
        std::filesystem::create_directories(generators);
        std::ofstream file(generators / "FaultyGenerator.dll", std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        ASSERT_TRUE(file.good());
    }

    CompileServerResponse CompileGame(const char* source, bool incremental)
    {
        CompileServerRequestDesc request;
        request.ProjectRoot = m_Folder.Path() / "Game";
        request.AssemblyName = "Game";
        request.EngineBinDir = m_Folder.Path() / "Engine";
        return Compile(request, source, incremental);
    }

  private:
    CompileServerResponse Compile(CompileServerRequestDesc& request, const char* source, bool incremental)
    {
        std::filesystem::create_directories(request.ProjectRoot);
        const std::filesystem::path file = request.ProjectRoot / "Source.cs";
        std::ofstream(file, std::ios::trunc) << source;
        request.SourceRoots = {request.ProjectRoot};

        std::string json = BuildCompileServerRequestJson(request);
        if (incremental)
        {
            ReplaceOnce(json, "\"ChangedFiles\":[]", "\"ChangedFiles\":[\"" + PathToUtf8(file) + "\"]");
            ReplaceOnce(json, "\"PreferredStrategy\":\"Full\",\"ForceFull\":true",
                        "\"PreferredStrategy\":\"Incremental\",\"ForceFull\":false");
        }

        CompileServerResponse response;
        CompileServerClient client(std::unique_ptr<IHotReloadTransport>{}, m_PipeName);
        (void)client.Compile(json, response);
        return response;
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("GE_GeneratorFailure")};
    const std::string m_PipeName = m_Folder.Path().filename().string();
    std::filesystem::path m_HostFolder;
};

// The failure is of one compile: the driver that holds the faulty state goes with it, so the next edit compiles.
TEST_F(CompileServerGeneratorFailure, AGeneratorThatThrowsInARunFailsThatCompileOnly)
{
    ASSERT_NO_FATAL_FAILURE(StageGenerator(kStaleLocationGenerator));
    const CompileServerResponse first = CompileGame("class Game { }", /*incremental=*/false);
    ASSERT_TRUE(first.Success);
    ASSERT_NE(FindDiagnostic(first.Warnings, "TEST0001"), nullptr) << "the generator did not run";

    const CompileServerResponse failed = CompileGame("class Game { } // one", /*incremental=*/true);
    EXPECT_FALSE(failed.Success);
    EXPECT_TRUE(failed.AssemblyBytes.empty());
    const CompileServerDiagnostic* error = FindDiagnostic(failed.Errors, "CS8785");
    ASSERT_NE(error, nullptr);
    EXPECT_NE(error->MessageUtf8.find("StaleLocationGenerator"), std::string::npos) << error->MessageUtf8;

    const CompileServerResponse next = CompileGame("class Game { } // two", /*incremental=*/true);
    EXPECT_TRUE(next.Success);
    EXPECT_FALSE(next.AssemblyBytes.empty());
}

// Roslyn reports a generator that failed to start one time for each driver, and every compile must fail.
TEST_F(CompileServerGeneratorFailure, AGeneratorThatFailsToStartFailsEveryCompile)
{
    ASSERT_NO_FATAL_FAILURE(StageGenerator(kNoStartGenerator));
    for (const bool incremental : {false, true})
    {
        const CompileServerResponse response =
            CompileGame(incremental ? "class Game { } // one" : "class Game { }", incremental);
        EXPECT_FALSE(response.Success) << "incremental: " << incremental;
        EXPECT_TRUE(response.AssemblyBytes.empty()) << "incremental: " << incremental;
        const CompileServerDiagnostic* error = FindDiagnostic(response.Errors, "CS8784");
        ASSERT_NE(error, nullptr) << "incremental: " << incremental;
        EXPECT_NE(error->MessageUtf8.find("this generator cannot start"), std::string::npos) << error->MessageUtf8;
    }
}

// The host does not keep the failure: the compile after the DLL is good again has the output of the generator.
TEST_F(CompileServerGeneratorFailure, AGeneratorFileThatDoesNotLoadFailsTheCompileUntilItLoads)
{
    ASSERT_NO_FATAL_FAILURE(StageGeneratorFile({'n', 'o', 't', ' ', 'a', ' ', 'D', 'L', 'L'}));
    for (const bool incremental : {false, true})
    {
        const CompileServerResponse failed =
            CompileGame(incremental ? "class Game { } // one" : "class Game { }", incremental);
        EXPECT_FALSE(failed.Success) << "incremental: " << incremental;
        EXPECT_TRUE(failed.AssemblyBytes.empty()) << "incremental: " << incremental;
        const CompileServerDiagnostic* error = FindDiagnostic(failed.Errors, "GE0053");
        ASSERT_NE(error, nullptr) << "incremental: " << incremental;
        EXPECT_NE(error->MessageUtf8.find("FaultyGenerator.dll"), std::string::npos) << error->MessageUtf8;
        EXPECT_NE(error->MessageUtf8.find("BadImageFormatException"), std::string::npos) << error->MessageUtf8;
    }

    ASSERT_NO_FATAL_FAILURE(StageGenerator(kStaleLocationGenerator));
    const CompileServerResponse good = CompileGame("class Game { } // two", /*incremental=*/true);
    EXPECT_TRUE(good.Success);
    EXPECT_NE(FindDiagnostic(good.Warnings, "TEST0001"), nullptr) << "the generator did not run";
}
