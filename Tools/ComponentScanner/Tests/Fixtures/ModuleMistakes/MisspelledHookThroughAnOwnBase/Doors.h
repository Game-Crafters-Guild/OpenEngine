#pragma once
#include <GameSDK/System.h>

template <class Self>
struct TimedSystem : ECS::SystemBase
{
    void OnStart(ECS::World& world) {}
};
struct Doors : TimedSystem<Doors>
{
    void OnUpdat(ECS::World& world, float dt) {}
};
