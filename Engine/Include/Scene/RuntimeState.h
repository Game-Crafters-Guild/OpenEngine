#pragma once

// Some components hold state of the running engine beside the values of the user: the body of the physics world, the
// player of an animation graph, the map of a navigation surface. That state belongs to one entity at one time. Bytes of
// a component that are copied, pasted, reset or put back by an undo carry the state of another entity or of another
// time, so each of these calls TakeRuntimeState before it writes them. A component type with a new handle gets it here.

#include "ECS/ECS.h" // ComponentTypeId

#include <cstdint>
#include <span>

namespace GameEngine::Components
{
struct AiGroup;
struct Animator;
struct CharacterController;
struct MorphTargetWeights;
struct NavigationSurface;
struct PhysicsBody;
struct SplineComponent;
struct Terrain;
} // namespace GameEngine::Components

namespace GameEngine::Scene
{

/// Gives `values` the runtime state of `owner`, the component that the entity has now. A default `owner` leaves none,
/// and the systems then make it for the entity. A physics body and a character are built again from the values.
void TakeRuntimeState(Components::AiGroup& values, const Components::AiGroup& owner);
void TakeRuntimeState(Components::Animator& values, const Components::Animator& owner);
void TakeRuntimeState(Components::CharacterController& values, const Components::CharacterController& owner);
void TakeRuntimeState(Components::MorphTargetWeights& values, const Components::MorphTargetWeights& owner);
void TakeRuntimeState(Components::NavigationSurface& values, const Components::NavigationSurface& owner);
void TakeRuntimeState(Components::PhysicsBody& values, const Components::PhysicsBody& owner);
void TakeRuntimeState(Components::SplineComponent& values, const Components::SplineComponent& owner);
void TakeRuntimeState(Components::Terrain& values, const Components::Terrain& owner);

/// Whether a component of `typeId` holds runtime state.
bool HasRuntimeState(ECS::ComponentTypeId typeId);

/// The same for the bytes of two components of `typeId`, both in the layout that the type has now. An empty `owner`
/// counts as a default component. Does nothing for a type without runtime state and for bytes of another size.
void TakeRuntimeState(ECS::ComponentTypeId typeId, std::span<std::uint8_t> values, std::span<const std::uint8_t> owner);

} // namespace GameEngine::Scene
