#pragma once
#include <GameSDK/System.h>

// Gives each Walker its direction ten times per second of simulation, whatever the frame rate is.
struct WalkerSystem : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);

    void OnFixedUpdate(ECS::World& world, float fixedSeconds);
};
