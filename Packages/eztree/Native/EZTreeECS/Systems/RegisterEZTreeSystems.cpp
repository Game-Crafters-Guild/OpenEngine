#include "EZTreeECS/Systems/RegisterEZTreeSystems.h"

#include "ECS/SystemScheduling.h"
#include "EZTreeECS/Systems/EZTreeExtractionSystem.h"

namespace GameEngine::EZTreeECS
{

void AddEZTreeSystemsToSchedule(ECS::SystemScheduleBuilder& builder,
                                Engine::Renderer::RenderServices* renderServices)
{
    // Extraction reads WorldTransform after both hierarchy passes (the late one is optional: a schedule without
    // rendering has none), and the view list after Camera adds its views and ReflectionProbe arms its capture view.
    // Systems in one wave run at the same time and ViewRegistry has no lock, so each order is a declared edge.
    builder.Add<EZTreeExtractionSystem>("EZTreeExtraction",
                                        ECS::SystemPhase::Extraction,
                                        2,
                                        {"TransformHierarchy", ECS::OptionalDependency("TransformHierarchyLate"),
                                         "Camera", ECS::OptionalDependency("ReflectionProbe"),
                                         ECS::OptionalDependency("WindPoses")},
                                        renderServices);
}

} // namespace GameEngine::EZTreeECS
