#pragma once
#include <GameSDK/GameSDK.h>

struct Castle
{
    struct Doors : ECS::EntitySystem<Doors>
    {
        void ForEach(float dt) {}
    };
};
