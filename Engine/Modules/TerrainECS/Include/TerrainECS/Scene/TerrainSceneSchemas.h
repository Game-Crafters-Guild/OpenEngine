#pragma once

#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <string>
#include <string_view>

namespace GameEngine::Scene
{

// Ensures TerrainECS scene component schemas are registered even when static
// schema auto-registration is stripped from a linked static library.
void EnsureTerrainSceneSchemasRegistered();

/// The scene field that names a terrain's base heightmap asset. TerrainService reads that
/// asset's source file by path, so an export ships the source of every asset this field names.
inline constexpr std::string_view kTerrainHeightmapSceneField = "Terrain.terrainAsset";

/// True when `locator` names `field`: alone, after an entity section ('.') or after the address of a prefab
/// override ('/'). `locator` is the left side of a scene line or the FieldLocator of a dependency edge.
inline bool LocatesSceneField(std::string_view locator, std::string_view field)
{
    if (!EndsWithIgnoreCase(locator, field))
        return false;
    locator.remove_suffix(field.size());
    return locator.empty() || locator.back() == '.' || locator.back() == '/';
}

/// The extension of the terrain file that the scene field `locator` (LocatesSceneField) names: ".gepage" for the
/// height layer of a planet, ".tzone" for the texels of a zone. Empty for another field.
std::string_view TerrainFileExtensionOfSceneField(std::string_view locator);

/// Why a scene load refused a surface rule condition's kind number. The load report and the
/// Inspector's row show the same text. Indices are zero-based; the text counts from 1.
/// The text gives one fix, the Inspector's Measures pick: Height (meters) for kind 3.
std::string RefusedRuleConditionKindMessage(uint32 ruleIndex, uint32 conditionIndex, uint32 refusedKind);

} // namespace GameEngine::Scene
