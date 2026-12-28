#pragma once

#include "AssetCore/GUID.h"
#include "ECS/World.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"

namespace GameEngine::TestUtils
{
/// The file watcher reports the file of the terrain zone payload `guid`, and the next frame takes the report.
inline void ReportZoneFile(ECS::World& world, const GUID& guid)
{
    TerrainECS::TerrainService::Get().EnqueueAssetInvalidation(guid);
    TerrainECS::TerrainModifierSystem modifiers;
    modifiers.Update(world, 0.016f);
}
} // namespace GameEngine::TestUtils
