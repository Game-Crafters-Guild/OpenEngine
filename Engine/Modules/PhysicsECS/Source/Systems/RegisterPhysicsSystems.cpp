#include "PhysicsECS/Systems/RegisterPhysicsSystems.h"
#include "ECS/SystemScheduling.h"

#include "PhysicsECS/Systems/CharacterControllerSystem.h"
#include "PhysicsECS/Systems/CharacterControllerWritebackSystem.h"
#include "PhysicsECS/Systems/PhysicsEventsSystem.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"
#include "PhysicsECS/Systems/PhysicsStepSystem.h"
#include "PhysicsECS/Systems/PhysicsWorldBootstrapSystem.h"
#include "PhysicsECS/Systems/PhysicsWritebackSystem.h"
#include "PhysicsECS/Systems/StepPoseWritebackSystem.h"

#include <limits>

namespace GameEngine::PhysicsECS
{
void AddPhysicsSystemsToSchedule(ECS::SystemScheduleBuilder& schedule)
{
    using namespace ECS;

    // These names are defined by the rendering schedule builder.
    // We depend on TransformHierarchy so WorldTransform is ready before we step.
    constexpr const char* kHierarchy = "TransformHierarchy";

    constexpr const char* kStepPoseWriteback = "StepPoseWriteback";
    constexpr const char* kPhysicsBootstrap = "PhysicsWorldBootstrap";
    constexpr const char* kPhysicsEvents = "PhysicsEvents";
    constexpr const char* kPhysicsInit = "PhysicsInit";
    constexpr const char* kCharacterController = "CharacterController";
    constexpr const char* kPhysicsStep = "PhysicsStep";
    constexpr const char* kCharacterWriteback = "CharacterControllerWriteback";
    constexpr const char* kPhysicsWriteback = "PhysicsWriteback";

    // Before each other system of the step, also one of a game. It has no dependency, so it is in the first wave of the step,
    // and in a wave the lowest order runs first.
    schedule.Add<StepPoseWritebackSystem>(kStepPoseWriteback, SystemPhase::Early, std::numeric_limits<int>::min(), {});

    // TransformHierarchyLate declares optional edges on the two writebacks
    // below, and extraction follows it: those edges order extraction after them.
    // The wave solver orders by declared edges only; phase and order sort within a wave.
    schedule.Add<PhysicsWorldBootstrapSystem>(kPhysicsBootstrap, SystemPhase::Extraction, 1, {});
    // PhysicsEvents clears per-step event buffers strictly after Simulation scripts read the
    // previous step's events and strictly before PhysicsStep populates this step's events.
    schedule.Add<PhysicsEventsSystem>(kPhysicsEvents, SystemPhase::Extraction, 2,
                                      {kPhysicsBootstrap,
                                       ECS::OptionalDependency("NativeSimulation"),
                                       ECS::OptionalDependency("ManagedSimulation")});
    // PhysicsInit runs after TerrainPhysics so HeightFieldColliderShape
    // components are provisioned before the gather. TerrainECS is an optional
    // module — a project that never registers it is a valid configuration, so
    // the edge is declared optional and simply goes inactive there.
    schedule.Add<PhysicsInitSystem>(kPhysicsInit, SystemPhase::Extraction, 3,
                             {kHierarchy, kPhysicsBootstrap, ECS::OptionalDependency("TerrainPhysics")});
    // After the pass that turns off the children of what a script of the step turned off, so the
    // controller and the physics step, which follows it, skip them.
    schedule.Add<CharacterControllerSystem>(kCharacterController, SystemPhase::Extraction, 4,
                                     {kHierarchy, kPhysicsInit, kPhysicsBootstrap,
                                      ECS::OptionalDependency("DisabledInHierarchyStep"),
                                      ECS::OptionalDependency("NativeSimulation"),
                                      ECS::OptionalDependency("ManagedSimulation")});
    // A system that adds forces for a step runs before it, in the same block of
    // simulation systems: the backend clears the forces after each step. Ocean and
    // scripting simulation hooks are optional modules, so their edges stay optional.
    schedule.Add<PhysicsStepSystem>(kPhysicsStep, SystemPhase::Extraction, 5,
                             {kHierarchy, kPhysicsInit, kPhysicsEvents, kCharacterController,
                              ECS::OptionalDependency("OceanBuoyancy"),
                              ECS::OptionalDependency("NativeSimulation"),
                              ECS::OptionalDependency("ManagedSimulation")});
    schedule.Add<CharacterControllerWritebackSystem>(kCharacterWriteback, SystemPhase::Extraction, 6, {kPhysicsStep});
    schedule.Add<PhysicsWritebackSystem>(kPhysicsWriteback, SystemPhase::Extraction, 7,
                                         {kPhysicsStep, kCharacterWriteback});
}

} // namespace GameEngine::PhysicsECS

