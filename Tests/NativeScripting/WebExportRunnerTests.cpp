// The Web export's inputs: the player template (the three files the WebPlayer link produces and the
// third-party notices, which every exported game ships) and the Python interpreter that runs the
// export script. A template without the notices, a GE_PYTHON that is not a file and an output folder with files
// that no export wrote are refused. The script writes into the staging folder beside the output folder, and the
// output folder changes only when the export replaces it after the script.
// The pipeline's start of the export's tools, and the export's start of its script, pass each argument as written.

#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/OutputPromotion.h"
#include "Engine/Build/ShellUtil.h"
#include "Engine/Build/WebExportRunner.h"

#include "Assets/RuntimeHumanoidProfile.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Editor/VCSProcessTreeTestSupport.h"
#include "HangGuard.h"
#include "Platform/Process.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

void WriteStubFile(const std::filesystem::path& path, std::string_view text = "\n")
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// What the script writes at the top of a dist, each file holding `version`.
void WriteWebDist(const std::filesystem::path& folder, std::string_view version)
{
    for (const char* name : {"WebPlayer.html", "player-manifest.json", "content.gepak"})
        WriteStubFile(folder / name, version);
}

// A Web export whose script wrote `version`: the staging folder, the dist, then the replace.
void ExportWebDist(const std::filesystem::path& output, std::string_view version)
{
    std::string error;
    const std::filesystem::path staging = PrepareWebExportStaging(output, error);
    ASSERT_FALSE(staging.empty()) << error;
    WriteWebDist(staging, version);
    ASSERT_TRUE(FinishWebExport(output, {}, {}, error)) << error;
}

// Each entry under `folder` with the text of each file, by its path from `folder`, sorted, so that two lists compare
// whole.
std::vector<std::pair<std::string, std::string>> ListFolder(const std::filesystem::path& folder)
{
    std::vector<std::pair<std::string, std::string>> entries;
    for (const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(folder))
        entries.emplace_back(PathToUtf8(entry.path().lexically_relative(folder)),
                             entry.is_regular_file() ? ReadText(entry.path()) : std::string());
    std::ranges::sort(entries);
    return entries;
}

// Under `root`: a project with one scene that the Web export can stage, whose export script holds `script`, the
// player template, and a folder for the shader packages.
WebExportInputs WriteExportableProject(const std::filesystem::path& root, std::string_view script)
{
    const std::filesystem::path project = root / "Project";
    const std::filesystem::path assets = project / "Assets";
    WriteStubFile(assets / "Scenes" / "Main.scene", "[scene name=\"Main\" version=1]\n");
    // Opaque mandatory dependencies: the collection ships them with every game.
    WriteStubFile(assets / "Fonts" / "Roboto-Regular.ttf", "TTFDATA");
    WriteStubFile(assets / kRuntimeHumanoidProfilePath, "{}");
    WriteStubFile(project / "AssetDatabase.assetdb", "{\"format\":\"assetdb\",\"version\":2}\n");
    WriteStubFile(project / "Tools" / "Web" / "export_web_player.py", script);
    const std::filesystem::path playerTemplate = root / "Template";
    for (const char* name : {"WebPlayer.html", "WebPlayer.js", "WebPlayer.wasm", "THIRD_PARTY_NOTICES.md"})
        WriteStubFile(playerTemplate / name);
    const std::filesystem::path shaderPackages = root / "ShaderPackages";
    std::filesystem::create_directories(shaderPackages);
    return {.playerTemplate = playerTemplate, .shaderPackagesRoot = shaderPackages};
}

// Runs the Web export of the project that WriteExportableProject wrote under `root` into `output`, with the engine
// started on that project, as the Editor runs it.
bool RunProjectWebExport(const std::filesystem::path& root,
                         const WebExportInputs& inputs,
                         const std::filesystem::path& output,
                         BuildPipeline& pipeline,
                         std::string& error)
{
    const std::filesystem::path project = root / "Project";
    const std::filesystem::path previousDirectory = std::filesystem::current_path();
    ApplicationConfig config;
    config.WorkspaceDirectory = PathToUtf8(project);
    config.AssetDirectory = PathToUtf8(project / "Assets");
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
    if (!engine.Initialize(config))
    {
        std::filesystem::current_path(previousDirectory);
        error = "The engine did not start on the test project";
        return false;
    }
    engine.GetAssetManager().WaitForStartupScan();

    BuildSettings settings;
    settings.projectRoot = project;
    settings.outputDirectory = output;
    settings.scenes = {"Scenes/Main.scene"};
    const bool exported = RunWebExport(settings, pipeline, inputs, {}, error);
    engine.Shutdown();
    std::filesystem::current_path(previousDirectory);
    return exported;
}

