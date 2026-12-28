#pragma once
#include <GameSDK/GameSDK.h>

struct Doors : ECS::EntitySystem<Doors>
{
    void ForEach(Door& door, float dt) {}
    void OnUpdate(ECS::World& world, float dt);
};
