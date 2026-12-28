#pragma once

// A save writes some references into a component, and that is no undo step: the material library, the height layer and
// the scene of a terrain, and the baked data of a navigation surface. An undo step stores whole components, so each
// kind of step calls TakeSavedReferences before it writes or removes one: a reference that the step did not change then
// keeps the value of the last save. The running editor also writes its handles there (TakeRuntimeState), and these keep
// the value that they have now.

#include "ECS/ECS.h" // ComponentTypeId, EntityHandle

#include <cstdint>
#include <span>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{

/// Writes the references that a save made in the component `typeId` of `entity` into the bytes that an undo step has of
/// the component: `left`, the side that the world is at now, and `entered`, the side that the replay writes next. A
/// reference with another value in `left` than in `entered` stays in `entered`, because the step changed it. A side
/// without the component is empty. Both also get the runtime state of the component. Does nothing for a component
/// without either and for one that `entity` does not have now.
void TakeSavedReferences(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                         std::span<std::uint8_t> left, std::span<std::uint8_t> entered);

/// TakeSavedReferences for each component in `left` and `entered`, the two world snapshots (World::SerializeWorld) of a
/// step that writes the whole world.
void TakeSavedReferencesOfWorld(const ECS::World& world, std::span<std::uint8_t> left, std::span<std::uint8_t> entered);

} // namespace GameEngine::Editor
