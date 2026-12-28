#pragma once

#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"

#include "ECS/Entity.h"

namespace GameEngine::PhysicsECS
{
struct PhysicsWorldSettingsUpsertResult
{
    ECS::EntityHandle entity{};
    int foundCount = 0;
    bool created = false;
    bool updated = false;
};

// Ensures the world has exactly-one-authoritative settings component (singleton-style).
//
// Behavior:
// - If 1+ components exist: updates the one that the Hierarchy lists first (Components::OneOfMany) and returns it.
//   PhysicsWorldBootstrapSystem reads the same one. The others stay as they are.
// - If none exist: creates an entity and adds the component (when createIfMissing=true).
PhysicsWorldSettingsUpsertResult UpsertPhysicsWorldSettingsComponent(
    ECS::World& world,
    const Physics::PhysicsWorldSettings& settings,
    bool createIfMissing = true);

} // namespace GameEngine::PhysicsECS

