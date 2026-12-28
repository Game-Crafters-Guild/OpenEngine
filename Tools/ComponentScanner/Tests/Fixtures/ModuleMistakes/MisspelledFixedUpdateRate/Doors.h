#pragma once
#include <GameSDK/System.h>

namespace Game
{
struct Doors : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRat = ECS::SystemRate::Hz(10.0);
    void OnFixedUpdate(ECS::World& world, float dt) {}
};
}
