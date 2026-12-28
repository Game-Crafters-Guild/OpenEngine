#pragma once
#include <GameSDK/GameSDK.h>

struct Doors : ECS::SystemBase
{
    GAME_BODY(Doors)
    void OnUpdat(ECS::World& world, float dt) {}
};