// Cancels the export when `isReached` is true, which it asks while the script stand-in runs. Stops waiting when the
// export ends first.
void CancelWhen(BuildPipeline& pipeline, const std::function<bool()>& isReached, const std::atomic<bool>& exportEnded)
{
    constexpr std::chrono::milliseconds kPollInterval{10};
    while (!exportEnded.load() && !isReached())
        std::this_thread::sleep_for(kPollInterval);
    pipeline.RequestCancel();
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

// An export replaces its whole output folder, so a folder with files that no export wrote is refused before the
// export looks for the script, and the files stay.
TEST(WebExportRunner, AnOutputFolderWithOtherFilesIsRefusedBeforeTheScriptAndKeepsThem)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportOutputFolder"));
    BuildSettings settings;
    settings.projectRoot = root.Path() / "Project";
    settings.outputDirectory = root.Path() / "Out";
    const std::filesystem::path notes = settings.outputDirectory / "notes.txt";
    WriteStubFile(notes, "mine\n");

    BuildPipeline pipeline(nullptr);
    std::string error;
    EXPECT_FALSE(RunWebExport(settings, pipeline, WebExportInputs{}, {}, error));
    EXPECT_NE(error.find("(notes.txt)"), std::string::npos) << error;
    EXPECT_NE(error.find(PathToNativeUtf8(settings.outputDirectory.lexically_normal())), std::string::npos) << error;
    EXPECT_TRUE(std::filesystem::exists(notes));
}

// The tests below write by hand what the script writes, so no program starts. A failed script leaves its files in
// the staging folder: the output folder is as it was, and the next export accepts it.
TEST(WebExportRunner, AFailedWebExportLeavesTheOutputFolderAsItWasAndTheNextExportIsAccepted)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportFailed"));
    BuildSettings settings;
    settings.projectRoot = root.Path() / "Project";
    settings.outputDirectory = root.Path() / "Out";
    ExportWebDist(settings.outputDirectory, "previous");

    std::string error;
    const std::filesystem::path staging = PrepareWebExportStaging(settings.outputDirectory, error);
    ASSERT_FALSE(staging.empty()) << error;
    WriteStubFile(staging / ".staging" / "game.config", "{}");
    WriteStubFile(staging / "player-manifest.json", "partial");

    EXPECT_EQ(ReadText(settings.outputDirectory / "player-manifest.json"), "previous");
    EXPECT_FALSE(std::filesystem::exists(settings.outputDirectory / ".staging"));
    EXPECT_EQ(BuildPipeline::DescribeOutputFolderRefusal(settings), "");
}

TEST(WebExportRunner, TheNextExportReplacesWhatAFailedExportLeftInTheStagingFolder)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportLeftover"));
    const std::filesystem::path output = root.Path() / "Out";
    std::string error;
    WriteStubFile(PrepareWebExportStaging(output, error) / "content.gepak", "failed");

    const std::filesystem::path staging = PrepareWebExportStaging(output, error);
    ASSERT_FALSE(staging.empty()) << error;
    EXPECT_FALSE(std::filesystem::exists(staging / "content.gepak"));
    WriteWebDist(staging, "next");
    ASSERT_TRUE(FinishWebExport(output, {}, {}, error)) << error;
    EXPECT_EQ(ReadText(output / "content.gepak"), "next");
    EXPECT_TRUE(std::filesystem::exists(output / "export-record.json"));
    EXPECT_FALSE(std::filesystem::exists(staging));
}

