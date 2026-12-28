#pragma once
#include <GameSDK/System.h>

#include "Components/Transform.h"
#include "Spinner.h"

// A per-entity system that runs once per fixed step, so each Spinner has the same angle in the same step at any frame rate.
struct SpinnerSystem : ECS::EntitySystem<SpinnerSystem>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    void ForEach(const Spinner& spinner, GameEngine::Components::Transform& transform, float fixedSeconds);
};
