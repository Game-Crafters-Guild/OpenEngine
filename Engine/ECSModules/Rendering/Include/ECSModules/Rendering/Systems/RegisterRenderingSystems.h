#pragma once

#include <vector>

namespace GameEngine::ECS { class SystemScheduleBuilder; struct SystemDependency; }

namespace GameEngine { namespace Engine::Renderer {

class RenderServices;

// Adds rendering systems to a dependency-aware schedule builder (does not build/register).
void AddRenderingSystemsToSchedule(ECS::SystemScheduleBuilder& schedule, RenderServices* renderServices);

// Adds the two passes that turn off what is under a parent that is off: DisabledInHierarchy, which opens the frame, and
// DisabledInHierarchyStep, in each step after the simulation scripts. AddRenderingSystemsToSchedule calls it.
void AddEnableStateToSchedule(ECS::SystemScheduleBuilder& schedule);

// Adds TransformHierarchy, after `hierarchyDependencies`; StepPoseBlend, which draws the entities that a step
// moves, after every Simulation system; and the hierarchy's late pass TransformHierarchyLate, after the blend
// and the systems that write a root's WorldTransform after the hierarchy. AddRenderingSystemsToSchedule calls it.
void AddTransformHierarchyToSchedule(ECS::SystemScheduleBuilder& schedule,
                                     std::vector<ECS::SystemDependency> hierarchyDependencies);

} } // namespace GameEngine::Engine::Renderer