// The output folder is checked again after the script: a file that a program writes there while the script runs
// stops the export, stays, and is not in the record.
TEST(WebExportRunner, AFileThatAppearsInTheOutputFolderWhileTheScriptRunsIsRefusedNamedAndNotRecorded)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportLateFile"));
    const std::filesystem::path output = root.Path() / "Out";
    ExportWebDist(output, "previous");

    std::string error;
    const std::filesystem::path staging = PrepareWebExportStaging(output, error);
    ASSERT_FALSE(staging.empty()) << error;
    WriteWebDist(staging, "next");
    WriteStubFile(output / "late.txt", "mine");

    EXPECT_FALSE(FinishWebExport(output, {}, {}, error));
    EXPECT_NE(error.find("(late.txt)"), std::string::npos) << error;
    EXPECT_EQ(ReadText(output / "late.txt"), "mine");
    EXPECT_EQ(ReadText(output / "content.gepak"), "previous");
    EXPECT_EQ(ReadText(output / "export-record.json").find("late.txt"), std::string::npos);
    EXPECT_EQ(ReadText(staging / "content.gepak"), "next");
}

// The export runs a script that writes part of a dist, then fails. The export reports the failure, the part stays in
// the staging folder, and the output folder, a previous export, is as it was.
TEST(WebExportRunner, AScriptThatFailsLeavesTheOutputFolderAsItWas)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportScriptFails"));
    const WebExportInputs inputs = WriteExportableProject(root.Path(), "fail");
    const Testing::ScopedEnvVar python("GE_PYTHON", GE_TEST_WEB_EXPORT_SCRIPT_STAND_IN);
    const std::filesystem::path output = root.Path() / "Out";
    ExportWebDist(output, "previous");
    const auto before = ListFolder(output);

    BuildPipeline pipeline(nullptr);
    std::string error;
    EXPECT_FALSE(RunProjectWebExport(root.Path(), inputs, output, pipeline, error));
    EXPECT_TRUE(error.starts_with("Web export failed")) << error;
    EXPECT_EQ(ListFolder(output), before);
    EXPECT_EQ(ReadText(ExportStagingFolder(output) / "player-manifest.json"), "partial\n");
}

// A cancel while the script runs stops the script. The output folder, a previous export, is as it was.
TEST(WebExportRunner, ACancelWhileTheScriptRunsLeavesTheOutputFolderAsItWas)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportScriptCancelled"));
    const WebExportInputs inputs = WriteExportableProject(root.Path(), "hold");
    const Testing::ScopedEnvVar python("GE_PYTHON", GE_TEST_WEB_EXPORT_SCRIPT_STAND_IN);
    const std::filesystem::path output = root.Path() / "Out";
    ExportWebDist(output, "previous");
    const auto before = ListFolder(output);

    BuildPipeline pipeline(nullptr);
    std::atomic<bool> exportEnded{false};
    const std::filesystem::path manifest = ExportStagingFolder(output) / "player-manifest.json";
    std::thread canceller([&] { CancelWhen(pipeline, [&] { return std::filesystem::exists(manifest); }, exportEnded); });
    std::string error;
    const bool exported = RunProjectWebExport(root.Path(), inputs, output, pipeline, error);
    exportEnded.store(true);
    canceller.join();

    EXPECT_FALSE(exported);
    EXPECT_EQ(error, "Web export cancelled");
    EXPECT_EQ(ListFolder(output), before);
}

// The script waits for a tool that writes a file of the staging folder. A cancel ends the tool too, so the next export
// can clear the folder.
TEST(WebExportRunner, ACancelWhileAToolOfTheScriptRunsEndsTheToolAndTheStagingFolderIsFree)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportToolCancelled"));
    // Nothing but the cancel can end the tool before a wait here stops at the hang guard.
    constexpr std::chrono::milliseconds kToolLife = Tests::kHangGuard * 2;
    const WebExportInputs inputs = WriteExportableProject(
        root.Path(), "tool\n" GE_TEST_PROCESS_STREAM_PROBE "\n" + std::to_string(kToolLife.count()));
    const Testing::ScopedEnvVar python("GE_PYTHON", GE_TEST_WEB_EXPORT_SCRIPT_STAND_IN);
    const std::filesystem::path output = root.Path() / "Out";
    const std::filesystem::path pidFile = ExportStagingFolder(output) / "tool.pids";

    BuildPipeline pipeline(nullptr);
    std::atomic<bool> exportEnded{false};
    VCSTestSupport::WatchedChildTree tool;
    std::thread canceller([&] { CancelWhen(pipeline, [&] { return tool.Open(pidFile); }, exportEnded); });
    std::string error;
    const bool exported = RunProjectWebExport(root.Path(), inputs, output, pipeline, error);
    exportEnded.store(true);
    canceller.join();

    ASSERT_TRUE(tool.Child.has_value()) << "the stand-in started no tool: " << error;
    EXPECT_FALSE(exported);
    EXPECT_EQ(error, "Web export cancelled");
    ASSERT_TRUE(tool.Child->WaitUntilDead(Tests::kHangGuard)) << "the tool goes on after the cancel";
    // The shell of the stand-in holds a file of the folder too, until it has ended.
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] { return !PrepareWebExportStaging(output, error).empty(); })) << error;
}

