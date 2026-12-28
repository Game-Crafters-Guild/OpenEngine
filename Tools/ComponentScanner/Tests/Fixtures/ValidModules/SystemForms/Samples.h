#pragma once
#include <GameSDK/System.h>
#include "Components/Transform.h"

// The systems that the pages in docs/ show, and those that the editor creates.
namespace Samples
{
using GameEngine::Components::Transform;

struct VisibilitySystem : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::EveryRun(); // optional; the rate of OnFixedUpdate

    void OnStart(ECS::World& world);
    void OnUpdate(ECS::World& world, float dt);
    void OnFixedUpdate(ECS::World& world, float dt);
    void OnPostSimulation(ECS::World& world, float dt);
    void OnDestroy(ECS::World& world);
};
struct BlinkSystem : ECS::EntitySystem<BlinkSystem>
{
    void ForEach(Transform& place, float dt);
};
struct WalkSystem : ECS::EntitySystem<WalkSystem>
{
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    void ForEach(const Transform& walker, Transform& place, float dt);
};
struct DamageSystem : ECS::SystemBase
{
    static constexpr int Order = 100;
    void OnUpdate(ECS::World& world, float dt);
};
struct SendInputSystem : ECS::SystemBase
{
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::EveryNRuns(3);
    void OnFixedUpdate(ECS::World& world, float dt);
};
struct FollowCameraSystem : ECS::SystemBase
{
    void OnUpdate(ECS::World& world, float)
    {
        world.Query<ECS::Write<Transform>>().Each([](ECS::EntityHandle, Transform& local) { local.Position.Y = 1.8; });
    }
};
template <class Self>
struct Burning : ECS::EntitySystem<Self>
{
    void ForEach(Transform& place, float dt);
};
struct Fire : Burning<Fire>
{
};
struct NewGameSystem : ECS::SystemBase
{
    void OnUpdate(ECS::World& /*world*/, float /*dt*/) {}
};
struct NewEntitySystem : ECS::EntitySystem<NewEntitySystem>
{
    void ForEach(Transform& /*transform*/, float /*dt*/) {}
};
}
