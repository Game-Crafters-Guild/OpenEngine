#include "Engine/Rendering/PackageShaderDirs.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "FileSystem/Content/ContentSources.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <iterator>

namespace GameEngine
{

std::vector<std::filesystem::path> CollectPackageShaderDirs(const AssetManager& assetManager)
{
    namespace fs = std::filesystem;
    std::vector<fs::path> dirs;
    for (const AssetSourceDesc& source : assetManager.GetRegisteredSources())
    {
        if (source.Alias == kAssetSourceAliasEditor)
            continue;
        fs::path shadersDir = (source.Root / "Shaders").lexically_normal();
        if (FileSystem::ContentOrDiskHasFolder(shadersDir))
            dirs.push_back(std::move(shadersDir));
    }
    return dirs;
}

std::vector<std::filesystem::path> CollectProjectRoots(const AssetManager& assetManager)
{
    std::vector<std::filesystem::path> roots;
    std::filesystem::path projectRoot = assetManager.GetSourceRoot(kAssetSourceAliasProject);
    if (!projectRoot.empty())
        roots.push_back(std::move(projectRoot));
    return roots;
}

std::vector<Rendering::MaterialBuildContext::AssetSourceRoot> CollectAssetSourceRoots(
    const AssetManager& assetManager)
{
    std::vector<Rendering::MaterialBuildContext::AssetSourceRoot> roots;
    for (const AssetSourceDesc& source : assetManager.GetRegisteredSources())
        roots.push_back({source.Alias, source.Root});
    return roots;
}

namespace
{

// True when the path part `part` is "Surfaces" by the default volume's letter case rule, as the disk walk's test of
// the name is. Compares in place: every letter of the name is an ASCII letter, so `| 0x20` folds only its case.
bool IsSurfacesFolder(const std::filesystem::path& part)
{
    constexpr std::string_view kSurfaces = "Surfaces";
    const auto& name = part.native();
    if (name.size() != kSurfaces.size())
        return false;
    for (std::size_t index = 0; index < kSurfaces.size(); ++index)
    {
        const auto unit = static_cast<std::uint32_t>(name[index]);
        const auto letter = static_cast<std::uint32_t>(kSurfaces[index]);
        const bool same = kDefaultVolumeLetterCase == PathLetterCase::Ignored ? (unit | 0x20u) == (letter | 0x20u)
                                                                              : unit == letter;
        if (!same)
            return false;
    }
    return true;
}

// The folders directly under `adapterShaderDir` whose Surfaces folder holds a file, from the content's sorted listing:
// a module's files are one run of it. No disk call.
std::vector<std::filesystem::path> ModuleRootsFromListing(const std::filesystem::path& adapterShaderDir,
                                                          const std::vector<std::filesystem::path>& files)
{
    namespace fs = std::filesystem;
    const fs::path normalRoot = fs::absolute(adapterShaderDir).lexically_normal();
    std::vector<fs::path> roots;
    for (const fs::path& file : files)
    {
        const fs::path relative = file.lexically_relative(normalRoot);
        auto part = relative.begin();
        if (part == relative.end())
            continue;
        const fs::path module = *part;
        if (++part == relative.end() || !IsSurfacesFolder(*part) || std::next(part) == relative.end())
            continue;
        fs::path root = (adapterShaderDir / module).lexically_normal();
        if (roots.empty() || roots.back() != root)
            roots.push_back(std::move(root));
    }
    return roots;
}

// The folders directly under `adapterShaderDir` that hold a Surfaces folder, from a walk of the disk.
std::vector<std::filesystem::path> ModuleRootsOnDisk(const std::filesystem::path& adapterShaderDir)
{
    namespace fs = std::filesystem;
    std::vector<fs::path> roots;
    std::error_code dirEc;
    if (!fs::is_directory(adapterShaderDir, dirEc))
        return roots;
    std::error_code iterEc;
    for (const auto& entry : fs::directory_iterator(adapterShaderDir, iterEc))
    {
        if (iterEc)
            break;
        std::error_code entryEc;
        if (!entry.is_directory(entryEc) || entryEc)
            continue;
        if (fs::is_directory(entry.path() / "Surfaces", entryEc) && !entryEc)
            roots.push_back(entry.path());
    }
    return roots;
}

} // namespace

void AppendStagedModuleShaderDirs(const std::filesystem::path& adapterShaderDir,
                                  std::vector<std::filesystem::path>& packageShaderDirs)
{
    namespace fs = std::filesystem;
    // The modules on disk, then each module that only the game's packed files hold. A module both give is taken
    // once, by the packed file's key rule (ASCII letter case ignored).
    std::vector<fs::path> moduleRoots = ModuleRootsOnDisk(adapterShaderDir);
    const std::size_t onDisk = moduleRoots.size();
    const std::vector<fs::path> files = FileSystem::MountedContent().ArchiveFilesUnder(adapterShaderDir);
    for (fs::path& packedRoot : ModuleRootsFromListing(adapterShaderDir, files))
    {
        const std::string name = PathToUtf8(packedRoot.filename());
        const auto onDiskEnd = moduleRoots.begin() + static_cast<std::ptrdiff_t>(onDisk);
        if (std::none_of(moduleRoots.begin(), onDiskEnd, [&name](const fs::path& root)
                         { return EqualsIgnoreCase(PathToUtf8(root.filename()), name); }))
            moduleRoots.push_back(std::move(packedRoot));
    }

    for (const fs::path& moduleRoot : moduleRoots)
    {
        bool alreadyPresent = false;
        for (const fs::path& existing : packageShaderDirs)
        {
            if (existing.lexically_normal() == moduleRoot.lexically_normal())
            {
                alreadyPresent = true;
                break;
            }
        }
        if (!alreadyPresent)
            packageShaderDirs.push_back(moduleRoot.lexically_normal());
    }
}

std::filesystem::path ResolveAdapterShaderDir(const AssetManager& assetManager)
{
    // Directory, not AnyEntry: the result is walked into as a shader root, so a
    // file named Shaders/ in the editor mount must fall through rather than be
    // handed to the composer.
    return assetManager.ResolveAssetPathPreferringSource("Shaders", kAssetSourceAliasEditor,
                                                         AssetPathKind::Directory);
}

void FillMaterialSourceRoots(const AssetManager& assetManager, Rendering::MaterialBuildContext& context)
{
    context.AdapterShaderDir = ResolveAdapterShaderDir(assetManager);
    context.IncludeDirs = {assetManager.GetAssetRoot()};
    context.ProjectRoots = CollectProjectRoots(assetManager);
    context.AssetSourceRoots = CollectAssetSourceRoots(assetManager);
    context.PackageShaderDirs = CollectPackageShaderDirs(assetManager);
    // After AdapterShaderDir: the staged module folders lie under it.
    AppendStagedModuleShaderDirs(context.AdapterShaderDir, context.PackageShaderDirs);
}

} // namespace GameEngine
