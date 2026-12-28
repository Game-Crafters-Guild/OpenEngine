#pragma once

#include "InspectorRegistry.h"

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::ParticleInspectors
{

/// Adds the emitter's Targets section under `context.Parent`: an entity row for each target slot, and a card that names
/// the slots that the emitter's stack follows and that have no entity to follow. `assets` holds the stack; null shows
/// no card.
void AddTargetSection(const InspectorContext& context, const AssetManager* assets);

} // namespace GameEngine::ParticleInspectors
