#include "Engine/Build/TerrainPageExport.h"

#include "Assets/AssetRegistry.h"
#include "Engine/Build/AssetCollector.h"
#include "Types/PathUtils.h"

#include "FileSystem/FileSystem.h"
#include "PageStreaming/Height/HeightStoreCache.h"
#include "PageStreaming/TerrainPageContainer.h"
#include "TerrainECS/RawHeightmap.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceStore.h"

namespace GameEngine
{

namespace
{

constexpr std::string_view kPageStoreExtension = ".gepage";

// Packs the surface stores of each terrain of `scene` into one container a terrain,
// <contentRoot>/Assets/Cooked/Terrain/<scene guid>-<terrain>.geterrain. The cache names a store by `cachedScene`, the
// GUID of the scene's record, which a rename in this session keeps. A Normal store's samples
// cache is a bake cache and stays behind. A terrain with a store that a running bake writes ships no
// container: the container never holds a plane that a bake is changing.
void ExportSceneSurfaceStores(const std::filesystem::path& cacheDirectory, const std::filesystem::path& contentRoot,
                              const GUID& scene, const GUID& cachedScene, TerrainPageExportResult& result)
{
    const std::vector<TerrainECS::SceneSurfaceStore> stores = TerrainECS::SceneSurfaceStores(cacheDirectory, cachedScene);
    for (std::size_t first = 0; first < stores.size();)
    {
        std::vector<PageStreaming::TerrainContainerField> fields;
        const TerrainECS::SceneSurfaceStore* writing = nullptr;
        std::size_t next = first;
        for (; next < stores.size() && stores[next].Terrain == stores[first].Terrain; ++next)
        {
            fields.push_back({stores[next].Plane, stores[next].File});
            if (stores[next].Writing && !writing)
                writing = &stores[next];
        }
        const std::string name = scene.ToString() + "-" + stores[first].Terrain + ".geterrain";
        const std::filesystem::path container = contentRoot / "Assets" / "Cooked" / "Terrain" / name;
        if (writing)
            result.Warnings.push_back("Terrain surface pages: " + name + ": the " +
                                      TerrainECS::SurfacePlaneName(writing->Plane) +
                                      " store is still being baked, so this terrain ships no surface pages. Let the "
                                      "terrain's surface bake finish in the editor, then build again.");
        else if (std::string reason = PageStreaming::WriteTerrainContainer(container, fields); !reason.empty())
            result.Warnings.push_back("Terrain surface pages: " + name + ": " + reason);
        else
            result.Containers.push_back(container);
        first = next;
    }
}

} // namespace

TerrainPageExportResult ExportTerrainPages(const std::filesystem::path& projectRoot,
                                           const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                                           const AssetRegistry& registry, JobSystem::WorkStealingThreadPool* pool,
                                           const std::atomic<bool>* cancel)
{
    TerrainPageExportResult result;
    const std::filesystem::path cacheDirectory = projectRoot / ".Cache" / "TerrainPages";
    const PageStreaming::HeightStoreCache cache(cacheDirectory);
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        if (entry.type != AssetType::TerrainHeightmap)
            continue;
        if (cancel && cancel->load())
        {
            result.Warnings.push_back("Terrain pages: the export was cancelled before " +
                                      PathToNativeUtf8(entry.sourcePath.filename()));
            continue;
        }
        const std::string name = PathToNativeUtf8(entry.sourcePath.filename());
        // The grid the terrain decodes the file on: the import settings, one of them, or a square file.
        TerrainECS::RawHeightmapLayout declared;
        TerrainECS::RawHeightmapLayout grid;
        std::string reason = TerrainECS::ResolveDeclaredRawHeightmapLayout(
            TerrainECS::ReadRawHeightmapSettings(registry, entry.sourcePath), declared);
        if (reason.empty())
            reason = TerrainECS::ResolveRawHeightmapFileLayout(entry.sourcePath, declared.Width, declared.Height, grid);
        if (!reason.empty())
        {
            result.Warnings.push_back("Terrain pages: " + name + ": " + reason);
            continue;
        }
        const PageStreaming::HeightStoreCache::Result store =
            cache.Ensure(entry.guid, entry.sourcePath, grid.Width, grid.Height, pool, nullptr, cancel);
        if (!store.Error.empty())
        {
            result.Warnings.push_back("Terrain pages: " + name + ": " + store.Error);
            continue;
        }
        const std::filesystem::path container =
            contentRoot / "Assets" / "Cooked" / "Terrain" / (entry.guid.ToString() + ".geterrain");
        const PageStreaming::TerrainContainerField field{PageStreaming::PageFieldKind::Height, store.Store};
        if (reason = PageStreaming::WriteTerrainContainer(container, {&field, 1}); !reason.empty())
        {
            result.Warnings.push_back("Terrain pages: " + name + ": " + reason);
            continue;
        }
        result.Containers.push_back(container);
    }
    // Only a running writer's temporary file is a bake in progress: the files of writers that are gone go first.
    FileSystem::RemoveOrphanedTemporaryFiles(cacheDirectory, kPageStoreExtension);
    for (const AssetManifestEntry& entry : manifest.entries)
        if (entry.type == AssetType::Scene)
            ExportSceneSurfaceStores(cacheDirectory, contentRoot, entry.guid, registry.ResolveRecordGuid(entry.guid),
                                     result);
    return result;
}

} // namespace GameEngine
