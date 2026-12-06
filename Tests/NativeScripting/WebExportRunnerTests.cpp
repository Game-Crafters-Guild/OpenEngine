// The Web export's inputs: the player template (the three files the WebPlayer link produces and the
// third-party notices, which every exported game ships) and the Python interpreter that runs the
// export script. A template without the notices and a GE_PYTHON that is not a file are refused.
// The pipeline's start of the export's tools, and the export's start of its script, pass each argument as written.

#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/ShellUtil.h"
#include "Engine/Build/WebExportRunner.h"

#include "Assets/RuntimeHumanoidProfile.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Platform/Process.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

void WriteStubFile(const std::filesystem::path& path, std::string_view text = "\n")
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

std::string RunExportWithTemplate(const std::filesystem::path& root, const std::filesystem::path& playerTemplate)
{
    BuildSettings settings;
    settings.projectRoot = root / "Project";
    settings.outputDirectory = root / "Out";
    // The export finds its script from the project root upward before it reads the template.
    WriteStubFile(settings.projectRoot / "Tools" / "Web" / "export_web_player.py");

    BuildPipeline pipeline(nullptr);
    WebExportInputs inputs;
    inputs.playerTemplate = playerTemplate;
    std::string error;
    EXPECT_FALSE(RunWebExport(settings, pipeline, inputs, {}, error));
    return error;
}

} // namespace

TEST(WebExportRunner, ATemplateWithoutTheNoticesIsRefusedAndTheErrorNamesTheBuild)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportTemplate"));
    const std::filesystem::path playerTemplate = root.Path() / "Template";
    for (const char* name : {"WebPlayer.html", "WebPlayer.js", "WebPlayer.wasm"})
        WriteStubFile(playerTemplate / name);

    // The template exists, so the error names its folder and the missing file, not a missing template.
    const std::string refused = RunExportWithTemplate(root.Path(), playerTemplate);
    EXPECT_EQ(refused.find("No wasm Player template found"), std::string::npos) << refused;
    EXPECT_NE(refused.find(playerTemplate.generic_string() + " has no THIRD_PARTY_NOTICES.md"), std::string::npos)
        << refused;
    EXPECT_NE(refused.find("--target WebPlayer"), std::string::npos) << refused;

    // With the notices the template passes, and the export stops at a later input instead.
    WriteStubFile(playerTemplate / "THIRD_PARTY_NOTICES.md");
    const std::string accepted = RunExportWithTemplate(root.Path(), playerTemplate);
    EXPECT_EQ(accepted.find("No wasm Player template found"), std::string::npos) << accepted;
}

TEST(WebExportRunner, AGePythonThatIsNotAFileIsRefusedAndTheErrorNamesTheFix)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportPython"));
    const std::filesystem::path playerTemplate = root.Path() / "Template";
    for (const char* name : {"WebPlayer.html", "WebPlayer.js", "WebPlayer.wasm", "THIRD_PARTY_NOTICES.md"})
        WriteStubFile(playerTemplate / name);
    const std::filesystem::path missing = root.Path() / "NoPython" / "python.exe";
    Testing::ScopedEnvVar configured("GE_PYTHON", PathToUtf8(missing));

    // The template passes, so the export stops at the interpreter and says that GE_PYTHON is the cause.
    const std::string refused = RunExportWithTemplate(root.Path(), playerTemplate);
    EXPECT_NE(refused.find("GE_PYTHON names " + PathToUtf8(missing) + ", which is not a file: correct it or unset it"),
              std::string::npos)
        << refused;
}

#ifdef _WIN32
// The export script gets its output folder as UTF-8 text. For a folder name that is not valid
// UTF-16, the script would write to another folder, so the export refuses first.
TEST(WebExportRunner, AnOutputFolderWithNoExactUtf8NameIsRefusedAndTheErrorNamesTheFix)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportOutputName"));
    constexpr wchar_t kHighSurrogate = 0xD83D;
    std::wstring name = L"Out";
    name += kHighSurrogate;
    BuildSettings settings;
    settings.projectRoot = root.Path() / "Project";
    settings.outputDirectory = root.Path() / name; // never created

    BuildPipeline pipeline(nullptr);
    std::string error;
    EXPECT_FALSE(RunWebExport(settings, pipeline, WebExportInputs{}, {}, error));
    EXPECT_NE(error.find("'" + PathToUtf8(settings.outputDirectory) + "'"), std::string::npos) << error;
    EXPECT_NE(error.find("cannot be passed to another program. Rename that folder"), std::string::npos) << error;
}
#endif

