#include "Engine/Build/WebExportRunner.h"

#include "WebExportContent.h"

#include "Core/ApplicationPaths.h"
#include "Core/Engine.h"
#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Engine/Build/GameConfig.h"
#include "Engine/Build/MaterialVariantCookTool.h"
#include "Engine/Build/OutputPromotion.h"
#include "Platform/Process.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine {
namespace {

/// A usable wasm Player template holds the three files the emscripten link produces
/// (it expands the shell into WebPlayer.html) and the notices the WebPlayer build writes.
constexpr const char* kPlayerLinkFiles[] = {"WebPlayer.html", "WebPlayer.js", "WebPlayer.wasm"};
constexpr const char* kPlayerNoticesFile = "THIRD_PARTY_NOTICES.md";

/// wasm build trees the engine's own presets produce, newest-first by
/// preference: a Release template ships smaller, a Debug one is what a
/// developer usually has.
constexpr const char* kWasmPresetBinDirs[] = {"build/wasm-release/bin", "build/wasm-debug/bin"};

/// Locate Tools/Web/export_web_player.py: the project root first (a project
/// living inside an engine tree), then upwards from the Editor executable.
/// Both walks leave the staged output on purpose: the script reads engine and
/// package shader sources from the repository it sits in, so Web export is a
/// development feature that runs only against an engine source tree.
std::filesystem::path FindExportScript(const std::filesystem::path& projectRoot)
{
    const std::filesystem::path relative = std::filesystem::path("Tools") / "Web" / "export_web_player.py";

    if (!projectRoot.empty())
    {
        const auto inProject = ApplicationPaths::FindFileUpward(projectRoot, relative);
        if (!inProject.empty())
            return inProject;
    }
    return ApplicationPaths::FindFileUpward(ApplicationPaths::GetExecutableDirectory(), relative);
}

bool HoldsPlayerLinkFiles(const std::filesystem::path& directory)
{
    if (directory.empty())
        return false;
    std::error_code ec;
    for (const char* file : kPlayerLinkFiles)
    {
        if (!std::filesystem::is_regular_file(directory / file, ec))
            return false;
    }
    return true;
}

bool IsPlayerTemplateDir(const std::filesystem::path& directory)
{
    std::error_code ec;
    return HoldsPlayerLinkFiles(directory) && std::filesystem::is_regular_file(directory / kPlayerNoticesFile, ec);
}

/// The first tried directory that holds the link files but not the notices: a template
/// that the WebPlayer build wrote before it wrote the notices. Empty when there is none.
std::filesystem::path FindTemplateWithoutNotices(const std::vector<std::filesystem::path>& tried)
{
    for (const auto& directory : tried)
    {
        if (HoldsPlayerLinkFiles(directory))
            return directory;
    }
    return {};
}

/// Resolve the wasm Player template, recording every location tried so a
/// failure can say where it looked.
std::filesystem::path FindPlayerTemplate(const std::filesystem::path& projectRoot,
                                         const std::filesystem::path& engineRoot,
                                         const std::filesystem::path& configured,
                                         std::vector<std::filesystem::path>& outTried)
{
    if (!configured.empty())
    {
        std::filesystem::path path = configured;
        if (path.is_relative() && !projectRoot.empty())
            path = projectRoot / path;
        outTried.push_back(path);
        return IsPlayerTemplateDir(path) ? path : std::filesystem::path{};
    }

    if (!engineRoot.empty())
    {
        for (const char* binDir : kWasmPresetBinDirs)
        {
            const auto candidate = engineRoot / binDir;
            outTried.push_back(candidate);
            if (IsPlayerTemplateDir(candidate))
                return candidate;
        }
    }
    return {};
}

std::string DescribePaths(const std::vector<std::filesystem::path>& paths)
{
    std::string joined;
    for (const auto& path : paths)
    {
        if (!joined.empty())
            joined += ", ";
        joined += PathToUtf8(path);
    }
    return joined.empty() ? std::string("nowhere — no engine tree found") : joined;
}

} // namespace

