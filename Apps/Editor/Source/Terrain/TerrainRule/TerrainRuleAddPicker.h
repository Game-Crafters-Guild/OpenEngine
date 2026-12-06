#pragma once

#include "Terrain/TerrainRule/TerrainRuleAddSearchProvider.h"
#include "TerrainECS/TerrainService.h"
#include "Types/Types.h"

#include <string>

namespace GameEngine
{

struct InspectorContext;
struct RuleEditTarget;
class UIElement;

namespace Components
{
enum class TerrainDomain : uint32;
struct TerrainSurfaceRulesEffect;
} // namespace Components

namespace TerrainECS
{
struct TerrainSurfaceRulePreset;
} // namespace TerrainECS

/// What the Add Rule picker reads from the rules block when the Inspector builds the block.
struct TerrainRuleAddBlock
{
    Components::TerrainDomain Domain{};
    TerrainECS::TerrainHeightRangeMeters HeightRangeMeters{};
    uint32 RuleCount = 0;
    /// The name the rows give material slot 0, which an empty rule paints.
    std::string EmptyRuleMaterial;
    /// The name the row gives the block's one rule ("Polar Snow"); empty unless the block holds one.
    std::string OnlyRuleName;
};

/// Replaces a rules block's rules with the preset's rules for a terrain of that height range.
/// The block's other fields stay; the rules are the author's, so ProvisionedDefaults clears.
void ApplyTerrainRulePreset(Components::TerrainSurfaceRulesEffect& effect,
                            const TerrainECS::TerrainSurfaceRulePreset& preset,
                            const TerrainECS::TerrainHeightRangeMeters& heightRangeMeters);

/// Applies one Add Rule picker result. A rule goes to the bottom, open, as one undo step. A rule set
/// replaces every rule as one undo step; when the block has rules, a question opens under
/// `modalHost` first, and nothing changes until Replace Rules is chosen.
void ApplyTerrainRuleAddChoice(const RuleEditTarget& target, const TerrainRuleAddChoice& choice,
                               const TerrainRuleAddBlock& block, UIElement& modalHost);

/// The block's one Add Rule button. A click opens the Add Rule picker under it.
void AddTerrainRuleAddButton(const InspectorContext& ctx, const TerrainRuleAddBlock& block);

} // namespace GameEngine
