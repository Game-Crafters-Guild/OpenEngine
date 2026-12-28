#include "WebExportContent.h"

#include "AssetDatabase/AssetRecord.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Assets/RecordedMeshBounds.h"
#include "Core/Application.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/MaterialVariantCookTool.h"
#include "Engine/Build/SceneExportStrip.h"
#include "Engine/Build/ShippedSceneRead.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Rendering/Core/Device.h"
#include "StagedAssetRedirects.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>

#include <fstream>

namespace GameEngine
{
namespace
{

std::string GenericUtf8(const std::filesystem::path& path)
{
    const std::u8string utf8 = path.generic_u8string();
    return std::string(utf8.begin(), utf8.end());
}

std::filesystem::path AbsoluteSource(const AssetManifestEntry& entry, const std::filesystem::path& projectAssetRoot)
{
    return entry.sourcePath.is_absolute() ? entry.sourcePath : projectAssetRoot / entry.sourcePath;
}

// What the web game knows of the shipped models before it loads one.
struct ShippedModels
{
    // The converted documents of the embedded materials that their meshes draw.
    std::vector<MaterialDocument> ImportedMaterials;
    // The boxes of the meshes of each model (EncodeMeshBounds).
    FlatMap<GUID, std::string> MeshBounds;
};

// Loads each model of the manifest once, as the desktop export does (BuildPipeline::WriteExportMeshLayouts).
ShippedModels ReadShippedModels(const AssetManifest& manifest, const std::filesystem::path& projectAssetRoot,
                                std::vector<std::string>& outWarnings)
{
    ShippedModels shipped;
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        if (entry.type != AssetType::Model || entry.sourcePath.empty())
            continue;
        const std::filesystem::path source = AbsoluteSource(entry, projectAssetRoot);
        ModelAsset model(entry.guid, source);
        if (!model.Load())
        {
            outWarnings.push_back("Imported materials: failed to load " + PathToUtf8(source) +
                                  "; a material of it that uses a lobe has no program in the web game.");
            continue;
        }
        shipped.MeshBounds.InsertOrAssign(entry.guid, EncodeMeshBounds(MeshBoundsOf(model)));
        const std::vector<GUID> slots = Engine::Renderer::ResolveModelSlotMaterials(entry.guid, model);
        for (uint32 meshIndex = 0; meshIndex < model.GetMeshCount(); ++meshIndex)
        {
            const uint32 slot = model.GetMesh(meshIndex).MaterialIndex;
            if (slot < slots.size() &&
                slots[slot] == Engine::Renderer::ModelMaterialBridge::DeriveMaterialGuid(entry.guid, slot))
                shipped.ImportedMaterials.push_back(
                    Engine::Renderer::ModelMaterialBridge::Convert(entry.guid, slot, model.GetMaterials()[slot]).document);
        }
    }
    return shipped;
}

// Copies the manifest's scenes under `scenesRoot` at their staged paths and strips them there, as
// the desktop export strips the scenes it stages.
bool StageStrippedScenes(const AssetManifest& manifest, const std::filesystem::path& projectAssetRoot,
                         const std::filesystem::path& scenesRoot, const EditorOnlyComponentNames& editorOnly,
                         std::string& outError)
{
    AssetManifest scenes;
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        if ((entry.type != AssetType::Scene && entry.type != AssetType::Prefab) || entry.sourcePath.empty())
            continue;
        const std::filesystem::path staged = scenesRoot / entry.outputPath;
        std::error_code ec;
        std::filesystem::create_directories(staged.parent_path(), ec);
        std::filesystem::copy_file(AbsoluteSource(entry, projectAssetRoot), staged,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec)
        {
            outError = "Failed to stage the scene " + PathToUtf8(entry.outputPath) + " for the web export: " +
                       ec.message();
            return false;
        }
        scenes.entries.push_back(entry);
    }
    std::string reason;
    if (!StripEditorOnlyComponentsFromStagedScenes(scenesRoot, scenes, editorOnly, {}, reason))
    {
        outError = "Failed to strip the editor-only components from a scene for the web export: " + reason;
        return false;
    }
    return true;
}

