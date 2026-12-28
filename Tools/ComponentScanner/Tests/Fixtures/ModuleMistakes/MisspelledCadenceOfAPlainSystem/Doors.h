#pragma once
#include <GameSDK/System.h>

struct Doors : ECS::SystemBase
{
    static constexpr ECS::SystemCadence cadence = ECS::SystemCadence::Simulation;
    void OnUpdate(ECS::World& world, float dt) {}
};
