#pragma once
#include <GameSDK/Component.h>
#include <GameSDK/System.h>

namespace Core
{
// Bases that hold a hook, that do their work in a constructor, and that a second base gives its functions.
struct TickingSystem : ECS::SystemBase
{
    void OnUpdate(ECS::World& world, float dt) {}
};
struct ListeningSystem : ECS::SystemBase
{
    ListeningSystem();
};
struct Listener
{
    virtual ~Listener() = default;
    virtual void OnUpdated(ECS::World& world) = 0;
};
struct NetworkSystem : ECS::SystemBase, Listener
{
};
// The engine cannot create this one, so it is a base only.
struct SteppingSystem : TickingSystem
{
    virtual ~SteppingSystem() = default;
    virtual void Step(float dt) = 0;
};
template <class Self>
struct EachSecond : ECS::EntitySystem<Self>
{
    void OnUpdate(ECS::World& world, float dt) { ECS::EntitySystem<Self>::OnUpdate(world, dt); }
};
template <class Self>
struct InSteps : ECS::EntitySystem<Self>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
};
struct Stat : ECS::ComponentBase
{
    float Value = 1.0f; // @ge-range 0 1
};
}