#if !defined(_WIN32)
// The export starts its tools with no shell: an argument reaches the tool as written, and the
// error text of a failed tool (its stderr) keeps its place among its stdout lines in the output the export reports.
TEST(BuildPipelineRunProcess, AnArgumentReachesTheToolAsWrittenAndTheErrorTextKeepsItsPlaceInTheOutput)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("BuildPipelineRunProcess"));
    const std::filesystem::path mark = root.Path() / "a-shell-ran-the-command";
    const std::string argument = "Tower $5 `echo x` $(touch " + PathToUtf8(mark) + ")";
    // The stand-in tool prints its first argument, writes an error, prints one more line and fails, as a failed
    // cmake does.
    const ProcessLaunch tool{.Executable = "/bin/sh",
                             .Arguments = {"-c",
                                           "printf '%s\\n' \"$1\"; echo 'CMake Error: no generator' >&2; "
                                           "echo '-- Configuring incomplete'; exit 3",
                                           "tool", argument}};
    BuildPipeline pipeline(nullptr);
    std::vector<std::string> lines;
    const ShellProcessResult result =
        pipeline.RunProcess(tool, [&lines](const std::string& line) { lines.push_back(line); });

    EXPECT_EQ(result.exitCode, 3);
    EXPECT_FALSE(std::filesystem::exists(mark)) << "a shell ran " << argument;
    EXPECT_EQ(lines, (std::vector<std::string>{argument, "CMake Error: no generator", "-- Configuring incomplete"}));
    EXPECT_EQ(result.output, argument + "\nCMake Error: no generator\n-- Configuring incomplete\n");
}

#else
// The export starts its tools with no shell: an argument reaches the tool as written, and the
// error text of a failed tool (its stderr) keeps its place among its stdout lines in the output the export reports.
TEST(BuildPipelineRunProcess, AnArgumentReachesTheToolAsWrittenAndTheErrorTextKeepsItsPlaceInTheOutput)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("BuildPipelineRunProcess"));
    const std::filesystem::path mark = root.Path() / "a-shell-ran-the-command";
    const std::string argument = "Tower 5% %PATH% & type nul > \"" + PathToUtf8(mark) + "\" ^| \"q\"";
    // The stand-in tool prints its first argument, writes an error, prints one more line and fails, as a failed
    // cmake does.
    const ProcessLaunch tool{.Executable = GE_TEST_PROCESS_STREAM_PROBE, .Arguments = {"failed-tool", argument}};
    BuildPipeline pipeline(nullptr);
    std::vector<std::string> lines;
    const ShellProcessResult result =
        pipeline.RunProcess(tool, [&lines](const std::string& line) { lines.push_back(line); });

    EXPECT_EQ(result.exitCode, 3);
    EXPECT_FALSE(std::filesystem::exists(mark)) << "a shell ran " << argument;
    EXPECT_EQ(lines, (std::vector<std::string>{argument, "CMake Error: no generator", "-- Configuring incomplete"}));
    EXPECT_EQ(result.output, argument + "\nCMake Error: no generator\n-- Configuring incomplete\n");
}
#endif

TEST(BuildPipelineRunProcess, AToolThatDoesNotStartIsNamedInTheOutput)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("BuildPipelineRunProcess"));
    const std::string tool = PathToUtf8(root.Path() / "no-such-tool");
    BuildPipeline pipeline(nullptr);
    const ShellProcessResult result = pipeline.RunProcess({.Executable = tool});
    EXPECT_EQ(result.exitCode, -1);
    EXPECT_NE(result.output.find("Could not start '" + tool + "'"), std::string::npos) << result.output;
}

#if defined(_WIN32)
// A command script runs through cmd.exe, which reads its arguments again, so the export does not start a tool that
// PATH holds only as a script. The script under a made-up name would write a mark if it ran.
TEST(BuildPipelineRunProcess, AToolThatPathHoldsOnlyAsACommandScriptIsNotStartedAndTheOutputStatesTheFix)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("BuildPipelineRunProcessScript"));
    const std::filesystem::path mark = root.Path() / "the-script-ran";
    WriteStubFile(root.Path() / "scripts" / "ge-export-stand-in-4c7e.cmd", "@type nul > \"" + PathToUtf8(mark) + "\"\n");
    BuildPipeline pipeline(nullptr);

    const ShellProcessResult result = pipeline.RunProcess(
        {.Executable = "ge-export-stand-in-4c7e", .Environment = {{"PATH", PathToUtf8(root.Path() / "scripts")}}});

    EXPECT_EQ(result.exitCode, -1);
    EXPECT_FALSE(std::filesystem::exists(mark)) << "the command script ran";
    EXPECT_NE(result.output.find("Set the full path of the program's native .exe where it is named (a setting, an "
                                 "environment variable or a manifest), or install the native program."),
              std::string::npos)
        << result.output;
}
#endif

TEST(BuildCommandForLog, AWordWithASpaceOrADoubleQuoteIsShownInDoubleQuotesWithEachDoubleQuoteEscaped)
{
    EXPECT_EQ(CommandForLog("/tools/cmake", {"-S", "/my games/src", "-DNAME=say \"hi\"", "a\"b", "plain"}),
              R"(/tools/cmake -S "/my games/src" "-DNAME=say \"hi\"" "a\"b" plain)");
    EXPECT_EQ(CommandForLog("cmake", {}), "cmake");
}

