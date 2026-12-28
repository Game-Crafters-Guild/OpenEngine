#include "Inspectors/Particles/ParticleTargetSection.h"

#include "Components/Rendering/Particles.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorComponent/InspectorComponentSection.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/Particles/ParticleStack/ParticleStackReference.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "UI/Controls/Foldout.h"

#include <string>

namespace GameEngine::ParticleInspectors
{
namespace
{
using Components::ParticleEmitter3D;

void AssignTarget(const InspectorContext& context, uint32 slot, ECS::EntityHandle entity)
{
    InspectorDrag::CommitComponentsWithUndo<ParticleEmitter3D>(
        context.World, context.Entity, InspectorDrag::GetAdditionalEntities(context), context.ChangeNotifications,
        context.Undo, "Change Particle Target",
        [slot, entity](ParticleEmitter3D& emitter)
        { emitter.Targets[slot].Entity = entity; });
}

// The target slots that the running stack names and that have no entity to follow; 0 while no stack is loaded.
uint32 MissingTargets(ECS::World& world, const ParticleEmitter3D& emitter, const AssetManager* assets)
{
    const auto stack = assets ? FindRunningStack(*assets, emitter.Stack.ToGuid()) : nullptr;
    return stack ? Particles::MissingParticleTargets(world, emitter, *stack) : 0u;
}

// Says above the slots what a slot with nothing to follow means for the effect.
void AddMissingTargetsCard(UIElement* parent, uint32 missing)
{
    std::string slots;
    for (uint32 slot = 0; slot < Components::ParticleMaxTargets; ++slot)
        if ((missing >> slot & 1u) != 0)
            slots += (slots.empty() ? "Target " : ", Target ") + std::to_string(slot + 1);
    if (!slots.empty())
        InspectorUI::AddInfoCard(parent, "The stack follows an entity that is not there: " + slots +
                                             ". The processors anchored to it do nothing, and the distance to it "
                                             "counts as far away. Assign an entity below, or switch the assigned one "
                                             "on.");
}

// Rebuilds the inspector when the card would read differently: an edit of the stack asset, and an entity that goes or
// is switched off, do not touch this emitter.
void RefreshWhenMissingTargetsChange(const InspectorContext& context, const AssetManager* assets, uint32 built)
{
    if (!context.SimulationRefreshCallbacks || !context.RequestInspectorRefresh)
        return;
    context.SimulationRefreshCallbacks->push_back(
        [world = context.World, entity = context.Entity, assets, built, refresh = context.RequestInspectorRefresh,
         requested = false]() mutable
        {
            const auto* current = world->GetComponent<ParticleEmitter3D>(entity);
            if (requested || !current || MissingTargets(*world, *current, assets) == built)
                return;
            requested = true;
            refresh();
        });
}
} // namespace

void AddTargetSection(const InspectorContext& context, const AssetManager* assets)
{
    const auto* emitter = context.World->GetComponent<ParticleEmitter3D>(context.Entity);
    if (!emitter)
        return;
    auto* content =
        InspectorUI::AddComponentSection(context.Parent, "ParticleEmitter/Targets", "Targets")->GetContentContainer();
    const uint32 missing = MissingTargets(*context.World, *emitter, assets);
    AddMissingTargetsCard(content, missing);
    for (uint32 slot = 0; slot < Components::ParticleMaxTargets; ++slot)
        InspectorUI::AddEntityFieldRow(
            content, "Target " + std::to_string(slot + 1), emitter->Targets[slot].Entity, context.World,
            [context, slot](ECS::EntityHandle entity)
            { AssignTarget(context, slot, entity); }, {},
            "The entity that processors anchored to this slot pull toward, turn around or end at, and that curves "
            "measure a distance to");
    RefreshWhenMissingTargetsChange(context, assets, missing);
}

} // namespace GameEngine::ParticleInspectors
