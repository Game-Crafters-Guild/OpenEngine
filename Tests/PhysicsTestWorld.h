#pragma once

#include "ECS/Systems.h"
#include "ECS/World.h"
#include "Physics/PhysicsTypes.h"
#include "PhysicsECS/PhysicsEntityEventCallbacks.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "Types/Types.h"

#include <functional>
#include <utility>

namespace GameEngine::TestUtils
{

/// One thread and little memory, so each run gives the same result.
inline Physics::PhysicsWorldSettings SmallDeterministicSettings()
{
    Physics::PhysicsWorldSettings settings{};
    settings.gravity = Physics::Vector3(0.0f, -9.81f, 0.0f);
    settings.numThreads = 1;
    settings.maxBodies = 1024;
    settings.maxBodyPairs = 1024;
    settings.maxContactConstraints = 1024;
    settings.tempAllocatorBytes = 16u * 1024u * 1024u;
    return settings;
}

/// A new physics world for one test, with no subscription of the test before it.
struct ScopedPhysicsWorldService
{
    explicit ScopedPhysicsWorldService(const Physics::PhysicsWorldSettings& settings)
    {
        using namespace PhysicsECS;
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();
        PhysicsEntityEventCallbacks::ClearAll();
        PhysicsWorldService::Initialize(settings, nullptr);
        PhysicsEntityEventCallbacks::NotifyWorldStateChanged();
    }

    ~ScopedPhysicsWorldService()
    {
        using namespace PhysicsECS;
        PhysicsEntityEventCallbacks::ClearAll();
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();
    }
};

/// One frame as the engine runs it: the deferred commands, the lifecycle swap, then the schedule.
inline void RunScheduledFrame(ECS::World& world, ECS::SystemManager& manager, float32 frameDelta)
{
    world.ProcessCommands();
    world.SwapLifecycleEvents();
    manager.Update(world, frameDelta);
}

/// A Simulation system that runs a function in each step, before the physics step.
class StepScript : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    explicit StepScript(std::function<void()> onStep) : m_OnStep(std::move(onStep)) {}
    const char* GetName() const override { return "StepScript"; }
    bool RequiresExclusiveUpdate() const override { return true; }
    void Update(ECS::World& /*world*/, float32 /*deltaTime*/) override { m_OnStep(); }

private:
    std::function<void()> m_OnStep;
};

} // namespace GameEngine::TestUtils
