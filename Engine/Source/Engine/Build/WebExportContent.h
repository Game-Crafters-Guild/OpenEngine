#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine
{
class AssetManager;
class EditorOnlyComponentNames;
struct BuildSettings;

/// The content list's file name under the export's scratch folder.
inline constexpr const char* kWebExportContentListName = "content.json";
/// The folder of the shipped imported materials' sets under the export's scratch folder (--imported-materials).
inline constexpr const char* kWebExportImportedMaterialsName = "imported-materials";

/// Where the web game reads its asset database: the default file of its workspace folder (Apps/Player/Source/WebMain.cpp).
inline constexpr const char* kWebExportAssetDatabasePath = ".workspace/AssetDatabase.assetdb";

/// Stages the project content a Web export ships under `scratchRoot` and writes the list
/// export_web_player.py stages verbatim (--content-list) to `scratchRoot`/kWebExportContentListName.
/// The content is the desktop export's: the manifest AssetCollector::CollectGameContent collects
/// over `settings.scenes` and `settings.renderPipelinePath`, so source files and Editor/ folders
/// never ship, and the scenes are staged under `scratchRoot` and stripped of the components that `editorOnly`
/// names (StripEditorOnlyComponentsFromStagedScenes) as the desktop export strips them.
/// The list also has the asset database of the web game (kWebExportAssetDatabasePath). It names the shipped files only,
/// and holds the box of each mesh of a shipped model, so the game knows its size before it reads the file.
/// JSON: {"files": [{"source": "<absolute path>", "path": "<staged path>"}]}. It also writes the sets of the
/// shipped models' embedded materials to `scratchRoot`/kWebExportImportedMaterialsName (WriteImportedMaterialTargets).
/// False with `outError` set when the content cannot be collected, a scene cannot be staged or
/// stripped, or the list cannot be written; `outWarnings` receives what ships incomplete.
bool StageWebExportContent(AssetManager& assets, const BuildSettings& settings,
                           const std::filesystem::path& projectAssetRoot, const std::filesystem::path& scratchRoot,
                           const EditorOnlyComponentNames& editorOnly,
                           std::vector<std::string>& outWarnings, std::string& outError);
} // namespace GameEngine
