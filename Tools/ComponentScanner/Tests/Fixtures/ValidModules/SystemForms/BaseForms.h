#pragma once
#include <GameSDK/System.h>
#include "Components/Transform.h"

// Systems that are right in an unusual form. The target UserSystemForms compiles their registration with all of its checks,
// so a check that refuses right code stops that build.
namespace Forms
{
using GameEngine::Components::Transform;

// Bases that the engine does not create, with an Order that only the systems which inherit them read.
struct Stage : ECS::SystemBase
{
    void OnUpdate(ECS::World& world, float dt) { Tick(dt); }
    virtual void Tick(float dt) = 0;

protected:
    static constexpr int Order = 100;
};
struct AfterStage : Stage
{
    static constexpr int Order = Stage::Order + 1;
    void Tick(float dt) override {}
};
struct Numbered : ECS::SystemBase
{
    explicit Numbered(int order) : Order(order) {}
    void OnUpdate(ECS::World& world, float dt) {}

protected:
    int Order;
};
struct Fifth : Numbered
{
    static constexpr int Order = 5;
    Fifth() : Numbered(Order) {}
};

// An abstract base with a ForEach that only the system calls.
struct Passes : ECS::EntitySystem<Passes>
{
    void ForEach(int pass) const { Run(pass); }
    virtual void Run(int pass) const = 0;
};
struct TwoPasses : Passes
{
    void OnUpdate(ECS::World& world, float dt)
    {
        ForEach(0);
        ForEach(1);
    }
    void Run(int pass) const override {}
};
}
