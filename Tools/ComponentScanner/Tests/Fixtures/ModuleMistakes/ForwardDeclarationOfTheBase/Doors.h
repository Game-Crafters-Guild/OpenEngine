#pragma once
#include <GameSDK/GameSDK.h>

namespace GameEngine::ECS { struct SystemBase; }

struct Doors : ECS::SystemBase
{
    void OnUpdat(ECS::World& world, float dt) {}
};
