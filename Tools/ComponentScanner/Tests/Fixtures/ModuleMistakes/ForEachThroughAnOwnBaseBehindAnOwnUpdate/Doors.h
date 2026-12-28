#pragma once
#include <GameSDK/System.h>

struct Door : ECS::ComponentBase
{
    float Angle = 0.0f;
};
template <class Self>
using EachDoor = ECS::EntitySystem<Self>;
struct Doors : EachDoor<Doors>
{
    void ForEach(Door& door, float dt) {}
    void OnUpdate(ECS::World& world, float dt) {}
};
