#pragma once

#include "ECS/ECS.h"
#include "TerrainECS/ModifierStack/TerrainModifierStack.h"
#include "Types/Types.h"

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::TerrainECS
{

// The bake order of the terrain modifiers. The bake's gather and the modifier stack query
// (CollectTerrainModifierStack) both sort through these, so the two agree on every tie.

// The bake order key of the modifier on `entity` with `priority`.
TerrainBakeOrderKey MakeTerrainBakeOrderKey(const ECS::World& world, ECS::EntityHandle entity, float32 priority);

// True when `a` applies before `b`. Lower Priority first. Of two equal priorities, a tagged entity first, then
// the lower tag hash, then the lower entity id. The order is the same in every bake and every process that loads
// the same scene, and an added or removed component never changes it.
bool BakesBefore(const TerrainBakeOrderKey& a, const TerrainBakeOrderKey& b);

} // namespace GameEngine::TerrainECS
