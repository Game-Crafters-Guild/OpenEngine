#pragma once
#include <GameSDK/System.h>

struct alignas(16) Castle
{
    struct Doors : ECS::SystemBase
    {
        void OnUpdate(ECS::World& world, float dt) {}
    };
};
