#pragma once

#include "Components/Terrain/TerrainModifierEffects.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Types/Types.h"

#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace GameEngine
{

struct InspectorContext;

/// What an edit of the inspected rules block needs, copied into each of the block's callbacks:
/// pointers and two shared callbacks, never the whole InspectorContext. The world is resolved
/// again when the edit runs, because a menu, a pick or an answer to a question runs later.
struct RuleEditTarget
{
    ECS::World* World = nullptr;
    std::shared_ptr<std::function<ECS::World*()>> GetWorld;
    std::shared_ptr<std::function<Editor::EditWindowScope*()>> EditWindows; // InspectorContext::EditWindows
    ECS::EntityHandle Entity{};
    Editor::EditorChangeNotifications* Notifications = nullptr;
    Editor::UndoRedoService* Undo = nullptr;
    std::shared_ptr<std::function<void()>> Refresh;
};

RuleEditTarget MakeEditTarget(const InspectorContext& ctx);

/// The block's world when an edit runs, or null when the scene closed or the block's entity is gone.
ECS::World* LiveWorld(const RuleEditTarget& target);

/// Asks the Inspector to build the block again. Only for an edit that adds, removes, moves or
/// renames a rule: a rebuild during a drag destroys the control under the pointer.
void RequestRebuild(const RuleEditTarget& target);

/// A discrete edit of the block: one undo step, applied at once. An edited rule is the author's,
/// so the rules stop following the terrain's height range.
template <typename MutateFn>
void EditRules(const RuleEditTarget& target, const std::string& name, MutateFn&& mutate)
{
    ECS::World* world = LiveWorld(target);
    if (!world)
        return;
    InspectorDrag::CommitComponentWithUndo<Components::TerrainSurfaceRulesEffect>(
        world, target.Entity, target.Notifications, target.Undo, name,
        [mutate = std::forward<MutateFn>(mutate)](Components::TerrainSurfaceRulesEffect& effect) {
            mutate(effect);
            effect.ProvisionedDefaults = false;
        });
}

/// The key of the open state of rule `ruleIndex` of the block on `entity`. A condition's section
/// adds "/Condition<n>" to it.
std::string RuleSectionKey(ECS::EntityHandle entity, uint32 ruleIndex);

/// Moves rule `source` to just before rule `destinationRule`, or just after it with `after`, as one
/// undo step. The rule's open state, and that of its conditions, moves with the rule.
void MoveRule(const RuleEditTarget& target, uint32 source, uint32 destinationRule, bool after);

} // namespace GameEngine
