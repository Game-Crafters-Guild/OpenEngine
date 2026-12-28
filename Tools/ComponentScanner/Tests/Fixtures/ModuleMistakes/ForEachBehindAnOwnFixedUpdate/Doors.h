#pragma once
#include <GameSDK/System.h>

struct Doors : ECS::EntitySystem<Doors>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    void ForEach(Door& door, float dt) {}
    void OnFixedUpdate(ECS::World& world, float dt);
};
