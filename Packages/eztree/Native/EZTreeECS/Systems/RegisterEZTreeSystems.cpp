#include "EZTreeECS/Systems/RegisterEZTreeSystems.h"

#include "ECS/SystemScheduling.h"
#include "EZTreeECS/Systems/EZTreeExtractionSystem.h"

namespace GameEngine::EZTreeECS
{

void AddEZTreeSystemsToSchedule(ECS::SystemScheduleBuilder& builder,
                                Engine::Renderer::RenderServices* renderServices)
{
    // Extraction reads WorldTransform, which TransformHierarchy writes and TransformHierarchyLate writes for
    // the children of moved roots (optional: a schedule without rendering has no late pass), and the view
    // list that Camera appends to, which ViewRegistry does not synchronize. Systems in one wave run at the
    // same time, so each order is a declared edge.
    builder.Add<EZTreeExtractionSystem>("EZTreeExtraction",
                                        ECS::SystemPhase::Extraction,
                                        2,
                                        {"TransformHierarchy", ECS::OptionalDependency("TransformHierarchyLate"),
                                         "Camera"},
                                        renderServices);
}

} // namespace GameEngine::EZTreeECS
