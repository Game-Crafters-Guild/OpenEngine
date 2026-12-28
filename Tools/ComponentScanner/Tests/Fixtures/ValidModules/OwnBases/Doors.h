#pragma once
#include "Bases.h"

struct DoorHealth : Core::Stat
{
};
struct DoorTicks : Core::TickingSystem
{
};
struct DoorEvents : Core::ListeningSystem
{
};
struct DoorSteps : Core::SteppingSystem
{
    void Step(float dt) override {}
};
struct DoorMessages : Core::NetworkSystem
{
    void OnUpdated(ECS::World& world) {}
};
struct DoorSeconds : Core::EachSecond<DoorSeconds>
{
    void ForEach(DoorHealth& health, float dt) {}
};
// ForEach runs in the fixed step, because the base has the simulation cadence. A Cadence of the system itself hides it.
struct DoorRams : Core::InSteps<DoorRams>
{
    bool InStep = false;
    void ForEach(DoorHealth& health, float dt) {}
    void OnUpdate(ECS::World& world, float dt) { InStep = Cadence == ECS::SystemCadence::Frame; }
};
struct DoorSlides : Core::InSteps<DoorSlides>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Frame;
    void ForEach(DoorHealth& health, float dt) {}
    void OnFixedUpdate(ECS::World& world, float dt) {}
};
