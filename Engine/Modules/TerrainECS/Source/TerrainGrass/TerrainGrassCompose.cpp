#include "TerrainGrassCompose.h"

#include "TerrainGrass/TerrainGrassRows.h"

#include "Core/CpuProfiler.h"

#include <chrono>

namespace GameEngine::TerrainECS
{

void ComposeTerrainGrassRequest(TerrainGrassComposeRequest& request, JobSystem::WorkStealingThreadPool* jobs,
                                const std::atomic<bool>& abort)
{
    GE_CPU_PROFILE_SCOPE("Terrain.GrassCompose.Compose");
    for (TerrainGrassComposeTarget& target : request.Targets)
    {
        if (abort.load(std::memory_order_relaxed)) return;
        if (!target.Compose) continue;
        const auto start = std::chrono::steady_clock::now();
        const std::vector<ResolvedModifier>& modifiers = target.Stack->GrassModifiers;
        if (target.Entire)
            ComposeTerrainGrassField(target.Field, target.Width, target.Height, target.SizeX, target.SizeZ,
                                     target.OriginX, target.OriginZ, target.ExactX, target.ExactZ, modifiers, jobs);
        else
            ComposeTerrainGrassPatches(target.Patches,
                                       TerrainGrassLattice{target.Width, target.Height, target.SizeX, target.SizeZ,
                                                           target.OriginX, target.OriginZ, target.ExactX, target.ExactZ},
                                       modifiers, jobs);
        target.ComposeTime = std::chrono::steady_clock::now() - start;
    }
}

TerrainGrassField* FindTerrainGrassField(TerrainService& service, const TerrainGrassComposeTarget& target)
{
    if (target.Owner == TerrainGrassFieldOwner::Single)
    {
        TerrainData* data = service.GetTerrainData(target.Terrain);
        return data ? &data->GrassField : nullptr;
    }
    TiledTerrainData* tiled = service.GetTiledTerrainData(target.Tiled);
    if (!tiled) return nullptr;
    switch (target.Owner)
    {
    case TerrainGrassFieldOwner::TiledUnified: return &tiled->GrassUnifiedField;
    case TerrainGrassFieldOwner::TiledCoarse: return &tiled->GrassCoarseField;
    case TerrainGrassFieldOwner::TiledTile:
    {
        const auto tile = tiled->Tiles.find(target.Tile);
        if (tile == tiled->Tiles.end() || !tile->second || tile->second->LodState == TileLodState::Empty)
            return nullptr;
        return &tile->second->GrassField;
    }
    case TerrainGrassFieldOwner::Single: break;
    }
    return nullptr;
}

void ApplyTerrainGrassComposeTarget(TerrainGrassComposeTarget& target, TerrainGrassField& live)
{
    if (!target.Entire)
    {
        WriteTerrainGrassPatches(target.Patches, live);
        return;
    }
    TerrainGrassField& result = target.Field;
    if (live.Dirty && result.Width == live.Width && result.Height == live.Height)
        result.MarkDirty(live.DirtyMinX, live.DirtyMinZ, live.DirtyMaxX, live.DirtyMaxZ);
    // The color map may have read the live field since the request copied it.
    result.ColorChanges = std::move(live.ColorChanges);
    result.ColorReadVersion = live.ColorReadVersion;
    if (result.Version != live.Version)
        result.ColorChanges.MarkWhole();
    live = std::move(result);
}

} // namespace GameEngine::TerrainECS