bool RunWebExport(const BuildSettings& settings,
                  BuildPipeline& pipeline,
                  const WebExportInputs& inputs,
                  const std::function<void(const std::string& line)>& onLine,
                  std::string& outError)
{
    if (settings.projectRoot.empty())
    {
        outError = "Web export needs an open project. Open a project, then build again.";
        return false;
    }
    // The export replaces the whole output folder at its end, so the folder check comes before any work.
    // FinishWebExport checks the folder again after the script.
    if (std::string refusal = BuildPipeline::DescribeOutputFolderRefusal(settings); !refusal.empty())
    {
        outError = std::move(refusal);
        return false;
    }
    if (!HasExactUtf8Form(settings.outputDirectory))
    {
        outError = "Web export cannot write to the output folder '" + PathToUtf8(settings.outputDirectory) +
                   "': a folder name in its path holds a character that cannot be passed to another "
                   "program. Rename that folder, then build again.";
        return false;
    }

    const auto exportScript = FindExportScript(settings.projectRoot);
    if (exportScript.empty())
    {
        outError = "Web export script not found (Tools/Web/export_web_player.py). Web export is a "
                   "development feature: it runs from an engine source tree and a packaged Editor "
                   "does not ship it. Run an Editor built from the engine repo, or place the "
                   "project inside that repo.";
        return false;
    }
    // <engine root>/Tools/Web/export_web_player.py
    const auto engineRoot = exportScript.parent_path().parent_path().parent_path();

    std::vector<std::filesystem::path> templatesTried;
    const auto playerTemplate = FindPlayerTemplate(settings.projectRoot, engineRoot, inputs.playerTemplate, templatesTried);
    if (playerTemplate.empty())
    {
        const auto withoutNotices = FindTemplateWithoutNotices(templatesTried);
        if (!withoutNotices.empty())
        {
            outError = PathToUtf8(withoutNotices) + " has no " + kPlayerNoticesFile +
                       ". Build the WebPlayer target again in the wasm build tree that holds it, for "
                       "example: cmake --build --preset wasm-debug --target WebPlayer.";
            return false;
        }
        outError = "No wasm Player template found (looked in: " + DescribePaths(templatesTried) +
                   "). Build one with: Tools/emsdk/setup.sh && cmake --preset wasm-debug && "
                   "cmake --build --preset wasm-debug --target WebPlayer — then point "
                   "Settings > Build > Web > Player template at the directory holding "
                   "WebPlayer.html, WebPlayer.js, WebPlayer.wasm and THIRD_PARTY_NOTICES.md (the "
                   "WebPlayer build writes all four).";
        return false;
    }

    const PythonExecutableSearch python = FindPythonExecutable();
    if (python.Executable.empty())
    {
        outError = "Web export needs Python 3. " + python.Error + " Then restart the Editor.";
        return false;
    }

    const auto materialCook = FindMaterialVariantCook();
    if (materialCook.empty())
    {
        outError = "MaterialVariantCook was not found next to this Editor. Build it with: "
                   "cmake --build <build dir> --target MaterialVariantCook.";
        return false;
    }

    const auto shaderPackages = inputs.shaderPackagesRoot;
    std::error_code ec;
    if (!std::filesystem::is_directory(shaderPackages, ec))
    {
        outError = "This Editor has no staged shader packages at " + PathToUtf8(shaderPackages) +
                   ", which the Web export cooks to WGSL. Rebuild the Editor so its assets are staged.";
        return false;
    }

    // The script writes the dist into the staging folder beside the output folder. The output folder changes only
    // in FinishWebExport, so a failed or cancelled export leaves it as it was.
    const std::filesystem::path staging = PrepareWebExportStaging(settings.outputDirectory, outError);
    if (staging.empty())
        return false;

    // The export's own scratch folder beside its output: the generated game.config, the content list and the
    // stripped scenes, removed after the run.
    std::filesystem::path scratch = staging;
    scratch += ".web-export";
    std::filesystem::remove_all(scratch, ec);
    std::filesystem::create_directories(scratch, ec);

    // The project directory holds no game.config; the export needs one, and the
    // Editor's build settings are what a desktop package would be built from.
    const auto generatedConfig = scratch / "game.config";
    GameConfig config = settings.playerConfig;
    if (!SaveGameConfig(generatedConfig, config))
    {
        outError = "Failed to write the generated game.config at " + PathToUtf8(generatedConfig) +
                   ". Check that the build folder is writable.";
        std::filesystem::remove_all(scratch, ec);
        return false;
    }

    // What ships is decided here, by the desktop export's collection; the script
    // stages exactly this list.
    const auto contentList = scratch / kWebExportContentListName;
    std::vector<std::string> contentWarnings;
    const EditorOnlyComponentNames* const editorOnly = pipeline.TakeEditorOnlyComponents(outError);
    if (!editorOnly || !StageWebExportContent(EngineCore::GetInstance().GetAssetManager(), settings,
                                              EngineCore::GetInstance().GetResolvedAssetRoot(), scratch, *editorOnly,
                                              contentWarnings, outError))
    {
        std::filesystem::remove_all(scratch, ec);
        return false;
    }
    for (const std::string& warning : contentWarnings)
    {
        if (onLine)
            onLine("warning: " + warning);
    }

    // The script waits for the tools that it starts. They write into the staging folder, which the next export clears.
    ProcessLaunch launch{.Executable = PathToUtf8(python.Executable),
                         .Arguments = {PathToUtf8(exportScript), "--project", PathToUtf8(settings.projectRoot),
                                       "--game-config", PathToUtf8(generatedConfig), "--content-list",
                                       PathToUtf8(contentList), "--out", PathToUtf8(staging),
                                       "--template", PathToUtf8(playerTemplate), "--shaderpkg-dir",
                                       PathToUtf8(shaderPackages), "--material-cook", PathToUtf8(materialCook)},
                         .CancelEndsProcessTree = true};
    if (const std::filesystem::path imported = scratch / kWebExportImportedMaterialsName;
        std::filesystem::is_directory(imported, ec))
    {
        launch.Arguments.emplace_back("--imported-materials");
        launch.Arguments.push_back(PathToUtf8(imported));
    }
#if !defined(_WIN32)
    // The cook starts glslc; a Finder-launched Editor inherits a PATH
    // without the usual package-manager prefixes.
    launch.Environment.push_back({"PATH", PathWithPackageManagerFolders()});
#endif

    std::string lastLine;
    const ShellProcessResult result = pipeline.RunProcess(launch, [&lastLine, &onLine](const std::string& line) {
        if (!line.empty())
            lastLine = line;
        if (onLine)
            onLine(line);
    });

    std::filesystem::remove_all(scratch, ec);

    if (result.cancelled || pipeline.IsCancelled())
    {
        outError = "Web export cancelled";
        return false;
    }
    if (result.exitCode != 0)
    {
        outError = "Web export failed";
        if (!lastLine.empty())
            outError += ": " + lastLine;
        return false;
    }
    return FinishWebExport(settings.outputDirectory, [&pipeline]() { return pipeline.IsCancelled(); }, onLine, outError);
}

std::filesystem::path PrepareWebExportStaging(const std::filesystem::path& outputDirectory, std::string& outError)
{
    const std::filesystem::path staging = ExportStagingFolder(outputDirectory);
    std::error_code ec;
    std::filesystem::remove_all(staging, ec);
    if (ec)
    {
        outError = "Cannot clear the Web export's staging folder '" + PathToNativeUtf8(staging.lexically_normal()) +
                   "' (" + ec.message() + "). Close any program that uses a file in it, then build again.";
        return {};
    }
    return staging;
}

bool FinishWebExport(const std::filesystem::path& outputDirectory,
                     const std::function<bool()>& shouldCancel,
                     const std::function<void(const std::string& line)>& onLine,
                     std::string& outError)
{
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    const bool promoted = PromoteFinishedExport(ExportStagingFolder(outputDirectory), outputDirectory, errors,
                                                warnings, shouldCancel);
    for (const std::string& warning : warnings)
    {
        if (onLine)
            onLine("warning: " + warning);
    }
    if (!promoted)
        outError = Join(errors, " ");
    return promoted;
}

} // namespace GameEngine
