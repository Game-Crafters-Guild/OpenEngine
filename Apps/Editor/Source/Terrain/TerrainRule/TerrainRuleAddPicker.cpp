#include "Terrain/TerrainRule/TerrainRuleAddPicker.h"

#include "Components/Terrain/TerrainModifierEffects.h"
#include "ECS/World.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorComponent/InspectorComponentSection.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Panels/ConfirmActionModal.h"
#include "Terrain/TerrainRule/TerrainRuleEdit.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRulePresets.h"
#include "Types/StringUtils.h"
#include "UI/Controls/InspectorPickerButton.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <any>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
namespace
{

using Components::TerrainSurfaceRulesEffect;

// The popup is wider than the button: a row's group and description run to 110 characters, and
// the dialog clips a row it cannot fit.
constexpr float kAddRulePickerPopupWidthPx = 680.0f;

// Adds `rule` at the bottom, the place a rule takes when it is added, as one undo step. The rule
// opens, so the author edits it without a third click.
void AppendRule(const RuleEditTarget& target, const std::string& undoName, const Components::TerrainSurfaceRule& rule)
{
    ECS::World* world = LiveWorld(target);
    const auto* effect = world ? world->GetComponent<TerrainSurfaceRulesEffect>(target.Entity) : nullptr;
    if (!effect || effect->RuleCount >= Components::kMaxTerrainSurfaceRules)
        return;
    const uint32 added = effect->RuleCount;
    EditRules(target, undoName, [&rule](TerrainSurfaceRulesEffect& edited) {
        edited.Rules[edited.RuleCount] = rule;
        ++edited.RuleCount;
    });
    InspectorUI::SetSectionExpanded(RuleSectionKey(target.Entity, added), true);
    RequestRebuild(target);
}

void ReplaceWithRuleSet(const RuleEditTarget& target, size_t presetIndex,
                        const TerrainECS::TerrainHeightRangeMeters& range)
{
    const auto presets = TerrainECS::TerrainSurfaceRulePresets();
    if (presetIndex >= presets.size())
        return;
    const TerrainECS::TerrainSurfaceRulePreset& preset = presets[presetIndex];
    EditRules(target, "Start from " + std::string(preset.Name) + " rules",
              [&preset, &range](TerrainSurfaceRulesEffect& effect) { ApplyTerrainRulePreset(effect, preset, range); });
    RequestRebuild(target);
}

// Takes the answered question off `host` on the next UI drain, after its button handler returns.
void RemoveQuestionLater(UIElement& host, ConfirmActionModal* question)
{
    UIElement* hostPtr = &host;
    host.PostSafeAction([hostPtr, question] { hostPtr->RemoveChild(question); });
}

// What the rule set replaces, and that Undo puts it back. `onlyRuleName` names a block's one rule.
std::string ReplaceQuestionText(uint32 ruleCount, const std::string& onlyRuleName,
                                const TerrainECS::TerrainSurfaceRulePreset& preset,
                                const TerrainECS::TerrainHeightRangeMeters& range)
{
    const uint32 setRuleCount = preset.Make(range.Min, range.Max).RuleCount;
    const std::string replacedBy =
        " replaced by the " + FormatCount(setRuleCount, "rule", "rules") + " of " + std::string(preset.Name) + ".\n";
    if (ruleCount != 1)
        return "Your " + FormatCount(ruleCount, "rule", "rules") + " are" + replacedBy + "Undo puts them back.";
    const std::string yourRule = onlyRuleName.empty() ? "Your rule is" : "Your rule, " + onlyRuleName + ", is";
    return yourRule + replacedBy + "Undo puts it back.";
}

// The question before a rule set replaces rules the author has. Either answer removes it from `host`.
void AskBeforeReplacing(const RuleEditTarget& target, size_t presetIndex, uint32 ruleCount,
                        const TerrainRuleAddBlock& block, UIElement& host)
{
    const auto presets = TerrainECS::TerrainSurfaceRulePresets();
    if (presetIndex >= presets.size())
        return;
    const TerrainECS::TerrainSurfaceRulePreset& preset = presets[presetIndex];
    ConfirmActionModal* question = InspectorUI::AddControl(&host, std::make_unique<ConfirmActionModal>());
    UIElement* hostPtr = &host;
    const TerrainECS::TerrainHeightRangeMeters range = block.HeightRangeMeters;
    question->SetOnConfirm([target, presetIndex, range, hostPtr, question] {
        ReplaceWithRuleSet(target, presetIndex, range);
        RemoveQuestionLater(*hostPtr, question);
    });
    question->SetOnCancel([hostPtr, question] { RemoveQuestionLater(*hostPtr, question); });

    const std::string onlyRuleName = block.RuleCount == 1 ? block.OnlyRuleName : std::string();
    question->Show("Replace rules with " + std::string(preset.Name) + "?",
                   ReplaceQuestionText(ruleCount, onlyRuleName, preset, range), "Replace Rules");
}

SearchDialogFilterOption GroupFilter(std::string_view group)
{
    return {std::string(group), std::string(group), "category:" + std::string(group) + "\n"};
}

std::vector<SearchDialogFilterOption> AddRuleFilterOptions()
{
    return {{"all", "All", ""}, GroupFilter(kTerrainRuleAddOneRuleGroup),
            GroupFilter(kTerrainRuleStartFromRuleSetGroup)};
}

void PickAddRuleChoice(const RuleEditTarget& target, const TerrainRuleAddBlock& block, const SearchResultItem& item,
                       UIElement& root)
{
    if (const auto* choice = std::any_cast<TerrainRuleAddChoice>(&item.UserData))
        ApplyTerrainRuleAddChoice(target, *choice, block, root);
}

} // namespace

