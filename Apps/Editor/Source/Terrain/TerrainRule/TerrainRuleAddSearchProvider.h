#pragma once

#include "Types/Types.h"
#include "UI/Controls/SearchDialog.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace GameEngine
{

namespace Components
{
enum class TerrainDomain : uint32;
} // namespace Components

/// The two groups of the Add Rule picker, for its filter.
inline constexpr std::string_view kTerrainRuleAddOneRuleGroup = "Add one rule";
inline constexpr std::string_view kTerrainRuleStartFromRuleSetGroup = "Start from a rule set";
/// The start of a rule set's Detail line when the block holds rules.
inline constexpr std::string_view kTerrainRuleReplacesAllRules = "Replaces all rules";

/// What one Add Rule picker result adds: an empty rule, a ready-made rule (an index into
/// TerrainSurfaceRuleTemplates()) or a rule set (an index into TerrainSurfaceRulePresets()).
struct TerrainRuleAddChoice
{
    enum class Kind : uint8
    {
        EmptyRule,
        ReadyMadeRule,
        RuleSet,
    };
    Kind What = Kind::EmptyRule;
    size_t Index = 0;
};

/// The Add Rule picker's results for a block of `ruleCount` rules on a terrain of `domain`: single
/// rules first (none when the block is full; Latitude rules only on a planet), then the domain's
/// rule sets. A result's UserData is a TerrainRuleAddChoice.
class TerrainRuleAddSearchProvider final : public ISearchProvider
{
  public:
    /// `emptyRuleMaterial` names the material an empty rule paints, as the rule's row will.
    TerrainRuleAddSearchProvider(Components::TerrainDomain domain, uint32 ruleCount, std::string emptyRuleMaterial);

    void BeginSearch(const std::string& query, ResultSink sink) override;
    void CancelSearch() override {}
    std::string GetPlaceholderText() const override { return "Search rules and rule sets..."; }

  private:
    Components::TerrainDomain m_Domain;
    uint32 m_RuleCount = 0;
    std::string m_EmptyRuleMaterial;
};

} // namespace GameEngine
