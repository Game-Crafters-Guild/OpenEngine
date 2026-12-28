#include "Engine/Build/StagedAssetCook.h"

#include "StagedAssetPlacements.h"

#include "AssetCore/AssetTypes.h"
#include "Assets/ParserRegistry.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/SceneExportStrip.h"
#include "Engine/Build/TexturePackageCook.h"
#include "AssetDatabase/AssetDatabasePaths.h"
#include "Assets/FarRepresentationCache.h"
#include "Engine/Build/EngineFilesReadByName.h"
#include "Engine/Build/RuntimeDependencyStaging.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Rendering/ShaderCache/ShaderCacheArchive.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <system_error>

namespace GameEngine
{
bool CookStagedContent(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                       const AssetRegistry& registry, const ParserRegistry& parsers,
                       const EditorOnlyComponentNames& editorOnly, TextureCookWorkers* textureWorkers,
                       JobSystem::WorkStealingThreadPool* manifestParsePool,
                       const std::function<bool()>& cancelRequested, TexturePackageCookStats& textureStats,
                       std::vector<std::filesystem::path>& replacedTextureSources, std::string& error)
{
    if (!StripEditorOnlyComponentsFromStagedScenes(contentRoot, manifest, editorOnly, cancelRequested, error))
        return false;
    if (!StagePackagedTextureCooks(contentRoot, manifest, registry, textureWorkers, manifestParsePool,
                                   cancelRequested, textureStats, replacedTextureSources, error))
        return false;
    return CookStagedAssets(contentRoot, manifest, parsers, cancelRequested, error);
}

bool CookStagedAssets(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                      const ParserRegistry& parsers, const std::function<bool()>& cancelRequested,
                      std::string& error)
{
    error.clear();
    for (const auto& entry : manifest.entries)
    {
        if (cancelRequested && cancelRequested())
            return false;
        const auto parser = parsers.FindParser(entry.sourcePath);
        if (!parser)
            continue;
        std::string reason;
        if (!parser->CookForPackage(contentRoot / entry.outputPath, reason))
        {
            error = PathToUtf8(entry.outputPath) + ": " + reason;
            return false;
        }
    }
    return true;
}

namespace
{

using enum StagedAssetPlace;

// Each row names the reader that takes the type's file: a Packed or PackedAsIs reader takes it through the mounted
// content, a Loose reader opens the disk until the step that the row names.
constexpr StagedAssetPlacement kStagedAssetPlacements[] = {
    {AssetType::Model, Packed, "ModelAsset.cpp and ModelAssetLoadGltf.cpp read through the shared readers"},
    {AssetType::Audio, Packed, "AssetTasks.cpp and AudioAsset.cpp read through the shared readers"},
    {AssetType::Scene, Packed, "SceneIO.cpp reads through the shared text reader"},
    {AssetType::Prefab, Packed, "SceneIO.cpp reads through the shared text reader"},
    {AssetType::Material, Packed, "MaterialAsset.cpp reads through the shared readers"},
    {AssetType::Script, Packed, "ScriptAsset.cpp reads through the shared readers"},
    {AssetType::CubeLut, Packed, "CubeLutAsset.cpp reads through the shared readers"},
    {AssetType::RenderPipeline, Packed, "RenderPipelineAsset.cpp reads through the shared readers"},
    {AssetType::Animation, Packed, "AnimationClip.cpp reads through the shared readers"},
    {AssetType::AnimationLibrary, Packed, "AnimationLibrary.cpp reads through the shared readers"},
    {AssetType::AnimationController, Packed, "AnimationController.cpp reads through the shared readers"},
    {AssetType::SpriteFrames, Packed, "SpriteFrames.cpp reads through the shared readers"},
    {AssetType::Timeline, Packed, "TimelineAsset.cpp reads through the shared readers"},
    {AssetType::SkeletonProfile, Packed, "SkeletonProfile.cpp reads through the shared readers"},
    {AssetType::HumanoidRig, Packed, "HumanoidRig.cpp reads through the shared readers"},
    {AssetType::RetargetMap, Packed, "RetargetMap.cpp reads through the shared readers"},
    {AssetType::DayCycleProfile, Packed, "DayCycleProfile.cpp reads through the shared readers"},
    {AssetType::FlareAtlas, Packed, "FlareAtlasAsset.cpp reads through the shared readers"},
    {AssetType::LensFlareDefinition, Packed, "LensFlareDefinitionAsset.cpp reads through the shared readers"},
    {AssetType::Graph, Packed, "GraphAsset.cpp reads through the shared readers"},
    {AssetType::NavigationGrid, Packed, "NavGridAsset.cpp reads through the shared readers"},
    {AssetType::NavigationSurfaceData, Packed, "NavSurfaceAsset.cpp reads through the shared readers"},
    {AssetType::TerrainZoneData, Packed, "BinaryAsset.cpp reads through the shared readers"},
    {AssetType::OceanWaveSpectrum, Packed, "BinaryAsset.cpp reads through the shared readers"},
    {AssetType::TerrainMaterialLibrary, Packed, "TerrainMaterialLibraryAsset.cpp reads through the shared readers"},
    {AssetType::ParticleStack, Packed, "ParticleStackAsset.cpp reads through the shared readers"},
    {AssetType::ParticleSheet, Packed, "ParticleSheetAsset.cpp reads through the shared readers"},
    {AssetType::AiOptionSet, Packed, "DataAsset.inl reads through the shared readers"},
    {AssetType::AiStateTree, Packed, "DataAsset.inl reads through the shared readers"},
    {AssetType::OceanDepthCache, Packed, "DataAsset.inl reads through the shared readers"},
    {AssetType::OceanFFTCollision, Packed, "DataAsset.inl reads through the shared readers"},
    {AssetType::OceanSettings, Packed, "DataAsset.inl reads through the shared readers"},
    {AssetType::OceanPreset, Packed, "DataAsset.inl reads through the shared readers"},
    {AssetType::Unknown, Packed, "a game's code reads its data files through the shared readers or GameContent.ReadFile; "
                                 "a library and a license stay loose by name (StaysLooseByName)"},
    {AssetType::Texture, Packed, "TextureAsset.cpp, the FBX texture search, TerrainService.cpp's picture heightmap and "
                                 "the alpha probes read through the shared readers; a style sheet's url() asks "
                                 "ContentOrDiskHasFile; the cooked payloads in Tex are packed by place"},
    {AssetType::Shader, Packed, "ShaderSourceAsset.cpp and ShaderProgramAsset.cpp read through the shared readers"},
    {AssetType::Font, Packed, "FontResolver.cpp asks ContentOrDiskHasFile and reads through the shared readers"},
    {AssetType::XML, Packed, "XmlAsset.cpp and UILayoutAssetParser.cpp read through the shared readers"},
    {AssetType::UILayout, Packed, "UILayoutAsset.cpp and XMLParser.cpp read through the shared readers"},
    {AssetType::UIStyle, Packed, "UIStyleAsset.cpp and CssImports.cpp read through the shared readers"},
    {AssetType::AnimationGraph, Packed, "AnimationGraphAsset.h reads through the shared text reader"},
    {AssetType::ClipSet, Packed, "ClipSetAsset.h reads through the shared text reader"},
    {AssetType::TerrainHeightmap, Packed, "RawHeightmapDecodes.cpp reads the whole file through the file read queue"},
    {AssetType::TerrainHeightLayer, PackedAsIs, "HeightLayerStore.cpp reads it page by page through PageStoreReader"},
    {AssetType::Video, PackedAsIs,
     "VideoPlayer.mm and VideoPlayerFFmpeg.cpp read the clip by range through PackedClipSource, any size"},
    {AssetType::NativeSource, Loose, "an export never ships it"},
};

bool IsPackedType(AssetType type)
{
    const auto* row = std::ranges::find(kStagedAssetPlacements, type, &StagedAssetPlacement::Type);
    return row != std::ranges::end(kStagedAssetPlacements) && row->Place != Loose;
}

FileSystem::AddStorage StorageOf(AssetType type)
{
    const auto* row = std::ranges::find(kStagedAssetPlacements, type, &StagedAssetPlacement::Type);
    return row != std::ranges::end(kStagedAssetPlacements) && row->Place == PackedAsIs
               ? FileSystem::AddStorage::AsIs
               : FileSystem::AddStorage::WriterDecides;
}

// `what` names the kind of `path`: "packed file" or "staged folder".
std::string RemovalRefusal(std::string_view what, const std::filesystem::path& path, const std::error_code& ec)
{
    return "Could not remove the " + std::string(what) + " '" + PathToUtf8(path) + "': " + FileSystem::SystemReason(ec) +
           ". Make the export folder writable, then export again.";
}

// The files that an export packs: each is added whole at its path under the content root, once.
struct StagedPack
{
    FileSystem::ContentArchiveWriter Writer;
    FlatSet<std::string> Keys; // the writer's key of each added name: ASCII letter case folds
    std::vector<std::filesystem::path> LooseFiles;
    std::size_t DataFiles = 0; // the Unknown entries added: data files and glTF buffers
    std::filesystem::path FirstDataFile; // the first of them, as the manifest names it
};

bool AddStagedFile(const std::filesystem::path& contentRoot, const std::filesystem::path& file, StagedPack& pack,
                   std::string& error, FileSystem::AddStorage storage = FileSystem::AddStorage::WriterDecides)
{
    const std::filesystem::path entry = RelativePathUnderRoot(file, contentRoot);
    std::error_code ec;
    std::filesystem::path extendedFile;
    const std::uintmax_t bytes = std::filesystem::file_size(FileSystem::SystemPathOf(file, extendedFile), ec);
    if (entry.empty() || ec)
    {
        error = "Could not pack the staged file '" + PathToUtf8(file) + "': " +
                (ec ? FileSystem::SystemReason(ec) : std::string("it is not under the content folder")) + ". Export again.";
        return false;
    }
    std::string name = PathToUtf8(entry);
    if (!pack.Keys.Insert(ToLowerAscii(name)))
        return true;
    pack.Writer.AddFromSource(std::move(name), file, {{0, bytes}}, storage);
    pack.LooseFiles.push_back(file);
    return true;
}

std::string ReadRefusal(const std::filesystem::path& folder, const std::error_code& ec)
{
    return "Could not read the staged folder '" + PathToUtf8(folder) + "': " + FileSystem::SystemReason(ec) +
           ". Make the export folder readable, then export again.";
}

// Lists each regular file under `root` at any depth, named under `root`, and does not enter `skipped`. The walk opens
// `root` in the long-path form, so an install folder past the system's path limit reads. A walk that ends on an error
// fails with the folder that the walk entered last in `error`.
bool ListStagedFiles(const std::filesystem::path& root, const std::filesystem::path& skipped,
                     std::vector<std::filesystem::path>& files, std::string& error)
{
    const std::filesystem::path walkRoot = FileSystem::ExtendedLengthPath(root);
    std::filesystem::path folder = root; // the folder that the walk entered last
    std::error_code ec;
    for (auto entry = std::filesystem::recursive_directory_iterator(walkRoot, ec);
         !ec && entry != std::filesystem::recursive_directory_iterator(); entry.increment(ec))
    {
        const std::filesystem::path path = root / RelativePathUnderRoot(entry->path(), walkRoot);
        std::error_code typeEc;
        if (entry->is_directory(typeEc))
        {
            if (path == skipped)
                entry.disable_recursion_pending();
            else
                folder = path;
        }
        else if (entry->is_regular_file(typeEc))
        {
            files.push_back(path);
        }
    }
    if (!ec)
        return true;
    error = ReadRefusal(folder, ec);
    return false;
}

// True when the system finds nothing at `path`. A failed look is not "nothing".
bool NothingAt(const std::filesystem::path& path)
{
    std::error_code ec;
    std::filesystem::path extendedPath;
    return std::filesystem::status(FileSystem::SystemPathOf(path, extendedPath), ec).type() ==
           std::filesystem::file_type::not_found;
}

// Adds every file under each staged mount's cooked texture folder: `<contentRoot>/Tex` and `<package>/Tex` for each
// folder under `<contentRoot>/Packages`. A folder that is not there adds nothing; any other walk error fails the pack.
bool AddCookedTextures(const std::filesystem::path& contentRoot, StagedPack& pack, std::string& error)
{
    std::vector<std::filesystem::path> mountRoots{contentRoot};
    const std::filesystem::path packages = contentRoot / "Packages";
    if (!NothingAt(packages))
    {
        std::error_code ec;
        std::filesystem::path extendedPackages;
        const std::filesystem::path& systemPackages = FileSystem::SystemPathOf(packages, extendedPackages);
        for (auto package = std::filesystem::directory_iterator(systemPackages, ec);
             !ec && package != std::filesystem::directory_iterator(); package.increment(ec))
        {
            std::error_code typeEc;
            if (package->is_directory(typeEc))
                mountRoots.push_back(packages / package->path().filename());
        }
        if (ec)
        {
            error = ReadRefusal(packages, ec);
            return false;
        }
    }
    std::vector<std::filesystem::path> files;
    for (const std::filesystem::path& mountRoot : mountRoots)
    {
        const std::filesystem::path folder = mountRoot / AssetDatabase::kTextureCacheDirectoryName;
        if (!NothingAt(folder) && !ListStagedFiles(folder, {}, files, error))
            return false;
    }
    for (const std::filesystem::path& file : files)
        if (!AddStagedFile(contentRoot, file, pack, error))
            return false;
    return true;
}

// Adds every file of the export's cooked terrain folder, `<contentRoot>/Assets/Cooked/Terrain` (TerrainPageExport.h),
// stored as is: a running game reads their pages by range. A folder that is not there adds nothing.
bool AddCookedTerrain(const std::filesystem::path& contentRoot, StagedPack& pack, std::string& error)
{
    const std::filesystem::path folder = contentRoot / "Assets" / "Cooked" / "Terrain";
    std::vector<std::filesystem::path> files;
    if (!NothingAt(folder) && !ListStagedFiles(folder, {}, files, error))
        return false;
    for (const std::filesystem::path& file : files)
        if (!AddStagedFile(contentRoot, file, pack, error, FileSystem::AddStorage::AsIs))
            return false;
    return true;
}

// The Editor build touches this stamp in its staged engine shader folder (Apps/Editor/CMakeLists.txt,
// _GE_EDITOR_SHADERS_STAMP) and the export copies it with that folder. No reader asks for it: the pack drops it.
constexpr std::string_view kShaderStageStampName = ".stage-shaders.stamp";

// True for a file of a shader kind: an extension of the Shader asset type, or a compiled stage or shader package.
bool IsShaderFile(const std::filesystem::path& file)
{
    const std::string extension = ToLowerAscii(PathToUtf8(file.extension()));
    return extension == ".spv" || extension == ".shaderpkg" || IsValidExtensionForAssetType(AssetType::Shader, extension);
}

// The staged file of each manifest entry, lexically normal, but a texture source that its payload replaced: a file at
// that place is no entry's file.
FlatSet<std::filesystem::path> StagedEntryFiles(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                                                const FlatSet<std::filesystem::path>& replacedTextureSources)
{
    FlatSet<std::filesystem::path> entries;
    for (const AssetManifestEntry& entry : manifest.entries)
        if (std::filesystem::path file = (contentRoot / entry.outputPath).lexically_normal();
            !replacedTextureSources.Contains(file))
            entries.Insert(std::move(file));
    return entries;
}

// Adds the files that a Player opens by place outside the asset database: each engine file that it reads by name
// (EngineFilesPlayerReadsByName, under `<contentRoot>/Assets`) and each file of the impostor folder (the folder of
// FarFormBuildListFile). A manifest entry at such a place is left to AddPackedEntries and its type's row. A place with
// nothing adds nothing; a look or a walk that fails fails the pack.
bool AddFilesReadByPlace(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                         const FlatSet<std::filesystem::path>& replacedTextureSources, StagedPack& pack,
                         std::string& error)
{
    const std::filesystem::path assets = contentRoot / "Assets";
    std::vector<std::filesystem::path> files;
    for (const char* relativePath : EngineFilesPlayerReadsByName())
    {
        const std::filesystem::path file = (assets / relativePath).lexically_normal();
        std::error_code ec;
        std::filesystem::path extendedFile;
        const std::filesystem::file_type type =
            std::filesystem::status(FileSystem::SystemPathOf(file, extendedFile), ec).type();
        if (type == std::filesystem::file_type::not_found)
            continue;
        if (type != std::filesystem::file_type::regular)
        {
            error = "Could not pack the engine file '" + PathToUtf8(file) + "': " +
                    (ec ? FileSystem::SystemReason(ec) : std::string("it is not a file")) + ". Export again.";
            return false;
        }
        files.push_back(file);
    }
    const std::filesystem::path impostors = FarFormBuildListFile(assets).parent_path();
    if (!NothingAt(impostors) && !ListStagedFiles(impostors, {}, files, error))
        return false;
    const FlatSet<std::filesystem::path> entries = StagedEntryFiles(contentRoot, manifest, replacedTextureSources);
    for (const std::filesystem::path& file : files)
        if (!entries.Contains(file.lexically_normal()) && !AddStagedFile(contentRoot, file, pack, error))
            return false;
    return true;
}

// Adds each file under the engine's shader folder but the stage stamp (kept in `stamps`), and each file of a shader
// kind elsewhere. A manifest entry is left to AddPackedEntries and its type's row: a project's own Assets/Shaders is
// that same folder. The walk skips `cacheFolder`: its own adder adds it, and the writer refuses a name added twice.
bool AddShaderFiles(const std::filesystem::path& contentRoot, const std::filesystem::path& engineShaders,
                    const std::filesystem::path& cacheFolder, const AssetManifest& manifest,
                    const FlatSet<std::filesystem::path>& replacedTextureSources, StagedPack& pack,
                    std::vector<std::filesystem::path>& stamps, std::string& error)
{
    const FlatSet<std::filesystem::path> entries = StagedEntryFiles(contentRoot, manifest, replacedTextureSources);
    std::vector<std::filesystem::path> files;
    if (!ListStagedFiles(contentRoot, cacheFolder, files, error))
        return false;
    for (const std::filesystem::path& file : files)
    {
        const bool inEngineShaders = !RelativePathUnderRoot(file, engineShaders).empty();
        const bool isStamp = inEngineShaders && file.filename() == std::filesystem::path(kShaderStageStampName);
        if (isStamp)
            stamps.push_back(file);
        const bool packs = inEngineShaders ? !isStamp : IsShaderFile(file);
        if (packs && !entries.Contains(file.lexically_normal()) && !AddStagedFile(contentRoot, file, pack, error))
            return false;
    }
    return true;
}

// Removes each empty folder under `folder`, deepest first, then `folder` when that leaves it empty.
bool RemoveEmptyFolders(const std::filesystem::path& folder, std::string& error)
{
    std::error_code ec;
    std::filesystem::path extendedFolder;
    const std::filesystem::path& systemFolder = FileSystem::SystemPathOf(folder, extendedFolder);
    if (!std::filesystem::is_directory(systemFolder, ec))
        return true;
    std::vector<std::filesystem::path> children;
    for (auto entry = std::filesystem::directory_iterator(systemFolder, ec);
         !ec && entry != std::filesystem::directory_iterator(); entry.increment(ec))
        if (entry->is_directory(ec))
            children.push_back(folder / entry->path().filename());
    for (const std::filesystem::path& child : children)
        if (!RemoveEmptyFolders(child, error))
            return false;
    if (!std::filesystem::is_empty(systemFolder, ec) || ec)
        return true;
    if (std::filesystem::remove(systemFolder, ec))
        return true;
    error = RemovalRefusal("staged folder", folder, ec);
    return false;
}

// Removes `folder` whole; a missing folder is removed already.
bool RemoveStagedFolder(const std::filesystem::path& folder, std::string& error)
{
    std::error_code ec;
    std::filesystem::remove_all(FileSystem::ExtendedLengthPath(folder), ec);
    if (!ec)
        return true;
    error = RemovalRefusal("staged folder", folder, ec);
    return false;
}

// True for a file under a folder named "license", "licence" or "notice", each also with an "s": some licenses must ship
// where a person can read them. ASCII letter case is ignored.
bool IsInsideLicenseFolder(const std::filesystem::path& file)
{
    for (const std::filesystem::path& part : file.parent_path())
    {
        const std::string folder = ToLowerAscii(PathToUtf8(part));
        for (const std::string_view word : {"license", "licenses", "licence", "licences", "notice", "notices"})
        {
            if (folder == word)
                return true;
        }
    }
    return false;
}

// True when `name` starts with the word `word`: the word, or the word and an "s", alone or followed by '-', '_' or '.'.
bool StartsWithWord(std::string_view name, std::string_view word)
{
    if (!name.starts_with(word))
        return false;
    name.remove_prefix(word.size());
    if (name.starts_with('s'))
        name.remove_prefix(1);
    return name.empty() || name.front() == '-' || name.front() == '_' || name.front() == '.';
}

// True for a file under a folder whose name ends in ".framework", ".bundle", ".dSYM", ".app" or ".plugin": the system
// and its tools read such a folder whole.
bool IsInsideBundle(const std::filesystem::path& file)
{
    for (const std::filesystem::path& part : file.parent_path())
    {
        const std::string folder = ToLowerAscii(PathToUtf8(part));
        for (const std::string_view end : {".framework", ".bundle", ".dsym", ".app", ".plugin"})
        {
            if (folder.ends_with(end))
                return true;
        }
    }
    return false;
}

// True for a file of no asset type that an export keeps loose: a shared library, which the system's loader opens by its
// path, and a license or notice by its name or its folder, which people read beside the game. ASCII letter case is
// ignored.
bool StaysLooseByName(const std::filesystem::path& file)
{
    const std::string name = ToLowerAscii(PathToUtf8(file.filename()));
    if (IsSharedLibraryFileName(name))
        return true;
    for (const std::string_view word : {"license", "licence", "copying", "notice", "ofl"})
    {
        if (StartsWithWord(name, word))
            return true;
    }
    const std::string stem = ToLowerAscii(PathToUtf8(file.stem()));
    for (const std::string_view end : {"license", "licenses", "licence", "notice", "notices"})
    {
        if (stem.ends_with(end))
            return true;
    }
    return IsInsideLicenseFolder(file);
}

// True for a manifest entry that an export keeps loose whatever its type's row says.
bool StaysLoose(const AssetManifestEntry& entry)
{
    return IsInsideBundle(entry.outputPath) ||
           (entry.type == AssetType::Unknown && StaysLooseByName(entry.outputPath));
}

constexpr std::string_view kHeightmapPastOneRead =
    "Cook the terrain as a sculpted terrain, which the game reads one page at a time, or use a smaller heightmap (one "
    "of 16,385 x 16,385 samples at 16 bits fits), then export again.";
constexpr std::string_view kDataFilePastOneRead =
    "Split it into smaller files, or set Ship in builds to never on it or on its folder to keep it out of the export, "
    "then export again.";

// A game reads a raw heightmap or a data file whole, in one read. False with `error` for a larger file: it names the
// file as `what` and ends with `remedy`. A file it cannot measure passes here, and AddStagedFile names it.
bool FitsOneRead(const std::filesystem::path& file, std::string_view what, std::string_view remedy, std::string& error)
{
    std::error_code ec;
    std::filesystem::path extendedFile;
    const std::uintmax_t bytes = std::filesystem::file_size(FileSystem::SystemPathOf(file, extendedFile), ec);
    if (ec || bytes <= FileSystem::ContentArchiveWriter::kMaxWholeReadBytes)
        return true;
    error = "The " + std::string(what) + " '" + PathToUtf8(file) + "' holds " + std::to_string(bytes) +
            " bytes, more than the " + std::to_string(FileSystem::ContentArchiveWriter::kMaxWholeReadBytes) +
            " bytes that a game reads in one read. " + std::string(remedy);
    return false;
}

// Adds each manifest entry of a Packed type but a file that stays loose by its name and a texture source that its
// payload replaced (AddCookedTextures adds the payload).
bool AddPackedEntries(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                      const FlatSet<std::filesystem::path>& replacedTextureSources, StagedPack& pack,
                      std::string& error)
{
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        if (!IsPackedType(entry.type) || StaysLoose(entry))
            continue;
        const std::filesystem::path file = (contentRoot / entry.outputPath).lexically_normal();
        if (replacedTextureSources.Contains(file))
            continue;
        if (entry.type == AssetType::TerrainHeightmap &&
            !FitsOneRead(file, "raw heightmap", kHeightmapPastOneRead, error))
            return false;
        if (entry.type == AssetType::Unknown && !FitsOneRead(file, "data file", kDataFilePastOneRead, error))
            return false;
        if (!AddStagedFile(contentRoot, file, pack, error, StorageOf(entry.type)))
            return false;
        if (entry.type != AssetType::Unknown)
            continue;
        if (pack.DataFiles++ == 0)
            pack.FirstDataFile = entry.outputPath;
    }
    return true;
}

// Removes each packed file, then each folder under `contentRoot` that the removals leave empty.
bool RemovePackedFiles(const std::filesystem::path& contentRoot, const std::vector<std::filesystem::path>& files,
                       std::string& error)
{
    std::error_code ec;
    for (const std::filesystem::path& file : files)
    {
        std::filesystem::path extendedFile;
        if (!std::filesystem::remove(FileSystem::SystemPathOf(file, extendedFile), ec) && ec)
        {
            error = RemovalRefusal("packed file", file, ec);
            return false;
        }
    }
    for (const std::filesystem::path& file : files)
    {
        for (std::filesystem::path folder = file.parent_path(); !RelativePathUnderRoot(folder, contentRoot).empty();
             folder = folder.parent_path())
        {
            std::filesystem::path extendedFolder;
            const std::filesystem::path& systemFolder = FileSystem::SystemPathOf(folder, extendedFolder);
            if (!std::filesystem::is_directory(systemFolder, ec) || !std::filesystem::is_empty(systemFolder, ec))
                break;
            if (!std::filesystem::remove(systemFolder, ec))
            {
                error = RemovalRefusal("staged folder", folder, ec);
                return false;
            }
        }
    }
    return true;
}

} // namespace

