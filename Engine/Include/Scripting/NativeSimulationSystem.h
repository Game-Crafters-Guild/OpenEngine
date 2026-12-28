#pragma once

#include "ECS/Systems.h"

namespace GameEngine
{
/// Engine-owned Simulation-cadence bridge that invokes native user systems declaring
/// OnFixedUpdate() once per fixed step, before the character controller and the physics step.
/// No-op outside play mode (until NativeScripting::StartUserSystems is called for the world).
class NativeSimulationSystem : public ECS::ISystem
{
  public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    const char* GetName() const override { return "NativeSimulation"; }
    bool RequiresExclusiveUpdate() const override { return true; }
    void Update(ECS::World& world, float32 deltaTime) override;
};
} // namespace GameEngine
