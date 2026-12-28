#pragma once
#include <GameSDK/System.h>
#include "Components/Transform.h"

namespace Forms
{
using GameEngine::Components::Transform;

// A ForEach that the engine does not run: the update hook is that of a second base, one of the system beside a Cadence that a
// constant of the game gives, or one with an overload.
struct FrameCounter
{
    int Count = 0;
    void OnUpdate(ECS::World& world, float dt) { ++Count; }
};
struct CountsFrames : ECS::EntitySystem<CountsFrames>, FrameCounter
{
    using FrameCounter::OnUpdate;
    void ForEach(int count) {}
};
inline constexpr ECS::SystemCadence kWalkCadence = ECS::SystemCadence::Simulation;
struct Walks : ECS::EntitySystem<Walks>
{
    static constexpr ECS::SystemCadence Cadence = kWalkCadence;
    void OnFixedUpdate(ECS::World& world, float dt) { ForEach(3); }
    void ForEach(int count) {}
};

struct Counts : ECS::EntitySystem<Counts>
{
    void OnUpdate(ECS::World& world, float dt) { OnUpdate(3); }
    void OnUpdate(int count) { ForEach(count); }
    void ForEach(int count) {}
};

// A private member of the game with the name of a constant of the engine: a function and three types.
struct PrivateFunction : ECS::EntitySystem<PrivateFunction>
{
    void ForEach(Transform& transform, float dt) {}

private:
    static constexpr ECS::SystemCadence Cadence() { return ECS::SystemCadence::Simulation; }
};
struct PrivateAlias : ECS::EntitySystem<PrivateAlias>
{
    void ForEach(Transform& transform, float dt) {}

private:
    using Cadence = ECS::SystemCadence;
};
struct PrivateTypedef : ECS::EntitySystem<PrivateTypedef>
{
    void ForEach(Transform& transform, float dt) {}

private:
    typedef ECS::SystemCadence Cadence;
};
struct PrivateStruct : ECS::EntitySystem<PrivateStruct>
{
    void ForEach(Transform& transform, float dt) {}

private:
    struct Cadence
    {
        ECS::SystemCadence Value;
    };
};
}
