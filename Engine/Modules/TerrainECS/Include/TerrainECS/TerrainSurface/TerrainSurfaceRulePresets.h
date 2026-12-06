#pragma once

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"

#include <span>
#include <string>
#include <string_view>

namespace GameEngine::TerrainECS
{

/// A named rule set a terrain starts from. Applying one replaces a rules block's rows;
/// the rows stay the stored value, so a preset is never saved and never re-applied.
struct TerrainSurfaceRulePreset
{
    std::string_view Name;
    std::string_view Description;
    /// The terrain domain the rows are written for: their kinds read that domain's measures.
    Components::TerrainDomain Domain = Components::TerrainDomain::Planar;
    /// The rows for a terrain whose height range is [minHeightMeters, maxHeightMeters]: above
    /// the base on a flat terrain (TerrainService::GetHeightRangeMeters), about the radius on
    /// a planet (PlanetHeightRangeMeters).
    Components::TerrainSurfaceRulesEffect (*Make)(float32 minHeightMeters, float32 maxHeightMeters) = nullptr;
};

/// Every rule-set preset, planar first, in the order the inspector lists them.
std::span<const TerrainSurfaceRulePreset> TerrainSurfaceRulePresets();

/// A ready-made rule an author adds to a rules block, one rule at a time. Adding one appends its
/// rule; the rule is then the stored value, as a preset's rows are.
struct TerrainSurfaceRuleTemplate
{
    std::string_view Name;
    /// Where the rule paints, with the numbers of the rule it makes.
    std::string Description;
    /// True when the rule reads Latitude, which only a planet has.
    bool PlanetOnly = false;
    /// The rule. No ready-made rule reads the terrain's height range.
    Components::TerrainSurfaceRule (*Make)() = nullptr;
};

/// Every ready-made rule, in the order the inspector lists them.
std::span<const TerrainSurfaceRuleTemplate> TerrainSurfaceRuleTemplates();

} // namespace GameEngine::TerrainECS
