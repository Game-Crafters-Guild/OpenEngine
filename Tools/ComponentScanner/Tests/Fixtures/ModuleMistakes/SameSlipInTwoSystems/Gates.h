#pragma once
#include <GameSDK/System.h>

struct Gates : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRates = ECS::SystemRate::Hz(10.0);
    void OnFixedUpdate(ECS::World& world, float dt) {}
};
