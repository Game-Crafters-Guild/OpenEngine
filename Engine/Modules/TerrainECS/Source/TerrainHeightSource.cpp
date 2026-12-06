#include "TerrainECS/TerrainHeightSource.h"

#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"

namespace GameEngine::TerrainECS
{

bool TerrainHeightIsPaged(const TerrainHeightSourceInputs& inputs)
{
    if (inputs.ModifiersPending || !inputs.GpuReadsPages)
        return false;
    return TerrainHeightHasCpuPages(inputs);
}

bool TerrainHeightHasCpuPages(const TerrainHeightSourceInputs& inputs)
{
    return inputs.PagesOnLattice && (inputs.GeneratedBase || inputs.CookedStoreOpen || inputs.DecodedHeightmapBase);
}

bool TerrainPublishesGpuPages(const TerrainPages& pages, const TerrainHandle& renderTerrain)
{
    if (renderTerrain.Generation == 0)
        return false;
    uint32 surfacePlanes = 0;
    return pages.PackedTable(renderTerrain.Index) != nullptr &&
           pages.Surface().PackedTable(renderTerrain.Index, surfacePlanes) != nullptr;
}

} // namespace GameEngine::TerrainECS
