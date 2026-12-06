#include "Terrain/TerrainRule/TerrainRuleAddSearchProvider.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainSurfaceRules.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRulePresets.h"
#include "UI/PickerQueryFilter.h"

#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{

SearchResultItem MakeResult(std::string label, std::string_view lead, std::string_view description,
                            TerrainRuleAddChoice choice)
{
    SearchResultItem item;
    item.Label = std::move(label);
    item.Detail = std::string(lead);
    if (!description.empty())
        item.Detail += " \xC2\xB7 " + std::string(description); // U+00B7 MIDDLE DOT
    item.UserData = choice;
    return item;
}

} // namespace

TerrainRuleAddSearchProvider::TerrainRuleAddSearchProvider(Components::TerrainDomain domain, uint32 ruleCount,
                                                           std::string emptyRuleMaterial)
    : m_Domain(domain), m_RuleCount(ruleCount), m_EmptyRuleMaterial(std::move(emptyRuleMaterial))
{
}

void TerrainRuleAddSearchProvider::BeginSearch(const std::string& query, ResultSink sink)
{
    const PickerQueryFilter filter = PickerQueryFilter::Parse(query);
    const std::string oneRule(kTerrainRuleAddOneRuleGroup);
    const std::string ruleSet(kTerrainRuleStartFromRuleSetGroup);
    const bool rulesFull = m_RuleCount >= Components::kMaxTerrainSurfaceRules;
    std::vector<SearchResultItem> results;

    if (!rulesFull && filter.Matches("Empty rule", oneRule))
        results.push_back(MakeResult("Empty rule", oneRule,
                                     m_EmptyRuleMaterial + " everywhere until you give it a condition",
                                     {TerrainRuleAddChoice::Kind::EmptyRule, 0}));

    const auto templates = TerrainECS::TerrainSurfaceRuleTemplates();
    const bool planet = m_Domain == Components::TerrainDomain::Spherical;
    for (size_t i = 0; i < templates.size() && !rulesFull; ++i)
    {
        const std::string name(templates[i].Name);
        if ((templates[i].PlanetOnly && !planet) || !filter.Matches(name, oneRule))
            continue;
        results.push_back(MakeResult(name, oneRule, templates[i].Description,
                                     {TerrainRuleAddChoice::Kind::ReadyMadeRule, i}));
    }

    const std::string_view ruleSetLead =
        m_RuleCount > 0 ? kTerrainRuleReplacesAllRules : kTerrainRuleStartFromRuleSetGroup;
    const auto presets = TerrainECS::TerrainSurfaceRulePresets();
    for (size_t i = 0; i < presets.size(); ++i)
    {
        const std::string name(presets[i].Name);
        if (presets[i].Domain != m_Domain || !filter.Matches(name, ruleSet))
            continue;
        results.push_back(
            MakeResult(name, ruleSetLead, presets[i].Description, {TerrainRuleAddChoice::Kind::RuleSet, i}));
    }

    for (size_t i = 0; i < results.size(); ++i)
        results[i].Id = static_cast<SearchItemId>(i + 1);
    sink(std::move(results), true);
}

} // namespace GameEngine
