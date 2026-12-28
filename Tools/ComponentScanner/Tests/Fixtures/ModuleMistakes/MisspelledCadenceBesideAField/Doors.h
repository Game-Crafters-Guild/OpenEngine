#pragma once
#include <GameSDK/System.h>

struct Drum
{
    float cadence = 2.0f;
};
struct Doors : ECS::EntitySystem<Doors>
{
    static constexpr ECS::SystemCadence cadence = ECS::SystemCadence::Simulation;
    void ForEach(Door& door, float dt) {}
};
