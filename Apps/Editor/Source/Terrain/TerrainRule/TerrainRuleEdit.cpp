#include "Terrain/TerrainRule/TerrainRuleEdit.h"

#include "ECS/World.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorComponent/InspectorComponentSection.h"

#include <algorithm>

namespace GameEngine
{
namespace
{

using Components::TerrainSurfaceRulesEffect;

// The key of the block's rule sections without the rule's place.
std::string RuleSectionKeyPrefix(ECS::EntityHandle entity)
{
    return "TerrainSurfaceRules/" + entity.ToString() + "/Rule";
}

// The place rule `source` takes when it lands before rule `target`, or after it with `after`, in
// the order with `source` taken out.
uint32 MovedRulePlace(uint32 source, uint32 target, bool after)
{
    const uint32 place = after ? target + 1 : target;
    return place > source ? place - 1 : place;
}

void MoveRuleTo(TerrainSurfaceRulesEffect& effect, uint32 source, uint32 place)
{
    Components::TerrainSurfaceRule* rules = effect.Rules;
    if (place > source)
        std::rotate(rules + source, rules + source + 1, rules + place + 1);
    else
        std::rotate(rules + place, rules + source, rules + source + 1);
}

void MoveRuleOpenStates(ECS::EntityHandle entity, uint32 source, uint32 place)
{
    const std::string rulePrefix = RuleSectionKeyPrefix(entity);
    InspectorUI::MoveSectionExpandedState(rulePrefix, "", source, place, false);
    for (uint32 c = 0; c < Components::kMaxTerrainRuleConditions; ++c)
        InspectorUI::MoveSectionExpandedState(rulePrefix, "/Condition" + std::to_string(c), source, place, true);
}

} // namespace

RuleEditTarget MakeEditTarget(const InspectorContext& ctx)
{
    RuleEditTarget target;
    target.World = ctx.World;
    target.GetWorld = std::make_shared<std::function<ECS::World*()>>(ctx.GetWorld);
    target.EditWindows = std::make_shared<std::function<Editor::EditWindowScope*()>>(ctx.EditWindows);
    target.Entity = ctx.Entity;
    target.Notifications = ctx.ChangeNotifications;
    target.Undo = ctx.Undo;
    target.Refresh = std::make_shared<std::function<void()>>(ctx.RequestInspectorRefresh);
    return target;
}

ECS::World* LiveWorld(const RuleEditTarget& target)
{
    ECS::World* world = target.GetWorld && *target.GetWorld ? (*target.GetWorld)() : target.World;
    return world && target.Entity.IsValid() && world->IsValid(target.Entity) ? world : nullptr;
}

void RequestRebuild(const RuleEditTarget& target)
{
    if (target.Refresh && *target.Refresh)
        (*target.Refresh)();
}

std::string RuleSectionKey(ECS::EntityHandle entity, uint32 ruleIndex)
{
    return RuleSectionKeyPrefix(entity) + std::to_string(ruleIndex);
}

void MoveRule(const RuleEditTarget& target, uint32 source, uint32 destinationRule, bool after)
{
    ECS::World* world = LiveWorld(target);
    const auto* effect = world ? world->GetComponent<TerrainSurfaceRulesEffect>(target.Entity) : nullptr;
    if (!effect)
        return;
    const uint32 count = std::min<uint32>(effect->RuleCount, Components::kMaxTerrainSurfaceRules);
    if (source >= count || destinationRule >= count)
        return;
    const uint32 place = MovedRulePlace(source, destinationRule, after);
    if (place == source)
        return;

    EditRules(target, "Move Surface Rule",
              [source, place](TerrainSurfaceRulesEffect& edited) { MoveRuleTo(edited, source, place); });
    MoveRuleOpenStates(target.Entity, source, place);
    RequestRebuild(target);
}

} // namespace GameEngine