std::span<const StagedAssetPlacement> StagedAssetPlacements()
{
    return kStagedAssetPlacements;
}

bool PackStagedContent(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                       const std::vector<std::filesystem::path>& replacedTextureSources,
                       const std::vector<std::filesystem::path>& lodCaches, std::string& error)
{
    FlatSet<std::filesystem::path> replaced;
    for (const std::filesystem::path& source : replacedTextureSources)
        replaced.Insert(source.lexically_normal());
    const std::filesystem::path cacheEntry = PathFromUtf8(Rendering::kShaderCacheEntryPrefix);
    const std::filesystem::path cacheFolder = contentRoot / cacheEntry;
    std::error_code ec;
    std::filesystem::path extendedCacheFolder;
    const bool hasCache = std::filesystem::is_directory(FileSystem::SystemPathOf(cacheFolder, extendedCacheFolder), ec);
    StagedPack pack;
    if (hasCache && !Rendering::AddShaderCacheToArchive(cacheFolder, PathToUtf8(cacheEntry), pack.Writer, error))
        return false;
    for (const std::filesystem::path& lodCache : lodCaches)
        if (!AddStagedFile(contentRoot, lodCache, pack, error))
            return false;
    // The engine's shader folder, as CopyEngineShaders stages it.
    const std::filesystem::path engineShaders = contentRoot / "Assets" / "Shaders";
    std::vector<std::filesystem::path> stamps;
    if (!AddCookedTextures(contentRoot, pack, error) || !AddCookedTerrain(contentRoot, pack, error) ||
        !AddFilesReadByPlace(contentRoot, manifest, replaced, pack, error) ||
        !AddShaderFiles(contentRoot, engineShaders, cacheFolder, manifest, replaced, pack, stamps, error) ||
        !AddPackedEntries(contentRoot, manifest, replaced, pack, error))
        return false;
    // The stage stamp is removed with the packed files; the folders that the removals empty go with them, and then
    // each empty folder of the engine's shader folder.
    pack.LooseFiles.insert(pack.LooseFiles.end(), stamps.begin(), stamps.end());
    if (!hasCache && pack.LooseFiles.size() == stamps.size())
        return RemovePackedFiles(contentRoot, stamps, error) && RemoveEmptyFolders(engineShaders, error);
    if (!pack.Writer.Write(contentRoot / FileSystem::kContentArchiveFileName, error))
        return false;
    // The writer reads the loose files while it writes, so they are removed only after the write. The cache folder
    // goes whole.
    if (hasCache && !RemoveStagedFolder(cacheFolder, error))
        return false;
    if (!RemovePackedFiles(contentRoot, pack.LooseFiles, error) || !RemoveEmptyFolders(engineShaders, error))
        return false;
    if (pack.DataFiles > 0)
        Logger::Log::Info("Export: packed {} file(s) of no asset type into {}, such as '{}'. An exported game "
                          "reads them only through the engine: ReadFileTextShared, ReadFileBytesShared and "
                          "ListContentOrDiskFolder in C++, and GameContent.ReadFile and GameContent.ListFolder in C#. "
                          "std::ifstream, directory_iterator, File.ReadAllBytes and Directory.GetFiles do not find them.",
                          pack.DataFiles, FileSystem::kContentArchiveFileName, PathToUtf8(pack.FirstDataFile));
    return true;
}

} // namespace GameEngine
