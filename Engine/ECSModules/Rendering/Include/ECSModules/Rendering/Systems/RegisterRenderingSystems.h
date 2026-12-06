#pragma once

#include <vector>

namespace GameEngine::ECS { class SystemScheduleBuilder; struct SystemDependency; }

namespace GameEngine { namespace Engine::Renderer {

class RenderServices;

// Adds rendering systems to a dependency-aware schedule builder (does not build/register).
void AddRenderingSystemsToSchedule(ECS::SystemScheduleBuilder& schedule, RenderServices* renderServices);

// Adds TransformHierarchy, after `hierarchyDependencies`, and its late pass TransformHierarchyLate, after the
// systems that write a root's WorldTransform after the hierarchy. AddRenderingSystemsToSchedule calls it.
void AddTransformHierarchyToSchedule(ECS::SystemScheduleBuilder& schedule,
                                     std::vector<ECS::SystemDependency> hierarchyDependencies);

} } // namespace GameEngine::Engine::Renderer