// Writes the asset database of the web game: a row for each file that ships from the project's asset folder, with the
// `meshBounds` of a model, and the redirects to it. The web game mounts these files as a project, which has no other
// source of a renamed file's GUIDs.
bool WriteWebAssetDatabase(const AssetRegistry& registry, const AssetManifest& manifest,
                           const FlatMap<GUID, std::string>& meshBounds, const std::filesystem::path& file,
                           std::string& outError)
{
    constexpr std::string_view kAssetsPrefix = "Assets/";
    AssetDatabase::AssetStore_TextJsonl store(nullptr);
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        const std::string staged = GenericUtf8(entry.outputPath);
        if (entry.sourcePath.empty() || !staged.starts_with(kAssetsPrefix))
            continue; // a package's file, which the web game does not mount
        AssetDatabase::AssetRecord record;
        record.path = AssetDatabase::AssetStore_TextJsonl::NormalizeCanonicalPath(staged.substr(kAssetsPrefix.size()));
        // A file of the engine is a file of the project in the web game.
        record.guid = entry.sourceAlias == kAssetSourceAliasEditor
                          ? AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, record.path)
                          : entry.guid;
        record.type = entry.type;
        if (const std::string* boxes = meshBounds.Find(entry.guid))
            record.kv[kMeshBoundsDerivedKey] = *boxes;
        store.UpsertAsset(record, nullptr);
        StageAssetRedirects(registry, entry, record.guid, store);
    }
    std::string reason;
    if (store.SaveToFile(file, &reason))
        return true;
    outError = "Failed to write the asset database of the web export at " + PathToUtf8(file) + ": " + reason;
    return false;
}

} // namespace

bool StageWebExportContent(AssetManager& assets, const BuildSettings& settings,
                           const std::filesystem::path& projectAssetRoot, const std::filesystem::path& scratchRoot,
                           const EditorOnlyComponentNames& editorOnly,
                           std::vector<std::string>& outWarnings, std::string& outError)
{
    AssetCollector collector(assets);
    collector.SetPipelineShaderSource(Rendering::ShaderSourceKind::Wgsl);
    AssetManifest manifest;
    if (!collector.CollectGameContent(settings.scenes, settings.renderPipelinePath, projectAssetRoot, manifest,
                                      outWarnings, outError))
        return false;
    if (const std::vector<std::string> errors =
            DescribeScenesThatDoNotLoad(assets, manifest, projectAssetRoot, outWarnings);
        !errors.empty())
    {
        outError = Join(errors, "\n");
        return false;
    }

    const std::filesystem::path scenesRoot = scratchRoot / "scenes";
    if (!StageStrippedScenes(manifest, projectAssetRoot, scenesRoot, editorOnly, outError))
        return false;

    const ShippedModels shippedModels = ReadShippedModels(manifest, projectAssetRoot, outWarnings);
    const std::filesystem::path assetDatabase = scratchRoot / kDefaultAssetDatabaseFile;
    if (!WriteWebAssetDatabase(assets.GetRegistry(), manifest, shippedModels.MeshBounds, assetDatabase, outError))
        return false;

    nlohmann::json files = nlohmann::json::array();
    files.push_back({{"source", GenericUtf8(assetDatabase)}, {"path", kWebExportAssetDatabasePath}});
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        if (entry.sourcePath.empty())
            continue;
        const std::filesystem::path source = entry.type == AssetType::Scene || entry.type == AssetType::Prefab
                                                 ? scenesRoot / entry.outputPath
                                                 : AbsoluteSource(entry, projectAssetRoot);
        files.push_back({{"source", GenericUtf8(source)}, {"path", GenericUtf8(entry.outputPath)}});
    }

    const std::filesystem::path listPath = scratchRoot / kWebExportContentListName;
    std::ofstream out(listPath, std::ios::binary | std::ios::trunc);
    out << nlohmann::json{{"files", std::move(files)}}.dump(2) << '\n';
    if (!out)
    {
        outError = "Failed to write the web export content list at " + PathToUtf8(listPath) +
                   ". Check that the build folder is writable.";
        return false;
    }

    std::string importedError;
    WriteImportedMaterialTargets(scratchRoot / kWebExportImportedMaterialsName, shippedModels.ImportedMaterials,
                                 importedError);
    if (!importedError.empty())
        outWarnings.push_back(std::move(importedError));
    return true;
}
} // namespace GameEngine
