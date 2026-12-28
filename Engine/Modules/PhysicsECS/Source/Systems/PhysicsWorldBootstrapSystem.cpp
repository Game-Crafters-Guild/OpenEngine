#include "PhysicsECS/Systems/PhysicsWorldBootstrapSystem.h"

#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/PhysicsEntityEventCallbacks.h"

#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"

#include "Components/OneOfMany.h"
#include "ECS/ECSTemplates.h"
#include "Logger/Logger.h"

namespace GameEngine::PhysicsECS
{
void PhysicsWorldBootstrapSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    if (PhysicsWorldService::IsInitialized())
        return;

    Physics::PhysicsWorldSettings settings{};
    const Components::OneOfMany found = Components::FindOneOfMany<Components::PhysicsWorldSettingsComponent>(world);
    if (const auto* component = world.GetComponent<Components::PhysicsWorldSettingsComponent>(found.Entity()))
        settings = component->settings;

    if (found.Count() > 1)
    {
        Logger::Log::Warning("[PhysicsECS] {}",
                             Components::OneOfManyWarning(world, found, "Physics World Settings components are on"));
    }

    PhysicsWorldService::Initialize(settings, world.GetJobSystem());
    // The scene's physics rate sets the rate of the world's clock; the clock refuses a step of 0 or less.
    ECS::SimulationClock& clock = world.GetSimulationClock();
    clock.SetFixedDeltaSeconds(settings.fixedTimeStep);
    if (settings.maxSubSteps > 0)
        clock.SetMaxStepsPerFrame(static_cast<uint32>(settings.maxSubSteps));
    // A new physics world starts a play session, and a play session starts at tick 0.
    clock.Reset();
    PhysicsEntityEventCallbacks::NotifyWorldStateChanged();
}
} // namespace GameEngine::PhysicsECS
