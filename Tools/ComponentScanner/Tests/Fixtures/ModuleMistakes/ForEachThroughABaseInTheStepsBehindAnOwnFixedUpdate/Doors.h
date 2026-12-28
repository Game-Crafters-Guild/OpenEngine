#pragma once
#include <GameSDK/System.h>

struct Door : ECS::ComponentBase
{
    float Angle = 0.0f;
};
template <class Self>
struct InSteps : ECS::EntitySystem<Self>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
};
struct Doors : InSteps<Doors>
{
    void ForEach(Door& door, float dt) {}
    void OnFixedUpdate(ECS::World& world, float dt) {}
};
