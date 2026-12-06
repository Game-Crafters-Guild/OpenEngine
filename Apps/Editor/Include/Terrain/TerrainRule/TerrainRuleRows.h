#pragma once

#include "Types/Types.h"

namespace GameEngine
{

struct InspectorContext;
class TerrainMaterialLibraryAsset;

namespace Components
{
struct TerrainSurfaceRulesEffect;
} // namespace Components

namespace ECS
{
struct EntityHandle;
} // namespace ECS

// The Surface Rules effect's body: Add Rule and the rule list, one row per rule. The caller resolves
// `terrainEntity` and `library`; both can be empty (a volume in a scene with no terrain yet), and
// the rows then show the semantic channel names.
void AddTerrainSurfaceRuleRows(const InspectorContext& ctx,
                               const Components::TerrainSurfaceRulesEffect& effect,
                               ECS::EntityHandle terrainEntity,
                               TerrainMaterialLibraryAsset* library);

} // namespace GameEngine
