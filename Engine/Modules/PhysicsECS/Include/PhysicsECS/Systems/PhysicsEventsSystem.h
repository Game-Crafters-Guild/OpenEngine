#pragma once

#include "ECS/Systems.h"

namespace GameEngine::PhysicsECS
{
// Clears per-world physics event buffers and routes physics callbacks into ECS buffers.
// Runs at Simulation cadence before PhysicsStepSystem so each fixed step sees fresh buffers.
class PhysicsEventsSystem : public ECS::ISystem
{
public:
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    const char* GetName() const override { return "PhysicsEventsSystem"; }
    bool RequiresExclusiveUpdate() const override { return true; }
    void Update(ECS::World& world, float32 deltaTime) override;
};
} // namespace GameEngine::PhysicsECS

