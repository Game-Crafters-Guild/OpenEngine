// The NativeAOT script publish of a ship-optimized build: BuildPipeline copies
// the library `dotnet publish` writes, by name, out of the publish directory.
// The name comes from ILCompiler's naming rule, so it is checked against a real
// publish on each host rather than against a platform convention. The export
// reads the scripts' IL from the publish's intermediate folder, also checked
// against a real publish.

#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Engine/Build/MaterialVariantCookTool.h"
#include "Engine/Build/NativeAotProject.h"
#include "Engine/Build/NativeAotPublish.h"

#include "../TestEnvVar.h"
#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace
{

// A cold publish restores the ILCompiler packages before compiling.
constexpr std::chrono::minutes kPublishTimeout{8};

// The properties of BuildPipeline's generated AOT project that decide the
// output name: PublishAot, and the target framework, which picks the ILCompiler
// version. The engine writes the framework as a literal in each project it
// generates, so keep this one the same as CompileScriptsNativeAOT's. The
// publish command adds the runtime identifier and NativeLib=Shared, as the
// pipeline's does.
constexpr const char* kProjectXml = R"(<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <TargetFramework>net10.0</TargetFramework>
    <PublishAot>true</PublishAot>
  </PropertyGroup>
</Project>
)";

constexpr const char* kExportSource = R"(public static class NativeAotPublishProbe
{
    [System.Runtime.InteropServices.UnmanagedCallersOnly(EntryPoint = "native_aot_publish_probe")]
    public static int Probe() => 1;
}
)";

void WriteTextFile(const fs::path& path, const char* text)
{
    std::ofstream file(path, std::ios::binary);
    file << text;
}

std::string ListDirectory(const fs::path& directory)
{
    std::string listing;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory, ec))
        listing += "  " + entry.path().filename().string() + "\n";
    return listing.empty() ? "  (empty or missing)\n" : listing;
}

// Publishes `project` into `publishDir` as the pipeline does when it has no captured MSVC environment.
GameEngine::ShellProcessResult Publish(const fs::path& dotnet, const fs::path& project, const fs::path& publishDir)
{
    // With NoDefaultCurrentDirectoryInExePath set, a child command shell does not search its current folder for a
    // bare program name, and the Visual Studio scripts that the native link step calls need that search. The publish
    // gets the default search of a user's shell: the guard removes the variable and restores it on return.
    const GameEngine::Testing::ScopedEnvVar searchCurrentFolder("NoDefaultCurrentDirectoryInExePath", "");
    const GameEngine::ProcessLaunch publish =
        GameEngine::NativeAotPublishLaunch(dotnet, project, publishDir, std::nullopt);
    return GameEngine::RunProcessCaptured(publish.Executable, publish.Arguments, kPublishTimeout);
}

} // namespace

TEST(NativeAotPublish, PublishWritesTheLibraryTheBuildPipelineCopies)
{
    std::string dotnetError;
    const fs::path dotnet = GameEngine::BuildPipeline::ResolveDotnetForPackaging({}, dotnetError);
    ASSERT_FALSE(dotnet.empty()) << dotnetError;

    using GameEngine::TestUtils::MakeUniqueTempDirectory;
    const GameEngine::TestUtils::ScopedTempDir scratch(MakeUniqueTempDirectory("NativeAotPublish"));
    const fs::path& root = scratch.Path();
    const fs::path project = root / (std::string(GameEngine::kNativeAotProjectName) + ".csproj");
    const fs::path publishDir = root / "publish";
    WriteTextFile(project, kProjectXml);
    WriteTextFile(root / "NativeAotPublishProbe.cs", kExportSource);

    const GameEngine::ShellProcessResult result = Publish(dotnet, project, publishDir);
    ASSERT_EQ(result.exitCode, 0) << result.output;

    EXPECT_TRUE(fs::is_regular_file(publishDir / GameEngine::kNativeAotPublishedLibraryName))
        << "BuildPipeline copies '" << GameEngine::kNativeAotPublishedLibraryName
        << "', but the publish directory holds:\n"
        << ListDirectory(publishDir);
}

// A Visual Studio environment holds Platform=<architecture>, and MSBuild takes it as its Platform property, which
// moves its default intermediate folder. The export reads the scripts' IL where this publish wrote it.
TEST(NativeAotPublish, ThePublishCompilesTheScriptsWhereTheExportReadsThemWithPlatformInItsEnvironment)
{
    std::string dotnetError;
    const fs::path dotnet = GameEngine::BuildPipeline::ResolveDotnetForPackaging({}, dotnetError);
    ASSERT_FALSE(dotnet.empty()) << dotnetError;

    using GameEngine::TestUtils::MakeUniqueTempDirectory;
    const GameEngine::TestUtils::ScopedTempDir scratch(MakeUniqueTempDirectory("NativeAotPublishPlatform"));
    const fs::path& root = scratch.Path();
    const fs::path project = root / (std::string(GameEngine::kNativeAotProjectName) + ".csproj");
    WriteTextFile(project, kProjectXml);
    WriteTextFile(root / "NativeAotPublishProbe.cs", kExportSource);

    // The architecture of the runtime identifier, and another one: the publish gives its own Platform (NETSDK1032).
    const std::string_view rid = GameEngine::kNativeAotRuntimeIdentifier;
    const std::string_view ownArchitecture = rid.substr(rid.rfind('-') + 1);
    const std::string_view otherArchitecture = ownArchitecture == "x64" ? "arm64" : "x64";
    {
        SCOPED_TRACE("another architecture in Platform");
        const GameEngine::Testing::ScopedEnvVar platform("Platform", otherArchitecture);
        const GameEngine::ShellProcessResult result = Publish(dotnet, project, root / "publish-other");
        ASSERT_EQ(result.exitCode, 0) << result.output;
    }
    const GameEngine::Testing::ScopedEnvVar platform("Platform", ownArchitecture);
    const GameEngine::ShellProcessResult result = Publish(dotnet, project, root / "publish");
    ASSERT_EQ(result.exitCode, 0) << result.output;

    // The IL files that the publish wrote: not its reference assemblies, and not ILC's native files, which on Windows
    // have the same name.
    const fs::path assemblyName = std::string(GameEngine::kNativeAotProjectName) + ".dll";
    std::vector<fs::path> written;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root / "obj"))
    {
        const fs::path folder = entry.path().parent_path().filename();
        if (entry.path().filename() == assemblyName && folder != "ref" && folder != "refint" && folder != "native")
            written.push_back(entry.path());
    }
    ASSERT_EQ(written.size(), 1u) << "the publish wrote the IL " << written.size() << " times";
    EXPECT_EQ(written[0], GameEngine::NativeAotCompiledScripts(root));
}