#if !defined(_WIN32)
// The export starts its script with no shell: an output folder that holds a command reaches the script as
// written and runs nothing, and the script's PATH starts with the package-manager folders. A stand-in for
// Python writes its arguments and its PATH to a record.
TEST(WebExportRunner, TheScriptGetsTheOutputFolderAsWrittenAndThePackageManagerFoldersFirstOnItsPath)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportStart"));
    const std::filesystem::path project = root.Path() / "Project";
    const std::filesystem::path assets = project / "Assets";
    WriteStubFile(assets / "Scenes" / "Main.scene", "[scene name=\"Main\" version=1]\n");
    // Opaque mandatory dependencies: the collection ships them with every game.
    WriteStubFile(assets / "Fonts" / "Roboto-Regular.ttf", "TTFDATA");
    WriteStubFile(assets / kRuntimeHumanoidProfilePath, "{}");
    WriteStubFile(project / "AssetDatabase.assetdb", "{\"format\":\"assetdb\",\"version\":2}\n");
    WriteStubFile(project / "Tools" / "Web" / "export_web_player.py");
    const std::filesystem::path playerTemplate = root.Path() / "Template";
    for (const char* name : {"WebPlayer.html", "WebPlayer.js", "WebPlayer.wasm", "THIRD_PARTY_NOTICES.md"})
        WriteStubFile(playerTemplate / name);
    const std::filesystem::path shaderPackages = root.Path() / "ShaderPackages";
    std::filesystem::create_directories(shaderPackages);

    const std::filesystem::path record = root.Path() / "python-record.txt";
    const std::filesystem::path python = root.Path() / "python3";
    WriteStubFile(python, "#!/bin/sh\nprintf '%s\\n' \"$@\" \"$PATH\" > '" + PathToUtf8(record) + "'\n");
    std::filesystem::permissions(python, std::filesystem::perms::owner_all);
    const std::filesystem::path mark = root.Path() / "a-shell-ran-the-command";
    const Testing::ScopedEnvVar pythonVariable("GE_PYTHON", PathToUtf8(python));
    const Testing::ScopedEnvVar markVariable("GE_WEB_EXPORT_MARK", PathToUtf8(mark));

    const std::filesystem::path previousDirectory = std::filesystem::current_path();
    ApplicationConfig config;
    config.WorkspaceDirectory = PathToUtf8(project);
    config.AssetDirectory = PathToUtf8(assets);
    config.AssetDatabaseFile = PathToUtf8(project / "AssetDatabase.assetdb");
    config.AssetDatabaseCacheDirectory = PathToUtf8(project / ".Cache" / "AssetDatabase");
    // The export reads only the asset manager. This binary starts no managed runtime: its scripts would install
    // the process-wide UI element-type callbacks ahead of UiElementTypeThreadRuleTest's own.
    ScriptsConfig scripts;
    scripts.disableClr = true;
    scripts.enableHotReload = false;
    scripts.enableAutoProjectGeneration = false;
    EngineCore engine;
    engine.SetScriptsConfig(scripts);
    ASSERT_TRUE(engine.Initialize(config));
    engine.GetAssetManager().WaitForStartupScan();

    BuildSettings settings;
    settings.projectRoot = project;
    settings.outputDirectory = root.Path() / "Out $(touch ${GE_WEB_EXPORT_MARK})";
    settings.scenes = {"Scenes/Main.scene"};
    BuildPipeline pipeline(nullptr);
    std::string error;
    const bool exported = RunWebExport(
        settings, pipeline, WebExportInputs{.playerTemplate = playerTemplate, .shaderPackagesRoot = shaderPackages},
        {}, error);
    engine.Shutdown();
    std::filesystem::current_path(previousDirectory);

    ASSERT_TRUE(exported) << error;
    std::ifstream recordFile(record);
    ASSERT_TRUE(recordFile.is_open()) << "the export did not start the stand-in";
    std::vector<std::string> lines;
    for (std::string line; std::getline(recordFile, line);)
        lines.push_back(line);
    ASSERT_FALSE(lines.empty());

    EXPECT_FALSE(std::filesystem::exists(mark)) << "a shell ran the command in " << PathToUtf8(settings.outputDirectory);
    const auto out = std::find(lines.begin(), lines.end(), "--out");
    ASSERT_TRUE(out != lines.end() && out + 1 != lines.end()) << testing::PrintToString(lines);
    EXPECT_EQ(*(out + 1), PathToUtf8(settings.outputDirectory));
    EXPECT_TRUE(lines.back().starts_with("/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:")) << lines.back();
}
#endif