// A build path that ends in a separator names the same folder: the staging folder is beside it, and the next export
// replaces it.
TEST(WebExportRunner, AnOutputPathThatEndsInASeparatorIsStagedBesideTheFolderAndReplaced)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportTrailingSeparator"));
#if defined(_WIN32)
    constexpr std::array<char, 2> kSeparators = {'/', '\\'};
#else
    constexpr std::array<char, 1> kSeparators = {'/'};
#endif
    for (const char separator : kSeparators)
    {
        SCOPED_TRACE(std::string("separator ") + separator);
        const std::filesystem::path folder = root.Path() / (separator == '/' ? "Slash" : "Backslash");
        std::filesystem::path output = folder;
        output += separator;

        ExportWebDist(output, "previous");
        ExportWebDist(output, "next");
        EXPECT_EQ(ReadText(folder / "content.gepak"), "next");
        EXPECT_FALSE(std::filesystem::exists(folder / ".staging"));
        EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(folder).concat(".staging")));
    }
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
// Python writes its arguments and its PATH to a record, and one file into the folder of --out, the staging folder.
// After the script, that file is in the output folder and the export record lists it.
TEST(WebExportRunner, TheScriptGetsTheOutputFolderAsWrittenAndThePackageManagerFoldersFirstOnItsPath)
{
    TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("WebExportStart"));
    const WebExportInputs inputs = WriteExportableProject(root.Path(), "\n");

    const std::filesystem::path record = root.Path() / "python-record.txt";
    const std::filesystem::path python = root.Path() / "python3";
    WriteStubFile(python, "#!/bin/sh\nprintf '%s\\n' \"$@\" \"$PATH\" > '" + PathToUtf8(record) +
                              "'\nwhile [ $# -gt 1 ]; do\n  if [ \"$1\" = --out ]; then mkdir -p \"$2\" && : > "
                              "\"$2/WebPlayer.html\"; fi\n  shift\ndone\n");
    std::filesystem::permissions(python, std::filesystem::perms::owner_all);
    const std::filesystem::path mark = root.Path() / "a-shell-ran-the-command";
    const Testing::ScopedEnvVar pythonVariable("GE_PYTHON", PathToUtf8(python));
    const Testing::ScopedEnvVar markVariable("GE_WEB_EXPORT_MARK", PathToUtf8(mark));

    const std::filesystem::path output = root.Path() / "Out $(touch ${GE_WEB_EXPORT_MARK})";
    BuildPipeline pipeline(nullptr);
    std::string error;
    ASSERT_TRUE(RunProjectWebExport(root.Path(), inputs, output, pipeline, error)) << error;
    std::ifstream recordFile(record);
    ASSERT_TRUE(recordFile.is_open()) << "the export did not start the stand-in";
    std::vector<std::string> lines;
    for (std::string line; std::getline(recordFile, line);)
        lines.push_back(line);
    ASSERT_FALSE(lines.empty());

    EXPECT_FALSE(std::filesystem::exists(mark)) << "a shell ran the command in " << PathToUtf8(output);
    const auto out = std::find(lines.begin(), lines.end(), "--out");
    ASSERT_TRUE(out != lines.end() && out + 1 != lines.end()) << testing::PrintToString(lines);
    EXPECT_EQ(*(out + 1), PathToUtf8(ExportStagingFolder(output)));
    EXPECT_TRUE(lines.back().starts_with("/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:")) << lines.back();

    const std::string recordText = ReadText(output / "export-record.json");
    EXPECT_NE(recordText.find("\"WebPlayer.html\""), std::string::npos) << recordText;
}
#endif
