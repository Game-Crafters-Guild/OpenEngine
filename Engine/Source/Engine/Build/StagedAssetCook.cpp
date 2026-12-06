#include "Engine/Build/StagedAssetCook.h"

#include "Assets/ParserRegistry.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/SceneExportStrip.h"
#include "Engine/Build/TexturePackageCook.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/FileSystem.h"
#include "Rendering/ShaderCache/ShaderCacheArchive.h"
#include "Types/PathUtils.h"

#include <cstdint>
#include <system_error>

namespace GameEngine
{
bool CookStagedContent(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                       const AssetRegistry& registry, const ParserRegistry& parsers,
                       TextureCookWorkers* textureWorkers,
                       JobSystem::WorkStealingThreadPool* manifestParsePool,
                       const std::function<bool()>& cancelRequested, TexturePackageCookStats& textureStats,
                       std::string& error)
{
    if (!StripEditorOnlyComponentsFromStagedScenes(contentRoot, manifest, cancelRequested, error))
        return false;
    if (!StagePackagedTextureCooks(contentRoot, manifest, registry, textureWorkers,
                                   manifestParsePool, cancelRequested, textureStats, error))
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
            error = entry.outputPath.generic_string() + ": " + reason;
            return false;
        }
    }
    return true;
}

namespace
{

std::string RemovalRefusal(const std::filesystem::path& path, const std::error_code& ec)
{
    return "Could not remove the packed file '" + PathToUtf8(path) + "': " + FileSystem::SystemReason(ec) +
           ". Make the export folder writable, then export again.";
}

// Adds each LOD cache at its path under `contentRoot`, whole.
bool AddLodCaches(const std::filesystem::path& contentRoot,
                  const std::vector<std::filesystem::path>& lodCaches,
                  FileSystem::ContentArchiveWriter& writer,
                  std::string& error)
{
    for (const std::filesystem::path& file : lodCaches)
    {
        const std::filesystem::path entry = RelativePathUnderRoot(file, contentRoot);
        std::error_code ec;
        std::filesystem::path extendedFile;
        const std::uintmax_t bytes = std::filesystem::file_size(FileSystem::SystemPathOf(file, extendedFile), ec);
        if (entry.empty() || ec)
        {
            error = "Could not pack the LOD cache '" + PathToUtf8(file) + "': " +
                    (ec ? FileSystem::SystemReason(ec) : std::string("it is not under the content folder")) + ". Export again.";
            return false;
        }
        writer.AddFromSource(PathToUtf8(entry), file, {{0, bytes}});
    }
    return true;
}

// Removes each LOD cache, then each folder that held one when it is left empty.
bool RemoveLodCaches(const std::vector<std::filesystem::path>& lodCaches, std::string& error)
{
    std::error_code ec;
    for (const std::filesystem::path& file : lodCaches)
    {
        std::filesystem::path extendedFile;
        if (!std::filesystem::remove(FileSystem::SystemPathOf(file, extendedFile), ec) && ec)
        {
            error = RemovalRefusal(file, ec);
            return false;
        }
    }
    for (const std::filesystem::path& file : lodCaches)
    {
        const std::filesystem::path folder = file.parent_path();
        std::filesystem::path extendedFolder;
        const std::filesystem::path& systemFolder = FileSystem::SystemPathOf(folder, extendedFolder);
        if (std::filesystem::is_directory(systemFolder, ec) && std::filesystem::is_empty(systemFolder, ec) &&
            !std::filesystem::remove(systemFolder, ec))
        {
            error = RemovalRefusal(folder, ec);
            return false;
        }
    }
    return true;
}

} // namespace

bool PackStagedContent(const std::filesystem::path& contentRoot,
                       const std::vector<std::filesystem::path>& lodCaches,
                       std::string& error)
{
    const std::filesystem::path shaderFolderEntry = PathFromUtf8(Rendering::kShaderCacheEntryPrefix);
    const std::filesystem::path shaderFolder = contentRoot / shaderFolderEntry;
    std::error_code ec;
    std::filesystem::path extendedShaderFolder;
    const bool hasShaders =
        std::filesystem::is_directory(FileSystem::SystemPathOf(shaderFolder, extendedShaderFolder), ec);
    if (!hasShaders && lodCaches.empty())
        return true;
    FileSystem::ContentArchiveWriter writer;
    if (hasShaders && !Rendering::AddShaderCacheToArchive(shaderFolder, PathToUtf8(shaderFolderEntry), writer, error))
        return false;
    if (!AddLodCaches(contentRoot, lodCaches, writer, error) ||
        !writer.Write(contentRoot / FileSystem::kContentArchiveFileName, error))
        return false;
    // The writer reads the loose files while it writes, so they are removed only after the write.
    if (hasShaders)
    {
        std::filesystem::remove_all(FileSystem::ExtendedLengthPath(shaderFolder), ec);
        if (ec)
        {
            error = RemovalRefusal(shaderFolder, ec);
            return false;
        }
    }
    return RemoveLodCaches(lodCaches, error);
}

} // namespace GameEngine