void ApplyTerrainRulePreset(TerrainSurfaceRulesEffect& effect, const TerrainECS::TerrainSurfaceRulePreset& preset,
                            const TerrainECS::TerrainHeightRangeMeters& heightRangeMeters)
{
    const TerrainSurfaceRulesEffect rows = preset.Make(heightRangeMeters.Min, heightRangeMeters.Max);
    effect.RuleCount = rows.RuleCount;
    std::copy(std::begin(rows.Rules), std::end(rows.Rules), std::begin(effect.Rules));
    effect.ProvisionedDefaults = false;
}

void ApplyTerrainRuleAddChoice(const RuleEditTarget& target, const TerrainRuleAddChoice& choice,
                               const TerrainRuleAddBlock& block, UIElement& modalHost)
{
    switch (choice.What)
    {
    case TerrainRuleAddChoice::Kind::EmptyRule:
        AppendRule(target, "Add Surface Rule", Components::TerrainSurfaceRule{});
        return;
    case TerrainRuleAddChoice::Kind::ReadyMadeRule:
    {
        const auto templates = TerrainECS::TerrainSurfaceRuleTemplates();
        if (choice.Index < templates.size())
            AppendRule(target, "Add " + std::string(templates[choice.Index].Name), templates[choice.Index].Make());
        return;
    }
    case TerrainRuleAddChoice::Kind::RuleSet:
    {
        ECS::World* world = LiveWorld(target);
        const auto* effect = world ? world->GetComponent<TerrainSurfaceRulesEffect>(target.Entity) : nullptr;
        if (!effect)
            return;
        if (effect->RuleCount == 0)
            ReplaceWithRuleSet(target, choice.Index, block.HeightRangeMeters);
        else
            AskBeforeReplacing(target, choice.Index, effect->RuleCount, block, modalHost);
        return;
    }
    }
}

void AddTerrainRuleAddButton(const InspectorContext& ctx, const TerrainRuleAddBlock& block)
{
    const bool rulesFull = block.RuleCount >= Components::kMaxTerrainSurfaceRules;
    const RuleEditTarget target = MakeEditTarget(ctx);
    auto* button = InspectorUI::AddControl(
        ctx.Parent,
        std::make_unique<EditorUI::InspectorPickerButton>(
            "Add Rule",
            rulesFull ? "Start from a rule set. This effect holds the most rules it can."
                      : "Add one rule, or start from a rule set.",
            [block] {
                return std::make_shared<TerrainRuleAddSearchProvider>(block.Domain, block.RuleCount,
                                                                      block.EmptyRuleMaterial);
            },
            [target, block](const SearchResultItem& item, UIElement& root) {
                PickAddRuleChoice(target, block, item, root);
            }));
    if (!button)
        return;
    button->SetPopupWidth(kAddRulePickerPopupWidthPx);
    button->SetFilterOptions(AddRuleFilterOptions());
}

} // namespace GameEngine
